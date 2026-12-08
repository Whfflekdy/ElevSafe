[CmdletBinding(DefaultParameterSetName = 'Auto')]
param(
    [Parameter(ParameterSetName = 'Local', Mandatory)][switch]$Local,
    [Parameter(ParameterSetName = 'School', Mandatory)][switch]$School,
    [Parameter(ParameterSetName = 'Local', Mandatory)][string]$FrontendBuild,
    [Parameter(ParameterSetName = 'Local')][string]$PythonExe,
    [Parameter(ParameterSetName = 'Local')][ValidateRange(1,65535)][int]$HttpPort = 13000,
    [Parameter(ParameterSetName = 'School')][ValidateRange(1,65535)][int]$WsPort = 8080,
    [Parameter(ParameterSetName = 'School')][uri]$IngestEndpoint,
    [Parameter(ParameterSetName = 'School')][switch]$RemoteControl
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
if ($Local) {
    $views = @{ Scenario = 'Views'; FrontendBuild = $FrontendBuild; HttpPort = $HttpPort }
    if ($PythonExe) { $views.PythonExe = $PythonExe }
    & (Join-Path $root 'backend/tools/ModelDemo.ps1') @views
    exit $LASTEXITCODE
}

$node = Get-Command node.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1
$version = & $node.Source --version
if ($LASTEXITCODE -ne 0 -or $version -notmatch '^v(\d+)\.' -or [int]$Matches[1] -lt 20) {
    throw 'Node.js 20 or newer is required.'
}
$scriptPath = Join-Path $root 'deploy/bridge/bridge.js'
$auto = $PSCmdlet.ParameterSetName -eq 'Auto'
if ($auto) {
    try {
        $settings = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $PSScriptRoot 'config.local.json') | ConvertFrom-Json
        $endpoint = [uri]$settings.ingestEndpoint
    } catch { throw 'Cannot read local Bridge settings.' }
    if (!$endpoint.IsAbsoluteUri -or $endpoint.Scheme -notin @('ws', 'wss') -or
        $endpoint.AbsolutePath -cne '/ingest' -or $endpoint.UserInfo -or $endpoint.Query -or
        $endpoint.Fragment -or $settings.ingestKey -isnot [string] -or !$settings.ingestKey) {
        throw 'Set the approved ingest endpoint and ingest key in config.local.json.'
    }
    $RemoteControl = $settings.remoteControl -eq $true
}

$previous = @{}
foreach ($name in 'LOCAL_URL','REMOTE_URL','CONTROL_LOCAL_URL','CONTROL_ENABLED',
    'CONTROL_LOCAL_TOKEN','CONTROL_BRIDGE_TOKEN','CONTROL_REMOTE_URL','CONTROL_ALLOW_INSECURE_DEMO') {
    $previous[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}
try {
    if ($auto) {
        $env:REMOTE_URL = $endpoint.AbsoluteUri + '?key=' + [uri]::EscapeDataString($settings.ingestKey)
        $env:CONTROL_LOCAL_TOKEN = $settings.controlLocalToken
        $env:CONTROL_BRIDGE_TOKEN = $settings.controlBridgeToken
        $env:CONTROL_REMOTE_URL = $settings.controlRemoteUrl
        $env:CONTROL_ALLOW_INSECURE_DEMO = if ($settings.allowInsecureDemo -eq $true) { '1' } else { '0' }
    }
    if ($RemoteControl) {
        $url = $null
        $schemes = if ($env:CONTROL_ALLOW_INSECURE_DEMO -ceq '1') { @('wss', 'ws') } else { @('wss') }
        if (![uri]::TryCreate($env:CONTROL_REMOTE_URL, [UriKind]::Absolute, [ref]$url) -or
            $url.Scheme -notin $schemes -or $url.AbsolutePath -cne '/control-link' -or
            $url.UserInfo -or $url.Query -or $url.Fragment -or
            $env:CONTROL_BRIDGE_TOKEN -cnotmatch '^[A-Za-z0-9_-]{32,256}$' -or
            $env:CONTROL_LOCAL_TOKEN -cnotmatch '^[A-Za-z0-9_-]{32,256}$' -or
            $env:CONTROL_BRIDGE_TOKEN -ceq $env:CONTROL_LOCAL_TOKEN) {
            throw 'Supply a provisioned /control-link endpoint and distinct Bridge and loopback control tokens.'
        }
    }
    if ($IngestEndpoint) {
        if (!$IngestEndpoint.IsAbsoluteUri -or $IngestEndpoint.Scheme -notin @('ws', 'wss') -or
            $IngestEndpoint.AbsolutePath -cne '/ingest' -or $IngestEndpoint.UserInfo -or
            $IngestEndpoint.Query -or $IngestEndpoint.Fragment) {
            throw 'Use the approved ws/wss /ingest endpoint without a query.'
        }
        $secret = Read-Host 'School INGEST_KEY' -AsSecureString
        try {
            $key = [Net.NetworkCredential]::new('', $secret).Password
            if (!$key) { throw 'An ingest key is required.' }
            $env:REMOTE_URL = $IngestEndpoint.AbsoluteUri + '?key=' + [uri]::EscapeDataString($key)
        } finally { $key = $null; $secret.Dispose() }
    } elseif (!$env:REMOTE_URL) {
        throw 'Supply REMOTE_URL securely or pass the approved -IngestEndpoint to enter its key.'
    }

    $ingest = $null
    if (![uri]::TryCreate($env:REMOTE_URL, [UriKind]::Absolute, [ref]$ingest) -or
        $ingest.Scheme -notin @('ws','wss') -or !$ingest.Host -or
        $ingest.AbsolutePath -cne '/ingest' -or $ingest.UserInfo -or $ingest.Fragment) {
        throw 'REMOTE_URL must point to the approved ws/wss /ingest endpoint.'
    }
    $env:LOCAL_URL = "ws://127.0.0.1:$WsPort/radar"
    $env:CONTROL_LOCAL_URL = "ws://127.0.0.1:$WsPort/control-local"
    $env:CONTROL_ENABLED = if ($RemoteControl) { '1' } else { '0' }
    if ($RemoteControl) { Write-Host 'School ingest and authenticated control link. Ctrl+C closes Bridge.' }
    else { Write-Host 'School ingest only. Ctrl+C closes Bridge.' }
    # Invoke Node directly so the existing SIGINT handler sees console Ctrl+C.
    & $node.Source $scriptPath
    exit $LASTEXITCODE
} finally {
    foreach ($name in $previous.Keys) {
        [Environment]::SetEnvironmentVariable($name, $previous[$name], 'Process')
    }
}