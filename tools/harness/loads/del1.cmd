@echo off
rem del1.cmd - wrapper for the DELETE-path load (create N small files, delete them, snapshot
rem FreeCalls / FreeClusters / FreeViaHold around every phase).
rem
rem Why: free2 measured only the write path (81 free calls, all from failed copies being rolled
rem back). Whether a delete returns its clusters in one batched call or one call per cluster is
rem still unknown; del1.ps1 brackets each phase with a counter snapshot so the delta is
rem attributable to exactly one phase.
rem
rem Sizes: 24 x 4 KiB + 8 x 64 KiB. Why not 200 x 4 KiB: one create/delete on this guest costs
rem about 1 s (run del1 spent 150 s and had not finished 200 creates), and the round is killed at
rem -Window, so the file count must fit the boot budget. 24+8 files still separates "per-cluster
rem free" (~180 calls) from "per-file free" (~30 calls) by 6x.
rem
rem Deployed as C:\stfs\wr_load.cmd (companion del1.ps1 -> C:\stfs\del1.ps1), so the existing
rem write_boot call site needs no change.
setlocal EnableExtensions
set "D=C:\stfs"
set "L=%D%\wr_load.log"
>> "%L%" echo DEL1-cmd-start %TIME%
if exist "%D%\del1.ps1" ( >> "%L%" echo DEL1-ps-present ) else ( >> "%L%" echo DEL1-ps-MISSING )
if not exist D:\ ( >> "%L%" echo DEL1-D-absent-now )
C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%D%\del1.ps1" -Log "%L%" -WaitSec 120 -Small 24 -SmallBytes 4096 -Big 8 -BigBytes 65536 -SettleSec 6 -BigBudgetSec 180 -Upload http://10.0.2.2:18080/up
set "RC=%ERRORLEVEL%"
>> "%L%" echo DEL1-cmd-end rc=%RC% %TIME%
exit /b 0
