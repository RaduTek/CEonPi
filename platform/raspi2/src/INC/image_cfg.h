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
//
//------------------------------------------------------------------------------
//
//  File:  image_cfg.h
//
//  Defines configuration parameters used to create the NK and Bootloader
//  program images.
//
#ifndef __IMAGE_CFG_H
#define __IMAGE_CFG_H

#if __cplusplus
extern "C" {
#endif

// raspi2 BSP: BCM2836 (Pi 2 B v1.1, Cortex-A7) and BCM2837 (Pi 2 B v1.2,
// Pi 3 B/B+, Cortex-A53 in AArch32). Fallback CPU clock if the firmware
// query fails (ioctl.c); the real rate comes from the firmware.
#define BSP_SPEED_CPUMHZ                    900

//------------------------------------------------------------------------------
//
//  Define:  IOCTL_PLATFORM_TYPE/OEM
//
//  Defines the platform type and OEM string.
//

#define IOCTL_PLATFORM_TYPE                 (L"Pi 2/3")
#define IOCTL_PLATFORM_OEM                  (L"BolingConsultingInc")
#define IOCTL_PLATFORM_MANUFACTURER         (L"RaspberryPiOrg")
#define IOCTL_PLATFORM_NAME                 (L"RaspberryPi")


//------------------------------------------------------------------------------
//  Define:  IOCTL_PROCESSOR_VENDOR/NAME/CORE
//
//  Defines the processor information returned by IOCTL_PROCESSOR_INFORMATION
//  (ioctl.c OALIoCtlProcessorInfo). The System control panel shows it as
//  "Vendor, Core-Name", e.g. "Broadcom, Cortex-A7/A53-BCM2836/7". Core and
//  name must fit in 40 WCHARs (including the terminator), vendor in 100.
//

#define IOCTL_PROCESSOR_VENDOR              (L"Broadcom")
#define IOCTL_PROCESSOR_NAME                (L"BCM2836/7")
#define IOCTL_PROCESSOR_CORE                (L"Cortex-A7/A53")
#define IOCTL_PROCESSOR_INSTRUCTION_SET     (0)

#define VID_WIDTH                           1920
#define VID_HEIGHT                          1080

//#define VID_WIDTH                           640
//#define VID_HEIGHT                          480

//#define VID_WIDTH                           1280
//#define VID_HEIGHT                          1024

	
// Desktop depth. BSP_VID32 (catalog item "32 bpp desktop", BSP_VID32=1; the
// oallib and VidConDebugOut sources files turn it into a define) selects a
// 32 bpp ARGB framebuffer allocated through property tags (video.cpp); 16 bpp
// RGB565 is the default. Only the OAL reads this; vc4disp takes the depth
// from the OAL's mode info. Changing it needs src\oal and src\Common rebuilt.
#ifdef BSP_VID32
#define VID_BITSPP                          32
#else
#define VID_BITSPP                          16
#endif
//#define VID_BITSPP                          24

//------------------------------------------------------------------------------
//
// Memory map: the same as raspi1. OEMAddrTable.inc maps 512 MB of RAM
// (physical 0) at 0x80000000 cached / 0xA0000000 uncached; the OAL maps the
// peripherals with NKCreateStaticMapping (debug.c). The boards have 1 GB: the
// first 512 MB is main memory (static map), the ARM RAM above it goes to the
// kernel as a dynamically mapped RAM table entry (init.c GetMainMemoryEnd).
//
//   Phys         Size
//   0000 0000    2000 0000         main memory (statically mapped)
//   2000 0000    up to gpu_mem     RAM table entry (dynamically mapped)
//   3F00 0000    0100 0000         BCM2836/7 peripherals (bus 0x7E000000)
//   4000 0000    0004 0000         ARM local block (core timers, mailboxes,
//                                  IRQ routing; BCM2836 QA7), mapped by
//                                  OALMpInit (mp.c, armlocal.h)

// Mapped to this address by BCM GPU loader
#define  DRAM_BASE_PA_START             0x00000000

#define  PERIPHERAL_PA_BASE             0x3F000000
#define  PERIPHERAL_PA_SIZE             (16*1024*1024)

#define  ARM_LOCAL_PA_BASE              0x40000000
#define  ARM_LOCAL_PA_SIZE              0x00040000

// VideoCore bus address of ARM RAM: bus = physical + offset. The BCM2836/7
// ARM cores do not go through the VideoCore L2 cache, so DMA engines and the
// VideoCore use the uncached alias 0xC0000000 (Linux bcm2836/7 dma-ranges).
// Verified with dwchci on a Pi 3. Used as the dwchci, pwmaudio, vc4disp and
// vchiq defaults (registry DmaBusOffset / BusOffset override them) and for
// vchiq imports (registry SmemImportAlias; see vcsvc.h). Property messages
// use 0xC0000000 on every board.
#define  RASPI_DMA_BUS_OFFSET           0xC0000000
#define  RASPI_SMEM_IMPORT_ALIAS        0xC0000000

// ARM data cache line size in bytes (Cortex-A7 / A53: 64). vchiq uses it for
// its bulk receive alignment check and fragment size; without it 32 (Pi 1).
#define  RASPI_CACHE_LINE_SIZE          64

#include <raspi_ioctl.h>


// Page table cacheability (OEMGlobal dwTTBRCacheBits / dwPageTableCacheBits),
// set by SetOALGlobalVariables (init.c). Inner and outer write-back
// write-allocate for both, so the Cortex-A7/A53 table walker snoops the data
// cache and sees the kernel's page table writes (as Linux runs these cores):
//   TTBR: IRGN = 01 (bit 6 = 1, bit 0 = 0), RGN = 01 (bits 4:3) -> 0x48
//   page table pages, "1BB/AA" format (TEX = 1BB outer, C B = AA inner):
//   TEX = 101, C = 0, B = 1 -> 0x144, plus S (bit 10, shareable) -> 0x544
// S is needed with several cores (their walkers and data caches are only
// coherent for shareable memory); the kernel clears it again when only one
// core runs (InitAllOtherCPUs), as it does for all its own mappings.
// With walks non-cacheable (the kernel default, 0) the starting process's
// main thread looped in VMProcessPageFault / KC_VMDemandCommit for seconds
// per process (Pi 3). The CE 7 TI EVM 3530 BSP uses 0x8 / 0x140 (inner
// non-cached); that did not help here. raspi1 does not define them and
// keeps the kernel defaults.
#define RASPI_TTBR_CACHE_BITS               0x00000048
#define RASPI_PAGE_TABLE_CACHE_BITS         0x00000544

// The kernel calls OEMGlobal pfnPTEUpdateBarrier after it writes page table
// entries; raspi2's cache library (OEMPTEUpdateBarrier, flush.c) cleans
// them to the Point of Coherency. init.c installs it when this is defined.
#define RASPI_PTE_UPDATE_BARRIER

// Scheduler timer constants
#define RESCHED_PERIOD          1               // Reschedule ms
#define OEM_COUNT_1MS           1000


typedef void (OEMWRITEDEBUGBYTPROC)(BYTE);
	
//------------------------------------------------------------------------------

#if __cplusplus
}
#endif

#endif

