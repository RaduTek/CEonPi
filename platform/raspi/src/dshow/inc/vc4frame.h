//
// vc4frame.h - zero-copy VideoCore frame contract between vcvdec and vcvrend
//
// When vcvdec.dll connects to vcvrend.dll using MEDIASUBTYPE_VC4_FRAME, each
// delivered IMediaSample implements IVc4Frame (queried via IID_IVc4Frame).
// The sample itself holds the decoder's MMAL output buffer: vcvrend AddRefs
// the sample while the HVS scans it out and Releases it once a later flip has
// been answered and a display refresh has passed. Releasing the sample returns
// the buffer to CVcDecoder inside vcvdec's custom allocator, so dropped or
// flushed samples can never leak MMAL buffers.
//
#ifndef __VC4FRAME_H
#define __VC4FRAME_H

#include <windows.h>
#include <unknwn.h>

typedef struct {
    DWORD dwBusY;       // VideoCore bus address of Y plane (16-byte aligned)
    DWORD dwBusU;       // VideoCore bus address of U plane (16-byte aligned)
    DWORD dwBusV;       // VideoCore bus address of V plane (16-byte aligned)
    DWORD dwWidth;      // Allocated I420 image width in memory (even)
    DWORD dwHeight;     // Allocated I420 image height in memory (even)
    DWORD dwPitch;      // Luma pitch in bytes (chroma pitch is dwPitch / 2)
    RECT  rcCrop;       // Active picture rectangle inside dwWidth x dwHeight
    DWORD dwParNum;     // Pixel aspect ratio numerator (0 or 1 = square)
    DWORD dwParDen;     // Pixel aspect ratio denominator (0 or 1 = square)
} VC4_FRAME_INFO;

DECLARE_INTERFACE_(IVc4Frame, IUnknown)
{
    STDMETHOD(GetVc4Frame)(VC4_FRAME_INFO *pInfo) PURE;
};

#endif
