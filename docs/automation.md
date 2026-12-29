# Automated build and test

One command on the PC builds an image in the VM, boots it on the Pi over the network, runs tests
and collects the logs, screenshots and HDMI video of the run:

    python utils\bench.py test raspi2 Release_Test --build bsp

## The flow

1. **Build:** `vmbuild.py` hands the job to a worker in the build VM. A failed build ends the run.
2. **Shut down:** a CE that is still running is shut down cleanly through the test agent.
3. **Power cycle:** a smart plug switches the Pi off and on. UART log and HDMI recording start.
4. **Network boot:** the Pi loads the firmware and kernel from the build's `sdcard` folder on the
   PC. The SD card stays in the Pi, as the root of the CE file system (`docs/sdroot.md`).
   **Only the boot files come over the network.** The other files of `sdcard` (shortcuts, `Program Files`,
   modules moved out of the image with `BSP_SDOFFLOAD`) have to be copied to the card by hand or with
   `bench.py put` when they change.
5. **Boot check:** the kernel starts, the display driver loads, the USB hub comes up at high speed
   and CE answers ping.
6. **Tests:** `testagent.exe` on the Pi runs the test programs and takes a screenshot; the capture
   card shows whether the HDMI picture is live.
7. **Verdict:** passed or failed, with everything in one folder in `temp/runs`. The Pi stays on.

| File in `utils` | Job |
|---|---|
| `bench.py` | the command to use: power, boot, tests, remote control |
| `bench.conf` | settings of this bench (not in git) |
| `vmbuild.py`, `vmbuild.bat` | build in the VM: PC side, VM side |
| `release.py` | builds everything for distribution: card archives and the SDKs |
| `netboot.py` | network boot server; `bench.py` has it built in |
| `agent.py`, `capture.py`, `hdmicap.cs`, `playback.py`, `tone.py` | parts of `bench.py`: test agent, HDMI recording, playback test, tone test |

KITL is not used: it slows the boot, and the UART log is enough. Touch, IR, plugging in USB devices
and judging how smooth a video looks still need a person.

## Everyday use

| Task | Command |
|---|---|
| Changed BSP code | `python utils\bench.py test raspi2 Release_Test --build bsp` |
| Changed catalog items or OS components | `python utils\bench.py test raspi2 Release_Test --build full` |
| Changed `platform.reg` | add `--reset-registry` to the command |
| Test the last image again | `python utils\bench.py test raspi2 Release_Test` |
| Only see whether it boots | `python utils\bench.py boot raspi2 Release_Test` |
| Try a new program without a new image | `bench.py put`, then `bench.py run` |
| Use the Pi from the PC | `bench.py screenshot`, `keys`, `type`, `mouse`, `run` |

RaspiCE has four configurations for each BSP. `Release` and `Checked` are for distribution. `Release_Test` and `Checked_Test` are
the same plus the test agent: the bench needs one of these. **After a change to catalog items, change both** of a pair.

Before a run:

- `utils\vmbuild.bat` runs in the VM (only for `--build`), and nobody builds in the IDE.
- Terminals, `serlog.py`, `netboot.py` and OBS are closed: they hold the serial port, the network
  boot ports or the capture card.

After a run, look in its folder in `temp/runs` (not in git):

| File | Content |
|---|---|
| `result.json` | verdict, boot stages and every test |
| `run.log` | what the bench did |
| `uart.log` | UART output with the seconds since power on |
| `tests.log` | output of the test programs |
| `screenshot.png` | the desktop, from the test agent |
| `overview.png`, `video.ts` | HDMI output from power on: a picture every 2 s, and the recording |

Exit code: 0 passed, 1 the build, the boot or a test failed, 2 the bench itself did not work.

## Setup

### PC
1. `pip install pyserial aioesphomeapi`. The capture card also needs Windows, its driver and ffmpeg
   in the PATH.
2. Copy `utils/bench.conf.example` to `utils/bench.conf` and fill it in: this PC's address, the Pis'
   addresses, serial port, smart plug, agent key, capture card. **Never commit it**: it contains the
   plug's API key.
