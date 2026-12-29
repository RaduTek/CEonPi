//
// rtwlanutx.c
//
// Transmit path of the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver.
// Management frames (authentication, association, deauthentication; from
// the scan thread) and the OS's data frames (from the miniport's send
// handler) each go out as one bulk OUT transfer: a TX descriptor (32 bytes;
// the RTL8188FTV uses the 40-byte "gen2" one), then the 802.11 frame.
// Management frames use a single buffer (csTx) and are waited for. Unicast
// data is copied to one of RTWN_TX_SLOTS slots (csTxData) and queued; a few
// transfers are in flight at a time, so that the chip always has frames to
// send and to put into A-MPDUs. RtwnTxKick issues them, from the sender while
// there is room, else from the TX thread when a transfer has ended. Plain TCP
// acknowledgements overtake other data; sequence and packet numbers are given
// out when a frame is issued, so they stay in order on the air.
//
// Descriptor settings of OpenBSD urtwn_tx_fill_desc /
// urtwn_tx_fill_desc_gen2 and the checksum and pipe choice of urtwn_tx /
// urtwn_open_pipes (sys/dev/usb/if_urtwn.c), ISC licence:
// - management and group-addressed frames: management queue, MAC ID 0,
//   802.11b rate table, fixed rate CCK 1 Mbit/s, first bulk OUT endpoint
//   (the high queue, which also carries the management queue: QMAP_HQ_NQ in
//   rtwlanuinit.c);
// - unicast data: best-effort queue, MAC ID 0, 802.11b/g rate table
//   (802.11b for an AP without OFDM rates), rate fallback
//   limits 0x0001ff00, on the second endpoint (the normal queue); the rate
//   comes from rate control (rtwlanurate.c), and each frame asks for a TX
//   report (CCX_RPT) that feeds it.
// - with 802.11n (fHtTx) unicast data gets a QoS header (TID 0) and our own
//   sequence number, MCS rates, an 802.11n rate table and, while the block ack
//   session stands (rtwlanuht.c), aggregation behind an RTS at OFDM 24M
//   (FreeBSD r92c_fill_tx_desc, r88e_tx_enable_ampdu).
// All other frames get hardware sequence numbers. On WPA2 links data frames are
// encrypted by the chip (CCMP, descriptor CIPHER = AES); the driver inserts
// the CCMP header with the packet number (rtwlanukey.c, after urtwn_tx).
//
// A bulk OUT transfer that is a whole number of USB packets is followed by
// a zero-length packet, which ends it on the bus (OpenBSD asks its USB
// stack for the same with USBD_FORCE_SHORT_XFER).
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

// Descriptor checksum: XOR of the first 16 16-bit words, at byte 28 (both
// descriptor formats).
static void RtwnTxChecksum(UCHAR *pDesc)
{
    DWORD i;
    WORD wSum = 0;

    for (i = 0; i < RTWN_TXDESC_SUM_WORDS; i++)
        wSum ^= (WORD)(pDesc[2 * i] | (pDesc[2 * i + 1] << 8));
    pDesc[RTWN_TXDESC_SUM_OFFSET] = (UCHAR)wSum;
    pDesc[RTWN_TXDESC_SUM_OFFSET + 1] = (UCHAR)(wSum >> 8);
}

// One synchronous bulk OUT transfer of cb bytes from the TX buffer (csTx
// held). Returns the USB error (USB_NO_ERROR on success), the byte count in
// *pdwBytes; our own codes: 0xFFFFFFFF not issued, 0xFFFFFFFE timeout,
// 0xFFFFFFFD no status.
static DWORD RtwnTxXfer(PRTWN_ADAPTER pAd, DWORD iPipe, DWORD cb, DWORD *pdwBytes)
{
    USB_TRANSFER hXfer;
    DWORD dwUsbErr = USB_NO_ERROR;

    *pdwBytes = 0;
    ResetEvent(pAd->hTxEvent);
    hXfer = pAd->pUsbFuncs->lpIssueBulkTransfer(pAd->ahPipeOut[iPipe], RtwnTxSignal, pAd->hTxEvent,
                                                 USB_OUT_TRANSFER, cb, pAd->pTxBuf, pAd->paTxBuf);
    if (hXfer == NULL)
        return 0xFFFFFFFF;
    if (WaitForSingleObject(pAd->hTxEvent, RTWN_TX_TIMEOUT) != WAIT_OBJECT_0)
    {
        pAd->pUsbFuncs->lpAbortTransfer(hXfer, 0);
        WaitForSingleObject(pAd->hTxEvent, 100);
        dwUsbErr = 0xFFFFFFFE;
    }
    else if (!pAd->pUsbFuncs->lpGetTransferStatus(hXfer, pdwBytes, &dwUsbErr))
    {
        dwUsbErr = 0xFFFFFFFD;
    }
    pAd->pUsbFuncs->lpCloseTransfer(hXfer);
    return dwUsbErr;
}

