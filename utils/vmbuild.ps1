# Build worker for the build VM (docs\automation.md, "Build in the VM").
#
# Start it with vmbuild.bat in the VM and leave the window open. It waits for
# jobs from vmbuild.py (on the PC) in temp\build of the working tree and runs
# them one at a time. A job is one of a fixed list: full, bsp, makeimg, dir,
# sdk, env. Nothing from the job file reaches a command line unchecked.
#
# temp\build:
#   worker.txt          rewritten every second while the worker runs; lists the actions
#   job.txt             the next job, "name=value" lines; taken by the worker
#   <id>\job.bat        what was run
#   <id>\env.bat        the build environment from pbxmlutils
#   <id>\build.log      everything the build printed
#   <id>\result.txt     exit code and message, written last
#
# Windows PowerShell 2.0. The parameters are only for testing it elsewhere.

param(
    [string]$WinceRoot = 'C:\WINCE700',
    [string]$PbDir = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Platform Builder\7.00\cepb\ideVS'),
    [int]$MaxJobs = 0
)

$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
# Only these OS designs are built: RaspiCE and those in designs.conf, read at the start
$Designs = @{ 'RaspiCE' = (Join-Path $Repo 'projects\RaspiCE\RaspiCE\RaspiCE.pbxml') }
$JobRoot = Join-Path $Repo 'temp\build'
$Cpu = @{ 'raspi1' = 'ARMV6'; 'raspi2' = 'ARMV7' }
$Kernel = @{ 'raspi1' = 'kernel.img'; 'raspi2' = 'kernel7.img' }
$Actions = @('full', 'bsp', 'makeimg', 'dir', 'sdk', 'env')
$Encoding = [Text.Encoding]::Default
$script:Beat = 0

function Read-Designs([string]$Path) {
    if (-not (Test-Path $Path)) { return }
    foreach ($line in [IO.File]::ReadAllLines($Path, $Encoding)) {
        if ($line -match '\A([A-Za-z0-9_]+) *= *([A-Za-z0-9_.\\ -]+\.pbxml) *\z') {
            if (-not $Designs.ContainsKey($matches[1])) {
                $Designs[$matches[1]] = [IO.Path]::GetFullPath((Join-Path $Repo $matches[2].Trim()))
            }
        } elseif ($line -notmatch '\A\s*(#|\z)') { Write-Host "vmbuild: line in designs.conf ignored: $line" }
    }
}

function Write-Lines([string]$Path, [string[]]$Lines) {
    [IO.File]::WriteAllLines($Path, $Lines, $Encoding)
}

function Write-Beat([string]$State) {
    $script:Beat++
    # The PC may be reading the file at this moment: the next beat follows soon
    try { Write-Lines (Join-Path $JobRoot 'worker.txt') @("beat=$($script:Beat)", "state=$State", "actions=$($Actions -join ',')") } catch { }
}

function Read-Job([string]$Path) {
    $job = @{ 'action' = ''; 'id' = ''; 'design' = 'RaspiCE'; 'bsp' = ''; 'config' = ''; 'dir' = ''; 'clean' = '0' }
    foreach ($line in [IO.File]::ReadAllLines($Path, $Encoding)) {
        $i = $line.IndexOf('=')
        if ($i -gt 0) { $job[$line.Substring(0, $i).Trim()] = $line.Substring($i + 1).Trim() }
    }
    return $job
}

# An SDK of the OS design is SDKs\<name>\<name>.sdkcfg beside the .pbxml
function Get-SdkConfig($Job) {
    return (Join-Path (Split-Path -Parent $Designs[$Job.design]) "SDKs\$($Job.dir)\$($Job.dir).sdkcfg")
}

# The .msi that the SDK configuration names
function Get-SdkMsi($Job) {
    $text = [IO.File]::ReadAllText((Get-SdkConfig $Job), $Encoding)
    if ($text -notmatch '<Property NAME="MSI file">([^<]+)</Property>') { throw 'no MSI file in the .sdkcfg' }
    $root = Split-Path -Parent $Designs[$Job.design]
    return ($matches[1].Trim() -replace '%pbworkspaceroot%', $root.Replace('$', '$$'))
}

