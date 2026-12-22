$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# Retry only transport faults. A bad pin or a local checkout error needs attention.
function Invoke-DependencyDownload {
    param(
        [Parameter(Mandatory)] [string] $Name,
        [Parameter(Mandatory)] [scriptblock] $Command,
        [scriptblock] $BeforeRetry
    )
    $PSNativeCommandUseErrorActionPreference = $false
    $delays = @(5, 15)
    $transient = 'could not resolve host|connection (reset|refused|timed out)|timed out|early EOF|' +
        'unexpected disconnect|TLS connection was non-properly terminated|curl (6|7|18|28|52|55|56|92)\b|' +
        '(?:returned error: |HTTP (?:code )?)(429|5\d\d)\b'
    for ($attempt = 0; ; $attempt++) {
        $output = (& $Command 2>&1) -join "`n"
        $code = $LASTEXITCODE
        if ($code -eq 0) { return }
        if ($attempt -eq $delays.Count -or $output -notmatch $transient) {
            $detail = $output -replace 'https?://\S+', '<remote>'
            throw "$Name failed (exit $code). $detail"
        }
        if ($BeforeRetry) { & $BeforeRetry }
        $delay = $delays[$attempt] + (Get-Random -Minimum 0 -Maximum 3)
        Write-Warning "$Name hit a network error. Retrying in $delay seconds."
        Start-Sleep -Seconds $delay
    }
}

function Import-MsvcEnvironment {
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (-not (Test-Path -LiteralPath $vswhere)) {
            throw 'vswhere.exe was not found. Install Visual Studio 2022 with Desktop development with C++.'
        }

        $installPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if (-not $installPath) {
            throw 'No Visual Studio installation with the x64 C++ toolchain was found.'
        }

        $vcvars = Join-Path $installPath 'VC\Auxiliary\Build\vcvars64.bat'
        $environment = & $env:ComSpec /d /s /c "`"$vcvars`" >nul && set"
        $importedPath = $null
        foreach ($line in $environment) {
            if ($line -match '^([^=]+)=(.*)$') {
                # Codex and some terminal hosts expose both PATH and Path. vcvars
                # updates PATH; prefer that spelling when both are present, but
                # GitHub runners expose only the conventional mixed-case Path.
                if ($Matches[1] -ieq 'PATH') {
                    if ($Matches[1] -ceq 'PATH' -or $null -eq $importedPath) {
                        $importedPath = $Matches[2]
                    }
                    continue
                }
                Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2]
            }
        }
        if ($null -ne $importedPath) {
            Set-Item -Path Env:PATH -Value $importedPath
        }
    }

    # GitHub's Windows image also exposes MinGW. Ninja otherwise discovers its
    # c++.exe before cl.exe and silently mixes the GNU ABI with MSVC Qt/QCoro.
    $compiler = (Get-Command cl.exe -ErrorAction Stop).Source
    $env:CC = $compiler
    $env:CXX = $compiler
    foreach ($name in @('CC_LD', 'CXX_LD', 'WINDRES')) {
        Remove-Item -Path "Env:$name" -ErrorAction SilentlyContinue
    }
}

function Get-RepositoryRoot {
    return (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
}

function Get-WindowsImageMagickDirectory {
    return Join-Path (Get-RepositoryRoot) 'build\windows-tools\imagemagick'
}

function Get-Msys2Root {
    # CI supplies setup-msys2's actual installation; local installs use its usual path.
    $root = if ($env:MSYS2_LOCATION) { $env:MSYS2_LOCATION } else { 'C:\msys64' }
    foreach ($tool in @('bash.exe', 'cygpath.exe', 'make.exe', 'pkgconf.exe')) {
        if (-not (Test-Path -LiteralPath (Join-Path $root "usr\bin\$tool") -PathType Leaf)) {
            throw "Required MSYS2 tool is missing: $root\usr\bin\$tool. Install make, diffutils and pkgconf; set MSYS2_LOCATION for a non-default installation."
        }
    }
    return $root
}

# OpenSSL's VC targets require a native Windows Perl. MSYS Perl can see a
# Windows Configure path yet resolve FindBin against the build directory.
function Get-NativeWindowsPerl {
    $candidates = @()
    if ($env:SPOOL_WINDOWS_PERL) { $candidates += $env:SPOOL_WINDOWS_PERL }
    $candidates += Join-Path $env:SystemDrive 'Strawberry\perl\bin\perl.exe'
    $candidates += @(Get-Command perl.exe -All -ErrorAction SilentlyContinue | ForEach-Object { $_.Source })
    foreach ($candidate in ($candidates | Select-Object -Unique)) {
        if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
        $flavor = & $candidate -e 'print $^O' 2>$null
        if ($LASTEXITCODE -eq 0 -and (($flavor -join '').Trim() -eq 'MSWin32')) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }
    return $null
}

function Expand-WindowsSourceArchive {
    param(
        [Parameter(Mandatory)] [string] $Archive,
        [Parameter(Mandatory)] [string] $Destination,
        [int] $StripComponents = 0
    )
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    if (-not (Test-Path -LiteralPath $tar)) {
        # Wine lacks inbox bsdtar, and MSYS tar's compression subprocess
        # cannot run reliably there. Python is already a build prerequisite.
        & python (Join-Path $PSScriptRoot 'extract-archive.py') `
            $Archive $Destination --strip-components $StripComponents
        if ($LASTEXITCODE -ne 0) { throw "Extracting $Archive failed." }
        return
    }
    & $tar -xf $Archive -C $Destination "--strip-components=$StripComponents"
    if ($LASTEXITCODE -ne 0) { throw "Extracting $Archive failed." }
}

