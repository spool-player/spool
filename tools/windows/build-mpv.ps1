param(
    [switch] $Clean,
    # Maintenance only: re-resolve the pinned WrapDB wraps to the newest
    # releases, rewrite tools/windows/wraps, print the versions and stop.
    [switch] $UpdateWraps
)

# The Meson WrapDB dependencies libmpv falls back to, pinned by committed wrap
# files (exact version, source_hash and, where WrapDB adds a build, patch_hash)
# so a WrapDB release can neither change the shipped DLL nor break the build.
$pinnedWraps = Join-Path $PSScriptRoot 'wraps'
$wrapNames = @('expat', 'freetype2', 'fribidi', 'harfbuzz', 'libpng', 'luajit', 'zlib', 'xxhash')

function Get-WrapDbVersion {
    param([Parameter(Mandatory)] [string] $Path)
    $line = Select-String -LiteralPath $Path -Pattern '^wrapdb_version\s*=\s*(\S+)' | Select-Object -First 1
    if (-not $line) { throw "Pinned wrap has no wrapdb_version: $Path" }
    return $line.Matches[0].Groups[1].Value
}

if ($UpdateWraps) {
    $scratch = Join-Path ([IO.Path]::GetTempPath()) "spool-wrapdb-$([guid]::NewGuid().ToString('N'))"
    New-Item -ItemType Directory -Force (Join-Path $scratch 'subprojects') | Out-Null
    # meson wrap reads the subproject directory from a project file.
    [IO.File]::WriteAllText((Join-Path $scratch 'meson.build'), "project('spool-wrapdb')`n")
    Push-Location $scratch
    try {
        meson wrap update-db
        if ($LASTEXITCODE -ne 0) { throw 'Failed to update the Meson WrapDB catalog.' }
        foreach ($wrap in $wrapNames) {
            meson wrap install $wrap
            if ($LASTEXITCODE -ne 0) { throw "Failed to install the Meson wrap: $wrap" }
            $resolved = Join-Path (Join-Path $scratch 'subprojects') "$wrap.wrap"
            $text = [IO.File]::ReadAllText($resolved).Replace("`r`n", "`n")
            [IO.File]::WriteAllText((Join-Path $pinnedWraps "$wrap.wrap"), $text, [Text.UTF8Encoding]::new($false))
            Write-Host "$wrap $(Get-WrapDbVersion -Path $resolved)"
        }
    } finally {
        Pop-Location
        Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
    }
    # WrapDB keeps upstream's URL as the primary source, and some upstreams
    # serve only their newest release (zlib.net), so check each changed
    # source_url still resolves; the committed zlib wrap names GitHub instead.
    Write-Host "Rewrote the pinned wraps in $pinnedWraps; review and commit the diff."
    return
}

# Patch a fetched dependency's source in the disposable mirror. A pin bump can
# move the text a patch targets, and a silent no-op then surfaces much later as
# an unrelated configure or link error, so a patch that matches nothing stops
# the build here, by name. A retained mirror may already carry the patch.
function Edit-DependencySource {
    param(
        [Parameter(Mandatory)] [string] $Name,
        [Parameter(Mandatory)] [string] $Path,
        [Parameter(Mandatory)] [string] $OldText,
        [Parameter(Mandatory)] [string] $NewText
    )
    $text = [IO.File]::ReadAllText($Path)
    if ($text.Contains($NewText)) { return }
    if (-not $text.Contains($OldText)) {
        throw "The $Name patch no longer applies: '$OldText' is not in $Path. Its pinned revision moved; update the patch (or rebuild with -Clean if this mirror holds an older patched copy)."
    }
    [IO.File]::WriteAllText($Path, $text.Replace($OldText, $NewText), [Text.UTF8Encoding]::new($false))
}

. (Join-Path $PSScriptRoot 'common.ps1')
Initialize-WindowsMpvBuildEnvironment
$msysRoot = Get-Msys2Root

$root = Get-RepositoryRoot
$source = Join-Path $root 'mpv'
$dependencyRoot = Join-Path $root 'build\windows-deps'
$buildSource = Join-Path $dependencyRoot 'mpv-source'
$buildDirectory = Join-Path $dependencyRoot 'mpv-build'
$prefix = Join-Path $dependencyRoot 'mpv'
$packageCache = Join-Path $dependencyRoot 'meson-package-cache'

