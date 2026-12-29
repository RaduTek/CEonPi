//
// CEonPi BSP: serial port test (sertest.exe).
//
//   sertest [COMn:] [baud] [-r]       echo: sends a banner, then echoes every
//                                     byte it receives; Ctrl+C from the
//                                     terminal ends it. -r: RTS handshake.
//   sertest [COMn:] [baud] -l [-r]    loopback (wire TX to RX): sends 64 KB,
//                                     checks what comes back, reports errors
//                                     and throughput.
//
// Defaults: COM1:, 115200 8N1. Output goes to the console and the debug log
// (lines starting with "sertest:").
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOOP_BYTES      (64 * 1024)
#define LOOP_CHUNK      1024
#define LOOP_IDLE_MS    2000
#define ECHO_STATS_MS   5000

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;

    wprintf(L"%s", sz);
    RETAILMSG(1, (L"sertest: %s", sz));
}

static void LogCommErrors(HANDLE hPort)
{
    DWORD dwErrors = 0;
    COMSTAT cs;

    if (ClearCommError(hPort, &dwErrors, &cs) && (dwErrors != 0))
        Log(L"comm errors 0x%X:%s%s%s%s%s\r\n", dwErrors,
            (dwErrors & CE_OVERRUN) ? L" overrun" : L"",
            (dwErrors & CE_RXOVER) ? L" rx-buffer-overflow" : L"",
            (dwErrors & CE_FRAME) ? L" framing" : L"",
            (dwErrors & CE_RXPARITY) ? L" parity" : L"",
            (dwErrors & CE_BREAK) ? L" break" : L"");
}

