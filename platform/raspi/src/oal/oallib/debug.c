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
#include <nkintr.h>
#include "vidconsole.h"
#include "video.h"
#include "bootsplash.h"

// Uncommend the below equate to send the pre-kitl debug output to the display.
// This can be set with the build environment var BSP_USEVIDASDEBUGPORT=1
//#define VIDEO_DEBUG_OUT  

void OEMWriteDebugByte_Serial(BYTE ch);
void OALUartInit(DWORD *pdwClock, DWORD *pdwIbrd, DWORD *pdwFbrd);

OEMWRITEDEBUGBYTPROC *pWriteCharFunc = 0;

#ifdef VIDEO_DEBUG_OUT
// On-screen debug output also goes to UART0 (OEMWriteDebugByte_Serial does
// nothing when UART0 carries KITL or COM1), so a serial capture keeps the
// whole log, and a console that does not show still leaves a trace.
static void WriteDebugByte_ScreenAndSerial(BYTE bChar)
{
	VidCON_WriteDebugByteExtern(bChar);
	OEMWriteDebugByte_Serial(bChar);
}
#endif

int OEMReadDebugByteDummy(void);
void Debug(LPCTSTR szFormat, ...);


//------------------------------------------------------------------------------
// Globals
//
PBYTE g_p2835Regs;

//------------------------------------------------------------------------------
// Local Variables
//
volatile PDWORD pUARTFlags = 0;
volatile PDWORD pUARTData = 0;
volatile PDWORD pUARTCtrl = 0;

volatile PDWORD pGPIOSetReg0 = 0;
volatile PDWORD pGPIOClrReg0 = 0;


// ---------------------------------------------------------------------------
// OEMInitDebugSerial: REQUIRED
//
// This function initializes the debug serial port on the target device,
// useful for debugging OAL bringup.
//
// This is the first OAL function that the kernel calls, before the OEMInit
// function and before the kernel data section is fully initialized.
//
// OEMInitDebugSerial can use global variables; however, these variables might
// not be initialized and might subsequently be cleared when the kernel data
// section is initialized.
//
void OEMInitDebugSerial(void)
{
	DWORD dwSurf;
	DWORD dwUartClock, dwUartIbrd, dwUartFbrd;
#ifndef VIDEO_DEBUG_OUT
	int nWidth, nHeight;
#endif

	// Map in the SOC registers.  We don't do this in the
	g_p2835Regs = (PBYTE)NKCreateStaticMapping((DWORD)PERIPHERAL_PA_BASE>>8,PERIPHERAL_PA_SIZE);

	if (g_p2835Regs == 0)
		return;

	// UART0 for KITL / the serial log, divisors from the firmware's UART
	// clock (uart.c). Logged below, once the debug output is set up.
	OALUartInit(&dwUartClock, &dwUartIbrd, &dwUartFbrd);

	// Save ptrs to the regs we need
	pUARTFlags = (PDWORD) (g_p2835Regs + UART0_BASEOFF + UART0_OFF_FR);
	pUARTData = (PDWORD)  (g_p2835Regs + UART0_BASEOFF + UART0_OFF_DR);
	pUARTCtrl = (PDWORD)  (g_p2835Regs + UART0_BASEOFF + UART0_OFF_CR);

	// These are used to toggle the LED on GPIO 16
	pGPIOSetReg0 = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPSET0_OFFSET);
	pGPIOClrReg0 = (PDWORD) (g_p2835Regs + GPIO_BASEOFF + GPCLR0_OFFSET);

#ifndef SERIAL_KITL
	OEMWriteDebugString(L"OEMInitDebugSerial++\r\n");
	Debug (L"g_p2835Regs:%x\r\n", g_p2835Regs);
#endif
	
#ifdef VIDEO_DEBUG_OUT
	//
    // Redirect the debug serial to the console so I can use 
    // the serial port for KITL.
    //
	if (VidCON_InitDebugSerial (TRUE) == 0)
	{
		Debug (L"VidCon init good, Redirecting debugoutput to screen\r\n");

		//VidCON_WriteDebugString (L"Video out test string.\r\n");

		// default is to use the serial port for debug.
		pWriteCharFunc = &WriteDebugByte_ScreenAndSerial;

		Debug (L"Debug Out Redirected to screen...\r\n\r\n");
	}
#else  //VIDEO_DEBUG_OUT

	// Initialize the video system at the display's own resolution, then
	// draw the boot splash (logo + animated loading bar).
	GetBootDisplaySize (TRUE, &nWidth, &nHeight);
	if (InitVideoSystem (nWidth, nHeight, VID_BITSPP, &dwSurf, TRUE) == 0)
	{
		Debug (L"Video init good. \r\n");
		BootSplash_Init (dwSurf, FALSE, NULL);
	}
	else
		Debug (L"Video init failed\r\n");

#endif //VIDEO_DEBUG_OUT

