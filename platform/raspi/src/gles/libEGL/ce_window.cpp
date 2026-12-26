//
// ce_window.cpp - window surfaces of the OpenGL ES client, CEonPi
//
// The firmware draws a window surface into its own buffers and shows them
// through a "dispmanx element": a display plane with a position, a size and a
// layer, made through the firmware's DISP service (protocol from upstream's
// vmcs_host\vc_vchi_dispmanx.c). Each window with a surface has one element,
// laid over its client area.
//
// The element follows the window: at every eglSwapBuffers, and every
// TRACK_MS by a thread for programs that are not drawing. It is cut at the
// screen and at the parents of a child window. The plane is above the desktop,
// so it covers menus, dialogs and windows that are in front of a part of its
// window; when other windows hide all of the window (Covered), the thread
// hides the element.
//
// EglSetWindowOptions (eglwindow.h) gives a window a surface of a fixed size,
// scaled by the display, and per-pixel alpha.
//
// If the process ends, vchiq.dll closes the service and the firmware removes
// the elements.
//
#include "interface/khronos/common/khrn_client_platform.h"
#include "interface/khronos/common/khrn_client.h"
#include "interface/peer/vc_vchi_dispmanx_common.h"
#include <vchiqapi.h>
#include <eglwindow.h>
#include "ce_egl.h"

#define DISP_VERSION            1
#define DISP_NO_REPLY           0x80000000

#define DISP_ID_MAIN            0
#define DISP_ALPHA_FIXED        1       // the plane's opacity, not the pixels'
#define DISP_ALPHA_PIXELS       0x10000 // the pixels', premultiplied; opacity is ignored

// Element attributes to change
#define CHANGE_LAYER            0x01
#define CHANGE_OPACITY          0x02
#define CHANGE_DEST_RECT        0x04
#define CHANGE_SRC_RECT         0x08

// vc4disp: desktop -127, video -126, cutout -125, UI plane -124
#define GL_LAYER                (-123)
// Below the opaque desktop: hides an element with DISP_ALPHA_PIXELS
#define HIDDEN_LAYER            (-128)

#define MAX_WINDOWS             16
#define MAX_SIZE                2048    // EGL_CONFIG_MAX_WIDTH/HEIGHT
#define TRACK_MS                50

// Shortest time between two swaps of a window, about 250 a second. At 1700 a
// second (a small window with eglSwapInterval 0 on a Pi 3) the firmware now
// and then lost an update of vc4disp's video plane, which then stayed on the
// screen after the player had ended; at 400 it did not.
#define SWAP_MIN_MS             4

typedef struct {
    HWND  hWnd;                         // NULL = free entry
    DWORD hElement;
    int   cx, cy;                       // surface: last client size that was not empty,
    BOOL  fFixed;                       // or a fixed size
    DWORD dwAlpha;                      // DISP_ALPHA_
    RECT  rcSrc, rcDst;                 // what the firmware was told; rcSrc in 1/65536
    LONGLONG llSwap;                    // time of the last swap
    BOOL  fShown;
    BOOL  fCovered;                     // behind other windows; set by the thread
} GLWINDOW;

// From EglSetWindowOptions, for the next surface of the window
typedef struct {
    HWND  hWnd;                         // NULL = free entry
    int   cx, cy;
    DWORD dwFlags;
} GLOPTIONS;

static CRITICAL_SECTION g_cs;           // everything below and the service
static GLWINDOW g_win[MAX_WINDOWS];
static GLOPTIONS g_opt[MAX_WINDOWS];
static int g_nWindows;
static DWORD g_hDisp, g_hDisplay;
static HANDLE g_hTrackEvent;            // set while there are windows

BOOL CeWindowInit(void)
{
    InitializeCriticalSection(&g_cs);
    return TRUE;
}

//------------------------------------------------------------------------------
// DISP service (g_cs held)
//

// dw[0] is the command
static BOOL Send(DWORD *dw, DWORD n)
{
    dw[0] |= DISP_NO_REPLY;
    return CeRpcMessage(g_hDisp, dw, n * sizeof(DWORD), NULL, 0);
}

// Commands that answer with a handle; 0 = failed
static DWORD GetHandle(const DWORD *dw, DWORD n)
{
    DWORD h = 0;

    return CeRpcMessage(g_hDisp, dw, n * sizeof(DWORD), &h, sizeof(h)) ? h : 0;
}

static DWORD UpdateStart(void)
{
    DWORD dw[2] = { EDispmanUpdateStart, 0 };

    return GetHandle(dw, 2);
}

// Does not wait for the display's next picture
static BOOL UpdateSubmit(DWORD hUpdate)
{
    DWORD dw[3] = { EDispmanUpdateSubmit, hUpdate, 0 };

    return Send(dw, 3);
}

