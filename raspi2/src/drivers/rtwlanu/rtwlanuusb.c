//
// rtwlanuusb.c
//
// USB client side of the Realtek RTL8188EU / RTL8188FTV Wi-Fi driver.
//
// USBD loads this DLL for 0bda:8179 or 0bda:f179 (registry keys
// Drivers\USB\LoadClients\3034_33145 and 3034_61817, Default\Default\RTWLANU)
// and calls USBDeviceAttach. A vendor-matched driver is offered the whole
// device, with lpInterface == NULL, so interface 0 of the active
// configuration is taken from GetDeviceInfo.
//
// Register access is a vendor control transfer (bRequest 0x05, wValue =
// register address, wIndex 0, 1..254 data bytes, little endian), made
// synchronous by waiting on an event that the transfer callback sets, and
// retried a few times like the BSD drivers do. It must never be called from
// inside a USB transfer completion callback.
//
#include <windows.h>
#include <usbdi.h>
#include "rtwlanu.h"

#ifdef DEBUG
DBGPARAM dpCurSettings =
{
    TEXT("RTWLANU"),
    {
        TEXT("Errors"),     TEXT("Warnings"),   TEXT("Init"),       TEXT("Info"),
        TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined"),
        TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined"),
        TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined"),  TEXT("Undefined")
    },
    RTWN_DBG_ZONES_INITIAL
};
#endif

static BOOL WINAPI RtwnDeviceNotify(LPVOID lpvNotifyParameter, DWORD dwCode,
                                    LPDWORD *dwInfo1, LPDWORD *dwInfo2,
                                    LPDWORD *dwInfo3, LPDWORD *dwInfo4);

//------------------------------------------------------------------------------
// DLL entry
//------------------------------------------------------------------------------
BOOL WINAPI DllEntry(HANDLE hDllHandle, DWORD dwReason, LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(lpReserved);

    if (dwReason == DLL_PROCESS_ATTACH)
    {
        DEBUGREGISTER((HMODULE)hDllHandle);
        DisableThreadLibraryCalls((HMODULE)hDllHandle);
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// Synchronous vendor control transfer
//------------------------------------------------------------------------------
static DWORD WINAPI RtwnXferSignal(LPVOID lpvNotifyParameter)
{
    SetEvent((HANDLE)lpvNotifyParameter);
    return 0;
}

// One attempt. Caller holds csCtl.
static BOOL RtwnVendorXferOnce(PRTWN_ADAPTER pAd, BOOL fIn, WORD wAddr,
                               UCHAR *pbBuf, DWORD cb, DWORD *pdwUsbErr)
{
    USB_DEVICE_REQUEST req;
    USB_TRANSFER hXfer;
    DWORD dwFlags, dwWait, dwBytes = 0, dwUsbErr = USB_NO_ERROR;
    BOOL fOk = FALSE;

    req.bmRequestType = USB_REQUEST_VENDOR | USB_REQUEST_FOR_DEVICE |
                        (fIn ? USB_REQUEST_DEVICE_TO_HOST : USB_REQUEST_HOST_TO_DEVICE);
    req.bRequest = RTWN_REQ_REGS;
    req.wValue = wAddr;
    req.wIndex = 0;
    req.wLength = (USHORT)cb;

    dwFlags = fIn ? (USB_IN_TRANSFER | USB_SHORT_TRANSFER_OK) : USB_OUT_TRANSFER;

    ResetEvent(pAd->hCtlEvent);
    hXfer = pAd->pUsbFuncs->lpIssueVendorTransfer(pAd->hDevice, RtwnXferSignal,
                                                   pAd->hCtlEvent, dwFlags,
                                                   &req, pbBuf, 0);
    if (hXfer == NULL)
    {
        *pdwUsbErr = 0xFFFFFFFF;
        return FALSE;
    }

    dwWait = WaitForSingleObject(pAd->hCtlEvent, RTWN_CTL_TIMEOUT);
    if (dwWait != WAIT_OBJECT_0)
    {
        pAd->pUsbFuncs->lpAbortTransfer(hXfer, 0);
        dwUsbErr = 0xFFFFFFFE;     // timeout
    }
    else if (pAd->pUsbFuncs->lpGetTransferStatus(hXfer, &dwBytes, &dwUsbErr) &&
             dwUsbErr == USB_NO_ERROR && dwBytes == cb)
    {
        fOk = TRUE;
    }

    pAd->pUsbFuncs->lpCloseTransfer(hXfer);
    *pdwUsbErr = dwUsbErr;
    return fOk;
}

static BOOL RtwnVendorXfer(PRTWN_ADAPTER pAd, BOOL fIn, WORD wAddr,
                           UCHAR *pbBuf, DWORD cb)
{
    DWORD dwTry, dwUsbErr = 0;
    BOOL fOk = FALSE;

    if (cb == 0 || cb > RTWN_REG_BLOCK_MAX)
        return FALSE;

    EnterCriticalSection(&pAd->csCtl);
    for (dwTry = 0; dwTry < RTWN_CTL_TRIES && !pAd->fClosing; dwTry++)
    {
        if (RtwnVendorXferOnce(pAd, fIn, wAddr, pbBuf, cb, &dwUsbErr))
        {
            fOk = TRUE;
            break;
        }
        Sleep(10);
    }
    LeaveCriticalSection(&pAd->csCtl);

    if (!fOk && !pAd->fClosing)
    {
        RTWNERR((TEXT("RTWLANU: %s reg 0x%03x (%u bytes) failed, usberr=0x%x\r\n"),
                 fIn ? TEXT("read") : TEXT("write"), wAddr, cb, dwUsbErr));
    }
    return fOk;
}

BOOL RtwnReadRegion(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR *pbBuf, DWORD cb)
{
    return RtwnVendorXfer(pAd, TRUE, wAddr, pbBuf, cb);
}

BOOL RtwnWriteRegion(PRTWN_ADAPTER pAd, WORD wAddr, const UCHAR *pbBuf, DWORD cb)
{
    return RtwnVendorXfer(pAd, FALSE, wAddr, (UCHAR *)pbBuf, cb);
}

// The chip is little endian, as is the ARM1176 here: no byte swapping.
BOOL RtwnRead1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR *pbVal)
{
    *pbVal = 0xFF;
    return RtwnReadRegion(pAd, wAddr, pbVal, 1);
}

BOOL RtwnRead2(PRTWN_ADAPTER pAd, WORD wAddr, WORD *pwVal)
{
    *pwVal = 0xFFFF;
    return RtwnReadRegion(pAd, wAddr, (UCHAR *)pwVal, 2);
}

BOOL RtwnRead4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD *pdwVal)
{
    *pdwVal = 0xFFFFFFFF;
    return RtwnReadRegion(pAd, wAddr, (UCHAR *)pdwVal, 4);
}

