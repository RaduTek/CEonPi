//
// osdtest.cpp - fake on-screen display on the UI plane (src\apps\osdtest)
//
// Shows a media-player style OSD bar across the bottom of the screen on
// vc4disp's UI plane (src\sharedinc\vc4ovl.h: CREATE with VC4OVL_FOURCC_ARGB),
// above the desktop and above any video overlay (TCPMP, ovltest), until its
// small control window is closed (or Esc is pressed in it). Start it, then
// start a video player, to see the OSD blended over the video by the HVS.
//
// The OSD (premultiplied ARGB, two buffers flipped at 30 fps):
//   - a black gradient, transparent at the top edge, 80% opaque at the bottom
//   - opaque white and grey blocks standing in for a title and a subtitle
//   - a progress bar: translucent white track, translucent blue fill that
//     runs from 0 to 100% every 10 s, an opaque white head
//   - a translucent white box at the right with a bright bar sweeping
//     through it
//   - every 8 s the whole OSD fades out and back in through the plane
//     alpha (SHOW with VC4OVL_FLAG_ALPHA)
// Static parts are drawn once into both buffers; each frame redraws only
// the progress bar and the box.
//
// The control window shows frames per second, the average flip wait and the
// idle percentage, once a second; the same goes to the debug output (lines
// starting with "osdtest:") every 10 s.
//
// Optional image component: set BSP_OSDTEST=1 (catalog item "OSD test
// (osdtest.exe)"). Needs vc4disp with Overlay=1.
//

#include <windows.h>
#include <vc4ovl.h>

#define OSDTEST_CLASS   TEXT("RaspiOsdTest")
#define OSDTEST_TITLE   TEXT("OSD Test")
#define WM_OSDSTATS     (WM_USER + 1)
#define WM_OSDFAILED    (WM_USER + 2)

#define FRAME_MS        33
#define PROGRESS_MS     10000
#define FADE_PERIOD_MS  8000
#define FADE_MS         1000
#define LOG_MS          10000
#define TEXT_LEN        160

static HWND   g_hwnd;
static HANDLE g_hThread;
static volatile BOOL g_fStop;
static TCHAR  g_szStatus[TEXT_LEN] = TEXT("Starting...");

// OSD geometry (OSD buffer coordinates)
static int g_w, g_h;
static int g_barX, g_barY, g_barW, g_barH;
static int g_boxX, g_boxY, g_boxW, g_boxH;

//------------------------------------------------------------------------------

static void Log(LPCTSTR pszFormat, ...)
{
    TCHAR sz[TEXT_LEN + 32];
    va_list args;

    va_start(args, pszFormat);
    wvsprintf(sz, pszFormat, args);
    va_end(args);
    OutputDebugString(sz);
    OutputDebugString(TEXT("\r\n"));
}

static BOOL Osd(HDC hdc, DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo)
{
    pReq->dwSize = sizeof(*pReq);
    pReq->dwCommand = dwCommand;
    pInfo->dwSize = sizeof(*pInfo);
    return ExtEscape(hdc, VC4OVL_ESCAPE, sizeof(*pReq), (LPCSTR)pReq,
        sizeof(*pInfo), (LPSTR)pInfo) > 0;
}

//------------------------------------------------------------------------------
// Premultiplied pixels

static DWORD Pm(DWORD r, DWORD g, DWORD b, DWORD a)
{
    return (a << 24) | (((r * a + 127) / 255) << 16) |
        (((g * a + 127) / 255) << 8) | ((b * a + 127) / 255);
}

// src over dst, both premultiplied
static DWORD Over(DWORD s, DWORD d)
{
    DWORD ia = 255 - (s >> 24), r = 0, i;

    for (i = 0; i < 32; i += 8) {
        DWORD c = ((s >> i) & 0xFF) + ((((d >> i) & 0xFF) * ia + 127) / 255);
        if (c > 255) c = 255;
        r |= c << i;
    }
    return r;
}

// The gradient behind everything: black, alpha 0 at the top row rising to
// about 80% at the bottom
static DWORD Background(int y)
{
    return Pm(0, 0, 0, (DWORD)(y * 205) / (DWORD)(g_h - 1));
}

