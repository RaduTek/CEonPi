//
// rtwlanutx.c
//
// Transmit path of the Realtek RTL8188EU USB Wi-Fi driver. So far only
// management frames (authentication, association, deauthentication), sent
// by the scan thread one at a time: a 32-byte TX descriptor, then the
// 802.11 frame, in one bulk OUT transfer on the first bulk OUT endpoint
// (the high queue, which also carries the management queue: QMAP_HQ_NQ in
// rtwlanuinit.c), waited for synchronously.
//
// Management frames use the descriptor settings of OpenBSD
// urtwn_tx_fill_desc and the checksum of urtwn_tx (sys/dev/usb/if_urtwn.c),
// ISC licence: management queue, MAC ID 0, 802.11b rate table, fixed rate
// CCK 1 Mbit/s, hardware sequence numbers.
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
// Copyright (c) 2016 Nathanial Sloss <nathanialsloss@yahoo.com.au>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
#include <windows.h>
#include <usbdi.h>
#include "rtwlanu.h"

static DWORD WINAPI RtwnTxSignal(LPVOID lpvNotifyParameter)
{
    SetEvent((HANDLE)lpvNotifyParameter);
    return 0;
}

static void RtwnPut32(UCHAR *p, DWORD dw)
{
    p[0] = (UCHAR)dw;
    p[1] = (UCHAR)(dw >> 8);
    p[2] = (UCHAR)(dw >> 16);
    p[3] = (UCHAR)(dw >> 24);
}

// Descriptor checksum: XOR of the first 16 16-bit words.
static void RtwnTxChecksum(UCHAR *pDesc)
{
    DWORD i;
    WORD wSum = 0;

    for (i = 0; i < RTWN_TXDESC_SUM_WORDS; i++)
        wSum ^= (WORD)(pDesc[2 * i] | (pDesc[2 * i + 1] << 8));
    pDesc[RTWN_TXDESC_SUM_OFFSET] = (UCHAR)wSum;
    pDesc[RTWN_TXDESC_SUM_OFFSET + 1] = (UCHAR)(wSum >> 8);
}

// Send one management frame (802.11 header + body, no FCS). Returns when
// the transfer has completed (the chip has taken the frame; whether the AP
// acknowledged it shows only in its answer).
BOOL RtwnTxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb)
{
    UCHAR *pDesc;
    USB_TRANSFER hXfer;
    DWORD dwBytes = 0, dwUsbErr = USB_NO_ERROR, dw0;
    BOOL fOk = FALSE, fHalted;

    if (pAd->nTxPipes == 0 || pAd->pTxBuf == NULL || pAd->fClosing ||
        cb < 24 || cb > RTWN_TX_BUF_SIZE - RTWN_TX_DESC_SIZE)
        return FALSE;

    EnterCriticalSection(&pAd->csTx);
    pDesc = pAd->pTxBuf;
    memset(pDesc, 0, RTWN_TX_DESC_SIZE);

    dw0 = (cb & R92C_TXDW0_PKTLEN_M) | (RTWN_TX_DESC_SIZE << R92C_TXDW0_OFFSET_S) |
          R92C_TXDW0_OWN | R92C_TXDW0_FSG | R92C_TXDW0_LSG;
    if (pFrame[4] & 0x01)                           // addr1 group address
        dw0 |= R92C_TXDW0_BMCAST;
    RtwnPut32(pDesc + 0, dw0);
    RtwnPut32(pDesc + 4, (R92C_TXDW1_QSEL_MGNT << R92C_TXDW1_QSEL_S) |
                         (R92C_RAID_11B << R92C_TXDW1_RAID_S));      // MAC ID 0
    RtwnPut32(pDesc + 12, R92C_TXDW3_HWSEQEN);
    RtwnPut32(pDesc + 16, R92C_TXDW4_HWSEQ | R92C_TXDW4_DRVRATE);
    RtwnPut32(pDesc + 20, 0);                                         // CCK 1M
    RtwnTxChecksum(pDesc);
    memcpy(pDesc + RTWN_TX_DESC_SIZE, pFrame, cb);

    // Short management frames never fill a whole USB packet, so no
    // zero-length packet is needed after them.
    ResetEvent(pAd->hTxEvent);
    hXfer = pAd->pUsbFuncs->lpIssueBulkTransfer(pAd->ahPipeOut[0], RtwnTxSignal, pAd->hTxEvent,
                                                 USB_OUT_TRANSFER, RTWN_TX_DESC_SIZE + cb,
                                                 pAd->pTxBuf, pAd->paTxBuf);
    if (hXfer != NULL)
    {
        if (WaitForSingleObject(pAd->hTxEvent, RTWN_TX_TIMEOUT) != WAIT_OBJECT_0)
        {
            pAd->pUsbFuncs->lpAbortTransfer(hXfer, 0);
            WaitForSingleObject(pAd->hTxEvent, 100);
            dwUsbErr = 0xFFFFFFFE;      // timeout
        }
        else if (!pAd->pUsbFuncs->lpGetTransferStatus(hXfer, &dwBytes, &dwUsbErr))
        {
            dwUsbErr = 0xFFFFFFFD;
        }
        fOk = (dwUsbErr == USB_NO_ERROR && dwBytes == RTWN_TX_DESC_SIZE + cb);
        pAd->pUsbFuncs->lpCloseTransfer(hXfer);
    }
    else
    {
        dwUsbErr = 0xFFFFFFFF;
    }

    if (fOk)
    {
        pAd->dwTxMgmt++;
    }
    else
    {
        pAd->dwTxErrors++;
        fHalted = FALSE;
        if (pAd->pUsbFuncs->lpIsPipeHalted(pAd->ahPipeOut[0], &fHalted) && fHalted)
            pAd->pUsbFuncs->lpResetPipe(pAd->ahPipeOut[0]);
    }
    LeaveCriticalSection(&pAd->csTx);

    if (!fOk && !pAd->fClosing)
        RTWNERR((TEXT("RTWLANU: TX management frame (%u bytes) failed, usberr=0x%x, %u of %u bytes\r\n"),
                 cb, dwUsbErr, dwBytes, RTWN_TX_DESC_SIZE + cb));
    return fOk;
}

