//
// aacdec.cpp - AAC audio decoder filter (aacdec.dll), CEonPi
//
// P3 of the DirectShow plan (~/.claude/plans/vc4-dshow.md): AAC (LC, HE-AAC
// with SBR and PS, as fdk-aac supports) decoded on the ARM with the
// Fraunhofer FDK AAC library (src\dshow\fdkaac, licence there) into 16-bit
// stereo PCM for CE's audio renderer.
//
// Inputs:
//   - WAVE_FORMAT_MPEG_ADTS_AAC (0x1600): one ADTS frame per sample, as CE 7's
//     MP4 demux delivers AAC (P0 probe, 2026-11-30); the ADTS header carries
//     the configuration.
//   - WAVE_FORMAT_RAW_AAC1 (0x00FF): raw access units, AudioSpecificConfig in
//     the WAVEFORMATEX extra bytes.
// Output: PCM, always 2 channels (fdk-aac downmixes or duplicates mono), at
// the decoded sample rate. HE-AAC decodes at twice the rate the container
// may state; when the decoded rate differs from the connected type, the new
// type is attached to the next sample if the renderer accepts it
// (QueryAccept).
//
// Timing: the first frame decoded from a sample with a time starts at that
// time; following frames continue at frameSize / sampleRate each.
//
// ADTS is NOT given to fdk-aac's ADTS transport decoder: with one ADTS frame
// per Fill it failed every frame (AAC_DEC_UNKNOWN / TRANSPORT_SYNC_ERROR
// alternating, 2026-11-30). The filter strips the ADTS header itself, builds
// the 2-byte AudioSpecificConfig from it (aacDecoder_ConfigRaw, again when
// the header changes) and feeds raw access units, as FFmpeg and Android feed
// fdk-aac.
//
// Registered statically (files\platform.reg, BSP_DSHOW_AACDEC).
//
#include <windows.h>
#include <streams.h>
#include <initguid.h>
#include "dsguids.h"
#include "dsutil.h"
#include "aacdecoder_lib.h"

#define WAVE_FORMAT_MPEG_ADTS_AAC_   0x1600
#define WAVE_FORMAT_RAW_AAC1_        0x00FF

#define OUT_CHANNELS        2
#define PCM_SAMPLES         (2048 * 8)          // fdk-aac's largest frame x channels
#define OUT_BUFFERS         8
#define OUT_BUFFER_BYTES    (2048 * OUT_CHANNELS * 2)
#define MAX_ERRORS_LOGGED   5
#define MAX_ASC_BYTES       64

class CAacDecoderFilter : public CTransformFilter
{
public:
    static CUnknown * WINAPI CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);

    CAacDecoderFilter(LPUNKNOWN pUnk, HRESULT *phr);
    ~CAacDecoderFilter();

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
    void MakeOutputType(CMediaType *pmt, DWORD dwRate);
    HRESULT DeliverFrame(const CStreamInfo *si);
    BOOL IsStopAnswer(HRESULT hr);

    HANDLE_AACDECODER m_h;
    WORD m_wTag;                // input format tag
    DWORD m_dwInRate;
    BYTE m_asc[MAX_ASC_BYTES];  // raw AAC: AudioSpecificConfig
    DWORD m_cbAsc;
    DWORD m_dwOutRate;          // rate of the connected output type

    BOOL ParseAdts(const BYTE *p, DWORD cb, DWORD *pcbHeader, DWORD *pcbPayload);
    BOOL ConfigFromAdts(const BYTE *p);

    BYTE m_adtsKey[3];          // profile / rate index / channels of the config in use
    BOOL m_fAdtsConfigured;

    // Diagnostics / fallback (2026-11-30: every frame failed with 0x5)
    BOOL OpenDecoder(BOOL fChannelParams);
    void LogStreamInfo(const char *pszWhen);
    BOOL m_fChannelParams;      // min/max output channels set
    DWORD m_nFailedRun;         // frames failed in a row
    BOOL m_fFallbackTried;

    INT_PCM *m_pcm;
    REFERENCE_TIME m_tNext;
    BOOL m_fHaveTime;
    BOOL m_fDiscontinuity;
    BOOL m_fRateRefused;
    DWORD m_nFrames, m_nErrors, m_nSamplesIn, m_nDeliverFail;
};

