@echo off
setlocal

for %%I in ("%~dp0..") do set "ROOT=%%~fI"
if not exist "%ROOT%\client\turbo-agent.exe" (
    echo [ERROR] turbo-agent.exe not found: "%ROOT%\client\turbo-agent.exe"
    exit /b 1
)

if /i "%~1"=="update" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0update.ps1" -TargetDir "%~dp0." -WaitPid 0
    exit /b %errorlevel%
)
if /i "%~1"=="--help" goto direct_help
if /i "%~1"=="-h" goto direct_help

rem start-agent.bat reads TURBO_AGENT_CWD after any Windows Terminal relaunch.
set "TURBO_AGENT_CWD=%CD%"
call "%ROOT%\start-agent.bat" %*
exit /b %errorlevel%

:direct_help
"%ROOT%\client\turbo-agent.exe" %*
exit /b %errorlevel%