foreach ($path in @($buildSource, $buildDirectory, $prefix, $packageCache)) {
    $resolvedParent = [IO.Path]::GetFullPath((Split-Path $path -Parent))
    if (-not $resolvedParent.StartsWith([IO.Path]::GetFullPath($dependencyRoot), [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to modify a path outside the Windows dependency root: $path"
    }
}

if ($Clean) {
    foreach ($path in @($buildSource, $buildDirectory, $prefix)) {
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Recurse -Force
        }
    }
}

# Work in a disposable mirror so Meson wraps never dirty the mpv submodule.
# The mirror is a copy, so it goes stale the moment the submodule moves; re-seed
# it then rather than building the previous fork again. Ordinary retries, where
# the revision is unchanged, still retain the downloaded wraps.
$sourceRevision = Get-MpvSourceRevision
if ($sourceRevision -and (Test-Path -LiteralPath $buildSource)) {
    $mirroredRevision = Read-MpvRevisionStamp -Directory $buildSource
    if ($mirroredRevision -ne $sourceRevision) {
        Write-Host "mpv source mirror is at '$(if ($mirroredRevision) { $mirroredRevision } else { 'an unrecorded revision' })'; re-seeding from $sourceRevision"
        Remove-Item -LiteralPath $buildSource -Recurse -Force
        if (Test-Path -LiteralPath $buildDirectory) {
            Remove-Item -LiteralPath $buildDirectory -Recurse -Force
        }
    }
}
if (-not (Test-Path -LiteralPath $buildSource)) {
    New-Item -ItemType Directory -Force $buildSource | Out-Null
    Get-ChildItem -LiteralPath $source -Force |
        Where-Object { $_.Name -notin @('.git', 'build') } |
        Copy-Item -Destination $buildSource -Recurse -Force
    Write-MpvRevisionStamp -Directory $buildSource -Revision $sourceRevision
}
# Meson falls back to MPV_VERSION in the mirror, which has no Git metadata.
# Keep the proven upstream release base and identify the fork build explicitly.
$mirrorVersion = Get-MpvMirrorVersion -Source $source
$mirrorVersionPath = Join-Path $buildSource 'MPV_VERSION'
if ((Get-Content -LiteralPath $mirrorVersionPath -Raw).Trim() -cne $mirrorVersion) {
    [IO.File]::WriteAllText($mirrorVersionPath, "$mirrorVersion`n", [Text.UTF8Encoding]::new($false))
}
New-Item -ItemType Directory -Force $packageCache | Out-Null

$env:MESON_PACKAGE_CACHE_DIR = $packageCache
$subprojects = Join-Path $buildSource 'subprojects'
New-Item -ItemType Directory -Force $subprojects | Out-Null

Push-Location $buildSource
try {
    # Overwrite on every run, so a pin bump reaches a retained mirror too.
    foreach ($wrap in $wrapNames) {
        $pinned = Join-Path $pinnedWraps "$wrap.wrap"
        Copy-Item -LiteralPath $pinned -Destination (Join-Path $subprojects "$wrap.wrap") -Force
        Write-Host "Meson wrap: $wrap $(Get-WrapDbVersion -Path $pinned)"
    }

    & (Join-Path $PSScriptRoot 'build-streaming-dependencies.ps1') -Clean:$Clean
    if ($LASTEXITCODE -ne 0) { throw 'Building the private streaming closure failed.' }
    $streamingPrefix = Join-Path $dependencyRoot 'streaming-prefix'
    $streamingPkgConfig = (& (Join-Path $msysRoot 'usr\bin\cygpath.exe') -u "$streamingPrefix/lib/pkgconfig").Trim()
    Remove-Item (Join-Path $subprojects 'curl.wrap') -ErrorAction SilentlyContinue

    # FFmpeg is built from the same upstream source pin as every desktop.
    & (Join-Path $PSScriptRoot 'build-ffmpeg.ps1') -Clean:$Clean
    $ffmpegPrefix = Join-Path $dependencyRoot 'ffmpeg'
    $env:PKG_CONFIG_PATH = (& (Join-Path $msysRoot 'usr\bin\cygpath.exe') -u "$ffmpegPrefix/lib/pkgconfig").Trim()
    if ($LASTEXITCODE -ne 0) { throw 'Converting the FFmpeg pkg-config search path failed.' }

    # A GLSL compiler and SPIRV-Cross, which libplacebo needs for D3D11 and
    # Vulkan alike and which Windows has no other way to get.
    & (Join-Path $PSScriptRoot 'build-shader-tools.ps1') -Clean:$Clean
    Initialize-WindowsMpvBuildEnvironment
    $shaderTools = Join-Path $dependencyRoot 'shader-tools'
    $shaderPkgConfig = (& (Join-Path $msysRoot 'usr\bin\cygpath.exe') -u "$shaderTools/lib/pkgconfig").Trim()
    if ($LASTEXITCODE -ne 0) { throw 'Converting the shader tool pkg-config search path failed.' }
    $env:PKG_CONFIG_PATH = "$($env:PKG_CONFIG_PATH):$shaderPkgConfig`:$streamingPkgConfig"
    # mpv's own sources include libplacebo/vulkan.h, so the Vulkan headers have
    # to be on mpv's include path too, not only on libplacebo's.
    $shaderInclude = Join-Path $shaderTools 'include'
    $env:CFLAGS = "$env:CFLAGS -I$($shaderInclude -replace '\\', '/')".Trim()
    $env:CXXFLAGS = "$env:CXXFLAGS -I$($shaderInclude -replace '\\', '/')".Trim()
    # libplacebo hands its vulkan-sdk path to find_library for SPIRV but not
    # for glslang, which is then looked for on the default search path alone --
    # and found nowhere, silently, because it asks for it as optional. LIB is
    # that default path for clang and lld-link, so the libraries end up where
    # both the detection and the link will look.
    $env:LIB = "$(Join-Path $shaderTools 'lib');$env:LIB"
    # Discard the old Meson-port wrap when reusing a dependency checkout.
    Remove-Item (Join-Path $subprojects 'ffmpeg.wrap') -ErrorAction SilentlyContinue

    @'
[wrap-git]
url = https://github.com/libass/libass
revision = f9fd3d20dff1cd84b7c74c8ae7f79711ad7736fa
depth = 1
'@ | Set-Content -LiteralPath (Join-Path $subprojects 'libass.wrap') -Encoding ascii

    $libplaceboRevision = '275f7dea27924cdd34ab2e6c20e448b6bc4fab65'
    @"
[wrap-git]
url = https://code.videolan.org/videolan/libplacebo.git
revision = $libplaceboRevision
depth = 1
clone-recursive = true
"@ | Set-Content -LiteralPath (Join-Path $subprojects 'libplacebo.wrap') -Encoding ascii

    # This pinned libplacebo revision uses project_source_root(), which points
    # at mpv when libplacebo is nested as a Meson subproject. Correct the path
    # in the disposable mirror so its bundled Python generators are found.
    $libplaceboRoot = Join-Path $subprojects 'libplacebo'
    $existing = Test-Path -LiteralPath $libplaceboRoot
    Invoke-DependencyDownload 'Downloading libplacebo' {
        meson subprojects download libplacebo
    } -BeforeRetry {
        # Meson may treat a partial directory as an existing subproject.
        if (-not $existing -and (Test-Path -LiteralPath $libplaceboRoot)) {
            Remove-Item -LiteralPath $libplaceboRoot -Recurse -Force
        }
    }
    $actual = git -C $libplaceboRoot rev-parse HEAD
    if ($LASTEXITCODE -ne 0 -or $actual -ne $libplaceboRevision) {
        throw 'The libplacebo checkout does not match its pinned revision.'
    }
    Invoke-DependencyDownload 'Fetching libplacebo submodules' {
        git -C $libplaceboRoot submodule update --init --recursive
    }
    $libplaceboMeson = Join-Path $libplaceboRoot 'meson.build'
    $pythonExecutable = if (Get-Command py.exe -ErrorAction SilentlyContinue) {
        (& py.exe -3 -c 'import sys; print(sys.executable)').Trim()
    } elseif (Get-Command python.exe -ErrorAction SilentlyContinue) {
        (Get-Command python.exe).Source
    } else {
        throw 'A system Python interpreter is required by libplacebo build-time generators.'
    }
    $pythonMesonPath = $pythonExecutable.Replace('\', '/')
    Edit-DependencySource -Name 'libplacebo 3rdparty path' -Path $libplaceboMeson `
        -OldText "thirdparty = meson.project_source_root()/'3rdparty'" `
        -NewText "thirdparty = meson.current_source_dir()/'3rdparty'"
    Edit-DependencySource -Name 'libplacebo Python interpreter' -Path $libplaceboMeson `
        -OldText "python = import('python').find_installation()" `
        -NewText "python = import('python').find_installation('$pythonMesonPath')"

    # libplacebo hands vulkan-sdk/lib to the SPIRV lookup but not to the
    # glslang one beside it. Meson resolves a static find_library from
    # `clang++ --print-search-dirs`, which lists LLVM's own directories and
    # never reads LIB, so glslang is looked for where it cannot be and is
    # missed silently -- the link then fails on glslang::InitializeProcess.
    # Give that call the same search path its neighbour already gets.
    Edit-DependencySource -Name 'libplacebo glslang search path' `
        -Path (Join-Path $libplaceboRoot 'src\glsl\meson.build') `
        -OldText "cxx.find_library('glslang', required: required, static: static)" `
        -NewText "cxx.find_library('glslang', required: required, static: static, dirs: vulkan_lib_dirs)"

    $setupArguments = @(
        'setup',
        $buildDirectory,
        $buildSource,
        '--prefix', $prefix,
        '--libdir', 'lib',
        '--buildtype', 'release',
        '--default-library', 'shared',
        '--force-fallback-for', 'expat,freetype2,fribidi,harfbuzz,libpng,luajit,zlib,xxhash,libass,libplacebo',
        # libplacebo looks for glslang under <vulkan-sdk>/lib and takes the
        # headers from the same prefix, so the shader tools are handed to it
        # as though they were an SDK. They are not one: the Vulkan headers it
        # uses are its own, under 3rdparty.
        "-Dlibplacebo:vulkan-sdk=$($shaderTools -replace '\\', '/')"
    ) + @(Get-MpvFeatureArguments -Platform windows -IncludeSubprojects)

    if (Test-Path (Join-Path $buildDirectory 'build.ninja')) {
        $setupArguments = @('setup', '--reconfigure') + $setupArguments[1..($setupArguments.Count - 1)]
    } elseif (Test-Path -LiteralPath $buildDirectory) {
        Remove-Item -LiteralPath $buildDirectory -Recurse -Force
    }
    # Meson detects its compiler from scratch, and picks MSVC when CC is unset
    # -- then looks for link.exe and finds Git's, which is not a linker. Say
    # what it is about to be given, so a failure here names its own cause.
    Write-Host "mpv toolchain: CC=$env:CC CXX=$env:CXX CC_LD=$env:CC_LD"
    foreach ($tool in @('clang', 'lld-link', 'link')) {
        $found = (Get-Command $tool -ErrorAction SilentlyContinue)
        Write-Host "  $tool -> $(if ($found) { $found.Source } else { '<missing>' })"
    }
    & meson @setupArguments
    if ($LASTEXITCODE -ne 0) { throw 'Configuring the Windows libmpv build failed.' }

    # Meson 1.9 records a fallback's per-subproject core option during the
    # initial setup but may still instantiate that first fallback as shared.
    # Reapply these after the fallbacks exist so libmpv has no extra project
    # DLLs and installation does not expect import libraries for their tools.
    meson configure $buildDirectory '-Dluajit:default_library=static'
    if ($LASTEXITCODE -ne 0) { throw 'Configuring static Windows libmpv dependencies failed.' }

    # Ninja's default process fan-out can exhaust Windows process creation
    # resources while compiling the large static FFmpeg closure.
    meson compile -C $buildDirectory --jobs 4
    if ($LASTEXITCODE -ne 0) { throw 'Building Windows libmpv failed.' }

    if (Test-Path -LiteralPath $prefix) {
        Remove-Item -LiteralPath $prefix -Recurse -Force
    }
    meson install -C $buildDirectory
    if ($LASTEXITCODE -ne 0) { throw 'Installing Windows libmpv failed.' }
    Copy-Item (Join-Path $ffmpegPrefix 'bin\*.dll') (Join-Path $prefix 'bin')
    # libplacebo reaches SPIRV-Cross through its shared library, so that DLL is
    # part of libmpv's runtime closure and has to sit beside it for staging.
    Copy-Item (Join-Path $shaderTools 'bin\*.dll') (Join-Path $prefix 'bin')
    # mpv's own render_vk.h includes vulkan.h, and libplacebo keeps its copy of
    # the Vulkan headers under 3rdparty without handing them to whoever links
    # against it. The prefix is what the application compiles against, so the
    # headers travel with it -- that, and nothing else, is what decides whether
    # the application can compile its Vulkan path on Windows. No loader is
    # among them: this is not an SDK, and nothing here calls a Vulkan entry
    # point that the driver's own vulkan-1.dll does not supply at run time.
    foreach ($headers in @('vulkan', 'vk_video')) {
        $source = Join-Path $shaderTools "include\$headers"
        if (Test-Path -LiteralPath $source) {
            Copy-Item -LiteralPath $source -Destination (Join-Path $prefix 'include') -Recurse -Force
        }
    }
    # Name the revision this prefix was built from, so build.ps1 can tell a
    # current libmpv from one the submodule has moved past.
    Write-MpvRevisionStamp -Directory $prefix -Revision $sourceRevision
} finally {
    Pop-Location
}

$mpvDll = Get-ChildItem (Join-Path $prefix 'bin') -Filter '*mpv*.dll' -File | Select-Object -First 1
$mpvLibrary = Get-ChildItem (Join-Path $prefix 'lib') -Filter 'mpv.lib' -File | Select-Object -First 1
if (-not $mpvDll -or -not $mpvLibrary) {
    throw "The source build did not produce the expected libmpv DLL and MSVC import library below $prefix."
}

Write-Host "Built Windows libmpv from $source"
Write-Host "DLL: $($mpvDll.FullName) ($([math]::Round($mpvDll.Length / 1MB, 2)) MiB)"
Write-Host "Import library: $($mpvLibrary.FullName)"
