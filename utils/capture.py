#!/usr/bin/env python3
"""HDMI capture card for bench.py: records the screen, takes stills.

hdmicap.cs does the recording (AVerMedia Live Gamer Portable Lite, Windows
only); ffmpeg decodes. See docs/automation.md.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
SOURCE = os.path.join(HERE, "hdmicap.cs")
EXE = os.path.join(HERE, os.pardir, "temp", "capture", "hdmicap.exe")
FONT = "C\\:/Windows/Fonts/arial.ttf"
READY_TIMEOUT_S = 20
TAIL_BYTES = 6 * 1024 * 1024    # holds the last key frame (one per second)
SMALL = (320, 180)              # for comparing pictures
MAX_RESPAWNS = 5


class CaptureError(Exception):
    """No picture from the card; says nothing about the Pi."""


def _compile():
    exe = os.path.normpath(EXE)
    if os.path.isfile(exe) and os.path.getmtime(exe) >= os.path.getmtime(SOURCE):
        return exe
    csc = os.path.join(os.environ.get("WINDIR", "C:\\Windows"), "Microsoft.NET", "Framework64",
                       "v4.0.30319", "csc.exe")
    if not os.path.isfile(csc):
        raise CaptureError("no C# compiler (%s)" % csc)
    os.makedirs(os.path.dirname(exe), exist_ok=True)
    r = subprocess.run([csc, "/nologo", "/optimize", "/platform:x64", "/out:" + exe, SOURCE],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    if r.returncode != 0:
        raise CaptureError("cannot compile hdmicap.cs: "
                           + r.stdout.decode("cp1252", errors="replace").strip())
    return exe


def _ffmpeg(args, data=None):
    exe = shutil.which("ffmpeg")
    if not exe:
        raise CaptureError("ffmpeg is not in the PATH")
    r = subprocess.run([exe, "-hide_banner", "-loglevel", "error", "-y"] + args,
                       input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    # Cut ends of the stream give decoder errors: only the output counts
    return r.stdout, r.stderr.decode("utf-8", errors="replace")


class Recorder:
    """Records from start() to stop(). segments: (file, time.monotonic() of
    its first data)."""

    def __init__(self, device, folder, log=print, sound="hdmi"):
        """sound: "hdmi" or "line", the card's analog input."""
        self.device, self.folder, self.log = device, folder, log
        self.sound = sound
        self.segments = []
        self.signal = None
        self.error = None
        self.ready = threading.Event()
        self.stopping = False
        self.process = None
        self.reader = None
        self.respawns = 0

    def start(self):
        if os.name != "nt":
            raise CaptureError("the capture card works on Windows only")
        if not shutil.which("ffmpeg"):
            raise CaptureError("ffmpeg is not in the PATH")
        self.exe = _compile()
        os.makedirs(self.folder, exist_ok=True)
        self._spawn()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()
        self.ready.wait(READY_TIMEOUT_S)
        if self.process.poll() is not None or not self.ready.is_set() or self.error:
            self.stop()
            raise CaptureError(self.error or "hdmicap does not answer")

    def _spawn(self):
        # A new process counts its files from 0 again: a folder for each
        folder = os.path.join(self.folder, "part%d" % self.respawns)
        os.makedirs(folder)
        self.part = folder
        self.process = subprocess.Popen([self.exe, self.device, folder, self.sound],
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, errors="replace")

    def _read(self):
        while True:
            for line in self.process.stdout:
                word, _, text = line.strip().partition(" ")
                if word == "segment":
                    self.segments.append((os.path.join(self.part, text), time.monotonic()))
                elif word == "signal":
                    self.signal = text == "1"
                    self.log("video: signal " + ("on" if self.signal else "off"))
                elif word == "restart":
                    self.log("video: capture restarted (%s)" % text)
                elif word == "error":
                    if not self.ready.is_set():
                        self.error = text
                    else:
                        self.log("video: " + text)
                elif word == "ready":
                    self.ready.set()
            self.process.wait()
            if self.stopping or not self.ready.is_set() or self.respawns >= MAX_RESPAWNS:
                self.ready.set()
                return
            self.respawns += 1
            self.log("video: hdmicap ended, starting it again")
            time.sleep(1)
            self._spawn()

    def _send(self, text):
        try:
            self.process.stdin.write(text + "\n")
            self.process.stdin.flush()
        except (OSError, ValueError):
            pass                    # ended; _read starts it again

    def restart(self):
        self._send("restart")

    def stop(self):
        self.stopping = True
        self._send("stop")
        try:
            self.process.wait(12)
        except subprocess.TimeoutExpired:
            self.process.kill()
        if self.reader:
            self.reader.join(5)
        try:
            self.process.stdin.close()
        except OSError:
            pass                    # it had ended before

    def _tail(self):
        if not self.segments:
            raise CaptureError("no picture yet")
        with open(self.segments[-1][0], "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - TAIL_BYTES))
            return f.read()

    def small(self):
        """The newest picture as SMALL gray bytes, for changed()."""
        out, err = _ffmpeg(["-f", "mpegts", "-i", "pipe:0", "-an", "-vf",
                            "scale=%d:%d,format=gray" % SMALL, "-f", "rawvideo", "pipe:1"],
                           self._tail())
        n = SMALL[0] * SMALL[1]
        if len(out) < n:
            raise CaptureError("no picture could be decoded %s" % err.strip()[-200:])
        return out[len(out) // n * n - n:len(out) // n * n]

    def still(self, path):
        """Saves the newest picture as a PNG."""
        with tempfile.TemporaryDirectory() as d:
            name = os.path.join(d, "still.png")
            _, err = _ffmpeg(["-f", "mpegts", "-i", "pipe:0", "-an", "-update", "1", name],
                             self._tail())
            if not os.path.isfile(name):
                raise CaptureError("no picture could be decoded %s" % err.strip()[-200:])
            shutil.copyfile(name, path)

    def wait_picture(self, timeout=15, newer_than=0.0):
        """Until there is a picture of a segment that started after a time."""
        end = time.monotonic() + timeout
        while True:
            if self.segments and self.segments[-1][1] > newer_than:
                try:
                    return self.small()
                except CaptureError:
                    pass
            if time.monotonic() > end:
                raise CaptureError("no picture after %d s%s" % (
                    timeout, "" if self.signal else " (no HDMI signal)"))
            time.sleep(0.3)

    def finish(self, path):
        """After stop(): one file of all segments (stream copy). Removes them."""
        files = [name for name, _ in self.segments if os.path.getsize(name)]
        if not files:
            raise CaptureError("nothing was recorded")
        # Appended as they are: a short piece has no usable sound, which the
        # concat demuxer refuses. Reading the result, ffmpeg evens out the time
        # stamps, which start again in every piece. The big probe size is for
        # finding the sound of a later piece.
        joined = os.path.join(self.folder, "joined.ts")
        with open(joined, "wb") as out:
            for name in files:
                with open(name, "rb") as f:
                    shutil.copyfileobj(f, out)
        for sound in (["-map", "0:a:0?"], []):  # without, if no piece has usable sound
            _, err = _ffmpeg(["-probesize", "500M", "-analyzeduration", "600M", "-i", joined,
                              "-map", "0:v:0"] + sound + ["-c", "copy", path])
            if os.path.isfile(path) and os.path.getsize(path):
                break
        if not os.path.isfile(path) or os.path.getsize(path) < 0.8 * sum(map(os.path.getsize,
                                                                              files)):
            raise CaptureError("cannot join the segments, they stay in %s: %s"
                               % (self.folder, err.strip()[-200:]))
        shutil.rmtree(self.folder, ignore_errors=True)

    def overview(self, path, zero, step=2, columns=6):
        """After stop(), before finish(): a sheet with a picture every step
        seconds, labelled with the time since zero (time.monotonic())."""
        with tempfile.TemporaryDirectory() as d:
            count = 0
            for name, start in self.segments:
                # From the first picture of each segment on
                text = ("scale=320:180,setpts=PTS-STARTPTS+(%.2f)/TB,"
                        "drawtext=fontfile='%s':text='%%{eif\\:t\\:d} s':x=4:y=158:fontsize=18:"
                        "fontcolor=yellow:box=1:boxcolor=black" % (start - zero, FONT))
                _ffmpeg(["-i", name, "-an", "-vf",
                         "select='isnan(prev_selected_t)+gte(t-prev_selected_t,%g)',%s"
                         % (step, text), "-fps_mode", "passthrough",
                         "-start_number", str(count), os.path.join(d, "%05d.png")])
                count = len(os.listdir(d))
            if not count:
                raise CaptureError("nothing was recorded")
            rows = (count + columns - 1) // columns
            _, err = _ffmpeg(["-i", os.path.join(d, "%05d.png"), "-vf",
                              "tile=%dx%d" % (columns, rows), "-frames:v", "1", "-update", "1",
                              path])
        if not os.path.isfile(path):
            raise CaptureError("no overview: " + err.strip()[-200:])


def changed(a, b):
    """Part of the picture (0 to 1) that differs clearly."""
    return sum(abs(x - y) > 24 for x, y in zip(a, b)) / len(a)


if __name__ == "__main__":
    print(__doc__, file=sys.stderr)
    sys.exit(2)
