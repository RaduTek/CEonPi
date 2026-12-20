//
// CEonPi BSP: multi-core support (BCM2836/2837, raspi2 only).
//
// The CE 7 kernel runs on several cores when the OAL sets fMPEnable and the
// MP hooks (oemglobal.h). The switch is fOalMpEnable below, a FIXUPVAR that
// raspi2 files\config.bib sets to 1 with the catalog item "Multi-core (4
// CPUs)" (BSP_SMP); makeimg patches it, so no OAL rebuild is needed to turn
// it on or off. The BCM2835 (raspi1) has one core and no ARM local block:
// there OALMpInit does nothing. The pattern follows the NE1TB BSP
// (platform\NE1TB\src\oal\oallib\mpcore.c).
//
// Starting a core (raspi2 startup.s RaspiSecondaryStart): the firmware stub
// parks cores 1-3 polling their mailbox 3 (armlocal.h); writing a physical
// entry address there and SEV starts the core at that address with the MMU
// off. It must copy core 0's MMU setup, but ARMv7 does not allow switching
// the MMU on from code whose virtual address differs from its physical one,
// so for that step TTBR0 points to a temporary table (TTBCR.N = 1: 8 KB,
// covering 0-2 GB) with one section that maps the megabyte holding the entry
// code at its physical address. TTBR1 is the kernel's table (2-4 GB), so the
// core can jump to the code's kernel address, switch TTBR0 back and enter
// the kernel at NKMpStart.
//
// Running (OEMStartAllCPUs reports more than one CPU):
// - IPIs: bit 0 of the target core's mailbox 0 (OEMSendIPI); every core
//   enables its mailbox 0 and 1 interrupts. OALMpInterrupt (called first by
//   OEMInterruptHandler) returns SYSINTR_IPI for mailbox 0 and SYSINTR_NOP
//   for mailbox 1 (wake from the simulated power-off). GPU interrupts stay
//   routed to core 0, so the 1 ms tick and all device interrupts run there;
//   the kernel reschedules the other cores with IPIs.
// - Cache: MPCacheRangeFlush runs a request that uses core-local operations
//   (set/way, instruction cache, TLB) on the other cores through an IPI, then
//   locally (NE1TB pattern). A user address is a whole-cache request on the
//   other cores. Data cache line operations need no IPI (broadcast).
// - Idle: OALMpIdleEx (per core, WFI). Cores 1-3 have no tick and sleep until
//   an IPI.
//
#include <windows.h>
#include <pkfuncs.h>
#include <nkintr.h>
#include <oemglobal.h>
#include <bsp.h>
#include <image_cfg.h>

#ifdef ARM_LOCAL_PA_BASE

#include <armlocal.h>

#define RASPI_MAX_CPUS          4

// Static map (OEMAddrTable.inc): VA 0x80000000 cached / 0xA0000000 uncached
// = physical 0, 512 MB.
#define STATIC_CACHED_BASE      0x80000000
#define STATIC_UNCACHED_OFS     0x20000000
#define STATIC_SIZE             0x20000000

// How long to wait for a core to report (system timer, 1 us counts).
#define CORE_START_TIMEOUT_US   1000000

// Mailboxes used while running (mailbox 3 is the firmware's start mailbox).
#define MBOX_IPI                ARMLOCAL_IPI_MBOX   // 0: kernel IPIs
#define MBOX_WAKE               1                   // power-on wake, no-op

// Our IPI command (kernel commands are below OEM_FIRST_IPI_COMMAND).
#define IPI_CACHE_RANGE_FLUSH   (OEM_FIRST_IPI_COMMAND)

// Boot block read by the starting cores (offsets: MPB_ in startup.s).
typedef struct
{
    DWORD dwSctlr;          // 0x00 core 0's registers (RaspiMpSaveRegs)
    DWORD dwTtbcr;          // 0x04
    DWORD dwTtbr0;          // 0x08
    DWORD dwTtbr1;          // 0x0C
    DWORD dwDacr;           // 0x10
    DWORD dwPrrr;           // 0x14
    DWORD dwNmrr;           // 0x18
    DWORD dwCpacr;          // 0x1C
    DWORD dwTempTtbr0;      // 0x20 temporary identity table | walk attributes
    DWORD dwContinue;       // 0x24 kernel entry (NKMpStart); 0 = park
    DWORD dwReserved[2];    // 0x28
    DWORD adwStage[RASPI_MAX_CPUS];     // 0x30 progress, written by each core
    DWORD adwAlive[RASPI_MAX_CPUS];     // 0x40 MPIDR once running virtual
} RASPI_MP_BOOT;

