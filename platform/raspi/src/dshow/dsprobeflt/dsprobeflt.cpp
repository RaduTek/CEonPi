//
// dsprobeflt.cpp - P0 probe sink filter (dsprobeflt.dll), CEonPi
//
// A renderer that accepts every video and audio type and logs what it gets,
// so we learn what CE 7's demultiplexers (mp4demux, mp2demux, the ASF
// reader) hand to a decoder and what players ask of a renderer:
//   - on connection: the upstream filter (name, CLSID) and EVERY media type
//     its output pin offers (format blocks with the codec data after them),
//   - the first DSPROBE_SAMPLES samples of each pin (size, times, flags, the
//     first bytes: start codes or length fields?), then a count every
//     DSPROBE_EVERY samples,
//   - each different interface the graph or the player asks it for,
//   - run/pause/stop, flushes, end of stream.
// Registered (files\platform.reg, BSP_DSPROBE) with merit 0xF0000000 for
// MEDIATYPE_Video and MEDIATYPE_Audio, so intelligent connect puts it right
// behind the demultiplexer. Nothing is decoded or played: for probing only,
// leave the catalog item out of normal images.
//
// Every line starts with "dsprobe[N]:", N numbering the instances (one per
// connected stream).
//
#include <windows.h>
#include <streams.h>
#include <initguid.h>
#include "dsguids.h"
#include "dsutil.h"

#define DSPROBE_SAMPLES     8
#define DSPROBE_EVERY       250
#define DSPROBE_MAX_IIDS    48
#define DSPROBE_MAX_TYPES   16

class CDsProbe : public CBaseRenderer
{
public:
    static CUnknown * WINAPI CreateInstance(LPUNKNOWN pUnk, HRESULT *phr);

    CDsProbe(LPUNKNOWN pUnk, HRESULT *phr);
    ~CDsProbe();

    STDMETHODIMP NonDelegatingQueryInterface(REFIID riid, void **ppv);

    HRESULT CheckMediaType(const CMediaType *pmt);
    HRESULT SetMediaType(const CMediaType *pmt);
    HRESULT CompleteConnect(IPin *pReceivePin);
    HRESULT DoRenderSample(IMediaSample *pSample);
    void OnReceiveFirstSample(IMediaSample *pSample);
    HRESULT OnStartStreaming();
    HRESULT OnStopStreaming();
    HRESULT EndOfStream();
    HRESULT BeginFlush();
    HRESULT EndFlush();

    STDMETHODIMP Run(REFERENCE_TIME tStart);
    STDMETHODIMP Pause();
    STDMETHODIMP Stop();

private:
    void Prefix(char *psz, int cch);
    void LogSample(IMediaSample *pSample, const char *pszWhat);

    int m_id;
    DWORD m_nSamples;
    DWORD m_nChecks;
    CCritSec m_csLog;
    GUID m_iids[DSPROBE_MAX_IIDS];
    int m_nIids;
};

static LONG g_nInstances;

CUnknown * WINAPI CDsProbe::CreateInstance(LPUNKNOWN pUnk, HRESULT *phr)
{
    CDsProbe *p = new CDsProbe(pUnk, phr);
    if (p == NULL && phr != NULL) *phr = E_OUTOFMEMORY;
    return p;
}

CDsProbe::CDsProbe(LPUNKNOWN pUnk, HRESULT *phr)
    : CBaseRenderer(CLSID_CeonpiDsProbe, NAME("CEonPi DirectShow probe"), pUnk, phr),
      m_nSamples(0), m_nChecks(0), m_nIids(0)
{
    m_id = (int)InterlockedIncrement(&g_nInstances);
    DsLog("dsprobe[%d]: created (process 0x%08x)", m_id, GetCurrentProcessId());
}

CDsProbe::~CDsProbe()
{
    DsLog("dsprobe[%d]: destroyed after %u samples", m_id, m_nSamples);
}

void CDsProbe::Prefix(char *psz, int cch)
{
    _snprintf(psz, cch - 1, "dsprobe[%d]:", m_id);
    psz[cch - 1] = '\0';
}

