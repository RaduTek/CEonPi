//
// vdecplay.cpp - hardware decode to the screen for vdectest (CEonPi)
//
// Milestone H5 (and H5b) of the hardware decode plan. The VideoCore decodes,
// the HVS scales and converts colour, the ARM only moves compressed data:
//
//   file -> input buffers (VCQ1: memory, zero copy) -> ril.video_decode
//        -> output buffers (VCQ1: memory, zero copy, I420)
//        -> vc4disp video overlay, external buffers (H4), flipped by bus address
//
// Sources: MP4/MOV (mp4read.cpp: H.264, MPEG-4 Part 2, H.263, MPEG-2 in
// mp4v) with per-frame timestamps, or a raw elementary stream chosen by the
// file extension (.h264/.264, .m4v, .263, .m2v/.mpv, .vc1) fed in chunks,
// shown at -fps (default 25).
//
// Decoder setup as Linux bcm2835-codec does it, the one reference that uses
// zero copy with ARM memory imported through SMEM like us (FFmpeg mmaldec
// uses neither; two of its settings broke playback here): zero copy on both
// ports, VALIDATE_TIMESTAMPS off, input format flags 0 (not FRAMED: the
// decoder finds the frames), one frame per input buffer flagged FRAME_END
// (+ KEYFRAME), codec data (SPS/PPS, MPEG-4 VOL) as ordinary bitstream in
// the first buffer, pts only (dts unknown), input buffers of 512 KB (768 KB
// above 720p), and the ports told BUFFER_NUM_HEADERS buffers (the firmware
// sizes a header pool from it when the port is enabled and cannot grow it
// later). H.264 from MP4 is converted to Annex B by default (start codes
// instead of the length fields; -avc passes avcC as a CONFIG buffer and the
// length-prefixed NAL units as they are).
//
// Output buffers cycle: with the decoder -> decoded (queued) -> on screen
// -> retired (replaced on screen; RETIRE_MS later, so the HVS has finished
// a refresh from it) -> back to the decoder. A frame is flipped when its
// presentation time is due; when the next queued frame is due as well, the
// late one is dropped (returned unshown).
//
// When the decoder knows the real stream format it sends FORMAT_CHANGED:
// with zero copy written into one of our output buffers (that buffer comes
// back with cmd EFCH), otherwise as an event message. Then: output port
// disabled (all its buffers come back), new format committed, buffers
// reallocated if they are too small, port enabled, buffers sent again.
//
// Every 5 s one statistics line goes to the debug output (KITL lines cost
// ~30 ms each, so never per frame).
//
// Restart (H6): seeking (-seek, MP4 only) and looping (-loop) flush the
// decoder with PORT_ACTION_FLUSH on the input, then the output port, as
// userland's mmal_vc_port_flush does for zero-copy ports (-flushdisable:
// disable and enable the ports instead, FFmpeg mmaldec's flush). Every
// buffer comes back; decoded frames that come back while flushing are
// dropped. Then the input starts again at a key frame (with the codec data
// in front, as at the start) and the clock restarts at the next frame. The
// frame on screen stays there until the next one replaces it.
//
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vc4ovl.h>
#include "mp4read.h"
#include "vidinfo.h"
#include "vdectest.h"

#define MAX_IN_BUFS         20
#define MAX_OUT_BUFS        16
// Elementary streams are read in chunks of this size: reading a whole
// 768 KB input buffer from a USB stick stalled the loop long enough to drop
// ~12 frames per 15 s at 25 fps (MPEG-2, VC-1; 2026-11-30)
#define ES_CHUNK_BYTES      (64 * 1024)
#define RETIRE_MS           20          // one refresh at 50/60 Hz
#define PREROLL_MS          100
#define STATS_MS            5000
#define EOS_TIMEOUT_MS      5000
#define DRAIN_TIMEOUT_MS    1000
#define LAST_FRAME_MS       1000

// Flow control. The decoder returns input buffers at once, so free input
// buffers alone do not limit feeding. Input is fed only while the decoder
// holds at least MIN_DECODER_OUT empty output buffers, and at most
// FEED_PER_PASS buffers per loop pass so the display keeps running.
// Verified 2026-11-30 (Pi 1 B): 1080p/720p/360p H.264 and 480x360 MPEG-4 at
// their frame rates, feeding 1-8 frames ahead of decoding, nothing dropped.
//
// The corrupt pictures and lost frames of the earlier attempts were NOT
// flow control: the buffers were imported with the 0xC0000000 bus alias,
// which bypasses the VideoCore's L2 cache that the ARM's writes go through
// on a Pi 1, so the decoder read stale input whenever it read soon after we
// wrote (vchiq.dll SmemImportAlias, now 0x80000000). The statistics still
// count gaps in the output timestamps ("skipped by decoder") as a check.
//
// Not used: FFmpeg's MMAL_PARAMETER_VIDEO_MAX_NUM_CALLBACKS = -11 on the
// input port (green lower picture areas) and MMAL_PARAMETER_EXTRA_BUFFERS
// (flood of ENOSPC errors at 1080p, MMAL worker wedged until a reboot).
#define MIN_DECODER_OUT     3
#define FEED_PER_PASS       2
#define EXTRA_OUT_BUFFERS   10          // output buffers: decoder's number + this
#define BUFFER_NUM_HEADERS  33          // bcm2835-codec: VB2_MAX_FRAME + 1
#define IN_BUF_SMALL        (512 * 1024)
#define IN_BUF_LARGE        (768 * 1024)    // above 720p

#define CTX_IN              0x49000000
#define CTX_OUT             0x4F000000
#define CTX_EOS             0x45000000
#define CTX_KIND_MASK       0xFF000000
#define CTX_INDEX_MASK      0x0000FFFF

enum { OB_FREE, OB_DECODER, OB_READY, OB_SHOWN, OB_RETIRED };

typedef struct {
    VCHIQ_MEM_INFO mem;
    BOOL fBusy;                 // with the decoder
} INBUF;

typedef struct {
    VCHIQ_MEM_INFO mem;
    int state;                  // OB_*
    LONGLONG pts;
    DWORD flags;
    DWORD tRetire;
} OUTBUF;

typedef struct {
    const PLAY_OPTIONS *opt;

    // Source
    BOOL fMp4;
    MP4_FILE mp4;
    HANDLE hEs;
    DWORD dwEncoding;
    const char *pszCodec;
    DWORD dwWidth, dwHeight;
    BYTE *pConfig;              // CONFIG buffer contents
    DWORD cbConfig;
    BOOL fAnnexB;               // convert H.264 length fields to start codes
    BYTE *pScratch;             // cached, for conversions
    DWORD cbScratch;
    DWORD nextSample;
    BOOL fConfigSent, fInputDone, fEosSent;
    BOOL fEndCodeSent;          // end-of-sequence code before the EOS
    DWORD tEosSent;

    // Decoder
    VCMMAL *pMmal;
    VCMMAL_COMPONENT comp;
    VCMMAL_PORT ctl, in, out;
    BOOL fInEnabled, fOutEnabled, fCompEnabled;
    INBUF inb[MAX_IN_BUFS];
    DWORD nIn, cbIn;
    OUTBUF outb[MAX_OUT_BUFS];
    DWORD nOut, cbOut;

    // Shared with the receive thread (cs)
    CRITICAL_SECTION cs;
    HANDLE hEvent;
    DWORD readyQ[MAX_OUT_BUFS];
    DWORD qHead, qCount;
    BOOL fFmtPending;
    BYTE fmt[256];
    DWORD cbFmt;
    BOOL fEosReceived;
    BOOL fFlushing;             // decoded frames coming back are dropped
    DWORD nDecoded, nCorrupt;
    DWORD tLastOutput;          // last decoded frame (or the start)
    DWORD nFramesFed;           // MP4 samples sent (not the config)
    volatile LONG nErrorEvents; // decoder ERROR events
    BOOL fHaveOutPts;           // llLastOutPts valid
    LONGLONG llLastOutPts;      // last decoded frame's pts (us)
    LONGLONG llFrameUs;         // average frame duration of the file (us)
    DWORD nSkipped;             // frames missing from the output (pts gaps)
    DWORD nBackwards;           // outputs with a pts before the previous one

    // Output geometry (from the last format change)
    DWORD fmtW, fmtH, fmtPitch;
    MMAL_RECT_T crop;
    MMAL_RATIONAL_T par;
    LONG lParNum, lParDen;      // from the stream/container (0 = not stated)

    // Display
    HDC hdc;
    BOOL fOverlay;
    DWORD dwOvlError;           // CREATE failed with this (playback stops)
    DWORD ovlW, ovlH, ovlPitch;
    LONG scrW, scrH;
    int shown;                  // output buffer on screen, -1 = none
    BOOL fClock;
    DWORD t0;
    LONGLONG pts0;
    DWORD nUnknownPts;          // frames shown without a timestamp

    // Statistics
    DWORD nFed, nShown, nDropped, nLate, nFlipFail;
    DWORD tStart, tStats, idleStats, nDecodedStats, nShownStats, idleStart;

    // Restarts (seek / loop)
    DWORD nPasses;              // loop passes finished
    DWORD nSeeks;
    DWORD tNextSeek;
    DWORD seekStep;
    DWORD nRestartFail;         // buffers not returned by a flush
} PLAYER;

static PLAYER g_p;
static BOOL g_fUserStop;

//------------------------------------------------------------------------------
// Overlay (vc4disp escape, vc4ovl.h)
//

static BOOL Ovl(DWORD dwCommand, VC4OVL_REQUEST *pReq, VC4OVL_INFO *pInfo)
{
    pReq->dwSize = sizeof(*pReq);
    pReq->dwCommand = dwCommand;
    pInfo->dwSize = sizeof(*pInfo);
    return ExtEscape(g_p.hdc, VC4OVL_ESCAPE, sizeof(*pReq), (LPCSTR)pReq,
        sizeof(*pInfo), (LPSTR)pInfo) > 0;
}

