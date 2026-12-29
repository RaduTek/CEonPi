# Display driver (`vc4disp`) and HVS planes

`vc4disp.dll` (class `Vc4GPE`, DDGPE based): GDI acceleration, hardware cursor, DMA fills,
RawFrameBuffer, the DirectDraw YV12 video overlay, the ARGB UI plane, the colour-key cutout and the
32 bpp desktop. Application-facing documentation of the overlay escape: `docs/overlay.md`. Hardware
video decode (VCHIQ/MMAL) that feeds the overlay: `docs/hwdecode.md`.

## Rotation

One line in `config.txt`, read at power on:

| Setting | Display | Values |
|---|---|---|
| `display_lcd_rotate` | DSI | 0, 1, 2, 3 = 0, 90, 180, 270 degrees clockwise |
| `display_hdmi_rotate` | HDMI | the same |
| `lcd_rotate` | DSI | 2 = 180 degrees, done by the panel itself; not every panel can (`docs/dsidisplay.md`) |

The firmware turns the whole output: desktop, boot splash, hardware cursor, video overlay, cutout, UI
plane and OpenGL ES windows. It reports the turned size, so CE runs on an ordinary 1080x1920 screen and
no driver has rotation code. `dsitouch` and `usbtouch` turn their coordinates
(`src\sharedinc\raspi_rotate.h`). Mirroring (`0x10000`, `0x20000`) is not supported by them.

180 degrees costs nothing. **90 and 270 cost speed at 1080p**, because the firmware composes each picture
in memory first. Measured at 60 Hz, 0 degrees against 270:

| | Pi 1 1080p | Pi 1 720p, 270 only | Pi 3 1080p |
|---|---|---|---|
| 1080p25 H.264 in a window | 25 -> 14.7 fps | 25 fps | plays, not measured |
| `glxgears` | 60 -> 17 fps | 50 fps | 60 -> 24 fps |
| Plane update, average | 1.8 -> 25 ms | not measured | 2 -> 10 ms |

So on a Pi 1 use 720p (`hdmi_group=1`, `hdmi_mode=4`) with 90 or 270. Moving pictures can tear at these
angles. One plane update can take 100 ms: the reply timeouts in `vc4disp` (`MBOX_ASYNC_POLLS`,
`OVL_WAIT_MS`, `UI_WAIT_MS`) must stay well above that, or the driver falls back to busy-waiting mailbox
calls. 1080p video plays rotated with `gpu_mem=64` (Pi 1), but not with an OpenGL ES program next to it.

No property tag returns the angle. `OEMInit` asks with the firmware's text command (`get_config`, tag
`0x00030080`, `oallib\disprot.c`), logs `[OAL] Display <id> ..., rotate: ...` and answers
`IOCTL_HAL_MY_GET_DISPLAY_ROTATION`. A name that is not in `config.txt` may come back unanswered; it counts as 0.
Display id 0 is the DSI display, 2 is HDMI.

For tests, `ignore_lcd=1` makes a Pi with both displays use HDMI
(`bench.py boot ... --config ignore_lcd=1 --config display_hdmi_rotate=1`).

> Moved verbatim from `CLAUDE.md` on 2026-11-30 (milestone notes D0-D4, V0-V2, planes).

### Display driver: vc4disp (started 2026-11-23)
- `src\drivers\vc4disp` (`vc4disp.dll`, class `Vc4GPE`, GPE based) replaces `raspiBasic_ddi` step by
  step; the old driver stays as the fallback catalog item.
- How both work today: the OAL allocates the framebuffer at boot (`InitVideoSystem`, 16 bpp =
  `VID_BITSPP`) and describes it as the single mode of `IOCTL_HAL_DDI` (`src\oal\oallib\ddi.c`). The
  `phFrameBase` field carries the **uncached static VA** (`0xA0000000 | pa`), not a physical address.
  `DDHAL_COMMAND_SET_MODE` only stops the on-screen console/splash; `SetPalette`/`Power` are stubs.
  All drawing is GPE software emulation with a software cursor.
- **D0 done and verified (2026-11-23, Pi 1 Model B):** vc4disp loads and boots to the desktop; log
  line `vc4disp: mode 1 1920x1080 16 bpp stride 3840 fb 0xae7fe000` (GWES passes the OAL's `modeId`
  1, which the OAL ignores; `fb` is the uncached `0xA...` view as expected).
