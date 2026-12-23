@echo off
rem B6 guest end-to-end: ONE-SHOT bake (ships with the repo: verify/driver_e2e_bake.cmd)
rem Usage (inside the guest, in an admin/SYSTEM cmd):
rem   curl -s -o C:\b.cmd http://10.0.2.2:18080/drv-e2e/bake.cmd
rem   C:\b.cmd
rem After that two scheduled tasks (stfs_e2e_boot onstart / stfs_e2e_tick every 3 min) keep
rem   fetching and running verify/driver_e2e_agent.ps1 (idempotent: same job never re-runs).
rem Why bake is mandatory: Windows has no host-injectable autostart channel here (no WinRM,
rem   no guest agent), and the mount trigger (IRP_MN_MOUNT_VOLUME) only fires when the medium
rem   reaches the driver, so a resident task inside the guest has to drive it.
rem   Without this bake the report never arrives and verify/driver_e2e.py goes red.
rem
rem 2026-12-09 (the image carried a dead service StfsBake): an older bake registered a service
rem   in the SYSTEM hive:
rem     HKLM\SYSTEM\ControlSet001\Services\StfsBake
rem     Type=0x10(OWN_PROCESS) / ImagePath="cmd.exe" /c "C:\stfs\boot_e2e.cmd" / Start=0x2
rem   cmd.exe is not a service host, so it never reports to SCM: every boot SCM waits 45 s
rem   (event 7009) and the boot chain gains nothing (its two legs are the scheduled tasks
rem   plus the local-GPO ar-boot.cmd).
rem   So this script: (1) delete that leftover; (2) after creating the tasks, self-check
rem   "no StfsBake + both tasks present with the right command"; if not satisfied it sets
rem   BAKE_GATE=FAIL and exit /b 1 (never silently bake another image with a dead service).
rem   Offline twin of the same criteria: verify/bake_chain_check.ps1.
setlocal
set "D=C:\stfs"
if not exist "%D%" mkdir "%D%"
set "LOG=%D%\bake.log"
echo === bake %DATE% %TIME% === > "%LOG%"
for /l %%i in (1,1,30) do (
  "%SystemRoot%\System32\curl.exe" -s -m 60 -o "%D%\boot_e2e.cmd" "http://10.0.2.2:18080/drv-e2e/boot_e2e.cmd" >> "%LOG%" 2>&1
  if exist "%D%\boot_e2e.cmd" goto gotit
  echo retry boot_e2e.cmd %%i >> "%LOG%"
  ping -n 11 127.0.0.1 > nul
)
:gotit
dir "%D%\boot_e2e.cmd" >> "%LOG%" 2>&1
rem ---- (1) delete the dead service left by an older bake (not fatal if it fails; selfcheck red) ----
sc query StfsBake >nul 2>&1
if errorlevel 1 goto svc_absent
>> "%LOG%" echo [bake] stale service StfsBake found, stopping and deleting
sc stop StfsBake >> "%LOG%" 2>&1
sc delete StfsBake >> "%LOG%" 2>&1
rem Fallback: with the service handle still open, sc delete only marks delete-pending; delete the key
reg delete "HKLM\SYSTEM\CurrentControlSet\Services\StfsBake" /f >> "%LOG%" 2>&1
goto svc_done
:svc_absent
>> "%LOG%" echo [bake] no stale service StfsBake
:svc_done
rem ---- (1b) delete the stale 2026-10-16 diagnostic task stfsd4 ----
rem   It had a BootTrigger that ran powershell -File C:\stfs\d4.ps1, and d4.ps1 on every boot does
rem     copy /y C:\stfs\stfs.sys C:\Windows\System32\drivers\stfs.sys   (puts the OLD driver back)
rem     diskpart attach C:\stfs\medium.vhd                            (own medium, fights slot 0)
rem   So delete it if present; not fatal if it fails, but the self-check goes red.
schtasks /query /tn stfsd4 >nul 2>&1
if errorlevel 1 goto d4_absent
>> "%LOG%" echo [bake] stale task stfsd4 found, deleting
schtasks /delete /tn stfsd4 /f >> "%LOG%" 2>&1
goto d4_done
:d4_absent
>> "%LOG%" echo [bake] no stale task stfsd4
:d4_done
schtasks /delete /tn stfs_e2e_boot /f >> "%LOG%" 2>&1
schtasks /delete /tn stfs_e2e_tick /f >> "%LOG%" 2>&1
schtasks /create /tn stfs_e2e_boot /tr "%D%\boot_e2e.cmd" /sc onstart /ru SYSTEM /rl HIGHEST /f >> "%LOG%" 2>&1
schtasks /create /tn stfs_e2e_tick /tr "%D%\boot_e2e.cmd" /sc minute /mo 3 /ru SYSTEM /rl HIGHEST /f >> "%LOG%" 2>&1
rem ---- (2) post-bake self-check: if not satisfied then red (same criteria as bake_chain_check.ps1) ----
set "GATE=PASS"
sc query StfsBake >nul 2>&1
if errorlevel 1 goto gate_svc_ok
set "GATE=FAIL"
>> "%LOG%" echo BAKE_CHAIN_SVC=STILL_PRESENT
goto gate_svc_done
:gate_svc_ok
>> "%LOG%" echo BAKE_CHAIN_SVC=ABSENT
:gate_svc_done
schtasks /query /tn stfs_e2e_boot >nul 2>&1
if errorlevel 1 goto gate_boot_bad
schtasks /query /tn stfs_e2e_boot /fo list /v | findstr /i /c:"boot_e2e.cmd" >nul 2>&1
if errorlevel 1 goto gate_boot_bad
>> "%LOG%" echo BAKE_CHAIN_TASK_BOOT=PRESENT
goto gate_tick
:gate_boot_bad
set "GATE=FAIL"
>> "%LOG%" echo BAKE_CHAIN_TASK_BOOT=MISSING_OR_WRONG_CMD
:gate_tick
schtasks /query /tn stfs_e2e_tick >nul 2>&1
if errorlevel 1 goto gate_tick_bad
schtasks /query /tn stfs_e2e_tick /fo list /v | findstr /i /c:"boot_e2e.cmd" >nul 2>&1
if errorlevel 1 goto gate_tick_bad
>> "%LOG%" echo BAKE_CHAIN_TASK_TICK=PRESENT
goto gate_d4
:gate_tick_bad
set "GATE=FAIL"
>> "%LOG%" echo BAKE_CHAIN_TASK_TICK=MISSING_OR_WRONG_CMD
:gate_d4
schtasks /query /tn stfsd4 >nul 2>&1
if errorlevel 1 goto gate_d4_ok
set "GATE=FAIL"
>> "%LOG%" echo BAKE_CHAIN_TASK_D4=STILL_PRESENT
goto gate_d4_done
:gate_d4_ok
>> "%LOG%" echo BAKE_CHAIN_TASK_D4=ABSENT
:gate_d4_done
:gate_done
>> "%LOG%" echo BAKE_GATE=%GATE%
rem ---- (3) driver version reconcile: the image's drivers\stfs.sys must BE this round's build ----
rem   Expected value comes from env STFS_EXPECT_SYS_SHA (passed by the host when baking the
rem   driver) or the first line of C:\stfs\expect-sys.sha.
rem   Neither present means BAKE_DRV_VERDICT=UNKNOWN (neither green nor red: saying "not
rem   reconciled" beats pretending it was).
powershell -NoProfile -NonInteractive -Command "(Get-FileHash '%SystemRoot%\System32\drivers\stfs.sys' -Algorithm SHA256).Hash.ToLower()" > "%D%\drvsha.txt" 2>nul
set "DRVSHA="
set /p DRVSHA=<"%D%\drvsha.txt"
set "EXPECT=%STFS_EXPECT_SYS_SHA%"
if not "%EXPECT%"=="" goto drv_expect_ready
if not exist "%D%\expect-sys.sha" goto drv_unknown
set /p EXPECT=<"%D%\expect-sys.sha"
:drv_expect_ready
if "%EXPECT%"=="" goto drv_unknown
>> "%LOG%" echo BAKE_DRV_SHA=%DRVSHA%
>> "%LOG%" echo BAKE_DRV_EXPECT=%EXPECT%
if /i "%DRVSHA%"=="%EXPECT%" goto drv_ok
set "GATE=FAIL"
>> "%LOG%" echo BAKE_DRV_VERDICT=MISMATCH
goto drv_done
:drv_ok
>> "%LOG%" echo BAKE_DRV_VERDICT=MATCH
goto drv_done
:drv_unknown
>> "%LOG%" echo BAKE_DRV_SHA=%DRVSHA%
>> "%LOG%" echo BAKE_DRV_VERDICT=UNKNOWN
:drv_done
>> "%LOG%" echo BAKE_GATE_FINAL=%GATE%
schtasks /query /tn stfs_e2e_boot /fo list >> "%LOG%" 2>&1
schtasks /query /tn stfs_e2e_tick /fo list >> "%LOG%" 2>&1
schtasks /run /tn stfs_e2e_tick >> "%LOG%" 2>&1
"%SystemRoot%\System32\curl.exe" -s -m 60 -X POST --data-binary "@%LOG%" "http://10.0.2.2:18080/report/bake" >> "%LOG%" 2>&1
>> "%LOG%" echo BAKE_DONE
type "%LOG%"
if "%GATE%"=="PASS" exit /b 0
echo BAKE_GATE_FAIL
exit /b 1
