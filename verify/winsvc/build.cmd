@echo off
rem stfs_boot_svc build: output goes to F:\drv-out.
rem   default = no-CRT build (cl /GS- /NODEFAULTLIB /ENTRY:svc_entry): imports = kernel32+advapi32 only,
rem             ISA = x64 baseline SSE2 (0 VEX/EVEX in disasm). This is the only variant allowed on the guest.
rem   zig     = zig cc build, for comparison only: imports api-ms-win-crt-*, and picks ISA from the host CPU
rem             (this is what crashed the guest on 2026-12-09 at 0x3fc6 on a vmovups, 0xc000001d). Never ship it.
rem NOTE: keep this file pure ASCII. UTF-8 comments + caret line-continuation get mis-parsed under GBK
rem       code pages (2026-12-09: "'zhi ling' is not recognized ..."). Non-ASCII is not worth the risk here.
setlocal
set "OUT=F:\drv-out"
set "SRC=%~dp0"
if not exist "%OUT%" mkdir "%OUT%"
if /i "%~1"=="zig" goto zig

set "VCVARS="
if defined VCVARS64 if exist "%VCVARS64%" set "VCVARS=%VCVARS64%"
if not defined VCVARS if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined VCVARS (
    echo [FAIL] vcvars64.bat not found: set VCVARS64 to point at it
    exit /b 1
)
call "%VCVARS%" >nul || exit /b 1

cl /nologo /utf-8 /W4 /WX /O2 /GS- /Fo"%OUT%\\" /Fe"%OUT%\stfs_boot_svc.exe" "%SRC%stfs_boot_svc.c" /link /NODEFAULTLIB /ENTRY:svc_entry /SUBSYSTEM:CONSOLE kernel32.lib advapi32.lib || exit /b 1

cl /nologo /utf-8 /W4 /WX /MT /O2 /Fo"%OUT%\\" /Fe"%OUT%\stfs_boot_svc_selftest.exe" "%SRC%stfs_boot_svc_selftest.c" advapi32.lib || exit /b 1
del /q "%OUT%\stfs_boot_svc*.obj" 2>nul
echo OK  F:\drv-out\stfs_boot_svc.exe  (no-CRT)  +  stfs_boot_svc_selftest.exe
echo    proof 1 imports: dumpbin /nologo /imports F:\drv-out\stfs_boot_svc.exe ^| findstr /C:".dll"
echo    proof 2 ISA    : dumpbin /nologo /disasm F:\drv-out\stfs_boot_svc.exe ^| findstr /C:"ymm" /C:"zmm" /C:"vmov" /C:"vpxor"
exit /b 0

:zig
if "%ZIG%"=="" set "ZIG=F:\Workspace\.tools\ziglang\zig.exe"
if not exist "%ZIG%" (
    echo [FAIL] zig not found: set ZIG to point at zig.exe
    exit /b 1
)
"%ZIG%" cc -std=c11 -Wall -Wextra -Werror -O2 -o "%OUT%\stfs_boot_svc.exe" "%SRC%stfs_boot_svc.c" -ladvapi32 || exit /b 1
"%ZIG%" cc -std=c11 -Wall -Wextra -Werror -O2 -o "%OUT%\stfs_boot_svc_selftest.exe" "%SRC%stfs_boot_svc_selftest.c" -ladvapi32 || exit /b 1
del /q "%OUT%\stfs_boot_svc.pdb" "%OUT%\stfs_boot_svc_selftest.pdb" 2>nul
echo OK  zig build (imports UCRT, host-CPU ISA) -- comparison only, DO NOT ship
exit /b 0
endlocal
