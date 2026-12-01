@echo off

if exist "%APPDATA%\DDFile-Client\" (
	start explorer "%APPDATA%\DDFile-Client\"
	exit /b
)

echo Start DDFile Client once to create its configuration directory.
pause
