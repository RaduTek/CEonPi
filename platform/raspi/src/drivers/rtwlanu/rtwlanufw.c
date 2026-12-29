//
// rtwlanufw.c
//
// Power-on and 8051 firmware download for the RTL8188EU (W2) and the
// RTL8188FTV (W7).
//
// Follows FreeBSD rtwn (r88eu_power_on in rtl8188e/usb/r88eu_init.c,
// rtwn_load_firmware in if_rtwn_fw.c, r88e_fw_reset and
// r88e_fw_download_enable in rtl8188e/r88e_fw.c) and, for the RTL8188FTV,
// OpenBSD (urtwn_r88f_power_on in if_urtwn.c, rtwn_load_firmware and
// rtwn_r88e_fw_reset in rtwn.c), ISC licence:
//
// Copyright (c) 2010 Damien Bergamini <damien.bergamini@free.fr>
// Copyright (c) 2014 Kevin Lo <kevlo@FreeBSD.org>
// Copyright (c) 2015-2016 Andriy Voskoboinyk <avos@FreeBSD.org>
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
#include "rtwlanu.h"

//------------------------------------------------------------------------------
// Register helpers
//------------------------------------------------------------------------------
BOOL RtwnSetBits1(PRTWN_ADAPTER pAd, WORD wAddr, UCHAR bClr, UCHAR bSet)
{
    UCHAR b;

    if (!RtwnRead1(pAd, wAddr, &b))
        return FALSE;
    return RtwnWrite1(pAd, wAddr, (UCHAR)((b & ~bClr) | bSet));
}

// Change bits of a wider register through one of its bytes (dwShift = byte
// index), as rtwn_setbits_1_shift does: only that byte is read and written.
static BOOL RtwnSetBits1Shift(PRTWN_ADAPTER pAd, WORD wAddr, DWORD dwClr,
                              DWORD dwSet, DWORD dwShift)
{
    return RtwnSetBits1(pAd, (WORD)(wAddr + dwShift),
                        (UCHAR)(dwClr >> (8 * dwShift)),
                        (UCHAR)(dwSet >> (8 * dwShift)));
}

BOOL RtwnSetBits2(PRTWN_ADAPTER pAd, WORD wAddr, WORD wClr, WORD wSet)
{
    WORD w;

    if (!RtwnRead2(pAd, wAddr, &w))
        return FALSE;
    return RtwnWrite2(pAd, wAddr, (WORD)((w & ~wClr) | wSet));
}

BOOL RtwnSetBits4(PRTWN_ADAPTER pAd, WORD wAddr, DWORD dwClr, DWORD dwSet)
{
    DWORD dw;

    if (!RtwnRead4(pAd, wAddr, &dw))
        return FALSE;
    return RtwnWrite4(pAd, wAddr, (dw & ~dwClr) | dwSet);
}

// Poll a register until (value & dwMask) == dwWant or dwTimeoutMs passes.
// cb = register width (1, 2 or 4). Each poll is a control transfer, so
// short waits need no sleep; dwSleepMs spaces out the long ones.
BOOL RtwnWaitBits(PRTWN_ADAPTER pAd, WORD wAddr, DWORD cb, DWORD dwMask,
                         DWORD dwWant, DWORD dwTimeoutMs, DWORD dwSleepMs,
                         DWORD *pdwLast)
{
    DWORD dwStart = GetTickCount();
    DWORD dwVal = 0;
    UCHAR b;
    WORD w;

    for (;;)
    {
        if (cb == 1)
        {
            if (!RtwnRead1(pAd, wAddr, &b))
                return FALSE;
            dwVal = b;
        }
        else if (cb == 2)
        {
            if (!RtwnRead2(pAd, wAddr, &w))
                return FALSE;
            dwVal = w;
        }
        else if (!RtwnRead4(pAd, wAddr, &dwVal))
        {
            return FALSE;
        }

        if ((dwVal & dwMask) == dwWant)
            break;
        if (GetTickCount() - dwStart > dwTimeoutMs)
        {
            if (pdwLast != NULL)
                *pdwLast = dwVal;
            return FALSE;
        }
        if (dwSleepMs)
            Sleep(dwSleepMs);
    }

    if (pdwLast != NULL)
        *pdwLast = dwVal;
    return TRUE;
}

