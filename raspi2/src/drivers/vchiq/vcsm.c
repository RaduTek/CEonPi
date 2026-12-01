//
// vcsm.c - 'SMEM' shared memory service client (CEonPi)
//
// Protocol, as used by the Linux vc-sm-cma driver (GPL; documentation only,
// this is our own code): service 'SMEM', version 1 (minimum 0).
//
// Host -> VideoCore messages: { u32 type, u32 trans_id, body }. trans_id is
// ours and never has the top bit set. Answers start with the trans_id.
//   IMPORT (8)         { u32 type (1 = non-cached), u32 addr (VideoCore bus
//                        address), u32 size, u32 kernel_id (ours, quoted in
//                        RELEASED), u32 allocator, char name[32] }
//                      -> { u32 trans_id, u32 res_handle }
//   FREE (4)           { u32 res_handle, u32 res_mem (0) }, no answer
//   CLIENT_VERSION (9) { u32 version }, no direct answer; a firmware that
//                      supports version 2 sends an event with type 9
//   VC_MEM_REQUEST_REPLY (10) { u32 trans_id, u32 addr, u32 kernel_id }
//
// VideoCore -> host events: the first word has the top bit set, the low
// bits are the type:
//   RELEASED (11)       { u32 cmd, u32 addr, u32 size, u32 kernel_id,
//                         u32 vc_handle }: the VideoCore has stopped using an
//                         imported block (version 2 only)
//   VC_MEM_REQUEST (12) { u32 cmd, u32 trans_id, u32 size, u32 align,
//                         char name[32], u32 vc_handle }: the VideoCore
//                         asks the host for memory. Not supported yet: we
//                         log it and answer with address 0 (refused).
//
#include <windows.h>
#include "vcsvc.h"

#define SMEM_VERSION                1
#define SMEM_VERSION_MIN            0

#define SM_MSG_FREE                 4
#define SM_MSG_IMPORT               8
#define SM_MSG_CLIENT_VERSION       9
#define SM_MSG_VC_MEM_REQUEST_REPLY 10
#define SM_MSG_RELEASED             11
#define SM_MSG_VC_MEM_REQUEST       12

#define SM_EVENT_FLAG               0x80000000
#define SM_ALLOC_NON_CACHED         1
#define SM_RESOURCE_NAME            32

#define SM_REPLY_TIMEOUT_MS         2000
#define SM_MAX_RELEASED             32
#define SM_MAX_MEM_REQUESTS         4

typedef struct {
    DWORD type;
    DWORD trans_id;
} SM_HEADER;

typedef struct {
    SM_HEADER hdr;
    DWORD type;
    DWORD addr;
    DWORD size;
    DWORD kernel_id;
    DWORD allocator;
    char  name[SM_RESOURCE_NAME];
} SM_IMPORT_MSG;

typedef struct {
    DWORD trans_id;
    DWORD res_handle;
} SM_IMPORT_RESULT;

typedef struct {
    SM_HEADER hdr;
    DWORD res_handle;
    DWORD res_mem;
} SM_FREE_MSG;

typedef struct {
    SM_HEADER hdr;
    DWORD version;
} SM_VERSION_MSG;

typedef struct {
    DWORD cmd;
    DWORD addr;
    DWORD size;
    DWORD kernel_id;
    DWORD vc_handle;
} SM_RELEASED_EVENT;

typedef struct {
    DWORD cmd;
    DWORD trans_id;
    DWORD size;
    DWORD align;
    char  name[SM_RESOURCE_NAME];
    DWORD vc_handle;
} SM_MEM_REQUEST_EVENT;

typedef struct {
    SM_HEADER hdr;
    DWORD trans_id;
    DWORD addr;
    DWORD kernel_id;
} SM_MEM_REQUEST_REPLY_MSG;

DWORD g_dwVcsmImportAlias = VCSM_DEFAULT_IMPORT_ALIAS;   // see vcsvc.h

