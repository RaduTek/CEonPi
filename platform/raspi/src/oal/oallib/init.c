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
#include <windows.h>
#include <winnt.h>
#include <pkfuncs.h>
#include <oemglobal.h>
#include <bldver.h>

#include <bsp.h>
#include <image_cfg.h>
#include <vfpSupport.h>
#include <mailbox.h>

// Init.c
// The comments in this file will vary from OS version to version.
// Look up OEMGlobal on MSDN for a full reference of OAL functions,
// or see public\common\oak\inc\oemglobal.h
//
// All OAL functions in the template BSP fall into one of three categories:
// REQUIRED - you must implement this function for kernel functionality
// OPTIONAL - you may implement this function to enable specific functionality
// CUSTOM   - this function is a helper function specific to this BSP
//
// OEMGlobal is initialized by the kernel to use default function names
// for all required functions.  See the comments in
// public\common\oak\inc\oemglobal.h for a concise listing of the default
// function names along with their required/optional status.
//
// In this BSP all of the functions are implemented using the default
// function names.  However, with the exception of the OEMInitDebugSerial
// and OEMInit functions, you can change these function names from the
// defaults by pointing the kernel calls to use a different name - see
// RemapOALGlobalFunctions for an example of how to do this.  
//


// custom BSP functions
void RemapOALGlobalFunctions(void);
#ifdef RASPI_PTE_UPDATE_BARRIER
// Per-BSP cache library (raspi2: src\oal\cache\flush.c)
void OEMPTEUpdateBarrier(LPVOID pte, DWORD cbSize);
#endif
void SetOALGlobalVariables(void);
void InitRTC(void);

BOOL OEMSetMemoryAttributes (
    LPVOID pVirtAddr,       // Virtual address of region
    LPVOID pPhysAddrShifted,// PhysicalAddress >> 8 (to support up to 40 bit address)
    DWORD  cbSize,          // Size of the region
    DWORD  dwAttributes     // attributes to be set
    );

// forward declarations of optional OAL functions
//void OEMWriteDebugByte(BYTE bChar);
//void OEMWriteDebugString(LPCWSTR pszStr);
//int OEMReadDebugByte(void);
//void OEMWriteDebugLED(WORD wIndex, DWORD dwPattern);
//void OEMInitClock(void);
//BOOL OEMQueryPerformanceCounter(LARGE_INTEGER* lpPerformanceCount);
//BOOL OEMQueryPerformanceFrequency(LARGE_INTEGER* lpFrequency);
//void OEMNotifyThreadExit(DWORD dwThrdId, DWORD dwExitCode);
//void OEMNotifyReschedule(DWORD dwThrdId, DWORD dwPrio, DWORD dwQuantum, DWORD dwFlags);
//DWORD OEMNotifyIntrOccurs(DWORD dwSysIntr);
//VOID OEMUpdateReschedTime(DWORD dwTick);
//DWORD OEMEnumExtensionDRAM(PMEMORY_SECTION pMemSections, DWORD dwMemSections);
//DWORD OEMCalcFSPages(DWORD dwMemPages, DWORD dwDefaultFSPages);
//void OEMInitCoProcRegs(LPBYTE pArea);
//void OEMSaveCoProcRegs(LPBYTE pArea);
//void OEMRestoreCoProcRegs(LPBYTE pArea);
//DWORD OEMReadRegistry(DWORD dwFlags, LPBYTE pBuf, DWORD len);
//BOOL OEMWriteRegistry (DWORD dwFlags, LPBYTE pBuf, DWORD len);
//void OEMProfilerTimerEnable(DWORD dwUSec);
//void OEMProfilerTimerDisable(void);
//BOOL OEMIsRom(DWORD dwShiftedPhysAddr);
//void OEMMapW32Priority(int nPrios, LPBYTE pPrioMap);
//BOOL OEMMpStartAllCPUs(PLONG pnCpus, FARPROC pfnContinue);
//DWORD OEMMpPerCPUInit(void);
//BOOL OEMMpCpuPowerFunc(DWORD dwProcessor, BOOL fOnOff, DWORD dwHint);
//void OEMIpiHandler(DWORD dwCommand, DWORD dwData);
//BOOL OEMSendIPI(DWORD dwType, DWORD dwTarget);
//void OEMIdleEx(LARGE_INTEGER *pliIdleTime);
//void OEMInitInterlockedFunctions(void);
//#if defined (ARM)
//void OEMSaveVFPCtrlRegs(LPDWORD lpExtra, int nMaxRegs);
//void OEMRestoreVFPCtrlRegs(LPDWORD lpExtra, int nMaxRegs);
//BOOL OEMHandleVFPException(ULONG fpexc, EXCEPTION_RECORD* pExr, CONTEXT* pContext, DWORD* pdwReserved, BOOL fInKMode);
//BOOL OEMIsVFPFeaturePresent(DWORD dwProcessorFeature);
//BOOL OEMVFPCoprocControl(DWORD dwCommand);
//void OEMPTEUpdateBarrier(LPVOID pte, DWORD cbSize);
//#endif

