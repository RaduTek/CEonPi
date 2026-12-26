//
// ce_rpc.cpp - remote procedure calls of the OpenGL ES client over VCQ1:
// (vchiq.dll), CEonPi. The counterpart of upstream's
// common\linux\khrn_client_rpc_linux.c, whose protocol it follows.
//
// Calls are collected in the thread's merge buffer and sent as one VCHIQ
// message to the firmware's KHRN service (KHHN = high priority). Data above
// KHDISPATCH_CTRL_THRESHOLD bytes goes as a bulk transfer, smaller data as a
// message of its own. A call and its answer are kept together by g_mutex.
//
// The device is opened by the first call that needs it. If it is missing, or
// the firmware stops answering, the transport is "dead" for the rest of the
// process: calls are dropped and answers read as 0. eglGetDisplay then
// returns EGL_NO_DISPLAY.
//
// The KHAN service sends "acquire/release named semaphore" commands; a
// thread executes them.
//
#include "interface/khronos/common/khrn_int_common.h"
#include "interface/khronos/common/khrn_int_ids.h"
#include "interface/khronos/common/khrn_client.h"
#include "interface/khronos/common/khrn_client_rpc.h"
#include <vchiqapi.h>
#include "ce_egl.h"

// Compiling a large shader or a glFinish may take a while
#define ANSWER_TIMEOUT_MS       30000
#define MESSAGE_TIMEOUT_MS      5000    // CeRpcMessage

// A process cannot end while a thread waits in the driver, so not INFINITE
#define KHAN_WAIT_MS            200

static PLATFORM_MUTEX_T g_mutex;
static BYTE *g_pWorkspace;              // scatter/gather bulks
static HANDLE g_hDev = INVALID_HANDLE_VALUE;
static DWORD g_hKhan, g_hKhrn, g_hKhhn;
static BOOL g_fTried, g_fDead;

// Protected by g_mutex
static DWORD g_sendBuf[(sizeof(VCHIQ_MSG_SEND_HDR) + VCHIQ_MAX_MSG_BYTES + 3) / 4];
static DWORD g_recvBuf[(VCHIQ_MAX_MSG_BYTES + 3) / 4];

//------------------------------------------------------------------------------
// Transport
//

static void Dead(const char *pszWhat, DWORD dwError)
{
    if (!g_fDead) KhrnCeLog("%s failed (error %u): OpenGL ES stops working in this process\r\n",
        pszWhat, dwError);
    g_fDead = TRUE;
}

static DWORD OpenService(DWORD dwFourCC, WORD wVersion)
{
    VCHIQ_SERVICE_OPEN_IN in;
    DWORD hService = 0, cb = 0;

    in.dwFourCC = dwFourCC;
    in.wVersion = wVersion;
    in.wVersionMin = wVersion;
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &hService,
        sizeof(hService), &cb, NULL)) return 0;
    return hService;
}

static BOOL RecvMsg(DWORD hService, void *pv, DWORD cbMax, DWORD dwTimeoutMs, DWORD *pcb)
{
    VCHIQ_MSG_RECV_IN in;

    in.hService = hService;
    in.dwTimeoutMs = dwTimeoutMs;
    *pcb = 0;
    return DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_RECV, &in, sizeof(in), pv, cbMax, pcb,
        NULL);
}

static DWORD WINAPI KhanThread(LPVOID)
{
    int msg[4];                         // command, process id (2 words), semaphore
    PLATFORM_SEMAPHORE_T sem;
    DWORD cb;

    for (;;) {
        if (!RecvMsg(g_hKhan, msg, sizeof(msg), KHAN_WAIT_MS, &cb)) {
            DWORD dwError = GetLastError();
            if (dwError == ERROR_TIMEOUT) continue;
            KhrnCeLog("KHAN service: error %u, %u bytes\r\n", dwError, cb);
            break;
        }
        if (cb != sizeof(msg) || (DWORD)msg[1] != GetCurrentProcessId() || msg[2] != 0)
            continue;
        if (msg[0] != ASYNC_COMMAND_WAIT && msg[0] != ASYNC_COMMAND_POST) continue;
        if (khronos_platform_semaphore_create(&sem, &msg[1], 1) != KHR_SUCCESS) continue;
        if (msg[0] == ASYNC_COMMAND_WAIT) khronos_platform_semaphore_acquire(&sem);
        else khronos_platform_semaphore_release(&sem);
        khronos_platform_semaphore_destroy(&sem);
    }
    return 0;
}

