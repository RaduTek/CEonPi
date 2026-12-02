//
// CEonPi BSP: COM1 driver for the BCM2835 UART0 (ARM PL011).
//
// PDD under Microsoft's serial MDD (com_mdd2.lib, the COM_* stream entry
// points) and CSerialPDD (serpddcm.lib). The image gets it with the catalog
// item "UART0: serial port COM1" (BSP_UART_COM1); the OAL then muxes GPIO14/15
// (and GPIO17 as RTS0 with BSP_UART_RTS) and routes the UART interrupt to
// SYSINTR_UART0 (intr.c) instead of KITL. See docs\serial.md.
//
// Interrupts: the OAL ISR masks GPU IRQ 57 at the interrupt controller and
// returns SYSINTR_UART0; the IST reads the UART's masked interrupt status,
// hands RX/TX/line events to the MDD and calls InterruptDone, which unmasks
// it again.
//
// Transmit: the PL011 raises its TX interrupt only when the TX FIFO level
// falls through the trigger level, not merely because the FIFO is empty. The
// MDD completes a write only on a TX event after the last byte, so while a
// write is in progress the IST also polls TXFE every few milliseconds and
// makes up the final TX event itself.
//
// Registry (Drivers\BuiltIn\Serial1):
//   SysIntr       SYSINTR_UART0 (16)
//   RtsPin        1 = GPIO17 is RTS0 (BSP_UART_RTS), 0 = no RTS line (default)
//   ClockHz       optional: UART clock, instead of asking the firmware
//   Priority256   IST priority (MDD default 159)
//   DeviceArrayIndex, Prefix, Index, ... as for any CE serial driver
//
#include <windows.h>
#include <types.h>
#include <ceddk.h>
#include <ddkreg.h>
#include <devload.h>
#include <nkintr.h>
#include <pkfuncs.h>
#include <serhw.h>
#include <bsp_cfg.h>
#include <image_cfg.h>
#include <BCM2835.h>
#include "pl011ser.h"

#define PL011_PA                0x20201000      // UART0 (PERIPHERAL_PA_BASE + UART0_BASEOFF)
#define PL011_SIZE              0x00000090
#define PL011_DEFAULT_CLOCK     48000000        // firmware default
#define PL011_CLOCK_ID_UART     2
#define PL011_PROPTAG_GET_CLOCK 0x00030002
#define PL011_PROPTAG_RESPONSE  0x80000000

#define PL011_ICR_ALL           0x7FF
#define PL011_RX_INTS           (IRQ_RX_BIT | IRQ_RCVTO_BIT)
#define PL011_ERR_INTS          (IRQ_OVRR_BIT | IRQ_BRK_BIT | IRQ_PARE_BIT | IRQ_FRME_BIT)
#define PL011_CR_RTS            CR_RTS_NOT      // 1 = RTS asserted (pin low)

#define PL011_TX_POLL_MS        5               // TX completion poll while sending
#define PL011_FIFO_DRAIN_MAX    64              // bound for FIFO drain loops

//------------------------------------------------------------------------------
// Construction
//
CPl011Serial::CPl011Serial(LPTSTR lpActivePath, PVOID pMdd, PHWOBJ pHwObj)
    : CSerialPDD(lpActivePath, pMdd, pHwObj)
    , CMiniThread(0, TRUE)
{
    m_pRegs = NULL;
    m_dwSysIntr = (DWORD)SYSINTR_UNDEFINED;
    m_hISTEvent = NULL;
    m_hTxKick = NULL;
    m_dwClock = PL011_DEFAULT_CLOCK;
    m_dwIbrd = 0;
    m_dwFbrd = 0;
    m_dwLcrh = LCRH_WLEN_8BITS | LCRH_FEN;
    m_dwCr = 0;
    m_dwImsc = 0;
    m_fBreak = FALSE;
    m_fRtsPin = FALSE;
    m_fRtsHandshake = FALSE;
    m_fTxActive = FALSE;
    m_fRxCanceled = FALSE;
}

