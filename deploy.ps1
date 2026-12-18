param(
    [Parameter(Mandatory = $true)]
    [string]$GameOrUe4ssDir,
    [string]$PythonExe = "python",
    [int]$LockTimeoutMs = 30000,
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$Root   = Split-Path -Parent $MyInvocation.MyCommand.Path
$SrcMod = Join-Path $Root "Mods\UECapture"
$SrcDll = Join-Path $SrcMod "dlls\main.dll"
$SrcEnabled = Join-Path $SrcMod "enabled.txt"

if (-not (Test-Path -LiteralPath $SrcDll)) {
    throw "Mods\UECapture\dlls\main.dll is not built yet. Run .\build.ps1 first."
}
if (-not (Test-Path -LiteralPath $SrcEnabled)) {
    throw "Mods\UECapture\enabled.txt is missing."
}

$Target = (Resolve-Path -LiteralPath $GameOrUe4ssDir).Path
$Ue4ssDir = $null

function Test-FlatUe4ssRoot([string]$Dir) {
    return (Test-Path -LiteralPath (Join-Path $Dir "Mods")) -and (
        ((Split-Path -Leaf $Dir) -ieq "ue4ss") -or
        (Test-Path -LiteralPath (Join-Path $Dir "UE4SS.dll")) -or
        (Test-Path -LiteralPath (Join-Path $Dir "Mods\mods.txt"))
    )
}

if (Test-Path -LiteralPath (Join-Path $Target "ue4ss\Mods")) {
    $Ue4ssDir = Join-Path $Target "ue4ss"
} elseif (Test-FlatUe4ssRoot $Target) {
    $Ue4ssDir = $Target
} else {
    $MatchesNested = @(Get-ChildItem -LiteralPath $Target -Recurse -Directory -Filter "ue4ss" -Depth 4 -ErrorAction SilentlyContinue |
        Where-Object { ($_.FullName -like "*\Binaries\Win64\ue4ss") -and (Test-Path -LiteralPath (Join-Path $_.FullName "Mods")) })
    $MatchesFlat = @(Get-ChildItem -LiteralPath $Target -Recurse -Directory -Filter "Win64" -Depth 4 -ErrorAction SilentlyContinue |
        Where-Object {
            ($_.FullName -like "*\Binaries\Win64") -and
            (-not (Test-Path -LiteralPath (Join-Path $_.FullName "ue4ss\Mods"))) -and
            (Test-Path -LiteralPath (Join-Path $_.FullName "Mods")) -and
            ((Test-Path -LiteralPath (Join-Path $_.FullName "UE4SS.dll")) -or (Test-Path -LiteralPath (Join-Path $_.FullName "Mods\mods.txt")))
        })
    $MatchesAll = @($MatchesNested + $MatchesFlat)
    if ($MatchesAll.Count -gt 1) {
        $ListStr = ($MatchesAll | ForEach-Object { "  - $($_.FullName)" }) -join "`r`n"
        throw "Multiple UE4SS game installations found under '$Target'. Please pass a specific game directory:`r`n$ListStr"
    }
    if ($MatchesAll.Count -eq 1) {
        $Ue4ssDir = $MatchesAll[0].FullName
    }
}

if (-not $Ue4ssDir) {
    throw "Could not locate UE4SS installation (ue4ss\Mods or flat Binaries\Win64\UE4SS.dll + Mods) under '$Target'."
}

function Fail-Preflight([string]$Reason) {
    if (-not $Force) {
        throw "Offline ABI preflight failed: $Reason. Refusing deployment without -Force."
    }
    Write-Warning "[UECapture] Offline ABI preflight failed ($Reason), continuing because -Force was specified."
}

function Fail-Transaction([string]$Reason) {
    # Filesystem transaction / recovery invariants are ALWAYS hard errors and can NEVER be bypassed by -Force!
    throw "Deployment transaction recovery error: $Reason."
}

function Invoke-TransientFsRetry([scriptblock]$Action, [int]$MaxAttempts = 20, [int]$DelayMs = 25) {
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            return (& $Action)
        } catch {
            $ex = $_.Exception
            $isTransient = $false
            while ($null -ne $ex) {
                if (($ex -is [System.IO.IOException]) -or ($ex -is [System.UnauthorizedAccessException])) {
                    $isTransient = $true
                    break
                }
                $ex = $ex.InnerException
            }
            if (-not $isTransient -or $attempt -ge $MaxAttempts) {
                throw
            }
            Start-Sleep -Milliseconds $DelayMs
        }
    }
}

