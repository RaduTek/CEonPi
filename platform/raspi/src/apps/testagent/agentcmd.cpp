//
// agentcmd.cpp - the test agent's commands that act on the system: programs,
// files, screenshots, keys and mouse. Protocol: testagent.cpp.
//

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pkfuncs.h>
#include "testagent.h"

#define DATA_TIMEOUT_MS     10000   // longest pause in the data of "put"
#define BLOCK_SIZE          16384
#define KILL_WAIT_MS        3000
#define MAX_RUN_S           86400
#define MAX_CHORD           4       // keys held down together
#define KEY_PAUSE_MS        10

static LONG g_lRunCount;            // makes the output file names unique

// ---------------------------------------------------------------------------
// Helpers
//
static void SendError(SOCKET s, const char *pszWhat, DWORD dwErr)
{
    char sz[128];

    sprintf(sz, "ERR %s (error %u)\r\n", pszWhat, dwErr);
    SendText(s, sz);
}

// The PC sends UTF-8
static BOOL ToWide(const char *psz, WCHAR *pwsz, int cchMax)
{
    return MultiByteToWideChar(CP_UTF8, 0, psz, -1, pwsz, cchMax) > 0;
}

// Sends the first cb bytes of an open file. The PC knows the size already, so
// after an error only closing the connection tells it.
static BOOL SendFile(SOCKET s, HANDLE hFile, DWORD cb, BYTE *pbBlock)
{
    DWORD cbRead;

    while (cb > 0)
    {
        if (!ReadFile(hFile, pbBlock, min(cb, BLOCK_SIZE), &cbRead, NULL) || (cbRead == 0))
            return FALSE;
        if (!SendData(s, pbBlock, cbRead))
            return FALSE;
        cb -= cbRead;
    }
    return TRUE;
}

// TRUE if the PC closed the connection (Ctrl+C there)
static BOOL ClientGone(SOCKET s)
{
    fd_set fds;
    struct timeval tv = { 0, 0 };
    char ch;

    FD_ZERO(&fds);
    FD_SET(s, &fds);
    if (select(0, &fds, NULL, NULL, &tv) <= 0)
        return FALSE;
    return recv(s, &ch, 1, MSG_PEEK) <= 0;
}

// Splits "program arguments" or "\"program\" arguments"
static WCHAR *SplitCommand(WCHAR *pwsz, WCHAR **ppwszArgs)
{
    WCHAR chEnd = L' ';
    WCHAR *pwszExe;

    if (*pwsz == L'"')
    {
        chEnd = L'"';
        pwsz++;
    }
    pwszExe = pwsz;
    while (*pwsz && (*pwsz != chEnd))
        pwsz++;
    if (*pwsz)
        *pwsz++ = 0;
    while (*pwsz == L' ')
        pwsz++;
    *ppwszArgs = pwsz;
    return pwszExe;
}

// Starts a program. With output paths, its stdout and stderr go to these
// files: a new process inherits the paths of its creator, so they are set
// only around CreateProcess, one start at a time. NULL clears a path (the
// kernel refuses an empty one) and setting it creates the file.
static BOOL StartProgram(const char *pszCommand, const WCHAR *pwszOut, const WCHAR *pwszErr,
                         PROCESS_INFORMATION *ppi)
{
    WCHAR wsz[LINE_MAX_CHARS];
    WCHAR *pwszExe, *pwszArgs;
    BOOL fOk = TRUE;
    DWORD dwErr;

    if (!ToWide(pszCommand, wsz, LINE_MAX_CHARS))
        return FALSE;
    pwszExe = SplitCommand(wsz, &pwszArgs);

    EnterCriticalSection(&g_csAgent);
    if (pwszOut)
    {
        fOk = SetStdioPathW(1, pwszOut) && SetStdioPathW(2, pwszErr);
    }
    if (fOk)
        fOk = CreateProcess(pwszExe, pwszArgs, NULL, NULL, FALSE, 0, NULL, NULL, NULL, ppi);
    dwErr = GetLastError();
    if (pwszOut)
    {
        SetStdioPathW(1, NULL);
        SetStdioPathW(2, NULL);
    }
    LeaveCriticalSection(&g_csAgent);
    SetLastError(dwErr);
    return fOk;
}

