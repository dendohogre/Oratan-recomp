@echo off
setlocal
pushd "%~dp0"
if exist "assets\default.xex" goto localgame
if exist "..\assets\default.xex" goto sharedgame
:localgame
start "" "oratan.exe" --openxr=true %*
goto done
:sharedgame
start "" "oratan.exe" --openxr=true --game_data_root=..\assets %*
:done
popd
