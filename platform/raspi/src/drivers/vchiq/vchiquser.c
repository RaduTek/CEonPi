//
// vchiquser.c - user-mode interface of vchiq.dll (src\sharedinc\vchiqapi.h), CEonPi
//
// Each CreateFile("VCQ1:") gets a VCQ_OPEN: up to VCQ_MAX_SERVICES services
// and a list of memory blocks.
//
// Services: opened on the driver's VCHIQ instance with our callback, which
// copies every message into the service's queue and releases the slot at
// once (so a slow application never holds VCHIQ slots); MSG_RECV takes them
// from the queue.
//
// Bulk transfers: through a page-aligned kernel buffer of the service, one
// at a time. The caller's own pages cannot be used: VCHIQ unlocks them and
// maintains the cache on its slot handler thread, where the caller's
// addresses mean nothing, and receives need whole cache lines. A transfer
// that timed out still belongs to the VideoCore, so the service takes no
// more of them and its buffer is freed only after the service is closed.
//
// The caller's process id is the client id the VideoCore sees (the OpenGL ES
// server uses it to tell processes apart).
//
// Memory: AllocPhysMem (uncached, contiguous), mapped into the caller with
// VirtualAllocCopyEx (takes a page reference, so the caller's exit and our
// FreePhysMem are balanced; see vc4disp's overlay), imported into the
// VideoCore through the SMEM service with our kernel id. MEM_FREE (or the
// handle's close) unmaps it and sends FREE; the physical memory is only
// freed when the firmware reports RELEASED for that kernel id, because the
// VideoCore (e.g. a decoder writing a frame) may still be using it. Without
// release callbacks (SmemClientVersion 0) such blocks are never freed.
//
// Registry KeepMemory (KB, default 0): up to this much of released blocks is
// kept for the next MEM_ALLOC of the same size instead of going back to the
// kernel. On a board with little memory the free pages are soon scattered,
// and a 1080p decoder finds no 3 MB in one piece any more. A program that
// allocates and frees a set of blocks early keeps it available that way.
//
#include <windows.h>
#include <nkintr.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <kernsdk.h>
#include <vchiqapi.h>

#include "vchiq_ce.h"
#include "vcsvc.h"

#define VCQ_OPEN_SIG            0x4E504F56      // 'VOPN'
#define VCQ_MAX_SERVICES        8
#define VCQ_RECV_SLICE_MS       50
#define VCQ_QUEUE_WARN          256

typedef struct VCQ_MSG {
    struct VCQ_MSG *next;
    DWORD cb;
    BYTE data[1];
} VCQ_MSG;

typedef struct VCQ_SERVICE {
    VCHIQ_SERVICE_HANDLE_T h;
    DWORD dwFourCC;
    CRITICAL_SECTION cs;
    HANDLE hEvent;              // auto-reset: a message arrived / closed
    VCQ_MSG *head, *tail;
    DWORD nMsgs;
    BOOL fWarned;
    volatile BOOL fRemoteClosed;
    volatile BOOL fClosing;
    volatile LONG nReceivers;
    CRITICAL_SECTION csBulk;    // one bulk transfer at a time
    HANDLE hBulkEvent;          // auto-reset: the transfer has ended
    volatile LONG fBulkOk;      // ... and was not aborted
    BOOL fBulkStuck;            // timed out: pBulk still in use
    BYTE *pBulk;                // cached, page aligned
    DWORD cbBulk;
} VCQ_SERVICE;

typedef struct VCQ_MEM {
    struct VCQ_MEM *next;
    DWORD dwId;                 // = kernel id given to the VideoCore
    BYTE *pKernel;
    DWORD pa;
    DWORD cb;
    DWORD dwVcHandle;
    BYTE *pUser;
    DWORD dwOwner;              // process the block is mapped into
} VCQ_MEM;

typedef struct {
    DWORD dwSig;
    DWORD dwOwner;              // GetCallerVMProcessId at open
    CRITICAL_SECTION cs;
    VCQ_SERVICE *services[VCQ_MAX_SERVICES];
    VCQ_MEM *mem;
} VCQ_OPEN;

// Blocks waiting for the VideoCore's RELEASED
static CRITICAL_SECTION g_csFreeing;
static VCQ_MEM *g_freeing;
static volatile LONG g_nextMemId = 0x100;   // below: the driver's own probes

// Released blocks for the next MEM_ALLOC of their size (g_csFreeing held)
#define VCQ_KEEP_LEAST          (256 * 1024)    // smaller ones are always found
#define VCQ_KEEP_WAIT_MS        250             // for a block the VideoCore still has
#define VCQ_KEEP_POLL_MS        2
static VCQ_MEM *g_kept;
static DWORD g_cbKept, g_cbKeep;

