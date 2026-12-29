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
// Each step logs one line. Milestone H2: after the connect the driver opens
// the gencmd and shared memory services (vcgencmd.c, vcsm.c) and, with
// Probe=1, asks the firmware a few questions (version, memory split, codecs)
// and imports/frees a test block. Milestone H3: the user-mode interface,
// IOCTLs on VCQ1: (src\sharedinc\vchiqapi.h, vchiquser.c), usable once the
// services are up (VCQ_Open waits up to 10 s for that).
//
// Registry (Drivers\BuiltIn\VCHIQ):
//   SysIntr            SYSINTR_VCHIQ (21): ARM doorbell 0, wired in the OAL
//   BusOffset          ARM physical -> VideoCore bus address (default
//                      RASPI_DMA_BUS_OFFSET, Pi 1 0x40000000)
//   Priority256        doorbell IST priority (default 105)
//   ThreadPriority256  VCHIQ core threads (default 106)
//   LogLevel           core log level: 3 error, 4 warning (default), 6 info,
//                      7 trace (KITL costs ~30 ms per line: keep it low)
//   RemoteTimeoutMs    wait for the VideoCore after VCHIQ_INIT (default 1000)
//   SmemClientVersion  shared memory protocol announced to the firmware
//                      (default 2: release callbacks; 0 = do not announce)
//   KeepMemory         KB of released MEM_ALLOC blocks kept for the next ones
//                      (default 0; see vchiquser.c)
//   Probe              1 (default) = log the firmware answers at load
//
#include <windows.h>
#include <nkintr.h>
#include <devload.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <bsp_cfg.h>

#include "vchiq_ce.h"
#include "vcsvc.h"

#define REG_SYSINTR             L"SysIntr"
#define REG_BUS_OFFSET          L"BusOffset"
#define REG_PRIORITY            L"Priority256"
#define REG_THREAD_PRIORITY     L"ThreadPriority256"
#define REG_LOG_LEVEL           L"LogLevel"
#define REG_REMOTE_TIMEOUT      L"RemoteTimeoutMs"
#define REG_SMEM_VERSION        L"SmemClientVersion"
#define REG_KEEP_MEMORY         L"KeepMemory"
#define REG_PROBE               L"Probe"
#define REG_IMPORT_ALIAS        L"SmemImportAlias"

#define DEFAULT_IST_PRIORITY    105
#define DEFAULT_THREAD_PRIORITY 106
#define DEFAULT_LOG_LEVEL       4
#define DEFAULT_REMOTE_TIMEOUT  1000
#define DEFAULT_SMEM_VERSION    2
#define CONNECT_REPORT_MS       2000

#define PROBE_BLOCK_BYTES       65536
#define PROBE_KERNEL_ID         1
#define PROBE_RELEASE_WAIT_MS   1000

#define OPEN_READY_WAIT_MS      10000

static DWORD g_dwSmemVersion = DEFAULT_SMEM_VERSION;
static DWORD g_dwKeepKB;                // default 0: nothing
static BOOL g_fProbe = TRUE;
static HANDLE g_hReadyEvent;            // user-mode interface usable
static volatile LONG g_fReady;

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

// One gencmd, logged as one line (line breaks in the answer become " | ")
static void ProbeGencmd(const char *pszCmd)
{
    char reply[512];
    int nError, i;
    DWORD dwStart = GetTickCount();

    if (!VcGencmd(pszCmd, &nError, reply, sizeof(reply))) return;
    for (i = 0; reply[i] != '\0'; i++) {
        if (reply[i] == '\n' || reply[i] == '\r') reply[i] = '|';
    }
    while (i > 0 && reply[i - 1] == '|') reply[--i] = '\0';
    vchiq_ce_log("gencmd \"%s\" -> error %d, \"%s\" (%u ms)", pszCmd, nError, reply,
        GetTickCount() - dwStart);
}

