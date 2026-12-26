//
// cisoch.cpp
//
// CDwcIsochPipe: isochronous OUT transfers. See cisoch.h.
//
// Locking as in cpipe.cpp: everything is protected by the controller lock.
//
#include <windows.h>
#include <globals.hpp>
#include <hcd.hpp>
#include "cdwchcd.h"
#include "cisoch.h"
#include "dwclog.h"

static DWORD PacketSlot(LPCUSB_ENDPOINT_DESCRIPTOR p)
{
    // The core's DMA wants word aligned addresses
    return ((p->wMaxPacketSize & 0x7FF) + 3) & ~3;
}

static DWORD PacketPeriod(LPCUSB_ENDPOINT_DESCRIPTOR p)
{
    DWORD b = p->bInterval;

    // 2^(bInterval - 1) frames; 1024 keeps the frame arithmetic unambiguous
    // (2048 frames at high speed)
    if (b < 1)
        b = 1;
    if (b > 10)
        b = 10;
    return 1UL << (b - 1);
}

CDwcIsochPipe::CDwcIsochPipe(IN const LPCUSB_ENDPOINT_DESCRIPTOR lpEndpointDescriptor,
                             IN const BOOL fIsHighSpeed, IN const UCHAR bDeviceAddress,
                             IN const UCHAR bHubAddress, IN const UCHAR bHubPort,
                             IN const PVOID ttContext, IN CDwcHcd * const pHcd)
    : CDwcPipe(lpEndpointDescriptor, FALSE, fIsHighSpeed, bDeviceAddress, bHubAddress,
               bHubPort, ttContext, pHcd)
    , m_dwSlot(PacketSlot(lpEndpointDescriptor))
    , m_dwPeriod(PacketPeriod(lpEndpointDescriptor))
{
    int i;

    for (i = 0; i < DWC_ISOCH_PARTS; i++)
        m_aiChannel[i] = -1;
    m_dwBusy = 0;
    m_pIsr = NULL;
    m_lCollected = 0;
    m_dwPartError = USB_NO_ERROR;
    m_dwDueFrame = 0;
    m_dwArmFrame = 0;
    m_dwPackets = m_dwLate = m_dwFailed = m_dwLastHcint = 0;
    m_dwGaps = m_dwLongest = m_dwLongestAt = m_dwLoggedAt = 0;
    m_dwDry = m_dwDryMs = m_dwDryLongest = m_dwShort = 0;
    m_dwEndedAt = m_dwMostFrames = 0;
    m_fLastShort = FALSE;
}

CDwcIsochPipe::~CDwcIsochPipe()
{
    // Here, not only in the base class: its destructor cannot call AbortOne
    // of this class any more
    ClosePipe();
}

BOOL CDwcIsochPipe::IsSupported(void) const
{
    if (USB_ENDPOINT_DIRECTION_IN(m_bEndpointAddress) || m_fHighSpeed)
        return FALSE;
    return (!m_fDoSplit || m_wMaxPacket <= DWC_ISOCH_SPLIT_BYTES * DWC_ISOCH_PARTS);
}