static void PutRect(DWORD *dw, const RECT *prc)
{
    dw[0] = prc->left;
    dw[1] = prc->top;
    dw[2] = prc->right - prc->left;
    dw[3] = prc->bottom - prc->top;
}

static DWORD WINAPI TrackThread(LPVOID);

static BOOL OpenDisplay(void)
{
    DWORD dw[2] = { EDispmanDisplayOpen, DISP_ID_MAIN };
    HANDLE hThread;

    if (g_hDisplay != 0) return TRUE;
    if (g_hDisp == 0) g_hDisp = CeRpcOpenService(VCHIQ_FOURCC('D', 'I', 'S', 'P'), DISP_VERSION);
    if (g_hDisp == 0) {
        KhrnCeLog("opening the firmware's display service failed (error %u)\r\n",
            GetLastError());
        return FALSE;
    }
    if (g_hTrackEvent == NULL) {
        g_hTrackEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (g_hTrackEvent == NULL) return FALSE;
        hThread = CreateThread(NULL, 0, TrackThread, NULL, 0, NULL);
        if (hThread != NULL) CloseHandle(hThread);
    }
    g_hDisplay = GetHandle(dw, 2);
    if (g_hDisplay == 0) KhrnCeLog("opening the display failed\r\n");
    return g_hDisplay != 0;
}

//------------------------------------------------------------------------------
// Windows (g_cs held)
//

static GLWINDOW *Find(HWND hWnd)
{
    int i;

    for (i = 0; i < MAX_WINDOWS; i++) if (g_win[i].hWnd == hWnd) return &g_win[i];
    return NULL;
}

