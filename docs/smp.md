# Multi-core (SMP) on the raspi2 BSP

The BCM2836/2837 has four cores. With the catalog item "Multi-core (4 CPUs)" (`BSP_SMP`, raspi2
only, Core OS) the CE 7 kernel runs on all four. Verified on a Pi 3 Model B: the kernel reports
`MP Detected, # of CPUs = 4`, `cputest` shows 4 processors and a 3.92x speed-up with four busy
threads, `memtest` checks 848 MB without errors, and H.264 video from a USB flash drive plays
smoothly (with audio) while IE loads image-heavy pages over Ethernet; on one core the same test
starves the player's file reader and the video breaks up. The raspi1 BSP (BCM2835, one core) has no such item; `mp.c` compiles to an empty
`OALMpInit` there.

## Using it

- Select "Multi-core (4 CPUs)" and make the image. The item sets `BSP_SMP=1`, which turns on the
  `nk.exe:fOalMpEnable` fixup in `files\config.bib` (makeimg patches it), so no OAL rebuild is
  needed to switch it on or off.
- Test apps (Applications\Testing): `cputest.exe` (`BSP_CPUTEST`: processors, speed-up,
  interlocked and critical-section counters, ping-pong between two processors) and `memtest.exe`
  (`BSP_MEMTEST`); see `docs/catalog_items.md`.
- Boot log (serial or KITL), one line per started core:
  ```
  [SMP] ARM local block 40000000 at VA C1800000, multi-core on (BSP_SMP)
  [SMP] core 1: in the kernel's NKMpStart after 138 us, MPIDR 80000001
  [SMP] 4 cores, active mask F
  MP Detected, # of CPUs = 00000004
  ```
  A core that does not report within 1 s gives `***TIMEOUT***` with its last stage (written by
  `startup.s`); the boot then goes on with the cores that did start.

## How it works

Source: `platform\raspi\src\oal\oallib\mp.c` (shared, active where `ARM_LOCAL_PA_BASE` is
defined), `platform\raspi2\src\oal\startup\startup.s` (`RaspiSecondaryStart`, `LEAVE_HYP`),
`platform\raspi\src\sharedinc\armlocal.h` (ARM local block registers). The pattern follows the
NE1TB BSP (`Z:\platform\NE1TB\src\oal\oallib\mpcore.c`).

- `OALMpInit` (from `OEMInit`) maps the ARM local block (0x40000000) and, with the fixup set,
  installs the MP hooks in `g_pOemGlobal` (`fMPEnable`, `pfnStartAllCpus`, `pfnMpPerCPUInit`,
  `pfnSendIpi`, `pfnIpiHandler`, `pfnMpCpuPowerFunc`).
