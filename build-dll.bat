@echo off
setlocal enabledelayedexpansion

set "ROOT_DIR=%~dp0"
set "LIB_DIR=%ROOT_DIR%lib"
set "OUT_DIR=%LIB_DIR%\build"
set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Release"

if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"

:: cl.exe が未ロードなら vswhere で VsDevCmd.bat を探して x64 環境を初期化
where cl.exe >nul 2>&1
if errorlevel 1 (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    set "VSDEVCMD="
    if exist "!VSWHERE!" (
        for /f "usebackq delims=" %%I in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            if exist "%%I\Common7\Tools\VsDevCmd.bat" (
                set "VSDEVCMD=%%I\Common7\Tools\VsDevCmd.bat"
            )
        )
    )
    if not defined VSDEVCMD (
        echo [ERROR] VsDevCmd.bat が見つかりません。Developer Command Prompt から実行してください。
        exit /b 1
    )
    call "!VSDEVCMD!" -arch=x64 -host_arch=x64 >nul
    if errorlevel 1 (
        echo [ERROR] MSVC x64 環境の初期化に失敗しました。
        exit /b 1
    )
)

set "COMMON_FLAGS=/nologo /std:c++20 /EHsc /W3 /MD /DCAPTUREBRIDGE_EXPORTS /I\"%LIB_DIR%\""
if /i "%CONFIG%"=="Debug" (
    set "OPT_FLAGS=/Od /Zi /DDEBUG"
) else (
    set "OPT_FLAGS=/O2 /DNDEBUG"
)

echo [DLL] Compiling (%CONFIG%, x64)...
cl.exe %COMMON_FLAGS% %OPT_FLAGS% "%LIB_DIR%\CaptureBridge.cpp" ^
    /Fo"%OUT_DIR%\\" ^
    /Fd"%OUT_DIR%\CaptureBridge.pdb" ^
    /link /DLL strmiids.lib ^
    /OUT:"%OUT_DIR%\CaptureBridge.dll" ^
    /IMPLIB:"%OUT_DIR%\CaptureBridge.lib" ^
    /PDB:"%OUT_DIR%\CaptureBridge.pdb"

if errorlevel 1 (
    echo [ERROR] CaptureBridge.dll のコンパイルに失敗しました。
    exit /b 1
)

echo [DLL] Success: "%OUT_DIR%\CaptureBridge.dll"
endlocal