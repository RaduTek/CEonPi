//
// CEonPi BSP: memory test (memtest.exe).
//
//   memtest [MB] [-p passes] [-c chunkMB] [-h seconds]
//
// Reports GlobalMemoryStatus, then commits MB megabytes (default: all the
// available physical memory but 16 MB) in chunks of chunkMB (default 16) with
// VirtualAlloc, and runs the given number of passes (default 2). Each pass
// writes every chunk with a pattern made from the address of each word and
// the pass number, and only then reads everything back. Errors show RAM that
// does not hold data, and also two virtual pages that end up on the same
// physical page (the later write overwrites the earlier one). With -h it keeps
// the memory for that many seconds before freeing it, so a second memtest can
// be started meanwhile (one process cannot reserve much more than 1 GB).
//
// On a 1 GB board the kernel gives the RAM above 512 MB out after the RAM
// below it is used up, so a test of most of the available memory also covers
// the dynamically mapped RAM (OAL init.c, RAM table).
//
// Output goes to the console and the debug log (lines starting with
// "memtest:").
//
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CHUNKS          512
#define DEFAULT_CHUNK_MB    16
#define DEFAULT_PASSES      2
#define RESERVE_MB          16
#define MAX_ERRORS_SHOWN    16

static void Log(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    _vsnwprintf(sz, 255, pszFormat, args);
    va_end(args);
    sz[255] = 0;

    wprintf(L"%s", sz);
    RETAILMSG(1, (L"memtest: %s", sz));
}

static void LogMemoryStatus(LPCWSTR pszWhen)
{
    MEMORYSTATUS ms;

    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);
    Log(L"%s: physical total %u MB, available %u MB; virtual total %u MB, available %u MB; load %u%%\r\n",
        pszWhen, ms.dwTotalPhys >> 20, ms.dwAvailPhys >> 20,
        ms.dwTotalVirtual >> 20, ms.dwAvailVirtual >> 20, ms.dwMemoryLoad);
}

// Pattern for the word at pdw in pass nPass: the address itself, mixed with
// the pass so each pass writes different bits (odd passes invert).
static __inline DWORD Pattern(const DWORD *pdw, int nPass)
{
    DWORD dw = (DWORD)pdw ^ ((DWORD)nPass * 0x9E3779B9);

    return (nPass & 1) ? ~dw : dw;
}

// Megabytes per second for cb bytes in dwMs milliseconds.
static DWORD Rate(ULONGLONG cb, DWORD dwMs)
{
    if (dwMs == 0)
        dwMs = 1;
    return (DWORD)((cb * 1000 / dwMs) >> 20);
}

