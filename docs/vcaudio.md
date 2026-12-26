# VideoCore audio driver (`vcaudio`, HDMI + analog)

`vcaudio.dll` plays audio on **HDMI** or the **3.5 mm jack** through the VideoCore firmware. The
ARM cannot drive the HDMI audio hardware itself: the firmware owns it and offers an audio service,
'AUDS', over VCHIQ, which also plays on the jack. By default the driver picks the output from the
display mode: HDMI when the display runs in HDMI mode, otherwise the jack.

Verified on a Pi 1 Model B (firmware Nov 2026 `13c4219f`) with HDMI TVs, a display forced to DVI
mode and composite video: system sounds, rapid volume-tray sounds, `audiotest`, CEPlayer.

## Using it

### Selecting the driver

In the OS design (BSP catalog, `Device Drivers\Audio`) select **Audio: VideoCore (HDMI + analog)**
(`BSP_VCAUDIO=1`). It needs:

- **VideoCore VCHIQ interface** (`BSP_VCHIQ=1`, `Device Drivers\VideoCore`). The catalog cannot
  select it automatically; without it the device loads but every `waveOutOpen` fails
  (`VCAUD: ERROR cannot open VCQ1:`).
- **Waveform Audio** (`SYSGEN_AUDIO`), added by the item through `cebasecesysgen.bat`.

The other audio item, **Audio: analog only (PWM, Pi 1 3.5 mm jack)** (`BSP_AUDIO`, `pwmaudio.dll`,
[audio.md](audio.md)), is for images without VCHIQ. The two are a choose-one group: both drive the
jack's PWM hardware. If both variables are set anyway, `platform.bib`/`platform.reg` take vcaudio.

After a first build with the item: rebuild `src\oal` once (the driver uses the software SysIntr
`SYSINTR_VCAUDIO`). After any `platform.reg` change: **Copy Files to Release Directory** before
makeimg, and with `BSP_SDROOT` delete the card's `\Windows\Registry` hive.

The driver appears as one wave device (`WAV2:`), named in `waveOutGetDevCaps` after the output
setting: `VideoCore audio (HDMI/analog)` (auto), `(HDMI)` or `(analog)`. CE's software mixer in
`waveapi.dll` mixes all applications into it at 44.1 kHz 16-bit stereo.

### Choosing the output

**Control panel > VideoCore Audio** (`vcaudiocpl.cpl`, in the image with the driver item): select
**Auto**, **Analog** or **HDMI**, then OK in the title bar (X cancels). The change applies from the
next sound and is saved in the registry (it survives a reboot when the registry is hive-based,
for example on the SD card with `BSP_SDROOT`).

The same dialog opens from the volume tray icon: right click > **VideoCore Audio Settings**.

The applet writes registry `HKLM\Drivers\BuiltIn\VcAudio`, value **`Destination`**, which can also
be set in `platform.reg`:

| Value | Output |
|---|---|
| **0** (default) | **auto**: HDMI when the display runs in HDMI mode, otherwise the 3.5 mm jack |
| 1 | always the 3.5 mm jack ("Analog") |
| 2 | always HDMI |

The driver reads `Destination` at every sound start and logs a change
(`VCAUD: Destination changed to 1 (analog jack)`).

### How auto decides

Every time a sound starts (the mixer opens the device for each sound), the driver asks the
firmware's TV service for the display state and looks at one bit, **HDMI mode**:

| Display | Firmware state (observed) | Output |
|---|---|---|
| HDMI display with audio (TV, monitor with speakers) | HDMI mode (`0x12000a`) | HDMI |
| DVI display, HDMI-to-DVI adapter, or `hdmi_drive=1` | DVI mode (`0x120006`) | jack |
| Composite video (`sdtv_mode`, no HDMI) | composite PAL/NTSC (`0x140001`) | jack |
| HDMI cable unplugged, display off | not HDMI mode | jack |

- The firmware decides HDMI vs DVI mode at boot from the display's EDID; `config.txt` can force it:
  `hdmi_drive=2` (HDMI mode, audio on HDMI) or `hdmi_drive=1` (DVI mode, audio on the jack).
- Composite video carries no audio, so the TV's audio input takes the jack (on the Model B+/A+ the
  same 4-pole jack that carries the video).
- A display change while CE runs is picked up at the next sound. A sound already playing keeps its
  output.
- If the TV service does not answer, the last choice stays (initially HDMI).
- The choice is logged when it changes, for example
  `VCAUD: display state 0x12000a (HDMI mode): audio to HDMI` followed by
  `VCAUD: config 44100 Hz 16-bit 2 ch to HDMI: CONTROL result 0, CONFIG result 0`.
- The Pi Zero has no jack: there, auto plays only on HDMI displays in HDMI mode.

### Checking it

- `audiotest.exe` (catalog item "Audio test") lists the wave devices and plays left/right test
  tones; `audiotest -dev N` picks a device.
- Registry `TestTone=1` plays 0.5 s 440 Hz left, then 0.5 s 880 Hz right when the driver loads and
  logs `VCAUD: test tone done: ~1100 ms; sent 176400 bytes ..., 0 stalls`.
