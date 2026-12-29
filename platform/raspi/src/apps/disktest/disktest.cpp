//
// CEonPi BSP: disk speed test (disktest.exe).
//
//   disktest <folder> [MB]
//
// Measures the speed of the volume that holds the folder (for example
// "\Hard Disk", a USB drive) with one file of its own, ceonpi-disktest.tmp, of
// MB megabytes (default 32): writes and reads in several block sizes, and 4 KB
// reads at random places. Each line shows MB/s (1 MB = 1000000 bytes), calls
// per second, the slowest call and the CPU load of all processors together.
// At the end the file is written with a pattern, read back, checked and
// deleted. The test never touches another file, and it stops if its file
// exists already or if less than twice its size is free.
//
// "unbuffered" passes bypass the file system's cache, so they show the drive
// and its driver; "default" passes are what an ordinary program gets. Each
// pass ends after a few seconds, also when the file is not complete by then.
//
// Exit code: 0 passed, 1 a read, a write or the check failed, 2 not started.
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#define TEST_FILE           L"ceonpi-disktest.tmp"
#define DEFAULT_MB          32
#define MAX_MB              1024
#define BUFFER_SIZE         (1024 * 1024)
#define UNBUFFERED_WRITE    (FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH)

static WCHAR g_szFile[MAX_PATH];
static DWORD *g_pBuffer;            // BUFFER_SIZE bytes
static DWORD g_cbFile;
static DWORD g_dwCpus;
static BOOL g_fFailed;

static ULONGLONG Microseconds(void)
{
    LARGE_INTEGER liFreq, liCount;

    QueryPerformanceFrequency(&liFreq);
    QueryPerformanceCounter(&liCount);
    return (ULONGLONG)liCount.QuadPart * 1000000 / liFreq.QuadPart;
}

// Idle time of all processors together, ms
static DWORD IdleMs(void)
{
    DWORD n, dwIdle, dwSum = 0;

    for (n = 1; n <= g_dwCpus; n++)
    {
        dwIdle = 0;
        CeGetIdleTimeEx(n, &dwIdle);
        dwSum += dwIdle;
    }
    return dwSum;
}

// The word that belongs at this offset of the file
static DWORD Pattern(DWORD dwOffset)
{
    return (dwOffset * 2654435761u) ^ 0x5A17C0DE;
}

static void Fail(LPCWSTR pszWhat, DWORD dwOffset)
{
    wprintf(L"%s: error %u at byte %u\n", pszWhat, GetLastError(), dwOffset);
    g_fFailed = TRUE;
}

// One timed pass over the file in blocks of cbBlock bytes, or cbBlock bytes at
// random places. Ends after dwMaxMs.
static void Pass(LPCWSTR pszName, BOOL fWrite, DWORD dwFlags, DWORD cbBlock,
                 DWORD dwMaxMs, BOOL fRandom)
{
    HANDLE hFile;
    ULONGLONG ullStart, ullCall, ullTime, ullWorst = 0;
    DWORD cbDone = 0, cb, dwCalls = 0, dwIdle, dwMs, dwBusy, dwRandom = 12345;
    BOOL fOk;

    hFile = CreateFile(g_szFile, fWrite ? GENERIC_WRITE : GENERIC_READ, 0, NULL,
                       fWrite ? CREATE_ALWAYS : OPEN_EXISTING, dwFlags, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        Fail(pszName, 0);
        return;
    }

    dwIdle = IdleMs();
    ullStart = Microseconds();
    while (cbDone < g_cbFile &&
           Microseconds() - ullStart < (ULONGLONG)dwMaxMs * 1000)
    {
        if (fRandom)
        {
            dwRandom = dwRandom * 1103515245 + 12345;
            SetFilePointer(hFile, ((dwRandom >> 8) % (g_cbFile / cbBlock)) * cbBlock,
                           NULL, FILE_BEGIN);
        }
        ullCall = Microseconds();
        cb = 0;
        if (fWrite)
            fOk = WriteFile(hFile, g_pBuffer, cbBlock, &cb, NULL);
        else
            fOk = ReadFile(hFile, g_pBuffer, cbBlock, &cb, NULL);
        ullCall = Microseconds() - ullCall;
        if (!fOk || cb != cbBlock)
        {
            Fail(pszName, cbDone);
            break;
        }
        if (ullCall > ullWorst)
            ullWorst = ullCall;
        cbDone += cb;
        dwCalls++;
    }
    if (fWrite && !FlushFileBuffers(hFile))
        Fail(pszName, cbDone);
    ullTime = Microseconds() - ullStart;
    dwIdle = IdleMs() - dwIdle;
    CloseHandle(hFile);

    dwMs = (DWORD)(ullTime / 1000);
    if (dwMs == 0)
        dwMs = 1;
    dwBusy = (DWORD)((ULONGLONG)dwIdle * 100 / (dwMs * g_dwCpus));
    dwBusy = (dwBusy < 100) ? 100 - dwBusy : 0;
    wprintf(L"%-26s %6.2f MB/s %6u calls/s  worst %4u ms  CPU %3u %%  (%u MB, %u ms)\n",
            pszName, (double)cbDone / ((double)dwMs * 1000.0),
            (DWORD)((ULONGLONG)dwCalls * 1000 / dwMs), (DWORD)(ullWorst / 1000),
            dwBusy, cbDone >> 20, dwMs);
    fflush(stdout);
}

