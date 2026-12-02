//
// cirapi.h - interface of cir.dll (CIR1:), the consumer IR receiver, CEonPi
//
// cir.dll turns the receiver's edges (timestamped by the OAL, see
// IOCTL_HAL_MY_CIR in image_cfg.h) into frames: the mark/space durations
// between two pauses longer than the registry FrameGapMs. Open "CIR1:" with
// CreateFile.
//
//   GET_FRAME  CIR_GET_FRAME_IN -> CIR_FRAME: the oldest queued frame with a
//              sequence number after dwLastSeq (0 = only frames that end
//              after this call). Waits up to dwTimeoutMs for one;
//              ERROR_TIMEOUT if none came. The driver queues the last
//              CIR_FRAME_QUEUE frames for all handles together; a reader that
//              falls behind skips frames (dwSeq shows the gap).
//
#ifndef __CIRAPI_H
#define __CIRAPI_H

#include <winioctl.h>

#define CIR_DEVICE_NAME             TEXT("CIR1:")

#define CIR_IOCTL(n) \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x940 + (n), METHOD_BUFFERED, FILE_ANY_ACCESS)

#define IOCTL_CIR_GET_FRAME         CIR_IOCTL(1)

#define CIR_MAX_DURATIONS           256
#define CIR_FRAME_QUEUE             16

typedef struct {
    DWORD dwLastSeq;        // last frame seen (0 = none yet)
    DWORD dwTimeoutMs;      // wait for a new frame (0 = do not wait)
} CIR_GET_FRAME_IN;

typedef struct {
    DWORD dwSeq;            // frame number, 1, 2, ...
    DWORD dwTick;           // GetTickCount() when the frame ended
    DWORD dwGapUs;          // space before the frame (us; 0xFFFFFFFF = long)
    DWORD dwGlitches;       // edges merged because two in a row had the same
                            // level (an edge was lost or shorter than the
                            // interrupt latency)
    DWORD dwTruncated;      // durations dropped (frame longer than the array)
    DWORD dwOverruns;       // OAL ring overruns since the driver started
    DWORD nDurations;       // durations in adwDurUs
    DWORD adwDurUs[CIR_MAX_DURATIONS];  // mark, space, mark, ..., mark (us)
} CIR_FRAME;

#endif
