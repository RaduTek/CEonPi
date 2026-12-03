//
// raspinfo.cpp - system information dialog (src\apps\raspinfo, raspinfo.exe)
//
// A tabbed dialog about the board:
//   Board:  model, SoC, CPU, frequency, serial number, revision, LAN MAC,
//           firmware version
//   Memory: total memory, GPU and CE (ARM) share, CE memory in use and
//           available (refreshed every second), uptime
//
// The board data comes from the VideoCore firmware through the OAL
// (IOCTL_HAL_MY_GET_BOARD_INFO, src\oal\oallib\ioctl.c). The firmware version
// string is "vcgencmd version": asked through the 'GCMD' service of vchiq.dll
// (VCQ1:) when the image has the VCHIQ driver, else the firmware build date
// from the property mailbox is shown. See docs\raspinfo.md.
//
#include <windows.h>
#include <commctrl.h>
#include <pkfuncs.h>
#include <image_cfg.h>
#include <vchiqapi.h>
#include <string.h>
#include "resource.h"

#define RASPINFO_CAPTION    L"Raspberry Pi System Information"
#define TIMER_REFRESH       1
#define NPAGES              2
#define GCMD_VERSION        1
#define GCMD_TIMEOUT_MS     2000
#define GCMD_MAX_REPLY      1024

static HINSTANCE g_hInst;
static HWND g_hDlg, g_hTab;
static HWND g_hPage[NPAGES];
static RASPI_BOARD_INFO g_bi;
static BOOL g_fBoardInfo;               // the IOCTL answered
static DWORD g_dwBoardErr;              // GetLastError() when it did not
static WCHAR g_szFirmware[400];

//---------------------------------------------------------------------------
// Board revision decoding
//
typedef struct {
    BYTE        bRev;
    const WCHAR *pszName;
} OLD_REV;

// Old style revision codes (bit 23 clear): all BCM2835
static const OLD_REV g_aOldRev[] = {
    { 0x02, L"Raspberry Pi 1 Model B Rev 1.0" },
    { 0x03, L"Raspberry Pi 1 Model B Rev 1.0" },
    { 0x04, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x05, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x06, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x07, L"Raspberry Pi 1 Model A" },
    { 0x08, L"Raspberry Pi 1 Model A" },
    { 0x09, L"Raspberry Pi 1 Model A" },
    { 0x0D, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x0E, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x0F, L"Raspberry Pi 1 Model B Rev 2.0" },
    { 0x10, L"Raspberry Pi 1 Model B+" },
    { 0x11, L"Raspberry Pi Compute Module 1" },
    { 0x12, L"Raspberry Pi 1 Model A+" },
    { 0x13, L"Raspberry Pi 1 Model B+" },
    { 0x14, L"Raspberry Pi Compute Module 1" },
    { 0x15, L"Raspberry Pi 1 Model A+" },
};

// New style revision codes (bit 23 set): type in bits 4-11
static const WCHAR *NewTypeName(DWORD dwType)
{
    switch (dwType) {
    case 0x00: return L"1 Model A";
    case 0x01: return L"1 Model B";
    case 0x02: return L"1 Model A+";
    case 0x03: return L"1 Model B+";
    case 0x04: return L"2 Model B";
    case 0x06: return L"Compute Module 1";
    case 0x08: return L"3 Model B";
    case 0x09: return L"Zero";
    case 0x0A: return L"Compute Module 3";
    case 0x0C: return L"Zero W";
    case 0x0D: return L"3 Model B+";
    case 0x0E: return L"3 Model A+";
    case 0x10: return L"Compute Module 3+";
    case 0x11: return L"4 Model B";
    case 0x12: return L"Zero 2 W";
    case 0x13: return L"400";
    case 0x14: return L"Compute Module 4";
    case 0x15: return L"Compute Module 4S";
    case 0x17: return L"5";
    }
    return NULL;
}

