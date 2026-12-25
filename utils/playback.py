#!/usr/bin/env python3
"""Playback check for bench.py: compares a recording with the clip played.

An excerpt of the clip is played by ceplayer on the Pi and recorded with the
capture card. Picture and sound of the recording are then looked for in the
excerpt, which gives a match and the time difference of each. See
docs/automation.md.
"""

import array
import math
import operator
import os
import re

import capture

GRID = (32, 24)             # pictures are compared at this size, gray
REC_FPS, CLIP_FPS = 5, 25
LEAD_S = 3                  # from starting the player to the part compared
TAIL_S = 2                  # of the excerpt that is not compared
ENVELOPE_HZ = 100           # loudness values per second
MAX_SYNC_S = 1.0            # sound is looked for this far from the picture
KEY_COLOUR = ((16, 18), (0, 0), (16, 18))   # vcvrend's colour key, red green blue

MIN_PICTURE = 0.8           # average correlation of the pictures
MIN_GOOD = 0.9              # part of the pictures that match on their own ...
GOOD_PICTURE = 0.6          # ... which means at least this correlation
MIN_SOUND = 0.5
SILENCE = 30                # average level (of 32768)
CARD_DELAY_MS = 260         # the capture setup records the sound this late (docs/automation.md)
MAX_OFF_SYNC_MS = 150


class PlaybackError(Exception):
    """The playback was not good."""


def duration(path):
    _, err = capture._ffmpeg(["-loglevel", "info", "-i", path])
    m = re.search(r"Duration: (\d+):(\d+):([\d.]+)", err)
    if not m or " Video: " not in err or " Audio: " not in err:
        raise capture.CaptureError("%s: not a file with picture and sound" % path)
    return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + float(m.group(3))


def excerpt(path, out, seconds, start=None):
    """Cuts without re-encoding, so the Pi decodes the original data."""
    total = duration(path)
    if start is None:
        start = max(0, min(total / 3, total - seconds - 1))
    _, err = capture._ffmpeg(["-ss", "%.2f" % start, "-i", path, "-t", str(seconds),
                              "-map", "0:v:0", "-map", "0:a:0", "-c", "copy",
                              "-map_metadata", "-1", "-movflags", "+faststart", out])
    if not os.path.isfile(out) or duration(out) < LEAD_S + TAIL_S + 3:
        raise capture.CaptureError("cannot cut the excerpt: " + err.strip()[-200:])


def find_video(width, height, pixels):
    """Where the colour key is on an agent screenshot (agent.capture): left,
    top, width, height as parts of the screen. None if there is no video."""
    stride = (width * 3 + 3) & ~3
    (r0, r1), (g0, g1), (b0, b1) = KEY_COLOUR
    step = 4
    rows, columns = [], {}
    for y in range(0, height, step):
        row = pixels[(height - 1 - y) * stride:][:width * 3]
        hits = [x for x in range(0, width, step)
                if b0 <= row[x * 3] <= b1 and g0 <= row[x * 3 + 1] <= g1
                and r0 <= row[x * 3 + 2] <= r1]
        if len(hits) * step >= 64:
            rows.append(y)
            for x in hits:
                columns[x] = columns.get(x, 0) + 1
    xs = [x for x, n in columns.items() if n >= len(rows) / 2]
    if len(rows) * step < 48 or not xs:
        return None
    left, top = min(xs), rows[0]
    return (left / width, top / height, (max(xs) + step - left) / width,
            (rows[-1] + step - top) / height)


def _normal(values):
    """Average 0, length 1: the sum of products is then the correlation."""
    mean = sum(values) / len(values)
    v = [x - mean for x in values]
    length = math.sqrt(sum(x * x for x in v))
    return [x / length for x in v] if length > 1e-6 else [0.0] * len(v)


def _dot(a, b):
    return sum(map(operator.mul, a, b))


