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
//  File:  vc4disp.cpp
//
//  VideoCore IV display driver for the BCM2835 (CEonPi), GPE based.
//
//  D0: a cleaned-up copy of raspiBasic_ddi (the Microsoft HALFlat sample).
//  The OAL owns the framebuffer: it allocates it through the mailbox at boot
//  (src\Common\VidConDebugOut\video.cpp) and describes it as the single mode
//  returned by IOCTL_HAL_DDI (src\oal\oallib\ddi.c). The phFrameBase field
//  carries the kernel's uncached static virtual address (0xA0000000 | pa),
//  not a physical address. All drawing is GPE software emulation with a
//  software cursor.
//
//  D1: GDI reads the screen back for scrolling, window moves, ROPs, alpha and
//  the cursor, and uncached reads are very slow on the ARM1176. So the driver
//  draws through the cached static view (0x80000000 | pa, the OAL address
//  table maps all RAM) and cleans the D-cache over the touched rows after
//  every blit, line and cursor update, so the VideoCore scans out current
//  pixels. Nothing else writes the framebuffer once SetMode has stopped the
//  OAL console, so the cached copy never goes stale. Registry value
//  CachedFrameBuffer=0 restores the old uncached drawing (for comparison).
//
//  V2a: the driver is a DDGPE (ddgpe.lib) so DirectDraw can run on it; the
//  primary surface is a DDGPESurf and vc4hal.cpp is the DirectDraw HAL. With
//  no DirectDraw in the OS design nothing changes for GDI.
//
//  Changes from raspiBasic_ddi: no MmUnmapIoSpace on a buffer that was never
//  mapped, the mode-info buffer is no longer leaked by SetMode and is zeroed
//  (the colour masks were read from uninitialised memory for 24/32 bpp), and
//  the disabled DMA blit code is gone.
//
#define DDI 1
#include <windows.h>
#include <types.h>
#include <winddi.h>
#include <gpe.h>
#include <emul.h>
#include <ceddk.h>
#include <pkfuncs.h>
#include <ddhal.h>
#include <genblt.h>
#include <image_cfg.h>
#include "vc4disp.h"

//------------------------------------------------------------------------------
// Debug Zones

INSTANTIATE_GPE_ZONES(0x0003, "vc4disp", "PDD", "Unused")

//------------------------------------------------------------------------------
// Static variables

static GPE *g_pGPE;
static ULONG g_bitMasks[] = { 0, 0, 0 };

//------------------------------------------------------------------------------
// External functions and data

BOOL APIENTRY GPEEnableDriver(
   ULONG version, ULONG cj, DRVENABLEDATA *pData, ENGCALLBACKS *pCallbacks
);

// gpe.lib (emulrotate, fastblt.cpp): enables Microsoft's optimized software
// blits (FastBltSelect) for 32 bpp -> RGB565 copies, 16 bpp transparent
// copies and 32/16 bpp -> RGB565 alpha blends. Off by default in gpe.lib.
extern BOOL g_fUseFastBlt;

// gpe.lib (genblt): the CPU-specific GeneratedBlt functions; a NULL code
// generator means GeneratedBltSelect never engages
extern GenBltCpuFuncs g_CpuFuncs;

//------------------------------------------------------------------------------
//
//  Function:  ReadRegDword
//
//  Reads a DWORD value from an open key, or returns dwDefault.
//
static DWORD ReadRegDword(HKEY hKey, LPCWSTR pszName, DWORD dwDefault)
{
    DWORD dwType, dwSize, dwValue;

    if (hKey == NULL) return dwDefault;
    dwSize = sizeof(dwValue);
    if (RegQueryValueEx(
            hKey, pszName, NULL, &dwType, (LPBYTE)&dwValue, &dwSize
        ) != ERROR_SUCCESS || dwType != REG_DWORD
    ) {
        return dwDefault;
    }
    return dwValue;
}

//------------------------------------------------------------------------------
//
//  Function:  DisplayInit
//
//  GWES calls this once before any other call into the driver.
//
BOOL DisplayInit(LPCTSTR pszInstance, DWORD monitors)
{
    HKEY hKey = NULL;
    VC4DISP_SETTINGS settings;
    DWORD dwFastBlt;

    DEBUGMSG(GPE_ZONE_PDD, (
        L"+DisplayInit(%s, %d)\r\n", pszInstance, monitors
    ));

    // Driver settings from the instance key GWES passes (the display
    // candidate), or our own key
    if (RegOpenKeyEx(
            HKEY_LOCAL_MACHINE,
            (pszInstance != NULL) ? pszInstance : VC4DISP_REG_KEY,
            0, 0, &hKey
        ) != ERROR_SUCCESS
    ) {
        hKey = NULL;
    }
    settings.fCachedFb = ReadRegDword(hKey, VC4DISP_REG_CACHEDFB, 1) != 0;
    dwFastBlt = ReadRegDword(hKey, VC4DISP_REG_FASTBLT, 1);
    settings.fDriverBlt = ReadRegDword(hKey, VC4DISP_REG_DRIVERBLT, 1) != 0;
    settings.fHwCursor = ReadRegDword(hKey, VC4DISP_REG_HWCURSOR, 1) != 0;
    settings.dwHwCursorInterval = ReadRegDword(hKey, VC4DISP_REG_HWCURSORINTERVAL, 8);
    // DMA fills with single transfers: verified; copies and bursts are not
    settings.fDmaBlt = ReadRegDword(hKey, VC4DISP_REG_DMABLT, 1) != 0;
    settings.fDmaCopy = ReadRegDword(hKey, VC4DISP_REG_DMACOPY, 0) != 0;
    settings.fRawFb = ReadRegDword(hKey, VC4DISP_REG_RAWFB, 1) != 0;
    settings.fRawFbWriteCombine = ReadRegDword(hKey, VC4DISP_REG_RAWFBWC, 1) != 0;
    settings.dwOverlayProbe = ReadRegDword(hKey, VC4DISP_REG_OVERLAYPROBE, 0);
    settings.fOverlay = ReadRegDword(hKey, VC4DISP_REG_OVERLAY, 1) != 0;
    settings.dwDmaMinPixels = ReadRegDword(hKey, VC4DISP_REG_DMAMINPIXELS, 16384);
    // Burst 8 lost the HDMI signal (bus offset 0x40000000) or hung the
    // system (0xC0000000) on a Pi 1 B; single transfers (0) work
    settings.dwDmaBurst = ReadRegDword(hKey, VC4DISP_REG_DMABURST, 0) & 0xF;
    settings.dwDmaBusOffset = ReadRegDword(hKey, VC4DISP_REG_DMABUSOFFSET,
                                             RASPI_DMA_BUS_OFFSET);
    settings.dwVideoMemoryMB = ReadRegDword(hKey, VC4DISP_REG_VIDEOMEMORYMB, 32);
    if (settings.dwVideoMemoryMB > 256) settings.dwVideoMemoryMB = 256;
    // Off by default until tested on hardware (gdibench AlphaC/AlphaP)
    settings.fDriverAlpha = ReadRegDword(hKey, VC4DISP_REG_DRIVERALPHA, 0) != 0;
    settings.dwBltProfileSec = ReadRegDword(hKey, VC4DISP_REG_BLTPROFILE, 0);
    settings.fCutout = ReadRegDword(hKey, VC4DISP_REG_CUTOUT, 1) != 0;
    settings.dwOverlayDecimate = ReadRegDword(hKey, VC4DISP_REG_OVERLAYDECIMATE, 8);
    if (hKey != NULL) RegCloseKey(hKey);

    // Must be set before the first blit
    g_fUseFastBlt = (dwFastBlt != 0);

    // The GPE constructor runs GenBltInitialize
    g_pGPE = new Vc4GPE(&settings);

    RETAILMSG(1, (L"vc4disp: FastBlt %s, DriverBlt %s, DriverAlpha %s, HwCursor %s, GenBlt code generator %s\r\n",
        g_fUseFastBlt ? L"on" : L"off",
        settings.fDriverBlt ? L"on" : L"off",
        settings.fDriverAlpha ? L"on" : L"off",
        settings.fHwCursor ? L"on" : L"off",
        (g_CpuFuncs.pfnPCodeToCpuCode != NULL) ? L"on" : L"off"
    ));

    DEBUGMSG(GPE_ZONE_PDD, (L"-DisplayInit(rc = %d)\r\n", g_pGPE != NULL));
    return (g_pGPE != NULL);
}

