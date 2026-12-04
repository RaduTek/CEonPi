@REM
@REM CEonPi raspi2 BSP (Pi 2/3): platform specific sysgen settings.
@REM
@REM cesysgen.bat calls this file (as %_PLATFORMROOT%\%_TGTPLAT%\cebasecesysgen.bat)
@REM before the public sysgen files in each pass, so a SYSGEN_ variable set
@REM here also pulls in its own dependencies.
@REM
@REM Each BSP catalog item (Catalog\raspi2.pbcxml) that needs Core OS
@REM components adds them here, as platform\raspi1\cebasecesysgen.bat does.
@REM The bring-up items (UART, on-screen debug output) need none yet.
@REM