// 802.11 header length of a data frame: 3 or 4 addresses, QoS control.
static DWORD RtwnTxHdrLen(const UCHAR *pFrame)
{
    DWORD cbHdr = 24;

    if ((pFrame[1] & 0x03) == 0x03)                 // ToDS and FromDS
        cbHdr += 6;
    if ((pFrame[0] & 0x8C) == 0x88)                 // QoS data subtypes
        cbHdr += 2;
    return cbHdr;
}

// The descriptor of a frame of cbAir bytes. fData: unicast data; wSeq: its
// sequence number with 802.11n.
static void RtwnTxDesc(PRTWN_ADAPTER pAd, UCHAR *pDesc, DWORD cbAir, BOOL fGroup, BOOL fData,
                       BOOL fEncrypt, WORD wSeq)
{
    DWORD dw0, dw1;
    BOOL fAgg;
    UCHAR bRate;

    memset(pDesc, 0, pAd->cbTxDesc);

    dw0 = (cbAir & R92C_TXDW0_PKTLEN_M) | (pAd->cbTxDesc << R92C_TXDW0_OFFSET_S) |
          R92C_TXDW0_OWN | R92C_TXDW0_FSG | R92C_TXDW0_LSG;
    if (fGroup)
        dw0 |= R92C_TXDW0_BMCAST;
    RtwnPut32(pDesc + 0, dw0);
    if (pAd->dwChip == RTWN_CHIP_88F)
    {
        // 40-byte descriptor (urtwn_tx_fill_desc_gen2): RAID values of the
        // gen2 table, rate in dword 4 with the driver-rate flag in dword 3,
        // HWSEQEN in dword 7.
        if (fData && pAd->fHtTx)
        {
            // 802.11n: field places from FreeBSD r12a_tx_desc.h; our own
            // sequence number, no HWSEQEN.
            fAgg = pAd->fTxAgg;
            bRate = pAd->bTxRate;
            dw1 = (R92C_TXDW1_QSEL_BE << R92C_TXDW1_QSEL_S) |
                  (((pAd->dwRateMask & 0x0F) ? R92E_RAID_11BGN : R92E_RAID_11GN) << R92C_TXDW1_RAID_S);
            if (fEncrypt)
                dw1 |= R92C_TXDW1_CIPHER_AES;
            RtwnPut32(pDesc + 4, dw1);                                  // MAC ID 0
            RtwnPut32(pDesc + 8, R92C_TXDW2_CCX_RPT | (fAgg ? R88E_TXDW2_AGGEN |
                                 ((DWORD)pAd->bHtDensity << R92C_TXDW2_AMPDU_DEN_S) : R88E_TXDW2_AGGBK));
            RtwnPut32(pDesc + 12, R92E_TXDW3_DRVRATE |
                                  (fAgg ? R92E_TXDW3_RTSEN | R92E_TXDW3_HWRTSEN |
                                          ((DWORD)pAd->bTxAggMax << R92E_TXDW3_MAX_AGG_S) : 0));
            RtwnPut32(pDesc + 16, (bRate & R92E_TXDW4_DATARATE_M) |
                                  (0x1F << R92E_TXDW4_DATARATEFB_S) |
                                  (8 << R92E_TXDW4_RTSRATE_S));         // RTS at OFDM 24M
            RtwnPut32(pDesc + 20, (bRate >= RTWN_RATE_MCS0 && pAd->fHtSgi) ? R92E_TXDW5_SGI : 0);
            RtwnPut32(pDesc + 36, (DWORD)wSeq << R92E_TXSEQ_S);
            if (fAgg)
                pAd->dwTxAgg++;
            RtwnTxChecksum(pDesc);
            return;
        }
        if (fData)
        {
            dw1 = (R92C_TXDW1_QSEL_BE << R92C_TXDW1_QSEL_S) |
                  ((pAd->fRate11b ? R92E_RAID_11B : R92E_RAID_11BG) << R92C_TXDW1_RAID_S);
            if (fEncrypt)
                dw1 |= R92C_TXDW1_CIPHER_AES;
            RtwnPut32(pDesc + 4, dw1);                                  // MAC ID 0
            RtwnPut32(pDesc + 8, R88E_TXDW2_AGGBK | R92C_TXDW2_CCX_RPT);
            RtwnPut32(pDesc + 16, (pAd->bTxRate & R92E_TXDW4_DATARATE_M) |
                                  (0x1F << R92E_TXDW4_DATARATEFB_S) |
                                  (8 << R92E_TXDW4_RTSRATE_S));       // RTS at OFDM 24M
        }
        else
        {
            RtwnPut32(pDesc + 4, (R92C_TXDW1_QSEL_MGNT << R92C_TXDW1_QSEL_S) |
                                 (R92E_RAID_11B << R92C_TXDW1_RAID_S)); // MAC ID 0
            RtwnPut32(pDesc + 16, 0x1F << R92E_TXDW4_DATARATEFB_S);     // CCK 1M
        }
        RtwnPut32(pDesc + 12, R92E_TXDW3_DRVRATE);
        RtwnPut32(pDesc + 32, R92E_TXDW7_HWSEQEN);
    }
    else if (fData && pAd->fHtTx)
    {
        fAgg = pAd->fTxAgg;
        dw1 = (R92C_TXDW1_QSEL_BE << R92C_TXDW1_QSEL_S) |
              (((pAd->dwRateMask & 0x0F) ? R92C_RAID_11BGN : R92C_RAID_11GN) << R92C_TXDW1_RAID_S);
        if (fEncrypt)
            dw1 |= R92C_TXDW1_CIPHER_AES;
        RtwnPut32(pDesc + 4, dw1);                                      // MAC ID 0
        RtwnPut32(pDesc + 8, R92C_TXDW2_CCX_RPT | (fAgg ? R88E_TXDW2_AGGEN |
                             ((DWORD)pAd->bHtDensity << R92C_TXDW2_AMPDU_DEN_S) : R88E_TXDW2_AGGBK));
        RtwnPut32(pDesc + 12, (DWORD)wSeq << R92C_TXDW3_SEQ_S);
        RtwnPut32(pDesc + 16, R92C_TXDW4_QOS | R92C_TXDW4_DRVRATE | (8 << R92C_TXDW4_RTSRATE_S) |
                              (fAgg ? R92C_TXDW4_RTSEN | R92C_TXDW4_HWRTSEN : 0));
        bRate = pAd->bTxRate;
        RtwnPut32(pDesc + 20, R92C_TXDW5_FB_LIMITS | (bRate & R92C_TXDW5_DATARATE_M) |
                              ((bRate >= RTWN_RATE_MCS0 && pAd->fHtSgi) ? R92C_TXDW5_SGI : 0));
        if (fAgg)
        {
            RtwnPut32(pDesc + 24, (DWORD)pAd->bTxAggMax << R92C_TXDW6_MAX_AGG_S);
            pAd->dwTxAgg++;
        }
    }
    else if (fData)
    {
        dw1 = (R92C_TXDW1_QSEL_BE << R92C_TXDW1_QSEL_S) |
              ((pAd->fRate11b ? R92C_RAID_11B : R92C_RAID_11BG) << R92C_TXDW1_RAID_S);
        if (fEncrypt)
            dw1 |= R92C_TXDW1_CIPHER_AES;
        RtwnPut32(pDesc + 4, dw1);                                      // MAC ID 0
        RtwnPut32(pDesc + 8, R88E_TXDW2_AGGBK | R92C_TXDW2_CCX_RPT);
        RtwnPut32(pDesc + 20, R92C_TXDW5_FB_LIMITS | (pAd->bTxRate & R92C_TXDW5_DATARATE_M));
    }
    else
    {
        RtwnPut32(pDesc + 4, (R92C_TXDW1_QSEL_MGNT << R92C_TXDW1_QSEL_S) |
                             (R92C_RAID_11B << R92C_TXDW1_RAID_S));   // MAC ID 0
        RtwnPut32(pDesc + 20, 0);                                     // CCK 1M
    }
    if (pAd->dwChip != RTWN_CHIP_88F && !(fData && pAd->fHtTx))
    {
        RtwnPut32(pDesc + 12, R92C_TXDW3_HWSEQEN);
        RtwnPut32(pDesc + 16, R92C_TXDW4_HWSEQ | R92C_TXDW4_DRVRATE);
    }
    RtwnTxChecksum(pDesc);
}

