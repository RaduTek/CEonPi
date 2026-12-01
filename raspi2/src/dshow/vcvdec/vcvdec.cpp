//
// vcvdec.cpp - VideoCore hardware video decoder filter (vcvdec.dll), CEonPi
//
// P1 of the DirectShow plan (~/.claude/plans/vc4-dshow.md). A transform
// filter between CE 7's splitters and a video renderer:
//
//   MP4 demux ('h264', 'mp4v'), AVI splitter ('xvid', 'DX50', ...),
//   MPEG-I splitter (MPEG1Payload: MPEG-1 and MPEG-2 program streams),
//   ASF ('WVC1'), MPEG-2 demux (MPEG2_VIDEO)
//     -> CVcDecoder (vcdecoder.cpp: ril.video_decode over VCHIQ, zero copy)
//     -> YV12 / I420 samples COPIED into the downstream allocator's buffers
//
// The copy is the compatibility path: any renderer that takes YV12 (the
// stock Video Renderer and VMR on vc4disp's DirectDraw overlay) works. P2
// adds a private zero-copy output type for our own overlay renderer.
//
// What the splitters deliver (P0 probe, 2026-11-30): H.264 from MP4 in
// Annex B with SPS/PPS in-band in the first sample and nothing in the
// format block; MPEG-4 Part 2 (MP4, AVI) with VOS/VOL in-band; MPEG-1/2
// from the MPEG-I splitter as ~2 KB pack chunks with sparse times and the
// sequence header in the format block. Whole frames (MP4, AVI, ASF) go to
// the decoder flagged FRAME_END; chunks do not.
//
// Threads: the upstream streaming thread calls Receive, which blocks inside
// CVcDecoder::Send while the decoder has no room (back pressure). An output
// thread takes decoded frames, copies them into delivery buffers and
// delivers them, handles decoder format changes and sends EndOfStream once
// the decoder has drained (or has been silent for EOS_TIMEOUT_MS: it does
// not answer EOS for every codec, H6). Seeking: BeginFlush aborts a blocked
// Receive, EndFlush flushes the decoder (PORT_ACTION_FLUSH) under the
// receive lock; the codec configuration (SPS/PPS, VOL, sequence header)
// seen at the start is sent again in front of the first sample after a
// flush unless that sample starts with it.
//
// Registered statically (files\platform.reg, BSP_DSHOW_VCVDEC) with a merit
// above CE's own MPEG-1 and WMV/MPEG-4 decoders. Codecs the firmware has no
// licence for (MPEG-2, VC-1: "codec_enabled" through the GCMD service) are
// refused at connection, so the graph falls back to another decoder.
//
#include <windows.h>
#include <string.h>
#include <streams.h>
#include <initguid.h>
#include <vchiqapi.h>
#include "dsguids.h"
#include "dsutil.h"
#include "vc4frame.h"
#include "vcdecoder.h"
#include <vidinfo.h>

#define EOS_TIMEOUT_MS          2000
#define OUT_THREAD_POLL_MS      20
#define DEFAULT_FRAME_TIME      400000      // 40 ms (100 ns units)
#define MAX_CONFIG_BYTES        1024
#define MAX_DECODE_WIDTH        1920
#define MAX_DECODE_HEIGHT       1088
#define VC4_DUMMY_BUF_SIZE      64          // tiny backing buffer for zero-copy samples
#define PAR_SCAN_SAMPLES        100         // input samples searched for a stream aspect

// Where the pixel aspect ratio came from (a higher value wins)
#define PAR_NONE                0
#define PAR_CONTAINER           1           // VIDEOINFOHEADER2 picture aspect
#define PAR_STREAM              2           // bitstream header (vidinfo.cpp)
#define PAR_FILE                3           // MP4 header read from the file (pasp / avcC)

static LONG Gcd(LONG a, LONG b);

// {e436eb81-524f-11ce-9f53-0020af0ba770}
static const GUID s_MEDIASUBTYPE_MPEG1Payload =
    { 0xe436eb81, 0x524f, 0x11ce, { 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 } };
