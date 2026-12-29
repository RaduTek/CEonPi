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
#include <oemglobal.h>
#include <bsp.h>
#include <bsp_cfg.h>
#include <image_cfg.h>
#include <bootsplash.h>

void ResetSchedulerTimer(UINT32 countsPerMSec);

// rtc.c: SYSINTR_RTC_ALARM once the software RTC alarm is due, else SYSINTR_NOP
DWORD OALRtcCheckAlarm(void);

// cir.c: timestamps a consumer IR receiver edge; SYSINTR_CIR or SYSINTR_NOP
DWORD OALCirIsr(void);

// usbisoch.c: USB interrupt while dwchci is attached (isochronous packets)
BOOL OALUsbIsr(UINT32 *pSysIntr);
void OALUsbInterruptDone(void);

// pcsample.c: records the interrupted PC and thread (diagnostic profiler)
void OALPcSample(ULONG ra);

// led.c: status LED heartbeat (GPIO LEDs only)
void OALLedTick(DWORD dwMs);

// mp.c (raspi2): inter-processor interrupts through the ARM local block.
// Returns SYSINTR_IPI / SYSINTR_NOP when it handled the interrupt, else
// OAL_MP_ISR_CONTINUE (one core running, or core 0 with a GPU interrupt).
#define OAL_MP_ISR_CONTINUE 0xFFFFFFFF
DWORD OALMpInterrupt(void);

// Kernel-defined SYSINTRs below SYSINTR_FIRMWARE have no hardware IRQ on this
// board (nkintr.h: SYSINTR_PROFILE 9, SYSINTR_TIMING 10, SYSINTR_IST_BGT 11,
// SYSINTR_RTC_ALARM 13, ...). The kernel enables some of them, e.g.
// SYSINTR_IST_BGT at boot; SYSINTR_RTC_ALARM is raised by the tick ISR from
// the software RTC. Accept them as no-ops instead of logging an error.
// SYSINTR_VCAUDIO (bsp_cfg.h) is ours and has no IRQ either: vcaudio.dll
// raises it with SetInterruptEvent to wake the wave MDD's IST.
static BOOL IsSoftwareSysIntr(DWORD dwSysIntr)
{
    if (dwSysIntr == SYSINTR_VCAUDIO)
        return TRUE;
    return (dwSysIntr != SYSINTR_RESCHED) && (dwSysIntr < SYSINTR_FIRMWARE);
}
//------------------------------------------------------------------------------
// Externs
//
extern PBYTE g_p2835Regs;

//------------------------------------------------------------------------------
// Local Variables
//
volatile PDWORD pIrqBasePendReg = 0;
volatile PDWORD pIrqPend1Reg = 0;
volatile PDWORD pIrqPend2Reg = 0;
volatile PDWORD pIrqFiqCtrlReg = 0;
volatile PDWORD pIrqEnabIrq1Reg = 0;
volatile PDWORD pIrqEnabIrq2Reg = 0;
volatile PDWORD pIrqEnabBaseReg = 0;
volatile PDWORD pIrqDisabIrq1Reg = 0;
volatile PDWORD pIrqDisabIrq2Reg = 0;
volatile PDWORD pIrqDisabBaseReg = 0;

volatile PDWORD pUARTIrqMask = 0;
volatile PDWORD pUARTIrqClr = 0;
volatile PDWORD pUARTMaskedIrq = 0;
volatile PDWORD pUARTIrqData = 0;  // Renamed to avoid conflict
volatile PDWORD pUARTIrqFlags = 0;  // Renamed to avoid conflict

void DumpDWORD2Scrn (DWORD dw);

PKITLSERIALBUFFSTRUCT pIntSerBuff = 0;