STDMETHODIMP CDsProbe::NonDelegatingQueryInterface(REFIID riid, void **ppv)
{
    HRESULT hr = CBaseRenderer::NonDelegatingQueryInterface(riid, ppv);
    char name[64];
    int i;
    BOOL fSeen = FALSE;

    // Each interface once: what does the graph / the player want from us?
    {
        CAutoLock lock(&m_csLog);
        for (i = 0; i < m_nIids; i++) {
            if (InlineIsEqualGUID(m_iids[i], riid)) fSeen = TRUE;
        }
        if (!fSeen && m_nIids < DSPROBE_MAX_IIDS) m_iids[m_nIids++] = riid;
    }
    if (!fSeen) {
        DsGuidText(riid, name, sizeof(name));
        DsLog("dsprobe[%d]: QueryInterface %s -> %s", m_id, name,
            SUCCEEDED(hr) ? "ok" : "no");
    }
    return hr;
}

HRESULT CDsProbe::CheckMediaType(const CMediaType *pmt)
{
    char prefix[48];

    if (*pmt->Type() != MEDIATYPE_Video && *pmt->Type() != MEDIATYPE_Audio) {
        return VFW_E_TYPE_NOT_ACCEPTED;
    }
    // The first few offers (the full list is logged on connection)
    if (m_nChecks++ < 4) {
        _snprintf(prefix, sizeof(prefix) - 1, "dsprobe[%d]: offered", m_id);
        prefix[sizeof(prefix) - 1] = '\0';
        DsDumpMediaType(prefix, pmt);
    }
    return S_OK;
}

HRESULT CDsProbe::SetMediaType(const CMediaType *pmt)
{
    char prefix[48];

    _snprintf(prefix, sizeof(prefix) - 1, "dsprobe[%d]: CONNECTED with", m_id);
    prefix[sizeof(prefix) - 1] = '\0';
    DsDumpMediaType(prefix, pmt);
    return CBaseRenderer::SetMediaType(pmt);
}

HRESULT CDsProbe::CompleteConnect(IPin *pReceivePin)
{
    PIN_INFO pi;
    FILTER_INFO fi;
    CLSID clsid;
    IEnumMediaTypes *pEnum = NULL;
    AM_MEDIA_TYPE *pmt;
    ULONG n;
    int i = 0;
    char prefix[48], name[64];

    // Who feeds us
    if (SUCCEEDED(pReceivePin->QueryPinInfo(&pi))) {
        if (pi.pFilter != NULL) {
            fi.achName[0] = L'\0';
            fi.pGraph = NULL;
            pi.pFilter->QueryFilterInfo(&fi);
            if (fi.pGraph != NULL) fi.pGraph->Release();
            if (FAILED(pi.pFilter->GetClassID(&clsid))) clsid = GUID_NULL;
            DsGuidText(clsid, name, sizeof(name));
            DsLog("dsprobe[%d]: input from \"%S\" pin \"%S\" (filter %s)", m_id, fi.achName,
                pi.achName, name);
            pi.pFilter->Release();
        }
    }

    // Everything its pin offers
    if (SUCCEEDED(pReceivePin->EnumMediaTypes(&pEnum)) && pEnum != NULL) {
        while (i < DSPROBE_MAX_TYPES && pEnum->Next(1, &pmt, &n) == S_OK && n == 1) {
            _snprintf(prefix, sizeof(prefix) - 1, "dsprobe[%d]: type %d", m_id, i);
            prefix[sizeof(prefix) - 1] = '\0';
            DsDumpMediaType(prefix, pmt);
            DeleteMediaType(pmt);
            i++;
        }
        pEnum->Release();
    }
    DsLog("dsprobe[%d]: upstream pin offers %d types", m_id, i);
    return CBaseRenderer::CompleteConnect(pReceivePin);
}