CUnknown * WINAPI CAacDecoderFilter::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr)
{
    CAacDecoderFilter *p = new CAacDecoderFilter(pUnk, phr);
    if (p == NULL && phr != NULL) *phr = E_OUTOFMEMORY;
    return p;
}

CAacDecoderFilter::CAacDecoderFilter(LPUNKNOWN pUnk, HRESULT *phr)
    : CTransformFilter(NAME("CEonPi AAC decoder"), pUnk, CLSID_CeonpiAacDecoder)
{
    m_h = NULL;
    m_wTag = 0;
    m_dwInRate = 0;
    m_cbAsc = 0;
    m_dwOutRate = 0;
    m_pcm = (INT_PCM *)LocalAlloc(LMEM_FIXED, PCM_SAMPLES * sizeof(INT_PCM));
    m_tNext = 0;
    m_fHaveTime = FALSE;
    m_fDiscontinuity = TRUE;
    m_fRateRefused = FALSE;
    m_nFrames = m_nErrors = m_nSamplesIn = m_nDeliverFail = 0;
    if (m_pcm == NULL) *phr = E_OUTOFMEMORY;
}

CAacDecoderFilter::~CAacDecoderFilter()
{
    if (m_h != NULL) aacDecoder_Close(m_h);
    if (m_pcm != NULL) LocalFree(m_pcm);
}

//------------------------------------------------------------------------------
// Media types
//

HRESULT CAacDecoderFilter::CheckInputType(const CMediaType *mtIn)
{
    const WAVEFORMATEX *w;

    if (*mtIn->Type() != MEDIATYPE_Audio || *mtIn->FormatType() != FORMAT_WaveFormatEx ||
        mtIn->FormatLength() < sizeof(WAVEFORMATEX) - 2) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    w = (const WAVEFORMATEX *)mtIn->Format();
    if (w->wFormatTag == WAVE_FORMAT_MPEG_ADTS_AAC_) return S_OK;
    // Raw access units need the AudioSpecificConfig
    if (w->wFormatTag == WAVE_FORMAT_RAW_AAC1_ && mtIn->FormatLength() >= sizeof(WAVEFORMATEX) &&
        w->cbSize >= 2 && mtIn->FormatLength() >= sizeof(WAVEFORMATEX) + w->cbSize) {
        return S_OK;
    }
    return VFW_E_TYPE_NOT_ACCEPTED;
}

void CAacDecoderFilter::MakeOutputType(CMediaType *pmt, DWORD dwRate)
{
    WAVEFORMATEX *w;

    pmt->InitMediaType();
    pmt->SetType(&MEDIATYPE_Audio);
    pmt->SetSubtype(&MEDIASUBTYPE_PCM);
    pmt->SetFormatType(&FORMAT_WaveFormatEx);
    pmt->SetTemporalCompression(FALSE);
    pmt->SetSampleSize(OUT_CHANNELS * 2);
    w = (WAVEFORMATEX *)pmt->AllocFormatBuffer(sizeof(WAVEFORMATEX));
    if (w == NULL) return;
    memset(w, 0, sizeof(*w));
    w->wFormatTag = WAVE_FORMAT_PCM;
    w->nChannels = OUT_CHANNELS;
    w->nSamplesPerSec = dwRate;
    w->wBitsPerSample = 16;
    w->nBlockAlign = OUT_CHANNELS * 2;
    w->nAvgBytesPerSec = dwRate * w->nBlockAlign;
    w->cbSize = 0;
}

HRESULT CAacDecoderFilter::GetMediaType(int iPosition, CMediaType *pmt)
{
    if (!m_pInput->IsConnected()) return E_UNEXPECTED;
    if (iPosition < 0) return E_INVALIDARG;
    if (iPosition > 0) return VFW_S_NO_MORE_ITEMS;
    MakeOutputType(pmt, m_dwOutRate ? m_dwOutRate : m_dwInRate);
    return pmt->Format() != NULL ? S_OK : E_OUTOFMEMORY;
}

