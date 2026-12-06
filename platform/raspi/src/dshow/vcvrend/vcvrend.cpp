//
// vcvrend.cpp - VideoCore zero-copy overlay video renderer (vcvrend.dll), CEonPi
//
// P2 of the DirectShow plan (~/.claude/plans/vc4-dshow.md). A video renderer
// that accepts only MEDIASUBTYPE_VC4_FRAME samples from vcvdec.dll and shows
// the decoder's VideoCore I420 buffers straight on vc4disp's hardware HVS
// video overlay (VC4OVL_ESCAPE with VC4OVL_FLAG_EXTERNAL), with destination
// colour-key cutout (VC4OVL_FLAG_KEYDEST) so menus, dialogs and overlapping
// windows stay on top of the video.
//
// Zero-copy buffer lifetime:
//   - DoRenderSample QIs IVc4Frame, flips the overlay to the buffer's Y/U/V
//     bus addresses (VC4OVL_FLAG_EXTERNAL | VC4OVL_FLAG_WAIT) and AddRefs the
//     IMediaSample as m_pShown.
//   - The previous m_pShown moves to m_pRetiring with GetTickCount(). Once at
//     least RETIRE_REFRESH_MS (20 ms, one display refresh) has passed since
//     the firmware answered the newer flip, m_pRetiring is Released outside
//     our lock, returning its MMAL output buffer to vcvdec's decoder pool.
//   - BeginFlush hides the overlay, waits 20 ms if a frame was on screen, and
//     releases both m_pShown and m_pRetiring so vcvdec can flush immediately.
//     Inactive / BreakConnect / destructor destroy the overlay and release
//     both samples after the same 20 ms wait.
//
// Player interfaces (for ceplayer.exe / WMP OCX and IGraphBuilder::RenderFile):
//   - CBaseVideoRenderer: reference clock scheduling, IMediaSeeking/Position,
//     IQualProp, IQualityControl.
//   - CVcVideoWindow (CBaseControlWindow): IVideoWindow with its own message
//     pump thread (PrepareWindow(TRUE)), painting the colour key in WM_PAINT.
//   - CVcBasicVideo (CBaseControlVideo): IBasicVideo native video size and
//     source/destination rectangles.
//
// If vc4disp's VC4OVL_ESCAPE is not available (e.g. raspiBasic_ddi is active
// or Overlay=0), CheckMediaType declines the connection so vcvdec falls back
// to YV12 + CE's stock Video Renderer / VMR.
//
#include <windows.h>
#include <streams.h>
#include <initguid.h>
#include <vc4ovl.h>
#include "dsguids.h"
#include "dsutil.h"
#include "vc4frame.h"

// Colour key: dark purple-black, exact in both 16 bpp RGB565 (R=2, G=0, B=2)
// and 32 bpp ARGB8888, without colliding with pure black (0,0,0) UI pixels.
#define VC4_KEY_RGB             RGB(16, 0, 16)
#define VC4_KEY_565             0x1002
#define VC4_KEY_888             0x00100010

#define RETIRE_REFRESH_MS       20      // >= 1 display refresh at 60 Hz
#define STAT_INTERVAL_MS        5000    // periodic framerate log interval
#define TIMER_POLL_RECT         1
#define TIMER_POLL_MS           100
#define TIMER_CURSOR_HIDE       2
#define TIMER_CURSOR_MS         100
#define CURSOR_HIDE_TIMEOUT_MS  2000
#define WM_VC4_TIMER_CTRL       (WM_APP + 1)

class CVcVideoRenderer;

//------------------------------------------------------------------------------
// IVideoWindow implementation (dedicated window thread via PrepareWindow(TRUE))
//

class CVcVideoWindow : public CBaseControlWindow
{
public:
    CVcVideoWindow(CVcVideoRenderer *pRenderer, CCritSec *pInterfaceLock,
        LPUNKNOWN pUnk, HRESULT *phr);
    ~CVcVideoWindow();

    LPTSTR GetClassWindowStyles(DWORD *pClassStyles, DWORD *pWindowStyles,
        DWORD *pWindowStylesEx);
    RECT GetDefaultRect();
    BOOL OnSize(LONG Width, LONG Height);
    LRESULT OnReceiveMessage(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam);

    // Notify renderer immediately when position, visibility or owner changes
    STDMETHODIMP put_AutoShow(long AutoShow);
    STDMETHODIMP put_WindowStyle(long WindowStyle);
    STDMETHODIMP put_WindowStyleEx(long WindowStyleEx);
    STDMETHODIMP put_Owner(OAHWND Owner);
    STDMETHODIMP put_Visible(long Visible);
    STDMETHODIMP put_WindowState(long WindowState);
    STDMETHODIMP put_Left(long Left);
    STDMETHODIMP put_Top(long Top);
    STDMETHODIMP put_Width(long Width);
    STDMETHODIMP put_Height(long Height);
    STDMETHODIMP SetWindowPosition(long Left, long Top, long Width, long Height);
    STDMETHODIMP GetWindowPosition(long *pLeft, long *pTop, long *pWidth, long *pHeight);
    STDMETHODIMP put_FullScreenMode(long FullScreenMode);
    STDMETHODIMP get_FullScreenMode(long *FullScreenMode);
    STDMETHODIMP GetMinIdealImageSize(long *pWidth, long *pHeight);
    STDMETHODIMP GetMaxIdealImageSize(long *pWidth, long *pHeight);

    void SafeDoneWithWindow();
    void StartPositionTimer();
    void StopPositionTimer();
    BOOL IsExplicitlyHidden() const { return m_fExplicitHide; }
    void ResetExplicitHide() { m_fExplicitHide = FALSE; }

private:
    void EnsureBlankCursor();
    void RestoreAutoHideCursor(BOOL fSetArrow);
    void EnsureCursorTimer(HWND hwnd);

    CVcVideoRenderer *m_pVcRenderer;
    HBRUSH  m_hbrKey;
    BOOL    m_fExplicitHide;
    HCURSOR m_hBlankCursor;
    BOOL    m_fAutoHideCursor;
    POINT   m_ptCursorLast;
    DWORD   m_dwCursorMoveMs;
    BOOL    m_fCursorTimer;     // TIMER_CURSOR_HIDE running
};

//------------------------------------------------------------------------------
// IBasicVideo / IBasicVideo2 implementation
//

class CVcBasicVideo : public CBaseControlVideo
{
public:
    CVcBasicVideo(CVcVideoRenderer *pRenderer, CCritSec *pInterfaceLock,
        LPUNKNOWN pUnk, HRESULT *phr);

    HRESULT IsDefaultTargetRect();
    HRESULT SetDefaultTargetRect();
    HRESULT SetTargetRect(RECT *pTargetRect);
    HRESULT GetTargetRect(RECT *pTargetRect);
    HRESULT IsDefaultSourceRect();
    HRESULT SetDefaultSourceRect();
    HRESULT SetSourceRect(RECT *pSourceRect);
    HRESULT GetSourceRect(RECT *pSourceRect);
    HRESULT GetStaticImage(long *pBufferSize, long *pDIBImage);
    VIDEOINFOHEADER *GetVideoFormat();
    HRESULT OnUpdateRectangles();

    STDMETHODIMP GetVideoSize(long *pWidth, long *pHeight);
    STDMETHODIMP get_VideoWidth(long *pVideoWidth);
    STDMETHODIMP get_VideoHeight(long *pVideoHeight);
    STDMETHODIMP GetPreferredAspectRatio(long *plAspectX, long *plAspectY);
    STDMETHODIMP SetDestinationPosition(long Left, long Top, long Width, long Height);
    STDMETHODIMP GetDestinationPosition(long *pLeft, long *pTop, long *pWidth, long *pHeight);
    STDMETHODIMP SetSourcePosition(long Left, long Top, long Width, long Height);
    STDMETHODIMP GetSourcePosition(long *pLeft, long *pTop, long *pWidth, long *pHeight);

private:
    CVcVideoRenderer *m_pVcRenderer;
};

//------------------------------------------------------------------------------
// The video renderer filter
//

class CVcVideoRenderer : public CBaseVideoRenderer
{
public:
    static CUnknown * WINAPI CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);

    CVcVideoRenderer(LPUNKNOWN pUnk, HRESULT *phr);
    ~CVcVideoRenderer();

    DECLARE_IUNKNOWN
    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void **ppv);

    CBasePin *GetPin(int n);

    // CBaseRenderer overrides
    HRESULT CheckMediaType(const CMediaType *pmt);
    HRESULT SetMediaType(const CMediaType *pmt);
    HRESULT CompleteConnect(IPin *pReceivePin);
    HRESULT BreakConnect();
    HRESULT Active();
    HRESULT Inactive();
    HRESULT OnStartStreaming();
    HRESULT OnStopStreaming();
    HRESULT BeginFlush();
    void OnReceiveFirstSample(IMediaSample *pMediaSample);
    HRESULT DoRenderSample(IMediaSample *pMediaSample);

    // Helpers for CVcVideoWindow and CVcBasicVideo
    // Display size: the coded (cropped) size with the width scaled by the
    // pixel aspect ratio, so the player keeps the right picture shape
    void GetDefaultVideoSize(LONG *plWidth, LONG *plHeight);
    // Display x / width <-> coded (source rectangle) units
    LONG DisplayToCodedX(LONG x);
    LONG CodedToDisplayX(LONG x);
    BOOL IsAnamorphic();
    void GetClientTargetRect(HWND hwnd, RECT *prcTarget);
    BOOL IsFullscreenWindow(HWND hwnd, const RECT *prcClient) const;
    BOOL IsActiveOrStreaming() const { return m_State != State_Stopped; }
    void OnWindowChanged(BOOL fForce);
    VIDEOINFOHEADER *VideoFormat() { return &m_vih; }

    HRESULT IsDefaultTargetRect();
    HRESULT SetDefaultTargetRect();
    HRESULT SetTargetRect(const RECT *pRect);
    HRESULT GetTargetRect(RECT *pRect);
    HRESULT IsDefaultSourceRect();
    HRESULT SetDefaultSourceRect();
    HRESULT SetSourceRect(const RECT *pRect);
    HRESULT GetSourceRect(RECT *pRect);

