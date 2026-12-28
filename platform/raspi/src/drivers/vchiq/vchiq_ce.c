//
// vchiq_ce.c - VCHIQ platform layer for the BCM2835 on Windows CE (CEonPi)
//
// What the core (vchiq_core.c, from FreeBSD sys/contrib/vchiq) expects from
// its platform, done for a CE kernel-mode driver:
//
//  - Slot memory: one physically contiguous, uncached block (AllocPhysMem)
//    of TOTAL_SLOTS slots plus a fragments area, handed to the VideoCore by
//    its bus address with the firmware property tag VCHIQ_INIT (0x00048010,
//    as current Linux does; FreeBSD writes mailbox channel 3 instead).
//  - Doorbells: the VideoCore rings ARM doorbell 0; the OAL routes it to
//    SYSINTR_VCHIQ and masks it; our IST reads BELL0 (which clears it),
//    polls the core's events and calls InterruptDone. remote_event_signal
//    rings the VideoCore through BELL2.
//  - Bulk transfers: page lists (vchiq_pagelist.h) built from LockPages.
//    Used by VCQ1:'s BULK_SEND/BULK_RECV (vchiquser.c, kernel buffers) for
//    OpenGL ES; verified on a Pi 1 B and a Pi 3 B (gltest). Buffers must be
//    kernel memory; receive buffers must start on a cache line and own
//    their last one (no "fragments" handling).
//  - The Linux autosuspend machinery (vchiq_arm.c) is not ported: use counts
//    are plain counters, suspend is never requested. The VideoCore's
//    REMOTE_USE requests are acknowledged by a small keep-alive thread, as
//    Linux's keep-alive thread does.
//  - OS primitives for vchiq_cecompat.h: semaphores, mutexes, threads,
//    logging.
//
// Based on FreeBSD vchiq_2835_arm.c / vchiq_kmod.c / vchiq_arm.c (Broadcom,
// BSD/GPL dual licence, used under the BSD terms); written for CE.
//
// CE headers first: vchiq_cecompat.h defines Linux-style macros (current,
// inline, __init, ...) that must not reach them
#include <windows.h>
#include <nkintr.h>
#include <winioctl.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <kernsdk.h>           // LockPages / UnlockPages
#include <image_cfg.h>
#include <stdarg.h>
#include <stdio.h>

#include "vchiq_core.h"
#include "vchiq_arm.h"
#include "vchiq_2835.h"
#include "vchiq_ce.h"

// FreeBSD vchiq_2835_arm.c
#define TOTAL_SLOTS             (VCHIQ_SLOT_ZERO_SLOTS + 2 * 32)
// ARM data cache line: 32 bytes on the ARM1176 (Pi 1), 64 on the Cortex-A7
// and A53 (Pi 2/3; Linux bcm2836-vchiq uses 64). The BSP's image_cfg.h
// gives it as RASPI_CACHE_LINE_SIZE when it is not 32.
#ifdef RASPI_CACHE_LINE_SIZE
#define CACHE_LINE_SIZE         RASPI_CACHE_LINE_SIZE
#else
#define CACHE_LINE_SIZE         32
#endif
#define FRAGMENT_SIZE           (2 * CACHE_LINE_SIZE)
#define MAX_FRAGMENTS           (VCHIQ_NUM_CURRENT_BULKS * 2)

#define KEEPALIVE_VER           1
#define KEEPALIVE_VER_MIN       KEEPALIVE_VER

// Log levels the core and vchiq_arm.h refer to
int vchiq_arm_log_level = VCHIQ_LOG_DEFAULT;
int vchiq_susp_log_level = VCHIQ_LOG_DEFAULT;

static VCHIQ_STATE_T g_state;
static VCHIQ_CE_CONFIG g_cfg;

static BYTE *g_pSlotMem;                // kernel VA, uncached
static DWORD g_paSlotMem;               // ARM physical
static DWORD g_cbSlotMem;               // slots only (fragments follow)
static DWORD g_cbFragMem;

