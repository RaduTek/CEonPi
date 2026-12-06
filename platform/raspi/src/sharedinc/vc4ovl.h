//
// vc4ovl.h - vc4disp video overlay escape interface (CEonPi)
//
// The display driver vc4disp can show one YUV image on a VideoCore HVS
// plane above the desktop, scaled and colour-converted by the hardware
// (firmware "Set plane" property tag). Until the DirectDraw overlay exists,
// applications reach it through ExtEscape(hdc, VC4OVL_ESCAPE, ...) with a
// VC4OVL_REQUEST in and a VC4OVL_INFO out. ExtEscape returns > 0 on success,
// < 0 on failure, 0 if the driver does not know the escape.
//
//   CREATE   dwFourCC (YV12 or I420), dwWidth, dwHeight (both even),
//            dwBuffers (1..VC4OVL_MAX_BUFFERS):
//            allocates the frame buffers (cleared to black) and maps them
//            into the calling process (uncached); hidden until SHOW.
//            One overlay at a time; fails with ERROR_BUSY while another live
//            process owns it.
//   DESTROY  hides the plane, unmaps and frees the buffers.
//   SHOW     rcSrc (pixels of the image), rcDst (screen pixels; clipped to
//            the screen by the driver), fShow. With VC4OVL_FLAG_KEYDEST the
//            video shows only where the desktop has the colour dwColorKey
//            (destination colour key, see below).
//   FLIP     dwBuffer: the buffer to display from now on. With
//            VC4OVL_FLAG_WAIT the call returns once the firmware has
//            answered the plane update (dwSeqDone >= the flip's sequence).
//   QUERY    only fills VC4OVL_INFO.
//
// Buffer layout (VC4OVL_INFO): frame i starts at pFrame[i]; plane p of a
// frame starts at dwOffset[p] in memory order (YV12: Y, V, U; I420: Y, U,
// V). dwPitch is the luma pitch, dwChromaPitch the pitch of the two 4:2:0
// chroma planes. Planar 4:2:0 only: packed YUY2/UYVY planes were accepted
// by the firmware but never shown (Pi 1 Model B, 2026-11-25).
//
// UI plane (2026-11-29): a second plane for an application's own user
// interface over the video, e.g. an OSD or a full-screen 10-foot UI. CREATE
// with dwFourCC VC4OVL_FOURCC_ARGB makes it (independent of the video
// overlay; both can exist at once, one UI plane at a time). The other
// commands address it when dwFlags has VC4OVL_FLAG_UI; without that flag
// they address the video overlay as before. Its stacking order: desktop,
// video overlay, (driver cutout plane), UI plane, hardware cursor.
//   Pixels are 32-bit 0xAARRGGBB (bytes B, G, R, A), PREMULTIPLIED alpha:
//   the hardware shows src + below * (1 - a / 255), so a pixel with alpha 0
//   must also have colour 0 to be fully transparent. Buffers start cleared
//   to 0 (transparent). dwPitch is the row pitch in bytes (multiple of 32).
//   The buffers are mapped CACHED (drawing that reads them back stays
//   fast); the driver cleans the data cache before every SHOW and FLIP of
//   the UI plane reaches the hardware, so write a buffer completely before
//   flipping to it. SHOW takes a plane alpha in dwAlpha (0..255) when
//   dwFlags has VC4OVL_FLAG_ALPHA (255 otherwise); it multiplies every
//   pixel. SHOW scales rcSrc to rcDst like the video overlay.
//
// Destination colour key (2026-11-29): SHOW of the video overlay with
// VC4OVL_FLAG_KEYDEST and dwColorKey (the key in the screen's pixel format:
// an RGB565 value on the 16 bpp desktop, 0x00RRGGBB on 32 bpp) makes the
// desktop show over the video wherever its pixels are not the key, like
// DirectDraw's DDOVER_KEYDEST: paint the key colour into the video's
// rectangle and draw windows, menus or text over it with GDI as usual. The
// driver keeps a copy of the desktop over the video on its own plane
// between the video and the UI plane (the "cutout"), updated after every
// GDI drawing operation, so no polling is needed. SHOW without the flag
// (or a hide) turns it off. Fails with ERROR_NOT_SUPPORTED when the driver
// has it switched off (registry Cutout=0) or the desktop is not 16/32 bpp.
//
// External buffers (2026-11-29): the video overlay can show memory the
// driver did not allocate, e.g. the frame buffers a hardware video decoder
// writes (vchiq.dll MEM_ALLOC, src\sharedinc\vchiqapi.h). CREATE with
// VC4OVL_FLAG_EXTERNAL allocates nothing: dwFourCC (YV12 or I420 only say
// planar 4:2:0 here), dwWidth/dwHeight = the image as laid out in memory
// (e.g. 1920x1088 for a 1080p decoder frame; crop with SHOW's rcSrc) and
// dwPitch = the luma pitch in bytes (0 = width rounded up to 32; the chroma
// pitch is half of it, as the HVS assumes). FLIP with VC4OVL_FLAG_EXTERNAL
// takes the VideoCore bus addresses of the Y, U and V planes (dwBusY/U/V,
// 16-byte aligned) of the frame to show; the plane stays hidden until the
// first such FLIP. The driver only reads this memory and never frees it:
// the caller must keep a frame alive until a later flip has been answered
// and a refresh has passed (as for the driver's own buffers), and until
// DESTROY has returned. VC4OVL_INFO reports dwBuffers 0 and no pFrame for
// an external overlay.
//
// If the process owning the video overlay exits without DESTROY, the driver
// notices within about half a second and destroys the overlay (the plane is
// hidden).
//
// Every SHOW and FLIP takes a sequence number (dwSeqQueued); dwSeqDone is
// the newest one the firmware has answered. The answer does not mean the
// HVS has stopped reading the previous buffer (flipping far faster than the
// display refresh tears); reuse a buffer only after a refresh has passed.
// At video rates (30 fps) 2 or 3 buffers showed no tearing.
//
#ifndef __VC4OVL_H
#define __VC4OVL_H

