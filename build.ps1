param(
    [switch]$TestOnly
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $Root "build"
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
    "src\config.cpp",
    "src\local_http.cpp",
    "src\provider_autodetect.cpp",
    "src\folder.cpp",
    "src\plugin_core.cpp"
) | Where-Object { Test-Path (Join-Path $Root $_) } | ForEach-Object { "`"$_`"" }

$CoreList = $CoreSources -join " "
$CommonFlags = "/nologo /std:c++17 /EHsc /O2 /MT /utf-8 /W4 /WX /Isrc"

if (-not $TestOnly) {
    $AbiPath = Join-Path $Root "src\plugin_abi.cpp"
    if (-not (Test-Path $AbiPath)) {
        throw "src\plugin_abi.cpp not found"
    }
    $DllOut = "build\xingchi-turn-fold-v0.2.1.dll"
    $DllCmd = "call `"$Vcvars`" >nul && cd /d `"$Root`" && cl $CommonFlags /LD $CoreList `"src\plugin_abi.cpp`" /Fo:build\ /Fe:`"$DllOut`" /link /NOLOGO winhttp.lib"
    Write-Host "[BUILD] DLL -> $DllOut"
    cmd /c $DllCmd
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

$TestExe = "build\tests.exe"
$TestCmd = "call `"$Vcvars`" >nul && cd /d `"$Root`" && cl $CommonFlags $CoreList `"tests\test_main.cpp`" /Fo:build\ /Fe:`"$TestExe`" /link /NOLOGO winhttp.lib ws2_32.lib"
Write-Host "[BUILD] Tests -> $TestExe"
cmd /c $TestCmd
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

Write-Host "[RUN] $TestExe"
& (Join-Path $Root $TestExe)
exit $LASTEXITCODE