3. Open the firewall, in an administrator PowerShell:

       New-NetFirewallRule -DisplayName "CEonPi netboot" -Direction Inbound -Protocol UDP -LocalPort 67,69 -RemoteAddress Any -Profile Private -Action Allow

   `RemoteAddress` must allow any address: the Pi's DHCP request comes from `0.0.0.0`. A block rule
   for `python.exe` (created by answering Cancel when Windows asked) wins over this one; delete it.

The tools are written to run on Linux too, except for the capture card; this is untested. Network
boot needs root there.

### Network
The Pi and the PC must be on the same network, both by cable or bridged. The router keeps giving the
Pi its address. If the router announces a PXE server of its own, override that for the Pi. On
OpenWrt: a static lease with a tag for each Pi's MAC address, and a PXE entry matching the tag with
this PC as server address and `66,<PC address>` as DHCP option. **Do not add option 43
(`Raspberry Pi Boot`) on the router**: the Pi then asks the router for the files.

### Hardware
- UART0 of the Pi to a serial adapter on the PC (115200 8N1; the image needs `BSP_UART_KITL`).
- The Pi's power supply on a smart plug with ESPHome. The bench uses the plug's own API.
- Optional: an HDMI capture card. Supported is the AVerMedia Live Gamer Portable Lite (GL310). Without
  it the video tests are skipped.

### SD card
1. Format it as FAT32 (choose FAT32 explicitly; for a 2 GB card Windows suggests FAT).
2. Run `utils\flash_sdcard.bat` (the card must be drive `D:`) and choose `Network` when it asks where
   the Pi loads the kernel from. The card then has `bootcode.bin` but no `start.elf`, which makes the
   Pi 1 B and Pi 3 B boot from the network.

To boot from the card again, run the script with `SD card`.

### Test agent
1. Select the catalog item "Test agent (testagent.exe)" (`BSP_TESTAGENT`, Applications\Testing).
2. If the card already holds a registry from an image without the agent, boot once with
   `--reset-registry`.
3. `python utils\bench.py pair`, with CE running, gives the agent the key from `bench.conf`. `test`
   does this by itself when the agent has no key.

**The connection is not encrypted, and whoever pairs first owns the agent**: use it only on trusted
networks and in test images.

## Boot and power

    python utils\bench.py boot raspi2 Release_Test
    python utils\bench.py on | off | cycle | status

- `boot` does steps 2 to 5 of the flow and then watches 10 s more for a crash (`--settle`). CE must be
  up 180 s after power on (`--timeout`).
- `--sd` boots from the SD card instead of the network; ping is then not checked.
- **The card is CE's root file system, so the power is not cut while CE runs.** When an address in
  `pi_addresses` answers ping, `boot`, `test`, `off` and `cycle` shut CE down first and wait for
  `OEMPowerOff: halt` on the UART. If that fails they stop with exit code 2 and leave the power on.
  `--force` cuts it anyway, for a hung system. A CE without network is not noticed.

### Options for one boot

    python utils\bench.py boot raspi1 Release_Test --reset-registry [system|all]
    python utils\bench.py boot raspi1 Release_Test --cmdline "ce.xyz=1"

`--config "display_hdmi_rotate=1"` adds a line to the served `config.txt`, also for this boot only (repeatable; network boot, not with `--sd`).

The bench serves a `cmdline.txt` for this boot only (network boot, not with `--sd`). The OAL (`cmdline.c`) reads it and logs every
option that starts with `ce.`. On an SD card the file works too, but at every boot until it is removed.

- `--reset-registry` (`ce.resetreg=system`): CE starts from the image's registry, so `platform.reg`
  changes apply. All settings under HKLM are lost, also the test agent's key.
- `--reset-registry all` (`ce.resetreg=all`, untested): the user hives too. **CE then also deletes the
  user profile folders with all their files** (Microsoft's documentation of
  `IOCTL_HAL_GET_HIVE_CLEAN_FLAG`).

## Tests

    python utils\bench.py test raspi2 Release_Test --run "memtest 200 -p 3" --test-timeout 300

`test` takes the options of `boot`. Without `--build` it uses the last image. The tests, in order:

| Test | Passes when |
|---|---|
| agent, desktop | the agent answers and the taskbar exists |
| `cputest -s 1`, `memtest 64 -p 1` | exit code 0; skipped if not in the image |
| `--run "program args"` (repeatable) | exit code 0 within `--test-timeout` (default 120 s) |
| screenshot | it has more than one colour; look at it to judge the desktop |
| video | the Start menu, opened by the test, appears in the HDMI picture |
| `--play FILE` | see below |

A crash or a restart of the kernel, seen on the UART, ends the run.

### Playback test

    python utils\bench.py test raspi2 Release_Test --play FILE
    python utils\bench.py play FILE [--start S]

Plays 20 s of a video (H.264 and AAC in MP4) with `ceplayer` on the Pi and compares picture and sound
of the HDMI output with the file. `play` uses the running system. It fails when the picture is not
the clip's or stands still, when the sound is missing or different, or when the two are more than
150 ms apart. Use a clip with movement and changes in loudness.

The folder in `temp/runs` gets `clip.mp4` (the part that was played), `player.png` (agent screenshot),
`play.png` (HDMI) and `video.ts`. Do not judge the sync from `video.ts`: the capture setup records the
sound about 260 ms late, which the test subtracts.

**Take no agent screenshot while the picture is being judged.** On a Pi 1 B at 1920x1080 its copy of the
screen (16 to 24 bits, pixel by pixel in vc4disp) stops the video for 1.6 s, and the player then needs
more than 15 s to get back in step. The test takes `player.png` after the compared part for this reason.

Open question: 1 of 8 runs on the Pi 1 B failed (match 0.82) although its `video.ts` shows a smooth
picture and passes the same comparison afterwards. The cause is not known. If a run fails, look at
`video.ts` before blaming the Pi.

### Tone test

    python utils\bench.py tone [--seconds N] [--device N] [--sound hdmi] [--player \Temp\audiotest.exe]

Plays test tones on the running Pi with `audiotest -q` and checks what the capture card's **analog line
input** records (`--sound hdmi`: the HDMI sound): 1100 Hz left only, 1700 Hz right only, then both for N
seconds (default 10). It fails on swapped or mixed channels, a wrong frequency or length, gaps, lost or
repeated samples and clicks. The folder in `temp/runs` gets `tone.wav` and `recording.ts`.

- The HDMI cable must stay connected: the card records only with an HDMI signal.
- `--device N` plays on output device N; `audiotest` without arguments lists them.
- Without it the sound goes to the Pi's default output. For the 3.5 mm jack with VideoCore audio, set the applet to
  Analog ([vcaudio.md](vcaudio.md)): Auto means HDMI when a monitor or the card is connected.
- If `audiotest` is not in the image (`BSP_AUDIOTEST`), `put` it from the release folder and name it with
  `--player`.
- Normal values on the Pi 3 B's jack: level -21.5 dBFS, crosstalk -62 dB, noise and distortion -55 dB,
  frequency +5 ppm. The card compresses the sound (AAC, 128 kbit/s), so small differences in noise mean
  nothing.

## Remote control

    python utils\bench.py info
    python utils\bench.py restart
    python utils\bench.py run --timeout 120 memtest 100 -p 2
    python utils\bench.py start idlemon
    python utils\bench.py put build\my.exe \Temp\my.exe
    python utils\bench.py get "\Temp\result.txt" [local file]
    python utils\bench.py screenshot [file.png]
    python utils\bench.py keys ctrl+esc r enter
    python utils\bench.py type "some text"
    python utils\bench.py mouse click 40 1010
    python utils\bench.py capture [file.png]
    python utils\bench.py capture --seconds 10 [--sound line] [file.ts]

- `run` waits for the program, shows its output when it ends, and returns 0 only for exit code 0. At
  the timeout (default 60 s) or on Ctrl+C the program is ended, and **output it has not flushed is
  lost**. `start` does not wait.
- `put` cannot replace a running program (error 32), and `get` cannot read programs inside the image.
- `screenshot` shows what GDI sees: no video overlay and no hardware cursor. `capture` takes the HDMI
  output, which also shows firmware screens, the boot splash, video and a hung system. Both save to
  `temp/screenshots` by default.