// Processor in bits 12-15: SoC name and the ARM core
static BOOL NewProcessor(DWORD dwProc, const WCHAR **ppszSoc, const WCHAR **ppszCore)
{
    switch (dwProc) {
    case 0: *ppszSoc = L"BCM2835"; *ppszCore = L"ARM1176JZF-S"; return TRUE;
    case 1: *ppszSoc = L"BCM2836"; *ppszCore = L"Cortex-A7"; return TRUE;
    case 2: *ppszSoc = L"BCM2837"; *ppszCore = L"Cortex-A53"; return TRUE;
    case 3: *ppszSoc = L"BCM2711"; *ppszCore = L"Cortex-A72"; return TRUE;
    case 4: *ppszSoc = L"BCM2712"; *ppszCore = L"Cortex-A76"; return TRUE;
    }
    return FALSE;
}

// Does the board have a built-in LAN port? 1 yes, 0 no, -1 unknown revision.
// (The firmware reports a MAC for every board, the Wi-Fi one on a Zero W.)
static int BoardHasLan(DWORD dwRev)
{
    dwRev &= 0x00FFFFFF;
    if (dwRev & 0x00800000) {                   // new style: by type
        switch ((dwRev >> 4) & 0xFF) {
        case 0x01: case 0x03: case 0x04: case 0x08: case 0x0D:     // B, B+, 2B, 3B, 3B+
        case 0x11: case 0x13: case 0x17:                           // 4B, 400, 5
            return 1;
        case 0x00: case 0x02: case 0x06: case 0x09: case 0x0A:     // A, A+, CM1, Zero, CM3
        case 0x0C: case 0x0E: case 0x10: case 0x12: case 0x14: case 0x15:
            return 0;                           // Zero W, 3A+, CM3+, Zero 2 W, CM4, CM4S
        }
        return -1;
    }
    switch (dwRev) {
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:         // B
    case 0x0D: case 0x0E: case 0x0F: case 0x10: case 0x13:         // B, B+
        return 1;
    case 0x07: case 0x08: case 0x09: case 0x11: case 0x12:         // A, CM1, A+
    case 0x14: case 0x15:
        return 0;
    }
    return -1;
}

// Fills the model and SoC texts from the revision code (or "Unknown")
static void DecodeBoard(DWORD dwRev, WCHAR *pszModel, WCHAR *pszSoc, const WCHAR **ppszCore)
{
    const WCHAR *pszType, *pszSoc2, *pszCore;
    int i;

    *ppszCore = NULL;
    dwRev &= 0x00FFFFFF;                        // bit 24: warranty (overvoltage)
    if (dwRev & 0x00800000) {                   // new style
        pszType = NewTypeName((dwRev >> 4) & 0xFF);
        if (pszType != NULL)
            wsprintf(pszModel, L"Raspberry Pi %s Rev 1.%u", pszType, dwRev & 0xF);
        else
            wsprintf(pszModel, L"Unknown board (revision 0x%06X)", dwRev);
        if (NewProcessor((dwRev >> 12) & 0xF, &pszSoc2, &pszCore)) {
            wcscpy(pszSoc, pszSoc2);
            *ppszCore = pszCore;
        } else {
            wcscpy(pszSoc, L"Unknown");
        }
        return;
    }
    for (i = 0; i < sizeof(g_aOldRev) / sizeof(g_aOldRev[0]); i++) {
        if (g_aOldRev[i].bRev == dwRev) {
            wcscpy(pszModel, g_aOldRev[i].pszName);
            wcscpy(pszSoc, L"BCM2835");
            *ppszCore = L"ARM1176JZF-S";
            return;
        }
    }
    wsprintf(pszModel, L"Unknown board (revision 0x%06X)", dwRev);
    wcscpy(pszSoc, L"Unknown");
}

//---------------------------------------------------------------------------
// Texts
//
static void SetText(HWND hPage, int idCtl, const WCHAR *psz)
{
    WCHAR szOld[420];

    // do not repaint (flicker) when nothing changed
    szOld[0] = L'\0';
    GetDlgItemText(hPage, idCtl, szOld, sizeof(szOld) / sizeof(szOld[0]));
    if (wcscmp(szOld, psz) != 0)
        SetDlgItemText(hPage, idCtl, psz);
}