// g_mutex held
static BOOL Open(void)
{
    WCHAR szSelf[MAX_PATH];
    HANDLE hThread;

    if (g_fTried) return !g_fDead;
    g_fTried = TRUE;

    g_hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (g_hDev == INVALID_HANDLE_VALUE) {
        Dead("opening VCQ1:", GetLastError());
        return FALSE;
    }
    g_hKhan = OpenService(VCHIQ_FOURCC('K', 'H', 'A', 'N'), VC_KHRN_VERSION);
    g_hKhrn = OpenService(VCHIQ_FOURCC('K', 'H', 'R', 'N'), VC_KHRN_VERSION);
    g_hKhhn = OpenService(VCHIQ_FOURCC('K', 'H', 'H', 'N'), VC_KHRN_VERSION);
    if (g_hKhan == 0 || g_hKhrn == 0 || g_hKhhn == 0) {
        Dead("opening the firmware's OpenGL ES services", GetLastError());
        CloseHandle(g_hDev);
        g_hDev = INVALID_HANDLE_VALUE;
        return FALSE;
    }

    // The thread runs our code until the process ends, so the DLL must stay
    if (GetModuleFileName(g_hInstance, szSelf, MAX_PATH) != 0) LoadLibrary(szSelf);
    hThread = CreateThread(NULL, 0, KhanThread, NULL, 0, NULL);
    if (hThread == NULL) {
        Dead("creating the KHAN thread", GetLastError());
        return FALSE;
    }
    SetThreadPriority(hThread, THREAD_PRIORITY_HIGHEST);
    CloseHandle(hThread);
    return TRUE;
}

BOOL CeRpcOpen(void)
{
    BOOL fOk;

    platform_mutex_acquire(&g_mutex);
    fOk = Open();
    platform_mutex_release(&g_mutex);
    return fOk;
}

DWORD CeRpcOpenService(DWORD dwFourCC, WORD wVersion)
{
    return CeRpcOpen() ? OpenService(dwFourCC, wVersion) : 0;
}

BOOL CeRpcMessage(DWORD hService, const void *pv, DWORD cb, void *pvReply, DWORD cbReply)
{
    struct { VCHIQ_MSG_SEND_HDR hdr; DWORD dw[32]; } msg;
    DWORD cbRet = 0;

    if (cb > sizeof(msg.dw)) return FALSE;
    msg.hdr.hService = hService;
    msg.hdr.cbData = cb;
    memcpy(msg.dw, pv, cb);
    if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_SEND, &msg, sizeof(msg.hdr) + cb, NULL, 0,
        &cbRet, NULL)) return FALSE;
    return cbReply == 0 ||
        (RecvMsg(hService, pvReply, cbReply, MESSAGE_TIMEOUT_MS, &cbRet) && cbRet == cbReply);
}

static DWORD Service(CLIENT_THREAD_STATE_T *thread)
{
    return thread->high_priority ? g_hKhhn : g_hKhrn;
}

static void SendMsg(CLIENT_THREAD_STATE_T *thread, const void *pv, DWORD cbData)
{
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)g_sendBuf;
    DWORD cb = 0;

    platform_mutex_acquire(&g_mutex);
    if (Open()) {
        pHdr->hService = Service(thread);
        pHdr->cbData = cbData;
        memcpy(pHdr + 1, pv, cbData);
        if (!DeviceIoControl(g_hDev, IOCTL_VCHIQ_MSG_SEND, pHdr, sizeof(*pHdr) + cbData,
            NULL, 0, &cb, NULL)) Dead("sending", GetLastError());
    }
    platform_mutex_release(&g_mutex);
}

// The next message, in g_recvBuf (g_mutex held)
static BOOL RecvAnswer(CLIENT_THREAD_STATE_T *thread, DWORD *pcb)
{
    *pcb = 0;
    if (!Open()) return FALSE;
    if (!RecvMsg(Service(thread), g_recvBuf, sizeof(g_recvBuf), ANSWER_TIMEOUT_MS, pcb)) {
        Dead("waiting for an answer", GetLastError());
        return FALSE;
    }
    return TRUE;
}

