@echo off
setlocal
set "viewer="
for /f "delims=" %%I in ('where blender.exe 2^>nul') do if not defined viewer set "viewer=%%I"
if not defined viewer (
  for /f "delims=" %%D in ('dir /b /ad /o:-d "%ProgramFiles%\Blender Foundation\Blender *" 2^>nul') do (
    if not defined viewer if exist "%ProgramFiles%\Blender Foundation\%%D\blender.exe" set "viewer=%ProgramFiles%\Blender Foundation\%%D\blender.exe"
  )
)
if not defined viewer (
  echo Could not find Blender. Install Blender or add its folder to PATH.
  pause
  exit /b 1
)
"%viewer%" --background --factory-startup --disable-autoexec --python-exit-code 1 --python "%~dp0tools\blender_capture.py" -- %*
if errorlevel 1 (
  echo Could not prepare the capture. See the message above.
  pause
  exit /b 1
)
