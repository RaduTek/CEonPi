//
// vcdecoder.cpp - VideoCore MMAL video decoder for the DirectShow filter
//
// Ported from vdectest's vdecplay.cpp (H5/H6, verified on a Pi 1 Model B);
// see that file for why each setting is what it is. In short:
//   - zero copy on both ports, buffers from VCQ1: (imported through SMEM
//     with the L2-coherent 0x80000000 alias by vchiq.dll),
//   - input format flags 0, one frame per buffer flagged FRAME_END when the
//     source gives whole frames, pts only,
//   - ports told BUFFER_NUM_HEADERS buffers (the firmware sizes its header
//     pool from it), input buffers of 512/768 KB, output buffers = the
//     decoder's number + 10, NOT MMAL_PARAMETER_EXTRA_BUFFERS,
//   - input only while the decoder holds >= MIN_DECODER_OUT empty output
//     buffers,
//   - FORMAT_CHANGED (in an output buffer with zero copy): output port
//     disabled, new format committed, buffers regrown, port enabled,
//   - flush: PORT_ACTION_FLUSH on input then output (3-5 ms in H6),
//   - end of stream: the codec's end code, then an EOS header without
//     memory (the decoder does not always answer it: the filter times out).
//
#include <windows.h>
#include <stdio.h>
#include "dsutil.h"
#include "vcdecoder.h"

#define BUFFER_NUM_HEADERS  33
#define IN_BUF_COUNT        10
#define IN_BUF_SMALL        (512 * 1024)
#define IN_BUF_LARGE        (768 * 1024)
#define EXTRA_OUT_BUFFERS   10
#define MIN_DECODER_OUT     3
#define DRAIN_TIMEOUT_MS    1000
#define VCDEC_PACK_BYTES    (64 * 1024)     // SendChunk: send a packed buffer at this size

#define CTX_IN              0x49000000
#define CTX_OUT             0x4F000000
#define CTX_EOS             0x45000000
#define CTX_KIND_MASK       0xFF000000
#define CTX_INDEX_MASK      0x0000FFFF

static void OnBufferCb(void *pv, const MMAL_WORKER_BUFFER_FROM_HOST_MSG *pMsg)
{
    ((CVcDecoder *)pv)->OnBuffer(pMsg);
}

static void OnEventCb(void *pv, const MMAL_WORKER_EVENT_TO_HOST_MSG *pMsg, DWORD cbMsg)
{
    ((CVcDecoder *)pv)->OnEvent(pMsg, cbMsg);
}

CVcDecoder::CVcDecoder()
{
    m_pMmal = NULL;
    memset(&m_comp, 0, sizeof(m_comp));
    m_fInEnabled = m_fOutEnabled = m_fCompEnabled = FALSE;
    m_dwEncoding = 0;
    memset(m_inb, 0, sizeof(m_inb));
    memset(m_outb, 0, sizeof(m_outb));
    m_nIn = m_cbIn = m_nOut = m_cbOut = 0;
    m_iPend = -1;
    m_cbPend = 0;
    m_ptsPend = MMAL_TIME_UNKNOWN;
    m_fKeyPend = FALSE;
    InitializeCriticalSection(&m_cs);
    InitializeCriticalSection(&m_csPort);
    m_hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    m_hInEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    m_qHead = m_qCount = 0;
    m_fFmtPending = FALSE;
    m_cbFmt = 0;
    m_fEosReceived = m_fFlushing = FALSE;
    m_nErrorEvents = 0;
    m_nDecoded = m_nFormatChanges = 0;
    m_fmtW = m_fmtH = m_fmtPitch = 0;
    memset(&m_crop, 0, sizeof(m_crop));
    m_par.num = 1;
    m_par.den = 1;
    m_dwPoolGen = 0;
}

CVcDecoder::~CVcDecoder()
{
    Close();
    if (m_hEvent != NULL) CloseHandle(m_hEvent);
    if (m_hInEvent != NULL) CloseHandle(m_hInEvent);
    DeleteCriticalSection(&m_csPort);
    DeleteCriticalSection(&m_cs);
}

//------------------------------------------------------------------------------
// MMAL receive thread
//

