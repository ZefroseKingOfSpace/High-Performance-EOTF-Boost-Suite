# ============================================================================
# build_shaders.ps1 — Unified Single-Source Shader Sync & Signed DXIL/DXBC Build
# Runs from repository root (invoked by build.bat).
#   - Splices shared\wuwa_glare_core.hlsli -> shaders\GlareBloom.fx
#   - Splices shared\fo32u2p_f06_eotf_core.hlsli -> shaders\EOTF_Boost_FO32U2P_F06_v3.fx
#   - Compiles signed SM6.0 DXIL & SM5.0 DXBC headers via Windows SDK dxc.exe / fxc.exe:
#       1) addons\eotf_boost_wuwa_unified\bloom_combine_dxil.hpp (10 ps_6_0 variants)
#       2) addons\eotf_boost_wuwa_unified\wuwa_glare_dxil.hpp    (5 generic + 6 PQ/scRGB specialized cs_6_0 stages)
#       3) addons\eotf_boost_wuwa_unified\fo32u2p_eotf_dxil.hpp  (9 generic + 8 PQ/scRGB specialized cs_6_0 stages)
#       4) addons\eotf_boost_standalone_experimental\generated_shaders.hpp (8 generic + 8 SM6.0 specialized DXIL + 7 cs_5_0 DXBC)
#   - With -Check: verifies UTF-8 no BOM, pure LF, 0 #includes, and zero drift.
# ============================================================================

param(
    [switch]$Check
)

$ErrorActionPreference = 'Stop'

$RepoRoot   = $PSScriptRoot
$SharedDir  = Join-Path $RepoRoot 'shared'
$ShadersDir = Join-Path $RepoRoot 'shaders'
$WuWaDir    = Join-Path $RepoRoot 'addons\eotf_boost_wuwa_unified'
$ExpDir     = Join-Path $RepoRoot 'addons\eotf_boost_standalone_experimental'

$Utf8NoBom = [System.Text.UTF8Encoding]::new($false)

function Read-NormalizedLF([string]$Path) {
    $text = [System.IO.File]::ReadAllText($Path, [System.Text.Encoding]::UTF8)
    return $text.Replace("`r`n", "`n").Replace("`r", "`n")
}

function Has-Utf8Bom([string]$Path) {
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    return ($bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF)
}

