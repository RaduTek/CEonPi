//
// cir.c - consumer IR receiver edge capture (OAL side), CEonPi
//
// The IR receiver module (TSOP38238 / VS1838B type: demodulated, active low)
// sits on one GPIO of bank 0. Its edges must be timestamped within a few
// microseconds: protocol units are 444 us (RC6) to 560 us (NEC), and the
// GPIO event register merges edges that arrive before they are serviced, so
// an IST (hundreds of us of latency with KITL busy) would lose them. The OAL
// ISR therefore reads the 1 MHz system timer, clears the event and reads the
// pin level for each edge and stores {time, level} in a ring. cir.dll reads
// the ring with IOCTL_HAL_MY_CIR (image_cfg.h) and turns it into frames.
//
// Interrupt: GPIO bank 0 (GPU IRQ 49, bit 17 of IRQ register 2), enabled
// through SYSINTR_CIR by the driver's InterruptInitialize (intr.c). Edge
// detection uses the synchronous rising/falling enable registers (GPREN0,
// GPFEN0), as Linux does for GPIO edge interrupts.
//
// Ring: single producer (the ISR writes the entry, then advances g_dwHead),
// single consumer (OALIoCtlHalCir READ copies, then advances g_dwTail). Both
// are free-running counters; the ring size is a power of two.
//
#include <windows.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <image_cfg.h>

extern PBYTE g_p2835Regs;

#define CIR_RING_SIZE       512     // edges; power of two (~7 NEC frames)

#define GPIO_REG(off)       (*(volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + (off)))
#define SYSTIMER_CLO        (*(volatile DWORD *)(g_p2835Regs + SYSTEM_TIMER_BASEOFF + TIMER_CHL_OFFSET))

#define GPPUD_OFF           0
#define GPPUD_UP            2

static volatile RASPI_CIR_EDGE g_aCirRing[CIR_RING_SIZE];
static volatile DWORD g_dwCirHead;      // written by the ISR only
static volatile DWORD g_dwCirTail;      // written by READ only
static volatile DWORD g_dwCirOverruns;
static volatile DWORD g_dwCirPinMask;   // 0 = capture off

// ---------------------------------------------------------------------------
// OALCirIsr: called by OEMInterruptHandler for the GPIO bank 0 interrupt.
// Returns SYSINTR_CIR for every edge stored (the driver's event is
// auto-reset, so a burst wakes it once), else SYSINTR_NOP.
//
DWORD OALCirIsr(void)
{
	DWORD dwTime, dwEvents, dwLevel, dwHead;

	// Timer first: it is the edge's timestamp
	dwTime = SYSTIMER_CLO;

	// We are the only user of GPIO interrupts: clear every pending event so
	// a stray one cannot keep the IRQ asserted. Clear before reading the
	// level, so an edge after this point raises a new event instead of
	// being lost (it then shows up as two edges with the same level).
	dwEvents = GPIO_REG(GPEDS0_OFFSET);
	GPIO_REG(GPEDS0_OFFSET) = dwEvents;
	dwLevel = GPIO_REG(GPLEV0_OFFSET);

	if ((dwEvents & g_dwCirPinMask) == 0)
		return SYSINTR_NOP;

	dwHead = g_dwCirHead;
	if (dwHead - g_dwCirTail >= CIR_RING_SIZE)
	{
		g_dwCirOverruns++;
		return SYSINTR_NOP;
	}
	g_aCirRing[dwHead & (CIR_RING_SIZE - 1)].dwTime = dwTime;
	g_aCirRing[dwHead & (CIR_RING_SIZE - 1)].dwLevel = (dwLevel & g_dwCirPinMask) ? 1 : 0;
	g_dwCirHead = dwHead + 1;
	return SYSINTR_CIR;
}

// About 150 cycles of the pull-up/down control sequence (BCM2835 ARM
// Peripherals, GPPUDCLKn): each peripheral read takes longer than a cycle.
static void CirPudDelay(void)
{
	int i;
	for (i = 0; i < 150; i++)
		(void)GPIO_REG(GPLEV0_OFFSET);
}

static void CirStop(void)
{
	DWORD dwMask = g_dwCirPinMask;
	BOOL fEnabled;

	if (dwMask == 0)
		return;
	fEnabled = INTERRUPTS_ENABLE(FALSE);
	GPIO_REG(GPREN0_OFFSET) &= ~dwMask;
	GPIO_REG(GPFEN0_OFFSET) &= ~dwMask;
	GPIO_REG(GPEDS0_OFFSET) = dwMask;
	g_dwCirPinMask = 0;
	INTERRUPTS_ENABLE(fEnabled);
}