CPl011Serial::~CPl011Serial()
{
    m_bTerminated = TRUE;
    ThreadStart();
    if (m_hTxKick != NULL)
        SetEvent(m_hTxKick);
    ThreadTerminated(1000);

    if (m_pRegs != NULL)
    {
        Wr(UART0_OFF_IMSC, 0);
        Wr(UART0_OFF_CR, 0);
    }
    if (m_dwSysIntr != (DWORD)SYSINTR_UNDEFINED)
        InterruptDisable(m_dwSysIntr);
    if (m_hISTEvent != NULL)
        CloseHandle(m_hISTEvent);
    if (m_hTxKick != NULL)
        CloseHandle(m_hTxKick);
    if (m_pRegs != NULL)
        MmUnmapIoSpace((PVOID)m_pRegs, PL011_SIZE);
}

//------------------------------------------------------------------------------
// GetUartClock - UART reference clock from the registry (ClockHz) or the
// firmware ("get clock rate", through the OAL's mailbox property IOCTL).
//
DWORD CPl011Serial::GetUartClock()
{
    DWORD dwClock = 0;
    DWORD adw[5];
    DWORD dwOut = 0;

    if (GetRegValue(PL011_REG_CLOCK, (LPBYTE)&dwClock, sizeof(DWORD)) && (dwClock != 0))
        return dwClock;

    // [tag][value buffer bytes][request/response][clock id][rate]
    adw[0] = PL011_PROPTAG_GET_CLOCK;
    adw[1] = 2 * sizeof(DWORD);
    adw[2] = 0;
    adw[3] = PL011_CLOCK_ID_UART;
    adw[4] = 0;
    if (KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, sizeof(adw), adw, sizeof(adw), &dwOut) &&
        (adw[2] & PL011_PROPTAG_RESPONSE) && (adw[3] == PL011_CLOCK_ID_UART) && (adw[4] != 0))
        return adw[4];

    RETAILMSG(1, (TEXT("pl011ser: UART clock query failed, assuming %d Hz\r\n"), PL011_DEFAULT_CLOCK));
    return PL011_DEFAULT_CLOCK;
}

//------------------------------------------------------------------------------
// Init - registry, register mapping, interrupt. Called by CreateSerialObject.
//
BOOL CPl011Serial::Init()
{
    PHYSICAL_ADDRESS pa;
    DWORD dwVal;

    if (!CSerialPDD::Init() || !IsKeyOpened())
        return FALSE;

    if (!GetRegValue(DEVLOAD_SYSINTR_VALNAME, (LPBYTE)&m_dwSysIntr, sizeof(DWORD)))
    {
        RETAILMSG(1, (TEXT("pl011ser: no SysIntr in the registry\r\n")));
        m_dwSysIntr = (DWORD)SYSINTR_UNDEFINED;
        return FALSE;
    }
    if (GetRegValue(PL011_REG_RTSPIN, (LPBYTE)&dwVal, sizeof(DWORD)))
        m_fRtsPin = (dwVal != 0);

    pa.QuadPart = PL011_PA;
    m_pRegs = (volatile DWORD *)MmMapIoSpace(pa, PL011_SIZE, FALSE);
    if (m_pRegs == NULL)
        return FALSE;

    // An OAL built for COM1 (UART_MODE_COM1) leaves the UART disabled. If it
    // is enabled now, the OAL was built for KITL / the debug log (stale
    // src\oal after changing the catalog item) and still writes to it:
    // leave the UART to the OAL.
    if (Rd(UART0_OFF_CR) & CR_UARTEN)
    {
        RETAILMSG(1, (TEXT("pl011ser: UART0 is in use by the OAL (KITL / debug log). ")
                      TEXT("Rebuild src\\oal and src\\kitl with BSP_UART_COM1=1. COM1 not loaded.\r\n")));
        // Unmap now so that the destructor does not touch the UART.
        MmUnmapIoSpace((PVOID)m_pRegs, PL011_SIZE);
        m_pRegs = NULL;
        return FALSE;
    }

    m_dwClock = GetUartClock();

    m_hISTEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    m_hTxKick = CreateEvent(NULL, FALSE, FALSE, NULL);
    if ((m_hISTEvent == NULL) || (m_hTxKick == NULL))
        return FALSE;

    // Quiet UART before the interrupt is enabled.
    Wr(UART0_OFF_CR, 0);
    Wr(UART0_OFF_IMSC, 0);
    Wr(UART0_OFF_ICR, PL011_ICR_ALL);

    if (!InterruptInitialize(m_dwSysIntr, m_hISTEvent, NULL, 0))
    {
        RETAILMSG(1, (TEXT("pl011ser: InterruptInitialize(%d) failed\r\n"), m_dwSysIntr));
        CloseHandle(m_hISTEvent);
        m_hISTEvent = NULL;
        m_dwSysIntr = (DWORD)SYSINTR_UNDEFINED;
        return FALSE;
    }

    RETAILMSG(1, (TEXT("pl011ser: UART0 clock %d Hz, SysIntr %d, RTS %s\r\n"),
                  m_dwClock, m_dwSysIntr, m_fRtsPin ? TEXT("on GPIO17") : TEXT("none")));
    return TRUE;
}