// MEM_STATS: user blocks from a successful MEM_ALLOC until RELEASED
static volatile LONG g_nBlocks, g_cbBlocks, g_nAllocs, g_nReleased;


//------------------------------------------------------------------------------
// Services
//

// VCHIQ slot handler thread
static VCHIQ_STATUS_T UserServiceCallback(VCHIQ_REASON_T reason,
    VCHIQ_HEADER_T *header, VCHIQ_SERVICE_HANDLE_T handle, void *bulk_user)
{
    VCQ_SERVICE *s = (VCQ_SERVICE *)vchiq_get_service_userdata(handle);
    VCQ_MSG *m;

    (void)bulk_user;
    if (s == NULL) {
        if (reason == VCHIQ_MESSAGE_AVAILABLE) vchiq_release_message(handle, header);
        return VCHIQ_SUCCESS;
    }

    switch (reason) {
    case VCHIQ_MESSAGE_AVAILABLE:
        m = (VCQ_MSG *)LocalAlloc(LMEM_FIXED, sizeof(VCQ_MSG) + header->size);
        if (m != NULL) {
            m->next = NULL;
            m->cb = header->size;
            memcpy(m->data, header->data, header->size);
        }
        vchiq_release_message(handle, header);
        if (m == NULL) {
            vchiq_ce_log("user: out of memory, message of %u bytes dropped",
                header->size);
            break;
        }
        EnterCriticalSection(&s->cs);
        if (s->tail != NULL) s->tail->next = m; else s->head = m;
        s->tail = m;
        s->nMsgs++;
        if (s->nMsgs >= VCQ_QUEUE_WARN && !s->fWarned) {
            s->fWarned = TRUE;
            vchiq_ce_log("user: %u messages queued for service '%c%c%c%c' (application "
                "not reading?)", s->nMsgs, (s->dwFourCC >> 24) & 0xFF,
                (s->dwFourCC >> 16) & 0xFF, (s->dwFourCC >> 8) & 0xFF, s->dwFourCC & 0xFF);
        }
        LeaveCriticalSection(&s->cs);
        SetEvent(s->hEvent);
        break;

    case VCHIQ_SERVICE_CLOSED:
        s->fRemoteClosed = TRUE;
        SetEvent(s->hEvent);
        break;

    // vchiq_complete_bulk has already unlocked the pages and dropped the
    // stale cache lines
    case VCHIQ_BULK_TRANSMIT_DONE:
    case VCHIQ_BULK_RECEIVE_DONE:
        InterlockedExchange((LONG *)&s->fBulkOk, TRUE);
        SetEvent(s->hBulkEvent);
        break;

    case VCHIQ_BULK_TRANSMIT_ABORTED:
    case VCHIQ_BULK_RECEIVE_ABORTED:
        SetEvent(s->hBulkEvent);
        break;

    default:
        break;
    }
    return VCHIQ_SUCCESS;
}

// The parts of a service that need no VCHIQ
static void FreeServiceData(VCQ_SERVICE *s)
{
    if (s->pBulk != NULL) VirtualFree(s->pBulk, 0, MEM_RELEASE);
    if (s->hBulkEvent != NULL) CloseHandle(s->hBulkEvent);
    if (s->hEvent != NULL) CloseHandle(s->hEvent);
    DeleteCriticalSection(&s->csBulk);
    DeleteCriticalSection(&s->cs);
    LocalFree(s);
}

static void FreeService(VCQ_SERVICE *s)
{
    VCQ_MSG *m, *next;
    BOOL fClosed;

    // Wake receivers and wait until they have left
    s->fClosing = TRUE;
    while (s->nReceivers > 0) {
        SetEvent(s->hEvent);
        Sleep(1);
    }

    // No callbacks after this returns
    fClosed = (vchiq_close_service(s->h) == VCHIQ_SUCCESS);
    if (!fClosed && !s->fRemoteClosed)
        vchiq_ce_log("user: closing service '%c%c%c%c' failed",
            (s->dwFourCC >> 24) & 0xFF, (s->dwFourCC >> 16) & 0xFF,
            (s->dwFourCC >> 8) & 0xFF, s->dwFourCC & 0xFF);
    if (s->fBulkStuck && !fClosed) {
        // The VideoCore may still use it: leave it allocated
        vchiq_ce_log("user: bulk buffer of %u bytes left allocated", s->cbBulk);
        s->pBulk = NULL;
    }

    for (m = s->head; m != NULL; m = next) {
        next = m->next;
        LocalFree(m);
    }
    FreeServiceData(s);
}

