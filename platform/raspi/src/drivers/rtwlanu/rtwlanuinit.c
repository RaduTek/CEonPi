//
// rtwlanuinit.c
//
// RTL8188EU (W3) and RTL8188FTV (W7) MAC, DMA, baseband (BB) and RF
// initialization and channel selection. Called after RtwnPowerOn; loads the
// firmware in the same place OpenBSD does (after the DMA and MAC setup,
// before the MAC/BB/RF tables). The RTL8188FTV differences follow the 88F
// branches of the OpenBSD functions below, except its IQ calibration.
//
// Follows OpenBSD rtwn_init, rtwn_rf_init, rtwn_rf_read/write,
// rtwn_rxfilter_init, rtwn_enable_intr, rtwn_lc_calib, rtwn_set_chan
// (sys/dev/ic/rtwn.c) and urtwn_llt_init, urtwn_auto_llt_init,
// urtwn_dma_init, urtwn_aggr_init, urtwn_burstlen_init, urtwn_mac_init,
// urtwn_bb_init (sys/dev/usb/if_urtwn.c), ISC licence:
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
// Copyright (c) 2015 Stefan Sperling <stsp@openbsd.org>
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
// The IQ calibration follows FreeBSD r88e_iq_calib
// (sys/dev/rtwn/rtl8188e/r88e_calib.c), same licence:
//
// Copyright (c) 2016-2019 Andriy Voskoboinyk <avos@FreeBSD.org>
//
// Dynamic initial gain (RtwnDigUpdate) is our own; see its comment.
//
// Transmit power per channel follows FreeBSD r88e_get_txpower
// (sys/dev/rtwn/rtl8188e/r88e_chan.c), same licence:
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
// Copyright (c) 2015-2016 Andriy Voskoboinyk <avos@FreeBSD.org>
//
// EDCA parameters come from the MAC table. Left out: rate fallback tables
// (no rate control yet).
//
#include <windows.h>
#include <stdlib.h>
#include "rtwlanu.h"
#include "rtwlanutbl.h"
#include "rtwlanutbl88f.h"

#define RTWN_ARRAY_LEN(a)   (sizeof(a) / sizeof((a)[0]))

// RF register 0x00 (AC) mode field, for the LC calibration
#define R92C_RF_AC              0x00
#define R92C_RF_AC_MODE_M       0x70000
#define R92C_RF_AC_MODE_S       16
#define R92C_RF_AC_MODE_STANDBY 1

// Baseband registers are 32-bit registers on the same vendor request.
#define RtwnBbRead  RtwnRead4
#define RtwnBbWrite RtwnWrite4

// Microsecond waits of the BSD code. A control transfer already takes
// longer than the short ones; the long ones sleep.
static void RtwnDelayUs(DWORD dwUs)
{
    if (dwUs >= 1000)
        Sleep((dwUs + 999) / 1000);
}

//------------------------------------------------------------------------------
// RF access through the 3-wire (LSSI) interface, chain 0 (rtwn_rf_write,
// rtwn_rf_read; RTL8188E variant)
//------------------------------------------------------------------------------
static BOOL RtwnRfWrite(PRTWN_ADAPTER pAd, DWORD dwAddr, DWORD dwVal)
{
    return RtwnBbWrite(pAd, R92C_LSSI_PARAM(0),
                       ((dwAddr << R88E_LSSI_PARAM_ADDR_S) & R88E_LSSI_PARAM_ADDR_M) |
                       (dwVal & R92C_LSSI_PARAM_DATA_M));
}

static BOOL RtwnRfRead(PRTWN_ADAPTER pAd, DWORD dwAddr, DWORD *pdwVal)
{
    DWORD dwReg, dwVal;

    *pdwVal = 0;
    if (!RtwnBbRead(pAd, R92C_HSSI_PARAM2(0), &dwReg) ||
        !RtwnBbWrite(pAd, R92C_HSSI_PARAM2(0), dwReg & ~R92C_HSSI_PARAM2_READ_EDGE))
        return FALSE;
    Sleep(1);
    if (!RtwnBbWrite(pAd, R92C_HSSI_PARAM2(0),
                     (dwReg & ~R92C_HSSI_PARAM2_READ_ADDR_M) |
                     ((dwAddr << R92C_HSSI_PARAM2_READ_ADDR_S) & R92C_HSSI_PARAM2_READ_ADDR_M) |
                     R92C_HSSI_PARAM2_READ_EDGE))
        return FALSE;
    Sleep(1);
    // The RTL8188E skips the third (edge restore) write of the 92C; the
    // RTL8188F does it.
    if (pAd->dwChip == RTWN_CHIP_88F)
    {
        if (!RtwnBbWrite(pAd, R92C_HSSI_PARAM2(0), dwReg | R92C_HSSI_PARAM2_READ_EDGE))
            return FALSE;
        Sleep(1);
    }
    if (!RtwnBbRead(pAd, R92C_HSSI_PARAM1(0), &dwReg))
        return FALSE;
    if (!RtwnBbRead(pAd, (dwReg & R92C_HSSI_PARAM1_PI) ? R92C_HSPI_READBACK(0) :
                         R92C_LSSI_READBACK(0), &dwVal))
        return FALSE;
    *pdwVal = dwVal & R92C_LSSI_READBACK_DATA_M;
    return TRUE;
}

//------------------------------------------------------------------------------
// DMA: LLT, queue pages, boundaries, queue to endpoint map (urtwn_dma_init)
//------------------------------------------------------------------------------
static BOOL RtwnLltWrite(PRTWN_ADAPTER pAd, DWORD dwAddr, DWORD dwData)
{
    DWORD dwTry, dwVal = 0;

    if (!RtwnWrite4(pAd, R92C_LLT_INIT,
                    (R92C_LLT_INIT_OP_WRITE << R92C_LLT_INIT_OP_S) |
                    ((dwAddr << R92C_LLT_INIT_ADDR_S) & R92C_LLT_INIT_ADDR_M) |
                    (dwData & R92C_LLT_INIT_DATA_M)))
        return FALSE;
    for (dwTry = 0; dwTry < 10; dwTry++)
    {
        if (!RtwnRead4(pAd, R92C_LLT_INIT, &dwVal))
            return FALSE;
        if (((dwVal & R92C_LLT_INIT_OP_M) >> R92C_LLT_INIT_OP_S) == R92C_LLT_INIT_OP_NO_ACTIVE)
            return TRUE;
    }
    RTWNERR((TEXT("RTWLANU: LLT write %u timed out (0x%08x)\r\n"), dwAddr, dwVal));
    return FALSE;
}

static BOOL RtwnLltInit(PRTWN_ADAPTER pAd, DWORD dwPageCount)
{
    DWORD i;

    // Pages [0, page_count) are a chain ending at page_count (0xFF = end).
    for (i = 0; i < dwPageCount; i++)
        if (!RtwnLltWrite(pAd, i, i + 1))
            return FALSE;
    if (!RtwnLltWrite(pAd, i, 0xFF))
        return FALSE;
    // The rest is a ring buffer back to page_count + 1.
    for (++i; i < R88E_TXPKTBUF_COUNT - 1; i++)
        if (!RtwnLltWrite(pAd, i, i + 1))
            return FALSE;
    return RtwnLltWrite(pAd, i, dwPageCount + 1);
}

