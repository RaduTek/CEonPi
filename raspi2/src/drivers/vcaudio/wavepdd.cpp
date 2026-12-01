//
// wavepdd.cpp
//
// PDD for the Microsoft wave MDD (wavemdd.lib, linked from the public tree)
// playing through the VideoCore firmware's audio service 'AUDS' (auds.cpp),
// on HDMI or the 3.5 mm jack (see Output below). See docs\vcaudio.md.
//
// Output (registry Destination): 1 = always the jack, 2 = always HDMI,
// 0 = auto (default): at every waveOutOpen the driver asks the firmware's TV
// service (tvsv.cpp) whether the display runs in HDMI mode; then HDMI, else
// (DVI mode, unplugged, off) the jack. The firmware's own "auto" destination
// plays nowhere, so it is never sent. Destination is re-read from the
// registry at every open (the control panel applet vcaudiocpl.cpl writes
// it), so a changed setting or display takes effect at the next sound (the
// mixer opens the device per sound).
//
// Playback: one output stream at a time (the MDD keeps a single stream
// state); no input device. Accepted: PCM, 8 or 16 bit, mono or stereo,
// 8000..48000 Hz; the firmware gets 16-bit samples at the stream's rate and
// channel count (8-bit is widened, the volume is applied in software). In
// practice CE 7's software mixer opens the device at 44100 Hz 16-bit stereo
// and closes it after every sound.
//
// Structure: the same as pwmaudio's, with a clock thread in place of the DMA
// interrupt. The software mixer expects a device that behaves like DMA
// hardware: buffers come back on a steady interrupt, at the pace of
// playback, never inside its own waveOutWrite. The first versions of this
// driver returned buffers at once and woke the MDD from inside WPDM_START,
// and the mixer locked up ("runaway preroll loop", then "WaitForBuffer
// failed" for ever).
//
//   clock thread    every ClockMs (5 ms) while a stream plays: sends the
//                   ring's data to the firmware (AudsWrite, may block in
//                   vchiq, so never under the MDD's lock), then raises the
//                   software SysIntr. It is the only thing that wakes the
//                   MDD's IST.
//   MDD IST         PDD_AudioGetInterruptType -> AUDIO_STATE_OUT_PLAYING ->
//                   WPDM_CONTINUE: copies (converts) the queued headers into
//                   the ring; a header is finished when it has been copied
//                   and goes back on the next tick.
//   window          the ring plus what the firmware holds (AudsQueued, from
//                   its COMPLETE reports: the "DMA read position") may not
//                   exceed QueueMs of audio. That paces the mixer at the
//                   speed of playback, like pwmaudio's ~93 ms DMA ring.
//
// The firmware stays started between streams (only pause/reset STOP it), so
// the HDMI audio link keeps running and the end of a sound plays out after
// its close.
//
// With TestTone=1 (registry) the driver plays a bring-up tone at load:
// 0.5 s of 440 Hz LEFT, then 0.5 s of 880 Hz RIGHT.
//
#include <windows.h>
#include <types.h>
#include <nkintr.h>
#include <devload.h>
#include <math.h>
#include <wavedbg.h>
#include <waveddsi.h>
#include <bsp_cfg.h>
#include <vcaudiodefs.h>
#include "auds.h"
#include "tvsv.h"

#define REG_SYSINTR         L"SysIntr"
#define REG_DEST            L"Destination"
#define REG_QUEUE_MS        L"QueueMs"
#define REG_CLOCK_MS        L"ClockMs"
#define REG_TEST_TONE       L"TestTone"
#define REG_VERBOSE         L"Verbose"
#define REG_PRIORITY        L"Priority256"  // also read by the MDD for its IST

#define DEFAULT_DEST        VC_AUDIO_DEST_AUTO  // ours (TV service), not the firmware's
#define DEFAULT_QUEUE_MS    120
#define DEFAULT_CLOCK_MS    5               // pwmaudio's DMA interrupt: ~5.8 ms
#define DEFAULT_PRIORITY    110             // as pwmaudio: above Ethernet, below USB

#define OUT_BITS            16              // sample size sent to the firmware
#define RING_BYTES          65536           // power of two; holds the window
#define RING_MASK           (RING_BYTES - 1)
#define CLOSE_WAIT_MS       200             // close: ring to firmware, at most

// The MDD's interrupt thread waits on this SYSINTR (waveddsi.h).
DWORD gIntrAudio = SYSINTR_VCAUDIO;