// ---------------------------------------------------------------------------
// run <seconds> <program> [arguments]
// OK exit=<code> timeout=<0|1> ms=<time> out=<bytes> err=<bytes>, then both
//
// The program is ended when its time is up or the PC closes the connection.
// A program that never writes and a console program that reads its input (that
// opens a console window) work too.
//
static void CmdRun(SOCKET s, char *pszArgs)
{
    WCHAR awszPath[2][MAX_PATH];
    WCHAR wszTemp[MAX_PATH];
    HANDLE ahFile[2];
    DWORD acb[2];
    char szReply[128];
    PROCESS_INFORMATION pi;
    DWORD dwSeconds, dwStart, dwMs, dwExit = 0;
    BOOL fTimeout = FALSE, fGone = FALSE;
    BYTE *pbBlock;
    LONG lRun;
    int i;

    dwSeconds = strtoul(pszArgs, &pszArgs, 10);
    if ((dwSeconds == 0) || (dwSeconds > MAX_RUN_S) || (*pszArgs++ != ' ') || (*pszArgs == 0))
    {
        SendText(s, "ERR run <seconds> <program> [arguments]\r\n");
        return;
    }

    i = GetTempPath(MAX_PATH - 32, wszTemp);
    if ((i == 0) || (i >= MAX_PATH - 32))
        wcscpy(wszTemp, L"\\");
    lRun = InterlockedIncrement(&g_lRunCount);
    for (i = 0; i < 2; i++)
    {
        wsprintf(awszPath[i], L"%stestagent%d%s.txt", wszTemp, lRun, i ? L"err" : L"out");
        DeleteFile(awszPath[i]);
    }

    dwStart = GetTickCount();
    if (!StartProgram(pszArgs, awszPath[0], awszPath[1], &pi))
    {
        SendError(s, "cannot start the program", GetLastError());
        DeleteFile(awszPath[0]);
        DeleteFile(awszPath[1]);
        return;
    }
    RETAILMSG(1, (TEXT("testagent: run %S\r\n"), pszArgs));

    while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT)
    {
        fTimeout = (GetTickCount() - dwStart) >= dwSeconds * 1000;
        fGone = !fTimeout && ClientGone(s);
        if (fTimeout || fGone)
        {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, KILL_WAIT_MS);
            break;
        }
    }
    dwMs = GetTickCount() - dwStart;
    GetExitCodeProcess(pi.hProcess, &dwExit);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    RETAILMSG(1, (TEXT("testagent: run ended, exit code %d%s\r\n"), dwExit,
        fTimeout ? TEXT(", timeout") : fGone ? TEXT(", PC gone") : TEXT("")));

    for (i = 0; i < 2; i++)
    {
        acb[i] = 0;
        ahFile[i] = CreateFile(awszPath[i], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
        if (ahFile[i] != INVALID_HANDLE_VALUE)
        {
            acb[i] = GetFileSize(ahFile[i], NULL);
            if (acb[i] == 0xFFFFFFFF)
                acb[i] = 0;
        }
    }

    pbBlock = (BYTE *)malloc(BLOCK_SIZE);
    if (pbBlock == NULL)
        SendText(s, "ERR out of memory\r\n");
    else if (!fGone)
    {
        sprintf(szReply, "OK exit=%d timeout=%d ms=%u out=%u err=%u\r\n",
                (int)dwExit, fTimeout ? 1 : 0, dwMs, acb[0], acb[1]);
        SendText(s, szReply);
        if (SendFile(s, ahFile[0], acb[0], pbBlock))
            SendFile(s, ahFile[1], acb[1], pbBlock);
    }
    free(pbBlock);

    for (i = 0; i < 2; i++)
    {
        if (ahFile[i] != INVALID_HANDLE_VALUE)
            CloseHandle(ahFile[i]);
        DeleteFile(awszPath[i]);
    }
}

// ---------------------------------------------------------------------------
// start <program> [arguments]: does not wait
//
static void CmdStart(SOCKET s, char *pszArgs)
{
    PROCESS_INFORMATION pi;
    char szReply[64];

    if (!StartProgram(pszArgs, NULL, NULL, &pi))
    {
        SendError(s, "cannot start the program", GetLastError());
        return;
    }
    RETAILMSG(1, (TEXT("testagent: start %S\r\n"), pszArgs));
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    sprintf(szReply, "OK pid=%08X\r\n", pi.dwProcessId);
    SendText(s, szReply);
}

// ---------------------------------------------------------------------------
// get <path>:  OK size=<bytes>, then the file
//
static void CmdGet(SOCKET s, char *pszPath)
{
    WCHAR wszPath[MAX_PATH];
    HANDLE hFile;
    DWORD cb;
    BYTE *pbBlock;
    char szReply[64];

    if (!ToWide(pszPath, wszPath, MAX_PATH))
    {
        SendText(s, "ERR bad path\r\n");
        return;
    }
    hFile = CreateFile(wszPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        SendError(s, "cannot open the file", GetLastError());
        return;
    }
    cb = GetFileSize(hFile, NULL);
    pbBlock = (BYTE *)malloc(BLOCK_SIZE);
    if ((cb == 0xFFFFFFFF) || (pbBlock == NULL))
        SendText(s, "ERR cannot read the file\r\n");
    else
    {
        sprintf(szReply, "OK size=%u\r\n", cb);
        SendText(s, szReply);
        SendFile(s, hFile, cb, pbBlock);
    }
    free(pbBlock);
    CloseHandle(hFile);
}

