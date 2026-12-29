//
// cpipe.h
//
// CDwcPipe: one USB endpoint as seen by the CE USB host library. A pipe
// keeps a FIFO queue of transfers and runs the transfer at the head of the
// queue on one host channel, one attempt at a time.
//
// Control pipes, then bulk and interrupt pipes (interrupt adds a
// start-of-frame scheduler so each poll happens one interval apart), and
// control/bulk split transactions for a full/low speed device behind a high
// speed hub's transaction translator (m_fDoSplit / m_pTt).
//
#ifndef __CPIPE_H__
#define __CPIPE_H__

#include <windows.h>
#include <globals.hpp>
#include <pipeabs.hpp>
#include "dwccore.h"

class CDwcHcd;
class CDwcTt;

// One packet of an isochronous transfer
typedef struct _DWC_ISOCH_PACKET
{
    DWORD   dwLength;
    DWORD   dwError;            // USB_xxx_ERROR
} DWC_ISOCH_PACKET;

#define DWC_ISOCH_MAX_FRAMES    1024    // packets of one transfer

// Stages of a transfer. Non-control transfers only use the data stage.
#define DWC_STAGE_SETUP         0
#define DWC_STAGE_DATA          1
#define DWC_STAGE_STATUS        2

// Size of the block allocated per control transfer: the 8 byte SETUP packet
// at offset 0 and a scratch buffer for the status stage at offset 64.
#define DWC_CTL_BLOCK_SIZE      128
#define DWC_CTL_STATUS_OFFSET   64

// Alignment (bytes) a client buffer needs, physical and virtual, for a bulk
// transfer to be DMAed directly instead of copied: the ARM1176 L1 data cache
// line, so cache maintenance on it stays inside the buffer.
#define DWC_DIRECT_ALIGN        32

#define DWC_MAX_ERRORS          3       // transaction errors before giving up
#define DWC_ABORT_WAIT_MS       200     // wait for a channel to halt on abort
#define DWC_SPLIT_LATE_UFRAMES  32      // an interrupt split this late starts in any microframe up to
#define DWC_LAST_START_UFRAME   5       // this one, not only in its reserved one
#define DWC_LS_SHARE_LATE       128     // a split poll this late may share its frame with a low speed one
#define DWC_MAX_CSPLIT_NYET     8       // complete-split NYET retries before restart

typedef struct _DWC_TRANSFER
{
    struct _DWC_TRANSFER *pNext;

    // IssueTransfer parameters
    UCHAR   bAddress;
    LPTRANSFER_NOTIFY_ROUTINE lpfnCallback;
    LPVOID  lpvCallbackParameter;
    DWORD   dwFlags;
    DWORD   dwBufferSize;
    LPVOID  lpvBuffer;
    LPCVOID lpvCancelId;
    LPBOOL  lpfComplete;
    LPDWORD lpdwBytesTransferred;
    LPDWORD lpdwError;

    // DMA memory from CPhysMem
    PUCHAR  pCtlVa;             // control: SETUP packet + status scratch
    ULONG   paCtl;
    PUCHAR  pDataVa;            // copy of the client data buffer (NULL when direct)
    ULONG   paData;             // physical address the data stage DMAs to/from
    BOOL    fDirect;            // DMA straight to the client buffer (paData = client PA)

    // Progress
    DWORD   dwStage;
    DWORD   cbDone;             // data bytes transferred so far
    DWORD   dwPid;              // PID of the next data packet
    BOOL    fDataPidInit;       // dwPid seeded from the pipe toggle (non-control)
    DWORD   dwErrCount;
    DWORD   dwUsbError;         // result
    BOOL    fAborting;          // AbortTransfer is waiting for the channel
    BOOL    fBusError;          // the core reported an AHB (DMA) error

    // Split transaction state (full/low speed device behind a high speed hub)
    BOOL    fCompleteSplit;     // FALSE = doing start-split, TRUE = complete-split
    DWORD   dwNakCount;         // consecutive NAKs (throttle)
    DWORD   dwNyetCount;        // consecutive complete-split NYETs

    // Current attempt on the channel
    BOOL    fAttemptIn;
    DWORD   cbAttempt;
    DWORD   dwAttemptPackets;

    // Isochronous transfers (cisoch.cpp)
    DWORD   dwIsochFrames;      // packets, 0 for all other transfers
    DWORD   dwIsochNext;        // the packet on the channel or the next to send
    DWORD   dwIsochQueued;      // packets given to the OAL's ISR
    BOOL    fReported;          // the client was told that it is complete
    DWC_ISOCH_PACKET *pIsoch;
    LPDWORD lpdwIsochErrors;    // the client's arrays
    LPDWORD lpdwIsochLengths;
} DWC_TRANSFER;

class CDwcPipe : public CPipeAbs
{
public:
    CDwcPipe(IN const LPCUSB_ENDPOINT_DESCRIPTOR lpEndpointDescriptor,
             IN const BOOL fIsLowSpeed, IN const BOOL fIsHighSpeed,
             IN const UCHAR bDeviceAddress,
             IN const UCHAR bHubAddress, IN const UCHAR bHubPort,
             IN const PVOID ttContext,
             IN CDwcHcd * const pHcd);
    virtual ~CDwcPipe();