BOOL RtwnWrite1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR bVal)
{
    return RtwnWriteRegion(pAd, wAddr, &bVal, 1);
}

BOOL RtwnWrite2(PRTWN_ADAPTER pAd, WORD wAddr, WORD wVal)
{
    return RtwnWriteRegion(pAd, wAddr, (const UCHAR *)&wVal, 2);
}

BOOL RtwnWrite4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD dwVal)
{
    return RtwnWriteRegion(pAd, wAddr, (const UCHAR *)&dwVal, 4);
}

//------------------------------------------------------------------------------
// Adapter context
//------------------------------------------------------------------------------
static void RtwnFreeAdapter(PRTWN_ADAPTER pAd)
{
    if (pAd == NULL)
        return;
    if (pAd->hCtlEvent != NULL)
        CloseHandle(pAd->hCtlEvent);
    DeleteCriticalSection(&pAd->csCtl);
    DeleteCriticalSection(&pAd->csBss);
    DeleteCriticalSection(&pAd->csNdis);
    DeleteCriticalSection(&pAd->csConn);
    RtwnKeyDeinit(pAd);
    LocalFree(pAd);
}

// Record the bulk IN, bulk OUT (one per hardware queue group) and optional
// interrupt IN endpoints of the interface.
static BOOL RtwnFindEndpoints(PRTWN_ADAPTER pAd)
{
    LPCUSB_INTERFACE pIf = pAd->pInterface;
    LPCUSB_ENDPOINT_DESCRIPTOR pEp;
    DWORD i;
    UCHAR bType;
    BOOL fIn, fBulkIn = FALSE;

    RTWNINFO((TEXT("RTWLANU: interface %u alt %u class %02x/%02x/%02x, %u endpoints\r\n"),
              pIf->Descriptor.bInterfaceNumber, pIf->Descriptor.bAlternateSetting,
              pIf->Descriptor.bInterfaceClass, pIf->Descriptor.bInterfaceSubClass,
              pIf->Descriptor.bInterfaceProtocol, pIf->Descriptor.bNumEndpoints));

    for (i = 0; i < pIf->Descriptor.bNumEndpoints; i++)
    {
        pEp = &pIf->lpEndpoints[i].Descriptor;
        bType = pEp->bmAttributes & USB_ENDPOINT_TYPE_MASK;
        fIn = (pEp->bEndpointAddress & USB_ENDPOINT_DIRECTION_MASK) != 0;

        RTWNINFO((TEXT("RTWLANU:   ep 0x%02x type %u maxpkt %u interval %u\r\n"),
                  pEp->bEndpointAddress, bType, pEp->wMaxPacketSize, pEp->bInterval));

        if (bType == USB_ENDPOINT_TYPE_BULK && fIn && !fBulkIn)
        {
            pAd->bBulkIn = pEp->bEndpointAddress;
            pAd->wBulkInMax = pEp->wMaxPacketSize;
            fBulkIn = TRUE;
        }
        else if (bType == USB_ENDPOINT_TYPE_BULK && !fIn &&
                 pAd->nBulkOut < RTWN_MAX_BULK_OUT)
        {
            pAd->abBulkOut[pAd->nBulkOut] = pEp->bEndpointAddress;
            pAd->awBulkOutMax[pAd->nBulkOut] = pEp->wMaxPacketSize;
            pAd->nBulkOut++;
        }
        else if (bType == USB_ENDPOINT_TYPE_INTERRUPT && fIn && !pAd->fIntrIn)
        {
            pAd->bIntrIn = pEp->bEndpointAddress;
            pAd->fIntrIn = TRUE;
        }
    }

    return fBulkIn && pAd->nBulkOut > 0;
}