//------------------------------------------------------------------------------
//
//  Function:  DrvEnableDriver
//
BOOL DrvEnableDriver(
    ULONG version, ULONG cj, DRVENABLEDATA *pData, ENGCALLBACKS *pCallbacks
) {
    return GPEEnableDriver(version, cj, pData, pCallbacks);
}

//------------------------------------------------------------------------------
//
//  Function:  DrvGetMasks
//
ULONG *APIENTRY DrvGetMasks(DHPDEV dhpdev)
{
    return g_bitMasks;
}

//------------------------------------------------------------------------------
// RegisterDDHALAPI and GetDDGPE come from ddgpe.lib; HALInit (exported in
// vc4disp.def) too, and it calls buildDDHALInfo in vc4hal.cpp.

//------------------------------------------------------------------------------
//
//  Function:  GetGPE
//
GPE* GetGPE()
{
    return g_pGPE;
}

//------------------------------------------------------------------------------
//
//  Constructor
//
Vc4GPE::Vc4GPE(const VC4DISP_SETTINGS *pSettings)
{
    m_pPrimarySurface = NULL;
    memset(&m_gpeMode, 0, sizeof(m_gpeMode));
    m_fCachedFb = pSettings->fCachedFb;
    m_fDriverBlt = pSettings->fDriverBlt;
    m_fDriverAlpha = pSettings->fDriverAlpha;
    ProfInit(pSettings->dwBltProfileSec);
    m_cursorVisible = FALSE;
    m_cursorDisabled = TRUE;
    m_cursorForcedOff = FALSE;
    memset(&m_cursorRect, 0, sizeof(m_cursorRect));
    memset(&m_cursorSize, 0, sizeof(m_cursorSize));
    memset(&m_cursorHotspot, 0, sizeof(m_cursorHotspot));
    m_cursorStore = NULL;
    m_cursorXor = NULL;
    m_cursorAnd = NULL;
    m_fHwCursorEnabled = pSettings->fHwCursor;
    m_fHwCursorActive = FALSE;
    m_fHwCursorLogged = FALSE;
    m_pHwCursorBuf = NULL;
    m_dwHwCursorBus = 0;
    InitializeCriticalSection(&m_csMbox);
    m_hMboxThread = NULL;
    m_hMboxEvent = NULL;
    m_fMboxExit = FALSE;
    m_pMboxMsg = NULL;
    m_dwMboxMsgBus = 0;
    m_fMailboxAsync = TRUE;
    m_pSysTimer = NULL;
    m_fCursorPending = FALSE;
    m_fCursorVisible = FALSE;
    m_xCursor = 0;
    m_yCursor = 0;
    m_fHwCursorFailed = FALSE;
    m_dwCursorIntervalMs = pSettings->dwHwCursorInterval;
    m_dwCursorLastMs = 0;
    m_nCursorMoves = 0;
    m_nCursorCalls = 0;
    m_dwCursorUsTotal = 0;
    m_dwCursorUsMax = 0;
    InitializeCriticalSection(&m_csOvl);
    m_fOverlayEnabled = pSettings->fOverlay;
    m_fOvlDisplayKnown = FALSE;
    m_dwOvlDisplay = 0;
    m_ovlLayer = 0;
    m_fOvlCreated = FALSE;
    m_dwOvlFourCC = 0;
    m_dwOvlWidth = 0;
    m_dwOvlHeight = 0;
    m_dwOvlBuffers = 0;
    m_dwOvlPitch = 0;
    m_dwOvlChromaPitch = 0;
    memset(m_dwOvlOffset, 0, sizeof(m_dwOvlOffset));
    m_dwOvlFrameBytes = 0;
    m_pOvlMem = NULL;
    m_dwOvlBus = 0;
    m_cbOvlMem = 0;
    m_dwOvlOwner = 0;
    m_pOvlOwnerVa = NULL;
    m_fOvlShow = FALSE;
    memset(&m_rcOvlSrc, 0, sizeof(m_rcOvlSrc));
    memset(&m_rcOvlDst, 0, sizeof(m_rcOvlDst));
    m_dwOvlShown = 0;
    m_fOvlExternal = FALSE;
    m_fOvlWatchRunning = FALSE;
    m_dwOvlUser = OVL_USER_NONE;
    m_dwOvlBusY = 0;
    m_dwOvlBusU = 0;
    m_dwOvlBusV = 0;
    m_dwPlaneWidth = 0;
    m_dwPlaneHeight = 0;
    m_dwPlanePitch = 0;
    m_pOvlDdSurf = NULL;
    m_fOvlPending = FALSE;
    m_dwOvlSeqQueued = 0;
    m_dwOvlSeqDone = 0;
    m_hOvlDoneEvent = NULL;
    m_nOvlCalls = 0;
    m_dwOvlUsTotal = 0;
    m_dwOvlUsMax = 0;
    m_fUiCreated = FALSE;
    m_dwUiWidth = 0;
    m_dwUiHeight = 0;
    m_dwUiBuffers = 0;
    m_dwUiPitch = 0;
    m_dwUiFrameBytes = 0;
    m_pUiMem = NULL;
    m_dwUiBus = 0;
    m_cbUiMem = 0;
    m_dwUiOwner = 0;
    m_pUiOwnerVa = NULL;
    m_fUiShow = FALSE;
    memset(&m_rcUiSrc, 0, sizeof(m_rcUiSrc));
    memset(&m_rcUiDst, 0, sizeof(m_rcUiDst));
    m_dwUiAlpha = 255;
    m_dwUiShown = 0;
    m_fUiPending = FALSE;
    m_fCutEnabled = pSettings->fCutout;
    m_dwOvlDecimateMax = pSettings->dwOverlayDecimate;
    if (m_dwOvlDecimateMax < 1) m_dwOvlDecimateMax = 1;
    if (m_dwOvlDecimateMax > 8) m_dwOvlDecimateMax = 8;
    m_dwOvlDecimateLast = 1;
    m_fCutAllocFailed = FALSE;
    m_pCutMem = NULL;
    m_dwCutBus = 0;
    m_cbCutMem = 0;
    m_dwCutPitch = 0;
    m_dwCutWidth = 0;
    m_dwCutHeight = 0;
    m_fOvlKeyed = FALSE;
    m_fOvlKeyPrimary = FALSE;
    m_dwOvlKey = 0;
    m_fDdDestKeySet = FALSE;
    m_dwDdDestKey = 0;
    InitializeCriticalSection(&m_csCut);
    m_fCutOn = FALSE;
    memset(&m_rcCut, 0, sizeof(m_rcCut));
    m_dwCutKey = 0;
    m_nCutStatUpdates = 0;
    m_dwCutStatPixels = 0;
    m_dwCutStatUs = 0;
    m_fCutWant = FALSE;
    memset(&m_rcCutWant, 0, sizeof(m_rcCutWant));
    m_fCutPlaneOn = FALSE;
    memset(&m_rcCutPlane, 0, sizeof(m_rcCutPlane));
    m_fCutPending = FALSE;
    m_dwCutOffSeq = 0;
    m_fDmaEnabled = pSettings->fDmaBlt;
    m_fDmaReady = FALSE;
    m_fDmaCopy = pSettings->fDmaCopy;
    m_dwDmaMinPixels = pSettings->dwDmaMinPixels;
    m_dwDmaBurst = pSettings->dwDmaBurst;
    m_dwDmaBusOffset = pSettings->dwDmaBusOffset;
    m_pDmaRegs = NULL;
    m_pDmaChan = NULL;
    m_pDmaCb = NULL;
    m_dwDmaCbBus = 0;
    m_nDmaCbMax = 0;
    m_pDmaFill = NULL;
    m_dwDmaFillBus = 0;
    m_dwFbBus = 0;
    m_dwFbPhys = 0;
    m_pFbCachedView = NULL;
    m_dwFbCachedPhys = 0;
    m_cbFbCachedView = 0;
    m_hDmaEvent = NULL;
    m_fDmaIntr = FALSE;
    m_nDmaLogged = 0;
    m_fRawFbEnabled = pSettings->fRawFb;
    m_fRawFbWriteCombine = pSettings->fRawFbWriteCombine;
    m_fRawFbGiven = FALSE;
    m_pDdFbView = NULL;
    m_cbDdFbView = 0;
    InitializeCriticalSection(&m_csVidMem);
    m_cbVidMemCfg = pSettings->dwVideoMemoryMB * 1024 * 1024;
    m_pVidMem = NULL;
    m_pVidHeap = NULL;
    m_nVidSurfs = 0;
    m_fVidMemFailed = FALSE;
    m_fVidMemFullLogged = FALSE;
    m_dwOverlayProbe = pSettings->dwOverlayProbe;
    m_fOverlayProbeStarted = FALSE;
}

