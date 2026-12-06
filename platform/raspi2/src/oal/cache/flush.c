//
// flush.c - cache geometry and OEMCacheRangeFlush for the raspi2 OAL, CEonPi
//
// ARMv7 (Cortex-A7 / A53 in AArch32). The CP15 operations are in cache.s.
// g_oalCacheInfo and IOCTL_HAL_GET_CACHE_INFO come from CE's platform common
// oal_cache.lib (linked into this library, see sources).
//
// Data cache maintenance by line goes to the Point of Coherency, so one
// operation covers L1 and L2: the L2 flags are handled like the L1 ones.
// Ranges at least as large as the outermost data cache are done by set/way
// over the whole cache instead.
//

#include <windows.h>
#include <ceddk.h>
#include <oemglobal.h>
#include <oal_log.h>
#include <oal_cache.h>

UINT32 OALCacheReadCLIDR(VOID);
UINT32 OALCacheReadCCSIDR(UINT32 csselr);
UINT32 OALReadSCTLR(VOID);
UINT32 OALReadACTLR(VOID);
UINT32 OALReadTTBR0(VOID);
UINT32 OALReadTTBR1(VOID);
UINT32 OALReadTTBCR(VOID);
UINT32 OALReadPRRR(VOID);
UINT32 OALReadNMRR(VOID);
VOID OALInstructionBarrier(VOID);
VOID OALCleanDCacheL1(VOID);
VOID OALFlushDCacheL1(VOID);

static VOID FlushInstrTlb(VOID *pAddress, DWORD length, DWORD flags);

// Range length from which the whole data cache is done by set/way.
static UINT32 s_dwDCacheWhole;

//------------------------------------------------------------------------------
// Decode one CCSIDR into sets, ways, line size and total size.
//
static VOID
DecodeCCSIDR(
    UINT32 ccsidr,
    UINT32 *pSets,
    UINT32 *pWays,
    UINT32 *pLine,
    UINT32 *pSize
    )
{
    *pLine = 1 << ((ccsidr & 7) + 4);
    *pWays = ((ccsidr >> 3) & 0x3FF) + 1;
    *pSets = ((ccsidr >> 13) & 0x7FFF) + 1;
    *pSize = *pLine * *pWays * *pSets;
}