//------------------------------------------------------------------------------
// USBD client entry points
//------------------------------------------------------------------------------

// The driver is registered statically in platform.reg (LoadClients keys).
BOOL USBInstallDriver(LPCWSTR szDriverLibFile)
{
    UNREFERENCED_PARAMETER(szDriverLibFile);
    RTWNWARN((TEXT("RTWLANU: USBInstallDriver - registered statically in platform.reg\r\n")));
    return FALSE;
}

BOOL USBUnInstallDriver(void)
{
    return TRUE;
}

BOOL USBDeviceAttach(USB_HANDLE hDevice, LPCUSB_FUNCS lpUsbFuncs,
                     LPCUSB_INTERFACE lpInterface, LPCWSTR szUniqueDriverId,
                     LPBOOL fAcceptControl,
                     LPCUSB_DRIVER_SETTINGS lpDriverSettings, DWORD dwUnused)
{
    PRTWN_ADAPTER pAd = NULL;
    LPCUSB_DEVICE pDevInfo;
    DWORD dwChip;

    UNREFERENCED_PARAMETER(szUniqueDriverId);
    UNREFERENCED_PARAMETER(lpDriverSettings);
    UNREFERENCED_PARAMETER(dwUnused);

    *fAcceptControl = FALSE;

    pDevInfo = lpUsbFuncs->lpGetDeviceInfo(hDevice);
    if (pDevInfo == NULL || pDevInfo->lpActiveConfig == NULL)
    {
        RTWNERR((TEXT("RTWLANU: no device info\r\n")));
        return FALSE;
    }

    RTWNINIT((TEXT("RTWLANU: attach %04x:%04x rev %04x, %s\r\n"),
              pDevInfo->Descriptor.idVendor, pDevInfo->Descriptor.idProduct,
              pDevInfo->Descriptor.bcdDevice,
              lpInterface ? TEXT("interface match") : TEXT("device match")));

    if (pDevInfo->Descriptor.idVendor != RTWN_VID_REALTEK)
        dwChip = 0;
    else if (pDevInfo->Descriptor.idProduct == RTWN_PID_RTL8188EU)
        dwChip = RTWN_CHIP_88E;
    else if (pDevInfo->Descriptor.idProduct == RTWN_PID_RTL8188FTV)
        dwChip = RTWN_CHIP_88F;
    else
        dwChip = 0;

    if (dwChip == 0)
    {
        RTWNWARN((TEXT("RTWLANU: not a supported Realtek Wi-Fi adapter, ignored\r\n")));
        return FALSE;
    }

    // Device-level match: use interface 0 of the active configuration.
    if (lpInterface == NULL)
    {
        if (pDevInfo->lpActiveConfig->dwNumInterfaces < 1)
        {
            RTWNERR((TEXT("RTWLANU: active configuration has no interface\r\n")));
            return FALSE;
        }
        lpInterface = &pDevInfo->lpActiveConfig->lpInterfaces[0];
    }

    pAd = (PRTWN_ADAPTER)LocalAlloc(LPTR, sizeof(RTWN_ADAPTER));
    if (pAd == NULL)
        return FALSE;

    InitializeCriticalSection(&pAd->csCtl);
    InitializeCriticalSection(&pAd->csBss);
    InitializeCriticalSection(&pAd->csNdis);
    InitializeCriticalSection(&pAd->csConn);
    RtwnKeyInit(pAd);
    pAd->hDevice = hDevice;
    pAd->pUsbFuncs = lpUsbFuncs;
    pAd->pInterface = lpInterface;
    pAd->idProduct = pDevInfo->Descriptor.idProduct;
    pAd->bcdDevice = pDevInfo->Descriptor.bcdDevice;
    pAd->dwChip = dwChip;
    pAd->pszChip = (dwChip == RTWN_CHIP_88E) ? TEXT("RTL8188EU") : TEXT("RTL8188FTV");
    pAd->hCtlEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (pAd->hCtlEvent == NULL)
    {
        RtwnFreeAdapter(pAd);
        return FALSE;
    }

    if (!RtwnFindEndpoints(pAd))
    {
        RTWNERR((TEXT("RTWLANU: expected at least one bulk IN and one bulk OUT endpoint\r\n")));
        RtwnFreeAdapter(pAd);
        return FALSE;
    }

    RTWNINIT((TEXT("RTWLANU: %s: bulk in 0x%02x (%u), %u bulk out (0x%02x 0x%02x 0x%02x 0x%02x), intr in %s0x%02x\r\n"),
              pAd->pszChip, pAd->bBulkIn, pAd->wBulkInMax, pAd->nBulkOut,
              pAd->abBulkOut[0], pAd->abBulkOut[1], pAd->abBulkOut[2], pAd->abBulkOut[3],
              pAd->fIntrIn ? TEXT("") : TEXT("none "), pAd->bIntrIn));

    if (!RtwnIdentify(pAd))
    {
        RTWNERR((TEXT("RTWLANU: chip identification failed\r\n")));
        RtwnFreeAdapter(pAd);
        return FALSE;
    }

    // Power on, MAC/BB/RF init with the firmware, then receive and scan
    // (RTL8188EU only so far). A failure is logged but the device stays
    // attached, without a network adapter.
    if (pAd->dwChip == RTWN_CHIP_88E)
    {
        if (!RtwnPowerOn(pAd))
            RTWNERR((TEXT("RTWLANU: power on failed\r\n")));
        else if (!RtwnHwInit(pAd))
            RTWNERR((TEXT("RTWLANU: radio init failed\r\n")));
        else if (!RtwnRxStart(pAd))
        {
            RTWNERR((TEXT("RTWLANU: receive start failed\r\n")));
            RtwnRxStop(pAd);
            pAd->fClosing = FALSE;
        }
    }
    else
    {
        RTWNWARN((TEXT("RTWLANU: %s power on and firmware are not implemented yet\r\n"),
                  pAd->pszChip));
    }

    if (!lpUsbFuncs->lpRegisterNotificationRoutine(hDevice, RtwnDeviceNotify, pAd))
    {
        RTWNERR((TEXT("RTWLANU: RegisterNotificationRoutine failed\r\n")));
        RtwnRxStop(pAd);
        RtwnFreeAdapter(pAd);
        return FALSE;
    }

    *fAcceptControl = TRUE;

    // With the radio receiving, register the NDIS adapter (in a thread).
    if (pAd->hScanThread != NULL && !RtwnNdisAttach(pAd))
        RTWNERR((TEXT("RTWLANU: cannot start the NDIS adapter registration\r\n")));

    RTWNINIT((TEXT("RTWLANU: %s attached%s\r\n"), pAd->pszChip,
              pAd->hRegThread ? TEXT("") : TEXT(" (no network adapter)")));
    return TRUE;
}

