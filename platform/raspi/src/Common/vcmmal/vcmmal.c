//
// vcmmal.c - small user-mode MMAL client over vchiq.dll (CEonPi)
//
// See src\sharedinc\vcmmal.h. Our own code; the message layouts and the request
// sequence follow Raspberry Pi userland interface/mmal/vc (mmal_vc_api.c,
// mmal_vc_client.c, BSD): every request carries a context word that the
// firmware returns in its reply, so replies are matched to waiting requests
// through a small table of waiter slots.
//
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <vcmmal.h>

#define MAX_WAITERS             8
#define WAITER_CONTEXT_MAGIC    0xA5A5A500
#define WAITER_CONTEXT_MASK     0xFFFFFF00
#define RECV_TIMEOUT_MS         200
#define RECV_BUFFER_BYTES       VCHIQ_MAX_MSG_BYTES

typedef struct {
    BOOL  fInUse;
    BOOL  fAbandoned;           // timed out: free when (if) the reply comes
    BOOL  fDone;
    HANDLE hEvent;
    BYTE *pDest;
    DWORD cbDest;
    DWORD cbGot;
} WAITER;

struct VCMMAL {
    HANDLE hDev;
    DWORD hService;
    HANDLE hThread;
    volatile BOOL fStop;
    volatile BOOL fServiceClosed;
    CRITICAL_SECTION cs;
    HANDLE hSlotFree;           // a waiter slot became free
    WAITER waiters[MAX_WAITERS];
    VCMMAL_BUFFER_CB pfnBuffer;
    VCMMAL_EVENT_CB pfnEvent;
    void *pCtx;
    BYTE rx[RECV_BUFFER_BYTES];
};

//------------------------------------------------------------------------------

void VcMmalLog(const char *pszFormat, ...)
{
    char buf[384];
    WCHAR wbuf[384];
    va_list args;
    int n, i;

    va_start(args, pszFormat);
    n = _vsnprintf(buf, sizeof(buf) - 1, pszFormat, args);
    va_end(args);
    if (n < 0 || n > (int)sizeof(buf) - 3) n = (int)sizeof(buf) - 3;
    buf[n] = '\0';
    for (i = 0; i < n; i++) wbuf[i] = (WCHAR)(BYTE)buf[i];
    wbuf[n++] = L'\r';
    wbuf[n++] = L'\n';
    wbuf[n] = L'\0';
    OutputDebugString(wbuf);
}

const char *VcMmalStatusName(MMAL_STATUS_T status)
{
    static const char *const s_names[] = {
        "SUCCESS", "ENOMEM", "ENOSPC", "EINVAL", "ENOSYS", "ENOENT", "ENXIO",
        "EIO", "ESPIPE", "ECORRUPT", "ENOTREADY", "ECONFIG", "EISCONN",
        "ENOTCONN", "EAGAIN", "EFAULT"
    };

    if (status >= 0 && status < (MMAL_STATUS_T)(sizeof(s_names) / sizeof(s_names[0])))
        return s_names[status];
    return "?";
}

//------------------------------------------------------------------------------
// Transport
//

static MMAL_STATUS_T SendRaw(VCMMAL *p, const void *pMsg, DWORD cbMsg)
{
    BYTE buf[sizeof(VCHIQ_MSG_SEND_HDR) + MMAL_WORKER_MAX_MSG_LEN];
    VCHIQ_MSG_SEND_HDR *pHdr = (VCHIQ_MSG_SEND_HDR *)buf;

    if (cbMsg > MMAL_WORKER_MAX_MSG_LEN) return MMAL_EINVAL;
    pHdr->hService = p->hService;
    pHdr->cbData = cbMsg;
    memcpy(buf + sizeof(*pHdr), pMsg, cbMsg);
    if (!DeviceIoControl(p->hDev, IOCTL_VCHIQ_MSG_SEND, buf, sizeof(*pHdr) + cbMsg,
        NULL, 0, NULL, NULL)) {
        VcMmalLog("vcmmal: send of %u bytes failed (%d)", cbMsg, GetLastError());
        return MMAL_EIO;
    }
    return MMAL_SUCCESS;
}

