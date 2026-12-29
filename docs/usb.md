# USB host controller driver (`dwchci`)

A host controller driver for the Synopsys DesignWare USB 2.0 OTG core (DWC2) as wired on the
BCM2835, letting Windows Embedded Compact 7 use USB keyboards, mice, hubs and mass storage on the
Raspberry Pi 1 family (notably the Pi Zero, whose single micro-USB OTG port is wired straight to
the SoC). The driver is `dwchci.dll`; it links the CE USB 2.0 host library `hcd2lib` and plugs
into the standard CE USB stack, so HID, storage and other class drivers (such as the
[USB Ethernet driver](ethernet.md)) load above it unchanged.

> This file supersedes the old `USB_PLAN.md`. It describes the driver as it stands and the work
> still ahead. Build/boot mechanics for the whole BSP live in `CLAUDE.md`.

## Current state

Everything below is implemented and **verified on a Pi Zero** unless noted. Control, bulk and
interrupt transfers work on the root port and through hubs (including split transactions for
full/low speed devices behind a high speed hub). HID input, USB mass storage (with `SYSGEN_FATFS`
to mount FAT/exFAT), multi-level hub topologies and device hot-plug all work.

| Area | State |
|---|---|
| Register mapping, core identification | Done |
| Core reset, forced host mode, host init, FIFO sizing | Done |
| Root port: power, reset, connect/speed detect (FS/LS/HS) | Done |
| Enumeration + control pipes (hcd2lib integration) | Done |
| Bulk pipes (mass storage) | Done |
| Interrupt pipes + poll scheduler (HID) | Done |
| Composite devices (multi-endpoint wireless receivers) | Done |
| Hubs: control + bulk + interrupt split transactions | Done |
| Transaction-translator bandwidth scheduler (`CDwcTt`) | Done (coarse; see future goals) |
| Hot-plug teardown, disconnect/wedge recovery, nested hubs | Done |
| Isochronous OUT, full speed devices (USB audio) | Done, tested on a Pi 3 B and a Pi 1 B behind their hubs (see "Isochronous transfers") |
| Isochronous IN, high speed isochronous | **Not implemented** (pipe creation refused, one log line) |
| Power management (suspend/resume, `IClass`) | **Not implemented** |
| Direct (zero-copy) DMA for bulk transfers with a client physical address | Done |
| USB Ethernet driver (SMSC LAN9512, Pi 1 Model B) | Done - separate driver, see [ethernet.md](ethernet.md) |

### Resolved problems worth remembering

- **Disconnect wedge (composite HID).** Once a device is physically gone the core cannot drain the
  periodic request queue, so a channel polling an interrupt-IN endpoint never halts (`CHENA` stuck,
  `CHHLTD` never fires) and jams the whole host. Recovery is a **core reset**: `HandleDisconnect`
  re-runs `HostInit` + `EnableInterrupts` whenever `DisableAllChannels` reports any stuck channel.
- **Behind-hub disconnect.** Removing a device behind a hub raises no root-port `DISCONNINT`, so
  teardown runs through `AbortTransfer` -> `AbortOne` -> `ChannelForceOff`. `ChannelForceOff` must
  halt a busy interrupt-IN channel the same way `DisableAllChannels` does (turn it to OUT,
  `EPDIR=0`, with `CHENA|CHDIS`, then wait), or the stuck channel kills all interrupt transfers
  while bulk keeps working.
- **Interrupt over-polling.** After a report completed, the client re-issued immediately and the
  pipe polled again at once, flooding the HID queue (`Queue is full. Dropping packet`, seen with a
  Microsoft low-speed mouse). `IssueTransfer` now holds a fresh interrupt poll to the `bInterval`
  boundary (`m_dwLastPollFrame`).
- **Nested-hub status-poll spin.** With the root port down, a hub's status-change thread issued
  interrupt transfers that failed synchronously and spun. Such transfers are now left *pending* on
  a down port instead of failed, so the thread blocks until the port returns or the device is torn
  down.
- **Split decision.** `m_fDoSplit` is `!fIsHighSpeed && bHubAddress != 0 && root port is HS`. It
  must **not** key off `ttContext` (hcd2lib leaves it NULL during addr-0 enumeration behind a hub,
  which deadlocks enumeration), and it must be gated on the root port running at high speed (a
  full/low speed device behind a *full speed* hub has no TT - see the limitation below).

