//
// mp4read.cpp - minimal MP4 (ISO BMFF) reader for vdectest (CEonPi)
//
// See mp4read.h. Box layouts from ISO/IEC 14496-12 (stsd, stts, ctts, stsc,
// stsz, stco/co64, stss, mdhd, hdlr), 14496-14 (esds) and 14496-15 (avcC).
// The whole moov box is read into memory; mdat is never read except sample
// by sample.
//
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "mp4read.h"

#define FOURCC_BE(a, b, c, d) \
    (((DWORD)(BYTE)(a) << 24) | ((DWORD)(BYTE)(b) << 16) | \
     ((DWORD)(BYTE)(c) << 8) | (DWORD)(BYTE)(d))

#define MAX_MOOV_BYTES      (64 * 1024 * 1024)

static DWORD Rd16(const BYTE *p) { return ((DWORD)p[0] << 8) | p[1]; }
static DWORD Rd24(const BYTE *p) { return ((DWORD)p[0] << 16) | ((DWORD)p[1] << 8) | p[2]; }
static DWORD Rd32(const BYTE *p)
{
    return ((DWORD)p[0] << 24) | ((DWORD)p[1] << 16) | ((DWORD)p[2] << 8) | p[3];
}
static ULONGLONG Rd64(const BYTE *p)
{
    return ((ULONGLONG)Rd32(p) << 32) | Rd32(p + 4);
}

static BOOL ReadAt(HANDLE hFile, ULONGLONG qwOffset, void *pBuf, DWORD cb)
{
    LONG lHigh = (LONG)(qwOffset >> 32);
    DWORD cbRead = 0;

    if (SetFilePointer(hFile, (LONG)(DWORD)qwOffset, &lHigh, FILE_BEGIN) == 0xFFFFFFFF &&
        GetLastError() != NO_ERROR) {
        return FALSE;
    }
    return ReadFile(hFile, pBuf, cb, &cbRead, NULL) && cbRead == cb;
}

// A box inside [p, end): type, body and body size; FALSE at the end
typedef struct {
    DWORD dwType;
    const BYTE *pBody;
    DWORD cbBody;
} BOX;

static BOOL NextBox(const BYTE **pp, const BYTE *end, BOX *pBox)
{
    const BYTE *p = *pp;
    ULONGLONG size;
    DWORD hdr = 8;

    if (end - p < 8) return FALSE;
    size = Rd32(p);
    pBox->dwType = Rd32(p + 4);
    if (size == 1) {
        if (end - p < 16) return FALSE;
        size = Rd64(p + 8);
        hdr = 16;
    } else if (size == 0) {
        size = (ULONGLONG)(end - p);
    }
    if (size < hdr || size > (ULONGLONG)(end - p)) return FALSE;
    pBox->pBody = p + hdr;
    pBox->cbBody = (DWORD)size - hdr;
    *pp = p + (DWORD)size;
    return TRUE;
}

static BOOL FindBox(const BYTE *p, DWORD cb, DWORD dwType, BOX *pBox)
{
    const BYTE *end = p + cb;

    while (NextBox(&p, end, pBox)) {
        if (pBox->dwType == dwType) return TRUE;
    }
    return FALSE;
}

static void TypeText(DWORD dwType, char *psz)
{
    psz[0] = (char)(dwType >> 24);
    psz[1] = (char)(dwType >> 16);
    psz[2] = (char)(dwType >> 8);
    psz[3] = (char)dwType;
    psz[4] = '\0';
}

// MPEG-4 descriptor header: tag, then a size in 1..4 bytes of 7 bits
static BOOL Descriptor(const BYTE **pp, const BYTE *end, DWORD *pTag, DWORD *pcb)
{
    const BYTE *p = *pp;
    DWORD cb = 0;
    int i;

    if (p >= end) return FALSE;
    *pTag = *p++;
    for (i = 0; i < 4; i++) {
        if (p >= end) return FALSE;
        cb = (cb << 7) | (*p & 0x7F);
        if ((*p++ & 0x80) == 0) break;
    }
    if (cb > (DWORD)(end - p)) return FALSE;
    *pcb = cb;
    *pp = p;
    return TRUE;
}

