# SPDX-License-Identifier: MIT
# Run in a fresh PowerShell on an interactive desktop (GDI pixel checks).
param([string]$Msys = 'C:\MSYS2')
$ErrorActionPreference = 'Stop'
Set-Location (Join-Path $PSScriptRoot '..\..\..\..\..\..')
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$PSScriptRoot\build.ps1" -Msys $Msys
if ($LASTEXITCODE) { throw 'WDDM probe build failed' }
$env:PYTHONPATH = "$PWD\.build-tools"
$bin = "$Msys\mingw32\bin"
$env:Path = "$(Split-Path (Get-Command python.exe).Source);$bin;$Msys\usr\bin;$env:Path"
$target = 'src/gallium/targets/libgl-gdi/opengl32.dll'
ninja -C build-i915 $target
if ($LASTEXITCODE) { throw 'WGL build failed' }
$out = 'build-i915\wgl-x86'
$offline = 'build-i915\wgl-capture'
New-Item -ItemType Directory -Force $out,$offline | Out-Null
Copy-Item "build-i915/$target" $out
Copy-Item build-i915/src/gallium/targets/wgl/libgallium_wgl.dll $out
Copy-Item build-i915/wddm-x86/fri915-kmt.dll $out
Copy-Item "$PSScriptRoot\WGL.md","$PSScriptRoot\bench.cmd" $out
gcc -Wall -Wextra -Werror -O2 -static "$PSScriptRoot\triangle.c" -o "$out\triangle.exe" -lopengl32 -lgdi32
if ($LASTEXITCODE) { throw 'Triangle build failed' }
gcc -Wall -Wextra -Werror -O2 -static "$PSScriptRoot\frames.c" -o "$out\frames.exe" -lopengl32 -lgdi32
if ($LASTEXITCODE) { throw 'Frame test build failed' }

