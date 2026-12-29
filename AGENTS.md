# CEonPi: Windows CE 7 BSP for Raspberry Pi

## What this project is
A Board Support Package (BSP) that runs Windows Embedded Compact 7 (Windows CE 7) on the
Raspberry Pi 1 family (BCM2835, ARM1176JZF-S). It started as dboling's CodePlex project
`ceonpi`. The original author never shipped a working USB host controller driver.

**Goal:** get the Pi Zero (BCM2835, 512 MB, one micro-USB OTG port wired straight to the SoC)
booting this BSP, then write a USB host controller driver for the Synopsys DesignWare OTG
controller so keyboards, mice and USB Ethernet work.

## How we work (important)
- Coding agent runs on the host PC in a git clone of this repo. It can read and edit files; in the
  build VM it can only run the fixed build jobs of `utils\vmbuild.py` (see "Network boot and test
  automation").
- The build happens in a Windows 7 VM (Platform Builder 7 + Visual Studio 2008 SP1) at
  `C:\WINCE700`. The repo is cloned in the VM at `C:\Dev\CEonPi`; each `platform\<name>` folder
  is junctioned into `C:\WINCE700\platform` (`mklink /J C:\WINCE700\platform\raspi1
  C:\Dev\CEonPi\platform\raspi1`; not needed for `platform\raspi`). Then run
  `utils\mkjunctions.bat` in the VM (see "Shared code" below). The host sees the same working
  tree as `Y:\CEonPi`. Directory moves fail with "Permission denied" while Visual Studio has the folders open.
- The VM builds straight from this working tree (no commit or pull needed to test). The user
  builds, copies `kernel.img` to the SD card, boots the Pi and reports results (serial/KITL logs,
  photos of the screen, build logs, `bootlog.txt` in the repo root, which is gitignored).
- After every change, say exactly what to build, what to expect, and which log lines or
  behaviour confirm success. Prefer small, separately testable changes.
- **Only tested code gets committed** (since 2026-11-23). Leave changes uncommitted until the user
  reports a successful test, then commit when asked (feature work goes on a branch, e.g. `vc4-gpu`).
- Never claim hardware behaviour you have not verified. State assumptions plainly and say how to
  test them. If a register or bit is uncertain, say so.
- **Keep documentation on point.** `docs/*.md` describe the current state: how to use a feature
  (catalog items, registry, configuration), then how it works, plus verified facts, traps and open
  questions. They are not development logs: no test-by-test history, abandoned designs or dated
  progress notes; when a feature changes, rewrite the affected text instead of appending. Keep a
  piece of history only as a short "why" that stops a future change from repeating a mistake. The
  same goes for the sections of this file: facts and traps, no narrative. Progress tracking belongs
  in plan files and commit messages.

## File rules (the build tools are old and fragile)
- Build-system and source files must use **CRLF** line endings and plain ASCII, with a trailing
  newline: `dirs`, `sources`, `makefile`, `sources.cmn`, `*.c`, `*.cpp`, `*.h`, `*.s`, `*.inc`,
  `*.def`, `*.bib`, `*.reg`, `*.dat`, `*.bat`. `.gitattributes` enforces this on checkout. Do not
  use tools that rewrite line endings, and check diffs for LF-only files.
- Never touch binary files (`*.bmp`, `*.suo`, `Thumbs.db`, the Pi firmware in `files/sdboot`).
- `build.exe` is the original 2009 binary and has crashed with heap corruption, so avoid
  exotic `sources` syntax, very long lines or non-ASCII characters.
- **Editing from Git Bash:** heredocs passed to the Bash tool lose backslash escapes and
  `sed -i` strips every CR from CRLF files. Write edit scripts with the Write tool and verify
  LF-only and non-ASCII counts afterwards. (Exception to the ASCII rule: the fdk-aac licence
  headers in `src\dshow\fdkaac`, kept verbatim; see `docs/dshow.md`.)
- Do not change the memory map (`files/config.bib`, `INC/image_cfg.*`) without asking.

## Repository layout
- `platform/raspi1`: the BCM2835 BSP (Pi 1, Zero; ARMV6), `_TGTPLAT` `raspi1`.
  `platform/raspi2`: the BCM2836/2837 BSP (Pi 2, 3; ARMV7), in bring-up (see "Pi 2/3 BSP" below).
  `platform/raspi`: code shared by both (see "Shared code"). `projects/RaspiCE`: the OS design, with
  configurations for both BSPs (`raspi1 ARMV6 ...`, `raspi2 ARMV7 ...`); OS components are shared,
  each configuration selects its own BSP catalog items. `Release` and `Checked` are for distribution
  (`utils\release.py`); `Release_Test` and `Checked_Test` are the same plus the test agent, for the
  bench. Change catalog items in both of a pair. There is no Debug configuration.
  The BSP was called `raspi2` (ARMV6) until 2026-12-03; an OS design still naming `raspi2`
  would pick up the ARMV7 BSP. Paths below are relative to `platform/raspi1/`.
- **Shared code:** a folder in `platform/raspi` reaches a BSP through a directory junction at the
  same relative path (`platform\raspi1\src\apps` -> `platform\raspi\src\apps`).
  `platform\<bsp>\junctions.txt` lists them; `utils\mkjunctions.bat` (run in the VM) creates
  them; the same paths go in `platform\<bsp>\.gitignore`. `src\drivers`, `src\apps` and
  `src\Common` are one junction each: a new driver or app only needs a line in the shared `dirs`
  file, and is built for both BSPs. The shared folder holds the real
  `sources`/`makefile`; `build.exe` sets `BUILDROOT` from the path it runs in, so the building
  BSP's `sources.cmn` and `_TARGETPLATROOT` apply, and objects land in `obj\ARMV6` or
  `obj\ARMV7`. Traps: build only through the BSP path, never in `platform\raspi` itself; a
  `SOURCES` entry deeper than `..\` fails with U1073 (`makefile.def` has inference rules only
  for `.`, `..\` and the CPU folder), which is why junctions are used.
  Shared today: `src\sharedinc`, `src\oal\oallib` (all OAL C code), `src\kitl`, `src\MyKitlCore`,
  `src\Common`, `src\drivers`, `src\apps`, `src\dshow`, `files\sdboot` (firmware, `config.txt`),
  `files\bcmwlan` (Wi-Fi chip firmware) and
  `files\scripts` (`mksdcard.ps1`, `sdoffload.ps1`). Per BSP: `src\INC`, `src\oal\startup`
  (`startup.s` -> `oal_startup.lib`), `src\oal\oalexe` (link list, cache library), `files\*.bib`,
  `.reg`, `.dat`, the post-build `.bat` files, catalog, `*.bat`, `src\dirs`, `src\oal\dirs`.
  Moving a folder to `platform/raspi`: `git mv` it before the junction exists; files still in the
  index at the junction path are read back through it by `git add -A` (`.gitignore` does not
  stop tracked files). Likewise, checking out a commit that tracks files below a present junction
  writes them into `platform/raspi`.
- `raspi1.bat`: environment for the BSP. Sets `IMGFLASH=1` (kernel loaded from the SD card
  without a bootloader) and `BSP_NOTOUCH=1`.
- `files/`: `config.bib` (memory map), `platform.bib`, `platform.reg`, `PostMakeimg.bat`
  (runs `files\scripts\mksdcard.ps1`: builds `<release dir>\sdcard`, a complete card: everything in
  `files/sdboot` (Pi firmware, `LICENCE.broadcom`, our `config.txt`), `kernel.img` (ARMV6) or
  `kernel7.img` (ARMV7; the names the firmware loads by default, so one card can hold both, see "One card for every Pi" in `docs/sdroot.md`) from
  `nk.nb0` trimmed and the `initobj.dat` folders/shortcuts when `BSP_SDROOT=1`; copy its contents to a
  blank FAT32 card). The firmware must stay in the `sdboot` subfolder: makeimg merges every
  top-level `*.dat` in the release dir, and `fixup.dat` is binary (`.gitattributes` marks
  `files/sdboot` firmware as binary; the `*.dat` CRLF rule would corrupt it).
  `PostFmergeBib.bat` (runs `files\scripts\sdoffload.ps1`): with `BSP_SDOFFLOAD=1` drops the modules listed as
  `; SDOFFLOAD` in `platform.bib` from `ce.bib` before romimage; `mksdcard.ps1` puts them in
  `sdcard\Windows`. Helper scripts are Windows PowerShell 2.0 (the VM's version), run from
  `%_TARGETPLATROOT%\files\scripts` (not release-dir copies) with `-ExecutionPolicy Bypass`; write text
  files with `[IO.File]::WriteAllLines(..., [Text.Encoding]::Default)`, never `Out-File`/`>`
  (UTF-16 in PS 2.0). With the Microsoft "ROM-only File System" item (no `fsysram`) and
  `BSP_SDROOT=1`, the card is also the bootable volume: registry hives persist in the card's
  `\Windows\Registry` (raspi2: `\Windows\Registry7`) (OAL answers `IOCTL_HAL_GET_HIVE_CLEAN_FLAG` "keep"), and `config.bib`
  shrinks `FSRAMPERCENT` (both through `@CESYSGEN` conditions on `FILESYS_FSYSRAM`). See
  `docs/sdroot.md`.
- BSP drivers are opt-in catalog items (`Catalog/raspi1.pbcxml`, 2026-11-23): `BSP_USBHOST`
  (dwchci), `BSP_ETHERNET` (smsc95xx, nested inside `BSP_USBHOST`), `BSP_SDHOST` (sdhcbcm, replaced our
  old opt-out `BSP_NOSD`), `BSP_AUDIO`, plus `BSP_USEVIDASDEBUGPORT` (OAL on-screen debug output for
  no-KITL images). Display drivers are two mutually exclusive items (`<ChooseOneGroup>`, Location
  `Device Drivers\Display`): `BSP_VC4DISP` (vc4disp) and `BSP_RASPIDISPLAY` (raspiBasic_ddi), replacing
  the old opt-out `BSP_NORASPIDISPLAY`; `platform.bib`/`.reg` let vc4disp win if both are set; with
  neither the image is headless (untested). `BSP_NODISPLAY` (standard, `common.bib`/`.reg`) stays the
  outer gate. `BSP_NOUSB` is a **standard** variable read by the public `common.bib`/`common.reg`
  (drops the whole USB stack), so keep it as an outer gate, never repurpose it. The sample design
  `projects/RaspiCE/RaspiCE/RaspiCE.pbxml` selects the driver items in every configuration.
  Video/media items: `BSP_VCHIQ`, `BSP_VDECTEST`, `BSP_VID32`, the DirectShow items
  `BSP_DSPROBE`, `BSP_DSHOW_VCVDEC`, `BSP_DSHOW_AACDEC`; audio is a choose-one group (`Device Drivers\Audio`):
  `BSP_VCAUDIO` (VideoCore, HDMI + analog) or `BSP_AUDIO` (PWM, analog only, no VCHIQ) (see the
  sections below and
  `docs/catalog_items.md`).
  Core OS dependencies live in `cebasecesysgen.bat` (`if "%BSP_X%"=="1" set SYSGEN_Y=1`,
  the stock IMX313DS pattern; cesysgen.bat calls it first in each pass). Tested 2026-11-23: a
  `<SysgenVariable>` on a BSP item does NOT make PB show or select dependencies.
- Headers: per BSP in `src/INC/` (searched first): `image_cfg.h/.inc` (memory map,
  `PERIPHERAL_PA_BASE`, `RASPI_DMA_BUS_OFFSET`, `RASPI_SMEM_IMPORT_ALIAS`, processor strings),
  `OEMAddrTable.inc`, `bsp.h`, `kitl_cfg.h`, `BCM2835.inc`. Shared in `platform/raspi/src/sharedinc`
  (junction `src\sharedinc`, added to `INCLUDES` in `sources.cmn`): `BCM2835.h` (peripheral
  register offsets from `PERIPHERAL_PA_BASE`), `bsp_cfg.h` (SYSINTRs), `raspi_ioctl.h` (our IOCTLs
  and structures; `image_cfg.h` includes it), the driver/app API headers, `dwcRegs.h` (unused,
  unverified). Shared code never hard-codes a peripheral address or bus offset: it uses these
  constants, so the same source builds for each BSP.
- `src/oal/oallib/` (shared): `init.c` (OEMInit, powers USB on: property tag 0x00028001, the
  legacy power channel only as fallback; the Pi 3 firmware does not answer that channel; sets the
  ARM to its maximum clock, `SetArmClockMax`: the firmware starts it at the minimum), interrupt,
  timer, debug, UART and IOCTL code. `src/oal/startup/startup.s` (per BSP): `StartUp` and
  `RaspiCpuWaitForInterrupt`. The OAL already maps a USB host SYSINTR to VideoCore IRQ 9.
- `src/kitl/` and `src/MyKitlCore/`: KITL over the PL011 UART (`kitlSerDrv.c`).
- `src/drivers/raspiBasic_ddi/`: original display driver (framebuffer through the mailbox), kept as a
  fallback. `src/drivers/vc4disp/`: its successor (see "Display driver" below).
- `src/bootloader/sboot`, `sloader`: bootloaders (not used when `IMGFLASH=1`).

## Boot and hardware facts learned so far
- SD card root (FAT32): `bootcode.bin`, `start.elf`, `fixup.dat`, `kernel.img`, `config.txt`
  (all generated into `<release dir>\sdcard` by the build; `config.txt` source is
  `platform/raspi/files/sdboot/config.txt`).
- `config.txt` needs `hdmi_force_hotplug=1` (display). No `init_uart_clock`: `OALUartInit`
  (`src\oal\oallib\uart.c`, called from `OEMInitDebugSerial`) asks the firmware for the UART clock
  (property tag `0x00030002`, clock id 2, via `GetBootClockRate` in `video.cpp`; fallback 48 MHz)
  and computes the PL011 divisors (48 MHz -> 26/3, 3 MHz -> 1/40; both verified 2026-12-02 on a
  Pi 1 Model B, with and without `init_uart_clock=3000000`). `startup.s` no longer touches
  the UART. The unused `sboot`/`sloader` bootloaders hard-code 26/3 (48 MHz).
- KITL runs over **UART0 (PL011)**: GPIO14 TX, GPIO15 RX, GPIO17 RTS, 115200 8N1, hardware flow
  control in Platform Builder. **Only with the catalog item `BSP_UART_KITL`** (choose-one with
  `BSP_UART_COM1`; see "UART0" below): without it a KITL image starts no transport. RTS is
  opt-in: `BSP_UART_RTS` (catalog item "GPIO17 mode: use as RTS for UART0") muxes GPIO17 and sets `CR_RTSEN`;
  without it GPIO17 is left alone (turn PB's flow control off). Verified: the serial log needs no
  RTS (transmit only); KITL without RTS works but its polled receive overruns the 16-byte FIFO
  now and then (`UART_readData Error! 86B`: `DR_OE` 0x800 + data byte; SerialRecv bad checksum,
  packet resent). There is no CTS (CTS0 would be
  GPIO16, the status LED). The README calls it "UART1" but the code uses UART0.
  `UART_readData Error! 500` means a baud-rate mismatch.
- KITL is on by default (`IMGNOKITL=1` disables it). The boot waits for Platform Builder.
- The image links at `0x80008000` when `IMGFLASH=1`. The whole `kernel.img` is resident RAM
  (about 25 MB for a Checked image). `NKLEN` is only a ceiling (`AUTOSIZE=ON` returns the unused
  part to RAM): 64 MB Release (`IF WINCESHIP`), 80 MB Debug/Checked (2026-11-26, verified).
  romimage pads `nk.nb0` to `ROMSIZE`; `mksdcard.ps1` writes `kernel.img` only up to
  `ROMHDR.physlast` (CE-on-iPod method; `BSP_NOTRIM=1` copies it whole).
- Main memory size (2026-11-22, verified): `OEMInit` (`init.c` `GetMainMemoryEnd`) sets
  `dwMainMemoryEndAddress` from the firmware "get ARM memory" property tag (`0x00010005`, via
  `OALMailboxPropertyTag` in `ioctl.c`), falling back to 128 MB if the query fails. The value must be
  exact: the kernel only shrinks it during its RAM probe, and VideoCore memory is real RAM the probe
  would accept. `config.bib` `RAM` ends at `0x88000000` as the baseline. Measured: Pi 1 Model B
  (256 MB) with `gpu_mem=32` -> RAM ends at ~`0x8E000000`, ~199 MB for CE (was ~103 MB); Pi Zero
  (512 MB) with default GPU memory -> ~422 MB. The `[OAL]` log line from `OEMInit` is not in the KITL
  log (KITL is not connected yet); confirm from the kernel's `Total Memory Sections` line.
  `gpu_mem=16` does not boot with only `start.elf`/`fixup.dat` on the card (LED 4 flashes). The
  firmware's cut-down `start_cd.elf`/`fixup_cd.dat` are left out on purpose: we need the GPU memory.
- Status (ACT) LED: heartbeat, 1 s on / 1 s off (`docs/statusled.md`). `OALLedInit` (`led.c`)
  picks it from the firmware board revision: GPIO16 active low (Pi 1 A/B), GPIO47 (B+/A+/Pi 2;
  active low on the Zero), GPIO29 (Pi 3 B+), toggled by the tick ISR; on the Pi 3 B it is
  firmware expander GPIO 130, toggled by `statusled.dll` (raspi2) through
  `IOCTL_HAL_MY_STATUS_LED` (`OALLedInit` lights it; the firmware leaves it off). Verified on
  the Pi 1 B and Pi 3 B (Pi 3: blinks from ~7.4 s, when device manager loads the driver, about
  a second before the desktop); the other boards come from the Linux device trees. Trap: the
  firmware answers the expander "set GPIO state" tag with the buffer OK but the tag response
  word 0; `led.c` counts that as success (`OALMailboxPropertyTag` alone says FALSE).
- Boot splash and display resolution (2026-11-23, verified): `OEMInitDebugSerial` asks the firmware
  for the physical display size (property tag `0x00040003`, `GetBootDisplaySize` in
  `src\Common\VidConDebugOut\video.cpp`) and allocates the framebuffer at that size. The query runs
  before the cache globals exist, so it uses the uncached RAM view `0xA0002800` and bus alias
  `0xC0002800` with no cache maintenance, and that works. `VID_WIDTH`/`VID_HEIGHT` are only the fallback. The
  desktop (`raspiBasic_ddi`) takes its mode from `GetVideoSettings`, so it runs at native resolution
  (verified on 1920x1080 and 1680x1050 monitors). `bootsplash.cpp` draws the splash: centred logo
  `splash.bmp` + marquee bar (`ldbar.bmp`/`ldfill.bmp`, animated from the Timer 3 tick ISR, stopped
  by `ddi.c` `SetMode`); in on-screen log mode (KITL / `BSP_USEVIDASDEBUGPORT=1`) only `splashsm.bmp`
  top-left, with the full-width console scrolling below it. The BMPs are uncompressed (`U`) FILES
  entries in `platform.bib`. `BSP_NOSPLASHBAR=1` (environment variable, no catalog item) leaves the bar
  out: makeimg only, the OAL draws no bar when its files are missing.

## Pi 2/3 BSP (`raspi2`) - working on a Pi 3: SD root, USB, Ethernet, apps, VideoCore
- **Read `docs/raspi2.md`.** BCM2836/2837, ARMV7 (Cortex-A7 / A53 in AArch32), test boards two
  Pi 3 Model B. Same memory map as raspi1 (512 MB RAM window, peripherals by
  `NKCreateStaticMapping`), peripherals at `0x3F000000`, card file `kernel7.img`. ARM RAM above
  512 MB is handed to the kernel as a RAM table entry (dynamically mapped, verified: 891 MB).
- `startup.s` leaves HYP mode (current firmware enters there), cleans the caches by set/way and,
  in serial-log images without KITL, prints `raspi2: StartUp in HYP` before the kernel runs.
- Cache library: our own ARMv7 `src\oal\cache` (CE's `oal_cache_arm.lib` decodes the ARMv6 cache
  type register; platform common never builds the TI OMAP ARMv7 one, `soc` is commented out).
- SD: `BSP_SDHOST_BCM` (bcmsdhost, below) or `BSP_SDHOST` as on raspi1, and `BSP_SDROOT`; the sample design uses ROM-only File
  System + Hive-based Registry for both BSPs. **`BSP_SDROOT` needs the hive registry** (boot
  phase 1); `platform.reg` sets the phase-1 `Flags` only under `FILESYS_FSREGHIVE`.
- USB: `BSP_USBHOST` (dwchci, `DmaBusOffset` 0xC0000000) and `BSP_ETHERNET` (smsc95xx, LAN9514)
  shared from raspi1; keyboard, mouse, flash drive and Ethernet verified on a Pi 3.
- UART0 and IR: `BSP_UART_COM1` (pl011ser, choose-one with `BSP_UART_KITL`) and `BSP_CIR` (cir)
  shared unchanged from raspi1; both verified on a Pi 3. The OAL takes the PL011 back from
  Bluetooth (GPIO32/33) in both UART modes. Switching the UART item needs `build -c` in `src\oal`
  and `src\kitl` (the mode is only a `CDEFINES` flag; a plain build keeps the old objects).
- Apps: the `src\apps` items (shared, one `dirs` file). Test apps sit under
  Applications\Testing in both catalogs.
- VideoCore (vchiq, vc4disp, vcaudio, `src\dshow`) shared; raspi2 registry uses the 0xC0000000
  bus alias for VCHIQ `BusOffset`, `SmemImportAlias` and vc4disp `DmaBusOffset`, vc4disp
  `DmaBlt` 0 (DMA fills verified, but the A53 fills 1.7x faster; the framebuffer is above
  512 MB, so its physical address comes from the OAL, never from masking the VA:
  `docs/display.md`), vchiq cache line 64 (`RASPI_CACHE_LINE_SIZE`). Verified on a Pi 3:
  vc4disp on HDMI and DSI, vcaudio HDMI + jack, H.264 hardware decode in the Media Player.
- **Trap (verified 2026-12-05): page tables must be cacheable on the A53.** With the kernel
  defaults (`dwTTBRCacheBits`/`dwPageTableCacheBits` 0: walks non-cacheable) the walker missed the
  kernel's PTE writes: every new process's main thread looped in `VMProcessPageFault` /
  `KC_VMDemandCommit` for seconds (boot stuck on the splash, `GetIdleTime` 0). raspi2
  `image_cfg.h` sets `RASPI_TTBR_CACHE_BITS` 0x48 / `RASPI_PAGE_TABLE_CACHE_BITS` 0x144 (inner and
  outer WB-WA) and `RASPI_PTE_UPDATE_BARRIER` (`OEMPTEUpdateBarrier`, cache `flush.c`); `init.c`
  applies them. TI's ARMv7 values (0x8/0x140) did not help. Which of the two is needed is untested.
- Trap (from documentation): cores 1-3 wait in the firmware's ARM stub at physical 0-0xFF, so
  `config.bib` must keep reserving `0x80000000`-`0x80001000` (`IRQSTACK ... RESERVED`).
- Pi 2 (Cortex-A7) and Pi 3 B+ (LAN7515 Ethernet) are out of scope: no boards to test on.

## Multi-core (SMP, raspi2) - working (2026-12-06)
- **Read `docs/smp.md`.** Catalog item "Multi-core (4 CPUs)" (`BSP_SMP`) sets the config.bib
  fixup `nk.exe:fOalMpEnable` (no OAL rebuild to switch). `src\oal\oallib\mp.c` (shared, active
  where `ARM_LOCAL_PA_BASE` is defined) + raspi2 `startup.s` `RaspiSecondaryStart`. Verified on a
  Pi 3: 4 CPUs, `cputest` speed-up 3.92.
- GPU interrupts (tick, all devices) stay on core 0; IPIs are mailbox 0 of the ARM local block;
  `MPCacheRangeFlush` IPIs the other cores (set/way and TLBIALL are core-local).
- Traps: disabling interrupts no longer excludes other code: shared OAL state that the core-0 ISR
  reads needs `Interlocked*` (DMB-bracketed once SMP runs) or `NKAcquireOalSpinLock`; a plain
  `volatile` flag that publishes data is not ordered across cores. The kernel pins
  `InterruptDone`/`Enable`/`Disable` to CPU 0 and calls the RTC functions under `rtccs`; it does
  not serialize `OEMIoControl` (our `ioctl.c` critical section does). No DMB intrinsic in VS2008
  ARM: `InterlockedExchange` on a dummy (`vchiq_ce_barrier`).

## USB host driver (`dwchci`) - working
- **Read `docs/usb.md` first** (architecture, verified facts, development log, remaining work).
  Source `src\drivers\dwchci` (`dwchci.dll` over the CE `hcd2lib`, `Drivers\BuiltIn\DWCUsbHost`).
  OS design needs `SYSGEN_USB`, `SYSGEN_USB_HID_CLIENTS`.
- Core 2.80a at `0x20980000`, `SYSINTR_USBHOST` = 17 (VideoCore IRQ 9), `DmaBusOffset` 0x40000000,
  60 MHz UTMI PHY. Control/bulk/interrupt pipes, hubs with split transactions; isochronous OUT
  for full speed devices (`cisoch.cpp`, packets sent by the OAL's ISR `oallib\usbisoch.c`, which then owns
  `GINTMSK`: an OAL change needs `src\oal` rebuilt), no isochronous IN. CE's `usbaudio.dll` (`SYSGEN_USB_AUDIO`) plays
  on a USB DAC through it; `voltray` makes it the default device when it is plugged in.
- Traps (details in `docs/usb.md`): check `DISCONNINT`/`CONNDET` against `HPRT0.CONNSTS`; splits only
  when the root port runs at HIGH speed (`m_fDoSplit` must not key off `ttContext`); **low speed
  behind a full speed hub is impossible on this core** (fails that device cleanly); stuck
  interrupt-IN channels must be halted turned to OUT; KITL costs ~30 ms per line, never log per
  transfer.

## Network boot and test automation - working on a Pi 3 B and a Pi 1 B
- **Read `docs/automation.md`** (the flow, everyday commands, setup, reference).
  `python utils\netboot.py raspi2 Checked --window 16` serves the build's `sdcard` folder; the Pi's
  card has `bootcode.bin` but no `start.elf`. The kernel loads at 2 MB/s.
- **`python utils\bench.py test raspi2 Release_Test --build bsp`** builds, boots and runs `cputest`,
  `memtest`, `--run "program args"` and a screenshot (2 min, exit code 0 = passed). The run's folder
  has `overview.png`: the HDMI output from power on, from the capture card (OBS must be closed).
- `python utils\bench.py boot raspi2 Release_Test` power cycles the Pi, serves the image, logs the UART to
  `temp/runs` and gives a verdict. It first shuts a running CE down through `testagent.exe`
  (`BSP_TESTAGENT`; `bench.py info|restart|pair|run|start|get|put|screenshot|keys|type|mouse`; from
  Git Bash with `MSYS_NO_PATHCONV=1`). `put` + `run` try a new exe without a new image.
  `--reset-registry` for that boot (`cmdline.txt`
  option `ce.resetreg`, OAL `cmdline.c`) after `platform.reg` changes. Settings in
  `utils/bench.conf` (gitignored, holds the plug's key: never commit or print it).
- `python utils\bench.py tone` plays test tones on the Pi and checks the capture card's analog line input
  (or `--sound hdmi`) for channels, pitch, gaps and lost samples.
- `python utils\vmbuild.py full raspi1 Release` builds in the VM while the user has
  `utils\vmbuild.bat` running there (`status` tells); also `bsp`, `dir <folder>`, `makeimg`. Use
  `bsp` (36 s, `full` takes 5 min) unless catalog items or OS components changed. Ask
  before building if the user may be using the IDE.
- Traps: no DHCP option 43 on the router (the Pi then asks the router for the files); after a
  network boot the LAN9514 needs a hardware reset or USB is dead (OAL `ResetUsedUsbHub`, Pi 3 B
  only). `OALLogSerial` cuts lines at 128 characters.

## SD card driver (`sdhcbcm`) - working, PIO only
- **Read `docs/sdhost.md` first.** Arasan eMMC (SDHCI) at `0x20300000`, GPU IRQ 62, thin PDD over
  the CE standard SD host MDD (`SDHCBase.lib`). SD card as the root file system: `docs/sdroot.md`.
- The capabilities register reads 0: the PDD synthesizes caps; base clock 200 MHz from the OAL
  (`IOCTL_HAL_MY_GET_EMMC_CLOCK`). `TimeoutClockFrequency` must be 25 MHz (the data timeout runs
  off SDCLK; 200 MHz overflowed the TC field to the minimum window). **SDHCI DMA cannot work** (the
  EMMC FIFO needs DREQ-paced external DMA): keep `DisableDMA=1`.
- **Build trap:** makeimg takes `platform.reg` from the flat release dir. Copy Files to Release
  Directory (`buildrel.proj`) copies `files\` from the BSP **and then** from the OS design's
  `cesysgen\platform\<bsp>\files`, so a stale sysgen copy overwrites the fresh one. After editing
  `platform.reg`/`.bib`, refresh the sysgen copy (a BSP build with sysgen, e.g. Build Solution) or
  copy the file into the release dir by hand, then makeimg; check the release-dir copy.

## SD card on the Broadcom SDHOST (`bcmsdhost`) - working, DMA
- **Read `docs/bcmsdhost.md`.** Catalog item `BSP_SDHOST_BCM` (choose-one with the Arasan's `BSP_SDHOST`,
  selected in the sample design for both BSPs); frees the Arasan for the Pi 3's SDIO Wi-Fi. Source
  `src\drivers\bcmsdhost` (shared), our own host driver directly under `sdbus`.
  `SYSINTR_SDHOST` = 24 (GPU IRQ 56 and DMA channel 8). As fast as the Arasan at 3 % CPU instead of 25 % (Pi 1: 25-30 % instead of 97 %).
- Traps: the largest clock divider (0x7FF, 195 kHz) loses commands, never go below 300 kHz; a multi block
  read ends in READDATA with a full FIFO (force data mode); CMD12 ends with the busy
  interrupt, a single block write with the block interrupt; `sdbus` never retries errors returned from
  the fast path (report them from the IST).

## Onboard Wi-Fi of the Pi 3 B and Zero W (`bcmwlan`) - working (2026-12-29)
- **Read `docs/bcmwlan.md`.** `src\drivers\bcmwlan` (shared; `BSP_BCMWLAN`): BCM43430 over SDIO on the Arasan
  (needs `BSP_SDHOST_BCM`), NDIS 6 Native Wi-Fi miniport `BCMWLAN1`; test app `wlantest` (`BSP_WLANTEST`).
  Loads only on a Pi 3 B and a Zero W (board revision check in `main.c`; `WL_ON` is expander GPIO 129 / GPIO41). 2.4 GHz only (the chip); open and WPA2-PSK verified, ~26 Mbit/s.
- Traps: the Arasan latches the card interrupt (disable and clear the status bit each time); `WlanSetProfile`/`WlanConnect`
  always return 5, the Connection Manager owns the profiles (`CmAddConnectionConfig`, entry named after the
  network); no `SYSGEN_WIFICPL` (makeimg fails).

## Display driver (`vc4disp`) - working
- **Read `docs/display.md`** (D0-D4, cursor, RawFrameBuffer, video overlay, planes, 32 bpp) and
  `docs/overlay.md` (the overlay escape for applications). Source `src\drivers\vc4disp`, catalog
  item `BSP_VC4DISP` (DDGPE, `SYSGEN_DDRAW`); `raspiBasic_ddi` stays as the fallback item.
- OAL allocates the framebuffer (16 bpp RGB565, or 32 bpp with `BSP_VID32`) at boot; `phFrameBase`
  in `IOCTL_HAL_DDI` is the uncached static VA. Native resolution from the firmware.
- Traps: DMA bursts hang/stripe the bus (fills only, burst 0); `VirtualCopyEx PAGE_PHYSICAL` of
  `AllocPhysMem` RAM double-frees pages - map driver RAM into a process with `VirtualAllocCopyEx`;
  **only one "Set plane" tag per mailbox message** works; the firmware framebuffer never shows a
  plane below it; HVS ARGB is premultiplied; the firmware's reply does not mean the HVS left the
  old buffer (reuse after a refresh).

## Display rotation - working (Pi 1 and Pi 3)
- **Read "Rotation" in `docs/display.md`.** `display_lcd_rotate` / `display_hdmi_rotate` in `config.txt`: the
  firmware turns the desktop, cursor and all planes and reports the turned size. The OAL (`disprot.c`) reads the
  angle; `dsitouch` and `usbtouch` turn their coordinates (`raspi_rotate.h`).
- Traps: with `lcd_rotate=2` the firmware turns the DSI touch itself, with `display_lcd_rotate` it does
  not; 90/270 at 1080p make plane updates take up to 100 ms and video slow on a Pi 1 (use 720p).

## Hardware video decode (VCHIQ / MMAL) - working (H1-H6)
- **Read `docs/hwdecode.md`.** `src\drivers\vchiq` (`BSP_VCHIQ`, `SYSINTR_VCHIQ` = 21), MMAL client
  `src\Common\vcmmal`, test app `src\apps\vdectest` (`BSP_VDECTEST`). H.264, MPEG-4 Part 2, H.263,
  MPEG-2 and VC-1 (WVC1) decode zero copy to the overlay; WMV3 does not decode.
- Traps: imported buffers must use the **L2-coherent `0x80000000` alias** (`SmemImportAlias`;
  `0xC0000000` gave stale input); `VCHIQ_ENABLE_DEBUG` must stay 1 (slot-zero layout);
  `MMAL_PARAMETER_EXTRA_BUFFERS` wedges the MMAL worker; one SMEM block goes on the RELEASED list
  **before** its FREE is sent; elementary streams are read in 64 KB chunks; the decoder does not
  answer EOS for VC-1/MPEG-4 (time out). MPEG-2/VC-1 need a firmware licence; the user's local
  `start.elf` patch must never be committed (`LICENCE.broadcom`).

## OpenGL ES 2.0 (`src\gles`) - working: windows, off-screen, Silverlight
- **Read `docs/opengles.md`.** `libEGL.dll` (Broadcom's client from Raspberry Pi userland + our CE
  layers, all state) and `libGLESv2.dll` (jump stubs) over `vchiq.dll`; the GL server is in
  `start.elf` (not in `start_cd.elf`). Items `BSP_GLES`, `BSP_XRPLUGIN_OPENGL`
  (Microsoft's Silverlight renderer on it), `BSP_GLXGEARS`, `BSP_GLESTEST` (`glestest`, `glesbench`,
  `slbench`, `gltest`).
- A window surface is a dispmanx plane above the desktop and video (`ce_window.cpp`): it covers menus and
  dialogs, and screenshots do not show it (use `bench.py capture`).
- `mksdcard.ps1` adds `gpu_mem_256/512=96` (Pi 1) and `gpu_mem_1024=128` (Pi 3) to `config.txt` with `BSP_GLES` (1080p video +
  OpenGL ES do not fit in the default: decoder `ENOSPC`). `glGetError` is answered locally when nothing can have failed; with the Silverlight
  renderer loaded, errors of drawing calls come up to a frame late.
- Traps: the firmware compiles shaders at link time (`GL_COMPILE_STATUS` is always 1); a process
  cannot end while a thread of it waits in `IOCTL_VCHIQ_MSG_RECV` (no `INFINITE` in background
  threads); unlimited window swaps make the firmware lose vc4disp plane updates (`SWAP_MIN_MS`); the
  DLLs' ordinals must stay Microsoft's; upstream files stay as unchanged as possible (list in `src\gles\README.txt`).

## DirectShow filters - in progress (2026-11-30)
- **Read `docs/dshow.md`** (state, what CE 7's splitters deliver, build traps, the open fdk-aac
  problem). Plan: `~/.claude/plans/vc4-dshow.md`. Source `src\dshow`. Items: `BSP_DSPROBE` (test
  only, nothing plays while it is in the image), `BSP_DSHOW_VCVDEC` (`vcvdec.dll`),
  `BSP_DSHOW_AACDEC` (`aacdec.dll` on the Fraunhofer FDK AAC library in `src\dshow\fdkaac`).
  Target player `ceplayer.exe` (CE 6 sample, source `Y:\CEPLAYER`). P0-P3 uncommitted.

## Power: idle, restart, shutdown (2026-11-21)
- **Idle:** `OEMIdle` (`src\oal\oallib\power.c`) does drain-write-buffer + CP15 WFI
  (`RaspiCpuWaitForInterrupt` in `startup.s`). It accumulates `curridlehigh:curridlelow` in 1 us
  system-timer counts, with `idleconv`=1000, so `GetIdleTime()` is in ms. Verified: builds, boots,
  and a power meter shows a small drop at idle.
- **Restart / shutdown (verified on a Pi 1 Model B):** both go through the PM watchdog block at
  `0x20100000`.
  - Verified: a file copied USB -> SD before Suspend survived the halt (checksum matched; the
    kernel logs `FSREG: Flushing registry` / `FSRAM: Flushing cached file data` before
    `Calling OEMPowerOff...`). Restart and Power off from `poweroff.exe` work. The board stays up
    when idle for more than 5 minutes.
  - `OEMPowerOff`'s own log line never shows: KITL is already powered down by then. The kernel's
    `Calling OEMPowerOff...` is the last line before the halt.
  - Registers: `RSTC` +0x1C, `RSTS` +0x20, `WDOG` +0x24, password `0x5A000000`; constants in
    `BCM2835.h`.
  - `OALRaspiWatchdogReset(fHalt)` arms `WDOG`=10 ticks and sets `RSTC` to full reset.
  - With `fHalt` it first ORs `0x555` (partition 63) into `RSTS`, so `bootcode.bin` halts instead
    of booting.
  - `IOCTL_HAL_REBOOT` -> `OALIoCtlHalReboot` (table flag `OAL_IOCTL_FLAG_NOCS`, never returns) =
    restart.
  - `OEMPowerOff` = halt, so **Suspend is the shutdown** on this BSP. The Explorer Suspend button is
    re-enabled in `platform.reg`, and `ACSuspendTimeout`/`BattSuspendTimeout` are set to 0 so the PM
    never suspends (halts) on idle.
- **Optional apps** (`src\apps`, always built, put in the image by a `BSP_` variable / BSP catalog
  item; only `poweroff.exe` has a desktop shortcut through `files\*.lnk` + `platform.dat`):
  - `idlemon.exe` (`BSP_IDLEMON`): CPU load / idle % / `GetIdleTime()`.
  - `poweroff.exe` (`BSP_POWEROFF`): resource dialog with Restart (`SetSystemPowerState`
    `POWER_STATE_RESET`, falling back to `IOCTL_HAL_REBOOT`) / Power off (`POWER_STATE_SUSPEND`) /
    Cancel.
- CE has no `FrameRect`. Use `Rectangle` with `NULL_BRUSH`.

## RTC (software clock, 2026-11-21)
- The Pi 1 has no battery-backed RTC. `src\oal\oallib\rtc.c` keeps the time from the 64-bit 1 MHz
  system timer (`CHI:CLO`, read hi/lo/hi): now = base `FILETIME` + (count - base count) * 10.
- The base is the image build date (`__DATE__`, 00:00), set lazily on first use (not in `OEMInit`).
  `OEMSetRealTime` moves the base. Nothing persists across reboots (user decision). It holds local
  time, as is usual in CE.
- Alarm: `OEMSetAlarmTime` stores a counter deadline. The Timer 3 tick ISR calls `OALRtcCheckAlarm`
  when it would otherwise return `SYSINTR_NOP`, and returns `SYSINTR_RTC_ALARM` (= 13,
  `SYSINTR_DEVICES`+5) once the deadline passes.
- Pattern from the stock `platform\common\src\common\rtc\timer\rtc.c`: `NKSystemTimeToFileTime` /
  `NKFileTimeToSystemTime` (declared in `nkexport.h` via `oal.h`) and `INTERRUPTS_ENABLE` around the
  64-bit state. `IOCTL_HAL_INIT_RTC` stays unregistered, because it would override the build-date
  base.
- The CE 7 tree from the VM is visible on the host at `Z:` (`public\`, `platform\`). Check values
  there instead of guessing.
  
## USB Ethernet driver (SMSC LAN9512, Pi 1 Model B) - working (2026-11-21)
- **Read `docs/ethernet.md` first.** Source `src\drivers\smsc95xx` (`smsc95xx.dll`): USB client for
  0424:ec00 and an NDIS 5.1 deserialized miniport in the same DLL. After attach it calls
  `NdisRegisterAdapter(L"SMSC95XX", L"SMSC95XX1")`; there is deliberately no `Linkage\Route`.
- MAC from the firmware through the OAL `IOCTL_HAL_MY_GET_MAC_ADDRESS` (property tag 0x00010003).
  Trap: an OAL change needs `src\oal` rebuilt (check `nk.map` for the new symbol), or the IOCTL is
  missing and the driver falls back to 02:52:50:69:00:01.
- Performance is CPU-bound (ARM1176). Release ~5.6 MB/s receive / ~3.8 MB/s send; Checked is about
  half (hcd2lib `CPhysMem` memsets every block in DEBUG). TX packs up to 8 frames per bulk-OUT
  transfer (`SMSC_TX_PACK_MAX`); dwchci DMAs bulk transfers directly into client buffers when the
  client passes a physical address (`fDirect` in `cpipe.cpp`). Never discard (invalidate) a 16 KB
  range before an IN: the OAL turns it into a whole-L1 invalidate per transfer.

## Analog audio (Pi 1 3.5 mm jack, PWM) - working (2026-11-22)
- **Read `docs/audio.md` first.** Source `src\drivers\pwmaudio` (`pwmaudio.dll`): our PDD
  (`wavepdd.cpp`) and PWM/DMA engine (`pwmhw.cpp`) under Microsoft's prebuilt wave MDD
  (`wavemdd.lib`, linked from the public tree, not copied). Catalog items "Audio: analog only (PWM,
  Pi 1 3.5 mm jack)" (`BSP_AUDIO`, for images without VCHIQ; choose-one with VideoCore audio) and
  `BSP_AUDIOTEST` (`src\apps\audiotest`); the OS design needs Waveform Audio (`SYSGEN_AUDIO`).
- Hardware (verified on a Pi 1 Model B): GPIO40 = PWM0 = **left**, GPIO45 = PWM1 = right (ALT0); PWM
  clock PLLD/2 = 250 MHz (**PLLD/1 = 500 MHz does not work**: FIFO never drains, jack buzzes); DMA
  channel 4 (DREQ 5) -> `SYSINTR_AUDIO` = 19 (GPU IRQ 20, OAL `intr.c`).
- **One FIFO word per PWM period** (channels alternate): `range = clock / (2 * rate)` = 2834 at
  44.1 kHz. `clock / rate` plays at half speed.
- CE 7's waveapi **software mixer** sits in front of the driver (every open is 44.1 kHz 16-bit
  stereo; several apps play at once). Hence a write-cursor ring (16 x 256 frames, finished blocks
  cleared to silence) and headers completed **on copy**; completing on play and padding blocks with
  silence made playback choppy.
- IST priority 110 (`Priority256`); at 251 KITL output during boot starved it. Registry `Dither`
  (0/1/2, default 2 = TPDF + noise shaping).

## VideoCore audio (`vcaudio`, HDMI + analog) - working (2026-12-01)
- **Read `docs/vcaudio.md` first.** Source `src\drivers\vcaudio`, catalog item "Audio: VideoCore
  (HDMI + analog)" (`BSP_VCAUDIO`, needs `BSP_VCHIQ`), choose-one with the PWM driver `BSP_AUDIO`
  (both drive the jack's PWM). Wave PDD over `wavemdd.lib` feeding the firmware's 'AUDS' service
  through `VCQ1:`; wire format `src\sharedinc\vcaudiodefs.h` (BSD userland header).
- Output: registry `Destination` 0 = our auto (default), 1 jack, 2 HDMI, re-read at every open;
  the control panel applet `src\apps\vcaudiocpl` (`vcaudiocpl.cpl`, shipped with the driver item)
  writes it. Auto asks the firmware's
  TV service (`tvsv.cpp`, 'TVSV' `GET_STATE`) at every open and tests only `VC_HDMI_HDMI` (0x08):
  the composite (SDTV) bits are set even while HDMI runs. The firmware's own dest 0 "auto" plays
  nowhere; never send it.
- Structure mirrors pwmaudio: a clock thread (`ClockMs`, 5 ms) replaces the DMA interrupt, raising
  the software SysIntr `SYSINTR_VCAUDIO` = 22 (no IRQ; accepted as a no-op in the OAL's `intr.c`).
  Traps: **never wake the MDD from inside an MDD call** (`WPDM_START` runs inside the mixer's
  `waveOutWrite`) and **never send to the firmware under the MDD lock**: CE's software mixer
  expects DMA-like, real-time-paced buffer returns and locks up otherwise (`SwMixer: WaitForBuffer
  failed` for ever). The firmware's byte count must run across streams (it still holds ~`QueueMs`
  of the previous sound).
- **Registry `Order` is hex** (vchiq `dword:28` = 40): vcaudio `dword:2C` loads after vchiq.

## USB Wi-Fi (`rtwlanu`, RTL8188EU / RTL8188FTV) - in development
- **Read `docs/rtwlanu.md`.** `src\drivers\rtwlanu` (`rtwlanu.dll`), catalog item `BSP_WIFI` (nested in
  `BSP_USBHOST` in bib/reg). USB IDs 0bda:8179 (8188EU), 0bda:f179 (8188FTV). SoftMAC chips.
  CE 7 needs an NDIS 6 Native Wi-Fi (ExtSTA) miniport (`SYSGEN_ETH_80211_NWIFI`).
- References: OpenBSD `rtwn.c`/`if_urtwn.c`/`r92creg.h` (ISC, both chips) and FreeBSD `sys/dev/rtwn`
  (BSD, 8188EU); Linux `rtl8xxxu` is GPL (documentation only).

## System information (`raspinfo`) - built, untested
- **Read `docs/raspinfo.md`.** `src\apps\raspinfo` (`raspinfo.exe`, tabbed dialog) and
  `src\apps\raspinfocpl` (`raspinfocpl.cpl`, launches the exe), catalog item `BSP_RASPINFO`. Board data
  through the new `IOCTL_HAL_MY_GET_BOARD_INFO` (OAL rebuild needed); firmware string via VCHIQ gencmd.

## DSI display touch and backlight (`dsitouch`, `dsibkl`) - working on a Pi 3 (2026-12-06)
- **Read `docs/dsidisplay.md`.** Both through the VideoCore firmware (it drives the display's
  I2C bus): `src\drivers\dsitouch` (`BSP_DSITOUCH`, touch stream PDD polling the buffer the
  firmware fills, tags `SET_TOUCHBUF`/`GET_TOUCHBUF`) and `src\drivers\dsibkl` (`BSP_DSIBACKLIGHT`,
  backlight MDD PDD, tag `SET_BACKLIGHT`) with the applet `src\apps\bklcpl` (Brightness).
- Traps: the touch driver lives under `HKLM\Drivers\Touch` (tchproxy loads it; under BuiltIn a
  failed load stalls GWES up to 2 minutes); `SYSGEN_TOUCH` without `SYSGEN_CURSOR` hides the
  mouse pointer; the BSP `.bat` no longer sets `BSP_NOTOUCH` (it kept tchproxy out of the
  first touch test); tchproxy is gated by `CE_MODULES_TOUCH` alone.

## USB HID multitouch (`usbtouch`) - working on a Pi 1 and a Pi 3 (2026-12-26)
- **Read `docs/usbtouch.md`.** `src\drivers\usbtouch` (`BSP_USBTOUCH`; with
  `BSP_DSITOUCH` too, it hands over to `dsitouch.dll` if that finds a panel at boot): one DLL that is both a HID client (`usbhid.dll`, `Drivers\HID\LoadClients\...\13_4`)
  and a touch stream PDD (`Drivers\Touch`, loaded also without a monitor). Tested with an ELO
  monitor (10 fingers, 5 per report). `LogTouches`=2 logs the descriptor and raw reports.
- Traps: every finger that is down must be in each sample set; feature reports need their report
  ID twice (`usbhid.dll` strips the first); IE ignores pinches unless `GestureCapabilities` has bit
  0x2 (`platform.reg` sets it with either touch driver).

## Consumer IR receiver (`cir`) - working (2026-12-02): capture, RC6/NEC decode, MCE keys
- **Read `docs/cir.md`.** Receiver module on GPIO18 (registry `Pin`; GPIO17 is UART0 RTS for
  KITL). OAL `src\oal\oallib\cir.c` timestamps edges in the ISR (GPIO bank 0, GPU IRQ 49,
  `SYSINTR_CIR` = 23) into a ring read by `IOCTL_HAL_MY_CIR`; driver `src\drivers\cir`
  (`BSP_CIR`, `CIR1:`) builds and decodes frames (`cirdecode.c`: RC6 0/6A/MCE, NEC/NECX/NEC32)
  and turns MCE remote buttons into keys (`cirkeys.c`, built-in map, registry `MceKeymap`=0
  turns it off; NEC has no key map); test app `src\apps\irtest` (`BSP_IRTEST`). CE 7 has no
  `WM_APPCOMMAND`: buttons without a VK send F13..F24.

## UART0: KITL/log or COM1 (`pl011ser`) - working (2026-12-02: echo and loopback, no RTS)
- **Read `docs/serial.md`.** Choose-one items (`Device Drivers\Serial`): `BSP_UART_KITL` (KITL /
  serial debug log; the sample design selects it) or `BSP_UART_COM1` (`src\drivers\pl011ser`,
  `COM1:`); neither = UART0 and GPIO14/15/17 untouched, no serial KITL. KITL wins if both are set.
  OAL defines `UART_MODE_KITL`/`UART_MODE_COM1` (`oallib\sources`); `kitl\init.c` returns FALSE from
  `OEMKitlStartup` without `UART_MODE_KITL` (`OEMInit` ignores it).
- COM1 interrupt: `SYSINTR_UART0` (16); the ISR masks GPU IRQ 57 at the controller when there are no
  KITL serial buffers (`pIntSerBuff`), `OEMInterruptDone` unmasks. Clock from the firmware through
  `IOCTL_HAL_MY_MAILBOX_PROPERTY` (tag `0x00030002` allowed).
- Traps: the PL011 TX interrupt fires only when the FIFO level crosses the trigger, so the IST polls
  `TXFE` (5 ms) while a write is active to complete it; no CTS (GPIO16 is the status LED).
  **Changing the UART item needs `src\oal` and `src\kitl` rebuilt** (verified 2026-12-02: a stale
  KITL-mode OAL plus the COM1 driver hung the boot; the boot line `UART0: <mode>` shows what the OAL
  was built for). Guards: OAL debug output skips a disabled UART; pl011ser refuses an enabled one.

## Reference code
CSUD (Chadderz's Simple USB Driver), Linux dwc2, FreeBSD dwc_otg and the USPi and Circle
projects all drive the USB controller. For the SD host, FreeBSD `bcm2835_sdhci.c`/`bcm2835_sdhost.c`
(BSD) and NetBSD `sdhc.c` (BSD) are the permissive references; Linux (`bcm2835.c`,
`sdhci-bcm2835.c`) and U-Boot are GPL (documentation only). Use them all as documentation.
**Check each licence before copying code into this BSP.**

## Debugging notes
- **OAL tick profiler** (`src\oal\oallib\pcsample.c`): the 1 ms tick ISR stores the interrupted PC
  and current thread ID in a 1024-entry ring; `IOCTL_HAL_MY_GET_PC_SAMPLES` (`raspi_ioctl.h`, kernel
  mode) copies it out. Sees threads toolhelp does not (a process still being created). Resolve
  kernel/OAL PCs with the section addresses in the release dir's `build.log` (`kernel.dll .text`,
  `nk.exe .text`) and `kern.map`/`nk.map`. No reader is checked in; write one into a driver or app
  when needed.
- Kernel debug output goes through KITL (`KITLOutputDebugString`, `RETAILMSG` and `DEBUGMSG`) to
  Visual Studio's Output window. Ask the user to save it to a file in the shared folder so
  you can read it.
- `build.log`, `build.err` and `build.wrn` are written next to the platform in the VM. Ask for
  them when a build fails. A single-directory `build` can fail only at the *copy to the flat
  release dir* step (`NMAKE ... U1077: 'if'`, no `LNK` lines) while the link itself reports
  `0 Errors`: an active **KITL connection holds a lock on the release-dir DLL**. Stop the
  KITL/debugger connection, then rebuild. Confirm by comparing the cesysgen target DLL timestamp
  (newer) with the one in `...\RelDir\raspi1_ARMV6_Checked\` (stale).
- `U1073: don't know how to make '...\cesysgen\oak\lib\<cpu>\<cfg>\oemmain.lib'` in `oalexe`:
  a BSP-only build (`blddemo -qbsp`: Build Current BSP and Subprojects, Sysgen BSP) ran after a
  catalog item or SYSGEN change. blddemo sees "Sysgen or _TGT setting's changed", cleans the
  whole `cesysgen` folder, but `-qbsp` only re-sysgens the platform, so the public sysgen output
  (`oemmain.lib`, ...) is gone. After changing items run a full Sysgen (or Build Solution); BSP-only
  builds are fine again once that has run.
