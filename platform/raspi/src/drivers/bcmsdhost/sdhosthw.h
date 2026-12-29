//
// sdhosthw.h - Broadcom SDHOST controller and its DMA channel, CEonPi
//
// Registers, constants and the hardware class of bcmsdhost.dll. There is no
// datasheet for this controller. Register and bit names follow FreeBSD's
// bcm2835_sdhost.c (BSD licence), used as documentation; see docs\sdhost.md
// for what was verified on hardware.
//
#ifndef _SDHOSTHW_H_
#define _SDHOSTHW_H_

#include <windows.h>
#include <SDCardDDK.h>
#include <SDHCD.h>
#include <ceddk.h>
#include <nkintr.h>
#include <pkfuncs.h>
#include <kernsdk.h>
#include <image_cfg.h>
#include <bsp_cfg.h>
#include <BCM2835.h>

// Register window, and the FIFO's VideoCore bus address (for the DMA)
#define SDHOST_BASEOFF          0x00202000
#define SDHOST_SIZE             0x100
#define SDHOST_BUS_DATA         0x7E202040

// Register indexes (DWORDs)
#define SDCMD                   (0x00 / 4)
#define SDARG                   (0x04 / 4)
#define SDTOUT                  (0x08 / 4)
#define SDCDIV                  (0x0C / 4)
#define SDRSP0                  (0x10 / 4)
#define SDHSTS                  (0x20 / 4)
#define SDVDD                   (0x30 / 4)
#define SDEDM                   (0x34 / 4)
#define SDHCFG                  (0x38 / 4)
#define SDHBCT                  (0x3C / 4)
#define SDDATA                  (0x40 / 4)
#define SDHBLC                  (0x50 / 4)

// SDCMD
#define SDCMD_NEW               0x8000
#define SDCMD_FAIL              0x4000
#define SDCMD_BUSYWAIT          0x0800
#define SDCMD_NO_RESPONSE       0x0400
#define SDCMD_LONG_RESPONSE     0x0200
#define SDCMD_WRITE             0x0080
#define SDCMD_READ              0x0040

// SDHSTS
#define SDHSTS_FIFO_ERROR       0x0008
#define SDHSTS_CRC7_ERROR       0x0010
#define SDHSTS_CRC16_ERROR      0x0020
#define SDHSTS_CMD_TIMEOUT      0x0040
#define SDHSTS_DATA_TIMEOUT     0x0080
#define SDHSTS_BLOCK_IRPT       0x0200
#define SDHSTS_BUSY_IRPT        0x0400
#define SDHSTS_DATA_ERRORS      (SDHSTS_FIFO_ERROR | SDHSTS_CRC16_ERROR | SDHSTS_DATA_TIMEOUT)
#define SDHSTS_ERRORS           (SDHSTS_DATA_ERRORS | SDHSTS_CRC7_ERROR | SDHSTS_CMD_TIMEOUT)
#define SDHSTS_ALL              0x07F8

// SDHCFG
#define SDHCFG_BUSY_IRPT_EN     0x0400
#define SDHCFG_BLOCK_IRPT_EN    0x0100
#define SDHCFG_SLOW_CARD        0x0008
#define SDHCFG_WIDE_EXT_BUS     0x0004
#define SDHCFG_WIDE_INT_BUS     0x0002

// SDEDM: state machine (bits 0-3), words in the FIFO (4-8), thresholds
#define SDEDM_FSM(v)            ((v) & 0xF)
#define SDEDM_FIFO(v)           (((v) >> 4) & 0x1F)
#define SDEDM_WRITE_THR(n)      ((n) << 9)
#define SDEDM_READ_THR(n)       ((n) << 14)
#define SDEDM_FORCE_DATA_MODE   (1 << 19)
#define FSM_IDENTMODE           0x0
#define FSM_DATAMODE            0x1
#define FSM_READDATA            0x2
#define FSM_READWAIT            0x4
#define FSM_WRITESTART1         0xA

// Card state in an R1 response
#define CARD_STATE(r)           (((r) >> 9) & 0xF)
#define CARD_STATE_TRAN         4
#define CARD_STATE_PRG          7

#define SDHOST_FIFO_WORDS       16
#define SDHOST_FIFO_THRESHOLD   4
#define SDCDIV_MAX              0x7FF

// The DMA leaves the last words of a read in the FIFO: below the read
// threshold the controller does not raise its DREQ, so the CPU takes them.
#define SDHOST_TAIL_WORDS       (SDHOST_FIFO_THRESHOLD - 1)
#define SDHOST_TAIL_BYTES       (SDHOST_TAIL_WORDS * 4)

// DMA
#define DMA_DREQ_SDHOST         13
#define SDHOST_DMA_MAX_BLOCK    0x8000      // a lite channel moves < 64 KB
#define SDHOST_BLOCK_SIZE       512
#define SDHOST_MAX_BLOCKS       256         // per request (128 KB)
#define SDHOST_MAX_BYTES        (SDHOST_MAX_BLOCKS * SDHOST_BLOCK_SIZE)
#define SDHOST_MAX_PAGES        (SDHOST_MAX_BYTES / 0x1000 + 1)
#define SDHOST_DMA_MIN_BYTES    512         // shorter transfers use the CPU

