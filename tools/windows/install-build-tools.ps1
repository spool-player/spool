# Install the Windows build and packaging tools, for the Actions runner and a
# local checkout alike. The runner used to carry this list inline, so a local
# machine was set up by reading the workflow and retyping it -- and drifted
# from it. This script is the one copy; the workflow calls it.
#
#   tools\windows\install-build-tools.ps1            # install what is missing
#   tools\windows\install-build-tools.ps1 -VerifyOnly # only report
#
# MSYS2 supplies the shell FFmpeg is configured from. The runner installs it
# with msys2/setup-msys2 and points MSYS2_LOCATION at it, so this script only
# ensures its packages, and never installs MSYS2 itself.
param(
    [switch] $VerifyOnly
)

. (Join-Path $PSScriptRoot 'install-tools-common.ps1')

$nasmDirectory = Join-Path $env:ProgramFiles 'NASM'
$nsisDirectory = Join-Path ${env:ProgramFiles(x86)} 'NSIS'
$magickDirectory = Get-WindowsImageMagickDirectory
$toolDirectories = @(
    (Join-Path $env:ProgramFiles 'LLVM\bin'),
    (Join-Path $env:ProgramFiles 'Meson'),
    $nasmDirectory,
    (Join-Path $env:SystemDrive 'Strawberry\perl\bin'),
    $nsisDirectory,
    $magickDirectory
)

$requiredTools = @('cmake', 'ninja', 'clang', 'lld-link', 'meson', 'nasm', 'makensis', 'magick', 'perl')
$msys2Packages = @('make', 'diffutils', 'pkgconf', 'patch', 'tar', 'curl')

function Add-ToolDirectoriesToPath {
    foreach ($directory in $toolDirectories) {
        if ((Test-Path -LiteralPath $directory) -and ($directory -notin ($env:PATH -split ';'))) {
            $env:PATH = "$directory;$env:PATH"
        }
    }
}

Add-ToolDirectoriesToPath

if (-not $VerifyOnly) {
    $pins = (Get-ToolchainManifest).windowsTools
    $mesonExe = Join-Path $env:ProgramFiles 'Meson\meson.exe'
    if (-not (Test-Path -LiteralPath $mesonExe -PathType Leaf) -or (& $mesonExe --version) -ne $pins.meson.version) {
        Install-PinnedWindowsMsi -Pin $pins.meson
        if ((& $mesonExe --version) -ne $pins.meson.version) { throw "Expected Meson $($pins.meson.version)." }
    }
    if (-not (Get-Command nasm.exe -ErrorAction SilentlyContinue)) {
        Install-PinnedWindowsNsisPackage -Uri $pins.nasm.url -Sha256 $pins.nasm.sha256 -Destination $nasmDirectory
    }
    if (-not (Get-NativeWindowsPerl)) {
        Install-PinnedWindowsMsi -Pin $pins.strawberryPerl
    }
    if (-not (Get-Command makensis.exe -ErrorAction SilentlyContinue)) {
        Install-PinnedWindowsNsisPackage -Uri $pins.nsis.urls -Sha256 $pins.nsis.sha256 -Destination $nsisDirectory
    }
    if (-not (Get-Command magick.exe -ErrorAction SilentlyContinue)) {
        $archive = Get-PinnedWindowsDownload -Uri $pins.imageMagick.url -Sha256 $pins.imageMagick.sha256
        Expand-PinnedWindowsArchive -Archive $archive -Destination $magickDirectory
    }
    Add-ToolDirectoriesToPath
}

$missing = @()
foreach ($tool in $requiredTools) {
    $command = Get-Command $tool -ErrorAction SilentlyContinue
    if ($tool -eq 'perl') {
        $nativePerl = Get-NativeWindowsPerl
        if ($nativePerl) {
            Write-Host "native Perl -> $nativePerl"
        } else { $missing += 'native Windows Perl (Strawberry Perl)' }
    } elseif ($command) {
        Write-Host "$tool -> $($command.Source)"
    } else {
        $missing += $tool
    }
}
if ($missing.Count -gt 0) {
    throw "Required build tools are missing: $($missing -join ', ')"
}

# Get-Msys2Root reports the installation and checks the tools FFmpeg needs, so
# a missing MSYS2 names itself here rather than midway through a libmpv build.
$msysRoot = Get-Msys2Root
Write-Host "msys2 -> $msysRoot"
if (-not $VerifyOnly -and -not $env:MSYS2_LOCATION) {
    # A local MSYS2 is installed without the packages; the runner's action
    # installs them itself, and its MSYS2_LOCATION is how that case is known.
    & (Join-Path $msysRoot 'usr\bin\bash.exe') -lc "pacman -S --noconfirm --needed $($msys2Packages -join ' ')"
    if ($LASTEXITCODE -ne 0) { throw 'Installing the MSYS2 packages failed.' }
}

Write-Host 'Windows build tools are ready.'