// Where the client area is (rcDst) and which part of the surface can be seen
static BOOL Geometry(GLWINDOW *p, RECT *prcSrc, RECT *prcDst)
{
    RECT rc, rcClip, rcParent;
    HWND h;
    int cx, cy;

    if (!IsWindow(p->hWnd) || !GetClientRect(p->hWnd, &rc)) return FALSE;
    cx = rc.right;
    cy = rc.bottom;
    if (cx <= 0 || cy <= 0) return FALSE;
    if (!p->fFixed) {
        p->cx = cx = min(cx, MAX_SIZE);
        p->cy = cy = min(cy, MAX_SIZE);
    }
    if (p->fCovered || !IsWindowVisible(p->hWnd)) return FALSE;

    SetRect(&rc, 0, 0, cx, cy);
    MapWindowPoints(p->hWnd, NULL, (POINT *)&rc, 2);
    SetRect(&rcClip, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
    for (h = p->hWnd; GetWindowLong(h, GWL_STYLE) & WS_CHILD; ) {
        h = GetParent(h);
        if (h == NULL || !GetClientRect(h, &rcParent)) break;
        MapWindowPoints(h, NULL, (POINT *)&rcParent, 2);
        if (!IntersectRect(&rcClip, &rcClip, &rcParent)) return FALSE;
    }
    if (!IntersectRect(prcDst, &rc, &rcClip)) return FALSE;
    prcSrc->left = MulDiv(prcDst->left - rc.left, p->cx << 16, cx);
    prcSrc->right = MulDiv(prcDst->right - rc.left, p->cx << 16, cx);
    prcSrc->top = MulDiv(prcDst->top - rc.top, p->cy << 16, cy);
    prcSrc->bottom = MulDiv(prcDst->bottom - rc.top, p->cy << 16, cy);
    return TRUE;
}

static BOOL IsRelated(HWND hWnd, HWND hOther)
{
    return hOther == hWnd || IsChild(hWnd, hOther) || IsChild(hOther, hWnd);
}

// Looks at the middle and near the corners of the part on the screen
static BOOL Covered(const GLWINDOW *p)
{
    RECT rcSrc, rc;
    GLWINDOW w = *p;
    POINT pt;
    HWND h;
    int i, dx, dy;

    w.fCovered = FALSE;
    if (!Geometry(&w, &rcSrc, &rc)) return FALSE;
    // WindowFromPoint skips disabled windows, such as the owner of a dialog
    for (h = p->hWnd; h != NULL; h = (GetWindowLong(h, GWL_STYLE) & WS_CHILD) ? GetParent(h) : NULL)
        if (!IsWindowEnabled(h)) return FALSE;
    dx = (rc.right - rc.left) / 8;
    dy = (rc.bottom - rc.top) / 8;
    for (i = 0; i < 5; i++) {
        pt.x = (i == 4) ? (rc.left + rc.right) / 2 : (i & 1) ? rc.right - 1 - dx : rc.left + dx;
        pt.y = (i == 4) ? (rc.top + rc.bottom) / 2 : (i & 2) ? rc.bottom - 1 - dy : rc.top + dy;
        h = WindowFromPoint(pt);
        if (h == NULL || IsRelated(p->hWnd, h)) return FALSE;
    }
    return TRUE;
}

static DWORD Layer(const GLWINDOW *p, BOOL fShow)
{
    return (DWORD)((fShow || p->dwAlpha == DISP_ALPHA_FIXED) ? GL_LAYER : HIDDEN_LAYER);
}

static void Follow(GLWINDOW *p)
{
    DWORD dw[16], hUpdate;
    RECT rcSrc, rcDst;
    BOOL fShow = Geometry(p, &rcSrc, &rcDst);

    if (!fShow) {
        if (!p->fShown) return;
        rcSrc = p->rcSrc;
        rcDst = p->rcDst;
    } else if (p->fShown && EqualRect(&rcSrc, &p->rcSrc) && EqualRect(&rcDst, &p->rcDst)) {
        return;
    }

    hUpdate = UpdateStart();
    if (hUpdate == 0) return;
    memset(dw, 0, sizeof(dw));
    dw[0] = EDispmanElementChangeAttributes;
    dw[1] = hUpdate;
    dw[2] = p->hElement;
    dw[3] = CHANGE_LAYER | CHANGE_OPACITY | CHANGE_DEST_RECT | CHANGE_SRC_RECT;
    dw[4] = Layer(p, fShow);
    dw[5] = fShow ? 255 : 0;
    PutRect(&dw[8], &rcDst);
    PutRect(&dw[12], &rcSrc);
    Send(dw, 16);
    if (!UpdateSubmit(hUpdate)) return;
    p->rcSrc = rcSrc;
    p->rcDst = rcDst;
    p->fShown = fShow;
}

static GLOPTIONS *FindOptions(HWND hWnd)
{
    int i;

    for (i = 0; i < MAX_WINDOWS; i++) if (g_opt[i].hWnd == hWnd) return &g_opt[i];
    return NULL;
}

static void TakeOptions(GLWINDOW *p)
{
    GLOPTIONS *po = FindOptions(p->hWnd);

    p->dwAlpha = DISP_ALPHA_FIXED;
    if (po == NULL) return;
    if (po->cx != 0) {
        p->cx = po->cx;
        p->cy = po->cy;
        p->fFixed = TRUE;
    }
    if (po->dwFlags & EGLWINDOW_ALPHA) p->dwAlpha = DISP_ALPHA_PIXELS;
    po->hWnd = NULL;
}

static BOOL AddElement(GLWINDOW *p)
{
    DWORD dw[27], hUpdate;

    if (!OpenDisplay()) return FALSE;
    p->fShown = Geometry(p, &p->rcSrc, &p->rcDst);
    if (p->cx == 0) return FALSE;
    if (!p->fShown) {
        SetRect(&p->rcSrc, 0, 0, p->cx << 16, p->cy << 16);
        SetRect(&p->rcDst, 0, 0, p->cx, p->cy);
    }
    hUpdate = UpdateStart();
    if (hUpdate == 0) return FALSE;
    // No protection, mask, clamp or transform; no source: the buffers come
    // with eglSwapBuffers
    memset(dw, 0, sizeof(dw));
    dw[0] = EDispmanElementAdd;
    dw[1] = hUpdate;
    dw[2] = g_hDisplay;
    dw[3] = Layer(p, p->fShown);
    PutRect(&dw[4], &p->rcDst);
    PutRect(&dw[9], &p->rcSrc);
    dw[14] = p->dwAlpha;
    dw[15] = p->fShown ? 255 : 0;
    p->hElement = GetHandle(dw, 27);
    UpdateSubmit(hUpdate);
    if (p->hElement == 0) KhrnCeLog("adding a display element failed\r\n");
    return p->hElement != 0;
}

static DWORD WINAPI TrackThread(LPVOID)
{
    int i;

    for (;;) {
        WaitForSingleObject(g_hTrackEvent, INFINITE);
        Sleep(TRACK_MS);
        EnterCriticalSection(&g_cs);
        for (i = 0; i < MAX_WINDOWS; i++) {
            if (g_win[i].hWnd == NULL) continue;
            g_win[i].fCovered = Covered(&g_win[i]);
            Follow(&g_win[i]);
        }
        LeaveCriticalSection(&g_cs);
    }
}

//------------------------------------------------------------------------------
// Interface to programs (eglwindow.h)
//

extern "C" BOOL WINAPI EglSetWindowOptions(HWND hWnd, int cx, int cy, DWORD dwFlags)
{
    DWORD dwError = ERROR_SUCCESS;
    GLOPTIONS *po;
    int i;

    if (hWnd == NULL || !IsWindow(hWnd) || cx < 0 || cy < 0 || cx > MAX_SIZE || cy > MAX_SIZE ||
        (cx == 0) != (cy == 0)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    EnterCriticalSection(&g_cs);
    for (i = 0; i < MAX_WINDOWS; i++)
        if (g_opt[i].hWnd != NULL && !IsWindow(g_opt[i].hWnd)) g_opt[i].hWnd = NULL;
    if (Find(hWnd) != NULL) {
        dwError = ERROR_BUSY;
    } else if ((po = FindOptions(hWnd)) != NULL || (po = FindOptions(NULL)) != NULL) {
        po->hWnd = hWnd;
        po->cx = cx;
        po->cy = cy;
        po->dwFlags = dwFlags;
    } else {
        dwError = ERROR_OUTOFMEMORY;
    }
    LeaveCriticalSection(&g_cs);
    if (dwError != ERROR_SUCCESS) SetLastError(dwError);
    return dwError == ERROR_SUCCESS;
}

//------------------------------------------------------------------------------
// Interface to the client (khrn_client_platform.h)
//

// The element of a window, made at the first call
uint32_t platform_get_handle(EGLDisplay, EGLNativeWindowType win)
{
    uint32_t h = PLATFORM_WIN_NONE;
    GLWINDOW *p;

    if (win == NULL || !IsWindow((HWND)win)) return PLATFORM_WIN_NONE;
    EnterCriticalSection(&g_cs);
    p = Find((HWND)win);
    if (p != NULL) {
        h = p->hElement;
    } else if ((p = Find(NULL)) != NULL) {
        memset(p, 0, sizeof(*p));
        p->hWnd = (HWND)win;
        TakeOptions(p);
        if (AddElement(p)) {
            h = p->hElement;
            if (g_nWindows++ == 0) SetEvent(g_hTrackEvent);
        } else {
            p->hWnd = NULL;
        }
    }
    LeaveCriticalSection(&g_cs);
    return h;
}

// Asked at eglCreateWindowSurface and at every eglSwapBuffers. An empty
// window (minimized) keeps the last size.
void platform_get_dimensions(EGLDisplay, EGLNativeWindowType win, uint32_t *width,
    uint32_t *height, uint32_t *swapchain_count)
{
    GLWINDOW *p;

    *swapchain_count = 0;
    EnterCriticalSection(&g_cs);
    p = (win != NULL) ? Find((HWND)win) : NULL;
    if (p != NULL) {
        Follow(p);
        *width = p->cx;
        *height = p->cy;
    }
    LeaveCriticalSection(&g_cs);
}

// Called right before the firmware is told to swap
void platform_surface_update(uint32_t handle)
{
    LARGE_INTEGER liNow, liFreq;
    LONGLONG llLast = 0, llMs;
    int i;

    QueryPerformanceFrequency(&liFreq);
    QueryPerformanceCounter(&liNow);
    EnterCriticalSection(&g_cs);
    for (i = 0; i < MAX_WINDOWS; i++) {
        if (g_win[i].hWnd != NULL && g_win[i].hElement == handle) llLast = g_win[i].llSwap;
    }
    LeaveCriticalSection(&g_cs);
    llMs = (liNow.QuadPart - llLast) * 1000 / liFreq.QuadPart;
    if (llMs >= 0 && llMs < SWAP_MIN_MS) {
        Sleep((DWORD)(SWAP_MIN_MS - llMs));
        QueryPerformanceCounter(&liNow);
    }
    EnterCriticalSection(&g_cs);
    for (i = 0; i < MAX_WINDOWS; i++) {
        if (g_win[i].hWnd != NULL && g_win[i].hElement == handle) g_win[i].llSwap = liNow.QuadPart;
    }
    LeaveCriticalSection(&g_cs);
}

void platform_destroy_winhandle(void *win, uint32_t)
{
    DWORD dw[3], hUpdate;
    GLWINDOW *p;

    EnterCriticalSection(&g_cs);
    p = (win != NULL) ? Find((HWND)win) : NULL;
    if (p != NULL) {
        hUpdate = UpdateStart();
        if (hUpdate != 0) {
            dw[0] = EDispmanElementRemove;
            dw[1] = hUpdate;
            dw[2] = p->hElement;
            Send(dw, 3);
            UpdateSubmit(hUpdate);
        }
        p->hWnd = NULL;
        if (--g_nWindows == 0) ResetEvent(g_hTrackEvent);
    }
    LeaveCriticalSection(&g_cs);
}
