//
// chip.c - BCM43430: internal bus, firmware download, frame transport
//
// The chip is a small computer: an ARM Cortex-M3 with 512 KB of RAM, the
// radio, and an SDIO core. Function 1 is a window into its internal bus,
// function 2 a queue of frames. The driver loads the firmware and its board
// settings (NVRAM) into the RAM and starts the CPU; from then on everything
// is frames on function 2: commands, events and Ethernet frames, each with a
// 12 byte transport header (length, checksum, sequence, channel, credit).
//
// One thread (BusThread) moves the frames. Everything else hands frames to it:
// a queue for sends, one command at a time (BwIoctl).
//
// Register sequences and structures after OpenBSD bwfm.c / if_bwfm_sdio.c
// (ISC licence):
//
// Copyright (c) 2010-2016 Broadcom Corporation
// Copyright (c) 2016,2017 Patrick Wildt <patrick@blueri.se>
//
// Permission to use, copy, modify, and/or distribute this software for any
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
#include "bcmwlan.h"

#define FILE_FIRMWARE           L"\\Windows\\cyfmac43430-sdio.bin"
#define FILE_NVRAM              L"\\Windows\\brcmfmac43430-sdio.txt"

#define CHIP_ID_43430           43430

// Function 1 registers
#define F1_FRAME_CONTROL        0x1000D
#define  F1_FC_READ_TERM        0x01
#define  F1_FC_WRITE_TERM       0x02
#define F1_WATERMARK            0x10008
#define F1_WINDOW_LOW           0x1000A
#define F1_WINDOW_MID           0x1000B
#define F1_WINDOW_HIGH          0x1000C
#define F1_CLOCK                0x1000E
#define  F1_CLK_FORCE_ALP       0x01
#define  F1_CLK_FORCE_HT        0x02
#define  F1_CLK_ALP_REQ         0x08
#define  F1_CLK_HT_REQ          0x10
#define  F1_CLK_HWREQ_OFF       0x20
#define  F1_CLK_ALP_AVAIL       0x40
#define  F1_CLK_HT_AVAIL        0x80
#define F1_PULLUP               0x1000F
#define F1_WAKEUP               0x1001E
#define  F1_WAKEUP_HTWAIT       0x02
#define F1_SLEEP                0x1001F
#define  F1_SLEEP_KSO           0x01
#define CCCR_INT_ENABLE         0x04
#define CCCR_ABORT              0x06
#define CCCR_BRCM_CARDCAP       0xF0
#define  CARDCAP_CMD14          0x06
#define CCCR_BRCM_CARDCTRL      0xF1
#define  CARDCTRL_WLANRESET     0x02

#define SB_WINDOW               0x8000          // 32 KB window
#define SB_ACCESS_4B            0x8000

// Chip common
#define CC_BASE                 0x18000000
#define CC_CHIPID               0x000
#define CC_CAPS                 0x004
#define  CC_CAPS_PMU            0x10000000
#define CC_CAPS_EXT             0x0AC
#define  CC_CAPS_EXT_AOB        0x40
#define CC_EROMPTR              0x0FC
#define CC_SR_CONTROL1          0x508
#define CC_PMUCONTROL           0x600
#define  PMUCONTROL_RES_RELOAD  (2 << 13)
#define CC_PMUCAPS              0x604

// Core wrappers
#define AG_IOCTL                0x408
#define  AG_IOCTL_CLK           0x01
#define  AG_IOCTL_FGC           0x02
#define  AG_D11_PHYCLOCKEN      0x04
#define  AG_D11_PHYRESET        0x08
#define AG_RESET                0x800

#define CORE_CHIPCOMMON         0x800
#define CORE_SOCRAM             0x80E
#define CORE_80211              0x812
#define CORE_PMU                0x827
#define CORE_SDIO               0x829
#define CORE_ARM_CM3            0x82A
#define CORE_GCI                0x840

#define SOCRAM_COREINFO         0x00
#define SOCRAM_BANKIDX          0x10
#define SOCRAM_BANKINFO         0x40
#define SOCRAM_BANKPDA          0x44

// SDIO core
#define SD_INTSTATUS            0x020
#define  INT_HMB_FRAME          (1 << 6)
#define  INT_HMB_HOST           (1 << 7)
#define  INT_HMB_MASK           0xF0
#define  INT_CHIPACTIVE         (1 << 29)
#define SD_HOSTINTMASK          0x024
#define SD_TOSBMAILBOX          0x040
#define  SMB_NAK                0x01
#define  SMB_INT_ACK            0x02
#define SD_TOSBMAILBOXDATA      0x048
#define SD_TOHOSTMAILBOXDATA    0x04C
#define  HMB_NAKHANDLED         0x01
#define  HMB_DEVREADY           0x02
#define  HMB_FWREADY            0x08
#define  HMB_FWHALT             0x10
#define SDPCM_PROT_VERSION      4

// Transport header: length, ~length, sequence, channel, next length, data
// offset, flow control, credit, 2 reserved
#define HDR_SIZE                12
#define CH_CONTROL              0
#define CH_EVENT                1
#define CH_DATA                 2
#define CH_GLOM                 3
#define FIRST_READ              64

#define BCDC_VERSION_FLAGS      0x20
#define BCDC_SIZE               4
#define DCMD_SIZE               16
#define DCMD_ERROR              0x01
#define DCMD_SET                0x02