//------------------------------------------------------------------------------
//
//  Destructor
//
Vc4GPE::~Vc4GPE()
{
    DmaDeinit();
    delete m_pPrimarySurface; m_pPrimarySurface = NULL;
    if (m_pFbCachedView != NULL) {
        VirtualFree(m_pFbCachedView, 0, MEM_RELEASE);
        m_pFbCachedView = NULL;
    }
    delete [] m_cursorStore; m_cursorStore = NULL;
    delete [] m_cursorXor; m_cursorXor = NULL;
    delete [] m_cursorAnd; m_cursorAnd = NULL;
    OverlayDestroy();
    UiDestroy();
    MboxDeinit();
    // Cutout image: only if the plane never showed it or was taken off
    // (otherwise left allocated, like an unconfirmed overlay hide)
    if (m_pCutMem != NULL && !m_fCutPlaneOn) {
        FreePhysMem(m_pCutMem);
        m_pCutMem = NULL;
    }
    if (m_pHwCursorBuf != NULL) {
        FreePhysMem(m_pHwCursorBuf);
        m_pHwCursorBuf = NULL;
    }
    if (m_hOvlDoneEvent != NULL) {
        CloseHandle(m_hOvlDoneEvent);
        m_hOvlDoneEvent = NULL;
    }
    if (m_pDdFbView != NULL) {
        VirtualFree(m_pDdFbView, 0, MEM_RELEASE);
        m_pDdFbView = NULL;
    }
    VidMemDeinit();
    ProfDeinit();
    DeleteCriticalSection(&m_csVidMem);
    DeleteCriticalSection(&m_csCut);
    DeleteCriticalSection(&m_csMbox);
    DeleteCriticalSection(&m_csOvl);
}

//------------------------------------------------------------------------------
//
//  Method:  QueryModeInfo
//
//  Asks the OAL for a mode description: a DDHAL_MODE_INFO followed by the
//  palette or colour-mask DWORDs. The first call has no output buffer and
//  returns the size needed. Returns a zeroed buffer the caller must delete [],
//  or NULL.
//
UINT8* Vc4GPE::QueryModeInfo(int modeNumber)
{
    ULONG commands[2], size = 0;
    UINT8 *pBuffer;

    commands[0] = DDHAL_COMMAND_GET_MODE_INFO;
    commands[1] = modeNumber;
    if (KernelIoControl(
            IOCTL_HAL_DDI, commands, sizeof(commands), NULL, 0, &size
        ) || GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        size < sizeof(DDHAL_MODE_INFO) + 3 * sizeof(ULONG)
    ) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::QueryModeInfo: "
            L"IOCTL_HAL_DDI!GET_MODE_INFO size query failed for mode %d\r\n",
            modeNumber
        ));
        return NULL;
    }

    pBuffer = new UINT8[size];
    if (pBuffer == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::QueryModeInfo: "
            L"Failed to allocate %d bytes\r\n", size
        ));
        return NULL;
    }
    memset(pBuffer, 0, size);

    if (!KernelIoControl(
        IOCTL_HAL_DDI, commands, sizeof(commands), pBuffer, size, &size
    )) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::QueryModeInfo: "
            L"IOCTL_HAL_DDI!GET_MODE_INFO failed for mode %d\r\n", modeNumber
        ));
        delete [] pBuffer;
        return NULL;
    }

    return pBuffer;
}

//------------------------------------------------------------------------------
//
//  Method:  NumModes
//
int Vc4GPE::NumModes()
{
    ULONG command;
    int count;

    command = DDHAL_COMMAND_GET_NUM_MODES;
    if (!KernelIoControl(
        IOCTL_HAL_DDI, &command, sizeof(command), &count, sizeof(count), NULL
    )) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::NumModes: "
            L"IOCTL_HAL_DDI!GET_NUM_MODES failed\r\n"
        ));
        count = 0;
    }

    return count;
}

