//
// usbisoch.h
//
// USB isochronous OUT from the interrupt service routine: the memory shared by
// the OAL (oallib\usbisoch.c) and the USB host driver (dwchci, cisoch.cpp).
//
// The controller cannot be given a list of future packets; each one has to be
// put on its channels within about half a millisecond. A thread is too late for
// that now and then, so the OAL's ISR does it: the driver queues packets in a
// ring, the ISR sends them, one per frame, at the start-of-frame interrupt.
//
// While attached, the OAL also owns the controller's interrupt mask (GINTMSK).
// The ISR does not mask the USB interrupt at the interrupt controller: it masks
// all sources but start of frame in GINTMSK until OEMInterruptDone, so packets
// go out while the driver's interrupt thread works or waits for the CPU.
//
#ifndef __USBISOCH_H__
#define __USBISOCH_H__

#define RASPI_USBISOCH_RING     256         // packets, power of two
#define RASPI_USBISOCH_PARTS    2           // start-splits of one packet

// RASPI_USBISOCH_PACKET.dwStatus
#define RASPI_USBISOCH_QUEUED   0
#define RASPI_USBISOCH_SENT     1
#define RASPI_USBISOCH_FAILED   2           // the controller reported an error
#define RASPI_USBISOCH_LATE     3           // missed its frame, not sent

typedef struct {
    DWORD dwDma;                // bus address, word aligned
    DWORD dwLength;             // bytes
    DWORD fNotify;              // wake the interrupt thread when it is done
    volatile DWORD dwStatus;    // RASPI_USBISOCH_xxx, written by the ISR
} RASPI_USBISOCH_PACKET;

typedef struct {
    // Controller interrupts
    volatile LONG  fAttached;   // written by the OAL (attach, detach)
    volatile DWORD dwThreadMask;// GINTMSK bits that the interrupt thread handles
    volatile DWORD fThreadSof;  // the thread wants every start of frame as well
    volatile DWORD fPending;    // OAL only: thread signalled, not done yet
    volatile LONG  fInIsr;      // the ISR is looking at the stream

    // The stream. The driver writes this only while fRun is 0 and fInIsr is 0.
    volatile LONG  fRun;
    DWORD adwChannel[RASPI_USBISOCH_PARTS];
    DWORD dwChar;               // HCCHAR without parity and enable
    DWORD dwSplit;              // HCSPLT without the position
    DWORD dwPartBytes;          // most bytes of one start-split
    DWORD dwLastStart;          // last microframe for the first start-split
    DWORD dwGuard;              // clocks that must be left in the microframe
    DWORD dwStuckFrames;        // halt a packet after this many frames
    DWORD dwPeriod;             // frames from packet to packet
    DWORD fSynced;              // dwDueFrame is valid; 0: as soon as possible
    DWORD dwDueFrame;           // of the next packet
    DWORD fBusy;                // the packet at dwTail is on the channels
    DWORD dwParts;              // on this many
    DWORD dwArmFrame;           // since this frame

    // Ring: free-running counters. The driver advances dwHead, the ISR dwTail.
    volatile LONG dwHead;
    volatile LONG dwTail;
    RASPI_USBISOCH_PACKET aPacket[RASPI_USBISOCH_RING];

    // Statistics, cleared by the driver
    DWORD dwSent, dwLate, dwFailed, dwLastHcint;
    DWORD dwGaps, dwLongest, dwLongestAt;
} RASPI_USBISOCH;

#endif // __USBISOCH_H__