//------------------------------------------------------------------------------
//
//  Function:  OALCacheGlobalsInit
//
//  Fills g_oalCacheInfo from CLIDR/CCSIDR. Called from OEMInit.
//  CLIDR Ctype<n> (3 bits per level): 1 I only, 2 D only, 3 separate I and D,
//  4 unified.
//
VOID
OALCacheGlobalsInit(
    )
{
    UINT32 clidr = OALCacheReadCLIDR();
    UINT32 ctype1 = clidr & 7;
    UINT32 ctype2 = (clidr >> 3) & 7;

    memset(&g_oalCacheInfo, 0, sizeof(g_oalCacheInfo));

    // L1: write-back, separate on A7 and A53 (CCSIDR level 1 data = 0,
    // instruction = 1).
    if (ctype1 == 4) {
        g_oalCacheInfo.L1Flags = CF_UNIFIED;
        DecodeCCSIDR(OALCacheReadCCSIDR(0),
            &g_oalCacheInfo.L1DSetsPerWay, &g_oalCacheInfo.L1DNumWays,
            &g_oalCacheInfo.L1DLineSize, &g_oalCacheInfo.L1DSize);
        g_oalCacheInfo.L1ISetsPerWay = g_oalCacheInfo.L1DSetsPerWay;
        g_oalCacheInfo.L1INumWays = g_oalCacheInfo.L1DNumWays;
        g_oalCacheInfo.L1ILineSize = g_oalCacheInfo.L1DLineSize;
        g_oalCacheInfo.L1ISize = g_oalCacheInfo.L1DSize;
    } else {
        if (ctype1 >= 2) {
            DecodeCCSIDR(OALCacheReadCCSIDR(0),
                &g_oalCacheInfo.L1DSetsPerWay, &g_oalCacheInfo.L1DNumWays,
                &g_oalCacheInfo.L1DLineSize, &g_oalCacheInfo.L1DSize);
        }
        if (ctype1 == 1 || ctype1 == 3) {
            DecodeCCSIDR(OALCacheReadCCSIDR(1),
                &g_oalCacheInfo.L1ISetsPerWay, &g_oalCacheInfo.L1INumWays,
                &g_oalCacheInfo.L1ILineSize, &g_oalCacheInfo.L1ISize);
        }
    }

    // L2: unified on A7 and A53 (CSSELR level 2 = 2). CF_UNIFIED means the
    // I fields hold the information; fill both.
    if (ctype2 == 4) {
        g_oalCacheInfo.L2Flags = CF_UNIFIED;
        DecodeCCSIDR(OALCacheReadCCSIDR(2),
            &g_oalCacheInfo.L2DSetsPerWay, &g_oalCacheInfo.L2DNumWays,
            &g_oalCacheInfo.L2DLineSize, &g_oalCacheInfo.L2DSize);
        g_oalCacheInfo.L2ISetsPerWay = g_oalCacheInfo.L2DSetsPerWay;
        g_oalCacheInfo.L2INumWays = g_oalCacheInfo.L2DNumWays;
        g_oalCacheInfo.L2ILineSize = g_oalCacheInfo.L2DLineSize;
        g_oalCacheInfo.L2ISize = g_oalCacheInfo.L2DSize;
    }

    s_dwDCacheWhole = g_oalCacheInfo.L2DSize;
    if (s_dwDCacheWhole < g_oalCacheInfo.L1DSize) {
        s_dwDCacheWhole = g_oalCacheInfo.L1DSize;
    }
    if (s_dwDCacheWhole == 0) {
        s_dwDCacheWhole = 32 * 1024;
    }

    // The MMU as the kernel set it up (OEMInit runs with the MMU on), and the
    // page table cacheability handed to the kernel (SetOALGlobalVariables).
    OALLogSerial(L"[OAL] Cache: L1D %u L1I %u L2 %u bytes, line %u\r\n",
        g_oalCacheInfo.L1DSize, g_oalCacheInfo.L1ISize, g_oalCacheInfo.L2DSize,
        g_oalCacheInfo.L1DLineSize);
    OALLogSerial(L"[OAL] MMU: SCTLR %x ACTLR %x TTBCR %x TTBR0 %x TTBR1 %x PRRR %x NMRR %x\r\n",
        OALReadSCTLR(), OALReadACTLR(), OALReadTTBCR(), OALReadTTBR0(),
        OALReadTTBR1(), OALReadPRRR(), OALReadNMRR());
    OALLogSerial(L"[OAL] Page tables: TTBRCacheBits %x PageTableCacheBits %x ARMCacheMode %x PTEUpdateBarrier %x\r\n",
        g_pOemGlobal->dwTTBRCacheBits, g_pOemGlobal->dwPageTableCacheBits,
        g_pOemGlobal->dwARMCacheMode, g_pOemGlobal->pfnPTEUpdateBarrier);
}

//------------------------------------------------------------------------------
//
//  Function:  OEMPTEUpdateBarrier
//
//  OEMGlobal pfnPTEUpdateBarrier (installed by init.c): the kernel calls it
//  after writing cbSize bytes of page table entries at pte. Cleans those
//  lines to the Point of Coherency (ends with DSB), so the table walker sees
//  them whatever the walk cacheability, then an ISB.
//
void
OEMPTEUpdateBarrier(
    LPVOID pte,
    DWORD cbSize
    )
{
    if (pte != NULL && cbSize != 0) {
        OALCleanDCacheLines(pte, cbSize);
    }
    OALInstructionBarrier();
}

//------------------------------------------------------------------------------
//
//  Function:  OALCacheFlushNeedsAllCores
//
//  For the multi-core OAL (mp.c MPCacheRangeFlush): TRUE when
//  OEMCacheRangeFlush with these arguments uses an operation that acts on
//  the calling core only, so the other cores must run it too (through an
//  IPI): data cache by set/way (whole cache or a range of at least
//  s_dwDCacheWhole), any instruction cache operation (ICIALLU, BPIALL) and
//  any TLB operation (TLBIALL, TLBIMVAA). Data cache maintenance by line
//  (DCCMVAC, DCCIMVAC) is broadcast by the hardware to every core for
//  shareable memory, which all memory is once the kernel runs on several
//  cores: those need no IPI. Without this, every small clean (a driver's DMA
//  buffer, a display update) cost a synchronous IPI to three cores.
//
BOOL
OALCacheFlushNeedsAllCores(
    VOID *pAddress,
    DWORD length,
    DWORD flags
    )
{
    if ((flags & (CACHE_SYNC_INSTRUCTIONS | CACHE_SYNC_FLUSH_TLB)) != 0) {
        return TRUE;
    }
    if ((flags & (CACHE_SYNC_DISCARD | CACHE_SYNC_L2_DISCARD |
                  CACHE_SYNC_WRITEBACK | CACHE_SYNC_L2_WRITEBACK)) != 0) {
        return (pAddress == NULL && length == 0) || length >= s_dwDCacheWhole;
    }
    return FALSE;
}

