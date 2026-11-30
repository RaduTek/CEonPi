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
    STDMETHODIMP put_Owner(OAHWND Owner);
    STDMETHODIMP put_Visible(long Visible);
    STDMETHODIMP put_WindowState(long WindowState);
    STDMETHODIMP put_Left(long Left);
    STDMETHODIMP put_Top(long Top);
    STDMETHODIMP put_Width(long Width);
    STDMETHODIMP put_Height(long Height);
    STDMETHODIMP SetWindowPosition(long Left, long Top, long Width, long Height);

    void SafeDoneWithWindow();
    void StartPositionTimer();
    void StopPositionTimer();

private:
    CVcVideoRenderer *m_pVcRenderer;
    HBRUSH m_hbrKey;
};

//------------------------------------------------------------------------------
// IBasicVideo implementation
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
    void GetDefaultVideoSize(LONG *plWidth, LONG *plHeight);
    void GetClientTargetRect(RECT *prcTarget);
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
        BOOL *pfVisible);
    void ApplyOverlayShowLocked(const RECT *prcSrc, const RECT *prcDst, BOOL fVisible,
        BOOL fForce);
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
    VIDEOINFOHEADER m_vih;
    BOOL m_fDefaultSource;
    BOOL m_fDefaultTarget;
    RECT m_rcSource;
    RECT m_rcTarget;

    // Overlay and zero-copy sample state (protected by m_csOvl; never call
    // IMediaSample::Release() or SendMessage() while holding m_csOvl!)
    CRITICAL_SECTION m_csOvl;
    BOOL m_fOvlCreated;
    BOOL m_fOvlShown;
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
}

CVcVideoWindow::~CVcVideoWindow()
{
    SafeDoneWithWindow();
    if (m_hbrKey != NULL) {
        DeleteObject(m_hbrKey);
        m_hbrKey = NULL;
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
            RECT rcClient, rcTarget;

            GetClientRect(hwnd, &rcClient);
            rcTarget = rcClient;
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->GetClientTargetRect(&rcTarget);
            }
            if (!EqualRect(&rcClient, &rcTarget)) {
                HBRUSH hbrBorder = CreateSolidBrush(m_BorderColour);
                if (hbrBorder != NULL) {
                    FillRect(hdc, &rcClient, hbrBorder);
                    DeleteObject(hbrBorder);
                }
            }
            if (m_hbrKey != NULL && rcTarget.right > rcTarget.left &&
                rcTarget.bottom > rcTarget.top) {
                FillRect(hdc, &rcTarget, m_hbrKey);
            }
            EndPaint(hwnd, &ps);
            if (m_pVcRenderer != NULL) {
                m_pVcRenderer->OnWindowChanged(FALSE);
            }
        }
        return 0;

    case WM_MOVE:
    case WM_WINDOWPOSCHANGED:
    case WM_SHOWWINDOW:
        {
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
        break;

    case WM_DESTROY:
        // If our parent window was destroyed before DoneWithWindow() ran,
        // uninitialise cleanly so CBaseWindow does not assert in Checked builds.
        if (m_hwnd != NULL) {
            KillTimer(hwnd, TIMER_POLL_RECT);
            UninitialiseWindow();
        }
        break;
    }
    return CBaseWindow::OnReceiveMessage(hwnd, uMsg, wParam, lParam);
}