//------------------------------------------------------------------------------
// Externs
//

// Declaration of KITL entry point
extern BOOL WINAPI KitlDllMain (HINSTANCE DllInstance, DWORD dwReason, LPVOID Reserved);

// Declaration of kernel security cookie for linking purposes
extern DWORD_PTR __security_cookie;
extern DWORD_PTR __security_cookie_complement;

// Declaration of kernel page pool parameters for linking purposes
extern NKPagePoolParameters pagePoolParams;

// VideoCore property mailbox helper (ioctl.c)
extern BOOL OALMailboxPropertyTag(DWORD dwTag, DWORD *pdwValues, DWORD nWords);


//------------------------------------------------------------------------------
// Main memory size
//
// The firmware splits SDRAM between the ARM (from physical 0 up) and the
// VideoCore (the top, size set by gpu_mem in config.txt). The "get ARM memory"
// property tag returns the ARM part as base + size. The kernel uses
// dwMainMemoryEndAddress as the upper bound of its RAM probe (it can only
// shrink it), and VideoCore memory is real RAM that the probe would accept, so
// the value must be exact.
//
#define RASPI_PROPTAG_GET_ARM_MEMORY    0x00010005

// Property tag "set power state": values = device id, state. State bit 0 = on,
// bit 1 = wait until the device is stable; in the response bit 0 = on now,
// bit 1 = no such device. Device 3 = the USB host controller.
#define RASPI_PROPTAG_SET_POWER_STATE   0x00028001
#define RASPI_POWER_DEVICE_USB          3
#define RASPI_POWER_STATE_ON_WAIT       3

// ARM clock (property tags; values = clock id, rate in Hz). The firmware
// starts the ARM at its minimum clock and leaves it there until the OS asks
// for more (Pi 3: 600 of 1200 MHz; Pi 1 Model B: min = max = 700 MHz).
// Set clock rate takes a third word, "skip setting turbo": 0 lets the
// firmware switch turbo (and its voltage) on when the rate is above the
// default, as the firmware documentation describes.
#define RASPI_PROPTAG_GET_CLOCK         0x00030002
#define RASPI_PROPTAG_GET_MAX_CLOCK     0x00030004
#define RASPI_PROPTAG_SET_CLOCK         0x00038002
#define RASPI_CLOCK_ARM                 3

// Used if the firmware query fails: the old fixed value (128 MB).
#define RASPI_MEM_FALLBACK_END          (0x80000000 + (128 * 1024 * 1024))

// OEMAddrTable.inc maps 512 MB of cached RAM at 0x80000000: main memory (the
// statically mapped part) ends there at most.
#define RASPI_MEM_MAX_SIZE              (512 * 1024 * 1024)

// Smallest ARM share we accept as a sane answer.
#define RASPI_MEM_MIN_SIZE              (64 * 1024 * 1024)

// ARM memory above the static map (1 GB boards: physical 0x20000000 up to the
// VideoCore's share) goes to the kernel as one RAM table entry. The kernel
// adds it as a "dynamic mapped" section (KernelFindMemory, after OEMInit):
// it maps those pages through page tables when it uses them, so they never
// have a static virtual address. Unused (no entry) on boards with 512 MB or
// less.
// mp.c
void OALMpInit(void);
// led.c
void OALLedInit(void);
// cmdline.c
void OALCmdLineInit(void);
void OALDisplayRotationInit(void);
// ioctl.c: codes of the last property answer
extern DWORD g_adwPropLastAnswer[3];
static void ResetUsedUsbHub(void);

static RAMTableEntry g_RaspiRamExt;
static RamTable g_RaspiRamTable;

static PCRamTable OALGetRamTable(void)
{
	return &g_RaspiRamTable;
}

