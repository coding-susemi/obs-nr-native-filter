$ErrorActionPreference = 'Stop'
$installer = Join-Path $PSScriptRoot '..\..\packaging\windows\install.ps1'
$tokens = $null; $errors = $null
$ast = [Management.Automation.Language.Parser]::ParseFile((Resolve-Path $installer), [ref]$tokens, [ref]$errors)
if ($errors.Count) { throw $errors[0] }
foreach ($f in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $true)) {
    . ([scriptblock]::Create($f.Extent.Text))
}
function Say { }
function Assert-Equal($actual, $expected, $message) {
    if ($actual -cne $expected) { throw "$message : expected '$expected', got '$actual'" }
}
$root = Join-Path $env:TEMP ('nr-installer-test-' + [guid]::NewGuid().ToString('N'))
$script:StateDir = Join-Path $root 'state'
$script:Payload = Join-Path $root 'payload'
$script:Version = 'test'
$script:RuntimeRel = 'bin\64bit\nvngx_dlssnr.dll'
$script:SrRel = 'bin\64bit\dlss\nvngx_dlss.dll'
$script:VfgDirRel = 'bin\64bit\nvidia-vfg'
$script:VfgDlls = @('one.dll', 'two.dll')
$dir = Join-Path $root 'obs'
$rel = 'obs-plugins\64bit\obs-nr-filter.dll'
function Put($path, $value) { New-Item -ItemType Directory -Force (Split-Path -Parent $path) | Out-Null; [IO.File]::WriteAllText($path, $value) }
function Assert-Rejected([scriptblock]$Action, [string]$Reason) {
    try { & $Action } catch {
        Assert-Equal $_.Exception.Message $Reason 'unexpected rejection reason'
        return
    }
    throw "expected rejection: $Reason"
}
function Test-LegacyPushFlowReceipt {
    $obs = Join-Path $root 'legacy-pushflow-obs'
    $StateDir = Join-Path $root 'legacy-pushflow-state'
    $Payload = Join-Path $root 'legacy-pushflow-payload'
    Put (Join-Path $obs 'bin\64bit\obs64.exe') 'mock-obs'
    $manifest = [ordered]@{}
    Put (Join-Path $Payload $rel) 'plugin-bytes'
    $manifest[$rel] = Get-Sha (Join-Path $Payload $rel)
    $legacy = 'bin\64bit\pushflow\onnxruntime.dll'
    Put (Join-Path $obs $legacy) 'legacy-pushflow'
    $state = [pscustomobject]@{ obsDir = $obs; ownedFiles = @(
        [pscustomobject]@{ relative = $legacy; hash = Get-Sha (Join-Path $obs $legacy); backup = '' }
    ) }
    New-Item -ItemType Directory -Force -Path $StateDir | Out-Null
    Put (Join-Path $StateDir 'install-state.json') ($state | ConvertTo-Json -Depth 5)

    Install-Files $obs '' '' '' $manifest
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs $legacy))) 'legacy-pushflow' 'upgrade must leave legacy PushFlow bytes untouched'
    Assert-Equal @((Read-State).ownedFiles | Where-Object { $_.relative -like 'bin\64bit\pushflow\*' }).Count 0 'upgrade must drop legacy PushFlow ownership'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs $rel))) 'plugin-bytes' 'upgrade must install the retained payload'

    Remove-Files $obs $manifest (Read-State)
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs $legacy))) 'legacy-pushflow' 'uninstall must leave legacy PushFlow bytes untouched'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $StateDir 'install-state.json')) $false 'uninstall must clear the migrated receipt'
    Write-Host 'PASS legacy PushFlow receipt entries ignored without deleting files'
}

function Test-NrRuntimeAdmission {
    $sha3108 = 'e67dee209320cdafe0e93e45675d7aa34323a53acc57a72b2e40a181581c989a'
    $sha3109 = 'cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed'
    $shaThird = '1111111111111111111111111111111111111111111111111111111111111111'
    $allowed = Get-AllowedRuntimeShas
    Assert-Equal $allowed.Count 2 'allowed runtime table must pin both 310.8 and 310.9'
    Assert-Equal $allowed[$sha3108] '310.8.0.0' '310.8 label'
    Assert-Equal $allowed[$sha3109] '310.9.16.0 (Model B)' '310.9 label'
    Assert-Equal $allowed.ContainsKey($shaThird) $false 'third hash must not be allowed'

    $nrRoot = Join-Path $root 'nr-admission'
    $obs = Join-Path $nrRoot 'obs'
    $StateDir = Join-Path $nrRoot 'state'
    $Payload = Join-Path $nrRoot 'payload'
    $sources = Join-Path $nrRoot 'sources'
    $rt3108 = Join-Path $sources 'nr-310.8.dll'
    $rt3109 = Join-Path $sources 'nr-310.9.dll'
    $rtThird = Join-Path $sources 'nr-third.dll'
    $rt221 = Join-Path $nrRoot 'localappdata\Programs\Veyra (NVIDIA)\versions\2.2.1\runtime\experimental\nr-ampere\nvngx_dlssnr.dll'
    $rt210 = Join-Path $nrRoot 'localappdata\Programs\Veyra (NVIDIA)\versions\2.10.0\runtime\experimental\nr-ampere\nvngx_dlssnr.dll'
    $rt211Bad = Join-Path $nrRoot 'localappdata\Programs\Veyra (NVIDIA)\versions\2.11.0\runtime\experimental\nr-ampere\nvngx_dlssnr.dll'

    Put (Join-Path $obs 'bin\64bit\obs64.exe') 'mock-obs'
    Put (Join-Path $Payload $rel) 'plugin-bytes'
    $manifest = [ordered]@{}
    $manifest[$rel] = (Get-Sha (Join-Path $Payload $rel))
    Put $rt3108 'fixture-310.8.0.0'
    Put $rt3109 'fixture-310.9.16.0'
    Put $rtThird 'fixture-third-build'
    Put $rt221 'veyra-2.2.1'
    Put $rt210 'veyra-2.10.0'
    Put $rt211Bad 'veyra-2.11.0-bad'

    $realSha = ${function:Get-Sha}
    $hashOverrides = @{
        $rt3108   = $sha3108
        $rt3109   = $sha3109
        $rtThird  = $shaThird
        $rt221    = $sha3109
        $rt210    = $sha3109
        $rt211Bad = $shaThird
    }
    function Get-Sha([string]$Path) {
        $full = Get-FullPath $Path
        if ($hashOverrides.ContainsKey($full)) { return $hashOverrides[$full] }
        $bytes = [IO.File]::ReadAllText($full)
        switch ($bytes) {
            'fixture-310.8.0.0'  { return $sha3108 }
            'fixture-310.9.16.0' { return $sha3109 }
            'veyra-2.10.0'       { return $sha3109 }
            'fixture-third-build'{ return $shaThird }
            default { return (& $realSha $Path) }
        }
    }

    $obsRt = Join-Path $obs $RuntimeRel
    $Runtime = ''; $Yes = $true; $RuntimeDecided = $false

    $prevLocalApp = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = Join-Path $nrRoot 'localappdata'
        $pickedLocal = Find-LocalVeyraNrRuntime
        Assert-Equal (Get-FullPath $pickedLocal) (Get-FullPath $rt210) 'numeric version sort must pick 2.10.0 over 2.2.1 and skip unverified 2.11.0'
        Assert-Equal (Get-FullPath (Resolve-Runtime $obs)) (Get-FullPath $rt210) 'Resolve-Runtime must reuse verified local Veyra 310.9 when OBS lacks nvngx_dlssnr.dll'
        Write-Host 'PASS NR local Veyra runtime numeric version sort (2.10.0 > 2.2.1) and SHA-256 verification'
    } finally {
        $env:LOCALAPPDATA = $prevLocalApp
    }

    foreach ($case in @(
        @{ label = '310.8.0.0'; src = $rt3108; sha = $sha3108; expectedText = 'fixture-310.8.0.0' },
        @{ label = '310.9.16.0'; src = $rt3109; sha = $sha3109; expectedText = 'fixture-310.9.16.0' }
    )) {
        Put $obsRt 'foreign-nr-dll'
        $Runtime = $case.src
        $resolved = Resolve-Runtime $obs
        Assert-Equal (Get-FullPath $resolved) (Get-FullPath $case.src) "$($case.label) must pass Resolve-Runtime"
        Install-Files $obs $resolved '' '' $manifest
        Assert-Equal ([IO.File]::ReadAllText($obsRt)) $case.expectedText "$($case.label) bytes must be installed"
        Assert-Equal (Get-Sha $obsRt) $case.sha "$($case.label) installed hash must match pinned hash"
        $receiptRt = @((Read-State).ownedFiles | Where-Object { $_.relative -eq $RuntimeRel })[0]
        Assert-Equal $receiptRt.hash $case.sha "$($case.label) receipt must record pinned hash"
        $Runtime = ''
        Assert-Equal (Resolve-Runtime $obs) '' "$($case.label) installed in OBS must validate in-place"
        Remove-Files $obs $manifest (Read-State)
        Assert-Equal ([IO.File]::ReadAllText($obsRt)) 'foreign-nr-dll' "$($case.label) uninstall must restore original foreign NR DLL"
        Write-Host "PASS NR runtime $($case.label) accepted and uninstall rollback verified"
    }

    Put $obsRt 'foreign-nr-dll'
    $Runtime = $rtThird
    $threwThird = $false
    try { [void](Resolve-Runtime $obs) } catch { $threwThird = $_.Exception.Message -match 'rtBadHash' }
    Assert-Equal $threwThird $true 'Resolve-Runtime must reject third SHA-256'
    $threwInstallThird = $false
    try { Install-Files $obs $rtThird '' '' $manifest } catch { $threwInstallThird = $_.Exception.Message -match 'rtBadHash' }
    Assert-Equal $threwInstallThird $true 'Install-Files must reject third SHA-256'
    Assert-Equal ([IO.File]::ReadAllText($obsRt)) 'foreign-nr-dll' 'rejected third hash must leave mock OBS untouched'

    $Runtime = Join-Path $sources 'missing-truncated.dll'
    $threwMissing = $false
    try { [void](Resolve-Runtime $obs) } catch { $threwMissing = $_.Exception.Message -match 'rtNotFound' }
    Assert-Equal $threwMissing $true 'Resolve-Runtime must reject missing/invalid DLL path'
    Assert-Equal ([IO.File]::ReadAllText($obsRt)) 'foreign-nr-dll' 'invalid DLL path must leave mock OBS untouched'
    Write-Host 'PASS NR third hash and invalid path rejected with mock OBS untouched'

    $Runtime = $rt3109
    $realCopy = ${function:Copy-WithDir}
    function Copy-WithDir([string]$From, [string]$To) {
        if ($From -eq $rt3109) {
            & $realCopy $From $To
            throw 'injected failure after NR copy'
        }
        & $realCopy $From $To
    }
    Assert-Rejected { Install-Files $obs $rt3109 '' '' $manifest } 'injected failure after NR copy'
    function Copy-WithDir([string]$From, [string]$To) { & $realCopy $From $To }
    Assert-Equal ([IO.File]::ReadAllText($obsRt)) 'foreign-nr-dll' 'mid-install rollback must restore foreign NR DLL'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $obs $rel)) $false 'mid-install rollback must remove newly copied plugin'
    Assert-Equal @(Get-ChildItem -LiteralPath $StateDir -Filter 'rollback-*').Count 0 'rollback must clean staging'

    # Stale state rerun after rollback must succeed cleanly and preserve rollback target.
    Install-Files $obs $rt3109 '' '' $manifest
    Assert-Equal (Get-Sha $obsRt) $sha3109 'rerun after rollback must install 310.9'
    Remove-Files $obs $manifest (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($obsRt)) 'foreign-nr-dll' 'uninstall after post-rollback rerun must restore foreign NR DLL'
    Write-Host 'PASS NR rollback and stale-state rerun verified'
}