// ---------------------------------------------------------------------------
//
//
BOOL OALIoCtlHalSetKitlSerBuffs(UINT32 code, VOID* pInpBuffer, UINT32 inpSize, 
							    VOID* pOutBuffer,UINT32 outSize, UINT32 *pOutSize) 
{
	BOOL fRc = FALSE;

	if (inpSize == sizeof (KITLSERIALBUFFSTRUCT))
	{
		pIntSerBuff = (PKITLSERIALBUFFSTRUCT)pInpBuffer;	
		fRc = TRUE;
	}

	return fRc;
}
// ---------------------------------------------------------------------------
// OALIntrInit: 
//
// This internal OAL function does initial configuration for the interrupt ctlr.
//
BOOL OALIntrInit (void)
{
	BOOL rc = FALSE;

	if (g_p2835Regs == 0)
		return FALSE;

	// Save ptrs to the regs we need
	pIrqBasePendReg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_BASICPEND_OFF);
	pIrqPend1Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_IRQPEND1_OFF);
	pIrqPend2Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_IRQPEND2_OFF);
	pIrqFiqCtrlReg  = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_FIQCTRL_OFF);
	pIrqEnabIrq1Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_ENABIRQ1_OFF);
	pIrqEnabIrq2Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_ENABIRQ2_OFF);
	pIrqEnabBaseReg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_ENABBASIC_OFF);
	pIrqDisabIrq1Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_DISABIRQ1_OFF);
	pIrqDisabIrq2Reg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_DISABIRQ2_OFF);
	pIrqDisabBaseReg = (PDWORD) (g_p2835Regs + ARM_IRQCTLR_BASEOFF + IRQC_DISABBASIC_OFF);

	pUARTIrqMask = (PDWORD) (g_p2835Regs + UART0_BASEOFF + UART0_OFF_IMSC);
	pUARTIrqClr = (PDWORD) (g_p2835Regs + UART0_BASEOFF +  UART0_OFF_ICR);
	pUARTMaskedIrq = (PDWORD) (g_p2835Regs + UART0_BASEOFF + UART0_OFF_MIS);
	pUARTIrqData = (PDWORD)  (g_p2835Regs + UART0_BASEOFF + UART0_OFF_DR);
	pUARTIrqFlags = (PDWORD) (g_p2835Regs + UART0_BASEOFF + UART0_OFF_FR);


	//NKDbgPrintfW (L"pIrqBasePendReg :%x\r\n", *pIrqBasePendReg );
	//NKDbgPrintfW (L"pIrqPend1Reg    :%x\r\n", *pIrqPend1Reg );
	//NKDbgPrintfW (L"pIrqPend2Reg    :%x\r\n", *pIrqPend2Reg );
	//NKDbgPrintfW (L"pIrqFiqCtrlReg  :%x\r\n", *pIrqFiqCtrlReg  );
	//NKDbgPrintfW (L"pIrqEnabIrq1Reg :%x\r\n", *pIrqEnabIrq1Reg );
	//NKDbgPrintfW (L"pIrqEnabIrq2Reg :%x\r\n", *pIrqEnabIrq2Reg );
	//NKDbgPrintfW (L"pIrqEnabBaseReg :%x\r\n", *pIrqEnabBaseReg );
	//NKDbgPrintfW (L"pIrqDisabIrq1Reg:%x\r\n", *pIrqDisabIrq1Reg);
	//NKDbgPrintfW (L"pIrqDisabIrq2Reg:%x\r\n", *pIrqDisabIrq2Reg);
	//NKDbgPrintfW (L"pIrqDisabBaseReg:%x\r\n", *pIrqDisabBaseReg);

	// Mask all irqs
	*pIrqDisabIrq1Reg = 0xffffffff;
	*pIrqDisabIrq2Reg = 0xffffffff;
	*pIrqDisabBaseReg = 0xff;

	//NKDbgPrintfW (L"pIrqBasePendReg :%x\r\n", *pIrqBasePendReg );
	//NKDbgPrintfW (L"pIrqPend1Reg    :%x\r\n", *pIrqPend1Reg );
	//NKDbgPrintfW (L"pIrqPend2Reg    :%x\r\n", *pIrqPend2Reg );
	//NKDbgPrintfW (L"pIrqFiqCtrlReg  :%x\r\n", *pIrqFiqCtrlReg  );
	//NKDbgPrintfW (L"pIrqEnabIrq1Reg :%x\r\n", *pIrqEnabIrq1Reg );
	//NKDbgPrintfW (L"pIrqEnabIrq2Reg :%x\r\n", *pIrqEnabIrq2Reg );
	//NKDbgPrintfW (L"pIrqEnabBaseReg :%x\r\n", *pIrqEnabBaseReg );
	//NKDbgPrintfW (L"pIrqDisabIrq1Reg:%x\r\n", *pIrqDisabIrq1Reg);
	//NKDbgPrintfW (L"pIrqDisabIrq2Reg:%x\r\n", *pIrqDisabIrq2Reg);
	//NKDbgPrintfW (L"pIrqDisabBaseReg:%x\r\n", *pIrqDisabBaseReg);

	rc = TRUE;
	return rc;
}

