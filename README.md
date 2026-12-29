# Windows Embedded Compact (CE) on Raspberry Pi

This project contains Board Support Packages (BSPs) for Raspberry Pi single-board computers, made for Windows Embedded Compact 7 (CE 7.0):

- `platform/raspi1`: BCM2835 (Raspberry Pi 1 A/B, Pi Zero/Zero W), ARMv6
- `platform/raspi2`: BCM2836/BCM2837 (Raspberry Pi 2 and 3), ARMv7, with all four cores in use

Most drivers, apps and the OAL code are shared by both BSPs (`platform/raspi`), and one SD card can hold both kernels (`kernel.img` for the Pi 1/Zero, `kernel7.img` for the Pi 2/3; see [One card for every Pi](docs/sdroot.md#one-card-for-every-pi)).

<img src="docs/images/splash_logo_2x.png" alt="Windows Embedded Compact 7 + Raspberry Pi splash boot logo" width="400"><br>

<img src="docs/images/pi_1_ce_logo.jpg" alt="Raspberry Pi 1 Model B with a 3D-printed CE logo on top of it" width="400">&nbsp;&nbsp;<img src="docs/images/pi_zero_booted.jpg" alt="Raspberry Pi Zero booted to WEC7 desktop" width="400"><br>

<small>[3D model for the CE logo](https://www.printables.com/model/1675195-windows-ce-logo)</small>

This project was started out in 2013 by **Doug Boling** (Boling Consulting Inc, 
[www.bolingconsulting.com](http://bolingconsulting.com)) over on [Codeplex](https://web.archive.org/web/20140417034241/http://ceonpi.codeplex.com/) (RIP), but development stopped at the USB host controller driver. All the important work of getting the bootloader set up, a basic display driver and debugger connection has been layed out, but due to no USB drivers it wasn't usable.

See [Original README of 2013 project](docs/codeplex_readme.md) and [original author update from 2018](http://bolingconsulting.com/2018/what-happened-to-the-raspberry-pi-project/).

I picked up work in late 2026 and got a USB host driver working, making this BSP now usable. Still there's more drivers needed to get this project into a usable state.

Images with KITL disabled (`IMGNOKITL=1`) boot very fast, around 10 seconds from the moment power is applied.

### Disclaimers

**This BSP isn't intended for any serious use.** Windows CE is very much deprecated and has been replaced everywhere with Linux and especially Android for HMI.

**AI assistance has been used to develop these drivers.** This is merely a hobby project, and I only have basic knowledge of both the CE driver stack and the actual hardware of the Pi.<br>
This README document is mostly handwritten, but architecture docs under `docs/` are predominantly AI generated.

## Board support

Most of the work was done on the Pi 1 Model B. Images are also tested on the Pi Zero W, which works because it's based on the same BCM2835 SoC. The Pi 2/3 BSP (`raspi2`) was brought up on the Pi 3 Model B, see [docs/raspi2.md](docs/raspi2.md).

| Board | BSP | Features |
|-|-|-|
| Pi 1 Model B | raspi1 | HDMI, USB host, Ethernet, 3.5mm Audio, hardware video decode, IR receiver |
| Pi Zero (W) | raspi1 | HDMI, USB host, hardware video decode, IR receiver |
| Pi 3 Model B | raspi2 | HDMI, DSI display with touch, USB host, Ethernet, 3.5mm Audio, hardware video decode, IR receiver, 4 CPU cores, 1 GB RAM |
| Pi 2 Model B, Pi 3 Model B+ | raspi2 | Untested (no boards). The Pi 3 B+ Ethernet (LAN7515) has no driver |

## Installation

See [docs/installation.md](docs/installation.md)

## Hardware driver support

### Current

These are hardware features that are functional

| Feature | Driver State | Comments |
|-|-|-|
| [UART](docs/serial.md) | Complete | Serial port as COM1 or KITL + boot log |
| [Audio](docs/vcaudio.md) | Complete | Support HDMI and analog audio through the VideoCore firmware, as well as [audio through PWM directly](docs/audio.md) |
| [Display](docs/display.md) | Accelerated (CPU/DMA/GPU) | HDMI or composite TV output at the native display resolution.<br>Optimized drawing, hardware cursor, DirectDraw with a hardware video overlay[^3] |
| [Hardware video decode](docs/hwdecode.md) | Working | VideoCore H.264, MPEG-4 Part 2, H.263, MPEG-2 and VC-1 (WVC1) decoding through VCHIQ/MMAL, shown zero copy on the HVS overlay[^4] |
| [DirectShow](docs/dshow.md) | Working | VideoCore video decoder, zero-copy overlay renderer and AAC/DVD LPCM decoder filters, with the Media Player (`ceplayer.exe`) playing MP4, AVI, MPG and VOB files |
| [USB Host](docs/usb.md) | Almost complete | Supports all speeds (low[^1], full, high), USB hubs, input devices and mass storage  |
| [SD Host](docs/sdhost.md) | Working | Mounts FAT/exFAT partitions from the SD card, read and write. Broadcom SDHOST controller [with DMA](docs/bcmsdhost.md), or the Arasan controller, PIO only[^2] |
| [DSI display touch and backlight](docs/dsidisplay.md) | Working | Touch screen and backlight brightness of the official 7" display and compatible DSI panels, through the VideoCore firmware. Tested on a Pi 3 with a 5" 800x480 panel |
| [USB HID multitouch](docs/usbtouch.md) | Working | Monitors with a standard USB HID touch screen: 10 fingers, no calibration, hot plug, gestures and pinch to zoom in Internet Explorer. Tested on a Pi 1 and a Pi 3 with an ELO monitor |
| [USB Ethernet](docs/ethernet.md) | Working | SMSC LAN9512/LAN9514 on the Pi 1 Model B and Pi 3 Model B: DHCP, IPv4/IPv6, firmware MAC address. ~5.6 MB/s receive, ~3.8 MB/s send (Release build, Pi 1) |
| [Wi-Fi](docs/bcmwlan.md) | Working | Onboard Wi-Fi of the Pi 3 Model B and Zero W (2.4 GHz, BCM43430): open and WPA2-PSK networks, ~26 Mbit/s |
| [Consumer IR receiver](docs/cir.md) | Working | IR receiver module on a GPIO (GPIO18 by default). Decodes RC6 (incl. Windows Media Center remotes) and NEC; MCE remote buttons work as keys (navigation, volume, media) |
| [Multi-core (SMP)](docs/smp.md) | Working | Pi 2/3 only: the kernel runs on all four cores (3.92x speed-up with four busy threads on a Pi 3) |
| [Status LED](docs/statusled.md) | Complete | The ACT LED blinks a heartbeat (1 s on, 1 s off) on every board while the system runs |
| Power | Basic | CPU idles with WFI. Restart through the SoC watchdog; Start > Suspend shuts down (firmware halt, power cycle to restart). Optional apps: CPU idle monitor, Shut Down dialog |
| Real-Time Clock | Software | The Pi has no battery-backed RTC. The clock runs from the 1 MHz system timer and starts at the image build date on each boot; time set in Date/Time lasts until reboot |

[^1]: Low-speed USB devices won't work when connected to a Full-speed USB hub directly attached to the root port.<br>
Only applies to full-speed USB 1.1 hubs and the Pi Zero, since the Pi 1 B, 2 B and 3 B have a built-in USB 2.0 hub.<br>
This is a hardware limitation of the DWC2 controller, see [docs/usb.md](docs/usb.md) for more details.

[^2]: On the Arasan controller SD transfers use PIO (programmed I/O), not DMA. The BCM2835 Arasan's built-in SDHCI DMA (SDMA/ADMA2) does not work: the controller needs the external BCM DMA engine with EMMC DREQ pacing (as the FreeBSD and Linux drivers use), which the CE standard SD host MDD cannot drive. Driving the external DMA engine is a possible future improvement.

[^3]: The overlay is a VideoCore display plane on top of the desktop, set up through the firmware mailbox (no VCHIQ). With [TCPMP](https://github.com/radutek/TCPMP) (patched for CE 7's DirectDraw) a 360p video scaled to 1080p plays smoothly without tearing at about 75% CPU, against 100% CPU and heavy tearing when drawing to the framebuffer. Decoding can be done on the VideoCore IV GPU by apps that use DirectShow to render video. Only planar YUV 4:2:0 (YV12) is supported.

[^4]: MPEG-2 and VC-1 decoding need a licence enabled in the Raspberry Pi firmware (`start.elf`), which this project does not ship. Tested on the Pi 1 Model B and the Pi Zero W; H.264 also on the Pi 3 Model B.

### Future goals

Things I plan on getting working, in order of priority

| Feature | Comments |
|-|-|
| GPIO, I2C, SPI | Let CE apps control pins and peripherals (need to see if there's a standard CE API for this) |
| SD Host DMA | Current SD driver is PIO only; add external BCM DMA engine support (DREQ-paced) for faster transfers |
| USB Function | Useful only on the Pi Zero, let the Pi be connected as a USB device to a computer<br>(for ActiveSync or Mass Storage) |
| USB Isochronous mode | Needed for USB audio and video class devices<br>CE only includes a USB audio driver |

### Stretch goals

These are features I don't have much hope at implementing

| Feature | Comments |
|-|-|
| SDIO Wi-Fi | Support for the built-in Wi-Fi of the Pi Zero W and Pi 3 |
| Bluetooth | Support for the built-in Bluetooth of the Pi Zero W and Pi 3 |
| 3D GPU Acceleration | OpenGL ES on the VideoCore IV 3D core |
