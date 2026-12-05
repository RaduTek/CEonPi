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
@REM "SD card host controller (Arasan eMMC)": SD Bus Driver, SD Memory, SD
@REM Standard Host Controller (sdhcbcm links its SDHCBase.lib), FAT File System,
@REM Partition Driver
if "%BSP_SDHOST%"=="1" set SYSGEN_SDBUS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SD_MEMORY=1
if "%BSP_SDHOST%"=="1" set SYSGEN_SDHC_STANDARD=1
if "%BSP_SDHOST%"=="1" set SYSGEN_FATFS=1
if "%BSP_SDHOST%"=="1" set SYSGEN_MSPART=1
