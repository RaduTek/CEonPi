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
//  File:  vc4disp.h
//
//  VideoCore IV display driver for the BCM2835 (CEonPi). Derived from the
//  Microsoft HALFlat sample through raspiBasic_ddi. The framebuffer and its
//  single mode still come from the OAL through IOCTL_HAL_DDI. D1: GDI draws
//  through the cached view of the framebuffer and the driver writes the
//  touched rows back after every operation (registry CachedFrameBuffer).
//
#ifndef __VC4DISP_H
#define __VC4DISP_H

#include <ddhal.h>
#include <ddrawi.h>
#include <ddgpe.h>
#include <vc4ovl.h>

#define GPE_ZONE_PDD        DEBUGZONE(14)

// Registry key used when GWES passes no instance key to DisplayInit
#define VC4DISP_REG_KEY             L"Drivers\\Display\\vc4disp\\Config"

// DWORD: 1 (default) draw through the cached framebuffer view, 0 uncached
#define VC4DISP_REG_CACHEDFB        L"CachedFrameBuffer"

// DWORD: 1 (default) use gpe.lib's optimized FastBlt routines, 0 do not
#define VC4DISP_REG_FASTBLT         L"FastBlt"

// DWORD: 1 (default) use vc4disp's own blits (vc4blt.cpp), 0 do not
#define VC4DISP_REG_DRIVERBLT       L"DriverBlt"

// DWORD: 1 (default) use the VideoCore hardware cursor, 0 software cursor
#define VC4DISP_REG_HWCURSOR        L"HwCursor"

// DWORD: shortest time between two hardware cursor moves in ms (default 8);
// moves in between are merged
#define VC4DISP_REG_HWCURSORINTERVAL L"HwCursorInterval"

// DMA blits (vc4dma.cpp): DmaBlt 1 (default) on / 0 off; DmaMinPixels
// smallest rectangle (pixels) worth a DMA transfer; DmaBurst DMA burst
// length (0..15); DmaBusOffset physical -> VideoCore bus address offset
#define VC4DISP_REG_DMABLT          L"DmaBlt"
#define VC4DISP_REG_DMAMINPIXELS    L"DmaMinPixels"
#define VC4DISP_REG_DMABURST        L"DmaBurst"
#define VC4DISP_REG_DMABUSOFFSET    L"DmaBusOffset"

// DWORD: 1 = screen-to-screen copies by DMA too, 0 (default) fills only
// (with single transfers DMA copies were slower than the CPU)
#define VC4DISP_REG_DMACOPY         L"DmaCopy"

// RawFrameBuffer escape (vc4escape.cpp): RawFrameBuffer 1 (default) on / 0
// off; RawFbWriteCombine 1 (default) map write-combining, 0 uncached
#define VC4DISP_REG_RAWFB           L"RawFrameBuffer"
#define VC4DISP_REG_RAWFBWC         L"RawFbWriteCombine"

// Firmware framebuffer property tags read back at a 32 bpp SetMode
#define VC4_TAG_GET_PIXEL_ORDER     0x00040006
#define VC4_TAG_GET_ALPHA_MODE      0x00040007
#define VC4_TAG_SET_ALPHA_MODE      0x00048007

// DWORD: HVS plane probe (vc4overlay.cpp) after the first SetMode:
// 1 = YUV plane probe (V0), 2 = ARGB plane alpha probe, 3 = framebuffer
// alpha probe (32 bpp desktop), 0 (default) none
#define VC4DISP_REG_OVERLAYPROBE    L"OverlayProbe"

// DWORD: 1 (default) answer the video overlay escape (vc4ovl.h), 0 do not
#define VC4DISP_REG_OVERLAY         L"Overlay"

// DWORD: size in MB of the off-screen video memory heap for DirectDraw
// surfaces (vc4vidmem.cpp; the window compositor asks for one surface per
// window there). Committed on the first request. Default 32, 0 = off
#define VC4DISP_REG_VIDEOMEMORYMB   L"VideoMemoryMB"

