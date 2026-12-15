<#
.SYNOPSIS
    Exhaustive Windows 10 GB (Matt Mahoney) Benchmark & Parity Matrix for FreeArc / FreeArc-c.

.DESCRIPTION
    Downloads (and caches) Matt Mahoney's 10 GB corpus (10gb.zpaq) + zpaq64, then benchmarks:
      - FreeArc 0.67 legacy        (m1..m9, mex1..mex9)
      - FreeArc-c Bit-Exact mode   (m1..m9, mex1..mex9)
      - FreeArc-c -nobitexact mode (m1..m9, mex1..mex9)
    For every created archive:
      1. Records compressed size, ratio %, encoding wall time, CPU seconds, average cores used, peak RAM (MiB).
      2. Extracts with legacy unarc.exe (0.67) -> checks exit code + extracted file count & bytes -> measures wall time -> immediately deletes extracted tree.
      3. Extracts with modern unarc.exe (FreeArc-c) -> checks exit code + extracted file count & bytes -> measures wall time -> immediately deletes extracted tree.
      4. Immediately deletes the .arc archive (unless -KeepFailedArchives is set and a step failed).
    Writes incremental JSON telemetry + a Markdown comparison report after every step.

.EXAMPLE
    .\win_bench_10gb.ps1
    Runs the full 54-archive matrix (m1..m9, mex1..mex9 x 3 engines) under D/local work dir.

.EXAMPLE
    .\win_bench_10gb.ps1 -WorkDir D:\arc_bench -Preset Quick -Resume
    Runs m1, m3, m5, m9, mex9 using D:\arc_bench and resumes from prior JSON checkpoint.
