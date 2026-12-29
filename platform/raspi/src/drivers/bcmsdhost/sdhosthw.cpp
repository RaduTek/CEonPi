//
// sdhosthw.cpp - Broadcom SDHOST controller and its DMA channel, CEonPi
//
// One request at a time; the caller (bcmsdhost.cpp) holds its lock around
// every call. How a request runs:
//
//  - Commands without data are polled: they take a few microseconds. If the
//    card is busy after one (R1b), the command register stays busy as long,
//    and the controller's busy interrupt ends the request.
//  - Data goes through a DMA channel paced by the controller's DREQ, straight
//    into or out of the caller's pages. The channel's interrupt ends the
//    transfer, except for the last words of a read, which the CPU takes.
//    After a single block write the card is busy: busy interrupt again.
//  - Transfers below 512 bytes (card registers) are polled.
//
// After an open-ended multi block transfer the controller's state machine
// waits for another block; it must be put back into data mode by hand before
// the bus driver's CMD12.
//
#include "sdhosthw.h"

#define FSEL_ALT0               4
#define DMA_ENABLE_DWORD        (0xFF0 / 4)
#define DMA_CHAN_STRIDE_DWORDS  (0x100 / 4)
#define DMA_REGS_SIZE           0x1000
#define GPIO_REGS_SIZE          0xA0

#define TAG_GET_CLOCK_RATE      0x00030002
#define TAG_SET_SDHOST_CLOCK    0x00038042
#define TAG_GET_DMA_CHANNELS    0x00060001
#define CLOCK_ID_CORE           4

#define SPIN_US                 200     // then the wait goes on with Sleep(1)
#define MAX_ERRORS_LOGGED       24

CSdHostHw::CSdHostHw()
{
    m_pRegs = m_pGpio = m_pTimer = m_pDmaRegs = m_pDma = NULL;
    memset(&m_config, 0, sizeof(m_config));
    memset(&m_stats, 0, sizeof(m_stats));
    m_fDma = FALSE;
    m_dwHcfg = 0;
    m_dwCdiv = SDCDIV_MAX;
    m_dwClock = 0;
    m_fFirmwareClock = FALSE;
    m_nErrorsLogged = 0;
    m_pCb = NULL;
    m_dwCbBus = 0;
    m_pBounce = NULL;
    m_dwBouncePhys = 0;
    m_phase = PHASE_IDLE;
    m_fRead = m_fBounced = FALSE;
    m_pbLocked = m_pbData = NULL;
    m_cbData = m_cbHead = m_cbMiddle = 0;
    m_usBusy = 0;
    m_dwRca = 0;
    m_fLastFailed = FALSE;
    m_dwStartTick = m_usStart = 0;
}

CSdHostHw::~CSdHostHw()
{
    if (m_pDma != NULL) {
        StopDma();
    }
    if (m_pCb != NULL) FreePhysMem(m_pCb);
    if (m_pBounce != NULL) FreePhysMem(m_pBounce);
    if (m_pDmaRegs != NULL) MmUnmapIoSpace((PVOID)m_pDmaRegs, DMA_REGS_SIZE);
    if (m_pTimer != NULL) MmUnmapIoSpace((PVOID)m_pTimer, 8);
    if (m_pGpio != NULL) MmUnmapIoSpace((PVOID)m_pGpio, GPIO_REGS_SIZE);
    if (m_pRegs != NULL) MmUnmapIoSpace((PVOID)m_pRegs, SDHOST_SIZE);
}

static volatile DWORD *
MapRegisters(DWORD dwOffset, DWORD cb)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = PERIPHERAL_PA_BASE + dwOffset;
    return (volatile DWORD *)MmMapIoSpace(pa, cb, FALSE);
}

BOOL
CSdHostHw::Init(const SDHOST_CONFIG &config)
{
    m_config = config;
    m_pRegs = MapRegisters(SDHOST_BASEOFF, SDHOST_SIZE);
    m_pGpio = MapRegisters(GPIO_BASEOFF, GPIO_REGS_SIZE);
    m_pTimer = MapRegisters(SYSTEM_TIMER_BASEOFF, 8);
    if (m_pRegs == NULL || m_pGpio == NULL || m_pTimer == NULL) {
        RETAILMSG(1, (L"SDHOST: cannot map the registers\r\n"));
        return FALSE;
    }
    if (!m_config.fDisableDma) {
        m_fDma = InitDma();
    }
    RETAILMSG(1, (L"SDHOST: %s, high speed %s\r\n", m_fDma ? L"DMA" : L"no DMA, CPU transfers",
        m_config.fDisableHighSpeed ? L"off" : L"on"));

    RoutePins();
    return Reset();
}

//------------------------------------------------------------------------------
// One firmware property tag; returns the last value word, 0 on failure.
//
DWORD
CSdHostHw::FirmwareValue(DWORD dwTag, DWORD dwValue0, DWORD nValues)
{
    DWORD adw[5];
    DWORD cb = (3 + nValues) * sizeof(DWORD);
    DWORD dwOut = 0;

    memset(adw, 0, sizeof(adw));
    adw[0] = dwTag;
    adw[1] = nValues * sizeof(DWORD);
    adw[3] = dwValue0;
    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, cb, adw, cb, &dwOut) ||
        !(adw[2] & 0x80000000)) {
        return 0;
    }
    return adw[2 + nValues];
}

