# UART0 (serial port)

UART0 is the BCM2835's ARM PL011 on GPIO14 (TX, header pin 8) and GPIO15 (RX, pin 10), with RTS on
GPIO17 (pin 11). 3.3 V levels: use a 3.3 V USB-serial adapter, never RS-232 levels. The raspi2
BSP (Pi 2/3) has the same items; on the Pi 3 the firmware gives the PL011 to the Bluetooth chip
(GPIO32/33) and the OAL takes it back in both modes (`OALUartInit`, `docs\raspi2.md`).

## Choosing what UART0 does

Two choose-one catalog items under **Device Drivers\Serial**:

| Item | Variable | UART0 is |
|------|----------|----------|
| UART0: KITL and serial debug log | `BSP_UART_KITL` | the KITL transport (images with KITL) or the kernel debug output (images without KITL), 115200 8N1 |
| UART0: serial port COM1 | `BSP_UART_COM1` | `COM1:` for applications (driver `pl011ser.dll`) |
| neither | | not used: the OAL leaves UART0 and GPIO14/15/17 alone |

- **Images with KITL need the KITL item** to connect to Platform Builder over serial. With COM1 or
  neither, `OEMKitlStartup` starts no transport and the kernel boots on without KITL (the
  on-screen log shows `KITL: no transport ...`).
- With COM1, the kernel debug output only goes to the screen (KITL images, or the "On-screen debug
  output" item).
- If both variables are set, KITL wins (OAL, `platform.bib`/`platform.reg`).
- All of these are built into the OAL and KITL: rebuild the BSP, not just the image, after a change.
- **RTS is opt-in:** **GPIO17 mode: use as RTS for UART0** (`BSP_UART_RTS`, Device Drivers\GPIO)
  makes GPIO17 RTS0 in both modes. Without it GPIO17 is left as the firmware set it. The serial
  debug log needs no RTS (transmit only). Serial KITL works without it, but its polled receive
  overruns the 16-byte FIFO now and then (`UART_readData Error! 86B`: `DR_OE` plus the data byte;
  KITL resends the packet), so use the item for KITL and turn hardware flow control on in
  Platform Builder (off without the item).
- The IR receiver (`docs\cir.md`) may use GPIO14/15 when UART0 is not used, and GPIO17 when it is
  not RTS.

## COM1 (`pl011ser.dll`)

- Any baud rate up to clock / 16 (3 Mbit/s with the default 48 MHz clock); 5-8 data bits; none,
  odd, even, mark or space parity; 1 or 2 stop bits (no 1.5); break (send and receive).
- Flow control: RTS on GPIO17, with the "GPIO17 mode: use as RTS for UART0" item. `RTS_CONTROL_HANDSHAKE` uses the PL011's hardware RTS (drops when
  the receive FIFO fills) and also drops it while the MDD's buffer is nearly full;
  `RTS_CONTROL_ENABLE`/`DISABLE`/`TOGGLE` and `EscapeCommFunction(SETRTS/CLRRTS)` drive it by hand.
  **No CTS, DTR, DSR or DCD**: CTS0 would be GPIO16, which is the status LED on this BSP.
  `GetCommModemStatus` reports CTS and DSR on, so output flow control never stalls.
- XON/XOFF, timeouts, `WaitCommEvent` etc. come from Microsoft's serial MDD.
- Registry `HKLM\Drivers\BuiltIn\Serial1` (`platform.reg`):
  - `SysIntr` = 16 (`SYSINTR_UART0`), `Priority256` = 100 (IST).
  - `RtsPin`: 1 = GPIO17 is RTS (with `BSP_UART_RTS`), 0 = no RTS line.
  - `ClockHz` (optional): UART clock in Hz instead of asking the firmware.
- Test app: "Serial port test (sertest.exe)" (`BSP_SERTEST`, adds the console window).
  `sertest [COMn:] [baud] [-r]` echoes (Ctrl+C from the terminal ends it),
  `sertest [COMn:] [baud] -l` sends 64 KB with TX wired to RX and reports errors and throughput.

## How it works

- **Divisors.** `OALUartInit` (`src\oal\oallib\uart.c`, called from `OEMInitDebugSerial`) asks the
  firmware for the UART clock (property tag `0x00030002`, clock id 2, through `GetBootClockRate`
  in `src\Common\VidConDebugOut\video.cpp`: uncached buffer, works before `OEMInit`); fallback
  48 MHz. Divisor = clock / (16 * baud) in 16.6 fixed point: 48 MHz -> 26 + 3/64, 3 MHz
  (`init_uart_clock=3000000`) -> 1 + 40/64, both verified at 115200. So `config.txt` needs no
  `init_uart_clock`. The driver asks for the same clock through `IOCTL_HAL_MY_MAILBOX_PROPERTY`
  (the OAL allows tag `0x00030002`).
- **OAL per mode** (`UART_MODE_KITL` / `UART_MODE_COM1` from `oallib\sources`): KITL mode programs
  pins and UART; COM1 mode muxes the pins and leaves the UART disabled; neither touches nothing.
  `OEMWriteDebugByte` writes to the UART only in KITL mode without KITL. The boot log line
  `UART0: ...` shows the mode and clock.
- **Interrupt.** GPU IRQ 57 = `SYSINTR_UART0` (16). Without interrupt-driven KITL (no KITL serial
  buffers) the ISR masks the IRQ at the interrupt controller and returns `SYSINTR_UART0`; the
  driver's IST reads `UARTMIS`, hands RX/TX/line events to the MDD and calls `InterruptDone`,
  which unmasks it.
- **Driver** (`src\drivers\pl011ser`): `CSerialPDD` subclass under the prebuilt `com_mdd2.lib` and
  `serpddcm.lib`. Receive FIFO interrupt at 1/2 (8 bytes) plus the receive timeout; errors are
  taken per character from `UARTDR` (OE/BE/PE/FE).

## Traps

- **Changing the UART item needs `src\oal` and `src\kitl` rebuilt** (the mode is a compile-time
  define; build.exe does not rebuild when only an environment variable changed). A stale KITL/log
  OAL with the COM1 driver used to hang the boot after the registry hive lines (the debug output
  waited for a FIFO the driver had disabled). Now the OAL never waits on a disabled UART, and
  `pl011ser` refuses to load when it finds the UART enabled at boot (`pl011ser: UART0 is in use by
  the OAL ...`). The boot log line `UART0: ...` shows which mode the OAL was built for.

- **The PL011 TX interrupt fires only when the TX FIFO level falls through the trigger level**, not
  because it is empty. The MDD completes a write only on a TX event after the last byte, so while
  sending, the IST also polls `TXFE` every 5 ms and makes up that event (otherwise short writes
  would hang until their timeout).
- Line settings (`UARTLCRH`, and the divisors, which latch on the LCRH write) are written with the
  UART disabled and idle, as the PL011 manual requires.
- The PL011 can only flush its TX FIFO together with the RX FIFO, so `PurgeComm(PURGE_TXCLEAR)`
  still sends what is already in the FIFO (up to 16 bytes).
- Never hold the PDD's hardware lock while calling into the MDD from the IST: the write path takes
  the MDD's TX lock first, then the hardware lock.

## Verified and open

- Verified (Pi 1 Model B): COM1 with `sertest` echo and the 64 KB loopback; KITL/log mode with
  and without KITL; KITL and the serial log without RTS. raspi2: the serial debug log
  and COM1 (`sertest`) verified on a Pi 3.
- Not tested yet: RTS handshake (`-r`), break, 5-7 data bits, parity, 2 stop bits.
