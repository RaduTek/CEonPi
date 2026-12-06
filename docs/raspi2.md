# raspi2 BSP: Raspberry Pi 2 and 3

`platform/raspi2` is the Windows CE 7 BSP for the BCM2836 (Pi 2 Model B v1.1, Cortex-A7) and
BCM2837 (Pi 2 Model B v1.2, Pi 3 Model B/B+, Cortex-A53 running in 32-bit mode), built for
ARMV7. It shares its OAL C code, KITL, drivers, applications and SD card files with the raspi1
BSP through junctions to `platform/raspi` (see AGENTS.md, "Shared code").

**State:** bring-up. The BSP builds the OAL, serial KITL, the boot console and the basic display
driver. Verified on a Pi 3 Model B (Checked, serial log, no KITL): `startup.s` (entered in HYP),
the kernel, `OEMInit` (VFP, memory size), the boot splash, the filesystem, device manager, NDIS and
networking, GWES with `raspiBasic_ddi` and the Explorer desktop at 1920x1080, the SD card as the
root file system with the registry hives persisting on it (written at Suspend, mounted again at
the next boot), and USB (`dwchci`): keyboard, mouse, a USB flash drive and Ethernet on the
on-board LAN9514 (`smsc95xx`), and the VideoCore drivers (below). Anything else below is unverified unless it
says so.

## Using it

- In the VM: junction the BSP into the CE tree (`mklink /J C:\WINCE700\platform\raspi2
  C:\Dev\CEonPi\platform\raspi2`; delete an old `raspi2` junction first, it pointed at the BSP
  now called raspi1), then run `utils\mkjunctions.bat`.
- OS design: `projects/RaspiCE` has `raspi2 ARMV7 Debug/Release/Checked` configurations.
  Debug and Checked have serial KITL with RTS (verified on a Pi 3: Platform Builder connects,
  hardware flow control on); Release has no KITL and sends the debug log to UART0 (add
  "On-screen debug output" to show it on the screen as well).
- Catalog items (`Catalog/raspi2.pbcxml`): "UART0: KITL and serial debug log" (`BSP_UART_KITL`),
  "GPIO17 mode: use as RTS for UART0" (`BSP_UART_RTS`), "On-screen debug output"
  (`BSP_USEVIDASDEBUGPORT`), "Display: basic framebuffer (raspiBasic_ddi)" (`BSP_RASPIDISPLAY`,
  the fallback; see VideoCore below),
  "SD card host controller (Arasan eMMC)" (`BSP_SDHOST`, the card as `\Storage Card`, verified on a
  Pi 3; see `docs/sdhost.md`), "SD card as root file system" (`BSP_SDROOT`, verified on a Pi 3;
  see `docs/sdroot.md`), "USB host controller (DWC OTG)" (`BSP_USBHOST`, `DmaBusOffset`
  0xC0000000; see `docs/usb.md`), "USB Ethernet (SMSC LAN95xx)" (`BSP_ETHERNET`, LAN9514 of the
  Pi 2 B / Pi 3 B; see `docs/ethernet.md`), "UART0: serial port COM1" (`BSP_UART_COM1`,
  choose-one with the KITL item; `docs/serial.md`), "Consumer IR receiver (GPIO)" (`BSP_CIR`;
  `docs/cir.md`). The last two are the shared code unchanged; both verified on a Pi 3 (COM1 with
  `sertest`, IR with a GPIO18 receiver).
- Applications (shared `src\apps`, junctions): "Shut Down dialog", "CPU Idle Monitor", "System
  information", "Media Player", "Volume tray icon", and under Applications\Testing "GDI
  benchmark", "Video overlay test", "OSD test", "Hardware video decode test", the DirectShow
  probes, "IR receiver test", "Serial port test", "Audio test". The sample design selects the
  first five.