static DWORD GetMainMemoryEnd(void)
{
	DWORD adwValues[2];
	DWORD dwBase, dwSize;

	// value[0] = base address, value[1] = size in bytes (both filled by VC)
	adwValues[0] = 0;
	adwValues[1] = 0;
	if (!OALMailboxPropertyTag(RASPI_PROPTAG_GET_ARM_MEMORY, adwValues, 2))
	{
		OALLogSerial(TEXT("[OAL] ***ERROR*** ARM memory query failed, using 128 MB\r\n"));
		return RASPI_MEM_FALLBACK_END;
	}

	dwBase = adwValues[0];
	dwSize = adwValues[1];
	OALLogSerial(TEXT("[OAL] Firmware ARM memory: base %x size %x (%d MB)\r\n"),
		dwBase, dwSize, dwSize >> 20);

	// The image is linked to run from physical 0, so the ARM part must start there.
	if ((dwBase != 0) || (dwSize < RASPI_MEM_MIN_SIZE))
	{
		OALLogSerial(TEXT("[OAL] ***ERROR*** Unexpected ARM memory, using 128 MB\r\n"));
		return RASPI_MEM_FALLBACK_END;
	}

	if (dwSize > RASPI_MEM_MAX_SIZE)
	{
		// The rest becomes the RAM table entry (page aligned; the firmware
		// reports whole megabytes).
		g_RaspiRamExt.ShiftedRamBase = RASPI_MEM_MAX_SIZE >> 8;
		g_RaspiRamExt.RamSize = (dwSize - RASPI_MEM_MAX_SIZE) & ~0xFFF;
		g_RaspiRamExt.RamAttributes = 0;
		g_RaspiRamTable.dwVersion = MAKELONG(CE_MINOR_VER, CE_MAJOR_VER);
		g_RaspiRamTable.dwNumEntries = 1;
		g_RaspiRamTable.pRamEntries = &g_RaspiRamExt;
		dwSize = RASPI_MEM_MAX_SIZE;
	}

	return 0x80000000 + dwSize;
}


//------------------------------------------------------------------------------
// Global Variables
//
extern PBYTE g_p2835Regs;


