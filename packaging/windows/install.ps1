# SPDX-License-Identifier: GPL-3.0-only
# OBS Native NR installer and uninstaller (Windows PowerShell 5.1 or later).
# install.bat and uninstall.bat in the release zip run this script.
[CmdletBinding()]
param(
    [string]$ObsDir = '',
    [ValidateSet('', 'ko', 'en')][string]$Lang = '',
    [string]$Runtime = '',
    [string]$SrRuntime = '',
    [string]$VsrRuntime = '',
    [string]$VfgRuntimeDir = '',
    [string]$DmlSourceDir = '',
    [string]$VfgDmlSourceDir = '',
    [string]$VfgModelFile = '',
    [string]$VfgWhlPath = '',
    [string]$DmlNupkgPath = '',
    [string]$OrtNupkgPath = '',
    [string]$XeSsRuntimeDir = '',
    [string]$XeSsSdkZip = '',
    [string]$StageCleanupDir = '',
    [switch]$RuntimeDecided,
    [switch]$DownloadOptional,
    [switch]$SkipOptional,
    [switch]$InstallDml,
    [switch]$InstallXeFg,
    [switch]$Uninstall,
    [switch]$Yes,
    [switch]$NoPause,
    [string]$StateDir = ''
)
$ErrorActionPreference = 'Stop'
$Version = '0.4.0'
$RuntimeRel = 'bin\64bit\nvngx_dlssnr.dll'
function Get-AllowedRuntimeShas {
    return @{
        'e67dee209320cdafe0e93e45675d7aa34323a53acc57a72b2e40a181581c989a' = '310.8.0.0'
        'cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed' = '310.9.16.0 (Model B)'
    }
}
$SrRel = 'bin\64bit\dlss\nvngx_dlss.dll'
$SrUrl = 'https://raw.githubusercontent.com/NVIDIA/DLSS/374959484e79a640feaba44c93ac8cfb0a03f5b5/lib/Windows_x86_64/rel/nvngx_dlss.dll'
$SrSha = '3975567b8943c53acce397f2b72380092f84f162d00b0d2c7d08a1025c563983'
$VfgDirRel = 'bin\64bit\nvidia-vfg'
$VfgDlls = @('cudart64_12.dll', 'NVCVImage.dll', 'nvngxruntime.dll', 'NVVideoEffects.dll', 'nvVFXVideoFrameGeneration.dll')
$VfgWhlUrl = 'https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp311-cp311-win_amd64.whl'
$VfgWhlSha = '5aaf6a42bc6b6dbbf52fcb714194c994a6893cbbf7ada38bc2165a1f83e4a6fc'
$DefaultObs = 'C:\Program Files\obs-studio'
$Payload = Join-Path (Split-Path -Parent $PSScriptRoot) 'files'
if (-not $StateDir) { $StateDir = Join-Path $env:LOCALAPPDATA 'obs-nr-native-filter' }
try { [Console]::OutputEncoding = [Text.Encoding]::UTF8 } catch {}
try { $Host.UI.RawUI.WindowTitle = "OBS Native NR $Version" } catch {}

$Text = @{
    ko = @{
        title      = 'OBS Native NR {0} 설치'
        titleU     = 'OBS Native NR {0} 제거'
        sPayload   = '설치 파일 확인'
        sObs       = 'OBS 찾기'
        sRuntime   = 'NR 모델 파일 확인'
        sOpt       = '선택 확장 런타임 (DLSS 4.5 SR · NVIDIA VFG · Intel XeSS 3.0.2)'
        sCopy      = '파일 복사'
        sRemove    = '파일 제거'
        payloadBad = '설치 파일이 빠졌거나 손상됐습니다: {0}. 릴리즈 zip을 다시 받아 전부 풀어 주세요.'
        payloadOk  = '설치 파일 {0}개 확인'
        obsFound   = 'OBS 폴더: {0}'
        obsConfirm = '이 OBS에 진행할까요? (Y/n)'
        obsMany    = 'OBS가 여러 곳에 있습니다. 번호를 고르세요:'
        obsAsk     = 'OBS 폴더 경로 (취소는 그냥 Enter)'
        obsNone    = 'OBS 폴더를 찾지 못했습니다.'
        obsInvalid = '이 폴더에는 bin\64bit\obs64.exe가 없습니다: {0}'
        obsVersion = 'OBS 버전 {0}'
        obsOld     = '주의: 이 플러그인은 OBS 32용입니다. 지금 OBS({0})에서는 동작하지 않을 수 있습니다.'
        obsRunning = 'OBS가 실행 중입니다. OBS를 완전히 종료한 뒤 Enter를 누르세요 (취소: Ctrl+C).'
        obsRunStop = 'OBS가 실행 중이라 중단합니다. OBS를 끄고 다시 실행하세요.'
        admin      = '관리자 권한이 필요합니다. 권한 확인 창에서 [예]를 눌러 주세요.'
        adminFail  = '관리자 권한을 받지 못해 중단했습니다.'
        adminDone  = '관리자 창에서 진행했습니다. 결과는 그 창에 표시됐습니다 (종료 코드 {0}).'
        rtOk       = '확인됨 ({1}): {0}'
        rtBundled  = '동봉된 NR 모델({1})을 확인했습니다. 설치합니다: {0}'
        rtLocal    = '로컬 Veyra NR 모델({0})을 재사용합니다: {1}'
        rtMissing  = 'OBS에 NR 모델 파일(nvngx_dlssnr.dll)이 없습니다.'
        rtWrong    = 'OBS에 있는 nvngx_dlssnr.dll은 이 필터가 받는 판이 아닙니다 (SHA-256 {0}…). 이대로는 NR이 동작하지 않습니다.'
        rtNeed     = 'Native NR용 모델: nvngx_dlssnr.dll 310.8.0.0 (SHA-256 e67dee20…c989a) 또는 310.9.16.0 Model B (SHA-256 cdfa6c1e…bf3ed) (이 경량 패키지에는 없음). 독립 CAS에는 필요하지 않습니다.'
        rtAsk      = 'nvngx_dlssnr.dll을 끌어놓고 Enter (건너뛰기: 그냥 Enter)'
        rtNotFound = '파일이 없습니다: {0}'
        rtBadHash  = '이 파일은 허용된 판이 아닙니다 (SHA-256 {0}…). 310.8.0.0 또는 310.9.16.0 Model B만 사용할 수 있습니다.'
        rtWillCopy = '이 파일을 OBS 폴더에 넣습니다 ({1}): {0}'
        rtCopied   = 'NR 모델 파일을 넣었습니다: {0}'
        rtSkipped  = 'NR 모델 파일 없이 계속합니다. 나중에 여기에 넣어 주세요: {0}'
        srOk       = 'DLSS 4.5 SR 런타임 확인됨: {0}'
        srPrompt   = '공식 DLSS 4.5 SR (1440p/4K, 약 56 MB) 설치? (Y/n)'
        srDown     = 'NVIDIA 공식 GitHub에서 nvngx_dlss.dll을 내려받는 중...'
        srSigOk    = 'NVIDIA 공식 서명 확인됨: nvngx_dlss.dll'
        srFail     = 'DLSS 4.5 SR 자동 설치 건너뜀({0}). 없어도 이중선형+CAS 업스케일은 동작합니다.'
        srCopied   = 'DLSS 4.5 SR 런타임을 넣었습니다: {0}'
        vfgOk      = 'NVIDIA VFG 런타임 확인됨: {0}'
        vfgLocal   = '로컬 Veyra의 공식 NVIDIA VFG DLL 5개를 재사용합니다.'
        vfgPrompt  = '공식 NVIDIA VFG (RTX 40/50, 2x~4x, 약 415 MB) 설치? (Y/n)'
        vfgDown    = 'NVIDIA 공식 PyPI에서 nvidia-vfx 0.2.0.0을 내려받는 중 (약 415 MB)...'
        vfgVerify  = 'wheel SHA-256 검증 및 VFG DLL 5개 추출 중...'
        vfgFail    = 'NVIDIA VFG 자동 설치 건너뜀({0}). NR/업스케일 필터는 정상 동작합니다.'
        vfgCopied  = 'NVIDIA VFG 런타임(5개 DLL)을 넣었습니다: {0}'
        xefgPrompt = '공식 Intel XeSS 3.0.2 프레임 생성 런타임(libxess_fg.dll + libxell.dll)을 설치할까요? (Y/n)'
        xefgDown   = 'Intel 공식 GitHub에서 XeSS_SDK_3.0.2.zip을 내려받는 중...'
        xefgVerify = 'XeSS SDK SHA-256, Intel 서명, DLL 해시를 확인하고 압축을 푸는 중...'
        xefgLocal  = '검증된 XeSS 3.0.2 런타임을 재사용합니다: {0}'
        xefgOk     = 'XeSS 3.0.2 런타임 확인됨: {0}'
        xefgFail   = 'XeSS 설치 건너뜀({0}). XeFG는 1x로 동작하며 NR과 업스케일은 정상입니다.'
        dmlPrompt  = 'DirectML 1.15.4 + ONNX Runtime 1.24.4 + 단독 VFG 모델(nvVFXVideoFrameGeneration.dll)을 설치할까요? (Y/n)'
        dmlDown    = 'DirectML 1.15.4 / ONNX Runtime DirectML 1.24.4 패키지를 내려받는 중...'
        dmlVerify  = 'DirectML / ORT / 단독 VFG 모델 SHA-256과 서명을 확인하는 중...'
        dmlLocal   = '검증된 DirectML VFG 런타임을 재사용합니다: {0}'
        dmlOk      = 'DirectML VFG 런타임 확인됨: {0}'
        dmlFail    = 'DirectML VFG 설치 건너뜀({0}).'
        vsrOk      = 'NVIDIA VSR 런타임 확인됨: {0}'
        vsrFail    = 'NVIDIA VSR 설치 건너뜀({0}).'
        backup     = '백업: {0}'
        copy       = '설치: {0}'
        verifyFail = '복사한 파일 확인에 실패했습니다: {0}'
        rolledBack = '설치를 되돌렸습니다.'
        done       = '설치 완료'
        next1      = '1. OBS를 실행합니다.'
          next2      = '2. 소스 우클릭 > 필터 > 효과 필터 [+] > 영상 업스케일 및 프레임 생성. 속성에서 업스케일 및 선명화를 켜세요.'
         next3      = '3. 모델을 설치했다면 Native NR도 사용할 수 있습니다. NVIDIA VFG는 해당 효과에서 엽니다.'
         pathNote   = '효과가 모델과 선택 런타임을 자동으로 찾습니다. OBS 효과에서 경로를 설정할 필요가 없습니다.'
        uninstHint = '제거하려면 이 폴더의 uninstall.bat을 실행하세요.'
        uNoState   = '설치 기록이 없어 파일을 변경하지 않습니다.'
        uRemoved   = '삭제: {0}'
        uChanged   = '남겨 둠 (설치 뒤 바뀐 파일): {0}'
        uRestored  = '복원: {0}'
        uDone      = '제거 완료'
        cancelled  = '취소했습니다.'
        error      = '오류: {0}'
        log        = '기록 파일: {0}'
        pause      = 'Enter를 누르면 창이 닫힙니다'
    }
    en = @{
        title      = 'OBS Native NR {0} setup'
        titleU     = 'OBS Native NR {0} uninstall'
        sPayload   = 'Checking package files'
        sObs       = 'Finding OBS'
        sRuntime   = 'Checking the NR model file'
        sOpt       = 'Optional runtimes (DLSS 4.5 SR, NVIDIA VFG & Intel XeSS 3.0.2)'
        sCopy      = 'Copying files'
        sRemove    = 'Removing files'
        payloadBad = 'A package file is missing or damaged: {0}. Download the release zip again and extract all of it.'
        payloadOk  = '{0} package files OK'
        obsFound   = 'OBS folder: {0}'
        obsConfirm = 'Use this OBS? (Y/n)'
        obsMany    = 'Found more than one OBS. Pick a number:'
        obsAsk     = 'Type the OBS install folder (for example C:\Program Files\obs-studio). Enter alone cancels'
        obsNone    = 'Could not find an OBS folder.'
        obsInvalid = 'No bin\64bit\obs64.exe in this folder: {0}'
        obsVersion = 'OBS version {0}'
        obsOld     = 'Note: this plugin is built for OBS 32. It may not load in OBS {0}.'
        obsRunning = 'OBS is running. Close OBS completely, then press Enter (Ctrl+C cancels).'
        obsRunStop = 'OBS is running, stopping here. Close OBS and run this again.'
        admin      = 'Admin rights are needed. Choose Yes in the Windows prompt.'
        adminFail  = 'Did not get admin rights, stopped.'
        adminDone  = 'Finished in the admin window, which showed the result (exit code {0}).'
        rtOk       = 'OK ({1}): {0}'
        rtBundled  = 'Bundled NR model verified ({1}), installing: {0}'
        rtLocal    = 'Reusing local Veyra NR model ({0}): {1}'
        rtMissing  = 'The NR model file (nvngx_dlssnr.dll) is not in this OBS.'
        rtWrong    = 'The nvngx_dlssnr.dll in this OBS is a different build (SHA-256 {0}...). NR will not run with it.'
        rtNeed     = 'Native NR model: nvngx_dlssnr.dll 310.8.0.0 (SHA-256 e67dee20...c989a) or 310.9.16.0 Model B (SHA-256 cdfa6c1e...bf3ed) (not bundled in this lightweight package). Standalone CAS does not need it.'
        rtAsk      = 'Drag your nvngx_dlssnr.dll into this window and press Enter (Enter alone skips)'
        rtNotFound = 'File not found: {0}'
        rtBadHash  = 'That file is not an allowed build (SHA-256 {0}...). Expected 310.8.0.0 or 310.9.16.0 Model B.'
        rtWillCopy = 'Will copy this file into OBS ({1}): {0}'
        rtCopied   = 'NR model file copied: {0}'
        rtSkipped  = 'Continuing without the NR model file. Put it here later: {0}'
        srOk       = 'DLSS 4.5 SR runtime OK: {0}'
        srPrompt   = 'Download official nvngx_dlss.dll (~56 MB) from NVIDIA GitHub for 1440p/4K DLSS 4.5 SR? (Y/n)'
        srDown     = 'Downloading official nvngx_dlss.dll from NVIDIA GitHub...'
        srSigOk    = 'Verified NVIDIA signature on nvngx_dlss.dll'
        srFail     = 'Skipped DLSS 4.5 SR download ({0}). Bilinear+CAS upscaling still works.'
        srCopied   = 'DLSS 4.5 SR runtime copied: {0}'
        vfgOk      = 'NVIDIA VFG runtime OK: {0}'
        vfgLocal   = 'Reusing 5 NVIDIA-signed VFG DLLs from local Veyra install.'
        vfgPrompt  = 'Download official NVIDIA VFG runtime (extracts 5 signed DLLs from ~415 MB pypi.nvidia.com wheel, RTX 40/50 preview)? (Y/n)'
        vfgDown    = 'Downloading nvidia-vfx 0.2.0.0 from pypi.nvidia.com (~415 MB)...'
        vfgVerify  = 'Verifying wheel SHA-256 and extracting 5 VFG DLLs...'
        vfgFail    = 'Skipped NVIDIA VFG download ({0}). Native NR and upscaling still work.'
        vfgCopied  = 'NVIDIA VFG runtime (5 DLLs) copied: {0}'
        xefgPrompt = 'Install the official Intel XeSS 3.0.2 frame generation runtime (libxess_fg.dll + libxell.dll)? (Y/n)'
        xefgDown   = 'Downloading XeSS_SDK_3.0.2.zip from Intel GitHub...'
        xefgVerify = 'Verifying the XeSS SDK SHA-256, Intel signature, and DLL hashes, then extracting...'
        xefgLocal  = 'Reusing the verified XeSS 3.0.2 runtime: {0}'
        xefgOk     = 'XeSS 3.0.2 runtime OK: {0}'
        xefgFail   = 'Skipped the XeSS install ({0}). XeFG stays at 1x; NR and upscaling still work.'
        dmlPrompt  = 'Install DirectML 1.15.4 + ONNX Runtime 1.24.4 + standalone VFG model (nvVFXVideoFrameGeneration.dll)? (Y/n)'
        dmlDown    = 'Downloading DirectML 1.15.4 / ONNX Runtime DirectML 1.24.4 packages...'
        dmlVerify  = 'Verifying DirectML / ORT / standalone VFG model SHA-256 and signatures...'
        dmlLocal   = 'Reusing verified DirectML VFG runtime: {0}'
        dmlOk      = 'DirectML VFG runtime OK: {0}'
        dmlFail    = 'Skipped DirectML VFG install ({0}).'
        vsrOk      = 'NVIDIA VSR runtime OK: {0}'
        vsrFail    = 'Skipped NVIDIA VSR install ({0}).'
        backup     = 'Backup: {0}'
        copy       = 'Installed: {0}'
        verifyFail = 'Check failed after copying: {0}'
        rolledBack = 'The install was rolled back.'
        done       = 'Install complete'
        next1      = '1. Start OBS.'
          next2      = '2. Right-click a source > Filters > Effect Filters [+] > Video Upscale & Frame Generation. Turn on Upscale & Sharpen in its settings.'
         next3      = '3. If you installed the model, you can also use Native NR. Open NVIDIA VFG from its own filter.'
         pathNote   = 'Filters find the installed model and optional runtimes automatically. No path setup in OBS is required.'
        uninstHint = 'To uninstall, run uninstall.bat in this folder.'
        uNoState   = 'No install record; leaving files unchanged.'
        uRemoved   = 'Removed: {0}'
        uChanged   = 'Left in place (changed after install): {0}'
        uRestored  = 'Restored: {0}'
        uDone      = 'Uninstall complete'
        cancelled  = 'Cancelled.'
        error      = 'Error: {0}'
        log        = 'Log file: {0}'
        pause      = 'Press Enter to close'
    }
}