STDMETHODIMP CVcVideoWindow::put_Owner(OAHWND Owner)
{
    HRESULT hr = CBaseControlWindow::put_Owner(Owner);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(TRUE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_Visible(long Visible)
{
    HRESULT hr = CBaseControlWindow::put_Visible(Visible);
    if (SUCCEEDED(hr) && m_pVcRenderer != NULL) {
        m_pVcRenderer->OnWindowChanged(TRUE);
    }
    return hr;
}

STDMETHODIMP CVcVideoWindow::put_WindowState(long WindowState)
{
    HRESULT hr = CBaseControlWindow::put_WindowState(WindowState);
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
    m_fDefaultSource = TRUE;
    m_fDefaultTarget = TRUE;
    SetRectEmpty(&m_rcSource);
    SetRectEmpty(&m_rcTarget);

    m_fOvlCreated = FALSE;
    m_fOvlShown = FALSE;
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
    if (riid == IID_IBasicVideo) {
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

// Compute source & screen destination rectangles without holding m_csOvl
BOOL CVcVideoRenderer::ComputeRectsForWindow(const VC4_FRAME_INFO *pfi, RECT *prcSrc,
    RECT *prcDst, BOOL *pfVisible)
{
    HWND hwnd = m_window.GetWindowHWND();
    RECT rcClient, rcTarget, rcSrc;
    POINT pt;
    BOOL fVis;

    *pfVisible = FALSE;
    SetRectEmpty(prcSrc);
    SetRectEmpty(prcDst);
    if (hwnd == NULL || !IsWindow(hwnd)) return FALSE;

    fVis = IsWindowVisible(hwnd);
    if (!fVis) return TRUE;
    if (!GetClientRect(hwnd, &rcClient)) return TRUE;

    EnterCriticalSection(&m_csOvl);
    if (m_fDefaultTarget) {
        rcTarget = rcClient;
    } else {
        rcTarget = m_rcTarget;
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
    if (rcTarget.right <= rcTarget.left || rcTarget.bottom <= rcTarget.top) {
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
        return TRUE;
    }

    *prcSrc = rcSrc;
    *pfVisible = TRUE;
    return TRUE;
}

// Caller holds m_csOvl
void CVcVideoRenderer::ApplyOverlayShowLocked(const RECT *prcSrc, const RECT *prcDst,
    BOOL fVisible, BOOL fForce)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;

    if (!m_fOvlCreated) return;

    if (!fVisible) {
        if (!m_fOvlShown && !fForce) return;
        memset(&req, 0, sizeof(req));
        req.fShow = FALSE;
        OvlEscape(VC4OVL_CMD_SHOW, &req, &info);
        m_fOvlShown = FALSE;
        return;
    }

    if (!fForce && m_fOvlShown &&
        EqualRect(prcSrc, &m_rcShownSrc) &&
        EqualRect(prcDst, &m_rcShownDst)) {
        return;
    }

    memset(&req, 0, sizeof(req));
    req.rcSrc = *prcSrc;
    req.rcDst = *prcDst;
    req.fShow = TRUE;
    if (m_fUseColorKey) {
        req.dwFlags = VC4OVL_FLAG_KEYDEST;
        req.dwColorKey = m_dwColorKey;
    }
    if (!OvlEscape(VC4OVL_CMD_SHOW, &req, &info)) {
        DWORD err = GetLastError();
        if (m_fUseColorKey && err == ERROR_NOT_SUPPORTED) {
            m_fUseColorKey = FALSE;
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
            m_dwOvlW = m_dwOvlH = m_dwOvlPitch = 0;
            SetRectEmpty(&m_rcShownSrc);
            SetRectEmpty(&m_rcShownDst);
        } else if (m_fOvlShown) {
            req.dwFlags = VC4OVL_FLAG_WAIT;
            req.fShow = FALSE;
            OvlEscape(VC4OVL_CMD_SHOW, &req, &info);
            m_fOvlShown = FALSE;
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

    if (hwnd != NULL && m_window.IsAutoShowEnabled() && !IsWindowVisible(hwnd)) {
        m_window.ActivateWindow();
        m_window.DoShowWindow(SW_SHOWNORMAL);
    }
}

//------------------------------------------------------------------------------
// Window & IBasicVideo callbacks
//

void CVcVideoRenderer::GetDefaultVideoSize(LONG *plWidth, LONG *plHeight)
{
    LONG w = m_vih.bmiHeader.biWidth;
    LONG h = m_vih.bmiHeader.biHeight;

    if (h < 0) h = -h;
    if (w <= 0) w = DEFWIDTH;
    if (h <= 0) h = DEFHEIGHT;
    *plWidth = w;
    *plHeight = h;
}

void CVcVideoRenderer::GetClientTargetRect(RECT *prcTarget)
{
    EnterCriticalSection(&m_csOvl);
    if (!m_fDefaultTarget) {
        *prcTarget = m_rcTarget;
    }
    LeaveCriticalSection(&m_csOvl);
}

void CVcVideoRenderer::OnWindowChanged(BOOL fForce)
{
    VC4_FRAME_INFO fi;
    BOOL fHave;
    RECT rcSrc, rcDst;
    BOOL fVis;

    EnterCriticalSection(&m_csOvl);
    fHave = (m_fOvlCreated && m_fHaveFrame);
    if (fHave) fi = m_lastFrame;
    LeaveCriticalSection(&m_csOvl);

    if (!fHave) return;
    if (!ComputeRectsForWindow(&fi, &rcSrc, &rcDst, &fVis)) return;

    EnterCriticalSection(&m_csOvl);
    if (m_fOvlCreated) {
        ApplyOverlayShowLocked(&rcSrc, &rcDst, fVis, fForce);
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
    if (*pmt->FormatType() != FORMAT_VideoInfo ||
        pmt->FormatLength() < sizeof(VIDEOINFOHEADER)) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CVcVideoRenderer::SetMediaType(const CMediaType *pmt)
{
    const VIDEOINFOHEADER *v = (const VIDEOINFOHEADER *)pmt->Format();

    EnterCriticalSection(&m_csOvl);
    m_vih = *v;
    if (m_vih.bmiHeader.biHeight < 0) m_vih.bmiHeader.biHeight = -m_vih.bmiHeader.biHeight;
    m_fDefaultSource = TRUE;
    m_fDefaultTarget = TRUE;
    LeaveCriticalSection(&m_csOvl);
    DsLog("vcvrend: connected VC4 zero-copy %dx%d", m_vih.bmiHeader.biWidth,
        m_vih.bmiHeader.biHeight);
    return CBaseVideoRenderer::SetMediaType(pmt);
}

HRESULT CVcVideoRenderer::CompleteConnect(IPin *pReceivePin)
{
    HRESULT hr = CBaseVideoRenderer::CompleteConnect(pReceivePin);
    if (SUCCEEDED(hr)) {
        m_dwOvlError = 0;
        m_window.CompleteConnect();
        SendNotifyWindow(pReceivePin, m_window.GetWindowHWND());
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

    // Update reported video dimensions if the decoder's crop differs
    {
        LONG cw = fi.rcCrop.right - fi.rcCrop.left;
        LONG ch = fi.rcCrop.bottom - fi.rcCrop.top;
        if (cw > 0 && ch > 0 &&
            (cw != m_vih.bmiHeader.biWidth || ch != m_vih.bmiHeader.biHeight)) {
            EnterCriticalSection(&m_csOvl);
            m_vih.bmiHeader.biWidth = cw;
            m_vih.bmiHeader.biHeight = ch;
            LeaveCriticalSection(&m_csOvl);
            NotifyEvent(EC_VIDEO_SIZE_CHANGED, MAKELPARAM(cw, ch), 0);
        }
    }

    ComputeRectsForWindow(&fi, &rcSrc, &rcDst, &fVis);

    EnterCriticalSection(&m_csOvl);
    fFirstOverlay = !m_fOvlCreated;
    if (!EnsureOverlayLocked(&fi)) {
        LeaveCriticalSection(&m_csOvl);
        return S_OK;
    }
    m_lastFrame = fi;
    m_fHaveFrame = TRUE;
    ApplyOverlayShowLocked(&rcSrc, &rcDst, fVis, FALSE);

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
