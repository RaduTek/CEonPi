# SD card on the Broadcom SDHOST (`bcmsdhost`)

SD card driver for the second SD controller of the BCM283x, the Broadcom SDHOST, with DMA. It takes
the card off the Arasan controller, which the Wi-Fi chip of the Pi 3 needs (SDIO). Shared by both
BSPs; verified on a Pi 1 Model B (one 32 GB card) and on a Pi 3 Model B with five cards: 2 GB SDSC (byte
addressed), 4, 8 and 32 GB SDHC, 128 GB SDXC (only its first partition, 512 MB FAT32).

## Using it

- Catalog item **SD card: Broadcom SDHOST (DMA)** (`BSP_SDHOST_BCM`, Device Drivers\SD), choose-one
  with "SD card host controller (Arasan eMMC)" (`BSP_SDHOST`, [sdhost.md](sdhost.md)). SDHOST wins if
  both are set. The sample OS design selects it in all raspi2 configurations and in raspi1 `Release` and
  `Release_Test`; raspi1 `Checked` and `Checked_Test` still use the Arasan driver.
- "SD card as root file system" (`BSP_SDROOT`) works with either driver.
- Changing between the drivers needs a full build (catalog change), and with registry hives on the
  card one boot with `--reset-registry` (the hives still name the old driver).
- An OAL built before `SYSINTR_SDHOST` existed does not work with the driver: rebuild `src\oal`.

Boot log of a good start:

```
SDHOST: DMA channel 8 (firmware mask 0x7ff5), burst 0
SDHOST: DMA, high speed on
SDHOST: GPIO48-53 were function 777777, now ALT0
SDHOST: 1 bit, clock 299850 Hz for 300000 Hz (firmware, core 0, SDCDIV 0x534)
SDHOST: 4 bit, clock 50000000 Hz for 50000000 Hz (firmware, core 0, SDCDIV 0x6)
```

Registry, `HKLM\Drivers\BuiltIn\BcmSdHost`:

| Value | Default | Meaning |
|---|---|---|
| `Priority256` | 100 | Interrupt thread priority |
| `DisableDMA` | 0 | 1 = the CPU moves the data |
| `DisableHighSpeed` | 0 | 1 = 25 MHz |
| `MaxClock` | 50000000 | Highest SD clock in Hz (not in `platform.reg`) |
| `DmaBurst` | 0 | DMA burst length, 0-15 (not in `platform.reg`) |
| `Verbose` | 0 | n = log transfer statistics after every n transfers |

## Speed

`disktest \Temp 32` on the Pi 3, Release_Test, same card (single runs; writes vary from run to run):

| Test | Arasan (`sdhcbcm`, CPU) | SDHOST (DMA) |
|---|---|---|
| read 1 MB | 22.0 MB/s, 25 % CPU | 21.4 MB/s, 3 % CPU |
| read 64 KB | 21.6 MB/s, 25 % CPU | 21.2 MB/s, 3 % CPU |
| read 4 KB | 12.3 MB/s, 19 % CPU | 12.2 MB/s, 8 % CPU |
| write 1 MB | 11.7 MB/s, 11 % CPU | 12.1 MB/s, 3 % CPU |
| write 64 KB unbuffered | 7.8 MB/s, 12 % CPU | 8.2 MB/s, 3 % CPU |

The same on a Pi 1 Model B (one core; Release with the Arasan, Release_Test with SDHOST, single runs):

| Test | Arasan (`sdhcbcm`, CPU) | SDHOST (DMA) |
|---|---|---|
| read 1 MB | 18.3 MB/s, 97 % CPU | 18.7 MB/s, 25 % CPU |
| read 64 KB | 16.8 MB/s, 97 % CPU | 17.5 MB/s, 30 % CPU |
| read 4 KB | 6.6 MB/s, 88 % CPU | 6.5 MB/s, 64 % CPU |
| write 1 MB | 9.7 MB/s, 63 % CPU | 15.4 MB/s, 30 % CPU |
| write 64 KB unbuffered | 7.8 MB/s, 78 % CPU | 9.2 MB/s, 39 % CPU |

On the Pi 3, 25 % is one of the four cores. The bus limits a read (50 MHz x 4 bit = 25 MB/s): a 32 KB request
takes about 1450 us from command to DMA interrupt. DMA bursts of 1-3 and dropping `WAIT_RESP` changed nothing.

## How it works

