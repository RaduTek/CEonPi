//
// rtwlanu.h
//
// Shared definitions for the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver
// (rtwlanu.dll).
//
// USBD loads the DLL for 0bda:8179 (RTL8188EU) or 0bda:f179 (RTL8188FTV) and
// calls USBDeviceAttach (rtwlanuusb.c). At attach the driver identifies the
// chip, reads the eFuse map and logs the MAC address (rtwlanuchip.c). It
// then powers the chip on (rtwlanufw.c), sets up the MAC, DMA,
// baseband and radio and starts the 8051 firmware (rtwlanuinit.c), and runs
// a receive thread and a passive scan (rtwlanurx.c). Then it registers an
// NDIS 6 Native 802.11 (ExtSTA) miniport (rtwlanundis.c): the OS asks for
// scans and reads the networks heard, and asks to connect, which the scan
// thread does (rtwlanuconn.c: open authentication and association, with
// management frames sent by rtwlanutx.c). Once associated, the miniport
// sends the OS's 802.11 data frames (rtwlanutx.c) and indicates the data
// frames the AP sends us. On WPA2 networks the OS runs the handshake and
// hands over the keys; the chip does CCMP (rtwlanukey.c).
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

// Firmware files (FILES entries in platform.bib)
#define RTWN_FW_FILE_88E        TEXT("\\Windows\\rtl8188eufw.bin")
#define RTWN_FW_FILE_88F        TEXT("\\Windows\\rtl8188fufw.bin")

// Largest register block one vendor request may carry
#define RTWN_REG_BLOCK_MAX      254

#define RTWN_MAX_BULK_OUT       4

// Chip family, from the USB product ID
#define RTWN_CHIP_88E           1   // RTL8188EU
#define RTWN_CHIP_88F           2   // RTL8188FU / RTL8188FTV

// Receive: bulk IN transfers kept queued, each one buffer
// Many, because most carry one or two frames: with 4 the receive FIFO of the
// RTL8188FTV overflows on a Pi 1 (see "802.11n" in docs/rtwlanu.md).
#define RTWN_RX_BUFFERS         32
#define RTWN_RX_BUF_SIZE        (16 * 1024)

// Passive scan: channels 1..13, dwell per channel (ms). One sweep at start,
// then one per OS scan request (OID_DOT11_SCAN_REQUEST).
#define RTWN_SCAN_FIRST_CHAN    1
#define RTWN_SCAN_LAST_CHAN     13
#define RTWN_SCAN_DWELL_MS      200
#define RTWN_MAX_BSS            32
// IEs kept per network (beacon body after the fixed fields; longer bodies
// are cut at an IE boundary), and how long a network stays in the list
// reported to the OS after its last beacon
#define RTWN_BSS_IE_MAX         768
#define RTWN_BSS_EXPIRE_MS      60000

// Beacon-rate check (diagnostic, off): set RTWN_DWELL_TEST to 1 to stay on
// each channel a network was heard on (at most RTWN_DWELL_MAX_CHANS) this
// long after the first sweep, logging beacons and DIG per period
#define RTWN_DWELL_TEST         0
#define RTWN_DWELL_MS           20000
#define RTWN_DWELL_MAX_CHANS    3

// Transmit: each frame is a bulk OUT transfer of a descriptor (32 bytes, 40
// on the 8188F) and the frame. Management frames go one at a time on the
// first endpoint. Unicast data is queued and goes out on the second,
// RTWN_TX_INFLIGHT transfers at a time, plain TCP acknowledgements first
// (behind the data of a send they would slow down what we receive). A sender waits while RTWN_TX_SENDER_MAX frames are queued or in
// flight; the RX thread (TCP answers from the receive indication) may use all
// slots, because the chip loses received frames while that thread waits.
// Management and group frames go at CCK 1M; unicast data at the rate chosen
// by rate control (rtwlanurate.c).
#define RTWN_TX_BUF_SIZE        4096
#define RTWN_TX_TIMEOUT         1000    // ms per transfer
#define RTWN_TX_SLOTS           128     // data frames queued or in flight
#define RTWN_TX_SENDER_MAX      16
#define RTWN_TX_INFLIGHT        8
#define RTWN_TX_SLOT_SIZE       2560    // descriptor + largest frame + QoS + CCMP header
#define RTWN_TX_PIPES           2       // bulk OUT endpoints used (HQ, NQ)
#define RTWN_TX_DATA_RATE       3       // first data rate after association: CCK 11M
#define RTWN_FRAME_MAX          2346    // largest 802.11 frame (MPDU) sent or indicated
#define RTWN_DATA_LOG_MAX       3       // first data frames logged each way
#define RTWN_DATA_STATS_MS      30000   // data counters logged this often while connected