- VideoCore (shared drivers, same items as raspi1; verified on a Pi 3 with HDMI and the DSI
  touchscreen display (800x480): desktop on vc4disp, VideoCore audio on HDMI and the analog jack,
  1080p H.264 hardware decode played zero copy in the Media Player): "VideoCore
  VCHIQ interface" (`BSP_VCHIQ`), "Display: VideoCore IV (vc4disp)" (`BSP_VC4DISP`, choose-one
  with raspiBasic_ddi; the sample design now selects it), "32 bpp desktop" (`BSP_VID32`),
  "Audio: VideoCore (HDMI + analog)" (`BSP_VCAUDIO`; raspi2 has no PWM audio item) and the
  DirectShow filters (`src\dshow`). Differences from raspi1: VCHIQ `BusOffset`, vc4disp
  `DmaBusOffset` and `SmemImportAlias` are 0xC0000000 (the Pi 2/3 ARM does not share the
  VideoCore L2); vc4disp `DmaBlt` is 0: DMA fills work on the Pi 3 but the CPU fills faster
  (gdibench Fill 101842 kpix/s CPU, 58559 DMA; everything else equal). The 1 GB boards keep the
  framebuffer above 512 MB (e.g. physical 0x3E7FE000), outside the static views: the OAL maps it
  with `NKCreateStaticMapping` (0xC...), vc4disp gets the physical address from
  `IOCTL_HAL_MY_GET_HARDWARE_POINTERS` and draws uncached (no cached twin). vchiq's cache line size is
  64 (`RASPI_CACHE_LINE_SIZE` in `image_cfg.h`; 32 on the Pi 1). VCHIQ connects at once (VCHIQ
  version 8). With only the DSI display the TV service reports no HDMI, so audio "auto" picks
  the analog jack.
- Shutdown: the "Shut Down" desktop shortcut (`poweroff.exe`) or Start > Suspend halt the board
  after the registry is flushed (`FSREG: Flushing registry`, then `Calling OEMPowerOff...`).
  Pulling the power loses registry changes made since the last flush.
- USB power: `OEMInit` powers the USB controller through the property tag "set power state"
  (0x00028001, device 3): `[OAL] PowerUp USB (property): device 3 state 1`. The Pi 3 firmware
  does not answer the legacy power mailbox channel (read rc -1); the OAL falls back to it only if
  the tag fails.
- ARM clock: the firmware starts the ARM at its minimum and keeps it there until the OS asks for
  more (raspinfo showed 600 of 1200 MHz on a Pi 3). `OEMInit` (`SetArmClockMax` in `init.c`,
  shared) reads the maximum (tag 0x00030004) and sets it (0x00038002, "skip turbo" 0) and logs
  `[OAL] ARM clock: <before> MHz -> <now> MHz (max ...)`. Verified on a Pi 3: 1200 MHz. The
  firmware still throttles on temperature and under-voltage.
- File system: the sample design uses the Microsoft "ROM-only File System" and "Hive-based
  Registry" items with `BSP_SDROOT`, as raspi1 does: the card is the root and keeps the registry
  hives. ROM-only without `BSP_SDROOT` (no bootable volume) stops the boot silently after the
  filesystem starts (verified on a Pi 3); for an image without the SD items use the RAM and ROM
  file system and the RAM-based registry instead.
