@REM
@REM CEonPi BSP: platform specific sysgen settings.
@REM
@REM cesysgen.bat calls this file (as %_PLATFORMROOT%\%_TGTPLAT%\cebasecesysgen.bat)
@REM before the public sysgen files in each pass, so a SYSGEN_ variable set
@REM here also pulls in its own dependencies (for example SYSGEN_USB_HID_CLIENTS
@REM pulls in SYSGEN_USB_HID, which pulls in SYSGEN_USB; see public\cebase\oak\misc\winceos.bat).
@REM
@REM Each BSP catalog item (Catalog\raspi1.pbcxml) sets a BSP_ variable; the lines
@REM below add the Core OS components that item needs, the same way the stock
@REM IMX313DS BSP does for BSP_ACC. A component is only ever added, never
@REM removed: clearing a BSP item does not drop what other items still need.
@REM Same flat form as the stock BSPs (runs in every pass, which is harmless).
@REM

@REM "USB host controller (DWC OTG)": USB Host Support, USB HID Keyboard and Mouse
if "%BSP_USBHOST%"=="1" set SYSGEN_USB=1
if "%BSP_USBHOST%"=="1" set SYSGEN_USB_HID_CLIENTS=1

@REM "USB Ethernet (SMSC LAN95xx)": USB Host Support, Wired LAN (NDIS, TCP/IP)
if "%BSP_ETHERNET%"=="1" set SYSGEN_USB=1
if "%BSP_ETHERNET%"=="1" set SYSGEN_ETHERNET=1

@REM "SD card host controller (Arasan eMMC)", "SD card as root file system" and
@REM "Load optional modules from the SD card": SD Bus Driver, SD Memory, SD
@REM Standard Host Controller (sdhcbcm links its SDHCBase.lib), FAT File System,
@REM Partition Driver
if "%BSP_SDHOST%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDHOST%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_MSPART=1
@REM "SD card: Broadcom SDHOST (DMA)": the same components
if "%BSP_SDHOST_BCM%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDHOST_BCM%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDHOST_BCM%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDHOST_BCM%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDHOST_BCM%"=="1" set SYSGEN_MSPART=1
if "%BSP_SDROOT%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDROOT%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDROOT%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDROOT%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDROOT%"=="1" set SYSGEN_MSPART=1
if "%BSP_SDOFFLOAD%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDOFFLOAD%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDOFFLOAD%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDOFFLOAD%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDOFFLOAD%"=="1" set SYSGEN_MSPART=1

@REM "Analog audio (Pi 1 3.5 mm jack)" and "Audio test (audiotest.exe)":
@REM Waveform Audio
if "%BSP_AUDIO%"=="1" set SYSGEN_AUDIO=1
if "%BSP_VCAUDIO%"=="1" set SYSGEN_AUDIO=1
if "%BSP_AUDIOTEST%"=="1" set SYSGEN_AUDIO=1

@REM "Display: VideoCore IV (vc4disp)": DirectDraw (the driver is a DDGPE: the
@REM DirectDraw primary now, the hardware video overlay next)
if "%BSP_VC4DISP%"=="1" set SYSGEN_DDRAW=1
@REM "DirectShow probe (test only)": DirectShow with the MPEG-4 and MPEG-2
@REM demultiplexers (the streams the probe is there to look at)
if "%BSP_DSPROBE%"=="1" set SYSGEN_DSHOW=1
if "%BSP_DSPROBE%"=="1" set SYSGEN_DSHOW_MP4DEMUX=1
if "%BSP_DSPROBE%"=="1" set SYSGEN_DSHOW_MPEG2DEMUX=1
@REM "DirectShow graph probe tool (dsprobe.exe only)": the same, without the
@REM probe filter
if "%BSP_DSPROBE_EXE%"=="1" set SYSGEN_DSHOW=1
if "%BSP_DSPROBE_EXE%"=="1" set SYSGEN_DSHOW_MP4DEMUX=1
if "%BSP_DSPROBE_EXE%"=="1" set SYSGEN_DSHOW_MPEG2DEMUX=1
@REM "VideoCore video decoder (DirectShow)": DirectShow and the MPEG-4
@REM demultiplexer (MP4 files); the MPEG-1 splitter, AVI and ASF readers come
@REM with the OS design's own DirectShow items
if "%BSP_DSHOW_VCVDEC%"=="1" set SYSGEN_DSHOW=1
if "%BSP_DSHOW_VCVDEC%"=="1" set SYSGEN_DSHOW_MP4DEMUX=1
@REM "VideoCore overlay video renderer (DirectShow)": DirectShow
if "%BSP_DSHOW_VCVREND%"=="1" set SYSGEN_DSHOW=1
@REM "AAC audio decoder (DirectShow, fdk-aac)": DirectShow (its audio renderer
@REM is always included), Waveform Audio, the MPEG-4 demultiplexer
if "%BSP_DSHOW_AACDEC%"=="1" set SYSGEN_DSHOW=1
if "%BSP_DSHOW_AACDEC%"=="1" set SYSGEN_AUDIO=1
if "%BSP_DSHOW_AACDEC%"=="1" set SYSGEN_DSHOW_MP4DEMUX=1
@REM "DVD LPCM audio decoder (DirectShow)": DirectShow, Waveform Audio and the
@REM MPEG-2 demultiplexer (the only CE 7 filter that delivers DVD LPCM)
if "%BSP_DSHOW_LPCM%"=="1" set SYSGEN_DSHOW=1
if "%BSP_DSHOW_LPCM%"=="1" set SYSGEN_AUDIO=1
if "%BSP_DSHOW_LPCM%"=="1" set SYSGEN_DSHOW_MPEG2DEMUX=1

