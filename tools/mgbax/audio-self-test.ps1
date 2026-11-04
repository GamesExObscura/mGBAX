param([string]$TestDirectory = (Join-Path $PSScriptRoot ('test-output\audio-' + [guid]::NewGuid().ToString('N'))))
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Path $TestDirectory -Force | Out-Null
$settings = @{}
foreach ($name in @('config.ini', 'qt.ini')) {
    $path = Join-Path "$PSScriptRoot" $name
    $settings[$path] = if (Test-Path -LiteralPath $path) { [IO.File]::ReadAllBytes($path) } else { $null }
}
$results = @()
try {
    foreach ($device in @('wireless', 'cable')) {
        $folder = Join-Path $TestDirectory $device
        New-Item -ItemType Directory -Path $folder | Out-Null
        # A single RFU diagnostic keeps searching for an absent peer and can
        # intentionally hit the room's request limit. Use the cable diagnostic
        # as the audio workload in both rooms; protocol exchange is tested separately.
        $diagnostic = 'cable-0.gba'
        $rom = Join-Path $folder 'diagnostic.gba'
        Copy-Item -LiteralPath (Join-Path "$PSScriptRoot\diagnostics" $diagnostic) -Destination $rom
        $listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
        $listener.Start(); $port = $listener.LocalEndpoint.Port; $listener.Stop()
        $scriptFile = Join-Path $folder 'replay.json'
        $output = Join-Path $folder 'output'
        $scriptData = @{
            roms = @($rom); scripts = ,(,@(240, 0))
            output = $output; normalSpeed = $true; audioSync = 1; mute = 0; volume = 1
            wirelessAtStart = $false; stalls = @(@(30, 800), @(90, 800), @(150, 800))
            network = @{ host = '127.0.0.1'; port = $port; device = $device; password = ('Audio regression ' + [guid]::NewGuid().ToString('N')) }
        }
        $scriptData | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $scriptFile -Encoding utf8
        $process = Start-Process "$PSScriptRoot\mGBAX.exe" -ArgumentList @('--rfu-game-test', ('"' + $scriptFile + '"')) -WindowStyle Hidden -PassThru
        try {
            if (!$process.WaitForExit(30000)) { throw "Online $device audio test stalled. An audio output device is required. Details: $folder" }
            if ($process.ExitCode) { throw "Online $device audio replay failed: $($process.ExitCode). Details: $folder" }
            $report = Get-Content -LiteralPath (Join-Path $output 'report.json') -Raw | ConvertFrom-Json
            if (!$report.completed -or !$report.online -or ($report.audioRecoveries0 + $report.audioSilenceReads0) -lt 3) { throw "Online $device audio did not recover while staying connected. Details: $folder" }
            $results += @{ device = $device; passed = $true; onlineAtCompletion = $true; frames = $report.frame0; audioRecoveries = $report.audioRecoveries0; audioSilenceReads = $report.audioSilenceReads0; forcedPauses = 3; pauseMilliseconds = 800 }
        } finally {
            if (!$process.HasExited) { $process.Kill(); $process.WaitForExit() }
            $process.Dispose()
        }
    }
    $summary = @{ passed = $true; cases = $results; scope = 'Original diagnostic ROMs, normal audio synchronization, built-in online rooms, repeated CPU stalls' }
    $summary | ConvertTo-Json -Depth 6 | Set-Content "$PSScriptRoot\wireless-audio-test.json" -Encoding utf8
    $summary | ConvertTo-Json -Depth 6
} finally {
    foreach ($path in $settings.Keys) {
        if ($null -ne $settings[$path]) { [IO.File]::WriteAllBytes($path, [byte[]]$settings[$path]) }
        elseif (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path }
    }
}