// esds: ES_Descriptor (3) > DecoderConfigDescriptor (4) > DecoderSpecificInfo (5)
static BOOL ParseEsds(MP4_FILE *pf, const BYTE *p, DWORD cb, DWORD *pdwObjectType)
{
    const BYTE *end = p + cb, *q, *qend;
    DWORD tag, len, flags;

    *pdwObjectType = 0;
    if (cb < 4) return FALSE;
    p += 4;                                     // version, flags
    if (!Descriptor(&p, end, &tag, &len) || tag != 3 || len < 3) return FALSE;
    q = p;
    qend = p + len;
    q += 2;                                     // ES_ID
    flags = *q++;
    if (flags & 0x80) q += 2;                   // dependsOn_ES_ID
    if (flags & 0x40) {                         // URL
        if (q >= qend) return FALSE;
        q += 1 + *q;
    }
    if (flags & 0x20) q += 2;                   // OCR_ES_Id
    if (q >= qend) return FALSE;

    if (!Descriptor(&q, qend, &tag, &len) || tag != 4 || len < 13) return FALSE;
    *pdwObjectType = q[0];
    qend = q + len;
    q += 13;
    while (q < qend && Descriptor(&q, qend, &tag, &len)) {
        if (tag == 5 && len > 0) {
            pf->pConfig = (BYTE *)LocalAlloc(LMEM_FIXED, len);
            if (pf->pConfig == NULL) return FALSE;
            memcpy(pf->pConfig, q, len);
            pf->cbConfig = len;
            break;
        }
        q += len;
    }
    return TRUE;
}

static BOOL ParseStsd(MP4_FILE *pf, const BYTE *p, DWORD cb, char *pszError, DWORD cchError)
{
    BOX entry, child;
    const BYTE *q;
    DWORD dwObjectType;

    if (cb < 8 || Rd32(p + 4) < 1) {
        _snprintf(pszError, cchError, "empty stsd");
        return FALSE;
    }
    q = p + 8;
    if (!NextBox(&q, p + cb, &entry) || entry.cbBody < 78) {
        _snprintf(pszError, cchError, "bad sample entry");
        return FALSE;
    }
    TypeText(entry.dwType, pf->szCodec);

    // VisualSampleEntry: 8 bytes SampleEntry, 16 bytes, width, height, ...;
    // child boxes after 78 bytes
    pf->dwWidth = Rd16(entry.pBody + 24);
    pf->dwHeight = Rd16(entry.pBody + 26);

    // PixelAspectRatioBox (14496-12 12.1.4): hSpacing, vSpacing
    if (FindBox(entry.pBody + 78, entry.cbBody - 78, FOURCC_BE('p', 'a', 's', 'p'), &child) &&
        child.cbBody >= 8 && Rd32(child.pBody) != 0 && Rd32(child.pBody + 4) != 0) {
        pf->lParNum = (LONG)Rd32(child.pBody);
        pf->lParDen = (LONG)Rd32(child.pBody + 4);
    }

    switch (entry.dwType) {
    case FOURCC_BE('a', 'v', 'c', '1'):
    case FOURCC_BE('a', 'v', 'c', '3'):
        if (!FindBox(entry.pBody + 78, entry.cbBody - 78, FOURCC_BE('a', 'v', 'c', 'C'),
            &child) || child.cbBody < 7) {
            _snprintf(pszError, cchError, "%s without avcC", pf->szCodec);
            return FALSE;
        }
        pf->dwCodec = MP4_CODEC_H264;
        pf->dwNalLengthSize = (child.pBody[4] & 3) + 1;
        pf->pConfig = (BYTE *)LocalAlloc(LMEM_FIXED, child.cbBody);
        if (pf->pConfig == NULL) return FALSE;
        memcpy(pf->pConfig, child.pBody, child.cbBody);
        pf->cbConfig = child.cbBody;
        return TRUE;

    case FOURCC_BE('m', 'p', '4', 'v'):
        if (!FindBox(entry.pBody + 78, entry.cbBody - 78, FOURCC_BE('e', 's', 'd', 's'),
            &child) || !ParseEsds(pf, child.pBody, child.cbBody, &dwObjectType)) {
            _snprintf(pszError, cchError, "mp4v without a usable esds");
            return FALSE;
        }
        if (dwObjectType == 0x20) {
            pf->dwCodec = MP4_CODEC_MP4V;
        } else if (dwObjectType >= 0x60 && dwObjectType <= 0x65) {
            pf->dwCodec = MP4_CODEC_MP2V;
        } else {
            _snprintf(pszError, cchError, "mp4v object type 0x%02x not supported",
                dwObjectType);
            return FALSE;
        }
        return TRUE;

    case FOURCC_BE('s', '2', '6', '3'):
    case FOURCC_BE('h', '2', '6', '3'):
        pf->dwCodec = MP4_CODEC_H263;
        return TRUE;
    }

    _snprintf(pszError, cchError, "video codec '%s' not supported", pf->szCodec);
    return FALSE;
}

