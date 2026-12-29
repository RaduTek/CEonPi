//
// bcmsdhost.cpp - SD card driver for the Broadcom SDHOST controller, CEonPi
//
// Stream driver (SDH1:) and SD host controller driver directly under the CE
// SD bus driver (sdbus.dll, through sdhclib). The Microsoft host MDD used by
// sdhcbcm only fits SDHCI controllers. One slot; the card is always present.
// The hardware is in sdhosthw.cpp.
//
// Locking: m_cs guards the hardware and the current request. The bus driver
// calls the handlers with its own host lock held, and a completion takes that
// lock, so SDHCDIndicateBusRequestComplete is never called with m_cs held.
//
// Contract of the bus request handler (sdbus sdslot.cpp):
//  - failure: the status is returned, no completion is indicated;
//  - fast path request finished at once: SD_API_STATUS_FAST_PATH_SUCCESS, no
//    completion; one that goes on loses its fast path flag;
//  - otherwise SD_API_STATUS_PENDING, and exactly one completion.
// The bus driver retries failed requests, but not those that fail inside the
// handler on the fast path (it tests a status it has not stored yet). So the
// interrupt thread reports the errors that are worth a retry.
//
// Registry (Drivers\BuiltIn\BcmSdHost): Priority256 (interrupt thread, default
// 100), DisableDMA, DisableHighSpeed, MaxClock (Hz), DmaBurst (0-15), Verbose
// (n = log statistics after every n transfers).
//
#include "sdhosthw.h"
#include <devload.h>

#define IST_PRIORITY            100
#define IST_TICK_MS             100         // looks for errors without interrupt

SD_DEBUG_INSTANTIATE_ZONES(
    TEXT("SDHOST"),
    ZONE_ENABLE_INIT | ZONE_ENABLE_ERROR | ZONE_ENABLE_WARN,
    TEXT(""), TEXT(""), TEXT(""), TEXT(""), TEXT(""), TEXT(""),
    TEXT(""), TEXT(""), TEXT(""), TEXT(""), TEXT(""));

class CBcmSdHost {
public:
    CBcmSdHost();
    ~CBcmSdHost();
    BOOL Init(LPCTSTR pszActiveKey);
    VOID Unregister();

private:
    static SD_API_STATUS OnStart(PSDCARD_HC_CONTEXT pContext);
    static SD_API_STATUS OnStop(PSDCARD_HC_CONTEXT pContext);
    static SD_API_STATUS OnRequest(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot, PSD_BUS_REQUEST pRequest);
    static BOOLEAN OnCancel(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot, PSD_BUS_REQUEST pRequest);
    static SD_API_STATUS OnOption(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot,
        SD_SLOT_OPTION_CODE option, PVOID pData, ULONG cbData);
    static DWORD WINAPI IstStub(LPVOID pThis) { ((CBcmSdHost *)pThis)->Ist(); return 0; }

    SD_API_STATUS Start();
    VOID Stop();
    SD_API_STATUS Request(PSD_BUS_REQUEST pRequest);
    SD_API_STATUS Option(SD_SLOT_OPTION_CODE option, PVOID pData, ULONG cbData);
    VOID Ist();

    CSdHostHw m_hw;
    SDHOST_CONFIG m_config;
    CRITICAL_SECTION m_cs;
    PSDCARD_HC_CONTEXT m_pContext;
    BOOL m_fRegistered;
    PSD_BUS_REQUEST m_pRequest;             // started, not finished
    SD_API_STATUS m_failed;                 // != success: m_pRequest failed at once
    HANDLE m_hEvent;
    HANDLE m_hIst;
    BOOL m_fInterrupt;
    volatile BOOL m_fStop;
    DWORD m_dwPriority;
};

CBcmSdHost::CBcmSdHost()
{
    InitializeCriticalSection(&m_cs);
    memset(&m_config, 0, sizeof(m_config));
    m_pContext = NULL;
    m_fRegistered = FALSE;
    m_pRequest = NULL;
    m_failed = SD_API_STATUS_SUCCESS;
    m_hEvent = m_hIst = NULL;
    m_fInterrupt = FALSE;
    m_fStop = FALSE;
    m_dwPriority = IST_PRIORITY;
}

