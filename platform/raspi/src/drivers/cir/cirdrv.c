//
// cirdrv.c - cir.dll stream driver (prefix CIR), consumer IR receiver, CEonPi
//
// A demodulating IR receiver module (TSOP38238 / VS1838B type, 3.3 V supply,
// output active low) on a GPIO. The OAL timestamps every edge in its ISR and
// keeps the edges in a ring (src\oal\oallib\cir.c, IOCTL_HAL_MY_CIR); this
// driver's IST reads them and builds frames: the mark/space durations between
// two spaces longer than FrameGapMs. Frames are logged (LogFrames) and queued
// for applications (IOCTL_CIR_GET_FRAME, src\sharedinc\cirapi.h; test app
// src\apps\irtest). Each frame is decoded first (cirdecode.c: RC6 mode 0 /
// mode 6A incl. MCE remotes, NEC); buttons of Windows Media Center remotes
// become key presses (cirkeys.c, built-in key map).
//
// Registry (Drivers\BuiltIn\CIR):
//   Pin           GPIO of the receiver output (default 18, header pin 12).
//                 Bank 0 only (0..31); the OAL refuses 16 (LED), 14/15
//                 (UART0) when UART0 is KITL or COM1, and 17 (UART0 RTS)
//                 then too if the image has BSP_UART_RTS=1.
//   SysIntr       SYSINTR_CIR (23): GPIO bank 0 interrupt, wired in the OAL
//   FrameGapMs    a space at least this long ends a frame (default 10; the
//                 longest space inside an NEC or RC6 frame is 4.5 ms)
//   Priority256   IST priority (default 140). Not timing critical: the edges
//                 are timestamped in the OAL ISR; the ring holds 512 edges.
//   LogFrames     0 = nothing, 1 = one line per frame, plus the durations of
//                 frames that were not decoded (at least 4 durations: not
//                 noise), 2 = the durations of every frame (KITL costs
//                 ~30 ms per line); 1 and 2 also log every key down / up
//   MceKeymap     1 (default) = Media Center remote buttons send keys, 0 = off
//   KeyUpMs       a held key goes up this long after the last frame
//                 (default 250; MCE remotes repeat every ~105 ms)
//   RepeatDelayMs auto-repeat starts this long after the press (default 500)
//
#include <windows.h>
#include <nkintr.h>
#include <devload.h>
#include <pkfuncs.h>
#include <bsp_cfg.h>
#include <image_cfg.h>
#include <cirapi.h>
#include "cirdecode.h"
#include "cirkeys.h"

#define REG_PIN                 L"Pin"
#define REG_SYSINTR             L"SysIntr"
#define REG_FRAME_GAP           L"FrameGapMs"
#define REG_PRIORITY            L"Priority256"
#define REG_LOG_FRAMES          L"LogFrames"
#define REG_MCE_KEYMAP          L"MceKeymap"
#define REG_KEY_UP              L"KeyUpMs"
#define REG_REPEAT_DELAY        L"RepeatDelayMs"

#define DEFAULT_PIN             18
#define DEFAULT_FRAME_GAP_MS    10
#define DEFAULT_PRIORITY        140
#define DEFAULT_LOG_FRAMES      1
#define DEFAULT_MCE_KEYMAP      1
#define DEFAULT_KEY_UP_MS       250
#define DEFAULT_REPEAT_DELAY_MS 500

#define READ_EDGES              64          // edges per IOCTL_HAL_MY_CIR READ
#define STUCK_LOW_US            200000      // a mark this long: pin stuck low
#define GAP_UNKNOWN             0xFFFFFFFF
#define GAP_MAX_US              10000000    // longer gaps are reported unknown
#define WAIT_SLICE_MS           50          // GET_FRAME re-checks the queue

#define DURATIONS_PER_LINE      12

#define CIR_SIG                 0x31524943  // 'CIR1'

typedef struct {
    DWORD dwSig;
} CIR_DEVICE;

static CIR_DEVICE g_dev;

static struct {
    // Configuration
    DWORD dwPin;
    DWORD dwSysIntr;
    DWORD dwGapUs;
    DWORD dwLog;
    int nPriority;

    HANDLE hIntrEvent;
    HANDLE hFrameEvent;         // manual reset, pulsed for every new frame
    HANDLE hIst;
    volatile BOOL fStop;
    BOOL fIntrInit;
    BOOL fCapture;
    BOOL fReadFailed;