- Registry `Verbose=1` logs every open and close with statistics, and the firmware's traffic every
  10 s while there is any.

### Known behaviour

- The mixer resets the device at the end of each sound; the firmware drops what it still holds
  then, at most the `QueueMs` window (mostly the mixer's trailing silence). pwmaudio drops its DMA
  ring the same way.
- The firmware stays started between sounds, so the HDMI audio link keeps running. One of three
  displays tested still cut the start of the first sound after boot (the display locking on).
- `waveOutGetPosition` counts bytes the driver has taken, up to `QueueMs` ahead of what is heard.
- No recording (no input device).

## Registry (`HKLM\Drivers\BuiltIn\VcAudio`)

| Value | Default | Meaning |
|---|---|---|
| `Destination` | 0 | output: 0 auto, 1 jack, 2 HDMI (above) |
| `QueueMs` | 120 | audio held ahead of playback (driver ring + firmware buffer), 20..300 ms |
| `ClockMs` | 5 | clock period, 1..20 ms (see Implementation) |
| `Priority256` | 110 (0x6E) | clock thread, MDD IST and receive thread (as pwmaudio: above Ethernet, below USB) |
| `TestTone` | 0 | 1 = tone at load (above) |
| `Verbose` | 0 | 1 = statistics in the debug output |
| `SysIntr` | 0x16 | `SYSINTR_VCAUDIO` (22), a software SysIntr without an IRQ |
| `Index` / `Order` | 2 / 0x2C | `WAV2:`. `Order` is **hex**: it must load after vchiq (0x28) |

## Implementation

### Overview

```
applications -> waveapi.dll + software mixer (44.1 kHz 16-bit stereo, open/close per sound)
  -> vcaudio.dll
       wavemdd.lib   Microsoft wave MDD (prebuilt, linked from the public tree): WAV_* entry
                     points, WAVEHDR queue, IST on the SysIntr
       wavepdd.cpp   our PDD: clock thread, ring, window, output choice, formats, volume, test tone
       auds.cpp      client of the firmware's audio service 'AUDS': connection, receive thread,
                     byte count, stall check
       tvsv.cpp      client of the firmware's TV service 'TVSV': display state for auto
         -> vchiq.dll (VCQ1:) -> VideoCore firmware -> HDMI / 3.5 mm jack
```

Files: `src\drivers\vcaudio` (`wavepdd.cpp`, `auds.h/.cpp`, `tvsv.h/.cpp`, `vcaudio.def`), the
control panel applet `src\apps\vcaudiocpl` (`CPlApplet`, one dialog, writes `Destination`),
`src\sharedinc\vcaudiodefs.h` (AUDS wire format), OAL `src\sharedinc\bsp_cfg.h` and `src\oal\oallib\intr.c`
(`SYSINTR_VCAUDIO`, accepted as a software SysIntr). Both services are reached through vchiq.dll's
user-mode interface `VCQ1:` (`src\sharedinc\vchiqapi.h`), which also works from a driver.

### Structure: pwmaudio's, with a clock thread in place of the DMA interrupt

CE's software mixer expects a device that behaves like DMA hardware: buffers come back on a
steady interrupt, at the pace of playback, and never inside its own `waveOutWrite`. Returning
buffers at once, or waking the MDD from inside `WPDM_START`, locks the mixer up on short, quick
sounds (`SwMixer: WaitForBuffer failed. Audio driver missed interrupt?` for ever, after
`CSwMixer::MixerLoop - runaway preroll loop`). The driver therefore mirrors pwmaudio:

| pwmaudio | vcaudio |
|---|---|
| DMA interrupt every ~5.8 ms | **clock thread**, every `ClockMs` while a sound plays: sends the ring's data to the firmware, then raises `SYSINTR_VCAUDIO` with `SetInterruptEvent`. It is the only thing that wakes the MDD's IST; the first tick of a stream comes one period after its START |
| IST copies headers into the DMA ring | `WPDM_START`/`WPDM_CONTINUE` convert and copy the queued headers into a 64 KB ring; a header is finished once copied and goes back to the mixer on the next tick |
| ~93 ms ring ahead of the DMA read position | **window**: ring + what the firmware holds may not exceed `QueueMs`. The firmware's COMPLETE reports are the "read position" |
| DMA reads memory | the clock thread sends 4000-byte packets (may block in vchiq) without holding the MDD's lock or the PDD lock; a part-filled packet when the MDD has no more data or the firmware holds less than two packets |

Rules that keep it working: never wake the MDD from inside an MDD call, and never send to the
firmware under the MDD's lock. Lock order: MDD lock -> `g_csFeed` (stop and close wait for a send
in flight) -> `g_cs` (stream state, ring) -> auds.cpp. The clock thread never takes the MDD lock.

### Streams

- **Open** (`WPDM_OPEN`): read `Destination` from the driver's registry key (kept open), choose
  the output (auto: one TV service request, ~1 ms), connect if
  needed, send CONTROL (output, 0 dB) and CONFIG (format) only when output or format changed.