static void RtwnTxFailed(PRTWN_ADAPTER pAd, DWORD iPipe, BOOL fData, DWORD dwUsbErr,
                         DWORD dwBytes, DWORD cbXfer)
{
    BOOL fHalted = FALSE;

    pAd->dwTxErrors++;
    if (pAd->pUsbFuncs->lpIsPipeHalted(pAd->ahPipeOut[iPipe], &fHalted) && fHalted)
        pAd->pUsbFuncs->lpResetPipe(pAd->ahPipeOut[iPipe]);
    if (!pAd->fClosing && (pAd->dwTxErrors <= 10 || (pAd->dwTxErrors % 100) == 0))
        RTWNERR((TEXT("RTWLANU: TX %s frame failed, usberr=0x%x, %u of %u bytes (%u errors)\r\n"),
                 fData ? TEXT("data") : TEXT("management"), dwUsbErr, dwBytes, cbXfer,
                 pAd->dwTxErrors));
}

// Whole USB packets: the transfer needs a zero-length packet to end it.
static BOOL RtwnTxNeedsZlp(PRTWN_ADAPTER pAd, DWORD iPipe, DWORD cbXfer)
{
    DWORD wMaxPacket = pAd->awBulkOutMax[iPipe] & 0x7FF;

    if (wMaxPacket == 0 || (cbXfer % wMaxPacket) != 0)
        return FALSE;
    if (pAd->dwTxZlp++ == 0)
        RTWNINIT((TEXT("RTWLANU: TX %u bytes = whole USB packets of %u: zero-length packet follows\r\n"),
                  cbXfer, wMaxPacket));
    return TRUE;
}