void CPl011Serial::PostInit()
{
    m_HardwareLock.Lock();
    m_dwCr = 0;
    m_dwImsc = 0;
    Wr(UART0_OFF_CR, 0);
    Wr(UART0_OFF_IMSC, 0);
    Wr(UART0_OFF_ICR, PL011_ICR_ALL);
    Wr(UART0_OFF_IFLS, IFLS_RX_12FULL | IFLS_TX_18FULL);
    m_HardwareLock.Unlock();

    CSerialPDD::PostInit();
    CeSetPriority(m_dwPriority256);
    ThreadStart();
}

void CPl011Serial::SerialRegisterRestore()
{
    m_HardwareLock.Lock();
    Wr(UART0_OFF_IFLS, IFLS_RX_12FULL | IFLS_TX_18FULL);
    ProgramLine();
    Wr(UART0_OFF_IMSC, m_dwImsc);
    m_HardwareLock.Unlock();
}

//------------------------------------------------------------------------------
// Register helpers. Callers hold m_HardwareLock.
//
void CPl011Serial::WriteCr()
{
    Wr(UART0_OFF_CR, m_dwCr);
}

void CPl011Serial::SetImsc(DWORD dwSet, DWORD dwClear)
{
    m_HardwareLock.Lock();
    m_dwImsc = (m_dwImsc & ~dwClear) | dwSet;
    Wr(UART0_OFF_IMSC, m_dwImsc);
    m_HardwareLock.Unlock();
}

// Writes the divisors and line control. The PL011 wants the UART disabled
// and idle while LCRH changes (the divisors latch on the LCRH write).
void CPl011Serial::ProgramLine()
{
    DWORD i;

    if (m_dwCr & CR_UARTEN)
    {
        for (i = 0; i < 200; i++)
        {
            if ((Rd(UART0_OFF_FR) & FR_BUSY) == 0)
                break;
            Sleep(1);
        }
        Wr(UART0_OFF_CR, m_dwCr & ~CR_UARTEN);
    }
    Wr(UART0_OFF_IBRD, m_dwIbrd);
    Wr(UART0_OFF_BBRD, m_dwFbrd);
    Wr(UART0_OFF_LCRH, m_dwLcrh | (m_fBreak ? LCRH_BRK : 0));
    WriteCr();
}

void CPl011Serial::DrainRxFifo()
{
    DWORD i;

    for (i = 0; i < PL011_FIFO_DRAIN_MAX; i++)
    {
        if (Rd(UART0_OFF_FR) & FR_RXFE)
            break;
        Rd(UART0_OFF_DR);
    }
}

