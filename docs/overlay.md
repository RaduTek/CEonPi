# Video overlay and UI planes (`vc4disp`)

The display driver `vc4disp` can put images on VideoCore **HVS planes** next to the desktop: a
hardware-scaled YUV video picture, an application's own ARGB user interface (an OSD, or a whole
10-foot UI) above it, and a colour-key "cutout" that keeps ordinary windows visible over the
video. The planes are composited by the display hardware at no CPU cost.

This page is for **application writers**: which interface to use, the driver's private API
(`src/sharedinc/vc4ovl.h`) with examples, and the rules that keep the picture correct. Driver internals
and the measurements behind them are in `CLAUDE.md` ("Display driver: vc4disp").

## Planes and stacking order

From bottom to top:

| Layer | What | Owner |
|---|---|---|
| Desktop (legacy firmware framebuffer, layer -127) | GDI: windows, menus, taskbar | GWES |
| Video overlay (plane 1, fb+1) | one YUV 4:2:0 image, scaled and colour-converted | DirectDraw or one app (escape) |
| Cutout (plane 3, fb+2) | copy of the desktop over the video, transparent where the colour key is | driver |
| UI plane (plane 2, fb+3) | one app's ARGB image, per-pixel and plane alpha | one app (escape) |
| Hardware cursor | the mouse pointer | driver |

The desktop can **never** show anything below it (verified with every framebuffer alpha mode), so
everything that must appear over video has to be a plane above the video: the UI plane for
translucent application UI, the cutout for normal windows.

## Which interface to use

| You want | Use |
|---|---|
| A video player in a window, with menus/dialogs over the video | **DirectDraw** YV12 overlay with `DDOVER_KEYDEST` (what TCPMP does), or the escape with `VC4OVL_FLAG_KEYDEST` |
| Full-screen video with a translucent OSD / 10-foot UI over it (e.g. a Media Center extender drawing RGBA UI bitmaps) | Escape: video overlay + **UI plane** |
| An OSD over someone else's video (any player) | Escape: **UI plane** alone |
| Translucent GDI drawing (`AlphaBlend`) over video | Not supported (opaque only through the colour key); put it on the UI plane |

Standard DirectDraw exposes only the YV12 video overlay (one, with a destination colour key). The
UI plane is reachable only through the private escape below.

## Enabling it

- Catalog item **Display: VideoCore IV (vc4disp)** (`BSP_VC4DISP`; adds DirectDraw, `SYSGEN_DDRAW`).
- Registry `HKLM\Drivers\Display\vc4disp\Config` (defaults in `platform/raspi1/files/platform.reg`):
  - `Overlay` = 1: answer the escape (video overlay and UI plane). 0 = the escape is unknown.
  - `Cutout` = 1: destination colour key (DirectDraw and escape). Costs a screen-sized ARGB buffer
    (3.6 MB at 720p, 8 MB at 1080p) while keyed video is shown.
- Test programs: **Video overlay test** (`ovltest.exe`, `BSP_OVLTEST`) and **OSD test**
  (`osdtest.exe`, `BSP_OSDTEST`).

## The private escape (`vc4ovl.h`)

Include `<vc4ovl.h>` (`src/INC`, on the BSP include path). Every command is one `ExtEscape` on a
screen DC:

```c
#include <windows.h>
#include <vc4ovl.h>

static BOOL Ovl(HDC hdc, DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo)
{
    pReq->dwSize = sizeof(*pReq);
    pReq->dwCommand = dwCommand;
    pInfo->dwSize = sizeof(*pInfo);
    return ExtEscape(hdc, VC4OVL_ESCAPE, sizeof(*pReq), (LPCSTR)pReq,
        sizeof(*pInfo), (LPSTR)pInfo) > 0;     // > 0 ok, < 0 failed (GetLastError), 0 unknown
}
```

Check first that the driver knows the escape:

```c
DWORD dwEsc = VC4OVL_ESCAPE;
HDC hdc = GetDC(NULL);
BOOL fHave = ExtEscape(hdc, QUERYESCSUPPORT, sizeof(dwEsc), (LPCSTR)&dwEsc, 0, NULL) > 0;
```

### Commands

