//
// CEonPi BSP: multi-core test (cputest.exe).
//
//   cputest [-t threads] [-s seconds] [-a] [-n rounds]
//
// 1. Processors: CeGetTotalProcessors, and per processor its state and idle
//    time (CeGetIdleTimeEx).
// 2. Throughput: one busy thread for the given time (default 3 s), then
//    "threads" busy threads (default: one per processor, at least 2) for the
//    same time. Reports the work done, the speed-up over one thread, the
//    processors each thread was seen on (GetCurrentProcessorNumber) and the
//    load of each processor (from its idle time). -a pins thread n to
//    processor (n mod count) + 1 (CeSetThreadAffinity).
// 3. Counters: every thread adds 1 to shared counters 200000 times:
//    InterlockedIncrement, a counter under a critical section (both must be
//    exact), and a plain "count++" without a lock (shows lost updates when
//    threads really run at the same time; informational).
// 4. Ping-pong (needs 2 processors; on one it is skipped): two threads pinned
//    to processors 1 and 2 hand a token back and forth "rounds" times
//    (default 100000). Before handing it over, a thread fills a 64-word
//    buffer with the round number; the other checks the buffer when it gets
//    the token. Errors mean a core saw stale data (cache coherency or memory
//    ordering). Reports the time per round trip.
//
// Output goes to the console and the debug log (lines starting with
// "cputest:").
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_THREADS         16
#define MAX_CPUS            8
#define COUNTER_ADDS        200000
#define DEFAULT_ROUNDS      100000
#define PINGPONG_WORDS      64
#define PINGPONG_TIMEOUT_MS 10000

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;

    wprintf(L"%s", sz);
    RETAILMSG(1, (L"cputest: %s", sz));
}

static DWORD g_cCpus = 1;

//------------------------------------------------------------------------------
// Per-processor idle time (ms), to show the load during a test.

static void ReadIdle(DWORD adwIdle[MAX_CPUS])
{
    DWORD n;

    for (n = 0; n < g_cCpus && n < MAX_CPUS; n++)
    {
        adwIdle[n] = 0;
        CeGetIdleTimeEx(n + 1, &adwIdle[n]);
    }
}

static void LogLoad(const DWORD adwBefore[MAX_CPUS], const DWORD adwAfter[MAX_CPUS], DWORD dwMs)
{
    WCHAR sz[128];
    int cch = 0;
    DWORD n;

    if (dwMs == 0)
        dwMs = 1;
    for (n = 0; n < g_cCpus && n < MAX_CPUS; n++)
    {
        DWORD dwIdle = adwAfter[n] - adwBefore[n];
        DWORD dwLoad = (dwIdle >= dwMs) ? 0 : (100 - dwIdle * 100 / dwMs);
        cch += _snwprintf(sz + cch, 127 - cch, L" cpu%u %u%%", n + 1, dwLoad);
        if (cch >= 120)
            break;
    }
    sz[127] = 0;
    Log(L"  load:%s\r\n", sz);
}

//------------------------------------------------------------------------------
// Throughput

typedef struct
{
    HANDLE hThread;
    DWORD dwCpuPin;             // 0 = any processor
    volatile ULONGLONG ullWork; // iterations done
    volatile DWORD dwCpusSeen;  // bit n = seen on processor n + 1
    DWORD dwResult;             // keeps the compiler from dropping the work
} WORKER;

static volatile LONG g_fStop;

static DWORD WINAPI BusyThread(LPVOID pv)
{
    WORKER *pw = (WORKER *)pv;
    DWORD x = 0x12345678 ^ (DWORD)pw;
    DWORD y = 0x9ABCDEF0;
    ULONGLONG ullWork = 0;
    DWORD dwSeen = 0;

    while (!g_fStop)
    {
        int i;
        DWORD dwCpu;

        // A block of integer work: xorshift and multiply-add.
        for (i = 0; i < 4096; i++)
        {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            y = y * 1664525 + x;
        }
        ullWork += 4096;

        dwCpu = GetCurrentProcessorNumber();
        if ((dwCpu >= 1) && (dwCpu <= 32))
            dwSeen |= 1 << (dwCpu - 1);
    }
    pw->ullWork = ullWork;
    pw->dwCpusSeen = dwSeen;
    pw->dwResult = x ^ y;
    return 0;
}