static void OverlayDestroy(void)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;

    if (!g_p.fOverlay) return;
    memset(&req, 0, sizeof(req));
    Ovl(VC4OVL_CMD_DESTROY, &req, &info);
    g_p.fOverlay = FALSE;
    g_p.shown = -1;
}

// Overlay for the current output geometry: crop shown full screen with the
// right aspect ratio
static BOOL OverlayEnsure(void)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    LONG w, h, dw, dh, num, den;

    if (g_p.dwOvlError != 0) return FALSE;
    if (g_p.fOverlay &&g_p.ovlW == g_p.fmtW && g_p.ovlH == g_p.fmtH &&
        g_p.ovlPitch == g_p.fmtPitch) {
        return TRUE;
    }
    OverlayDestroy();

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_EXTERNAL;
    req.dwFourCC = VC4OVL_FOURCC_I420;
    req.dwWidth = g_p.fmtW;
    req.dwHeight = g_p.fmtH;
    req.dwPitch = g_p.fmtPitch;
    if (!Ovl(VC4OVL_CMD_CREATE, &req, &info)) {
        // Not retried: ERROR_BUSY (170) = another application (e.g. a
        // DirectDraw overlay player) owns the video overlay (2026-11-30)
        g_p.dwOvlError = GetLastError();
        if (g_p.dwOvlError == 0) g_p.dwOvlError = ERROR_GEN_FAILURE;
        Log("vdectest: overlay CREATE %ux%u pitch %u failed (error %u)", g_p.fmtW,
            g_p.fmtH, g_p.fmtPitch, g_p.dwOvlError);
        return FALSE;
    }
    g_p.fOverlay = TRUE;
    g_p.ovlW = g_p.fmtW;
    g_p.ovlH = g_p.fmtH;
    g_p.ovlPitch = g_p.fmtPitch;
    g_p.scrW = (LONG)info.dwScreenWidth;
    g_p.scrH = (LONG)info.dwScreenHeight;

    // Fit the picture (crop x pixel aspect) into the screen
    w = g_p.crop.width;
    h = g_p.crop.height;
    if (w <= 0 || h <= 0) {
        w = (LONG)g_p.fmtW;
        h = (LONG)g_p.fmtH;
    }
    num = (g_p.par.num > 0 && g_p.par.den > 0) ? g_p.par.num : 1;
    den = (g_p.par.num > 0 && g_p.par.den > 0) ? g_p.par.den : 1;
    dw = g_p.scrW;
    dh = (LONG)(((LONGLONG)g_p.scrW * h * den) / ((LONGLONG)w * num));
    if (dh > g_p.scrH) {
        dh = g_p.scrH;
        dw = (LONG)(((LONGLONG)g_p.scrH * w * num) / ((LONGLONG)h * den));
    }

    memset(&req, 0, sizeof(req));
    req.rcSrc.left = g_p.crop.x;
    req.rcSrc.top = g_p.crop.y;
    req.rcSrc.right = g_p.crop.x + w;
    req.rcSrc.bottom = g_p.crop.y + h;
    req.rcDst.left = (g_p.scrW - dw) / 2;
    req.rcDst.top = (g_p.scrH - dh) / 2;
    req.rcDst.right = req.rcDst.left + dw;
    req.rcDst.bottom = req.rcDst.top + dh;
    req.fShow = TRUE;
    if (!Ovl(VC4OVL_CMD_SHOW, &req, &info)) {
        Log("vdectest: overlay SHOW failed (error %u)", GetLastError());
    }
    Log("vdectest: overlay %ux%u pitch %u, picture %dx%d at %d,%d -> %dx%d at %d,%d",
        g_p.fmtW, g_p.fmtH, g_p.fmtPitch, w, h, g_p.crop.x, g_p.crop.y, dw, dh,
        req.rcDst.left, req.rcDst.top);
    return TRUE;
}

// Puts output buffer i on screen (bus addresses of its I420 planes)
static BOOL OverlayFlip(DWORD i)
{
    VC4OVL_REQUEST req;
    VC4OVL_INFO info;
    DWORD ySize = g_p.ovlPitch * g_p.ovlH;

    memset(&req, 0, sizeof(req));
    req.dwFlags = VC4OVL_FLAG_EXTERNAL | VC4OVL_FLAG_WAIT;
    req.dwBusY = g_p.outb[i].mem.dwBusAddr;
    req.dwBusU = req.dwBusY + ySize;
    req.dwBusV = req.dwBusU + ySize / 4;
    return Ovl(VC4OVL_CMD_FLIP, &req, &info);
}

//------------------------------------------------------------------------------
// Receive thread callbacks
//

static void CopyFormatEvent(const BYTE *p, DWORD cb)
{
    if (cb > sizeof(g_p.fmt)) cb = sizeof(g_p.fmt);
    memcpy(g_p.fmt, p, cb);
    g_p.cbFmt = cb;
    g_p.fFmtPending = TRUE;
}

static void OnBuffer(void *pv, const MMAL_WORKER_BUFFER_FROM_HOST_MSG *pMsg)
{
    DWORD ctx = pMsg->drvbuf.client_context, i = ctx & CTX_INDEX_MASK;
    const MMAL_BUFFER_HEADER_T *h = &pMsg->buffer_header;
    char cmd[5];

    (void)pv;
    if (pMsg->header.status != MMAL_SUCCESS) {
        Log("vdectest: buffer returned with status %d", pMsg->header.status);
    }

    EnterCriticalSection(&g_p.cs);
    if ((ctx & CTX_KIND_MASK) == CTX_IN && i < g_p.nIn) {
        g_p.inb[i].fBusy = FALSE;
    } else if ((ctx & CTX_KIND_MASK) == CTX_EOS) {
        // Our EOS header (no memory) is back
    } else if ((ctx & CTX_KIND_MASK) == CTX_OUT && i < g_p.nOut) {
        OUTBUF *b = &g_p.outb[i];
        b->state = OB_FREE;
        if (h->cmd == MMAL_EVENT_FORMAT_CHANGED) {
            // Zero copy: the event is in our buffer
            CopyFormatEvent((const BYTE *)b->mem.pvUser, h->length);
        } else if (h->cmd != 0) {
            memcpy(cmd, &h->cmd, 4);
            cmd[4] = '\0';
            Log("vdectest: event '%s' in an output buffer", cmd);
        } else if (g_p.fFlushing) {
            // Flushed (seek / loop): whatever it holds is dropped
        } else {
            if (h->flags & MMAL_BUFFER_HEADER_FLAG_EOS) g_p.fEosReceived = TRUE;
            if (h->length > 0) {
                b->state = OB_READY;
                b->pts = h->pts;
                b->flags = h->flags;
                g_p.readyQ[(g_p.qHead + g_p.qCount) % MAX_OUT_BUFS] = i;
                g_p.qCount++;
                g_p.nDecoded++;
                g_p.tLastOutput = GetTickCount();
                if (h->pts != MMAL_TIME_UNKNOWN) {
                    // Frames the decoder did not deliver: gaps of more than
                    // 1.5 frame durations between consecutive outputs
                    if (g_p.fHaveOutPts && g_p.llFrameUs > 0) {
                        LONGLONG gap = h->pts - g_p.llLastOutPts;
                        if (gap > (g_p.llFrameUs * 3) / 2) {
                            g_p.nSkipped += (DWORD)((gap + g_p.llFrameUs / 2) /
                                g_p.llFrameUs) - 1;
                        } else if (gap < 0) {
                            g_p.nBackwards++;
                        }
                    }
                    g_p.llLastOutPts = h->pts;
                    g_p.fHaveOutPts = TRUE;
                }
                if (h->flags & MMAL_BUFFER_HEADER_FLAG_CORRUPTED) g_p.nCorrupt++;
            }
        }
    } else {
        Log("vdectest: buffer with unknown context 0x%08x", ctx);
    }
    LeaveCriticalSection(&g_p.cs);
    SetEvent(g_p.hEvent);
}

static void OnEvent(void *pv, const MMAL_WORKER_EVENT_TO_HOST_MSG *pMsg, DWORD cbMsg)
{
    char cmd[5];
    DWORD cbData = pMsg->length;

    (void)pv;
    (void)cbMsg;
    if (cbData > MMAL_WORKER_EVENT_SPACE) cbData = MMAL_WORKER_EVENT_SPACE;
    if (pMsg->cmd == MMAL_EVENT_FORMAT_CHANGED) {
        EnterCriticalSection(&g_p.cs);
        CopyFormatEvent(pMsg->data, cbData);
        LeaveCriticalSection(&g_p.cs);
        SetEvent(g_p.hEvent);
    } else if (pMsg->cmd == MMAL_EVENT_ERROR) {
        // The first is logged; playback stops (they come in floods)
        if (InterlockedIncrement((LONG *)&g_p.nErrorEvents) == 1) {
            Log("vdectest: decoder ERROR event on port type %u: status %s (%d)",
                pMsg->port_type,
                VcMmalStatusName(cbData >= 4 ? *(const MMAL_STATUS_T *)pMsg->data : -1),
                cbData >= 4 ? *(const MMAL_STATUS_T *)pMsg->data : -1);
        }
        SetEvent(g_p.hEvent);
    } else {
        memcpy(cmd, &pMsg->cmd, 4);
        cmd[4] = '\0';
        Log("vdectest: event '%s' on port type %u (%u bytes)", cmd, pMsg->port_type, cbData);
    }
}

//------------------------------------------------------------------------------
// Buffers to the decoder
//

static BOOL SendInput(DWORD i, DWORD cbData, DWORD dwFlags, LONGLONG pts, LONGLONG dts)
{
    MMAL_BUFFER_HEADER_T hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.data = g_p.inb[i].mem.dwVcHandle;
    hdr.alloc_size = g_p.cbIn;
    hdr.length = cbData;
    hdr.flags = dwFlags;
    hdr.pts = pts;
    hdr.dts = dts;
    if (VcMmalBufferSend(g_p.pMmal, &g_p.in, &hdr, 0, CTX_IN | i, TRUE) != MMAL_SUCCESS) {
        EnterCriticalSection(&g_p.cs);
        g_p.inb[i].fBusy = FALSE;
        LeaveCriticalSection(&g_p.cs);
        return FALSE;
    }
    return TRUE;
}

