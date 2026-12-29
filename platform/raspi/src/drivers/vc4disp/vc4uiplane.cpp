//
// vc4uiplane.cpp - application UI plane for vc4disp (CEonPi)
//
// A second HVS plane, owned by one application, for its own user interface
// over the video overlay: an OSD, or a whole 10-foot UI (the Media Center
// extender goal). Reached through the overlay escape (src\sharedinc\vc4ovl.h):
// CREATE with VC4OVL_FOURCC_ARGB, then DESTROY / SHOW / FLIP / QUERY with
// VC4OVL_FLAG_UI.
//
// Built on what the ARGB probe verified (vc4overlay.cpp, 2026-11-29, Pi 1
// Model B): "Set plane" with vc_image_type 43 (ARGB8888) shows pixels
// 0xAARRGGBB, blended PREMULTIPLIED over the planes below, with plane alpha
// and smooth scaling. The firmware framebuffer cannot show anything below
// it (fb alpha probe), so this plane sits above the video:
//
//   framebuffer (-127) < video overlay (fb+1) < cutout (fb+2, vc4cutout.cpp)
//   < UI plane (fb+3) < hardware cursor
//
// Buffers: one physically contiguous block, CACHED in the driver and in
// the application (an application that blends reads its buffer back, and
// uncached reads are very slow). The mailbox thread cleans the whole data
// cache right before every message it posts (vc4mbox.cpp), so a FLIP's or
// SHOW's pixels are in memory before the firmware sees the plane update.
// The plane reads them through the uncached bus alias (0xC0000000), like
// the video overlay and the hardware cursor, whose uncached ARM writes the
// HVS sees; a cleaned cache line reaches memory the same way.
//
// Lifetime rules as for the video overlay: one UI plane at a time; a dead
// owner's plane is destroyed by the next CREATE; DESTROY hides the plane
// and frees the memory only once the firmware has answered the hide.
// Plane updates share the overlay's sequence numbers and done event.
//
#define DDI 1
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <gpe.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <image_cfg.h>
#include "vc4disp.h"

#define TAG_SET_PLANE           0x00048015
#define SET_PLANE_WORDS         15
#define VC_IMAGE_ARGB8888       43          // verified by the ARGB probe

#define BUS_UNCACHED_ALIAS      0xC0000000

#define UI_PLANE_ID             2
#define UI_LAYER_ABOVE_OVL      2           // m_ovlLayer (fb+1) + 2 = fb+3

#define UI_WAIT_MS              500
#define UI_DESTROY_WAIT_MS      1000

