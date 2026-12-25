# Automated build and test

Goal: one command on the PC builds the image, boots it on the Pi, runs a test and collects the
logs and screenshots, with no SD card shuffling. KITL is not used: it slows the boot, and the
UART log is enough.

| Step | Part | Status |
|---|---|---|
| 1 | Network boot (`utils/netboot.py`) | working on a Pi 3 B (Checked and Release; USB and Ethernet work in CE) |
| 2 | Power cycling and UART log capture (`utils/bench.py`) | working on a Pi 3 B and a Pi 1 B (Release, network boot) |
| 3 | Command-line build in the VM (`utils/vmbuild.py`) | working (full build of raspi1 Release, then booted) |
| 4 | Remote control (`testagent.exe`) and per-boot options (`cmdline.txt`) | agent, registry reset and `bench.py test` working on a Pi 3 B; startup test option planned |
| 5 | HDMI capture card | working on a Pi 3 B |

The planned loop, as one script on the PC:

1. Build in the VM; stop on errors.
2. Shut CE down cleanly if it is running, then switch the plug off.
3. Start a new UART log and switch the plug on.
4. The Pi loads the firmware and kernel from the PC.
5. Wait for a log marker, run the test, take screenshots, keep everything in one folder per run.

The PC side is Python and should run on Linux as well as Windows; only the capture card needs
Windows. Linux is untested. Sound, touch, IR, plugging in USB devices and judging video
smoothness still need a person.

## Network boot

The SD card stays in the Pi. It holds `bootcode.bin` but no `start.elf`, so the boot code goes on
to USB and Ethernet, and loads `start.elf`, `config.txt` and the kernel over TFTP. The card is
still the root of the CE file system (`docs/sdroot.md`). A bad kernel cannot lock the board out:
build a new one and power cycle.

### Prepare the card (once)
1. Format it as FAT32 (choose FAT32 explicitly; for a 2 GB card Windows suggests FAT).
2. Run `utils\flash_sdcard.bat` (the card must be drive `D:`) and choose `Network` when it asks where
   the Pi loads the kernel from. It copies the `sdcard` folder without the files that come over the
   network, and deletes `start*.elf`, `fixup*.dat` and `kernel*.img` from a card that booted by itself.

3. Check that the card root has `bootcode.bin` and a `Windows` folder, and no `start.elf`.

To boot from this card without the network, copy the whole `sdcard` folder to it as usual.

### Open the firewall (once, Windows)
In an administrator PowerShell:

    New-NetFirewallRule -DisplayName "CEonPi netboot" -Direction Inbound -Protocol UDP -LocalPort 67,69 -RemoteAddress Any -Profile Private -Action Allow

`RemoteAddress` must allow any address: the Pi's DHCP request comes from `0.0.0.0`. If Windows
asked about Python earlier and the answer was Cancel, it created a block rule for `python.exe`;
a block rule wins, so delete it. To undo: `Remove-NetFirewallRule -DisplayName "CEonPi netboot"`.

### Router with another PXE server
If the router announces a PXE server for the whole network, override that for the Pi. On OpenWrt:
a static lease for each Pi's MAC address with a tag (without it a Pi 1 asked nine times, 43 s,
before it took this PC's answer), and a PXE entry matching the tag with this PC as server address and
`66,<PC address>` as DHCP option. **Do not add option 43 (`Raspberry Pi Boot`) on the router**:
the boot code then loads from the machine that sent the offer (the router) and ignores option 66.

### Use
    python utils\netboot.py raspi2 Release --window 16

Leave it running and power cycle the Pi. It serves the `sdcard` folder of that build and picks up
a new image by itself. `--ip` selects the network interface, `--root` serves another folder. On
Linux run it as root. The Pi and the PC must be on the same network, both by cable or bridged.

### How it works
- The router still gives the Pi its address. `netboot.py` is a proxy DHCP server: it answers only
  requests with a Raspberry Pi MAC address and the vendor class `PXEClient`, and offers no address.
  DHCP requests from CE itself are logged and ignored.
- The boot code asks for `<serial number>/start.elf` first; the prefix is dropped, so every board
  gets the same files. `not found` lines are normal for optional files.
- It often asks for a file, stops after learning its size, and asks again (`size query`).
- The boot code only takes 512-byte blocks and needs about 1.9 ms for each (measured on a Pi 3 B):
  0.22 MB/s, 186 s for the 41 MB Release kernel. `--window N` sends N blocks ahead, so the next one
  is already waiting at the Pi: with 16, 20 s (2 MB/s). The default is 1, standard TFTP.