//------------------------------------------------------------------------------
// The chip's internal bus. csBus is held by every caller.
//
static BOOL
SetWindow(PBW_ADAPTER pAd, DWORD dwAddr)
{
    DWORD dwWindow = dwAddr & ~(SB_WINDOW - 1);

    if (pAd->dwWindow == dwWindow) return TRUE;
    pAd->dwWindow = 1;                  // unknown until all three are written
    if (!BwSdioWriteByte(pAd, 1, F1_WINDOW_LOW, (BYTE)((dwWindow >> 8) & 0x80)) ||
        !BwSdioWriteByte(pAd, 1, F1_WINDOW_MID, (BYTE)(dwWindow >> 16)) ||
        !BwSdioWriteByte(pAd, 1, F1_WINDOW_HIGH, (BYTE)(dwWindow >> 24))) {
        return FALSE;
    }
    pAd->dwWindow = dwWindow;
    return TRUE;
}

static DWORD
Read4(PBW_ADAPTER pAd, DWORD dwAddr)
{
    DWORD dw = 0;

    if (!SetWindow(pAd, dwAddr) ||
        !BwSdioTransfer(pAd, FALSE, 1, (dwAddr & (SB_WINDOW - 1)) | SB_ACCESS_4B, TRUE, &dw, 4)) {
        return 0xFFFFFFFF;
    }
    return dw;
}

static BOOL
Write4(PBW_ADAPTER pAd, DWORD dwAddr, DWORD dw)
{
    return SetWindow(pAd, dwAddr) &&
        BwSdioTransfer(pAd, TRUE, 1, (dwAddr & (SB_WINDOW - 1)) | SB_ACCESS_4B, TRUE, &dw, 4);
}

static BYTE
Read1(PBW_ADAPTER pAd, DWORD dwAddr)
{
    BYTE b = 0;

    BwSdioReadByte(pAd, (dwAddr < 0x800) ? 0 : 1, dwAddr, &b);
    return b;
}

static BOOL
Write1(PBW_ADAPTER pAd, DWORD dwAddr, BYTE b)
{
    return BwSdioWriteByte(pAd, (dwAddr < 0x800) ? 0 : 1, dwAddr, b);
}