// ---------------------------------------------------------------------------
// put <size> <path>:  OK send, then the PC sends the file, then OK <size>
//
// Written under another name first, so that an old file survives a transfer
// that fails.
//
static void CmdPut(SOCKET s, char *pszArgs)
{
    WCHAR wszPath[MAX_PATH], wszNew[MAX_PATH];
    HANDLE hFile;
    DWORD cbTotal, cbLeft, cbWritten, dwErr = 0;
    BOOL fComplete = TRUE;
    BYTE *pbBlock;
    char szReply[64];
    int n;

    cbTotal = strtoul(pszArgs, &pszArgs, 10);
    if ((*pszArgs++ != ' ') || (*pszArgs == 0) || !ToWide(pszArgs, wszPath, MAX_PATH - 8))
    {
        SendText(s, "ERR put <size> <path>\r\n");
        return;
    }
    wsprintf(wszNew, L"%s.new", wszPath);
    pbBlock = (BYTE *)malloc(BLOCK_SIZE);
    if (pbBlock == NULL)
    {
        SendText(s, "ERR out of memory\r\n");
        return;
    }
    hFile = CreateFile(wszNew, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        SendError(s, "cannot create the file", GetLastError());
        free(pbBlock);
        return;
    }

    SendText(s, "OK send\r\n");
    for (cbLeft = cbTotal; cbLeft > 0; cbLeft -= n)
    {
        n = RecvData(s, pbBlock, min(cbLeft, BLOCK_SIZE), DATA_TIMEOUT_MS);
        if (n <= 0)
        {
            fComplete = FALSE;
            break;
        }
        // After a write error the rest is still read, so that the PC gets
        // the message instead of a reset connection
        if ((dwErr == 0) && (!WriteFile(hFile, pbBlock, n, &cbWritten, NULL) ||
                             (cbWritten != (DWORD)n)))
        {
            dwErr = GetLastError();
            if (dwErr == 0)
                dwErr = ERROR_DISK_FULL;
        }
    }
    CloseHandle(hFile);
    free(pbBlock);

    if (fComplete && (dwErr == 0))
    {
        if (!DeleteFile(wszPath))
        {
            // Read before the next call, which sets it to 0 if it works
            dwErr = GetLastError();             // in use or read only
            if (GetFileAttributes(wszPath) == 0xFFFFFFFF)
                dwErr = 0;                      // there was no old file
        }
        if ((dwErr == 0) && !MoveFile(wszNew, wszPath))
            dwErr = GetLastError();
    }
    if (!fComplete || (dwErr != 0))
    {
        DeleteFile(wszNew);
        if (fComplete)
            SendError(s, "cannot write the file", dwErr);
        else
            SendText(s, "ERR the file did not arrive completely\r\n");
        return;
    }
    sprintf(szReply, "OK %u\r\n", cbTotal);
    SendText(s, szReply);
}

// ---------------------------------------------------------------------------
// screenshot:  OK width=<w> height=<h> size=<bytes>, then the pixels: 24 bits
// (blue, green, red), rows padded to 4 bytes, bottom row first
//
// What GDI sees: no video overlay planes and no hardware cursor.
//
static void CmdScreenshot(SOCKET s)
{
    int cx = GetSystemMetrics(SM_CXSCREEN);
    int cy = GetSystemMetrics(SM_CYSCREEN);
    DWORD cb = ((cx * 3 + 3) & ~3) * cy;
    HDC hdcScreen, hdcMem = NULL;
    HBITMAP hbm = NULL;
    HGDIOBJ hOld;
    BITMAPINFO bmi;
    void *pvBits = NULL;
    BOOL fOk = FALSE;
    char szReply[64];

    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = cx;
    bmi.bmiHeader.biHeight = cy;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 24;
    bmi.bmiHeader.biCompression = BI_RGB;

    hdcScreen = GetDC(NULL);
    if (hdcScreen)
        hdcMem = CreateCompatibleDC(hdcScreen);
    if (hdcMem)
        hbm = CreateDIBSection(hdcScreen, &bmi, DIB_RGB_COLORS, &pvBits, NULL, 0);
    if (hbm)
    {
        hOld = SelectObject(hdcMem, hbm);
        fOk = BitBlt(hdcMem, 0, 0, cx, cy, hdcScreen, 0, 0, SRCCOPY);
        SelectObject(hdcMem, hOld);
    }
    if (fOk)
    {
        sprintf(szReply, "OK width=%d height=%d size=%u\r\n", cx, cy, cb);
        SendText(s, szReply);
        SendData(s, pvBits, cb);
    }
    else
        SendError(s, "cannot copy the screen", GetLastError());

    if (hbm)
        DeleteObject(hbm);
    if (hdcMem)
        DeleteDC(hdcMem);
    if (hdcScreen)
        ReleaseDC(NULL, hdcScreen);
}

