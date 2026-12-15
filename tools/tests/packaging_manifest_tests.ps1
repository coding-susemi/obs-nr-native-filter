# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param(
    [string]$RepoRoot = ''
)
$ErrorActionPreference = 'Stop'
if (-not $RepoRoot) {
    $RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
}

$manifestFile = Join-Path $RepoRoot 'packaging\obs-nr-filter\manifest.json'
$manifest = Get-Content -LiteralPath $manifestFile -Raw | ConvertFrom-Json
$buildspec = Get-Content -LiteralPath (Join-Path $RepoRoot 'buildspec.json') -Raw | ConvertFrom-Json
$cmakeText = Get-Content -LiteralPath (Join-Path $RepoRoot 'CMakeLists.txt') -Raw
$makeRelText = Get-Content -LiteralPath (Join-Path $RepoRoot 'packaging\windows\make-release.ps1') -Raw
$installText = Get-Content -LiteralPath (Join-Path $RepoRoot 'packaging\windows\install.ps1') -Raw

if ($manifest.version -cne '0.3.8') { throw "manifest.json version mismatch: $($manifest.version)" }
if ($buildspec.version -cne $manifest.version) { throw "buildspec.json version mismatch: $($buildspec.version)" }
if ($cmakeText -notmatch 'project\(obs-nr-filter VERSION ([0-9.]+)') { throw 'CMakeLists.txt version missing' }
if ($Matches[1] -cne $manifest.version) { throw "CMakeLists.txt version mismatch: $($Matches[1])" }
if ($makeRelText -notmatch "\`$Version\s*=\s*'([^']+)'" -or $Matches[1] -cne $manifest.version) {
    throw 'make-release.ps1 default version mismatch'
}
if ($installText -notmatch "\`$Version\s*=\s*'([^']+)'" -or $Matches[1] -cne $manifest.version) {
    throw 'install.ps1 version mismatch'
}
if (@($manifest.requiredPayload).Count -ne 12) {
    throw "Expected 12 requiredPayload entries, got $(@($manifest.requiredPayload).Count)"
}

$invScript = Join-Path $RepoRoot 'packaging\windows\Test-CandidateInventory.ps1'
$tmp = Join-Path $env:TEMP ('pkg-manifest-test-' + [guid]::NewGuid().ToString('N'))
try {
    $stage = Join-Path $tmp 'stage'
    foreach ($rel in $manifest.requiredPayload) {
        $dst = Join-Path (Join-Path $stage 'files') $rel
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        [IO.File]::WriteAllText($dst, "fixture-$rel")
    }
    $okJson = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $invScript -CandidateRoot $stage -ManifestPath $manifestFile | Out-String
    if ($LASTEXITCODE -ne 0) { throw "Inventory check failed cleanly staged root: $okJson" }

    # Negative: forbidden DLL rejected
    $badDll = Join-Path $stage 'files\bin\64bit\libxess_fg.dll'
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $badDll) | Out-Null
    [IO.File]::WriteAllText($badDll, 'forbidden')
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $badOut = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $invScript -CandidateRoot $stage -ManifestPath $manifestFile 2>&1 | Out-String
    $badCode = $LASTEXITCODE
    $ErrorActionPreference = $prevPref
    if ($badCode -eq 0) { throw "Inventory check failed to reject forbidden DLL: $badOut" }
} finally {
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
}

Write-Host "PASS packaging_manifest version=$($manifest.version) payload=12 forbidden_check=1"
