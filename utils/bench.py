#!/usr/bin/env python3
"""Test bench: power cycle the Pi, boot an image and check that CE comes up.

Usage: python bench.py boot raspi2 Release_Test      network boot, log and verdict
       python bench.py boot raspi2 Release_Test --sd the image on the SD card
       python bench.py test raspi2 Release_Test [--build bsp]   build, boot, run tests
       python bench.py on | off | cycle | status    the smart plug
       python bench.py info | restart | pair        the test agent on the Pi
       python bench.py run [--timeout S] PROGRAM [ARGUMENTS]     output, exit code
       python bench.py start PROGRAM [ARGUMENTS]
       python bench.py get REMOTE [LOCAL] | put LOCAL REMOTE | screenshot [FILE]
       python bench.py keys ctrl+esc ... | type TEXT | mouse click X Y
       python bench.py capture [FILE] [--seconds N] [--sound line]    HDMI capture card
       python bench.py play FILE    play a video on the Pi, check picture and sound
       python bench.py tone         play test tones on the Pi, check the line input

"boot" serves the image (netboot.py), captures the UART and writes everything
to temp/runs/<time>-<bsp>-<config>/: uart.log (seconds since power on in front
of each line), run.log, result.json. Exit code 0 = passed, 1 = failed, 2 = the
bench itself did not work. The Pi stays on afterwards.

"test" does the same and then, still watching the UART, checks the desktop, runs
test programs through the test agent and takes a screenshot (tests.log and
screenshot.png in the same folder).

With a capture card both also record the HDMI output from power on: video.ts, and
overview.png with a picture every 2 seconds.

Switching off is a plain power cut. When a Pi answers ping, boot, off and cycle
first shut CE down through the test agent and wait for the halt in the UART
log; without that they refuse. --force cuts the power anyway (hung system).

Needs pyserial and aioesphomeapi, and the settings file utils/bench.conf (not in
git: it holds private data; copy bench.conf.example).
See docs/automation.md.
"""

import argparse
import asyncio
import configparser
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True      # no __pycache__ in the repo
import agent
import capture
import designs
import netboot
import playback
import tone
import vmbuild

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     os.pardir))
PLUG_TIMEOUT_S = 15
HALT_TIMEOUT_S = 60
HALT_LINE = b"OEMPowerOff: halt"     # power.c; the reset cuts the rest off
AGENT_TIMEOUT_S = 60
DESKTOP_TIMEOUT_S = 90
# Programs of "test": they return 0 only if they found no error
TEST_PROGRAMS = ("cputest -s 1", "memtest 64 -p 1")
LIVE_TIMEOUT_S = 5
LIVE_CHANGE = 0.003         # the Start menu is 0.8 % of a 1920x1080 screen
PLAY_SECONDS = 20           # length of the excerpt that is played
PLAY_REMOTE = "\\Temp\\bench.mp4"
TONE_REMOTE = "\\Temp\\bench.wav"
FORCE_HELP = "cut the power even if a Pi still answers ping"


class BenchError(Exception):
    """The bench does not work (nothing is known about the image)."""


# ---------------------------------------------------------------------- plug

class Plug:
    def __init__(self, config):
        self.host = setting(config, "plug", "host")
        self.switch = setting(config, "plug", "switch")
        self.key = setting(config, "plug", "key")

    async def _run(self, turn_on):
        from aioesphomeapi import APIClient, SwitchInfo
        client = APIClient(self.host, 6053, None, noise_psk=self.key)
        await client.connect(login=True)
        try:
            entities, _ = await client.list_entities_services()
            keys = [e.key for e in entities
                    if isinstance(e, SwitchInfo) and e.object_id == self.switch]
            if len(keys) != 1:
                raise BenchError("the plug has no switch %r" % self.switch)
            states = asyncio.Queue()
            client.subscribe_states(
                lambda s: states.put_nowait(s.state) if s.key == keys[0] else None)
            state = await states.get()
            if turn_on is not None and state != turn_on:
                client.switch_command(keys[0], turn_on)
                while state != turn_on:     # until the plug confirms it
                    state = await states.get()
            return state
        finally:
            await client.disconnect()

    def _call(self, turn_on):
        try:
            return asyncio.run(asyncio.wait_for(self._run(turn_on), PLUG_TIMEOUT_S))
        except BenchError:
            raise
        except Exception as e:
            raise BenchError("smart plug: %s" % (str(e) or type(e).__name__))

    def is_on(self):
        return self._call(None)

    def set(self, on):
        self._call(on)


def pis_up(config):
    """The addresses in pi_addresses that answer ping."""
    addresses = setting(config, "netboot", "pi_addresses").replace(",", " ").split()
    # Twice: one reply can get lost
    return [a for a in addresses if ping(a) or ping(a)]