void CDsProbe::LogSample(IMediaSample *pSample, const char *pszWhat)
{
    REFERENCE_TIME tStart = 0, tStop = 0;
    HRESULT hrTime;
    BYTE *pData = NULL;
    LONG cb;
    char prefix[48];

    hrTime = pSample->GetTime(&tStart, &tStop);
    cb = pSample->GetActualDataLength();
    pSample->GetPointer(&pData);
    DsLog("dsprobe[%d]: %s: %d bytes, time %s %d.%03d - %d.%03d ms, sync %d, "
        "discontinuity %d, preroll %d", m_id, pszWhat, cb,
        hrTime == S_OK ? "start/stop" : (hrTime == VFW_S_NO_STOP_TIME ? "start" : "none"),
        (int)(tStart / 10000), (int)((tStart / 10) % 1000), (int)(tStop / 10000),
        (int)((tStop / 10) % 1000), pSample->IsSyncPoint() == S_OK,
        pSample->IsDiscontinuity() == S_OK, pSample->IsPreroll() == S_OK);
    _snprintf(prefix, sizeof(prefix) - 1, "dsprobe[%d]:   data", m_id);
    prefix[sizeof(prefix) - 1] = '\0';
    // The first sample may carry the parameter sets in front: show more
    if (pData != NULL && cb > 0) DsHex(prefix, pData, (DWORD)cb, m_nSamples <= 1 ? 128 : 48);
}

// The base renderer gives the first sample to this while paused; it is not
// passed to DoRenderSample
void CDsProbe::OnReceiveFirstSample(IMediaSample *pSample)
{
    LogSample(pSample, "first sample (paused)");
}

HRESULT CDsProbe::DoRenderSample(IMediaSample *pSample)
{
    REFERENCE_TIME tStart = 0, tStop = 0;
    char what[32];
    DWORD n = ++m_nSamples;

    if (n <= DSPROBE_SAMPLES) {
        _snprintf(what, sizeof(what) - 1, "sample %u", n);
        what[sizeof(what) - 1] = '\0';
        LogSample(pSample, what);
    } else if (n % DSPROBE_EVERY == 0) {
        pSample->GetTime(&tStart, &tStop);
        DsLog("dsprobe[%d]: %u samples, last at %d ms", m_id, n, (int)(tStart / 10000));
    }
    return S_OK;
}

HRESULT CDsProbe::OnStartStreaming()
{
    DsLog("dsprobe[%d]: start streaming", m_id);
    return S_OK;
}

HRESULT CDsProbe::OnStopStreaming()
{
    DsLog("dsprobe[%d]: stop streaming after %u samples", m_id, m_nSamples);
    return S_OK;
}

HRESULT CDsProbe::EndOfStream()
{
    DsLog("dsprobe[%d]: end of stream after %u samples", m_id, m_nSamples);
    return CBaseRenderer::EndOfStream();
}

HRESULT CDsProbe::BeginFlush()
{
    DsLog("dsprobe[%d]: begin flush (after %u samples)", m_id, m_nSamples);
    return CBaseRenderer::BeginFlush();
}

HRESULT CDsProbe::EndFlush()
{
    DsLog("dsprobe[%d]: end flush", m_id);
    // The next samples after a seek are logged again
    m_nSamples = 0;
    return CBaseRenderer::EndFlush();
}

STDMETHODIMP CDsProbe::Run(REFERENCE_TIME tStart)
{
    DsLog("dsprobe[%d]: Run (stream time 0 = reference %u ms)", m_id,
        (DWORD)(tStart / 10000));
    return CBaseRenderer::Run(tStart);
}

STDMETHODIMP CDsProbe::Pause()
{
    DsLog("dsprobe[%d]: Pause", m_id);
    return CBaseRenderer::Pause();
}

STDMETHODIMP CDsProbe::Stop()
{
    DsLog("dsprobe[%d]: Stop", m_id);
    return CBaseRenderer::Stop();
}

//------------------------------------------------------------------------------
// Class factory templates (common\dllentry.cpp)
//

CFactoryTemplate g_Templates[] = {
    { L"CEonPi DirectShow probe", &CLSID_CeonpiDsProbe, CDsProbe::CreateInstance, NULL, NULL },
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);