# Offline read-only PE ABI preflight when target UE4SS.dll is present (STRICTLY fail-closed unless -Force!)
$TargetUe4ssDll = Join-Path $Ue4ssDir "UE4SS.dll"
if (Test-Path -LiteralPath $TargetUe4ssDll) {
    $ResolvedPy = $null
    if (Test-Path -LiteralPath $PythonExe) {
        $ResolvedPy = (Resolve-Path -LiteralPath $PythonExe).Path
    } else {
        $PyCmd = Get-Command $PythonExe -ErrorAction SilentlyContinue
        if ($PyCmd) { $ResolvedPy = $PyCmd.Source }
    }

    if (-not $ResolvedPy) {
        Fail-Preflight "Python interpreter '$PythonExe' not found"
    } else {
        $PyOneLiner = "import ctypes, sys; d = ctypes.CDLL(sys.argv[1]); d.uecap_verify_ue4ss_pe_abi.argtypes = [ctypes.c_wchar_p, ctypes.c_char_p, ctypes.c_int]; d.uecap_verify_ue4ss_pe_abi.restype = ctypes.c_int; b = ctypes.create_string_buffer(4096); rc = d.uecap_verify_ue4ss_pe_abi(sys.argv[2], b, len(b)); print(b.value.decode('utf-8', errors='replace')); sys.exit(0 if rc >= 0 else 2)"
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $ResolvedPy
        $psi.Arguments = ('-X utf8 -c "{0}" "{1}" "{2}"' -f $PyOneLiner, $SrcDll, $TargetUe4ssDll)
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true

        $exitCode = -1
        $abiOut = ""
        $abiErr = ""
        try {
            $proc = [System.Diagnostics.Process]::Start($psi)
            try {
                $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
                $stderrTask = $proc.StandardError.ReadToEndAsync()
                if (-not $proc.WaitForExit(15000)) {
                    try { $proc.Kill() } catch {}
                    throw "preflight subprocess timed out after 15s"
                }
                $exitCode = $proc.ExitCode
                $abiOut = $stdoutTask.GetAwaiter().GetResult().Trim()
                $abiErr = $stderrTask.GetAwaiter().GetResult().Trim()
            } finally {
                $proc.Dispose()
            }
        } catch {
            Fail-Preflight ("could not run preflight helper: " + $_.Exception.Message)
            $exitCode = 0
            $abiOut = ""
        }

        if ($exitCode -ne 0) {
            Fail-Preflight "preflight exited with code $exitCode ($abiErr)"
        } elseif (-not $abiOut) {
            if (-not $Force) {
                Fail-Preflight "preflight produced empty stdout ($abiErr)"
            }
        } else {
            $abi = $null
            try {
                $abi = $abiOut | ConvertFrom-Json
            } catch {
                Fail-Preflight "preflight returned invalid JSON: $abiOut"
            }
            if ($null -ne $abi) {
                if ($null -eq $abi.bridge_level) {
                    Fail-Preflight "preflight JSON missing bridge_level: $abiOut"
                } elseif ([int]$abi.bridge_level -le 0) {
                    Fail-Preflight "target UE4SS.dll failed ABI verification (bridge_level=$($abi.bridge_level), detail=$($abi.detail))"
                } elseif ([int]$abi.bridge_level -eq 1) {
                    Write-Warning "[UECapture] Target UE4SS.dll verified at Level 1 (native graphics/RPC capture only, slots=$($abi.verified_vtable_slots), detail=$($abi.detail))."
                } else {
                    Write-Host "[UECapture] Target UE4SS.dll offline ABI preflight PASSED: Level $($abi.bridge_level) (slots=$($abi.verified_vtable_slots), $($abi.detail))" -ForegroundColor Cyan
                }
            }
        }
    }
}