## Hardware limitation: low speed behind a full-speed hub

A low-speed device plugged into a **full-speed** hub cannot be reached on this silicon. The BCM2835
core has a dedicated full-speed PHY alongside a UTMI+ high-speed PHY (`GHWCFG2=0x228DDD50`: HS
PHY = UTMI, FS PHY = dedicated). In that configuration the core cannot generate the low-speed PRE
(preamble) packets needed to talk to a low-speed device while the root port runs at full speed. The
Linux dwc2 driver refuses this exact case (`hcd.c dwc2_hcd_urb_enqueue` returns `-ENODEV` for
LS + dedicated-FS-PHY + UTMI-HS-PHY + full-speed root port).

`CDwcCore::LowSpeedUnreachable` detects the condition and `CDwcPipe::IssueTransfer` fails such a
transfer cleanly with `USB_DEVICE_NOT_RESPONDING_ERROR`, rather than program a channel that would
put a low-speed token on the full-speed bus, babble, and make the core disable the root port - a
reset loop that otherwise took down the hub and every device on it. Only the unreachable device
fails to enumerate; everything else stays up.

Still fine: a low-speed device **on the root port** (the port negotiates low speed), and a
low-speed device behind a **high-speed** hub (reached through the hub's TT with split
transactions).

## Architecture

`dwchci.dll` links the CE USB 2.0 host library `hcd2lib`
(`public\common\oak\drivers\usb\hcd\usb20\usb2com`), which provides the `HCD_*` stream entry
points, the USBD interface, the root-hub and external-hub logic, enumeration and `CPhysMem`. We
provide a `CHcd` subclass, the pipe factories and the `HcdPdd_*` functions. The CE EHCI driver
(`...\usb20\ehci`) is the template for conventions.

Source in `platform\raspi1\src\drivers\dwchci`:

| File | Content |
|---|---|
| `dwc2reg.h` | Register offsets and masks (from Linux `hw.h`). No bitfield structs. |
| `dwclog.h` | Debug-zone logging macros (`DWCERR`/`DWCWARN`/`DWCINIT`/`DWCINFO`). |
| `dwccore.cpp/.h` | `CDwcCore`: register mapping, dump, core reset, host init, port control, channel primitives. No CE USB stack dependency. |
| `cdwchcd.cpp/.h` | `CDwcHcd : CHcd`: root-hub virtuals, interrupt thread, channel table, pipe list, poll scheduler (`ServiceFrameWaits`), `CreateHCDObject`. |
| `cpipe.cpp/.h` | `CDwcPipe : CPipeAbs`: transfer queue, control/bulk/interrupt state machine, split state machine, abort, completion, the four `Create*Pipe` factories. |
| `cisoch.cpp/.h` | `CDwcIsochPipe : CDwcPipe`: isochronous OUT. |
| `dwctt.cpp/.h` | `CDwcTt`: one transaction translator per high-speed hub; coarse per-microframe bandwidth budget for periodic split pipes. |
| `system.cpp` | PDD: `CPhysMem` pool, HCD object, `HcdPdd_*`, the `DBGPARAM`. |
| `sources`, `makefile`, `dwchci.def` | Build files. |

### Key design decisions

- One lock (`CDwcHcd::LockHc`) protects the channel table, pipe list, all transfer queues and the
  channel registers. Client callbacks and client buffers are touched only in `CDwcPipe::Complete`,
  which runs **without** the lock.
- One transfer per pipe is active at a time, on one channel, one attempt at a time; the channel is
  released after every attempt.
- Buffer DMA mode. By default client data is copied through `CPhysMem` (uncached, contiguous,
  32-byte aligned), so there are no cache or alignment issues; IN buffers are rounded up to a whole
  packet. Bus address = physical address + `DmaBusOffset` (registry, default `0x40000000`,
  verified).
- **Direct DMA.** A **bulk** transfer whose client passes the physical address of a physically
  contiguous buffer is DMAed straight to/from that buffer - no `CPhysMem` allocation and no copy -
  when the address and the virtual address are 32-byte (cache line) aligned and, for IN, the size
  is a whole number of max packets (the channel is programmed in whole packets). The buffer may be
  cached: `IssueTransfer` writes its dirty lines back (`CACHE_SYNC_WRITEBACK`), and `Complete`
  discards the received bytes (`CACHE_SYNC_DISCARD`) before the callback. Only a *write back* is
  done before an IN, never a discard: for a 16 KB buffer (the size of the L1 data cache) the OAL
  turns a range discard into a whole-cache invalidate, which evicted everyone's working set on
  every transfer. The Ethernet driver uses this path (cached `AllocPhysMem` buffers); CE's USB
  mass storage driver also passes physical addresses (uncached buffers) and takes it when the size
  fits - verified with checksummed copies both ways. The uncached copy was the main per-byte cost of
  network receive.