// Lock order: g_csFeed -> g_cs -> (auds.cpp). The MDD calls in with its own
// lock held, then takes g_csFeed (stop, close) or g_cs. The clock thread
// never takes the MDD's lock and sends to the firmware without g_cs.
static CRITICAL_SECTION g_csFeed;           // clock thread's take-and-send step
static CRITICAL_SECTION g_cs;               // g_out, the ring
static BOOL             g_fInit;
static ULONG            g_ulVolume = 0xFFFFFFFF;   // low word left, high word right
static DWORD            g_dwDest = DEFAULT_DEST;
static HKEY             g_hDevKey;          // the driver's registry key (Destination)
static DWORD            g_dwQueueMs = DEFAULT_QUEUE_MS;
static DWORD            g_dwClockMs = DEFAULT_CLOCK_MS;
static BOOL             g_fVerbose;

static HANDLE           g_hClockThread;
static HANDLE           g_hClockEvent;      // auto-reset: a stream started / exit
static volatile BOOL    g_fClockExit;

static BYTE             g_ring[RING_BYTES];

// Output stream state (g_cs)
static struct {
    BOOL  fOpen;                            // a stream is open (one at a time)
    BOOL  fPlaying;                         // started; the clock runs
    BOOL  fDraining;                        // the MDD has no more data
    BOOL  fDiscard;                         // AUDS failed: finish headers unplayed
    DWORD dwRate;
    WORD  wChannels;
    WORD  wBits;
    WORD  wBlockAlign;                      // bytes per source frame
    DWORD dwOutFrame;                       // bytes per frame sent (16-bit)
    DWORD dwWindow;                         // bytes allowed in the ring + firmware
    DWORD dwWrite;                          // ring position: next byte copied in
    DWORD dwSend;                           // ring position: next byte to send
    DWORD dwFaults;                         // app buffer access faults
    DWORD dwSendErrors;
    DWORD dwRoute;                          // firmware output for this stream (HDMI / jack)
    DWORD dwTicks;                          // MDD wakes in this stream
} g_out;

// ---------------------------------------------------------------------------
// Registry
// ---------------------------------------------------------------------------
static DWORD RegReadDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwValue, dwType, dwSize = sizeof(dwValue);
    if (hKey && RegQueryValueEx(hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue,
                                &dwSize) == ERROR_SUCCESS &&
        dwType == REG_DWORD)
        return dwValue;
    return dwDefault;
}

// ---------------------------------------------------------------------------
// Copying into the ring (the MDD's IST and WPDM_START)
// ---------------------------------------------------------------------------

// 0..0xFFFF volume word to a 0..0x10000 gain (0xFFFF is unity).
static __inline int VolumeGain(WORD w)
{
    return (int)w + (w >> 15);
}

// Bytes the ring and the firmware may hold: QueueMs of audio, whole frames,
// at least two packets, at most what the ring holds next to a packet.
static DWORD WindowBytes(DWORD dwRate, DWORD dwOutFrame)
{
    DWORD cb = dwRate * dwOutFrame / 1000 * g_dwQueueMs;
    if (cb < 2 * AUDS_PACKET_BYTES)
        cb = 2 * AUDS_PACKET_BYTES;
    if (cb > RING_BYTES - AUDS_PACKET_BYTES)
        cb = RING_BYTES - AUDS_PACKET_BYTES;
    return cb - cb % dwOutFrame;
}

