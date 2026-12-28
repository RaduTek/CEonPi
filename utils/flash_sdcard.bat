@echo off
setlocal enabledelayedexpansion
set "BASE=..\projects\RaspiCE\RaspiCE\RelDir"
set "DRV=D:"

if not exist "%BASE%\" (
    echo Base folder not found: %BASE%
    pause
    exit /b 1
)

if not exist %DRV%\ (
    echo Drive %DRV% not found. Is the SD card inserted?
    pause
    exit /b 1
)

echo Helper script for copying WEC7 build to SD card (%DRV%)
echo.
echo Select BSP:
choice /c 12 /n /m "[1] raspi1 (Pi 1, Zero) or [2] raspi2 (Pi 2, 3)? "
if errorlevel 2 (
    set "BSP=raspi2_ARMV7"
    set "KERNEL=kernel7.img"
) else (
    set "BSP=raspi1_ARMV6"
    set "KERNEL=kernel.img"
)
echo Selected: %BSP%
echo.

echo Select build variant:
choice /c 1234 /n /m "[1] Release, [2] Checked, [3] Release_Test or [4] Checked_Test? "
if errorlevel 4 (
    set "CFG=Checked_Test"
) else if errorlevel 3 (
    set "CFG=Release_Test"
) else if errorlevel 2 (
    set "CFG=Checked"
) else (
    set "CFG=Release"
)
set "SRC=%BASE%\%BSP%_%CFG%\sdcard"
echo Selected: %CFG%
echo.

if not exist "%SRC%\" (
    echo Source folder not found: %SRC%
    pause
    exit /b 1
)

rem Network boot (docs\automation.md): bootcode.bin asks the network only if there
rem is no start.elf on the card. config.txt then comes over the network too.
echo Select where the Pi loads the kernel from:
choice /c SN /n /m "[S]D card or [N]etwork (netboot.py, bench.py)? "
if errorlevel 2 (
    set "BOOT=NET"
    set "EXCLUDE=/XF start*.elf fixup*.dat kernel*.img config.txt"
    set "CARDFILES=bootcode.bin"
    echo Selected: Network
) else (
    set "BOOT=SD"
    set "EXCLUDE="
    set "CARDFILES=config.txt bootcode.bin start.elf"
    echo Selected: SD card
)
echo.

echo Select install mode:
choice /c URF /n /m "[U]pdate existing install/[R]einitialize registry/[F]resh install? "
if errorlevel 3 (
    set "MODE=FRESH"
    set "MODE_DESC=Fresh install"
) else if errorlevel 2 (
    set "MODE=REINIT"
    set "MODE_DESC=Reinitialize registry"
) else (
    set "MODE=UPDATE"
    set "MODE_DESC=Update existing install"
)
echo Selected: %MODE_DESC%
echo.

rem Safety 1: the drive must be removable media
powershell -NoProfile -Command "if ((Get-WmiObject Win32_LogicalDisk -Filter \"DeviceID='%DRV%'\").DriveType -eq 2) { exit 0 } else { exit 1 }"
if errorlevel 1 (
    echo %DRV% is not a removable drive. Refusing to modify it.
    pause
    exit /b 1
)

rem Safety 2: the drive must look like a Pi boot card
set "MISSING="
for %%F in (%CARDFILES%) do (
    if not exist "%DRV%\%%F" set "MISSING=%%F !MISSING!"
)
if defined MISSING (
    echo.
    echo WARNING: %DRV% does not look like a Pi boot card. Missing: !MISSING!
    echo It may be blank, a different card, or the wrong drive.
    echo.
    echo Contents of %DRV%
    dir /a "%DRV%\"
    echo.
    set "ANS="
    set /p "ANS=Type YES to continue anyway: "
    if /i not "!ANS!"=="YES" (
        echo Cancelled.
        pause
        exit /b 1
    )
)

if not exist "%SRC%\%KERNEL%" (
    echo %KERNEL% not found in %SRC%. Was the image made?
    pause
    exit /b 1
)
dir "%SRC%\%KERNEL%"

echo.
if "%MODE%"=="FRESH" (
    echo About to DELETE EVERYTHING on %DRV% and copy the %CFG% build:
) else if "%MODE%"=="REINIT" (
    echo About to UPDATE %DRV% with the %CFG% build and REINITIALIZE Windows\Registry:
) else (
    echo About to UPDATE %DRV% with the %CFG% build ^(overwriting existing files^):
)
echo   %SRC%
if "%BOOT%"=="NET" (
    echo For NETWORK BOOT: start*.elf, fixup*.dat and kernel*.img are not copied, and
    echo DELETED from %DRV% if present. The card will not boot without the network.
)
echo.
if "%MODE%"=="FRESH" (
    set "ANS="
    set /p "ANS=Type YES to erase %DRV% and continue: "
    if /i not "!ANS!"=="YES" (
        echo Cancelled.
        pause
        exit /b 1
    )
) else (
    choice /c YN /n /m "Continue? [Y/N] "
    if errorlevel 2 (
        echo Cancelled.
        pause
        exit /b 1
    )
)

if "%MODE%"=="FRESH" (
    echo Wiping %DRV% ...
    for /d %%D in (%DRV%\*) do rd /s /q "%%D" 2>nul
    del /f /q /a %DRV%\* 2>nul
)

if "%BOOT%"=="NET" (
    echo Removing the files that come over the network ...
    del /f /q "%DRV%\start*.elf" "%DRV%\fixup*.dat" "%DRV%\kernel*.img" 2>nul
    if exist "%DRV%\start*.elf" (
        echo Failed to delete start*.elf on %DRV%. Not ejecting.
        pause
        exit /b 1
    )
)

echo Copying files ...
robocopy "%SRC%" %DRV%\ /E /R:1 /W:1 /NP %EXCLUDE%
rem robocopy exit codes below 8 mean success
if errorlevel 8 (
    echo Copy FAILED. Not ejecting.
    pause
    exit /b 1
)

if "%MODE%"=="REINIT" (
    if exist "%DRV%\Windows\Registry\" (
        if exist "%DRV%\Windows\Registry.old\" (
            echo Deleting previous %DRV%\Windows\Registry.old ...
            rd /s /q "%DRV%\Windows\Registry.old"
            if exist "%DRV%\Windows\Registry.old\" (
                echo Failed to delete %DRV%\Windows\Registry.old. Not ejecting.
                pause
                exit /b 1
            )
        )
        echo Renaming %DRV%\Windows\Registry to Registry.old ...
        attrib -r -h -s "%DRV%\Windows\Registry" >nul 2>&1
        ren "%DRV%\Windows\Registry" "Registry.old"
        if errorlevel 1 (
            echo Failed to rename %DRV%\Windows\Registry. Not ejecting.
            pause
            exit /b 1
        )
    ) else (
        echo Note: %DRV%\Windows\Registry not found; nothing to rename.
    )
)

echo.
echo Copy complete. You can now copy any other files to %DRV%.
echo When you are done, press a key to eject it.
pause

echo Ejecting %DRV% ...
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0eject.ps1" %DRV%
if errorlevel 1 (
    echo %DRV% is still present. Close anything using it, or run this script as administrator, or eject it manually.
) else (
    echo %DRV% ejected, safe to remove.
)
pause
