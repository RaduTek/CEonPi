//
// vc4cutout.cpp - cutout plane for vc4disp (CEonPi): destination colour key
//
// The legacy firmware framebuffer can never show a plane below it (fb alpha
// probe, 2026-11-29), so the video overlay sits above the desktop and would
// hide every window over the video area. The cutout plane restores them: an
// ARGB8888 HVS plane between the video and the UI plane,
//
//   framebuffer (-127) < video overlay (fb+1) < cutout (fb+2)
//   < UI plane (fb+3) < hardware cursor
//
// with the same destination rectangle as the video, holding a copy of the
// desktop pixels there: opaque (alpha 255), except pixels of the colour key,
// which are transparent (0x00000000, premultiplied), so the video shows
// through exactly where the application painted the key colour. This is the
// classic destination colour key (DirectDraw DDOVER_KEYDEST), done by the
// CPU instead of the scanout hardware.
//
// The image is screen sized: cutout pixel (x, y) is screen pixel (x, y), and
// the plane shows the video's (screen-clipped) destination rectangle of it,
// unscaled. Moving or resizing the video needs no new buffer, only the newly
// covered strips converted. Allocated (physically contiguous) at the first
// keyed show, freed once the firmware has confirmed a message that took the
// plane off (CutoutReleaseIdle). CACHED, like the UI plane: with an uncached
// buffer a conversion cost 75-185 ns per pixel (Pi 1 B, 2026-11-29), the
// suspected cause of a slight lag of menus over the video; each pass now
// cleans the rows it wrote
// (CutoutConvert) and the HVS reads through the uncached bus alias.
//
// Cost statistics: every CUT_STATS_UPDATES desktop updates (CutoutDirty)
// one log line with the pixels converted and the time taken.
//
// Keeping it current: every write to the primary surface ends in FlushRect
// (blits, lines, the software cursor), which calls CutoutDirty: the part of
// the written rectangle inside the cutout is converted again from the
// framebuffer (565 or x888 -> key ? 0 : 0xFF000000 | RGB888). Writes that
// bypass the driver (a DirectDraw Lock on the primary, RawFrameBuffer) are
// not seen until the next drawing operation there.
//
// Plane updates are queued with the video plane change they belong to
// (CutoutQueueLocked right after OverlayQueueLocked, under m_csMbox) and go
// out in the next message after it (one Set plane tag per message, see
// vc4mbox.cpp); the new rectangle is converted before that.
//
#define DDI 1
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <ddrawi.h>
#include <ddgpe.h>
#include "vc4disp.h"

#define TAG_SET_PLANE           0x00048015
#define SET_PLANE_WORDS         15
#define VC_IMAGE_ARGB8888       43          // verified by the ARGB probe

#define BUS_UNCACHED_ALIAS      0xC0000000

#define CUT_PLANE_ID            3
#define CUT_LAYER_ABOVE_OVL     1           // m_ovlLayer (fb+1) + 1 = fb+2

// BCM2835 system timer: counter low word (m_pSysTimer, vc4mbox.cpp)
#define SYSTIMER_CLO_DWORD      1

// Desktop updates between two statistics lines
#define CUT_STATS_UPDATES       256