// Size in bytes as "123.4 MB"
static void FormatMB(WCHAR *psz, DWORD dwBytes)
{
    wsprintf(psz, L"%u.%u MB", dwBytes >> 20, (((dwBytes & 0xFFFFF) >> 10) * 10) >> 10);
}

// Seconds since 1970 as "YYYY-MM-DD HH:MM:SS UTC"
static void FormatUnixTime(WCHAR *psz, DWORD dwTime)
{
    DWORD dwDays = dwTime / 86400, dwSec = dwTime % 86400;
    long z = (long)dwDays + 719468, era, doe, yoe, y, doy, mp, d, m;

    era = z / 146097;                           // z is positive here
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    wsprintf(psz, L"%04d-%02d-%02d %02u:%02u:%02u UTC", (int)y, (int)m, (int)d,
             dwSec / 3600, (dwSec / 60) % 60, dwSec % 60);
}

//---------------------------------------------------------------------------
// Firmware version: "vcgencmd version" through the 'GCMD' service
//
static BOOL Gencmd(HANDLE hDev, DWORD hService, const char *pszCmd, char *pszOut, DWORD cchOut)
{
    BYTE msg[sizeof(VCHIQ_MSG_SEND_HDR) + 64];
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)msg;
    VCHIQ_MSG_RECV_IN rin;
    BYTE reply[GCMD_MAX_REPLY];
    DWORD cbCmd = strlen(pszCmd) + 1, cb = 0, cbText;
    int nError;

    pszOut[0] = '\0';
    pHdr->hService = hService;
    pHdr->cbData = cbCmd;
    memcpy(msg + sizeof(*pHdr), pszCmd, cbCmd);
    if (!DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_SEND, msg, sizeof(*pHdr) + cbCmd, NULL, 0,
                         &cb, NULL))
        return FALSE;
    rin.hService = hService;
    rin.dwTimeoutMs = GCMD_TIMEOUT_MS;
    cb = 0;
    if (!DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_RECV, &rin, sizeof(rin), reply,
                         sizeof(reply) - 1, &cb, NULL) || cb <= sizeof(int))
        return FALSE;
    memcpy(&nError, reply, sizeof(int));
    if (nError != 0)
        return FALSE;
    cbText = cb - sizeof(int);
    if (cbText > cchOut - 1) cbText = cchOut - 1;
    memcpy(pszOut, reply + sizeof(int), cbText);
    pszOut[cbText] = '\0';
    return TRUE;
}

// Fills g_szFirmware with the version lines (the Copyright line left out).
// FALSE if there is no VCHIQ driver or the firmware did not answer.
static BOOL QueryFirmwareVersion(void)
{
    VCHIQ_SERVICE_OPEN_IN in;
    HANDLE hDev;
    DWORD hService = 0, cb = 0;
    char szRaw[GCMD_MAX_REPLY], szText[GCMD_MAX_REPLY];
    char *p, *pEnd;
    DWORD n = 0;
    BOOL fOk = FALSE;

    hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hDev == INVALID_HANDLE_VALUE)
        return FALSE;
    memset(&in, 0, sizeof(in));
    in.dwFourCC = VCHIQ_FOURCC('G', 'C', 'M', 'D');
    in.wVersion = GCMD_VERSION;
    in.wVersionMin = GCMD_VERSION;
    if (DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &hService,
                        sizeof(hService), &cb, NULL)) {
        fOk = Gencmd(hDev, hService, "version", szRaw, sizeof(szRaw));
        DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_CLOSE, &hService, sizeof(hService),
                        NULL, 0, &cb, NULL);
    }
    CloseHandle(hDev);
    if (!fOk)
        return FALSE;

    // line by line, as "\r\n" separated text without the Copyright line
    szText[0] = '\0';
    for (p = szRaw; *p != '\0'; p = pEnd) {
        char *pNext;
        DWORD len;

        pEnd = strchr(p, '\n');
        pNext = (pEnd != NULL) ? pEnd + 1 : p + strlen(p);
        len = (DWORD)((pEnd != NULL ? pEnd : p + strlen(p)) - p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) len--;
        if (len > 0 && strncmp(p, "Copyright", 9) != 0 && n + len + 3 < sizeof(szText)) {
            if (n > 0) { szText[n++] = '\r'; szText[n++] = '\n'; }
            memcpy(szText + n, p, len);
            n += len;
            szText[n] = '\0';
        }
        pEnd = pNext;
    }
    if (n == 0)
        return FALSE;
    MultiByteToWideChar(CP_ACP, 0, szText, -1, g_szFirmware,
                        sizeof(g_szFirmware) / sizeof(g_szFirmware[0]));
    return TRUE;
}