//------------------------------------------------------------------------------
//
//  Method:  GetModeInfo
//
SCODE Vc4GPE::GetModeInfo(GPEMode* pMode, int modeNumber)
{
    UINT8 *pBuffer;
    DDHAL_MODE_INFO *pInfo;

    pBuffer = QueryModeInfo(modeNumber);
    if (pBuffer == NULL) return E_FAIL;

    pInfo = (DDHAL_MODE_INFO*)pBuffer;
    pMode->modeId    = pInfo->modeId;
    pMode->width     = pInfo->width;
    pMode->height    = pInfo->height;
    pMode->Bpp       = pInfo->bpp;
    pMode->frequency = pInfo->frequency;
    pMode->format    = (EGPEFormat)pInfo->format;

    delete [] pBuffer;
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  FrameBufferPhys
//
//  ARM physical address of the framebuffer at kernel VA ulFrame (cb bytes),
//  or 0 if unknown. In the static views (0x80000000 cached / 0xA0000000
//  uncached, physical 0-512 MB) it follows from the VA. A framebuffer above
//  512 MB (1 GB Pi 2/3) gets a dynamic static mapping (0xC...) from the OAL,
//  so the address comes from IOCTL_HAL_MY_GET_HARDWARE_POINTERS; an OAL
//  built before that IOCTL filled dwPhysFrameBuffer returns stack garbage,
//  hence the range check.
//
DWORD Vc4GPE::FrameBufferPhys(ULONG ulFrame, DWORD cb)
{
    MYHARDWAREPTRSTRUCT hw;
    DWORD dwSize = 0, pa;

    if ((ulFrame & 0xC0000000) == VC4DISP_STATIC_CACHED) {
        return ulFrame & 0x1FFFFFFF;
    }

    memset(&hw, 0, sizeof(hw));
    if (!KernelIoControl(IOCTL_HAL_MY_GET_HARDWARE_POINTERS, NULL, 0,
            &hw, sizeof(hw), &dwSize) || dwSize != sizeof(hw)
    ) {
        RETAILMSG(1, (L"vc4disp: framebuffer physical address query failed: "
            L"no DMA, DirectDraw or raw framebuffer\r\n"));
        return 0;
    }
    pa = hw.dwPhysFrameBuffer;

    // The OAL maps dynamically only what does not fit below 512 MB
    if (pa == 0 || (pa & (PAGE_SIZE - 1)) || pa >= 0x40000000 ||
        pa + cb <= 0x20000000 || (DWORD)hw.pFrameBuffer != ulFrame
    ) {
        RETAILMSG(1, (L"vc4disp: framebuffer physical address 0x%08x (va 0x%08x) "
            L"implausible, OAL too old? No DMA, DirectDraw or raw framebuffer\r\n",
            pa, (DWORD)hw.pFrameBuffer));
        return 0;
    }

    RETAILMSG(1, (L"vc4disp: fb va 0x%08x is physical 0x%08x\r\n", ulFrame, pa));
    return pa;
}

//------------------------------------------------------------------------------
//
//  Method:  FrameBufferCachedView
//
//  A cached kernel mapping of the framebuffer's physical pages, for a
//  framebuffer outside the static map (the OAL maps those uncached only).
//  The pages are VideoCore memory, not CE RAM, so VirtualCopy PAGE_PHYSICAL
//  is safe (the AllocPhysMem double-free trap does not apply; vc4hal.cpp
//  maps the same pages uncached for DirectDraw). Kept across mode changes
//  while the framebuffer stays put. NULL on failure (logged).
//
BYTE *Vc4GPE::FrameBufferCachedView(DWORD dwFbPhys, DWORD cb)
{
    VOID *pView;

    cb = (cb + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (m_pFbCachedView != NULL) {
        if (m_dwFbCachedPhys == dwFbPhys && m_cbFbCachedView >= cb) {
            return m_pFbCachedView;
        }
        VirtualFree(m_pFbCachedView, 0, MEM_RELEASE);
        m_pFbCachedView = NULL;
    }

    pView = VirtualAlloc(NULL, cb, MEM_RESERVE, PAGE_NOACCESS);
    if (pView == NULL) {
        RETAILMSG(1, (L"vc4disp: cached framebuffer view: VirtualAlloc "
            L"failed (%d)\r\n", GetLastError()));
        return NULL;
    }
    if (!VirtualCopy(pView, (VOID*)(dwFbPhys >> 8), cb,
            PAGE_READWRITE | PAGE_PHYSICAL)) {
        RETAILMSG(1, (L"vc4disp: cached framebuffer view: VirtualCopy "
            L"failed (%d)\r\n", GetLastError()));
        VirtualFree(pView, 0, MEM_RELEASE);
        return NULL;
    }
    m_pFbCachedView = (BYTE*)pView;
    m_dwFbCachedPhys = dwFbPhys;
    m_cbFbCachedView = cb;
    RETAILMSG(1, (L"vc4disp: cached framebuffer view 0x%08x for physical "
        L"0x%08x (%u bytes)\r\n", (DWORD)pView, dwFbPhys, cb));
    return m_pFbCachedView;
}

//------------------------------------------------------------------------------
//
//  Method:  SetMode
//
SCODE Vc4GPE::SetMode(int modeNumber, HPALETTE *pPalette)
{
    SCODE sc = S_OK;
    UINT8 *pBuffer = NULL;
    DDHAL_MODE_INFO *pInfo;
    ULONG commands[2], *pColors, ulFrame;

    pBuffer = QueryModeInfo(modeNumber);
    if (pBuffer == NULL) {
        sc = E_FAIL;
        goto cleanUp;
    }
    pInfo = (DDHAL_MODE_INFO*)pBuffer;

    // Ask the OAL to switch modes. Today this only stops the OAL's on-screen
    // debug console (and the boot splash) from drawing into the framebuffer.
    commands[0] = DDHAL_COMMAND_SET_MODE;
    commands[1] = modeNumber;
    if (!KernelIoControl(
        IOCTL_HAL_DDI, commands, sizeof(commands), NULL, 0, NULL
    )) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetMode: "
            L"IOCTL_HAL_DDI!SET_MODE failed for mode %d\r\n", modeNumber
        ));
        sc = E_FAIL;
        goto cleanUp;
    }

    // The framebuffer is the OAL's static mapping, nothing to unmap
    delete m_pPrimarySurface; m_pPrimarySurface = NULL;

    m_gpeMode.modeId    = pInfo->modeId;
    m_gpeMode.width     = pInfo->width;
    m_gpeMode.height    = pInfo->height;
    m_gpeMode.Bpp       = pInfo->bpp;
    m_gpeMode.frequency = pInfo->frequency;
    m_gpeMode.format    = (EGPEFormat)pInfo->format;
    m_pMode = &m_gpeMode;
    m_dwPhysicalModeID = modeNumber;    // DDGPE: mode of the DirectDraw primary
    m_nScreenWidth  = m_pMode->width;
    m_nScreenHeight = m_pMode->height;

    // phFrameBase holds the OAL's uncached virtual address (see file header)
    ulFrame = (ULONG)pInfo->phFrameBase;
    if (ulFrame == 0) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetMode: no frame buffer\r\n"));
        sc = E_FAIL;
        goto cleanUp;
    }

    // Physical address for DMA, DirectDraw and RawFrameBuffer mappings
    m_dwFbPhys = FrameBufferPhys(ulFrame, pInfo->frameStride * pInfo->height);

    // Draw through a cached view of the same memory when asked to: the
    // static cached twin when the framebuffer is in the static map (Pi 1),
    // else our own cached mapping of its physical pages (Pi 2/3: the
    // firmware puts it above 512 MB). Uncached (Strongly Ordered) reads cost
    // ~180 ns per pixel on the Pi 3, which made every GDI read and the
    // cutout conversion crawl.
    if (m_fCachedFb) {
        BYTE *pCached = NULL;

        if ((ulFrame & VC4DISP_STATIC_MASK) == VC4DISP_STATIC_UNCACHED) {
            pCached = (BYTE*)(ulFrame - VC4DISP_STATIC_UNCACHED_OFS);
        } else if (m_dwFbPhys != 0) {
            pCached = FrameBufferCachedView(m_dwFbPhys,
                pInfo->frameStride * pInfo->height);
        }
        if (pCached != NULL) {
            ulFrame = (ULONG)pCached;
            // Drop any lines a previous mode left in the cache
            CacheRangeFlush(NULL, 0, CACHE_SYNC_DISCARD);
        } else {
            RETAILMSG(1, (L"vc4disp: no cached view of fb 0x%08x, drawing "
                L"uncached\r\n", ulFrame
            ));
            m_fCachedFb = FALSE;
        }
    }

    // A DDGPESurf, so DirectDraw can use it as its primary surface
    m_pPrimarySurface = new DDGPESurf(
        m_pMode->width, m_pMode->height, (VOID*)ulFrame,
        pInfo->frameStride, m_pMode->format,
        EGPEFormatToEDDGPEPixelFormat[m_pMode->format]
    );
    if (m_pPrimarySurface == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetMode: "
            L"Can't allocate GPESurf for display surface\r\n"
        ));
        sc = E_OUTOFMEMORY;
        goto cleanUp;
    }

    // Palette: indexed, bit fields (16 bpp masks) or plain RGB
    pColors = (ULONG*)&pInfo[1];
    if (pInfo->paletteMode == PAL_INDEXED) {
        *pPalette = EngCreatePalette(
            pInfo->paletteMode, pInfo->entries, pColors, 0, 0, 0
        );
    } else if (pInfo->paletteMode == PAL_BITFIELDS) {
        *pPalette = EngCreatePalette(
            pInfo->paletteMode, 0, NULL, pColors[0], pColors[1], pColors[2]
        );
    } else {
        *pPalette = EngCreatePalette(pInfo->paletteMode, 0, NULL, 0, 0, 0);
    }
    if (*pPalette == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetMode: "
            L"Can't create palette (mode: %d, entries: %d)\r\n",
            pInfo->paletteMode, pInfo->entries
        ));
        sc = E_OUTOFMEMORY;
        goto cleanUp;
    }

    g_bitMasks[0] = pColors[0];
    g_bitMasks[1] = pColors[1];
    g_bitMasks[2] = pColors[2];

    RETAILMSG(1, (L"vc4disp: mode %d %dx%d %d bpp stride %d fb 0x%08x (%s)\r\n",
        modeNumber, m_gpeMode.width, m_gpeMode.height, m_gpeMode.Bpp,
        pInfo->frameStride, ulFrame, m_fCachedFb ? L"cached" : L"uncached"
    ));

    // 32 bpp (BSP_VID32): what the firmware made of the OAL's pixel order
    // (0 requested: 0x00RRGGBB in memory) and alpha mode (2 = ignored
    // requested) tags
    if (m_gpeMode.Bpp == 32) {
        DWORD dwOrder = (DWORD)-1, dwAlpha = (DWORD)-1;
        MailboxGetValue(VC4_TAG_GET_PIXEL_ORDER, 0, &dwOrder);
        MailboxGetValue(VC4_TAG_GET_ALPHA_MODE, 0, &dwAlpha);
        RETAILMSG(1, (L"vc4disp: 32 bpp masks %06x/%06x/%06x, firmware pixel "
            L"order %d, alpha mode %d\r\n", pColors[0], pColors[1], pColors[2],
            (int)dwOrder, (int)dwAlpha
        ));
    }

    // DirectDraw's own view of the framebuffer (vc4hal.cpp)
    if (m_dwFbPhys != 0) {
        DdFbViewInit(m_dwFbPhys, pInfo->frameStride * m_gpeMode.height);
    }

    // DMA blits need the framebuffer address, so they start here
    if (m_fDmaEnabled && !m_fDmaReady) DmaInit();

    // Overlay plane probe (registry OverlayProbe), once
    OverlayProbeStart();