| Command | Request fields | Effect |
|---|---|---|
| `VC4OVL_CMD_CREATE` | `dwFourCC`, `dwWidth`, `dwHeight`, `dwBuffers` (1..3) | Allocates the buffers, maps them into the caller, returns them in `VC4OVL_INFO.pFrame[]`; hidden until SHOW |
| `VC4OVL_CMD_SHOW` | `rcSrc` (image pixels), `rcDst` (screen pixels), `fShow`; optional `dwAlpha`, `dwColorKey` | Shows / moves / scales / hides the plane |
| `VC4OVL_CMD_FLIP` | `dwBuffer` | Displays that buffer from now on |
| `VC4OVL_CMD_QUERY` | - | Fills `VC4OVL_INFO` only |
| `VC4OVL_CMD_DESTROY` | - | Hides the plane, unmaps and frees the buffers |

`dwFourCC` picks the plane at CREATE: `VC4OVL_FOURCC_YV12` / `VC4OVL_FOURCC_I420` = the video
overlay, `VC4OVL_FOURCC_ARGB` = the UI plane. All later commands address the **video overlay**
unless `dwFlags` has `VC4OVL_FLAG_UI`.

Flags (`dwFlags`):

| Flag | Meaning |
|---|---|
| `VC4OVL_FLAG_WAIT` | SHOW / FLIP return once the firmware has answered the plane update |
| `VC4OVL_FLAG_UI` | The command is for the UI plane |
| `VC4OVL_FLAG_ALPHA` | SHOW of the UI plane: `dwAlpha` (0..255) is the plane alpha (255 otherwise) |
| `VC4OVL_FLAG_KEYDEST` | SHOW of the video overlay: destination colour key `dwColorKey` (below) |

`VC4OVL_INFO` returns the layout (`dwPitch`, `dwChromaPitch`, `dwOffset[3]`, `dwFrameBytes`), the
caller's frame pointers (CREATE), `dwShown`, the sequence numbers and the screen size
(`dwScreenWidth`, `dwScreenHeight`). `rcDst` may extend past the screen: the driver clips it and
crops the source to match.

Ownership: one video overlay and one UI plane exist at a time, each owned by the process that
created it (others get `ERROR_BUSY`; commands on someone else's plane fail with
`ERROR_ACCESS_DENIED`). While DirectDraw shows its overlay, the escape cannot create one, and the
other way round. A plane whose owner died stays on screen until the next CREATE replaces it, so
**destroy your planes on exit** (also on error paths).

Compatibility: requests from apps built against older headers (without `dwAlpha`, without
`dwColorKey`, or without the external-buffer fields) are still accepted
(`VC4OVL_REQUEST_V1_SIZE`, `VC4OVL_REQUEST_V2_SIZE`, `VC4OVL_REQUEST_V3_SIZE`).

### Video overlay

- Planar 4:2:0 only: YV12 (memory order Y, V, U) or I420 (Y, U, V); width and height even, up to
  2048x2048. Packed YUY2/UYVY planes were accepted by the firmware but never shown.
- Buffers are **uncached** in the caller: write them sequentially (e.g. `memcpy` whole rows), do
  not read them back. BT.601 limited range; buffers start black.
- Frame *i* plane *p* starts at `pFrame[i] + dwOffset[p]`; `dwPitch` = luma pitch (multiple of
  32), `dwChromaPitch` = pitch of both chroma planes.
- Scaling is free (smooth hardware filter); a 640x360 YV12 stream scaled to 1920x1080 at 30 fps
  measured 74-75% idle on a Pi 1.

### External buffers (frames the app owns)

For frames the driver did not allocate, typically a VideoCore hardware decoder's output buffers
from `vchiq.dll` (`VCQ1:` `IOCTL_VCHIQ_MEM_ALLOC`, see `src\sharedinc\vchiqapi.h`):

- `CREATE` with `VC4OVL_FLAG_EXTERNAL`: `dwFourCC` (YV12 or I420; only "planar 4:2:0" matters),
  `dwWidth`/`dwHeight` = the frame as laid out in memory (a 1080p decoder frame is 1920x1088),
  `dwPitch` = luma pitch (0 = width rounded up to 32). The chroma pitch is half of it. Nothing is
  allocated, `VC4OVL_INFO` reports `dwBuffers` 0 and no `pFrame`; the plane stays hidden until the
  first flip.
