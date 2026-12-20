//
// ovltest.cpp - video overlay test (src\apps\ovltest, ovltest.exe)
//
// Exercises vc4disp's hardware video overlay through its private escape
// (src\sharedinc\vc4ovl.h): a 640x360 YUV image on a VideoCore HVS plane, scaled
// and colour-converted by the hardware. It renders an animated pattern into
// the overlay buffers and flips them, in six phases of PHASE_MS each:
//
//   1  YV12, 3 buffers, as fast as possible, full screen
//   2  YV12, 3 buffers, 30 fps, full screen
//   3  YV12, 2 buffers, 30 fps, full screen (tearing check)
//   4  YV12, 3 buffers, 30 fps, 960x540 window moving around
//   5  YV12, 3 buffers, 30 fps, clipped (top-left, then bottom-right)
//   6  I420, 3 buffers, 30 fps, full screen
//   7  YV12, 3 buffers, 30 fps, full screen, plus the UI plane (ARGB,
//      2 buffers) across the bottom quarter: a translucent dark band, an
//      opaque white block and a translucent blue block moving along it,
//      the whole plane's alpha pulsing between 96 and 255
//   8  YV12, 3 buffers, 30 fps, 960x540 with the destination colour key
//      (VC4OVL_FLAG_KEYDEST): the test paints the key (magenta) into the
//      video's rectangle and moves a GDI box ("GDI over video", white with
//      a black frame) across the screen; the box must show over the video
//      and the video must show everywhere else in its rectangle. In the
//      second half the video also moves left and right. Paint order matters
//      (every pixel painted once per frame): the box's old place gets the
//      key inside the video and black outside; a move blacks the strip the
//      video leaves, moves the plane (waiting for the firmware), then keys
//      the strip it now covers. Painting the key ahead of the plane shows
//      magenta, and black inside the video shows black until it is keyed.
//
//   9  external buffers (needs vchiq.dll, skipped without VCQ1:): three
//      1920x1088 I420 frames from VCQ1: MEM_ALLOC, shown with
//      VC4OVL_FLAG_EXTERNAL by bus address, cropped to 1920x1080 and scaled
//      to the screen: first one flip per 500 ms (1, 2, 3 white squares top
//      left; white bar and coloured band in a different place each; along
//      every edge three white lines, 4 source pixels each with 4-pixel black
//      gaps, to count what the edges lose; no green may show at the bottom,
//      that is the 8 rows the crop hides), then 30 fps; 12 s in all.
//
// "ovltest -external" runs phase 9 only. "ovltest -external -nodestroy"
// exits 3 s into phase 9 without DESTROY or MEM_FREE: the plane must vanish
// within about half a second, and vchiq.dll must report the three frames
// released when the handle closes.
//
// (The overlay takes planar 4:2:0 only: packed YUY2/UYVY planes were
// accepted by the firmware but never shown.)
//
// The pattern: a grey ramp scrolling left, a white vertical bar moving
// right (tearing shows as a broken bar), a coloured horizontal band moving
// down whose colour changes every second (yellow, cyan, green, magenta,
// red, blue: wrong colours mean U and V are swapped), and in the top-left
// corner one white square per phase number, so what is on screen can be
// matched with the log.
//
// With N buffers the next frame is drawn into the buffer that left the
// screen N-1 flips ago. Each flip waits until the firmware has answered
// (VC4OVL_FLAG_WAIT).
//
// For each phase it reports frames per second, render time, flip wait and
// idle percentage (GetIdleTime) in the window and the debug output (lines
// starting with "ovltest:"). Esc aborts. Click or press a key to close the
// window when the results are shown.
//
// Optional image component: set BSP_OVLTEST=1 (catalog item "Video overlay
// test (ovltest.exe)").
//

#include <windows.h>
#include <vc4ovl.h>
#include <vchiqapi.h>

#define OVLTEST_CLASS   TEXT("RaspiOvlTest")
#define OVLTEST_TITLE   TEXT("Overlay Test")
#define WM_RUNTESTS     (WM_USER + 1)

#define PHASE_MS        6000
#define SRC_W           640
#define SRC_H           360
#define WIN_W           960
#define WIN_H           540
#define BAR_W           16
#define BAND_H          32
#define MARK_SIZE       16
#define NUM_PHASES      8
#define RESULT_LEN      160
#define UI_BLOCK_W      96
#define BOX_W           240
#define BOX_H           120
#define KEY_RGB         RGB(255, 0, 255)    // magenta: exact in RGB565 too
#define KEY_565         0xF81F
#define KEY_888         0x00FF00FF

// Phase 9: frames in the layout of a 1080p hardware decoder output buffer
#define EXT_BUFFERS     3
#define EXT_W           1920
#define EXT_H           1088
#define EXT_CROP_H      1080
#define EXT_Y_BYTES     (EXT_W * EXT_H)
#define EXT_C_BYTES     ((EXT_W / 2) * (EXT_H / 2))
#define EXT_FRAME_BYTES (EXT_Y_BYTES + 2 * EXT_C_BYTES)    // 3133440

enum { MODE_MAX, MODE_FULL, MODE_MOVE, MODE_CLIP, MODE_UI, MODE_KEY };