// DWORD: 1 (default) use vc4disp's own RGB565 alpha blends (vc4blt.cpp)
// instead of gpe.lib's FastBlt ones, 0 do not
#define VC4DISP_REG_DRIVERALPHA     L"DriverAlpha"

// DWORD: blit profiler report interval in seconds (vc4prof.cpp), 0
// (default) = off
#define VC4DISP_REG_BLTPROFILE      L"BltProfile"

// DWORD: 1 (default) destination colour key for the video overlay through
// the cutout plane (vc4cutout.cpp; DirectDraw DDOVERLAYCAPS_CKEYDEST), 0 off
#define VC4DISP_REG_CUTOUT          L"Cutout"

// DWORD: largest vertical decimation factor (1, 2, 4 or 8) for a video
// overlay scaled down by more than 2x vertically (vc4overlay.cpp
// OverlayBuildTag); default 8, 1 = off
#define VC4DISP_REG_OVERLAYDECIMATE L"OverlayDecimate"

// Driver settings, read from the registry by DisplayInit
typedef struct {
    BOOL  fCachedFb;
    BOOL  fDriverBlt;
    BOOL  fHwCursor;
    DWORD dwHwCursorInterval;
    BOOL  fDmaBlt;
    BOOL  fDmaCopy;
    BOOL  fRawFb;
    BOOL  fRawFbWriteCombine;
    DWORD dwOverlayProbe;
    BOOL  fOverlay;
    DWORD dwDmaMinPixels;
    DWORD dwDmaBurst;
    DWORD dwDmaBusOffset;
    DWORD dwVideoMemoryMB;
    BOOL  fDriverAlpha;
    DWORD dwBltProfileSec;
    BOOL  fCutout;
    DWORD dwOverlayDecimate;
} VC4DISP_SETTINGS;

// Blit profiler (vc4prof.cpp): one table entry per kind of blit
typedef struct {
    BYTE  kind;                 // PROF_xxx in vc4prof.cpp
    BYTE  fStretch;
    BYTE  srcBpp;
    BYTE  dstBpp;
    BYTE  fScreen;              // destination is the primary surface
    BYTE  fDriver;              // one of vc4disp's routines ran it
    WORD  rop;
} VC4_PROF_KEY;

typedef struct {
    VC4_PROF_KEY key;
    DWORD     count;
    ULONGLONG pixels;
    DWORD     us;
} VC4_PROF_ENTRY;

#define VC4_PROF_MAX    32

// Windows Mobile RawFrameBufferInfo (GETRAWFRAMEBUFFER escape output)
typedef struct {
    WORD  wFormat;
    WORD  wBPP;
    VOID *pFramePointer;
    int   cxStride;
    int   cyStride;
    int   cxPixels;
    int   cyPixels;
} VC4_RAWFRAMEBUFFERINFO;

// One BCM2835 DMA control block (32-byte aligned)
typedef struct {
    DWORD ti;           // transfer information
    DWORD src;          // source bus address
    DWORD dst;          // destination bus address
    DWORD len;          // transfer length in bytes
    DWORD stride;       // 2D strides (unused: one block per row)
    DWORD next;         // bus address of the next block, 0 = last
    DWORD reserved[2];
} VC4_DMA_CB;

// Who owns the overlay plane (m_dwOvlUser)
#define OVL_USER_NONE               0
#define OVL_USER_ESCAPE             1   // VC4OVL_ESCAPE (ovltest)
#define OVL_USER_DDRAW              2   // DirectDraw overlay surfaces

// CE ARM static mappings: uncached view = cached view + 0x20000000
#define VC4DISP_STATIC_CACHED       0x80000000
#define VC4DISP_STATIC_UNCACHED     0xA0000000
#define VC4DISP_STATIC_MASK         0xE0000000
#define VC4DISP_STATIC_UNCACHED_OFS 0x20000000