# tools\manifests\toolchain.json is the single place the Qt and FFmpeg
# versions are set; nothing here should repeat one.
function Get-ToolchainManifest {
    $manifest = Join-Path (Get-RepositoryRoot) 'tools\manifests\toolchain.json'
    return Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
}

function Get-DefaultQtRoot {
    $qt = (Get-ToolchainManifest).qt
    return "C:\Qt\$($qt.version)\$($qt.windowsKit)"
}

function Get-DefaultQCoroRoot {
    return "C:\Qt\$((Get-ToolchainManifest).qcoro.windowsPrefix)"
}

# Include the working tree and build contract, not just the submodule commit:
# local edits must never reuse a DLL or disposable source mirror from before them.
function Get-PreferredWindowsLlvmBin {
    # Visual Studio bundles an x64 LLVM matched to its MSVC STL headers (for
    # example VS 18.12's MSVC 14.52 STL rejects standalone LLVM 20 with
    # STL1000). Prefer Visual Studio's bundled LLVM when it carries the full
    # clang/lld/llvm-rc toolchain so both libmpv builds and revision checks
    # resolve the same compiler binary.
    if ($env:VSINSTALLDIR) {
        $vsLlvmBin = Join-Path $env:VSINSTALLDIR 'VC\Tools\Llvm\x64\bin'
        $vsLlvmTools = @('clang.exe', 'clang++.exe', 'clang-cl.exe', 'lld-link.exe', 'llvm-rc.exe')
        if ((Test-Path -LiteralPath $vsLlvmBin) -and
            (@($vsLlvmTools | Where-Object { -not (Test-Path -LiteralPath (Join-Path $vsLlvmBin $_) -PathType Leaf) }).Count -eq 0)) {
            return $vsLlvmBin
        }
    }
    $standalone = Join-Path $env:ProgramFiles 'LLVM\bin'
    if (Test-Path -LiteralPath $standalone) {
        return $standalone
    }
    return $null
}