def the_pi(config):
    up = pis_up(config)
    if len(up) != 1:
        raise BenchError("%s of the Pis in pi_addresses answer ping" %
                         ("none" if not up else "several"))
    return up[0]


def open_port(config):
    import serial
    try:
        return serial.Serial(setting(config, "serial", "port"),
                             number(config, "serial", "baud"), timeout=0.1)
    except serial.SerialException as e:
        raise BenchError("serial port (is serlog.py or a terminal open?): %s" % e)


def shut_down(config, plug, port, force, log):
    """Returns when the power may be cut; raises BenchError if it may not."""
    if force or not plug.is_on():
        return
    up = pis_up(config)
    if not up:
        return          # halted, or a CE without network: cannot tell
    if len(up) > 1:
        raise BenchError("several Pis answer ping (%s): which one is on the plug?"
                         % ", ".join(up))
    try:
        port.reset_input_buffer()
        agent.command(up[0], setting(config, "agent", "key"), "shutdown")
    except agent.AgentError as e:
        raise BenchError("CE is running and cannot be shut down from here (%s). Shut it "
                         "down first, or use --force to cut the power anyway" % e)
    log("shutting CE down on %s" % up[0])
    received = b""
    end = time.monotonic() + HALT_TIMEOUT_S
    while HALT_LINE not in received:
        if time.monotonic() > end:
            raise BenchError("no \"%s\" on the UART after %d s, the power stays on"
                             % (HALT_LINE.decode(), HALT_TIMEOUT_S))
        received = received[-200:] + port.read(4096)
    # Nothing may answer now: a second Pi or a CE that is still running would
    time.sleep(3)
    if ping(up[0]):
        raise BenchError("%s answers ping after the halt, the power stays on" % up[0])
    log("CE has halted")


# ------------------------------------------------------------------ verdict

class BootCheck:
    """Follows the UART log of one boot. feed() every line, then verdict()."""

    CRASH = re.compile(r"Data Abort|Prefetch Abort|Undefined Instruction|"
                       r"Unhandled exception|Exception 0x[0-9a-f]+", re.I)
    ERROR = re.compile(r"\*\*\*(ERROR|FAILED)\*\*\*", re.I)
    USB = re.compile(r"DWCHCI: root port enabled, HPRT0=0x([0-9a-f]{8})", re.I)
    STAGES = (("kernel", re.compile(r"OEMInit\+\+")),
              ("display", re.compile(r"vc4disp: mode ")))

    def __init__(self, want_ping):
        self.times = {}         # stage -> seconds since power on
        self.want = ["kernel", "display", "usb"] + (["ping"] if want_ping else [])
        self.crash = None
        self.errors = []
        self.usb_speed = None
        self.last_line = ""
        self.restarts = 0

    def feed(self, t, line):
        if line.strip():
            self.last_line = line.strip()
        for stage, pattern in self.STAGES:
            if pattern.search(line):
                if stage == "kernel" and stage in self.times:
                    self.restarts += 1
                self.times.setdefault(stage, t)
        m = self.USB.search(line)
        if m:
            # Bits 17-18: 0 high, 1 full, 2 low speed. The on-board hub is high.
            self.usb_speed = ("high", "full", "low", "?")[(int(m.group(1), 16) >> 17) & 3]
            if self.usb_speed == "high":
                self.times.setdefault("usb", t)
        if self.crash is None and self.CRASH.search(line):
            self.crash = line.strip()
        if self.ERROR.search(line):
            self.errors.append(line.strip())

    def missing(self):
        out = [s for s in self.want if s not in self.times]
        # The Ethernet chip is a USB device, so an answer to ping proves USB
        # too. Images from before 2026-12-25 do not log the root port in Release.
        if "usb" in out and self.usb_speed is None and "ping" in self.times:
            out.remove("usb")
        return out

    def problems(self):
        out = []
        if self.crash:
            out.append("crash: " + self.crash)
        if self.restarts:
            out.append("the kernel started %d times" % (self.restarts + 1))
        for stage in self.missing():
            text = "no " + stage
            if stage == "usb" and self.usb_speed:
                text += " (hub came up at %s speed)" % self.usb_speed
            out.append(text)
        return out


# -------------------------------------------------------------------- tests

class TestFailed(Exception):
    pass


class TestSkipped(Exception):
    pass


