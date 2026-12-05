<#
.SYNOPSIS
  Downloads small public Binance spot kline archives (data.binance.vision) for KernelX replays.

.DESCRIPTION
  Only kline (candle) archives are fetched: 1-second klines for one day of BTCUSDT are ~3 MB,
  1-minute klines ~70 KB. Trade-level archives (aggTrades, 60+ MB per day) are deliberately not
  used. Each archive is verified against Binance's published SHA-256 checksum before it is
  unpacked into its own directory.

.EXAMPLE
  ./scripts/fetch-binance.ps1                      # BTCUSDT 1s + BTCUSDT/ETHUSDT 1m, two days ago
  ./scripts/fetch-binance.ps1 -Date 2026-12-03 -Symbols BTCUSDT -Intervals 1m
#>
param(
    [string]$Date = (Get-Date).ToUniversalTime().AddDays(-2).ToString('yyyy-MM-dd'),
    [string[]]$Symbols = @('BTCUSDT', 'ETHUSDT'),
    [string[]]$Intervals = @('1m'),
    [string[]]$SecondSymbols = @('BTCUSDT'),   # which symbols also get 1s klines
    [string]$Out = (Join-Path $PSScriptRoot '..\data\external\binance'),
    [int]$MaxMegabytes = 8
)

$ErrorActionPreference = 'Stop'
$base = 'https://data.binance.vision/data/spot/daily/klines'

function Get-Archive([string]$symbol, [string]$interval) {
    $name = "$symbol-$interval-$Date"
    $dir = Join-Path $Out "$symbol\$interval"
    $csv = Join-Path $dir "$name.csv"
    if (Test-Path $csv) {
        Write-Host "have $csv"
        return
    }
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $url = "$base/$symbol/$interval/$name.zip"
    $head = Invoke-WebRequest -Uri $url -Method Head -UseBasicParsing
    $bytes = [int64]$head.Headers['Content-Length']
    if ($bytes -gt $MaxMegabytes * 1MB) {
        throw "$url is $([math]::Round($bytes / 1MB, 1)) MB (limit $MaxMegabytes MB); pass -MaxMegabytes to allow it"
    }
    $zip = Join-Path $dir "$name.zip"
    Write-Host ("fetch {0} ({1:N0} KB)" -f $url, ($bytes / 1KB))
    Invoke-WebRequest -Uri $url -OutFile $zip -UseBasicParsing
    $sum = (Invoke-WebRequest -Uri "$url.CHECKSUM" -UseBasicParsing).Content
    if ($sum -is [byte[]]) { $sum = [System.Text.Encoding]::ASCII.GetString($sum) }
    $want = ($sum -split '\s+')[0].ToLowerInvariant()
    $got = (Get-FileHash -Algorithm SHA256 $zip).Hash.ToLowerInvariant()
    if ($want -ne $got) {
        Remove-Item $zip
        throw "checksum mismatch for $name.zip"
    }
    Expand-Archive -Path $zip -DestinationPath $dir -Force
    Remove-Item $zip
    Write-Host "  ok, sha256 verified -> $csv"
}

foreach ($s in $Symbols) {
    foreach ($i in $Intervals) { Get-Archive $s $i }
}
foreach ($s in $SecondSymbols) { Get-Archive $s '1s' }
Write-Host "done: $Out"