// Partial cache lines at both ends of a read go through this part of the
// (uncached) control block page
#define SDHOST_SCRATCH_OFFSET   0xC00

#define SDHOST_REQUEST_MS       5000        // a request may take this long
#define SDHOST_MAX_CLOCK        50000000
// With the largest divider (0x7FF, 195 kHz; the result of the 100 kHz that the
// bus driver asks for) cards miss 1 to 12 % of the commands. 200 kHz and up
// are fine; identification allows 400 kHz at most.
#define SDHOST_MIN_CLOCK        300000
#define SDHOST_DEFAULT_CLOCK    25000000

typedef struct {
    DWORD ti;
    DWORD src;
    DWORD dst;
    DWORD len;
    DWORD stride;
    DWORD next;
    DWORD reserved[2];
} SDHOST_DMA_CB;

// Settings from the device's registry key
typedef struct {
    BOOL fDisableDma;
    BOOL fDisableHighSpeed;
    DWORD dwMaxClock;
    DWORD dwDmaBurst;
    DWORD dwVerbose;
} SDHOST_CONFIG;

typedef struct {
    DWORD nReads, nWrites, nPio, nBounced;
    DWORD usReadDma, usWriteDma;            // command to DMA interrupt
    DWORD nBusy, usBusy, usBusyMax;         // waits for a busy card
    DWORD nTimeouts;                        // requests that no interrupt ended
} SDHOST_STATS;

class CSdHostHw {
public:
    CSdHostHw();
    ~CSdHostHw();

    BOOL Init(const SDHOST_CONFIG &config);
    BOOL Reset();
    VOID SetBus(BOOL f4Bit, DWORD *pdwClock);

    // Starts a request. SD_API_STATUS_PENDING: Service() finishes it.
    SD_API_STATUS Start(PSD_BUS_REQUEST pRequest);
    // Called on an interrupt and on every timeout of the interrupt thread.
    SD_API_STATUS Service(PSD_BUS_REQUEST pRequest, BOOL fTimeout);
    VOID Abort();
    VOID ClearInterrupts();

private:
    BOOL InitDma();
    VOID RoutePins();
    DWORD Micros() { return m_pTimer[1]; }
    BOOL IsDat0High() { return (m_pGpio[0x38 / 4] & (1 << (50 - 32))) != 0; }
    BOOL WaitDat0(DWORD dwMs);
    BOOL CheckState(PSD_BUS_REQUEST pRequest);
    BOOL WaitState(PSD_BUS_REQUEST pRequest);
    BOOL WaitReady(PSD_BUS_REQUEST pRequest);
    BOOL IsReady(PSD_BUS_REQUEST pRequest);
    VOID ForceDataMode();
    VOID DrainFifo();
    BOOL Command(DWORD dwCmd, DWORD dwArg, DWORD *pdwResponse);
    VOID StopCard();
    SD_API_STATUS IssueCommand(PSD_BUS_REQUEST pRequest, DWORD dwFlags);
    SD_API_STATUS FinishCommand(PSD_BUS_REQUEST pRequest);
    SD_API_STATUS HostError(PSD_BUS_REQUEST pRequest, DWORD dwStatus, LPCWSTR pszWhere);
    SD_API_STATUS TransferPio(PSD_BUS_REQUEST pRequest);
    SD_API_STATUS FinishData(PSD_BUS_REQUEST pRequest);
    BOOL PrepareDma(PSD_BUS_REQUEST pRequest);
    VOID StartDma();
    VOID StopDma();
    VOID ReleaseBuffer();
    BOOL FirmwareClock(DWORD dwHz, DWORD *pdwHz);
    DWORD FirmwareValue(DWORD dwTag, DWORD dwValue0, DWORD nValues);
    VOID LogStats();

    volatile DWORD *m_pRegs;
    volatile DWORD *m_pGpio;
    volatile DWORD *m_pTimer;
    volatile DWORD *m_pDmaRegs;
    volatile DWORD *m_pDma;                 // our channel

    SDHOST_CONFIG m_config;
    SDHOST_STATS m_stats;
    BOOL m_fDma;
    DWORD m_dwHcfg;
    DWORD m_dwCdiv;
    DWORD m_dwClock;
    BOOL m_fFirmwareClock;
    DWORD m_nErrorsLogged;

    // Control blocks (uncached) and the bounce buffer
    SDHOST_DMA_CB *m_pCb;
    DWORD m_dwCbBus;
    BYTE *m_pBounce;
    DWORD m_dwBouncePhys;

    // The request in progress
    enum { PHASE_IDLE, PHASE_DATA, PHASE_BUSY } m_phase;
    DWORD m_cbHead;                         // read: bytes before the first full line
    DWORD m_cbMiddle;                       // read: whole cache lines
    DWORD m_usBusy;
    BOOL m_fLastFailed;                     // the last data transfer
    DWORD m_dwRca;                          // card address (bits 16-31), from CMD7
    BOOL m_fRead;
    BOOL m_fBounced;
    BYTE *m_pbLocked;                       // caller's pages locked for DMA
    BYTE *m_pbData;                         // what the DMA reads or writes
    DWORD m_cbData;
    DWORD m_dwStartTick;
    DWORD m_usStart;
};

#endif // _SDHOSTHW_H_
