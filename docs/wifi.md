# USB Wi-Fi (`rtwlanu`, Realtek RTL8188EU / RTL8188FTV)

**State: in development.** The driver identifies the adapter, reads its eFuse
and logs the MAC address (verified on both chips). On the RTL8188EU it then
powers the chip on and starts the 8051 firmware (verified: download ~65 ms,
first attempt, `MCUFWDL` ends at `0x000300C6` = RAM code, checksum OK, ready).
It then sets up the MAC, DMA, baseband and radio, and runs a passive
receive-only scan of channels 1-13 that logs the networks it hears
(verified: radio init ~560 ms including the firmware, both nearby access
points found with correct SSID, channel and plausible RSSI). It transmits
nothing and registers no network adapter yet.

The receive sensitivity is set by a dynamic initial gain loop (DIG, see
below); verified on both adapter positions tested: every nearby network gets
its full beacon count once it settles.

## Use

- Catalog item **USB Wi-Fi (Realtek RTL8188EU/RTL8188FTV)** (`BSP_WIFI`,
  `Device Drivers\Network`), together with the USB host controller item.
- Source `src\drivers\rtwlanu` (`rtwlanu.dll`). USBD loads it through
  `Drivers\USB\LoadClients\3034_33145` (0bda:8179, RTL8188EU) and
  `3034_61817` (0bda:f179, RTL8188FTV), `Default\Default\RTWLANU`. Log lines
  start with `RTWLANU:`.
- Firmware: `files\rtl8188eufw.bin` goes into the image as
  `\Windows\rtl8188eufw.bin` (FILES entry under `BSP_WIFI`), from
  linux-firmware (`rtlwifi/rtl8188eufw.bin`, v28.0, 15262 bytes). Its licence,
  `files\LICENCE.rtlwifi_firmware.txt`, allows redistribution in binary form
  with the notice, forbids reverse engineering, and grants patents only in
  combination with an OSI-licensed operating system (so not for CE).
- Logging: Debug/Checked builds use debug zones (Errors, Warnings, Init and
  Info on by default during bring-up; Info has the endpoint list and the
  eFuse map dump). Release builds print Errors, Warnings and Init through
  `RETAILMSG` and leave Info out.

## The chips

- Both are single-stream 2.4 GHz 802.11n (150 Mbit/s) USB 2.0 **softMAC**
  chips: the chip sends and receives raw 802.11 frames. Scanning,
  authentication and association are the host's work; the chip has a
  hardware key table (CAM) for CCMP/TKIP and an 8051 that runs Realtek
  firmware loaded by the driver (`rtl8188eufw.bin` / `rtl8188fufw.bin`).
- RTL8188FTV is a package of the RTL8188FU. MAC, baseband and RF init tables,
  the power sequence and the firmware differ from the RTL8188EU; register
  access and the eFuse format are shared.
- USB interface (verified, both chips): one bulk IN (0x81, 512), two bulk OUT
  (0x02, 0x03), no interrupt endpoint.
- Register access: vendor control request `0x05`, `wValue` = register,
  `wIndex` 0, 1..254 bytes, little endian (`rtwlanuusb.c`).
- eFuse: packets with (extended) headers build a 512-byte logical map;
  physical size 256 bytes (88E) / 512 (88F); the 88F needs eFuse bank 0
  selected (`EFUSE_TEST`). Map offsets (same on both): ID `0x8129` at 0x00,
  VID/PID at 0xD0/0xD2, MAC at 0xD7. Verified: reading it takes 60-90 ms
  (125-170 bytes in use).
- `SYS_CFG` (0xF0) seen: RTL8188EU `0x24403735` (cut 3), RTL8188FTV
  `0x04441525` (cut 1).
- Firmware download (`rtwlanufw.c`): 32-byte header (signature `0x88E1`),
  then the code in 4 KB pages through the window at 0x1000 (page in
  `MCUFWDL` bits 18:16), 196 bytes per request; wait for
  `MCUFWDL.CHKSUM_RPT`, set `RDY`, restart the 8051 (`SYS_FUNC_EN.CPUEN`),
  wait for `WINTINI_RDY`.

## Radio init and receive (`rtwlanuinit.c`, `rtwlanurx.c`)

- Order follows OpenBSD `rtwn_init`: power on, DMA (LLT table, queue pages,
  queue-to-endpoint map), RX filter, aggregation, beacon registers, **then**
  the firmware, then the MAC, baseband (BB + AGC) and RF tables, MAC TX/RX
  enable, CAM clear, IQ calibration, LC calibration, channel 1.
- The RTL8188EU tables (`rtwlanutbl.h`) are copied verbatim from OpenBSD
  `r92creg.h` by a script; do not edit them by hand. RF table entries
  0xF9..0xFE are delays, not registers.
- Baseband registers are 32-bit registers on the same vendor request; RF
  registers are written through `LSSI_PARAM` (address in bits 27:20 on the
  88E) and read back through `HSSI_PARAM2` + `LSSI/HSPI_READBACK`.
- Queues: with two bulk OUT endpoints the map is HQ + NQ (`QMAP_HQ_NQ`),
  all 168 TX pages public (the 88E reserves no HQ/NQ pages).