class Tests(threading.Thread):
    """Tests on the running system, through the test agent. A thread: the main
    thread keeps following the UART. results: (name, passed/failed/skipped,
    seconds, text)."""

    def __init__(self, run, config, args, design):
        super().__init__(daemon=True)
        self.design = design
        self.run_log, self.config, self.args = run, config, args
        self.recorder = None        # set by boot()
        self.key = setting(config, "agent", "key")
        self.results = []
        self.finished = False
        self.address = None

    def run(self):
        try:
            if not self.step("agent", self.wait_for_agent):
                return              # nothing else can work
            self.step("desktop", self.wait_for_desktop)
            for line in TEST_PROGRAMS:
                self.step(line, lambda: self.program(line, True))
            for line in self.args.run or ():
                self.step(line, lambda: self.program(line, False))
            self.step("screenshot", self.screenshot)
            self.step("video", self.video)
            if self.args.play:
                self.step("play", self.play)
        finally:
            self.finished = True

    def step(self, name, function):
        start = time.monotonic()
        try:
            state, text = "passed", function()
        except TestSkipped as e:
            state, text = "skipped", str(e)
        except (TestFailed, agent.AgentError, capture.CaptureError, playback.PlaybackError,
                BenchError, OSError) as e:
            state, text = "failed", str(e)
        except Exception as e:      # a bug here must not look like a pass
            state, text = "failed", "bench.py: %r" % e
        seconds = round(time.monotonic() - start, 1)
        self.results.append((name, state, seconds, text))
        self.run_log.log("test %s: %s (%.1f s) %s" % (name, state.upper(), seconds, text))
        return state == "passed"

    def wait_for_agent(self):
        end = time.monotonic() + AGENT_TIMEOUT_S
        while True:
            try:
                self.address = netboot.last_client or the_pi(self.config)
                try:
                    agent.info(self.address, self.key)
                    return "answers"
                except agent.NotPaired:     # new card or registry reset
                    agent.pair(self.address, self.key)
                    return "paired"
            except (agent.AgentError, BenchError):
                if time.monotonic() > end:
                    raise
            time.sleep(1)

    def wait_for_desktop(self):
        end = time.monotonic() + DESKTOP_TIMEOUT_S
        while True:
            values = agent.info(self.address, self.key)
            if self.is_up(values):
                return "up, uptime %.0f s" % (int(values["uptime_ms"]) / 1000)
            if time.monotonic() > end:
                raise TestFailed("%s after %d s" % (
                    'no "%s" in %s' % (self.design.up_text, self.design.up_file)
                    if self.design.up_file else "no taskbar", DESKTOP_TIMEOUT_S))
            time.sleep(1)

    def is_up(self, values):
        if not self.design.up_file:
            return values["desktop"] == "1"
        try:
            data = agent.get(self.address, self.key, self.design.up_file)
        except agent.AgentError:        # not there yet
            return False
        return self.design.up_text.encode() in data

    def program(self, line, may_be_missing):
        try:
            r = agent.run(self.address, self.key, line, self.args.test_timeout)
        except agent.NoSuchProgram:
            if may_be_missing:
                raise TestSkipped("not in this image")
            raise TestFailed("there is no such program on the Pi")
        with open(os.path.join(self.run_log.folder, "tests.log"), "a", encoding="utf-8") as f:
            f.write("=== %s: exit code %d%s, %.1f s\n%s%s\n" % (
                line, r.exit, " (TIMEOUT)" if r.timeout else "", r.ms / 1000, r.out, r.err))
        lines = (r.out + r.err).split("\n")
        last = next((x.strip() for x in reversed(lines) if x.strip()), "no output")
        if r.timeout:
            raise TestFailed("not finished after %d s, last line: %s"
                             % (self.args.test_timeout, last))
        if r.exit != 0:
            raise TestFailed("exit code %d, last line: %s" % (r.exit, last))
        return last

    def screenshot(self):
        picture = agent.capture(self.address, self.key)
        agent.save(os.path.join(self.run_log.folder, "screenshot.png"), agent.png(*picture))
        if agent.is_blank(*picture):
            if self.design.up_file:         # its program may draw with OpenGL ES only
                return "%dx%d, one colour: see overview.png" % picture[:2]
            raise TestFailed("the screen has only one colour")
        return "%dx%d" % picture[:2]

    def video(self):
        """The HDMI output follows the desktop: opens the Start menu and looks
        for it in the video. A frozen capture gets one restart."""
        recorder = self.recorder
        if not recorder:
            raise TestSkipped("no video capture")
        if self.design.up_file:
            raise TestSkipped("no Start menu in this OS design")
        esc = [agent.parse_chord("esc")]
        for attempt in range(2):
            before = recorder.wait_picture()
            agent.keys(self.address, self.key, [agent.parse_chord("ctrl+esc")])
            end = time.monotonic() + LIVE_TIMEOUT_S
            part = 0
            while part < LIVE_CHANGE and time.monotonic() < end:
                time.sleep(0.3)
                part = capture.changed(before, recorder.small())
            agent.keys(self.address, self.key, esc)
            if part >= LIVE_CHANGE:
                return "live" + (", was frozen until a restart of the capture" if attempt else "")
            if not attempt:
                self.run_log.log("video: frozen, restarting the capture")
                now = time.monotonic()
                recorder.restart()
                recorder.wait_picture(newer_than=now)
        raise TestFailed("the HDMI picture does not change when the Start menu opens")

    def play(self):
        if not self.recorder:
            raise TestFailed("--play needs the capture card")
        return play_clip(self.address, self.key, self.recorder, self.run_log.folder)


