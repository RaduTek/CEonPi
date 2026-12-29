//
// cirdecode.c - IR protocol decoders for cir.dll, CEonPi
//
// Works on whole frames (mark, space, ..., mark durations in us) built by
// cirdrv.c. Receiver modules stretch marks and shorten spaces (measured about
// 60 us each with a TSOP-type receiver), so:
//   - RC6 rounds every duration to whole units of 444 us (half a bit) and
//     accepts up to 40% of a unit of error; the asymmetry stays well inside.
//   - NEC checks windows of +-(nominal/4 + 100 us) around each timing.
// Protocol facts (timings, bit order, the MCE customer code 0x800F and its
// toggle bit 0x8000) follow the published protocol descriptions; the Linux
// ir-rc6-decoder.c / ir-nec-decoder.c were read as documentation only (GPL).
//
#include <windows.h>
#include <cirapi.h>
#include "cirdecode.h"

// ---------------------------------------------------------------------------
// Last decoded code, for repeats
//
static DWORD s_dwLastProtocol = CIR_PROTO_NONE;
static DWORD s_dwLastBits;
static DWORD s_dwLastScancode;
static DWORD s_dwLastAddress;
static DWORD s_dwLastCommand;
static DWORD s_dwLastToggle;

// ---------------------------------------------------------------------------
// RC6: unit t = 444 us. Leader 6t mark + 2t space, start bit (always 1),
// 3 mode bits, trailer bit (double length), data bits. Bit 1 = mark then
// space, bit 0 = space then mark (each half one unit).
//
#define RC6_UNIT_US         444
#define RC6_MAX_HALVES      96      // 2+6+4+64 for 32 data bits, plus margin
#define RC6_MCE_CUSTOMER    0x800F
#define RC6_MCE_TOGGLE      0x8000

// Duration in whole units, or 0 if it is not close to a whole number of them
static DWORD Rc6Units(DWORD dwUs)
{
    DWORD n = (dwUs + RC6_UNIT_US / 2) / RC6_UNIT_US;
    DWORD dwErr;

    if (n == 0) return 0;
    dwErr = (dwUs > n * RC6_UNIT_US) ? dwUs - n * RC6_UNIT_US : n * RC6_UNIT_US - dwUs;
    if (dwErr > RC6_UNIT_US * 2 / 5) return 0;
    return n;
}

static BOOL DecodeRc6(CIR_FRAME *pf)
{
    BYTE abHalf[RC6_MAX_HALVES];    // one unit each: 1 = mark, 0 = space
    DWORD nHalves = 0, i, k, n, dwMode, dwTrailer, nBits, dwBits;

    if (pf->nDurations < 7) return FALSE;
    if (Rc6Units(pf->adwDurUs[0]) != 6 || Rc6Units(pf->adwDurUs[1]) != 2)
        return FALSE;

    // Everything after the leader, in units. The longest run inside a frame
    // is 3 units (a trailer half next to a bit half of the same level).
    for (i = 2; i < pf->nDurations; i++) {
        n = Rc6Units(pf->adwDurUs[i]);
        if (n == 0 || n > 3) return FALSE;
        if (nHalves + n >= RC6_MAX_HALVES) return FALSE;
        for (k = 0; k < n; k++) abHalf[nHalves++] = (BYTE)((i & 1) ? 0 : 1);
    }
    // The frame ends with a mark; a final bit 1 ends with a space half that
    // merges into the idle line
    abHalf[nHalves++] = 0;

    // Start bit (1), 3 mode bits, trailer (2 units per half)
    if (nHalves < 12 || abHalf[0] != 1 || abHalf[1] != 0) return FALSE;
    dwMode = 0;
    for (i = 2; i < 8; i += 2) {
        if (abHalf[i] == abHalf[i + 1]) return FALSE;
        dwMode = (dwMode << 1) | abHalf[i];
    }
    if (abHalf[8] != abHalf[9] || abHalf[10] != abHalf[11] || abHalf[8] == abHalf[10])
        return FALSE;
    dwTrailer = abHalf[8];

    // Data bits. An odd unit left over is the idle space after a final 0.
    nBits = (nHalves - 12) / 2;
    if (nBits == 0 || nBits > 32) return FALSE;
    dwBits = 0;
    for (i = 0; i < nBits; i++) {
        if (abHalf[12 + 2 * i] == abHalf[13 + 2 * i]) return FALSE;
        dwBits = (dwBits << 1) | abHalf[12 + 2 * i];
    }
    if (((nHalves - 12) & 1) && abHalf[nHalves - 1] != 0) return FALSE;

    if (dwMode == 0 && nBits == 16) {
        pf->dwProtocol = CIR_PROTO_RC6_0;
        if (dwTrailer) pf->dwFlags |= CIR_FLAG_TOGGLE;
    } else if (dwMode == 6 && (nBits == 20 || nBits == 24 || nBits == 32)) {
        pf->dwProtocol = CIR_PROTO_RC6_6A;
        if (nBits == 32 && (dwBits >> 16) == RC6_MCE_CUSTOMER) {
            pf->dwProtocol = CIR_PROTO_RC6_MCE;
            if (dwBits & RC6_MCE_TOGGLE) pf->dwFlags |= CIR_FLAG_TOGGLE;
            dwBits &= ~RC6_MCE_TOGGLE;
        }
    } else {
        return FALSE;
    }
    pf->dwBits = nBits;
    pf->dwScancode = dwBits;
    pf->dwAddress = dwBits >> 8;
    pf->dwCommand = dwBits & 0xFF;
    return TRUE;
}