//------------------------------------------------------------------------------

class Vc4OvlSurf;

// vc4overlay.cpp: TRUE while the process exists
BOOL Vc4IsProcessAlive(DWORD dwProcessId);

// DDGPE (DirectDraw-capable GPE, ddgpe.lib). Without DirectDraw in the OS
// design it behaves exactly like the GPE driver it was; with it, GWES calls
// HALInit (vc4hal.cpp) and DirectDraw uses the framebuffer as its primary.
class Vc4GPE : public DDGPE
{

public:
    Vc4GPE(const VC4DISP_SETTINGS *pSettings);
    virtual ~Vc4GPE();

    virtual int InVBlank();
    virtual int NumModes();

    virtual SCODE SetPalette(const PALETTEENTRY*, WORD, WORD);

    virtual SCODE AllocSurface(GPESurf**, int, int, EGPEFormat, int);
    virtual SCODE AllocSurface(DDGPESurf**, int, int, EGPEFormat,
        EDDGPEPixelFormat, int);

    // vc4hal.cpp: DirectDraw's own view of the framebuffer (its one video
    // memory block), Lock pointer translation into it, and the cache rule
    // once a client may write it
    VOID DdFbViewInit(DWORD dwFbPhys, DWORD cb);

    // vc4disp.cpp: physical address of the framebuffer, 0 = unknown
    DWORD FrameBufferPhys(ULONG ulFrame, DWORD cb);
    BYTE *FrameBufferCachedView(DWORD dwFbPhys, DWORD cb);
    VOID GetVirtualVideoMemory(ULONG *pVirtualBase, ULONG *pSize);
    VOID *DdLockPointer(DDGPESurf *pSurf, VOID *p);
    VOID DirectDrawOpened();

    // vc4vidmem.cpp: off-screen video memory heap for DirectDraw surfaces
    SCODE VidMemAllocSurface(DDGPESurf **ppSurf, int width, int height,
        EGPEFormat format, EDDGPEPixelFormat pixelFormat);
    VOID VidMemFree(SurfaceHeap *pNode);
    DWORD VidMemConfiguredBytes() { return m_cbVidMemCfg; }

    // vc4ddovl.cpp: DirectDraw overlay on the HVS plane (the escape's engine).
    // fKey: destination colour key dwKey (screen pixel format) through the
    // cutout plane; fKeyPrimary: the key is the primary's (DDOVER_KEYDEST),
    // so a later SetColorKey on the primary changes it (DdSetDestKey)
    HRESULT DdOverlayShow(Vc4OvlSurf *pSurf, const RECT *prcSrc,
        const RECT *prcDst, BOOL fKey, BOOL fKeyPrimary, DWORD dwKey);
    HRESULT DdOverlayUpdate(Vc4OvlSurf *pSurf, const RECT *prcSrc,
        const RECT *prcDst, BOOL fKey, BOOL fKeyPrimary, DWORD dwKey);
    HRESULT DdOverlayHide();
    HRESULT DdOverlayFlip(Vc4OvlSurf *pTarget);
    HRESULT DdOverlayMove(LONG x, LONG y);
    BOOL DdOverlaySurfaceGone(Vc4OvlSurf *pSurf);
    VOID DdSetDestKey(DWORD dwKey);
    BOOL DdGetDestKey(DWORD *pdwKey);
    BOOL CutoutEnabled() { return m_fCutEnabled; }
    virtual SCODE Line(GPELineParms*, EGPEPhase);
    virtual SCODE BltPrepare(GPEBltParms*);
    virtual SCODE BltComplete(GPEBltParms*);

    virtual SCODE GetModeInfo(GPEMode*, int);
    virtual SCODE SetMode(int, HPALETTE*);
    virtual SCODE SetPointerShape(GPESurf*, GPESurf*, int, int, int, int);
    virtual SCODE MovePointer(int, int);