def play_clip(address, key, recorder, folder):
    """Plays <folder>/clip.mp4 in ceplayer and compares the HDMI output with
    it. Returns a text with the values; raises PlaybackError and others."""
    clip = os.path.join(folder, "clip.mp4")
    with open(clip, "rb") as f:
        agent.put(address, key, f.read(), PLAY_REMOTE)
    # All of the playback in one segment of the recording
    now = time.monotonic()
    recorder.restart()
    recorder.wait_picture(newer_than=now)
    segment, segment_start = recorder.segments[-1]
    started = time.monotonic()
    agent.start(address, key, "ceplayer " + PLAY_REMOTE)
    try:
        # The screenshot holds up drawing, and with it the video, for 1.6 s on
        # a Pi 1: take it after the part that is compared, before the clip ends
        end = started + playback.duration(clip) - playback.TAIL_S
        time.sleep(max(0, end - time.monotonic()))
        recorder.still(os.path.join(folder, "play.png"))
        picture = agent.capture(address, key)
        agent.save(os.path.join(folder, "player.png"), agent.png(*picture))
        box = playback.find_video(*picture)
        if not box:
            raise playback.PlaybackError("no video in the player's window (player.png)")
    finally:
        agent.keys(address, key, [agent.parse_chord("alt+f4")])
    if recorder.segments[-1][0] != segment:
        raise capture.CaptureError("the capture was interrupted during the playback")
    r = playback.compare(segment, clip, box, started - segment_start)
    return "%.0f s, picture match %.2f, sound match %.2f, sound %+d ms from the picture" % (
        r["seconds"], r["picture"], r["sound"], -r["sound_ahead_ms"])


# --------------------------------------------------------------------- boot

def ping(address):
    if os.name == "nt":
        cmd = ["ping", "-n", "1", "-w", "1000", address]
    else:
        cmd = ["ping", "-c", "1", "-W", "1", address]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    # Windows also returns 0 for "destination host unreachable"
    return r.returncode == 0 and b"ttl=" in r.stdout.lower()


class Run:
    def __init__(self, folder):
        self.folder = folder
        os.makedirs(folder)
        self.uart = open(os.path.join(folder, "uart.log"), "w", encoding="ascii")
        self.runlog = open(os.path.join(folder, "run.log"), "w", encoding="ascii",
                           errors="backslashreplace")
        self.lock = threading.Lock()
        self.zero = time.monotonic()

    def now(self):
        return time.monotonic() - self.zero

    def log(self, text):
        with self.lock:
            line = "[%8.2f] %s" % (self.now(), text)
            print(line, flush=True)
            self.runlog.write(line + "\n")
            self.runlog.flush()

    def uart_line(self, t, line):
        self.uart.write("[%8.2f] %s\n" % (t, line))
        self.uart.flush()


def build(args):
    """Builds in the VM. Returns False if the build failed."""
    start = time.monotonic()
    passed, message, jobdir = vmbuild.run(args.build, args.bsp, args.config,
                                          design=args.design)
    print("build %s: %s, %d s %s" % (args.build, "PASSED" if passed else "FAILED",
                                     time.monotonic() - start, message))
    if not passed:
        for line in vmbuild.error_lines(jobdir):
            print("  " + line[:300])
        print("log: %s" % os.path.join(jobdir, "build.log"))
    return passed


def start_recorder(run, config, args):
    """The running Recorder, or None: the bench works without video too."""
    device = config.get("capture", "device", fallback="").strip()
    if args.no_video or not device:
        return None
    try:
        recorder = capture.Recorder(device, os.path.join(run.folder, "video-parts"), run.log)
        recorder.start()
        return recorder
    except (capture.CaptureError, OSError) as e:
        run.log("no video: %s" % e)
        return None


def finish_recorder(run, recorder, zero):
    recorder.stop()
    for name, make in (("overview.png", lambda path: recorder.overview(path, zero)),
                       ("video.ts", recorder.finish)):
        try:
            make(os.path.join(run.folder, name))
        except (capture.CaptureError, OSError) as e:
            run.log("no %s: %s" % (name, e))


