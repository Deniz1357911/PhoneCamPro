@echo off
setlocal

net session >nul 2>&1
if errorlevel 1 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b 0
)

set "INSTALL_DIR=%ProgramFiles%\PhoneCamPro"
set "DST_DLL=%INSTALL_DIR%\PhoneCamSource.dll"

if exist "%DST_DLL%" (
    regsvr32 /u /s "%DST_DLL%"
    del /f /q "%DST_DLL%" >nul 2>&1
)
rmdir /s /q "%INSTALL_DIR%" >nul 2>&1
rmdir /s /q "C:\ProgramData\PhoneCamPro" >nul 2>&1

echo PhoneCamPro sistem kamerasi kaydi temizlendi.
pause
exit /b 0