function T([string]$Key, [object[]]$Arg = @()) {
    if (-not $Text -or -not $script:L -or -not $Text.ContainsKey($script:L)) {
        if ($Arg.Count) { return "$Key ($($Arg -join ', '))" }
        return $Key
    }
    $s = $Text[$script:L][$Key]
    if ($Arg.Count) { $s = $s -f $Arg }
    return $s
}
function Show-Screen([string]$Heading) {
    if (-not $script:SingleScreen) { return }
    try { [Console]::Clear() }
    catch { $script:SingleScreen = $false; return }
    if ($Heading) {
        $script:LogDetails.Add($Heading)
        Write-Host $Heading -ForegroundColor Cyan
        Write-Host ''
    }
}
function Format-Console([string]$Message) {
    try {
        $width = [Math]::Max(20, [Console]::BufferWidth - 3)
        if ($Host.UI.RawUI.LengthInBufferCells($Message) -le $width) { return $Message }
    } catch { return $Message }
    $line = ''
    $lines = foreach ($word in ($Message -split '\s+')) {
        $candidate = if ($line) { "$line $word" } else { $word }
        if ($line -and $Host.UI.RawUI.LengthInBufferCells($candidate) -gt $width) {
            $line
            $line = $word
        } else { $line = $candidate }
    }
    return (@($lines) + $line) -join "`n"
}
function Say([string]$Key, [object[]]$Arg = @(), [string]$Color = 'Gray') {
    $message = T $Key $Arg
    if ($Key -in 'copy','backup','error','srFail','vfgFail','xefgFail','dmlFail','vsrFail' -or $script:SingleScreen) { $script:LogDetails.Add($message) }
    $status = switch ($Key) {
        {$_ -in 'done','uDone','payloadOk','rtOk','rtBundled','rtLocal','srOk','vfgOk','vfgLocal','srSigOk','xefgOk','xefgLocal','dmlOk','dmlLocal','vsrOk','uRestored'} { 'OK' }
        {$_ -in 'rtSkipped','srFail','vfgFail','xefgFail','dmlFail','vsrFail','uChanged','cancelled','uNoState'} { '-' }
        {$_ -in 'error','adminFail','obsInvalid','obsOld','obsRunning','rtWrong','rtNotFound','rtBadHash','rolledBack'} { '!' }
        {$_ -in 'admin','srDown','vfgDown','vfgVerify','xefgDown','xefgVerify','dmlDown','dmlVerify','rtWillCopy'} { '>' }
    }
    if ($Key -in 'copy','backup') { return }
    $ko = $script:L -eq 'ko'
    switch ($Key) {
        'rtSkipped' { $message = if ($ko) {'NR 모델 건너뜀'} else {'NR model skipped'} }
        'rtNeed' { $message = if ($ko) {'Native NR 모델: 310.8.0.0 또는 310.9.16.0 Model B (이 ZIP 미포함)'} else {'Native NR model: 310.8.0.0 or 310.9.16.0 Model B (not in this ZIP)'} }
        'srFail' { $message = if ($ko) {'DLSS 설치 건너뜀. 이중선형과 CAS는 사용 가능.'} else {'DLSS skipped. Bilinear and CAS still work.'} }
        'vfgFail' { $message = if ($ko) {'VFG 설치 건너뜀. NR과 업스케일은 사용 가능.'} else {'VFG skipped. NR and upscale still work.'} }
        'error' {
            if (-not $script:SingleScreen) { break }
            $reason = [string]$Arg[0]
            if ($reason.StartsWith((T 'payloadBad').Split('{')[0])) {
                $message = if ($ko) {'설치 파일이 없거나 손상됐습니다.'} else {'An installer file is missing or damaged.'}
                $advice = if ($ko) {'다음: ZIP을 다시 받아 새 폴더에 전부 풀어 주세요.'} else {'Next: Download the ZIP again and extract all files to a new folder.'}
            } elseif ($reason -eq (T 'obsRunStop')) {
                $message = if ($ko) {'OBS가 실행 중입니다.'} else {'OBS is running.'}
                $advice = if ($ko) {'다음: OBS를 완전히 닫고 다시 실행하세요.'} else {'Next: Close OBS completely and rerun the installer.'}
            } elseif ($reason.StartsWith((T 'obsInvalid').Split('{')[0])) {
                $message = if ($ko) {'선택한 폴더에 OBS가 없습니다.'} else {'OBS was not found in the selected folder.'}
                $advice = if ($ko) {'다음: obs64.exe가 있는 OBS 설치 폴더를 확인하세요.'} else {'Next: Check the OBS installation folder for obs64.exe.'}
            } else {
                $message = if ($ko) {'작업을 완료하지 못했습니다.'} else {'The operation could not finish.'}
                $advice = if ($ko) {'다음: 로그에서 원인을 확인하세요.'} else {'Next: Check the log for the cause.'}
            }
        }
    }
    if ($status) { $message = "[$status] $message" }
    Write-Host (Format-Console $message) -ForegroundColor $Color
    if ($Key -eq 'error' -and $script:SingleScreen) {
        Write-Host (Format-Console $advice) -ForegroundColor Gray
    }
}
function Write-Title([string]$Line) {
    Write-Host $Line -ForegroundColor Cyan
}
function Write-Step([int]$N, [int]$Total, [string]$Label) {
    Write-Host (Format-Console ('[>] {0}/{1} {2}' -f $N, $Total, $Label)) -ForegroundColor Cyan
}
function Get-Sha([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}
function Get-FullPath([string]$Path) {
    return [IO.Path]::GetFullPath(($Path.Trim().Trim('"') -replace '/', '\')).TrimEnd('\')
}
function Get-OptVar([string]$Name, $Default = '') {
    $v = Get-Variable -Name $Name -ErrorAction SilentlyContinue
    if ($v) { return $v.Value }
    return $Default
}
function Get-PackagePaths {
    # Required payload only. Optional runtimes (SR, VSR, VFG, VFG-DML, XeSS) use
    # their own allowlists; receipt paths come from Get-DmlPaths / Get-VsrPaths / Get-XeFgPaths.
    return @(
        'obs-plugins\64bit\obs-nr-filter.dll', 'bin\64bit\obs-nr-fg-presenter.exe',
        'data\obs-plugins\obs-nr-filter\locale\en-US.ini', 'data\obs-plugins\obs-nr-filter\locale\ko-KR.ini',
        'bin\64bit\nr_codec.dxil', 'bin\64bit\nr_color.dxil', 'bin\64bit\nr_guides.cso',
        'bin\64bit\nr_stabilize.dxil', 'bin\64bit\nr_cas.dxil', 'bin\64bit\nr_obs_analysis.cso',
        'bin\64bit\nr_interop_vertex.cso', 'bin\64bit\nr_interop_pixel.cso',
        'bin\64bit\NrResidualComposite.dxil', 'bin\64bit\ParityEncode.dxil', 'bin\64bit\ParityDecode.dxil',
        'bin\64bit\NrDownsampleEncode.dxil', 'bin\64bit\NrDownsampleEncode2x.dxil', 'bin\64bit\NrTemporal.dxil',
        'bin\64bit\NrTemporalReduce.dxil', 'bin\64bit\NrHold.dxil', 'bin\64bit\NrReuseCompose.dxil',
        'bin\64bit\NrReuseWarp.dxil', 'bin\64bit\NisSdr.dxil', 'bin\64bit\NisSdrFp16.dxil',
        'bin\64bit\NisHdr.dxil', 'bin\64bit\NisHdrFp16.dxil', 'bin\64bit\ScaleBlit.dxil',
        'bin\64bit\SmartSrProbeReduce.dxil', 'bin\64bit\SmartSrProbeResidual.dxil', 'bin\64bit\SmartSrReduce.dxil',
        'bin\64bit\HdrVideoSrRestore.dxil', 'bin\64bit\Lanczos2Reduce.dxil'
    )
}
function Test-PackagePath([string]$Relative) {
    return $Relative -in (Get-PackagePaths) -or $Relative -eq $RuntimeRel
}
function Assert-ReceiptFile([string]$Relative, [string]$Backup) {
    $allowed = (Test-PackagePath $Relative) -or $Relative -in @($RuntimeRel, $SrRel) -or
        $Relative -in (Get-VsrPaths) -or
        $Relative -in (Get-DmlPaths) -or
        $Relative -in (Get-XeFgPaths) -or
        $Relative -in @($VfgDlls | ForEach-Object { "$VfgDirRel\$_" })
    if (-not $allowed) { throw 'Invalid installer receipt path' }
    if ($Backup) {
        $root = [regex]::Escape((Get-FullPath $StateDir))
        $suffix = [regex]::Escape($Relative)
        if ((Get-FullPath $Backup) -notmatch "^$root\\backup-(?:[0-9a-f]{32}|\d{8}-\d{6})\\$suffix$") {
            throw 'Invalid installer backup path'
        }
    }
}
function Assert-NoReparsePath([string]$Root, [string]$Relative, [string]$Failure) {
    $rootItem = Get-Item -LiteralPath $Root -Force -ErrorAction SilentlyContinue
    if ($rootItem -and ($rootItem.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw $Failure }
    $path = $Root
    foreach ($component in $Relative.Split('\')) {
        $path = Join-Path $path $component
        $item = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
        if ($item -and ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw $Failure }
    }
}
function Assert-XeFgPath([string]$Root, [string]$Relative) {
    Assert-NoReparsePath $Root $Relative 'XeSS runtime path must not contain a reparse point'
}
function Assert-DmlPath([string]$Root, [string]$Relative) {
    Assert-NoReparsePath $Root $Relative 'DirectML runtime path must not contain a reparse point'
}
function Assert-VsrPath([string]$Root, [string]$Relative) {
    Assert-NoReparsePath $Root $Relative 'VSR runtime path must not contain a reparse point'
}
function Assert-ReceiptReparsePaths([string]$Dir, [string]$Relative, [string]$Backup = '') {
    $xefg = Get-XeFgSpec
    $dml = Get-DmlSpec
    $vsrPaths = Get-VsrPaths
    $backupRelative = if ($Backup) { (Get-FullPath $Backup).Substring((Get-FullPath $StateDir).Length + 1) } else { '' }
    if ($Relative -like "$($xefg.DirRel)\*") {
        Assert-XeFgPath $Dir $Relative
        if ($backupRelative) { Assert-XeFgPath $StateDir $backupRelative }
        return
    }
    if ($Relative -like "$($dml.DirRel)\*") {
        Assert-DmlPath $Dir $Relative
        if ($backupRelative) { Assert-DmlPath $StateDir $backupRelative }
        return
    }
    if ($Relative -in $vsrPaths) {
        Assert-VsrPath $Dir $Relative
        if ($backupRelative) { Assert-VsrPath $StateDir $backupRelative }
        return
    }
    $failure = 'Installer path must not contain a reparse point'
    Assert-NoReparsePath $Dir $Relative $failure
    if ($backupRelative) { Assert-NoReparsePath $StateDir $backupRelative $failure }
}
function Get-GpuAdapterVendors {
    $vendors = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    try {
        foreach ($gpu in @(Get-CimInstance Win32_VideoController -ErrorAction Stop)) {
            $pnp = [string]$gpu.PNPDeviceID
            if ($pnp -match 'VEN_([0-9A-Fa-f]{4})') { [void]$vendors.Add($Matches[1].ToUpperInvariant()) }
        }
    } catch {}
    return @($vendors)
}
function Assert-DmlAdapterSupported {
    $vendors = @(Get-GpuAdapterVendors)
    if (-not ($vendors -contains '10DE' -or $vendors -contains '1002')) {
        throw 'VFG DirectML requires a supported NVIDIA or AMD GPU adapter'
    }
}
function Assert-NvidiaAdapterSupported([string]$Feature = 'NVIDIA VSR') {
    $vendors = @(Get-GpuAdapterVendors)
    if (-not ($vendors -contains '10DE')) {
        throw "$Feature requires an NVIDIA GPU adapter"
    }
}
function Get-VsrSpec {
    return @{
        DirRel = 'bin\64bit\vsr'
        Rel    = 'bin\64bit\vsr\nvngx_vsr.dll'
        AltRel = 'bin\64bit\nvngx_vsr.dll'
        Sha    = '0cc98643a76c05ca6d73ec81a898d545b18e5c080667d72854a1bfaebd56e1ed'
    }
}
function Get-VsrPaths {
    $spec = Get-VsrSpec
    return @($spec.Rel, $spec.AltRel)
}
function Test-VsrFile([string]$Path) {
    if (-not $Path -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    $spec = Get-VsrSpec
    if ((Get-Sha $Path) -ne $spec.Sha) { return $false }
    return (Test-NvidiaSigned $Path)
}
function Get-DmlSpec {
    return @{
        DirRel = 'bin\64bit\vfg-dml'
        DmlUrl = 'https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg'
        DmlSha = '4e7cb7ddce8cf837a7a75dc029209b520ca0101470fcdf275c1f49736a3615b9'
        OrtUrl = 'https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg'
        OrtSha = '57e9f11b73437bef7a309496135d4c1f96b1a8e9ddba60013fa27bfc1d788681'
        DmlMembers = [ordered]@{
            'DirectML.dll' = 'bin/x64-win/DirectML.dll'
        }
        OrtMembers = [ordered]@{
            'onnxruntime.dll'                  = 'runtimes/win-x64/native/onnxruntime.dll'
            'onnxruntime_providers_shared.dll' = 'runtimes/win-x64/native/onnxruntime_providers_shared.dll'
        }
        MicrosoftDlls = [ordered]@{
            'DirectML.dll'                     = '9c9e6d822561c6c41b90e6994b3e8857cf1d66dbfb1e0c4c799c7c89b4e92da1'
            'onnxruntime.dll'                  = 'e7eedec6a6f26dc39dc948276a75ef6d2bee3fff944d874ceed0bbd3b97bff40'
            'onnxruntime_providers_shared.dll' = '265c8daf29637cb259cac8be9f08f2cd45f3883f0f0e4949cbfddd5b4cbec3b6'
        }
        ModelDll    = 'nvVFXVideoFrameGeneration.dll'
        ModelSha    = '270cf4fff9329908f9770d306cb51b910ee04323af5520cd02a98a2e22aba795'
        ModelMember = 'nvvfx/libs/nvVFXVideoFrameGeneration.dll'
    }
}
function Get-DmlPaths {
    $spec = Get-DmlSpec
    $paths = @($spec.MicrosoftDlls.Keys | ForEach-Object { "$($spec.DirRel)\$_" })
    return $paths + "$($spec.DirRel)\$($spec.ModelDll)"
}
function Test-DmlMicrosoftDlls([string]$Dir) {
    if (-not $Dir -or -not (Test-Path -LiteralPath $Dir -PathType Container)) { return $false }
    $spec = Get-DmlSpec
    foreach ($name in $spec.MicrosoftDlls.Keys) {
        $file = Join-Path $Dir $name
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return $false }
        if ((Get-Sha $file) -ne $spec.MicrosoftDlls[$name]) { return $false }
        if (-not (Test-MicrosoftSigned $file)) { return $false }
    }
    return $true
}
function Test-DmlModelFile([string]$Path) {
    if (-not $Path -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    $spec = Get-DmlSpec
    if ((Get-Sha $Path) -ne $spec.ModelSha) { return $false }
    return (Test-NvidiaSigned $Path)
}
function Test-DmlDir([string]$Dir) {
    if (-not (Test-DmlMicrosoftDlls $Dir)) { return $false }
    $spec = Get-DmlSpec
    return (Test-DmlModelFile (Join-Path $Dir $spec.ModelDll))
}
function Expand-PinnedArchiveMembers([string]$Archive, [System.Collections.IDictionary]$MemberToFile, [string]$Destination, [string]$Label) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($Archive)
    try {
        $found = @{}
        foreach ($entry in $zip.Entries) {
            if (-not $entry.Name) { continue }
            $name = Assert-ArchivePath $entry.FullName
            foreach ($member in @($MemberToFile.Keys)) {
                if ($name -ne $member) { continue }
                if ($found.ContainsKey($member)) { throw "Duplicate $Label archive member: $member" }
                $found[$member] = $entry
            }
        }
        foreach ($member in $MemberToFile.Keys) {
            if (-not $found.ContainsKey($member)) { throw "$Label archive is missing $member" }
            $target = Join-Path $Destination $MemberToFile[$member]
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
            [IO.Compression.ZipFileExtensions]::ExtractToFile($found[$member], $target, $true)
        }
    } finally { $zip.Dispose() }
}
function Resolve-StandaloneVfgModel([string]$Dir, [string]$StageDir, [string]$PreferredDir, [bool]$AllowDownload) {
    $spec = Get-DmlSpec
    $vfgModelFile = [string](Get-OptVar 'VfgModelFile' '')
    if ($vfgModelFile) {
        $p = Get-FullPath $vfgModelFile
        if (-not (Test-DmlModelFile $p)) { throw 'Standalone nvVFXVideoFrameGeneration.dll failed NVIDIA signature or pinned SHA-256 verification' }
        return $p
    }
    if ($PreferredDir) {
        $cand = Join-Path $PreferredDir $spec.ModelDll
        if (Test-Path -LiteralPath $cand -PathType Leaf) {
            if (-not (Test-DmlModelFile $cand)) { throw 'nvVFXVideoFrameGeneration.dll failed NVIDIA signature or pinned SHA-256 verification' }
            return $cand
        }
    }
    $vfgWhlPath = [string](Get-OptVar 'VfgWhlPath' '')
    if ($vfgWhlPath) {
        $whl = Get-FullPath $vfgWhlPath
        if (-not (Test-Path -LiteralPath $whl -PathType Leaf)) { throw "NVIDIA VFX wheel not found: $whl" }
        $whlSha = [string](Get-OptVar 'VfgWhlSha' '5aaf6a42bc6b6dbbf52fcb714194c994a6893cbbf7ada38bc2165a1f83e4a6fc')
        if ((Get-Sha $whl) -ne $whlSha) { throw 'wheel SHA-256 mismatch' }
        $modelOut = Join-Path $StageDir ('vfg-model-' + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Force -Path $modelOut | Out-Null
        Expand-PinnedArchiveMembers $whl ([ordered]@{ $spec.ModelMember = $spec.ModelDll }) $modelOut 'NVIDIA VFX wheel'
        $extracted = Join-Path $modelOut $spec.ModelDll
        if (-not (Test-DmlModelFile $extracted)) { throw 'Extracted nvVFXVideoFrameGeneration.dll failed NVIDIA signature or pinned SHA-256 verification' }
        return $extracted
    }
    foreach ($existing in @(
        (Join-Path $Dir "$($spec.DirRel)\$($spec.ModelDll)"),
        (Join-Path $Dir "$VfgDirRel\$($spec.ModelDll)")
    )) {
        if (Test-DmlModelFile $existing) { return $existing }
    }
    if (-not $AllowDownload) { return '' }
    $whlUrl = [string](Get-OptVar 'VfgWhlUrl' 'https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp311-cp311-win_amd64.whl')
    $whlSha = [string](Get-OptVar 'VfgWhlSha' '5aaf6a42bc6b6dbbf52fcb714194c994a6893cbbf7ada38bc2165a1f83e4a6fc')
    $whl = Join-Path $StageDir 'nvidia_vfx_model_only.whl'
    try {
        Get-HttpFile $whlUrl $whl
        if ((Get-Sha $whl) -ne $whlSha) { throw 'wheel SHA-256 mismatch' }
        $modelOut = Join-Path $StageDir ('vfg-model-' + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Force -Path $modelOut | Out-Null
        Expand-PinnedArchiveMembers $whl ([ordered]@{ $spec.ModelMember = $spec.ModelDll }) $modelOut 'NVIDIA VFX wheel'
        $extracted = Join-Path $modelOut $spec.ModelDll
        if (-not (Test-DmlModelFile $extracted)) { throw 'Extracted nvVFXVideoFrameGeneration.dll failed NVIDIA signature or pinned SHA-256 verification' }
        return $extracted
    } finally {
        Remove-Item -LiteralPath $whl -Force -ErrorAction SilentlyContinue
    }
}
function Resolve-DmlRuntime([string]$Dir, [string]$StageDir) {
    $spec = Get-DmlSpec
    $dmlSrcParam = [string](Get-OptVar 'DmlSourceDir' '')
    $vfgDmlSrcParam = [string](Get-OptVar 'VfgDmlSourceDir' '')
    $dmlPkgParam = [string](Get-OptVar 'DmlNupkgPath' '')
    $ortPkgParam = [string](Get-OptVar 'OrtNupkgPath' '')
    $vfgModelParam = [string](Get-OptVar 'VfgModelFile' '')
    $vfgWhlParam = [string](Get-OptVar 'VfgWhlPath' '')
    $installDmlFlag = [bool](Get-OptVar 'InstallDml' $false)
    if ($dmlSrcParam -and $vfgDmlSrcParam -and -not (Test-SamePath (Get-FullPath $dmlSrcParam) (Get-FullPath $vfgDmlSrcParam))) {
        throw 'Specify only one of -DmlSourceDir or -VfgDmlSourceDir'
    }
    $explicitDir = if ($vfgDmlSrcParam) { $vfgDmlSrcParam } else { $dmlSrcParam }
    if ($explicitDir) {
        Assert-DmlAdapterSupported
        $source = Get-FullPath $explicitDir
        if (-not (Test-Path -LiteralPath $source -PathType Container)) { throw "DirectML runtime directory not found: $source" }
        $item = Get-Item -LiteralPath $source -Force
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'DirectML runtime directory must not be a reparse point' }
        if (-not (Test-DmlMicrosoftDlls $source)) { throw 'DirectML runtime directory failed Microsoft signature or pinned SHA-256 verification' }
        $modelPath = Resolve-StandaloneVfgModel $Dir $StageDir $source ([bool]((Get-OptVar 'DownloadOptional' $false)))
        if (-not $modelPath) { throw 'DirectML runtime is missing verified nvVFXVideoFrameGeneration.dll' }
        $staged = Join-Path $StageDir ('vfg-dml-' + [guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Force -Path $staged | Out-Null
        foreach ($name in $spec.MicrosoftDlls.Keys) { Copy-Item -LiteralPath (Join-Path $source $name) -Destination (Join-Path $staged $name) -Force }
        Copy-Item -LiteralPath $modelPath -Destination (Join-Path $staged $spec.ModelDll) -Force
        Say 'dmlLocal' @($source) 'Green'
        return $staged
    }
    $required = [bool]($installDmlFlag -or $dmlPkgParam -or $ortPkgParam -or $vfgModelParam -or $vfgWhlParam)
    if (-not $required) {
        if ($SkipOptional -or $RuntimeDecided -or $Yes) { return '' }
        if (Test-DmlDir (Join-Path $Dir $spec.DirRel)) {
            Say 'dmlOk' @((Join-Path $Dir $spec.DirRel)) 'Green'
            return ''
        }
        $vendors = @(Get-GpuAdapterVendors)
        if (-not ($vendors -contains '10DE' -or $vendors -contains '1002')) { return '' }
        $prompt = T 'dmlPrompt'
        Show-Screen '[4/5] DirectML VFG'
        $ans = (Read-Host (Format-Console $prompt)).Trim()
        if ($ans -and $ans -notmatch '^(y|yes|ㅛ|예|네)$') { return '' }
    } elseif ($RuntimeDecided) {
        return ''
    }
    $extract = Join-Path $StageDir ('vfg-dml-pkg-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $extract | Out-Null
    try {
        Assert-DmlAdapterSupported
        $dmlPkg = $dmlPkgParam
        if ($dmlPkg) {
            if (-not (Test-Path -LiteralPath $dmlPkg -PathType Leaf)) { throw "DirectML package not found: $dmlPkg" }
        } else {
            $dmlPkg = Join-Path $StageDir 'microsoft.ai.directml.1.15.4.nupkg'
            Say 'dmlDown' @() 'Cyan'
            Get-HttpFile $spec.DmlUrl $dmlPkg
        }
        if ((Get-Sha $dmlPkg) -ne $spec.DmlSha) { throw 'DirectML 1.15.4 package SHA-256 mismatch' }
        $ortPkg = $ortPkgParam
        if ($ortPkg) {
            if (-not (Test-Path -LiteralPath $ortPkg -PathType Leaf)) { throw "ONNX Runtime DirectML package not found: $ortPkg" }
        } else {
            $ortPkg = Join-Path $StageDir 'microsoft.ml.onnxruntime.directml.1.24.4.nupkg'
            Get-HttpFile $spec.OrtUrl $ortPkg
        }
        if ((Get-Sha $ortPkg) -ne $spec.OrtSha) { throw 'ONNX Runtime DirectML 1.24.4 package SHA-256 mismatch' }
        Say 'dmlVerify' @() 'Cyan'
        $dmlMap = [ordered]@{}
        foreach ($name in $spec.DmlMembers.Keys) { $dmlMap[$spec.DmlMembers[$name]] = $name }
        Expand-PinnedArchiveMembers $dmlPkg $dmlMap $extract 'DirectML NuGet'
        $ortMap = [ordered]@{}
        foreach ($name in $spec.OrtMembers.Keys) { $ortMap[$spec.OrtMembers[$name]] = $name }
        Expand-PinnedArchiveMembers $ortPkg $ortMap $extract 'ONNX Runtime DirectML NuGet'
        if (-not (Test-DmlMicrosoftDlls $extract)) { throw 'Extracted DirectML / ORT DLLs failed Microsoft signature or pinned SHA-256 verification' }
        $allowModelDownload = [bool]((-not $dmlPkgParam -and -not $ortPkgParam) -or (Get-OptVar 'DownloadOptional' $false) -or $installDmlFlag)
        $modelPath = Resolve-StandaloneVfgModel $Dir $StageDir '' $allowModelDownload
        if (-not $modelPath) { throw 'DirectML runtime is missing verified nvVFXVideoFrameGeneration.dll' }
        Copy-Item -LiteralPath $modelPath -Destination (Join-Path $extract $spec.ModelDll) -Force
        Say 'dmlOk' @($extract) 'Green'
        return $extract
    } catch {
        if ($required) { throw }
        Say 'dmlFail' @($_.Exception.Message) 'Yellow'
        return ''
    }
}
function Resolve-VsrRuntime([string]$Dir) {
    $vsrParam = [string](Get-OptVar 'VsrRuntime' '')
    if (-not $vsrParam) { return '' }
    Assert-NvidiaAdapterSupported 'NVIDIA VSR'
    $p = Get-FullPath $vsrParam
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw "VSR runtime not found: $p" }
    $item = Get-Item -LiteralPath $p -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'VSR runtime path must not contain a reparse point' }
    if (-not (Test-VsrFile $p)) { throw 'VSR runtime failed NVIDIA signature or pinned SHA-256 verification' }
    Say 'vsrOk' @($p) 'Green'
    return $p
}
function Get-XeFgSpec {
    return @{
        DirRel  = 'bin\64bit\xess-fg'
        License = 'LICENSE.txt'
        Dlls    = [ordered]@{
            'libxess_fg.dll' = 'ec5e0c65e075570c6ede72618bb666d0be0c2e10b2ea9762c0fe8cb8e375ab27'
            'libxell.dll'    = 'd2030dcd694fda8f2ec7e044b13e6db8f0b56d4ba9113a5efad334e3f3ded8c7'
        }
        Members = [ordered]@{
            'libxess_fg.dll' = 'bin/libxess_fg.dll'
            'libxell.dll'    = 'bin/libxell.dll'
        }
        SdkUrl  = 'https://github.com/intel/xess/releases/download/v3.0.2/XeSS_SDK_3.0.2.zip'
        SdkSha  = '88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990'
    }
}
function Get-XeFgPaths {
    $spec = Get-XeFgSpec
    $paths = @($spec.Dlls.Keys | ForEach-Object { "$($spec.DirRel)\$_" })
    return $paths + "$($spec.DirRel)\$($spec.License)"
}
function Test-IntelSigned([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    try {
        $sig = Get-AuthenticodeSignature -LiteralPath $Path
        return $sig.Status -eq 'Valid' -and $sig.SignerCertificate -and
            ($sig.SignerCertificate.Subject -match '(?:^|,\s*)O=Intel Corporation(?:,|$)')
    } catch { return $false }
}
function Test-XeFgDir([string]$Dir) {
    if (-not $Dir -or -not (Test-Path -LiteralPath $Dir -PathType Container)) { return $false }
    $spec = Get-XeFgSpec
    foreach ($name in $spec.Dlls.Keys) {
        $file = Join-Path $Dir $name
        if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return $false }
        if ((Get-Sha $file) -ne $spec.Dlls[$name]) { return $false }
        if (-not (Test-IntelSigned $file)) { return $false }
    }
    return $true
}
function Expand-XeFgArchive([string]$Archive, [string]$Destination) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $spec = Get-XeFgSpec
    $wanted = [ordered]@{}
    foreach ($name in $spec.Dlls.Keys) { $wanted[$spec.Members[$name]] = $name }
    $wanted[$spec.License] = $spec.License
    $zip = [IO.Compression.ZipFile]::OpenRead($Archive)
    try {
        $found = @{}
        foreach ($entry in $zip.Entries) {
            if (-not $entry.Name) { continue }
            $name = Assert-ArchivePath $entry.FullName
            foreach ($member in @($wanted.Keys)) {
                if ($name -ne $member) { continue }
                if ($found.ContainsKey($member)) { throw "Duplicate XeSS SDK archive member: $member" }
                $found[$member] = $entry
            }
        }
        foreach ($member in $wanted.Keys) {
            if (-not $found.ContainsKey($member)) { throw "XeSS SDK archive is missing $member" }
            $target = Join-Path $Destination $wanted[$member]
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
            [IO.Compression.ZipFileExtensions]::ExtractToFile($found[$member], $target)
        }
    } finally { $zip.Dispose() }
}
function Resolve-XeFgRuntime([string]$Dir, [string]$StageDir) {
    $spec = Get-XeFgSpec
    if ($XeSsRuntimeDir) {
        $source = Get-FullPath $XeSsRuntimeDir
        if (-not (Test-Path -LiteralPath $source -PathType Container)) { throw "XeSS runtime directory not found: $source" }
        $item = Get-Item -LiteralPath $source -Force
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'XeSS runtime directory must not be a reparse point' }
        if (-not (Test-XeFgDir $source)) { throw 'XeSS runtime directory failed Intel signature or pinned SHA-256 verification' }
        if (-not (Test-Path -LiteralPath (Join-Path $source $spec.License) -PathType Leaf)) { throw "XeSS runtime directory is missing $($spec.License)" }
        Say 'xefgLocal' @($source) 'Green'
        return $source
    }
    $required = [bool]($InstallXeFg -or $XeSsSdkZip)
    if (-not $required) {
        if ($SkipOptional -or $RuntimeDecided -or $Yes) { return '' }
        $prompt = T 'xefgPrompt'
        Show-Screen $(if ($script:L -eq 'ko') {'[4/5] Intel XeSS 3.0.2'} else {'[4/5] Intel XeSS 3.0.2'})
        if ($script:SingleScreen) {
            if ($script:L -eq 'ko') {
                Write-Host '공식 Intel XeSS 3.0.2 · libxess_fg.dll + libxell.dll · 약 80 MB'
                $prompt = '[Y/Enter] 설치  [N] 건너뛰기'
            } else {
                Write-Host 'Official Intel XeSS 3.0.2 · libxess_fg.dll + libxell.dll · about 80 MB'
                $prompt = '[Y/Enter] Install  [N] Skip'
            }
            $script:LogDetails.Add((T 'xefgPrompt'))
        }
        $ans = (Read-Host (Format-Console $prompt)).Trim()
        if ($ans -and $ans -notmatch '^(y|yes|ㅛ|예|네)$') { return '' }
    } elseif ($RuntimeDecided) {
        # The elevated child received -InstallXeFg without a staged directory; never retry a download.
        return ''
    }
    $extract = Join-Path $StageDir ('xess-fg-sdk-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $extract | Out-Null
    $zip = $XeSsSdkZip
    try {
        if ($zip) {
            if (-not (Test-Path -LiteralPath $zip -PathType Leaf)) { throw "XeSS SDK archive not found: $zip" }
        } else {
            $zip = Join-Path $StageDir 'XeSS_SDK_3.0.2.zip'
            Show-Screen $(if ($script:L -eq 'ko') {'[4/5] Intel XeSS 3.0.2'} else {'[4/5] Intel XeSS 3.0.2'})
            Say 'xefgDown' @() 'Cyan'
            Get-HttpFile $spec.SdkUrl $zip
        }
        if ((Get-Sha $zip) -ne $spec.SdkSha) { throw 'XeSS SDK archive SHA-256 mismatch' }
        Say 'xefgVerify' @() 'Cyan'
        Expand-XeFgArchive $zip $extract
        foreach ($name in $spec.Dlls.Keys) {
            $file = Join-Path $extract $name
            if ((Get-Sha $file) -ne $spec.Dlls[$name]) { throw "XeSS runtime SHA-256 mismatch: $name" }
            if (-not (Test-IntelSigned $file)) { throw "XeSS runtime Intel signature verification failed: $name" }
        }
        if (-not (Test-Path -LiteralPath (Join-Path $extract $spec.License) -PathType Leaf)) { throw "XeSS SDK archive is missing $($spec.License)" }
        Say 'xefgOk' @($extract) 'Green'
        return $extract
    } catch {
        if ($required) { throw }
        Say 'xefgFail' @($_.Exception.Message) 'Yellow'
        return ''
    }
}
function Test-ObsDir([string]$Dir) {
    return [bool]($Dir -and (Test-Path -LiteralPath (Join-Path $Dir 'bin\64bit\obs64.exe') -PathType Leaf))
}
function Test-SamePath([string]$A, [string]$B) {
    return [string]::Equals($A.TrimEnd('\'), $B.TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
}
function Test-NvidiaSigned([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    try {
        $sig = Get-AuthenticodeSignature -LiteralPath $Path
        return $sig.Status -eq 'Valid' -and $sig.SignerCertificate -and ($sig.SignerCertificate.Subject -match 'NVIDIA Corporation')
    } catch { return $false }
}
function Test-MicrosoftSigned([string]$Path) {
    $sig = Get-AuthenticodeSignature -LiteralPath $Path
    return $sig.Status -eq 'Valid' -and $sig.SignerCertificate -and
        ($sig.SignerCertificate.Subject -match '(?:^|,\s*)O=Microsoft Corporation(?:,|$)')
}
function Test-VfgDir([string]$Dir) {
    if (-not $Dir -or -not (Test-Path -LiteralPath $Dir -PathType Container)) { return $false }
    foreach ($n in $VfgDlls) {
        if (-not (Test-NvidiaSigned (Join-Path $Dir $n))) { return $false }
    }
    return $true
}
function Get-HttpFile([string]$Url, [string]$Dest) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Dest) | Out-Null
    $curl = Get-Command curl.exe -ErrorAction SilentlyContinue
    if ($curl) {
        $curlArgs = @('-fsSL', '--retry', '2')
        if ($Url -match '\Ahttps://127\.0\.0\.1[:/]' -and $env:OBS_NR_CURL_CA_BUNDLE -and
            (Test-Path -LiteralPath $env:OBS_NR_CURL_CA_BUNDLE -PathType Leaf)) {
            $curlArgs += @('--cacert', $env:OBS_NR_CURL_CA_BUNDLE)
        }
        $curlArgs += @('-o', $Dest, $Url)
        & $curl.Source @curlArgs
        if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath $Dest -PathType Leaf)) { return }
    }
    Invoke-WebRequest -Uri $Url -OutFile $Dest -UseBasicParsing
}

function Get-Manifest {
    $file = Join-Path $Payload 'manifest.sha256'
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw (T 'payloadBad' @('files\manifest.sha256')) }
    $m = [ordered]@{}
    foreach ($line in [IO.File]::ReadAllLines($file)) {
        if ($line -notmatch '^([0-9a-f]{64})\s+(\S.*)$') { throw (T 'payloadBad' @('files\manifest.sha256')) }
        $hash = $Matches[1]
        $rel = $Matches[2].Trim()
        if (-not (Test-PackagePath $rel) -or $m.Contains($rel)) { throw (T 'payloadBad' @($rel)) }
        $m[$rel] = $hash
    }
    foreach ($rel in (Get-PackagePaths)) {
        $src = Join-Path $Payload $rel
        if (-not $m.Contains($rel) -or -not (Test-Path -LiteralPath $src -PathType Leaf) -or (Get-Sha $src) -ne $m[$rel]) {
            throw (T 'payloadBad' @($rel))
        }
    }
    if ($m.Contains($RuntimeRel)) {
        if (-not (Get-AllowedRuntimeShas).ContainsKey($m[$RuntimeRel])) { throw (T 'payloadBad' @($RuntimeRel)) }
        $src = Join-Path $Payload $RuntimeRel
        if (-not (Test-Path -LiteralPath $src -PathType Leaf) -or (Get-Sha $src) -ne $m[$RuntimeRel]) {
            throw (T 'payloadBad' @($RuntimeRel))
        }
    }
    $shaderDir = Join-Path $Payload 'bin\64bit'
    if (Test-Path -LiteralPath $shaderDir -PathType Container) {
        $known = @(Get-PackagePaths)
        foreach ($item in @(Get-ChildItem -LiteralPath $shaderDir -File -ErrorAction SilentlyContinue)) {
            if ($item.Extension -in @('.dxil', '.cso')) {
                $rel = "bin\64bit\$($item.Name)"
                if ($rel -notin $known) { throw (T 'payloadBad' @($rel)) }
            }
        }
    }
    return $m
}

function Find-ObsDirs {
    $candidates = New-Object System.Collections.Generic.List[string]
    foreach ($key in 'HKLM:\SOFTWARE\OBS Studio', 'HKLM:\SOFTWARE\WOW6432Node\OBS Studio', 'HKCU:\SOFTWARE\OBS Studio') {
        try { $v = (Get-ItemProperty -LiteralPath $key -ErrorAction Stop).'(default)'; if ($v) { $candidates.Add($v) } } catch {}
    }
    foreach ($key in 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio', 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio') {
        try {
            $p = Get-ItemProperty -LiteralPath $key -ErrorAction Stop
            if ($p.InstallLocation) { $candidates.Add($p.InstallLocation) }
            elseif ($p.UninstallString) { $candidates.Add((Split-Path -Parent ($p.UninstallString.Trim('"')))) }
        } catch {}
    }
    try {
        $steam = (Get-ItemProperty -LiteralPath 'HKCU:\Software\Valve\Steam' -ErrorAction Stop).SteamPath
        if ($steam) { $candidates.Add((Join-Path $steam 'steamapps\common\OBS Studio')) }
    } catch {}
    $candidates.Add($DefaultObs)
    $seen = @{}
    foreach ($c in $candidates) {
        try { $full = Get-FullPath $c } catch { continue }
        $k = $full.ToLowerInvariant()
        if ($seen.ContainsKey($k)) { continue }
        $seen[$k] = $true
        if (Test-ObsDir $full) { $full }
    }
}

function Select-Obs([string]$Hint) {
    if ($ObsDir) {
        $d = Get-FullPath $ObsDir
        if (-not (Test-ObsDir $d)) { throw (T 'obsInvalid' @($d)) }
        Say 'obsFound' @($d) 'Cyan'
        return $d
    }
    $list = @(if ($Hint) { $Hint } else { Find-ObsDirs })
    $heading = '[2/{0}] {1}' -f $(if ($Uninstall) {3} else {5}), (T 'sObs')
    if ($list.Count -eq 1) {
        Show-Screen $heading
        Say 'obsFound' @($list[0]) 'Cyan'
        if ($Yes) { return $list[0] }
        $a = (Read-Host (T 'obsConfirm')).Trim()
        if (-not $a -or $a -match '^(y|yes|ㅛ|예|네)$') { return $list[0] }
    } elseif ($list.Count -gt 1) {
        if ($Yes) { Say 'obsFound' @($list[0]) 'Cyan'; return $list[0] }
        Show-Screen $heading
        Say 'obsMany' @() 'Cyan'
        for ($i = 0; $i -lt $list.Count; $i++) { Write-Host ('  {0}) {1}' -f ($i + 1), $list[$i]) }
        $n = (Read-Host '>').Trim()
        if ($n -match '^\d+$' -and [int]$n -ge 1 -and [int]$n -le $list.Count) { return $list[[int]$n - 1] }
    } else {
        Say 'obsNone' @() 'Yellow'
        if ($Yes) { throw (T 'obsNone') }
    }
    Show-Screen $heading
    while ($true) {
        $p = (Read-Host (Format-Console (T 'obsAsk'))).Trim()
        if (-not $p) { throw 'cancel' }
        $d = Get-FullPath $p
        if (Test-ObsDir $d) { return $d }
        Show-Screen $heading
        Say 'obsInvalid' @($d) 'Red'
    }
}

function Show-ObsVersion([string]$Dir) {
    $v = ''
    try { $v = (Get-Item -LiteralPath (Join-Path $Dir 'bin\64bit\obs64.exe')).VersionInfo.ProductVersion } catch {}
    if ($v) {
        Say 'obsVersion' @($v) 'Gray'
        if ($v -notmatch '^32\.') { Say 'obsOld' @($v) 'Yellow' }
    }
}

# An OBS whose path cannot be read (for example one running as admin) counts as this OBS.
function Test-ObsRunning([string]$Dir) {
    $exe = Join-Path $Dir 'bin\64bit\obs64.exe'
    $presenter = Join-Path $Dir 'bin\64bit\obs-nr-fg-presenter.exe'
    foreach ($p in @(Get-Process -Name obs64, obs32, obs-nr-fg-presenter -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $p.Path } catch {}
        if (-not $path) {
            # Process.Path comes back empty under non-interactive hosts; WMI still
            # resolves the image path for the same user.
            try { $path = (Get-CimInstance Win32_Process -Filter ("ProcessId=" + $p.Id) -ErrorAction Stop).ExecutablePath } catch {}
        }
        if (-not $path -or (Test-SamePath $path $exe) -or (Test-SamePath $path $presenter)) { return $true }
    }
    return $false
}
function Wait-ObsClosed([string]$Dir) {
    while (Test-ObsRunning $Dir) {
        if ($Yes) { throw (T 'obsRunStop') }
        Show-Screen $(if ($script:L -eq 'ko') {'OBS 종료 대기'} else {'Waiting for OBS to close'})
        Say 'obsRunning' @() 'Yellow'
        [void](Read-Host)
    }
}

function Test-Writable([string]$Dir) {
    foreach ($sub in 'obs-plugins\64bit', 'bin\64bit') {
        $p = Join-Path $Dir $sub
        if (-not (Test-Path -LiteralPath $p)) { $p = $Dir }
        $probe = Join-Path $p ('.nr-write-test-' + [guid]::NewGuid().ToString('N'))
        try { [IO.File]::WriteAllText($probe, 'x'); [IO.File]::Delete($probe) } catch { return $false }
    }
    return $true
}

function Invoke-Elevated([string]$Dir, [string]$RuntimeSource, $Optional, [string]$StageDir) {
    Show-Screen $(if ($script:L -eq 'ko') {'관리자 권한'} else {'Administrator permission'})
    Say 'admin' @() 'Yellow'
    $quote = { param($s) '"' + $s + '"' }
    $argv = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (& $quote $PSCommandPath),
        '-ObsDir', (& $quote $Dir), '-Lang', $script:L, '-StateDir', (& $quote $StateDir), '-RuntimeDecided')
    if ($RuntimeSource) { $argv += @('-Runtime', (& $quote $RuntimeSource)) }
    if ($Optional.sr) { $argv += @('-SrRuntime', (& $quote $Optional.sr)) }
    if ($Optional.ContainsKey('vsr') -and $Optional['vsr']) { $argv += @('-VsrRuntime', (& $quote $Optional['vsr'])) }
    if ($Optional.vfg) { $argv += @('-VfgRuntimeDir', (& $quote $Optional.vfg)) }
    if ($Optional.ContainsKey('dml') -and $Optional['dml']) { $argv += @('-VfgDmlSourceDir', (& $quote $Optional['dml'])) }
    if ($Optional.xefg) { $argv += @('-XeSsRuntimeDir', (& $quote $Optional.xefg)) }
    if ($StageDir) { $argv += @('-StageCleanupDir', (& $quote $StageDir)) }
    if ((Get-OptVar 'InstallDml' $false)) { $argv += '-InstallDml' }
    if ($InstallXeFg) { $argv += '-InstallXeFg' }
    if ($Uninstall) { $argv += '-Uninstall' }
    if ($Yes) { $argv += '-Yes' }
    if ($NoPause) { $argv += '-NoPause' }
    try { $p = Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argv -Wait -PassThru }
    catch { Show-Screen ''; Say 'adminFail' @() 'Red'; return 1 }
    $script:Relaunched = $true
    Show-Screen ''
    Say 'adminDone' @($p.ExitCode) 'Gray'
    return $p.ExitCode
}

function Find-LocalVeyraNrRuntime {
    if (-not $env:LOCALAPPDATA) { return '' }
    $versionsDir = Join-Path $env:LOCALAPPDATA 'Programs\Veyra (NVIDIA)\versions'
    if (-not (Test-Path -LiteralPath $versionsDir -PathType Container)) { return '' }
    $targetSha = 'cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed'
    $candidates = Get-ChildItem -LiteralPath $versionsDir -Directory -ErrorAction SilentlyContinue |
        ForEach-Object {
            $parts = $_.Name.Split('.')
            if ($parts.Count -ge 1 -and $parts.Count -le 4 -and @($parts | Where-Object { $_ -notmatch '^\d+$' }).Count -eq 0) {
                $padded = [uint64[]]@(0, 0, 0, 0)
                for ($i = 0; $i -lt $parts.Count; $i++) { $padded[$i] = [uint64]$parts[$i] }
                [pscustomobject]@{
                    SortKey = '{0:D20}.{1:D20}.{2:D20}.{3:D20}' -f $padded[0], $padded[1], $padded[2], $padded[3]
                    Path    = Join-Path $_.FullName 'runtime\experimental\nr-ampere\nvngx_dlssnr.dll'
                }
            }
        } |
        Sort-Object SortKey -Descending
    foreach ($cand in $candidates) {
        if ((Test-Path -LiteralPath $cand.Path -PathType Leaf) -and (Get-Sha $cand.Path) -eq $targetSha) {
            return $cand.Path
        }
    }
    return ''
}

function Resolve-Runtime([string]$Dir, $Manifest = $null) {
    $allowed = Get-AllowedRuntimeShas
    $target = Join-Path $Dir $RuntimeRel
    if ($Runtime) {
        $p = Get-FullPath $Runtime
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw (T 'rtNotFound' @($p)) }
        $h = Get-Sha $p
        if (-not $allowed.ContainsKey($h)) { throw ((T 'rtBadHash' @($h.Substring(0, 16))) + ' ' + (T 'rtNeed')) }
        if (Test-SamePath $p $target) { Say 'rtOk' @($target, $allowed[$h]) 'Green'; return '' }
        Say 'rtWillCopy' @($p, $allowed[$h]) 'Green'
        return $p
    }
    if ($Manifest -and $Manifest.Contains($RuntimeRel)) {
        $bundled = Join-Path $Payload $RuntimeRel
        $h = [string]$Manifest[$RuntimeRel]
        if (-not $allowed.ContainsKey($h)) { throw ((T 'rtBadHash' @($h.Substring(0, 16))) + ' ' + (T 'rtNeed')) }
        Say 'rtBundled' @($target, $allowed[$h]) 'Green'
        return $bundled
    }
    if (Test-Path -LiteralPath $target -PathType Leaf) {
        $h = Get-Sha $target
        if ($allowed.ContainsKey($h)) { Say 'rtOk' @($target, $allowed[$h]) 'Green'; return '' }
        Say 'rtWrong' @($h.Substring(0, 16)) 'Yellow'
    } else {
        if (-not $RuntimeDecided) {
            $localVeyra = Find-LocalVeyraNrRuntime
            if ($localVeyra) {
                $localLabel = $allowed['cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed']
                Say 'rtLocal' @($localLabel, $localVeyra) 'Green'
                return $localVeyra
            }
        }
        Say 'rtMissing' @() 'Yellow'
    }
    Say 'rtNeed' @() 'Gray'
    if ($Yes -or $RuntimeDecided) { Say 'rtSkipped' @($target) 'Yellow'; return '' }
    Show-Screen ('[3/5] ' + (T 'sRuntime'))
    if ($script:SingleScreen) { Say 'rtNeed' @() 'Gray' }
    for ($i = 0; $i -lt 3; $i++) {
        $answer = (Read-Host (Format-Console (T 'rtAsk'))).Trim()
        if (-not $answer) { break }
        $p = Get-FullPath $answer
        if (-not (Test-Path -LiteralPath $p -PathType Leaf)) {
            Show-Screen ('[3/5] ' + (T 'sRuntime'))
            Say 'rtNotFound' @($p) 'Red'
            continue
        }
        $h = Get-Sha $p
        if (-not $allowed.ContainsKey($h)) {
            Show-Screen ('[3/5] ' + (T 'sRuntime'))
            Say 'rtBadHash' @($h.Substring(0, 16)) 'Red'
            continue
        }
        Say 'rtWillCopy' @($p, $allowed[$h]) 'Green'
        return $p
    }
    Say 'rtSkipped' @($target) 'Yellow'
    return ''
}

function Resolve-OptionalRuntimes([string]$Dir, [string]$StageDir) {
    $out = @{ sr = ''; vfg = ''; xefg = ''; dml = ''; vsr = '' }
    $out.xefg = Resolve-XeFgRuntime $Dir $StageDir
    $out.dml = Resolve-DmlRuntime $Dir $StageDir
    $out.vsr = Resolve-VsrRuntime $Dir
    if ($SrRuntime) {
        $p = Get-FullPath $SrRuntime
        if (Test-NvidiaSigned $p) { $out.sr = $p }
    }
    if ($VfgRuntimeDir) {
        $d = Get-FullPath $VfgRuntimeDir
        if (Test-VfgDir $d) { $out.vfg = $d }
    }
    if ($RuntimeDecided -or $SkipOptional) { return $out }

    $allowDownload = $DownloadOptional -or (-not $Yes)
    if (-not $out.sr) {
        $srTarget = Join-Path $Dir $SrRel
        if (Test-NvidiaSigned $srTarget) {
            Say 'srOk' @($srTarget) 'Green'
        } elseif ($allowDownload) {
            $doSr = $true
            if (-not $Yes) {
                $prompt = T 'srPrompt'
                Show-Screen $(if ($script:L -eq 'ko') {'[4/5] DLSS 업스케일'} else {'[4/5] DLSS upscaling'})
                if ($script:SingleScreen) {
                    if ($script:L -eq 'ko') {
                        Write-Host '공식 DLSS 4.5 SR · 1440p/4K · 약 56 MB'
                        $prompt = '[Y/Enter] 설치  [N] 건너뛰기'
                    } else {
                        Write-Host 'Official DLSS 4.5 SR · 1440p/4K · about 56 MB'
                        $prompt = '[Y/Enter] Install  [N] Skip'
                    }
                    $script:LogDetails.Add((T 'srPrompt'))
                }
                $ans = (Read-Host (Format-Console $prompt)).Trim()
                $doSr = (-not $ans) -or ($ans -match '^(y|yes|ㅛ|예|네)$')
            }
            if ($doSr) {
                try {
                    Show-Screen $(if ($script:L -eq 'ko') {'[4/5] DLSS 업스케일'} else {'[4/5] DLSS upscaling'})
                    Say 'srDown' @() 'Cyan'
                    $dl = Join-Path $StageDir 'nvngx_dlss.dll'
                    Get-HttpFile $SrUrl $dl
                    if ((Get-Sha $dl) -ne $SrSha) { throw 'DLSS SR SHA-256 check failed' }
                    if (-not (Test-NvidiaSigned $dl)) { throw 'Authenticode signature check failed' }
                    Say 'srSigOk' @() 'Green'
                    $out.sr = $dl
                } catch {
                    Say 'srFail' @($_.Exception.Message) 'Yellow'
                }
            }
        }
    }

    if (-not $out.vfg) {
        $vfgTarget = Join-Path $Dir $VfgDirRel
        if (Test-VfgDir $vfgTarget) {
            Say 'vfgOk' @($vfgTarget) 'Green'
        } else {
            $veyraCand = Join-Path $env:LOCALAPPDATA 'Programs\Veyra-2.1.9-NVIDIA-Virtual-Camera\Veyra-2.1.9-virtual-camera-NVIDIA-win64-portable\runtime\nvidia-vfg'
            if (Test-VfgDir $veyraCand) {
                Say 'vfgLocal' @() 'Green'
                $out.vfg = $veyraCand
            } elseif ($allowDownload) {
                $doVfg = $true
                if (-not $Yes) {
                    $prompt = T 'vfgPrompt'
                    Show-Screen '[4/5] NVIDIA VFG'
                    if ($script:SingleScreen) {
                        if ($script:L -eq 'ko') {
                            Write-Host '공식 NVIDIA VFG · RTX 40/50 · 2x~4x · 약 415 MB'
                            $prompt = '[Y/Enter] 설치  [N] 건너뛰기'
                        } else {
                            Write-Host 'Official NVIDIA VFG · RTX 40/50 · 2x–4x · about 415 MB'
                            $prompt = '[Y/Enter] Install  [N] Skip'
                        }
                        $script:LogDetails.Add((T 'vfgPrompt'))
                    }
                    $ans = (Read-Host (Format-Console $prompt)).Trim()
                    $doVfg = (-not $ans) -or ($ans -match '^(y|yes|ㅛ|예|네)$')
                }
                if ($doVfg) {
                    $whl = Join-Path $StageDir 'nvidia_vfx.whl'
                    try {
                        Show-Screen '[4/5] NVIDIA VFG'
                        Say 'vfgDown' @() 'Cyan'
                        Get-HttpFile $VfgWhlUrl $whl
                        Say 'vfgVerify' @() 'Cyan'
                        if ((Get-Sha $whl) -ne $VfgWhlSha) { throw 'wheel SHA-256 mismatch' }
                        Add-Type -AssemblyName System.IO.Compression.FileSystem
                        $vfgStage = Join-Path $StageDir 'nvidia-vfg'
                        New-Item -ItemType Directory -Force -Path $vfgStage | Out-Null
                        $zip = [IO.Compression.ZipFile]::OpenRead($whl)
                        try {
                            foreach ($dll in $VfgDlls) {
                                $entry = $zip.GetEntry("nvvfx/libs/$dll")
                                if (-not $entry) { throw "Missing $dll inside wheel" }
                                $dst = Join-Path $vfgStage $dll
                                $inS = $entry.Open()
                                $outS = [IO.File]::Create($dst)
                                try { $inS.CopyTo($outS) } finally { $outS.Dispose(); $inS.Dispose() }
                                if (-not (Test-NvidiaSigned $dst)) { throw "Signature check failed for $dll" }
                            }
                        } finally { $zip.Dispose() }
                        $out.vfg = $vfgStage
                    } catch {
                        Say 'vfgFail' @($_.Exception.Message) 'Yellow'
                    } finally {
                        Remove-Item -LiteralPath $whl -Force -ErrorAction SilentlyContinue
                    }
                }
            }
        }
    }
    return $out
}

function Copy-WithDir([string]$From, [string]$To) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $To) | Out-Null
    Copy-Item -LiteralPath $From -Destination $To -Force
}

