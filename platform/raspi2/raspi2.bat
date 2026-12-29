@REM
@REM CEonPi raspi2 BSP: BCM2836 / BCM2837 (Raspberry Pi 2, Pi 3), ARMV7.
@REM
@ECHO OFF
@REM This file sets BSP-specific environment variables that are active during
@REM build. It defines the default state.
rem
rem No BSP_NOTOUCH: the touch proxy (common.bib / common.reg) comes in with
rem the Touch Screen component, which the catalog item "Touch screen: DSI
rem display (firmware)" (BSP_DSITOUCH) selects.
rem
rem IMGFLASH=1 configures the kernel to be read off the SD card (kernel7.img,
rem written to <release dir>\sdcard by files\scripts\mksdcard.ps1).
rem
set IMGFLASH=1
rem
rem Drivers and applications are opt-in catalog items (Catalog\raspi2.pbcxml).
rem During bring-up the BSP builds only the OAL, KITL and the boot console;
rem the drivers from platform\raspi are added item by item.
