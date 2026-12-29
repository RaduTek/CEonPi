//
// vcsvc.h - kernel-side clients of VideoCore services over VCHIQ (CEonPi)
//
//   vcgencmd.c  'GCMD' general commands (the firmware behind vcgencmd):
//               a text command in, an error code and a text answer out.
//   vcsm.c      'SMEM' shared memory: import ARM memory so the VideoCore
//               can use it (the zero-copy path for MMAL buffers).
//
// Our own code, written from the protocol as documented by Raspberry Pi
// userland (interface/vmcs_host, BSD) and the Linux vc-sm-cma driver (GPL;
// used as documentation only, no code copied).
//
#ifndef VCSVC_H
#define VCSVC_H

#include <windows.h>
#include <image_cfg.h>          // RASPI_SMEM_IMPORT_ALIAS (per BSP)
#include "vchiq_if.h"

#ifdef __cplusplus
extern "C" {
#endif

// Copy callback for vchiq_queue_message: context = the message
ssize_t VcCopyFromContext(void *context, void *dest, size_t offset, size_t maxsize);

//------------------------------------------------------------------------------
// Gencmd
//
BOOL VcGencmdOpen(VCHIQ_INSTANCE_T instance);

// Sends pszCmd and waits for the answer. *pnError = the firmware's error
// code (0 = ok); pszReply gets the answer text, NUL-terminated.
BOOL VcGencmd(const char *pszCmd, int *pnError, char *pszReply, DWORD cchReply);

//------------------------------------------------------------------------------
// Shared memory
//
// VideoCore bus alias for imported memory (registry SmemImportAlias).
// Default RASPI_SMEM_IMPORT_ALIAS from the BSP's image_cfg.h. Pi 1:
// 0x80000000, the L2-coherent alias the Raspberry Pi Linux kernel
// uses for DMA on the BCM2835 (bcm2708.dtsi dma-ranges; vc-sm-cma accepts
// 0x8... or 0xC...). On the Pi 1 the ARM's memory traffic goes through the
// VideoCore's L2 cache, so with 0xC0000000 (L2 bypassed) the decoder could
// read stale SDRAM under our newest writes: decoding was corrupt whenever
// it read input soon after we wrote it. Verified 2026-11-30 (Pi 1 B): with
// 0x80000000 hardware decoding is clean (no lost frames) at 360p-1080p.
#define VCSM_DEFAULT_IMPORT_ALIAS   RASPI_SMEM_IMPORT_ALIAS
extern DWORD g_dwVcsmImportAlias;
#define VCSM_IMPORT_ALIAS           g_dwVcsmImportAlias

// Opens the service and announces client protocol dwClientVersion (2 =
// the firmware reports when it has stopped using an imported block, and may
// ask us for memory; 0 = do not announce).
BOOL VcsmOpen(VCHIQ_INSTANCE_T instance, DWORD dwClientVersion);

// TRUE once the firmware has acknowledged client version 2
BOOL VcsmReleaseCallbacks(DWORD dwWaitMs);

// Imports cbSize bytes at VideoCore bus address dwBusAddr. dwKernelId is
// ours: the firmware quotes it when it releases the block.
BOOL VcsmImport(DWORD dwBusAddr, DWORD cbSize, DWORD dwKernelId,
    const char *pszName, DWORD *pdwVcHandle);

// Drops our reference (no answer). With release callbacks the memory may
// only be reused after VcsmWaitReleased(dwKernelId).
BOOL VcsmFree(DWORD dwVcHandle);
BOOL VcsmWaitReleased(DWORD dwKernelId, DWORD dwTimeoutMs);

// Called (on the VCHIQ slot handler thread) for every RELEASED event
typedef void (*VCSM_RELEASED_FN)(DWORD dwKernelId);
void VcsmSetReleasedCallback(VCSM_RELEASED_FN pfn);

//------------------------------------------------------------------------------
// User-mode interface (vchiquser.c): VCQ_Open/Close/IOControl
//
BOOL  VcqUserInit(DWORD dwKeepKB);
DWORD VcqUserOpen(void);
BOOL  VcqUserClose(DWORD hOpen);
BOOL  VcqUserIoControl(DWORD hOpen, DWORD dwCode, PBYTE pBufIn, DWORD dwLenIn,
    PBYTE pBufOut, DWORD dwLenOut, PDWORD pdwActualOut);

#ifdef __cplusplus
}
#endif

#endif