//------------------------------------------------------------------------------
// IST
//
DWORD CPl011Serial::ThreadRun()
{
    HANDLE ah[2];
    DWORD dwWait, dwMis, dwIntr;
    int nPass;

    ah[0] = m_hISTEvent;
    ah[1] = m_hTxKick;

    while (!IsTerminated())
    {
        dwWait = WaitForMultipleObjects(2, ah, FALSE, m_fTxActive ? PL011_TX_POLL_MS : INFINITE);
        if (IsTerminated())
            break;

        dwIntr = 0;
        if (dwWait == WAIT_OBJECT_0)
        {
            dwMis = Rd(UART0_OFF_MIS);

            if (dwMis & PL011_ERR_INTS)
            {
                // The errors are also flagged per character in DR, where
                // ReceiveInterruptHandler reports them.
                Wr(UART0_OFF_ICR, dwMis & PL011_ERR_INTS);
                dwIntr |= INTR_LINE | INTR_RX;
            }
            if (dwMis & PL011_RX_INTS)
                dwIntr |= INTR_RX;
            if (dwMis & IRQ_TX_BIT)
            {
                Wr(UART0_OFF_ICR, IRQ_TX_BIT);
                dwIntr |= INTR_TX;
            }
            if (dwMis & ~(PL011_ERR_INTS | PL011_RX_INTS | IRQ_TX_BIT))
                Wr(UART0_OFF_ICR, dwMis & ~(PL011_ERR_INTS | PL011_RX_INTS | IRQ_TX_BIT));

            // Receive: let the MDD read the FIFO, then clear RX/RT. If bytes
            // came in meanwhile (below the trigger level, so no new RX
            // interrupt), hand them over once more instead of waiting for
            // the next timeout.
            for (nPass = 0; nPass < 2 && dwIntr != 0; nPass++)
            {
                NotifyPDDInterrupt((INTERRUPT_TYPE)dwIntr);
                if (dwIntr & INTR_RX)
                    Wr(UART0_OFF_ICR, PL011_RX_INTS);
                dwIntr = 0;
                if ((Rd(UART0_OFF_FR) & FR_RXFE) == 0)
                    dwIntr = INTR_RX;
            }
            dwIntr = (dwMis & IRQ_TX_BIT) ? INTR_TX : 0;

            InterruptDone(m_dwSysIntr);
        }

        // Transmit completion the TX interrupt does not report (see top).
        if (m_fTxActive && !(dwIntr & INTR_TX) && (Rd(UART0_OFF_FR) & FR_TXFE))
            NotifyPDDInterrupt(INTR_TX);
    }
    return 0;
}

//------------------------------------------------------------------------------
// Configuration
//
void CPl011Serial::SetDefaultConfiguration()
{
    CSerialPDD::SetDefaultConfiguration();

    m_CommPorp.dwMaxBaud = BAUD_USER;
    m_CommPorp.dwProvCapabilities &= ~(PCF_DTRDSR | PCF_RLSD);
    if (!m_fRtsPin)
        m_CommPorp.dwProvCapabilities &= ~PCF_RTSCTS;
    m_CommPorp.dwSettableBaud |= BAUD_128K | BAUD_USER;
    m_CommPorp.dwSettableParams &= ~SP_RLSD;
}

BOOL CPl011Serial::SetDCB(LPDCB lpDCB)
{
    BOOL fRet = CSerialPDD::SetDCB(lpDCB);

    if (fRet && m_fRtsPin)
    {
        m_HardwareLock.Lock();
        m_dwCr &= ~(CR_RTSEN | PL011_CR_RTS);
        m_fRtsHandshake = FALSE;
        switch (m_DCB.fRtsControl)
        {
        case RTS_CONTROL_HANDSHAKE:
            // Hardware: RTS drops when the RX FIFO fills; the MDD also
            // clears/sets RTS around its own buffer (SetRTS below).
            m_fRtsHandshake = TRUE;
            m_dwCr |= CR_RTSEN;
            break;
        case RTS_CONTROL_ENABLE:
            m_dwCr |= PL011_CR_RTS;
            break;
        default:        // DISABLE; TOGGLE is driven by the MDD via SetRTS
            break;
        }
        WriteCr();
        m_HardwareLock.Unlock();
    }
    return fRet;
}