    virtual VOID PowerHandler(BOOL bOff);

    virtual ULONG DrvEscape(SURFOBJ *pso, ULONG iEsc, ULONG cjIn, PVOID pvIn,
        ULONG cjOut, PVOID pvOut);

private:

    // Actual mode info (width, height, bpp, frequency, and format)
    GPEMode m_gpeMode;

    // Framebuffer: TRUE when drawing goes through the cached view, so every
    // write to the primary surface must be followed by FlushRect
    BOOL   m_fCachedFb;

    // TRUE: BltPrepare may route blits to the routines in vc4blt.cpp
    BOOL   m_fDriverBlt;
    BOOL   m_fDriverAlpha;          // ... including the alpha blends

    // Blit profiler (vc4prof.cpp); m_dwProfIntervalUs 0 = off
    DWORD  m_dwProfIntervalUs;
    volatile DWORD *m_pProfTimer;   // BCM2835 system timer (1 MHz)
    DWORD  m_dwProfPeriodStart;
    DWORD  m_dwProfStart;
    DWORD  m_dwProfPixels;
    BOOL   m_fProfTiming;           // a blit between ProfBegin and ProfEnd
    VC4_PROF_KEY m_profKey;
    VC4_PROF_ENTRY m_prof[VC4_PROF_MAX];
    DWORD  m_nProf;
    VOID ProfInit(DWORD dwIntervalSec);
    VOID ProfDeinit();
    SCODE (GPE::*m_pfnProfBlt)(GPEBltParms *);  // the routine ProfBlt wraps
    VOID ProfBegin(GPEBltParms *pParms);
    VOID ProfEnd(GPEBltParms *pParms);
    VOID ProfReport(DWORD dwPeriodUs);
    SCODE ProfBlt(GPEBltParms *pParms);

    // Software cursor
    BOOL   m_cursorDisabled;
    BOOL   m_cursorVisible;
    BOOL   m_cursorForcedOff;
    RECTL  m_cursorRect;
    POINTL m_cursorSize;
    POINTL m_cursorHotspot;
    UCHAR* m_cursorStore;
    UCHAR* m_cursorXor;
    UCHAR* m_cursorAnd;

    // Hardware cursor (vc4cursor.cpp): enabled by the registry, active while
    // the firmware shows the current shape (the software cursor is then off)
    BOOL   m_fHwCursorEnabled;
    BOOL   m_fHwCursorActive;
    BOOL   m_fHwCursorLogged;
    DWORD* m_pHwCursorBuf;
    DWORD  m_dwHwCursorBus;

    // Mailbox thread (vc4mbox.cpp): MovePointer and the overlay only queue
    // their newest state; the thread sends it to the firmware through the
    // OAL's asynchronous mailbox path (one message can be pending, so both
    // share one thread and one message). Cursor moves go out at most once
    // per m_dwCursorIntervalMs, plane updates at once. m_csMbox guards the
    // queued cursor and overlay state.
    CRITICAL_SECTION m_csMbox;
    HANDLE m_hMboxThread;
    HANDLE m_hMboxEvent;
    BOOL   m_fMboxExit;
    DWORD* m_pMboxMsg;              // property message, uncached
    DWORD  m_dwMboxMsgBus;
    BOOL   m_fMailboxAsync;         // OAL asynchronous mailbox path usable
    volatile DWORD *m_pSysTimer;    // BCM2835 system timer (1 MHz)

    // Cursor state queued for the mailbox thread
    BOOL   m_fCursorPending;
    BOOL   m_fCursorVisible;
    int    m_xCursor;
    int    m_yCursor;
    BOOL   m_fHwCursorFailed;
    DWORD  m_dwCursorIntervalMs;
    DWORD  m_dwCursorLastMs;        // GetTickCount of the last cursor send
    DWORD  m_nCursorMoves;          // statistics since the last log line
    DWORD  m_nCursorCalls;
    DWORD  m_dwCursorUsTotal;
    DWORD  m_dwCursorUsMax;

