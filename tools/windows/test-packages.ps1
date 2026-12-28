# Exercise the real per-user installer only on a disposable Windows runner.
$ErrorActionPreference = 'Stop'
$installed = Join-Path $env:LOCALAPPDATA 'Programs\Spool'
$portable = Join-Path $env:LOCALAPPDATA 'spool-jellyfin\portable'
$keys = @('HKCU:\Software\Spool', 'HKCU:\Software\Classes\Applications\spool.exe',
    'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Spool')
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or (Test-Path $installed) -or (Test-Path $portable) -or
    ($keys | Where-Object { Test-Path $_ })) {
    throw 'The packaging test requires a fresh hosted Windows runner.'
}
$temp = New-TemporaryFile
$stage = New-Item -ItemType Directory -Path "$temp-stage files"
$out = "$temp-test packages"
New-Item -ItemType Directory -Path "$stage\imageformats", "$stage\obsolete" | Out-Null
Set-Content "$stage\imageformats\qwebp.dll" 'image'
Set-Content "$stage\mpv-2.dll" 'first'
Set-Content "$stage\obsolete\old file.dll" 'old'
$nsis = (Get-Command makensis.exe -ErrorAction SilentlyContinue).Source
if (-not $nsis) { $nsis = Join-Path ${env:ProgramFiles(x86)} 'NSIS\makensis.exe' }
@'
Unicode true
RequestExecutionLevel user
SilentInstall silent
OutFile "spool.exe"
Section
    ; The launcher can exit before this process starts. Publish the
    ; arguments only after closing the file that PowerShell will read.
    IfFileExists "$EXEDIR\hold" holding
    IfFileExists "$EXEDIR\arguments" done
    FileOpen $0 "$EXEDIR\arguments.tmp" w
    FileWriteUTF16LE $0 "$CMDLINE"
    FileClose $0
    Rename "$EXEDIR\arguments.tmp" "$EXEDIR\arguments"
    Goto done
holding:
    FileOpen $0 "$EXEDIR\ready" w
    FileClose $0
    ; Outlast both 30-second busy checks, even on a slow runner.
    StrCpy $0 1200
wait:
    Sleep 100
    IntOp $0 $0 - 1
    StrCmp $0 0 done
    IfFileExists "$EXEDIR\hold" wait
done:
SectionEnd
'@ | Set-Content "$stage\stub.nsi"
& $nsis /V2 "$stage\stub.nsi"
if ($LASTEXITCODE -ne 0) { throw 'Failed to compile the fixture program.' }
Move-Item "$stage\stub.nsi" "$temp-stub.nsi"

function Build-Fixture {
    & "$PSScriptRoot\package.ps1" -StageDirectory $stage.FullName -OutputDirectory $out | Out-Host
    $script:setup = (Get-Item "$out\*-Setup.exe").FullName
    $script:launcher = (Get-Item "$out\*-Portable.exe").FullName
}
function Run-Silent($program, $expected = 0, $options = '/S') {
    $process = Start-Process -FilePath $program -ArgumentList $options -PassThru
    if (-not $process.WaitForExit(30000)) { throw "Timed out running $program" }
    if ($process.ExitCode -ne $expected) {
        throw "Expected exit code $expected from $program, got $($process.ExitCode)"
    }
}
function While-Running($folder, [scriptblock]$check) {
    Set-Content "$folder\hold" 'hold'
    $running = Start-Process "$folder\spool.exe" -PassThru
    try {
        for ($i = 0; $i -lt 100 -and -not (Test-Path "$folder\ready"); $i++) { Start-Sleep -Milliseconds 100 }
        if (-not (Test-Path "$folder\ready")) { throw 'Fixture did not start.' }
        & $check
    } finally {
        Remove-Item -LiteralPath "$folder\hold"
        if (-not $running.WaitForExit(15000)) { throw 'Fixture did not exit.' }
        Remove-Item -LiteralPath "$folder\ready"
    }
}
function New-LegacyPayload($version, $id, $marker = $id) {
    $folder = New-Item -ItemType Directory -Path "$portable\$version-$id"
    Copy-Item "$stage\spool.exe", "$stage\mpv-2.dll" -Destination $folder.FullName
    Set-Content "$folder\.payload-complete" $marker -Encoding ascii -NoNewline
    return $folder.FullName
}