static void DispatchReply(VCMMAL *p, DWORD cb)
{
    const MMAL_WORKER_MSG_HEADER *pHdr = (const MMAL_WORKER_MSG_HEADER *)p->rx;
    WAITER *w;
    DWORD i;

    if ((pHdr->context & WAITER_CONTEXT_MASK) != WAITER_CONTEXT_MAGIC ||
        (i = pHdr->context & 0xFF) >= MAX_WAITERS) {
        VcMmalLog("vcmmal: message %u with unknown context 0x%08x (%u bytes)",
            pHdr->msgid, pHdr->context, cb);
        return;
    }

    EnterCriticalSection(&p->cs);
    w = &p->waiters[i];
    if (!w->fInUse) {
        VcMmalLog("vcmmal: late or duplicate reply to message %u", pHdr->msgid);
    } else if (w->fAbandoned) {
        VcMmalLog("vcmmal: reply to message %u arrived after the timeout", pHdr->msgid);
        w->fInUse = FALSE;
        w->fAbandoned = FALSE;
        SetEvent(p->hSlotFree);
    } else {
        w->cbGot = min(cb, w->cbDest);
        memcpy(w->pDest, p->rx, w->cbGot);
        w->fDone = TRUE;
        SetEvent(w->hEvent);
    }
    LeaveCriticalSection(&p->cs);
}

static DWORD WINAPI RecvThread(LPVOID pv)
{
    VCMMAL *p = (VCMMAL *)pv;
    VCHIQ_MSG_RECV_IN in;
    DWORD cb, dwError, i;
    const MMAL_WORKER_MSG_HEADER *pHdr = (const MMAL_WORKER_MSG_HEADER *)p->rx;

    in.hService = p->hService;
    in.dwTimeoutMs = RECV_TIMEOUT_MS;
    while (!p->fStop) {
        cb = 0;
        if (!DeviceIoControl(p->hDev, IOCTL_VCHIQ_MSG_RECV, &in, sizeof(in), p->rx,
            sizeof(p->rx), &cb, NULL)) {
            dwError = GetLastError();
            if (dwError == ERROR_TIMEOUT) continue;
            if (dwError == ERROR_HANDLE_EOF) {
                VcMmalLog("vcmmal: the VideoCore closed the MMAL service");
            } else {
                VcMmalLog("vcmmal: receive failed (%d)", dwError);
            }
            break;
        }
        if (cb < sizeof(MMAL_WORKER_MSG_HEADER)) {
            VcMmalLog("vcmmal: short message (%u bytes)", cb);
            continue;
        }
        if (pHdr->magic != MMAL_MAGIC) {
            VcMmalLog("vcmmal: message without MMAL magic (0x%08x)", pHdr->magic);
            continue;
        }

        switch (pHdr->msgid) {
        case MMAL_WORKER_BUFFER_TO_HOST:
            if (p->pfnBuffer != NULL && cb >= sizeof(MMAL_WORKER_BUFFER_FROM_HOST_MSG) -
                MMAL_VC_SHORT_DATA) {
                p->pfnBuffer(p->pCtx, (const MMAL_WORKER_BUFFER_FROM_HOST_MSG *)p->rx);
            }
            break;
        case MMAL_WORKER_EVENT_TO_HOST:
            if (p->pfnEvent != NULL) {
                p->pfnEvent(p->pCtx, (const MMAL_WORKER_EVENT_TO_HOST_MSG *)p->rx, cb);
            }
            break;
        default:
            DispatchReply(p, cb);
            break;
        }
    }

    // Fail every waiting request
    p->fServiceClosed = TRUE;
    EnterCriticalSection(&p->cs);
    for (i = 0; i < MAX_WAITERS; i++) {
        if (p->waiters[i].fInUse && !p->waiters[i].fAbandoned)
            SetEvent(p->waiters[i].hEvent);
    }
    LeaveCriticalSection(&p->cs);
    return 0;
}