- **D1 done and verified (2026-11-23, Pi 1 Model B):** GDI draws through the cached static view
  (`0x8...`, the OAL address table maps all 512 MB) and `FlushRect` cleans the D-cache over the touched
  rows after each blit (`BltComplete`, dst rect), line (bounds + 1 px) and cursor draw/erase. Registry
  `CachedFrameBuffer` (default 1, 0 = old uncached). UI renders correctly. `gdibench.exe`
  (`src\apps\gdibench`, `BSP_GDIBENCH`) at 1920x1080x16, uncached -> cached, kpix/s: Fill 21430 ->
  46071, Invert 1635 -> 2146, Scroll 40135 -> 80575, Text 5022 -> 5609, Upload 36714 -> 43319,
  Readback 21779 -> 40546.
- GPE emulation fast paths at 16 bpp (`public\common\oak\drivers\display\emulrotate\ebbltsel.cpp`
  `EmulatedBltSelect16`): BLACKNESS/WHITENESS, solid PATCOPY, text (0xAAF0), same-format SRCCOPY/SRCAND/
  SRCPAINT/SRCINVERT, 1/4 bpp -> 16 copies. Everything else (DSTINVERT, format conversion `pConvert`
  e.g. 24/32 bpp DIB -> screen, stretch, transparent, alpha) falls to the generic per-pixel path:
  ~2 Mpix/s (the Invert result), i.e. ~1 s per full 1080p screen. Measured with the extended gdibench
  (D1 driver, kpix/s): Up565 42839, Up24 2055, Up32 1862, Stretch 1659, Transp 1767, AlphaC 1003,
  AlphaP 740 - this is why IE7 takes ~1 s to paint a page.
- `GPE::EmulatedBlt` (`gpe\swblt.cpp` `SelectBlt`) already tries three libraries inside `gpe.lib`:
  `FastBltSelect` (`emulrotate\fastblt.cpp`: 32->565 copy, 32->565 and 16->16 alpha, 16->16
  transparent, ...), `EmulatedBltSelectNN`, and GenBlt (`genblt`, a run-time blit code generator; it
  skips alpha and transparent). **`FastBltSelect` returns at once unless the global `g_fUseFastBlt`
  (C++ `?g_fUseFastBlt@@3HA`, default FALSE, nothing in the public tree sets it) is TRUE**; the driver
  sets it (registry `FastBlt`). GenBlt's ARM generator is compiled only under `USE_GENERATED_BLTS`
  (`cpulibs\arm\genblt_cpu\genblt_arm.cpp`); whether the shipped lib has it is unknown, so the driver
  logs `g_CpuFuncs.pfnPCodeToCpuCode`. GPE fills a surface's mask palette (`FormatPtr()`) from the
  XLATEOBJ on first use (`ddi_if.cpp` `SetSurfaceFormat`), which the 565 checks rely on.
- **FastBlt measured (2026-11-23, Pi 1 Model B):** log `vc4disp: FastBlt on, GenBlt code generator off`
  (the shipped ARMv6 GenBlt has no code generator). kpix/s off -> on: Stretch 1659 -> 11943, Transp
  1767 -> 20525, AlphaC 1003 -> 5954, AlphaP 740 -> 3862. Up24/Up32/Invert unchanged (no FastBlt
  routine; FastBlt's 32->565 copy wants a source with an alpha mask, plain 32 bpp DIBs lack one), so
  `vc4blt.cpp` adds the driver's own 24/32 bpp -> 565 copies and 16 bpp DSTINVERT (registry
  `DriverBlt`), gated by probing GPE's colour converter with known colours (`ConverterIs888To565`).
- **DriverBlt verified (2026-11-23, Pi 1 Model B):** kpix/s before -> after: Up24 2082 -> 16023, Up32
  1882 -> 13290, Invert 2145 -> 26607. gdibench's three source tiles (565/24/32 bpp) match, UI and
  IE7 render correctly, IE7 paints pages much faster. Remaining: some lag between mouse-wheel scroll and
  the screen update in IE7 (not investigated).
