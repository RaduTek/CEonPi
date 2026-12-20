//
// vidinfo.cpp - pixel aspect ratio from video bitstream headers (CEonPi)
//
// See vidinfo.h. Syntax from the standards: ITU-T H.264 7.3.2.1.1 (SPS) and
// E.1.1 (VUI, Table E-1 sample aspect ratios), ISO/IEC 13818-2 6.2.2.1
// (MPEG-2 sequence header, Table 6-3), ISO/IEC 14496-2 6.2.3 (MPEG-4
// video object layer, Table 6-12), SMPTE 421M 6.1 (VC-1 Advanced sequence
// header, Table 7 aspect ratios).
//
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <mmalwire.h>
#include <vidinfo.h>

// H.264 Table E-1 / VC-1 Table 7 (VC-1 uses entries 1..13)
static const BYTE s_sar[17][2] = {
    { 0, 0 }, { 1, 1 }, { 12, 11 }, { 10, 11 }, { 16, 11 }, { 40, 33 }, { 24, 11 },
    { 20, 11 }, { 32, 11 }, { 80, 33 }, { 18, 11 }, { 15, 11 }, { 64, 33 },
    { 160, 99 }, { 4, 3 }, { 3, 2 }, { 2, 1 }
};

typedef struct {
    const BYTE *p;
    DWORD cbBits;
    DWORD pos;
} BITS;

static DWORD GetBits(BITS *b, int n)
{
    DWORD v = 0;

    while (n-- > 0) {
        v <<= 1;
        if (b->pos < b->cbBits) v |= (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
        b->pos++;
    }
    return v;
}

static BOOL BitsLeft(const BITS *b)
{
    return b->pos < b->cbBits;
}

// Exp-Golomb
static DWORD Ue(BITS *b)
{
    int zeros = 0;

    while (BitsLeft(b) && GetBits(b, 1) == 0 && zeros < 31) zeros++;
    return ((1u << zeros) - 1) + GetBits(b, zeros);
}

static LONG Se(BITS *b)
{
    DWORD k = Ue(b);
    return (k & 1) ? (LONG)((k + 1) / 2) : -(LONG)(k / 2);
}

// Next start code 00 00 01 xx at or after *pPos; returns the byte after it
static const BYTE *NextStartCode(const BYTE *p, DWORD cb, DWORD *pPos)
{
    DWORD i;

    for (i = *pPos; i + 3 < cb; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            *pPos = i + 3;
            return p + i + 3;
        }
    }
    return NULL;
}

static void SetSar(DWORD idx, LONG *plNum, LONG *plDen)
{
    *plNum = s_sar[idx][0];
    *plDen = s_sar[idx][1];
}

