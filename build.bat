@echo off
setlocal
cd /d "%~dp0"
where cl >nul 2>nul || (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat" >nul
)
where cl >nul 2>nul || (echo Visual Studio C++ not found. & exit /b 1)
if not exist build mkdir build
rc /nologo /fo build\hexdesk.res hexdesk.rc || exit /b 1
cl /nologo /std:c++17 /O2 /EHsc /W3 /utf-8 /MT /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN ^
   /Fo:build\ /Fe:build\hexdesk.exe src\*.cpp build\hexdesk.res ^
   /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup ws2_32.lib d3d11.lib dxgi.lib user32.lib gdi32.lib shell32.lib ole32.lib bcrypt.lib comctl32.lib gdiplus.lib dwmapi.lib shlwapi.lib crypt32.lib advapi32.lib
if errorlevel 1 exit /b 1
echo.
echo OK : build\hexdesk.exe
