//
// auds.cpp - client of the VideoCore audio service 'AUDS' (see auds.h)
//
// Protocol: src\sharedinc\vcaudiodefs.h. Messages go through vchiq.dll's user
// interface (VCQ1:, IOCTL_VCHIQ_MSG_SEND / MSG_RECV), which also works from
// a driver. A receive thread takes the firmware's messages: RESULT wakes the
// one waiting request, COMPLETE credits the byte count (AudsQueued). The
// same thread checks for stalls and blocked sends every 100 ms.
//
#include <windows.h>
#include <vchiqapi.h>
#include <vcaudiodefs.h>
#include "auds.h"

#define AUDS_RESULT_TIMEOUT_MS  2000
#define AUDS_RECV_TIMEOUT_MS    100         // also the check interval
#define AUDS_STALL_MS           500         // no COMPLETE while data is out: lost
#define AUDS_SEND_SLOW_MS       100         // log a send that took this long
#define AUDS_SEND_BLOCKED_MS    500         // log a send still blocked after this
#define AUDS_STATS_PERIOD_MS    10000       // verbose statistics
#define AUDS_COOKIE_MAGIC       0x55414543  // 'CEAU', in WRITE.callback
#define AUDS_LOG_RAW_COMPLETES  4           // log the first few COMPLETEs raw
#define AUDS_TYPE_SAMPLES       100         // MsgName of a data message

// Send buffers: a message header for vchiq.dll followed by the message
typedef struct {
    VCHIQ_MSG_SEND_HDR hdr;
    VC_AUDIO_MSG_T msg;
} AUDS_CTRL_BUF;

typedef struct {
    VCHIQ_MSG_SEND_HDR hdr;
    DWORD data[AUDS_PACKET_BYTES / sizeof(DWORD)];
} AUDS_DATA_BUF;

static CRITICAL_SECTION g_csSend;       // sends, connect/disconnect, requests
static CRITICAL_SECTION g_csCnt;        // counters (shared with the receive thread)
static BOOL             g_fInit;

static HANDLE           g_hVcq = INVALID_HANDLE_VALUE;
static DWORD            g_hService;     // 0 = not open
static HANDLE           g_hThread;
static volatile BOOL    g_fStopThread;
static volatile BOOL    g_fDead;        // the firmware closed the service
static BOOL             g_fConnected;
static BOOL             g_fWarnedNoVcq;
static BOOL             g_fStarted;     // START sent, no STOP since (g_csSend)
static BOOL             g_fVerbose;

static HANDLE           g_hResult;      // auto-reset: a RESULT arrived
static volatile LONG    g_lResult;

static DWORD            g_dwPriority;
static DWORD            g_dwConfig[4];  // channels, rate, bits, dest sent last (0 = none)

// Byte count (g_csCnt). g_dwGen changes at every STOP and goes out as
// WRITE.cookie: COMPLETEs of data sent before a STOP no longer count.
static volatile DWORD   g_dwGen;
static DWORD            g_cbInFw;       // bytes sent, not yet reported consumed
static DWORD            g_dwLastProgress;   // tick of the last COMPLETE / first write
static AUDS_STATS       g_st;
static DWORD            g_nRawLogged;

// Verbose statistics (g_csCnt): a period starts with the first write or
// COMPLETE and is logged AUDS_STATS_PERIOD_MS later
static DWORD            g_dwStatsStart;     // 0 = no period running
static DWORD            g_dwLastComplete;
static DWORD            g_dwMaxGap;
static DWORD            g_nPeriodWrites, g_cbPeriodSent;
static DWORD            g_nPeriodCompletes, g_cbPeriod, g_nPeriodStarved;
static DWORD            g_nPeriodForeign;

// Send diagnostics: a MSG_SEND in progress (vchiq_queue_message can block
// when the firmware does not take messages), checked by the receive thread
static volatile DWORD   g_dwSendStart;  // tick | 1 while a send runs, else 0
static volatile LONG    g_lSendType;
static volatile BOOL    g_fSendBlockLogged;

static AUDS_CTRL_BUF    g_ctrl;         // under g_csSend
static AUDS_DATA_BUF    g_data;         // filled by the caller, sent under g_csSend