# Resolve only the known MinGW runtime imports, including their dependencies.
$seen = @{}
function Copy-RuntimeDependencies([string]$file) {
    if ($seen[$file]) { return }
    $seen[$file] = $true
    $imports = & "$bin\objdump.exe" -p $file | Select-String 'DLL Name:'
    if ($LASTEXITCODE) { throw "Failed to inspect $file" }
    foreach ($line in $imports) {
        if ($line -match 'DLL Name:\s+(libgcc_s_dw2-1|libstdc\+\+-6|libwinpthread-1|zlib1|libsystre-0|libtre-5|libintl-8|libiconv-2)\.dll\s*$') {
            $dll = "$($Matches[1]).dll"
            Copy-Item "$bin\$dll" $out
            Copy-RuntimeDependencies "$out\$dll"
        }
    }
}
Copy-RuntimeDependencies "$out\opengl32.dll"
Copy-RuntimeDependencies "$out\libgallium_wgl.dll"
$licenses = "$out\licenses"
New-Item -ItemType Directory -Force $licenses | Out-Null
Copy-Item mesa/docs/license.rst $licenses
New-Item -ItemType Directory -Force "$licenses\mesa" | Out-Null
Copy-Item mesa/licenses/* -Destination "$licenses\mesa" -Recurse -Force
foreach ($package in 'gcc-libs','gettext-runtime','libiconv','libsystre','libtre','libwinpthread','zlib') {
    Copy-Item "$Msys\mingw32\share\licenses\$package" $licenses -Recurse -Force
}
Copy-Item "$out\*.dll" $offline
gcc -Wall -Wextra -Werror -Wno-unused-parameter -O2 -shared "$PSScriptRoot\capture.c" -o "$offline\fri915-kmt.dll"
if ($LASTEXITCODE) { throw 'Capture bridge failed' }
gcc -Wall -Wextra -Werror -O2 -static -DOFFLINE_CAPTURE "$PSScriptRoot\triangle.c" -o "$offline\capture.exe" -lopengl32 -lgdi32
if ($LASTEXITCODE) { throw 'Capture build failed' }
gcc -Wall -Wextra -Werror -O2 -static -DOFFLINE_CAPTURE "$PSScriptRoot\frames.c" -o "$offline\frames.exe" -lopengl32 -lgdi32
if ($LASTEXITCODE) { throw 'Offline frame test build failed' }
gcc -Wall -Wextra -Werror -O2 -static src/tests/softpipe.c -o "$offline\softpipe-check.exe" -lopengl32 -lgdi32
if ($LASTEXITCODE) { throw 'Softpipe probe build failed' }
$env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
$env:GALLIUM_DRIVER = 'softpipe'
& "$offline\softpipe-check.exe"
if ($LASTEXITCODE) { throw 'Softpipe regression' }
& "$offline\capture.exe" | Tee-Object -Variable trace
if ($LASTEXITCODE) { throw 'WGL offline test failed' }
$trace | Set-Content "$offline\wgl.txt" -Encoding ascii
& src\kmd\build\Win32\Debug\render-test.exe "$offline\wgl.txt"
if ($LASTEXITCODE) { throw 'KMD validation failed' }
$words = '^[0-9a-f]{8}( [0-9a-f]{8})*$'
$reference = Get-Content build-i915/wddm-x86/capture.txt
# Both streams must reach the validator untouched. After the six fill words,
# LIS4 is triangle word 18. Only the native line width should differ.
$glWords = (($trace -match $words) -join ' ') -split ' '
$pipeWords = (($reference -match $words) -join ' ') -split ' '
if ($glWords.Count -ne 71 -or $pipeWords.Count -ne 71) { throw 'Unexpected capture size' }
for ($i = 0; $i -lt $glWords.Count; $i++) {
    if ($i -eq (6 + 18)) {
        if ($glWords[$i] -ne '00902440' -or $pipeWords[$i] -ne '00882440') {
            throw 'Expected native GL and Gallium line widths'
        }
    } elseif ($glWords[$i] -ne $pipeWords[$i]) {
        throw "GL and Gallium mismatch at word $i"
    }
}
Write-Host 'PASS native GL and Gallium widths, all other words identical'
foreach ($mode in 'small','odd','large','quad','spin') {
    $file = "$offline\$mode.txt"
    & "$offline\frames.exe" $mode | Set-Content $file -Encoding ascii
    if ($LASTEXITCODE) { throw "Offline $mode failed" }
    $capture = Get-Content $file
    $draws = @($capture -match '^capture .*usage=1$')
    $count = if ($mode -eq 'spin') { 4 } else { 1 }
    $length = if ($mode -eq 'quad') { 78 } else { 65 }
    if ($draws.Count -ne $count -or ($draws -notmatch "words=$length reloc=37 ")) {
        throw "Wrong draw count or size in $mode"
    }
    if ($mode -eq 'spin' -and (@($draws | Select-Object -Unique).Count -ne 2 -or
        $draws[0] -ne $draws[2] -or $draws[1] -ne $draws[3])) { throw 'Expected alternating targets' }
    & src\kmd\build\Win32\Debug\render-test.exe $file
    if ($LASTEXITCODE) { throw "KMD rejected $mode" }
    Write-Host "PASS $mode"
}
foreach ($size in 'small','large') {
    $argsForSize = @('bench')
    if ($size -eq 'small') { $argsForSize += 'small' }
    $file = "$offline\bench-$size.txt"
    & "$offline\frames.exe" @argsForSize | Set-Content $file -Encoding ascii
    if ($LASTEXITCODE) { throw "Offline benchmark failed at $size" }
    $counts = @(Get-Content $file | Select-String 'frames=4 submissions=')
    if ($counts.Count -ne 4 -or $counts[0] -notmatch 'submissions=8 presents=4' -or
        $counts[1] -notmatch 'submissions=8 presents=0' -or
        $counts[2] -notmatch 'submissions=8 presents=0' -or
        $counts[3] -notmatch 'submissions=0 presents=4') { throw "Unexpected $size pass counts" }
    & src\kmd\build\Win32\Debug\render-test.exe $file
    if ($LASTEXITCODE) { throw "KMD rejected $size benchmark" }
    Write-Host "PASS benchmark $size"
}
Copy-Item "$offline\wgl.txt" $out
Compress-Archive "$out\*" -DestinationPath build-i915\Fri915-3.3c-perf-SX280.zip -Force
