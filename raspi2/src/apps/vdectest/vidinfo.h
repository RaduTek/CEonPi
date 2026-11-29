//
// vidinfo.h - pixel aspect ratio from video bitstream headers (CEonPi)
//
// The VideoCore decoder reports a pixel aspect ratio of 1:1 for every
// stream we tried, anamorphic DVD MPEG-2 included (Pi 1 B, 2026-11-30), so
// vdectest reads it from the stream itself: H.264 SPS (VUI
// aspect_ratio_idc / SAR), MPEG-2 sequence header (aspect_ratio_information
// = display aspect), MPEG-4 Part 2 VOL header (aspect_ratio_info), VC-1
// Advanced sequence header (display extension aspect_ratio).
//
#ifndef __VIDINFO_H
#define __VIDINFO_H

#include <windows.h>

// Scans pData (Annex B / start-code bitstream: elementary stream data or a
// codec configuration with start codes) for the sequence-level header of
// dwEncoding (an MMAL_ENCODING_*). Returns TRUE with the pixel aspect ratio
// when the stream states one; pszWhat describes where it came from.
BOOL VidParseAspect(DWORD dwEncoding, const BYTE *pData, DWORD cbData,
    LONG *plParNum, LONG *plParDen, char *pszWhat, DWORD cchWhat);

#endif
