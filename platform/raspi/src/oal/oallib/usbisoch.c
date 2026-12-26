//
// usbisoch.c - USB interrupt with isochronous OUT packets from the ISR, CEonPi
//
// See usbisoch.h. Attached by dwchci (IOCTL_HAL_MY_USBISOCH); until then, and
// with a driver that does not attach, intr.c handles the USB interrupt the
// plain way (masked at the interrupt controller until OEMInterruptDone).
//
// OALUsbIsr and OALUsbInterruptDone both run on core 0 (GPU interrupts go there
// and the kernel pins InterruptDone to it), the second with interrupts off, so
// GINTMSK has one writer at a time. The driver may run on any core: fRun/fInIsr
// and the ring counters are exchanged with Interlocked functions (DMB).
//
// Only streams with split transactions on a high speed bus: a packet is on the
// channels for two or three of the frame's eight microframes, so looking at
// them at every start of (micro)frame is enough and their own interrupts stay
// off.
//
#include <windows.h>
#include <oemglobal.h>
#include <nkintr.h>
#include <oal.h>
#include <bsp.h>
#include <bsp_cfg.h>
#include <image_cfg.h>
#include <usbisoch.h>

extern PBYTE g_p2835Regs;

// DesignWare OTG registers (dwchci\dwc2reg.h has all of them)
#define USB_REG(off)            (*(volatile DWORD *)(g_p2835Regs + 0x980000 + (off)))
#define GINTSTS                 0x014
#define GINTMSK                 0x018
#define GINTSTS_SOF             0x00000008
#define HFNUM                   0x408
#define HFNUM_MAX_FRNUM         0x3FFF
#define HFNUM_FRREM_SHIFT       16
#define HCCHAR(n)               (0x500 + 0x20 * (n))
#define HCCHAR_ODDFRM           0x20000000
#define HCCHAR_CHDIS            0x40000000
#define HCCHAR_CHENA            0x80000000
#define HCSPLT(n)               (0x504 + 0x20 * (n))
#define HCSPLT_XACTPOS_END      (1u << 14)
#define HCSPLT_XACTPOS_BEGIN    (2u << 14)
#define HCSPLT_XACTPOS_ALL      (3u << 14)
#define HCINT(n)                (0x508 + 0x20 * (n))
#define HCINT_XFERCOMPL         0x00000001
#define HCINT_CHHLTD            0x00000002
#define HCINT_ACK               0x00000020
#define HCINT_ALL               0x00003FFF
#define HCTSIZ(n)               (0x510 + 0x20 * (n))
#define HCTSIZ_ONE_PACKET       (1u << 19)      // PID DATA0
#define HCDMA(n)                (0x514 + 0x20 * (n))

#define UNITS_PER_FRAME         8
#define FRAME_MASK              (HFNUM_MAX_FRNUM / UNITS_PER_FRAME)

static RASPI_USBISOCH g_UsbIsoch;

// The packet at the tail is finished. Returns its fNotify.
static DWORD PacketDone(RASPI_USBISOCH *p, DWORD dwStatus)
{
	RASPI_USBISOCH_PACKET *pPacket = &p->aPacket[p->dwTail & (RASPI_USBISOCH_RING - 1)];
	DWORD fNotify = pPacket->fNotify;

	pPacket->dwStatus = dwStatus;
	InterlockedExchange(&p->dwTail, p->dwTail + 1);     // publishes the status
	return fNotify;
}