static void FillRect32(BYTE *pFrame, DWORD pitch, int x0, int y0, int w, int h,
    DWORD px, BOOL fOverBackground)
{
    int x, y;

    for (y = y0; y < y0 + h; y++) {
        DWORD *p = (DWORD*)(pFrame + y * pitch) + x0;
        DWORD v = fOverBackground ? Over(px, Background(y)) : px;
        for (x = 0; x < w; x++) p[x] = v;
    }
}

//------------------------------------------------------------------------------
//
//  Function:  DrawStatic
//
//  Gradient, title and subtitle blocks.
//
static void DrawStatic(BYTE *pFrame, DWORD pitch)
{
    static const int s_title[] = { 9, 5, 12, 7, 4, 10 };     // "word" widths
    static const int s_sub[] = { 6, 8, 3, 9, 6 };
    int x, y, i, unit = g_w / 160, th, ty;

    if (unit < 2) unit = 2;
    for (y = 0; y < g_h; y++) {
        DWORD *p = (DWORD*)(pFrame + y * pitch);
        DWORD v = Background(y);
        for (x = 0; x < g_w; x++) p[x] = v;
    }

    // Title: opaque white words
    th = g_h / 9;
    ty = g_h / 4;
    x = g_w / 20;
    for (i = 0; i < (int)(sizeof(s_title) / sizeof(s_title[0])); i++) {
        FillRect32(pFrame, pitch, x, ty, s_title[i] * unit, th, 0xFFFFFFFF, FALSE);
        x += (s_title[i] + 2) * unit;
    }

    // Subtitle: opaque light grey words, smaller
    ty += th + th / 2;
    th = (th * 2) / 3;
    x = g_w / 20;
    for (i = 0; i < (int)(sizeof(s_sub) / sizeof(s_sub[0])); i++) {
        FillRect32(pFrame, pitch, x, ty, s_sub[i] * unit, th, 0xFFB0B0B0, FALSE);
        x += (s_sub[i] + 2) * unit;
    }
}

//------------------------------------------------------------------------------
//
//  Function:  DrawDynamic
//
//  Progress bar and sweeping box for time t (ms).
//
static void DrawDynamic(BYTE *pFrame, DWORD pitch, DWORD t)
{
    int fill = (int)(((t % PROGRESS_MS) * (DWORD)g_barW) / PROGRESS_MS);
    int sweep = (int)(((t % 2000) * (DWORD)(g_boxW - 8)) / 2000);
    int head = 4;

    // Clear the head's old position (it sticks out 2 rows above and below),
    // then track, fill and head
    FillRect32(pFrame, pitch, g_barX, g_barY - 2, g_barW, g_barH + 4, 0, TRUE);
    FillRect32(pFrame, pitch, g_barX, g_barY, g_barW, g_barH, Pm(255, 255, 255, 70), TRUE);
    if (fill > 0) {
        FillRect32(pFrame, pitch, g_barX, g_barY, fill, g_barH, Pm(51, 153, 255, 230), TRUE);
    }
    if (fill + head > g_barW) fill = g_barW - head;
    FillRect32(pFrame, pitch, g_barX + fill, g_barY - 2, head, g_barH + 4, 0xFFFFFFFF, FALSE);

    // Translucent box with a bright sweeping bar
    FillRect32(pFrame, pitch, g_boxX, g_boxY, g_boxW, g_boxH, Pm(255, 255, 255, 50), TRUE);
    FillRect32(pFrame, pitch, g_boxX + sweep, g_boxY, 8, g_boxH, Pm(255, 220, 120, 200), TRUE);
}

//------------------------------------------------------------------------------
//
//  Function:  FadeAlpha
//
//  Plane alpha at time t: 255, except a 1 s fade out to 0 and a 1 s fade
//  back in at the end of every FADE_PERIOD_MS.
//
static DWORD FadeAlpha(DWORD t)
{
    DWORD p = t % FADE_PERIOD_MS;
    DWORD start = FADE_PERIOD_MS - 2 * FADE_MS;

    if (p < start) return 255;
    p -= start;
    if (p < FADE_MS) return 255 - (p * 255) / FADE_MS;
    return ((p - FADE_MS) * 255) / FADE_MS;
}

