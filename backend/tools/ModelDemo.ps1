param(
    [Parameter(Mandatory=$true)][ValidateSet('Views','Backend','Feedback','TimedFeedback','SerialBench','ExhibitVirtual','ExhibitSerial')][string]$Scenario,
    [string]$BackendExe, [string]$SignalConfig, [string]$FrontendBuild,
    [string]$PythonExe,
    [string]$ComPort, [switch]$BenchApproved, [switch]$RemoteControl, [switch]$PreflightOnly, [switch]$InitialSync,
    [ValidateRange(1,65535)][int]$RadarPort = 29172,
    [ValidateRange(1,65535)][int]$HttpPort = 3000
)
$ErrorActionPreference = 'Stop'
if ($InitialSync -and $Scenario -notin @('ExhibitVirtual','ExhibitSerial')) {
    throw '-InitialSync requires an Exhibit scenario and a newly started Radar Emulator replay.'
}
if ($RemoteControl -and $Scenario -notin @('TimedFeedback','SerialBench','ExhibitVirtual','ExhibitSerial')) {
    throw '-RemoteControl requires a timed or exhibit feedback scenario.'
}
if (($ComPort -or $BenchApproved) -and $Scenario -notin @('SerialBench','ExhibitSerial')) {
    throw '-ComPort and -BenchApproved require a Serial scenario.'
}
if ($RemoteControl -and $env:CONTROL_LOCAL_TOKEN -cnotmatch '^[A-Za-z0-9_-]{32,256}$') {
    throw 'Supply CONTROL_LOCAL_TOKEN with the existing local Bridge credential before starting.'
}
if ($Scenario -in @('SerialBench','ExhibitSerial') -and (!$BenchApproved -or $ComPort -cnotmatch '^COM[1-9][0-9]{0,4}$')) {
    throw 'Serial scenarios require an explicit COM port and -BenchApproved after hardware bring-up.'
}
if ($Scenario -eq 'Views') {
    if (!$FrontendBuild -or !(Test-Path -LiteralPath (Join-Path $FrontendBuild 'index.html'))) {
        throw 'Supply -FrontendBuild with a production build configured for ws://127.0.0.1:8080/radar.'
    }
    if (!$PythonExe) {
        $python = Get-Command python.exe -CommandType Application -All -ErrorAction SilentlyContinue |
            Where-Object { $_.Source -notmatch '\\WindowsApps\\python\.exe$' } | Select-Object -First 1
        if (!$python) { throw 'Supply -PythonExe with the full path to a Windows Python 3 executable.' }
        $PythonExe = $python.Source
    }
    $PythonExe = (Resolve-Path -LiteralPath $PythonExe).Path
    if ($PreflightOnly) { Write-Host "Views preflight PASS at http://127.0.0.1:$HttpPort/"; return }
    Write-Host "Open http://127.0.0.1:$HttpPort/ in Windows Chrome. Ctrl+C stops the server."
    & $PythonExe -m http.server $HttpPort --bind 127.0.0.1 --directory (Resolve-Path -LiteralPath $FrontendBuild).Path
    exit $LASTEXITCODE
}
if (!$BackendExe -or !$SignalConfig) { throw 'Supply -BackendExe and -SignalConfig.' }
$exe = (Resolve-Path -LiteralPath $BackendExe).Path
$cfg = (Resolve-Path -LiteralPath $SignalConfig).Path
$options = switch ($Scenario) {
    'Backend'       { '--model-virtual'; '--emulator-auto-cycle' }
    'Feedback'      { '--model-feedback-virtual'; '--emulator-auto-cycle' }
    'TimedFeedback' { '--model-feedback-demo-virtual'; '--ws-periodic-snapshot' }
    'SerialBench'   { '--model-feedback-serial'; $ComPort; '--ws-periodic-snapshot' }
    'ExhibitVirtual' { '--model-exhibit-virtual'; '--ws-periodic-snapshot' }
    'ExhibitSerial'  { '--model-exhibit-serial'; $ComPort; '--ws-periodic-snapshot' }
}
if ($RemoteControl) { $options += '--ws-remote-control' }
if ($InitialSync) { $options += '--exhibit-initial-sync' }
if ($PreflightOnly) {
    Write-Host "$Scenario preflight PASS, Radar TCP 127.0.0.1:$RadarPort, WebSocket 127.0.0.1:8080"
    return
}
Write-Host "Waiting for the Radar Emulator TCP listener on $RadarPort. Ctrl+C stops the launcher."
while (!([Net.NetworkInformation.IPGlobalProperties]::GetIPGlobalProperties().GetActiveTcpListeners() |
        Where-Object { $_.Port -eq $RadarPort -and $_.Address.ToString() -in @('0.0.0.0','127.0.0.1') })) {
    Start-Sleep -Milliseconds 500
}
& $exe 127.0.0.1 $RadarPort --signal-config $cfg --websocket --ws-bind 127.0.0.1 --ws-port 8080 --radar-reconnect --radar-reconnect-eof --emulator-door-sim @options
exit $LASTEXITCODE
