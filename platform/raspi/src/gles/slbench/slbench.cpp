//
// CEonPi BSP: Silverlight for Windows Embedded animation test (slbench.exe)
//
//   slbench [-tiles n] [-seconds n]
//
// Shows n (24) translucent tiles with a gradient and text that move over a
// 1280x720 window, and prints how often a second the runtime updated the
// animation (one WM_TIMER each, at most about 47), the renderer that is in use
// and the CPU load of the system (100 % = one core). The software renderer
// draws at every update; with OpenGL ES a thread of its own draws, so the
// frames on the screen can be more than the updates.
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <xamlruntime.h>

typedef BOOL (WINAPI *PFN_INIT)(void);
typedef HRESULT (WINAPI *PFN_APP)(IXRApplication **ppApplication);

static WCHAR g_szXaml[64 * 1024];
static int g_cch;

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;
    wprintf(L"%s", sz);
    fflush(stdout);
    RETAILMSG(1, (L"slbench: %s", sz));
}

static void Add(LPCWSTR pszFormat, ...)
{
    va_list args;
    int n;

    va_start(args, pszFormat);
    n = _vsnwprintf(g_szXaml + g_cch, sizeof(g_szXaml) / sizeof(WCHAR) - 1 - g_cch, pszFormat, args);
    va_end(args);
    if (n > 0) g_cch += n;
}

static void Animation(LPCWSTR pszTarget, int i, LPCWSTR pszProperty, int nFrom, int nTo, int nMs)
{
    Add(L"<DoubleAnimation Storyboard.TargetName=\"%s%d\" Storyboard.TargetProperty=\"%s\" "
        L"From=\"%d\" To=\"%d\" Duration=\"0:0:%d.%03d\" AutoReverse=\"True\" "
        L"RepeatBehavior=\"Forever\"/>", pszTarget, i, pszProperty, nFrom, nTo, nMs / 1000, nMs % 1000);
}

static void BuildXaml(int nTiles)
{
    int i;

    Add(L"<Canvas xmlns=\"http://schemas.microsoft.com/winfx/2006/xaml/presentation\" "
        L"xmlns:x=\"http://schemas.microsoft.com/winfx/2006/xaml\" "
        L"Width=\"1280\" Height=\"720\" Background=\"#FF102040\">"
        L"<Canvas.Triggers><EventTrigger RoutedEvent=\"Canvas.Loaded\"><BeginStoryboard><Storyboard>");
    for (i = 0; i < nTiles; i++) {
        Animation(L"t", i, L"X", 0, 1000, 2500 + i * 170);
        Animation(L"t", i, L"Y", 0, 540, 1900 + i * 230);
    }
    Add(L"</Storyboard></BeginStoryboard></EventTrigger></Canvas.Triggers>");
    for (i = 0; i < nTiles; i++) {
        Add(L"<Canvas Width=\"260\" Height=\"160\" Opacity=\"0.8\" CacheMode=\"BitmapCache\">"
            L"<Canvas.RenderTransform><TranslateTransform x:Name=\"t%d\"/></Canvas.RenderTransform>"
            L"<Rectangle Width=\"260\" Height=\"160\" RadiusX=\"16\" RadiusY=\"16\"><Rectangle.Fill>"
            L"<LinearGradientBrush><GradientStop Offset=\"0\" Color=\"#FF%02X%02XFF\"/>"
            L"<GradientStop Offset=\"1\" Color=\"#FF103050\"/></LinearGradientBrush>"
            L"</Rectangle.Fill></Rectangle>"
            L"<TextBlock Canvas.Left=\"20\" Canvas.Top=\"50\" FontSize=\"36\" Foreground=\"White\" "
            L"Text=\"Tile %d\"/></Canvas>",
            i, i * 37 % 256, i * 91 % 256, i + 1);
    }
    Add(L"</Canvas>");
}

static DWORD IdleMs(void)
{
    DWORD i, dw, dwSum = 0;

    for (i = 1; i <= CeGetTotalProcessors(); i++) if (CeGetIdleTimeEx(i, &dw)) dwSum += dw;
    return dwSum;
}

int wmain(int argc, WCHAR *argv[])
{
    int i, nTiles = 24, nSeconds = 6;
    HMODULE hRuntime;
    PFN_INIT pfnInit;
    PFN_APP pfnApp;
    IXRApplication *pApp = NULL;
    IXRVisualHost *pHost = NULL;
    XRXamlSource source;
    XRWindowCreateParams params;
    DWORD dwStart, dwIdle = 0, dwMs;
    BOOL fMeasuring = FALSE;
    HRESULT hr;
    int nFrames = 0;
    MSG msg;

    for (i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-tiles") == 0 && i + 1 < argc) nTiles = _wtoi(argv[++i]);
        else if (wcscmp(argv[i], L"-seconds") == 0 && i + 1 < argc) nSeconds = _wtoi(argv[++i]);
        else {
            wprintf(L"usage: slbench [-tiles n] [-seconds n]\r\n");
            return 2;
        }
    }
    if (nTiles < 1 || nTiles > 50) nTiles = 24;

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    hRuntime = LoadLibrary(L"xamlruntime.dll");
    if (hRuntime == NULL) {
        Log(L"xamlruntime.dll: error %u (is Silverlight in the image?)\r\n", GetLastError());
        return 1;
    }
    pfnInit = (PFN_INIT)GetProcAddress(hRuntime, L"XamlRuntimeInitialize");
    pfnApp = (PFN_APP)GetProcAddress(hRuntime, L"GetXRApplicationInstance");
    if (pfnInit == NULL || pfnApp == NULL || !pfnInit() || FAILED(hr = pfnApp(&pApp))) {
        Log(L"starting the runtime failed (error %u)\r\n", GetLastError());
        return 1;
    }

    BuildXaml(nTiles);
    source.SetString(g_szXaml);
    memset(&params, 0, sizeof(params));
    params.Style = WS_POPUP;
    params.pTitle = L"slbench";
    params.Left = 100;
    params.Top = 100;
    params.Width = 1280;
    params.Height = 720;
    hr = pApp->CreateHostFromXaml(&source, &params, &pHost);
    if (FAILED(hr) || pHost == NULL || FAILED(hr = pHost->ShowWindow())) {
        Log(L"creating the window failed (0x%08x)\r\n", hr);
        return 1;
    }

    dwStart = GetTickCount();
    for (;;) {
        // The runtime may always have the next message ready, so take one
        // at a time and look at the clock
        if (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_TIMER) nFrames++;
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        } else {
            MsgWaitForMultipleObjects(0, NULL, FALSE, 100, QS_ALLINPUT);
        }
        dwMs = GetTickCount() - dwStart;
        if (!fMeasuring && dwMs >= 1000) {
            fMeasuring = TRUE;
            nFrames = 0;
            dwIdle = IdleMs();
            dwStart = GetTickCount();
        } else if (fMeasuring && dwMs >= (DWORD)nSeconds * 1000) {
            break;
        }
    }
    dwIdle = IdleMs() - dwIdle;
    Log(L"%d tiles, %s: %d updates/s, CPU load %d %%\r\n", nTiles,
        GetModuleHandle(L"libEGL.dll") != NULL ? L"OpenGL ES" :
        GetModuleHandle(L"xamlrenderplugin.dll") != NULL ? L"other renderer" : L"software",
        nFrames * 1000 / (int)dwMs,
        (int)(100 * CeGetTotalProcessors()) - (int)(dwIdle * 100 / dwMs));
    pHost->DestroyWindow();
    pHost->Release();
    pApp->Release();
    return 0;
}