//------------------------------------------------------------------------------
//
//  Function:  OsdThread
//
static DWORD WINAPI OsdThread(LPVOID pv)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    HDC hdc;
    BYTE *frames[2];
    DWORD dwEsc = VC4OVL_ESCAPE, dwStart, dwNow, t, frame = 0, shown = 0, next;
    DWORD dwAlpha = 255, dwNewAlpha, dwT, dwFlipMs = 0, nFlipFail = 0;
    DWORD dwStatFrames = 0, dwStatStart, dwStatIdle, dwLogStart, i;
    int scrW, scrH;

    hdc = GetDC(NULL);
    if (ExtEscape(hdc, QUERYESCSUPPORT, sizeof(dwEsc), (LPCSTR)&dwEsc, 0, NULL) <= 0) {
        lstrcpy(g_szStatus, TEXT("No UI plane: needs vc4disp with Overlay=1."));
        goto fail;
    }

    scrW = GetSystemMetrics(SM_CXSCREEN);
    scrH = GetSystemMetrics(SM_CYSCREEN);
    g_w = scrW;
    g_h = (scrH / 4) & ~1;
    g_barX = g_w / 20;
    g_barW = (g_w * 13) / 20;
    g_barH = g_h / 16;
    if (g_barH < 4) g_barH = 4;
    g_barY = (g_h * 3) / 4;
    g_boxW = g_w / 6;
    g_boxH = g_h / 2;
    g_boxX = g_w - g_boxW - g_w / 20;
    g_boxY = g_h / 4;

    memset(&req, 0, sizeof(req));
    req.dwFourCC = VC4OVL_FOURCC_ARGB;
    req.dwWidth = g_w;
    req.dwHeight = g_h;
    req.dwBuffers = 2;
    if (!Osd(hdc, VC4OVL_CMD_CREATE, &req, &info)) {
        wsprintf(g_szStatus, TEXT("UI plane CREATE failed (error %u)."), GetLastError());
        goto fail;
    }
    Log(TEXT("osdtest: UI plane %ux%u x%u, pitch %u, frame %u bytes, screen %ux%u"),
        info.dwWidth, info.dwHeight, info.dwBuffers, info.dwPitch,
        info.dwFrameBytes, scrW, scrH);
    frames[0] = info.pFrame[0];
    frames[1] = info.pFrame[1];

    dwStart = GetTickCount();
    for (i = 0; i < 2; i++) {
        DrawStatic(frames[i], info.dwPitch);
        DrawDynamic(frames[i], info.dwPitch, 0);
    }

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_WAIT | VC4OVL_FLAG_ALPHA;
    SetRect(&req.rcSrc, 0, 0, g_w, g_h);
    SetRect(&req.rcDst, 0, scrH - g_h, g_w, scrH);
    req.fShow = TRUE;
    req.dwAlpha = 255;
    if (!Osd(hdc, VC4OVL_CMD_SHOW, &req, &info)) {
        wsprintf(g_szStatus, TEXT("UI plane SHOW failed (error %u)."), GetLastError());
        Log(TEXT("osdtest: %s"), g_szStatus);
    }

    dwStatStart = dwLogStart = GetTickCount();
    dwStatIdle = GetIdleTime();
    while (!g_fStop) {
        dwNow = GetTickCount();
        t = dwNow - dwStart;

        // 30 fps pacing
        {
            DWORD due = ((frame + 1) * 1000) / 30;
            if (due > t) {
                Sleep(due - t);
                t = GetTickCount() - dwStart;
            }
        }
        frame++;

        // Redraw the moving parts in the buffer not on screen, flip to it
        next = shown ^ 1;
        DrawDynamic(frames[next], info.dwPitch, t);
        memset(&req, 0, sizeof(req));
        req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_WAIT;
        req.dwBuffer = next;
        dwT = GetTickCount();
        if (!Osd(hdc, VC4OVL_CMD_FLIP, &req, &info)) nFlipFail++;
        dwFlipMs += GetTickCount() - dwT;
        shown = next;
        dwStatFrames++;

        // Fades through the plane alpha
        dwNewAlpha = FadeAlpha(t);
        if (dwNewAlpha != dwAlpha) {
            memset(&req, 0, sizeof(req));
            req.dwFlags = VC4OVL_FLAG_UI | VC4OVL_FLAG_ALPHA;
            SetRect(&req.rcSrc, 0, 0, g_w, g_h);
            SetRect(&req.rcDst, 0, scrH - g_h, g_w, scrH);
            req.fShow = TRUE;
            req.dwAlpha = dwNewAlpha;
            Osd(hdc, VC4OVL_CMD_SHOW, &req, &info);
            dwAlpha = dwNewAlpha;
        }

        // Statistics once a second
        dwNow = GetTickCount();
        if (dwNow - dwStatStart >= 1000) {
            DWORD dwElapsed = dwNow - dwStatStart;
            DWORD dwIdle = GetIdleTime() - dwStatIdle;

            wsprintf(g_szStatus,
                TEXT("%u.%u fps, flip avg %u ms, %u failed, idle %u%%"),
                (dwStatFrames * 1000) / dwElapsed,
                ((dwStatFrames * 10000) / dwElapsed) % 10,
                dwFlipMs / (dwStatFrames ? dwStatFrames : 1), nFlipFail,
                (dwIdle * 100) / dwElapsed);
            PostMessage(g_hwnd, WM_OSDSTATS, 0, 0);
            if (dwNow - dwLogStart >= LOG_MS) {
                Log(TEXT("osdtest: %s"), g_szStatus);
                dwLogStart = dwNow;
            }
            dwStatFrames = 0;
            dwFlipMs = 0;
            dwStatStart = dwNow;
            dwStatIdle = GetIdleTime();
        }
    }

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_UI;
    Osd(hdc, VC4OVL_CMD_DESTROY, &req, &info);
    Log(TEXT("osdtest: stopped after %u frames"), frame);
    ReleaseDC(NULL, hdc);
    return 0;