HRESULT CAacDecoderFilter::CheckTransform(const CMediaType *mtIn, const CMediaType *mtOut)
{
    const WAVEFORMATEX *w;

    (void)mtIn;
    if (*mtOut->Type() != MEDIATYPE_Audio || *mtOut->Subtype() != MEDIASUBTYPE_PCM ||
        *mtOut->FormatType() != FORMAT_WaveFormatEx ||
        mtOut->FormatLength() < sizeof(WAVEFORMATEX) - 2) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    w = (const WAVEFORMATEX *)mtOut->Format();
    if (w->wFormatTag != WAVE_FORMAT_PCM || w->nChannels != OUT_CHANNELS ||
        w->wBitsPerSample != 16) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    return S_OK;
}

HRESULT CAacDecoderFilter::SetMediaType(PIN_DIRECTION dir, const CMediaType *pmt)
{
    const WAVEFORMATEX *w = (const WAVEFORMATEX *)pmt->Format();

    if (w != NULL && pmt->FormatLength() >= sizeof(WAVEFORMATEX) - 2) {
        if (dir == PINDIR_INPUT) {
            m_wTag = w->wFormatTag;
            m_dwInRate = w->nSamplesPerSec;
            m_dwOutRate = 0;
            m_cbAsc = 0;
            if (m_wTag == WAVE_FORMAT_RAW_AAC1_ && pmt->FormatLength() >= sizeof(WAVEFORMATEX) &&
                w->cbSize <= MAX_ASC_BYTES &&
                pmt->FormatLength() >= sizeof(WAVEFORMATEX) + w->cbSize) {
                memcpy(m_asc, (const BYTE *)(w + 1), w->cbSize);
                m_cbAsc = w->cbSize;
            }
            DsLog("aacdec: input %s, %u ch, %u Hz%s", m_wTag == WAVE_FORMAT_RAW_AAC1_ ?
                "raw AAC" : "ADTS", w->nChannels, w->nSamplesPerSec,
                m_cbAsc ? ", AudioSpecificConfig" : "");
        } else {
            m_dwOutRate = w->nSamplesPerSec;
        }
    }
    return CTransformFilter::SetMediaType(dir, pmt);
}

HRESULT CAacDecoderFilter::DecideBufferSize(IMemAllocator *pAlloc, ALLOCATOR_PROPERTIES *pProp)
{
    ALLOCATOR_PROPERTIES actual;
    HRESULT hr;

    if (pProp->cBuffers < OUT_BUFFERS) pProp->cBuffers = OUT_BUFFERS;
    if (pProp->cbBuffer < OUT_BUFFER_BYTES) pProp->cbBuffer = OUT_BUFFER_BYTES;
    if (pProp->cbAlign <= 0) pProp->cbAlign = 1;
    hr = pAlloc->SetProperties(pProp, &actual);
    DsLog("aacdec: allocator: asked %d x %d bytes, got %d x %d (hr 0x%08x)", pProp->cBuffers,
        pProp->cbBuffer, actual.cBuffers, actual.cbBuffer, hr);
    if (FAILED(hr)) return hr;
    // Smaller buffers work too: a frame is split over several samples
    return (actual.cbBuffer >= 256) ? S_OK : E_FAIL;
}

//------------------------------------------------------------------------------
// Streaming
//