//------------------------------------------------------------------------------
//
//  Function:  OALCacheFlushOtherCore
//
//  For the multi-core OAL (mp.c IPI handler): this core's part of a request
//  that OALCacheFlushNeedsAllCores sent to all cores. The requesting core
//  runs OEMCacheRangeFlush itself after every other core has finished
//  (synchronous IPI), so here a whole-cache data operation only needs this
//  core's L1: its dirty lines reach the shared L2, which the requesting core
//  then cleans. Data ranges below s_dwDCacheWhole are broadcast and skipped.
//  Instruction cache and TLB operations run as in OEMCacheRangeFlush.
//
VOID
OALCacheFlushOtherCore(
    VOID *pAddress,
    DWORD length,
    DWORD flags
    )
{
    BOOL fWhole = (pAddress == NULL && length == 0);

    if (fWhole || length >= s_dwDCacheWhole) {
        if ((flags & (CACHE_SYNC_DISCARD | CACHE_SYNC_L2_DISCARD)) != 0) {
            OALFlushDCacheL1();
        } else if ((flags & (CACHE_SYNC_WRITEBACK | CACHE_SYNC_L2_WRITEBACK |
                             CACHE_SYNC_INSTRUCTIONS)) != 0) {
            OALCleanDCacheL1();
        }
    }

    // Instruction cache and TLB only: no data flags, so OEMCacheRangeFlush
    // does no data cache work.
    flags &= (CACHE_SYNC_INSTRUCTIONS | CACHE_SYNC_FLUSH_TLB);
    if (flags != 0) {
        FlushInstrTlb(pAddress, length, flags);
    }
}

//------------------------------------------------------------------------------
//
//  Function:  OEMCacheRangeFlush
//
//  Entry point for all cache and TLB maintenance.
//      pAddress, length: both 0 = the whole cache / TLB; length 0 with an
//          address = nothing (data and instruction cache).
//      flags:
//          CACHE_SYNC_DISCARD, CACHE_SYNC_L2_DISCARD: write back and
//              invalidate data
//          CACHE_SYNC_WRITEBACK, CACHE_SYNC_L2_WRITEBACK: write back data
//          CACHE_SYNC_INSTRUCTIONS: invalidate instructions (the data range
//              is written back first, so new code reaches the fetch path)
//          CACHE_SYNC_FLUSH_I_TLB, CACHE_SYNC_FLUSH_D_TLB: invalidate the
//              (unified) TLB; one entry when length == PAGE_SIZE
//
void
OEMCacheRangeFlush(
    VOID *pAddress,
    DWORD length,
    DWORD flags
    )
{
    BOOL fWhole = (pAddress == NULL && length == 0);

    // Data cache: discard wins over write-back. An instruction sync also
    // writes the data back.
    if ((flags & (CACHE_SYNC_DISCARD | CACHE_SYNC_L2_DISCARD)) != 0) {
        if (fWhole || length >= s_dwDCacheWhole) {
            OALFlushDCache();
        } else if (length != 0) {
            OALFlushDCacheLines(pAddress, length);
        }
    } else if ((flags & (CACHE_SYNC_WRITEBACK | CACHE_SYNC_L2_WRITEBACK |
                         CACHE_SYNC_INSTRUCTIONS)) != 0) {
        if (fWhole || length >= s_dwDCacheWhole) {
            OALCleanDCache();
        } else if (length != 0) {
            OALCleanDCacheLines(pAddress, length);
        }
    }

    FlushInstrTlb(pAddress, length, flags);
}

//------------------------------------------------------------------------------
// Instruction cache and TLB part of OEMCacheRangeFlush (flags as there; the
// data flags are ignored).
//
static VOID
FlushInstrTlb(
    VOID *pAddress,
    DWORD length,
    DWORD flags
    )
{
    BOOL fWhole = (pAddress == NULL && length == 0);

    if ((flags & CACHE_SYNC_INSTRUCTIONS) != 0) {
        if (fWhole || length >= g_oalCacheInfo.L1ISize) {
            OALFlushICache();
        } else if (length != 0) {
            OALFlushICacheLines(pAddress, length);
        }
    }

    if ((flags & CACHE_SYNC_FLUSH_TLB) != 0) {
        if (length == PAGE_SIZE) {
            OALClearTLBEntry(pAddress);
        } else {
            OALClearTLB();
        }
    }
}
