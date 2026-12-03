@echo off
rem Creates the junctions that give each BSP the code shared in platform\raspi.
rem
rem Every platform\<bsp>\junctions.txt lists folders relative to the BSP root,
rem one per line (";" starts a comment). For each line, platform\<bsp>\<path>
rem becomes a junction to platform\raspi\<path>. Each path must also be listed
rem in platform\<bsp>\.gitignore, so git does not see the shared files twice.
rem
rem Run it in the build VM after cloning and whenever a junctions.txt changes.
rem Junctions need a local NTFS volume (not a network or shared-folder drive).
rem Existing junctions are left alone. A real folder in the way is an error:
rem delete it (it only holds old build output once its files have moved).

setlocal EnableExtensions
pushd "%~dp0.."
set "ROOT=%CD%"
popd
set "ERR=0"

for /d %%B in ("%ROOT%\platform\*") do (
    if exist "%%B\junctions.txt" (
        for /f "usebackq eol=; tokens=*" %%P in ("%%B\junctions.txt") do call :link "%%B" "%%P"
    )
)

if "%ERR%"=="0" (
    echo mkjunctions: done.
	pause
    exit /b 0
)
echo mkjunctions: FAILED, see the errors above.
pause
exit /b 1

rem %1 = BSP folder, %2 = path relative to it
:link
set "LNK=%~1\%~2"
set "TGT=%ROOT%\platform\raspi\%~2"
if not exist "%TGT%\" (
    echo mkjunctions: ERROR: shared folder missing: %TGT%
    set "ERR=1"
    goto :eof
)
if exist "%LNK%\" (
    dir /AL /B "%LNK%\.." 2>nul | findstr /X /I /C:"%~nx2" >nul
    if errorlevel 1 (
        echo mkjunctions: ERROR: real folder in the way, delete it: %LNK%
        set "ERR=1"
    ) else (
        echo mkjunctions: exists: %LNK%
    )
    goto :eof
)
for %%D in ("%LNK%\..") do if not exist "%%~fD\" mkdir "%%~fD"
mklink /J "%LNK%" "%TGT%"
if errorlevel 1 set "ERR=1"
goto :eof