static LPCWSTR MsgName(LONG type)
{
    switch (type) {
    case VC_AUDIO_MSG_TYPE_CONFIG:  return L"CONFIG";
    case VC_AUDIO_MSG_TYPE_CONTROL: return L"CONTROL";
    case VC_AUDIO_MSG_TYPE_OPEN:    return L"OPEN";
    case VC_AUDIO_MSG_TYPE_CLOSE:   return L"CLOSE";
    case VC_AUDIO_MSG_TYPE_START:   return L"START";
    case VC_AUDIO_MSG_TYPE_STOP:    return L"STOP";
    case VC_AUDIO_MSG_TYPE_WRITE:   return L"WRITE";
    case AUDS_TYPE_SAMPLES:         return L"samples";
    default:                        return L"?";
    }
}

// ---------------------------------------------------------------------------
// Verbose statistics (g_csCnt held)
// ---------------------------------------------------------------------------
static void PeriodStart(DWORD dwNow)
{
    if (g_fVerbose && g_dwStatsStart == 0) {
        g_dwStatsStart = dwNow;
        g_dwLastComplete = dwNow;
    }
}

static void PeriodLogIfDue(DWORD dwNow)
{
    if (!g_fVerbose || g_dwStatsStart == 0 || dwNow - g_dwStatsStart < AUDS_STATS_PERIOD_MS)
        return;
    if (dwNow - g_dwLastComplete > g_dwMaxGap)
        g_dwMaxGap = dwNow - g_dwLastComplete;
    RETAILMSG(1, (L"VCAUD: %u ms: %u writes (%u bytes), %u completes (%u bytes), longest gap %u ms, %u starved, %u foreign, %u stalls, queued %u\r\n",
                  dwNow - g_dwStatsStart, g_nPeriodWrites, g_cbPeriodSent, g_nPeriodCompletes,
                  g_cbPeriod, g_dwMaxGap, g_nPeriodStarved, g_st.dwForeign - g_nPeriodForeign,
                  g_st.dwStalls, g_cbInFw));
    g_dwStatsStart = 0;
    g_dwMaxGap = 0;
    g_nPeriodWrites = 0;
    g_cbPeriodSent = 0;
    g_nPeriodCompletes = 0;
    g_cbPeriod = 0;
    g_nPeriodStarved = 0;
    g_nPeriodForeign = g_st.dwForeign;
}

// ---------------------------------------------------------------------------
// Receive thread
// ---------------------------------------------------------------------------
static void OnComplete(const VC_AUDIO_COMPLETE_T *c)
{
    DWORD cb = c->count & VC_AUDIO_COMPLETE_COUNT_MASK;
    BOOL fStarved = (c->count & VC_AUDIO_COMPLETE_STARVED) != 0;
    DWORD dwNow = GetTickCount();

    EnterCriticalSection(&g_csCnt);
    if (g_nRawLogged < AUDS_LOG_RAW_COMPLETES) {
        g_nRawLogged++;
        RETAILMSG(1, (L"VCAUD: COMPLETE raw count 0x%08x cookies 0x%08x/%u (gen %u, out %u)\r\n",
                      c->count, c->callback, c->cookie, g_dwGen, g_cbInFw));
    }
    if (g_fVerbose) {
        PeriodStart(dwNow);
        if (dwNow - g_dwLastComplete > g_dwMaxGap)
            g_dwMaxGap = dwNow - g_dwLastComplete;
        g_dwLastComplete = dwNow;
        g_nPeriodCompletes++;
        g_cbPeriod += cb;
        if (fStarved)
            g_nPeriodStarved++;
    }
    if (c->callback != AUDS_COOKIE_MAGIC || c->cookie != g_dwGen) {
        g_st.dwForeign++;                   // sent before the last STOP
    } else {
        g_st.dwCompletes++;
        g_st.dwPlayed += cb;
        if (fStarved)
            g_st.dwStarved++;
        g_dwLastProgress = dwNow;
        if (cb > g_cbInFw) {
            g_st.dwOverrun++;
            cb = g_cbInFw;
        }
        g_cbInFw -= cb;
        if (fStarved)
            g_cbInFw = 0;                   // the firmware ran empty (as FreeBSD)
    }
    LeaveCriticalSection(&g_csCnt);
}

