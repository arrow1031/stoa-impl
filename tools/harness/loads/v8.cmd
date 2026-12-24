@echo off
rem wr_load.cmd v8 - operation matrix probe (2026-12-11 Lead)
rem v7 proved that "dir D:\" hangs. v8 isolates each common op with begin/end so the log shows which ones work.
setlocal EnableExtensions
set "L=C:\stfs\wr_load.log"
>> "%L%" echo V8-start %TIME%
>> "%L%" echo O1-volinfo-begin %TIME%
fsutil fsinfo volumeinfo D: >nul 2>&1
>> "%L%" echo O1-volinfo-end rc=%ERRORLEVEL% %TIME%
>> "%L%" echo O2-diskfree-begin %TIME%
fsutil volume diskfree D: >nul 2>&1
>> "%L%" echo O2-diskfree-end rc=%ERRORLEVEL% %TIME%
>> "%L%" echo O3-volsearch-begin %TIME%
fsutil fsinfo drives > "%L%.drives" 2>&1
>> "%L%" echo O3-volsearch-end rc=%ERRORLEVEL% %TIME%
>> "%L%" echo O4-dir-a-begin %TIME%
dir /a D:\ >nul 2>&1
>> "%L%" echo O4-dir-a-end rc=%ERRORLEVEL% %TIME%
>> "%L%" echo V8-end %TIME%
exit /b 0