// Connection to an access point (open system authentication, then
// association), each step retried; then the link is watched for beacons.
#define RTWN_AUTH_TRIES         3
#define RTWN_AUTH_WAIT_MS       300
#define RTWN_ASSOC_TRIES        3
#define RTWN_ASSOC_WAIT_MS      500
#define RTWN_LISTEN_INTERVAL    10      // beacon intervals (we never sleep)
#define RTWN_BEACON_LOSS_MS     10000   // no beacon from the AP this long = lost
#define RTWN_MGMT_MAX           1024    // largest management frame kept
#define RTWN_MGMT_SLOTS         4       // frames from the AP queued for the scan thread
#define RTWN_REQ_WAIT_MS        8000    // OID side wait for a disconnect

// WPA2 (rtwlanukey.c): CCMP keys in the chip's key table; the driver adds
// the CCMP header on transmit, checks and strips it (and the MIC) on receive.
#define RTWN_KEY_GROUP_MAX      4       // group keys: key index 0-3 = key table entry
#define RTWN_KEY_PAIR_SLOT      4       // key table entry of the pairwise key
#define RTWN_KEY_LEN            16      // CCMP (AES-128) key
#define RTWN_CCMP_HDR_LEN       8
#define RTWN_CCMP_MIC_LEN       8
#define RTWN_TIDS               16      // replay counters of the pairwise key
#define RTWN_EXEMPT_MAX         32      // privacy exemption list entries kept
#define RTWN_KEY_LOG_MAX        3       // first protected frames received, logged

// Rate control (rtwlanurate.c): AMRR every RTWN_DIG_PERIOD_MS on the TX
// reports of unicast data frames. Rate indexes 0-3 CCK 1-11M, 4-11 OFDM
// 6-54M.
#define RTWN_RATE_COUNT         12      // (without the MCS rates, 12-19)
#define RTWN_TX_HT_RATE         15      // first data rate with 802.11n: MCS 3
#define RTWN_AMRR_MIN_FRAMES    10      // reports a period needs before a decision
#define RTWN_AMRR_MIN_SUCCESS   1       // good periods before a rate increase
#define RTWN_AMRR_MAX_SUCCESS   10      // (doubled after a failed increase, up to this)
#define RTWN_RPT_LOG_MAX        3       // first TX reports logged raw
#define RTWN_RATE_LOG_MAX       20      // rate changes logged per connection

// RtwnKeyRxCheck results
#define RTWN_RXKEY_OK           0
#define RTWN_RXKEY_NOKEY        1
#define RTWN_RXKEY_REPLAY       2
#define RTWN_RXKEY_BAD          3       // no ExtIV bit
#define RTWN_RXKEY_SWDEC        4       // not decrypted by the chip (dropped)

// 802.11n receive (rtwlanuht.c): HT rate indexes, block ack sessions with a
// reorder window per traffic ID
#define RTWN_RATE_MCS0          12      // hardware rate index of MCS 0
#define RTWN_MCS_COUNT          8
#define RTWN_BA_TIDS            8
#define RTWN_BA_WINDOW          64      // frames; divides the 4096 sequence numbers
#define RTWN_BA_FRAME_MAX       2400
#define RTWN_BA_GAP_MS          60      // wait this long for a missing frame
#define RTWN_TXBA_TRIES         3       // block ack requests per connection

// Connection states (dwConnState)
#define RTWN_CONN_IDLE          0
#define RTWN_CONN_JOINING       1       // authentication / association
#define RTWN_CONN_RUN           2       // associated

// Requests from the miniport to the scan thread (lConnReq)
#define RTWN_REQ_NONE           0
#define RTWN_REQ_CONNECT        1
#define RTWN_REQ_DISCONNECT     2       // OID_DOT11_DISCONNECT_REQUEST
#define RTWN_REQ_RESET          3       // OID_DOT11_RESET_REQUEST