// ---------------------------------------------------------------------------
// OEMInterruptEnable: REQUIRED
//
// This function performs all hardware operations necessary to enable the
// specified hardware interrupt.
//
BOOL OEMInterruptEnable(DWORD dwSysIntr, LPVOID pvData, DWORD cbData)
{
    OALMSG(OAL_INTR || OAL_FUNC, (TEXT("OEMInterruptEnable++ dwSysIntr=%d\r\n"),dwSysIntr));
    //NKDbgPrintfW (TEXT("OEMInterruptEnable++ dwSysIntr=%d\r\n"),dwSysIntr);

	if (IsSoftwareSysIntr(dwSysIntr))
		return TRUE;

	switch (dwSysIntr)
	{
	case SYSINTR_UART0:
		{
			*pIrqEnabIrq2Reg = RASPI_IRQR2_UART0;  
			//OEMWriteDebugString(L"SYSINTR_UART0 enabled\r\n");
		}
		break;

	case SYSINTR_USBHOST:
		{
			*pIrqEnabIrq1Reg = RASPI_IRQR1_VC_USB;
			//OEMWriteDebugString(L"SYSINTR_UART0 enabled\r\n");
		}
		break;

	case SYSINTR_SDHC:
		{
			// Arasan eMMC is GPU IRQ 62, enabled in the second IRQ register.
			*pIrqEnabIrq2Reg = RASPI_IRQR2_VC_ARASANSDIO;
		}
		break;

	case SYSINTR_SDHOST:
		{
			// SDHOST controller (GPU IRQ 56) and its DMA channel.
			*pIrqEnabIrq2Reg = RASPI_IRQR2_SDIO;
			*pIrqEnabIrq1Reg = RASPI_IRQR1_SDHOSTDMA;
		}
		break;

	case SYSINTR_AUDIO:
		{
			// PWM audio DMA channel (AUDIO_DMA_CHANNEL), first IRQ register.
			*pIrqEnabIrq1Reg = RASPI_IRQR1_AUDIODMA;
		}
		break;

	case SYSINTR_DISPDMA:
		{
			// Display driver DMA channel (DISP_DMA_CHANNEL), first IRQ register.
			*pIrqEnabIrq1Reg = RASPI_IRQR1_DISPDMA;
		}
		break;

	case SYSINTR_VCHIQ:
		{
			// ARM doorbell 0 (the VideoCore rings it for VCHIQ), basic register.
			*pIrqEnabBaseReg = RASPI_BASE_ARMDOORBEL0;
		}
		break;

	case SYSINTR_CIR:
		{
			// GPIO bank 0 (GPU IRQ 49), second IRQ register. Only the IR
			// receiver pin has edge detection enabled (cir.c).
			*pIrqEnabIrq2Reg = RASPI_IRQR2_GPIO0;
		}
		break;

	case SYSINTR_RESCHED:
		{
			*pIrqEnabIrq1Reg = RASPI_IRQR1_TIMER3;
			//OEMWriteDebugString(L"SYSINTR_RESCHED enabled\r\n");
		}
		break;

	default:
		OALMSG(1, (TEXT("OEMInterruptEnable: ERROR enabling unknown SysIntr=%d\r\n"),dwSysIntr));
		break;
	}
	return TRUE;
}

