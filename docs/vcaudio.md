# VideoCore audio driver (`vcaudio`, HDMI + analog)

Audio output over **HDMI** or the **3.5 mm jack**, both played by the VideoCore firmware. The ARM
cannot drive the HDMI audio hardware itself: the firmware owns it and offers an audio service,
**'AUDS'**, over VCHIQ (the service Linux `snd-bcm2835` and FreeBSD `bcm2835_audio.c` use), which
also plays on the jack. `vcaudio.dll` is a PDD under Microsoft's wave MDD (as `pwmaudio`, see
[audio.md](audio.md)) that sends the PCM to that service through `vchiq.dll` (see
[hwdecode.md](hwdecode.md)). By default it picks the output itself: HDMI when the display runs in
HDMI mode, else the jack (asked from the firmware's TV service).

The PWM driver (`pwmaudio`, analog only) remains the choice for images without VCHIQ; the two are a
choose-one catalog group.

> Auto output (2026-12-01): **verified** on a Pi 1 Model B: HDMI mode -> HDMI, DVI mode and
> composite -> the jack. Catalog item renamed from "HDMI audio" to "Audio: VideoCore (HDMI +
> analog)" (`BSP_HDMIAUDIO` -> `BSP_VCAUDIO`, `SYSINTR_HDMIAUDIO` -> `SYSINTR_VCAUDIO`,
> `docs/hdmiaudio.md` -> this file).

> Status (2026-12-01, Pi 1 Model B, HDMI TV): **working.** The first design locked up the software
> mixer on short, quick sounds (volume tray); the rewrite on the pwmaudio model (clock thread in
> place of the DMA interrupt, see Software design) is verified: 182 sounds from the volume tray
> slider dragged as fast as possible and keyboard arrows, no lock-up, no `WaitForBuffer failed`, no
> `runaway preroll loop`, 0 stalls, 0 send errors. Not yet re-checked on the rewrite: `audiotest`,
> CEPlayer, the test tone, analog as device 1. The test history below explains the design.

### Fifth test (2026-12-01): the rewrite (verified)

- Volume tray slider and keyboard arrows as fast as possible: audio keeps working. Busiest 10 s:
  631 writes (1.89 MB), 708 COMPLETEs (1.23 MB), longest gap 593 ms, 0 stalls; about one tick per
  5 ms of sound (e.g. 22 ticks for a ~230 ms ding).
- The mixer resets the device at the end of each sound (`waveOutReset` -> STOP: `0 queued` at every
  close, hundreds of "foreign" COMPLETEs afterwards): the firmware drops what it still held, at most
  the 120 ms window, mostly the mixer's trailing silence (pwmaudio drops its ~93 ms ring the same
  way).

### Observed in the first test (2026-12-01)

- **Registry `Order` is hex.** vchiq's `dword:28` is 40, pwmaudio's `dword:30` is 48; vcaudio at
  `dword:1D` (29) loaded first, so the test tone found no `VCQ1:` (error 55). Now `dword:2C` (44).
  `VCQ_Open` waits up to 10 s for VCHIQ to connect, so loading after vchiq is enough.
- AUDS v2 accepted at once (`AUDS connected (version 2), 3 ms`), CONTROL/CONFIG result 0.
- COMPLETE counts are small and uneven (224, 1536, 1776, 3600 bytes) while 12-24 KB were queued:
  the firmware reports in pieces, not per WRITE. The cookies come back as sent.
- The mixer's buffers are 4096 bytes. (I first read the log as the mixer keeping the device open;
  the second test showed it opens and closes it per sound, see below.) "Only the end heard" of the
  boot sound fits the HDMI sink locking on to audio after the firmware starts sending it
  (assumption; only one display does it).

### Second test (2026-12-01): order fixed, warm-up, no STOP at close

- Warm-up works (`1000 ms of silence sent in 1027 ms`, on its own thread: boot is not delayed). The
  cut boot sound happens with only one of three displays; the other two play it whole.
- The software mixer opens and closes the device for every sound (each volume-tray "ding").
  At each close the firmware had not yet reported ~23 KB (`23440`, `22784`, `22976 queued`).
- **Lock-up** after a few quick dings: `SwMixer: WaitForBuffer failed` for ever, the volume tray
  frozen (it waits for the mixer). No COMPLETE came any more for the new stream. Cause (inferred):
  the byte count was reset at every stream start although the firmware still held the previous
  sound's ~23 KB; a sound right after another pushed ~47 KB, presumably more than the firmware
  buffers, so data was dropped and never reported, and the driver waited for reports for ever.
  Fixed by the cross-stream count and the stall watchdog (Software design; not yet tested).

### Third test (2026-12-01): cross-stream count + stall watchdog