- `HCINTMSK` = channel-halted + AHB error; the reason for a halt is decoded from the other `HCINT`
  bits (transfer complete, stall, babble, NAK, then errors with three retries).
- For split transactions the HCCHAR `MULTICNT` field is the error/retry count: 3 for
  interrupt/isoc, 1 for control/bulk (per dwc2). Behind a high-speed hub `HFNUM` counts
  microframes, so a full/low speed interrupt interval is `bInterval * 8`.
- **USB disks use 64 KB bulk transfers.** `usbmsc.dll` cuts every request into pieces of `PacketsPerTransfer` packets
  (registry `Drivers\USB\ClientDrivers\Mass_Storage_Class`, read when the disk is attached; its default 32 = 16 KB,
  `platform.reg` sets 128 = 64 KB). Each piece costs an interrupt and two thread switches: on a Pi 1, reads in 1 MB
  blocks run at 36 MB/s with 51 % CPU instead of 81 %. Reads in 64 KB blocks are about 5 % slower (57 % CPU instead
  of 81 %). Four buffers per direction: 512 KB of RAM per disk. A 4 KB read takes 0.86 ms on a Pi 1, nearly all of it
  CPU time: it is three transfers (command, data, status).
- **Interrupt polls are timed by the kernel tick, not by the start-of-frame interrupt.** The
  interrupt thread waits with a timeout until the next poll is due (`ServiceFrameWaits`), so a poll
  starts up to about 1 ms late. It looks at the pipes only when a poll is due or one changed
  (`FrameWaitChanged`), not after every interrupt. A start-of-frame interrupt comes 8000 times a second at high speed
  and there is always a pipe waiting (a hub's status pipe): left on, it took a constant 20% of a
  Pi 1's CPU. It is enabled only for the few microframes until a split's reserved start
  microframe, and for high speed endpoints polled more often than once per ms. Trap when measuring:
  `GetIdleTime` counts the interrupt handler's time as idle and showed 12% instead of 20%; compare
  the speed of a busy thread at the lowest priority with one above all interrupt threads.
- **A low speed interrupt split has its frame for itself** (`TakeSplitFrame`). The tick makes many
  polls due at the same moment; with several low speed splits in one frame, also when they started
  two microframes apart, polls stayed unanswered (NYET until the retry limit), keyboards sent no keys
  and an idle mouse stopped answering for good within half a minute (every complete-split
  `XACTERR`, no port change on the hub). Measured on a Pi 1 B with a mouse and a composite keyboard;
  the fix is verified on the Pi 1 B and Pi 3 B.
- Port change bits are kept in software (`m_dwPortChange`); the library clears them through
  `RootHubFeature`, and the interrupt thread acknowledges the hardware bits.

### Isochronous transfers

`CDwcIsochPipe` sends one packet per frame to a full speed device, directly or with start-splits
(an isochronous OUT split has no complete-split).

- The core has no descriptor DMA, so it cannot be given a list of future packets: a channel goes out in the
  next (micro)frame of the given parity, so every packet has to be armed in its frame.
- **The OAL's interrupt service routine arms them** (`oallib\usbisoch.c`, shared memory `sharedinc\usbisoch.h`,
  attached with `IOCTL_HAL_MY_USBISOCH`): `CDwcIsochPipe` fills a ring of 256 packets, the ISR sends one per frame
  at the start-of-frame interrupt and wakes the interrupt thread at the end of each transfer. It looks at the
  packet's channels at the next start of frame; they raise no interrupts of their own.
- While attached, the ISR does not mask the USB interrupt at the interrupt controller but in the core
  (`GINTMSK`, everything except start of frame) until `OEMInterruptDone`. So packets go out while the interrupt
  thread works or waits. **`GINTMSK` then belongs to the OAL**: the driver sets `dwThreadMask`, `fThreadSof` and
  `fRun`, and the next `InterruptDone` applies them; code that writes the register itself would race with the ISR.
