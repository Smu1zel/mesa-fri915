# SPDX-License-Identifier: MIT
# Run in a fresh Windows PowerShell process. The Fri915 and Mesa checkouts
# are siblings called src and mesa. Use the configured MinGW32 build-i915.
param([string]$Msys = 'C:\MSYS2',
      [string]$VcVars = 'C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars32.bat')
$ErrorActionPreference = 'Stop'
Set-Location (Join-Path $PSScriptRoot '..\..\..\..\..\..')
if (!(Test-Path build-i915/build.ninja)) {
    throw 'Configure the x86 i915 build first with src\mesa_winsys\build-i915.ps1'
}
$out = 'build-i915\wddm-x86'
New-Item -ItemType Directory -Force $out | Out-Null
$cl = "cl /nologo /W4 /WX /MT /O2 /LD /Isrc\common /Fo:$out\kmt.obj /Fe:$out\fri915-kmt.dll mesa\src\gallium\winsys\i915\wddm\kmt.c gdi32.lib user32.lib /link /SUBSYSTEM:WINDOWS,6.00"
& cmd.exe /d /c ('call "' + $VcVars + '" 10.0.19041.0 && ' + $cl)
if ($LASTEXITCODE) { throw 'KMT bridge failed' }
$env:Path = "$(Split-Path (Get-Command python.exe).Source);$Msys\mingw32\bin;$Msys\usr\bin;$env:Path"
$env:PYTHONPATH = "$PWD\.build-tools"
$env:CC = 'gcc'
$env:CXX = 'g++'
$target = 'src/gallium/winsys/i915/wddm/i915-wddm-check.exe'
ninja -C build-i915 $target
if ($LASTEXITCODE) { throw 'Mesa build failed' }
Copy-Item "build-i915/$target" $out
Copy-Item "$Msys\mingw32\bin\libwinpthread-1.dll" $out
Copy-Item "$Msys\mingw32\share\licenses\libwinpthread" $out -Recurse -Force
Copy-Item mesa/docs/license.rst $out
$env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
& "$out\i915-wddm-check.exe" capture | Set-Content "$out\capture.txt" -Encoding ascii
if ($LASTEXITCODE) { throw 'Offline capture failed' }
$validator = 'src\kmd\build\Win32\Debug\render-test.exe'
if (!(Test-Path $validator)) { throw 'Build the Fri915 tests with src\tests\build-winsys.cmd' }
& $validator "$out\capture.txt"
if ($LASTEXITCODE) { throw 'Capture validation failed' }