    // Frame queue (CIR_FRAME_QUEUE frames, frame s at aQueue[s % size])
    CRITICAL_SECTION cs;
    DWORD dwNextSeq;            // sequence number of the next frame (1..)
    CIR_FRAME aQueue[CIR_FRAME_QUEUE];

    // Frame being built (IST only)
    CIR_FRAME cur;
    BOOL fInFrame;
    DWORD dwLastTime;           // time of the last edge taken
    DWORD dwLastLevel;          // pin level after it
    BOOL fPrevEnd;
    DWORD dwPrevEnd;            // time the previous frame ended (last edge)
    DWORD dwOverruns;           // last OAL overrun count seen
} g;

static DWORD RegReadDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwType, dwValue, cb = sizeof(dwValue);

    if (hKey == NULL) return dwDefault;
    if (RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &cb) !=
        ERROR_SUCCESS || dwType != REG_DWORD) {
        return dwDefault;
    }
    return dwValue;
}

// ---------------------------------------------------------------------------
// Frame building (IST)
//
static void LogFrame(const CIR_FRAME *pf)
{
    WCHAR szLine[DURATIONS_PER_LINE * 13 + 8];     // " +4294967295" each
    WCHAR szGap[16];
    DWORD i, n;
    int pos;

    if (g.dwLog == 0) return;
    if (pf->dwGapUs == GAP_UNKNOWN)
        wsprintf(szGap, L"long");
    else
        wsprintf(szGap, L"%u us", pf->dwGapUs);

    if (pf->dwProtocol != CIR_PROTO_NONE) {
        RETAILMSG(1, (L"cir: frame %u: %s 0x%08X addr 0x%X cmd 0x%02X%s%s, gap %s\r\n",
            pf->dwSeq, CirProtocolName(pf->dwProtocol), pf->dwScancode,
            pf->dwAddress, pf->dwCommand,
            (pf->dwFlags & CIR_FLAG_TOGGLE) ? L" toggle" : L"",
            (pf->dwFlags & CIR_FLAG_REPEAT) ? L" repeat" : L"", szGap));
        if (g.dwLog < 2) return;
    } else {
        RETAILMSG(1, (L"cir: frame %u: not decoded, %u durations, gap %s, glitches %u, "
            L"truncated %u\r\n", pf->dwSeq, pf->nDurations, szGap, pf->dwGlitches,
            pf->dwTruncated));
        if (g.dwLog < 2 && pf->nDurations < 4) return;
    }

    // Marks with +, spaces with -; the first duration is a mark
    for (i = 0; i < pf->nDurations; i += DURATIONS_PER_LINE) {
        pos = 0;
        for (n = i; n < pf->nDurations && n < i + DURATIONS_PER_LINE; n++) {
            pos += wsprintf(szLine + pos, L" %c%u", (n & 1) ? L'-' : L'+',
                pf->adwDurUs[n]);
        }
        RETAILMSG(1, (L"cir: %s\r\n", szLine));
    }
}

static void StartFrame(DWORD dwTime)
{
    DWORD dwGap;

    memset(&g.cur, 0, sizeof(g.cur) - sizeof(g.cur.adwDurUs));
    dwGap = dwTime - g.dwPrevEnd;
    g.cur.dwGapUs = (g.fPrevEnd && dwGap < GAP_MAX_US) ? dwGap : GAP_UNKNOWN;
    g.fInFrame = TRUE;
    g.dwLastTime = dwTime;
    g.dwLastLevel = 0;
}

static void EndFrame(void)
{
    g.fInFrame = FALSE;
    g.fPrevEnd = TRUE;
    g.dwPrevEnd = g.dwLastTime;
    g.cur.dwTick = GetTickCount();
    g.cur.dwOverruns = g.dwOverruns;
    CirDecode(&g.cur);

    EnterCriticalSection(&g.cs);
    g.cur.dwSeq = g.dwNextSeq++;
    memcpy(&g.aQueue[g.cur.dwSeq % CIR_FRAME_QUEUE], &g.cur,
        sizeof(CIR_FRAME) - sizeof(DWORD) * (CIR_MAX_DURATIONS - g.cur.nDurations));
    LeaveCriticalSection(&g.cs);
    PulseEvent(g.hFrameEvent);

    LogFrame(&g.cur);
    CirKeysFrame(&g.cur);
}

