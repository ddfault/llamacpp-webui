@echo off
setlocal enabledelayedexpansion
rem ============================================================================
rem  llama-webui standalone - Windows x64 build
rem  Compiles main.cpp into a single self-contained llama-webui.exe that serves
rem  the embedded llama.cpp Web UI and reverse-proxies the API to a llama-server.
rem
rem  Requirements (all detected automatically):
rem    - Visual Studio 2022 Build Tools / Community / Pro with the C++ workload
rem      (cl.exe, rc.exe, and the Windows SDK). Found via vswhere.
rem    - Python 3 on PATH (only to run gen_assets.py).
rem    - curl + tar (built into Windows 10/11) to fetch the UI assets if missing.
rem
rem  Usage:
rem    build.cmd                      fetch UI assets if needed, then build
rem    build.cmd C:\path\to\ui-dist   build against an already-extracted UI dist
rem
rem  Output: build\llama-webui.exe
rem ============================================================================

cd /d "%~dp0"
set "OUT_DIR=%~dp0build"
if not exist "%OUT_DIR%" mkdir "%OUT_DIR%"

rem --- locate Visual Studio (MSVC) via vswhere ------------------------------
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
  echo [error] vswhere.exe not found. Install Visual Studio 2022 with the
  echo         "Desktop development with C++" workload.
  exit /b 1
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS_PATH=%%i"
if not defined VS_PATH (
  echo [error] No Visual Studio 2022 C++ toolset found via vswhere.
  exit /b 1
)
call "%VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1

rem --- UI assets: use arg, or fetch the pinned ggml llama-ui build -----------
set "UI_VERSION=b13810"
set "UI_DIST=%~1"
if not defined UI_DIST set "UI_DIST=%~dp0ui-dist-%UI_VERSION%"
if not exist "%UI_DIST%\index.html" (
  echo [info] UI dist not found at "%UI_DIST%".
  echo [info] Downloading ggml-org/llama.cpp %UI_VERSION% Web UI from the GitHub release...
  set "TARBALL=%TEMP%\llama-%UI_VERSION%-ui.tar.gz"
  "%SystemRoot%\System32\curl.exe" -fL --retry 3 -o "!TARBALL!" "https://github.com/ggml-org/llama.cpp/releases/download/%UI_VERSION%/llama-%UI_VERSION%-ui.tar.gz"
  if errorlevel 1 (
    echo [error] Download failed. You can also extract a dist.tar.gz yourself and
    echo         pass its folder:  build.cmd C:\path\to\dist
    exit /b 1
  )
  if not exist "%UI_DIST%" mkdir "%UI_DIST%"
  rem The release tarball nests everything under a llama-<ver>/ folder; strip that level.
  "%SystemRoot%\System32\tar.exe" -xzf "!TARBALL!" -C "%UI_DIST%" --strip-components=1
  if errorlevel 1 ( echo [error] Failed to extract UI assets & exit /b 1 )
  del /q "!TARBALL!" 2>nul
)
if not exist "%UI_DIST%\index.html" (
  echo [error] "%UI_DIST%" does not contain index.html - not a UI dist folder.
  exit /b 1
)

rem --- generate the embedded-asset table + resource script -------------------
echo [info] Generating asset tables from "%UI_DIST%"...
python "%~dp0gen_assets.py" "%UI_DIST%" || exit /b 1
if not exist "%~dp0assets.rc" ( echo [error] gen_assets.py did not produce assets.rc & exit /b 1 )

rem --- compile ----------------------------------------------------------------
echo [info] Compiling resource script...
rc /nologo /fo "%OUT_DIR%\assets.res" "%~dp0assets.rc" || exit /b 1
echo [info] Compiling llama-webui.exe...
cl /nologo /MT /O2 /EHsc /std:c++17 /W3 ^
   "%~dp0main.cpp" "%OUT_DIR%\assets.res" ^
   /Fe:"%OUT_DIR%\llama-webui.exe" ^
   /link winhttp.lib ws2_32.lib shell32.lib user32.lib || exit /b 1

echo.
echo [ok] Built %OUT_DIR%\llama-webui.exe
echo      Run:  llama-webui.exe --backend 127.0.0.1:8080 --port 7860 --open
endlocal
