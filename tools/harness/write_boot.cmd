@echo off
rem ===========================================================================
rem write_boot.cmd  V40   2026-12-14   (V39 upload-order reverted, nothing else)
rem
rem WHY THE HARNESS OVERWRITES THIS FILE EVERY ROUND (round_once.ps1, block
rem 'write_boot-install'): text patches can only ADD lines, and the V38 copy
rem baked into the base image had grown to 4163 B / 82 lines. What was in it:
rem   * THREE copies of the 'UPLOAD-snap' block. Each one did
rem       start "load" /b cmd /c wr_load.cmd
rem     and then polled the WHOLE StFSDiag key every 20 s, 30 times
rem     (ping -n 21 = 20 s => one block alone lasts 600 s, longer than the
rem     420 s round window, which is why the foreground 'call wr_load.cmd' at
rem     the bottom never ran: the copy that did the work was the FIRST start).
rem   * FIVE identical UPLOAD-logs blocks (curl of wr.log / wr_load.log / ...).
rem Measured consequence (bis921d2, driver 921): del2 reads that same key
rem value by value (15 keys x 2 snapshots) WHILE those whole-key dumps run
rem => kd240=202, 59 KB of MODE CHANGE records, serial-hang=1. The same driver
rem with del3 (zero registry reads) stayed healthy: 7564 B, kd240=0.
rem So the registry contention is what kills the guest; the duplicated starts
rem are the latent second killer (a window > 600 s would run the load up to
rem 4 times: 3 background starts + 1 foreground call).
rem
rem RULES FOR THIS FILE (keep them if you edit it):
rem   * the load is invoked EXACTLY ONCE, in the FOREGROUND ('call'). A
rem     background 'start' lets the round finish while the load is still
rem     writing, and then the tail of wr_load.log / serial0.log does not exist
rem     yet. bis921d2: serial0.log looked healthy (7564 B) at 08:12:21 and was
rem     22470 B at 08:16:42 -- judging a 60 s sample alone calls a hang
rem     'healthy'. Always read the TAIL, never a mid-run sample.
rem   * the registry is dumped ONCE before and ONCE after the load, each into
rem     its own file. NEVER in a loop: a whole-key dump every 20 s is the
rem     other half of the storm this file used to cause.
rem   * the log push stays BEFORE POINT1 (V40 = the 4060 B ordering). V39 had
rem     moved it to the very end (after POINT1 / after V39-end). That move is
rem     NOT what hangs the guest: measured 2026-12-14 10:05 vs 10:12, same
rem     driver (658816 B sha 0cc43262, FsdBuild=927), same load (del3), same
rem     300 s window -- V39 template => kd240=76 / 27096 B, V40 => kd240=76 /
rem     27096 B, byte-for-byte the same hang. The KD loop belongs to that
rem     driver build, not to this file. Reverted anyway: the 4060 B ordering
rem     is the one with the most healthy rounds behind it, and an upload
rem     order is not worth an unexplained variable.
rem   * do not re-add the dumper: dumper.cmd polls the whole key 70 times,
rem     which is the same banned pattern. If a time series is needed, dump
rem     once and let the load log timestamps.
rem ===========================================================================
setlocal EnableExtensions
set "D=C:\stfs"
set "L=%D%\wr.log"
>> "%L%" echo %DATE% %TIME% V39-start

rem ---- POINT0: ONE whole-key dump for the 'before' snapshot (no loop) -------
reg query "HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag" > "%D%\point0.txt" 2>&1
>> "%L%" echo %DATE% %TIME% POINT0-done rc=%ERRORLEVEL%
curl.exe -s -m 8 -X POST --data-binary "@%D%\point0.txt" "http://10.0.2.2:18080/up/diag0.txt" >nul 2>&1
>> "%L%" echo %DATE% %TIME% POINT0-uploaded

rem ---- task-132: CLEAR StFSDiag after POINT0, BEFORE the load writes ----
rem   WHY: StFSDiag\FsdBuild/BuildProof persist across boots (the old driver
rem   re-flushes its own value at shutdown: 2026-12-16 installed b1002, key read
rem   969). POINT0 above is the stale snapshot; delete now so only THIS round
rem   writes remain (POINT1). rc!=0 just means the key was already absent.
reg delete "HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag" /f >nul 2>&1
>> "%L%" echo %DATE% %TIME% DIAGCLEAR-done rc=%ERRORLEVEL%

rem ---- the load: ONE invocation, foreground, so its tail exists below -------
>> "%L%" echo %DATE% %TIME% WRB-CALL-PREP
if exist "%D%\wr_load.cmd" ( >> "%L%" echo %DATE% %TIME% WRB-FILE-PRESENT ) else ( >> "%L%" echo %DATE% %TIME% WRB-FILE-MISSING )
call "%D%\wr_load.cmd"
>> "%L%" echo %DATE% %TIME% LOAD-done rc=%ERRORLEVEL%

rem ---- push the logs back ONCE (the load also pushes; this is the fallback) -
>> "%L%" echo %DATE% %TIME% UPLOAD-logs-begin
for %%F in (wr.log wr_load.log drv.log coll.log) do (
  if exist "%D%\%%F" curl.exe -s -m 20 -X POST --data-binary "@%D%\%%F" "http://10.0.2.2:18080/up/%%F" >nul 2>&1
)
>> "%L%" echo %DATE% %TIME% UPLOAD-logs-end rc=%ERRORLEVEL%

rem ---- POINT1: ONE whole-key dump AFTER the load -> up\diag.txt -------------
rem   NOT the FsdBuild source any more (2026-12-14): POINT0 is. POINT1 sits
rem   after the load, so a hung round has no POINT1 at all; keep it as the
rem   'after' snapshot for the load's own effect on the key.
reg query "HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag" > "%D%\point1.txt" 2>&1
>> "%L%" echo %DATE% %TIME% POINT1-done rc=%ERRORLEVEL%
curl.exe -s -m 8 -X POST --data-binary "@%D%\point1.txt" "http://10.0.2.2:18080/up/diag.txt" >nul 2>&1
>> "%L%" echo %DATE% %TIME% POINT1-uploaded

>> "%L%" echo %DATE% %TIME% V39-end
exit /b 0