void CVcDecoder::OnBuffer(const MMAL_WORKER_BUFFER_FROM_HOST_MSG *pMsg)
{
    DWORD ctx = pMsg->drvbuf.client_context, i = ctx & CTX_INDEX_MASK;
    const MMAL_BUFFER_HEADER_T *h = &pMsg->buffer_header;

    if (pMsg->header.status != MMAL_SUCCESS) {
        DsLog("vcvdec: buffer returned with status %d", pMsg->header.status);
    }
    EnterCriticalSection(&m_cs);
    if ((ctx & CTX_KIND_MASK) == CTX_IN && i < m_nIn) {
        m_inb[i].fBusy = FALSE;
    } else if ((ctx & CTX_KIND_MASK) == CTX_EOS) {
        // our EOS header (no memory) is back
    } else if ((ctx & CTX_KIND_MASK) == CTX_OUT && i < m_nOut) {
        OUTBUF *b = &m_outb[i];
        b->state = OB_FREE;
        if (h->cmd == MMAL_EVENT_FORMAT_CHANGED) {
            // zero copy: the event is in our buffer
            DWORD cb = min(h->length, sizeof(m_fmt));
            memcpy(m_fmt, b->mem.pvUser, cb);
            m_cbFmt = cb;
            m_fFmtPending = TRUE;
        } else if (h->cmd != 0) {
            DsLog("vcvdec: event 0x%08x in an output buffer", h->cmd);
        } else if (m_fFlushing) {
            // flushed: whatever it holds is dropped
        } else {
            if (h->flags & MMAL_BUFFER_HEADER_FLAG_EOS) m_fEosReceived = TRUE;
            if (h->length > 0) {
                b->state = OB_READY;
                b->pts = h->pts;
                b->flags = h->flags;
                m_readyQ[(m_qHead + m_qCount) % VCDEC_MAX_OUT] = i;
                m_qCount++;
                m_nDecoded++;
            }
        }
    }
    LeaveCriticalSection(&m_cs);
    SetEvent(m_hEvent);
    SetEvent(m_hInEvent);
}

void CVcDecoder::OnEvent(const MMAL_WORKER_EVENT_TO_HOST_MSG *pMsg, DWORD cbMsg)
{
    DWORD cbData = pMsg->length;

    (void)cbMsg;
    if (cbData > MMAL_WORKER_EVENT_SPACE) cbData = MMAL_WORKER_EVENT_SPACE;
    if (pMsg->cmd == MMAL_EVENT_FORMAT_CHANGED) {
        EnterCriticalSection(&m_cs);
        m_cbFmt = min(cbData, sizeof(m_fmt));
        memcpy(m_fmt, pMsg->data, m_cbFmt);
        m_fFmtPending = TRUE;
        LeaveCriticalSection(&m_cs);
    } else if (pMsg->cmd == MMAL_EVENT_ERROR) {
        if (InterlockedIncrement((LONG *)&m_nErrorEvents) == 1) {
            DsLog("vcvdec: decoder ERROR event on port type %u: status %s", pMsg->port_type,
                VcMmalStatusName(cbData >= 4 ? *(const MMAL_STATUS_T *)pMsg->data :
                (MMAL_STATUS_T)-1));
        }
    } else {
        DsLog("vcvdec: event 0x%08x on port type %u", pMsg->cmd, pMsg->port_type);
    }
    SetEvent(m_hEvent);
    SetEvent(m_hInEvent);
}

//------------------------------------------------------------------------------
// Buffers
//

BOOL CVcDecoder::SendInputBuf(int i, DWORD cb, DWORD flags, LONGLONG pts)
{
    MMAL_BUFFER_HEADER_T hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.data = m_inb[i].mem.dwVcHandle;
    hdr.alloc_size = m_cbIn;
    hdr.length = cb;
    hdr.flags = flags;
    hdr.pts = pts;
    hdr.dts = MMAL_TIME_UNKNOWN;
    if (VcMmalBufferSend(m_pMmal, &m_in, &hdr, 0, CTX_IN | i, TRUE) != MMAL_SUCCESS) {
        EnterCriticalSection(&m_cs);
        m_inb[i].fBusy = FALSE;
        LeaveCriticalSection(&m_cs);
        return FALSE;
    }
    return TRUE;
}

BOOL CVcDecoder::SendOutput(int i)
{
    MMAL_BUFFER_HEADER_T hdr;

    memset(&hdr, 0, sizeof(hdr));
    hdr.data = m_outb[i].mem.dwVcHandle;
    hdr.alloc_size = m_cbOut;
    hdr.pts = MMAL_TIME_UNKNOWN;
    hdr.dts = MMAL_TIME_UNKNOWN;
    EnterCriticalSection(&m_cs);
    m_outb[i].state = OB_DECODER;
    LeaveCriticalSection(&m_cs);
    if (VcMmalBufferSend(m_pMmal, &m_out, &hdr, 0, CTX_OUT | i, TRUE) != MMAL_SUCCESS) {
        EnterCriticalSection(&m_cs);
        m_outb[i].state = OB_FREE;
        LeaveCriticalSection(&m_cs);
        return FALSE;
    }
    SetEvent(m_hInEvent);
    return TRUE;
}