// Sends a request and waits for its reply (pReply, up to cbReply bytes)
static MMAL_STATUS_T SendWait(VCMMAL *p, MMAL_WORKER_MSG_HEADER *pMsg, DWORD cbMsg,
    DWORD dwMsgId, void *pReply, DWORD cbReply, DWORD *pcbGot)
{
    WAITER *w = NULL;
    MMAL_STATUS_T status;
    BOOL fTimedOut = FALSE;
    DWORD i, dwStart = GetTickCount();

    if (p->fServiceClosed) return MMAL_ENOTCONN;

    // A free waiter slot
    for (;;) {
        EnterCriticalSection(&p->cs);
        for (i = 0; i < MAX_WAITERS; i++) {
            if (!p->waiters[i].fInUse) {
                w = &p->waiters[i];
                w->fInUse = TRUE;
                w->fAbandoned = FALSE;
                w->fDone = FALSE;
                w->pDest = (BYTE *)pReply;
                w->cbDest = cbReply;
                w->cbGot = 0;
                ResetEvent(w->hEvent);
                break;
            }
        }
        LeaveCriticalSection(&p->cs);
        if (w != NULL) break;
        if (GetTickCount() - dwStart >= VCMMAL_REPLY_TIMEOUT_MS) return MMAL_ENOSPC;
        WaitForSingleObject(p->hSlotFree, 50);
    }

    pMsg->magic = MMAL_MAGIC;
    pMsg->msgid = dwMsgId;
    pMsg->control_service = 0;
    pMsg->context = WAITER_CONTEXT_MAGIC | i;
    pMsg->status = 0;
    pMsg->dummy = 0;

    status = SendRaw(p, pMsg, cbMsg);
    if (status == MMAL_SUCCESS &&
        WaitForSingleObject(w->hEvent, VCMMAL_REPLY_TIMEOUT_MS) != WAIT_OBJECT_0) {
        VcMmalLog("vcmmal: no reply to message %u in %u ms", dwMsgId,
            VCMMAL_REPLY_TIMEOUT_MS);
        status = MMAL_EIO;
        fTimedOut = TRUE;
    }

    EnterCriticalSection(&p->cs);
    if (status == MMAL_SUCCESS && !w->fDone) status = MMAL_ENOTCONN;
    if (pcbGot != NULL) *pcbGot = w->cbGot;
    if (fTimedOut && !w->fDone && !p->fServiceClosed) {
        w->fAbandoned = TRUE;   // the receive thread frees it
    } else {
        w->fInUse = FALSE;
        SetEvent(p->hSlotFree);
    }
    LeaveCriticalSection(&p->cs);
    return status;
}

//------------------------------------------------------------------------------
// Open / close
//

MMAL_STATUS_T VcMmalOpen(VCMMAL **ppMmal)
{
    VCMMAL *p;
    VCHIQ_SERVICE_OPEN_IN in;
    DWORD cb, i;

    *ppMmal = NULL;
    p = (VCMMAL *)LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, sizeof(*p));
    if (p == NULL) return MMAL_ENOMEM;
    InitializeCriticalSection(&p->cs);
    p->hSlotFree = CreateEvent(NULL, FALSE, FALSE, NULL);
    for (i = 0; i < MAX_WAITERS; i++)
        p->waiters[i].hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);

    p->hDev = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
        OPEN_EXISTING, 0, NULL);
    if (p->hDev == INVALID_HANDLE_VALUE) {
        VcMmalLog("vcmmal: cannot open VCQ1: (%d)", GetLastError());
        p->hDev = NULL;
        VcMmalClose(p);
        return MMAL_ENXIO;
    }

    in.dwFourCC = VCHIQ_FOURCC('m', 'm', 'a', 'l');
    in.wVersion = MMAL_SERVICE_VERSION;
    in.wVersionMin = MMAL_SERVICE_VERSION_MIN;
    if (!DeviceIoControl(p->hDev, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in),
        &p->hService, sizeof(p->hService), &cb, NULL)) {
        VcMmalLog("vcmmal: cannot open the MMAL service (%d)", GetLastError());
        p->hService = 0;
        VcMmalClose(p);
        return MMAL_ENXIO;
    }

    p->hThread = CreateThread(NULL, 0, RecvThread, p, 0, NULL);
    if (p->hThread == NULL) {
        VcMmalClose(p);
        return MMAL_ENOSPC;
    }
    // Callbacks and replies must not be held up by the application's GUI
    CeSetThreadPriority(p->hThread, CeGetThreadPriority(GetCurrentThread()) - 1);

    *ppMmal = p;
    return MMAL_SUCCESS;
}