// RTL8188F: the chip builds the LLT itself (urtwn_auto_llt_init).
static BOOL RtwnAutoLltInit(PRTWN_ADAPTER pAd)
{
    DWORD dwVal = 0;

    if (!RtwnSetBits4(pAd, R92E_AUTO_LLT, 0, R92E_AUTO_LLT_EN))
        return FALSE;
    if (!RtwnWaitBits(pAd, R92E_AUTO_LLT, 4, R92E_AUTO_LLT_EN, 0, 100, 0, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: automatic LLT init timed out (0x%08x)\r\n"), dwVal));
        return FALSE;
    }
    return TRUE;
}

static BOOL RtwnDmaInit(PRTWN_ADAPTER pAd)
{
    BOOL f88f = (pAd->dwChip == RTWN_CHIP_88F);
    DWORD dwPageCnt = f88f ? R88F_TX_PAGE_COUNT : R88E_TX_PAGE_COUNT;
    DWORD dwHqPages = f88f ? R88F_HQ_NPAGES : R88E_HQ_NPAGES;
    DWORD dwNqPages = f88f ? R88F_NQ_NPAGES : R88E_NQ_NPAGES;
    DWORD dwLqPages = f88f ? R88F_LQ_NPAGES : R88E_LQ_NPAGES;
    DWORD dwRxDma = f88f ? R88F_MAX_RX_DMA_SIZE : R88E_MAX_RX_DMA_SIZE;
    DWORD dwPbp = f88f ? R92C_PBP_256 : R92C_PBP_128;
    DWORD dwPages = dwPageCnt, dwBoundary = dwPageCnt + 1;
    BOOL fHq = FALSE, fNq = FALSE, fLq = FALSE;
    WORD wQmap;

    if (!(f88f ? RtwnAutoLltInit(pAd) : RtwnLltInit(pAd, dwPageCnt)))
        return FALSE;

    // Queues by number of bulk OUT endpoints: 1 = HQ, 2 = HQ+NQ, 3 = +LQ.
    switch (pAd->nBulkOut)
    {
    default:
        fLq = TRUE;
        dwPages -= dwLqPages;
        // fall through
    case 2:
        fNq = TRUE;
        dwPages -= dwNqPages;
        // fall through
    case 1:
        fHq = TRUE;
        dwPages -= dwHqPages;
        break;
    }

    if (!RtwnWrite1(pAd, R92C_RQPN_NPQ, (UCHAR)(fNq ? dwNqPages : 0)) ||
        !RtwnWrite4(pAd, R92C_RQPN,
                    (dwPages << R92C_RQPN_PUBQ_S) |
                    ((fHq ? dwHqPages : 0) << R92C_RQPN_HPQ_S) |
                    ((fLq ? dwLqPages : 0) << R92C_RQPN_LPQ_S) |
                    R92C_RQPN_LD))
        return FALSE;

    if (!RtwnWrite1(pAd, R92C_TXPKTBUF_BCNQ_BDNY, (UCHAR)dwBoundary) ||
        !RtwnWrite1(pAd, R92C_TXPKTBUF_MGQ_BDNY, (UCHAR)dwBoundary) ||
        !RtwnWrite1(pAd, R92C_TXPKTBUF_WMAC_LBK_BF_HD, (UCHAR)dwBoundary) ||
        !RtwnWrite1(pAd, R92C_TRXFF_BNDY, (UCHAR)dwBoundary) ||
        !RtwnWrite1(pAd, R92C_TDECTRL + 1, (UCHAR)dwBoundary))
        return FALSE;

    if (fLq)
        wQmap = R92C_TRXDMA_CTRL_QMAP_3EP;
    else if (fNq)
        wQmap = R92C_TRXDMA_CTRL_QMAP_HQ_NQ;
    else
        wQmap = R92C_TRXDMA_CTRL_QMAP_HQ;
    if (!RtwnSetBits2(pAd, R92C_TRXDMA_CTRL, R92C_TRXDMA_CTRL_QMAP_M, wQmap))
        return FALSE;

    // RX FIFO boundary, then the TX and RX page size (128 bytes, 256 on
    // the RTL8188F).
    return RtwnWrite2(pAd, R92C_TRXFF_BNDY + 2, (WORD)(dwRxDma - 1)) &&
           RtwnWrite1(pAd, R92C_PBP, (UCHAR)((dwPbp << R92C_PBP_PSRX_S) |
                                             (dwPbp << R92C_PBP_PSTX_S)));
}

//------------------------------------------------------------------------------
// USB aggregation (urtwn_aggr_init)
//------------------------------------------------------------------------------

// RTL8188F: burst length, A-MPDU and EDCA timing settings
// (urtwn_burstlen_init, 88F branch). The burst length depends on the USB
// speed: a 512-byte bulk IN packet means high speed.
static BOOL RtwnBurstLenInit88f(PRTWN_ADAPTER pAd)
{
    UCHAR bBurst = ((pAd->wBulkInMax & 0x7FF) == 512) ? 0x1E : 0x2E;

    return RtwnSetBits1(pAd, R92E_RXDMA_PRO, 0x30, bBurst) &&
           RtwnSetBits1(pAd, R88F_HT_SINGLE_AMPDU, 0, R88F_HT_SINGLE_AMPDU_EN) &&
           RtwnWrite2(pAd, R92C_MAX_AGGR_NUM, 0x0C14) &&
           RtwnWrite1(pAd, R88F_AMPDU_MAX_TIME, 0x70) &&
           RtwnWrite4(pAd, R92C_AGGLEN_LMT, 0xFFFFFFFF) &&
           RtwnWrite1(pAd, R88F_RX_PKT_LIMIT, 0x18) &&
           RtwnWrite1(pAd, R92C_PIFS, 0) &&
           RtwnWrite1(pAd, R92C_FWHW_TXQ_CTRL, 0x80) &&
           RtwnWrite4(pAd, R92C_FAST_EDCA_CTRL, 0x03086666) &&
           RtwnWrite1(pAd, R92C_USTIME_TSF, 0x28) &&
           RtwnWrite1(pAd, R88F_USTIME_EDCA, 0x28) &&
           // Keep a USB bus reset from resetting the MAC.
           RtwnSetBits1(pAd, R92C_RSV_CTRL, 0,
                        R92C_RSV_CTRL_R_DIS_PRST_0 | R92C_RSV_CTRL_R_DIS_PRST_1);
}

static BOOL RtwnAggrInit(PRTWN_ADAPTER pAd)
{
    if (pAd->dwChip == RTWN_CHIP_88F)
    {
        // 6 descriptors per TX block; RX aggregation 5 pages / 32.
        return RtwnBurstLenInit88f(pAd) &&
               RtwnSetBits4(pAd, R92C_TDECTRL, R92C_TDECTRL_BLK_DESC_NUM_M,
                            6 << R92C_TDECTRL_BLK_DESC_NUM_S) &&
               RtwnWrite1(pAd, R92E_DWBCN1_CTRL, 6 << 1) &&
               RtwnSetBits1(pAd, R92C_TRXDMA_CTRL, 0, R92C_TRXDMA_CTRL_RXDMA_AGG_EN) &&
               RtwnWrite1(pAd, R92C_RXDMA_AGG_PG_TH, 5) &&
               RtwnWrite1(pAd, R92C_RXDMA_AGG_PG_TH + 1, 32) &&
               RtwnSetBits1(pAd, R92E_RXDMA_PRO, 0, R92E_RXDMA_PRO_DMA_MODE) &&
               RtwnSetBits4(pAd, R92C_TXDMA_OFFSET_CHK, 0, R92C_TXDMA_OFFSET_CHK_DROP_DATA_EN);
    }
    return RtwnSetBits4(pAd, R92C_TDECTRL, R92C_TDECTRL_BLK_DESC_NUM_M,
                        1 << R92C_TDECTRL_BLK_DESC_NUM_S) &&
           RtwnSetBits1(pAd, R92C_TRXDMA_CTRL, 0, R92C_TRXDMA_CTRL_RXDMA_AGG_EN) &&
           RtwnWrite1(pAd, R92C_RXDMA_AGG_PG_TH, 48) &&         // pages
           RtwnWrite1(pAd, R92C_RXDMA_AGG_PG_TH + 1, 4) &&      // timeout
           RtwnSetBits4(pAd, R92C_TXDMA_OFFSET_CHK, 0, R92C_TXDMA_OFFSET_CHK_DROP_DATA_EN);
}

//------------------------------------------------------------------------------
// Baseband (urtwn_bb_init) and RF (rtwn_rf_init) tables
//------------------------------------------------------------------------------
// Init tables of the chip (rtwlanutbl.h, rtwlanutbl88f.h)
typedef struct
{
    const RTWN_MAC_INIT *pMac;
    DWORD               nMac;
    const USHORT        *pBbRegs;
    const DWORD         *pBbVals;
    DWORD               nBb;
    const DWORD         *pAgc;
    DWORD               nAgc;
    const USHORT        *pRfRegs;
    const DWORD         *pRfVals;
    DWORD               nRf;
} RTWN_INIT_TABLES;

static const RTWN_INIT_TABLES g_Tables88e =
{
    g_Rtl8188euMac, RTWN_ARRAY_LEN(g_Rtl8188euMac),
    g_Rtl8188euBbRegs, g_Rtl8188euBbVals, RTWN_ARRAY_LEN(g_Rtl8188euBbRegs),
    g_Rtl8188euAgcVals, RTWN_ARRAY_LEN(g_Rtl8188euAgcVals),
    g_Rtl8188euRfRegs, g_Rtl8188euRfVals, RTWN_ARRAY_LEN(g_Rtl8188euRfRegs)
};

static const RTWN_INIT_TABLES g_Tables88f =
{
    g_Rtl8188ftvMac, RTWN_ARRAY_LEN(g_Rtl8188ftvMac),
    g_Rtl8188ftvBbRegs, g_Rtl8188ftvBbVals, RTWN_ARRAY_LEN(g_Rtl8188ftvBbRegs),
    g_Rtl8188ftvAgcVals, RTWN_ARRAY_LEN(g_Rtl8188ftvAgcVals),
    g_Rtl8188ftvRfRegs, g_Rtl8188ftvRfVals, RTWN_ARRAY_LEN(g_Rtl8188ftvRfRegs)
};

static const RTWN_INIT_TABLES *RtwnTables(PRTWN_ADAPTER pAd)
{
    return (pAd->dwChip == RTWN_CHIP_88F) ? &g_Tables88f : &g_Tables88e;
}

static BOOL RtwnBbInit(PRTWN_ADAPTER pAd)
{
    const RTWN_INIT_TABLES *pTbl = RtwnTables(pAd);
    DWORD i, dwReg, dwXtal;

    if (!RtwnSetBits2(pAd, R92C_SYS_FUNC_EN, 0,
                      R92C_SYS_FUNC_EN_BBRSTB | R92C_SYS_FUNC_EN_BB_GLB_RST |
                      R92C_SYS_FUNC_EN_DIO_RF) ||
        !RtwnWrite1(pAd, R92C_RF_CTRL,
                    R92C_RF_CTRL_EN | R92C_RF_CTRL_RSTB | R92C_RF_CTRL_SDMRSTB) ||
        !RtwnWrite1(pAd, R92C_SYS_FUNC_EN,
                    R92C_SYS_FUNC_EN_USBA | R92C_SYS_FUNC_EN_USBD |
                    R92C_SYS_FUNC_EN_BB_GLB_RST | R92C_SYS_FUNC_EN_BBRSTB))
        return FALSE;

    for (i = 0; i < pTbl->nBb; i++)
        if (!RtwnBbWrite(pAd, pTbl->pBbRegs[i], pTbl->pBbVals[i]))
            return FALSE;

    for (i = 0; i < pTbl->nAgc; i++)
        if (!RtwnBbWrite(pAd, R92C_OFDM0_AGCRSSITABLE, pTbl->pAgc[i]))
            return FALSE;

    if (!RtwnBbWrite(pAd, R92C_OFDM0_AGCCORE1(0), 0x69553422) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_AGCCORE1(0), 0x69553420))
        return FALSE;

    // Crystal capacitance from the eFuse.
    dwXtal = pAd->abRom[RTWN_ROM_XTAL] & 0x3F;
    if (!RtwnBbRead(pAd, R92C_AFE_XTAL_CTRL, &dwReg))
        return FALSE;
    dwReg = (dwReg & ~R92C_AFE_XTAL_CTRL_ADDR_M) |
            (((dwXtal | (dwXtal << 6)) << R92C_AFE_XTAL_CTRL_ADDR_S) & R92C_AFE_XTAL_CTRL_ADDR_M);
    if (!RtwnBbWrite(pAd, R92C_AFE_XTAL_CTRL, dwReg))
        return FALSE;

    if (!RtwnBbRead(pAd, R92C_HSSI_PARAM2(0), &dwReg))
        return FALSE;
    pAd->fCckHiPwr = (dwReg & R92C_HSSI_PARAM2_CCK_HIPWR) != 0;
    return TRUE;
}

