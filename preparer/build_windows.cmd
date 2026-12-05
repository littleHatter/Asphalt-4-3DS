@echo off
setlocal
if "%~1"=="" goto usage
if not exist "%~f1" goto usage
if /I not "%~nx1"=="ffmpeg.exe" goto usage
set "FFMPEG_EXE=%~f1"
pushd "%~dp0" || exit /b 1
py -3 -m venv .venv || goto failed
".venv\Scripts\python.exe" -m pip install "numpy==2.3.5" "Pillow==13.0.0" "pyinstaller>=6,<7" || goto failed
".venv\Scripts\python.exe" -m PyInstaller --noconfirm --clean --onefile --windowed --name Asphalt4_Prepare --add-data "manifest.json:." --add-data "Asphalt4.3dsx:." --add-data "race-ui:race-ui" --add-binary "%FFMPEG_EXE%:." asphalt4_gui.py || goto failed
echo Built dist\Asphalt4_Prepare.exe
popd
exit /b 0

:failed
popd
exit /b 1

:usage
echo Usage: build_windows.cmd "C:\path\to\ffmpeg.exe"
exit /b 1
