//
// cdwchcd.h
//
// CDwcHcd: the host controller object the CE USB 2.0 host library (hcd2lib)
// talks to. It owns the hardware (CDwcCore), the interrupt thread, the root
// port state and the host channel table.
//
#ifndef __CDWCHCD_H__
#define __CDWCHCD_H__

#include <windows.h>
#include <globals.hpp>
#include <hcd.hpp>
#include "dwccore.h"
#include <usbisoch.h>

class CDwcPipe;
struct _DWC_TRANSFER;

#define DWC_MAX_CHANNELS        16

// Software port change bits (reported to the root hub code)
#define DWC_PC_CONNECT          0x01
#define DWC_PC_ENABLE           0x02
#define DWC_PC_OVERCURRENT      0x04

// CDwcPipe::ServiceFrameWait: the pipe does not wait for a frame
#define DWC_NO_FRAME_WAIT       0xFFFFFFFF
#define DWC_PORT_DOWN_WAIT_MS   100     // frame waits while the port is down

class CDwcHcd : public CHcd
{
public:
    CDwcHcd(IN LPVOID pvPddObject, IN CPhysMem *pCPhysMem,
            IN LPCWSTR szDriverRegistryKey, IN DWORD dwSysIntr);
    virtual ~CDwcHcd();

    // CHcd interface
    virtual BOOL DeviceInitialize(void);
    virtual void DeviceDeInitialize(void);

    virtual BOOL GetFrameNumber(OUT LPDWORD lpdwFrameNumber);
    virtual BOOL GetFrameLength(OUT LPUSHORT lpuFrameLength);
    virtual BOOL SetFrameLength(IN HANDLE hEvent, IN USHORT uFrameLength);
    virtual BOOL StopAdjustingFrame(void);

    virtual VOID PowerMgmtCallback(IN BOOL fOff);
    virtual DWORD GetNumOfPorts();

    virtual BOOL DidPortStatusChange(IN const UCHAR port);
    virtual BOOL GetPortStatus(IN const UCHAR port, OUT USB_HUB_AND_PORT_STATUS& rStatus);
    virtual BOOL RootHubFeature(IN const UCHAR port, IN const UCHAR setOrClearFeature,
                                IN const USHORT feature);
    virtual BOOL ResetAndEnablePort(IN const UCHAR port);
    virtual void DisablePort(IN const UCHAR port);
    virtual BOOL WaitForPortStatusChange(HANDLE hHubChanged);

    virtual LPCTSTR GetControllerName(void) const;
    virtual DWORD SetCapability(DWORD dwCap);
    virtual DWORD GetCapability();

    // CDeviceGlobal interface. One CDwcTt per full/low speed device behind a
    // high speed hub carries that TT's split-transaction bandwidth bookkeeping.
    virtual PVOID AddedTt(UCHAR uHubAddress, UCHAR uPort);
    virtual BOOL DeleteTt(UCHAR uHubAddress, UCHAR uPort, PVOID ttContext);

    // Services for the pipes. One lock protects the channel table, the
    // pipe list, all transfer queues and the channel registers.
    void LockHc(void)               { EnterCriticalSection(&m_csHc); }
    void UnlockHc(void)             { LeaveCriticalSection(&m_csHc); }
    CDwcCore *Core(void)            { return &m_core; }
    CPhysMem *GetPhysMem(void)      { return m_pMem; }
    DWORD BusAddress(ULONG pa) const { return (DWORD)pa + m_dwDmaBusOffset; }
    BOOL IsPortEnabled(void) const  { return (m_core.ReadPort() & HPRT0_ENA) ? TRUE : FALSE; }

    // All of these are called with the lock held
    int  AllocChannel(CDwcPipe *pOwner);
    void FreeChannel(int iChannel);
    void AddPipe(CDwcPipe *pPipe);
    void RemovePipe(CDwcPipe *pPipe);

    // An interrupt split wants to start in this frame. FALSE: it has to wait
    // for another one, because a low speed split does not share its frame.
    // Lock held.
    BOOL TakeSplitFrame(DWORD dwFrame, BOOL fLowSpeed, BOOL fForce);

    // Interrupt pipes waiting for their scheduled frame. Lock held.
    void FrameWaiterAdd(void);
    void FrameWaitChanged(void)     { m_fFrameScan = TRUE; }
    void FrameWaiterRemove(void);
    void WakeIst(void)              { SetEvent(m_hIntrEvent); }

    // Isochronous packets from the OAL's ISR (usbisoch.h). It has one stream:
    // NULL if the OAL has no such ISR, or another pipe uses it. Lock held.
    RASPI_USBISOCH *TakeIsoch(CDwcPipe *pPipe);
    void GiveIsoch(CDwcPipe *pPipe);
    // Packets (in ms) that are reported as sent before they are (cisoch.cpp)
    DWORD IsochQueueMs(void) const  { return m_dwIsochQueueMs; }
    // Stop the stream. When this returns the ISR does not touch it any more.
    void StopIsoch(void);

private:
    static DWORD WINAPI IstStub(LPVOID lpv);
    DWORD Ist(void);
    void HandlePort(void);
    void HandleDisconnect(struct _DWC_TRANSFER **ppDone);
    void HandleChannels(struct _DWC_TRANSFER **ppDone);
    DWORD ServiceFrameWaits(void);
    void StopIst(void);
    void SetSof(BOOL fOn);
    void CollectIsoch(struct _DWC_TRANSFER **ppDone);

    CDwcCore            m_core;
    CPhysMem * const    m_pMem;
    DWORD               m_dwSysIntr;
    DWORD               m_dwDmaBusOffset;
    DWORD               m_dwCapability;

    CRITICAL_SECTION    m_csHc;
    HANDLE              m_hIntrEvent;
    HANDLE              m_hPortEvent;       // set when the root port changed
    HANDLE              m_hIst;
    DWORD               m_dwIstId;
    BOOL                m_fIntrInitialized;
    volatile BOOL       m_fStop;

    volatile DWORD      m_dwPortChange;     // DWC_PC_xxx
    volatile BOOL       m_fInReset;         // ResetAndEnablePort in progress
    volatile BOOL       m_fDisableRequested;// DisablePort was called

    CDwcPipe *          m_apChannelOwner[DWC_MAX_CHANNELS];
    CDwcPipe *          m_pPipeList;
    DWORD               m_dwSplitFrame;     // frame of the last interrupt split
    BOOL                m_fSplitFrameLow;   // a low speed split started in it
    DWORD               m_dwFrameWaiters;   // interrupt pipes waiting for a frame
    // Result of the last look at them (ServiceFrameWaits)
    BOOL                m_fFrameScan;       // it is out of date
    DWORD               m_dwFrameScanTick;  // tick count when it was made
    DWORD               m_dwFrameScanMs;    // next poll due after this many ms

    BOOL                m_fIsochIsr;        // registry IsochIsr
    DWORD               m_dwIsochQueueMs;   // registry IsochQueueMs
    RASPI_USBISOCH *    m_pIsoch;           // shared with the OAL's ISR, or NULL
    CDwcPipe *          m_pIsochOwner;      // pipe whose stream it runs
    BOOL                m_fMaskChanged;     // InterruptDone has to set the new mask
};

#endif // __CDWCHCD_H__