def _pictures(path, fps, box=None):
    chain = "fps=%d:start_time=0,scale=%d:%d:flags=area,format=gray" % ((fps,) + GRID)
    if box:
        chain = "crop=iw*%.5f:ih*%.5f:iw*%.5f:ih*%.5f," % (box[2], box[3], box[0], box[1]) + chain
    out, _ = capture._ffmpeg(["-i", path, "-an", "-vf", chain, "-f", "rawvideo", "pipe:1"])
    n = GRID[0] * GRID[1]
    return [_normal(out[i:i + n]) for i in range(0, len(out) - n + 1, n)]


def _loudness(path):
    rate = 8000
    out, _ = capture._ffmpeg(["-i", path, "-vn", "-af", "aresample=async=1:first_pts=0",
                              "-ac", "1", "-ar", str(rate), "-f", "s16le", "pipe:1"])
    samples = array.array("h", out[:len(out) // 2 * 2])
    n = rate // ENVELOPE_HZ
    return [sum(map(abs, samples[i:i + n])) / n for i in range(0, len(samples) - n + 1, n)]


def compare(recording, clip, box, started):
    """recording: one segment of the capture; started: when in it the player
    was started (seconds). Returns the measured values; raises PlaybackError."""
    clip_pictures = _pictures(clip, CLIP_FPS)
    pictures = _pictures(recording, REC_FPS, box)
    first = int((started + LEAD_S) * REC_FPS)
    count = int((len(clip_pictures) / CLIP_FPS - LEAD_S - TAIL_S) * REC_FPS)
    part = pictures[first:first + count]
    if len(part) < count * 0.9:
        raise capture.CaptureError("the recording is too short (%d of %d pictures)"
                                   % (len(part), count))
    step = CLIP_FPS // REC_FPS
    best = (-2, 0)
    for shift in range(len(clip_pictures) - (len(part) - 1) * step):
        score = sum(_dot(p, clip_pictures[shift + i * step]) for i, p in enumerate(part))
        best = max(best, (score / len(part), shift))
    picture, shift = best
    good = sum(_dot(p, clip_pictures[shift + i * step]) >= GOOD_PICTURE
               for i, p in enumerate(part)) / len(part)
    result = {"picture": round(picture, 3), "pictures_good": round(good, 3),
              "seconds": round(len(part) / REC_FPS, 1)}
    if picture < MIN_PICTURE or good < MIN_GOOD:
        raise PlaybackError("the picture is not the clip's or stands still (match %.2f, "
                            "%.0f %% of the pictures)" % (picture, good * 100))

    # The same moment in the recording and in the clip, by the picture
    start = first * ENVELOPE_HZ // REC_FPS
    middle = shift * ENVELOPE_HZ // CLIP_FPS
    heard = _loudness(recording)[start:start + len(part) * ENVELOPE_HZ // REC_FPS]
    level = sum(heard) / len(heard) if heard else 0
    result["level"] = round(level)
    if level < SILENCE:
        raise PlaybackError("no sound (picture is good, match %.2f)" % picture)
    wanted = _loudness(clip)
    heard = _normal(heard)
    best = (-2, 0)
    limit = int(MAX_SYNC_S * ENVELOPE_HZ)
    for delta in range(-limit, limit + 1):
        i = middle + delta
        if i >= 0 and i + len(heard) <= len(wanted):
            best = max(best, (_dot(heard, _normal(wanted[i:i + len(heard)])), delta))
    result["sound"] = round(best[0], 3)
    result["sound_ahead_ms"] = best[1] * 1000 // ENVELOPE_HZ + CARD_DELAY_MS
    if best[0] < MIN_SOUND:
        raise PlaybackError("the sound is not the clip's (match %.2f; picture is good)" % best[0])
    if abs(result["sound_ahead_ms"]) > MAX_OFF_SYNC_MS:
        raise PlaybackError("sound and picture are %d ms apart" % result["sound_ahead_ms"])
    return result