//------------------------------------------------------------------------------
// The SDHOST clock comes from the VideoCore core clock, which the firmware
// may change. It therefore offers to set the divider itself and to keep the SD
// clock right (tag 0x00038042: value 0 = rate asked for; values 1 and 2 come
// back as the rates it set). FALSE if the firmware does not do that.
//
BOOL
CSdHostHw::FirmwareClock(DWORD dwHz, DWORD *pdwHz)
{
    DWORD adw[6];
    DWORD dwOut = 0;

    adw[0] = TAG_SET_SDHOST_CLOCK;
    adw[1] = 3 * sizeof(DWORD);
    adw[2] = 0;
    adw[3] = dwHz;
    adw[4] = 0;
    adw[5] = 0;
    if (!KernelIoControl(IOCTL_HAL_MY_MAILBOX_PROPERTY, adw, sizeof(adw), adw,
                         sizeof(adw), &dwOut) || !(adw[2] & 0x80000000)) {
        return FALSE;
    }
    *pdwHz = max(adw[4], adw[5]);
    return (*pdwHz != 0 && *pdwHz != 0xFFFFFFFF);
}

BOOL
CSdHostHw::InitDma()
{
    ULONG pa = 0;
    DWORD dwMask = FirmwareValue(TAG_GET_DMA_CHANNELS, 0, 1);

    if ((dwMask & (1 << SDHOST_DMA_CHANNEL)) == 0) {
        RETAILMSG(1, (L"SDHOST: DMA channel %u is not in the firmware's mask 0x%04x\r\n",
            SDHOST_DMA_CHANNEL, dwMask));
        return FALSE;
    }
    m_pDmaRegs = MapRegisters(DMA_CONTROLLER_BASEOFF, DMA_REGS_SIZE);
    if (m_pDmaRegs == NULL) {
        return FALSE;
    }
    m_pCb = (SDHOST_DMA_CB *)AllocPhysMem(PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE, 0, 0, &pa);
    if (m_pCb == NULL) {
        return FALSE;
    }
    m_dwCbBus = pa + RASPI_DMA_BUS_OFFSET;
    m_pBounce = (BYTE *)AllocPhysMem(SDHOST_MAX_BYTES, PAGE_READWRITE, 0, 0, &pa);
    if (m_pBounce == NULL) {
        return FALSE;
    }
    m_dwBouncePhys = pa;

    m_pDma = m_pDmaRegs + SDHOST_DMA_CHANNEL * DMA_CHAN_STRIDE_DWORDS;
    m_pDmaRegs[DMA_ENABLE_DWORD] |= (1 << SDHOST_DMA_CHANNEL);
    m_pDma[DMA_OFF_CS / 4] = DMA_CS_RESET;
    Sleep(1);
    m_pDma[DMA_OFF_CS / 4] = DMA_CS_INT | DMA_CS_END;
    RETAILMSG(1, (L"SDHOST: DMA channel %u (firmware mask 0x%04x), burst %u\r\n",
        SDHOST_DMA_CHANNEL, dwMask, m_config.dwDmaBurst));
    return TRUE;
}

//------------------------------------------------------------------------------
// The card slot is on GPIO48-53 (CLK, CMD, DAT0-3): ALT0 = SDHOST, ALT3 =
// Arasan. Pull-ups on CMD and DAT0-3. GPIO34-39 (Wi-Fi) are not touched.
//
VOID
CSdHostHw::RoutePins()
{
    DWORD adwOld[6];
    DWORD i;

    for (i = 0; i < 6; i++) {
        DWORD dwPin = 48 + i;
        adwOld[i] = (m_pGpio[dwPin / 10] >> ((dwPin % 10) * 3)) & 7;
    }
    m_pGpio[GPPUD_OFFSET / 4] = 2;
    Sleep(1);
    m_pGpio[GPPUDCLK1_OFFSET / 4] = 0x1F << 17;
    Sleep(1);
    m_pGpio[GPPUD_OFFSET / 4] = 0;
    m_pGpio[GPPUDCLK1_OFFSET / 4] = 0;
    for (i = 0; i < 6; i++) {
        DWORD dwPin = 48 + i;
        DWORD dwShift = (dwPin % 10) * 3;
        m_pGpio[dwPin / 10] = (m_pGpio[dwPin / 10] & ~(7 << dwShift)) | (FSEL_ALT0 << dwShift);
    }
    RETAILMSG(1, (L"SDHOST: GPIO48-53 were function %x%x%x%x%x%x, now ALT0\r\n",
        adwOld[0], adwOld[1], adwOld[2], adwOld[3], adwOld[4], adwOld[5]));
}