typedef struct
{
    LPVOID pAddr;
    DWORD dwLength;
    DWORD dwFlags;
} RASPI_CACHE_FLUSH_INFO;

// startup.s (raspi2)
DWORD RaspiReadMpidr(void);
void RaspiMpSaveRegs(DWORD *pRegs);
void RaspiMpKick(volatile DWORD *pMailbox, DWORD dwEntryPA);
void RaspiSecondaryStart(void);
void RaspiCpuWaitForInterrupt(void);

// raspi2 src\oal\cache\flush.c: whether a flush uses core-local operations,
// and the other cores' part of such a flush.
BOOL OALCacheFlushNeedsAllCores(VOID *pAddress, DWORD length, DWORD flags);
void OALCacheFlushOtherCore(VOID *pAddress, DWORD length, DWORD flags);

// Kernel (nkstub, nkglobal.h): synchronous IPI to other cores.
void NKSendInterProcessorInterrupt(DWORD dwType, DWORD dwTarget, DWORD dwCommand, DWORD dwData);

// timer.c: system timer counter low word (1 MHz).
extern volatile PDWORD pTimerCntLowReg;

// intr.c: OALMpInterrupt result when the interrupt is not ours.
#define OAL_MP_ISR_CONTINUE     0xFFFFFFFF

// FIXUPVAR: nk.exe:fOalMpEnable in config.bib (IF BSP_SMP). volatile keeps
// the compiler from folding the FALSE default into the code.
const volatile BOOL fOalMpEnable = FALSE;

// Physical address of the boot block; RaspiSecondaryStart reads it with the
// MMU off (cleaned to memory before a core is started).
DWORD g_dwRaspiMpBootPA;

// 8 KB-aligned temporary TTBR0 table followed by the boot block, carved from
// this array (the compiler cannot align statics to 8 KB).
static BYTE g_abMpArea[0x2000 + 0x2000 + sizeof(RASPI_MP_BOOT)];

// ARM local block (uncached static mapping).
static volatile BYTE *g_pArmLocal;

// TRUE once more than one core runs: OALMpInterrupt checks the mailboxes.
static volatile BOOL g_fMpRunning;

// Cores that take IPIs (bit n = core n); OEMMpCpuPowerFunc clears and sets
// bits 1-3.
static volatile LONG g_lActiveCpus = 1;

#define ARMLOCAL_REG(off)   (*(volatile DWORD *)(g_pArmLocal + (off)))

static DWORD CurrentCore(void)
{
    return RaspiReadMpidr() & 3;
}

static BOOL IsStaticVA(DWORD dwVA)
{
    return (dwVA >= STATIC_CACHED_BASE) && (dwVA < STATIC_CACHED_BASE + STATIC_SIZE);
}

// Clears a core's IPI mailboxes and enables their interrupts (IRQ, not FIQ).
static void EnableCoreMailboxes(DWORD n)
{
    ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_IPI)) = 0xFFFFFFFF;
    ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_WAKE)) = 0xFFFFFFFF;
    ARMLOCAL_REG(ARMLOCAL_MBOX_INT_CTRL(n)) = (1 << MBOX_IPI) | (1 << MBOX_WAKE);
}

