@echo off
rem StFS driver e2e guest bootstrap (repo: verify/driver_e2e_boot.cmd).
rem Served by the harness at /drv-e2e/boot_e2e.cmd and baked to C:\stfs\boot_e2e.cmd.
rem Called by the local GPO startup script ar-boot.cmd (STFS_SRC=gp) and by the baked
rem scheduled tasks stfs_e2e_boot (onstart, STFS_SRC=task) / stfs_e2e_tick.
rem Discipline: the host server is often absent => never fail, exit quietly.
rem Every fire re-fetches (idempotent). The fetch retry loop doubles as the network wait,
rem so no ICMP/ping precondition is needed; each instance downloads to a unique temp name
rem so concurrent fires can never delete each other's script.
setlocal
set "D=C:\stfs"
if not exist "%D%" mkdir "%D%" >nul 2>nul
if "%STFS_SRC%"=="" set "STFS_SRC=task"
>> "%D%\boot.log" echo %DATE% %TIME% boot fire src=%STFS_SRC%
set "S=%D%\agent_%RANDOM%%RANDOM%.ps1"
rem ★2026-12-01（VMware 迁移步骤 1）：宿主基址候选。前两轮试 QEMU 用户网络的 10.0.2.2，
rem 之后切到 VMware NAT(vmnet8) 的宿主 192.168.29.1。两条链路都只靠 curl 探，不需要 ping；
rem 60 次重试（约 5 s 一次）里前 2 次给 QEMU、其余给 VMware ⇒ 两种底座共用同一个 boot.cmd。
set "BASE=http://10.0.2.2:18080"
set "M=0"
:try
set /a M+=1
if %M% GEQ 3 set "BASE=http://192.168.29.1:18080"
"%SystemRoot%\System32\curl.exe" -s -m 10 -o "%S%" "%BASE%/drv-e2e/drv_e2e_agent.ps1"
if errorlevel 1 goto retry
if not exist "%S%" goto retry
for %%A in ("%S%") do if %%~zA LSS 5000 goto retry
>> "%D%\boot.log" echo %DATE% %TIME% fetched m=%M% src=%STFS_SRC%
"%SystemRoot%\System32\curl.exe" -s -m 20 --data-binary "@%D%\boot.log" "%BASE%/report/fired" >nul 2>nul
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%S%"
>> "%D%\boot.log" echo %DATE% %TIME% agent rc=%errorlevel% src=%STFS_SRC%
del "%S%" >nul 2>nul
exit /b 0
:retry
>> "%D%\boot.log" echo %DATE% %TIME% fetch fail m=%M% src=%STFS_SRC%
if %M% GEQ 60 goto giveup
ping -n 6 127.0.0.1 >nul
goto try
:giveup
>> "%D%\boot.log" echo %DATE% %TIME% giveup src=%STFS_SRC%
exit /b 0
