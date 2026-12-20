# DirectShow filters (VideoCore video decoder, AAC decoder)

DirectShow filters that let CE 7 players (`ceplayer.exe`, the CE 6 Windows Media Player sample
rebuilt for CE 7; any app that calls `IGraphBuilder::RenderFile`) play MP4/AVI/MPEG files with the
VideoCore decoding the video and the ARM decoding AAC sound. Builds on the hardware decode work
(`docs/hwdecode.md`: VCHIQ, MMAL client `vcmmal.lib`, `vdectest`).

Plan file (milestones, decisions): `~/.claude/plans/vc4-dshow.md`. This file is the state of the
work and what was learned. **Status 2026-12-01: P0-P3 done and committed on branch `vchiq`**
(`e31c68e` P0/P1/P3, `56bd172` P2, `5f0aa57` vcvrend fixes, `8ad86aa` aacdec fallback removed):
`ceplayer.exe` plays H.264 + AAC MP4 with the VideoCore decoding zero copy to the HVS overlay.
P5 (`ceplayer.exe` integration) in progress. Tested on the Pi 1 Model B and the Pi Zero W (both work).

## Milestones

| | What | State |
|---|---|---|
| P0 | `dsprobe.exe` + `dsprobeflt.dll` (probe sink filter) | done, committed (`e31c68e`) |
| P1 | `vcvdec.dll`: VideoCore video decoder filter (YV12/I420 copy path, zero-copy output with P2) | done, committed (`e31c68e`, `56bd172`) |
| P2 | zero-copy overlay renderer (`vcvrend.dll`) | done, committed (`56bd172`, `5f0aa57`) |
| P3 | `aacdec.dll`: AAC decoder filter on fdk-aac | done, committed (`e31c68e`, `8ad86aa`) |
| P4 | MPEG-2 PS/TS and VC-1 containers | `.vob` + DVD LPCM + PS stutter fixed 2026-12-01; TS pin mapper open; VC-1 in ASF dropped |
| P5 | player integration (`ceplayer.exe`) | in progress: fullscreen, keyboard, Properties verified 2026-12-01 (`534fd1c`) |

Target player: **`ceplayer.exe`** (the CE 6 sample, ported into `src\apps\ceplayer`). The Silverlight
media player is not a target (user decision 2026-11-30: it needs the compositor, which performs
badly).

## Code layout (`platform\raspi1\src\dshow`)

- `dirs` - `common`, `dsprobeflt`, `dsprobe`, `vcvdec`, `vcvrend`, `fdkaac`, `aacdec` (in that
  order).
- `inc\dsutil.h`, `common\dsutil.cpp` -> `dsutil.lib`: `DsLog` (one debug output line),
  `DsGuidText` (DirectShow names, FOURCC subtypes, interface names), `DsHex`, `DsDumpMediaType`
  (VIDEOINFOHEADER(2), MPEG1/MPEG2VIDEOINFO, WAVEFORMATEX and the codec data after them).
- `inc\dsguids.h` - CLSIDs: probe `{2a281527-9d33-4c1a-9d61-447efffca8c5}`, video decoder
  `{982c0073-d9ee-42bd-b1b4-f70d8ab9187e}`, AAC decoder `{6f2d86e8-dc56-4555-9e05-35b62572af49}`.
- `dllentry.cpp` - COM entry points, compiled into every filter DLL as `..\dllentry.cpp` (see the
  build traps). strmbase's own `dllentry.cpp` is quartz.dll's (WMI, filter graph cache), so each
  DLL defines `g_hInst`, `g_amPlatform`, `g_osInfo`, `DllGetClassObject`, `DllCanUnloadNow` itself
  (pattern of the i.MX27 BSP's VPU filters in `Z:\platform\3DS_iMX27\Src\drivers\VPU\dshow`,
  used as documentation only).