#define VC4OVL_ESCAPE               0x00086F00

#define VC4OVL_CMD_CREATE           1
#define VC4OVL_CMD_DESTROY          2
#define VC4OVL_CMD_SHOW             3
#define VC4OVL_CMD_FLIP             4
#define VC4OVL_CMD_QUERY            5

#define VC4OVL_FLAG_WAIT            0x00000001
#define VC4OVL_FLAG_UI              0x00000002  // command is for the UI plane
#define VC4OVL_FLAG_ALPHA           0x00000004  // SHOW: dwAlpha is valid
#define VC4OVL_FLAG_KEYDEST         0x00000008  // SHOW (video): dwColorKey is valid
#define VC4OVL_FLAG_EXTERNAL        0x00000010  // CREATE/FLIP (video): external buffers

#define VC4OVL_MAX_BUFFERS          3
#define VC4OVL_MAX_WIDTH            2048
#define VC4OVL_MAX_HEIGHT           2048

#define VC4OVL_FOURCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | \
     ((DWORD)(BYTE)(c) << 16) | ((DWORD)(BYTE)(d) << 24))

#define VC4OVL_FOURCC_YV12          VC4OVL_FOURCC('Y', 'V', '1', '2')
#define VC4OVL_FOURCC_I420          VC4OVL_FOURCC('I', '4', '2', '0')
#define VC4OVL_FOURCC_ARGB          VC4OVL_FOURCC('A', 'R', 'G', 'B')  // UI plane

typedef struct {
    DWORD dwSize;           // sizeof(VC4OVL_REQUEST)
    DWORD dwCommand;        // VC4OVL_CMD_xxx
    DWORD dwFlags;          // VC4OVL_FLAG_xxx
    DWORD dwFourCC;         // CREATE
    DWORD dwWidth;          // CREATE (even)
    DWORD dwHeight;         // CREATE (even for 4:2:0)
    DWORD dwBuffers;        // CREATE
    RECT  rcSrc;            // SHOW
    RECT  rcDst;            // SHOW
    DWORD fShow;            // SHOW
    DWORD dwBuffer;         // FLIP
    DWORD dwAlpha;          // SHOW with VC4OVL_FLAG_ALPHA: plane alpha 0..255
    DWORD dwColorKey;       // SHOW with VC4OVL_FLAG_KEYDEST: screen pixel value
    DWORD dwPitch;          // CREATE with VC4OVL_FLAG_EXTERNAL: luma pitch (0 = default)
    DWORD dwBusY;           // FLIP with VC4OVL_FLAG_EXTERNAL: plane bus addresses
    DWORD dwBusU;
    DWORD dwBusV;
} VC4OVL_REQUEST;

// Sizes of older requests, still accepted: V1 ends before dwAlpha, V2
// before dwColorKey, V3 before dwPitch
#define VC4OVL_REQUEST_V1_SIZE      ((DWORD)FIELD_OFFSET(VC4OVL_REQUEST, dwAlpha))
#define VC4OVL_REQUEST_V2_SIZE      ((DWORD)FIELD_OFFSET(VC4OVL_REQUEST, dwColorKey))
#define VC4OVL_REQUEST_V3_SIZE      ((DWORD)FIELD_OFFSET(VC4OVL_REQUEST, dwPitch))

typedef struct {
    DWORD dwSize;           // sizeof(VC4OVL_INFO)
    DWORD dwFourCC;
    DWORD dwWidth;
    DWORD dwHeight;
    DWORD dwBuffers;        // 0 = no overlay, or an external-buffer one
    DWORD dwPitch;
    DWORD dwChromaPitch;
    DWORD dwOffset[3];
    DWORD dwFrameBytes;
    BYTE *pFrame[VC4OVL_MAX_BUFFERS];   // CREATE only (caller's mapping)
    DWORD dwShown;          // buffer index on screen (last queued)
    DWORD dwSeqQueued;
    DWORD dwSeqDone;
    DWORD dwScreenWidth;
    DWORD dwScreenHeight;
} VC4OVL_INFO;

#endif