def capture_command(args, config):
    """A still or a clip from the capture card, without touching the Pi."""
    if args.seconds and args.file and not args.file.lower().endswith(".ts"):
        raise BenchError("a clip is saved as .ts")
    folder = os.path.join(REPO, "temp", "screenshots")
    os.makedirs(folder, exist_ok=True)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    path = args.file or os.path.join(folder, stamp + (".ts" if args.seconds else "-hdmi.png"))
    recorder = capture.Recorder(setting(config, "capture", "device"),
                                os.path.join(folder, stamp + "-parts"), lambda text: None,
                                args.sound)
    recorder.start()
    try:
        recorder.wait_picture()
        if args.seconds:
            time.sleep(args.seconds)
        else:
            recorder.still(path)
    finally:
        recorder.stop()
        if not args.seconds:
            shutil.rmtree(recorder.folder, ignore_errors=True)
    if args.seconds:
        recorder.finish(path)
    print(path)
    return 0


def play_command(args, config):
    pi = the_pi(config), setting(config, "agent", "key")
    folder = os.path.join(REPO, "temp", "runs", time.strftime("%Y%m%d-%H%M%S-play"))
    os.makedirs(folder)
    playback.excerpt(args.file, os.path.join(folder, "clip.mp4"), PLAY_SECONDS, args.start)
    recorder = capture.Recorder(setting(config, "capture", "device"),
                                os.path.join(folder, "video-parts"), lambda text: None)
    recorder.start()
    try:
        recorder.wait_picture()
        text, code = "PASSED: " + play_clip(*pi, recorder, folder), 0
    except playback.PlaybackError as e:
        text, code = "FAILED: %s" % e, 1
    finally:
        recorder.stop()
    recorder.finish(os.path.join(folder, "video.ts"))
    print("%s\nfiles in %s" % (text, folder))
    return code


def boot(args, config, with_tests=False):
    design = designs.load(args.design)
    root = design.card(args.bsp, args.config)
    if not args.sd and not os.path.isfile(os.path.join(root, "start.elf")):
        raise BenchError("no start.elf in %s (was the image made?)" % root)
    options = args.cmdline or ""
    if args.reset_registry:
        options = (options + " ce.resetreg=" + args.reset_registry).strip()
    if options and args.sd:
        raise BenchError("with --sd the options come from cmdline.txt on the card")
    if args.config_lines and args.sd:
        raise BenchError("with --sd the settings come from config.txt on the card")
    plug = Plug(config)
    off_seconds = number(config, "plug", "off_seconds")
    window = args.window or number(config, "netboot", "window")

    # Everything that can fail on the PC comes before the power is touched.
    with open_port(config) as port:
        run = Run(os.path.join(REPO, "temp", "runs", "%s%s-%s-%s%s%s" % (
            time.strftime("%Y%m%d-%H%M%S"),
            "" if args.design == designs.DEFAULT else "-" + args.design, args.bsp, args.config,
            "-sd" if args.sd else "", "-test" if with_tests else "")))
        tests = Tests(run, config, args, design) if with_tests else None
        if tests and args.play:
            playback.excerpt(args.play, os.path.join(run.folder, "clip.mp4"), PLAY_SECONDS)
        if not args.sd:
            netboot.log = run.log
            ip = config.get("netboot", "ip", fallback="") or netboot.default_ip()
            store = netboot.FileStore(root)
            if options:
                store.extra["cmdline.txt"] = options.encode("ascii") + b"\n"
                run.log("cmdline.txt: " + options)
            if args.config_lines:
                store.add_config(args.config_lines)
                run.log("config.txt: + " + ", ".join(args.config_lines))
            store.preload()
            try:
                netboot.tftp_loop(store, ip, window=window)
                netboot.dhcp_loop(ip)
            except OSError as e:
                raise BenchError("UDP port 67 or 69 (is netboot.py running?): %s" % e)
            run.log("serving %s" % store.root)

        shut_down(config, plug, port, args.force, run.log)
        if plug.is_on():
            run.log("power off")
            plug.set(False)
        run.log("waiting %d s" % off_seconds)
        off_until = time.monotonic() + off_seconds
        recorder = start_recorder(run, config, args)
        try:
            time.sleep(max(0, off_until - time.monotonic()))
            port.reset_input_buffer()
            run.zero = time.monotonic()
            plug.set(True)
            run.log("power on")

            check = BootCheck(want_ping=not args.sd)
            if tests:
                tests.recorder = recorder
            follow(run, port, check, args, tests, recorder)
        finally:
            if recorder:
                finish_recorder(run, recorder, run.zero)

    problems = check.problems()
    results = list(tests.results) if tests else []
    problems += ["test %s: %s" % (name, text) for name, state, _, text in results
                 if state == "failed"]
    if tests and not tests.finished:
        problems.append("the tests were not run" if not results else
                        "the tests did not finish")
    result = {
        "passed": not problems,
        "problems": problems,
        "errors_in_log": check.errors,
        "stage_seconds": {k: round(v, 2) for k, v in check.times.items()},
        "last_uart_line": check.last_line,
        "bsp": args.bsp, "config": args.config,
        "boot": "sd" if args.sd else "network",
    }
    if tests:
        result["tests"] = [dict(zip(("name", "result", "seconds", "text"), r)) for r in results]
    with open(os.path.join(run.folder, "result.json"), "w", encoding="ascii") as f:
        json.dump(result, f, indent=2)
    for line in check.errors:
        run.log("error line in the log: " + line)
    for p in problems:
        run.log("PROBLEM: " + p)
    if problems:
        run.log("last UART line: " + (check.last_line or "(nothing received)"))
    run.log("%s, stages %s" % ("FAILED" if problems else "PASSED",
                               result["stage_seconds"]))
    if tests:
        run.log("tests: " + ", ".join("%d %s" % (sum(r[1] == s for r in results), s)
                                      for s in ("passed", "failed", "skipped")))
    run.log("files in %s" % run.folder)
    return 1 if problems else 0