- **D3 hardware cursor verified (2026-11-23, Pi 1 Model B):** OAL `IOCTL_HAL_MY_MAILBOX_PROPERTY`
  (`ioctl.c` `OALIoCtlHalMailboxProperty`, code in `image_cfg.h`) sends a caller-built list of property
  tags (only `0x0004xxxx` frame buffer and `0x00008010/11` cursor tags, max 1 KB) through the shared
  mailbox buffer. `vc4cursor.cpp` converts CE's AND/XOR masks to 32 bpp ARGB in an uncached
  `AllocPhysMem` buffer and passes its **bus address `0xC0000000 | pa` (works)** to Set cursor info
  (`0x00008010`: w, h, unused, ptr, hotX, hotY; response 0 = valid), then Set cursor state (`0x00008011`:
  enable, x, y, flags=1 framebuffer coords) on every `MovePointer`. 32x32 shapes accepted; arrow, I-beam
  and wait cursors look right; arrow tip and I-beam hotspot both match where clicks land, so (x, y) in
  Set cursor state is the hotspot position. AND=1/XOR=1 (invert) pixels are
  drawn black. Registry `HwCursor` (default 1); any rejected call logs and falls back to the software
  cursor. Log: `vc4disp: hardware cursor on (32x32, hotspot 0,0, image at bus 0xc1854000)`.
  **Hotspot-change fix (2026-12-01, verified on Pi 1 Model B):** `Set cursor info` alone does not
  reposition the overlay when the hotspot changes, and `Set cursor state` ignores unchanged or
  same-frame nudged coordinates until a later move. `vc4cursor.cpp` now draws every shape inside a
  64x64 transparent buffer shifted so its hotspot lands at a fixed `(32, 32)` firmware hotspot
  (`vc4disp: hardware cursor on (64x64, fixed hotspot 32,32, ...)`), so in-place shape changes align
  atomically with the new bitmap.
