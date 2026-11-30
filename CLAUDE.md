# CEonPi: Windows CE 7 BSP for Raspberry Pi

## What this project is
A Board Support Package (BSP) that runs Windows Embedded Compact 7 (Windows CE 7) on the
Raspberry Pi 1 family (BCM2835, ARM1176JZF-S). It started as dboling's CodePlex project
`ceonpi`. The original author never shipped a working USB host controller driver.

**Goal:** get the Pi Zero (BCM2835, 512 MB, one micro-USB OTG port wired straight to the SoC)
booting this BSP, then write a USB host controller driver for the Synopsys DesignWare OTG
controller so keyboards, mice and USB Ethernet work.

## How we work (important)
- Claude Code runs on the host PC in a git clone of this repo. It can read and edit files but
  **cannot build or run anything**.
- The build happens in a Windows 7 VM (Platform Builder 7 + Visual Studio 2008 SP1) at
  `C:\WINCE700`. This repo is the contents of `C:\WINCE700\platform\raspi2`.
- The VM builds straight from this working tree (no commit or pull needed to test). The user
  builds, copies `kernel.img` to the SD card, boots the Pi and reports results (serial/KITL logs,
  photos of the screen, build logs, `bootlog.txt` in the repo root, which is gitignored).
- After every change, say exactly what to build, what to expect, and which log lines or
  behaviour confirm success. Prefer small, separately testable changes.
- **Only tested code gets committed** (since 2026-11-23). Leave changes uncommitted until the user
  reports a successful test, then commit when asked (feature work goes on a branch, e.g. `vc4-gpu`).
- Never claim hardware behaviour you have not verified. State assumptions plainly and say how to
  test them. If a register or bit is uncertain, say so.

## File rules (the build tools are old and fragile)
- Build-system and source files must use **CRLF** line endings and plain ASCII, with a trailing
  newline: `dirs`, `sources`, `makefile`, `sources.cmn`, `*.c`, `*.cpp`, `*.h`, `*.s`, `*.inc`,
  `*.def`, `*.bib`, `*.reg`, `*.dat`, `*.bat`. `.gitattributes` enforces this on checkout. Do not
  use tools that rewrite line endings, and check diffs for LF-only files.
- Never touch binary files (`*.bmp`, `*.suo`, `Thumbs.db`, the Pi firmware in `files/sdboot`).
- `build.exe` is the original 2009 binary and has crashed with heap corruption, so avoid
  exotic `sources` syntax, very long lines or non-ASCII characters.
- Do not change the memory map (`files/config.bib`, `INC/image_cfg.*`) without asking.

## Repository layout (under `raspi2/`)
- `raspi2.bat`: environment for the BSP. Sets `IMGFLASH=1` (kernel loaded from the SD card
  without a bootloader) and `BSP_NOTOUCH=1`.