typedef struct {
    LPCTSTR pszName;
    DWORD   dwFourCC;
    DWORD   dwBuffers;
    int     mode;
} PHASE;

static const PHASE g_phases[NUM_PHASES] = {
    { TEXT("YV12 x3, max rate, full screen"),   VC4OVL_FOURCC_YV12, 3, MODE_MAX  },
    { TEXT("YV12 x3, 30 fps, full screen"),     VC4OVL_FOURCC_YV12, 3, MODE_FULL },
    { TEXT("YV12 x2, 30 fps, full screen"),     VC4OVL_FOURCC_YV12, 2, MODE_FULL },
    { TEXT("YV12 x3, 30 fps, moving window"),   VC4OVL_FOURCC_YV12, 3, MODE_MOVE },
    { TEXT("YV12 x3, 30 fps, clipped"),         VC4OVL_FOURCC_YV12, 3, MODE_CLIP },
    { TEXT("I420 x3, 30 fps, full screen"),     VC4OVL_FOURCC_I420, 3, MODE_FULL },
    { TEXT("YV12 x3 + UI plane, 30 fps"),       VC4OVL_FOURCC_YV12, 3, MODE_UI   },
    { TEXT("YV12 x3, 30 fps, colour key + GDI"), VC4OVL_FOURCC_YV12, 3, MODE_KEY  },
};

// Band colours (BT.601 limited range Y, U, V)
static const BYTE g_colours[6][3] = {
    { 210,  16, 146 },  // yellow
    { 170, 166,  16 },  // cyan
    { 145,  54,  34 },  // green
    { 106, 202, 222 },  // magenta
    {  81,  90, 240 },  // red
    {  41, 240, 110 },  // blue
};

static HWND  g_hwnd;
static HDC   g_hdc;
static TCHAR g_results[NUM_PHASES + 3][RESULT_LEN];
static BOOL  g_fExternalOnly;
static BOOL  g_fNoDestroy;
static DWORD g_dwKey;       // the key in the screen's pixel format
static int   g_nResults;
static BOOL  g_fDone;

// Row buffers (cached), copied into the uncached overlay rows
static BYTE  g_yRow[SRC_W], g_yBand[SRC_W];
static BYTE  g_uRow[SRC_W / 2], g_vRow[SRC_W / 2];
static BYTE  g_uBand[SRC_W / 2], g_vBand[SRC_W / 2];

//------------------------------------------------------------------------------

static void Log(LPCTSTR pszFormat, ...)
{
    TCHAR sz[RESULT_LEN + 32];
    va_list args;

    va_start(args, pszFormat);
    wvsprintf(sz, pszFormat, args);
    va_end(args);
    OutputDebugString(sz);
    OutputDebugString(TEXT("\r\n"));
}

static BOOL Ovl(DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo)
{
    pReq->dwSize = sizeof(*pReq);
    pReq->dwCommand = dwCommand;
    pInfo->dwSize = sizeof(*pInfo);
    return ExtEscape(g_hdc, VC4OVL_ESCAPE, sizeof(*pReq), (LPCSTR)pReq,
        sizeof(*pInfo), (LPSTR)pInfo) > 0;
}

//------------------------------------------------------------------------------
//
//  Function:  BuildRows
//
//  Builds this frame's rows: the normal row (ramp + bar, grey chroma), the
//  band row (band colour + bar).
//
static void BuildRows(DWORD frame)
{
    const BYTE *pc = g_colours[(frame / 30) % 6];
    DWORD x, barX = (frame * 8) % (SRC_W - BAR_W);

    for (x = 0; x < SRC_W; x++) {
        DWORD r = (x + frame * 4) % SRC_W;
        g_yRow[x] = (BYTE)(16 + (r * 219) / (SRC_W - 1));
        g_yBand[x] = pc[0];
        if (x >= barX && x < barX + BAR_W) {
            g_yRow[x] = 235;
            g_yBand[x] = 235;
        }
    }
    for (x = 0; x < SRC_W / 2; x++) {
        g_uRow[x] = 128;
        g_vRow[x] = 128;
        g_uBand[x] = pc[1];
        g_vBand[x] = pc[2];
    }
}

//------------------------------------------------------------------------------
//
//  Function:  RenderFrame
//
static void RenderFrame(const VC4OVL_INFO *pi, BYTE *pFrame, DWORD frame,
    DWORD phase)
{
    DWORD y, bandTop, m;

    BuildRows(frame);
    bandTop = ((frame * 2) % (SRC_H - BAND_H)) & ~1;

    {
        BYTE *pY = pFrame + pi->dwOffset[0];
        BYTE *pU, *pV;

        // Memory order: I420 Y U V, YV12 Y V U
        if (pi->dwFourCC == VC4OVL_FOURCC_I420) {
            pU = pFrame + pi->dwOffset[1];
            pV = pFrame + pi->dwOffset[2];
        } else {
            pV = pFrame + pi->dwOffset[1];
            pU = pFrame + pi->dwOffset[2];
        }

        for (y = 0; y < SRC_H; y++) {
            BOOL fBand = (y >= bandTop && y < bandTop + BAND_H);
            memcpy(pY + y * pi->dwPitch, fBand ? g_yBand : g_yRow, SRC_W);
        }
        for (y = 0; y < SRC_H / 2; y++) {
            BOOL fBand = (y * 2 >= bandTop && y * 2 < bandTop + BAND_H);
            memcpy(pU + y * pi->dwChromaPitch, fBand ? g_uBand : g_uRow, SRC_W / 2);
            memcpy(pV + y * pi->dwChromaPitch, fBand ? g_vBand : g_vRow, SRC_W / 2);
        }

        // Phase marks: white squares (luma only; chroma grey there unless
        // the band passes over them)
        for (m = 0; m <= phase; m++) {
            for (y = 8; y < 8 + MARK_SIZE; y++) {
                memset(pY + y * pi->dwPitch + 8 + m * (MARK_SIZE + 8), 235, MARK_SIZE);
            }
        }
    }
}

