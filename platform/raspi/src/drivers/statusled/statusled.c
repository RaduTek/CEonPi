//
// CEonPi BSP: status LED heartbeat for boards whose LED the OAL cannot drive
// from its tick (statusled.dll).
//
// The OAL picks the board's status (ACT) LED from the firmware board revision
// (src\oal\oallib\led.c). On most boards it is an ARM GPIO and the 1 ms tick
// ISR blinks it. On the Pi 3 Model B it sits on the firmware's GPIO expander,
// reachable only through a mailbox property call; this driver's thread blinks
// it with IOCTL_HAL_MY_STATUS_LED instead. On any other board it finds
// nothing to do and unloads (Init fails).
//
// Registry (Drivers\BuiltIn\StatusLed):
//   Priority256: thread priority (default 248, just above normal
//                applications, so a busy application does not stop it).
//   PeriodMs:    time between toggles (default 1000).
//
#include <windows.h>
#include <nkintr.h>
#include <devload.h>
#include <pkfuncs.h>
#include <image_cfg.h>

#define LED_DEFAULT_PRIORITY    248
#define LED_DEFAULT_PERIOD_MS   1000

static HANDLE g_hThread;
static HANDLE g_hStop;
static DWORD  g_dwPeriodMs = LED_DEFAULT_PERIOD_MS;

//------------------------------------------------------------------------------
static BOOL LedSet(BOOL fOn)
{
    RASPI_STATUS_LED_REQ req;

    req.dwCommand = RASPI_STATUS_LED_SET;
    req.dwOn = fOn ? 1 : 0;
    return KernelIoControl(IOCTL_HAL_MY_STATUS_LED, &req, sizeof(req), NULL, 0, NULL);
}

//------------------------------------------------------------------------------
static DWORD WINAPI LedThread(LPVOID pv)
{
    BOOL fOn = TRUE;
    BOOL fLogged = FALSE;

    UNREFERENCED_PARAMETER(pv);

    while (WaitForSingleObject(g_hStop, g_dwPeriodMs) == WAIT_TIMEOUT)
    {
        fOn = !fOn;
        if (!LedSet(fOn) && !fLogged)
        {
            // Logged once; the thread keeps trying.
            RETAILMSG(1, (L"statusled: ***set failed*** (%u)\r\n", GetLastError()));
            fLogged = TRUE;
        }
    }
    LedSet(TRUE);
    return 0;
}

//------------------------------------------------------------------------------
static DWORD RegReadDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue, dwType, cb = sizeof(dwValue);

    if (hKey != NULL &&
        RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) == ERROR_SUCCESS &&
        dwType == REG_DWORD)
        return dwValue;
    return dwDefault;
}

//------------------------------------------------------------------------------
DWORD SLD_Init(LPCTSTR pContext, LPCVOID lpvBusContext)
{
    RASPI_STATUS_LED_REQ req;
    DWORD dwKind = RASPI_LED_NONE, cbOut = 0;
    DWORD dwPriority;
    HKEY hKey;

    UNREFERENCED_PARAMETER(lpvBusContext);

    req.dwCommand = RASPI_STATUS_LED_GET_INFO;
    req.dwOn = 0;
    if (!KernelIoControl(IOCTL_HAL_MY_STATUS_LED, &req, sizeof(req), &dwKind, sizeof(dwKind), &cbOut))
    {
        RETAILMSG(1, (L"statusled: IOCTL_HAL_MY_STATUS_LED failed (%u), OAL too old?\r\n", GetLastError()));
        return 0;
    }
    if (dwKind != RASPI_LED_FIRMWARE)
    {
        // GPIO LED (the OAL tick blinks it) or none: nothing to do here.
        RETAILMSG(1, (L"statusled: LED kind %u, not ours; unloading\r\n", dwKind));
        return 0;
    }

    hKey = OpenDeviceKey(pContext);
    dwPriority = RegReadDword(hKey, L"Priority256", LED_DEFAULT_PRIORITY);
    g_dwPeriodMs = RegReadDword(hKey, L"PeriodMs", LED_DEFAULT_PERIOD_MS);
    if (hKey != NULL)
        RegCloseKey(hKey);
    if (g_dwPeriodMs < 50)
        g_dwPeriodMs = 50;

    g_hStop = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (g_hStop == NULL)
        return 0;
    g_hThread = CreateThread(NULL, 0, LedThread, NULL, 0, NULL);
    if (g_hThread == NULL)
    {
        CloseHandle(g_hStop);
        g_hStop = NULL;
        return 0;
    }
    CeSetThreadPriority(g_hThread, (int)dwPriority);
    return 1;
}

//------------------------------------------------------------------------------
BOOL SLD_Deinit(DWORD hDeviceContext)
{
    UNREFERENCED_PARAMETER(hDeviceContext);

    if (g_hThread != NULL)
    {
        SetEvent(g_hStop);
        WaitForSingleObject(g_hThread, INFINITE);
        CloseHandle(g_hThread);
        g_hThread = NULL;
    }
    if (g_hStop != NULL)
    {
        CloseHandle(g_hStop);
        g_hStop = NULL;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// No application interface: opens are refused.
//
DWORD SLD_Open(DWORD hDeviceContext, DWORD AccessCode, DWORD ShareMode)
{
    UNREFERENCED_PARAMETER(hDeviceContext);
    UNREFERENCED_PARAMETER(AccessCode);
    UNREFERENCED_PARAMETER(ShareMode);
    SetLastError(ERROR_NOT_SUPPORTED);
    return 0;
}

BOOL SLD_Close(DWORD hOpenContext)
{
    UNREFERENCED_PARAMETER(hOpenContext);
    return FALSE;
}

BOOL SLD_IOControl(DWORD hOpenContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
                   PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    UNREFERENCED_PARAMETER(hOpenContext);
    UNREFERENCED_PARAMETER(dwCode);
    UNREFERENCED_PARAMETER(pBufIn);
    UNREFERENCED_PARAMETER(dwLenIn);
    UNREFERENCED_PARAMETER(pBufOut);
    UNREFERENCED_PARAMETER(dwLenOut);
    UNREFERENCED_PARAMETER(pdwActualOut);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

//------------------------------------------------------------------------------
BOOL WINAPI DllMain(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    UNREFERENCED_PARAMETER(lpvReserved);
    if (dwReason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls((HMODULE)hInstDll);
    return TRUE;
}