// ---------------------------------------------------------------------------
// keys <chord> ...: a chord is one or more virtual key codes in hex, joined
// by '+' ("11+1B" = Ctrl+Esc). All are checked before the first is sent.
//
static BOOL PlayKeys(const char *psz, BOOL fSend)
{
    BYTE abKey[MAX_CHORD];
    char *pszEnd;
    DWORD dwKey;
    int n, i;

    while (*psz)
    {
        for (n = 0; ; psz++)
        {
            dwKey = strtoul(psz, &pszEnd, 16);
            if ((pszEnd == psz) || (dwKey == 0) || (dwKey > 0xFE) || (n == MAX_CHORD))
                return FALSE;
            abKey[n++] = (BYTE)dwKey;
            psz = pszEnd;
            if (*psz != '+')
                break;
        }
        if (*psz == ' ')
            psz++;
        else if (*psz)
            return FALSE;
        if (fSend)
        {
            for (i = 0; i < n; i++)
                keybd_event(abKey[i], 0, 0, 0);
            for (i = n - 1; i >= 0; i--)
                keybd_event(abKey[i], 0, KEYEVENTF_KEYUP, 0);
            Sleep(KEY_PAUSE_MS);
        }
    }
    return TRUE;
}

static void CmdKeys(SOCKET s, char *pszArgs)
{
    if ((*pszArgs == 0) || !PlayKeys(pszArgs, FALSE))
    {
        SendText(s, "ERR keys <hex>[+<hex>] ...\r\n");
        return;
    }
    PlayKeys(pszArgs, TRUE);
    SendText(s, "OK\r\n");
}

// ---------------------------------------------------------------------------
// mouse <move|click|double|right|down|up> <x> <y>, in pixels
//
static void CmdMouse(SOCKET s, char *pszArgs)
{
    static const struct { const char *pszName; DWORD adwFlags[4]; } aAction[] =
    {
        { "move",   { 0 } },
        { "click",  { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP } },
        { "double", { MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP,
                      MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP } },
        { "right",  { MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP } },
        { "down",   { MOUSEEVENTF_LEFTDOWN } },
        { "up",     { MOUSEEVENTF_LEFTUP } },
    };
    int cx = GetSystemMetrics(SM_CXSCREEN);
    int cy = GetSystemMetrics(SM_CYSCREEN);
    char szAction[16];
    int x, y, i, n;

    n = sscanf(pszArgs, "%15s %d %d", szAction, &x, &y);
    for (i = 0; i < sizeof(aAction) / sizeof(aAction[0]); i++)
    {
        if ((n == 3) && (strcmp(szAction, aAction[i].pszName) == 0))
            break;
    }
    if (i == sizeof(aAction) / sizeof(aAction[0]))
    {
        SendText(s, "ERR mouse <move|click|double|right|down|up> <x> <y>\r\n");
        return;
    }
    if ((x < 0) || (y < 0) || (x >= cx) || (y >= cy))
    {
        SendText(s, "ERR outside the screen\r\n");
        return;
    }

    // 0 to 65535 across the screen; the middle of the pixel
    mouse_event(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE,
                (x * 65536 + 32768) / cx, (y * 65536 + 32768) / cy, 0, 0);
    for (n = 0; (n < 4) && aAction[i].adwFlags[n]; n++)
    {
        Sleep(KEY_PAUSE_MS);
        mouse_event(aAction[i].adwFlags[n], 0, 0, 0, 0);
    }
    SendText(s, "OK\r\n");
}

// ---------------------------------------------------------------------------
// RunCommand: FALSE if it is none of these commands
//
BOOL RunCommand(SOCKET s, char *pszCmd)
{
    static char szNone[] = "";
    char *pszArgs = strchr(pszCmd, ' ');

    if (pszArgs)
        *pszArgs++ = 0;
    else
        pszArgs = szNone;

    if (strcmp(pszCmd, "run") == 0)
        CmdRun(s, pszArgs);
    else if (strcmp(pszCmd, "start") == 0)
        CmdStart(s, pszArgs);
    else if (strcmp(pszCmd, "get") == 0)
        CmdGet(s, pszArgs);
    else if (strcmp(pszCmd, "put") == 0)
        CmdPut(s, pszArgs);
    else if (strcmp(pszCmd, "screenshot") == 0)
        CmdScreenshot(s);
    else if (strcmp(pszCmd, "keys") == 0)
        CmdKeys(s, pszArgs);
    else if (strcmp(pszCmd, "mouse") == 0)
        CmdMouse(s, pszArgs);
    else
        return FALSE;
    return TRUE;
}
