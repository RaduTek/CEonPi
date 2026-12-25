#!/usr/bin/env python3
"""Client for testagent.exe on the Pi (platform/raspi/src/apps/testagent).

One command per TCP connection; the protocol is described in testagent.cpp.
Used by bench.py; see docs/automation.md. Standard library only.
"""

import collections
import contextlib
import os
import re
import socket
import struct
import zlib

PORT = 5710
LINE_MAX = 1000             # the agent takes 1023 bytes
CHORDS_PER_COMMAND = 50

# Virtual key codes by name; letters and digits are their own code
KEYS = {
    "backspace": 0x08, "tab": 0x09, "enter": 0x0D, "shift": 0x10, "ctrl": 0x11, "alt": 0x12,
    "esc": 0x1B, "space": 0x20, "pageup": 0x21, "pagedown": 0x22, "end": 0x23, "home": 0x24,
    "left": 0x25, "up": 0x26, "right": 0x27, "down": 0x28, "insert": 0x2D, "delete": 0x2E,
    "win": 0x5B, "menu": 0x5D,
}
KEYS.update(("f%d" % n, 0x6F + n) for n in range(1, 25))

# Characters on the US keyboard layout: (virtual key, with shift)
CHARS = {" ": (0x20, False), "\n": (0x0D, False), "\t": (0x09, False)}
CHARS.update((c, (ord(c), False)) for c in "0123456789")
CHARS.update((c.lower(), (ord(c), False)) for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ")
CHARS.update((c, (ord(c), True)) for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ")
CHARS.update((c, (0x30 + n, True)) for n, c in enumerate(")!@#$%^&*("))
for _vk, _pair in ((0xBA, ";:"), (0xBB, "=+"), (0xBC, ",<"), (0xBD, "-_"), (0xBE, ".>"),
                   (0xBF, "/?"), (0xC0, "`~"), (0xDB, "[{"), (0xDC, "\\|"), (0xDD, "]}"),
                   (0xDE, "'\"")):
    CHARS[_pair[0]] = (_vk, False)
    CHARS[_pair[1]] = (_vk, True)

RunResult = collections.namedtuple("RunResult", "exit timeout ms out err")


class AgentError(Exception):
    """No agent, or it refused."""


class NotPaired(AgentError):
    """The agent has no key yet."""


class NoSuchProgram(AgentError):
    """The program to run is not on the Pi."""


def _reply(f, address):
    text = f.readline(300).decode("utf-8", errors="replace").strip()
    if text != "OK" and not text.startswith("OK "):
        kind = NoSuchProgram if "start the program (error 2)" in text else AgentError
        raise kind("%s: %s" % (address, text or "no answer"))
    return text[3:]


@contextlib.contextmanager
def _connection(address, make_line, timeout, reply_timeout=None):
    """Sends one command; gives the socket, its reader and the agent's answer."""
    connected = False
    try:
        with socket.create_connection((address, PORT), timeout=timeout) as s:
            connected = True
            # Notices within about 25 s when the Pi restarts or hangs during "run"
            s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 5)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 2)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 10)
            f = s.makefile("rb")
            hello = f.readline(200).decode("ascii", errors="replace").split()
            if len(hello) != 3 or hello[:2] != ["CEonPi-agent", "1"]:
                raise AgentError("%s: not a test agent (or another version)" % address)
            line = make_line(hello[2] == "paired").encode("utf-8")
            if len(line) > LINE_MAX or b"\n" in line or b"\r" in line:
                raise AgentError("the command is too long or has a line break")
            s.sendall(line + b"\r\n")
            s.settimeout(reply_timeout or timeout)
            answer = _reply(f, address)
            s.settimeout(timeout)
            yield s, f, answer
    except OSError as e:
        raise AgentError("%s: %s (%s)" % (
            address, "connection to the test agent lost" if connected else "no test agent", e))


def _with_key(address, key, text):
    def line(paired):
        if not paired:
            raise NotPaired("%s: the agent has no key yet: bench.py pair" % address)
        return "%s %s" % (key, text)
    return line


def _values(answer):
    return dict(item.split("=", 1) for item in answer.split() if "=" in item)


def _read(f, size, address):
    data = f.read(size)
    if len(data) != size:
        raise AgentError("%s: got only %d of %d bytes" % (address, len(data), size))
    return data


def command(address, key, text, timeout=5):
    """Runs a command that has a one-line answer; returns the agent's text."""
    with _connection(address, _with_key(address, key, text), timeout) as (_, _, answer):
        return answer