// At every start of (micro)frame while a stream runs. Returns TRUE if the
// interrupt thread has to collect packets.
static DWORD ServiceStream(RASPI_USBISOCH *p)
{
	RASPI_USBISOCH_PACKET *pPacket;
	DWORD dwHfnum, dwUnit, dwFrame, dwLate, dwDrop, dwHcint, dwPart, dwCh, dwLeft;
	DWORD dwStatus, dwBytes, dwDma, dwPos;
	DWORD fNotify = FALSE;

	dwHfnum = USB_REG(HFNUM);
	dwUnit = ((dwHfnum & HFNUM_MAX_FRNUM) + 1) & HFNUM_MAX_FRNUM;   // the next one
	dwFrame = dwUnit / UNITS_PER_FRAME;

	if (p->fBusy)
	{
		dwStatus = RASPI_USBISOCH_SENT;
		for (dwPart = 0; dwPart < p->dwParts; dwPart++)
		{
			dwCh = p->adwChannel[dwPart];
			dwHcint = USB_REG(HCINT(dwCh));
			if (!(dwHcint & HCINT_CHHLTD))
			{
				if (((dwFrame - p->dwArmFrame) & FRAME_MASK) > p->dwStuckFrames)
				{
					USB_REG(HCCHAR(dwCh)) = USB_REG(HCCHAR(dwCh)) | HCCHAR_CHENA | HCCHAR_CHDIS;
					p->dwArmFrame = dwFrame;    // ask again after the same time
				}
				return FALSE;
			}
			// No handshake: sent means good
			if (!(dwHcint & (HCINT_XFERCOMPL | HCINT_ACK)))
			{
				dwStatus = RASPI_USBISOCH_FAILED;
				p->dwLastHcint = dwHcint;
			}
		}
		p->fBusy = FALSE;
		if (dwStatus == RASPI_USBISOCH_SENT)
			p->dwSent++;
		else
			p->dwFailed++;
		fNotify = PacketDone(p, dwStatus);
	}

	if (InterlockedCompareExchange(&p->dwHead, 0, 0) == p->dwTail)
	{
		p->fSynced = FALSE;                     // ran empty: the next packet starts anew
		return fNotify;
	}
	if (!p->fSynced)
	{
		p->dwDueFrame = ((dwHfnum & HFNUM_MAX_FRNUM) / UNITS_PER_FRAME + 1) & FRAME_MASK;
		p->fSynced = TRUE;
	}

	dwLate = (dwFrame - p->dwDueFrame) & FRAME_MASK;
	if (dwLate > FRAME_MASK / 2)
		return fNotify;                         // not due yet

	if (dwLate > 0)
	{
		// Frames went by without their packet: drop the packets
		dwDrop = (dwLate + p->dwPeriod - 1) / p->dwPeriod;
		p->dwDueFrame = (p->dwDueFrame + dwDrop * p->dwPeriod) & FRAME_MASK;
		p->dwGaps++;
		if (dwDrop > p->dwLongest)
		{
			p->dwLongest = dwDrop;
			p->dwLongestAt = p->dwSent + p->dwFailed + p->dwLate;
		}
		for (; dwDrop > 0 && p->dwTail != p->dwHead; dwDrop--)
		{
			p->dwLate++;
			fNotify |= PacketDone(p, RASPI_USBISOCH_LATE);
		}
		if (p->dwTail == p->dwHead)
		{
			p->fSynced = FALSE;
			return fNotify;
		}
		if (p->dwDueFrame != dwFrame)
			return fNotify;
	}

	if ((dwUnit % UNITS_PER_FRAME) > p->dwLastStart || (dwHfnum >> HFNUM_FRREM_SHIFT) < p->dwGuard)
		return fNotify;

	pPacket = &p->aPacket[p->dwTail & (RASPI_USBISOCH_RING - 1)];
	dwLeft = pPacket->dwLength;
	dwDma = pPacket->dwDma;
	p->dwParts = (dwLeft > p->dwPartBytes) ? 2 : 1;
	p->dwArmFrame = dwFrame;
	p->dwDueFrame = (dwFrame + p->dwPeriod) & FRAME_MASK;
	p->fBusy = TRUE;

	// Both parts at once, with opposite parity: the second goes out in the
	// microframe after the first
	for (dwPart = 0; dwPart < p->dwParts; dwPart++)
	{
		dwCh = p->adwChannel[dwPart];
		dwBytes = (dwLeft > p->dwPartBytes) ? p->dwPartBytes : dwLeft;
		dwPos = (p->dwParts == 1) ? HCSPLT_XACTPOS_ALL :
				(dwPart == 0) ? HCSPLT_XACTPOS_BEGIN : HCSPLT_XACTPOS_END;
		USB_REG(HCINT(dwCh)) = HCINT_ALL;
		USB_REG(HCSPLT(dwCh)) = p->dwSplit | dwPos;
		USB_REG(HCTSIZ(dwCh)) = dwBytes | HCTSIZ_ONE_PACKET;
		USB_REG(HCDMA(dwCh)) = dwDma;
		USB_REG(HCCHAR(dwCh)) = p->dwChar | HCCHAR_CHENA |
								(((dwUnit + dwPart) & 1) ? HCCHAR_ODDFRM : 0);
		dwLeft -= dwBytes;
		dwDma += dwBytes;
	}
	return fNotify;
}