//------------------------------------------------------------------------------
//
//  Function:  RenderUi
//
//  UI plane frame (premultiplied ARGB): a dark band at 60% alpha, an opaque
//  white block and a 50% blue block (premultiplied) moving with the frame.
//
static void RenderUi(const VC4OVL_INFO *pi, BYTE *pFrame, DWORD frame)
{
    DWORD w = pi->dwWidth, h = pi->dwHeight, x, y;
    DWORD range = (w > 2 * UI_BLOCK_W) ? w - 2 * UI_BLOCK_W : 1;
    DWORD bx = (frame * 8) % range;

    for (y = 0; y < h; y++) {
        DWORD *p = (DWORD*)(pFrame + y * pi->dwPitch);
        BOOL fBlockRow = (y >= h / 4 && y < (h * 3) / 4);

        for (x = 0; x < w; x++) {
            DWORD px = 0x99000000;                          // black, alpha 153
            if (fBlockRow && x >= bx && x < bx + UI_BLOCK_W) {
                px = 0xFFFFFFFF;                            // opaque white
            } else if (fBlockRow && x >= bx + UI_BLOCK_W && x < bx + 2 * UI_BLOCK_W) {
                px = 0x80000080;                            // blue, alpha 128
            }
            p[x] = px;
        }
    }
}

//------------------------------------------------------------------------------
//
//  Function:  DestRect
//
//  Where the overlay goes in this phase at this time.
//
static void DestRect(int mode, DWORD frame, DWORD elapsed, LONG scrW, LONG scrH,
    RECT *prc)
{
    LONG x, y, rangeX, rangeY;

    switch (mode) {
    case MODE_MOVE:
        // Bounce around the screen, 6 px per frame
        rangeX = scrW - WIN_W;
        rangeY = scrH - WIN_H;
        if (rangeX < 1) rangeX = 1;
        if (rangeY < 1) rangeY = 1;
        x = (LONG)((frame * 6) % (2 * rangeX));
        y = (LONG)((frame * 4) % (2 * rangeY));
        if (x > rangeX) x = 2 * rangeX - x;
        if (y > rangeY) y = 2 * rangeY - y;
        SetRect(prc, x, y, x + WIN_W, y + WIN_H);
        break;

    case MODE_KEY:
        // Centred; in the second half moving left and right (+-160 px)
        x = (scrW - WIN_W) / 2;
        y = (scrH - WIN_H) / 2;
        if (elapsed >= PHASE_MS / 2) {
            LONG t = (LONG)((frame * 4) % 640);
            x += (t < 320) ? t - 160 : 480 - t;
        }
        SetRect(prc, x, y, x + WIN_W, y + WIN_H);
        break;

    case MODE_CLIP:
        // Screen-sized, a quarter off the top-left, then the bottom-right
        if (elapsed < PHASE_MS / 2) {
            SetRect(prc, -scrW / 4, -scrH / 4, scrW - scrW / 4, scrH - scrH / 4);
        } else {
            SetRect(prc, scrW / 4, scrH / 4, scrW + scrW / 4, scrH + scrH / 4);
        }
        break;

    default:
        SetRect(prc, 0, 0, scrW, scrH);
        break;
    }
}

//------------------------------------------------------------------------------
//
//  Function:  Minus
//
//  rcA minus rcB as up to four rectangles; returns how many.
//
static int Minus(const RECT *prcA, const RECT *prcB, RECT *prcOut)
{
    RECT i, r[4];
    int n = 0, k;

    if (!IntersectRect(&i, prcA, prcB)) {
        prcOut[0] = *prcA;
        return 1;
    }
    SetRect(&r[0], prcA->left, prcA->top, prcA->right, i.top);
    SetRect(&r[1], prcA->left, i.bottom, prcA->right, prcA->bottom);
    SetRect(&r[2], prcA->left, i.top, i.left, i.bottom);
    SetRect(&r[3], i.right, i.top, prcA->right, i.bottom);
    for (k = 0; k < 4; k++) {
        if (!IsRectEmpty(&r[k])) prcOut[n++] = r[k];
    }
    return n;
}

static void FillMinus(HDC hdc, const RECT *prcA, const RECT *prcB, HBRUSH hbr)
{
    RECT r[4];
    int n = Minus(prcA, prcB, r), k;

    for (k = 0; k < n; k++) FillRect(hdc, &r[k], hbr);
}

