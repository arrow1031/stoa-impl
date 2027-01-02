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
rem 2026-12-10 (#9): host base candidates are INJECTED by the host at serve time from
rem e2e_bind.guest_bases() (10.0.2.2 first, then every host NIC IPv4 in rank order). The lines
rem between STFS-BASE-BEGIN / STFS-BASE-END are replaced wholesale; the two candidates left in
rem this template are only the legacy fallback for a raw copy. The retry loop rotates through
rem the candidates round-robin, so 60 retries at ~5 s probe every candidate in turn. No ping.
rem STFS-BASE-BEGIN
set "M=0"
set "NB=2"
set "BI=0"
set "BASE_ALL=http://10.0.2.2:18080,http://192.168.29.1:18080"
>> "%D%\boot.log" echo %DATE% %TIME% bases n=%NB% %BASE_ALL%
:try
set /a M+=1
set /a BI+=1
if %BI% GTR %NB% set "BI=1"
if %BI%==1 set "BASE=http://10.0.2.2:18080"
if %BI%==2 set "BASE=http://192.168.29.1:18080"
rem STFS-BASE-END
rem 2026-12-09: both curl calls carry -w to write the HTTP status code into boot.log.
rem Why: we once saw "fetched OK but the host never got /report/fired" -- without a status
rem code you cannot tell "never sent" from "sent and rejected" from "server dropped it".
rem With the code in the log it is a one-look call.
"%SystemRoot%\System32\curl.exe" -s -m 10 -o "%S%" -w "get_code=%%{http_code} m=%M% base=%BASE%" "%BASE%/drv-e2e/drv_e2e_agent.ps1" >> "%D%\boot.log" 2>&1
set "GRC=%errorlevel%"
>> "%D%\boot.log" echo %DATE% %TIME% get_rc=%GRC% src=%STFS_SRC%
if %GRC% NEQ 0 goto retry
if not exist "%S%" goto retry
for %%A in ("%S%") do if %%~zA LSS 5000 goto retry
>> "%D%\boot.log" echo %DATE% %TIME% fetched m=%M% src=%STFS_SRC%
rem curl_rc is logged separately: when the @file is missing, curl fails BEFORE sending anything
rem (rc=26) and the server sees nothing; http_code never appears and the line can be empty.
rem Only rc can separate that from "not sent / rejected / server-side lost".
"%SystemRoot%\System32\curl.exe" -s -m 20 --data-binary "@%D%\boot.log" -w "post_code=%%{http_code} m=%M% base=%BASE%" "%BASE%/report/fired" >> "%D%\boot.log" 2>&1
set "PRC=%errorlevel%"
>> "%D%\boot.log" echo %DATE% %TIME% post_rc=%PRC% src=%STFS_SRC%
>> "%D%\boot.log" echo %DATE% %TIME% agent start src=%STFS_SRC%
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%S%"
>> "%D%\boot.log" echo %DATE% %TIME% agent rc=%errorlevel% src=%STFS_SRC%
del "%S%" >nul 2>nul
exit /b 0
:retry
>> "%D%\boot.log" echo %DATE% %TIME% fetch fail m=%M% base=%BASE% src=%STFS_SRC%
if %M% GEQ 60 goto giveup
ping -n 6 127.0.0.1 >nul
goto try
:giveup
>> "%D%\boot.log" echo %DATE% %TIME% giveup m=%M% tried=%NB% candidates=%BASE_ALL% src=%STFS_SRC%
exit /b 0
