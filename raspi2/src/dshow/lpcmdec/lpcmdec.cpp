//
// lpcmdec.cpp - DVD LPCM audio decoder filter (lpcmdec.dll), CEonPi
//
// P4 of the DirectShow plan (~/.claude/plans/vc4-dshow.md). CE 7's MPEG-2
// Stream Demultiplexer gives DVD-Video LPCM sound (.vob, MPEG-2 program
// streams) a pin with subtype MEDIASUBTYPE_DVD_LPCM_AUDIO but a plain PCM
// WAVEFORMATEX (tag 1, e.g. 2 ch, 48000 Hz, 16 bits). The stock audio
// renderer only looks at the WAVEFORMATEX, so without this filter it connects
// straight to that pin and plays big-endian samples as little-endian: loud
// noise (2026-12-01). This filter sits in between (merit above the audio
// renderer) and outputs real PCM.
//
// DVD LPCM (as FFmpeg's pcm_dvd decoder documents it):
//   - 16 bits: big-endian samples, interleaved by channel.
//   - 20/24 bits: groups of 2 frames: first the upper 16 bits of all
//     2 x channels samples (big-endian, interleaved as above), then the low
//     4 (20-bit: two per byte) or 8 (24-bit) bits of each. Taking the upper
//     16 bits gives correct 16-bit output for every depth.
//   - Each PES packet of private stream 1 starts with a 7-byte header:
//     substream id (0xA0-0xA7), frame count, first access unit (2 bytes),
//     emphasis/mute/frame number, quantization (bits 7-6: 16/20/24 bits),
//     sample rate (bits 5-4: 48/96 kHz) and channels - 1 (bits 2-0), dynamic
//     range. Whether the demultiplexer strips it is decided on the first
//     sample (logged); if it is there, its bit depth is used.
//   - A group can be split across packets: the leftover bytes are carried
//     into the next sample.
// Output: 16-bit PCM, mono or stereo at the input rate; with more than two
// channels the first two (front left/right) are kept.
//
// Registered statically (files\platform.reg, BSP_DSHOW_LPCM).
//
#include <windows.h>
#include <streams.h>
#include <initguid.h>
#include "dsguids.h"
#include "dsutil.h"

// {e06d8032-db46-11cf-b4d1-00805f6cbbea} (ksuuids.h; not in uuids.h)
static const GUID s_MEDIASUBTYPE_DVD_LPCM_AUDIO =
    { 0xe06d8032, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };

#define LPCM_HEADER_BYTES   7
#define MAX_IN_CHANNELS     8
#define MAX_GROUP_BYTES     (6 * MAX_IN_CHANNELS)   // 24 bits: 2 frames x 3 bytes x channels
#define OUT_BUFFERS         8
#define OUT_BUFFER_BYTES    16384
#define MAX_ERRORS_LOGGED   5

class CLpcmDecoderFilter : public CTransformFilter
{
public:
    static CUnknown * WINAPI CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);

    CLpcmDecoderFilter(LPUNKNOWN pUnk, HRESULT *phr);

    HRESULT CheckInputType(const CMediaType *mtIn);
    HRESULT CheckTransform(const CMediaType *mtIn, const CMediaType *mtOut);
    HRESULT DecideBufferSize(IMemAllocator *pAlloc, ALLOCATOR_PROPERTIES *pProp);
    HRESULT GetMediaType(int iPosition, CMediaType *pMediaType);
    HRESULT SetMediaType(PIN_DIRECTION dir, const CMediaType *pmt);

    HRESULT Receive(IMediaSample *pSample);
    HRESULT EndFlush();
    HRESULT StartStreaming();
    HRESULT StopStreaming();