static BOOL WINAPI RtwnDeviceNotify(LPVOID lpvNotifyParameter, DWORD dwCode,
                                    LPDWORD *dwInfo1, LPDWORD *dwInfo2,
                                    LPDWORD *dwInfo3, LPDWORD *dwInfo4)
{
    PRTWN_ADAPTER pAd = (PRTWN_ADAPTER)lpvNotifyParameter;

    UNREFERENCED_PARAMETER(dwInfo1);
    UNREFERENCED_PARAMETER(dwInfo2);
    UNREFERENCED_PARAMETER(dwInfo3);
    UNREFERENCED_PARAMETER(dwInfo4);

    if (dwCode != USB_CLOSE_DEVICE)
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: device closed\r\n")));
    if (pAd != NULL)
    {
        pAd->fClosing = TRUE;
        if (pAd->hStopEvent != NULL)
            SetEvent(pAd->hStopEvent);
        // Remove the NDIS adapter (halts the miniport), stop the receive
        // and scan threads, wait out any register access still in flight,
        // then free.
        RtwnNdisDetach(pAd);
        RtwnRxStop(pAd);
        EnterCriticalSection(&pAd->csCtl);
        LeaveCriticalSection(&pAd->csCtl);
        RtwnFreeAdapter(pAd);
    }
    return TRUE;
}