- The interrupt thread arms the packets itself (`ServiceFrameWait`) on a full speed bus, for a second stream at
  the same time, with an OAL that lacks the IOCTL, or with registry `IsochIsr` = 0 in the driver's key. That costs
  20 % of the CPU on a Pi 1 and drops packets there (2.4 % during video). The line `DWCHCI: isochronous packets
  from the ISR` / `interrupt thread` at boot tells which.
- Cost with the ISR: about 4 % of the CPU on a Pi 1 (VideoCore audio: 8 %), 0.3 % of the four CPUs on a Pi 3.
- A start-split carries 188 bytes. A larger packet (48 kHz 16-bit stereo: 192) goes out in two parts, BEGIN
  and END, in consecutive microframes. Both are armed at once on two channels with opposite parity, so the
  thread cannot be late for the second. Limit behind a high speed hub: 376 bytes per packet.
- The first part may start in microframes 0 to 4, so the ISR may be about 0.5 ms late. A packet that
  misses its frame is dropped, never sent twice, and reported (`USB_NOT_ACCESSED_ERROR`). If packets
  were lost, one line comes at the end of a stream, also in Release images: `DWCHCI: isochronous ep ...: N
  packets, N dropped (late) in N gaps, longest N at N, N failed` (counted since the last such line; "at" in
  packets, so ms). At most one line in 10 s, and never more: a line takes 10 ms of the interrupt thread, and one
  per stream made the sound break up on a Pi 1 under network load.
- **The driver runs up to 50 ms ahead of the client** (registry `IsochQueueMs` in the driver's key, 0 to 150, 0 =
  off; ISR streams only): a transfer is reported complete while its last packets are still in the ring
  (`IsrReport`; the data is a copy). `usbaudio.dll` has only two transfers of 25 ms and issues the next one when one
  is complete; on a Pi 1 the stream ran dry 30 times a second while Media Player read a song from a USB disk
  (1 ms breaks, some of 22 ms). The price is 50 ms more delay, and errors of reported packets reach only the log.
- `DWCHCI: ... client late: ran dry N times, N ms, longest N; N short transfers` (with the line above, same limits):
  the client did not issue the next transfer in time, or issued one with less than the usual data in it.
- The channels are held for the whole stream. Data is always copied (packets need word alignment).

### Logging

Logging uses CE debug zones (DBGPARAM named `DWCHCI`, registered in `HcdPdd_DllMain`). Defaults:

| Zone | Default | Content |
|---|---|---|
| Errors | on | real failures |
| Warnings | on | transfer/split failures, refused/unreachable devices, channels that would not halt, unexpected interrupt bits |
| Init | off | register dump, host-init and reset progress |
| Info | off | enumeration, pipe "alive", per-disconnect diagnostics |

A normal Debug boot is quiet; turn on the Init/Info zones (kernel zone editor) for the full
register dump and per-event trace. KITL serial output costs ~30 ms per line, so never log per
transfer attempt. In a retail build `DEBUGMSG` compiles out entirely.

## USB audio

CE's own class driver `usbaudio.dll` (core OS item "USB Audio Class Driver", `SYSGEN_USB_AUDIO`; source
`public\common\oak\drivers\wavedev\wavedev2\usb`) plays through `dwchci`. The sample design has it for both
BSPs. Tested with a TI PCM2704C DAC (08bb:27c4, 16-bit stereo).

- The DAC is a wave device of its own, "Audio Output". Without `voltray`, VideoCore audio stays
  device 0 and the default. `audiotest -dev 1`, `bench.py tone --device 1`.
- The volume tray icon's right-click menu (`voltray`) lists the output devices, the DAC as "USB audio"; picking
  one makes it the default, and voltray does it again after a restart. CE registers the wave device at the first
  attach and keeps it after unplugging; voltray then greys it out.
- voltray switches by itself: to the USB device when one is plugged in, back to the device used before when it is
  unplugged. The saved menu choice is not changed by this and decides at start; without one, a USB device that is
  attached at start is used. It learns of changes from CE only: `usbaudio.dll`'s device topology property
  (`MM_PROPSET_DEVTOPOLOGY`, `wavertgctrl.h`) and the arrival of its wave device (`RequestDeviceNotifications`).