- The firmware leaves the USB root port enabled and the on-board hub (LAN9514) in use. After the
  driver's core reset D- stays high, so the hub is taken for a low speed device
  (`HPRT0=0x00041405`) and no USB device works. The OAL (`ResetUsedUsbHub` in `init.c`) resets the
  chip through its `LAN_RUN` line, on the Pi 3 B only; the Pi 1 B works without it (verified; log line `[OAL] USB hub reset
  (LAN_RUN) ok`). A boot from the card skips this. What did not help: switching USB
  off and on through the firmware (the controller's registers keep their values), and waiting up
  to 200 ms for the lines to go idle.
- Files are served from memory, so a running build can replace them.

### If it does not boot
- **No `DHCP:` line:** firewall, or the Pi does not reach Ethernet boot (is there a `start.elf` on
  the card?). When CE is running, its own DHCP request must show up as `not a network boot`; if it
  does not, the problem is on the PC or network side.
- **`DHCP:` without `TFTP:`:** the reply does not arrive, or the Pi chose another server's offer.
  Capture with Wireshark (`ether host <Pi MAC>`): the Pi's ARP request names the server it chose.
- **`TFTP: ... timeout`:** note the file and block. The Pi's boot ROM is documented not to answer
  ARP during a transfer; if `bootcode.bin` does the same, a static ARP entry on the PC helps.

### Not known yet
- The `vmbuild.py` job `makeimg` in the real VM (the others have run there), and `ce.resetreg=all`.
- Pi 1 Model B: after a registry reset the agent did not answer within 2 minutes; the desktop is
  also slow to appear there. Not investigated.

## Power cycle, UART log and verdict

    python utils\bench.py boot raspi2 Release
    python utils\bench.py on | off | cycle | status

`boot` switches the smart plug off, waits 6 s (the power supply's capacitors), switches it on,
serves the image itself (no separate `netboot.py`) and records the UART. `--sd` boots from the card
instead. It passes when the kernel starts, the display driver loads, the USB hub comes up at high
speed and (network boot only) CE answers ping, and then watches 10 s more for a crash. Exit code: 0
passed, 1 failed, 2 the bench itself did not work. Every run gets a folder in `temp/runs` (not in
git): `uart.log` with the seconds since power on, `run.log` and `result.json`.

- `serlog.py`, `netboot.py` and terminals must be closed: they hold the serial port and UDP 67/69.
  This is checked before the power is touched.
- **Switching off is a plain power cut**, and the card is CE's root file system. When an address in
  `pi_addresses` answers ping, `boot`, `off` and `cycle` first shut CE down through the test agent
  and wait for `OEMPowerOff: halt` on the UART. Without an agent or without that line they refuse
  (exit code 2) and the power stays on; `--force` cuts it anyway, for a hung system. A CE without
  network is not noticed.
- The Pi stays on after a run.
- The plug runs ESPHome and is controlled through its own API, not Home Assistant: a Home Assistant
  token gives access to the whole home, the plug's key only to the plug.

Setup: `pip install pyserial aioesphomeapi`, then copy `utils/bench.conf.example` to
`utils/bench.conf` and fill it in. It holds every setting that depends on the bench: this PC's
address, the Pis' addresses and the TFTP window (also the defaults of `netboot.py`), serial port, smart plug, and for
later steps the build VM and the capture card. It is not in git, because it contains the plug's API
key; never commit it.

## Build, boot and test in one command

    python utils\bench.py test raspi2 Release --build bsp
    python utils\bench.py test raspi2 Release --run "memtest 200 -p 3" --test-timeout 300

`test` takes the options of `boot`. `--build bsp`, `full` or `makeimg` builds in the VM first and
stops there if that fails; without it the last image is used. Once CE is up it waits for the test
agent (pairing with it if it has no key, as after `--reset-registry`) and for the desktop, runs
`cputest -s 1` and `memtest 64 -p 1`, then the `--run` commands, takes a screenshot and checks the
HDMI output with the capture card.

- A program passes with exit code 0 within `--test-timeout` (default 120 s). The two standard ones
  are skipped if the image does not have them; a missing `--run` program fails.
- The UART is watched all the time: a crash or a restart of the kernel during a test ends the run.
- The screenshot only fails if it has a single colour. Look at it to judge the desktop.
- The run's folder also gets `tests.log` (output of the programs) and `screenshot.png`, and
  `result.json` lists every test. Exit code: 0 passed, 1 build, boot or a test failed, 2 the bench
  itself did not work.
- About 2 minutes with a BSP build on a Pi 3 B.

## Options for one boot (`cmdline.txt`)

    python utils\bench.py boot raspi1 Release --reset-registry [system|all]
    python utils\bench.py boot raspi1 Release --cmdline "ce.xyz=1"

The bench serves a `cmdline.txt` for this boot only; `netboot.py` has `--cmdline` too. The firmware
hands it to the OAL (`cmdline.c`, property tag `0x00050001`), which logs its length and every option
that starts with `ce.`. On an SD card the file works the same, but at every boot until it is removed.

- `ce.resetreg=system` (the default of `--reset-registry`): CE deletes the system hive and starts
  from the image's registry, so `platform.reg` changes apply. All settings under HKLM are lost, also
  the test agent's key: `bench.py pair` again.
- `ce.resetreg=all`: the user hives too. **CE then also deletes the user profile folders with all
  their files** (Microsoft's documentation of `IOCTL_HAL_GET_HIVE_CLEAN_FLAG`).

## Test agent on the Pi

Catalog item "Test agent (testagent.exe)" (`BSP_TESTAGENT`, Applications\Testing, off by default),
source `src\apps\testagent`. Once per SD card, with CE running:

1. Only if the card already holds a registry, which does not take new entries from `platform.reg`:
   boot once with `--reset-registry`, or run `testagent` (Start > Run), which adds itself to
   `HKLM\init`.
2. `python utils\bench.py pair` gives it the key from `bench.conf`.

Then `bench.py info` (uptime, `desktop=1` once the taskbar exists), `restart`, and the clean
shutdown in `boot`, `off` and `cycle` work.

    python utils\bench.py run --timeout 120 memtest 100 -p 2
    python utils\bench.py start idlemon
    python utils\bench.py put build\my.exe \Temp\my.exe
    python utils\bench.py get "\Temp\result.txt" [local file]
    python utils\bench.py screenshot [file.png]
    python utils\bench.py keys ctrl+esc r enter
    python utils\bench.py type "some text"
    python utils\bench.py mouse click 40 1010

- `run` waits, shows stdout and stderr (sent when the program ends), and returns 0 only for exit
  code 0 without a timeout (default 60 s). The program is ended at the timeout or on Ctrl+C. **What
  the program has not flushed by then is lost** (CE's C library buffers output to a file); the UART
  log has what it wrote with `RETAILMSG`. `cmd /c dir \Temp` works too.
- `put` and `run` test a newly built program without a new image. A program that is running cannot
  be replaced (error 32), and programs inside the image cannot be read with `get` or `copy`.
- `screenshot` shows what GDI sees: no video overlay planes and no hardware cursor. Default folder
  `temp/screenshots`; about 1.5 s at 1920x1080.
- `keys` presses combinations one after the other (names in `utils/agent.py`), `type` uses the US
  layout. Both go to the window that has the focus. `mouse` takes `move`, `click`, `double`,
  `right`, `down` or `up`, and pixels.
- Commands work side by side, so `restart` gets through while a program hangs in `run`; `run`
  notices the lost connection within about 30 s.
- From Git Bash set `MSYS_NO_PATHCONV=1`, or it rewrites arguments such as `/c`.
- TCP port 5710, one command per connection (`utils/agent.py`). The key is in
  `HKLM\Software\CEonPi\TestAgent`; deleting `\Windows\Registry` on the card removes it: pair again.
- **Not encrypted, and whoever pairs first owns the agent:** trusted networks and test images only.

## Build in the VM

In the VM, start `utils\vmbuild.bat` and leave its window open. Then, on the PC:

    python utils\vmbuild.py full raspi1 Release         like Build Solution (blddemo -q)
    python utils\vmbuild.py bsp raspi1 Release          like Build Current BSP (blddemo -qbsp)
    python utils\vmbuild.py dir raspi1 Release src/oal --clean --image
    python utils\vmbuild.py makeimg raspi1 Release
    python utils\vmbuild.py env raspi1 Release          only sets up the environment
    python utils\vmbuild.py status

`--clean` rebuilds everything (`full`, `dir`); `--image` runs makeimg after `dir`. Exit code: 0
built, 1 failed (the error lines are printed), 2 no answer from the VM. `full`, `bsp` and `makeimg`
only pass if the kernel image in `sdcard` is new.

- The worker (`vmbuild.ps1`, PowerShell 2.0) takes jobs from `temp/build` of the shared working tree
  and answers there, one folder per job: `build.log`, `result.txt`, `job.bat`, `env.txt`. No login
  into the VM and no open port is needed. It runs a fixed list of jobs and checks every value;
  still, whoever can write to the share can change what gets built.
- The environment comes from Platform Builder's `pbxmlutils /getbuildenv`, so catalog items and build
  options are those of the saved `RaspiCE.pbxml`. Save the OS design in the IDE first.
- Do not build in the IDE at the same time: both use `C:\WINCE700\build.log` and the same output
  folders. The worker refuses a job while it sees another build.
- `bsp` stops after a SYSGEN or catalog change (`BLDDEMO_NO_AUTOCLEAN`), because it would leave the
  public part of `cesysgen` missing; run `full`.

## HDMI capture card

    python utils\bench.py capture [file.png]
    python utils\bench.py capture --seconds 10 [file.ts]

With `[capture] device` set in `bench.conf`, `boot` and `test` record the HDMI output from power on.
The run's folder gets `video.ts` and `overview.png`, a picture every 2 s labelled with the seconds
since power on. `test` also opens the Start menu and looks for it in the video (test "video"), so a
frozen picture is not taken for a good one. Without the card, or with `--no-video`, the run goes on
and that test is skipped.

- It shows what the agent's screenshots cannot: firmware screens, boot splash, video overlay planes,
  the picture of a hung system.
- Needs Windows, ffmpeg in the PATH and the card's driver. `hdmicap.cs` (recorder) is compiled at the
  first use with the .NET Framework's C# compiler into `temp/capture`; `capture.py` does the rest.
- Only one program can use the card: close OBS.
- The card is an AVerMedia Live Gamer Portable Lite (GL310, USB 07ca:c835): 1920x1080 at 30 fps,
  1280x720 and 1024x768 at 60 fps, H.264 and AAC.
  ffmpeg cannot open its video: the DirectShow graph must be built by hand from the card's crossbar,
  capture and encoder filters. The encoder gives an MPEG transport stream.
- Trap: without the crossbar's audio output connected too, the capture filter does not start
  (`0x8007048F`, every time).
- Trap: the stream stops when the signal goes away and may stay stopped, or freeze, after it is back.
  The recorder therefore restarts the capture (0.8 s without video) when the signal returns, when no
  data came for 2 s, and when the UART log shows the kernel and the display driver starting.
- Trap: a restart must build the graph again. After only Stop and Run the card keeps the resolution
  it had before, or gives no data (seen after a change from 1920x1080 to 1280x720).
- After a resolution change the first second or two after the signal comes can still have the old size
  and decoding errors.
- The signal comes about 9 s after power on, goes and returns for good after about 17 s; between
  these the recording has gaps.

## Playback test

    python utils\bench.py play FILE [--start S]
    python utils\bench.py test raspi2 Release --play FILE

Plays 20 s of a video (H.264 and AAC in MP4) with `ceplayer` on the Pi and compares the HDMI output
with the file: 15 s of pictures (5 per second) and the loudness of the sound. `play` uses the running
system and takes 40 s. It fails when the picture is not the clip's or stands still, without sound,
with other sound, or when the two are more than 150 ms apart (after the correction below). The folder in `temp/runs` gets
`clip.mp4` (the excerpt, cut without encoding again), `player.png` (agent screenshot), `play.png`
(HDMI) and `video.ts`.

- `playback.py` finds the player's picture by vcvrend's colour key in the agent's screenshot: the
  video itself is on an overlay plane, which only the capture card sees.
- Trap: recordings have the sound 220 to 270 ms behind the picture (640x480 and 1080p clips). It
  comes from the capture setup, not from the Pi: a sync test clip played in sync on an HDMI monitor
  with speakers. `playback.py` subtracts it (`CARD_DELAY_MS`); do not judge sync from `video.ts`.
- Use a clip with movement and changes in loudness, or there is nothing to compare.
- Trap: ffmpeg cuts at the key frame before the start and hides the rest with an edit list. Picture
  and sound start about equally early, so this does not shift them.

## Planned parts

### Remote control and per-boot options
- A `ce.` option that names a startup test, which works without Ethernet in CE.