void VcMmalClose(VCMMAL *p)
{
    DWORD i;

    if (p == NULL) return;
    p->fStop = TRUE;
    if (p->hThread != NULL) {
        WaitForSingleObject(p->hThread, RECV_TIMEOUT_MS * 5);
        CloseHandle(p->hThread);
    }
    if (p->hDev != NULL) {
        if (p->hService != 0) {
            DeviceIoControl(p->hDev, IOCTL_VCHIQ_SERVICE_CLOSE, &p->hService,
                sizeof(p->hService), NULL, 0, NULL, NULL);
        }
        // Also frees every memory block of this handle once released
        CloseHandle(p->hDev);
    }
    for (i = 0; i < MAX_WAITERS; i++) {
        if (p->waiters[i].hEvent != NULL) CloseHandle(p->waiters[i].hEvent);
    }
    if (p->hSlotFree != NULL) CloseHandle(p->hSlotFree);
    DeleteCriticalSection(&p->cs);
    LocalFree(p);
}

void VcMmalSetCallbacks(VCMMAL *p, VCMMAL_BUFFER_CB pfnBuffer, VCMMAL_EVENT_CB pfnEvent,
    void *pCtx)
{
    p->pCtx = pCtx;
    p->pfnBuffer = pfnBuffer;
    p->pfnEvent = pfnEvent;
}

MMAL_STATUS_T VcMmalMemAlloc(VCMMAL *p, DWORD cbSize, VCHIQ_MEM_INFO *pInfo)
{
    DWORD cb;

    if (!DeviceIoControl(p->hDev, IOCTL_VCHIQ_MEM_ALLOC, &cbSize, sizeof(cbSize),
        pInfo, sizeof(*pInfo), &cb, NULL)) {
        VcMmalLog("vcmmal: MEM_ALLOC of %u bytes failed (%d)", cbSize, GetLastError());
        return MMAL_ENOMEM;
    }
    return MMAL_SUCCESS;
}

MMAL_STATUS_T VcMmalMemFree(VCMMAL *p, DWORD dwId)
{
    if (!DeviceIoControl(p->hDev, IOCTL_VCHIQ_MEM_FREE, &dwId, sizeof(dwId), NULL, 0,
        NULL, NULL)) {
        return MMAL_EINVAL;
    }
    return MMAL_SUCCESS;
}

//------------------------------------------------------------------------------
// Components
//

MMAL_STATUS_T VcMmalComponentCreate(VCMMAL *p, const char *pszName,
    VCMMAL_COMPONENT *pComp)
{
    MMAL_WORKER_COMPONENT_CREATE_MSG msg;
    MMAL_WORKER_COMPONENT_CREATE_REPLY reply;
    MMAL_STATUS_T status;

    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.client_component = (DWORD)pComp;
    strncpy(msg.name, pszName, sizeof(msg.name) - 1);
    msg.pid = GetCurrentProcessId();

    status = SendWait(p, &msg.header, sizeof(msg), MMAL_WORKER_COMPONENT_CREATE,
        &reply, sizeof(reply), NULL);
    if (status != MMAL_SUCCESS) return status;
    if (reply.status != MMAL_SUCCESS) return reply.status;

    pComp->hComponent = reply.component_handle;
    pComp->nInputs = reply.input_num;
    pComp->nOutputs = reply.output_num;
    pComp->nClocks = reply.clock_num;
    return MMAL_SUCCESS;
}

static MMAL_STATUS_T ComponentOp(VCMMAL *p, DWORD hComponent, DWORD dwMsgId)
{
    MMAL_WORKER_COMPONENT_OP msg;
    MMAL_WORKER_REPLY reply;
    MMAL_STATUS_T status;

    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = hComponent;
    status = SendWait(p, &msg.header, sizeof(msg), dwMsgId, &reply, sizeof(reply), NULL);
    return (status != MMAL_SUCCESS) ? status : reply.status;
}