// NDIS adapter registration retries (NDIS may not be up yet at boot)
#define RTWN_REG_RETRIES        30
#define RTWN_REG_RETRY_MS       2000

// Dynamic initial gain (DIG): every RTWN_DIG_PERIOD_MS the OFDM false
// alarm count of the period moves the OFDM initial gain index (IGI;
// higher = less sensitive) within [floor, MAX]: above LARGE +4, above HIGH
// +2, above MID +1, below LOW -1. Thresholds are counts per period.
// Measured: a clean channel (few OFDM CRC-error frames, full beacon counts)
// shows 150-900 per period; the noise sets in like a cliff (one IGI step
// lower: 5000-20000). So a LARGE period makes its IGI "forbidden": the floor
// stays one above it for RTWN_DIG_FLOOR_PERIODS, then falls back to MIN.
#define RTWN_DIG_PERIOD_MS      2000
#define RTWN_DIG_IGI_MIN        0x1E
#define RTWN_DIG_IGI_MAX        0x3E
#define RTWN_DIG_FA_LARGE       4096
#define RTWN_DIG_FA_HIGH        2000
#define RTWN_DIG_FA_MID         1200
#define RTWN_DIG_FA_LOW         400
#define RTWN_DIG_FLOOR_PERIODS  150     // 5 minutes

// Received frames by modulation (RX descriptor rate index)
#define RTWN_RATE_CCK           0       // 1-11 Mbit/s, 802.11b
#define RTWN_RATE_OFDM          1       // 6-54 Mbit/s, 802.11g
#define RTWN_RATE_HT            2       // MCS, 802.11n
#define RTWN_RATE_CLASSES       3

typedef struct
{
    HANDLE              hEvent;
    USB_TRANSFER        hXfer;
    UCHAR              *pData;
    ULONG               paData;
} RTWN_RX_BUF;

// One network heard by the scan
typedef struct
{
    UCHAR               abBssid[6];
    UCHAR               bChan;          // from the DS parameter IE (0 = none)
    UCHAR               bTunedChan;     // channel the radio was on
    UCHAR               cbSsid;
    CHAR                szSsid[33];
    int                 iRssi;          // strongest seen, dBm
    int                 iRssiLast;      // last beacon, dBm
    WORD                wCapInfo;
    WORD                wBcnInt;        // beacon interval, TU (1.024 ms)
    DWORD               dwBeacons;
    DWORD               dwDwellBase;    // dwBeacons when the dwell started
    UCHAR               bRate;          // rate index of the last beacon
    UCHAR               bRateClass;     // RTWN_RATE_* of the last beacon
    DWORD               dwLastSeen;     // GetTickCount of the last beacon
    ULONGLONG           ullTimestamp;   // TSF of the last beacon
    ULONGLONG           ullHostTime;    // FILETIME of the last beacon
    WORD                cbIes;
    UCHAR               abIes[RTWN_BSS_IE_MAX];
} RTWN_BSS;

// A data frame on its way to the chip
typedef struct
{
    HANDLE              hEvent;         // the (last) transfer is done
    USB_TRANSFER        hXfer;
    DWORD               dwTick;         // when it was issued
    BOOL                fHt;            // QoS frame: needs a sequence number
    BOOL                fEncrypt;       // CCMP header at cbCcmp, needs its packet number
    DWORD               cbCcmp;
    DWORD               cbFrame;
    USB_TRANSFER        hZlp;           // zero-length packet after it, or NULL
    DWORD               cbXfer;
    UCHAR              *pData;
    ULONG               paData;
} RTWN_TX_SLOT;

// A FIFO of slot numbers
typedef struct
{
    DWORD               iHead;
    DWORD               n;
    UCHAR               ab[RTWN_TX_SLOTS];
} RTWN_TX_FIFO;

// A frame waiting in a reorder window, and a block ack session
typedef struct
{
    DWORD               cb;             // 0 = empty
    int                 iRssi;
    UCHAR               bRate;
    DWORD               dwRxDw0;
} RTWN_BA_SLOT;