static HANDLE OpenPort(LPCWSTR pszPort, DWORD dwBaud, BOOL fRts)
{
    HANDLE hPort;
    DCB dcb;
    COMMTIMEOUTS to;

    hPort = CreateFile(pszPort, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (hPort == INVALID_HANDLE_VALUE)
    {
        Log(L"cannot open %s (error %d)\r\n", pszPort, GetLastError());
        return INVALID_HANDLE_VALUE;
    }

    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(hPort, &dcb);
    dcb.BaudRate = dwBaud;
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fNull = FALSE;
    dcb.fRtsControl = fRts ? RTS_CONTROL_HANDSHAKE : RTS_CONTROL_ENABLE;
    dcb.fAbortOnError = FALSE;
    if (!SetCommState(hPort, &dcb))
    {
        Log(L"SetCommState(%d baud) failed (error %d)\r\n", dwBaud, GetLastError());
        CloseHandle(hPort);
        return INVALID_HANDLE_VALUE;
    }

    // ReadFile returns as soon as anything arrived, or after 100 ms.
    to.ReadIntervalTimeout = MAXDWORD;
    to.ReadTotalTimeoutMultiplier = MAXDWORD;
    to.ReadTotalTimeoutConstant = 100;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 5000;
    SetCommTimeouts(hPort, &to);

    SetupComm(hPort, 4096, 4096);
    PurgeComm(hPort, PURGE_RXCLEAR | PURGE_TXCLEAR);
    return hPort;
}

static BOOL WriteAll(HANDLE hPort, const BYTE *pb, DWORD cb)
{
    DWORD dwDone;

    while (cb != 0)
    {
        if (!WriteFile(hPort, pb, cb, &dwDone, NULL) || (dwDone == 0))
            return FALSE;
        pb += dwDone;
        cb -= dwDone;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// Echo
//
static void RunEcho(HANDLE hPort, LPCWSTR pszPort, DWORD dwBaud)
{
    char szBanner[128], szPort[16];
    BYTE ab[256];
    DWORD dwRead, i, dwTotal = 0, dwLastStats, dwStart;
    BOOL fStop = FALSE;

    if (WideCharToMultiByte(CP_ACP, 0, pszPort, -1, szPort, sizeof(szPort), NULL, NULL) == 0)
        strcpy(szPort, "COM");
    _snprintf(szBanner, sizeof(szBanner) - 1,
              "\r\nCEonPi sertest: %s at %u baud. Type to echo, Ctrl+C ends.\r\n", szPort, dwBaud);
    szBanner[sizeof(szBanner) - 1] = 0;
    WriteAll(hPort, (const BYTE *)szBanner, strlen(szBanner));
    Log(L"echo on %s at %d baud; Ctrl+C from the terminal ends it\r\n", pszPort, dwBaud);

    dwStart = dwLastStats = GetTickCount();
    while (!fStop)
    {
        if (!ReadFile(hPort, ab, sizeof(ab), &dwRead, NULL))
        {
            Log(L"ReadFile failed (error %d)\r\n", GetLastError());
            break;
        }
        for (i = 0; i < dwRead; i++)
        {
            if (ab[i] == 0x03)
            {
                dwRead = i;
                fStop = TRUE;
                break;
            }
        }
        if (dwRead != 0)
        {
            WriteAll(hPort, ab, dwRead);
            dwTotal += dwRead;
        }
        if (GetTickCount() - dwLastStats >= ECHO_STATS_MS)
        {
            dwLastStats = GetTickCount();
            Log(L"%u bytes echoed in %u s\r\n", dwTotal, (dwLastStats - dwStart) / 1000);
            LogCommErrors(hPort);
        }
    }
    LogCommErrors(hPort);
    Log(L"echo done, %u bytes\r\n", dwTotal);
}

//------------------------------------------------------------------------------
// Loopback
//
typedef struct {
    HANDLE hPort;
    const BYTE *pb;
    BOOL fOk;
} WRITER_ARGS;

static DWORD WINAPI WriterThread(LPVOID pv)
{
    WRITER_ARGS *pArgs = (WRITER_ARGS *)pv;
    DWORD dwOff;

    pArgs->fOk = TRUE;
    for (dwOff = 0; dwOff < LOOP_BYTES; dwOff += LOOP_CHUNK)
    {
        if (!WriteAll(pArgs->hPort, pArgs->pb + dwOff, LOOP_CHUNK))
        {
            pArgs->fOk = FALSE;
            break;
        }
    }
    return 0;
}

static void RunLoopback(HANDLE hPort, LPCWSTR pszPort, DWORD dwBaud)
{
    BYTE *pbOut, *pbIn;
    BYTE ab[512];
    DWORD i, dwRead, dwGot = 0, dwBad = 0, dwFirstBad = MAXDWORD;
    DWORD dwStart, dwLastData, dwMs;
    WRITER_ARGS wa;
    HANDLE hThread;

    pbOut = (BYTE *)LocalAlloc(LMEM_FIXED, LOOP_BYTES);
    pbIn = (BYTE *)LocalAlloc(LMEM_FIXED, LOOP_BYTES);
    if ((pbOut == NULL) || (pbIn == NULL))
    {
        Log(L"out of memory\r\n");
        goto Done;
    }
    for (i = 0; i < LOOP_BYTES; i++)
        pbOut[i] = (BYTE)(i * 7 + (i >> 8));

    Log(L"loopback on %s at %d baud: %d bytes (TX must be wired to RX)\r\n",
        pszPort, dwBaud, LOOP_BYTES);

    wa.hPort = hPort;
    wa.pb = pbOut;
    wa.fOk = FALSE;
    dwStart = dwLastData = GetTickCount();
    hThread = CreateThread(NULL, 0, WriterThread, &wa, 0, NULL);
    if (hThread == NULL)
    {
        Log(L"CreateThread failed\r\n");
        goto Done;
    }

    while ((dwGot < LOOP_BYTES) && (GetTickCount() - dwLastData < LOOP_IDLE_MS))
    {
        if (!ReadFile(hPort, ab, sizeof(ab), &dwRead, NULL))
            break;
        if (dwRead == 0)
            continue;
        dwLastData = GetTickCount();
        if (dwRead > LOOP_BYTES - dwGot)
            dwRead = LOOP_BYTES - dwGot;
        memcpy(pbIn + dwGot, ab, dwRead);
        dwGot += dwRead;
    }
    dwMs = dwLastData - dwStart;

    WaitForSingleObject(hThread, 10000);
    CloseHandle(hThread);

    for (i = 0; i < dwGot; i++)
    {
        if (pbIn[i] != pbOut[i])
        {
            if (dwFirstBad == MAXDWORD)
                dwFirstBad = i;
            dwBad++;
        }
    }

    Log(L"sent %d (%s), received %u in %u ms, %u mismatched bytes\r\n",
        LOOP_BYTES, wa.fOk ? L"ok" : L"write failed", dwGot, dwMs, dwBad);
    if (dwFirstBad != MAXDWORD)
        Log(L"first mismatch at byte %u (lost bytes shift everything after them)\r\n", dwFirstBad);
    if (dwMs != 0)
        Log(L"throughput %u bytes/s (line maximum %u bytes/s)\r\n",
            (DWORD)((ULONGLONG)dwGot * 1000 / dwMs), dwBaud / 10);
    LogCommErrors(hPort);
    Log(L"loopback %s\r\n", ((dwGot == LOOP_BYTES) && (dwBad == 0) && wa.fOk) ? L"PASSED" : L"FAILED");

Done:
    if (pbOut != NULL)
        LocalFree(pbOut);
    if (pbIn != NULL)
        LocalFree(pbIn);
}

int wmain(int argc, wchar_t *argv[])
{
    LPCWSTR pszPort = L"COM1:";
    DWORD dwBaud = 115200;
    BOOL fLoop = FALSE, fRts = FALSE;
    HANDLE hPort;
    int i;

    for (i = 1; i < argc; i++)
    {
        if (_wcsicmp(argv[i], L"-l") == 0)
            fLoop = TRUE;
        else if (_wcsicmp(argv[i], L"-r") == 0)
            fRts = TRUE;
        else if ((argv[i][0] >= L'0') && (argv[i][0] <= L'9'))
            dwBaud = wcstoul(argv[i], NULL, 10);
        else if (_wcsnicmp(argv[i], L"COM", 3) == 0)
            pszPort = argv[i];
        else
        {
            Log(L"usage: sertest [COMn:] [baud] [-l] [-r]\r\n");
            return 1;
        }
    }

    hPort = OpenPort(pszPort, dwBaud, fRts);
    if (hPort == INVALID_HANDLE_VALUE)
        return 1;

    if (fLoop)
        RunLoopback(hPort, pszPort, dwBaud);
    else
        RunEcho(hPort, pszPort, dwBaud);

    CloseHandle(hPort);
    return 0;
}