function Assert-ArchivePath([string]$Name) {
    $path = $Name.Replace('\', '/').TrimEnd('/')
    if ($path -match '\A/|[:\x00-\x1f]' -or
        @($path.Split('/') | Where-Object { -not $_ -or $_ -match '[. ]\z' }).Count) {
        throw 'Invalid archive entry path'
    }
    return $path
}

function Install-Files([string]$Dir, [string]$RuntimeSource, [string]$SrSource, [string]$VfgSourceDir, $Manifest, [string]$XeFgSourceDir = '', [string]$DmlSourceDir = '', [string]$VsrSource = '') {
    $backupDir = Join-Path $StateDir ('backup-' + [guid]::NewGuid().ToString('N'))
    $rollbackDir = Join-Path $StateDir ('rollback-' + [guid]::NewGuid().ToString('N'))
    $rels = @($Manifest.Keys)
    $previous = Read-State
    if ($previous -and (-not $previous.PSObject.Properties['obsDir'] -or -not (Test-SamePath ([string]$previous.obsDir) $Dir))) { $previous = $null }
    $owned = @{}
    $legacyFiles = @{}
    if ($previous -and $previous.PSObject.Properties['ownedFiles']) {
        foreach ($entry in @($previous.ownedFiles)) {
            # PushFlow is no longer installed; leave any 0.3.4 receipt entries untouched.
            if ($entry.relative -like 'bin\64bit\pushflow\*') { continue }
            $backup = if ($entry.PSObject.Properties['backup']) { [string]$entry.backup } else { '' }
            Assert-ReceiptFile $entry.relative $backup
            $owned[$entry.relative] = $entry
        }
    } elseif ($previous) {
        $prevFiles = if ($previous.PSObject.Properties['files']) { @($previous.files) } else { @() }
        $prevBackedUp = if ($previous.PSObject.Properties['backedUp']) { @($previous.backedUp) } else { @() }
        $prevBackupDir = if ($previous.PSObject.Properties['backupDir']) { [string]$previous.backupDir } else { '' }
        $prevRuntimeCopied = [bool]($previous.PSObject.Properties['runtimeCopied'] -and $previous.runtimeCopied)
        $prevRuntimeBackedUp = [bool]($previous.PSObject.Properties['runtimeBackedUp'] -and $previous.runtimeBackedUp)
        foreach ($rel in $prevFiles) {
            if (-not $rel -or $rel -like 'bin\64bit\pushflow\*') { continue }
            $backup = ''
            if ($prevBackedUp -contains $rel) {
                if (-not $prevBackupDir) { throw 'Invalid installer backup path' }
                $backup = Join-Path $prevBackupDir $rel
            }
            Assert-ReceiptFile $rel $backup
            # A legacy receipt cannot distinguish modified bytes from an older version.
            $legacyFiles[$rel] = $backup
        }
        foreach ($rel in $prevBackedUp) {
            if (-not $rel -or $rel -like 'bin\64bit\pushflow\*' -or $legacyFiles.ContainsKey($rel)) { continue }
            if (-not $prevBackupDir) { throw 'Invalid installer backup path' }
            $backup = Join-Path $prevBackupDir $rel
            Assert-ReceiptFile $rel $backup
            $legacyFiles[$rel] = $backup
        }
        if ($prevRuntimeCopied -or $prevRuntimeBackedUp) {
            $backup = ''
            if ($prevRuntimeBackedUp) {
                if (-not $prevBackupDir) { throw 'Invalid installer backup path' }
                $backup = Join-Path $prevBackupDir $RuntimeRel
            }
            Assert-ReceiptFile $RuntimeRel $backup
            if ($prevRuntimeCopied) {
                $legacyRuntimeHash = 'e67dee209320cdafe0e93e45675d7aa34323a53acc57a72b2e40a181581c989a'
                $rtPath = Join-Path $Dir $RuntimeRel
                if (Test-Path -LiteralPath $rtPath -PathType Leaf) {
                    $diskSha = Get-Sha $rtPath
                    if ((Get-AllowedRuntimeShas).ContainsKey($diskSha)) { $legacyRuntimeHash = $diskSha }
                }
                $owned[$RuntimeRel] = @{ relative = $RuntimeRel; hash = $legacyRuntimeHash; backup = $backup }
            } else {
                $legacyFiles[$RuntimeRel] = $backup
            }
        }
    }
    $sources = [ordered]@{}
    foreach ($rel in $rels) { $sources[$rel] = Join-Path $Payload $rel }
    if ($RuntimeSource) { $sources[$RuntimeRel] = $RuntimeSource }
    if ($SrSource) { $sources[$SrRel] = $SrSource }
    if ($VfgSourceDir) {
        foreach ($dll in $VfgDlls) { $sources["$VfgDirRel\$dll"] = Join-Path $VfgSourceDir $dll }
    }
    if ($XeFgSourceDir) {
        $xefgSpec = Get-XeFgSpec
        foreach ($name in $xefgSpec.Dlls.Keys) {
            $sources["$($xefgSpec.DirRel)\$name"] = Join-Path $XeFgSourceDir $name
        }
        $sources["$($xefgSpec.DirRel)\$($xefgSpec.License)"] = Join-Path $XeFgSourceDir $xefgSpec.License
    }
    if ($DmlSourceDir) {
        $dmlSpec = Get-DmlSpec
        foreach ($name in $dmlSpec.MicrosoftDlls.Keys) {
            $sources["$($dmlSpec.DirRel)\$name"] = Join-Path $DmlSourceDir $name
        }
        $sources["$($dmlSpec.DirRel)\$($dmlSpec.ModelDll)"] = Join-Path $DmlSourceDir $dmlSpec.ModelDll
    }
    if ($VsrSource) {
        $vsrSpec = Get-VsrSpec
        $sources[$vsrSpec.Rel] = $VsrSource
    }
    $xefg = Get-XeFgSpec
    $dml = Get-DmlSpec
    $vsrPaths = Get-VsrPaths
    foreach ($rel in @($sources.Keys)) {
        Assert-ReceiptReparsePaths $Dir $rel ''
    }
    foreach ($entry in @($owned.Values)) {
        $rel = if ($entry -is [hashtable]) { [string]$entry['relative'] } else { [string]$entry.relative }
        $backup = if ($entry -is [hashtable]) { [string]$entry['backup'] } elseif ($entry.PSObject.Properties['backup']) { [string]$entry.backup } else { '' }
        Assert-ReceiptReparsePaths $Dir $rel $backup
    }
    foreach ($rel in @($legacyFiles.Keys)) {
        Assert-ReceiptReparsePaths $Dir $rel ([string]$legacyFiles[$rel])
    }
    $touched = @()
    $rollbackSafe = $true
    try {
        foreach ($rel in @($sources.Keys)) {
            $dst = Join-Path $Dir $rel
            $sourceHash = if ($Manifest.Contains($rel)) { $Manifest[$rel] }
                elseif ($rel -eq $RuntimeRel) {
                    $rtHash = Get-Sha $sources[$rel]
                    if (-not (Get-AllowedRuntimeShas).ContainsKey($rtHash)) {
                        throw ((T 'rtBadHash' @($rtHash.Substring(0, 16))) + ' ' + (T 'rtNeed'))
                    }
                    $rtHash
                } else { Get-Sha $sources[$rel] }
            if ($rel -like "$($xefg.DirRel)\*") {
                $leaf = Split-Path -Leaf $rel
                if ($xefg.Dlls.Contains($leaf)) {
                    if ((Get-Sha $sources[$rel]) -ne $xefg.Dlls[$leaf]) { throw "XeSS runtime SHA-256 mismatch: $leaf" }
                    if (-not (Test-IntelSigned $sources[$rel])) { throw "XeSS runtime Intel signature verification failed: $leaf" }
                } elseif (-not (Test-Path -LiteralPath $sources[$rel] -PathType Leaf)) {
                    throw "XeSS runtime is missing $leaf"
                }
            }
            if ($rel -like "$($dml.DirRel)\*") {
                $leaf = Split-Path -Leaf $rel
                if ($dml.MicrosoftDlls.Contains($leaf)) {
                    if ((Get-Sha $sources[$rel]) -ne $dml.MicrosoftDlls[$leaf]) { throw "DirectML runtime SHA-256 mismatch: $leaf" }
                    if (-not (Test-MicrosoftSigned $sources[$rel])) { throw "DirectML runtime Microsoft signature verification failed: $leaf" }
                } elseif ($leaf -eq $dml.ModelDll) {
                    if (-not (Test-DmlModelFile $sources[$rel])) { throw "DirectML standalone model verification failed: $leaf" }
                } else {
                    throw "Unapproved DirectML runtime file: $leaf"
                }
            }
            if ($rel -in $vsrPaths) {
                if (-not (Test-VsrFile $sources[$rel])) { throw 'VSR runtime failed NVIDIA signature or pinned SHA-256 verification' }
            }
            $backup = ''
            if ($owned.ContainsKey($rel)) { $backup = [string]$owned[$rel].backup }
            elseif ($legacyFiles.ContainsKey($rel)) { $backup = [string]$legacyFiles[$rel] }
            if (Test-Path -LiteralPath $dst -PathType Leaf) {
                $currentHash = Get-Sha $dst
                if ($owned.ContainsKey($rel) -and $currentHash -ne $owned[$rel].hash) {
                    Say 'uChanged' @($rel) 'Yellow'
                    continue
                }
                if (-not $owned.ContainsKey($rel) -and $currentHash -eq $sourceHash) {
                    if ($legacyFiles.ContainsKey($rel)) {
                        $owned[$rel] = @{ relative = $rel; hash = $sourceHash; backup = $backup }
                    }
                    continue
                }
                Copy-WithDir $dst (Join-Path $rollbackDir $rel)
                if (-not $owned.ContainsKey($rel) -and $currentHash -ne $sourceHash) {
                    $saved = Join-Path $backupDir $rel
                    Copy-WithDir $dst $saved
                    if (-not $backup) { $backup = $saved }
                    Say 'backup' @($rel) 'DarkGray'
                }
            }
            $touched += $rel
            Copy-WithDir $sources[$rel] $dst
            if ((Get-Sha $dst) -ne $sourceHash) { throw (T 'verifyFail' @($rel)) }
            $owned[$rel] = @{ relative = $rel; hash = $sourceHash; backup = $backup }
            Say 'copy' @($rel) 'Gray'
        }
        $state = [ordered]@{ version = $Version; obsDir = $Dir; installedAt = (Get-Date).ToString('s'); ownedFiles = @($owned.Values) }
        New-Item -ItemType Directory -Force -Path $StateDir | Out-Null
        $stateFile = Join-Path $StateDir 'install-state.json'
        $stateTemp = Join-Path $StateDir ('state-' + [guid]::NewGuid().ToString('N') + '.tmp')
        ($state | ConvertTo-Json -Depth 6) | Set-Content -LiteralPath $stateTemp -Encoding UTF8
        if (Test-Path -LiteralPath $stateFile) {
            $stateBackup = $stateTemp + '.bak'
            [IO.File]::Replace($stateTemp, $stateFile, $stateBackup)
        }
        else { [IO.File]::Move($stateTemp, $stateFile) }
    } catch {
        $failure = $_
        $rollbackSafe = $false
        foreach ($rel in $touched) {
            $saved = Join-Path $rollbackDir $rel
            if (Test-Path -LiteralPath $saved -PathType Leaf) { Copy-WithDir $saved (Join-Path $Dir $rel) }
            else { Remove-Item -LiteralPath (Join-Path $Dir $rel) -Force -ErrorAction SilentlyContinue }
        }
        $rollbackSafe = $true
        if (Test-Path -LiteralPath $backupDir) { Remove-Item -LiteralPath $backupDir -Recurse -Force }
        Say 'rolledBack' @() 'Yellow'
        throw $failure
    } finally {
        if ($stateTemp -and (Test-Path -LiteralPath $stateTemp)) { Remove-Item -LiteralPath $stateTemp -Force }
        if ($stateBackup -and (Test-Path -LiteralPath $stateBackup)) { Remove-Item -LiteralPath $stateBackup -Force }
        if ($rollbackSafe -and (Test-Path -LiteralPath $rollbackDir)) { Remove-Item -LiteralPath $rollbackDir -Recurse -Force }
    }
}

function Read-State {
    $file = Join-Path $StateDir 'install-state.json'
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return $null }
    try { return (Get-Content -LiteralPath $file -Raw | ConvertFrom-Json) } catch { return $null }
}