// Runs cThreads busy threads for dwSeconds; returns the total work.
static ULONGLONG RunBusy(int cThreads, DWORD dwSeconds, BOOL fPin)
{
    static WORKER aw[MAX_THREADS];
    DWORD adwIdleBefore[MAX_CPUS], adwIdleAfter[MAX_CPUS];
    ULONGLONG ullTotal = 0;
    DWORD dwStart, dwMs;
    int i;

    memset(aw, 0, sizeof(aw));
    g_fStop = 0;

    for (i = 0; i < cThreads; i++)
    {
        aw[i].dwCpuPin = fPin ? ((DWORD)i % g_cCpus) + 1 : 0;
        aw[i].hThread = CreateThread(NULL, 0, BusyThread, &aw[i], CREATE_SUSPENDED, NULL);
        if (aw[i].hThread == NULL)
        {
            Log(L"CreateThread failed (error %u)\r\n", GetLastError());
            cThreads = i;
            break;
        }
        if (aw[i].dwCpuPin != 0)
            CeSetThreadAffinity(aw[i].hThread, aw[i].dwCpuPin);
    }

    ReadIdle(adwIdleBefore);
    dwStart = GetTickCount();
    for (i = 0; i < cThreads; i++)
        ResumeThread(aw[i].hThread);

    Sleep(dwSeconds * 1000);
    InterlockedExchange((LONG *)&g_fStop, 1);

    for (i = 0; i < cThreads; i++)
    {
        WaitForSingleObject(aw[i].hThread, INFINITE);
        CloseHandle(aw[i].hThread);
    }
    dwMs = GetTickCount() - dwStart;
    ReadIdle(adwIdleAfter);

    for (i = 0; i < cThreads; i++)
    {
        WCHAR szCpus[48];
        int cch = 0;
        DWORD n;

        szCpus[0] = 0;
        for (n = 0; n < 32; n++)
            if ((aw[i].dwCpusSeen & (1 << n)) && (cch < 40))
                cch += _snwprintf(szCpus + cch, 47 - cch, L" %u", n + 1);
        szCpus[47] = 0;

        Log(L"  thread %d%s: %u M iterations, seen on cpu%s\r\n", i + 1,
            aw[i].dwCpuPin ? L" (pinned)" : L"",
            (DWORD)(aw[i].ullWork / 1000000), szCpus);
        ullTotal += aw[i].ullWork;
    }
    LogLoad(adwIdleBefore, adwIdleAfter, dwMs);
    return ullTotal;
}

//------------------------------------------------------------------------------
// Counters

static volatile LONG g_lAtomic;
static volatile LONG g_lLocked;
static volatile LONG g_lPlain;
static CRITICAL_SECTION g_cs;

static DWORD WINAPI CounterThread(LPVOID pv)
{
    int i;

    UNREFERENCED_PARAMETER(pv);
    for (i = 0; i < COUNTER_ADDS; i++)
    {
        InterlockedIncrement((LONG *)&g_lAtomic);

        EnterCriticalSection(&g_cs);
        g_lLocked = g_lLocked + 1;
        LeaveCriticalSection(&g_cs);

        g_lPlain = g_lPlain + 1;
    }
    return 0;
}

