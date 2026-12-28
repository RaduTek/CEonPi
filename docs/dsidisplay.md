# DSI display: touch screen and backlight

Status: **working on a Pi 3** with a 5" 800x480 capacitive DSI panel
(verified 2026-12-06): `SET_BACKLIGHT` levels 10..255 change the brightness
(reply value 0); the firmware accepts `SET_TOUCHBUF` with the `0xC0000000` bus
alias, fills the buffer, and taps and drags arrive over the whole screen
(0..799 x 0..479, no scaling or flipping needed). Not tested on the Pi 1.
What is not marked verified comes from the firmware interface as the Raspberry
Pi Linux drivers use it.

The Raspberry Pi 7" display and DSI panels that copy its design (for example
5" 800x480 capacitive panels) need no configuration for the picture: the
VideoCore firmware finds the display at boot, drives the DSI link and shows
the framebuffer on it. The display's touch controller (FT5406 type) and its
backlight controller sit on the display's own I2C bus, which only the
firmware drives. The two drivers here use the firmware for both, as Raspberry
Pi OS did before KMS. They are shared by both BSPs (`platform\raspi`).

## Using it

Catalog items (both BSPs):

- **Touch screen: DSI display (firmware)** (`BSP_DSITOUCH`): `dsitouch.dll`.
  Sysgen adds Touch Screen (`SYSGEN_TOUCH`, tchproxy) **and** the mouse cursor
  (`SYSGEN_CURSOR`); tchproxy then comes from `common.bib`/`common.reg`.
  With the USB touch screen driver in the image as well, the DSI touch screen has
  priority ([usbtouch.md](usbtouch.md#together-with-the-dsi-touch-driver)).
- **Backlight: DSI display (firmware)** (`BSP_DSIBACKLIGHT`): `dsibkl.dll`
  (`BKL1:`) and the control panel applet **Brightness** (`bklcpl.cpl`). Sysgen
  adds Backlight driver support, Common Controls and Control Panel.

After selecting an item, run a full Sysgen (or Build Solution), not a BSP-only
build (see the `oemmain.lib` trap in AGENTS.md).

Touch registry, `HKLM\Drivers\Touch\Dsi` (`platform.reg`); `Priority256` is in
`HKLM\Drivers\Touch`:

| Value | Default | Meaning |
|---|---|---|
| `PanelWidth`, `PanelHeight` | 800, 480 | The touch controller's coordinate range; samples are scaled from it to the desktop size |
| `SwapXY`, `FlipX`, `FlipY` | 0 | For a sensor mounted differently from the panel, applied in this order: swap, mirror X, mirror Y. Not needed for a [rotated display](display.md#rotation) |
| `PollMs` | 17 | Poll interval; the firmware copies the controller about 60 times a second |
| `Priority256` | 109 | Poll thread priority (tchproxy uses it for its thread too) |
| `LogTouches` | 1 | Debug builds only (`DEBUGMSG`): 0 quiet, 1 one line per finger down/up, 2 also every raw sample |
| `BusOffset` | `RASPI_DMA_BUS_OFFSET` | Added to the buffer's physical address for the firmware |

Backlight registry, `HKLM\Drivers\BuiltIn\Backlight`: `DimLevel` (16, the
level while dimmed), `LogChanges` (1: log every level sent; debug builds only,
retail builds log the first level and failures). The user's level
is `HKCU\ControlPanel\Backlight\Brightness` (1..255, default 255), written by
the Brightness applet.

## How it works

### Touch (`src\drivers\dsitouch`)

- PDD under the CE 7 touch stream MDD (`tchstreammdd.lib`), loaded by tchproxy
  from `HKLM\Drivers\Touch`. Not under `Drivers\BuiltIn`: tchproxy waits up to
  2 minutes for a BuiltIn touch driver, so a driver that fails to load (no
  touch screen) would stall GWES; loaded by tchproxy, a failure only costs the
  touch input.
- At init the driver allocates one uncached page (`AllocPhysMem`) and passes
  its bus address to the firmware with property tag `SET_TOUCHBUF`
  (`0x0004801F`; reply value 0 = accepted, also when no panel is connected). If the firmware refuses, it asks
  for the firmware's own buffer with `GET_TOUCHBUF` (`0x0004000F`; 0 = no touch
  screen found) and maps that. Both tags are in the frame buffer group, so the
  OAL's `IOCTL_HAL_MY_MAILBOX_PROPERTY` accepts them. The page is never freed:
  there is no known way to tell the firmware to stop writing it.
- Buffer layout (63 bytes): device mode, gesture id, number of points (0..10),
  then 10 points of 6 bytes `xh xl yh yl pressure area`. x = `(xh & 0x0F) << 8 |
  xl`, y = `(yh & 0x0F) << 8 | yl`, touch id = `yh >> 4`, event = `xh >> 6`
  (0 down, 1 up, 2 contact, 3 none; 0 and 2 mean touching). After each read the
  driver writes 99 into the point count; the firmware writes 0..10 there when
  it has copied the controller again, so 99 means "nothing new".
- Alone in the image, the driver loads even if no data arrives. Called by
  `usbtouch.dll` (`DsiTouchPddInit`), it reports "no panel" after 500 ms without data.
- Single touch: the first touching finger is followed until it lifts. Samples
  go to the MDD as `TOUCHEVENTF_CALIBRATED` in quarter pixels (tchproxy's
  `SUBPIXEL_ACCURACY` 4), so tchproxy skips its calibration. The desktop size
  comes from the firmware (tag `0x00040003`, physical display size).
- Rotation ([display.md](display.md#rotation)): with `display_lcd_rotate` the firmware leaves the touch
  coordinates as the sensor has them, and the driver turns them. With `lcd_rotate=2` the firmware turns
  them itself, so the driver only logs that setting. **The 5" test panel ignores `lcd_rotate`**: the
  picture stays upright and the touch is inverted on both axes. Use `display_lcd_rotate=2` there.
- Power: sampling continues in D0..D2 (so a touch ends the user-idle dimming),
  pauses in D3/D4.

### Backlight (`src\drivers\dsibkl`, `src\apps\bklcpl`)

- PDD under the CE 7 backlight MDD (`backlight_mdd.lib`). Sends property tag
  `SET_BACKLIGHT` (`0x0004800F`) with a level 0..255 (0 = off). A negative value
  in the reply means the firmware could not change it (as in Linux
  `rpi_backlight.c`).
- Level: D0 = user level x MDD level / 255 (the MDD level is 255 unless an
  application sets another with `IOCTL_BKL_SET_SETTINGS`); D1 = the lower of
  the user level and `DimLevel`; D2..D4 = 0. `SupportedDx` is D0, D1, D4.
- With the default power timeouts (`common.reg`): `ACUserIdle` 60 s -> UserIdle
  -> backlight D1 (dimmed); `ACSystemIdle` 300 s later -> SystemIdle -> D4 (off,
  the display driver goes to D4 too). Input returns to On.
- The MDD watches `HKCU\ControlPanel\Backlight` (`RegKey`/`RegSubKey`) and
  calls the PDD when it changes. The applet also sends `IOCTL_BKL_FORCE_UPDATE`
  to `BKL1:` after each slider move, which works even when the key did not
  exist when the MDD started (a hive from before the item was added). OK in
  the applet flushes `HKCU`; X restores the old level.
- The driver tells the MDD the level it asked for even if the firmware fails,
  so a display without backlight control does not upset power management.

## Traps

- `SYSGEN_TOUCH` alone makes GWES build the touch-only cursor
  (`TouchCursorOnly`, `winceos.bat`): the USB mouse still works but its pointer
  disappears. The item therefore sets `SYSGEN_CURSOR=1` as well
  (`MouseAndTouchCursor`).
- The BSP no longer sets `BSP_NOTOUCH` (a standard variable: with it,
  `common.bib`/`common.reg` leave tchproxy out). It used to, and with it the
  first test had no tchproxy at all. tchproxy's entries are behind
  `CE_MODULES_TOUCH`, so images without the touch item have none. An image that
  gets Touch Screen from another component (the Display control panel selects
  it) without this item runs tchproxy with no touch driver, and GWES then waits
  120 s for one with the boot splash on the screen (seen on the Pi 1). raspi1's
  `platform.reg` therefore sets `HKLM\System\GWE\TouchProxy`
  `DriverLoadTimeoutMs` to 0 without the item; raspi2's does not yet.
- The power manager sends the backlight no D0 at boot (the MDD already starts
  in D0), so `PddInit` applies the saved level itself; otherwise the backlight
  stays at the firmware's full level until the next change.

## Open questions (to check on the first test)

- The Pi 1: whether its firmware accepts `SET_TOUCHBUF` (the `GET_TOUCHBUF`
  fallback is untested) and whether the `0x40000000` bus alias works for the
  touch buffer.
- The coordinate range of panels other than the 7" display (`PanelWidth`,
  `PanelHeight`; the `raw` lines of `LogTouches`=2 show it).
- Whether the firmware still fills the buffer with an HDMI display attached as
  well (it drives only one display without KMS).
