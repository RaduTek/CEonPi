# Consumer IR receiver (`cir.dll`)

Status: works on a Pi 1 Model B and a Pi Zero. Capture and the RC6 / NEC decoders verified on a
Pi 1 Model B with a GPIO18 receiver, an
RC6 MCE remote and two NEC remotes. Key injection for Windows Media Center remotes (built-in key
map) verified. NEC remotes have no key map. The raspi2 BSP (Pi 2/3) has the same items and
registry; the receiver works on a Pi 3 too.

## Use

- Hardware: a 38 kHz demodulating IR receiver module (TSOP38238, VS1838B, ...) powered from
  **3.3 V** (its output goes straight to the GPIO). Output to GPIO18 (header pin 12) by
  default. The pin gets the internal pull-up.
- Catalog items: "Consumer IR receiver (GPIO)" (`BSP_CIR`, `cir.dll`, `Device Drivers\Input`)
  and "IR receiver test (irtest.exe)" (`BSP_IRTEST`). The OAL part is always built in.
- Registry `HKLM\Drivers\BuiltIn\CIR` (`platform.reg`):
  - `Pin`: GPIO of the receiver output, bank 0 only (0..31). The status LED (GPIO16) is
    refused, UART0 TX/RX (GPIO14/15) while UART0 is KITL or COM1, and GPIO17 too if the image
    has "GPIO17 mode: use as RTS for UART0" (`BSP_UART_RTS`). See `docs\serial.md`.
  - `SysIntr`: `SYSINTR_CIR` (23).
  - `FrameGapMs`: a space at least this long ends a frame (default 10; the longest space inside
    an NEC or RC6 frame is 4.5 ms).
  - `Priority256`: IST priority (default 140).
  - `LogFrames`: 0 none; 1 one line per frame (the decoded code, or the durations of a frame
    with at least 4 durations that was not decoded); 2 the durations of every frame. 1 and 2
    also log every key down / up.
  - `MceKeymap`: 1 (default) Media Center remote buttons send keys; 0 off (frames only).
  - `KeyUpMs`: a held key goes up this long after the last frame (default 250).
  - `RepeatDelayMs`: auto-repeat starts this long after the press (default 500).
- `irtest.exe` shows every frame: protocol, scancode, address, command, toggle / repeat, and the
  durations of undecoded frames (`+` marks, `-` spaces, in us). `irtest /raw` shows the durations
  of every frame.
- Applications: `CIR1:` with `IOCTL_CIR_GET_FRAME` (`src\sharedinc\cirapi.h`, which also documents
  the decoded fields).

## Protocols

| Protocol | `dwProtocol` | Scancode / address / command |
|---|---|---|
| NEC | `CIR_PROTO_NEC` | address byte, command byte (both with valid inverses) |
| NEC extended | `CIR_PROTO_NECX` | address = first byte << 8 \| second byte, command byte |
| NEC 32-bit | `CIR_PROTO_NEC32` | no valid inverse in the command: 16-bit address and command |
| RC6 mode 0 | `CIR_PROTO_RC6_0` | 16 bits: address high byte, command low byte; trailer = toggle |
| RC6 mode 6A | `CIR_PROTO_RC6_6A` | 20, 24 or 32 bits; address = scancode >> 8 |
| RC6 MCE | `CIR_PROTO_RC6_MCE` | 6A 32 bits with customer 0x800F; toggle bit 0x8000 cleared from the scancode and reported as `CIR_FLAG_TOGGLE` |

NEC scancodes are the 32 bits as received, with the first byte in bits 0..7 (the test NEC remote
gives `0xA15E686C`: NECX address 0x6C68, command 0x5E). `CIR_FLAG_REPEAT` marks a held button:
an NEC repeat frame (accepted within 350 ms of the previous NEC frame or repeat, carrying its
code), or a full frame with the same protocol, code and toggle as the previous one within 200 ms
(a new press flips the RC6 toggle; some NEC remotes resend full frames while a button is held).

## MCE key map

Built into `src\drivers\cir\cirkeys.c`, for RC6 MCE frames with address `0x800F04`. Keys are sent
with `keybd_event` (virtual key + set 1 scan code), like CE's consumer-control HID driver. CE 7
has no `WM_APPCOMMAND` and no virtual keys for several remote buttons; those send the otherwise
unused F13..F24, which applications can bind.

| Command | Button | Key |
|---|---|---|
| 0x00..0x09 | 0..9 | `0`..`9` |
| 0x0A / 0x0B | Clear / Enter | `VK_ESCAPE` / `VK_RETURN` |
| 0x0D | Windows (green) button | `VK_LWIN` (Start menu) |
| 0x0E / 0x10 / 0x11 | Mute / Vol+ / Vol- | `VK_VOLUME_MUTE` / `_UP` / `_DOWN` |
| 0x0F | More info | `VK_APPS` |
| 0x12 / 0x13 | Ch/Page+ / - | `VK_PRIOR` / `VK_NEXT` |
| 0x14 / 0x15 | Fast forward / Rewind | `VK_F14` / `VK_F13` |
| 0x16 / 0x18 | Play / Pause | `VK_MEDIA_PLAY_PAUSE` |
| 0x6E | Play/Pause (one button, e.g. small HP remotes) | `VK_MEDIA_PLAY_PAUSE` |
| 0x17 | Record | `VK_F15` |
| 0x19 | Stop | `VK_MEDIA_STOP` |
| 0x1A / 0x1B | Skip / Replay | `VK_MEDIA_NEXT_TRACK` / `VK_MEDIA_PREV_TRACK` |
| 0x1D | * | `VK_MULTIPLY` |
| 0x1E..0x21 | Up / Down / Left / Right | arrow keys |
| 0x22 | OK | `VK_RETURN` |
| 0x23 | Back | `VK_BACK` |
| 0x24 / 0x25 / 0x26 | DVD menu / Live TV / Guide | `VK_F18` / `VK_F17` / `VK_F16` |
| 0x27 | Zoom / aspect | `VK_ZOOM` |
| 0x48 | Recorded TV | `VK_F19` |
| 0x5A | Teletext | `VK_F20` |
| 0x5B..0x5E | Red / Green / Yellow / Blue | `VK_F21`..`VK_F24` |