// ---------------------------------------------------------------------------
// NEC: leader 9000 mark + 4500 space, 32 bits LSB first (560 mark, then 560
// space = 0 or 1690 space = 1), final 560 mark. Held button: repeat frames
// of 9000 mark, 2250 space, 560 mark every 108 ms.
//
#define NEC_LEADER_MARK     9000
#define NEC_LEADER_SPACE    4500
#define NEC_REPEAT_SPACE    2250
#define NEC_BIT_MARK        560
#define NEC_ZERO_SPACE      560
#define NEC_ONE_SPACE       1690

static BOOL Near(DWORD dwUs, DWORD dwNominal)
{
    DWORD dwTol = dwNominal / 4 + 100;
    return (dwUs + dwTol >= dwNominal) && (dwUs <= dwNominal + dwTol);
}

static BOOL IsNec(DWORD dwProtocol)
{
    return dwProtocol == CIR_PROTO_NEC || dwProtocol == CIR_PROTO_NECX ||
        dwProtocol == CIR_PROTO_NEC32;
}

static BOOL DecodeNec(CIR_FRAME *pf)
{
    const DWORD *d = pf->adwDurUs;
    DWORD dwCode = 0, i, b0, b1, b2, b3;

    if (pf->nDurations < 3 || !Near(d[0], NEC_LEADER_MARK)) return FALSE;

    // Repeat frame: valid only right after an NEC frame or repeat
    if (pf->nDurations == 3) {
        if (!Near(d[1], NEC_REPEAT_SPACE) || !Near(d[2], NEC_BIT_MARK)) return FALSE;
        if (!IsNec(s_dwLastProtocol) || pf->dwGapUs >= CIR_NEC_REPEAT_GAP_US) return FALSE;
        pf->dwProtocol = s_dwLastProtocol;
        pf->dwBits = s_dwLastBits;
        pf->dwScancode = s_dwLastScancode;
        pf->dwAddress = s_dwLastAddress;
        pf->dwCommand = s_dwLastCommand;
        pf->dwFlags |= CIR_FLAG_REPEAT;
        return TRUE;
    }

    if (pf->nDurations != 67 || !Near(d[1], NEC_LEADER_SPACE)) return FALSE;
    for (i = 0; i < 32; i++) {
        if (!Near(d[2 + 2 * i], NEC_BIT_MARK)) return FALSE;
        if (Near(d[3 + 2 * i], NEC_ONE_SPACE))
            dwCode |= 1u << i;
        else if (!Near(d[3 + 2 * i], NEC_ZERO_SPACE))
            return FALSE;
    }
    if (!Near(d[66], NEC_BIT_MARK)) return FALSE;

    b0 = dwCode & 0xFF;
    b1 = (dwCode >> 8) & 0xFF;
    b2 = (dwCode >> 16) & 0xFF;
    b3 = dwCode >> 24;
    if ((b2 ^ b3) == 0xFF) {
        pf->dwCommand = b2;
        if ((b0 ^ b1) == 0xFF) {
            pf->dwProtocol = CIR_PROTO_NEC;
            pf->dwAddress = b0;
        } else {
            pf->dwProtocol = CIR_PROTO_NECX;
            pf->dwAddress = (b0 << 8) | b1;
        }
    } else {
        pf->dwProtocol = CIR_PROTO_NEC32;
        pf->dwAddress = (b0 << 8) | b1;
        pf->dwCommand = (b2 << 8) | b3;
    }
    pf->dwBits = 32;
    pf->dwScancode = dwCode;
    return TRUE;
}

// ---------------------------------------------------------------------------
// CirDecode: fills the decoded fields of a finished frame (called by the IST
// for every frame, in order)
//
void CirDecode(CIR_FRAME *pf)
{
    DWORD dwToggle;

    pf->dwProtocol = CIR_PROTO_NONE;
    pf->dwBits = 0;
    pf->dwScancode = 0;
    pf->dwAddress = 0;
    pf->dwCommand = 0;
    pf->dwFlags = 0;

    if (pf->dwGlitches != 0 || pf->dwTruncated != 0) return;
    if (!DecodeRc6(pf) && !DecodeNec(pf)) {
        pf->dwProtocol = CIR_PROTO_NONE;
        pf->dwFlags = 0;
        return;
    }

    // A full frame with the same code and toggle soon after the previous one
    // is the button still held (a new press flips the toggle bit on RC6
    // remotes; some NEC remotes resend full frames instead of repeat frames)
    dwToggle = pf->dwFlags & CIR_FLAG_TOGGLE;
    if (!(pf->dwFlags & CIR_FLAG_REPEAT) &&
        pf->dwProtocol == s_dwLastProtocol && pf->dwScancode == s_dwLastScancode &&
        dwToggle == s_dwLastToggle && pf->dwGapUs < CIR_REPEAT_GAP_US) {
        pf->dwFlags |= CIR_FLAG_REPEAT;
    }

    s_dwLastProtocol = pf->dwProtocol;
    s_dwLastBits = pf->dwBits;
    s_dwLastScancode = pf->dwScancode;
    s_dwLastAddress = pf->dwAddress;
    s_dwLastCommand = pf->dwCommand;
    s_dwLastToggle = dwToggle;
}