//------------------------------------------------------------------------------
//
//  Function:  FillSplit
//
//  Fills prc with the key where it lies inside the video, black elsewhere:
//  each pixel once, so the cutout never sees black over the video.
//
static void FillSplit(HDC hdc, const RECT *prc, const RECT *prcVideo, HBRUSH hbrKey)
{
    RECT i;

    if (IntersectRect(&i, prc, prcVideo)) FillRect(hdc, &i, hbrKey);
    FillMinus(hdc, prc, prcVideo, (HBRUSH)GetStockObject(BLACK_BRUSH));
}

//------------------------------------------------------------------------------
//
//  Function:  DrawBox
//
//  The GDI box: white, black frame, a label.
//
static void DrawBox(HDC hdc, const RECT *prcBox)
{
    SelectObject(hdc, GetStockObject(WHITE_BRUSH));
    SelectObject(hdc, GetStockObject(BLACK_PEN));
    Rectangle(hdc, prcBox->left, prcBox->top, prcBox->right, prcBox->bottom);
    SetTextColor(hdc, RGB(0, 0, 0));
    SetBkMode(hdc, TRANSPARENT);
    ExtTextOut(hdc, prcBox->left + 16, prcBox->top + BOX_H / 2 - 8, 0, NULL,
        TEXT("GDI over video"), 14, NULL);
}

//------------------------------------------------------------------------------
//
//  Function:  BoxRect
//
//  The GDI box, bouncing over the whole screen (7 and 5 px per frame).
//
static void BoxRect(DWORD frame, LONG scrW, LONG scrH, RECT *prc)
{
    LONG rangeX = scrW - BOX_W, rangeY = scrH - BOX_H, x, y;

    if (rangeX < 1) rangeX = 1;
    if (rangeY < 1) rangeY = 1;
    x = (LONG)((frame * 7) % (2 * rangeX));
    y = (LONG)((frame * 5) % (2 * rangeY));
    if (x > rangeX) x = 2 * rangeX - x;
    if (y > rangeY) y = 2 * rangeY - y;
    SetRect(prc, x, y, x + BOX_W, y + BOX_H);
}