typedef struct
{
    BOOL                fActive;
    WORD                wStart;         // next sequence number to hand up
    WORD                wWindow;
    DWORD               nStored;
    DWORD               dwGapTick;      // when the wait for wStart began
    UCHAR              *pData;          // RTWN_BA_WINDOW * RTWN_BA_FRAME_MAX
    RTWN_BA_SLOT        aSlot[RTWN_BA_WINDOW];  // by sequence number
} RTWN_RX_BA;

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
    DWORD               cbTxDesc;       // TX descriptor: 32 (8188E) or 40 (8188F)
    DWORD               dwSysCfg;
    DWORD               dwEfuseUsed;    // physical eFuse bytes in use
    UCHAR               abRom[RTWN_EFUSE_MAP_LEN];
    UCHAR               abMac[6];

    // Radio (W3)
    BOOL                fHwReady;       // MAC/BB/RF initialized
    BOOL                fCckHiPwr;      // HSSI_PARAM2 CCK high power (RSSI)
    DWORD               dwRfChnlBw;     // cached RF CHNLBW of chain 0
    volatile UCHAR      bChan;          // current channel
    UCHAR               bIgi;           // current OFDM initial gain index
    UCHAR               bIgiFloor;      // DIG lower bound (forbidden IGI + 1)
    DWORD               dwIgiFloorLeft; // periods until the floor resets
    UCHAR               bPwrGroup;      // TX power channel group set (0xFF = none)
    DWORD               dwPwrGroupsLogged;

    // Receive (W3)
    USB_PIPE            hPipeIn;
    HANDLE              hStopEvent;
    HANDLE              hRxThread;
    HANDLE              hScanThread;
    RTWN_RX_BUF         aRx[RTWN_RX_BUFFERS];
    CRITICAL_SECTION    csBss;
    DWORD               nBss;
    RTWN_BSS            aBss[RTWN_MAX_BSS];
    DWORD               dwRxXfers;
    DWORD               dwRxXferErrors;
    DWORD               dwRxFrames;
    DWORD               dwRxBeacons;
    DWORD               dwRxReports;    // non-frame (report) transfers
    DWORD               dwRxBad;        // bad descriptors / CRC errors
    DWORD               dwRxBytes;      // bytes in successful transfers
    DWORD               dwRxMgmt;       // good frames by 802.11 type
    DWORD               dwRxCtrl;
    DWORD               dwRxData;
    DWORD               dwRxMaxPkts;    // most frames seen in one transfer
    DWORD               adwRxGood[RTWN_RATE_CLASSES];  // good frames by modulation
    DWORD               adwRxCrc[RTWN_RATE_CLASSES];   // CRC errors (dwell only)

    // Scan requests from the OS (rtwlanundis.c -> scan thread)
    HANDLE              hScanReqEvent;
    volatile BOOL       fScanPending;
    PVOID               pvScanRequestId;
    DWORD               dwSweeps;

    // Transmit (rtwlanutx.c): a pipe per bulk OUT endpoint (management
    // frames on the first, the high queue); csTx serializes the buffer.
    DWORD               nTxPipes;
    USB_PIPE            ahPipeOut[RTWN_TX_PIPES];
    CRITICAL_SECTION    csTx;
    HANDLE              hTxEvent;
    UCHAR              *pTxBuf;
    ULONG               paTxBuf;
    CRITICAL_SECTION    csTxData;       // guards the data slots and wTxSeq
    RTWN_TX_SLOT        aTx[RTWN_TX_SLOTS];
    UCHAR              *pTxSlots;       // the buffers, one block
    ULONG               paTxSlots;
    RTWN_TX_FIFO        fifoFree;
    RTWN_TX_FIFO        fifoAck;        // to be sent: plain TCP acknowledgements
    RTWN_TX_FIFO        fifoData;       // to be sent: the rest
    RTWN_TX_FIFO        fifoBusy;       // in flight, oldest first
    HANDLE              hTxRoom;        // a slot has become free
    HANDLE              hTxWork;        // frames wait for a transfer to end
    HANDLE              hTxThread;
    volatile BOOL       fTxStop;
    DWORD               dwRxThreadId;
    DWORD               dwTxAcks;       // frames sent through fifoAck
    DWORD               dwTxRxFull;     // times the RX thread had to wait for a slot
    WORD                wTxSeq;         // sequence number of the next QoS frame
    DWORD               dwTxFull;       // sends that had to wait for a slot
    DWORD               dwTxAgg;        // frames sent with aggregation allowed
    DWORD               dwTxMgmt;
    DWORD               dwTxData;
    DWORD               dwTxErrors;
    DWORD               dwTxZlp;        // zero-length packets sent after a transfer

    // Rate control (rtwlanurate.c). Set at association by the scan thread;
    // the TX path reads bTxRate / fRate11b, the RX thread counts reports.
    DWORD               dwRateMask;     // bit n: the AP supports rate index n
    BOOL                fRate11b;       // 802.11b rate table (AP without OFDM)
    volatile UCHAR      bTxRate;        // unicast data rate index
    DWORD               dwAmrrSuccess;
    DWORD               dwAmrrThreshold;
    BOOL                fAmrrRecovery;
    volatile LONG       lRptTx;         // TX reports this period
    volatile LONG       lRptRetry;      // of which retried or failed
    DWORD               dwRptTotal;
    DWORD               dwRptRetried;
    DWORD               dwRptFailed;
    DWORD               dwRptOther;     // reports that are not TX reports
    DWORD               dwRateUp;
    DWORD               dwRateDown;

    // 802.11n receive (rtwlanuht.c); csBa guards aBa
    volatile BOOL       fHt;            // joining: offered; associated: agreed
    // Sending with 802.11n (8188E only)
    BOOL                fHtTx;          // QoS frames at MCS rates
    BOOL                fHtSgi;         // the AP receives the short guard interval
    UCHAR               bHtMcs;         // MCS 0-7 the AP receives
    UCHAR               bHtDensity;     // A-MPDU spacing the AP needs
    UCHAR               bTxBaToken;
    UCHAR               bTxAggMax;      // descriptor MAX_AGG
    DWORD               dwTxBaTries;
    volatile BOOL       fTxAgg;         // block ack session for TID 0 stands
    CRITICAL_SECTION    csBa;
    RTWN_RX_BA          aBa[RTWN_BA_TIDS];
    int                 iRssiData;      // last measured: only the first frame of
                                        // an A-MPDU has a PHY status
    DWORD               adwRxMcs[RTWN_MCS_COUNT];
    DWORD               dwBaReordered;  // frames that had to wait
    DWORD               dwBaGaps;       // sequence numbers that never came
    DWORD               dwBaOld;        // received twice, or too late
    DWORD               dwBaBars;
    DWORD               dwRxAmsdu;

    // Connection (rtwlanuconn.c), run by the scan thread. The miniport
    // sets the parameters and lConnReq, then hConnEvent; the RX thread
    // passes management frames from the AP (one slot, under csConn).
    HANDLE              hConnEvent;
    HANDLE              hConnDoneEvent; // a disconnect / reset request is done
    volatile LONG       lConnReq;       // RTWN_REQ_*
    volatile DWORD      dwConnState;    // RTWN_CONN_*
    BOOL                fConnStarted;   // connection start indicated, no completion yet
    UCHAR               abDesiredSsid[32];
    DWORD               cbDesiredSsid;
    DWORD               dwAuthAlgo;     // DOT11_AUTH_ALGORITHM
    DWORD               dwUcastCipher;  // DOT11_CIPHER_ALGORITHM
    DWORD               dwMcastCipher;
    UCHAR               abBssid[6];     // AP being joined or joined
    UCHAR               bBssChan;
    WORD                wBssCapInfo;
    WORD                wAid;
    volatile DWORD      dwLastBeacon;   // GetTickCount of the AP's last beacon
    DWORD               dwAssocTick;    // GetTickCount when associated
    CRITICAL_SECTION    csConn;         // guards the management frame queue
    DWORD               iMgmtRx;        // oldest queued frame
    DWORD               nMgmtRx;        // frames queued
    DWORD               acbMgmtRx[RTWN_MGMT_SLOTS];
    UCHAR               aabMgmtRx[RTWN_MGMT_SLOTS][RTWN_MGMT_MAX];
    DWORD               dwRxToUs;       // management frames addressed to us

    // NDIS miniport (rtwlanundis.c). csNdis guards fMiniportActive and
    // fPaused against status indications from the scan thread and receive
    // indications from the RX thread (both made while holding it).
    CRITICAL_SECTION    csNdis;
    PVOID               hMiniport;      // NDIS_HANDLE
    HANDLE              hRegThread;
    BOOL                fNdisRegistered;
    volatile BOOL       fMiniportActive;
    volatile BOOL       fPaused;
    // Receive indication: one NET_BUFFER_LIST over one buffer, indicated
    // with NDIS_RECEIVE_FLAGS_RESOURCES (NDIS is done with it on return)
    PVOID               hNblPool;       // NDIS_HANDLE
    PVOID               pRxNbl;         // PNET_BUFFER_LIST
    PVOID               pRxMdl;         // PMDL
    UCHAR              *pRxFrame;       // RTWN_FRAME_MAX bytes
    DWORD               dwRxDataInd;    // data frames indicated to the OS
    DWORD               dwRxDataDrop;   // data frames not for us / not indicated
    DWORD               dwTxDataFail;   // sends completed with an error

    // WPA2 keys (rtwlanukey.c): csKey guards the key state and the key
    // table writes; packet numbers are 48-bit.
    CRITICAL_SECTION    csKey;
    BOOL                fPairKey;       // pairwise key installed
    DWORD               dwGroupKeys;    // bit n: group key index n installed
    ULONGLONG           ullTxPn;        // last packet number sent
    ULONGLONG           aullRxPnPair[RTWN_TIDS];
    ULONGLONG           aullRxPnGroup[RTWN_KEY_GROUP_MAX];
    DWORD               nExempt;        // privacy exemption list from the OS
    USHORT              awExemptType[RTWN_EXEMPT_MAX];
    USHORT              awExemptAction[RTWN_EXEMPT_MAX];
    USHORT              awExemptPkt[RTWN_EXEMPT_MAX];
    DWORD               dwTxEncrypted;
    DWORD               dwTxNoKey;      // sends refused: encryption needed, no key
    DWORD               dwRxDecrypted;  // protected frames accepted
    DWORD               dwRxReplay;
    DWORD               dwRxNoKey;
    DWORD               dwRxKeyBad;
    DWORD               dwRxUnencDrop;  // unencrypted, excluded and not exempt
    DWORD               dwRxSwDec;      // protected, marked SWDEC: dropped
    DWORD               dwRxIcvErr;     // ICV/MIC errors reported by the chip
    DWORD               dwRxProt;       // protected frames seen (for the log)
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