    // Video overlay (vc4overlay.cpp): one YUV image on an HVS plane
    CRITICAL_SECTION m_csOvl;       // serializes the overlay escape calls
    BOOL   m_fOverlayEnabled;       // registry Overlay
    BOOL   m_fOvlDisplayKnown;      // display id and layer queried
    DWORD  m_dwOvlDisplay;          // firmware display id (2 = HDMI)
    int    m_ovlLayer;              // one above the framebuffer
    BOOL   m_fOvlCreated;
    DWORD  m_dwOvlFourCC;
    DWORD  m_dwOvlWidth;
    DWORD  m_dwOvlHeight;
    DWORD  m_dwOvlBuffers;
    DWORD  m_dwOvlPitch;
    DWORD  m_dwOvlChromaPitch;
    DWORD  m_dwOvlOffset[3];        // memory order (see vc4ovl.h)
    DWORD  m_dwOvlFrameBytes;       // per buffer, page aligned
    BYTE*  m_pOvlMem;               // all buffers, uncached
    DWORD  m_dwOvlBus;
    DWORD  m_cbOvlMem;
    DWORD  m_dwOvlOwner;            // process id of the creator
    BYTE*  m_pOvlOwnerVa;           // mapping in that process
    DWORD  m_dwOvlUser;             // OVL_USER_xxx: who owns the plane
    BOOL   m_fOvlShow;
    RECT   m_rcOvlSrc;
    RECT   m_rcOvlDst;
    DWORD  m_dwOvlShown;            // escape: buffer on screen (last queued)
    BOOL   m_fOvlExternal;          // escape: the caller's buffers (no m_pOvlMem)
    BOOL   m_fOvlWatchRunning;      // owner watch thread (m_csOvl)

    // Plane image (OverlayBuildTag): planar 4:2:0, set by the escape's
    // CREATE/FLIP or by DirectDraw's UpdateOverlay/Flip
    DWORD  m_dwOvlBusY;
    DWORD  m_dwOvlBusU;
    DWORD  m_dwOvlBusV;
    DWORD  m_dwPlaneWidth;
    DWORD  m_dwPlaneHeight;
    DWORD  m_dwPlanePitch;
    Vc4OvlSurf *m_pOvlDdSurf;   // DirectDraw: surface on screen
    BOOL   m_fOvlPending;           // plane state waits for the thread
    DWORD  m_dwOvlSeqQueued;
    volatile DWORD m_dwOvlSeqDone;
    HANDLE m_hOvlDoneEvent;
    DWORD  m_nOvlCalls;             // statistics since the last log line
    DWORD  m_dwOvlUsTotal;
    DWORD  m_dwOvlUsMax;

    // UI plane (vc4uiplane.cpp): an application's ARGB plane above the
    // video overlay. Guarded like the overlay: m_csOvl for the escape,
    // m_csMbox for the state the mailbox thread reads. Shares the overlay's
    // sequence numbers and done event.
    BOOL   m_fUiCreated;
    DWORD  m_dwUiWidth;
    DWORD  m_dwUiHeight;
    DWORD  m_dwUiBuffers;
    DWORD  m_dwUiPitch;
    DWORD  m_dwUiFrameBytes;        // per buffer, page aligned
    BYTE*  m_pUiMem;                // all buffers, cached
    DWORD  m_dwUiBus;
    DWORD  m_cbUiMem;
    DWORD  m_dwUiOwner;             // process id of the creator
    BYTE*  m_pUiOwnerVa;            // mapping in that process
    BOOL   m_fUiShow;
    RECT   m_rcUiSrc;
    RECT   m_rcUiDst;
    DWORD  m_dwUiAlpha;
    DWORD  m_dwUiShown;             // buffer on screen (last queued)
    BOOL   m_fUiPending;            // UI plane state waits for the thread