static VCHIQ_SERVICE_HANDLE_T g_hSmem;
static CRITICAL_SECTION g_csSend;       // trans_id + one waiting request
static CRITICAL_SECTION g_csState;
static DWORD g_dwTransId;

static HANDLE g_hReplyEvent;
static DWORD g_dwWaitId;                // 0 = no request waiting
static BYTE g_reply[64];
static DWORD g_cbReply;

static volatile LONG g_fReleaseCallbacks;
static HANDLE g_hVersionEvent;

static HANDLE g_hReleasedEvent;
static DWORD g_released[SM_MAX_RELEASED];  // kernel ids, ring
static DWORD g_nReleased;

static VCSM_RELEASED_FN g_pfnReleased;

static HANDLE g_hWorkEvent;
static SM_MEM_REQUEST_EVENT g_memRequests[SM_MAX_MEM_REQUESTS];
static DWORD g_nMemRequests;

static VCHIQ_STATUS_T Send(void *pMsg, DWORD cbMsg)
{
    return vchiq_queue_message(g_hSmem, VcCopyFromContext, pMsg, cbMsg);
}

// g_csSend held
static DWORD NextTransId(void)
{
    g_dwTransId = (g_dwTransId + 1) & ~SM_EVENT_FLAG;
    if (g_dwTransId == 0) g_dwTransId = 1;
    return g_dwTransId;
}

static void HandleEvent(const DWORD *p, DWORD cb)
{
    DWORD type = p[0] & ~SM_EVENT_FLAG;

    switch (type) {
    case SM_MSG_CLIENT_VERSION:
        InterlockedExchange((LONG *)&g_fReleaseCallbacks, 1);
        SetEvent(g_hVersionEvent);
        break;

    case SM_MSG_RELEASED:
        if (cb >= sizeof(SM_RELEASED_EVENT)) {
            const SM_RELEASED_EVENT *ev = (const SM_RELEASED_EVENT *)p;
            EnterCriticalSection(&g_csState);
            g_released[g_nReleased % SM_MAX_RELEASED] = ev->kernel_id;
            g_nReleased++;
            LeaveCriticalSection(&g_csState);
            SetEvent(g_hReleasedEvent);
            if (g_pfnReleased != NULL) g_pfnReleased(ev->kernel_id);
        }
        break;

    case SM_MSG_VC_MEM_REQUEST:
        if (cb >= sizeof(SM_MEM_REQUEST_EVENT)) {
            // Answered by the worker thread, not from the slot handler
            EnterCriticalSection(&g_csState);
            if (g_nMemRequests < SM_MAX_MEM_REQUESTS) {
                memcpy(&g_memRequests[g_nMemRequests++], p, sizeof(SM_MEM_REQUEST_EVENT));
            } else {
                vchiq_ce_log("smem: memory request dropped (queue full)");
            }
            LeaveCriticalSection(&g_csState);
            SetEvent(g_hWorkEvent);
        }
        break;

    default:
        vchiq_ce_log("smem: unknown event 0x%08x (%u bytes)", p[0], cb);
        break;
    }
}

// Runs on the VCHIQ slot handler thread
static VCHIQ_STATUS_T SmemCallback(VCHIQ_REASON_T reason, VCHIQ_HEADER_T *header,
    VCHIQ_SERVICE_HANDLE_T handle, void *bulk_user)
{
    const DWORD *p;

    (void)bulk_user;
    if (reason != VCHIQ_MESSAGE_AVAILABLE) return VCHIQ_SUCCESS;

    p = (const DWORD *)header->data;
    if (header->size >= sizeof(DWORD)) {
        if (p[0] & SM_EVENT_FLAG) {
            HandleEvent(p, header->size);
        } else {
            EnterCriticalSection(&g_csState);
            if (g_dwWaitId != 0 && p[0] == g_dwWaitId) {
                g_cbReply = min(header->size, sizeof(g_reply));
                memcpy(g_reply, p, g_cbReply);
                g_dwWaitId = 0;
                SetEvent(g_hReplyEvent);
            } else {
                vchiq_ce_log("smem: unexpected answer, trans_id %u", p[0]);
            }
            LeaveCriticalSection(&g_csState);
        }
    }

    vchiq_release_message(handle, header);
    return VCHIQ_SUCCESS;
}

