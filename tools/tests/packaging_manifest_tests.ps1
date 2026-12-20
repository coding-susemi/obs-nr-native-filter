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

if ($manifest.version -cne '0.4.0') { throw "manifest.json version mismatch: $($manifest.version)" }
if ($buildspec.version -cne $manifest.version) { throw "buildspec.json version mismatch: $($buildspec.version)" }
if ($cmakeText -notmatch 'project\(obs-nr-filter VERSION ([0-9.]+)') { throw 'CMakeLists.txt version missing' }
if ($Matches[1] -cne $manifest.version) { throw "CMakeLists.txt version mismatch: $($Matches[1])" }
if ($makeRelText -notmatch "\`$Version\s*=\s*'([^']+)'" -or $Matches[1] -cne $manifest.version) {
    throw 'make-release.ps1 default version mismatch'
}
if ($installText -notmatch "\`$Version\s*=\s*'([^']+)'" -or $Matches[1] -cne $manifest.version) {
    throw 'install.ps1 version mismatch'
}
if (@($manifest.requiredPayload).Count -ne 32) {
    throw "Expected 32 requiredPayload entries, got $(@($manifest.requiredPayload).Count)"
}
if (@($manifest.requiredNotices).Count -ne 16) {
    throw "Expected 16 requiredNotices entries, got $(@($manifest.requiredNotices).Count)"
}

# Verify install.ps1 Get-PackagePaths matches manifest.json requiredPayload 1:1.
$tokens = $null; $parseErrors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile((Join-Path $RepoRoot 'packaging\windows\install.ps1'), [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw $parseErrors[0] }
$pkgFn = $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Get-PackagePaths' }, $true) | Select-Object -First 1
if (-not $pkgFn) { throw 'Get-PackagePaths missing from install.ps1' }
. ([scriptblock]::Create($pkgFn.Extent.Text))
$installPaths = @(Get-PackagePaths | Sort-Object)
$manifestPaths = @($manifest.requiredPayload | Sort-Object)
if (($installPaths -join "`n") -cne ($manifestPaths -join "`n")) {
    throw "install.ps1 Get-PackagePaths does not match manifest.json requiredPayload"
}

foreach ($noticeRel in $manifest.requiredNotices) {
    $leaf = Split-Path -Leaf $noticeRel
    $repoNotice = Join-Path $RepoRoot "provenance\source-notices\$leaf"
    if (-not (Test-Path -LiteralPath $repoNotice -PathType Leaf)) {
        throw "Missing notice in provenance/source-notices: $repoNotice"
    }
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
    foreach ($noticeRel in $manifest.requiredNotices) {
        $dst = Join-Path $stage $noticeRel
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        [IO.File]::WriteAllText($dst, "fixture-$noticeRel")
    }
    $okJson = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $invScript -CandidateRoot $stage -ManifestPath $manifestFile | Out-String
    if ($LASTEXITCODE -ne 0) { throw "Inventory check failed cleanly staged root: $okJson" }
    $okObj = $okJson | ConvertFrom-Json
    if ($okObj.status -cne 'PASS' -or $okObj.mismatchCount -ne 0 -or $okObj.payloadCount -ne 32 -or $okObj.noticeCount -ne 16) {
        throw "Unexpected inventory summary: $okJson"
    }

    # Negative: every forbidden DLL class must be rejected
    $forbiddenProbes = @(
        'files\bin\64bit\libxess_fg.dll',
        'files\bin\64bit\libxell.dll',
        'files\bin\64bit\vfg-dml\DirectML.dll',
        'files\bin\64bit\vfg-dml\onnxruntime.dll',
        'files\bin\64bit\vfg-dml\onnxruntime_providers_shared.dll',
        'files\bin\64bit\vfg-dml\nvVFXVideoFrameGeneration.dll',
        'files\bin\64bit\vsr\nvngx_vsr.dll',
        'files\bin\64bit\nvngx_dlssg.dll',
        'files\bin\64bit\nvinfer_10.dll',
        'files\bin\64bit\cudart64_12.dll'
    )
    $prevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        foreach ($probeRel in $forbiddenProbes) {
            $badDll = Join-Path $stage $probeRel
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $badDll) | Out-Null
            [IO.File]::WriteAllText($badDll, 'forbidden')
            $badOut = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $invScript -CandidateRoot $stage -ManifestPath $manifestFile 2>&1 | Out-String
            $badCode = $LASTEXITCODE
            Remove-Item -LiteralPath $badDll -Force
            if ($badCode -eq 0) { throw "Inventory check failed to reject forbidden DLL ($probeRel): $badOut" }
        }

        # Negative: unregistered shader rejected
        $badShader = Join-Path $stage 'files\bin\64bit\UnregisteredShader.dxil'
        [IO.File]::WriteAllText($badShader, 'unregistered')
        $shaderOut = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $invScript -CandidateRoot $stage -ManifestPath $manifestFile 2>&1 | Out-String
        $shaderCode = $LASTEXITCODE
        Remove-Item -LiteralPath $badShader -Force
        if ($shaderCode -eq 0) { throw "Inventory check failed to reject unregistered shader: $shaderOut" }
    } finally {
        $ErrorActionPreference = $prevPref
    }
} finally {
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
}

Write-Host "PASS packaging_manifest version=$($manifest.version) payload=32 notices=16 forbidden_checks=$($forbiddenProbes.Count) unregistered_shader_check=1"