//---------------------------------------------------------------------------
// Page contents
//
static void FillBoardPage(HWND hPage)
{
    WCHAR szModel[80], szSoc[40], sz[200];
    const WCHAR *pszCore = NULL;
    PROCESSOR_INFO pi;
    DWORD cb = 0, dwValid = g_fBoardInfo ? g_bi.dwValid : 0;

    szModel[0] = L'\0';
    if (dwValid & RASPI_BI_REVISION) {
        DecodeBoard(g_bi.dwBoardRevision, szModel, szSoc, &pszCore);
    } else {
        if (g_fBoardInfo)
            wcscpy(szModel, L"Unknown");
        else    // 2 = raspinfok.dll not in the image, 50 = the OAL lacks the IOCTL
            wsprintf(szModel, L"Unavailable (IOCTL error %u)", g_dwBoardErr);
        wcscpy(szSoc, L"Unknown");
    }
    SetText(hPage, IDC_MODEL, szModel);
    SetText(hPage, IDC_SOC, szSoc);

    // The CPU core as the OS reports it (OAL IOCTL_PROCESSOR_INFORMATION)
    memset(&pi, 0, sizeof(pi));
    if (KernelIoControl(IOCTL_PROCESSOR_INFORMATION, NULL, 0, &pi, sizeof(pi), &cb) &&
        pi.szProcessCore[0] != L'\0')
        pszCore = pi.szProcessCore;
    SetText(hPage, IDC_CPU, pszCore != NULL ? pszCore : L"Unknown");

    if (dwValid & RASPI_BI_ARMCLOCK) {
        if (dwValid & RASPI_BI_ARMMAXCLOCK)
            wsprintf(sz, L"%u MHz (maximum %u MHz)", g_bi.dwArmClockHz / 1000000,
                     g_bi.dwArmMaxClockHz / 1000000);
        else
            wsprintf(sz, L"%u MHz", g_bi.dwArmClockHz / 1000000);
    } else {
        wcscpy(sz, L"Unknown");
    }
    SetText(hPage, IDC_FREQ, sz);

    if (dwValid & RASPI_BI_SERIAL) {
        // the high word is 0 on the BCM2835 boards: show only the low word then
        if (g_bi.dwSerialHigh != 0)
            wsprintf(sz, L"%08X%08X", g_bi.dwSerialHigh, g_bi.dwSerialLow);
        else
            wsprintf(sz, L"%08X", g_bi.dwSerialLow);
    } else
        wcscpy(sz, L"Unknown");
    SetText(hPage, IDC_SERIAL, sz);

    if (dwValid & RASPI_BI_REVISION)
        wsprintf(sz, L"0x%06X", g_bi.dwBoardRevision & 0x00FFFFFF);
    else
        wcscpy(sz, L"Unknown");
    SetText(hPage, IDC_REVISION, sz);

    if ((dwValid & RASPI_BI_REVISION) && BoardHasLan(g_bi.dwBoardRevision) == 0)
        wcscpy(sz, L"N/A");
    else if (dwValid & RASPI_BI_MAC)
        wsprintf(sz, L"%02X:%02X:%02X:%02X:%02X:%02X", g_bi.abMac[0], g_bi.abMac[1],
                 g_bi.abMac[2], g_bi.abMac[3], g_bi.abMac[4], g_bi.abMac[5]);
    else
        wcscpy(sz, L"Unknown");
    SetText(hPage, IDC_MAC, sz);

    if (g_szFirmware[0] != L'\0') {
        SetText(hPage, IDC_FIRMWARE, g_szFirmware);
    } else if (dwValid & RASPI_BI_FWVERSION) {
        FormatUnixTime(sz, g_bi.dwFwVersion);
        wcscpy(g_szFirmware, L"Built ");
        wcscat(g_szFirmware, sz);
        SetText(hPage, IDC_FIRMWARE, g_szFirmware);
    } else {
        SetText(hPage, IDC_FIRMWARE, L"Unknown");
    }
}