HCD_REQUEST_STATUS CDwcIsochPipe::IssueTransfer(
                                IN const UCHAR address,
                                IN LPTRANSFER_NOTIFY_ROUTINE const lpfnCallback,
                                IN LPVOID const lpvCallbackParameter,
                                IN const DWORD dwFlags,
                                IN LPCVOID const lpvControlHeader,
                                IN const DWORD dwStartingFrame,
                                IN const DWORD dwFrames,
                                IN LPCDWORD const aLengths,
                                IN const DWORD dwBufferSize,
                                IN_OUT LPVOID const lpvBuffer,
                                IN const ULONG paBuffer,
                                IN LPCVOID const lpvCancelId,
                                OUT LPDWORD const adwIsochErrors,
                                OUT LPDWORD const adwIsochLengths,
                                OUT LPBOOL const lpfComplete,
                                OUT LPDWORD const lpdwBytesTransferred,
                                OUT LPDWORD const lpdwError)
{
    DWC_TRANSFER *pTransfer, *pTail;
    CPhysMem *pMem = m_pHcd->GetPhysMem();
    DWORD i, dwLen, dwOffset, dwNow, dwError = 0;
    BOOL fOk = TRUE;

    UNREFERENCED_PARAMETER(lpvControlHeader);
    UNREFERENCED_PARAMETER(paBuffer);       // always copied: packets need word alignment

    if (lpfComplete == NULL || lpdwBytesTransferred == NULL || lpdwError == NULL ||
        aLengths == NULL || adwIsochErrors == NULL || adwIsochLengths == NULL ||
        lpvBuffer == NULL || dwFrames == 0 || dwFrames > DWC_ISOCH_MAX_FRAMES ||
        (dwFlags & USB_IN_TRANSFER))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return requestFailed;
    }

    pTransfer = (DWC_TRANSFER *)LocalAlloc(LPTR, sizeof(DWC_TRANSFER));
    if (pTransfer == NULL)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return requestFailed;
    }

    pTransfer->bAddress = address;
    pTransfer->lpfnCallback = lpfnCallback;
    pTransfer->lpvCallbackParameter = lpvCallbackParameter;
    pTransfer->dwFlags = dwFlags;
    pTransfer->dwBufferSize = dwBufferSize;
    pTransfer->lpvBuffer = lpvBuffer;
    pTransfer->lpvCancelId = lpvCancelId;
    pTransfer->lpfComplete = lpfComplete;
    pTransfer->lpdwBytesTransferred = lpdwBytesTransferred;
    pTransfer->lpdwError = lpdwError;
    pTransfer->dwUsbError = USB_NOT_COMPLETE_ERROR;
    pTransfer->dwStage = DWC_STAGE_DATA;
    pTransfer->dwIsochFrames = dwFrames;
    pTransfer->lpdwIsochErrors = adwIsochErrors;
    pTransfer->lpdwIsochLengths = adwIsochLengths;
    pTransfer->pIsoch = (DWC_ISOCH_PACKET *)LocalAlloc(LPTR, dwFrames * sizeof(DWC_ISOCH_PACKET));

    if (pTransfer->pIsoch == NULL ||
        !pMem->AllocateMemory(DEBUG_PARAM(TEXT("DWC isoch buffer"))
                              dwFrames * m_dwSlot, &pTransfer->pDataVa, CPHYSMEM_FLAG_NOBLOCK))
    {
        pTransfer->pDataVa = NULL;
        FreeTransfer(m_pHcd, pTransfer);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return requestFailed;
    }
    pTransfer->paData = pMem->VaToPa(pTransfer->pDataVa);

    __try
    {
        dwOffset = 0;
        for (i = 0; i < dwFrames && fOk; i++)
        {
            dwLen = aLengths[i];
            if (dwLen > m_wMaxPacket || dwLen > dwBufferSize - dwOffset)
            {
                fOk = FALSE;
            }
            else
            {
                memcpy(pTransfer->pDataVa + i * m_dwSlot, (PUCHAR)lpvBuffer + dwOffset, dwLen);
                pTransfer->pIsoch[i].dwLength = dwLen;
                pTransfer->pIsoch[i].dwError = USB_NOT_ACCESSED_ERROR;
                dwOffset += dwLen;
            }
        }
        *lpfComplete = FALSE;
        *lpdwBytesTransferred = 0;
        *lpdwError = USB_NOT_COMPLETE_ERROR;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        fOk = FALSE;
    }
    if (!fOk)
    {
        FreeTransfer(m_pHcd, pTransfer);
        SetLastError(ERROR_INVALID_PARAMETER);
        return requestFailed;
    }

    m_pHcd->LockHc();

    if (!m_fOpen || !m_pHcd->IsPortEnabled())
    {
        dwError = ERROR_BROKEN_PIPE;
    }
    else if (m_pHead == NULL)
    {
        if (m_dwEndedAt != 0)
        {
            dwNow = GetTickCount() - m_dwEndedAt;
            if (dwNow < DWC_ISOCH_DRY_MS)
            {
                m_dwDry++;
                m_dwDryMs += dwNow;
                if (dwNow > m_dwDryLongest)
                    m_dwDryLongest = dwNow;
                if (m_fLastShort)
                    m_dwShort++;
            }
        }
        // A new stream. Packets of later transfers follow without a gap.
        dwNow = m_pHcd->Core()->CurFrame() / m_dwUnitsPerMs;
        if (dwFlags & USB_START_ISOCH_ASAP)
            m_dwDueFrame = (dwNow + 1) & FrameMask();
        else
            m_dwDueFrame = dwStartingFrame & FrameMask();
        if (((m_dwDueFrame - dwNow - 1) & FrameMask()) > FrameMask() / 2)
        {
            dwError = ERROR_CAN_NOT_COMPLETE;   // that frame is over
        }
        else
        {
            m_pHead = pTransfer;
            if (IsrStart((dwFlags & USB_START_ISOCH_ASAP) != 0, address))
            {
                IsrFeed();
                IsrRun();
            }
            else
            {
                // Any frame value does: ServiceFrameWait uses m_dwDueFrame
                ScheduleFrame(0);
            }
        }
    }
    else
    {
        pTail = m_pHead;
        while (pTail->pNext != NULL)
            pTail = pTail->pNext;
        pTail->pNext = pTransfer;
        if (m_fLastShort)
            m_dwShort++;
        if (m_pIsr != NULL)
        {
            IsrFeed();
            if (m_pHcd->IsochQueueMs() != 0)
                m_pHcd->WakeIst();      // IsrReport
        }
    }

    if (dwError == 0)
    {
        if (dwFrames > m_dwMostFrames)
            m_dwMostFrames = dwFrames;
        m_fLastShort = (dwFrames < m_dwMostFrames || aLengths[dwFrames - 1] < aLengths[0]);
    }

    m_pHcd->UnlockHc();

    if (dwError != 0)
    {
        FreeTransfer(m_pHcd, pTransfer);
        __try
        {
            *lpdwError = USB_DEVICE_NOT_RESPONDING_ERROR;
            *lpfComplete = TRUE;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        SetLastError(dwError);
        return requestFailed;
    }
    return requestOK;
}