# Atomic same-volume staged deployment with cross-process exclusive directory lock,
# interrupted-transaction recovery, and rollback on failure
$ModsDir           = Join-Path $Ue4ssDir "Mods"
if (-not (Test-Path -LiteralPath $ModsDir)) {
    New-Item -ItemType Directory -Force -Path $ModsDir | Out-Null
}
$DeployLockPath    = Join-Path $ModsDir "UECapture.__deploy.lock"
$DstMod            = Join-Path $ModsDir "UECapture"
$StagingMod        = Join-Path $ModsDir "UECapture.__staging__"
$BackupMod         = Join-Path $ModsDir "UECapture.__backup__"
$ModsTxt           = Join-Path $ModsDir "mods.txt"
$ModsTxtStaging    = Join-Path $ModsDir "mods.txt.__staging__"
$ModsTxtBackupTmp  = Join-Path $ModsDir "mods.txt.__backup_tmp__"
$ModsTxtBackup     = Join-Path $ModsDir "mods.txt.__backup__"
$TxnMarkerTmp      = Join-Path $ModsDir "UECapture.__txn_tmp__"
$TxnMarker         = Join-Path $ModsDir "UECapture.__txn__"

# Acquire OS-kernel exclusive lock (`FileShare.None` + `DeleteOnClose`) BEFORE inspecting/recovering any
# transaction markers, backups, or staging paths so concurrent deployments targeting the same UE4SS directory
# serialize cleanly and can NEVER roll back another live process's in-progress commit!
$DeployLockStream = $null
$lockSw = [System.Diagnostics.Stopwatch]::StartNew()
while ($null -eq $DeployLockStream) {
    try {
        $DeployLockStream = New-Object System.IO.FileStream(
            $DeployLockPath,
            [System.IO.FileMode]::OpenOrCreate,
            [System.IO.FileAccess]::ReadWrite,
            [System.IO.FileShare]::None,
            64,
            [System.IO.FileOptions]::DeleteOnClose)
    } catch {
        $ex = $_.Exception
        $isContended = $false
        while ($null -ne $ex) {
            if (($ex -is [System.IO.IOException]) -or ($ex -is [System.UnauthorizedAccessException])) {
                $isContended = $true
                break
            }
            $ex = $ex.InnerException
        }
        if (-not $isContended) {
            Fail-Transaction "unable to create deployment lock '$DeployLockPath' ($($_.Exception.Message))"
        }
        if ($lockSw.ElapsedMilliseconds -ge $LockTimeoutMs) {
            Fail-Transaction "another UECapture deployment is already active for '$ModsDir' (lock '$DeployLockPath' busy after ${LockTimeoutMs}ms)"
        }
        Start-Sleep -Milliseconds 50
    }
}