static void Bulk(CLIENT_THREAD_STATE_T *thread, DWORD dwCode, void *pv, DWORD cbData)
{
    VCHIQ_BULK_IN in;
    DWORD cb = 0;

    if (!Open()) return;
    in.hService = Service(thread);
    in.dwTimeoutMs = ANSWER_TIMEOUT_MS;
    in.pvData = pv;
    in.cbData = cbData;
    if (!DeviceIoControl(g_hDev, dwCode, &in, sizeof(in), NULL, 0, &cb, NULL))
        Dead("bulk transfer", GetLastError());
}

static void SendData(CLIENT_THREAD_STATE_T *thread, const void *pv, DWORD cb)
{
    if (cb <= KHDISPATCH_CTRL_THRESHOLD) SendMsg(thread, pv, cb);
    else Bulk(thread, IOCTL_VCHIQ_BULK_SEND, (void *)pv, rpc_pad_bulk(cb));
}

static void RecvData(CLIENT_THREAD_STATE_T *thread, void *pv, DWORD cb)
{
    DWORD cbMsg;

    if (cb <= KHDISPATCH_CTRL_THRESHOLD) {
        if (!RecvAnswer(thread, &cbMsg)) return;
        if (cbMsg != cb) KhrnCeLog("answer of %u bytes, expected %u\r\n", cbMsg, cb);
        memcpy(pv, g_recvBuf, (cbMsg < cb) ? cbMsg : cb);
    } else {
        Bulk(thread, IOCTL_VCHIQ_BULK_RECV, pv, rpc_pad_bulk(cb));
    }
}

// g_mutex held
static BYTE *Workspace(DWORD cb)
{
    if (cb > KHDISPATCH_WORKSPACE_SIZE) {
        KhrnCeLog("transfer of %u bytes is too large\r\n", cb);
        return NULL;
    }
    if (g_pWorkspace == NULL)
        g_pWorkspace = (BYTE *)khrn_platform_malloc(KHDISPATCH_WORKSPACE_SIZE, "rpc_workspace");
    return g_pWorkspace;
}

//------------------------------------------------------------------------------
// glGetError
//
// Asking the firmware takes two thread switches and a wait. It is only asked
// when a call that can fail went out since it last reported "no error".
//
// Microsoft's Silverlight renderer (xamlrenderplugin.dll) calls glGetError
// after every single call, which took most of a Pi 1's time. In a process
// that has it loaded, the calls that make up a frame are only checked once a
// frame, so an error of theirs is reported late. Calls that allocate or
// compile are always checked at once.
//

#define UNCHECKED_CALL      1           // may have failed
#define UNCHECKED_DRAWING   2           // ... one of the calls of a frame
#define UNCHECKED_FRAME     4           // a frame has ended since the last check

static BOOL g_fLateErrors;

static BOOL IsDrawing(uint32_t id)
{
    switch (id) {
    case GLACTIVETEXTURE_ID:
    case GLBINDBUFFER_ID:
    case GLBINDTEXTURE_ID:
    case GLCLEAR_ID:
    case GLINTATTRIBPOINTER_ID:
    case GLINTATTRIB_ID:
    case GLINTATTRIBENABLE_ID:
    case GLCLEARCOLOR_ID:
    case GLINTDRAWELEMENTS_ID:
    case GLINTCACHECREATE_ID:
    case GLINTCACHEDELETE_ID:
    case GLINTCACHEDATA_ID:
    case GLINTCACHEUSE_ID:
    case GLTEXSUBIMAGE2D_ID:
    case GLVIEWPORT_ID:
    case GLUNIFORM1I_ID_20:
    case GLUNIFORMMATRIX4FV_ID_20:
    case GLUSEPROGRAM_ID_20:
    case EGLINTFLUSH_ID:
    case EGLINTMAKECURRENT_ID:          // the other context may have an error
        return TRUE;
    }
    return FALSE;
}

