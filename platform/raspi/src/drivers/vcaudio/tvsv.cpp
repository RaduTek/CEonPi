//
// tvsv.cpp - minimal client of the firmware's TV service 'TVSV' (see tvsv.h)
//
#include <windows.h>
#include <vchiqapi.h>
#include "tvsv.h"

#define TVSV_VERSION            1
#define TVSV_VERSION_MIN        1
#define TVSV_CMD_GET_STATE      0           // VC_TV_GET_STATE
#define TVSV_REPLY_TIMEOUT_MS   1000

static HANDLE g_hVcq = INVALID_HANDLE_VALUE;
static DWORD  g_hService;                   // 0 = not open
static BOOL   g_fWarned;

static void CloseService(void)
{
    DWORD dw;
    if (g_hService != 0) {
        DeviceIoControl(g_hVcq, IOCTL_VCHIQ_SERVICE_CLOSE, &g_hService, sizeof(g_hService),
                        NULL, 0, &dw, NULL);
        g_hService = 0;
    }
}

static BOOL OpenService(void)
{
    VCHIQ_SERVICE_OPEN_IN in;
    DWORD dw;

    if (g_hService != 0)
        return TRUE;
    if (g_hVcq == INVALID_HANDLE_VALUE) {
        g_hVcq = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                            OPEN_EXISTING, 0, NULL);
        if (g_hVcq == INVALID_HANDLE_VALUE)
            return FALSE;                   // auds.cpp logs a missing VCQ1:
    }
    in.dwFourCC = VCHIQ_FOURCC('T', 'V', 'S', 'V');
    in.wVersion = TVSV_VERSION;
    in.wVersionMin = TVSV_VERSION_MIN;
    if (!DeviceIoControl(g_hVcq, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &g_hService,
                         sizeof(g_hService), &dw, NULL)) {
        if (!g_fWarned) {
            g_fWarned = TRUE;
            RETAILMSG(1, (L"VCAUD: the firmware refused the TV service TVSV (%u)\r\n",
                          GetLastError()));
        }
        g_hService = 0;
        return FALSE;
    }
    return TRUE;
}

BOOL TvsvGetState(DWORD *pdwState)
{
    struct {
        VCHIQ_MSG_SEND_HDR hdr;
        DWORD dwCmd;
    } req;
    VCHIQ_MSG_RECV_IN rin;
    DWORD reply[8], cb;

    if (!OpenService())
        return FALSE;

    // Drop a late reply to an earlier request that timed out
    rin.hService = g_hService;
    rin.dwTimeoutMs = 0;
    while (DeviceIoControl(g_hVcq, IOCTL_VCHIQ_MSG_RECV, &rin, sizeof(rin), reply,
                           sizeof(reply), &cb, NULL))
        ;

    req.hdr.hService = g_hService;
    req.hdr.cbData = sizeof(req.dwCmd);
    req.dwCmd = TVSV_CMD_GET_STATE;
    if (!DeviceIoControl(g_hVcq, IOCTL_VCHIQ_MSG_SEND, &req, sizeof(req), NULL, 0, &cb,
                         NULL)) {
        RETAILMSG(1, (L"VCAUD: TVSV GET_STATE send failed (%u)\r\n", GetLastError()));
        CloseService();                     // reopen next time
        return FALSE;
    }

    rin.dwTimeoutMs = TVSV_REPLY_TIMEOUT_MS;
    if (!DeviceIoControl(g_hVcq, IOCTL_VCHIQ_MSG_RECV, &rin, sizeof(rin), reply,
                         sizeof(reply), &cb, NULL)) {
        DWORD dwErr = GetLastError();
        RETAILMSG(1, (L"VCAUD: TVSV GET_STATE got no answer (%u)\r\n", dwErr));
        if (dwErr != ERROR_TIMEOUT)
            CloseService();
        return FALSE;
    }
    if (cb < sizeof(DWORD) || (cb == sizeof(DWORD) && (LONG)reply[0] < 0)) {
        RETAILMSG(1, (L"VCAUD: TVSV GET_STATE failed (%u bytes, %d)\r\n", cb,
                      cb >= sizeof(DWORD) ? (LONG)reply[0] : 0));
        return FALSE;
    }
    *pdwState = reply[0];
    return TRUE;
}

void TvsvClose(void)
{
    CloseService();
    if (g_hVcq != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hVcq);
        g_hVcq = INVALID_HANDLE_VALUE;
    }
}