- The lock-up remains (Release needs faster clicking than Checked). But every close showed
  `0 queued` and no stall was ever logged: the driver had credit and nothing was out at the firmware
  when it hung. So the credit theory above was wrong (or not the whole story): the mixer's buffers
  sat in the MDD and the PDD was not called. Two candidates: a lost wake-up of the MDD's IST, or the
  IST blocked inside a send to vchiq (`vchiq_queue_message` waits when the firmware does not take
  the service's messages; it would hold the MDD lock).
- Added (not yet tested): a **periodic wake** of the MDD every 100 ms while a stream is open (it
  logs `the periodic wake found work: a wake-up was lost (n)` when it rescued one), **send timing**
  (`sending X to the firmware has been blocked for N ms`, `sending X took N ms`), and the verbose
  statistics now also log a period in which nothing came back (writes vs completes).

### Fourth test (2026-12-01): periodic wake + send timing

- Broke on the first sound at boot: only the mixer's first buffer (4096 bytes, 2 writes) was ever
  sent; the firmware played it and reported running empty (`0x40000240`). The periodic wake was on
  (`tick 1`) but never found work, and no send was blocked. So either the MDD's IST no longer runs,
  or it runs and the mixer's next buffers never reached the driver. (The `blocked for 4294967295 ms`
  line was a race in the check, fixed.)
- Added (not yet tested): counters printed under the 10 s statistics line (raises, IST runs,
  START/CONTINUE/ENDOFDATA/STOP, open/close, PDD state bits) and an IST liveness check
  (`the MDD's IST has not run for N wake-ups`). Not run: replaced by the rewrite.

### Why the first design failed, and the rewrite

pwmaudio never had these problems because a DMA interrupt drives it: the MDD's IST runs every
~5.8 ms whatever happens, buffers go back at the pace of playback (a ~93 ms ring), and never inside
the mixer's own `waveOutWrite`. The first vcaudio had no clock: it woke the MDD from inside
`WPDM_START` (so buffers went back while the mixer was still in its write call), on firmware
reports (which stop when the firmware has nothing), and from a timer patch. Buffers came back in
bursts far faster than real time (the mixer's `runaway preroll loop` at every stream start, never
seen with pwmaudio), firmware sends ran under the MDD's lock, and one missed wake-up stopped the
stream for good. The rewrite copies pwmaudio's structure (Software design below).

### Destinations (2026-12-01, verified)

- `Destination`=1: the firmware plays on the 3.5 mm jack (its own PWM output), with or without
  `hdmi_drive` in `config.txt`. Built without the analog item (`BSP_AUDIO`).
- `Destination`=0 ("auto"): the firmware answers CONTROL with result 0, CONFIG with 0, and then plays
  nothing on either output (three boots, also with `hdmi_drive=2`, on the display where 2 plays).
  The firmware's auto routing does not work on this firmware (Nov 2026 `13c4219f`). Current
  Raspberry Pi Linux no longer uses it either (fixed "HDMI"/"Headphones" devices); FreeBSD (2015)
  did. So the driver does its own auto (below) and never sends 0.

### Auto output (2026-12-01, verified)

Observed `GET_STATE` words (Pi 1 Model B, firmware Nov 2026 `13c4219f`):

| Display | State | Flags | Route |
|---|---|---|---|
| HDMI TV | `0x12000a` | `HDMI` 0x08, `ATTACHED` 0x02, `SDTV_ATTACHED` 0x20000, `SDTV_CP_INACTIVE` 0x100000 | HDMI |
| `hdmi_drive=1` | `0x120006` | `DVI` 0x04, `ATTACHED` 0x02, same SDTV bits | jack |
| composite (NTSC) | `0x140001` | `UNPLUGGED` 0x01, `SDTV_NTSC` 0x40000, `SDTV_CP_INACTIVE` 0x100000 | jack |

The SDTV bits are set even while HDMI runs, so only the `HDMI` bit may decide. CONTROL and CONFIG
answered 0 for both destinations.


`Destination`=0 (the default) is the driver's own auto. At every `waveOutOpen` (the mixer opens the
device per sound) `tvsv.cpp` asks the firmware's TV service: service 'TVSV' version 1 (from
userland `vc_tvservice_defs.h`, `vc_hdmi.h`, `vc_vchi_tvservice.c`, BSD), request = the 32-bit
command `VC_TV_GET_STATE` (0) without a display id, reply = 16 bytes (state, width, height,
rate/scan mode). State flag `VC_HDMI_HDMI` (0x08) -> HDMI, anything else (`VC_HDMI_DVI` 0x04,
`UNPLUGGED` 0x01, `ATTACHED` 0x02, composite: `VC_SDTV_NTSC` 0x40000 / `VC_SDTV_PAL` 0x80000 from
`vc_sdtv.h`) -> the jack. Composite video carries no audio; the TV's audio input takes the jack
(on the B+/A+ the same TRRS jack as the video). The Pi Zero has neither a jack nor audio on
composite. A changed output goes out as STOP, CONTROL, CONFIG,
START (as a format change); if the TV service does not answer, the last choice stays (initially
HDMI). Logged once per change: `VCAUD: display state 0x8 (HDMI mode): audio to HDMI`. Test by
forcing the mode in `config.txt`: `hdmi_drive=1` (DVI) and `hdmi_drive=2` (HDMI).