Build-Fixture
$movies = '"C:\Media\映画 one.mkv" "C:\Media\Two films.mp4"'
Run-Silent $launcher -options "/S /NCRC $movies"
$argsFile = "$portable\*\arguments"
for ($i = 0; $i -lt 100 -and -not (Test-Path $argsFile); $i++) { Start-Sleep -Milliseconds 100 }
$received = Get-Content $argsFile -Raw -Encoding Unicode
if (-not $received.EndsWith(" $movies") -or $received -match ' /(S|NCRC) ') {
    throw 'Portable launcher lost a file or changed its quoting.'
}
Run-Silent $setup
if (-not (Test-Path "$installed\obsolete\old file.dll") -or ($keys | Where-Object { -not (Test-Path $_) })) {
    throw 'The first package did not install completely.'
}
New-Item -ItemType Directory -Path "$installed\Downloads" | Out-Null
Set-Content "$installed\Downloads\movie.mkv" 'keep'
Set-Content "$installed\imageformats\extra.txt" 'keep'
Move-Item "$stage\obsolete" "$temp-unused"
Set-Content "$stage\mpv-2.dll" 'second'
Build-Fixture
$older = (Get-Item "$portable\*").FullName
While-Running $older {
    Run-Silent $launcher
    if (-not (Test-Path "$older\obsolete\old file.dll")) { throw 'A running payload was pruned.' }
}
$legacy = New-LegacyPayload '0.12.0' '0123456789abcdef'
$busy = New-LegacyPayload '0.11.0' '0123456789abcdef'
$wrong = New-LegacyPayload '0.12.0' '1111111111111111' '2222222222222222'
$extra = New-LegacyPayload '0.12.0' '2222222222222222' "2222222222222222`n"
$newer = New-LegacyPayload '0.12.1' '0123456789abcdef'
$linked = New-LegacyPayload '0.12.0' '3333333333333333'
New-Item -ItemType Junction -Path "$linked\plugins" -Target $stage.FullName | Out-Null
$junction = "$portable\0.12.0-4444444444444444"
Set-Content "$stage\.payload-complete" '4444444444444444' -Encoding ascii -NoNewline
New-Item -ItemType Junction -Path $junction -Target $stage.FullName | Out-Null
While-Running $busy {
    Run-Silent $launcher
    if (Test-Path $legacy) { throw 'The stopped 0.12.0 payload was left behind.' }
    foreach ($kept in $busy, $wrong, $extra, $newer, $linked, $junction) {
        if (-not (Test-Path "$kept\spool.exe") -or -not (Test-Path "$kept\mpv-2.dll")) {
            throw "Unsafe legacy payload cleanup in $kept"
        }
    }
}
Run-Silent $launcher
if (Test-Path $busy) { throw 'The older payload was left behind after exit.' }
if ((Test-Path "$older\spool.exe") -or -not (Test-Path "$older\arguments")) {
    throw 'Pruning must remove the inactive package and preserve foreign files.'
}
While-Running $installed {
    Run-Silent $setup 32
    # _?= keeps NSIS in this process so we get the actual uninstaller's exit code.
    Run-Silent "$installed\Uninstall.exe" 32 "/S _?=$installed"
    if ((Get-Content "$installed\mpv-2.dll") -ne 'first' -or -not (Test-Path "$installed\obsolete\old file.dll") -or
        ($keys | Where-Object { -not (Test-Path $_) })) {
        throw 'Setup or uninstall modified a running installation.'
    }
}
# Distinguish a replaced executable from the original fixture left in place.
$exe = Join-Path $installed 'spool.exe'
[IO.File]::AppendAllText($exe, 'old')
$reader = [IO.File]::Open($exe, 'Open', 'Read', 'ReadWrite, Delete')
try {
    Run-Silent $setup
} finally {
    $reader.Dispose()
}
if ((Test-Path "$installed\obsolete") -or (Get-Content "$installed\mpv-2.dll") -ne 'second' -or
    (Get-FileHash $exe).Hash -ne (Get-FileHash "$stage\spool.exe").Hash) {
    throw 'Update left the old package behind.'
}
# Simulate a scanner that permits changes. Windows can defer deleting
# spool.exe until the reader closes, so release it before counting files.
$reader = [IO.File]::Open($exe, 'Open', 'Read', 'ReadWrite, Delete')
try {
    Run-Silent "$installed\Uninstall.exe"
    # NSIS relaunches the uninstaller from a temporary directory.
    for ($i = 0; $i -lt 300 -and (Test-Path "$installed\Uninstall.exe"); $i++) { Start-Sleep -Milliseconds 100 }
    if (Test-Path "$installed\Uninstall.exe") { throw 'A shared reader blocked uninstall.' }
} finally {
    $reader.Dispose()
}
if ((Get-Content "$installed\Downloads\movie.mkv") -ne 'keep' -or
    (Get-Content "$installed\imageformats\extra.txt") -ne 'keep' -or
    (@(Get-ChildItem $installed -Recurse -File -Force).Count -ne 2) -or ($keys | Where-Object { Test-Path $_ })) {
    throw 'Uninstall changed foreign files or left installed files or registry keys behind.'
}