static void FillMemoryPage(HWND hPage)
{
    MEMORYSTATUS ms;
    WCHAR sz[80];
    DWORD dwValid = g_fBoardInfo ? g_bi.dwValid : 0, dwTick, dwSec;

    // The firmware's split of the board memory (fixed at boot)
    if ((dwValid & RASPI_BI_ARMMEM) && (dwValid & RASPI_BI_VCMEM)) {
        FormatMB(sz, g_bi.dwArmSize + g_bi.dwVcSize);
        SetText(hPage, IDC_MEMTOTAL, sz);
    } else {
        SetText(hPage, IDC_MEMTOTAL, L"Unknown");
    }
    if (dwValid & RASPI_BI_VCMEM) {
        FormatMB(sz, g_bi.dwVcSize);
        SetText(hPage, IDC_MEMGPU, sz);
    } else {
        SetText(hPage, IDC_MEMGPU, L"Unknown");
    }
    if (dwValid & RASPI_BI_ARMMEM) {
        FormatMB(sz, g_bi.dwArmSize);
        SetText(hPage, IDC_MEMCE, sz);
    } else {
        SetText(hPage, IDC_MEMCE, L"Unknown");
    }

    // What CE has now (changes while the dialog is open)
    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);
    FormatMB(sz, ms.dwTotalPhys);
    SetText(hPage, IDC_MEMUSABLE, sz);
    FormatMB(sz, ms.dwTotalPhys - ms.dwAvailPhys);
    SetText(hPage, IDC_MEMINUSE, sz);
    FormatMB(sz, ms.dwAvailPhys);
    SetText(hPage, IDC_MEMAVAIL, sz);
    wsprintf(sz, L"%u %%", ms.dwMemoryLoad);
    SetText(hPage, IDC_MEMLOAD, sz);

    // GetTickCount counts the milliseconds since boot (wraps after 49.7 days)
    dwTick = GetTickCount();
    dwSec = dwTick / 1000;
    if (dwSec >= 86400)
        wsprintf(sz, L"%u d %02u:%02u:%02u", dwSec / 86400, (dwSec / 3600) % 24,
                 (dwSec / 60) % 60, dwSec % 60);
    else
        wsprintf(sz, L"%02u:%02u:%02u", dwSec / 3600, (dwSec / 60) % 60, dwSec % 60);
    SetText(hPage, IDC_UPTIME, sz);
}

//---------------------------------------------------------------------------
// Dialogs
//
static BOOL CALLBACK PageProc(HWND hPage, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    UNREFERENCED_PARAMETER(hPage);
    UNREFERENCED_PARAMETER(wParam);
    UNREFERENCED_PARAMETER(lParam);
    return FALSE;
}

// Puts the pages into the display area of the tab control
static void LayoutPages(void)
{
    RECT rc;
    int i;

    GetWindowRect(g_hTab, &rc);
    MapWindowPoints(NULL, g_hDlg, (POINT *)&rc, 2);
    TabCtrl_AdjustRect(g_hTab, FALSE, &rc);
    for (i = 0; i < NPAGES; i++)
        SetWindowPos(g_hPage[i], HWND_TOP, rc.left, rc.top, rc.right - rc.left,
                     rc.bottom - rc.top, SWP_NOACTIVATE);
}

static void ShowPage(int nSel)
{
    int i;

    for (i = 0; i < NPAGES; i++)
        ShowWindow(g_hPage[i], i == nSel ? SW_SHOW : SW_HIDE);
}