function Write-AtomicUtf8LF([string]$Path, [string]$Content) {
    $parent = Split-Path -Path $Path -Parent
    if (-not [string]::IsNullOrEmpty($parent) -and -not (Test-Path $parent)) {
        $null = [System.IO.Directory]::CreateDirectory($parent)
    }
    $norm = $Content.Replace("`r`n", "`n").Replace("`r", "`n")
    if (-not $norm.EndsWith("`n")) {
        $norm += "`n"
    }
    $tmp = $Path + '.tmp.' + [guid]::NewGuid().ToString('N')
    try {
        $bytes = $Utf8NoBom.GetBytes($norm)
        $fs = [System.IO.File]::Open($tmp, [System.IO.FileMode]::CreateNew, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
        try {
            $fs.Write($bytes, 0, $bytes.Length)
            $fs.Flush($true)
        } finally {
            $fs.Dispose()
        }
        Move-Item -Force -Path $tmp -Destination $Path
    } finally {
        if (Test-Path $tmp) {
            Remove-Item -Force -Path $tmp -ErrorAction SilentlyContinue
        }
    }
}

function Find-WindowsSdkTools {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    if (Test-Path $kits) {
        $dirs = [System.IO.Directory]::GetDirectories($kits)
        [System.Array]::Sort($dirs)
        [System.Array]::Reverse($dirs)
        foreach ($d in $dirs) {
            $x64 = Join-Path $d 'x64'
            $dxc = Join-Path $x64 'dxc.exe'
            $dll = Join-Path $x64 'dxil.dll'
            $fxc = Join-Path $x64 'fxc.exe'
            if ((Test-Path $dxc) -and (Test-Path $dll) -and (Test-Path $fxc)) {
                return @{ Dxc = $dxc; Fxc = $fxc; Bin = $x64 }
            }
        }
    }
    throw 'Windows 10/11 SDK x64 dxc.exe + dxil.dll + fxc.exe not found.'
}

function Invoke-DxcSigned([string]$DxcPath, [string[]]$DxcArgs, [string]$OutFile, [string]$Label) {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $log = (& $DxcPath @DxcArgs 2>&1 | Out-String)
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($code -ne 0 -or -not (Test-Path $OutFile)) {
        throw "dxc.exe failed for $Label (exit code $code): $log"
    }
    $bytes = [System.IO.File]::ReadAllBytes($OutFile)
    if ($bytes.Length -lt 64 -or $bytes[0] -ne 0x44 -or $bytes[1] -ne 0x58 -or $bytes[2] -ne 0x42 -or $bytes[3] -ne 0x43) {
        throw "Invalid DXBC/DXIL container header for $Label"
    }
    $sigSum = 0
    for ($k = 4; $k -lt 20; $k++) {
        $sigSum += [int]$bytes[$k]
    }
    if ($sigSum -eq 0) {
        throw "Unsigned DXIL container (dxil.dll missing or failed to sign) for $Label"
    }
    return ,$bytes
}

function Invoke-Fxc([string]$FxcPath, [string[]]$FxcArgs, [string]$OutFile, [string]$Label) {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $log = (& $FxcPath @FxcArgs 2>&1 | Out-String)
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    if ($code -ne 0 -or -not (Test-Path $OutFile)) {
        throw "fxc.exe failed for $Label (exit code $code): $log"
    }
    $bytes = [System.IO.File]::ReadAllBytes($OutFile)
    if ($bytes.Length -lt 64 -or $bytes[0] -ne 0x44 -or $bytes[1] -ne 0x58 -or $bytes[2] -ne 0x42 -or $bytes[3] -ne 0x43) {
        throw "Invalid DXBC container header for $Label"
    }
    return ,$bytes
}

function Append-ByteArray([System.Text.StringBuilder]$Sb, [string]$Name, [byte[]]$Bytes) {
    $null = $Sb.Append("static constexpr uint8_t $Name[] = {`n")
    for ($i = 0; $i -lt $Bytes.Length; $i++) {
        if (($i -band 15) -eq 0) { $null = $Sb.Append('    ') }
        $null = $Sb.AppendFormat('0x{0:X2}', $Bytes[$i])
        if ($i -lt ($Bytes.Length - 1)) {
            if (($i -band 15) -eq 15) { $null = $Sb.Append(",`n") }
            else { $null = $Sb.Append(', ') }
        }
    }
    $null = $Sb.Append("`n};`n`n")
}

function Sync-Or-CheckText([string]$TargetPath, [string]$ExpectedText, [string]$Label) {
    $normExpected = $ExpectedText.Replace("`r`n", "`n").Replace("`r", "`n")
    if (-not $normExpected.EndsWith("`n")) {
        $normExpected += "`n"
    }
    if ($Check) {
        if (-not (Test-Path $TargetPath)) {
            throw "[CHECK FAILED] Missing generated file: $Label ($TargetPath)"
        }
        if (Has-Utf8Bom $TargetPath) {
            throw "[CHECK FAILED] UTF-8 BOM present in $Label ($TargetPath)"
        }
        $raw = [System.IO.File]::ReadAllText($TargetPath, [System.Text.Encoding]::UTF8)
        if ($raw.Contains("`r")) {
            throw "[CHECK FAILED] Non-LF (CRLF) line endings found in $Label ($TargetPath)"
        }
        if ($raw -cne $normExpected) {
            throw "[CHECK FAILED] $Label is out of sync with shared cores/templates. Run build.bat to regenerate."
        }
        Write-Host "      [PASS] $Label"
    } else {
        if (-not (Test-Path $TargetPath) -or (Has-Utf8Bom $TargetPath) -or ([System.IO.File]::ReadAllText($TargetPath, [System.Text.Encoding]::UTF8) -cne $normExpected)) {
            Write-AtomicUtf8LF $TargetPath $normExpected
            Write-Host "      [SYNC] Updated $Label"
        } else {
            Write-Host "      [OK]   $Label already up to date"
        }
    }
}

function Splice-FxShader([string]$CorePath, [string]$TplPath, [string]$OutPath, [string]$BeginMark, [string]$EndMark, [string]$Label) {
    if (-not (Test-Path $CorePath)) { throw "Missing shared core: $CorePath" }
    if (-not (Test-Path $TplPath))  { throw "Missing template: $TplPath" }
    $coreText = (Read-NormalizedLF $CorePath).TrimEnd("`n")
    $tplText  = Read-NormalizedLF $TplPath
    $bIdx     = $tplText.IndexOf($BeginMark, [System.StringComparison]::Ordinal)
    $eIdx     = $tplText.IndexOf($EndMark, [System.StringComparison]::Ordinal)
    if ($bIdx -lt 0 -or $eIdx -lt 0 -or $eIdx -le $bIdx) {
        throw "Template $TplPath is missing valid $BeginMark .. $EndMark markers."
    }
    $rendered = $tplText.Substring(0, $bIdx + $BeginMark.Length) + "`n" + $coreText + "`n" + $tplText.Substring($eIdx)
    $lineNo = 0
    foreach ($ln in ($rendered -split "`n")) {
        $lineNo++
        if ($ln.TrimStart().StartsWith('#include', [System.StringComparison]::Ordinal)) {
            throw "Generated $Label contains forbidden #include on line ${lineNo}: $ln"
        }
    }
    Sync-Or-CheckText $OutPath $rendered $Label
}

# 1. Splice standalone zero-#include .fx shaders
Splice-FxShader `
    (Join-Path $SharedDir 'wuwa_glare_core.hlsli') `
    (Join-Path $ShadersDir 'src\GlareBloom.template.fx') `
    (Join-Path $ShadersDir 'GlareBloom.fx') `
    '// @@WUWA_GLARE_SHARED_CORE_BEGIN@@' `
    '// @@WUWA_GLARE_SHARED_CORE_END@@' `
    'shaders\GlareBloom.fx'

Splice-FxShader `
    (Join-Path $SharedDir 'fo32u2p_f06_eotf_core.hlsli') `
    (Join-Path $ShadersDir 'src\EOTF_Boost_FO32U2P_F06_v3.template.fx') `
    (Join-Path $ShadersDir 'EOTF_Boost_FO32U2P_F06_v3.fx') `
    '// @@FO32U2P_SHARED_CORE_BEGIN@@' `
    '// @@FO32U2P_SHARED_CORE_END@@' `
    'shaders\EOTF_Boost_FO32U2P_F06_v3.fx'

# 2. Compile signed DXIL / DXBC shader headers
$tools = Find-WindowsSdkTools
$dxc = $tools.Dxc
$fxc = $tools.Fxc
Write-Host "      Using SDK tools: $($tools.Bin)"

$tmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ('wuwa_suite_dxil_' + [guid]::NewGuid().ToString('N'))
$null = [System.IO.Directory]::CreateDirectory($tmpDir)

try {
    # 2A. addons\eotf_boost_wuwa_unified\bloom_combine_dxil.hpp (10 ps_6_0 variants: 0% vanilla + 25/50/75/100% glare for Shift1 & Shift0)
    $sbBloom = [System.Text.StringBuilder]::new(190000)
    $null = $sbBloom.Append("#pragma once`n#include <cstddef>`n#include <cstdint>`n`nnamespace wu_bloom_dxil {`n`n")
    $specs = @(
        @(1, '0',   '0.0',  $true),  @(1, '25', '0.25', $false), @(1, '50', '0.50', $false), @(1, '75', '0.75', $false), @(1, '100', '1.0', $false),
        @(0, '0',   '0.0',  $true),  @(0, '25', '0.25', $false), @(0, '50', '0.50', $false), @(0, '75', '0.75', $false), @(0, '100', '1.0', $false)
    )
    $bloomSrc = Join-Path $WuWaDir 'bloom_combine.hlsl'
    foreach ($s in $specs) {
        $name = 'kBloomCombineShift' + $s[0] + '_' + $s[1]
        $outBin = Join-Path $tmpDir ($name + '.dxil')
        $dxcArgs = @(
            '-nologo', '-T', 'ps_6_0', '-E', 'main', '-O3', '-WX',
            '-Qstrip_reflect', '-Qstrip_debug', '-Qstrip_priv',
            ('-DCB_SHIFT=' + $s[0]), ('-DGLARE_BLEND=' + $s[2])
        )
        if ($s[3]) { $dxcArgs += '-DGLARE_VANILLA_ONLY=1' }
        $dxcArgs += @('-Fo', $outBin, $bloomSrc)
        $bytes = Invoke-DxcSigned $dxc $dxcArgs $outBin $name
        Append-ByteArray $sbBloom $name $bytes
    }
    $null = $sbBloom.Append("struct BlobView { const uint8_t *data; size_t size; };`n")
    $null = $sbBloom.Append("static constexpr BlobView kVanillaShift1 = { kBloomCombineShift1_0, sizeof(kBloomCombineShift1_0) };`n")
    $null = $sbBloom.Append("static constexpr BlobView kVanillaShift0 = { kBloomCombineShift0_0, sizeof(kBloomCombineShift0_0) };`n`n")
    $null = $sbBloom.Append("static constexpr BlobView kVariantsShift1[4] = {`n    { kBloomCombineShift1_25, sizeof(kBloomCombineShift1_25) },`n    { kBloomCombineShift1_50, sizeof(kBloomCombineShift1_50) },`n    { kBloomCombineShift1_75, sizeof(kBloomCombineShift1_75) },`n    { kBloomCombineShift1_100, sizeof(kBloomCombineShift1_100) }`n};`n`n")
    $null = $sbBloom.Append("static constexpr BlobView kVariantsShift0[4] = {`n    { kBloomCombineShift0_25, sizeof(kBloomCombineShift0_25) },`n    { kBloomCombineShift0_50, sizeof(kBloomCombineShift0_50) },`n    { kBloomCombineShift0_75, sizeof(kBloomCombineShift0_75) },`n    { kBloomCombineShift0_100, sizeof(kBloomCombineShift0_100) }`n};`n`n")
    $null = $sbBloom.Append("} // namespace wu_bloom_dxil`n")
    Sync-Or-CheckText (Join-Path $WuWaDir 'bloom_combine_dxil.hpp') $sbBloom.ToString() 'addons\eotf_boost_wuwa_unified\bloom_combine_dxil.hpp'

    # 2B. addons\eotf_boost_wuwa_unified\wuwa_glare_dxil.hpp (5 generic + 6 PQ/scRGB specialized cs_6_0 stages)
    $sbGlare = [System.Text.StringBuilder]::new(520000)
    $null = $sbGlare.Append("#pragma once`n#include <cstddef>`n#include <cstdint>`n`nnamespace wu_glare_dxil {`n`n")
    $glareStages = @(
        @('GLARE_STAGE_EXTRACT',      'CS_BloomExtract',     'kExtract',          @()),
        @('GLARE_STAGE_EXTRACT',      'CS_BloomExtract',     'kExtractPq',        @('GLARE_FIXED_CS=1')),
        @('GLARE_STAGE_EXTRACT',      'CS_BloomExtract',     'kExtractScrgb',     @('GLARE_FIXED_CS=2')),
        @('GLARE_STAGE_DOWN',         'CS_BloomDownsample',  'kDown',             @()),
        @('GLARE_STAGE_UP',           'CS_BloomUpsample',    'kUp',               @()),
        @('GLARE_STAGE_COMP',         'CS_Composite',        'kComp',             @()),
        @('GLARE_STAGE_COMP',         'CS_Composite',        'kCompPq',           @('GLARE_FIXED_CS=1')),
        @('GLARE_STAGE_COMP',         'CS_Composite',        'kCompScrgb',        @('GLARE_FIXED_CS=2')),
        @('GLARE_STAGE_COMP_INPLACE', 'CS_CompositeInPlace', 'kCompInPlace',      @()),
        @('GLARE_STAGE_COMP_INPLACE', 'CS_CompositeInPlace', 'kCompInPlacePq',    @('GLARE_FIXED_CS=1')),
        @('GLARE_STAGE_COMP_INPLACE', 'CS_CompositeInPlace', 'kCompInPlaceScrgb', @('GLARE_FIXED_CS=2'))
    )
    $glareCsSrc = Join-Path $WuWaDir 'wuwa_glare_cs.hlsl'
    foreach ($st in $glareStages) {
        $macro = $st[0]; $entry = $st[1]; $sym = $st[2]; $extra = $st[3]
        $outBin = Join-Path $tmpDir ($sym + '.dxil')
        $dxcArgs = @(
            '-nologo', '-T', 'cs_6_0', '-E', $entry, '-O3', '-WX',
            '-Qstrip_reflect', '-Qstrip_debug', '-Qstrip_priv',
            '-I', $SharedDir, ('-D' + $macro + '=1')
        )
        foreach ($ex in $extra) { $dxcArgs += ('-D' + $ex) }
        $dxcArgs += @('-Fo', $outBin, $glareCsSrc)
        $bytes = Invoke-DxcSigned $dxc $dxcArgs $outBin $sym
        Append-ByteArray $sbGlare ($sym + '_Dxil') $bytes
    }
    $null = $sbGlare.Append("struct ShaderBlob { const uint8_t *dxil; size_t dxil_size; };`n")
    foreach ($st in $glareStages) {
        $sym = $st[2]
        $null = $sbGlare.Append("static constexpr ShaderBlob ${sym}Blob = { ${sym}_Dxil, sizeof(${sym}_Dxil) };`n")
    }
    $null = $sbGlare.Append("`n} // namespace wu_glare_dxil`n")
    Sync-Or-CheckText (Join-Path $WuWaDir 'wuwa_glare_dxil.hpp') $sbGlare.ToString() 'addons\eotf_boost_wuwa_unified\wuwa_glare_dxil.hpp'

    # 2C. Shared EOTF compute source -> both WuWa (17 DXIL) and Experimental (16 DXIL + 7 DXBC)
    $eotfMain = Join-Path $SharedDir 'fo32u2p_eotf_cs.hlsl'
    $eotfStages = @(
        @('STAGE_SETUP',        'CS_SetupAndClear',              'kSetup',                $true,  $true,  @()),
        @('STAGE_BUILD',        'CS_BuildRowHistogram',          'kBuild',                $true,  $true,  @()),
        @('STAGE_SOLVE',        'CS_SolveSmoothAndBuildLUT',     'kSolve',                $true,  $true,  @()),
        @('STAGE_HL_H',         'CS_HL_ExtractAndBilateralH',    'kHlH',                  $true,  $true,  @()),
        @('STAGE_HL_H',         'CS_HL_ExtractAndBilateralH',    'kHlHPq',                $false, $true,  @('HL_SPEC_MODE=1')),
        @('STAGE_HL_H',         'CS_HL_ExtractAndBilateralH',    'kHlHScrgb',             $false, $true,  @('HL_SPEC_MODE=2')),
        @('STAGE_HL_V',         'CS_HL_BilateralV',              'kHlV',                  $true,  $true,  @()),
        @('STAGE_MAIN',         'CS_MainBoost',                  'kMain',                 $true,  $true,  @()),
        @('STAGE_MAIN',         'CS_MainBoost',                  'kMainPqClean',          $false, $true,  @('MAIN_SPEC_MODE=1','MAIN_SPEC_CLEAN=1')),
        @('STAGE_MAIN',         'CS_MainBoost',                  'kMainScrgbClean',       $false, $true,  @('MAIN_SPEC_MODE=2','MAIN_SPEC_CLEAN=1')),
        @('STAGE_MAIN_INPLACE', 'CS_MainBoostInPlace',           'kMainInPlace',          $false, $true,  @()),
        @('STAGE_MAIN_INPLACE', 'CS_MainBoostInPlace',           'kMainInPlacePqFast',    $false, $true,  @('MAIN_SPEC_MODE=1','MAIN_SPEC_CLEAN=1','MAIN_SPEC_FAST=1')),
        @('STAGE_MAIN_INPLACE', 'CS_MainBoostInPlace',           'kMainInPlacePqFull',    $false, $true,  @('MAIN_SPEC_MODE=1','MAIN_SPEC_CLEAN=1','MAIN_SPEC_FAST=0')),
        @('STAGE_MAIN_INPLACE', 'CS_MainBoostInPlace',           'kMainInPlaceScrgbFast', $false, $true,  @('MAIN_SPEC_MODE=2','MAIN_SPEC_CLEAN=1','MAIN_SPEC_FAST=1')),
        @('STAGE_MAIN_INPLACE', 'CS_MainBoostInPlace',           'kMainInPlaceScrgbFull', $false, $true,  @('MAIN_SPEC_MODE=2','MAIN_SPEC_CLEAN=1','MAIN_SPEC_FAST=0')),
        @('STAGE_INV_SHOT',     'CS_InverseBoostForScreenshot',  'kInvShot',              $true,  $true,  @()),
        @('STAGE_HUD_APL',      'CS_MeasureHudAplDelta',         'kHudApl',               $false, $false, @())
    )

    $sbEotfWuWa = [System.Text.StringBuilder]::new(2200000)
    $null = $sbEotfWuWa.Append("#pragma once`n#include <cstddef>`n#include <cstdint>`n`nnamespace fo32_eotf_dxil {`n`n")

    $sbEotfExp = [System.Text.StringBuilder]::new(2800000)
    $null = $sbEotfExp.Append("#pragma once`n#include <cstddef>`n#include <cstdint>`n`nnamespace fo32_shaders {`n`n")

    foreach ($st in $eotfStages) {
        $macro = $st[0]; $entry = $st[1]; $sym = $st[2]; $withFxc = $st[3]; $inExp = $st[4]; $extra = $st[5]
        $outDxil = Join-Path $tmpDir ('eotf_' + $sym + '.dxil')
        $outDxbc = Join-Path $tmpDir ('eotf_' + $sym + '.cso')

        $dxcArgs = @(
            '-nologo', '-T', 'cs_6_0', '-E', $entry, '-O3', '-WX',
            '-Qstrip_reflect', '-Qstrip_debug', '-Qstrip_priv',
            '-I', $SharedDir, ('-D' + $macro + '=1')
        )
        foreach ($ex in $extra) { $dxcArgs += ('-D' + $ex) }
        $dxcArgs += @('-Fo', $outDxil, $eotfMain)
        $dxilBytes = Invoke-DxcSigned $dxc $dxcArgs $outDxil ($sym + ' (SM6.0)')

        Append-ByteArray $sbEotfWuWa ($sym + '_Dxil') $dxilBytes
        if ($inExp) {
            Append-ByteArray $sbEotfExp  ($sym + '_Dxil') $dxilBytes
        }

        if ($inExp -and $withFxc) {
            $dxbcBytes = Invoke-Fxc $fxc @(
                '/nologo', '/O3', '/WX', '/Qstrip_reflect', '/Qstrip_debug', '/Qstrip_priv',
                '/T', 'cs_5_0', '/E', $entry, '/I', $SharedDir, ('/D' + $macro + '=1'),
                '/Fo', $outDxbc, $eotfMain
            ) $outDxbc ($entry + ' (SM5.0)')
            Append-ByteArray $sbEotfExp ($sym + '_Dxbc') $dxbcBytes
        }
    }

    $null = $sbEotfWuWa.Append("struct ShaderBlob { const uint8_t *dxil; size_t dxil_size; };`n")
    foreach ($st in $eotfStages) {
        $sym = $st[2]
        $null = $sbEotfWuWa.Append("static constexpr ShaderBlob ${sym}Blob = { ${sym}_Dxil, sizeof(${sym}_Dxil) };`n")
    }
    $null = $sbEotfWuWa.Append("`n} // namespace fo32_eotf_dxil`n")
    Sync-Or-CheckText (Join-Path $WuWaDir 'fo32u2p_eotf_dxil.hpp') $sbEotfWuWa.ToString() 'addons\eotf_boost_wuwa_unified\fo32u2p_eotf_dxil.hpp'

    $null = $sbEotfExp.Append("struct ShaderBlob { const uint8_t *dxil; size_t dxil_size; const uint8_t *dxbc; size_t dxbc_size; };`n")
    foreach ($st in $eotfStages) {
        $sym = $st[2]; $withFxc = $st[3]; $inExp = $st[4]
        if (-not $inExp) { continue }
        if ($withFxc) {
            $null = $sbEotfExp.Append("static constexpr ShaderBlob ${sym}Blob = { ${sym}_Dxil, sizeof(${sym}_Dxil), ${sym}_Dxbc, sizeof(${sym}_Dxbc) };`n")
        } else {
            $null = $sbEotfExp.Append("static constexpr ShaderBlob ${sym}Blob = { ${sym}_Dxil, sizeof(${sym}_Dxil), nullptr, 0 };`n")
        }
    }
    $null = $sbEotfExp.Append("`n} // namespace fo32_shaders`n")
    Sync-Or-CheckText (Join-Path $ExpDir 'generated_shaders.hpp') $sbEotfExp.ToString() 'addons\eotf_boost_standalone_experimental\generated_shaders.hpp'
} finally {
    Remove-Item -Recurse -Force -Path $tmpDir -ErrorAction SilentlyContinue
}