//------------------------------------------------------------------------------
//
//  Function:  RunPhase
//
//  Returns FALSE when the overlay is missing or Esc was pressed.
//
static BOOL RunPhase(DWORD phase)
{
    const PHASE *pp = &g_phases[phase];
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    BYTE *frames[VC4OVL_MAX_BUFFERS];
    DWORD frame = 0, dwStart, dwNow, dwIdle0, dwElapsed, dwT;
    DWORD dwRenderMs = 0, dwFlipMs = 0, dwFlipMax = 0, nFlipFail = 0;
    DWORD shown, next, i, dwIdle;
    RECT rcDst, rcLast, rcUi;
    LONG scrW, scrH;
    BOOL fOk = TRUE;
    VC4OVL_INFO uiInfo;
    BYTE *uiFrames[2];
    BOOL fUi = FALSE;
    DWORD uiShown = 0, nUiFail = 0, dwAlpha;
    BOOL fKey = (pp->mode == MODE_KEY);
    HDC hdcWin = NULL;
    HBRUSH hbrKey = NULL;
    RECT rcBox = { 0, 0, 0, 0 }, rcLastBox = { 0, 0, 0, 0 };

    memset(&req, 0, sizeof(req));
    req.dwFourCC = pp->dwFourCC;
    req.dwWidth = SRC_W;
    req.dwHeight = SRC_H;
    req.dwBuffers = pp->dwBuffers;
    if (!Ovl(VC4OVL_CMD_CREATE, &req, &info)) {
        wsprintf(g_results[g_nResults], TEXT("%u %s: CREATE failed (error %u)"),
            phase + 1, pp->pszName, GetLastError());
        Log(TEXT("ovltest: %s"), g_results[g_nResults]);
        g_nResults++;
        return FALSE;
    }
    for (i = 0; i < info.dwBuffers; i++) frames[i] = info.pFrame[i];
    scrW = (LONG)info.dwScreenWidth;
    scrH = (LONG)info.dwScreenHeight;
    Log(TEXT("ovltest: phase %u/%u: %s (pitch %u/%u, frame %u bytes, screen %ux%u)"),
        phase + 1, NUM_PHASES, pp->pszName, info.dwPitch, info.dwChromaPitch,
        info.dwFrameBytes, scrW, scrH);

    // First frame into buffer 0, then show it
    RenderFrame(&info, frames[0], 0, phase);
    shown = 0;
    DestRect(pp->mode, 0, 0, scrW, scrH, &rcDst);

    // Colour key: paint the key and the box first (through the test
    // window's DC, so windows above it such as the taskbar stay intact;
    // the window is at 0,0, so client = screen coordinates)
    if (fKey) {
        hdcWin = GetDC(g_hwnd);
        hbrKey = CreateSolidBrush(KEY_RGB);
        BoxRect(0, scrW, scrH, &rcBox);
        FillRect(hdcWin, &rcDst, hbrKey);
        DrawBox(hdcWin, &rcBox);
        rcLastBox = rcBox;
    }

    memset(&req, 0, sizeof(req));
    SetRect(&req.rcSrc, 0, 0, SRC_W, SRC_H);
    req.rcDst = rcDst;
    req.fShow = TRUE;
    req.dwFlags = VC4OVL_FLAG_WAIT;
    if (fKey) {
        req.dwFlags |= VC4OVL_FLAG_KEYDEST;
        req.dwColorKey = g_dwKey;
    }
    if (!Ovl(VC4OVL_CMD_SHOW, &req, &info)) {
        Log(TEXT("ovltest: SHOW failed (error %u)"), GetLastError());
    } else if (fKey) {
        Log(TEXT("ovltest: colour key 0x%06x shown"), g_dwKey);
    }
    rcLast = rcDst;

    // UI plane across the bottom quarter, above the video
    if (pp->mode == MODE_UI) {
        memset(&req, 0, sizeof(req));
        req.dwFourCC = VC4OVL_FOURCC_ARGB;
        req.dwWidth = (DWORD)scrW;
        req.dwHeight = (DWORD)(scrH / 4);
        req.dwBuffers = 2;
        if (!Ovl(VC4OVL_CMD_CREATE, &req, &uiInfo)) {
            Log(TEXT("ovltest: UI plane CREATE failed (error %u)"), GetLastError());
        } else {
            fUi = TRUE;
            uiFrames[0] = uiInfo.pFrame[0];
            uiFrames[1] = uiInfo.pFrame[1];
            Log(TEXT("ovltest: UI plane %ux%u x%u, pitch %u"),
                uiInfo.dwWidth, uiInfo.dwHeight, uiInfo.dwBuffers, uiInfo.dwPitch);
            RenderUi(&uiInfo, uiFrames[0], 0);
            RenderUi(&uiInfo, uiFrames[1], 0);
            SetRect(&rcUi, 0, scrH - (LONG)uiInfo.dwHeight, scrW, scrH);
            memset(&req, 0, sizeof(req));
            SetRect(&req.rcSrc, 0, 0, (LONG)uiInfo.dwWidth, (LONG)uiInfo.dwHeight);
            req.rcDst = rcUi;
            req.fShow = TRUE;
            req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_WAIT;
            if (!Ovl(VC4OVL_CMD_SHOW, &req, &uiInfo)) {
                Log(TEXT("ovltest: UI plane SHOW failed (error %u)"), GetLastError());
            }
        }
    }

    dwStart = GetTickCount();
    dwIdle0 = GetIdleTime();
    for (;;) {
        dwNow = GetTickCount();
        dwElapsed = dwNow - dwStart;
        if (dwElapsed >= PHASE_MS) break;
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            fOk = FALSE;
            break;
        }

        // Paced phases: wait for this frame's slot (30 fps)
        if (pp->mode != MODE_MAX) {
            DWORD due = ((frame + 1) * 1000) / 30;
            if (due > dwElapsed) Sleep(due - dwElapsed);
        }
        frame++;

        // Draw into the buffer that left the screen longest ago
        next = (shown + 1) % info.dwBuffers;
        dwT = GetTickCount();
        RenderFrame(&info, frames[next], frame, phase);
        dwRenderMs += GetTickCount() - dwT;

        // Move the window if needed (no wait: the flip below waits); with
        // the colour key, repaint the key and the box first
        DestRect(pp->mode, frame, GetTickCount() - dwStart, scrW, scrH, &rcDst);
        if (fKey && !EqualRect(&rcDst, &rcLast)) {
            // The strip the video leaves: black before the plane moves
            FillMinus(hdcWin, &rcLast, &rcDst, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        if (!EqualRect(&rcDst, &rcLast)) {
            memset(&req, 0, sizeof(req));
            SetRect(&req.rcSrc, 0, 0, SRC_W, SRC_H);
            req.rcDst = rcDst;
            req.fShow = TRUE;
            if (fKey) {
                // Wait: the strip it now covers is keyed only once it is there
                req.dwFlags = VC4OVL_FLAG_KEYDEST | VC4OVL_FLAG_WAIT;
                req.dwColorKey = g_dwKey;
            }
            if (!Ovl(VC4OVL_CMD_SHOW, &req, &info)) nFlipFail++;
            if (fKey) FillMinus(hdcWin, &rcDst, &rcLast, hbrKey);
            rcLast = rcDst;
        }
        if (fKey) {
            // The box: its old place minus the new one back to key / black,
            // then the box (also over whatever the move painted)
            RECT r[4];
            int n, k;

            BoxRect(frame, scrW, scrH, &rcBox);
            n = Minus(&rcLastBox, &rcBox, r);
            for (k = 0; k < n; k++) FillSplit(hdcWin, &r[k], &rcDst, hbrKey);
            DrawBox(hdcWin, &rcBox);
            rcLastBox = rcBox;
        }

        memset(&req, 0, sizeof(req));
        req.dwBuffer = next;
        req.dwFlags = VC4OVL_FLAG_WAIT;
        dwT = GetTickCount();
        if (!Ovl(VC4OVL_CMD_FLIP, &req, &info)) nFlipFail++;
        dwT = GetTickCount() - dwT;
        dwFlipMs += dwT;
        if (dwT > dwFlipMax) dwFlipMax = dwT;
        shown = next;

        // UI plane: next frame and a pulsing plane alpha (96..255, 2 s);
        // no waits, the video flip above paces the loop
        if (fUi) {
            DWORD uiNext = uiShown ^ 1;

            RenderUi(&uiInfo, uiFrames[uiNext], frame);
            memset(&req, 0, sizeof(req));
            req.dwFlags = VC4OVL_FLAG_UI;
            req.dwBuffer = uiNext;
            if (!Ovl(VC4OVL_CMD_FLIP, &req, &uiInfo)) nUiFail++;
            uiShown = uiNext;

            dwAlpha = frame % 60;
            dwAlpha = (dwAlpha < 30) ? dwAlpha : 60 - dwAlpha;    // 0..30..0
            dwAlpha = 96 + (dwAlpha * 159) / 30;
            memset(&req, 0, sizeof(req));
            SetRect(&req.rcSrc, 0, 0, (LONG)uiInfo.dwWidth, (LONG)uiInfo.dwHeight);
            req.rcDst = rcUi;
            req.fShow = TRUE;
            req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_ALPHA;
            req.dwAlpha = dwAlpha;
            if (!Ovl(VC4OVL_CMD_SHOW, &req, &uiInfo)) nUiFail++;
        }
    }
    dwElapsed = GetTickCount() - dwStart;
    dwIdle = GetIdleTime() - dwIdle0;

    if (fUi) {
        memset(&req, 0, sizeof(req));
        req.dwFlags = VC4OVL_FLAG_UI;
        Ovl(VC4OVL_CMD_DESTROY, &req, &uiInfo);
    }
    memset(&req, 0, sizeof(req));
    Ovl(VC4OVL_CMD_DESTROY, &req, &info);

    if (fKey) {
        // Back to the window's black
        RECT rc;
        GetClientRect(g_hwnd, &rc);
        FillRect(hdcWin, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        ReleaseDC(g_hwnd, hdcWin);
        DeleteObject(hbrKey);
    }

    if (frame == 0) frame = 1;
    if (dwElapsed == 0) dwElapsed = 1;
    wsprintf(g_results[g_nResults],
        TEXT("%u %s: %u.%u fps, render %u ms, flip avg %u ms max %u ms, %u failed, idle %u%%"),
        phase + 1, pp->pszName,
        (frame * 1000) / dwElapsed, ((frame * 10000) / dwElapsed) % 10,
        dwRenderMs / frame, dwFlipMs / frame, dwFlipMax, nFlipFail + nUiFail,
        (dwIdle * 100) / dwElapsed);
    Log(TEXT("ovltest: %s"), g_results[g_nResults]);
    g_nResults++;
    return fOk;
}

//------------------------------------------------------------------------------
//
//  Function:  RenderExternal
//
//  Phase 9 frame b (0..EXT_BUFFERS-1) in the layout of a 1080p decoder
//  frame (I420, EXT_W x EXT_H, pitch EXT_W): a grey horizontal ramp, a
//  coloured band and a white bar at a different place per buffer, b + 1
//  white squares top left, an edge "ladder" round the visible
//  EXT_W x EXT_CROP_H picture, and bright green in the EXT_H - EXT_CROP_H
//  rows below it, which the crop must hide.
//
//  The ladder (EdgeLine): along every edge, three 4-pixel white lines with
//  4-pixel black gaps, i.e. source pixels 0-3, 8-11 and 16-19 from the edge
//  white, 4-7 and 12-15 black. Counting the white lines visible on each
//  side shows how many source pixels the scaler or the monitor loses there.
//
#define EDGE_LADDER     20

static BOOL EdgeLine(DWORD pos, DWORD size)
{
    DWORD d = (pos < size - 1 - pos) ? pos : size - 1 - pos;
    return d < EDGE_LADDER && ((d / 4) % 2) == 0;
}

static void RenderExternal(BYTE *pFrame, DWORD b)
{
    static BYTE yRamp[EXT_W], yGap[EXT_W], yWhite[EXT_W];
    BYTE *pY = pFrame, *pU = pFrame + EXT_Y_BYTES, *pV = pU + EXT_C_BYTES;
    const BYTE *pc = g_colours[(b * 2) % 6];
    DWORD x, y, barX = 200 + b * 600, bandTop = 300 + b * 200, m;

    // Row templates: picture rows, ladder gap rows (black), ladder line rows
    for (x = 0; x < EXT_W; x++) {
        BOOL fEdge = EdgeLine(x, EXT_W);
        BOOL fLadder = (x < EDGE_LADDER || x >= EXT_W - EDGE_LADDER);
        yRamp[x] = (BYTE)(16 + (x * 219) / (EXT_W - 1));
        if (fLadder) yRamp[x] = fEdge ? 235 : 16;
        if (x >= barX && x < barX + 64) yRamp[x] = 235;
        yGap[x] = fEdge ? 235 : 16;
        yWhite[x] = 235;
    }
    for (y = 0; y < EXT_H; y++) {
        BYTE *pRow = pY + y * EXT_W;
        if (y >= EXT_CROP_H) {
            memset(pRow, 145, EXT_W);                       // green (hidden)
        } else if (y < EDGE_LADDER || y >= EXT_CROP_H - EDGE_LADDER) {
            memcpy(pRow, EdgeLine(y, EXT_CROP_H) ? yWhite : yGap, EXT_W);
        } else {
            memcpy(pRow, yRamp, EXT_W);
        }
    }
    for (y = 0; y < EXT_H / 2; y++) {
        BOOL fGreen = (y * 2 >= EXT_CROP_H);
        BOOL fBand = (y * 2 >= bandTop && y * 2 < bandTop + 120);
        memset(pU + y * (EXT_W / 2), fGreen ? 54 : (fBand ? pc[1] : 128), EXT_W / 2);
        memset(pV + y * (EXT_W / 2), fGreen ? 34 : (fBand ? pc[2] : 128), EXT_W / 2);
    }
    for (m = 0; m <= b; m++) {
        for (y = 32; y < 32 + 64; y++) memset(pY + y * EXT_W + 32 + m * 96, 235, 64);
    }
}

//------------------------------------------------------------------------------
//
//  Function:  RunExternal
//
//  Phase 9: the overlay shows frames it did not allocate, as it will show a
//  hardware decoder's output (H4 of the hardware decode plan). The frames
//  come from vchiq.dll (VCQ1: MEM_ALLOC: contiguous, uncached, imported into
//  the VideoCore); the overlay is created with VC4OVL_FLAG_EXTERNAL and every
//  FLIP passes a frame's Y/U/V bus addresses. First half: one flip per
//  500 ms (each buffer can be checked: 1-3 squares, bar and band move);
//  second half: 30 fps. With fNoDestroy the process exits in the middle of
//  the phase without DESTROY or MEM_FREE: the display driver must hide the
//  plane by itself and vchiq.dll must release the frames.
//
static void RunExternal(BOOL fNoDestroy)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    VCHIQ_MEM_INFO mem[EXT_BUFFERS];
    HANDLE hVcq;
    DWORD nMem = 0, cb, i, frame = 0, dwStart, dwElapsed, dwIdle0, dwIdle, dwT;
    DWORD dwFlipMs = 0, dwFlipMax = 0, nFlipFail = 0, dwRenderMs, shown = 0;
    TCHAR *pszResult = g_results[g_nResults];

    hVcq = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
        OPEN_EXISTING, 0, NULL);
    if (hVcq == INVALID_HANDLE_VALUE) {
        wsprintf(pszResult, TEXT("9 external buffers: no VCQ1: (error %u), skipped"),
            GetLastError());
        Log(TEXT("ovltest: %s"), pszResult);
        g_nResults++;
        return;
    }

    dwT = GetTickCount();
    for (i = 0; i < EXT_BUFFERS; i++) {
        cb = EXT_FRAME_BYTES;
        if (!DeviceIoControl(hVcq, IOCTL_VCHIQ_MEM_ALLOC, &cb, sizeof(cb), &mem[i],
            sizeof(mem[i]), NULL, NULL)) {
            Log(TEXT("ovltest: MEM_ALLOC %u failed (error %u)"), i, GetLastError());
            break;
        }
        nMem++;
        RenderExternal((BYTE*)mem[i].pvUser, i);
        Log(TEXT("ovltest: frame %u: %u bytes at 0x%08x, bus 0x%08x"), i,
            mem[i].cbSize, (DWORD)mem[i].pvUser, mem[i].dwBusAddr);
    }
    dwRenderMs = (GetTickCount() - dwT) / EXT_BUFFERS;
    if (nMem < EXT_BUFFERS) {
        wsprintf(pszResult, TEXT("9 external buffers: MEM_ALLOC failed"));
        goto cleanUp;
    }

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_EXTERNAL;
    req.dwFourCC = VC4OVL_FOURCC_I420;
    req.dwWidth = EXT_W;
    req.dwHeight = EXT_H;
    req.dwPitch = EXT_W;
    if (!Ovl(VC4OVL_CMD_CREATE, &req, &info)) {
        wsprintf(pszResult, TEXT("9 external buffers: CREATE failed (error %u)"),
            GetLastError());
        goto cleanUp;
    }
    Log(TEXT("ovltest: phase 9: external I420 %ux%u, pitch %u/%u, buffers %u, screen %ux%u"),
        info.dwWidth, info.dwHeight, info.dwPitch, info.dwChromaPitch, info.dwBuffers,
        info.dwScreenWidth, info.dwScreenHeight);

    // Plane state first, then the first frame makes it visible
    memset(&req, 0, sizeof(req));
    SetRect(&req.rcSrc, 0, 0, EXT_W, EXT_CROP_H);
    SetRect(&req.rcDst, 0, 0, (LONG)info.dwScreenWidth, (LONG)info.dwScreenHeight);
    req.fShow = TRUE;
    if (!Ovl(VC4OVL_CMD_SHOW, &req, &info)) {
        Log(TEXT("ovltest: SHOW failed (error %u)"), GetLastError());
    }

    dwStart = GetTickCount();
    dwIdle0 = GetIdleTime();
    for (;;) {
        dwElapsed = GetTickCount() - dwStart;
        if (dwElapsed >= 2 * PHASE_MS) break;
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) break;
        if (fNoDestroy && dwElapsed >= PHASE_MS / 2) {
            Log(TEXT("ovltest: -nodestroy: exiting now without DESTROY or MEM_FREE"));
            ExitProcess(2);
        }

        memset(&req, 0, sizeof(req));
        req.dwFlags = VC4OVL_FLAG_EXTERNAL | VC4OVL_FLAG_WAIT;
        req.dwBusY = mem[shown].dwBusAddr;
        req.dwBusU = req.dwBusY + EXT_Y_BYTES;
        req.dwBusV = req.dwBusU + EXT_C_BYTES;
        dwT = GetTickCount();
        if (!Ovl(VC4OVL_CMD_FLIP, &req, &info)) {
            if (nFlipFail == 0) Log(TEXT("ovltest: FLIP failed (error %u)"), GetLastError());
            nFlipFail++;
        }
        dwT = GetTickCount() - dwT;
        dwFlipMs += dwT;
        if (dwT > dwFlipMax) dwFlipMax = dwT;
        frame++;
        shown = (shown + 1) % EXT_BUFFERS;

        // Slow first (check each buffer), then 30 fps
        if (dwElapsed < PHASE_MS) {
            Sleep(500);
        } else {
            DWORD due = ((frame + 1) * 1000) / 30;
            DWORD now = GetTickCount() - dwStart - PHASE_MS;
            if (due > now && due - now < 1000) Sleep(due - now);
        }
    }
    dwElapsed = GetTickCount() - dwStart;
    dwIdle = GetIdleTime() - dwIdle0;

    memset(&req, 0, sizeof(req));
    if (!Ovl(VC4OVL_CMD_DESTROY, &req, &info)) {
        Log(TEXT("ovltest: DESTROY failed (error %u)"), GetLastError());
    }
    if (frame == 0) frame = 1;
    if (dwElapsed == 0) dwElapsed = 1;
    wsprintf(pszResult,
        TEXT("9 external buffers (1080p I420 from VCQ1:): %u flips, render %u ms/frame, ")
        TEXT("flip avg %u ms max %u ms, %u failed, idle %u%%"),
        frame, dwRenderMs, dwFlipMs / frame, dwFlipMax, nFlipFail,
        (dwIdle * 100) / dwElapsed);