// Opens fdk-aac for raw access units. fChannelParams: always-stereo output
// through AAC_PCM_MIN/MAX_OUTPUT_CHANNELS (without them mono stays mono and
// DeliverFrame duplicates it)
BOOL CAacDecoderFilter::OpenDecoder(BOOL fChannelParams)
{
    UCHAR *conf[1];
    UINT len[1];
    AAC_DECODER_ERROR err, e1 = AAC_DEC_OK, e2 = AAC_DEC_OK;

    if (m_h != NULL) aacDecoder_Close(m_h);
    // Raw access units for both inputs (ADTS headers stripped in Receive)
    m_h = aacDecoder_Open(TT_MP4_RAW, 1);
    m_fAdtsConfigured = FALSE;
    if (m_h == NULL) {
        DsLog("aacdec: aacDecoder_Open failed");
        return FALSE;
    }
    if (m_wTag == WAVE_FORMAT_RAW_AAC1_) {
        conf[0] = m_asc;
        len[0] = m_cbAsc;
        err = aacDecoder_ConfigRaw(m_h, conf, len);
        if (err != AAC_DEC_OK) {
            DsLog("aacdec: AudioSpecificConfig refused (0x%x)", err);
            aacDecoder_Close(m_h);
            m_h = NULL;
            return FALSE;
        }
    }
    if (fChannelParams) {
        e1 = aacDecoder_SetParam(m_h, AAC_PCM_MIN_OUTPUT_CHANNELS, OUT_CHANNELS);
        e2 = aacDecoder_SetParam(m_h, AAC_PCM_MAX_OUTPUT_CHANNELS, OUT_CHANNELS);
    }
    m_fChannelParams = fChannelParams;
    m_nFailedRun = 0;
    DsLog("aacdec: decoder open (%s input, channel parameters %s: 0x%x 0x%x)",
        m_wTag == WAVE_FORMAT_RAW_AAC1_ ? "raw" : "ADTS", fChannelParams ? "set" : "not set",
        e1, e2);
    return TRUE;
}

void CAacDecoderFilter::LogStreamInfo(const char *pszWhen)
{
    const CStreamInfo *si = aacDecoder_GetStreamInfo(m_h);

    if (si == NULL) {
        DsLog("aacdec: %s: no stream info", pszWhen);
        return;
    }
    DsLog("aacdec: %s: rate %d (core %d), frame %d (core %d), channels %d (core %d, config %d), "
        "AOT %d ext %d, flags 0x%x, AUs %d (bad %d, lost %d), bytes %d (bad %d)", pszWhen,
        si->sampleRate, si->aacSampleRate, si->frameSize, si->aacSamplesPerFrame,
        si->numChannels, si->aacNumChannels, si->channelConfig, si->aot, si->extAot, si->flags,
        (int)si->numTotalAccessUnits, (int)si->numBadAccessUnits, si->numLostAccessUnits,
        (int)si->numTotalBytes, (int)si->numBadBytes);
}

HRESULT CAacDecoderFilter::StartStreaming()
{
    LIB_INFO info[FDK_MODULE_LAST];
    int i;

    // Which fdk-aac modules this build has (once per start)
    FDKinitLibInfo(info);
    if (aacDecoder_GetLibInfo(info) == 0) {
        for (i = 0; i < FDK_MODULE_LAST; i++) {
            if (info[i].module_id != FDK_NONE && info[i].title != NULL) {
                DsLog("aacdec: fdk-aac module %s %s (flags 0x%x)", info[i].title,
                    info[i].versionStr, info[i].flags);
            }
        }
    }
    if (!OpenDecoder(TRUE)) return E_FAIL;
    m_fFallbackTried = FALSE;
    m_fHaveTime = FALSE;
    m_fDiscontinuity = TRUE;
    m_fRateRefused = FALSE;
    m_nFrames = m_nErrors = m_nSamplesIn = m_nDeliverFail = 0;
    return CTransformFilter::StartStreaming();
}

HRESULT CAacDecoderFilter::StopStreaming()
{
    if (m_h != NULL) {
        aacDecoder_Close(m_h);
        m_h = NULL;
    }
    DsLog("aacdec: stopped: %u samples in, %u frames out, %u decode errors, %u delivery "
        "failures", m_nSamplesIn, m_nFrames, m_nErrors, m_nDeliverFail);
    return CTransformFilter::StopStreaming();
}

HRESULT CAacDecoderFilter::EndFlush()
{
    {
        CAutoLock lock(&m_csReceive);
        if (m_h != NULL) aacDecoder_SetParam(m_h, AAC_TPDEC_CLEAR_BUFFER, 1);
        m_fHaveTime = FALSE;
        m_fDiscontinuity = TRUE;
    }
    return CTransformFilter::EndFlush();
}

