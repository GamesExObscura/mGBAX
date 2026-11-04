param([switch]$OffscreenUi)
$ErrorActionPreference = 'Stop'
$previousPlatform = [Environment]::GetEnvironmentVariable('QT_QPA_PLATFORM', 'Process')
$settings = @{}
foreach ($name in @('config.ini', 'qt.ini')) {
    $path = Join-Path "$PSScriptRoot" $name
    $settings[$path] = if (Test-Path -LiteralPath $path) { [IO.File]::ReadAllBytes($path) } else { $null }
}
try {
    if ($OffscreenUi) { [Environment]::SetEnvironmentVariable('QT_QPA_PLATFORM', 'offscreen', 'Process') }
    $radioTest = Start-Process "$PSScriptRoot\mGBAX.exe" -ArgumentList '--pokemon-radio-test' -WindowStyle Hidden -PassThru
    $radioHandle = $radioTest.Handle
    if (!$radioTest.WaitForExit(30000)) {
        $radioTest.Kill(); $radioTest.WaitForExit()
        throw 'Pokemon packet radio test timed out.'
    }
    if ($radioTest.ExitCode -ne 0) { throw 'Pokemon packet radio test failed. See Windows-x64/pokemon-radio-test.json.' }
    Get-Content "$PSScriptRoot\pokemon-radio-test.json"
    $gbTest = Start-Process "$PSScriptRoot\mGBAX.exe" -ArgumentList '--gb-cable-test' -WindowStyle Hidden -PassThru
    $gbHandle = $gbTest.Handle
    if (!$gbTest.WaitForExit(30000)) { $gbTest.Kill(); $gbTest.WaitForExit(); throw 'GB/GBC cable test timed out.' }
    if ($gbTest.ExitCode -ne 0) { throw 'GB/GBC cable test failed. See Windows-x64/gb-cable-test.json.' }
    Get-Content "$PSScriptRoot\gb-cable-test.json"
    foreach ($mode in @('loading', 'self', 'device')) {
        $arguments = @("--rfu-$mode-test", ('"' + "$PSScriptRoot\diagnostics\rfu-0.gba" + '"'), ('"' + "$PSScriptRoot\diagnostics\rfu-1.gba" + '"'))
        if ($mode -eq 'device') { $arguments += @(('"' + "$PSScriptRoot\diagnostics\cable-0.gba" + '"'), ('"' + "$PSScriptRoot\diagnostics\cable-1.gba" + '"')) }
        $test = Start-Process "$PSScriptRoot\mGBAX.exe" -ArgumentList $arguments -WindowStyle Hidden -PassThru
        $testNativeHandle = $test.Handle
        if (!$test.WaitForExit(60000)) {
            $test.Kill()
            $test.WaitForExit()
            throw "Frontend $mode test timed out after 60 seconds."
        }
        if ($test.ExitCode -ne 0) { throw "Frontend $mode test failed: $($test.ExitCode). See Windows-x64/wireless-$mode-test.json." }
        Get-Content "$PSScriptRoot\wireless-$mode-test.json"
    }
    [Environment]::SetEnvironmentVariable('QT_QPA_PLATFORM', $previousPlatform, 'Process')
    & "$PSScriptRoot\audio-self-test.ps1"
} finally {
    [Environment]::SetEnvironmentVariable('QT_QPA_PLATFORM', $previousPlatform, 'Process')
    foreach ($path in $settings.Keys) {
        if ($null -ne $settings[$path]) { [IO.File]::WriteAllBytes($path, [byte[]]$settings[$path]) }
        elseif (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path }
    }
}