- `dsprobeflt\`, `dsprobe\` - P0 probe.
- `vcvdec\vcdecoder.cpp` - vdectest's MMAL decode core as a class `CVcDecoder` (zero copy, flow
  control, format change, flush, EOS); `vcvdec.cpp` - the `CTransformFilter`.
- `inc\vc4frame.h` - the zero-copy contract between vcvdec and vcvrend (`IVc4Frame`,
  `VC4_FRAME_INFO`); `vcvrend\vcvrend.cpp` - the overlay renderer (`CBaseVideoRenderer`).
- `fdkaac\` - Fraunhofer FDK AAC decoder subset (see below), `fdk_*.lib`.
- `aacdec\aacdec.cpp` - the AAC `CTransformFilter`.

Every filter is its own catalog item, DLL, `platform.bib` block and static `platform.reg`
registration (no `DllRegisterServer` at run time):

| Item | Variable | Image | Merit | Sysgen (`cebasecesysgen.bat`) |
|---|---|---|---|---|
| DirectShow probe (test only) | `BSP_DSPROBE` | `dsprobe.exe`, `dsprobeflt.dll` | 0xF0000000 | DSHOW, MP4DEMUX, MPEG2DEMUX |
| VideoCore video decoder (DirectShow) | `BSP_DSHOW_VCVDEC` | `vcvdec.dll` | 0x00900000 | DSHOW, MP4DEMUX |
| VideoCore overlay video renderer (DirectShow) | `BSP_DSHOW_VCVREND` | `vcvrend.dll` | 0x00900000 | DSHOW |
| AAC audio decoder (DirectShow, fdk-aac) | `BSP_DSHOW_AACDEC` | `aacdec.dll` | 0x00900000 | DSHOW, AUDIO, MP4DEMUX |

**The probe item must be out of normal images**: its merit takes every audio/video stream, nothing
plays. The decoders need `BSP_VCHIQ` (vcvdec) and an audio/video renderer in the OS design (CE 7
always includes the waveout audio renderer with DirectShow; the VMR comes with its catalog item).
The highest stock CE 7 merit is 0x00800801, the stock MPEG-1 video decoder 0x00680000.

## Build traps (verified)

- **`makefile.def` only has inference rules for `.`, `..` and `$(_SRCDIR)`**: a `SOURCES` entry
  `..\common\dllentry.cpp` fails with `U1073: don't know how to make obj\...\dllentry.obj`. Shared
  sources live in the parent folder (`src\dshow\dllentry.cpp`, listed as `..\dllentry.cpp`).
- **`strmif.h` includes `GdiplusPixelFormats.h`**: add `$(_PUBLICROOT)\gdiex\sdk\inc` to
  `INCLUDES` (also the i.MX27 BSP's setup). Further includes: `$(_PUBLICROOT)\directx\sdk\inc`,
  `...\directx\sdk\samples\dshow\BaseClasses`.
- Libraries: `$(_PUBLICROOT)\directx\sdk\lib\$(_CPUINDPATH)\strmbase.lib` and `strmiids.lib`;
  `ole32`, `oleaut32`, `uuid`, `mmtimer` from `$(_COMMONSDKROOT)\lib\$(_CPUINDPATH)`. Links fine.
- CE 7's `IMediaEvent::GetEvent` takes `long *` params (not `LONG_PTR`).
- `aviriff.h` defines a one-argument `FCC()` macro: do not name your own macro `FCC`.
- A **Checked** image keeps Microsoft's `DEBUGMSG` output (optimised build with debug messages);
  only Release drops it. Debug zones (Platform Builder, Target > CE Debug Zones) silence it.

## P0 results: what CE 7's splitters deliver (2026-11-30, Pi 1 Model B)

- **MP4** ("MPEG-4 Demux Filter" `{d6655b8e-...}`, behind the file source `{5367ef29-...}` and
  the "Buffering Streaming Filter"):
  - H.264: subtype **`'h264'`** (lower case), `FORMAT_VideoInfo2` of exactly 112 bytes = **no
    codec data in the format block**, `biCompression` `'avc1'`, `AvgTimePerFrame` a bogus 1 s,
    rectangles 0. **Samples are Annex B** (`00 00 00 01`), one access unit each, with times;
    the time-0 sample starts with SPS/PPS (`00 00 00 01 67 ...`).
  - MPEG-4 Part 2: `'mp4v'` with `FORMAT_MPEGVideo` (8 meaningless "sequence header" bytes) or
    `FORMAT_VideoInfo2`; VOS/VOL in-band in the first sample.
  - AAC: `WAVE_FORMAT_MPEG_ADTS_AAC` (0x1600), 18-byte WAVEFORMATEX, **one ADTS frame per sample**.
  - **The MP4 demux aborts the whole file when one of its output pins is unconnected** (e.g. AAC
    with no decoder): `outputpin.cpp (437) Failure: 0x8000ffff` after DeliverNewSegment, EOS on
    every pin. Nothing plays until every stream has a decoder.
  - Its debug output prints `Sample: <hex counter>` per delivered sample (two interleaved counters
    for two pins) on its streaming thread. Not ours; it floods when downstream does not pace it.
- **AVI** ("AVI Splitter" `{1b544c20-...}`): Xvid as `'xvid'`, `FORMAT_VideoInfo` (no extra),
  VOS/VOL in-band; MP3 audio (0x55, stock decoder).
- **`.mpg`** (MPEG-1 VCD and MPEG-2 PS alike): "MPEG-I Stream Splitter" `{336475d0-...}`, video
  subtype **MPEG1Payload `{e436eb81-...}`** with the real sequence header in `FORMAT_MPEGVideo`;
  MPEG-2 shows only by the `00 00 01 b5` extension in the stream. **Samples are ~2 KB pack chunks,
  not frames**, only some with a time (start == stop). VCD audio: MPEG Layer 2 (0x50, stock). The
  MPEG-2 PS test file got no audio pin (probably AC-3/LPCM).
- **`.ts`**: "MPEG-2 Stream Demultiplexer" `{afb6c280-...}`, RenderFile S_OK but **no output
  pins**: CE 7's mp2demux waits for someone to create/map pins (IMpeg2Demultiplexer +
  IMPEG2PIDMap from PAT/PMT). Players do not. P4 needs a pin mapper.