function Test-BundledNrRuntime {
    $sha3109 = 'cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed'
    $shaThird = '1111111111111111111111111111111111111111111111111111111111111111'
    $nrRoot = Join-Path $root 'bundled-admission'
    $obs = Join-Path $nrRoot 'obs'
    $StateDir = Join-Path $nrRoot 'state'
    $Payload = Join-Path $nrRoot 'payload'
    $localApp = Join-Path $nrRoot 'localappdata'
    $veyra = Join-Path $localApp 'Programs\Veyra (NVIDIA)\versions\2.2.1\runtime\experimental\nr-ampere\nvngx_dlssnr.dll'
    $manifestFile = Join-Path $Payload 'manifest.sha256'
    Put (Join-Path $obs 'bin\64bit\obs64.exe') 'mock-obs'
    foreach ($rel in @(Get-PackagePaths)) { Put (Join-Path $Payload $rel) "fixture-$rel" }
    Put (Join-Path $Payload $RuntimeRel) 'fixture-bundled-310.9'
    Put $veyra 'veyra-310.9'

    $realSha = ${function:Get-Sha}
    $shaOverrides = @{
        (Get-FullPath (Join-Path $Payload $RuntimeRel)) = $sha3109
        (Get-FullPath $veyra) = $sha3109
    }
    function Get-Sha([string]$Path) {
        $full = Get-FullPath $Path
        if ($shaOverrides.ContainsKey($full)) { return $shaOverrides[$full] }
        if ([IO.File]::ReadAllText($full) -eq 'fixture-bundled-310.9') { return $sha3109 }
        return (& $realSha $Path)
    }
    function Write-FixtureManifest([bool]$withRuntime, [string]$runtimeHash = 'cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed') {
        $rels = @(Get-PackagePaths)
        if ($withRuntime) { $rels += $RuntimeRel }
        $lines = foreach ($rel in $rels) { (Get-Sha (Join-Path $Payload $rel)) + '  ' + $rel }
        if ($withRuntime -and $runtimeHash -ne $sha3109) {
            $lines = @($lines | Where-Object { -not $_.EndsWith("  $RuntimeRel") })
            $lines += "$runtimeHash  $RuntimeRel"
        }
        [IO.File]::WriteAllLines($manifestFile, [string[]]$lines)
    }
    function Read-Host { throw 'bundled runtime must not prompt' }

    Assert-Equal (Test-PackagePath $RuntimeRel) $true 'bundled runtime is an allowed package path'
    Assert-Equal (Test-PackagePath 'bin\64bit\unapproved.dll') $false 'unapproved DLL is not a package path'

    Write-FixtureManifest $true
    $m = Get-Manifest
    Assert-Equal ([string]$m[$RuntimeRel]) $sha3109 'bundled runtime hash must come from the manifest'

    $prevLocalApp = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = $localApp
        $Runtime = ''; $Yes = $false; $RuntimeDecided = $false
        $resolved = Resolve-Runtime $obs $m
        Assert-Equal (Get-FullPath $resolved) (Get-FullPath (Join-Path $Payload $RuntimeRel)) 'bundled runtime must win over local Veyra with no prompt'
    } finally { $env:LOCALAPPDATA = $prevLocalApp }

    Put (Join-Path $obs $RuntimeRel) 'foreign-nr'
    Install-Files $obs $resolved '' '' $m
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs $RuntimeRel))) 'fixture-bundled-310.9' 'bundled runtime bytes must be installed'
    $receipt = @((Read-State).ownedFiles | Where-Object { $_.relative -eq $RuntimeRel })[0]
    Assert-Equal ([string]$receipt.hash) $sha3109 'receipt must record the bundled hash'
    Remove-Files $obs $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs $RuntimeRel))) 'foreign-nr' 'uninstall must restore the foreign NR runtime'
    Write-Host 'PASS bundled runtime selected, installed, and restored on uninstall'

    Write-FixtureManifest $true $shaThird
    $failure = $null
    try { [void](Get-Manifest) } catch { $failure = $_.Exception.Message }
    if ($failure -notmatch 'payloadBad') { throw "third bundled hash must be rejected as payloadBad, got '$failure'" }
    Write-FixtureManifest $false
    $m2 = Get-Manifest
    Assert-Equal $m2.Contains($RuntimeRel) $false 'lightweight manifest must not contain the runtime'
    $obsZero = Join-Path $nrRoot 'obs-zero'
    Put (Join-Path $obsZero 'bin\64bit\obs64.exe') 'mock-obs'
    $emptyLocal = Join-Path $nrRoot 'empty-localappdata'
    New-Item -ItemType Directory -Force -Path $emptyLocal | Out-Null
    $prevLocalApp = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = $emptyLocal
        $Runtime = ''; $Yes = $true; $RuntimeDecided = $false
        Assert-Equal (Resolve-Runtime $obsZero $m2) '' 'lightweight package without a local runtime must skip it'
    } finally { $env:LOCALAPPDATA = $prevLocalApp }
    Write-Host 'PASS bundled third hash rejected and zero-runtime fallback retained'
}