static BOOL RtwnRfInit(PRTWN_ADAPTER pAd)
{
    const RTWN_INIT_TABLES *pTbl = RtwnTables(pAd);
    DWORD i, dwReg, dwType;
    USHORT wReg;

    // Save the RF_ENV control type, set RF_ENV enable and output high, and
    // the 3-wire address and data lengths.
    if (!RtwnBbRead(pAd, R92C_FPGA0_RFIFACESW(0), &dwReg))
        return FALSE;
    dwType = dwReg & 0x10;
    if (!RtwnSetBits4(pAd, R92C_FPGA0_RFIFACEOE(0), 0, 0x100000) ||
        !RtwnSetBits4(pAd, R92C_FPGA0_RFIFACEOE(0), 0, 0x10) ||
        !RtwnSetBits4(pAd, R92C_HSSI_PARAM2(0), R92C_HSSI_PARAM2_ADDR_LENGTH, 0) ||
        !RtwnSetBits4(pAd, R92C_HSSI_PARAM2(0), R92C_HSSI_PARAM2_DATA_LENGTH, 0))
        return FALSE;

    // Table entries 0xF9..0xFE are delays, not registers.
    for (i = 0; i < pTbl->nRf; i++)
    {
        wReg = pTbl->pRfRegs[i];
        switch (wReg)
        {
        case 0xFE:
        case 0xFFE: RtwnDelayUs(50000); continue;
        case 0xFD:  RtwnDelayUs(5000);  continue;
        case 0xFC:  RtwnDelayUs(1000);  continue;
        case 0xFB:  RtwnDelayUs(50);    continue;
        case 0xFA:  RtwnDelayUs(5);     continue;
        case 0xF9:  RtwnDelayUs(1);     continue;
        }
        if (!RtwnRfWrite(pAd, wReg, pTbl->pRfVals[i]))
            return FALSE;
    }

    // Restore the RF_ENV control type (as OpenBSD writes it).
    if (!RtwnBbRead(pAd, R92C_FPGA0_RFIFACESW(0), &dwReg))
        return FALSE;
    dwReg &= ~0x10UL | dwType;
    if (!RtwnBbWrite(pAd, R92C_FPGA0_RFIFACESW(0), dwReg))
        return FALSE;

    return RtwnRfRead(pAd, R92C_RF_CHNLBW, &pAd->dwRfChnlBw);
}

//------------------------------------------------------------------------------
// LC calibration (rtwn_lc_calib)
//------------------------------------------------------------------------------
static BOOL RtwnLcCalib(PRTWN_ADAPTER pAd)
{
    DWORD dwRfAc = 0, dwChnlBw;
    UCHAR bTxMode;
    BOOL fOk;

    if (!RtwnRead1(pAd, R92C_OFDM1_LSTF + 3, &bTxMode))
        return FALSE;
    if (bTxMode & 0x70)
    {
        // Continuous TX on: stop it and put the RF in standby.
        if (!RtwnWrite1(pAd, R92C_OFDM1_LSTF + 3, (UCHAR)(bTxMode & ~0x70)) ||
            !RtwnRfRead(pAd, R92C_RF_AC, &dwRfAc) ||
            !RtwnRfWrite(pAd, R92C_RF_AC,
                         (dwRfAc & ~R92C_RF_AC_MODE_M) |
                         (R92C_RF_AC_MODE_STANDBY << R92C_RF_AC_MODE_S)))
            return FALSE;
    }
    else if (!RtwnWrite1(pAd, R92C_TXPAUSE, R92C_TXPAUSE_ALL))
    {
        return FALSE;
    }

    fOk = RtwnRfRead(pAd, R92C_RF_CHNLBW, &dwChnlBw) &&
          RtwnRfWrite(pAd, R92C_RF_CHNLBW, dwChnlBw | R92C_RF_CHNLBW_LCSTART);

    // OpenBSD waits 100 us; Linux drivers wait 100 ms. Take the long one.
    Sleep(100);

    if (bTxMode & 0x70)
        fOk = RtwnWrite1(pAd, R92C_OFDM1_LSTF + 3, bTxMode) &&
              RtwnRfWrite(pAd, R92C_RF_AC, dwRfAc) && fOk;
    else
        fOk = RtwnWrite1(pAd, R92C_TXPAUSE, 0) && fOk;
    return fOk;
}

//------------------------------------------------------------------------------
// LO and IQ calibration, chain 0 (FreeBSD r88e_iq_calib). Measures the
// transmit and receive I/Q imbalance and writes the corrections into the
// OFDM baseband; without them OFDM reception suffers.
//------------------------------------------------------------------------------
#define RTWN_IQK_RUNS       3
#define RTWN_IQK_TOLERANCE  5
#define RTWN_IQK_FAIL       0xFFFF      // not a 10-bit result
#define RTWN_IQK_RESULT(v)  ((WORD)(((v) & R92C_POWER_IQK_RESULT_M) >> R92C_POWER_IQK_RESULT_S))

// Registers saved before the first run and restored after the last
static const WORD g_awIqkAdda[16] =
{
    0x85C, 0xE6C, 0xE70, 0xE74, 0xE78, 0xE7C, 0xE80, 0xE84,
    0xE88, 0xE8C, 0xED0, 0xED4, 0xED8, 0xEDC, 0xEE0, 0xEEC
};

typedef struct
{
    DWORD   adwAdda[16];
    UCHAR   bTxPause;
    UCHAR   abBcnCtrl[2];
    DWORD   dwGpioMuxCfg;
    DWORD   dwCck0AfeSetting;
    DWORD   dwOfdm0TrxPathEna;
    DWORD   dwOfdm0TrMuxPar;
    DWORD   dwRfIfaceSw0;
    DWORD   dwRfIfaceSw1;
    DWORD   dwRfIfaceOe0;
    DWORD   dwRfIfaceOe1;
    DWORD   dwConfigAnt0;
    DWORD   dwConfigAnt1;
} RTWN_IQK_SAVE;

// Sets the RF mode table for one calibration pass.
static BOOL RtwnIqkModeTable(PRTWN_ADAPTER pAd, DWORD dwTxPaG1)
{
    return RtwnBbWrite(pAd, R92C_FPGA0_IQK, 0) &&
           RtwnRfWrite(pAd, R88E_RF_WE_LUT, 0x800A0) &&
           RtwnRfWrite(pAd, R92C_RF_RCK_OS, 0x30000) &&
           RtwnRfWrite(pAd, R92C_RF_TXPA_G(0), 0xF) &&
           RtwnRfWrite(pAd, R92C_RF_TXPA_G(1), dwTxPaG1) &&
           RtwnBbWrite(pAd, R92C_FPGA0_IQK, 0x80800000);
}

// One TX pass then one RX pass. Returns 0 TX failed, 1 RX failed,
// 3 both succeeded, -1 register access failed.
// Raw values of the last TX pass, for the failure log line
static DWORD g_dwIqkTxStatus, g_dwIqkTxBefore, g_dwIqkTxAfter;

static int RtwnIqkChain(PRTWN_ADAPTER pAd, WORD awTx[2], WORD awRx[2])
{
    DWORD dwStatus, dwVal;

    g_dwIqkTxStatus = g_dwIqkTxBefore = g_dwIqkTxAfter = 0;

    // TX
    if (!RtwnIqkModeTable(pAd, 0xF117B) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK, 0x01007C00) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK, 0x81004800) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_TONE(0), 0x10008C1C) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_TONE(0), 0x30008C1C) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_PI(0), 0x82160804) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_PI(0), 0x28160000) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_RSP, 0x0046A911) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF9000000) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF8000000))
        return -1;
    Sleep(10);
    if (!RtwnBbRead(pAd, R92C_RX_POWER_IQK_AFTER(0), &dwStatus))
        return -1;
    g_dwIqkTxStatus = dwStatus;
    if (dwStatus & (1 << 28))
        return 0;
    if (!RtwnBbRead(pAd, R92C_TX_POWER_IQK_BEFORE(0), &dwVal))
        return -1;
    g_dwIqkTxBefore = dwVal;
    awTx[0] = RTWN_IQK_RESULT(dwVal);
    if (!RtwnBbRead(pAd, R92C_TX_POWER_IQK_AFTER(0), &dwVal))
        return -1;
    g_dwIqkTxAfter = dwVal;
    awTx[1] = RTWN_IQK_RESULT(dwVal);
    if (awTx[0] == 0x142 || awTx[1] == 0x042)
        return 0;

    // RX, with the TX result applied
    if (!RtwnBbWrite(pAd, R92C_TX_IQK, 0x80007C00 | ((DWORD)awTx[0] << 16) | awTx[1]) ||
        !RtwnIqkModeTable(pAd, 0xF7FFA) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK, 0x01004800) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_TONE(0), 0x30008C1C) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_TONE(0), 0x10008C1C) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_PI(0), 0x82160C05) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_PI(0), 0x28160C05) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_RSP, 0x0046A911) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF9000000) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF8000000))
        return -1;
    Sleep(10);
    if (!RtwnBbRead(pAd, R92C_RX_POWER_IQK_AFTER(0), &dwStatus))
        return -1;
    if (dwStatus & (1 << 27))
        return 1;
    if (!RtwnBbRead(pAd, R92C_RX_POWER_IQK_BEFORE(0), &dwVal))
        return -1;
    awRx[0] = RTWN_IQK_RESULT(dwVal);
    awRx[1] = RTWN_IQK_RESULT(dwStatus);
    if (awRx[0] == 0x132 || awRx[1] == 0x036)
        return 1;
    return 3;
}

