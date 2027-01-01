[CmdletBinding()]
param(
    [switch]$TestOnly,
    [switch]$BuildOnly,
    [string[]]$Case,
    [string]$OutputDir
)

$ErrorActionPreference = "Stop"
if ($BuildOnly -and $Case.Count -gt 0) {
    throw "-BuildOnly and -Case cannot be combined"
}

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = if ($OutputDir) { $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir) } else { Join-Path $Root "build" }
if (-not (Test-Path $BuildDir)) {
    New-Item -ItemType Directory -Force $BuildDir | Out-Null
}

$Vcvars = "C:\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $Vcvars)) {
    throw "vcvars64.bat not found at $Vcvars"
}

$CoreSources = @(
    "src\base64.cpp",
    "src\sha256.cpp",
    "src\json.cpp",
    "src\gpt_compat.cpp",
    "src\config.cpp",
    "src\local_http.cpp",
    "src\provider_autodetect.cpp",
    "src\state_store.cpp",
    "src\folder.cpp",
    "src\management.cpp",
    "src\session_observation.cpp",
    "src\plugin_core.cpp"
) | ForEach-Object { '"{0}"' -f (Join-Path $Root $_) }

$CoreList = $CoreSources -join " "
$CommonFlags = "/nologo /std:c++17 /EHsc /O2 /MT /utf-8 /W4 /WX /I`"$Root\src`""

$DllOut = Join-Path $BuildDir "xingchi-turn-fold-v0.10.0.dll"
if (-not $TestOnly) {
    $AbiPath = Join-Path $Root "src\plugin_abi.cpp"
    if (-not (Test-Path $AbiPath)) {
        throw "src\plugin_abi.cpp not found"
    }
    $DllCmd = "call `"$Vcvars`" >nul && cd /d `"$BuildDir`" && cl $CommonFlags /LD $CoreList `"$AbiPath`" /Fo:.\ /Fe:`"$DllOut`" /link /NOLOGO winhttp.lib shell32.lib ole32.lib"
    Write-Host "[BUILD] DLL -> $DllOut"
    cmd /c $DllCmd
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

$TestExe = Join-Path $BuildDir "tests.exe"
$TestCmd = "call `"$Vcvars`" >nul && cd /d `"$BuildDir`" && cl $CommonFlags /DXCTF_TESTING $CoreList `"$(Join-Path $Root 'tests\test_main.cpp')`" /Fo:.\ /Fe:`"$TestExe`" /link /NOLOGO winhttp.lib shell32.lib ws2_32.lib ole32.lib"
Write-Host "[BUILD] Tests -> $TestExe"
cmd /c $TestCmd
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

if ($BuildOnly) {
    exit 0
}

if ($Case.Count -gt 0) {
    Write-Host "[RUN] $TestExe --case $($Case -join ' ')"
    & $TestExe --case @Case
} else {
    Write-Host "[RUN] $TestExe"
    & $TestExe
}
exit $LASTEXITCODE