#if defined(UART_MODE_KITL)
	Debug (L"UART0: KITL/debug log, clock %d Hz, IBRD %d FBRD %d\r\n", dwUartClock, dwUartIbrd, dwUartFbrd);
#elif defined(UART_MODE_COM1)
	Debug (L"UART0: COM1, clock %d Hz\r\n", dwUartClock);
#else
	Debug (L"UART0: not used\r\n");
#endif

	return;
}
// ---------------------------------------------------------------------------
// OEMWriteDebugByte_Serial: 
//
// This function outputs a byte to the debug monitor port.
//
void OEMWriteDebugByte_Serial(BYTE bChar)
{
	// Make sure we've got the regs ptr
	if (g_p2835Regs == 0)
		return;

// We don't want any debug serial output on the UART if the build is
// using the same UART for KITL support, or if UART0 is not the debug port
// (COM1 or unused, see uart.c).
#if defined(SERIAL_KITL) || !defined(UART_MODE_KITL)
	return;
#endif

	// Only while the UART transmits: never wait for a FIFO that cannot drain
	// (UART disabled, e.g. taken over by a COM driver), or every later debug
	// message would hang its thread.
	if ((*pUARTCtrl & (CR_UARTEN | CR_TXE)) != (CR_UARTEN | CR_TXE))
		return;

	// Wait for the transmit Fifo to have room (bounded: some milliseconds of
	// polling, far more than one character takes at 115200).
	{
		DWORD dwSpin;
		for (dwSpin = 0; dwSpin < 100000; dwSpin++)
		{
			if ((*pUARTFlags & FR_TXFF) == 0)
				break;
		}
		if ((*pUARTFlags & FR_TXFF) != 0)
			return;
	}
	// Write the data
	*pUARTData = bChar;

  return;
}

// ---------------------------------------------------------------------------
// OEMWriteDebugByte: REQUIRED	
//
// This function outputs a byte to the debug monitor port.
//
void OEMWriteDebugByte(BYTE bChar)
{
	if (pWriteCharFunc)
		pWriteCharFunc(bChar);
	else
		OEMWriteDebugByte_Serial(bChar);

  return;
}

// ---------------------------------------------------------------------------
// OEMWriteDebugString: REQUIRED
//
// This function writes a byte to the debug monitor port.
//
void OEMWriteDebugString(LPWSTR pszStr)
{

	while (*pszStr != L'\0') OEMWriteDebugByte((UINT8)*pszStr++);
	return;
}

// ---------------------------------------------------------------------------
// OEMReadDebugByteDummy
//
// This function retrieves a byte to the debug monitor port.
//
int OEMReadDebugByteDummy(void)
{
	int ch = OEM_DEBUG_READ_NODATA;
	return ch;
}
// ---------------------------------------------------------------------------
// OEMReadDebugByte: OPTIONAL
//
// This function retrieves a byte to the debug monitor port.
//
int OEMReadDebugByteSerial(void)
{
	int ch = OEM_DEBUG_READ_NODATA;
	
#if defined(SERIAL_KITL) || !defined(UART_MODE_KITL)
	return OEM_DEBUG_READ_NODATA;
#endif

	// Make sure we've got the regs ptr
	if (g_p2835Regs != 0)
	{
		// Wait for the transmit Fifo to have data.
		while ((*pUARTFlags & FR_RXFE) != 0)
			;

		// Read the data
		ch = (BYTE)*pUARTData;
	}
	return ch;
}

// ---------------------------------------------------------------------------
// OEMReadDebugByte: OPTIONAL
//
// This function retrieves a byte to the debug monitor port.
//
int OEMReadDebugByte(void)
{
	return OEMReadDebugByteSerial();
}

// ---------------------------------------------------------------------------
// OEMWriteDebugLED: OPTIONAL
//
// This function outputs a byte to the target device's specified LED port.
//
void OEMWriteDebugLED(WORD wIndex, DWORD dwPattern)
{
	// Make sure we've got the regs ptr
	if (g_p2835Regs != 0)
	{
		// Set or clear the bit depending on the LSB
		if (dwPattern & 0x01)
		{
			*pGPIOSetReg0 = GPIO16_R0_BIT;
		}
		else
		{
			*pGPIOClrReg0 = GPIO16_R0_BIT;
		}
	}
	return;
}
// ---------------------------------------------------------------------------
// Debug: 
//
// This function outputs a byte to the target device's specified LED port.
//
void Debug(LPCTSTR szFormat, ...)
{
    TCHAR   szBuffer[1024];
    va_list pArgs;

    va_start(pArgs, szFormat);

	//NKwvsprintfW (szBuffer, szFormat, va_list pArgList, int maxChars) 
	NKwvsprintfW (szBuffer, szFormat, pArgs, 1024);

    va_end(pArgs);

    OEMWriteDebugString(szBuffer);
}


