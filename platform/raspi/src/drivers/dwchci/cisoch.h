//
// cisoch.h
//
// CDwcIsochPipe: an isochronous OUT endpoint of a full speed device (USB
// audio), on a full speed bus or behind a high speed hub (split
// transactions). One packet per frame, no handshake, no retry: a packet that
// misses its frame is dropped and reported, so the stream stays in real time.
//
// The controller has no list of future packets (no descriptor DMA): a channel
// goes out in the next (micro)frame of the given parity. So the driver has to
// arm every packet in its frame. For a stream with split transactions the OAL's
// interrupt service routine does that (usbisoch.h); this class fills its ring
// and collects the finished packets. Otherwise (full speed bus, a second stream
// at the same time, an OAL without it, registry IsochIsr = 0) the interrupt
// thread does it, see ServiceFrameWait.
//
#ifndef __CISOCH_H__
#define __CISOCH_H__

#include "cpipe.h"
#include <usbisoch.h>

// A start-split carries at most this many bytes, the full speed payload of one
// microframe. A larger packet is sent in two parts, in consecutive microframes.
#define DWC_ISOCH_SPLIT_BYTES       188
#define DWC_ISOCH_PARTS             2

// Last microframe for the first start-split of a packet: the full speed
// transaction after it must end within the frame
#define DWC_ISOCH_LAST_START        4

// A packet is not armed this close to the end of a (micro)frame (PHY clocks at
// 60 MHz, 15 us): the parity could be wrong by the time the channel is enabled
#define DWC_ISOCH_GUARD_CLOCKS      900

// A packet still on its channels after this many frames is halted
#define DWC_ISOCH_STUCK_FRAMES      8

// Least time between two lines in the log about lost packets
#define DWC_ISOCH_LOG_MS            10000

// A stream that starts again within this time had run dry
#define DWC_ISOCH_DRY_MS            500

class CDwcIsochPipe : public CDwcPipe
{
public:
    CDwcIsochPipe(IN const LPCUSB_ENDPOINT_DESCRIPTOR lpEndpointDescriptor,
                  IN const BOOL fIsHighSpeed, IN const UCHAR bDeviceAddress,
                  IN const UCHAR bHubAddress, IN const UCHAR bHubPort,
                  IN const PVOID ttContext, IN CDwcHcd * const pHcd);
    virtual ~CDwcIsochPipe();

    // FALSE: this endpoint is not supported (see CreateIsochronousPipe)
    BOOL IsSupported(void) const;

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

    virtual void OnChannelInterrupt(int iChannel, DWORD dwHcint, DWC_TRANSFER **ppDone);
    virtual void OnDisconnect(DWC_TRANSFER **ppDone);
    virtual DWORD ServiceFrameWait(void);
    virtual void OnIsochProgress(DWC_TRANSFER **ppDone);

protected:
    virtual void AbortOne(DWC_TRANSFER *pTransfer, LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                          LPVOID lpvNotifyParameter);

private:
    BOOL GetChannels(void);
    void FreeChannels(void);
    void StreamEnd(void);
    void Arm(DWC_TRANSFER *pTransfer, DWORD dwUnit);
    BOOL IsrStart(BOOL fAsap, UCHAR bAddress);
    void IsrFeed(void);
    void IsrRun(void);
    void IsrReport(DWC_TRANSFER **ppDone);
    void IsrCollect(DWC_TRANSFER **ppDone);
    void IsrAbort(DWC_TRANSFER *pTransfer, LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                  LPVOID lpvNotifyParameter);
    DWORD FrameMask(void) const { return HFNUM_MAX_FRNUM / m_dwUnitsPerMs; }

    const DWORD m_dwSlot;               // bytes per packet in the DMA buffer
    const DWORD m_dwPeriod;             // frames from packet to packet
    int     m_aiChannel[DWC_ISOCH_PARTS];   // held while transfers are queued, or -1
    DWORD   m_dwBusy;                   // bit n: part n is on its channel
    DWORD   m_dwPartError;              // of the packet on the channels
    DWORD   m_dwDueFrame;               // of the next packet, in frames
    DWORD   m_dwArmFrame;               // of the packet on the channels

    RASPI_USBISOCH *m_pIsr;             // the stream runs in the OAL's ISR, or NULL
    LONG    m_lCollected;               // ring counter up to which packets are collected

    // Since the last line in the log (StreamEnd)
    DWORD   m_dwPackets, m_dwLate, m_dwFailed, m_dwLastHcint;
    DWORD   m_dwGaps;                   // times that packets were dropped
    DWORD   m_dwLongest;                // most packets dropped at once
    DWORD   m_dwLongestAt;              // and where: packets since the last line
    DWORD   m_dwLoggedAt;               // tick count, 0 = never
    // The client was too late or had too little
    DWORD   m_dwDry, m_dwDryMs, m_dwDryLongest; // queue ran empty, then went on
    DWORD   m_dwShort;                  // transfers smaller than usual, not the last
    DWORD   m_dwEndedAt;                // tick count of the last StreamEnd, 0 = never
    DWORD   m_dwMostFrames;             // packets of the largest transfer
    BOOL    m_fLastShort;
};

#endif // __CISOCH_H__