static BOOL RtwnIqkRun(PRTWN_ADAPTER pAd, DWORD n, WORD awTx[2], WORD awRx[2],
                       RTWN_IQK_SAVE *pSave)
{
    DWORD i, dwHssi1;
    int iRet;

    if (n == 0)
    {
        for (i = 0; i < 16; i++)
            if (!RtwnBbRead(pAd, g_awIqkAdda[i], &pSave->adwAdda[i]))
                return FALSE;
        if (!RtwnRead1(pAd, R92C_TXPAUSE, &pSave->bTxPause) ||
            !RtwnRead1(pAd, R92C_BCN_CTRL, &pSave->abBcnCtrl[0]) ||
            !RtwnRead1(pAd, R92C_BCN_CTRL + 1, &pSave->abBcnCtrl[1]) ||
            !RtwnRead4(pAd, R92C_GPIO_MUXCFG, &pSave->dwGpioMuxCfg))
            return FALSE;
    }

    // AFE on for the calibration
    if (!RtwnBbWrite(pAd, g_awIqkAdda[0], 0x0B1B25A0))
        return FALSE;
    for (i = 1; i < 16; i++)
        if (!RtwnBbWrite(pAd, g_awIqkAdda[i], 0x0BDB25A0))
            return FALSE;

    // RF access in PI mode
    if (!RtwnBbRead(pAd, R92C_HSSI_PARAM1(0), &dwHssi1))
        return FALSE;
    if (!(dwHssi1 & R92C_HSSI_PARAM1_PI) &&
        (!RtwnBbWrite(pAd, R92C_HSSI_PARAM1(0), dwHssi1 | R92C_HSSI_PARAM1_PI) ||
         !RtwnBbWrite(pAd, R92C_HSSI_PARAM1(1), dwHssi1 | R92C_HSSI_PARAM1_PI)))
        return FALSE;

    if (n == 0 &&
        (!RtwnBbRead(pAd, R92C_CCK0_AFESETTING, &pSave->dwCck0AfeSetting) ||
         !RtwnBbRead(pAd, R92C_OFDM0_TRXPATHENA, &pSave->dwOfdm0TrxPathEna) ||
         !RtwnBbRead(pAd, R92C_OFDM0_TRMUXPAR, &pSave->dwOfdm0TrMuxPar) ||
         !RtwnBbRead(pAd, R92C_FPGA0_RFIFACESW(0), &pSave->dwRfIfaceSw0) ||
         !RtwnBbRead(pAd, R92C_FPGA0_RFIFACESW(1), &pSave->dwRfIfaceSw1) ||
         !RtwnBbRead(pAd, R92C_FPGA0_RFIFACEOE(0), &pSave->dwRfIfaceOe0) ||
         !RtwnBbRead(pAd, R92C_FPGA0_RFIFACEOE(1), &pSave->dwRfIfaceOe1) ||
         !RtwnBbRead(pAd, R92C_CONFIG_ANT(0), &pSave->dwConfigAnt0) ||
         !RtwnBbRead(pAd, R92C_CONFIG_ANT(1), &pSave->dwConfigAnt1)))
        return FALSE;

    if (!RtwnSetBits4(pAd, R92C_CCK0_AFESETTING, 0, 0x0F000000) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_TRXPATHENA, 0x03A05600) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_TRMUXPAR, 0x000800E4) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACESW(1), 0x22204000) ||
        !RtwnSetBits4(pAd, R92C_FPGA0_RFIFACESW(0), 0, 0x04000400) ||
        !RtwnSetBits4(pAd, R92C_FPGA0_RFIFACEOE(0), 0x400, 0) ||
        !RtwnSetBits4(pAd, R92C_FPGA0_RFIFACEOE(1), 0x400, 0) ||
        !RtwnWrite1(pAd, R92C_TXPAUSE,
                    R92C_TXPAUSE_AC | R92C_TXPAUSE_MGT | R92C_TXPAUSE_HIGH) ||
        !RtwnWrite1(pAd, R92C_BCN_CTRL, (UCHAR)(pSave->abBcnCtrl[0] & ~R92C_BCN_CTRL_EN_BCN)) ||
        !RtwnWrite1(pAd, R92C_BCN_CTRL + 1, (UCHAR)(pSave->abBcnCtrl[1] & ~R92C_BCN_CTRL_EN_BCN)) ||
        !RtwnWrite1(pAd, R92C_GPIO_MUXCFG,
                    (UCHAR)(pSave->dwGpioMuxCfg & ~R92C_GPIO_MUXCFG_ENBT)) ||
        !RtwnBbWrite(pAd, R92C_CONFIG_ANT(0), 0x0F600000) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_IQK, 0x80800000) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK, 0x01007C00) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK, 0x01004800))
        return FALSE;

    // Calibrate twice; the second pass counts.
    for (i = 0; i < 2; i++)
    {
        iRet = RtwnIqkChain(pAd, awTx, awRx);
        if (iRet < 0)
            return FALSE;
        if (iRet == 0)
            awTx[0] = awTx[1] = awRx[0] = awRx[1] = RTWN_IQK_FAIL;
        else if (iRet == 1)
            awRx[0] = awRx[1] = RTWN_IQK_FAIL;
    }

    if (!RtwnBbWrite(pAd, R92C_CCK0_AFESETTING, pSave->dwCck0AfeSetting) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_TRXPATHENA, pSave->dwOfdm0TrxPathEna) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACESW(0), pSave->dwRfIfaceSw0) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACESW(1), pSave->dwRfIfaceSw1) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_TRMUXPAR, pSave->dwOfdm0TrMuxPar) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACEOE(0), pSave->dwRfIfaceOe0) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACEOE(1), pSave->dwRfIfaceOe1) ||
        !RtwnBbWrite(pAd, R92C_CONFIG_ANT(0), pSave->dwConfigAnt0) ||
        !RtwnBbWrite(pAd, R92C_CONFIG_ANT(1), pSave->dwConfigAnt1) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_IQK, 0) ||
        !RtwnBbWrite(pAd, R92C_LSSI_PARAM(0), 0x00032ED3))
        return FALSE;

    // FreeBSD restores the rest after every run but the first one.
    if (n != 0)
    {
        if (!(dwHssi1 & R92C_HSSI_PARAM1_PI) &&
            (!RtwnBbWrite(pAd, R92C_HSSI_PARAM1(0), dwHssi1) ||
             !RtwnBbWrite(pAd, R92C_HSSI_PARAM1(1), dwHssi1)))
            return FALSE;
        for (i = 0; i < 16; i++)
            if (!RtwnBbWrite(pAd, g_awIqkAdda[i], pSave->adwAdda[i]))
                return FALSE;
        if (!RtwnWrite1(pAd, R92C_TXPAUSE, pSave->bTxPause) ||
            !RtwnWrite1(pAd, R92C_BCN_CTRL, pSave->abBcnCtrl[0]) ||
            !RtwnWrite1(pAd, R92C_BCN_CTRL + 1, pSave->abBcnCtrl[1]) ||
            !RtwnWrite4(pAd, R92C_GPIO_MUXCFG, pSave->dwGpioMuxCfg))
            return FALSE;
    }
    return TRUE;
}

// The 10-bit results are signed.
static int RtwnIqkSigned(WORD w)
{
    return (w & 0x200) ? (int)w - 0x400 : (int)w;
}

// Two results (X, Y) agree when they are valid and within the tolerance.
static BOOL RtwnIqkPairSame(const WORD aw1[2], const WORD aw2[2])
{
    return aw1[0] != RTWN_IQK_FAIL && aw1[1] != RTWN_IQK_FAIL &&
           aw2[0] != RTWN_IQK_FAIL && aw2[1] != RTWN_IQK_FAIL &&
           abs((int)aw1[0] - (int)aw2[0]) <= RTWN_IQK_TOLERANCE &&
           abs(RtwnIqkSigned(aw1[1]) - RtwnIqkSigned(aw2[1])) <= RTWN_IQK_TOLERANCE;
}

static BOOL RtwnIqkSame(const WORD awTx1[2], const WORD awRx1[2],
                        const WORD awTx2[2], const WORD awRx2[2])
{
    return RtwnIqkPairSame(awTx1, awTx2) && RtwnIqkPairSame(awRx1, awRx2);
}

