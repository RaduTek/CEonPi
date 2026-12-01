//
// vcaudiocpl.cpp - control panel applet "VideoCore Audio" (vcaudiocpl.cpl)
//
// One dialog with three radio buttons: Auto, Analog, HDMI. OK in the title
// bar writes HKLM\Drivers\BuiltIn\VcAudio\Destination (0 auto, 1 analog
// jack, 2 HDMI) and flushes the registry; X cancels. The driver
// (src\drivers\vcaudio) reads Destination at every sound start, so the
// change applies from the next sound. See docs\vcaudio.md.
//
#include <windows.h>
#include <cpl.h>
#include "resource.h"

#define VCAUDIO_KEY     L"Drivers\\BuiltIn\\VcAudio"
#define VCAUDIO_DEST    L"Destination"
#define DEST_AUTO       0
#define DEST_ANALOG     1
#define DEST_HDMI       2

static HINSTANCE g_hInst;

extern "C" BOOL WINAPI DllEntry(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (dwReason == DLL_PROCESS_ATTACH) {
        g_hInst = (HINSTANCE)hInstDll;
        DisableThreadLibraryCalls((HMODULE)hInstDll);
    }
    return TRUE;
}

// FALSE if the driver's key does not exist (driver not in the image)
static BOOL ReadDest(DWORD *pdwDest)
{
    HKEY hKey;
    DWORD dwValue, dwType, cb = sizeof(dwValue);

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, VCAUDIO_KEY, 0, 0, &hKey) != ERROR_SUCCESS)
        return FALSE;
    *pdwDest = DEST_AUTO;                   // the driver's default
    if (RegQueryValueEx(hKey, VCAUDIO_DEST, NULL, &dwType, (LPBYTE)&dwValue, &cb) ==
            ERROR_SUCCESS && dwType == REG_DWORD && dwValue <= DEST_HDMI)
        *pdwDest = dwValue;
    RegCloseKey(hKey);
    return TRUE;
}

static BOOL WriteDest(DWORD dwDest)
{
    HKEY hKey;
    LONG lRet;

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, VCAUDIO_KEY, 0, 0, &hKey) != ERROR_SUCCESS)
        return FALSE;
    lRet = RegSetValueEx(hKey, VCAUDIO_DEST, 0, REG_DWORD, (const BYTE *)&dwDest,
                         sizeof(dwDest));
    RegCloseKey(hKey);
    // Persist it now (hive-based registry, e.g. on the SD card)
    RegFlushKey(HKEY_LOCAL_MACHINE);
    return lRet == ERROR_SUCCESS;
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
    DWORD dwDest;

    switch (uMsg) {
    case WM_INITDIALOG:
        dwDest = (DWORD)lParam;
        CheckRadioButton(hDlg, IDC_AUTO, IDC_HDMI, IDC_AUTO + dwDest);
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDOK:                          // OK in the title bar: apply
            dwDest = IsDlgButtonChecked(hDlg, IDC_HDMI) ? DEST_HDMI :
                     IsDlgButtonChecked(hDlg, IDC_ANALOG) ? DEST_ANALOG : DEST_AUTO;
            if (!WriteDest(dwDest))
                Message(hDlg, IDS_SAVEFAILED);
            EndDialog(hDlg, IDOK);
            return TRUE;
        case IDCANCEL:                      // X: cancel
            EndDialog(hDlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

extern "C" LONG CALLBACK CPlApplet(HWND hwndCPL, UINT uMsg, LPARAM lParam1, LPARAM lParam2)
{
    DWORD dwDest;

    switch (uMsg) {
    case CPL_INIT:
        return 1;

    case CPL_GETCOUNT:
        return 1;

    case CPL_NEWINQUIRE: {
        NEWCPLINFO *pInfo = (NEWCPLINFO *)lParam2;
        (void)lParam1;
        if (pInfo == NULL)
            return 1;
        memset(pInfo, 0, sizeof(*pInfo));
        pInfo->dwSize = sizeof(NEWCPLINFO);
        pInfo->lData = IDI_VCAUDIOCPL;
        pInfo->hIcon = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_VCAUDIOCPL));
        LoadString(g_hInst, IDS_NAME, pInfo->szName, sizeof(pInfo->szName) / sizeof(WCHAR));
        LoadString(g_hInst, IDS_INFO, pInfo->szInfo, sizeof(pInfo->szInfo) / sizeof(WCHAR));
        return 0;
    }

    case CPL_DBLCLK:
        if (!ReadDest(&dwDest)) {
            Message(hwndCPL, IDS_NODRIVER);
            return 0;
        }
        DialogBoxParam(g_hInst, MAKEINTRESOURCE(IDD_VCAUDIO), hwndCPL, DlgProc,
                       (LPARAM)dwDest);
        return 0;

    default:                                // CPL_STOP, CPL_EXIT
        return 0;
    }
}