//------------------------------------------------------------------------------
//
//  Method:  UiEscape
//
//  The overlay escape for the UI plane (called by OverlayEscape, which has
//  checked the request size and the Overlay registry switch). fHasAlpha:
//  the request is long enough to carry dwAlpha. Returns like OverlayEscape.
//
ULONG Vc4GPE::UiEscape(const VC4OVL_REQUEST *pReq, BOOL fHasAlpha,
    VC4OVL_INFO *pInfo, DWORD dwCaller)
{
    DWORD dwSeq = 0, dwError = ERROR_SUCCESS;
    BOOL fWait = FALSE;

    EnterCriticalSection(&m_csOvl);

    // Everything but CREATE and QUERY needs the caller's own UI plane
    if (pReq->dwCommand != VC4OVL_CMD_CREATE &&
        pReq->dwCommand != VC4OVL_CMD_QUERY &&
        (!m_fUiCreated || m_dwUiOwner != dwCaller)
    ) {
        dwError = m_fUiCreated ? ERROR_ACCESS_DENIED : ERROR_INVALID_HANDLE;
        goto cleanUp;
    }

    switch (pReq->dwCommand) {
    case VC4OVL_CMD_CREATE:
        if (pReq->dwFourCC != VC4OVL_FOURCC_ARGB) {
            dwError = ERROR_NOT_SUPPORTED;
            break;
        }
        if (!UiCreate(pReq->dwWidth, pReq->dwHeight, pReq->dwBuffers)) {
            dwError = GetLastError();
            if (dwError == ERROR_SUCCESS) dwError = ERROR_GEN_FAILURE;
        }
        break;

    case VC4OVL_CMD_DESTROY:
        UiDestroy();
        break;

    case VC4OVL_CMD_SHOW:
        if (pReq->fShow && (
            pReq->rcSrc.left < 0 || pReq->rcSrc.top < 0 ||
            pReq->rcSrc.right > (LONG)m_dwUiWidth ||
            pReq->rcSrc.bottom > (LONG)m_dwUiHeight ||
            pReq->rcSrc.right <= pReq->rcSrc.left ||
            pReq->rcSrc.bottom <= pReq->rcSrc.top ||
            pReq->rcDst.right <= pReq->rcDst.left ||
            pReq->rcDst.bottom <= pReq->rcDst.top ||
            pReq->rcDst.right - pReq->rcDst.left > 0x7FFF ||
            pReq->rcDst.bottom - pReq->rcDst.top > 0x7FFF)
        ) {
            dwError = ERROR_INVALID_PARAMETER;
            break;
        }
        EnterCriticalSection(&m_csMbox);
        m_fUiShow = (pReq->fShow != 0);
        if (m_fUiShow) {
            m_rcUiSrc = pReq->rcSrc;
            m_rcUiDst = pReq->rcDst;
            m_dwUiAlpha = 255;
            if (fHasAlpha && (pReq->dwFlags & VC4OVL_FLAG_ALPHA) != 0) {
                m_dwUiAlpha = (pReq->dwAlpha > 255) ? 255 : pReq->dwAlpha;
            }
        }
        dwSeq = UiQueueLocked();
        LeaveCriticalSection(&m_csMbox);
        MboxWake();
        fWait = (pReq->dwFlags & VC4OVL_FLAG_WAIT) != 0;
        break;

    case VC4OVL_CMD_FLIP:
        if (pReq->dwBuffer >= m_dwUiBuffers) {
            dwError = ERROR_INVALID_PARAMETER;
            break;
        }
        EnterCriticalSection(&m_csMbox);
        m_dwUiShown = pReq->dwBuffer;
        dwSeq = UiQueueLocked();
        LeaveCriticalSection(&m_csMbox);
        MboxWake();
        fWait = (pReq->dwFlags & VC4OVL_FLAG_WAIT) != 0;
        break;

    case VC4OVL_CMD_QUERY:
        break;

    default:
        dwError = ERROR_INVALID_PARAMETER;
        break;
    }

cleanUp:
    if (pInfo != NULL) UiFillInfo(pInfo, dwCaller);
    LeaveCriticalSection(&m_csOvl);

    // Wait outside the lock, so another thread of the app can go on
    if (dwError == ERROR_SUCCESS && fWait) {
        if (!OverlayWait(dwSeq, UI_WAIT_MS)) dwError = ERROR_TIMEOUT;
        if (pInfo != NULL) pInfo->dwSeqDone = m_dwOvlSeqDone;
    }

    if (dwError != ERROR_SUCCESS) {
        SetLastError(dwError);
        return (ULONG)-1;
    }
    return 1;
}

