@echo off
chcp 65001 >nul
cd /d "%~dp0"
"%~dp0tools\node\node.exe" "%~dp0usb-control.cjs" reboot recovery
set "taskResult=%errorlevel%"
echo.
pause
exit /b %taskResult%