function Get-MpvSourceRevision {
    $root = Get-RepositoryRoot
    $mpv = Join-Path $root 'mpv'
    $revision = & git -C $mpv rev-parse HEAD 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $revision) {
        throw 'Cannot establish the libmpv source identity; a Git checkout is required.'
    }
    $files = & git -C $mpv -c core.quotePath=false ls-files --cached --others --exclude-standard
    if ($LASTEXITCODE -ne 0) { throw 'Cannot enumerate the libmpv working tree.' }
    $inputs = [Collections.Generic.List[string]]::new()
    $inputs.Add($revision.Trim())
    foreach ($file in ($files | Sort-Object -Unique)) {
        $path = Join-Path $mpv $file
        $hash = if (Test-Path -LiteralPath $path -PathType Leaf) {
            (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        } else { 'deleted' }
        $inputs.Add("$file=$hash")
    }
    foreach ($file in @(
        'tools/windows/build-mpv.ps1', 'tools/windows/common.ps1',
        'tools/windows/build-ffmpeg.ps1', 'tools/windows/build-ffmpeg.sh',
        'tools/windows/check-ffmpeg.py', 'tools/windows/build-shader-tools.ps1',
        'tools/windows/extract-archive.py', 'tools/windows/build-streaming-dependencies.ps1',
        'tools/manifests/streaming-third-party.json', 'tools/cmake/StreamingDependencies.cmake',
        'tools/cmake/QuicBatchingProbe/CMakeLists.txt',
        'tools/prepare-streaming-sources.sh', 'tools/streaming-fingerprint.py',
        'tools/patches/curl-apple-mobile-sectrust.patch', 'tools/lib/manifest-sources.sh',
        'tools/manifests/mpv-native.json', 'tools/manifests/ffmpeg-capabilities.json',
        'tools/ffmpeg-capabilities.py'
    )) {
        $inputs.Add("$file=$((Get-FileHash -LiteralPath (Join-Path $root $file) -Algorithm SHA256).Hash)")
    }
    # The pinned WrapDB wraps build into libmpv as well.
    foreach ($wrap in (Get-ChildItem -LiteralPath (Join-Path $root 'tools/windows/wraps') -Filter '*.wrap' -File | Sort-Object Name)) {
        $inputs.Add("tools/windows/wraps/$($wrap.Name)=$((Get-FileHash -LiteralPath $wrap.FullName -Algorithm SHA256).Hash)")
    }
    $toolchain = Get-ToolchainManifest
    $inputs.Add(($toolchain.ffmpeg | ConvertTo-Json -Compress))
    $inputs.Add(($toolchain.shaderTools | ConvertTo-Json -Depth 5 -Compress))
    $preferredLlvm = Get-PreferredWindowsLlvmBin
    foreach ($name in @('cl.exe', 'clang.exe', 'lld-link.exe')) {
        $toolPath = if ($preferredLlvm -and $name -ne 'cl.exe' -and (Test-Path -LiteralPath (Join-Path $preferredLlvm $name) -PathType Leaf)) {
            Join-Path $preferredLlvm $name
        } else {
            (Get-Command $name -ErrorAction Stop).Source
        }
        $inputs.Add("$name=$((Get-FileHash -LiteralPath $toolPath -Algorithm SHA256).Hash)")
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        return [Convert]::ToHexString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(
            ($inputs -join "`n")))).ToLowerInvariant()
    } finally { $sha.Dispose() }
}

function Get-MpvRevisionStampPath {
    param([Parameter(Mandatory)] [string] $Directory)
    return (Join-Path $Directory '.spool-mpv-revision')
}

function Read-MpvRevisionStamp {
    param([Parameter(Mandatory)] [string] $Directory)
    $stamp = Get-MpvRevisionStampPath -Directory $Directory
    if (-not (Test-Path -LiteralPath $stamp)) {
        return $null
    }
    return (Get-Content -LiteralPath $stamp -Raw).Trim()
}

function Write-MpvRevisionStamp {
    param(
        [Parameter(Mandatory)] [string] $Directory,
        [string] $Revision
    )
    if (-not $Revision) {
        return
    }
    [IO.File]::WriteAllText((Get-MpvRevisionStampPath -Directory $Directory), "$Revision`n",
        [Text.UTF8Encoding]::new($false))
}

# True when $Prefix holds a libmpv built from the submodule as it stands now.
# Missing source identity is an error, never permission to accept an old DLL.
function Test-MpvBuildCurrent {
    param([Parameter(Mandatory)] [string] $Prefix)
    if (-not (Test-Path -LiteralPath (Join-Path $Prefix 'lib\mpv.lib'))) {
        return $false
    }
    $revision = Get-MpvSourceRevision
    return ((Read-MpvRevisionStamp -Directory $Prefix) -eq $revision)
}

