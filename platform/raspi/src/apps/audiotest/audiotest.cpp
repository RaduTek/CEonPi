//
// audiotest.cpp
//
// waveOut test for the audio drivers (pwmaudio.dll analog, vcaudio.dll HDMI).
//
//   audiotest              lists the output devices, plays the built-in
//                          tests (below) on the default device (WAVE_MAPPER),
//                          then shows a summary; each line also goes to the
//                          debug output
//   audiotest -dev N       the same on output device N (0 = first)
//   audiotest <file.wav>   plays the file with PlaySound (default device)
//   audiotest -dev N <file.wav>   plays the file on output device N (waveOut)
//   audiotest -q [-dev N] <file.wav>   without the summary; the exit code is 0
//                          if it was played (used by utils\bench.py)
//
//   audiotest [-q] -default N   makes output device N the default device
//
// Built-in tests (each tone is split over 4 wave headers so the driver has
// to chain them):
//   1. 44100 Hz 16-bit stereo, 440 Hz LEFT only, 1 s
//   2. 44100 Hz 16-bit stereo, 880 Hz RIGHT only, 1 s
//   3. 22050 Hz 16-bit mono, 660 Hz, 1 s
//   4. 11025 Hz 8-bit mono, 330 Hz, 1 s
//   5. 44100 Hz 16-bit stereo, 523 Hz, 1 s with a 0.5 s pause in the middle
//   6. 44100 Hz 16-bit stereo, 440 Hz, 5 s fading from -20 dB to -80 dB
//      (listen for distortion and hiss; compare the driver's Dither modes)
// For each test: the elapsed time (expect the tone length, plus the pause in
// test 5, plus up to ~100 ms of start-up and DMA latency) and the final
// waveOutGetPosition against the bytes written (expect equal).
//
#include <windows.h>
#include <mmsystem.h>
#include <math.h>

#define NUM_HEADERS     4
#define AMPLITUDE       0.4
#define TWO_PI          6.283185307179586

static WCHAR g_szSummary[2048];
static UINT  g_uDevice = WAVE_MAPPER;

static void Report(LPCWSTR pszFormat, ...)
{
    WCHAR sz[256];
    va_list args;

    va_start(args, pszFormat);
    wvsprintf(sz, pszFormat, args);
    va_end(args);

    OutputDebugString(L"AUDIOTEST: ");
    OutputDebugString(sz);
    OutputDebugString(L"\r\n");
    if (wcslen(g_szSummary) + wcslen(sz) + 3 < sizeof(g_szSummary) / sizeof(WCHAR)) {
        wcscat(g_szSummary, sz);
        wcscat(g_szSummary, L"\r\n");
    }
}

// Writes one sample value (-1.0..1.0) at p in the given sample size.
static BYTE *PutSample(BYTE *p, int nBits, double v)
{
    if (nBits == 16) {
        short s = (short)(v * 32767.0);
        p[0] = (BYTE)(s & 0xFF);
        p[1] = (BYTE)((s >> 8) & 0xFF);
        return p + 2;
    }
    p[0] = (BYTE)(128 + (int)(v * 127.0));
    return p + 1;
}