// The channels are kept for the whole stream, so that no packet has to wait
// for one. Lock held.
BOOL CDwcIsochPipe::GetChannels(void)
{
    int i, iCount = (m_fDoSplit && m_wMaxPacket > DWC_ISOCH_SPLIT_BYTES) ? 2 : 1;

    for (i = 0; i < iCount; i++)
    {
        if (m_aiChannel[i] < 0)
            m_aiChannel[i] = m_pHcd->AllocChannel(this);
        if (m_aiChannel[i] < 0)
            return FALSE;
    }
    return TRUE;
}

// Lock held
void CDwcIsochPipe::FreeChannels(void)
{
    int i, iChannel;

    for (i = 0; i < DWC_ISOCH_PARTS; i++)
    {
        iChannel = m_aiChannel[i];
        m_aiChannel[i] = -1;
        if (iChannel >= 0)
        {
            m_pHcd->Core()->ChannelRelease((DWORD)iChannel);
            m_pHcd->FreeChannel(iChannel);
        }
    }
}

// Nothing is queued any more. Lock held.
void CDwcIsochPipe::StreamEnd(void)
{
    ClearFrameWait();
    if (m_pIsr != NULL)
    {
        m_pHcd->StopIsoch();
        if (m_pIsr->dwLongest > m_dwLongest)
        {
            m_dwLongest = m_pIsr->dwLongest;
            m_dwLongestAt = m_dwPackets + m_dwLate + m_pIsr->dwLongestAt;
        }
        m_dwPackets += m_pIsr->dwSent + m_pIsr->dwFailed;
        m_dwLate += m_pIsr->dwLate;
        m_dwFailed += m_pIsr->dwFailed;
        m_dwGaps += m_pIsr->dwGaps;
        if (m_pIsr->dwFailed != 0)
            m_dwLastHcint = m_pIsr->dwLastHcint;
        m_pIsr = NULL;
        m_pHcd->GiveIsoch(this);
        m_pHcd->WakeIst();              // its InterruptDone turns start of frame off
    }
    FreeChannels();
    m_dwEndedAt = GetTickCount() | 1;
    // Also in Release images, but only if something was lost, and not often: a
    // line takes about 10 ms on the serial port. Under load the client's queue
    // runs empty again and again, and a line each time would delay the next
    // packets so that it runs empty once more.
    if ((m_dwLate != 0 || m_dwFailed != 0 || m_dwDry != 0 || m_dwShort != 0) &&
        (m_dwLoggedAt == 0 || GetTickCount() - m_dwLoggedAt >= DWC_ISOCH_LOG_MS))
    {
        RETAILMSG(1, (TEXT("DWCHCI: isochronous ep 0x%02x: %d packets, %d dropped (late) in %d gaps, longest %d at %d, %d failed (HCINT 0x%x)\r\n"),
                      m_bEndpointAddress, m_dwPackets, m_dwLate, m_dwGaps, m_dwLongest,
                      m_dwLongestAt, m_dwFailed, m_dwLastHcint));
        if (m_dwDry != 0 || m_dwShort != 0)
            RETAILMSG(1, (TEXT("DWCHCI: isochronous ep 0x%02x: client late: ran dry %d times, %d ms, longest %d; %d short transfers\r\n"),
                          m_bEndpointAddress, m_dwDry, m_dwDryMs, m_dwDryLongest, m_dwShort));
        m_dwDry = m_dwDryMs = m_dwDryLongest = m_dwShort = 0;
        m_dwLoggedAt = GetTickCount() | 1;
        m_dwPackets = m_dwLate = m_dwFailed = m_dwLastHcint = 0;
        m_dwGaps = m_dwLongest = m_dwLongestAt = 0;
    }
}

//-----------------------------------------------------------------------
// Packets from the OAL's ISR (usbisoch.h). All with the lock held.
//