// {e06d8026-db46-11cf-b4d1-00805f6cbbea}
static const GUID s_MEDIASUBTYPE_MPEG2_VIDEO =
    { 0xe06d8026, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
// {e06d80e3-db46-11cf-b4d1-00805f6cbbea}
static const GUID s_FORMAT_MPEG2Video =
    { 0xe06d80e3, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };

#define VC_FCC(a, b, c, d) \
    ((DWORD)(BYTE)(a) | ((DWORD)(BYTE)(b) << 8) | ((DWORD)(BYTE)(c) << 16) | \
     ((DWORD)(BYTE)(d) << 24))

// FOURCC subtypes and how each one is decoded
static const struct {
    DWORD fcc;
    DWORD dwEncoding;
    BOOL fFrames;               // one whole frame per sample
} s_fourccTypes[] = {
    { VC_FCC('h', '2', '6', '4'), MMAL_ENCODING_H264, TRUE },
    { VC_FCC('H', '2', '6', '4'), MMAL_ENCODING_H264, TRUE },
    { VC_FCC('m', 'p', '4', 'v'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('M', 'P', '4', 'V'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('x', 'v', 'i', 'd'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('X', 'V', 'I', 'D'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('d', 'i', 'v', 'x'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('D', 'I', 'V', 'X'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('d', 'x', '5', '0'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('D', 'X', '5', '0'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('F', 'M', 'P', '4'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('M', '4', 'S', '2'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('m', '4', 's', '2'), MMAL_ENCODING_MP4V, TRUE },
    { VC_FCC('H', '2', '6', '3'), MMAL_ENCODING_H263, TRUE },
    { VC_FCC('h', '2', '6', '3'), MMAL_ENCODING_H263, TRUE },
    { VC_FCC('W', 'V', 'C', '1'), MMAL_ENCODING_WVC1, TRUE },
    { VC_FCC('w', 'v', 'c', '1'), MMAL_ENCODING_WVC1, TRUE },
};

static BOOL IsFourccGuid(REFGUID g, DWORD *pFcc)
{
    static const BYTE s_tail[8] = { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 };

    if (g.Data2 != 0x0000 || g.Data3 != 0x0010 || memcmp(g.Data4, s_tail, 8) != 0) return FALSE;
    *pFcc = g.Data1;
    return TRUE;
}

//------------------------------------------------------------------------------
// Firmware codec licences ("codec_enabled XXXX" through our own GCMD
// connection on VCQ1:, as vdectest's vcmem.cpp does)
//

static BOOL FirmwareCodecEnabled(const char *pszCodec)
{
    HANDLE hDev;
    VCHIQ_SERVICE_OPEN_IN in;
    VCHIQ_MSG_RECV_IN rin;
    DWORD hService = 0, cb = 0;
    BYTE msg[sizeof(VCHIQ_MSG_SEND_HDR) + 64];
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)msg;
    char reply[256];
    int n;
    BOOL fEnabled = FALSE;

    hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hDev == INVALID_HANDLE_VALUE) return FALSE;
    in.dwFourCC = VCHIQ_FOURCC('G', 'C', 'M', 'D');
    in.wVersion = 1;
    in.wVersionMin = 1;
    if (DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &hService,
        sizeof(hService), &cb, NULL)) {
        n = _snprintf((char *)msg + sizeof(*pHdr), 63, "codec_enabled %s", pszCodec);
        pHdr->hService = hService;
        pHdr->cbData = (DWORD)n + 1;
        msg[sizeof(*pHdr) + n] = 0;
        rin.hService = hService;
        rin.dwTimeoutMs = 2000;
        if (DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_SEND, msg, sizeof(*pHdr) + n + 1, NULL, 0,
            &cb, NULL) &&
            DeviceIoControl(hDev, IOCTL_VCHIQ_MSG_RECV, &rin, sizeof(rin), reply,
            sizeof(reply) - 1, &cb, NULL) && cb > sizeof(int)) {
            reply[cb] = '\0';
            // "MPG2=enabled" after the 32-bit error code
            fEnabled = (*(int *)reply == 0 && strstr(reply + sizeof(int), "enabled") != NULL &&
                strstr(reply + sizeof(int), "disabled") == NULL);
            DsLog("vcvdec: firmware %s: %s", pszCodec, reply + sizeof(int));
        }
        DeviceIoControl(hDev, IOCTL_VCHIQ_SERVICE_CLOSE, &hService, sizeof(hService), NULL, 0,
            &cb, NULL);
    }
    CloseHandle(hDev);
    return fEnabled;
}

// Cached per process: 0 = not asked yet, 1 = enabled, 2 = disabled
static LONG g_mpg2State, g_wvc1State;

static BOOL CodecAllowed(DWORD dwEncoding)
{
    LONG *pState = NULL;
    const char *pszName = NULL;

    if (dwEncoding == MMAL_ENCODING_MP2V) {
        pState = &g_mpg2State;
        pszName = "MPG2";
    } else if (dwEncoding == MMAL_ENCODING_WVC1) {
        pState = &g_wvc1State;
        pszName = "WVC1";
    } else {
        return TRUE;            // H.264, MPEG-4, H.263 need no licence
    }
    if (*pState == 0) *pState = FirmwareCodecEnabled(pszName) ? 1 : 2;
    return *pState == 1;
}

//------------------------------------------------------------------------------
// Zero-copy sample and allocator (MEDIASUBTYPE_VC4_FRAME -> vcvrend.dll)
//
// Each CVcMediaSample wraps one MMAL output buffer reference (index + poolGen)
// and exposes IVc4Frame. When the sample's final Release() returns it to
// CVcAllocator::ReleaseBuffer(), the buffer is given straight back to
// CVcDecoder. Dropped, flushed or late-stopped samples therefore never leak
// VideoCore memory.
//

class CVcVideoDecoder;

class CVcMediaSample : public CMediaSample, public IVc4Frame
{
public:
    CVcMediaSample(CBaseAllocator *pAllocator, HRESULT *phr, LPBYTE pBuffer, LONG length)
        : CMediaSample(NAME("VC4 zero-copy sample"), pAllocator, phr, pBuffer, length)
    {
        memset(&m_info, 0, sizeof(m_info));
        m_nBufIndex = -1;
        m_dwPoolGen = 0;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void **ppv)
    {
        if (ppv == NULL) return E_POINTER;
        if (riid == IID_IVc4Frame) {
            *ppv = (IVc4Frame *)this;
            AddRef();
            return S_OK;
        }
        return CMediaSample::QueryInterface(riid, ppv);
    }

    STDMETHODIMP_(ULONG) AddRef() { return CMediaSample::AddRef(); }
    STDMETHODIMP_(ULONG) Release() { return CMediaSample::Release(); }

    STDMETHODIMP GetVc4Frame(VC4_FRAME_INFO *pInfo)
    {
        if (pInfo == NULL) return E_POINTER;
        if (m_nBufIndex < 0) return E_FAIL;
        *pInfo = m_info;
        return S_OK;
    }

    void AttachFrame(const VC4_FRAME_INFO *pInfo, int index, DWORD poolGen)
    {
        m_info = *pInfo;
        m_nBufIndex = index;
        m_dwPoolGen = poolGen;
    }

    void DetachFrame(int *pIndex, DWORD *pPoolGen)
    {
        *pIndex = m_nBufIndex;
        *pPoolGen = m_dwPoolGen;
        m_nBufIndex = -1;
        m_dwPoolGen = 0;
    }

private:
    VC4_FRAME_INFO m_info;
    int m_nBufIndex;
    DWORD m_dwPoolGen;
};

class CVcAllocator : public CBaseAllocator
{
public:
    CVcAllocator(CVcVideoDecoder *pOwner, HRESULT *phr);
    ~CVcAllocator();

    void DetachOwner();

    STDMETHODIMP SetProperties(ALLOCATOR_PROPERTIES *pRequest, ALLOCATOR_PROPERTIES *pActual);
    STDMETHODIMP ReleaseBuffer(IMediaSample *pSample);

protected:
    HRESULT Alloc();
    void Free();
    void ReallyFree();

private:
    CRITICAL_SECTION m_csOwner;
    CVcVideoDecoder *m_pOwner;
    BYTE *m_pDummy;
};

class CVcOutputPin : public CTransformOutputPin
{
public:
    CVcOutputPin(CVcVideoDecoder *pFilter, HRESULT *phr);
    ~CVcOutputPin();

    HRESULT DecideAllocator(IMemInputPin *pPin, IMemAllocator **ppAlloc);
    HRESULT BreakConnect();
    void DetachAllocatorOwner();

private:
    CVcVideoDecoder *m_pVcFilter;
    CVcAllocator *m_pVcAlloc;
};

//------------------------------------------------------------------------------
// The filter
//

class CVcVideoDecoder : public CTransformFilter
{
public:
    static CUnknown * WINAPI CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);

    CVcVideoDecoder(LPUNKNOWN pUnk, HRESULT *phr);
    ~CVcVideoDecoder();

    CBasePin *GetPin(int n);

    HRESULT CheckInputType(const CMediaType *mtIn);
    HRESULT CheckTransform(const CMediaType *mtIn, const CMediaType *mtOut);
    HRESULT DecideBufferSize(IMemAllocator *pAlloc, ALLOCATOR_PROPERTIES *pProp);
    HRESULT GetMediaType(int iPosition, CMediaType *pMediaType);
    HRESULT SetMediaType(PIN_DIRECTION dir, const CMediaType *pmt);

    HRESULT Receive(IMediaSample *pSample);
    HRESULT EndOfStream();
    HRESULT BeginFlush();
    HRESULT EndFlush();
    HRESULT StartStreaming();
    HRESULT StopStreaming();
    STDMETHODIMP Stop();

    void ReturnZeroCopyFrame(int index, DWORD poolGen) { m_dec.ReturnFrameGen(index, poolGen); }

private:
    BOOL ParseInputType(const CMediaType *mt, DWORD *pdwEncoding, BOOL *pfFrames,
        LONG *plWidth, LONG *plHeight, REFERENCE_TIME *ptAvg);
    void SetOutputLayout(const CMediaType *pmt);
    void CaptureConfig(const BYTE *p, DWORD cb);
    BOOL StartsWithConfig(const BYTE *p, DWORD cb);
    void SetPar(LONG lNum, LONG lDen, int iSource, const char *pszWhat);
    void ParFromContainer(const CMediaType *pmt);
    void ParFromStream(const BYTE *p, DWORD cb);
    void ParFromFile();
    void ParFromFormatBlock(const CMediaType *pmt);
    void DeliverFrame(const VCDEC_FRAME *pf);
    void OutputLoop();
    static DWORD WINAPI OutputThread(LPVOID pv);

    CVcDecoder m_dec;

    // From the input type
    DWORD m_dwEncoding;
    BOOL m_fFrames;
    LONG m_lWidth, m_lHeight;
    REFERENCE_TIME m_tAvgIn;    // 0 = not stated (or not believable)

    // Pixel aspect ratio: the VideoCore decoder reports 1:1 for every stream
    // (anamorphic DVD and H.264 included), so it comes from the bitstream
    // header (vidinfo.cpp) or the container; passed on in VC4_FRAME_INFO
    // and the copy path's VIDEOINFOHEADER2 picture aspect.
    LONG m_lParNum, m_lParDen;
    int m_iParSource;           // PAR_*
    DWORD m_nParScanned;        // input samples searched so far

    // Output layout (from the connected / changed output type)
    BOOL m_fZeroCopy;
    BOOL m_fYV12;
    LONG m_lOutStride, m_lOutWidth, m_lOutHeight;

    // Codec configuration seen at the start (resent after a flush)
    BYTE m_config[MAX_CONFIG_BYTES];
    DWORD m_cbConfig;
    BOOL m_fConfigCaptured;
    BOOL m_fNeedConfig;

    // Streaming state
    HANDLE m_hAbort;            // manual reset: stop blocking in Receive
    HANDLE m_hQuit;             // manual reset: output thread ends
    HANDLE m_hThread;
    volatile BOOL m_fFlushing;
    volatile LONG m_lGen;       // bumped by every flush
    volatile BOOL m_fEosPending;
    BOOL m_fErrorSignalled;
    BOOL m_fDiscontinuity;
    DWORD m_tLastActivity;
    REFERENCE_TIME m_tLastOut, m_tFrame;
    BOOL m_fHaveLastOut;

    // Statistics
    DWORD m_nReceived, m_nDelivered, m_nDeliverFail;
};

CVcAllocator::CVcAllocator(CVcVideoDecoder *pOwner, HRESULT *phr)
    : CBaseAllocator(NAME("VC4 zero-copy allocator"), NULL, phr)
{
    InitializeCriticalSection(&m_csOwner);
    m_pOwner = pOwner;
    m_pDummy = NULL;
}

CVcAllocator::~CVcAllocator()
{
    Decommit();
    ReallyFree();
    DeleteCriticalSection(&m_csOwner);
}

void CVcAllocator::DetachOwner()
{
    EnterCriticalSection(&m_csOwner);
    m_pOwner = NULL;
    LeaveCriticalSection(&m_csOwner);
}

STDMETHODIMP CVcAllocator::SetProperties(ALLOCATOR_PROPERTIES *pRequest,
    ALLOCATOR_PROPERTIES *pActual)
{
    CAutoLock lck(this);

    if (pRequest == NULL || pActual == NULL) return E_POINTER;
    if (m_bCommitted) return VFW_E_ALREADY_COMMITTED;
    if (m_lFree.GetCount() < m_lAllocated) return VFW_E_BUFFERS_OUTSTANDING;

    m_lCount = max(pRequest->cBuffers, (LONG)VCDEC_MAX_OUT);
    m_lSize = max(pRequest->cbBuffer, (LONG)VC4_DUMMY_BUF_SIZE);
    m_lAlignment = max(pRequest->cbAlign, 1L);
    m_lPrefix = 0;
    m_bChanged = TRUE;

    pActual->cBuffers = m_lCount;
    pActual->cbBuffer = m_lSize;
    pActual->cbAlign = m_lAlignment;
    pActual->cbPrefix = m_lPrefix;
    return S_OK;
}

HRESULT CVcAllocator::Alloc()
{
    CAutoLock lck(this);
    HRESULT hr = CBaseAllocator::Alloc();
    BYTE *p;

    if (FAILED(hr)) return hr;
    if (hr == S_FALSE) return NOERROR;

    ReallyFree();
    m_pDummy = new BYTE[m_lCount * m_lSize];
    if (m_pDummy == NULL) return E_OUTOFMEMORY;
    memset(m_pDummy, 0, m_lCount * m_lSize);

    for (p = m_pDummy; m_lAllocated < m_lCount; m_lAllocated++, p += m_lSize) {
        CVcMediaSample *pSample = new CVcMediaSample(this, &hr, p, m_lSize);
        if (pSample == NULL) return E_OUTOFMEMORY;
        if (FAILED(hr)) {
            delete pSample;
            return hr;
        }
        m_lFree.Add(pSample);
    }
    m_bChanged = FALSE;
    return NOERROR;
}

void CVcAllocator::Free()
{
    // Kept until ReallyFree (destructor or changed properties), as CMemAllocator
}

void CVcAllocator::ReallyFree()
{
    CMediaSample *pSample;

    while ((pSample = m_lFree.RemoveHead()) != NULL) {
        delete pSample;
    }
    m_lAllocated = 0;
    if (m_pDummy != NULL) {
        delete[] m_pDummy;
        m_pDummy = NULL;
    }
}

STDMETHODIMP CVcAllocator::ReleaseBuffer(IMediaSample *pSample)
{
    CVcMediaSample *pVc = (CVcMediaSample *)pSample;
    int idx = -1;
    DWORD gen = 0;

    if (pVc != NULL) pVc->DetachFrame(&idx, &gen);
    if (idx >= 0) {
        EnterCriticalSection(&m_csOwner);
        if (m_pOwner != NULL) m_pOwner->ReturnZeroCopyFrame(idx, gen);
        LeaveCriticalSection(&m_csOwner);
    }
    return CBaseAllocator::ReleaseBuffer(pSample);
}

CVcOutputPin::CVcOutputPin(CVcVideoDecoder *pFilter, HRESULT *phr)
    : CTransformOutputPin(NAME("VC4 output pin"), pFilter, phr, L"XForm Out")
{
    m_pVcFilter = pFilter;
    m_pVcAlloc = NULL;
}

CVcOutputPin::~CVcOutputPin()
{
    DetachAllocatorOwner();
}

void CVcOutputPin::DetachAllocatorOwner()
{
    if (m_pVcAlloc != NULL) {
        m_pVcAlloc->DetachOwner();
        m_pVcAlloc->Release();
        m_pVcAlloc = NULL;
    }
}

HRESULT CVcOutputPin::BreakConnect()
{
    DetachAllocatorOwner();
    return CTransformOutputPin::BreakConnect();
}

HRESULT CVcOutputPin::DecideAllocator(IMemInputPin *pPin, IMemAllocator **ppAlloc)
{
    if (*m_mt.Subtype() == MEDIASUBTYPE_VC4_FRAME) {
        HRESULT hr = S_OK;
        ALLOCATOR_PROPERTIES prop;
        CVcAllocator *pAlloc;

        DetachAllocatorOwner();
        pAlloc = new CVcAllocator(m_pVcFilter, &hr);
        if (pAlloc == NULL) return E_OUTOFMEMORY;
        if (FAILED(hr)) {
            delete pAlloc;
            return hr;
        }
        pAlloc->AddRef();
        *ppAlloc = pAlloc;

        memset(&prop, 0, sizeof(prop));
        pPin->GetAllocatorRequirements(&prop);
        if (prop.cbAlign == 0) prop.cbAlign = 1;

        hr = DecideBufferSize(*ppAlloc, &prop);
        if (SUCCEEDED(hr)) {
            hr = pPin->NotifyAllocator(*ppAlloc, TRUE);
            if (SUCCEEDED(hr)) {
                m_pVcAlloc = pAlloc;
                m_pVcAlloc->AddRef();
                return S_OK;
            }
        }
        pAlloc->DetachOwner();
        (*ppAlloc)->Release();
        *ppAlloc = NULL;
        return hr;
    }
    return CTransformOutputPin::DecideAllocator(pPin, ppAlloc);
}

CUnknown * WINAPI CVcVideoDecoder::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr)
{
    CVcVideoDecoder *p = new CVcVideoDecoder(pUnk, phr);
    if (p == NULL && phr != NULL) *phr = E_OUTOFMEMORY;
    return p;
}

CVcVideoDecoder::CVcVideoDecoder(LPUNKNOWN pUnk, HRESULT *phr)
    : CTransformFilter(NAME("CEonPi VideoCore video decoder"), pUnk, CLSID_CeonpiVcVideoDecoder)
{
    m_dwEncoding = 0;
    m_fFrames = TRUE;
    m_lWidth = m_lHeight = 0;
    m_tAvgIn = 0;
    m_lParNum = m_lParDen = 1;
    m_iParSource = PAR_NONE;
    m_nParScanned = 0;
    m_fZeroCopy = FALSE;
    m_fYV12 = TRUE;
    m_lOutStride = m_lOutWidth = m_lOutHeight = 0;
    m_cbConfig = 0;
    m_fConfigCaptured = m_fNeedConfig = FALSE;
    m_hAbort = CreateEvent(NULL, TRUE, FALSE, NULL);
    m_hQuit = CreateEvent(NULL, TRUE, FALSE, NULL);
    m_hThread = NULL;
    m_fFlushing = FALSE;
    m_lGen = 0;
    m_fEosPending = FALSE;
    m_fErrorSignalled = FALSE;
    m_fDiscontinuity = TRUE;
    m_tLastActivity = 0;
    m_tLastOut = m_tFrame = 0;
    m_fHaveLastOut = FALSE;
    m_nReceived = m_nDelivered = m_nDeliverFail = 0;
    if (m_hAbort == NULL || m_hQuit == NULL) *phr = E_OUTOFMEMORY;
}

CVcVideoDecoder::~CVcVideoDecoder()
{
    if (m_pOutput != NULL) ((CVcOutputPin *)m_pOutput)->DetachAllocatorOwner();
    m_dec.Close();
    if (m_hAbort != NULL) CloseHandle(m_hAbort);
    if (m_hQuit != NULL) CloseHandle(m_hQuit);
}

CBasePin *CVcVideoDecoder::GetPin(int n)
{
    HRESULT hr = S_OK;

    if (m_pInput == NULL) {
        m_pInput = new CTransformInputPin(NAME("Transform input pin"), this, &hr, L"XForm In");
        if (m_pInput == NULL) return NULL;
        m_pOutput = new CVcOutputPin(this, &hr);
        if (m_pOutput == NULL) {
            delete m_pInput;
            m_pInput = NULL;
            return NULL;
        }
    }
    if (n == 0) return m_pInput;
    if (n == 1) return m_pOutput;
    return NULL;
}

//------------------------------------------------------------------------------
// Media types
//

BOOL CVcVideoDecoder::ParseInputType(const CMediaType *mt, DWORD *pdwEncoding, BOOL *pfFrames,
    LONG *plWidth, LONG *plHeight, REFERENCE_TIME *ptAvg)
{
    const BITMAPINFOHEADER *bmi = NULL;
    REFERENCE_TIME tAvg = 0;
    DWORD fcc, i;
    BOOL fFound = FALSE;

    if (*mt->Type() != MEDIATYPE_Video) return FALSE;

    if (*mt->Subtype() == s_MEDIASUBTYPE_MPEG1Payload ||
        *mt->Subtype() == s_MEDIASUBTYPE_MPEG2_VIDEO) {
        // MPEG-1 and MPEG-2 both go to the MPEG-2 decoder; PES chunks
        *pdwEncoding = MMAL_ENCODING_MP2V;
        *pfFrames = FALSE;
        fFound = TRUE;
    } else if (IsFourccGuid(*mt->Subtype(), &fcc)) {
        for (i = 0; i < sizeof(s_fourccTypes) / sizeof(s_fourccTypes[0]); i++) {
            if (s_fourccTypes[i].fcc == fcc) {
                *pdwEncoding = s_fourccTypes[i].dwEncoding;
                *pfFrames = s_fourccTypes[i].fFrames;
                fFound = TRUE;
                break;
            }
        }
    }
    if (!fFound) return FALSE;

    if ((*mt->FormatType() == FORMAT_VideoInfo || *mt->FormatType() == FORMAT_MPEGVideo) &&
        mt->FormatLength() >= sizeof(VIDEOINFOHEADER)) {
        const VIDEOINFOHEADER *v = (const VIDEOINFOHEADER *)mt->Format();
        bmi = &v->bmiHeader;
        tAvg = v->AvgTimePerFrame;
    } else if ((*mt->FormatType() == FORMAT_VideoInfo2 ||
        *mt->FormatType() == s_FORMAT_MPEG2Video) &&
        mt->FormatLength() >= sizeof(VIDEOINFOHEADER2)) {
        const VIDEOINFOHEADER2 *v = (const VIDEOINFOHEADER2 *)mt->Format();
        bmi = &v->bmiHeader;
        tAvg = v->AvgTimePerFrame;
    }
    if (bmi == NULL) return FALSE;
    *plWidth = bmi->biWidth;
    *plHeight = (bmi->biHeight < 0) ? -bmi->biHeight : bmi->biHeight;
    // The MP4 demux states 1 s; believe 10-200 ms only
    *ptAvg = (tAvg >= 100000 && tAvg <= 2000000) ? tAvg : 0;
    return TRUE;
}

HRESULT CVcVideoDecoder::CheckInputType(const CMediaType *mtIn)
{
    DWORD dwEncoding;
    BOOL fFrames;
    LONG w, h;
    REFERENCE_TIME tAvg;

    if (!ParseInputType(mtIn, &dwEncoding, &fFrames, &w, &h, &tAvg))
        return VFW_E_TYPE_NOT_ACCEPTED;
    if (w < 16 || h < 16 || w > MAX_DECODE_WIDTH || h > MAX_DECODE_HEIGHT) {
        DsLog("vcvdec: %dx%d is outside the decoder's range, refused", w, h);
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    if (!CodecAllowed(dwEncoding)) {
        DsLog("vcvdec: codec not enabled in the firmware, refused");
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CVcVideoDecoder::CheckTransform(const CMediaType *mtIn, const CMediaType *mtOut)
{
    const BITMAPINFOHEADER *bmi = NULL;
    DWORD fcc;

    (void)mtIn;
    if (*mtOut->Type() != MEDIATYPE_Video) return VFW_E_TYPE_NOT_ACCEPTED;
    if (*mtOut->Subtype() == MEDIASUBTYPE_VC4_FRAME) {
        if (*mtOut->FormatType() == FORMAT_VideoInfo2 &&
            mtOut->FormatLength() >= sizeof(VIDEOINFOHEADER2)) {
            bmi = &((const VIDEOINFOHEADER2 *)mtOut->Format())->bmiHeader;
        } else if (*mtOut->FormatType() == FORMAT_VideoInfo &&
            mtOut->FormatLength() >= sizeof(VIDEOINFOHEADER)) {
            bmi = &((const VIDEOINFOHEADER *)mtOut->Format())->bmiHeader;
        } else {
            return VFW_E_TYPE_NOT_ACCEPTED;
        }
        if (bmi->biWidth <= 0 || bmi->biHeight == 0) return VFW_E_TYPE_NOT_ACCEPTED;
        return S_OK;
    }
    if (!IsFourccGuid(*mtOut->Subtype(), &fcc) ||
        (fcc != VC_FCC('Y', 'V', '1', '2') && fcc != VC_FCC('I', '4', '2', '0'))) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    if (*mtOut->FormatType() == FORMAT_VideoInfo &&
        mtOut->FormatLength() >= sizeof(VIDEOINFOHEADER)) {
        bmi = &((const VIDEOINFOHEADER *)mtOut->Format())->bmiHeader;
    } else if (*mtOut->FormatType() == FORMAT_VideoInfo2 &&
        mtOut->FormatLength() >= sizeof(VIDEOINFOHEADER2)) {
        bmi = &((const VIDEOINFOHEADER2 *)mtOut->Format())->bmiHeader;
    }
    if (bmi == NULL) return VFW_E_TYPE_NOT_ACCEPTED;
    // A renderer may ask for a wider stride, not for a smaller picture
    if (bmi->biWidth < m_lWidth) return VFW_E_TYPE_NOT_ACCEPTED;
    return S_OK;
}

HRESULT CVcVideoDecoder::GetMediaType(int iPosition, CMediaType *pmt)
{
    BITMAPINFOHEADER *bmi;
    DWORD fcc, cbImage;
    BOOL fVih2;

    if (!m_pInput->IsConnected()) return E_UNEXPECTED;
    if (iPosition < 0) return E_INVALIDARG;
    if (iPosition > 4) return VFW_S_NO_MORE_ITEMS;

    // 0: zero-copy VC4_FRAME (for vcvrend.dll)
    if (iPosition == 0) {
        // VIDEOINFOHEADER2: the picture aspect tells vcvrend the display
        // shape at connection, so the player lays out the right size from
        // the start (the frames carry the pixel aspect as well)
        VIDEOINFOHEADER2 *v = (VIDEOINFOHEADER2 *)pmt->AllocFormatBuffer(sizeof(VIDEOINFOHEADER2));
        if (v == NULL) return E_OUTOFMEMORY;
        memset(v, 0, sizeof(*v));
        v->AvgTimePerFrame = m_tAvgIn ? m_tAvgIn : DEFAULT_FRAME_TIME;
        {
            __int64 x = (__int64)m_lWidth * m_lParNum, y = (__int64)m_lHeight * m_lParDen;
            LONG g = Gcd((LONG)x, (LONG)y);
            v->dwPictAspectRatioX = (DWORD)(x / g);
            v->dwPictAspectRatioY = (DWORD)(y / g);
        }
        bmi = &v->bmiHeader;
        bmi->biSize = sizeof(BITMAPINFOHEADER);
        bmi->biWidth = m_lWidth;
        bmi->biHeight = m_lHeight;
        bmi->biPlanes = 1;
        bmi->biBitCount = 12;
        bmi->biCompression = VC_FCC('I', '4', '2', '0');
        bmi->biSizeImage = VC4_DUMMY_BUF_SIZE;
        pmt->SetType(&MEDIATYPE_Video);
        pmt->SetSubtype(&MEDIASUBTYPE_VC4_FRAME);
        pmt->SetFormatType(&FORMAT_VideoInfo2);
        pmt->SetTemporalCompression(FALSE);
        pmt->SetSampleSize(VC4_DUMMY_BUF_SIZE);
        return S_OK;
    }

    // 1 YV12/VIH, 2 I420/VIH, 3 YV12/VIH2, 4 I420/VIH2 (CPU-copy fallback)
    iPosition--;
    fcc = (iPosition & 1) ? VC_FCC('I', '4', '2', '0') : VC_FCC('Y', 'V', '1', '2');
    fVih2 = (iPosition >= 2);
    cbImage = (DWORD)(m_lWidth * m_lHeight * 3 / 2);

    pmt->SetType(&MEDIATYPE_Video);
    {
        FOURCCMap sub(fcc);
        pmt->SetSubtype(&sub);
    }
    pmt->SetTemporalCompression(FALSE);
    pmt->SetSampleSize(cbImage);
    if (fVih2) {
        VIDEOINFOHEADER2 *v = (VIDEOINFOHEADER2 *)pmt->AllocFormatBuffer(sizeof(VIDEOINFOHEADER2));
        if (v == NULL) return E_OUTOFMEMORY;
        memset(v, 0, sizeof(*v));
        v->AvgTimePerFrame = m_tAvgIn ? m_tAvgIn : DEFAULT_FRAME_TIME;
        // Display aspect = coded size x pixel aspect (known at connection
        // for DVD; for H.264 from MP4 only once the first sample is seen)
        {
            __int64 x = (__int64)m_lWidth * m_lParNum, y = (__int64)m_lHeight * m_lParDen;
            LONG g = Gcd((LONG)x, (LONG)y);
            v->dwPictAspectRatioX = (DWORD)(x / g);
            v->dwPictAspectRatioY = (DWORD)(y / g);
        }
        bmi = &v->bmiHeader;
        pmt->SetFormatType(&FORMAT_VideoInfo2);
    } else {
        VIDEOINFOHEADER *v = (VIDEOINFOHEADER *)pmt->AllocFormatBuffer(sizeof(VIDEOINFOHEADER));
        if (v == NULL) return E_OUTOFMEMORY;
        memset(v, 0, sizeof(*v));
        v->AvgTimePerFrame = m_tAvgIn ? m_tAvgIn : DEFAULT_FRAME_TIME;
        bmi = &v->bmiHeader;
        pmt->SetFormatType(&FORMAT_VideoInfo);
    }
    bmi->biSize = sizeof(BITMAPINFOHEADER);
    bmi->biWidth = m_lWidth;
    bmi->biHeight = m_lHeight;
    bmi->biPlanes = 1;
    bmi->biBitCount = 12;
    bmi->biCompression = fcc;
    bmi->biSizeImage = cbImage;
    return S_OK;
}

void CVcVideoDecoder::SetOutputLayout(const CMediaType *pmt)
{
    const BITMAPINFOHEADER *bmi = NULL;
    DWORD fcc = 0;

    if (*pmt->Subtype() == MEDIASUBTYPE_VC4_FRAME) {
        if (!m_fZeroCopy || m_lOutWidth != m_lWidth || m_lOutHeight != m_lHeight) {
            m_fZeroCopy = TRUE;
            m_lOutStride = m_lWidth;
            m_lOutWidth = m_lWidth;
            m_lOutHeight = m_lHeight;
            DsLog("vcvdec: output VC4 zero-copy, %dx%d", m_lOutWidth, m_lOutHeight);
        }
        return;
    }

    if (*pmt->FormatType() == FORMAT_VideoInfo && pmt->FormatLength() >= sizeof(VIDEOINFOHEADER))
        bmi = &((const VIDEOINFOHEADER *)pmt->Format())->bmiHeader;
    else if (*pmt->FormatType() == FORMAT_VideoInfo2 &&
        pmt->FormatLength() >= sizeof(VIDEOINFOHEADER2))
        bmi = &((const VIDEOINFOHEADER2 *)pmt->Format())->bmiHeader;
    if (bmi == NULL) return;
    IsFourccGuid(*pmt->Subtype(), &fcc);
    // Connection attempts set types back and forth: log changes only
    if (!m_fZeroCopy && m_fYV12 == (fcc != VC_FCC('I', '4', '2', '0')) &&
        m_lOutStride == bmi->biWidth &&
        m_lOutHeight == ((bmi->biHeight < 0) ? -bmi->biHeight : bmi->biHeight)) {
        return;
    }
    m_fZeroCopy = FALSE;
    m_fYV12 = (fcc != VC_FCC('I', '4', '2', '0'));
    m_lOutStride = bmi->biWidth;
    m_lOutWidth = min(m_lWidth, bmi->biWidth);
    m_lOutHeight = (bmi->biHeight < 0) ? -bmi->biHeight : bmi->biHeight;
    DsLog("vcvdec: output %s, stride %d, %dx%d", m_fYV12 ? "YV12" : "I420", m_lOutStride,
        m_lOutWidth, m_lOutHeight);
}

HRESULT CVcVideoDecoder::SetMediaType(PIN_DIRECTION dir, const CMediaType *pmt)
{
    char sub[64];

    if (dir == PINDIR_INPUT) {
        if (!ParseInputType(pmt, &m_dwEncoding, &m_fFrames, &m_lWidth, &m_lHeight, &m_tAvgIn))
            return VFW_E_TYPE_NOT_ACCEPTED;
        m_cbConfig = 0;
        m_fConfigCaptured = FALSE;
        // MPEG-1/2: the sequence header is in the format block. MPEG1VIDEOINFO
        // (MPEG-I splitter): VIDEOINFOHEADER, dwStartTimeCode, cbSequenceHeader,
        // bSequenceHeader[]. MPEG2VIDEOINFO (MPEG-2 demux): VIDEOINFOHEADER2,
        // dwStartTimeCode, cbSequenceHeader, dwProfile, dwLevel, dwFlags,
        // dwSequenceHeader[].
        {
            DWORD cbHdr = 0, cbSkip = 0;
            if (*pmt->FormatType() == FORMAT_MPEGVideo) {
                cbHdr = sizeof(VIDEOINFOHEADER);
                cbSkip = 8;
            } else if (*pmt->FormatType() == s_FORMAT_MPEG2Video) {
                cbHdr = sizeof(VIDEOINFOHEADER2);
                cbSkip = 20;
            }
            if (cbHdr != 0 && pmt->FormatLength() >= cbHdr + cbSkip) {
                const DWORD *d = (const DWORD *)(pmt->Format() + cbHdr);
                DWORD cbSeq = d[1];
                if (cbSeq >= 4 && cbSeq <= MAX_CONFIG_BYTES &&
                    cbSeq <= pmt->FormatLength() - cbHdr - cbSkip) {
                    const BYTE *pSeq = pmt->Format() + cbHdr + cbSkip;
                    if (pSeq[0] == 0 && pSeq[1] == 0 && pSeq[2] == 1 && pSeq[3] == 0xB3) {
                        memcpy(m_config, pSeq, cbSeq);
                        m_cbConfig = cbSeq;
                        m_fConfigCaptured = TRUE;
                    }
                }
            }
        }
        DsGuidText(*pmt->Subtype(), sub, sizeof(sub));
        DsLog("vcvdec: input %s %dx%d, %s, frame %u us, sequence header %u bytes", sub, m_lWidth,
            m_lHeight, m_fFrames ? "whole frames" : "stream chunks", (DWORD)(m_tAvgIn / 10),
            m_cbConfig);

        // Pixel aspect: the container's picture aspect, then the sequence
        // header in the format block (a stream header found in the samples
        // later wins over both)
        m_lParNum = m_lParDen = 1;
        m_iParSource = PAR_NONE;
        m_nParScanned = 0;
        ParFromContainer(pmt);
        if (m_cbConfig > 0) ParFromStream(m_config, m_cbConfig);
        // Codec data in the format block (stream sources: SPS/PPS from an
        // RTSP SDP, ASF/AVI extradata)
        ParFromFormatBlock(pmt);
        // H.264 / MPEG-4 from CE's MP4 demux: nothing in the format block,
        // the SPS only in the first sample. Read the MP4 header so the
        // display size is known now, before the player lays the video out
        // ('pasp' there also wins over an SPS: what players honour).
        if (m_iParSource < PAR_FILE &&
            (m_dwEncoding == MMAL_ENCODING_H264 || m_dwEncoding == MMAL_ENCODING_MP4V)) {
            ParFromFile();
        }
    } else {
        SetOutputLayout(pmt);
    }
    return CTransformFilter::SetMediaType(dir, pmt);
}

HRESULT CVcVideoDecoder::DecideBufferSize(IMemAllocator *pAlloc, ALLOCATOR_PROPERTIES *pProp)
{
    ALLOCATOR_PROPERTIES actual;
    HRESULT hr;

    if (m_fZeroCopy) {
        if (pProp->cBuffers < (LONG)VCDEC_MAX_OUT) pProp->cBuffers = VCDEC_MAX_OUT;
        if (pProp->cbBuffer < (LONG)VC4_DUMMY_BUF_SIZE) pProp->cbBuffer = VC4_DUMMY_BUF_SIZE;
        if (pProp->cbAlign <= 0) pProp->cbAlign = 1;
        hr = pAlloc->SetProperties(pProp, &actual);
        if (FAILED(hr)) return hr;
        if (actual.cbBuffer < pProp->cbBuffer) return E_FAIL;
        return S_OK;
    }
    if (pProp->cBuffers < 2) pProp->cBuffers = 2;
    if (pProp->cbBuffer < (LONG)m_pOutput->CurrentMediaType().GetSampleSize())
        pProp->cbBuffer = (LONG)m_pOutput->CurrentMediaType().GetSampleSize();
    if (pProp->cbBuffer <= 0) pProp->cbBuffer = m_lWidth * m_lHeight * 3 / 2;
    if (pProp->cbAlign <= 0) pProp->cbAlign = 1;
    hr = pAlloc->SetProperties(pProp, &actual);
    if (FAILED(hr)) return hr;
    if (actual.cbBuffer < pProp->cbBuffer) return E_FAIL;
    return S_OK;
}

//------------------------------------------------------------------------------
// Pixel aspect ratio
//

static LONG Gcd(LONG a, LONG b)
{
    while (b != 0) {
        LONG t = a % b;
        a = b;
        b = t;
    }
    return a;
}

void CVcVideoDecoder::SetPar(LONG lNum, LONG lDen, int iSource, const char *pszWhat)
{
    LONG g;

    if (lNum <= 0 || lDen <= 0 || iSource < m_iParSource) return;
    g = Gcd(lNum, lDen);
    lNum /= g;
    lDen /= g;
    // Nonsense ratios (a broken header) are ignored
    if (lNum > 8 * lDen || lDen > 8 * lNum) return;
    if (lNum != m_lParNum || lDen != m_lParDen || m_iParSource == PAR_NONE) {
        DsLog("vcvdec: pixel aspect %d:%d from %s (display %dx%d)", lNum, lDen, pszWhat,
            (LONG)(((__int64)m_lWidth * lNum + lDen / 2) / lDen), m_lHeight);
    }
    m_lParNum = lNum;
    m_lParDen = lDen;
    m_iParSource = iSource;
}

// VIDEOINFOHEADER2 / MPEG2VIDEOINFO picture (display) aspect. CE 7's MP4
// demux writes 1:1 there, which no real picture has: ignored, as is a
// display aspect equal to the coded size (square pixels anyway).
void CVcVideoDecoder::ParFromContainer(const CMediaType *pmt)
{
    const VIDEOINFOHEADER2 *v;
    DWORD x, y;

    if ((*pmt->FormatType() != FORMAT_VideoInfo2 && *pmt->FormatType() != s_FORMAT_MPEG2Video) ||
        pmt->FormatLength() < sizeof(VIDEOINFOHEADER2) || m_lWidth <= 0 || m_lHeight <= 0) {
        return;
    }
    v = (const VIDEOINFOHEADER2 *)pmt->Format();
    x = v->dwPictAspectRatioX;
    y = v->dwPictAspectRatioY;
    if (x == 0 || y == 0 || x == y) return;
    if ((__int64)x * m_lHeight == (__int64)y * m_lWidth) return;
    // PAR = DAR / (width / height) = (x * height) / (y * width)
    SetPar((LONG)(x * (DWORD)m_lHeight), (LONG)(y * (DWORD)m_lWidth), PAR_CONTAINER,
        "the container's picture aspect");
}

// Codec data carried in the format block: MPEG1VIDEOINFO / MPEG2VIDEOINFO
// sequence header bytes, or the extra bytes after a VIDEOINFOHEADER(2).
// H.264 in any of its three forms (Annex B, avcC, 2-byte length-prefixed);
// MPEG-4 Part 2 VOL and VC-1 sequence headers with start codes. MPEG-1/2
// sequence headers are already taken from m_config.
void CVcVideoDecoder::ParFromFormatBlock(const CMediaType *pmt)
{
    const BYTE *p = NULL;
    DWORD cb = 0, cbFmt = pmt->FormatLength();
    LONG lNum, lDen;
    char what[96];
    BOOL fOk;

    if (m_dwEncoding == MMAL_ENCODING_MP2V || pmt->Format() == NULL) return;
    if (*pmt->FormatType() == s_FORMAT_MPEG2Video && cbFmt >= sizeof(VIDEOINFOHEADER2) + 20) {
        // VIDEOINFOHEADER2, dwStartTimeCode, cbSequenceHeader, dwProfile,
        // dwLevel, dwFlags, dwSequenceHeader[]
        cb = *(const DWORD *)(pmt->Format() + sizeof(VIDEOINFOHEADER2) + 4);
        p = pmt->Format() + sizeof(VIDEOINFOHEADER2) + 20;
        if (cb > cbFmt - sizeof(VIDEOINFOHEADER2) - 20) cb = 0;
    } else if (*pmt->FormatType() == FORMAT_MPEGVideo && cbFmt >= sizeof(VIDEOINFOHEADER) + 8) {
        // VIDEOINFOHEADER, dwStartTimeCode, cbSequenceHeader, bSequenceHeader[]
        cb = *(const DWORD *)(pmt->Format() + sizeof(VIDEOINFOHEADER) + 4);
        p = pmt->Format() + sizeof(VIDEOINFOHEADER) + 8;
        if (cb > cbFmt - sizeof(VIDEOINFOHEADER) - 8) cb = 0;
    } else if (*pmt->FormatType() == FORMAT_VideoInfo2 && cbFmt > sizeof(VIDEOINFOHEADER2)) {
        p = pmt->Format() + sizeof(VIDEOINFOHEADER2);
        cb = cbFmt - sizeof(VIDEOINFOHEADER2);
    } else if (*pmt->FormatType() == FORMAT_VideoInfo && cbFmt > sizeof(VIDEOINFOHEADER)) {
        p = pmt->Format() + sizeof(VIDEOINFOHEADER);
        cb = cbFmt - sizeof(VIDEOINFOHEADER);
    }
    if (p == NULL || cb < 4) return;

    if (m_dwEncoding == MMAL_ENCODING_H264) {
        fOk = VidH264ConfigAspect(p, cb, &lNum, &lDen, what, sizeof(what));
    } else {
        fOk = VidParseAspect(m_dwEncoding, p, cb, &lNum, &lDen, what, sizeof(what));
    }
    if (fOk) {
        if (strlen(what) + 16 < sizeof(what)) strcat(what, " (format block)");
        SetPar(lNum, lDen, PAR_STREAM, what);
    }
}

// The file the graph plays (its source filter's IFileSourceFilter), if it
// is an MP4/MOV: its first video track's 'pasp', avcC SPS or 'tkhd'
void CVcVideoDecoder::ParFromFile()
{
    IEnumFilters *pEnum = NULL;
    IBaseFilter *pFilter = NULL;
    IFileSourceFilter *pSource = NULL;
    LPOLESTR pszFile = NULL;
    AM_MEDIA_TYPE mt;
    LONG lNum, lDen;
    char what[96];

    if (m_pGraph == NULL || FAILED(m_pGraph->EnumFilters(&pEnum)) || pEnum == NULL) return;
    while (pSource == NULL && pEnum->Next(1, &pFilter, NULL) == S_OK) {
        pFilter->QueryInterface(IID_IFileSourceFilter, (void **)&pSource);
        pFilter->Release();
    }
    pEnum->Release();
    if (pSource == NULL) return;

    memset(&mt, 0, sizeof(mt));
    if (SUCCEEDED(pSource->GetCurFile(&pszFile, &mt)) && pszFile != NULL) {
        if (VidMp4Aspect(pszFile, &lNum, &lDen, what, sizeof(what))) {
            SetPar(lNum, lDen, PAR_FILE, what);
        }
        CoTaskMemFree(pszFile);
    }
    if (mt.pbFormat != NULL) CoTaskMemFree(mt.pbFormat);
    if (mt.pUnk != NULL) mt.pUnk->Release();
    pSource->Release();
}

// A sequence-level header in the data (H.264 SPS VUI, MPEG-2 sequence
// header, MPEG-4 VOL, VC-1 sequence header): wins over the container
void CVcVideoDecoder::ParFromStream(const BYTE *p, DWORD cb)
{
    LONG lNum, lDen;
    char what[96];

    if (VidParseAspect(m_dwEncoding, p, cb, &lNum, &lDen, what, sizeof(what))) {
        SetPar(lNum, lDen, PAR_STREAM, what);
    }
}

//------------------------------------------------------------------------------
// Codec configuration (resent after a flush)
//

// H.264: everything before the first slice NAL (SPS, PPS, SEI...);
// MPEG-4 Part 2: everything before the first VOP. Kept only if it holds an
// SPS / a VOL.
void CVcVideoDecoder::CaptureConfig(const BYTE *p, DWORD cb)
{
    DWORD i, end = 0;
    BOOL fHasParams = FALSE;

    m_fConfigCaptured = TRUE;
    for (i = 0; i + 4 <= cb; i++) {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) continue;
        if (m_dwEncoding == MMAL_ENCODING_H264) {
            BYTE type = p[i + 3] & 0x1F;
            if (type == 7) fHasParams = TRUE;
            if (type == 1 || type == 5) {
                end = (i > 0 && p[i - 1] == 0) ? i - 1 : i;
                break;
            }
        } else if (m_dwEncoding == MMAL_ENCODING_MP4V) {
            if (p[i + 3] >= 0x20 && p[i + 3] <= 0x2F) fHasParams = TRUE;
            if (p[i + 3] == 0xB6) {
                end = i;
                break;
            }
        } else {
            return;
        }
    }
    if (fHasParams && end > 0 && end <= MAX_CONFIG_BYTES) {
        memcpy(m_config, p, end);
        m_cbConfig = end;
        DsLog("vcvdec: codec configuration %u bytes kept for seeking", end);
    }
}

BOOL CVcVideoDecoder::StartsWithConfig(const BYTE *p, DWORD cb)
{
    DWORD n = min(m_cbConfig, 6);

    return cb >= n && memcmp(p, m_config, n) == 0;
}

//------------------------------------------------------------------------------
// Streaming
//

HRESULT CVcVideoDecoder::StartStreaming()
{
    HRESULT hr;

    ResetEvent(m_hAbort);
    ResetEvent(m_hQuit);
    m_fFlushing = FALSE;
    m_fEosPending = FALSE;
    m_fErrorSignalled = FALSE;
    m_fDiscontinuity = TRUE;
    m_fHaveLastOut = FALSE;
    m_tFrame = m_tAvgIn ? m_tAvgIn : DEFAULT_FRAME_TIME;
    m_fNeedConfig = FALSE;
    m_nReceived = m_nDelivered = m_nDeliverFail = 0;

    hr = m_dec.Open(m_dwEncoding, (DWORD)m_lWidth, (DWORD)m_lHeight, 0);
    if (FAILED(hr)) return hr;
    m_tLastActivity = GetTickCount();
    m_hThread = CreateThread(NULL, 0, OutputThread, this, 0, NULL);
    if (m_hThread == NULL) {
        m_dec.Close();
        return E_OUTOFMEMORY;
    }
    return CTransformFilter::StartStreaming();
}

HRESULT CVcVideoDecoder::StopStreaming()
{
    SetEvent(m_hAbort);
    SetEvent(m_hQuit);
    if (m_hThread != NULL) {
        WaitForSingleObject(m_hThread, INFINITE);
        CloseHandle(m_hThread);
        m_hThread = NULL;
    }
    m_dec.Close();
    DsLog("vcvdec: stopped: %u samples in, %u frames out (%u delivery failures), %u format "
        "changes", m_nReceived, m_nDelivered, m_nDeliverFail, m_dec.FormatChanges());
    return CTransformFilter::StopStreaming();
}

STDMETHODIMP CVcVideoDecoder::Stop()
{
    // Free a Receive blocked in the decoder before the base class waits for
    // the receive lock
    SetEvent(m_hAbort);
    return CTransformFilter::Stop();
}

HRESULT CVcVideoDecoder::Receive(IMediaSample *pSample)
{
    BYTE *p = NULL;
    LONG cb;
    REFERENCE_TIME tStart = 0, tStop = 0;
    LONGLONG pts = MMAL_TIME_UNKNOWN;
    HRESULT hr;

    // CTransformInputPin holds m_csReceive and has checked the streaming state
    if (!m_dec.IsOpen() || m_fFlushing) return S_FALSE;
    if (FAILED(pSample->GetPointer(&p)) || p == NULL) return S_OK;
    cb = pSample->GetActualDataLength();
    if (cb <= 0) return S_OK;
    hr = pSample->GetTime(&tStart, &tStop);
    if (hr == S_OK || hr == VFW_S_NO_STOP_TIME) pts = tStart / 10;

    if (!m_fConfigCaptured) CaptureConfig(p, (DWORD)cb);
    // Look for the pixel aspect in the stream header (H.264 from MP4: the
    // SPS is only in the first sample) until a stream header gave one
    if (m_iParSource < PAR_STREAM && m_nParScanned < PAR_SCAN_SAMPLES) {
        // (a value from the file header is not overridden)
        m_nParScanned++;
        ParFromStream(p, (DWORD)cb);
    }
    if (m_fNeedConfig) {
        m_fNeedConfig = FALSE;
        if (m_cbConfig > 0 && !StartsWithConfig(p, (DWORD)cb)) {
            hr = m_dec.Send(m_config, m_cbConfig, MMAL_TIME_UNKNOWN, FALSE, FALSE, m_hAbort);
            if (hr != S_OK) return S_FALSE;
        }
    }
    m_nReceived++;
    if (m_fFrames) {
        hr = m_dec.Send(p, (DWORD)cb, pts, TRUE, pSample->IsSyncPoint() == S_OK, m_hAbort);
    } else {
        // MPEG program stream chunks: packed into whole input buffers
        hr = m_dec.SendChunk(p, (DWORD)cb, pts, pSample->IsSyncPoint() == S_OK, m_hAbort);
    }
    return (hr == S_OK) ? S_OK : S_FALSE;
}

HRESULT CVcVideoDecoder::EndOfStream()
{
    // The output thread passes EndOfStream on once the decoder has drained;
    // with nothing sent to the decoder there is nothing to wait for (e.g. the
    // MP4 demux gives up at once when one of its streams has no decoder)
    if (m_nReceived == 0) {
        DsLog("vcvdec: end of stream before any input");
        return CTransformFilter::EndOfStream();
    }
    if (m_dec.IsOpen() && !m_fFlushing) {
        m_dec.SendEos(m_hAbort);
        m_tLastActivity = GetTickCount();
        m_fEosPending = TRUE;
        SetEvent(m_dec.Event());
        return S_OK;
    }
    return CTransformFilter::EndOfStream();
}

HRESULT CVcVideoDecoder::BeginFlush()
{
    m_fFlushing = TRUE;
    SetEvent(m_hAbort);         // a Receive blocked in the decoder returns
    m_fEosPending = FALSE;
    return CTransformFilter::BeginFlush();
}

HRESULT CVcVideoDecoder::EndFlush()
{
    {
        CAutoLock lock(&m_csReceive);
        InterlockedIncrement(&m_lGen);
        m_dec.Flush();
        m_fNeedConfig = TRUE;
        m_fHaveLastOut = FALSE;
        m_fDiscontinuity = TRUE;
        m_fEosPending = FALSE;
        ResetEvent(m_hAbort);
        m_fFlushing = FALSE;
    }
    return CTransformFilter::EndFlush();
}

//------------------------------------------------------------------------------
// Output thread
//

DWORD WINAPI CVcVideoDecoder::OutputThread(LPVOID pv)
{
    ((CVcVideoDecoder *)pv)->OutputLoop();
    return 0;
}

void CVcVideoDecoder::OutputLoop()
{
    HANDLE h[2];
    VCDEC_FRAME f;

    h[0] = m_hQuit;
    h[1] = m_dec.Event();
    for (;;) {
        if (WaitForMultipleObjects(2, h, FALSE, OUT_THREAD_POLL_MS) == WAIT_OBJECT_0) break;
        if (m_fFlushing) continue;
        m_dec.Service();
        while (!m_fFlushing && WaitForSingleObject(m_hQuit, 0) != WAIT_OBJECT_0 &&
            m_dec.TakeFrame(&f)) {
            DeliverFrame(&f);
            m_tLastActivity = GetTickCount();
        }
        if (m_fEosPending && !m_fFlushing &&
            (m_dec.EosReceived() || GetTickCount() - m_tLastActivity >= EOS_TIMEOUT_MS)) {
            m_fEosPending = FALSE;
            DsLog("vcvdec: end of stream after %u frames%s", m_nDelivered,
                m_dec.EosReceived() ? "" : " (decoder silent, timed out)");
            m_pOutput->DeliverEndOfStream();
        }
        if (m_dec.ErrorReported() && !m_fErrorSignalled) {
            m_fErrorSignalled = TRUE;
            NotifyEvent(EC_ERRORABORT, E_FAIL, 0);
        }
    }
}

void CVcVideoDecoder::DeliverFrame(const VCDEC_FRAME *pf)
{
    IMediaSample *pOut = NULL;
    AM_MEDIA_TYPE *pmt = NULL;
    BYTE *pDst = NULL;
    LONG gen = m_lGen, y, w, h, cw, ch;
    DWORD pitch = m_dec.Pitch(), fmtH = m_dec.Height();
    const MMAL_RECT_T &crop = m_dec.Crop();
    const BYTE *pSrcY, *pSrcU, *pSrcV;
    BYTE *pDstY, *pDstU, *pDstV;
    REFERENCE_TIME tStart, tStop;
    HRESULT hr;

    hr = m_pOutput->GetDeliveryBuffer(&pOut, NULL, NULL, 0);
    if (FAILED(hr) || pOut == NULL) {
        m_dec.ReturnFrameGen(pf->index, pf->poolGen);
        m_nDeliverFail++;
        return;
    }

    // Times: the decoder's pts (us), or one frame after the previous one
    if (pf->pts != MMAL_TIME_UNKNOWN) {
        tStart = pf->pts * 10;
        if (m_fHaveLastOut && tStart > m_tLastOut && tStart - m_tLastOut <= 2000000 && !m_tAvgIn)
            m_tFrame = (m_tFrame * 7 + (tStart - m_tLastOut)) / 8;
    } else {
        tStart = m_fHaveLastOut ? m_tLastOut + m_tFrame : 0;
    }
    tStop = tStart + m_tFrame;
    m_tLastOut = tStart;
    m_fHaveLastOut = TRUE;

    if (m_fZeroCopy) {
        VC4_FRAME_INFO fi;
        DWORD ySize = pitch * fmtH;
        const MMAL_RATIONAL_T &par = m_dec.Par();

        if (gen != m_lGen || m_fFlushing) {
            pOut->Release();
            m_dec.ReturnFrameGen(pf->index, pf->poolGen);
            return;
        }
        fi.dwBusY = pf->busAddr;
        fi.dwBusU = pf->busAddr + ySize;
        fi.dwBusV = fi.dwBusU + ySize / 4;
        fi.dwWidth = m_dec.Width();
        fi.dwHeight = fmtH;
        fi.dwPitch = pitch;
        fi.rcCrop.left = crop.x;
        fi.rcCrop.top = crop.y;
        fi.rcCrop.right = crop.x + crop.width;
        fi.rcCrop.bottom = crop.y + crop.height;
        // The decoder's own value is 1:1 for everything seen so far; use it
        // only when neither the stream nor the container stated one
        if (m_iParSource != PAR_NONE) {
            fi.dwParNum = (DWORD)m_lParNum;
            fi.dwParDen = (DWORD)m_lParDen;
        } else {
            fi.dwParNum = (DWORD)par.num;
            fi.dwParDen = (DWORD)par.den;
        }

        // From here pOut owns the MMAL buffer; CVcAllocator::ReleaseBuffer
        // returns it to m_dec when the sample's final Release() runs.
        ((CVcMediaSample *)pOut)->AttachFrame(&fi, pf->index, pf->poolGen);
        pOut->SetTime(&tStart, &tStop);
        pOut->SetSyncPoint(TRUE);
        pOut->SetDiscontinuity(m_fDiscontinuity);
        pOut->SetPreroll(FALSE);
        pOut->SetActualDataLength(sizeof(VC4_FRAME_INFO));
        m_fDiscontinuity = FALSE;

        hr = m_pOutput->Deliver(pOut);
        pOut->Release();
        if (hr == S_OK) m_nDelivered++;
        else m_nDeliverFail++;
        return;
    }

    // The renderer may change the type (e.g. a DirectDraw surface stride)
    if (pOut->GetMediaType(&pmt) == S_OK && pmt != NULL) {
        CMediaType mt(*pmt);
        m_pOutput->SetMediaType(&mt);
        DeleteMediaType(pmt);
    }
    if (FAILED(pOut->GetPointer(&pDst)) || pDst == NULL || m_lOutStride <= 0) {
        pOut->Release();
        m_dec.ReturnFrameGen(pf->index, pf->poolGen);
        m_nDeliverFail++;
        return;
    }

    // Copy the crop rectangle of the I420 frame (pitch x height planes)
    w = min(m_lOutWidth, crop.width);
    h = min(m_lOutHeight, crop.height);
    pSrcY = pf->pData + crop.y * pitch + crop.x;
    pSrcU = pf->pData + pitch * fmtH + (crop.y / 2) * (pitch / 2) + crop.x / 2;
    pSrcV = pf->pData + pitch * fmtH + (pitch / 2) * (fmtH / 2) + (crop.y / 2) * (pitch / 2) +
        crop.x / 2;
    pDstY = pDst;
    if (m_fYV12) {
        pDstV = pDst + m_lOutStride * m_lOutHeight;
        pDstU = pDstV + (m_lOutStride / 2) * (m_lOutHeight / 2);
    } else {
        pDstU = pDst + m_lOutStride * m_lOutHeight;
        pDstV = pDstU + (m_lOutStride / 2) * (m_lOutHeight / 2);
    }
    for (y = 0; y < h; y++) memcpy(pDstY + y * m_lOutStride, pSrcY + y * pitch, w);
    cw = w / 2;
    ch = h / 2;
    for (y = 0; y < ch; y++) {
        memcpy(pDstU + y * (m_lOutStride / 2), pSrcU + y * (pitch / 2), cw);
        memcpy(pDstV + y * (m_lOutStride / 2), pSrcV + y * (pitch / 2), cw);
    }
    m_dec.ReturnFrameGen(pf->index, pf->poolGen);

    pOut->SetTime(&tStart, &tStop);
    pOut->SetSyncPoint(TRUE);
    pOut->SetDiscontinuity(m_fDiscontinuity);
    pOut->SetPreroll(FALSE);
    pOut->SetActualDataLength(m_lOutStride * m_lOutHeight * 3 / 2);
    m_fDiscontinuity = FALSE;

    if (gen != m_lGen || m_fFlushing) {
        pOut->Release();        // flushed meanwhile
        return;
    }
    hr = m_pOutput->Deliver(pOut);
    pOut->Release();
    if (hr == S_OK) m_nDelivered++;
    else m_nDeliverFail++;
}

//------------------------------------------------------------------------------
// Class factory templates (..\dllentry.cpp)
//

CFactoryTemplate g_Templates[] = {
    { L"CEonPi VideoCore Video Decoder", &CLSID_CeonpiVcVideoDecoder,
      CVcVideoDecoder::CreateInstance, NULL, NULL },
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