static volatile DWORD *g_pDoorbells;    // BELL0 .. BELL3
static HANDLE g_hIntrEvent;
static HANDLE g_hIstThread;
static volatile LONG g_nDoorbells;

static CRITICAL_SECTION g_csUseCount;

static VCHIQ_INSTANCE_T g_driverInstance;

// Keep-alive (VideoCore REMOTE_USE / REMOTE_RELEASE requests)
static HANDLE g_hKaEvent;
static volatile LONG g_nKaUse;
static volatile LONG g_nKaRelease;
static volatile LONG g_fKaStarted;

//==============================================================================
// OS primitives (vchiq_cecompat.h)
//==============================================================================

// Out of line on purpose: the call is the compiler barrier. The slot memory
// is uncached (strongly ordered), so the VideoCore needs no barrier
// instruction for it. With several cores (raspi2 BSP_SMP) the core also
// orders ordinary cached memory between threads on different cores: the
// kernel's InterlockedExchange is then a ldrex/strex between two DMBs (the
// VS2008 ARM compiler has no DMB intrinsic). On one core it is a plain swap.
static volatile LONG g_lBarrier;

void vchiq_ce_barrier(void)
{
    InterlockedExchange(&g_lBarrier, 0);
}

// C99 printf formats to the CE CRT: drop 'z' (size_t is 32 bits), 'j' and
// 'll' become I64.
static void ConvertFormat(const char *in, char *out, size_t cbOut)
{
    size_t o = 0;

    while (*in != '\0' && o + 4 < cbOut) {
        if (*in != '%') {
            out[o++] = *in++;
            continue;
        }
        out[o++] = *in++;
        if (*in == '%') {
            out[o++] = *in++;
            continue;
        }
        while (*in != '\0' && strchr("-+ #0123456789.*", *in) != NULL &&
            o + 4 < cbOut) {
            out[o++] = *in++;
        }
        if (*in == 'z') {
            in++;
        } else if (*in == 'j') {
            in++;
            out[o++] = 'I'; out[o++] = '6'; out[o++] = '4';
        } else if (in[0] == 'l' && in[1] == 'l') {
            in += 2;
            out[o++] = 'I'; out[o++] = '6'; out[o++] = '4';
        }
    }
    out[o] = '\0';
}

static int VSnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    char fmt2[256];
    int n;

    if (size == 0) return 0;
    ConvertFormat(fmt, fmt2, sizeof(fmt2));
    n = _vsnprintf(buf, size, fmt2, args);
    if (n < 0 || (size_t)n >= size) {
        buf[size - 1] = '\0';
        n = (int)size - 1;
    }
    return n;
}

int vchiq_ce_snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    int n;

    va_start(args, fmt);
    n = VSnprintf(buf, size, fmt, args);
    va_end(args);
    return n;
}

void vchiq_ce_log(const char *fmt, ...)
{
    char buf[512];
    WCHAR wbuf[512];
    va_list args;
    int n, i;

    va_start(args, fmt);
    n = VSnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    // The core ends some messages with "\n"; RETAILMSG adds the line end
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    for (i = 0; i <= n; i++) wbuf[i] = (WCHAR)(BYTE)buf[i];

    RETAILMSG(1, (L"vchiq: %s\r\n", wbuf));
}

void vchiq_ce_bug(const char *file, int line)
{
    vchiq_ce_log("BUG at %s:%d", file, line);
}

int vchiq_ce_current_pid(void)
{
    return (int)GetCurrentThreadId();
}

void _sema_init(struct semaphore *s, int value)
{
    s->h = CreateSemaphore(NULL, value, 0x7FFFFFFF, NULL);
    if (s->h == NULL) vchiq_ce_log("CreateSemaphore failed (%d)", GetLastError());
}

void _sema_destroy(struct semaphore *s)
{
    if (s->h != NULL) CloseHandle(s->h);
    s->h = NULL;
}