// Answers VideoCore memory requests: refused for now (address 0)
static DWORD WINAPI SmemWorkThread(LPVOID pv)
{
    SM_MEM_REQUEST_EVENT req;
    SM_MEM_REQUEST_REPLY_MSG msg;
    BOOL fHave;

    (void)pv;
    for (;;) {
        WaitForSingleObject(g_hWorkEvent, INFINITE);
        for (;;) {
            EnterCriticalSection(&g_csState);
            fHave = (g_nMemRequests > 0);
            if (fHave) {
                req = g_memRequests[0];
                g_nMemRequests--;
                memmove(&g_memRequests[0], &g_memRequests[1],
                    g_nMemRequests * sizeof(g_memRequests[0]));
            }
            LeaveCriticalSection(&g_csState);
            if (!fHave) break;

            req.name[SM_RESOURCE_NAME - 1] = '\0';
            vchiq_ce_log("smem: the VideoCore asks for %u bytes (align %u, \"%s\", "
                "vc_handle 0x%08x): not supported, refused", req.size, req.align,
                req.name, req.vc_handle);

            EnterCriticalSection(&g_csSend);
            msg.hdr.type = SM_MSG_VC_MEM_REQUEST_REPLY;
            msg.hdr.trans_id = NextTransId();
            msg.trans_id = req.trans_id;
            msg.addr = 0;
            msg.kernel_id = 0;
            if (Send(&msg, sizeof(msg)) != VCHIQ_SUCCESS)
                vchiq_ce_log("smem: cannot answer the memory request");
            LeaveCriticalSection(&g_csSend);
        }
    }
    return 0;
}

BOOL VcsmOpen(VCHIQ_INSTANCE_T instance, DWORD dwClientVersion)
{
    VCHIQ_SERVICE_PARAMS_T params;
    VCHIQ_STATUS_T status;
    SM_VERSION_MSG msg;
    HANDLE hThread;

    InitializeCriticalSection(&g_csSend);
    InitializeCriticalSection(&g_csState);
    g_hReplyEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_hVersionEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    g_hReleasedEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    g_hWorkEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (g_hReplyEvent == NULL || g_hVersionEvent == NULL ||
        g_hReleasedEvent == NULL || g_hWorkEvent == NULL) {
        return FALSE;
    }

    hThread = CreateThread(NULL, 0, SmemWorkThread, NULL, 0, NULL);
    if (hThread == NULL) return FALSE;
    CloseHandle(hThread);

    memset(&params, 0, sizeof(params));
    params.fourcc = VCHIQ_MAKE_FOURCC('S', 'M', 'E', 'M');
    params.callback = SmemCallback;
    params.version = SMEM_VERSION;
    params.version_min = SMEM_VERSION_MIN;
    status = vchiq_open_service(instance, &params, &g_hSmem);
    if (status != VCHIQ_SUCCESS) {
        vchiq_ce_log("smem: cannot open the SMEM service (%d)", status);
        g_hSmem = VCHIQ_SERVICE_HANDLE_INVALID;
        return FALSE;
    }

    if (dwClientVersion != 0) {
        EnterCriticalSection(&g_csSend);
        msg.hdr.type = SM_MSG_CLIENT_VERSION;
        msg.hdr.trans_id = NextTransId();
        msg.version = dwClientVersion;
        status = Send(&msg, sizeof(msg));
        LeaveCriticalSection(&g_csSend);
        if (status != VCHIQ_SUCCESS) {
            vchiq_ce_log("smem: cannot send the client version");
        }
    }
    return TRUE;
}