    // Cutout plane (vc4cutout.cpp): an ARGB copy of the desktop over the
    // video overlay's destination, transparent where the desktop has the
    // colour key. Three lock domains: m_csOvl (overlay callers: the wanted
    // key state), m_csCut (conversion passes: the buffer contents and the
    // rectangle kept converted, also taken by FlushRect), m_csMbox (the
    // plane state the mailbox thread sends). Order m_csOvl, m_csCut,
    // m_csMbox; the mailbox thread never takes m_csCut.
    BOOL   m_fCutEnabled;           // registry Cutout
    BOOL   m_fCutAllocFailed;       // logged once
    DWORD* m_pCutMem;               // screen-sized ARGB image, uncached
    DWORD  m_dwCutBus;
    DWORD  m_cbCutMem;
    DWORD  m_dwCutPitch;            // bytes
    DWORD  m_dwCutWidth;            // image size (the screen's)
    DWORD  m_dwCutHeight;
    BOOL   m_fOvlKeyed;             // m_csOvl: the overlay wants the key
    BOOL   m_fOvlKeyPrimary;        // ... and it is the primary's key
    DWORD  m_dwOvlKey;
    BOOL   m_fDdDestKeySet;         // m_csOvl: SetColorKey(DESTOVERLAY) seen
    DWORD  m_dwDdDestKey;
    CRITICAL_SECTION m_csCut;
    volatile BOOL m_fCutOn;         // m_csCut: m_rcCut is kept converted
    RECT   m_rcCut;
    DWORD  m_dwCutKey;
    DWORD  m_nCutStatUpdates;       // m_csCut: CutoutDirty statistics
    DWORD  m_dwCutStatPixels;
    DWORD  m_dwCutStatUs;
    BOOL   m_fCutWant;              // m_csOvl: plane wanted at m_rcCutWant
    RECT   m_rcCutWant;
    BOOL   m_fCutPlaneOn;           // m_csMbox: queued plane state
    RECT   m_rcCutPlane;
    BOOL   m_fCutPending;           // cutout plane state waits for the thread
    DWORD  m_dwCutOffSeq;           // message that took the plane off

    // DMA blits (vc4dma.cpp): ready once DmaInit has set up the channel
    BOOL   m_fDmaEnabled;
    BOOL   m_fDmaReady;
    BOOL   m_fDmaCopy;
    DWORD  m_dwDmaMinPixels;
    DWORD  m_dwDmaBurst;
    DWORD  m_dwDmaBusOffset;
    volatile DWORD *m_pDmaRegs;     // DMA controller page (0x20007000)
    volatile DWORD *m_pDmaChan;     // our channel's registers
    VC4_DMA_CB *m_pDmaCb;           // control blocks, uncached
    DWORD  m_dwDmaCbBus;
    DWORD  m_nDmaCbMax;
    volatile DWORD *m_pDmaFill;     // fill pattern (VC4_DMA_FILL_BYTES), uncached
    DWORD  m_dwDmaFillBus;
    DWORD  m_dwFbBus;               // framebuffer bus address
    DWORD  m_dwFbPhys;              // framebuffer ARM physical address, 0 = unknown
    BYTE  *m_pFbCachedView;         // own cached mapping (fb outside the static map)
    DWORD  m_dwFbCachedPhys;        // physical address and size it maps
    DWORD  m_cbFbCachedView;
    HANDLE m_hDmaEvent;
    BOOL   m_fDmaIntr;
    DWORD  m_nDmaLogged;            // DMA operations logged so far

    // RawFrameBuffer escape (vc4escape.cpp). m_fRawFbGiven: a process has a
    // direct pointer, so FlushRect must also invalidate
    BOOL   m_fRawFbEnabled;
    BOOL   m_fRawFbWriteCombine;
    BOOL   m_fRawFbGiven;

