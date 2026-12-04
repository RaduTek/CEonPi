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
#include <oal_log.h>
#include <oal_cache.h>

UINT32 OALCacheReadCLIDR(VOID);
UINT32 OALCacheReadCCSIDR(UINT32 csselr);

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
