@echo off
setlocal

echo ============================================================
echo   PhoneCamPro - Windows 11 Sistem Kamerasi Kaydi
echo ============================================================

:: Yönetici haklarını kontrol et
net session >nul 2>&1
if errorlevel 1 (
    echo [*] Yonetici izni isteniyor (UAC)...
    powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
    exit /b 0
)

for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "SRC_DLL=%ROOT%\build\PhoneCamSource.dll"
if not exist "%SRC_DLL%" set "SRC_DLL=%ROOT%\PhoneCamSource.dll"
set "INSTALL_DIR=%ProgramFiles%\PhoneCamPro"
set "DST_DLL=%INSTALL_DIR%\PhoneCamSource.dll"
set "SHM_DIR=C:\ProgramData\PhoneCamPro"

if not exist "%SRC_DLL%" (
    echo [HATA] "%SRC_DLL%" bulunamadi! Once windows\build_windows.bat calistirin.
    pause
    exit /b 1
)

echo [1/4] Kurulum dizini hazirlaniyor: "%INSTALL_DIR%"
if not exist "%INSTALL_DIR%" mkdir "%INSTALL_DIR%"

:: Eski kaydi kaldirip yeni DLL kopyala
if exist "%DST_DLL%" (
    regsvr32 /u /s "%DST_DLL%" >nul 2>&1
)
copy /y "%SRC_DLL%" "%DST_DLL%" >nul
if errorlevel 1 (
    echo [HATA] DLL kopyalanamadi. Kamera baska bir uygulama tarafindan kullaniliyorsa kapatip tekrar deneyin.
    pause
    exit /b 1
)

echo [2/4] Windows FrameServer (LocalService + AppContainer + Users) okuma izinleri veriliyor...
icacls "%INSTALL_DIR%" /grant "*S-1-5-19:(OI)(CI)RX" /grant "*S-1-15-2-1:(OI)(CI)RX" /grant "*S-1-5-32-545:(OI)(CI)RX" /T /Q >nul

echo [3/4] Paylasilan bellek dizini hazirlaniyor: "%SHM_DIR%"
if not exist "%SHM_DIR%" mkdir "%SHM_DIR%"
icacls "%SHM_DIR%" /grant "*S-1-5-32-545:(OI)(CI)M" /grant "*S-1-5-19:(OI)(CI)RX" /grant "*S-1-15-2-1:(OI)(CI)RX" /T /Q >nul

echo [4/4] COM Kamera Kaynagi kaydediliyor (regsvr32)...
regsvr32 /s "%DST_DLL%"
if errorlevel 1 (
    echo [HATA] regsvr32 basarisiz oldu!
    pause
    exit /b 1
)

echo.
echo ============================================================
echo   TAMAMLANDI! PhoneCamSource.dll basariyla kaydedildi.
echo   Artik build\PhoneCamPro.exe uygulamasini normal kullanici
echo   olarak acip "Kamerayi Baslat" butonuna basabilirsiniz.
echo ============================================================
pause
exit /b 0
