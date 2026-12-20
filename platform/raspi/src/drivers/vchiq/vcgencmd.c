//
// vcgencmd.c - 'GCMD' general command service client (CEonPi)
//
// Protocol (Raspberry Pi userland interface/vmcs_host/vc_vchi_gencmd.c,
// BSD): service 'GCMD', version 1 (minimum 1). The request is the command
// text including its terminating NUL; the answer is one message: a 32-bit
// error code (0 = ok) followed by the answer text.
//
#include <windows.h>
#include "vcsvc.h"

#define GENCMD_VERSION          1
#define GENCMD_VERSION_MIN      1
#define GENCMD_MAX_COMMAND      1024
#define GENCMD_MAX_REPLY        (4096 - 4)
#define GENCMD_TIMEOUT_MS       2000

static VCHIQ_SERVICE_HANDLE_T g_hGencmd;
static CRITICAL_SECTION g_csGencmd;     // one command at a time
static CRITICAL_SECTION g_csReply;
static HANDLE g_hReplyEvent;
static BOOL g_fWaiting;
static char g_reply[GENCMD_MAX_REPLY];
static DWORD g_cbReply;

ssize_t VcCopyFromContext(void *context, void *dest, size_t offset, size_t maxsize)
{
    memcpy(dest, (const BYTE *)context + offset, maxsize);
    return (ssize_t)maxsize;
}

// Runs on the VCHIQ slot handler thread: copy the answer, release the slot
static VCHIQ_STATUS_T GencmdCallback(VCHIQ_REASON_T reason, VCHIQ_HEADER_T *header,
    VCHIQ_SERVICE_HANDLE_T handle, void *bulk_user)
{
    (void)bulk_user;
    if (reason != VCHIQ_MESSAGE_AVAILABLE) return VCHIQ_SUCCESS;

    EnterCriticalSection(&g_csReply);
    if (g_fWaiting) {
        g_cbReply = min(header->size, sizeof(g_reply));
        memcpy(g_reply, header->data, g_cbReply);
        g_fWaiting = FALSE;
        SetEvent(g_hReplyEvent);
    } else {
        vchiq_ce_log("gencmd: unexpected message (%u bytes)", header->size);
    }
    LeaveCriticalSection(&g_csReply);

    vchiq_release_message(handle, header);
    return VCHIQ_SUCCESS;
}

BOOL VcGencmdOpen(VCHIQ_INSTANCE_T instance)
{
    VCHIQ_SERVICE_PARAMS_T params;
    VCHIQ_STATUS_T status;

    InitializeCriticalSection(&g_csGencmd);
    InitializeCriticalSection(&g_csReply);
    g_hReplyEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (g_hReplyEvent == NULL) return FALSE;

    memset(&params, 0, sizeof(params));
    params.fourcc = VCHIQ_MAKE_FOURCC('G', 'C', 'M', 'D');
    params.callback = GencmdCallback;
    params.version = GENCMD_VERSION;
    params.version_min = GENCMD_VERSION_MIN;
    status = vchiq_open_service(instance, &params, &g_hGencmd);
    if (status != VCHIQ_SUCCESS) {
        vchiq_ce_log("gencmd: cannot open the GCMD service (%d)", status);
        g_hGencmd = VCHIQ_SERVICE_HANDLE_INVALID;
        return FALSE;
    }
    return TRUE;
}

BOOL VcGencmd(const char *pszCmd, int *pnError, char *pszReply, DWORD cchReply)
{
    size_t cbCmd = strlen(pszCmd) + 1;
    DWORD cbText;
    BOOL fOk = FALSE;

    *pnError = -1;
    if (cchReply > 0) pszReply[0] = '\0';
    if (g_hGencmd == VCHIQ_SERVICE_HANDLE_INVALID || cbCmd > GENCMD_MAX_COMMAND)
        return FALSE;

    EnterCriticalSection(&g_csGencmd);

    EnterCriticalSection(&g_csReply);
    g_fWaiting = TRUE;
    ResetEvent(g_hReplyEvent);
    LeaveCriticalSection(&g_csReply);

    if (vchiq_queue_message(g_hGencmd, VcCopyFromContext, (void *)pszCmd, cbCmd) !=
        VCHIQ_SUCCESS) {
        vchiq_ce_log("gencmd: cannot send \"%s\"", pszCmd);
    } else if (WaitForSingleObject(g_hReplyEvent, GENCMD_TIMEOUT_MS) != WAIT_OBJECT_0) {
        vchiq_ce_log("gencmd: no answer to \"%s\" in %u ms", pszCmd, GENCMD_TIMEOUT_MS);
    } else if (g_cbReply < sizeof(int)) {
        vchiq_ce_log("gencmd: short answer to \"%s\" (%u bytes)", pszCmd, g_cbReply);
    } else {
        *pnError = *(int *)g_reply;
        cbText = g_cbReply - sizeof(int);
        if (cchReply > 0) {
            if (cbText > cchReply - 1) cbText = cchReply - 1;
            memcpy(pszReply, g_reply + sizeof(int), cbText);
            pszReply[cbText] = '\0';
        }
        fOk = TRUE;
    }

    EnterCriticalSection(&g_csReply);
    g_fWaiting = FALSE;
    LeaveCriticalSection(&g_csReply);

    LeaveCriticalSection(&g_csGencmd);
    return fOk;
}
