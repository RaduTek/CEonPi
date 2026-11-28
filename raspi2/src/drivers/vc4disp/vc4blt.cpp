//
// vc4blt.cpp - vc4disp's own software blits (CEonPi)
//
// GPE's emulation (gpe.lib) has fast routines for most 16 bpp blits once
// FastBlt is on, but three common cases still fall to its generic
// pixel-by-pixel path (about 2 Mpix/s, measured with gdibench):
//
//   32 bpp -> RGB565 SRCCOPY  (32 bpp DIBs without an alpha mask)
//   24 bpp -> RGB565 SRCCOPY  (24 bpp DIBs: images, IE page content)
//   DSTINVERT on 16 bpp       (selection highlights, caret, focus)
//
// SelectDriverBlt (called at the end of BltPrepare) points pBlt at one of
// the routines below when the blit qualifies. Like gpe.lib's routines they
// work on the clipped prclDst / prclSrc GPE passes for each clip rectangle.
//
// The 24/32 bpp routines assume the source pixel is 0x00RRGGBB (byte order
// B, G, R in memory, as in standard DIBs) and the destination is RGB565.
// Before using them, ConverterIs888To565 checks that GPE's own colour
// converter for this blit maps a set of probe colours exactly that way, so
// any other layout (BGR palettes, 555 destinations, ...) keeps the generic
// path. Conversion truncates each channel, as gpe.lib's
// Blt_NoStretch_NoTrans_32To16at565 does.
//
// Registry value DriverBlt=0 turns these routines off (for comparison).
// A 32 bpp screen (BSP_VID32) has its own routines, at the end of the file.
//
// Alpha blending (AlphaBlend, the XAML renderer, the window compositor):
// gpe.lib's FastBlt routines (Blt_NoStretch_Alpha_32To16at565,
// Blt_NoStretch_Alpha_16To16, emulrotate\fastblt.cpp) widen every pixel to
// 8 bits per channel, blend there with several branches and a dither, and
// narrow it again: about 4-6 Mpix/s on the ARM1176 (gdibench AlphaP 3862,
// AlphaC 5954 kpix/s). BltAlpha32To565 and BltAlpha565To565 blend directly
// in RGB565 instead: the pixel is spread to 0x07E0F81F form (green in the
// top half, red and blue in the bottom half, gaps between the channels), so
// one multiply by a 0..32 weight blends all three channels at once. Same
// selection conditions and the same blend (premultiplied source alpha,
// constant alpha applied to the whole source pixel first) as those FastBlt
// routines, which they replace; alpha is quantized to 32 levels and there
// is no dither, so results can differ from FastBlt's by 1-2 565 steps
// (rarely 3 with per-pixel plus constant alpha; checked in a host-side model,
// not on hardware). Off unless registry DriverAlpha=1 (untested on hardware).
//
#define DDI 1
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <gpe.h>
#include "vc4disp.h"

//------------------------------------------------------------------------------
// Pixel conversions

static __inline WORD Px32To565(DWORD p)
{
    return (WORD)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x001F));
}