CBcmSdHost::~CBcmSdHost()
{
    Unregister();
    Stop();
    if (m_pContext != NULL) SDHCDDeleteContext(m_pContext);
    DeleteCriticalSection(&m_cs);
}

static DWORD
RegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwType, dwValue, cb = sizeof(dwValue);

    if (RegQueryValueEx(hKey, pszName, NULL, &dwType, (BYTE *)&dwValue, &cb) != ERROR_SUCCESS ||
        dwType != REG_DWORD) {
        return dwDefault;
    }
    return dwValue;
}

BOOL
CBcmSdHost::Init(LPCTSTR pszActiveKey)
{
    HKEY hKey = OpenDeviceKey(pszActiveKey);
    SD_API_STATUS status;

    if (hKey == NULL) return FALSE;
    m_dwPriority = RegDword(hKey, L"Priority256", IST_PRIORITY);
    m_config.fDisableDma = RegDword(hKey, L"DisableDMA", 0) != 0;
    m_config.fDisableHighSpeed = RegDword(hKey, L"DisableHighSpeed", 0) != 0;
    m_config.dwMaxClock = RegDword(hKey, L"MaxClock", SDHOST_MAX_CLOCK);
    m_config.dwDmaBurst = RegDword(hKey, L"DmaBurst", 0);
    m_config.dwVerbose = RegDword(hKey, L"Verbose", 0);
    RegCloseKey(hKey);
    if (m_config.dwMaxClock < 400000) m_config.dwMaxClock = SDHOST_MAX_CLOCK;

    if (!SD_API_SUCCESS(SDHCDAllocateContext(1, &m_pContext))) {
        m_pContext = NULL;
        RETAILMSG(1, (L"SDHOST: no host context (SD bus driver missing?)\r\n"));
        return FALSE;
    }
    m_pContext->pHCSpecificContext = this;
    SDHCDSetHCName(m_pContext, TEXT("BCM SDHOST"));
    SDHCDSetControllerInitHandler(m_pContext, OnStart);
    SDHCDSetControllerDeinitHandler(m_pContext, OnStop);
    SDHCDSetBusRequestHandler(m_pContext, OnRequest);
    SDHCDSetCancelIOHandler(m_pContext, OnCancel);
    SDHCDSetSlotOptionHandler(m_pContext, OnOption);

    if (!m_hw.Init(m_config)) return FALSE;

    status = SDHCDRegisterHostController(m_pContext);
    if (!SD_API_SUCCESS(status)) {
        RETAILMSG(1, (L"SDHOST: the SD bus driver refused the host (0x%x)\r\n", status));
        return FALSE;
    }
    m_fRegistered = TRUE;
    SDHCDIndicateSlotStateChange(m_pContext, 0, DeviceInserted);
    return TRUE;
}

VOID
CBcmSdHost::Unregister()
{
    if (m_fRegistered) {
        m_fRegistered = FALSE;
        SDHCDDeregisterHostController(m_pContext);
    }
}

SD_API_STATUS
CBcmSdHost::Start()
{
    m_fStop = FALSE;
    m_hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (m_hEvent == NULL) return SD_API_STATUS_INSUFFICIENT_RESOURCES;
    m_hw.ClearInterrupts();
    if (!InterruptInitialize(SYSINTR_SDHOST, m_hEvent, NULL, 0)) {
        RETAILMSG(1, (L"SDHOST: InterruptInitialize failed\r\n"));
        Stop();
        return SD_API_STATUS_INSUFFICIENT_RESOURCES;
    }
    m_fInterrupt = TRUE;
    m_hIst = CreateThread(NULL, 0, IstStub, this, 0, NULL);
    if (m_hIst == NULL) {
        Stop();
        return SD_API_STATUS_INSUFFICIENT_RESOURCES;
    }
    return SD_API_STATUS_SUCCESS;
}

VOID
CBcmSdHost::Stop()
{
    m_fStop = TRUE;
    if (m_hIst != NULL) {
        SetEvent(m_hEvent);
        WaitForSingleObject(m_hIst, INFINITE);
        CloseHandle(m_hIst);
        m_hIst = NULL;
    }
    if (m_fInterrupt) {
        InterruptDisable(SYSINTR_SDHOST);
        m_fInterrupt = FALSE;
    }
    if (m_hEvent != NULL) {
        CloseHandle(m_hEvent);
        m_hEvent = NULL;
    }
}