private:
    BOOL ProbeOverlaySupport();
    BOOL OvlEscape(DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo);
    BOOL EnsureOverlayLocked(const VC4_FRAME_INFO *pfi);
    BOOL ComputeRectsForWindow(const VC4_FRAME_INFO *pfi, RECT *prcSrc, RECT *prcDst,
        BOOL *pfVisible, BOOL *pfFullscreen);
    void ApplyOverlayShowLocked(const RECT *prcSrc, const RECT *prcDst, BOOL fVisible,
        BOOL fFullscreen, BOOL fForce);
    void ReleaseOverlaySamples(BOOL fDestroy);
    void AutoShowWindow();

    CVcVideoWindow m_window;
    CVcBasicVideo m_basicVideo;

    HDC m_hdcScreen;
    LONG m_lScreenW, m_lScreenH;
    DWORD m_dwColorKey;
    BOOL m_fOvlSupported;
    BOOL m_fUseColorKey;

    // Video format and IBasicVideo rectangles (protected by m_csOvl for reads)
    VIDEOINFOHEADER m_vih;      // coded size (source rectangle units)
    LONG m_lParNum, m_lParDen;  // pixel aspect from the frames (VC4_FRAME_INFO)
    BOOL m_fDefaultSource;
    BOOL m_fDefaultTarget;
    RECT m_rcSource;
    RECT m_rcTarget;

    // Overlay and zero-copy sample state (protected by m_csOvl; never call
    // IMediaSample::Release() or SendMessage() while holding m_csOvl!)
    CRITICAL_SECTION m_csOvl;
    BOOL m_fOvlCreated;
    BOOL m_fOvlShown;
    BOOL m_fShownKeyed;
    BOOL m_fHaveFrame;
    DWORD m_dwOvlW, m_dwOvlH, m_dwOvlPitch;
    DWORD m_dwOvlError;
    VC4_FRAME_INFO m_lastFrame;
    RECT m_rcShownSrc, m_rcShownDst;
    IMediaSample *m_pShown;
    IMediaSample *m_pRetiring;
    DWORD m_dwRetireTick;

    // Statistics (periodic framerate / hitch reporting, ~1 line per 5 s)
    DWORD m_nRendered;
    DWORD m_nFlipFail;
    DWORD m_dwStatStartTick;
    DWORD m_nStatFrames;
    DWORD m_dwLastFrameTick;
    DWORD m_dwMinDeltaMs;
    DWORD m_dwMaxDeltaMs;
    int   m_nStatDroppedBase;
    BOOL  m_fLoggedHidden;
};

//------------------------------------------------------------------------------
// CVcVideoWindow
//

CVcVideoWindow::CVcVideoWindow(CVcVideoRenderer *pRenderer, CCritSec *pInterfaceLock,
    LPUNKNOWN pUnk, HRESULT *phr)
    : CBaseControlWindow(pRenderer, pInterfaceLock, NAME("VC4 Video Window"), pUnk, phr)
{
    m_pVcRenderer = pRenderer;
    m_hbrKey = CreateSolidBrush(VC4_KEY_RGB);
    m_fExplicitHide = FALSE;
    m_hBlankCursor = NULL;
    m_fAutoHideCursor = FALSE;
    m_ptCursorLast.x = 0;
    m_ptCursorLast.y = 0;
    m_dwCursorMoveMs = 0;
    m_fCursorTimer = FALSE;
}

CVcVideoWindow::~CVcVideoWindow()
{
    SafeDoneWithWindow();
    if (m_hBlankCursor != NULL) {
        DestroyCursor(m_hBlankCursor);
        m_hBlankCursor = NULL;
    }
    if (m_hbrKey != NULL) {
        DeleteObject(m_hbrKey);
        m_hbrKey = NULL;
    }
}

void CVcVideoWindow::EnsureBlankCursor()
{
    int cx, cy, cbPlane;
    BYTE abAnd[512];
    BYTE abXor[512];

    if (m_hBlankCursor != NULL) return;
    cx = GetSystemMetrics(SM_CXCURSOR);
    cy = GetSystemMetrics(SM_CYCURSOR);
    if (cx <= 0 || cx > 64) cx = 32;
    if (cy <= 0 || cy > 64) cy = 32;
    cbPlane = (((cx + 15) / 16) * 2) * cy;
    memset(abAnd, 0xFF, cbPlane);
    memset(abXor, 0x00, cbPlane);
    m_hBlankCursor = CreateCursor(m_hInstance, 0, 0, cx, cy, abAnd, abXor);
    if (m_hBlankCursor == NULL) {
        DsLog("vcvrend: CreateCursor(%dx%d) failed (%u)", cx, cy, GetLastError());
    }
}

void CVcVideoWindow::RestoreAutoHideCursor(BOOL fSetArrow)
{
    if (m_fAutoHideCursor) {
        m_fAutoHideCursor = FALSE;
        if (fSetArrow) {
            SetCursor(LoadCursor(NULL, IDC_ARROW));
        }
    }
}

// Starts the idle-cursor poll on the window thread. Called from paint, move,
// show and mouse messages (CE did not reliably deliver WM_SHOWWINDOW here).
void CVcVideoWindow::EnsureCursorTimer(HWND hwnd)
{
    if (!m_fCursorTimer && IsWindowVisible(hwnd)) {
        GetCursorPos(&m_ptCursorLast);
        m_dwCursorMoveMs = GetTickCount();
        if (SetTimer(hwnd, TIMER_CURSOR_HIDE, TIMER_CURSOR_MS, NULL) != 0) {
            m_fCursorTimer = TRUE;
        }
    }
}

void CVcVideoWindow::SafeDoneWithWindow()
{
    if (m_hwnd != NULL) {
        if (IsWindow(m_hwnd)) {
            StopPositionTimer();
            if (GetParent(m_hwnd) != NULL) {
                SetParent(m_hwnd, NULL);
            }
            DoneWithWindow();
        } else {
            m_hwnd = NULL;
        }
    }
}

void CVcVideoWindow::StartPositionTimer()
{
    if (m_hwnd != NULL && IsWindow(m_hwnd)) {
        PostMessage(m_hwnd, WM_VC4_TIMER_CTRL, 1, 0);
    }
}

void CVcVideoWindow::StopPositionTimer()
{
    if (m_hwnd != NULL && IsWindow(m_hwnd)) {
        PostMessage(m_hwnd, WM_VC4_TIMER_CTRL, 0, 0);
    }
}

LPTSTR CVcVideoWindow::GetClassWindowStyles(DWORD *pClassStyles, DWORD *pWindowStyles,
    DWORD *pWindowStylesEx)
{
    *pClassStyles = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    *pWindowStyles = WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MINIMIZEBOX |
        WS_MAXIMIZEBOX | WS_CLIPCHILDREN;
    *pWindowStylesEx = 0;
    return TEXT("CeonpiVc4VideoWindow");
}

RECT CVcVideoWindow::GetDefaultRect()
{
    RECT rc = { 0, 0, DEFWIDTH, DEFHEIGHT };

    if (m_pVcRenderer != NULL) {
        m_pVcRenderer->GetDefaultVideoSize(&rc.right, &rc.bottom);
    }
    return rc;
}

