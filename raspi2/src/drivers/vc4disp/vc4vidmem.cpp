//
// Copyright (c) Microsoft Corporation.  All rights reserved.
//
//
// Use of this sample source code is subject to the terms of the Microsoft
// license agreement under which you licensed this sample source code. If
// you did not accept the terms of the license agreement, you are not
// authorized to use this sample source code. For the terms of the license,
// please see the license agreement between you and Microsoft or, if applicable,
// see the LICENSE.RTF on your install media or the root of your tools installation.
// THE SAMPLE SOURCE CODE IS PROVIDED "AS IS", WITH NO WARRANTIES OR INDEMNITIES.
//
//------------------------------------------------------------------------------
//
//  File:  vc4vidmem.cpp
//
//  Off-screen "video memory" for DirectDraw surfaces (window compositor).
//
//  With the CE 7 Window Compositor (SYSGEN_COMPOSITION, pulled in by the
//  Video Player and Photo Viewer catalog items), GWES gives every window and
//  child window its own DirectDraw surface and asks for it in video memory
//  only (GPE_REQUIRE_VIDEO_MEMORY). The VideoCore has no off-screen memory
//  the CPU could draw into, so these requests used to fail
//  (DDERR_OUTOFVIDEOMEMORY, "Failed to create surface, sc=0x8876017c" from
//  ddgpe) and GWES got no window surface.
//
//  This file gives the driver a video memory heap: one block of driver RAM,
//  committed on the first video-memory request (so images without the
//  compositor pay nothing), carved up with ddgpe's SurfaceHeap as the
//  SMDK6410 driver does with its framebuffer RAM. Surfaces in it are plain
//  DDGPESurf objects over that memory, flagged as being in video memory.
//  Only the CPU touches them (GDI emulation; DMA blits stay screen-only), so
//  the block is ordinary cached RAM and needs no cache maintenance.
//
//  The memory is the driver's (kernel) address space, like the system-memory
//  surfaces ddgpe itself allocates (LocalAlloc), so a Lock from GWES works the
//  same way as before. Registry VideoMemoryMB sets the size (0 = off).
//
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <ddrawi.h>
#include <ddgpe.h>
#include <ddhfuncs.h>
#include "vc4disp.h"

// Each surface starts on a cache line
#define VC4_VIDMEM_ALIGN    32

//------------------------------------------------------------------------------
//
//  Class:  Vc4VidSurf
//
//  A DirectDraw surface in the video memory heap. Frees its heap node on
//  destruction (DDGPEDestroySurface deletes the DDGPESurf).
//
class Vc4VidSurf : public DDGPESurf
{
public:
    Vc4VidSurf(int width, int height, VOID *pBits, int stride,
        EGPEFormat format, EDDGPEPixelFormat pixelFormat, DWORD offset,
        SurfaceHeap *pNode, Vc4GPE *pGpe)
        : DDGPESurf(width, height, pBits, stride, format, pixelFormat)
    {
        m_fInVideoMemory = TRUE;
        m_nOffsetInVideoMemory = offset;
        m_pNode = pNode;
        m_pGpe = pGpe;
    }

    virtual ~Vc4VidSurf()
    {
        m_pGpe->VidMemFree(m_pNode);
        m_pNode = NULL;
    }

private:
    SurfaceHeap *m_pNode;
    Vc4GPE      *m_pGpe;
};