// The firmware output for the next stream. Destination 0 (auto): HDMI if the
// TV service says the display runs in HDMI mode, else the jack (DVI mode,
// composite, unplugged, off); if the TV service does not answer, the last
// choice (initially HDMI). Logged when the choice changes.
static DWORD ResolveDest(void)
{
    static DWORD s_dwRoute = VC_AUDIO_DEST_HDMI;
    static DWORD s_dwLastState = 0xFFFFFFFF;
    DWORD dwState, dwRoute, dwDest;

    // Destination is read again at every open, so a change (for example from
    // the control panel applet, vcaudiocpl.cpl) applies from the next sound
    dwDest = RegReadDword(g_hDevKey, REG_DEST, g_dwDest);
    if (dwDest > VC_AUDIO_DEST_HDMI)
        dwDest = DEFAULT_DEST;
    if (dwDest != g_dwDest) {
        RETAILMSG(1, (L"VCAUD: Destination changed to %u (%s)\r\n", dwDest,
                      (dwDest == VC_AUDIO_DEST_AUTO) ? L"auto" :
                      (dwDest == VC_AUDIO_DEST_HDMI) ? L"HDMI" : L"analog jack"));
        g_dwDest = dwDest;
        s_dwLastState = 0xFFFFFFFF;         // log the auto choice again
    }

    if (g_dwDest != VC_AUDIO_DEST_AUTO)
        return g_dwDest;
    if (!TvsvGetState(&dwState))
        return s_dwRoute;
    dwRoute = (dwState & TVSV_HDMI_HDMI) ? VC_AUDIO_DEST_HDMI : VC_AUDIO_DEST_HEADPHONES;
    if (dwRoute != s_dwRoute || s_dwLastState == 0xFFFFFFFF)
        RETAILMSG(1, (L"VCAUD: display state 0x%x (%s): audio to %s\r\n", dwState,
                      (dwState & TVSV_HDMI_HDMI) ? L"HDMI mode" :
                      (dwState & TVSV_HDMI_DVI) ? L"DVI mode" :
                      (dwState & TVSV_SDTV_PAL) ? L"composite, PAL" :
                      (dwState & TVSV_SDTV_NTSC) ? L"composite, NTSC" :
                      (dwState & TVSV_HDMI_UNPLUGGED) ? L"unplugged" :
                      (dwState & TVSV_HDMI_ATTACHED) ? L"attached, off" : L"other",
                      (dwRoute == VC_AUDIO_DEST_HDMI) ? L"HDMI" : L"the analog jack"));
    s_dwLastState = dwState;
    s_dwRoute = dwRoute;
    return dwRoute;
}

// Converts nFrames source frames at pSrc to 16-bit frames at pOut.
static void ConvertFrames(const BYTE *pSrc, short *pOut, UINT nFrames)
{
    int gainL = VolumeGain(LOWORD(g_ulVolume));
    int gainR = VolumeGain(HIWORD(g_ulVolume));
    UINT i;

    if (g_out.wChannels == 1)
        gainL = (gainL + gainR) / 2;

    for (i = 0; i < nFrames; i++) {
        int l, r;
        if (g_out.wBits == 16) {
            // Byte reads: the application buffer need not be 2-byte aligned.
            l = (short)(pSrc[0] | (pSrc[1] << 8));
            r = (g_out.wChannels == 2) ? (short)(pSrc[2] | (pSrc[3] << 8)) : 0;
        } else {
            l = ((int)pSrc[0] - 128) << 8;
            r = (g_out.wChannels == 2) ? (((int)pSrc[1] - 128) << 8) : 0;
        }
        pSrc += g_out.wBlockAlign;

        *pOut++ = (short)((l * gainL) >> 16);
        if (g_out.wChannels == 2)
            *pOut++ = (short)((r * gainR) >> 16);
    }
}

// Copies queued headers into the ring while the window allows (g_cs held).
// A header is finished (dwBytesRecorded = dwBufferLength) once copied; the
// MDD returns it on the next tick. Nothing is sent or raised here.
static void Pump(PWAVEHDR pwh)
{
    for (;;) {
        DWORD dwInFlight, dwFrames, dwRoom, dwAvail, dwPos;

        while (pwh != NULL && pwh->dwBytesRecorded >= pwh->dwBufferLength)
            pwh = pwh->lpNext;
        if (pwh == NULL)
            break;

        if (g_out.fDiscard) {
            pwh->dwBytesRecorded = pwh->dwBufferLength;
            continue;
        }

        dwAvail = pwh->dwBufferLength - pwh->dwBytesRecorded;
        if (dwAvail < g_out.wBlockAlign) {
            // Partial frame at the end of a header: skip it, finish the header
            pwh->dwBytesRecorded = pwh->dwBufferLength;
            continue;
        }

        // Room in the window (ring + firmware), and contiguous ring space
        dwInFlight = (g_out.dwWrite - g_out.dwSend) + AudsQueued();
        if (dwInFlight + g_out.dwOutFrame > g_out.dwWindow)
            break;
        dwRoom = (g_out.dwWindow - dwInFlight) / g_out.dwOutFrame;
        dwPos = g_out.dwWrite & RING_MASK;
        if ((RING_BYTES - dwPos) / g_out.dwOutFrame < dwRoom)
            dwRoom = (RING_BYTES - dwPos) / g_out.dwOutFrame;

        dwFrames = dwAvail / g_out.wBlockAlign;
        if (dwFrames > dwRoom)
            dwFrames = dwRoom;

        __try {
            ConvertFrames((const BYTE *)pwh->lpData + pwh->dwBytesRecorded,
                          (short *)(g_ring + dwPos), dwFrames);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // The application's buffer went away: send silence for it.
            memset(g_ring + dwPos, 0, dwFrames * g_out.dwOutFrame);
            g_out.dwFaults++;
        }
        pwh->dwBytesRecorded += dwFrames * g_out.wBlockAlign;
        g_out.dwWrite += dwFrames * g_out.dwOutFrame;
    }
}

