//
// raspinfocpl.cpp - control panel applet "Raspberry Pi Info" (raspinfocpl.cpl)
//
// No dialog of its own: double-clicking the icon starts \Windows\raspinfo.exe
// (src\apps\raspinfo), which brings an already open window to the front.
// See docs\raspinfo.md.
//
#include <windows.h>
#include <cpl.h>
#include "resource.h"

#define RASPINFO_EXE    L"\\Windows\\raspinfo.exe"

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

extern "C" LONG CALLBACK CPlApplet(HWND hwndCPL, UINT uMsg, LPARAM lParam1, LPARAM lParam2)
{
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
        pInfo->lData = IDI_RASPINFOCPL;
        pInfo->hIcon = LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_RASPINFOCPL));
        LoadString(g_hInst, IDS_NAME, pInfo->szName, sizeof(pInfo->szName) / sizeof(WCHAR));
        LoadString(g_hInst, IDS_INFO, pInfo->szInfo, sizeof(pInfo->szInfo) / sizeof(WCHAR));
        return 0;
    }

    case CPL_DBLCLK: {
        PROCESS_INFORMATION pi;

        if (CreateProcess(RASPINFO_EXE, NULL, NULL, NULL, FALSE, 0, NULL, NULL, NULL, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            WCHAR szTitle[48], szText[96];
            LoadString(g_hInst, IDS_NAME, szTitle, sizeof(szTitle) / sizeof(szTitle[0]));
            LoadString(g_hInst, IDS_NOEXE, szText, sizeof(szText) / sizeof(szText[0]));
            MessageBox(hwndCPL, szText, szTitle, MB_OK | MB_ICONEXCLAMATION);
        }
        return 0;
    }

    default:                                // CPL_STOP, CPL_EXIT
        return 0;
    }
}