#>
[CmdletBinding()]
param(
    [string]$WorkDir = "",
    [string]$CorpusDir = "",
    [string]$CorpusName = "",
    [string]$LegacyDir = "",
    [string]$ModernDir = "",
    [ValidateSet("Full", "Core", "Quick", "Custom")]
    [string]$Preset = "Full",
    [string]$CustomArgs = "",
    [string[]]$Profiles = @(),
    [string[]]$Engines = @("legacy", "bitexact", "nobitexact"),
    [ValidateSet("ByProfile", "ByEngine")]
    [string]$Order = "ByProfile",
    [Alias("mt")]
    [int]$Threads = 0,
    [ValidateSet("Normal", "AboveNormal", "High")]
    [string]$Priority = "High",
    [switch]$Resume,
    [switch]$ReuseLegacy,
    [switch]$ExcludeDefender,
    [switch]$DeleteZpaqAfterExtract,
    [switch]$KeepFailedArchives,
    [switch]$SkipLegacy,
    [ValidateSet("None", "Legacy", "Modern", "Both")]
    [string]$TestDll = "None",
    [switch]$SelfElevate,
    [switch]$NonInteractive,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$RemainingArgs = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$threadsExplicit = $PSBoundParameters.ContainsKey("Threads")
foreach ($rem in @($RemainingArgs)) {
    if ($rem -match '^(?i)-mt:?(\d+)$') {
        $parsedMt = [int]$Matches[1]
        if ($threadsExplicit -and $Threads -ne $parsedMt) {
            throw "Conflicting thread flags specified: -Threads $Threads and $rem"
        }
        $Threads = $parsedMt
        $threadsExplicit = $true
    } else {
        throw "Unknown parameter or argument '$rem'. Supported thread flags: -Threads <N>, -mt <N>, or -mt<N> (e.g. -mt10)."
    }
}

$ScriptVersion = "1.3.0"
$CorpusZpaqUrl = "https://mattmahoney.net/dc/10gb.zpaq"
$CorpusZpaqExpectedBytes = [int64]3701584921
$ZpaqZipUrl = "https://mattmahoney.net/dc/zpaq715.zip"
$Utf8NoBom = New-Object System.Text.UTF8Encoding($false)

# ------------------------------------------------------------------------------
# Elevation / Priority Helpers
# ------------------------------------------------------------------------------
function Test-IsAdmin {
    try {
        $id = [Security.Principal.WindowsIdentity]::GetCurrent()
        $p = New-Object Security.Principal.WindowsPrincipal($id)
        return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
    } catch {
        return $false
    }
}

if ($SelfElevate -and -not (Test-IsAdmin)) {
    Write-Host "[INFO] Relaunching PowerShell with Administrator privileges..." -ForegroundColor Cyan
    $argList = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"")
    foreach ($kv in $PSBoundParameters.GetEnumerator()) {
        if ($kv.Key -eq "SelfElevate" -or $kv.Key -eq "RemainingArgs" -or $kv.Key -eq "Threads") { continue }
        if ($kv.Value -is [switch]) {
            if ($kv.Value.IsPresent) { $argList += "-$($kv.Key)" }
        } elseif ($kv.Value -is [array]) {
            $argList += "-$($kv.Key)"
            $argList += ($kv.Value -join ",")
        } else {
            $argList += "-$($kv.Key)"
            $escVal = ([string]$kv.Value) -replace '"', '\"'
            $argList += "`"$escVal`""
        }
    }
    if ($threadsExplicit) {
        $argList += "-Threads"
        $argList += "$Threads"
    }
    Start-Process -FilePath "powershell.exe" -ArgumentList $argList -Verb RunAs
    exit 0
}

try {
    [System.Diagnostics.Process]::GetCurrentProcess().PriorityClass = [System.Diagnostics.ProcessPriorityClass]$Priority
} catch {
    Write-Warning "Could not set process priority to ${Priority}: $($_.Exception.Message)"
}

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

# ------------------------------------------------------------------------------
# Interactive Wizard (when launched without arguments)
# ------------------------------------------------------------------------------
function Find-BinaryPair {
    param(
        [string]$ExplicitDir,
        [string[]]$CandidateDirs,
        [string]$ArcExeName,
        [string]$UnarcExeName
    )
    $dirs = @()
    if (-not [string]::IsNullOrWhiteSpace($ExplicitDir)) { $dirs += $ExplicitDir }
    $dirs += $CandidateDirs
    foreach ($d in $dirs) {
        if ([string]::IsNullOrWhiteSpace($d) -or -not (Test-Path -LiteralPath $d)) { continue }
        $a = Join-Path $d $ArcExeName
        $u = Join-Path $d $UnarcExeName
        if ((Test-Path -LiteralPath $a) -and (Test-Path -LiteralPath $u)) {
            return @{
                Dir   = [System.IO.Path]::GetFullPath($d)
                Arc   = [System.IO.Path]::GetFullPath($a)
                Unarc = [System.IO.Path]::GetFullPath($u)
            }
        }
    }
    return $null
}

function Find-ExistingFile {
    param(
        [string]$FileName,
        [string[]]$CandidateDirs
    )
    foreach ($d in $CandidateDirs) {
        if ([string]::IsNullOrWhiteSpace($d)) { continue }
        $p = Join-Path $d $FileName
        if (Test-Path -LiteralPath $p) {
            return [System.IO.Path]::GetFullPath($p)
        }
    }
    return $null
}

function Get-PropValue {
    param($Obj, [string]$Name)
    if ($null -eq $Obj) { return $null }
    if ($Obj -is [System.Collections.IDictionary]) {
        if ($Obj.Contains($Name)) { return $Obj[$Name] }
        return $null
    }
    $p = $Obj.PSObject.Properties[$Name]
    if ($null -ne $p) { return $p.Value }
    return $null
}

$RepoRoot = Split-Path -Parent $PSScriptRoot
$DefaultModernCandidates = @(
    (Join-Path $PSScriptRoot "modern"),
    (Join-Path $RepoRoot "build\win64"),
    $PSScriptRoot,
    $RepoRoot
)
$DefaultLegacyCandidates = @(
    (Join-Path $PSScriptRoot "legacy"),
    (Join-Path $PSScriptRoot "FreeArc067\bin"),
    (Join-Path $PSScriptRoot "FreeArc067"),
    (Join-Path $RepoRoot "research_bin\FreeArc\bin"),
    "${env:ProgramFiles(x86)}\FreeArc\bin",
    "$env:ProgramFiles\FreeArc\bin"
)

function Get-CompactCpuTag {
    param([string]$CpuName)
    if ([string]::IsNullOrWhiteSpace($CpuName)) { return "CPU" }
    $s = $CpuName -replace '\(R\)', '' -replace '\(TM\)', '' -replace '\bCPU\b', '' -replace '\bProcessor\b', ''
    $s = $s -replace 'with\s+Radeon.*$', '' -replace 'w/\s*Radeon.*$', '' -replace '@.*$', ''
    $s = ($s -replace '\s+', ' ').Trim()

    if ($s -match '(?i)\bCore\s+Ultra\s+(\d)\s+([0-9A-Za-z-]+)') {
        return ("Ultra{0}-{1}" -f $Matches[1], $Matches[2])
    }
    if ($s -match '(?i)\b(i[3579]-\d{4,5}[A-Za-z0-9]*)\b') {
        return $Matches[1]
    }
    if ($s -match '(?i)\bXeon\s+([A-Za-z0-9-]+(?:\s+v\d+)?)') {
        return ("Xeon-" + ($Matches[1] -replace '\s+', ''))
    }
    if ($s -match '(?i)\bRyzen\s+(\d)\s+(?:PRO\s+)?([0-9A-Za-z]+)') {
        return ("R{0}-{1}" -f $Matches[1], $Matches[2])
    }
    if ($s -match '(?i)\bRyzen\s+Threadripper\s+(?:PRO\s+)?([0-9A-Za-z]+)') {
        return ("TR-{0}" -f $Matches[1])
    }
    if ($s -match '(?i)\bEPYC\s+([0-9A-Za-z]+)') {
        return ("EPYC-{0}" -f $Matches[1])
    }
    $clean = ($s -replace '[^A-Za-z0-9-]+', '-' -replace '-{2,}', '-').Trim('-')
    if ($clean.Length -gt 18) { $clean = $clean.Substring(0, 18).Trim('-') }
    if ([string]::IsNullOrWhiteSpace($clean)) { return "CPU" }
    return $clean
}

function Get-MachineIdentitySummary {
    $cpuTag = "CPU"
    $physC = 1
    $logT = 1
    $ramGiB = 0
    try {
        $cpus = @(Get-CimInstance Win32_Processor)
        if ($cpus.Count -gt 0) {
            $cpuTag = Get-CompactCpuTag -CpuName $cpus[0].Name
            $physC = [int]($cpus | Measure-Object -Property NumberOfCores -Sum).Sum
            $logT  = [int]($cpus | Measure-Object -Property NumberOfLogicalProcessors -Sum).Sum
        }
        $cs = Get-CimInstance Win32_ComputerSystem
        if ($cs -and $cs.TotalPhysicalMemory) {
            $ramGiB = [int][Math]::Max(1, [Math]::Round(([int64]$cs.TotalPhysicalMemory) / 1GB))
        }
    } catch { }
    $id = ("{0}-{1}C{2}T-{3}G" -f $cpuTag, $physC, $logT, $ramGiB) -replace '[^A-Za-z0-9_-]+', '-'
    return [ordered]@{
        machine_id = $id
        cpu_tag    = $cpuTag
        cores      = $physC
        threads    = $logT
        ram_gib    = $ramGiB
    }
}

function Get-SanitizedCorpusTag {
    param([string]$RawName)
    if ([string]::IsNullOrWhiteSpace($RawName)) { return "" }
    $clean = ($RawName.Trim() -replace '[^A-Za-z0-9_-]+', '-' -replace '-{2,}', '-').Trim('-_')
    if ($clean.Length -gt 40) { $clean = $clean.Substring(0, 40).Trim('-_') }
    if ([string]::IsNullOrWhiteSpace($clean)) { return "custom" }
    return $clean
}

function Resolve-EffectiveCorpusTag {
    param(
        [string]$ExplicitName,
        [string]$DirPath
    )
    if (-not [string]::IsNullOrWhiteSpace($ExplicitName)) {
        $t = Get-SanitizedCorpusTag $ExplicitName
        if ($t -match '^(?i)(?:10gb|mm_?10gb|default)$') { return "" }
        return $t
    }
    if (-not [string]::IsNullOrWhiteSpace($DirPath)) {
        $trimmed = $DirPath.Trim().TrimEnd('\', '/')
        $leaf = Split-Path -Leaf $trimmed
        if ($leaf -match '^(?i)(?:10gb|mm_?10gb)$') { return "" }
        return (Get-SanitizedCorpusTag $leaf)
    }
    return ""
}

$MachineIdentity = Get-MachineIdentitySummary
$MachineId = $MachineIdentity.machine_id
$BackupOldCheckpoint = $false

if (($PSBoundParameters.Count -eq 0) -and (-not $NonInteractive)) {
    Write-Host ("=" * 88) -ForegroundColor Cyan
    Write-Host " FreeArc / FreeArc-c Windows Benchmark - Interactive Setup (v$ScriptVersion)" -ForegroundColor Cyan
    Write-Host ("=" * 88) -ForegroundColor Cyan
    Write-Host " Tip: Press [Enter] at any prompt to keep the default value shown in brackets." -ForegroundColor DarkGray
    Write-Host ""
    try {
        $vols = @(Get-CimInstance Win32_LogicalDisk -Filter "DriveType=2 OR DriveType=3" | Sort-Object DeviceID)
        if ($vols.Count -gt 0) {
            Write-Host " Available drives:" -ForegroundColor Yellow
            foreach ($v in $vols) {
                $freeG = [Math]::Round($v.FreeSpace / 1GB, 1)
                $totG  = [Math]::Round($v.Size / 1GB, 1)
                Write-Host ("   {0}  ({1})  Free: {2,6:N1} GiB / {3,6:N1} GiB  {4}" -f $v.DeviceID, $v.FileSystem, $freeG, $totG, $v.VolumeName)
            }
            Write-Host ""
        }
    } catch { }

    $defWork = Join-Path $PSScriptRoot "win_bench_10gb_work"
    if ($defWork.Length -gt 48) { $defWork = "C:\arc_bench" }
    $inWork = Read-Host "1) Working directory for temp/extract/reports (short path recommended) [$defWork]"
    $WorkDir = if ([string]::IsNullOrWhiteSpace($inWork)) { $defWork } else { $inWork.Trim().Trim('"') }

    $detected10Gb = $null
    $detectedCustomLocal = $null
    foreach ($c in @((Join-Path $PSScriptRoot "mm_10gb"), (Join-Path $PSScriptRoot "10gb"), (Join-Path $PSScriptRoot "corpus"), (Join-Path $WorkDir "corpus"))) {
        if (-not (Test-Path -LiteralPath $c)) { continue }
        $sub10 = Join-Path $c "10gb"
        $probeDir = if (Test-Path -LiteralPath $sub10) { $sub10 } else { $c }
        $leaf = Split-Path -Leaf ($c.TrimEnd('\', '/'))
        if ($leaf -match '^(?i)(?:mm_10gb|10gb)$' -or (Test-Path -LiteralPath $sub10)) {
            $detected10Gb = $probeDir
            break
        }
        $nFiles = 0
        try {
            $nFiles = @([System.IO.Directory]::EnumerateFiles($probeDir, "*", [System.IO.SearchOption]::AllDirectories) | Select-Object -First 79000).Count
        } catch { }
        if ($nFiles -ge 79000) {
            $detected10Gb = $probeDir
            break
        } elseif ($null -eq $detectedCustomLocal -and $nFiles -gt 0) {
            $detectedCustomLocal = $probeDir
        }
    }

    if ($detectedCustomLocal -and -not $detected10Gb) {
        Write-Host ("   Corpus choices: [1] Detected local folder ({0})  [2] Matt Mahoney 10 GB (download/cache)  [3] Other folder" -f $detectedCustomLocal) -ForegroundColor DarkGray
        $inCMode = Read-Host "2) Select corpus source [1]"
        switch ($inCMode.Trim()) {
            "2" { $CorpusDir = "" }
            "3" {
                $inCustom = Read-Host "   Enter custom corpus folder path"
                if (-not [string]::IsNullOrWhiteSpace($inCustom)) { $CorpusDir = $inCustom.Trim().Trim('"') }
            }
            default { $CorpusDir = $detectedCustomLocal }
        }
    } else {
        $cHint = if ($detected10Gb) { "auto: Matt Mahoney 10 GB ($detected10Gb)" } else { "auto: download 10gb.zpaq ~3.45 GiB into WorkDir" }
        $inCorpus = Read-Host "2) Corpus folder path (Enter=$cHint, or custom folder)"
        if (-not [string]::IsNullOrWhiteSpace($inCorpus)) {
            $CorpusDir = $inCorpus.Trim().Trim('"')
        }
    }

    $wizCorpusTag = Resolve-EffectiveCorpusTag -ExplicitName $CorpusName -DirPath $CorpusDir
    if (-not [string]::IsNullOrWhiteSpace($CorpusDir)) {
        $defTag = if ($wizCorpusTag) { $wizCorpusTag } else { "10gb" }
        $inTag = Read-Host "   -> Corpus tag for reports/logs [$defTag]"
        if (-not [string]::IsNullOrWhiteSpace($inTag)) {
            $CorpusName = $inTag.Trim()
            $wizCorpusTag = Resolve-EffectiveCorpusTag -ExplicitName $CorpusName -DirPath $CorpusDir
        }
    }

    $detMod = Find-BinaryPair -ExplicitDir "" -CandidateDirs $DefaultModernCandidates -ArcExeName "arc.exe" -UnarcExeName "unarc.exe"
    $mHint = if ($detMod) { $detMod.Dir } else { "NOT FOUND - please enter folder containing arc.exe & unarc.exe" }
    $inMod = Read-Host "3) FreeArc-c modern binaries folder [$mHint]"
    if (-not [string]::IsNullOrWhiteSpace($inMod)) { $ModernDir = $inMod.Trim().Trim('"') }

    $detLeg = Find-BinaryPair -ExplicitDir "" -CandidateDirs ($DefaultLegacyCandidates + @((Join-Path $WorkDir "FreeArc067\bin"))) -ArcExeName "Arc.exe" -UnarcExeName "unarc.exe"
    if ($detLeg) {
        $inLeg = Read-Host "4) FreeArc 0.67 legacy folder (Enter=keep, 'S'=skip legacy) [$($detLeg.Dir)]"
        if ($inLeg -match '^[sS]') {
            $SkipLegacy = $true
        } elseif (-not [string]::IsNullOrWhiteSpace($inLeg)) {
            $LegacyDir = $inLeg.Trim().Trim('"')
        }
    } else {
        $inLeg = Read-Host "4) FreeArc 0.67 legacy folder (not auto-detected; Enter to skip legacy)"
        if ([string]::IsNullOrWhiteSpace($inLeg) -or ($inLeg -match '^[sS]')) {
            $SkipLegacy = $true
        } else {
            $LegacyDir = $inLeg.Trim().Trim('"')
        }
    }

    Write-Host "   Presets: [1] Full (m1..m9 + mex1..mex9)  [2] Core (m1..m9)  [3] Quick (m1,m3,m5,m9,mex9)  [4] Custom (custom CLI flags)" -ForegroundColor DarkGray
    $inPre = Read-Host "5) Select preset [1]"
    switch ($inPre.Trim()) {
        "2" { $Preset = "Core" }
        "3" { $Preset = "Quick" }
        "4" {
            $Preset = "Custom"
            $inCust = Read-Host "   5b) Custom arc flags (e.g. -m5 -dsgerpn or -msrep+lzma) [-m5]"
            $CustomArgs = if ([string]::IsNullOrWhiteSpace($inCust)) { "-m5" } else { $inCust.Trim() }
            if ($SkipLegacy) {
                Write-Host "   Engines: [1] Modern all (bitexact + nobitexact)  [2] bitexact only  [3] nobitexact only" -ForegroundColor DarkGray
                $inEng = Read-Host "   5c) Select engines [1]"
                switch ($inEng.Trim()) {
                    "2" { $Engines = @("bitexact") }
                    "3" { $Engines = @("nobitexact") }
                    default { $Engines = @("bitexact", "nobitexact") }
                }
            } else {
                Write-Host "   Engines: [1] All (legacy, bitexact, nobitexact)  [2] legacy vs bitexact  [3] modern only (bitexact, nobitexact)  [4] bitexact only" -ForegroundColor DarkGray
                $inEng = Read-Host "   5c) Select engines [1]"
                switch ($inEng.Trim()) {
                    "2" { $Engines = @("legacy", "bitexact") }
                    "3" { $Engines = @("bitexact", "nobitexact"); $SkipLegacy = $true }
                    "4" { $Engines = @("bitexact"); $SkipLegacy = $true }
                    default { $Engines = @("legacy", "bitexact", "nobitexact") }
                }
            }
        }
        default { $Preset = "Full" }
    }

    Write-Host "   Order:   [1] ByProfile (legacy/bitexact/nobitexact per -mX)  [2] ByEngine (legacy -> bitexact -> nobitexact)" -ForegroundColor DarkGray
    $inOrd = Read-Host "6) Select execution order [1]"
    if ($inOrd.Trim() -eq "2") { $Order = "ByEngine" } else { $Order = "ByProfile" }

    $inThr = Read-Host "7) Thread limit (-mtN) [Enter = auto all cores]"
    if (-not [string]::IsNullOrWhiteSpace($inThr) -and ($inThr.Trim() -match '^(?i)(?:-mt:?)?(\d+)$')) {
        $Threads = [int]$Matches[1]
    }

    $workFull = [System.IO.Path]::GetFullPath($WorkDir)
    $repDirTmp = Join-Path $workFull "reports"
    $wizSuffix = if ($Preset -eq "Custom") { "_custom" } else { "" }
    if (-not [string]::IsNullOrWhiteSpace($wizCorpusTag)) {
        $idJson = Join-Path $repDirTmp ("bench_results_{0}_{1}{2}.json" -f $MachineId, $wizCorpusTag, $wizSuffix)
        $prevJson = if (Test-Path -LiteralPath $idJson) { $idJson } else { $null }
    } else {
        $idJson = Join-Path $repDirTmp ("bench_results_{0}{1}.json" -f $MachineId, $wizSuffix)
        $legJson = Join-Path $repDirTmp "bench_results.json"
        $prevJson = if (Test-Path -LiteralPath $idJson) { $idJson } elseif ((-not $wizSuffix) -and (Test-Path -LiteralPath $legJson)) { $legJson } else { $null }
    }
    if ($prevJson) {
        $runCount = 0
        $legPassCount = 0
        try {
            $pj = Get-Content -LiteralPath $prevJson -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($pj -and $pj.runs) {
                foreach ($prop in $pj.runs.PSObject.Properties) {
                    $runCount++
                    if ($prop.Name.StartsWith("legacy_") -and $prop.Value.all_ok -eq $true) {
                        $legPassCount++
                    }
                }
            }
        } catch { }
        Write-Host ("8) Existing checkpoint found: {0} ({1} runs, {2} legacy PASS)" -f $prevJson, $runCount, $legPassCount) -ForegroundColor Cyan
        Write-Host "   [1] Resume missing/failed  [2] Reuse legacy & retest modern only  [3] Fresh run (backup old JSON)" -ForegroundColor DarkGray
        $inMode = Read-Host "   Select checkpoint mode [1]"
        switch ($inMode.Trim()) {
            "2" { $ReuseLegacy = $true; $Resume = $false }
            "3" { $BackupOldCheckpoint = $true; $Resume = $false; $ReuseLegacy = $false }
            default { $Resume = $true }
        }
    }

    if (Test-IsAdmin) {
        try {
            $mp = Get-MpComputerStatus -ErrorAction SilentlyContinue
            if ($mp -and $mp.RealTimeProtectionEnabled) {
                $inDef = Read-Host "9) Windows Defender Real-Time is ON. Add Defender exclusion for WorkDir? [Y/n]"
                if ($inDef -notmatch '^[nN]') { $ExcludeDefender = $true }
            }
        } catch { }
    }

    if ([string]::IsNullOrWhiteSpace($CorpusDir) -and (-not $detected10Gb)) {
        $inDz = Read-Host "10) Delete downloaded 10gb.zpaq (~3.45 GiB) after corpus extraction? [y/N]"
        if ($inDz -match '^[yY]') { $DeleteZpaqAfterExtract = $true }
    }

    $inKf = Read-Host "11) Keep .arc file ONLY when a test fails (otherwise delete every .arc)? [y/N]"
    if ($inKf -match '^[yY]') { $KeepFailedArchives = $true }

    $wizModDir = if (-not [string]::IsNullOrWhiteSpace($ModernDir)) { $ModernDir } elseif ($detMod) { $detMod.Dir } else { "" }
    $wizModDllCandidates = @($wizModDir) + $DefaultModernCandidates + @((Join-Path $RepoRoot "bench"))
    $detModDll = Find-ExistingFile -FileName "unarc.dll" -CandidateDirs $wizModDllCandidates
    $detModDllBench = Find-ExistingFile -FileName "unarc_dll_bench.exe" -CandidateDirs $wizModDllCandidates

    $wizLegDir = if (-not [string]::IsNullOrWhiteSpace($LegacyDir)) { $LegacyDir } elseif ($detLeg) { $detLeg.Dir } else { "" }
    $wizLegDllCandidates = @($wizLegDir) + $DefaultLegacyCandidates + @(
        (Join-Path $RepoRoot "research_bin\FreeArc\Addons\Unarc-DLL"),
        (Join-Path $RepoRoot "bench"),
        $PSScriptRoot
    )
    $detLegDll = Find-ExistingFile -FileName "unarc.dll" -CandidateDirs $wizLegDllCandidates
    $detLegDllBench = Find-ExistingFile -FileName "unarc_dll_bench32.exe" -CandidateDirs $wizLegDllCandidates

    $hasModDll = ($null -ne $detModDll) -and ($null -ne $detModDllBench)
    $hasLegDll = ($null -ne $detLegDll) -and ($null -ne $detLegDllBench)
    if ($hasModDll -or $hasLegDll) {
        $dllOpts = @("[1] No")
        if ($hasLegDll) { $dllOpts += "[2] Legacy 0.67 unarc.dll (32-bit)" }
        if ($hasModDll) { $dllOpts += "[3] Modern FreeArc-c unarc.dll (drop-in FreeArcExtract)" }
        if ($hasLegDll -and $hasModDll) { $dllOpts += "[4] Both (Legacy 0.67 -> Modern FreeArc-c)" }
        Write-Host ("   unarc.dll tests (on top of unarc.exe): {0}" -f ($dllOpts -join "  ")) -ForegroundColor DarkGray
        $inDll = Read-Host "12) Also benchmark extraction with unarc.dll? [1]"
        switch ($inDll.Trim()) {
            "2" { if ($hasLegDll) { $TestDll = "Legacy" } else { Write-Warning "Legacy unarc.dll/host not found; skipping." } }
            "3" { if ($hasModDll) { $TestDll = "Modern" } else { Write-Warning "Modern unarc.dll/host not found; skipping." } }
            "4" {
                if ($hasLegDll -and $hasModDll) { $TestDll = "Both" }
                elseif ($hasModDll) { $TestDll = "Modern"; Write-Warning "Legacy unarc.dll/host not found; running Modern DLL only." }
                elseif ($hasLegDll) { $TestDll = "Legacy"; Write-Warning "Modern unarc.dll/host not found; running Legacy DLL only." }
            }
            default { $TestDll = "None" }
        }
    } else {
        Write-Host "   [INFO] unarc.dll or host bench executables not found; skipping unarc.dll test option." -ForegroundColor DarkGray
    }

    Write-Host ""
    $null = Read-Host "Configuration ready. Press [Enter] to start benchmark (or Ctrl+C to abort)"
}

# ------------------------------------------------------------------------------
# Path Resolution
# ------------------------------------------------------------------------------
if ([string]::IsNullOrWhiteSpace($WorkDir)) {
    $WorkDir = Join-Path $PSScriptRoot "win_bench_10gb_work"
}
$WorkDir = [System.IO.Path]::GetFullPath($WorkDir)

$CorpusTag  = Resolve-EffectiveCorpusTag -ExplicitName $CorpusName -DirPath $CorpusDir
$CorpusLabel = if ($CorpusTag) { $CorpusTag } else { "Matt Mahoney 10 GB" }

$DownloadDir = Join-Path $WorkDir "downloads"
$ToolsDir    = Join-Path $WorkDir "tools"
$ExtractDir  = Join-Path $WorkDir "extract"
$ArcTmpDir   = Join-Path $WorkDir "tmp"
$ArchivesDir = Join-Path $WorkDir "archives"
$LogsBaseDir = Join-Path $WorkDir "logs"
$LogsDir     = if ($CorpusTag) { Join-Path $LogsBaseDir $CorpusTag } else { $LogsBaseDir }
$ReportsDir  = Join-Path $WorkDir "reports"

foreach ($d in @($WorkDir, $DownloadDir, $ToolsDir, $ExtractDir, $ArcTmpDir, $ArchivesDir, $LogsBaseDir, $LogsDir, $ReportsDir)) {
    if (-not (Test-Path -LiteralPath $d)) {
        New-Item -ItemType Directory -Path $d -Force | Out-Null
    }
}

$ReportSuffix = if (-not [string]::IsNullOrWhiteSpace($CustomArgs) -or $Preset -eq "Custom") { "_custom" } else { "" }
if ($CorpusTag) {
    $JsonReportPath = Join-Path $ReportsDir ("bench_results_{0}_{1}{2}.json" -f $MachineId, $CorpusTag, $ReportSuffix)
    $MdReportPath   = Join-Path $ReportsDir ("bench_report_{0}_{1}{2}.md" -f $MachineId, $CorpusTag, $ReportSuffix)
    $LegacyJsonPath = ""
} else {
    $JsonReportPath = Join-Path $ReportsDir ("bench_results_{0}{1}.json" -f $MachineId, $ReportSuffix)
    $MdReportPath   = Join-Path $ReportsDir ("bench_report_{0}{1}.md" -f $MachineId, $ReportSuffix)
    $LegacyJsonPath = if ($ReportSuffix) { "" } else { Join-Path $ReportsDir "bench_results.json" }
}

$ModernBins = Find-BinaryPair `
    -ExplicitDir $ModernDir `
    -CandidateDirs $DefaultModernCandidates `
    -ArcExeName "arc.exe" `
    -UnarcExeName "unarc.exe"

if ($null -eq $ModernBins) {
    throw "Modern FreeArc-c binaries (arc.exe, unarc.exe) not found. Pass -ModernDir <path> or place them in .\modern\ or build\win64\."
}

$LegacyBins = Find-BinaryPair `
    -ExplicitDir $LegacyDir `
    -CandidateDirs ($DefaultLegacyCandidates + @((Join-Path $WorkDir "FreeArc067\bin"))) `
    -ArcExeName "Arc.exe" `
    -UnarcExeName "unarc.exe"

if ($null -eq $LegacyBins) {
    if ($SkipLegacy) {
        Write-Warning "Legacy FreeArc 0.67 binaries (Arc.exe, unarc.exe) not found; continuing without legacy engine (-SkipLegacy)."
        $Engines = @($Engines | Where-Object { $_ -ne "legacy" })
    } else {
        throw ("Legacy FreeArc 0.67 binaries (Arc.exe, unarc.exe) not found. " +
               "Install FreeArc 0.67 or pass -LegacyDir <path-to-FreeArc\bin> (or -SkipLegacy to skip legacy comparison).")
    }
}

$ModernDllSearchDirs = @($ModernBins.Dir) + $DefaultModernCandidates + @((Join-Path $RepoRoot "bench"))
$ModernDllPath = Find-ExistingFile -FileName "unarc.dll" -CandidateDirs $ModernDllSearchDirs
$ModernDllBenchExe = Find-ExistingFile -FileName "unarc_dll_bench.exe" -CandidateDirs $ModernDllSearchDirs

$LegacyDllSearchDirs = @($(if ($LegacyBins) { $LegacyBins.Dir } elseif (-not [string]::IsNullOrWhiteSpace($LegacyDir)) { $LegacyDir } else { "" })) + $DefaultLegacyCandidates + @(
    (Join-Path $RepoRoot "research_bin\FreeArc\Addons\Unarc-DLL"),
    (Join-Path $RepoRoot "bench"),
    $PSScriptRoot
)
$LegacyDllPath = Find-ExistingFile -FileName "unarc.dll" -CandidateDirs $LegacyDllSearchDirs
$LegacyDllBenchExe = Find-ExistingFile -FileName "unarc_dll_bench32.exe" -CandidateDirs $LegacyDllSearchDirs

$RunDllLegacy = ($TestDll -eq "Legacy") -or ($TestDll -eq "Both")
$RunDllModern = ($TestDll -eq "Modern") -or ($TestDll -eq "Both")

if ($RunDllLegacy) {
    if (-not $LegacyDllPath) {
        throw "Legacy 0.67 unarc.dll not found (searched legacy dirs and research_bin\FreeArc\Addons\Unarc-DLL). Required for -TestDll $TestDll."
    }
    if (-not $LegacyDllBenchExe) {
        throw "unarc_dll_bench32.exe not found (required to load 32-bit legacy unarc.dll for -TestDll $TestDll)."
    }
}
if ($RunDllModern) {
    if (-not $ModernDllPath) {
        throw "Modern unarc.dll not found (searched '$($ModernBins.Dir)' and fallback dirs). Required for -TestDll $TestDll."
    }
    if (-not $ModernDllBenchExe) {
        throw "unarc_dll_bench.exe not found (searched '$($ModernBins.Dir)' and fallback dirs). Required for -TestDll $TestDll."
    }
}

# ------------------------------------------------------------------------------
# Fast Directory Cleanup & Tree Stats (handles 79k+ files, read-only, long paths)
# ------------------------------------------------------------------------------
function Remove-FastDir {
    param([Parameter(Mandatory=$true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return }
    # Remove read-only/system/hidden attributes and delete fast via cmd rd
    $null = & cmd.exe /c "rd /s /q `"$Path`" 2>nul"
    if (Test-Path -LiteralPath $Path) {
        $emptyDir = Join-Path $ArcTmpDir "_empty_wipe"
        if (-not (Test-Path -LiteralPath $emptyDir)) {
            New-Item -ItemType Directory -Path $emptyDir -Force | Out-Null
        }
        $null = & robocopy.exe "$emptyDir" "$Path" /MIR /R:1 /W:1 /NFL /NDL /NJH /NJS /NC /NS /NP
        $null = & cmd.exe /c "rd /s /q `"$Path`" 2>nul"
        $null = & cmd.exe /c "rd /s /q `"$emptyDir`" 2>nul"
    }
    if (Test-Path -LiteralPath $Path) {
        Remove-Item -LiteralPath $Path -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Clear-DirContents {
    param([Parameter(Mandatory=$true)][string]$Path)
    Remove-FastDir -Path $Path
    New-Item -ItemType Directory -Path $Path -Force | Out-Null
}

function Get-TreeStats {
    param([Parameter(Mandatory=$true)][string]$Path)
    $di = New-Object System.IO.DirectoryInfo($Path)
    if (-not $di.Exists) {
        return @{ FileCount = 0; TotalBytes = [int64]0 }
    }
    [int64]$count = 0
    [int64]$bytes = 0
    $stack = New-Object System.Collections.Generic.Stack[System.IO.DirectoryInfo]
    $stack.Push($di)
    while ($stack.Count -gt 0) {
        $cur = $stack.Pop()
        try {
            foreach ($f in $cur.EnumerateFiles()) {
                if (($f.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
                $count++
                $bytes += $f.Length
            }
            foreach ($sub in $cur.EnumerateDirectories()) {
                if (($sub.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
                $stack.Push($sub)
            }
        } catch {
            Write-Warning "Error scanning $($cur.FullName): $($_.Exception.Message)"
        }
    }
    return @{ FileCount = $count; TotalBytes = $bytes }
}

function Format-Duration {
    param([double]$Seconds)
    if ($Seconds -lt 0) { return "00:00" }
    $ts = [TimeSpan]::FromSeconds([Math]::Round($Seconds))
    if ($ts.TotalHours -ge 1) {
        return ("{0:00}h{1:00}m{2:00}s" -f [int][Math]::Floor($ts.TotalHours), $ts.Minutes, $ts.Seconds)
    }
    return ("{0:00}m{1:00}s" -f $ts.Minutes, $ts.Seconds)
}

function Format-Bytes {
    param([int64]$Bytes)
    if ($Bytes -ge 1GB) { return ("{0:N2} GiB" -f ($Bytes / 1GB)) }
    if ($Bytes -ge 1MB) { return ("{0:N2} MiB" -f ($Bytes / 1MB)) }
    if ($Bytes -ge 1KB) { return ("{0:N1} KiB" -f ($Bytes / 1KB)) }
    return "$Bytes B"
}

# ------------------------------------------------------------------------------
# Win32 Native Memory / IO / CPU Helpers
# ------------------------------------------------------------------------------
$Win32HelperLoaded = $false
try {
    $win32Code = @"
using System;
using System.Runtime.InteropServices;

public static class ArcBenchWin32 {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
    public class MEMORYSTATUSEX {
        public uint dwLength;
        public uint dwMemoryLoad;
        public ulong ullTotalPhys;
        public ulong ullAvailPhys;
        public ulong ullTotalPageFile;
        public ulong ullAvailPageFile;
        public ulong ullTotalVirtual;
        public ulong ullAvailVirtual;
        public ulong ullAvailExtendedVirtual;
        public MEMORYSTATUSEX() {
            this.dwLength = (uint)Marshal.SizeOf(typeof(MEMORYSTATUSEX));
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct IO_COUNTERS {
        public ulong ReadOperationCount;
        public ulong WriteOperationCount;
        public ulong OtherOperationCount;
        public ulong ReadTransferCount;
        public ulong WriteTransferCount;
        public ulong OtherTransferCount;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Auto, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool GlobalMemoryStatusEx([In, Out] MEMORYSTATUSEX lpBuffer);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool GetProcessIoCounters(IntPtr ProcessHandle, out IO_COUNTERS IoCounters);

    [DllImport("kernel32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool IsProcessorFeaturePresent(uint ProcessorFeature);
}
"@
    Add-Type -TypeDefinition $win32Code -Language CSharp -ErrorAction Stop
    $Win32HelperLoaded = $true
} catch {
    $Win32HelperLoaded = $false
}

function Get-MemorySnapshot {
    $res = @{ AvailPhysMiB = $null; TotalPageFileMiB = $null; AvailPageFileMiB = $null }
    if ($Win32HelperLoaded) {
        try {
            $ms = New-Object ArcBenchWin32+MEMORYSTATUSEX
            if ([ArcBenchWin32]::GlobalMemoryStatusEx($ms)) {
                $res.AvailPhysMiB     = [Math]::Round($ms.ullAvailPhys / 1MB, 1)
                $res.TotalPageFileMiB = [Math]::Round($ms.ullTotalPageFile / 1MB, 1)
                $res.AvailPageFileMiB = [Math]::Round($ms.ullAvailPageFile / 1MB, 1)
                return $res
            }
        } catch { }
    }
    return $res
}

function Get-BinaryMeta {
    param([string]$ExePath)
    if ([string]::IsNullOrWhiteSpace($ExePath) -or -not (Test-Path -LiteralPath $ExePath)) { return $null }
    $fi = Get-Item -LiteralPath $ExePath
    $sha = $null
    try {
        $sha = (Get-FileHash -LiteralPath $ExePath -Algorithm SHA256 -ErrorAction Stop).Hash.ToLowerInvariant()
    } catch { }
    $fver = $null
    try {
        $vi = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($ExePath)
        if ($vi -and $vi.FileVersion) { $fver = $vi.FileVersion.Trim() }
    } catch { }
    $banner = @()
    try {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $ExePath
        $psi.Arguments = ""
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError  = $true
        $psi.RedirectStandardInput  = $true
        $p = New-Object System.Diagnostics.Process
        $p.StartInfo = $psi
        $null = $p.Start()
        $p.StandardInput.Close()
        $tOut = $p.StandardOutput.ReadToEndAsync()
        $null = $p.WaitForExit(3000)
        if (-not $p.HasExited) { try { $p.Kill() } catch { } }
        $raw = $tOut.GetAwaiter().GetResult()
        $banner = @($raw -split "`r?`n" | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -First 3)
    } catch { }
    return [ordered]@{
        path           = $fi.FullName
        size_bytes     = [int64]$fi.Length
        last_write_utc = $fi.LastWriteTimeUtc.ToString("o")
        sha256         = $sha
        sha256_short   = if ($sha -and $sha.Length -ge 12) { $sha.Substring(0, 12) } else { $sha }
        file_version   = $fver
        banner         = $banner
    }
}

function Format-NtStatusDescription {
    param([int]$ExitCode)
    $hex = ("0x{0:X8}" -f ([uint32]([BitConverter]::ToUInt32([BitConverter]::GetBytes($ExitCode), 0))))
    switch ($hex) {
        "0xC00000FD" { return "STATUS_STACK_OVERFLOW" }
        "0xC0000005" { return "STATUS_ACCESS_VIOLATION" }
        "0xC000001D" { return "STATUS_ILLEGAL_INSTRUCTION" }
        "0xC0000094" { return "STATUS_INTEGER_DIVIDE_BY_ZERO" }
        "0xC0000017" { return "STATUS_NO_MEMORY" }
        "0xC000013A" { return "STATUS_CONTROL_C_EXIT" }
        "0xE06D7363" { return "MSVC_CPP_EXCEPTION" }
        default { return $null }
    }
}

function Get-ArchiveBlockSummary {
    param([string]$ArcPath)
    if ($null -eq $LegacyBins -or -not (Test-Path -LiteralPath $ArcPath)) { return $null }
    try {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $LegacyBins.Arc
        $psi.Arguments = "lt `"$ArcPath`""
        $psi.WorkingDirectory = $WorkDir
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError  = $true
        $p = New-Object System.Diagnostics.Process
        $p.StartInfo = $psi
        $null = $p.Start()
        $tOut = $p.StandardOutput.ReadToEndAsync()
        $null = $p.WaitForExit(30000)
        if (-not $p.HasExited) { try { $p.Kill() } catch { }; return $null }
        $raw = $tOut.GetAwaiter().GetResult()
        if ($p.ExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($raw)) { return $null }

        $solidBlocks = $null
        $compMemStr = $null
        $decMemStr  = $null
        $dictStr    = $null
        $byMethod = @{}
        $inTable = $false
        foreach ($line in ($raw -split "`r?`n")) {
            $tr = $line.Trim()
            if ($tr -match '^Solid blocks:\s*(\d+)') { $solidBlocks = [int]$Matches[1]; continue }
            if ($tr -match '^Compression memory:\s*(.+)$') { $compMemStr = $Matches[1].Trim(); continue }
            if ($tr -match '^Decompression memory:\s*(.+)$') { $decMemStr = $Matches[1].Trim(); continue }
            if ($tr -match '^Dictionary:\s*(.+)$') { $dictStr = $Matches[1].Trim(); continue }
            if ($tr -match '^-+$') { $inTable = -not $inTable; continue }
            if ($inTable -and $tr -match '^[\d,]+\s+([\d,]+)\s+([\d,]+)\s+([\d,]+)\s+(.+)$') {
                $sz  = [int64]($Matches[1] -replace ',', '')
                $csz = [int64]($Matches[2] -replace ',', '')
                $fc  = [int64]($Matches[3] -replace ',', '')
                $mth = $Matches[4].Trim()
                $grpKey = $mth
                if ($sz -lt 1048576) {
                    $grpKey = ($mth -replace ':\d+(?:kb|mb|gb|b)', '')
                }
                if (-not $byMethod.ContainsKey($grpKey)) {
                    $byMethod[$grpKey] = @{
                        method      = $grpKey
                        blocks      = [int]0
                        files       = [int64]0
                        raw_bytes   = [int64]0
                        packed_bytes = [int64]0
                    }
                }
                $byMethod[$grpKey].blocks++
                $byMethod[$grpKey].files += $fc
                $byMethod[$grpKey].raw_bytes += $sz
                $byMethod[$grpKey].packed_bytes += $csz
            }
        }
        $methodsList = @($byMethod.Values | Sort-Object -Property raw_bytes -Descending | ForEach-Object {
            [ordered]@{
                method       = $_.method
                blocks       = $_.blocks
                files        = $_.files
                raw_bytes    = $_.raw_bytes
                packed_bytes = $_.packed_bytes
            }
        })
        return [ordered]@{
            solid_blocks   = $solidBlocks
            comp_mem       = $compMemStr
            decomp_mem     = $decMemStr
            dictionary     = $dictStr
            methods_summary = $methodsList
        }
    } catch {
        return $null
    }
}

# ------------------------------------------------------------------------------
# System Telemetry & Defender Check
# ------------------------------------------------------------------------------
function Get-MachineInfo {
    $isAdmin = Test-IsAdmin
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $os  = Get-CimInstance Win32_OperatingSystem
    $cs  = Get-CimInstance Win32_ComputerSystem
    $dimms = @(Get-CimInstance Win32_PhysicalMemory)

    $driveLetter = [System.IO.Path]::GetPathRoot($WorkDir).TrimEnd('\')
    $vol = Get-CimInstance Win32_LogicalDisk -Filter ("DeviceID='{0}'" -f $driveLetter)

    $diskMedia = "Unknown"
    $diskMediaType = "Unknown"
    $diskBusType = "Unknown"
    try {
        $dl = $driveLetter.TrimEnd(':')
        $part = Get-Partition -DriveLetter $dl -ErrorAction SilentlyContinue
        if ($part) {
            $pd = Get-PhysicalDisk | Where-Object { $_.DeviceId -eq $part.DiskNumber } | Select-Object -First 1
            if ($pd) {
                $diskMediaType = "$($pd.MediaType)"
                $diskBusType = "$($pd.BusType)"
                $diskMedia = "$($pd.FriendlyName) ($diskMediaType, $diskBusType)"
            }
        }
    } catch { }

    $powerPlan = "Unknown"
    try {
        $pp = & powercfg.exe /getactivescheme 2>$null
        if ($pp) { $powerPlan = ($pp -join " ").Trim() }
    } catch { }

    $defenderRtp = $null
    $defenderExcluded = $false
    $defenderProcExcl = $false
    try {
        $mpStatus = Get-MpComputerStatus -ErrorAction SilentlyContinue
        $mpPref   = Get-MpPreference -ErrorAction SilentlyContinue
        if ($mpStatus) { $defenderRtp = [bool]$mpStatus.RealTimeProtectionEnabled }
        if ($mpPref -and $mpPref.ExclusionPath) {
            foreach ($ex in $mpPref.ExclusionPath) {
                if ($WorkDir.StartsWith($ex, [System.StringComparison]::OrdinalIgnoreCase)) {
                    $defenderExcluded = $true
                    break
                }
            }
        }
        if ($ExcludeDefender -and $isAdmin -and -not $defenderExcluded) {
            Add-MpPreference -ExclusionPath $WorkDir -ErrorAction Stop
            $defenderExcluded = $true
        }
        if ($mpPref -and $mpPref.ExclusionProcess) {
            $procList = @($mpPref.ExclusionProcess)
            if ($procList -contains "arc.exe" -and $procList -contains "unarc.exe") {
                $defenderProcExcl = $true
            }
        }
    } catch { }

    $ramTotalBytes = [int64]$cs.TotalPhysicalMemory
    $ramSpeeds = @($dimms | Where-Object { $_.Speed } | Select-Object -ExpandProperty Speed -Unique)
    $ramCaps = @($dimms | Where-Object { $_.Capacity } | ForEach-Object { [int][Math]::Round(([int64]$_.Capacity) / 1GB) })
    $memSnap = Get-MemorySnapshot
    $avx2 = $null
    if ($Win32HelperLoaded) {
        try { $avx2 = [bool][ArcBenchWin32]::IsProcessorFeaturePresent(40) } catch { }
    }

    return [ordered]@{
        machine_id              = $MachineId
        hostname                = $env:COMPUTERNAME
        timestamp_utc           = [DateTime]::UtcNow.ToString("o")
        script_version          = $ScriptVersion
        powershell_version      = $PSVersionTable.PSVersion.ToString()
        is_admin                = $isAdmin
        process_priority        = $Priority
        os_caption              = $os.Caption
        os_version              = $os.Version
        os_build                = $os.BuildNumber
        cpu_arch                = $env:PROCESSOR_ARCHITECTURE
        cpu_name                = ($cpu.Name -replace '\s+', ' ').Trim()
        cpu_physical_cores      = [int](Get-CimInstance Win32_Processor | Measure-Object -Property NumberOfCores -Sum).Sum
        cpu_logical_threads     = [int](Get-CimInstance Win32_Processor | Measure-Object -Property NumberOfLogicalProcessors -Sum).Sum
        cpu_max_clock_mhz       = [int]$cpu.MaxClockSpeed
        cpu_l3_cache_kb         = [int]$cpu.L3CacheSize
        avx2_supported          = $avx2
        ram_total_gib           = [Math]::Round($ramTotalBytes / 1GB, 2)
        ram_free_start_gib      = [Math]::Round(($os.FreePhysicalMemory * 1KB) / 1GB, 2)
        ram_available_start_mib = $memSnap.AvailPhysMiB
        pagefile_total_mib      = $memSnap.TotalPageFileMiB
        pagefile_free_start_mib = $memSnap.AvailPageFileMiB
        ram_dimm_count          = $dimms.Count
        ram_dimm_capacities_gib = $ramCaps
        ram_speeds_mhz          = $ramSpeeds
        work_drive              = $driveLetter
        work_filesystem         = if ($vol) { $vol.FileSystem } else { "Unknown" }
        work_free_start_gib     = if ($vol) { [Math]::Round($vol.FreeSpace / 1GB, 2) } else { $null }
        work_disk_model         = $diskMedia
        work_disk_media_type    = $diskMediaType
        work_disk_bus_type      = $diskBusType
        system_temp_dir         = [System.IO.Path]::GetTempPath()
        power_plan              = $powerPlan
        defender_realtime       = $defenderRtp
        defender_workdir_excl   = $defenderExcluded
        defender_process_excl   = $defenderProcExcl
    }
}

$Machine = Get-MachineInfo
$BinariesMeta = [ordered]@{
    modern_dir       = $ModernBins.Dir
    legacy_dir       = if ($LegacyBins) { $LegacyBins.Dir } else { $null }
    modern_arc       = Get-BinaryMeta -ExePath $ModernBins.Arc
    modern_unarc     = Get-BinaryMeta -ExePath $ModernBins.Unarc
    modern_unarc_dll = if ($ModernDllPath) { Get-BinaryMeta -ExePath $ModernDllPath } else { $null }
    modern_dll_bench = if ($ModernDllBenchExe) { Get-BinaryMeta -ExePath $ModernDllBenchExe } else { $null }
    legacy_arc       = if ($LegacyBins) { Get-BinaryMeta -ExePath $LegacyBins.Arc } else { $null }
    legacy_unarc     = if ($LegacyBins) { Get-BinaryMeta -ExePath $LegacyBins.Unarc } else { $null }
    legacy_unarc_dll = if ($LegacyDllPath) { Get-BinaryMeta -ExePath $LegacyDllPath } else { $null }
    legacy_dll_bench = if ($LegacyDllBenchExe) { Get-BinaryMeta -ExePath $LegacyDllBenchExe } else { $null }
}

Write-Host ("=" * 88) -ForegroundColor Cyan
Write-Host " FreeArc / FreeArc-c Windows Benchmark Matrix v$ScriptVersion" -ForegroundColor Cyan
Write-Host ("=" * 88) -ForegroundColor Cyan
Write-Host (" Host        : {0} | ID={1} | {2} (Build {3})" -f $Machine.hostname, $MachineId, $Machine.os_caption, $Machine.os_build)
Write-Host (" Corpus      : {0} | Logs={1}" -f $CorpusLabel, $LogsDir)
Write-Host (" CPU         : {0} ({1}C / {2}T @ {3} MHz, L3={4} KiB, AVX2={5})" -f $Machine.cpu_name, $Machine.cpu_physical_cores, $Machine.cpu_logical_threads, $Machine.cpu_max_clock_mhz, $Machine.cpu_l3_cache_kb, $Machine.avx2_supported)
Write-Host (" RAM         : {0} GiB total ({1} GiB free, DIMMs={2}, PageFile={3:N0} MiB)" -f $Machine.ram_total_gib, $Machine.ram_free_start_gib, $Machine.ram_dimm_count, $(if ($Machine.pagefile_total_mib) { $Machine.pagefile_total_mib } else { 0 }))
Write-Host (" Storage     : {0} ({1}, {2} GiB free) - {3}" -f $Machine.work_drive, $Machine.work_filesystem, $Machine.work_free_start_gib, $Machine.work_disk_model)
Write-Host (" Environment : Admin={0} | Priority={1} | {2}" -f $Machine.is_admin, $Machine.process_priority, $Machine.power_plan)
Write-Host (" Modern bins : {0} (arc sha={1}, unarc sha={2})" -f $ModernBins.Dir, $BinariesMeta.modern_arc.sha256_short, $BinariesMeta.modern_unarc.sha256_short)
if ($RunDllLegacy) {
    Write-Host (" Legacy DLL  : {0} (sha={1}) via {2}" -f $LegacyDllPath, $BinariesMeta.legacy_unarc_dll.sha256_short, $LegacyDllBenchExe)
}
if ($RunDllModern) {
    Write-Host (" Modern DLL  : {0} (sha={1}) via {2}" -f $ModernDllPath, $BinariesMeta.modern_unarc_dll.sha256_short, $ModernDllBenchExe)
}
Write-Host (" Legacy bins : {0}" -f $(if ($LegacyBins) { $LegacyBins.Dir } else { "<SKIPPED>" }))
Write-Host (" JSON Report : {0}" -f $JsonReportPath)
Write-Host (" WorkDir     : {0}" -f $WorkDir)
if ($Machine.defender_realtime -eq $true -and -not $Machine.defender_workdir_excl) {
    Write-Warning "Windows Defender Real-Time Protection is ON and '$WorkDir' is NOT excluded. Scanning 79k small files during extraction can add significant I/O overhead! Re-run as Admin with -ExcludeDefender if desired."
}
if ($ExtractDir.Length -gt 65) {
    Write-Warning "Extract path '$ExtractDir' is $($ExtractDir.Length) chars long; legacy 32-bit unarc.exe (0.67) has a 260-char MAX_PATH limit. Consider passing a shorter -WorkDir like C:\arc_bench."
}

# ------------------------------------------------------------------------------
# Corpus Download & Extraction (Matt Mahoney 10 GB)
# ------------------------------------------------------------------------------
function Invoke-DownloadFile {
    param(
        [Parameter(Mandatory=$true)][string]$Url,
        [Parameter(Mandatory=$true)][string]$DestPath
    )
    $curlExe = Get-Command "curl.exe" -ErrorAction SilentlyContinue
    if ($curlExe) {
        Write-Host "[DL] Downloading $Url -> $DestPath (resumable curl.exe)..." -ForegroundColor Yellow
        & $curlExe.Source -fL --retry 5 --retry-delay 5 -C - -o "$DestPath" "$Url"
        if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath $DestPath)) { return }
        Write-Warning "curl.exe failed with exit code $LASTEXITCODE, falling back to HttpClient..."
    }
    Write-Host "[DL] Downloading $Url -> $DestPath ..." -ForegroundColor Yellow
    $wc = New-Object System.Net.WebClient
    $wc.DownloadFile($Url, $DestPath)
}

function Resolve-CorpusRoot {
    param([string]$BaseDir)
    if (-not (Test-Path -LiteralPath $BaseDir)) { return $null }
    $sub10 = Join-Path $BaseDir "10gb"
    if (Test-Path -LiteralPath $sub10) { return $sub10 }
    return $BaseDir
}

if ([string]::IsNullOrWhiteSpace($CorpusDir)) {
    # 1. Auto-detect local pre-extracted corpus right next to script (e.g. USB portable kit) or in WorkDir
    $localCandidates = @(
        (Join-Path $PSScriptRoot "mm_10gb"),
        (Join-Path $PSScriptRoot "10gb"),
        (Join-Path $PSScriptRoot "corpus"),
        (Join-Path $WorkDir "corpus")
    )
    $needPrepare = $true
    foreach ($cand in $localCandidates) {
        $Resolved = Resolve-CorpusRoot $cand
        if (-not $Resolved) { continue }
        $st = Get-TreeStats $Resolved
        if ($st.FileCount -ge 79000 -and $st.TotalBytes -ge 9900000000) {
            Write-Host ("[CORPUS] Local corpus detected: {0:N0} files, {1:N0} bytes ({2}) [no download needed]" -f $st.FileCount, $st.TotalBytes, $Resolved) -ForegroundColor Green
            $CorpusDir = $Resolved
            $needPrepare = $false
            break
        }
    }

    $CorpusRawDir = Join-Path $WorkDir "corpus"
    if ($needPrepare) {
        if ($null -ne $Machine.work_free_start_gib -and $Machine.work_free_start_gib -lt 30) {
            Write-Warning "Low free disk space ($($Machine.work_free_start_gib) GiB). Recommended >= 30 GiB for download + extraction + benchmark."
        }
        $zpaqZipLocal = Join-Path $PSScriptRoot "zpaq715.zip"
        $zpaqZip = Join-Path $DownloadDir "zpaq715.zip"
        if (-not (Test-Path -LiteralPath $zpaqZip)) {
            if (Test-Path -LiteralPath $zpaqZipLocal) {
                $zpaqZip = $zpaqZipLocal
            } else {
                Invoke-DownloadFile -Url $ZpaqZipUrl -DestPath $zpaqZip
            }
        }
        Expand-Archive -LiteralPath $zpaqZip -DestinationPath $ToolsDir -Force
        $zpaqExe = Join-Path $ToolsDir "zpaq64.exe"
        if (-not (Test-Path -LiteralPath $zpaqExe)) { $zpaqExe = Join-Path $ToolsDir "zpaq.exe" }
        if (-not (Test-Path -LiteralPath $zpaqExe)) { throw "zpaq64.exe / zpaq.exe not found in $ToolsDir" }

        $zpaqLocal = Join-Path $PSScriptRoot "10gb.zpaq"
        $zpaqArchive = Join-Path $DownloadDir "10gb.zpaq"
        if (-not (Test-Path -LiteralPath $zpaqArchive) -and (Test-Path -LiteralPath $zpaqLocal)) {
            $zpaqArchive = $zpaqLocal
        }
        $needDl = $true
        if (Test-Path -LiteralPath $zpaqArchive) {
            $fi = Get-Item -LiteralPath $zpaqArchive
            if ($fi.Length -eq $CorpusZpaqExpectedBytes) {
                Write-Host ("[CORPUS] Local 10gb.zpaq verified ({0:N0} bytes) [no download needed]." -f $fi.Length) -ForegroundColor Green
                $needDl = $false
            }
        }
        if ($needDl) {
            Invoke-DownloadFile -Url $CorpusZpaqUrl -DestPath $zpaqArchive
            $fi = Get-Item -LiteralPath $zpaqArchive
            if ($fi.Length -ne $CorpusZpaqExpectedBytes) {
                Write-Warning ("Downloaded 10gb.zpaq size ({0:N0}) differs from expected ({1:N0})." -f $fi.Length, $CorpusZpaqExpectedBytes)
            }
        }

        Clear-DirContents -Path $CorpusRawDir
        Write-Host "[CORPUS] Extracting 10gb.zpaq into $CorpusRawDir (79,431 files, ~10 GB)..." -ForegroundColor Yellow
        $tZ0 = Get-Date
        Push-Location $CorpusRawDir
        try {
            & $zpaqExe x "$zpaqArchive" -threads ([Math]::Max(1, $Machine.cpu_logical_threads))
            if ($LASTEXITCODE -ne 0) { throw "zpaq extraction failed with exit code $LASTEXITCODE" }
        } finally {
            Pop-Location
        }
        $zDt = ((Get-Date) - $tZ0).TotalSeconds
        Write-Host ("[CORPUS] Extraction finished in {0}." -f (Format-Duration $zDt)) -ForegroundColor Green

        $CorpusDir = Resolve-CorpusRoot $CorpusRawDir
        if ($DeleteZpaqAfterExtract -and ($zpaqArchive -ne $zpaqLocal) -and (Test-Path -LiteralPath $zpaqArchive)) {
            Remove-Item -LiteralPath $zpaqArchive -Force
            Write-Host "[CORPUS] Deleted 10gb.zpaq (-DeleteZpaqAfterExtract)." -ForegroundColor DarkGray
        }
    }
} else {
    $CorpusDir = [System.IO.Path]::GetFullPath($CorpusDir)
    if (-not (Test-Path -LiteralPath $CorpusDir)) { throw "Specified CorpusDir does not exist: $CorpusDir" }
}

$CorpusStats = Get-TreeStats -Path $CorpusDir
$CorpusFiles = [int64]$CorpusStats.FileCount
$CorpusBytes = [int64]$CorpusStats.TotalBytes
if ($CorpusFiles -eq 0 -or $CorpusBytes -eq 0) {
    throw "Corpus directory '$CorpusDir' is empty!"
}
Write-Host ("[CORPUS] Active dataset ({0}): {1} | {2:N0} files | {3:N0} bytes ({4})" -f $CorpusLabel, $CorpusDir, $CorpusFiles, $CorpusBytes, (Format-Bytes $CorpusBytes)) -ForegroundColor Cyan

# ------------------------------------------------------------------------------
# Build Benchmark Matrix (Presets + Custom CLI Args)
# ------------------------------------------------------------------------------
function Split-CommandTokens {
    param([string]$Text)
    $tokens = New-Object System.Collections.Generic.List[string]
    if ([string]::IsNullOrWhiteSpace($Text)) { return ,$tokens.ToArray() }
    $cur = New-Object System.Text.StringBuilder
    $inQuote = $false
    $quoteChar = [char]0
    $s = $Text.Trim()
    for ($i = 0; $i -lt $s.Length; $i++) {
        $ch = $s[$i]
        if ($inQuote) {
            if ($ch -eq $quoteChar) {
                $inQuote = $false
            } else {
                [void]$cur.Append($ch)
            }
        } elseif ($ch -eq '"' -or $ch -eq "'") {
            $inQuote = $true
            $quoteChar = $ch
        } elseif ([char]::IsWhiteSpace($ch)) {
            if ($cur.Length -gt 0) {
                $tokens.Add($cur.ToString())
                [void]$cur.Clear()
            }
        } else {
            [void]$cur.Append($ch)
        }
    }
    if ($cur.Length -gt 0) { $tokens.Add($cur.ToString()) }
    return ,$tokens.ToArray()
}

function Resolve-ProfileSpec {
    param([Parameter(Mandatory=$true)][string]$RawSpec)
    $tokens = Split-CommandTokens -Text $RawSpec
    if ($tokens.Length -eq 0) {
        throw "Empty profile/custom command specification."
    }
    if ($tokens.Length -eq 1 -and $tokens[0] -match '^-?([A-Za-z0-9]+)$') {
        $cleanKey = $Matches[1]
        return [pscustomobject]@{
            Key     = $cleanKey
            Display = "-$cleanKey"
            Tokens  = @("-$cleanKey")
        }
    }
    if (-not $tokens[0].StartsWith("-")) {
        $tokens[0] = "-" + $tokens[0]
    }
    $display = ($tokens -join " ")
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hashBytes = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($display))
        $hashHex = ([BitConverter]::ToString($hashBytes) -replace '-', '').ToLowerInvariant().Substring(0, 6)
    } finally {
        $sha.Dispose()
    }
    $slug = ($display.TrimStart('-') -replace '[^A-Za-z0-9_-]+', '_' -replace '_+', '_').Trim('_')
    if ($slug.Length -gt 40) { $slug = $slug.Substring(0, 40).TrimEnd('_') }
    $key = if ($slug) { "custom_${slug}_${hashHex}" } else { "custom_${hashHex}" }
    return [pscustomobject]@{
        Key     = $key
        Display = $display
        Tokens  = $tokens
    }
}

if (-not [string]::IsNullOrWhiteSpace($CustomArgs)) {
    $Preset = "Custom"
    $Profiles = @($CustomArgs)
}

if ($Profiles.Count -eq 0) {
    switch ($Preset) {
        "Full"   { $Profiles = @("m1","m2","m3","m4","m5","m6","m7","m8","m9","mex1","mex2","mex3","mex4","mex5","mex6","mex7","mex8","mex9") }
        "Core"   { $Profiles = @("m1","m2","m3","m4","m5","m6","m7","m8","m9") }
        "Quick"  { $Profiles = @("m1","m3","m5","m9","mex9") }
        "Custom" { throw "Preset 'Custom' requires -CustomArgs '<flags>' or -Profiles '<flags>'." }
    }
}

$ProfileSpecs = New-Object System.Collections.Generic.List[object]
foreach ($pRaw in $Profiles) {
    $ProfileSpecs.Add((Resolve-ProfileSpec -RawSpec $pRaw))
}

$Tasks = New-Object System.Collections.Generic.List[object]
if ($Order -eq "ByProfile") {
    foreach ($ps in $ProfileSpecs) {
        foreach ($e in $Engines) {
            $Tasks.Add([pscustomobject]@{ Key = "${e}_$($ps.Key)"; Engine = $e; Profile = $ps.Key; Display = $ps.Display; Tokens = $ps.Tokens })
        }
    }
} else {
    foreach ($e in $Engines) {
        foreach ($ps in $ProfileSpecs) {
            $Tasks.Add([pscustomobject]@{ Key = "${e}_$($ps.Key)"; Engine = $e; Profile = $ps.Key; Display = $ps.Display; Tokens = $ps.Tokens })
        }
    }
}

# ------------------------------------------------------------------------------
# Process Runner with Peak RSS + CPU Time + Live Console Heartbeat
# ------------------------------------------------------------------------------
function Invoke-MeasuredProcess {
    param(
        [Parameter(Mandatory=$true)][string]$FilePath,
        [Parameter(Mandatory=$true)][string]$Arguments,
        [Parameter(Mandatory=$true)][string]$WorkingDirectory,
        [Parameter(Mandatory=$true)][string]$StdOutLog,
        [Parameter(Mandatory=$true)][string]$StdErrLog,
        [Parameter(Mandatory=$true)][string]$Label
    )
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $FilePath
    $psi.Arguments = $Arguments
    $psi.WorkingDirectory = $WorkingDirectory
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError  = $true

    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $null = $proc.Start()
    try {
        $proc.PriorityClass = [System.Diagnostics.ProcessPriorityClass]$Priority
    } catch { }

    # Drain stdout/stderr asynchronously to files so 4KB OS pipe never deadlocks
    $outTask = $proc.StandardOutput.ReadToEndAsync()
    $errTask = $proc.StandardError.ReadToEndAsync()

    [int64]$peakWs = 0
    [double]$lastCpu = 0.0
    [double]$lastUserCpu = 0.0
    [double]$lastKernCpu = 0.0
    [int64]$ioReadBytes = -1
    [int64]$ioWriteBytes = -1
    $minFreeRam = $null
    $minFreePf  = $null
    $snap0 = Get-MemorySnapshot
    if ($null -ne $snap0.AvailPhysMiB) { $minFreeRam = [double]$snap0.AvailPhysMiB }
    if ($null -ne $snap0.AvailPageFileMiB) { $minFreePf = [double]$snap0.AvailPageFileMiB }
    $lastBeat = [DateTime]::UtcNow

    while (-not $proc.HasExited) {
        Start-Sleep -Milliseconds 500
        try {
            $proc.Refresh()
            if ($proc.PeakWorkingSet64 -gt $peakWs) { $peakWs = $proc.PeakWorkingSet64 }
            $lastCpu = $proc.TotalProcessorTime.TotalSeconds
            $lastUserCpu = $proc.UserProcessorTime.TotalSeconds
            $lastKernCpu = $proc.PrivilegedProcessorTime.TotalSeconds
        } catch { }
        $snap = Get-MemorySnapshot
        if ($null -ne $snap.AvailPhysMiB) {
            if ($null -eq $minFreeRam -or [double]$snap.AvailPhysMiB -lt $minFreeRam) { $minFreeRam = [double]$snap.AvailPhysMiB }
        }
        if ($null -ne $snap.AvailPageFileMiB) {
            if ($null -eq $minFreePf -or [double]$snap.AvailPageFileMiB -lt $minFreePf) { $minFreePf = [double]$snap.AvailPageFileMiB }
        }

        $now = [DateTime]::UtcNow
        if (($now - $lastBeat).TotalSeconds -ge 15) {
            $el = $sw.Elapsed.TotalSeconds
            $avgC = if ($el -gt 0.2) { $lastCpu / $el } else { 0 }
            $pct  = 100.0 * $avgC / [Math]::Max(1, $Machine.cpu_logical_threads)
            Write-Host ("    ... {0} | {1} | CPU ~{2:N2}T ({3:N0}%) | PeakRAM {4:N0} MiB" -f $Label, (Format-Duration $el), $avgC, $pct, ($peakWs / 1MB)) -ForegroundColor DarkGray
            $lastBeat = $now
        }
    }

    $proc.WaitForExit()
    $sw.Stop()
    try {
        $proc.Refresh()
        if ($proc.PeakWorkingSet64 -gt $peakWs) { $peakWs = $proc.PeakWorkingSet64 }
        $lastCpu = $proc.TotalProcessorTime.TotalSeconds
        $lastUserCpu = $proc.UserProcessorTime.TotalSeconds
        $lastKernCpu = $proc.PrivilegedProcessorTime.TotalSeconds
    } catch { }
    if ($Win32HelperLoaded) {
        try {
            $io = New-Object ArcBenchWin32+IO_COUNTERS
            if ([ArcBenchWin32]::GetProcessIoCounters($proc.Handle, [ref]$io)) {
                $ioReadBytes = [int64]$io.ReadTransferCount
                $ioWriteBytes = [int64]$io.WriteTransferCount
            }
        } catch { }
    }

    $exitCode = $proc.ExitCode
    if ($null -eq $exitCode) { $exitCode = -999 }

    $outTxt = ""
    $errTxt = ""
    try {
        $outTxt = $outTask.GetAwaiter().GetResult()
        $errTxt = $errTask.GetAwaiter().GetResult()
        [System.IO.File]::WriteAllText($StdOutLog, $outTxt, $Utf8NoBom)
        [System.IO.File]::WriteAllText($StdErrLog, $errTxt, $Utf8NoBom)
    } catch { }

    $errTail = $null
    $ntDesc = Format-NtStatusDescription -ExitCode $exitCode
    if ($exitCode -ne 0) {
        $combined = @()
        if (-not [string]::IsNullOrWhiteSpace($outTxt)) { $combined += ($outTxt -split "`r?`n") }
        if (-not [string]::IsNullOrWhiteSpace($errTxt)) { $combined += ($errTxt -split "`r?`n") }
        $nonEmpty = @($combined | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        if ($nonEmpty.Count -gt 0) {
            $errTail = @($nonEmpty | Select-Object -Last 25)
        }
    }

    $wallSec = [Math]::Max(0.001, $sw.Elapsed.TotalSeconds)
    $avgCores = $lastCpu / $wallSec
    $avgCpuPct = 100.0 * $avgCores / [Math]::Max(1, $Machine.cpu_logical_threads)

    $proc.Dispose()

    return [ordered]@{
        exit_code                = [int]$exitCode
        exit_code_hex            = ("0x{0:X8}" -f ([uint32]([BitConverter]::ToUInt32([BitConverter]::GetBytes([int]$exitCode), 0))))
        exit_code_desc           = $ntDesc
        wall_sec                 = [Math]::Round($wallSec, 3)
        cpu_sec                  = [Math]::Round($lastCpu, 3)
        user_cpu_sec             = [Math]::Round($lastUserCpu, 3)
        kernel_cpu_sec           = [Math]::Round($lastKernCpu, 3)
        avg_cores                = [Math]::Round($avgCores, 3)
        avg_cpu_pct              = [Math]::Round($avgCpuPct, 1)
        peak_rss_mib             = [Math]::Round($peakWs / 1MB, 1)
        system_free_ram_min_mib  = $minFreeRam
        system_free_pf_min_mib   = $minFreePf
        io_read_mib              = if ($ioReadBytes -ge 0) { [Math]::Round($ioReadBytes / 1MB, 2) } else { $null }
        io_write_mib             = if ($ioWriteBytes -ge 0) { [Math]::Round($ioWriteBytes / 1MB, 2) } else { $null }
        command_args             = $Arguments
        error_tail               = $errTail
    }
}

# ------------------------------------------------------------------------------
# Checkpoint Load (-Resume / -ReuseLegacy) & Report Rendering
# ------------------------------------------------------------------------------
$ResultsMap = [ordered]@{}
if ($BackupOldCheckpoint) {
    $stamp = [DateTime]::UtcNow.ToString("yyyyMMdd_HHmmss")
    foreach ($cand in @($JsonReportPath, $LegacyJsonPath)) {
        if (-not [string]::IsNullOrWhiteSpace($cand) -and (Test-Path -LiteralPath $cand)) {
            $bakPath = "$cand.bak_$stamp"
            Move-Item -LiteralPath $cand -Destination $bakPath -Force
            Write-Host ("[FRESH] Backed up previous checkpoint to {0}" -f $bakPath) -ForegroundColor DarkGray
        }
    }
}

$CheckpointLoadPath = if (Test-Path -LiteralPath $JsonReportPath) {
    $JsonReportPath
} elseif ((-not [string]::IsNullOrWhiteSpace($LegacyJsonPath)) -and (Test-Path -LiteralPath $LegacyJsonPath)) {
    $LegacyJsonPath
} else {
    $null
}

if (($Resume -or $ReuseLegacy) -and $CheckpointLoadPath) {
    try {
        $prev = Get-Content -LiteralPath $CheckpointLoadPath -Raw -Encoding UTF8 | ConvertFrom-Json
        if ($prev.PSObject.Properties['corpus'] -and $prev.corpus -and $prev.corpus.PSObject.Properties['total_bytes']) {
            if ([int64]$prev.corpus.total_bytes -ne $CorpusBytes) {
                Write-Warning "Checkpoint corpus size ($($prev.corpus.total_bytes) B) differs from current dataset ($CorpusBytes B)!"
            }
        }
        if ($prev.PSObject.Properties['config'] -and $prev.config -and $prev.config.PSObject.Properties['threads']) {
            if ([int]$prev.config.threads -ne $Threads) {
                Write-Warning "Checkpoint -Threads=$($prev.config.threads) differs from current -Threads=$Threads!"
            }
        }
        if ($ReuseLegacy -and $prev.PSObject.Properties['binaries'] -and $prev.binaries -and $prev.binaries.PSObject.Properties['modern_arc']) {
            $prevSha = $prev.binaries.modern_arc.sha256
            if ($prevSha -and $BinariesMeta.modern_arc.sha256 -and ($prevSha -ne $BinariesMeta.modern_arc.sha256)) {
                Write-Host ("[REUSE-LEGACY] Modern arc.exe changed ({0} -> {1}); keeping frozen legacy_* runs and retesting modern." -f $prev.binaries.modern_arc.sha256_short, $BinariesMeta.modern_arc.sha256_short) -ForegroundColor Cyan
            }
        }
        if ($prev.runs) {
            $loadedLeg = 0
            $loadedMod = 0
            foreach ($prop in $prev.runs.PSObject.Properties) {
                if ($ReuseLegacy -and (-not $prop.Name.StartsWith("legacy_"))) {
                    continue
                }
                $ResultsMap[$prop.Name] = $prop.Value
                if ($prop.Name.StartsWith("legacy_")) { $loadedLeg++ } else { $loadedMod++ }
            }
            $modeTag = if ($ReuseLegacy) { "REUSE-LEGACY" } else { "RESUME" }
            Write-Host ("[{0}] Loaded {1} legacy + {2} modern runs from {3}" -f $modeTag, $loadedLeg, $loadedMod, $CheckpointLoadPath) -ForegroundColor Cyan
        }
    } catch {
        Write-Warning "Failed to parse existing checkpoint JSON ($CheckpointLoadPath): $($_.Exception.Message)"
    }
}

function Save-Reports {
    param([int]$CompletedCount, [int]$TotalCount)

    $payload = [ordered]@{
        schema_version = 1
        machine_id     = $MachineId
        updated_utc    = [DateTime]::UtcNow.ToString("o")
        machine        = $Machine
        corpus         = [ordered]@{
            name        = $CorpusLabel
            tag         = if ($CorpusTag) { $CorpusTag } else { "10gb" }
            path        = $CorpusDir
            file_count  = $CorpusFiles
            total_bytes = $CorpusBytes
            total_gib   = [Math]::Round($CorpusBytes / 1GB, 4)
        }
        binaries       = $BinariesMeta
        config         = [ordered]@{
            preset       = $Preset
            custom_args  = $CustomArgs
            order        = $Order
            threads      = $Threads
            priority     = $Priority
            test_dll     = $TestDll
            resume       = [bool]$Resume
            reuse_legacy = [bool]$ReuseLegacy
            profiles     = @($ProfileSpecs | ForEach-Object { $_.Display })
            engines      = $Engines
        }
        progress       = [ordered]@{
            completed = $CompletedCount
            total     = $TotalCount
        }
        runs           = $ResultsMap
    }

    $jsonTmp = "$JsonReportPath.tmp"
    $jsonTxt = $payload | ConvertTo-Json -Depth 10
    [System.IO.File]::WriteAllText($jsonTmp, $jsonTxt, $Utf8NoBom)
    Move-Item -LiteralPath $jsonTmp -Destination $JsonReportPath -Force

    # Build Markdown comparison report
    $corpusSizeStr = Format-Bytes $CorpusBytes
    $sb = New-Object System.Text.StringBuilder
    [void]$sb.AppendLine("# FreeArc / FreeArc-c Windows Benchmark Report ($CorpusLabel -- $corpusSizeStr)")
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("- **Updated (UTC)**: $($payload.updated_utc)")
    [void]$sb.AppendLine("- **Machine ID**: ``$MachineId`` | **Progress**: $CompletedCount / $TotalCount runs")
    [void]$sb.AppendLine("- **Host / OS**: $($Machine.hostname) -- $($Machine.os_caption) (Build $($Machine.os_build))")
    [void]$sb.AppendLine("- **CPU**: $($Machine.cpu_name) ($($Machine.cpu_physical_cores)C / $($Machine.cpu_logical_threads)T @ $($Machine.cpu_max_clock_mhz) MHz, L3=$($Machine.cpu_l3_cache_kb) KiB, AVX2=$($Machine.avx2_supported))")
    [void]$sb.AppendLine("- **RAM**: $($Machine.ram_total_gib) GiB total (DIMMs=$($Machine.ram_dimm_count), speeds: $(($Machine.ram_speeds_mhz -join '/') ) MHz, PageFile=$($Machine.pagefile_total_mib) MiB)")
    [void]$sb.AppendLine("- **Storage**: $($Machine.work_drive) ($($Machine.work_filesystem)) -- $($Machine.work_disk_model)")
    [void]$sb.AppendLine("- **Binaries**: Modern arc sha=``$($BinariesMeta.modern_arc.sha256_short)`` unarc sha=``$($BinariesMeta.modern_unarc.sha256_short)``")
    [void]$sb.AppendLine("- **Environment**: Admin=$($Machine.is_admin) | Priority=$($Machine.process_priority) | DefenderRTP=$($Machine.defender_realtime) | Excluded=$($Machine.defender_workdir_excl) | $($Machine.power_plan)")
    [void]$sb.AppendLine("- **Dataset ($CorpusLabel)**: ``$CorpusDir`` -- $CorpusFiles files, $CorpusBytes bytes ($corpusSizeStr)")
    [void]$sb.AppendLine("")
    $showDllLegacy = $RunDllLegacy -or (@($ResultsMap.Values | Where-Object { $null -ne (Get-PropValue $_ "decode_dll_legacy") }).Count -gt 0)
    $showDllModern = $RunDllModern -or (@($ResultsMap.Values | Where-Object { $null -ne (Get-PropValue $_ "decode_dll_modern") }).Count -gt 0)

    [void]$sb.AppendLine("## 1. Detailed Per-Run Results")
    [void]$sb.AppendLine("")
    $hdrCols = "| Profile | Engine | Size (B) | Ratio | Enc Time | Avg Cores | Peak RAM | Legacy Unarc | Modern Unarc"
    $hdrSep  = "|---|---|---:|---:|---:|---:|---:|---:|---:"
    if ($showDllLegacy) { $hdrCols += " | DLL Legacy"; $hdrSep += "|---:" }
    if ($showDllModern) { $hdrCols += " | DLL Modern"; $hdrSep += "|---:" }
    $hdrCols += " | Status |"
    $hdrSep  += "|---|"
    [void]$sb.AppendLine($hdrCols)
    [void]$sb.AppendLine($hdrSep)

    $fmtDecCell = {
        param($decObj)
        if ($null -eq $decObj) { return "-" }
        $tag = if ($decObj.ok) { "OK" } else { "FAIL($($decObj.exit_code))" }
        return ("{0:N2}s {1}" -f [double]$decObj.wall_sec, $tag)
    }

    foreach ($k in $ResultsMap.Keys) {
        $r = $ResultsMap[$k]
        $szStr  = if ($r.archive_bytes) { ("{0:N0}" -f [int64]$r.archive_bytes) } else { "-" }
        $ratStr = if ($null -ne $r.ratio_pct) { ("{0:N2}%" -f [double]$r.ratio_pct) } else { "-" }
        $encStr = if ($r.encode) { ("{0:N2}s" -f [double]$r.encode.wall_sec) } else { "-" }
        $corStr = if ($r.encode) { ("{0:N2} ({1:N0}%)" -f [double]$r.encode.avg_cores, [double]$r.encode.avg_cpu_pct) } else { "-" }
        $ramStr = if ($r.encode) { ("{0:N0} MiB" -f [double]$r.encode.peak_rss_mib) } else { "-" }
        $dlStr  = & $fmtDecCell (Get-PropValue $r "decode_legacy")
        $dmStr  = & $fmtDecCell (Get-PropValue $r "decode_modern")
        $stStr  = if ($r.all_ok) { "PASS" } else { "**FAIL**" }
        $rDisp  = Get-PropValue $r "display_profile"
        if (-not $rDisp) { $rDisp = "-$($r.profile)" }
        $rowLine = "| $rDisp | $($r.engine) | $szStr | $ratStr | $encStr | $corStr | $ramStr | $dlStr | $dmStr"
        if ($showDllLegacy) { $rowLine += (" | " + (& $fmtDecCell (Get-PropValue $r "decode_dll_legacy"))) }
        if ($showDllModern) { $rowLine += (" | " + (& $fmtDecCell (Get-PropValue $r "decode_dll_modern"))) }
        $rowLine += " | $stStr |"
        [void]$sb.AppendLine($rowLine)
    }

    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("## 2. Per-Profile Head-to-Head Comparison (Legacy vs Bit-Exact vs -nobitexact)")
    [void]$sb.AppendLine("")
    [void]$sb.AppendLine("| Profile | Legacy Size | BitExact Size | BitExact Parity | NBX Size | NBX vs BIT Size | NBX vs BIT Enc Speedup | Modern vs Legacy Unarc (on NBX) |")
    [void]$sb.AppendLine("|---|---:|---:|---|---:|---:|---:|---:|")

    foreach ($ps in $ProfileSpecs) {
        $p = $ps.Key
        $leg = $ResultsMap["legacy_$p"]
        $bit = $ResultsMap["bitexact_$p"]
        $nbx = $ResultsMap["nobitexact_$p"]

        $lSz = if ($leg -and $leg.archive_bytes) { ("{0:N0}" -f [int64]$leg.archive_bytes) } else { "-" }
        $bSz = if ($bit -and $bit.archive_bytes) { ("{0:N0}" -f [int64]$bit.archive_bytes) } else { "-" }
        $nSz = if ($nbx -and $nbx.archive_bytes) { ("{0:N0}" -f [int64]$nbx.archive_bytes) } else { "-" }

        $parity = "-"
        if ($leg -and $bit -and $leg.archive_bytes -and $bit.archive_bytes) {
            $d = [int64]$bit.archive_bytes - [int64]$leg.archive_bytes
            $parity = if ($d -eq 0) { "EXACT (0 B)" } else { "DELTA ($d B)" }
        }

        $dNbx = "-"
        $spd  = "-"
        if ($bit -and $nbx -and $bit.archive_bytes -and $nbx.archive_bytes) {
            $diff = [int64]$nbx.archive_bytes - [int64]$bit.archive_bytes
            $sign = if ($diff -le 0) { "" } else { "+" }
            $dNbx = ("$sign{0:N0} B" -f $diff)
            if ($bit.encode -and $nbx.encode -and $nbx.encode.wall_sec -gt 0) {
                $spd = ("{0:N2}x" -f ([double]$bit.encode.wall_sec / [double]$nbx.encode.wall_sec))
            }
        }

        $decSpd = "-"
        if ($nbx -and $nbx.decode_legacy -and $nbx.decode_modern -and $nbx.decode_legacy.ok -and $nbx.decode_modern.ok -and $nbx.decode_modern.wall_sec -gt 0) {
            $decSpd = ("{0:N2}x" -f ([double]$nbx.decode_legacy.wall_sec / [double]$nbx.decode_modern.wall_sec))
        }

        [void]$sb.AppendLine("| $($ps.Display) | $lSz | $bSz | $parity | $nSz | $dNbx | $spd | $decSpd |")
    }

    if ($showDllLegacy -or $showDllModern) {
        [void]$sb.AppendLine("")
        [void]$sb.AppendLine('## 3. unarc.dll Drop-In Comparison (Legacy 0.67 vs Modern FreeArc-c `FreeArcExtract`)')
        [void]$sb.AppendLine("")
        [void]$sb.AppendLine("| Profile | Engine | Legacy 0.67 DLL | Modern DLL (FreeArcExtract) | Modern vs Legacy DLL | Modern DLL vs EXE |")
        [void]$sb.AppendLine("|---|---|---:|---:|---:|---:|")
        foreach ($k in $ResultsMap.Keys) {
            $r = $ResultsMap[$k]
            $exeDec = Get-PropValue $r "decode_modern"
            $dlDec  = Get-PropValue $r "decode_dll_legacy"
            $dmDec  = Get-PropValue $r "decode_dll_modern"
            if (($null -eq $dlDec) -and ($null -eq $dmDec)) { continue }

            $dlStr  = & $fmtDecCell $dlDec
            $dmStr  = & $fmtDecCell $dmDec
            $modVsLeg = "-"
            if ($dlDec -and $dmDec -and $dlDec.ok -and $dmDec.ok -and $dmDec.wall_sec -gt 0) {
                $modVsLeg = ("{0:N2}x" -f ([double]$dlDec.wall_sec / [double]$dmDec.wall_sec))
            }
            $modVsExe = "-"
            if ($exeDec -and $dmDec -and $exeDec.ok -and $dmDec.ok -and $dmDec.wall_sec -gt 0) {
                $modVsExe = ("{0:N2}x" -f ([double]$exeDec.wall_sec / [double]$dmDec.wall_sec))
            }
            $rDisp3 = Get-PropValue $r "display_profile"
            if (-not $rDisp3) { $rDisp3 = "-$($r.profile)" }
            [void]$sb.AppendLine("| $rDisp3 | $($r.engine) | $dlStr | $dmStr | $modVsLeg | $modVsExe |")
        }
    }

    $mdTmp = "$MdReportPath.tmp"
    [System.IO.File]::WriteAllText($mdTmp, $sb.ToString(), $Utf8NoBom)
    Move-Item -LiteralPath $mdTmp -Destination $MdReportPath -Force
}

function Invoke-ExtractVerify {
    param(
        [Parameter(Mandatory=$true)][string]$DisplayTitle,
        [Parameter(Mandatory=$true)][string]$FilePath,
        [Parameter(Mandatory=$true)][string]$Arguments,
        [Parameter(Mandatory=$true)][string]$LogPrefix,
        [Parameter(Mandatory=$true)][string]$Label,
        $CompareBaseline = $null,
        [string]$CompareName = ""
    )
    Clear-DirContents -Path $ExtractDir
    $outLog = Join-Path $LogsDir "${LogPrefix}.out.log"
    $errLog = Join-Path $LogsDir "${LogPrefix}.err.log"
    Write-Host "  -> Decoding with $DisplayTitle..." -ForegroundColor Gray
    $m = Invoke-MeasuredProcess -FilePath $FilePath -Arguments $Arguments -WorkingDirectory $WorkDir `
        -StdOutLog $outLog -StdErrLog $errLog -Label $Label
    $st = Get-TreeStats -Path $ExtractDir
    $treeOk = ($st.FileCount -eq $CorpusFiles) -and ($st.TotalBytes -eq $CorpusBytes)
    $ok = ($m.exit_code -eq 0) -and $treeOk
    $res = [ordered]@{
        ok                       = $ok
        exit_code                = $m.exit_code
        exit_code_hex            = $m.exit_code_hex
        exit_code_desc           = $m.exit_code_desc
        wall_sec                 = $m.wall_sec
        cpu_sec                  = $m.cpu_sec
        user_cpu_sec             = $m.user_cpu_sec
        kernel_cpu_sec           = $m.kernel_cpu_sec
        peak_rss_mib             = $m.peak_rss_mib
        system_free_ram_min_mib  = $m.system_free_ram_min_mib
        system_free_pf_min_mib   = $m.system_free_pf_min_mib
        io_read_mib              = $m.io_read_mib
        io_write_mib             = $m.io_write_mib
        extracted_files          = $st.FileCount
        extracted_bytes          = $st.TotalBytes
        tree_match               = $treeOk
        error_tail               = $m.error_tail
    }
    if ($ok) {
        Write-Host ("     $DisplayTitle OK: {0:N2}s | Peak {1:N0} MiB | {2:N0} files verified" -f $m.wall_sec, $m.peak_rss_mib, $st.FileCount) -ForegroundColor Green
        if ($CompareBaseline -and $CompareBaseline.ok -and $m.wall_sec -gt 0) {
            $decSpd = [double]$CompareBaseline.wall_sec / [double]$m.wall_sec
            $dSec = [double]$m.wall_sec - [double]$CompareBaseline.wall_sec
            $sDec = if ($dSec -le 0) { "" } else { "+" }
            $decCol = if ($decSpd -ge 0.95) { "Green" } else { "Yellow" }
            $decTag = if ($decSpd -ge 0.95) { "DECODE OK" } else { "DECODE SLOWER" }
            Write-Host ("     -> vs {0,-10} : Speed {1:N2}x ({2}{3:N2}s) | [{4}]" -f $CompareName, $decSpd, $sDec, $dSec, $decTag) -ForegroundColor $decCol
        }
    } else {
        $descStr = if ($m.exit_code_desc) { " $($m.exit_code_hex) $($m.exit_code_desc)" } else { "" }
        Write-Host ("     $DisplayTitle FAILED (exit={0}{1}, files={2}/{3}, bytes={4}/{5})" -f $m.exit_code, $descStr, $st.FileCount, $CorpusFiles, $st.TotalBytes, $CorpusBytes) -ForegroundColor Red
        if ($m.error_tail -and @($m.error_tail).Count -gt 0) {
            Write-Host ("        Last line: {0}" -f (@($m.error_tail)[-1])) -ForegroundColor DarkRed
        }
    }
    Remove-FastDir -Path $ExtractDir
    return $res
}

# ------------------------------------------------------------------------------
# Main Benchmark Loop
# ------------------------------------------------------------------------------
$GlobalSw = [System.Diagnostics.Stopwatch]::StartNew()
$TotalTasks = $Tasks.Count
$CompletedDurations = New-Object System.Collections.Generic.List[double]
$Failures = 0
$ExtractsPerRun = 1 + [int][bool]$LegacyBins + [int][bool]$RunDllLegacy + [int][bool]$RunDllModern

Write-Host ""
Write-Host ("[PLAN] {0} profiles x {1} engines = {2} archive runs ({3} extractions). Order={4} | TestDll={5}" -f $Profiles.Count, $Engines.Count, $TotalTasks, ($ExtractsPerRun * $TotalTasks), $Order, $TestDll) -ForegroundColor Cyan

for ($idx = 0; $idx -lt $TotalTasks; $idx++) {
    $t = $Tasks[$idx]
    $num = $idx + 1

    if ($ResultsMap.Contains($t.Key)) {
        $prev = $ResultsMap[$t.Key]
        if ($Resume -and ($prev.all_ok -eq $true)) {
            Write-Host ("[{0,2}/{1}] SKIP (Resume PASS): {2} [{3}]" -f $num, $TotalTasks, $t.Display, $t.Engine) -ForegroundColor DarkGreen
            continue
        }
        if ($ReuseLegacy -and ($t.Engine -eq "legacy") -and ($prev.all_ok -eq $true)) {
            Write-Host ("[{0,2}/{1}] SKIP (ReuseLegacy PASS): {2} [legacy]" -f $num, $TotalTasks, $t.Display) -ForegroundColor DarkCyan
            continue
        }
    }

    $etaStr = "estimating..."
    if ($CompletedDurations.Count -gt 0) {
        $avgDur = ($CompletedDurations | Measure-Object -Average).Average
        $etaStr = Format-Duration ($avgDur * ($TotalTasks - $idx))
    }

    Write-Host ""
    Write-Host ("[{0,2}/{1}] START {2} | engine={3,-10} | elapsed={4} | ETA={5}" -f `
        $num, $TotalTasks, $t.Display, $t.Engine, (Format-Duration $GlobalSw.Elapsed.TotalSeconds), $etaStr) -ForegroundColor White

    $stepSw = [System.Diagnostics.Stopwatch]::StartNew()
    Clear-DirContents -Path $ArcTmpDir
    Clear-DirContents -Path $ExtractDir

    $arcPath = Join-Path $ArchivesDir "$($t.Key).arc"
    if (Test-Path -LiteralPath $arcPath) { Remove-Item -LiteralPath $arcPath -Force }

    $encExe = if ($t.Engine -eq "legacy") { $LegacyBins.Arc } else { $ModernBins.Arc }
    $encArgsList = New-Object System.Collections.Generic.List[string]
    $encArgsList.Add("a")
    $encArgsList.Add("-o+")
    $encArgsList.Add("-r")
    $hasNbxFlag = @($t.Tokens | Where-Object { $_ -eq "-nobitexact" -or $_ -eq "--max-ratio" }).Count -gt 0
    $hasMtFlag  = @($t.Tokens | Where-Object { $_ -like "-mt*" }).Count -gt 0
    if ($t.Engine -eq "nobitexact" -and -not $hasNbxFlag) { $encArgsList.Add("-nobitexact") }
    if ($Threads -gt 0 -and -not $hasMtFlag) { $encArgsList.Add("-mt$Threads") }
    foreach ($tok in $t.Tokens) {
        if ($tok -match '\s') { $encArgsList.Add("`"$($tok -replace '"', '\"')`"") }
        else { $encArgsList.Add($tok) }
    }
    $encArgsList.Add("`"-w$ArcTmpDir`"")
    $encArgsList.Add("`"$arcPath`"")
    $encArgsList.Add("`"*`"")
    $encArgs = ($encArgsList.ToArray()) -join " "

    $encOutLog = Join-Path $LogsDir "$($t.Key)_enc.out.log"
    $encErrLog = Join-Path $LogsDir "$($t.Key)_enc.err.log"

    Write-Host ("  -> Encoding ({0} {1})..." -f $t.Engine, $t.Display) -ForegroundColor Gray
    $encRes = Invoke-MeasuredProcess -FilePath $encExe -Arguments $encArgs -WorkingDirectory $CorpusDir `
        -StdOutLog $encOutLog -StdErrLog $encErrLog -Label "enc:$($t.Key)"

    $encOk = ($encRes.exit_code -eq 0) -and (Test-Path -LiteralPath $arcPath)
    [int64]$arcBytes = 0
    $ratioPct = $null
    if ($encOk) {
        $arcBytes = (Get-Item -LiteralPath $arcPath).Length
        $ratioPct = [Math]::Round(100.0 * $arcBytes / $CorpusBytes, 4)
        Write-Host ("     Encode OK: {0:N0} B ({1:N2}%) in {2:N2}s | {3:N2}T ({4:N0}%) | Peak {5:N0} MiB" -f `
            $arcBytes, $ratioPct, $encRes.wall_sec, $encRes.avg_cores, $encRes.avg_cpu_pct, $encRes.peak_rss_mib) -ForegroundColor Green

        $blkSum = Get-ArchiveBlockSummary -ArcPath $arcPath
        if ($null -ne $blkSum) {
            $encRes["block_summary"] = $blkSum
        }

        $refLeg = if ($ResultsMap.Contains("legacy_$($t.Profile)")) { $ResultsMap["legacy_$($t.Profile)"] } else { $null }
        $refBit = if ($ResultsMap.Contains("bitexact_$($t.Profile)")) { $ResultsMap["bitexact_$($t.Profile)"] } else { $null }

        if ($t.Engine -eq "bitexact" -and $refLeg -and $refLeg.archive_bytes -and $refLeg.encode) {
            $dBytes = $arcBytes - [int64]$refLeg.archive_bytes
            $dMiB   = $dBytes / 1MB
            $dPct   = if ([int64]$refLeg.archive_bytes -gt 0) { 100.0 * $dBytes / [double]$refLeg.archive_bytes } else { 0.0 }
            $spd    = if ($encRes.wall_sec -gt 0) { [double]$refLeg.encode.wall_sec / [double]$encRes.wall_sec } else { 0.0 }
            $okRatio = ($dBytes -le 1048576)
            $okSpeed = ($spd -ge 0.98)
            $col = if ($okRatio -and $okSpeed) { "Green" } else { "Yellow" }
            $tag = if ($okRatio -and $okSpeed) { "CONTRACT OK" } else { "CONTRACT WARN" }
            $sgn = if ($dBytes -le 0) { "" } else { "+" }
            Write-Host ("     -> vs Legacy   : {0}{1:N2} MiB ({2}{3:N2}%) | Speed {4:N2}x | [{5}]" -f $sgn, $dMiB, $sgn, $dPct, $spd, $tag) -ForegroundColor $col
        } elseif ($t.Engine -eq "nobitexact") {
            $ratioOk = $true
            $speedOk = $true
            $parts = @()
            if ($refBit -and $refBit.archive_bytes -and $refBit.encode) {
                $dB = $arcBytes - [int64]$refBit.archive_bytes
                $dM = $dB / 1MB
                $spdB = if ($encRes.wall_sec -gt 0) { [double]$refBit.encode.wall_sec / [double]$encRes.wall_sec } else { 0.0 }
                if ($dB -ge 0) { $ratioOk = $false }
                if ($spdB -le 1.0) { $speedOk = $false }
                $sB = if ($dB -le 0) { "" } else { "+" }
                $parts += ("vs BIT: {0}{1:N2} MiB ({2:N2}x)" -f $sB, $dM, $spdB)
            }
            if ($refLeg -and $refLeg.archive_bytes -and $refLeg.encode) {
                $dL = $arcBytes - [int64]$refLeg.archive_bytes
                $dML = $dL / 1MB
                $spdL = if ($encRes.wall_sec -gt 0) { [double]$refLeg.encode.wall_sec / [double]$encRes.wall_sec } else { 0.0 }
                if ($dL -ge 0) { $ratioOk = $false }
                if ($spdL -le 1.0) { $speedOk = $false }
                $sL = if ($dL -le 0) { "" } else { "+" }
                $parts += ("vs LEG: {0}{1:N2} MiB ({2:N2}x)" -f $sL, $dML, $spdL)
            }
            if ($parts.Count -gt 0) {
                if (-not $ratioOk) {
                    $col = "Yellow"
                    $tag = "CONTRACT WARN"
                } elseif (-not $speedOk) {
                    $col = "Cyan"
                    $tag = "RATIO WIN (SLOWER)"
                } else {
                    $col = "Green"
                    $tag = "CONTRACT OK"
                }
                Write-Host ("     -> {0} | [{1}]" -f ($parts -join " | "), $tag) -ForegroundColor $col
            }
        }
    } else {
        $descStr = if ($encRes.exit_code_desc) { " $($encRes.exit_code_hex) $($encRes.exit_code_desc)" } else { "" }
        Write-Host ("     Encode FAILED (exit={0}{1})! See {2}" -f $encRes.exit_code, $descStr, $encErrLog) -ForegroundColor Red
    }

    Clear-DirContents -Path $ArcTmpDir

    # Decode helper
    $decLegacyRes    = $null
    $decModernRes    = $null
    $decDllLegacyRes = $null
    $decDllModernRes = $null

    if ($encOk) {
        if ($LegacyBins) {
            $dlArgs = "x -o+ `"-dp$ExtractDir`" `"$arcPath`""
            $decLegacyRes = Invoke-ExtractVerify `
                -DisplayTitle "Legacy unarc.exe (0.67)" `
                -FilePath $LegacyBins.Unarc `
                -Arguments $dlArgs `
                -LogPrefix "$($t.Key)_dec_legacy" `
                -Label "dec067:$($t.Key)"
        }

        $dmArgs = "x -o+ `"-dp$ExtractDir`" `"$arcPath`""
        $decModernRes = Invoke-ExtractVerify `
            -DisplayTitle "Modern unarc.exe (FreeArc-c)" `
            -FilePath $ModernBins.Unarc `
            -Arguments $dmArgs `
            -LogPrefix "$($t.Key)_dec_modern" `
            -Label "decMod:$($t.Key)" `
            -CompareBaseline $decLegacyRes `
            -CompareName "Unarc067"

        if ($RunDllLegacy) {
            $ddlArgs = "--dll `"$LegacyDllPath`" --api legacy x -o+ `"-dp$ExtractDir`" -- `"$arcPath`""
            $decDllLegacyRes = Invoke-ExtractVerify `
                -DisplayTitle "Legacy unarc.dll (0.67 32-bit)" `
                -FilePath $LegacyDllBenchExe `
                -Arguments $ddlArgs `
                -LogPrefix "$($t.Key)_dec_dll_legacy" `
                -Label "decDll067:$($t.Key)" `
                -CompareBaseline $decLegacyRes `
                -CompareName "Unarc067"
        }

        if ($RunDllModern) {
            $ddmArgs = "--dll `"$ModernDllPath`" --api legacy x -o+ `"-dp$ExtractDir`" -- `"$arcPath`""
            $dllBase = if ($decDllLegacyRes) { $decDllLegacyRes } else { $decModernRes }
            $dllBaseName = if ($decDllLegacyRes) { "DLL-0.67" } else { "ModernEXE" }
            $decDllModernRes = Invoke-ExtractVerify `
                -DisplayTitle "Modern unarc.dll (FreeArcExtract)" `
                -FilePath $ModernDllBenchExe `
                -Arguments $ddmArgs `
                -LogPrefix "$($t.Key)_dec_dll_modern" `
                -Label "decDllMod:$($t.Key)" `
                -CompareBaseline $dllBase `
                -CompareName $dllBaseName
        }
    }

    $allOk = $encOk `
        -and (($null -eq $decLegacyRes) -or $decLegacyRes.ok) `
        -and (($null -eq $decModernRes) -or $decModernRes.ok) `
        -and (($null -eq $decDllLegacyRes) -or $decDllLegacyRes.ok) `
        -and (($null -eq $decDllModernRes) -or $decDllModernRes.ok)

    if (-not $allOk) { $Failures++ }

    # Always reclaim archive disk space after all decodes unless user explicitly asked to keep failures
    if (Test-Path -LiteralPath $arcPath) {
        if ($KeepFailedArchives -and -not $allOk) {
            Write-Warning "Keeping failed archive for inspection: $arcPath"
        } else {
            Remove-Item -LiteralPath $arcPath -Force -ErrorAction SilentlyContinue
        }
    }

    $stepSw.Stop()
    $CompletedDurations.Add($stepSw.Elapsed.TotalSeconds)

    $ResultsMap[$t.Key] = [ordered]@{
        key               = $t.Key
        engine            = $t.Engine
        profile           = $t.Profile
        display_profile   = $t.Display
        timestamp_utc     = [DateTime]::UtcNow.ToString("o")
        all_ok            = $allOk
        archive_bytes     = $arcBytes
        ratio_pct         = $ratioPct
        encode            = $encRes
        decode_legacy     = $decLegacyRes
        decode_modern     = $decModernRes
        decode_dll_legacy = $decDllLegacyRes
        decode_dll_modern = $decDllModernRes
    }

    $doneNow = @($ResultsMap.Values | Where-Object { $null -ne $_.all_ok }).Count
    Save-Reports -CompletedCount $doneNow -TotalCount $TotalTasks
}

# Final clean of scratch dirs
Remove-FastDir -Path $ExtractDir
Remove-FastDir -Path $ArcTmpDir

Write-Host ""
Write-Host ("=" * 88) -ForegroundColor Cyan
Write-Host (" BENCHMARK COMPLETE in {0} | Total Runs={1} | Failures={2}" -f (Format-Duration $GlobalSw.Elapsed.TotalSeconds), $TotalTasks, $Failures) -ForegroundColor $(if ($Failures -eq 0) { "Green" } else { "Red" })
Write-Host (" JSON Report : {0}" -f $JsonReportPath)
Write-Host (" MD Report   : {0}" -f $MdReportPath)
Write-Host (" Logs Dir    : {0}" -f $LogsDir)
Write-Host ("=" * 88) -ForegroundColor Cyan

if ($Failures -gt 0) { exit 1 }
exit 0