cleanUp:
    delete [] pBuffer;
    if (FAILED(sc)) {
        RETAILMSG(1, (L"vc4disp: SetMode(%d) failed 0x%08x\r\n",
            modeNumber, sc
        ));
    }
    return sc;
}

//------------------------------------------------------------------------------
//
//  Method:  AllocSurface
//
//  There is no off-screen video memory, so surfaces that need it fail and
//  everything else is allocated in system memory.
//
SCODE Vc4GPE::AllocSurface(
    GPESurf **ppSurf, int width, int height, EGPEFormat format, int flags
) {
    if ((flags & GPE_REQUIRE_VIDEO_MEMORY) != 0) {
        *ppSurf = NULL;
        return E_OUTOFMEMORY;
    }

    *ppSurf = new GPESurf(width, height, format);
    if (*ppSurf == NULL || (*ppSurf)->Buffer() == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::AllocSurface: "
            L"Failed to allocate surface (width: %d, height: %d, format %d)\r\n",
            width, height, format
        ));
        delete *ppSurf; *ppSurf = NULL;
        return E_OUTOFMEMORY;
    }

    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  AllocSurface (DDGPE)
//
//  DirectDraw surfaces (DDGPECreateSurface). YV12 can only be an overlay
//  here, so every YV12 surface is a Vc4OvlSurf (vc4ddovl.cpp), whatever
//  memory was asked for. Video memory requests go to the driver's heap
//  (vc4vidmem.cpp), everything else to system memory. GDI keeps using the
//  GPESurf version above.
//
SCODE Vc4GPE::AllocSurface(
    DDGPESurf **ppSurf, int width, int height, EGPEFormat format,
    EDDGPEPixelFormat pixelFormat, int flags
) {
    DWORD stride;

    *ppSurf = NULL;
    if (pixelFormat == ddgpePixelFormat_YV12) {
        return Vc4OvlSurf::Create(width, height, pixelFormat, ppSurf);
    }
    if ((flags & GPE_REQUIRE_VIDEO_MEMORY) != 0) {
        // Off-screen video memory heap (vc4vidmem.cpp): one surface per
        // window when the window compositor runs
        return VidMemAllocSurface(ppSurf, width, height, format, pixelFormat);
    }

    stride = ((EGPEFormatToBpp[format] * width + 31) >> 5) << 2;
    *ppSurf = new DDGPESurf(width, height, stride, format, pixelFormat);
    if (*ppSurf == NULL || (*ppSurf)->Buffer() == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::AllocSurface: "
            L"Failed to allocate DirectDraw surface (%dx%d, format %d/%d)\r\n",
            width, height, format, pixelFormat
        ));
        delete *ppSurf; *ppSurf = NULL;
        return E_OUTOFMEMORY;
    }

    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  FlushRect
