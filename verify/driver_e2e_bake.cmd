@echo off
rem ★B6 访客机端端到端：**一次性烘焙**（随仓库走：verify/driver_e2e_bake.cmd）
rem 用法（访客机内、有管理员/SYSTEM 权限的 cmd 里）：
rem   curl -s -o C:\b.cmd http://10.0.2.2:18080/drv-e2e/bake.cmd
rem   C:\b.cmd
rem 之后 stfs_e2e_boot(onstart) / stfs_e2e_tick(每 3 分) 两个计划任务会反复拉取并运行
rem   verify/driver_e2e_agent.ps1（幂等：同一作业不重跑）。
rem 为什么必须烘焙：Windows 侧没有"宿主可注入"的自动启动通道（WinRM 不可用、无 guest agent），
rem   而挂载触发是**介质到达驱动**时才广播 IRP_MN_MOUNT_VOLUME ⇒ 必须由访客机内的常驻任务驱动。
rem   缺此烘焙 ⇒ 报告永不到达 ⇒ verify/driver_e2e.py 判红（缺基座视为红）。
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
schtasks /delete /tn stfs_e2e_boot /f >> "%LOG%" 2>&1
schtasks /delete /tn stfs_e2e_tick /f >> "%LOG%" 2>&1
schtasks /create /tn stfs_e2e_boot /tr "%D%\boot_e2e.cmd" /sc onstart /ru SYSTEM /rl HIGHEST /f >> "%LOG%" 2>&1
schtasks /create /tn stfs_e2e_tick /tr "%D%\boot_e2e.cmd" /sc minute /mo 3 /ru SYSTEM /rl HIGHEST /f >> "%LOG%" 2>&1
schtasks /query /tn stfs_e2e_boot /fo list >> "%LOG%" 2>&1
schtasks /query /tn stfs_e2e_tick /fo list >> "%LOG%" 2>&1
schtasks /run /tn stfs_e2e_tick >> "%LOG%" 2>&1
"%SystemRoot%\System32\curl.exe" -s -m 60 -X POST --data-binary "@%LOG%" "http://10.0.2.2:18080/report/bake" >> "%LOG%" 2>&1
echo BAKE_DONE >> "%LOG%"
type "%LOG%"