- IQ calibration (FreeBSD `r88e_iq_calib`, ~125 ms): measures the TX and RX
  I/Q imbalance and writes the OFDM corrections; needed for transmit. Seen:
  stable after 2 runs on three boots (TX `0x0fa 0x3f8`, RX `0x0fd 0x3fd` on
  the test adapter); on one boot every TX pass failed and nothing was
  applied, yet OFDM beacons were still received in full once the IGI was
  high enough, so the receive gain came from the IGI, not from the IQ
  calibration. Cause of the failed boot: open.
- Not done yet (transmit side, W5): per-channel TX power, EDCA, rate
  fallback.
- Receive: 4 bulk IN transfers of 16 KB stay queued. One transfer holds
  `PKTCNT` frames, each a 24-byte descriptor + PHY status (`RX_DRVINFO_SZ`
  = 4, 32 bytes) + frame, padded to 128 bytes. Transfers whose first
  descriptor has `RPT` != 0 are reports (TX report, interrupt status:
  interrupts go to the bulk pipe, `USB_SPECIAL_OPTION.INT_BULK_SEL`).
- RSSI (RTL8188E): CCK rates from the AGC report byte, OFDM/HT from the
  signal-quality byte (`rtwn_r88e_get_rssi`).
- Test scan: channels 1-13, 200 ms each, 3 sweeps
  (`RTWN_SCAN_*` in `rtwlanu.h`). Each new network is logged once
  (`new BSS`, with the rate of its beacon), a counter line after each
  sweep, the table at the end.
- Dwell test after the scan: 20 s on each channel a network was heard on
  (at most 3), with CRC-error frames let through (`RCR.ACRC32`) and counted
  by modulation (CCK / OFDM / HT, from the RX descriptor rate). One log line
  per DIG period (IGI, false alarms, frames, beacons per network), then
  beacons per network against the count its interval predicts.
- No RX FIFO overflow (`HISRE` bit 8) was ever seen, and every transfer held
  one frame: the USB receive path keeps up.

## Receive sensitivity: dynamic initial gain (DIG)

- Problem: the receiver triggers on noise as if it were OFDM frames and is
  busy decoding garbage (hundreds of OFDM CRC-error "frames" per second,
  even on a channel with no OFDM network), so it misses real frames, CCK
  ones too. At the baseband table's OFDM initial gain index (IGI 0x20, in
  `OFDM0_AGCCORE1` bits 6:0; higher = less sensitive) about half the
  beacons were lost. How much noise depends on where the adapter sits:
  plugged into the Pi above a 2.4 GHz keyboard dongle it needs IGI ~0x32-0x34,
  on a 30 cm extension cable ~0x29-0x2C.
- `RtwnDigUpdate` (`rtwlanuinit.c`) runs every 2 s (`RTWN_DIG_*` in
  `rtwlanu.h`): it reads and resets the baseband false alarm counters
  (OFDM: fast fsync, SB search, parity, illegal rate, CRC8, MCS fail; CCK is
  read and logged only) and moves the IGI: above 4096 +4, above 2000 +2,
  above 1200 +1, below 400 -1, within [floor, 0x3E]. Counter registers and
  the hold/reset sequence are documented by the Linux rtlwifi `rtl8188ee`
  driver (register facts only; the code is ours).
- Measured: a clean channel shows 0-1000 OFDM false alarms per 2 s with full
  beacon counts. The noise starts like a cliff: one IGI step lower gives
  5000-20000. So a period above 4096 makes its IGI forbidden: the floor
  stays one above it for 5 minutes (150 periods), then drops back to 0x1E.
  Without it the loop stepped down onto the cliff every third period and lost
  half the beacons of that period.
- The CCK false alarm count does not follow the IGI (stayed ~350 per period
  from IGI 0x26 to 0x37 on a noisy channel), so it is left out of the decision.
  Some OFDM noise is not reducible either (~1000 per period at any IGI on
  channel 1 here); the 1200 threshold leaves it alone.
- Verified (both adapter positions): from a 33000-47000 false alarm start
  the loop reaches a clean IGI within one or two periods, and each noise
  cliff costs one period (about half its beacons) before the floor holds.
- Not done: the CCK detection threshold (`CCK0_CCA`), and an upper limit
  from the RSSI of the access point once associated (W5).

## Operating system side

CE 7's only Wi-Fi stack is Native Wi-Fi (NDIS 6, 802.11 ExtSTA miniport):
`SYSGEN_ETH_80211_NWIFI` (adds `nwifi`, EAPHost, crypto),
`SYSGEN_WIFICPL` (shell UI). No NDIS 5.1 / WZC sysgen variable exists in the
CE 7 sysgen scripts. The Native Wi-Fi item adds about 2 MB to `kernel.img`
(measured; builds and boots without an adapter driver). In-tree references:
`public\common\oak\drivers\netcard\ar6k2_nwf` (full source of a Native Wi-Fi
miniport, fullMAC chip) and `e100bex\60` (NDIS 6 skeleton). Microsoft's
`rtlnwifi` is a prebuilt RTL8185 PCI driver on `nwifiextsta.lib`, with no
public headers: not reusable.

## References and licences

- OpenBSD `rtwn.c`, `if_urtwn.c`, `r92creg.h` (ISC): RTL8188EU and
  RTL8188FTV. Code is derived from these; keep their notices.
- FreeBSD `sys/dev/rtwn` (ISC): RTL8188EU only.
- Linux `rtl8xxxu` and Realtek vendor drivers (GPL): documentation only.