// Downstream answers that mean "stop pushing"; anything else is a failed
// frame (logged, counted) and decoding goes on
BOOL CAacDecoderFilter::IsStopAnswer(HRESULT hr)
{
    if (hr == S_OK) return FALSE;
    if (hr == S_FALSE || hr == VFW_E_WRONG_STATE || hr == VFW_E_NOT_COMMITTED) return TRUE;
    if (m_nDeliverFail++ < MAX_ERRORS_LOGGED) DsLog("aacdec: delivery failed 0x%08x", hr);
    return FALSE;
}

HRESULT CAacDecoderFilter::DeliverFrame(const CStreamInfo *si)
{
    IMediaSample *pOut = NULL;
    BYTE *pDst = NULL;
    const BYTE *pSrc = (const BYTE *)m_pcm;
    DWORD cbLeft = (DWORD)si->frameSize * OUT_CHANNELS * sizeof(INT_PCM), cb, cbFrame;
    REFERENCE_TIME tStart, tStop;
    HRESULT hr;
    BOOL fNewType = FALSE;
    CMediaType mt;

    // HE-AAC (SBR) or a container that stated another rate
    if ((DWORD)si->sampleRate != m_dwOutRate && !m_fRateRefused) {
        MakeOutputType(&mt, (DWORD)si->sampleRate);
        if (m_pOutput->GetConnected() != NULL &&
            m_pOutput->GetConnected()->QueryAccept(&mt) == S_OK) {
            DsLog("aacdec: output rate %u -> %u Hz", m_dwOutRate, si->sampleRate);
            fNewType = TRUE;
        } else {
            DsLog("aacdec: the renderer refuses %u Hz; audio plays at the wrong speed",
                si->sampleRate);
            m_fRateRefused = TRUE;
        }
    }

    // Mono without the channel parameters: duplicate into stereo (backwards,
    // in place; m_pcm holds PCM_SAMPLES >= 2 x the largest frame)
    if (si->numChannels == 1) {
        int i;
        for (i = si->frameSize - 1; i >= 0; i--) {
            m_pcm[2 * i + 1] = m_pcm[i];
            m_pcm[2 * i] = m_pcm[i];
        }
    } else if (si->numChannels != OUT_CHANNELS) {
        if (m_nDeliverFail++ < MAX_ERRORS_LOGGED) {
            DsLog("aacdec: %d channels out of the decoder; frame dropped", si->numChannels);
        }
        return S_OK;
    }

    cbFrame = OUT_CHANNELS * sizeof(INT_PCM);
    while (cbLeft > 0) {
        hr = m_pOutput->GetDeliveryBuffer(&pOut, NULL, NULL, 0);
        if (FAILED(hr) || pOut == NULL) return hr;
        if (FAILED(pOut->GetPointer(&pDst)) || pDst == NULL || pOut->GetSize() < (long)cbFrame) {
            pOut->Release();
            return E_FAIL;
        }
        // Whole PCM frames only
        cb = min(cbLeft, ((DWORD)pOut->GetSize() / cbFrame) * cbFrame);
        memcpy(pDst, pSrc, cb);
        pOut->SetActualDataLength((long)cb);
        if (fNewType) {
            pOut->SetMediaType(&mt);
            m_pOutput->SetMediaType(&mt);
            fNewType = FALSE;
        }
        tStart = m_tNext;
        tStop = tStart + ((REFERENCE_TIME)(cb / cbFrame) * 10000000) / si->sampleRate;
        m_tNext = tStop;
        if (m_fHaveTime) pOut->SetTime(&tStart, &tStop);
        pOut->SetSyncPoint(TRUE);
        pOut->SetDiscontinuity(m_fDiscontinuity);
        m_fDiscontinuity = FALSE;

        hr = m_pOutput->Deliver(pOut);
        pOut->Release();
        if (hr != S_OK) return hr;
        pSrc += cb;
        cbLeft -= cb;
    }
    m_nFrames++;
    return S_OK;
}