int wmain(int argc, wchar_t *argv[])
{
    static DWORD *apChunks[MAX_CHUNKS];
    MEMORYSTATUS ms;
    DWORD dwWantMB = 0;
    DWORD dwChunkMB = DEFAULT_CHUNK_MB;
    DWORD cbChunk, cdwChunk;
    DWORD dwHoldSec = 0;
    int nPasses = DEFAULT_PASSES;
    int cChunks = 0;
    int i, nPass;
    DWORD dwErrors = 0;
    DWORD dwAllocError = 0;
    DWORD dwStart, dwMs;
    ULONGLONG cbTotal;

    for (i = 1; i < argc; i++)
    {
        if ((wcscmp(argv[i], L"-p") == 0) && (i + 1 < argc))
            nPasses = _wtoi(argv[++i]);
        else if ((wcscmp(argv[i], L"-c") == 0) && (i + 1 < argc))
            dwChunkMB = (DWORD)_wtoi(argv[++i]);
        else if ((wcscmp(argv[i], L"-h") == 0) && (i + 1 < argc))
            dwHoldSec = (DWORD)_wtoi(argv[++i]);
        else if ((argv[i][0] >= L'0') && (argv[i][0] <= L'9'))
            dwWantMB = (DWORD)_wtoi(argv[i]);
        else
        {
            Log(L"usage: memtest [MB] [-p passes] [-c chunkMB] [-h seconds]\r\n");
            return 1;
        }
    }
    if (nPasses < 1)
        nPasses = 1;
    if ((dwChunkMB < 1) || (dwChunkMB > 256))
        dwChunkMB = DEFAULT_CHUNK_MB;

    LogMemoryStatus(L"before");

    memset(&ms, 0, sizeof(ms));
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatus(&ms);
    if (dwWantMB == 0)
    {
        dwWantMB = ms.dwAvailPhys >> 20;
        dwWantMB = (dwWantMB > RESERVE_MB) ? (dwWantMB - RESERVE_MB) : 0;
    }

    cbChunk = dwChunkMB << 20;
    cdwChunk = cbChunk / sizeof(DWORD);

    // Commit the chunks.
    dwStart = GetTickCount();
    while (((DWORD)cChunks * dwChunkMB < dwWantMB) && (cChunks < MAX_CHUNKS))
    {
        DWORD *p = (DWORD *)VirtualAlloc(NULL, cbChunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p == NULL)
        {
            dwAllocError = GetLastError();
            break;
        }
        apChunks[cChunks++] = p;
    }
    dwMs = GetTickCount() - dwStart;
    cbTotal = (ULONGLONG)cChunks * cbChunk;
    Log(L"committed %u MB in %u chunks of %u MB (%u ms)%s\r\n",
        (DWORD)(cbTotal >> 20), cChunks, dwChunkMB, dwMs,
        ((DWORD)cChunks * dwChunkMB < dwWantMB) ? L", less than asked" : L"");
    if (dwAllocError != 0)
        Log(L"VirtualAlloc stopped with error %u (8 = no memory left, 487/87 = process address space full)\r\n",
            dwAllocError);
    if (cChunks == 0)
        return 2;
    Log(L"chunks from VA %08X to %08X\r\n", (DWORD)apChunks[0], (DWORD)apChunks[cChunks - 1] + cbChunk);
    LogMemoryStatus(L"committed");

    for (nPass = 0; nPass < nPasses; nPass++)
    {
        DWORD dwPassErrors = 0;
        int c;

        // Write everything first...
        dwStart = GetTickCount();
        for (c = 0; c < cChunks; c++)
        {
            DWORD *p = apChunks[c];
            DWORD *pEnd = p + cdwChunk;
            for (; p < pEnd; p++)
                *p = Pattern(p, nPass);
        }
        dwMs = GetTickCount() - dwStart;
        Log(L"pass %d: wrote %u MB in %u ms (%u MB/s)\r\n", nPass + 1, (DWORD)(cbTotal >> 20), dwMs, Rate(cbTotal, dwMs));

        // ...then check it all.
        dwStart = GetTickCount();
        for (c = 0; c < cChunks; c++)
        {
            DWORD *p = apChunks[c];
            DWORD *pEnd = p + cdwChunk;
            for (; p < pEnd; p++)
            {
                DWORD dwWant = Pattern(p, nPass);
                DWORD dwGot = *p;
                if (dwGot != dwWant)
                {
                    if (dwPassErrors < MAX_ERRORS_SHOWN)
                        Log(L"  ERROR at VA %08X: wrote %08X, read %08X (xor %08X)\r\n",
                            (DWORD)p, dwWant, dwGot, dwWant ^ dwGot);
                    dwPassErrors++;
                }
            }
        }
        dwMs = GetTickCount() - dwStart;
        Log(L"pass %d: checked %u MB in %u ms (%u MB/s), %u errors\r\n",
            nPass + 1, (DWORD)(cbTotal >> 20), dwMs, Rate(cbTotal, dwMs), dwPassErrors);
        dwErrors += dwPassErrors;
    }

    if (dwHoldSec != 0)
    {
        Log(L"holding the memory for %u s\r\n", dwHoldSec);
        Sleep(dwHoldSec * 1000);
    }

    for (i = 0; i < cChunks; i++)
        VirtualFree(apChunks[i], 0, MEM_RELEASE);
    LogMemoryStatus(L"after");

    Log(L"%s: %u MB, %d passes, %u errors\r\n", (dwErrors == 0) ? L"PASS" : L"FAIL",
        (DWORD)(cbTotal >> 20), nPasses, dwErrors);
    return (dwErrors == 0) ? 0 : 3;
}
