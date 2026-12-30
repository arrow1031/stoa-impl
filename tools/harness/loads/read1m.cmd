@echo off
rem read1m.cmd - wrapper for the 1 MiB read-back load (criterion 2: batch read path).
rem
rem Why: wr_load v17 only writes 4/8/32 MiB and its 8 MiB read-back already fails rc=1,
rem so the driver read path is never driven by a large sequential user read (BatchRdN=0).
rem This load writes a verifiable 1 MiB file to the StFS volume, reads it back in full,
rem compares sha256 and logs bytes + ms + MB/s to C:\stfs\wr_load.log (uploaded by write_boot).
rem
rem Deployed as C:\stfs\wr_load.cmd so the existing write_boot call site needs no change.
setlocal EnableExtensions
set "D=C:\stfs"
set "L=%D%\wr_load.log"
>> "%L%" echo READ1M-cmd-start %TIME%
if exist "%D%\read1m.ps1" ( >> "%L%" echo READ1M-ps-present ) else ( >> "%L%" echo READ1M-ps-MISSING )
if not exist D:\ ( >> "%L%" echo READ1M-D-absent-now )
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%D%\read1m.ps1" -Bytes 1048576 -Target D:\read1m.bin -Log "%L%" -WaitSec 90 -Passes 2 -Cold 1 -Upload http://10.0.2.2:18080/up
set "RC=%ERRORLEVEL%"
>> "%L%" echo READ1M-cmd-end rc=%RC% %TIME%
exit /b 0
