//
// vidinfo.h - pixel aspect ratio from video bitstream headers (CEonPi)
//
// Part of vcmmal.lib (src\Common\vcmmal), used by vdectest and the
// DirectShow decoder (vcvdec). The VideoCore decoder reports a pixel aspect
// ratio of 1:1 for every stream we tried, anamorphic DVD MPEG-2 included
// (Pi 1 B, 2026-11-30), so it is read from the stream itself: H.264 SPS (VUI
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

// Pixel aspect ratio from H.264 codec data as DirectShow format blocks carry
// it (stream sources, e.g. SPS/PPS from an RTSP SDP): Annex B (start codes),
// an avcC record (ISO/IEC 14496-15, first byte 1) or 2-byte length-prefixed
// NAL units (MPEG2VIDEOINFO for the 'AVC1' subtype). Uses the first SPS.
BOOL VidH264ConfigAspect(const BYTE *pData, DWORD cbData, LONG *plParNum, LONG *plParDen,
    char *pszWhat, DWORD cchWhat);

// Pixel aspect ratio of the first video track of an MP4/MOV file, read from
// its header (moov) before any sample is decoded: 'pasp', else the avcC
// SPS VUI (H.264), else the 'tkhd' presentation size against the coded
// size. Returns FALSE if the file is not MP4 or states nothing.
BOOL VidMp4Aspect(LPCWSTR pszFile, LONG *plParNum, LONG *plParDen, char *pszWhat,
    DWORD cchWhat);

#endif