function Initialize-WindowsBuildEnvironment {
    Import-MsvcEnvironment

    foreach ($directory in @((Join-Path $env:ProgramFiles 'CMake\bin'), (Get-WindowsImageMagickDirectory))) {
        if (Test-Path -LiteralPath $directory) {
            $env:PATH = "$directory;$env:PATH"
        }
    }

    $qtRoot = if ($env:SPOOL_QT_ROOT) { $env:SPOOL_QT_ROOT } else { Get-DefaultQtRoot }
    $qcoroRoot = if ($env:SPOOL_QCORO_ROOT) { $env:SPOOL_QCORO_ROOT } else { Get-DefaultQCoroRoot }
    $mpvRoot = if ($env:SPOOL_MPV_ROOT) { $env:SPOOL_MPV_ROOT } else { Join-Path (Get-RepositoryRoot) 'build\windows-deps\mpv' }

    foreach ($path in @($qtRoot, $qcoroRoot)) {
        if (-not (Test-Path -LiteralPath $path)) {
            throw "Required Windows dependency prefix was not found: $path"
        }
    }

    $env:SPOOL_QT_ROOT = $qtRoot
    $env:SPOOL_QCORO_ROOT = $qcoroRoot
    $env:SPOOL_MPV_ROOT = $mpvRoot
    $env:SPOOL_WINDOWS_PREFIX_PATH = "$qtRoot;$qcoroRoot"
    $env:PATH = "$qtRoot\bin;$env:PATH"
}

function Initialize-WindowsMpvBuildEnvironment {
    Import-MsvcEnvironment

    $toolDirectories = @(
        (Join-Path $env:ProgramFiles 'LLVM\bin'),
        (Join-Path $env:ProgramFiles 'Meson'),
        (Join-Path $env:ProgramFiles 'NASM'),
        (Join-Path $env:ProgramFiles 'Git\usr\bin')
    )
    $preferredLlvm = Get-PreferredWindowsLlvmBin
    if ($preferredLlvm) {
        $toolDirectories += $preferredLlvm
    }
    foreach ($directory in $toolDirectories) {
        if (Test-Path -LiteralPath $directory) {
            $env:PATH = "$directory;$env:PATH"
        }
    }

    $requiredTools = @('clang.exe', 'clang++.exe', 'lld-link.exe', 'llvm-rc.exe', 'meson.exe', 'ninja.exe', 'nasm.exe')
    foreach ($tool in $requiredTools) {
        if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
            throw "Required Windows mpv build tool was not found: $tool"
        }
    }

    $env:CC = 'clang'
    $env:CXX = 'clang++'
    $env:CC_LD = 'lld-link'
    $env:CXX_LD = 'lld-link'
    $env:WINDRES = 'llvm-rc'
}

function Get-MpvMirrorVersion {
    param([Parameter(Mandatory)] [string] $Source)

    # Peeled upstream v0.42.0 tag.
    $releaseVersion = '0.42.0'
    $releaseCommit = 'b0841e8c4d156b8403dc1876c4cbd9011eb583f3'
    $version = (Get-Content -LiteralPath (Join-Path $Source 'MPV_VERSION') -Raw).Trim()
    if ($version -ne "$releaseVersion-UNKNOWN") {
        return $version
    }
    # Only use an upstream release as the version base when it is in the
    # source history. A shallow or divergent checkout keeps its source version.
    & git -C $Source merge-base --is-ancestor $releaseCommit HEAD 2>$null
    if ($LASTEXITCODE -ne 0) {
        return $version
    }
    & git -C $Source diff --quiet HEAD --
    if ($LASTEXITCODE -ne 0) {
        return $version
    }
    $revision = & git -C $Source rev-parse --short=12 HEAD
    if ($LASTEXITCODE -ne 0 -or $revision -notmatch '^[0-9a-f]{12,40}$') {
        throw 'Cannot read the revision for the libmpv version resource.'
    }
    return "$releaseVersion+spool.$revision"
}

function Get-MpvFeatureArguments {
    param(
        [Parameter(Mandatory)] [string] $Platform,
        [switch] $IncludeSubprojects
    )

    $manifestPath = Join-Path (Get-RepositoryRoot) 'tools\manifests\mpv-native.json'
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    $platformArguments = $manifest.platforms.$Platform
    if ($null -eq $platformArguments) {
        throw "The mpv feature manifest has no platform named '$Platform'."
    }

    $arguments = @($manifest.common) + @($platformArguments)
    if ($IncludeSubprojects -and $manifest.subprojects.$Platform) {
        $arguments += @($manifest.subprojects.$Platform)
    }
    return @($arguments | ForEach-Object { "-D$_" })
}