// End of the stream as Linux bcm2835-codec sends it: a header without
// memory (data 0, size 0), flag EOS only, pts and dts 0. With one of our
// input buffers attached and pts unknown, the decoder never answered the
// EOS for MPEG-4 Part 2 and VC-1 (2026-11-30); H.264 did.
static BOOL SendEos(void)
{
    MMAL_BUFFER_HEADER_T hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.flags = MMAL_BUFFER_HEADER_FLAG_EOS;
    hdr.pts = 0;
    hdr.dts = 0;
    return VcMmalBufferSend(g_p.pMmal, &g_p.in, &hdr, 0, CTX_EOS, TRUE) == MMAL_SUCCESS;
}

static BOOL SendOutput(DWORD i)
{
    MMAL_BUFFER_HEADER_T hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.data = g_p.outb[i].mem.dwVcHandle;
    hdr.alloc_size = g_p.cbOut;
    hdr.pts = MMAL_TIME_UNKNOWN;
    hdr.dts = MMAL_TIME_UNKNOWN;
    EnterCriticalSection(&g_p.cs);
    g_p.outb[i].state = OB_DECODER;
    LeaveCriticalSection(&g_p.cs);
    if (VcMmalBufferSend(g_p.pMmal, &g_p.out, &hdr, 0, CTX_OUT | i, TRUE) != MMAL_SUCCESS) {
        EnterCriticalSection(&g_p.cs);
        g_p.outb[i].state = OB_FREE;
        LeaveCriticalSection(&g_p.cs);
        return FALSE;
    }
    return TRUE;
}

static int TakeFreeInput(void)
{
    DWORD i;
    int found = -1;

    EnterCriticalSection(&g_p.cs);
    for (i = 0; i < g_p.nIn; i++) {
        if (!g_p.inb[i].fBusy) {
            g_p.inb[i].fBusy = TRUE;
            found = (int)i;
            break;
        }
    }
    LeaveCriticalSection(&g_p.cs);
    return found;
}

// One MP4 sample into input buffer i at byte off; returns its size (0 =
// skip it)
static DWORD FillSample(DWORD i, DWORD s, DWORD off)
{
    const MP4_SAMPLE *ps = &g_p.mp4.pSamples[s];
    BYTE *pDst = (BYTE *)g_p.inb[i].mem.pvUser + off;
    DWORD cb = ps->cbSize, pos, len, n, out, k, cbRoom = g_p.cbIn - off;

    if (off >= g_p.cbIn) return 0;
    if (g_p.fAnnexB && g_p.mp4.dwNalLengthSize == 4) {
        // Same size: read straight in, then turn each length into 00 00 00 01
        if (cb > cbRoom || !Mp4ReadSample(&g_p.mp4, s, pDst)) return 0;
        for (pos = 0; pos + 4 <= cb; pos += 4 + len) {
            len = ((DWORD)pDst[pos] << 24) | ((DWORD)pDst[pos + 1] << 16) |
                ((DWORD)pDst[pos + 2] << 8) | pDst[pos + 3];
            pDst[pos] = 0;
            pDst[pos + 1] = 0;
            pDst[pos + 2] = 0;
            pDst[pos + 3] = 1;
            if (len > cb - pos - 4) break;
        }
        return cb;
    }
    if (g_p.fAnnexB) {
        // 1- or 2-byte lengths: convert through the cached scratch buffer
        if (cb > g_p.cbScratch || !Mp4ReadSample(&g_p.mp4, s, g_p.pScratch)) return 0;
        n = g_p.mp4.dwNalLengthSize;
        out = 0;
        for (pos = 0; pos + n <= cb; pos += n + len) {
            for (len = 0, k = 0; k < n; k++) len = (len << 8) | g_p.pScratch[pos + k];
            if (len > cb - pos - n || out + 4 + len > cbRoom) break;
            pDst[out++] = 0;
            pDst[out++] = 0;
            pDst[out++] = 0;
            pDst[out++] = 1;
            memcpy(pDst + out, g_p.pScratch + pos + n, len);
            out += len;
        }
        return out;
    }
    if (cb > cbRoom || !Mp4ReadSample(&g_p.mp4, s, pDst)) return 0;
    return cb;
}

// May more input go to the decoder now? Only while it has empty output
// buffers to decode into (see MIN_DECODER_OUT).
static BOOL MayFeed(void)
{
    DWORD i, n = 0;

    if (!g_p.fOutEnabled) return FALSE;
    EnterCriticalSection(&g_p.cs);
    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].state == OB_DECODER) n++;
    }
    LeaveCriticalSection(&g_p.cs);
    return n >= min(MIN_DECODER_OUT, g_p.nOut);
}

static void FeedInput(void)
{
    int i, nPass = 0;
    DWORD cb, cbRead, flags;

    while (!g_p.fEosSent && nPass < FEED_PER_PASS) {
        BYTE *pDst;
        DWORD off = 0;

        // Only while the decoder has room for what it decodes
        if (!g_p.fInputDone && !MayFeed()) break;
        if ((i = TakeFreeInput()) < 0) break;
        nPass++;
        pDst = (BYTE *)g_p.inb[i].mem.pvUser;

        if (!g_p.fConfigSent && g_p.cbConfig > 0) {
            g_p.fConfigSent = TRUE;
            if (g_p.opt->fAvc && g_p.dwEncoding == MMAL_ENCODING_H264) {
                // avcC is not bitstream: a CONFIG buffer of its own
                memcpy(pDst, g_p.pConfig, g_p.cbConfig);
                SendInput((DWORD)i, g_p.cbConfig, MMAL_BUFFER_HEADER_FLAG_CONFIG |
                    MMAL_BUFFER_HEADER_FLAG_FRAME_END, MMAL_TIME_UNKNOWN, MMAL_TIME_UNKNOWN);
                continue;
            }
            // Annex B SPS/PPS, MPEG-4 VOL: ordinary bitstream in front of
            // the first frame (as a V4L2 client gives it to bcm2835-codec)
            memcpy(pDst, g_p.pConfig, g_p.cbConfig);
            off = g_p.cbConfig;
        }
        g_p.fConfigSent = TRUE;

        if (!g_p.fInputDone && g_p.fMp4) {
            if (g_p.nextSample < g_p.mp4.nSamples) {
                DWORD s = g_p.nextSample++;
                cb = FillSample((DWORD)i, s, off);
                if (cb == 0) {
                    Log("vdectest: sample %u (%u bytes) skipped", s,
                        g_p.mp4.pSamples[s].cbSize);
                    if (off != 0) g_p.fConfigSent = FALSE;   // try again with the next
                    EnterCriticalSection(&g_p.cs);
                    g_p.inb[i].fBusy = FALSE;
                    LeaveCriticalSection(&g_p.cs);
                    continue;
                }
                // bcm2835-codec: FRAME_END (one frame per buffer), pts only
                flags = MMAL_BUFFER_HEADER_FLAG_FRAME_END;
                if (g_p.mp4.pSamples[s].fKey) flags |= MMAL_BUFFER_HEADER_FLAG_KEYFRAME;
                SendInput((DWORD)i, off + cb, flags, Mp4SamplePtsUs(&g_p.mp4, s),
                    MMAL_TIME_UNKNOWN);
                g_p.nFed++;
                g_p.nFramesFed++;
                continue;
            }
            g_p.fInputDone = TRUE;
        }
        if (!g_p.fInputDone && !g_p.fMp4) {
            // Chunks are not frames: no FRAME_END
            cbRead = 0;
            if (ReadFile(g_p.hEs, pDst, min(g_p.cbIn, ES_CHUNK_BYTES), &cbRead, NULL) &&
                cbRead > 0) {
                SendInput((DWORD)i, cbRead, 0, MMAL_TIME_UNKNOWN, MMAL_TIME_UNKNOWN);
                g_p.nFed++;
                continue;
            }
            g_p.fInputDone = TRUE;
        }

        // The codec's end-of-sequence code, so the decoder's parser knows
        // the last frame is complete: MPEG-4 Part 2 and VC-1 kept their last
        // frames and never answered the EOS without it (2026-11-30)
        if (!g_p.fEndCodeSent) {
            static const BYTE s_h264End[] = { 0, 0, 0, 1, 0x0B };    // end of stream NAL
            static const BYTE s_mp4vEnd[] = { 0, 0, 1, 0xB1 };       // VOS end
            static const BYTE s_mp2vEnd[] = { 0, 0, 1, 0xB7 };       // sequence end
            static const BYTE s_vc1End[] = { 0, 0, 1, 0x0A };        // end of sequence
            const BYTE *pEnd = NULL;
            DWORD cbEnd = 0;

            g_p.fEndCodeSent = TRUE;
            if (g_p.dwEncoding == MMAL_ENCODING_H264 && (!g_p.fMp4 || g_p.fAnnexB)) {
                pEnd = s_h264End;
                cbEnd = sizeof(s_h264End);
            } else if (g_p.dwEncoding == MMAL_ENCODING_MP4V) {
                pEnd = s_mp4vEnd;
                cbEnd = sizeof(s_mp4vEnd);
            } else if (g_p.dwEncoding == MMAL_ENCODING_MP2V) {
                pEnd = s_mp2vEnd;
                cbEnd = sizeof(s_mp2vEnd);
            } else if (g_p.dwEncoding == MMAL_ENCODING_WVC1) {
                pEnd = s_vc1End;
                cbEnd = sizeof(s_vc1End);
            }
            if (pEnd != NULL) {
                memcpy(pDst, pEnd, cbEnd);
                SendInput((DWORD)i, cbEnd, MMAL_BUFFER_HEADER_FLAG_FRAME_END,
                    MMAL_TIME_UNKNOWN, MMAL_TIME_UNKNOWN);
                continue;
            }
        }

        // End of the stream (the input buffer taken above is not needed)
        EnterCriticalSection(&g_p.cs);
        g_p.inb[i].fBusy = FALSE;
        LeaveCriticalSection(&g_p.cs);
        if (!SendEos()) Log("vdectest: sending EOS failed");
        g_p.fEosSent = TRUE;
        g_p.tEosSent = GetTickCount();
        Log("vdectest: end of input after %u buffers", g_p.nFed);
    }
}