// Input only while the decoder has empty output buffers to decode into
BOOL CVcDecoder::MayFeed()
{
    DWORD i, n = 0;

    if (!m_fOutEnabled) return FALSE;
    EnterCriticalSection(&m_cs);
    for (i = 0; i < m_nOut; i++) {
        if (m_outb[i].state == OB_DECODER) n++;
    }
    LeaveCriticalSection(&m_cs);
    return n >= min(MIN_DECODER_OUT, m_nOut);
}

// A free input buffer once the decoder may take more; -1 if hAbort was set
int CVcDecoder::TakeInput(HANDLE hAbort)
{
    HANDLE h[2];
    DWORD i;

    h[0] = hAbort;
    h[1] = m_hInEvent;
    for (;;) {
        if (WaitForSingleObject(hAbort, 0) == WAIT_OBJECT_0) return -1;
        if (MayFeed()) {
            EnterCriticalSection(&m_cs);
            for (i = 0; i < m_nIn; i++) {
                if (!m_inb[i].fBusy) {
                    m_inb[i].fBusy = TRUE;
                    LeaveCriticalSection(&m_cs);
                    return (int)i;
                }
            }
            LeaveCriticalSection(&m_cs);
        }
        // 50 ms: also re-checks after a format change re-enabled the port
        WaitForMultipleObjects(2, h, FALSE, 50);
    }
}

DWORD CVcDecoder::WaitReturned(BOOL fInput)
{
    DWORD dwStart = GetTickCount(), i, nBusy;

    for (;;) {
        nBusy = 0;
        EnterCriticalSection(&m_cs);
        for (i = 0; i < m_nOut; i++) {
            if (m_outb[i].state == OB_DECODER) nBusy++;
        }
        if (fInput) {
            for (i = 0; i < m_nIn; i++) {
                if (m_inb[i].fBusy) nBusy++;
            }
        }
        LeaveCriticalSection(&m_cs);
        if (nBusy == 0) return 0;
        if (GetTickCount() - dwStart >= DRAIN_TIMEOUT_MS) {
            DsLog("vcvdec: %u buffers not returned by the decoder", nBusy);
            return nBusy;
        }
        WaitForSingleObject(m_hInEvent, 10);
    }
}

DWORD CVcDecoder::CountTaken()
{
    DWORD i, n = 0;

    EnterCriticalSection(&m_cs);
    for (i = 0; i < m_nOut; i++) {
        if (m_outb[i].state == OB_TAKEN) n++;
    }
    LeaveCriticalSection(&m_cs);
    return n;
}

// Caller must NOT hold m_csPort (ReturnFrameGen acquires m_csPort to mark
// OB_TAKEN -> OB_FREE when the output port is disabled).
DWORD CVcDecoder::WaitTaken(DWORD dwTimeoutMs)
{
    DWORD dwStart = GetTickCount(), nTaken;

    for (;;) {
        nTaken = CountTaken();
        if (nTaken == 0) return 0;
        if (GetTickCount() - dwStart >= dwTimeoutMs) {
            DsLog("vcvdec: %u output buffers still held by downstream after %u ms", nTaken,
                dwTimeoutMs);
            return nTaken;
        }
        WaitForSingleObject(m_hInEvent, 10);
    }
}

void CVcDecoder::FreeOutputBuffers()
{
    DWORD i;

    for (i = 0; i < m_nOut; i++) {
        if (m_outb[i].mem.dwId != 0) VcMmalMemFree(m_pMmal, m_outb[i].mem.dwId);
        memset(&m_outb[i], 0, sizeof(m_outb[i]));
    }
}

void CVcDecoder::SetGeometry(const MMAL_ES_SPECIFIC_FORMAT_T *es)
{
    m_fmtW = es->video.width;
    m_fmtH = es->video.height;
    m_fmtPitch = es->video.width;           // MMAL I420: pitch = (aligned) width
    m_crop = es->video.crop;
    if (m_crop.width <= 0 || m_crop.height <= 0) {
        m_crop.x = m_crop.y = 0;
        m_crop.width = (int)m_fmtW;
        m_crop.height = (int)m_fmtH;
    }
    m_par = es->video.par;
    if (m_par.num <= 0 || m_par.den <= 0) {
        m_par.num = 1;
        m_par.den = 1;
    }
}

//------------------------------------------------------------------------------
// Open / close
//