cleanUp:
    // Only after DESTROY returned: the HVS no longer reads the frames
    for (i = 0; i < nMem; i++) {
        if (!DeviceIoControl(hVcq, IOCTL_VCHIQ_MEM_FREE, &mem[i].dwId,
            sizeof(mem[i].dwId), NULL, 0, NULL, NULL)) {
            Log(TEXT("ovltest: MEM_FREE %u failed (error %u)"), i, GetLastError());
        }
    }
    CloseHandle(hVcq);
    Log(TEXT("ovltest: %s"), pszResult);
    g_nResults++;
}

//------------------------------------------------------------------------------

static void RunTests()
{
    DWORD phase, dwEsc = VC4OVL_ESCAPE;

    g_hdc = GetDC(NULL);
    g_dwKey = (GetDeviceCaps(g_hdc, BITSPIXEL) == 16) ? KEY_565 : KEY_888;
    if (ExtEscape(g_hdc, QUERYESCSUPPORT, sizeof(dwEsc), (LPCSTR)&dwEsc, 0, NULL) <= 0) {
        lstrcpy(g_results[g_nResults++],
            TEXT("The display driver has no video overlay (vc4disp with Overlay=1 needed)."));
        Log(TEXT("ovltest: %s"), g_results[0]);
    } else if (g_fExternalOnly) {
        RunExternal(g_fNoDestroy);
    } else {
        for (phase = 0; phase < NUM_PHASES; phase++) {
            if (!RunPhase(phase)) break;
        }
        if (phase == NUM_PHASES) RunExternal(FALSE);
    }
    ReleaseDC(NULL, g_hdc);
    g_hdc = NULL;

    lstrcpy(g_results[g_nResults++], TEXT("Click or press a key to close."));
    g_fDone = TRUE;
}