// rtwlanufw.c
BOOL RtwnSetBits1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR bClr, UCHAR bSet);
BOOL RtwnSetBits2(PRTWN_ADAPTER pAd, WORD wAddr, WORD wClr, WORD wSet);
BOOL RtwnSetBits4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD dwClr, DWORD dwSet);
BOOL RtwnWaitBits(PRTWN_ADAPTER pAd, WORD wAddr, DWORD cb, DWORD dwMask,
                  DWORD dwWant, DWORD dwTimeoutMs, DWORD dwSleepMs, DWORD *pdwLast);
BOOL RtwnPowerOn(PRTWN_ADAPTER pAd);
BOOL RtwnLoadFirmware(PRTWN_ADAPTER pAd);

// rtwlanuinit.c
BOOL RtwnHwInit(PRTWN_ADAPTER pAd);
BOOL RtwnSetChannel(PRTWN_ADAPTER pAd, UCHAR bChan);
BOOL RtwnDigUpdate(PRTWN_ADAPTER pAd, DWORD *pdwOfdmFa, DWORD *pdwCckFa);

// rtwlanurx.c
BOOL RtwnRxStart(PRTWN_ADAPTER pAd);
void RtwnRxStop(PRTWN_ADAPTER pAd);
BOOL RtwnSweep(PRTWN_ADAPTER pAd);
BOOL RtwnRequestScan(PRTWN_ADAPTER pAd, PVOID pvRequestId);
void RtwnFlushBss(PRTWN_ADAPTER pAd);
void RtwnFormatMac(const UCHAR *pb, TCHAR *psz);