- **D4 DMA blits (in progress, 2026-11-23):** `vc4dma.cpp`, DMA channel 5 (`DISP_DMA_CHANNEL`,
  `SYSINTR_DISPDMA` = GPU IRQ 21 in the OAL), one control block per row, fills and screen-to-screen
  copies >= `DmaMinPixels`. Firmware "get DMA channels" (tag `0x00060001`) returns **`0x7ff5`** on the
  Pi 1 B (Linux's DT mask is `0x7f35`). **Burst length is critical (verified):** 128-bit transfers with
  `DmaBurst`=8 lost the HDMI signal as soon as the desktop was filled (bus offset `0x40000000`; no DMA
  error, firmware still answered mailbox calls) or hung the whole system on the first fill
  (`0xC0000000`, heartbeat LED stopped). `DmaBurst`=0 with `0x40000000` works: fills land in the right
  place, `solidColor` is already RGB565 (desktop `0x3b74`, taskbar `0xef5b`). Code defaults: `DmaBlt` 0,
  `DmaBurst` 0. Measured with burst 0 (gdibench kpix/s, CPU -> DMA): **Fill 45393 -> 68157 (1.5x)**,
  **Scroll 81138 -> 52432 (slower)**; a copy has to read every beat and single transfers cannot hide
  the read latency. So copies stay on the CPU unless registry `DmaCopy`=1 (default 0); worth retrying
  with `DmaBurst` 2 or 4 (8 broke the bus). Verified with `DmaCopy`=0: Fill 68517 (DMA), Scroll 80151
  (CPU). **`DmaBurst`=2 did not hang**, but fills came out as vertical stripes (8 px colour, 8 px black):
  within a burst the engine reads consecutive source addresses even with `SRC_INC` off, so the fill
  pattern is now 256 bytes (16 beats x 16 bytes) of the colour. With that fixed, **`DmaBurst`=2 hung the
  whole system** on the 6th fill, right after `PWMAUD: open` (audio DMA channel 4 starting). Bursts are
  unsafe on this silicon in our setup (cause unproven: misaligned wide bursts, or two channels
  contending); burst 0 with audio running is fine. **Decision: D4 = DMA fills only, burst 0**
  (code defaults `DmaBlt` 1, `DmaCopy` 0, `DmaBurst` 0).
- **Trap: the framebuffer's physical address is not always `va & 0x1FFFFFFF`.** On 1 GB boards
  (Pi 2/3) it lies above 512 MB and the OAL hands out an `NKCreateStaticMapping` VA (0xC...).
  Masking that VA sent DMA fills into CE's RAM (screen left unpainted, explorer crashed). `SetMode`
  now computes `m_dwFbPhys` once (`FrameBufferPhys`: static view, else the OAL's
  `IOCTL_HAL_MY_GET_HARDWARE_POINTERS` `dwPhysFrameBuffer`, range-checked); DMA, the DirectDraw
  view and RawFrameBuffer use it and switch off when it is 0. Verified on a Pi 3 (2026-12-06):
  `vc4disp: fb va 0xc1400000 is physical 0x3e7fe000`, fills by DMA correct. On the Pi 3 the CPU
  fills faster (gdibench Fill 101842 kpix/s CPU, 58559 DMA), so raspi2 ships `DmaBlt` 0.
- **RawFrameBuffer (in progress, 2026-11-23):** `vc4escape.cpp` answers `GETRAWFRAMEBUFFER`
  (`0x00020001`, Windows Mobile escape; not in the CE 7 headers) by mapping the framebuffer into the
  calling process (`VirtualAllocEx` + `VirtualCopyEx` `PAGE_PHYSICAL` uncached, then
  `VirtualProtectEx` `PAGE_WRITECOMBINE`; one mapping per call). Once handed out, `FlushRect` cleans
  *and invalidates*. Motivation: TCPMP (`C:\Dev\TCPMP`, `common/overlay/overlay_raw.c`) ranks outputs
  DirectDraw (+100), RawFrameBuffer (+95), GAPI (+50), GDI; its GDI path converts and scales into a
  DIB of the output size and then `BitBlt`s it unscaled, which at 1920x1080 costs ~48 ms/frame for the
  copy alone, so 360p video only keeps up at 100% zoom. DirectDraw is not worth doing without a
  hardware YUV overlay.
- **RawFrameBuffer verified (2026-11-23, Pi 1 Model B):** TCPMP picks it automatically and plays
  better, but 360p scaled to 1920x1080 is still not real time (fine at lower desktop resolutions).
- **Cursor moves froze video (fix in progress):** `MovePointer` sent "Set cursor state" synchronously
  for every mouse report from GWES's input thread, and the OAL's `MailboxGetMail`
  (`src\Common\VidConDebugOut\mailbox.cpp`) **busy-waits** for the firmware's reply inside
  `KernelIoControl`, at that thread's high priority, starving lower-priority threads (TCPMP
  decode) and holding GWES locks (GDI mode). Fix: `MovePointer` only queues the newest position; a
  cursor thread (priority 110) sends it at most once per `HwCursorInterval` ms (default 8) and logs
  call timing (`vc4disp: cursor: N firmware calls for M moves, call avg X us, max Y us`).
  **Measured: each "Set cursor state" call takes ~2.2 ms (max ~3.2 ms)** of OAL busy-waiting; ~1.3
  moves per call at 8 ms, so ~20-25% CPU at priority 110 while the mouse moves. Video still stutters,
  a little less. Next: a non-spinning (asynchronous) mailbox path in the OAL (written, untested):
  `IOCTL_HAL_MY_MAILBOX_ASYNC` SEND (OAL checks the caller's complete message in its own uncached
  buffer, posts it, returns) / POLL (reads arrived replies without waiting) / ABANDON. Replies carry
  the message address (data bits), so `OALPropertyWaitReply` in every synchronous path only takes its
  own reply and marks the pending async one as done if it sees it (`MailboxPollMail`, new in
  `mailbox.cpp`). The cursor thread posts "Set cursor state" and polls with `Sleep(1)`; falls back to
  synchronous calls if the IOCTL is missing or a reply times out (100 ms). **Verified (2026-11-23):**
  calls run `async` (~1.9-2.0 ms each, spent sleeping), no `OAL mailbox: dropped` lines, MAC, SD and
  cursor fine; video stutter while moving the mouse is reduced to acceptable levels (not gone).
  TCPMP's `PLAYER.EXE` logs an `Undefined Instruction` exception in `common.dll` after
  `ERROR!!! Calling SetKMode`: its own CPU detection, caught by its handler, harmless. Latent, not
  investigated: the System control panel never showed the CPU speed (`OALIoCtlProcessorInfo` fills
  `dwClockSpeed`). Also seen:
  `VirtualProtectEx` `PAGE_WRITECOMBINE` fails, so the RawFrameBuffer mapping stays uncached.
