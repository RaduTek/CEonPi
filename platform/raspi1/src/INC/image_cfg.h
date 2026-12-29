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

#define BSP_SPEED_CPUMHZ                    700

//------------------------------------------------------------------------------
//
//  Define:  IOCTL_PLATFORM_TYPE/OEM
//
//  Defines the platform type and OEM string.
//

#define IOCTL_PLATFORM_TYPE                 (L"Rev A-B")
#define IOCTL_PLATFORM_OEM                  (L"BolingConsultingInc")
#define IOCTL_PLATFORM_MANUFACTURER         (L"RaspberryPiOrg")
#define IOCTL_PLATFORM_NAME                 (L"RaspberryPi")


//------------------------------------------------------------------------------
//  Define:  IOCTL_PROCESSOR_VENDOR/NAME/CORE
//
//  Defines the processor information returned by IOCTL_PROCESSOR_INFORMATION
//  (ioctl.c OALIoCtlProcessorInfo). The System control panel shows it as
//  "Vendor, Core-Name", e.g. "Broadcom, ARM1176JZF-S-BCM2835". Core and name
//  must fit in 40 WCHARs (including the terminator), vendor in 100.
//

#define IOCTL_PROCESSOR_VENDOR              (L"Broadcom")
#define IOCTL_PROCESSOR_NAME                (L"BCM2835")
#define IOCTL_PROCESSOR_CORE                (L"ARM1176JZF-S")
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
// 512 Meg map of classic Virtmem map for CE/Compact. I'm not using the 
// new Device table feature of Compact to make it simple to port the
// BSP back to CE 6.
//
//   Phys         Virt           Size
//	0000 0000   8000 0000     1000 0000			RAM
//  1000 0000   9000 0000     0E00 0000         Unused, reserved
//  2000 0000   9E00 0000     0200 0000         BCM2835 Reg Map
//	2000 0000   A000 0000     xxxx xxxx			END
//
//

// Mapped to this address by BCM GPU loader
#define  DRAM_BASE_PA_START             0x00000000

#define  DRAM_SIZE                      0x10000000  // 256K

// Mapped to this address by BCM GPU loader
#define  PERIPHERAL_PA_BASE             0x20000000
#define  PERIPHERAL_PA_SIZE             (32*1024*1024)

// VideoCore bus address of ARM RAM: bus = physical + offset. On the BCM2835
// the ARM's memory traffic goes through the VideoCore L2 cache, so DMA
// engines and the VideoCore must use the L2-coherent alias 0x40000000
// (dwchci, pwmaudio, vc4disp and vchiq defaults; registry DmaBusOffset /
// BusOffset override it). Buffers vchiq imports for the VideoCore use the
// 0x80000000 alias (registry SmemImportAlias; see vcsvc.h). The uncached
// alias 0xC0000000 (L2 bypassed) is used for property messages; it is the
// same on every board.
#define  RASPI_DMA_BUS_OFFSET           0x40000000
#define  RASPI_SMEM_IMPORT_ALIAS        0x80000000

// L1 data cache line of the ARM1176 (bcmsdhost aligns DMA buffers to it)
#define  RASPI_CACHE_LINE_SIZE          32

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