//------------------------------------------------------------------------------
// Start / stop (from RtwnRxStart / RtwnRxStop)
//------------------------------------------------------------------------------
BOOL RtwnTxStart(PRTWN_ADAPTER pAd)
{
    LPCUSB_INTERFACE pIf = pAd->pInterface;
    DWORD i, j;

    InitializeCriticalSection(&pAd->csTx);
    pAd->hTxEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    pAd->pTxBuf = (UCHAR *)AllocPhysMem(RTWN_TX_BUF_SIZE, PAGE_READWRITE, 0, 0, &pAd->paTxBuf);
    if (pAd->hTxEvent == NULL || pAd->pTxBuf == NULL)
    {
        RTWNERR((TEXT("RTWLANU: cannot allocate the TX buffer\r\n")));
        return FALSE;
    }

    for (j = 0; j < pAd->nBulkOut && j < RTWN_TX_PIPES; j++)
    {
        for (i = 0; i < pIf->Descriptor.bNumEndpoints; i++)
        {
            if (pIf->lpEndpoints[i].Descriptor.bEndpointAddress == pAd->abBulkOut[j])
                break;
        }
        if (i == pIf->Descriptor.bNumEndpoints)
            break;
        pAd->ahPipeOut[j] = pAd->pUsbFuncs->lpOpenPipe(pAd->hDevice,
                                                       &pIf->lpEndpoints[i].Descriptor);
        if (pAd->ahPipeOut[j] == NULL)
        {
            RTWNERR((TEXT("RTWLANU: cannot open bulk OUT pipe 0x%02x\r\n"), pAd->abBulkOut[j]));
            break;
        }
        pAd->nTxPipes = j + 1;
    }
    return pAd->nTxPipes > 0;
}

// After the scan thread has stopped (no transfer in flight).
void RtwnTxStop(PRTWN_ADAPTER pAd)
{
    DWORD j;

    if (pAd->hTxEvent == NULL && pAd->pTxBuf == NULL && pAd->nTxPipes == 0)
        return;
    for (j = 0; j < pAd->nTxPipes; j++)
    {
        if (pAd->ahPipeOut[j] != NULL)
        {
            pAd->pUsbFuncs->lpAbortPipeTransfers(pAd->ahPipeOut[j], 0);
            pAd->pUsbFuncs->lpClosePipe(pAd->ahPipeOut[j]);
        }
        pAd->ahPipeOut[j] = NULL;
    }
    pAd->nTxPipes = 0;
    if (pAd->pTxBuf != NULL)
        FreePhysMem(pAd->pTxBuf);
    pAd->pTxBuf = NULL;
    if (pAd->hTxEvent != NULL)
        CloseHandle(pAd->hTxEvent);
    pAd->hTxEvent = NULL;
    DeleteCriticalSection(&pAd->csTx);
}