// ---------------------------------------------------------------------------
// OEMInterruptDisable: REQUIRED
//
// This function performs all hardware operations necessary to disable the
// specified hardware interrupt.
//
void OEMInterruptDisable(DWORD dwSysIntr)
{
    OALMSG(OAL_INTR || OAL_FUNC, (TEXT("OEMInterruptDisable++ dwSysIntr=%d\r\n"),dwSysIntr));

	if (IsSoftwareSysIntr(dwSysIntr))
		return;

	switch (dwSysIntr)
	{
	case SYSINTR_UART0:
		{
			*pIrqDisabIrq2Reg = RASPI_IRQR2_UART0;  
		}
		break;

	case SYSINTR_USBHOST:
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_VC_USB;
		}
		break;

	case SYSINTR_SDHC:
		{
			*pIrqDisabIrq2Reg = RASPI_IRQR2_VC_ARASANSDIO;
		}
		break;

	case SYSINTR_SDHOST:
		{
			*pIrqDisabIrq2Reg = RASPI_IRQR2_SDIO;
			*pIrqDisabIrq1Reg = RASPI_IRQR1_SDHOSTDMA;
		}
		break;

	case SYSINTR_AUDIO:
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_AUDIODMA;
		}
		break;

	case SYSINTR_DISPDMA:
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_DISPDMA;
		}
		break;

	case SYSINTR_VCHIQ:
		{
			*pIrqDisabBaseReg = RASPI_BASE_ARMDOORBEL0;
		}
		break;

	case SYSINTR_CIR:
		{
			*pIrqDisabIrq2Reg = RASPI_IRQR2_GPIO0;
		}
		break;

	case SYSINTR_RESCHED:
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_TIMER3;
		}
		break;

	default:
		OALMSG(1, (TEXT("OEMInterruptDisable: ERROR disabling unknown SysIntr=%d\r\n"),dwSysIntr));
		break;
	}
	return;
}

// ---------------------------------------------------------------------------
// OEMInterruptDone: REQUIRED
//
// This function signals completion of interrupt processing.  This function
// should re-enable the interrupt if the interrupt was previously masked.
//
void OEMInterruptDone(DWORD dwSysIntr)
{
    OALMSG(OAL_INTR || OAL_FUNC, (TEXT("OEMInterruptDone++ dwSysIntr=%d\r\n"),dwSysIntr));
    //NKDbgPrintfW (TEXT("OEMInterruptDone++ dwSysIntr=%d\r\n"),dwSysIntr);

	if (IsSoftwareSysIntr(dwSysIntr))
		return;

	switch (dwSysIntr)
	{
  	// This is the serial kitl int. Because of this, I do more stuff down here since the
	// kitl libs don't know about the hardware
	case SYSINTR_UART0:
		{
			// Clear all pending irqs.
			// BUGBUG:: Really?
			//*pUARTIrqClr = IRQ_ALL_BITS;
			// unmask the recv irq
//			*pUARTIrqMask = *pUARTIrqMask | IRQ_RX_BIT;
			//*pUARTIrqMask =  IRQ_RX_BIT;

			*pIrqEnabIrq2Reg = RASPI_IRQR2_UART0;
		}
		break;

	case SYSINTR_USBHOST:
		{
			OALUsbInterruptDone();
			*pIrqEnabIrq1Reg = RASPI_IRQR1_VC_USB;
		}
		break;

	case SYSINTR_SDHC:
		{
			*pIrqEnabIrq2Reg = RASPI_IRQR2_VC_ARASANSDIO;
		}
		break;

	case SYSINTR_SDHOST:
		{
			*pIrqEnabIrq2Reg = RASPI_IRQR2_SDIO;
			*pIrqEnabIrq1Reg = RASPI_IRQR1_SDHOSTDMA;
		}
		break;

	case SYSINTR_AUDIO:
		{
			*pIrqEnabIrq1Reg = RASPI_IRQR1_AUDIODMA;
		}
		break;

	case SYSINTR_DISPDMA:
		{
			*pIrqEnabIrq1Reg = RASPI_IRQR1_DISPDMA;
		}
		break;

	case SYSINTR_VCHIQ:
		{
			*pIrqEnabBaseReg = RASPI_BASE_ARMDOORBEL0;
		}
		break;

		// Nothing to do here. The ISR never masks the GPIO interrupt: it
		// must keep timestamping edges while the driver works.
	case SYSINTR_CIR:
		break;

		// Nothing to do here
	case SYSINTR_RESCHED:
		break;

	default:
		OALMSG(1, (TEXT("OEMInterruptDisable: ERROR disabling unknown SysIntr=%d\r\n"),dwSysIntr));
		break;
	}
  return;
}