static BOOL RtwnIqkWrite(PRTWN_ADAPTER pAd, const WORD awTx[2], const WORD awRx[2])
{
    DWORD dwReg, dwVal, x;
    long y, lTxC;

    if (awTx[0] == RTWN_IQK_FAIL || awTx[1] == RTWN_IQK_FAIL)
        return TRUE;

    if (!RtwnBbRead(pAd, R92C_OFDM0_TXIQIMBALANCE(0), &dwReg))
        return FALSE;
    dwVal = (dwReg >> 22) & 0x3FF;

    // 10-bit signed results
    x = awTx[0];
    if (x & 0x200)
        x |= 0xFFFFFC00;
    if (!RtwnSetBits4(pAd, R92C_OFDM0_TXIQIMBALANCE(0), 0x3FF, ((x * dwVal) >> 8) & 0x3FF) ||
        !RtwnSetBits4(pAd, R92C_OFDM0_ECCATHRESHOLD, 0x80000000, ((x * dwVal) & 0x80) << 24))
        return FALSE;

    y = awTx[1];
    if (y & 0x200)
        y |= 0xFFFFFC00;
    lTxC = (y * (long)dwVal) >> 8;
    if (!RtwnSetBits4(pAd, R92C_OFDM0_TXAFE(0), 0xF0000000, ((DWORD)lTxC & 0x3C0) << 22) ||
        !RtwnSetBits4(pAd, R92C_OFDM0_TXIQIMBALANCE(0), 0x003F0000, ((DWORD)lTxC & 0x3F) << 16) ||
        !RtwnSetBits4(pAd, R92C_OFDM0_ECCATHRESHOLD, 0x20000000,
                      ((DWORD)(y * (long)dwVal) & 0x80) << 22))
        return FALSE;

    if (awRx[0] == RTWN_IQK_FAIL || awRx[1] == RTWN_IQK_FAIL)
        return TRUE;

    return RtwnSetBits4(pAd, R92C_OFDM0_RXIQIMBALANCE(0), 0x3FF, awRx[0] & 0x3FF) &&
           RtwnSetBits4(pAd, R92C_OFDM0_RXIQIMBALANCE(0), 0xFC00, (awRx[1] & 0x3F) << 10) &&
           RtwnSetBits4(pAd, R92C_OFDM0_RXIQEXTANTA, 0xF0000000, ((DWORD)awRx[1] & 0x3C0) << 22);
}

static BOOL RtwnIqCalib(PRTWN_ADAPTER pAd)
{
    RTWN_IQK_SAVE save;
    WORD aawTx[RTWN_IQK_RUNS][2], aawRx[RTWN_IQK_RUNS][2];
    DWORD i, n, dwStart = GetTickCount();
    BOOL fValid = FALSE;

    memset(&save, 0, sizeof(save));
    for (n = 0; n < RTWN_IQK_RUNS && !fValid; n++)
    {
        aawTx[n][0] = aawTx[n][1] = aawRx[n][0] = aawRx[n][1] = RTWN_IQK_FAIL;
        if (!RtwnIqkRun(pAd, n, aawTx[n], aawRx[n], &save))
            return FALSE;
        // Any earlier run will do: now and then one of them is off.
        for (i = 0; i < n && !fValid; i++)
            fValid = RtwnIqkSame(aawTx[i], aawRx[i], aawTx[n], aawRx[n]);
    }
    n--;                                    // the last run

    RTWNINIT((TEXT("RTWLANU: IQ calibration %s after %u run(s) in %u ms: TX 0x%03x 0x%03x, RX 0x%03x 0x%03x\r\n"),
              fValid ? TEXT("stable") : TEXT("NOT stable, not applied"), n + 1,
              GetTickCount() - dwStart, aawTx[n][0], aawTx[n][1], aawRx[n][0], aawRx[n][1]));
    if (!fValid)
    {
        for (i = 0; i < n; i++)
            RTWNWARN((TEXT("RTWLANU: IQ calibration run %u: TX 0x%03x 0x%03x, RX 0x%03x 0x%03x\r\n"),
                      i + 1, aawTx[i][0], aawTx[i][1], aawRx[i][0], aawRx[i][1]));
        RTWNWARN((TEXT("RTWLANU: IQ calibration last TX pass: status 0x%08x (bit 28 = TX failed), before 0x%08x, after 0x%08x\r\n"),
                  g_dwIqkTxStatus, g_dwIqkTxBefore, g_dwIqkTxAfter));
    }
    return fValid ? RtwnIqkWrite(pAd, aawTx[n], aawRx[n]) : TRUE;
}

//------------------------------------------------------------------------------
// IQ calibration of the RTL8188F. The BSD drivers have none for it (OpenBSD
// runs the RTL8192C one); the register values and their order are facts from
// the Linux rtl8xxxu driver (8188f.c, GPL, used as documentation only), the
// code is ours. One run is three shots: the transmitter with the LO leakage
// calibration, the transmitter again in the receive setup, then the
// receiver with that second transmit result applied.
//------------------------------------------------------------------------------
typedef struct
{
    DWORD   dwRfRck;        // RF 0x30
    DWORD   dwRfTxPaG2;     // RF 0x32
    DWORD   dwRfPad;        // RF 0x56
    DWORD   dwTxTone;
    DWORD   dwRxTone;
    DWORD   dwTxPi;
    DWORD   dwRxPi;
    DWORD   dwAgcRsp;
} RTWN_IQK88F_SHOT;

static const RTWN_IQK88F_SHOT g_aIqk88f[3] =
{
    { 0x20000, 0x07FF7, 0x5102A, 0x18008C1C, 0x38008C1C, 0x821403FF, 0x28160000, 0x00462911 },
    { 0x30000, 0xF1173, 0x5102A, 0x10008C1C, 0x30008C1C, 0x82160FFF, 0x28160000, 0x00462911 },
    { 0x30000, 0xF7FF2, 0x51000, 0x30008C1C, 0x10008C1C, 0x82160000, 0x281613FF, 0x0046A911 }
};

// Baseband registers changed by a run
static const WORD g_awIqk88fBb[9] =
{
    R92C_OFDM0_TRXPATHENA, R92C_OFDM0_TRMUXPAR, R92C_FPGA0_RFIFACESW(1),
    R92C_CONFIG_ANT(0), R92C_CONFIG_ANT(1), R92C_FPGA0_RFIFACESW(0),
    R92C_FPGA0_RFIFACEOE(0), R92C_FPGA0_RFIFACEOE(1), R92C_FPGA0_RFMOD
};

#define RtwnIqk88fMode(pAd, fOn) \
    RtwnSetBits4(pAd, R92C_FPGA0_IQK, 0xFFFFFF00, (fOn) ? 0x80800000 : 0)

static BOOL RtwnIqk88fShot(PRTWN_ADAPTER pAd, const RTWN_IQK88F_SHOT *pShot)
{
    DWORD dwLut;

    if (!RtwnIqk88fMode(pAd, FALSE) ||
        !RtwnRfRead(pAd, R88E_RF_WE_LUT, &dwLut) ||
        !RtwnRfWrite(pAd, R88E_RF_WE_LUT, dwLut | 0x80000) ||
        !RtwnRfWrite(pAd, R92C_RF_RCK_OS, pShot->dwRfRck) ||
        !RtwnRfWrite(pAd, R92C_RF_TXPA_G(0), 0x0000F) ||
        !RtwnRfWrite(pAd, R92C_RF_TXPA_G(1), pShot->dwRfTxPaG2) ||
        !RtwnRfWrite(pAd, R88F_RF_GAIN_CCA, 0x980) ||
        !RtwnRfWrite(pAd, R88F_RF_PAD_TXG, pShot->dwRfPad) ||
        !RtwnIqk88fMode(pAd, TRUE) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_TONE(0), pShot->dwTxTone) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_TONE(0), pShot->dwRxTone) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK_PI(0), pShot->dwTxPi) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK_PI(0), pShot->dwRxPi) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_RSP, pShot->dwAgcRsp) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF9000000) ||
        !RtwnBbWrite(pAd, R92C_IQK_AGC_PTS, 0xF8000000))
        return FALSE;
    Sleep(25);
    return RtwnIqk88fMode(pAd, FALSE) &&
           RtwnRfWrite(pAd, R88F_RF_GAIN_CCA, 0x180);
}

// Results of a transmit or receive shot; RTWN_IQK_FAIL when it failed.
static BOOL RtwnIqk88fResult(PRTWN_ADAPTER pAd, BOOL fTx, WORD aw[2])
{
    DWORD dwStatus, dwX, dwY;

    aw[0] = aw[1] = RTWN_IQK_FAIL;
    if (!RtwnBbRead(pAd, R92C_RX_POWER_IQK_AFTER(0), &dwStatus) ||
        !RtwnBbRead(pAd, fTx ? R92C_TX_POWER_IQK_BEFORE(0) : R92C_RX_POWER_IQK_BEFORE(0), &dwX) ||
        !RtwnBbRead(pAd, fTx ? R92C_TX_POWER_IQK_AFTER(0) : R92C_RX_POWER_IQK_AFTER(0), &dwY))
        return FALSE;
    dwX = RTWN_IQK_RESULT(dwX);
    dwY = RTWN_IQK_RESULT(dwY);
    if ((dwStatus & (fTx ? 1UL << 28 : 1UL << 27)) == 0 &&
        dwX != (fTx ? 0x142UL : 0x132UL) && dwY != (fTx ? 0x042UL : 0x036UL))
    {
        aw[0] = (WORD)dwX;
        aw[1] = (WORD)dwY;
    }
    return TRUE;
}