- Starting a core (`OEMStartAllCPUs`, ~140 us per core): the firmware's ARM stub parks cores 1-3
  polling their mailbox 3. The OAL writes the physical address of `RaspiSecondaryStart` there,
  then DSB and SEV. The core arrives in HYP with the MMU off. It leaves HYP, invalidates its own
  L1 D-cache by set/way (level 1 only: the L2 is shared and holds core 0's dirty lines), loads
  core 0's MMU registers from a boot block, and turns the MMU on through a temporary TTBR0 table
  (TTBCR.N = 1) whose one section maps the code's megabyte at its physical address (ARMv7 does not
  allow turning the MMU on from code that is not identity mapped; the descriptor is copied from
  the kernel's table). It then jumps to the kernel address, loads the kernel's TTBR0 and enters
  the kernel's `NKMpStart`.
- Page tables: `RASPI_PAGE_TABLE_CACHE_BITS` (raspi2 `image_cfg.h`) includes the shareable bit
  (0x544); the kernel keeps it with several cores and clears it on one.
- Interrupts: GPU interrupts stay routed to core 0 (local block routing register, firmware
  default), so the 1 ms tick (system timer) and every device interrupt run there. Inter-processor
  interrupts use bit 0 of mailbox 0 of the target core (`OEMSendIPI`); mailbox 1 wakes a core the
  kernel powers on again. `OEMInterruptHandler` calls `OALMpInterrupt` first: mailbox 0 returns
  `SYSINTR_IPI`, mailbox 1 `SYSINTR_NOP`; other interrupts on cores 1-3 are ignored. The kernel's
  IPIs are synchronous (the sender waits until every target has run the handler).
- Cache: set/way operations, the instruction cache operations (`ICIALLU`, `BPIALL`) and the TLB
  operations (`TLBIALL`, `TLBIMVAA`) in raspi2 `src\oal\cache` only act on the calling core, so
  `MPCacheRangeFlush` sends such a request to the other cores through an IPI first
  (`OALCacheFlushNeedsAllCores` in `flush.c` decides). A user address becomes a whole-cache
  request there (it belongs to the caller's process). Data cache operations by line (`DCCMVAC`,
  `DCCIMVAC`, every range below the L2 size) are broadcast by the hardware for shareable memory
  (all memory once several cores run) and go out without an IPI. For a whole-cache data
  operation the other cores clean only their own L1 by set/way (`OALCacheFlushOtherCore`,
  `OALCleanDCacheL1`); the IPI is synchronous, so their lines are in the shared L2 before the
  requesting core cleans L1 and L2.
- Idle: `OALMpIdleEx` (per core, WFI) counts system-timer microseconds into each core's idle time.
  Cores 1-3 have no tick and sleep until an IPI.
- `CeSetProcessorState` (`OEMMpCpuPowerFunc`): as on NE1TB, a core "powered off" only stops taking
  IPIs and stays in WFI.

## What runs on several cores, and what protects it

Read in the CE 7 kernel source (`Z:\private\winceos\coreos\nk\kernel`):

- `InterruptInitialize`, `InterruptDone` and `InterruptDisable` pin the calling thread to CPU 0
  and disable interrupts around the OAL call (`intrapi.c`), so they never race the ISR.
- `OEMGetRealTime`, `OEMSetRealTime` and `OEMSetAlarmTime` are called under the kernel's `rtccs`
  (`time.c`). The tick ISR (core 0) checks the alarm while a writer may run on another core;
  `rtc.c` hands the deadline over through a generation number changed with `Interlocked*`
  (disabling interrupts only covers the calling core).
- `OEMIoControl` is not serialized by the kernel; our `ioctl.c` runs every handler (except
  `IOCTL_HAL_REBOOT`) under its own critical section, which also serializes the mailbox.
- `Interlocked*`: once several CPUs run, the kernel switches its own and the OAL's tables
  (`pfnInitInterlockedFunc`) to ldrex/strex between two DMBs (`kernel\arm\intrlock.s`).
  Critical sections and events are built on them, so code that shares data through those is
  ordered correctly. A plain `volatile` flag that publishes other data is not.
- The VS2008 ARM compiler has no DMB intrinsic. `vchiq_ce_barrier` (VCHIQ's `wmb`/`rmb`/`mb`)
  calls `InterlockedExchange` on a dummy to get one. Uncached memory (`PG_NOCACHE` = 0, TEX
  remap off) is Strongly Ordered, so the VCHIQ slot memory itself needs no barrier.
- `NKAcquireOalSpinLock` / `NKReleaseOalSpinLock` exist (`nkglobal.h`) but the kernel never takes
  them for the OAL; nothing in our OAL uses them.

## Traps

- Do not IPI for a data cache range: the hardware broadcasts line operations, and drivers clean
  small ranges constantly (DMA buffers, every display update), each IPI stopping three cores.
  (Not the cause of the slow display with video and IE: that was the uncached framebuffer, with
  one core as well; `docs/raspi2.md`.)
- An OAL change to `startup.s` or `mp.c` needs `src\oal` rebuilt; the switch itself does not.
- Cores 1-3 must find the firmware stub at physical 0-0xFF: `config.bib` keeps
  `0x80000000`-`0x80001000` reserved.

## Open questions

- `ACTLR.SMP` (A7) / `CPUECTLR.SMPEN` (A53) is assumed set by the firmware stub (it can only be
  written in secure mode); the working cache coherency on the Pi 3 suggests it is.
- Pi 2 (BCM2836, Cortex-A7): same local block, never tested (no board).
- `MPCacheRangeFlush` could use the broadcast TLB and instruction cache operations
  (`TLBIALLIS`, `TLBIMVAAIS`, `ICIALLUIS`, `BPIALLIS`) instead of IPIs.
- Device interrupts all run on core 0; spreading them (GPU routing register) is not done.