BOOL CPl011Serial::SetBaudRate(ULONG BaudRate, BOOL bIrModule)
{
    DWORD dwDiv64;

    UNREFERENCED_PARAMETER(bIrModule);

    if ((BaudRate == 0) || (BaudRate > m_dwClock / 16))
        return FALSE;

    // clock / (16 * baud) in 16.6 fixed point, rounded
    dwDiv64 = (DWORD)(((ULONGLONG)m_dwClock * 4 + BaudRate / 2) / BaudRate);
    if ((dwDiv64 >> 6) == 0 || (dwDiv64 >> 6) > IBRD_MASK)
        return FALSE;

    m_HardwareLock.Lock();
    m_dwIbrd = dwDiv64 >> 6;
    m_dwFbrd = dwDiv64 & BBRD_MASK;
    ProgramLine();
    m_HardwareLock.Unlock();
    return TRUE;
}

BOOL CPl011Serial::SetByteSize(ULONG ByteSize)
{
    DWORD dwWlen;

    switch (ByteSize)
    {
    case 5: dwWlen = LCRH_WLEN_5BITS; break;
    case 6: dwWlen = LCRH_WLEN_6BITS; break;
    case 7: dwWlen = LCRH_WLEN_7BITS; break;
    case 8: dwWlen = LCRH_WLEN_8BITS; break;
    default: return FALSE;
    }

    m_HardwareLock.Lock();
    m_dwLcrh = (m_dwLcrh & ~LCRH_WLEN_MASK) | dwWlen;
    ProgramLine();
    m_HardwareLock.Unlock();
    return TRUE;
}

BOOL CPl011Serial::SetParity(ULONG Parity)
{
    DWORD dwBits;

    // Stick parity (SPS): EPS = 0 sends 1 (mark), EPS = 1 sends 0 (space).
    switch (Parity)
    {
    case NOPARITY:      dwBits = 0; break;
    case ODDPARITY:     dwBits = LCRH_PEN; break;
    case EVENPARITY:    dwBits = LCRH_PEN | LCRH_EPS; break;
    case MARKPARITY:    dwBits = LCRH_PEN | LCRH_SPS; break;
    case SPACEPARITY:   dwBits = LCRH_PEN | LCRH_EPS | LCRH_SPS; break;
    default: return FALSE;
    }

    m_HardwareLock.Lock();
    m_dwLcrh = (m_dwLcrh & ~(LCRH_PEN | LCRH_EPS | LCRH_SPS)) | dwBits;
    ProgramLine();
    m_HardwareLock.Unlock();
    return TRUE;
}

BOOL CPl011Serial::SetStopBits(ULONG StopBits)
{
    DWORD dwBits;

    switch (StopBits)
    {
    case ONESTOPBIT:    dwBits = 0; break;
    case TWOSTOPBITS:   dwBits = LCRH_STP2; break;
    default: return FALSE;      // no 1.5 stop bits on the PL011
    }

    m_HardwareLock.Lock();
    m_dwLcrh = (m_dwLcrh & ~LCRH_STP2) | dwBits;
    ProgramLine();
    m_HardwareLock.Unlock();
    return TRUE;
}

void CPl011Serial::SetBreak(BOOL bSet)
{
    m_HardwareLock.Lock();
    m_fBreak = bSet;
    Wr(UART0_OFF_LCRH, m_dwLcrh | (m_fBreak ? LCRH_BRK : 0));
    m_HardwareLock.Unlock();
}

//------------------------------------------------------------------------------
// Line: Open calls InitLine(TRUE) after the line settings, Close calls
// InitLine(FALSE) after the transmitter has drained.
//
BOOL CPl011Serial::InitLine(BOOL bInit)
{
    m_HardwareLock.Lock();
    if (bInit)
    {
        Wr(UART0_OFF_ICR, PL011_ICR_ALL);
        m_dwCr |= CR_UARTEN | CR_TXE | CR_RXE;
    }
    else
    {
        m_dwCr &= ~(CR_UARTEN | CR_TXE | CR_RXE | CR_RTSEN | PL011_CR_RTS);
        m_fBreak = FALSE;
        Wr(UART0_OFF_LCRH, m_dwLcrh);
    }
    WriteCr();
    m_HardwareLock.Unlock();
    return TRUE;
}