//------------------------------------------------------------------------------

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_RUNTESTS:
        RunTests();
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            int i, lineH = 20;

            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
            SetTextColor(hdc, RGB(255, 255, 255));
            SetBkMode(hdc, TRANSPARENT);
            if (g_nResults == 0) {
                ExtTextOut(hdc, 16, 16, 0, NULL, TEXT("Overlay test running..."), 23, NULL);
            }
            for (i = 0; i < g_nResults; i++) {
                ExtTextOut(hdc, 16, 16 + i * lineH, 0, NULL,
                    g_results[i], lstrlen(g_results[i]), NULL);
            }
            EndPaint(hwnd, &ps);
        }
        return 0;

    case WM_LBUTTONUP:
    case WM_KEYUP:
        if (g_fDone) DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR pszCmdLine, int nShow)
{
    WNDCLASS wc;
    MSG msg;

    // "-external": phase 9 only; "-external -nodestroy": exit in the middle
    // of it without DESTROY / MEM_FREE (cleanup test)
    if (pszCmdLine != NULL && wcsstr(pszCmdLine, L"-external") != NULL) {
        g_fExternalOnly = TRUE;
        g_fNoDestroy = (wcsstr(pszCmdLine, L"-nodestroy") != NULL);
    }

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = OVLTEST_CLASS;
    if (!RegisterClass(&wc)) return 1;

    g_hwnd = CreateWindowEx(0, OVLTEST_CLASS, OVLTEST_TITLE, WS_POPUP | WS_VISIBLE,
        0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
        NULL, NULL, hInst, NULL);
    if (g_hwnd == NULL) return 1;
    UpdateWindow(g_hwnd);
    PostMessage(g_hwnd, WM_RUNTESTS, 0, 0);

    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    return 0;
}