private:
    void SetBits(DWORD dwBits);
    BOOL LooksLikeHeader(const BYTE *p, DWORD cb);
    HRESULT Convert(const BYTE *p, DWORD cb);
    HRESULT DeliverGroups(const BYTE *p, DWORD nGroups);
    BOOL IsStopAnswer(HRESULT hr);

    DWORD m_nInCh;              // channels in the stream
    DWORD m_nOutCh;             // channels delivered (1 or 2)
    DWORD m_dwRate;
    DWORD m_dwBits;             // 16, 20 or 24
    DWORD m_cbGroup;            // input bytes per group
    DWORD m_nFramesPerGroup;    // 1 (16 bits) or 2 (20/24 bits)
    BYTE m_carry[MAX_GROUP_BYTES];
    DWORD m_cbCarry;
    int m_iHeader;              // -1 not decided yet, 0 stripped by the demux, 1 in every sample
    REFERENCE_TIME m_tNext;
    BOOL m_fHaveTime;
    BOOL m_fDiscontinuity;
    DWORD m_nSamplesIn, m_nFramesOut, m_nErrors, m_nDeliverFail;
};

CUnknown * WINAPI CLpcmDecoderFilter::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr)
{
    CLpcmDecoderFilter *p = new CLpcmDecoderFilter(pUnk, phr);
    if (p == NULL && phr != NULL) *phr = E_OUTOFMEMORY;
    return p;
}

CLpcmDecoderFilter::CLpcmDecoderFilter(LPUNKNOWN pUnk, HRESULT *phr)
    : CTransformFilter(NAME("CEonPi DVD LPCM decoder"), pUnk, CLSID_CeonpiLpcmDecoder)
{
    (void)phr;
    m_nInCh = 2;
    m_nOutCh = 2;
    m_dwRate = 48000;
    m_cbCarry = 0;
    m_iHeader = -1;
    m_tNext = 0;
    m_fHaveTime = FALSE;
    m_fDiscontinuity = TRUE;
    m_nSamplesIn = m_nFramesOut = m_nErrors = m_nDeliverFail = 0;
    SetBits(16);
}

void CLpcmDecoderFilter::SetBits(DWORD dwBits)
{
    m_dwBits = dwBits;
    if (dwBits == 24) {
        m_nFramesPerGroup = 2;
        m_cbGroup = 6 * m_nInCh;
    } else if (dwBits == 20) {
        m_nFramesPerGroup = 2;
        m_cbGroup = 5 * m_nInCh;
    } else {
        m_nFramesPerGroup = 1;
        m_cbGroup = 2 * m_nInCh;
    }
}

//------------------------------------------------------------------------------
// Media types
//

