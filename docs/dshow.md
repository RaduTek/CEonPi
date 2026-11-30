# DirectShow filters (VideoCore video decoder, AAC decoder)

DirectShow filters that let CE 7 players (`ceplayer.exe`, the CE 6 Windows Media Player sample
rebuilt for CE 7; any app that calls `IGraphBuilder::RenderFile`) play MP4/AVI/MPEG files with the
VideoCore decoding the video and the ARM decoding AAC sound. Builds on the hardware decode work
(`docs/hwdecode.md`: VCHIQ, MMAL client `vcmmal.lib`, `vdectest`).

Plan file (milestones, decisions): `~/.claude/plans/vc4-dshow.md`. This file is the state of the
work and what was learned. **Status 2026-11-30: P0 verified; P1 builds and connects, P3 decodes
nothing yet (fdk-aac investigation below). Nothing of P0-P3 is committed yet** (branch `vchiq`,
last commit `5042a64` = H6).

## Milestones

| | What | State |
|---|---|---|
| P0 | `dsprobe.exe` + `dsprobeflt.dll` (probe sink filter) | verified 2026-11-30 |
| P1 | `vcvdec.dll`: VideoCore video decoder filter, CPU copy to YV12/I420 | builds, connects to the VMR; no playback yet (blocked by audio) |
| P2 | zero-copy overlay renderer (`vcvrend.dll`) | not started |
| P3 | `aacdec.dll`: AAC decoder filter on fdk-aac | builds; every frame fails to decode (below) |
| P4 | MPEG-2 PS/TS and VC-1 containers | not started (TS needs a pin mapper) |
| P5 | player integration | not started |

Target player: **`ceplayer.exe`** (source at `Y:\CEPLAYER`, the CE 6 sample). The Silverlight
media player is not a target (user decision 2026-11-30: it needs the compositor, which performs
badly).

## Code layout (`raspi2\src\dshow`)

- `dirs` - `common`, `dsprobeflt`, `dsprobe`, `vcvdec`, `fdkaac`, `aacdec` (in that order).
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
- `fdkaac\` - Fraunhofer FDK AAC decoder subset (see below), `fdk_*.lib`.
- `aacdec\aacdec.cpp` - the AAC `CTransformFilter`.

Every filter is its own catalog item, DLL, `platform.bib` block and static `platform.reg`
registration (no `DllRegisterServer` at run time):

| Item | Variable | Image | Merit | Sysgen (`cebasecesysgen.bat`) |
|---|---|---|---|---|
| DirectShow probe (test only) | `BSP_DSPROBE` | `dsprobe.exe`, `dsprobeflt.dll` | 0xF0000000 | DSHOW, MP4DEMUX, MPEG2DEMUX |
| VideoCore video decoder (DirectShow) | `BSP_DSHOW_VCVDEC` | `vcvdec.dll` | 0x00900000 | DSHOW, MP4DEMUX |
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
- Verified 2026-11-30 (ceplayer, 720p H.264 MP4): connects, **the VMR accepts YV12** (2 YV12
  overlay surfaces on vc4disp, colour-key cutout on), decoder opens in ~250 ms, SPS/PPS kept
  (806 bytes), frames decoded (format change 1280x720). Playback blocked by audio (P3).
- Open: `GWES Hook fails to flip. IDirectDrawSurface::Flip fails. 0x80004001` (E_NOTIMPL) from the
  VMR's presenter - a vc4disp DirectDraw path TCPMP never used; check once the graph runs.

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
  transport 3.0.0, tools, PCM downmix, limiter, DRC); stream info after the first errors; after
  3 failed frames one reopen without `AAC_PCM_MIN/MAX_OUTPUT_CHANNELS`.

### The open problem (2026-11-30)
- Raw mode, config accepted (0x0), every frame still fails with **0x5 AAC_DEC_UNKNOWN**. Stream info
  after the error: rate 0 (core 44100), frame 0 (core 1024), **channels 0** (core 0, config 2),
  AUs 0, bytes counted, none bad. The reopen without the channel parameters fails the same way.
- fdk sets AAC_DEC_UNKNOWN exactly when a parsed frame yields **no channel elements**
  (`libAACdec/src/aacdecoder.cpp` ~3209, `aacChannels == 0`): the raw_data_block parsing does not
  find the CPE, i.e. the bit reader / element parser misbehaves. That code is portable C++ that
  works on Android/ARM with GCC, and the call sequence matches FFmpeg's.
- Suspect: **VS2008's ARM optimizer** (Checked/Release compile with `-Ox -Os`). Experiment in the
  tree, untested: every `fdkaac\lib*\src\sources` sets `ENABLE_OPTIMIZER=0` (`-Od`) with a comment.
  If audio then decodes: bisect which library/file breaks under optimisation, re-enable it
  elsewhere, document it in `fdkaac\README.txt`. If not: add a bit-reader self-test to the
  filter. (No host compiler to test on the PC: VS2019 has no C++ tools, WSL cannot start.)
- Host-side tooling prepared in the session scratchpad (`fdktest.cpp`: the filter's call sequence
  on an ADTS file, build script for an x86 and an x86-with-`__arm__` variant; FFmpeg can make the
  test file: `ffmpeg -f lavfi -i "sine=frequency=440:duration=5:sample_rate=44100" -ac 2 -c:a aac
  -b:a 128k -f adts test.aac`). Usable once a C++ compiler is installed.

## Next steps
1. AAC: result of the `-Od` experiment, then the fix; MP4 playback with sound and picture in
   ceplayer (H.264 + AAC), seeking.
2. vcvdec with AVI (Xvid + MP3), VCD `.mpg` (MPEG-1 via MP2V), MPEG-2 `.mpg`; the VMR Flip
   E_NOTIMPL.
3. P2 zero-copy renderer (IVideoWindow/IBasicVideo, external overlay buffers, colour key).
4. P4: TS pin mapper, ASF `WVC1`. Commit the tested parts on `vchiq` (or a `dshow` branch).