static BOOL CirStart(DWORD dwPin)
{
	DWORD dwMask, dwShift;
	volatile DWORD *pFsel;
	BOOL fEnabled;

	// Bank 0 only; 16 status LED; 14/15 UART0 TX/RX and 17 UART0 RTS when
	// UART0 is used (KITL or COM1; 17 is free with BSP_UART_NORTS, uart.c)
	if (dwPin > 31 || (dwPin == 16)
#if defined(UART_MODE_KITL) || defined(UART_MODE_COM1)
		|| (dwPin == 14) || (dwPin == 15)
#ifndef BSP_UART_NORTS
		|| (dwPin == 17)
#endif
#endif
		)
	{
		OALMSG(1, (L"OALIoCtlHalCir: GPIO %u cannot be used\r\n", dwPin));
		return FALSE;
	}
	CirStop();
	dwMask = 1u << dwPin;

	// Function select: input (000)
	pFsel = &GPIO_REG(GPFSEL0_OFFSET + (dwPin / 10) * 4);
	dwShift = (dwPin % 10) * 3;
	*pFsel = *pFsel & ~(7u << dwShift);

	// Pull-up (the receiver output is open collector or has a weak pull-up)
	GPIO_REG(GPPUD_OFFSET) = GPPUD_UP;
	CirPudDelay();
	GPIO_REG(GPPUDCLK0_OFFSET) = dwMask;
	CirPudDelay();
	GPIO_REG(GPPUD_OFFSET) = GPPUD_OFF;
	GPIO_REG(GPPUDCLK0_OFFSET) = 0;

	fEnabled = INTERRUPTS_ENABLE(FALSE);
	g_dwCirTail = g_dwCirHead;
	g_dwCirOverruns = 0;
	GPIO_REG(GPEDS0_OFFSET) = dwMask;
	GPIO_REG(GPREN0_OFFSET) |= dwMask;
	GPIO_REG(GPFEN0_OFFSET) |= dwMask;
	g_dwCirPinMask = dwMask;
	INTERRUPTS_ENABLE(fEnabled);

	OALMSG(1, (L"OALIoCtlHalCir: capture on GPIO %u, level %u\r\n", dwPin,
		(GPIO_REG(GPLEV0_OFFSET) & dwMask) ? 1 : 0));
	return TRUE;
}

// ---------------------------------------------------------------------------
// OALIoCtlHalCir: IOCTL_HAL_MY_CIR handler (table in ioctl.c).
//
BOOL OALIoCtlHalCir(UINT32 code, VOID *pInpBuffer, UINT32 inpSize,
					VOID *pOutBuffer, UINT32 outSize, UINT32 *pOutSize)
{
	RASPI_CIR_REQ *pReq = (RASPI_CIR_REQ *)pInpBuffer;
	RASPI_CIR_EDGES *pOut = (RASPI_CIR_EDGES *)pOutBuffer;
	DWORD dwHead, dwTail, nMax, n;

	if (pReq == NULL || inpSize < sizeof(RASPI_CIR_REQ))
	{
		NKSetLastError(ERROR_INVALID_PARAMETER);
		return FALSE;
	}

	switch (pReq->dwCommand)
	{
	case RASPI_CIR_START:
		if (!CirStart(pReq->dwPin))
		{
			NKSetLastError(ERROR_INVALID_PARAMETER);
			return FALSE;
		}
		return TRUE;

	case RASPI_CIR_STOP:
		CirStop();
		return TRUE;

	case RASPI_CIR_READ:
		if (pOut == NULL || outSize < RASPI_CIR_EDGES_HDR)
		{
			NKSetLastError(ERROR_INSUFFICIENT_BUFFER);
			return FALSE;
		}
		nMax = (outSize - RASPI_CIR_EDGES_HDR) / sizeof(RASPI_CIR_EDGE);
		dwHead = g_dwCirHead;
		dwTail = g_dwCirTail;
		for (n = 0; n < nMax && dwTail != dwHead; n++, dwTail++)
		{
			pOut->aEdges[n].dwTime = g_aCirRing[dwTail & (CIR_RING_SIZE - 1)].dwTime;
			pOut->aEdges[n].dwLevel = g_aCirRing[dwTail & (CIR_RING_SIZE - 1)].dwLevel;
		}
		g_dwCirTail = dwTail;
		pOut->nEdges = n;
		pOut->dwOverruns = g_dwCirOverruns;
		pOut->dwNow = SYSTIMER_CLO;
		if (pOutSize != NULL)
			*pOutSize = RASPI_CIR_EDGES_HDR + n * sizeof(RASPI_CIR_EDGE);
		return TRUE;
	}

	NKSetLastError(ERROR_INVALID_PARAMETER);
	return FALSE;
}
