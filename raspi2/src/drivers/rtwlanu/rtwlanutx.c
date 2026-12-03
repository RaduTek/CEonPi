//
// rtwlanutx.c
//
// Transmit path of the Realtek RTL8188EU / RTL8188FTV USB Wi-Fi driver.
// Management frames (authentication, association, deauthentication; from
// the scan thread) and the OS's data frames (from the miniport's send
// handler) go out one at a time: a TX descriptor (32 bytes; the RTL8188FTV
// uses the 40-byte "gen2" one), then the 802.11 frame, in one bulk OUT
// transfer, waited for synchronously. csTx serializes the single buffer.
//
// Descriptor settings of OpenBSD urtwn_tx_fill_desc /
// urtwn_tx_fill_desc_gen2 and the checksum and pipe choice of urtwn_tx /
// urtwn_open_pipes (sys/dev/usb/if_urtwn.c), ISC licence:
// - management and group-addressed frames: management queue, MAC ID 0,
//   802.11b rate table, fixed rate CCK 1 Mbit/s, first bulk OUT endpoint
//   (the high queue, which also carries the management queue: QMAP_HQ_NQ in
//   rtwlanuinit.c);
// - unicast data: best-effort queue, MAC ID 0, 802.11b/g rate table
//   (802.11b for an AP without OFDM rates), no aggregation, rate fallback
//   limits 0x0001ff00, on the second endpoint (the normal queue); the rate
//   comes from rate control (rtwlanurate.c), and each frame asks for a TX
//   report (CCX_RPT) that feeds it.
// All frames get hardware sequence numbers. On WPA2 links data frames are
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

// Send one 802.11 frame (header + body, no FCS). Returns when the transfer
// has completed (the chip has taken the frame; whether the AP acknowledged
// it is not reported). fEncrypt (data only): the CCMP header goes after the
// 802.11 header, the Protected bit is set and the chip encrypts with the
// pairwise key, appending the MIC; FALSE if there is no key.
static BOOL RtwnTxFrame(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb, BOOL fData,
                        BOOL fEncrypt)
{
    UCHAR *pDesc, *pOut;
    DWORD dwBytes = 0, dwZlpBytes, dwUsbErr, dw0, dw1, iPipe, cbXfer, wMaxPacket, cbHdr, cbAir;
    BOOL fOk, fHalted, fGroup;

    if (cb < 24)
        return FALSE;
    fGroup = (pFrame[4] & 0x01) != 0;               // addr1 group address
    fData = fData && !fGroup;
    fEncrypt = fEncrypt && fData;
    cbAir = cb + (fEncrypt ? RTWN_CCMP_HDR_LEN : 0);
    if (pAd->nTxPipes == 0 || pAd->pTxBuf == NULL || pAd->fClosing ||
        cbAir > RTWN_TX_BUF_SIZE - pAd->cbTxDesc)
        return FALSE;

    iPipe = (fData && pAd->nTxPipes > 1) ? 1 : 0;
    cbXfer = pAd->cbTxDesc + cbAir;
    cbHdr = RtwnTxHdrLen(pFrame);
    if (fEncrypt && cb < cbHdr)
        return FALSE;

    EnterCriticalSection(&pAd->csTx);
    pDesc = pAd->pTxBuf;
    pOut = pDesc + pAd->cbTxDesc;
    if (fEncrypt)
    {
        if (!RtwnKeyTxHeader(pAd, pOut + cbHdr))
        {
            LeaveCriticalSection(&pAd->csTx);
            return FALSE;
        }
        memcpy(pOut, pFrame, cbHdr);
        pOut[1] |= 0x40;                            // Protected
        memcpy(pOut + cbHdr + RTWN_CCMP_HDR_LEN, pFrame + cbHdr, cb - cbHdr);
    }
    else
    {
        memcpy(pOut, pFrame, cb);
    }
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
            RtwnPut32(pDesc + 20, R92C_TXDW5_FB_LIMITS);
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
    if (pAd->dwChip != RTWN_CHIP_88F)
    {
        RtwnPut32(pDesc + 12, R92C_TXDW3_HWSEQEN);
        RtwnPut32(pDesc + 16, R92C_TXDW4_HWSEQ | R92C_TXDW4_DRVRATE);
    }
    RtwnTxChecksum(pDesc);

    dwUsbErr = RtwnTxXfer(pAd, iPipe, cbXfer, &dwBytes);
    fOk = (dwUsbErr == USB_NO_ERROR && dwBytes == cbXfer);

    // A transfer of whole USB packets: end it with a zero-length packet.
    wMaxPacket = pAd->awBulkOutMax[iPipe] & 0x7FF;
    if (fOk && wMaxPacket != 0 && (cbXfer % wMaxPacket) == 0)
    {
        dwUsbErr = RtwnTxXfer(pAd, iPipe, 0, &dwZlpBytes);
        fOk = (dwUsbErr == USB_NO_ERROR);
        if (pAd->dwTxZlp++ == 0)
            RTWNINIT((TEXT("RTWLANU: TX %u bytes = whole USB packets of %u: zero-length packet sent, usberr=0x%x\r\n"),
                      cbXfer, wMaxPacket, dwUsbErr));
    }

    if (fOk)
    {
        if (fData)
            pAd->dwTxData++;
        else
            pAd->dwTxMgmt++;
    }
    else
    {
        pAd->dwTxErrors++;
        fHalted = FALSE;
        if (pAd->pUsbFuncs->lpIsPipeHalted(pAd->ahPipeOut[iPipe], &fHalted) && fHalted)
            pAd->pUsbFuncs->lpResetPipe(pAd->ahPipeOut[iPipe]);
    }
    LeaveCriticalSection(&pAd->csTx);

    if (!fOk && !pAd->fClosing && (pAd->dwTxErrors <= 10 || (pAd->dwTxErrors % 100) == 0))
        RTWNERR((TEXT("RTWLANU: TX %s frame (%u bytes) failed, usberr=0x%x, %u of %u bytes (%u errors)\r\n"),
                 fData ? TEXT("data") : TEXT("management"), cb, dwUsbErr, dwBytes, cbXfer,
                 pAd->dwTxErrors));
    return fOk;
}

BOOL RtwnTxMgmt(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb)
{
    return RtwnTxFrame(pAd, pFrame, cb, FALSE, FALSE);
}

BOOL RtwnTxData(PRTWN_ADAPTER pAd, const UCHAR *pFrame, DWORD cb, BOOL fEncrypt)
{
    return RtwnTxFrame(pAd, pFrame, cb, TRUE, fEncrypt);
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