//------------------------------------------------------------------------------
// Resets the controller; bus width and clock are kept. Sleeps about 40 ms.
//
BOOL
CSdHostHw::Reset()
{
    DWORD dwEdm;

    m_pRegs[SDVDD] = 0;
    m_pRegs[SDCMD] = 0;
    m_pRegs[SDARG] = 0;
    m_pRegs[SDTOUT] = 0x00F00000;
    m_pRegs[SDCDIV] = 0;
    m_pRegs[SDHSTS] = SDHSTS_ALL;
    m_pRegs[SDHCFG] = 0;
    m_pRegs[SDHBCT] = 0;
    m_pRegs[SDHBLC] = 0;
    dwEdm = m_pRegs[SDEDM];
    dwEdm &= ~(SDEDM_READ_THR(0x1F) | SDEDM_WRITE_THR(0x1F));
    dwEdm |= SDEDM_READ_THR(SDHOST_FIFO_THRESHOLD) | SDEDM_WRITE_THR(SDHOST_FIFO_THRESHOLD);
    m_pRegs[SDEDM] = dwEdm;
    Sleep(20);
    m_pRegs[SDVDD] = 1;
    Sleep(20);

    // The internal bus is 32 bits wide; "slow card" stops the controller
    // from changing the clock by itself.
    m_dwHcfg = (m_dwHcfg & SDHCFG_WIDE_EXT_BUS) | SDHCFG_WIDE_INT_BUS | SDHCFG_SLOW_CARD;
    m_pRegs[SDHCFG] = m_dwHcfg;
    m_pRegs[SDCDIV] = m_dwCdiv;
    if (m_dwClock != 0) {
        DWORD dwClock = m_dwClock;
        SetBus((m_dwHcfg & SDHCFG_WIDE_EXT_BUS) != 0, &dwClock);
    }
    if (m_dwRca != 0) {
        // The state machine starts in identification mode, where the next
        // transfer would fail; the card is already past that.
        m_pRegs[SDEDM] = m_pRegs[SDEDM] | SDEDM_FORCE_DATA_MODE;
    }
    return TRUE;
}

VOID
CSdHostHw::SetBus(BOOL f4Bit, DWORD *pdwClock)
{
    DWORD dwAsked = max(min(*pdwClock, m_config.dwMaxClock), SDHOST_MIN_CLOCK);
    DWORD dwActual = 0;
    DWORD dwCore = 0;

    if (f4Bit) {
        m_dwHcfg |= SDHCFG_WIDE_EXT_BUS;
    } else {
        m_dwHcfg &= ~SDHCFG_WIDE_EXT_BUS;
    }
    m_pRegs[SDHCFG] = m_dwHcfg;

    m_fFirmwareClock = FirmwareClock(dwAsked, &dwActual);
    if (m_fFirmwareClock) {
        m_dwCdiv = m_pRegs[SDCDIV];
    } else {
        // SD clock = core clock / (SDCDIV + 2)
        DWORD dwDiv;
        dwCore = FirmwareValue(TAG_GET_CLOCK_RATE, CLOCK_ID_CORE, 2);
        if (dwCore == 0) dwCore = 400000000;
        dwDiv = (dwCore + dwAsked - 1) / dwAsked;
        if (dwDiv < 2) dwDiv = 2;
        if (dwDiv - 2 > SDCDIV_MAX) dwDiv = SDCDIV_MAX + 2;
        m_dwCdiv = dwDiv - 2;
        m_pRegs[SDCDIV] = m_dwCdiv;
        dwActual = dwCore / dwDiv;
    }
    m_dwClock = dwAsked;
    m_pRegs[SDTOUT] = dwActual / 2;         // data timeout 0.5 s
    RETAILMSG(1, (L"SDHOST: %u bit, clock %u Hz for %u Hz (%s, core %u, SDCDIV 0x%x)\r\n",
        f4Bit ? 4 : 1, dwActual, dwAsked, m_fFirmwareClock ? L"firmware" : L"driver",
        dwCore, m_pRegs[SDCDIV]));
    *pdwClock = dwActual;
}