// ---------------------------------------------------------------------------
// OEMInterruptMask: REQUIRED
//
// This function masks or unmasks the interrupt according to its SysIntr
// value.
//
void OEMInterruptMask(DWORD dwSysIntr, BOOL fDisable)
{
	// Fill in interrupt code here.
	if (fDisable)
		OEMInterruptDisable (dwSysIntr);
	else
		OEMInterruptEnable (dwSysIntr, 0, 0);

	return;
}
#if 0
void VidCON_WriteDebugByteExtern(BYTE ucChar);
#else
#define VidCON_WriteDebugByteExtern(a)  0
#endif


void DumpNybble (byte b)
{
	if (b >= 0)
	{
		if (b > 9)
		{
			VidCON_WriteDebugByteExtern('A' + b - 10);
		}
		else
		{
			VidCON_WriteDebugByteExtern('0' + b);
		}
	}
	else
		VidCON_WriteDebugByteExtern('.');

	return;
}
void DumpDWORD2Scrn (DWORD dw)
{
	int i, j = 28;
	for (i = 0; i < 8; i++)
	{
		DumpNybble ((dw >> j) & 0xf);
		j -= 4;
	}
	VidCON_WriteDebugByteExtern('/');

}
void DumpWORD2Scrn(WORD wLbl)
{
	DumpNybble ((wLbl & 0xf000) >> 12);
	DumpNybble ((wLbl & 0x0f00) >> 8);
	DumpNybble ((wLbl & 0x00f0) >> 4);
	DumpNybble ((wLbl & 0x000f));
	VidCON_WriteDebugByteExtern(':');
	return;
}

void DumpBYTE2Scrn(BYTE bLbl)
{
	DumpNybble ((bLbl & 0x00f0) >> 4);
	DumpNybble ((bLbl & 0x000f));
	return;
}