- `SHOW` as usual; crop with `rcSrc` (e.g. `0,0,1920,1080` of a 1920x1088 frame).
- `FLIP` with `VC4OVL_FLAG_EXTERNAL` and the VideoCore bus addresses of the frame's planes in
  `dwBusY`, `dwBusU`, `dwBusV` (16-byte aligned; for an I420 block at bus address `b`: `b`,
  `b + pitch*h`, `b + pitch*h + (pitch/2)*(h/2)`).
- The driver only reads the memory. Keep a frame alive until a later flip has been answered and
  a refresh has passed, and keep all of them until `DESTROY` has returned.
- These fields need the full current `VC4OVL_REQUEST` (`dwSize = sizeof(VC4OVL_REQUEST)`).

### UI plane (alpha OSD)

- 32-bit pixels `0xAARRGGBB` (bytes B, G, R, A), **premultiplied alpha**: the hardware shows
  `src + below * (1 - a/255)`. A pixel with alpha 0 must have colour 0 too, or it *adds* its
  colour. Convert straight-alpha sources first: `r' = r * a / 255` (same for g, b).
- `dwPitch` = row pitch in bytes (multiple of 32). Buffers start transparent (0).
- Buffers are **cached** in the caller (blending that reads the buffer back stays fast). The driver
  writes the data cache back before every SHOW and FLIP reaches the hardware, so finish writing a
  buffer before you flip to it.
- SHOW scales `rcSrc` to `rcDst` like the video overlay (a half-resolution UI scaled to the screen
  saves memory bandwidth; full resolution keeps text sharp).
- Plane alpha (`VC4OVL_FLAG_ALPHA` + `dwAlpha`) multiplies every pixel: fades cost one SHOW per
  step, no redrawing.
- Independent of the desktop depth (works on 16 and 32 bpp desktops) and of the video overlay
  (it also sits over DirectDraw video from another process).

Minimal OSD, double buffered:

```c
VC4OVL_REQUEST req;
VC4OVL_INFO info;
DWORD *px;
int x, y, cur = 0;

memset(&req, 0, sizeof(req));
req.dwFourCC = VC4OVL_FOURCC_ARGB;
req.dwWidth = 1280;
req.dwHeight = 160;
req.dwBuffers = 2;
if (!Ovl(hdc, VC4OVL_CMD_CREATE, &req, &info)) return;       // GetLastError()

// Draw buffer 0: black at 60% (alpha 153, premultiplied colour 0), a white bar
for (y = 0; y < (int)info.dwHeight; y++) {
    px = (DWORD*)(info.pFrame[0] + y * info.dwPitch);
    for (x = 0; x < (int)info.dwWidth; x++) {
        px[x] = (y > 60 && y < 100 && x > 40 && x < 640) ? 0xFFFFFFFF : 0x99000000;
    }
}

// Show it across the bottom of the screen
memset(&req, 0, sizeof(req));
req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_WAIT;
SetRect(&req.rcSrc, 0, 0, info.dwWidth, info.dwHeight);
SetRect(&req.rcDst, 0, info.dwScreenHeight - info.dwHeight, info.dwScreenWidth, info.dwScreenHeight);
req.fShow = TRUE;
Ovl(hdc, VC4OVL_CMD_SHOW, &req, &info);

// Each update: draw into the other buffer, then flip to it
cur ^= 1;
/* ... draw into info.pFrame[cur] ... */
memset(&req, 0, sizeof(req));
req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_WAIT;
req.dwBuffer = cur;
Ovl(hdc, VC4OVL_CMD_FLIP, &req, &info);

// Fade: plane alpha
memset(&req, 0, sizeof(req));
req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_ALPHA;
SetRect(&req.rcSrc, 0, 0, info.dwWidth, info.dwHeight);
SetRect(&req.rcDst, 0, info.dwScreenHeight - info.dwHeight, info.dwScreenWidth, info.dwScreenHeight);
req.fShow = TRUE;
req.dwAlpha = 128;
Ovl(hdc, VC4OVL_CMD_SHOW, &req, &info);

// On exit
memset(&req, 0, sizeof(req));
req.dwFlags = VC4OVL_FLAG_UI;
Ovl(hdc, VC4OVL_CMD_DESTROY, &req, &info);
```