HRESULT CVcDecoder::Open(DWORD dwEncoding, DWORD dwWidth, DWORD dwHeight, DWORD cbMaxInput)
{
    MMAL_STATUS_T st;
    DWORD i, cbNeed, nBase, t = GetTickCount();
    char enc[5];

#define CHECK(expr, what) \
    if ((st = (expr)) != MMAL_SUCCESS) { \
        DsLog("vcvdec: %s failed: %s", what, VcMmalStatusName(st)); \
        Close(); \
        return E_FAIL; \
    }

    Close();
    EnterCriticalSection(&m_cs);
    m_dwPoolGen++;
    LeaveCriticalSection(&m_cs);
    m_dwEncoding = dwEncoding;
    m_fEosReceived = m_fFlushing = FALSE;
    m_nErrorEvents = 0;
    m_qHead = m_qCount = 0;
    m_fFmtPending = FALSE;
    if (dwWidth == 0 || dwHeight == 0) {
        dwWidth = 1920;
        dwHeight = 1080;
    }

    CHECK(VcMmalOpen(&m_pMmal), "open MMAL");
    VcMmalSetCallbacks(m_pMmal, OnBufferCb, OnEventCb, this);
    CHECK(VcMmalComponentCreate(m_pMmal, "ril.video_decode", &m_comp), "create ril.video_decode");
    CHECK(VcMmalPortGet(m_pMmal, m_comp.hComponent, MMAL_PORT_TYPE_CONTROL, 0, &m_ctl),
        "control port info");
    CHECK(VcMmalPortGet(m_pMmal, m_comp.hComponent, MMAL_PORT_TYPE_INPUT, 0, &m_in),
        "input port info");
    CHECK(VcMmalPortGet(m_pMmal, m_comp.hComponent, MMAL_PORT_TYPE_OUTPUT, 0, &m_out),
        "output port info");
    CHECK(VcMmalPortParamSetUint32(m_pMmal, &m_in, MMAL_PARAMETER_ZERO_COPY, 1),
        "input ZERO_COPY");
    CHECK(VcMmalPortParamSetUint32(m_pMmal, &m_out, MMAL_PARAMETER_ZERO_COPY, 1),
        "output ZERO_COPY");
    VcMmalPortParamSetUint32(m_pMmal, &m_out, MMAL_PARAMETER_VIDEO_VALIDATE_TIMESTAMPS, 0);

    m_in.format.type = MMAL_ES_TYPE_VIDEO;
    m_in.format.encoding = dwEncoding;
    m_in.format.encoding_variant = 0;
    m_in.format.flags = 0;
    m_in.format.extradata_size = 0;
    m_in.es.video.width = (dwWidth + 31) & ~31;
    m_in.es.video.height = (dwHeight + 15) & ~15;
    m_in.es.video.crop.x = 0;
    m_in.es.video.crop.y = 0;
    m_in.es.video.crop.width = (int)dwWidth;
    m_in.es.video.crop.height = (int)dwHeight;
    m_in.es.video.frame_rate.num = 0;
    m_in.es.video.frame_rate.den = 1;
    m_in.es.video.par.num = 1;
    m_in.es.video.par.den = 1;
    CHECK(VcMmalPortSet(m_pMmal, &m_in), "input format");

    cbNeed = max(m_in.port.buffer_size_min, m_in.port.buffer_size_recommended);
    cbNeed = max(cbNeed, (dwHeight > 720) ? IN_BUF_LARGE : IN_BUF_SMALL);
    cbNeed = max(cbNeed, cbMaxInput + 1024);
    m_cbIn = (cbNeed + 4095) & ~4095;
    m_nIn = min(max(IN_BUF_COUNT, m_in.port.buffer_num_min), VCDEC_MAX_IN);
    m_in.port.buffer_num = BUFFER_NUM_HEADERS;
    m_in.port.buffer_size = m_cbIn;
    CHECK(VcMmalPortSet(m_pMmal, &m_in), "input buffers");
    for (i = 0; i < m_nIn; i++) {
        CHECK(VcMmalMemAlloc(m_pMmal, m_cbIn, &m_inb[i].mem), "input buffer allocation");
    }

    CHECK(VcMmalPortGet(m_pMmal, m_comp.hComponent, MMAL_PORT_TYPE_OUTPUT, 0, &m_out),
        "output port info");
    nBase = max(max(m_out.port.buffer_num_min, m_out.port.buffer_num_recommended), 1);
    m_nOut = min(nBase + EXTRA_OUT_BUFFERS, VCDEC_MAX_OUT);
    m_out.format.encoding = MMAL_ENCODING_I420;
    m_out.format.encoding_variant = MMAL_ENCODING_I420;
    CHECK(VcMmalPortSet(m_pMmal, &m_out), "output format");
    m_cbOut = max(m_out.port.buffer_size_min, m_out.port.buffer_size_recommended);
    m_cbOut = (m_cbOut + 4095) & ~4095;
    m_out.port.buffer_num = BUFFER_NUM_HEADERS;
    m_out.port.buffer_size = m_cbOut;
    CHECK(VcMmalPortSet(m_pMmal, &m_out), "output buffers");
    SetGeometry(&m_out.es);
    for (i = 0; i < m_nOut; i++) {
        CHECK(VcMmalMemAlloc(m_pMmal, m_cbOut, &m_outb[i].mem), "output buffer allocation");
    }

    if (VcMmalPortAction(m_pMmal, &m_ctl, MMAL_WORKER_PORT_ACTION_ENABLE) != MMAL_SUCCESS)
        DsLog("vcvdec: control port enable failed (no error events)");
    CHECK(VcMmalPortAction(m_pMmal, &m_in, MMAL_WORKER_PORT_ACTION_ENABLE), "input enable");
    m_fInEnabled = TRUE;
    CHECK(VcMmalPortAction(m_pMmal, &m_out, MMAL_WORKER_PORT_ACTION_ENABLE), "output enable");
    m_fOutEnabled = TRUE;
    CHECK(VcMmalComponentEnable(m_pMmal, m_comp.hComponent), "component enable");
    m_fCompEnabled = TRUE;
    for (i = 0; i < m_nOut; i++) SendOutput((int)i);

    memcpy(enc, &dwEncoding, 4);
    enc[4] = '\0';
    DsLog("vcvdec: decoder open: '%s' %ux%u, input %u x %u KB, output %u x %u KB (%u ms)", enc,
        dwWidth, dwHeight, m_nIn, m_cbIn / 1024, m_nOut, m_cbOut / 1024, GetTickCount() - t);
    return S_OK;
#undef CHECK
}

