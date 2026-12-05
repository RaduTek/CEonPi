@REM
@REM CEonPi raspi2 BSP (Pi 2/3): platform specific sysgen settings.
@REM
@REM cesysgen.bat calls this file (as %_PLATFORMROOT%\%_TGTPLAT%\cebasecesysgen.bat)
@REM before the public sysgen files in each pass, so a SYSGEN_ variable set
@REM here also pulls in its own dependencies.
@REM
@REM Each BSP catalog item (Catalog\raspi2.pbcxml) that needs Core OS
@REM components adds them here, as platform\raspi1\cebasecesysgen.bat does.
@REM
@REM "USB host controller (DWC OTG)": USB Host Support, USB HID Keyboard and Mouse
if "%BSP_USBHOST%"=="1" set SYSGEN_USB=1
if "%BSP_USBHOST%"=="1" set SYSGEN_USB_HID_CLIENTS=1

@REM "USB Ethernet (SMSC LAN95xx)": USB Host Support, Wired LAN (NDIS, TCP/IP)
if "%BSP_ETHERNET%"=="1" set SYSGEN_USB=1
if "%BSP_ETHERNET%"=="1" set SYSGEN_ETHERNET=1

@REM "Audio test (audiotest.exe)": Waveform Audio
if "%BSP_AUDIOTEST%"=="1" set SYSGEN_AUDIO=1

@REM "Volume tray icon (voltray.exe)": Waveform Audio, Common Control (trackbar),
@REM Standard Shell (taskbar notification area)
if "%BSP_VOLTRAY%"=="1" set SYSGEN_AUDIO=1
if "%BSP_VOLTRAY%"=="1" set SYSGEN_COMMCTRL=1
if "%BSP_VOLTRAY%"=="1" set SYSGEN_STANDARDSHELL=1

@REM "Serial port test (sertest.exe)": Console Window (console app; also adds
@REM the command processor)
if "%BSP_SERTEST%"=="1" set SYSGEN_CONSOLE=1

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

@REM "SD card host controller (Arasan eMMC)": SD Bus Driver, SD Memory, SD
@REM Standard Host Controller (the SD headers and libs sdhcbcm builds on), FAT File System,
@REM Partition Driver
if "%BSP_SDHOST%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDHOST%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_MSPART=1
@REM "SD card as root file system": the same components
if "%BSP_SDROOT%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDROOT%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDROOT%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDROOT%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDROOT%"=="1" set SYSGEN_MSPART=1