# Returns an error text, or '' if the job is fine.
function Test-Job($Job) {
    if ($Actions -cnotcontains $Job.action) { return 'unknown action' }
    if (-not $Designs.ContainsKey($Job.design)) { return 'unknown design (designs.conf is read when vmbuild.bat starts)' }
    if (-not (Test-Path $Designs[$Job.design])) { return "no $($Designs[$Job.design])" }
    if (@('raspi1', 'raspi2') -cnotcontains $Job.bsp) { return 'unknown bsp' }
    if (@('Release', 'Checked', 'Release_Test', 'Checked_Test', 'Test') -cnotcontains $Job.config) { return 'unknown config' }
    if (@('0', '1') -cnotcontains $Job.clean) { return 'clean must be 0 or 1' }
    if ($Job.clean -eq '1' -and @('full', 'dir') -cnotcontains $Job.action) { return 'clean works with full and dir only' }
    if ($Job.action -eq 'dir') {
        # Folder names only: no drive, no "..", nothing that cmd.exe interprets
        if ($Job.dir -notmatch '\A[A-Za-z0-9_]+(\\[A-Za-z0-9_]+)*\z') { return 'bad folder name' }
        $dir = Join-Path $WinceRoot "platform\$($Job.bsp)\$($Job.dir)"
        if (-not ((Test-Path "$dir\sources") -or (Test-Path "$dir\dirs"))) {
            return "no sources or dirs file in $dir"
        }
    }
    if ($Job.action -eq 'sdk') {
        if ($Job.dir -notmatch '\A[A-Za-z0-9_]+\z') { return 'bad SDK name' }
        $cfg = Get-SdkConfig $Job
        if (-not (Test-Path $cfg)) { return "no $cfg" }
        if (-not (Test-Path "$PbDir\buildsdk.exe")) {
            $found = @(Get-ChildItem (Split-Path -Parent $PbDir) -Recurse -Include '*sdk*.exe' -ErrorAction SilentlyContinue |
                ForEach-Object { $_.FullName })
            return "no buildsdk.exe in $PbDir (found: $($found -join '; '))"
        }
    }
    # Two builds at a time share build.log and the output folders
    $busy = @(Get-Process | Where-Object {
        @('BuildOutputFilter', 'build', 'nmake', 'romimage') -contains $_.ProcessName })
    if ($busy.Count -gt 0) { return "another build is running ($($busy[0].ProcessName).exe)" }
    return ''
}