static BOOL ParseStbl(MP4_FILE *pf, const BYTE *p, DWORD cb, char *pszError, DWORD cchError)
{
    BOX stsd, stts, ctts, stsc, stsz, stco, stss;
    BOOL fCtts, fStss, fCo64;
    DWORD n, i, j, k, fixedSize, nChunks, nStsc, chunk, sample;
    const BYTE *e;
    LONGLONG dts;

    if (!FindBox(p, cb, FOURCC_BE('s', 't', 's', 'd'), &stsd) ||
        !FindBox(p, cb, FOURCC_BE('s', 't', 't', 's'), &stts) ||
        !FindBox(p, cb, FOURCC_BE('s', 't', 's', 'c'), &stsc) ||
        !FindBox(p, cb, FOURCC_BE('s', 't', 's', 'z'), &stsz)) {
        _snprintf(pszError, cchError, "incomplete sample table (fragmented file?)");
        return FALSE;
    }
    fCo64 = FALSE;
    if (!FindBox(p, cb, FOURCC_BE('s', 't', 'c', 'o'), &stco)) {
        if (!FindBox(p, cb, FOURCC_BE('c', 'o', '6', '4'), &stco)) {
            _snprintf(pszError, cchError, "no chunk offsets");
            return FALSE;
        }
        fCo64 = TRUE;
    }
    fCtts = FindBox(p, cb, FOURCC_BE('c', 't', 't', 's'), &ctts);
    fStss = FindBox(p, cb, FOURCC_BE('s', 't', 's', 's'), &stss);

    if (!ParseStsd(pf, stsd.pBody, stsd.cbBody, pszError, cchError)) return FALSE;

    // Sizes
    if (stsz.cbBody < 12) goto bad;
    fixedSize = Rd32(stsz.pBody + 4);
    n = Rd32(stsz.pBody + 8);
    if (n == 0 || n > 10000000 || (fixedSize == 0 && stsz.cbBody < 12 + 4 * n)) goto bad;
    pf->pSamples = (MP4_SAMPLE *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, n * sizeof(MP4_SAMPLE));
    if (pf->pSamples == NULL) {
        _snprintf(pszError, cchError, "out of memory (%u samples)", n);
        return FALSE;
    }
    pf->nSamples = n;
    for (i = 0; i < n; i++) {
        pf->pSamples[i].cbSize = fixedSize ? fixedSize : Rd32(stsz.pBody + 12 + 4 * i);
        if (pf->pSamples[i].cbSize > pf->cbMaxSample) pf->cbMaxSample = pf->pSamples[i].cbSize;
        pf->pSamples[i].fKey = !fStss;
    }

    // Offsets: chunks (stco/co64) and samples per chunk (stsc)
    if (stco.cbBody < 8 || stsc.cbBody < 8) goto bad;
    nChunks = Rd32(stco.pBody + 4);
    nStsc = Rd32(stsc.pBody + 4);
    if (stco.cbBody < 8 + nChunks * (fCo64 ? 8 : 4) || stsc.cbBody < 8 + nStsc * 12) goto bad;
    sample = 0;
    for (j = 0; j < nStsc && sample < n; j++) {
        const BYTE *s = stsc.pBody + 8 + 12 * j;
        DWORD first = Rd32(s), perChunk = Rd32(s + 4);
        DWORD last = (j + 1 < nStsc) ? Rd32(s + 12) - 1 : nChunks;
        for (chunk = first; chunk <= last && chunk <= nChunks && sample < n; chunk++) {
            ULONGLONG off = fCo64 ? Rd64(stco.pBody + 8 + 8 * (chunk - 1)) :
                Rd32(stco.pBody + 8 + 4 * (chunk - 1));
            for (k = 0; k < perChunk && sample < n; k++) {
                pf->pSamples[sample].qwOffset = off;
                off += pf->pSamples[sample].cbSize;
                sample++;
            }
        }
    }
    if (sample < n) {
        _snprintf(pszError, cchError, "chunk table covers %u of %u samples", sample, n);
        return FALSE;
    }

    // Decode times (stts)
    if (stts.cbBody < 8) goto bad;
    k = Rd32(stts.pBody + 4);
    if (stts.cbBody < 8 + 8 * k) goto bad;
    dts = 0;
    sample = 0;
    for (j = 0; j < k && sample < n; j++) {
        DWORD count = Rd32(stts.pBody + 8 + 8 * j), delta = Rd32(stts.pBody + 12 + 8 * j);
        for (i = 0; i < count && sample < n; i++) {
            pf->pSamples[sample++].llDts = dts;
            dts += delta;
        }
    }

    // Composition offsets (ctts), signed in practice
    if (fCtts && ctts.cbBody >= 8) {
        k = Rd32(ctts.pBody + 4);
        if (ctts.cbBody >= 8 + 8 * k) {
            sample = 0;
            for (j = 0; j < k && sample < n; j++) {
                DWORD count = Rd32(ctts.pBody + 8 + 8 * j);
                LONG offset = (LONG)Rd32(ctts.pBody + 12 + 8 * j);
                for (i = 0; i < count && sample < n; i++)
                    pf->pSamples[sample++].lCtsOffset = offset;
            }
        }
    }

    // Key frames (stss, 1-based)
    if (fStss && stss.cbBody >= 8) {
        k = Rd32(stss.pBody + 4);
        e = stss.pBody + 8;
        for (j = 0; j < k && (DWORD)(e - stss.pBody) + 4 <= stss.cbBody; j++, e += 4) {
            DWORD s = Rd32(e);
            if (s >= 1 && s <= n) pf->pSamples[s - 1].fKey = TRUE;
        }
    }
    return TRUE;

bad:
    _snprintf(pszError, cchError, "corrupt sample table");
    return FALSE;
}

