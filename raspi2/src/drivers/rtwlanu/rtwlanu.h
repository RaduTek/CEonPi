//
// rtwlanu.h
//
// Shared definitions for the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver
// (rtwlanu.dll).
//
// USBD loads the DLL for 0bda:8179 (RTL8188EU) or 0bda:f179 (RTL8188FTV) and
// calls USBDeviceAttach (rtwlanuusb.c). At attach the driver identifies the
// chip, reads the eFuse map and logs the MAC address (rtwlanuchip.c), then
// on the RTL8188EU powers the chip on and starts its 8051 firmware
// (rtwlanufw.c). Nothing is sent over the air and no network adapter is
// registered yet.
//
#ifndef __RTWLANU_H__
#define __RTWLANU_H__

#include <windows.h>
#include <usbdi.h>
#include "rtwlanureg.h"

//
// Logging. Debug/Checked builds: debug zones, Errors, Warnings, Init and
// Info all on by default during bring-up. Release builds (no DEBUGMSG):
// Errors, Warnings and Init always print through RETAILMSG; Info (endpoint
// list, eFuse map dump) is left out. Each KITL line costs ~30 ms, so nothing
// is ever logged per frame or per register access.
//
#define ZONEID_ERROR    0
#define ZONEID_WARN     1
#define ZONEID_INIT     2
#define ZONEID_INFO     3

#define RTWN_DBG_ZONES_INITIAL  ((1 << ZONEID_ERROR) | (1 << ZONEID_WARN) | \
                                 (1 << ZONEID_INIT) | (1 << ZONEID_INFO))

#ifdef DEBUG
#define RTWNERR(x)      DEBUGMSG(DEBUGZONE(ZONEID_ERROR), x)
#define RTWNWARN(x)     DEBUGMSG(DEBUGZONE(ZONEID_WARN), x)
#define RTWNINIT(x)     DEBUGMSG(DEBUGZONE(ZONEID_INIT), x)
#define RTWNINFO(x)     DEBUGMSG(DEBUGZONE(ZONEID_INFO), x)
#else
#define RTWNERR(x)      RETAILMSG(1, x)
#define RTWNWARN(x)     RETAILMSG(1, x)
#define RTWNINIT(x)     RETAILMSG(1, x)
#define RTWNINFO(x)     ((void)0)
#endif

// Synchronous control transfer timeout (ms) and attempts per transfer
#define RTWN_CTL_TIMEOUT        500
#define RTWN_CTL_TRIES          3

// eFuse byte read: polls of EFUSE_CTRL.VALID (each poll is a control
// transfer, far longer than the 5-10 us the BSD drivers wait between polls)
#define RTWN_EFUSE_POLLS        100

// RTL8188EU firmware file (FILES entry in platform.bib)
#define RTWN_FW_FILE_88E        TEXT("\\Windows\\rtl8188eufw.bin")

// Largest register block one vendor request may carry
#define RTWN_REG_BLOCK_MAX      254

#define RTWN_MAX_BULK_OUT       4

// Chip family, from the USB product ID
#define RTWN_CHIP_88E           1   // RTL8188EU
#define RTWN_CHIP_88F           2   // RTL8188FU / RTL8188FTV

typedef struct _RTWN_ADAPTER
{
    // USB
    USB_HANDLE          hDevice;
    LPCUSB_FUNCS        pUsbFuncs;
    LPCUSB_INTERFACE    pInterface;
    USHORT              idProduct;
    USHORT              bcdDevice;

    UCHAR               bBulkIn;
    USHORT              wBulkInMax;
    DWORD               nBulkOut;
    UCHAR               abBulkOut[RTWN_MAX_BULK_OUT];
    USHORT              awBulkOutMax[RTWN_MAX_BULK_OUT];
    BOOL                fIntrIn;
    UCHAR               bIntrIn;

    // Register access (control transfers), serialized by csCtl
    CRITICAL_SECTION    csCtl;
    HANDLE              hCtlEvent;
    volatile BOOL       fClosing;

    // Chip
    DWORD               dwChip;         // RTWN_CHIP_*
    LPCTSTR             pszChip;
    DWORD               dwSysCfg;
    DWORD               dwEfuseUsed;    // physical eFuse bytes in use
    UCHAR               abRom[RTWN_EFUSE_MAP_LEN];
    UCHAR               abMac[6];
} RTWN_ADAPTER, *PRTWN_ADAPTER;

// rtwlanuusb.c: register access. Never call from a USB transfer callback.
BOOL RtwnReadRegion(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR *pbBuf, DWORD cb);
BOOL RtwnWriteRegion(PRTWN_ADAPTER pAd, WORD wAddr, const UCHAR *pbBuf, DWORD cb);
BOOL RtwnRead1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR *pbVal);
BOOL RtwnRead2(PRTWN_ADAPTER pAd, WORD wAddr, WORD *pwVal);
BOOL RtwnRead4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD *pdwVal);
BOOL RtwnWrite1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR bVal);
BOOL RtwnWrite2(PRTWN_ADAPTER pAd, WORD wAddr, WORD wVal);
BOOL RtwnWrite4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD dwVal);

// rtwlanuchip.c
BOOL RtwnIdentify(PRTWN_ADAPTER pAd);

// rtwlanufw.c (RTL8188EU only so far)
BOOL RtwnPowerOn(PRTWN_ADAPTER pAd);
BOOL RtwnLoadFirmware(PRTWN_ADAPTER pAd);

#endif // __RTWLANU_H__