static void NoteCall(CLIENT_THREAD_STATE_T *thread, uint32_t id)
{
    if (id == GLGETERROR_ID) return;
    if (id == EGLINTSWAPBUFFERS_ID) {
        thread->ce_unchecked |= UNCHECKED_FRAME;
        if (!g_fLateErrors) g_fLateErrors = GetModuleHandle(L"xamlrenderplugin.dll") != NULL;
    } else {
        thread->ce_unchecked |= IsDrawing(id) ? UNCHECKED_DRAWING : UNCHECKED_CALL;
    }
}

bool rpc_error_possible(CLIENT_THREAD_STATE_T *thread)
{
    if (thread->ce_unchecked & UNCHECKED_CALL) return true;
    if (!(thread->ce_unchecked & UNCHECKED_DRAWING)) return false;
    return !g_fLateErrors || (thread->ce_unchecked & UNCHECKED_FRAME);
}

void rpc_no_error(CLIENT_THREAD_STATE_T *thread)
{
    thread->ce_unchecked = 0;
}

//------------------------------------------------------------------------------
// Interface to the client (khrn_client_rpc.h)
//

bool khclient_rpc_init(void)
{
    return platform_mutex_create(&g_mutex) == KHR_SUCCESS;
}

void rpc_term(void)
{
    if (g_pWorkspace != NULL) khrn_platform_free(g_pWorkspace);
    g_pWorkspace = NULL;
    platform_mutex_destroy(&g_mutex);
}

void rpc_begin(CLIENT_THREAD_STATE_T *thread)
{
    platform_mutex_acquire(&g_mutex);
}

void rpc_end(CLIENT_THREAD_STATE_T *thread)
{
    platform_mutex_release(&g_mutex);
}

// Every message starts with the thread's "make current" call; one that holds
// nothing else is not worth sending
void rpc_flush(CLIENT_THREAD_STATE_T *thread)
{
    uint32_t unchecked;

    if (thread->merge_pos > CLIENT_MAKE_CURRENT_SIZE) {
        rpc_begin(thread);
        SendMsg(thread, thread->merge_buffer, thread->merge_pos);
        thread->merge_pos = 0;
        unchecked = thread->ce_unchecked;
        client_send_make_current(thread);
        thread->ce_unchecked = unchecked;   // still the same context
        vcos_assert(thread->merge_pos == CLIENT_MAKE_CURRENT_SIZE);
        rpc_end(thread);
    }
}

void rpc_high_priority_begin(CLIENT_THREAD_STATE_T *thread)
{
    rpc_flush(thread);
    thread->high_priority = true;
}

void rpc_high_priority_end(CLIENT_THREAD_STATE_T *thread)
{
    rpc_flush(thread);
    thread->high_priority = false;
}

uint32_t rpc_send_ctrl_longest(CLIENT_THREAD_STATE_T *thread, uint32_t len_min)
{
    uint32_t len = MERGE_BUFFER_SIZE - thread->merge_pos;

    if (len < len_min) len = MERGE_BUFFER_SIZE - CLIENT_MAKE_CURRENT_SIZE;
    return len;
}

void rpc_send_ctrl_begin(CLIENT_THREAD_STATE_T *thread, uint32_t len)
{
    vcos_assert(len == rpc_pad_ctrl(len));
    if (thread->merge_pos + len > MERGE_BUFFER_SIZE) rpc_flush(thread);
    thread->merge_end = thread->merge_pos + len;
    thread->ce_new_call = true;
}

void rpc_send_ctrl_write(CLIENT_THREAD_STATE_T *thread, const uint32_t in[], uint32_t len)
{
    if (thread->merge_pos + rpc_pad_ctrl(len) > MERGE_BUFFER_SIZE) {
        KhrnCeLog("call of %u bytes does not fit the merge buffer\r\n", len);
        return;
    }
    // A call starts with its id
    if (thread->ce_new_call) {
        thread->ce_new_call = false;
        NoteCall(thread, in[0]);
    }
    memcpy(thread->merge_buffer + thread->merge_pos, in, len);
    thread->merge_pos += rpc_pad_ctrl(len);
}

void rpc_send_ctrl_end(CLIENT_THREAD_STATE_T *thread)
{
    vcos_assert(thread->merge_pos == thread->merge_end);
}

