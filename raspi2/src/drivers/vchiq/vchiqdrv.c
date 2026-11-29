//
// vchiqdrv.c - vchiq.dll stream driver (prefix VCQ), CEonPi
//
// Brings up VCHIQ, the message queue interface to the VideoCore firmware
// (the path to the hardware video decoder, MMAL). Milestone H1 of the
// hardware decode plan: transport only. At load the driver
//   1. allocates the slot memory and starts the VCHIQ core (vchiq_ce.c),
//   2. hands the slots to the firmware (property tag VCHIQ_INIT),
//   3. waits for the VideoCore to initialise its side,
//   4. connects a first VCHIQ instance on a thread (CONNECT exchange).
// Each step logs one line. Services and the user-mode interface (IOCTLs on
// VCQ1:) come with milestones H2/H3.
//
// Registry (Drivers\BuiltIn\VCHIQ):
//   SysIntr            SYSINTR_VCHIQ (21): ARM doorbell 0, wired in the OAL
//   BusOffset          0x40000000: ARM physical -> VideoCore bus address
//   Priority256        doorbell IST priority (default 105)
//   ThreadPriority256  VCHIQ core threads (default 106)
//   LogLevel           core log level: 3 error, 4 warning (default), 6 info,
//                      7 trace (KITL costs ~30 ms per line: keep it low)
//   RemoteTimeoutMs    wait for the VideoCore after VCHIQ_INIT (default 1000)
//
#include <windows.h>
#include <nkintr.h>
#include <devload.h>
#include <bsp_cfg.h>

#include "vchiq_ce.h"

#define REG_SYSINTR             L"SysIntr"
#define REG_BUS_OFFSET          L"BusOffset"
#define REG_PRIORITY            L"Priority256"
#define REG_THREAD_PRIORITY     L"ThreadPriority256"
#define REG_LOG_LEVEL           L"LogLevel"
#define REG_REMOTE_TIMEOUT      L"RemoteTimeoutMs"

#define DEFAULT_IST_PRIORITY    105
#define DEFAULT_THREAD_PRIORITY 106
#define DEFAULT_LOG_LEVEL       4
#define DEFAULT_REMOTE_TIMEOUT  1000
#define CONNECT_REPORT_MS       2000

typedef struct {
    DWORD dwSig;
    BOOL  fPlatformOk;
} VCQ_DEVICE;

#define VCQ_SIG                 0x31514356      // 'VCQ1'

static VCQ_DEVICE g_dev;
static HANDLE g_hConnectedEvent;
static volatile LONG g_fConnected;

static DWORD RegReadDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwType, dwValue, cb = sizeof(dwValue);

    if (hKey == NULL) return dwDefault;
    if (RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) !=
        ERROR_SUCCESS || dwType != REG_DWORD) {
        return dwDefault;
    }
    return dwValue;
}

static DWORD WINAPI ConnectThread(LPVOID pv)
{
    DWORD dwStart = GetTickCount();

    (void)pv;
    if (VchiqCeConnect()) {
        InterlockedExchange((LONG *)&g_fConnected, 1);
        SetEvent(g_hConnectedEvent);
        RETAILMSG(1, (L"vchiq: connected to the VideoCore in %u ms (VCHIQ version "
            L"%d), %u doorbells\r\n", GetTickCount() - dwStart,
            VchiqCeRemoteVersion(), VchiqCeDoorbellCount()));
    } else {
        RETAILMSG(1, (L"vchiq: connect failed\r\n"));
    }
    return 0;
}

// The connect waits without a timeout inside the core; report if it hangs
static DWORD WINAPI ConnectMonitorThread(LPVOID pv)
{
    (void)pv;
    if (WaitForSingleObject(g_hConnectedEvent, CONNECT_REPORT_MS) != WAIT_OBJECT_0) {
        RETAILMSG(1, (L"vchiq: still not connected after %u ms, %u doorbells\r\n",
            CONNECT_REPORT_MS, VchiqCeDoorbellCount()));
    }
    return 0;
}

