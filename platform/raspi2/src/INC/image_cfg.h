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
// peripherals with NKCreateStaticMapping (debug.c). The boards have 1 GB, of
// which CE uses at most 512 MB for now (init.c GetMainMemoryEnd caps it).
//
//   Phys         Size
//   0000 0000    up to 2000 0000   RAM used by CE (ARM part, below gpu_mem)
//   3F00 0000    0100 0000         BCM2836/7 peripherals (bus 0x7E000000)
//   4000 0000    0004 0000         ARM local block (core timers, mailboxes,
//                                  IRQ routing; BCM2836 QA7), not mapped yet

// Mapped to this address by BCM GPU loader
#define  DRAM_BASE_PA_START             0x00000000

#define  PERIPHERAL_PA_BASE             0x3F000000
#define  PERIPHERAL_PA_SIZE             (16*1024*1024)

#define  ARM_LOCAL_PA_BASE              0x40000000
#define  ARM_LOCAL_PA_SIZE              0x00040000

// VideoCore bus address of ARM RAM: bus = physical + offset. The BCM2836/7
// ARM cores do not go through the VideoCore L2 cache, so DMA engines and the
// VideoCore use the uncached alias 0xC0000000 (Linux bcm2836/7 dma-ranges).
// Not verified on our boards yet. Used as the dwchci, pwmaudio, vc4disp and
// vchiq defaults (registry DmaBusOffset / BusOffset override them) and for
// vchiq imports (registry SmemImportAlias; see vcsvc.h). Property messages
// use 0xC0000000 on every board.
#define  RASPI_DMA_BUS_OFFSET           0xC0000000
#define  RASPI_SMEM_IMPORT_ALIAS        0xC0000000

#include <raspi_ioctl.h>


// Scheduler timer constants
#define RESCHED_PERIOD          1               // Reschedule ms
#define OEM_COUNT_1MS           1000


typedef void (OEMWRITEDEBUGBYTPROC)(BYTE);
	
//------------------------------------------------------------------------------

#if __cplusplus
}
#endif

#endif