//
//  Writes the cached framebuffer rows covering pRect (exclusive right/bottom,
//  any order) back to memory, so the display shows them, and drops them from
//  the cache too once a RawFrameBuffer pointer exists. NULL = whole cache.
//  The OAL cleans the whole 16 KB L1 D-cache instead of walking lines once
//  the range is larger than the cache, so big rectangles cost no more than
//  one full clean.
//
VOID Vc4GPE::FlushRect(const RECTL *pRect)
{
    LONG left, top, right, bottom, stride, bytesPerPixel;
    UCHAR *pStart, *pEnd;
    DWORD dwFlush;

    // Every write to the primary surface ends here, so this is also where
    // the cutout plane (vc4cutout.cpp) picks up desktop changes over video
    CutoutDirty(pRect);

    if (!m_fCachedFb || m_pPrimarySurface == NULL) return;

    // Write back; also invalidate once a process writes the framebuffer
    // directly (RawFrameBuffer), so later reads see its pixels
    dwFlush = m_fRawFbGiven ? CACHE_SYNC_DISCARD : CACHE_SYNC_WRITEBACK;

    if (pRect == NULL) {
        CacheRangeFlush(NULL, 0, dwFlush);
        return;
    }

    left   = min(pRect->left, pRect->right);
    right  = max(pRect->left, pRect->right);
    top    = min(pRect->top, pRect->bottom);
    bottom = max(pRect->top, pRect->bottom);

    // Clip to the screen
    if (left < 0) left = 0;
    if (top < 0) top = 0;
    if (right > m_gpeMode.width) right = m_gpeMode.width;
    if (bottom > m_gpeMode.height) bottom = m_gpeMode.height;
    if (left >= right || top >= bottom) return;

    stride = m_pPrimarySurface->Stride();
    bytesPerPixel = (m_gpeMode.Bpp + 7) >> 3;
    if (stride <= 0 || bytesPerPixel <= 0) {
        CacheRangeFlush(NULL, 0, dwFlush);
        return;
    }

    // One contiguous range from the first touched byte to the last one
    pStart = (UCHAR*)m_pPrimarySurface->Buffer() + top * stride +
        left * bytesPerPixel;
    pEnd = (UCHAR*)m_pPrimarySurface->Buffer() + (bottom - 1) * stride +
        right * bytesPerPixel;
    CacheRangeFlush(pStart, (DWORD)(pEnd - pStart), dwFlush);
}

//------------------------------------------------------------------------------
//
//  Method: WrappedEmulatedLine
//
//  Emulated line on the primary surface: hides the software cursor while the
//  line crosses it and writes the touched rows back (cached framebuffer).
//
SCODE Vc4GPE::WrappedEmulatedLine(GPELineParms *lineParameters)
{
    SCODE sc;
    RECTL bounds;
    int N_plus_1;

    // Bounding rectangle of the line
    if (lineParameters->dN) {
        // The line has a diagonal component
        N_plus_1 = 2 + (
            (lineParameters->cPels * lineParameters->dN)/lineParameters->dM
        );
    } else {
        N_plus_1 = 1;
    }

    switch (lineParameters->iDir) {
    case 0:
        bounds.left = lineParameters->xStart;
        bounds.top = lineParameters->yStart;
        bounds.right = lineParameters->xStart + lineParameters->cPels + 1;
        bounds.bottom = bounds.top + N_plus_1;
        break;
    case 1:
        bounds.left = lineParameters->xStart;
        bounds.top = lineParameters->yStart;
        bounds.bottom = lineParameters->yStart + lineParameters->cPels + 1;
        bounds.right = bounds.left + N_plus_1;
        break;
    case 2:
        bounds.right = lineParameters->xStart + 1;
        bounds.top = lineParameters->yStart;
        bounds.bottom = lineParameters->yStart + lineParameters->cPels + 1;
        bounds.left = bounds.right - N_plus_1;
        break;
    case 3:
        bounds.right = lineParameters->xStart + 1;
        bounds.top = lineParameters->yStart;
        bounds.left = lineParameters->xStart - lineParameters->cPels;
        bounds.bottom = bounds.top + N_plus_1;
        break;
    case 4:
        bounds.right = lineParameters->xStart + 1;
        bounds.bottom = lineParameters->yStart + 1;
        bounds.left = lineParameters->xStart - lineParameters->cPels;
        bounds.top = bounds.bottom - N_plus_1;
        break;
    case 5:
        bounds.right = lineParameters->xStart + 1;
        bounds.bottom = lineParameters->yStart + 1;
        bounds.top = lineParameters->yStart - lineParameters->cPels;
        bounds.left = bounds.right - N_plus_1;
        break;
    case 6:
        bounds.left = lineParameters->xStart;
        bounds.bottom = lineParameters->yStart + 1;
        bounds.top = lineParameters->yStart - lineParameters->cPels;
        bounds.right = bounds.left + N_plus_1;
        break;
    case 7:
        bounds.left = lineParameters->xStart;
        bounds.bottom = lineParameters->yStart + 1;
        bounds.right = lineParameters->xStart + lineParameters->cPels + 1;
        bounds.top = bounds.bottom - N_plus_1;
        break;
    default:
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::WrappedEmulatedLine: "
            L"Invalid direction: %d\r\n", lineParameters->iDir
        ));
        return E_INVALIDARG;
    }

    // If the line overlaps the visible cursor, turn the cursor off
    if (m_cursorVisible && !m_cursorDisabled) {
        RECTL cursorRect = m_cursorRect;
        RotateRectl(&cursorRect);

        if (cursorRect.top < bounds.bottom &&
            cursorRect.bottom > bounds.top &&
            cursorRect.left < bounds.right &&
            cursorRect.right > bounds.left
        ) {
            CursorOff();
            m_cursorForcedOff = TRUE;
        }
    }

    sc = EmulatedLine(lineParameters);

    // Write the line back, one pixel of margin against rounding in bounds
    bounds.left--; bounds.top--; bounds.right++; bounds.bottom++;
    FlushRect(&bounds);

    // If cursor was forced off turn it back on
    if (m_cursorForcedOff) {
        m_cursorForcedOff = FALSE;
        CursorOn();
    }

    return sc;
}