// Prepare a new stream. FALSE: the interrupt thread has to send it.
BOOL CDwcIsochPipe::IsrStart(BOOL fAsap, UCHAR bAddress)
{
    RASPI_USBISOCH *p;
    int i;

    if (!m_fDoSplit)
        return FALSE;
    p = m_pHcd->TakeIsoch(this);
    if (p == NULL)
        return FALSE;
    if (!GetChannels())
    {
        m_pHcd->GiveIsoch(this);
        return FALSE;
    }
    m_pHcd->StopIsoch();                // not running; makes sure of the ISR

    for (i = 0; i < DWC_ISOCH_PARTS; i++)
    {
        p->adwChannel[i] = (DWORD)m_aiChannel[i];   // one of them may be -1: not used
        if (m_aiChannel[i] >= 0)
            m_pHcd->Core()->ChannelRelease((DWORD)m_aiChannel[i]);  // no interrupts of its own
    }
    p->dwChar = (m_wMaxPacket & HCCHAR_MPS_MASK)
              | ((DWORD)(m_bEndpointAddress & 0xF) << HCCHAR_EPNUM_SHIFT)
              | (1UL << HCCHAR_EPTYPE_SHIFT)
              | (3UL << HCCHAR_MULTICNT_SHIFT)      // as in ChannelStart
              | ((DWORD)(bAddress & 0x7F) << HCCHAR_DEVADDR_SHIFT);
    p->dwSplit = HCSPLT_SPLTENA
               | (((DWORD)m_bHubAddress << HCSPLT_HUBADDR_SHIFT) & HCSPLT_HUBADDR_MASK)
               | (((DWORD)m_bHubPort << HCSPLT_PRTADDR_SHIFT) & HCSPLT_PRTADDR_MASK);
    p->dwPartBytes = DWC_ISOCH_SPLIT_BYTES;
    p->dwLastStart = DWC_ISOCH_LAST_START;
    p->dwGuard = DWC_ISOCH_GUARD_CLOCKS;
    p->dwStuckFrames = DWC_ISOCH_STUCK_FRAMES;
    p->dwPeriod = m_dwPeriod;
    p->fSynced = !fAsap;
    p->dwDueFrame = m_dwDueFrame;
    p->fBusy = FALSE;
    p->dwHead = p->dwTail = 0;
    p->dwSent = p->dwLate = p->dwFailed = p->dwLastHcint = 0;
    p->dwGaps = p->dwLongest = p->dwLongestAt = 0;
    m_lCollected = 0;
    m_pIsr = p;
    return TRUE;
}

// Give the ISR as many packets as fit in its ring
void CDwcIsochPipe::IsrFeed(void)
{
    DWC_TRANSFER *pTransfer;
    RASPI_USBISOCH_PACKET *pPacket;
    LONG lHead = m_pIsr->dwHead;

    for (pTransfer = m_pHead; pTransfer != NULL; pTransfer = pTransfer->pNext)
    {
        while (pTransfer->dwIsochQueued < pTransfer->dwIsochFrames)
        {
            // Not before the results of the old packets are collected
            if (lHead - m_lCollected >= RASPI_USBISOCH_RING)
                break;
            pPacket = &m_pIsr->aPacket[lHead & (RASPI_USBISOCH_RING - 1)];
            pPacket->dwDma = m_pHcd->BusAddress(pTransfer->paData + pTransfer->dwIsochQueued * m_dwSlot);
            pPacket->dwLength = pTransfer->pIsoch[pTransfer->dwIsochQueued].dwLength;
            pPacket->dwStatus = RASPI_USBISOCH_QUEUED;
            pTransfer->dwIsochQueued++;
            // At the end of a transfer, and in between for a long one
            pPacket->fNotify = (pTransfer->dwIsochQueued == pTransfer->dwIsochFrames ||
                                (lHead & (RASPI_USBISOCH_RING / 4 - 1)) == 0);
            lHead++;
        }
        if (pTransfer->dwIsochQueued < pTransfer->dwIsochFrames)
            break;
    }
    InterlockedExchange(&m_pIsr->dwHead, lHead);    // publishes the packets
}

void CDwcIsochPipe::IsrRun(void)
{
    InterlockedExchange(&m_pIsr->fRun, TRUE);
    m_pHcd->WakeIst();                  // its InterruptDone turns start of frame on
}