// Send a management or group-addressed frame (header + body, no FCS) on the
// first pipe. Returns when the transfer has completed (the chip has taken the
// frame; whether the AP acknowledged it is not reported).
BOOL RtwnTxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb)
{
    DWORD dwBytes = 0, dwZlpBytes, dwUsbErr, cbXfer = pAd->cbTxDesc + cb;
    BOOL fOk;

    if (cb < 24 || pAd->nTxPipes == 0 || pAd->pTxBuf == NULL || pAd->fClosing ||
        cbXfer > RTWN_TX_BUF_SIZE)
        return FALSE;

    EnterCriticalSection(&pAd->csTx);
    memcpy(pAd->pTxBuf + pAd->cbTxDesc, pFrame, cb);
    RtwnTxDesc(pAd, pAd->pTxBuf, cb, (pFrame[4] & 0x01) != 0, FALSE, FALSE, 0);
    dwUsbErr = RtwnTxXfer(pAd, 0, cbXfer, &dwBytes);
    fOk = (dwUsbErr == USB_NO_ERROR && dwBytes == cbXfer);
    if (fOk && RtwnTxNeedsZlp(pAd, 0, cbXfer))
    {
        dwUsbErr = RtwnTxXfer(pAd, 0, 0, &dwZlpBytes);
        fOk = (dwUsbErr == USB_NO_ERROR);
    }
    if (fOk)
        pAd->dwTxMgmt++;
    else
        RtwnTxFailed(pAd, 0, FALSE, dwUsbErr, dwBytes, cbXfer);
    LeaveCriticalSection(&pAd->csTx);
    return fOk;
}

static void RtwnFifoPut(RTWN_TX_FIFO *pFifo, DWORD iSlot)
{
    pFifo->ab[(pFifo->iHead + pFifo->n) % RTWN_TX_SLOTS] = (UCHAR)iSlot;
    pFifo->n++;
}

static DWORD RtwnFifoGet(RTWN_TX_FIFO *pFifo)
{
    DWORD iSlot = pFifo->ab[pFifo->iHead];

    pFifo->iHead = (pFifo->iHead + 1) % RTWN_TX_SLOTS;
    pFifo->n--;
    return iSlot;
}