def follow(run, port, check, args, tests=None, recorder=None):
    """Reads the UART until all stages are there and the tests are done (plus
    --settle), a crash, a restart during the tests, or the timeout."""
    restarts = 0                # before the tests
    pending = b""
    last_rx = time.monotonic()
    end = None                  # when to stop, once that is known
    pinger = None

    def ping_loop():
        while end is None and "ping" not in check.times:
            client = netboot.last_client
            # CE is up to answering only after the display driver has loaded
            if client and "display" in check.times and ping(client):
                check.times["ping"] = run.now()
                run.log("%s answers ping" % client)
            else:
                time.sleep(1)

    if "ping" in check.want:
        pinger = threading.Thread(target=ping_loop, daemon=True)
        pinger.start()

    def line_done(raw):
        line = raw.rstrip(b"\r").decode("ascii", errors="backslashreplace")
        t = run.now()
        run.uart_line(t, line)
        before = set(check.times)
        check.feed(t, line)
        for stage in sorted(set(check.times) - before - {"ping"}):
            run.log("stage: " + stage)
            # The card can freeze when the picture changes (docs/automation.md)
            if recorder and stage in ("kernel", "display"):
                recorder.restart()

    while True:
        data = port.read(4096)
        now = time.monotonic()
        if data:
            pending += data
            last_rx = now
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line_done(raw)
        elif pending and now - last_rx > 1.0:
            line_done(pending)
            pending = b""

        if end is None:
            if check.crash:
                run.log("crash seen, capturing 5 s more")
                end = now + 5
            elif tests and tests.ident and check.restarts > restarts:
                run.log("the kernel started again, capturing 5 s more")
                end = now + 5
            elif tests and not tests.ident and not check.missing():
                run.log("all stages reached, starting the tests")
                restarts = check.restarts
                tests.start()
            elif tests and tests.ident and not tests.finished:
                pass                # every test has its own time limit
            elif not check.missing():
                run.log("%s, watching %d s more" % (
                    "tests done" if tests else "all stages reached", args.settle))
                end = now + args.settle
            elif run.now() > args.timeout:
                run.log("timeout after %d s" % args.timeout)
                end = now
        if end is not None and now >= end:
            if pending:
                line_done(pending)
            return


# --------------------------------------------------------------------- main

def tone_command(args, config):
    """Plays test tones on the Pi and checks them on the capture card."""
    pi = the_pi(config), setting(config, "agent", "key")
    folder = os.path.join(REPO, "temp", "runs", time.strftime("%Y%m%d-%H%M%S-tone"))
    os.makedirs(folder)
    wav = tone.make_wav(args.seconds)
    agent.save(os.path.join(folder, "tone.wav"), wav)
    agent.put(*pi, wav, TONE_REMOTE)
    recorder = capture.Recorder(setting(config, "capture", "device"),
                                os.path.join(folder, "parts"), lambda text: None, args.sound)
    device = [] if args.device is None else ["-dev", str(args.device)]
    recorder.start()
    try:
        recorder.wait_picture()
        segment = recorder.segments[-1][0]
        r = agent.run(*pi, program_line([args.player, "-q"] + device + [TONE_REMOTE]), args.seconds + 20)
        time.sleep(1)               # the card's delay
        if recorder.segments[-1][0] != segment:
            raise capture.CaptureError("the capture was interrupted during the tones")
    finally:
        recorder.stop()
    recording = os.path.join(folder, "recording.ts")
    shutil.copyfile(segment, recording)
    shutil.rmtree(recorder.folder, ignore_errors=True)
    if r.timeout or r.exit:
        text, code = "FAILED: %s %s" % (args.player, "did not end" if r.timeout else
                                        "could not play the file (exit code %d)" % r.exit), 1
    else:
        lines, problems = tone.check(recording, args.seconds)
        print("\n".join(lines))
        text, code = ("FAILED: " + "; ".join(problems), 1) if problems else ("PASSED", 0)
    print("%s\nfiles in %s" % (text, folder))
    return code