void CPl011Serial::LineInterruptHandler()
{
    // Errors are taken per character in ReceiveInterruptHandler.
}

//------------------------------------------------------------------------------
// Transmit
//
BOOL CPl011Serial::InitXmit(BOOL bInit)
{
    DWORD dwMs;

    if (bInit)
    {
        m_fTxActive = FALSE;
        SetImsc(0, IRQ_TX_BIT);
    }
    else
    {
        // Let the FIFO drain before Close turns the UART off (75 baud:
        // 16 characters take about 2 s).
        for (dwMs = 0; dwMs < 3000; dwMs++)
        {
            if ((Rd(UART0_OFF_FR) & (FR_TXFE | FR_BUSY)) == FR_TXFE)
                break;
            Sleep(1);
        }
        m_fTxActive = FALSE;
        SetImsc(0, IRQ_TX_BIT);
    }
    return TRUE;
}

void CPl011Serial::XmitInterruptHandler(PUCHAR pTxBuffer, ULONG *pBuffLen)
{
    ULONG ulAvail, ulSent = 0;
    BOOL fWasActive;

    if ((pBuffLen == NULL) || (*pBuffLen == 0) || (pTxBuffer == NULL))
    {
        // Nothing (more) to send: the write is complete.
        m_fTxActive = FALSE;
        SetImsc(0, IRQ_TX_BIT);
        if (pBuffLen != NULL)
            *pBuffLen = 0;
        return;
    }

    ulAvail = *pBuffLen;
    m_HardwareLock.Lock();
    while ((ulSent < ulAvail) && ((Rd(UART0_OFF_FR) & FR_TXFF) == 0))
    {
        Wr(UART0_OFF_DR, pTxBuffer[ulSent]);
        ulSent++;
    }
    m_dwImsc |= IRQ_TX_BIT;
    Wr(UART0_OFF_IMSC, m_dwImsc);
    fWasActive = m_fTxActive;
    m_fTxActive = TRUE;
    m_HardwareLock.Unlock();

    *pBuffLen = ulSent;

    // Wake the IST so that it starts polling for the end of the write.
    if (!fWasActive)
        SetEvent(m_hTxKick);
}

void CPl011Serial::XmitComChar(UCHAR ComChar)
{
    DWORD dwMs;

    for (dwMs = 0; dwMs < 1000; dwMs++)
    {
        m_HardwareLock.Lock();
        if ((Rd(UART0_OFF_FR) & FR_TXFF) == 0)
        {
            Wr(UART0_OFF_DR, ComChar);
            m_HardwareLock.Unlock();
            return;
        }
        m_HardwareLock.Unlock();
        Sleep(1);
    }
}

BOOL CPl011Serial::EnableXmitInterrupt(BOOL bEnable)
{
    if (bEnable)
        SetImsc(IRQ_TX_BIT, 0);
    else
        SetImsc(0, IRQ_TX_BIT);
    return TRUE;
}

BOOL CPl011Serial::CancelXmit()
{
    // The PL011 can only flush its TX FIFO together with the RX FIFO (FEN),
    // so what is already in the FIFO (up to 16 bytes) still goes out.
    m_fTxActive = FALSE;
    SetImsc(0, IRQ_TX_BIT);
    return TRUE;
}

//------------------------------------------------------------------------------
// Receive
//
BOOL CPl011Serial::InitReceive(BOOL bInit)
{
    m_HardwareLock.Lock();
    if (bInit)
    {
        DrainRxFifo();
        Wr(UART0_OFF_ICR, PL011_RX_INTS | PL011_ERR_INTS);
        Wr(UART0_OFF_IFLS, IFLS_RX_12FULL | IFLS_TX_18FULL);
        m_dwImsc |= PL011_RX_INTS | PL011_ERR_INTS;
    }
    else
    {
        m_dwImsc &= ~(PL011_RX_INTS | PL011_ERR_INTS);
    }
    Wr(UART0_OFF_IMSC, m_dwImsc);
    m_HardwareLock.Unlock();
    return TRUE;
}