- `audiotest -q -default 1` does the same without saving it (`DRVM_MAPPER_PREFERRED_SET`), so that media players
  use it too. This **renumbers the devices**: the default one is always device 0, VideoCore audio becomes
  device 1, and the same command switches back. A restart undoes the choice.
- Unplugging during playback: Media Player goes to Stopped; plugged in again, the DAC plays again.
- An existing registry on the SD card does not have the driver's keys: boot once with `--reset-registry`.
- The driver takes the highest rate up to 48 kHz and converts CE's 44.1 kHz sound itself. By its source it
  sends rate / 1000 samples per frame, so a device that has only 44.1 kHz gets 44.0 kHz.
- Measured with `bench.py tone`: no gaps, frequency +3 ppm, noise and distortion -52 to -57 dB; the same with
  Ethernet traffic and all CPUs busy.
- No packets are lost during video playback, with Ethernet traffic in both directions or with a busy CPU, on a Pi 3
  and on a Pi 1. Songs played from a USB disk on both match the source file in a recording of the
  DAC's output, also with other reads from the disk at the same time. Video and Ethernet traffic together are too
  much for the CPU of a Pi 1 (21 instead of 25 frames/s).
- Trap when testing: `PlaySound` (`audiotest file.wav` without `-dev`) reads the file in small pieces and pauses,
  on every output device, while something else writes to the same volume. Use `audiotest -q -dev N file.wav`.

## Hardware facts (verified on a Pi Zero)

- `MmMapIoSpace(0x20980000, 0x1000)` works from a kernel-mode driver. USB block base `0x20980000`,
  `SYSINTR_USBHOST = 17` (OAL maps it to VideoCore IRQ 9).
- `GSNPSID=0x4F54280A` (core 2.80a: reset completes when `CSFTRST` self-clears; no `HFIR` reload).
- `GHWCFG2=0x228DDD50`: internal DMA, UTMI+ HS PHY, dedicated FS PHY, 8 channels, dynamic FIFO.
- `GHWCFG3=0x0FF000E8`: FIFO depth 4080 words. `GHWCFG4=0x1FF00020`: 8-bit UTMI (60 MHz PHY clock),
  no descriptor DMA.
- Firmware leaves: `GUSBCFG=0x20402700` (force-host set), host mode, `HCFG=1`, `HFIR=48000`,
  `HPRT0=0`, FIFO sizes RX 4096 / NP TX 256 / periodic TX 512.
- After our init: `GUSBCFG=0x20002400` (incl. `USBTRDTIM=9` for the 8-bit PHY), `GAHBCFG=0x30`
  (+ bit 0 once interrupts are on), `HCFG=0`, FIFOs RX 774 / NP 256 / periodic 512, `HPRT0=0x1000`.
- Speed detection works for FS, LS and HS. `HFIR` = 59999 (FS/LS) or 7499 (HS) at the 60 MHz clock.
- Quirks: `DISCONNINT` fires around a port reset while the device is still connected, and `CONNDET`
  can re-latch from contact bounce - check `HPRT0.CONNSTS` before acting. Halting a channel on a
  *present* device needs `CHENA|CHDIS` written together (IN channel turned to OUT, `EPDIR=0`); once
  the device is gone no channel will halt and only a core reset recovers it. Flushing the FIFOs
  does not clear a stuck `CHENA`.

## hcd2lib integration notes

- `HcdMdd_CreateHcdObject` must be called inside `HcdPdd_Init`; it calls `CreateHCDObject` then
  `DeviceInitialize`.
- The hub thread calls `ResetAndEnablePort` twice per attach, reads the speed from `GetPortStatus`
  after the reset, and clears each change bit with `RootHubFeature(CLEAR, bit | 0x10)`.
- The control pipe is created with address 0 and max packet 8; the device address comes with every
  `IssueTransfer`, and `ChangeMaxPacketSize` is called after the first descriptor.
- Because the root hub is declared high speed, the library calls `AddedTt(0, port)` even for a
  full/low speed device on the root port and passes hub address 0 to the pipe - hence the split
  rule keys off `bHubAddress != 0`, not off `ttContext` (which is NULL during addr-0 enumeration
  behind a hub).
- A control stall must **not** set the pipe's halted flag: after a failed transfer the library
  calls `IsPipeHalted` and gives up on the device if it is set.
- Client callbacks run outside the controller lock; completion copies IN data, sets
  `*lpfComplete`/`*lpdwError`/`*lpdwBytesTransferred`, then calls the callback, all in `__try`.