def setting(config, section, name):
    value = config.get(section, name, fallback="").strip()
    if not value:
        raise BenchError("%s: [%s] %s is missing" % (netboot.CONF, section, name))
    return value


def number(config, section, name):
    value = setting(config, section, name)
    if not value.isdigit():
        raise BenchError("%s: [%s] %s must be a number" % (netboot.CONF, section, name))
    return int(value)


def load_config():
    if not os.path.isfile(netboot.CONF):
        raise BenchError("no %s (copy bench.conf.example)" % netboot.CONF)
    try:
        return netboot.read_conf()
    except (configparser.Error, ValueError) as e:
        raise BenchError("%s: %s" % (netboot.CONF, e))


def agent_command(args, config):
    """The commands that need only the test agent. Returns the exit code."""
    pi = the_pi(config), setting(config, "agent", "key")
    if args.command == "pair":
        print(agent.pair(*pi))
    elif args.command == "run":
        r = agent.run(*pi, program_line(args.program), args.timeout)
        sys.stdout.write(r.out)
        sys.stdout.flush()
        sys.stderr.write(r.err)
        print("[%s after %.1f s]" % ("TIMEOUT, ended" if r.timeout else "exit code %d" % r.exit,
                                     r.ms / 1000), file=sys.stderr)
        return 1 if r.timeout or r.exit else 0
    elif args.command == "start":
        print(agent.start(*pi, program_line(args.program)))
    elif args.command == "get":
        local = args.local or args.remote.replace("/", "\\").rsplit("\\", 1)[-1]
        data = agent.get(*pi, args.remote)
        agent.save(local, data)
        print("%s: %d bytes" % (local, len(data)))
    elif args.command == "put":
        with open(args.local, "rb") as f:
            data = f.read()
        print("%d bytes written" % agent.put(*pi, data, args.remote))
    elif args.command == "screenshot":
        path = args.file
        if not path:
            folder = os.path.join(REPO, "temp", "screenshots")
            os.makedirs(folder, exist_ok=True)
            path = os.path.join(folder, time.strftime("%Y%m%d-%H%M%S.png"))
        agent.save(path, agent.screenshot(*pi))
        print(path)
    elif args.command == "keys":
        agent.keys(*pi, [agent.parse_chord(chord) for chord in args.chords])
    elif args.command == "type":
        agent.keys(*pi, agent.text_chords(args.text))
    elif args.command == "mouse":
        agent.mouse(*pi, args.action, args.x, args.y)
    else:
        print(agent.command(*pi, args.command))
    return 0


def program_line(words):
    if not words:
        raise BenchError("no program given")
    return subprocess.list2cmdline(words)


def add_agent_parsers(sub):
    for name in ("info", "restart", "pair"):
        sub.add_parser(name)
    p = sub.add_parser("run", help="run a program on the Pi and show its output")
    p.add_argument("--timeout", type=int, default=60,
                   help="seconds until the program is ended (default 60)")
    p.add_argument("program", nargs=argparse.REMAINDER)
    p = sub.add_parser("start", help="start a program on the Pi, do not wait")
    p.add_argument("program", nargs=argparse.REMAINDER)
    p = sub.add_parser("get", help="copy a file from the Pi")
    p.add_argument("remote")
    p.add_argument("local", nargs="?")
    p = sub.add_parser("put", help="copy a file to the Pi")
    p.add_argument("local")
    p.add_argument("remote", help="full path with the file name")
    p = sub.add_parser("screenshot", help="save the desktop as a PNG (default: temp/screenshots)")
    p.add_argument("file", nargs="?")
    p = sub.add_parser("keys", help="press keys, such as: ctrl+esc r enter")
    p.add_argument("chords", nargs="+")
    p = sub.add_parser("type", help="type a text (US keyboard layout)")
    p.add_argument("text")
    p = sub.add_parser("mouse")
    p.add_argument("action", choices=("move", "click", "double", "right", "down", "up"))
    p.add_argument("x", type=int)
    p.add_argument("y", type=int)