// rtwlanutx.c. RtwnTxMgmt from the scan thread, blocks until the transfer
// ends; RtwnTxData from the miniport's send handler (any thread), blocks only
// while all slots are in flight.
// fEncrypt: CCMP with the pairwise key (fails if there is none).
BOOL RtwnTxStart(PRTWN_ADAPTER pAd);
void RtwnTxFlush(PRTWN_ADAPTER pAd);
void RtwnTxStop(PRTWN_ADAPTER pAd);
BOOL RtwnTxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb);
BOOL RtwnTxData(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb, BOOL fEncrypt);

// rtwlanukey.c
void RtwnKeyInit(PRTWN_ADAPTER pAd);
void RtwnKeyDeinit(PRTWN_ADAPTER pAd);
void RtwnKeyClearAll(PRTWN_ADAPTER pAd);
BOOL RtwnKeySet(PRTWN_ADAPTER pAd, DWORD dwSlot, const UCHAR *pbMac, const UCHAR *pbKey);
BOOL RtwnKeyHavePair(PRTWN_ADAPTER pAd);
BOOL RtwnKeyTxHeader(PRTWN_ADAPTER pAd, UCHAR *pbCcmp);
DWORD RtwnKeyRxCheck(PRTWN_ADAPTER pAd, BOOL fGroup, const UCHAR *pbCcmp, DWORD dwTid,
                     ULONGLONG *pullPn);