// First trak whose handler is 'vide'
static BOOL ParseMoov(MP4_FILE *pf, const BYTE *p, DWORD cb, char *pszError, DWORD cchError)
{
    const BYTE *q = p, *end = p + cb;
    BOX trak, mdia, hdlr, mdhd, minf, stbl, mvex, tkhd;

    if (FindBox(p, cb, FOURCC_BE('m', 'v', 'e', 'x'), &mvex)) {
        _snprintf(pszError, cchError, "fragmented MP4 (mvex) not supported: remux with "
            "\"ffmpeg -i in.mp4 -c copy -movflags +faststart out.mp4\"");
        return FALSE;
    }
    while (NextBox(&q, end, &trak)) {
        if (trak.dwType != FOURCC_BE('t', 'r', 'a', 'k')) continue;
        if (!FindBox(trak.pBody, trak.cbBody, FOURCC_BE('m', 'd', 'i', 'a'), &mdia)) continue;
        if (!FindBox(mdia.pBody, mdia.cbBody, FOURCC_BE('h', 'd', 'l', 'r'), &hdlr) ||
            hdlr.cbBody < 12 || Rd32(hdlr.pBody + 8) != FOURCC_BE('v', 'i', 'd', 'e')) {
            continue;
        }
        if (!FindBox(mdia.pBody, mdia.cbBody, FOURCC_BE('m', 'd', 'h', 'd'), &mdhd) ||
            mdhd.cbBody < 24) {
            continue;
        }
        pf->dwTimeScale = (mdhd.pBody[0] == 1) ? Rd32(mdhd.pBody + 20) : Rd32(mdhd.pBody + 12);
        if (pf->dwTimeScale == 0) pf->dwTimeScale = 1000;
        // tkhd width/height (16.16): the presentation size, which can differ
        // from the coded size for anamorphic video (version 1: 64-bit times)
        if (FindBox(trak.pBody, trak.cbBody, FOURCC_BE('t', 'k', 'h', 'd'), &tkhd)) {
            DWORD off = (tkhd.cbBody > 0 && tkhd.pBody[0] == 1) ? 88 : 76;
            if (tkhd.cbBody >= off + 8) {
                pf->dwDispWidth = Rd32(tkhd.pBody + off) >> 16;
                pf->dwDispHeight = Rd32(tkhd.pBody + off + 4) >> 16;
            }
        }
        if (!FindBox(mdia.pBody, mdia.cbBody, FOURCC_BE('m', 'i', 'n', 'f'), &minf) ||
            !FindBox(minf.pBody, minf.cbBody, FOURCC_BE('s', 't', 'b', 'l'), &stbl)) {
            continue;
        }
        return ParseStbl(pf, stbl.pBody, stbl.cbBody, pszError, cchError);
    }
    _snprintf(pszError, cchError, "no video track");
    return FALSE;
}