BOOL VcsmReleaseCallbacks(DWORD dwWaitMs)
{
    if (g_hVersionEvent != NULL) WaitForSingleObject(g_hVersionEvent, dwWaitMs);
    return g_fReleaseCallbacks != 0;
}

BOOL VcsmImport(DWORD dwBusAddr, DWORD cbSize, DWORD dwKernelId,
    const char *pszName, DWORD *pdwVcHandle)
{
    SM_IMPORT_MSG msg;
    SM_IMPORT_RESULT res;
    BOOL fOk = FALSE;

    *pdwVcHandle = 0;
    if (g_hSmem == VCHIQ_SERVICE_HANDLE_INVALID) return FALSE;

    memset(&msg, 0, sizeof(msg));
    msg.hdr.type = SM_MSG_IMPORT;
    msg.type = SM_ALLOC_NON_CACHED;
    msg.addr = dwBusAddr;
    msg.size = cbSize;
    msg.kernel_id = dwKernelId;
    msg.allocator = GetCurrentProcessId();
    strncpy(msg.name, pszName, SM_RESOURCE_NAME - 1);

    EnterCriticalSection(&g_csSend);
    msg.hdr.trans_id = NextTransId();

    EnterCriticalSection(&g_csState);
    g_dwWaitId = msg.hdr.trans_id;
    ResetEvent(g_hReplyEvent);
    LeaveCriticalSection(&g_csState);

    if (Send(&msg, sizeof(msg)) != VCHIQ_SUCCESS) {
        vchiq_ce_log("smem: cannot send the import request");
    } else if (WaitForSingleObject(g_hReplyEvent, SM_REPLY_TIMEOUT_MS) != WAIT_OBJECT_0) {
        vchiq_ce_log("smem: no answer to the import request in %u ms",
            SM_REPLY_TIMEOUT_MS);
    } else if (g_cbReply < sizeof(res)) {
        vchiq_ce_log("smem: short import answer (%u bytes)", g_cbReply);
    } else {
        memcpy(&res, g_reply, sizeof(res));
        *pdwVcHandle = res.res_handle;
        fOk = (res.res_handle != 0);
        if (!fOk) vchiq_ce_log("smem: import of 0x%08x (%u bytes) refused",
            dwBusAddr, cbSize);
    }

    EnterCriticalSection(&g_csState);
    g_dwWaitId = 0;
    LeaveCriticalSection(&g_csState);
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

BOOL VcsmFree(DWORD dwVcHandle)
{
    SM_FREE_MSG msg;
    VCHIQ_STATUS_T status;

    if (g_hSmem == VCHIQ_SERVICE_HANDLE_INVALID || dwVcHandle == 0) return FALSE;

    EnterCriticalSection(&g_csSend);
    msg.hdr.type = SM_MSG_FREE;
    msg.hdr.trans_id = NextTransId();
    msg.res_handle = dwVcHandle;
    msg.res_mem = 0;
    status = Send(&msg, sizeof(msg));
    LeaveCriticalSection(&g_csSend);
    return status == VCHIQ_SUCCESS;
}

void VcsmSetReleasedCallback(VCSM_RELEASED_FN pfn)
{
    g_pfnReleased = pfn;
}

BOOL VcsmWaitReleased(DWORD dwKernelId, DWORD dwTimeoutMs)
{
    DWORD dwStart = GetTickCount(), i, n, dwElapsed;
    BOOL fFound;

    for (;;) {
        fFound = FALSE;
        EnterCriticalSection(&g_csState);
        n = min(g_nReleased, SM_MAX_RELEASED);
        for (i = 0; i < n; i++) {
            if (g_released[i] == dwKernelId) {
                g_released[i] = 0;
                fFound = TRUE;
                break;
            }
        }
        LeaveCriticalSection(&g_csState);
        if (fFound) return TRUE;

        dwElapsed = GetTickCount() - dwStart;
        if (dwElapsed >= dwTimeoutMs) return FALSE;
        WaitForSingleObject(g_hReleasedEvent, dwTimeoutMs - dwElapsed);
    }
}