// Take the finished packets out of the ring. Finished transfers go to *ppDone.
void CDwcIsochPipe::IsrCollect(DWC_TRANSFER **ppDone)
{
    LONG lTail = InterlockedCompareExchange(&m_pIsr->dwTail, 0, 0);
    DWC_TRANSFER *pTransfer;
    DWC_ISOCH_PACKET *pPacket;

    for (; m_lCollected != lTail && (pTransfer = m_pHead) != NULL; m_lCollected++)
    {
        pPacket = &pTransfer->pIsoch[pTransfer->dwIsochNext++];
        switch (m_pIsr->aPacket[m_lCollected & (RASPI_USBISOCH_RING - 1)].dwStatus)
        {
        case RASPI_USBISOCH_SENT:
            pPacket->dwError = USB_NO_ERROR;
            pTransfer->cbDone += pPacket->dwLength;
            break;
        case RASPI_USBISOCH_LATE:
            pPacket->dwError = USB_NOT_ACCESSED_ERROR;
            break;
        default:
            pPacket->dwError = USB_ISOCH_ERROR;
            break;
        }
        if (pTransfer->dwIsochNext >= pTransfer->dwIsochFrames)
        {
            m_pHead = pTransfer->pNext;
            if (pTransfer->fReported)
                FreeTransfer(m_pHcd, pTransfer);
            else
                AppendDone(pTransfer, USB_NO_ERROR, ppDone);
        }
    }
}

// Tell the client that a transfer is complete while its last IsochQueueMs are
// still in the ring (the data is a copy). CE's usbaudio.dll has two transfers
// of 25 ms and issues the next one only when one is complete. That is too
// little on a busy CPU: the stream ran dry up to 30 times a second on a Pi 1
// while Media Player read from a USB disk. This way it runs ahead.
//
// The client's part goes into a transfer of its own, which is completed without
// the lock like every other; the original stays queued without a client.
void CDwcIsochPipe::IsrReport(DWC_TRANSFER **ppDone)
{
    DWC_TRANSFER *pTransfer, *pReport;
    DWORD i, dwAhead = 0;

    for (pTransfer = m_pHead; pTransfer != NULL; pTransfer = pTransfer->pNext)
    {
        dwAhead += (pTransfer->dwIsochFrames - pTransfer->dwIsochNext) * m_dwPeriod;
        if (dwAhead > m_pHcd->IsochQueueMs() ||
            pTransfer->dwIsochQueued < pTransfer->dwIsochFrames)
            break;
        if (pTransfer->fReported)
            continue;

        pReport = (DWC_TRANSFER *)LocalAlloc(LPTR, sizeof(DWC_TRANSFER));
        if (pReport == NULL)
            break;
        *pReport = *pTransfer;
        pReport->pDataVa = NULL;
        pReport->pIsoch = (DWC_ISOCH_PACKET *)LocalAlloc(LPTR,
                                pTransfer->dwIsochFrames * sizeof(DWC_ISOCH_PACKET));
        if (pReport->pIsoch == NULL)
        {
            LocalFree(pReport);
            break;
        }
        pReport->cbDone = 0;
        for (i = 0; i < pTransfer->dwIsochFrames; i++)
        {
            pReport->pIsoch[i].dwLength = pTransfer->pIsoch[i].dwLength;
            pReport->pIsoch[i].dwError = USB_NO_ERROR;
            pReport->cbDone += pTransfer->pIsoch[i].dwLength;
        }
        AppendDone(pReport, USB_NO_ERROR, ppDone);

        pTransfer->fReported = TRUE;
        pTransfer->lpfnCallback = NULL;
        pTransfer->lpvBuffer = NULL;
        pTransfer->lpvCancelId = NULL;
        pTransfer->lpfComplete = NULL;
        pTransfer->lpdwBytesTransferred = NULL;
        pTransfer->lpdwError = NULL;
        pTransfer->lpdwIsochErrors = NULL;
        pTransfer->lpdwIsochLengths = NULL;
    }
}

// Interrupt thread
void CDwcIsochPipe::OnIsochProgress(DWC_TRANSFER **ppDone)
{
    if (m_pIsr == NULL)
        return;
    IsrCollect(ppDone);
    if (m_pHead == NULL)
    {
        StreamEnd();
    }
    else
    {
        IsrFeed();
        IsrReport(ppDone);
    }
}

