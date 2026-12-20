//
// dsutil.cpp - logging and media type dumps (see dsutil.h)
//
#include <windows.h>
#include <stdio.h>
#include <streams.h>
#include "dsutil.h"

// {e06d80e3-db46-11cf-b4d1-00805f6cbbea}
static const GUID s_FORMAT_MPEG2Video =
    { 0xe06d80e3, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
// {e06d8026-db46-11cf-b4d1-00805f6cbbea}
static const GUID s_MEDIASUBTYPE_MPEG2_VIDEO =
    { 0xe06d8026, 0xdb46, 0x11cf, { 0xb4, 0xd1, 0x00, 0x80, 0x5f, 0x6c, 0xbb, 0xea } };
// {513722c8-715b-4633-b233-94c47991b088} (CE: buffered stream, mp4demux input)
static const GUID s_MEDIATYPE_Stream_Buffered =
    { 0x513722c8, 0x715b, 0x4633, { 0xb2, 0x33, 0x94, 0xc4, 0x79, 0x91, 0xb0, 0x88 } };

// The FOURCC GUID base {xxxxxxxx-0000-0010-8000-00AA00389B71}
static const BYTE s_fourccTail[8] = { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 };

void DsLog(const char *pszFormat, ...)
{
    char buf[384];
    WCHAR wbuf[384];
    va_list args;
    int n, i;

    va_start(args, pszFormat);
    n = _vsnprintf(buf, sizeof(buf) - 1, pszFormat, args);
    va_end(args);
    if (n < 0 || n > (int)sizeof(buf) - 3) n = (int)sizeof(buf) - 3;
    buf[n] = '\0';
    for (i = 0; i < n; i++) wbuf[i] = (WCHAR)(BYTE)buf[i];
    wbuf[n++] = L'\r';
    wbuf[n++] = L'\n';
    wbuf[n] = L'\0';
    OutputDebugString(wbuf);
}

// Interfaces a filter graph or a player may ask a renderer for (GUIDs from
// the CE 7 SDK headers: strmif.h, control.h, axcore.h, dmodshow.h)
static const struct {
    DWORD d1;
    WORD d2, d3;
    BYTE d4[8];
    const char *pszName;
} s_iids[] = {
    { 0x00000000, 0x0000, 0x0000, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 }, "IUnknown" },
    { 0x0000010c, 0x0000, 0x0000, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 }, "IPersist" },
    { 0x00000109, 0x0000, 0x0000, { 0xc0, 0, 0, 0, 0, 0, 0, 0x46 }, "IPersistStream" },
    { 0x56a86895, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IBaseFilter" },
    { 0x56a86899, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IMediaFilter" },
    { 0x56a86897, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IReferenceClock" },
    { 0x56a868a5, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IQualityControl" },
    { 0x56a868b2, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IMediaPosition" },
    { 0x56a868b3, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IBasicAudio" },
    { 0x56a868b4, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IVideoWindow" },
    { 0x56a868b5, 0x0ad4, 0x11ce, { 0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70 }, "IBasicVideo" },
    { 0x329bb360, 0xf6ea, 0x11d1, { 0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98 }, "IBasicVideo2" },
    { 0x36b73880, 0xc2c8, 0x11cf, { 0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60 }, "IMediaSeeking" },
    { 0xec1136e0, 0x64df, 0x405e, { 0xb6, 0xb6, 0x17, 0x3c, 0xe0, 0x9c, 0x83, 0xdc }, "IMediaSeeking2" },
    { 0x8e1c39a1, 0xde53, 0x11cf, { 0xaa, 0x63, 0x00, 0x80, 0xc7, 0x44, 0x52, 0x8d }, "IAMOpenProgress" },
    { 0x2dd74950, 0xa890, 0x11d1, { 0xab, 0xe8, 0x00, 0xa0, 0xc9, 0x05, 0xf3, 0x75 }, "IAMFilterMiscFlags" },
    { 0x82b70892, 0x5e96, 0x4b88, { 0x86, 0x95, 0x7d, 0x50, 0x0b, 0x26, 0x81, 0x2e }, "IDMOWrapperFilter2" },
    { 0x1bd0ecb0, 0xf8e2, 0x11ce, { 0xaa, 0xc6, 0x00, 0x20, 0xaf, 0x0b, 0x99, 0xa3 }, "IQualProp" },
    { 0x0eb1088c, 0x4dcd, 0x46f0, { 0x87, 0x8f, 0x39, 0xda, 0xe8, 0x6a, 0x51, 0xb7 }, "IVMRWindowlessControl" },
    { 0x9e5530c5, 0x7034, 0x48b4, { 0xbb, 0x46, 0x0b, 0x8a, 0x6e, 0xfc, 0x8e, 0x36 }, "IVMRFilterConfig" },
    { 0x1c1a17b0, 0xbed0, 0x415d, { 0x97, 0x4b, 0xdc, 0x66, 0x96, 0x13, 0x15, 0x99 }, "IVMRMixerControl" },
    { 0x31efac30, 0x515c, 0x11d0, { 0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93 }, "IKsPropertySet" },
    { 0x36d39eb0, 0xdd75, 0x11ce, { 0xbf, 0x0e, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a }, "IDirectDrawVideo" },
    { 0xb196b28b, 0xbab4, 0x101a, { 0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07 }, "ISpecifyPropertyPages" },
};

void DsGuidText(REFGUID g, char *psz, int cch)
{
    static const struct {
        const GUID *pGuid;
        const char *pszName;
    } s_names[] = {
        { &MEDIATYPE_Video, "Video" },
        { &MEDIATYPE_Audio, "Audio" },
        { &MEDIATYPE_Stream, "Stream" },
        { &s_MEDIATYPE_Stream_Buffered, "Stream_Buffered" },
        { &FORMAT_VideoInfo, "VideoInfo" },
        { &FORMAT_VideoInfo2, "VideoInfo2" },
        { &FORMAT_WaveFormatEx, "WaveFormatEx" },
        { &FORMAT_MPEGVideo, "MPEGVideo" },
        { &s_FORMAT_MPEG2Video, "MPEG2Video" },
        { &FORMAT_None, "None" },
        { &GUID_NULL, "NULL" },
        { &s_MEDIASUBTYPE_MPEG2_VIDEO, "MPEG2_VIDEO" },
    };
    int i;
    char fcc[5];

    for (i = 0; i < (int)(sizeof(s_names) / sizeof(s_names[0])); i++) {
        if (InlineIsEqualGUID(g, *s_names[i].pGuid)) {
            _snprintf(psz, cch - 1, "%s", s_names[i].pszName);
            psz[cch - 1] = '\0';
            return;
        }
    }
    for (i = 0; i < (int)(sizeof(s_iids) / sizeof(s_iids[0])); i++) {
        if (g.Data1 == s_iids[i].d1 && g.Data2 == s_iids[i].d2 && g.Data3 == s_iids[i].d3 &&
            memcmp(g.Data4, s_iids[i].d4, 8) == 0) {
            _snprintf(psz, cch - 1, "%s", s_iids[i].pszName);
            psz[cch - 1] = '\0';
            return;
        }
    }
    if (g.Data2 == 0x0000 && g.Data3 == 0x0010 && memcmp(g.Data4, s_fourccTail, 8) == 0) {
        for (i = 0; i < 4; i++) {
            char c = (char)((g.Data1 >> (8 * i)) & 0xFF);
            fcc[i] = (c >= 32 && c < 127) ? c : '.';
        }
        fcc[4] = '\0';
        _snprintf(psz, cch - 1, "'%s' (0x%08x)", fcc, g.Data1);
        psz[cch - 1] = '\0';
        return;
    }
    _snprintf(psz, cch - 1, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", g.Data1,
        g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4],
        g.Data4[5], g.Data4[6], g.Data4[7]);
    psz[cch - 1] = '\0';
}

void DsHex(const char *pszPrefix, const BYTE *p, DWORD cb, DWORD cbMax)
{
    char line[3 * 32 + 1];
    DWORD off, i, n;

    if (p == NULL || cb == 0) return;
    if (cb > cbMax) cb = cbMax;
    for (off = 0; off < cb; off += 32) {
        n = min(32, cb - off);
        for (i = 0; i < n; i++) sprintf(line + 3 * i, "%02x ", p[off + i]);
        line[3 * n] = '\0';
        DsLog("%s +%03x: %s", pszPrefix, off, line);
    }
}

static void DumpBih(const char *pszPrefix, const BITMAPINFOHEADER *b)
{
    char fcc[5];
    int i;

    for (i = 0; i < 4; i++) {
        char c = (char)((b->biCompression >> (8 * i)) & 0xFF);
        fcc[i] = (c >= 32 && c < 127) ? c : '.';
    }
    fcc[4] = '\0';
    DsLog("%s   bmi: size %u, %dx%d, planes %u, bits %u, compression '%s' (0x%08x), "
        "image %u", pszPrefix, b->biSize, b->biWidth, b->biHeight, b->biPlanes,
        b->biBitCount, fcc, b->biCompression, b->biSizeImage);
}

static void DumpRects(const char *pszPrefix, const RECT *src, const RECT *dst, DWORD bitrate,
    REFERENCE_TIME avg)
{
    DsLog("%s   source %d,%d-%d,%d target %d,%d-%d,%d, bitrate %u, frame %u.%u ms",
        pszPrefix, src->left, src->top, src->right, src->bottom, dst->left, dst->top,
        dst->right, dst->bottom, bitrate, (DWORD)(avg / 10000), (DWORD)((avg / 1000) % 10));
}

void DsDumpMediaType(const char *pszPrefix, const AM_MEDIA_TYPE *pmt)
{
    char major[64], sub[64], fmt[64];
    const BYTE *pb = pmt->pbFormat;
    DWORD cb = pmt->cbFormat;

    DsGuidText(pmt->majortype, major, sizeof(major));
    DsGuidText(pmt->subtype, sub, sizeof(sub));
    DsGuidText(pmt->formattype, fmt, sizeof(fmt));
    DsLog("%s major %s, subtype %s, format %s (%u bytes), fixed %d, temporal %d, sample %u",
        pszPrefix, major, sub, fmt, cb, pmt->bFixedSizeSamples, pmt->bTemporalCompression,
        pmt->lSampleSize);
    if (pb == NULL || cb == 0) return;

    if (pmt->formattype == FORMAT_VideoInfo && cb >= sizeof(VIDEOINFOHEADER)) {
        const VIDEOINFOHEADER *v = (const VIDEOINFOHEADER *)pb;
        DumpRects(pszPrefix, &v->rcSource, &v->rcTarget, v->dwBitRate, v->AvgTimePerFrame);
        DumpBih(pszPrefix, &v->bmiHeader);
        DsHex(pszPrefix, pb + sizeof(*v), cb - sizeof(*v), 256);
    } else if (pmt->formattype == FORMAT_VideoInfo2 && cb >= sizeof(VIDEOINFOHEADER2)) {
        const VIDEOINFOHEADER2 *v = (const VIDEOINFOHEADER2 *)pb;
        DumpRects(pszPrefix, &v->rcSource, &v->rcTarget, v->dwBitRate, v->AvgTimePerFrame);
        DsLog("%s   interlace 0x%x, aspect %u:%u, control 0x%x", pszPrefix,
            v->dwInterlaceFlags, v->dwPictAspectRatioX, v->dwPictAspectRatioY,
            v->dwControlFlags);
        DumpBih(pszPrefix, &v->bmiHeader);
        DsHex(pszPrefix, pb + sizeof(*v), cb - sizeof(*v), 256);
    } else if (pmt->formattype == s_FORMAT_MPEG2Video &&
        cb >= sizeof(VIDEOINFOHEADER2) + 5 * sizeof(DWORD)) {
        // MPEG2VIDEOINFO: VIDEOINFOHEADER2, then dwStartTimeCode,
        // cbSequenceHeader, dwProfile, dwLevel, dwFlags, dwSequenceHeader[]
        const VIDEOINFOHEADER2 *v = (const VIDEOINFOHEADER2 *)pb;
        const DWORD *d = (const DWORD *)(pb + sizeof(VIDEOINFOHEADER2));
        DWORD cbSeq = d[1], cbHave = cb - sizeof(VIDEOINFOHEADER2) - 5 * sizeof(DWORD);
        DumpRects(pszPrefix, &v->rcSource, &v->rcTarget, v->dwBitRate, v->AvgTimePerFrame);
        DsLog("%s   interlace 0x%x, aspect %u:%u, control 0x%x", pszPrefix,
            v->dwInterlaceFlags, v->dwPictAspectRatioX, v->dwPictAspectRatioY,
            v->dwControlFlags);
        DumpBih(pszPrefix, &v->bmiHeader);
        DsLog("%s   MPEG2VIDEOINFO: start time code 0x%x, sequence header %u bytes, profile %u, "
            "level %u, flags 0x%x", pszPrefix, d[0], cbSeq, d[2], d[3], d[4]);
        DsHex(pszPrefix, (const BYTE *)&d[5], min(cbSeq, cbHave), 256);
    } else if (pmt->formattype == FORMAT_MPEGVideo && cb >= sizeof(VIDEOINFOHEADER) + 8) {
        // MPEG1VIDEOINFO: VIDEOINFOHEADER, dwStartTimeCode, cbSequenceHeader,
        // bSequenceHeader[]
        const VIDEOINFOHEADER *v = (const VIDEOINFOHEADER *)pb;
        const DWORD *d = (const DWORD *)(pb + sizeof(VIDEOINFOHEADER));
        DumpRects(pszPrefix, &v->rcSource, &v->rcTarget, v->dwBitRate, v->AvgTimePerFrame);
        DumpBih(pszPrefix, &v->bmiHeader);
        DsLog("%s   MPEG1VIDEOINFO: start time code 0x%x, sequence header %u bytes", pszPrefix,
            d[0], d[1]);
        DsHex(pszPrefix, (const BYTE *)&d[2], min(d[1], cb - sizeof(VIDEOINFOHEADER) - 8), 256);
    } else if (pmt->formattype == FORMAT_WaveFormatEx && cb >= sizeof(WAVEFORMATEX) - 2) {
        const WAVEFORMATEX *w = (const WAVEFORMATEX *)pb;
        DWORD cbExtra = (cb >= sizeof(WAVEFORMATEX)) ? w->cbSize : 0;
        DsLog("%s   wave: tag 0x%04x, %u ch, %u Hz, %u bytes/s, align %u, %u bits, extra %u",
            pszPrefix, w->wFormatTag, w->nChannels, w->nSamplesPerSec, w->nAvgBytesPerSec,
            w->nBlockAlign, w->wBitsPerSample, cbExtra);
        if (cb > sizeof(WAVEFORMATEX)) {
            DsHex(pszPrefix, pb + sizeof(WAVEFORMATEX), cb - sizeof(WAVEFORMATEX), 128);
        }
    } else {
        DsHex(pszPrefix, pb, cb, 128);
    }
}