    // DirectDraw's uncached VirtualCopy view of the framebuffer (vc4hal.cpp)
    BYTE*  m_pDdFbView;
    DWORD  m_cbDdFbView;

    // Video memory heap (vc4vidmem.cpp); m_csVidMem guards the heap
    CRITICAL_SECTION m_csVidMem;
    DWORD  m_cbVidMemCfg;           // registry VideoMemoryMB in bytes
    BYTE*  m_pVidMem;               // committed block, NULL until first use
    SurfaceHeap *m_pVidHeap;
    DWORD  m_nVidSurfs;
    BOOL   m_fVidMemFailed;         // allocation failed once: do not retry
    BOOL   m_fVidMemFullLogged;
    BOOL VidMemCreate();
    VOID VidMemDeinit();

    // HVS overlay plane probe (vc4overlay.cpp)
    DWORD  m_dwOverlayProbe;        // 0 none, 1 YUV probe, 2 ARGB probe
    BOOL   m_fOverlayProbeStarted;

    // Vertical decimation of a strongly downscaled overlay (OverlayBuildTag)
    DWORD  m_dwOvlDecimateMax;      // registry OverlayDecimate (1 = off)
    DWORD  m_dwOvlDecimateLast;     // factor last sent, for the log line

    // Helper functions
    UINT8* QueryModeInfo(int modeNumber);
    VOID FlushRect(const RECTL *pRect);

    // vc4blt.cpp
    VOID SelectDriverBlt(GPEBltParms *pParms);
    SCODE BltCopy32To565(GPEBltParms *pParms);
    SCODE BltCopy24To565(GPEBltParms *pParms);
    SCODE BltInvert16(GPEBltParms *pParms);
    SCODE BltAlpha32To565(GPEBltParms *pParms);
    SCODE BltAlpha565To565(GPEBltParms *pParms);
    // 32 bpp screen (BSP_VID32)
    VOID SelectDriverBlt32(GPEBltParms *pParms);
    SCODE BltInvert32(GPEBltParms *pParms);
    SCODE BltCopy24To32(GPEBltParms *pParms);
    SCODE BltCopy565To32(GPEBltParms *pParms);
    SCODE BltTrans32To32(GPEBltParms *pParms);
    SCODE BltAlphaTo32(GPEBltParms *pParms);

    // vc4mbox.cpp
    BOOL MailboxTags(DWORD *pTags, DWORD cbTags);
    BOOL MailboxGetValue(DWORD dwTag, DWORD dwIn, DWORD *pdwValue);
    BOOL MboxInit();
    VOID MboxDeinit();
    VOID MboxWake();
    BOOL MboxSend(DWORD cbMsg);
    VOID MboxThread();
    static DWORD WINAPI MboxThreadProc(LPVOID pContext);

    // vc4cursor.cpp
    BOOL HwCursorInit();
    BOOL HwSetPointerShape(GPESurf *pMask, int xHotspot, int yHotspot,
        int xSize, int ySize);
    VOID HwQueuePointerState(BOOL fVisible, int x, int y);
    DWORD HwBuildCursorTag(DWORD *pTag, BOOL fVisible, int x, int y);

    // vc4dma.cpp
    VOID DmaInit();
    VOID DmaDeinit();
    BOOL DmaRun(DWORD nCb);
    VOID DmaDisable(LPCWSTR pszReason, DWORD dwCs, DWORD dwDebug);
    BOOL DmaSelect(GPEBltParms *pParms);
    SCODE BltDmaCopy(GPEBltParms *pParms);
    SCODE BltDmaFill(GPEBltParms *pParms);

    // vc4escape.cpp
    BOOL GetRawFrameBuffer(VC4_RAWFRAMEBUFFERINFO *pInfo);
    VOID CursorOn();
    VOID CursorOff();
    SCODE WrappedEmulatedLine(GPELineParms*);