//------------------------------------------------------------------------------
VOID
CBcmSdHost::Ist()
{
    PSD_BUS_REQUEST pDone;
    SD_API_STATUS status;
    DWORD dwWait;

    CeSetThreadPriority(GetCurrentThread(), m_dwPriority);
    while (!m_fStop) {
        dwWait = WaitForSingleObject(m_hEvent, IST_TICK_MS);
        if (m_fStop) break;

        pDone = NULL;
        status = SD_API_STATUS_PENDING;
        EnterCriticalSection(&m_cs);
        // First, or an interrupt that comes meanwhile would be lost
        if (dwWait == WAIT_OBJECT_0) {
            m_hw.ClearInterrupts();
        }
        if (m_pRequest != NULL && m_failed != SD_API_STATUS_SUCCESS) {
            status = m_failed;
            m_failed = SD_API_STATUS_SUCCESS;
            pDone = m_pRequest;
            m_pRequest = NULL;
        } else if (m_pRequest != NULL) {
            status = m_hw.Service(m_pRequest, dwWait != WAIT_OBJECT_0);
            if (status != SD_API_STATUS_PENDING) {
                pDone = m_pRequest;
                m_pRequest = NULL;
            }
        }
        LeaveCriticalSection(&m_cs);
        if (dwWait == WAIT_OBJECT_0) {
            InterruptDone(SYSINTR_SDHOST);
        }
        // The bus driver starts its next request from in here
        if (pDone != NULL) {
            SDHCDIndicateBusRequestComplete(m_pContext, pDone, status);
        }
    }
}

SD_API_STATUS
CBcmSdHost::Request(PSD_BUS_REQUEST pRequest)
{
    SD_API_STATUS status;
    BOOL fFast = (pRequest->SystemFlags & SD_FAST_PATH_AVAILABLE) != 0;

    EnterCriticalSection(&m_cs);
    if (m_pRequest != NULL) {
        LeaveCriticalSection(&m_cs);
        RETAILMSG(1, (L"SDHOST: CMD%u while a request is running\r\n", pRequest->CommandCode));
        return SD_API_STATUS_DEVICE_BUSY;
    }
    status = m_hw.Start(pRequest);
    if (status == SD_API_STATUS_CRC_ERROR || (pRequest->TransferClass != SD_COMMAND &&
        (status == SD_API_STATUS_RESPONSE_TIMEOUT || status == SD_API_STATUS_DATA_TIMEOUT))) {
        m_failed = status;
        SetEvent(m_hEvent);
        status = SD_API_STATUS_PENDING;
    }
    if (status == SD_API_STATUS_PENDING) {
        pRequest->SystemFlags &= ~SD_FAST_PATH_AVAILABLE;
        m_pRequest = pRequest;
    }
    LeaveCriticalSection(&m_cs);

    if (status == SD_API_STATUS_PENDING || !SD_API_SUCCESS(status)) {
        return status;
    }
    if (fFast) {
        return SD_API_STATUS_FAST_PATH_SUCCESS;
    }
    SDHCDIndicateBusRequestComplete(m_pContext, pRequest, status);
    return SD_API_STATUS_PENDING;
}