static void ProcessEdge(DWORD dwTime, DWORD dwLevel)
{
    DWORD d;

    if (g.fInFrame) {
        d = dwTime - g.dwLastTime;
        if (g.dwLastLevel == 1 && d >= g.dwGapUs) {
            // A long space: the frame ended at the last edge
            EndFrame();
        } else {
            if (dwLevel == g.dwLastLevel) {
                // Two edges with the same level: one was lost (or a glitch
                // shorter than the interrupt latency). Keep the interval
                // running.
                g.cur.dwGlitches++;
                return;
            }
            if (g.cur.nDurations < CIR_MAX_DURATIONS)
                g.cur.adwDurUs[g.cur.nDurations++] = d;
            else
                g.cur.dwTruncated++;
            g.dwLastTime = dwTime;
            g.dwLastLevel = dwLevel;
            return;
        }
    }

    // Idle: a frame starts with a falling edge (IR carrier on). A rising
    // edge here ends a mark whose start we did not see; ignore it.
    if (dwLevel == 0) StartFrame(dwTime);
}

static void CheckFrameEnd(DWORD dwNow)
{
    DWORD d;

    if (!g.fInFrame) return;
    d = dwNow - g.dwLastTime;
    if (g.dwLastLevel == 1) {
        if (d >= g.dwGapUs) EndFrame();
    } else if (d >= STUCK_LOW_US) {
        RETAILMSG(1, (L"cir: GPIO %u low for more than %u ms (receiver wired? "
            L"frame dropped)\r\n", g.dwPin, STUCK_LOW_US / 1000));
        g.fInFrame = FALSE;
    }
}