// Plays dwMs of a tone (freqL on the left, freqR on the right; mono uses
// freqL). With dwPauseAtMs != 0 the stream is paused for 500 ms at that
// point. With fFade the level falls exponentially from -20 dB to -80 dB
// (full scale = 0 dB) over the tone, which makes requantisation distortion
// and hiss audible. Returns FALSE if the device fails.
static BOOL PlayTone(LPCWSTR pszName, DWORD nRate, WORD nBits, WORD nChannels,
                     double freqL, double freqR, DWORD dwMs, DWORD dwPauseAtMs,
                     BOOL fFade)
{
    WAVEFORMATEX wfx;
    HWAVEOUT hwo = NULL;
    WAVEHDR whdr[NUM_HEADERS];
    MMTIME mmt;
    BYTE *pData = NULL, *p;
    DWORD dwFrames, dwBytes, dwPart, dwStart, dwElapsed, dwExpect, i;
    MMRESULT mmr;
    BOOL fPaused = FALSE, fOk = FALSE;
    int h;

    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = nChannels;
    wfx.nSamplesPerSec  = nRate;
    wfx.wBitsPerSample  = nBits;
    wfx.nBlockAlign     = (WORD)(nChannels * nBits / 8);
    wfx.nAvgBytesPerSec = nRate * wfx.nBlockAlign;

    dwFrames = nRate * dwMs / 1000;
    dwFrames -= dwFrames % NUM_HEADERS;
    dwBytes  = dwFrames * wfx.nBlockAlign;
    dwPart   = dwBytes / NUM_HEADERS;

    pData = (BYTE *)LocalAlloc(LMEM_FIXED, dwBytes);
    if (!pData) {
        Report(L"%s: out of memory", pszName);
        return FALSE;
    }
    p = pData;
    for (i = 0; i < dwFrames; i++) {
        // -20 dB (0.1) down to -80 dB (0.0001): 0.1 * 0.001^(i / dwFrames)
        double amp = fFade ? 0.1 * pow(0.001, (double)i / dwFrames) : AMPLITUDE;
        double l = (freqL > 0.0) ? amp * sin(TWO_PI * freqL * i / nRate) : 0.0;
        p = PutSample(p, nBits, l);
        if (nChannels == 2) {
            double r = (freqR > 0.0) ? amp * sin(TWO_PI * freqR * i / nRate) : 0.0;
            p = PutSample(p, nBits, r);
        }
    }

    mmr = waveOutOpen(&hwo, g_uDevice, &wfx, 0, 0, CALLBACK_NULL);
    if (mmr != MMSYSERR_NOERROR) {
        Report(L"%s: waveOutOpen failed (%u)", pszName, mmr);
        LocalFree(pData);
        return FALSE;
    }

    memset(whdr, 0, sizeof(whdr));
    for (h = 0; h < NUM_HEADERS; h++) {
        whdr[h].lpData         = (LPSTR)(pData + h * dwPart);
        whdr[h].dwBufferLength = dwPart;
        waveOutPrepareHeader(hwo, &whdr[h], sizeof(WAVEHDR));
    }

    dwStart = GetTickCount();
    for (h = 0; h < NUM_HEADERS; h++)
        waveOutWrite(hwo, &whdr[h], sizeof(WAVEHDR));

    // Wait for the last header, with a generous timeout.
    for (;;) {
        dwElapsed = GetTickCount() - dwStart;
        if (whdr[NUM_HEADERS - 1].dwFlags & WHDR_DONE)
            break;
        if (dwElapsed > 2 * dwMs + 2000) {
            Report(L"%s: TIMEOUT after %u ms", pszName, dwElapsed);
            break;
        }
        if (dwPauseAtMs && !fPaused && dwElapsed >= dwPauseAtMs) {
            waveOutPause(hwo);
            Sleep(500);
            waveOutRestart(hwo);
            fPaused = TRUE;
        }
        Sleep(5);
    }

    mmt.wType = TIME_BYTES;
    mmt.u.cb  = 0;
    waveOutGetPosition(hwo, &mmt, sizeof(mmt));

    dwExpect = dwMs + (dwPauseAtMs ? 500 : 0);
    Report(L"%s: %u ms (expect ~%u), position %u of %u bytes%s", pszName,
           dwElapsed, dwExpect, mmt.u.cb, dwBytes,
           (mmt.u.cb == dwBytes) ? L"" : L"  <-- MISMATCH");
    fOk = TRUE;

    waveOutReset(hwo);
    for (h = 0; h < NUM_HEADERS; h++)
        waveOutUnprepareHeader(hwo, &whdr[h], sizeof(WAVEHDR));
    waveOutClose(hwo);
    LocalFree(pData);
    return fOk;
}