## Building and testing

- Use the **Checked** configuration (Release sets `IMGNOKITL=1`, so there is no debug output). The OS
  design needs `SYSGEN_USB` and `SYSGEN_USB_HID_CLIENTS`, plus `SYSGEN_FATFS` to mount USB storage.
  Each configuration is sysgen'd separately.
- Build `src\drivers\dwchci` (stop the KITL/debugger connection first, or the release-dir DLL is
  locked and the copy step fails while the link reports 0 errors), makeimg, copy `kernel.img`, boot
  and capture the KITL Output window.
- Source files (`*.c/.cpp/.h/.s/.inc/.def` and the build files) must be **CRLF**, ASCII, with a
  trailing newline; `build.exe` is the original 2009 binary and is fragile with exotic `sources`
  syntax and long lines.

## Future goals / remaining work

In rough priority order:

1. ~~USB Ethernet class driver~~ - done, see [ethernet.md](ethernet.md).
2. **Driver clean-up (remainder of M5).** Logging is now zoned; still open: drop the unused
   `src\sharedinc\dwcRegs.h` (the original author's unverified bitfield header), and decide whether to
   register the power-management `IClass`.
3. **Isochronous IN** (USB microphones, headsets) and high speed isochronous (webcams, USB audio class 2).
   IN splits need complete-splits.
4. **Power management.** `HCD_SUSPEND_ON_REQUEST` is not accepted and no power `IClass` is
   registered, so there is no selective suspend / resume yet.
5. **TT bandwidth scheduler refinement.** `CDwcTt` uses a coarse per-microframe byte budget that is
   adequate for low-bandwidth HID/FS behind a hub; a workload that saturates a full-speed TT
   (e.g. heavy full-speed isoc/bulk behind a hub) could need a more exact schedule. Optional NAK-
   throttle refinement for split interrupt pipes also remains.

### Loose ends (not the USB driver)

- The boot log shows `OEMInterruptEnable: ERROR enabling unknown SysIntr=11` just before GWES
  loads. It predates the USB driver's use of interrupts; source not yet found.

## Reference sources

Linux dwc2 (`drivers/usb/dwc2`, host files GPL-2.0+ OR BSD-3-Clause) is the behavioural model;
CSUD (Chadderz's Simple USB Driver, MIT) and the USPi/Circle projects also drive this controller.
Check each licence before copying code into the BSP.

## Development log

> Moved verbatim from `CLAUDE.md` on 2026-11-30 (milestone notes, newest facts last).

### USB driver: current state
- **No driver source exists in this repo.** `platform.reg` references `dwchci.dll`,
  `simpusb.dll` and a placeholder for the SMSC LAN95xx Ethernet chip (VID 1060 / PID 60416), but
  none of it is built. In `platform.bib` the `uhci.dll` and `ehci.dll` lines are commented out.
- Present: `INC/dwcRegs.h`, the OAL interrupt hook, the mailbox USB power-on, and the USB block
  base address `0x20980000`.

### USB driver: progress (2026-11-15)
- **Read `docs/usb.md` first.** It documents the driver's current state, architecture, verified
  hardware facts, the low-speed-behind-a-FS-hub limitation and the remaining work / future goals.
- Driver source is `src/drivers/dwchci` (`dwchci.dll`, links the CE `hcd2lib`, loaded from
  `Drivers\BuiltIn\DWCUsbHost`). The milestones M0-M5 replace steps 2-4 below: after
  root-port bring-up the driver plugs straight into the CE USB stack.
- The OS design needs catalog items `SYSGEN_USB` and `SYSGEN_USB_HID_CLIENTS`. Each build
  configuration is sysgen'd separately. Use **Checked**: Release has `IMGNOKITL=1`.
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
  toggle; interrupt pipes add a frame scheduler (now `ServiceFrameWaits` in `cdwchcd.cpp`,
  `EnableSof/DisableSof` and `CurFrame/FramesUntil` in `dwccore.h`) that re-polls one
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
  pipe ep 0x8x alive`). `CDwcTt::Reserve/Release` keeps a coarse per-microframe byte budget;
  `OpenPipe` reserves a start microframe from it (releases in `ClosePipe`), which `ServiceFrameWait`
  waits for; and the interrupt-split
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

### USB driver plan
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
