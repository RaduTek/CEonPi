#!/usr/bin/env python3
"""Capture serial output into ../bootlog.txt (relative to this script).

Usage: python serlog.py COM5 [--baud 115200] [--out PATH] [--rtscts]

Every complete line is appended with its own open/write/close, so the log
file is never held open: it can be cleared or deleted while this runs.
Reconnects automatically if the port disappears (USB adapter unplugged).
Needs pyserial (pip install pyserial).
Keys: Ctrl+D clears the log file and the terminal, Ctrl+C stops.
"""

import argparse
import os
import sys
import time

import serial

DEFAULT_OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           os.pardir, "bootlog.txt")

CTRL_D = "\x04"


class Keys:
    """Non-blocking single-key reads from the console."""

    def __init__(self):
        self.old = None
        if os.name == "nt":
            import msvcrt
            self.msvcrt = msvcrt
        elif sys.stdin.isatty():
            import termios
            import tty
            self.termios = termios
            self.old = termios.tcgetattr(sys.stdin)
            tty.setcbreak(sys.stdin.fileno())  # keeps Ctrl+C as SIGINT

    def get(self):
        if os.name == "nt":
            if self.msvcrt.kbhit():
                return self.msvcrt.getwch()
            return None
        if self.old is None:
            return None
        import select
        if select.select([sys.stdin], [], [], 0)[0]:
            return sys.stdin.read(1)
        return None

    def restore(self):
        if self.old is not None:
            self.termios.tcsetattr(sys.stdin, self.termios.TCSADRAIN, self.old)


def retry_file_op(path, mode, text):
    # The file may be briefly locked by an editor saving it; retry a little.
    for _ in range(20):
        try:
            with open(path, mode, encoding="utf-8", newline="\r\n") as f:
                f.write(text)
            return True
        except OSError:
            time.sleep(0.05)
    print("serlog: could not write to %s" % path, file=sys.stderr)
    return False


def append_line(path, line):
    retry_file_op(path, "a", line + "\n")


def clear_all(path):
    os.system("cls" if os.name == "nt" else "clear")
    if retry_file_op(path, "w", ""):
        print("serlog: cleared %s" % path, file=sys.stderr)


def handle_keys(keys, path):
    while True:
        k = keys.get()
        if k is None:
            return
        if k == CTRL_D:
            clear_all(path)


def capture(port, path, keys):
    pending = b""
    last_rx = time.monotonic()
    while True:
        handle_keys(keys, path)
        data = port.read(4096)
        now = time.monotonic()
        if data:
            pending += data
            last_rx = now
            while b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                line = raw.rstrip(b"\r").decode("utf-8", errors="replace")
                print(line, flush=True)
                append_line(path, line)
        elif pending and now - last_rx > 1.0:
            # Flush a partial line (e.g. a prompt) after 1 s of silence.
            line = pending.rstrip(b"\r").decode("utf-8", errors="replace")
            pending = b""
            print(line, flush=True)
            append_line(path, line)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("port", help="serial port, e.g. COM5 or /dev/ttyUSB0")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default=DEFAULT_OUT, help="log file (default ../bootlog.txt)")
    ap.add_argument("--rtscts", action="store_true", help="hardware flow control")
    args = ap.parse_args()
    path = os.path.normpath(args.out)

    print("serlog: %s @ %d -> %s (Ctrl+D clears, Ctrl+C stops)"
          % (args.port, args.baud, path), file=sys.stderr)
    keys = Keys()
    waiting = False
    try:
        while True:
            try:
                with serial.Serial(args.port, args.baud, timeout=0.2,
                                   rtscts=args.rtscts) as port:
                    print("serlog: port open", file=sys.stderr)
                    waiting = False
                    capture(port, path, keys)
            except serial.SerialException as e:
                if not waiting:
                    print("serlog: %s; retrying..." % e, file=sys.stderr)
                    waiting = True
                for _ in range(10):
                    handle_keys(keys, path)
                    time.sleep(0.1)
    except KeyboardInterrupt:
        print("\nserlog: stopped", file=sys.stderr)
    finally:
        keys.restore()


if __name__ == "__main__":
    main()
