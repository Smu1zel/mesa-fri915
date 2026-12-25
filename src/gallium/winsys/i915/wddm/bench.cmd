@echo off
rem SPDX-License-Identifier: MIT
setlocal
pushd "%~dp0" || exit /b 1
set "log=timings-%RANDOM%-%RANDOM%.txt"
echo Keep the window visible for about 50 seconds. Results go to %log%.
echo Fri915 performance diagnostics > "%log%"
for %%M in ("spin" "bench small" "bench") do (
    echo Running frames %%~M
    frames.exe %%~M >> "%log%" 2>&1
    if errorlevel 1 (
        type "%log%"
        popd
        exit /b 1
    )
)
type "%log%"
echo Saved %log%
popd