//------------------------------------------------------------------------------
//
//  Method: Line
//
SCODE Vc4GPE::Line(GPELineParms *pLineParms, EGPEPhase phase)
{
    if (phase == gpeSingle || phase == gpePrepare) {
        if (pLineParms->pDst != m_pPrimarySurface) {
            pLineParms->pLine = &GPE::EmulatedLine;
        } else {
            pLineParms->pLine =
                (SCODE (GPE::*)(struct GPELineParms *))&Vc4GPE::WrappedEmulatedLine;
        }
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltPrepare
//
//  Blits go to GPE's emulation (gpe.lib picks its own fast routines) or to
//  ours (SelectDriverBlt, vc4blt.cpp). Hides the software cursor when the
//  source or destination rectangle on the primary surface overlaps it.
//
SCODE Vc4GPE::BltPrepare(GPEBltParms *pBltParms)
{
    RECTL rect;
    LONG swapTmp;

    pBltParms->pBlt = &GPE::EmulatedBlt;

    // Check if destination overlaps the cursor
    if (
        pBltParms->pDst == m_pPrimarySurface &&
        m_cursorVisible && !m_cursorDisabled
    ) {
        if (pBltParms->prclDst != NULL) {
            rect = *pBltParms->prclDst;

            // The rectangle may be flipped or mirrored
            if (rect.top > rect.bottom) {
                swapTmp = rect.top;
                rect.top = rect.bottom;
                rect.bottom = swapTmp;
            }
            if (rect.left > rect.right) {
                swapTmp    = rect.left;
                rect.left  = rect.right;
                rect.right = swapTmp;
            }
        } else {
            rect = m_cursorRect;
        }

        if (
            m_cursorRect.top <= rect.bottom &&
            m_cursorRect.bottom >= rect.top &&
            m_cursorRect.left <= rect.right &&
            m_cursorRect.right >= rect.left
        ) {
            CursorOff();
            m_cursorForcedOff = TRUE;
        }
    }

    // Check if source overlaps the cursor
    if (
        pBltParms->pSrc == m_pPrimarySurface &&
        m_cursorVisible && !m_cursorDisabled
    ) {
        if (pBltParms->prclSrc != NULL) {
            rect = *pBltParms->prclSrc;
        } else {
            rect = m_cursorRect;
        }
        if (
            m_cursorRect.top < rect.bottom && m_cursorRect.bottom > rect.top &&
            m_cursorRect.left < rect.right && m_cursorRect.right > rect.left
        ) {
            CursorOff();
            m_cursorForcedOff = TRUE;
        }
    }

    // Our own routines for blits gpe.lib only has a slow path for
    SelectDriverBlt(pBltParms);

    // Blit profiler (vc4prof.cpp; no-op unless registry BltProfile is set)
    ProfBegin(pBltParms);

    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  BltComplete
//
SCODE Vc4GPE::BltComplete(GPEBltParms *pBltParms)
{
    // Write what the blit drew back to memory (FlushRect orders the
    // rectangle; no destination rectangle means clean the whole cache)
    if (pBltParms->pDst == m_pPrimarySurface) {
        FlushRect(pBltParms->prclDst);
    }

    // Blit profiler: the time includes the cache write-back above
    ProfEnd(pBltParms);

    // If cursor was forced off turn it back on
    if (m_cursorForcedOff) {
        m_cursorForcedOff = FALSE;
        CursorOn();
    }
    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  CursorOn
//
//  Saves the pixels under the cursor and draws it (AND then XOR mask).
//
VOID Vc4GPE::CursorOn()
{
    UCHAR *pFrame;
    UCHAR *pFrameLine, *pStoreLine, *pXorLine, *pAndLine, data;
    int bytesPerPixel, bytesPerLine;
    int xf, yf, xc, yc, i;

    // If cursor should not be visible or already is then exit
    if (m_cursorForcedOff || m_cursorDisabled || m_cursorVisible) return;
    if (m_cursorStore == NULL || m_pPrimarySurface == NULL) return;

    // We support only 1,2,3 and 4 bytes per pixel
    bytesPerPixel = (m_gpeMode.Bpp + 7) >> 3;
    if (bytesPerPixel <= 0 || bytesPerPixel > 4) return;

    pFrame = (UCHAR*)m_pPrimarySurface->Buffer();
    bytesPerLine = m_pPrimarySurface->Stride();

    for (yf = m_cursorRect.top, yc = 0; yf < m_cursorRect.bottom; yf++, yc++) {
        if (yf < 0) continue;
        if (yf >= m_gpeMode.height) break;

        pFrameLine = &pFrame[yf * bytesPerLine];
        pStoreLine = &m_cursorStore[yc * m_cursorSize.x * bytesPerPixel];
        pAndLine = &m_cursorAnd[yc * m_cursorSize.x * bytesPerPixel];
        pXorLine = &m_cursorXor[yc * m_cursorSize.x * bytesPerPixel];

        for (
            xf = m_cursorRect.left, xc = 0; xf < m_cursorRect.right; xf++, xc++
        ) {
            if (xf < 0) continue;
            if (xf >= m_gpeMode.width) break;

            switch (bytesPerPixel) {
            case 1:
                pStoreLine[xc] = pFrameLine[xf];
                pFrameLine[xf] &= pAndLine[xc];
                pFrameLine[xf] ^= pXorLine[xc];
                break;
            case 2:
                ((USHORT*)pStoreLine)[xc]  = ((USHORT*)pFrameLine)[xf];
                ((USHORT*)pFrameLine)[xf] &= ((USHORT*)pAndLine)[xc];
                ((USHORT*)pFrameLine)[xf] ^= ((USHORT*)pXorLine)[xc];
                break;
            case 3:
                for (i = 0; i < bytesPerPixel; i++) {
                    data = pFrameLine[xf * bytesPerPixel + i];
                    pStoreLine[xc * bytesPerPixel + i] = data;
                    data &= pAndLine[xc * bytesPerPixel + i];
                    data ^= pXorLine[xc * bytesPerPixel + i];
                    pFrameLine[xf * bytesPerPixel + i] = data;
                }
                break;
            case 4:
                ((ULONG*)pStoreLine)[xc]  = ((ULONG*)pFrameLine)[xf];
                ((ULONG*)pFrameLine)[xf] &= ((ULONG*)pAndLine)[xc];
                ((ULONG*)pFrameLine)[xf] ^= ((ULONG*)pXorLine)[xc];
                break;
            }
        }
    }

    FlushRect(&m_cursorRect);
    m_cursorVisible = TRUE;
}

//------------------------------------------------------------------------------
//
//  Method:  CursorOff
//
//  Restores the pixels saved by CursorOn.
//
VOID Vc4GPE::CursorOff()
{
    UCHAR *pFrame, *pFrameLine, *pStoreLine, data;
    int bytesPerPixel, bytesPerLine;
    int xf, yf, xc, yc, i;

    if (m_cursorForcedOff || m_cursorDisabled || !m_cursorVisible) return;
    if (m_cursorStore == NULL || m_pPrimarySurface == NULL) return;

    // We support only 1,2,3 and 4 bytes per pixel
    bytesPerPixel = (m_gpeMode.Bpp + 7) >> 3;
    if (bytesPerPixel <= 0 || bytesPerPixel > 4) return;

    pFrame = (UCHAR*)m_pPrimarySurface->Buffer();
    bytesPerLine = m_pPrimarySurface->Stride();

    for (yf = m_cursorRect.top, yc = 0; yf < m_cursorRect.bottom; yf++, yc++) {
        if (yf < 0) continue;
        if (yf >= m_gpeMode.height) break;

        pFrameLine = &pFrame[yf * bytesPerLine];
        pStoreLine = &m_cursorStore[yc * m_cursorSize.x * bytesPerPixel];

        for (
            xf = m_cursorRect.left, xc = 0; xf < m_cursorRect.right; xf++, xc++
        ) {
            if (xf < 0) continue;
            if (xf >= m_gpeMode.width) break;

            switch (bytesPerPixel) {
            case 1:
                pFrameLine[xf] = pStoreLine[xc];
                break;
            case 2:
                ((USHORT*)pFrameLine)[xf] = ((USHORT*)pStoreLine)[xc];
                break;
            case 3:
                for (i = 0; i < bytesPerPixel; i++) {
                    data = pStoreLine[xc * bytesPerPixel + i];
                    pFrameLine[xf * bytesPerPixel + i] = data;
                }
                break;
            case 4:
                ((ULONG*)pFrameLine)[xf] = ((ULONG*)pStoreLine)[xc];
                break;
            }
        }
    }

    FlushRect(&m_cursorRect);
    m_cursorVisible = FALSE;
}

//------------------------------------------------------------------------------
//
//  Method:  SetPointerShape
//
//  Sets the shape and hot spot of the pointer (monochrome AND/XOR masks).
//
SCODE Vc4GPE::SetPointerShape(
    GPESurf* pMask, GPESurf* pColorSurf, int xHotspot, int yHotspot,
    int xSize, int ySize
) {
    SCODE sc = S_OK;
    UCHAR *pAndPtr, *pXorPtr, *pAndLine, *pXorLine;
    UCHAR andPtr, xorPtr, mask;
    ULONG size;
    int bytesPerPixel;
    int row, col, i;

    CursorOff();

    delete [] m_cursorStore; m_cursorStore = NULL;
    delete [] m_cursorXor; m_cursorXor = NULL;
    delete [] m_cursorAnd; m_cursorAnd = NULL;

    if (pMask == NULL) {
        m_cursorDisabled = TRUE;
        if (m_fHwCursorActive) HwQueuePointerState(FALSE, 0, 0);
        goto cleanUp;
    }

    // Hardware cursor: the firmware overlays the shape, the software cursor
    // stays disabled. Falls back to the software cursor if it fails.
    if (m_fHwCursorEnabled && !m_fHwCursorFailed && m_pMode != NULL &&
        HwSetPointerShape(pMask, xHotspot, yHotspot, xSize, ySize)
    ) {
        m_fHwCursorActive = TRUE;
        m_cursorDisabled = TRUE;
        m_cursorSize.x = xSize;
        m_cursorSize.y = ySize;
        m_cursorHotspot.x = xHotspot;
        m_cursorHotspot.y = yHotspot;
        goto cleanUp;
    }
    if (m_fHwCursorActive) {
        HwQueuePointerState(FALSE, 0, 0);
        m_fHwCursorActive = FALSE;
    }

    m_cursorDisabled = FALSE;

    if (xSize > m_nScreenWidth || ySize > m_nScreenHeight) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetPointerShape: "
            L"Invalid cursor size %d, %d\r\n", xSize, ySize
        ));
        m_cursorDisabled = TRUE;
        sc = E_FAIL;
        goto cleanUp;
    }

    bytesPerPixel = (m_gpeMode.Bpp + 7) >> 3;
    size = xSize * ySize * bytesPerPixel;

    m_cursorStore = new UCHAR[size];
    m_cursorXor   = new UCHAR[size];
    m_cursorAnd   = new UCHAR[size];
    if (m_cursorStore == NULL || m_cursorXor == NULL || m_cursorAnd == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetPointerShape: "
            L"Memory allocation for cursor buffers failed\r\n"
        ));
        delete [] m_cursorStore; m_cursorStore = NULL;
        delete [] m_cursorXor; m_cursorXor = NULL;
        delete [] m_cursorAnd; m_cursorAnd = NULL;
        m_cursorDisabled = TRUE;
        sc = E_OUTOFMEMORY;
        goto cleanUp;
    }

    m_cursorSize.x = xSize;
    m_cursorSize.y = ySize;
    m_cursorHotspot.x = xHotspot;
    m_cursorHotspot.y = yHotspot;

    // The mask surface holds the AND mask followed by the XOR mask
    pAndPtr = (UCHAR*)pMask->Buffer();
    pXorPtr = (UCHAR*)pMask->Buffer() + (ySize * pMask->Stride());

    // Expand the 1 bpp masks to the screen depth
    for (row = 0; row < ySize; row++) {
        pAndLine = &m_cursorAnd[row * xSize * bytesPerPixel];
        pXorLine = &m_cursorXor[row * xSize * bytesPerPixel];
        for (col = 0; col < xSize; col++) {
            andPtr = pAndPtr[row * pMask->Stride() + (col >> 3)];
            xorPtr = pXorPtr[row * pMask->Stride() + (col >> 3)];
            mask = 0x80 >> (col & 0x7);
            for (i = 0; i < bytesPerPixel; i++) {
                pAndLine[col * bytesPerPixel + i] = andPtr&mask?0xFF:0x00;
                pXorLine[col * bytesPerPixel + i] = xorPtr&mask?0xFF:0x00;
            }
        }
    }

