//
// irtest.cpp - consumer IR receiver test (src\apps\irtest, irtest.exe)
//
// Shows every frame cir.dll (CIR1:) builds from the IR receiver: the frame
// number, the decoded protocol, scancode, address, command, toggle and
// repeat flags, and the space before it. Frames that were not decoded also
// show their mark (+) / space (-) durations in microseconds; "irtest /raw"
// shows them for every frame. Read with IOCTL_CIR_GET_FRAME
// (src\sharedinc\cirapi.h) on a worker thread; the window is a read-only edit
// control that keeps the most recent frames.
//
// Optional image component: BSP_IRTEST=1 (catalog item "IR receiver test
// (irtest.exe)"); needs the receiver driver (BSP_CIR).
//

#include <windows.h>
#include <cirapi.h>

#define IRTEST_CLASS        TEXT("RaspiIrTest")
#define IRTEST_TITLE        TEXT("IR receiver test")
#define WM_APP_TEXT         (WM_APP + 1)
#define IDC_TEXT            100

#define GET_TIMEOUT_MS      500
#define TEXT_TRIM_CHARS     24000       // keep the edit control below this
#define DURATIONS_PER_LINE  10
#define FORMAT_CHARS        (CIR_MAX_DURATIONS * 13 + 512)

static HWND g_hWnd;
static HWND g_hEdit;
static volatile BOOL g_fQuit;
static BOOL g_fRaw;                     // "irtest /raw": durations of every frame
static HANDLE g_hThread;

// Hands a LocalAlloc'ed string to the window (which frees it)
static void PostText(LPWSTR psz)
{
    if (psz == NULL) return;
    if (g_fQuit || !PostMessage(g_hWnd, WM_APP_TEXT, 0, (LPARAM)psz))
        LocalFree(psz);
}

static void PostStatic(LPCWSTR psz)
{
    LPWSTR p = (LPWSTR)LocalAlloc(LMEM_FIXED, (wcslen(psz) + 1) * sizeof(WCHAR));
    if (p == NULL) return;
    wcscpy(p, psz);
    PostText(p);
}

static LPWSTR FormatFrame(const CIR_FRAME *pf, DWORD dwSkipped)
{
    LPWSTR p = (LPWSTR)LocalAlloc(LMEM_FIXED, FORMAT_CHARS * sizeof(WCHAR));
    int pos = 0;
    DWORD i;

    if (p == NULL) return NULL;
    if (dwSkipped != 0)
        pos += wsprintf(p + pos, L"(%u frames skipped)\r\n", dwSkipped);
    pos += wsprintf(p + pos, L"#%u  ", pf->dwSeq);
    if (pf->dwProtocol != CIR_PROTO_NONE)
    {
        pos += wsprintf(p + pos, L"%s  0x%08X  addr 0x%X  cmd 0x%02X%s%s  gap ",
                        CirProtocolName(pf->dwProtocol), pf->dwScancode, pf->dwAddress,
                        pf->dwCommand,
                        (pf->dwFlags & CIR_FLAG_TOGGLE) ? L"  toggle" : L"",
                        (pf->dwFlags & CIR_FLAG_REPEAT) ? L"  repeat" : L"");
    }
    else
    {
        pos += wsprintf(p + pos, L"not decoded  %u durations  gap ", pf->nDurations);
    }
    if (pf->dwGapUs == 0xFFFFFFFF)
        pos += wsprintf(p + pos, L"long");
    else
        pos += wsprintf(p + pos, L"%u us", pf->dwGapUs);
    if (pf->dwGlitches != 0)
        pos += wsprintf(p + pos, L"  glitches %u", pf->dwGlitches);
    if (pf->dwTruncated != 0)
        pos += wsprintf(p + pos, L"  truncated %u", pf->dwTruncated);
    if (pf->dwOverruns != 0)
        pos += wsprintf(p + pos, L"  overruns %u", pf->dwOverruns);
    pos += wsprintf(p + pos, L"\r\n");

    // Durations: always with /raw, else only for frames that were not decoded
    // and are not noise (a single spike)
    if (!g_fRaw && (pf->dwProtocol != CIR_PROTO_NONE || pf->nDurations < 4))
        return p;

    for (i = 0; i < pf->nDurations; i++)
    {
        pos += wsprintf(p + pos, L" %c%u", (i & 1) ? L'-' : L'+', pf->adwDurUs[i]);
        if ((i % DURATIONS_PER_LINE) == DURATIONS_PER_LINE - 1 || i == pf->nDurations - 1)
            pos += wsprintf(p + pos, L"\r\n");
    }
    wsprintf(p + pos, L"\r\n");
    return p;
}