- `keys` and `type` (US layout) go to the window that has the focus; key names are in `utils/agent.py`.
  `mouse` takes `move`, `click`, `double`, `right`, `down` or `up`, and pixels.
- From Git Bash set `MSYS_NO_PATHCONV=1`, or it rewrites arguments such as `/c` and `\Temp`.

## Build in the VM

In the VM, start `utils\vmbuild.bat` and leave its window open. Then, on the PC:

    python utils\vmbuild.py full raspi1 Release         like Build Solution (blddemo -q)
    python utils\vmbuild.py bsp raspi1 Release          like Build Current BSP (blddemo -qbsp)
    python utils\vmbuild.py dir raspi1 Release src/oal --clean --image
    python utils\vmbuild.py makeimg raspi1 Release
    python utils\vmbuild.py sdk SDK1                    like Build SDK (buildsdk.exe)
    python utils\vmbuild.py env raspi1 Release          only sets up the environment
    python utils\vmbuild.py status

- `bsp` takes about 40 s, `full` about 5 minutes. After a catalog or SYSGEN change `bsp` stops with an
  error; run `full`.
- `--clean` rebuilds everything (`full`, `dir`); `--image` runs makeimg after `dir`.
- **Save the OS design in the IDE first**: catalog items and build options come from the saved
  `RaspiCE.pbxml`.
- **Do not build in the IDE at the same time**: both use the same output folders. The worker refuses a
  job while it sees another build.
- Exit code: 0 built, 1 failed (the error lines are printed), 2 no answer from the VM. The logs are in
  `temp/build`, one folder per job.
- Subprojects of the OS design are built by `full` and `bsp`. Platform Builder goes on after an error in one and still makes
  an image; `vmbuild.py` then reports the build as failed.

## Make a release

    python utils\release.py

Builds RaspiCE for raspi1 and raspi2 in Release and Checked (`full`), then the SDKs, and puts the files for distribution in `release`
(gitignored):

| File | Content |
|---|---|
| `raspi1_ARMV6_Release.zip`, `raspi1_ARMV6_Checked.zip`, `raspi2_ARMV7_Release.zip`, `raspi2_ARMV7_Checked.zip` | the build's `sdcard` folder: extract to a blank FAT32 card |
| `universal_Release.zip`, `universal_Checked.zip` | the same with both kernels: one card for every Pi ([sdroot.md](sdroot.md)) |
| `RaspiCE_Pi1.msi`, `RaspiCE_Pi2.msi` | SDKs for ARMV6 and ARMV7 (`SDKs\SDK1`, `SDKs\SDK2`), taken from the Release builds |

- `release` changes only when everything has passed. The new files wait in `temp/release` until then.
- It also stops if the raspi1 and raspi2 cards differ in more than the kernel.
- `--clean` rebuilds everything; `--no-build` packs what was built last; `--sdk NAME ...` takes other SDK folders.
- The script stops if a card has other Raspberry Pi firmware than the last commit, or a codec licence key in `config.txt`: neither may
  be given away. It also stops if an image contains the
  test agent, which lets anybody on the network control the Pi.
- **One SDK for both CPUs does not work:** an SDK calls both `ARMv4I`, and the libraries of the second CPU replace those of the first
  without an error. `vmbuild.py sdk` refuses it. It also fails when `buildsdk` finds a build out of date, which it only warns about.
- SDK settings can only be changed in the IDE. Save the OS design there afterwards.

## Other OS designs
`vmbuild.py`, `netboot.py` and `bench.py` (`boot`, `test`) take `--design NAME` for an OS design outside this repository:
1. Copy `utils/designs.conf.example` to `utils/designs.conf` (gitignored) and add `NAME = path of the .pbxml`, relative to this
   repository. The path must be right on the PC and in the VM. Restart `vmbuild.bat`.
2. If the design has no desktop, put a `design.conf` beside the `.pbxml`: section `[up]` with `file` (on the Pi) and `text`. The image
   counts as up once the file has the text. Without it the bench waits for the taskbar.

The configurations are `Release`, `Checked`, `Release_Test`, `Checked_Test` and `Test`; `Test` is the one with the test agent in a
design that has only one such. With a
`design.conf` the video test is skipped and a desktop of one colour is accepted: look at `overview.png`. The first build of a design
has to be `full`.

