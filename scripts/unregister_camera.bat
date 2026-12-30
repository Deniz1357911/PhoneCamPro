@echo off
setlocal

net session >nul 2>&1
if errorlevel 1 (
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b 0
)

for %%I in ("%~dp0..") do set "ROOT=%%~fI"
if exist "%ROOT%\build\PhoneCamPro.exe" "%ROOT%\build\PhoneCamPro.exe" --unregister-driver
if exist "%ROOT%\PhoneCamPro.exe" "%ROOT%\PhoneCamPro.exe" --unregister-driver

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