//------------------------------------------------------------------------------
// Memory
//

static BOOL AllocBuffers(VCHIQ_MEM_INFO *pMem, DWORD n, DWORD cb, const char *pszWhat)
{
    DWORD i;

    for (i = 0; i < n; i++) {
        if (VcMmalMemAlloc(g_p.pMmal, cb, &pMem[i]) != MMAL_SUCCESS) {
            Log("vdectest: cannot allocate %s buffer %u of %u bytes", pszWhat, i, cb);
            return FALSE;
        }
    }
    return TRUE;
}

static void FreeOutputBuffers(void)
{
    DWORD i;

    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].mem.dwId != 0) VcMmalMemFree(g_p.pMmal, g_p.outb[i].mem.dwId);
        memset(&g_p.outb[i], 0, sizeof(g_p.outb[i]));
    }
}

// Waits until the decoder has given back every output buffer (and every
// input buffer with fInput); returns how many it still holds
static DWORD WaitReturned(BOOL fInput)
{
    DWORD dwStart = GetTickCount(), i, nBusy;

    for (;;) {
        nBusy = 0;
        EnterCriticalSection(&g_p.cs);
        for (i = 0; i < g_p.nOut; i++) {
            if (g_p.outb[i].state == OB_DECODER) nBusy++;
        }
        if (fInput) {
            for (i = 0; i < g_p.nIn; i++) {
                if (g_p.inb[i].fBusy) nBusy++;
            }
        }
        LeaveCriticalSection(&g_p.cs);
        if (nBusy == 0) return 0;
        if (GetTickCount() - dwStart >= DRAIN_TIMEOUT_MS) {
            Log("vdectest: %u %sbuffers not returned by the decoder", nBusy,
                fInput ? "" : "output ");
            return nBusy;
        }
        WaitForSingleObject(g_p.hEvent, 10);
    }
}

static void WaitOutputReturned(void)
{
    WaitReturned(FALSE);
}

//------------------------------------------------------------------------------
// Format change
//

static void SetGeometry(const MMAL_ES_SPECIFIC_FORMAT_T *es)
{
    g_p.fmtW = es->video.width;
    g_p.fmtH = es->video.height;
    g_p.fmtPitch = es->video.width;         // MMAL I420: pitch = (aligned) width
    g_p.crop = es->video.crop;
    g_p.par = es->video.par;
    // The decoder reports 1:1 even for anamorphic streams (2026-11-30): use
    // what the stream or the container states
    if (g_p.lParNum > 0 && g_p.lParDen > 0 &&
        (g_p.par.num <= 0 || g_p.par.den <= 0 || g_p.par.num == g_p.par.den)) {
        g_p.par.num = g_p.lParNum;
        g_p.par.den = g_p.lParDen;
    }
}

//------------------------------------------------------------------------------
// Pixel aspect ratio: MP4 'pasp', else the bitstream's sequence header, else
// the MP4 track's presentation size (tkhd)
//

static void ReduceRatio(LONG *pn, LONG *pd)
{
    LONG a = *pn, b = *pd, t;

    while (b != 0) {
        t = a % b;
        a = b;
        b = t;
    }
    if (a > 1) {
        *pn /= a;
        *pd /= a;
    }
}

static void DetectAspect(void)
{
    char szWhat[96];
    LONG n = 0, d = 0;
    BYTE *pBuf = NULL;
    DWORD cb = 0;

    szWhat[0] = '\0';
    if (g_p.fMp4 && g_p.mp4.lParNum > 0 && g_p.mp4.lParDen > 0) {
        n = g_p.mp4.lParNum;
        d = g_p.mp4.lParDen;
        _snprintf(szWhat, sizeof(szWhat), "MP4 pasp");
    } else {
        if (g_p.fMp4) {
            // Configuration with start codes: Annex B SPS/PPS, MPEG-4 VOL,
            // MPEG-2 sequence header
            if (g_p.mp4.dwCodec == MP4_CODEC_H264 && g_p.mp4.pConfig != NULL) {
                DWORD cbMax = g_p.mp4.cbConfig * 2 + 64;
                pBuf = (BYTE *)LocalAlloc(LMEM_FIXED, cbMax);
                if (pBuf != NULL) {
                    cb = Mp4AvcCToAnnexB(g_p.mp4.pConfig, g_p.mp4.cbConfig, pBuf, cbMax);
                }
            } else if (g_p.mp4.pConfig != NULL) {
                pBuf = (BYTE *)LocalAlloc(LMEM_FIXED, g_p.mp4.cbConfig);
                if (pBuf != NULL) {
                    memcpy(pBuf, g_p.mp4.pConfig, g_p.mp4.cbConfig);
                    cb = g_p.mp4.cbConfig;
                }
            }
        } else {
            // Elementary stream: the sequence header is near the start
            HANDLE h = CreateFile(g_p.opt->pszFile, GENERIC_READ, FILE_SHARE_READ, NULL,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                pBuf = (BYTE *)LocalAlloc(LMEM_FIXED, 256 * 1024);
                if (pBuf != NULL && !ReadFile(h, pBuf, 256 * 1024, &cb, NULL)) cb = 0;
                CloseHandle(h);
            }
        }
        if (pBuf != NULL && cb > 0 &&
            !VidParseAspect(g_p.dwEncoding, pBuf, cb, &n, &d, szWhat, sizeof(szWhat))) {
            n = d = 0;
        }
        if (pBuf != NULL) LocalFree(pBuf);
        if (n <= 0 && g_p.fMp4 && g_p.mp4.dwDispWidth > 0 && g_p.mp4.dwDispHeight > 0 &&
            g_p.mp4.dwWidth > 0 && g_p.mp4.dwHeight > 0 &&
            g_p.mp4.dwDispWidth * g_p.mp4.dwHeight != g_p.mp4.dwDispHeight * g_p.mp4.dwWidth) {
            n = (LONG)(g_p.mp4.dwDispWidth * g_p.mp4.dwHeight);
            d = (LONG)(g_p.mp4.dwDispHeight * g_p.mp4.dwWidth);
            _snprintf(szWhat, sizeof(szWhat), "MP4 tkhd %ux%u", g_p.mp4.dwDispWidth,
                g_p.mp4.dwDispHeight);
        }
    }
    if (n > 0 && d > 0) {
        ReduceRatio(&n, &d);
        g_p.lParNum = n;
        g_p.lParDen = d;
        Log("vdectest: pixel aspect %d:%d (%s)", n, d, szWhat);
    } else {
        Log("vdectest: pixel aspect not stated, square pixels");
    }
}

static BOOL HandleFormatChange(void)
{
    BYTE fmt[256];
    DWORD cbFmt, i, cbNeed;
    const MMAL_EVENT_FORMAT_CHANGED_T *ev = (const MMAL_EVENT_FORMAT_CHANGED_T *)fmt;
    const MMAL_ES_FORMAT_T *f = (const MMAL_ES_FORMAT_T *)(ev + 1);
    const MMAL_ES_SPECIFIC_FORMAT_T *es = (const MMAL_ES_SPECIFIC_FORMAT_T *)(f + 1);
    MMAL_VIDEO_INTERLACE_T il;
    DWORD cbIl = sizeof(il);
    MMAL_STATUS_T status;
    char enc[5];

    EnterCriticalSection(&g_p.cs);
    cbFmt = g_p.cbFmt;
    memcpy(fmt, g_p.fmt, cbFmt);
    g_p.fFmtPending = FALSE;
    LeaveCriticalSection(&g_p.cs);

    if (cbFmt < sizeof(*ev) + sizeof(*f) + sizeof(*es)) {
        Log("vdectest: format change event too short (%u bytes)", cbFmt);
        return FALSE;
    }
    memcpy(enc, &f->encoding, 4);
    enc[4] = '\0';
    Log("vdectest: format change: '%s' %ux%u crop %d,%d %dx%d, par %d/%d, frame rate %d/%d, "
        "buffers min %u x %u rec %u x %u", enc, es->video.width, es->video.height,
        es->video.crop.x, es->video.crop.y, es->video.crop.width, es->video.crop.height,
        es->video.par.num, es->video.par.den, es->video.frame_rate.num,
        es->video.frame_rate.den, ev->buffer_num_min, ev->buffer_size_min,
        ev->buffer_num_recommended, ev->buffer_size_recommended);

    // Stop the output port: the decoder gives back every buffer
    if (g_p.fOutEnabled) {
        status = VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_DISABLE);
        if (status != MMAL_SUCCESS) {
            Log("vdectest: output port disable failed: %s", VcMmalStatusName(status));
        }
        g_p.fOutEnabled = FALSE;
        WaitOutputReturned();
    }

    // Frames of the old format still queued are dropped
    EnterCriticalSection(&g_p.cs);
    for (i = 0; i < g_p.qCount; i++)
        g_p.outb[g_p.readyQ[(g_p.qHead + i) % MAX_OUT_BUFS]].state = OB_FREE;
    g_p.qCount = 0;
    LeaveCriticalSection(&g_p.cs);

    // Commit the new format
    g_p.out.format.type = f->type;
    g_p.out.format.encoding = f->encoding;
    g_p.out.format.encoding_variant = f->encoding_variant;
    g_p.out.format.bitrate = f->bitrate;
    g_p.out.format.flags = f->flags;
    g_p.out.format.extradata_size = 0;
    g_p.out.es = *es;
    status = VcMmalPortSet(g_p.pMmal, &g_p.out);
    if (status != MMAL_SUCCESS) {
        Log("vdectest: output format commit failed: %s", VcMmalStatusName(status));
        return FALSE;
    }

    cbNeed = max(max(ev->buffer_size_min, ev->buffer_size_recommended),
        max(g_p.out.port.buffer_size_min, g_p.out.port.buffer_size_recommended));
    SetGeometry(&g_p.out.es);
    if (cbNeed > g_p.cbOut || g_p.fmtW != g_p.ovlW || g_p.fmtH != g_p.ovlH) {
        // The overlay may show one of the old buffers
        OverlayDestroy();
    }
    if (cbNeed > g_p.cbOut) {
        Log("vdectest: output buffers grow from %u to %u bytes", g_p.cbOut, cbNeed);
        FreeOutputBuffers();
        g_p.cbOut = cbNeed;
        for (i = 0; i < g_p.nOut; i++) {
            if (VcMmalMemAlloc(g_p.pMmal, g_p.cbOut, &g_p.outb[i].mem) != MMAL_SUCCESS) {
                Log("vdectest: cannot allocate output buffer %u of %u bytes", i, g_p.cbOut);
                return FALSE;
            }
        }
    }
    // Buffers that were on screen or retired are free again
    EnterCriticalSection(&g_p.cs);
    for (i = 0; i < g_p.nOut; i++) {
        if (!g_p.fOverlay || (int)i != g_p.shown) g_p.outb[i].state = OB_FREE;
    }
    LeaveCriticalSection(&g_p.cs);

    g_p.out.port.buffer_num = BUFFER_NUM_HEADERS;  // header pool (see the top)
    g_p.out.port.buffer_size = g_p.cbOut;
    status = VcMmalPortSet(g_p.pMmal, &g_p.out);
    if (status != MMAL_SUCCESS) {
        Log("vdectest: output buffer commit failed: %s", VcMmalStatusName(status));
        return FALSE;
    }

    il.eMode = MMAL_INTERLACE_PROGRESSIVE;
    if (VcMmalPortParamGet(g_p.pMmal, &g_p.out, MMAL_PARAMETER_VIDEO_INTERLACE_TYPE,
        &il, &cbIl) == MMAL_SUCCESS) {
        Log("vdectest: interlace mode %u%s", il.eMode,
            il.eMode == MMAL_INTERLACE_PROGRESSIVE ? " (progressive)" :
            " (interlaced: not deinterlaced yet)");
    }

    status = VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_ENABLE);
    if (status != MMAL_SUCCESS) {
        Log("vdectest: output port enable failed: %s", VcMmalStatusName(status));
        return FALSE;
    }
    g_p.fOutEnabled = TRUE;
    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].state == OB_FREE) SendOutput(i);
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// Restart: seek and loop (see the top)
//