void CVcDecoder::Close()
{
    DWORD i;

    if (m_pMmal == NULL) return;
    DropPending();      // never sent: WaitReturned would wait for it
    EnterCriticalSection(&m_csPort);
    if (m_fOutEnabled) VcMmalPortAction(m_pMmal, &m_out, MMAL_WORKER_PORT_ACTION_DISABLE);
    if (m_fInEnabled) VcMmalPortAction(m_pMmal, &m_in, MMAL_WORKER_PORT_ACTION_DISABLE);
    EnterCriticalSection(&m_cs);
    m_fOutEnabled = m_fInEnabled = FALSE;
    LeaveCriticalSection(&m_cs);
    WaitReturned(TRUE);
    if (CountTaken() > 0) {
        LeaveCriticalSection(&m_csPort);
        WaitTaken(500);
        EnterCriticalSection(&m_csPort);
    }
    EnterCriticalSection(&m_cs);
    m_dwPoolGen++;
    LeaveCriticalSection(&m_cs);
    if (m_fCompEnabled) VcMmalComponentDisable(m_pMmal, m_comp.hComponent);
    if (m_comp.hComponent != 0) VcMmalComponentDestroy(m_pMmal, m_comp.hComponent);
    m_fCompEnabled = FALSE;
    for (i = 0; i < m_nIn; i++) {
        if (m_inb[i].mem.dwId != 0) VcMmalMemFree(m_pMmal, m_inb[i].mem.dwId);
        memset(&m_inb[i], 0, sizeof(m_inb[i]));
    }
    FreeOutputBuffers();
    VcMmalClose(m_pMmal);
    m_pMmal = NULL;
    memset(&m_comp, 0, sizeof(m_comp));
    m_nIn = m_nOut = 0;
    m_qHead = m_qCount = 0;
    LeaveCriticalSection(&m_csPort);
    DsLog("vcvdec: decoder closed after %u frames", m_nDecoded);
}

//------------------------------------------------------------------------------
// Input
//

HRESULT CVcDecoder::Send(const BYTE *p, DWORD cb, LONGLONG ptsUs, BOOL fFrame, BOOL fKey,
    HANDLE hAbort)
{
    DWORD off = 0, n, flags;
    int i;
    BOOL fLast;

    if (m_pMmal == NULL) return E_UNEXPECTED;
    SendPending();      // as below, a buffer the port refuses is lost, not fatal
    do {
        if ((i = TakeInput(hAbort)) < 0) return S_FALSE;
        n = min(cb - off, m_cbIn);
        memcpy(m_inb[i].mem.pvUser, p + off, n);
        fLast = (off + n >= cb);
        flags = 0;
        if (fFrame && fLast) flags |= MMAL_BUFFER_HEADER_FLAG_FRAME_END;
        if (fKey && off == 0) flags |= MMAL_BUFFER_HEADER_FLAG_KEYFRAME;
        EnterCriticalSection(&m_csPort);
        SendInputBuf(i, n, flags, off == 0 ? ptsUs : MMAL_TIME_UNKNOWN);
        LeaveCriticalSection(&m_csPort);
        off += n;
    } while (off < cb);
    return S_OK;
}

