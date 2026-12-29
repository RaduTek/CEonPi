# Status (ACT) LED heartbeat

Both BSPs blink the board's status LED while the system runs: one second on, one second off.
A steady LED (on or off) means the kernel no longer runs its tick (GPIO boards) or the
heartbeat thread no longer gets the CPU (Pi 3 Model B). Verified on a Pi 1 Model B (blinks from
`OEMInit` on) and a Pi 3 Model B (lit by `OALLedInit` during boot, blinking from about the time
the desktop appears: `statusled.dll` loads at ~7.4 s, after the SD card is mounted, and the
desktop follows about a second later; no device manager driver can start sooner).

## Using it

Nothing to select: it is part of the OAL and, on raspi2, of every image (`statusled.dll`).
Boot log line (serial or KITL; `OEMInit`):

```
[OAL] Status LED: board rev 00A02082, firmware GPIO 130, lit
[OAL] Status LED: board rev 0000000E, GPIO16 (active low), lit
```

A failed firmware set adds `[OAL] Status LED: ***set failed***, answer ...` (buffer code, tag
word, first value). On the Pi 3 Model B the driver is silent unless a toggle fails
(`statusled: ***set failed***`, once); on other raspi2 boards it logs `statusled: LED kind 1, not ours; unloading` and its Init fails
(device manager reports that the driver did not load, which is expected).

raspi2 registry (`Drivers\BuiltIn\StatusLed`): `Priority256` (default 248, just above normal
applications) and `PeriodMs` (default 1000).

## How it works

- `OALLedInit` (`platform\raspi\src\oal\oallib\led.c`, called at the end of `OEMInit`) asks the
  firmware for the board revision (property tag `0x00010002`) and picks the LED:

  | Board | LED | Source |
  |---|---|---|
  | Pi 1 A/B (old codes 0x02-0x0F, type 0/1) | GPIO16, active low | Linux DT |
  | Pi 1 A+/B+ (0x10, 0x12, 0x13, 0x15, type 2/3), Pi 2 B (type 4) | GPIO47, active high | Linux DT |
  | Zero, Zero W (type 9, 0x0C) | GPIO47, active low | Linux DT |
  | Pi 3 B (type 8) | firmware expander GPIO 130 (128 + 2) | Linux DT, `raspberrypi-exp-gpio` |
  | Pi 3 B+/A+ (type 0x0D/0x0E) | GPIO29, active high | Linux DT |

  Anything else (Compute Modules, newer boards) gets no LED. A GPIO LED is set to output and
  lit there.
- GPIO LED: the 1 ms tick ISR (`intr.c`, core 0) calls `OALLedTick`, which toggles it every
  1000 ms. `OEMWriteDebugLED` (KITL's LED debug zone) drives the same LED.
- Pi 3 Model B: the LED is on the firmware's GPIO expander, reachable only with the "set GPIO
  state" property tag `0x00038041` (expander GPIO, state), a mailbox round trip the ISR cannot
  make: its reply comes through the read FIFO that synchronous callers on other cores poll, so
  the ISR could take their reply (and they would wait for their timeout). `statusled.dll` (`platform\raspi\src\drivers\statusled`, raspi2 only) asks the OAL for
  the LED kind with `IOCTL_HAL_MY_STATUS_LED` (`raspi_ioctl.h`) and, for `RASPI_LED_FIRMWARE`,
  toggles it from a thread with the same IOCTL (which runs under `ioctl.c`'s critical section,
  so it is serialized with the other mailbox users).
- Trap (verified on a Pi 3 B): the firmware answers "set GPIO state" with the buffer code OK
  (`0x80000000`) but leaves the tag's response word 0 (no response bit, no length), so
  `OALMailboxPropertyTag` returns FALSE although the LED changed. The firmware leaves this LED
  off at boot; `OALLedInit` lights it. No "set GPIO config" (`0x00038043`) is needed. `LedFirmwareWrite` counts that
  answer as success, reading the codes from `g_adwPropLastAnswer` (`ioctl.c`). Registry `Order` 0: first of the built-in
  drivers.
- raspi1 `startup.s` no longer touches GPIO16: on a B+ or Zero it is a free header pin.

## Open questions

- Only the Pi 1 Model B and Pi 3 Model B rows are verified; the others come from the Linux
  device trees.