- SD card: copy `<release dir>\sdcard` to a FAT32 card. It holds `kernel7.img`, which the Pi 2
  and Pi 3 firmware loads by default (a Pi 1 loads `kernel.img`, so one card can hold both
  BSPs' kernels). Serial: GPIO14 TX, GPIO15 RX, 115200 8N1, as on the Pi 1.

## How it boots

1. The firmware loads `kernel7.img` at physical `0x8000` and starts core 0 there, MMU and caches
   off. Current firmware enters in HYP mode (verified on a Pi 3). Cores 1-3 wait in the firmware's ARM stub at
   physical 0-0xFF, polling their mailboxes.
2. `src/oal/startup/startup.s` (per BSP): leaves HYP for SVC (HYP traps off, as Linux
   `hyp-stub.S`, then `ERET`), turns the MMU and data cache off, invalidates the TLBs, I-cache and
   branch predictor, cleans and invalidates every data cache level by set/way, and jumps to
   `KernelStart` with `OEMAddressTable`.
3. With `STARTUP_UART` (catalog item `BSP_UART_KITL` and `IMGNOKITL=1`, set in
   `src/oal/startup/sources`), it first programs UART0 for 115200 at a 48 MHz UART clock and
   prints `raspi2: StartUp in HYP` (or `SVC`): the first sign of life before the kernel. The
   48 MHz assumption holds (the firmware reports 48 MHz on a Pi 3).
4. The shared OAL then runs as on the Pi 1: `OEMInitDebugSerial` maps the peripherals
   (`PERIPHERAL_PA_BASE` `0x3F000000`, 16 MB), `OALUartInit` programs UART0 from the clock the
   firmware reports, `OEMInit` reads the ARM memory size: the first 512 MB is main memory, the
   rest goes to the kernel as a RAM table entry (see "RAM above 512 MB").

## Differences from raspi1

| | raspi1 (BCM2835) | raspi2 (BCM2836/7) |
|---|---|---|
| CPU | ARM1176JZF-S, ARMV6 | Cortex-A7 / A53, ARMV7 |
| Peripherals | `0x20000000`, 32 MB window | `0x3F000000`, 16 MB; ARM local block `0x40000000` |
| `RASPI_DMA_BUS_OFFSET` | `0x40000000` (L2-coherent alias) | `0xC0000000` (assumed, Linux dma-ranges) |
| `RASPI_SMEM_IMPORT_ALIAS` | `0x80000000` | `0xC0000000` (assumed) |
| Card kernel | `kernel.img` | `kernel7.img` |
| Cache library | `src/oal/cache` (ours + CE's `oal_cache_arm.lib`) | `src/oal/cache` (ours, ARMv7) |
| Entry mode | SVC | HYP (left in `startup.s`) |

- Cache library `src/oal/cache` (`oal_cache_raspi2.lib`, our code): `OALCacheGlobalsInit` reads
  the geometry from CLIDR/CCSIDR; `OEMCacheRangeFlush` cleans or flushes data lines by MVA to the
  Point of Coherency (L1 and L2 in one operation; the L2 flags are treated like the L1 ones), or
  the whole cache by set/way when the range is at least the L2 size; an instruction sync writes
  the data range back first. TLB: unified operations; one page with `TLBIMVAA` (any ASID), so no
  ASID bookkeeping. Local operations only (one core). CE's `oal_cache_arm.lib` (raspi1) decodes
  the ARMv6 cache type register and cannot be used; the ARMv7 library in CE's TI OMAP35xx SoC
  folder is not built by platform common (`soc` is commented out in
  `platform\common\src\dirs`), which is why we have our own.
- UART0 on the Pi 3: the firmware gives the PL011 to the Bluetooth chip on GPIO32/33 (ALT3) and
  the mini UART to GPIO14/15. `OALUartInit` (`uart.c`) muxes GPIO14/15 to ALT0 and turns
  GPIO32/33 into inputs if they are in ALT3, so only GPIO15 drives RXD0, in KITL/log mode and in
  COM1 mode alike. No `config.txt` overlay needed (verified for the serial log and COM1).

- Framebuffer: on a 1 GB board the firmware places it near the top of RAM (Pi 3: physical
  `0x3E7FE000`), outside the 512 MB `OEMAddressTable` view. `InitVideoSystem` (`video.cpp`) takes
  bus address `& 0x3FFFFFFF` as the physical address and maps a framebuffer above 512 MB with
  `NKCreateStaticMapping` (uncached). Verified: the boot splash shows.
- Page tables (verified on a Pi 3): the OAL hands the kernel inner and outer write-back
  write-allocate page tables and table walks (`image_cfg.h` `RASPI_TTBR_CACHE_BITS` 0x48,
  `RASPI_PAGE_TABLE_CACHE_BITS` 0x144, applied by `SetOALGlobalVariables` in `init.c`) and a PTE
  update barrier (`OEMPTEUpdateBarrier` in `src/oal/cache/flush.c`: clean the entries to the Point
  of Coherency, ISB). `OEMInit` logs the result (`[OAL] MMU: ...`, `[OAL] Page tables: ...`). See
  the trap below.
- Pi 3 facts seen at boot: `CpuId 0x410fd034` (Cortex-A53 r0p4), `FPSID 0x41034034`, firmware
  ARM memory 948 MB (default `gpu_mem` 76 MB), UART clock 48 MHz.
- RAM above 512 MB (verified on a Pi 3): the static map (`OEMAddrTable.inc`, `config.bib`) stays
  512 MB. `GetMainMemoryEnd` (`init.c`) caps main memory there and puts the ARM RAM above it
  (physical `0x20000000` up to the firmware's ARM size) into a one-entry RAM table that
  `OEMInit` returns through `pfnGetOEMRamTable`. The kernel probes it and adds it as "dynamic"
  memory sections, mapped through page tables when used, so those pages never have a static
  virtual address (DMA bus addresses `0xC0000000 | pa` still reach them). Boot log:
  `[OAL] RAM above the static map: PA 20000000, 436 MB`, `Total Memory Sections:4` (the kernel
  splits regions into 256 MB sections; two `(dynamic)`), `Total pages: 228374`.
  `GlobalMemoryStatus` reports 891 MB; `memtest` committed and checked 848 MB without errors.
  Boards with 512 MB or less get no table entry.
- Multi-core (in development): catalog item "Multi-core (4 CPUs)" (`BSP_SMP`) sets the
  `nk.exe:fOalMpEnable` fixup in `config.bib`; `src\oal\oallib\mp.c` then installs the kernel's
  MP hooks. So far the start hook starts cores 1-3 and parks them, and the kernel runs on one
  CPU. Starting a core (verified on a Pi 3, ~150 us per core): write the physical address of
  `startup.s` `RaspiSecondaryStart` into its mailbox 3, DSB, SEV. The core arrives in HYP with
  the MMU off; it leaves HYP, invalidates its own L1 D-cache (set/way, level 1 only: the L2 is
  shared), loads core 0's MMU registers from a boot block, and turns the MMU on through a
  temporary TTBR0 table (TTBCR.N = 1) whose one section maps the code's megabyte at its physical
  address (ARMv7 needs that; the descriptor is copied from the kernel's table), then jumps to the
  kernel address and loads the kernel's TTBR0. Local block values before the start (verified,
  `armlocal.h`, mapped at boot either way): MPIDR `80000000`, GPU
  IRQ routing `00000200` (IRQs to core 0), prescaler `06AAAAAB`, mailbox interrupts all off,
  mailbox 3 of cores 1-3 `0` (the firmware stub is waiting for a start address).
  `RASPI_PAGE_TABLE_CACHE_BITS` includes the shareable bit (0x544) for this; the kernel clears
  it on one core.

## Traps

- **Non-cacheable table walks make every process start crawl.** With the kernel defaults
  (`dwTTBRCacheBits` and `dwPageTableCacheBits` 0, as on raspi1; TTBR0 then reads `...002`, walks
  inner and outer non-cacheable) the A53's walker did not see the kernel's page table writes. The
  main thread of each new process faulted again and again on pages the kernel had already
  committed (`VMProcessPageFault`, `KC_VMDemandCommit`, `ZeroPage` in the profile) until the line
  happened to be evicted: seconds per process, the boot stayed on the splash screen with
  `GetIdleTime` at 0 and no thread charged with the time (toolhelp does not list a process still
  being created). It got bad enough to stop the boot once the SD stack was in the image. The TI
  EVM 3530 values (0x8 / 0x140: inner non-cached) did not help; fully cacheable plus the barrier
  did. Not yet tested which of the two is needed. Found with the OAL tick profiler (AGENTS.md,
  "Debugging notes").
- Keep physical `0x0000`-`0x0FFF` reserved (`config.bib` `IRQSTACK 80000000 00001000
  RESERVED`): the ARM stub that parks cores 1-3 lives there.
- `startup.s` runs with the MMU off at physical `0x8000` while linked at virtual `0x80008000`:
  only pc-relative label addresses work (`add r0, pc, #label - (. + 8)`); literal pool constants
  must be physical register addresses.
- ARMv7 instructions the VS2008 assembler may not know are `DCD` encodings in `startup.s`
  (`DSB`, `ISB`, `WFI`, `ERET`, `MSR ELR_hyp`). The CP15 barrier forms are avoided: they depend on
  `SCTLR.CP15BEN`.

## Open questions

- VFP: `VfpOemInit` (CE's `oal_vfp_arm.lib`, auto-detect) reads MVFR0 and sets `OAL_EXTENDED_VFP_REGISTERS`
  when there are 32 D registers, so the kernel saves all of them; not yet confirmed by a test.
- `ACTLR.SMP` (A7) / `CPUECTLR.SMPEN` (A53): assumed set by the firmware's ARM stub (the bit can
  only be written in secure mode). Needed for coherent caches even on one core.
- Drivers that DMA into RAM above 512 MB (USB, Ethernet, SD, VCHIQ): used normally while
  `memtest -h` held most of the RAM, nothing crashed; which buffers actually landed above
  512 MB is not visible.
- SMP (4 cores), the ARM local interrupt controller, the generic timer: not started.