function Test-XeFgRuntime {
    $xroot = Join-Path $root 'xefg-runtime'
    $obs = Join-Path $xroot 'obs'
    $StateDir = Join-Path $xroot 'state'
    $Payload = Join-Path $xroot 'payload'
    $stage = Join-Path $xroot 'stage'
    New-Item -ItemType Directory -Force -Path $Payload, $stage | Out-Null
    Put (Join-Path $obs 'bin\64bit\obs64.exe') 'mock-obs'
    $manifest = [ordered]@{}
    Put (Join-Path $Payload $rel) 'fixture-plugin'
    $manifest[$rel] = Get-Sha (Join-Path $Payload $rel)

    $shaSdk = '88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990'
    $shaFg = 'ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27'
    $shaXell = 'd2030dcd694fda8f2ec7e044b13e6db8f0b56d4ba9113a5efad334e3f3ded8c7'
    $fixture = Join-Path $xroot 'XeSS_SDK_3.0.2.zip'
    function New-XeFgZip([string]$File) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $archive = [IO.Compression.ZipFile]::Open($File, 'Create')
        try {
            foreach ($member in @('bin/libxess_fg.dll', 'bin/libxell.dll', 'LICENSE.txt')) {
                $writer = [IO.StreamWriter]::new($archive.CreateEntry($member).Open())
                try { $writer.Write("fixture $member") } finally { $writer.Dispose() }
            }
        } finally { $archive.Dispose() }
    }
    New-XeFgZip $fixture
    $realSha = ${function:Get-Sha}
    $script:xeFgBadFg = $false
    function Get-Sha([string]$Path) {
        $full = Get-FullPath $Path
        $leaf = [IO.Path]::GetFileName($full)
        if ($full -eq (Get-FullPath $fixture) -or $leaf -eq 'XeSS_SDK_3.0.2.zip') { return $shaSdk }
        if ($script:xeFgBadFg -and $leaf -eq 'libxess_fg.dll') { return ('0' * 64) }
        $text = ''
        try { $text = [IO.File]::ReadAllText($full) } catch { return (& $realSha $Path) }
        switch -CaseSensitive ($text) {
            'fixture bin/libxess_fg.dll' { return $shaFg }
            'fixture bin/libxell.dll' { return $shaXell }
            'provided-fg' { return $shaFg }
            'provided-xell' { return $shaXell }
            default { return (& $realSha $Path) }
        }
    }
    function Test-IntelSigned([string]$Path) { return $true }
    function Get-HttpFile([string]$Url, [string]$Dest) {
        Assert-Equal $Url 'https://github.com/intel/xess/releases/download/v3.0.2/XeSS_SDK_3.0.2.zip' 'XeSS download URL must stay pinned'
        Copy-WithDir $fixture $Dest
    }

    Assert-Equal (Get-XeFgPaths).Count 3 'receipt allowlist must cover the two DLLs and the license'
    foreach ($allowed in Get-XeFgPaths) { Assert-ReceiptFile $allowed '' }
    Assert-Rejected { Assert-ReceiptFile 'bin\64bit\xess-fg\MFGUnlocker.dll' '' } 'Invalid installer receipt path'
    Assert-Rejected { Assert-ReceiptFile 'bin\64bit\xess-fg\libxess_fg.dll' (Join-Path $xroot 'outside.dll') } 'Invalid installer backup path'

    $InstallXeFg = $true; $XeSsRuntimeDir = ''; $XeSsSdkZip = ''; $Yes = $true; $SkipOptional = $false; $RuntimeDecided = $false
    $source = Resolve-XeFgRuntime $obs $stage
    Assert-Equal (Test-Path -LiteralPath (Join-Path $source 'libxess_fg.dll')) $true 'extracted XeFG DLL'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $source 'libxell.dll')) $true 'extracted XeLL DLL'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $source 'LICENSE.txt')) $true 'extracted SDK license'

    $foreignFg = Join-Path $obs 'bin\64bit\xess-fg\libxess_fg.dll'
    Put $foreignFg 'foreign-fg'
    Install-Files $obs '' '' '' $manifest -XeFgSourceDir $source
    Assert-Equal (Get-Sha (Join-Path $obs 'bin\64bit\xess-fg\libxess_fg.dll')) $shaFg 'XeFG DLL installed with pinned hash'
    Assert-Equal (Get-Sha (Join-Path $obs 'bin\64bit\xess-fg\libxell.dll')) $shaXell 'XeLL DLL installed with pinned hash'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $obs 'bin\64bit\xess-fg\LICENSE.txt'))) 'fixture LICENSE.txt' 'SDK license installed unmodified'
    $receipt = @((Read-State).ownedFiles | Where-Object { $_.relative -like 'bin\64bit\xess-fg\*' })
    Assert-Equal $receipt.Count 3 'XeSS receipt owns exactly the two DLLs and the license'
    Remove-Files $obs $manifest (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($foreignFg)) 'foreign-fg' 'uninstall must restore the pre-existing XeSS DLL'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $obs 'bin\64bit\xess-fg\libxell.dll')) $false 'uninstall must remove the owned XeLL DLL'
    Write-Host 'PASS XeSS SDK fixture download, verified install, receipt, and uninstall restore'

    $clean = Join-Path $xroot 'clean-obs'
    Put (Join-Path $clean 'bin\64bit\obs64.exe') 'mock-obs'
    Install-Files $clean '' '' '' $manifest -XeFgSourceDir $source
    Remove-Files $clean $manifest (Read-State)
    Assert-Equal (Test-Path -LiteralPath (Join-Path $clean 'bin\64bit\xess-fg')) $false 'clean uninstall must remove the empty xess-fg directory'
    Write-Host 'PASS XeSS clean install and directory removal'

    $provided = Join-Path $xroot 'provided-xess'
    Put (Join-Path $provided 'libxess_fg.dll') 'provided-fg'
    Put (Join-Path $provided 'libxell.dll') 'provided-xell'
    Put (Join-Path $provided 'LICENSE.txt') 'provided license'
    $InstallXeFg = $false; $XeSsRuntimeDir = $provided
    $resolved = Resolve-XeFgRuntime $obs $stage
    Assert-Equal (Get-FullPath $resolved) (Get-FullPath $provided) 'XeSsRuntimeDir must be reused without a download'
    $XeSsRuntimeDir = ''
    Write-Host 'PASS XeSsRuntimeDir staging path'

    $InstallXeFg = $false; $XeSsRuntimeDir = ''; $XeSsSdkZip = ''; $Yes = $false; $SkipOptional = $false; $RuntimeDecided = $false
    function Read-Host { return 'n' }
    Assert-Equal (Resolve-XeFgRuntime $obs $stage) '' 'declining the XeSS prompt must skip the optional runtime'
    $Yes = $true; $SkipOptional = $false
    Write-Host 'PASS XeSS interactive prompt refusal'

    $badFgDir = Join-Path $xroot 'bad-provided'
    Put (Join-Path $badFgDir 'libxess_fg.dll') 'bad-fg'
    Put (Join-Path $badFgDir 'libxell.dll') 'bad-xell'
    Put (Join-Path $badFgDir 'LICENSE.txt') 'bad license'
    $script:xeFgBadFg = $true; $XeSsRuntimeDir = $badFgDir
    Assert-Rejected { Resolve-XeFgRuntime $obs $stage } 'XeSS runtime directory failed Intel signature or pinned SHA-256 verification'
    $script:xeFgBadFg = $false; $XeSsRuntimeDir = ''
    Write-Host 'PASS XeSS mismatched SHA-256 refused'

    $InstallXeFg = $false; $XeSsRuntimeDir = ''; $XeSsSdkZip = $fixture
    $script:xeFgBadFg = $true
    $caught = $null
    try { [void](Resolve-XeFgRuntime $obs $stage) } catch { $caught = $_.Exception.Message }
    Assert-Equal ($caught -match 'XeSS runtime SHA-256 mismatch: libxess_fg\.dll') $true 'corrupt SDK DLL must abort'
    $script:xeFgBadFg = $false
    Write-Host 'PASS XeSS SDK DLL hash mismatch aborts before install'

    $badZip = Join-Path $xroot 'bad-sdk.zip'
    Put $badZip 'not a zip archive'
    $XeSsSdkZip = $badZip
    $badZipMessage = $null
    try { [void](Resolve-XeFgRuntime $obs $stage) } catch { $badZipMessage = $_.Exception.Message }
    Assert-Equal ($badZipMessage -match 'XeSS SDK archive SHA-256 mismatch') $true 'a non-pinned SDK archive must abort before extraction'
    $XeSsSdkZip = ''
    $XeSsRuntimeDir = Join-Path $xroot 'missing-xess'
    $missingDirMessage = $null
    try { [void](Resolve-XeFgRuntime $obs $stage) } catch { $missingDirMessage = $_.Exception.Message }
    Assert-Equal ($missingDirMessage -match 'XeSS runtime directory not found') $true 'a missing XeSsRuntimeDir must abort'
    $XeSsRuntimeDir = ''
    Write-Host 'PASS malformed XeSS SDK zip and missing runtime directory abort'

    $failObs = Join-Path $xroot 'fail-obs'
    Put (Join-Path $failObs 'bin\64bit\obs64.exe') 'mock-obs'
    Put (Join-Path $failObs 'bin\64bit\xess-fg\libxess_fg.dll') 'keep-fg'
    $realCopy = ${function:Copy-WithDir}
    function Copy-WithDir([string]$From, [string]$To) {
        if ([IO.Path]::GetFileName($From) -eq 'libxell.dll') {
            Put $To 'partial-xell'
            throw 'injected XeSS copy failure'
        }
        & $realCopy $From $To
    }
    Assert-Rejected { Install-Files $failObs '' '' '' $manifest -XeFgSourceDir $source } 'injected XeSS copy failure'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $failObs 'bin\64bit\xess-fg\libxess_fg.dll'))) 'keep-fg' 'mid-copy rollback must restore the foreign XeFG DLL'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $failObs 'bin\64bit\xess-fg\libxell.dll')) $false 'mid-copy rollback must remove the partial XeLL DLL'
    Assert-Equal @(Get-ChildItem -LiteralPath $StateDir -Filter 'rollback-*').Count 0 'XeSS rollback must clean staging'
    function Copy-WithDir([string]$From, [string]$To) { & $realCopy $From $To }
    Write-Host 'PASS XeSS mid-copy rollback and directory cleanup'

    $junctionObs = Join-Path $xroot 'junction-obs'
    Put (Join-Path $junctionObs 'bin\64bit\obs64.exe') 'mock-obs'
    $foreignTarget = Join-Path $xroot 'foreign-xess-target'
    New-Item -ItemType Directory -Force -Path $foreignTarget | Out-Null
    Put (Join-Path $foreignTarget 'sentinel.txt') 'FOREIGN_XESS_KEEP'
    New-Item -ItemType Junction -Path (Join-Path $junctionObs 'bin\64bit\xess-fg') -Target $foreignTarget | Out-Null
    $junctionMessage = $null
    try { Install-Files $junctionObs '' '' '' $manifest -XeFgSourceDir $source } catch { $junctionMessage = $_.Exception.Message }
    Assert-Equal ($junctionMessage -match 'XeSS runtime path must not contain a reparse point') $true 'junction destination must be refused'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $junctionObs $rel)) $false 'junction refusal must write no payload'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $foreignTarget 'sentinel.txt'))) 'FOREIGN_XESS_KEEP' 'junction refusal must leave the target untouched'
    Write-Host 'PASS XeSS junction destination refused with zero writes'
}

