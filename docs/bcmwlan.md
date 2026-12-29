# Onboard Wi-Fi of the Pi 3 Model B and Zero W (`bcmwlan`)

Native Wi-Fi driver for the BCM43430 (CYW43438) chip of the Pi 3 Model B and the Zero W, an SDIO device on the Arasan
controller. The source and catalog items are in both BSPs, but only these two boards are supported: on
any other board (by revision code) the driver logs `board revision ... has no supported Wi-Fi chip`, leaves the
pins alone and does not load (verified on a Pi 1 Model B). On a Zero W start, scan
and connecting are verified, speed is not measured. Verified on a Pi 3 Model B with an open 802.11g router and a
WPA2-PSK (AES) access point: scan, connect, DHCP, traffic both ways, switching between networks,
reconnecting after a restart.

**The chip has no 5 GHz radio** (its firmware reports only the 2.4 GHz band): 5 GHz networks do not show up.

## Using it

- Catalog item **Wi-Fi: onboard SDIO (Zero W/Pi 3)** (`BSP_BCMWLAN`, Device Drivers\Network). It adds
  Native Wi-Fi (`SYSGEN_ETH_80211_NWIFI`). A full build is needed after switching it on or off.
- The SD card must be on the Broadcom SDHOST (`BSP_SDHOST_BCM`, [bcmsdhost.md](bcmsdhost.md)): the Wi-Fi
  chip needs the Arasan controller for itself.
- Needs an OAL that allows the mailbox tag 0x00038041 ("set GPIO state"): rebuild `src\oal` with it.
- Connecting: the CE window for `BCMWLAN1` opens by itself when networks are found; later, double-click its icon
  in the taskbar, tab "Wireless Information". Saved networks reconnect after a restart. After changing to another
  network, CE first tries the old DHCP lease: the new address takes 5 to 14 s.
- Do not add `SYSGEN_WIFICPL` (the other Wi-Fi control panel): it pulls in phone components and makeimg fails
  on a missing `mxip_swmgmt.vol`.

Boot log of a good start (times from power on, ready 0.6 s after the driver loads):

```
BCMWLAN: firmware loaded, 399344 + 684 bytes in 66 ms
BCMWLAN: ready after 563 ms
BCMWLAN: joining "...", <access point>, channel 4, -46 dBm
BCMWLAN: associated with <access point>, AID 11, 55 ms
BCMWLAN: pairwise key set, result 0
BCMWLAN: group key set, result 0
```

`set "mfp" failed (-23)` is normal: this firmware has no protected management frames.

Registry, `HKLM\Drivers\BuiltIn\BcmWlan`:

| Value | Default | Meaning |
|---|---|---|
| `MaxClock` | 50000000 | Highest SDIO clock in Hz |
| `Priority256` | 110 | Priority of the thread that talks to the chip |
| `Verbose` | 0 | 1 = log the chip's cores and scan events |
| `Country` | not set | Two letters: use that country's channels (untested) |

## Speed

TCP, Release build, 10 s per direction, one Pi 3 close to the access point:

| Network | Receive | Send | CPU 0 idle |
|---|---|---|---|
| WPA2, 802.11n 20 MHz | 25-26 Mbit/s | 28 Mbit/s | 65-76 % |
| Open, 802.11g (WRT54G) | 19 Mbit/s | 19 Mbit/s | 70-77 % |

The driver always reports 100 Mbit/s as the receive link speed, because CE's TCP uses a 16 KB receive window
below that and 64 KB from there (see "802.11n" in [rtwlanu.md](rtwlanu.md)). The table is from before that.
Compared on one Pi 3 with 54 and 100 reported (WPA2, 802.11n, a USB Wi-Fi adapter running next to it, which may be why
all figures are lower): receive 11 -> 20-30 Mbit/s, receive while sending 1.7 -> 6 Mbit/s, send 12-16 with both.

## Test app

`wlantest.exe` (catalog item `BSP_WLANTEST`), exit code 0 = it worked:

```
wlantest list scan
wlantest connect <ssid> [-k <file with the key>]     removes all other saved networks
wlantest forget <ssid>|-all
wlantest status
wlantest ping <address> [count] [bytes]
wlantest tcp <address> <port> <seconds> [send]
wlantest log                                         counters and the firmware's log, to the debug log
```

`-a <adapter>` before the command picks the adapter (`BCMWLAN1`, or `RTWLANU1` for the USB adapters of
[rtwlanu.md](rtwlanu.md)); without it the first Wi-Fi adapter is used. `log` is for `bcmwlan` only.

`tcp` sends from the Wi-Fi address; `ping` follows the routing table. With Ethernet connected to the same network,
a ping goes over the cable.

## How it works

`src\drivers\bcmwlan` (shared, `platform\raspi`):

| File | Content |
|---|---|
| `sdio.c` | The Arasan as a polled SDIO host: power (`WL_ON`: firmware GPIO 129 on the Pi 3 B, GPIO41 on the Zero W; chosen by board in `main.c`), pins GPIO34-39 (ALT3), 32 kHz clock on GPIO43, 4 bit at 50 MHz, card interrupt |
| `chip.c` | Backplane, cores, firmware download, frames, the bus thread, firmware commands |
| `wl.c` | Firmware settings, scan, events, join, keys |
| `conn.c` | Connection thread: what Native Wi-Fi asks for, and what it gets told |
| `wlanndis.c` | NDIS 6 miniport (Extensible Station), 802.11 <-> Ethernet frames |
| `main.c` | Loads as a stream driver (`BWL1:`), registers the adapter |

- The chip's firmware does the 802.11 work (scan, association, encryption). The WPA2 handshake is done by CE,
  which hands the keys to the driver; the firmware's own supplicant is off (`sup_wpa` 0).
- The pairwise key is set only after the last handshake frame has left, and frames of the handshake that arrive
  before the association is reported are held back.
- Power saving of the chip is off.
- `chip.c` and `wl.c` are based on OpenBSD's `bwfm` (ISC licence, notices kept).

Firmware files (`platform\raspi\files\bcmwlan`, in the image): `cyfmac43430-sdio.bin` and `.clm_blob` (Cypress, version
7.45.98, redistribution terms in `LICENCE.cypress_wlan_firmware.txt`), `brcmfmac43430-sdio.txt` (board settings; its
licence is not established). The MAC address comes from the chip, not from that file.

## Traps

- **The Arasan latches the card interrupt**: its status bit must be disabled *and* cleared each time, or the interrupt
  never ends (10 million wake-ups in minutes, and everything still seems to work).
- **Profiles belong to the Connection Manager.** While it runs, `WlanSetProfile`, `WlanConnect`, `WlanDisconnect` and
  the other profile calls of `wlanapi.dll` return 5 (access denied) to everyone, `wlantool.exe` included. Use
  `CmAddConnectionConfig` (`cmnet.h`, `cmcspwifi.h`) with the profile XML, `InterfaceSpecific` = TRUE and the
  adapter's GUID, otherwise it answers 0x32CE. Scanning and queries work through `wlanapi.dll`.
- Name such an entry after the network. With one name reused for different networks `netui.dll` crashed.
- A new entry does not take over from a connected one, and `CmAcquireConnection` failed (0x32D7); the
  test app removes the other entries. How the CE window switches is not known.
- The network list of the CE window moves when a network appears: look before clicking in automated tests.

## Not tested

WPA (TKIP), WEP, WPA2-Enterprise, hidden networks, `Country`, roaming, long runs, Checked builds, and other
boards: the Pi 3 B+ has a different chip (BCM43455) and is not supported.