// Flushes the decoder and starts the input again at MP4 sample s (a key
// frame) or at the start of an elementary stream
static BOOL Restart(DWORD s, const char *pszWhy)
{
    DWORD t = GetTickCount(), i, nLeft, nInBusy = 0, nOutBusy = 0, nQueued;
    MMAL_STATUS_T stIn, stOut;
    const char *pszHow = g_p.opt->fFlushDisable ? "disable" : "flush";

    EnterCriticalSection(&g_p.cs);
    g_p.fFlushing = TRUE;
    for (i = 0; i < g_p.nIn; i++) {
        if (g_p.inb[i].fBusy) nInBusy++;
    }
    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].state == OB_DECODER) nOutBusy++;
    }
    // Decoded frames not shown yet are dropped
    nQueued = g_p.qCount;
    for (i = 0; i < g_p.qCount; i++)
        g_p.outb[g_p.readyQ[(g_p.qHead + i) % MAX_OUT_BUFS]].state = OB_FREE;
    g_p.qCount = 0;
    LeaveCriticalSection(&g_p.cs);

    if (g_p.opt->fFlushDisable) {
        stIn = VcMmalPortAction(g_p.pMmal, &g_p.in, MMAL_WORKER_PORT_ACTION_DISABLE);
        g_p.fInEnabled = FALSE;
        stOut = VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_DISABLE);
        g_p.fOutEnabled = FALSE;
    } else {
        stIn = VcMmalPortAction(g_p.pMmal, &g_p.in, MMAL_WORKER_PORT_ACTION_FLUSH);
        stOut = VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_FLUSH);
    }
    if (stIn != MMAL_SUCCESS || stOut != MMAL_SUCCESS) {
        Log("vdectest: %s: port %s failed: input %s, output %s", pszWhy, pszHow,
            VcMmalStatusName(stIn), VcMmalStatusName(stOut));
        return FALSE;
    }
    nLeft = WaitReturned(TRUE);
    if (nLeft != 0) g_p.nRestartFail++;

    EnterCriticalSection(&g_p.cs);
    g_p.fFlushing = FALSE;
    g_p.fEosReceived = FALSE;
    g_p.fHaveOutPts = FALSE;
    LeaveCriticalSection(&g_p.cs);

    // The input from the new position, codec data first
    if (g_p.fMp4) {
        g_p.nextSample = s;
    } else {
        SetFilePointer(g_p.hEs, 0, NULL, FILE_BEGIN);
    }
    g_p.fConfigSent = FALSE;
    g_p.fInputDone = FALSE;
    g_p.fEosSent = FALSE;
    g_p.fEndCodeSent = FALSE;
    g_p.fClock = FALSE;         // the next frame starts the clock again
    g_p.nUnknownPts = 0;

    if (g_p.opt->fFlushDisable) {
        // Disable may reread the port settings: the header pool again
        g_p.in.port.buffer_num = BUFFER_NUM_HEADERS;
        g_p.in.port.buffer_size = g_p.cbIn;
        g_p.out.port.buffer_num = BUFFER_NUM_HEADERS;
        g_p.out.port.buffer_size = g_p.cbOut;
        if ((stIn = VcMmalPortSet(g_p.pMmal, &g_p.in)) != MMAL_SUCCESS ||
            (stIn = VcMmalPortAction(g_p.pMmal, &g_p.in, MMAL_WORKER_PORT_ACTION_ENABLE)) !=
            MMAL_SUCCESS) {
            Log("vdectest: %s: input port enable failed: %s", pszWhy, VcMmalStatusName(stIn));
            return FALSE;
        }
        g_p.fInEnabled = TRUE;
        if ((stOut = VcMmalPortSet(g_p.pMmal, &g_p.out)) != MMAL_SUCCESS ||
            (stOut = VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_ENABLE)) !=
            MMAL_SUCCESS) {
            Log("vdectest: %s: output port enable failed: %s", pszWhy,
                VcMmalStatusName(stOut));
            return FALSE;
        }
        g_p.fOutEnabled = TRUE;
    }
    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].state == OB_FREE) SendOutput(i);
    }

    if (g_p.fMp4) {
        Log("vdectest: %s: sample %u (%u ms), %s took %u ms; the decoder held %u input, "
            "%u output buffers%s; %u decoded frames dropped", pszWhy, s,
            (DWORD)(Mp4SamplePtsUs(&g_p.mp4, s) / 1000), pszHow, GetTickCount() - t, nInBusy,
            nOutBusy, nLeft ? " (NOT all returned)" : "", nQueued);
    } else {
        Log("vdectest: %s: start of the stream, %s took %u ms; the decoder held %u input, "
            "%u output buffers%s; %u decoded frames dropped", pszWhy, pszHow,
            GetTickCount() - t, nInBusy, nOutBusy, nLeft ? " (NOT all returned)" : "", nQueued);
    }
    return TRUE;
}

// Seek test positions spread over the file, jumping forwards and backwards:
// 1/16, 7/16, 13/16, 3/16, 9/16, 15/16, 5/16, 11/16, then again; each moved
// back to the key frame at or before it
static DWORD SeekTarget(void)
{
    DWORD k = g_p.seekStep++, s;

    s = (DWORD)(((ULONGLONG)g_p.mp4.nSamples * (((k * 3) % 8) * 2 + 1)) / 16);
    if (s >= g_p.mp4.nSamples) s = g_p.mp4.nSamples - 1;
    while (s > 0 && !g_p.mp4.pSamples[s].fKey) s--;
    return s;
}

//------------------------------------------------------------------------------
// Display
//

static DWORD FrameDue(const OUTBUF *b)
{
    if (b->pts != MMAL_TIME_UNKNOWN && g_p.pts0 != MMAL_TIME_UNKNOWN) {
        return g_p.t0 + (DWORD)((b->pts - g_p.pts0) / 1000);
    }
    return g_p.t0 + (DWORD)(((ULONGLONG)g_p.nUnknownPts * 1000 * g_p.opt->dwFpsDen) /
        g_p.opt->dwFpsNum);
}

