param(
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "Release",
    [string]$AbiProfile = "ue4ss_v3_msvc143_md",
    [switch]$RunBench,
    [switch]$Lightweight
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path

function Invoke-HiddenTool([string]$File, [string]$Arguments) {
    $run = New-Object System.Diagnostics.ProcessStartInfo
    $run.FileName = $File
    $run.Arguments = $Arguments
    $run.WorkingDirectory = $Root
    $run.UseShellExecute = $false
    $run.CreateNoWindow = $true
    $run.WindowStyle = [System.Diagnostics.ProcessWindowStyle]::Hidden
    $run.RedirectStandardOutput = $true
    $run.RedirectStandardError = $true
    $child = [System.Diagnostics.Process]::Start($run)
    try {
        $stdout = $child.StandardOutput.ReadToEndAsync()
        $stderr = $child.StandardError.ReadToEndAsync()
        $child.WaitForExit()
        $stdout.GetAwaiter().GetResult() -split '\r?\n' | Where-Object { $_ }
        $stderr.GetAwaiter().GetResult() -split '\r?\n' | Where-Object { $_ }
        if ($child.ExitCode -ne 0) { throw "$File exited with code $($child.ExitCode)" }
    } finally {
        $child.Dispose()
    }
}

# Auto-discover Visual Studio (2022 / 2026+) x64 C++ tools via vswhere or standard paths
$VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$VsPath = $null
if (Test-Path $VsWhere) {
    $VsPath = Invoke-HiddenTool $VsWhere '-latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath' | Select-Object -First 1
}
if (-not $VsPath -and $env:VSINSTALLDIR -and (Test-Path (Join-Path $env:VSINSTALLDIR "VC\Auxiliary\Build\vcvars64.bat"))) {
    $VsPath = $env:VSINSTALLDIR.TrimEnd('\', '/')
}
if (-not $VsPath) {
    throw "Visual Studio x64 C++ build tools (vcvars64.bat) not found."
}

$VcVars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $VcVars)) {
    throw "vcvars64.bat missing under '$VsPath'."
}

# Independently discover CMake and Ninja (VS bundled OR system PATH)
$CMake = Join-Path $VsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $CMake)) {
    $extCmake = Get-Command cmake -ErrorAction SilentlyContinue
    if (-not $extCmake) { throw "cmake.exe not found in Visual Studio or PATH." }
    $CMake = $extCmake.Source
}

$Ninja = Join-Path $VsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
if (-not (Test-Path $Ninja)) {
    $extNinja = Get-Command ninja -ErrorAction SilentlyContinue
    $Ninja = if ($extNinja) { $extNinja.Source } else { $null }
}

$BuildDir = Join-Path $Root "build"
if ($Ninja) {
    $GenArgs = "-G Ninja -DCMAKE_MAKE_PROGRAM=`"$Ninja`" -DCMAKE_BUILD_TYPE=$Config -DUECAP_UE4SS_ABI_PROFILE=`"$AbiProfile`""
    $BuildCmd = "`"$CMake`" --build `"$BuildDir`""
} else {
    $GenArgs = "-A x64 -DUECAP_UE4SS_ABI_PROFILE=`"$AbiProfile`""
    $BuildCmd = "`"$CMake`" --build `"$BuildDir`" --config $Config"
}

$CmdLine = "`"$VcVars`" && `"$CMake`" -S `"$Root`" -B `"$BuildDir`" $GenArgs && $BuildCmd"

Write-Host "[UECapture] Building x64 ($Config, profile=$AbiProfile) using MSVC from: $VsPath" -ForegroundColor Cyan
$commandProcessor = Join-Path ([Environment]::SystemDirectory) 'cmd.exe'
Invoke-HiddenTool $commandProcessor ('/d /s /c "' + $CmdLine + '"')

$DllOut = Join-Path $Root "Mods\UECapture\dlls\main.dll"
Write-Host "[UECapture] Built pure C++ UE4SS Mod: $DllOut ($((Get-Item $DllOut).Length) bytes)" -ForegroundColor Green

if ($RunBench) {
    $ResolveBinExe = {
        param([string]$ExeName)
        $candidates = @(
            (Join-Path $BuildDir (Join-Path "bin" (Join-Path $Config $ExeName))),
            (Join-Path $BuildDir (Join-Path "bin" $ExeName))
        )
        foreach ($cand in $candidates) {
            if (Test-Path -LiteralPath $cand) { return $cand }
        }
        throw "Required test executable '$ExeName' not found under '$BuildDir\bin' (Config=$Config)."
    }

    if ($Config -eq 'Release') {
        $PyExe = (Get-Command python -ErrorAction Stop).Source
        Invoke-HiddenTool $PyExe ('-X utf8 "' + (Join-Path $Root "tests\verify_pe_and_abi.py") + '" --expect-profile "' + $AbiProfile + '"')
    } else {
        Write-Host "[UECapture] Skipping verify_pe_and_abi.py for non-Release config '$Config' (Release CRT ABI check)." -ForegroundColor Yellow
    }

    $GtExe = & $ResolveBinExe "verify_game_thread_cpp.exe"
    Invoke-HiddenTool $GtExe ''

    $DetAudExe = & $ResolveBinExe "verify_deterministic_audio_cpp.exe"
    Invoke-HiddenTool $DetAudExe ('"{0}" "{1}"' -f $DllOut, (Join-Path $BuildDir "det_audio_out"))

    $BenchExe = & $ResolveBinExe "synthetic_swapchain_bench.exe"
    $OutDir   = Join-Path $BuildDir "test_outputs"
    $benchArgs = '"{0}" "{1}"' -f $DllOut, $OutDir
    if ($Lightweight) { $benchArgs += ' --lightweight' }
    Invoke-HiddenTool $BenchExe $benchArgs
}
