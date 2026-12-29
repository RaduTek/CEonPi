# SD host controller driver (`sdhcbcm`)

> On the Pi 2/3 the sample design runs the card on the other controller: [bcmsdhost.md](bcmsdhost.md).

A platform driver for the BCM2835 **Arasan eMMC (SDHCI)** controller, letting Windows Embedded
Compact 7 mount the SD card as a FAT/exFAT volume on the Raspberry Pi 1 family (notably the Pi
Zero). The driver is `sdhcbcm.dll`, a thin **BCM2835 PDD over the CE standard SD host MDD**
(`SDHCBase.lib` - `CSDHCBase`/`CSDHCSlotBase`, from the public `SDHCDrivers\SDIOStdHC\base` tree).
The MDD does the SD protocol, clock, interrupt and data-transfer work; the SD bus driver (`sdbus`)
and memory client (`sdmemory`) load above it, so the card shows up as a normal **Storage Card**
volume.

> Build/boot mechanics for the whole BSP live in `CLAUDE.md`, which also has the detailed
> engineering notes. This file describes the driver as it stands and the work still ahead.

## Current state

Verified on a Pi Zero with both an SDSC (1 GB) and an SDHC (4 GB) card: the card enumerates, the
FAT/exFAT partition mounts, and files read and write through Explorer. **All transfers are PIO**
(programmed I/O) - see [DMA](#dma-not-used) for why DMA is not used.

| Area | State |
|---|---|
| Register window (`0x20300000`), SYSINTR wiring (GPU IRQ 62 -> `SYSINTR_SDHC` = 18) | Done |
| Synthesized capabilities (the Arasan `CAPABILITIES` register reads 0) | Done |
| Base clock from the VideoCore mailbox (200 MHz) | Done |
| Data-timeout clock (SDCLK-based, 25 MHz) | Done |
| Card identification - SDSC and SDHC (high-capacity) | Done |
| FAT/exFAT mount, file read and write | Done (PIO) |
| DMA (built-in SDHCI SDMA / ADMA2) | **Not possible on this silicon** |
| Card-detect / hot-plug insert-remove | Not implemented / untested |
| High-speed mode, 4-bit bus width | Not specifically verified |

## Hardware

- **Controller:** Arasan eMMC / SDHCI at `0x20300000`, SDHCI spec version 3.00
  (`HOST_VERSION = 0x9902`). GPU IRQ 62, wired in the OAL as `SYSINTR_SDHC` (= 18).
- **Pin routing:** the SD card is on GPIO 48-53; **ALT3** connects them to the Arasan, ALT0 to the
  other SD controller, the Broadcom SDHOST ([bcmsdhost.md](bcmsdhost.md)). The Pi 1 firmware
  leaves them in ALT3 (verified). Linux on the Pi 3 runs the card on the SDHOST and the Arasan on
  GPIO 34-39 (ALT3, Wi-Fi), so the PDD's `Init` (`RouteSdPins`) checks: if GPIO 48-53 are not all
  ALT3 it sets pull-ups on CMD/DAT0-3 and ALT3, and GPIO 34-39 in ALT3 become inputs. The log line
  `SDHC: GPIO48-53 function ...` shows what it found. No `config.txt` change.
- **`CAPABILITIES` register reads 0** on the BCM2835 Arasan (the SDHCI "missing caps" quirk), so the
  PDD must synthesize it.

## Architecture

The design reuses the Microsoft-supplied SDHCI MDD and keeps the board-specific code small. The PDD
(`src/drivers/sdhcbcm`) provides only:

- **`CSDHCSlotBcm2835::GetCapabilities()`** - the Arasan `CAPABILITIES` register reads 0, so this
  returns a synthesized value advertising SDMA, high speed, 3.3 V and a 512-byte maximum block
  length. The base clock and timeout clock are taken from the registry instead of the (zero) caps
  fields.
- **The controller/slot factory** - `CreateSDHCBcmObject` (named by the registry
  `ObjectCreationProc`) builds a `CSDHCBcm2835`, which hands out one `CSDHCSlotBcm2835` slot.

Everything else - command/response, clocking, the interrupt service thread, and PIO data movement -
is the stock MDD.

### Registry (`files/platform.reg`, `HKLM\Drivers\BuiltIn\SDHCBcm`)

| Value | Setting | Notes |
|---|---|---|
| `MemBase` / `MemLen` | `0x20300000` / `0x100` | Arasan register window (Internal bus) |
| `SysIntr` | `0x12` (18) | Static `SYSINTR_SDHC`, wired in the OAL for GPU IRQ 62 |
| `BaseClockFrequency` | `200000000` | raspi1 only; without it the PDD asks the firmware |
| `TimeoutClockFrequency` | `25000000` | SDCLK, drives the data-timeout counter (see below) |
| `DisableDMA` | `1` | PIO only; DMA does not work on this controller |
| `WriteDelayUs` | raspi2 `0`, raspi1 unset (0) | Wait after each register write (see below) |

### OAL support added for the SD host

- **`IOCTL_HAL_MY_GET_EMMC_CLOCK`** (`src/oal/oallib/ioctl.c`) - returns the VideoCore EMMC base
  clock (200 MHz on a Pi 1) read via the mailbox "get clock rate" property tag. The Arasan
  `CAPABILITIES` register carries no base-clock field. `DetermineMaxClockRate` in the PDD uses a
  registry `BaseClockFrequency` if present (raspi1), else this IOCTL (raspi2), and logs
  `SDHC: base clock <Hz> (<source>)`.
- **`IOCTL_HAL_GET_CACHE_INFO`** - the stock handler (`OALIoCtlHalGetCacheInfo`) was commented out
  of this BSP's OAL IOCTL table; it is now enabled. Without it `CeGetCacheInfo()` returns FALSE,
  which the MDD's DMA path asserts on. It is not exercised by the PIO path but is correct to have
  and is required by any future DMA path.

### The MDD is built from a copy

The driver no longer links the prebuilt `SDHCBase.lib`: `sdhc.cpp`, `sdhcdma.cpp`, `sdhcmain.cpp`,
`sdhcslot.cpp` and their headers are a copy of
`public\common\oak\drivers\sdcard\SDHCDrivers\SDIOStdHC\base` (Microsoft sample code), built
into `sdhcbcm.dll`. The only change is in `sdhcslot.h`: the inline `WriteReg` calls
`SdhcBcmWriteDelay()` (`sdhcbcm.cpp`) after every register write, which waits `WriteDelayUs`
microseconds on the 1 MHz system timer (0 = no wait). The MDD's register access is inline and
not virtual, so a PDD cannot change it any other way.

## Hardware traps worth remembering

### Register writes too close together can be lost

Linux and FreeBSD document that this Arasan can drop a register write that comes within about two
SD clock cycles of the previous one (a clock domain crossing problem) and wait after every write
(two cycles at the 781 kHz identification clock are 2.6 us). `WriteDelayUs` adds such a wait.
Neither BSP needs it so far: the Pi 1 has always run without it, and a Pi 3 boot that stopped
after the card mounted turned out to be the ARMv7 page table problem (`docs/raspi2.md`, Traps),
not the controller; the Pi 3 mounts and reads the card with `WriteDelayUs`=0 (verified).

### Data-timeout clock must be SDCLK, not the base clock

The Arasan's data-timeout counter is clocked by **SDCLK**, not a separate timeout clock, and the
timeout-value register field is only 4 bits. If `TimeoutClockFrequency` is set to the 200 MHz base
clock, the MDD computes a timeout-control value of `0x10` to reach its ~2.7 s target, which
**overflows the 4-bit field to 0** - the minimum (~41 us) window. A fast card still returns data
inside 41 us, but a slower card fails **every** data transfer with a data-timeout error, so the MBR
cannot be read and the volume will not mount. Setting `TimeoutClockFrequency` to the 25 MHz SD data
clock keeps the computed value in range (`0xD`) with a real window near 2.7 s.

This is the same quirk FreeBSD/Linux express with `SDHCI_QUIRK_DATA_TIMEOUT_USES_SDCLK` +
`SDHCI_QUIRK_BROKEN_TIMEOUT_VAL`.

### Initial clock is slightly out of spec

SD card identification wants a clock of 400 kHz or less, but the SDHCI clock divider here is 8-bit,
so the slowest it reaches from the 200 MHz base is `200 MHz / 256 = 781250 Hz`. Both test cards
tolerate it. A fully correct fix would use the SDHCI 3.00 10-bit divider; this is deferred.

## DMA (not used)

**The BCM2835 Arasan's built-in SDHCI DMA does not work**, so the driver runs in PIO. This was
established the hard way:

- A PDD DMA path was written (translate the MDD's CE physical addresses to VideoCore bus addresses
  before the SDMA System Address register write). The translation was confirmed correct on
  hardware (`bus = physical + offset`), but the **first multi-block transfer arms and then hangs** -
  no data moves and no SDMA-boundary or transfer-complete interrupt ever fires. Both the
  `0x40000000` (L2-coherent) and `0xC0000000` (uncached) bus aliases behaved identically, ruling out
  addressing and cache coherency.
- Root cause: the Arasan's EMMC FIFO needs **DREQ flow control**, which the controller's built-in
  SDMA (and ADMA2) bus master does not provide. FreeBSD (`bcm2835_sdhci.c`) and the Linux drivers
  therefore **never use SDHCI SDMA/ADMA2** - they move SD data through the **external BCM2835 DMA
  engine**, DREQ-paced (`BCM_DMA_DREQ_EMMC`), with PIO for sub-block transfers.

The CE standard SD host MDD only knows the controller's built-in SDMA/ADMA2, so it cannot drive DMA
on this controller at all. `DisableDMA=1` keeps the stack on the working PIO path.

### Future: external DMA engine

Real DMA would mean driving the **external BCM2835 DMA controller** (the DREQ-paced engine behind
`src/sharedinc/DMA.h`) and feeding the SD data path directly, bypassing the MDD's transfer machinery -
the CE equivalent of FreeBSD's `SDHCI_PLATFORM_TRANSFER` hooks, which the CE MDD does not expose.
That is a milestone in its own right. The `IOCTL_HAL_GET_CACHE_INFO` groundwork is already in place.

## Other future work

- Card-detect and hot-plug (insert/remove) handling.
- Verify and, if needed, enable high-speed mode and 4-bit bus width.
- The 10-bit clock divider for an in-spec identification clock.
- The boot log shows `InitializeHardware: IRQ 0xFFFFFFFF mapped to SYS_INTR 0x12`; the `0xFFFFFFFF`
  is cosmetic (the static `SysIntr` is used and interrupts work), but could be tidied.

## Reference code

FreeBSD `bcm2835_sdhci.c` / `bcm2835_sdhost.c` and NetBSD `sdhc.c` (all BSD-licensed) are the
permissive references; the Linux `bcm2835.c` / `sdhci-bcm2835.c` and U-Boot are GPL and were used
for documentation only. Check each licence before copying code into this BSP.

## Development log

> Moved verbatim from `CLAUDE.md` on 2026-11-30 (milestone notes, newest facts last).

### SD card storage driver (goal: mount the SD card as a FAT volume in CE)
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
    `platform.reg` in the **flat release dir**; it does **not** refresh it from the platform tree.
    Copy Files to Release Directory copies the BSP's `files\` and then the OS design's
    `cesysgen\platform\<bsp>\files`, so a stale sysgen copy wins: after a `platform.reg` edit,
    refresh the sysgen copy (BSP build with sysgen) or copy the file into the release dir by hand
    **before** `makeimg`, or the stale value is baked in. Confirm by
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
    controller behind `src/sharedinc/DMA.h`) and feed the SD data path directly, bypassing the MDD's
    transfer machinery - the CE equivalent of FreeBSD's `SDHCI_PLATFORM_TRANSFER` hooks (which the
    MDD does not expose). This is a milestone in its own right.
  - **Kept from the M2 work:** the OAL now answers `IOCTL_HAL_GET_CACHE_INFO`
    (`src\oal\oallib\ioctl.c`, the handler line was commented out) via the common
    `OALIoCtlHalGetCacheInfo` over `g_oalCacheInfo`. It was broken (returned FALSE -> `CeGetCacheInfo`
    failed), which a future DMA path would need; it is harmless to PIO.