HRESULT CVcDecoder::SendChunk(const BYTE *p, DWORD cb, LONGLONG ptsUs, BOOL fKey, HANDLE hAbort)
{
    DWORD n, cbSendAt;
    int i;

    if (m_pMmal == NULL) return E_UNEXPECTED;
    // A chunk with a time starts a new buffer, so the time stays with the
    // data it belongs to (DVD video: about one time per frame)
    if (ptsUs != MMAL_TIME_UNKNOWN && m_iPend >= 0 && m_cbPend > 0) {
        SendPending();
    }
    cbSendAt = min(m_cbIn, VCDEC_PACK_BYTES);
    while (cb > 0) {
        if (m_iPend < 0) {
            if ((i = TakeInput(hAbort)) < 0) return S_FALSE;
            m_iPend = i;
            m_cbPend = 0;
            m_ptsPend = ptsUs;
            m_fKeyPend = fKey;
        }
        n = min(cb, m_cbIn - m_cbPend);
        memcpy((BYTE *)m_inb[m_iPend].mem.pvUser + m_cbPend, p, n);
        m_cbPend += n;
        p += n;
        cb -= n;
        // The rest of a chunk that did not fit has no time of its own
        ptsUs = MMAL_TIME_UNKNOWN;
        fKey = FALSE;
        if (m_cbPend >= cbSendAt) SendPending();
    }
    return S_OK;
}

HRESULT CVcDecoder::SendPending()
{
    int i = m_iPend;
    DWORD cb = m_cbPend;
    BOOL fOk;

    if (i < 0) return S_OK;
    m_iPend = -1;
    m_cbPend = 0;
    if (cb == 0) {
        EnterCriticalSection(&m_cs);
        m_inb[i].fBusy = FALSE;
        LeaveCriticalSection(&m_cs);
        return S_OK;
    }
    EnterCriticalSection(&m_csPort);
    fOk = SendInputBuf(i, cb, m_fKeyPend ? MMAL_BUFFER_HEADER_FLAG_KEYFRAME : 0, m_ptsPend);
    LeaveCriticalSection(&m_csPort);
    return fOk ? S_OK : E_FAIL;
}

// The packed buffer is thrown away (flush, close): back to the free pool
void CVcDecoder::DropPending()
{
    if (m_iPend >= 0) {
        EnterCriticalSection(&m_cs);
        m_inb[m_iPend].fBusy = FALSE;
        LeaveCriticalSection(&m_cs);
    }
    m_iPend = -1;
    m_cbPend = 0;
}

HRESULT CVcDecoder::SendEos(HANDLE hAbort)
{
    static const BYTE s_h264End[] = { 0, 0, 0, 1, 0x0B };   // end of stream NAL
    static const BYTE s_mp4vEnd[] = { 0, 0, 1, 0xB1 };      // VOS end
    static const BYTE s_mp2vEnd[] = { 0, 0, 1, 0xB7 };      // sequence end
    static const BYTE s_vc1End[] = { 0, 0, 1, 0x0A };       // end of sequence
    const BYTE *pEnd = NULL;
    DWORD cbEnd = 0;
    MMAL_BUFFER_HEADER_T hdr;
    MMAL_STATUS_T st;

    if (m_pMmal == NULL) return E_UNEXPECTED;
    SendPending();      // the last packed stream data goes before the end code
    // The end code tells the parser the last frame is complete
    switch (m_dwEncoding) {
    case MMAL_ENCODING_H264: pEnd = s_h264End; cbEnd = sizeof(s_h264End); break;
    case MMAL_ENCODING_MP4V: pEnd = s_mp4vEnd; cbEnd = sizeof(s_mp4vEnd); break;
    case MMAL_ENCODING_MP1V:
    case MMAL_ENCODING_MP2V: pEnd = s_mp2vEnd; cbEnd = sizeof(s_mp2vEnd); break;
    case MMAL_ENCODING_WVC1: pEnd = s_vc1End; cbEnd = sizeof(s_vc1End); break;
    }
    if (pEnd != NULL && Send(pEnd, cbEnd, MMAL_TIME_UNKNOWN, TRUE, FALSE, hAbort) != S_OK) {
        return S_FALSE;
    }
    // As Linux bcm2835-codec: a header without memory, flag EOS only
    memset(&hdr, 0, sizeof(hdr));
    hdr.flags = MMAL_BUFFER_HEADER_FLAG_EOS;
    EnterCriticalSection(&m_csPort);
    st = VcMmalBufferSend(m_pMmal, &m_in, &hdr, 0, CTX_EOS, TRUE);
    LeaveCriticalSection(&m_csPort);
    return st == MMAL_SUCCESS ? S_OK : E_FAIL;
}

