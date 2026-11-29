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
} PLAY_OPTIONS;

// Plays (decodes) one file; returns FALSE with a message in pszError
BOOL PlayFile(const PLAY_OPTIONS *pOpt, char *pszError, DWORD cchError);

#endif