void down(struct semaphore *s)
{
    WaitForSingleObject(s->h, INFINITE);
}

int down_interruptible(struct semaphore *s)
{
    WaitForSingleObject(s->h, INFINITE);
    return 0;
}

int down_trylock(struct semaphore *s)
{
    return (WaitForSingleObject(s->h, 0) == WAIT_OBJECT_0) ? 0 : 1;
}

void up(struct semaphore *s)
{
    ReleaseSemaphore(s->h, 1, NULL);
}

void lmutex_init(struct mutex *m)
{
    m->h = CreateSemaphore(NULL, 1, 1, NULL);
    if (m->h == NULL) vchiq_ce_log("CreateSemaphore (mutex) failed (%d)", GetLastError());
}

void lmutex_destroy(struct mutex *m)
{
    if (m->h != NULL) CloseHandle(m->h);
    m->h = NULL;
}

void lmutex_lock(struct mutex *m)
{
    WaitForSingleObject(m->h, INFINITE);
}

void lmutex_unlock(struct mutex *m)
{
    ReleaseSemaphore(m->h, 1, NULL);
}

typedef struct {
    int (*fn)(void *);
    void *data;
} THREAD_START;

static DWORD WINAPI ThreadTrampoline(LPVOID pv)
{
    THREAD_START start = *(THREAD_START *)pv;

    LocalFree(pv);
    return (DWORD)start.fn(start.data);
}

VCHIQ_THREAD_T vchiq_thread_create(int (*fn)(void *), void *data, const char *name)
{
    THREAD_START *pStart;
    HANDLE hThread;
    DWORD dwId = 0;

    pStart = (THREAD_START *)LocalAlloc(LMEM_FIXED, sizeof(*pStart));
    if (pStart == NULL) return NULL;
    pStart->fn = fn;
    pStart->data = data;

    hThread = CreateThread(NULL, 0, ThreadTrampoline, pStart, CREATE_SUSPENDED, &dwId);
    if (hThread == NULL) {
        vchiq_ce_log("CreateThread(%s) failed (%d)", name, GetLastError());
        LocalFree(pStart);
        return NULL;
    }
    CeSetThreadPriority(hThread, g_cfg.nThreadPriority);
    ResumeThread(hThread);
    CloseHandle(hThread);
    return (VCHIQ_THREAD_T)(ULONG_PTR)dwId;
}

//==============================================================================
// Platform functions the core calls
//==============================================================================

VCHIQ_STATE_T *vchiq_get_state(void)
{
    return ((g_state.remote != NULL) && (g_state.remote->initialised == 1)) ?
        &g_state : NULL;
}

VCHIQ_STATUS_T vchiq_platform_init_state(VCHIQ_STATE_T *state)
{
    state->platform_state = NULL;
    return VCHIQ_SUCCESS;
}

void remote_event_signal(REMOTE_EVENT_T *event)
{
    wmb();
    event->fired = 1;
    dsb();
    if (event->armed) {
        // Ring the VideoCore's doorbell
        g_pDoorbells[VCHIQ_BELL2 / sizeof(DWORD)] = 0;
    }
}

// Bulk transfers ---------------------------------------------------------------

typedef struct {
    PAGELIST_T *pagelist;       // uncached, physically contiguous
    DWORD paPagelist;
    void *buf;
    DWORD size;
    int dir;
} BULKINFO_T;