- `files/`: `config.bib` (memory map), `platform.bib`, `platform.reg`, `PostMakeimg.bat`
  (runs `mksdcard.ps1`: builds `<release dir>\sdcard`, a complete card: everything in
  `files/sdboot` (Pi firmware, `LICENCE.broadcom`, our `config.txt`), `kernel.img` (`nk.nb0`
  trimmed) and the `initobj.dat` folders/shortcuts when `BSP_SDROOT=1`; copy its contents to a
  blank FAT32 card). The firmware must stay in the `sdboot` subfolder: makeimg merges every
  top-level `*.dat` in the release dir, and `fixup.dat` is binary (`.gitattributes` marks
  `files/sdboot` firmware as binary; the `*.dat` CRLF rule would corrupt it).
  `PostFmergeBib.bat` (runs `sdoffload.ps1`): with `BSP_SDOFFLOAD=1` drops the modules listed as
  `; SDOFFLOAD` in `platform.bib` from `ce.bib` before romimage; `mksdcard.ps1` puts them in
  `sdcard\Windows`. Helper scripts are Windows PowerShell 2.0 (the VM's version), run from
  `%_TARGETPLATROOT%\files` (not release-dir copies) with `-ExecutionPolicy Bypass`; write text
  files with `[IO.File]::WriteAllLines(..., [Text.Encoding]::Default)`, never `Out-File`/`>`
  (UTF-16 in PS 2.0). With the Microsoft "ROM-only File System" item (no `fsysram`) and
  `BSP_SDROOT=1`, the card is also the bootable volume: registry hives persist in the card's
  `\Windows\Registry` (OAL answers `IOCTL_HAL_GET_HIVE_CLEAN_FLAG` "keep"), and `config.bib`
  shrinks `FSRAMPERCENT` (both through `@CESYSGEN` conditions on `FILESYS_FSYSRAM`). See
  `docs/sdroot.md`.
- BSP drivers are opt-in catalog items (`raspi2/Catalog/raspi2.pbcxml`, 2026-11-23): `BSP_USBHOST`
  (dwchci), `BSP_ETHERNET` (smsc95xx, nested inside `BSP_USBHOST`), `BSP_SDHOST` (sdhcbcm, replaced our
  old opt-out `BSP_NOSD`), `BSP_AUDIO`, plus `BSP_USEVIDASDEBUGPORT` (OAL on-screen debug output for
  no-KITL images). Display drivers are two mutually exclusive items (`<ChooseOneGroup>`, Location
  `Device Drivers\Display`): `BSP_VC4DISP` (vc4disp) and `BSP_RASPIDISPLAY` (raspiBasic_ddi), replacing
  the old opt-out `BSP_NORASPIDISPLAY`; `platform.bib`/`.reg` let vc4disp win if both are set; with
  neither the image is headless (untested). `BSP_NODISPLAY` (standard, `common.bib`/`.reg`) stays the
  outer gate. `BSP_NOUSB` is a **standard** variable read by the public `common.bib`/`common.reg`
  (drops the whole USB stack), so keep it as an outer gate, never repurpose it. The sample design
  `RaspiCE/RaspiCE/RaspiCE.pbxml` selects the driver items in all three configurations.
  Core OS dependencies live in `raspi2/cebasecesysgen.bat` (`if "%BSP_X%"=="1" set SYSGEN_Y=1`,
  the stock IMX313DS pattern; cesysgen.bat calls it first in each pass). Tested 2026-11-23: a
  `<SysgenVariable>` on a BSP item does NOT make PB show or select dependencies.
- `src/INC/`: `BCM2835.h` (peripheral registers), `dwcRegs.h` (DesignWare OTG registers,
  unverified against hardware), `image_cfg.h/.inc`, `bsp_cfg.h`.
- `src/oal/oallib/`: `startup.s` (GPIO and UART setup), `init.c` (OEMInit, powers USB on through
  the mailbox), interrupt and debug code. The OAL already maps a USB host SYSINTR to VideoCore
  IRQ 9.
- `src/kitl/` and `src/MyKitlCore/`: KITL over the PL011 UART (`kitlSerDrv.c`).
- `src/drivers/raspiBasic_ddi/`: original display driver (framebuffer through the mailbox), kept as a
  fallback. `src/drivers/vc4disp/`: its successor (see "Display driver" below).
- `src/bootloader/sboot`, `sloader`: bootloaders (not used when `IMGFLASH=1`).

## Boot and hardware facts learned so far
- SD card root (FAT32): `bootcode.bin`, `start.elf`, `fixup.dat`, `kernel.img`, `config.txt`
  (all generated into `<release dir>\sdcard` by the build; `config.txt` source is
  `files/sdboot/config.txt`).
- `config.txt` needs:
  - `hdmi_force_hotplug=1` (display).
  - `init_uart_clock=3000000`. The BSP hard-codes the UART divisors (integer 1, fractional 40,
    in three `startup.s` files) for a 3 MHz UART clock. Current firmware defaults to 48 MHz. For
    that clock the divisors would be 26 and 3.
- KITL runs over **UART0 (PL011)**: GPIO14 TX, GPIO15 RX, GPIO17 RTS, 115200 8N1, hardware flow
  control in Platform Builder. The README calls it "UART1" but the code uses UART0.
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
  `gpu_mem=16` does not boot with only `start.elf`/`fixup.dat` on the card (LED 4 flashes; probably
  needs the cut-down `start_cd.elf`/`fixup_cd.dat`, untested).
- Status LED is GPIO16, which is not the Zero's activity LED.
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
  entries in `platform.bib`.

## USB driver: current state
- **No driver source exists in this repo.** `platform.reg` references `dwchci.dll`,
  `simpusb.dll` and a placeholder for the SMSC LAN95xx Ethernet chip (VID 1060 / PID 60416), but
  none of it is built. In `platform.bib` the `uhci.dll` and `ehci.dll` lines are commented out.
- Present: `INC/dwcRegs.h`, the OAL interrupt hook, the mailbox USB power-on, and the USB block
  base address `0x20980000`.

## USB driver: progress (2026-11-15)
- **Read `docs/usb.md` first.** It documents the driver's current state, architecture, verified
  hardware facts, the low-speed-behind-a-FS-hub limitation and the remaining work / future goals.
- Driver source is `src/drivers/dwchci` (`dwchci.dll`, links the CE `hcd2lib`, loaded from
  `Drivers\BuiltIn\DWCUsbHost`). The milestones M0-M5 replace steps 2-4 below: after
  root-port bring-up the driver plugs straight into the CE USB stack.
- The OS design needs catalog items `SYSGEN_USB` and `SYSGEN_USB_HID_CLIENTS`. Each build
  configuration is sysgen'd separately. Use **Debug**: Release has `IMGNOKITL=1`.
- M1 done and verified on a Pi Zero (register dump at driver load):
  - `MmMapIoSpace(0x20980000)` works from a kernel-mode driver.
  - `GSNPSID=0x4F54280A` (core 2.80a), `GHWCFG2=0x228DDD50` (internal DMA, UTMI+ HS PHY,
    dedicated FS PHY, 8 channels, dynamic FIFO), `GHWCFG3=0x0FF000E8` (FIFO depth 4080 words),
    `GHWCFG4=0x1FF00020` (8-bit UTMI, so 60 MHz PHY clock; no descriptor DMA).
  - State left by the firmware: `GUSBCFG=0x20402700` (force-host already set), host mode,
    `HCFG=1`, `HFIR=48000`, `HPRT0=0` (port not powered), FIFO reset sizes RX 4096, NP TX 256,
    periodic TX 512.
- M2 done and verified on a Pi Zero: core reset, forced host mode, host init, port power and the
  OAL interrupt path (`SYSINTR_USBHOST` = 17) all work. Full, low and high speed devices are
  detected with the right speed; `HFIR` is 59999 (FS/LS) or 7499 (HS) at the 60 MHz PHY clock.
  Observed: the core raises `DISCONNINT` around a port reset while the device is still
  connected, and `CONNDET` can re-latch from contact bounce, so both must be checked against
  `HPRT0.CONNSTS`.
- M3 done and verified on a Pi Zero: `CDwcHcd` (root hub virtuals, IST, channel table) in
  `cdwchcd.cpp`, control pipes in `cpipe.cpp`, PDD in `system.cpp`. A mouse (045e:00cb) and a
  keyboard (17ef:60ba) both enumerated (descriptor read from addr 0, re-read from addr 1, real
  VID/PID), confirming the control-pipe path and `DmaBusOffset=0x40000000`.
  `HCD_SUSPEND_ON_REQUEST` is deliberately not used (no `SuspendHC` support).
- M4 tested: bulk and interrupt pipes in `cpipe.cpp` (`CreateBulkPipe`/`CreateInterruptPipe`
  return a `CDwcPipe`). Bulk reuses the control data-stage machinery with a per-pipe data
  toggle; interrupt pipes add a start-of-frame scheduler (`SofWaiterAdd/Remove` in `cdwchcd.cpp`,
  `EnableSof/DisableSof` and `CurFrame/FrameReached` in `dwccore.h`) that re-polls one
  `bInterval` apart on NAK/overrun. Single keyboard and mouse work. A composite device
  (Logitech Bolt 046d:c548, Microsoft 045e:0800 - both composite wireless receivers with
  several interrupt-IN endpoints) enumerated and delivered data, but exposed a disconnect wedge:
  once the device is gone the core cannot drain the periodic request queue, so polling channels
  will not halt (`CHENA` stuck), which jams the host (port will not re-enable, next device will
  not enumerate). `CDwcCore::DisableAllChannels` reports the stuck count and `HandleDisconnect`
  recovers by re-running `HostInit` + `EnableInterrupts` (a core reset) whenever any channel is
  stuck. Retest pending. Isochronous pipe creation still returns NULL.
- Split transactions (hubs): control + bulk splits (Step 2) **verified** - FS and LS devices
  enumerate behind a HS hub (`dwctt.h`/`dwctt.cpp` `CDwcTt`, one per TT via `AddedTt`; HCSPLT bits
  in `dwc2reg.h`; split fields in `DWC_CHANNEL_SETUP`/`ChannelStart`; `CDwcPipe::OnSplitInterrupt`
  SSPLIT/CSPLIT machine). HS mass storage behind a hub also works. Verified trap:
  `m_fDoSplit` must **not** key off `ttContext`, which hcd2lib leaves NULL during the addr-0
  enumeration of a device behind a hub; it is `!fIsHighSpeed && bHubAddress != 0 && root port is
  HS`. The root-port-speed gate matters: a FS/LS device behind a **full speed** hub (e.g. a Dell
  keyboard with a built-in FS hub) has **no TT** - the whole tree below a FS top-level hub is
  full/low speed and the hub is a plain repeater. Splitting to it puts malformed SSPLIT/CSPLIT
  tokens on the wire and the core disables the babbling FS root port (observed as a reset loop
  when a LS mouse is plugged into such a hub). Splits apply only when the root port negotiated
  HIGH speed, the only case where a HS hub's TT exists; otherwise the core drives the device
  directly (low speed uses PRE preambles via HCCHAR.LSPDDEV), as for a device on the root port.
  Root-port devices report hub 0. For split
  transactions the HCCHAR `MULTICNT` field is the error/retry count: 3 for interrupt/isoc, 1 for
  control/bulk (dwc2 `hcd.c:1239`), already in `ChannelStart`.
- **Hardware limit - low speed behind a full speed hub is not supported.** The BCM2835 core has a
  dedicated full speed PHY plus a UTMI+ high speed PHY (`GHWCFG2=0x228DDD50`: HS PHY=UTMI, FS
  PHY=dedicated). In that configuration the core **cannot generate low speed PRE packets while the
  root port runs at full speed**, so a low speed device behind a full speed hub is unreachable -
  the dwc2 driver refuses it (`hcd.c dwc2_hcd_urb_enqueue` returns `-ENODEV` for
  LS + dedicated-FS-PHY + UTMI-HS-PHY + full-speed root port). We did the opposite and programmed
  the channel, so the core put a low speed token on the FS bus, the device babbled and the core
  disabled the root port - a reset loop that took down the hub and every device on it (observed
  when a LS mouse is plugged into a Dell keyboard's built-in FS hub). `CDwcCore::LowSpeedUnreachable`
  detects the condition and `CDwcPipe::IssueTransfer` fails the transfer cleanly
  (`USB_DEVICE_NOT_RESPONDING_ERROR`), so only that one device fails to enumerate while the rest of
  the bus stays up. A low speed device behind a **high speed** hub (root port at HS) still works via
  splits; a low speed device **on the root port** still works (root port negotiates LS). Only
  low-speed-behind-a-FS-hub is impossible on this silicon.
- Interrupt splits (Step 3) tested on hardware: HID behind a hub delivers input (`split interrupt
  pipe ep 0x8x alive`). `CDwcTt::Reserve/Release` gives each periodic split pipe a start microframe
  from a coarse per-microframe byte budget; `OpenPipe` reserves it (releases in `ClosePipe`);
  `ScheduleNextInterval` aligns the start-split to that microframe; and the interrupt-split
  handshake paths wait one poll interval (not an immediate retry) when the endpoint has no data, so
  an idle HID endpoint does not hammer the TT. Behind a HS hub `HFNUM` counts microframes, so a
  FS/LS interrupt interval is `bInterval * 8`. Full plan in `~/.claude/plans/lucky-bouncing-frog.md`.
- Behind-hub disconnect fix: unplugging a HID device from a hub raises no root-port `DISCONNINT`,
  so the `HandleDisconnect` reset-recovery never runs; teardown goes through `AbortTransfer` ->
  `AbortOne` -> `ChannelForceOff`. `ChannelForceOff` must halt a busy interrupt-IN channel the
  same way `DisableAllChannels` does (turn it to OUT, `EPDIR=0`, with `CHENA|CHDIS`, then wait),
  or the stuck channel jams the periodic request queue and all interrupt transfers die while bulk
  (non-periodic queue) keeps working - observed as HID that never recovers after a hub unplug.
- Design facts worth keeping: hcd2lib calls `AddedTt` for a full/low speed device on the root
  hub too, because the root hub is declared high speed; pipes with hub address 0 need no split.
  The device address comes with each `IssueTransfer`, not with pipe creation. Client callbacks
  run outside the controller lock.
- DMA bus address offset (`DmaBusOffset` = `0x40000000`) is verified by M3.
- KITL serial output costs about 30 ms per line, so do not log per transfer attempt.
- The old boot-log line `OEMInterruptEnable: ERROR enabling unknown SysIntr=11` was the kernel
  enabling `SYSINTR_IST_BGT` (`nkintr.h`: `SYSINTR_DEVICES`+3). `intr.c` now accepts every
  kernel-defined SYSINTR below `SYSINTR_FIRMWARE` (except `RESCHED`) as a software no-op
  (`IsSoftwareSysIntr`, same pattern as the VM tree's `platform\ipod6g`).

## USB driver plan
1. Root port only. Power on, core reset, host init, port power and reset, detect connect and
   speed. Log everything through KITL debug output.
2. Enumerate one device with control transfers on one channel.
3. Interrupt-IN transfers for a HID keyboard.
4. Integrate with Windows CE's USB host stack as a proper host controller driver. Inspect the CE 7
   sample controller drivers under `C:\WINCE700\public\common\oak\drivers\usb` and verify the
   real folder names and interfaces there. Do not guess the HCD interface.
5. Hubs and split transactions, then a USB Ethernet class driver.

Known traps: the DWC OTG controller needs split transactions for low and full speed devices
behind a high-speed hub. DMA needs bus addresses, not CE physical or virtual addresses, so
check how the display driver passes addresses to the GPU. Cache coherency matters on the
ARM1176.

## SD card storage driver (goal: mount the SD card as a FAT volume in CE)
- Plan/decision: drive the **Arasan eMMC (SDHCI)** controller at `0x20300000` (GPU IRQ 62) and
  reuse the CE standard SD host MDD `SDHCBase.lib` (`CSDHCBase`/`CSDHCSlotBase`, under
  `public\common\oak\drivers\sdcard\SDHCDrivers\SDIOStdHC\base`); write only a thin BCM2835 PDD, a
  sibling of the shipped `pci` PDD. Not the Broadcom SDHOST (`0x20202000`, IRQ 56), which has no
  datasheet and no MDD. Driver source is `src\drivers\sdhcbcm` (`sdhcbcm.dll`). DMA from the start
  (the MDD has SDMA + 32-bit ADMA2 built in). Full plan: `~/.claude/plans/typed-weaving-flame.md`.
- **M0 done and verified on a Pi Zero** (probe driver, register/GPIO dump at load):
  - `MmMapIoSpace(0x20300000)` works from a kernel-mode driver.
  - `HOST_VERSION=0x9902` (spec-version field 2 = SDHCI 3.00, vendor 0x99).
  - `PRESENT_STATE=0x1fff0000`: card inserted, state stable, detect signal, write-enabled, all
    CMD/DAT lines idle-high. The card is on the Arasan.
  - GPIO 48-53 function-select = **ALT3** (`GPFSEL4=0x3f209809 GPFSEL5=0x00000fff`), which routes
    those pins to this controller. So the firmware wired the SD card to the Arasan; no pin re-route
    or `config.txt` change is needed.
  - **`CAPABILITIES`=0x00000000 (both words).** The BCM2835 Arasan does not implement the SDHCI
    capabilities register (Linux `SDHCI_QUIRK_MISSING_CAPS`; FreeBSD `bcm2835_sdhci` hardcodes caps
    and reads the clock from the mailbox). Consequence for M1: the MDD reads caps in
    `CSDHCSlotBase::Init` to derive base clock, DMA mode, Vdd windows and max block length, so the
    PDD must **override `GetCapabilities()` to synthesize caps** and **supply the base clock from
    the VideoCore mailbox** (the OAL has only the simple power mailbox; the property-tag query must
    be done driver-side, modelled on `src\bootloader\sloader\PropTest.cpp`). FreeBSD's
    `bcm2835_sdhci.c` (BSD) has the exact synthesized caps and the clock query to copy.
- **M0.5 done and verified on a Pi Zero.** Rather than a driver-side mailbox, the base clock is
  read through a new OAL IOCTL `IOCTL_HAL_MY_GET_EMMC_CLOCK` (`ioctl.c` `OALIoCtlHalGetEmmcClock`):
  the VideoCore "get clock rate" property tag for the EMMC clock, via the OAL's mailbox and the
  shared 0x2000 buffer (clean-before / invalidate-after for ARM<->VideoCore coherence; the buffer's
  cached VA 0x80002000 doubles as the bus address, as the framebuffer path does). The probe reads it
  with `KernelIoControl`. Result: **EMMC base clock = 200000000 Hz (200 MHz)** - this is
  `BaseClockFrequency` for M1.
- **M1 done and verified on a Pi Zero** (PIO path; `DisableDMA=1`). The PDD
  (`src\drivers\sdhcbcm`, prefix SHC) over the CE standard MDD brings the stack up: card
  enumerates through `sdbus`/`sdmemory`, the partition mounts and a **Storage Card** volume is
  browsable with file read/write. Verified on both a 1 GB SDSC card (`Profile=SDMemory`,
  NumSectors=2010112) and a 4 GB SDHC card (`Profile=SDHCMemory`, high capacity, NumSectors=7736320).
  - **Data-timeout-clock trap (the one real bug found in M1).** The Arasan's data-timeout counter
    runs off **SDCLK**, not a separate TMCLK (FreeBSD `bcm2835_sdhci`:
    `SDHCI_QUIRK_DATA_TIMEOUT_USES_SDCLK` + `SDHCI_QUIRK_BROKEN_TIMEOUT_VAL`). `TimeoutClockFrequency`
    was first set to the 200 MHz base clock; the MDD then computes a Timeout Control value of `0x10`
    to hit its 2.7 s target, which **overflows the 4-bit TC register field to 0** (the minimum
    ~41 us window). A fast card returns data inside 41 us (the 1 GB SDSC card mounted), but a slower
    4 GB SDHC card fails **every** data transfer with a Data Timeout (`ERROR INT STATUS=0x10`,
    CMD6/CMD17), so the MBR cannot be read and the volume will not mount. Fix: set
    `TimeoutClockFrequency` = 25 MHz (`0x017D7840`, the SD data clock) in `platform.reg`; the MDD then
    computes TC `0xD` (log line `Using timeout control value of 0xd`) - in range, real window ~2.7 s.
    `BaseClockFrequency` stays 200 MHz (it drives the clock divider: 25 MHz data clock, 781250 Hz ID
    clock). The ID clock is out of spec (wants <=400 kHz; 8-bit divider caps the minimum); both cards
    tolerate it - revisit with the SDHCI-3.0 10-bit divider in M3.
  - **Build trap (bit us twice).** `makeimg` builds the image registry from the copy of
    `platform.reg` in the **flat release dir**; it does **not** refresh it from the platform tree. A
    `platform.reg` edit needs **Copy Files to Release Directory** (or a manual copy into
    `...\RelDir\raspi2_ARMV6_Debug\`) **before** `makeimg`, or the stale value is baked in. Confirm by
    the `timeout control value of 0x..` log line changing. (Same lesson as the M1 SD-DLL packaging.)
- **M2 (DMA) attempted and abandoned - built-in SDHCI DMA does not work on this silicon.**
  The shipping SD driver is **PIO only** (`DisableDMA=1`); the card mounts and reads/writes reliably.
  Do not re-enable `DisableDMA=0` expecting it to work.
  - What was tried: a `CSDHCSlotBcmSDMA` subclass (swapped in via an overridden `HandleInsertion`)
    that biased the MDD's page physical addresses to VideoCore bus addresses before the SDMA System
    Address register write, plus enabling the OAL `IOCTL_HAL_GET_CACHE_INFO` handler (see below).
  - What happened: the address translation was verified correct (`bus0 = pa0 + offset`), but the
    first multi-block DMA read **hangs** - the engine arms and the command issues, yet no SDMA
    boundary or Transfer Complete interrupt ever fires and no data moves. Tried both the
    `0x40000000` (L2-coherent) and `0xC0000000` (uncached) bus aliases; identical hang, so it is not
    addressing or cache coherency.
  - Root cause: the BCM2835 Arasan's EMMC FIFO needs **DREQ flow control**, which the controller's
    built-in SDMA (and ADMA2) master does not provide. FreeBSD `bcm2835_sdhci.c` and the Linux
    drivers therefore **never use SDHCI SDMA/ADMA2**; they drive SD data through the **external
    BCM2835 DMA engine** (DREQ-paced, `BCM_DMA_DREQ_EMMC`), with PIO for sub-block transfers. The CE
    standard MDD only knows built-in SDMA/ADMA2, so it cannot drive DMA on this controller at all.
  - **Future DMA path (not done):** integrate the external BCM2835 DMA engine (the DREQ-paced
    controller behind `src/INC/DMA.h`) and feed the SD data path directly, bypassing the MDD's
    transfer machinery - the CE equivalent of FreeBSD's `SDHCI_PLATFORM_TRANSFER` hooks (which the
    MDD does not expose). This is a milestone in its own right.
  - **Kept from the M2 work:** the OAL now answers `IOCTL_HAL_GET_CACHE_INFO`
    (`src\oal\oallib\ioctl.c`, the handler line was commented out) via the common
    `OALIoCtlHalGetCacheInfo` over `g_oalCacheInfo`. It was broken (returned FALSE -> `CeGetCacheInfo`
    failed), which a future DMA path would need; it is harmless to PIO.

## Display driver: vc4disp (started 2026-11-23)
- `src\drivers\vc4disp` (`vc4disp.dll`, class `Vc4GPE`, GPE based) replaces `raspiBasic_ddi` step by
  step; the old driver stays as the fallback catalog item.
- How both work today: the OAL allocates the framebuffer at boot (`InitVideoSystem`, 16 bpp =
  `VID_BITSPP`) and describes it as the single mode of `IOCTL_HAL_DDI` (`src\oal\oallib\ddi.c`). The
  `phFrameBase` field carries the **uncached static VA** (`0xA0000000 | pa`), not a physical address.
  `DDHAL_COMMAND_SET_MODE` only stops the on-screen console/splash; `SetPalette`/`Power` are stubs.
  All drawing is GPE software emulation with a software cursor.
- **D0 done and verified (2026-11-23, Pi 1 Model B):** vc4disp loads and boots to the desktop; log
  line `vc4disp: mode 1 1920x1080 16 bpp stride 3840 fb 0xae7fe000` (GWES passes the OAL's `modeId`
  1, which the OAL ignores; `fb` is the uncached `0xA...` view as expected).
- **D1 done and verified (2026-11-23, Pi 1 Model B):** GDI draws through the cached static view
  (`0x8...`, the OAL address table maps all 512 MB) and `FlushRect` cleans the D-cache over the touched
  rows after each blit (`BltComplete`, dst rect), line (bounds + 1 px) and cursor draw/erase. Registry
  `CachedFrameBuffer` (default 1, 0 = old uncached). UI renders correctly. `gdibench.exe`
  (`src\apps\gdibench`, `BSP_GDIBENCH`) at 1920x1080x16, uncached -> cached, kpix/s: Fill 21430 ->
  46071, Invert 1635 -> 2146, Scroll 40135 -> 80575, Text 5022 -> 5609, Upload 36714 -> 43319,
  Readback 21779 -> 40546.
- GPE emulation fast paths at 16 bpp (`public\common\oak\drivers\display\emulrotate\ebbltsel.cpp`
  `EmulatedBltSelect16`): BLACKNESS/WHITENESS, solid PATCOPY, text (0xAAF0), same-format SRCCOPY/SRCAND/
  SRCPAINT/SRCINVERT, 1/4 bpp -> 16 copies. Everything else (DSTINVERT, format conversion `pConvert`
  e.g. 24/32 bpp DIB -> screen, stretch, transparent, alpha) falls to the generic per-pixel path:
  ~2 Mpix/s (the Invert result), i.e. ~1 s per full 1080p screen. Measured with the extended gdibench
  (D1 driver, kpix/s): Up565 42839, Up24 2055, Up32 1862, Stretch 1659, Transp 1767, AlphaC 1003,
  AlphaP 740 - this is why IE7 takes ~1 s to paint a page.
- `GPE::EmulatedBlt` (`gpe\swblt.cpp` `SelectBlt`) already tries three libraries inside `gpe.lib`:
  `FastBltSelect` (`emulrotate\fastblt.cpp`: 32->565 copy, 32->565 and 16->16 alpha, 16->16
  transparent, ...), `EmulatedBltSelectNN`, and GenBlt (`genblt`, a run-time blit code generator; it
  skips alpha and transparent). **`FastBltSelect` returns at once unless the global `g_fUseFastBlt`
  (C++ `?g_fUseFastBlt@@3HA`, default FALSE, nothing in the public tree sets it) is TRUE**; the driver
  sets it (registry `FastBlt`). GenBlt's ARM generator is compiled only under `USE_GENERATED_BLTS`
  (`cpulibs\arm\genblt_cpu\genblt_arm.cpp`); whether the shipped lib has it is unknown, so the driver
  logs `g_CpuFuncs.pfnPCodeToCpuCode`. GPE fills a surface's mask palette (`FormatPtr()`) from the
  XLATEOBJ on first use (`ddi_if.cpp` `SetSurfaceFormat`), which the 565 checks rely on.
- **FastBlt measured (2026-11-23, Pi 1 Model B):** log `vc4disp: FastBlt on, GenBlt code generator off`
  (the shipped ARMv6 GenBlt has no code generator). kpix/s off -> on: Stretch 1659 -> 11943, Transp
  1767 -> 20525, AlphaC 1003 -> 5954, AlphaP 740 -> 3862. Up24/Up32/Invert unchanged (no FastBlt
  routine; FastBlt's 32->565 copy wants a source with an alpha mask, plain 32 bpp DIBs lack one), so
  `vc4blt.cpp` adds the driver's own 24/32 bpp -> 565 copies and 16 bpp DSTINVERT (registry
  `DriverBlt`), gated by probing GPE's colour converter with known colours (`ConverterIs888To565`).
- **DriverBlt verified (2026-11-23, Pi 1 Model B):** kpix/s before -> after: Up24 2082 -> 16023, Up32
  1882 -> 13290, Invert 2145 -> 26607. gdibench's three source tiles (565/24/32 bpp) match, UI and
  IE7 render correctly, IE7 paints pages much faster. Remaining: some lag between mouse-wheel scroll and
  the screen update in IE7 (not investigated).
- **D3 hardware cursor verified (2026-11-23, Pi 1 Model B):** OAL `IOCTL_HAL_MY_MAILBOX_PROPERTY`
  (`ioctl.c` `OALIoCtlHalMailboxProperty`, code in `image_cfg.h`) sends a caller-built list of property
  tags (only `0x0004xxxx` frame buffer and `0x00008010/11` cursor tags, max 1 KB) through the shared
  mailbox buffer. `vc4cursor.cpp` converts CE's AND/XOR masks to 32 bpp ARGB in an uncached
  `AllocPhysMem` buffer and passes its **bus address `0xC0000000 | pa` (works)** to Set cursor info
  (`0x00008010`: w, h, unused, ptr, hotX, hotY; response 0 = valid), then Set cursor state (`0x00008011`:
  enable, x, y, flags=1 framebuffer coords) on every `MovePointer`. 32x32 shapes accepted; arrow, I-beam
  and wait cursors look right; arrow tip and I-beam hotspot both match where clicks land, so (x, y) in
  Set cursor state is the hotspot position. AND=1/XOR=1 (invert) pixels are
  drawn black. Registry `HwCursor` (default 1); any rejected call logs and falls back to the software
  cursor. Log: `vc4disp: hardware cursor on (32x32, hotspot 0,0, image at bus 0xc1854000)`.
- **D4 DMA blits (in progress, 2026-11-23):** `vc4dma.cpp`, DMA channel 5 (`DISP_DMA_CHANNEL`,
  `SYSINTR_DISPDMA` = GPU IRQ 21 in the OAL), one control block per row, fills and screen-to-screen
  copies >= `DmaMinPixels`. Firmware "get DMA channels" (tag `0x00060001`) returns **`0x7ff5`** on the
  Pi 1 B (Linux's DT mask is `0x7f35`). **Burst length is critical (verified):** 128-bit transfers with
  `DmaBurst`=8 lost the HDMI signal as soon as the desktop was filled (bus offset `0x40000000`; no DMA
  error, firmware still answered mailbox calls) or hung the whole system on the first fill
  (`0xC0000000`, heartbeat LED stopped). `DmaBurst`=0 with `0x40000000` works: fills land in the right
  place, `solidColor` is already RGB565 (desktop `0x3b74`, taskbar `0xef5b`). Code defaults: `DmaBlt` 0,
  `DmaBurst` 0. Measured with burst 0 (gdibench kpix/s, CPU -> DMA): **Fill 45393 -> 68157 (1.5x)**,
  **Scroll 81138 -> 52432 (slower)**; a copy has to read every beat and single transfers cannot hide
  the read latency. So copies stay on the CPU unless registry `DmaCopy`=1 (default 0); worth retrying
  with `DmaBurst` 2 or 4 (8 broke the bus). Verified with `DmaCopy`=0: Fill 68517 (DMA), Scroll 80151
  (CPU). **`DmaBurst`=2 did not hang**, but fills came out as vertical stripes (8 px colour, 8 px black):
  within a burst the engine reads consecutive source addresses even with `SRC_INC` off, so the fill
  pattern is now 256 bytes (16 beats x 16 bytes) of the colour. With that fixed, **`DmaBurst`=2 hung the
  whole system** on the 6th fill, right after `PWMAUD: open` (audio DMA channel 4 starting). Bursts are
  unsafe on this silicon in our setup (cause unproven: misaligned wide bursts, or two channels
  contending); burst 0 with audio running is fine. **Decision: D4 = DMA fills only, burst 0**
  (code defaults `DmaBlt` 1, `DmaCopy` 0, `DmaBurst` 0).
- **RawFrameBuffer (in progress, 2026-11-23):** `vc4escape.cpp` answers `GETRAWFRAMEBUFFER`
  (`0x00020001`, Windows Mobile escape; not in the CE 7 headers) by mapping the framebuffer into the
  calling process (`VirtualAllocEx` + `VirtualCopyEx` `PAGE_PHYSICAL` uncached, then
  `VirtualProtectEx` `PAGE_WRITECOMBINE`; one mapping per call). Once handed out, `FlushRect` cleans
  *and invalidates*. Motivation: TCPMP (`C:\Dev\TCPMP`, `common/overlay/overlay_raw.c`) ranks outputs
  DirectDraw (+100), RawFrameBuffer (+95), GAPI (+50), GDI; its GDI path converts and scales into a
  DIB of the output size and then `BitBlt`s it unscaled, which at 1920x1080 costs ~48 ms/frame for the
  copy alone, so 360p video only keeps up at 100% zoom. DirectDraw is not worth doing without a
  hardware YUV overlay.
- **RawFrameBuffer verified (2026-11-23, Pi 1 Model B):** TCPMP picks it automatically and plays
  better, but 360p scaled to 1920x1080 is still not real time (fine at lower desktop resolutions).
- **Cursor moves froze video (fix in progress):** `MovePointer` sent "Set cursor state" synchronously
  for every mouse report from GWES's input thread, and the OAL's `MailboxGetMail`
  (`src\Common\VidConDebugOut\mailbox.cpp`) **busy-waits** for the firmware's reply inside
  `KernelIoControl`, at that thread's high priority, starving lower-priority threads (TCPMP
  decode) and holding GWES locks (GDI mode). Fix: `MovePointer` only queues the newest position; a
  cursor thread (priority 110) sends it at most once per `HwCursorInterval` ms (default 8) and logs
  call timing (`vc4disp: cursor: N firmware calls for M moves, call avg X us, max Y us`).
  **Measured: each "Set cursor state" call takes ~2.2 ms (max ~3.2 ms)** of OAL busy-waiting; ~1.3
  moves per call at 8 ms, so ~20-25% CPU at priority 110 while the mouse moves. Video still stutters,
  a little less. Next: a non-spinning (asynchronous) mailbox path in the OAL (written, untested):
  `IOCTL_HAL_MY_MAILBOX_ASYNC` SEND (OAL checks the caller's complete message in its own uncached
  buffer, posts it, returns) / POLL (reads arrived replies without waiting) / ABANDON. Replies carry
  the message address (data bits), so `OALPropertyWaitReply` in every synchronous path only takes its
  own reply and marks the pending async one as done if it sees it (`MailboxPollMail`, new in
  `mailbox.cpp`). The cursor thread posts "Set cursor state" and polls with `Sleep(1)`; falls back to
  synchronous calls if the IOCTL is missing or a reply times out (100 ms). **Verified (2026-11-23):**
  calls run `async` (~1.9-2.0 ms each, spent sleeping), no `OAL mailbox: dropped` lines, MAC, SD and
  cursor fine; video stutter while moving the mouse is reduced to acceptable levels (not gone).
  TCPMP's `PLAYER.EXE` logs an `Undefined Instruction` exception in `common.dll` after
  `ERROR!!! Calling SetKMode`: its own CPU detection, caught by its handler, harmless. Latent, not
  investigated: the System control panel never showed the CPU speed (`OALIoCtlProcessorInfo` fills
  `dwClockSpeed`). Also seen:
  `VirtualProtectEx` `PAGE_WRITECOMBINE` fails, so the RawFrameBuffer mapping stays uncached.
- **Video overlay (HVS plane), started 2026-11-25, branch `vc4-overlay`.** Plan: hardware-scaled YUV
  overlay through the firmware's **"Set plane" property tag `0x00048015`** (the Linux fkms driver's
  interface; no VCHIQ), then a DirectDraw (DDGPE) overlay for TCPMP. Plan file:
  `~/.claude/plans/playful-twirling-rossum-of-6b25473e-15ff-4757-85fa-3255c3f4c960.md`.
  Message: 60-byte `set_plane` (display, plane_id, vc_image_type, s8 layer; width, height, pitch,
  vpitch; src x/y/w/h 16.16; dst x/y/w/h; alpha, num_planes, is_vu, color_encoding; planes[4] bus
  addresses; transform); disable = same tag with only display + plane_id. Types: YUV420 planar 3,
  YUYV 45, UYVY 47, NV12 52, RGB565 1. Chroma pitch is implied (luma pitch / 2).
  **V0 probe verified (2026-11-25, Pi 1 Model B, firmware Nov 2 2026)** (`vc4overlay.cpp`, registry
  `OverlayProbe`): the tag works **alongside the legacy mailbox framebuffer**, no fkms mode needed.
  `GET_NUM_DISPLAYS` (0x00040013) = 1, `GET_DISPLAY_ID` (0x00040016, index 0) = **2 (HDMI)**,
  `FRAMEBUFFER_GET_LAYER` (0x0004000c) = **-127**. A 320x240 YUV420 plane (BT.601, `color_encoding` 1,
  Y/U/V contiguous, bus `0xC0000000 | pa`, uncached) on **display 2, plane_id 1, layer -126** showed
  above the desktop, scaled smoothly to 640x480 and 960x540, moved, and disappeared on disable;
  colours correct (U/V order right); the hardware cursor stays on top; desktop unaffected.
  **Display 0 shows nothing**: use the id from `GET_DISPLAY_ID`. The tag's req/resp word comes back
  **0x00000000** (no response bit) even when it works, so `MailboxTags`' per-tag response check must
  not be applied to Set plane; the value words come back unchanged.
  **V1 overlay engine verified (2026-11-25, Pi 1 Model B)** with `ovltest.exe` (`src\apps\ovltest`,
  `BSP_OVLTEST`): private escape `VC4OVL_ESCAPE` (`src\INC\vc4ovl.h`: CREATE/DESTROY/SHOW/FLIP/QUERY,
  1-3 buffers mapped into the caller, sequence numbers, `VC4OVL_FLAG_WAIT`), engine in
  `vc4overlay.cpp`, and the cursor thread generalized into a **mailbox thread** (`vc4mbox.cpp`) that
  sends the newest cursor state and the newest plane state in one asynchronous message (the OAL tracks
  only one pending async message). Measured: plane update ~1.8-1.9 ms (async, sleeping), 640x360 YV12
  scaled to 1920x1080 at 30 fps with **74-75% idle**; unpaced flips reach ~330/s. YV12 and I420, moving
  window and clipping (driver clips dst to the screen, cuts src in 16.16) all correct; cursor stays on
  top. **Packed YUY2 (type 45) / UYVY (47): firmware accepts the plane but shows nothing** (fkms does
  not offer them either), so the overlay is planar 4:2:0 only. **The firmware's reply does not mean the
  HVS has left the old buffer:** at 330 flips/s there was heavy tearing; at 30 fps 2 or 3 buffers
  show none or almost none. Reuse a buffer only after a refresh has passed (3 buffers at video rates).
  **Kernel trap (verified in `Z:\private\winceos\coreos\nk\kernel\vm.c`):** `VirtualCopyEx` with
  `PAGE_PHYSICAL` maps *RAM* pages **without** a page reference (`VMCopyPhysical`, `fIncRef` FALSE), but
  releasing the mapping (`VirtualFreeEx`, or the process exiting) still calls `FreePhysPage`. With
  `AllocPhysMem` memory that double-frees every page (`DEBUGCHK failed in physmem.c at line 1060`,
  then `VerifyPhysmemList: In-use page in free-list`, idle stuck at 0%). Map driver RAM into a process
  with `VirtualAllocCopyEx(GetCurrentProcess(), hDst, kernelVa, cb, prot)` instead (locks the pages
  and takes a reference: `VMAllocCopy` -> `VMSetPages` -> `DupPhysPage`); release with `VirtualFreeEx`
  at the 64 KB block base. RawFrameBuffer's `PAGE_PHYSICAL` mapping is safe only because the
  firmware framebuffer lies outside CE's RAM.
  **V2a DirectDraw base verified (2026-11-25):** `Vc4GPE` derives from **DDGPE** (`ddgpe.lib` before
  `gpe.lib`; exports `HALInit`; `ddgpe.lib` supplies `RegisterDDHALAPI`/`GetDDGPE`), primary is a
  `DDGPESurf`, HAL in `vc4hal.cpp` (modelled on Microsoft's vgaflat). `BSP_VC4DISP` adds `SYSGEN_DDRAW`
  (`cebasecesysgen.bat`). `ddraw.dll` loads lazily: the HAL line appears when an app first uses
  DirectDraw, not at GWES start. Video memory is reported as the driver's own uncached
  `VirtualAlloc`+`VirtualCopy(PAGE_PHYSICAL)` view of the framebuffer (as every shipping CE 7 DDGPE
  driver does; `HalLock` moves primary pointers from GDI's cached static view into it). The CE 7
  runtime only queried the Misc/ColorControl/VideoPort callback GUIDs (declined) and never the video
  memory list. **TCPMP on CE 7:** CE 6+ reuse the desktop `IID_IDirectDraw` (`6C14DB80-...`), so
  TCPMP took its desktop DirectDraw path and the debug ddraw raised `0x57`; CE 7's `DDCAPS` also has
  4 extra video-port DWORDs. Fixed in `Y:\TCPMP` (`common\overlay`: always the CE path on CE, CE 6
  IID fallback, CE 6 `DDCAPS` size with old-size retry). Without an overlay TCPMP deliberately falls
  back to RawFrameBuffer (`overlay_ddrawce.c`: blit mode + `dwVidMemTotal`==0 + raw available).
  **V2b DirectDraw YV12 overlay verified (2026-11-25, Pi 1 Model B, TCPMP):** `vc4ddovl.cpp`. Every
  YV12 DirectDraw surface is a `Vc4OvlSurf` (own `AllocPhysMem` buffer, Y/V/U, luma pitch multiple of
  32, mapped into the client with `VirtualAllocCopyEx`, PACSurf pattern; not "video memory").
  Callbacks UpdateOverlay / SetOverlayPosition / Flip (shows the target, waits for the firmware) /
  GetFlipStatus on the shared plane engine (plane state = Y/U/V bus addresses + owner escape or
  DirectDraw). Caps `OVERLAYSUPPORT|FLIP|FOURCC`, FourCC YV12, stretch 250-16000, nominal 16 MB
  `dwVidMemFree`. Result: 360p MPEG-4 scaled to 1080p plays smoothly, no tearing (2-buffer flip
  chain), CPU ~75% (60-80%) vs 100% and heavy tearing with RawFrameBuffer; full-screen toggle resizes
  the overlay; cleared on exit. **Accepted limitation (user, 2026-11-25):** no colour key, so windows
  over the video area are hidden by the plane (options if revisited: hide/crop the plane when covered,
  or a 32 bpp desktop with alpha above the video plane). TCPMP Debug-kernel noise:
  `Virtual free failure!!! addr: 0x00000000` is TCPMP's `FreeBlock` freeing an empty block.
- **Window compositor + XAML (2026-11-27, Pi 1 Model B):** the Video Player / Photo Viewer items set
  `SYSGEN_COMPOSITION` (compositor.exe + gdicompositor.dll); GWES then wants one DirectDraw surface
  **in video memory** per window and child window (no fallback: `Failed to create surface,
  sc=0x8876017c` otherwise). `vc4vidmem.cpp` serves them from a lazily committed cached RAM heap
  (registry `VideoMemoryMB`, default 32; Control Panel at 1080p filled 32 MB, 64 is safer); errors
  gone, verified. Still unexplained: Control Panel applet windows lose their frames under composition.
  XAML (Silverlight) apps do not need the compositor. Blit profiler (`vc4prof.cpp`, registry
  `BltProfile` = report seconds, default 0) on Music (mplayer.exe, 720p): **no GDI alpha blits at
  all** (XAML blends in software itself), blits only 1-3% of time, top item the compositor's
  32 bpp window -> 16 bpp copy at ~15 Mpix/s; idlemon shows the CPU saturated by XAML rendering
  itself. `DriverAlpha` RGB565 alpha routines (`vc4blt.cpp`) are committed **off** and untested.
- **Compositor dropped (user decision, 2026-11-29):** the XAML 10-ft UI does not need it and it made
  GDI apps choppy (screen presents ~3/s while an app draws continuously; raising
  `NotifyThrdPrio256` to 250 helped only a little). The video-memory heap stays (harmless).
- **ARGB plane probe verified (2026-11-29, Pi 1 Model B, 720p, `OverlayProbe`=2, all 5 stages; plane
  alpha works on ARGB and YUV planes, ARGB planes scale smoothly):**
  Set plane with `vc_image_type` **43 = ARGB8888** works next to the 16 bpp legacy framebuffer; pixels
  are `0xAARRGGBB` (blue in the low byte); plane 2 at layer fb+2 shows above the YUV plane 1 (fb+1);
  the HVS blends **premultiplied** alpha (`src + dst * (1 - a)`), the same convention as GDI
  `AlphaBlend` with `AC_SRC_ALPHA`. So a straight-alpha source must be premultiplied first, and an
  alpha-0 pixel with non-zero RGB *adds* its colour. Consequence for a 32 bpp desktop: GDI writes
  alpha 0, so desktop pixels would need alpha 255 (or a framebuffer alpha mode that treats 0 as
  opaque, unverified) to be opaque over a video plane below them.
- **32 bpp desktop (branch `vc4-argb`, 2026-11-29, verified on a Pi 1 Model B, 720p):** catalog item
  `BSP_VID32` (`image_cfg.h` `VID_BITSPP` 32; the `oallib` and `VidConDebugOut` `sources` add
  `-DBSP_VID32`; needs src\oal and src\Common rebuilt). The OAL allocates the 32 bpp framebuffer with
  one property message (`video.cpp` `AllocFrameBufferProp`: phys/virt size, depth, pixel order,
  alpha mode 2 = ignored, allocate, get pitch). **Pixel order 1 ("RGB" in the docs) shows red and
  blue swapped; 0 gives `0x00RRGGBB` (bytes B, G, R, A), the GDI/DIB layout.** Mode info reports
  bit fields `ff0000/00ff00/0000ff`. vc4disp's 565-only paths switch themselves off; `vc4blt.cpp`
  `SelectDriverBlt32` adds Invert, 24->32, 565->32, transparent 32->32 and alpha onto 32 bpp
  (8-bit exact). gdibench kpix/s generic -> driver: Invert 2007 -> 15564, Up565 1505 -> 12204, Up24
  2051 -> 17072, Transp 1629 -> 14246, AlphaC 955 -> 6694, AlphaP 843 -> 4230; Fill 45711, Scroll
  43398, Upload 29705, Readback 27576, Up32 29803; Stretch still generic (1578).
- **The firmware framebuffer never shows a plane below it (2026-11-29, verified, fb alpha probe
  `OverlayProbe`=3 on the 32 bpp desktop):** a YUV plane at layer fb-1 (-128) stayed hidden under
  every pixel, whatever the top byte, with the framebuffer allocated in alpha mode 2 or 0 and with
  modes 2/0 set at run time (both stored and read back; mode 1 is refused, answer 0). So anything
  that must appear over video goes on HVS planes **above** the video plane (plan: an app-owned
  ARGB UI plane, then a driver "cutout" plane for colour-keyed windows). The OAL keeps alpha mode 2.
- **ARGB UI plane verified (2026-11-29, Pi 1 Model B, 720p, 16 and 32 bpp desktops):**
  `vc4uiplane.cpp`. Same escape as the video overlay (`vc4ovl.h`): CREATE with
  `VC4OVL_FOURCC_ARGB` makes an app-owned plane (plane id 2, layer fb+3; fb+2 reserved for a cutout
  plane), other commands reach it with `VC4OVL_FLAG_UI`; SHOW takes a plane alpha
  (`VC4OVL_FLAG_ALPHA` + `dwAlpha`, request V1 size still accepted). Pixels `0xAARRGGBB`
  premultiplied. Buffers are **cached** in the driver and the app and read by the HVS through the
  `0xC0000000` alias; the mailbox thread's whole-cache clean before each message is enough (no
  stale pixels seen). Video and UI updates go out in one mailbox message and share the sequence
  numbers. Tests: `ovltest` phase 7 (video + UI plane, pulsing plane alpha) and `osdtest.exe`
  (`BSP_OSDTEST`, fake media OSD over the desktop until its control window closes): both correct;
  with TCPMP playing through the DirectDraw overlay the OSD stays above the video and the desktop.
- **Cutout plane / DirectDraw destination colour key verified (2026-11-29, Pi 1 Model B, 720p,
  16 bpp, TCPMP windowed): menus and windows over the video show correctly.** `vc4cutout.cpp`:
  plane 3 at fb+2, ARGB, a **screen-sized** image (pixel = screen pixel; the plane crops the
  video's clipped dst rect 1:1), desktop pixels converted 565/x888 -> `key ? 0 : 0xFF000000|RGB`,
  kept current from `FlushRect` (every primary write). `HalSetColorKey` takes
  `DDCKEY_DESTOVERLAY` (`DDGPESetColorKey` rejects it); caps `DDOVERLAYCAPS_CKEYDEST` (CE 7 has no
  `DDCKEYCAPS_DESTOVERLAY`). The CE 7 runtime **does** fill the primary's `ddckCKDestOverlay`
  (log: key 0x2004 from both). Registry `Cutout` (default 1). **Firmware trap (verified): only
  one "Set plane" tag per mailbox message works** - a cutout tag after the video tag in the same
  message never showed; Linux fkms also sends one per call. The mailbox thread now sends
  video, cutout and UI updates as separate messages. Conversion cost: 75-185 ns/pixel with an
  uncached cutout buffer, still ~100-240 ns/pixel with it cached + row clean (statistics line
  `cutout: 256 desktop updates, ...`, Debug image), so caching did not measurably help; a slight
  lag the user felt was gone in the same test (per-tag logging was removed at the same time).
  Unexplored: the Debug build's unoptimized loop, two pixels per read.
  `HalCanCreateSurface` refuses overlay surfaces in any format but YV12 (`DDERR_INVALIDPIXELFORMAT`):
  DDGPE otherwise made TCPMP's RGB fallback (a PNG album cover with alpha) an ordinary surface whose
  UpdateOverlay failed, leaving the key colour on screen; refused, TCPMP draws the picture itself
  (verified).
- **Escape colour key (B2) verified (2026-11-29, Pi 1 Model B, 720p, 16 bpp):** SHOW of the video
  overlay with `VC4OVL_FLAG_KEYDEST` + `dwColorKey` (screen pixel format; new last request field,
  `VC4OVL_REQUEST_V1_SIZE`/`_V2_SIZE` keep older apps working, the UI plane checks `dwAlpha`
  against V2) drives the same cutout as DirectDraw. `ovltest` phase 8 (magenta key, a GDI box
  bouncing over moving video): box shown over the video, 29.9 fps, 0 failed; TCPMP keying and the
  OSD over TCPMP unchanged. Edge artefacts remain while the box and the video move (black/magenta
  trails, even with every pixel painted once and the key painted only after a waited move);
  accepted, TCPMP shows none. **Application-facing documentation of the escape (video overlay, UI
  plane, colour key) is `docs/overlay.md`.** B3 (AlphaBlend translucency into the cutout) is parked:
  XAML hands the driver opaque pixels and translucent UI over video belongs on the UI plane.
- TCPMP's "Show video in background" (`PLAYER_SHOWINBACKGROUND`, default off on CE): TCPMP hides
  the overlay itself when it thinks it is not the foreground app (`player.c` `UpdateVideoEx`); a
  hidden paused video is TCPMP behaviour, not the driver.
- **Future goal (user, 2026-11-23): VCHIQ.** The real video acceleration path: HVS YUV planes
  (hardware scaling and colour conversion through dispmanx) and hardware decode (MMAL/OpenMAX) are
  only reachable through the firmware's VCHIQ interface, not the mailbox. A DirectDraw overlay would
  sit on top of that.
- **Hardware video decode (planned 2026-11-29, nothing built):** VCHIQ transport (`vchiq.dll`, FreeBSD
  port) + user-mode MMAL client + `vdectest.exe`, decoding into vchiq-owned buffers the overlay plane
  shows by bus address (zero copy); later DirectShow filters and fdk-aac. Plan with milestones H1-H6 and
  the reference facts: `~/.claude/plans/vc4-hwdecode.md`. References in `C:\Dev` (`freebsd`,
  `raspberrypi\{linux,userland}`, `ffmpeg`, `fdk-aac`).
  **H1 verified 2026-11-29 (Pi 1 Model B):** slots at bus `0x4xxxxxxx` (BusOffset `0x40000000` works),
  `VCHIQ_INIT` answer 0, VideoCore side initialised at once, CONNECT done with 1 doorbell (VCHIQ v8).
  **H2 verified 2026-11-29 (Pi 1 Model B, firmware Nov 2 2026 `13c4219f`):** `vcgencmd.c` ('GCMD' v1:
  command text + NUL in, int32 error + text out) and `vcsm.c` ('SMEM' v1, our own code from the vc-sm-cma
  protocol) open at load; registry `Probe`=1 logs: `arm=192M`, `gpu=64M`, H264/MPG4/H263 enabled.
  MPG2/WVC1 are disabled in the stock firmware; the user enables them with a local 1-byte `start.elf`
  patch that must never be committed (`LICENCE.broadcom` allows redistribution only without
  modification; the repo keeps the stock file). SMEM client version 2 acknowledged (release
  callbacks), import of `0xC0000000|pa` accepted (vc handle `0xc0000002`), RELEASED 1 ms after FREE.
  `VC_MEM_REQUEST` (the VideoCore asking us for memory) is logged and refused (address 0) so far.
  **H3 verified 2026-11-29:** user-mode interface `VCQ1:` (`src\INC\vchiqapi.h`, `vchiquser.c`: service
  open/close, message send/receive via per-service queues, MEM_ALLOC/FREE = contiguous uncached block
  mapped into the caller with `VirtualAllocCopyEx` and imported via SMEM, freed only after RELEASED;
  handle close = services first, then memory). MMAL client `src\Common\vcmmal` (`vcmmal.lib`,
  `src\INC\vcmmal.h`; wire structs `src\INC\mmalwire.h` from userland, struct typedefs end in `_MSG`
  because the message-id macros have the bare names). Traps: the port-info reply's `found` field is
  never set by the firmware (Linux: "unused"), check `status` only. `vdectest.exe` (`BSP_VDECTEST`)
  probe: `ril.video_decode` = 1 input, 1 output, 1 clock port; input recommends 20 x 80 KB buffers;
  input encodings MP4V H264 MVC MJPG WVC1 H263 MP2V VP6 VP7 VP8 SPRK THEO (plus 3 zero entries); H.264,
  MPEG-4, H.263, MPEG-2, WVC1 and WMV3 formats all accepted at commit (WMV3 is not in the list:
  real decoding decides); 1920x1080 output = I420 1920x1088, one buffer of 3133440 bytes min/rec,
  the same layout as vc4disp's overlay (pitch 1920, U at pitch*1088).
  **H4 verified 2026-11-29 (Pi 1 Model B, 1280x720 desktop):** vc4disp video overlay with external
  buffers (`vc4ovl.h` `VC4OVL_FLAG_EXTERNAL`: CREATE with format/size/pitch allocates nothing, FLIP
  takes Y/U/V bus addresses; request V3 size defined by field offset so older apps still work; see
  `docs/overlay.md`). `ovltest` phase 9 (`-external`): three 1920x1088 I420 frames from `VCQ1:`
  MEM_ALLOC, cropped to 1080 and scaled: correct picture, crop hides the 8 extra rows, edge ladder
  shows no lost pixels on any side, 30 fps with 0 failed flips, flip ~2 ms, idle 76%; phases 1-8
  unchanged. New owner watch (`OverlayWatch`, every 500 ms) destroys the escape overlay of a dead
  process; `ovltest -external -nodestroy` verified: vchiq released the 3 frames, then vc4disp hid
  the plane (frames are freed up to 0.5 s before the hide: the HVS may briefly scan freed memory).
  **H5 trap (observed 2026-11-29):** an MP4 container fed to `ril.video_decode` as a raw MPEG-4
  elementary stream (iTunes `.m4v` taken for an ES by its extension) produced no frames and wedged
  the firmware's MMAL worker: port disable, component disable/destroy and later component creates got
  no reply until a reboot, while VCHIQ itself stayed fine. `vdectest` now sniffs the first box.
  **H5 verified 2026-11-30 (Pi 1 Model B, 1280x720 desktop, default 64 MB GPU memory):** hardware
  decode to the overlay, zero copy end to end (`vdectest FILE`; `vdecplay.cpp`, `mp4read.cpp`).
  H.264 1080p 24.9 fps (95 s, 0 dropped, 0 lost), 720p 23.9, 360p iPod 29.9, MPEG-4 Part 2 480x360
  24.9 fps, CPU idle 58-63% (76% with the decoder stalled, so decode costs ~15-18%).
  **Key trap: the bus alias of imported memory.** On the Pi 1 the ARM's writes go through the
  VideoCore's L2 cache; buffers imported with `0xC0000000` (L2 bypassed) made the decoder read stale
  input whenever it read soon after we wrote: corrupt/green pictures, lost frames (gaps in output pts),
  a 720p file swallowing 2400 frames and decoding 10. Fixed by `SmemImportAlias` = `0x80000000`
  (registry, `vcsvc.h`; the L2-coherent alias Raspberry Pi Linux uses for DMA on the BCM2835); the
  HVS reads the frames through it too. Many wrong turns before this (flow control, buffer counts,
  FFmpeg parameters) were chasing this one cause. Setup now mirrors Linux `bcm2835-codec` (the only
  reference with zero copy into ARM memory): input format flags 0, `FRAME_END`(+`KEYFRAME`) per
  frame, SPS/PPS/VOL as bitstream before the first frame, pts only, 512/768 KB input buffers,
  `buffer_num` 33 (firmware header pool), 11 output buffers; feed only while the decoder holds >= 3
  empty output buffers. MP4s are recognised by their first box (iTunes `.m4v` are MP4).
  Also verified 2026-11-30: MPEG-2 ES (576p/480p DVD, 720p, 1080p, 1080i) and 1080p VC-1 (Blu-ray
  ES) decode cleanly (needs the user's patched `start.elf`). **The decoder reports `par 1/1` for
  every stream, anamorphic ones included**, so `vdectest` takes the pixel aspect from MP4 `pasp`,
  else the stream header (H.264 SPS VUI, MPEG-2 sequence header DAR, MPEG-4 VOL, VC-1 sequence
  header; `vidinfo.cpp`), else MP4 `tkhd`; verified on DVD 16:9 (64:45, 32:27) and a `pasp`
  4995:4264 H.264 file. 1080i MPEG-2 reports interlace mode 3 and is shown without deinterlacing.
  **WMV3 (VC-1 Simple/Main, `.wmv`) does not decode (2026-11-30):** fed from RCV files (encoding
  `WMV3`, 4-byte STRUCT_C as input extradata, as userland `rcv_reader.c` + `mmalplay`), the input
  port refused its buffer commit with `EINVAL` on three files; WMV3 is not in the decoder's
  input-encoding list either (the probe's format-only commit is accepted, but that proves nothing).
  The RCV reader was removed again; hardware VC-1 means WVC1 (Advanced profile) only.
  **H6 robustness (2026-11-30, Pi 1 Model B, verified):** `vdectest` options `-seek S` (MP4, flush and
  jump to a key frame), `-loop N`, `-hold`, `-runs N`, `-flushdisable`; a memory line before/after
  every run (`vcmem.cpp`: CE free, vchiq `IOCTL_VCHIQ_MEM_STATS`, VC `get_mem reloc/malloc` through a
  second user-mode `GCMD` connection, which the firmware accepts). Seek: `PORT_ACTION_FLUSH` on input
  then output returns every buffer in 3-5 ms, decoding resumes cleanly (11 seeks on 1080p H.264).
  **vchiq leak fixed:** `ReleaseMem` sent the SMEM FREE before putting the block on the RELEASED list;
  the RELEASED often arrived first and matched nothing, losing 1-4 buffers (768 KB / 3 MB) per run.
  The block now goes on the list first; 483 allocs / 483 released over 23 runs, CE free steady.
  **Elementary streams are read 64 KB at a time:** 768 KB reads from a USB stick stalled the display
  loop (~12 dropped frames per 15 s on MPEG-2/VC-1); now 0. **EOS:** the decoder answers the EOS for
  H.264 but not for VC-1 (nor MPEG-4 Part 2, which kept its last 4 frames), even sent Linux-style
  (no memory, pts 0) after the codec's end-of-sequence code; `vdectest` takes a 5 s silence as the
  end. Containers other than MP4 (ASF, AVI, MKV, PS, TS) are refused with a message.
  Other observed traps (2026-11-29, zero copy, 64 MB GPU memory): FFmpeg's
  `MMAL_PARAMETER_EXTRA_BUFFERS`=10 on the output port made a 1080p decode fail at once with a flood of
  `ENOSPC` error events, after which the MMAL worker stopped answering (reboot); FFmpeg's input
  `MAX_NUM_CALLBACKS`=-11 coincided with green lower picture areas; neither is used. Flow control by
  counting "fed - decoded" frames stalls (the decoder does not output one frame per input frame);
  `vdecplay.cpp` paces by decode time (1 s lead over the newest output) and gives the decoder
  11 output buffers in ARM RAM.
  Code: `src\drivers\vchiq` (catalog item `BSP_VCHIQ`; FreeBSD core +
  `vchiq_cecompat.h` OS layer + `vchiq_ce.c` platform + `vchiqdrv.c`), OAL `SYSINTR_VCHIQ` = 21 (ARM
  doorbell 0, basic IRQ bit 2, `intr.c`). `VCHIQ_ENABLE_DEBUG` must stay 1: it sizes `debug[]` inside the
  shared slot-zero layout the firmware checks. `VCHIQ_MAX_SERVICES` is 64 (was 4096: one semaphore each).
  Trap: Git Bash `sed -i` on a CRLF file stripped every CR; edit LF and re-add `\r`, then check.
- **D2 dropped (user decision, 2026-11-23):** the firmware already picks the native resolution per
  display and `config.txt` can override it, which beats registry settings plus an image rebuild.
  Depth stays **16 bpp RGB565**, fixed at compile time by `VID_BITSPP` (`image_cfg.h`) and requested by
  the OAL's `InitVideoSystem`, so `config.txt` `framebuffer_depth` has no effect. 24 bpp would need the
  OAL's 24 bpp masks in `GetVideoSettings` fixed (they are 32-bit positions) and has no fast blit paths;
  the boot console does not support 32 bpp.
- Plan: D0 copy + clean-up (no behaviour change);
  D1 speed up drawing (GDI reads from uncached memory: cached shadow surface or write-combined
  mapping); D2 driver-owned mode set through a generic mailbox property-tag IOCTL (16/32 bpp, blanking
  for `PowerHandler`); D3 firmware hardware cursor (tags `0x00008010/11`, unverified); D4 DMA fills and
  copies (bus addresses, interrupt, free channel; raspiBasic's disabled code used channel 1, which the
  Linux DT mask `0x7f35` reserves for the VideoCore - check); D5 optional DirectDraw flip/vsync. V3D
  (OpenGL ES) is out of scope.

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
  item, each with a desktop shortcut through `files\*.lnk` + `platform.dat`):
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
- **Do not use the Microchip WinCE LAN95xx driver source or binaries**: its licence makes the
  source confidential and forbids reverse engineering. FreeBSD `if_smsc.c` (BSD) is the reference.

## Analog audio (Pi 1 3.5 mm jack) - working (2026-11-22)
- **Read `docs/audio.md` first.** Source `src\drivers\pwmaudio` (`pwmaudio.dll`): our PDD
  (`wavepdd.cpp`) and PWM/DMA engine (`pwmhw.cpp`) under Microsoft's prebuilt wave MDD
  (`wavemdd.lib`, linked from the public tree, not copied). Catalog items `BSP_AUDIO` (driver) and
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

## Reference code
CSUD (Chadderz's Simple USB Driver), Linux dwc2, FreeBSD dwc_otg and the USPi and Circle
projects all drive the USB controller. For the SD host, FreeBSD `bcm2835_sdhci.c`/`bcm2835_sdhost.c`
(BSD) and NetBSD `sdhc.c` (BSD) are the permissive references; Linux (`bcm2835.c`,
`sdhci-bcm2835.c`) and U-Boot are GPL (documentation only). Use them all as documentation.
**Check each licence before copying code into this BSP.**

## Debugging notes
- Kernel debug output goes through KITL (`KITLOutputDebugString`, `RETAILMSG` and `DEBUGMSG`) to
  Visual Studio's Output window. Ask the user to save it to a file in the shared folder so
  you can read it.
- `build.log`, `build.err` and `build.wrn` are written next to the platform in the VM. Ask for
  them when a build fails. A single-directory `build` can fail only at the *copy to the flat
  release dir* step (`NMAKE ... U1077: 'if'`, no `LNK` lines) while the link itself reports
  `0 Errors`: an active **KITL connection holds a lock on the release-dir DLL**. Stop the
  KITL/debugger connection, then rebuild. Confirm by comparing the cesysgen target DLL timestamp
  (newer) with the one in `...\RelDir\raspi2_ARMV6_Debug\` (stale).