HRESULT CVcDecoder::Flush()
{
    MMAL_STATUS_T stIn, stOut;
    DWORD i, t = GetTickCount(), nLeft;

    if (m_pMmal == NULL) return S_OK;
    DropPending();      // never sent: WaitReturned would wait for it
    EnterCriticalSection(&m_csPort);
    EnterCriticalSection(&m_cs);
    m_fFlushing = TRUE;
    for (i = 0; i < m_qCount; i++)
        m_outb[m_readyQ[(m_qHead + i) % VCDEC_MAX_OUT]].state = OB_FREE;
    m_qCount = 0;
    LeaveCriticalSection(&m_cs);

    stIn = VcMmalPortAction(m_pMmal, &m_in, MMAL_WORKER_PORT_ACTION_FLUSH);
    stOut = VcMmalPortAction(m_pMmal, &m_out, MMAL_WORKER_PORT_ACTION_FLUSH);
    nLeft = WaitReturned(TRUE);

    EnterCriticalSection(&m_cs);
    m_fFlushing = FALSE;
    m_fEosReceived = FALSE;
    LeaveCriticalSection(&m_cs);
    for (i = 0; i < m_nOut; i++) {
        if (m_outb[i].state == OB_FREE && m_fOutEnabled) SendOutput((int)i);
    }
    LeaveCriticalSection(&m_csPort);

    DsLog("vcvdec: flush %s/%s in %u ms%s", VcMmalStatusName(stIn), VcMmalStatusName(stOut),
        GetTickCount() - t, nLeft ? " (NOT all buffers returned)" : "");
    return (stIn == MMAL_SUCCESS && stOut == MMAL_SUCCESS) ? S_OK : E_FAIL;
}

//------------------------------------------------------------------------------
// Output
//

BOOL CVcDecoder::TakeFrame(VCDEC_FRAME *pFrame)
{
    BOOL fHave = FALSE;
    DWORD i;

    EnterCriticalSection(&m_cs);
    if (m_qCount > 0) {
        i = m_readyQ[m_qHead];
        m_qHead = (m_qHead + 1) % VCDEC_MAX_OUT;
        m_qCount--;
        m_outb[i].state = OB_TAKEN;
        pFrame->index = (int)i;
        pFrame->poolGen = m_dwPoolGen;
        pFrame->pData = (const BYTE *)m_outb[i].mem.pvUser;
        pFrame->busAddr = m_outb[i].mem.dwBusAddr;
        pFrame->pts = m_outb[i].pts;
        pFrame->flags = m_outb[i].flags;
        fHave = TRUE;
    }
    LeaveCriticalSection(&m_cs);
    return fHave;
}

void CVcDecoder::ReturnFrame(int index)
{
    ReturnFrameGen(index, m_dwPoolGen);
}

void CVcDecoder::ReturnFrameGen(int index, DWORD poolGen)
{
    BOOL fSend = FALSE;

    EnterCriticalSection(&m_csPort);
    EnterCriticalSection(&m_cs);
    if (poolGen == m_dwPoolGen && index >= 0 && (DWORD)index < m_nOut &&
        m_outb[index].state == OB_TAKEN) {
        if (m_fOutEnabled && m_pMmal != NULL) {
            fSend = TRUE;
        } else {
            m_outb[index].state = OB_FREE;
        }
    }
    LeaveCriticalSection(&m_cs);
    if (fSend) {
        SendOutput(index);
    } else {
        SetEvent(m_hInEvent);
    }
    LeaveCriticalSection(&m_csPort);
}

void CVcDecoder::Service()
{
    if (m_pMmal != NULL && m_fFmtPending) {
        EnterCriticalSection(&m_csPort);
        if (!HandleFormatChange()) DsLog("vcvdec: output reconfiguration failed");
        LeaveCriticalSection(&m_csPort);
    }
}

