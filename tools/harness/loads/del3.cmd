@echo off
rem del3.cmd - registry-free DELETE verification (A 8x4 KiB deleted, B 4x64 KiB kept).
rem Deployed as C:\stfs\wr_load.cmd; companion del3.ps1 -> C:\stfs\del3.ps1.
setlocal EnableExtensions
set "D=C:\stfs"
set "L=%D%\wr_load.log"
>> "%L%" echo DEL3-cmd-start %TIME%
if exist "%D%\del3.ps1" ( >> "%L%" echo DEL3-ps-present ) else ( >> "%L%" echo DEL3-ps-MISSING )
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%D%\del3.ps1" -Log "%L%" -WaitSec 60 -Small 8 -SmallBytes 4096 -Big 4 -BigBytes 65536 -Upload http://10.0.2.2:18080/up
set "RC=%ERRORLEVEL%"
>> "%L%" echo DEL3-cmd-end rc=%RC% %TIME%
exit /b 0