static __inline WORD Px24To565(const BYTE *p)
{
    // p[0] = blue, p[1] = green, p[2] = red
    return (WORD)(((p[2] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[0] >> 3));
}

//------------------------------------------------------------------------------
// RGB565 blending helpers
//
// Spread form: green in bits 21-26, red in 11-15, blue in 0-4. A channel
// multiplied by a weight of at most 32 stays inside its own field plus the
// gap above it (green up to bit 31), so a sum of weighted terms whose
// weights add up to 32 never carries into the next channel.

#define SPREAD_MASK     0x07E0F81F
#define SPREAD_ROUND    0x02008010      // 16 in each channel: rounds the >> 5
#define SPREAD_CARRY    0x08010020      // the bit above each channel

static __inline DWORD Spread565(DWORD c)
{
    return (c | (c << 16)) & SPREAD_MASK;
}

static __inline WORD Pack565(DWORD s)
{
    s &= SPREAD_MASK;
    return (WORD)(s | (s >> 16));
}

// 0..255 alpha -> 0..32 weight
static __inline DWORD AlphaWeight(DWORD a)
{
    return (a + 4) >> 3;
}

// Clamps channels that carried past their maximum (a source that is not
// properly premultiplied); FastBlt saturates the same way
static DWORD SaturateSpread(DWORD r)
{
    if (r & 0x00000020) r = (r & ~0x0000003F) | 0x0000001F;
    if (r & 0x00010000) r = (r & ~0x0001F800) | 0x0000F800;
    if (r & 0x08000000) r = (r & ~0x0FE00000) | 0x07E00000;
    return r;
}

//------------------------------------------------------------------------------
//
//  Functions:  IsSurface565, IsSurfaceArgb
//
//  The colour masks GPE stored for the surface (SetSurfaceFormat), as
//  FastBlt's IsSurface_R5_G6_B5 / IsSurface_A8_R8_G8_B8 check them.
//
static BOOL IsSurface565(GPESurf *pSurf)
{
    GPEFormat *pFormat;

    if (pSurf == NULL || pSurf->Format() != gpe16Bpp) return FALSE;
    pFormat = pSurf->FormatPtr();
    return pFormat != NULL && pFormat->m_PaletteEntries == 3 &&
        pFormat->m_pPalette[0] == 0xF800 &&
        pFormat->m_pPalette[1] == 0x07E0 &&
        pFormat->m_pPalette[2] == 0x001F;
}

static BOOL IsSurfaceArgb(GPESurf *pSurf)
{
    GPEFormat *pFormat;

    if (pSurf == NULL || pSurf->Format() != gpe32Bpp) return FALSE;
    pFormat = pSurf->FormatPtr();
    return pFormat != NULL && pFormat->m_PaletteEntries == 4 &&
        pFormat->m_pPalette[0] == 0x00FF0000 &&
        pFormat->m_pPalette[1] == 0x0000FF00 &&
        pFormat->m_pPalette[2] == 0x000000FF &&
        pFormat->m_pPalette[3] == 0xFF000000;
}

// TRUE if the blit carries a real blend function (FastBlt's IsAlphaBlend)
static __inline BOOL HasBlendFunction(const GPEBltParms *pParms)
{
    return memcmp(&pParms->blendFunction, &g_NullBlendFunction,
        sizeof(BLENDFUNCTION)) != 0;
}

//------------------------------------------------------------------------------
//
//  Function:  ConverterIs888To565
//
//  TRUE if the blit's colour converter maps 0x00RRGGBB to RGB565 by
//  truncation, checked on probe colours that pin down each channel's
//  position and width.
//
static BOOL ConverterIs888To565(GPEBltParms *pParms)
{
    static const ULONG s_in[] = {
        0x00FF0000, 0x0000FF00, 0x000000FF, 0x00800000,
        0x00008000, 0x00000080, 0x00FFFFFF, 0x00000000
    };
    static const ULONG s_out[] = {
        0xF800, 0x07E0, 0x001F, 0x8000,
        0x0400, 0x0010, 0xFFFF, 0x0000
    };
    int i;

    if (pParms->pColorConverter == NULL || pParms->pConvert == NULL) {
        return FALSE;
    }
    for (i = 0; i < (int)(sizeof(s_in) / sizeof(s_in[0])); i++) {
        if ((pParms->pColorConverter->*(pParms->pConvert))(s_in[i]) != s_out[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

//------------------------------------------------------------------------------
//
//  Function:  IsOrdered
//
static __inline BOOL IsOrdered(const RECTL *pRect)
{
    return pRect != NULL && pRect->left <= pRect->right &&
        pRect->top <= pRect->bottom;
}

//------------------------------------------------------------------------------
//
//  Method:  SelectDriverBlt
//
//  Called at the end of BltPrepare: replaces pBlt with one of our routines
//  when the blit is one they handle.
//
VOID Vc4GPE::SelectDriverBlt(GPEBltParms *pParms)
{
    // Large screen-to-screen copies and screen fills go to the DMA engine
    if (DmaSelect(pParms)) return;

    // 32 bpp destinations (BSP_VID32 desktop): their own set of routines
    if (pParms->pDst != NULL && pParms->pDst->Format() == gpe32Bpp) {
        if (m_fDriverBlt) SelectDriverBlt32(pParms);
        return;
    }

    // Unstretched alpha blends onto RGB565: the conditions of FastBlt's
    // CanUse_Blt_NoStretch_Alpha_32To16at565 / _16To16
    if (m_fDriverAlpha &&
        (pParms->bltFlags & (BLT_TRANSPARENT | BLT_STRETCH | BLT_ALPHABLEND)) ==
            BLT_ALPHABLEND &&
        HasBlendFunction(pParms) &&
        pParms->blendFunction.BlendOp == AC_SRC_OVER &&
        pParms->rop4 == 0xCCCC &&
        pParms->pDst != NULL &&
        pParms->pSrc != NULL &&
        pParms->pBrush == NULL &&
        pParms->pMask == NULL &&
        pParms->pLookup == NULL &&
        pParms->xPositive && pParms->yPositive &&
        !pParms->pDst->IsRotate() && !pParms->pSrc->IsRotate() &&
        IsOrdered(pParms->prclDst) && IsOrdered(pParms->prclSrc) &&
        IsSurface565(pParms->pDst)
    ) {
        if (IsSurfaceArgb(pParms->pSrc)) {
            pParms->pBlt =
                (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltAlpha32To565;
        } else if (IsSurface565(pParms->pSrc) &&
                   pParms->pSrc != pParms->pDst &&
                   pParms->pConvert == NULL) {
            pParms->pBlt =
                (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltAlpha565To565;
        }
        return;
    }

    if (!m_fDriverBlt) return;

    // Common conditions: plain (no stretch, transparency, alpha or mask)
    // blit to an unrotated 16 bpp surface
    if ((pParms->bltFlags & (BLT_TRANSPARENT | BLT_STRETCH | BLT_ALPHABLEND)) ||
        pParms->pMask != NULL ||
        pParms->pDst == NULL ||
        pParms->pDst->Format() != gpe16Bpp ||
        pParms->pDst->IsRotate() ||
        !IsOrdered(pParms->prclDst)
    ) {
        return;
    }

    if (pParms->rop4 == 0x5555) {
        // DSTINVERT: no source, no brush
        pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltInvert16;
        return;
    }

    if (pParms->rop4 == 0xCCCC &&
        pParms->pSrc != NULL &&
        pParms->pSrc != pParms->pDst &&
        !pParms->pSrc->IsRotate() &&
        pParms->pBrush == NULL &&
        pParms->pLookup == NULL &&
        IsOrdered(pParms->prclSrc) &&
        (pParms->pSrc->Format() == gpe32Bpp ||
         pParms->pSrc->Format() == gpe24Bpp) &&
        ConverterIs888To565(pParms)
    ) {
        if (pParms->pSrc->Format() == gpe32Bpp) {
            pParms->pBlt =
                (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltCopy32To565;
        } else {
            pParms->pBlt =
                (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltCopy24To565;
        }
    }
}

//------------------------------------------------------------------------------
//
//  Method:  BltCopy32To565
//
//  SRCCOPY from 0x00RRGGBB (alpha byte ignored) to RGB565. Writes two
//  pixels per 32-bit store where the destination is aligned.
//
SCODE Vc4GPE::BltCopy32To565(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 2;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 4;
    int x, y;

    for (y = 0; y < height; y++) {
        WORD *pD = (WORD*)pDstRow;
        const DWORD *pS = (const DWORD*)pSrcRow;

        x = 0;
        if (((ULONG)pD & 2) && x < width) {
            *pD++ = Px32To565(*pS++);
            x++;
        }
        for (; x + 1 < width; x += 2) {
            *(DWORD*)pD = (DWORD)Px32To565(pS[0]) | ((DWORD)Px32To565(pS[1]) << 16);
            pD += 2;
            pS += 2;
        }
        if (x < width) {
            *pD = Px32To565(*pS);
        }

        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltCopy24To565
//
//  SRCCOPY from 24 bpp (bytes B, G, R) to RGB565.
//
SCODE Vc4GPE::BltCopy24To565(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 2;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 3;
    int x, y;

    for (y = 0; y < height; y++) {
        WORD *pD = (WORD*)pDstRow;
        const BYTE *pS = pSrcRow;

        x = 0;
        if (((ULONG)pD & 2) && x < width) {
            *pD++ = Px24To565(pS);
            pS += 3;
            x++;
        }
        for (; x + 1 < width; x += 2) {
            *(DWORD*)pD = (DWORD)Px24To565(pS) | ((DWORD)Px24To565(pS + 3) << 16);
            pD += 2;
            pS += 6;
        }
        if (x < width) {
            *pD = Px24To565(pS);
        }

        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltInvert16
//
//  DSTINVERT on a 16 bpp surface: every bit of every pixel flips, whatever
//  the colour masks are.
//
SCODE Vc4GPE::BltInvert16(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 2;
    int x, y;

    for (y = 0; y < height; y++) {
        WORD *pD = (WORD*)pDstRow;

        x = 0;
        if (((ULONG)pD & 2) && x < width) {
            *pD++ ^= 0xFFFF;
            x++;
        }
        for (; x + 1 < width; x += 2) {
            *(DWORD*)pD ^= 0xFFFFFFFF;
            pD += 2;
        }
        if (x < width) {
            *pD ^= 0xFFFF;
        }

        pDstRow += dstStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltAlpha32To565
//
//  AlphaBlend (AC_SRC_OVER) from 32 bpp ARGB onto RGB565, no stretch.
//  AC_SRC_ALPHA: the source is premultiplied, dst = src + dst * (1 - a);
//  a constant alpha below 255 first scales the whole source pixel (colour
//  and alpha). Without AC_SRC_ALPHA: dst = src * c + dst * (1 - c).
//
SCODE Vc4GPE::BltAlpha32To565(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 2;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 4;
    DWORD constAlpha = pParms->blendFunction.SourceConstantAlpha;
    DWORD cw = AlphaWeight(constAlpha);
    BOOL fPerPixel = (pParms->blendFunction.AlphaFormat & AC_SRC_ALPHA) != 0;
    int x, y;

    if (constAlpha == 0) return S_OK;

    for (y = 0; y < height; y++) {
        WORD *pD = (WORD*)pDstRow;
        const DWORD *pS = (const DWORD*)pSrcRow;

        if (fPerPixel && constAlpha == 255) {
            // Per-pixel alpha only (the common case)
            for (x = 0; x < width; x++) {
                DWORD p = pS[x];
                DWORD a = p >> 24;
                DWORD r;

                if (a == 0) continue;
                if (a == 255) {
                    pD[x] = Px32To565(p);
                    continue;
                }
                r = Spread565(Px32To565(p)) +
                    (((Spread565(pD[x]) * (32 - AlphaWeight(a)) +
                       SPREAD_ROUND) >> 5) & SPREAD_MASK);
                if (r & SPREAD_CARRY) r = SaturateSpread(r);
                pD[x] = Pack565(r);
            }
        } else if (fPerPixel) {
            // Per-pixel and constant alpha: scale the source first
            for (x = 0; x < width; x++) {
                DWORD p = pS[x];
                DWORD a = p >> 24;
                DWORD s, r;

                if (a == 0) continue;
                s = ((Spread565(Px32To565(p)) * cw + SPREAD_ROUND) >> 5) &
                    SPREAD_MASK;
                a = a * constAlpha + 128;
                a = (a + (a >> 8)) >> 8;            // a * c / 255
                r = s + (((Spread565(pD[x]) * (32 - AlphaWeight(a)) +
                           SPREAD_ROUND) >> 5) & SPREAD_MASK);
                if (r & SPREAD_CARRY) r = SaturateSpread(r);
                pD[x] = Pack565(r);
            }
        } else {
            // Constant alpha only: a weighted mix, weights add up to 32
            for (x = 0; x < width; x++) {
                pD[x] = Pack565(
                    (Spread565(Px32To565(pS[x])) * cw +
                     Spread565(pD[x]) * (32 - cw) + SPREAD_ROUND) >> 5);
            }
        }

        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltAlpha565To565
//
//  AlphaBlend (AC_SRC_OVER) from RGB565 onto RGB565 (different surfaces), no
//  stretch: constant alpha only, dst = src * c + dst * (1 - c). A 16 bpp
//  source has no alpha channel; like FastBlt, AC_SRC_ALPHA is ignored.
//
SCODE Vc4GPE::BltAlpha565To565(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 2;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 2;
    DWORD constAlpha = pParms->blendFunction.SourceConstantAlpha;
    DWORD cw = AlphaWeight(constAlpha);
    int x, y;

    if (constAlpha == 0) return S_OK;

    for (y = 0; y < height; y++) {
        WORD *pD = (WORD*)pDstRow;
        const WORD *pS = (const WORD*)pSrcRow;

        if (cw == 32) {
            memcpy(pD, pS, width * 2);
        } else {
            for (x = 0; x < width; x++) {
                pD[x] = Pack565(
                    (Spread565(pS[x]) * cw + Spread565(pD[x]) * (32 - cw) +
                     SPREAD_ROUND) >> 5);
            }
        }

        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//==============================================================================
//
//  32 bpp screen (BSP_VID32 desktop). FastBlt's routines all target RGB565,
//  so at 32 bpp gpe.lib's generic path handled DSTINVERT, 24/16 bpp uploads,
//  transparent copies and alpha blends at 1-2 Mpix/s (gdibench, 2026-11-29).
//  These routines cover them for a destination with 0x00RRGGBB colour masks.
//
//  The top byte of every pixel they write is VC4_PX32_OPAQUE: the framebuffer
//  ignores alpha today (OAL alpha mode 2), and the hole-poking stages will
//  give that byte a meaning over the video plane. Invert keeps it as it is.
//  Blending works in 8 bits per channel on two channels at once (red and
//  blue in one DWORD, 16 bits apart), dividing by 255 with rounding.
//
//  Registry DriverBlt=0 turns them off, like the RGB565 routines.
//
#define VC4_PX32_OPAQUE     0x00000000
#define PX32_RGB            0x00FFFFFF
#define PX32_RB             0x00FF00FF

// x / 255 for every 16-bit lane of t (each lane at most 255 * 255 + 128),
// rounded; the result is in the low byte of each lane
static __inline DWORD Div255Lanes(DWORD t)
{
    return ((t + ((t >> 8) & PX32_RB)) >> 8) & PX32_RB;
}

// RGB565 -> 0x00RRGGBB, low bits filled by replicating the high ones (so
// white stays white)
static __inline DWORD Px565To32(DWORD c)
{
    DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;

    return (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) |
        ((b << 3) | (b >> 2));
}

// dst * (255 - a) / 255 + src, per channel, saturating (premultiplied
// "over"; a source that is not properly premultiplied clamps at 255)
static __inline DWORD Over32(DWORD s, DWORD d, DWORD a)
{
    DWORD ia = 255 - a;
    DWORD rb = Div255Lanes((d & PX32_RB) * ia + 0x00800080) + (s & PX32_RB);
    DWORD g = (((d >> 8) & 0xFF) * ia + 128);

    g = ((g + (g >> 8)) >> 8) + ((s >> 8) & 0xFF);
    if (rb & 0x01000100) {
        if (rb & 0x00000100) rb |= 0x000000FF;
        if (rb & 0x01000000) rb |= 0x00FF0000;
        rb &= PX32_RB;
    }
    if (g > 0xFF) g = 0xFF;
    return VC4_PX32_OPAQUE | rb | (g << 8);
}

// (src * c + dst * (255 - c)) / 255 per colour channel
static __inline DWORD Mix32(DWORD s, DWORD d, DWORD c)
{
    DWORD ic = 255 - c;
    DWORD rb = Div255Lanes((s & PX32_RB) * c + (d & PX32_RB) * ic + 0x00800080);
    DWORD g = ((s >> 8) & 0xFF) * c + ((d >> 8) & 0xFF) * ic + 128;

    g = (g + (g >> 8)) >> 8;
    return VC4_PX32_OPAQUE | rb | (g << 8);
}

// The whole pixel (colour and alpha) times c / 255
static __inline DWORD Scale32(DWORD s, DWORD c)
{
    DWORD rb = Div255Lanes((s & PX32_RB) * c + 0x00800080);
    DWORD ag = Div255Lanes(((s >> 8) & PX32_RB) * c + 0x00800080);

    return rb | (ag << 8);
}

//------------------------------------------------------------------------------
//
//  Function:  IsSurfaceX888
//
//  32 bpp with red, green and blue at 0x00FF0000 / 0x0000FF00 / 0x000000FF
//  (an alpha mask may follow, as in ARGB DIBs).
//
static BOOL IsSurfaceX888(GPESurf *pSurf)
{
    GPEFormat *pFormat;

    if (pSurf == NULL || pSurf->Format() != gpe32Bpp) return FALSE;
    pFormat = pSurf->FormatPtr();
    return pFormat != NULL && pFormat->m_PaletteEntries >= 3 &&
        pFormat->m_pPalette[0] == 0x00FF0000 &&
        pFormat->m_pPalette[1] == 0x0000FF00 &&
        pFormat->m_pPalette[2] == 0x000000FF;
}

//------------------------------------------------------------------------------
//
//  Function:  ConverterIsIdentity888
//
//  TRUE if the blit needs no colour conversion for 0x00RRGGBB values: no
//  converter, or one that maps probe colours to themselves (24 bpp sources).
//
static BOOL ConverterIsIdentity888(GPEBltParms *pParms)
{
    static const ULONG s_in[] = {
        0x00FF0000, 0x0000FF00, 0x000000FF, 0x00800000,
        0x00008000, 0x00000080, 0x00FFFFFF, 0x00123456
    };
    int i;

    if (pParms->pConvert == NULL) return TRUE;
    if (pParms->pColorConverter == NULL) return FALSE;
    for (i = 0; i < (int)(sizeof(s_in) / sizeof(s_in[0])); i++) {
        if (((pParms->pColorConverter->*(pParms->pConvert))(s_in[i]) & PX32_RGB) !=
            s_in[i]) {
            return FALSE;
        }
    }
    return TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  SelectDriverBlt32
//
//  SelectDriverBlt for a 32 bpp destination (m_fDriverBlt is set).
//
VOID Vc4GPE::SelectDriverBlt32(GPEBltParms *pParms)
{
    DWORD flags = pParms->bltFlags & (BLT_TRANSPARENT | BLT_STRETCH | BLT_ALPHABLEND);
    GPESurf *pSrc = pParms->pSrc;

    if (!IsSurfaceX888(pParms->pDst) ||
        pParms->pDst->IsRotate() ||
        pParms->pMask != NULL ||
        !IsOrdered(pParms->prclDst)
    ) {
        return;
    }

    // DSTINVERT: no source, no brush
    if (flags == 0 && pParms->rop4 == 0x5555) {
        pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltInvert32;
        return;
    }

    // Everything below reads a separate, unrotated source, left to right
    // and top to bottom, without brush or palette lookup
    if (pParms->rop4 != 0xCCCC ||
        pSrc == NULL ||
        pSrc == pParms->pDst ||
        pSrc->IsRotate() ||
        pParms->pBrush != NULL ||
        pParms->pLookup != NULL ||
        !pParms->xPositive || !pParms->yPositive ||
        !IsOrdered(pParms->prclSrc)
    ) {
        return;
    }

    if (flags == 0) {
        // Uploads: 24 bpp DIBs (bytes B, G, R) and RGB565 bitmaps. Same
        // format 32 bpp copies are already fast in gpe.lib.
        if (pSrc->Format() == gpe24Bpp && ConverterIsIdentity888(pParms)) {
            pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltCopy24To32;
        } else if (IsSurface565(pSrc)) {
            pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltCopy565To32;
        }
        return;
    }

    if (flags == BLT_TRANSPARENT) {
        // TransparentImage / TransparentBlt: solidColor is the key, in the
        // source format (as FastBlt's Blt_NoStretch_Trans_16To16 uses it)
        if (pParms->solidColor != -1 &&
            pParms->pConvert == NULL &&
            IsSurfaceX888(pSrc)
        ) {
            pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltTrans32To32;
        }
        return;
    }

    if (flags == BLT_ALPHABLEND &&
        HasBlendFunction(pParms) &&
        pParms->blendFunction.BlendOp == AC_SRC_OVER
    ) {
        // Per-pixel alpha needs a source with an alpha channel; constant
        // alpha also takes plain 32 bpp and RGB565 sources
        if ((pParms->blendFunction.AlphaFormat & AC_SRC_ALPHA) != 0) {
            if (IsSurfaceArgb(pSrc)) {
                pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltAlphaTo32;
            }
        } else if (IsSurfaceX888(pSrc) || IsSurface565(pSrc)) {
            pParms->pBlt = (SCODE (GPE::*)(GPEBltParms *))&Vc4GPE::BltAlphaTo32;
        }
    }
}

//------------------------------------------------------------------------------
//
//  Method:  BltInvert32
//
//  DSTINVERT on the colour bits; the top byte is left alone.
//
SCODE Vc4GPE::BltInvert32(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 4;
    int x, y;

    for (y = 0; y < height; y++) {
        DWORD *pD = (DWORD*)pDstRow;

        for (x = 0; x < width; x++) pD[x] ^= PX32_RGB;
        pDstRow += dstStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltCopy24To32
//
//  SRCCOPY from 24 bpp (bytes B, G, R) to 0x00RRGGBB.
//
SCODE Vc4GPE::BltCopy24To32(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 4;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 3;
    int x, y;

    for (y = 0; y < height; y++) {
        DWORD *pD = (DWORD*)pDstRow;
        const BYTE *pS = pSrcRow;

        for (x = 0; x < width; x++) {
            pD[x] = VC4_PX32_OPAQUE | ((DWORD)pS[2] << 16) | ((DWORD)pS[1] << 8) | pS[0];
            pS += 3;
        }
        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltCopy565To32
//
//  SRCCOPY from RGB565 to 0x00RRGGBB (Px565To32).
//
SCODE Vc4GPE::BltCopy565To32(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 4;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 2;
    int x, y;

    for (y = 0; y < height; y++) {
        DWORD *pD = (DWORD*)pDstRow;
        const WORD *pS = (const WORD*)pSrcRow;

        for (x = 0; x < width; x++) {
            pD[x] = VC4_PX32_OPAQUE | Px565To32(pS[x]);
        }
        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltTrans32To32
//
//  Transparent SRCCOPY between 32 bpp surfaces: source pixels whose colour
//  equals the key (solidColor) are skipped. The top byte is ignored in the
//  comparison and not copied.
//
SCODE Vc4GPE::BltTrans32To32(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 4;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * 4;
    DWORD key = (DWORD)pParms->solidColor & PX32_RGB;
    int x, y;

    for (y = 0; y < height; y++) {
        DWORD *pD = (DWORD*)pDstRow;
        const DWORD *pS = (const DWORD*)pSrcRow;

        for (x = 0; x < width; x++) {
            DWORD p = pS[x] & PX32_RGB;
            if (p != key) pD[x] = VC4_PX32_OPAQUE | p;
        }
        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltAlphaTo32
//
//  AlphaBlend (AC_SRC_OVER) onto 0x00RRGGBB, no stretch, same blend as
//  BltAlpha32To565. AC_SRC_ALPHA (ARGB source, premultiplied):
//  dst = src + dst * (1 - a); a constant alpha below 255 first scales the
//  whole source pixel. Otherwise (32 bpp or RGB565 source):
//  dst = src * c + dst * (1 - c).
//
SCODE Vc4GPE::BltAlphaTo32(GPEBltParms *pParms)
{
    const RECTL *prcDst = pParms->prclDst;
    const RECTL *prcSrc = pParms->prclSrc;
    int width = prcDst->right - prcDst->left;
    int height = prcDst->bottom - prcDst->top;
    int dstStride = pParms->pDst->Stride();
    int srcStride = pParms->pSrc->Stride();
    BOOL fSrc16 = (pParms->pSrc->Format() == gpe16Bpp);
    BYTE *pDstRow = (BYTE*)pParms->pDst->Buffer() + prcDst->top * dstStride +
        prcDst->left * 4;
    const BYTE *pSrcRow = (const BYTE*)pParms->pSrc->Buffer() +
        prcSrc->top * srcStride + prcSrc->left * (fSrc16 ? 2 : 4);
    DWORD c = pParms->blendFunction.SourceConstantAlpha;
    BOOL fPerPixel = (pParms->blendFunction.AlphaFormat & AC_SRC_ALPHA) != 0;
    int x, y;

    if (c == 0) return S_OK;

    for (y = 0; y < height; y++) {
        DWORD *pD = (DWORD*)pDstRow;

        if (fPerPixel) {
            const DWORD *pS = (const DWORD*)pSrcRow;

            for (x = 0; x < width; x++) {
                DWORD p = pS[x];
                DWORD a;

                if (c != 255) p = Scale32(p, c);
                a = p >> 24;
                if (a == 0) continue;               // as FastBlt: no change
                if (a == 255) {
                    pD[x] = VC4_PX32_OPAQUE | (p & PX32_RGB);
                    continue;
                }
                pD[x] = Over32(p, pD[x], a);
            }
        } else if (fSrc16) {
            const WORD *pS = (const WORD*)pSrcRow;

            for (x = 0; x < width; x++) {
                pD[x] = Mix32(Px565To32(pS[x]), pD[x], c);
            }
        } else {
            const DWORD *pS = (const DWORD*)pSrcRow;

            if (c == 255) {
                for (x = 0; x < width; x++) {
                    pD[x] = VC4_PX32_OPAQUE | (pS[x] & PX32_RGB);
                }
            } else {
                for (x = 0; x < width; x++) {
                    pD[x] = Mix32(pS[x], pD[x], c);
                }
            }
        }

        pDstRow += dstStride;
        pSrcRow += srcStride;
    }
    return S_OK;
}
