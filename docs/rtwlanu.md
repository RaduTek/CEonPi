# USB Wi-Fi (`rtwlanu`, Realtek RTL8188EU / RTL8188FTV)

**State: in development.** The driver identifies the adapter, reads its eFuse
and logs the MAC address (verified on both chips). On the RTL8188EU it then
powers the chip on and starts the 8051 firmware (verified: download ~65 ms,
first attempt, `MCUFWDL` ends at `0x000300C6` = RAM code, checksum OK, ready).
It then sets up the MAC, DMA, baseband and radio, and runs a passive
receive-only scan of channels 1-13 that logs the networks it hears
(verified: radio init ~560 ms including the firmware, both nearby access
points found with correct SSID, channel and plausible RSSI). The RTL8188FTV
goes through the same path with its own power sequence, firmware, tables and
descriptors (verified 2026-12-03: firmware, scan, WPA2 connect, DHCP and
Internet Explorer; see "RTL8188FTV differences").

Then it registers an NDIS 6 Native 802.11 (ExtSTA) miniport: the OS asks for
scans and reads the list of networks heard (verified: Native Wi-Fi binds, and
the networks appear in the CE wireless UI). Connecting to an open network
works (verified 2026-12-03: authentication and association with an open AP,
the CE UI reports the connection), and so does the data path (verified
2026-12-03 on an open AP: DHCP address, ping to the router, its admin page in
Internet Explorer). WPA2-PSK with CCMP (hardware encryption) works too
(verified 2026-12-03, see "WPA2" below). 802.11n works in both directions on
the RTL8188EU (see "802.11n" below).

The receive sensitivity is set by a dynamic initial gain loop (DIG, see
below); verified on both adapter positions tested: every nearby network gets
its full beacon count once it settles.

## Use

- Catalog item **USB Wi-Fi (Realtek RTL8188EU/RTL8188FTV)** (`BSP_WIFI`,
  `Device Drivers\Network`), together with the USB host controller item.
  `cebasecesysgen.bat` adds USB host support and Native Wi-Fi
  (`SYSGEN_ETH_80211_NWIFI`, which brings NDIS, DCOM, MSXML, CNG and EAPHost);
  changing the item needs a sysgen.
- Registry (`platform.reg`, under `BSP_WIFI`): the USB `LoadClients` keys, and
  `Comm\RTWLANU` / `Comm\RTWLANU1` for the miniport (`"Wireless"=1`,
  `*MediaType` 0x10, `*PhysicalMediaType` 9, `*IfType` 0x47, DHCP). No
  `Linkage\Route`, as for the SMSC Ethernet driver. `"HT"=dword:0` under
  `Comm\RTWLANU1\Parms` turns 802.11n off at the next connect (default on;
  the switch itself is untested).
- Source `src\drivers\rtwlanu` (`rtwlanu.dll`, shared by both BSPs through
  `platform\raspi`). USBD loads it through
  `Drivers\USB\LoadClients\3034_33145` (0bda:8179, RTL8188EU) and
  `3034_61817` (0bda:f179, RTL8188FTV), `Default\Default\RTWLANU`. Log lines
  start with `RTWLANU:`.
- Hotplug (verified 2026-12-03): unplugging the adapter, connected or not,
  ends with a few `RX transfer failed, usberr=0x5`, `device closed`, a reset
  request and `miniport halt`; plugging the other chip in then attaches and
  connects normally. The OS's `DOT11MSM: FAILED ... Scan Request` lines in
  between are its last scan hitting the closed adapter.
- Firmware: `rtl8188eufw.bin` and `rtl8188fufw.bin` in the driver's `firmware`
  folder go into the
  image as `\Windows\rtl8188eufw.bin` / `rtl8188fufw.bin` (FILES entries
  under `BSP_WIFI`), from linux-firmware (`rtlwifi/rtl8188eufw.bin`, v28.0,
  15262 bytes; `rtlwifi/rtl8188fufw.bin`, v4.0, 21020 bytes). Their licence,
  `firmware\LICENCE.rtlwifi_firmware.txt`, allows redistribution in binary form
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

## RTL8188FTV differences