// After every message and every AUDS_RECV_TIMEOUT_MS
static void CheckStall(void)
{
    DWORD dwNow = GetTickCount(), cbLost = 0, dwSilent = 0, nStalls = 0;
    DWORD dwSendStart = g_dwSendStart;

    EnterCriticalSection(&g_csCnt);
    // Data is out and nothing has been reported for AUDS_STALL_MS (the
    // firmware reports every few ms while it plays): assume it was dropped,
    // so a lost report cannot hold the stream for ever
    if (g_cbInFw > 0 && dwNow - g_dwLastProgress >= AUDS_STALL_MS) {
        cbLost = g_cbInFw;
        dwSilent = dwNow - g_dwLastProgress;
        g_cbInFw = 0;
        g_dwLastProgress = dwNow;
        nStalls = ++g_st.dwStalls;
    }
    PeriodLogIfDue(dwNow);
    LeaveCriticalSection(&g_csCnt);

    if (nStalls && (nStalls <= 20 || g_fVerbose))
        RETAILMSG(1, (L"VCAUD: no COMPLETE for %u ms with %u bytes out: assuming the firmware dropped them (stall %u)\r\n",
                      dwSilent, cbLost, nStalls));

    // (signed: the send may have started after dwNow was read)
    if (dwSendStart != 0 && (LONG)(dwNow - dwSendStart) >= AUDS_SEND_BLOCKED_MS &&
        !g_fSendBlockLogged) {
        g_fSendBlockLogged = TRUE;
        RETAILMSG(1, (L"VCAUD: sending %s to the firmware has been blocked for %u ms (vchiq does not take the message)\r\n",
                      MsgName(g_lSendType), dwNow - dwSendStart));
    }
}

static DWORD WINAPI RecvThread(LPVOID pv)
{
    static DWORD s_buf[VCHIQ_MAX_MSG_BYTES / sizeof(DWORD)];
    VCHIQ_MSG_RECV_IN in;
    const VC_AUDIO_MSG_T *m = (const VC_AUDIO_MSG_T *)s_buf;
    DWORD cb, dwErr;

    (void)pv;
    in.hService = g_hService;
    in.dwTimeoutMs = AUDS_RECV_TIMEOUT_MS;

    while (!g_fStopThread) {
        if (!DeviceIoControl(g_hVcq, IOCTL_VCHIQ_MSG_RECV, &in, sizeof(in), s_buf,
                             sizeof(s_buf), &cb, NULL)) {
            dwErr = GetLastError();
            if (dwErr == ERROR_TIMEOUT) {
                CheckStall();
                continue;
            }
            if (!g_fStopThread)
                RETAILMSG(1, (L"VCAUD: the firmware closed the AUDS service (receive error %u)\r\n",
                              dwErr));
            g_fDead = TRUE;
            SetEvent(g_hResult);            // fail a waiting request at once
            break;
        }
        if (cb >= sizeof(LONG)) {
            switch (m->type) {
            case VC_AUDIO_MSG_TYPE_RESULT:
                g_lResult = (cb >= 8) ? m->u.result.success : -1;
                SetEvent(g_hResult);
                break;
            case VC_AUDIO_MSG_TYPE_COMPLETE:
                if (cb >= 16)
                    OnComplete(&m->u.complete);
                break;
            default:
                RETAILMSG(1, (L"VCAUD: unexpected message type %d (%u bytes)\r\n", m->type, cb));
                break;
            }
        }
        CheckStall();
    }
    return 0;
}

// Forget the firmware's data after a STOP or a reconnect
static void DroppedByStop(void)
{
    EnterCriticalSection(&g_csCnt);
    g_dwGen++;                              // its late COMPLETEs no longer count
    g_cbInFw = 0;
    LeaveCriticalSection(&g_csCnt);
}

// ---------------------------------------------------------------------------
// Sending (g_csSend held)
// ---------------------------------------------------------------------------

// One MSG_SEND, timed: the receive thread reports it while it is blocked,
// and a slow one is logged here when it returns.
static BOOL SendTimed(void *pBuf, DWORD cbBuf, LONG type)
{
    DWORD dw, dwStart = GetTickCount(), dwTook;
    BOOL fOk;

    g_lSendType = type;
    g_dwSendStart = dwStart | 1;
    fOk = DeviceIoControl(g_hVcq, IOCTL_VCHIQ_MSG_SEND, pBuf, cbBuf, NULL, 0, &dw, NULL);
    g_dwSendStart = 0;
    dwTook = GetTickCount() - dwStart;
    if (dwTook >= AUDS_SEND_SLOW_MS || g_fSendBlockLogged) {
        RETAILMSG(1, (L"VCAUD: sending %s took %u ms\r\n", MsgName(type), dwTook));
        g_fSendBlockLogged = FALSE;
    }
    return fOk;
}