function Remove-EmptyPluginDirs([string]$Dir) {
    $xefg = Get-XeFgSpec
    $dml = Get-DmlSpec
    $vsr = Get-VsrSpec
    foreach ($sub in 'data\obs-plugins\obs-nr-filter\locale', 'data\obs-plugins\obs-nr-filter', $VfgDirRel, 'bin\64bit\dlss',
            $dml.DirRel, $vsr.DirRel, $xefg.DirRel) {
        $path = Join-Path $Dir $sub
        $item = Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue
        if ($item -and $item.PSIsContainer -and -not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -and
                -not (Get-ChildItem -LiteralPath $path -Force | Select-Object -First 1)) {
            Remove-Item -LiteralPath $path -Force
        }
    }
}

function Remove-Files([string]$Dir, $Manifest, $State) {
    $useState = [bool]($State -and $State.PSObject.Properties['obsDir'] -and $State.obsDir -and (Test-SamePath ([string]$State.obsDir) $Dir))
    if ($useState -and $State.PSObject.Properties['ownedFiles']) {
        foreach ($entry in @($State.ownedFiles)) {
            # PushFlow receipts from 0.3.4 are not owned by this installer; leave those files.
            if ($entry.relative -like 'bin\64bit\pushflow\*') { continue }
            $backup = if ($entry.PSObject.Properties['backup']) { [string]$entry.backup } else { '' }
            Assert-ReceiptFile $entry.relative $backup
            Assert-ReceiptReparsePaths $Dir $entry.relative $backup
        }
        foreach ($entry in @($State.ownedFiles)) {
            $rel = [string]$entry.relative
            if ($rel -like 'bin\64bit\pushflow\*') { continue }
            $dst = Join-Path $Dir $rel
            if (Test-Path -LiteralPath $dst -PathType Leaf) {
                if ((Get-Sha $dst) -eq $entry.hash) {
                    Remove-Item -LiteralPath $dst -Force
                    Say 'uRemoved' @($rel) 'Gray'
                } else {
                    Say 'uChanged' @($rel) 'Yellow'
                }
            }
            $backup = if ($entry.PSObject.Properties['backup']) { [string]$entry.backup } else { '' }
            if ($backup -and (Test-Path -LiteralPath $backup -PathType Leaf) -and -not (Test-Path -LiteralPath $dst)) {
                Copy-WithDir $backup $dst
                Say 'uRestored' @($rel) 'Green'
            }
        }
        Remove-EmptyPluginDirs $Dir
        Remove-Item -LiteralPath (Join-Path $StateDir 'install-state.json') -Force
        return
    }
    if (-not $useState) { Say 'uNoState' @() 'Yellow'; return }
    $legacyFiles = if ($State.PSObject.Properties['files']) { @($State.files) } else { @() }
    $legacyBackedUp = if ($State.PSObject.Properties['backedUp']) { @($State.backedUp) } else { @() }
    $legacyBackupDir = if ($State.PSObject.Properties['backupDir']) { [string]$State.backupDir } else { '' }
    $legacyRuntimeCopied = [bool]($State.PSObject.Properties['runtimeCopied'] -and $State.runtimeCopied)
    $legacyRuntimeBackedUp = [bool]($State.PSObject.Properties['runtimeBackedUp'] -and $State.runtimeBackedUp)
    foreach ($rel in $legacyFiles) {
        if (-not $rel -or $rel -like 'bin\64bit\pushflow\*') { continue }
        Assert-ReceiptFile $rel ''
        Assert-ReceiptReparsePaths $Dir $rel ''
    }
    foreach ($rel in $legacyBackedUp) {
        if (-not $rel -or $rel -like 'bin\64bit\pushflow\*') { continue }
        if (-not $legacyBackupDir) { throw 'Invalid installer backup path' }
        $backup = Join-Path $legacyBackupDir $rel
        Assert-ReceiptFile $rel $backup
        Assert-ReceiptReparsePaths $Dir $rel $backup
    }
    if ($legacyRuntimeCopied -or $legacyRuntimeBackedUp) {
        $rtBackup = ''
        if ($legacyRuntimeBackedUp) {
            if (-not $legacyBackupDir) { throw 'Invalid installer backup path' }
            $rtBackup = Join-Path $legacyBackupDir $RuntimeRel
        }
        Assert-ReceiptFile $RuntimeRel $rtBackup
        Assert-ReceiptReparsePaths $Dir $RuntimeRel $rtBackup
    }
    foreach ($rel in $legacyFiles) {
        if (-not $rel -or $rel -like 'bin\64bit\pushflow\*' -or -not $Manifest.Contains($rel)) { continue }
        $dst = Join-Path $Dir $rel
        if (Test-Path -LiteralPath $dst -PathType Leaf) {
            if ((Get-Sha $dst) -eq $Manifest[$rel]) { Remove-Item -LiteralPath $dst -Force; Say 'uRemoved' @($rel) 'Gray' }
            else { Say 'uChanged' @($rel) 'Yellow' }
        }
    }
    foreach ($rel in $legacyBackedUp) {
        if (-not $rel -or $rel -like 'bin\64bit\pushflow\*') { continue }
        $from = Join-Path $legacyBackupDir $rel
        $dst = Join-Path $Dir $rel
        if ((Test-Path -LiteralPath $from -PathType Leaf) -and -not (Test-Path -LiteralPath $dst)) {
            Copy-WithDir $from $dst
            Say 'uRestored' @($rel) 'Green'
        }
    }
    if ($legacyRuntimeCopied) {
        $rt = Join-Path $Dir $RuntimeRel
        if ((Test-Path -LiteralPath $rt -PathType Leaf) -and (Get-AllowedRuntimeShas).ContainsKey((Get-Sha $rt))) {
            Remove-Item -LiteralPath $rt -Force
            Say 'uRemoved' @($RuntimeRel) 'Gray'
        }
        $from = if ($legacyBackupDir) { Join-Path $legacyBackupDir $RuntimeRel } else { '' }
        if ($legacyRuntimeBackedUp -and $from -and (Test-Path -LiteralPath $from -PathType Leaf) -and -not (Test-Path -LiteralPath $rt)) {
            Copy-WithDir $from $rt
            Say 'uRestored' @($RuntimeRel) 'Green'
        }
    }
    # Legacy optional-runtime receipts have no hashes; ownership cannot be verified.
    Remove-Item -LiteralPath (Join-Path $StateDir 'install-state.json') -Force
    Remove-EmptyPluginDirs $Dir
}