The RTL8188FTV runs the same code with the 88F branches of OpenBSD
`urtwn`/`rtwn`. Verified 2026-12-03 (`SYS_CFG` `0x04441525`): powered on,
firmware V4.0 running after 153 ms (first attempt, `MCUFWDL` `0x000501C6`),
radio ready 702 ms after power-on; the sweep found the same networks as the
RTL8188EU with plausible RSSI; DIG settled at IGI 0x2F-0x33; connected to a
WPA2-PSK AP (handshake, both keys, DHCP address, web pages in IE), 0 ICV/MIC
errors. Firmware
`rtl8188fufw.bin` (linux-firmware `rtlwifi/rtl8188fufw.bin`, v4.0,
21020 bytes, signature `0x88F1`; same licence file), FILES entry next to the
88E one.

- Power on (`urtwn_r88f_power_on`): WL suspend and USB APHY LDO (0xC4 bit 4)
  first, software LPS off, then the 88E-like HWPDN / `APFM_ONMAC` sequence;
  `AFE_LDO_CTRL` = 0x35.
- Firmware: the 8051 is enabled (`CPUEN`) before the download, the byte after
  `MCUFWDL` is left alone, the 8051 reset also cycles the MCU IO wrapper
  (`RSV_CTRL.MIO_EN`), and `HMETFR` = 0x0F afterwards.
- DMA: automatic LLT (`AUTO_LLT`), 247 TX pages (HQ 12, NQ 2, LQ 2), RX DMA
  0x3F80, 256-byte pages. Aggregation adds the burst length (from the USB
  speed), A-MPDU and EDCA timing registers (`urtwn_burstlen_init`), 6
  descriptors per TX block, RX aggregation 5 / 32, `RXDMA_PRO.DMA_MODE`.
- No host interrupts and no `DRVERLYINT`; MAC table without the extra
  `MAX_AGGR_NUM`; own MAC/BB/AGC/RF tables (`rtwlanutbl88f.h`, generated
  like the 88E file). RF reads do the third (edge restore) write.
- Channel: no `BWOPMODE`; extra 20 MHz baseband settings and four RF writes
  (0x87, 0x1C, 0xDF, 0x1B) per tune. **Trap: OpenBSD's receive
  filter value is wrong.** It writes `0x3 << 15` to the `RX_DFIR` (0x954)
  field at bits 20-23, which clears the field; the right value is `0x3 << 20`.
  With OpenBSD's settings the send rate stuck at 11-12M on linksys with about
  half of the frames retried at 12M (send 6, receive 4-5 Mbit/s); with
  the right ones it goes to 54M (21-25 and 23). The two clock fields at bits
  28-29 of 0xCE4 and 0xC10 were changed from 3 to 1 (as in Linux) at the same
  time and not tested apart from it. TX power: channel 14 in group 4, CCK 2M not lowered.
- Receive: frames padded to 8 bytes, 7-bit rate field (MCS from 12, no HT
  flag), reports flagged by `RXDW2` bit 28 (C2H), own CCK RSSI formula
  (`rtwn_r88f_get_rssi`).