static DWORD RunCounters(int cThreads)
{
    HANDLE ah[MAX_THREADS];
    LONG lWant = cThreads * COUNTER_ADDS;
    DWORD dwStart, dwMs, dwErrors = 0;
    int i, c = 0;

    g_lAtomic = g_lLocked = g_lPlain = 0;
    InitializeCriticalSection(&g_cs);

    for (i = 0; i < cThreads; i++)
    {
        ah[c] = CreateThread(NULL, 0, CounterThread, NULL, CREATE_SUSPENDED, NULL);
        if (ah[c] != NULL)
        {
            if (g_cCpus > 1)
                CeSetThreadAffinity(ah[c], ((DWORD)i % g_cCpus) + 1);
            c++;
        }
    }
    lWant = c * COUNTER_ADDS;

    dwStart = GetTickCount();
    for (i = 0; i < c; i++)
        ResumeThread(ah[i]);
    for (i = 0; i < c; i++)
    {
        WaitForSingleObject(ah[i], INFINITE);
        CloseHandle(ah[i]);
    }
    dwMs = GetTickCount() - dwStart;
    DeleteCriticalSection(&g_cs);

    Log(L"  %d threads x %d adds in %u ms\r\n", c, COUNTER_ADDS, dwMs);
    Log(L"  InterlockedIncrement: %d of %d %s\r\n", g_lAtomic, lWant, (g_lAtomic == lWant) ? L"OK" : L"WRONG");
    Log(L"  critical section:     %d of %d %s\r\n", g_lLocked, lWant, (g_lLocked == lWant) ? L"OK" : L"WRONG");
    Log(L"  no lock (info):       %d of %d, %d updates lost\r\n", g_lPlain, lWant, lWant - g_lPlain);
    if (g_lAtomic != lWant)
        dwErrors++;
    if (g_lLocked != lWant)
        dwErrors++;
    return dwErrors;
}

//------------------------------------------------------------------------------
// Ping-pong between processors 1 and 2

static volatile LONG g_lToken;      // round number; the owner is (round & 1)
static volatile DWORD g_adwBuf[PINGPONG_WORDS];
static volatile LONG g_lPingErrors;
static volatile LONG g_fPingTimeout;
static LONG g_lRounds;

static DWORD WINAPI PingPongThread(LPVOID pv)
{
    LONG lSide = (LONG)pv;          // 0 or 1
    LONG lRound;

    for (lRound = lSide; lRound < g_lRounds; lRound += 2)
    {
        DWORD dwSpin = 0;
        DWORD dwStart = GetTickCount();
        int i;

        // Wait for the token (round lRound). Interlocked read = barrier.
        while (InterlockedCompareExchange((LONG *)&g_lToken, 0, 0) != lRound)
        {
            if (g_fPingTimeout)
                return 1;
            if (++dwSpin >= 1000)
            {
                dwSpin = 0;
                if (GetTickCount() - dwStart > PINGPONG_TIMEOUT_MS)
                {
                    InterlockedExchange((LONG *)&g_fPingTimeout, 1);
                    return 1;
                }
            }
        }

        // The other side wrote lRound - 1 into every word before passing
        // the token on.
        if (lRound > 0)
        {
            for (i = 0; i < PINGPONG_WORDS; i++)
            {
                if (g_adwBuf[i] != (DWORD)(lRound - 1))
                {
                    if (InterlockedIncrement((LONG *)&g_lPingErrors) <= 8)
                        RETAILMSG(1, (L"cputest:   round %d word %d: %u, expected %u\r\n",
                            lRound, i, g_adwBuf[i], lRound - 1));
                }
            }
        }

        for (i = 0; i < PINGPONG_WORDS; i++)
            g_adwBuf[i] = (DWORD)lRound;

        // Hand the token over. Interlocked write = barrier after the data.
        InterlockedExchange((LONG *)&g_lToken, lRound + 1);
    }
    return 0;
}

static DWORD RunPingPong(LONG lRounds)
{
    HANDLE ah[2];
    DWORD dwStart, dwMs;
    int i;

    g_lToken = 0;
    g_lPingErrors = 0;
    g_fPingTimeout = 0;
    g_lRounds = lRounds;
    memset((void *)g_adwBuf, 0, sizeof(g_adwBuf));

    for (i = 0; i < 2; i++)
    {
        ah[i] = CreateThread(NULL, 0, PingPongThread, (LPVOID)i, CREATE_SUSPENDED, NULL);
        if (ah[i] == NULL)
        {
            Log(L"CreateThread failed (error %u)\r\n", GetLastError());
            return 1;
        }
        CeSetThreadAffinity(ah[i], (DWORD)i + 1);
    }

    dwStart = GetTickCount();
    ResumeThread(ah[0]);
    ResumeThread(ah[1]);
    WaitForSingleObject(ah[0], INFINITE);
    WaitForSingleObject(ah[1], INFINITE);
    dwMs = GetTickCount() - dwStart;
    CloseHandle(ah[0]);
    CloseHandle(ah[1]);

    if (g_fPingTimeout)
    {
        Log(L"  TIMEOUT at round %d of %d (no token for %d ms)\r\n", g_lToken, lRounds, PINGPONG_TIMEOUT_MS);
        return 1;
    }
    Log(L"  %d rounds in %u ms (%u ns per hand-over), %d buffer errors %s\r\n",
        lRounds, dwMs, (DWORD)((ULONGLONG)dwMs * 1000000 / lRounds), g_lPingErrors,
        (g_lPingErrors == 0) ? L"OK" : L"WRONG");
    return (g_lPingErrors == 0) ? 0 : 1;
}