//------------------------------------------------------------------------------
//
//  Method:  CutoutAlloc
//
//  m_csOvl held: allocates the screen-sized cutout image. Its contents are
//  undefined until converted; the plane only ever shows converted pixels.
//
BOOL Vc4GPE::CutoutAlloc()
{
    DWORD pitch, cb, pa = 0;
    DWORD *p;

    pitch = ((DWORD)m_nScreenWidth * 4 + 31) & ~31;
    cb = (pitch * (DWORD)m_nScreenHeight + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    p = (DWORD*)AllocPhysMem(cb, PAGE_READWRITE, 0, 0, &pa);
    if (p == NULL) {
        if (!m_fCutAllocFailed) {
            RETAILMSG(1, (L"vc4disp: cutout: cannot allocate %u bytes, colour "
                L"key off\r\n", cb));
            m_fCutAllocFailed = TRUE;
        }
        return FALSE;
    }

    EnterCriticalSection(&m_csMbox);
    m_pCutMem = p;
    m_dwCutBus = BUS_UNCACHED_ALIAS | pa;
    m_cbCutMem = cb;
    m_dwCutPitch = pitch;
    m_dwCutWidth = m_nScreenWidth;
    m_dwCutHeight = m_nScreenHeight;
    LeaveCriticalSection(&m_csMbox);

    RETAILMSG(1, (L"vc4disp: cutout: %ux%u ARGB, pitch %u, %u bytes at bus "
        L"0x%08x, layer %d\r\n", m_dwCutWidth, m_dwCutHeight, pitch, cb,
        m_dwCutBus, m_ovlLayer + CUT_LAYER_ABOVE_OVL));
    return TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutConvert
//
//  m_csCut held, m_fCutOn or about to be: converts the framebuffer pixels
//  of prc (inside the screen) into the cutout image. GDI's cached view of
//  the framebuffer is read (the pixels GDI has just drawn, written back or
//  not). The cutout is cached: the rows written are cleaned at the end, so
//  the HVS (uncached bus alias) sees them.
//
VOID Vc4GPE::CutoutConvert(const RECT *prc)
{
    BYTE *pFb;
    LONG stride, x, y, n;
    DWORD dwDstStride = m_dwCutPitch / sizeof(DWORD);
    DWORD key = m_dwCutKey, p, r, g, b;
    DWORD *d;

    if (m_pPrimarySurface == NULL || m_pCutMem == NULL) return;
    pFb = (BYTE*)m_pPrimarySurface->Buffer();
    stride = m_pPrimarySurface->Stride();
    if (pFb == NULL || stride <= 0) return;

    n = prc->right - prc->left;
    if (n <= 0 || prc->bottom <= prc->top) return;

    if (m_gpeMode.Bpp == 16) {
        const WORD *s;
        for (y = prc->top; y < prc->bottom; y++) {
            s = (const WORD*)(pFb + y * stride) + prc->left;
            d = m_pCutMem + y * dwDstStride + prc->left;
            for (x = 0; x < n; x++) {
                p = s[x];
                if (p == key) {
                    d[x] = 0;
                } else {
                    r = p >> 11;
                    g = (p >> 5) & 0x3F;
                    b = p & 0x1F;
                    d[x] = 0xFF000000 |
                        (((r << 3) | (r >> 2)) << 16) |
                        (((g << 2) | (g >> 4)) << 8) |
                        ((b << 3) | (b >> 2));
                }
            }
        }
    } else {
        const DWORD *s;
        for (y = prc->top; y < prc->bottom; y++) {
            s = (const DWORD*)(pFb + y * stride) + prc->left;
            d = m_pCutMem + y * dwDstStride + prc->left;
            for (x = 0; x < n; x++) {
                p = s[x] & 0x00FFFFFF;
                d[x] = (p == key) ? 0 : (0xFF000000 | p);
            }
        }
    }

    // One range from the first written byte to the last (the OAL cleans
    // the whole 16 KB D-cache instead when the range is larger)
    d = m_pCutMem + prc->top * dwDstStride + prc->left;
    CacheRangeFlush(d,
        ((prc->bottom - prc->top - 1) * dwDstStride + n) * sizeof(DWORD),
        CACHE_SYNC_WRITEBACK);
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutConvertNew
//
//  m_csCut held: converts the part of prcNew outside prcOld (which is
//  already converted and kept current), as up to four strips.
//
VOID Vc4GPE::CutoutConvertNew(const RECT *prcNew, const RECT *prcOld)
{
    RECT i, r;

    if (!IntersectRect(&i, prcNew, prcOld)) {
        CutoutConvert(prcNew);
        return;
    }
    SetRect(&r, prcNew->left, prcNew->top, prcNew->right, i.top);
    if (!IsRectEmpty(&r)) CutoutConvert(&r);
    SetRect(&r, prcNew->left, i.bottom, prcNew->right, prcNew->bottom);
    if (!IsRectEmpty(&r)) CutoutConvert(&r);
    SetRect(&r, prcNew->left, i.top, i.left, i.bottom);
    if (!IsRectEmpty(&r)) CutoutConvert(&r);
    SetRect(&r, i.right, i.top, prcNew->right, i.bottom);
    if (!IsRectEmpty(&r)) CutoutConvert(&r);
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutPrepare
//
//  m_csOvl held, before the overlay's new state is queued: the overlay will
//  be shown at prcDst (NULL: hidden) with the destination colour key dwKey
//  (screen pixel format) if fKey. Converts what the cutout needs for that
//  and records the plane state CutoutQueueLocked will queue.
//
VOID Vc4GPE::CutoutPrepare(BOOL fKey, BOOL fKeyPrimary, DWORD dwKey,
    const RECT *prcDst)
{
    RECT rc, rcScreen;
    BOOL fOn;
    DWORD dwStart, dwUs;

    m_fOvlKeyed = fKey && m_fCutEnabled;
    m_fOvlKeyPrimary = fKeyPrimary;
    m_dwOvlKey = dwKey;

    fOn = m_fOvlKeyed && prcDst != NULL && m_pPrimarySurface != NULL &&
        (m_gpeMode.Bpp == 16 || m_gpeMode.Bpp == 32);
    if (fOn) {
        SetRect(&rcScreen, 0, 0, m_nScreenWidth, m_nScreenHeight);
        fOn = IntersectRect(&rc, prcDst, &rcScreen);
    }
    if (fOn && m_pCutMem == NULL) fOn = CutoutAlloc();

    dwKey &= (m_gpeMode.Bpp == 16) ? 0xFFFF : 0x00FFFFFF;

    EnterCriticalSection(&m_csCut);
    if (!fOn) {
        m_fCutOn = FALSE;
    } else if (!m_fCutOn || m_dwCutKey != dwKey) {
        // Turned on, or a new key: the whole rectangle
        m_dwCutKey = dwKey;
        dwStart = (m_pSysTimer != NULL) ? m_pSysTimer[SYSTIMER_CLO_DWORD] : 0;
        CutoutConvert(&rc);
        dwUs = (m_pSysTimer != NULL) ? m_pSysTimer[SYSTIMER_CLO_DWORD] - dwStart : 0;
        m_rcCut = rc;
        m_fCutOn = TRUE;
        RETAILMSG(1, (L"vc4disp: cutout on: (%d,%d)-(%d,%d) key 0x%06x, "
            L"converted in %u us\r\n", rc.left, rc.top, rc.right, rc.bottom,
            dwKey, dwUs));
    } else if (!EqualRect(&rc, &m_rcCut)) {
        // Moved or resized: only the newly covered strips
        CutoutConvertNew(&rc, &m_rcCut);
        m_rcCut = rc;
    }
    LeaveCriticalSection(&m_csCut);

    m_fCutWant = fOn;
    if (fOn) m_rcCutWant = rc;
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutQueueLocked
//
//  m_csOvl and m_csMbox held, right after OverlayQueueLocked returned dwSeq:
//  queues the cutout plane state CutoutPrepare recorded, if it changed, so
//  it goes out right after the video plane (one tag per message).
//
VOID Vc4GPE::CutoutQueueLocked(DWORD dwSeq)
{
    BOOL fOn = m_fCutWant && m_dwCutBus != 0;

    if (fOn == m_fCutPlaneOn &&
        (!fOn || EqualRect(&m_rcCutWant, &m_rcCutPlane))
    ) {
        return;
    }
    if (m_fCutPlaneOn && !fOn) m_dwCutOffSeq = dwSeq;
    m_fCutPlaneOn = fOn;
    if (fOn) m_rcCutPlane = m_rcCutWant;
    m_fCutPending = TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutBuildTag
//
//  Mailbox thread, m_csMbox held: the "Set plane" tag for the cutout (a
//  disable when off). The source is the destination rectangle itself in
//  the screen-sized image (no scaling). Returns its size in DWORDs.
//
DWORD Vc4GPE::CutoutBuildTag(DWORD *pTag)
{
    DWORD *w = &pTag[3];
    LONG l, t, cx, cy;
    int layer = m_ovlLayer + CUT_LAYER_ABOVE_OVL;

    pTag[0] = TAG_SET_PLANE;
    pTag[1] = SET_PLANE_WORDS * sizeof(DWORD);
    pTag[2] = 0;
    memset(w, 0, SET_PLANE_WORDS * sizeof(DWORD));
    w[0] = (m_dwOvlDisplay & 0xFF) | (CUT_PLANE_ID << 8);

    if (!m_fCutPlaneOn || m_dwCutBus == 0) return 3 + SET_PLANE_WORDS;
    if (layer > 127) layer = 127;

    l = m_rcCutPlane.left;
    t = m_rcCutPlane.top;
    cx = m_rcCutPlane.right - l;
    cy = m_rcCutPlane.bottom - t;

    w[0] |= (VC_IMAGE_ARGB8888 << 16) | (((DWORD)layer & 0xFF) << 24);
    w[1] = m_dwCutWidth | (m_dwCutHeight << 16);
    w[2] = m_dwCutPitch;
    w[3] = (DWORD)l << 16;
    w[4] = (DWORD)t << 16;
    w[5] = (DWORD)cx << 16;
    w[6] = (DWORD)cy << 16;
    w[7] = ((DWORD)l & 0xFFFF) | (((DWORD)t & 0xFFFF) << 16);
    w[8] = ((DWORD)cx & 0xFFFF) | (((DWORD)cy & 0xFFFF) << 16);
    w[9] = 255 | (1 << 8);                          // one image plane, RGB
    w[10] = m_dwCutBus;
    w[14] = 0;                                      // transform
    return 3 + SET_PLANE_WORDS;
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutReleaseIdle
//
//  m_csOvl held: frees the cutout image if the plane is off and the
//  firmware has answered the message that took it off.
//
VOID Vc4GPE::CutoutReleaseIdle()
{
    DWORD *p = NULL;
    DWORD cb = 0;

    if (m_pCutMem == NULL || m_fCutWant) return;

    EnterCriticalSection(&m_csMbox);
    if (!m_fCutPlaneOn && !m_fCutPending &&
        (LONG)(m_dwOvlSeqDone - m_dwCutOffSeq) >= 0
    ) {
        p = m_pCutMem;
        cb = m_cbCutMem;
        m_pCutMem = NULL;
        m_dwCutBus = 0;
        m_cbCutMem = 0;
    }
    LeaveCriticalSection(&m_csMbox);

    if (p != NULL) {
        FreePhysMem(p);
        RETAILMSG(1, (L"vc4disp: cutout off, %u bytes freed\r\n", cb));
    }
}

//------------------------------------------------------------------------------
//
//  Method:  CutoutDirty
//
//  FlushRect: pRect (any order, exclusive; NULL = everything) of the
//  primary surface was just drawn. Converts its part inside the cutout.
//
VOID Vc4GPE::CutoutDirty(const RECTL *pRect)
{
    RECT r;
    DWORD dwStart;

    if (!m_fCutOn) return;

    EnterCriticalSection(&m_csCut);
    if (m_fCutOn) {
        if (pRect == NULL) {
            r = m_rcCut;
        } else {
            r.left   = min(pRect->left, pRect->right);
            r.right  = max(pRect->left, pRect->right);
            r.top    = min(pRect->top, pRect->bottom);
            r.bottom = max(pRect->top, pRect->bottom);
            if (!IntersectRect(&r, &r, &m_rcCut)) SetRectEmpty(&r);
        }
        if (!IsRectEmpty(&r)) {
            dwStart = (m_pSysTimer != NULL) ? m_pSysTimer[SYSTIMER_CLO_DWORD] : 0;
            CutoutConvert(&r);
            if (m_pSysTimer != NULL) {
                m_dwCutStatUs += m_pSysTimer[SYSTIMER_CLO_DWORD] - dwStart;
            }
            m_dwCutStatPixels += (r.right - r.left) * (r.bottom - r.top);
            if (++m_nCutStatUpdates >= CUT_STATS_UPDATES) {
                RETAILMSG(1, (L"vc4disp: cutout: %u desktop updates, %u kpix "
                    L"converted in %u ms (%u ns/pixel)\r\n",
                    m_nCutStatUpdates, m_dwCutStatPixels / 1000,
                    m_dwCutStatUs / 1000,
                    m_dwCutStatPixels ? (DWORD)(((ULONGLONG)m_dwCutStatUs * 1000) /
                        m_dwCutStatPixels) : 0));
                m_nCutStatUpdates = 0;
                m_dwCutStatPixels = 0;
                m_dwCutStatUs = 0;
            }
        }
    }
    LeaveCriticalSection(&m_csCut);
}