function Test-XeFgElevation {
    $dir = Join-Path $root 'OBS with spaces'
    $xess = Join-Path $root 'xess stage with spaces'
    $script:L = 'en'
    $InstallXeFg = $true
    $XeSsRuntimeDir = $xess
    $Yes = $true; $NoPause = $true; $Uninstall = $false
    function Show-Screen { }
    function Start-Process($FilePath, $Verb, $ArgumentList, [switch]$Wait, [switch]$PassThru) {
        Assert-Equal $Verb 'RunAs' 'actual elevation is never invoked in this fixture'
        $joined = $ArgumentList -join ' '
        if ($joined -notmatch ' -InstallXeFg(?: |$)') { throw 'InstallXeFg must reach the elevated child' }
        $match = [regex]::Match($joined, ' -XeSsRuntimeDir "([^"]+)"')
        if (-not $match.Success) { throw 'XeSsRuntimeDir must reach the elevated child' }
        Assert-Equal $match.Groups[1].Value $xess 'XeSsRuntimeDir must reach the elevated child as one argument'
        return @{ ExitCode = 23 }
    }
    $code = Invoke-Elevated $dir '' @{ xefg = $xess } ''
    Assert-Equal $code 23 'mocked elevation must report its exit code'
    Write-Host 'PASS XeSS UAC argument forwarding (mocked Start-Process)'
}