// ADTS header: 12-bit sync, ID, layer, protection_absent, profile (2),
// sampling_frequency_index (4), private, channel_configuration (3), 4 flag
// bits, aac_frame_length (13), buffer fullness (11), raw data blocks - 1 (2),
// then a CRC (2 bytes) when protection_absent is 0.
//
// Quirk in CE 7's MP4 demux (verified 2026-11-30): it writes the raw payload
// length (excluding the 7-byte header) into aac_frame_length instead of
// header + payload, so cb == len + hdr. Accept both that and standard ADTS
// (len includes the header).
BOOL CAacDecoderFilter::ParseAdts(const BYTE *p, DWORD cb, DWORD *pcbHeader, DWORD *pcbPayload)
{
    DWORD hdr, len;

    if (cb < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return FALSE;
    hdr = (p[1] & 0x01) ? 7 : 9;
    if (cb <= hdr) return FALSE;
    if ((p[6] & 0x03) != 0) return FALSE;       // several raw blocks: not handled
    len = ((DWORD)(p[3] & 0x03) << 11) | ((DWORD)p[4] << 3) | (p[5] >> 5);
    *pcbHeader = hdr;
    if (len > 0 && len + hdr == cb) {
        *pcbPayload = len;                      // CE 7 MP4 demux: payload bytes only
    } else if (len > hdr && len <= cb) {
        *pcbPayload = len - hdr;                // standard ADTS: header + payload
    } else {
        return FALSE;
    }
    return TRUE;
}

// AudioSpecificConfig from an ADTS header: audioObjectType = profile + 1 (5
// bits), samplingFrequencyIndex (4), channelConfiguration (4), 3 zero bits
BOOL CAacDecoderFilter::ConfigFromAdts(const BYTE *p)
{
    BYTE key[3], asc[2];
    UCHAR *conf[1];
    UINT len[1];
    AAC_DECODER_ERROR err;

    key[0] = (BYTE)(((p[2] >> 6) & 0x03) + 1);
    key[1] = (BYTE)((p[2] >> 2) & 0x0F);
    key[2] = (BYTE)(((p[2] & 0x01) << 2) | ((p[3] >> 6) & 0x03));
    if (m_fAdtsConfigured && memcmp(key, m_adtsKey, 3) == 0) return TRUE;
    asc[0] = (BYTE)((key[0] << 3) | (key[1] >> 1));
    asc[1] = (BYTE)(((key[1] & 0x01) << 7) | (key[2] << 3));
    conf[0] = asc;
    len[0] = 2;
    err = aacDecoder_ConfigRaw(m_h, conf, len);
    DsLog("aacdec: ADTS -> AudioSpecificConfig %02x %02x (object type %u, rate index %u, "
        "channels %u): 0x%x", asc[0], asc[1], key[0], key[1], key[2], err);
    if (err != AAC_DEC_OK) return FALSE;
    memcpy(m_adtsKey, key, 3);
    m_fAdtsConfigured = TRUE;
    return TRUE;
}

HRESULT CAacDecoderFilter::Receive(IMediaSample *pSample)
{
    BYTE *p = NULL, *pIn = NULL;
    LONG cb, cbIn;
    UCHAR *buf[1];
    UINT size[1], valid;
    REFERENCE_TIME tStart = 0, tStop = 0;
    HRESULT hrTime, hr = S_OK;
    AAC_DECODER_ERROR err;
    const CStreamInfo *si;

    // CTransformInputPin holds m_csReceive and has checked the streaming state
    if (m_h == NULL) return E_UNEXPECTED;
    if (FAILED(pSample->GetPointer(&p)) || p == NULL) return S_OK;
    cb = pSample->GetActualDataLength();
    if (cb <= 0) return S_OK;
    pIn = p;
    cbIn = cb;
    m_nSamplesIn++;

    hrTime = pSample->GetTime(&tStart, &tStop);
    if (hrTime == S_OK || hrTime == VFW_S_NO_STOP_TIME) {
        m_tNext = tStart;
        m_fHaveTime = TRUE;
    }
    if (pSample->IsDiscontinuity() == S_OK) m_fDiscontinuity = TRUE;

    if (m_wTag == WAVE_FORMAT_MPEG_ADTS_AAC_) {
        DWORD cbHeader, cbPayload;
        if (!ParseAdts(p, (DWORD)cb, &cbHeader, &cbPayload)) {
            if (m_nErrors++ < MAX_ERRORS_LOGGED) {
                DsLog("aacdec: not one ADTS frame (%d bytes: %02x %02x %02x %02x %02x %02x %02x)",
                    cb, p[0], cb > 1 ? p[1] : 0, cb > 2 ? p[2] : 0, cb > 3 ? p[3] : 0,
                    cb > 4 ? p[4] : 0, cb > 5 ? p[5] : 0, cb > 6 ? p[6] : 0);
            }
            return S_OK;
        }
        if (!ConfigFromAdts(p)) return S_OK;
        p += cbHeader;
        cb = (LONG)cbPayload;
    }

    buf[0] = p;
    size[0] = (UINT)cb;
    valid = (UINT)cb;
    while (valid > 0) {
        UINT before = valid;

        buf[0] = p + (cb - valid);
        size[0] = valid;
        err = aacDecoder_Fill(m_h, buf, size, &valid);
        if (err != AAC_DEC_OK) {
            if (m_nErrors++ < MAX_ERRORS_LOGGED) DsLog("aacdec: fill error 0x%x", err);
            break;
        }
        // Internal buffer full and nothing to decode from it: give up on
        // the rest of this sample rather than loop
        if (valid == before && valid > 0) {
            err = aacDecoder_DecodeFrame(m_h, m_pcm, PCM_SAMPLES, 0);
            if (!IS_OUTPUT_VALID(err)) {
                if (m_nErrors++ < MAX_ERRORS_LOGGED) DsLog("aacdec: stuck, 0x%x", err);
                break;
            }
            si = aacDecoder_GetStreamInfo(m_h);
            if (si == NULL || si->sampleRate <= 0 || si->frameSize <= 0) break;
            hr = DeliverFrame(si);
            if (IsStopAnswer(hr)) return hr;
            continue;
        }
        // Every frame the buffered input completes
        for (;;) {
            err = aacDecoder_DecodeFrame(m_h, m_pcm, PCM_SAMPLES, 0);
            if (err == AAC_DEC_NOT_ENOUGH_BITS) break;
            if (!IS_OUTPUT_VALID(err)) {
                if (m_nErrors++ < MAX_ERRORS_LOGGED) {
                    DsLog("aacdec: decode error 0x%x on a %d-byte access unit", err, cb);
                    DsHex("aacdec: sample", pIn, (DWORD)cbIn, 24);
                    LogStreamInfo("after the error");
                }
                // Three frames in a row: try once more without the channel
                // parameters (the next sample configures it again)
                if (++m_nFailedRun >= 3 && !m_fFallbackTried) {
                    m_fFallbackTried = TRUE;
                    DsLog("aacdec: 3 frames failed; reopening without channel parameters");
                    OpenDecoder(FALSE);
                    m_nErrors = 0;
                }
                break;
            }
            si = aacDecoder_GetStreamInfo(m_h);
            if (si == NULL || si->sampleRate <= 0 || si->frameSize <= 0) break;
            m_nFailedRun = 0;
            if (m_nFrames == 0) {
                LogStreamInfo("first frame");
                DsLog("aacdec: first frame: %d Hz (core %d), %d channels in the stream, "
                    "%d samples/frame, AOT %d ext %d", si->sampleRate, si->aacSampleRate,
                    si->numChannels, si->frameSize, si->aot, si->extAot);
            }
            hr = DeliverFrame(si);
            if (IsStopAnswer(hr)) return hr;    // downstream flushing or stopped
        }
    }
    return S_OK;
}

//------------------------------------------------------------------------------
// Class factory templates (..\dllentry.cpp)
//

CFactoryTemplate g_Templates[] = {
    { L"CEonPi AAC Decoder", &CLSID_CeonpiAacDecoder, CAacDecoderFilter::CreateInstance,
      NULL, NULL },
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