static void RtwnTxFree(PRTWN_ADAPTER pAd, DWORD iSlot)
{
    RtwnFifoPut(&pAd->fifoFree, iSlot);
    SetEvent(pAd->hTxRoom);
}

static DWORD RtwnTxDataPipe(PRTWN_ADAPTER pAd)
{
    return (pAd->nTxPipes > 1) ? 1 : 0;
}

// Finish the oldest transfer in flight, waiting for it if needed (csTxData
// held).
static void RtwnTxReap(PRTWN_ADAPTER pAd)
{
    DWORD iSlot = RtwnFifoGet(&pAd->fifoBusy);
    RTWN_TX_SLOT *pSlot = &pAd->aTx[iSlot];
    DWORD dwBytes = 0, dwUsbErr = USB_NO_ERROR, dwAge = GetTickCount() - pSlot->dwTick;

    if (WaitForSingleObject(pSlot->hEvent, (dwAge < RTWN_TX_TIMEOUT) ?
                            RTWN_TX_TIMEOUT - dwAge : 0) != WAIT_OBJECT_0)
    {
        if (pSlot->hZlp != NULL)
            pAd->pUsbFuncs->lpAbortTransfer(pSlot->hZlp, 0);
        pAd->pUsbFuncs->lpAbortTransfer(pSlot->hXfer, 0);
        WaitForSingleObject(pSlot->hEvent, 100);
        dwUsbErr = 0xFFFFFFFE;
    }
    else if (!pAd->pUsbFuncs->lpGetTransferStatus(pSlot->hXfer, &dwBytes, &dwUsbErr))
    {
        dwUsbErr = 0xFFFFFFFD;
    }
    if (pSlot->hZlp != NULL)
        pAd->pUsbFuncs->lpCloseTransfer(pSlot->hZlp);
    pAd->pUsbFuncs->lpCloseTransfer(pSlot->hXfer);
    pSlot->hZlp = NULL;
    pSlot->hXfer = NULL;
    if (dwUsbErr != USB_NO_ERROR || dwBytes != pSlot->cbXfer)
        RtwnTxFailed(pAd, RtwnTxDataPipe(pAd), TRUE, dwUsbErr, dwBytes, pSlot->cbXfer);
    RtwnTxFree(pAd, iSlot);
}

static DWORD WINAPI RtwnTxNoSignal(LPVOID lpvNotifyParameter)
{
    UNREFERENCED_PARAMETER(lpvNotifyParameter);
    return 0;                       // the zero-length packet after it signals
}

// Hand a queued frame to the chip (csTxData held).
static void RtwnTxIssue(PRTWN_ADAPTER pAd, DWORD iSlot)
{
    RTWN_TX_SLOT *pSlot = &pAd->aTx[iSlot];
    UCHAR *pOut = pSlot->pData + pAd->cbTxDesc;
    DWORD iPipe = RtwnTxDataPipe(pAd);
    WORD wSeq = pAd->wTxSeq;
    BOOL fZlp;

    if (pSlot->fEncrypt && !RtwnKeyTxHeader(pAd, pOut + pSlot->cbCcmp))
    {
        RtwnTxFree(pAd, iSlot);                     // the key went meanwhile
        return;
    }
    if (pSlot->fHt)
    {
        pOut[22] = (UCHAR)(wSeq << 4);
        pOut[23] = (UCHAR)(wSeq >> 4);
        pAd->wTxSeq = (WORD)((wSeq + 1) & 0x0FFF);
    }
    RtwnTxDesc(pAd, pSlot->pData, pSlot->cbFrame, FALSE, TRUE, pSlot->fEncrypt, wSeq);

    fZlp = RtwnTxNeedsZlp(pAd, iPipe, pSlot->cbXfer);
    ResetEvent(pSlot->hEvent);
    pSlot->dwTick = GetTickCount();
    pSlot->hXfer = pAd->pUsbFuncs->lpIssueBulkTransfer(pAd->ahPipeOut[iPipe],
                                                        fZlp ? RtwnTxNoSignal : RtwnTxSignal,
                                                        pSlot->hEvent, USB_OUT_TRANSFER,
                                                        pSlot->cbXfer, pSlot->pData, pSlot->paData);
    if (pSlot->hXfer == NULL)
    {
        RtwnTxFailed(pAd, iPipe, TRUE, 0xFFFFFFFF, 0, pSlot->cbXfer);
        RtwnTxFree(pAd, iSlot);
        return;
    }
    if (fZlp)
    {
        pSlot->hZlp = pAd->pUsbFuncs->lpIssueBulkTransfer(pAd->ahPipeOut[iPipe], RtwnTxSignal,
                                                           pSlot->hEvent, USB_OUT_TRANSFER,
                                                           0, pSlot->pData, pSlot->paData);
        // Without it the event would never come; the chip then sees this
        // transfer and the next as one.
        if (pSlot->hZlp == NULL)
        {
            pAd->dwTxErrors++;
            SetEvent(pSlot->hEvent);
        }
    }
    RtwnFifoPut(&pAd->fifoBusy, iSlot);
    pAd->dwTxData++;
}