static void StartThread(LPTHREAD_START_ROUTINE pfn, int nPriority)
{
    HANDLE h = CreateThread(NULL, 0, pfn, NULL, CREATE_SUSPENDED, NULL);

    if (h == NULL) {
        RETAILMSG(1, (L"vchiq: CreateThread failed (%d)\r\n", GetLastError()));
        return;
    }
    CeSetThreadPriority(h, nPriority);
    ResumeThread(h);
    CloseHandle(h);
}

DWORD VCQ_Init(LPCTSTR pContext, LPCVOID lpvBusContext)
{
    VCHIQ_CE_CONFIG cfg;
    BOOL fThreads = FALSE;
    HKEY hKey;

    (void)lpvBusContext;

    if (g_dev.dwSig == VCQ_SIG) {
        RETAILMSG(1, (L"vchiq: only one instance is supported\r\n"));
        return 0;
    }

    hKey = OpenDeviceKey(pContext);
    cfg.dwSysIntr = RegReadDword(hKey, REG_SYSINTR, SYSINTR_VCHIQ);
    cfg.dwBusOffset = RegReadDword(hKey, REG_BUS_OFFSET, VCHIQ_DEFAULT_BUS_OFFSET);
    cfg.nIstPriority = (int)RegReadDword(hKey, REG_PRIORITY, DEFAULT_IST_PRIORITY);
    cfg.nThreadPriority = (int)RegReadDword(hKey, REG_THREAD_PRIORITY,
        DEFAULT_THREAD_PRIORITY);
    cfg.nLogLevel = (int)RegReadDword(hKey, REG_LOG_LEVEL, DEFAULT_LOG_LEVEL);
    cfg.dwRemoteTimeoutMs = RegReadDword(hKey, REG_REMOTE_TIMEOUT,
        DEFAULT_REMOTE_TIMEOUT);
    if (hKey != NULL) RegCloseKey(hKey);

    RETAILMSG(1, (L"vchiq: init, SysIntr %u, bus offset 0x%08x, priorities %d/%d, "
        L"log level %d\r\n", cfg.dwSysIntr, cfg.dwBusOffset, cfg.nIstPriority,
        cfg.nThreadPriority, cfg.nLogLevel));

    g_hConnectedEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

    g_dev.dwSig = VCQ_SIG;
    g_dev.fPlatformOk = VchiqCePlatformInit(&cfg, &fThreads);
    if (!g_dev.fPlatformOk) {
        RETAILMSG(1, (L"vchiq: platform init failed\r\n"));
        // The core's threads run in this DLL: it must not be unloaded
        if (!fThreads) {
            g_dev.dwSig = 0;
            return 0;
        }
        return (DWORD)&g_dev;
    }

    StartThread(ConnectThread, cfg.nThreadPriority);
    StartThread(ConnectMonitorThread, cfg.nThreadPriority);
    return (DWORD)&g_dev;
}

BOOL VCQ_Deinit(DWORD hDeviceContext)
{
    // The VideoCore keeps using the slot memory: never unload
    (void)hDeviceContext;
    return FALSE;
}

DWORD VCQ_Open(DWORD hDeviceContext, DWORD AccessCode, DWORD ShareMode)
{
    VCQ_DEVICE *pDev = (VCQ_DEVICE *)hDeviceContext;

    (void)AccessCode;
    (void)ShareMode;
    if (pDev == NULL || pDev->dwSig != VCQ_SIG || !pDev->fPlatformOk) {
        SetLastError(ERROR_NOT_READY);
        return 0;
    }
    return hDeviceContext;
}

BOOL VCQ_Close(DWORD hOpenContext)
{
    (void)hOpenContext;
    return TRUE;
}

BOOL VCQ_IOControl(DWORD hOpenContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
    PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    (void)hOpenContext;
    (void)dwCode;
    (void)pBufIn;
    (void)dwLenIn;
    (void)pBufOut;
    (void)dwLenOut;
    (void)pdwActualOut;
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

BOOL WINAPI DllMain(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (dwReason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls((HMODULE)hInstDll);
    return TRUE;
}
