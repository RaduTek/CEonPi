//
// dsutil.h - logging and media type dumps for the CEonPi DirectShow code
//
// Used by the P0 probe (dsprobe.exe, dsprobeflt.dll) and later by the
// decoder and renderer filters. Every line goes to the debug output (KITL:
// about 30 ms per line, so never per sample outside a few first ones).
//
#ifndef __DSUTIL_H
#define __DSUTIL_H

#include <windows.h>
#include <streams.h>

#ifdef __cplusplus
extern "C" {
#endif

// printf-style line to the debug output
void DsLog(const char *pszFormat, ...);

// Readable name of a GUID: a known DirectShow name, a FOURCC subtype
// ('avc1'), else the GUID in registry form
void DsGuidText(REFGUID guid, char *psz, int cch);

// Bytes as hex, 32 per line, at most cbMax of them
void DsHex(const char *pszPrefix, const BYTE *p, DWORD cb, DWORD cbMax);

// A media type: major/sub/format types, sample flags and the format block
// fields (VIDEOINFOHEADER(2), MPEG1/MPEG2VIDEOINFO, WAVEFORMATEX) with the
// codec data that follows them
void DsDumpMediaType(const char *pszPrefix, const AM_MEDIA_TYPE *pmt);

#ifdef __cplusplus
}
#endif

#endif
