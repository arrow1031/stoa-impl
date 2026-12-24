@echo off
rem del2.cmd - wrapper for the DELETE-verification load.
rem
rem Deployed as C:\stfs\wr_load.cmd (companion del2.ps1 -> C:\stfs\del2.ps1), so the existing
rem write_boot call site needs no change.
rem
rem What del2 proves that del1 did not:
rem   del1 only showed the allocator counters do not move when files are deleted. del2 asks
rem   the filesystem instead: is the deleted file really gone (unreadable, not listed), did the
rem   files that were NOT deleted survive byte for byte, and did free space go up?
rem
rem A = 8 x 4 KiB, B = 4 x 64 KiB. Delete A only, keep B as the untouched control group.
setlocal EnableExtensions
set "D=C:\stfs"
set "L=%D%\wr_load.log"
>> "%L%" echo DEL2-cmd-start %TIME%
if exist "%D%\del2.ps1" ( >> "%L%" echo DEL2-ps-present ) else ( >> "%L%" echo DEL2-ps-MISSING )
if not exist D:\ ( >> "%L%" echo DEL2-D-absent-now )
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%D%\del2.ps1" -Log "%L%" -WaitSec 120 -Small 8 -SmallBytes 4096 -Big 4 -BigBytes 65536 -SettleSec 7 -Upload http://10.0.2.2:18080/up
set "RC=%ERRORLEVEL%"
>> "%L%" echo DEL2-cmd-end rc=%RC% %TIME%
exit /b 0
