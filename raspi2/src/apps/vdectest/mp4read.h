//
// mp4read.h - minimal MP4 (ISO BMFF) reader for vdectest (CEonPi)
//
// Reads the first video track of a non-fragmented MP4/MOV file: codec,
// size, codec configuration (avcC, MPEG-4 DecoderSpecificInfo) and the
// sample table (file offset, size, decode/presentation time, key frame).
// Fragmented files (moof/mvex) are refused with a message; remux them on
// a PC with "ffmpeg -i in.mp4 -c copy -movflags +faststart out.mp4".
//
#ifndef __MP4READ_H
#define __MP4READ_H

#include <windows.h>

#define MP4_CODEC_NONE      0
#define MP4_CODEC_H264      1       // avc1/avc3 + avcC
#define MP4_CODEC_MP4V      2       // mp4v, MPEG-4 Part 2 (esds object type 0x20)
#define MP4_CODEC_H263      3       // s263/h263
#define MP4_CODEC_MP2V      4       // mp4v with an MPEG-1/2 video object type

typedef struct {
    ULONGLONG qwOffset;
    DWORD     cbSize;
    BOOL      fKey;
    LONGLONG  llDts;                // track timescale units
    LONG      lCtsOffset;           // pts = dts + offset
} MP4_SAMPLE;

typedef struct {
    HANDLE      hFile;
    DWORD       dwCodec;            // MP4_CODEC_*
    char        szCodec[5];         // sample entry type, e.g. "avc1"
    DWORD       dwWidth;
    DWORD       dwHeight;
    LONG        lParNum, lParDen;   // 'pasp' pixel aspect ratio (0 = none)
    DWORD       dwDispWidth;        // 'tkhd' presentation size (0 = none)
    DWORD       dwDispHeight;
    DWORD       dwTimeScale;
    BYTE       *pConfig;            // avcC body or DecoderSpecificInfo
    DWORD       cbConfig;
    DWORD       dwNalLengthSize;    // H.264: 1, 2 or 4
    DWORD       nSamples;
    MP4_SAMPLE *pSamples;
    DWORD       cbMaxSample;
} MP4_FILE;

// Returns FALSE with a message in pszError
BOOL Mp4Open(MP4_FILE *pf, LPCWSTR pszPath, char *pszError, DWORD cchError);
void Mp4Close(MP4_FILE *pf);

// Presentation time of sample i in microseconds
LONGLONG Mp4SamplePtsUs(const MP4_FILE *pf, DWORD i);
LONGLONG Mp4SampleDtsUs(const MP4_FILE *pf, DWORD i);

// Reads sample i (cbSize bytes) to pBuf
BOOL Mp4ReadSample(const MP4_FILE *pf, DWORD i, BYTE *pBuf);

// avcC -> Annex B parameter sets (00 00 00 01 SPS ... 00 00 00 01 PPS ...).
// Returns the size, 0 on error.
DWORD Mp4AvcCToAnnexB(const BYTE *pAvcC, DWORD cbAvcC, BYTE *pOut, DWORD cbOut);

#endif