//------------------------------------------------------------------------------
SD_API_STATUS
CBcmSdHost::Option(SD_SLOT_OPTION_CODE option, PVOID pData, ULONG cbData)
{
    SD_API_STATUS status = SD_API_STATUS_SUCCESS;

    switch (option) {
    case SDHCDSetSlotPower:                 // the card is always powered
    case SDHCDSetSlotPowerState:
    case SDHCDSetClockStateDuringIdle:
        break;

    case SDHCDGetSlotPowerState:
        if (pData == NULL || cbData != sizeof(CEDEVICE_POWER_STATE)) return SD_API_STATUS_INVALID_PARAMETER;
        *(CEDEVICE_POWER_STATE *)pData = D0;
        break;

    case SDHCDSetSlotInterface: {
        SD_CARD_INTERFACE *pInterface = (SD_CARD_INTERFACE *)pData;
        if (pData == NULL || cbData != sizeof(*pInterface)) return SD_API_STATUS_INVALID_PARAMETER;
        EnterCriticalSection(&m_cs);
        m_hw.SetBus(pInterface->InterfaceMode == SD_INTERFACE_SD_4BIT, &pInterface->ClockRate);
        LeaveCriticalSection(&m_cs);
        break;
    }

    case SDHCDSetSlotInterfaceEx: {
        SD_CARD_INTERFACE_EX *pInterface = (SD_CARD_INTERFACE_EX *)pData;
        if (pData == NULL || cbData != sizeof(*pInterface)) return SD_API_STATUS_INVALID_PARAMETER;
        EnterCriticalSection(&m_cs);
        m_hw.SetBus(pInterface->InterfaceModeEx.bit.sd4Bit != 0, &pInterface->ClockRate);
        LeaveCriticalSection(&m_cs);
        break;
    }

    case SDHCDGetWriteProtectStatus:        // the slot has no switch
        if (pData == NULL || cbData != sizeof(SD_CARD_INTERFACE)) return SD_API_STATUS_INVALID_PARAMETER;
        ((SD_CARD_INTERFACE *)pData)->WriteProtected = FALSE;
        break;

    case SDHCDQueryBlockCapability: {
        SD_HOST_BLOCK_CAPABILITY *pCaps = (SD_HOST_BLOCK_CAPABILITY *)pData;
        if (pData == NULL || cbData != sizeof(*pCaps)) return SD_API_STATUS_INVALID_PARAMETER;
        pCaps->ReadBlockSize = min(pCaps->ReadBlockSize, SDHOST_BLOCK_SIZE);
        pCaps->WriteBlockSize = min(pCaps->WriteBlockSize, SDHOST_BLOCK_SIZE);
        pCaps->ReadBlocks = min(pCaps->ReadBlocks, SDHOST_MAX_BLOCKS);
        pCaps->WriteBlocks = min(pCaps->WriteBlocks, SDHOST_MAX_BLOCKS);
        break;
    }

    case SDHCDGetSlotInfo: {
        SDCARD_HC_SLOT_INFO *pInfo = (SDCARD_HC_SLOT_INFO *)pData;
        DWORD dwCaps = SD_SLOT_SD_1BIT_CAPABLE | SD_SLOT_SD_4BIT_CAPABLE;
        if (pData == NULL || cbData != sizeof(*pInfo)) return SD_API_STATUS_INVALID_PARAMETER;
        if (!m_config.fDisableHighSpeed && m_config.dwMaxClock > SDHOST_DEFAULT_CLOCK) {
            dwCaps |= SD_SLOT_HIGH_SPEED_CAPABLE;
        }
        SDHCDSetSlotCapabilities(pInfo, dwCaps);
        SDHCDSetVoltageWindowMask(pInfo, SD_VDD_WINDOW_3_2_TO_3_3 | SD_VDD_WINDOW_3_3_TO_3_4);
        SDHCDSetDesiredSlotVoltage(pInfo, SD_VDD_WINDOW_3_2_TO_3_3);
        SDHCDSetMaxClockRate(pInfo, m_config.dwMaxClock);
        SDHCDSetPowerUpDelay(pInfo, 10);
        break;
    }

    default:                                // SDIO interrupts, DMA buffers
        status = SD_API_STATUS_NOT_IMPLEMENTED;
        break;
    }
    return status;
}

//------------------------------------------------------------------------------
// Handlers called by the bus driver
//
#define THIS_HOST(p)    ((CBcmSdHost *)(p)->pHCSpecificContext)

SD_API_STATUS
CBcmSdHost::OnStart(PSDCARD_HC_CONTEXT pContext)
{
    return THIS_HOST(pContext)->Start();
}

SD_API_STATUS
CBcmSdHost::OnStop(PSDCARD_HC_CONTEXT pContext)
{
    THIS_HOST(pContext)->Stop();
    return SD_API_STATUS_SUCCESS;
}

SD_API_STATUS
CBcmSdHost::OnRequest(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot, PSD_BUS_REQUEST pRequest)
{
    if (dwSlot != 0 || pRequest == NULL) return SD_API_STATUS_INVALID_PARAMETER;
    return THIS_HOST(pContext)->Request(pRequest);
}