## Network boot without the bench

    python utils\netboot.py raspi2 Release --window 16

Serves the image and records nothing. Leave it running and power cycle the Pi by hand; it picks up a new
image by itself. `--ip` selects the network interface, `--root` serves another folder, `--cmdline`
sets the options for `cmdline.txt`, `--config` adds a line to `config.txt`.

## If it does not boot

- **No `DHCP:` line:** a USB flash drive in the Pi (with one plugged in it does not network boot: remove it and
  plug it in once CE runs), the firewall, or a `start.elf` on the card. The DHCP request of a running CE must
  show up as `not a network boot`; if it does not, the problem is on the PC or network side.
- **`DHCP:` without `TFTP:`:** the reply does not arrive, or the Pi chose another server's offer. In
  Wireshark (`ether host <Pi MAC>`) the Pi's ARP request names the server it chose.
- **`TFTP: ... not found` and `size query`:** normal, the firmware looks for optional files and asks for
  sizes first.

## How it works

### Network boot
- `netboot.py` is a proxy DHCP server: it answers only requests with a Raspberry Pi MAC address and the
  vendor class `PXEClient`, and offers no address. The files then go over TFTP. The Pi puts its serial
  number in front of the file names; it is dropped, so every board gets the same files.
- The Pi's boot code takes only 512-byte blocks, about 1.9 ms each. `--window N` sends N blocks ahead:
  the 41 MB kernel takes 20 s with 16 instead of 186 s with 1 (standard TFTP).
- After a network boot the Pi 3 B's USB hub (LAN9514) is still in use from the firmware and no USB
  device works. The OAL therefore resets it (`ResetUsedUsbHub` in `init.c`, log line
  `[OAL] USB hub reset (LAN_RUN) ok`). The Pi 1 B does not need this.

### Test agent
Source `src\apps\testagent`. TCP port 5710, one command per connection, so `restart` gets through while
a program hangs in `run`. The key is in `HKLM\Software\CEonPi\TestAgent`.

### Build worker
`vmbuild.ps1` (PowerShell 2.0) takes jobs from `temp/build` of the shared working tree and answers there,
so it needs no login and no open port. It runs only the fixed list of jobs, in the environment that
Platform Builder's `pbxmlutils /getbuildenv` gives. Whoever can write to the share can change what gets
built.

### HDMI capture
`hdmicap.cs` records the card's MPEG transport stream (H.264 and AAC); it is compiled at the first use
into `temp/capture`. Traps for changes to it:

- ffmpeg cannot open the card's video. The DirectShow graph is built by hand from the crossbar, capture
  and encoder filters, and does not start unless the crossbar's audio output is connected too
  (`0x8007048F`).
- The stream can stop or freeze when the signal goes away or changes, which happens at every boot. The
  recorder restarts the capture when the signal returns, after 2 s without data, and when the kernel or
  the display driver starts. Each restart must build a new graph: Stop and Run keeps the old resolution.
  The recording has gaps there, and the first seconds after them can have decoding errors.

- The sound input is set on the crossbar (HDMI calls itself S/PDIF; of the two line inputs the first is the
  socket). The card **keeps the input after the program ends**, so `hdmicap` sets it at every start. On the
  line input the card passes no HDMI sound on to the monitor and its headphone socket, so `hdmicap` goes back to
  HDMI when it ends. If it was killed: `bench.py capture --seconds 2`.
- The line input runs at 48 kHz, but the first start after a change of the input still puts the old
  input's sample rate into the stream (tones 8 % too low). `hdmicap` drops that start and starts again.

### Tone test
`tone.py` measures level and phase of both tones in blocks of 10 ms. The frequencies are not multiples of
1 kHz, so that a lost USB frame (1 ms) shows as a jump of the phase; a loss of exactly 10 ms shows only in
the length.

### Playback test
The video is on an overlay plane, which the agent's screenshot does not show: `playback.py` finds the
player there by vcvrend's colour key and takes the picture itself from the capture card. The sound delay
of the capture setup is `CARD_DELAY_MS`.