function Test-ReleasePackaging {
    $makeRelease = (Resolve-Path (Join-Path $PSScriptRoot '..\..\packaging\windows\make-release.ps1')).Path
    $tokens = $null; $errors = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile($makeRelease, [ref]$tokens, [ref]$errors)
    if ($errors.Count) { throw $errors[0] }
    foreach ($f in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] }, $true)) {
        . ([scriptblock]::Create($f.Extent.Text))
    }
    $plugin = 'files/obs-plugins/64bit/obs-nr-filter.dll'
    $runtime = 'files/bin/64bit/nvngx_dlssnr.dll'
    Assert-ReleaseArtifacts @($plugin, 'files/bin/64bit/nr_codec.dxil') $plugin '' 'zero-runtime fixture'
    Assert-ReleaseArtifacts @($plugin, $runtime) $plugin $runtime 'bundled fixture'
    foreach ($bad in @('files/bin/64bit/other.dll', 'files/models/model.onnx', 'files/model.7z', 'files/model.lib',
            'files/bin/64bit/xess-fg/libxess_fg.dll', 'files/bin/64bit/xess-fg/libxell.dll',
            'files/bin/64bit/vfg-dml/DirectML.dll', 'files/bin/64bit/vfg-dml/onnxruntime.dll',
            'files/bin/64bit/vfg-dml/onnxruntime_providers_shared.dll', 'files/bin/64bit/vfg-dml/nvVFXVideoFrameGeneration.dll',
            'files/bin/64bit/vsr/nvngx_vsr.dll', 'files/bin/64bit/nvinfer_10.dll', 'files/bin/64bit/cudart64_12.dll',
            'files/bin/64bit/MFGUnlocker.dll', 'files/bin/64bit/pushflow/onnxruntime.dll',
            'files/pushfps-ab-guide.md',
            'obs-nr-native-filter-0.4.0-windows-x64/files/bin/64bit/xess-fg/libxess_fg.dll',
            'obs-nr-native-filter-0.4.0-windows-x64/files/bin/64bit/vfg-dml/DirectML.dll')) {
        $message = $null
        try { Assert-ReleaseArtifacts @($plugin, $bad) $plugin '' 'fixture' } catch { $message = $_.Exception.Message }
        if ($message -notmatch 'forbidden release artifact') { throw "release allowlist must reject $bad (got '$message')" }
    }
    $probe = Join-Path $root 'probe-stage'
    Put (Join-Path $probe 'files\bin\64bit\xess-fg\libxess_fg.dll') 'dummy-xess'
    Put (Join-Path $probe 'files\bin\64bit\MFGUnlocker.dll') 'dummy-mfg'
    $probeEntries = @(Get-ChildItem -LiteralPath $probe -Recurse -File | ForEach-Object { $_.FullName.Substring($probe.Length + 1) })
    foreach ($probeEntry in $probeEntries) {
        $probeMessage = $null
        try { Assert-ReleaseArtifacts @($plugin, $probeEntry) $plugin '' 'probe stage' } catch { $probeMessage = $_.Exception.Message }
        Assert-Equal ($probeMessage -match 'forbidden release artifact') $true "probe stage must reject $probeEntry"
    }
    Write-Host 'PASS staged XeSS/MFGUnlocker DLLs rejected by Assert-ReleaseArtifacts'
    $message = $null
    try { Assert-ReleaseArtifacts @($plugin) $plugin $runtime 'fixture' } catch { $message = $_.Exception.Message }
    if ($message -notmatch 'exactly one') { throw "bundled mode must require its runtime (got '$message')" }
    $message = $null
    try { Assert-ReleaseArtifacts @($plugin, $runtime) $plugin '' 'fixture' } catch { $message = $_.Exception.Message }
    if ($message -notmatch 'forbidden release artifact') { throw "zero-runtime mode must reject a stray runtime (got '$message')" }
    Write-Host 'PASS release artifact allowlist (plugin plus approved runtime only)'

    function New-FakeBuild([string]$buildDir) {
        Put (Join-Path $buildDir 'Release\obs-nr-filter.dll') 'fixture-plugin'
        Put (Join-Path $buildDir 'Release\obs-nr-fg-presenter.exe') 'fixture-presenter'
        $shaders = @(
            'nr_codec.dxil', 'nr_color.dxil', 'nr_stabilize.dxil', 'nr_cas.dxil',
            'nr_guides.cso', 'nr_interop_vertex.cso', 'nr_interop_pixel.cso', 'nr_obs_analysis.cso',
            'NrResidualComposite.dxil', 'ParityEncode.dxil', 'ParityDecode.dxil',
            'NrDownsampleEncode.dxil', 'NrDownsampleEncode2x.dxil', 'NrTemporal.dxil',
            'NrTemporalReduce.dxil', 'NrHold.dxil', 'NrReuseCompose.dxil', 'NrReuseWarp.dxil',
            'NisSdr.dxil', 'NisSdrFp16.dxil', 'NisHdr.dxil', 'NisHdrFp16.dxil',
            'ScaleBlit.dxil', 'SmartSrProbeReduce.dxil', 'SmartSrProbeResidual.dxil',
            'SmartSrReduce.dxil', 'HdrVideoSrRestore.dxil', 'Lanczos2Reduce.dxil'
        )
        foreach ($shader in $shaders) {
            Put (Join-Path $buildDir $shader) "fixture-$shader"
        }
    }
    function Invoke-MakeRelease([string[]]$ExtraArgs) {
        $argsList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $makeRelease) + $ExtraArgs
        & powershell.exe @argsList
        if ($LASTEXITCODE -ne 0) { throw "make-release failed with exit code $LASTEXITCODE" }
    }
    function Install-Package([string]$packageRoot, [string]$obs, [string]$state, [switch]$Uninstall) {
        $argsList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $packageRoot 'scripts\install.ps1'),
            '-ObsDir', $obs, '-StateDir', $state, '-Lang', 'en', '-Yes', '-NoPause', '-SkipOptional')
        if ($Uninstall) { $argsList += '-Uninstall' }
        & powershell.exe @argsList
        if ($LASTEXITCODE -ne 0) { throw "packaged installer failed with exit code $LASTEXITCODE" }
    }

    $zeroRoot = Join-Path $root 'package-zero'
    $zeroBuild = Join-Path $zeroRoot 'build'
    $zeroOut = Join-Path $zeroRoot 'out'
    New-FakeBuild $zeroBuild
    Invoke-MakeRelease @('-BuildDir', $zeroBuild, '-OutDir', $zeroOut, '-Version', '0.4.0', '-NoBundleNrDll')
    $zeroName = 'obs-nr-native-filter-0.4.0-windows-x64'
    $zeroZip = Join-Path $zeroOut "$zeroName.zip"
    Assert-Equal (Test-Path -LiteralPath $zeroZip) $true 'zero-runtime zip must exist'
    $zeroSums = [IO.File]::ReadAllText((Join-Path $zeroOut 'SHA256SUMS.txt'))
    if ($zeroSums -notmatch [regex]::Escape("$((Get-Sha $zeroZip))  $zeroName.zip")) { throw 'SHA256SUMS must pin the zero-runtime zip' }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zeroZip)
    try { $names = @($archive.Entries.FullName) } finally { $archive.Dispose() }
    if (@($names | Where-Object { $_ -match 'nvngx_dlssnr\.dll$' }).Count) { throw 'zero-runtime zip must not contain nvngx_dlssnr.dll' }
    foreach ($forbidden in 'libxess_fg\.dll$', 'libxell\.dll$', 'MFGUnlocker\.dll$',
            'DirectML\.dll$', 'onnxruntime\.dll$', 'onnxruntime_providers_shared\.dll$',
            'nvVFXVideoFrameGeneration\.dll$', 'nvngx_vsr\.dll$', 'nvinfer_10\.dll$', 'cudart64_12\.dll$') {
        if (@($names | Where-Object { $_ -match $forbidden }).Count) { throw "zero-runtime zip must not contain $forbidden" }
    }
    Assert-Equal @($names | Where-Object { $_ -match 'pushfps-ab-guide\.md$' }).Count 0 'zero-runtime zip must not ship the removed PushFlow guide'
    Assert-Equal @($names | Where-Object { $_ -match '(?:^|/)pushflow/' }).Count 0 'zero-runtime zip must not ship PushFlow files'
    foreach ($notice in 'Intel-XeSS-License\.txt', 'MFG-Unlocker-MIT\.txt', 'RTX30-Broadcast-FrameGen-MIT\.txt',
            'DirectML-License\.txt', 'ONNXRuntime-MIT\.txt', 'GPL-3\.0-NOTICE\.txt', 'Veyra-2\.2\.5-NOTICE\.md', 'NIS-MIT\.txt') {
        Assert-Equal @($names | Where-Object { $_ -match "/notices/$notice$" }).Count 1 "zero-runtime zip must ship notices/$notice"
    }
    $zeroExtract = Join-Path $zeroRoot 'extracted'
    [IO.Compression.ZipFile]::ExtractToDirectory($zeroZip, $zeroExtract)
    $zeroPkg = Join-Path $zeroExtract $zeroName
    Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroPkg 'notices\Intel-XeSS-License.txt')) $true 'extracted package must ship the Intel XeSS notice'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroPkg 'notices\MFG-Unlocker-MIT.txt')) $true 'extracted package must ship the MFGUnlocker MIT notice'
    $zipMitPath = Join-Path $zeroPkg 'notices\RTX30-Broadcast-FrameGen-MIT.txt'
    Assert-Equal (Test-Path -LiteralPath $zipMitPath) $true 'extracted package must ship RTX30-Broadcast-FrameGen-MIT.txt'
    $repoMitPath = (Resolve-Path (Join-Path $PSScriptRoot '..\..\provenance\source-notices\RTX30-Broadcast-FrameGen-MIT.txt')).Path
    Assert-Equal (Get-Sha $zipMitPath) (Get-Sha $repoMitPath) 'RTX30-Broadcast-FrameGen-MIT.txt must match repo provenance byte-for-byte'
    $veyraMitPath = 'C:\Users\USER\tools\veyra-2.2.5-src\Veyra-2.2.5-source\licenses\RTX30-Broadcast-FrameGen-MIT.txt'
    if (Test-Path -LiteralPath $veyraMitPath -PathType Leaf) {
        Assert-Equal (Get-Sha $zipMitPath) (Get-Sha $veyraMitPath) 'RTX30-Broadcast-FrameGen-MIT.txt must match Veyra reference byte-for-byte'
    }
    $zeroObs = Join-Path $zeroRoot 'obs'
    Put (Join-Path $zeroObs 'bin\64bit\obs64.exe') 'fixture-obs'
    $zeroState = Join-Path $zeroRoot 'state'
    $emptyLocal = Join-Path $zeroRoot 'empty-localappdata'
    New-Item -ItemType Directory -Force -Path $emptyLocal | Out-Null
    $prevLocalApp = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = $emptyLocal
        Install-Package $zeroPkg $zeroObs $zeroState
        Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroObs 'obs-plugins\64bit\obs-nr-filter.dll')) $true 'zero-runtime package must install the plugin'
        Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroObs 'bin\64bit\nvngx_dlssnr.dll')) $false 'zero-runtime package must leave the NR runtime absent'
        Install-Package $zeroPkg $zeroObs $zeroState -Uninstall
        Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroObs 'obs-plugins\64bit\obs-nr-filter.dll')) $false 'zero-runtime uninstall must remove the plugin'
    } finally { $env:LOCALAPPDATA = $prevLocalApp }
    Write-Host 'PASS zero-runtime ZIP generation, install, and uninstall'

    $badDll = Join-Path $root 'bad-runtime\nvngx_dlssnr.dll'
    Put $badDll 'unapproved-nr-runtime'
    $badRejected = $false
    try {
        Invoke-MakeRelease @('-BuildDir', $zeroBuild, '-OutDir', (Join-Path $zeroRoot 'bad-out'), '-Version', '0.3.0-bad', '-BundleNrDll', $badDll)
    } catch { $badRejected = $true }
    Assert-Equal $badRejected $true 'make-release must reject an unapproved NR runtime hash'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $zeroRoot 'bad-out\obs-nr-native-filter-0.3.0-bad-windows-x64.zip')) $false 'rejected runtime must produce no ZIP'
    Write-Host 'PASS unapproved bundled runtime rejected before staging'

    $realNr = Find-VeyraNrRuntime
    if (-not $realNr) {
        Write-Host 'SKIP bundled ZIP roundtrip (no verified local Veyra nvngx_dlssnr.dll)'
        return
    }
    $realNrSha = Get-NrRuntimeSha $realNr
    $bundleRoot = Join-Path $root 'package-bundled'
    $bundleBuild = Join-Path $bundleRoot 'build'
    $bundleOut = Join-Path $bundleRoot 'out'
    New-FakeBuild $bundleBuild
    Invoke-MakeRelease @('-BuildDir', $bundleBuild, '-OutDir', $bundleOut, '-Version', '0.3.0-bundle', '-BundleNrDll', $realNr)
    $bundleName = 'obs-nr-native-filter-0.3.0-bundle-windows-x64'
    $bundleZip = Join-Path $bundleOut "$bundleName.zip"
    Assert-Equal (Test-Path -LiteralPath $bundleZip) $true 'bundled zip must exist'
    $bundleSums = [IO.File]::ReadAllText((Join-Path $bundleOut 'SHA256SUMS.txt'))
    if ($bundleSums -notmatch [regex]::Escape("$((Get-Sha $bundleZip))  $bundleName.zip")) { throw 'SHA256SUMS must pin the bundled zip' }
    $manifestText = ''
    $archive = [IO.Compression.ZipFile]::OpenRead($bundleZip)
    try {
        $names = @($archive.Entries.FullName | ForEach-Object { $_.Replace('\', '/') })
        Assert-Equal @($names | Where-Object { $_ -match '/files/bin/64bit/nvngx_dlssnr\.dll$' }).Count 1 'bundled zip must contain one NR runtime'
        Assert-Equal @($names | Where-Object { $_ -match '\.dll$' }).Count 2 'bundled zip must contain only the plugin and approved NR DLL'
        foreach ($forbidden in 'libxess_fg\.dll$', 'libxell\.dll$', 'MFGUnlocker\.dll$') {
            Assert-Equal @($names | Where-Object { $_ -match $forbidden }).Count 0 "bundled zip must not contain $forbidden"
        }
        Assert-Equal @($names | Where-Object { $_ -match 'pushfps-ab-guide\.md$' }).Count 0 'bundled zip must not ship the removed PushFlow guide'
        Assert-Equal @($names | Where-Object { $_ -match '(?:^|/)pushflow/' }).Count 0 'bundled zip must not ship PushFlow files'
        Assert-Equal @($names | Where-Object { $_ -match '/notices/Intel-XeSS-License\.txt$' }).Count 1 'bundled zip must ship the Intel XeSS notice'
        Assert-Equal @($names | Where-Object { $_ -match '/notices/MFG-Unlocker-MIT\.txt$' }).Count 1 'bundled zip must ship the MFGUnlocker MIT notice'
        $manifestEntry = @($archive.Entries | Where-Object { $_.FullName.Replace('\', '/') -match '/files/manifest\.sha256$' })[0]
        $reader = [IO.StreamReader]::new($manifestEntry.Open())
        try { $manifestText = $reader.ReadToEnd() } finally { $reader.Dispose() }
    } finally { $archive.Dispose() }
    $runtimeLine = @($manifestText -split "`r?`n" | Where-Object { $_ -eq "$realNrSha  bin\64bit\nvngx_dlssnr.dll" })
    Assert-Equal $runtimeLine.Count 1 'bundled manifest must pin the NR runtime hash'
    $bundleExtract = Join-Path $bundleRoot 'extracted'
    [IO.Compression.ZipFile]::ExtractToDirectory($bundleZip, $bundleExtract)
    $bundlePkg = Join-Path $bundleExtract $bundleName
    $emptyLocal = Join-Path $bundleRoot 'empty-localappdata'
    New-Item -ItemType Directory -Force -Path $emptyLocal | Out-Null
    $prevLocalApp = $env:LOCALAPPDATA
    try {
        $env:LOCALAPPDATA = $emptyLocal
        $obsForeign = Join-Path $bundleRoot 'obs-foreign'
        Put (Join-Path $obsForeign 'bin\64bit\obs64.exe') 'fixture-obs'
        Put (Join-Path $obsForeign 'bin\64bit\nvngx_dlssnr.dll') 'foreign-nr'
        $stateForeign = Join-Path $bundleRoot 'state-foreign'
        Install-Package $bundlePkg $obsForeign $stateForeign
        Assert-Equal (Get-Sha (Join-Path $obsForeign 'bin\64bit\nvngx_dlssnr.dll')) $realNrSha 'bundled install must write the pinned NR runtime'
        Install-Package $bundlePkg $obsForeign $stateForeign -Uninstall
        Assert-Equal ([IO.File]::ReadAllText((Join-Path $obsForeign 'bin\64bit\nvngx_dlssnr.dll'))) 'foreign-nr' 'bundled uninstall must restore the foreign runtime'
        $obsClean = Join-Path $bundleRoot 'obs-clean'
        Put (Join-Path $obsClean 'bin\64bit\obs64.exe') 'fixture-obs'
        $stateClean = Join-Path $bundleRoot 'state-clean'
        Install-Package $bundlePkg $obsClean $stateClean
        Assert-Equal (Get-Sha (Join-Path $obsClean 'bin\64bit\nvngx_dlssnr.dll')) $realNrSha 'bundled install must write the runtime on a clean OBS'
        Install-Package $bundlePkg $obsClean $stateClean -Uninstall
        Assert-Equal (Test-Path -LiteralPath (Join-Path $obsClean 'bin\64bit\nvngx_dlssnr.dll')) $false 'bundled uninstall must remove the runtime it copied'
    } finally { $env:LOCALAPPDATA = $prevLocalApp }
    Write-Host "PASS bundled ZIP generation, hash install, and uninstall ($realNrSha)"
}

function Test-DmlAndVsrRuntime {
    $droot = Join-Path $root 'dml-vsr-runtime'
    $obs = Join-Path $droot 'obs'
    $StateDir = Join-Path $droot 'state'
    $Payload = Join-Path $droot 'payload'
    $stage = Join-Path $droot 'stage'
    New-Item -ItemType Directory -Force -Path $Payload, $stage | Out-Null
    Put (Join-Path $obs 'bin\64bit\obs64.exe') 'mock-obs'
    $manifest = [ordered]@{}
    Put (Join-Path $Payload $rel) 'fixture-plugin'
    $manifest[$rel] = Get-Sha (Join-Path $Payload $rel)

    $dmlSpec = Get-DmlSpec
    $vsrSpec = Get-VsrSpec
    $whlSha = '5aaf6a42bc6b6dbbf52fcb714194c994a6893cbbf7ada38bc2165a1f83e4a6fc'

    Assert-Equal (Get-DmlPaths).Count 4 'DML receipt allowlist must cover exactly DirectML, ORT, ORT shared, and standalone nvVFXVideoFrameGeneration'
    foreach ($allowed in (Get-DmlPaths) + (Get-VsrPaths)) { Assert-ReceiptFile $allowed '' }
    foreach ($badCuda in 'bin\64bit\vfg-dml\cudart64_12.dll', 'bin\64bit\vfg-dml\NVVideoEffects.dll', 'bin\64bit\vfg-dml\NVCVImage.dll', 'bin\64bit\vfg-dml\nvngxruntime.dll') {
        Assert-Rejected { Assert-ReceiptFile $badCuda '' } 'Invalid installer receipt path'
    }

    # Build fixture DirectML 1.15.4 nupkg, ORT 1.24.4 nupkg, and NVIDIA VFX wheel containing CUDA DLLs alongside model DLL.
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    function New-FixtureZip([string]$File, [hashtable]$Members) {
        $archive = [IO.Compression.ZipFile]::Open($File, 'Create')
        try {
            foreach ($member in $Members.Keys) {
                $writer = [IO.StreamWriter]::new($archive.CreateEntry($member).Open())
                try { $writer.Write([string]$Members[$member]) } finally { $writer.Dispose() }
            }
        } finally { $archive.Dispose() }
    }
    $dmlPkg = Join-Path $droot 'microsoft.ai.directml.1.15.4.nupkg'
    $ortPkg = Join-Path $droot 'microsoft.ml.onnxruntime.directml.1.24.4.nupkg'
    $vfxWhl = Join-Path $droot 'nvidia_vfx-0.2.0.0-cp311-cp311-win_amd64.whl'
    $vsrSrc = Join-Path $droot 'nvngx_vsr.dll'
    New-FixtureZip $dmlPkg @{ 'bin/x64-win/DirectML.dll' = 'fixture-dml-1.15.4' }
    New-FixtureZip $ortPkg @{
        'runtimes/win-x64/native/onnxruntime.dll' = 'fixture-ort-1.24.4'
        'runtimes/win-x64/native/onnxruntime_providers_shared.dll' = 'fixture-ort-shared-1.24.4'
    }
    New-FixtureZip $vfxWhl @{
        'nvvfx/libs/nvVFXVideoFrameGeneration.dll' = 'fixture-vfg-model-only'
        'nvvfx/libs/cudart64_12.dll' = 'fixture-cuda-do-not-extract'
        'nvvfx/libs/NVVideoEffects.dll' = 'fixture-cuda-do-not-extract'
        'nvvfx/libs/NVCVImage.dll' = 'fixture-cuda-do-not-extract'
        'nvvfx/libs/nvngxruntime.dll' = 'fixture-cuda-do-not-extract'
    }
    Put $vsrSrc 'fixture-vsr-1.8.3.0'

    $realSha = ${function:Get-Sha}
    $script:mockVendors = @('10DE')
    function Get-GpuAdapterVendors { return $script:mockVendors }
    function Test-MicrosoftSigned([string]$Path) { return $true }
    function Test-NvidiaSigned([string]$Path) { return $true }
    function Get-Sha([string]$Path) {
        $full = Get-FullPath $Path
        if ($full -eq (Get-FullPath $dmlPkg)) { return $dmlSpec.DmlSha }
        if ($full -eq (Get-FullPath $ortPkg)) { return $dmlSpec.OrtSha }
        if ($full -eq (Get-FullPath $vfxWhl)) { return $whlSha }
        $text = ''
        try { $text = [IO.File]::ReadAllText($full) } catch { return (& $realSha $Path) }
        switch -CaseSensitive ($text) {
            'fixture-dml-1.15.4'        { return $dmlSpec.MicrosoftDlls['DirectML.dll'] }
            'fixture-ort-1.24.4'        { return $dmlSpec.MicrosoftDlls['onnxruntime.dll'] }
            'fixture-ort-shared-1.24.4' { return $dmlSpec.MicrosoftDlls['onnxruntime_providers_shared.dll'] }
            'fixture-vfg-model-only'    { return $dmlSpec.ModelSha }
            'fixture-vsr-1.8.3.0'       { return $vsrSpec.Sha }
            default { return (& $realSha $Path) }
        }
    }

    # Absent and unsupported (Intel-only) adapter rejection
    $DmlSourceDir = ''; $VfgDmlSourceDir = ''; $VfgModelFile = ''; $VfgWhlPath = $vfxWhl
    $DmlNupkgPath = $dmlPkg; $OrtNupkgPath = $ortPkg; $InstallDml = $false; $VsrRuntime = $vsrSrc
    $Yes = $true; $SkipOptional = $true; $RuntimeDecided = $false; $DownloadOptional = $false
    $script:mockVendors = @()
    Assert-Rejected { Resolve-DmlRuntime $obs $stage } 'VFG DirectML requires a supported NVIDIA or AMD GPU adapter'
    Assert-Rejected { Resolve-VsrRuntime $obs } 'NVIDIA VSR requires an NVIDIA GPU adapter'
    $script:mockVendors = @('8086')
    Assert-Rejected { Resolve-DmlRuntime $obs $stage } 'VFG DirectML requires a supported NVIDIA or AMD GPU adapter'
    Assert-Rejected { Resolve-VsrRuntime $obs } 'NVIDIA VSR requires an NVIDIA GPU adapter'
    $script:mockVendors = @('1002')
    $amdDml = Resolve-DmlRuntime $obs $stage
    Assert-Equal (Test-Path -LiteralPath (Join-Path $amdDml 'DirectML.dll')) $true 'AMD adapter admitted for DML'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $amdDml 'cudart64_12.dll')) $false 'CUDA DLL must never be extracted into vfg-dml'
    Assert-Rejected { Resolve-VsrRuntime $obs } 'NVIDIA VSR requires an NVIDIA GPU adapter'
    Write-Host 'PASS absent/Intel adapter rejected for DML+VSR and AMD admitted for DML without CUDA DLLs'

    # Full NVIDIA DML (NuGet + standalone model from wheel) + VSR install, reinstall, and clean uninstall
    $script:mockVendors = @('10DE')
    $dmlStage = Resolve-DmlRuntime $obs $stage
    $vsrResolved = Resolve-VsrRuntime $obs
    Assert-Equal (Get-FullPath $vsrResolved) (Get-FullPath $vsrSrc) 'VSR resolved cleanly'
    foreach ($cudaDll in 'cudart64_12.dll', 'NVVideoEffects.dll', 'NVCVImage.dll', 'nvngxruntime.dll') {
        Assert-Equal (Test-Path -LiteralPath (Join-Path $dmlStage $cudaDll)) $false "Standalone wheel extract must omit $cudaDll"
    }
    $foreignVsr = Join-Path $obs $vsrSpec.Rel
    Put $foreignVsr 'foreign-vsr'
    Install-Files $obs '' '' '' $manifest '' $dmlStage $vsrResolved
    foreach ($relDml in Get-DmlPaths) {
        Assert-Equal (Test-Path -LiteralPath (Join-Path $obs $relDml)) $true "Installed $relDml"
    }
    Assert-Equal (Get-Sha $foreignVsr) $vsrSpec.Sha 'Installed VSR matches pinned SHA-256'
    # Reinstall (idempotent) + uninstall
    Install-Files $obs '' '' '' $manifest '' $dmlStage $vsrResolved
    Remove-Files $obs $manifest (Read-State)
    Assert-Equal (Test-Path -LiteralPath (Join-Path $obs $dmlSpec.DirRel)) $false 'Uninstall removes empty vfg-dml dir'
    Assert-Equal ([IO.File]::ReadAllText($foreignVsr)) 'foreign-vsr' 'Uninstall restores pre-existing foreign VSR'

    # Clean OBS VSR + offline -DmlSourceDir install and full directory cleanup on uninstall
    $cleanObs = Join-Path $droot 'clean-obs'
    Put (Join-Path $cleanObs 'bin\64bit\obs64.exe') 'mock-obs'
    $DmlSourceDir = $dmlStage; $VfgDmlSourceDir = ''; $DmlNupkgPath = ''; $OrtNupkgPath = ''; $VfgWhlPath = ''
    $offlineStage = Resolve-DmlRuntime $cleanObs $stage
    Install-Files $cleanObs '' '' '' $manifest '' $offlineStage $vsrResolved
    Remove-Files $cleanObs $manifest (Read-State)
    Assert-Equal (Test-Path -LiteralPath (Join-Path $cleanObs $dmlSpec.DirRel)) $false 'Clean uninstall removes vfg-dml'
    Assert-Equal (Test-Path -LiteralPath (Join-Path $cleanObs $vsrSpec.DirRel)) $false 'Clean uninstall removes vsr'
    $DmlSourceDir = ''; $VsrRuntime = ''

    # Reparse-point refusal on vfg-dml and vsr (Install-Files + legacy Remove-Files destination & backup junctions)
    $jObs = Join-Path $droot 'junction-dml-obs'
    Put (Join-Path $jObs 'bin\64bit\obs64.exe') 'mock-obs'
    $jTarget = Join-Path $droot 'foreign-dml-target'
    New-Item -ItemType Directory -Force -Path $jTarget | Out-Null
    Put (Join-Path $jTarget 'sentinel.txt') 'FOREIGN_DML_KEEP'
    $dmlJunction = Join-Path $jObs $dmlSpec.DirRel
    New-Item -ItemType Junction -Path $dmlJunction -Target $jTarget | Out-Null
    Assert-Rejected { Install-Files $jObs '' '' '' $manifest '' $dmlStage '' } 'DirectML runtime path must not contain a reparse point'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $jTarget 'sentinel.txt'))) 'FOREIGN_DML_KEEP' 'Junction refusal preserves target'
    [IO.Directory]::Delete($dmlJunction)

    $jVsrTarget = Join-Path $droot 'foreign-vsr-target'
    New-Item -ItemType Directory -Force -Path $jVsrTarget | Out-Null
    Put (Join-Path $jVsrTarget 'sentinel.txt') 'FOREIGN_VSR_KEEP'
    $vsrJunction = Join-Path $jObs $vsrSpec.DirRel
    New-Item -ItemType Junction -Path $vsrJunction -Target $jVsrTarget | Out-Null
    Assert-Rejected { Install-Files $jObs '' '' '' $manifest '' '' $vsrResolved } 'VSR runtime path must not contain a reparse point'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $jVsrTarget 'sentinel.txt'))) 'FOREIGN_VSR_KEEP' 'VSR junction refusal preserves target'
    [IO.Directory]::Delete($vsrJunction)

    # Legacy receipt Remove-Files must refuse DML, VSR, and package destination & backup junctions before any delete/restore
    $savedStateDir = $StateDir
    $createdJunctions = @()
    try {
        $legacyCases = @(
            @{ name = 'legacy-dml-dest'; rel = "$($dmlSpec.DirRel)\DirectML.dll"; junctionRel = $dmlSpec.DirRel; isBackup = $false; expected = 'DirectML runtime path must not contain a reparse point' },
            @{ name = 'legacy-dml-backup'; rel = "$($dmlSpec.DirRel)\DirectML.dll"; junctionRel = $dmlSpec.DirRel; isBackup = $true; expected = 'DirectML runtime path must not contain a reparse point' },
            @{ name = 'legacy-vsr-dest'; rel = $vsrSpec.Rel; junctionRel = $vsrSpec.DirRel; isBackup = $false; expected = 'VSR runtime path must not contain a reparse point' },
            @{ name = 'legacy-vsr-backup'; rel = $vsrSpec.Rel; junctionRel = $vsrSpec.DirRel; isBackup = $true; expected = 'VSR runtime path must not contain a reparse point' },
            @{ name = 'legacy-pkg-dest'; rel = 'obs-plugins\64bit\obs-nr-filter.dll'; junctionRel = 'obs-plugins\64bit'; isBackup = $false; expected = 'Installer path must not contain a reparse point' },
            @{ name = 'legacy-pkg-backup'; rel = 'obs-plugins\64bit\obs-nr-filter.dll'; junctionRel = 'obs-plugins\64bit'; isBackup = $true; expected = 'Installer path must not contain a reparse point' }
        )
        foreach ($case in $legacyCases) {
            $cRoot = Join-Path $droot $case.name
            $cObs = Join-Path $cRoot 'obs'
            $cState = Join-Path $cRoot 'state'
            $cForeign = Join-Path $cRoot 'foreign'
            Put (Join-Path $cObs 'bin\64bit\obs64.exe') 'mock-obs'
            Put (Join-Path $cForeign 'sentinel.txt') ('KEEP_' + $case.name)
            $cBackupDir = Join-Path $cState 'backup-20261120-010100'
            $leaf = Split-Path -Leaf $case.rel
            $pkgPath = Join-Path $cObs 'obs-plugins\64bit\obs-nr-filter.dll'
            if ($case.name -notin @('legacy-pkg-dest', 'legacy-pkg-backup')) { Put $pkgPath 'dml-test-payload' }
            Put (Join-Path $cState 'install-state.json') '{}'
            if ($case.isBackup) {
                $jPath = Join-Path $cBackupDir $case.junctionRel
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $jPath) | Out-Null
                Put (Join-Path $cForeign $leaf) 'FOREIGN_BACKUP'
                New-Item -ItemType Junction -Path $jPath -Target $cForeign | Out-Null
                $createdJunctions += $jPath
            } else {
                $jPath = Join-Path $cObs $case.junctionRel
                New-Item -ItemType Directory -Force -Path (Split-Path -Parent $jPath) | Out-Null
                New-Item -ItemType Junction -Path $jPath -Target $cForeign | Out-Null
                $createdJunctions += $jPath
                Put (Join-Path $cBackupDir $case.rel) 'BACKUP_BYTES'
            }
            $StateDir = $cState
            $legacyReceipt = [pscustomobject]@{
                obsDir    = $cObs
                files     = @('obs-plugins\64bit\obs-nr-filter.dll')
                backedUp  = @($case.rel)
                backupDir = $cBackupDir
            }
            Assert-Rejected { Remove-Files $cObs $manifest $legacyReceipt } $case.expected
            if ($case.isBackup) {
                Assert-Equal (Test-Path -LiteralPath (Join-Path $cObs $case.rel)) $false "$($case.name) must not restore through backup junction"
            } else {
                Assert-Equal (Test-Path -LiteralPath (Join-Path $cForeign $leaf)) $false "$($case.name) must not restore into destination junction"
            }
            if ($case.name -notin @('legacy-pkg-dest', 'legacy-pkg-backup')) {
                Assert-Equal ([IO.File]::ReadAllText($pkgPath)) 'dml-test-payload' "$($case.name) refusal must not delete payload"
            }
            Assert-Equal (Test-Path -LiteralPath (Join-Path $cState 'install-state.json')) $true "$($case.name) refusal must preserve install-state.json"
            Assert-Equal ([IO.File]::ReadAllText((Join-Path $cForeign 'sentinel.txt'))) ('KEEP_' + $case.name) "$($case.name) must preserve foreign sentinel"
        }
    } finally {
        $StateDir = $savedStateDir
        foreach ($j in $createdJunctions) {
            if (Test-Path -LiteralPath $j) { [IO.Directory]::Delete($j) }
        }
    }
    Write-Host 'PASS DML (DirectML 1.15.4 + ORT 1.24.4 + standalone VFG model) + VSR install/reinstall/uninstall & current/legacy reparse guard'
}