//------------------------------------------------------------------------------
// The card holds DAT0 (GPIO50) low while it is busy.
//
BOOL
CSdHostHw::WaitDat0(DWORD dwMs)
{
    DWORD us = Micros();
    DWORD dwTick;

    while (!IsDat0High()) {
        if (Micros() - us > SPIN_US) {
            dwTick = GetTickCount();
            while (!IsDat0High()) {
                if (GetTickCount() - dwTick > dwMs) return FALSE;
                Sleep(1);
            }
            return TRUE;
        }
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// TRUE once the state machine has finished the data phase. All words of the
// request are through the FIFO already. After an open-ended transfer the state
// machine waits for a further block (that counts as finished), and a card that
// is read goes on sending: words in the FIFO now belong to the block after the
// last one. Both cases need data mode forced before the CMD12.
//
BOOL
CSdHostHw::CheckState(PSD_BUS_REQUEST pRequest)
{
    DWORD dwEdm = m_pRegs[SDEDM];
    DWORD dwFsm = SDEDM_FSM(dwEdm);

    if (dwFsm == FSM_IDENTMODE || dwFsm == FSM_DATAMODE) {
        return TRUE;
    }
    if (dwFsm == (DWORD)(m_fRead ? FSM_READWAIT : FSM_WRITESTART1) ||
        (m_fRead && pRequest->NumBlocks > 1 && dwFsm == FSM_READDATA && SDEDM_FIFO(dwEdm) != 0)) {
        m_pRegs[SDEDM] = dwEdm | SDEDM_FORCE_DATA_MODE;
        if (m_fRead) DrainFifo();
        return TRUE;
    }
    return FALSE;
}

BOOL
CSdHostHw::WaitState(PSD_BUS_REQUEST pRequest)
{
    DWORD us = Micros();
    DWORD dwTick = GetTickCount();

    while (!CheckState(pRequest)) {
        if ((m_pRegs[SDHSTS] & SDHSTS_DATA_ERRORS) || GetTickCount() - dwTick > 1000) {
            return FALSE;
        }
        if (Micros() - us > SPIN_US) Sleep(1);
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// The card is busy after a command (R1b) or a written block. If it is ready
// within a few microseconds: TRUE. Otherwise the busy interrupt is switched on
// and Service() goes on with the request.
//
BOOL
CSdHostHw::IsReady(PSD_BUS_REQUEST pRequest)
{
    if (pRequest->TransferClass == SD_COMMAND) {
        return (m_pRegs[SDCMD] & SDCMD_NEW) == 0;
    }
    return (m_pRegs[SDHSTS] & SDHSTS_DATA_ERRORS) != 0 || CheckState(pRequest);
}

BOOL
CSdHostHw::WaitReady(PSD_BUS_REQUEST pRequest)
{
    m_usBusy = Micros();
    do {
        if (IsReady(pRequest)) return TRUE;
    } while (Micros() - m_usBusy < 20);
    m_phase = PHASE_BUSY;
    // The busy interrupt belongs to the command register; the end of a
    // written block raises the block interrupt.
    m_pRegs[SDHCFG] = m_dwHcfg |
        (pRequest->TransferClass == SD_COMMAND ? SDHCFG_BUSY_IRPT_EN : SDHCFG_BLOCK_IRPT_EN);
    return FALSE;
}

VOID
CSdHostHw::ForceDataMode()
{
    DWORD dwFsm;

    m_pRegs[SDEDM] = m_pRegs[SDEDM] | SDEDM_FORCE_DATA_MODE;
    DrainFifo();
    dwFsm = SDEDM_FSM(m_pRegs[SDEDM]);
    if (dwFsm != FSM_IDENTMODE && dwFsm != FSM_DATAMODE) {
        Reset();
    }
}

VOID
CSdHostHw::DrainFifo()
{
    DWORD n;

    for (n = 0; n < 1024 && SDEDM_FIFO(m_pRegs[SDEDM]) != 0; n++) {
        (void)m_pRegs[SDDATA];
    }
}

//------------------------------------------------------------------------------
// A command of our own, for the recovery: TRUE if the card answered.
//
BOOL
CSdHostHw::Command(DWORD dwCmd, DWORD dwArg, DWORD *pdwResponse)
{
    DWORD us = Micros();
    DWORD dwTick = GetTickCount();
    DWORD dw;

    m_pRegs[SDHSTS] = SDHSTS_ALL;
    m_pRegs[SDARG] = dwArg;
    m_pRegs[SDCMD] = dwCmd | SDCMD_NEW;
    while ((dw = m_pRegs[SDCMD]) & SDCMD_NEW) {
        if (GetTickCount() - dwTick > 1000) return FALSE;
        if (Micros() - us > SPIN_US) Sleep(1);
    }
    *pdwResponse = m_pRegs[SDRSP0];
    m_pRegs[SDHSTS] = SDHSTS_ALL;
    return (dw & SDCMD_FAIL) == 0;
}

//------------------------------------------------------------------------------
// After a failed transfer the card may still be sending or receiving, and then
// it accepts no other transfer: stop it (CMD12) until its status (CMD13) says
// that it is in transfer state again. One CMD12 is not always enough when a
// block was cut off. The busy flag keeps the clock running until the card is
// ready; without a clock it can never end its busy signal.
//
VOID
CSdHostHw::StopCard()
{
    DWORD us = Micros();
    DWORD dwResponse = 0;
    DWORD dwState = 0;
    DWORD dwTry;

    if (m_dwRca == 0) return;           // not selected yet
    for (dwTry = 0; dwTry < 10; dwTry++) {
        if (Command(SD_CMD_SEND_STATUS, m_dwRca, &dwResponse)) {
            dwState = CARD_STATE(dwResponse);
            if (dwState == CARD_STATE_TRAN) break;
            if (dwState == CARD_STATE_PRG) {
                Sleep(1);
                continue;
            }
        }
        if (!Command(SD_CMD_STOP_TRANSMISSION | SDCMD_BUSYWAIT, 0, &dwResponse) &&
            (m_pRegs[SDCMD] & SDCMD_NEW)) {
            Reset();
        }
        DrainFifo();
    }
    if (m_nErrorsLogged < MAX_ERRORS_LOGGED) {
        RETAILMSG(1, (L"SDHOST: card state %u after %u stops, %u us\r\n",
            dwState, dwTry, Micros() - us));
    }
}

//------------------------------------------------------------------------------
// Turns the controller's error bits into a status, logs the first ones, and
// brings the state machine and the card back into data mode.
//
SD_API_STATUS
CSdHostHw::HostError(PSD_BUS_REQUEST pRequest, DWORD dwStatus, LPCWSTR pszWhere)
{
    DWORD dwEdm = m_pRegs[SDEDM];
    SD_API_STATUS status;

    if (dwStatus & SDHSTS_CMD_TIMEOUT) {
        status = SD_API_STATUS_RESPONSE_TIMEOUT;
    } else if (dwStatus & (SDHSTS_CRC7_ERROR | SDHSTS_CRC16_ERROR)) {
        status = SD_API_STATUS_CRC_ERROR;
    } else {
        status = SD_API_STATUS_DATA_TIMEOUT;
    }
    // Commands a card does not know time out: normal until it is selected
    if ((status != SD_API_STATUS_RESPONSE_TIMEOUT || pRequest->TransferClass != SD_COMMAND ||
         m_dwRca != 0) &&
        m_nErrorsLogged < MAX_ERRORS_LOGGED) {
        m_nErrorsLogged++;
        RETAILMSG(1, (L"SDHOST: CMD%u arg 0x%08x, %u x %u: %s, SDHSTS 0x%x SDEDM 0x%x SDHBLC %u DMA 0x%x\r\n",
            pRequest->CommandCode, pRequest->CommandArgument, pRequest->NumBlocks,
            pRequest->BlockSize, pszWhere, dwStatus, dwEdm, m_pRegs[SDHBLC],
            m_pDma ? m_pDma[DMA_OFF_CS / 4] : 0));
    }
    StopDma();
    m_pRegs[SDHSTS] = SDHSTS_ALL;
    // Forcing data mode is quick, but it can leave a FIFO error behind that
    // fails every further transfer: then, and if the retry fails, reset.
    if (pRequest->TransferClass != SD_COMMAND &&
        (m_fLastFailed || (dwStatus & SDHSTS_FIFO_ERROR))) {
        Reset();
    } else if ((SDEDM_FSM(dwEdm) != FSM_IDENTMODE && SDEDM_FSM(dwEdm) != FSM_DATAMODE) ||
        SDEDM_FIFO(dwEdm) != 0) {
        ForceDataMode();
    }
    if (pRequest->TransferClass != SD_COMMAND) {
        m_fLastFailed = TRUE;
        StopCard();
    }
    return status;
}

//------------------------------------------------------------------------------
SD_API_STATUS
CSdHostHw::IssueCommand(PSD_BUS_REQUEST pRequest, DWORD dwFlags)
{
    DWORD us = Micros();

    while (m_pRegs[SDCMD] & SDCMD_NEW) {
        if (Micros() - us > 10000) {
            return HostError(pRequest, SDHSTS_CMD_TIMEOUT, L"previous command stuck");
        }
    }
    m_pRegs[SDHSTS] = SDHSTS_ALL;
    m_pRegs[SDARG] = pRequest->CommandArgument;
    m_pRegs[SDCMD] = (pRequest->CommandCode & 0x3F) | dwFlags | SDCMD_NEW;
    return SD_API_STATUS_SUCCESS;
}

SD_API_STATUS
CSdHostHw::FinishCommand(PSD_BUS_REQUEST pRequest)
{
    DWORD us = Micros();
    DWORD dwCmd, dwStatus, i;
    BYTE *pbResponse = pRequest->CommandResponse.ResponseBuffer;
    DWORD adw[4];

    while ((dwCmd = m_pRegs[SDCMD]) & SDCMD_NEW) {
        if (Micros() - us > 100000) {
            return HostError(pRequest, SDHSTS_CMD_TIMEOUT, L"command does not end");
        }
    }
    if (dwCmd & SDCMD_FAIL) {
        dwStatus = m_pRegs[SDHSTS];
        // R3 and R4 have no CRC
        if (!((pRequest->CommandResponse.ResponseType == ResponseR3 ||
               pRequest->CommandResponse.ResponseType == ResponseR4) &&
              (dwStatus & SDHSTS_ERRORS) == SDHSTS_CRC7_ERROR)) {
            return HostError(pRequest, dwStatus, L"command failed");
        }
        m_pRegs[SDHSTS] = SDHSTS_CRC7_ERROR;
    }

    // Byte 0 of the buffer is the CRC. A long response comes with it, a
    // short one without.
    if (pRequest->CommandResponse.ResponseType == ResponseR2) {
        for (i = 0; i < 4; i++) adw[i] = m_pRegs[SDRSP0 + i];
        memcpy(pbResponse, adw, 16);
    } else if (pRequest->CommandResponse.ResponseType != NoResponse) {
        adw[0] = m_pRegs[SDRSP0];
        memcpy(pbResponse + 1, adw, 4);
    }
    return SD_API_STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
SD_API_STATUS
CSdHostHw::Start(PSD_BUS_REQUEST pRequest)
{
    DWORD dwFlags = 0;
    SD_API_STATUS status;
    BOOL fData = (pRequest->TransferClass != SD_COMMAND);

    m_dwStartTick = GetTickCount();
    m_usStart = Micros();
    if (pRequest->CommandResponse.ResponseType == NoResponse) {
        dwFlags |= SDCMD_NO_RESPONSE;
    } else if (pRequest->CommandResponse.ResponseType == ResponseR2) {
        dwFlags |= SDCMD_LONG_RESPONSE;
    }

    if (!fData) {
        // FreeBSD: CMD7 with the busy flag never ends. Its busy phase, if
        // any, is waited for on DAT0 instead.
        BOOL fR1b = (pRequest->CommandResponse.ResponseType == ResponseR1b);
        BOOL fBusyIrq = fR1b && pRequest->CommandCode != SD_CMD_SELECT_DESELECT_CARD;

        if (fBusyIrq) {
            dwFlags |= SDCMD_BUSYWAIT;
        }
        status = IssueCommand(pRequest, dwFlags);
        if (!SD_API_SUCCESS(status)) return status;
        if (fBusyIrq && !WaitReady(pRequest)) {
            return SD_API_STATUS_PENDING;
        }
        status = FinishCommand(pRequest);
        if (!SD_API_SUCCESS(status)) return status;
        if (pRequest->CommandCode == SD_CMD_STOP_TRANSMISSION) {
            DrainFifo();
        }
        if (pRequest->CommandCode == SD_CMD_SELECT_DESELECT_CARD) {
            m_dwRca = pRequest->CommandArgument & 0xFFFF0000;
        }
        if (fR1b && !fBusyIrq && !WaitDat0(1000)) {
            return HostError(pRequest, SDHSTS_DATA_TIMEOUT, L"card stays busy");
        }
        return SD_API_STATUS_SUCCESS;
    }

    if (pRequest->NumBlocks == 0 || pRequest->NumBlocks > SDHOST_MAX_BLOCKS ||
        pRequest->BlockSize == 0 || pRequest->BlockSize > SDHOST_BLOCK_SIZE ||
        (pRequest->BlockSize & 3) != 0 || pRequest->pBlockBuffer == NULL) {
        return SD_API_STATUS_INVALID_PARAMETER;
    }
    m_fRead = (pRequest->TransferClass == SD_READ);
    m_cbData = pRequest->NumBlocks * pRequest->BlockSize;
    dwFlags |= m_fRead ? SDCMD_READ : SDCMD_WRITE;
    m_pRegs[SDHBCT] = pRequest->BlockSize;
    m_pRegs[SDHBLC] = pRequest->NumBlocks;

    if (m_fDma && m_cbData >= SDHOST_DMA_MIN_BYTES && PrepareDma(pRequest)) {
        status = IssueCommand(pRequest, dwFlags);
        if (SD_API_SUCCESS(status)) {
            StartDma();
            status = FinishCommand(pRequest);
        }
        if (!SD_API_SUCCESS(status)) {
            StopDma();
            ReleaseBuffer();
            return status;
        }
        m_phase = PHASE_DATA;
        return SD_API_STATUS_PENDING;
    }

    m_stats.nPio++;
    status = IssueCommand(pRequest, dwFlags);
    if (SD_API_SUCCESS(status)) status = FinishCommand(pRequest);
    if (SD_API_SUCCESS(status)) status = TransferPio(pRequest);
    return status;
}

//------------------------------------------------------------------------------
SD_API_STATUS
CSdHostHw::TransferPio(PSD_BUS_REQUEST pRequest)
{
    UNALIGNED DWORD *pdw = (UNALIGNED DWORD *)pRequest->pBlockBuffer;
    DWORD nWords = m_cbData / 4;
    DWORD n, dwTick = GetTickCount();
    SD_API_STATUS status = SD_API_STATUS_SUCCESS;

    __try {
        while (nWords != 0) {
            n = SDEDM_FIFO(m_pRegs[SDEDM]);
            if (!m_fRead) n = (n < SDHOST_FIFO_WORDS) ? SDHOST_FIFO_WORDS - n : 0;
            if (n > nWords) n = nWords;
            if (n == 0) {
                DWORD dwStatus = m_pRegs[SDHSTS];
                if ((dwStatus & SDHSTS_DATA_ERRORS) || GetTickCount() - dwTick > 2000) {
                    status = HostError(pRequest, dwStatus, L"CPU transfer");
                    break;
                }
                continue;
            }
            nWords -= n;
            if (m_fRead) {
                while (n--) *pdw++ = m_pRegs[SDDATA];
            } else {
                while (n--) m_pRegs[SDDATA] = *pdw++;
            }
        }
    } __except (SDProcessException(GetExceptionInformation())) {
        Reset();
        status = SD_API_STATUS_ACCESS_VIOLATION;
    }
    if (!SD_API_SUCCESS(status)) return status;
    return FinishData(pRequest);
}

//------------------------------------------------------------------------------
// Every word is in or out of the FIFO: wait for the CRC and the card.
//
SD_API_STATUS
CSdHostHw::FinishData(PSD_BUS_REQUEST pRequest)
{
    DWORD dwStatus;

    if (!WaitState(pRequest)) {
        return HostError(pRequest, m_pRegs[SDHSTS], L"data phase does not end");
    }
    dwStatus = m_pRegs[SDHSTS];
    if (dwStatus & SDHSTS_DATA_ERRORS) {
        return HostError(pRequest, dwStatus, L"data error");
    }
    m_fLastFailed = FALSE;
    return SD_API_STATUS_SUCCESS;
}

//------------------------------------------------------------------------------
// Builds the control blocks. The DMA uses the caller's pages. The bus driver's
// clients pass heap buffers, so the first and the last cache line of a read may
// hold other data too: those parts are read into an uncached scratch area and
// copied. Buffers that are not DWORD aligned or cannot be locked go through
// the bounce buffer.
//
BOOL
CSdHostHw::PrepareDma(PSD_BUS_REQUEST pRequest)
{
    DWORD adwPfn[SDHOST_MAX_PAGES];
    BYTE *pb = pRequest->pBlockBuffer;
    DWORD cbDma = m_fRead ? m_cbData - SDHOST_TAIL_BYTES : m_cbData;
    DWORD dwScratch = m_dwCbBus + SDHOST_SCRATCH_OFFSET;
    DWORD dwShift = UserKInfo[KINX_PFN_SHIFT];
    DWORD dwTi, dwBus, dwPage, dwEnd, cb, cbDone, i;

    m_pbLocked = NULL;
    m_fBounced = FALSE;
    if (((DWORD)pb & 3) == 0 &&
        LockPages(pb, m_cbData, adwPfn, m_fRead ? LOCKFLAG_WRITE : LOCKFLAG_READ)) {
        m_pbLocked = pb;
        m_pbData = pb;
    } else {
        m_fBounced = TRUE;
        m_stats.nBounced++;
        m_pbData = m_pBounce;
        if (!m_fRead) {
            __try {
                memcpy(m_pBounce, pb, m_cbData);
            } __except (SDProcessException(GetExceptionInformation())) {
                return FALSE;           // the CPU path reports it
            }
        }
    }

    if (m_fRead) {
        m_cbHead = (0 - (DWORD)m_pbData) & (RASPI_CACHE_LINE_SIZE - 1);
        m_cbMiddle = (m_cbData - m_cbHead) & ~(RASPI_CACHE_LINE_SIZE - 1);
        CacheRangeFlush(m_pbData + m_cbHead, m_cbMiddle, CACHE_SYNC_DISCARD);
    } else {
        m_cbHead = 0;
        m_cbMiddle = m_cbData;
        CacheRangeFlush(m_pbData, m_cbData, CACHE_SYNC_WRITEBACK);
    }

    dwTi = DMA_TI_PERMAP(DMA_DREQ_SDHOST) | DMA_TI_WAIT_RESP | ((m_config.dwDmaBurst & 0xF) << 12);
    dwTi |= m_fRead ? (DMA_TI_SRC_DREQ | DMA_TI_DEST_INC) : (DMA_TI_DEST_DREQ | DMA_TI_SRC_INC);

    dwEnd = m_cbHead + m_cbMiddle;
    i = 0;
    for (cbDone = 0; cbDone < cbDma; cbDone += cb, i++) {
        if (cbDone < m_cbHead) {
            dwBus = dwScratch;
            cb = m_cbHead;
        } else if (cbDone >= dwEnd) {
            dwBus = dwScratch + RASPI_CACHE_LINE_SIZE;
            cb = cbDma - cbDone;
        } else if (m_fBounced) {
            dwBus = m_dwBouncePhys + cbDone + RASPI_DMA_BUS_OFFSET;
            cb = min(min(cbDma, dwEnd) - cbDone, SDHOST_DMA_MAX_BLOCK);
        } else {
            DWORD dwOffset = ((DWORD)pb & (PAGE_SIZE - 1)) + cbDone;
            DWORD cbMax = min(min(cbDma, dwEnd) - cbDone, SDHOST_DMA_MAX_BLOCK);

            dwPage = dwOffset / PAGE_SIZE;
            dwOffset &= PAGE_SIZE - 1;
            dwBus = (adwPfn[dwPage] << dwShift) + dwOffset;
            cb = PAGE_SIZE - dwOffset;
            // Join pages that follow each other
            while (cb < cbMax && (adwPfn[dwPage + 1] << dwShift) == dwBus + cb) {
                cb += PAGE_SIZE;
                dwPage++;
            }
            cb = min(cb, cbMax);
            dwBus += RASPI_DMA_BUS_OFFSET;
        }
        m_pCb[i].ti = dwTi;
        m_pCb[i].src = m_fRead ? SDHOST_BUS_DATA : dwBus;
        m_pCb[i].dst = m_fRead ? dwBus : SDHOST_BUS_DATA;
        m_pCb[i].len = cb;
        m_pCb[i].stride = 0;
        m_pCb[i].next = m_dwCbBus + (i + 1) * sizeof(SDHOST_DMA_CB);
    }
    m_pCb[i - 1].ti |= DMA_TI_INTEN;
    m_pCb[i - 1].next = 0;
    // Barrier: the control blocks must be in memory before the DMA starts
    CacheRangeFlush(m_pBounce, RASPI_CACHE_LINE_SIZE, CACHE_SYNC_WRITEBACK);
    return TRUE;
}

VOID
CSdHostHw::StartDma()
{
    m_pDma[DMA_OFF_CONBLK_AD / 4] = m_dwCbBus;
    m_pDma[DMA_OFF_CS / 4] = DMA_CS_WAIT_FOR_OUTSTANDING_WRITES | DMA_CS_PRIORITY(8) |
        DMA_CS_PANIC_PRIORITY(8) | DMA_CS_INT | DMA_CS_END | DMA_CS_ACTIVE;
}

VOID
CSdHostHw::StopDma()
{
    if (m_pDma != NULL && (m_pDma[DMA_OFF_CS / 4] & DMA_CS_ACTIVE)) {
        m_pDma[DMA_OFF_CS / 4] = DMA_CS_ABORT;
        m_pDma[DMA_OFF_CS / 4] = DMA_CS_RESET;
    }
    if (m_pDma != NULL) {
        m_pDma[DMA_OFF_CS / 4] = DMA_CS_INT | DMA_CS_END;
    }
}

VOID
CSdHostHw::ReleaseBuffer()
{
    if (m_pbLocked != NULL) {
        UnlockPages(m_pbLocked, m_cbData);
        m_pbLocked = NULL;
    }
}

VOID
CSdHostHw::ClearInterrupts()
{
    // The interrupt comes from the last control block, so the channel has
    // stopped and writing CS does not disturb a transfer.
    if (m_pDma != NULL && (m_pDma[DMA_OFF_CS / 4] & DMA_CS_INT)) {
        m_pDma[DMA_OFF_CS / 4] = DMA_CS_INT | DMA_CS_END;
    }
    m_pRegs[SDHSTS] = SDHSTS_BUSY_IRPT | SDHSTS_BLOCK_IRPT;
}

VOID
CSdHostHw::Abort()
{
    StopDma();
    ReleaseBuffer();
    m_phase = PHASE_IDLE;
    Reset();
}

//------------------------------------------------------------------------------
SD_API_STATUS
CSdHostHw::Service(PSD_BUS_REQUEST pRequest, BOOL fTimeout)
{
    DWORD dwStatus = m_pRegs[SDHSTS];
    BOOL fLate = (GetTickCount() - m_dwStartTick > SDHOST_REQUEST_MS);
    SD_API_STATUS status;
    DWORD us, dwCs, i, dwTick;

    if (m_phase == PHASE_BUSY) {
        if (!IsReady(pRequest) && !fLate) {
            return SD_API_STATUS_PENDING;
        }
        m_pRegs[SDHCFG] = m_dwHcfg;
        m_phase = PHASE_IDLE;
        if (!IsReady(pRequest)) {
            return HostError(pRequest, SDHSTS_DATA_TIMEOUT, L"card stays busy");
        }
        us = Micros() - m_usBusy;
        m_stats.nBusy++;
        m_stats.usBusy += us;
        if (us > m_stats.usBusyMax) m_stats.usBusyMax = us;
        if (fTimeout) m_stats.nTimeouts++;
        if (pRequest->TransferClass != SD_COMMAND) {
            return FinishData(pRequest);
        }
        status = FinishCommand(pRequest);
        if (pRequest->CommandCode == SD_CMD_STOP_TRANSMISSION) {
            DrainFifo();
        }
        return status;
    }
    if (m_phase != PHASE_DATA) {
        return SD_API_STATUS_PENDING;
    }

    dwCs = m_pDma[DMA_OFF_CS / 4];
    if ((dwCs & DMA_CS_ACTIVE) && !(dwCs & DMA_CS_ERROR) &&
        !(dwStatus & SDHSTS_DATA_ERRORS) && !fLate) {
        return SD_API_STATUS_PENDING;
    }
    m_phase = PHASE_IDLE;
    if ((dwCs & (DMA_CS_ACTIVE | DMA_CS_ERROR)) || (dwStatus & SDHSTS_DATA_ERRORS)) {
        status = HostError(pRequest, dwStatus, L"DMA transfer");
        ReleaseBuffer();
        return status;
    }
    if (fTimeout) m_stats.nTimeouts++;
    us = Micros() - m_usStart;
    m_pDma[DMA_OFF_CS / 4] = DMA_CS_INT | DMA_CS_END;

    status = SD_API_STATUS_SUCCESS;
    if (m_fRead) {
        DWORD adwTail[SDHOST_TAIL_WORDS];

        m_stats.nReads++;
        m_stats.usReadDma += us;
        dwTick = GetTickCount();
        for (i = 0; i < SDHOST_TAIL_WORDS; i++) {
            while (SDEDM_FIFO(m_pRegs[SDEDM]) == 0) {
                if ((m_pRegs[SDHSTS] & SDHSTS_DATA_ERRORS) || GetTickCount() - dwTick > 1000) {
                    status = HostError(pRequest, m_pRegs[SDHSTS], L"end of the data");
                    ReleaseBuffer();
                    return status;
                }
            }
            adwTail[i] = m_pRegs[SDDATA];
        }
        status = FinishData(pRequest);
        // Lines the CPU fetched meanwhile are old
        CacheRangeFlush(m_pbData + m_cbHead, m_cbMiddle, CACHE_SYNC_DISCARD);
        __try {
            BYTE *pbScratch = (BYTE *)m_pCb + SDHOST_SCRATCH_OFFSET;
            DWORD dwEnd = m_cbHead + m_cbMiddle;

            if (m_cbHead != 0) {
                memcpy(m_pbData, pbScratch, m_cbHead);
            }
            if (dwEnd < m_cbData - SDHOST_TAIL_BYTES) {
                memcpy(m_pbData + dwEnd, pbScratch + RASPI_CACHE_LINE_SIZE,
                    m_cbData - SDHOST_TAIL_BYTES - dwEnd);
            }
            memcpy(m_pbData + m_cbData - SDHOST_TAIL_BYTES, adwTail, SDHOST_TAIL_BYTES);
            if (m_fBounced && SD_API_SUCCESS(status)) {
                memcpy(pRequest->pBlockBuffer, m_pBounce, m_cbData);
            }
        } __except (SDProcessException(GetExceptionInformation())) {
            status = SD_API_STATUS_ACCESS_VIOLATION;
        }
    } else {
        m_stats.nWrites++;
        m_stats.usWriteDma += us;
        ReleaseBuffer();
        if (!WaitReady(pRequest)) {
            return SD_API_STATUS_PENDING;
        }
        status = FinishData(pRequest);
    }
    ReleaseBuffer();
    if (m_config.dwVerbose != 0 && (m_stats.nReads + m_stats.nWrites) >= m_config.dwVerbose) {
        LogStats();
    }
    return status;
}

VOID
CSdHostHw::LogStats()
{
    RETAILMSG(1, (L"SDHOST: %u reads (avg %u us), %u writes (avg %u us), %u busy waits (avg %u max %u us), %u CPU, %u bounced, %u timeouts\r\n",
        m_stats.nReads, m_stats.nReads ? m_stats.usReadDma / m_stats.nReads : 0,
        m_stats.nWrites, m_stats.nWrites ? m_stats.usWriteDma / m_stats.nWrites : 0,
        m_stats.nBusy, m_stats.nBusy ? m_stats.usBusy / m_stats.nBusy : 0, m_stats.usBusyMax,
        m_stats.nPio, m_stats.nBounced, m_stats.nTimeouts));
    memset(&m_stats, 0, sizeof(m_stats));
}