static DWORD WINAPI ReaderThread(LPVOID pv)
{
    HANDLE hDev;
    CIR_GET_FRAME_IN in;
    CIR_FRAME *pFrame;
    DWORD cb, dwSkipped;

    (void)pv;
    pFrame = (CIR_FRAME *)LocalAlloc(LMEM_FIXED, sizeof(CIR_FRAME));
    if (pFrame == NULL)
    {
        PostStatic(L"Out of memory.\r\n");
        return 1;
    }

    hDev = CreateFile(CIR_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                      OPEN_EXISTING, 0, NULL);
    if (hDev == INVALID_HANDLE_VALUE)
    {
        WCHAR sz[128];
        wsprintf(sz, L"Cannot open %s (error %u). Is cir.dll loaded (BSP_CIR)?\r\n",
                 CIR_DEVICE_NAME, GetLastError());
        PostStatic(sz);
        LocalFree(pFrame);
        return 1;
    }
    PostStatic(L"Waiting for IR frames: point a remote at the receiver and "
               L"press a button.\r\n+ = mark (IR on), - = space, in us.\r\n\r\n");

    in.dwLastSeq = 0;
    while (!g_fQuit)
    {
        in.dwTimeoutMs = GET_TIMEOUT_MS;
        cb = 0;
        if (!DeviceIoControl(hDev, IOCTL_CIR_GET_FRAME, &in, sizeof(in), pFrame,
                             sizeof(CIR_FRAME), &cb, NULL))
        {
            if (GetLastError() == ERROR_TIMEOUT)
                continue;
            WCHAR sz[96];
            wsprintf(sz, L"IOCTL_CIR_GET_FRAME failed (error %u).\r\n", GetLastError());
            PostStatic(sz);
            break;
        }
        dwSkipped = (in.dwLastSeq != 0) ? pFrame->dwSeq - in.dwLastSeq - 1 : 0;
        in.dwLastSeq = pFrame->dwSeq;
        PostText(FormatFrame(pFrame, dwSkipped));
    }

    CloseHandle(hDev);
    LocalFree(pFrame);
    return 0;
}

static void AppendText(LPCWSTR psz)
{
    int cch = GetWindowTextLength(g_hEdit);

    if (cch > TEXT_TRIM_CHARS)
    {
        // Drop the older half
        SendMessage(g_hEdit, EM_SETSEL, 0, cch / 2);
        SendMessage(g_hEdit, EM_REPLACESEL, FALSE, (LPARAM)L"");
        cch = GetWindowTextLength(g_hEdit);
    }
    SendMessage(g_hEdit, EM_SETSEL, cch, cch);
    SendMessage(g_hEdit, EM_REPLACESEL, FALSE, (LPARAM)psz);
    SendMessage(g_hEdit, EM_SCROLLCARET, 0, 0);
}

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
        g_hEdit = CreateWindow(TEXT("edit"), NULL,
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                               ES_READONLY | ES_AUTOVSCROLL,
                               0, 0, 0, 0, hWnd, (HMENU)IDC_TEXT,
                               ((LPCREATESTRUCT)lParam)->hInstance, NULL);
        if (g_hEdit == NULL)
            return -1;
        SendMessage(g_hEdit, EM_LIMITTEXT, 0, 0);
        return 0;

    case WM_SIZE:
        MoveWindow(g_hEdit, 0, 0, LOWORD(lParam), HIWORD(lParam), TRUE);
        return 0;

    case WM_SETFOCUS:
        SetFocus(g_hEdit);
        return 0;

    case WM_APP_TEXT:
        AppendText((LPCWSTR)lParam);
        LocalFree((HLOCAL)lParam);
        return 0;

    case WM_DESTROY:
        g_fQuit = TRUE;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(hWnd, msg, wParam, lParam);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR pszCmdLine, int nCmdShow)
{
    WNDCLASS wc = {0};
    MSG msg;
    RECT rcWork;
    HWND hWnd;
    int cx, cy;

    // One instance only: bring the existing window to the front.
    hWnd = FindWindow(IRTEST_CLASS, NULL);
    if (hWnd)
    {
        SetForegroundWindow(hWnd);
        return 0;
    }

    g_fRaw = (pszCmdLine != NULL && wcsstr(pszCmdLine, L"raw") != NULL);

    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = IRTEST_CLASS;
    if (!RegisterClass(&wc))
        return 1;

    if (!SystemParametersInfo(SPI_GETWORKAREA, 0, &rcWork, 0))
    {
        rcWork.left = 0;
        rcWork.top = 0;
        rcWork.right = GetSystemMetrics(SM_CXSCREEN);
        rcWork.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    cx = (rcWork.right - rcWork.left) * 3 / 4;
    cy = (rcWork.bottom - rcWork.top) * 3 / 4;

    g_hWnd = CreateWindowEx(0, IRTEST_CLASS, IRTEST_TITLE,
                            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                            rcWork.left + (rcWork.right - rcWork.left - cx) / 2,
                            rcWork.top + (rcWork.bottom - rcWork.top - cy) / 2,
                            cx, cy, NULL, NULL, hInstance, NULL);
    if (!g_hWnd)
        return 1;
    ShowWindow(g_hWnd, nCmdShow);
    UpdateWindow(g_hWnd);

    g_hThread = CreateThread(NULL, 0, ReaderThread, NULL, 0, NULL);

    while (GetMessage(&msg, NULL, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // The reader returns within GET_TIMEOUT_MS of g_fQuit
    if (g_hThread != NULL)
    {
        WaitForSingleObject(g_hThread, GET_TIMEOUT_MS * 2);
        CloseHandle(g_hThread);
    }
    return (int)msg.wParam;
}
