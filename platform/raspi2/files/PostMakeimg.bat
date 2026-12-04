@echo off
echo Running %0
rem
rem Checks that IMGFLASH is set
rem
if .%IMGFLASH%. == .. goto NoFlash

rem
rem Check that nk not too big
rem
if NOT EXIST nk.nb1 goto sizegood
echo.
echo Error! NK.BIN too big for bib settings.  Change NKLEN in config.bib
echo.
goto errorend

:sizegood

rem
rem Build the SD card folder %_flatreleasedir%\sdcard with mksdcard.ps1 (runs
rem from the platform tree, so an edit needs no Copy Files to Release Directory):
rem sdcard\kernel.img is nk.nb0 cut at the real image end (no padding to
rem ROMSIZE; nk.nb0 stays in place), and with
rem BSP_SDROOT=1 the folders and shortcuts that initobj.dat lists for the root
rem file system are added. Copy the contents of sdcard to the SD card root.
rem
pushd %_flatreleasedir%

rem An older build put kernel.img here; remove it so a stale copy is not used.
if NOT EXIST kernel.img goto nooldkern
echo deleting old kernel.img from the release dir (now in sdcard\kernel.img)
del kernel.img
:nooldkern

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%_TARGETPLATROOT%\files\scripts\mksdcard.ps1" < NUL
if ERRORLEVEL 1 goto mksdfail
popd

goto endit
:mksdfail
popd
echo.
echo Error! mksdcard.ps1 failed to build the sdcard folder
echo.
goto errorend
:NoFlash
echo.
echo IMGFLASH not set.  It must be set to create kernel.img
echo.
:errorend
echo Setting error level to indicate error to makeimg
exit /b 1
:endit