// Caller holds m_csPort; no frame may be TAKEN (the output thread returns
// its frames before calling Service)
BOOL CVcDecoder::HandleFormatChange()
{
    BYTE fmt[256];
    DWORD cbFmt, i, cbNeed;
    const MMAL_EVENT_FORMAT_CHANGED_T *ev = (const MMAL_EVENT_FORMAT_CHANGED_T *)fmt;
    const MMAL_ES_FORMAT_T *f = (const MMAL_ES_FORMAT_T *)(ev + 1);
    const MMAL_ES_SPECIFIC_FORMAT_T *es = (const MMAL_ES_SPECIFIC_FORMAT_T *)(f + 1);
    MMAL_STATUS_T st;

    EnterCriticalSection(&m_cs);
    cbFmt = m_cbFmt;
    memcpy(fmt, m_fmt, cbFmt);
    m_fFmtPending = FALSE;
    LeaveCriticalSection(&m_cs);
    if (cbFmt < sizeof(*ev) + sizeof(*f) + sizeof(*es)) {
        DsLog("vcvdec: format change event too short (%u bytes)", cbFmt);
        return FALSE;
    }
    m_nFormatChanges++;
    DsLog("vcvdec: format change: %ux%u crop %d,%d %dx%d, frame rate %d/%d, buffers min %u x %u",
        es->video.width, es->video.height, es->video.crop.x, es->video.crop.y,
        es->video.crop.width, es->video.crop.height, es->video.frame_rate.num,
        es->video.frame_rate.den, ev->buffer_num_min, ev->buffer_size_min);

    if (m_fOutEnabled) {
        st = VcMmalPortAction(m_pMmal, &m_out, MMAL_WORKER_PORT_ACTION_DISABLE);
        if (st != MMAL_SUCCESS) DsLog("vcvdec: output disable failed: %s", VcMmalStatusName(st));
        EnterCriticalSection(&m_cs);
        m_fOutEnabled = FALSE;
        LeaveCriticalSection(&m_cs);
        WaitReturned(FALSE);
    }
    EnterCriticalSection(&m_cs);
    for (i = 0; i < m_qCount; i++)
        m_outb[m_readyQ[(m_qHead + i) % VCDEC_MAX_OUT]].state = OB_FREE;
    m_qCount = 0;
    LeaveCriticalSection(&m_cs);

    m_out.format.type = f->type;
    m_out.format.encoding = f->encoding;
    m_out.format.encoding_variant = f->encoding_variant;
    m_out.format.bitrate = f->bitrate;
    m_out.format.flags = f->flags;
    m_out.format.extradata_size = 0;
    m_out.es = *es;
    if ((st = VcMmalPortSet(m_pMmal, &m_out)) != MMAL_SUCCESS) {
        DsLog("vcvdec: output format commit failed: %s", VcMmalStatusName(st));
        return FALSE;
    }
    cbNeed = max(max(ev->buffer_size_min, ev->buffer_size_recommended),
        max(m_out.port.buffer_size_min, m_out.port.buffer_size_recommended));
    SetGeometry(&m_out.es);
    if (cbNeed > m_cbOut) {
        DsLog("vcvdec: output buffers grow from %u to %u bytes", m_cbOut, cbNeed);
        if (CountTaken() > 0) {
            LeaveCriticalSection(&m_csPort);
            WaitTaken(500);
            EnterCriticalSection(&m_csPort);
            if (m_pMmal == NULL) return FALSE;
        }
        EnterCriticalSection(&m_cs);
        m_dwPoolGen++;
        LeaveCriticalSection(&m_cs);
        FreeOutputBuffers();
        m_cbOut = (cbNeed + 4095) & ~4095;
        for (i = 0; i < m_nOut; i++) {
            if (VcMmalMemAlloc(m_pMmal, m_cbOut, &m_outb[i].mem) != MMAL_SUCCESS) {
                DsLog("vcvdec: cannot allocate output buffer %u of %u bytes", i, m_cbOut);
                m_nOut = i;
                break;
            }
        }
        EnterCriticalSection(&m_cs);
        for (i = 0; i < m_nOut; i++) m_outb[i].state = OB_FREE;
        LeaveCriticalSection(&m_cs);
    }

    m_out.port.buffer_num = BUFFER_NUM_HEADERS;
    m_out.port.buffer_size = m_cbOut;
    if ((st = VcMmalPortSet(m_pMmal, &m_out)) != MMAL_SUCCESS) {
        DsLog("vcvdec: output buffer commit failed: %s", VcMmalStatusName(st));
        return FALSE;
    }
    if ((st = VcMmalPortAction(m_pMmal, &m_out, MMAL_WORKER_PORT_ACTION_ENABLE)) != MMAL_SUCCESS) {
        DsLog("vcvdec: output enable failed: %s", VcMmalStatusName(st));
        return FALSE;
    }
    EnterCriticalSection(&m_cs);
    m_fOutEnabled = TRUE;
    LeaveCriticalSection(&m_cs);
    for (i = 0; i < m_nOut; i++) {
        if (m_outb[i].state == OB_FREE) SendOutput((int)i);
    }
    return TRUE;
}