- Transmit: 40-byte descriptor (`urtwn_tx_fill_desc_gen2`): RAID 6 (b/g) /
  8 (b), rate in dword 4 with `DRVRATE` in dword 3, `HWSEQEN` in dword 7;
  checksum as on the 88E. 802.11n (field places from FreeBSD
  `r12a_tx_desc.h`): RAID 3 (b/g/n) / 5 (g/n), `AGGEN` and density in dword 2,
  RTS and `MAX_AGG` in dword 3, short guard interval in dword 5 bit 4, our
  sequence number in the dword at byte 36. TX reports arrive as C2H events (see "Rate
  control").
- IQ calibration: its own (`RtwnIqCalib88f`, ~240 ms; register facts from
  Linux `rtl8xxxu`, OpenBSD runs the RTL8192C one). On the test adapter two
  runs always agreed (TX `0x102 0x001`, RX `0x0ff 0x002`, close to the
  neutral `0x100 0x000`), and it made no measurable difference to the speed.
  Not done: Linux's notch filter against the chip's own interference on
  channels 5-8, 11, 13 and 14. DIG runs with the 88E counter registers and does move the IGI on this chip
  (0x20 to 0x33 on the test bench, 3500-12000 OFDM false alarms per sweep).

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
  calibration. Cause of the failed boot: open. Now and then a single run is off
  (once in 16 boots no two neighbouring runs of three agreed), so each run is
  compared with all earlier ones.
- Transmit power is set per channel group (1-2, 3-5, 6-8, 9-11, 12-13, 14)
  from the eFuse map (CCK and HT40 indexes at 0x10/0x16, OFDM and HT20
  differences at 0x1B; FreeBSD `r88e_get_txpower`), when `RtwnSetChannel`
  enters a new group; each group's values are logged once
  (`TX power group N`). EDCA parameters come from the MAC table.
- Receive: 32 bulk IN transfers of 16 KB stay queued (see "802.11n" for why). One transfer holds
  `PKTCNT` frames, each a 24-byte descriptor + PHY status (`RX_DRVINFO_SZ`
  = 4, 32 bytes) + frame, padded to 128 bytes. Transfers whose first
  descriptor has `RPT` != 0 are reports (TX report, interrupt status:
  interrupts go to the bulk pipe, `USB_SPECIAL_OPTION.INT_BULK_SEL`).
- RSSI (RTL8188E): CCK rates from the AGC report byte, OFDM/HT from the
  signal-quality byte (`rtwn_r88e_get_rssi`).
- Scan (passive): channels 1-13, 200 ms each, ~2.6 s per sweep
  (`RTWN_SCAN_*` in `rtwlanu.h`). One sweep at start (each new network logged
  once as `new BSS`, then the table), then one per OS scan request. A counter
  line (`sweep N`) after each sweep; DIG runs after each sweep and every 2 s
  in between. Beacons and probe responses fill a table of up to 32 networks
  with their IEs (up to 768 bytes, cut at an IE boundary); a network leaves
  the list given to the OS 60 s after its last beacon, and its slot is reused
  when the table is full.
- Dwell test (diagnostic, off; `RTWN_DWELL_TEST` 1 in `rtwlanu.h`): after
  the first sweep, 20 s on each channel a network was heard on (at most 3),
  with CRC-error frames let through (`RCR.ACRC32`) and counted by modulation
  (CCK / OFDM / HT, from the RX descriptor rate). One log line per DIG period
  (IGI, false alarms, frames, beacons per network), then beacons per network
  against the count its interval predicts.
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

## Network adapter: NDIS 6 Native 802.11 miniport (`rtwlanundis.c`)

- Bring-up as in `smsc95xx`: after the radio and receive path start,
  `RtwnNdisAttach` runs a thread that calls
  `NdisRegisterAdapter(L"RTWLANU", L"RTWLANU1")` (retries every 2 s, 30 times,
  while NDIS is not up). NDIS loads `rtwlanu.dll` for `Comm\RTWLANU` (the same
  module USBD loaded, so globals are shared), calls `DriverEntry`
  (`NdisMRegisterMiniportDriver`, NDIS 6.0), then `MiniportInitializeEx`,
  which sets the registration, general (`NdisMediumNative802_11`, IfType 71,
  MTU 1500, 54 Mbit/s) and Native 802.11 attributes (one ERP PHY with the
  b/g rates, ExtSTA, algorithm pairs open/none, open/WEP and RSNA-PSK/CCMP).
  **Trap:** the open/WEP pairs must stay although WEP is not implemented (a
  WEP connect request is refused). `nwifi.dll`'s ExtSTA layer
  (`UpdatePrivacySupported`) marks the adapter privacy-capable only if a pair
  has the enabled authentication algorithm and a cipher other than none;
  otherwise it refuses `OID_DOT11_EXCLUDE_UNENCRYPTED` (even FALSE) itself,
  the log shows `[WLANSEC] MSMSetExcludeUnencrypted failed, Error 50` and no
  connect request ever reaches the driver. On USB
  detach `NdisDeregisterAdapter` halts it before the USB side stops. Built
  with `NDIS60_MINIPORT` and the defines of the in-tree `ar6k2_nwf` sample.
- The general attributes report the media as connected, as `ar6k2_nwf`
  does; the association state goes through the DOT11 indications.
- OIDs: about 120, listed in `s_aSupportedOids`. Single values (BOOLEAN /
  USHORT / ULONG) live in a table (`s_aValues`, settable ones keep what the
  OS sets, reset by `OID_DOT11_RESET_REQUEST` with `bSetDefaultMIB`); lists
  and structures are built per query. Nothing is pended. Unknown sets are
  accepted, unknown queries return `NDIS_STATUS_NOT_SUPPORTED`. Queries and
  methods are logged the first time each OID is seen, sets the first 20 times
  (`OID query|set|method 0x... len -> status`).
- Scan: `OID_DOT11_SCAN_REQUEST` wakes the scan thread for one sweep and
  returns; when the sweep ends the miniport indicates
  `NDIS_STATUS_DOT11_SCAN_CONFIRM` with the request's `RequestId`. A request
  while one is running gets `NDIS_STATUS_DOT11_MEDIA_IN_USE`. The scan is
  passive whatever the request asks (no probe requests).
- `OID_DOT11_ENUM_BSS_LIST` (query or method): a `DOT11_BYTE_ARRAY` of packed
  `DOT11_BSS_ENTRY`s (each built in an aligned local and copied, because the
  64-bit fields of a packed entry can be unaligned): PHY 0, centre frequency
  in MHz, BSSID, type from the capability bits, last RSSI, link quality
  (-100 dBm = 0 .. -50 dBm = 100), beacon interval, TSF, host time,
  capability, IEs. `OID_DOT11_FLUSH_BSS_LIST` empties the table.
- `OID_DOT11_RESET_REQUEST` ends a link first (see below), then completes
  with `DOT11_STATUS_RESET_CONFIRM`.
- `OID_DOT11_CONNECT_REQUEST` copies the desired SSID and the algorithms set
  before, indicates `NDIS_STATUS_DOT11_CONNECTION_START` (infrastructure) and
  hands the join to the scan thread; `OID_DOT11_DISCONNECT_REQUEST` waits for
  the scan thread to end the link. `OID_DOT11_ENUM_ASSOCIATION_INFO` returns
  the AP while associated.
- Seen from CE 7 Native Wi-Fi (verified 2026-12-02): after initialize and
  a few pause/restart cycles while protocols bind, a reset request (PHY+MAC,
  default MIB), operation mode set to ExtSTA, then queries of the enabled
  algorithms, rate set and power state. It queries `OID_DOT11_STATISTICS`
  after every reset (answered with our counters, one PHY; refusing it trips a
  `DEBUGCHK` in its `extsta\init.c`) and `OID_GEN_SUPPORTED_GUIDS` (refused,
  no harm). It reads the BSS
  list after every scan confirm, first with a small buffer (overflow + bytes
  needed), then whole. Picking a network in the UI sends: reset, desired
  SSID, BSS type, authentication and cipher algorithms, exclude unencrypted,
  then the connect request (after a scan if one is pending).
  `OID_DOT11_MEDIA_STREAMING_ENABLED` arrives as 4 bytes (we keep the first).
- Data path (verified 2026-12-03: DHCP, ping, web page; ~200 frames each
  way with no failed sends, USB errors or dropped frames). Native Wi-Fi
  hands the miniport complete 802.11
  data frames (header + LLC/SNAP + payload) and expects the same back; it
  does the Ethernet conversion and filtering itself.
  - Send: `MiniportSendNetBufferLists` copies each `NET_BUFFER` out
    (`NdisGetDataBuffer`) into a transmit slot (see Transmit below), then
    completes the NBLs before returning; a USB error of such a frame shows up
    only in the counters and an error line. Refused
    with `NDIS_STATUS_PAUSED` while paused, `NDIS_STATUS_MEDIA_DISCONNECTED`
    while not associated.
  - Receive: while associated the RX thread passes data frames to
    `RtwnNdisRxData`, which keeps those from the AP (FromDS, transmitter =
    BSSID) to our MAC or to a group (not our own group frames relayed back),
    drops null-function frames, strips CCMP from protected ones (see WPA2
    below), turns QoS data
    into plain data (QoS control removed), and indicates the frame with a
    `DOT11_EXTSTA_RECV_CONTEXT` (PHY 0, centre frequency, RSSI, rate) and
    `NDIS_RECEIVE_FLAGS_RESOURCES`: one preallocated NBL/MDL/buffer, reused
    as soon as the call returns, so `MiniportReturnNetBufferLists` is never
    called. The indication runs under `csNdis`, as do pause and halt.
  - The miniport starts paused (after initialize) and runs between restart
    and pause.
  - Log: the first 3 data frames each way (`TX data n:` / `RX data n:` with
    length, frame control, address, EtherType, RSSI) and, every 30 s while
    connected when they moved, `data: TX n (failed sends, USB errors, ZLP),
    RX n indicated, n dropped`. The disconnect line gives the totals.
- Not done: WEP, TKIP.

## Transmit and connect (`rtwlanutx.c`, `rtwlanuconn.c`)

Connect verified 2026-12-03 with an open 802.11b/g AP on channel 11 at
-58 dBm: authenticated on the first try (22 ms), associated (AID 1, 40 ms, 2
frames sent); the OS accepted the association and connection completions and
reported the connection as succeeded. Beacon loss verified 2026-12-03 (router
unplugged): link ended after 10 s, the OS tore the connection down (security
port deleted, reset request, DHCP released). Untested so far: the AP ending
the link (deauthentication / disassociation), reconnecting when the AP returns.
CE 7's wireless dialog has no Disconnect command (only Connect, Configure,
Delete in `netui`), so a user-initiated disconnect cannot be tested from it.
`UIO: Unknown indicated status [0x40030008]` after a disconnect is NDISUIO not
knowing `NDIS_STATUS_DOT11_DISASSOCIATION`; harmless. A network stays in the
list reported to the OS for 60 s after its last beacon, so the OS still lists
an AP that has just gone.