def pair(address, key, timeout=5):
    """Gives a new agent its key."""
    def line(paired):
        if paired:
            raise AgentError("%s: the agent already has a key" % address)
        return "PAIR %s" % key
    with _connection(address, line, timeout) as (_, _, answer):
        return answer


def info(address, key, timeout=5):
    """uptime_ms, desktop (0/1) and build of the agent, as strings."""
    head, _, build = command(address, key, "info", timeout).partition(" build=")
    values = _values(head)
    values["build"] = build
    return values


def run(address, key, command_line, seconds=60):
    """Runs a program to its end. Output is text in CE's ANSI code page."""
    line = _with_key(address, key, "run %d %s" % (seconds, command_line))
    with _connection(address, line, 10, seconds + 15) as (_, f, answer):
        v = _values(answer)
        # Programs that write "\r\n" themselves end their lines with "\r\r\n"
        out, err = (re.sub("\r+\n", "\n", _read(f, int(v[name]), address)
                           .decode("cp1252", errors="replace")) for name in ("out", "err"))
    return RunResult(int(v["exit"]), v["timeout"] == "1", int(v["ms"]), out, err)


def start(address, key, command_line):
    return command(address, key, "start " + command_line, 10)


def get(address, key, path):
    with _connection(address, _with_key(address, key, "get " + path), 10) as (_, f, answer):
        return _read(f, int(_values(answer)["size"]), address)


def put(address, key, data, path):
    line = _with_key(address, key, "put %d %s" % (len(data), path))
    with _connection(address, line, 10) as (s, f, _):
        s.settimeout(60)            # sendall counts this for the whole block
        for i in range(0, len(data), 65536):
            s.sendall(data[i:i + 65536])
        return int(_reply(f, address))


def png(width, height, pixels):
    """A PNG file from the agent's pixels (BGR, padded rows, bottom row first)."""
    stride = (width * 3 + 3) & ~3
    rows = bytearray()
    for y in range(height - 1, -1, -1):
        row = pixels[y * stride:y * stride + width * 3]
        rgb = bytearray(len(row))
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::3], row[1::3], row[0::3]
        rows += b"\0" + rgb

    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data)))
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def capture(address, key):
    """The desktop: width, height, pixels as png() takes them."""
    with _connection(address, _with_key(address, key, "screenshot"), 20) as (_, f, answer):
        v = {name: int(value) for name, value in _values(answer).items()}
        return v["width"], v["height"], _read(f, v["size"], address)


def is_blank(width, height, pixels):
    """True if the whole picture has one colour."""
    stride = (width * 3 + 3) & ~3
    row = pixels[:3] * width
    return all(pixels[y * stride:y * stride + width * 3] == row for y in range(height))


def screenshot(address, key):
    """The desktop as a PNG file."""
    return png(*capture(address, key))


def parse_chord(text):
    """"ctrl+esc" -> [0x11, 0x1B]; names from KEYS, one character, or 0x.."""
    codes = []
    for name in text.split("+"):
        low = name.lower()
        if low in KEYS:
            codes.append(KEYS[low])
        elif re.fullmatch("0x[0-9a-f]{1,2}", low):
            codes.append(int(low, 16))
        elif len(low) == 1 and low in CHARS and not CHARS[low][1]:
            codes.append(CHARS[low][0])
        else:
            raise AgentError("unknown key '%s' in '%s'" % (name, text))
    if len(codes) > 4:
        raise AgentError("more than 4 keys in '%s'" % text)
    return codes


def text_chords(text):
    """Key presses that write a text on the US keyboard layout."""
    chords = []
    for c in text.replace("\r\n", "\n"):
        if c not in CHARS:
            raise AgentError("cannot type the character %r" % c)
        vk, shift = CHARS[c]
        chords.append([KEYS["shift"], vk] if shift else [vk])
    return chords


def keys(address, key, chords):
    """Presses the chords (lists of virtual key codes) one after the other."""
    for i in range(0, len(chords), CHORDS_PER_COMMAND):
        part = chords[i:i + CHORDS_PER_COMMAND]
        command(address, key,
                "keys " + " ".join("+".join("%02X" % vk for vk in chord) for chord in part), 10)


def mouse(address, key, action, x, y):
    command(address, key, "mouse %s %d %d" % (action, x, y))


def save(path, data):
    """Writes a file, but never through a half-finished one."""
    temp = path + ".part"
    with open(temp, "wb") as f:
        f.write(data)
    os.replace(temp, path)
