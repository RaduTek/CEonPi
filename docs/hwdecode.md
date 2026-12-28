# Hardware video decode (VCHIQ, MMAL, `vdectest`)

The VideoCore's video decoder reached from CE: `vchiq.dll` (VCHIQ transport, FreeBSD port, user
interface `VCQ1:`), the MMAL client `vcmmal.lib`, the test app `vdectest.exe`, decoding zero copy
into buffers that vc4disp's overlay shows by bus address (`docs/overlay.md`). DirectShow filters
built on it: `docs/dshow.md`. Plan file: `~/.claude/plans/vc4-hwdecode.md`.

> Moved verbatim from `CLAUDE.md` on 2026-11-30 (milestones H1-H6).

- **Future goal (user, 2026-11-23): VCHIQ.** The real video acceleration path: HVS YUV planes
  (hardware scaling and colour conversion through dispmanx) and hardware decode (MMAL/OpenMAX) are
  only reachable through the firmware's VCHIQ interface, not the mailbox. A DirectDraw overlay would
  sit on top of that.
- **Hardware video decode (planned 2026-11-29, nothing built):** VCHIQ transport (`vchiq.dll`, FreeBSD
  port) + user-mode MMAL client + `vdectest.exe`, decoding into vchiq-owned buffers the overlay plane
  shows by bus address (zero copy); later DirectShow filters and fdk-aac. Plan with milestones H1-H6 and
  the reference facts: `~/.claude/plans/vc4-hwdecode.md`. References in `C:\Dev` (`freebsd`,
  `raspberrypi\{linux,userland}`, `ffmpeg`, `fdk-aac`).
  **H1 verified 2026-11-29 (Pi 1 Model B):** slots at bus `0x4xxxxxxx` (BusOffset `0x40000000` works),
  `VCHIQ_INIT` answer 0, VideoCore side initialised at once, CONNECT done with 1 doorbell (VCHIQ v8).
  **H2 verified 2026-11-29 (Pi 1 Model B, firmware Nov 2 2026 `13c4219f`):** `vcgencmd.c` ('GCMD' v1:
  command text + NUL in, int32 error + text out) and `vcsm.c` ('SMEM' v1, our own code from the vc-sm-cma
  protocol) open at load; registry `Probe`=1 logs: `arm=192M`, `gpu=64M`, H264/MPG4/H263 enabled.
  MPG2/WVC1 are disabled in the stock firmware; the user enables them with a local 1-byte `start.elf`
  patch that must never be committed (`LICENCE.broadcom` allows redistribution only without
  modification; the repo keeps the stock file). SMEM client version 2 acknowledged (release
  callbacks), import of `0xC0000000|pa` accepted (vc handle `0xc0000002`), RELEASED 1 ms after FREE.
  `VC_MEM_REQUEST` (the VideoCore asking us for memory) is logged and refused (address 0) so far.
  **H3 verified 2026-11-29:** user-mode interface `VCQ1:` (`src\sharedinc\vchiqapi.h`, `vchiquser.c`: service
  open/close, message send/receive via per-service queues, MEM_ALLOC/FREE = contiguous uncached block
  mapped into the caller with `VirtualAllocCopyEx` and imported via SMEM, freed only after RELEASED;
  handle close = services first, then memory). Registry `KeepMemory` (KB, default 0): released blocks of
  256 KB and more stay with the driver for the next MEM_ALLOC of the same size, up to this total. For
  boards with little memory: once the free pages are scattered, a 1080p decoder finds no 3 MB in one
  piece ("cannot allocate 3133440 contiguous bytes") even with 40 MB free. MMAL client `src\Common\vcmmal` (`vcmmal.lib`,
  `src\sharedinc\vcmmal.h`; wire structs `src\sharedinc\mmalwire.h` from userland, struct typedefs end in `_MSG`
  because the message-id macros have the bare names). Traps: the port-info reply's `found` field is
  never set by the firmware (Linux: "unused"), check `status` only. `vdectest.exe` (`BSP_VDECTEST`)
  probe: `ril.video_decode` = 1 input, 1 output, 1 clock port; input recommends 20 x 80 KB buffers;
  input encodings MP4V H264 MVC MJPG WVC1 H263 MP2V VP6 VP7 VP8 SPRK THEO (plus 3 zero entries); H.264,
  MPEG-4, H.263, MPEG-2, WVC1 and WMV3 formats all accepted at commit (WMV3 is not in the list:
  real decoding decides); 1920x1080 output = I420 1920x1088, one buffer of 3133440 bytes min/rec,
  the same layout as vc4disp's overlay (pitch 1920, U at pitch*1088).
  **H4 verified 2026-11-29 (Pi 1 Model B, 1280x720 desktop):** vc4disp video overlay with external
  buffers (`vc4ovl.h` `VC4OVL_FLAG_EXTERNAL`: CREATE with format/size/pitch allocates nothing, FLIP
  takes Y/U/V bus addresses; request V3 size defined by field offset so older apps still work; see
  `docs/overlay.md`). `ovltest` phase 9 (`-external`): three 1920x1088 I420 frames from `VCQ1:`
  MEM_ALLOC, cropped to 1080 and scaled: correct picture, crop hides the 8 extra rows, edge ladder
  shows no lost pixels on any side, 30 fps with 0 failed flips, flip ~2 ms, idle 76%; phases 1-8
  unchanged. New owner watch (`OverlayWatch`, every 500 ms) destroys the escape overlay of a dead
  process; `ovltest -external -nodestroy` verified: vchiq released the 3 frames, then vc4disp hid
  the plane (frames are freed up to 0.5 s before the hide: the HVS may briefly scan freed memory).
  **H5 trap (observed 2026-11-29):** an MP4 container fed to `ril.video_decode` as a raw MPEG-4
  elementary stream (iTunes `.m4v` taken for an ES by its extension) produced no frames and wedged
  the firmware's MMAL worker: port disable, component disable/destroy and later component creates got
  no reply until a reboot, while VCHIQ itself stayed fine. `vdectest` now sniffs the first box.
  **H5 verified 2026-11-30 (Pi 1 Model B, 1280x720 desktop, default 64 MB GPU memory):** hardware
  decode to the overlay, zero copy end to end (`vdectest FILE`; `vdecplay.cpp`, `mp4read.cpp`).
  H.264 1080p 24.9 fps (95 s, 0 dropped, 0 lost), 720p 23.9, 360p iPod 29.9, MPEG-4 Part 2 480x360
  24.9 fps, CPU idle 58-63% (76% with the decoder stalled, so decode costs ~15-18%).
  **Key trap: the bus alias of imported memory.** On the Pi 1 the ARM's writes go through the
  VideoCore's L2 cache; buffers imported with `0xC0000000` (L2 bypassed) made the decoder read stale
  input whenever it read soon after we wrote: corrupt/green pictures, lost frames (gaps in output pts),
  a 720p file swallowing 2400 frames and decoding 10. Fixed by `SmemImportAlias` = `0x80000000`
  (registry, `vcsvc.h`; the L2-coherent alias Raspberry Pi Linux uses for DMA on the BCM2835); the
  HVS reads the frames through it too. Many wrong turns before this (flow control, buffer counts,
  FFmpeg parameters) were chasing this one cause. Setup now mirrors Linux `bcm2835-codec` (the only
  reference with zero copy into ARM memory): input format flags 0, `FRAME_END`(+`KEYFRAME`) per
  frame, SPS/PPS/VOL as bitstream before the first frame, pts only, 512/768 KB input buffers,
  `buffer_num` 33 (firmware header pool), 11 output buffers; feed only while the decoder holds >= 3
  empty output buffers. MP4s are recognised by their first box (iTunes `.m4v` are MP4).
  Also verified 2026-11-30: MPEG-2 ES (576p/480p DVD, 720p, 1080p, 1080i) and 1080p VC-1 (Blu-ray
  ES) decode cleanly (needs the user's patched `start.elf`). **The decoder reports `par 1/1` for
  every stream, anamorphic ones included**, so `vdectest` takes the pixel aspect from MP4 `pasp`,
  else the stream header (H.264 SPS VUI, MPEG-2 sequence header DAR, MPEG-4 VOL, VC-1 sequence
  header; `vidinfo.cpp`), else MP4 `tkhd`; verified on DVD 16:9 (64:45, 32:27) and a `pasp`
  4995:4264 H.264 file. 1080i MPEG-2 reports interlace mode 3 and is shown without deinterlacing.
  **WMV3 (VC-1 Simple/Main, `.wmv`) does not decode (2026-11-30):** fed from RCV files (encoding
  `WMV3`, 4-byte STRUCT_C as input extradata, as userland `rcv_reader.c` + `mmalplay`), the input
  port refused its buffer commit with `EINVAL` on three files; WMV3 is not in the decoder's
  input-encoding list either (the probe's format-only commit is accepted, but that proves nothing).
  The RCV reader was removed again; hardware VC-1 means WVC1 (Advanced profile) only.
  **H6 robustness (2026-11-30, Pi 1 Model B, verified):** `vdectest` options `-seek S` (MP4, flush and
  jump to a key frame), `-loop N`, `-hold`, `-runs N`, `-flushdisable`; a memory line before/after
  every run (`vcmem.cpp`: CE free, vchiq `IOCTL_VCHIQ_MEM_STATS`, VC `get_mem reloc/malloc` through a
  second user-mode `GCMD` connection, which the firmware accepts). Seek: `PORT_ACTION_FLUSH` on input
  then output returns every buffer in 3-5 ms, decoding resumes cleanly (11 seeks on 1080p H.264).
  **vchiq leak fixed:** `ReleaseMem` sent the SMEM FREE before putting the block on the RELEASED list;
  the RELEASED often arrived first and matched nothing, losing 1-4 buffers (768 KB / 3 MB) per run.
  The block now goes on the list first; 483 allocs / 483 released over 23 runs, CE free steady.
  **Elementary streams are read 64 KB at a time:** 768 KB reads from a USB stick stalled the display
  loop (~12 dropped frames per 15 s on MPEG-2/VC-1); now 0. **EOS:** the decoder answers the EOS for
  H.264 but not for VC-1 (nor MPEG-4 Part 2, which kept its last 4 frames), even sent Linux-style
  (no memory, pts 0) after the codec's end-of-sequence code; `vdectest` takes a 5 s silence as the
  end. Containers other than MP4 (ASF, AVI, MKV, PS, TS) are refused with a message.
  Other observed traps (2026-11-29, zero copy, 64 MB GPU memory): FFmpeg's
  `MMAL_PARAMETER_EXTRA_BUFFERS`=10 on the output port made a 1080p decode fail at once with a flood of
  `ENOSPC` error events, after which the MMAL worker stopped answering (reboot); FFmpeg's input
  `MAX_NUM_CALLBACKS`=-11 coincided with green lower picture areas; neither is used. Flow control by
  counting "fed - decoded" frames stalls (the decoder does not output one frame per input frame);
  `vdecplay.cpp` paces by decode time (1 s lead over the newest output) and gives the decoder
  11 output buffers in ARM RAM.
  Code: `src\drivers\vchiq` (catalog item `BSP_VCHIQ`; FreeBSD core +
  `vchiq_cecompat.h` OS layer + `vchiq_ce.c` platform + `vchiqdrv.c`), OAL `SYSINTR_VCHIQ` = 21 (ARM
  doorbell 0, basic IRQ bit 2, `intr.c`). `VCHIQ_ENABLE_DEBUG` must stay 1: it sizes `debug[]` inside the
  shared slot-zero layout the firmware checks. `VCHIQ_MAX_SERVICES` is 64 (was 4096: one semaphore each).
  Trap: Git Bash `sed -i` on a CRLF file stripped every CR; edit LF and re-add `\r`, then check.