//------------------------------------------------------------------------------
// Builds the temporary table and the boot block. Returns the physical entry
// address of RaspiSecondaryStart, or 0 on an error (logged).
//
static DWORD PrepareBoot(RASPI_MP_BOOT **ppBoot, FARPROC pfnContinue)
{
    DWORD dwArea = ((DWORD)g_abMpArea + 0x1FFF) & ~0x1FFF;
    DWORD *pTempL1 = (DWORD *)dwArea;
    RASPI_MP_BOOT *pBoot = (RASPI_MP_BOOT *)(dwArea + 0x2000);
    DWORD dwEntryVA = (DWORD)RaspiSecondaryStart;
    DWORD dwEntryPA, dwKernelL1PA, dwSection;
    const DWORD *pKernelL1;

    if (!IsStaticVA(dwArea) || !IsStaticVA(dwEntryVA))
    {
        OALLogSerial(L"[SMP] ***ERROR*** boot area %08X or entry %08X outside the static map\r\n",
            dwArea, dwEntryVA);
        return 0;
    }
    dwEntryPA = dwEntryVA - STATIC_CACHED_BASE;

    memset(pTempL1, 0, 0x2000);
    memset(pBoot, 0, sizeof(*pBoot));
    RaspiMpSaveRegs(&pBoot->dwSctlr);

    // The kernel's first-level descriptor for the entry code's static
    // address is a 1 MB section on the same physical megabyte; the same
    // descriptor in the temporary table maps that megabyte at its physical
    // address (VA = PA).
    dwKernelL1PA = pBoot->dwTtbr1 & ~0x3FFF;
    if (dwKernelL1PA >= STATIC_SIZE)
    {
        OALLogSerial(L"[SMP] ***ERROR*** kernel page directory at PA %08X outside the static map\r\n",
            dwKernelL1PA);
        return 0;
    }
    pKernelL1 = (const DWORD *)(dwKernelL1PA + STATIC_CACHED_BASE);
    dwSection = pKernelL1[dwEntryVA >> 20];
    if (((dwSection & 3) != 2) || ((dwSection & 0xFFF00000) != (dwEntryPA & 0xFFF00000)))
    {
        OALLogSerial(L"[SMP] ***ERROR*** unexpected kernel descriptor %08X for VA %08X\r\n",
            dwSection, dwEntryVA);
        return 0;
    }
    pTempL1[dwEntryPA >> 20] = dwSection;
    pBoot->dwTempTtbr0 = (dwArea - STATIC_CACHED_BASE) | (pBoot->dwTtbr0 & 0x7F);
    pBoot->dwContinue = (DWORD)pfnContinue;

    g_dwRaspiMpBootPA = (DWORD)pBoot - STATIC_CACHED_BASE;

    OALLogSerial(L"[SMP] SCTLR %08X TTBCR %08X TTBR0 %08X TTBR1 %08X DACR %08X CPACR %08X\r\n",
        pBoot->dwSctlr, pBoot->dwTtbcr, pBoot->dwTtbr0, pBoot->dwTtbr1, pBoot->dwDacr, pBoot->dwCpacr);
    OALLogSerial(L"[SMP] entry PA %08X, temp TTBR0 %08X [%u] = %08X, boot block PA %08X, continue %08X\r\n",
        dwEntryPA, pBoot->dwTempTtbr0, dwEntryPA >> 20, dwSection, g_dwRaspiMpBootPA,
        pBoot->dwContinue);

    // The starting cores read all of this with the MMU (and caches) off.
    OEMCacheRangeFlush(pTempL1, 0x2000, CACHE_SYNC_DISCARD);
    OEMCacheRangeFlush(pBoot, sizeof(*pBoot), CACHE_SYNC_DISCARD);
    OEMCacheRangeFlush(&g_dwRaspiMpBootPA, sizeof(g_dwRaspiMpBootPA), CACHE_SYNC_DISCARD);

    *ppBoot = pBoot;
    return dwEntryPA;
}

//------------------------------------------------------------------------------
// OALMpInterrupt: called first by OEMInterruptHandler (intr.c) on every core.
//
DWORD OALMpInterrupt(void)
{
    DWORD n, dwSource, dwMbox;

    if (!g_fMpRunning)
        return OAL_MP_ISR_CONTINUE;

    n = CurrentCore();
    dwSource = ARMLOCAL_REG(ARMLOCAL_IRQ_SOURCE(n));

    if (dwSource & ARMLOCAL_SRC_MBOX(MBOX_IPI))
    {
        // Clear before the kernel handles the IPI: the next one can only be
        // sent after this core has counted itself done (kcalls.c DoSendIPI).
        dwMbox = ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_IPI));
        ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_IPI)) = dwMbox;
        return SYSINTR_IPI;
    }
    if (dwSource & ARMLOCAL_SRC_MBOX(MBOX_WAKE))
    {
        dwMbox = ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_WAKE));
        ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, MBOX_WAKE)) = dwMbox;
        return SYSINTR_NOP;
    }

    // GPU interrupts are routed to core 0 only.
    return (n == 0) ? OAL_MP_ISR_CONTINUE : SYSINTR_NOP;
}

//------------------------------------------------------------------------------
// OEMSendIPI (pfnSendIpi). dwTarget for IPI_TYPE_SPECIFIC_CPU is the hardware
// CPU id OEMMpPerCPUInit returned (core number).
//
static BOOL OEMSendIPI(DWORD dwType, DWORD dwTarget)
{
    DWORD dwSelf = CurrentCore();
    DWORD dwMask = 0;
    DWORD n;

    switch (dwType)
    {
    case IPI_TYPE_ALL_INCLUDE_SELF:
        dwMask = (DWORD)g_lActiveCpus | (1 << dwSelf);
        break;
    case IPI_TYPE_ALL_BUT_SELF:
        dwMask = (DWORD)g_lActiveCpus & ~(1 << dwSelf);
        break;
    case IPI_TYPE_SPECIFIC_CPU:
        if (dwTarget < RASPI_MAX_CPUS)
            dwMask = (DWORD)g_lActiveCpus & (1 << dwTarget);
        break;
    default:
        break;
    }

    for (n = 0; n < RASPI_MAX_CPUS; n++)
    {
        if (dwMask & (1 << n))
            ARMLOCAL_REG(ARMLOCAL_MBOX_SET(n, MBOX_IPI)) = 1;
    }
    return TRUE;
}