// Shows due frames; returns how long until something is due (ms)
static DWORD Display(void)
{
    DWORD now = GetTickCount(), wait = 50, i, due, due2;
    int prev;
    BOOL fHave;

    // Decode only: every frame goes straight back
    if (g_p.opt->fNoDisplay) {
        for (;;) {
            EnterCriticalSection(&g_p.cs);
            fHave = (g_p.qCount > 0);
            if (fHave) {
                i = g_p.readyQ[g_p.qHead];
                g_p.qHead = (g_p.qHead + 1) % MAX_OUT_BUFS;
                g_p.qCount--;
            }
            LeaveCriticalSection(&g_p.cs);
            if (!fHave) break;
            g_p.nShown++;
            if (g_p.fOutEnabled) SendOutput(i);
        }
        return wait;
    }

    for (;;) {
        OUTBUF *b, *b2 = NULL;

        EnterCriticalSection(&g_p.cs);
        fHave = (g_p.qCount > 0);
        if (fHave) {
            i = g_p.readyQ[g_p.qHead];
            if (g_p.qCount > 1) b2 = &g_p.outb[g_p.readyQ[(g_p.qHead + 1) % MAX_OUT_BUFS]];
        }
        LeaveCriticalSection(&g_p.cs);
        if (!fHave) break;
        b = &g_p.outb[i];

        if (!g_p.fClock) {
            g_p.fClock = TRUE;
            g_p.t0 = now + PREROLL_MS;
            g_p.pts0 = b->pts;
        }
        due = FrameDue(b);
        if ((LONG)(due - now) > 0) {
            if (due - now < wait) wait = due - now;
            break;
        }

        EnterCriticalSection(&g_p.cs);
        g_p.qHead = (g_p.qHead + 1) % MAX_OUT_BUFS;
        g_p.qCount--;
        LeaveCriticalSection(&g_p.cs);
        if (b->pts == MMAL_TIME_UNKNOWN || g_p.pts0 == MMAL_TIME_UNKNOWN) g_p.nUnknownPts++;

        // Behind: when the next frame is due too, drop this one
        if (b2 != NULL) {
            due2 = FrameDue(b2);
            if ((LONG)(due2 - now) <= 0) {
                g_p.nDropped++;
                if (g_p.fOutEnabled) SendOutput(i);
                continue;
            }
        }

        if (!OverlayEnsure()) {
            g_p.nFlipFail++;
            if (g_p.fOutEnabled) SendOutput(i);
            continue;
        }
        if (!OverlayFlip(i)) {
            if (g_p.nFlipFail++ == 0) Log("vdectest: FLIP failed (error %u)", GetLastError());
            if (g_p.fOutEnabled) SendOutput(i);
            continue;
        }
        if ((LONG)(now - due) > 20) g_p.nLate++;
        g_p.nShown++;

        prev = g_p.shown;
        g_p.shown = (int)i;
        EnterCriticalSection(&g_p.cs);
        b->state = OB_SHOWN;
        if (prev >= 0 && prev != (int)i) {
            g_p.outb[prev].state = OB_RETIRED;
            g_p.outb[prev].tRetire = GetTickCount() + RETIRE_MS;
        }
        LeaveCriticalSection(&g_p.cs);
        now = GetTickCount();
    }

    // Retired buffers back to the decoder
    now = GetTickCount();
    for (i = 0; i < g_p.nOut; i++) {
        if (g_p.outb[i].state == OB_RETIRED) {
            if ((LONG)(now - g_p.outb[i].tRetire) >= 0) {
                if (g_p.fOutEnabled) SendOutput(i);
                else g_p.outb[i].state = OB_FREE;
            } else if (g_p.outb[i].tRetire - now < wait) {
                wait = g_p.outb[i].tRetire - now;
            }
        }
    }
    return wait;
}

static void Stats(BOOL fFinal)
{
    DWORD now = GetTickCount(), dt = now - g_p.tStats, idle = GetIdleTime(), i;
    DWORD n[5] = { 0, 0, 0, 0, 0 };

    // The total line: averages over the whole run
    if (fFinal) {
        dt = now - g_p.tStart;
        g_p.idleStats = g_p.idleStart;
        g_p.nDecodedStats = 0;
        g_p.nShownStats = 0;
    }
    if (dt == 0) dt = 1;
    EnterCriticalSection(&g_p.cs);
    for (i = 0; i < g_p.nOut; i++) n[g_p.outb[i].state]++;
    LeaveCriticalSection(&g_p.cs);

    Log("vdectest: %s%u.%u s: decoded %u (%u.%u fps), shown %u (%u.%u fps), dropped %u, "
        "late %u, corrupt %u, skipped by decoder %u, pts backwards %u, fed %u; "
        "output buffers dec/queue/shown/retired %u/%u/%u/%u; seeks %u, loops %u%s; "
        "idle %u%%", fFinal ? "total " : "", (now - g_p.tStart) / 1000,
        ((now - g_p.tStart) / 100) % 10, g_p.nDecoded,
        ((g_p.nDecoded - g_p.nDecodedStats) * 1000) / dt,
        (((g_p.nDecoded - g_p.nDecodedStats) * 10000) / dt) % 10, g_p.nShown,
        ((g_p.nShown - g_p.nShownStats) * 1000) / dt,
        (((g_p.nShown - g_p.nShownStats) * 10000) / dt) % 10, g_p.nDropped, g_p.nLate,
        g_p.nCorrupt, g_p.nSkipped, g_p.nBackwards, g_p.nFed,
        n[OB_DECODER], n[OB_READY], n[OB_SHOWN], n[OB_RETIRED], g_p.nSeeks, g_p.nPasses,
        g_p.nRestartFail ? " (FLUSH LEFT BUFFERS)" : "", ((idle - g_p.idleStats) * 100) / dt);
    g_p.tStats = now;
    g_p.idleStats = idle;
    g_p.nDecodedStats = g_p.nDecoded;
    g_p.nShownStats = g_p.nShown;
}

//------------------------------------------------------------------------------
// Setup and teardown
//

static const char *EsCodec(LPCWSTR pszFile, DWORD *pdwEncoding)
{
    const WCHAR *pExt = wcsrchr(pszFile, L'.');

    if (pExt == NULL) return NULL;
    if (!_wcsicmp(pExt, L".h264") || !_wcsicmp(pExt, L".264") || !_wcsicmp(pExt, L".avc")) {
        *pdwEncoding = MMAL_ENCODING_H264;
        return "H.264 elementary stream";
    }
    if (!_wcsicmp(pExt, L".m4v") || !_wcsicmp(pExt, L".cmp")) {
        *pdwEncoding = MMAL_ENCODING_MP4V;
        return "MPEG-4 elementary stream";
    }
    if (!_wcsicmp(pExt, L".263") || !_wcsicmp(pExt, L".h263")) {
        *pdwEncoding = MMAL_ENCODING_H263;
        return "H.263 elementary stream";
    }
    if (!_wcsicmp(pExt, L".m2v") || !_wcsicmp(pExt, L".mpv")) {
        *pdwEncoding = MMAL_ENCODING_MP2V;
        return "MPEG-2 elementary stream";
    }
    if (!_wcsicmp(pExt, L".vc1")) {
        *pdwEncoding = MMAL_ENCODING_WVC1;
        return "VC-1 (Annex G) elementary stream";
    }
    return NULL;
}

// TRUE if the file starts with an ISO BMFF box (MP4/MOV/M4V), whatever its
// extension: iTunes .m4v files are MP4 containers, not MPEG-4 elementary
// streams. Feeding a container to the decoder as a raw stream wedged the
// firmware's MMAL worker until a reboot (2026-11-29).
//
// Other containers are recognised too (*ppszOther), so the user gets a
// clear message instead of a decoder fed with container bytes.
static BOOL IsMp4File(LPCWSTR pszFile, const char **ppszOther)
{
    static const char *const s_boxes[] = {
        "ftyp", "moov", "mdat", "free", "skip", "wide", "uuid", "pnot", "pdin", "styp",
        "moof", "sidx", "junk"
    };
    static const BYTE s_asf[8] = { 0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11 };
    static const BYTE s_mkv[4] = { 0x1A, 0x45, 0xDF, 0xA3 };
    static const BYTE s_ps[4] = { 0x00, 0x00, 0x01, 0xBA };
    HANDLE hFile;
    BYTE hdr[400];
    DWORD cb = 0, i;
    BOOL fMp4 = FALSE;

    *ppszOther = NULL;
    hFile = CreateFile(pszFile, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return FALSE;
    if (ReadFile(hFile, hdr, sizeof(hdr), &cb, NULL) && cb >= 8) {
        for (i = 0; i < sizeof(s_boxes) / sizeof(s_boxes[0]); i++) {
            if (memcmp(hdr + 4, s_boxes[i], 4) == 0) fMp4 = TRUE;
        }
        if (fMp4) {
            // an MP4
        } else if (memcmp(hdr, s_asf, sizeof(s_asf)) == 0) {
            *ppszOther = "an ASF file (.wmv/.asf): not supported. VC-1 decodes only as WVC1 "
                "from a .vc1 elementary stream";
        } else if (cb >= 12 && memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "AVI ", 4) == 0) {
            *ppszOther = "an AVI file: not supported (remux it to MP4)";
        } else if (memcmp(hdr, s_mkv, sizeof(s_mkv)) == 0) {
            *ppszOther = "a Matroska/WebM file: not supported (remux it to MP4)";
        } else if (memcmp(hdr, s_ps, sizeof(s_ps)) == 0) {
            *ppszOther = "an MPEG program stream (.mpg/.vob): not supported (extract the "
                "video to .m2v)";
        } else if ((cb >= 377 && hdr[0] == 0x47 && hdr[188] == 0x47 && hdr[376] == 0x47) ||
            (cb >= 389 && hdr[4] == 0x47 && hdr[196] == 0x47 && hdr[388] == 0x47)) {
            *ppszOther = "an MPEG transport stream (.ts/.m2ts): not supported (extract "
                "the video)";
        } else {
            Log("vdectest: no MP4 box at the start: %02x %02x %02x %02x %02x %02x %02x %02x",
                hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7]);
        }
    }
    CloseHandle(hFile);
    return fMp4;
}