- **`.wmv`**: ASF reader + "ASF ICM Handler": `'WMV3'` (VideoInfo + 4-byte STRUCT_C) - not decodable
  on the VideoCore (`docs/hwdecode.md`), left to the stock WMV DMO; WMA2 audio (stock).
- **What renderers are asked for**: the graph manager asks every renderer for IBaseFilter,
  IAMOpenProgress, IPersist, IDMOWrapperFilter2, IReferenceClock, IMediaSeeking(2),
  IAMFilterMiscFlags, IBasicAudio, IVideoWindow, IBasicVideo. **`ceplayer.exe` asks for no VMR
  interface**; beyond that it asks for metadata/network interfaces (IAMMediaContent,
  IAMExtendedSeeking, IAMNetShow*, IAMStreamSelect, IAMChannelInfo, ...; "no" is fine) and
  IQualProp. So the P2 renderer needs IVideoWindow + IBasicVideo (base classes) only.

## P1 video decoder (`vcvdec.dll`)

- Inputs: `h264`/`H264`; `mp4v`/`MP4V`/`xvid`/`XVID`/`divx`/`DIVX`/`dx50`/`DX50`/`FMP4`/`M4S2`/
  `m4s2`; `H263`/`h263`; `WVC1`/`wvc1`; MPEG1Payload and MPEG2_VIDEO (both -> MMAL MP2V; MPEG-1
  through the MPEG-2 decoder is unverified). Whole frames get FRAME_END, `.mpg` chunks do not.
  MPEG-2/VC-1 refused when the firmware says `codec_enabled` no (own GCMD connection). Refuses
  >1920x1088.
- Output: YV12/I420 (VIH and VIH2) copied from the MMAL buffers (uncached memory: 1080p likely
  too slow, P2 removes the copy); honours a stride change attached to a delivery sample.
- Threads: `Receive` blocks in the decoder (back pressure); an output thread delivers frames,
  handles format changes and passes EOS on when the decoder answers or after 2 s of silence (it
  does not answer EOS for VC-1 / MPEG-4). Flush: `BeginFlush` aborts a blocked `Receive`,
  `EndFlush` runs `PORT_ACTION_FLUSH` under the receive lock; SPS/PPS / VOL captured at the start
  is resent in front of the first sample after a flush.
