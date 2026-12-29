#!/usr/bin/env python3
"""Tone check for bench.py: test tones, and what a recording of them shows.

The tones: left only, right only, then both for some seconds, each channel with
its own frequency. The recording is cut into blocks of 10 ms, in which both
frequencies have whole periods, and level and phase of each are measured per
block. Lost or repeated samples show as a jump of the phase or a wrong length,
gaps as a drop of the level, clicks as energy that is not the tone's. See
docs/automation.md.
"""

import array
import cmath
import math
import struct

import capture

FREQ = (1100, 1700)         # Hz, left and right. Not multiples of 1000: a lost
                            # USB frame (1 ms) must not be a whole period
RATE = 44100                # of the file
AMPLITUDE = 0.5
PAUSE_S = 0.3
SINGLE_S = 1.0              # left only, right only

CHECK_RATE = 48000          # the recording is converted to this
BLOCK = CHECK_RATE // 100   # 10 ms
BLOCK_S = 0.01

MIN_LEVEL_DB = -40          # quieter counts as no sound
MAX_BALANCE_DB = 3
MAX_CROSSTALK_DB = -30
MAX_OFF_PPM = 1000          # of the frequency
MAX_DROP = 0.8              # of the usual level: a gap of 2 ms in a block
MAX_JUMP = 0.15             # radians from block to block: 22 us at 1100 Hz
MAX_REST_DB = -25           # noise and distortion in a block, below the tone
MAX_LENGTH_MS = 5
CLIPPED = 0.98


def make_wav(seconds):
    """44.1 kHz 16-bit stereo, as bytes."""
    samples = array.array("h")

    def add(length, left, right):
        fade = RATE // 500      # 2 ms: no click at the ends
        count = int(length * RATE)
        for i in range(count):
            level = AMPLITUDE * 32767 * min(1, i / fade, (count - i) / fade)
            for on, freq in ((left, FREQ[0]), (right, FREQ[1])):
                samples.append(round(level * math.sin(2 * math.pi * freq * i / RATE)) if on else 0)

    add(PAUSE_S, False, False)
    add(SINGLE_S, True, False)
    add(PAUSE_S, False, False)
    add(SINGLE_S, False, True)
    add(PAUSE_S, False, False)
    add(seconds, True, True)
    add(PAUSE_S, False, False)
    data = samples.tobytes()
    return (b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt "
            + struct.pack("<IHHIIHH", 16, 1, 2, RATE, RATE * 4, 4, 16)
            + b"data" + struct.pack("<I", len(data)) + data)


def _db(ratio):
    return 20 * math.log10(max(ratio, 1e-6))