static BOOL SendFailed(LONG type)
{
    DWORD dwErr = GetLastError();
    RETAILMSG(1, (L"VCAUD: sending %s failed (%u)\r\n", MsgName(type), dwErr));
    if (dwErr == ERROR_HANDLE_EOF || dwErr == ERROR_INVALID_HANDLE)
        g_fDead = TRUE;
    return FALSE;
}

static BOOL SendCtrl(void)
{
    g_ctrl.hdr.hService = g_hService;
    g_ctrl.hdr.cbData = sizeof(VC_AUDIO_MSG_T);
    if (!SendTimed(&g_ctrl, sizeof(g_ctrl), g_ctrl.msg.type))
        return SendFailed(g_ctrl.msg.type);
    return TRUE;
}

// Sends g_ctrl.msg and waits for its RESULT. Returns the firmware's result
// (0 = ok), or -1000 if nothing came back.
static LONG Request(void)
{
    ResetEvent(g_hResult);
    g_lResult = -1000;
    if (!SendCtrl())
        return -1000;
    if (WaitForSingleObject(g_hResult, AUDS_RESULT_TIMEOUT_MS) != WAIT_OBJECT_0) {
        RETAILMSG(1, (L"VCAUD: no RESULT for %s within %u ms\r\n", MsgName(g_ctrl.msg.type),
                      AUDS_RESULT_TIMEOUT_MS));
        return -1000;
    }
    if (g_fDead)
        return -1000;
    return g_lResult;
}

static void SetMsg(LONG type)
{
    memset(&g_ctrl.msg, 0, sizeof(g_ctrl.msg));
    g_ctrl.msg.type = type;
}

// Closes the service and stops the receive thread
static void Disconnect(BOOL fSendClose)
{
    DWORD dw;

    if (g_hService != 0) {
        if (fSendClose && !g_fDead) {
            LONG lRes;
            SetMsg(VC_AUDIO_MSG_TYPE_CLOSE);
            lRes = Request();
            if (lRes != 0)
                RETAILMSG(1, (L"VCAUD: CLOSE result %d\r\n", lRes));
        }
        g_fStopThread = TRUE;
        // Closing the service ends the thread's MSG_RECV (ERROR_HANDLE_EOF)
        DeviceIoControl(g_hVcq, IOCTL_VCHIQ_SERVICE_CLOSE, &g_hService, sizeof(g_hService),
                        NULL, 0, &dw, NULL);
        g_hService = 0;
    }
    if (g_hThread != NULL) {
        if (WaitForSingleObject(g_hThread, 2000) != WAIT_OBJECT_0)
            RETAILMSG(1, (L"VCAUD: receive thread did not exit\r\n"));
        CloseHandle(g_hThread);
        g_hThread = NULL;
    }
    g_fConnected = FALSE;
    g_fStarted = FALSE;
    DroppedByStop();                        // a new connection starts empty
    g_fDead = FALSE;
    g_fStopThread = FALSE;
    g_dwConfig[0] = g_dwConfig[1] = g_dwConfig[2] = g_dwConfig[3] = 0;
}

// ---------------------------------------------------------------------------
// Interface
// ---------------------------------------------------------------------------
BOOL AudsInit(DWORD dwPriority, BOOL fVerbose)
{
    g_fVerbose = fVerbose;
    g_dwPriority = dwPriority;
    g_hResult = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (g_hResult == NULL)
        return FALSE;
    InitializeCriticalSection(&g_csSend);
    InitializeCriticalSection(&g_csCnt);
    g_fInit = TRUE;
    return TRUE;
}

void AudsDeinit(void)
{
    if (!g_fInit)
        return;
    EnterCriticalSection(&g_csSend);
    Disconnect(TRUE);
    if (g_hVcq != INVALID_HANDLE_VALUE) {
        CloseHandle(g_hVcq);
        g_hVcq = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_csSend);
    DeleteCriticalSection(&g_csCnt);
    DeleteCriticalSection(&g_csSend);
    CloseHandle(g_hResult);
    g_fInit = FALSE;
}