    // CPipeAbs interface
    virtual HCD_REQUEST_STATUS OpenPipe(void);
    virtual HCD_REQUEST_STATUS ClosePipe(void);
    virtual HCD_REQUEST_STATUS IssueTransfer(
                                IN const UCHAR address,
                                IN LPTRANSFER_NOTIFY_ROUTINE const lpfnCallback,
                                IN LPVOID const lpvCallbackParameter,
                                IN const DWORD dwFlags,
                                IN LPCVOID const lpvControlHeader,
                                IN const DWORD dwStartingFrame,
                                IN const DWORD dwFrames,
                                IN LPCDWORD const aLengths,
                                IN const DWORD dwBufferSize,
                                IN_OUT LPVOID const lpvBuffer,
                                IN const ULONG paBuffer,
                                IN LPCVOID const lpvCancelId,
                                OUT LPDWORD const adwIsochErrors,
                                OUT LPDWORD const adwIsochLengths,
                                OUT LPBOOL const lpfComplete,
                                OUT LPDWORD const lpdwBytesTransferred,
                                OUT LPDWORD const lpdwError);
    virtual HCD_REQUEST_STATUS AbortTransfer(
                                IN const LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                                IN const LPVOID lpvNotifyParameter,
                                IN LPCVOID lpvCancelId);
    virtual HCD_REQUEST_STATUS IsPipeHalted(OUT LPBOOL const lpbHalted);
    virtual void ClearHaltedFlag(void);
    virtual void ChangeMaxPacketSize(IN const USHORT wMaxPacketSize);

    // Called by CDwcHcd with the controller lock held. Finished transfers
    // are appended to *ppDone and completed later without the lock.
    virtual void OnChannelInterrupt(int iChannel, DWORD dwHcint, DWC_TRANSFER **ppDone);
    virtual void OnDisconnect(DWC_TRANSFER **ppDone);
    // Interrupt pipes: start the poll if it is due. Otherwise returns the
    // milliseconds until it is, 0 = watch every start of frame, or
    // DWC_NO_FRAME_WAIT if the pipe is not waiting.
    virtual DWORD ServiceFrameWait(void);
    // The OAL's ISR has sent packets of this isochronous pipe
    virtual void OnIsochProgress(DWC_TRANSFER **ppDone) { UNREFERENCED_PARAMETER(ppDone); }
    void Kick(void);
    BOOL IsWaitingForChannel(void) const { return m_fWaitingChannel; }

    // Report the results of finished transfers to their owners. Must be
    // called without the controller lock.
    static void CompleteList(CDwcHcd *pHcd, DWC_TRANSFER *pList);

    CDwcPipe *m_pNextPipe;      // list of open pipes, owned by CDwcHcd

protected:
    void StartAttempt(void);
    void OnSplitInterrupt(DWORD dwHcint, DWORD dwStage, DWORD dwBytesLeft,
                          DWORD dwNextPid, DWC_TRANSFER **ppDone);
    void RetrySplit(void);              // interrupt: wait one interval; else now
    void ScheduleNextInterval(void);    // interrupt pipes: wait one interval
    void ScheduleFrame(DWORD dwFrame);  // interrupt pipes: wait for this frame
    void ClearFrameWait(void);          // drop a pending frame wait
    void ReleaseChannel(void);
    void Finish(DWC_TRANSFER *pTransfer, DWORD dwUsbError, DWC_TRANSFER **ppDone);
    static void AppendDone(DWC_TRANSFER *pTransfer, DWORD dwUsbError, DWC_TRANSFER **ppDone);
    virtual void AbortOne(DWC_TRANSFER *pTransfer, LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                  LPVOID lpvNotifyParameter);
    static void Complete(CDwcHcd *pHcd, DWC_TRANSFER *pTransfer);
    static void FreeTransfer(CDwcHcd *pHcd, DWC_TRANSFER *pTransfer);

    CDwcHcd * const m_pHcd;
    const UCHAR     m_bEpType;          // USB_ENDPOINT_TYPE_xxx
    const BOOL      m_fLowSpeed;
    const BOOL      m_fHighSpeed;
    const UCHAR     m_bHubAddress;      // TT hub address (nearest high speed hub)
    const UCHAR     m_bHubPort;         // port on that hub
    const UCHAR     m_bInterval;        // endpoint bInterval (interrupt pipes)
    const BOOL      m_fDoSplit;         // device is behind a TT; use split transactions
    CDwcTt * const  m_pTt;              // the transaction translator (ttContext), or NULL
    USHORT          m_wMaxPacket;
    DWORD           m_dwInterval;       // poll interval in HFNUM units
    DWORD           m_dwUnitsPerMs;     // HFNUM units per ms: 8 on a high speed bus, else 1
    BOOL            m_fTickPoll;        // timed by the kernel tick, not by start of frame

    BOOL            m_fOpen;
    BOOL            m_fHalted;
    BOOL            m_fLoggedData;      // first data packet logged (bring-up aid)
    BOOL            m_fLoggedLsBlock;   // logged the low-speed-behind-FS-hub refusal
    BOOL            m_fWaitingChannel;  // head transfer waits for a free channel
    BOOL            m_fWaitingFrame;    // head transfer waits for its due frame
    DWORD           m_dwNextFrame;      // HFNUM value to start the next poll at
    DWORD           m_dwLastPollFrame;  // HFNUM value when the last poll started
    UCHAR           m_bStartUframe;     // interrupt split: reserved start microframe
    BOOL            m_fTtReserved;      // interrupt split: TT bandwidth is reserved
    int             m_iChannel;         // channel in use, or -1
    DWORD           m_dwNextPid;        // data toggle of bulk/interrupt endpoints
    HANDLE          m_hAbortEvent;

    DWC_TRANSFER *  m_pHead;            // transfer queue
};

#endif // __CPIPE_H__