static BOOL OpenSource(char *pszError, DWORD cchError)
{
    const char *pszEs = NULL, *pszOther = NULL;
    DWORD cbAnnexB;

    if (GetFileAttributes(g_p.opt->pszFile) == 0xFFFFFFFF) {
        _snprintf(pszError, cchError, "cannot open the file (error %u%s)", GetLastError(),
            (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) ?
            ": not found" : "");
        return FALSE;
    }
    if (!IsMp4File(g_p.opt->pszFile, &pszOther)) {
        if (pszOther != NULL) {
            _snprintf(pszError, cchError, "%s", pszOther);
            return FALSE;
        }
        pszEs = EsCodec(g_p.opt->pszFile, &g_p.dwEncoding);
        if (pszEs == NULL) {
            _snprintf(pszError, cchError, "not an MP4 file and not a known elementary "
                "stream extension");
            return FALSE;
        }
    }

    if (pszEs != NULL) {
        g_p.hEs = CreateFile(g_p.opt->pszFile, GENERIC_READ, FILE_SHARE_READ, NULL,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_p.hEs == INVALID_HANDLE_VALUE) {
            g_p.hEs = NULL;
            _snprintf(pszError, cchError, "cannot open the file (error %u)", GetLastError());
            return FALSE;
        }
        g_p.pszCodec = pszEs;
        g_p.dwWidth = 1920;         // the decoder reports the real size
        g_p.dwHeight = 1080;
        return TRUE;
    }

    if (!Mp4Open(&g_p.mp4, g_p.opt->pszFile, pszError, cchError)) return FALSE;
    g_p.fMp4 = TRUE;
    g_p.dwWidth = g_p.mp4.dwWidth;
    g_p.dwHeight = g_p.mp4.dwHeight;
    if (g_p.mp4.nSamples > 1) {
        g_p.llFrameUs = (Mp4SampleDtsUs(&g_p.mp4, g_p.mp4.nSamples - 1) -
            Mp4SampleDtsUs(&g_p.mp4, 0)) / (g_p.mp4.nSamples - 1);
    }

    switch (g_p.mp4.dwCodec) {
    case MP4_CODEC_H264:
        g_p.dwEncoding = MMAL_ENCODING_H264;
        g_p.pszCodec = "H.264";
        if (g_p.opt->fAvc) {
            g_p.pConfig = g_p.mp4.pConfig;          // avcC as it is
            g_p.cbConfig = g_p.mp4.cbConfig;
        } else {
            g_p.fAnnexB = TRUE;
            g_p.pScratch = (BYTE *)LocalAlloc(LMEM_FIXED, g_p.mp4.cbConfig * 2 + 64);
            if (g_p.pScratch == NULL) return FALSE;
            cbAnnexB = Mp4AvcCToAnnexB(g_p.mp4.pConfig, g_p.mp4.cbConfig, g_p.pScratch,
                g_p.mp4.cbConfig * 2 + 64);
            if (cbAnnexB == 0) {
                _snprintf(pszError, cchError, "cannot parse avcC");
                return FALSE;
            }
            g_p.pConfig = g_p.pScratch;
            g_p.cbConfig = cbAnnexB;
            // Scratch for samples with 1/2-byte lengths (after the config is sent)
            if (g_p.mp4.dwNalLengthSize != 4) {
                BYTE *pBig = (BYTE *)LocalAlloc(LMEM_FIXED, g_p.mp4.cbMaxSample +
                    g_p.cbConfig);
                if (pBig == NULL) return FALSE;
                memcpy(pBig + g_p.mp4.cbMaxSample, g_p.pConfig, g_p.cbConfig);
                LocalFree(g_p.pScratch);
                g_p.pScratch = pBig;
                g_p.cbScratch = g_p.mp4.cbMaxSample;
                g_p.pConfig = pBig + g_p.mp4.cbMaxSample;
            }
        }
        break;
    case MP4_CODEC_MP4V:
        g_p.dwEncoding = MMAL_ENCODING_MP4V;
        g_p.pszCodec = "MPEG-4 Part 2";
        g_p.pConfig = g_p.mp4.pConfig;
        g_p.cbConfig = g_p.mp4.cbConfig;
        break;
    case MP4_CODEC_H263:
        g_p.dwEncoding = MMAL_ENCODING_H263;
        g_p.pszCodec = "H.263";
        break;
    case MP4_CODEC_MP2V:
        g_p.dwEncoding = MMAL_ENCODING_MP2V;
        g_p.pszCodec = "MPEG-2 (in MP4)";
        g_p.pConfig = g_p.mp4.pConfig;
        g_p.cbConfig = g_p.mp4.cbConfig;
        break;
    }
    return TRUE;
}

static BOOL SetupDecoder(char *pszError, DWORD cchError)
{
    MMAL_STATUS_T status;
    DWORD i, cbNeed;

#define CHECK(expr, what) \
    if ((status = (expr)) != MMAL_SUCCESS) { \
        _snprintf(pszError, cchError, "%s failed: %s (%d)", what, \
            VcMmalStatusName(status), status); \
        return FALSE; \
    }

    CHECK(VcMmalOpen(&g_p.pMmal), "open MMAL");
    VcMmalSetCallbacks(g_p.pMmal, OnBuffer, OnEvent, NULL);
    CHECK(VcMmalComponentCreate(g_p.pMmal, "ril.video_decode", &g_p.comp),
        "create ril.video_decode");
    CHECK(VcMmalPortGet(g_p.pMmal, g_p.comp.hComponent, MMAL_PORT_TYPE_CONTROL, 0, &g_p.ctl),
        "control port info");
    CHECK(VcMmalPortGet(g_p.pMmal, g_p.comp.hComponent, MMAL_PORT_TYPE_INPUT, 0, &g_p.in),
        "input port info");
    CHECK(VcMmalPortGet(g_p.pMmal, g_p.comp.hComponent, MMAL_PORT_TYPE_OUTPUT, 0, &g_p.out),
        "output port info");

    // Zero copy on both ports (Linux bcm2835-codec)
    CHECK(VcMmalPortParamSetUint32(g_p.pMmal, &g_p.in, MMAL_PARAMETER_ZERO_COPY, 1),
        "input ZERO_COPY");
    CHECK(VcMmalPortParamSetUint32(g_p.pMmal, &g_p.out, MMAL_PARAMETER_ZERO_COPY, 1),
        "output ZERO_COPY");
    if (VcMmalPortParamSetUint32(g_p.pMmal, &g_p.out, MMAL_PARAMETER_VIDEO_VALIDATE_TIMESTAMPS,
        0) != MMAL_SUCCESS) {
        Log("vdectest: VALIDATE_TIMESTAMPS not accepted");
    }
    // Input format (bcm2835-codec: flags 0, the decoder finds the frames)
    g_p.in.format.type = MMAL_ES_TYPE_VIDEO;
    g_p.in.format.encoding = g_p.dwEncoding;
    g_p.in.format.encoding_variant = (g_p.fMp4 && g_p.opt->fAvc &&
        g_p.dwEncoding == MMAL_ENCODING_H264) ? MMAL_ENCODING_VARIANT_H264_AVC1 : 0;
    g_p.in.format.flags = 0;
    g_p.in.format.extradata_size = 0;
    g_p.in.es.video.width = (g_p.dwWidth + 31) & ~31;
    g_p.in.es.video.height = (g_p.dwHeight + 15) & ~15;
    g_p.in.es.video.crop.x = 0;
    g_p.in.es.video.crop.y = 0;
    g_p.in.es.video.crop.width = (LONG)g_p.dwWidth;
    g_p.in.es.video.crop.height = (LONG)g_p.dwHeight;
    g_p.in.es.video.frame_rate.num = 0;
    g_p.in.es.video.frame_rate.den = 1;
    g_p.in.es.video.par.num = 1;
    g_p.in.es.video.par.den = 1;
    CHECK(VcMmalPortSet(g_p.pMmal, &g_p.in), "input format");

    // Input buffers: bcm2835-codec's sizes (512 KB, 768 KB above 720p), or
    // more if a frame (with the codec data in front of the first) needs it
    cbNeed = max(g_p.in.port.buffer_size_min, g_p.in.port.buffer_size_recommended);
    cbNeed = max(cbNeed, (g_p.dwHeight > 720) ? IN_BUF_LARGE : IN_BUF_SMALL);
    if (g_p.fMp4) {
        DWORD cbFrame = g_p.mp4.cbMaxSample;
        if (g_p.fAnnexB && g_p.mp4.dwNalLengthSize != 4) cbFrame *= 2;
        cbFrame += g_p.cbConfig + 1024;
        cbNeed = max(cbNeed, cbFrame);
    } else {
        cbNeed = max(cbNeed, ES_CHUNK_BYTES);
    }
    g_p.cbIn = (cbNeed + 4095) & ~4095;
    g_p.nIn = min(max(g_p.opt->nInBufs, g_p.in.port.buffer_num_min), MAX_IN_BUFS);
    // The firmware sizes its header pool from this at port enable (bcm2835-codec)
    g_p.in.port.buffer_num = BUFFER_NUM_HEADERS;
    g_p.in.port.buffer_size = g_p.cbIn;
    CHECK(VcMmalPortSet(g_p.pMmal, &g_p.in), "input buffers");
    for (i = 0; i < g_p.nIn; i++) {
        if (VcMmalMemAlloc(g_p.pMmal, g_p.cbIn, &g_p.inb[i].mem) != MMAL_SUCCESS) {
            _snprintf(pszError, cchError, "cannot allocate input buffer %u (%u bytes)", i,
                g_p.cbIn);
            return FALSE;
        }
    }

    // Output: I420 at the container's size until the decoder says otherwise
    CHECK(VcMmalPortGet(g_p.pMmal, g_p.comp.hComponent, MMAL_PORT_TYPE_OUTPUT, 0, &g_p.out),
        "output port info");
    // The decoder's number plus EXTRA_OUT_BUFFERS (FFmpeg mmaldec's count;
    // -outbufs overrides). Our buffers are in ARM RAM (zero copy). NOT
    // MMAL_PARAMETER_EXTRA_BUFFERS as FFmpeg sets it: at 1080p with the
    // default 64 MB GPU memory the decoder then failed with a flood of ENOSPC
    // error events and its MMAL worker stopped answering until a reboot
    // (Pi 1 B, 2026-11-29); it presumably reserves that many more frames in
    // GPU memory.
    {
        DWORD nBase = max(max(g_p.out.port.buffer_num_min, g_p.out.port.buffer_num_recommended), 1);
        g_p.nOut = (g_p.opt->nOutBufs != 0) ? g_p.opt->nOutBufs : nBase + EXTRA_OUT_BUFFERS;
        g_p.nOut = min(max(g_p.nOut, nBase), MAX_OUT_BUFS);
    }
    g_p.out.format.encoding = MMAL_ENCODING_I420;
    g_p.out.format.encoding_variant = MMAL_ENCODING_I420;
    CHECK(VcMmalPortSet(g_p.pMmal, &g_p.out), "output format");
    g_p.cbOut = max(g_p.out.port.buffer_size_min, g_p.out.port.buffer_size_recommended);
    g_p.cbOut = (g_p.cbOut + 4095) & ~4095;
    g_p.out.port.buffer_num = BUFFER_NUM_HEADERS;  // header pool (see the top)
    g_p.out.port.buffer_size = g_p.cbOut;
    CHECK(VcMmalPortSet(g_p.pMmal, &g_p.out), "output buffers");
    SetGeometry(&g_p.out.es);
    for (i = 0; i < g_p.nOut; i++) {
        if (VcMmalMemAlloc(g_p.pMmal, g_p.cbOut, &g_p.outb[i].mem) != MMAL_SUCCESS) {
            _snprintf(pszError, cchError, "cannot allocate output buffer %u (%u bytes)", i,
                g_p.cbOut);
            return FALSE;
        }
    }

    Log("vdectest: decoder set up: %s %ux%u, input %u x %u bytes, output %u x %u bytes "
        "(I420 %ux%u)", g_p.pszCodec, g_p.dwWidth, g_p.dwHeight, g_p.nIn, g_p.cbIn,
        g_p.nOut, g_p.cbOut, g_p.fmtW, g_p.fmtH);

    // Enable: control (events), input, output, then the component (FFmpeg order)
    if (VcMmalPortAction(g_p.pMmal, &g_p.ctl, MMAL_WORKER_PORT_ACTION_ENABLE) != MMAL_SUCCESS)
        Log("vdectest: control port enable failed (no error events)");
    CHECK(VcMmalPortAction(g_p.pMmal, &g_p.in, MMAL_WORKER_PORT_ACTION_ENABLE), "input enable");
    g_p.fInEnabled = TRUE;
    CHECK(VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_ENABLE),
        "output enable");
    g_p.fOutEnabled = TRUE;
    CHECK(VcMmalComponentEnable(g_p.pMmal, g_p.comp.hComponent), "component enable");
    g_p.fCompEnabled = TRUE;

    for (i = 0; i < g_p.nOut; i++) SendOutput(i);
    return TRUE;
