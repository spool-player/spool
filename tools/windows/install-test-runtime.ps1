param([switch] $DownloadOnly)

. (Join-Path $PSScriptRoot 'install-tools-common.ps1')
$root = Get-RepositoryRoot
$pin = Get-Content -LiteralPath (Join-Path $root 'tools\manifests\windows-test-runtime.json') -Raw | ConvertFrom-Json
$mesaArchive = Get-PinnedWindowsDownload -Uri $pin.mesa.url -Sha256 $pin.mesa.sha256
$ffmpegVersion = (Get-ToolchainManifest).ffmpeg.version
$ffmpegUrl = "https://github.com/GyanD/codexffmpeg/releases/download/$ffmpegVersion/ffmpeg-$ffmpegVersion-essentials_build.7z"
$ffmpegArchive = Get-PinnedWindowsDownload -Uri $ffmpegUrl -Sha256 $pin.ffmpegCli.sha256
$tesseractArchive = Get-PinnedWindowsDownload -Uri $pin.tesseract.url -Sha256 $pin.tesseract.sha256
$englishData = Get-PinnedWindowsDownload -Uri $pin.tesseractEnglish.url -Sha256 $pin.tesseractEnglish.sha256
if ($DownloadOnly) { return }

$runtime = Join-Path $root 'build\windows-test-runtime'
$mesa = Join-Path $runtime "mesa-$($pin.mesa.version)"
$tesseract = Join-Path $runtime 'tesseract'
Expand-PinnedWindowsArchive -Archive $mesaArchive -Destination $mesa
Expand-PinnedWindowsArchive -Archive $ffmpegArchive -Destination $runtime
# The installer normally fetches language data at install time. Extract its
# binaries and use the separately verified English data for the OCR tests.
Expand-PinnedWindowsArchive -Archive $tesseractArchive -Destination $tesseract
Copy-Item -LiteralPath $englishData -Destination (Join-Path $tesseract 'tessdata\eng.traineddata') -Force
foreach ($file in @('opengl32.dll', 'libgallium_wgl.dll')) {
    if (-not (Test-Path -LiteralPath (Join-Path $mesa "x64\$file") -PathType Leaf)) {
        throw "The pinned Mesa x64 test runtime is missing $file."
    }
}
Write-Host "Installed pinned Mesa $($pin.mesa.version) llvmpipe, FFmpeg $ffmpegVersion and Tesseract with English OCR data."