// Finish the transfers that have ended and issue queued frames (csTxData held).
static void RtwnTxKick(PRTWN_ADAPTER pAd)
{
    RTWN_TX_SLOT *pSlot;

    while (pAd->fifoBusy.n > 0)
    {
        pSlot = &pAd->aTx[pAd->fifoBusy.ab[pAd->fifoBusy.iHead]];
        if (WaitForSingleObject(pSlot->hEvent, 0) != WAIT_OBJECT_0 &&
            GetTickCount() - pSlot->dwTick < RTWN_TX_TIMEOUT)
            break;
        RtwnTxReap(pAd);
    }
    while (pAd->fifoBusy.n < RTWN_TX_INFLIGHT && !pAd->fTxStop)
    {
        if (pAd->fifoAck.n > 0)
            RtwnTxIssue(pAd, RtwnFifoGet(&pAd->fifoAck));
        else if (pAd->fifoData.n > 0)
            RtwnTxIssue(pAd, RtwnFifoGet(&pAd->fifoData));
        else
            break;
    }
}

// Keeps the queue moving: while frames wait, wait for the oldest transfer.
static DWORD WINAPI RtwnTxThread(LPVOID lpv)
{
    PRTWN_ADAPTER pAd = (PRTWN_ADAPTER)lpv;
    HANDLE ah[2];
    DWORD n;

    ah[0] = pAd->hTxWork;
    while (!pAd->fTxStop)
    {
        n = 1;
        EnterCriticalSection(&pAd->csTxData);
        RtwnTxKick(pAd);
        if (pAd->fifoAck.n + pAd->fifoData.n > 0 && pAd->fifoBusy.n > 0)
            ah[n++] = pAd->aTx[pAd->fifoBusy.ab[pAd->fifoBusy.iHead]].hEvent;
        LeaveCriticalSection(&pAd->csTxData);
        WaitForMultipleObjects(n, ah, FALSE, (n > 1) ? RTWN_TX_TIMEOUT : INFINITE);
    }
    return 0;
}

// Link down: the queued frames were for the old AP.
void RtwnTxFlush(PRTWN_ADAPTER pAd)
{
    if (pAd->pTxSlots == NULL)
        return;
    EnterCriticalSection(&pAd->csTxData);
    while (pAd->fifoAck.n > 0)
        RtwnTxFree(pAd, RtwnFifoGet(&pAd->fifoAck));
    while (pAd->fifoData.n > 0)
        RtwnTxFree(pAd, RtwnFifoGet(&pAd->fifoData));
    LeaveCriticalSection(&pAd->csTxData);
}

// A TCP segment that only acknowledges: no data, no flag but ACK. p: LLC/SNAP
// header and IPv4 or IPv6 packet, cb bytes.
static BOOL RtwnTxIsTcpAck(const UCHAR *p, DWORD cb)
{
    DWORD cbIp, cbTcp;

    if (cb < 8 + 20 + 20 || p[0] != 0xAA || p[1] != 0xAA)
        return FALSE;
    if (p[6] == 0x08 && p[7] == 0x00)
    {
        p += 8;
        cbIp = (p[0] & 0x0F) * 4;
        if (p[9] != 6 || (p[6] & 0x3F) != 0 || p[7] != 0 || 8 + cbIp + 20 > cb)
            return FALSE;                           // not TCP, or a fragment
        cbTcp = ((p[2] << 8) | p[3]) - cbIp;
    }
    else if (p[6] == 0x86 && p[7] == 0xDD && cb >= 8 + 40 + 20)
    {
        p += 8;
        cbIp = 40;
        if (p[6] != 6)
            return FALSE;
        cbTcp = (p[4] << 8) | p[5];
    }
    else
    {
        return FALSE;
    }
    p += cbIp;
    return cbTcp == (DWORD)(p[12] >> 4) * 4 && (p[13] & 0x3F) == 0x10;
}