function New-JobScript($Job, [string]$Folder) {
    $cfg = "$($Job.bsp) $($Cpu[$Job.bsp]) $($Job.config)"
    $pbxml = $Designs[$Job.design]
    $rel = Join-Path (Split-Path -Parent $pbxml) ("RelDir\" + $cfg.Replace(' ', '_'))
    $s = @(
        '@echo off',
        "set `"_WINCEROOT=$WinceRoot`"",
        "`"$PbDir\pbxmlutils.exe`" /getbuildenv /workspace `"$pbxml`" /config `"$cfg`" > `"$Folder\env.bat`"",
        'if not "%ERRORLEVEL%"=="0" (',
        '    echo VMBUILD: ERROR: pbxmlutils failed',
        '    exit /b 90',
        ')',
        "call `"$Folder\env.bat`"",
        '@echo off',
        # The tail of the PATH in a build from the IDE: msbuild, pbxmlutils
        "set `"PATH=%PATH%;%SystemRoot%\Microsoft.NET\Framework\v3.5;%SystemRoot%\system32;%SystemRoot%;$PbDir`"",
        "set > `"$Folder\env.txt`"",
        "if /I not `"%_TGTPLAT%`"==`"$($Job.bsp)`" goto badenv",
        "if /I not `"%_TGTCPU%`"==`"$($Cpu[$Job.bsp])`" goto badenv",
        "if /I not `"%_FLATRELEASEDIR%`"==`"$rel`" goto badenv"
    )
    switch ($Job.action) {
        'env' { $s += 'echo VMBUILD: environment ok' ; $s += 'exit /b 0' }
        'full' {
            if ($Job.clean -eq '1') { $s += 'call blddemo clean -q' } else { $s += 'call blddemo -q' }
        }
        'bsp' {
            # After a SYSGEN change blddemo cleans everything, but -qbsp does
            # not bring the public part back: stop instead (a full build is due)
            $s += 'set BLDDEMO_NO_AUTOCLEAN=1'
            $s += 'call blddemo -qbsp'
        }
        'makeimg' { $s += 'call makeimg' }
        'sdk' { $s += "`"$PbDir\buildsdk.exe`" `"$pbxml`" `"$(Get-SdkConfig $Job)`"" }
        'dir' {
            $s += "cd /d `"%_TARGETPLATROOT%\$($Job.dir)`""
            $s += 'if not "%ERRORLEVEL%"=="0" exit /b 92'
            $s += 'if exist build.err del build.err'
            if ($Job.clean -eq '1') { $s += 'call build -c' } else { $s += 'call build' }
            $s += 'set "VMB_EXIT=%ERRORLEVEL%"'
            $s += 'if exist build.err ('
            $s += '    type build.err'
            $s += '    if "%VMB_EXIT%"=="0" set "VMB_EXIT=1"'
            $s += ')'
            $s += 'exit /b %VMB_EXIT%'
        }
    }
    $s += 'exit /b %ERRORLEVEL%'
    $s += ':badenv'
    $s += 'echo VMBUILD: ERROR: wrong environment: %_TGTPLAT% %_TGTCPU% %_FLATRELEASEDIR%'
    $s += 'exit /b 91'
    Write-Lines "$Folder\job.bat" $s
    return $rel
}

# Runs job.bat and returns its exit code. 32-bit cmd.exe, like the IDE.
function Invoke-JobScript([string]$Folder, [string]$State) {
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = "$env:SystemRoot\SysWOW64\cmd.exe"
    $info.Arguments = "/d /c `"`"$Folder\job.bat`" > `"$Folder\build.log`" 2>&1 < NUL`""
    $info.UseShellExecute = $false
    $info.WorkingDirectory = $Folder
    $proc = [Diagnostics.Process]::Start($info)
    try {
        while (-not $proc.WaitForExit(1000)) { Write-Beat $State }
        return $proc.ExitCode
    } finally {
        # Ctrl+C: do not leave a build running without its worker
        if (-not $proc.HasExited) { & taskkill.exe /T /F /PID $proc.Id | Out-Null }
    }
}

function Invoke-Job($Job) {
    # The id names the folder, so check it before anything is written
    if ($Job.id -notmatch '\A[0-9]{8}-[0-9]{6}-[a-z0-9]{1,8}\z') { Write-Host 'job without a valid id, ignored'; return }
    $folder = Join-Path $JobRoot $Job.id
    [IO.Directory]::CreateDirectory($folder) | Out-Null
    $text = "$($Job.design): $($Job.action) $($Job.bsp) $($Job.config) $($Job.dir)".Trim()
    Write-Host "$(Get-Date -Format 'HH:mm:ss')  $text"
    $start = Get-Date
    $exit = -1
    $message = ''
    try {
        $message = Test-Job $Job
        if ($message -eq '') {
            $rel = New-JobScript $Job $folder
            $exit = Invoke-JobScript $folder $Job.id
            if ($exit -ne 0) { $message = "exit code $exit" }
            elseif (@('full', 'bsp', 'makeimg') -ccontains $Job.action) {
                $img = Join-Path $rel "sdcard\$($Kernel[$Job.bsp])"
                if (-not (Test-Path $img)) { $message = "no $img" }
                elseif ((Get-Item $img).LastWriteTime -lt $start) { $message = "$img was not made again" }
            }
            elseif ($Job.action -eq 'sdk') {
                $msi = Get-SdkMsi $Job
                if (-not (Test-Path $msi)) { $message = "no $msi" }
                elseif ((Get-Item $msi).LastWriteTime -lt $start) { $message = "$msi was not made again" }
            }
        }
    } catch {
        $message = "worker: $($_.Exception.Message)"
    }
    $passed = 1
    if ($message -ne '') { $passed = 0 }
    $seconds = [int]((Get-Date) - $start).TotalSeconds
    Write-Lines "$folder\result.tmp" @("passed=$passed", "exit=$exit", "seconds=$seconds", "message=$message")
    [IO.File]::Move("$folder\result.tmp", "$folder\result.txt")
    if ($passed) { Write-Host "          passed, $seconds s" } else { Write-Host "          FAILED, $seconds s: $message" }
}

$created = $false
$mutex = New-Object Threading.Mutex($true, 'CEonPiVmBuild', [ref]$created)
if (-not $created) { Write-Host 'vmbuild: already running.'; exit 1 }
if (-not (Test-Path "$PbDir\pbxmlutils.exe")) { Write-Host "vmbuild: no pbxmlutils.exe in $PbDir"; exit 1 }

[IO.Directory]::CreateDirectory($JobRoot) | Out-Null
Read-Designs (Join-Path $Repo 'utils\designs.conf')
Write-Host "vmbuild: OS designs: $(($Designs.Keys | Sort-Object) -join ', ')"
$next = Join-Path $JobRoot 'job.txt'
$taken = Join-Path $JobRoot 'job.run'
foreach ($old in $next, $taken) { if (Test-Path $old) { [IO.File]::Delete($old) } }
Write-Host "vmbuild: waiting for jobs in $JobRoot (Ctrl+C stops)"
$done = 0
try {
    while ($MaxJobs -eq 0 -or $done -lt $MaxJobs) {
        Write-Beat 'idle'
        if (Test-Path $next) {
            [IO.File]::Move($next, $taken)
            $job = Read-Job $taken
            [IO.File]::Delete($taken)
            Invoke-Job $job
            $done++
        } else {
            Start-Sleep -Milliseconds 1000
        }
    }
} finally {
    try { [IO.File]::Delete((Join-Path $JobRoot 'worker.txt')) } catch { }
    $mutex.ReleaseMutex()
}