#undef CHECK
}

static void Teardown(void)
{
    DWORD i, dwStart;
    BOOL fBusy;

    OverlayDestroy();
    if (g_p.pMmal != NULL) {
        if (g_p.fOutEnabled)
            VcMmalPortAction(g_p.pMmal, &g_p.out, MMAL_WORKER_PORT_ACTION_DISABLE);
        if (g_p.fInEnabled)
            VcMmalPortAction(g_p.pMmal, &g_p.in, MMAL_WORKER_PORT_ACTION_DISABLE);
        g_p.fOutEnabled = g_p.fInEnabled = FALSE;

        // Every buffer back before its memory goes
        dwStart = GetTickCount();
        do {
            fBusy = FALSE;
            EnterCriticalSection(&g_p.cs);
            for (i = 0; i < g_p.nIn; i++) fBusy |= g_p.inb[i].fBusy;
            for (i = 0; i < g_p.nOut; i++) fBusy |= (g_p.outb[i].state == OB_DECODER);
            LeaveCriticalSection(&g_p.cs);
            if (fBusy) Sleep(10);
        } while (fBusy && GetTickCount() - dwStart < DRAIN_TIMEOUT_MS);
        if (fBusy) Log("vdectest: some buffers were not returned by the decoder");

        if (g_p.fCompEnabled) VcMmalComponentDisable(g_p.pMmal, g_p.comp.hComponent);
        if (g_p.comp.hComponent != 0) VcMmalComponentDestroy(g_p.pMmal, g_p.comp.hComponent);
        for (i = 0; i < g_p.nIn; i++) {
            if (g_p.inb[i].mem.dwId != 0) VcMmalMemFree(g_p.pMmal, g_p.inb[i].mem.dwId);
        }
        FreeOutputBuffers();
        VcMmalClose(g_p.pMmal);
        g_p.pMmal = NULL;
    }
    if (g_p.fMp4) Mp4Close(&g_p.mp4);
    if (g_p.hEs != NULL) CloseHandle(g_p.hEs);
    if (g_p.pScratch != NULL) LocalFree(g_p.pScratch);
    if (g_p.hdc != NULL) ReleaseDC(NULL, g_p.hdc);
    if (g_p.hEvent != NULL) CloseHandle(g_p.hEvent);
    DeleteCriticalSection(&g_p.cs);
}

//------------------------------------------------------------------------------

BOOL PlayStoppedByUser(void)
{
    return g_fUserStop;
}

BOOL PlayFile(const PLAY_OPTIONS *pOpt, char *pszError, DWORD cchError)
{
    DWORD now, wait, tEnd = 0;
    BOOL fOk = FALSE, fHolding = FALSE;
    char szWhy[32];

    g_fUserStop = FALSE;
    memset(&g_p, 0, sizeof(g_p));
    g_p.opt = pOpt;
    g_p.shown = -1;
    InitializeCriticalSection(&g_p.cs);
    g_p.hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_p.hdc = GetDC(NULL);
    pszError[0] = '\0';

    if (!OpenSource(pszError, cchError)) goto done;
    DetectAspect();
    if (g_p.fMp4) {
        Log("vdectest: %s %ux%u, %u samples, timescale %u, largest sample %u bytes, %s",
            g_p.pszCodec, g_p.dwWidth, g_p.dwHeight, g_p.mp4.nSamples, g_p.mp4.dwTimeScale,
            g_p.mp4.cbMaxSample, g_p.fAnnexB ? "Annex B" : "as stored");
    } else {
        Log("vdectest: %s, shown at %u/%u fps", g_p.pszCodec, pOpt->dwFpsNum, pOpt->dwFpsDen);
    }
    if (!SetupDecoder(pszError, cchError)) goto done;
    if (pOpt->dwSeekSec != 0 && !g_p.fMp4) Log("vdectest: -seek needs an MP4 file; ignored");

    g_p.tStart = g_p.tStats = GetTickCount();
    g_p.tLastOutput = g_p.tStart;
    g_p.tNextSeek = g_p.tStart + pOpt->dwSeekSec * 1000;
    g_p.idleStats = g_p.idleStart = GetIdleTime();
    for (;;) {
        now = GetTickCount();
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            Log("vdectest: stopped (Esc)");
            g_fUserStop = TRUE;
            break;
        }
        if (pOpt->dwSeconds != 0 && now - g_p.tStart >= pOpt->dwSeconds * 1000) {
            Log("vdectest: time limit reached");
            break;
        }
        if (g_p.nErrorEvents != 0) {
            _snprintf(pszError, cchError, "the decoder reported an error (see the log)");
            Stats(TRUE);
            goto done;
        }

        if (g_p.dwOvlError != 0) {
            _snprintf(pszError, cchError, (g_p.dwOvlError == ERROR_BUSY) ?
                "the video overlay is in use by another application" :
                "cannot create the video overlay (error %u)", g_p.dwOvlError);
            Stats(TRUE);
            goto done;
        }
        if (g_p.fFmtPending && !HandleFormatChange()) {
            _snprintf(pszError, cchError, "output reconfiguration failed");
            goto done;
        }
        if (pOpt->dwSeekSec != 0 && g_p.fMp4 && !fHolding &&
            (LONG)(now - g_p.tNextSeek) >= 0) {
            g_p.tNextSeek = now + pOpt->dwSeekSec * 1000;
            g_p.nSeeks++;
            _snprintf(szWhy, sizeof(szWhy) - 1, "seek %u", g_p.nSeeks);
            szWhy[sizeof(szWhy) - 1] = '\0';
            if (!Restart(SeekTarget(), szWhy)) {
                _snprintf(pszError, cchError, "seek: decoder flush failed (see the log)");
                Stats(TRUE);
                goto done;
            }
        }
        FeedInput();
        wait = Display();

        if (!fHolding && (LONG)(now - g_p.tStats) >= STATS_MS) Stats(FALSE);

        // The end: everything decoded and shown
        if (g_p.fEosReceived && g_p.qCount == 0 && !fHolding) {
            if (pOpt->fLoop && (pOpt->nLoops == 0 || g_p.nPasses + 1 < pOpt->nLoops)) {
                g_p.nPasses++;
                _snprintf(szWhy, sizeof(szWhy) - 1, "loop %u", g_p.nPasses);
                szWhy[sizeof(szWhy) - 1] = '\0';
                if (!Restart(0, szWhy)) {
                    _snprintf(pszError, cchError, "loop: decoder flush failed (see the log)");
                    Stats(TRUE);
                    goto done;
                }
                continue;
            }
            if (pOpt->fHold && !pOpt->fNoDisplay) {
                // The last frame stays up until Esc
                Stats(TRUE);
                Log("vdectest: end of the stream; last frame held until Esc");
                fHolding = TRUE;
            } else {
                // The last frame stays a moment
                if (tEnd == 0) tEnd = now + (pOpt->fNoDisplay ? 0 : LAST_FRAME_MS);
                if ((LONG)(now - tEnd) >= 0) break;
            }
        }
        if (g_p.fEosSent && !g_p.fEosReceived && now - g_p.tEosSent >= EOS_TIMEOUT_MS) {
            // Taken as the end (the decoder may keep its last frames)
            Log("vdectest: the decoder did not answer the EOS in %u ms; taken as the end",
                EOS_TIMEOUT_MS);
            EnterCriticalSection(&g_p.cs);
            g_p.fEosReceived = TRUE;
            LeaveCriticalSection(&g_p.cs);
        }
        WaitForSingleObject(g_p.hEvent, fHolding ? 50 : (wait > 10 ? 10 : wait));
    }
    if (!fHolding) Stats(TRUE);
    fOk = TRUE;

done:
    Teardown();
    return fOk;
}
