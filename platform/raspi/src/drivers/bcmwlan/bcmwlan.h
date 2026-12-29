//
// bcmwlan.h - Wi-Fi of the Raspberry Pi 3 Model B and Zero W (BCM43430 on SDIO), CEonPi
//
// See docs\bcmwlan.md. The parts:
//   sdio.c      the Arasan SD controller as an SDIO host, pins, chip power
//   chip.c      the chip's internal bus, firmware download, frame transport
//   wl.c        firmware commands: start-up, scan, join, keys, events
//   conn.c      the connection as Native Wi-Fi sees it (indications)
//   wlanndis.c  the NDIS 6 Native 802.11 miniport
//
#ifndef BCMWLAN_H
#define BCMWLAN_H

#include <windows.h>
#include <ceddk.h>
#include <nkintr.h>
#include <pkfuncs.h>
#include <bsp_cfg.h>
#include <image_cfg.h>
#include <BCM2835.h>

#ifndef ALIGN_UP
#define ALIGN_UP(n, a)          (((n) + (a) - 1) & ~((a) - 1))
#endif

#define BWLOG(x)                RETAILMSG(1, x)
#define BWERR(x)                RETAILMSG(1, x)

#define BW_FRAME_MAX            2400        // 802.11 frame to and from NDIS
#define BW_PKT_MAX              1600        // Ethernet frame plus headers
#define BW_TX_SLOTS             128
#define BW_IOCTL_MAX            8192
#define BW_BUF_SIZE             (16 * 1024) // one frame of the chip
#define BW_EVENT_SLOTS          16
#define BW_EVENT_DATA           256
#define BW_EAPOL_SLOTS          4

#define BW_BSS_MAX              64
#define BW_BSS_IE_MAX           1024
#define BW_BSS_EXPIRE_MS        60000

// Requests to the connection thread
#define BW_REQ_NONE             0
#define BW_REQ_CONNECT          1
#define BW_REQ_DISCONNECT       2
#define BW_REQ_RESET            3

#define BW_CONN_IDLE            0
#define BW_CONN_JOINING         1
#define BW_CONN_RUN             2

#define BW_KEY_LEN              16
#define BW_KEY_PAIR_SLOT        4           // slots 0-3 = group key index
#define BW_KEY_GROUP_MAX        4

typedef struct {
    UCHAR       abBssid[6];
    WORD        wCapInfo;
    WORD        wBcnInt;
    WORD        wChanspec;
    UCHAR       bChan;
    UCHAR       cbSsid;
    UCHAR       abSsid[32];
    int         iRssi;
    DWORD       dwLastSeen;
    ULONGLONG   ullHostTime;
    DWORD       cbIes;
    UCHAR       abIes[BW_BSS_IE_MAX];
} BW_BSS;

typedef struct {
    DWORD       dwType;
    DWORD       dwStatus;
    DWORD       dwReason;
    DWORD       dwFlags;
    UCHAR       abAddr[6];
} BW_EVENT;

typedef struct {
    BOOL        fControl;
    DWORD       cb;                         // from the start of ab
    UCHAR      *pb;                         // control: the command (caller's)
    UCHAR       ab[BW_PKT_MAX];
} BW_TX_SLOT;