// ---------------------------------------------------------------------------
// Clock thread: ring -> firmware, then wake the MDD
// ---------------------------------------------------------------------------

// Sends the ring's data: whole packets at once; a part-filled one when the
// MDD has no more data (draining) or the firmware is running low.
static void Feed(void)
{
    EnterCriticalSection(&g_csFeed);
    for (;;) {
        BYTE *pPkt = AudsPacketBuffer();
        DWORD cb = 0, dwFill, dwPos, cbFirst;

        EnterCriticalSection(&g_cs);
        if (g_out.fPlaying && !g_out.fDiscard) {
            dwFill = g_out.dwWrite - g_out.dwSend;
            if (dwFill >= AUDS_PACKET_BYTES)
                cb = AUDS_PACKET_BYTES - AUDS_PACKET_BYTES % g_out.dwOutFrame;
            else if (dwFill > 0 &&
                     (g_out.fDraining || AudsQueued() < 2 * AUDS_PACKET_BYTES))
                cb = dwFill;
            if (cb) {
                dwPos = g_out.dwSend & RING_MASK;
                cbFirst = RING_BYTES - dwPos;
                if (cbFirst > cb)
                    cbFirst = cb;
                memcpy(pPkt, g_ring + dwPos, cbFirst);
                if (cb > cbFirst)
                    memcpy(pPkt + cbFirst, g_ring, cb - cbFirst);
                g_out.dwSend += cb;
            }
        }
        LeaveCriticalSection(&g_cs);

        if (cb == 0)
            break;
        if (!AudsWrite(cb)) {
            // The service is gone (or broken): drop the rest of the stream
            // rather than leave the application's buffers queued for ever.
            EnterCriticalSection(&g_cs);
            g_out.dwSendErrors++;
            g_out.fDiscard = TRUE;
            LeaveCriticalSection(&g_cs);
            break;
        }
    }
    LeaveCriticalSection(&g_csFeed);
}

