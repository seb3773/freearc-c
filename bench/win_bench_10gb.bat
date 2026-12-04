@echo off
setlocal
REM Launches win_bench_10gb.ps1 with Administrator elevation for High process priority
REM and clean Windows timing. Any CLI flags passed to this .bat are forwarded.

net session >nul 2>&1
if %errorlevel% neq 0 (
    echo [INFO] Requesting Administrator elevation for clean High-priority benchmarking...
    if "%~1"=="" (
        powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    ) else (
        powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -ArgumentList '%*' -Verb RunAs"
    )
    exit /b %errorlevel%
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0win_bench_10gb.ps1" %*
set "RC=%errorlevel%"
echo.
echo Finished with exit code %RC%.
pause
exit /b %RC%