static BOOL ServiceOpen(VCQ_OPEN *o, const VCHIQ_SERVICE_OPEN_IN *pIn, DWORD *phService)
{
    VCHIQ_SERVICE_PARAMS_T params;
    VCQ_SERVICE *s;
    int i, slot = -1;

    EnterCriticalSection(&o->cs);
    for (i = 0; i < VCQ_MAX_SERVICES; i++) {
        if (o->services[i] == NULL) {
            slot = i;
            o->services[i] = (VCQ_SERVICE *)1;  // reserved
            break;
        }
    }
    LeaveCriticalSection(&o->cs);
    if (slot < 0) {
        SetLastError(ERROR_TOO_MANY_OPEN_FILES);
        return FALSE;
    }

    s = (VCQ_SERVICE *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, sizeof(*s));
    if (s == NULL) goto fail;
    s->dwFourCC = pIn->dwFourCC;
    InitializeCriticalSection(&s->cs);
    InitializeCriticalSection(&s->csBulk);
    s->hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    s->hBulkEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (s->hEvent == NULL || s->hBulkEvent == NULL) {
        FreeServiceData(s);
        goto fail;
    }

    memset(&params, 0, sizeof(params));
    params.fourcc = (int)pIn->dwFourCC;
    params.callback = UserServiceCallback;
    params.userdata = s;
    params.version = (short)pIn->wVersion;
    params.version_min = (short)pIn->wVersionMin;
    if (vchiq_open_service_as(VchiqCeInstance(), &params, &s->h, (int)o->dwOwner) !=
        VCHIQ_SUCCESS) {
        vchiq_ce_log("user: the VideoCore refused service '%c%c%c%c' (version %u, min %u)",
            (pIn->dwFourCC >> 24) & 0xFF, (pIn->dwFourCC >> 16) & 0xFF,
            (pIn->dwFourCC >> 8) & 0xFF, pIn->dwFourCC & 0xFF,
            pIn->wVersion, pIn->wVersionMin);
        FreeServiceData(s);
        EnterCriticalSection(&o->cs);
        o->services[slot] = NULL;
        LeaveCriticalSection(&o->cs);
        SetLastError(ERROR_NOT_FOUND);
        return FALSE;
    }

    EnterCriticalSection(&o->cs);
    o->services[slot] = s;
    LeaveCriticalSection(&o->cs);
    *phService = (DWORD)slot + 1;
    return TRUE;

fail:
    EnterCriticalSection(&o->cs);
    o->services[slot] = NULL;
    LeaveCriticalSection(&o->cs);
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return FALSE;
}

// Looks up a service and counts the caller as a receiver/sender
static VCQ_SERVICE *ServiceGet(VCQ_OPEN *o, DWORD hService)
{
    VCQ_SERVICE *s = NULL;

    if (hService < 1 || hService > VCQ_MAX_SERVICES) return NULL;
    EnterCriticalSection(&o->cs);
    s = o->services[hService - 1];
    if (s == (VCQ_SERVICE *)1 || (s != NULL && s->fClosing)) s = NULL;
    if (s != NULL) InterlockedIncrement((LONG *)&s->nReceivers);
    LeaveCriticalSection(&o->cs);
    return s;
}

static void ServicePut(VCQ_SERVICE *s)
{
    InterlockedDecrement((LONG *)&s->nReceivers);
}