## Enabling it

- OS design: **Waveform Audio** (`SYSGEN_AUDIO`, selected by the item).
- BSP catalog items: **VideoCore VCHIQ interface** (`BSP_VCHIQ`) and **Audio: VideoCore (HDMI +
  analog)** (`BSP_VCAUDIO`). The PWM item **Audio: analog only** (`BSP_AUDIO`) is in the same
  choose-one group (both drive the jack's PWM); if both variables are set anyway, `platform.bib` /
  `platform.reg` take vcaudio.
- The OAL must be rebuilt once (`src\oal`): the driver needs the software SysIntr
  `SYSINTR_VCAUDIO`.
- `platform.reg` changes need **Copy Files to Release Directory** before makeimg, and with
  `BSP_SDROOT` the card's `\Windows\Registry` hive deleted.
- HDMI audio needs a real HDMI link (TV, monitor with speakers). Through an HDMI-to-DVI adapter, or
  when the firmware runs the display in DVI mode, auto plays on the jack instead; `hdmi_drive=2` in
  `config.txt` forces HDMI mode.

## Protocol

Wire format `src\INC\vcaudiodefs.h` (from Raspberry Pi userland
`vc_vchi_audioserv_defs.h`, BSD; behaviour from FreeBSD `bcm2835_audio.c`, BSD; Linux was only read).

| Message | Direction | Answer | Use |
|---|---|---|---|
| OPEN | ARM->VC | none | once per service connection |
| CONTROL {volume, dest} | ARM->VC | RESULT | volume 0 (= 0 dB, 1/256 dB attenuation units), dest 0 auto / 1 analog / 2 HDMI |
| CONFIG {channels, rate, bps} | ARM->VC | RESULT | per format |
| START / STOP {draining} | ARM->VC | none | START once and left running; STOP (draining 0) only for pause/reset and a format change |
| WRITE {count, cookie x2, max_packet} + data | ARM->VC | COMPLETE later | data inline, messages of up to 4000 bytes (service version 2+) |
| CLOSE | ARM->VC | RESULT | driver unload |
| COMPLETE {count, cookies} | VC->ARM | - | `count & 0xFFFF` bytes consumed; bit 30 = firmware ran empty |

The service is opened as version 2, minimum 2: version 1 needed bulk transfers, which `VCQ1:` does
not offer.

## Software design

```
applications -> waveapi.dll + software mixer (44.1 kHz 16-bit stereo, open/close per sound)
  -> vcaudio.dll
       wavemdd.lib   Microsoft wave MDD (prebuilt): WAV_* entry points, WAVEHDR queue, IST
       wavepdd.cpp   our PDD: clock thread, ring, window, formats, volume, MDD states, test tone
       auds.cpp      AUDS client: VCQ1: handle, service, receive thread, byte count
         -> vchiq.dll (VCQ1:) -> VideoCore firmware -> HDMI
```

The structure is pwmaudio's, with a **clock thread** in place of the DMA interrupt:

| pwmaudio | vcaudio |
|---|---|
| DMA interrupt every ~5.8 ms | clock thread every `ClockMs` (5 ms) while a sound plays: sends the ring's data to the firmware, then raises `SYSINTR_VCAUDIO` (22, a software SysIntr with no IRQ) with `SetInterruptEvent`. **It is the only thing that wakes the MDD's IST.** |
| IST copies headers into the DMA ring | the same: `WPDM_START` / `WPDM_CONTINUE` copy (convert, apply volume) into a 64 KB ring; a header is finished once copied and goes back to the mixer on the next tick |
| ~93 ms ring ahead of the DMA read position | the **window**: ring + what the firmware holds may not exceed `QueueMs` (120 ms). The "read position" is the firmware's COMPLETE reports (`AudsQueued`). This paces the mixer at the speed of playback |
| DMA reads memory | the clock thread sends 4000-byte packets (`AudsWrite`, may block in vchiq) **without the MDD's lock** and without the PDD lock; a part-filled packet when the MDD has no more data or the firmware holds less than two packets |

- Nothing wakes the MDD from inside `WPDM_START` (that ran the IST inside the mixer's
  `waveOutWrite`); the first tick of a stream comes one period after it.
- **Locks:** MDD lock -> `g_csFeed` (stop, close: no send in flight) -> `g_cs` (stream state, ring)
  -> auds.cpp. The clock thread never takes the MDD lock.
- **One connection** for the driver's life, opened at the first `waveOutOpen` (or by the test
  tone; a missing VCHIQ does not stop the device loading), reopened if the firmware closes it.
  CONTROL and CONFIG are sent only when the format changes (the mixer reopens the device per sound).
