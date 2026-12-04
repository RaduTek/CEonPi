//
// vchiq_ce.h - interface between the vchiq.dll stream driver (vchiqdrv.c)
// and the CE platform layer of the VCHIQ core (vchiq_ce.c). CEonPi.
//
#ifndef VCHIQ_CE_H
#define VCHIQ_CE_H

#include <windows.h>
#include <image_cfg.h>          // RASPI_DMA_BUS_OFFSET (per BSP)

#ifdef __cplusplus
extern "C" {
#endif

// ARM doorbell registers (Linux DT bcm2835-rpi.dtsi: mailbox@7e00b840).
// BELL0 (+0x00): the VideoCore rings it for the ARM; reading it returns the
// status (bit 2 = rung) and clears it. BELL2 (+0x08): writing it rings the
// VideoCore. The ARM sees doorbell 0 as basic IRQ 2 (SYSINTR_VCHIQ).
#define VCHIQ_DOORBELL_OFFSET       0x0000B840
#define VCHIQ_BELL0                 0x00
#define VCHIQ_BELL2                 0x08
#define VCHIQ_BELL0_RUNG            0x00000004

// VideoCore bus address of ARM RAM for VCHIQ: the BSP's DMA offset from
// image_cfg.h (Pi 1: 0x40000000, FreeBSD bcm2835_vcbus.h
// BCM2835_VCBUS_SDRAM_CACHED; Linux mainline Pi 1 dma-ranges), the same
// offset our USB DMA uses.
#define VCHIQ_DEFAULT_BUS_OFFSET    RASPI_DMA_BUS_OFFSET

// Firmware property tag: hand the slot memory to the VideoCore (Linux
// RPI_FIRMWARE_VCHIQ_INIT). Value: bus address in, 0 out on success.
#define VCHIQ_PROPTAG_VCHIQ_INIT    0x00048010

typedef struct {
    DWORD dwSysIntr;            // SYSINTR_VCHIQ
    DWORD dwBusOffset;          // ARM physical -> VideoCore bus
    int   nIstPriority;         // CE priority (0..255) of the doorbell IST
    int   nThreadPriority;      // the core's slot handler / recycle / sync threads
    int   nLogLevel;            // VCHIQ_LOG_* (3 error, 4 warning, 6 info, 7 trace)
    DWORD dwRemoteTimeoutMs;    // wait for the VideoCore to initialise its side
} VCHIQ_CE_CONFIG;

// Allocates the slots, starts the core, hands the slots to the firmware and
// waits for the VideoCore to initialise its side. On failure the driver must
// stay loaded if *pfThreadsStarted is TRUE (the core's threads run in it).
BOOL VchiqCePlatformInit(const VCHIQ_CE_CONFIG *pCfg, BOOL *pfThreadsStarted);

// Connects a first VCHIQ instance (CONNECT exchange with the VideoCore). May
// block until the VideoCore answers, so the driver calls it on a thread.
BOOL VchiqCeConnect(void);

// Statistics for log lines
DWORD VchiqCeDoorbellCount(void);
int   VchiqCeRemoteVersion(void);

// The driver's own VCHIQ instance (after VchiqCeConnect succeeded)
struct vchiq_instance_struct *VchiqCeInstance(void);

#ifdef __cplusplus
}
#endif

#endif