//------------------------------------------------------------------------------
// OEMMpPerCPUInit (pfnMpPerCPUInit): runs on each new core from the kernel's
// MpStartContinue, interrupts still off. Returns the hardware CPU id.
//
static DWORD OEMMpPerCPUInit(void)
{
    DWORD n = CurrentCore();

    EnableCoreMailboxes(n);
    return n;
}

//------------------------------------------------------------------------------
// OEMIpiHandler (pfnIpiHandler): IPI commands the kernel does not handle.
//
static void OEMIpiHandler(DWORD dwCommand, DWORD dwData)
{
    if (dwCommand == IPI_CACHE_RANGE_FLUSH)
    {
        RASPI_CACHE_FLUSH_INFO *pInfo = (RASPI_CACHE_FLUSH_INFO *)dwData;

        // Only this core's L1 for whole-cache data work; the caller then
        // cleans the shared L2 (flush.c OALCacheFlushOtherCore).
        OALCacheFlushOtherCore(pInfo->pAddr, pInfo->dwLength, pInfo->dwFlags);
    }
}

//------------------------------------------------------------------------------
// MPCacheRangeFlush (pfnCacheRangeFlush once several cores run).
//
static void MPCacheRangeFlush(LPVOID pAddr, DWORD dwLength, DWORD dwFlags)
{
    // Line operations on data are broadcast by the hardware; only set/way,
    // instruction cache and TLB operations need the other cores
    // (OALCacheFlushNeedsAllCores, raspi2 src\oal\cache\flush.c).
    if (!(dwFlags & CSF_CURR_CPU_ONLY) && OALCacheFlushNeedsAllCores(pAddr, dwLength, dwFlags))
    {
        RASPI_CACHE_FLUSH_INFO info;

        // A user address belongs to the calling core's current process; the
        // other cores would have to switch to it, so they flush everything.
        if ((DWORD)pAddr < 0x80000000)
        {
            info.pAddr = NULL;
            info.dwLength = 0;
        }
        else
        {
            info.pAddr = pAddr;
            info.dwLength = dwLength;
        }
        info.dwFlags = dwFlags;

        // Synchronous: returns when every other core has run the flush.
        NKSendInterProcessorInterrupt(IPI_TYPE_ALL_BUT_SELF, 0, IPI_CACHE_RANGE_FLUSH, (DWORD)&info);
    }

    OEMCacheRangeFlush(pAddr, dwLength, dwFlags);
}

//------------------------------------------------------------------------------
// OALMpIdleEx (pfnIdleEx): the kernel calls it on each core with interrupts off
// and that core's idle counter. WFI wakes on a pending interrupt even with
// interrupts masked. Counts are system timer microseconds; dwIdleConv is
// 1000 (timer.c), so GetIdleTime stays in ms.
//
static void OALMpIdleEx(LARGE_INTEGER *pliIdleTime)
{
    DWORD dwStart = *pTimerCntLowReg;

    RaspiCpuWaitForInterrupt();
    pliIdleTime->QuadPart += (DWORD)(*pTimerCntLowReg - dwStart);
}

//------------------------------------------------------------------------------
// OEMMpCpuPowerFunc (pfnMpCpuPowerFunc): CeSetProcessorState. As NE1TB, a
// "powered off" core only stops taking IPIs and stays in OALMpIdleEx; power-on
// wakes it through mailbox 1.
//
static BOOL OEMMpCpuPowerFunc(DWORD dwProcessor, BOOL fOnOff, DWORD dwHint)
{
    LONG lBit, lOld;

    UNREFERENCED_PARAMETER(dwHint);

    if ((dwProcessor == 0) || (dwProcessor >= RASPI_MAX_CPUS))
        return FALSE;
    lBit = 1 << dwProcessor;

    do
    {
        lOld = g_lActiveCpus;
    } while (InterlockedCompareExchange(&g_lActiveCpus,
                 fOnOff ? (lOld | lBit) : (lOld & ~lBit), lOld) != lOld);

    if (fOnOff && !(lOld & lBit))
        ARMLOCAL_REG(ARMLOCAL_MBOX_SET(dwProcessor, MBOX_WAKE)) = 1;

    return TRUE;
}