def _median(values):
    return sorted(values)[len(values) // 2]


class _Channel:
    """tones[f][block]: amplitude and phase of FREQ[f] as a complex number;
    rest[block]: RMS of everything else; mean: DC offset."""

    def __init__(self, samples):
        self.peak = max(max(samples), -min(samples))
        self.mean = sum(samples) / len(samples)
        waves = [[cmath.exp(-2j * math.pi * f * i / CHECK_RATE) for i in range(BLOCK)]
                 for f in FREQ]
        parts = [([w.real for w in wave], [w.imag for w in wave]) for wave in waves]
        self.tones = ([], [])
        self.rest = []
        for start in range(0, len(samples) - BLOCK + 1, BLOCK):
            block = [s - self.mean for s in samples[start:start + BLOCK]]
            power = sum(s * s for s in block) / BLOCK
            for f, (re, im) in enumerate(parts):
                value = complex(sum(map(float.__mul__, block, re)),
                                sum(map(float.__mul__, block, im))) * 2 / BLOCK
                self.tones[f].append(value)
                power -= abs(value) ** 2 / 2
            self.rest.append(math.sqrt(max(power, 0)))


def _read(path):
    out, err = capture._ffmpeg(["-i", path, "-vn", "-ac", "2", "-ar", str(CHECK_RATE),
                                "-f", "f32le", "pipe:1"])
    samples = array.array("f", out[:len(out) // 8 * 8])
    if len(samples) < 2 * CHECK_RATE:
        raise capture.CaptureError("no sound in the recording " + err.strip()[-200:])
    return [_Channel(list(samples[c::2])) for c in (0, 1)]


def _runs(on):
    """(first, end) of the runs of True that last at least 0.3 s, with holes of
    up to 0.15 s filled: a gap in a tone does not split it."""
    runs = []
    for i, value in enumerate(on):
        if value:
            if runs and i - runs[-1][1] <= 15:
                runs[-1][1] = i + 1
            else:
                runs.append([i, i + 1])
    return [(a, b) for a, b in runs if b - a >= 30]


def _unwrap(step):
    return (step + math.pi) % (2 * math.pi) - math.pi


def _steady(name, channel, f, first, end, seconds, lines, problems):
    """The part with both tones: level, frequency, gaps, jumps, clicks, length."""
    values = channel.tones[f][first:end]
    level = _median([abs(v) for v in values])
    # The blocks at the ends count by their level. The fades take 2 ms
    ends = channel.tones[f][max(0, first - 2):first + 2] + channel.tones[f][end - 2:end + 2]
    length = sum(min(1, abs(v) / level) for v in ends) + len(values) - 4
    off_ms = (length * BLOCK_S - seconds) * 1000 + 2
    inner = values[2:-2]
    steps = [_unwrap(cmath.phase(b) - cmath.phase(a)) if abs(a) and abs(b) else math.pi
             for a, b in zip(inner, inner[1:])]
    usual = _median(steps)
    ppm = usual / (2 * math.pi * BLOCK_S) / FREQ[f] * 1e6
    jumps = [i for i, s in enumerate(steps) if abs(_unwrap(s - usual)) > MAX_JUMP]
    drops = [i for i, v in enumerate(inner) if abs(v) < MAX_DROP * level]
    # The other tone is not noise here: it is measured as crosstalk
    rest = channel.rest[first + 2:end - 2]
    noise = _db(_median(rest) * math.sqrt(2) / level)
    clicks = [i for i, r in enumerate(rest) if _db(r * math.sqrt(2) / level) > MAX_REST_DB]
    lines.append("%-5s %5.1f dBFS, %d Hz %+.0f ppm, noise and distortion %.0f dB, length %+.1f ms"
                 % (name, _db(level), FREQ[f], ppm, noise, off_ms))
    if abs(ppm) > MAX_OFF_PPM:
        problems.append("%s: the frequency is %.1f Hz instead of %d"
                        % (name, FREQ[f] * (1 + ppm / 1e6), FREQ[f]))
    if abs(off_ms - 1000 * seconds * -ppm / 1e6) > MAX_LENGTH_MS:
        problems.append("%s: the tone is %+.1f ms too long or short" % (name, off_ms))
    for what, where in (("gaps", drops), ("jumps", jumps), ("clicks or noise", clicks)):
        if where:
            problems.append("%s: %s in %d blocks of 10 ms, at %s s" % (
                name, what, len(where), ", ".join("%.2f" % ((i + 2) * BLOCK_S) for i in where[:5])))


def check(path, seconds):
    """Compares a recording with make_wav(seconds). Returns the lines to show
    and the list of problems."""
    left, right = channels = _read(path)
    loudest = [max(abs(c.tones[f][i]) for c in channels for f in (0, 1))
               for i in range(len(left.rest))]
    top = sorted(loudest)[int(len(loudest) * 0.98)]
    if _db(top) < MIN_LEVEL_DB:
        return [], ["no tone in the recording (%.0f dBFS)" % _db(top)]
    runs = _runs([v > top / 4 for v in loudest])
    if len(runs) != 3:
        return [], ["%d tones instead of 3 (at %s s)" % (
            len(runs), ", ".join("%.1f-%.1f" % (a * BLOCK_S, b * BLOCK_S) for a, b in runs))]

    lines, problems = [], []
    levels = []
    for f, (name, wanted, other) in enumerate((("left", left, right), ("right", right, left))):
        a, b = runs[f]
        own, wrong = (_median([abs(v) for v in c.tones[f][a + 2:b - 2]]) for c in (wanted, other))
        levels.append(own)
        crosstalk = _db(wrong / max(own, 1e-6))
        lines.append("%s only: %.0f dB of it on the other channel" % (name, crosstalk))
        if crosstalk > 10:
            problems.append("the %s tone is on the other channel" % name)
        elif crosstalk > MAX_CROSSTALK_DB:
            problems.append("the %s tone is on both channels" % name)
    if any("tone is on" in p for p in problems):
        return lines, problems
    balance = _db(levels[0] / levels[1])
    if abs(balance) > MAX_BALANCE_DB:
        problems.append("left is %+.1f dB against right" % balance)
    for f, (name, c) in enumerate((("left", left), ("right", right))):
        _steady(name, c, f, runs[2][0], runs[2][1], seconds, lines, problems)
        if c.peak > CLIPPED:
            problems.append("%s: the input is overdriven, lower the volume" % name)
    return lines, problems
