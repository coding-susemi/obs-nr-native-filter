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

$hasFilesDir = Test-Path -LiteralPath (Join-Path $root 'files') -PathType Container
$filesRoot = if ($hasFilesDir) {
    Join-Path $root 'files'
} else {
    $root
}
$expectedShaders = @{}
foreach ($rel in $manifest.requiredPayload) {
    $target = Join-Path $filesRoot $rel
    if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
        throw "Missing required payload artifact: $target"
    }
    if ($rel -match '\.(dxil|cso)$') {
        $expectedShaders[$rel.ToLowerInvariant()] = $true
    }
}

Get-ChildItem -LiteralPath $filesRoot -Recurse -File -Force | ForEach-Object {
    if ($_.Extension -in @('.dxil', '.cso')) {
        $rel = $_.FullName.Substring($filesRoot.Length + 1).ToLowerInvariant()
        if (-not $expectedShaders.ContainsKey($rel)) {
            throw "Unregistered shader artifact in candidate root: $($_.FullName)"
        }
    }
}

$noticeCount = 0
if ($hasFilesDir -and $manifest.PSObject.Properties['requiredNotices']) {
    foreach ($rel in $manifest.requiredNotices) {
        $target = Join-Path $root $rel
        if (-not (Test-Path -LiteralPath $target -PathType Leaf)) {
            throw "Missing required notice artifact: $target"
        }
        $noticeCount++
    }
}

[pscustomobject]@{
    schemaVersion = $manifest.schemaVersion
    version       = $manifest.version
    payloadCount  = @($manifest.requiredPayload).Count
    noticeCount   = $noticeCount
    mismatchCount = 0
    status        = 'PASS'
} | ConvertTo-Json -Compress