Source `src\drivers\bcmsdhost` (shared): `bcmsdhost.cpp` is the stream driver and the host
controller driver directly under `sdbus.dll` (through `sdhclib`; Microsoft's host MDD only fits SDHCI
controllers), `sdhosthw.cpp` the controller and its DMA channel. One slot, card always present, no
SDIO.

- **Interrupts:** `SYSINTR_SDHOST` (24) stands for GPU IRQ 56 (controller) and GPU IRQ 24 (DMA
  channel 8, a lite channel). The ISR masks the one that fired, `OEMInterruptDone` unmasks both.
- **Clock:** property tag `0x00038042` makes the firmware set the divider and keep it right when the
  core clock changes (it answers with the rates it set; allowed in `IOCTL_HAL_MY_MAILBOX_PROPERTY`).
  Without it the driver computes `SDCDIV` = core clock / rate - 2 itself. This fallback is untested, and
  a divider written by hand after the firmware had set one did not take effect in a test.
- **Commands** without data are polled (microseconds) and use the bus driver's fast path.
- **Data** from 512 bytes up goes by DMA (DREQ 13) into or out of the caller's pages, one control
  block per run of contiguous pages. Smaller transfers (card registers) are polled.
- **Busy card:** interrupts too, see the traps.
- **Errors:** the driver stops the card (CMD12) until CMD13 reports transfer state, puts the state
  machine back into data mode (full reset on a FIFO error or when the retry fails as well), and the
  bus driver repeats the request (3 times). Tested with 118 errors injected into one `disktest` run, at
  the end and in the middle of reads and writes: every file call succeeded, 0 wrong words. The
  first 24 errors are logged (`SDHOST: CMD.. SDHSTS .. SDEDM ..`).

## Traps (verified on the Pi 3 unless noted)

- **Never use the largest divider (`SDCDIV` 0x7FF, 195 kHz).** The bus driver asks for 100 kHz, which
  ends there. Cards then miss commands (CMD13 test: 60 of 900 lost, with "previous command had a CRC
  error" in the next answer; 0 of 9900 from 200 kHz to 25 MHz; the Arasan loses none at 400 kHz). The
  result was a boot that sometimes stops at the card (about 40 % with the 8 GB card; the 32 GB card
  never showed it): a lost CMD55 ends the identification or leaves the card at 1 bit. The driver
  never goes below 300 kHz (`SDHOST_MIN_CLOCK`). A garbled command can also be taken for another one.
- **The last 3 words of a read never raise the DREQ** (read threshold 4): the DMA leaves them, the CPU
  reads them (known from the other drivers for this controller, built in from the start).
- **After a multi block read the card goes on sending** until CMD12. The state machine is then in
  READDATA with a full FIFO holding the *next* block. That is the normal end: force data mode
  (`SDEDM` bit 19), drop the words, let the bus driver send CMD12.
- **Two different busy interrupts:** after a command with `BUSYWAIT` (CMD12) the command register stays
  busy as long as the card, and `SDHSTS` bit 10 ends it; after a single block write only the *block*
  interrupt (bit 9) comes. With the wrong one each write waits for the 100 ms fallback.
- **CMD12 for recovery needs `BUSYWAIT`:** without it the card stayed busy for as long as the driver
  looked (1 s), probably because the controller stops the clock.
- After a controller reset the state machine is in identification mode and the first transfer fails:
  force data mode if the card is already selected.
- CMD7 is sent without `BUSYWAIT` (FreeBSD: it never ends); the driver looks at DAT0 (GPIO50) instead.
- **`sdbus` does not retry a request that fails inside the bus request handler on the fast path** (it
  tests a status it has not stored yet; the application gets the error). The driver reports such
  errors from its interrupt thread.
- `sdmemory` passes heap buffers that are not cache line aligned. The partial lines at both ends of a
  read go through an uncached scratch area; bouncing whole requests cost about 8 % of the speed.
- Never run a program above the interrupt thread's priority (100): it blocks the card.

## Open

- raspi1: `disktest` only on a Pi 1 Model B with one card; a Zero W boots from it. Checked builds are untested.
- The controller has no known datasheet; register names follow FreeBSD's `bcm2835_sdhost.c` (BSD, used as
  documentation, no code copied).
- Addresses beyond the first 32 GB of a card are untested.
- Card change while running is not detected (the slot has no usable detect line here).
- Reading the very last blocks of a card with a multi block command (the card
  then runs past its end) is untested, and so are MMC cards.