MMAL_STATUS_T VcMmalComponentDestroy(VCMMAL *p, DWORD hComponent)
{
    return ComponentOp(p, hComponent, MMAL_WORKER_COMPONENT_DESTROY);
}

MMAL_STATUS_T VcMmalComponentEnable(VCMMAL *p, DWORD hComponent)
{
    return ComponentOp(p, hComponent, MMAL_WORKER_COMPONENT_ENABLE);
}

MMAL_STATUS_T VcMmalComponentDisable(VCMMAL *p, DWORD hComponent)
{
    return ComponentOp(p, hComponent, MMAL_WORKER_COMPONENT_DISABLE);
}

//------------------------------------------------------------------------------
// Ports
//

static void PortFromReply(VCMMAL_PORT *pPort, const MMAL_WORKER_PORT_INFO *pReply)
{
    pPort->hPort = pReply->port_handle;
    pPort->port = pReply->port;
    pPort->format = pReply->format;
    pPort->es = pReply->es;
    memcpy(pPort->extradata, pReply->extradata, sizeof(pPort->extradata));
}

MMAL_STATUS_T VcMmalPortGet(VCMMAL *p, DWORD hComponent, DWORD dwType, DWORD dwIndex,
    VCMMAL_PORT *pPort)
{
    MMAL_WORKER_PORT_INFO_GET_MSG msg;
    MMAL_WORKER_PORT_INFO reply;
    MMAL_STATUS_T status;

    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = hComponent;
    msg.port_type = dwType;
    msg.index = dwIndex;
    status = SendWait(p, &msg.header, sizeof(msg), MMAL_WORKER_PORT_INFO_GET, &reply,
        sizeof(reply), NULL);
    if (status != MMAL_SUCCESS) return status;
    if (reply.status != MMAL_SUCCESS) return reply.status;
    // reply.found is not filled in by the firmware (Linux: "unused"): only
    // the status says whether the port exists

    memset(pPort, 0, sizeof(*pPort));
    pPort->hComponent = hComponent;
    pPort->dwType = dwType;
    pPort->dwIndex = dwIndex;
    PortFromReply(pPort, &reply);
    return MMAL_SUCCESS;
}

MMAL_STATUS_T VcMmalPortSet(VCMMAL *p, VCMMAL_PORT *pPort)
{
    MMAL_WORKER_PORT_INFO_SET_MSG msg;
    MMAL_WORKER_PORT_INFO reply;
    MMAL_STATUS_T status;

    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = pPort->hComponent;
    msg.port_type = pPort->dwType;
    msg.index = pPort->dwIndex;
    msg.port = pPort->port;
    msg.format = pPort->format;
    msg.es = pPort->es;
    if (msg.format.extradata_size > MMAL_FORMAT_EXTRADATA_MAX_SIZE)
        msg.format.extradata_size = MMAL_FORMAT_EXTRADATA_MAX_SIZE;
    memcpy(msg.extradata, pPort->extradata, msg.format.extradata_size);

    status = SendWait(p, &msg.header, sizeof(msg), MMAL_WORKER_PORT_INFO_SET, &reply,
        sizeof(reply), NULL);
    if (status != MMAL_SUCCESS) return status;
    if (reply.status != MMAL_SUCCESS) return reply.status;

    // The firmware answers with the port as it now is (buffer sizes may change)
    PortFromReply(pPort, &reply);
    return MMAL_SUCCESS;
}

MMAL_STATUS_T VcMmalPortParamSet(VCMMAL *p, const VCMMAL_PORT *pPort, DWORD dwId,
    const void *pValue, DWORD cbValue)
{
    MMAL_WORKER_PORT_PARAM msg;
    MMAL_WORKER_REPLY reply;
    MMAL_STATUS_T status;

    if (cbValue > sizeof(msg.space)) return MMAL_ENOSPC;
    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = pPort->hComponent;
    msg.port_handle = pPort->hPort;
    msg.param.id = dwId;
    msg.param.size = sizeof(MMAL_PARAMETER_HEADER_T) + cbValue;
    memcpy(msg.space, pValue, cbValue);

    // userland mmal_vc_port_parameter_set: up to the end of the value
    status = SendWait(p, &msg.header,
        (DWORD)((BYTE *)&msg.param - (BYTE *)&msg) + msg.param.size,
        MMAL_WORKER_PORT_PARAMETER_SET, &reply, sizeof(reply), NULL);
    return (status != MMAL_SUCCESS) ? status : reply.status;
}