// ---------------------------------------------------------------------
// ReadSerialDataIntoBuff - Reads the UART Data buff and checks for
// error bits.
// ---------------------------------------------------------------------
void ReadSerialDataIntoBuff (void)
{
	DWORD dwTmp, dwData;

	// While there is room in the FiFo
	while ((*pUARTIrqFlags & FR_RXFE) == 0)
	{
		dwData = *pUARTIrqData;
		// check for errors
		if (dwData & (DR_OE | DR_BE | DR_PE | DR_FE))
		{
			VidCON_WriteDebugByteExtern('!');
		}
		else
		{
			// Read the data into buffer
			pIntSerBuff->pRecvBuff[pIntSerBuff->dwRecvHead] = (BYTE)dwData;

			// Advance the buff ptr
			dwTmp = pIntSerBuff->dwRecvHead;
			dwTmp++;
			if (dwTmp > pIntSerBuff->dwRecvLen) dwTmp = 0;
			pIntSerBuff->dwRecvHead = dwTmp;
		}
	}
	return;
}
// =====================================================================
// Main ISR for ARM core
// =====================================================================
static fLastIrqRcv = FALSE;
ULONG OEMInterruptHandler(ULONG ra)
{
    UINT32 SysIntr = SYSINTR_NOP;
	//DWORD a,b,c,d, e, f, g, h;
	DWORD dwBasePend;
	DWORD dwIrq1Pend;
	DWORD dwIrq2Pend;
	DWORD dwTmp;

#ifdef ARM_LOCAL_PA_BASE
	SysIntr = OALMpInterrupt();
	if (SysIntr != OAL_MP_ISR_CONTINUE)
		return SysIntr;
	SysIntr = SYSINTR_NOP;
#endif

	dwBasePend = *pIrqBasePendReg;

	// Check for second 32 IRQs
	if  (dwBasePend & IRQ_REG2PENDING_BASICREG)
	{
		dwIrq2Pend = *pIrqPend2Reg;

VidCON_WriteDebugByteExtern('~');

		// See if it is the UART. That's the kitl irq
		if (dwIrq2Pend & RASPI_IRQR2_UART0)
		{

//#ifdef USE_KITLINTERRUPTS

//#else  //USE_KITLINTERRUPTS
			SysIntr = SYSINTR_UART0;
//#endif //USE_KITLINTERRUPTS

			if (pIntSerBuff)
			{
				// Interrupt-driven KITL: mask all bits
				*pUARTIrqMask = 0;
			}
			else
			{
				// COM1 driver (pl011ser): mask at the controller until its
				// IST has serviced the UART; OEMInterruptDone re-enables it.
				*pIrqDisabIrq2Reg = RASPI_IRQR2_UART0;
			}
		}
		// ------------------------------------
		// GPIO bank 0: consumer IR receiver edge (cir.c). Not masked; the
		// ISR clears the GPIO event itself.
		// ------------------------------------
		else if (dwIrq2Pend & RASPI_IRQR2_GPIO0)
		{
			SysIntr = OALCirIsr();
		}
	}

	// Check for first 32 IRQs
	else if (dwBasePend & IRQ_REG1PENDING_BASICREG)
	{

//VidCON_WriteDebugByteExtern('@');

		// Only read this if we have a pending irq here
		dwIrq1Pend = *pIrqPend1Reg;

		// This is the scheduler interrupt
		if (dwIrq1Pend & RASPI_IRQR1_TIMER3)
		{
			// Reset the timer and clear the Match bit
			// BUGBUG:: We should enable variable tick timer code
			ResetSchedulerTimer(OEM_COUNT_1MS);

			//update kernel tick
			CurMSec = CurMSec + 1;

			// Tick PC sampler (pcsample.c, IOCTL_HAL_MY_GET_PC_SAMPLES)
			OALPcSample(ra);

			// Boot splash loading bar (bootsplash.cpp). Returns at once
			// unless the animation runs (until the display driver starts).
			BootSplash_Tick(CurMSec);

			// Reschedule?
			if ((int)(CurMSec - dwReschedTime) >= 0)
				SysIntr = SYSINTR_RESCHED;

			// Software RTC alarm (rtc.c). If a reschedule is due on this
			// tick the alarm fires on the next one, 1 ms later.
			if (SysIntr == SYSINTR_NOP)
				SysIntr = OALRtcCheckAlarm();

			// Status LED heartbeat (led.c), toggled once a second.
			OALLedTick(CurMSec);
		}
		// ------------------------------------
		// PWM audio DMA channel. Mask it until the audio IST has cleared
		// the channel's INT flag; OEMInterruptDone re-enables it. A tick
		// pending at the same time is served first and this IRQ re-fires.
		// ------------------------------------
		else if (dwIrq1Pend & RASPI_IRQR1_AUDIODMA)
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_AUDIODMA;
			SysIntr = SYSINTR_AUDIO;
		}
		// ------------------------------------
		// Display driver DMA channel. Same scheme: masked until the driver
		// has cleared the channel's INT flag and called InterruptDone.
		// ------------------------------------
		else if (dwIrq1Pend & RASPI_IRQR1_DISPDMA)
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_DISPDMA;
			SysIntr = SYSINTR_DISPDMA;
		}
		// ------------------------------------
		// SD card DMA channel (bcmsdhost). Same scheme.
		// ------------------------------------
		else if (dwIrq1Pend & RASPI_IRQR1_SDHOSTDMA)
		{
			*pIrqDisabIrq1Reg = RASPI_IRQR1_SDHOSTDMA;
			SysIntr = SYSINTR_SDHOST;
		}
		else
		{
VidCON_WriteDebugByteExtern('@');
		}
	}
	// Must be in the basic reg
	else
	{
		// ------------------------------------
		// Check for USB int
		// ------------------------------------
		if  (dwBasePend & RASPI_BASE_USB)
		{
VidCON_WriteDebugByteExtern('#');
			if (!OALUsbIsr(&SysIntr))
			{
				// Disable the USB interrupt
				*pIrqDisabIrq1Reg = RASPI_IRQR1_VC_USB;

				// provide the ID
				SysIntr = SYSINTR_USBHOST;
			}
		}
		// ------------------------------------
		// Check for Arasan eMMC (SD host) int
		// ------------------------------------
		else if (dwBasePend & RASPI_BASE_ARASANSDIO)
		{
			// Mask it until the SD host IST services it; OEMInterruptDone
			// re-enables it.
			*pIrqDisabIrq2Reg = RASPI_IRQR2_VC_ARASANSDIO;
			SysIntr = SYSINTR_SDHC;
		}
		// ------------------------------------
		// SDHOST controller (bcmsdhost): the card is no longer busy
		// ------------------------------------
		else if (dwBasePend & RASPI_BASE_SDIO)
		{
			*pIrqDisabIrq2Reg = RASPI_IRQR2_SDIO;
			SysIntr = SYSINTR_SDHOST;
		}
		// ------------------------------------
		// ARM doorbell 0: the VideoCore signals VCHIQ. The doorbell stays
		// pending until the VCHIQ IST reads (and so clears) BELL0, so mask it
		// here; OEMInterruptDone re-enables it.
		// ------------------------------------
		else if (dwBasePend & RASPI_BASE_ARMDOORBEL0)
		{
			*pIrqDisabBaseReg = RASPI_BASE_ARMDOORBEL0;
			SysIntr = SYSINTR_VCHIQ;
		}
		// ------------------------------------
		// Check for UART 0 int (interrupt-driven KITL, or the COM1 driver)
		// ------------------------------------
		else if (dwBasePend & RASPI_BASE_UART0)
		{
			// Read the pending irqs
			DWORD dwUARTMaskedIrq = *pUARTMaskedIrq;

			SysIntr = SYSINTR_NOP;
			if (pIntSerBuff == 0)
			{
				// No KITL serial buffers: UART0 is COM1 (pl011ser). Mask it
				// at the controller until the driver's IST has serviced the
				// UART; OEMInterruptDone re-enables it.
				*pIrqDisabIrq2Reg = RASPI_IRQR2_UART0;
				SysIntr = SYSINTR_UART0;
			}
			else
			{
				//
				// KITL Receive
				//
				if (dwUARTMaskedIrq & IRQ_RX_BIT)
				{
VidCON_WriteDebugByteExtern('[');

					// Read the UART;
					ReadSerialDataIntoBuff ();

					// Alert KITL 
					dwTmp = pIntSerBuff->dwRecvHead - pIntSerBuff->dwRecvTail;
					if ((int)dwTmp < 0) dwTmp += pIntSerBuff->dwRecvLen;
					if (dwTmp > 32)
					{
						SysIntr = SYSINTR_UART0;
					}
					// Clear the receive irq
					*pUARTIrqClr = IRQ_RX_BIT | IRQ_RCVTO_BIT;
					fLastIrqRcv = TRUE;

					// enable the recv timeout irq
					dwTmp = *pUARTIrqMask;
					dwTmp |= IRQ_RCVTO_BIT;
					*pUARTIrqMask = dwTmp;

//VidCON_WriteDebugByteExtern(']');

					//// See if there is data in the TX fifo
					//if (pIntSerBuff->dwTransHead != pIntSerBuff->dwTransTail) 
					//{
					//	if (dwUARTMaskedIrq & IRQ_TX_BIT)
					//		VidCON_WriteDebugByteExtern('/');
					//	else
					//		dwUARTMaskedIrq |= IRQ_TX_BIT;
					//}
				}
				//
				// KITL Receive Timeout
				//
				if (dwUARTMaskedIrq & IRQ_RCVTO_BIT)
				{
VidCON_WriteDebugByteExtern('{');

					// Clear the transmit irq
					*pUARTIrqClr = IRQ_RCVTO_BIT;

					// If first TO since receive, clear out fifo and signal KITL
					if (fLastIrqRcv)
					{
						// Read any remaining bytes in the fifo
						ReadSerialDataIntoBuff ();
						SysIntr = SYSINTR_UART0;
					}
					fLastIrqRcv = FALSE;

					// disable the recv timeout irq
					dwTmp = *pUARTIrqMask;
					dwTmp &= ~IRQ_RCVTO_BIT;
					*pUARTIrqMask = dwTmp;
//VidCON_WriteDebugByteExtern('}');

					//// See if there is data in the TX fifo
					//if (pIntSerBuff->dwTransHead != pIntSerBuff->dwTransTail) 
					//{
					//	if (dwUARTMaskedIrq & IRQ_TX_BIT)
					//		VidCON_WriteDebugByteExtern('/');
					//	else
					//		dwUARTMaskedIrq |= IRQ_TX_BIT;
					//}
				}
				//
				// KITL Transmit
				//
				if (dwUARTMaskedIrq & IRQ_TX_BIT)
				{
VidCON_WriteDebugByteExtern('^');
					// While there is data in the output queue
					while (pIntSerBuff->dwTransHead != pIntSerBuff->dwTransTail) 
					{
						// while there is room in the FiFo
						if ((*pUARTIrqFlags & FR_TXFF) == 0)
						{
							//Write the data to the UART
							*pUARTIrqData = pIntSerBuff->pTransBuff[pIntSerBuff->dwTransTail];

							dwTmp = pIntSerBuff->dwTransTail + 1;
							if (dwTmp > pIntSerBuff->dwTransLen) dwTmp = 0;

							pIntSerBuff->dwTransTail = dwTmp;
						}
						else
							break;
					}
					// See if Tx buffer empty
					//if (pIntSerBuff->dwTransHead == pIntSerBuff->dwTransTail) 
					//{
					//	// Turn off transmit irq
					//	*pUARTIrqMask = *pUARTIrqMask & ~IRQ_TX_BIT;
					//}
					// Clear the transmit irq
					*pUARTIrqClr = IRQ_TX_BIT;
				}
				if (dwUARTMaskedIrq & IRQ_FRME_BIT)
				{
VidCON_WriteDebugByteExtern('*');
				}
				if (dwUARTMaskedIrq & IRQ_PARE_BIT)
				{
VidCON_WriteDebugByteExtern('+');
				}
				if (dwUARTMaskedIrq & IRQ_OVRR_BIT)
				{
VidCON_WriteDebugByteExtern('\\');
				}
				if (dwUARTMaskedIrq & IRQ_MODEM_BIT)
				{
VidCON_WriteDebugByteExtern('?');
				}

				if (dwUARTMaskedIrq & ~(IRQ_TX_BIT | IRQ_RX_BIT))
				{
//VidCON_WriteDebugByteExtern('$');
					// Ack the interrupt
					dwUARTMaskedIrq = dwUARTMaskedIrq & ~(IRQ_TX_BIT | IRQ_RX_BIT);
					*pUARTIrqClr = dwUARTMaskedIrq;
					SysIntr = SYSINTR_UART0;
				}
			}

		}
		//else
		//{
		//	DumpDWORD2Scrn (RASPI_BASE_UART0);
		//	DumpDWORD2Scrn (dwBasePend);
		//}
		
	}
	return SysIntr;
}
// ---------------------------------------------------------------------------
// OEMInterruptHandlerFIQ: REQUIRED for ARM, UNUSED for other cpus
//
// This function handles the fast-interrupt request (FIQ) ARM interrupt,
// providing all FIQ ISR functionality for ARM-based platforms.
//
void OEMInterruptHandlerFIQ(void)
{
  // Fill in interrupt code here.

  return;
}


