param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"

# Locate Visual Studio vcvars64.bat (vswhere first, then common paths fallback)
$vcvars = $null
$vswhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsInstall = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null | Select-Object -First 1
    if ($vsInstall) {
        $candidate = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $candidate) {
            $vcvars = $candidate
        }
    }
}

if (-not $vcvars) {
    $vsPaths = @(
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    )
    $vcvars = $vsPaths | Where-Object { Test-Path $_ } | Select-Object -First 1
}

if (-not $vcvars) {
    throw "Could not find Visual Studio vcvars64.bat."
}

$root = $PSScriptRoot
$buildDir = Join-Path $root "build"
$objDir = Join-Path $buildDir "obj"
$testObjDir = Join-Path $objDir "tests"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null
New-Item -ItemType Directory -Force -Path $testObjDir | Out-Null

$optFlags = if ($Configuration -eq "Release") { "/O2 /DNDEBUG /MT" } else { "/Od /Zi /D_DEBUG /MTd" }

$coreSources = @(
    "src\core\dv_parser.cpp",
    "src\core\dv_analyzer.cpp",
    "src\core\avi_writer.cpp",
    "src\core\avi_reader.cpp",
    "src\core\scene_splitter.cpp",
    "src\core\dv_simulator.cpp",
    "src\core\directshow_engine.cpp",
    "src\core\capture_controller.cpp",
    "src\core\config.cpp",
    "src\core\google_photos.cpp",
    "src\core\vhs_writer.cpp",
    "src\core\vhs_capture.cpp",
    "src\core\mcp_server.cpp"
)

$uiSources = @(
    "src\ui\d2d_theme.cpp",
    "src\ui\main_window.cpp",
    "src\main.cpp"
)

$testSources = @(
    "tests\test_main.cpp"
)

$allAppSources = ($coreSources + $uiSources) -join " "
$allTestSources = ($coreSources + $testSources) -join " "

$libs = "d2d1.lib dwrite.lib dwmapi.lib ole32.lib oleaut32.lib strmiids.lib uuid.lib comdlg32.lib shell32.lib shlwapi.lib user32.lib gdi32.lib advapi32.lib comctl32.lib winmm.lib uxtheme.lib winhttp.lib bcrypt.lib crypt32.lib ws2_32.lib mfplat.lib mfreadwrite.lib mfuuid.lib windowscodecs.lib"

# Generate manifest for DPI awareness & Common Controls v6
$manifestPath = Join-Path $buildDir "MiniDVTransfer.manifest"
@"
<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity version="1.0.0.0" processorArchitecture="amd64" name="MiniDVTransfer" type="win32"/>
  <description>MiniDV Transfer - Modern Re-imagined WinDV</description>
  <dependency>
    <dependentAssembly>
      <assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0"
        processorArchitecture="*" publicKeyToken="6595b64144ccf1df" language="*"/>
    </dependentAssembly>
  </dependency>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"@ | Set-Content -Path $manifestPath -Encoding UTF8

$buildBat = Join-Path $buildDir "compile.bat"
@"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b 1

echo [1/2] Compiling MiniDVTransfer.exe ($Configuration)...
cl.exe /nologo /std:c++17 /utf-8 /EHsc /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX $optFlags /I"$root\src" /Fo"$objDir\\" /Fe"$buildDir\MiniDVTransfer.exe" $allAppSources /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:"$manifestPath" $libs
if errorlevel 1 exit /b 1

echo [2/2] Compiling MiniDVTests.exe ($Configuration)...
cl.exe /nologo /std:c++17 /utf-8 /EHsc /W3 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX $optFlags /I"$root\src" /Fo"$testObjDir\\" /Fe"$buildDir\MiniDVTests.exe" $allTestSources /link /SUBSYSTEM:CONSOLE $libs
if errorlevel 1 exit /b 1

echo Build succeeded!
"@ | Set-Content -Path $buildBat -Encoding ASCII

& cmd.exe /c "`"$buildBat`""
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE"
}

if ($RunTests) {
    Write-Host "`nRunning MiniDVTests.exe..."
    & (Join-Path $buildDir "MiniDVTests.exe")
    if ($LASTEXITCODE -ne 0) {
        throw "Tests failed with exit code $LASTEXITCODE"
    }
}