ULONG CPl011Serial::ReceiveInterruptHandler(PUCHAR pRxBuffer, ULONG *pBufflen)
{
    ULONG ulRoom, ulStored = 0, ulErrors = 0;
    DWORD dwData;
    UCHAR uch;
    BOOL fBreak = FALSE;

    if ((pRxBuffer == NULL) || (pBufflen == NULL))
        return 0;

    ulRoom = *pBufflen;
    m_fRxCanceled = FALSE;

    m_HardwareLock.Lock();
    while ((ulRoom != 0) && !m_fRxCanceled && ((Rd(UART0_OFF_FR) & FR_RXFE) == 0))
    {
        dwData = Rd(UART0_OFF_DR);
        if (dwData & DR_OE)
            ulErrors |= CE_OVERRUN;
        if (dwData & DR_BE)
        {
            // A break arrives as a 0 character with BE set; not data.
            ulErrors |= CE_BREAK;
            fBreak = TRUE;
            continue;
        }
        if (dwData & DR_PE)
            ulErrors |= CE_RXPARITY;
        if (dwData & DR_FE)
            ulErrors |= CE_FRAME;

        uch = (UCHAR)(dwData & DR_DATAMASK);
        if (DataReplaced(&uch, (dwData & (DR_PE | DR_FE)) != 0))
        {
            *pRxBuffer++ = uch;
            ulRoom--;
            ulStored++;
        }
    }
    m_HardwareLock.Unlock();

    if (m_fRxCanceled)
        ulStored = 0;
    *pBufflen = ulStored;

    if (fBreak)
        EventCallback(EV_BREAK);
    if (ulErrors != 0)
        SetReceiveError(ulErrors);
    return 0;
}

ULONG CPl011Serial::CancelReceive()
{
    m_fRxCanceled = TRUE;
    m_HardwareLock.Lock();
    DrainRxFifo();
    Wr(UART0_OFF_ICR, PL011_RX_INTS);
    m_HardwareLock.Unlock();
    return 0;
}

//------------------------------------------------------------------------------
// Modem lines
//
BOOL CPl011Serial::InitModem(BOOL bInit)
{
    UNREFERENCED_PARAMETER(bInit);
    return TRUE;
}

ULONG CPl011Serial::GetModemStatus()
{
    // No CTS (CTS0 would be GPIO16, the status LED), DSR or DCD lines: report
    // CTS and DSR on so that output flow control never stalls.
    return MS_CTS_ON | MS_DSR_ON;
}

void CPl011Serial::SetRTS(BOOL bSet)
{
    if (!m_fRtsPin)
        return;

    m_HardwareLock.Lock();
    if (m_fRtsHandshake)
    {
        // The MDD's own buffer: hand RTS back to the FIFO level (set) or
        // hold it off (clear).
        if (bSet)
            m_dwCr |= CR_RTSEN;
        else
            m_dwCr &= ~(CR_RTSEN | PL011_CR_RTS);
    }
    else
    {
        if (bSet)
            m_dwCr |= PL011_CR_RTS;
        else
            m_dwCr &= ~PL011_CR_RTS;
    }
    WriteCr();
    m_HardwareLock.Unlock();
}

//------------------------------------------------------------------------------
// MDD hooks
//
CSerialPDD *CreateSerialObject(LPTSTR lpActivePath, PVOID pMdd, PHWOBJ pHwObj, DWORD DeviceArrayIndex)
{
    CPl011Serial *pPdd;

    UNREFERENCED_PARAMETER(DeviceArrayIndex);

    pPdd = new CPl011Serial(lpActivePath, pMdd, pHwObj);
    if ((pPdd != NULL) && !pPdd->Init())
    {
        delete pPdd;
        pPdd = NULL;
    }
    return pPdd;
}

void DeleteSerialObject(CSerialPDD *pSerialObj)
{
    if (pSerialObj != NULL)
        delete pSerialObj;
}
