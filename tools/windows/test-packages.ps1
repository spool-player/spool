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
$stage = New-Item -ItemType Directory -Path "$temp-stage"
$out = "$temp-out"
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
    FileOpen $0 "$EXEDIR\arguments" w
    FileWriteUTF16LE $0 "$CMDLINE"
    FileClose $0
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
function Run-Silent($program) {
    $process = Start-Process -FilePath $program -ArgumentList '/S' -PassThru
    if (-not $process.WaitForExit(30000) -or $process.ExitCode -ne 0) { throw "Failed to run $program" }
}

Build-Fixture
$movies = '"C:\Media\映画 one.mkv" "C:\Media\Two films.mp4"'
$run = Start-Process $launcher -ArgumentList "/S /NCRC $movies" -PassThru
if (-not $run.WaitForExit(30000) -or $run.ExitCode -ne 0) { throw 'Portable launcher failed.' }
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
Run-Silent $setup
if ((Test-Path "$installed\obsolete") -or (Get-Content "$installed\mpv-2.dll") -ne 'second') {
    throw 'Update left the old package behind.'
}
Run-Silent "$installed\Uninstall.exe"
# NSIS relaunches the uninstaller from a temporary directory.
for ($i = 0; $i -lt 300 -and (Test-Path "$installed\Uninstall.exe"); $i++) { Start-Sleep -Milliseconds 100 }
if ((Get-Content "$installed\Downloads\movie.mkv") -ne 'keep' -or
    (Get-Content "$installed\imageformats\extra.txt") -ne 'keep' -or
    (@(Get-ChildItem $installed -Recurse -File -Force).Count -ne 2) -or ($keys | Where-Object { Test-Path $_ })) {
    throw 'Uninstall changed foreign files or left installed files or registry keys behind.'
}