static DWORD WINAPI CirIst(LPVOID pv)
{
    DWORD adwBuf[(RASPI_CIR_EDGES_HDR / sizeof(DWORD)) + READ_EDGES * 2];
    RASPI_CIR_EDGES *pEdges = (RASPI_CIR_EDGES *)adwBuf;
    RASPI_CIR_REQ req;
    DWORD dwWait, dwKeyWait, dwResult, cb, i;

    (void)pv;
    req.dwCommand = RASPI_CIR_READ;
    req.dwPin = 0;

    while (!g.fStop) {
        // While a frame is open, wake up when its end gap has passed; while
        // a key is down, when it must go up
        dwWait = g.fInFrame ? (g.dwGapUs / 1000 + 2) : INFINITE;
        dwKeyWait = CirKeysPoll();
        if (dwKeyWait < dwWait) dwWait = dwKeyWait;
        dwResult = WaitForSingleObject(g.hIntrEvent, dwWait);
        if (g.fStop) break;
        if (dwResult == WAIT_OBJECT_0) InterruptDone(g.dwSysIntr);

        do {
            cb = 0;
            if (!KernelIoControl(IOCTL_HAL_MY_CIR, &req, sizeof(req), pEdges,
                sizeof(adwBuf), &cb)) {
                if (!g.fReadFailed) {
                    RETAILMSG(1, (L"cir: IOCTL_HAL_MY_CIR read failed (%u); OAL "
                        L"without cir.c?\r\n", GetLastError()));
                    g.fReadFailed = TRUE;
                }
                pEdges->nEdges = 0;
                Sleep(1000);
                break;
            }
            for (i = 0; i < pEdges->nEdges; i++)
                ProcessEdge(pEdges->aEdges[i].dwTime, pEdges->aEdges[i].dwLevel);
        } while (pEdges->nEdges == READ_EDGES);

        if (g.fReadFailed) continue;
        if (pEdges->dwOverruns != g.dwOverruns) {
            RETAILMSG(1, (L"cir: %u edges lost (OAL ring full)\r\n",
                pEdges->dwOverruns - g.dwOverruns));
            g.dwOverruns = pEdges->dwOverruns;
        }
        CheckFrameEnd(pEdges->dwNow);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// IOCTL_CIR_GET_FRAME
//
static BOOL GetFrame(const CIR_GET_FRAME_IN *pIn, CIR_FRAME *pOut, DWORD *pcbOut)
{
    DWORD dwStart = GetTickCount(), dwWant, dwLatest, dwOldest, dwElapsed, dwSlice;
    BOOL fFound;

    EnterCriticalSection(&g.cs);
    dwWant = pIn->dwLastSeq ? pIn->dwLastSeq + 1 : g.dwNextSeq;
    LeaveCriticalSection(&g.cs);

    for (;;) {
        EnterCriticalSection(&g.cs);
        dwLatest = g.dwNextSeq - 1;
        dwOldest = (dwLatest >= CIR_FRAME_QUEUE) ? dwLatest - CIR_FRAME_QUEUE + 1 : 1;
        if (dwWant < dwOldest) dwWant = dwOldest;
        fFound = (dwWant <= dwLatest);
        if (fFound) {
            __try {
                memcpy(pOut, &g.aQueue[dwWant % CIR_FRAME_QUEUE], sizeof(CIR_FRAME));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                LeaveCriticalSection(&g.cs);
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
        }
        LeaveCriticalSection(&g.cs);
        if (fFound) {
            if (pcbOut != NULL) *pcbOut = sizeof(CIR_FRAME);
            return TRUE;
        }

        dwElapsed = GetTickCount() - dwStart;
        if (g.fStop || dwElapsed >= pIn->dwTimeoutMs) {
            SetLastError(ERROR_TIMEOUT);
            return FALSE;
        }
        // PulseEvent can fall between the check and the wait: re-check often
        dwSlice = pIn->dwTimeoutMs - dwElapsed;
        if (dwSlice > WAIT_SLICE_MS) dwSlice = WAIT_SLICE_MS;
        WaitForSingleObject(g.hFrameEvent, dwSlice);
    }
}

// ---------------------------------------------------------------------------
// Stream interface
//
static void Cleanup(void)
{
    RASPI_CIR_REQ req;

    g.fStop = TRUE;
    if (g.fCapture) {
        req.dwCommand = RASPI_CIR_STOP;
        req.dwPin = g.dwPin;
        KernelIoControl(IOCTL_HAL_MY_CIR, &req, sizeof(req), NULL, 0, NULL);
        g.fCapture = FALSE;
    }
    if (g.hIst != NULL) {
        SetEvent(g.hIntrEvent);
        WaitForSingleObject(g.hIst, 2000);
        CloseHandle(g.hIst);
        g.hIst = NULL;
    }
    CirKeysReleaseAll();
    if (g.fIntrInit) {
        InterruptDisable(g.dwSysIntr);
        g.fIntrInit = FALSE;
    }
    if (g.hIntrEvent != NULL) CloseHandle(g.hIntrEvent);
    if (g.hFrameEvent != NULL) {
        PulseEvent(g.hFrameEvent);
        CloseHandle(g.hFrameEvent);
    }
    g.hIntrEvent = NULL;
    g.hFrameEvent = NULL;
    DeleteCriticalSection(&g.cs);
    g_dev.dwSig = 0;
}

DWORD CIR_Init(LPCTSTR pContext, LPCVOID lpvBusContext)
{
    RASPI_CIR_REQ req;
    HKEY hKey;
    DWORD dwMce, dwKeyUpMs, dwRepeatDelayMs;

    (void)lpvBusContext;

    if (g_dev.dwSig == CIR_SIG) {
        RETAILMSG(1, (L"cir: only one instance is supported\r\n"));
        return 0;
    }
    memset(&g, 0, sizeof(g));

    hKey = OpenDeviceKey(pContext);
    g.dwPin = RegReadDword(hKey, REG_PIN, DEFAULT_PIN);
    g.dwSysIntr = RegReadDword(hKey, REG_SYSINTR, SYSINTR_CIR);
    g.dwGapUs = RegReadDword(hKey, REG_FRAME_GAP, DEFAULT_FRAME_GAP_MS) * 1000;
    g.nPriority = (int)RegReadDword(hKey, REG_PRIORITY, DEFAULT_PRIORITY);
    g.dwLog = RegReadDword(hKey, REG_LOG_FRAMES, DEFAULT_LOG_FRAMES);
    dwMce = RegReadDword(hKey, REG_MCE_KEYMAP, DEFAULT_MCE_KEYMAP);
    dwKeyUpMs = RegReadDword(hKey, REG_KEY_UP, DEFAULT_KEY_UP_MS);
    dwRepeatDelayMs = RegReadDword(hKey, REG_REPEAT_DELAY, DEFAULT_REPEAT_DELAY_MS);
    if (hKey != NULL) RegCloseKey(hKey);
    if (g.dwGapUs < 5000) g.dwGapUs = 5000;
    if (dwKeyUpMs < 50) dwKeyUpMs = 50;
    CirKeysInit(dwMce != 0, dwKeyUpMs, dwRepeatDelayMs, g.dwLog);

    InitializeCriticalSection(&g.cs);
    g.dwNextSeq = 1;
    g_dev.dwSig = CIR_SIG;

    g.hIntrEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    g.hFrameEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (g.hIntrEvent == NULL || g.hFrameEvent == NULL) {
        RETAILMSG(1, (L"cir: CreateEvent failed\r\n"));
        goto fail;
    }

    if (!InterruptInitialize(g.dwSysIntr, g.hIntrEvent, NULL, 0)) {
        RETAILMSG(1, (L"cir: InterruptInitialize(%u) failed (%u)\r\n", g.dwSysIntr,
            GetLastError()));
        goto fail;
    }
    g.fIntrInit = TRUE;

    g.hIst = CreateThread(NULL, 0, CirIst, NULL, CREATE_SUSPENDED, NULL);
    if (g.hIst == NULL) {
        RETAILMSG(1, (L"cir: CreateThread failed (%u)\r\n", GetLastError()));
        goto fail;
    }
    CeSetThreadPriority(g.hIst, g.nPriority);
    ResumeThread(g.hIst);

    // Edge capture on: the OAL sets the pin up and starts timestamping
    req.dwCommand = RASPI_CIR_START;
    req.dwPin = g.dwPin;
    if (!KernelIoControl(IOCTL_HAL_MY_CIR, &req, sizeof(req), NULL, 0, NULL)) {
        RETAILMSG(1, (L"cir: cannot start capture on GPIO %u (%u); OAL without "
            L"cir.c, or pin refused\r\n", g.dwPin, GetLastError()));
        goto fail;
    }
    g.fCapture = TRUE;

    RETAILMSG(1, (L"cir: receiver on GPIO %u, SysIntr %u, frame gap %u ms, IST "
        L"priority %d, log %u\r\n", g.dwPin, g.dwSysIntr, g.dwGapUs / 1000,
        g.nPriority, g.dwLog));
    RETAILMSG(1, (L"cir: MCE key map %s, key up %u ms, repeat delay %u ms\r\n",
        dwMce ? L"on" : L"off", dwKeyUpMs, dwRepeatDelayMs));
    return (DWORD)&g_dev;

fail:
    Cleanup();
    return 0;
}

BOOL CIR_Deinit(DWORD hDeviceContext)
{
    CIR_DEVICE *pDev = (CIR_DEVICE *)hDeviceContext;

    if (pDev != &g_dev || g_dev.dwSig != CIR_SIG) return FALSE;
    Cleanup();
    return TRUE;
}

DWORD CIR_Open(DWORD hDeviceContext, DWORD AccessCode, DWORD ShareMode)
{
    CIR_DEVICE *pDev = (CIR_DEVICE *)hDeviceContext;

    (void)AccessCode;
    (void)ShareMode;
    if (pDev != &g_dev || g_dev.dwSig != CIR_SIG) {
        SetLastError(ERROR_NOT_READY);
        return 0;
    }
    return (DWORD)&g_dev;
}

BOOL CIR_Close(DWORD hOpenContext)
{
    (void)hOpenContext;
    return TRUE;
}

BOOL CIR_IOControl(DWORD hOpenContext, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
    PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut)
{
    CIR_GET_FRAME_IN in;

    if ((CIR_DEVICE *)hOpenContext != &g_dev || g_dev.dwSig != CIR_SIG) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    switch (dwCode) {
    case IOCTL_CIR_GET_FRAME:
        if (pBufIn == NULL || dwLenIn < sizeof(in) || pBufOut == NULL ||
            dwLenOut < sizeof(CIR_FRAME)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        __try {
            memcpy(&in, pBufIn, sizeof(in));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        return GetFrame(&in, (CIR_FRAME *)pBufOut, pdwActualOut);
    }

    SetLastError(ERROR_NOT_SUPPORTED);
    return FALSE;
}

BOOL WINAPI DllMain(HANDLE hInstDll, DWORD dwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (dwReason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls((HMODULE)hInstDll);
    return TRUE;
}