static BOOL RtwnIqk88fRun(PRTWN_ADAPTER pAd, WORD awTx[2], WORD awRx[2])
{
    WORD awTmp[2];
    DWORD dwLok = 0, i;

    awTx[0] = awTx[1] = awRx[0] = awRx[1] = RTWN_IQK_FAIL;

    // AFE on, all queues stopped, calibration setup
    for (i = 0; i < 16; i++)
        if (!RtwnBbWrite(pAd, g_awIqkAdda[i], 0x03C00014))
            return FALSE;
    if (!RtwnBbWrite(pAd, R92C_OFDM0_TRXPATHENA, 0x03A05600) ||
        !RtwnBbWrite(pAd, R92C_OFDM0_TRMUXPAR, 0x000800E4) ||
        !RtwnBbWrite(pAd, R92C_FPGA0_RFIFACESW(1), 0x25204000) ||
        !RtwnWrite1(pAd, R92C_TXPAUSE, R92C_TXPAUSE_ALL) ||
        !RtwnIqk88fMode(pAd, TRUE) ||
        !RtwnBbWrite(pAd, R92C_TX_IQK, 0x01007C00) ||
        !RtwnBbWrite(pAd, R92C_RX_IQK, 0x01004800))
        return FALSE;

    for (i = 0; i < 2 && awTx[0] == RTWN_IQK_FAIL; i++)
        if (!RtwnIqk88fShot(pAd, &g_aIqk88f[0]) ||
            !RtwnRfRead(pAd, R88F_RF_TXM_IDAC, &dwLok) ||
            !RtwnIqk88fResult(pAd, TRUE, awTx))
            return FALSE;

    for (i = 0; i < 2 && awRx[0] == RTWN_IQK_FAIL; i++)
    {
        if (!RtwnBbWrite(pAd, R92C_TX_IQK, 0x01007C00) ||
            !RtwnBbWrite(pAd, R92C_RX_IQK, 0x01004800) ||
            !RtwnIqk88fShot(pAd, &g_aIqk88f[1]) ||
            !RtwnIqk88fResult(pAd, TRUE, awTmp))
            return FALSE;
        if (awTmp[0] == RTWN_IQK_FAIL)
            continue;
        if (!RtwnBbWrite(pAd, R92C_TX_IQK, 0x80007C00 | ((DWORD)awTmp[0] << 16) | awTmp[1]) ||
            !RtwnBbWrite(pAd, R92C_RX_IQK, 0x01004800) ||
            !RtwnIqk88fShot(pAd, &g_aIqk88f[2]) ||
            !RtwnRfWrite(pAd, R88F_RF_TXM_IDAC, dwLok) ||
            !RtwnIqk88fResult(pAd, FALSE, awRx))
            return FALSE;
    }
    return RtwnIqk88fMode(pAd, FALSE);
}


static BOOL RtwnIqCalib88f(PRTWN_ADAPTER pAd)
{
    WORD aawTx[RTWN_IQK_RUNS][2], aawRx[RTWN_IQK_RUNS][2];
    WORD awTx[2] = { RTWN_IQK_FAIL, RTWN_IQK_FAIL }, awRx[2] = { RTWN_IQK_FAIL, RTWN_IQK_FAIL };
    DWORD adwAdda[16], adwBb[9], dwPathBb, dwPathRf, dwHssi1, dwAgc, dwGpio;
    UCHAR bTxPause, abBcn[2];
    DWORD i, j, n, dwStart = GetTickCount();
    BOOL fOk = TRUE;

    for (i = 0; i < 16; i++)
        if (!RtwnBbRead(pAd, g_awIqkAdda[i], &adwAdda[i]))
            return FALSE;
    for (i = 0; i < 9; i++)
        if (!RtwnBbRead(pAd, g_awIqk88fBb[i], &adwBb[i]))
            return FALSE;
    if (!RtwnRead1(pAd, R92C_TXPAUSE, &bTxPause) ||
        !RtwnRead1(pAd, R92C_BCN_CTRL, &abBcn[0]) ||
        !RtwnRead1(pAd, R92C_BCN_CTRL + 1, &abBcn[1]) ||
        !RtwnRead4(pAd, R92C_GPIO_MUXCFG, &dwGpio) ||
        !RtwnBbRead(pAd, R92C_HSSI_PARAM1(0), &dwHssi1) ||
        !RtwnBbRead(pAd, R92C_OFDM0_AGCCORE1(0), &dwAgc) ||
        !RtwnBbRead(pAd, R88F_PATH_SWITCH, &dwPathBb) ||
        !RtwnRfRead(pAd, R88F_RF_PATH, &dwPathRf))
        return FALSE;

    // Up to three runs, until two agree on both results.
    for (n = 0; n < RTWN_IQK_RUNS && fOk; n++)
    {
        fOk = RtwnIqk88fRun(pAd, aawTx[n], aawRx[n]);
        if (!fOk)
            break;
        RTWNINIT((TEXT("RTWLANU: IQ calibration run %u: TX 0x%03x 0x%03x, RX 0x%03x 0x%03x\r\n"),
                  n + 1, aawTx[n][0], aawTx[n][1], aawRx[n][0], aawRx[n][1]));
        for (i = 0; i < n; i++)
        {
            if (awTx[0] == RTWN_IQK_FAIL && RtwnIqkPairSame(aawTx[i], aawTx[n]))
                memcpy(awTx, aawTx[i], sizeof(awTx));
            if (awRx[0] == RTWN_IQK_FAIL && RtwnIqkPairSame(aawRx[i], aawRx[n]))
                memcpy(awRx, aawRx[i], sizeof(awRx));
        }
        if (awTx[0] != RTWN_IQK_FAIL && awRx[0] != RTWN_IQK_FAIL)
            break;
    }

    // Put everything back, also after a failure.
    fOk = RtwnIqk88fMode(pAd, FALSE) && fOk;
    fOk = RtwnBbWrite(pAd, R92C_HSSI_PARAM1(0), dwHssi1) && fOk;
    for (j = 0; j < 16; j++)
        fOk = RtwnBbWrite(pAd, g_awIqkAdda[j], adwAdda[j]) && fOk;
    for (j = 0; j < 9; j++)
        fOk = RtwnBbWrite(pAd, g_awIqk88fBb[j], adwBb[j]) && fOk;
    fOk = RtwnWrite1(pAd, R92C_TXPAUSE, bTxPause) && fOk;
    fOk = RtwnWrite1(pAd, R92C_BCN_CTRL, abBcn[0]) && fOk;
    fOk = RtwnWrite1(pAd, R92C_BCN_CTRL + 1, abBcn[1]) && fOk;
    fOk = RtwnWrite4(pAd, R92C_GPIO_MUXCFG, dwGpio) && fOk;
    fOk = RtwnBbWrite(pAd, R88F_PATH_SWITCH, dwPathBb) && fOk;
    fOk = RtwnRfWrite(pAd, R88F_RF_PATH, dwPathRf) && fOk;
    // Writing another gain first makes the baseband take the old one again.
    fOk = RtwnBbWrite(pAd, R92C_OFDM0_AGCCORE1(0), (dwAgc & ~0xFFUL) | 0x50) && fOk;
    fOk = RtwnBbWrite(pAd, R92C_OFDM0_AGCCORE1(0), dwAgc) && fOk;
    fOk = RtwnBbWrite(pAd, R92C_TX_IQK_TONE(0), 0x01008C00) && fOk;
    fOk = RtwnBbWrite(pAd, R92C_RX_IQK_TONE(0), 0x01008C00) && fOk;
    if (!fOk)
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: IQ calibration: TX %s, RX %s, %u ms\r\n"),
              (awTx[0] != RTWN_IQK_FAIL) ? TEXT("stable") : TEXT("NOT stable, not applied"),
              (awTx[0] != RTWN_IQK_FAIL && awRx[0] != RTWN_IQK_FAIL) ? TEXT("stable") :
              TEXT("NOT stable, not applied"), GetTickCount() - dwStart));
    return RtwnIqkWrite(pAd, awTx, awRx);
}

//------------------------------------------------------------------------------
// Dynamic initial gain (DIG). The baseband counts false alarms: OFDM
// (fast fsync, SB search, parity, illegal rate, CRC8, MCS fail) and CCK.
// Too many mean the receiver triggers on noise and is busy decoding
// garbage, missing real frames; then the OFDM initial gain index (IGI) is
// raised. The counter hold/read/reset sequence is the RTL8188E one
// documented by the Linux rtlwifi rtl8188ee driver (register facts only;
// that code is GPL). The thresholds are ours (rtwlanu.h).
//------------------------------------------------------------------------------
static BOOL RtwnFaRead(PRTWN_ADAPTER pAd, DWORD *pdwOfdm, DWORD *pdwCck)
{
    DWORD dwSync, dwCnt1, dwCnt2, dwCnt3, dwLow, dwUp;

    // Hold, read
    if (!RtwnSetBits4(pAd, R92C_OFDM0_LSTF, 0, 0x80000000) ||
        !RtwnSetBits4(pAd, R92C_OFDM1_LSTF, 0, 0x80000000) ||
        !RtwnBbRead(pAd, R92C_OFDM0_FRAMESYNC, &dwSync) ||
        !RtwnBbRead(pAd, R92C_OFDM_PHYCNT1, &dwCnt1) ||
        !RtwnBbRead(pAd, R92C_OFDM_PHYCNT2, &dwCnt2) ||
        !RtwnBbRead(pAd, R92C_OFDM_PHYCNT3, &dwCnt3) ||
        !RtwnSetBits4(pAd, R92C_CCK0_FAREPORT, 0, 0x00005000) ||
        !RtwnBbRead(pAd, R92C_CCK0_FACNT_LOWER, &dwLow) ||
        !RtwnBbRead(pAd, R92C_CCK0_FACNT_UPPER, &dwUp))
        return FALSE;

    *pdwOfdm = (dwSync & 0xFFFF) + (dwSync >> 16) + (dwCnt1 >> 16) +
               (dwCnt2 & 0xFFFF) + (dwCnt2 >> 16) + (dwCnt3 & 0xFFFF);
    *pdwCck = (dwLow & 0xFF) | (((dwUp >> 24) & 0xFF) << 8);

    // Reset, release
    return RtwnSetBits4(pAd, R92C_OFDM0_TRSWISOLATION, 0, 0x80000000) &&
           RtwnSetBits4(pAd, R92C_OFDM0_TRSWISOLATION, 0x80000000, 0) &&
           RtwnSetBits4(pAd, R92C_OFDM1_LSTF, 0, 0x08000000) &&
           RtwnSetBits4(pAd, R92C_OFDM1_LSTF, 0x08000000, 0) &&
           RtwnSetBits4(pAd, R92C_OFDM0_LSTF, 0x80000000, 0) &&
           RtwnSetBits4(pAd, R92C_OFDM1_LSTF, 0x80000000, 0) &&
           RtwnSetBits4(pAd, R92C_CCK0_FAREPORT, 0x00003000, 0) &&
           RtwnSetBits4(pAd, R92C_CCK0_FAREPORT, 0x00003000, 0x00002000) &&
           RtwnSetBits4(pAd, R92C_CCK0_FAREPORT, 0x0000C000, 0) &&
           RtwnSetBits4(pAd, R92C_CCK0_FAREPORT, 0x0000C000, 0x00008000);
}