BOOLEAN
CBcmSdHost::OnCancel(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot, PSD_BUS_REQUEST pRequest)
{
    CBcmSdHost *pThis = THIS_HOST(pContext);
    BOOL fMine;

    EnterCriticalSection(&pThis->m_cs);
    fMine = (dwSlot == 0 && pRequest != NULL && pThis->m_pRequest == pRequest);
    if (fMine) {
        pThis->m_hw.Abort();
        pThis->m_pRequest = NULL;
        pThis->m_failed = SD_API_STATUS_SUCCESS;
    }
    LeaveCriticalSection(&pThis->m_cs);
    if (!fMine) return FALSE;
    SDHCDIndicateBusRequestComplete(pContext, pRequest, SD_API_STATUS_CANCELED);
    return TRUE;
}

SD_API_STATUS
CBcmSdHost::OnOption(PSDCARD_HC_CONTEXT pContext, DWORD dwSlot, SD_SLOT_OPTION_CODE option,
    PVOID pData, ULONG cbData)
{
    if (dwSlot != 0) return SD_API_STATUS_INVALID_PARAMETER;
    return THIS_HOST(pContext)->Option(option, pData, cbData);
}

//------------------------------------------------------------------------------
// DLL and stream driver entry points
//
STDAPI_(BOOL)
DllEntry(HINSTANCE hInstance, ULONG dwReason, LPVOID pReserved)
{
    UNREFERENCED_PARAMETER(pReserved);
    if (dwReason == DLL_PROCESS_ATTACH) {
        DEBUGREGISTER(hInstance);
        DisableThreadLibraryCalls((HMODULE)hInstance);
        if (!SDInitializeCardLib()) return FALSE;
        if (!SD_API_SUCCESS(SDHCDInitializeHCLib())) {
            SDDeinitializeCardLib();
            return FALSE;
        }
    } else if (dwReason == DLL_PROCESS_DETACH) {
        SDHCDDeinitializeHCLib();
        SDDeinitializeCardLib();
    }
    return TRUE;
}

extern "C" DWORD
SDH_Init(DWORD dwContext)
{
    CBcmSdHost *pHost = new CBcmSdHost;

    if (pHost != NULL && !pHost->Init((LPCTSTR)dwContext)) {
        delete pHost;
        pHost = NULL;
    }
    return (DWORD)pHost;
}

extern "C" BOOL
SDH_PreDeinit(DWORD dwContext)
{
    ((CBcmSdHost *)dwContext)->Unregister();
    return TRUE;
}

extern "C" BOOL
SDH_Deinit(DWORD dwContext)
{
    delete (CBcmSdHost *)dwContext;
    return TRUE;
}

extern "C" DWORD
SDH_Open(DWORD dwContext, DWORD dwAccess, DWORD dwShare)
{
    UNREFERENCED_PARAMETER(dwAccess);
    UNREFERENCED_PARAMETER(dwShare);
    return dwContext;
}

extern "C" BOOL
SDH_Close(DWORD dwOpen)
{
    UNREFERENCED_PARAMETER(dwOpen);
    return TRUE;
}

extern "C" BOOL
SDH_IOControl(DWORD dwOpen, DWORD dwCode, BYTE *pIn, DWORD cbIn, BYTE *pOut, DWORD cbOut, DWORD *pcbDone)
{
    UNREFERENCED_PARAMETER(dwOpen);
    UNREFERENCED_PARAMETER(dwCode);
    UNREFERENCED_PARAMETER(pIn);
    UNREFERENCED_PARAMETER(cbIn);
    UNREFERENCED_PARAMETER(pOut);
    UNREFERENCED_PARAMETER(cbOut);
    UNREFERENCED_PARAMETER(pcbDone);
    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

// Suspend is the shutdown on this BSP (it never resumes): nothing to save.
extern "C" VOID
SDH_PowerDown(DWORD dwContext)
{
    UNREFERENCED_PARAMETER(dwContext);
}

extern "C" VOID
SDH_PowerUp(DWORD dwContext)
{
    UNREFERENCED_PARAMETER(dwContext);
}