// ---------------------------------------------------------------------------
// OALUsbIsr: called by OEMInterruptHandler for the USB interrupt. FALSE: the
// driver has not attached, handle the interrupt the plain way.
//
BOOL OALUsbIsr(UINT32 *pSysIntr)
{
	RASPI_USBISOCH *p = &g_UsbIsoch;
	DWORD dwSts;
	DWORD fThread = FALSE, fNotify = FALSE;

	if (!p->fAttached)
		return FALSE;

	dwSts = USB_REG(GINTSTS) & USB_REG(GINTMSK);

	if (dwSts & GINTSTS_SOF)
	{
		USB_REG(GINTSTS) = GINTSTS_SOF;

		InterlockedExchange(&p->fInIsr, TRUE);      // before fRun is read
		if (p->fRun)
			fNotify = ServiceStream(p);
		InterlockedExchange(&p->fInIsr, FALSE);

		if (p->fThreadSof && !p->fPending)
			fThread = TRUE;
	}
	if (dwSts & ~GINTSTS_SOF)
		fThread = TRUE;

	if (fThread)
	{
		p->fPending = TRUE;
		USB_REG(GINTMSK) = p->fRun ? GINTSTS_SOF : 0;
	}
	*pSysIntr = (fThread || fNotify) ? SYSINTR_USBHOST : SYSINTR_NOP;
	return TRUE;
}

// ---------------------------------------------------------------------------
// OALUsbInterruptDone: called by OEMInterruptDone for SYSINTR_USBHOST. Also how
// a change of dwThreadMask, fThreadSof or fRun takes effect.
//
void OALUsbInterruptDone(void)
{
	RASPI_USBISOCH *p = &g_UsbIsoch;
	DWORD dwMask;
	BOOL fEnabled;

	if (!p->fAttached)
		return;

	fEnabled = INTERRUPTS_ENABLE(FALSE);
	dwMask = p->dwThreadMask;
	if (p->fThreadSof || p->fRun)
	{
		dwMask |= GINTSTS_SOF;
		if (!(USB_REG(GINTMSK) & GINTSTS_SOF))
			USB_REG(GINTSTS) = GINTSTS_SOF;         // drop the latched, old event
	}
	p->fPending = FALSE;
	USB_REG(GINTMSK) = dwMask;
	INTERRUPTS_ENABLE(fEnabled);
}

// ---------------------------------------------------------------------------
// OALIoCtlHalUsbIsoch: IOCTL_HAL_MY_USBISOCH handler (table in ioctl.c). The
// driver calls it while the USB interrupt is disabled.
//
BOOL OALIoCtlHalUsbIsoch(UINT32 code, VOID *pInpBuffer, UINT32 inpSize,
						 VOID *pOutBuffer, UINT32 outSize, UINT32 *pOutSize)
{
	if (pInpBuffer == NULL || inpSize < sizeof(DWORD))
	{
		NKSetLastError(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	if (*(DWORD *)pInpBuffer == 0)
	{
		InterlockedExchange(&g_UsbIsoch.fRun, FALSE);
		InterlockedExchange(&g_UsbIsoch.fAttached, FALSE);
		return TRUE;
	}
	if (pOutBuffer == NULL || outSize < sizeof(RASPI_USBISOCH *) || g_p2835Regs == 0)
	{
		NKSetLastError(ERROR_INVALID_PARAMETER);
		return FALSE;
	}
	memset(&g_UsbIsoch, 0, sizeof(g_UsbIsoch));
	g_UsbIsoch.dwThreadMask = USB_REG(GINTMSK) & ~GINTSTS_SOF;
	InterlockedExchange(&g_UsbIsoch.fAttached, TRUE);
	*(RASPI_USBISOCH **)pOutBuffer = &g_UsbIsoch;
	if (pOutSize != NULL)
		*pOutSize = sizeof(RASPI_USBISOCH *);
	return TRUE;
}