void rpc_send_bulk(CLIENT_THREAD_STATE_T *thread, const void *in, uint32_t len)
{
    if (in == NULL || len == 0) return;
    rpc_begin(thread);
    rpc_flush(thread);
    SendData(thread, in, len);
    rpc_end(thread);
}

void rpc_send_bulk_gather(CLIENT_THREAD_STATE_T *thread, const void *in, uint32_t len,
    int32_t stride, uint32_t n)
{
    BYTE *p;

    if (in == NULL || len == 0) return;
    rpc_begin(thread);
    rpc_flush(thread);
    if ((int32_t)len == stride) {
        SendData(thread, in, n * len);
    } else if ((p = Workspace(n * len)) != NULL) {
        rpc_gather(p, in, len, stride, n);
        SendData(thread, p, n * len);
    } else {
        Dead("gathering data", ERROR_NOT_ENOUGH_MEMORY);
    }
    rpc_end(thread);
}

// Answer in one message: [length] [result] [data]; bulk data follows it
uint32_t rpc_recv(CLIENT_THREAD_STATE_T *thread, void *out, uint32_t *len_io,
    RPC_RECV_FLAG_T flags)
{
    uint32_t res = 0, len = 0;
    DWORD cbMsg = 0, pos = 0;
    BYTE *p;

    if (len_io == NULL) len_io = &len;
    rpc_begin(thread);
    if (flags & (RPC_RECV_FLAG_RES | RPC_RECV_FLAG_CTRL | RPC_RECV_FLAG_LEN)) {
        rpc_flush(thread);
        if (!RecvAnswer(thread, &cbMsg)) memset(g_recvBuf, 0, 8);
        if (flags & RPC_RECV_FLAG_LEN) len_io[0] = g_recvBuf[pos++];
        if (flags & RPC_RECV_FLAG_RES) res = g_recvBuf[pos++];
        pos *= 4;
        if (cbMsg < pos && !g_fDead) KhrnCeLog("answer of only %u bytes\r\n", cbMsg);
        if (flags & RPC_RECV_FLAG_CTRL) {
            DWORD cb = (cbMsg > pos) ? cbMsg - pos : 0;
            if (cb > len_io[0]) cb = len_io[0];
            memcpy(out, (BYTE *)g_recvBuf + pos, cb);
            if (cb < len_io[0]) memset((BYTE *)out + cb, 0, len_io[0] - cb);
        }
    } else if (len_io[0] != 0) {
        rpc_flush(thread);
    }

    if ((flags & RPC_RECV_FLAG_BULK) && len_io[0] != 0) {
        if (!(flags & RPC_RECV_FLAG_BULK_SCATTER)) {
            RecvData(thread, out, len_io[0]);
        } else if (len_io[0] == len_io[1] && len_io[3] == 0 && len_io[4] == 0) {
            RecvData(thread, out, len_io[2] * len_io[0]);
        } else if ((p = Workspace(len_io[2] * len_io[0])) != NULL) {
            RecvData(thread, p, len_io[2] * len_io[0]);
            if (!g_fDead) rpc_scatter(out, len_io[0], len_io[1], len_io[2], len_io[3], len_io[4], p);
        } else {
            Dead("receiving data", ERROR_NOT_ENOUGH_MEMORY);
        }
    }
    rpc_end(thread);
    return res;
}

void rpc_call8_makecurrent(CLIENT_THREAD_STATE_T *thread, uint32_t id, uint32_t p0, uint32_t p1,
    uint32_t p2, uint32_t p3, uint32_t p4, uint32_t p5, uint32_t p6, uint32_t p7)
{
    uint32_t first;

    // Replaces a "make current" that is all the buffer holds
    if (thread->merge_pos == CLIENT_MAKE_CURRENT_SIZE) {
        memcpy(&first, thread->merge_buffer, sizeof(first));
        if (first == EGLINTMAKECURRENT_ID) thread->merge_pos = 0;
    }
    RPC_CALL8(eglIntMakeCurrent_impl, thread, id, p0, p1, p2, p3, p4, p5, p6, p7);
}

// What vchiq.dll announces as the client id of our services
uint64_t rpc_get_client_id(CLIENT_THREAD_STATE_T *thread)
{
    return GetCurrentProcessId();
}