- Verified 2026-11-30 (ceplayer, 720p H.264 + AAC MP4): connects, **the VMR accepts YV12** (2 YV12
  overlay surfaces on vc4disp, colour-key cutout on), decoder opens in ~220 ms, SPS/PPS kept
  (806 bytes), 297+ frames flipped cleanly. Copy path pins CPU at 100% and stutters on 720p (1.38 MB
  uncached-to-uncached CPU copy per frame + KITL `Sample:` output) -> P2 removes the copy.
- **VMR Flip fix (verified 2026-11-30):** VMR calls `IDirectDrawSurface::Flip(..., DDFLIP_WAITVSYNC)`.
  Without `DDMISCCAPS_FLIPVSYNCWITHVBI` in `vc4hal.cpp` `dwMiscCaps`, GWES DirectDraw rejected every
  `Flip` with `0x80004001` (`DDERR_UNSUPPORTED`) before calling `HalFlip`. Setting
  `DDMISCCAPS_FLIPVSYNCWITHVBI` fixed overlay playback immediately.
- **Resolved: `ceplayer.exe` quit when switching files.** Closing the previous file tears down a
  DirectShow / msdxm internal window whose `WM_DESTROY` (base classes `CBaseWindow`) calls
  `PostQuitMessage(0)` on ceplayer's UI thread, ending its message loop. The loop now ignores a
  `WM_QUIT` unless ceplayer itself is closing. Switching files in one instance works (KITL log
  2026-12-01: a 640x480 and a 1280x720 clip played back to back).

## P2 zero-copy overlay renderer (`vcvrend.dll`)

- vcvdec offers `MEDIASUBTYPE_VC4_FRAME` `{c3a1f840-5b2e-4d79-a612-8e4c9f0d2b51}` first, then
  YV12/I420. Each `VC4_FRAME` sample implements `IVc4Frame` (`inc\vc4frame.h`): the bus addresses of
  the decoder's MMAL output buffer planes, size, pitch, crop and pixel aspect ratio. The sample
  owns the MMAL buffer; vcvrend AddRefs it while the HVS scans it out and releases it after a later
  flip has been answered and a display refresh has passed, which returns the buffer to the decoder
  (dropped or flushed samples cannot leak MMAL buffers).
- vcvrend accepts only `VC4_FRAME`, and **declines when vc4disp is not active**, so vcvdec then
  falls back to YV12 and the stock renderer / VMR (P1 copy path).
- Display: vc4disp's HVS overlay with external buffers through the overlay escape
  (`docs/overlay.md`). Windowed: destination colour-key cutout (the window paints the key).
  Fullscreen: plain overlay above the framebuffer, no colour key (instant switch).
- `IVideoWindow` / `IBasicVideo` from the base classes (`ceplayer.exe` asks for no VMR
  interface). The overlay follows the window (position poll every 100 ms while paused);
  aspect-ratio correct letter/pillar boxing; the embedded window is shown on start; resize works
  after leaving fullscreen (`5f0aa57`). Cursor auto-hide: see P5 below.
- Hidden overlay: when the video window is invisible, has an empty target, lies off screen or is
  completely covered by other windows, vcvrend hides the overlay (log `vcvrend: hidden (...)`
  once per change), so vc4disp also takes the cutout plane off and stops converting desktop
  updates. Covering sends the window no message: the check (`IsTargetObscured`, `GetClipBox` of
  the window DC, NULLREGION or a clip box outside the video rectangle) runs for every frame and
  on the 100 ms poll while paused. Frames keep being flipped while hidden, so uncovering shows
  the current one at once.

## P3 AAC decoder (`aacdec.dll`) and fdk-aac

### fdk-aac import (`src\dshow\fdkaac`)
- Source `https://github.com/mstorsjo/fdk-aac` commit `ec82feb` (3.0.0), copy at `C:\Dev\fdk-aac`.
  Decoder libraries only: libAACdec, libArithCoding, libDRCdec, libFDK, libMpegTPDec,
  libPCMutils, libSACdec, libSBRdec, libSYS (235 files, 100 compiled), without mips/ppc/x86.