//------------------------------------------------------------------------------
// H.264 SPS
//
static BOOL ParseH264Sps(const BYTE *pNal, DWORD cbNal, LONG *plNum, LONG *plDen)
{
    BYTE rbsp[512];
    DWORD cb = 0, i, zeros = 0, profile, chroma = 1, n, k;
    BITS b;

    // Emulation prevention: drop the 03 of every 00 00 03
    for (i = 1; i < cbNal && cb < sizeof(rbsp); i++) {
        if (zeros >= 2 && pNal[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = (pNal[i] == 0) ? zeros + 1 : 0;
        rbsp[cb++] = pNal[i];
    }
    b.p = rbsp;
    b.cbBits = cb * 8;
    b.pos = 0;

    profile = GetBits(&b, 8);
    GetBits(&b, 16);                    // constraint flags, level_idc
    Ue(&b);                             // seq_parameter_set_id
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        chroma = Ue(&b);
        if (chroma == 3) GetBits(&b, 1);    // separate_colour_plane_flag
        Ue(&b);                             // bit_depth_luma_minus8
        Ue(&b);                             // bit_depth_chroma_minus8
        GetBits(&b, 1);                     // qpprime_y_zero_transform_bypass
        if (GetBits(&b, 1)) {               // seq_scaling_matrix_present_flag
            n = (chroma == 3) ? 12 : 8;
            for (i = 0; i < n; i++) {
                if (GetBits(&b, 1)) {       // list present: skip its deltas
                    LONG last = 8, next = 8;
                    DWORD size = (i < 6) ? 16 : 64;
                    for (k = 0; k < size; k++) {
                        if (next != 0) next = (last + Se(&b) + 256) % 256;
                        if (next != 0) last = next;
                    }
                }
            }
        }
    }
    Ue(&b);                             // log2_max_frame_num_minus4
    n = Ue(&b);                         // pic_order_cnt_type
    if (n == 0) {
        Ue(&b);                         // log2_max_pic_order_cnt_lsb_minus4
    } else if (n == 1) {
        GetBits(&b, 1);                 // delta_pic_order_always_zero_flag
        Se(&b);                         // offset_for_non_ref_pic
        Se(&b);                         // offset_for_top_to_bottom_field
        k = Ue(&b);                     // num_ref_frames_in_pic_order_cnt_cycle
        for (i = 0; i < k && i < 256; i++) Se(&b);
    }
    Ue(&b);                             // max_num_ref_frames
    GetBits(&b, 1);                     // gaps_in_frame_num_value_allowed_flag
    Ue(&b);                             // pic_width_in_mbs_minus1
    Ue(&b);                             // pic_height_in_map_units_minus1
    if (!GetBits(&b, 1)) GetBits(&b, 1);    // frame_mbs_only, mb_adaptive_frame_field
    GetBits(&b, 1);                     // direct_8x8_inference_flag
    if (GetBits(&b, 1)) {               // frame_cropping_flag
        Ue(&b);
        Ue(&b);
        Ue(&b);
        Ue(&b);
    }
    if (!BitsLeft(&b) || !GetBits(&b, 1)) return FALSE;     // vui_parameters_present
    if (!GetBits(&b, 1)) return FALSE;                      // aspect_ratio_info_present
    n = GetBits(&b, 8);                                     // aspect_ratio_idc
    if (n == 255) {                                         // Extended_SAR
        *plNum = (LONG)GetBits(&b, 16);
        *plDen = (LONG)GetBits(&b, 16);
    } else if (n >= 1 && n <= 16) {
        SetSar(n, plNum, plDen);
    } else {
        return FALSE;
    }
    return BitsLeft(&b) && *plNum > 0 && *plDen > 0;
}

//------------------------------------------------------------------------------

BOOL VidParseAspect(DWORD dwEncoding, const BYTE *p, DWORD cb, LONG *plNum, LONG *plDen,
    char *pszWhat, DWORD cchWhat)
{
    DWORD pos = 0, w, h, code;
    const BYTE *q;
    BITS b;

    *plNum = 0;
    *plDen = 0;
    while ((q = NextStartCode(p, cb, &pos)) != NULL) {
        DWORD left = cb - pos;

        switch (dwEncoding) {
        case MMAL_ENCODING_H264:
            if (left >= 4 && (q[0] & 0x1F) == 7) {
                // The NAL ends at the next start code (or the data)
                DWORD end = pos, len;
                if (NextStartCode(p, cb, &end) != NULL) len = end - 3 - pos;
                else len = cb - pos;
                if (ParseH264Sps(q, len, plNum, plDen)) {
                    _snprintf(pszWhat, cchWhat, "H.264 SPS VUI");
                    return TRUE;
                }
                return FALSE;           // an SPS without aspect: square
            }
            break;

        case MMAL_ENCODING_MP2V:
            if (left >= 5 && q[0] == 0xB3) {
                DWORD posExt = pos;
                const BYTE *e;

                // horizontal_size 12, vertical_size 12, aspect_ratio_information 4
                w = ((DWORD)q[1] << 4) | (q[2] >> 4);
                h = (((DWORD)q[2] & 0x0F) << 8) | q[3];
                code = q[4] >> 4;
                if (w == 0 || h == 0) return FALSE;
                // MPEG-1 (no sequence_extension, start code B5 with
                // extension id 1, after the header) uses the same field for
                // a pixel shape table; the decoder takes both as MP2V. Only
                // MPEG-2's display aspect codes are used; MPEG-1 stays square.
                e = NextStartCode(p, cb, &posExt);
                if (e == NULL || cb - posExt < 2 || e[0] != 0xB5 || (e[1] >> 4) != 1) {
                    return FALSE;
                }
                // Display aspect ratio -> pixel aspect ratio for w x h
                if (code == 2) { *plNum = 4 * h; *plDen = 3 * w; }
                else if (code == 3) { *plNum = 16 * h; *plDen = 9 * w; }
                else if (code == 4) { *plNum = 221 * h; *plDen = 100 * w; }
                else { *plNum = 1; *plDen = 1; }
                _snprintf(pszWhat, cchWhat, "MPEG-2 sequence header (%ux%u, aspect code %u)",
                    w, h, code);
                return TRUE;
            }
            break;

        case MMAL_ENCODING_MP4V:
            if (left >= 4 && q[0] >= 0x20 && q[0] <= 0x2F) {
                b.p = q + 1;
                b.cbBits = (left - 1) * 8;
                b.pos = 0;
                GetBits(&b, 1);                 // random_accessible_vol
                GetBits(&b, 8);                 // video_object_type_indication
                if (GetBits(&b, 1)) GetBits(&b, 7);     // verid, priority
                code = GetBits(&b, 4);          // aspect_ratio_info
                if (code == 15) {
                    *plNum = (LONG)GetBits(&b, 8);
                    *plDen = (LONG)GetBits(&b, 8);
                } else if (code >= 1 && code <= 5) {
                    SetSar(code, plNum, plDen);
                } else {
                    return FALSE;
                }
                _snprintf(pszWhat, cchWhat, "MPEG-4 VOL header (aspect code %u)", code);
                return *plNum > 0 && *plDen > 0;
            }
            break;

        case MMAL_ENCODING_WVC1:
            if (left >= 8 && q[0] == 0x0F) {
                b.p = q + 1;
                b.cbBits = (left - 1) * 8;
                b.pos = 0;
                if (GetBits(&b, 2) != 3) return FALSE;  // profile: Advanced only
                GetBits(&b, 3 + 2 + 3 + 5 + 1);         // level .. postprocflag
                GetBits(&b, 24);                        // max coded width/height
                GetBits(&b, 6);                         // pulldown .. psf
                if (!GetBits(&b, 1)) return FALSE;      // display_ext
                GetBits(&b, 28);                        // display width/height
                if (!GetBits(&b, 1)) return FALSE;      // aspect_ratio_flag
                code = GetBits(&b, 4);
                if (code == 15) {
                    *plNum = (LONG)GetBits(&b, 8);
                    *plDen = (LONG)GetBits(&b, 8);
                } else if (code >= 1 && code <= 13) {
                    SetSar(code, plNum, plDen);
                } else {
                    return FALSE;
                }
                _snprintf(pszWhat, cchWhat, "VC-1 sequence header (aspect code %u)", code);
                return *plNum > 0 && *plDen > 0;
            }
            break;

        default:
            return FALSE;
        }
    }
    return FALSE;
}

//------------------------------------------------------------------------------
// MP4 / MOV header (ISO/IEC 14496-12: moov, trak, tkhd, mdia, hdlr, minf,
// stbl, stsd and the visual sample entry; 14496-15: avcC; pasp)
//

#define BOX4(a, b, c, d)    (((DWORD)(a) << 24) | ((DWORD)(b) << 16) | ((DWORD)(c) << 8) | (DWORD)(d))
#define MP4_MAX_MOOV        (16 * 1024 * 1024)

static DWORD Be32(const BYTE *p)
{
    return ((DWORD)p[0] << 24) | ((DWORD)p[1] << 16) | ((DWORD)p[2] << 8) | p[3];
}

static DWORD Be16(const BYTE *p)
{
    return ((DWORD)p[0] << 8) | p[1];
}

// The first child box of the given type in p[0..cb); its body (after the
// header) in *ppBody / *pcbBody
static BOOL FindChildBox(const BYTE *p, DWORD cb, DWORD dwType, const BYTE **ppBody,
    DWORD *pcbBody)
{
    DWORD pos = 0, size, hdr;

    while (pos + 8 <= cb) {
        size = Be32(p + pos);
        hdr = 8;
        if (size == 1) {
            // 64-bit size: boxes inside moov never need it, but skip them right
            if (pos + 16 > cb || Be32(p + pos + 8) != 0) return FALSE;
            size = Be32(p + pos + 12);
            hdr = 16;
        } else if (size == 0) {
            size = cb - pos;
        }
        if (size < hdr || size > cb - pos) return FALSE;
        if (Be32(p + pos + 4) == dwType) {
            *ppBody = p + pos + hdr;
            *pcbBody = size - hdr;
            return TRUE;
        }
        pos += size;
    }
    return FALSE;
}

static BOOL ReadAt(HANDLE h, ULONGLONG off, void *pBuf, DWORD cb)
{
    LONG lHigh = (LONG)(off >> 32);
    DWORD cbRead = 0;

    if (SetFilePointer(h, (LONG)(DWORD)off, &lHigh, FILE_BEGIN) == 0xFFFFFFFF &&
        GetLastError() != NO_ERROR) {
        return FALSE;
    }
    return ReadFile(h, pBuf, cb, &cbRead, NULL) && cbRead == cb;
}

// Reads the moov box into a LocalAlloc'd buffer (the body, without header)
static BYTE *ReadMoov(LPCWSTR pszFile, DWORD *pcbMoov)
{
    HANDLE h;
    BYTE hdr[16], *pMoov = NULL;
    ULONGLONG off = 0, size, fileSize;
    DWORD dwHigh = 0, dwLow, type, n = 0;

    h = CreateFile(pszFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
        OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    dwLow = GetFileSize(h, &dwHigh);
    fileSize = ((ULONGLONG)dwHigh << 32) | dwLow;

    while (off + 8 <= fileSize && n++ < 64) {
        if (!ReadAt(h, off, hdr, 8)) break;
        size = Be32(hdr);
        type = Be32(hdr + 4);
        // Only plausible top-level boxes: anything else is not an MP4 file
        if (type != BOX4('f','t','y','p') && type != BOX4('m','o','o','v') &&
            type != BOX4('m','d','a','t') && type != BOX4('f','r','e','e') &&
            type != BOX4('s','k','i','p') && type != BOX4('w','i','d','e') &&
            type != BOX4('u','u','i','d') && type != BOX4('p','n','o','t') &&
            type != BOX4('m','e','t','a') && type != BOX4('p','d','i','n')) {
            break;
        }
        if (size == 1) {
            if (!ReadAt(h, off + 8, hdr + 8, 8)) break;
            size = ((ULONGLONG)Be32(hdr + 8) << 32) | Be32(hdr + 12);
            if (size < 16) break;
            if (type == BOX4('m','o','o','v')) break;   // a 64-bit moov: not handled
        } else if (size == 0) {
            size = fileSize - off;
        } else if (size < 8) {
            break;
        }
        if (type == BOX4('m','o','o','v')) {
            if (size - 8 > MP4_MAX_MOOV) break;
            pMoov = (BYTE *)LocalAlloc(LMEM_FIXED, (DWORD)(size - 8));
            if (pMoov != NULL && !ReadAt(h, off + 8, pMoov, (DWORD)(size - 8))) {
                LocalFree(pMoov);
                pMoov = NULL;
            }
            if (pMoov != NULL) *pcbMoov = (DWORD)(size - 8);
            break;
        }
        off += size;
    }
    CloseHandle(h);
    return pMoov;
}

BOOL VidMp4Aspect(LPCWSTR pszFile, LONG *plNum, LONG *plDen, char *pszWhat, DWORD cchWhat)
{
    BYTE *pMoov;
    DWORD cbMoov = 0, pos = 0, size;
    BOOL fFound = FALSE;

    *plNum = 0;
    *plDen = 0;
    if (pszFile == NULL || (pMoov = ReadMoov(pszFile, &cbMoov)) == NULL) return FALSE;

    // Each trak: the first one whose handler is 'vide'
    while (!fFound && pos + 8 <= cbMoov) {
        const BYTE *trak = pMoov + pos + 8, *mdia, *hdlr, *minf, *stbl, *stsd, *tkhd, *entry;
        DWORD cbTrak, cbMdia, cbHdlr, cbMinf, cbStbl, cbStsd, cbTkhd, cbEntry, codedW, codedH;
        DWORD dispW = 0, dispH = 0, q;
        LONG lNum = 0, lDen = 0;

        size = Be32(pMoov + pos);
        if (size < 8 || size > cbMoov - pos) break;
        cbTrak = size - 8;
        pos += size;
        if (Be32(trak - 4) != BOX4('t','r','a','k')) continue;
        if (!FindChildBox(trak, cbTrak, BOX4('m','d','i','a'), &mdia, &cbMdia) ||
            !FindChildBox(mdia, cbMdia, BOX4('h','d','l','r'), &hdlr, &cbHdlr) ||
            cbHdlr < 12 || Be32(hdlr + 8) != BOX4('v','i','d','e')) {
            continue;
        }
        if (!FindChildBox(mdia, cbMdia, BOX4('m','i','n','f'), &minf, &cbMinf) ||
            !FindChildBox(minf, cbMinf, BOX4('s','t','b','l'), &stbl, &cbStbl) ||
            !FindChildBox(stbl, cbStbl, BOX4('s','t','s','d'), &stsd, &cbStsd) ||
            cbStsd < 16) {
            break;
        }
        // First sample entry: size, type, then the visual sample entry
        // fields; width/height at +32, child boxes from +86
        entry = stsd + 8;
        cbEntry = Be32(entry);
        if (cbEntry < 86 || cbEntry > cbStsd - 8) break;
        codedW = Be16(entry + 32);
        codedH = Be16(entry + 34);

        // tkhd presentation size (16.16 fixed point), version 0 or 1
        if (FindChildBox(trak, cbTrak, BOX4('t','k','h','d'), &tkhd, &cbTkhd)) {
            DWORD off = (tkhd[0] == 1) ? 88 : 76;
            if (cbTkhd >= off + 8) {
                dispW = Be32(tkhd + off) >> 16;
                dispH = Be32(tkhd + off + 4) >> 16;
            }
        }

        // 'pasp' first (what players use), then the SPS VUI
        {
            const BYTE *body;
            DWORD cbBody;
            if (FindChildBox(entry + 86, cbEntry - 86, BOX4('p','a','s','p'), &body, &cbBody) &&
                cbBody >= 8 && Be32(body) > 0 && Be32(body + 4) > 0) {
                *plNum = (LONG)Be32(body);
                *plDen = (LONG)Be32(body + 4);
                _snprintf(pszWhat, cchWhat, "MP4 'pasp' box");
                fFound = TRUE;
            }
            if (!fFound &&
                FindChildBox(entry + 86, cbEntry - 86, BOX4('a','v','c','C'), &body, &cbBody) &&
                cbBody > 8 && (body[5] & 0x1F) > 0) {
                // avcC: version, profile, compatibility, level, length size,
                // SPS count, then 16-bit length + SPS
                DWORD cbSps = Be16(body + 6);
                BYTE annexB[4 + 512];
                if (cbSps > 0 && cbSps <= 512 && 8 + cbSps <= cbBody) {
                    annexB[0] = annexB[1] = annexB[2] = 0;
                    annexB[3] = 1;
                    memcpy(annexB + 4, body + 8, cbSps);
                    if (VidParseAspect(MMAL_ENCODING_H264, annexB, 4 + cbSps, &lNum, &lDen,
                        pszWhat, cchWhat)) {
                        *plNum = lNum;
                        *plDen = lDen;
                        q = (DWORD)strlen(pszWhat);
                        if (q + 16 < cchWhat) strcat(pszWhat, " (MP4 avcC)");
                        fFound = TRUE;
                    }
                }
            }
        }
        // Last resort: tkhd shown at another shape than coded
        if (!fFound && dispW > 0 && dispH > 0 && codedW > 0 && codedH > 0 &&
            dispW * codedH != dispH * codedW) {
            *plNum = (LONG)(dispW * codedH);
            *plDen = (LONG)(dispH * codedW);
            _snprintf(pszWhat, cchWhat, "MP4 'tkhd' size %ux%u (coded %ux%u)", dispW, dispH,
                codedW, codedH);
            fFound = TRUE;
        }
        break;      // only the first video track
    }

    LocalFree(pMoov);
    return fFound;
}

//------------------------------------------------------------------------------
// H.264 codec data in a DirectShow format block
//

// One SPS (without start code) -> its aspect, through the Annex B parser
static BOOL SpsAspect(const BYTE *pSps, DWORD cbSps, LONG *plNum, LONG *plDen, char *pszWhat,
    DWORD cchWhat)
{
    BYTE annexB[4 + 512];

    if (cbSps < 4 || cbSps > 512 || (pSps[0] & 0x1F) != 7) return FALSE;
    annexB[0] = annexB[1] = annexB[2] = 0;
    annexB[3] = 1;
    memcpy(annexB + 4, pSps, cbSps);
    return VidParseAspect(MMAL_ENCODING_H264, annexB, 4 + cbSps, plNum, plDen, pszWhat, cchWhat);
}

BOOL VidH264ConfigAspect(const BYTE *p, DWORD cb, LONG *plNum, LONG *plDen, char *pszWhat,
    DWORD cchWhat)
{
    DWORD pos, i, n;

    *plNum = 0;
    *plDen = 0;
    if (p == NULL || cb < 5) return FALSE;

    // avcC: version 1, profile, compatibility, level, length size, SPS count,
    // then 16-bit length + SPS
    if (p[0] == 1 && cb >= 8 && (p[5] & 0x1F) > 0) {
        n = ((DWORD)p[6] << 8) | p[7];
        if (8 + n <= cb && SpsAspect(p + 8, n, plNum, plDen, pszWhat, cchWhat)) return TRUE;
    }

    // Annex B: a start code anywhere
    for (i = 0; i + 3 < cb; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            return VidParseAspect(MMAL_ENCODING_H264, p, cb, plNum, plDen, pszWhat, cchWhat);
        }
    }

    // 2-byte length-prefixed NAL units (MPEG2VIDEOINFO dwSequenceHeader, AVC1)
    for (pos = 0; pos + 2 < cb; pos += 2 + n) {
        n = ((DWORD)p[pos] << 8) | p[pos + 1];
        if (n == 0 || pos + 2 + n > cb) break;
        if ((p[pos + 2] & 0x1F) == 7) {
            return SpsAspect(p + pos + 2, n, plNum, plDen, pszWhat, cchWhat);
        }
    }
    return FALSE;
}