//------------------------------------------------------------------------------
// OEMStartAllCPUs (pfnStartAllCpus): called by the kernel during its
// initialisation (kernel\arm\mdarm.c InitAllOtherCPUs) when fMPEnable is set.
// Starts the other cores; each enters the kernel at pfnContinue (NKMpStart)
// and waits there until the kernel releases it. Returns TRUE and the number
// of cores when more than one runs.
//
static BOOL OEMStartAllCPUs(PLONG pnCpus, FARPROC pfnContinue)
{
    RASPI_MP_BOOT *pBoot = NULL;
    volatile RASPI_MP_BOOT *pBootU;
    DWORD dwEntryPA;
    LONG nCpus = 1;
    DWORD n;

    *pnCpus = 1;

    OALLogSerial(L"[SMP] OEMStartAllCPUs: MPIDR %08X\r\n", RaspiReadMpidr());

    dwEntryPA = PrepareBoot(&pBoot, pfnContinue);
    if ((dwEntryPA == 0) || (pTimerCntLowReg == NULL))
        return FALSE;

    // The cores write their progress with the MMU off or through the
    // uncached view: read it uncached too.
    pBootU = (volatile RASPI_MP_BOOT *)((DWORD)pBoot + STATIC_UNCACHED_OFS);

    for (n = 1; n < RASPI_MAX_CPUS; n++)
    {
        DWORD dwStart, dwWaited;

        RaspiMpKick((volatile DWORD *)(g_pArmLocal + ARMLOCAL_MBOX_SET(n, ARMLOCAL_START_MBOX)), dwEntryPA);

        dwStart = *pTimerCntLowReg;
        do
        {
            dwWaited = *pTimerCntLowReg - dwStart;
            if (pBootU->adwAlive[n] != 0)
                break;
        } while (dwWaited < CORE_START_TIMEOUT_US);

        if (pBootU->adwAlive[n] == 0)
        {
            // A core that turns up later must not enter the kernel (it would
            // take a CPU id the kernel has no PCB for): make it park, and
            // start no further cores.
            pBootU->dwContinue = 0;
            OALLogSerial(L"[SMP] core %u: ***TIMEOUT*** after %u us, stage %u, mailbox 3 %08X\r\n",
                n, dwWaited, pBootU->adwStage[n],
                ARMLOCAL_REG(ARMLOCAL_MBOX_RDCLR(n, ARMLOCAL_START_MBOX)));
            break;
        }

        OALLogSerial(L"[SMP] core %u: in the kernel's NKMpStart after %u us, MPIDR %08X\r\n",
            n, dwWaited, pBootU->adwAlive[n]);
        g_lActiveCpus |= 1 << n;
        nCpus++;
    }

    *pnCpus = nCpus;
    if (nCpus < 2)
        return FALSE;

    // Several cores: IPIs on core 0 too, MP cache flush and per-core idle.
    EnableCoreMailboxes(0);
    g_fMpRunning = TRUE;
    g_pOemGlobal->pfnCacheRangeFlush = MPCacheRangeFlush;
    g_pOemGlobal->pfnIdleEx = OALMpIdleEx;

    OALLogSerial(L"[SMP] %d cores, active mask %X\r\n", nCpus, g_lActiveCpus);
    return TRUE;
}

//------------------------------------------------------------------------------
// OALMpInit: called from OEMInit. Maps the ARM local block and installs the
// MP hooks when the image has BSP_SMP.
//
void OALMpInit(void)
{
    g_pArmLocal = (volatile BYTE *)NKCreateStaticMapping(ARM_LOCAL_PA_BASE >> 8, ARM_LOCAL_PA_SIZE);
    OALLogSerial(L"[SMP] ARM local block %08X at VA %08X, multi-core %s\r\n",
        ARM_LOCAL_PA_BASE, (DWORD)g_pArmLocal,
        fOalMpEnable ? L"on (BSP_SMP)" : L"off");

    if ((g_pArmLocal == NULL) || !fOalMpEnable)
        return;

    g_pOemGlobal->fMPEnable = TRUE;
    g_pOemGlobal->pfnStartAllCpus = OEMStartAllCPUs;
    g_pOemGlobal->pfnMpPerCPUInit = OEMMpPerCPUInit;
    g_pOemGlobal->pfnIpiHandler = OEMIpiHandler;
    g_pOemGlobal->pfnSendIpi = OEMSendIPI;
    g_pOemGlobal->pfnMpCpuPowerFunc = OEMMpCpuPowerFunc;
}

#else // no ARM local block (BCM2835): one core

void OALMpInit(void)
{
}

#endif // ARM_LOCAL_PA_BASE