// The chip's RAM. pv DWORD aligned; the size is rounded up to 4.
static BOOL
Memory(PBW_ADAPTER pAd, BOOL fWrite, DWORD dwAddr, void *pv, DWORD cb)
{
    BYTE *pb = (BYTE *)pv;
    DWORD cbPart, dwOffset;

    cb = ALIGN_UP(cb, 4);
    while (cb != 0) {
        dwOffset = dwAddr & (SB_WINDOW - 1);
        cbPart = min(cb, SB_WINDOW - dwOffset);
        if (!SetWindow(pAd, dwAddr) ||
            !BwSdioTransfer(pAd, fWrite, 1, dwOffset | SB_ACCESS_4B, TRUE, pb, cbPart)) {
            return FALSE;
        }
        dwAddr += cbPart;
        pb += cbPart;
        cb -= cbPart;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// Cores
//
static BOOL
CoreIsUp(PBW_ADAPTER pAd, DWORD dwWrap)
{
    return (Read4(pAd, dwWrap + AG_IOCTL) & (AG_IOCTL_FGC | AG_IOCTL_CLK)) == AG_IOCTL_CLK &&
        (Read4(pAd, dwWrap + AG_RESET) & 1) == 0;
}

static void
CoreDisable(PBW_ADAPTER pAd, DWORD dwWrap, DWORD dwPreReset, DWORD dwReset)
{
    DWORD i;

    if ((Read4(pAd, dwWrap + AG_RESET) & 1) == 0) {
        Write4(pAd, dwWrap + AG_IOCTL, dwPreReset | AG_IOCTL_FGC | AG_IOCTL_CLK);
        Read4(pAd, dwWrap + AG_IOCTL);
        Write4(pAd, dwWrap + AG_RESET, 1);
        BwDelayUs(pAd, 20);
        for (i = 0; i < 300 && Read4(pAd, dwWrap + AG_RESET) != 1; i++) {}
        if (i == 300) BWERR((L"BCMWLAN: core 0x%x does not enter reset\r\n", dwWrap));
    }
    Write4(pAd, dwWrap + AG_IOCTL, dwReset | AG_IOCTL_FGC | AG_IOCTL_CLK);
    Read4(pAd, dwWrap + AG_IOCTL);
}

static void
CoreReset(PBW_ADAPTER pAd, DWORD dwWrap, DWORD dwPreReset, DWORD dwReset, DWORD dwPostReset)
{
    DWORD i;

    CoreDisable(pAd, dwWrap, dwPreReset, dwReset);
    for (i = 0; i < 50 && (Read4(pAd, dwWrap + AG_RESET) & 1); i++) {
        Write4(pAd, dwWrap + AG_RESET, 0);
        BwDelayUs(pAd, 60);
    }
    if (i == 50) BWERR((L"BCMWLAN: core 0x%x does not leave reset\r\n", dwWrap));
    Write4(pAd, dwWrap + AG_IOCTL, dwPostReset | AG_IOCTL_CLK);
    Read4(pAd, dwWrap + AG_IOCTL);
}

// Addresses of one core from the chip's table (EROM)
static BOOL
CoreAddresses(PBW_ADAPTER pAd, DWORD *pdwErom, DWORD *pdwBase, DWORD *pdwWrap)
{
    DWORD dw, dwType, dwSize, dwKind, dwWrapKind;

    *pdwBase = *pdwWrap = 0;
    dw = Read4(pAd, *pdwErom);
    dwType = dw & 0xF;
    if (dwType == 3) {                          // master port
        dwWrapKind = 3;
        *pdwErom += 4;
    } else if ((dwType & ~8) == 5) {            // address
        dwWrapKind = 2;
    } else {
        return FALSE;
    }
    do {
        do {
            dw = Read4(pAd, *pdwErom);
            dwType = dw & 0xF;
            if (dwType == 1) return TRUE;       // next component
            if (dwType == 0xF) return FALSE;    // end of the table
            *pdwErom += 4;
        } while ((dwType & ~8) != 5);
        if (dwType & 8) *pdwErom += 4;
        dwSize = (dw >> 4) & 3;
        if (dwSize == 3) {
            *pdwErom += (Read4(pAd, *pdwErom) & 8) ? 8 : 4;
        }
        if (dwSize > 1) continue;               // only 4 and 8 KB areas
        dwKind = (dw >> 6) & 3;
        if (*pdwBase == 0 && dwKind == 0) *pdwBase = dw & 0xFFFFF000;
        if (*pdwWrap == 0 && dwKind == dwWrapKind) *pdwWrap = dw & 0xFFFFF000;
    } while (*pdwBase == 0 || *pdwWrap == 0);
    return TRUE;
}

static BOOL
FindCores(PBW_ADAPTER pAd)
{
    DWORD dwErom = Read4(pAd, CC_BASE + CC_EROMPTR);
    DWORD dw, dw2, dwId, dwRev, dwBase, dwWrap, n;

    for (n = 0; n < 512; n++) {
        dw = Read4(pAd, dwErom);
        dwErom += 4;
        if ((dw & 0xF) == 0xF) break;
        if ((dw & 0xF) != 1) continue;
        dwId = (dw >> 8) & 0xFFF;
        dw2 = Read4(pAd, dwErom);
        dwErom += 4;
        if ((dw2 & 0xF) != 1) return FALSE;
        dwRev = dw2 >> 24;
        if (((dw2 >> 14) & 0x3FF) == 0 && dwId != CORE_PMU && dwId != CORE_GCI) continue;
        if (!CoreAddresses(pAd, &dwErom, &dwBase, &dwWrap)) continue;
        if (pAd->fVerbose) {
            BWLOG((L"BCMWLAN: core 0x%03x rev %u at 0x%08x, wrapper 0x%08x\r\n", dwId, dwRev, dwBase, dwWrap));
        }
        switch (dwId) {
        case CORE_CHIPCOMMON: pAd->dwCc = dwBase; pAd->dwCcRev = dwRev; break;
        case CORE_PMU:        pAd->dwPmu = dwBase; break;
        case CORE_SDIO:       pAd->dwSdioCore = dwBase; pAd->dwSdioRev = dwRev; break;
        case CORE_ARM_CM3:    pAd->dwArmWrap = dwWrap; break;
        case CORE_80211:      pAd->dwD11Wrap = dwWrap; break;
        case CORE_SOCRAM:     pAd->dwRamCore = dwBase; pAd->dwRamWrap = dwWrap; pAd->dwRamRev = dwRev; break;
        }
    }
    return pAd->dwCc != 0 && pAd->dwSdioCore != 0 && pAd->dwArmWrap != 0 &&
        pAd->dwD11Wrap != 0 && pAd->dwRamCore != 0;
}

static void
HoldCpu(PBW_ADAPTER pAd)
{
    CoreDisable(pAd, pAd->dwArmWrap, 0, 0);
    CoreReset(pAd, pAd->dwD11Wrap, AG_D11_PHYRESET | AG_D11_PHYCLOCKEN,
              AG_D11_PHYCLOCKEN, AG_D11_PHYCLOCKEN);
    CoreReset(pAd, pAd->dwRamWrap, 0, 0, 0);
    // 43430: switch off the remapping of the RAM's bank 3
    Write4(pAd, pAd->dwRamCore + SOCRAM_BANKIDX, 3);
    Write4(pAd, pAd->dwRamCore + SOCRAM_BANKPDA, 0);
}

static void
FindRamSize(PBW_ADAPTER pAd)
{
    DWORD nBanks, i;

    if (!CoreIsUp(pAd, pAd->dwRamWrap)) CoreReset(pAd, pAd->dwRamWrap, 0, 0, 0);
    nBanks = (Read4(pAd, pAd->dwRamCore + SOCRAM_COREINFO) >> 4) & 0xF;
    pAd->dwRamSize = 0;
    for (i = 0; i < nBanks; i++) {
        Write4(pAd, pAd->dwRamCore + SOCRAM_BANKIDX, i);
        pAd->dwRamSize += ((Read4(pAd, pAd->dwRamCore + SOCRAM_BANKINFO) & 0x7F) + 1) * 8192;
    }
    pAd->dwSrSize = 64 * 1024;                  // 43430
}

static BOOL
WaitClock(PBW_ADAPTER pAd, BYTE bBits, DWORD dwMs)
{
    DWORD dwTick = GetTickCount();
    BYTE b;

    do {
        b = Read1(pAd, F1_CLOCK);
        if ((b & bBits) == bBits) return TRUE;
        Sleep(1);
    } while (GetTickCount() - dwTick < dwMs);
    BWERR((L"BCMWLAN: chip clock 0x%02x not available (0x%02x)\r\n", bBits, b));
    return FALSE;
}

static BOOL
Identify(PBW_ADAPTER pAd)
{
    DWORD dw;

    Write1(pAd, F1_CLOCK, F1_CLK_ALP_REQ | F1_CLK_HWREQ_OFF);
    if (!WaitClock(pAd, F1_CLK_ALP_AVAIL, 500)) return FALSE;
    Write1(pAd, F1_CLOCK, F1_CLK_HWREQ_OFF | F1_CLK_FORCE_ALP);
    BwDelayUs(pAd, 65);
    Write1(pAd, F1_PULLUP, 0);

    dw = Read4(pAd, CC_BASE + CC_CHIPID);
    pAd->dwChip = dw & 0xFFFF;
    pAd->dwChipRev = (dw >> 16) & 0xF;
    BWLOG((L"BCMWLAN: chip BCM%u revision %u (id 0x%08x)\r\n", pAd->dwChip, pAd->dwChipRev, dw));
    if (pAd->dwChip != CHIP_ID_43430 || (dw >> 28) != 1) {
        BWERR((L"BCMWLAN: this chip is not supported\r\n"));
        return FALSE;
    }
    if (!FindCores(pAd)) {
        BWERR((L"BCMWLAN: the chip's core table is incomplete\r\n"));
        return FALSE;
    }
    HoldCpu(pAd);
    FindRamSize(pAd);

    pAd->dwCcCaps = Read4(pAd, pAd->dwCc + CC_CAPS);
    pAd->dwCcCapsExt = Read4(pAd, pAd->dwCc + CC_CAPS_EXT);
    if (pAd->dwCcRev < 35 || !(pAd->dwCcCapsExt & CC_CAPS_EXT_AOB) || pAd->dwPmu == 0) {
        pAd->dwPmu = pAd->dwCc;
    }
    if (pAd->dwCcCaps & CC_CAPS_PMU) {
        pAd->dwPmuRev = Read4(pAd, pAd->dwPmu + CC_PMUCAPS) & 0xFF;
    }
    BWLOG((L"BCMWLAN: RAM %u KB, SDIO core rev %u, PMU rev %u\r\n",
        pAd->dwRamSize / 1024, pAd->dwSdioRev, pAd->dwPmuRev));

    if (pAd->dwSdioRev >= 12) {
        BYTE b = Read1(pAd, F1_SLEEP);
        if (!(b & F1_SLEEP_KSO)) Write1(pAd, F1_SLEEP, (BYTE)(b | F1_SLEEP_KSO));
    }
    Write1(pAd, CCCR_BRCM_CARDCTRL, (BYTE)(Read1(pAd, CCCR_BRCM_CARDCTRL) | CARDCTRL_WLANRESET));
    Write4(pAd, pAd->dwPmu + CC_PMUCONTROL,
           Read4(pAd, pAd->dwPmu + CC_PMUCONTROL) | PMUCONTROL_RES_RELOAD);
    BwSdioEnableFunction(pAd, 2, FALSE);
    Write1(pAd, F1_CLOCK, 0);
    return pAd->dwRamSize != 0;
}

//------------------------------------------------------------------------------
// Files
//
BYTE *
BwLoadFile(LPCWSTR pszName, DWORD *pcb)
{
    HANDLE hFile = CreateFile(pszName, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD cb, cbRead = 0;
    BYTE *pb = NULL;

    if (hFile == INVALID_HANDLE_VALUE) {
        BWERR((L"BCMWLAN: cannot open %s (%u)\r\n", pszName, GetLastError()));
        return NULL;
    }
    cb = GetFileSize(hFile, NULL);
    if (cb != 0 && cb < 0x100000) pb = (BYTE *)LocalAlloc(LMEM_ZEROINIT, cb + 64);
    if (pb != NULL && (!ReadFile(hFile, pb, cb, &cbRead, NULL) || cbRead != cb)) {
        LocalFree(pb);
        pb = NULL;
    }
    CloseHandle(hFile);
    *pcb = cb;
    return pb;
}

// Board settings: "name=value" lines become zero terminated strings, padded to
// 4 bytes, then a word with the length and its complement. In place.
static DWORD
ConvertNvram(BYTE *pb, DWORD cb)
{
    DWORD i, cbOut = 0, cbLine = 0, dwToken;
    BOOL fSkip = FALSE;

    for (i = 0; i < cb; i++) {
        BYTE b = pb[i];
        if (b == '\n') {
            if (cbLine > 0) pb[cbOut++] = 0;
            cbLine = 0;
            fSkip = FALSE;
        } else if (!fSkip && b != '\r') {
            if (b == '#' && cbLine == 0) {
                fSkip = TRUE;
            } else {
                pb[cbOut++] = b;
                cbLine++;
            }
        }
    }
    // The buffer has 64 spare bytes
    do {
        pb[cbOut++] = 0;
    } while (cbOut & 3);
    dwToken = (cbOut / 4) & 0xFFFF;
    dwToken |= ~dwToken << 16;
    memcpy(pb + cbOut, &dwToken, 4);
    return cbOut + 4;
}

static BOOL
Download(PBW_ADAPTER pAd, DWORD dwAddr, BYTE *pb, DWORD cb, LPCWSTR pszWhat)
{
    BYTE *pbCheck = (BYTE *)LocalAlloc(LMEM_FIXED, ALIGN_UP(cb, 4));
    BOOL fOk;

    if (pbCheck == NULL) return FALSE;
    fOk = Memory(pAd, TRUE, dwAddr, pb, cb) && Memory(pAd, FALSE, dwAddr, pbCheck, cb);
    if (fOk && memcmp(pb, pbCheck, cb) != 0) {
        BWERR((L"BCMWLAN: %s reads back differently\r\n", pszWhat));
        fOk = FALSE;
    }
    LocalFree(pbCheck);
    return fOk;
}

static BOOL
StartFirmware(PBW_ADAPTER pAd)
{
    DWORD cbFw = 0, cbNv = 0, dwTick = GetTickCount();
    BYTE *pbFw = BwLoadFile(FILE_FIRMWARE, &cbFw);
    BYTE *pbNv = BwLoadFile(FILE_NVRAM, &cbNv);
    BOOL fOk = FALSE;
    BYTE bClock;

    if (pbFw == NULL || pbNv == NULL) goto done;
    cbNv = ConvertNvram(pbNv, cbNv);

    Write1(pAd, F1_CLOCK, F1_CLK_ALP_REQ);
    if (!WaitClock(pAd, F1_CLK_ALP_AVAIL, 500)) goto done;
    if (!Download(pAd, 0, pbFw, cbFw, L"firmware") ||
        !Download(pAd, pAd->dwRamSize - cbNv, pbNv, cbNv, L"NVRAM")) {
        BWERR((L"BCMWLAN: firmware download failed\r\n"));
        goto done;
    }
    BWLOG((L"BCMWLAN: firmware loaded, %u + %u bytes in %u ms\r\n", cbFw, cbNv, GetTickCount() - dwTick));

    // Start the CPU
    Write4(pAd, pAd->dwSdioCore + SD_INTSTATUS, 0xFFFFFFFF);
    CoreReset(pAd, pAd->dwArmWrap, 0, 0, 0);

    Write1(pAd, F1_CLOCK, F1_CLK_HT_REQ);
    if (!WaitClock(pAd, F1_CLK_HT_AVAIL, 5000)) goto done;
    bClock = Read1(pAd, F1_CLOCK);
    Write1(pAd, F1_CLOCK, (BYTE)(bClock | F1_CLK_FORCE_HT));
    Write4(pAd, pAd->dwSdioCore + SD_TOSBMAILBOXDATA, SDPCM_PROT_VERSION << 16);
    if (!BwSdioEnableFunction(pAd, 2, TRUE)) goto done;
    Write4(pAd, pAd->dwSdioCore + SD_HOSTINTMASK, INT_HMB_MASK | INT_CHIPACTIVE);
    Write1(pAd, F1_WATERMARK, 8);
    if (pAd->dwPmuRev >= 17 && Read4(pAd, pAd->dwCc + CC_SR_CONTROL1) != 0) {
        // Save and restore: the chip may sleep by itself; keep its bus awake
        Write1(pAd, F1_WAKEUP, (BYTE)(Read1(pAd, F1_WAKEUP) | F1_WAKEUP_HTWAIT));
        Write1(pAd, CCCR_BRCM_CARDCAP, CARDCAP_CMD14);
        Write1(pAd, F1_CLOCK, F1_CLK_FORCE_HT);
        pAd->fSaveRestore = TRUE;
    } else {
        Write1(pAd, F1_CLOCK, bClock);
    }
    fOk = TRUE;
done:
    if (pbFw != NULL) LocalFree(pbFw);
    if (pbNv != NULL) LocalFree(pbNv);
    return fOk;
}

BOOL
BwChipStart(PBW_ADAPTER pAd)
{
    BOOL fOk;

    EnterCriticalSection(&pAd->csBus);
    pAd->dwWindow = 1;
    pAd->bTxSeq = 0xFF;
    pAd->bTxMax = 0;
    fOk = BwSdioEnableFunction(pAd, 1, TRUE) && Identify(pAd) && StartFirmware(pAd);
    LeaveCriticalSection(&pAd->csBus);
    return fOk;
}

//------------------------------------------------------------------------------
// The firmware's own log: a ring in the chip's RAM, found through a structure
// whose address the firmware leaves at the end of the RAM.
//
void
BwChipConsole(PBW_ADAPTER pAd)
{
    DWORD adwShared[8], adwConsole[5], cb, i, iLine = 0;
    BYTE *pb = NULL;
    CHAR szLine[121];
    DWORD dwAddr = pAd->dwRamSize - 4 - pAd->dwSrSize, dw = 0;

    EnterCriticalSection(&pAd->csBus);
    if (pAd->dwConsole == 0) {
        if (Memory(pAd, FALSE, dwAddr, &dw, 4) && dw != 0 && ((~dw >> 16) & 0xFFFF) != (dw & 0xFFFF) &&
            dw < pAd->dwRamSize && Memory(pAd, FALSE, dw, adwShared, sizeof(adwShared))) {
            pAd->dwConsole = adwShared[5];
        }
    }
    if (pAd->dwConsole != 0 && pAd->dwConsole < pAd->dwRamSize &&
        Memory(pAd, FALSE, pAd->dwConsole, adwConsole, sizeof(adwConsole))) {
        cb = adwConsole[3];
        if (cb != 0 && cb <= 0x4000 && adwConsole[2] < pAd->dwRamSize &&
            (pb = (BYTE *)LocalAlloc(LMEM_FIXED, cb + 4)) != NULL &&
            !Memory(pAd, FALSE, adwConsole[2], pb, cb)) {
            LocalFree(pb);
            pb = NULL;
        }
    }
    LeaveCriticalSection(&pAd->csBus);
    if (pb == NULL) {
        BWLOG((L"BCMWLAN: no firmware log\r\n"));
        return;
    }
    for (i = 0; i < cb; i++) {
        BYTE b = pb[(adwConsole[4] + i) % cb];
        if (b == '\n' || iLine == 120) {
            szLine[iLine] = 0;
            if (iLine > 0) BWLOG((L"BCMWLAN fw: %S\r\n", szLine));
            iLine = 0;
        } else if (b >= 0x20 && b < 0x7F) {
            szLine[iLine++] = b;
        }
    }
    LocalFree(pb);
}

//------------------------------------------------------------------------------
// Frames to the chip
//
static BOOL
FrameWrite(PBW_ADAPTER pAd, BYTE *pb, DWORD cb)
{
    DWORD cbSend = (cb > 512) ? ALIGN_UP(cb, 512) : ALIGN_UP(cb, 4);

    memset(pb + cb, 0, cbSend - cb);
    if (!SetWindow(pAd, pAd->dwCc)) return FALSE;
    if (BwSdioTransfer(pAd, TRUE, 2, (pAd->dwCc & (SB_WINDOW - 1)) | SB_ACCESS_4B, TRUE, pb, cbSend)) {
        return TRUE;
    }
    Write1(pAd, CCCR_ABORT, 2);
    Write1(pAd, F1_FRAME_CONTROL, F1_FC_WRITE_TERM);
    return FALSE;
}

static BOOL
FrameRead(PBW_ADAPTER pAd, BYTE *pb, DWORD cb)
{
    return SetWindow(pAd, pAd->dwCc) &&
        BwSdioTransfer(pAd, FALSE, 2, (pAd->dwCc & (SB_WINDOW - 1)) | SB_ACCESS_4B, FALSE, pb, cb);
}

static void
AbortRead(PBW_ADAPTER pAd)
{
    pAd->dwRxBad++;
    Write1(pAd, CCCR_ABORT, 2);
    Write1(pAd, F1_FRAME_CONTROL, F1_FC_READ_TERM);
    Write4(pAd, pAd->dwSdioCore + SD_TOSBMAILBOX, SMB_NAK);
}

static BOOL
HaveCredit(PBW_ADAPTER pAd)
{
    BYTE b = (BYTE)(pAd->bTxMax - pAd->bTxSeq);

    return b != 0 && !(b & 0x80);
}

static void
PutHeader(PBW_ADAPTER pAd, BYTE *pb, DWORD cb, BYTE bChannel)
{
    pb[0] = (BYTE)cb;
    pb[1] = (BYTE)(cb >> 8);
    pb[2] = (BYTE)~cb;
    pb[3] = (BYTE)(~cb >> 8);
    pb[4] = pAd->bTxSeq++;
    pb[5] = bChannel;
    pb[6] = 0;
    pb[7] = HDR_SIZE;
    memset(pb + 8, 0, 4);
}

// Returns TRUE if frames are left that wait for credit.
static BOOL
SendFrames(PBW_ADAPTER pAd)
{
    BW_TX_SLOT *pSlot;
    DWORD cb;
    BOOL fSent = FALSE;

    while (pAd->nTx != 0 && HaveCredit(pAd)) {
        pSlot = &pAd->pTx[pAd->iTx];
        cb = HDR_SIZE + pSlot->cb;
        PutHeader(pAd, pAd->pbTxBuf, cb, (BYTE)(pSlot->fControl ? CH_CONTROL : CH_DATA));
        memcpy(pAd->pbTxBuf + HDR_SIZE, pSlot->fControl ? pSlot->pb : pSlot->ab, pSlot->cb);
        if (!FrameWrite(pAd, pAd->pbTxBuf, cb)) {
            pAd->dwTxDataFail++;
        } else if (!pSlot->fControl) {
            pAd->dwTxBytes += pSlot->cb;
        }
        EnterCriticalSection(&pAd->csTx);
        pAd->iTx = (pAd->iTx + 1) % BW_TX_SLOTS;
        pAd->nTx--;
        LeaveCriticalSection(&pAd->csTx);
        fSent = TRUE;
    }
    if (fSent) SetEvent(pAd->hTxSpace);
    return pAd->nTx != 0;
}

// A free slot, or NULL. csTx is held on success.
static BW_TX_SLOT *
GetSlot(PBW_ADAPTER pAd)
{
    DWORD dwTick = GetTickCount();

    for (;;) {
        EnterCriticalSection(&pAd->csTx);
        if (pAd->nTx < BW_TX_SLOTS) {
            return &pAd->pTx[(pAd->iTx + pAd->nTx) % BW_TX_SLOTS];
        }
        LeaveCriticalSection(&pAd->csTx);
        // The bus thread itself must not wait: only it makes space
        if (GetCurrentThreadId() == pAd->dwBusThreadId || pAd->fClosing ||
            GetTickCount() - dwTick > 200) {
            pAd->dwTxFull++;
            return NULL;
        }
        WaitForSingleObject(pAd->hTxSpace, 20);
    }
}

BOOL
BwChipSendFrame(PBW_ADAPTER pAd, const UCHAR *pbHeader, DWORD cbHeader,
                const UCHAR *pbBody, DWORD cbBody)
{
    BW_TX_SLOT *pSlot;

    if (BCDC_SIZE + cbHeader + cbBody > BW_PKT_MAX || (pSlot = GetSlot(pAd)) == NULL) return FALSE;
    pSlot->fControl = FALSE;
    pSlot->pb = NULL;
    pSlot->ab[0] = BCDC_VERSION_FLAGS;
    pSlot->ab[1] = pSlot->ab[2] = pSlot->ab[3] = 0;
    memcpy(pSlot->ab + BCDC_SIZE, pbHeader, cbHeader);
    memcpy(pSlot->ab + BCDC_SIZE + cbHeader, pbBody, cbBody);
    pSlot->cb = BCDC_SIZE + cbHeader + cbBody;
    pAd->nTx++;
    LeaveCriticalSection(&pAd->csTx);
    if (GetCurrentThreadId() != pAd->dwBusThreadId) SetEvent(pAd->hIntr);
    return TRUE;
}

void
BwChipWaitTxEmpty(PBW_ADAPTER pAd, DWORD dwMs)
{
    DWORD dwTick = GetTickCount();

    while (pAd->nTx != 0 && GetTickCount() - dwTick < dwMs) Sleep(1);
}

//------------------------------------------------------------------------------
// Firmware commands
//
int
BwIoctl(PBW_ADAPTER pAd, BOOL fSet, DWORD dwCmd, void *pv, DWORD cb)
{
    BW_TX_SLOT *pSlot;
    DWORD *pdw = (DWORD *)pAd->pbIoctl;
    int iResult;

    if (cb > BW_IOCTL_MAX || GetCurrentThreadId() == pAd->dwBusThreadId) return BW_ERR_PARAM;
    EnterCriticalSection(&pAd->csIoctl);
    pAd->wIoctlId++;
    pdw[0] = dwCmd;
    pdw[1] = cb;
    pdw[2] = ((DWORD)pAd->wIoctlId << 16) | (fSet ? DCMD_SET : 0);
    pdw[3] = 0;
    if (cb != 0) memcpy(pAd->pbIoctl + DCMD_SIZE, pv, cb);
    pAd->cbIoctl = DCMD_SIZE + cb;

    pSlot = GetSlot(pAd);
    if (pSlot == NULL) {
        LeaveCriticalSection(&pAd->csIoctl);
        return BW_ERR_TIMEOUT;
    }
    ResetEvent(pAd->hIoctlDone);
    pAd->fIoctlWait = TRUE;
    pSlot->fControl = TRUE;
    pSlot->pb = pAd->pbIoctl;
    pSlot->cb = pAd->cbIoctl;
    pAd->nTx++;
    LeaveCriticalSection(&pAd->csTx);
    SetEvent(pAd->hIntr);

    if (WaitForSingleObject(pAd->hIoctlDone, 3000) != WAIT_OBJECT_0) {
        EnterCriticalSection(&pAd->csTx);
        pAd->fIoctlWait = FALSE;
        LeaveCriticalSection(&pAd->csTx);
        BWERR((L"BCMWLAN: firmware command %u%s not answered (sequence %u, credit up to %u, %u queued)\r\n",
            dwCmd, fSet ? L" (set)" : L"", pAd->bTxSeq, pAd->bTxMax, pAd->nTx));
        iResult = BW_ERR_TIMEOUT;
    } else {
        iResult = (pdw[2] & DCMD_ERROR) ? (int)pdw[3] : 0;
        if ((pdw[2] & DCMD_ERROR) && iResult == 0) iResult = BW_ERR_PARAM;
        if (!fSet && cb != 0) memcpy(pv, pAd->pbIoctl + DCMD_SIZE, cb);
    }
    LeaveCriticalSection(&pAd->csIoctl);
    return iResult;
}

static void
RxControl(PBW_ADAPTER pAd, const BYTE *pb, DWORD cb)
{
    DWORD adw[4];

    if (cb < DCMD_SIZE) return;
    memcpy(adw, pb, sizeof(adw));
    EnterCriticalSection(&pAd->csTx);
    if (pAd->fIoctlWait && (adw[2] >> 16) == pAd->wIoctlId) {
        memcpy(pAd->pbIoctl, pb, min(cb, pAd->cbIoctl));
        pAd->fIoctlWait = FALSE;
        SetEvent(pAd->hIoctlDone);
    }
    LeaveCriticalSection(&pAd->csTx);
}

//------------------------------------------------------------------------------
// Frames from the chip
//
static void
Dispatch(PBW_ADAPTER pAd, const BYTE *pb, DWORD cb)
{
    DWORD dwOffset = pb[7], cbSkip;
    BYTE bChannel = (BYTE)(pb[5] & 0xF);

    if (dwOffset < HDR_SIZE || dwOffset > cb) {
        pAd->dwRxBad++;
        return;
    }
    pb += dwOffset;
    cb -= dwOffset;
    if (cb == 0) return;                        // only credit
    if (bChannel == CH_CONTROL) {
        RxControl(pAd, pb, cb);
        return;
    }
    if (bChannel != CH_EVENT && bChannel != CH_DATA) {
        if (pAd->dwRxBad++ < 5) BWERR((L"BCMWLAN: frame on channel %u, %u bytes\r\n", bChannel, cb));
        return;
    }
    cbSkip = BCDC_SIZE + ((cb >= BCDC_SIZE) ? pb[3] * 4 : 0);
    if (cb < cbSkip + 14) {
        // Data frames without a body carry only flow control
        return;
    }
    pb += cbSkip;
    cb -= cbSkip;
    if (bChannel == CH_EVENT) {
        BwWlRxEvent(pAd, pb, cb);
    } else {
        pAd->dwRxBytes += cb;
        BwConnRxFrame(pAd, pb, cb);
    }
}

static BOOL
ReceiveFrame(PBW_ADAPTER pAd)
{
    BYTE *pb = pAd->pbBuf;
    DWORD cb, cbCheck, cbRest;

    if (!FrameRead(pAd, pb, FIRST_READ)) {
        AbortRead(pAd);
        return FALSE;
    }
    cb = pb[0] | (pb[1] << 8);
    cbCheck = pb[2] | (pb[3] << 8);
    if (cb == 0 && cbCheck == 0) return FALSE;  // queue empty
    if ((cb ^ cbCheck) != 0xFFFF || cb < HDR_SIZE || cb > BW_BUF_SIZE - 512) {
        if (pAd->dwRxBad < 10) {
            BWERR((L"BCMWLAN: bad frame header, length 0x%04x check 0x%04x\r\n", cb, cbCheck));
        }
        AbortRead(pAd);
        return FALSE;
    }
    if (cb > FIRST_READ) {
        cbRest = cb - FIRST_READ;
        cbRest = (cbRest > 512) ? ALIGN_UP(cbRest, 512) : ALIGN_UP(cbRest, 4);
        if (!FrameRead(pAd, pb + FIRST_READ, cbRest)) {
            AbortRead(pAd);
            return FALSE;
        }
    }
    pAd->dwRxFrames++;
    pAd->bTxMax = pb[9];
    Dispatch(pAd, pb, cb);
    return TRUE;
}

static void
ServiceChip(PBW_ADAPTER pAd)
{
    DWORD dwStatus, dwMail;

    dwStatus = Read4(pAd, pAd->dwSdioCore + SD_INTSTATUS);
    if (dwStatus == 0xFFFFFFFF) return;
    dwStatus &= INT_HMB_MASK | INT_CHIPACTIVE;
    if (dwStatus != 0) Write4(pAd, pAd->dwSdioCore + SD_INTSTATUS, dwStatus);
    if (dwStatus & INT_HMB_HOST) {
        dwMail = Read4(pAd, pAd->dwSdioCore + SD_TOHOSTMAILBOXDATA);
        Write4(pAd, pAd->dwSdioCore + SD_TOSBMAILBOX, SMB_INT_ACK);
        if (dwMail & (HMB_DEVREADY | HMB_FWREADY)) {
            BWLOG((L"BCMWLAN: firmware running (0x%x)\r\n", dwMail));
        }
        if (dwMail & HMB_FWHALT) {
            BWERR((L"BCMWLAN: the firmware has crashed\r\n"));
        }
    }
}

static DWORD WINAPI
BusThread(LPVOID pv)
{
    PBW_ADAPTER pAd = (PBW_ADAPTER)pv;
    DWORD dwWait = 20, n;
    BOOL fWaiting;

    while (!pAd->fClosing) {
        if (WaitForSingleObject(pAd->hIntr, dwWait) == WAIT_OBJECT_0) pAd->dwInterrupts++;
        if (pAd->fClosing) break;
        pAd->dwBusLoops++;
        EnterCriticalSection(&pAd->csBus);
        BwSdioCardInterrupt(pAd, FALSE);
        ServiceChip(pAd);
        n = 0;
        do {
            fWaiting = SendFrames(pAd);
            if (++n > 200) {
                SetEvent(pAd->hIntr);           // let others at the bus
                break;
            }
        } while (ReceiveFrame(pAd));
        fWaiting = SendFrames(pAd);
        BwSdioCardInterrupt(pAd, TRUE);
        LeaveCriticalSection(&pAd->csBus);
        InterruptDone(SYSINTR_SDHC);
        dwWait = (fWaiting || pAd->fIoctlWait) ? 2 : 100;
    }
    BwSdioCardInterrupt(pAd, FALSE);
    return 0;
}

BOOL
BwChipStartThread(PBW_ADAPTER pAd)
{
    if (!InterruptInitialize(SYSINTR_SDHC, pAd->hIntr, NULL, 0)) {
        BWERR((L"BCMWLAN: InterruptInitialize failed (%u)\r\n", GetLastError()));
        return FALSE;
    }
    pAd->fIntrInit = TRUE;
    EnterCriticalSection(&pAd->csBus);
    Write1(pAd, CCCR_INT_ENABLE, 0x07);         // master, functions 1 and 2
    LeaveCriticalSection(&pAd->csBus);
    pAd->hBusThread = CreateThread(NULL, 0, BusThread, pAd, CREATE_SUSPENDED, &pAd->dwBusThreadId);
    if (pAd->hBusThread == NULL) return FALSE;
    CeSetThreadPriority(pAd->hBusThread, (int)pAd->dwPriority);
    ResumeThread(pAd->hBusThread);
    return TRUE;
}

void
BwChipStopThread(PBW_ADAPTER pAd)
{
    if (pAd->hBusThread != NULL) {
        SetEvent(pAd->hIntr);
        WaitForSingleObject(pAd->hBusThread, 5000);
        CloseHandle(pAd->hBusThread);
        pAd->hBusThread = NULL;
    }
    if (pAd->fIntrInit) {
        InterruptDisable(SYSINTR_SDHC);
        pAd->fIntrInit = FALSE;
    }
}