// Plays a PCM file on device g_uDevice, in one wave header.
static BOOL PlayFile(LPCWSTR pszFile)
{
    HANDLE hFile;
    BYTE *pFile = NULL, *p, *pEnd;
    WAVEFORMATEX wfx;
    WAVEHDR whdr;
    HWAVEOUT hwo = NULL;
    DWORD cbFile, cbRead = 0, cb, dwStart, dwMs;
    MMRESULT mmr;
    BOOL fOk = FALSE;

    memset(&wfx, 0, sizeof(wfx));
    memset(&whdr, 0, sizeof(whdr));

    hFile = CreateFile(pszFile, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
        return FALSE;
    cbFile = GetFileSize(hFile, NULL);
    if (cbFile >= 44 && cbFile != 0xFFFFFFFF)
        pFile = (BYTE *)LocalAlloc(LMEM_FIXED, cbFile);
    if (pFile && !ReadFile(hFile, pFile, cbFile, &cbRead, NULL))
        cbRead = 0;
    CloseHandle(hFile);

    if (pFile && cbRead == cbFile && memcmp(pFile, "RIFF", 4) == 0 && memcmp(pFile + 8, "WAVE", 4) == 0) {
        pEnd = pFile + cbFile;
        for (p = pFile + 12; pEnd - p >= 8; p += cb + (cb & 1)) {
            memcpy(&cb, p + 4, sizeof(cb));
            p += 8;
            if (cb > (DWORD)(pEnd - p))
                cb = (DWORD)(pEnd - p);
            if (memcmp(p - 8, "fmt ", 4) == 0 && cb >= sizeof(PCMWAVEFORMAT)) {
                memcpy(&wfx, p, sizeof(PCMWAVEFORMAT));
            } else if (memcmp(p - 8, "data", 4) == 0) {
                memmove(pFile, p, cb);          // word aligned: waveOutWrite may refuse others
                whdr.lpData = (LPSTR)pFile;
                whdr.dwBufferLength = cb;
                break;
            }
        }
    }

    if (whdr.lpData && wfx.wFormatTag == WAVE_FORMAT_PCM && wfx.nAvgBytesPerSec) {
        mmr = waveOutOpen(&hwo, g_uDevice, &wfx, 0, 0, CALLBACK_NULL);
        if (mmr != MMSYSERR_NOERROR) {
            Report(L"waveOutOpen failed (%u)", mmr);
        } else {
            dwMs = (DWORD)((double)whdr.dwBufferLength * 1000 / wfx.nAvgBytesPerSec);
            waveOutPrepareHeader(hwo, &whdr, sizeof(whdr));
            dwStart = GetTickCount();
            if (waveOutWrite(hwo, &whdr, sizeof(whdr)) == MMSYSERR_NOERROR) {
                while (!(whdr.dwFlags & WHDR_DONE) && GetTickCount() - dwStart < dwMs + 3000)
                    Sleep(5);
                fOk = (whdr.dwFlags & WHDR_DONE) ? TRUE : FALSE;
            }
            waveOutReset(hwo);
            waveOutUnprepareHeader(hwo, &whdr, sizeof(whdr));
            waveOutClose(hwo);
        }
    }
    if (pFile)
        LocalFree(pFile);
    return fOk;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
    UINT nDevs, u;
    BOOL fQuiet = FALSE;

    g_szSummary[0] = 0;

    if (lpCmdLine && wcsncmp(lpCmdLine, L"-q ", 3) == 0) {
        fQuiet = TRUE;
        lpCmdLine += 3;
    }

    if (lpCmdLine && wcsncmp(lpCmdLine, L"-default ", 9) == 0) {
        DWORD dwId = 0xFFFFFFFF, dwFlags = 0;
        MMRESULT mmrSet, mmrGet;

        u = (UINT)_wtoi(lpCmdLine + 9);
        mmrSet = waveOutMessage((HWAVEOUT)WAVE_MAPPER, DRVM_MAPPER_PREFERRED_SET, u, 0);
        mmrGet = waveOutMessage((HWAVEOUT)WAVE_MAPPER, DRVM_MAPPER_PREFERRED_GET,
                                (DWORD)&dwId, (DWORD)&dwFlags);
        Report(L"set default device %u: result %u; now %d (result %u)", u, mmrSet, dwId, mmrGet);
        if (!fQuiet)
            MessageBox(NULL, g_szSummary, L"Audio test", MB_OK);
        return (mmrSet == MMSYSERR_NOERROR) ? 0 : 1;
    }

    if (lpCmdLine && wcsncmp(lpCmdLine, L"-dev ", 5) == 0) {
        g_uDevice = (UINT)_wtoi(lpCmdLine + 5);
        lpCmdLine = wcschr(lpCmdLine + 5, L' ');    // a file may follow
        while (lpCmdLine && *lpCmdLine == L' ')
            lpCmdLine++;
    }

    if (lpCmdLine && lpCmdLine[0]) {
        DWORD dwStart = GetTickCount();
        BOOL fOk = (g_uDevice == WAVE_MAPPER) ?
                   PlaySound(lpCmdLine, NULL, SND_FILENAME | SND_SYNC | SND_NODEFAULT) :
                   PlayFile(lpCmdLine);
        Report(L"play %s: %s, %u ms", lpCmdLine, fOk ? L"ok" : L"FAILED",
               GetTickCount() - dwStart);
        if (!fQuiet)
            MessageBox(NULL, g_szSummary, L"Audio test", MB_OK);
        return fOk ? 0 : 1;
    }

    nDevs = waveOutGetNumDevs();
    Report(L"%u output device(s)", nDevs);
    for (u = 0; u < nDevs; u++) {
        WAVEOUTCAPS caps;
        if (waveOutGetDevCaps(u, &caps, sizeof(caps)) == MMSYSERR_NOERROR)
            Report(L"  device %u: %s", u, caps.szPname);
    }
    if (g_uDevice == WAVE_MAPPER)
        Report(L"playing on the default device");
    else
        Report(L"playing on device %u", g_uDevice);
    PlayTone(L"1: 44.1k 16-bit stereo, 440 Hz LEFT",  44100, 16, 2, 440.0, 0.0,   1000, 0, FALSE);
    PlayTone(L"2: 44.1k 16-bit stereo, 880 Hz RIGHT", 44100, 16, 2, 0.0,   880.0, 1000, 0, FALSE);
    PlayTone(L"3: 22.05k 16-bit mono, 660 Hz",        22050, 16, 1, 660.0, 0.0,   1000, 0, FALSE);
    PlayTone(L"4: 11.025k 8-bit mono, 330 Hz",        11025,  8, 1, 330.0, 0.0,   1000, 0, FALSE);
    PlayTone(L"5: 44.1k stereo 523 Hz, paused 0.5 s", 44100, 16, 2, 523.0, 523.0, 1000, 500, FALSE);
    PlayTone(L"6: 44.1k stereo 440 Hz, fade -20 to -80 dB", 44100, 16, 2, 440.0, 440.0, 5000, 0, TRUE);

    MessageBox(NULL, g_szSummary, L"Audio test", MB_OK);
    return 0;
}