BOOL AudsConnect(void)
{
    VCHIQ_SERVICE_OPEN_IN in;
    DWORD dw, dwStart;
    BOOL fOk = FALSE;

    if (!g_fInit)
        return FALSE;

    EnterCriticalSection(&g_csSend);
    if (g_fConnected && !g_fDead) {
        LeaveCriticalSection(&g_csSend);
        return TRUE;
    }
    if (g_fConnected) {
        RETAILMSG(1, (L"VCAUD: reconnecting to AUDS\r\n"));
        Disconnect(FALSE);
    }

    dwStart = GetTickCount();
    if (g_hVcq == INVALID_HANDLE_VALUE) {
        g_hVcq = CreateFile(VCHIQ_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                            OPEN_EXISTING, 0, NULL);
        if (g_hVcq == INVALID_HANDLE_VALUE) {
            if (!g_fWarnedNoVcq) {
                g_fWarnedNoVcq = TRUE;
                RETAILMSG(1, (L"VCAUD: ERROR cannot open VCQ1: (%u); is vchiq.dll (BSP_VCHIQ) in the image?\r\n",
                              GetLastError()));
            }
            goto done;
        }
    }

    in.dwFourCC = VCHIQ_FOURCC('A', 'U', 'D', 'S');
    in.wVersion = VC_AUDIOSERV_VER;
    in.wVersionMin = VC_AUDIOSERV_MIN_VER;
    if (!DeviceIoControl(g_hVcq, IOCTL_VCHIQ_SERVICE_OPEN, &in, sizeof(in), &g_hService,
                         sizeof(g_hService), &dw, NULL)) {
        RETAILMSG(1, (L"VCAUD: ERROR the firmware refused service AUDS version %u (min %u), error %u\r\n",
                      VC_AUDIOSERV_VER, VC_AUDIOSERV_MIN_VER, GetLastError()));
        g_hService = 0;
        goto done;
    }

    g_fDead = FALSE;
    g_fStopThread = FALSE;
    g_hThread = CreateThread(NULL, 0, RecvThread, NULL, 0, NULL);
    if (g_hThread == NULL) {
        RETAILMSG(1, (L"VCAUD: ERROR cannot create the receive thread\r\n"));
        Disconnect(FALSE);
        goto done;
    }
    CeSetThreadPriority(g_hThread, g_dwPriority);

    // OPEN has no answer
    SetMsg(VC_AUDIO_MSG_TYPE_OPEN);
    if (!SendCtrl()) {
        Disconnect(FALSE);
        goto done;
    }
    g_fConnected = TRUE;
    fOk = TRUE;
    RETAILMSG(1, (L"VCAUD: AUDS connected (version %u), %u ms\r\n",
                  VC_AUDIOSERV_VER, GetTickCount() - dwStart));

done:
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

BOOL AudsConfig(DWORD dwChannels, DWORD dwRate, DWORD dwBits, DWORD dwDest)
{
    LONG lCtl, lCfg;
    BOOL fOk = TRUE;

    EnterCriticalSection(&g_csSend);
    if (!g_fConnected || g_fDead) {
        LeaveCriticalSection(&g_csSend);
        return FALSE;
    }
    if (g_dwConfig[0] != dwChannels || g_dwConfig[1] != dwRate || g_dwConfig[2] != dwBits ||
        g_dwConfig[3] != dwDest) {
        // A new format or output while the firmware is still playing (it
        // stays started between streams): stop it first, as Linux configures
        // a stopped stream. The caller's AudsStart starts it again.
        if (g_fStarted) {
            SetMsg(VC_AUDIO_MSG_TYPE_STOP);
            SendCtrl();
            g_fStarted = FALSE;
            DroppedByStop();
        }

        SetMsg(VC_AUDIO_MSG_TYPE_CONTROL);
        g_ctrl.msg.u.control.volume = 0;            // 0 dB; volume is applied in software
        g_ctrl.msg.u.control.dest = dwDest;
        lCtl = Request();

        SetMsg(VC_AUDIO_MSG_TYPE_CONFIG);
        g_ctrl.msg.u.config.channels = dwChannels;
        g_ctrl.msg.u.config.samplerate = dwRate;
        g_ctrl.msg.u.config.bps = dwBits;
        lCfg = Request();

        RETAILMSG(1, (L"VCAUD: config %u Hz %u-bit %u ch to %s: CONTROL result %d, CONFIG result %d\r\n",
                      dwRate, dwBits, dwChannels,
                      (dwDest == VC_AUDIO_DEST_HDMI) ? L"HDMI" :
                      (dwDest == VC_AUDIO_DEST_HEADPHONES) ? L"the analog jack" : L"auto",
                      lCtl, lCfg));
        if (lCtl == 0 && lCfg == 0) {
            g_dwConfig[0] = dwChannels;
            g_dwConfig[1] = dwRate;
            g_dwConfig[2] = dwBits;
            g_dwConfig[3] = dwDest;
        } else {
            fOk = FALSE;
        }
    }
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

BOOL AudsStart(void)
{
    BOOL fOk = FALSE;

    EnterCriticalSection(&g_csSend);
    // Statistics only: the firmware may still hold the last stream's data,
    // so the byte count carries on
    EnterCriticalSection(&g_csCnt);
    g_st.dwWrites = 0;
    g_st.dwSent = 0;
    g_st.dwCompletes = 0;
    g_st.dwPlayed = 0;
    g_st.dwStarved = 0;
    LeaveCriticalSection(&g_csCnt);
    if (g_fConnected && !g_fDead) {
        if (g_fStarted) {
            fOk = TRUE;                     // still running from the last stream
        } else {
            SetMsg(VC_AUDIO_MSG_TYPE_START);
            fOk = g_fStarted = SendCtrl();
        }
    }
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

BYTE *AudsPacketBuffer(void)
{
    return (BYTE *)g_data.data;
}

BOOL AudsWrite(DWORD cb)
{
    BOOL fOk = FALSE;
    DWORD dwNow;

    if (cb == 0 || cb > AUDS_PACKET_BYTES)
        return FALSE;

    EnterCriticalSection(&g_csSend);
    if (!g_fConnected || g_fDead)
        goto done;

    SetMsg(VC_AUDIO_MSG_TYPE_WRITE);
    g_ctrl.msg.u.write.count = cb;
    g_ctrl.msg.u.write.callback = AUDS_COOKIE_MAGIC;
    g_ctrl.msg.u.write.cookie = g_dwGen;
    g_ctrl.msg.u.write.silence = 0;
    g_ctrl.msg.u.write.max_packet = AUDS_PACKET_BYTES;

    // Count it before the data goes out: its COMPLETE can arrive at once
    dwNow = GetTickCount();
    EnterCriticalSection(&g_csCnt);
    g_st.dwWrites++;
    g_st.dwSent += cb;
    if (g_cbInFw == 0)
        g_dwLastProgress = dwNow;           // the stall clock starts now
    g_cbInFw += cb;
    PeriodStart(dwNow);
    g_nPeriodWrites++;
    g_cbPeriodSent += cb;
    LeaveCriticalSection(&g_csCnt);

    if (!SendCtrl())
        goto done;

    g_data.hdr.hService = g_hService;
    g_data.hdr.cbData = cb;
    if (!SendTimed(&g_data, sizeof(g_data.hdr) + cb, AUDS_TYPE_SAMPLES)) {
        SendFailed(AUDS_TYPE_SAMPLES);
        goto done;
    }
    fOk = TRUE;

done:
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

BOOL AudsStop(void)
{
    BOOL fOk = FALSE;

    EnterCriticalSection(&g_csSend);
    DroppedByStop();
    if (g_fConnected && !g_fDead) {
        SetMsg(VC_AUDIO_MSG_TYPE_STOP);
        g_ctrl.msg.u.stop.draining = 0;
        fOk = SendCtrl();
    }
    g_fStarted = FALSE;
    LeaveCriticalSection(&g_csSend);
    return fOk;
}

DWORD AudsQueued(void)
{
    DWORD dw;
    EnterCriticalSection(&g_csCnt);
    dw = g_cbInFw;
    LeaveCriticalSection(&g_csCnt);
    return dw;
}

void AudsGetStats(AUDS_STATS *pStats)
{
    EnterCriticalSection(&g_csCnt);
    *pStats = g_st;
    LeaveCriticalSection(&g_csCnt);
}
