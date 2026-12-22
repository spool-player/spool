. (Join-Path $PSScriptRoot '..\..\tools\windows\common.ps1')

# Simulate native git failures, including stderr and nonzero process status.
function Start-Sleep([int] $Seconds) { $script:waits += $Seconds }
function Test-Download([string] $Message, [int] $Failures, [int] $Attempts) {
    $script:calls = 0
    $script:waits = @()
    $script:cleanups = 0
    $failed = $false
    try {
        Invoke-DependencyDownload 'Test fetch' {
            $script:calls++
            if ($script:calls -le $Failures) {
                git -c "alias.simulate=!echo '$Message' >&2; exit 1" simulate
            } else {
                git --version
            }
        } -BeforeRetry { $script:cleanups++ }
    } catch {
        if ($_.Exception.Message -notlike "*$Message*") { throw }
        $failed = $true
    }
    if ($failed -ne ($Failures -ge $Attempts) -or $script:calls -ne $Attempts -or
        $script:waits.Count -ne ($Attempts - 1) -or $script:cleanups -ne ($Attempts - 1)) {
        throw "Unexpected retry result for $Message ($script:calls attempts)"
    }
}

Test-Download 'success' 0 1
Test-Download 'fatal: early EOF' 1 2
Test-Download 'RPC failed; curl 56' 2 3
Test-Download 'The requested URL returned error: 503' 3 3
Test-Download 'not our ref' 3 1
Test-Download 'Authentication failed' 3 1
