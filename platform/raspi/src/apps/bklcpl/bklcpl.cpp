//
// bklcpl.cpp - control panel applet "Brightness" (bklcpl.cpl)
//
// One dialog with a slider for the display backlight. Moving the slider
// writes HKCU\ControlPanel\Backlight\Brightness (1..255) and sends
// IOCTL_BKL_FORCE_UPDATE to the backlight driver (BKL1:, src\drivers\dsibkl),
// so the change shows at once. OK in the title bar keeps it (and flushes the
// registry); X puts the old level back. See docs\dsidisplay.md.
//
#include <windows.h>
#include <commctrl.h>
#include <cpl.h>
#include <backlight.h>
#include "resource.h"

#define BKL_DEVICE      L"BKL1:"
#define BKL_KEY         L"ControlPanel\\Backlight"
#define BKL_VALUE       L"Brightness"
#define LEVEL_MIN       10              // the slider never goes fully dark
#define LEVEL_MAX       255

static HINSTANCE g_hInst;
static DWORD g_dwOldLevel;

extern "C" BOOL WINAPI DllEntry(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (dwReason == DLL_PROCESS_ATTACH) {
        g_hInst = (HINSTANCE)hInstDll;
        DisableThreadLibraryCalls((HMODULE)hInstDll);
    }
    return TRUE;
}

static DWORD ReadLevel(void)
{
    HKEY hKey;
    DWORD dwValue = LEVEL_MAX, dwType, cb = sizeof(dwValue);

    if (RegOpenKeyEx(HKEY_CURRENT_USER, BKL_KEY, 0, 0, &hKey) == ERROR_SUCCESS) {
        if ((RegQueryValueEx(hKey, BKL_VALUE, NULL, &dwType, (LPBYTE)&dwValue, &cb) !=
                ERROR_SUCCESS) || (dwType != REG_DWORD))
            dwValue = LEVEL_MAX;
        RegCloseKey(hKey);
    }
    if (dwValue < LEVEL_MIN)
        dwValue = LEVEL_MIN;
    if (dwValue > LEVEL_MAX)
        dwValue = LEVEL_MAX;
    return dwValue;
}

static BOOL WriteLevel(DWORD dwLevel, BOOL fFlush)
{
    HKEY hKey;
    DWORD dwDisp;
    LONG lRet;

    if (RegCreateKeyEx(HKEY_CURRENT_USER, BKL_KEY, 0, NULL, 0, 0, NULL, &hKey, &dwDisp) !=
            ERROR_SUCCESS)
        return FALSE;
    lRet = RegSetValueEx(hKey, BKL_VALUE, 0, REG_DWORD, (const BYTE *)&dwLevel, sizeof(dwLevel));
    RegCloseKey(hKey);
    // Persist it now (hive-based registry, e.g. on the SD card)
    if (fFlush)
        RegFlushKey(HKEY_CURRENT_USER);
    return lRet == ERROR_SUCCESS;
}

static HANDLE OpenBacklight(void)
{
    return CreateFile(BKL_DEVICE, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                      NULL, OPEN_EXISTING, 0, NULL);
}

// Write the level and make the driver apply it
static void ApplyLevel(DWORD dwLevel)
{
    HANDLE hBkl;
    DWORD cb;

    WriteLevel(dwLevel, FALSE);
    hBkl = OpenBacklight();
    if (hBkl != INVALID_HANDLE_VALUE) {
        DeviceIoControl(hBkl, IOCTL_BKL_FORCE_UPDATE, NULL, 0, NULL, 0, &cb, NULL);
        CloseHandle(hBkl);
    }
}

static void ShowPercent(HWND hDlg, DWORD dwLevel)
{
    WCHAR sz[16];
    wsprintf(sz, L"%u%%", (dwLevel * 100 + LEVEL_MAX / 2) / LEVEL_MAX);
    SetDlgItemText(hDlg, IDC_PERCENT, sz);
}

static void Message(HWND hwnd, UINT idText)
{
    WCHAR szTitle[32], szText[128];
    LoadString(g_hInst, IDS_NAME, szTitle, sizeof(szTitle) / sizeof(szTitle[0]));
    LoadString(g_hInst, idText, szText, sizeof(szText) / sizeof(szText[0]));
    MessageBox(hwnd, szText, szTitle, MB_OK | MB_ICONEXCLAMATION);
}

static BOOL CALLBACK DlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    HWND hSlider;
    DWORD dwLevel;

    switch (uMsg) {
    case WM_INITDIALOG:
        hSlider = GetDlgItem(hDlg, IDC_SLIDER);
        SendMessage(hSlider, TBM_SETRANGE, FALSE, MAKELONG(LEVEL_MIN, LEVEL_MAX));
        SendMessage(hSlider, TBM_SETPAGESIZE, 0, 25);
        SendMessage(hSlider, TBM_SETLINESIZE, 0, 5);
        SendMessage(hSlider, TBM_SETPOS, TRUE, (LPARAM)g_dwOldLevel);
        ShowPercent(hDlg, g_dwOldLevel);
        return TRUE;

    case WM_HSCROLL:
        dwLevel = (DWORD)SendMessage(GetDlgItem(hDlg, IDC_SLIDER), TBM_GETPOS, 0, 0);
        ShowPercent(hDlg, dwLevel);
        ApplyLevel(dwLevel);
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDOK:                          // OK in the title bar: keep
            dwLevel = (DWORD)SendMessage(GetDlgItem(hDlg, IDC_SLIDER), TBM_GETPOS, 0, 0);
            if (!WriteLevel(dwLevel, TRUE))
                Message(hDlg, IDS_SAVEFAILED);
            EndDialog(hDlg, IDOK);
            return TRUE;
        case IDCANCEL:                      // X: put the old level back
            ApplyLevel(g_dwOldLevel);
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    (void)lParam;
    return FALSE;
}

extern "C" LONG CALLBACK CPlApplet(HWND hwndCPL, UINT uMsg, LPARAM lParam1, LPARAM lParam2)
{
    HANDLE hBkl;

    switch (uMsg) {
    case CPL_INIT: {
        INITCOMMONCONTROLSEX icc;
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_BAR_CLASSES;
        InitCommonControlsEx(&icc);
        return 1;
    }

    case CPL_GETCOUNT:
        return 1;

    case CPL_NEWINQUIRE: {
        NEWCPLINFO *pInfo = (NEWCPLINFO *)lParam2;
        (void)lParam1;
        if (pInfo == NULL)
            return 1;
        memset(pInfo, 0, sizeof(*pInfo));
        pInfo->dwSize = sizeof(NEWCPLINFO);
        pInfo->lData = IDI_BKLCPL;
        pInfo->hIcon = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_BKLCPL));
        LoadString(g_hInst, IDS_NAME, pInfo->szName, sizeof(pInfo->szName) / sizeof(WCHAR));
        LoadString(g_hInst, IDS_INFO, pInfo->szInfo, sizeof(pInfo->szInfo) / sizeof(WCHAR));
        return 0;
    }

    case CPL_DBLCLK:
        hBkl = OpenBacklight();
        if (hBkl == INVALID_HANDLE_VALUE) {
            Message(hwndCPL, IDS_NODRIVER);
            return 0;
        }
        CloseHandle(hBkl);
        g_dwOldLevel = ReadLevel();
        DialogBoxParam(g_hInst, MAKEINTRESOURCE(IDD_BKL), hwndCPL, DlgProc, 0);
        return 0;

    default:                                // CPL_STOP, CPL_EXIT
        return 0;
    }
}
