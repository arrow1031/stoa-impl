@echo off
rem wr_load.cmd v17 - build885: 4/8/32 MB copy matrix + space before/after + readback
setlocal EnableExtensions
set "L=C:\stfs\wr_load.log"
>> "%L%" echo V17-start %TIME%

for /l %%I in (1,1,60) do ( if exist D:\ goto :ready & ping -n 3 127.0.0.1 >nul )
>> "%L%" echo W0-TIMEOUT %TIME%
goto :done
:ready
>> "%L%" echo W0-ready %TIME%
>> "%L%" echo SPACE-before %TIME%
dir /a D:\ >> "%L%" 2>&1

>> "%L%" echo SRC-begin %TIME%
fsutil file createnew C:\stfs\s4m.bin 4194304 >> "%L%" 2>&1
fsutil file createnew C:\stfs\s8m.bin 8388608 >> "%L%" 2>&1
fsutil file createnew C:\stfs\s32m.bin 33554432 >> "%L%" 2>&1
>> "%L%" echo SRC-end rc=%ERRORLEVEL% %TIME%

for %%N in (4m 8m 32m) do (
  >> "%L%" echo T-%%N-begin %TIME%
  copy /y C:\stfs\s%%N.bin D:\t%%N.bin >> "%L%" 2>&1
  >> "%L%" echo T-%%N-end rc=%ERRORLEVEL% %TIME%
  >> "%L%" echo SPACE-after-%%N %TIME%
  dir /a D:\t%%N.bin >> "%L%" 2>&1
)

>> "%L%" echo SPACE-final %TIME%
dir /a D:\ >> "%L%" 2>&1

>> "%L%" echo R-readback-begin %TIME%
copy /y D:\t8m.bin C:\stfs\back8m.bin >> "%L%" 2>&1
>> "%L%" echo R-readback-end rc=%ERRORLEVEL% %TIME%
:done
>> "%L%" echo V17-end %TIME%
exit /b 0