void RtwnKeySetExemptions(PRTWN_ADAPTER pAd, const USHORT *pw, DWORD n);
BOOL RtwnKeyRxExempt(PRTWN_ADAPTER pAd, WORD wType, BOOL fGroup);
void RtwnKeyLogStats(PRTWN_ADAPTER pAd);

// rtwlanurate.c
void RtwnRateInit(PRTWN_ADAPTER pAd, const UCHAR *pIes, DWORD cbIes,
                  const UCHAR *pBcnIes, DWORD cbBcnIes);            // scan thread
void RtwnRateRxReport(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb); // RX thread
void RtwnRateUpdate(PRTWN_ADAPTER pAd);                             // scan thread
void RtwnRateLogStats(PRTWN_ADAPTER pAd);
LPCTSTR RtwnRateText(UCHAR bRate);

// rtwlanuht.c. Scan thread: join, action frames, stop; RX thread: RtwnHtRx*
void RtwnHtJoin(PRTWN_ADAPTER pAd, const UCHAR *pBcnIes, DWORD cbBcnIes);
DWORD RtwnHtAssocIes(PRTWN_ADAPTER pAd, UCHAR *p);
void RtwnHtAssocDone(PRTWN_ADAPTER pAd, const UCHAR *pIes, DWORD cbIes);
void RtwnHtRxAction(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb);
void RtwnHtTxPoll(PRTWN_ADAPTER pAd);
void RtwnBaStopAll(PRTWN_ADAPTER pAd);
void RtwnHtLogStats(PRTWN_ADAPTER pAd);
void RtwnHtRxData(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb, int iRssi, UCHAR bRate,
                  DWORD dwRxDw0);
void RtwnHtRxBar(PRTWN_ADAPTER pAd, const UCHAR *p, DWORD cb);
DWORD RtwnHtRxWait(PRTWN_ADAPTER pAd);
void RtwnHtRxTimeout(PRTWN_ADAPTER pAd);

// rtwlanuconn.c
BOOL RtwnConnRequest(PRTWN_ADAPTER pAd, LONG lReq);         // miniport (OID)
void RtwnConnRun(PRTWN_ADAPTER pAd);                        // scan thread
void RtwnConnRxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb);  // RX thread

// rtwlanundis.c
BOOL RtwnNdisAttach(PRTWN_ADAPTER pAd);
void RtwnNdisDetach(PRTWN_ADAPTER pAd);
void RtwnNdisScanDone(PRTWN_ADAPTER pAd, PVOID pvRequestId, BOOL fOk);
// RX thread: a data frame (802.11 header + body, no FCS) received while
// associated; indicated to the OS if it comes from the AP and is for us.
// dwRxDw0: the first RX descriptor dword (security fields, for the log).
void RtwnNdisRxData(PRTWN_ADAPTER pAd, const UCHAR *pWh, DWORD cb, int iRssi, UCHAR bRate,
                    DWORD dwRxDw0);
// NdisMIndicateStatusEx if the miniport is active (lStatus: NDIS_STATUS_*)
BOOL RtwnNdisIndicate(PRTWN_ADAPTER pAd, LONG lStatus, PVOID pvRequestId,
                      PVOID pvBuf, DWORD cb);

#endif // __RTWLANU_H__
