//
// main.c - bcmwlan.dll: load, start and stop, CEonPi
//
// Device manager loads the driver at boot (Drivers\BuiltIn\BcmWlan). A thread
// then powers the chip on, loads its firmware and registers the network
// adapter; NDIS loads the same DLL again for the adapter, in the same
// process, so both sides share the variables.
//
#include "bcmwlan.h"

static BW_ADAPTER *s_pAd;
static HANDLE s_hStartThread;

static DWORD
RegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dw, dwType, cb = sizeof(dw);

    if (hKey != NULL && RegQueryValueEx(hKey, pszName, NULL, &dwType, (BYTE *)&dw, &cb) == ERROR_SUCCESS &&
        dwType == REG_DWORD) {
        return dw;
    }
    return dwDefault;
}

static void
ReadRegistry(PBW_ADAPTER pAd, LPCWSTR pszContext)
{
    HKEY hKey = OpenDeviceKey(pszContext);
    WCHAR sz[4];
    DWORD dwType, cb = sizeof(sz);

    pAd->dwPriority = RegDword(hKey, L"Priority256", 110);
    pAd->dwMaxClock = RegDword(hKey, L"MaxClock", 50000000);
    pAd->fVerbose = RegDword(hKey, L"Verbose", 0);
    if (pAd->dwMaxClock < 400000) pAd->dwMaxClock = 400000;
    if (hKey != NULL) {
        if (RegQueryValueEx(hKey, L"Country", NULL, &dwType, (BYTE *)sz, &cb) == ERROR_SUCCESS &&
            dwType == REG_SZ && cb >= 3 * sizeof(WCHAR)) {
            pAd->szCountry[0] = (CHAR)sz[0];
            pAd->szCountry[1] = (CHAR)sz[1];
        }
        RegCloseKey(hKey);
    }
}

// The boards that have this chip on GPIO34-39, and the pin that powers it. On
// other boards these GPIOs may have other uses, so nothing is touched there.
static BOOL
IsSupportedBoard(DWORD *pdwWlOnPin)
{
    RASPI_BOARD_INFO bi;
    DWORD cb = 0, dwType = 0xFFFFFFFF;

    memset(&bi, 0, sizeof(bi));
    if (!KernelIoControl(IOCTL_HAL_MY_GET_BOARD_INFO, NULL, 0, &bi, sizeof(bi), &cb) ||
        !(bi.dwValid & RASPI_BI_REVISION)) {
        BWERR((L"BCMWLAN: board revision unknown, not started\r\n"));
        return FALSE;
    }
    // New style revision code (bit 23): board type in bits 4-11
    if (bi.dwBoardRevision & (1 << 23)) dwType = (bi.dwBoardRevision >> 4) & 0xFF;
    switch (dwType) {
    case 0x08:                              // Pi 3 Model B: firmware expander GPIO 1
        *pdwWlOnPin = 128 + 1;
        return TRUE;
    case 0x0C:                              // Zero W
        *pdwWlOnPin = 41;
        return TRUE;
    }
    BWLOG((L"BCMWLAN: board revision %06x has no supported Wi-Fi chip, not started\r\n",
        bi.dwBoardRevision));
    return FALSE;
}

static DWORD WINAPI
StartThread(LPVOID pv)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)pv;
    DWORD dwTick = GetTickCount();

    if (!BwSdioStart(pAd) || !BwChipStart(pAd) || !BwChipStartThread(pAd) || !BwWlStart(pAd)) {
        BWERR((L"BCMWLAN: start failed, no Wi-Fi\r\n"));
        return 0;
    }
    BWLOG((L"BCMWLAN: ready after %u ms\r\n", GetTickCount() - dwTick));
    if (!pAd->fClosing && (!BwConnStart(pAd) || !BwNdisAttach(pAd))) {
        BWERR((L"BCMWLAN: cannot start the network adapter\r\n"));
    }
    return 0;
}

static void
FreeAdapter(PBW_ADAPTER pAd)
{
    if (pAd->pRegs != NULL) BwSdioPowerOff(pAd);
    BwSdioUnmap(pAd);
    if (pAd->hIntr != NULL) CloseHandle(pAd->hIntr);
    if (pAd->hTxSpace != NULL) CloseHandle(pAd->hTxSpace);
    if (pAd->hIoctlDone != NULL) CloseHandle(pAd->hIoctlDone);
    if (pAd->hStopEvent != NULL) CloseHandle(pAd->hStopEvent);
    if (pAd->hConnEvent != NULL) CloseHandle(pAd->hConnEvent);
    if (pAd->hConnDoneEvent != NULL) CloseHandle(pAd->hConnDoneEvent);
    LocalFree(pAd->pbBuf);
    LocalFree(pAd->pbTxBuf);
    LocalFree(pAd->pbIoctl);
    LocalFree(pAd->pTx);
    LocalFree(pAd->pBss);
    DeleteCriticalSection(&pAd->csBus);
    DeleteCriticalSection(&pAd->csTx);
    DeleteCriticalSection(&pAd->csIoctl);
    DeleteCriticalSection(&pAd->csBss);
    DeleteCriticalSection(&pAd->csEvent);
    DeleteCriticalSection(&pAd->csEapol);
    DeleteCriticalSection(&pAd->csNdis);
    LocalFree(pAd);
}

