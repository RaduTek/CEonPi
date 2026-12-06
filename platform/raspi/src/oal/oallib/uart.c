//
// CEonPi BSP: UART0 (PL011) setup.
//
// What UART0 is for is chosen at build time (catalog items, oallib\sources):
//   UART_MODE_KITL  KITL and the serial debug log: pins and UART programmed
//                   here for 115200 8N1.
//   UART_MODE_COM1  COM1 (driver pl011ser.dll): pins muxed here, UART left
//                   disabled for the driver to program.
//   neither         UART0 and GPIO14/15/17 are not touched.
//
// The PL011 runs off the VideoCore's UART clock: 48 MHz by default on current
// firmware, or whatever config.txt sets with init_uart_clock. The divisors are
// computed from the rate the firmware reports, so config.txt needs no
// init_uart_clock. Runs from OEMInitDebugSerial (the first OAL function the
// kernel calls), before any serial output.
//
// Pins: GPIO14 TXD0 and GPIO15 RXD0 (ALT0); GPIO17 RTS0 (ALT3) only if the
// image is built with BSP_UART_RTS=1, otherwise GPIO17 is left as the
// firmware set it. There is no CTS: CTS0 would be GPIO16, the status LED.
//
#include <windows.h>
#include <bsp.h>
#include "video.h"

#define UART_DEFAULT_CLOCK	48000000	// firmware default if the query fails
#define UART_CLOCK_ID		2			// VideoCore clock id of the UART
#define UART_KITL_BAUD		115200

// GPIO function select values (3 bits per pin). The SETASxxx defines in
// BCM2835.h are written as binary digits, which C reads as decimal/octal.
#define GPFSEL_ALT0			4
#define GPFSEL_ALT3			7
#define GPFSEL_MASK			7

#define UART_ICR_ALL		0x7FF

extern PBYTE g_p2835Regs;

//------------------------------------------------------------------------------
// OALUartSetPinFunction - Sets the function of one GPIO pin.
//
static void OALUartSetPinFunction(DWORD dwPin, DWORD dwFunc)
{
	volatile DWORD *pSel;
	DWORD dwShift, dwVal;

	pSel = (volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + (dwPin / 10) * 4);
	dwShift = (dwPin % 10) * 3;
	dwVal = *pSel;
	dwVal &= ~(GPFSEL_MASK << dwShift);
	dwVal |= (dwFunc << dwShift);
	*pSel = dwVal;
}

//------------------------------------------------------------------------------
// OALUartReleasePin - Makes a pin an input if it is set to dwFunc, so only
// GPIO14/15 are routed to UART0. On the Pi 3 the firmware gives UART0 to the
// Bluetooth chip on GPIO32/33 (ALT3); a second RXD0 pin would fight GPIO15.
// On boards where the pin has another function it is left alone.
//
static void OALUartReleasePin(DWORD dwPin, DWORD dwFunc)
{
	volatile DWORD *pSel;
	DWORD dwShift;

	pSel = (volatile DWORD *)(g_p2835Regs + GPIO_BASEOFF + (dwPin / 10) * 4);
	dwShift = (dwPin % 10) * 3;
	if (((*pSel >> dwShift) & GPFSEL_MASK) == dwFunc)
		OALUartSetPinFunction(dwPin, 0);
}

//------------------------------------------------------------------------------
// OALUartComputeDivisors - PL011 baud divisor: clock / (16 * baud) as a 16.6
// fixed point value, rounded. 48 MHz -> 26 + 3/64, 3 MHz -> 1 + 40/64 at
// 115200.
//
static void OALUartComputeDivisors(DWORD dwClock, DWORD dwBaud, DWORD *pdwIbrd, DWORD *pdwFbrd)
{
	DWORD dwDiv64;

	dwDiv64 = (4 * dwClock + dwBaud / 2) / dwBaud;
	*pdwIbrd = (dwDiv64 >> 6) & IBRD_MASK;
	*pdwFbrd = dwDiv64 & BBRD_MASK;
}

//------------------------------------------------------------------------------
// OALUartInit - Sets up UART0 for the mode the image was built for (see the
// top of this file). In KITL mode: pins, then 115200 8N1 with FIFOs. In COM1
// mode: pins only, UART left disabled. Returns the UART clock (and the KITL
// divisors) so the caller can log them once the debug output is set up; all
// zero when UART0 is not used.
//
#if defined(UART_MODE_KITL) || defined(UART_MODE_COM1)

void OALUartInit(DWORD *pdwClock, DWORD *pdwIbrd, DWORD *pdwFbrd)
{
	volatile DWORD *pUart;
	DWORD dwClock, dwTimeout;
#ifdef UART_MODE_KITL
	DWORD dwIbrd, dwFbrd, dwCr;
#endif

	*pdwClock = 0;
	*pdwIbrd = 0;
	*pdwFbrd = 0;

	if (g_p2835Regs == 0)
		return;

	pUart = (volatile DWORD *)(g_p2835Regs + UART0_BASEOFF);

	dwClock = GetBootClockRate(TRUE, UART_CLOCK_ID);
	if (dwClock == 0)
		dwClock = UART_DEFAULT_CLOCK;
	*pdwClock = dwClock;

	// Disable the UART and let the character in progress finish (the
	// firmware may have left it enabled), then flush the FIFOs (FEN = 0).
	pUart[UART0_OFF_CR / 4] = 0;
	for (dwTimeout = 0; dwTimeout < 1000000; dwTimeout++)
	{
		if ((pUart[UART0_OFF_FR / 4] & FR_BUSY) == 0)
			break;
	}
	pUart[UART0_OFF_LCRH / 4] = 0;
	pUart[UART0_OFF_IMSC / 4] = 0;
	pUart[UART0_OFF_ICR / 4] = UART_ICR_ALL;

	OALUartReleasePin(32, GPFSEL_ALT3);
	OALUartReleasePin(33, GPFSEL_ALT3);
	OALUartSetPinFunction(14, GPFSEL_ALT0);
	OALUartSetPinFunction(15, GPFSEL_ALT0);
#ifdef BSP_UART_RTS
	OALUartSetPinFunction(17, GPFSEL_ALT3);
#endif

#ifdef UART_MODE_KITL
	OALUartComputeDivisors(dwClock, UART_KITL_BAUD, &dwIbrd, &dwFbrd);

	// The divisors take effect with the LCRH write that follows them.
	pUart[UART0_OFF_IBRD / 4] = dwIbrd;
	pUart[UART0_OFF_BBRD / 4] = dwFbrd;
	pUart[UART0_OFF_LCRH / 4] = LCRH_WLEN_8BITS | LCRH_FEN;

	dwCr = CR_RXE | CR_TXE | CR_UARTEN;
#ifdef BSP_UART_RTS
	// Hardware receive flow control: RTS drops when the receive FIFO fills.
	dwCr |= CR_RTSEN;
#endif
	pUart[UART0_OFF_CR / 4] = dwCr;

	*pdwIbrd = dwIbrd;
	*pdwFbrd = dwFbrd;
#endif // UART_MODE_KITL
	// COM1 mode: the driver (pl011ser) programs the UART when COM1 is opened.
}

#else // UART0 not used by this image

void OALUartInit(DWORD *pdwClock, DWORD *pdwIbrd, DWORD *pdwFbrd)
{
	*pdwClock = 0;
	*pdwIbrd = 0;
	*pdwFbrd = 0;
}

#endif
