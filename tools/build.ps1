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
    throw "ninja.exe not found on PATH."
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
        $clangTidy = Get-Command clang-tidy.exe -ErrorAction SilentlyContinue
        if (-not $clangTidy) {
            throw "clang-tidy.exe not found on PATH."
        }
        $BuildDir = Join-Path $RepoRoot "build\tidy"
        Invoke-Checked cmake @(
            "-S", $RepoRoot,
            "-B", $BuildDir,
            "-G", "Ninja",
            "-DCMAKE_MAKE_PROGRAM=$Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
            "-DOPENPORT2_ENABLE_ASAN=OFF",
            "-DOPENPORT2_BUILD_TESTS=ON"
        )

        $cppFiles = @()
        foreach ($root in @("src", "tests", "tools")) {
            $dir = Join-Path $RepoRoot $root
            if (Test-Path $dir) {
                $cppFiles += Get-ChildItem -Path $dir -Recurse -Filter "*.cpp" |
                    ForEach-Object { $_.FullName }
            }
        }
        if ($cppFiles.Count -eq 0) {
            throw "No .cpp files found under src/, tests/, or tools/."
        }

        foreach ($f in $cppFiles) {
            Write-Host "clang-tidy: $f"
            Invoke-Checked $clangTidy.Source @("-p", $BuildDir, "--extra-arg=--target=x86_64-pc-windows-msvc", $f)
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