def add_boot_arguments(b):
    b.add_argument("bsp", choices=("raspi1", "raspi2"))
    b.add_argument("config", choices=designs.CONFIGS)
    b.add_argument("--design", default=designs.DEFAULT, help="OS design (default %(default)s)")
    b.add_argument("--force", action="store_true", help=FORCE_HELP)
    b.add_argument("--sd", action="store_true",
                   help="do not serve the image, the Pi boots from its SD card")
    b.add_argument("--reset-registry", nargs="?", const="system", choices=("system", "all"),
                   help="start with the image's registry: the system part, or all, which also "
                        "deletes the user profile folders")
    b.add_argument("--cmdline", help="options for cmdline.txt at this boot")
    b.add_argument("--config", dest="config_lines", action="append", metavar="LINE",
                   help="one more line for config.txt at this boot, such as "
                        "display_hdmi_rotate=1; repeatable")
    b.add_argument("--no-video", action="store_true",
                   help="do not record with the capture card")
    b.add_argument("--window", type=int, choices=range(1, 17), metavar="N",
                   help="TFTP blocks sent ahead (default: bench.conf)")
    b.add_argument("--timeout", type=int, default=180,
                   help="seconds from power on until CE must be up (default 180)")
    b.add_argument("--settle", type=int, default=10,
                   help="seconds to keep watching after that (default 10)")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="command", required=True)
    add_agent_parsers(sub)
    agent_commands = set(sub.choices)
    p = sub.add_parser("capture", help="a still or a clip from the HDMI capture card")
    p.add_argument("file", nargs="?", help="default: a new file in temp/screenshots")
    p.add_argument("--seconds", type=int, help="record a clip (.ts) instead of a still")
    p.add_argument("--sound", choices=("hdmi", "line"), default="hdmi",
                   help="sound of the clip: HDMI (default) or the card's analog input")
    p = sub.add_parser("tone", help="play test tones on the Pi and check them on the capture card")
    p.add_argument("--sound", choices=("line", "hdmi"), default="line",
                   help="the card's input (default: line, the analog one)")
    p.add_argument("--seconds", type=int, choices=range(2, 121), default=10, metavar="N",
                   help="length of the part checked for gaps, 2 to 120 (default 10)")
    p.add_argument("--device", type=int, metavar="N",
                   help="output device on the Pi (audiotest lists them; default: the default one)")
    p.add_argument("--player", default="audiotest",
                   help="path of audiotest.exe on the Pi if it is not in the image")
    p = sub.add_parser("play", help="play a part of a video on the Pi and compare the HDMI output")
    p.add_argument("file")
    p.add_argument("--start", type=float, help="seconds into the file (default: a third)")
    for name in ("on", "off", "cycle", "status"):
        p = sub.add_parser(name)
        if name in ("off", "cycle"):
            p.add_argument("--force", action="store_true", help=FORCE_HELP)
    add_boot_arguments(sub.add_parser("boot", help="boot an image and watch it come up"))
    t = sub.add_parser("test", help="boot an image and run tests on it")
    add_boot_arguments(t)
    t.add_argument("--build", choices=("bsp", "full", "makeimg"),
                   help="build in the VM first (full after catalog changes)")
    t.add_argument("--run", action="append", metavar="COMMAND",
                   help="one more test program with its arguments; repeatable")
    t.add_argument("--play", metavar="FILE",
                   help="also play a part of this video and check picture and sound")
    t.add_argument("--test-timeout", type=int, default=120,
                   help="seconds for each test program (default 120)")
    args = ap.parse_args()

    try:
        config = load_config()
        if args.command == "boot":
            return boot(args, config)
        if args.command == "test":
            if args.build and not build(args):
                return 1
            return boot(args, config, with_tests=True)
        if args.command == "capture":
            return capture_command(args, config)
        if args.command == "tone":
            return tone_command(args, config)
        if args.command == "play":
            return play_command(args, config)
        if args.command in agent_commands:
            return agent_command(args, config)
        plug = Plug(config)
        if args.command == "status":
            print("on" if plug.is_on() else "off")
        elif args.command in ("off", "cycle"):
            off_seconds = number(config, "plug", "off_seconds")
            with open_port(config) as port:
                shut_down(config, plug, port, args.force, print)
                plug.set(False)
            if args.command == "cycle":
                time.sleep(off_seconds)
                plug.set(True)
        else:
            plug.set(True)
        return 0
    except (BenchError, agent.AgentError, vmbuild.VmError, designs.DesignError,
            capture.CaptureError, OSError) as e:
        print("bench: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
