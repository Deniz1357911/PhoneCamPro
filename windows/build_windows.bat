@echo off
setlocal enabledelayedexpansion

echo ============================================================
echo   PhoneCamPro - Windows 11 Build (MSVC x64)
echo ============================================================

set "VCVARS="
for %%V in (
    "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
) do (
    if exist %%V (
        set "VCVARS=%%~V"
        goto :found_vs
    )
)

echo [HATA] Visual Studio C++ Build Tools (vcvars64.bat) bulunamadi!
exit /b 1

:found_vs
echo [*] MSVC ortam yukleniyor: "%VCVARS%"
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

set "ROOT=%~dp0.."
set "OUT=%ROOT%\build"
if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OUT%\obj" mkdir "%OUT%\obj"

echo.
echo [1/3] PhoneCamSource.dll derleniyor (Windows 11 Media Foundation System Camera)...
cl /nologo /utf-8 /std:c++20 /O2 /MT /EHsc /W3 /DUNICODE /D_UNICODE /LD ^
    /Fo"%OUT%\obj\\" /Fe"%OUT%\PhoneCamSource.dll" ^
    "%ROOT%\windows\camera_source\dllmain.cpp" ^
    "%ROOT%\windows\camera_source\phonecam_source.cpp" ^
    /link /DEF:"%ROOT%\windows\camera_source\exports.def" ^
    mfplat.lib mfuuid.lib mf.lib ole32.lib advapi32.lib user32.lib
if errorlevel 1 (
    echo [HATA] PhoneCamSource.dll derlemesi basarisiz!
    exit /b 1
)

echo.
echo [2/3] PhoneCamPro.exe derleniyor (PC Alici + DXVA GPU Decoder + D3D11 Onizleme)...
cl /nologo /utf-8 /std:c++20 /O2 /MT /EHsc /W3 /DUNICODE /D_UNICODE ^
    /Fo"%OUT%\obj\\" /Fe"%OUT%\PhoneCamPro.exe" ^
    "%ROOT%\windows\receiver_app\main.cpp" ^
    "%ROOT%\windows\receiver_app\mf_decoder.cpp" ^
    "%ROOT%\windows\receiver_app\camera_host.cpp" ^
    "%ROOT%\windows\receiver_app\d3d11_preview.cpp" ^
    "%ROOT%\windows\receiver_app\network_client.cpp" ^
    /link /SUBSYSTEM:WINDOWS ^
    mfsensorgroup.lib mfplat.lib mfuuid.lib mf.lib wmcodecdspuuid.lib ^
    d3d11.lib dxgi.lib d3dcompiler.lib dwmapi.lib uxtheme.lib comctl32.lib ^
    ws2_32.lib ole32.lib oleaut32.lib advapi32.lib shell32.lib user32.lib gdi32.lib
if errorlevel 1 (
    echo [HATA] PhoneCamPro.exe derlemesi basarisiz!
    exit /b 1
)

echo.
echo [3/3] self_test.exe derleniyor (Otomatik Dogrulama)...
cl /nologo /utf-8 /std:c++20 /O2 /MT /EHsc /W3 /DUNICODE /D_UNICODE ^
    /Fo"%OUT%\obj\\" /Fe"%OUT%\self_test.exe" ^
    "%ROOT%\windows\test\self_test.cpp" ^
    "%ROOT%\windows\receiver_app\mf_decoder.cpp" ^
    /link /SUBSYSTEM:CONSOLE ^
    mfsensorgroup.lib mfplat.lib mfuuid.lib mf.lib wmcodecdspuuid.lib ^
    d3d11.lib dxgi.lib ole32.lib oleaut32.lib advapi32.lib user32.lib
if errorlevel 1 (
    echo [HATA] self_test.exe derlemesi basarisiz!
    exit /b 1
)

echo.
echo ============================================================
echo   BASARILI! Cikti dosyalari: %OUT%
echo     - %OUT%\PhoneCamSource.dll
echo     - %OUT%\PhoneCamPro.exe
echo     - %OUT%\self_test.exe
echo ============================================================
exit /b 0