static void FreeBulkInfo(BULKINFO_T *bi)
{
    DWORD base = (DWORD)bi->buf & ~(PAGE_SIZE - 1);
    DWORD end = ((DWORD)bi->buf + bi->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    UnlockPages((LPVOID)base, end - base);
    if (bi->pagelist != NULL) FreePhysMem(bi->pagelist);
    LocalFree(bi);
}

VCHIQ_STATUS_T vchiq_prepare_bulk_data(VCHIQ_BULK_T *bulk,
    VCHI_MEM_HANDLE_T memhandle, void *offset, int size, int dir)
{
    BULKINFO_T *bi;
    DWORD *pfns = NULL;
    DWORD addr = (DWORD)offset;
    DWORD pageOffset = addr & (PAGE_SIZE - 1);
    DWORD base = addr & ~(PAGE_SIZE - 1);
    DWORD numPages = (pageOffset + (DWORD)size + PAGE_SIZE - 1) / PAGE_SIZE;
    DWORD cbPagelist, i, run, nAddrs, busBase, busNext, pfnShift;

    if (memhandle != VCHI_MEM_HANDLE_INVALID || size <= 0) return VCHIQ_ERROR;

    // A receive into a shared cache line would need the fragments copy
    // (FreeBSD create_pagelist / free_pagelist); not done here. The start is
    // checked; the caller must own the whole last line when size is odd.
    if (dir == VCHIQ_BULK_RECEIVE && (addr & (CACHE_LINE_SIZE - 1)) != 0) {
        vchiq_ce_log("bulk receive at 0x%08x, %d bytes: not cache-line aligned "
            "(not supported)", addr, size);
        return VCHIQ_ERROR;
    }

    bi = (BULKINFO_T *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, sizeof(*bi));
    pfns = (DWORD *)LocalAlloc(LMEM_FIXED, numPages * sizeof(DWORD));
    if (bi == NULL || pfns == NULL) goto fail;
    bi->buf = offset;
    bi->size = (DWORD)size;
    bi->dir = dir;

    if (!LockPages((LPVOID)base, numPages * PAGE_SIZE, pfns,
        LOCKFLAG_READ | ((dir == VCHIQ_BULK_RECEIVE) ? LOCKFLAG_WRITE : 0))) {
        vchiq_ce_log("bulk: LockPages(0x%08x, %u pages) failed (%d)", base,
            numPages, GetLastError());
        goto fail;
    }

    cbPagelist = sizeof(PAGELIST_T) + numPages * sizeof(uint32_t);
    bi->pagelist = (PAGELIST_T *)AllocPhysMem(PAGE_ALIGN(cbPagelist),
        PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &bi->paPagelist);
    if (bi->pagelist == NULL) {
        vchiq_ce_log("bulk: cannot allocate a page list");
        UnlockPages((LPVOID)base, numPages * PAGE_SIZE);
        goto fail;
    }

    bi->pagelist->length = (uint32_t)size;
    bi->pagelist->type = (dir == VCHIQ_BULK_RECEIVE) ? PAGELIST_READ : PAGELIST_WRITE;
    bi->pagelist->offset = (uint16_t)pageOffset;

    // Runs of physically contiguous pages: bus address | (pages - 1)
    pfnShift = (DWORD)UserKInfo[KINX_PFN_SHIFT];
    nAddrs = 0;
    run = 0;
    busBase = (pfns[0] << pfnShift) + g_cfg.dwBusOffset;
    busNext = busBase + PAGE_SIZE;
    for (i = 1; i < numPages; i++) {
        DWORD bus = (pfns[i] << pfnShift) + g_cfg.dwBusOffset;
        if (bus == busNext && run < PAGE_SIZE - 1) {
            busNext += PAGE_SIZE;
            run++;
        } else {
            bi->pagelist->addrs[nAddrs++] = busBase | run;
            busBase = bus;
            busNext = bus + PAGE_SIZE;
            run = 0;
        }
    }
    bi->pagelist->addrs[nAddrs++] = busBase | run;
    LocalFree(pfns);

    CacheRangeFlush(offset, (DWORD)size,
        (dir == VCHIQ_BULK_RECEIVE) ? CACHE_SYNC_DISCARD : CACHE_SYNC_WRITEBACK);

    bulk->handle = memhandle;
    bulk->data = (void *)(bi->paPagelist + g_cfg.dwBusOffset);
    bulk->remote_data = bi;     // not used by the slave side
    return VCHIQ_SUCCESS;

fail:
    if (pfns != NULL) LocalFree(pfns);
    if (bi != NULL) LocalFree(bi);
    return VCHIQ_ERROR;
}

void vchiq_complete_bulk(VCHIQ_BULK_T *bulk)
{
    BULKINFO_T *bi;

    if (bulk == NULL || bulk->remote_data == NULL) return;
    bi = (BULKINFO_T *)bulk->remote_data;
    bulk->remote_data = NULL;

    // Drop any line the CPU may have pulled in while the VideoCore wrote
    if (bi->dir == VCHIQ_BULK_RECEIVE && bulk->actual > 0) {
        CacheRangeFlush(bi->buf, bi->size, CACHE_SYNC_DISCARD);
    }
    FreeBulkInfo(bi);
}

void vchiq_transfer_bulk(VCHIQ_BULK_T *bulk)
{
    // Only the master (VideoCore) side transfers bulk data
    (void)bulk;
    BUG();
}

// Use counts (Linux autosuspend reduced to counters) ---------------------------

VCHIQ_STATUS_T vchiq_use_service_internal(VCHIQ_SERVICE_T *service)
{
    EnterCriticalSection(&g_csUseCount);
    service->service_use_count++;
    LeaveCriticalSection(&g_csUseCount);
    return VCHIQ_SUCCESS;
}

VCHIQ_STATUS_T vchiq_release_service_internal(VCHIQ_SERVICE_T *service)
{
    VCHIQ_STATUS_T status = VCHIQ_SUCCESS;

    EnterCriticalSection(&g_csUseCount);
    if (service->service_use_count > 0)
        service->service_use_count--;
    else
        status = VCHIQ_ERROR;
    LeaveCriticalSection(&g_csUseCount);
    return status;
}

VCHIQ_STATUS_T vchiq_check_service(VCHIQ_SERVICE_T *service)
{
    if (service == NULL || service->state == NULL) return VCHIQ_ERROR;
    return (service->service_use_count > 0) ? VCHIQ_SUCCESS : VCHIQ_ERROR;
}

VCHIQ_STATUS_T vchiq_use_service(VCHIQ_SERVICE_HANDLE_T handle)
{
    VCHIQ_SERVICE_T *service = find_service_by_handle(handle);
    VCHIQ_STATUS_T status = VCHIQ_ERROR;

    if (service) {
        status = vchiq_use_service_internal(service);
        unlock_service(service);
    }
    return status;
}

VCHIQ_STATUS_T vchiq_use_service_no_resume(VCHIQ_SERVICE_HANDLE_T handle)
{
    return vchiq_use_service(handle);
}

VCHIQ_STATUS_T vchiq_release_service(VCHIQ_SERVICE_HANDLE_T handle)
{
    VCHIQ_SERVICE_T *service = find_service_by_handle(handle);
    VCHIQ_STATUS_T status = VCHIQ_ERROR;

    if (service) {
        status = vchiq_release_service_internal(service);
        unlock_service(service);
    }
    return status;
}

// Keep-alive -------------------------------------------------------------------

static VCHIQ_STATUS_T KeepAliveCallback(VCHIQ_REASON_T reason,
    VCHIQ_HEADER_T *header, VCHIQ_SERVICE_HANDLE_T handle, void *bulk_user)
{
    (void)bulk_user;
    if (reason == VCHIQ_MESSAGE_AVAILABLE) vchiq_release_message(handle, header);
    return VCHIQ_SUCCESS;
}

static int KeepAliveThread(void *v)
{
    VCHIQ_STATE_T *state = (VCHIQ_STATE_T *)v;
    VCHIQ_INSTANCE_T instance;
    VCHIQ_SERVICE_HANDLE_T hKeep;
    VCHIQ_SERVICE_PARAMS_T params;

    // A listening 'KEEP' service, as Linux's keep-alive thread adds
    if (vchiq_initialise(&instance) == VCHIQ_SUCCESS &&
        vchiq_connect(instance) == VCHIQ_SUCCESS) {
        memset(&params, 0, sizeof(params));
        params.fourcc = VCHIQ_MAKE_FOURCC('K', 'E', 'E', 'P');
        params.callback = KeepAliveCallback;
        params.version = KEEPALIVE_VER;
        params.version_min = KEEPALIVE_VER_MIN;
        if (vchiq_add_service(instance, &params, &hKeep) != VCHIQ_SUCCESS)
            vchiq_ce_log("keep-alive: cannot add the KEEP service");
    } else {
        vchiq_ce_log("keep-alive: cannot connect an instance");
    }

    for (;;) {
        LONG uc, rc;

        WaitForSingleObject(g_hKaEvent, INFINITE);
        rc = InterlockedExchange((LONG *)&g_nKaRelease, 0);
        uc = InterlockedExchange((LONG *)&g_nKaUse, 0);
        (void)rc;   // releases need no answer
        while (uc-- > 0) {
            if (vchiq_send_remote_use_active(state) != VCHIQ_SUCCESS)
                vchiq_ce_log("keep-alive: REMOTE_USE_ACTIVE not sent");
        }
    }
    return 0;
}

void vchiq_on_remote_use(VCHIQ_STATE_T *state)
{
    (void)state;
    InterlockedIncrement((LONG *)&g_nKaUse);
    SetEvent(g_hKaEvent);
}

void vchiq_on_remote_release(VCHIQ_STATE_T *state)
{
    (void)state;
    InterlockedIncrement((LONG *)&g_nKaRelease);
    SetEvent(g_hKaEvent);
}

void vchiq_on_remote_use_active(VCHIQ_STATE_T *state)
{
    (void)state;
}

void vchiq_platform_conn_state_changed(VCHIQ_STATE_T *state,
    VCHIQ_CONNSTATE_T oldstate, VCHIQ_CONNSTATE_T newstate)
{
    (void)oldstate;
    if (newstate == VCHIQ_CONNSTATE_CONNECTED &&
        InterlockedExchange((LONG *)&g_fKaStarted, 1) == 0) {
        if (vchiq_thread_create(KeepAliveThread, state, "VCHIQka") == NULL)
            vchiq_ce_log("cannot start the keep-alive thread");
    }
}

// Suspend/resume: not supported ------------------------------------------------

void vchiq_platform_check_suspend(VCHIQ_STATE_T *state) { (void)state; }
void vchiq_platform_paused(VCHIQ_STATE_T *state) { (void)state; }
void vchiq_platform_resumed(VCHIQ_STATE_T *state) { (void)state; }
VCHIQ_STATUS_T vchiq_platform_resume(VCHIQ_STATE_T *state) { (void)state; return VCHIQ_SUCCESS; }
void vchiq_platform_handle_timeout(VCHIQ_STATE_T *state) { (void)state; }

// State dumps (debugging only) -------------------------------------------------

void vchiq_dump(void *dump_context, const char *str, int len)
{
    (void)dump_context;
    (void)len;
    vchiq_ce_log("%s", str);
}

void vchiq_dump_platform_state(void *dump_context)
{
    (void)dump_context;
    vchiq_ce_log("  Platform: 2835 (VC master), CE");
}

void vchiq_dump_platform_instances(void *dump_context) { (void)dump_context; }

void vchiq_dump_platform_service_state(void *dump_context, VCHIQ_SERVICE_T *service)
{
    (void)dump_context;
    (void)service;
}

//==============================================================================
// Driver interface (vchiq_ce.h)
//==============================================================================

static DWORD WINAPI DoorbellIst(LPVOID pv)
{
    DWORD status;

    (void)pv;
    for (;;) {
        WaitForSingleObject(g_hIntrEvent, INFINITE);

        // Reading BELL0 clears the doorbell
        status = g_pDoorbells[VCHIQ_BELL0 / sizeof(DWORD)];
        if (status & VCHIQ_BELL0_RUNG) {
            InterlockedIncrement((LONG *)&g_nDoorbells);
            remote_event_pollall(&g_state);
        }
        InterruptDone(g_cfg.dwSysIntr);
    }
    return 0;
}

// Sends one property tag through the OAL (IOCTL_HAL_MY_MAILBOX_PROPERTY).
// Returns TRUE with *pdwValue = the first value word of the answer.
static BOOL PropertyTag(DWORD dwTag, DWORD dwValue, DWORD *pdwValue)
{
    DWORD tag[4], dwOut = 0;

    tag[0] = dwTag;
    tag[1] = sizeof(DWORD);     // value buffer size
    tag[2] = 0;                 // request
    tag[3] = dwValue;
    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, tag, sizeof(tag), tag,
        sizeof(tag), &dwOut)) {
        vchiq_ce_log("property tag 0x%08x: IOCTL failed (%d)", dwTag, GetLastError());
        return FALSE;
    }
    if ((tag[2] & 0x80000000) == 0) {
        vchiq_ce_log("property tag 0x%08x: no response (0x%08x)", dwTag, tag[2]);
        return FALSE;
    }
    *pdwValue = tag[3];
    return TRUE;
}

