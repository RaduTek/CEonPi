//
// vdectest.h - shared declarations of vdectest.exe (CEonPi)
//
#ifndef __VDECTEST_H
#define __VDECTEST_H

#include <windows.h>
#include <vcmmal.h>

#define Log VcMmalLog

typedef struct {
    LPCWSTR pszFile;
    BOOL  fNoDisplay;       // decode only: frames go straight back to the decoder
    BOOL  fAvc;             // H.264 from MP4 as avcC + length-prefixed NALs
    DWORD dwFpsNum;         // frame rate for streams without timestamps
    DWORD dwFpsDen;
    DWORD dwSeconds;        // stop after this long (0 = whole file)
    DWORD nInBufs;
    DWORD nOutBufs;
    BOOL  fLoop;            // at the end: flush and start again
    DWORD nLoops;           // passes in all (0 = until Esc)
    DWORD dwSeekSec;        // seek test: jump every this many seconds (MP4 only)
    BOOL  fFlushDisable;    // flush by disabling the ports instead of PORT_ACTION_FLUSH
    BOOL  fHold;            // keep the last frame on screen until Esc
} PLAY_OPTIONS;

// Plays (decodes) one file; returns FALSE with a message in pszError
BOOL PlayFile(const PLAY_OPTIONS *pOpt, char *pszError, DWORD cchError);

// TRUE if the last PlayFile ended with Esc
BOOL PlayStoppedByUser(void);

// One line of memory figures (CE, vchiq.dll blocks, VideoCore) to the log
void MemReport(const char *pszWhen);

#endif
