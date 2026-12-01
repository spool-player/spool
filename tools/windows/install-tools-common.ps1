. (Join-Path $PSScriptRoot 'common.ps1')

function Get-PinnedWindowsDownload {
    param(
        [Parameter(Mandatory)] [uri[]] $Uri,
        [Parameter(Mandatory)] [string] $Sha256
    )
    $directory = Join-Path (Get-RepositoryRoot) 'build\windows-downloads'
    New-Item -ItemType Directory -Force -Path $directory | Out-Null
    $name = [IO.Path]::GetFileName($Uri[0].AbsolutePath)
    $path = Join-Path $directory $name
    if ((Test-Path -LiteralPath $path -PathType Leaf) -and
        (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -eq $Sha256) {
        return $path
    }

    $partial = "$path.$([guid]::NewGuid()).partial"
    $PSNativeCommandUseErrorActionPreference = $false
    $delays = @(10, 30)
    try {
        for ($attempt = 0; ; $attempt++) {
            $source = $Uri[$attempt % $Uri.Count]
            try {
                # SourceForge serves HTML to PowerShell's default web client.
                & curl.exe --disable --fail --location --silent --show-error --connect-timeout 15 --max-time 120 `
                    --output $partial -- $source.AbsoluteUri
                if ($LASTEXITCODE -ne 0) { throw "curl exited with code $LASTEXITCODE." }
                if ((Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ne $Sha256) {
                    throw "The pinned download $name failed SHA-256 verification."
                }
                break
            } catch {
                if ($attempt -eq $delays.Count) { throw }
                $delay = $delays[$attempt]
                Write-Warning "Download of $name from $($source.Host) failed: $($_.Exception.Message) Retrying in $delay seconds."
                Start-Sleep -Seconds $delay
            }
        }
        Move-Item -LiteralPath $partial -Destination $path -Force
    } finally {
        if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath $partial -Force }
    }
    return $path
}

function Expand-PinnedWindowsArchive {
    param(
        [Parameter(Mandatory)] [string] $Archive,
        [Parameter(Mandatory)] [string] $Destination
    )
    $sevenZip = Join-Path $env:ProgramFiles '7-Zip\7z.exe'
    if (-not (Test-Path -LiteralPath $sevenZip -PathType Leaf)) {
        $sevenZip = (Get-Command 7z.exe -ErrorAction Stop).Source
    }
    & $sevenZip x -y "-o$Destination" $Archive | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Extracting $Archive failed." }
}

function Install-PinnedWindowsMsi {
    param([Parameter(Mandatory)] $Pin)

    $installer = Get-PinnedWindowsDownload -Uri $Pin.url -Sha256 $Pin.sha256
    $msiexec = Join-Path $env:SystemRoot 'System32\msiexec.exe'
    $process = Start-Process -FilePath $msiexec -ArgumentList '/i', "`"$installer`"", '/qn', '/norestart' -PassThru -Wait
    if ($process.ExitCode -notin @(0, 3010)) {
        throw "Installing $installer failed (MSI exit $($process.ExitCode))."
    }
}

function Install-PinnedWindowsNsisPackage {
    param(
        [Parameter(Mandatory)] [uri[]] $Uri,
        [Parameter(Mandatory)] [string] $Sha256,
        [Parameter(Mandatory)] [string] $Destination
    )
    $installer = Get-PinnedWindowsDownload -Uri $Uri -Sha256 $Sha256
    # NSIS reads /D as the unquoted remainder, including any spaces.
    $process = Start-Process -FilePath $installer -ArgumentList "/S /D=$Destination" -PassThru -Wait
    if ($process.ExitCode -ne 0) {
        throw "Installing $installer failed (exit $($process.ExitCode))."
    }
}