BOOL VchiqCePlatformInit(const VCHIQ_CE_CONFIG *pCfg, BOOL *pfThreadsStarted)
{
    PHYSICAL_ADDRESS pa;
    VCHIQ_SLOT_ZERO_T *slot_zero;
    DWORD dwBus, dwAnswer, dwStart, i;
    char *frag;

    *pfThreadsStarted = FALSE;
    g_cfg = *pCfg;
    vchiq_core_log_level = g_cfg.nLogLevel;
    vchiq_core_msg_log_level = g_cfg.nLogLevel;
    vchiq_sync_log_level = g_cfg.nLogLevel;
    vchiq_arm_log_level = g_cfg.nLogLevel;
    vchiq_susp_log_level = g_cfg.nLogLevel;

    InitializeCriticalSection(&g_csUseCount);
    vchiq_core_initialize();

    g_hKaEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_hIntrEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (g_hKaEvent == NULL || g_hIntrEvent == NULL) {
        vchiq_ce_log("cannot create events");
        return FALSE;
    }

    pa.QuadPart = PERIPHERAL_PA_BASE + VCHIQ_DOORBELL_OFFSET;
    g_pDoorbells = (volatile DWORD *)MmMapIoSpace(pa, 0x10, FALSE);
    if (g_pDoorbells == NULL) {
        vchiq_ce_log("cannot map the doorbells");
        return FALSE;
    }

    // Slots + fragments, one uncached physically contiguous block
    g_cbSlotMem = PAGE_ALIGN(TOTAL_SLOTS * VCHIQ_SLOT_SIZE);
    g_cbFragMem = PAGE_ALIGN(FRAGMENT_SIZE * MAX_FRAGMENTS);
    g_pSlotMem = (BYTE *)AllocPhysMem(g_cbSlotMem + g_cbFragMem,
        PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &g_paSlotMem);
    if (g_pSlotMem == NULL) {
        vchiq_ce_log("cannot allocate %u bytes of slot memory",
            g_cbSlotMem + g_cbFragMem);
        return FALSE;
    }
    memset(g_pSlotMem, 0, g_cbSlotMem + g_cbFragMem);
    dwBus = g_paSlotMem + g_cfg.dwBusOffset;

    slot_zero = vchiq_init_slots(g_pSlotMem, g_cbSlotMem);
    if (slot_zero == NULL) {
        vchiq_ce_log("vchiq_init_slots failed");
        return FALSE;
    }
    slot_zero->platform_data[VCHIQ_PLATFORM_FRAGMENTS_OFFSET_IDX] =
        (int)(dwBus + g_cbSlotMem);
    slot_zero->platform_data[VCHIQ_PLATFORM_FRAGMENTS_COUNT_IDX] = MAX_FRAGMENTS;

    // Free list of fragments (FreeBSD vchiq_platform_init); unused while
    // receive buffers have to be cache-line aligned
    frag = (char *)g_pSlotMem + g_cbSlotMem;
    for (i = 0; i < MAX_FRAGMENTS - 1; i++)
        *(char **)&frag[i * FRAGMENT_SIZE] = &frag[(i + 1) * FRAGMENT_SIZE];
    *(char **)&frag[i * FRAGMENT_SIZE] = NULL;

    RETAILMSG(1, (L"vchiq: %u slots (%u bytes) + %u bytes fragments at pa 0x%08x, "
        L"bus 0x%08x, slot zero %u bytes\r\n", TOTAL_SLOTS, g_cbSlotMem,
        g_cbFragMem, g_paSlotMem, dwBus, sizeof(VCHIQ_SLOT_ZERO_T)));

    // Starts the slot handler, recycle and sync threads
    if (vchiq_init_state(&g_state, slot_zero, 0 /* slave */) != VCHIQ_SUCCESS) {
        vchiq_ce_log("vchiq_init_state failed");
        *pfThreadsStarted = TRUE;   // it may have started some
        return FALSE;
    }
    *pfThreadsStarted = TRUE;

    // Doorbell interrupt
    if (!InterruptInitialize(g_cfg.dwSysIntr, g_hIntrEvent, NULL, 0)) {
        vchiq_ce_log("InterruptInitialize(%u) failed (%d)", g_cfg.dwSysIntr,
            GetLastError());
        return FALSE;
    }
    g_hIstThread = CreateThread(NULL, 0, DoorbellIst, NULL, CREATE_SUSPENDED, NULL);
    if (g_hIstThread == NULL) {
        vchiq_ce_log("cannot create the IST");
        return FALSE;
    }
    CeSetThreadPriority(g_hIstThread, g_cfg.nIstPriority);
    ResumeThread(g_hIstThread);

    // Hand the slots to the VideoCore
    if (!PropertyTag(VCHIQ_PROPTAG_VCHIQ_INIT, dwBus, &dwAnswer)) {
        return FALSE;
    }
    RETAILMSG(1, (L"vchiq: VCHIQ_INIT(0x%08x) answer %u\r\n", dwBus, dwAnswer));
    if (dwAnswer != 0) {
        vchiq_ce_log("the firmware refused the slots");
        return FALSE;
    }

    // Wait for the VideoCore to initialise its (master) side
    dwStart = GetTickCount();
    while (g_state.remote->initialised != 1) {
        if (GetTickCount() - dwStart >= g_cfg.dwRemoteTimeoutMs) {
            vchiq_ce_log("the VideoCore did not initialise its side in %u ms "
                "(initialised=%d)", g_cfg.dwRemoteTimeoutMs,
                g_state.remote->initialised);
            return FALSE;
        }
        Sleep(1);
    }
    RETAILMSG(1, (L"vchiq: VideoCore side initialised after %u ms (slots %d-%d, "
        L"ours %d-%d), %u doorbells so far\r\n", GetTickCount() - dwStart,
        g_state.remote->slot_first, g_state.remote->slot_last,
        g_state.local->slot_first, g_state.local->slot_last, g_nDoorbells));
    return TRUE;
}

BOOL VchiqCeConnect(void)
{
    if (vchiq_initialise(&g_driverInstance) != VCHIQ_SUCCESS) {
        vchiq_ce_log("vchiq_initialise failed");
        return FALSE;
    }
    if (vchiq_connect(g_driverInstance) != VCHIQ_SUCCESS) {
        vchiq_ce_log("vchiq_connect failed");
        return FALSE;
    }
    return TRUE;
}

DWORD VchiqCeDoorbellCount(void)
{
    return (DWORD)g_nDoorbells;
}

VCHIQ_INSTANCE_T VchiqCeInstance(void)
{
    return g_driverInstance;
}

int VchiqCeRemoteVersion(void)
{
    return g_state.version_common;
}