static BOOL ServiceClose(VCQ_OPEN *o, DWORD hService)
{
    VCQ_SERVICE *s;

    if (hService < 1 || hService > VCQ_MAX_SERVICES) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    EnterCriticalSection(&o->cs);
    s = o->services[hService - 1];
    if (s == (VCQ_SERVICE *)1) s = NULL;
    if (s != NULL) o->services[hService - 1] = NULL;
    LeaveCriticalSection(&o->cs);
    if (s == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    FreeService(s);
    return TRUE;
}

static BOOL MsgSend(VCQ_OPEN *o, PBYTE pBufIn, DWORD dwLenIn)
{
    const VCHIQ_MSG_SEND_HDR *pHdr = (const VCHIQ_MSG_SEND_HDR *)pBufIn;
    VCQ_SERVICE *s;
    VCHIQ_STATUS_T status;

    if (pBufIn == NULL || dwLenIn < sizeof(*pHdr) || pHdr->cbData == 0 ||
        pHdr->cbData > VCHIQ_MAX_MSG_BYTES || pHdr->cbData > dwLenIn - sizeof(*pHdr)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    s = ServiceGet(o, pHdr->hService);
    if (s == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    // The caller may just have written a buffer this message hands to the
    // VideoCore (e.g. a zero-copy MMAL input buffer, mapped uncached): get
    // those writes out of the ARM write buffer first (vc4disp's mailbox
    // thread does the same before every message)
    CacheRangeFlush(NULL, 0, CACHE_SYNC_WRITEBACK);
    status = vchiq_queue_message(s->h, VcCopyFromContext,
        (void *)(pBufIn + sizeof(*pHdr)), pHdr->cbData);
    ServicePut(s);
    if (status != VCHIQ_SUCCESS) {
        SetLastError(s->fRemoteClosed ? ERROR_HANDLE_EOF : ERROR_GEN_FAILURE);
        return FALSE;
    }
    return TRUE;
}

static BOOL MsgRecv(VCQ_OPEN *o, PBYTE pBufIn, DWORD dwLenIn, PBYTE pBufOut,
    DWORD dwLenOut, PDWORD pdwActualOut)
{
    const VCHIQ_MSG_RECV_IN *pIn = (const VCHIQ_MSG_RECV_IN *)pBufIn;
    VCQ_SERVICE *s;
    VCQ_MSG *m;
    DWORD dwStart, dwElapsed, dwSlice;
    BOOL fOk = FALSE;

    if (pBufIn == NULL || dwLenIn < sizeof(*pIn)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    s = ServiceGet(o, pIn->hService);
    if (s == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    dwStart = GetTickCount();
    for (;;) {
        EnterCriticalSection(&s->cs);
        m = s->head;
        if (m != NULL) {
            if (pdwActualOut != NULL) *pdwActualOut = m->cb;
            if (pBufOut == NULL || dwLenOut < m->cb) {
                LeaveCriticalSection(&s->cs);
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                break;
            }
            s->head = m->next;
            if (s->head == NULL) s->tail = NULL;
            s->nMsgs--;
            if (s->nMsgs < VCQ_QUEUE_WARN / 2) s->fWarned = FALSE;
            LeaveCriticalSection(&s->cs);
            memcpy(pBufOut, m->data, m->cb);
            LocalFree(m);
            fOk = TRUE;
            break;
        }
        LeaveCriticalSection(&s->cs);

        if (s->fRemoteClosed || s->fClosing) {
            SetLastError(ERROR_HANDLE_EOF);
            break;
        }
        dwElapsed = GetTickCount() - dwStart;
        if (pIn->dwTimeoutMs != INFINITE && dwElapsed >= pIn->dwTimeoutMs) {
            SetLastError(ERROR_TIMEOUT);
            break;
        }
        // Short slices so a close is noticed
        dwSlice = VCQ_RECV_SLICE_MS;
        if (pIn->dwTimeoutMs != INFINITE && pIn->dwTimeoutMs - dwElapsed < dwSlice)
            dwSlice = pIn->dwTimeoutMs - dwElapsed;
        WaitForSingleObject(s->hEvent, dwSlice);
    }

    ServicePut(s);
    return fOk;
}

// The service's bulk buffer, at least cb bytes (csBulk held)
static BOOL BulkBuffer(VCQ_SERVICE *s, DWORD cb)
{
    BYTE *p;

    if (cb <= s->cbBulk) return TRUE;
    cb = (cb + 0xFFFF) & ~0xFFFF;
    p = (BYTE *)VirtualAlloc(NULL, cb, MEM_COMMIT, PAGE_READWRITE);
    if (p == NULL) return FALSE;
    if (s->pBulk != NULL) VirtualFree(s->pBulk, 0, MEM_RELEASE);
    s->pBulk = p;
    s->cbBulk = cb;
    return TRUE;
}

static BOOL CopyCaller(void *pvDest, const void *pvSrc, DWORD cb)
{
    __try {
        memcpy(pvDest, pvSrc, cb);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return FALSE;
    }
    return TRUE;
}

static DWORD BulkRun(VCQ_SERVICE *s, void *pvCaller, DWORD cb, DWORD dwTimeoutMs,
    BOOL fSend)
{
    VCHIQ_STATUS_T status;
    DWORD dwStart, dwElapsed, dwSlice;

    if (s->fBulkStuck) return ERROR_BUSY;
    if (s->fRemoteClosed) return ERROR_HANDLE_EOF;
    if (!BulkBuffer(s, cb)) return ERROR_NOT_ENOUGH_MEMORY;
    if (fSend && !CopyCaller(s->pBulk, pvCaller, cb)) return ERROR_INVALID_PARAMETER;

    ResetEvent(s->hBulkEvent);
    InterlockedExchange((LONG *)&s->fBulkOk, FALSE);
    status = fSend ? vchiq_queue_bulk_transmit(s->h, s->pBulk, cb, NULL) :
        vchiq_queue_bulk_receive(s->h, s->pBulk, cb, NULL);
    if (status != VCHIQ_SUCCESS)
        return s->fRemoteClosed ? ERROR_HANDLE_EOF : ERROR_GEN_FAILURE;

    dwStart = GetTickCount();
    for (;;) {
        dwElapsed = GetTickCount() - dwStart;
        dwSlice = (dwElapsed < dwTimeoutMs) ? dwTimeoutMs - dwElapsed : 0;
        if (dwSlice > VCQ_RECV_SLICE_MS) dwSlice = VCQ_RECV_SLICE_MS;
        if (WaitForSingleObject(s->hBulkEvent, dwSlice) == WAIT_OBJECT_0) break;
        if (s->fClosing || dwElapsed >= dwTimeoutMs) {
            s->fBulkStuck = TRUE;
            if (s->fClosing) return ERROR_HANDLE_EOF;
            vchiq_ce_log("user: bulk %s of %u bytes timed out, service '%c%c%c%c'",
                fSend ? "send" : "receive", cb, (s->dwFourCC >> 24) & 0xFF,
                (s->dwFourCC >> 16) & 0xFF, (s->dwFourCC >> 8) & 0xFF,
                s->dwFourCC & 0xFF);
            return ERROR_TIMEOUT;
        }
    }
    if (!s->fBulkOk) return s->fRemoteClosed ? ERROR_HANDLE_EOF : ERROR_OPERATION_ABORTED;
    if (!fSend && !CopyCaller(pvCaller, s->pBulk, cb)) return ERROR_INVALID_PARAMETER;
    return ERROR_SUCCESS;
}

static BOOL BulkTransfer(VCQ_OPEN *o, PBYTE pBufIn, DWORD dwLenIn, BOOL fSend)
{
    VCHIQ_BULK_IN in;
    VCQ_SERVICE *s;
    void *pv = NULL;
    DWORD dwArg = fSend ? ARG_I_PTR : ARG_O_PTR, dwError;

    if (pBufIn == NULL || dwLenIn < sizeof(in)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    in = *(const VCHIQ_BULK_IN *)pBufIn;    // once: the caller can change it
    if (in.pvData == NULL || in.cbData == 0 || in.cbData > VCHIQ_MAX_BULK_BYTES) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (in.dwTimeoutMs > VCHIQ_MAX_BULK_WAIT_MS) in.dwTimeoutMs = VCHIQ_MAX_BULK_WAIT_MS;
    if (FAILED(CeOpenCallerBuffer(&pv, in.pvData, in.cbData, dwArg, FALSE))) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    s = ServiceGet(o, in.hService);
    if (s == NULL) {
        dwError = ERROR_INVALID_HANDLE;
    } else {
        EnterCriticalSection(&s->csBulk);
        dwError = BulkRun(s, pv, in.cbData, in.dwTimeoutMs, fSend);
        LeaveCriticalSection(&s->csBulk);
        ServicePut(s);
    }
    CeCloseCallerBuffer(pv, in.pvData, in.cbData, dwArg);
    if (dwError != ERROR_SUCCESS) {
        SetLastError(dwError);
        return FALSE;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// Memory
//

static void FreeMemNow(VCQ_MEM *b)
{
    FreePhysMem(b->pKernel);
    LocalFree(b);
}

// Nobody uses the block any more, neither here nor on the VideoCore
static void KeepOrFree(VCQ_MEM *b)
{
    BOOL fKeep;

    EnterCriticalSection(&g_csFreeing);
    fKeep = b->cb >= VCQ_KEEP_LEAST && g_cbKept + b->cb <= g_cbKeep;
    if (fKeep) {
        b->next = g_kept;
        g_kept = b;
        g_cbKept += b->cb;
    }
    LeaveCriticalSection(&g_csFreeing);
    if (!fKeep) FreeMemNow(b);
}

// A kept block of this size, 0: of any size
static VCQ_MEM *TakeKept(DWORD cb)
{
    VCQ_MEM **pp, *b = NULL;

    EnterCriticalSection(&g_csFreeing);
    for (pp = &g_kept; *pp != NULL; pp = &(*pp)->next) {
        if (cb == 0 || (*pp)->cb == cb) {
            b = *pp;
            *pp = b->next;
            g_cbKept -= b->cb;
            break;
        }
    }
    LeaveCriticalSection(&g_csFreeing);
    return b;
}

// Is a block of this size on its way back from the VideoCore?
static BOOL IsFreeing(DWORD cb)
{
    VCQ_MEM *b;

    EnterCriticalSection(&g_csFreeing);
    for (b = g_freeing; b != NULL && b->cb != cb; b = b->next) ;
    LeaveCriticalSection(&g_csFreeing);
    return b != NULL;
}

// A kept block of this size. One that has been freed, but not yet reported as
// RELEASED, is worth waiting for: with new memory in its place both would be
// taken, 3 MB for every picture of a 1080p decoder.
static VCQ_MEM *WaitForKept(DWORD cb)
{
    DWORD dwStart = GetTickCount();
    VCQ_MEM *b = TakeKept(cb);

    if (b != NULL || g_cbKeep == 0 || cb < VCQ_KEEP_LEAST || !IsFreeing(cb)) return b;
    do {
        Sleep(VCQ_KEEP_POLL_MS);
        b = TakeKept(cb);
    } while (b == NULL && IsFreeing(cb) && GetTickCount() - dwStart < VCQ_KEEP_WAIT_MS);
    if (b == NULL) b = TakeKept(cb);
    vchiq_ce_log("user: waited %u ms for a block of %u KB: %s", GetTickCount() - dwStart,
        cb / 1024, b != NULL ? "released" : "still in use, taking new memory");
    return b;
}

// VCHIQ slot handler thread (vcsm.c)
static void OnReleased(DWORD dwKernelId)
{
    VCQ_MEM **pp, *b = NULL;

    EnterCriticalSection(&g_csFreeing);
    for (pp = &g_freeing; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->dwId == dwKernelId) {
            b = *pp;
            *pp = b->next;
            break;
        }
    }
    if (b != NULL) {
        // From one list to the other without a gap (WaitForKept)
        InterlockedDecrement(&g_nBlocks);
        InterlockedExchangeAdd(&g_cbBlocks, -(LONG)b->cb);
        InterlockedIncrement(&g_nReleased);
        KeepOrFree(b);
    }
    LeaveCriticalSection(&g_csFreeing);
    if (b == NULL) {
        vchiq_ce_log("user: RELEASED for unknown kernel id 0x%x", dwKernelId);
    }
}

static void UnmapUser(VCQ_MEM *b)
{
    BYTE *pBase;

    if (b->pUser == NULL) return;
    // The caller's mapping is gone already if the owner has exited and the
    // caller is someone else (device manager cleaning up)
    if (b->dwOwner == GetCallerVMProcessId()) {
        // VirtualAllocCopyEx registered the reservation at the 64 KB block base
        pBase = b->pUser - ((DWORD)b->pKernel & 0xFFFF);
        if (!VirtualFreeEx((HANDLE)b->dwOwner, pBase, 0, MEM_RELEASE)) {
            vchiq_ce_log("user: VirtualFreeEx(0x%08x) failed (%d)", (DWORD)pBase,
                GetLastError());
        }
    }
    b->pUser = NULL;
}

// Unmaps the block and hands it to the VideoCore for release.
//
// The block goes on the RELEASED list BEFORE the FREE is sent: the RELEASED
// can arrive on the slot handler thread within a millisecond, before
// VcsmFree returns, and then found nothing, so the block was never freed
// (2026-11-30: 1-4 blocks of 768 KB / 3 MB lost per vdectest run).
static void ReleaseMem(VCQ_MEM *b)
{
    VCQ_MEM **pp;
    DWORD dwVcHandle, cb;

    UnmapUser(b);

    if (!VcsmReleaseCallbacks(0)) {
        VcsmFree(b->dwVcHandle);
        vchiq_ce_log("user: no release callbacks; %u bytes at pa 0x%08x left allocated",
            b->cb, b->pa);
        return;
    }
    EnterCriticalSection(&g_csFreeing);
    b->next = g_freeing;
    g_freeing = b;
    LeaveCriticalSection(&g_csFreeing);

    dwVcHandle = b->dwVcHandle;
    cb = b->cb;
    if (!VcsmFree(dwVcHandle)) {
        // The FREE was not sent, so no RELEASED can have taken the block:
        // off the list again, and it stays allocated
        EnterCriticalSection(&g_csFreeing);
        for (pp = &g_freeing; *pp != NULL; pp = &(*pp)->next) {
            if (*pp == b) {
                *pp = b->next;
                break;
            }
        }
        LeaveCriticalSection(&g_csFreeing);
        vchiq_ce_log("user: FREE of vc handle 0x%08x failed; %u bytes left allocated",
            dwVcHandle, cb);
    }
}

static BOOL MemAlloc(VCQ_OPEN *o, PBYTE pBufIn, DWORD dwLenIn, PBYTE pBufOut,
    DWORD dwLenOut, PDWORD pdwActualOut)
{
    VCHIQ_MEM_INFO *pInfo = (VCHIQ_MEM_INFO *)pBufOut;
    VCQ_MEM *b, *other;
    DWORD cb, dwCaller = GetCallerVMProcessId();

    if (pBufIn == NULL || dwLenIn < sizeof(DWORD) || pInfo == NULL ||
        dwLenOut < sizeof(*pInfo)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    cb = *(const DWORD *)pBufIn;
    if (cb == 0 || cb > 64 * 1024 * 1024) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    cb = (cb + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    b = WaitForKept(cb);
    if (b == NULL) {
        b = (VCQ_MEM *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, sizeof(*b));
        if (b == NULL) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        b->cb = cb;
    }
    b->dwId = (DWORD)InterlockedIncrement((LONG *)&g_nextMemId);
    b->dwOwner = dwCaller;

    while (b->pKernel == NULL) {
        b->pKernel = (BYTE *)AllocPhysMem(cb, PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &b->pa);
        if (b->pKernel != NULL) break;
        // Kept blocks of other sizes must not stand in the way
        other = TakeKept(0);
        if (other == NULL) break;
        FreeMemNow(other);
    }
    if (b->pKernel == NULL) {
        vchiq_ce_log("user: cannot allocate %u contiguous bytes", cb);
        LocalFree(b);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    memset(b->pKernel, 0, cb);

    b->pUser = (BYTE *)VirtualAllocCopyEx(GetCurrentProcess(), (HANDLE)dwCaller,
        b->pKernel, cb, PAGE_READWRITE | PAGE_NOCACHE);
    if (b->pUser == NULL) {
        vchiq_ce_log("user: VirtualAllocCopyEx of %u bytes failed (%d)", cb,
            GetLastError());
        FreeMemNow(b);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    if (!VcsmImport(VCSM_IMPORT_ALIAS | b->pa, cb, b->dwId, "ceonpi-user",
        &b->dwVcHandle)) {
        UnmapUser(b);
        FreeMemNow(b);      // the VideoCore never had it
        SetLastError(ERROR_GEN_FAILURE);
        return FALSE;
    }

    EnterCriticalSection(&o->cs);
    b->next = o->mem;
    o->mem = b;
    LeaveCriticalSection(&o->cs);
    InterlockedIncrement(&g_nBlocks);
    InterlockedExchangeAdd(&g_cbBlocks, (LONG)cb);
    InterlockedIncrement(&g_nAllocs);

    pInfo->dwId = b->dwId;
    pInfo->pvUser = b->pUser;
    pInfo->dwBusAddr = VCSM_IMPORT_ALIAS | b->pa;
    pInfo->dwVcHandle = b->dwVcHandle;
    pInfo->cbSize = cb;
    if (pdwActualOut != NULL) *pdwActualOut = sizeof(*pInfo);
    return TRUE;
}

static BOOL MemFree(VCQ_OPEN *o, PBYTE pBufIn, DWORD dwLenIn)
{
    VCQ_MEM **pp, *b = NULL;
    DWORD dwId;

    if (pBufIn == NULL || dwLenIn < sizeof(DWORD)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    dwId = *(const DWORD *)pBufIn;

    EnterCriticalSection(&o->cs);
    for (pp = &o->mem; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->dwId == dwId) {
            b = *pp;
            *pp = b->next;
            break;
        }
    }
    LeaveCriticalSection(&o->cs);
    if (b == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    ReleaseMem(b);
    return TRUE;
}

static BOOL MemStats(PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    VCHIQ_MEM_STATS st;
    VCQ_MEM *b;

    if (pBufOut == NULL || dwLenOut < sizeof(st)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    memset(&st, 0, sizeof(st));
    EnterCriticalSection(&g_csFreeing);
    for (b = g_freeing; b != NULL; b = b->next) {
        st.nReleasing++;
        st.cbReleasing += b->cb;
    }
    LeaveCriticalSection(&g_csFreeing);
    st.nBlocks = (DWORD)g_nBlocks;
    st.cbBlocks = (DWORD)g_cbBlocks;
    st.nAllocs = (DWORD)g_nAllocs;
    st.nReleased = (DWORD)g_nReleased;
    memcpy(pBufOut, &st, sizeof(st));
    if (pdwActualOut != NULL) *pdwActualOut = sizeof(st);
    return TRUE;
}

//------------------------------------------------------------------------------
// Stream interface
//

BOOL VcqUserInit(DWORD dwKeepKB)
{
    InitializeCriticalSection(&g_csFreeing);
    g_cbKeep = dwKeepKB * 1024;

    VcsmSetReleasedCallback(OnReleased);
    return TRUE;
}

DWORD VcqUserOpen(void)
{
    VCQ_OPEN *o = (VCQ_OPEN *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, sizeof(*o));

    if (o == NULL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    o->dwSig = VCQ_OPEN_SIG;
    o->dwOwner = GetCallerVMProcessId();
    InitializeCriticalSection(&o->cs);
    return (DWORD)o;
}

BOOL VcqUserClose(DWORD hOpen)
{
    VCQ_OPEN *o = (VCQ_OPEN *)hOpen;
    VCQ_SERVICE *s;
    VCQ_MEM *b, *next;
    int i, nServices = 0, nMem = 0;

    if (o == NULL || o->dwSig != VCQ_OPEN_SIG) return FALSE;
    o->dwSig = 0;

    // Services first: closing the MMAL service makes the firmware destroy
    // the components, which drop their references on our blocks
    for (i = 0; i < VCQ_MAX_SERVICES; i++) {
        EnterCriticalSection(&o->cs);
        s = o->services[i];
        o->services[i] = NULL;
        LeaveCriticalSection(&o->cs);
        if (s != NULL && s != (VCQ_SERVICE *)1) {
            FreeService(s);
            nServices++;
        }
    }
    for (b = o->mem; b != NULL; b = next) {
        next = b->next;
        ReleaseMem(b);
        nMem++;
    }
    if (nServices > 0 || nMem > 0) {
        vchiq_ce_log("user: handle closed, %d services closed, %d memory blocks "
            "released; all handles: %d blocks (%d KB) not yet released by the VideoCore",
            nServices, nMem, g_nBlocks, g_cbBlocks / 1024);
    }
    DeleteCriticalSection(&o->cs);
    LocalFree(o);
    return TRUE;
}

BOOL VcqUserIoControl(DWORD hOpen, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
    PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    VCQ_OPEN *o = (VCQ_OPEN *)hOpen;
    DWORD hService;

    if (o == NULL || o->dwSig != VCQ_OPEN_SIG) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    switch (dwCode) {
    case IOCTL_VCHIQ_SERVICE_OPEN:
        if (pBufIn == NULL || dwLenIn < sizeof(VCHIQ_SERVICE_OPEN_IN) ||
            pBufOut == NULL || dwLenOut < sizeof(DWORD)) {
            break;
        }
        if (!ServiceOpen(o, (const VCHIQ_SERVICE_OPEN_IN *)pBufIn, &hService))
            return FALSE;
        *(DWORD *)pBufOut = hService;
        if (pdwActualOut != NULL) *pdwActualOut = sizeof(DWORD);
        return TRUE;

    case IOCTL_VCHIQ_SERVICE_CLOSE:
        if (pBufIn == NULL || dwLenIn < sizeof(DWORD)) break;
        return ServiceClose(o, *(const DWORD *)pBufIn);

    case IOCTL_VCHIQ_MSG_SEND:
        return MsgSend(o, pBufIn, dwLenIn);

    case IOCTL_VCHIQ_MSG_RECV:
        return MsgRecv(o, pBufIn, dwLenIn, pBufOut, dwLenOut, pdwActualOut);

    case IOCTL_VCHIQ_BULK_SEND:
        return BulkTransfer(o, pBufIn, dwLenIn, TRUE);

    case IOCTL_VCHIQ_BULK_RECV:
        return BulkTransfer(o, pBufIn, dwLenIn, FALSE);

    case IOCTL_VCHIQ_MEM_ALLOC:
        return MemAlloc(o, pBufIn, dwLenIn, pBufOut, dwLenOut, pdwActualOut);

    case IOCTL_VCHIQ_MEM_FREE:
        return MemFree(o, pBufIn, dwLenIn);

    case IOCTL_VCHIQ_MEM_STATS:
        return MemStats(pBufOut, dwLenOut, pdwActualOut);

    default:
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }

    SetLastError(ERROR_INVALID_PARAMETER);
    return FALSE;
}