    // vc4overlay.cpp
    ULONG OverlayEscape(ULONG cjIn, PVOID pvIn, ULONG cjOut, PVOID pvOut);
    BOOL OverlayCreate(DWORD dwFourCC, DWORD dwWidth, DWORD dwHeight,
        DWORD dwBuffers, BYTE **ppFrames);
    BOOL OverlayCreateExternal(DWORD dwFourCC, DWORD dwWidth, DWORD dwHeight,
        DWORD dwPitch);
    BOOL OverlayTakeOver(DWORD dwCaller);
    VOID OverlayStartWatch();
    static DWORD WINAPI OverlayWatchThreadProc(LPVOID pContext);
    VOID OverlayWatch();
    VOID OverlayDestroy();
    DWORD OverlayQueueLocked();
    BOOL OverlayWait(DWORD dwSeq, DWORD dwTimeoutMs);
    DWORD OverlayBuildTag(DWORD *pTag);
    VOID OverlayFillInfo(VC4OVL_INFO *pInfo);
    VOID OverlayDisplayInit();
    VOID OverlayEscapeBufferLocked(DWORD dwBuffer);

    // vc4uiplane.cpp
    ULONG UiEscape(const VC4OVL_REQUEST *pReq, BOOL fHasAlpha,
        VC4OVL_INFO *pInfo, DWORD dwCaller);
    BOOL UiCreate(DWORD dwWidth, DWORD dwHeight, DWORD dwBuffers);
    VOID UiDestroy();
    DWORD UiQueueLocked();
    DWORD UiBuildTag(DWORD *pTag);
    VOID UiFillInfo(VC4OVL_INFO *pInfo, DWORD dwCaller);

    // vc4cutout.cpp
    VOID CutoutPrepare(BOOL fKey, BOOL fKeyPrimary, DWORD dwKey,
        const RECT *prcDst);
    VOID CutoutQueueLocked(DWORD dwSeq);
    DWORD CutoutBuildTag(DWORD *pTag);
    VOID CutoutReleaseIdle();
    VOID CutoutDirty(const RECTL *pRect);
    BOOL CutoutAlloc();
    VOID CutoutConvert(const RECT *prc);
    VOID CutoutConvertNew(const RECT *prcNew, const RECT *prcOld);
    VOID OverlayProbeStart();
    VOID OverlayProbe();
    VOID OverlayArgbProbe();
    VOID OverlayFbAlphaProbe();
    VOID FbProbePatches(int x0, int y0, int w, int h);
    static DWORD WINAPI OverlayProbeThreadProc(LPVOID pContext);
};

//------------------------------------------------------------------------------
//
//  Vc4OvlSurf (vc4ddovl.cpp): a DirectDraw YV12 overlay surface. Its own
//  physically contiguous uncached buffer, mapped into the creating process
//  with VirtualAllocCopyEx (each page referenced, like SMDK6410's PACSurf),
//  so Buffer() and Lock pointers are that process's addresses. Not in video
//  memory as far as DirectDraw is concerned.
//
class Vc4OvlSurf : public DDGPESurf
{
public:
    static SCODE Create(int width, int height, EDDGPEPixelFormat pixelFormat,
        DDGPESurf **ppSurf);
    virtual ~Vc4OvlSurf();

    DWORD m_dwBusY;         // plane bus addresses (uncached alias)
    DWORD m_dwBusU;
    DWORD m_dwBusV;
    DWORD m_dwPitch;        // luma pitch; chroma pitch is half

private:
    Vc4OvlSurf(int width, int height, BYTE *pBits, int stride,
        EDDGPEPixelFormat pixelFormat);

    BYTE  *m_pKernel;       // AllocPhysMem view
    DWORD  m_cbAlloc;
    DWORD  m_dwOwner;       // process the buffer is mapped into (0 = ours)
    BYTE  *m_pOwnerVa;
};

//------------------------------------------------------------------------------

#endif