BOOL CVcVideoWindow::OnSize(LONG Width, LONG Height)
{
    CBaseWindow::OnSize(Width, Height);
    m_dwCursorMoveMs = GetTickCount();
    RestoreAutoHideCursor(TRUE);
    if (m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    if (m_hwnd != NULL) {
        InvalidateRect(m_hwnd, NULL, FALSE);
    }
    return TRUE;
}

LRESULT CVcVideoWindow::OnReceiveMessage(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rcClient, rcTarget, rcFill;
            BOOL fFullscreen = FALSE;

            GetClientRect(hwnd, &rcClient);
            rcTarget = rcClient;
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->GetClientTargetRect(hwnd, &rcTarget);
                fFullscreen = m_pVcRenderer->IsFullscreenWindow(hwnd, &rcClient);
            }
            if (!EqualRect(&rcClient, &rcTarget)) {
                // Fill only the up-to-4 border strips outside rcTarget so we
                // never double-paint the video area (avoiding redundant cutout
                // conversions and visible fullscreen wipes).
                HBRUSH hbrBorder = CreateSolidBrush(m_BorderColour);
                if (hbrBorder != NULL) {
                    RECT rcStrip;
                    if (rcTarget.top > rcClient.top) {
                        SetRect(&rcStrip, rcClient.left, rcClient.top, rcClient.right, rcTarget.top);
                        if (IntersectRect(&rcFill, &rcStrip, &ps.rcPaint)) FillRect(hdc, &rcFill, hbrBorder);
                    }
                    if (rcTarget.bottom < rcClient.bottom) {
                        SetRect(&rcStrip, rcClient.left, rcTarget.bottom, rcClient.right, rcClient.bottom);
                        if (IntersectRect(&rcFill, &rcStrip, &ps.rcPaint)) FillRect(hdc, &rcFill, hbrBorder);
                    }
                    if (rcTarget.left > rcClient.left) {
                        SetRect(&rcStrip, rcClient.left, rcTarget.top, rcTarget.left, rcTarget.bottom);
                        if (IntersectRect(&rcFill, &rcStrip, &ps.rcPaint)) FillRect(hdc, &rcFill, hbrBorder);
                    }
                    if (rcTarget.right < rcClient.right) {
                        SetRect(&rcStrip, rcTarget.right, rcTarget.top, rcClient.right, rcTarget.bottom);
                        if (IntersectRect(&rcFill, &rcStrip, &ps.rcPaint)) FillRect(hdc, &rcFill, hbrBorder);
                    }
                    DeleteObject(hbrBorder);
                }
            }
            // In fullscreen the plain HVS overlay covers rcTarget above the
            // framebuffer, so only paint the colour key in windowed mode.
            if (!fFullscreen && m_hbrKey != NULL &&
                IntersectRect(&rcFill, &rcTarget, &ps.rcPaint)) {
                FillRect(hdc, &rcFill, m_hbrKey);
            }
            EndPaint(hwnd, &ps);
            EnsureCursorTimer(hwnd);
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->OnWindowChanged(FALSE);
            }
        }
        return 0;

    case WM_SETCURSOR:
        // Only the idle auto-hide blanks the cursor. m_bCursorHidden
        // (IVideoWindow::HideCursor) is ignored on purpose: the filter graph
        // sets it for the whole of fullscreen, which kept the cursor hidden
        // even while the mouse moved.
        if (m_fAutoHideCursor && LOWORD(lParam) == HTCLIENT) {
            EnsureBlankCursor();
            if (m_hBlankCursor != NULL) {
                SetCursor(m_hBlankCursor);
                return TRUE;
            }
        }
        break;

    case WM_MOUSEMOVE:
        {
            POINT pt;
            EnsureCursorTimer(hwnd);
            if (GetCursorPos(&pt) &&
                (pt.x != m_ptCursorLast.x || pt.y != m_ptCursorLast.y)) {
                m_ptCursorLast = pt;
                m_dwCursorMoveMs = GetTickCount();
                RestoreAutoHideCursor(TRUE);
            }
        }
        break;

    case WM_MOVE:
    case WM_WINDOWPOSCHANGED:
    case WM_SHOWWINDOW:
        {
            EnsureCursorTimer(hwnd);
            LRESULT lr = CBaseWindow::OnReceiveMessage(hwnd, uMsg, wParam, lParam);
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->OnWindowChanged(FALSE);
            }
            return lr;
        }

    case WM_VC4_TIMER_CTRL:
        if (wParam != 0) {
            SetTimer(hwnd, TIMER_POLL_RECT, TIMER_POLL_MS, NULL);
        } else {
            KillTimer(hwnd, TIMER_POLL_RECT);
        }
        return 0;

    case WM_TIMER:
        if (wParam == TIMER_POLL_RECT) {
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->OnWindowChanged(FALSE);
            }
            return 0;
        }
        if (wParam == TIMER_CURSOR_HIDE) {
            POINT pt;
            RECT rcWnd;
            HWND hwndHit;
            if (!IsWindowVisible(hwnd) || !GetCursorPos(&pt)) {
                // Stop polling while hidden; the next paint, move or
                // mouse message restarts it.
                KillTimer(hwnd, TIMER_CURSOR_HIDE);
                m_fCursorTimer = FALSE;
                RestoreAutoHideCursor(TRUE);
                return 0;
            }
            if (pt.x != m_ptCursorLast.x || pt.y != m_ptCursorLast.y) {
                m_ptCursorLast = pt;
                m_dwCursorMoveMs = GetTickCount();
                RestoreAutoHideCursor(TRUE);
                return 0;
            }
            // The cursor must be over our window and not over another
            // top-level window covering it. WindowFromPoint may return our
            // window or (for a child video window) one of its ancestors.
            hwndHit = WindowFromPoint(pt);
            if (!GetWindowRect(hwnd, &rcWnd) || !PtInRect(&rcWnd, pt) ||
                hwndHit == NULL ||
                (hwndHit != hwnd && !IsChild(hwndHit, hwnd))) {
                m_dwCursorMoveMs = GetTickCount();
                RestoreAutoHideCursor(FALSE);
                return 0;
            }
            if (!m_fAutoHideCursor &&
                (GetTickCount() - m_dwCursorMoveMs) >= CURSOR_HIDE_TIMEOUT_MS) {
                EnsureBlankCursor();
                if (m_hBlankCursor != NULL) {
                    m_fAutoHideCursor = TRUE;
                    SetCursor(m_hBlankCursor);
                }
            }
            return 0;
        }
        break;

    case WM_DESTROY:
        // If our parent window was destroyed before DoneWithWindow() ran,
        // uninitialise cleanly so CBaseWindow does not assert in Checked builds.
        KillTimer(hwnd, TIMER_CURSOR_HIDE);
        m_fCursorTimer = FALSE;
        RestoreAutoHideCursor(TRUE);
        if (m_hBlankCursor != NULL) {
            DestroyCursor(m_hBlankCursor);
            m_hBlankCursor = NULL;
        }
        if (m_hwnd != NULL) {
            KillTimer(hwnd, TIMER_POLL_RECT);
            UninitialiseWindow();
        }
        break;
    }
    return CBaseWindow::OnReceiveMessage(hwnd, uMsg, wParam, lParam);
}

