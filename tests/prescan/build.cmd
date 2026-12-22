@echo off
setlocal
if "%~1"=="" exit /b 2
where cl.exe >nul 2>&1
if errorlevel 1 (
  for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do call "%%i\VC\Auxiliary\Build\vcvars64.bat"
)
cl /nologo /std:c++20 /utf-8 /EHsc /O1 /Gy /Gw /MP4 /I"%~f1" "%~dp0probe.cpp" "%~f1\OpticalDrive_TOC.cpp" "%~f1\OpticalDrive_TOCScan.cpp" "%~f1\ScsiDrive.Read.cpp" "%~f1\OpticalDrive_WriteDisc_CueParse.cpp" "%~f1\CueSheetImport.cpp" "%~f1\AudioFileSource.cpp" "%~f1\ScsiDrive.Pregap.cpp" /Fe:probe.exe /link /OPT:REF user32.lib
exit /b %errorlevel%