DWORD
BWL_Init(LPCWSTR pszContext, LPCVOID pvBusContext)
{
    PBW_ADAPTER pAd;
    DWORD dwWlOnPin = 0;

    UNREFERENCED_PARAMETER(pvBusContext);
    if (s_pAd != NULL) return 0;
    if (!IsSupportedBoard(&dwWlOnPin)) return 0;
    pAd = (PBW_ADAPTER)LocalAlloc(LMEM_ZEROINIT, sizeof(BW_ADAPTER));
    if (pAd == NULL) return 0;
    pAd->dwWlOnPin = dwWlOnPin;
    InitializeCriticalSection(&pAd->csBus);
    InitializeCriticalSection(&pAd->csTx);
    InitializeCriticalSection(&pAd->csIoctl);
    InitializeCriticalSection(&pAd->csBss);
    InitializeCriticalSection(&pAd->csEvent);
    InitializeCriticalSection(&pAd->csEapol);
    InitializeCriticalSection(&pAd->csNdis);
    pAd->hIntr = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hTxSpace = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hIoctlDone = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    pAd->hConnEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hConnDoneEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    pAd->pbBuf = (UCHAR *)LocalAlloc(LMEM_FIXED, BW_BUF_SIZE);
    pAd->pbTxBuf = (UCHAR *)LocalAlloc(LMEM_FIXED, BW_BUF_SIZE);
    pAd->pbIoctl = (UCHAR *)LocalAlloc(LMEM_FIXED, BW_IOCTL_MAX + 64);
    pAd->pTx = (BW_TX_SLOT *)LocalAlloc(LMEM_FIXED, BW_TX_SLOTS * sizeof(BW_TX_SLOT));
    pAd->pBss = (BW_BSS *)LocalAlloc(LMEM_FIXED, BW_BSS_MAX * sizeof(BW_BSS));
    ReadRegistry(pAd, pszContext);

    if (pAd->pbBuf == NULL || pAd->pbTxBuf == NULL || pAd->pbIoctl == NULL || pAd->pTx == NULL ||
        pAd->pBss == NULL || !BwSdioMap(pAd)) {
        BWERR((L"BCMWLAN: out of memory\r\n"));
        FreeAdapter(pAd);
        return 0;
    }
    s_pAd = pAd;
    s_hStartThread = CreateThread(NULL, 0, StartThread, pAd, 0, NULL);
    return (DWORD)pAd;
}

BOOL
BWL_Deinit(DWORD dwContext)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)dwContext;

    pAd->fClosing = TRUE;
    SetEvent(pAd->hStopEvent);
    if (s_hStartThread != NULL) {
        WaitForSingleObject(s_hStartThread, 20000);
        CloseHandle(s_hStartThread);
        s_hStartThread = NULL;
    }
    BwNdisDetach(pAd);
    BwConnStop(pAd);
    BwChipStopThread(pAd);
    s_pAd = NULL;
    FreeAdapter(pAd);
    return TRUE;
}

DWORD
BWL_Open(DWORD dwContext, DWORD dwAccess, DWORD dwShare)
{
    UNREFERENCED_PARAMETER(dwAccess);
    UNREFERENCED_PARAMETER(dwShare);
    return dwContext;
}

BOOL
BWL_Close(DWORD dwContext)
{
    UNREFERENCED_PARAMETER(dwContext);
    return TRUE;
}

// For tests: code 1 logs the counters, code 2 the firmware's own log.
BOOL
BWL_IOControl(DWORD dwContext, DWORD dwCode, BYTE *pbIn, DWORD cbIn, BYTE *pbOut, DWORD cbOut, DWORD *pcbOut)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)dwContext;

    UNREFERENCED_PARAMETER(pbIn);
    UNREFERENCED_PARAMETER(cbIn);
    UNREFERENCED_PARAMETER(pbOut);
    UNREFERENCED_PARAMETER(cbOut);
    if (pcbOut != NULL) *pcbOut = 0;
    switch (dwCode) {
    case 1:
        BWLOG((L"BCMWLAN: sent %u frames (%u failed, %u no room, %u no key), received %u (%u dropped)\r\n",
            pAd->dwTxData, pAd->dwTxDataFail, pAd->dwTxFull, pAd->dwTxNoKey, pAd->dwRxDataInd, pAd->dwRxDataDrop));
        BWLOG((L"BCMWLAN: %u wake-ups, %u loops, %u chip frames (%u bad), %u SDIO errors, %u bytes out, %u in\r\n",
            pAd->dwInterrupts, pAd->dwBusLoops, pAd->dwRxFrames, pAd->dwRxBad, pAd->dwSdioErrors,
            pAd->dwTxBytes, pAd->dwRxBytes));
        return TRUE;
    case 2:
        if (!pAd->fFirmwareUp) break;
        BwChipConsole(pAd);
        return TRUE;
    }
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

BOOL WINAPI
DllEntry(HANDLE hDll, DWORD dwReason, LPVOID pvReserved)
{
    UNREFERENCED_PARAMETER(pvReserved);
    if (dwReason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls((HMODULE)hDll);
    return TRUE;
}
