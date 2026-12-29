# USB HID multitouch screens

Status: **working on a Pi 1 Model B and a Pi 3 Model B** (verified 2026-12-26) with an ELO monitor
(Atmel maXTouch digitizer, 10 fingers, 1920x1080) behind the monitor's own USB
hub: taps, drags, ten fingers at once, unplugging with a finger down and
plugging in again, booting without the monitor's USB, a mouse and a keyboard
alongside, and panning and pinch to zoom in Internet Explorer. No
other touch screen was tested.

`usbtouch.dll` drives touch screens that follow the USB HID standard, the ones
that work in Windows 7 and later without a driver of their own. It takes the
report layout from the device, so nothing in it is specific to the ELO.

## Using it

Catalog item (both BSPs): **Touch screen: USB HID multitouch**
(`BSP_USBTOUCH`, `Device Drivers\Touch`). It can be in the image together with
the DSI display's touch driver; [one of them works](#together-with-the-dsi-touch-driver). It needs the USB host
controller item. Sysgen adds Touch Screen, USB HID and the mouse cursor. After
selecting it, run a full Sysgen (or Build Solution).

Registry, `HKLM\Drivers\Touch` (`platform.reg`):

| Value | Default | Meaning |
|---|---|---|
| `MaxContacts` | 10 | Fingers reported to CE, 1..16; 1 = single touch |
| `SwapXY`, `FlipX`, `FlipY` | 0 | For a sensor mounted differently from the screen, applied in this order: swap, mirror X, mirror Y. Not needed for a [rotated display](display.md#rotation) |
| `Priority256` | 109 | Report thread priority (tchproxy uses it for its thread too) |
| `LogTouches` | 0 | All builds: 1 = one line per finger down/up, 2 = also the report descriptor and raw reports |

`LogTouches` and the orientation are read again when the monitor is plugged in.
For a touch screen that does not work, `LogTouches`=2 shows what it reports.

### Together with the DSI touch driver

Status: verified on a Pi 3 (2026-12-28) with the DSI panel, the ELO monitor and both. With `BSP_DSITOUCH` in the image as well, a DSI touch screen found at boot
is used and USB touch screens are ignored until the next boot. Without one, everything works
as described here.

tchproxy opens one touch driver, so it loads `usbtouch.dll`, whose `TchPdd_Init` first calls
`DsiTouchPddInit` in `dsitouch.dll`. That waits up to 500 ms for the firmware to write touch
data (without a panel it accepts the buffer all the same, but never writes to it; with one the data
is there after about 10 ms) and then takes over the MDD.
The DSI settings are in `HKLM\Drivers\Touch\Dsi` ([dsidisplay.md](dsidisplay.md)).

### What applications get

- The first finger is the mouse.
- `WM_GESTURE`, when the image has the gesture engine (`SYSGEN_TOUCHGESTURE`;
  Internet Explorer 7 selects it). A two finger pan carries the distance
  between the fingers (`GID_PAN_CONTACT_SEPARATION`): that is the pinch.
- CE 7's headers have no `WM_TOUCH`: applications do not get the ten fingers.

Microsoft's sample `cetouchview.exe` shows the gestures. It is prebuilt in
`public\common\oak\target\<cpu>\retail`; copy it with `bench.py put`.

### Pinch to zoom in Internet Explorer

IE accepts the gestures in the bit mask `GestureCapabilities`
(`HKCU\Software\Microsoft\Internet Explorer\Gesture`). `ie7.reg` sets `0xF10`,
which lacks bit `0x2`, the two finger pan, and IE then ignores every pinch.
`platform.reg` sets `0xF12` with either touch driver. IE reads it at startup.
An existing user registry on the card keeps its old value.

| Bit | Gesture |
|---|---|
| `0x2` | two finger pan (pinch) |
| `0x10` | pan |
| `0x100` | flick |
| `0x200` | hold |
| `0x400` | tap |
| `0x800` | double tap |

`AllowZoomWithPan` in the same key (not set) = 1 should let one gesture zoom
and move the page; without it, it does whichever it started as. The bits and
this value come from the code of `mshtml.dll`; `AllowZoomWithPan` is untested.

## How it works

One DLL with two halves that share one state (`src\drivers\usbtouch`):

- `hidtouch.cpp`, a client of CE's `usbhid.dll`, loaded for each HID collection
  with usage page 13 and usage 4 (touch screen):
  `HKLM\Drivers\HID\LoadClients\Default\Default\13_4`. It reads the reports
  with CE's parser (`hidparse.lib`).
- `tchpdd.cpp`, a PDD under the touch stream MDD (`tchstreammdd.lib`), loaded by
  tchproxy from `HKLM\Drivers\Touch`. It loads without a monitor attached, so
  GWES does not wait for a touch driver at boot, and it stays loaded when the
  monitor is unplugged.

Details:

- **Fingers.** Each link collection with X, Y and a tip switch is one finger. X
  and Y are scaled from the logical range in the descriptor to the desktop size
  (firmware tag `0x00040003`) in quarter pixels, marked as calibrated.
- **Rotation.** The sensor does not turn with the picture. The driver asks the OAL for the angle set in
  `config.txt` when it loads and turns the coordinates, after `SwapXY`/`FlipX`/`FlipY`.
- **Frames.** The contact count says how many fingers a frame has. The ELO has
  room for 5 in a report: with more, a second report follows with contact count
  0 and the same scan time. The driver reports a frame when it is complete, and
  drops an unfinished one when the scan time changes.
- **Up events.** A finger that is not in a frame has lifted. When the monitor is
  unplugged all fingers are lifted.
- **To CE.** Each sample set has every finger that is down, resting ones as
  MOVE: tchproxy loses the primary finger otherwise. The touch ID is the index
  in the driver's table and stays the same from down to up. Frames without any
  change are not sent.
- **Device mode.** A second collection (usage 14, `...\13_14`) has the Device
  Mode, which the driver sets to 2 (multitouch). It also reads the maximum
  contact count, as Windows does.
- One touch screen at a time; a second one is ignored.
- **CPU load** (Pi 1 B, Release, `GetIdleTime`, which misses the time in interrupt
  handlers): 6-7% idle without the monitor's USB, a steady 17% with it and nobody
  touching. The ELO sends no reports then, so the difference is probably the USB
  host driver polling the monitor's hub and touch screen (not profiled). While
  touching the desktop it varied between 9 and 100%, applications included. On a
  Pi 3 B with the monitor connected: mostly 4-9%, at most 36% during the tests.

## Traps

- **Feature reports with a report ID.** `usbhid.dll` takes the ID from the first
  byte of the buffer and transfers only what follows, but on the wire the report
  starts with its ID too. The buffer therefore has the ID twice (`FeatureAlloc`).
- Link collection 0 means "any collection" to `hidparse.lib`.
- The settings a HID client gets in `HIDDeviceAttach` are those of the matching
  registry key, not the device's: vendor and product ID are `HID_NO_INFO`.