//------------------------------------------------------------------------------
//
//  Method:  UiCreate
//
//  Called with m_csOvl held. Allocates the buffers (cleared to transparent)
//  and maps them into the calling process, cached.
//
BOOL Vc4GPE::UiCreate(DWORD dwWidth, DWORD dwHeight, DWORD dwBuffers)
{
    DWORD dwCaller, pitch, frame, total;
    DWORD pa = 0;
    BYTE *pMem, *pVa;

    dwCaller = (DWORD)GetCallerVMProcessId();

    // One UI plane: replace our own, or a dead process's
    if (m_fUiCreated) {
        if (m_dwUiOwner != dwCaller && Vc4IsProcessAlive(m_dwUiOwner)) {
            SetLastError(ERROR_BUSY);
            return FALSE;
        }
        UiDestroy();
        if (m_fUiCreated) {
            SetLastError(ERROR_BUSY);
            return FALSE;
        }
    }

    if (dwWidth < 1 || dwHeight < 1 ||
        dwWidth > VC4OVL_MAX_WIDTH || dwHeight > VC4OVL_MAX_HEIGHT ||
        dwBuffers < 1 || dwBuffers > VC4OVL_MAX_BUFFERS
    ) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    pitch = (dwWidth * 4 + 31) & ~31;
    frame = (pitch * dwHeight + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    total = frame * dwBuffers;

    // The firmware needs the display id and the framebuffer's layer
    OverlayDisplayInit();

    if (!MboxInit()) {
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }

    pMem = (BYTE*)AllocPhysMem(total, PAGE_READWRITE, 0, 0, &pa);
    if (pMem == NULL) {
        RETAILMSG(1, (L"vc4disp: UI plane: cannot allocate %u bytes\r\n", total));
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    // Transparent, and in memory before the plane can ever show it
    memset(pMem, 0, total);
    CacheRangeFlush(NULL, 0, CACHE_SYNC_WRITEBACK);

    // Cached mapping in the caller; VirtualAllocCopyEx (not VirtualCopyEx
    // with PAGE_PHYSICAL) for balanced page references, see OverlayCreate
    pVa = (BYTE*)VirtualAllocCopyEx(GetCurrentProcess(), (HANDLE)dwCaller,
        pMem, total, PAGE_READWRITE);
    if (pVa == NULL) {
        RETAILMSG(1, (L"vc4disp: UI plane: VirtualAllocCopyEx failed (%d)\r\n",
            GetLastError()));
        FreePhysMem(pMem);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    EnterCriticalSection(&m_csMbox);
    m_dwUiWidth = dwWidth;
    m_dwUiHeight = dwHeight;
    m_dwUiBuffers = dwBuffers;
    m_dwUiPitch = pitch;
    m_dwUiFrameBytes = frame;
    m_pUiMem = pMem;
    m_dwUiBus = BUS_UNCACHED_ALIAS | pa;
    m_cbUiMem = total;
    m_dwUiOwner = dwCaller;
    m_pUiOwnerVa = pVa;
    m_fUiShow = FALSE;
    m_dwUiAlpha = 255;
    m_dwUiShown = 0;
    m_fUiCreated = TRUE;
    LeaveCriticalSection(&m_csMbox);

    RETAILMSG(1, (L"vc4disp: UI plane: %ux%u ARGB x%u, pitch %u, %u bytes at "
        L"bus 0x%08x, layer %d, process 0x%08x\r\n",
        dwWidth, dwHeight, dwBuffers, pitch, total, m_dwUiBus,
        m_ovlLayer + UI_LAYER_ABOVE_OVL, dwCaller
    ));
    return TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  UiDestroy
//
//  Hides the plane, then unmaps and frees the buffers once the firmware has
//  answered the hide. Called with m_csOvl held (or from the destructor).
//
VOID Vc4GPE::UiDestroy()
{
    DWORD dwSeq;
    BOOL fHidden;

    if (!m_fUiCreated) return;

    EnterCriticalSection(&m_csMbox);
    m_fUiShow = FALSE;
    dwSeq = UiQueueLocked();
    LeaveCriticalSection(&m_csMbox);
    MboxWake();
    fHidden = OverlayWait(dwSeq, UI_DESTROY_WAIT_MS);

    EnterCriticalSection(&m_csMbox);
    m_fUiCreated = FALSE;
    LeaveCriticalSection(&m_csMbox);

    // The owner's mapping, if the owner is the caller (a dead process's is
    // already gone); registered at the 64 KB block base, see OverlayDestroy
    if (m_pUiOwnerVa != NULL && m_dwUiOwner == (DWORD)GetCallerVMProcessId()) {
        BYTE *pBase = m_pUiOwnerVa - ((DWORD)m_pUiMem & 0xFFFF);
        if (!VirtualFreeEx((HANDLE)m_dwUiOwner, pBase, 0, MEM_RELEASE)) {
            RETAILMSG(1, (L"vc4disp: UI plane: VirtualFreeEx(0x%08x) failed (%d)\r\n",
                (DWORD)pBase, GetLastError()));
        }
    }
    m_pUiOwnerVa = NULL;

    if (fHidden) {
        FreePhysMem(m_pUiMem);
    } else {
        // The HVS may still be reading it: leak it rather than free it
        RETAILMSG(1, (L"vc4disp: UI plane: hide not confirmed, %u bytes at bus "
            L"0x%08x left allocated\r\n", m_cbUiMem, m_dwUiBus
        ));
    }
    m_pUiMem = NULL;
    m_dwUiBus = 0;
    m_cbUiMem = 0;
    m_dwUiBuffers = 0;
    m_dwUiOwner = 0;
}

//------------------------------------------------------------------------------
//
//  Method:  UiQueueLocked
//
//  m_csMbox held: marks the UI plane state for the mailbox thread and
//  returns its sequence number (shared with the video overlay). The caller
//  wakes the thread after leaving the lock.
//
DWORD Vc4GPE::UiQueueLocked()
{
    m_dwOvlSeqQueued++;
    m_fUiPending = TRUE;
    return m_dwOvlSeqQueued;
}

//------------------------------------------------------------------------------
//
//  Method:  UiBuildTag
//
//  Mailbox thread, m_csMbox held: the "Set plane" tag for the UI plane's
//  current state at pTag (a disable when hidden, destroyed or clipped
//  away). Same message layout and screen clipping as OverlayBuildTag.
//  Returns its size in DWORDs.
//
DWORD Vc4GPE::UiBuildTag(DWORD *pTag)
{
    DWORD *w = &pTag[3];
    __int64 sx, sy, sw, sh, dw, dh;
    LONG dl, dt, dr, db, cut;
    LONG scrW = m_nScreenWidth, scrH = m_nScreenHeight;
    int layer = m_ovlLayer + UI_LAYER_ABOVE_OVL;

    pTag[0] = TAG_SET_PLANE;
    pTag[1] = SET_PLANE_WORDS * sizeof(DWORD);
    pTag[2] = 0;
    memset(w, 0, SET_PLANE_WORDS * sizeof(DWORD));
    w[0] = (m_dwOvlDisplay & 0xFF) | (UI_PLANE_ID << 8);

    if (!m_fUiCreated || !m_fUiShow || m_dwUiBus == 0) {
        return 3 + SET_PLANE_WORDS;
    }
    if (layer > 127) layer = 127;

    // Source in 16.16, destination in screen pixels; clip the destination
    // to the screen and cut the source by the same fraction
    sx = (__int64)m_rcUiSrc.left << 16;
    sy = (__int64)m_rcUiSrc.top << 16;
    sw = (__int64)(m_rcUiSrc.right - m_rcUiSrc.left) << 16;
    sh = (__int64)(m_rcUiSrc.bottom - m_rcUiSrc.top) << 16;
    dl = m_rcUiDst.left;
    dt = m_rcUiDst.top;
    dr = m_rcUiDst.right;
    db = m_rcUiDst.bottom;
    dw = dr - dl;
    dh = db - dt;

    if (dl >= scrW || dt >= scrH || dr <= 0 || db <= 0) {
        return 3 + SET_PLANE_WORDS;     // entirely off screen: disable
    }
    if (dl < 0) {
        cut = -dl;
        sx += (sw * cut) / dw;
        dl = 0;
    }
    if (dt < 0) {
        cut = -dt;
        sy += (sh * cut) / dh;
        dt = 0;
    }
    if (dr > scrW) dr = scrW;
    if (db > scrH) db = scrH;
    sw = (sw * (dr - dl)) / dw;
    sh = (sh * (db - dt)) / dh;
    if (sw <= 0 || sh <= 0) return 3 + SET_PLANE_WORDS;

    w[0] |= (VC_IMAGE_ARGB8888 << 16) | (((DWORD)layer & 0xFF) << 24);
    w[1] = m_dwUiWidth | (m_dwUiHeight << 16);
    w[2] = m_dwUiPitch;
    w[3] = (DWORD)sx;
    w[4] = (DWORD)sy;
    w[5] = (DWORD)sw;
    w[6] = (DWORD)sh;
    w[7] = ((DWORD)dl & 0xFFFF) | (((DWORD)dt & 0xFFFF) << 16);
    w[8] = ((DWORD)(dr - dl) & 0xFFFF) | (((DWORD)(db - dt) & 0xFFFF) << 16);
    w[9] = (m_dwUiAlpha & 0xFF) | (1 << 8);         // one image plane, RGB
    w[10] = m_dwUiBus + m_dwUiShown * m_dwUiFrameBytes;
    w[14] = 0;                                      // transform
    return 3 + SET_PLANE_WORDS;
}

//------------------------------------------------------------------------------
//
//  Method:  UiFillInfo
//
//  VC4OVL_INFO for the UI plane; the frame pointers only for its owner.
//
VOID Vc4GPE::UiFillInfo(VC4OVL_INFO *pInfo, DWORD dwCaller)
{
    DWORD i;

    memset(pInfo, 0, sizeof(*pInfo));
    pInfo->dwSize = sizeof(*pInfo);

    EnterCriticalSection(&m_csMbox);
    if (m_fUiCreated) {
        pInfo->dwFourCC = VC4OVL_FOURCC_ARGB;
        pInfo->dwWidth = m_dwUiWidth;
        pInfo->dwHeight = m_dwUiHeight;
        pInfo->dwBuffers = m_dwUiBuffers;
        pInfo->dwPitch = m_dwUiPitch;
        pInfo->dwFrameBytes = m_dwUiFrameBytes;
        pInfo->dwShown = m_dwUiShown;
        if (m_dwUiOwner == dwCaller && m_pUiOwnerVa != NULL) {
            for (i = 0; i < m_dwUiBuffers; i++) {
                pInfo->pFrame[i] = m_pUiOwnerVa + i * m_dwUiFrameBytes;
            }
        }
    }
    pInfo->dwSeqQueued = m_dwOvlSeqQueued;
    pInfo->dwSeqDone = m_dwOvlSeqDone;
    pInfo->dwScreenWidth = m_nScreenWidth;
    pInfo->dwScreenHeight = m_nScreenHeight;
    LeaveCriticalSection(&m_csMbox);
}
