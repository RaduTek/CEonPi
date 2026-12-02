# USB Wi-Fi (`rtwlanu`, Realtek RTL8188EU / RTL8188FTV)

**State: in development.** The driver identifies the adapter, reads its eFuse
and logs the MAC address (verified on both chips). On the RTL8188EU it then
powers the chip on and starts the 8051 firmware (verified: download ~65 ms,
first attempt, `MCUFWDL` ends at `0x000300C6` = RAM code, checksum OK, ready).
It does not use the radio or register a network adapter yet.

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