try {
# 0. Discard strictly pre-commit temp scratch files (never published, live files untouched before commit marker).
if (Test-Path -LiteralPath $ModsTxtBackupTmp) { Remove-Item -LiteralPath $ModsTxtBackupTmp -Force }
if (Test-Path -LiteralPath $TxnMarkerTmp)     { Remove-Item -LiteralPath $TxnMarkerTmp -Force }

# 1. Recover any previously interrupted deployment BEFORE touching or deleting any backups!
#    Two-phase transaction marker:
#      - "committing" (or legacy "commit"/"commit_v2"): live swap was in progress -> roll back from backups.
#      - "committed": live directory & mods.txt already succeeded, interrupted only during post-commit cleanup ->
#                     finish deleting stale backups FIRST and delete $TxnMarker VERY LAST!
#    All recovery failures call Fail-Transaction (ALWAYS fatal, NEVER bypassed by -Force!).
function Get-FileSha256Hex {
    param([string]$FilePath)
    $shaAlg = [System.Security.Cryptography.SHA256]::Create()
    try {
        $fs = [System.IO.File]::OpenRead($FilePath)
        try { return [System.BitConverter]::ToString($shaAlg.ComputeHash($fs)).Replace("-", "").ToUpperInvariant() }
        finally { $fs.Dispose() }
    } finally { $shaAlg.Dispose() }
}

$HasTxn          = Test-Path -LiteralPath $TxnMarker
$TxnState        = ""
$TxnPreExisted   = $null
$TxnTargetDllSha = ""
$TxnStagedFiles  = $null
if ($HasTxn) {
    try {
        $rawTxn = Invoke-TransientFsRetry { [System.IO.File]::ReadAllText($TxnMarker, [System.Text.Encoding]::UTF8) }
        $trimmedTxn = if ($null -eq $rawTxn) { "" } else { $rawTxn.Trim() }
        if ($trimmedTxn.StartsWith("{")) {
            $parsedTxn = $trimmedTxn | ConvertFrom-Json -ErrorAction Stop
            $TxnState = if ($null -ne $parsedTxn.stage) { ([string]$parsedTxn.stage).Trim() } else { "" }
            if ($null -ne $parsedTxn.preExisted) {
                $TxnPreExisted = [bool]$parsedTxn.preExisted
            }
            if ($null -ne $parsedTxn.targetDllSha) {
                $TxnTargetDllSha = ([string]$parsedTxn.targetDllSha).Trim().ToUpperInvariant()
            }
            if ($null -ne $parsedTxn.stagedFiles) {
                $TxnStagedFiles = @{}
                foreach ($prop in $parsedTxn.stagedFiles.PSObject.Properties) {
                    $normKey = ([string]$prop.Name).TrimStart('\', '/').Replace('/', '\').ToLowerInvariant()
                    $TxnStagedFiles[$normKey] = ([string]$prop.Value).Trim().ToUpperInvariant()
                }
            }
        } else {
            # Legacy plain-text marker ("commit" / "committing" / "commit_v2" / "committed"): preExisted unknown ($null).
            $TxnState = $trimmedTxn
        }
    } catch {
        Fail-Transaction "unable to read existing transaction marker '$TxnMarker' ($($_.Exception.Message)); preserving backups"
    }
}

$IsCommittedCleanup = ($HasTxn -and ($TxnState -eq "committed") -and (Test-Path -LiteralPath $DstMod) -and ((-not (Test-Path -LiteralPath $ModsTxtBackup)) -or (Test-Path -LiteralPath $ModsTxt)))
if ($IsCommittedCleanup) {
    Write-Warning "[UECapture] Detected previously committed deployment interrupted during post-commit cleanup; finishing backup cleanup."
    try {
        if (Test-Path -LiteralPath $BackupMod)     { Invoke-TransientFsRetry { if (Test-Path -LiteralPath $BackupMod)     { Remove-Item -LiteralPath $BackupMod -Recurse -Force -ErrorAction Stop } } }
        if (Test-Path -LiteralPath $ModsTxtBackup) { Invoke-TransientFsRetry { if (Test-Path -LiteralPath $ModsTxtBackup) { Remove-Item -LiteralPath $ModsTxtBackup -Force -ErrorAction Stop } } }
        if (Test-Path -LiteralPath $TxnMarker)     { Invoke-TransientFsRetry { if (Test-Path -LiteralPath $TxnMarker)     { Remove-Item -LiteralPath $TxnMarker -Force -ErrorAction Stop } } }
    } catch {
        Fail-Transaction "post-commit cleanup failed ($($_.Exception.Message)); preserving committed marker and remaining backups for next retry"
    }
} else {
    $NeedDirRecovery     = $HasTxn -or ((-not (Test-Path -LiteralPath $DstMod)) -and (Test-Path -LiteralPath $BackupMod))
    $NeedModsTxtRecovery = ($HasTxn -and (Test-Path -LiteralPath $ModsTxtBackup)) -or ((-not (Test-Path -LiteralPath $ModsTxt)) -and (Test-Path -LiteralPath $ModsTxtBackup))
    if ($NeedDirRecovery -or $NeedModsTxtRecovery) {
        Write-Warning "[UECapture] Detected interrupted previous deployment; recovering original state before upgrading."
        try {
            if ($NeedDirRecovery -and (Test-Path -LiteralPath $BackupMod)) {
                if (Test-Path -LiteralPath $DstMod) {
                    Remove-Item -LiteralPath $DstMod -Recurse -Force -ErrorAction Stop
                }
                [System.IO.Directory]::Move($BackupMod, $DstMod)
            } elseif ($NeedDirRecovery -and ($TxnPreExisted -eq $false) -and ($TxnState -eq "committing") -and (Test-Path -LiteralPath $DstMod) -and (-not (Test-Path -LiteralPath $BackupMod))) {
                # F-P2-25: Fresh install interrupted after promoting staging dir and before committing.
                # NEVER recursively delete `$DstMod` unless EVERY file inside is cryptographically proven to belong
                # to the interrupted transaction (`stagedFiles` / `targetDllSha`); preserve any externally added user
                # files or replaced DLLs and fail closed on ownership conflict!
                $ownedMap = @{}
                if ($null -ne $TxnStagedFiles -and $TxnStagedFiles.Count -gt 0) {
                    $ownedMap = $TxnStagedFiles
                } elseif ($TxnTargetDllSha -match '^[0-9A-F]{64}$') {
                    $ownedMap["dlls\main.dll"] = $TxnTargetDllSha
                } else {
                    throw "fresh-install recovery cannot prove directory ownership (missing stagedFiles/targetDllSha in transaction marker)"
                }
                $liveFiles = @(Get-ChildItem -LiteralPath $DstMod -Recurse -File -Force -ErrorAction Stop)
                $conflicts = New-Object System.Collections.Generic.List[string]
                foreach ($lf in $liveFiles) {
                    $relPath = $lf.FullName.Substring($DstMod.Length).TrimStart('\', '/').Replace('/', '\')
                    $relKey  = $relPath.ToLowerInvariant()
                    if (-not $ownedMap.ContainsKey($relKey)) {
                        $conflicts.Add("unowned:$relPath")
                        continue
                    }
                    $expectedSha = $ownedMap[$relKey]
                    $actualSha   = Get-FileSha256Hex $lf.FullName
                    if (($expectedSha -notmatch '^[0-9A-F]{64}$') -or ($actualSha -ne $expectedSha)) {
                        $conflicts.Add("modified:$relPath")
                    }
                }
                if ($conflicts.Count -gt 0) {
                    throw ("fresh-install recovery conflict: preserving '$DstMod' because directory contains external or modified files (" + ($conflicts -join ", ") + ")")
                }
                Remove-Item -LiteralPath $DstMod -Recurse -Force -ErrorAction Stop
            }
            if ($NeedModsTxtRecovery -and (Test-Path -LiteralPath $ModsTxtBackup)) {
                if (Test-Path -LiteralPath $ModsTxt) {
                    [System.IO.File]::Replace($ModsTxtBackup, $ModsTxt, [NullString]::Value, $true)
                } else {
                    [System.IO.File]::Move($ModsTxtBackup, $ModsTxt)
                }
            }
            if (Test-Path -LiteralPath $TxnMarker) { Remove-Item -LiteralPath $TxnMarker -Force -ErrorAction Stop }
        } catch {
            Fail-Transaction "recovery of previously interrupted deployment failed ($($_.Exception.Message)); preserving backup & transaction marker for next retry"
        }
    }
}

# Safety invariant (NEVER bypassed by -Force): refuse to continue if any unrecovered backup or transaction marker remains!
if ((Test-Path -LiteralPath $TxnMarker) -or (Test-Path -LiteralPath $BackupMod) -or ((Test-Path -LiteralPath $ModsTxtBackup) -and (-not (Test-Path -LiteralPath $ModsTxt)))) {
    Fail-Transaction "unrecovered deployment transaction/backup artifacts still remain; refusing to discard backups"
}
if (Test-Path -LiteralPath $StagingMod)     { Remove-Item -LiteralPath $StagingMod -Recurse -Force }
if (Test-Path -LiteralPath $ModsTxtStaging) { Remove-Item -LiteralPath $ModsTxtStaging -Force }
# A leftover `$ModsTxtBackup` here can only exist if a prior run crashed after backup publish and BEFORE `$TxnMarker`
# (while live `$ModsTxt` remained intact); safe to clean now.
if ((Test-Path -LiteralPath $ModsTxtBackup) -and (Test-Path -LiteralPath $ModsTxt)) { Remove-Item -LiteralPath $ModsTxtBackup -Force }

$LegacyRelPaths = @(
    "scripts\main.lua",
    "scripts\ue_capture_client.lua",
    "bin\ue_capture.dll",
    "dlls\main.dll",
    "enabled.txt"
)

try {
    [System.IO.Directory]::CreateDirectory((Join-Path $StagingMod "dlls")) | Out-Null

    # Preserve any unrelated user files from an existing UECapture directory while strictly excluding legacy Lua/bin artifacts.
    if (Test-Path -LiteralPath $DstMod) {
        try {
            $existingFiles = Get-ChildItem -LiteralPath $DstMod -Recurse -File -Force -ErrorAction Stop
        } catch {
            Fail-Transaction "failed to enumerate existing user files in '$DstMod' ($($_.Exception.Message)); aborting deployment without replacing directory"
        }
        foreach ($ef in $existingFiles) {
            $rel = $ef.FullName.Substring($DstMod.Length).TrimStart('\', '/')
            $skip = $false
            foreach ($lr in $LegacyRelPaths) {
                if ($rel -ieq $lr) { $skip = $true; break }
            }
            if (-not $skip) {
                $destCopy = Join-Path $StagingMod $rel
                [System.IO.Directory]::CreateDirectory((Split-Path -Parent $destCopy)) | Out-Null
                [System.IO.File]::Copy($ef.FullName, $destCopy, $true)
            }
        }
    }

    [System.IO.File]::Copy($SrcDll, (Join-Path $StagingMod "dlls\main.dll"), $true)
    [System.IO.File]::Copy($SrcEnabled, (Join-Path $StagingMod "enabled.txt"), $true)

    # Stage mods.txt update before touching live directories (supports 0-byte empty & whitespace-only mods.txt!)
    $hasModsTxt = [System.IO.File]::Exists($ModsTxt)
    if ($hasModsTxt) {
        $Raw = [System.IO.File]::ReadAllText($ModsTxt)
        if ($null -eq $Raw) { $Raw = "" }
        if ($Raw -match "(?m)^\s*UECapture\s*:\s*\d+") {
            $Raw = $Raw -replace "(?m)^(\s*UECapture\s*:\s*)\d+", "`${1}1"
        } elseif ($Raw -match "(?m)^;?\s*Built-in keybinds") {
            $Raw = $Raw -replace "(?m)^(;?\s*Built-in keybinds)", "UECapture : 1`r`n`r`n`$1"
        } elseif ([string]::IsNullOrWhiteSpace($Raw)) {
            $Raw = "UECapture : 1`r`n"
        } else {
            $Raw = $Raw.TrimEnd() + "`r`nUECapture : 1`r`n"
        }
        [System.IO.File]::WriteAllText($ModsTxtStaging, $Raw, [System.Text.UTF8Encoding]::new($false))
    }

    # Commit transaction (two-phase journal):
    #   1. Copy mods.txt -> temp -> verify size -> atomic Move to `$ModsTxtBackup` (complete BEFORE marker exists!)
    #   2. Write "committing" -> temp -> atomic Move to `$TxnMarker`
    #   3. Move live dir -> `$BackupMod`, promote `$StagingMod` -> `$DstMod`, atomic Replace `$ModsTxtStaging` -> `$ModsTxt`
    #   4. Atomically transition `$TxnMarker` -> "committed"
    #   5. Delete `$BackupMod`, delete `$ModsTxtBackup`, and ONLY THEN delete `$TxnMarker` VERY LAST!
    $movedOldToBackup = $false
    $promotedNew      = $false
    $backedUpModsTxt  = $false
    try {
        if ($hasModsTxt) {
            $origLen = (Get-Item -LiteralPath $ModsTxt).Length
            [System.IO.File]::Copy($ModsTxt, $ModsTxtBackupTmp, $true)
            $copyLen = (Get-Item -LiteralPath $ModsTxtBackupTmp).Length
            if ($copyLen -ne $origLen) {
                throw "mods.txt backup copy size mismatch (expected=$origLen, got=$copyLen)"
            }
            [System.IO.File]::Move($ModsTxtBackupTmp, $ModsTxtBackup)
            $backedUpModsTxt = $true
        }
        $dstPreExisted = Test-Path -LiteralPath $DstMod
        $targetDllSha = Get-FileSha256Hex $SrcDll
        $stagedManifest = @{}
        foreach ($sf in (Get-ChildItem -LiteralPath $StagingMod -Recurse -File -Force -ErrorAction Stop)) {
            $sRel = $sf.FullName.Substring($StagingMod.Length).TrimStart('\', '/').Replace('/', '\')
            $stagedManifest[$sRel] = Get-FileSha256Hex $sf.FullName
        }
        $committingJson = (@{
            stage        = "committing"
            preExisted   = [bool]$dstPreExisted
            targetDllSha = $targetDllSha
            hadModsTxt   = [bool]$hasModsTxt
            stagedFiles  = $stagedManifest
        } | ConvertTo-Json -Compress -Depth 4)
        [System.IO.File]::WriteAllText($TxnMarkerTmp, $committingJson, [System.Text.UTF8Encoding]::new($false))
        [System.IO.File]::Move($TxnMarkerTmp, $TxnMarker)

        if ($dstPreExisted) {
            [System.IO.Directory]::Move($DstMod, $BackupMod)
            $movedOldToBackup = $true
        }
        [System.IO.Directory]::Move($StagingMod, $DstMod)
        $promotedNew = $true

        if ($hasModsTxt) {
            [System.IO.File]::Replace($ModsTxtStaging, $ModsTxt, [NullString]::Value, $true)
        }

        $committedJson = (@{
            stage        = "committed"
            preExisted   = [bool]$dstPreExisted
            targetDllSha = $targetDllSha
            hadModsTxt   = [bool]$hasModsTxt
            stagedFiles  = $stagedManifest
        } | ConvertTo-Json -Compress -Depth 4)
        Invoke-TransientFsRetry {
            if (-not (Test-Path -LiteralPath $TxnMarkerTmp)) {
                [System.IO.File]::WriteAllText($TxnMarkerTmp, $committedJson, [System.Text.UTF8Encoding]::new($false))
            }
            if (Test-Path -LiteralPath $TxnMarker) {
                [System.IO.File]::Replace($TxnMarkerTmp, $TxnMarker, [NullString]::Value, $true)
            } else {
                [System.IO.File]::Move($TxnMarkerTmp, $TxnMarker)
            }
        }
    } catch {
        # Roll back BOTH live directory AND mods.txt; NEVER clear `$TxnMarker` if any rollback step fails
        # or any backup remains un-restored on disk!
        $rollbackClean = $true
        if ($backedUpModsTxt -and (Test-Path -LiteralPath $ModsTxtBackup)) {
            try {
                if (Test-Path -LiteralPath $ModsTxt) {
                    [System.IO.File]::Replace($ModsTxtBackup, $ModsTxt, [NullString]::Value, $true)
                } else {
                    [System.IO.File]::Move($ModsTxtBackup, $ModsTxt)
                }
            } catch {
                $rollbackClean = $false
            }
        }
        if ($promotedNew -and (Test-Path -LiteralPath $DstMod)) {
            try {
                Remove-Item -LiteralPath $DstMod -Recurse -Force -ErrorAction Stop
            } catch {
                $rollbackClean = $false
            }
        }
        if ($movedOldToBackup -and (Test-Path -LiteralPath $BackupMod)) {
            if (-not (Test-Path -LiteralPath $DstMod)) {
                try {
                    [System.IO.Directory]::Move($BackupMod, $DstMod)
                } catch {
                    $rollbackClean = $false
                }
            } else {
                $rollbackClean = $false
            }
        }
        if (($movedOldToBackup -and ((Test-Path -LiteralPath $BackupMod) -or (-not (Test-Path -LiteralPath $DstMod)))) -or
            ($backedUpModsTxt -and ((Test-Path -LiteralPath $ModsTxtBackup) -or (-not (Test-Path -LiteralPath $ModsTxt))))) {
            $rollbackClean = $false
        }
        if ($rollbackClean) {
            if (Test-Path -LiteralPath $TxnMarker) { try { Invoke-TransientFsRetry { if (Test-Path -LiteralPath $TxnMarker) { Remove-Item -LiteralPath $TxnMarker -Force -ErrorAction Stop } } } catch {} }
        } else {
            Write-Warning "[UECapture] Rollback was incomplete; preserving transaction marker and backups for safe recovery on next retry."
        }
        throw
    }

    # Post-commit cleanup: delete backups FIRST, and remove `$TxnMarker` VERY LAST!
    if ($movedOldToBackup -and (Test-Path -LiteralPath $BackupMod)) {
        Invoke-TransientFsRetry { if (Test-Path -LiteralPath $BackupMod) { Remove-Item -LiteralPath $BackupMod -Recurse -Force -ErrorAction Stop } }
    }
    if ($backedUpModsTxt -and (Test-Path -LiteralPath $ModsTxtBackup)) {
        Invoke-TransientFsRetry { if (Test-Path -LiteralPath $ModsTxtBackup) { Remove-Item -LiteralPath $ModsTxtBackup -Force -ErrorAction Stop } }
    }
    if (Test-Path -LiteralPath $TxnMarker) {
        Invoke-TransientFsRetry { if (Test-Path -LiteralPath $TxnMarker) { Remove-Item -LiteralPath $TxnMarker -Force -ErrorAction Stop } }
    }
} finally {
    if (Test-Path -LiteralPath $StagingMod)       { try { Remove-Item -LiteralPath $StagingMod -Recurse -Force } catch {} }
    if (Test-Path -LiteralPath $ModsTxtStaging)   { try { Remove-Item -LiteralPath $ModsTxtStaging -Force } catch {} }
    if (Test-Path -LiteralPath $ModsTxtBackupTmp) { try { Remove-Item -LiteralPath $ModsTxtBackupTmp -Force } catch {} }
    if (Test-Path -LiteralPath $TxnMarkerTmp)     { try { Remove-Item -LiteralPath $TxnMarkerTmp -Force } catch {} }
}
} finally {
    if ($null -ne $DeployLockStream) {
        try { $DeployLockStream.Dispose() } catch {}
        $DeployLockStream = $null
    }
}

Write-Host "[UECapture] Deployed pure C++ mod & enabled successfully at: $DstMod" -ForegroundColor Green