Not mapped: Power (0x0C; `VK_OFF` would suspend, which halts this BSP), # (0x1C), My TV / Music /
Pictures / Videos / Radio. Codes 0x01..0x06, 0x0D, 0x1E..0x22 and 0x6E are verified on test
remotes; the others are the usual MCE remote codes, not yet verified. Play and Pause both send
the toggle key: CE 7 has no separate play and pause keys (see Verified facts).

Key state: a frame without `CIR_FLAG_REPEAT` presses its key (releasing the previous one). While
the button is held, repeat frames keep the key down and, from `RepeatDelayMs` after the press,
each sends another key down (auto-repeat at the remote's ~9.5 frames/s). The key goes up
`KeyUpMs` after the last frame; the IST wakes for that. A frame from another button or remote
releases the held key. Keys are dropped until the window manager is up (`IsAPIReady(SH_WMGR)`).

## How it works

- **OAL capture** (`src\oal\oallib\cir.c`). The GPIO event register merges edges that arrive
  before they are serviced, and IST latency on this CPU with KITL busy is hundreds of
  microseconds, against protocol units of 444 us (RC6) to 560 us (NEC). So the edges are
  timestamped in the ISR: `OEMInterruptHandler` sees GPIO bank 0 (GPU IRQ 49, IRQ register 2
  bit 17), and `OALCirIsr` reads the 1 MHz system timer (`CLO`), clears `GPEDS0`, reads `GPLEV0`
  and stores `{time, level}` in a 512-edge ring. It returns `SYSINTR_CIR` for every stored edge
  and never masks the interrupt (`OEMInterruptDone` does nothing for it).
- Edge detection uses the synchronous `GPREN0`/`GPFEN0` registers. We are the only GPIO
  interrupt user: the ISR clears every pending `GPEDS0` bit.
- `IOCTL_HAL_MY_CIR` (`image_cfg.h`): START (pin set up, ring cleared), STOP, READ (edges, the
  timer now, overrun count). Kernel mode only, and excluded from the DEBUG `OEMIoControl` log line.
- **Driver** (`src\drivers\cir\cirdrv.c`). The IST reads the edges after each wake and builds
  frames: a frame starts on a falling edge (carrier on) and ends at a space of `FrameGapMs`,
  detected either by the next edge or by a wait timeout checked against the timer value READ
  returns. Two edges in a row with the same level (one lost, or a glitch shorter than the ISR
  latency) are merged and counted as glitches. A mark longer than 200 ms drops the frame
  (pin stuck low). The last 16 frames are queued for `IOCTL_CIR_GET_FRAME`, and each one goes
  to the key handling (`cirkeys.c`, above).
- **Decoders** (`src\drivers\cir\cirdecode.c`), on whole frames; frames with glitches are not
  decoded. RC6 rounds each duration to whole 444 us units (error up to 40% of a unit), expands
  them to half-bits and checks the leader (6 + 2 units), start bit, mode, double-length trailer
  and Manchester data pairs. NEC checks windows of +-(nominal / 4 + 100 us). Both tolerate the
  receiver asymmetry below.

## Verified facts

- Timing is clean with KITL running (`LogFrames`=2): no glitches or overruns, and the same
  button repeats to within about 10 us.
- The receiver stretches marks and shortens spaces by about 60 us each. The mark + space
  sum stays nominal, so decoders must allow for this asymmetry:
  - RC6 (unit 444 us): leader +2740 -825, half-bits about +500 / -390.
  - NEC: leader +9060 -4420, marks about +620, spaces about -490 / -1615. The repeat frame is
    +9060 -2175 +630, about 40.8 ms after the frame.
- MCE remote frames are RC6 mode 6, 32 bits, 65 to 67 durations (for example `0x800F041E`, Up;
  Down 0x1F, Left 0x20, Right 0x21, OK 0x22). The toggle bit flips with every press. While a
  button is held, frames repeat with a 68.7 ms space between them.
- Spurious frames of one 1-2 us mark (sometimes with glitches) appear occasionally without any
  remote. They decode as nothing.
- With the key map: voltray handles the volume and mute keys, ceplayer the media keys.
- CE 7's `winuser.h` has only `VK_MEDIA_PLAY_PAUSE` for playback. `VK_PLAY` (0xFA) is the
  legacy terminal "Play" key from the `VK_ATTN` group and `VK_PAUSE` (0x13) is the keyboard
  Pause/Break key; no player treats them as media keys. Desktop Windows separates play and pause
  only through `WM_APPCOMMAND` (`APPCOMMAND_MEDIA_PLAY` / `_PAUSE`), which CE 7 does not have.
- NEC remotes differ while a button is held: one sends repeat frames (~41 ms after the frame,
  then every ~108 ms), another resends the full frame every ~120..145 ms. The receiver sometimes
  misses a repeat (gaps of 150..220 ms seen).

## Open questions

- Timing under heavy USB/SD load is unmeasured.
