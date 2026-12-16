# SPDX-License-Identifier: GPL-3.0-only
# Stages the RIFE TensorRT integration inputs into <BuildDir>/<Configuration>/rife/.
# File preparation only: copies the pinned engine manifest, the two FP16 engines
# and the TensorRT 10.8 nvinfer_10.dll; never downloads, builds or runs anything.
[CmdletBinding()]
param(
    [string]$BuildDir = '',
    [string]$Configuration = 'Release',
    [string]$RifeSourceDir = 'C:\Users\USER\orca\projects\obs-nr-v039-recovery\build-v039\rife',
    [string]$TrTSourceDir = 'C:\Users\USER\AppData\Local\Temp\ulw-run-isIV4V\sdk\trt108\bin'
)
$ErrorActionPreference = 'Stop'

if (-not $BuildDir) {
    $repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
    $BuildDir = Join-Path $repo 'build-port'
}
$dest = Join-Path (Join-Path $BuildDir $Configuration) 'rife'
New-Item -ItemType Directory -Force -Path $dest | Out-Null
$dest = (Resolve-Path -LiteralPath $dest).Path

$inputs = @(
    @{ Name = 'rife-engines.json'; Source = Join-Path $RifeSourceDir 'rife-engines.json' },
    @{ Name = 'rife426_1080p_full_fp16.engine'; Source = Join-Path $RifeSourceDir 'rife426_1080p_full_fp16.engine' },
    @{ Name = 'rife426_1080p_half_fp16.engine'; Source = Join-Path $RifeSourceDir 'rife426_1080p_half_fp16.engine' },
    @{ Name = 'nvinfer_10.dll'; Source = Join-Path $TrTSourceDir 'nvinfer_10.dll' }
)

foreach ($item in $inputs) {
    if (-not (Test-Path -LiteralPath $item.Source -PathType Leaf)) {
        throw "Missing RIFE staging source: $($item.Source)"
    }
    $dst = Join-Path $dest $item.Name
    Copy-Item -LiteralPath $item.Source -Destination $dst -Force
    $srcHash = (Get-FileHash -LiteralPath $item.Source -Algorithm SHA256).Hash.ToLowerInvariant()
    $dstHash = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($srcHash -cne $dstHash) { throw "RIFE staging hash mismatch: $dst" }
    Write-Host ('staged {0} {1} sha256={2}' -f $item.Name, (Get-Item -LiteralPath $dst).Length, $dstHash)
}
Write-Host "RIFE_STAGE_OK $dest count=$($inputs.Count)"
