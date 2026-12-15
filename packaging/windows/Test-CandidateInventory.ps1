# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$CandidateRoot,
    [string]$ManifestPath = ''
)
$ErrorActionPreference = 'Stop'
if (-not $ManifestPath) {
    $ManifestPath = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'packaging\obs-nr-filter\manifest.json'
}
$manifest = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
$root = (Resolve-Path -LiteralPath $CandidateRoot).Path
$forbidden = @($manifest.forbiddenBundledDlls | ForEach-Object { $_.ToLowerInvariant() })

Get-ChildItem -LiteralPath $root -Recurse -File -Force | ForEach-Object {
    $leaf = $_.Name.ToLowerInvariant()
    if ($forbidden -contains $leaf) {
        throw "Forbidden bundled DLL in candidate root: $($_.FullName)"
    }
}

$filesRoot = if (Test-Path -LiteralPath (Join-Path $root 'files') -PathType Container) {
    Join-Path $root 'files'
} else {
    $root
}
foreach ($rel in $manifest.requiredPayload) {
    $target = Join-Path $filesRoot $rel
    if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
        throw "Missing required payload artifact: $target"
    }
}

[pscustomobject]@{
    schemaVersion = $manifest.schemaVersion
    version       = $manifest.version
    payloadCount  = @($manifest.requiredPayload).Count
    status        = 'PASS'
} | ConvertTo-Json -Compress