HRESULT CLpcmDecoderFilter::CheckInputType(const CMediaType *mtIn)
{
    const WAVEFORMATEX *w;

    if (*mtIn->Type() != MEDIATYPE_Audio || *mtIn->Subtype() != s_MEDIASUBTYPE_DVD_LPCM_AUDIO ||
        *mtIn->FormatType() != FORMAT_WaveFormatEx ||
        mtIn->FormatLength() < sizeof(WAVEFORMATEX) - 2) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    w = (const WAVEFORMATEX *)mtIn->Format();
    if (w->nChannels < 1 || w->nChannels > MAX_IN_CHANNELS || w->nSamplesPerSec == 0 ||
        (w->wBitsPerSample != 16 && w->wBitsPerSample != 20 && w->wBitsPerSample != 24)) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CLpcmDecoderFilter::GetMediaType(int iPosition, CMediaType *pmt)
{
    WAVEFORMATEX *w;

    if (!m_pInput->IsConnected()) return E_UNEXPECTED;
    if (iPosition < 0) return E_INVALIDARG;
    if (iPosition > 0) return VFW_S_NO_MORE_ITEMS;

    pmt->InitMediaType();
    pmt->SetType(&MEDIATYPE_Audio);
    pmt->SetSubtype(&MEDIASUBTYPE_PCM);
    pmt->SetFormatType(&FORMAT_WaveFormatEx);
    pmt->SetTemporalCompression(FALSE);
    pmt->SetSampleSize(m_nOutCh * 2);
    w = (WAVEFORMATEX *)pmt->AllocFormatBuffer(sizeof(WAVEFORMATEX));
    if (w == NULL) return E_OUTOFMEMORY;
    memset(w, 0, sizeof(*w));
    w->wFormatTag = WAVE_FORMAT_PCM;
    w->nChannels = (WORD)m_nOutCh;
    w->nSamplesPerSec = m_dwRate;
    w->wBitsPerSample = 16;
    w->nBlockAlign = (WORD)(m_nOutCh * 2);
    w->nAvgBytesPerSec = m_dwRate * w->nBlockAlign;
    w->cbSize = 0;
    return S_OK;
}

HRESULT CLpcmDecoderFilter::CheckTransform(const CMediaType *mtIn, const CMediaType *mtOut)
{
    const WAVEFORMATEX *w;

    (void)mtIn;
    if (*mtOut->Type() != MEDIATYPE_Audio || *mtOut->Subtype() != MEDIASUBTYPE_PCM ||
        *mtOut->FormatType() != FORMAT_WaveFormatEx ||
        mtOut->FormatLength() < sizeof(WAVEFORMATEX) - 2) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    w = (const WAVEFORMATEX *)mtOut->Format();
    if (w->wFormatTag != WAVE_FORMAT_PCM || w->nChannels != m_nOutCh ||
        w->wBitsPerSample != 16 || w->nSamplesPerSec != m_dwRate) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CLpcmDecoderFilter::SetMediaType(PIN_DIRECTION dir, const CMediaType *pmt)
{
    const WAVEFORMATEX *w = (const WAVEFORMATEX *)pmt->Format();

    if (dir == PINDIR_INPUT && w != NULL && pmt->FormatLength() >= sizeof(WAVEFORMATEX) - 2) {
        m_nInCh = w->nChannels;
        m_nOutCh = (m_nInCh > 2) ? 2 : m_nInCh;
        m_dwRate = w->nSamplesPerSec;
        SetBits(w->wBitsPerSample);
        DsLog("lpcmdec: input DVD LPCM, %u ch, %u Hz, %u bits -> %u ch 16-bit PCM%s",
            m_nInCh, m_dwRate, m_dwBits, m_nOutCh,
            m_nInCh > 2 ? " (first two channels only)" : "");
    }
    return CTransformFilter::SetMediaType(dir, pmt);
}

HRESULT CLpcmDecoderFilter::DecideBufferSize(IMemAllocator *pAlloc, ALLOCATOR_PROPERTIES *pProp)
{
    ALLOCATOR_PROPERTIES actual;
    HRESULT hr;

    if (pProp->cBuffers < OUT_BUFFERS) pProp->cBuffers = OUT_BUFFERS;
    if (pProp->cbBuffer < OUT_BUFFER_BYTES) pProp->cbBuffer = OUT_BUFFER_BYTES;
    if (pProp->cbAlign <= 0) pProp->cbAlign = 1;
    hr = pAlloc->SetProperties(pProp, &actual);
    DsLog("lpcmdec: allocator: asked %d x %d bytes, got %d x %d (hr 0x%08x)", pProp->cBuffers,
        pProp->cbBuffer, actual.cBuffers, actual.cbBuffer, hr);
    if (FAILED(hr)) return hr;
    // One output group (2 frames x 2 channels x 2 bytes) must fit
    return (actual.cbBuffer >= 64) ? S_OK : E_FAIL;
}

//------------------------------------------------------------------------------
// Streaming
//

HRESULT CLpcmDecoderFilter::StartStreaming()
{
    m_cbCarry = 0;
    m_iHeader = -1;
    m_fHaveTime = FALSE;
    m_fDiscontinuity = TRUE;
    m_nSamplesIn = m_nFramesOut = m_nErrors = m_nDeliverFail = 0;
    return CTransformFilter::StartStreaming();
}

HRESULT CLpcmDecoderFilter::StopStreaming()
{
    DsLog("lpcmdec: stopped: %u samples in, %u frames out, %u errors, %u delivery failures",
        m_nSamplesIn, m_nFramesOut, m_nErrors, m_nDeliverFail);
    return CTransformFilter::StopStreaming();
}

HRESULT CLpcmDecoderFilter::EndFlush()
{
    {
        CAutoLock lock(&m_csReceive);
        m_cbCarry = 0;
        m_fHaveTime = FALSE;
        m_fDiscontinuity = TRUE;
    }
    return CTransformFilter::EndFlush();
}

// Downstream answers that mean "stop pushing"; anything else is a failed
// delivery (logged, counted) and conversion goes on
BOOL CLpcmDecoderFilter::IsStopAnswer(HRESULT hr)
{
    if (hr == S_OK) return FALSE;
    if (hr == S_FALSE || hr == VFW_E_WRONG_STATE || hr == VFW_E_NOT_COMMITTED) return TRUE;
    if (m_nDeliverFail++ < MAX_ERRORS_LOGGED) DsLog("lpcmdec: delivery failed 0x%08x", hr);
    return FALSE;
}

// A DVD LPCM packet header that agrees with the connected format: substream
// id 0xA0-0xA7, a valid quantization, the rate and the channel count
BOOL CLpcmDecoderFilter::LooksLikeHeader(const BYTE *p, DWORD cb)
{
    static const DWORD s_rates[4] = { 48000, 96000, 44100, 32000 };
    DWORD quant, rate, ch;

    if (cb <= LPCM_HEADER_BYTES || p[0] < 0xA0 || p[0] > 0xA7) return FALSE;
    quant = p[5] >> 6;
    rate = s_rates[(p[5] >> 4) & 0x03];
    ch = (p[5] & 0x07) + 1;
    return (quant < 3 && rate == m_dwRate && ch == m_nInCh);
}

HRESULT CLpcmDecoderFilter::Receive(IMediaSample *pSample)
{
    BYTE *p = NULL;
    LONG cb;
    REFERENCE_TIME tStart = 0, tStop = 0;
    HRESULT hrTime;

    // CTransformInputPin holds m_csReceive and has checked the streaming state
    if (FAILED(pSample->GetPointer(&p)) || p == NULL) return S_OK;
    cb = pSample->GetActualDataLength();
    if (cb <= 0) return S_OK;
    m_nSamplesIn++;

    hrTime = pSample->GetTime(&tStart, &tStop);
    if (hrTime == S_OK || hrTime == VFW_S_NO_STOP_TIME) {
        m_tNext = tStart;
        m_fHaveTime = TRUE;
    }
    if (pSample->IsDiscontinuity() == S_OK) {
        m_fDiscontinuity = TRUE;
        m_cbCarry = 0;
    }

    // Does the demultiplexer leave the 7-byte LPCM header in? Decided once.
    if (m_iHeader < 0) {
        m_iHeader = LooksLikeHeader(p, (DWORD)cb) ? 1 : 0;
        DsLog("lpcmdec: first sample %d bytes, %s", cb, m_iHeader ?
            "starts with an LPCM header (stripped from every sample)" :
            "no LPCM header (stripped by the demultiplexer)");
        DsHex("lpcmdec: first sample", p, (DWORD)cb, 16);
    }
    if (m_iHeader == 1) {
        if (cb > LPCM_HEADER_BYTES && p[0] >= 0xA0 && p[0] <= 0xA7) {
            DWORD quant = p[5] >> 6;
            DWORD bits = 16 + 4 * quant;
            if (quant < 3 && bits != m_dwBits) {
                DsLog("lpcmdec: header says %u bits (format said %u)", bits, m_dwBits);
                SetBits(bits);
                m_cbCarry = 0;
            }
            p += LPCM_HEADER_BYTES;
            cb -= LPCM_HEADER_BYTES;
        } else if (m_nErrors++ < MAX_ERRORS_LOGGED) {
            DsLog("lpcmdec: sample of %d bytes without an LPCM header (first byte 0x%02x)",
                cb, p[0]);
        }
    }

    return Convert(p, (DWORD)cb);
}

// Completes a group carried over from the previous sample, converts the whole
// groups of this one and keeps the rest for the next
HRESULT CLpcmDecoderFilter::Convert(const BYTE *p, DWORD cb)
{
    DWORD nGroups, cbRest, n;
    HRESULT hr;

    if (m_cbCarry > 0) {
        n = m_cbGroup - m_cbCarry;
        if (n > cb) n = cb;
        memcpy(m_carry + m_cbCarry, p, n);
        m_cbCarry += n;
        p += n;
        cb -= n;
        if (m_cbCarry < m_cbGroup) return S_OK;
        m_cbCarry = 0;
        hr = DeliverGroups(m_carry, 1);
        if (IsStopAnswer(hr)) return hr;
    }

    nGroups = cb / m_cbGroup;
    if (nGroups > 0) {
        hr = DeliverGroups(p, nGroups);
        if (IsStopAnswer(hr)) return hr;
    }
    cbRest = cb - nGroups * m_cbGroup;
    memcpy(m_carry, p + nGroups * m_cbGroup, cbRest);
    m_cbCarry = cbRest;
    return S_OK;
}

// Converts nGroups whole groups into as many output samples as needed. In
// every layout the upper 16 bits of frame f, channel c sit big-endian at
// byte (f x channels + c) x 2 of the group.
HRESULT CLpcmDecoderFilter::DeliverGroups(const BYTE *p, DWORD nGroups)
{
    IMediaSample *pOut = NULL;
    BYTE *pDst = NULL, *d;
    DWORD cbOutGroup = m_nFramesPerGroup * m_nOutCh * 2;
    DWORD nFit, n, g, f, c, nFrames;
    REFERENCE_TIME tStart, tStop;
    HRESULT hr;

    while (nGroups > 0) {
        hr = m_pOutput->GetDeliveryBuffer(&pOut, NULL, NULL, 0);
        if (FAILED(hr) || pOut == NULL) return hr;
        if (FAILED(pOut->GetPointer(&pDst)) || pDst == NULL) {
            pOut->Release();
            return E_FAIL;
        }
        nFit = (DWORD)pOut->GetSize() / cbOutGroup;
        if (nFit == 0) {
            pOut->Release();
            return E_FAIL;
        }
        n = (nGroups < nFit) ? nGroups : nFit;

        d = pDst;
        for (g = 0; g < n; g++) {
            const BYTE *s = p + g * m_cbGroup;
            for (f = 0; f < m_nFramesPerGroup; f++) {
                for (c = 0; c < m_nOutCh; c++) {
                    const BYTE *hi = s + (f * m_nInCh + c) * 2;
                    *d++ = hi[1];       // little-endian 16-bit PCM
                    *d++ = hi[0];
                }
            }
        }
        pOut->SetActualDataLength((long)(n * cbOutGroup));

        nFrames = n * m_nFramesPerGroup;
        tStart = m_tNext;
        tStop = tStart + ((REFERENCE_TIME)nFrames * 10000000) / m_dwRate;
        m_tNext = tStop;
        if (m_fHaveTime) pOut->SetTime(&tStart, &tStop);
        pOut->SetSyncPoint(TRUE);
        pOut->SetDiscontinuity(m_fDiscontinuity);
        m_fDiscontinuity = FALSE;

        hr = m_pOutput->Deliver(pOut);
        pOut->Release();
        if (hr != S_OK) return hr;

        m_nFramesOut += nFrames;
        p += n * m_cbGroup;
        nGroups -= n;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
// Class factory templates (..\dllentry.cpp)
//

CFactoryTemplate g_Templates[] = {
    { L"CEonPi DVD LPCM Decoder", &CLSID_CeonpiLpcmDecoder, CLpcmDecoderFilter::CreateInstance,
      NULL, NULL },
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