typedef struct _BW_ADAPTER {
    // Registry
    DWORD       dwPriority;
    DWORD       dwMaxClock;
    DWORD       fVerbose;
    CHAR        szCountry[4];

    // sdio.c
    volatile DWORD *pRegs;
    volatile DWORD *pGpio;
    volatile DWORD *pTimer;
    volatile DWORD *pCm;
    DWORD       dwBaseClock;
    DWORD       dwClock;
    DWORD       usGap;
    DWORD       usLast;
    DWORD       dwSdioErrors;

    // chip.c (csBus)
    CRITICAL_SECTION csBus;
    DWORD       dwWindow;
    DWORD       dwWlOnPin;          // chip power: GPIO, or 128 + n on the firmware's expander
    DWORD       dwChip, dwChipRev;
    DWORD       dwCc, dwCcRev, dwCcCaps, dwCcCapsExt, dwPmu, dwPmuRev;
    DWORD       dwSdioCore, dwSdioRev;
    DWORD       dwArmWrap, dwD11Wrap, dwRamCore, dwRamWrap, dwRamRev;
    DWORD       dwRamSize, dwSrSize;
    BOOL        fSaveRestore;
    DWORD       dwConsole;
    UCHAR      *pbBuf;                      // receive
    UCHAR      *pbTxBuf;
    BYTE        bTxSeq, bTxMax;
    HANDLE      hIntr;
    HANDLE      hBusThread;
    DWORD       dwBusThreadId;
    BOOL        fIntrInit;
    volatile BOOL fClosing;

    // Frames to the chip
    CRITICAL_SECTION csTx;
    BW_TX_SLOT *pTx;
    DWORD       iTx, nTx;
    HANDLE      hTxSpace;

    // Firmware commands
    CRITICAL_SECTION csIoctl;
    HANDLE      hIoctlDone;
    WORD        wIoctlId;
    volatile BOOL fIoctlWait;
    DWORD       cbIoctl;
    UCHAR      *pbIoctl;                    // 16 byte header, then the data

    // wl.c
    BOOL        fFirmwareUp;
    UCHAR       abMac[6];
    DWORD       dwIoType;
    CRITICAL_SECTION csBss;
    BW_BSS     *pBss;
    DWORD       nBss;
    BOOL        fBand5;
    CRITICAL_SECTION csEvent;
    BW_EVENT    aEvent[BW_EVENT_SLOTS];
    DWORD       iEvent, nEvent;

    // conn.c
    HANDLE      hConnThread;
    HANDLE      hStopEvent;
    HANDLE      hConnEvent;
    HANDLE      hConnDoneEvent;
    volatile LONG lConnReq;
    volatile DWORD dwConnState;
    volatile LONG lScanReq;
    PVOID       pvScanId;
    BOOL        fScanning;
    DWORD       dwScanStart;
    BOOL        fScanForJoin;
    BOOL        fConnStarted;
    UCHAR       abDesiredSsid[32];
    DWORD       cbDesiredSsid;
    DWORD       dwAuthAlgo, dwUcastCipher, dwMcastCipher;
    UCHAR       abBssid[6];
    UCHAR       bBssChan;
    WORD        wBssCapInfo;
    WORD        wAid;
    int         iRssi;
    DWORD       dwAssocTick;
    volatile BOOL fPairKey;
    CRITICAL_SECTION csEapol;               // EAPOL that overtakes the join
    volatile BOOL fRxOpen;                  // received frames go to NDIS
    volatile BOOL fEapolSent;
    DWORD       nEapol;
    DWORD       acbEapol[BW_EAPOL_SLOTS];
    UCHAR       aabEapol[BW_EAPOL_SLOTS][512];

    // wlanndis.c
    CRITICAL_SECTION csNdis;
    HANDLE      hRegThread;
    BOOL        fNdisRegistered;
    volatile BOOL fMiniportActive;
    volatile BOOL fPaused;
    HANDLE      hMiniport;
    HANDLE      hNblPool;
    PVOID       pRxNbl;
    PVOID       pRxMdl;
    UCHAR      *pRxFrame;

    // Counters
    DWORD       dwInterrupts, dwBusLoops, dwRxFrames, dwRxBad;
    DWORD       dwTxData, dwTxDataFail, dwTxNoKey, dwTxFull;
    DWORD       dwRxDataInd, dwRxDataDrop;
    DWORD       dwRxBytes, dwTxBytes;
} BW_ADAPTER, *PBW_ADAPTER;

//--- sdio.c -------------------------------------------------------------------
BOOL  BwSdioMap(PBW_ADAPTER pAd);
void  BwSdioUnmap(PBW_ADAPTER pAd);
BOOL  BwSdioStart(PBW_ADAPTER pAd);         // power, enumeration, bus set-up
void  BwSdioPowerOff(PBW_ADAPTER pAd);
BOOL  BwSdioReadByte(PBW_ADAPTER pAd, DWORD dwFunc, DWORD dwAddr, BYTE *pb);
BOOL  BwSdioWriteByte(PBW_ADAPTER pAd, DWORD dwFunc, DWORD dwAddr, BYTE b);
// cb: a multiple of 4; pv DWORD aligned. fInc: the address counts up.
BOOL  BwSdioTransfer(PBW_ADAPTER pAd, BOOL fWrite, DWORD dwFunc, DWORD dwAddr,
                     BOOL fInc, void *pv, DWORD cb);