// AbortOne for a stream in the ISR: stop it, take the transfer out and start
// again with the rest. Called without the lock.
void CDwcIsochPipe::IsrAbort(DWC_TRANSFER *pTransfer, LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                             LPVOID lpvNotifyParameter)
{
    CDwcCore *pCore = m_pHcd->Core();
    DWC_TRANSFER **ppLink, *p, *pDone = NULL;
    DWORD i, dwWait;
    BOOL fFound = FALSE;

    m_pHcd->LockHc();
    if (m_pIsr != NULL)
    {
        m_pHcd->StopIsoch();
        if (m_pIsr->fBusy)
        {
            // The packet leaves its channels within a frame
            for (i = 0; i < m_pIsr->dwParts; i++)
            {
                for (dwWait = 0; dwWait < DWC_ISOCH_STUCK_FRAMES &&
                                 !(pCore->Rd(HCINT(m_aiChannel[i])) & HCINT_CHHLTD); dwWait++)
                    Sleep(1);
                pCore->ChannelForceOff((DWORD)m_aiChannel[i]);
            }
            m_pIsr->fBusy = FALSE;
            m_pIsr->dwSent++;
            m_pIsr->aPacket[m_pIsr->dwTail & (RASPI_USBISOCH_RING - 1)].dwStatus = RASPI_USBISOCH_SENT;
            m_pIsr->dwTail++;
        }
        IsrCollect(&pDone);
    }

    // Still queued? It may have completed meanwhile.
    for (ppLink = &m_pHead; *ppLink != NULL; ppLink = &(*ppLink)->pNext)
    {
        if (*ppLink == pTransfer)
        {
            *ppLink = pTransfer->pNext;
            pTransfer->pNext = NULL;
            pTransfer->dwUsbError = USB_CANCELED_ERROR;
            fFound = TRUE;
            break;
        }
    }

    if (m_pIsr != NULL)
    {
        if (m_pHead == NULL)
        {
            StreamEnd();
        }
        else
        {
            // The ring still holds the cancelled packets: fill it anew
            for (p = m_pHead; p != NULL; p = p->pNext)
                p->dwIsochQueued = p->dwIsochNext;
            m_pIsr->dwHead = m_pIsr->dwTail = 0;
            m_lCollected = 0;
            m_pIsr->fSynced = FALSE;
            IsrFeed();
            IsrRun();
        }
    }
    m_pHcd->UnlockHc();

    if (pDone != NULL)
        CompleteList(m_pHcd, pDone);
    if (!fFound)
        return;

    Complete(m_pHcd, pTransfer);
    if (lpCancelAddress != NULL)
    {
        __try
        {
            (*lpCancelAddress)(lpvNotifyParameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }
}

//-----------------------------------------------------------------------
// Packets from the interrupt thread
//

// Put the next packet of the transfer on the channels, to go out from the
// (micro)frame dwUnit on. Lock held.
//
// The second part of a split packet is armed together with the first: it has
// the other parity and is behind the first in the core's request queue, so it
// goes out in the microframe after it, whatever the thread does meanwhile.
void CDwcIsochPipe::Arm(DWC_TRANSFER *pTransfer, DWORD dwUnit)
{
    DWC_CHANNEL_SETUP s;
    DWORD dwLength = pTransfer->pIsoch[pTransfer->dwIsochNext].dwLength;
    DWORD dwDma = m_pHcd->BusAddress(pTransfer->paData + pTransfer->dwIsochNext * m_dwSlot);
    DWORD dwPart, dwParts = 1;

    if (m_fDoSplit && dwLength > DWC_ISOCH_SPLIT_BYTES)
        dwParts = 2;

    m_dwPartError = USB_NO_ERROR;
    m_dwPackets++;

    for (dwPart = 0; dwPart < dwParts; dwPart++)
    {
        memset(&s, 0, sizeof(s));
        s.dwDevAddr = pTransfer->bAddress;
        s.dwEpNum = m_bEndpointAddress & 0x0F;
        s.dwEpType = m_bEpType;
        s.dwMaxPacket = m_wMaxPacket;
        s.dwPid = HCTSIZ_PID_DATA0;
        s.dwPackets = 1;
        s.dwBytes = dwLength;
        s.dwDmaAddr = dwDma;
        s.fOddFrame = ((dwUnit + dwPart) & 1) ? TRUE : FALSE;
        if (m_fDoSplit)
        {
            s.fDoSplit = TRUE;
            s.dwHubAddr = m_bHubAddress;
            s.dwHubPort = m_bHubPort;
            s.dwXactPos = HCSPLT_XACTPOS_ALL;
            if (dwParts == 2)
            {
                s.dwXactPos = (dwPart == 0) ? HCSPLT_XACTPOS_BEGIN : HCSPLT_XACTPOS_END;
                if (dwPart == 0)
                {
                    s.dwBytes = DWC_ISOCH_SPLIT_BYTES;
                }
                else
                {
                    s.dwBytes = dwLength - DWC_ISOCH_SPLIT_BYTES;
                    s.dwDmaAddr = dwDma + DWC_ISOCH_SPLIT_BYTES;
                }
            }
        }
        m_dwBusy |= DWC_BIT(dwPart);
        m_pHcd->Core()->ChannelStart((DWORD)m_aiChannel[dwPart], &s);
    }
}

// Called for every pass of the interrupt thread while transfers are queued: at
// least at every start of frame, because it returns 0. If the next packet is
// due, arm it. Lock held.
//
// A packet is armed in the (micro)frame before the one it starts in. For a
// split that may be microframe 0 (armed in the last one of the frame before)
// to DWC_ISOCH_LAST_START, so the thread may be about 0.5 ms late.
DWORD CDwcIsochPipe::ServiceFrameWait(void)
{
    CDwcCore *pCore = m_pHcd->Core();
    DWC_TRANSFER *pTransfer = m_pHead;
    DWORD dwHfnum, dwUnit, dwFrame, dwLate, dwDrop, dwLeft, dwPart;

    if (pTransfer == NULL || m_pIsr != NULL)
        return DWC_NO_FRAME_WAIT;
    if (pTransfer->fAborting)
        return DWC_NO_FRAME_WAIT;       // AbortOne goes on when it is done

    dwHfnum = pCore->Rd(HFNUM);
    dwUnit = ((dwHfnum & HFNUM_MAX_FRNUM) + 1) & HFNUM_MAX_FRNUM;   // the next one
    dwFrame = dwUnit / m_dwUnitsPerMs;

    if (m_dwBusy != 0)
    {
        if (((dwFrame - m_dwArmFrame) & FrameMask()) > DWC_ISOCH_STUCK_FRAMES)
        {
            for (dwPart = 0; dwPart < DWC_ISOCH_PARTS; dwPart++)
            {
                if (m_dwBusy & DWC_BIT(dwPart))
                    pCore->ChannelRequestHalt((DWORD)m_aiChannel[dwPart]);
            }
            m_dwArmFrame = dwFrame;     // ask again after the same time
        }
        return 0;
    }

    dwLate = (dwFrame - m_dwDueFrame) & FrameMask();
    if (dwLate > FrameMask() / 2)
    {
        // Not due yet. More than 2 frames: a timeout will do.
        dwLeft = (m_dwDueFrame - dwFrame) & FrameMask();
        return (dwLeft > 2) ? dwLeft - 2 : 0;
    }

    if (dwLate > 0)
    {
        // Frames went by without their packet: drop the packets. The last one
        // of a transfer is kept, because only the end of a packet on the bus
        // completes a transfer.
        dwDrop = (dwLate + m_dwPeriod - 1) / m_dwPeriod;
        m_dwDueFrame = (m_dwDueFrame + dwDrop * m_dwPeriod) & FrameMask();
        m_dwGaps++;
        if (dwDrop > m_dwLongest)
        {
            m_dwLongest = dwDrop;
            m_dwLongestAt = m_dwPackets + m_dwLate;
        }
        m_dwLate += dwDrop;
        while (dwDrop > 0 && pTransfer->dwIsochNext + 1 < pTransfer->dwIsochFrames)
        {
            pTransfer->pIsoch[pTransfer->dwIsochNext].dwError = USB_NOT_ACCESSED_ERROR;
            pTransfer->dwIsochNext++;
            dwDrop--;
        }
        if (m_dwDueFrame != dwFrame)
            return 0;
    }

    if ((dwUnit % m_dwUnitsPerMs) > (m_fDoSplit ? DWC_ISOCH_LAST_START : 0) ||
        (dwHfnum >> HFNUM_FRREM_SHIFT) < DWC_ISOCH_GUARD_CLOCKS || !GetChannels())
        return 0;

    m_dwArmFrame = dwFrame;
    m_dwDueFrame = (dwFrame + m_dwPeriod) & FrameMask();
    Arm(pTransfer, dwUnit);
    return 0;
}

// Lock held
void CDwcIsochPipe::OnChannelInterrupt(int iChannel, DWORD dwHcint, DWC_TRANSFER **ppDone)
{
    CDwcCore *pCore = m_pHcd->Core();
    DWC_TRANSFER *pTransfer = m_pHead;
    DWORD dwPart, i;

    for (dwPart = 0; dwPart < DWC_ISOCH_PARTS; dwPart++)
    {
        if (m_aiChannel[dwPart] == iChannel)
            break;
    }
    if (dwPart == DWC_ISOCH_PARTS)
        return;

    if (!(dwHcint & HCINT_CHHLTD))
    {
        if (dwHcint & HCINT_AHBERR)
        {
            DWCERR((TEXT("DWCHCI: ***ERROR*** AHB (DMA) error on isochronous channel %d, HCDMA=0x%08x\r\n"),
                    iChannel, pCore->Rd(HCDMA(iChannel))));
            m_dwPartError = USB_ISOCH_ERROR;
            m_dwLastHcint = dwHcint;
            if (pCore->ChannelRequestHalt((DWORD)iChannel))
                return;                 // wait for the halt
        }
        else
        {
            return;
        }
    }

    pCore->ChannelRelease((DWORD)iChannel);
    m_dwBusy &= ~DWC_BIT(dwPart);

    // There is no handshake: sent means good. A start-split may report ACK
    // instead of a completed transfer.
    if (!(dwHcint & (HCINT_XFERCOMPL | HCINT_ACK)))
    {
        m_dwPartError = USB_ISOCH_ERROR;
        m_dwLastHcint = dwHcint;
    }
    if (m_dwBusy != 0 || pTransfer == NULL)
        return;                         // the other part is still out

    // The packet is done
    i = pTransfer->dwIsochNext++;
    pTransfer->pIsoch[i].dwError = m_dwPartError;
    if (m_dwPartError == USB_NO_ERROR)
        pTransfer->cbDone += pTransfer->pIsoch[i].dwLength;
    else
        m_dwFailed++;

    if (pTransfer->fAborting)
    {
        SetEvent(m_hAbortEvent);        // AbortOne finishes the transfer
        return;
    }
    if (pTransfer->dwIsochNext >= pTransfer->dwIsochFrames)
    {
        m_pHead = pTransfer->pNext;
        AppendDone(pTransfer, USB_NO_ERROR, ppDone);
        if (m_pHead == NULL)
            StreamEnd();
    }
}

// Lock held. The channels are already disabled and off the channel table.
void CDwcIsochPipe::OnDisconnect(DWC_TRANSFER **ppDone)
{
    int i;

    for (i = 0; i < DWC_ISOCH_PARTS; i++)
        m_aiChannel[i] = -1;
    m_dwBusy = 0;
    if (m_pIsr != NULL)
    {
        m_pIsr = NULL;                  // already stopped (HandleDisconnect)
        m_pHcd->GiveIsoch(this);
    }
    CDwcPipe::OnDisconnect(ppDone);
}

void CDwcIsochPipe::AbortOne(DWC_TRANSFER *pTransfer, LPTRANSFER_NOTIFY_ROUTINE lpCancelAddress,
                             LPVOID lpvNotifyParameter)
{
    DWC_TRANSFER **ppLink;
    DWORD dwPart;

    if (m_pIsr != NULL)
    {
        IsrAbort(pTransfer, lpCancelAddress, lpvNotifyParameter);
        return;
    }

    m_pHcd->LockHc();

    if (pTransfer == m_pHead && m_dwBusy != 0)
    {
        // A packet leaves its channels by itself within a frame: wait for it
        // and arm no more.
        pTransfer->fAborting = TRUE;
        ResetEvent(m_hAbortEvent);
        m_pHcd->UnlockHc();
        WaitForSingleObject(m_hAbortEvent, DWC_ABORT_WAIT_MS);
        m_pHcd->LockHc();
        for (dwPart = 0; dwPart < DWC_ISOCH_PARTS; dwPart++)
        {
            if ((m_dwBusy & DWC_BIT(dwPart)) && m_aiChannel[dwPart] >= 0)
                m_pHcd->Core()->ChannelForceOff((DWORD)m_aiChannel[dwPart]);
        }
        m_dwBusy = 0;
    }

    // Still queued? It may have completed meanwhile.
    for (ppLink = &m_pHead; *ppLink != NULL && *ppLink != pTransfer; ppLink = &(*ppLink)->pNext)
        ;
    if (*ppLink == NULL)
    {
        m_pHcd->UnlockHc();
        return;
    }
    *ppLink = pTransfer->pNext;
    pTransfer->pNext = NULL;
    pTransfer->dwUsbError = USB_CANCELED_ERROR;

    if (m_pHead == NULL)
        StreamEnd();
    else
        m_pHcd->WakeIst();              // go on with the next transfer

    m_pHcd->UnlockHc();

    Complete(m_pHcd, pTransfer);

    if (lpCancelAddress != NULL)
    {
        __try
        {
            (*lpCancelAddress)(lpvNotifyParameter);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }
}

//-----------------------------------------------------------------------
// Factory function called by hcd2lib
//
CPipeAbs * CreateIsochronousPipe(IN const LPCUSB_ENDPOINT_DESCRIPTOR lpEndpointDescriptor,
               IN const BOOL fIsLowSpeed, IN const BOOL fIsHighSpeed,
               IN const UCHAR bDeviceAddress,
               IN const UCHAR bHubAddress, IN const UCHAR bHubPort, const PVOID ttContext,
               IN CHcd * const pChcd)
{
    CDwcIsochPipe *pPipe = NULL;

    if (!fIsLowSpeed)
        pPipe = new CDwcIsochPipe(lpEndpointDescriptor, fIsHighSpeed, bDeviceAddress,
                                  bHubAddress, bHubPort, ttContext, (CDwcHcd *)pChcd);
    if (pPipe != NULL && !pPipe->IsSupported())
    {
        delete pPipe;
        pPipe = NULL;
    }
    if (pPipe == NULL)
        RETAILMSG(1, (TEXT("DWCHCI: isochronous endpoint 0x%02x (max packet %d, high speed %d) is not supported\r\n"),
                      lpEndpointDescriptor->bEndpointAddress, lpEndpointDescriptor->wMaxPacketSize,
                      fIsHighSpeed));
    return pPipe;
}