// Send a data frame of the OS (non-QoS header + body, no FCS). The frame is
// copied and queued; TRUE means it is on its way, a USB error shows up only in
// the counters. fEncrypt: the CCMP header goes after the 802.11 header, the
// Protected bit is set and the chip encrypts with the pairwise key, appending
// the MIC.
BOOL RtwnTxData(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb, BOOL fEncrypt)
{
    BOOL fRx = (GetCurrentThreadId() == pAd->dwRxThreadId), fWaited = FALSE;
    DWORD nMax = fRx ? RTWN_TX_SLOTS : RTWN_TX_SENDER_MAX, iSlot, cbHdr, cbOut;
    RTWN_TX_SLOT *pSlot;
    UCHAR *pOut;

    if (cb < 24)
        return FALSE;
    if (pFrame[4] & 0x01)                           // addr1 group address
        return RtwnTxMgmt(pAd, pFrame, cb);
    cbHdr = RtwnTxHdrLen(pFrame);
    if (cb < cbHdr || pAd->nTxPipes == 0 || pAd->pTxSlots == NULL || pAd->fClosing ||
        pAd->cbTxDesc + cb + 2 + RTWN_CCMP_HDR_LEN > RTWN_TX_SLOT_SIZE)
        return FALSE;

    for (;;)
    {
        EnterCriticalSection(&pAd->csTxData);
        RtwnTxKick(pAd);
        if (RTWN_TX_SLOTS - pAd->fifoFree.n < nMax)
            break;
        LeaveCriticalSection(&pAd->csTxData);
        if (pAd->fClosing || pAd->fTxStop)
            return FALSE;
        fWaited = TRUE;
        // Auto-reset, and slots free for the RX thread set it too: hence the
        // short wait
        WaitForSingleObject(pAd->hTxRoom, 5);
    }
    if (fWaited)
    {
        pAd->dwTxFull++;
        if (fRx)
            pAd->dwTxRxFull++;
    }

    iSlot = RtwnFifoGet(&pAd->fifoFree);
    pSlot = &pAd->aTx[iSlot];
    pOut = pSlot->pData + pAd->cbTxDesc;
    memcpy(pOut, pFrame, cbHdr);
    cbOut = cbHdr;
    pSlot->fHt = pAd->fHtTx && !(pFrame[0] & 0x80);
    if (pSlot->fHt)
    {
        pOut[0] |= 0x80;                            // QoS data
        pOut[cbOut++] = 0;                          // TID 0, normal ack / implicit block ack
        pOut[cbOut++] = 0;
    }
    pSlot->fEncrypt = fEncrypt;
    pSlot->cbCcmp = cbOut;
    if (fEncrypt)
    {
        pOut[1] |= 0x40;                            // Protected
        cbOut += RTWN_CCMP_HDR_LEN;
    }
    memcpy(pOut + cbOut, pFrame + cbHdr, cb - cbHdr);
    pSlot->cbFrame = cbOut + cb - cbHdr;
    pSlot->cbXfer = pAd->cbTxDesc + pSlot->cbFrame;

    if (RtwnTxIsTcpAck(pFrame + cbHdr, cb - cbHdr))
    {
        RtwnFifoPut(&pAd->fifoAck, iSlot);
        pAd->dwTxAcks++;
    }
    else
    {
        RtwnFifoPut(&pAd->fifoData, iSlot);
    }
    RtwnTxKick(pAd);
    if (pAd->fifoAck.n + pAd->fifoData.n == 1)      // the TX thread may be asleep
        SetEvent(pAd->hTxWork);
    LeaveCriticalSection(&pAd->csTxData);
    return TRUE;
}