BOOL  BwSdioEnableFunction(PBW_ADAPTER pAd, DWORD dwFunc, BOOL fOn);
void  BwSdioCardInterrupt(PBW_ADAPTER pAd, BOOL fOn);
BOOL  BwSdioInterruptPending(PBW_ADAPTER pAd);
DWORD BwMicros(PBW_ADAPTER pAd);
void  BwDelayUs(PBW_ADAPTER pAd, DWORD us);

//--- chip.c -------------------------------------------------------------------
BOOL  BwChipStart(PBW_ADAPTER pAd);         // identify, load and start firmware
BOOL  BwChipStartThread(PBW_ADAPTER pAd);
void  BwChipStopThread(PBW_ADAPTER pAd);
BOOL  BwChipSendFrame(PBW_ADAPTER pAd, const UCHAR *pbHeader, DWORD cbHeader,
                      const UCHAR *pbBody, DWORD cbBody);
void  BwChipWaitTxEmpty(PBW_ADAPTER pAd, DWORD dwMs);
// One firmware command; the answer (get) replaces the data. 0 = done, else the
// firmware's error code or BW_ERR_xxx.
#define BW_ERR_TIMEOUT          (-1000)
#define BW_ERR_PARAM            (-1001)
int   BwIoctl(PBW_ADAPTER pAd, BOOL fSet, DWORD dwCmd, void *pv, DWORD cb);
void  BwChipConsole(PBW_ADAPTER pAd);       // the firmware's own log
BYTE *BwLoadFile(LPCWSTR pszName, DWORD *pcb);

//--- wl.c ---------------------------------------------------------------------
int   BwVarGet(PBW_ADAPTER pAd, const char *pszName, void *pv, DWORD cb);
int   BwVarSet(PBW_ADAPTER pAd, const char *pszName, const void *pv, DWORD cb);
int   BwVarSetInt(PBW_ADAPTER pAd, const char *pszName, DWORD dw);
BOOL  BwWlStart(PBW_ADAPTER pAd);
BOOL  BwWlScan(PBW_ADAPTER pAd);
int   BwWlJoin(PBW_ADAPTER pAd, const BW_BSS *pBss, const UCHAR *pbRsn, DWORD cbRsn);
void  BwWlLeave(PBW_ADAPTER pAd);
BOOL  BwWlSetKey(PBW_ADAPTER pAd, DWORD dwSlot, const UCHAR *pbMac, const UCHAR *pbKey);
void  BwWlRxEvent(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb);     // bus thread
BOOL  BwWlPopEvent(PBW_ADAPTER pAd, BW_EVENT *pEvent);
void  BwWlFlushBss(PBW_ADAPTER pAd);
void  BwFormatMac(const UCHAR *pb, TCHAR *psz);                    // 20 characters

#define BW_E_SET_SSID           0
#define BW_E_AUTH               3
#define BW_E_DEAUTH             5
#define BW_E_DEAUTH_IND         6
#define BW_E_ASSOC              7
#define BW_E_DISASSOC           11
#define BW_E_DISASSOC_IND       12
#define BW_E_LINK               16
#define BW_E_ESCAN_RESULT       69
#define BW_EVENT_LINK_UP        0x01        // flags of BW_E_LINK

//--- conn.c -------------------------------------------------------------------
BOOL  BwConnStart(PBW_ADAPTER pAd);
void  BwConnStop(PBW_ADAPTER pAd);
BOOL  BwConnRequest(PBW_ADAPTER pAd, LONG lReq);
BOOL  BwConnRequestScan(PBW_ADAPTER pAd, PVOID pvRequestId);
void  BwConnRxFrame(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb);   // bus thread

//--- wlanndis.c ---------------------------------------------------------------
BOOL  BwNdisAttach(PBW_ADAPTER pAd);
void  BwNdisDetach(PBW_ADAPTER pAd);
BOOL  BwNdisIndicate(PBW_ADAPTER pAd, LONG lStatus, PVOID pvRequestId, PVOID pv, DWORD cb);
void  BwNdisScanDone(PBW_ADAPTER pAd, PVOID pvRequestId, BOOL fOk);
void  BwNdisRxFrame(PBW_ADAPTER pAd, const UCHAR *pb, DWORD cb);   // Ethernet frame

#endif
