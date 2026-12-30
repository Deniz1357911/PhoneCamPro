@echo off
setlocal

echo ============================================================
echo   PhoneCamPro - Android APK Derleme Yardimcisi
echo ============================================================

set "ROOT=%~dp0.."
set "ANDROID_DIR=%ROOT%\android"

:: JDK 17 otomatik bul
if not defined JAVA_HOME (
    if exist "C:\Program Files\Java\jdk-17" set "JAVA_HOME=C:\Program Files\Java\jdk-17"
)
set "GRADLE_OPTS=-Djavax.net.ssl.trustStoreType=Windows-ROOT"

:: Gradle otomatik bul
set "GRADLE_BIN="
for /f "delims=" %%G in ('dir /b /s "%USERPROFILE%\.gradle\wrapper\dists\gradle-8.10.2*\gradle.bat" 2^>nul') do set "GRADLE_BIN=%%G"
if "%GRADLE_BIN%"=="" if exist "D:\gradle-8.10.2-bin\gradle-8.10.2\bin\gradle.bat" set "GRADLE_BIN=D:\gradle-8.10.2-bin\gradle-8.10.2\bin\gradle.bat"
if "%GRADLE_BIN%"=="" (
    where gradle >nul 2>&1
    if not errorlevel 1 set "GRADLE_BIN=gradle"
)

if not defined ANDROID_HOME (
    if exist "%LOCALAPPDATA%\Android\Sdk" set "ANDROID_HOME=%LOCALAPPDATA%\Android\Sdk"
)

if not defined ANDROID_HOME (
    echo [BILGI] ANDROID_HOME bulunamadi!
    echo Android APK derlemek icin Android Studio veya Android Command-Line Tools (SDK API 34) gerekir.
    echo Alternatif: android\ klasorunu dogrudan Android Studio icinde acip "Build APK" yapabilirsiniz.
    pause
    exit /b 1
)

if "%GRADLE_BIN%"=="" (
    echo [BILGI] gradle komutu bulunamadi. android\ klasorunu Android Studio ile acip derleyebilirsiniz.
    pause
    exit /b 1
)

pushd "%ANDROID_DIR%"
call "%GRADLE_BIN%" assembleDebug
if errorlevel 1 (
    popd
    echo [HATA] Android APK derlemesi basarisiz!
    pause
    exit /b 1
)
popd

set "APK=%ANDROID_DIR%\app\build\outputs\apk\debug\app-debug.apk"
echo.
echo [BASARILI] APK olusturuldu: "%APK%"

where adb >nul 2>&1
if not errorlevel 1 (
    echo [*] Bagli Android cihaza yukleniyor (adb install -r)...
    adb install -r "%APK%"
)
pause
exit /b 0