static DWORD WINAPI ClockThread(LPVOID pv)
{
    (void)pv;
    for (;;) {
        BOOL fActive, fRaise;

        EnterCriticalSection(&g_cs);
        fActive = g_out.fPlaying;
        LeaveCriticalSection(&g_cs);

        // Idle: wait until a stream starts (the event). Playing: one period,
        // a plain Sleep so a START's SetEvent cannot cut it short: the MDD is
        // woken on the clock, never right inside a waveOutWrite.
        if (!fActive) {
            WaitForSingleObject(g_hClockEvent, INFINITE);
            if (g_fClockExit)
                break;
            continue;                       // then one period before the first tick
        }
        Sleep(g_dwClockMs);
        if (g_fClockExit)
            break;

        Feed();

        EnterCriticalSection(&g_cs);
        fRaise = g_out.fPlaying && !g_out.fDraining;
        if (fRaise)
            g_out.dwTicks++;
        LeaveCriticalSection(&g_cs);
        if (fRaise)
            SetInterruptEvent(gIntrAudio);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Output control (called with the MDD's output lock held)
// ---------------------------------------------------------------------------
static void OutStart(PWAVEHDR pwh)
{
    BOOL fWake = FALSE;

    EnterCriticalSection(&g_cs);
    g_out.fDraining = FALSE;
    if (!g_out.fPlaying) {
        // New stream (or after a pause/reset). If the service went away,
        // AudsConnect reconnects; the stream's format is sent again.
        g_out.fPlaying = TRUE;
        g_out.dwWrite = 0;
        g_out.dwSend = 0;
        g_out.dwTicks = 0;
        g_out.fDiscard = !(AudsConnect() &&
                           AudsConfig(g_out.wChannels, g_out.dwRate, OUT_BITS, g_out.dwRoute) &&
                           AudsStart());
        if (g_out.fDiscard)
            g_out.dwSendErrors++;
        fWake = TRUE;
    }
    Pump(pwh);
    LeaveCriticalSection(&g_cs);

    if (fWake)
        SetEvent(g_hClockEvent);            // start the clock
}

static void OutContinue(PWAVEHDR pwh)
{
    EnterCriticalSection(&g_cs);
    if (g_out.fPlaying)
        Pump(pwh);
    LeaveCriticalSection(&g_cs);
}

static void OutEndOfData(void)
{
    EnterCriticalSection(&g_cs);
    if (g_out.fPlaying)
        g_out.fDraining = TRUE;             // the clock sends the last part
    LeaveCriticalSection(&g_cs);
}

// Pause and reset: the queued audio is dropped (STOP)
static void OutStop(void)
{
    EnterCriticalSection(&g_csFeed);       // no send in flight
    EnterCriticalSection(&g_cs);
    if (g_out.fPlaying) {
        if (!g_out.fDiscard)
            AudsStop();
        g_out.fPlaying  = FALSE;
        g_out.fDraining = FALSE;
        g_out.fDiscard  = FALSE;
        g_out.dwWrite   = 0;
        g_out.dwSend    = 0;
    }
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_csFeed);
}

static MMRESULT OutOpen(LPWAVEFORMATEX pwfx, BOOL fQueryOnly)
{
    MMRESULT mmRet = MMSYSERR_NOERROR;
    DWORD dwRoute;

    if (pwfx == NULL)
        return WAVERR_BADFORMAT;

    if (pwfx->wFormatTag != WAVE_FORMAT_PCM ||
        (pwfx->nChannels != 1 && pwfx->nChannels != 2) ||
        (pwfx->wBitsPerSample != 8 && pwfx->wBitsPerSample != 16) ||
        pwfx->nSamplesPerSec < 8000 || pwfx->nSamplesPerSec > 48000 ||
        pwfx->nBlockAlign != pwfx->nChannels * pwfx->wBitsPerSample / 8)
        return WAVERR_BADFORMAT;

    if (fQueryOnly)
        return MMSYSERR_NOERROR;

    dwRoute = ResolveDest();                // may ask the TV service (~1 ms)

    EnterCriticalSection(&g_cs);
    if (g_out.fOpen) {
        // The MDD keeps one stream state and does not check this itself.
        mmRet = MMSYSERR_ALLOCATED;
    } else if (!AudsConnect() ||
               !AudsConfig(pwfx->nChannels, pwfx->nSamplesPerSec, OUT_BITS, dwRoute)) {
        // No VCHIQ, or the firmware refused the service or the format
        mmRet = MMSYSERR_ERROR;
    } else {
        g_out.fOpen        = TRUE;
        g_out.fPlaying     = FALSE;
        g_out.fDraining    = FALSE;
        g_out.fDiscard     = FALSE;
        g_out.dwRate       = pwfx->nSamplesPerSec;
        g_out.wChannels    = pwfx->nChannels;
        g_out.wBits        = pwfx->wBitsPerSample;
        g_out.wBlockAlign  = pwfx->nBlockAlign;
        g_out.dwOutFrame   = pwfx->nChannels * (OUT_BITS / 8);
        g_out.dwWindow     = WindowBytes(g_out.dwRate, g_out.dwOutFrame);
        g_out.dwWrite      = 0;
        g_out.dwSend       = 0;
        g_out.dwFaults     = 0;
        g_out.dwSendErrors = 0;
        g_out.dwTicks      = 0;
        g_out.dwRoute      = dwRoute;
    }
    LeaveCriticalSection(&g_cs);

    // Only when the format differs from the last open: the key click sound
    // reopens the device for every key press (each KITL line costs ~30 ms)
    if (mmRet == MMSYSERR_NOERROR) {
        static DWORD s_dwLastFormat;
        DWORD dwFormat = pwfx->nSamplesPerSec ^ ((DWORD)pwfx->wBitsPerSample << 24) ^
                         ((DWORD)pwfx->nChannels << 30);
        if (dwFormat != s_dwLastFormat || g_fVerbose) {
            s_dwLastFormat = dwFormat;
            RETAILMSG(1, (L"VCAUD: open %u Hz %u-bit %s, window %u bytes\r\n",
                          pwfx->nSamplesPerSec, pwfx->wBitsPerSample,
                          (pwfx->nChannels == 2) ? L"stereo" : L"mono", g_out.dwWindow));
        }
    }
    return mmRet;
}

// Close without STOP: the ring goes to the firmware, which plays it out (so
// the end of a sound is not cut off) and stays started, keeping the HDMI
// audio link running for the next stream.
static void OutClose(void)
{
    DWORD dwStart = GetTickCount();
    AUDS_STATS st;

    // The clock thread sends what is left in the ring
    for (;;) {
        BOOL fPending;
        EnterCriticalSection(&g_cs);
        g_out.fDraining = TRUE;             // send part-filled packets too
        fPending = g_out.fPlaying && !g_out.fDiscard && g_out.dwWrite != g_out.dwSend;
        LeaveCriticalSection(&g_cs);
        if (!fPending)
            break;
        if (GetTickCount() - dwStart > CLOSE_WAIT_MS) {
            RETAILMSG(1, (L"VCAUD: close: ring not sent after %u ms\r\n", CLOSE_WAIT_MS));
            break;
        }
        Sleep(g_dwClockMs);
    }

    EnterCriticalSection(&g_csFeed);
    EnterCriticalSection(&g_cs);
    AudsGetStats(&st);
    if (g_fVerbose || st.dwStarved > 1 || st.dwStalls || g_out.dwFaults || g_out.dwSendErrors)
        RETAILMSG(1, (L"VCAUD: close after %u ms: %u bytes in %u packets, %u completes (%u bytes), %u queued, %u ticks, %u starved, %u stalls, %u faults, %u send errors\r\n",
                      GetTickCount() - dwStart, st.dwSent, st.dwWrites, st.dwCompletes,
                      st.dwPlayed, AudsQueued(), g_out.dwTicks, st.dwStarved, st.dwStalls,
                      g_out.dwFaults, g_out.dwSendErrors));
    g_out.fPlaying  = FALSE;
    g_out.fDraining = FALSE;
    g_out.fDiscard  = FALSE;
    g_out.dwWrite   = 0;
    g_out.dwSend    = 0;
    g_out.fOpen     = FALSE;
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_csFeed);
}

// ---------------------------------------------------------------------------
// Bring-up test tone (A1): straight through auds.cpp, before any stream
// ---------------------------------------------------------------------------
#define TONE_RATE       44100
#define TONE_AMPLITUDE  16384.0             // half of full scale
#define TONE_PI2        6.283185307179586

static void RunTestTone(void)
{
    DWORD dwStart, dwFrame = 0, dwEnd = TONE_RATE, dwWindow, dwLastProgress;
    DWORD dwLastQueued = 0;
    AUDS_STATS st;

    if (!AudsConnect() || !AudsConfig(2, TONE_RATE, 16, ResolveDest()) || !AudsStart()) {
        RETAILMSG(1, (L"VCAUD: test tone: AUDS setup failed\r\n"));
        return;
    }
    dwWindow = WindowBytes(TONE_RATE, 4);
    RETAILMSG(1, (L"VCAUD: test tone: 0.5 s 440 Hz LEFT, then 0.5 s 880 Hz RIGHT, window %u bytes\r\n",
                  dwWindow));

    dwStart = dwLastProgress = GetTickCount();
    for (;;) {
        DWORD dwQueued;

        // Write packets while there is room
        while (dwFrame < dwEnd && AudsQueued() + AUDS_PACKET_BYTES <= dwWindow) {
            short *ps = (short *)AudsPacketBuffer();
            DWORD n = AUDS_PACKET_BYTES / 4, i;
            if (n > dwEnd - dwFrame)
                n = dwEnd - dwFrame;
            for (i = 0; i < n; i++, dwFrame++) {
                double s;
                if (dwFrame < dwEnd / 2) {
                    s = sin(TONE_PI2 * 440.0 * dwFrame / TONE_RATE) * TONE_AMPLITUDE;
                    ps[2 * i] = (short)s;
                    ps[2 * i + 1] = 0;
                } else {
                    s = sin(TONE_PI2 * 880.0 * dwFrame / TONE_RATE) * TONE_AMPLITUDE;
                    ps[2 * i] = 0;
                    ps[2 * i + 1] = (short)s;
                }
            }
            if (!AudsWrite(n * 4)) {
                RETAILMSG(1, (L"VCAUD: test tone: write failed\r\n"));
                return;
            }
        }
        dwQueued = AudsQueued();
        if (dwFrame >= dwEnd && dwQueued == 0)
            break;
        if (dwQueued != dwLastQueued) {
            dwLastQueued = dwQueued;
            dwLastProgress = GetTickCount();
        } else if (GetTickCount() - dwLastProgress > 1500) {
            RETAILMSG(1, (L"VCAUD: test tone: no progress for 1.5 s, %u bytes queued\r\n",
                          dwQueued));
            break;
        }
        Sleep(DEFAULT_CLOCK_MS);
    }

    // The firmware stays started (as after a stream)
    AudsGetStats(&st);
    RETAILMSG(1, (L"VCAUD: test tone done: %u ms; sent %u bytes in %u packets, %u completes for %u bytes, %u starved, %u stalls, %u overrun, %u foreign\r\n",
                  GetTickCount() - dwStart, st.dwSent, st.dwWrites, st.dwCompletes,
                  st.dwPlayed, st.dwStarved, st.dwStalls, st.dwOverrun, st.dwForeign));
}

// ---------------------------------------------------------------------------
// PDD entry points (waveddsi.h)
// ---------------------------------------------------------------------------
BOOL PDD_AudioInitialize(DWORD dwIndex)
{
    HKEY  hKey;
    DWORD dwTestTone, dwPriority;

    // The MDD passes the Device Manager active key path as dwIndex.
    hKey = OpenDeviceKey((LPCWSTR)dwIndex);
    gIntrAudio  = RegReadDword(hKey, REG_SYSINTR, SYSINTR_VCAUDIO);
    g_dwDest    = RegReadDword(hKey, REG_DEST, DEFAULT_DEST);
    g_dwQueueMs = RegReadDword(hKey, REG_QUEUE_MS, DEFAULT_QUEUE_MS);
    g_dwClockMs = RegReadDword(hKey, REG_CLOCK_MS, DEFAULT_CLOCK_MS);
    dwTestTone  = RegReadDword(hKey, REG_TEST_TONE, 0);
    g_fVerbose  = RegReadDword(hKey, REG_VERBOSE, 0) != 0;
    dwPriority  = RegReadDword(hKey, REG_PRIORITY, DEFAULT_PRIORITY);
    if (g_dwDest > VC_AUDIO_DEST_HDMI)
        g_dwDest = DEFAULT_DEST;
    g_hDevKey = hKey;                       // kept open: Destination is re-read per open
    if (g_dwQueueMs < 20)
        g_dwQueueMs = 20;
    else if (g_dwQueueMs > 300)
        g_dwQueueMs = 300;
    if (g_dwClockMs < 1)
        g_dwClockMs = 1;
    else if (g_dwClockMs > 20)
        g_dwClockMs = 20;

    RETAILMSG(1, (L"VCAUD: PDD_AudioInitialize, SysIntr=%u Destination=%u QueueMs=%u ClockMs=%u TestTone=%u Verbose=%u Priority256=%u\r\n",
                  gIntrAudio, g_dwDest, g_dwQueueMs, g_dwClockMs, dwTestTone, g_fVerbose,
                  dwPriority));

    InitializeCriticalSection(&g_csFeed);
    InitializeCriticalSection(&g_cs);
    memset(&g_out, 0, sizeof(g_out));
    g_hClockEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (g_hClockEvent == NULL || !AudsInit(dwPriority, g_fVerbose))
        goto fail;

    g_fClockExit = FALSE;
    g_hClockThread = CreateThread(NULL, 0, ClockThread, NULL, 0, NULL);
    if (g_hClockThread == NULL) {
        AudsDeinit();
        goto fail;
    }
    // The MDD's IST also runs at Priority256: the clock wakes it, then waits
    CeSetThreadPriority(g_hClockThread, dwPriority);
    g_fInit = TRUE;

    // vchiq.dll loads first (registry Order); its VCQ1: open waits until the
    // VideoCore is connected. Without a test tone the service is opened at
    // the first waveOutOpen.
    if (dwTestTone)
        RunTestTone();

    return TRUE;

fail:
    if (g_hClockEvent)
        CloseHandle(g_hClockEvent);
    if (g_hDevKey) {
        RegCloseKey(g_hDevKey);
        g_hDevKey = NULL;
    }
    DeleteCriticalSection(&g_cs);
    DeleteCriticalSection(&g_csFeed);
    return FALSE;
}

VOID PDD_AudioDeinitialize(VOID)
{
    if (!g_fInit)
        return;
    OutStop();
    g_fClockExit = TRUE;
    SetEvent(g_hClockEvent);
    WaitForSingleObject(g_hClockThread, 1000);
    CloseHandle(g_hClockThread);
    CloseHandle(g_hClockEvent);
    TvsvClose();
    AudsDeinit();
    if (g_hDevKey) {
        RegCloseKey(g_hDevKey);
        g_hDevKey = NULL;
    }
    DeleteCriticalSection(&g_cs);
    DeleteCriticalSection(&g_csFeed);
    g_fInit = FALSE;
}

VOID PDD_AudioPowerHandler(BOOL power_down)
{
    // Called by the MDD's power handler (no blocking calls allowed). On this
    // BSP suspend is a halt; forget the stream (the clock stops), the MDD
    // restarts it with WPDM_START after power-up.
    if (power_down) {
        g_out.fPlaying  = FALSE;
        g_out.fDraining = FALSE;
        g_out.fDiscard  = FALSE;
        g_out.dwWrite   = 0;
        g_out.dwSend    = 0;
    }
}

AUDIO_STATE PDD_AudioGetInterruptType(VOID)
{
    AUDIO_STATE state = AUDIO_STATE_IGNORE;

    // Only the clock thread raises the SysIntr. While playing, the MDD
    // returns the copied headers and passes on the queued ones (WPDM_CONTINUE),
    // or reports WPDM_ENDOFDATA when it has none.
    EnterCriticalSection(&g_cs);
    if (g_out.fPlaying && !g_out.fDraining)
        state = AUDIO_STATE_OUT_PLAYING;
    LeaveCriticalSection(&g_cs);
    return state;
}

DWORD PDD_AudioMessage(UINT uMsg, DWORD dwParam1, DWORD dwParam2)
{
    return MMSYSERR_NOTSUPPORTED;
}

static MMRESULT GetOutCaps(PWAVEOUTCAPS pCaps)
{
    if (pCaps == NULL)
        return MMSYSERR_NOERROR;            // "is there an output device"

    memset(pCaps, 0, sizeof(*pCaps));
    pCaps->wMid = MM_MICROSOFT;
    pCaps->wPid = 24;                       // generic wave out
    pCaps->vDriverVersion = 0x0001;
    // (szPname holds at most 31 characters)
    wcsncpy(pCaps->szPname,
            (g_dwDest == VC_AUDIO_DEST_HEADPHONES) ? L"VideoCore audio (analog)" :
            (g_dwDest == VC_AUDIO_DEST_HDMI) ? L"VideoCore audio (HDMI)" :
                                               L"VideoCore audio (HDMI/analog)",
            MAXPNAMELEN - 1);
    pCaps->dwFormats = WAVE_FORMAT_1M08 | WAVE_FORMAT_1M16 |
                       WAVE_FORMAT_1S08 | WAVE_FORMAT_1S16 |
                       WAVE_FORMAT_2M08 | WAVE_FORMAT_2M16 |
                       WAVE_FORMAT_2S08 | WAVE_FORMAT_2S16 |
                       WAVE_FORMAT_4M08 | WAVE_FORMAT_4M16 |
                       WAVE_FORMAT_4S08 | WAVE_FORMAT_4S16;
    pCaps->wChannels = 2;
    pCaps->dwSupport = WAVECAPS_VOLUME | WAVECAPS_LRVOLUME;
    return MMSYSERR_NOERROR;
}

MMRESULT PDD_WaveProc(WAPI_INOUT apidir, DWORD dwCode, DWORD dwParam1, DWORD dwParam2)
{
    // No input: GETDEVCAPS(NULL) failing makes the MDD report 0 input devices.
    if (apidir != WAPI_OUT)
        return MMSYSERR_NOTSUPPORTED;

    switch (dwCode) {
    case WPDM_GETDEVCAPS:
        return GetOutCaps((PWAVEOUTCAPS)dwParam1);

    case WPDM_OPEN:
        return OutOpen((LPWAVEFORMATEX)dwParam1, (BOOL)dwParam2);

    case WPDM_CLOSE:
        OutClose();
        return MMSYSERR_NOERROR;

    case WPDM_START:
    case WPDM_RESTART:
        if (dwParam1)
            OutStart((PWAVEHDR)dwParam1);
        return MMSYSERR_NOERROR;

    case WPDM_CONTINUE:
        if (dwParam1)
            OutContinue((PWAVEHDR)dwParam1);
        return MMSYSERR_NOERROR;

    case WPDM_ENDOFDATA:                    // every queued byte has been copied
        OutEndOfData();
        return MMSYSERR_NOERROR;

    case WPDM_PAUSE:                        // queued audio is dropped
    case WPDM_STOP:                         // waveOutReset
        OutStop();
        return MMSYSERR_NOERROR;

    case WPDM_STANDBY:
        return MMSYSERR_NOERROR;

    case WPDM_GETVOLUME:
        if (dwParam1)
            *(PULONG)dwParam1 = g_ulVolume;
        return MMSYSERR_NOERROR;

    case WPDM_SETVOLUME:
        g_ulVolume = dwParam1;
        return MMSYSERR_NOERROR;

    default:
        return MMSYSERR_NOTSUPPORTED;
    }
}
