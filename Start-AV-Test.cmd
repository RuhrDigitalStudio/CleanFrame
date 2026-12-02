@echo off
setlocal
call "%~dp0Start-CleanFrame.cmd" av %*
exit /b %errorlevel%
