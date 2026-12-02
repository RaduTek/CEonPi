//
// cirapi.h - interface of cir.dll (CIR1:), the consumer IR receiver, CEonPi
//
// cir.dll turns the receiver's edges (timestamped by the OAL, see
// IOCTL_HAL_MY_CIR in image_cfg.h) into frames: the mark/space durations
// between two pauses longer than the registry FrameGapMs, then decodes each
// frame (RC6 mode 0 / mode 6A incl. Windows Media Center remotes, NEC).
// Open "CIR1:" with CreateFile.
//
//   GET_FRAME  CIR_GET_FRAME_IN -> CIR_FRAME: the oldest queued frame with a
//              sequence number after dwLastSeq (0 = only frames that end
//              after this call). Waits up to dwTimeoutMs for one;
//              ERROR_TIMEOUT if none came. The driver queues the last
//              CIR_FRAME_QUEUE frames for all handles together; a reader that
//              falls behind skips frames (dwSeq shows the gap).
//
// Decoded fields (dwProtocol != CIR_PROTO_NONE):
//   dwScancode  the data bits: NEC the 32 bits as received, first byte in
//               bits 0..7 (address, ~address or address high byte, command,
//               ~command); RC6 the data bits, first bit sent = MSB (MCE: the
//               toggle bit 0x8000 cleared)
//   dwAddress   NEC: address byte; NECX: first byte << 8 | second byte;
//               NEC32: the same, dwCommand third << 8 | fourth byte.
//               RC6: dwScancode >> 8 (MCE: 0x800F04 for the remote)
//   dwCommand   NEC/NECX: command byte; RC6: dwScancode & 0xFF
//   dwFlags     CIR_FLAG_TOGGLE: RC6 mode 0 trailer bit / MCE toggle bit
//               (changes with every key press, not on repeats);
//               CIR_FLAG_REPEAT: the same code again while a button is
//               held: an NEC repeat frame (within CIR_NEC_REPEAT_GAP_US
//               of the previous NEC frame or repeat), or a full frame with
//               the same protocol, code and toggle within CIR_REPEAT_GAP_US
//               of the previous one (some NEC remotes resend full frames)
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

#define CIR_PROTO_NONE              0       // not decoded
#define CIR_PROTO_NEC               1       // 8-bit address, 8-bit command
#define CIR_PROTO_NECX              2       // 16-bit address, 8-bit command
#define CIR_PROTO_NEC32             3       // 16-bit address, 16-bit command
#define CIR_PROTO_RC6_0             4       // RC6 mode 0, 16 bits
#define CIR_PROTO_RC6_6A            5       // RC6 mode 6A, 20/24/32 bits
#define CIR_PROTO_RC6_MCE           6       // RC6 6A 32 bits, customer 0x800F

#define CIR_FLAG_TOGGLE             0x0001
#define CIR_FLAG_REPEAT             0x0002

// A full frame repeats the previous code only if it starts this soon after it
#define CIR_REPEAT_GAP_US           200000

// An NEC repeat frame carries no code: accept it this long after the previous
// NEC frame or repeat (normally ~41 ms, then ~96 ms; longer when the
// receiver missed a repeat in between)
#define CIR_NEC_REPEAT_GAP_US       350000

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
    DWORD dwProtocol;       // CIR_PROTO_xxx
    DWORD dwBits;           // data bits decoded
    DWORD dwScancode;       // see above
    DWORD dwAddress;
    DWORD dwCommand;
    DWORD dwFlags;          // CIR_FLAG_xxx
    DWORD nDurations;       // durations in adwDurUs
    DWORD adwDurUs[CIR_MAX_DURATIONS];  // mark, space, mark, ..., mark (us)
} CIR_FRAME;

static __inline LPCWSTR CirProtocolName(DWORD dwProtocol)
{
    switch (dwProtocol) {
    case CIR_PROTO_NEC:     return L"NEC";
    case CIR_PROTO_NECX:    return L"NECX";
    case CIR_PROTO_NEC32:   return L"NEC32";
    case CIR_PROTO_RC6_0:   return L"RC6-0";
    case CIR_PROTO_RC6_6A:  return L"RC6-6A";
    case CIR_PROTO_RC6_MCE: return L"RC6-MCE";
    }
    return L"none";
}

#endif
