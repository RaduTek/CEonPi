//
// CEonPi BSP: COM1 driver for the BCM2835 UART0 (ARM PL011).
//
// PDD class under Microsoft's serial MDD (com_mdd2.lib) and its C++ PDD
// helper (serpddcm.lib, CSerialPDD). See docs\serial.md.
//
#ifndef __PL011SER_H
#define __PL011SER_H

#include <cserpdd.h>

// Registry values (Drivers\BuiltIn\Serial1), besides the MDD's own.
#define PL011_REG_RTSPIN        TEXT("RtsPin")      // 1: GPIO17 is RTS0
#define PL011_REG_CLOCK         TEXT("ClockHz")     // optional clock override

class CPl011Serial : public CSerialPDD, public CMiniThread
{
public:
    CPl011Serial(LPTSTR lpActivePath, PVOID pMdd, PHWOBJ pHwObj);
    virtual ~CPl011Serial();
    virtual BOOL Init();
    virtual void PostInit();

    // Power (this BSP halts on suspend; kept simple)
    virtual void SerialRegisterBackup() {;};
    virtual void SerialRegisterRestore();

    virtual void SetDefaultConfiguration();
    virtual BOOL SetDCB(LPDCB lpDCB);

    // Transmit
    virtual BOOL  InitXmit(BOOL bInit);
    virtual void  XmitInterruptHandler(PUCHAR pTxBuffer, ULONG *pBuffLen);
    virtual void  XmitComChar(UCHAR ComChar);
    virtual BOOL  EnableXmitInterrupt(BOOL bEnable);
    virtual BOOL  CancelXmit();

    // Receive
    virtual BOOL  InitReceive(BOOL bInit);
    virtual ULONG ReceiveInterruptHandler(PUCHAR pRxBuffer, ULONG *pBufflen);
    virtual ULONG CancelReceive();

    // Modem lines: only RTS exists (GPIO17); CTS/DSR are reported on.
    virtual BOOL  InitModem(BOOL bInit);
    virtual void  ModemInterruptHandler() {;};
    virtual ULONG GetModemStatus();
    virtual void  SetDTR(BOOL bSet) { UNREFERENCED_PARAMETER(bSet); };
    virtual void  SetRTS(BOOL bSet);

    // Line
    virtual BOOL  InitLine(BOOL bInit);
    virtual void  LineInterruptHandler();
    virtual void  SetBreak(BOOL bSet);
    virtual BOOL  SetBaudRate(ULONG BaudRate, BOOL bIrModule);
    virtual BOOL  SetByteSize(ULONG ByteSize);
    virtual BOOL  SetParity(ULONG Parity);
    virtual BOOL  SetStopBits(ULONG StopBits);

private:
    virtual DWORD ThreadRun();      // IST

    DWORD Rd(DWORD dwOff) { return READ_REGISTER_ULONG((PULONG)(m_pRegs + dwOff / 4)); };
    void  Wr(DWORD dwOff, DWORD dwVal) { WRITE_REGISTER_ULONG((PULONG)(m_pRegs + dwOff / 4), dwVal); };
    void  WriteCr();
    void  SetImsc(DWORD dwSet, DWORD dwClear);
    void  ProgramLine();
    void  DrainRxFifo();
    DWORD GetUartClock();

    volatile DWORD *m_pRegs;
    DWORD   m_dwSysIntr;
    HANDLE  m_hISTEvent;
    HANDLE  m_hTxKick;

    DWORD   m_dwClock;      // UART reference clock (Hz)
    DWORD   m_dwIbrd;       // shadow registers
    DWORD   m_dwFbrd;
    DWORD   m_dwLcrh;       // without LCRH_BRK
    DWORD   m_dwCr;
    DWORD   m_dwImsc;
    BOOL    m_fBreak;

    BOOL    m_fRtsPin;      // GPIO17 muxed as RTS0 (registry RtsPin)
    BOOL    m_fRtsHandshake;
    volatile BOOL m_fTxActive;
    volatile BOOL m_fRxCanceled;
};

#endif
