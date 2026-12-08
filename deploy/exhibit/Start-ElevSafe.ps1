[CmdletBinding(DefaultParameterSetName = 'Auto')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Explicit')][string]$BackendExe,
    [Parameter(Mandatory, ParameterSetName = 'Explicit')][string]$SignalConfig,
    [Parameter(ParameterSetName = 'Explicit')][ValidatePattern('^[A-Fa-f0-9]{64}$')][string]$ExpectedBackendSha256,
    [Parameter(ParameterSetName = 'Explicit')][ValidatePattern('^COM[1-9][0-9]{0,4}$')][string]$ComPort = 'COM5',
    [Parameter(ParameterSetName = 'Explicit')][ValidateRange(1,65535)][int]$RadarPort = 29172,
    [Parameter(ParameterSetName = 'Explicit')][ValidateRange(1,65535)][int]$WsPort = 8080,
    [Parameter(ParameterSetName = 'Explicit')][switch]$RemoteControl,
    [Parameter(ParameterSetName = 'Auto')][switch]$Virtual,
    [Parameter(ParameterSetName = 'Auto')][switch]$MeasuredDoorFollow,
    [Parameter(ParameterSetName = 'Auto')][switch]$Preplay
)

$ErrorActionPreference = 'Stop'
if ($PSCmdlet.ParameterSetName -eq 'Auto') {
    $node = Get-Command node.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1
    $version = & $node.Source --version
    if ($LASTEXITCODE -ne 0 -or $version -notmatch '^v(\d+)\.' -or [int]$Matches[1] -lt 20) {
        throw 'Node.js 20 or newer is required.'
    }
    $runnerArgs = @()
    if ($Preplay) { $runnerArgs += '--preplay' }
    if ($Virtual) { $runnerArgs += '--virtual' }
    if ($MeasuredDoorFollow) { $runnerArgs += '--measured-door-follow' }
    & $node.Source (Join-Path $PSScriptRoot 'scenario-runner.js') @runnerArgs
    exit $LASTEXITCODE
}
$exe = (Resolve-Path -LiteralPath $BackendExe).Path
$cfg = (Resolve-Path -LiteralPath $SignalConfig).Path
if ($ExpectedBackendSha256 -and (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash -ne $ExpectedBackendSha256) {
    throw 'The Backend executable differs from the selected Exhibit build.'
}
$mapSetting = Select-String -LiteralPath $cfg -Pattern '^\s*background\.map_path\s*=\s*([^#]*)'
if (!$mapSetting -or @($mapSetting).Count -ne 1) { throw 'Select a recording cfg with one background.map_path.' }
$mapPath = $mapSetting.Matches[0].Groups[1].Value.Trim()
if (!$mapPath) { throw 'The recording cfg must specify its background map.' }
if (![IO.Path]::IsPathRooted($mapPath)) { $mapPath = Join-Path (Split-Path $cfg) $mapPath }
$map = (Resolve-Path -LiteralPath $mapPath).Path

# Keep the native process in the current console so it receives Ctrl+C.
$backendArgs = @('127.0.0.1', "$RadarPort", '--signal-config', $cfg, '--websocket',
    '--ws-bind', '127.0.0.1', '--ws-port', "$WsPort", '--ws-periodic-snapshot',
    '--radar-reconnect', '--radar-reconnect-eof', '--emulator-door-sim',
    '--model-exhibit-serial', $ComPort, '--exhibit-initial-sync',
    '--lost-display', '--danger-display-stabilization')
if ($RemoteControl) {
    if ($env:CONTROL_LOCAL_TOKEN -cnotmatch '^[A-Za-z0-9_-]{32,256}$') {
        throw 'Supply CONTROL_LOCAL_TOKEN in this console before enabling authenticated control.'
    }
    $backendArgs += '--ws-remote-control'
}

Write-Host "Radar 127.0.0.1:$RadarPort | Dashboard ws://127.0.0.1:$WsPort/radar | ESP32 $ComPort"
Write-Host "Signal config $cfg"
Write-Host "Background map $map"
Write-Host 'Start the Radar Emulator listener before running this script. Ctrl+C stops the Backend.'
& $exe @backendArgs
exit $LASTEXITCODE