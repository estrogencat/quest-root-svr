@echo off
rem registers the quest_brightness folder next to this script with steamvr
setlocal
set "DRIVER=%~dp0quest_brightness"
if not exist "%DRIVER%\driver.vrdrivermanifest" (
    echo Couldn't find the quest_brightness folder. Keep this file next to it and try again.
    pause
    exit /b 1
)
call :find_steamvr || exit /b 1
rem clear out older copies first, so steamvr doesn't load two
"%VRPATHREG%" removedriverswithname quest_brightness >nul
"%VRPATHREG%" adddriver "%DRIVER%"
if not "%errorlevel%"=="0" (
    echo Something went wrong while adding the driver.
    pause
    exit /b 1
)
echo.
echo All done! Restart SteamVR, then open SteamVR Settings and look for Quest Headset Brightness.
echo Don't move or delete this folder, or SteamVR won't be able to find the driver.
pause
exit /b 0

:find_steamvr
for /f "usebackq delims=" %%p in (`powershell -NoProfile -Command "(Get-Content -Raw \"$env:LOCALAPPDATA\openvr\openvrpaths.vrpath\" | ConvertFrom-Json).runtime[0]"`) do set "RUNTIME=%%p"
set "VRPATHREG=%RUNTIME%\bin\win64\vrpathreg.exe"
if not exist "%VRPATHREG%" (
    echo Couldn't find SteamVR. Make sure it's installed and has been started at least once.
    pause
    exit /b 1
)
exit /b 0