`src/apps/osdtest/osdtest.cpp` is a complete example (gradient, progress bar, fades, partial
redraws of only the changing parts).

### Destination colour key (windows over the video)

SHOW of the video overlay with `VC4OVL_FLAG_KEYDEST` and `dwColorKey` makes the desktop show over
the video wherever its pixels are **not** the key, like DirectDraw's `DDOVER_KEYDEST`:

- Paint the key colour into the video's rectangle with GDI and draw anything over it as usual;
  windows of other programs, menus and dialogs over the video then show automatically.
- `dwColorKey` is in the **screen's pixel format**: an RGB565 value on the 16 bpp desktop
  (magenta `RGB(255,0,255)` = `0xF81F`, TCPMP's `RGB(32,0,32)` = `0x2004`), `0x00RRGGBB` on 32 bpp.
  Use a colour that is exact in 565 (components that are multiples of 8, green of 4) so the brush
  hits the key exactly.
- The driver keeps the cutout current after every GDI drawing operation: no polling, no extra
  calls. SHOW without the flag, or a hide, turns it off.
- Opaque only: a pixel is either the key (video) or desktop (covers the video). `AlphaBlend` over
  the key does not blend with the video.
- Fails with `ERROR_NOT_SUPPORTED` when `Cutout`=0 or the desktop is not 16/32 bpp.

Paint order matters, because the cutout follows each drawing operation at once:

- Paint each pixel once per update: filling an area black and then keying part of it shows black
  over the video for a moment; filling with the key before the video is there shows the key colour.
- When moving the video, paint the old area's background, move the plane (with
  `VC4OVL_FLAG_WAIT`), then key the new area. Some edge artefacts remain visible in ovltest phase 8
  (a box moving 7 px per frame over moving video); normal windowed playback (TCPMP) shows none.

### Buffers, flips and tearing

- Every SHOW and FLIP gets a sequence number (`dwSeqQueued`); `dwSeqDone` is the newest the
  firmware has answered. The answer does **not** mean the hardware has stopped reading the
  previous buffer: flipping far faster than the display refresh tears.
- Reuse a buffer only after a refresh has passed since it left the screen. At video rates
  (30 fps) 2 or 3 buffers show no tearing; with N buffers, draw into the one that left the screen
  N-1 flips ago (ovltest's pattern).
- A plane update costs about 1.6-2 ms of firmware time (asynchronous; the calling thread sleeps).
  Video, cutout and UI updates go out as separate mailbox messages (the firmware applies only one
  plane per message).

## DirectDraw

Through standard DirectDraw (CE 7 `ddraw.dll`) the driver offers:

- One YV12 overlay surface (`DDSCAPS_OVERLAY`, FourCC YV12, flip chains), `UpdateOverlay`,
  `SetOverlayPosition`, `Flip`, `GetFlipStatus`; stretch 0.25x-16x.
- Destination colour key: `DDOVERLAYCAPS_CKEYDEST`, `SetColorKey(DDCKEY_DESTOVERLAY)` on the
  primary, `DDOVER_KEYDEST` / `DDOVER_KEYDESTOVERRIDE` (same cutout as above).
- Overlay requests in any other format are refused (`DDERR_INVALIDPIXELFORMAT`), so players fall
  back to drawing RGB pictures themselves.
- No alpha overlay, no second visible overlay: the UI plane is escape-only.

## Limitations

- One video overlay and one UI plane at a time; planar 4:2:0 video only.
- Hardware decoding is in progress (`vchiq.dll`, `vdectest`); the overlay can show a decoder's
  frames through external buffers.
- Colour key is opaque only (no translucent GDI over video).
- A crashed owner's video overlay is destroyed (plane hidden) within about half a second. With
  external buffers `vchiq.dll` may free the frames slightly earlier, so the HVS can scan freed
  memory for that moment (a glimpse of garbage at worst; it only reads).