//------------------------------------------------------------------------------

int wmain(int argc, wchar_t *argv[])
{
    int cThreads = 0;
    DWORD dwSeconds = 3;
    BOOL fPin = FALSE;
    LONG lRounds = DEFAULT_ROUNDS;
    DWORD dwErrors = 0;
    ULONGLONG ullOne, ullMany;
    DWORD n;
    int i;

    for (i = 1; i < argc; i++)
    {
        if ((wcscmp(argv[i], L"-t") == 0) && (i + 1 < argc))
            cThreads = _wtoi(argv[++i]);
        else if ((wcscmp(argv[i], L"-s") == 0) && (i + 1 < argc))
            dwSeconds = (DWORD)_wtoi(argv[++i]);
        else if ((wcscmp(argv[i], L"-n") == 0) && (i + 1 < argc))
            lRounds = _wtoi(argv[++i]);
        else if (wcscmp(argv[i], L"-a") == 0)
            fPin = TRUE;
        else
        {
            Log(L"usage: cputest [-t threads] [-s seconds] [-a] [-n rounds]\r\n");
            return 1;
        }
    }

    // The main thread must get the CPU back from the busy threads.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    g_cCpus = CeGetTotalProcessors();
    if (g_cCpus < 1)
        g_cCpus = 1;
    if (cThreads <= 0)
        cThreads = (g_cCpus < 2) ? 2 : (int)g_cCpus;
    if (cThreads > MAX_THREADS)
        cThreads = MAX_THREADS;
    if (dwSeconds < 1)
        dwSeconds = 1;
    if (lRounds < 2)
        lRounds = 2;

    Log(L"1. processors: %u\r\n", g_cCpus);
    for (n = 1; n <= g_cCpus; n++)
    {
        DWORD dwIdle = 0;
        DWORD dwState = CeGetProcessorState(n);
        CeGetIdleTimeEx(n, &dwIdle);
        Log(L"  cpu%u: %s, idle %u ms\r\n", n,
            (dwState == CE_PROCESSOR_STATE_POWERED_ON) ? L"on" :
            (dwState == CE_PROCESSOR_STATE_POWERED_OFF) ? L"off" :
            (dwState == CE_PROCESSOR_STATE_IN_TRANSITION) ? L"in transition" : L"?",
            dwIdle);
    }

    Log(L"2. throughput, %u s each\r\n", dwSeconds);
    Log(L" one thread:\r\n");
    ullOne = RunBusy(1, dwSeconds, FALSE);
    Log(L" %d threads%s:\r\n", cThreads, fPin ? L", pinned" : L"");
    ullMany = RunBusy(cThreads, dwSeconds, fPin);
    if (ullOne == 0)
        ullOne = 1;
    Log(L"  speed-up %u.%02u (one thread %u M, %d threads %u M)\r\n",
        (DWORD)(ullMany / ullOne), (DWORD)((ullMany * 100 / ullOne) % 100),
        (DWORD)(ullOne / 1000000), cThreads, (DWORD)(ullMany / 1000000));

    Log(L"3. counters\r\n");
    dwErrors += RunCounters(cThreads);

    Log(L"4. ping-pong\r\n");
    if (g_cCpus < 2)
        Log(L"  skipped (one processor)\r\n");
    else
        dwErrors += RunPingPong(lRounds);

    Log(L"%s: %u processors, %u errors\r\n", (dwErrors == 0) ? L"PASS" : L"FAIL", g_cCpus, dwErrors);
    return (dwErrors == 0) ? 0 : 3;
}