static BOOL RtwnSetIgi(PRTWN_ADAPTER pAd, UCHAR bIgi)
{
    if (!RtwnSetBits4(pAd, R92C_OFDM0_AGCCORE1(0), R92C_OFDM0_AGCCORE1_IGI_M, bIgi))
        return FALSE;
    pAd->bIgi = bIgi;
    return TRUE;
}

// Call every RTWN_DIG_PERIOD_MS. Returns the false alarms counted since the
// last call and moves the IGI for the next period.
BOOL RtwnDigUpdate(PRTWN_ADAPTER pAd, DWORD *pdwOfdmFa, DWORD *pdwCckFa)
{
    DWORD dwFa;
    int iIgi;

    *pdwOfdmFa = *pdwCckFa = 0;
    if (!pAd->fHwReady || !RtwnFaRead(pAd, pdwOfdmFa, pdwCckFa))
        return FALSE;

    // OFDM only: the CCK false alarm count does not follow the IGI (it stayed
    // ~350 per period from IGI 0x26 to 0x35 on a noisy channel).
    dwFa = *pdwOfdmFa;
    iIgi = pAd->bIgi;

    // The floor expires after a quiet while.
    if (pAd->dwIgiFloorLeft > 0 && --pAd->dwIgiFloorLeft == 0)
        pAd->bIgiFloor = RTWN_DIG_IGI_MIN;

    if (dwFa > RTWN_DIG_FA_LARGE)
    {
        // This IGI is below the noise cliff: never step back down to it
        // for a while.
        if (iIgi + 1 > pAd->bIgiFloor)
            pAd->bIgiFloor = (UCHAR)((iIgi < RTWN_DIG_IGI_MAX) ? iIgi + 1 : RTWN_DIG_IGI_MAX);
        pAd->dwIgiFloorLeft = RTWN_DIG_FLOOR_PERIODS;
        iIgi += 4;
    }
    else if (dwFa > RTWN_DIG_FA_HIGH)
        iIgi += 2;
    else if (dwFa > RTWN_DIG_FA_MID)
        iIgi++;
    else if (dwFa < RTWN_DIG_FA_LOW)
        iIgi--;
    if (iIgi < pAd->bIgiFloor)
        iIgi = pAd->bIgiFloor;
    else if (iIgi > RTWN_DIG_IGI_MAX)
        iIgi = RTWN_DIG_IGI_MAX;

    return (iIgi == pAd->bIgi) || RtwnSetIgi(pAd, (UCHAR)iIgi);
}

static BOOL RtwnDigInit(PRTWN_ADAPTER pAd)
{
    DWORD dwAgc, dwOfdm, dwCck;

    // Start from the baseband table's IGI; clear the counters.
    if (!RtwnBbRead(pAd, R92C_OFDM0_AGCCORE1(0), &dwAgc))
        return FALSE;
    pAd->bIgi = (UCHAR)(dwAgc & R92C_OFDM0_AGCCORE1_IGI_M);
    pAd->bIgiFloor = RTWN_DIG_IGI_MIN;
    pAd->dwIgiFloorLeft = 0;
    return RtwnFaRead(pAd, &dwOfdm, &dwCck);
}

//------------------------------------------------------------------------------
// Channel (rtwn_set_chan, 20 MHz, RTL8188E). Transmit power is not set yet.
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
// Transmit power per channel group from the eFuse map (FreeBSD
// r88e_get_txpower / r92c_write_txpower, 20 MHz, one chain). Values are
// 0.5 dB steps of the TX AGC, capped at 0x3F; CCK 2M is 9 steps lower.
//------------------------------------------------------------------------------
static int RtwnSign4(UCHAR b)
{
    return (b & 0x08) ? (int)b - 16 : (int)b;
}

static UCHAR RtwnClampPwr(int i)
{
    return (UCHAR)((i < 0) ? 0 : (i > R92C_MAX_TX_PWR) ? R92C_MAX_TX_PWR : i);
}

static BOOL RtwnSetTxPower(PRTWN_ADAPTER pAd, UCHAR bChan)
{
    UCHAR bGroup, bCck, bCck2, bOfdm, bHt, bDiff;
    int iHt40;
    DWORD dwReg, dwOfdm, dwHt;

    // The RTL8188F puts channel 14 in group 4 and does not lower CCK 2M
    // (OpenBSD rtwn_r88e_get_txpower, 88F branches).
    bGroup = (bChan <= 2) ? 0 : (bChan <= 5) ? 1 : (bChan <= 8) ? 2 :
             (bChan <= 11) ? 3 : (bChan <= 13 || pAd->dwChip == RTWN_CHIP_88F) ? 4 : 5;
    if (bGroup == pAd->bPwrGroup)
        return TRUE;

    bCck = RtwnClampPwr(pAd->abRom[R88E_ROM_CCK_TX_PWR + bGroup]);
    bCck2 = (pAd->dwChip == RTWN_CHIP_88F) ? bCck : (bCck < 9) ? 0 : (UCHAR)(bCck - 9);
    iHt40 = (bGroup < 5) ? pAd->abRom[R88E_ROM_HT40_TX_PWR + bGroup] : 0;
    bDiff = pAd->abRom[R88E_ROM_TX_PWR_DIFF];
    bOfdm = RtwnClampPwr(iHt40 + RtwnSign4((UCHAR)(bDiff & 0x0F)));
    bHt = RtwnClampPwr(iHt40 + RtwnSign4((UCHAR)(bDiff >> 4)));
    dwOfdm = bOfdm * 0x01010101UL;
    dwHt = bHt * 0x01010101UL;

    if (!RtwnBbRead(pAd, R92C_TXAGC_A_CCK1_MCS32, &dwReg) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_A_CCK1_MCS32, (dwReg & ~0x0000FF00UL) | ((DWORD)bCck << 8)) ||
        !RtwnBbRead(pAd, R92C_TXAGC_B_CCK11_A_CCK2_11, &dwReg) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_B_CCK11_A_CCK2_11,
                     (dwReg & 0x000000FFUL) | ((DWORD)bCck2 << 8) |
                     ((DWORD)bCck << 16) | ((DWORD)bCck << 24)) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_RATE18_06, dwOfdm) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_RATE54_24, dwOfdm) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_MCS03_MCS00, dwHt) ||
        !RtwnBbWrite(pAd, R92C_TXAGC_MCS07_MCS04, dwHt))
    {
        pAd->bPwrGroup = 0xFF;
        return FALSE;
    }

    // Logged once per group (the first sweep visits all of them).
    if ((pAd->dwPwrGroupsLogged & (1UL << bGroup)) == 0)
    {
        pAd->dwPwrGroupsLogged |= 1UL << bGroup;
        RTWNINIT((TEXT("RTWLANU: TX power group %u (ch %u): CCK 0x%02x (2M 0x%02x), OFDM 0x%02x, HT20 0x%02x (eFuse HT40 0x%02x, diff 0x%02x)\r\n"),
                  bGroup, bChan, bCck, bCck2, bOfdm, bHt, iHt40, bDiff));
    }
    pAd->bPwrGroup = bGroup;
    return TRUE;
}

// RTL8188F 20 MHz baseband settings (OpenBSD rtwn_set_chan, 88F branch).
// OpenBSD writes 0x3 << 15 to the RX_DFIR field at bits 20-23, which clears
// the field; Linux writes 0x3 << 20, and the clock fields (bits 28-29) as 1
// instead of 3. We use the Linux values.
static BOOL RtwnSetBw20_88f(PRTWN_ADAPTER pAd)
{
    return RtwnSetBits4(pAd, R92C_FPGA0_RFMOD, 0x00000700, 0x7 << 8) &&
           RtwnSetBits4(pAd, R92C_FPGA0_RFMOD, 0x00007000, 0x5 << 12) &&
           RtwnSetBits4(pAd, R92C_OFDM0_TX_PSDO_NOISE_WEIGHT, 0xC0000000, 0) &&
           RtwnSetBits4(pAd, R92C_OFDM0_TX_PSDO_NOISE_WEIGHT, 0x20000000, 0x10000000) && // small bandwidth
           RtwnSetBits4(pAd, R92C_OFDM0_RXAFE, 0x20000000, 0x10000000) &&       // ADC buffer clock
           RtwnSetBits4(pAd, R88F_RX_DFIR, 0x00080000, 0) &&                    // OFDM RX DFIR
           RtwnSetBits4(pAd, R88F_RX_DFIR, 0x00F00000, 0x3 << 20);
}

BOOL RtwnSetChannel(PRTWN_ADAPTER pAd, UCHAR bChan)
{
    BOOL f88f = (pAd->dwChip == RTWN_CHIP_88F);

    if (!pAd->fHwReady || bChan < 1 || bChan > 14)
        return FALSE;

    if (!RtwnSetTxPower(pAd, bChan) ||
        (!f88f && !RtwnSetBits1(pAd, R92C_BWOPMODE, 0, R92C_BWOPMODE_20MHZ)) ||
        !RtwnSetBits4(pAd, R92C_FPGA0_RFMOD, R92C_RFMOD_40MHZ, 0) ||
        !RtwnSetBits4(pAd, R92C_FPGA1_RFMOD, R92C_RFMOD_40MHZ, 0) ||
        (f88f && !RtwnSetBw20_88f(pAd)) ||
        !RtwnRfWrite(pAd, R92C_RF_CHNLBW,
                     (pAd->dwRfChnlBw & ~0xFFFUL) | bChan | R88E_RF_CHNLBW_BW20))
        return FALSE;

    if (f88f && (!RtwnRfWrite(pAd, 0x87, 0x65) ||
                 !RtwnRfWrite(pAd, 0x1C, 0) ||
                 !RtwnRfWrite(pAd, 0xDF, 0x0140) ||
                 !RtwnRfWrite(pAd, 0x1B, 0x1C6C)))
        return FALSE;

    pAd->bChan = bChan;
    return TRUE;
}

