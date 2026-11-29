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
#include "vidinfo.h"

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
                // horizontal_size 12, vertical_size 12, aspect_ratio_information 4
                w = ((DWORD)q[1] << 4) | (q[2] >> 4);
                h = (((DWORD)q[2] & 0x0F) << 8) | q[3];
                code = q[4] >> 4;
                if (w == 0 || h == 0) return FALSE;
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