//------------------------------------------------------------------------------
// Power on, RTL8188FTV (OpenBSD urtwn_r88f_power_on)
//------------------------------------------------------------------------------
static BOOL RtwnPowerOn88f(PRTWN_ADAPTER pAd)
{
    DWORD dwVal = 0;

    // Enable WL suspend, USB APHY LDO off in suspend, software LPS off.
    if (!RtwnSetBits2(pAd, R92C_APS_FSMCO,
                      R92C_APS_FSMCO_AFSM_HSUS | R92C_APS_FSMCO_AFSM_PCIE, 0) ||
        !RtwnSetBits1(pAd, R88F_USB_APHY_LDO, 0x10, 0) ||
        !RtwnSetBits2(pAd, R92C_APS_FSMCO, R92C_APS_FSMCO_APFM_RSM, 0))
        return FALSE;

    if (!RtwnWaitBits(pAd, R92C_APS_FSMCO, 4, R92C_APS_FSMCO_SUS_HOST,
                      R92C_APS_FSMCO_SUS_HOST, 100, 0, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: chip not power ready (APS_FSMCO 0x%08x)\r\n"), dwVal));
        return FALSE;
    }

    // Disable HWPDN and WL suspend, then power the MAC on.
    if (!RtwnSetBits2(pAd, R92C_APS_FSMCO, R92C_APS_FSMCO_APDM_HPDN, 0) ||
        !RtwnSetBits2(pAd, R92C_APS_FSMCO, R92C_APS_FSMCO_AFSM_HSUS, 0) ||
        !RtwnSetBits2(pAd, R92C_APS_FSMCO, 0, R92C_APS_FSMCO_APFM_ONMAC))
        return FALSE;

    if (!RtwnWaitBits(pAd, R92C_APS_FSMCO, 2, R92C_APS_FSMCO_APFM_ONMAC, 0,
                      100, 0, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: MAC power on did not complete (APS_FSMCO 0x%04x)\r\n"), dwVal));
        return FALSE;
    }

    // Reduce RF noise; enable the MAC DMA, WMAC, scheduler and security
    // blocks.
    if (!RtwnWrite1(pAd, R92C_AFE_LDO_CTRL, 0x35) ||
        !RtwnWrite2(pAd, R92C_CR, 0) ||
        !RtwnSetBits2(pAd, R92C_CR, 0,
                      R92C_CR_HCI_TXDMA_EN | R92C_CR_TXDMA_EN |
                      R92C_CR_HCI_RXDMA_EN | R92C_CR_RXDMA_EN |
                      R92C_CR_PROTOCOL_EN | R92C_CR_SCHEDULE_EN |
                      R92C_CR_ENSEC | R92C_CR_CALTMR_EN))
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: %s powered on\r\n"), pAd->pszChip));
    return TRUE;
}

//------------------------------------------------------------------------------
// Power on (r88eu_power_on)
//------------------------------------------------------------------------------
BOOL RtwnPowerOn(PRTWN_ADAPTER pAd)
{
    DWORD dwVal = 0;

    if (pAd->dwChip == RTWN_CHIP_88F)
        return RtwnPowerOn88f(pAd);
    if (pAd->dwChip != RTWN_CHIP_88E)
        return FALSE;

    // Wait for the power-ready bit.
    if (!RtwnWaitBits(pAd, R92C_APS_FSMCO, 4, R92C_APS_FSMCO_SUS_HOST,
                      R92C_APS_FSMCO_SUS_HOST, 100, 0, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: chip not power ready (APS_FSMCO 0x%08x)\r\n"), dwVal));
        return FALSE;
    }

    // Reset the baseband.
    if (!RtwnSetBits1(pAd, R92C_SYS_FUNC_EN,
                      R92C_SYS_FUNC_EN_BBRSTB | R92C_SYS_FUNC_EN_BB_GLB_RST, 0) ||
        !RtwnSetBits1(pAd, R92C_AFE_XTAL_CTRL + 2, 0, 0x80))
        return FALSE;

    // Disable HWPDN and WL suspend, then power the MAC on and wait for the
    // chip to clear APFM_ONMAC.
    if (!RtwnSetBits1Shift(pAd, R92C_APS_FSMCO, R92C_APS_FSMCO_APDM_HPDN, 0, 1) ||
        !RtwnSetBits1Shift(pAd, R92C_APS_FSMCO,
                           R92C_APS_FSMCO_AFSM_HSUS | R92C_APS_FSMCO_AFSM_PCIE, 0, 1) ||
        !RtwnSetBits1Shift(pAd, R92C_APS_FSMCO, 0, R92C_APS_FSMCO_APFM_ONMAC, 1))
        return FALSE;

    if (!RtwnWaitBits(pAd, R92C_APS_FSMCO, 2, R92C_APS_FSMCO_APFM_ONMAC, 0,
                      100, 0, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: MAC power on did not complete (APS_FSMCO 0x%04x)\r\n"), dwVal));
        return FALSE;
    }

    // LDO normal mode; enable the MAC DMA, WMAC, scheduler and security
    // blocks.
    if (!RtwnSetBits1(pAd, R92C_LPLDO_CTRL, R92C_LPLDO_CTRL_SLEEP, 0) ||
        !RtwnWrite2(pAd, R92C_CR, 0) ||
        !RtwnSetBits2(pAd, R92C_CR, 0,
                      R92C_CR_HCI_TXDMA_EN | R92C_CR_TXDMA_EN |
                      R92C_CR_HCI_RXDMA_EN | R92C_CR_RXDMA_EN |
                      R92C_CR_PROTOCOL_EN | R92C_CR_SCHEDULE_EN |
                      R92C_CR_ENSEC | R92C_CR_CALTMR_EN))
        return FALSE;

    RTWNINIT((TEXT("RTWLANU: %s powered on\r\n"), pAd->pszChip));
    return TRUE;
}

//------------------------------------------------------------------------------
// Firmware download (rtwn_load_firmware)
//------------------------------------------------------------------------------

// Restart the 8051 (r88e_fw_reset). The RTL8188F also cycles the MCU IO
// wrapper around it (OpenBSD rtwn_r88e_fw_reset, 88F branch).
static BOOL RtwnFwReset(PRTWN_ADAPTER pAd)
{
    WORD w;

    if (pAd->dwChip == RTWN_CHIP_88F)
        return RtwnSetBits2(pAd, R92C_RSV_CTRL, R88E_RSV_CTRL_MIO_EN, 0) &&
               RtwnSetBits2(pAd, R92C_SYS_FUNC_EN, R92C_SYS_FUNC_EN_CPUEN, 0) &&
               RtwnSetBits2(pAd, R92C_RSV_CTRL, 0, R88E_RSV_CTRL_MIO_EN) &&
               RtwnSetBits2(pAd, R92C_SYS_FUNC_EN, 0, R92C_SYS_FUNC_EN_CPUEN);

    if (!RtwnRead2(pAd, R92C_SYS_FUNC_EN, &w))
        return FALSE;
    return RtwnWrite2(pAd, R92C_SYS_FUNC_EN, (WORD)(w & ~R92C_SYS_FUNC_EN_CPUEN)) &&
           RtwnWrite2(pAd, R92C_SYS_FUNC_EN, (WORD)(w | R92C_SYS_FUNC_EN_CPUEN));
}

// r88e_fw_download_enable
static BOOL RtwnFwDownloadEnable(PRTWN_ADAPTER pAd, BOOL fEnable)
{
    if (fEnable)
    {
        // Download enable, 8051 reset.
        return RtwnSetBits1(pAd, R92C_MCUFWDL, 0, R92C_MCUFWDL_EN) &&
               RtwnSetBits1Shift(pAd, R92C_MCUFWDL, R92C_MCUFWDL_ROM_DLEN, 0, 2);
    }
    // Download disable; on the RTL8188E the next byte is reserved for
    // firmware extension (OpenBSD skips it on the RTL8188F).
    if (!RtwnSetBits1(pAd, R92C_MCUFWDL, R92C_MCUFWDL_EN, 0))
        return FALSE;
    return (pAd->dwChip == RTWN_CHIP_88F) || RtwnWrite1(pAd, R92C_MCUFWDL + 1, 0);
}

// Write one page (up to 4 KB) of code through the download window.
static BOOL RtwnFwLoadPage(PRTWN_ADAPTER pAd, DWORD dwPage, const UCHAR *pb, DWORD cb)
{
    DWORD dwReg, dwLen;
    WORD wOff = RTWN_FW_START_ADDR;

    if (!RtwnRead4(pAd, R92C_MCUFWDL, &dwReg))
        return FALSE;
    dwReg = (dwReg & ~R92C_MCUFWDL_PAGE_M) |
            ((dwPage << R92C_MCUFWDL_PAGE_S) & R92C_MCUFWDL_PAGE_M);
    if (!RtwnWrite4(pAd, R92C_MCUFWDL, dwReg))
        return FALSE;

    while (cb > 0)
    {
        // Whole blocks, then 4-byte and single-byte writes for the tail,
        // as the BSD drivers do.
        if (cb > RTWN_FW_MAX_BLOCK_SIZE)
            dwLen = RTWN_FW_MAX_BLOCK_SIZE;
        else if (cb > 4)
            dwLen = 4;
        else
            dwLen = 1;
        if (!RtwnWriteRegion(pAd, wOff, pb, dwLen))
        {
            RTWNERR((TEXT("RTWLANU: firmware page %u write at 0x%04x failed\r\n"),
                     dwPage, wOff));
            return FALSE;
        }
        wOff = (WORD)(wOff + dwLen);
        pb += dwLen;
        cb -= dwLen;
    }
    return TRUE;
}

// Read the whole firmware file. Returns a LocalAlloc'ed buffer.
static UCHAR *RtwnReadFile(LPCTSTR pszFile, DWORD *pcb)
{
    HANDLE hFile;
    DWORD cb, cbRead = 0;
    UCHAR *pb = NULL;

    *pcb = 0;
    hFile = CreateFile(pszFile, GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE)
    {
        RTWNERR((TEXT("RTWLANU: cannot open %s (error %u)\r\n"), pszFile, GetLastError()));
        return NULL;
    }

    cb = GetFileSize(hFile, NULL);
    if (cb == 0xFFFFFFFF || cb < RTWN_FW_HDR_SIZE || cb > RTWN_FW_MAX_SIZE)
    {
        RTWNERR((TEXT("RTWLANU: %s has a bad size (%u bytes)\r\n"), pszFile, cb));
    }
    else if ((pb = (UCHAR *)LocalAlloc(LMEM_FIXED, cb)) != NULL)
    {
        if (!ReadFile(hFile, pb, cb, &cbRead, NULL) || cbRead != cb)
        {
            RTWNERR((TEXT("RTWLANU: reading %s failed (error %u)\r\n"), pszFile, GetLastError()));
            LocalFree(pb);
            pb = NULL;
        }
        else
        {
            *pcb = cb;
        }
    }

    CloseHandle(hFile);
    return pb;
}

BOOL RtwnLoadFirmware(PRTWN_ADAPTER pAd)
{
    UCHAR *pbFile, *pb, bFwdl;
    DWORD cbFile, cb, dwTry, dwPage, dwOff, dwChunk, dwVal = 0, dwStart;
    WORD wSig, wWantSig;
    BOOL fLoaded = FALSE, fOk = FALSE;

    if (pAd->dwChip == RTWN_CHIP_88E)
    {
        pbFile = RtwnReadFile(RTWN_FW_FILE_88E, &cbFile);
        wWantSig = R88E_FW_SIGNATURE;
    }
    else if (pAd->dwChip == RTWN_CHIP_88F)
    {
        pbFile = RtwnReadFile(RTWN_FW_FILE_88F, &cbFile);
        wWantSig = R88F_FW_SIGNATURE;
    }
    else
    {
        return FALSE;
    }
    if (pbFile == NULL)
        return FALSE;
    dwStart = GetTickCount();

    // Skip the header if there is one.
    pb = pbFile;
    cb = cbFile;
    wSig = (WORD)(pb[0] | (pb[1] << 8));
    if ((wSig >> 4) == wWantSig)
    {
        RTWNINIT((TEXT("RTWLANU: firmware V%u.%u (%02u-%02u %02u:%02u), %u bytes of code\r\n"),
                  pb[4] | (pb[5] << 8), pb[6] | (pb[7] << 8),
                  pb[8], pb[9], pb[10], pb[11], cb - RTWN_FW_HDR_SIZE));
        pb += RTWN_FW_HDR_SIZE;
        cb -= RTWN_FW_HDR_SIZE;
    }
    else
    {
        RTWNWARN((TEXT("RTWLANU: firmware has no %s header (signature 0x%04x), loading it whole\r\n"),
                  pAd->pszChip, wSig));
    }

    // If the 8051 already runs code from RAM, stop it first.
    if (!RtwnRead1(pAd, R92C_MCUFWDL, &bFwdl))
        goto done;
    if (bFwdl & R92C_MCUFWDL_RAM_DL_SEL)
    {
        RTWNINIT((TEXT("RTWLANU: firmware already running (MCUFWDL 0x%02x), reloading\r\n"), bFwdl));
        if (!RtwnWrite1(pAd, R92C_MCUFWDL, 0) || !RtwnFwReset(pAd))
            goto done;
    }

    // The RTL8188F needs the 8051 enabled for the download.
    if (pAd->dwChip == RTWN_CHIP_88F &&
        !RtwnSetBits2(pAd, R92C_SYS_FUNC_EN, 0, R92C_SYS_FUNC_EN_CPUEN))
        goto done;

    if (!RtwnFwDownloadEnable(pAd, TRUE))
        goto done;

    for (dwTry = 1; dwTry <= 3 && !fLoaded; dwTry++)
    {
        // Clear the download checksum report.
        if (!RtwnSetBits1(pAd, R92C_MCUFWDL, 0, R92C_MCUFWDL_CHKSUM_RPT))
            goto done;

        for (dwPage = 0, dwOff = 0; dwOff < cb; dwPage++, dwOff += dwChunk)
        {
            dwChunk = cb - dwOff;
            if (dwChunk > RTWN_FW_PAGE_SIZE)
                dwChunk = RTWN_FW_PAGE_SIZE;
            if (!RtwnFwLoadPage(pAd, dwPage, pb + dwOff, dwChunk))
                break;
        }
        if (dwOff < cb)
            continue;

        if (RtwnWaitBits(pAd, R92C_MCUFWDL, 4, R92C_MCUFWDL_CHKSUM_RPT,
                         R92C_MCUFWDL_CHKSUM_RPT, 250, 10, &dwVal))
            fLoaded = TRUE;
        else
            RTWNWARN((TEXT("RTWLANU: no firmware checksum report (try %u, MCUFWDL 0x%08x)\r\n"),
                      dwTry, dwVal));
    }
    if (!fLoaded)
    {
        RTWNERR((TEXT("RTWLANU: firmware download failed\r\n")));
        RtwnFwDownloadEnable(pAd, FALSE);
        goto done;
    }

    // Leave download mode, start the 8051 and wait for it to report ready.
    if (!RtwnFwDownloadEnable(pAd, FALSE) ||
        !RtwnSetBits4(pAd, R92C_MCUFWDL, R92C_MCUFWDL_WINTINI_RDY, R92C_MCUFWDL_RDY) ||
        !RtwnFwReset(pAd))
        goto done;

    if (!RtwnWaitBits(pAd, R92C_MCUFWDL, 4, R92C_MCUFWDL_WINTINI_RDY,
                      R92C_MCUFWDL_WINTINI_RDY, 500, 10, &dwVal))
    {
        RTWNERR((TEXT("RTWLANU: firmware did not start (MCUFWDL 0x%08x)\r\n"), dwVal));
        goto done;
    }

    RTWNINIT((TEXT("RTWLANU: firmware running (MCUFWDL 0x%08x), download took %u ms in %u attempt(s)\r\n"),
              dwVal, GetTickCount() - dwStart, dwTry - 1));
    fOk = TRUE;

    // RTL8188F: initialize the host-to-card command boxes.
    if (pAd->dwChip == RTWN_CHIP_88F && !RtwnWrite1(pAd, R92C_HMETFR, 0x0F))
        fOk = FALSE;

done:
    LocalFree(pbFile);
    return fOk;
}