//------------------------------------------------------------------------------
// Whole init (rtwn_init order), after RtwnPowerOn
//------------------------------------------------------------------------------
#define RTWN_STEP(name, expr)                                               \
    do {                                                                    \
        if (!(expr))                                                        \
        {                                                                   \
            RTWNERR((TEXT("RTWLANU: init step '%s' failed\r\n"), TEXT(name))); \
            return FALSE;                                                   \
        }                                                                   \
    } while (0)

static BOOL RtwnMacTable(PRTWN_ADAPTER pAd)
{
    const RTWN_INIT_TABLES *pTbl = RtwnTables(pAd);
    DWORD i;

    for (i = 0; i < pTbl->nMac; i++)
        if (!RtwnWrite1(pAd, pTbl->pMac[i].reg, pTbl->pMac[i].val))
            return FALSE;
    return (pAd->dwChip == RTWN_CHIP_88F) || RtwnWrite1(pAd, R92C_MAX_AGGR_NUM, 0x07);
}

static BOOL RtwnSetMacAddr(PRTWN_ADAPTER pAd)
{
    DWORD i;

    for (i = 0; i < 6; i++)
        if (!RtwnWrite1(pAd, (WORD)(R92C_MACID + i), pAd->abMac[i]))
            return FALSE;
    return TRUE;
}

BOOL RtwnHwInit(PRTWN_ADAPTER pAd)
{
    DWORD dwStart = GetTickCount(), dwT;
    BOOL f88f = (pAd->dwChip == RTWN_CHIP_88F);

    if (pAd->dwChip != RTWN_CHIP_88E && !f88f)
        return FALSE;
    pAd->fHwReady = FALSE;

    RTWN_STEP("DMA", RtwnDmaInit(pAd));

    // PHY status size in RX descriptors (64-bit words).
    RTWN_STEP("RX_DRVINFO_SZ", RtwnWrite1(pAd, R92C_RX_DRVINFO_SZ, 4));

    // Interrupts (reported on the bulk IN pipe, there is no interrupt
    // endpoint); OpenBSD leaves them off on the RTL8188F.
    RTWN_STEP("interrupts", f88f ||
              (RtwnWrite4(pAd, R88E_HISR, 0xFFFFFFFF) &&
               RtwnWrite4(pAd, R88E_HIMR, R88E_HIMR_CPWM | R88E_HIMR_CPWM2 |
                                          R88E_HIMR_TBDER | R88E_HIMR_PSTIMEOUT) &&
               RtwnWrite4(pAd, R88E_HIMRE, R88E_HIMRE_RXFOVW | R88E_HIMRE_TXFOVW |
                                           R88E_HIMRE_RXERR | R88E_HIMRE_TXERR) &&
               RtwnSetBits1(pAd, R92C_USB_SPECIAL_OPTION, 0,
                            R92C_USB_SPECIAL_OPTION_INT_BULK_SEL)));

    RTWN_STEP("MAC address", RtwnSetMacAddr(pAd));

    // No link (monitor) mode.
    RTWN_STEP("MSR", RtwnSetBits1(pAd, R92C_MSR, R92C_MSR_NETTYPE_MASK,
                                  R92C_MSR_NETTYPE_NOLINK));

    // RX filter: all frames to any address, multicast, broadcast, all
    // management and data frames, no control frames; PHY status appended.
    RTWN_STEP("RX filter",
              RtwnWrite4(pAd, R92C_RCR,
                         R92C_RCR_AAP | R92C_RCR_APM | R92C_RCR_AM | R92C_RCR_AB |
                         R92C_RCR_APP_ICV | R92C_RCR_AMF | R92C_RCR_HTC_LOC_CTRL |
                         R92C_RCR_APP_MIC | R92C_RCR_APP_PHYSTS) &&
              RtwnWrite4(pAd, R92C_MAR, 0xFFFFFFFF) &&
              RtwnWrite4(pAd, R92C_MAR + 4, 0xFFFFFFFF) &&
              RtwnWrite2(pAd, R92C_RXFLTMAP0, 0xFFFF) &&
              RtwnWrite2(pAd, R92C_RXFLTMAP1, 0x0000) &&
              RtwnWrite2(pAd, R92C_RXFLTMAP2, 0xFFFF));

    RTWN_STEP("RRSR", RtwnSetBits4(pAd, R92C_RRSR, R92C_RRSR_RATE_BITMAP_M,
                                   R92C_RRSR_RATE_CCK_ONLY_1M));
    RTWN_STEP("retry limits", RtwnWrite2(pAd, R92C_RL,
                                         (0x30 << R92C_RL_SRL_S) | (0x30 << R92C_RL_LRL_S)));
    RTWN_STEP("TXQ ctrl", RtwnSetBits1(pAd, R92C_FWHW_TXQ_CTRL, 0,
                                       R92C_FWHW_TXQ_CTRL_AMPDU_RTY_NEW));
    RTWN_STEP("ACK timeout", RtwnWrite1(pAd, R92C_ACKTO, 0x40));
    RTWN_STEP("aggregation", RtwnAggrInit(pAd));

    RTWN_STEP("beacon params",
              RtwnWrite2(pAd, R92C_BCN_CTRL, (R92C_BCN_CTRL_DIS_TSF_UDT0 << 8) |
                                             R92C_BCN_CTRL_DIS_TSF_UDT0) &&
              RtwnWrite2(pAd, R92C_TBTT_PROHIBIT, 0x6404) &&
              (f88f || RtwnWrite1(pAd, R92C_DRVERLYINT, R92C_DRVERLYINT_INIT_TIME)) &&
              RtwnWrite1(pAd, R92C_BCNDMATIM, R92C_BCNDMATIM_INIT_TIME) &&
              RtwnWrite2(pAd, R92C_BCNTCFG, 0x660F));

    dwT = GetTickCount();
    RTWNINIT((TEXT("RTWLANU: DMA/MAC setup done in %u ms\r\n"), dwT - dwStart));

    if (!RtwnLoadFirmware(pAd))
        return FALSE;

    dwT = GetTickCount();
    RTWN_STEP("MAC table", RtwnMacTable(pAd));
    RTWN_STEP("BB init", RtwnBbInit(pAd));
    RTWN_STEP("RF init", RtwnRfInit(pAd));
    RTWNINIT((TEXT("RTWLANU: MAC/BB/RF tables written in %u ms (RF CHNLBW 0x%05x, xtal 0x%02x, CCK hipwr %u)\r\n"),
              GetTickCount() - dwT, pAd->dwRfChnlBw, pAd->abRom[RTWN_ROM_XTAL] & 0x3F,
              pAd->fCckHiPwr));

    RTWN_STEP("MAC TX/RX enable", RtwnSetBits2(pAd, R92C_CR, 0,
                                               R92C_CR_MACTXEN | R92C_CR_MACRXEN));
    RTWN_STEP("CCK/OFDM enable",
              RtwnSetBits4(pAd, R92C_FPGA0_RFMOD, 0, R92C_RFMOD_CCK_EN) &&
              RtwnSetBits4(pAd, R92C_FPGA0_RFMOD, 0, R92C_RFMOD_OFDM_EN));
    RTWN_STEP("CAM clear", RtwnWrite4(pAd, R92C_CAMCMD,
                                      R92C_CAMCMD_POLLING | R92C_CAMCMD_CLR));
    RTWN_STEP("SECCFG", RtwnWrite2(pAd, R92C_SECCFG,
                                   R92C_SECCFG_TXUCKEY_DEF | R92C_SECCFG_RXUCKEY_DEF |
                                   R92C_SECCFG_TXENC_ENA | R92C_SECCFG_RXENC_ENA |
                                   R92C_SECCFG_TXBCKEY_DEF | R92C_SECCFG_RXBCKEY_DEF));
    RTWN_STEP("HW sequence", RtwnWrite1(pAd, R92C_HWSEQ_CTRL, 0xFF));
    RTWN_STEP("IQ calibration", f88f ? RtwnIqCalib88f(pAd) : RtwnIqCalib(pAd));
    RTWN_STEP("LC calibration", RtwnLcCalib(pAd));
    RTWN_STEP("GPIO", RtwnSetBits1(pAd, R92C_GPIO_MUXCFG, R92C_GPIO_MUXCFG_ENBT, 0));

    pAd->fHwReady = TRUE;
    pAd->bPwrGroup = 0xFF;
    if (!RtwnSetChannel(pAd, 1))
    {
        pAd->fHwReady = FALSE;
        RTWNERR((TEXT("RTWLANU: init step 'channel 1' failed\r\n")));
        return FALSE;
    }

    // TX reports (for rate control later; the RTL8188F sends them as C2H
    // events instead, which the RX path skips).
    RTWN_STEP("TX reports", f88f ||
              RtwnSetBits1(pAd, R88E_TX_RPT_CTRL, 0, R88E_TX_RPT_CTRL_EN));
    RTWN_STEP("DIG", RtwnDigInit(pAd));

    RTWNINIT((TEXT("RTWLANU: %s radio ready on channel 1, init took %u ms\r\n"),
              pAd->pszChip, GetTickCount() - dwStart));
    return TRUE;
}