void DumpGPIOSettings ()
{
	
	// Save ptrs to the regs we need
	PDWORD pGPIO;
	DWORD dwData, dwData1;
	BYTE bCfg[10];
	int i, j;
		
	OALLogSerial(L"DumpGPIOSettings++  p2835Regs = %08x\r\n", g_p2835Regs);

	if (g_p2835Regs == 0)
		return;


	// Save ptrs to the regs we need
	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPFSEL0_OFFSET);
	for (i = 0; i < 6; i++)
	{
		dwData = pGPIO[i];
		dwData1 = dwData;
		for (j = 0; j < 10; j++)
		{
			bCfg[j] = dwData & 0x00000007;
			dwData = dwData >> 3;
		}
		OALLogSerial(L"GPIOCfg[%d] %08x 0:%02x 1:%02x 2:%02x 3:%02x 4:%02x - 5:%02x 6:%02x 7:%02x 8:%02x 9:%02x\r\n",
					 i, dwData1, bCfg[0], bCfg[1], bCfg[2], bCfg[3], bCfg[4], bCfg[5], bCfg[6], bCfg[7], bCfg[8], bCfg[9]);
	}

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPSET0_OFFSET);
	OALLogSerial(L"GPIOSet[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOSet[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPCLR0_OFFSET);
	OALLogSerial(L"GPIOClr[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOClr[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPLEV0_OFFSET);
	OALLogSerial(L"GPIOLev[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOLev[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPEDS0_OFFSET);
	OALLogSerial(L"GPIOEvnt[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOEvnt[1]         %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPREN0_OFFSET);
	OALLogSerial(L"GPIOUpEg[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOUpEg[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPFEN0_OFFSET);
	OALLogSerial(L"GPIODnEg[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIODnEg[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPHEN0_OFFSET);
	OALLogSerial(L"GPIOHiLv[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOHiLv[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPLEN0_OFFSET);
	OALLogSerial(L"GPIOLoLv[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOLoLv[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPAREN0_OFFSET);
	OALLogSerial(L"GPIOAsUp[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOAsUp[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPAFEN0_OFFSET);
	OALLogSerial(L"GPIOAFal[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOAFal[1]          %08x\r\n", pGPIO[1]);

	pGPIO = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPPUD_OFFSET);
	OALLogSerial(L"GPIOPull[0] %08x %08x\r\n", &pGPIO[0], pGPIO[0]);
	OALLogSerial(L"GPIOPclk[0]          %08x\r\n", pGPIO[1]);
	OALLogSerial(L"GPIOPclk[1]          %08x\r\n", pGPIO[2]);

	return;
}

//------------------------------------------------------------------------------
//
//  Function:  SetArmClockMax
//
//  Asks the firmware for the ARM's maximum clock and sets it, then logs the
//  rate the firmware reports back. The firmware still throttles on its own
//  (temperature, under-voltage). Nothing else in the OAL depends on the ARM
//  clock: timing uses the 1 MHz system timer.
//
static void SetArmClockMax(void)
{
	DWORD adwMax[2];
	DWORD adwSet[3];
	DWORD adwNow[2];
	DWORD dwBefore = 0;

	adwNow[0] = RASPI_CLOCK_ARM;
	adwNow[1] = 0;
	if (OALMailboxPropertyTag(RASPI_PROPTAG_GET_CLOCK, adwNow, 2))
		dwBefore = adwNow[1];

	adwMax[0] = RASPI_CLOCK_ARM;
	adwMax[1] = 0;
	if (!OALMailboxPropertyTag(RASPI_PROPTAG_GET_MAX_CLOCK, adwMax, 2) || (adwMax[1] == 0))
	{
		OALLogSerial(TEXT("[OAL] ARM clock: max clock query failed, staying at %d MHz\r\n"),
			dwBefore / 1000000);
		return;
	}

	if (adwMax[1] != dwBefore)
	{
		adwSet[0] = RASPI_CLOCK_ARM;
		adwSet[1] = adwMax[1];
		adwSet[2] = 0;
		if (!OALMailboxPropertyTag(RASPI_PROPTAG_SET_CLOCK, adwSet, 3))
			OALLogSerial(TEXT("[OAL] ARM clock: set clock rate failed\r\n"));
	}

	adwNow[0] = RASPI_CLOCK_ARM;
	adwNow[1] = 0;
	OALMailboxPropertyTag(RASPI_PROPTAG_GET_CLOCK, adwNow, 2);
	OALLogSerial(TEXT("[OAL] ARM clock: %d MHz -> %d MHz (max %d MHz)\r\n"),
		dwBefore / 1000000, adwNow[1] / 1000000, adwMax[1] / 1000000);
}

// ---------------------------------------------------------------------------
// OEMInit: REQUIRED
//
// This function intializes device hardware as well as initiates the KITL
// debug transport.
//
// This is the second OAL function that the kernel calls.
//
// When the kernel calls OEMInit, interrupts are disabled and the kernel is
// unable to handle exceptions. The only kernel service available to this
// function is HookInterrupt.
//
void OEMInit(void)
{
    //BOOL *bCleanBootFlag;
	int rc;
	DWORD dw;
	DWORD adwPower[2];

	OEMWriteDebugString (TEXT("\r\nOEMInit++\r\n"));

	// Optionally customize function names for kernel entry points.
	RemapOALGlobalFunctions();

	// Optionally initialize OAL variables
	SetOALGlobalVariables();

    
    //----------------------------------------------------------------------
    // set values of globals used in IOCTL_HAL_GET_DEVICE_INFO handler
    //----------------------------------------------------------------------
    //g_oalIoCtlPlatformManufacturer  = IOCTL_PLATFORM_MANUFACTURER;
    //g_oalIoCtlPlatformName          = IOCTL_PLATFORM_NAME;
    CEProcessorType = PROCESSOR_ARM11;
    CEInstructionSet = PROCESSOR_ARM_V6FP_INSTRUCTION;

    // Set memory size for DrWatson kernel support
    //
    dwNKDrWatsonSize = 128 * 1024;

    // Intialize optional kernel functions. (Processor Extended Feature)
    //
    g_pOemGlobal->pfnIsProcessorFeaturePresent = (PFN_IsProcessorFeaturePresent)OALIsProcessorFeaturePresent;

    // Set OEMSetMemoryAttributes function
    g_pOemGlobal->pfnSetMemoryAttributes = (PFN_SetMemoryAttributes)OEMSetMemoryAttributes;


    // Initialize VFP support
    //
    VfpOemInit(g_pOemGlobal, VFP_AUTO_DETECT_FPSID);

    //// Initialize GPIO
    ////
    //InitializeGPIO();

    // Initialize BCD registers in RTC to known values
    //
	InitRTC();


    // Initilize cache globals
    //
    OALCacheGlobalsInit();

    //OALLogSerial(L"DCache: %d sets, %d ways, %d line size, %d size...\r\n",
    //            g_oalCacheInfo.L1DSetsPerWay, g_oalCacheInfo.L1DNumWays,
    //            g_oalCacheInfo.L1DLineSize, g_oalCacheInfo.L1DSize);

    //OALLogSerial(L"ICache: %d sets, %d ways, %d line size, %d size\r\n",
    //            g_oalCacheInfo.L1ISetsPerWay, g_oalCacheInfo.L1INumWays,
    //            g_oalCacheInfo.L1ILineSize, g_oalCacheInfo.L1ISize);

    //OALLogSerial(L"L2 DCache: %d sets, %d ways, %d line size, %d size\r\n",
    //            g_oalCacheInfo.L2DSetsPerWay, g_oalCacheInfo.L2DNumWays,
    //            g_oalCacheInfo.L2DLineSize, g_oalCacheInfo.L2DSize);

    //OALLogSerial(L"L2 ICache: %d sets, %d ways, %d line size, %d size\r\n",
    //            g_oalCacheInfo.L2ISetsPerWay, g_oalCacheInfo.L2INumWays,
    //            g_oalCacheInfo.L2ILineSize, g_oalCacheInfo.L2ISize);
    
    // Check clean boot flag in BSP Args area
    //
	NKForceCleanBoot();
    //}

	//OALLogSerial (L"pa %08x  va: %08x\r\n", PERIPHERAL_PA_BASE, g_p2835Regs);
	//OALLogSerial (L"pa %08x  OALpa2va: %08x\r\n", PERIPHERAL_PA_BASE, OALPAtoVA(PERIPHERAL_PA_BASE, FALSE));
	//OALLogSerial (L"va %08x  OALva2pa: %08x\r\n", g_p2835Regs, OALVAtoPA(g_p2835Regs));

    // Initialize Interrupts
    //
    if (!OALIntrInit())
    {
        OALMSG(OAL_ERROR, (L"[OAL:ERR] OEMInit() : failed to initialize interrupts\r\n"));
    }

    // Initialize System Clock
    //
    OALTimerInit (RESCHED_PERIOD, OEM_COUNT_1MS, 0);

    // Make high-res Monte Carlo profiling available to the kernel
    //
    //g_pOemGlobal->pfnProfileTimerEnable = OEMProfileTimerEnable;
    //g_pOemGlobal->pfnProfileTimerDisable = OEMProfileTimerDisable;

    // Initialize the KITL connection if required
    //
	//OEMWriteDebugString (TEXT("Calling KITLIoctl (IOCTL_KITL_STARTUP)\r\n"));
    KITLIoctl(IOCTL_KITL_STARTUP, NULL, 0, NULL, 0, NULL);
	//OEMWriteDebugString (TEXT("Return from KITLIoctl (IOCTL_KITL_STARTUP)\r\n"));

	// End of RAM = the ARM's share of SDRAM as reported by the firmware (the
	// rest belongs to the VideoCore, set by gpu_mem in config.txt).
	g_pOemGlobal->dwMainMemoryEndAddress = GetMainMemoryEnd();

	OALLogSerial(TEXT("dwMainMemoryEndAddress set to %x\r\n"), g_pOemGlobal->dwMainMemoryEndAddress);

	// ARM memory above the static map, if any (see GetMainMemoryEnd).
	if (g_RaspiRamTable.dwNumEntries != 0)
	{
		g_pOemGlobal->pfnGetOEMRamTable = OALGetRamTable;
		OALLogSerial(TEXT("[OAL] RAM above the static map: PA %x, %d MB (dynamically mapped)\r\n"),
			g_RaspiRamExt.ShiftedRamBase << 8, g_RaspiRamExt.RamSize >> 20);
	}

	// Multi-core hooks (mp.c; only on boards with the ARM local block, and
	// only with the BSP_SMP fixup set in config.bib).
	OALMpInit();

	//OEMWriteDebugString (TEXT("HALT in OEMInit\r\n"));
	//while(1);

	// Power on USB through the property interface. The Pi 3 firmware does not
	// answer the legacy power channel (MailboxGetMail rc -1), so that is only
	// the fallback when the tag fails.
	adwPower[0] = RASPI_POWER_DEVICE_USB;
	adwPower[1] = RASPI_POWER_STATE_ON_WAIT;
	if (OALMailboxPropertyTag(RASPI_PROPTAG_SET_POWER_STATE, adwPower, 2))
	{
		OALLogSerial(TEXT("[OAL] PowerUp USB (property): device %d state %x\r\n"),
			adwPower[0], adwPower[1]);
		if (adwPower[1] & 1)
			ResetUsedUsbHub();
	}
	else
	{
		rc = MailboxSendMail (0, MAILBOX_CHAN_POWER, 0x08);
		dw = 0;
		if (rc == 0)
		{
			// Get back status
			rc = MailboxGetMail (0, MAILBOX_CHAN_POWER, &dw);
			OALLogSerial(TEXT("[OAL] PowerUp USB (power channel) status %x rc %d\r\n"), dw, rc);
		}
		else
			OALLogSerial(TEXT("[OAL] ***ERROR*** PowerUp USB returned %d\r\n"), rc);
	}

	// Options from cmdline.txt (cmdline.c)
	OALCmdLineInit();

	// Display rotation from config.txt, for the touch drivers (disprot.c)
	OALDisplayRotationInit();

	// Run the ARM at its maximum clock (the firmware starts it at the minimum).
	SetArmClockMax();

	// Status (ACT) LED for this board, from the firmware's board revision
	// (led.c); the tick blinks it from now on.
	OALLedInit();

	// Uncomment below to see the current GPIO settings at kernel start.
	//DumpGPIOSettings ();

	OEMWriteDebugString (TEXT("OEMInit--\r\n"));

  return;
}

//------------------------------------------------------------------------------
// ResetUsedUsbHub: after a network boot (docs\automation.md) the firmware has
// used the on-board USB hub and Ethernet chip (LAN9514) and leaves the root
// port enabled. Once the USB driver resets the controller, the chip then holds
// D- high and is taken for a low speed device, so no USB device works. Resetting
// the chip through its reset line LAN_RUN gives it the state of a boot from the
// SD card, where the port is off and nothing is done here.
//
// LAN_RUN (low = reset) is line 3 of the firmware's GPIO expander on the Pi 3
// Model B (Linux device tree bcm2710-rpi-3-b.dts), next to the status LED
// (led.c). Other boards wire it differently and are left alone.
//
#define RASPI_PROPTAG_GET_BOARD_REV     0x00010002
#define RASPI_PROPTAG_SET_GPIO_STATE    0x00038041
#define RASPI_EXPGPIO_LAN_RUN           (128 + 3)
#define USB_HPRT0_OFFSET                0x440
#define USB_HPRT0_ENA                   0x00000004

static void WaitMs(DWORD dwMs)
{
	volatile DWORD *pClo = (volatile DWORD *)(g_p2835Regs + SYSTEM_TIMER_BASEOFF + TIMER_CHL_OFFSET);
	DWORD dwStart = *pClo;      // 1 MHz

	while ((*pClo - dwStart) < (dwMs * 1000))
		;
}

// The firmware leaves the tag's response word 0 when it succeeds (led.c).
static BOOL SetLanRun(DWORD dwState)
{
	DWORD adw[2];

	adw[0] = RASPI_EXPGPIO_LAN_RUN;
	adw[1] = dwState;
	if (OALMailboxPropertyTag(RASPI_PROPTAG_SET_GPIO_STATE, adw, 2))
		return TRUE;
	return (g_adwPropLastAnswer[0] == 0x80000000) && (g_adwPropLastAnswer[1] == 0);
}

static void ResetUsedUsbHub(void)
{
	volatile DWORD *pHprt;
	DWORD adwRev[1] = { 0 };
	DWORD dwBefore, dwLow;
	BOOL fLow, fHigh;

	if (g_p2835Regs == 0)
		return;
	pHprt = (volatile DWORD *)(g_p2835Regs + USB_BLOCK_OFFSET + USB_HPRT0_OFFSET);
	dwBefore = *pHprt;
	if (!(dwBefore & USB_HPRT0_ENA))
		return;

	// New-style revision code, board type 8 = Pi 3 Model B
	if (!OALMailboxPropertyTag(RASPI_PROPTAG_GET_BOARD_REV, adwRev, 1) ||
		!(adwRev[0] & 0x00800000) || (((adwRev[0] >> 4) & 0xFF) != 0x08))
	{
		OALLogSerial(L"[OAL] USB port in use (HPRT0 %08X), no hub reset for board rev %08X\r\n",
			dwBefore, adwRev[0]);
		return;
	}

	fLow = SetLanRun(0);
	WaitMs(50);
	dwLow = *pHprt;
	fHigh = SetLanRun(1);
	WaitMs(200);
	OALLogSerial(L"[OAL] USB hub reset (LAN_RUN) %s: HPRT0 %08X, in reset %08X, after %08X\r\n",
		(fLow && fHigh) ? L"ok" : L"***FAILED***", dwBefore, dwLow, *pHprt);
}

// ---------------------------------------------------------------------------
// RemapOALGlobalFunctions: CUSTOM
//
// The kernel calls OAL functions through a table of function pointers called
// OEMGlobal (see oemglobal.h for the full listing).  If you want to use a
// different function name for a required function, or use an optional
// function, simply change the pointer here.
//
void RemapOALGlobalFunctions(void)
{
  // Example remapping of a required function from default to a custom name:
  //g_pOemGlobal->pfnWriteDebugByte = CustomWriteDebugByte;

  // Example mappings of optional functions.  Uncomment any line to map
  // (use) the optional function.
  //g_pOemGlobal->pfnWriteDebugByte = OEMWriteDebugByte;
  //g_pOemGlobal->pfnWriteDebugString = OEMWriteDebugString;
  //g_pOemGlobal->pfnReadDebugByte = OEMReadDebugByte;
  //g_pOemGlobal->pfnWriteDebugLED = OEMWriteDebugLED;
  //g_pOemGlobal->pfnInitClock = OEMInitClock;
  //g_pOemGlobal->pfnQueryPerfCounter = OEMQueryPerformanceCounter;
  //g_pOemGlobal->pfnQueryPerfFreq = OEMQueryPerformanceFrequency;
  //g_pOemGlobal->pfnNotifyThreadExit = OEMNotifyThreadExit;
  //g_pOemGlobal->pfnNotifyReschedule = OEMNotifyReschedule;
  //g_pOemGlobal->pfnNotifyIntrOccurs = OEMNotifyIntrOccurs;
  //g_pOemGlobal->pfnUpdateReschedTime = OEMUpdateReschedTime;
  //g_pOemGlobal->pfnEnumExtensionDRAM = OEMEnumExtensionDRAM;
  //g_pOemGlobal->pfnCalcFSPages = OEMCalcFSPages;
  //g_pOemGlobal->pfnInitCoProcRegs = OEMInitCoProcRegs;
  //g_pOemGlobal->pfnSaveCoProcRegs = OEMSaveCoProcRegs;
  //g_pOemGlobal->pfnRestoreCoProcRegs = OEMRestoreCoProcRegs;
  //g_pOemGlobal->pfnReadRegistry = OEMReadRegistry;
  //g_pOemGlobal->pfnWriteRegistry = OEMWriteRegistry;
  //g_pOemGlobal->pfnProfileTimerEnable= OEMProfilerTimerEnable;
  //g_pOemGlobal->pfnProfileTimerDisable = OEMProfilerTimerDisable;
  //g_pOemGlobal->pfnIsRom = OEMIsRom;
  //g_pOemGlobal->pfnMapW32Priority = OEMMapW32Priority;
  //g_pOemGlobal->pfnStartAllCpus = OEMMpStartAllCPUs;
  //g_pOemGlobal->pfnMpPerCPUInit = OEMMpPerCPUInit;
  //g_pOemGlobal->pfnMpCpuPowerFunc = OEMMpCpuPowerFunc;
  //g_pOemGlobal->pfnIpiHandler = OEMIpiHandler;
  //g_pOemGlobal->pfnSendIpi = OEMSendIPI;
  //g_pOemGlobal->pfnIdleEx = OEMIdleEx;
  //g_pOemGlobal->pfnInitInterlockedFunc = OEMInitInterlockedFunctions;

  // Set the KITL entry point.  This is already set by default to
  // KitlDllMain, but if we want to change it we can do so here.
  //g_pOemGlobal->pfnKITLGlobalInit = KitlDllMain;

  // The following optional functions are processor-specific, so they will
  // only exist when compiling for a certain cpu type
#if defined (ARM)
  //g_pOemGlobal->pfnSaveVFPCtrlRegs = OEMSaveVFPCtrlRegs;
  //g_pOemGlobal->pfnRestoreVFPCtrlRegs = OEMRestoreVFPCtrlRegs;
  //g_pOemGlobal->pfnHandleVFPExcp = OEMHandleVFPException;
  //g_pOemGlobal->pfnIsVFPFeaturePresent = OEMIsVFPFeaturePresent;
  //g_pOemGlobal->pfnVFPCoprocControl = OEMVFPCoprocControl;
  //g_pOemGlobal->pfnPTEUpdateBarrier = OEMPTEUpdateBarrier;
#endif

  return;
}

// ---------------------------------------------------------------------------
// SetOALGlobalVariables: CUSTOM
//
// The kernel uses several OAL global variables for configuration purposes.
// Any changes to these variables should generally be separated into more
// logical groups during OEMInit.
//
// Changing the variables is optional since they will all have benign
// default values (listed below).  This function is designed only to
// illustrate how you would override the defaults.
//
 void SetOALGlobalVariables(void)
{
  // Specifies the thread quantum for OS (scheduler period).
  g_pOemGlobal->dwDefaultThreadQuantum = DEFAULT_THREAD_QUANTUM;

  // Specifies the next available address following the first available
  // contiguous block of memory.  The kernel sets this variable before
  // OEMInit is called.  This should only be touched when extending
  // the contiguous memory range available the to kernel.
  //g_pOemGlobal->dwMainMemoryEndAddress = 0;

  // Specifies the size of the memory allocation, in bytes, needed for the
  // OEM to save or restore coprocessor registers. This variable is only
  // used if the particular platform or CPU has coprocessor registers that
  // must be saved or restored during context switches.
  g_pOemGlobal->cbCoProcRegSize = 0;

  // Controls whether the save/restore of coprocessor registers is
  // performed.
  g_pOemGlobal->fSaveCoProcReg = FALSE;

  // Specifies the watchdog period, in milliseconds, where the hardware
  // watchdog must be refreshed before system reset. The default value,
  // 0, indicates that the watchdog timer does not exist.
  g_pOemGlobal->dwWatchDogPeriod = 0;

  // Specifies the kernel watchdog thread priority.
  g_pOemGlobal->dwWatchDogThreadPriority = DEFAULT_WATCHDOG_PRIORITY;

  // Specifies the amount of memory for the error reporting dump area
  g_pOemGlobal->cbErrReportSize = 0;

  // Specifies XIP region(s)
  g_pOemGlobal->pROMChain = NULL;

  // Platform-specific information passed from the OAL to KITL
  g_pOemGlobal->pKitlInfo = NULL;

  // Specifies compiler /GS flag security cookies
  g_pOemGlobal->p__security_cookie = &__security_cookie;
  g_pOemGlobal->p__security_cookie_complement = &__security_cookie_complement;

  // Specifies the alarm resolution in ms
  g_pOemGlobal->dwAlarmResolution = DEFAULT_ALARMRESOLUTION_MSEC;

  // Specifies number of years for RTC rollover
  g_pOemGlobal->dwYearsRTCRollover  = 0;

  // Specifies platform capabilities such as Vector Floating Point support
  g_pOemGlobal->dwPlatformFlags = 0;

  // Set to the location of the kernel's page pool parameters, which are
  // used for controlling the size and behavior of the kernel page pool.
  g_pOemGlobal->pPagePoolParam = &pagePoolParams;

  // Try to keep 16 megabytes' of memory available for executable code
  pagePoolParams.Loader.Target = 16 * 1024 * 1024;

  // Try to keep 4 megabyte of memory available for memory-mapped files
  pagePoolParams.File.Target = 4 * 1024 * 1024;

  // Start a thread freeing pages when we dip below 1 megabyte's worth of pages
  g_pOemGlobal->cpPageOutLow = 1 * 1024 * 1024 / VM_PAGE_SIZE;

  // Stop the thread freeing pages when we rise above 3 megabytes' worth of pages
  g_pOemGlobal->cpPageOutHigh = 16 * 1024 * 1024 / VM_PAGE_SIZE;

  // Specifies whether multiprocessor support is enabled
  g_pOemGlobal->fMPEnable = FALSE;

#ifdef DEBUG
  // A reference to the OAL's debug zone settings DBGPARAM structure
  // This only exists in debug builds, thus the #ifdef.
  g_pOemGlobal->pdpCurSettings = &dpCurSettings;
#else
  g_pOemGlobal->pdpCurSettings = NULL;
#endif

  // The following variables are processor-specific, so they will
  // only exist when compiling for a certain cpu type
#if defined (ARM)
  //// Specifies extra 1st level page table bits
  //g_pOemGlobal->dwARM1stLvlBits = 0;

  //// Specifies C and B bits (used to build the ARM CPU page tables).
  //g_pOemGlobal->dwARMCacheMode = 0;

  //// Indicates Instruction-Cache is Virtually Indexed Virtually
  //// Tagged ASID-tagged - for ARMv6 only.
  //g_pOemGlobal->f_V6_VIVT_ICache = 0;

  //// Specifies cache bits for page table access (inner/outer)
  //g_pOemGlobal->dwPageTableCacheBits = 0;

  //// Specifies cache bits for page tables in Translation Table Base
  //// Register (TTBR) if page table is cacheable (inner/outer)
  //g_pOemGlobal->dwTTBRCacheBits = 0;

  // Per BSP (image_cfg.h): raspi2 (ARMv7) uses the CE 7 ARMv7 reference
  // values; raspi1 leaves the kernel defaults.
#ifdef RASPI_TTBR_CACHE_BITS
  g_pOemGlobal->dwTTBRCacheBits = RASPI_TTBR_CACHE_BITS;
  g_pOemGlobal->dwPageTableCacheBits = RASPI_PAGE_TABLE_CACHE_BITS;
#endif
#ifdef RASPI_PTE_UPDATE_BARRIER
  g_pOemGlobal->pfnPTEUpdateBarrier = OEMPTEUpdateBarrier;
#endif
#endif

  return;
}