- **Byte count:** bytes written - bytes reported by COMPLETE; a COMPLETE with the "ran empty" flag
  resets it to 0 (as FreeBSD). It **runs across streams** (the firmware still holds the end of one
  sound when the next opens) and is cleared only by STOP, which drops the firmware's data;
  COMPLETEs for data sent before a STOP are ignored (cookie = STOP generation).
- **Stall watchdog:** if data is out and no COMPLETE has come for 500 ms (the firmware reports every
  few ms while playing), the data is taken as dropped: `VCAUD: no COMPLETE for N ms with X bytes
  out ... (stall n)`.
- **Streams:** the firmware stays started between streams (START only when it is not). A close
  waits until the ring has gone to the firmware (at most 200 ms), then leaves it playing out what it
  holds (the end of a sound is not cut off, the HDMI link keeps running). STOP only for pause, reset
  and a format change.
- **Formats:** PCM 8/16-bit, mono/stereo, 8-48 kHz; the firmware always gets 16-bit at the stream's
  rate and channel count. Volume is applied in software (left/right), the firmware stays at 0 dB.
- **Failures** (no VCQ1:, service refused, a send failing): `waveOutOpen` fails, or a running
  stream switches to discarding its data, so applications never wait for ever.

Files: `src\drivers\vcaudio` (`auds.h/.cpp`, `wavepdd.cpp`, `vcaudio.def`), `src\INC\vcaudiodefs.h`,
OAL `src\INC\bsp_cfg.h` + `src\oal\oallib\intr.c` (`SYSINTR_VCAUDIO`).

## Registry (`HKLM\Drivers\BuiltIn\VcAudio`)

| Value | Default | Meaning |
|---|---|---|
| `Index` / `Order` | 2 / 0x2C | `WAV2:`; Order is hex: after vchiq (0x28), which must be loaded first |
| `SysIntr` | 0x16 | `SYSINTR_VCAUDIO` |
| `Destination` | 0 | 0 auto (ours: HDMI in HDMI mode, else the jack); 1 always the jack; 2 always HDMI |
| `QueueMs` | 120 | window: audio held ahead of playback, ring + firmware (20..300) |
| `ClockMs` | 5 | clock period (1..20) |
| `Priority256` | 110 | clock thread, MDD IST and receive thread |
| `TestTone` | 0 | 1 = at load, 0.5 s 440 Hz left then 0.5 s 880 Hz right, with timing log |
| `Verbose` | 0 (1 in `platform.reg` while testing) | 1 = log every open and close with statistics, and the write/COMPLETE cadence every 10 s |

The boot-sound warm-up (`WarmUpMs`, silence at load for the one display that cut the start of the
first sound) was dropped in the rewrite.

## Testing

1. `TestTone=1`: expect `VCAUD: AUDS connected (version 2)`, `config 44100 Hz 16-bit 2 ch: CONTROL
   result 0, CONFIG result 0`, up to four `COMPLETE raw count ...` lines (they show how the firmware
   reports), the tone on the TV (left, then right), and `test tone done: ~1100 ms; sent 176400
   bytes ..., 0-1 starved, 0 stalls`.
2. Quick volume-tray dings (the lock-up case): every ding plays, no `WaitForBuffer failed`, no
   `runaway preroll loop`; `close after N ms: ... T ticks ...` per sound.
3. `audiotest`: the device list shows `VideoCore audio (HDMI/analog)`; all tests at the right
   pitch and length (verified on HDMI before the rename, with pwmaudio as device 1).
4. System sounds, `voltray`, CEPlayer/DirectShow audio; video decode still works with the driver
   loaded.
5. Auto: boot with `hdmi_drive=2` -> `display state 0x8 (HDMI mode): audio to HDMI`, sound on the
   TV; with `hdmi_drive=1` -> `(DVI mode): audio to the analog jack`, sound on the jack.

## Open questions (to verify)

- What GET_STATE reports with no display attached and `hdmi_force_hotplug=1` (probably HDMI mode,
  so auto would pick HDMI).
- What the firmware does with queued audio at STOP, and whether it still reports COMPLETE for it.
- One of three displays drops the start of the first sound after boot (HDMI sink lock-in).
- Whether the rewrite removes `runaway preroll loop` and `WaitForBuffer failed` entirely.
- Whether the firmware's audio touches the PWM pins (GPIO40/45) that pwmaudio uses while both run.