MMAL_STATUS_T VcMmalPortParamGet(VCMMAL *p, const VCMMAL_PORT *pPort, DWORD dwId,
    void *pValue, DWORD *pcbValue)
{
    MMAL_WORKER_PORT_PARAM msg;
    MMAL_WORKER_PORT_PARAM_GET_REPLY reply;
    MMAL_STATUS_T status;
    DWORD cbValue;

    if (*pcbValue > sizeof(msg.space)) *pcbValue = sizeof(msg.space);
    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = pPort->hComponent;
    msg.port_handle = pPort->hPort;
    msg.param.id = dwId;
    msg.param.size = sizeof(MMAL_PARAMETER_HEADER_T) + *pcbValue;

    status = SendWait(p, &msg.header, sizeof(msg), MMAL_WORKER_PORT_PARAMETER_GET,
        &reply, sizeof(reply), NULL);
    if (status != MMAL_SUCCESS) return status;
    if (reply.status != MMAL_SUCCESS) return reply.status;

    cbValue = (reply.param.size > sizeof(MMAL_PARAMETER_HEADER_T)) ?
        reply.param.size - sizeof(MMAL_PARAMETER_HEADER_T) : 0;
    if (cbValue > sizeof(reply.space)) cbValue = sizeof(reply.space);
    memcpy(pValue, reply.space, min(cbValue, *pcbValue));
    *pcbValue = cbValue;
    return MMAL_SUCCESS;
}

MMAL_STATUS_T VcMmalPortParamSetUint32(VCMMAL *p, const VCMMAL_PORT *pPort, DWORD dwId,
    DWORD dwValue)
{
    return VcMmalPortParamSet(p, pPort, dwId, &dwValue, sizeof(dwValue));
}

MMAL_STATUS_T VcMmalPortAction(VCMMAL *p, const VCMMAL_PORT *pPort, DWORD dwAction)
{
    MMAL_WORKER_PORT_ACTION_MSG msg;
    MMAL_WORKER_REPLY reply;
    MMAL_STATUS_T status;

    memset(&msg, 0, sizeof(msg));
    memset(&reply, 0, sizeof(reply));
    msg.component_handle = pPort->hComponent;
    msg.port_handle = pPort->hPort;
    msg.action = dwAction;
    if (dwAction == MMAL_WORKER_PORT_ACTION_ENABLE) msg.param.enable.port = pPort->port;
    status = SendWait(p, &msg.header, sizeof(msg), MMAL_WORKER_PORT_ACTION, &reply,
        sizeof(reply), NULL);
    return (status != MMAL_SUCCESS) ? status : reply.status;
}

MMAL_STATUS_T VcMmalBufferSend(VCMMAL *p, const VCMMAL_PORT *pPort,
    const MMAL_BUFFER_HEADER_T *pHdr, DWORD dwVideoFlags, DWORD dwClientContext,
    BOOL fZeroCopy)
{
    MMAL_WORKER_BUFFER_FROM_HOST_MSG msg;

    memset(&msg, 0, sizeof(msg));
    msg.header.magic = MMAL_MAGIC;
    msg.header.msgid = MMAL_WORKER_BUFFER_FROM_HOST;
    msg.drvbuf.magic = MMAL_MAGIC;
    msg.drvbuf.component_handle = pPort->hComponent;
    msg.drvbuf.port_handle = pPort->hPort;
    msg.drvbuf.client_context = dwClientContext;
    msg.buffer_header = *pHdr;
    msg.buffer_header_type_specific.video.flags = dwVideoFlags;
    msg.is_zero_copy = fZeroCopy ? 1 : 0;
    msg.payload_in_message = 0;
    // The whole message, as Linux vchiq-mmal sends it
    return SendRaw(p, &msg, sizeof(msg));
}