- **Code unchanged**; line endings CRLF. The licence headers keep `(c)` and `o-umlaut` (UTF-8) in
  comments: the licence must be retained complete, so this is a deliberate exception to the BSP's
  ASCII rule. `NOTICE` (licence) and `README.txt` (provenance, changes) in the folder. The licence
  allows redistribution with complete source; **no patent licence** for AAC.
- Each library: `lib*\dirs` -> `src`, `lib*\src\sources` (lists from fdk's `Makefile.am`) ->
  `fdk_<name>.lib`. fdk include folders come **before** CE's (`FDKINC`), since names like `fft.h`
  or `scale.h` could otherwise resolve to CE headers. `WARNLEVEL=1`.
- VS2008 ARM: CE passes `-D_M_ARM`, so `FDK_archdef.h` defines `__arm__` and includes
  `armintr.h` (exists in `public\common\sdk\inc`); every ARM inline assembler block is guarded by
  `__GNUC__`, so the generic C++ is compiled; `_M_ARM` != 5 selects the `ARCH_PREFER_MULT_16x16`
  table variant. fdk's typedefs (`INT`, `LONG`, `UCHAR`, `INT64`...) match `windows.h` exactly.

### The filter
- Inputs: ADTS (0x1600, what the MP4 demux delivers) and raw AAC (0x00FF + AudioSpecificConfig).
  Output: 16-bit stereo PCM; mono duplicated; rate change (HE-AAC) attached to a sample if the
  renderer's QueryAccept agrees. Time: sample time for the first frame, then frameSize / rate.
- **ADTS is not fed to fdk's ADTS transport decoder**: with one ADTS frame per `aacDecoder_Fill`
  it failed every frame (0x5 AAC_DEC_UNKNOWN / 0x1001 TRANSPORT_SYNC_ERROR alternating). The filter
  parses the ADTS header itself, builds the 2-byte AudioSpecificConfig
  (`aacDecoder_ConfigRaw`; `12 10` for AAC-LC 44.1 kHz stereo) and feeds raw access units
  (`TT_MP4_RAW`), as FFmpeg and Android feed fdk.
- Robustness: frames split over output samples smaller than a frame; only "stop" answers from
  downstream (`S_FALSE`, `VFW_E_WRONG_STATE`, `VFW_E_NOT_COMMITTED`) end the stream; first 5
  errors logged; allocator properties logged (waveout gave 8 x 8192, as asked).
- Diagnostics in the build: fdk module list at start (all present: AAC 3.2.0, SBR 3.1.0, MPS 2.1.0,
  transport 3.0.0, tools, PCM downmix, limiter, DRC); stream info after the first errors.
  `AAC_PCM_MIN/MAX_OUTPUT_CHANNELS` are always set (stereo output). The former fallback (reopen
  without them after 3 failed frames) was removed in `8ad86aa` once the ADTS length bug below was
  found.

### Resolved: CE 7 MP4 demux ADTS length bug (2026-11-30)
- `ENABLE_OPTIMIZER=0` (`-Od`) failed identically -> not a VS2008 optimizer bug; `-Ox -Os` restored
  on all 9 `fdkaac\lib*\src\sources`.
- Root cause: **CE 7's `mp4demux` writes the raw payload length (excluding the 7-byte header) into
  the ADTS `aac_frame_length` field** instead of `header + payload` (e.g. a 378-byte sample has
  `aac_frame_length = 371` for 371 bytes of payload). That truncated the last 7 bytes of every frame
  (causing `0x4004` / negative valid bits, which fdk-aac's `aacChannels == 0` guard masked to
  `0x5 AAC_DEC_UNKNOWN`), and also caused fdk-aac's `TT_MP4_ADTS` mode to alternate `0x5` and
  `TRANSPORT_SYNC_ERROR` on the leftover 7 bytes.
- Fix in `aacdec.cpp` `ParseAdts`: accept both `len + hdr == cb` (CE 7 `mp4demux`: payload = `len`)
  and standard ADTS `len > hdr && len <= cb` (payload = `len - hdr`).
- Verified 2026-11-30: 4427/4427 frames decoded with 0 errors; audio plays cleanly (~70% CPU in
  Checked + KITL on top of a ~25% idle baseline; `retail\mp4demux.lib` and `retail\wavcore.lib`
  compile out `Sample:` and `driver is starved!` completely).

## P5 player integration: `ceplayer.exe` (`src\apps\ceplayer`)

The CE 6 sample, ported for WEC7 (catalog item `BSP_CEPLAYER`). It hosts the Windows Media Player
ActiveX control (msdxm) **windowless** (`IOleInPlaceObjectWindowless`). Verified 2026-12-01 on the
Pi 1 Model B (commits `534fd1c` ceplayer, `3cea918`/`07c006c` vcvrend cursor); the Pi Zero W was
tested afterwards and works too.

### How the control and the renderer route messages (from KITL logs)
- The control sets the video window's **owner** to ceplayer's main window and the **message
  drain** to a window of its own, created per clip. The renderer forwards mouse and key messages to
  the drain with `PostMessage` (base classes `PossiblyEatMessage`), so they arrive in ceplayer's
  message loop addressed to the drain window.
- Fullscreen (`put_DisplaySize(mpFullScreen)`, `get_DisplaySize` = 3) is the graph's stretched
  window mode: `put_Owner(NULL)`, the video window becomes a top-level fullscreen window. **The
  drain does not change.**
- The control raises its `DblClick` event only when the click lies inside its windowed rectangle,
  also in fullscreen (where the coordinates are fullscreen ones): double-click to leave fullscreen
  worked only in the top-left corner the size of the windowed video.
- A `WM_LBUTTONDBLCLK` the renderer posted to the owner (ceplayer's main window) never reached the
  message loop (not explained). Do not route through the owner.

### What ceplayer does now
- `CPlayerWindow::PreTranslateMessage`, called from the message loop for every message after the
  modeless dialogs and before the accelerators:
  - In fullscreen, `WM_LBUTTONDBLCLK` for any window leaves fullscreen and is swallowed (so the
    control cannot toggle a second time).
  - Keys handled by the player, not the control: Space play/pause (auto-repeat ignored), Up/Down
    volume (5 steps of the 0-100 slider, unmutes), Left/Right seek 10 s, Alt+Enter and F11
    fullscreen (the menu showed Alt+Enter but nothing implemented it), Alt+F4 close (CE's
    `DefWindowProc` does not). With Ctrl/Alt/Shift the arrows and Space go to the control.
- **The control handles Space/Up/Down only while it has the focus** (after a click on it; it then
  calls the site's `SetFocus`). The sample's `WM_ACTIVATE` returned 0 without `DefWindowProc`, so
  the main window never had the focus after launch (keys beeped): it now calls `SetFocus`.
- The sample passed **every** message (mouse too) to the control's
  `IOleInPlaceActiveObject::TranslateAccelerator` / `OnMnemonic`; now only `WM_KEYFIRST`..
  `WM_KEYLAST`.
- `ToggleFullScreenIfVideo` (double-click, Alt+Enter, F11): only with video, 350 ms repeat guard
  restarted after the (slow) mode switch.
- Media keys: `RegisterHotKey` for play/pause, stop, next, previous (`WM_KEYDOWN` fallback).
- Volume defaults to 100% (`AX_MAX_VOLUME`) when `HKLM\SOFTWARE\Microsoft\CEPlayer` has no saved
  `Volume` (it is saved on exit and restored).
- Window: Fill zoom by default, sized to the video inside the work area (`FitWindowToVideo`),
  centred; dialogs centred on the player (`centerdlg.h`).
- Properties dialog: besides the metadata, walks the filter graph (the splitter = the filter with
  audio/video outputs but no audio/video input; per stream, the filter connected to it = decoder or
  renderer) and shows container (extension + splitter name), file size, overall bitrate (size /
  duration), video/audio codec (FOURCC or `wFormatTag` names), decoder, video size, frame rate,
  bitrates, sample rate, channels, bits. The sample's resolution buffer held 10 characters, which
  cut `1920 x 1080` off. CE 7's MP4 demux reports `AvgTimePerFrame` = 1 s, so the frame rate is
  hidden for MP4; per-stream bitrates show only when the splitter fills them in.

### `vcvrend` cursor auto-hide
- The cursor is blanked after 2 s without movement over the video window (windowed and
  fullscreen) and restored on movement: a 100 ms timer and `SetCursor` with a blank cursor, plus
  `WM_SETCURSOR` while hidden.
- **`WM_SHOWWINDOW` did not arrive** for the video window, so the timer starts from paint, move and
  mouse messages. `WindowFromPoint` may return the parent of the windowed (child) video window, so
  the check accepts the window or an ancestor, with the point inside its rectangle.
- `IVideoWindow::HideCursor` is ignored: the graph sets it for the whole of fullscreen (the base
  classes never acted on it), which kept the cursor hidden while the mouse moved.

## P4 containers (2026-12-01)

Probed with `dsprobe.exe` (catalog item "DirectShow graph probe tool (dsprobe.exe only)",
`BSP_DSPROBE_EXE`: the tool without the probe filter, so the normal filters build the graph;
started without arguments it asks for the file with an Open dialog).

- **How CE 7 picks a splitter:** the buffered file source `{5367ef29-...}` gives its output a
  subtype made from the file extension (`.mpg` -> FOURCC `'mpg'` `{0067706D-...}`), and each
  splitter registers the FOURCCs it takes. With `SYSGEN_DSHOW_MPEG2DEMUX` the MPEG-2 Stream
  Demultiplexer takes `.mpg` (and `.m2p`, `.mpeg`, `.ts`, `.m2t`).
- **`.vob` (done):** no splitter lists `'vob'` (`VFW_E_CANNOT_RENDER`); `platform.reg`
  (`BSP_DSHOW_VCVDEC` block) maps `Media Type\Extensions\.vob` with `"Subtype"` = `'mpg'`, as
  `directx.reg` does for `.mp4`/`.m4v`. Verified: plays as a `.mpg`.
- **DVD LPCM (done, `lpcmdec.dll`, `BSP_DSHOW_LPCM`):** the MPEG-2 demux's "LPCM" pin has subtype
  `MEDIASUBTYPE_DVD_LPCM_AUDIO` `{e06d8032-...}` but a plain PCM WAVEFORMATEX, so the audio renderer
  connected directly and played big-endian samples: loud noise. The filter (merit 0x00900000, above
  the audio renderer) byte-swaps to 16-bit PCM (20/24 bits: the upper 16 of each 2-frame group),
  carries split groups across samples, keeps the first two channels. The demux **strips** the
  7-byte LPCM packet header (first sample logged; the filter would strip it otherwise). Verified:
  clean sound, A/V sync test clip spot on.
- **MPEG-2 program stream stutter (fixed in vcvdec):** the demux delivers video as ~2 KB pack
  chunks. One MMAL input buffer per chunk (10 in flight = 20 KB, a VCHIQ round trip each) gave
  10-17 fps for 25 fps DVD video, blocked the demux and starved the audio (`driver is starved!`,
  `AdjustClock` jumps). `CVcDecoder::SendChunk` packs chunks into one input buffer, sent when a chunk
  with a time arrives (~one frame per buffer, pts kept), at 64 KB, before EOS or a whole-frame send;
  flush/close drop it. Verified in a Release build: stable frame rate, no stutter. Checked + KITL
  adds its own stutter (debug output).
- Harmless: at stop the MPEG-2 demux logs `ReceiveMultiple returned 80040227` once per queued
  sample (Checked builds only): downstream pins answer `VFW_E_WRONG_STATE` while it drains.
- **iTunes `.m4v` (not fixed):** CE 7's MP4 demux drops the video track (`h264dsi.cpp (216)`
  failure) because Apple's iPod `uuid` box comes **before** `avcC` in the `avc1` sample entry
  (verified: the same file with the two boxes swapped plays; the SPS/PPS NAL header bytes
  `0x27`/`0x28` are not the problem). Needs our own MP4 demux (deferred); a remux on the PC that
  writes `avcC` first is the workaround.
- **VC-1 in ASF/AVI (dropped, user decision):** ffmpeg-written WVC1 `.wmv` fails in the ASF reader
  at open (`walker attach failed`, `0xC00D002F`) even with realistic bitrate/max object fields
  patched in; the AVI remux fails with `E_OUTOFMEMORY` (ffmpeg's 1 ms time base -> "1000 fps").
- **`.ts`:** confirmed the MPEG-2 demux builds no output pins (needs a PAT/PMT pin mapper); the test
  file has MPEG-2 video on PID 0x100 and MPEG-1 Layer II audio on PID 0x101 (PMT 0x1000). The demux
  also registers a `WVC1` output type, so VC-1 in `.ts`/`.m2ts` could follow the mapper.

## Pixel aspect ratio (2026-12-01, verified)

Anamorphic video (DVD 4:3/16:9, H.264 with a SAR or MP4 `pasp`) is shown at its display shape,
windowed and fullscreen, from the first frame.

- **The VideoCore decoder reports `par 1/1` for everything**, so the aspect comes from headers
  (`vidinfo.cpp`, moved from vdectest into `vcmmal.lib`, header `src\sharedinc\vidinfo.h`). vcvdec decides
  it **at input connection**, in this order (later wins):
  1. the container's `VIDEOINFOHEADER2` picture aspect (DVD from the MPEG-2 demux: 4:3/16:9; CE's
     MP4 demux writes a bogus 1:1, ignored);
  2. a sequence header in the format block (`MPEG1VIDEOINFO`/`MPEG2VIDEOINFO`; vcvdec now also takes
     the MPEG-2 demux's `MPEG2VIDEOINFO` header, which it ignored before), or H.264 codec data there
     in any form (Annex B, `avcC`, 2-byte length-prefixed `AVC1`: `VidH264ConfigAspect`), or VOL /
     VC-1 headers in extradata. What stream sources (RTSP SDP) are expected to provide;
  3. for H.264/MPEG-4 Part 2: the **MP4 file header**, found through the graph's
     `IFileSourceFilter::GetCurFile` (`VidMp4Aspect`: first video track's `pasp`, else the `avcC`
     SPS VUI, else `tkhd` vs coded size; reads only `moov`, up to 16 MB). CE's MP4 demux leaves the
     format block empty and has the SPS only in the first sample, too late for the player's layout.
  A stream header found in the first 100 samples is the fallback. MPEG-1 aspect codes (a pixel
  shape table, same field) are not used: MPEG-1 stays square.
- vcvdec's zero-copy type is now `VIDEOINFOHEADER2` with the display aspect, so **vcvrend knows it
  at connection** and reports the **display size** (coded width x pixel aspect, same height) through
  `IBasicVideo::GetVideoSize` / `get_VideoWidth` / `GetPreferredAspectRatio` and its default window
  size. Media Player and ceplayer then lay out the right size from the start; ceplayer sizes its
  window once, from `IBasicVideo::GetVideoSize`.
- **Media Player's quirks (KITL, 2026-12-01):** it does not re-lay out after `EC_VIDEO_SIZE_CHANGED`
  in a window; its fullscreen destination is computed from the coded shape (1350x1080 for 720x576
  told 768x576); its source coordinates are in the units of the video size it was told (display
  units: 0,0 625x480 for 640x480 coded at 1179:1208 cropped the picture). So vcvrend converts source
  positions display <-> coded for anamorphic video, and places anamorphic video itself: the display
  shape, as large as fits and centred, in the whole client area in fullscreen, else in the target
  (the colour key and border painting use the same rectangle). Square pixels: unchanged.
- Fallback when the aspect only appears in the bitstream (e.g. H.264 in AVI): the frames carry it,
  vcvrend raises `EC_VIDEO_SIZE_CHANGED` and places the picture correctly; a ceplayer window keeps
  the coded shape (letterboxed inside).

## Next steps
1. P4: TS pin mapper (deferred, to be done later). `mpeg2demux.idl` declares `IMpeg2Demultiplexer`/`IMPEG2PIDMap`; whether `mp2demux` implements them and what its pins deliver is still to be probed.
2. Our own MP4 demux (iTunes files), when worth it.
3. P5: further `ceplayer.exe` polish as it comes up.
