@echo off
rem removes the quest_brightness driver from steamvr
setlocal
call :find_steamvr || exit /b 1
"%VRPATHREG%" removedriverswithname quest_brightness
if not "%errorlevel%"=="0" (
    echo Something went wrong while removing the driver.
    pause
    exit /b 1
)
echo.
echo Removed! Restart SteamVR to finish. You can delete this folder now.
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