//------------------------------------------------------------------------------
// Start / stop (from RtwnRxStart / RtwnRxStop)
//------------------------------------------------------------------------------
BOOL RtwnTxStart(PRTWN_ADAPTER pAd)
{
    LPCUSB_INTERFACE pIf = pAd->pInterface;
    DWORD i, j;

    InitializeCriticalSection(&pAd->csTx);
    InitializeCriticalSection(&pAd->csTxData);
    pAd->hTxEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
    pAd->pTxBuf = (UCHAR *)AllocPhysMem(RTWN_TX_BUF_SIZE, PAGE_READWRITE, 0, 0, &pAd->paTxBuf);
    pAd->pTxSlots = (UCHAR *)AllocPhysMem(RTWN_TX_SLOTS * RTWN_TX_SLOT_SIZE, PAGE_READWRITE, 0, 0,
                                          &pAd->paTxSlots);
    if (pAd->hTxEvent == NULL || pAd->pTxBuf == NULL || pAd->pTxSlots == NULL)
    {
        RTWNERR((TEXT("RTWLANU: cannot allocate the TX buffers\r\n")));
        return FALSE;
    }
    for (i = 0; i < RTWN_TX_SLOTS; i++)
    {
        pAd->aTx[i].pData = pAd->pTxSlots + i * RTWN_TX_SLOT_SIZE;
        pAd->aTx[i].paData = pAd->paTxSlots + i * RTWN_TX_SLOT_SIZE;
        pAd->aTx[i].hEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
        if (pAd->aTx[i].hEvent == NULL)
            return FALSE;
        RtwnFifoPut(&pAd->fifoFree, i);
    }
    pAd->hTxRoom = CreateEvent(NULL, FALSE, FALSE, NULL);
    pAd->hTxWork = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (pAd->hTxRoom == NULL || pAd->hTxWork == NULL)
        return FALSE;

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
    if (pAd->nTxPipes == 0)
        return FALSE;
    pAd->hTxThread = CreateThread(NULL, 0, RtwnTxThread, pAd, 0, NULL);
    return pAd->hTxThread != NULL;
}

// After the scan thread has stopped and the miniport is halted.
void RtwnTxStop(PRTWN_ADAPTER pAd)
{
    DWORD i, j;

    if (pAd->hTxEvent == NULL && pAd->pTxBuf == NULL && pAd->nTxPipes == 0)
        return;
    pAd->fTxStop = TRUE;
    if (pAd->hTxThread != NULL)
    {
        SetEvent(pAd->hTxWork);
        WaitForSingleObject(pAd->hTxThread, INFINITE);
        CloseHandle(pAd->hTxThread);
        pAd->hTxThread = NULL;
    }
    for (j = 0; j < pAd->nTxPipes; j++)
    {
        if (pAd->ahPipeOut[j] != NULL)
        {
            pAd->pUsbFuncs->lpAbortPipeTransfers(pAd->ahPipeOut[j], 0);
            while (j == RtwnTxDataPipe(pAd) && pAd->fifoBusy.n > 0)
                RtwnTxReap(pAd);
            pAd->pUsbFuncs->lpClosePipe(pAd->ahPipeOut[j]);
        }
        pAd->ahPipeOut[j] = NULL;
    }
    pAd->nTxPipes = 0;
    if (pAd->pTxBuf != NULL)
        FreePhysMem(pAd->pTxBuf);
    pAd->pTxBuf = NULL;
    for (i = 0; i < RTWN_TX_SLOTS; i++)
    {
        if (pAd->aTx[i].hEvent != NULL)
            CloseHandle(pAd->aTx[i].hEvent);
        pAd->aTx[i].hEvent = NULL;
    }
    if (pAd->hTxRoom != NULL)
        CloseHandle(pAd->hTxRoom);
    pAd->hTxRoom = NULL;
    if (pAd->hTxWork != NULL)
        CloseHandle(pAd->hTxWork);
    pAd->hTxWork = NULL;
    if (pAd->pTxSlots != NULL)
        FreePhysMem(pAd->pTxSlots);
    pAd->pTxSlots = NULL;
    if (pAd->hTxEvent != NULL)
        CloseHandle(pAd->hTxEvent);
    pAd->hTxEvent = NULL;
    DeleteCriticalSection(&pAd->csTxData);
    DeleteCriticalSection(&pAd->csTx);
}