try {
    Test-NrRuntimeAdmission
    Test-BundledNrRuntime
    Test-LegacyPushFlowReceipt
    Test-XeFgRuntime
    Test-XeFgElevation
    Test-DmlAndVsrRuntime
    Test-ReleasePackaging
    $target = Join-Path $dir $rel
    $src = Join-Path $Payload $rel
    $failures = @()
    try {
        Put $src 'upgrade-one'; $m = [ordered]@{}; $m[$rel] = Get-Sha $src
        $installedHash = $m[$rel]
        Put $target 'original-foreign'
        Install-Files $dir '' '' '' $m
        Put $target 'external-edits'
        Put $src 'upgrade-two'; $m[$rel] = Get-Sha $src
        Install-Files $dir '' '' '' $m
        Assert-Equal ([IO.File]::ReadAllText($target)) 'external-edits' 'upgrade must preserve externally modified owned file'
        $receiptEntry = @((Read-State).ownedFiles | Where-Object { $_.relative -eq $rel })[0]
        Assert-Equal ([IO.File]::ReadAllText($receiptEntry.backup)) 'original-foreign' 'upgrade must retain original backup'
        Assert-Equal $receiptEntry.hash $installedHash 'skipped upgrade must retain installed hash'
        Remove-Files $dir $m (Read-State)
        Assert-Equal ([IO.File]::ReadAllText($target)) 'external-edits' 'uninstall must preserve external edits after upgrade'
    } catch { $failures += $_.Exception.Message }
    Remove-Item -LiteralPath $StateDir, $dir -Recurse -Force -ErrorAction SilentlyContinue
    try {
        Put $src 'unmanaged-identical'; $m = [ordered]@{}; $m[$rel] = Get-Sha $src
        Put $target 'unmanaged-identical'
        Install-Files $dir '' '' '' $m
        Remove-Files $dir $m (Read-State)
        Remove-Files $dir $m (Read-State)
        if (-not (Test-Path -LiteralPath $target)) { throw 'repeated uninstall deleted unmanaged identical file' }
    } catch { $failures += $_.Exception.Message }
    Remove-Item -LiteralPath $StateDir, $dir -Recurse -Force -ErrorAction SilentlyContinue
    if ($failures.Count) { throw ($failures -join '; ') }

    Put $target 'foreign'; Put $src 'version-one'
    $m = [ordered]@{}; $m[$rel] = Get-Sha $src
    Install-Files $dir '' '' '' $m
    Put $src 'version-two'; $m[$rel] = Get-Sha $src
    Install-Files $dir '' '' '' $m
    Put $src 'version-three'; $m[$rel] = Get-Sha $src
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($target)) 'foreign' 'upgrade must restore original foreign file even from later package'

    Put $target 'legacy-version'; Put $src 'modern-version'; $m[$rel] = Get-Sha $src
    $legacyBackup = Join-Path $StateDir 'backup-20261120-010100'
    Put (Join-Path $legacyBackup $rel) 'pre-legacy'
    Put (Join-Path $StateDir 'install-state.json') (@{
        obsDir = $dir; files = @($rel); backedUp = @($rel); backupDir = $legacyBackup
    } | ConvertTo-Json)
    Install-Files $dir '' '' '' $m
    Assert-Equal ([IO.File]::ReadAllText($target)) 'modern-version' 'upgrade from a legacy receipt must install new bytes'
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($target)) 'pre-legacy' 'legacy update must retain original backup'

    Put $target 'modern-version'
    Put (Join-Path $StateDir 'install-state.json') (@{
        obsDir = $dir; files = @($rel); backedUp = @($rel); backupDir = $legacyBackup
    } | ConvertTo-Json)
    Install-Files $dir '' '' '' $m
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($target)) 'pre-legacy' 'legacy backup must survive an identical upgrade'

    $unmanaged = 'bin\64bit\obs64.exe'
    $unmanagedFile = Join-Path $dir $unmanaged
    Put $unmanagedFile 'OBS'
    $invalid = [pscustomobject]@{ obsDir = $dir; ownedFiles = @(
        [pscustomobject]@{ relative = $unmanaged; hash = Get-Sha $unmanagedFile; backup = '' }
    ) }
    $refused = $false
    try { Remove-Files $dir $m $invalid } catch { $refused = $_.Exception.Message -eq 'Invalid installer receipt path' }
    Assert-Equal $refused $true 'uninstall must reject receipt targeting an unmanaged OBS file'
    Assert-Equal ([IO.File]::ReadAllText($unmanagedFile)) 'OBS' 'unmanaged OBS file must be preserved'

    $sr = Join-Path $dir $SrRel; $srSource = Join-Path $root 'source\sr.dll'
    Put $sr 'foreign-sr'; Put $srSource 'installed-sr'
    Install-Files $dir '' $srSource '' $m
    Put $sr 'user-modified'
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($sr)) 'user-modified' 'modified optional runtime must survive uninstall'

    Put $sr 'foreign-sr'
    Install-Files $dir '' $srSource '' $m
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($sr)) 'foreign-sr' 'unmodified optional runtime must restore foreign bytes'

    Put $sr 'installed-sr'
    Install-Files $dir '' $srSource '' $m
    Remove-Files $dir $m (Read-State)
    Assert-Equal ([IO.File]::ReadAllText($sr)) 'installed-sr' 'identical pre-existing optional runtime is not owned'

    $vfgSource = Join-Path $root 'vfg-source'
    $vfgTarget = Join-Path $dir $VfgDirRel
    Put (Join-Path $vfgSource 'one.dll') 'new-one'
    Put (Join-Path $vfgSource 'two.dll') 'new-two'
    Put (Join-Path $vfgTarget 'one.dll') 'foreign-one'
    Put $sr 'foreign-sr'
    $originalCopy = ${function:Copy-WithDir}
    function Copy-WithDir([string]$From, [string]$To) {
        if ($From -eq (Join-Path $vfgSource 'two.dll')) {
            Put $To 'partial'
            throw 'injected copy failure'
        }
        & $originalCopy $From $To
    }
    $failed = $false
    try { Install-Files $dir '' $srSource $vfgSource $m } catch { $failed = $true }
    if (-not $failed) { throw 'injected failure did not occur' }
    Assert-Equal ([IO.File]::ReadAllText($sr)) 'foreign-sr' 'rollback must restore optional SR'
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $vfgTarget 'one.dll'))) 'foreign-one' 'rollback must restore optional VFG'
    if (Test-Path (Join-Path $vfgTarget 'two.dll')) { throw 'rollback left partial optional VFG file' }
    if (Get-ChildItem -LiteralPath $StateDir -Filter 'rollback-*') { throw 'rollback staging was left behind' }

    $package = Join-Path $root 'package'
    $packageScript = Join-Path $package 'scripts\install.ps1'
    $packagePayload = Join-Path $package 'files'
    $realObs = Join-Path $root 'entry-obs'
    $realState = Join-Path $root 'entry-state'
    Put (Join-Path $realObs 'bin\64bit\obs64.exe') 'sandbox'
    Put (Join-Path $realObs $rel) 'entry-foreign'
    Put (Join-Path $packagePayload $rel) 'entry-v1'
    New-Item -ItemType Directory -Force (Split-Path -Parent $packageScript) | Out-Null
    Copy-Item -LiteralPath $installer -Destination $packageScript
    Copy-Item -LiteralPath (Join-Path (Split-Path -Parent $installer) 'uninstall.bat') -Destination $package
    function Write-Manifest {
        $lines = foreach ($required in (Get-PackagePaths)) {
            $file = Join-Path $packagePayload $required
            if (-not (Test-Path -LiteralPath $file)) { Put $file "fixture-$required" }
            (Get-Sha $file) + '  ' + $required
        }
        [IO.File]::WriteAllLines((Join-Path $packagePayload 'manifest.sha256'), [string[]]$lines)
    }
    function Run-Installer([bool]$uninstall) {
        $argsList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $packageScript, '-ObsDir', $realObs, '-StateDir', $realState, '-Lang', 'en', '-Yes', '-NoPause', '-SkipOptional')
        if ($uninstall) { $argsList += '-Uninstall' }
        $output = & powershell.exe @argsList | Out-String
        if ($LASTEXITCODE -ne 0) { throw "installer process failed: $LASTEXITCODE`n$output" }
    }
    Write-Manifest
    $manifestFile = Join-Path $packagePayload 'manifest.sha256'
    $complete = [IO.File]::ReadAllLines($manifestFile)
    [IO.File]::WriteAllLines($manifestFile, [string[]]($complete | Where-Object { -not $_.EndsWith('nr_cas.dxil') }))
    $partialResult = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $packageScript -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause -SkipOptional | Out-String
    Assert-Equal $LASTEXITCODE 1 'installer must reject a manifest missing a required shader'
    if ($partialResult -notmatch 'nr_cas\.dxil') { throw "installer must identify the missing shader: $partialResult" }
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-foreign' 'incomplete manifest must not write the OBS plugin'
    [IO.File]::WriteAllLines($manifestFile, $complete)

    # Negative: tampered SHA-256 on a Wave 2-4 shader must be rejected non-zero without touching mock OBS
    $tamperedTarget = Join-Path $packagePayload 'bin\64bit\NisSdr.dxil'
    $origNis = [IO.File]::ReadAllText($tamperedTarget)
    [IO.File]::WriteAllText($tamperedTarget, 'TAMPERED_SHADER_BYTES')
    $tamperResult = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $packageScript -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause -SkipOptional | Out-String
    Assert-Equal $LASTEXITCODE 1 'installer must reject tampered shader SHA-256'
    if ($tamperResult -notmatch 'NisSdr\.dxil') { throw "installer must identify tampered shader: $tamperResult" }
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-foreign' 'tampered shader must not write OBS plugin'
    [IO.File]::WriteAllText($tamperedTarget, $origNis)

    # Negative: unregistered shader dropped into payload/bin/64bit must be rejected non-zero
    $rogueShader = Join-Path $packagePayload 'bin\64bit\RogueUnregistered.dxil'
    Put $rogueShader 'rogue-bytes'
    $rogueResult = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $packageScript -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause -SkipOptional | Out-String
    Remove-Item -LiteralPath $rogueShader -Force
    Assert-Equal $LASTEXITCODE 1 'installer must reject unregistered shader in payload dir'
    if ($rogueResult -notmatch 'RogueUnregistered\.dxil') { throw "installer must identify unregistered shader: $rogueResult" }
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-foreign' 'unregistered shader must not write OBS plugin'
    Write-Host 'PASS tampered shader SHA-256 and unregistered shader rejected with mock OBS untouched'
    $badRuntimeFile = Join-Path $root 'bad-runtime.dll'
    Put $badRuntimeFile 'truncated-or-arbitrary-runtime'
    $realRuntimeTarget = Join-Path $realObs $RuntimeRel
    Put $realRuntimeTarget 'entry-foreign-nr'
    $badHashResult = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $packageScript -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause -SkipOptional -Runtime $badRuntimeFile | Out-String
    Assert-Equal $LASTEXITCODE 1 'real installer CLI must reject arbitrary third SHA-256 non-zero'
    if ($badHashResult -notmatch '310\.8\.0\.0' -or $badHashResult -notmatch '310\.9\.16\.0') {
        throw "real installer error must describe both allowed builds: $badHashResult"
    }
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-foreign' 'third-hash rejection must leave mock OBS plugin untouched'
    Assert-Equal ([IO.File]::ReadAllText($realRuntimeTarget)) 'entry-foreign-nr' 'third-hash rejection must leave mock OBS runtime untouched'

    $missingRuntimePath = Join-Path $root 'nonexistent\nvngx_dlssnr.dll'
    $missingPathResult = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $packageScript -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause -SkipOptional -Runtime $missingRuntimePath | Out-String
    Assert-Equal $LASTEXITCODE 1 'real installer CLI must reject missing runtime path non-zero'
    Assert-Equal ([IO.File]::ReadAllText($realRuntimeTarget)) 'entry-foreign-nr' 'missing runtime path must leave mock OBS runtime untouched'
    Write-Host 'PASS real installer CLI rejected third hash and missing path non-zero with mock OBS untouched'

    Run-Installer $false
    Put (Join-Path $packagePayload $rel) 'entry-v2'
    Write-Manifest; Run-Installer $false
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-v2' 'real reinstall must upgrade an unchanged owned file'
    Put (Join-Path $packagePayload $rel) 'entry-v3'
    Write-Manifest; Run-Installer $true
    Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-foreign' 'real entry point must restore original across upgrades'
    Put (Join-Path $realObs $rel) 'entry-v3'
    Run-Installer $false
    foreach ($attempt in 1..2) {
        $output = & (Join-Path $package 'uninstall.bat') -ObsDir $realObs -StateDir $realState -Lang en -Yes -NoPause | Out-String
        if ($LASTEXITCODE -ne 0) { throw "uninstall wrapper failed: $LASTEXITCODE`n$output" }
        Assert-Equal ([IO.File]::ReadAllText((Join-Path $realObs $rel))) 'entry-v3' "unmanaged identical bytes must survive uninstall $attempt"
    }
    Write-Host 'PASS release installer ownership'
} finally {
    if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
}