- **Video overlay (HVS plane), started 2026-11-25, branch `vc4-overlay`.** Plan: hardware-scaled YUV
  overlay through the firmware's **"Set plane" property tag `0x00048015`** (the Linux fkms driver's
  interface; no VCHIQ), then a DirectDraw (DDGPE) overlay for TCPMP. Plan file:
  `~/.claude/plans/playful-twirling-rossum-of-6b25473e-15ff-4757-85fa-3255c3f4c960.md`.
  Message: 60-byte `set_plane` (display, plane_id, vc_image_type, s8 layer; width, height, pitch,
  vpitch; src x/y/w/h 16.16; dst x/y/w/h; alpha, num_planes, is_vu, color_encoding; planes[4] bus
  addresses; transform); disable = same tag with only display + plane_id. Types: YUV420 planar 3,
  YUYV 45, UYVY 47, NV12 52, RGB565 1. Chroma pitch is implied (luma pitch / 2).
  **V0 probe verified (2026-11-25, Pi 1 Model B, firmware Nov 2 2026)** (`vc4overlay.cpp`, registry
  `OverlayProbe`): the tag works **alongside the legacy mailbox framebuffer**, no fkms mode needed.
  `GET_NUM_DISPLAYS` (0x00040013) = 1, `GET_DISPLAY_ID` (0x00040016, index 0) = **2 (HDMI)**,
  `FRAMEBUFFER_GET_LAYER` (0x0004000c) = **-127**. A 320x240 YUV420 plane (BT.601, `color_encoding` 1,
  Y/U/V contiguous, bus `0xC0000000 | pa`, uncached) on **display 2, plane_id 1, layer -126** showed
  above the desktop, scaled smoothly to 640x480 and 960x540, moved, and disappeared on disable;
  colours correct (U/V order right); the hardware cursor stays on top; desktop unaffected.
  **Display 0 shows nothing**: use the id from `GET_DISPLAY_ID`. The tag's req/resp word comes back
  **0x00000000** (no response bit) even when it works, so `MailboxTags`' per-tag response check must
  not be applied to Set plane; the value words come back unchanged.
  **V1 overlay engine verified (2026-11-25, Pi 1 Model B)** with `ovltest.exe` (`src\apps\ovltest`,
  `BSP_OVLTEST`): private escape `VC4OVL_ESCAPE` (`src\sharedinc\vc4ovl.h`: CREATE/DESTROY/SHOW/FLIP/QUERY,
  1-3 buffers mapped into the caller, sequence numbers, `VC4OVL_FLAG_WAIT`), engine in
  `vc4overlay.cpp`, and the cursor thread generalized into a **mailbox thread** (`vc4mbox.cpp`) that
  sends the newest cursor state and the newest plane state in one asynchronous message (the OAL tracks
  only one pending async message). Measured: plane update ~1.8-1.9 ms (async, sleeping), 640x360 YV12
  scaled to 1920x1080 at 30 fps with **74-75% idle**; unpaced flips reach ~330/s. YV12 and I420, moving
  window and clipping (driver clips dst to the screen, cuts src in 16.16) all correct; cursor stays on
  top. **Packed YUY2 (type 45) / UYVY (47): firmware accepts the plane but shows nothing** (fkms does
  not offer them either), so the overlay is planar 4:2:0 only. **The firmware's reply does not mean the
  HVS has left the old buffer:** at 330 flips/s there was heavy tearing; at 30 fps 2 or 3 buffers
  show none or almost none. Reuse a buffer only after a refresh has passed (3 buffers at video rates).
  **Kernel trap (verified in `Z:\private\winceos\coreos\nk\kernel\vm.c`):** `VirtualCopyEx` with
  `PAGE_PHYSICAL` maps *RAM* pages **without** a page reference (`VMCopyPhysical`, `fIncRef` FALSE), but
  releasing the mapping (`VirtualFreeEx`, or the process exiting) still calls `FreePhysPage`. With
  `AllocPhysMem` memory that double-frees every page (`DEBUGCHK failed in physmem.c at line 1060`,
  then `VerifyPhysmemList: In-use page in free-list`, idle stuck at 0%). Map driver RAM into a process
  with `VirtualAllocCopyEx(GetCurrentProcess(), hDst, kernelVa, cb, prot)` instead (locks the pages
  and takes a reference: `VMAllocCopy` -> `VMSetPages` -> `DupPhysPage`); release with `VirtualFreeEx`
  at the 64 KB block base. RawFrameBuffer's `PAGE_PHYSICAL` mapping is safe only because the
  firmware framebuffer lies outside CE's RAM.
  **V2a DirectDraw base verified (2026-11-25):** `Vc4GPE` derives from **DDGPE** (`ddgpe.lib` before
  `gpe.lib`; exports `HALInit`; `ddgpe.lib` supplies `RegisterDDHALAPI`/`GetDDGPE`), primary is a
  `DDGPESurf`, HAL in `vc4hal.cpp` (modelled on Microsoft's vgaflat). `BSP_VC4DISP` adds `SYSGEN_DDRAW`
  (`cebasecesysgen.bat`). `ddraw.dll` loads lazily: the HAL line appears when an app first uses
  DirectDraw, not at GWES start. Video memory is reported as the driver's own uncached
  `VirtualAlloc`+`VirtualCopy(PAGE_PHYSICAL)` view of the framebuffer (as every shipping CE 7 DDGPE
  driver does; `HalLock` moves primary pointers from GDI's cached static view into it). The CE 7
  runtime only queried the Misc/ColorControl/VideoPort callback GUIDs (declined) and never the video
  memory list. **TCPMP on CE 7:** CE 6+ reuse the desktop `IID_IDirectDraw` (`6C14DB80-...`), so
  TCPMP took its desktop DirectDraw path and the debug ddraw raised `0x57`; CE 7's `DDCAPS` also has
  4 extra video-port DWORDs. Fixed in `Y:\TCPMP` (`common\overlay`: always the CE path on CE, CE 6
  IID fallback, CE 6 `DDCAPS` size with old-size retry). Without an overlay TCPMP deliberately falls
  back to RawFrameBuffer (`overlay_ddrawce.c`: blit mode + `dwVidMemTotal`==0 + raw available).
  **V2b DirectDraw YV12 overlay verified (2026-11-25, Pi 1 Model B, TCPMP):** `vc4ddovl.cpp`. Every
  YV12 DirectDraw surface is a `Vc4OvlSurf` (own `AllocPhysMem` buffer, Y/V/U, luma pitch multiple of
  32, mapped into the client with `VirtualAllocCopyEx`, PACSurf pattern; not "video memory").
  Callbacks UpdateOverlay / SetOverlayPosition / Flip (shows the target, waits for the firmware) /
  GetFlipStatus on the shared plane engine (plane state = Y/U/V bus addresses + owner escape or
  DirectDraw). Caps `OVERLAYSUPPORT|FLIP|FOURCC`, FourCC YV12, stretch 250-16000, nominal 16 MB
  `dwVidMemFree`. Result: 360p MPEG-4 scaled to 1080p plays smoothly, no tearing (2-buffer flip
  chain), CPU ~75% (60-80%) vs 100% and heavy tearing with RawFrameBuffer; full-screen toggle resizes
  the overlay; cleared on exit. **Accepted limitation (user, 2026-11-25):** no colour key, so windows
  over the video area are hidden by the plane (options if revisited: hide/crop the plane when covered,
  or a 32 bpp desktop with alpha above the video plane). TCPMP Debug-kernel noise:
  `Virtual free failure!!! addr: 0x00000000` is TCPMP's `FreeBlock` freeing an empty block.
- **Window compositor + XAML (2026-11-27, Pi 1 Model B):** the Video Player / Photo Viewer items set
  `SYSGEN_COMPOSITION` (compositor.exe + gdicompositor.dll); GWES then wants one DirectDraw surface
  **in video memory** per window and child window (no fallback: `Failed to create surface,
  sc=0x8876017c` otherwise). `vc4vidmem.cpp` serves them from a lazily committed cached RAM heap
  (registry `VideoMemoryMB`, default 32; Control Panel at 1080p filled 32 MB, 64 is safer); errors
  gone, verified. Still unexplained: Control Panel applet windows lose their frames under composition.
  XAML (Silverlight) apps do not need the compositor. Blit profiler (`vc4prof.cpp`, registry
  `BltProfile` = report seconds, default 0) on Music (mplayer.exe, 720p): **no GDI alpha blits at
  all** (XAML blends in software itself), blits only 1-3% of time, top item the compositor's
  32 bpp window -> 16 bpp copy at ~15 Mpix/s; idlemon shows the CPU saturated by XAML rendering
  itself. `DriverAlpha` RGB565 alpha routines (`vc4blt.cpp`) are committed **off** and untested.
- **Compositor dropped (user decision, 2026-11-29):** the XAML 10-ft UI does not need it and it made
  GDI apps choppy (screen presents ~3/s while an app draws continuously; raising
  `NotifyThrdPrio256` to 250 helped only a little). The video-memory heap stays (harmless).
- **ARGB plane probe verified (2026-11-29, Pi 1 Model B, 720p, `OverlayProbe`=2, all 5 stages; plane
  alpha works on ARGB and YUV planes, ARGB planes scale smoothly):**
  Set plane with `vc_image_type` **43 = ARGB8888** works next to the 16 bpp legacy framebuffer; pixels
  are `0xAARRGGBB` (blue in the low byte); plane 2 at layer fb+2 shows above the YUV plane 1 (fb+1);
  the HVS blends **premultiplied** alpha (`src + dst * (1 - a)`), the same convention as GDI
  `AlphaBlend` with `AC_SRC_ALPHA`. So a straight-alpha source must be premultiplied first, and an
  alpha-0 pixel with non-zero RGB *adds* its colour. Consequence for a 32 bpp desktop: GDI writes
  alpha 0, so desktop pixels would need alpha 255 (or a framebuffer alpha mode that treats 0 as
  opaque, unverified) to be opaque over a video plane below them.
- **32 bpp desktop (branch `vc4-argb`, 2026-11-29, verified on a Pi 1 Model B, 720p):** catalog item
  `BSP_VID32` (`image_cfg.h` `VID_BITSPP` 32; the `oallib` and `VidConDebugOut` `sources` add
  `-DBSP_VID32`; needs src\oal and src\Common rebuilt). The OAL allocates the 32 bpp framebuffer with
  one property message (`video.cpp` `AllocFrameBufferProp`: phys/virt size, depth, pixel order,
  alpha mode 2 = ignored, allocate, get pitch). **Pixel order 1 ("RGB" in the docs) shows red and
  blue swapped; 0 gives `0x00RRGGBB` (bytes B, G, R, A), the GDI/DIB layout.** Mode info reports
  bit fields `ff0000/00ff00/0000ff`. vc4disp's 565-only paths switch themselves off; `vc4blt.cpp`
  `SelectDriverBlt32` adds Invert, 24->32, 565->32, transparent 32->32 and alpha onto 32 bpp
  (8-bit exact). gdibench kpix/s generic -> driver: Invert 2007 -> 15564, Up565 1505 -> 12204, Up24
  2051 -> 17072, Transp 1629 -> 14246, AlphaC 955 -> 6694, AlphaP 843 -> 4230; Fill 45711, Scroll
  43398, Upload 29705, Readback 27576, Up32 29803; Stretch still generic (1578).
- **The firmware framebuffer never shows a plane below it (2026-11-29, verified, fb alpha probe
  `OverlayProbe`=3 on the 32 bpp desktop):** a YUV plane at layer fb-1 (-128) stayed hidden under
  every pixel, whatever the top byte, with the framebuffer allocated in alpha mode 2 or 0 and with
  modes 2/0 set at run time (both stored and read back; mode 1 is refused, answer 0). So anything
  that must appear over video goes on HVS planes **above** the video plane (plan: an app-owned
  ARGB UI plane, then a driver "cutout" plane for colour-keyed windows). The OAL keeps alpha mode 2.
- **ARGB UI plane verified (2026-11-29, Pi 1 Model B, 720p, 16 and 32 bpp desktops):**
  `vc4uiplane.cpp`. Same escape as the video overlay (`vc4ovl.h`): CREATE with
  `VC4OVL_FOURCC_ARGB` makes an app-owned plane (plane id 2, layer fb+3; fb+2 reserved for a cutout
  plane), other commands reach it with `VC4OVL_FLAG_UI`; SHOW takes a plane alpha
  (`VC4OVL_FLAG_ALPHA` + `dwAlpha`, request V1 size still accepted). Pixels `0xAARRGGBB`
  premultiplied. Buffers are **cached** in the driver and the app and read by the HVS through the
  `0xC0000000` alias; the mailbox thread's whole-cache clean before each message is enough (no
  stale pixels seen). Video and UI updates go out in one mailbox message and share the sequence
  numbers. Tests: `ovltest` phase 7 (video + UI plane, pulsing plane alpha) and `osdtest.exe`
  (`BSP_OSDTEST`, fake media OSD over the desktop until its control window closes): both correct;
  with TCPMP playing through the DirectDraw overlay the OSD stays above the video and the desktop.
- **Cutout plane / DirectDraw destination colour key verified (2026-11-29, Pi 1 Model B, 720p,
  16 bpp, TCPMP windowed): menus and windows over the video show correctly.** `vc4cutout.cpp`:
  plane 3 at fb+2, ARGB, a **screen-sized** image (pixel = screen pixel; the plane crops the
  video's clipped dst rect 1:1), desktop pixels converted 565/x888 -> `key ? 0 : 0xFF000000|RGB`,
  kept current from `FlushRect` (every primary write). `HalSetColorKey` takes
  `DDCKEY_DESTOVERLAY` (`DDGPESetColorKey` rejects it); caps `DDOVERLAYCAPS_CKEYDEST` (CE 7 has no
  `DDCKEYCAPS_DESTOVERLAY`). The CE 7 runtime **does** fill the primary's `ddckCKDestOverlay`
  (log: key 0x2004 from both). Registry `Cutout` (default 1). **Firmware trap (verified): only
  one "Set plane" tag per mailbox message works** - a cutout tag after the video tag in the same
  message never showed; Linux fkms also sends one per call. The mailbox thread now sends
  video, cutout and UI updates as separate messages. Conversion cost: 75-185 ns/pixel with an
  uncached cutout buffer, still ~100-240 ns/pixel with it cached + row clean (statistics line
  `cutout: 256 desktop updates, ...`, Debug image), so caching did not measurably help; a slight
  lag the user felt was gone in the same test (per-tag logging was removed at the same time).
  Unexplored: the Debug build's unoptimized loop, two pixels per read.
  `HalCanCreateSurface` refuses overlay surfaces in any format but YV12 (`DDERR_INVALIDPIXELFORMAT`):
  DDGPE otherwise made TCPMP's RGB fallback (a PNG album cover with alpha) an ordinary surface whose
  UpdateOverlay failed, leaving the key colour on screen; refused, TCPMP draws the picture itself
  (verified).
- **Escape colour key (B2) verified (2026-11-29, Pi 1 Model B, 720p, 16 bpp):** SHOW of the video
  overlay with `VC4OVL_FLAG_KEYDEST` + `dwColorKey` (screen pixel format; new last request field,
  `VC4OVL_REQUEST_V1_SIZE`/`_V2_SIZE` keep older apps working, the UI plane checks `dwAlpha`
  against V2) drives the same cutout as DirectDraw. `ovltest` phase 8 (magenta key, a GDI box
  bouncing over moving video): box shown over the video, 29.9 fps, 0 failed; TCPMP keying and the
  OSD over TCPMP unchanged. Edge artefacts remain while the box and the video move (black/magenta
  trails, even with every pixel painted once and the key painted only after a waited move);
  accepted, TCPMP shows none. **Application-facing documentation of the escape (video overlay, UI
  plane, colour key) is `docs/overlay.md`.** B3 (AlphaBlend translucency into the cutout) is parked:
  XAML hands the driver opaque pixels and translucent UI over video belongs on the UI plane.
- **Overlay vertical decimation verified (2026-12-01, Pi 1 Model B, 1080p H.264 in ceplayer):** a
  1080p plane shrunk to 25-50% (e.g. 736x414) made the HDMI output go "out of range" while the
  decoder ran; pausing brought it back, 360p never did it. Probably HVS time/bandwidth (the plane
  reads every source line it shrinks, plus the screen-sized cutout plane and decoder traffic;
  cause not measured). `OverlayBuildTag` now multiplies the pitch by d (2/4/8) and divides the
  height and source rect, so the plane reads every d-th line and never shrinks more than 2x
  vertically; the firmware derives the chroma pitch from the luma pitch, so chroma follows.
  Verified: HDMI stays up through the whole range. Log `vc4disp: overlay: vertical decimation d (...)` on each change.
  Registry `OverlayDecimate` (default 8, 1 = off).
- TCPMP's "Show video in background" (`PLAYER_SHOWINBACKGROUND`, default off on CE): TCPMP hides
  the overlay itself when it thinks it is not the foreground app (`player.c` `UpdateVideoEx`); a
  hidden paused video is TCPMP behaviour, not the driver.
- **D2 dropped (user decision, 2026-11-23):** the firmware already picks the native resolution per
  display and `config.txt` can override it, which beats registry settings plus an image rebuild.
  Depth stays **16 bpp RGB565**, fixed at compile time by `VID_BITSPP` (`image_cfg.h`) and requested by
  the OAL's `InitVideoSystem`, so `config.txt` `framebuffer_depth` has no effect. 24 bpp would need the
  OAL's 24 bpp masks in `GetVideoSettings` fixed (they are 32-bit positions) and has no fast blit paths;
  the boot console does not support 32 bpp.
- Plan: D0 copy + clean-up (no behaviour change);
  D1 speed up drawing (GDI reads from uncached memory: cached shadow surface or write-combined
  mapping); D2 driver-owned mode set through a generic mailbox property-tag IOCTL (16/32 bpp, blanking
  for `PowerHandler`); D3 firmware hardware cursor (tags `0x00008010/11`, unverified); D4 DMA fills and
  copies (bus addresses, interrupt, free channel; raspiBasic's disabled code used channel 1, which the
  Linux DT mask `0x7f35` reserves for the VideoCore - check); D5 optional DirectDraw flip/vsync. V3D
  (OpenGL ES) is out of scope.