@REM "Volume tray icon (voltray.exe)": Waveform Audio, Common Control (trackbar),
@REM Standard Shell (taskbar notification area)
if "%BSP_VOLTRAY%"=="1" set SYSGEN_AUDIO=1
if "%BSP_VOLTRAY%"=="1" set SYSGEN_COMMCTRL=1
if "%BSP_VOLTRAY%"=="1" set SYSGEN_STANDARDSHELL=1

@REM "Serial port test (sertest.exe)": Console Window (console app; also adds
@REM the command processor)
if "%BSP_SERTEST%"=="1" set SYSGEN_CONSOLE=1

@REM "Memory test (memtest.exe)", "Disk speed test (disktest.exe)" and
@REM "Multi-core test (cputest.exe)": Console Window (console apps)
if "%BSP_MEMTEST%"=="1" set SYSGEN_CONSOLE=1
if "%BSP_DISKTEST%"=="1" set SYSGEN_CONSOLE=1
if "%BSP_CPUTEST%"=="1" set SYSGEN_CONSOLE=1

@REM "Test agent (testagent.exe)": Winsock
if "%BSP_TESTAGENT%"=="1" set SYSGEN_WINSOCK=1

@REM "System information (raspinfo.exe, raspinfocpl.cpl)": Common Controls (tab
@REM control), Control Panel
if "%BSP_RASPINFO%"=="1" set SYSGEN_COMMCTRL=1
if "%BSP_RASPINFO%"=="1" set SYSGEN_CTLPNL=1

@REM "Media Player (ceplayer.exe)": DirectShow, WMP OCX, Common Controls,
@REM Common Dialogs
if "%BSP_CEPLAYER%"=="1" set SYSGEN_DSHOW=1
if "%BSP_CEPLAYER%"=="1" set SYSGEN_DSHOW_WMP=1
if "%BSP_CEPLAYER%"=="1" set SYSGEN_COMMCTRL=1
if "%BSP_CEPLAYER%"=="1" set SYSGEN_COMMDLG=1

@REM "Touch screen: DSI display (firmware)": Touch Screen (tchproxy) and the
@REM mouse cursor (with touch alone GWES builds a touch-only cursor and the
@REM USB mouse pointer disappears)
if "%BSP_DSITOUCH%"=="1" set SYSGEN_TOUCH=1
if "%BSP_DSITOUCH%"=="1" set SYSGEN_CURSOR=1
@REM "Touch screen: USB HID multitouch": the same, and the USB HID class driver
if "%BSP_USBTOUCH%"=="1" set SYSGEN_TOUCH=1
if "%BSP_USBTOUCH%"=="1" set SYSGEN_CURSOR=1
if "%BSP_USBTOUCH%"=="1" set SYSGEN_USB_HID=1
@REM "Backlight: DSI display (firmware)": Backlight driver support, Common
@REM Controls (the Brightness applet's slider), Control Panel
if "%BSP_DSIBACKLIGHT%"=="1" set SYSGEN_BACKLIGHT=1
if "%BSP_DSIBACKLIGHT%"=="1" set SYSGEN_COMMCTRL=1
if "%BSP_DSIBACKLIGHT%"=="1" set SYSGEN_CTLPNL=1

@REM "Silverlight for Windows Embedded on OpenGL ES": Silverlight
if "%BSP_XRPLUGIN_OPENGL%"=="1" set SYSGEN_XAML_RUNTIME=1

@REM "Wi-Fi: onboard SDIO (Zero W/Pi 3)": Native Wi-Fi (the driver is an
@REM NDIS 6 Native 802.11 miniport). Not SYSGEN_WIFICPL: it brings in phone
@REM components and makeimg then stops at a missing mxip_swmgmt.vol.
if "%BSP_BCMWLAN%"=="1" set SYSGEN_ETH_80211_NWIFI=1
@REM "USB Wi-Fi (Realtek RTL8188EU/RTL8188FTV)": USB Host Support, Native Wi-Fi
@REM (the driver is an NDIS 6 Native 802.11 miniport)
if "%BSP_WIFI%"=="1" set SYSGEN_USB=1
if "%BSP_WIFI%"=="1" set SYSGEN_ETH_80211_NWIFI=1
@REM "Wi-Fi test (wlantest.exe)": Console Window, the WLAN API
if "%BSP_WLANTEST%"=="1" set SYSGEN_CONSOLE=1
if "%BSP_WLANTEST%"=="1" set SYSGEN_ETH_80211_NWIFI=1