// Imports a block of our memory into the VideoCore and frees it again
static void ProbeSmem(void)
{
    BYTE *pBlock;
    DWORD pa = 0, dwBus, dwHandle, dwStart, i;
    BOOL fCallbacks;

    fCallbacks = VcsmReleaseCallbacks(200);
    vchiq_ce_log("smem: client version %u announced, release callbacks %s",
        g_dwSmemVersion, fCallbacks ? "acknowledged" : "NOT acknowledged");

    pBlock = (BYTE *)AllocPhysMem(PROBE_BLOCK_BYTES, PAGE_READWRITE | PAGE_NOCACHE,
        0, 0, &pa);
    if (pBlock == NULL) {
        vchiq_ce_log("smem: cannot allocate the test block");
        return;
    }
    for (i = 0; i < PROBE_BLOCK_BYTES; i++) pBlock[i] = (BYTE)i;
    dwBus = VCSM_IMPORT_ALIAS | pa;

    dwStart = GetTickCount();
    if (!VcsmImport(dwBus, PROBE_BLOCK_BYTES, PROBE_KERNEL_ID, "ceonpi-probe",
        &dwHandle)) {
        // Refused or no answer: the VideoCore never got a handle to it
        FreePhysMem(pBlock);
        return;
    }
    vchiq_ce_log("smem: import pa 0x%08x (bus 0x%08x), %u bytes -> vc handle 0x%08x "
        "(%u ms)", pa, dwBus, PROBE_BLOCK_BYTES, dwHandle, GetTickCount() - dwStart);

    dwStart = GetTickCount();
    if (!VcsmFree(dwHandle)) {
        vchiq_ce_log("smem: free failed; test block left allocated");
        return;
    }
    if (!fCallbacks) {
        // No way to know when the VideoCore lets go of it: keep it
        vchiq_ce_log("smem: freed handle 0x%08x; test block left allocated (no "
            "release callbacks)", dwHandle);
        return;
    }
    if (VcsmWaitReleased(PROBE_KERNEL_ID, PROBE_RELEASE_WAIT_MS)) {
        vchiq_ce_log("smem: freed handle 0x%08x, released by the VideoCore after %u ms",
            dwHandle, GetTickCount() - dwStart);
        FreePhysMem(pBlock);
    } else {
        vchiq_ce_log("smem: freed handle 0x%08x, NOT released in %u ms; test block "
            "left allocated", dwHandle, PROBE_RELEASE_WAIT_MS);
    }
}

static BOOL OpenServices(void)
{
    static const char *const s_probeCmds[] = {
        "version",
        "get_mem arm",
        "get_mem gpu",
        "codec_enabled H264",
        "codec_enabled MPG4",
        "codec_enabled H263",
        "codec_enabled MPG2",
        "codec_enabled WVC1",
    };
    VCHIQ_INSTANCE_T instance = VchiqCeInstance();
    BOOL fGencmd, fSmem;
    int i;

    fGencmd = VcGencmdOpen(instance);
    fSmem = VcsmOpen(instance, g_dwSmemVersion);
    vchiq_ce_log("services: gencmd %s, smem %s", fGencmd ? "open" : "FAILED",
        fSmem ? "open" : "FAILED");
    if (!g_fProbe) return fSmem;

    if (fGencmd) {
        for (i = 0; i < (int)(sizeof(s_probeCmds) / sizeof(s_probeCmds[0])); i++)
            ProbeGencmd(s_probeCmds[i]);
    }
    if (fSmem) ProbeSmem();
    return fSmem;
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

        // The user-mode interface needs the shared memory service
        if (OpenServices() && VcqUserInit(g_dwKeepKB)) {
            InterlockedExchange((LONG *)&g_fReady, 1);
            SetEvent(g_hReadyEvent);
        }
        RETAILMSG(1, (L"vchiq: %u doorbells after the service setup, VCQ1: %s\r\n",
            VchiqCeDoorbellCount(), g_fReady ? L"ready" : L"NOT available"));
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
    g_dwSmemVersion = RegReadDword(hKey, REG_SMEM_VERSION, DEFAULT_SMEM_VERSION);
    g_dwKeepKB = RegReadDword(hKey, REG_KEEP_MEMORY, 0);
    g_fProbe = (RegReadDword(hKey, REG_PROBE, 1) != 0);
    g_dwVcsmImportAlias = RegReadDword(hKey, REG_IMPORT_ALIAS, VCSM_DEFAULT_IMPORT_ALIAS) &
        0xC0000000;
    if (hKey != NULL) RegCloseKey(hKey);

    RETAILMSG(1, (L"vchiq: init, SysIntr %u, bus offset 0x%08x, import alias 0x%08x, "
        L"priorities %d/%d, log level %d\r\n", cfg.dwSysIntr, cfg.dwBusOffset,
        g_dwVcsmImportAlias, cfg.nIstPriority, cfg.nThreadPriority, cfg.nLogLevel));

    g_hConnectedEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    g_hReadyEvent = CreateEvent(NULL, TRUE, FALSE, NULL);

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
    // An application started at boot may come before the services are up
    if (WaitForSingleObject(g_hReadyEvent, OPEN_READY_WAIT_MS) != WAIT_OBJECT_0 ||
        !g_fReady) {
        SetLastError(ERROR_NOT_READY);
        return 0;
    }
    return VcqUserOpen();
}

BOOL VCQ_Close(DWORD hOpenContext)
{
    return VcqUserClose(hOpenContext);
}

BOOL VCQ_IOControl(DWORD hOpenContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
    PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    return VcqUserIoControl(hOpenContext, dwCode, pBufIn, dwLenIn, pBufOut,
        dwLenOut, pdwActualOut);
}

BOOL WINAPI DllMain(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (dwReason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls((HMODULE)hInstDll);
    return TRUE;
}
