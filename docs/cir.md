# Consumer IR receiver (`cir.dll`)

Status: edge capture and frame building verified on a Pi 1 Model B with a GPIO18 receiver, an
RC6 MCE remote and an NEC remote. The RC6 / NEC decoders are written and checked offline against
logged frames, **not yet tested on the device**. Next: key injection with a built-in key map for
Windows Media Center remotes (NEC gets no key map yet).

## Use

- Hardware: a 38 kHz demodulating IR receiver module (TSOP38238, VS1838B, ...) powered from
  **3.3 V** (its output goes straight to the GPIO). Output to GPIO18 (header pin 12) by
  default. The pin gets the internal pull-up.
- Catalog items: "Consumer IR receiver (GPIO)" (`BSP_CIR`, `cir.dll`, `Device Drivers\Input`)
  and "IR receiver test (irtest.exe)" (`BSP_IRTEST`). The OAL part is always built in.
- Registry `HKLM\Drivers\BuiltIn\CIR` (`platform.reg`):
  - `Pin`: GPIO of the receiver output, bank 0 only (0..31). 14..17 are refused: UART0 TX/RX
    and RTS (GPIO17, KITL hardware flow control) and the status LED (GPIO16).
  - `SysIntr`: `SYSINTR_CIR` (23).
  - `FrameGapMs`: a space at least this long ends a frame (default 10; the longest space inside
    an NEC or RC6 frame is 4.5 ms).
  - `Priority256`: IST priority (default 140).
  - `LogFrames`: 0 none; 1 one line per frame (the decoded code, or the durations of a frame
    with at least 4 durations that was not decoded); 2 the durations of every frame.
- `irtest.exe` shows every frame: protocol, scancode, address, command, toggle / repeat, and the
  durations of undecoded frames (`+` marks, `-` spaces, in us). `irtest /raw` shows the durations
  of every frame.
- Applications: `CIR1:` with `IOCTL_CIR_GET_FRAME` (`src\INC\cirapi.h`, which also documents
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
gives `0xA15E686C`: NECX address 0x6C68, command 0x5E). `CIR_FLAG_REPEAT` marks an NEC repeat
frame (only accepted within 200 ms of an NEC frame, carrying its code) or an RC6 frame with the
same code and toggle as the previous one within 200 ms (button held; a new press flips the MCE
toggle).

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
  (pin stuck low). The last 16 frames are queued for `IOCTL_CIR_GET_FRAME`.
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

## Open questions

- Timing under heavy USB/SD load is unmeasured.