- Transmit: each frame is a bulk OUT transfer of a 32-byte descriptor and the
  frame without FCS. Management frames go one at a time from one buffer
  (`csTx`), waited for. Data frames are copied into one of 128 slots
  (`RTWN_TX_SLOTS`, `csTxData`) and queued; 8 transfers are in flight at a time
  (`RtwnTxKick`, from the sender or, when a transfer ends, from the TX thread).
  Sequence and packet numbers are given out when a frame is issued. A send
  blocks while 16 slots are in use, one from the RX thread only when all are.
  Descriptor settings from OpenBSD `urtwn_tx_fill_desc`; checksum = XOR of
  the first 16 16-bit words, at byte 28. Management and group-addressed
  frames: management queue, MAC ID 0, 802.11b rate table, fixed CCK
  1 Mbit/s, first OUT endpoint (high queue, which also carries the
  management queue). Unicast data: best-effort queue, 802.11b/g rate table,
  (802.11b table for an AP without OFDM rates; for 802.11n see below), rate
  fallback limits `0x0001ff00`, rate from rate control with a TX report
  requested (`CCX_RPT`), second OUT endpoint (normal queue; OpenBSD's
  mapping for two endpoints). Hardware sequence numbers except for
  802.11n data. A transfer that is a
  whole number of USB packets is followed by a zero-length packet (logged
  the first time; verified with 420-byte pings on an open 802.11b/g network); `dwchci` sends one for a 0-byte
  transfer.