cleanUp:
    return sc;
}

//------------------------------------------------------------------------------
//
//  Method:  MovePointer
//
//  Moves the cursor hot spot to (x, y), or hides the cursor (x == -1).
//
SCODE Vc4GPE::MovePointer(int x, int y)
{
    if (m_fHwCursorActive) {
        if (m_fHwCursorFailed) {
            // The cursor thread had a call rejected: give up on the hardware
            // cursor; the software one takes over with the next shape
            m_fHwCursorActive = FALSE;
            m_fHwCursorEnabled = FALSE;
            return S_OK;
        }
        // Returns at once; the cursor thread talks to the firmware
        HwQueuePointerState(x != -1 || y != -1, x, y);
        return S_OK;
    }

    CursorOff();

    if (x != -1 || y != -1) {
        m_cursorRect.left = x - m_cursorHotspot.x;
        m_cursorRect.right = m_cursorRect.left + m_cursorSize.x;
        m_cursorRect.top = y - m_cursorHotspot.y;
        m_cursorRect.bottom = m_cursorRect.top + m_cursorSize.y;
        CursorOn();
    }

    return S_OK;
}

//------------------------------------------------------------------------------
//
//  Method:  InVBlank
//
//  No vertical blank information yet.
//
int Vc4GPE::InVBlank()
{
    return 1;
}

//------------------------------------------------------------------------------
//
//  Method:  SetPalette
//
SCODE Vc4GPE::SetPalette(
    const PALETTEENTRY *pSource, WORD firstEntry, WORD numEntries
) {
    SCODE sc = S_OK;
    UINT8 *pBuffer;
    ULONG command, size, paletteSize;
    DDHAL_SET_PALETTE *pInfo;

    paletteSize = numEntries * sizeof(PALETTEENTRY);
    size = sizeof(DDHAL_SET_PALETTE) + paletteSize;
    pBuffer = new UINT8[size];
    if (pBuffer == NULL) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetPalette: "
            L"Memory allocation for support buffer failed\r\n"
        ));
        return E_OUTOFMEMORY;
    }

    pInfo = (DDHAL_SET_PALETTE *)pBuffer;
    pInfo->firstEntry = firstEntry;
    pInfo->entries = numEntries;
    memcpy(&pInfo[1], pSource, paletteSize);

    command = DDHAL_COMMAND_SET_PALETTE;
    if (!KernelIoControl(
        IOCTL_HAL_DDI, &command, sizeof(command), pBuffer, size, NULL
    )) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::SetPalette: "
            L"IOCTL_HAL_DDI!SET_PALETTE failed\r\n"
        ));
        sc = E_FAIL;
    }

    delete [] pBuffer;
    return sc;
}

//------------------------------------------------------------------------------
//
//  Method:  PowerHandler
//
//  The OAL's DDHAL_COMMAND_POWER handler is still a stub.
//
VOID Vc4GPE::PowerHandler(BOOL off)
{
    ULONG commands[2];

    commands[0] = DDHAL_COMMAND_POWER;
    commands[1] = off;
    if (!KernelIoControl(
        IOCTL_HAL_DDI, commands, sizeof(commands), NULL, 0, NULL
    )) {
        DEBUGMSG(GPE_ZONE_ERROR, (L"Vc4GPE::PowerHandler: "
            L"IOCTL_HAL_DDI!POWER failed for off flag %d\r\n", off
        ));
    }
}

//------------------------------------------------------------------------------
