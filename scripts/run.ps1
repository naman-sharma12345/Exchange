<#
.SYNOPSIS
  Starts a KernelX exchange under kx-supervisor.

.DESCRIPTION
  -Mode demo    the default manifest: two engines (primary + hot standby), candles, gateway on
                :8080, six trading agents.
  -Mode live    demo + a live Binance/Coinbase feed for BTCUSDT and ETHUSDT (deploy/live.kxm).
  -Mode replay  a separate "replay" instance on :8081 with an external clock: a recorded Binance
                day re-traded at 30x plus a synthetic Nasdaq ITCH session (deploy/replay.kxm).
                Generates the instance config and the ITCH file first; fetches the Binance sample
                (a few MB) if it is missing.

  Stop with Ctrl+C (the supervisor stops agents, then the standby, then the primary), or from
  another window:  build\release\bin\kxctl.exe stop-pid <supervisor pid>

.EXAMPLE
  ./scripts/run.ps1                 # demo, open http://127.0.0.1:8080
  ./scripts/run.ps1 -Mode replay    # open http://127.0.0.1:8081
#>
param(
    [ValidateSet('demo', 'live', 'replay')]
    [string]$Mode = 'demo',
    [string]$Preset = '',
    [switch]$Fresh
)

$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..')
Set-Location $root

if (-not $Preset) {
    $Preset = if (Test-Path 'build\release\bin\kx-supervisor.exe') { 'release' } else { 'debug' }
}
$bin = Join-Path $root "build\$Preset\bin"
if (-not (Test-Path (Join-Path $bin 'kx-supervisor.exe'))) {
    Write-Host "Building ($Preset)..."
    cmake --preset $Preset | Out-Null
    cmake --build --preset $Preset
    if ($LASTEXITCODE -ne 0) { throw 'build failed' }
}
if (-not (Test-Path 'web\dist\index.html')) {
    Write-Host 'Note: web\dist is missing - the gateway serves a placeholder page. Build it with: cd web; npm ci; npm run build'
}

$data = if ($Mode -eq 'replay') { 'data\replay' } else { 'data\main' }
if ($Fresh -and (Test-Path $data)) {
    Write-Host "Removing $data (fresh start)"
    Remove-Item -Recurse -Force $data
}

switch ($Mode) {
    'demo' {
        $instance = 'main'
        $manifest = @()
        $port = 8080
    }
    'live' {
        $instance = 'main'
        $manifest = @('--manifest', 'deploy\live.kxm')
        $port = 8080
    }
    'replay' {
        $instance = 'replay'
        $manifest = @('--manifest', 'deploy\replay.kxm')
        $port = 8081
        $csv = 'data\external\binance\BTCUSDT\1s\BTCUSDT-1s-2026-12-03.csv'
        if (-not (Test-Path $csv)) {
            & (Join-Path $PSScriptRoot 'fetch-binance.ps1') -Date 2026-12-03
        }
        New-Item -ItemType Directory -Force 'data\replay' | Out-Null
        & (Join-Path $bin 'kx-replay.exe') config --out data\replay\replay.cfg
        if (-not (Test-Path 'data\external\itch\synthetic.itch')) {
            & (Join-Path $bin 'kx-replay.exe') itch-synth --out data\external\itch\synthetic.itch --messages 400000
        }
    }
}

Write-Host "KernelX $Mode -> http://127.0.0.1:$port   (Ctrl+C to stop)"
& (Join-Path $bin 'kx-supervisor.exe') @manifest --bin $bin