// Write the whole file with the pattern, for the read passes and the check
static BOOL WritePattern(void)
{
    HANDLE hFile;
    DWORD dwOffset, i, cb;

    hFile = CreateFile(g_szFile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       UNBUFFERED_WRITE, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        Fail(L"write pattern", 0);
        return FALSE;
    }
    for (dwOffset = 0; dwOffset < g_cbFile; dwOffset += BUFFER_SIZE)
    {
        for (i = 0; i < BUFFER_SIZE / sizeof(DWORD); i++)
            g_pBuffer[i] = Pattern(dwOffset + i * sizeof(DWORD));
        cb = 0;
        if (!WriteFile(hFile, g_pBuffer, BUFFER_SIZE, &cb, NULL) || cb != BUFFER_SIZE)
        {
            Fail(L"write pattern", dwOffset);
            break;
        }
    }
    CloseHandle(hFile);
    return dwOffset >= g_cbFile;
}

static void CheckPattern(void)
{
    HANDLE hFile;
    DWORD dwOffset, i, cb, dwWrong = 0;

    hFile = CreateFile(g_szFile, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                       FILE_FLAG_NO_BUFFERING, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        Fail(L"check", 0);
        return;
    }
    for (dwOffset = 0; dwOffset < g_cbFile; dwOffset += BUFFER_SIZE)
    {
        cb = 0;
        if (!ReadFile(hFile, g_pBuffer, BUFFER_SIZE, &cb, NULL) || cb != BUFFER_SIZE)
        {
            Fail(L"check", dwOffset);
            break;
        }
        for (i = 0; i < BUFFER_SIZE / sizeof(DWORD); i++)
        {
            if (g_pBuffer[i] != Pattern(dwOffset + i * sizeof(DWORD)))
                dwWrong++;
        }
    }
    CloseHandle(hFile);
    wprintf(L"check: %u wrong words in %u MB\n", dwWrong, dwOffset >> 20);
    if (dwWrong != 0)
        g_fFailed = TRUE;
}

int wmain(int argc, WCHAR *argv[])
{
    ULARGE_INTEGER uliFree, uliTotal;
    int nMb = DEFAULT_MB;

    if (argc > 2)
        nMb = _wtoi(argv[2]);
    if (argc < 2 || argc > 3 || nMb < 1 || nMb > MAX_MB)
    {
        wprintf(L"usage: disktest <folder> [MB]   (1 to %d MB, default %d)\n",
                MAX_MB, DEFAULT_MB);
        return 2;
    }
    g_cbFile = (DWORD)nMb << 20;
    g_dwCpus = CeGetTotalProcessors();

    if (!GetDiskFreeSpaceEx(argv[1], &uliFree, &uliTotal, NULL))
    {
        wprintf(L"no volume %s\n", argv[1]);
        return 2;
    }
    wprintf(L"%s: %u of %u MB free, %u CPU(s), %d MB file\n", argv[1],
            (DWORD)(uliFree.QuadPart >> 20), (DWORD)(uliTotal.QuadPart >> 20),
            g_dwCpus, nMb);
    if (uliFree.QuadPart < (ULONGLONG)g_cbFile * 2)
    {
        wprintf(L"not enough free space\n");
        return 2;
    }

    if (_snwprintf(g_szFile, MAX_PATH - 1, L"%s\\%s", argv[1], TEST_FILE) < 0)
        return 2;
    if (GetFileAttributes(g_szFile) != 0xFFFFFFFF)
    {
        wprintf(L"%s exists already\n", g_szFile);
        return 2;
    }
    g_pBuffer = (DWORD *)VirtualAlloc(NULL, BUFFER_SIZE, MEM_COMMIT, PAGE_READWRITE);
    if (g_pBuffer == NULL)
    {
        wprintf(L"out of memory\n");
        return 2;
    }

    Pass(L"write 4 KB, default", TRUE, 0, 4096, 4000, FALSE);
    Pass(L"write 64 KB, default", TRUE, 0, 65536, 6000, FALSE);
    Pass(L"write 64 KB, unbuffered", TRUE, UNBUFFERED_WRITE, 65536, 6000, FALSE);
    Pass(L"write 1 MB, unbuffered", TRUE, UNBUFFERED_WRITE, BUFFER_SIZE, 6000, FALSE);
    if (WritePattern())
    {
        Pass(L"read 4 KB, unbuffered", FALSE, FILE_FLAG_NO_BUFFERING, 4096, 3000, FALSE);
        Pass(L"read 64 KB, unbuffered", FALSE, FILE_FLAG_NO_BUFFERING, 65536, 5000, FALSE);
        Pass(L"read 256 KB, unbuffered", FALSE, FILE_FLAG_NO_BUFFERING, 262144, 5000, FALSE);
        Pass(L"read 1 MB, unbuffered", FALSE, FILE_FLAG_NO_BUFFERING, BUFFER_SIZE, 5000, FALSE);
        Pass(L"read 4 KB, random", FALSE, FILE_FLAG_NO_BUFFERING, 4096, 2000, TRUE);
        Pass(L"read 64 KB, default", FALSE, 0, 65536, 5000, FALSE);
        CheckPattern();
    }
    if (!DeleteFile(g_szFile))
        Fail(L"delete", 0);

    wprintf(L"%s\n", g_fFailed ? L"FAILED" : L"PASSED");
    return g_fFailed ? 1 : 0;
}