BOOL Mp4Open(MP4_FILE *pf, LPCWSTR pszPath, char *pszError, DWORD cchError)
{
    BYTE hdr[16];
    ULONGLONG qwPos = 0, qwSize, qwFile;
    DWORD dwType, dwHigh = 0, cbMoov;
    BYTE *pMoov = NULL;
    BOOL fOk = FALSE, fMoof = FALSE;

    memset(pf, 0, sizeof(*pf));
    pszError[0] = '\0';
    pf->hFile = CreateFile(pszPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (pf->hFile == INVALID_HANDLE_VALUE) {
        pf->hFile = NULL;
        _snprintf(pszError, cchError, "cannot open the file (error %u)", GetLastError());
        return FALSE;
    }
    qwFile = GetFileSize(pf->hFile, &dwHigh);
    qwFile |= (ULONGLONG)dwHigh << 32;

    // Top-level boxes: find moov (anywhere), notice moof
    while (qwPos + 8 <= qwFile) {
        if (!ReadAt(pf->hFile, qwPos, hdr, 16 <= qwFile - qwPos ? 16 : 8)) break;
        qwSize = Rd32(hdr);
        dwType = Rd32(hdr + 4);
        if (qwSize == 1) qwSize = Rd64(hdr + 8);
        else if (qwSize == 0) qwSize = qwFile - qwPos;
        if (qwSize < 8 || qwPos + qwSize > qwFile) break;

        if (dwType == FOURCC_BE('m', 'o', 'o', 'f')) fMoof = TRUE;
        if (dwType == FOURCC_BE('m', 'o', 'o', 'v') && pMoov == NULL) {
            if (qwSize > MAX_MOOV_BYTES) {
                _snprintf(pszError, cchError, "moov too large");
                goto done;
            }
            cbMoov = (DWORD)qwSize;
            pMoov = (BYTE *)LocalAlloc(LMEM_FIXED, cbMoov);
            if (pMoov == NULL || !ReadAt(pf->hFile, qwPos, pMoov, cbMoov)) {
                _snprintf(pszError, cchError, "cannot read moov (%u bytes)", cbMoov);
                goto done;
            }
        }
        qwPos += qwSize;
    }
    if (fMoof) {
        _snprintf(pszError, cchError, "fragmented MP4 (moof) not supported: remux with "
            "\"ffmpeg -i in.mp4 -c copy -movflags +faststart out.mp4\"");
        goto done;
    }
    if (pMoov == NULL) {
        _snprintf(pszError, cchError, "not an MP4 file (no moov)");
        goto done;
    }
    {
        BOX moov;
        const BYTE *p = pMoov;
        if (!NextBox(&p, pMoov + cbMoov, &moov)) {
            _snprintf(pszError, cchError, "bad moov");
            goto done;
        }
        fOk = ParseMoov(pf, moov.pBody, moov.cbBody, pszError, cchError);
    }

done:
    if (pMoov != NULL) LocalFree(pMoov);
    if (!fOk) Mp4Close(pf);
    return fOk;
}

void Mp4Close(MP4_FILE *pf)
{
    if (pf->hFile != NULL) CloseHandle(pf->hFile);
    if (pf->pConfig != NULL) LocalFree(pf->pConfig);
    if (pf->pSamples != NULL) LocalFree(pf->pSamples);
    memset(pf, 0, sizeof(*pf));
}

LONGLONG Mp4SamplePtsUs(const MP4_FILE *pf, DWORD i)
{
    LONGLONG t = pf->pSamples[i].llDts + pf->pSamples[i].lCtsOffset;
    return (t * 1000000) / pf->dwTimeScale;
}

LONGLONG Mp4SampleDtsUs(const MP4_FILE *pf, DWORD i)
{
    return (pf->pSamples[i].llDts * 1000000) / pf->dwTimeScale;
}

BOOL Mp4ReadSample(const MP4_FILE *pf, DWORD i, BYTE *pBuf)
{
    return ReadAt(pf->hFile, pf->pSamples[i].qwOffset, pBuf, pf->pSamples[i].cbSize);
}

DWORD Mp4AvcCToAnnexB(const BYTE *p, DWORD cb, BYTE *pOut, DWORD cbOut)
{
    DWORD pos = 6, out = 0, n, i, len;
    int set;

    if (cb < 7 || p[0] != 1) return 0;
    for (set = 0; set < 2; set++) {
        // SPS: count in the low 5 bits; PPS: count byte
        if (pos >= cb) return 0;
        n = (set == 0) ? (p[5] & 0x1F) : p[pos++];
        for (i = 0; i < n; i++) {
            if (pos + 2 > cb) return 0;
            len = Rd16(p + pos);
            pos += 2;
            if (pos + len > cb || out + 4 + len > cbOut) return 0;
            pOut[out++] = 0;
            pOut[out++] = 0;
            pOut[out++] = 0;
            pOut[out++] = 1;
            memcpy(pOut + out, p + pos, len);
            out += len;
            pos += len;
        }
    }
    return out;
}