fail:
    Log(TEXT("osdtest: %s"), g_szStatus);
    ReleaseDC(NULL, hdc);
    PostMessage(g_hwnd, WM_OSDFAILED, 0, 0);
    return 1;
}

//------------------------------------------------------------------------------

static void StopOsd()
{
    if (g_hThread != NULL) {
        g_fStop = TRUE;
        WaitForSingleObject(g_hThread, 5000);
        CloseHandle(g_hThread);
        g_hThread = NULL;
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_OSDSTATS:
    case WM_OSDFAILED:
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;

            GetClientRect(hwnd, &rc);
            DrawText(hdc, TEXT("OSD on the UI plane. Close or Esc to stop."), -1,
                &rc, DT_LEFT | DT_TOP | DT_SINGLELINE);
            rc.top += 20;
            DrawText(hdc, g_szStatus, -1, &rc, DT_LEFT | DT_TOP | DT_SINGLELINE);
            EndPaint(hwnd, &ps);
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        StopOsd();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR pszCmdLine, int nShow)
{
    WNDCLASS wc;
    MSG msg;

    // One instance: the UI plane has one owner
    g_hwnd = FindWindow(OSDTEST_CLASS, NULL);
    if (g_hwnd != NULL) {
        SetForegroundWindow(g_hwnd);
        return 0;
    }

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = OSDTEST_CLASS;
    if (!RegisterClass(&wc)) return 1;

    g_hwnd = CreateWindowEx(WS_EX_TOPMOST, OSDTEST_CLASS, OSDTEST_TITLE,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        8, 8, 380, 90, NULL, NULL, hInst, NULL);
    if (g_hwnd == NULL) return 1;
    UpdateWindow(g_hwnd);

    g_hThread = CreateThread(NULL, 0, OsdThread, NULL, 0, NULL);

    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    return 0;
}