STDMETHODIMP CVcVideoWindow::put_AutoShow(long AutoShow)
{
    HRESULT hr = CBaseControlWindow::put_AutoShow(AutoShow);
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_WindowStyle(long WindowStyle)
{
    HRESULT hr = CBaseControlWindow::put_WindowStyle(WindowStyle);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_WindowStyleEx(long WindowStyleEx)
{
    HRESULT hr = CBaseControlWindow::put_WindowStyleEx(WindowStyleEx);
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Owner(OAHWND Owner)
{
    HRESULT hr = CBaseControlWindow::put_Owner(Owner);
    if (SUCCEEDED(hr) && Owner != NULL && m_pVcRenderer != NULL) {
        // Fullscreen exit restores the destination rect via SetDestinationPosition
        // right before re-attaching the owner, which would otherwise leave
        // m_fDefaultTarget=FALSE and prevent subsequent window resizes from
        // scaling the video.
        m_pVcRenderer->SetDefaultTargetRect();
        if (m_pVcRenderer->IsActiveOrStreaming() && !m_fExplicitHide &&
            m_hwnd != NULL && !IsWindowVisible(m_hwnd)) {
            DoShowWindow(SW_SHOWNOACTIVATE);
        }
    }
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(TRUE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Visible(long Visible)
{
    HRESULT hr = CBaseControlWindow::put_Visible(Visible);
    if (SUCCEEDED(hr)) {
        m_fExplicitHide = (Visible == OAFALSE);
    }
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(TRUE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_WindowState(long WindowState)
{
    HRESULT hr = CBaseControlWindow::put_WindowState(WindowState);
    if (SUCCEEDED(hr)) {
        m_fExplicitHide = (WindowState == SW_HIDE);
    }
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(TRUE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Left(long Left)
{
    HRESULT hr = CBaseControlWindow::put_Left(Left);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Top(long Top)
{
    HRESULT hr = CBaseControlWindow::put_Top(Top);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Width(long Width)
{
    HRESULT hr = CBaseControlWindow::put_Width(Width);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Height(long Height)
{
    HRESULT hr = CBaseControlWindow::put_Height(Height);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::SetWindowPosition(long Left, long Top, long Width, long Height)
{
    HRESULT hr = CBaseControlWindow::SetWindowPosition(Left, Top, Width, Height);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(FALSE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::GetWindowPosition(long *pLeft, long *pTop, long *pWidth, long *pHeight)
{
    HRESULT hr = CBaseControlWindow::GetWindowPosition(pLeft, pTop, pWidth, pHeight);
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_FullScreenMode(long FullScreenMode)
{
    HRESULT hr = CBaseControlWindow::put_FullScreenMode(FullScreenMode);
    return hr;
}

STDMETHODIMP CVcVideoWindow::get_FullScreenMode(long *FullScreenMode)
{
    HRESULT hr = CBaseControlWindow::get_FullScreenMode(FullScreenMode);
    return hr;
}

STDMETHODIMP CVcVideoWindow::GetMinIdealImageSize(long *pWidth, long *pHeight)
{
    HRESULT hr = CBaseControlWindow::GetMinIdealImageSize(pWidth, pHeight);
    return hr;
}

STDMETHODIMP CVcVideoWindow::GetMaxIdealImageSize(long *pWidth, long *pHeight)
{
    HRESULT hr = CBaseControlWindow::GetMaxIdealImageSize(pWidth, pHeight);
    return hr;
}

//------------------------------------------------------------------------------
// CVcBasicVideo
//

CVcBasicVideo::CVcBasicVideo(CVcVideoRenderer *pRenderer, CCritSec *pInterfaceLock,
    LPUNKNOWN pUnk, HRESULT *phr)
    : CBaseControlVideo(pRenderer, pInterfaceLock, NAME("VC4 Basic Video"), pUnk, phr)
{
    m_pVcRenderer = pRenderer;
}

HRESULT CVcBasicVideo::IsDefaultTargetRect()
{
    return m_pVcRenderer->IsDefaultTargetRect();
}

HRESULT CVcBasicVideo::SetDefaultTargetRect()
{
    return m_pVcRenderer->SetDefaultTargetRect();
}

HRESULT CVcBasicVideo::SetTargetRect(RECT *pTargetRect)
{
    return m_pVcRenderer->SetTargetRect(pTargetRect);
}

HRESULT CVcBasicVideo::GetTargetRect(RECT *pTargetRect)
{
    return m_pVcRenderer->GetTargetRect(pTargetRect);
}

HRESULT CVcBasicVideo::IsDefaultSourceRect()
{
    return m_pVcRenderer->IsDefaultSourceRect();
}

HRESULT CVcBasicVideo::SetDefaultSourceRect()
{
    return m_pVcRenderer->SetDefaultSourceRect();
}

HRESULT CVcBasicVideo::SetSourceRect(RECT *pSourceRect)
{
    return m_pVcRenderer->SetSourceRect(pSourceRect);
}

HRESULT CVcBasicVideo::GetSourceRect(RECT *pSourceRect)
{
    return m_pVcRenderer->GetSourceRect(pSourceRect);
}

HRESULT CVcBasicVideo::GetStaticImage(long *pBufferSize, long *pDIBImage)
{
    (void)pBufferSize;
    (void)pDIBImage;
    return E_NOTIMPL;
}

VIDEOINFOHEADER *CVcBasicVideo::GetVideoFormat()
{
    return m_pVcRenderer->VideoFormat();
}

HRESULT CVcBasicVideo::OnUpdateRectangles()
{
    m_pVcRenderer->OnWindowChanged(TRUE);
    return NOERROR;
}

// The video size the player lays out: the display size (pixel aspect
// applied). Source rectangles stay in coded units (GetVideoFormat).
STDMETHODIMP CVcBasicVideo::GetVideoSize(long *pWidth, long *pHeight)
{
    LONG w = 0, h = 0;

    if (pWidth == NULL || pHeight == NULL) return E_POINTER;
    if (m_pPin == NULL || !m_pPin->IsConnected()) return VFW_E_NOT_CONNECTED;
    m_pVcRenderer->GetDefaultVideoSize(&w, &h);
    *pWidth = w;
    *pHeight = h;
    return S_OK;
}

STDMETHODIMP CVcBasicVideo::get_VideoWidth(long *pVideoWidth)
{
    long h;
    return GetVideoSize(pVideoWidth, &h);
}

STDMETHODIMP CVcBasicVideo::get_VideoHeight(long *pVideoHeight)
{
    long w;
    return GetVideoSize(&w, pVideoHeight);
}

STDMETHODIMP CVcBasicVideo::GetPreferredAspectRatio(long *plAspectX, long *plAspectY)
{
    LONG w = 0, h = 0;

    if (plAspectX == NULL || plAspectY == NULL) return E_POINTER;
    if (m_pPin == NULL || !m_pPin->IsConnected()) return VFW_E_NOT_CONNECTED;
    m_pVcRenderer->GetDefaultVideoSize(&w, &h);
    *plAspectX = w;
    *plAspectY = h;
    return S_OK;
}

STDMETHODIMP CVcBasicVideo::SetDestinationPosition(long Left, long Top, long Width, long Height)
{
    HRESULT hr = CBaseControlVideo::SetDestinationPosition(Left, Top, Width, Height);
    return hr;
}

STDMETHODIMP CVcBasicVideo::GetDestinationPosition(long *pLeft, long *pTop, long *pWidth, long *pHeight)
{
    return CBaseControlVideo::GetDestinationPosition(pLeft, pTop, pWidth, pHeight);
}

// The player's source coordinates are in the units of the video size it was
// given, i.e. display units for anamorphic video (Media Player set the
// source to 0,0 625x480 for 640x480 coded with pixel aspect 1179:1208,
// cropping the picture, 2026-12-01): convert to coded units and back
STDMETHODIMP CVcBasicVideo::SetSourcePosition(long Left, long Top, long Width, long Height)
{
    if (m_pVcRenderer->IsAnamorphic()) {
        VIDEOINFOHEADER *v = m_pVcRenderer->VideoFormat();
        LONG lDispW = 0, lDispH = 0;

        m_pVcRenderer->GetDefaultVideoSize(&lDispW, &lDispH);
        if (Left == 0 && Top == 0 && Width == lDispW && Height == lDispH) {
            return CBaseControlVideo::SetDefaultSourcePosition();
        }
        Left = m_pVcRenderer->DisplayToCodedX(Left);
        Width = m_pVcRenderer->DisplayToCodedX(Width);
        if (Left < 0) Left = 0;
        if (Left + Width > v->bmiHeader.biWidth) Width = v->bmiHeader.biWidth - Left;
    }
    return CBaseControlVideo::SetSourcePosition(Left, Top, Width, Height);
}

STDMETHODIMP CVcBasicVideo::GetSourcePosition(long *pLeft, long *pTop, long *pWidth, long *pHeight)
{
    HRESULT hr = CBaseControlVideo::GetSourcePosition(pLeft, pTop, pWidth, pHeight);

    if (SUCCEEDED(hr) && m_pVcRenderer->IsAnamorphic() && pLeft != NULL && pWidth != NULL) {
        *pLeft = m_pVcRenderer->CodedToDisplayX(*pLeft);
        *pWidth = m_pVcRenderer->CodedToDisplayX(*pWidth);
    }
    return hr;
}

//------------------------------------------------------------------------------
// CVcVideoRenderer
//

CUnknown * WINAPI CVcVideoRenderer::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr)
{
    CVcVideoRenderer *p = new CVcVideoRenderer(pUnk, phr);
    if (p == NULL && phr != NULL) *phr = E_OUTOFMEMORY;
    return p;
}

#pragma warning(disable: 4355)
CVcVideoRenderer::CVcVideoRenderer(LPUNKNOWN pUnk, HRESULT *phr)
    : CBaseVideoRenderer(CLSID_CeonpiVcVideoRenderer,
        NAME("CEonPi VideoCore overlay renderer"), pUnk, phr),
      m_window(this, &m_InterfaceLock, GetOwner(), phr),
      m_basicVideo(this, &m_InterfaceLock, GetOwner(), phr)
{
    InitializeCriticalSection(&m_csOvl);
    m_hdcScreen = GetDC(NULL);
    m_lScreenW = GetSystemMetrics(SM_CXSCREEN);
    m_lScreenH = GetSystemMetrics(SM_CYSCREEN);
    m_dwColorKey = (m_hdcScreen != NULL && GetDeviceCaps(m_hdcScreen, BITSPIXEL) == 16)
        ? VC4_KEY_565 : VC4_KEY_888;
    m_fOvlSupported = ProbeOverlaySupport();
    m_fUseColorKey = TRUE;

    memset(&m_vih, 0, sizeof(m_vih));
    m_vih.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    m_vih.bmiHeader.biWidth = DEFWIDTH;
    m_vih.bmiHeader.biHeight = DEFHEIGHT;
    m_vih.bmiHeader.biPlanes = 1;
    m_vih.bmiHeader.biBitCount = 12;
    m_lParNum = m_lParDen = 1;
    m_fDefaultSource = TRUE;
    m_fDefaultTarget = TRUE;
    SetRectEmpty(&m_rcSource);
    SetRectEmpty(&m_rcTarget);

    m_fOvlCreated = FALSE;
    m_fOvlShown = FALSE;
    m_fShownKeyed = FALSE;
    m_fHaveFrame = FALSE;
    m_dwOvlW = m_dwOvlH = m_dwOvlPitch = 0;
    m_dwOvlError = 0;
    memset(&m_lastFrame, 0, sizeof(m_lastFrame));
    SetRectEmpty(&m_rcShownSrc);
    SetRectEmpty(&m_rcShownDst);
    m_pShown = NULL;
    m_pRetiring = NULL;
    m_dwRetireTick = 0;
    m_nRendered = 0;
    m_nFlipFail = 0;
    m_dwStatStartTick = 0;
    m_nStatFrames = 0;
    m_dwLastFrameTick = 0;
    m_dwMinDeltaMs = 0xFFFFFFFF;
    m_dwMaxDeltaMs = 0;
    m_nStatDroppedBase = 0;
    m_fLoggedHidden = FALSE;

    if (SUCCEEDED(*phr)) {
        // Ensure our input pin exists and is wired to IVideoWindow / IBasicVideo
        GetPin(0);
        // Dedicated message-pump thread for the video window
        *phr = m_window.PrepareWindow(TRUE);
        if (FAILED(*phr)) {
            DsLog("vcvrend: PrepareWindow failed (hr 0x%08x)", *phr);
        } else {
            DsLog("vcvrend: created (ovlSupported=%d, screen %dx%d, key 0x%06x)",
                m_fOvlSupported, m_lScreenW, m_lScreenH, m_dwColorKey);
        }
    }
}
#pragma warning(default: 4355)

CVcVideoRenderer::~CVcVideoRenderer()
{
    ReleaseOverlaySamples(TRUE);
    m_window.SafeDoneWithWindow();
    if (m_hdcScreen != NULL) {
        ReleaseDC(NULL, m_hdcScreen);
        m_hdcScreen = NULL;
    }
    DeleteCriticalSection(&m_csOvl);
}

STDMETHODIMP CVcVideoRenderer::NonDelegatingQueryInterface(REFIID riid, void **ppv)
{
    if (riid == IID_IVideoWindow) {
        return m_window.NonDelegatingQueryInterface(riid, ppv);
    }
    if (riid == IID_IBasicVideo || riid == IID_IBasicVideo2 ||
        riid == IID_IAMVideoTransform) {
        return m_basicVideo.NonDelegatingQueryInterface(riid, ppv);
    }
    return CBaseVideoRenderer::NonDelegatingQueryInterface(riid, ppv);
}

CBasePin *CVcVideoRenderer::GetPin(int n)
{
    CBasePin *pPin = CBaseVideoRenderer::GetPin(n);
    if (n == 0 && pPin != NULL) {
        m_window.SetControlWindowPin(pPin);
        m_basicVideo.SetControlVideoPin(pPin);
    }
    return pPin;
}

//------------------------------------------------------------------------------
// vc4disp overlay escape helpers
//

BOOL CVcVideoRenderer::ProbeOverlaySupport()
{
    DWORD dwEsc = VC4OVL_ESCAPE;

    if (m_hdcScreen == NULL) return FALSE;
    return ExtEscape(m_hdcScreen, QUERYESCSUPPORT, sizeof(dwEsc), (LPCSTR)&dwEsc, 0, NULL) > 0;
}

BOOL CVcVideoRenderer::OvlEscape(DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo)
{
    if (m_hdcScreen == NULL) return FALSE;
    pReq->dwSize = sizeof(*pReq);
    pReq->dwCommand = dwCommand;
    pInfo->dwSize = sizeof(*pInfo);
    return ExtEscape(m_hdcScreen, VC4OVL_ESCAPE, sizeof(*pReq), (LPCSTR)pReq,
        sizeof(*pInfo), (LPSTR)pInfo) > 0;
}

// Caller holds m_csOvl
BOOL CVcVideoRenderer::EnsureOverlayLocked(const VC4_FRAME_INFO *pfi)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;

    if (m_dwOvlError != 0) return FALSE;
    if (m_fOvlCreated && m_dwOvlW == pfi->dwWidth && m_dwOvlH == pfi->dwHeight &&
        m_dwOvlPitch == pfi->dwPitch) {
        return TRUE;
    }
    if (m_fOvlCreated) {
        memset(&req, 0, sizeof(req));
        OvlEscape(VC4OVL_CMD_DESTROY, &req, &info);
        m_fOvlCreated = FALSE;
        m_fOvlShown = FALSE;
    }

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_EXTERNAL;
    req.dwFourCC = VC4OVL_FOURCC_I420;
    req.dwWidth = pfi->dwWidth;
    req.dwHeight = pfi->dwHeight;
    req.dwPitch = pfi->dwPitch;
    if (!OvlEscape(VC4OVL_CMD_CREATE, &req, &info)) {
        m_dwOvlError = GetLastError();
        if (m_dwOvlError == 0) m_dwOvlError = ERROR_GEN_FAILURE;
        DsLog("vcvrend: overlay CREATE %ux%u pitch %u failed (error %u)",
            pfi->dwWidth, pfi->dwHeight, pfi->dwPitch, m_dwOvlError);
        return FALSE;
    }
    m_fOvlCreated = TRUE;
    m_fOvlShown = FALSE;
    m_fShownKeyed = FALSE;
    m_dwOvlW = pfi->dwWidth;
    m_dwOvlH = pfi->dwHeight;
    m_dwOvlPitch = pfi->dwPitch;
    if (info.dwScreenWidth > 0 && info.dwScreenHeight > 0) {
        m_lScreenW = (LONG)info.dwScreenWidth;
        m_lScreenH = (LONG)info.dwScreenHeight;
    }
    SetRectEmpty(&m_rcShownSrc);
    SetRectEmpty(&m_rcShownDst);
    DsLog("vcvrend: overlay CREATE %ux%u pitch %u (crop %d,%d %dx%d, key 0x%06x)",
        m_dwOvlW, m_dwOvlH, m_dwOvlPitch,
        pfi->rcCrop.left, pfi->rcCrop.top,
        pfi->rcCrop.right - pfi->rcCrop.left, pfi->rcCrop.bottom - pfi->rcCrop.top,
        m_dwColorKey);
    return TRUE;
}

// Anamorphic video (pixel aspect not 1:1): Media Player lays the picture out
// from the coded size (its fullscreen destination for 720x576 was 1350x1080,
// i.e. 720:576, although it had been told 768x576; 2026-12-01), and in a
// window the default target simply takes the window's shape. So the
// renderer places such video itself: the display shape (source size x pixel
// aspect), as large as fits and centred, in the whole client area in
// fullscreen, else in the target. Square pixels: the target is left alone.
static void FitAnamorphic(LONG lParNum, LONG lParDen, LONG lSrcW, LONG lSrcH,
    const RECT *prcArea, RECT *prcOut)
{
    RECT area = *prcArea;
    LONG aw = area.right - area.left, ah = area.bottom - area.top, w, h;
    __int64 dw, dh;

    *prcOut = area;
    if (lParNum <= 0 || lParDen <= 0 || lParNum == lParDen || lSrcW <= 0 || lSrcH <= 0 ||
        aw <= 0 || ah <= 0) {
        return;
    }
    dw = (__int64)lSrcW * lParNum;      // display shape
    dh = (__int64)lSrcH * lParDen;
    if ((__int64)aw * dh > (__int64)ah * dw) {
        h = ah;                         // area wider: full height, bars left/right
        w = (LONG)((ah * dw + dh / 2) / dh);
    } else {
        w = aw;                         // area taller: full width, bars top/bottom
        h = (LONG)((aw * dh + dw / 2) / dw);
    }
    prcOut->left = area.left + (aw - w) / 2;
    prcOut->top = area.top + (ah - h) / 2;
    prcOut->right = prcOut->left + w;
    prcOut->bottom = prcOut->top + h;
}

BOOL CVcVideoRenderer::IsFullscreenWindow(HWND hwnd, const RECT *prcClient) const
{
    if (hwnd == NULL || prcClient == NULL) return FALSE;
    if (GetParent(hwnd) != NULL) return FALSE;
    return (prcClient->right - prcClient->left) >= m_lScreenW &&
        (prcClient->bottom - prcClient->top) >= m_lScreenH;
}

// TRUE when no visible pixel of the window lies in prcTarget (client
// coordinates). GetClipBox of a window DC is the bounding box of the
// window's visible region; NULLREGION when nothing of it is visible. Errs
// towards visible (bounding box; any failure).
static BOOL IsTargetObscured(HWND hwnd, const RECT *prcTarget)
{
    HDC hdc;
    RECT rcClip, rc;
    int nRgn;

    hdc = GetDC(hwnd);
    if (hdc == NULL) return FALSE;
    nRgn = GetClipBox(hdc, &rcClip);
    ReleaseDC(hwnd, hdc);

    if (nRgn == NULLREGION) return TRUE;
    if (nRgn == ERROR) return FALSE;
    return !IntersectRect(&rc, &rcClip, prcTarget);
}

// Compute source & screen destination rectangles without holding m_csOvl
BOOL CVcVideoRenderer::ComputeRectsForWindow(const VC4_FRAME_INFO *pfi, RECT *prcSrc,
    RECT *prcDst, BOOL *pfVisible, BOOL *pfFullscreen)
{
    HWND hwnd = m_window.GetWindowHWND();
    RECT rcClient, rcTarget, rcSrc;
    POINT pt;
    BOOL fVis;

    *pfVisible = FALSE;
    *pfFullscreen = FALSE;
    SetRectEmpty(prcSrc);
    SetRectEmpty(prcDst);
    if (hwnd == NULL || !IsWindow(hwnd)) return FALSE;

    fVis = IsWindowVisible(hwnd);
    if (!fVis) {
        if (!m_fLoggedHidden) {
            RECT rcW = { 0, 0, 0, 0 };
            GetWindowRect(hwnd, &rcW);
            DsLog("vcvrend: hidden (IsWindowVisible=0, wnd=(%d,%d)-(%d,%d), parent=0x%08x, style=0x%08x)",
                rcW.left, rcW.top, rcW.right, rcW.bottom,
                (DWORD)GetParent(hwnd), (DWORD)GetWindowLong(hwnd, GWL_STYLE));
            m_fLoggedHidden = TRUE;
        }
        return TRUE;
    }
    if (!GetClientRect(hwnd, &rcClient)) return TRUE;

    EnterCriticalSection(&m_csOvl);
    if (m_fDefaultTarget) {
        rcTarget = rcClient;
    } else {
        if (!IntersectRect(&rcTarget, &m_rcTarget, &rcClient)) {
            SetRectEmpty(&rcTarget);
        }
    }
    if (m_fDefaultSource) {
        rcSrc = pfi->rcCrop;
    } else {
        rcSrc.left = pfi->rcCrop.left + m_rcSource.left;
        rcSrc.top = pfi->rcCrop.top + m_rcSource.top;
        rcSrc.right = pfi->rcCrop.left + m_rcSource.right;
        rcSrc.bottom = pfi->rcCrop.top + m_rcSource.bottom;
        if (rcSrc.left < pfi->rcCrop.left) rcSrc.left = pfi->rcCrop.left;
        if (rcSrc.top < pfi->rcCrop.top) rcSrc.top = pfi->rcCrop.top;
        if (rcSrc.right > pfi->rcCrop.right) rcSrc.right = pfi->rcCrop.right;
        if (rcSrc.bottom > pfi->rcCrop.bottom) rcSrc.bottom = pfi->rcCrop.bottom;
    }
    LeaveCriticalSection(&m_csOvl);

    if (rcSrc.right <= rcSrc.left || rcSrc.bottom <= rcSrc.top) {
        rcSrc.left = 0;
        rcSrc.top = 0;
        rcSrc.right = (LONG)pfi->dwWidth;
        rcSrc.bottom = (LONG)pfi->dwHeight;
    }
    // Anamorphic video: the renderer's own placement (see FitAnamorphic)
    if (pfi->dwParNum > 0 && pfi->dwParDen > 0 && pfi->dwParNum != pfi->dwParDen &&
        rcTarget.right > rcTarget.left && rcTarget.bottom > rcTarget.top) {
        RECT rcArea = IsFullscreenWindow(hwnd, &rcClient) ? rcClient : rcTarget;
        FitAnamorphic((LONG)pfi->dwParNum, (LONG)pfi->dwParDen, rcSrc.right - rcSrc.left,
            rcSrc.bottom - rcSrc.top, &rcArea, &rcTarget);
    }
    if (rcTarget.right <= rcTarget.left || rcTarget.bottom <= rcTarget.top) {
        if (!m_fLoggedHidden) {
            DsLog("vcvrend: hidden (empty target (%d,%d)-(%d,%d), client (%d,%d)-(%d,%d))",
                rcTarget.left, rcTarget.top, rcTarget.right, rcTarget.bottom,
                rcClient.left, rcClient.top, rcClient.right, rcClient.bottom);
            m_fLoggedHidden = TRUE;
        }
        return TRUE;
    }

    pt.x = rcTarget.left;
    pt.y = rcTarget.top;
    ClientToScreen(hwnd, &pt);
    prcDst->left = pt.x;
    prcDst->top = pt.y;
    prcDst->right = pt.x + (rcTarget.right - rcTarget.left);
    prcDst->bottom = pt.y + (rcTarget.bottom - rcTarget.top);

    // Must intersect the screen and have non-zero size
    if (prcDst->right <= 0 || prcDst->bottom <= 0 ||
        prcDst->left >= m_lScreenW || prcDst->top >= m_lScreenH) {
        if (!m_fLoggedHidden) {
            DsLog("vcvrend: hidden (offscreen dst (%d,%d)-(%d,%d))",
                prcDst->left, prcDst->top, prcDst->right, prcDst->bottom);
            m_fLoggedHidden = TRUE;
        }
        return TRUE;
    }

    // Completely covered by other windows: hide the overlay, which also takes
    // vc4disp's cutout plane off (no more desktop conversions, buffer freed).
    // The window gets no message when it is covered, but this runs for every
    // frame and every 100 ms while paused.
    if (IsTargetObscured(hwnd, &rcTarget)) {
        if (!m_fLoggedHidden) {
            DsLog("vcvrend: hidden (window covered)");
            m_fLoggedHidden = TRUE;
        }
        return TRUE;
    }

    m_fLoggedHidden = FALSE;
    *prcSrc = rcSrc;
    *pfVisible = TRUE;
    *pfFullscreen = IsFullscreenWindow(hwnd, &rcClient);
    return TRUE;
}

// Caller holds m_csOvl
void CVcVideoRenderer::ApplyOverlayShowLocked(const RECT *prcSrc, const RECT *prcDst,
    BOOL fVisible, BOOL fFullscreen, BOOL fForce)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    BOOL fWantKey;

    if (!m_fOvlCreated) return;

    if (!fVisible) {
        if (!m_fOvlShown && !fForce) return;
        memset(&req, 0, sizeof(req));
        req.fShow = FALSE;
        OvlEscape(VC4OVL_CMD_SHOW, &req, &info);
        m_fOvlShown = FALSE;
        m_fShownKeyed = FALSE;
        return;
    }

    // In fullscreen the overlay sits directly above the framebuffer (below the
    // hardware cursor) with no overlapping desktop windows, so skip the costly
    // software ARGB cutout plane.
    fWantKey = (m_fUseColorKey && !fFullscreen);

    if (!fForce && m_fOvlShown && (m_fShownKeyed == fWantKey) &&
        EqualRect(prcSrc, &m_rcShownSrc) &&
        EqualRect(prcDst, &m_rcShownDst)) {
        return;
    }

    memset(&req, 0, sizeof(req));
    req.rcSrc = *prcSrc;
    req.rcDst = *prcDst;
    req.fShow = TRUE;
    if (fWantKey) {
        req.dwFlags = VC4OVL_FLAG_KEYDEST;
        req.dwColorKey = m_dwColorKey;
    }
    if (!OvlEscape(VC4OVL_CMD_SHOW, &req, &info)) {
        DWORD err = GetLastError();
        if (fWantKey && err == ERROR_NOT_SUPPORTED) {
            m_fUseColorKey = FALSE;
            fWantKey = FALSE;
            DsLog("vcvrend: cutout key not supported, showing plain overlay");
            req.dwFlags = 0;
            req.dwColorKey = 0;
            if (!OvlEscape(VC4OVL_CMD_SHOW, &req, &info)) {
                DsLog("vcvrend: overlay SHOW failed (error %u)", GetLastError());
                return;
            }
        } else {
            DsLog("vcvrend: overlay SHOW (%d,%d %dx%d) failed (error %u)",
                prcDst->left, prcDst->top,
                prcDst->right - prcDst->left, prcDst->bottom - prcDst->top, err);
            return;
        }
    }
    m_fOvlShown = TRUE;
    m_fShownKeyed = fWantKey;
    m_rcShownSrc = *prcSrc;
    m_rcShownDst = *prcDst;
}

void CVcVideoRenderer::ReleaseOverlaySamples(BOOL fDestroy)
{
    IMediaSample *p1 = NULL, *p2 = NULL;
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    BOOL fNeedWait = FALSE;

    m_window.StopPositionTimer();

    EnterCriticalSection(&m_csOvl);
    if (m_fOvlCreated) {
        memset(&req, 0, sizeof(req));
        if (fDestroy) {
            OvlEscape(VC4OVL_CMD_DESTROY, &req, &info);
            m_fOvlCreated = FALSE;
            m_fOvlShown = FALSE;
            m_fShownKeyed = FALSE;
            m_dwOvlW = m_dwOvlH = m_dwOvlPitch = 0;
            SetRectEmpty(&m_rcShownSrc);
            SetRectEmpty(&m_rcShownDst);
        } else if (m_fOvlShown) {
            req.dwFlags = VC4OVL_FLAG_WAIT;
            req.fShow = FALSE;
            OvlEscape(VC4OVL_CMD_SHOW, &req, &info);
            m_fOvlShown = FALSE;
            m_fShownKeyed = FALSE;
        }
    }
    p1 = m_pShown;
    m_pShown = NULL;
    p2 = m_pRetiring;
    m_pRetiring = NULL;
    fNeedWait = (p1 != NULL || p2 != NULL);
    LeaveCriticalSection(&m_csOvl);

    // Wait one display refresh after hide/destroy before returning the
    // VideoCore buffers to the decoder pool, and Release outside m_csOvl.
    if (fNeedWait) Sleep(RETIRE_REFRESH_MS);
    if (p2 != NULL) p2->Release();
    if (p1 != NULL) p1->Release();
}

void CVcVideoRenderer::AutoShowWindow()
{
    HWND hwnd = m_window.GetWindowHWND();

    if (hwnd == NULL || IsWindowVisible(hwnd)) return;
    if (m_window.IsAutoShowEnabled()) {
        m_window.ActivateWindow();
        m_window.DoShowWindow(SW_SHOWNORMAL);
    } else if (m_window.GetOwnerWindow() != NULL && !m_window.IsExplicitlyHidden()) {
        // WMP OCX (msdxm.dll) sets put_AutoShow(OAFALSE), embeds our window
        // via put_Owner + put_WindowStyle + SetWindowPosition and starts the
        // graph without calling put_Visible(OATRUE). Show the embedded child
        // window once streaming starts unless the host explicitly hid it.
        m_window.DoShowWindow(SW_SHOWNOACTIVATE);
    }
}

//------------------------------------------------------------------------------
// Window & IBasicVideo callbacks
//

void CVcVideoRenderer::GetDefaultVideoSize(LONG *plWidth, LONG *plHeight)
{
    LONG w, h, pn, pd;

    EnterCriticalSection(&m_csOvl);
    w = m_vih.bmiHeader.biWidth;
    h = m_vih.bmiHeader.biHeight;
    pn = m_lParNum;
    pd = m_lParDen;
    LeaveCriticalSection(&m_csOvl);

    if (h < 0) h = -h;
    if (w <= 0) w = DEFWIDTH;
    if (h <= 0) h = DEFHEIGHT;
    // Anamorphic: keep the height, scale the width (DVD 720x576 4:3 -> 768,
    // 16:9 -> 1024)
    if (pn > 0 && pd > 0 && pn != pd) {
        w = (LONG)(((__int64)w * pn + pd / 2) / pd);
    }
    *plWidth = w;
    *plHeight = h;
}

BOOL CVcVideoRenderer::IsAnamorphic()
{
    BOOL f;

    EnterCriticalSection(&m_csOvl);
    f = (m_lParNum != m_lParDen);
    LeaveCriticalSection(&m_csOvl);
    return f;
}

LONG CVcVideoRenderer::DisplayToCodedX(LONG x)
{
    LONG pn, pd;

    EnterCriticalSection(&m_csOvl);
    pn = m_lParNum;
    pd = m_lParDen;
    LeaveCriticalSection(&m_csOvl);
    if (pn <= 0 || pd <= 0 || pn == pd) return x;
    return (LONG)(((__int64)x * pd + pn / 2) / pn);
}

LONG CVcVideoRenderer::CodedToDisplayX(LONG x)
{
    LONG pn, pd;

    EnterCriticalSection(&m_csOvl);
    pn = m_lParNum;
    pd = m_lParDen;
    LeaveCriticalSection(&m_csOvl);
    if (pn <= 0 || pd <= 0 || pn == pd) return x;
    return (LONG)(((__int64)x * pn + pd / 2) / pd);
}

// prcTarget: in the client rectangle, out where the picture goes (the same
// placement as ComputeRectsForWindow, so the colour key and the border
// strips painted match the overlay)
void CVcVideoRenderer::GetClientTargetRect(HWND hwnd, RECT *prcTarget)
{
    RECT rcClient = *prcTarget, rcArea;
    LONG pn, pd, sw, sh;

    EnterCriticalSection(&m_csOvl);
    if (!m_fDefaultTarget) {
        *prcTarget = m_rcTarget;
    }
    if (m_fHaveFrame) {
        pn = (LONG)m_lastFrame.dwParNum;
        pd = (LONG)m_lastFrame.dwParDen;
        sw = m_lastFrame.rcCrop.right - m_lastFrame.rcCrop.left;
        sh = m_lastFrame.rcCrop.bottom - m_lastFrame.rcCrop.top;
    } else {
        pn = m_lParNum;
        pd = m_lParDen;
        sw = m_vih.bmiHeader.biWidth;
        sh = m_vih.bmiHeader.biHeight;
    }
    if (!m_fDefaultSource && m_rcSource.right > m_rcSource.left &&
        m_rcSource.bottom > m_rcSource.top) {
        sw = m_rcSource.right - m_rcSource.left;
        sh = m_rcSource.bottom - m_rcSource.top;
    }
    LeaveCriticalSection(&m_csOvl);

    if (pn > 0 && pd > 0 && pn != pd) {
        rcArea = IsFullscreenWindow(hwnd, &rcClient) ? rcClient : *prcTarget;
        FitAnamorphic(pn, pd, sw, sh, &rcArea, prcTarget);
    }
}

void CVcVideoRenderer::OnWindowChanged(BOOL fForce)
{
    VC4_FRAME_INFO fi;
    BOOL fHave;
    RECT rcSrc, rcDst;
    BOOL fVis, fFullscreen;

    EnterCriticalSection(&m_csOvl);
    fHave = (m_fOvlCreated && m_fHaveFrame);
    if (fHave) fi = m_lastFrame;
    LeaveCriticalSection(&m_csOvl);

    if (!fHave) return;
    if (!ComputeRectsForWindow(&fi, &rcSrc, &rcDst, &fVis, &fFullscreen)) return;

    EnterCriticalSection(&m_csOvl);
    if (m_fOvlCreated) {
        ApplyOverlayShowLocked(&rcSrc, &rcDst, fVis, fFullscreen, fForce);
    }
    LeaveCriticalSection(&m_csOvl);
}

HRESULT CVcVideoRenderer::IsDefaultTargetRect()
{
    CAutoLock lock(&m_InterfaceLock);
    return m_fDefaultTarget ? S_OK : S_FALSE;
}

HRESULT CVcVideoRenderer::SetDefaultTargetRect()
{
    EnterCriticalSection(&m_csOvl);
    m_fDefaultTarget = TRUE;
    SetRectEmpty(&m_rcTarget);
    LeaveCriticalSection(&m_csOvl);
    m_window.PaintWindow(FALSE);
    return S_OK;
}

HRESULT CVcVideoRenderer::SetTargetRect(const RECT *pRect)
{
    if (pRect == NULL) return E_POINTER;
    EnterCriticalSection(&m_csOvl);
    m_rcTarget = *pRect;
    m_fDefaultTarget = FALSE;
    LeaveCriticalSection(&m_csOvl);
    m_window.PaintWindow(FALSE);
    return S_OK;
}

HRESULT CVcVideoRenderer::GetTargetRect(RECT *pRect)
{
    if (pRect == NULL) return E_POINTER;
    EnterCriticalSection(&m_csOvl);
    if (m_fDefaultTarget) {
        HWND hwnd = m_window.GetWindowHWND();
        LeaveCriticalSection(&m_csOvl);
        if (hwnd != NULL && IsWindow(hwnd)) {
            GetClientRect(hwnd, pRect);
        } else {
            pRect->left = pRect->top = 0;
            GetDefaultVideoSize(&pRect->right, &pRect->bottom);
        }
        return S_OK;
    }
    *pRect = m_rcTarget;
    LeaveCriticalSection(&m_csOvl);
    return S_OK;
}

HRESULT CVcVideoRenderer::IsDefaultSourceRect()
{
    CAutoLock lock(&m_InterfaceLock);
    return m_fDefaultSource ? S_OK : S_FALSE;
}

HRESULT CVcVideoRenderer::SetDefaultSourceRect()
{
    EnterCriticalSection(&m_csOvl);
    m_fDefaultSource = TRUE;
    SetRectEmpty(&m_rcSource);
    LeaveCriticalSection(&m_csOvl);
    return S_OK;
}

HRESULT CVcVideoRenderer::SetSourceRect(const RECT *pRect)
{
    if (pRect == NULL) return E_POINTER;
    EnterCriticalSection(&m_csOvl);
    m_rcSource = *pRect;
    m_fDefaultSource = FALSE;
    LeaveCriticalSection(&m_csOvl);
    return S_OK;
}

HRESULT CVcVideoRenderer::GetSourceRect(RECT *pRect)
{
    if (pRect == NULL) return E_POINTER;
    EnterCriticalSection(&m_csOvl);
    if (m_fDefaultSource) {
        pRect->left = 0;
        pRect->top = 0;
        pRect->right = m_vih.bmiHeader.biWidth;
        pRect->bottom = (m_vih.bmiHeader.biHeight < 0)
            ? -m_vih.bmiHeader.biHeight : m_vih.bmiHeader.biHeight;
    } else {
        *pRect = m_rcSource;
    }
    LeaveCriticalSection(&m_csOvl);
    return S_OK;
}

//------------------------------------------------------------------------------
// CBaseRenderer / CBaseVideoRenderer overrides
//

HRESULT CVcVideoRenderer::CheckMediaType(const CMediaType *pmt)
{
    if (pmt == NULL) return E_POINTER;
    if (!m_fOvlSupported) return VFW_E_TYPE_NOT_ACCEPTED;
    if (*pmt->Type() != MEDIATYPE_Video) return VFW_E_TYPE_NOT_ACCEPTED;
    if (*pmt->Subtype() != MEDIASUBTYPE_VC4_FRAME) return VFW_E_TYPE_NOT_ACCEPTED;
    if (*pmt->FormatType() == FORMAT_VideoInfo &&
        pmt->FormatLength() >= sizeof(VIDEOINFOHEADER)) {
        return S_OK;
    }
    if (*pmt->FormatType() == FORMAT_VideoInfo2 &&
        pmt->FormatLength() >= sizeof(VIDEOINFOHEADER2)) {
        return S_OK;
    }
    return VFW_E_TYPE_NOT_ACCEPTED;
}

static LONG RendGcd(LONG a, LONG b)
{
    while (b != 0) {
        LONG t = a % b;
        a = b;
        b = t;
    }
    return a;
}

HRESULT CVcVideoRenderer::SetMediaType(const CMediaType *pmt)
{
    LONG pn = 1, pd = 1;

    EnterCriticalSection(&m_csOvl);
    if (*pmt->FormatType() == FORMAT_VideoInfo2) {
        // vcvdec states the display aspect at connection (from the stream
        // or container header it could read before the first frame), so the
        // player is told the display size from the start
        const VIDEOINFOHEADER2 *v2 = (const VIDEOINFOHEADER2 *)pmt->Format();
        memset(&m_vih, 0, sizeof(m_vih));
        m_vih.rcSource = v2->rcSource;
        m_vih.rcTarget = v2->rcTarget;
        m_vih.dwBitRate = v2->dwBitRate;
        m_vih.dwBitErrorRate = v2->dwBitErrorRate;
        m_vih.AvgTimePerFrame = v2->AvgTimePerFrame;
        m_vih.bmiHeader = v2->bmiHeader;
        if (m_vih.bmiHeader.biHeight < 0) m_vih.bmiHeader.biHeight = -m_vih.bmiHeader.biHeight;
        if (v2->dwPictAspectRatioX > 0 && v2->dwPictAspectRatioY > 0 &&
            m_vih.bmiHeader.biWidth > 0 && m_vih.bmiHeader.biHeight > 0) {
            // PAR = DAR / (width / height)
            __int64 n = (__int64)v2->dwPictAspectRatioX * m_vih.bmiHeader.biHeight;
            __int64 d = (__int64)v2->dwPictAspectRatioY * m_vih.bmiHeader.biWidth;
            while (n > 0x7FFFFFFF || d > 0x7FFFFFFF) {
                n /= 2;
                d /= 2;
            }
            if (n > 0 && d > 0) {
                LONG g = RendGcd((LONG)n, (LONG)d);
                pn = (LONG)n / g;
                pd = (LONG)d / g;
            }
        }
    } else {
        m_vih = *(const VIDEOINFOHEADER *)pmt->Format();
        if (m_vih.bmiHeader.biHeight < 0) m_vih.bmiHeader.biHeight = -m_vih.bmiHeader.biHeight;
    }
    m_lParNum = pn;
    m_lParDen = pd;
    m_fDefaultSource = TRUE;
    m_fDefaultTarget = TRUE;
    LeaveCriticalSection(&m_csOvl);
    DsLog("vcvrend: connected VC4 zero-copy %dx%d, pixel aspect %d:%d", m_vih.bmiHeader.biWidth,
        m_vih.bmiHeader.biHeight, pn, pd);
    return CBaseVideoRenderer::SetMediaType(pmt);
}

HRESULT CVcVideoRenderer::CompleteConnect(IPin *pReceivePin)
{
    HRESULT hr = CBaseVideoRenderer::CompleteConnect(pReceivePin);
    if (SUCCEEDED(hr)) {
        HWND hwnd = m_window.GetWindowHWND();
        m_dwOvlError = 0;
        m_window.ResetExplicitHide();
        m_window.CompleteConnect();
        // Size the hidden default window to the connected video dimensions so
        // GetClientRect / GetDestinationPosition / GetWindowPosition reflect
        // the real video size instead of DEFWIDTH x DEFHEIGHT (320x240).
        if (hwnd != NULL && IsWindow(hwnd) && GetParent(hwnd) == NULL) {
            RECT rc = m_window.GetDefaultRect();
            AdjustWindowRectEx(&rc, GetWindowLong(hwnd, GWL_STYLE), FALSE,
                GetWindowLong(hwnd, GWL_EXSTYLE));
            SetWindowPos(hwnd, HWND_TOP, 0, 0,
                rc.right - rc.left, rc.bottom - rc.top,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        SendNotifyWindow(pReceivePin, hwnd);
        m_basicVideo.OnVideoSizeChange();
    }
    return hr;
}

HRESULT CVcVideoRenderer::BreakConnect()
{
    ReleaseOverlaySamples(TRUE);
    EnterCriticalSection(&m_csOvl);
    m_fHaveFrame = FALSE;
    LeaveCriticalSection(&m_csOvl);
    return CBaseVideoRenderer::BreakConnect();
}

HRESULT CVcVideoRenderer::Active()
{
    m_dwOvlError = 0;
    m_nRendered = 0;
    m_nFlipFail = 0;
    m_dwStatStartTick = 0;
    m_nStatFrames = 0;
    m_dwLastFrameTick = 0;
    m_dwMinDeltaMs = 0xFFFFFFFF;
    m_dwMaxDeltaMs = 0;
    m_nStatDroppedBase = 0;
    m_fLoggedHidden = FALSE;
    AutoShowWindow();
    return CBaseVideoRenderer::Active();
}

HRESULT CVcVideoRenderer::Inactive()
{
    int nDropped = 0, nAvgFps100 = 0, nJitter = 0;
    CVideoRendererQuality::get_FramesDroppedInRenderer(&nDropped);
    CVideoRendererQuality::get_AvgFrameRate(&nAvgFps100, m_bStreaming);
    CVideoRendererQuality::get_Jitter(&nJitter);
    HRESULT hr = CBaseVideoRenderer::Inactive();
    ReleaseOverlaySamples(TRUE);
    DsLog("vcvrend: stopped: %u rendered, %d dropped, avg %d.%02d fps, jitter %d ms (%u flip failures)",
        m_nRendered, nDropped, nAvgFps100 / 100, nAvgFps100 % 100, nJitter, m_nFlipFail);
    return hr;
}

HRESULT CVcVideoRenderer::OnStartStreaming()
{
    int nDropped = 0;
    m_window.StopPositionTimer();
    AutoShowWindow();
    HRESULT hr = CBaseVideoRenderer::OnStartStreaming();
    CVideoRendererQuality::get_FramesDroppedInRenderer(&nDropped);
    m_dwStatStartTick = GetTickCount();
    m_nStatFrames = 0;
    m_dwLastFrameTick = 0;
    m_dwMinDeltaMs = 0xFFFFFFFF;
    m_dwMaxDeltaMs = 0;
    m_nStatDroppedBase = nDropped;
    return hr;
}

HRESULT CVcVideoRenderer::OnStopStreaming()
{
    BOOL fHaveShown;

    // Keep the paused frame visible on screen; poll position at 10 Hz so
    // dragging the player window moves the paused overlay with it.
    EnterCriticalSection(&m_csOvl);
    fHaveShown = (m_pShown != NULL);
    LeaveCriticalSection(&m_csOvl);
    if (fHaveShown && m_State == State_Paused) {
        m_window.StartPositionTimer();
    }
    return CBaseVideoRenderer::OnStopStreaming();
}

HRESULT CVcVideoRenderer::BeginFlush()
{
    HRESULT hr = CBaseVideoRenderer::BeginFlush();
    ReleaseOverlaySamples(FALSE);
    return hr;
}

void CVcVideoRenderer::OnReceiveFirstSample(IMediaSample *pMediaSample)
{
    // CE 7 CBaseRenderer::Receive calls OnReceiveFirstSample instead of
    // DoRenderSample when transitioning from State_Paused to State_Running.
    DoRenderSample(pMediaSample);
}

HRESULT CVcVideoRenderer::DoRenderSample(IMediaSample *pMediaSample)
{
    IVc4Frame *pVcFrame = NULL;
    VC4_FRAME_INFO fi;
    RECT rcSrc, rcDst;
    BOOL fVis = FALSE;
    BOOL fFullscreen = FALSE;
    IMediaSample *pToRelease = NULL;
    DWORD dwRetireWait = 0;
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    BOOL fFlipped = FALSE;
    BOOL fFirstOverlay = FALSE;
    HRESULT hr;

    if (pMediaSample == NULL) return S_FALSE;
    hr = pMediaSample->QueryInterface(IID_IVc4Frame, (void **)&pVcFrame);
    if (FAILED(hr) || pVcFrame == NULL) return S_FALSE;
    hr = pVcFrame->GetVc4Frame(&fi);
    pVcFrame->Release();
    if (FAILED(hr)) return S_FALSE;

    // Retire the frame from two flips ago once a full display refresh has passed
    EnterCriticalSection(&m_csOvl);
    if (m_pRetiring != NULL) {
        DWORD dwElapsed = GetTickCount() - m_dwRetireTick;
        if (dwElapsed < RETIRE_REFRESH_MS) {
            dwRetireWait = RETIRE_REFRESH_MS - dwElapsed;
        }
        pToRelease = m_pRetiring;
        m_pRetiring = NULL;
    }
    LeaveCriticalSection(&m_csOvl);

    if (dwRetireWait > 0) Sleep(dwRetireWait);
    if (pToRelease != NULL) pToRelease->Release();

    // Update the reported video size if the decoder's crop or the pixel
    // aspect ratio differs from what the player was told (the player then
    // asks for the size again and lays the picture out anew)
    {
        LONG cw = fi.rcCrop.right - fi.rcCrop.left;
        LONG ch = fi.rcCrop.bottom - fi.rcCrop.top;
        LONG pn = (fi.dwParNum > 0 && fi.dwParDen > 0) ? (LONG)fi.dwParNum : 1;
        LONG pd = (fi.dwParNum > 0 && fi.dwParDen > 0) ? (LONG)fi.dwParDen : 1;
        BOOL fParChanged = (pn != m_lParNum || pd != m_lParDen);
        if (cw > 0 && ch > 0 &&
            (cw != m_vih.bmiHeader.biWidth || ch != m_vih.bmiHeader.biHeight || fParChanged)) {
            LONG dw, dh;
            EnterCriticalSection(&m_csOvl);
            m_vih.bmiHeader.biWidth = cw;
            m_vih.bmiHeader.biHeight = ch;
            m_lParNum = pn;
            m_lParDen = pd;
            LeaveCriticalSection(&m_csOvl);
            GetDefaultVideoSize(&dw, &dh);
            if (fParChanged) {
                DsLog("vcvrend: pixel aspect %d:%d, %dx%d shown as %dx%d", pn, pd, cw, ch, dw, dh);
                // The placement changes: repaint the colour key / borders
                if (m_fOvlCreated) m_window.PaintWindow(FALSE);
            }
            NotifyEvent(EC_VIDEO_SIZE_CHANGED, MAKELPARAM(dw, dh), 0);
        }
    }

    ComputeRectsForWindow(&fi, &rcSrc, &rcDst, &fVis, &fFullscreen);

    EnterCriticalSection(&m_csOvl);
    fFirstOverlay = !m_fOvlCreated;
    if (!EnsureOverlayLocked(&fi)) {
        LeaveCriticalSection(&m_csOvl);
        return S_OK;
    }
    m_lastFrame = fi;
    m_fHaveFrame = TRUE;
    ApplyOverlayShowLocked(&rcSrc, &rcDst, fVis, fFullscreen, FALSE);

    // Always flip the external bus addresses (if the window is currently
    // hidden, vc4disp stores the addresses with the plane off so showing the
    // window later displays this frame immediately, even while paused).
    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_EXTERNAL | VC4OVL_FLAG_WAIT;
    req.dwBusY = fi.dwBusY;
    req.dwBusU = fi.dwBusU;
    req.dwBusV = fi.dwBusV;
    if (OvlEscape(VC4OVL_CMD_FLIP, &req, &info)) {
        pMediaSample->AddRef();
        m_pRetiring = m_pShown;
        m_dwRetireTick = GetTickCount();
        m_pShown = pMediaSample;
        m_nRendered++;
        fFlipped = TRUE;
    } else {
        m_nFlipFail++;
        if (m_nFlipFail == 1) {
            DsLog("vcvrend: overlay FLIP failed (error %u)", GetLastError());
        }
    }
    LeaveCriticalSection(&m_csOvl);

    if (fFirstOverlay && fFlipped) {
        // Ensure the video window paints the colour key so the cutout opens
        m_window.PaintWindow(FALSE);
    }

    // Periodic framerate and hitch stats (~1 line per 5 s, outside m_csOvl)
    if (fFlipped) {
        DWORD dwNow = GetTickCount();
        if (m_dwStatStartTick == 0) {
            m_dwStatStartTick = dwNow;
        }
        if (m_dwLastFrameTick != 0) {
            DWORD dt = dwNow - m_dwLastFrameTick;
            if (dt < m_dwMinDeltaMs) m_dwMinDeltaMs = dt;
            if (dt > m_dwMaxDeltaMs) m_dwMaxDeltaMs = dt;
        }
        m_dwLastFrameTick = dwNow;
        m_nStatFrames++;

        DWORD dwElapsed = dwNow - m_dwStatStartTick;
        if (dwElapsed >= STAT_INTERVAL_MS) {
            DWORD fps10 = (m_nStatFrames * 10000) / dwElapsed;
            int nDropped = 0, nJitter = 0, nAvgSync = 0;
            CVideoRendererQuality::get_FramesDroppedInRenderer(&nDropped);
            CVideoRendererQuality::get_Jitter(&nJitter);
            CVideoRendererQuality::get_AvgSyncOffset(&nAvgSync);
            DsLog("vcvrend: %u.%u fps (%u frames / %u ms), dt %u..%u ms, drop %d (tot %d), sync %d ms, jitter %d ms",
                fps10 / 10, fps10 % 10, m_nStatFrames, dwElapsed,
                (m_dwMinDeltaMs == 0xFFFFFFFF) ? 0 : m_dwMinDeltaMs,
                m_dwMaxDeltaMs, nDropped - m_nStatDroppedBase, nDropped,
                nAvgSync, nJitter);
            m_dwStatStartTick = dwNow;
            m_nStatFrames = 0;
            m_dwMinDeltaMs = 0xFFFFFFFF;
            m_dwMaxDeltaMs = 0;
            m_nStatDroppedBase = nDropped;
        }
    }
    return S_OK;
}

//------------------------------------------------------------------------------
// Class factory templates (..\dllentry.cpp)
//

CFactoryTemplate g_Templates[] = {
    { L"CEonPi VideoCore Overlay Renderer", &CLSID_CeonpiVcVideoRenderer,
      CVcVideoRenderer::CreateInstance, NULL, NULL },
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