function Invoke-Install {
    Write-Title (T 'title' @($Version))
    Write-Step 1 5 (T 'sPayload')
    $manifest = Get-Manifest
    Say 'payloadOk' @($manifest.Count) 'Green'
    Write-Step 2 5 (T 'sObs')
    $dir = Select-Obs ''
    Show-ObsVersion $dir
    Wait-ObsClosed $dir
    Write-Step 3 5 (T 'sRuntime')
    $runtimeSource = Resolve-Runtime $dir $manifest
    Write-Step 4 5 (T 'sOpt')
    $stageDir = Join-Path $env:TEMP ('obs-nr-stage-' + [guid]::NewGuid().ToString('N'))
    try {
        $opt = Resolve-OptionalRuntimes $dir $stageDir
        if (-not (Test-Writable $dir)) { return (Invoke-Elevated $dir $runtimeSource $opt $stageDir) }
        Show-Screen ''
        Write-Step 5 5 (T 'sCopy')
        Install-Files $dir $runtimeSource $opt.sr $opt.vfg $manifest $opt.xefg $opt.dml $opt.vsr
    } finally {
        if (Test-Path -LiteralPath $stageDir) { Remove-Item -LiteralPath $stageDir -Recurse -Force -ErrorAction SilentlyContinue }
        if ($StageCleanupDir -and (Test-Path -LiteralPath $StageCleanupDir) -and ([IO.Path]::GetFileName($StageCleanupDir) -like 'obs-nr-stage-*')) {
            Remove-Item -LiteralPath $StageCleanupDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
    $copied = @($script:LogDetails | Where-Object { $_.StartsWith((T 'copy').Split('{')[0]) }).Count
    Show-Screen ''
    if ($script:L -eq 'ko') {
        Write-Host "[OK] 설치 완료 (복사 ${copied}개)" -ForegroundColor Green
        Write-Host '다음: OBS 실행 > 소스 우클릭 > 필터 > 효과 필터 [+]'
        Write-Host '효과 안내: INSTALL-ONECLICK.md / 제거: uninstall.bat'
    } else {
        Write-Host "[OK] Install complete ($copied files copied)" -ForegroundColor Green
        Write-Host 'Next: Start OBS > right-click source > Filters > Effect Filters [+]'
        Write-Host 'Filter guide: INSTALL-ONECLICK.md / Remove: uninstall.bat'
    }
    if ($script:L -eq 'ko') { Write-Host '프레임 생성: 필터 속성에서 NVIDIA VFG 또는 Intel XeFG를 선택하세요.' }
    else { Write-Host 'Frame generation: choose NVIDIA VFG or Intel XeFG in the filter properties.' }
    return 0
}

function Invoke-Uninstall {
    Write-Title (T 'titleU' @($Version))
    Write-Step 1 3 (T 'sPayload')
    $manifest = Get-Manifest
    Say 'payloadOk' @($manifest.Count) 'Green'
    Write-Step 2 3 (T 'sObs')
    $state = Read-State
    $hint = ''
    if (-not $ObsDir -and $state -and (Test-ObsDir ([string]$state.obsDir))) { $hint = [string]$state.obsDir }
    $dir = Select-Obs $hint
    Wait-ObsClosed $dir
    if (-not (Test-Writable $dir)) { return (Invoke-Elevated $dir '' @{} '') }
    Write-Step 3 3 (T 'sRemove')
    Remove-Files $dir $manifest $state
    Write-Host ''
    Say 'uDone' @() 'Green'
    return 0
}

$script:L = $Lang
$script:Relaunched = $false
$script:LogDetails = [Collections.Generic.List[string]]::new()
$script:SingleScreen = -not $Yes -and -not $NoPause -and -not $Uninstall -and $Host.Name -eq 'ConsoleHost' -and
    -not [Console]::IsInputRedirected -and -not [Console]::IsOutputRedirected -and -not [Console]::IsErrorRedirected
if (-not $script:L) {
    if ($Yes) { $script:L = 'ko' }
    else {
        Show-Screen 'OBS Native NR'
        Write-Host '  1) 한국어    2) English' -ForegroundColor Cyan
        $script:L = if ((Read-Host '  언어 / Language [1]').Trim() -eq '2') { 'en' } else { 'ko' }
        if ($script:SingleScreen) { $script:LogDetails.Add("Language: $script:L") }
    }
}
$code = 0
$log = ''
try {
    New-Item -ItemType Directory -Force -Path $StateDir | Out-Null
    $log = Join-Path $StateDir ('log-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + $(if ($Uninstall) { '-uninstall' } else { '' }) + '.txt')
    try { Start-Transcript -LiteralPath $log -Append | Out-Null } catch { $log = '' }
    if ($Uninstall) { $code = Invoke-Uninstall } else { $code = Invoke-Install }
} catch {
    Show-Screen ''
    if ($_.Exception.Message -eq 'cancel') { Say 'cancelled' @() 'Yellow'; $code = 2 }
    else { Say 'error' @($_.Exception.Message) 'Red'; $code = 1 }
} finally {
    if ($log) {
        try { Stop-Transcript | Out-Null } catch {}
        try { if ($script:LogDetails.Count) { $script:LogDetails | Add-Content -LiteralPath $log -Encoding UTF8 } }
        catch { foreach ($detail in $script:LogDetails) { Write-Host $detail } }
        if (-not $script:Relaunched) { Say 'log' @($log) 'Gray' }
    } else {
        foreach ($detail in $script:LogDetails) { Write-Host $detail }
    }
}
if (-not $NoPause -and -not $script:Relaunched) { [void](Read-Host (T 'pause')) }
exit $code