//------------------------------------------------------------------------------
//
//  Method:  VidMemCreate
//
//  Commits the heap block. Called with m_csVidMem held, on the first
//  video-memory request. FALSE (and no further attempts) if it fails.
//
BOOL Vc4GPE::VidMemCreate()
{
    if (m_pVidHeap != NULL) return TRUE;
    if (m_fVidMemFailed || m_cbVidMemCfg == 0) return FALSE;

    m_pVidMem = (BYTE*)VirtualAlloc(NULL, m_cbVidMemCfg,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (m_pVidMem == NULL) {
        RETAILMSG(1, (L"vc4disp: video memory: cannot allocate %u KB (error %u), "
            L"video memory surfaces will fail\r\n",
            m_cbVidMemCfg / 1024, GetLastError()
        ));
        m_fVidMemFailed = TRUE;
        return FALSE;
    }

    m_pVidHeap = new SurfaceHeap(m_cbVidMemCfg, (ADDRESS)m_pVidMem, NULL, NULL);
    if (m_pVidHeap == NULL) {
        VirtualFree(m_pVidMem, 0, MEM_RELEASE);
        m_pVidMem = NULL;
        m_fVidMemFailed = TRUE;
        return FALSE;
    }

    RETAILMSG(1, (L"vc4disp: video memory: %u KB heap at 0x%08x\r\n",
        m_cbVidMemCfg / 1024, m_pVidMem
    ));
    return TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  VidMemAllocSurface
//
//  A width x height surface in the video memory heap. DDERR_OUTOFVIDEOMEMORY
//  when the heap is off or full (the caller then behaves as before).
//
SCODE Vc4GPE::VidMemAllocSurface(
    DDGPESurf **ppSurf, int width, int height, EGPEFormat format,
    EDDGPEPixelFormat pixelFormat
) {
    SurfaceHeap *pNode = NULL;
    Vc4VidSurf *pSurf = NULL;
    DWORD stride, cb;

    *ppSurf = NULL;
    if (width <= 0 || height <= 0) return DDERR_OUTOFVIDEOMEMORY;

    // Same stride rule as ddgpe's system-memory surfaces (32-bit aligned)
    stride = ((EGPEFormatToBpp[format] * width + 31) >> 5) << 2;
    cb = stride * height;
    cb = (cb + VC4_VIDMEM_ALIGN - 1) & ~(VC4_VIDMEM_ALIGN - 1);

    EnterCriticalSection(&m_csVidMem);
    if (VidMemCreate()) {
        pNode = m_pVidHeap->Alloc(cb);
    }
    if (pNode == NULL) {
        // Log the first failure after a success, not every one
        if (m_pVidHeap != NULL && !m_fVidMemFullLogged) {
            m_fVidMemFullLogged = TRUE;
            RETAILMSG(1, (L"vc4disp: video memory full: %dx%d (%u KB) does not "
                L"fit, %u KB free of %u KB, %u surfaces\r\n",
                width, height, cb / 1024, m_pVidHeap->Available() / 1024,
                m_cbVidMemCfg / 1024, m_nVidSurfs
            ));
        }
        LeaveCriticalSection(&m_csVidMem);
        return DDERR_OUTOFVIDEOMEMORY;
    }
    m_nVidSurfs++;
    LeaveCriticalSection(&m_csVidMem);

    pSurf = new Vc4VidSurf(width, height, (VOID*)pNode->Address(), stride,
        format, pixelFormat, (DWORD)pNode->Address() - (DWORD)m_pVidMem,
        pNode, this);
    if (pSurf == NULL) {
        VidMemFree(pNode);
        return E_OUTOFMEMORY;
    }

    *ppSurf = pSurf;
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  VidMemFree
//
//  Returns a surface's heap node (Vc4VidSurf destructor).
//
VOID Vc4GPE::VidMemFree(SurfaceHeap *pNode)
{
    if (pNode == NULL) return;
    EnterCriticalSection(&m_csVidMem);
    pNode->Free();
    if (m_nVidSurfs > 0) m_nVidSurfs--;
    m_fVidMemFullLogged = FALSE;
    LeaveCriticalSection(&m_csVidMem);
}

//------------------------------------------------------------------------------
//
//  Method:  VidMemDeinit
//
VOID Vc4GPE::VidMemDeinit()
{
    if (m_pVidHeap != NULL) {
        delete m_pVidHeap;
        m_pVidHeap = NULL;
    }
    if (m_pVidMem != NULL) {
        VirtualFree(m_pVidMem, 0, MEM_RELEASE);
        m_pVidMem = NULL;
    }
}
