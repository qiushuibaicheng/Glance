# Run from any directory in Windows PowerShell 5.1 or PowerShell 7.
# Requires VS 2022 C++ x64 build tools and the Windows 11 SDK 10.0.26100 or later.
[CmdletBinding()]
param([switch]$Test, [switch]$Benchmark)

$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (!(Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer (vswhere.exe) not found.' }
$vs = & $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Install Visual Studio 2022 or Build Tools with Desktop development with C++.' }
$version = (Get-Content -LiteralPath (Join-Path $vs 'VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt') -Raw).Trim()
$vc = Join-Path $vs "VC\Tools\MSVC\$version"
$bin = Join-Path $vc 'bin\Hostx64\x64'
$cl = Join-Path $bin 'cl.exe'

# Select a single complete SDK version for headers, libraries and tools.
$kits = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10
$sdk = Get-ChildItem -LiteralPath (Join-Path $kits 'Include') -Directory |
    Where-Object { $_.Name -match '^10\.0\.\d+\.\d+$' -and [version]$_.Name -ge [version]'10.0.26100.0' } |
    Sort-Object { [version]$_.Name } -Descending |
    Where-Object {
        (Test-Path -LiteralPath "$($_.FullName)\cppwinrt\winrt\Windows.Data.Json.h") -and
        (Test-Path -LiteralPath "$kits\Lib\$($_.Name)\um\x64\windowsapp.lib") -and
        (Test-Path -LiteralPath "$kits\bin\$($_.Name)\x64\rc.exe")
    } | Select-Object -First 1 -ExpandProperty Name
if (!$sdk) { throw 'Install the Windows 11 SDK 10.0.26100 or later with C++/WinRT.' }
$inc = Join-Path $kits "Include\$sdk"
$lib = Join-Path $kits "Lib\$sdk"
$rc = Join-Path $kits "bin\$sdk\x64\rc.exe"

$options = @('/nologo','/std:c++17','/utf-8','/MT','/O2','/W4','/EHsc','/DUNICODE','/D_UNICODE','/DNOMINMAX')
$libraries = @('user32.lib','shell32.lib','ole32.lib','uuid.lib','gdi32.lib','gdiplus.lib','shlwapi.lib',
               'advapi32.lib','dwmapi.lib','windowsapp.lib','runtimeobject.lib')
$out = Join-Path $PSScriptRoot 'out'
$obj = Join-Path $out 'obj'
[void][IO.Directory]::CreateDirectory($obj)
$oldPath, $oldInclude, $oldLib = $env:Path, $env:INCLUDE, $env:LIB
Push-Location -LiteralPath $obj
try {
    $env:Path = "$bin;$oldPath"
    $env:INCLUDE = "$vc\include;$inc\ucrt;$inc\shared;$inc\um;$inc\winrt;$inc\cppwinrt"
    $env:LIB = "$vc\lib\x64;$lib\ucrt\x64;$lib\um\x64"
    $sources = Get-ChildItem -LiteralPath '..\..\native' -File -Filter '*.cpp' |
        Sort-Object Name | ForEach-Object { '..\..\native\' + $_.Name }

    # The .res already contains the manifest. Do not let LINK add another.
    & $rc /nologo /I '..\..\native' /fo app.res '..\..\native\app.rc'
    if ($LASTEXITCODE -ne 0) { throw 'Resource compilation failed.' }
    & $cl @options @sources app.res '/Fe..\Glance.exe' /link /SUBSYSTEM:WINDOWS /MANIFEST:NO @libraries
    if ($LASTEXITCODE -ne 0) { throw "Glance build failed ($LASTEXITCODE)." }
    Write-Host "Built $out\Glance.exe"

    if ($Test -or $Benchmark) {
        & $cl @options '..\..\tests\edge_test.cpp' /Feedge_test.exe /link /SUBSYSTEM:CONSOLE
        if ($LASTEXITCODE -ne 0) { throw 'Edge test build failed.' }
        & '.\edge_test.exe'
        if ($LASTEXITCODE -ne 0) { throw "Edge test failed ($LASTEXITCODE)." }

        # Reuse the exact observer object linked into Glance.
        & $cl @options '..\..\tests\observer_test.cpp' observer.obj /Feobserver_test.exe /link /SUBSYSTEM:CONSOLE @libraries
        if ($LASTEXITCODE -ne 0) { throw 'Observer test build failed.' }
        & '.\observer_test.exe'
        if ($LASTEXITCODE -ne 0) { throw "Observer test failed ($LASTEXITCODE)." }

        # Pipe the GUI executable so Windows PowerShell waits for its exit code.
        & '..\Glance.exe' --check | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "Glance check failed ($LASTEXITCODE)." }
        & '..\..\tests\report_test.ps1' -Exe (Resolve-Path '..\Glance.exe').Path
        Write-Host 'All Glance checks passed.'
    }
    if ($Benchmark) {
        # This target embeds the real window procedure with off-screen placement.
        & $cl @options '..\..\tests\panel_bench.cpp' observer.obj ui.obj material.obj report.obj /Fepanel_bench.exe /link /SUBSYSTEM:CONSOLE @libraries
        if ($LASTEXITCODE -ne 0) { throw 'Panel benchmark build failed.' }
        & '.\panel_bench.exe'
        if ($LASTEXITCODE -ne 0) { throw "Panel benchmark failed ($LASTEXITCODE)." }
    }
} finally {
    $env:Path, $env:INCLUDE, $env:LIB = $oldPath, $oldInclude, $oldLib
    Pop-Location
}
