param(
    [Parameter(Mandatory = $true, Position = 0)]
    [ValidateSet("asan", "tidy", "release")]
    [string]$Preset
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Find-VsDevCmd {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "vswhere.exe not found. Visual Studio 2022 with C++ x64 tools is required."
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw "Visual Studio 2022 with C++ x64 tools not found."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at $vcvars"
    }
    return $vcvars
}

function Import-Vcvars64 {
    $vcvars = Find-VsDevCmd
    $cmd = "`"$vcvars`" >nul && set"
    $lines = & cmd.exe /c $cmd
    if ($LASTEXITCODE -ne 0) {
        throw "vcvars64.bat failed with exit code $LASTEXITCODE"
    }
    foreach ($line in $lines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) {
            $name = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            [Environment]::SetEnvironmentVariable($name, $val, "Process")
        }
    }
}

function Find-Ninja {
    $cmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    if ($env:VSINSTALLDIR) {
        $vsNinja = Join-Path $env:VSINSTALLDIR "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
        if (Test-Path $vsNinja) { return $vsNinja }
    }
    throw "ninja.exe not found on PATH or inside Visual Studio."
}

function Find-ClangTidy {
    $cmd = Get-Command clang-tidy.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $candidates = @()
    if ($env:VSINSTALLDIR) {
        $candidates += Join-Path $env:VSINSTALLDIR "VC\Tools\Llvm\x64\bin\clang-tidy.exe"
        $candidates += Join-Path $env:VSINSTALLDIR "VC\Tools\Llvm\bin\clang-tidy.exe"
    }
    $candidates += "${env:ProgramFiles}\LLVM\bin\clang-tidy.exe"
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    throw "clang-tidy.exe not found on PATH, Visual Studio LLVM, or Program Files\LLVM."
}

function Invoke-Checked {
    param([string]$Exe, [string[]]$ArgList)
    & $Exe @ArgList
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed (exit $LASTEXITCODE): $Exe $($ArgList -join ' ')"
    }
}

Import-Vcvars64
$Ninja = Find-Ninja

switch ($Preset) {
    "asan" {
        $BuildDir = Join-Path $RepoRoot "build\asan"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "-DOPENPORT2_ENABLE_ASAN=ON",
            "-DOPENPORT2_BUILD_TESTS=ON"
        )
        Invoke-Checked cmake @("--build", $BuildDir)
        Invoke-Checked ctest @("--test-dir", $BuildDir, "--output-on-failure")
        Write-Host "=== ASan build & tests PASSED ==="
    }

    "tidy" {
        $clangTidy = Find-ClangTidy
        $BuildDir = Join-Path $RepoRoot "build\tidy"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
            "-DOPENPORT2_ENABLE_ASAN=OFF",
            "-DOPENPORT2_BUILD_TESTS=ON",
            "-DOPENPORT2_BUILD_TOOLS=ON"
        )

        $compileDb = Join-Path $BuildDir "compile_commands.json"
        if (-not (Test-Path $compileDb)) {
            throw "compile_commands.json not found at $compileDb"
        }
        $entries = Get-Content -Raw $compileDb | ConvertFrom-Json
        $cppFiles = $entries | ForEach-Object { $_.file } | Sort-Object -Unique
        if ($cppFiles.Count -eq 0) {
            throw "No .cpp files found in compile_commands.json."
        }

        foreach ($f in $cppFiles) {
            Write-Host "clang-tidy: $f"
            Invoke-Checked $clangTidy @("-p", $BuildDir, "--extra-arg=--target=x86_64-pc-windows-msvc", $f)
        }
        Write-Host "=== clang-tidy PASSED ($($cppFiles.Count) files) ==="
    }

    "release" {
        $BuildDir = Join-Path $RepoRoot "build\release"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DOPENPORT2_ENABLE_ASAN=OFF",
            "-DOPENPORT2_BUILD_TESTS=ON"
        )
        Invoke-Checked cmake @("--build", $BuildDir)
        Invoke-Checked ctest @("--test-dir", $BuildDir, "--output-on-failure")
        Write-Host "=== Release build & tests PASSED ==="
    }
}