- Join (`RtwnConnect`, scan thread): open networks (authentication open,
  cipher none) or WPA2-PSK (RSNA-PSK, CCMP); anything else ends with
  candidate list exhausted. Picks the strongest network heard in the last
  60 s with the desired SSID and the matching privacy bit, after one sweep if
  none; for WPA2 the AP's RSN element must offer pairwise CCMP and PSK, a
  CCMP group cipher and no required management frame protection; tunes its
  channel; indicates the
  association start; open system authentication (3 tries, 300 ms each), then
  association (3 tries, 500 ms each; capability ESS plus the AP's short
  preamble / short slot bits, listen interval 10, SSID, rates 1-18 Mbit/s,
  for WPA2 an RSN element, extended rates 24-54, for an 802.11n AP the HT
  capabilities and WMM elements). Then the MAC gets the BSSID, beacon interval, slot
  time, `MSR` infrastructure and `RCR.CBSSID_DATA`, and the OS gets the
  association completion (active PHY 0, then the beacon, association request
  and response bodies without MAC headers), the connection completion and a
  link state "connected". A failure after the association start indicates
  the association completion with the reason (unreachable, refused with the
  AP's status code, cancelled) and a failed connection completion.
- The RX thread queues management frames that the AP being joined addresses
  to us (authentication, (re)association response, deauthentication,
  disassociation, action; 4 slots) for the scan thread.
- While connected: the AP's deauthentication / disassociation, or no beacon
  from it for 10 s, ends the link (disassociation indicated with the
  `PEER_DEAUTHENTICATED` / `PEER_DISASSOCIATED` reason or `UNREACHABLE`, link
  state disconnected). Scan requests are confirmed without a sweep (leaving
  the channel would lose the link). A disconnect or reset request sends a
  deauthentication (reason 3) and indicates the disassociation.

## Rate control (`rtwlanurate.c`)

AMRR on the 802.11b/g rates (1-54 Mbit/s), or with 802.11n on MCS 0-7 (first
rate MCS 3) and, below them, CCK 1-5.5M if the AP has them; fed by per-frame TX reports, as OpenBSD
`urtwn` does for these chips.

Verified 2026-12-03 on both chips. RTL8188EU: from the first rate to 54M
within ~10 s of traffic on both test APs (radunet, an AP without 802.11b
rates, `0xff0`, first rate 9M; linksys, b/g, first rate 11M), 5-10 % of
frames retried. The RTL8188FTV reaches 54M on both as well, about 5 % retried
(2026-12-29, since its receive filter is set right, see "RTL8188FTV
differences").

- At association (`RtwnRateInit`): the AP's rates from the Supported /
  Extended Supported Rates elements of the association response (else the
  beacon); an AP without OFDM rates gets the 802.11b rate table (RAID), so
  the chip's own fallback never picks an OFDM rate (`rtwn_r88e_ra_init`).
  First rate CCK 11M (the fixed rate used before), or the fastest supported
  rate below it. Logged as `rates 0x... (basic 0x...), ... table, first TX
  rate ...` (bit n = hardware rate index n: 0-3 CCK 1-11M, 4-11 OFDM 6-54M).
- Unicast data frames set `TXDW2.CCX_RPT`. Reports: RTL8188E `RPT` = 1
  (TX1) in `RXDW3`, body `r88e_tx_rpt_ccx` (`PKT_OK`, retry count); RTL8188F
  C2H event 3 (`TX_REPORT`) with `r92e_c2h_tx_rpt` (`RETRY_OVER` /
  `LIFE_EXPIRE`, retry count). Both layouts verified: RTL8188E reports are
  8 bytes, e.g. `82 40 07 90 ...` = `INT_CCX`, `PKT_OK`, 7 retries;
  RTL8188F C2H events are 10 bytes, `03 <seq> <rptb0> <macid> <retries> ...`
  with the sequence counting up. The first 3 per adapter are logged raw
  (`TX report n:`).
- Every 2 s while connected (`RtwnRateUpdate`, `ieee80211_amrr_choose`):
  with more than 10 reports in the period, fewer than 10 % retried = success,
  more than a third = failure. A success after the threshold of successful
  periods (1, doubled up to 10 after an increase that failed at once) moves
  one rate up, a failure one rate down, in order of speed (11M sits between
  9M and 12M). Unlike OpenBSD, every report counts as a frame sent and a
  failed frame as retried (OpenBSD counts only successes, so a rate where
  every frame fails would never be left).
- Log: `TX rate a -> b (n reports, m retried or failed)` for the first 20
  changes per connection; with the 30 s data line `rate: TX ..., n up, n
  down; TX reports n (retried, failed), n other reports`.
- The send speed indicated to the OS is the fastest rate of the connection:
  54, 65 or 72.2 Mbit/s (the receive speed is always 100, see below).

## 802.11n (`rtwlanuht.c`, `rtwlanutx.c`)

20 MHz, one stream (MCS 0-7, up to 65 Mbit/s, 72 with the short guard
interval), A-MPDUs both ways, on both chips.

Verified 2026-12-29 with the RTL8188EU on a Pi 3 B, WPA2 AP with 802.11n on
channel 4 at about -40 dBm, `wlantest tcp`: send 48 Mbit/s (20 with 802.11g),
receive 43 Mbit/s (14), both at once 22-25 and 19-21 Mbit/s. 150000 frames sent without a failed send
or USB error; no frame dropped as a replay. An 802.11b/g AP works as before,
also when switching between the two. Not tested: a
weak signal, A-MSDUs and block ack requests (none was received).

RTL8188FTV, same place and day: send 45-47 Mbit/s (23 with 802.11g), receive
36-43, both at once 20 and 21 Mbit/s, no failed sends or USB errors.

Pi 1 B (RTL8188EU, 2026-12-29): the CPU is the limit, up to 28 Mbit/s send and
14-15 receive on radunet with 802.11n, 19 and 14-15 on linksys, both at once 10
and 8 (radunet) or 9 and 8 (receive and send). RTL8188FTV, with 32: 26 send and 13-14 receive on radunet, 21 and 15 on
linksys, both at once 9 and 9 or 9 and 8.

**Keep many receive transfers queued.** On a Pi 1 the RTL8188FTV fills a transfer with 1.8 KB
on average. With 4 queued the chip's receive FIFO overflowed (`HISRE` bit 8), frames
the AP had counted as delivered were lost, and TCP stayed at 8.5 Mbit/s with the CPU 40 %
idle; 16 gave 12 and 32 gives 14, where the CPU is the limit. A smaller A-MPDU limit
in our capabilities and a higher USB aggregation threshold did not help.

**1080p HDMI on the Pi 1 B can disturb channel 4, depending on how the adapter sits.** With the
RTL8188EU in the Pi's own USB port, radunet (channel 4, -41 dBm) once ran at MCS 1-2 with a third
of the frames retried (4-11 Mbit/s send, 3-7 receive, 802.11g no better) in every
boot at 1920x1080, and at MCS 7 with 1280x720 or HDMI off. After the adapter
had been unplugged and plugged in again it ran at MCS 7 at 1080p too; the reason was not found
(position or contact are guesses). linksys on channel 11 was not affected, nor were
the RTL8188FTV and the Pi 3 B. If it happens: plug the adapter in again, use
`hdmi_group=1` and `hdmi_mode=4` (720p) in `config.txt`, or another channel.

Sending and receiving at once depends on three things (without them receiving
got 3-8 Mbit/s):

- **The RX thread must not wait for the transmit path.** TCP sends its
  acknowledgements, and most data once a connection runs, from the receive
  indication. While the thread waited for a free slot frames were lost, and the
  AP fell back to MCS 0-4 (presumably the chip's receive buffer overran).
- **CE's TCP takes its receive window from the link speed the driver reports**:
  16 KB below 100 Mbit/s, 64 KB from there (`TcpAdjustDefaultTcbRcvWnd` in
  `tcpip.dll`). So `RtwnIndLinkState` always reports 100 Mbit/s for receiving; only
  the send speed is the real one.
- Plain TCP acknowledgements overtake queued data: 19-21 instead of 15 Mbit/s
  received while sending.

- Join: 802.11n is offered when the AP's beacon has HT capabilities, HT
  operation and a WMM element, and is used when the association response has
  the HT capabilities and WMM. Log: `802.11n on (both ways): AP capabilities
  ...` or `802.11n off (...)`.
- Receive: the AP asks for a block ack session per traffic ID (ADDBA request,
  TID 0-7); the scan thread sets up the reorder window (64 frames) and then
  answers. The chip sends the block acks by itself.
- Frames the AP had to repeat arrive after newer ones. The window hands them
  up in order, **before** the CCMP replay check, which drops any frame whose
  packet number is not higher than the last. It moves on past a missing frame
  when newer frames push it, on a block ack request (`RXFLTMAP1` lets only
  this control frame through) or after 60 ms.
- Only the first frame of an A-MPDU has a PHY status (from FreeBSD): frames
  without one get the last measured RSSI.
- A-MSDUs are split into single frames (`RtwnNdisRxData`). They are refused
  inside A-MPDUs (in the ADDBA response).
- Log every 30 s: `802.11n RX: MCS0-7 ...; n out of order, n given up, n old
  (received twice or too late), n BAR, n A-MSDU`.
- Send: unicast data becomes QoS data (TID 0) with our own sequence numbers,
  sent at MCS rates with the 802.11n rate table (`RAID`), short guard interval
  if the AP receives it. Once the keys are set the scan thread asks the AP for
  a block ack session (ADDBA, at most 3 tries per connection: `our block ack
  request: status 0, window 64`). From then on the descriptors allow
  aggregation (`AGGEN`, `MAX_AGG`, the AP's MPDU spacing) and ask for an RTS
  at OFDM 24M; the chip builds the A-MPDUs. Log: `802.11n TX: aggregation on,
  n frames with it, n waits for a free slot (n of the RX thread), n TCP
  acknowledgements first`.
- With aggregation the chip sends about one TX report per 7 frames, not one
  per frame.

## WPA2 (`rtwlanukey.c`)

WPA2-PSK with CCMP; the chip encrypts and decrypts, the driver handles the
CCMP header. Native Wi-Fi runs the 4-way handshake itself (EAPOL over the
data path) and then sets the keys. Several points are taken from
Microsoft's prebuilt `rtlnwifi.lib` (CE 7 public tree, disassembled) and
OpenBSD `urtwn`/`rtwn`.

Verified 2026-12-03 with a WPA2-PSK (CCMP) AP on channel 4 at -43 dBm, after
switching over from an open network: handshake done, pairwise key and group
key 2 installed, network usable; after about 2 minutes 2539 frames sent
encrypted and 4442 received decrypted, with 0 ICV/MIC errors, 0 frames
without a key and none marked `SWDEC`. The OS sets the pairwise key as a
28-byte `DOT11_KEY_ALGO_CCMP` (direction both) and the group key the same
way. 2 frames were dropped as replays (presumably retransmissions the AP
sent again with the same PN).

- Association request: RSN element version 1, group cipher = the AP's
  (CCMP), one pairwise suite CCMP, one AKM suite PSK, capabilities 0, no
  PMKID (the OS reads it back from the association completion).
- Keys: `OID_DOT11_CIPHER_KEY_MAPPING_KEY` (a `DOT11_BYTE_ARRAY` of
  `DOT11_CIPHER_KEY_MAPPING_KEY_VALUE`) is the pairwise key,
  `OID_DOT11_CIPHER_DEFAULT_KEY` (index 1-3) the group keys. CCMP only; key
  material either the bare 16 bytes or a `DOT11_KEY_ALGO_CCMP` (initial PN,
  length, key; the form `rtlnwifi.lib` accepts). Log lines:
  `key mapping key: ...`, `default key n: ...`, then
  `pairwise key (CCMP, <mac>) installed` / `group key n (CCMP) installed`.
- Key CAM (OpenBSD layout): entries 0-3 group keys by key index (zero MAC),
  entry 4 the pairwise key (AP MAC, key id 0). Writing an entry: each word
  through `CAMWRITE` (0x674) then `CAMCMD` = polling | write | address; CTL0
  (algorithm AES, key id, MAC bytes 0-1, valid) last. `SECCFG` and
  `CR_ENSEC` are set by the radio init. All keys are cleared (CAM clear
  command) at every join, on link loss and on reset requests.
- Transmit: a data frame is encrypted when the pairwise key is set and its
  send context (`DOT11_EXTSTA_SEND_CONTEXT`) does not exempt it always. The
  driver inserts the 8-byte CCMP header (PN0, PN1, 0, key id | ExtIV, PN2-5;
  48-bit PN from 1, per adapter), sets the Protected bit and descriptor
  `CIPHER` = AES; the chip appends the MIC. Without a pairwise key a frame
  that is not exempt is refused on a protected link (`send before the
  pairwise key is set`), as `rtlnwifi.lib` does.
- Receive: the chip decrypts and leaves the CCMP header and the 8-byte MIC
  in place (`RCR.APP_MIC`). The driver checks ExtIV, that the key exists
  (group by key id, pairwise) and the PN replay counter (per TID for
  pairwise, per key for group; starts at 0), strips header and MIC and
  clears the Protected bit, as `rtlnwifi.lib` does. With
  `OID_DOT11_EXCLUDE_UNENCRYPTED` set, unencrypted frames pass only for
  EtherTypes on `OID_DOT11_PRIVACY_EXEMPTION_LIST`, and EAPOL always while
  there is no pairwise key. The OS sends the EtherType in network byte
  order (EAPOL arrives as the USHORT `0x8e88`: action 2, unicast); both byte
  orders are matched anyway.
- `RXDW0` bit 27 (`SWDEC`) means the chip did not decrypt the frame:
  verified on the RTL8188FTV, where group frames that arrived before the
  group key was in the CAM came with cipher 0 and `SWDEC`, and a few more
  just after the keys were set. Such frames are dropped before the replay
  check (their body is ciphertext: before this rule 5 were passed to the OS,
  one logged with a garbage EtherType). On decrypted frames the descriptor's cipher field reads 4 (AES).
- Log: the first 3 protected frames received (`RX protected n:` key index,
  PN, descriptor cipher / `SWDEC` bits, result), `first encrypted send`, and
  every 30 s a `keys:` line (encrypted sends, sends without a key,
  decrypted, replays, no key, bad header, unencrypted dropped, not
  decrypted (`SWDEC`), ICV/MIC errors).
- `SECCFG` as set by the radio init (default-key bits included) works with
  the pairwise CAM entry.
- Not supported: TKIP group keys (would need software Michael MIC), WEP,
  management frame protection.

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
