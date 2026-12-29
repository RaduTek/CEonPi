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
rem Existing junctions are left alone. A real folder in the way is replaced if
rem it holds only junctions (from an older junctions.txt) and build logs; with
rem anything else in it, it is an error: look at what is left and delete it.
rem Close Visual Studio first, it keeps the folders open.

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
    if not errorlevel 1 (
        echo mkjunctions: exists: %LNK%
        goto :eof
    )
    call :clear
)
if exist "%LNK%\" (
    echo mkjunctions: ERROR: real folder in the way, not empty or in use: %LNK%
    set "ERR=1"
    goto :eof
)
for %%D in ("%LNK%\..") do if not exist "%%~fD\" mkdir "%%~fD"
mklink /J "%LNK%" "%TGT%"
if errorlevel 1 set "ERR=1"
goto :eof

rem Removes the real folder %LNK% if only junctions and build logs are in it.
rem rmdir must stay without /s: on a junction it removes the link alone, and it
rem refuses a folder that still holds files.
:clear
echo mkjunctions: replacing the folder %LNK%
for /f "delims=" %%L in ('dir /AL /B "%LNK%" 2^>nul') do rmdir "%LNK%\%%L"
for %%F in (Build.log Build.wrn Build.err bldsys.log bldsys.out bldsys.wrn bldsys.err) do (
    if exist "%LNK%\%%F" del /q "%LNK%\%%F"
)
rmdir "%LNK%"
goto :eof
