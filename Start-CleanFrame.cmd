@echo off
setlocal
py -3.13 "%~dp0tools\windows.py" %*
set "cf_exit=%errorlevel%"
if not "%cf_exit%"=="0" pause
exit /b %cf_exit%