static BOOL CALLBACK DlgProc(HWND hDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg) {
    case WM_INITDIALOG: {
        TCITEM tci;
        HANDLE hLib;
        DWORD cb = 0;

        g_hDlg = hDlg;
        g_hTab = GetDlgItem(hDlg, IDC_TAB);
        SendMessage(hDlg, WM_SETICON, FALSE,
                    (LPARAM)LoadIcon(g_hInst, MAKEINTRESOURCE(IDI_RASPINFO)));

        memset(&g_bi, 0, sizeof(g_bi));
        // A user mode KernelIoControl cannot reach our OEM IOCTL (stock
        // oalioctl.dll, error 50): go through the kernel library.
        hLib = LoadKernelLibrary(RASPINFOK_DLL);
        if (hLib == NULL) {
            g_dwBoardErr = GetLastError();
            g_fBoardInfo = FALSE;
        } else {
            g_fBoardInfo = KernelLibIoControl(hLib, IOCTL_RASPINFOK_GET_BOARD_INFO, NULL, 0,
                                              &g_bi, sizeof(g_bi), &cb);
            if (!g_fBoardInfo)
                g_dwBoardErr = GetLastError();
        }
        if (!g_fBoardInfo) {
            memset(&g_bi, 0, sizeof(g_bi));
        } else if (cb != sizeof(g_bi)) {
            g_dwBoardErr = 0x10000 + cb;            // answered with a wrong size
            g_fBoardInfo = FALSE;
            memset(&g_bi, 0, sizeof(g_bi));
        }
        RETAILMSG(1, (L"raspinfo: board info %s (error %u, %u bytes, valid 0x%X)\r\n",
                      g_fBoardInfo ? L"ok" : L"FAILED", g_dwBoardErr, cb, g_bi.dwValid));
        QueryFirmwareVersion();

        memset(&tci, 0, sizeof(tci));
        tci.mask = TCIF_TEXT;
        tci.pszText = L"Board";
        TabCtrl_InsertItem(g_hTab, 0, &tci);
        tci.pszText = L"Memory";
        TabCtrl_InsertItem(g_hTab, 1, &tci);

        g_hPage[0] = CreateDialogParam(g_hInst, MAKEINTRESOURCE(IDD_BOARD), hDlg, PageProc, 0);
        g_hPage[1] = CreateDialogParam(g_hInst, MAKEINTRESOURCE(IDD_MEMORY), hDlg, PageProc, 0);
        LayoutPages();
        FillBoardPage(g_hPage[0]);
        FillMemoryPage(g_hPage[1]);
        ShowPage(0);
        SetTimer(hDlg, TIMER_REFRESH, 1000, NULL);
        return TRUE;
    }

    case WM_NOTIFY:
        if (((NMHDR *)lParam)->idFrom == IDC_TAB && ((NMHDR *)lParam)->code == TCN_SELCHANGE) {
            ShowPage(TabCtrl_GetCurSel(g_hTab));
            return TRUE;
        }
        break;

    case WM_TIMER:
        if (wParam == TIMER_REFRESH && IsWindowVisible(g_hPage[1]))
            FillMemoryPage(g_hPage[1]);
        return TRUE;

    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
            KillTimer(hDlg, TIMER_REFRESH);
            EndDialog(hDlg, LOWORD(wParam));
            return TRUE;
        }
        break;
    }
    return FALSE;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
    INITCOMMONCONTROLSEX icc;
    HWND hwnd;

    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    // one instance: bring the open dialog to the front
    hwnd = FindWindow(NULL, RASPINFO_CAPTION);
    if (hwnd != NULL) {
        SetForegroundWindow(hwnd);
        return 0;
    }
    g_hInst = hInstance;
    // before the dialog: its template creates the tab control
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_TAB_CLASSES;
    InitCommonControlsEx(&icc);
    DialogBox(hInstance, MAKEINTRESOURCE(IDD_RASPINFO), NULL, DlgProc);
    return 0;
}