- **Start** (`WPDM_START`): START only if the firmware is not already started; start the clock.
- **End of data / close**: the clock sends what is left in the ring (close waits at most 200 ms);
  the firmware plays it out and stays started, which keeps the HDMI link running.
- **Pause / reset** (`WPDM_PAUSE`, `WPDM_STOP`): STOP, which drops the firmware's data.
- **Output or format change**: STOP, CONTROL, CONFIG, then START at the next start.
- **Formats**: PCM 8/16-bit, mono/stereo, 8-48 kHz in; the firmware always gets 16-bit at the
  stream's rate and channel count (8-bit is widened). Volume (`waveOutSetVolume`, left/right) is
  applied while copying; the firmware stays at 0 dB.
- **Failures** (no `VCQ1:`, service refused, a send failing): `waveOutOpen` fails, or a running
  stream discards its data, so applications never wait for ever.

### Flow control (auds.cpp)

- **Byte count** (`AudsQueued`) = bytes written - bytes reported by COMPLETE. A COMPLETE with the
  "ran empty" flag resets it to 0 (as FreeBSD does). It runs across streams, because the firmware
  still holds the end of one sound when the next opens; only STOP clears it. Every WRITE carries a
  generation number (changed at each STOP) as cookie, and COMPLETEs for data sent before a STOP
  are ignored.
- **Stall check**: if data is out and nothing has been reported for 500 ms (the firmware reports
  every few ms while it plays), the data is taken as dropped:
  `VCAUD: no COMPLETE for N ms with X bytes out ... (stall n)`.
- **Send timing**: a send blocked in vchiq for 500 ms is logged
  (`sending X to the firmware has been blocked for N ms`), a slow one when it returns.
- The receive thread (`Priority256`) handles RESULT and COMPLETE messages and runs these checks
  every 100 ms.

### The firmware's audio service ('AUDS')

Wire format in `src\sharedinc\vcaudiodefs.h`, from Raspberry Pi userland `vc_vchi_audioserv_defs.h`
(BSD); behaviour from FreeBSD `bcm2835_audio.c` (BSD). The Linux driver (GPL) was only read.

| Message | Direction | Answer | Use |
|---|---|---|---|
| OPEN | ARM->VC | none | once per connection |
| CONTROL {volume, dest} | ARM->VC | RESULT | volume 0 = 0 dB (attenuation in 1/256 dB); dest 1 jack, 2 HDMI |
| CONFIG {channels, rate, bps} | ARM->VC | RESULT | per format |
| START / STOP {draining} | ARM->VC | none | STOP always with draining 0 |
| WRITE {count, cookies, max_packet} + data | ARM->VC | COMPLETE later | samples inline, messages of up to 4000 bytes |
| CLOSE | ARM->VC | RESULT | driver unload |
| COMPLETE {count, cookies} | VC->ARM | - | `count & 0xFFFF` bytes consumed; bit 30 = the firmware ran empty |

- The service is opened as version 2, minimum 2: version 1 needed bulk transfers, which `VCQ1:`
  does not offer.
- One connection for the driver's life, opened at the first `waveOutOpen` (or by the test tone),
  reopened if the firmware closes it.
- The firmware reports consumption in small, uneven pieces (a few hundred to a few thousand
  bytes), not per WRITE.
- **dest 0 ("auto") does not work**: the firmware accepts it (result 0) and then plays nowhere.
  Current Raspberry Pi Linux does not use it either (fixed "HDMI" and "Headphones" devices). The
  driver never sends it; auto is its own (below).

### The firmware's TV service ('TVSV', auto output)

From userland `vc_tvservice_defs.h`, `vc_hdmi.h`, `vc_sdtv.h`, `vc_vchi_tvservice.c` (BSD).
`tvsv.cpp` opens service 'TVSV' version 1 on its own `VCQ1:` handle and sends the 32-bit command
`VC_TV_GET_STATE` (0) without a display id (the default display, as userland does on
single-display firmware). The reply is 16 bytes (state, width, height, frame rate and scan mode),
or one negative int32 on error. State flags:

| Flag | Value | Meaning |
|---|---|---|
| `VC_HDMI_UNPLUGGED` | 0x01 | HDMI cable detached |
| `VC_HDMI_ATTACHED` | 0x02 | attached, display not powered |
| `VC_HDMI_DVI` | 0x04 | on, DVI mode (no audio) |
| `VC_HDMI_HDMI` | 0x08 | on, HDMI mode |
| `VC_SDTV_ATTACHED` | 0x20000 | composite attached |
| `VC_SDTV_NTSC` / `VC_SDTV_PAL` | 0x40000 / 0x80000 | composite on |
| `VC_SDTV_CP_INACTIVE` | 0x100000 | copy protection off |

The composite bits are set even while HDMI runs (`0x12000a` on an HDMI TV), so auto tests only
`VC_HDMI_HDMI`. A late reply to a timed-out request is drained before the next one.

## Open questions

- What `GET_STATE` reports with no display attached and `hdmi_force_hotplug=1` (probably HDMI
  mode, so auto would pick HDMI).
- What the firmware does with queued audio at STOP, and whether it still reports COMPLETE for it
  (the driver ignores such reports either way).
