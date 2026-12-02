# verify/driver_e2e_agent.ps1 —— ★B6 访客机端代理（Windows guest side）
#
# 谁运行我：guest 内的计划任务经 HTTP 取回本脚本后用 Windows PowerShell 执行
#           （无人值守、无交互；SYSTEM 权限）。宿主侧见 verify/driver_e2e.py。
# 输入：http://10.0.2.2:18080/drv-e2e/job.txt（清单：文件名 + 期望 sha256）
# 输出：POST http://10.0.2.2:18080/report/drv-e2e（JSON）＋ 本地日志 C:\stfs\drv-e2e.log
#       心跳：POST http://10.0.2.2:18080/report/hb（逐阶段/逐轮；含可用内存）
#
# 判据纪律：本脚本只如实记录观测；红/绿由宿主侧 driver_e2e.py 依 expect.json 判定。
#
# ============================================================================
# ★ 子进程 / 外部进程 的通用纪律（2026-11-21，一整晚踩出来的，六条，按踩坑顺序）
# ----------------------------------------------------------------------------
# 1) 有界循环里不许放可能阻塞的系统调用：要么先做前置判断跳过，要么调用自身也带超时。
# 2) 判断条件要问"缺失值会怎样"：缺失一律走保守分支（例：Mounted 缺失时不许当 0）。
# 3) "没观测到"不等于"没发生"：键不出现就报"不在"，不当 0、不猜原因。
# 4) 可能阻塞的调用不许放在循环条件里：它会跳过循环体、连看门狗一起跳过 ⇒ 无界。
#    今晚三次：attach 的 while(-not HasExited) / RunToFile 的 WaitForExit / Mount-DiskImage 的同款。
# 5) 不要读缓存 Process 对象的状态属性判断外部进程是否存活：
#    p.HasExited / p.ExitCode 在句柄失效 / 进程被 job 持有 / 权限变化时会阻塞或返回 null
#    （现场：rt_spawned pid=4128 之后 16 分钟零心跳，60 s 超时根本没触发）。
#    正确做法：每次重新查一次（Get-Process -Id / tasklist），或走落盘痕迹（rc 文件）。
# 6) 任何"从对象里读出来的状态"，都要有一条"从落盘痕迹读出来"的备用通道：
#    rc 走 cmd 自己写的 rc_code.txt（不走 Process.ExitCode）；
#    "崩没崩"走 boot_cause 的时间关系（不看 minidump 文件是否存在）；
#    "挂没挂上"走驱动 diag 键（不看 Get-Volume 那次快照）。
#    加强版来自第 5 条：连"读它"这一步都可能卡，所以备用通道不能只是"再读一次同一个对象"。
# ----------------------------------------------------------------------------
# 另注：RunToFile（C# 里那份）现在没有调用点，保留作历史参考；
#       真正在用的是下面 PowerShell 版的 RunCap（因为它能在四段边界打 rt_* 心跳）。
$ErrorActionPreference = "Continue"
# ★2026-12-01（维护者 步骤 1 / VMware 迁移）：**宿主基址改成候选列表**。
#   QEMU 用户网络是 10.0.2.2；VMware NAT(vmnet8) 的宿主是 192.168.29.1。
#   默认仍是 10.0.2.2（QEMU 行为一个字不变）；若 C:\stfs\hosts.txt 在，按行依次探测
#   <base>:18080/job.txt，第一个 200 的胜出（列表由宿主摆舞台时写、并进 job.txt 清单）。
$script:PORT  = "18080"
$script:BASEH = "http://10.0.2.2"
$DIR = "C:\stfs"
$LOG = "$DIR\drv-e2e.log"
$REPORT = "$DIR\drv-e2e.json"
$SELF = "$DIR\agent_run.ps1"
$KD  = "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag"
$KD1 = $KD + "Bad"
$KD2 = $KD + "Bad2"
$DRV = "$env:SystemRoot\System32\drivers"
New-Item -ItemType Directory -Force -Path $DIR | Out-Null
# ★2026-12-01（维护者 步骤 1）：解析宿主基址候选（见文件头 hosts.txt 说明）。
try {
  if (Test-Path "$DIR\hosts.txt") {
    foreach ($ln in @(Get-Content "$DIR\hosts.txt" -ErrorAction SilentlyContinue)) {
      $b = ([string]$ln).Trim().TrimEnd('/')
      if (-not $b) { continue }
      $code = (& curl.exe -s -m 3 -o NUL -w "%{http_code}" ($b + ":" + $script:PORT + "/job.txt") 2>$null)
      if (([string]$code).Trim() -eq "200") { $script:BASEH = $b; break }
    }
  }
} catch { }
$H = $script:BASEH + ":" + $script:PORT + "/drv-e2e"
# ★v8：整轮起点（用于 report 里记 elapsed_s —— 设计要求"记实际用时"）。
$script:T0 = Get-Date
# ---- 第⑩轮：实例标签。诊断纪律——日志里不带「写的人」就等于没有证据（d9–d12 全靠 pid 猜谁是谁）。
#      标签由拉起者用 tag=xxx 参数注入（CreateProcess 的子进程继承命令行，不依赖环境块继承）。
$script:tag = "?"
# ★2026-11-21（维护者）：心跳只用本进程自记的起点（不查系统、不碰 WMI）。
$script:t_boot = Get-Date
# ★v45：危险窗口内用 HBX（纯网络）发了几次心跳 —— 退出窗口后第一条 HB 会带上它，用于自证。
$script:hbx_n = 0
foreach ($a0 in @($args)) { if ($a0 -like "tag=*") { $script:tag = $a0.Substring(4) } }
if ($script:tag -eq "?") {
  if ($args -contains "worker") { $script:tag = "W" }
  elseif ($env:STFS_DETACHED -eq "1") { $script:tag = "Dhost" }
  else { $script:tag = "fire" }
}
# ---- 第⑩轮根因修复：$ps（powershell.exe 绝对路径）必须定义在**脚本作用域**。
#      d9–d12 实测：D 宿主（STFS_DETACHED=1、非 worker）跳过整个 fire 块，而 $ps 原先只在 fire
#      块里赋值 ⇒ D 通道拼出的命令行首段是空串（'"" -NoProfile …'）⇒ cmd 报「不是内部或外部命令」、
#      子进程 9 秒内 ec=0x00000001 自灭、worker_start.txt 永不落地 ⇒ D 宿主每次都以「宿主交棒未成
#      ⇒ 退出」收场，整轮只剩 Job 内的 A1 副本（约 40 秒后被静默回收）。这条是 D 通道两轮空转的真因。
$ps = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"

# ★第㉖轮（d29 根因之一）：日志追加以前是**裸写**。两个实例同时写同一文件时 Out-File 会抛
#   IOException（"正由另一进程使用"），而这条异常没人接 ⇒ trap 兜底在 p0 之前就触发，
#   产出一份**空报告**并 POST 出去，宿主据此判定本轮结束。d29 实况：健康实例 pid 4440 正跑
#   到 p8，另起的实例 pid 3964 在写日志时抛错，那份空报告让 7200 s 的闸门在第 15 分钟就"结束"，
#   4440 的全部证据（含 p7 neg2 全绿）都白跑。**日志是观测手段，绝不能让观测手段杀死被观测的运行。**
#   现在：写不进去就重试 3 次，仍失败就丢弃这一行（不抛、不静默改判定）。
function W([string]$m) {
  for ($i = 0; $i -lt 3; $i++) {
    try { (("[" + $script:tag + "#" + $PID + "] " + $m) | Out-String).Trim() | Out-File -FilePath $LOG -Append -Encoding utf8; return } catch { Start-Sleep -Milliseconds 200 }
  }
}
function Uplog() { if (Test-Path $LOG) { for ($j = 0; $j -lt 3; $j++) { & curl.exe -s -m 60 -X POST --data-binary "@$LOG" ($script:BASEH + ":" + $script:PORT + "/report/drv-e2e-log") | Out-Null; if ($LASTEXITCODE -eq 0) { break }; Start-Sleep -Seconds 5 } } }
# ---- 第⑭轮（B6 取证）：内存内阶段轨迹 + 专属取证端点 ----
#  d16 实况：访客机器在负②中段整机冻结/重启，$LOG 尾巴永远停在「负①」两行——
#  因为 HB/HBN 从不写 $LOG，日志尾巴**结构上**看不到负②进展。故本轮：
#   (1) 阶段轨迹留在**内存**里随每次心跳 POST 出去（日志写失败/机器冻结都还能拿到最后一行）；
#   (2) HB/HBN 同时往 $LOG 追加一行紧凑记录（有 try/catch，日志被占用不会拖死心跳）；
#   (3) 关键节点用独立端点 Post 快照（最新体覆盖，故每类快照只发一次，不会被结尾的 Uplog 冲掉）。
$script:trail = @()
# ★第㉖轮：本实例是否**抢到**了流水线锁。只有持锁实例才允许写最终报告 —— 见 PostReport 的注释。
$script:claimed = $false
function Trail([string]$m) {
  try {
    $script:trail += ((Get-Date).ToString("HH:mm:ss") + " pid=" + $PID + " " + $m)
    if ($script:trail.Count -gt 24) { $script:trail = @($script:trail[($script:trail.Count - 24)..($script:trail.Count - 1)]) }
  } catch { }
}
function Post([string]$name, [string]$body) {
  try {
    $f = "$DIR\post-$PID.txt"
    [string]$body | Out-File -FilePath $f -Encoding utf8
    & curl.exe -s -m 30 -X POST --data-binary "@$f" (($script:BASEH + ":" + $script:PORT + "/report/") + $name) | Out-Null
  } catch { }
}
# ★v8（2026-11-19 设计批准）：Driver Verifier 采集。
#   目的：把"间歇竞态（崩/挂各半）"变成"第一次触犯处直接停"的确定性故障。
#   纪律：只采集、不改产品、不改判据；verifier 的完整输出**单独 Post 成文件**（不只抓告警段）。
# ★v14（2026-11-20 设计批准）：**取证补强** —— 解决"崩在 attach ⇒ 之后才写的键永远拿不到"这个盲区。
#   三条（都不依赖 p10，崩轮也能拿到）：
#     ① 重启后**第一件事**读上一轮残留的 diag 注册表键并整份 Post（diag-boot）——必须在 sc start 之前；
#     ② attach 前后各 Post 一次 diag（diag-pre-attach / diag-post-attach），与 diag_premounted 并存；
#     ③ 每次重启后 hb 里加一条 boot_cause（最近一条 1001 的 bugcheck 码 + 四个参数原样）。
function DiagRawAll() {
  # 把几个 diag/trace 键整份读出来（崩前最后一刻的键全在这里）。
  #
  # ★2026-12-01（维护者 定位）：原来是
  #     $t = (& reg.exe query $p /s 2>&1 | Out-String)
  #   **直接调子进程、没有超时** —— 主线程会永远等它。现场：p8-only 跑到
  #   「取件 no_attach.txt」之后再无日志，而 /hb 一直在跳（独立心跳在跑、主线程卡死）。
  #   这一条如果成立，历史上所有"装置超时"的诊断都要重核：
  #     **"客机卡死"可能一直是"客机在等一个没有超时的子进程"**，而不是驱动/挂载的问题。
  #
  # 现在：① 走 Native（自带 timeout + rc 落盘），**每个键单独计时**，超时记 rc=-2 继续下一个；
  #       ② 先只读**键根**（不带 /s），根读空才退回一次**有界**的 /s —— 这是缓解，不是根治。
  $out = @{}
  foreach ($k in @('StFSDiag', 'StFSDiagMain', 'StFSDiagBad', 'StFSDiagBad2', 'StFSDiagTraceMain', 'StFSDiagTraceMainBad')) {
    $p = "HKLM\SYSTEM\CurrentControlSet\Control\" + $k
    $t0 = Get-Date
    HB ("diag raw begin " + $k + "（Native：10 s 上界，只读键根）")
    $r = $null
    try { $r = Native "reg.exe" @("query", $p) 10000 } catch { $r = @{ rc = -1; out = ("<EXC " + $_.Exception.Message + ">"); to = $true } }
    $txt = [string]$r.out
    if (([string]::IsNullOrWhiteSpace($txt)) -and (-not $r.to)) {
      # 键根读空（键不存在 / 只有子键）⇒ 有界地退回一次 /s；仍然有上界，绝不再无限等。
      HB ("diag raw retry " + $k + "（根为空 ⇒ 有界 /s 12 s）")
      try { $r = Native "reg.exe" @("query", $p, "/s") 12000 } catch { $r = @{ rc = -1; out = ("<EXC " + $_.Exception.Message + ">"); to = $true } }
      $txt = [string]$r.out
    }
    $el = [int]((Get-Date) - $t0).TotalMilliseconds
    $rc = if ($r.to) { -2 } else { [int]$r.rc }
    $out[$k] = @{ rc = $rc; bytes = $txt.Length; text = (Clip $txt 6000); to = [bool]$r.to; el_ms = $el }
    HB ("diag raw end " + $k + " rc=" + $rc + " to=" + [bool]$r.to + " bytes=" + $txt.Length + " el=" + $el + "ms")
  }
  return $out
}

function BootCause() {
  # 从系统日志最近一条 1001（WER-SystemErrorReporting）取 bugcheck 码与四个参数，原样返回。
  $r = @{ rc = -1; code = ""; params = @(); raw = ""; to = $false }
  try {
    $q = "*[System[(EventID=1001)]]"
    $e = Native "wevtutil.exe" @("qe", "System", "/q:$q", "/c:1", "/rd:true", "/f:text") 30000
    $r.rc = $e.rc; $r.to = [bool]$e.to
    $t = [string]$e.out
    $r.raw = (Clip $t 600)
    $m = [regex]::Match($t, "0x[0-9a-fA-F]{8}")
    if ($m.Success) {
      $r.code = $m.Value
      $p = [regex]::Matches($t, "0x[0-9a-fA-F]+")
      $tail = @()
      foreach ($x in $p) { if ($tail.Count -lt 5) { $tail += $x.Value } }
      if ($tail.Count -ge 5) { $r.params = @($tail[1], $tail[2], $tail[3], $tail[4]) } elseif ($tail.Count -gt 1) { $r.params = @($tail[1..($tail.Count - 1)]) }
    }
  } catch { }
  return $r
}
function VerQuery() {
  # verifier.exe /query —— 返回 @{rc; out}；输出可能很长，调用点决定 Clip 还是整份 Post。
  return Native "verifier.exe" @("/query") 30000
}
# ★v10（2026-11-20 设计批准）：**逐组二分 verifier 标志**。
#   起因：r39 在 /standard（9 项全开）下 **连崩三次 0xC4 且参数全零** ⇒ subcode 拿不到 ⇒
#   改用"一次只开一组"的确定性实验。本件写死一组；换组就改这一行（README 有对照表）。
#    0x9  = 特殊池 0x1 + 池跟踪 0x8   → 内存类（UAF/越界/池损坏）
#    0x2  = 强制 IRQL 检查            → IRQL 类
#    0x20 = 死锁检测                  → 锁类
#    0x10 = I/O 验证                  → IRP 类
$script:VER_FLAGS = "0x9"   # ← v13：件 22 验证轮 —— 回到 0x9（特殊池+池跟踪），目的是验证修法而不是再分类别
function VerSetFlags([string]$flags) {
  # 与 /standard 一样：**需要重启才生效**（r38 实测），所以仍然走两段式。
  return Native "verifier.exe" @("/flags", $flags, "/driver", "stfs.sys") 30000
}
function VerFlagsOf([string]$t) {
  # 从 /query 输出里抓「验证程序标志: 0xXXXXXXXX」这一行的值；抓不到返回空串。
  if (-not $t) { return "" }
  $m = [regex]::Match($t, "验证程序标志:\s*(0x[0-9a-fA-F]+)")
  if ($m.Success) { return $m.Groups[1].Value }
  $m2 = [regex]::Match($t, "Verifier Flags:\s*(0x[0-9a-fA-F]+)")
  if ($m2.Success) { return $m2.Groups[1].Value }
  return ""
}
function VerReset() {
  return Native "verifier.exe" @("/reset") 30000
}
function VerViolationHit([string]$t) {
  # 只在"文本里出现违规线索"时置 1；不做解释、不推断。
  if (-not $t) { return 0 }
  foreach ($pat in @("violation", "Verifier", "DRIVER_VERIFIER", "bugcheck", "BugCheck", "0xC4", "0x0C4")) {
    if ($t -like ("*" + $pat + "*")) { return 1 }
  }
  return 0
}
function Forensics() {
  $o = @()
  try {
    $boot = "-"; $up = "-"
    try { $os = Get-CimInstance Win32_OperatingSystem -ErrorAction Stop; $boot = $os.LastBootUpTime.ToString("yyyy-MM-dd HH:mm:ss"); $up = [string][int]((Get-Date) - $os.LastBootUpTime).TotalSeconds } catch { }
    $o += "== forensics " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss") + " guest_boot=" + $boot + " uptime_s=" + $up + " pid=" + $PID + " tag=" + $script:tag
    # ★2026-11-16（方案 C 的验收证据）：每轮把「这台客机是什么」打成事实，而不是靠人记。
    #   起因：判断"客机有没有卷数据库"时只看过 MgrQPtN —— 那是**按本卷链接过滤**的 QUERY_POINTS，
    #   链接不在表里时它照样是 0，于是"点表里有 6 条"的客机差点被当成"没有卷数据库"换掉。
    #   这里落的是与驱动无关的第三方视图（系统卷 / mountvol / MountedDevices）。
    try {
      $cs = Get-CimInstance Win32_ComputerSystem -ErrorAction Stop
      $o += "== guest Identity name=" + $cs.Name + " model=" + $cs.Model
    } catch { $o += "== guest Identity ERR" }
    try {
      $sd = Get-CimInstance Win32_LogicalDisk -Filter "DeviceID='C:'" -ErrorAction Stop
      $o += ("== guest C: label=" + $sd.VolumeName + " free_mb=" + [int]($sd.FreeSpace / 1MB) + " size_mb=" + [int]($sd.Size / 1MB) + " fs=" + $sd.FileSystem)
    } catch { $o += "== guest C: ERR" }
    $mv = Native "mountvol.exe" @() 30000
    $o += ("== mountvol rc=" + $mv.rc + " to=" + [bool]$mv.to)
    $o += (Clip $mv.out 2500)
    try {
      $mdn = (Get-Item "HKLM:\SYSTEM\MountedDevices" -ErrorAction Stop).GetValueNames()
      $o += ("== MountedDevices n=" + $mdn.Count + " :: " + (Clip (($mdn | Select-Object -First 24) -join ' ') 900))
    } catch { $o += "== MountedDevices ERR" }
    $q = "*[System[(EventID=1001 or EventID=41 or EventID=6008 or EventID=1074 or EventID=109 or EventID=6005 or EventID=6006)]]"
    $e = Native "wevtutil.exe" @("qe", "System", "/q:$q", "/c:30", "/rd:true", "/f:text") 40000
    $o += "== wevtutil rc=" + $e.rc + " to=" + [bool]$e.to
    $o += (Clip $e.out 5000)
    # 2026-11-15：再加一个**取证专用**键 —— 所有驱动角色都往里写（变体键只反映变体，
    # 而变体从没被挂载过 ⇒ 真正的崩点在主驱动实例里，那份 trace 以前根本读不到。
    $KTM  = "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagTraceMain"
    $KTMB = "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagTraceMainBad"
    foreach ($k in @($KD, $KD1, $KD2, $KTM, $KTMB)) {
      $kr = ($k -replace '^HKLM:', 'HKLM')
      $r = Native "reg.exe" @("query", $kr, "/s") 15000
      $o += "== " + $kr + " rc=" + $r.rc
      # 1500 的上限会把排在后面的 Trace* 切掉（实测那一块正好 1463 B）。
      # 但把它调到 6000 之后 agent 又开始早退（无 /hb）⇒ **这条通道不能再动**。
      # 改为驱动侧把 8 条值命名成排在最前的名字（A0..A7），让 1500 也装得下。
      # 2026-11-14: 1500 会切掉排在后段的值（实测 StFSDiagBad 那块 1463 B 就贴边）。
      # 注册表值按**哈希序**排，不是字母序 ⇒ “改名字排前面”没用；这里只把上限放大到 6000。
      $o += (Clip $r.out 6000)
    }
    $o += "== trail"
    $o += ($script:trail -join "`r`n")
  } catch { $o += ("!! forensics ex " + $_.Exception.Message) }
  $body = ($o -join "`r`n")
  try {
    $f = "$DIR\forensics-$PID.txt"
    $body | Out-File -FilePath $f -Encoding utf8
    & curl.exe -s -m 30 -X POST --data-binary "@$f" ($script:BASEH + ":" + $script:PORT + "/report/forensics") | Out-Null
  } catch { }
  return $body
}
# ★ D32（B6 p8 归因）：旧版是 `if (Test-Path ...) { (Get-FileHash ...).Hash.ToLower() } else { $null }`。
#   Get-FileHash 在"打不开 / 读不到"时只发**非终止错误**、不返回对象 ⇒ `.Hash` 打在 $null 上，
#   抛「不能对 Null 值表达式调用方法」。d31 现场正是这样：p8 主体在第一次 hash 处整块中止，
#   目录/读/文件信息/负④ 一条证据都没取到（judge 侧 22 条红里 16 条是这个原因）。
#   判据不改：拿不到就是 $null（下游该红照红），但**取证不许再把取证打断**。
$script:HashErr = ""
$script:HashErr2 = ""
function Hash([string]$p) {
  try {
    if (-not (Test-Path -LiteralPath $p)) { return $null }
    $r = Get-FileHash -LiteralPath $p -Algorithm SHA256 -ErrorAction Stop
    if ($null -eq $r) { return $null }
    return ([string]$r.Hash).ToLower()
  } catch { $script:HashErr = $_.Exception.Message; return $null }
}
# ★ D32：介质被 Mount-DiskImage 占用期间取哈希。Get-FileHash 以 FileShare.Read 打开，
#   虚拟盘服务持有的句柄若不给读共享就会共享冲突；这里换一条口径（自己以
#   FileShare.ReadWrite|Delete 打开再流式算 SHA256）再试一次。两条都只读、都不改一个字节，
#   成功即返回，失败把两条的原因都留在 $script:HashErr/$script:HashErr2 里如实上报。
function HashShared([string]$p) {
  try {
    $fs = [IO.File]::Open($p, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                          ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    try {
      $sha = [Security.Cryptography.SHA256]::Create()
      $b = $sha.ComputeHash($fs)
      return ([BitConverter]::ToString($b) -replace "-", "").ToLower()
    } finally { $fs.Dispose() }
  } catch { $script:HashErr2 = $_.Exception.Message; return $null }
}
# ★第⑴轮：所有外部命令一律**有硬上界**（默认 30 s）。原因现场：挂载路径卡住时，
#   `& diskpart.exe` / `& cmd.exe /c dir \Device\StfsVolume0` 会**永久**不返回
#   ⇒ worker 静默、锁陈旧、fire 不断补实例、日志互踩。有了上界 + 到点即杀，整轮一定能走到上报。
function Quote([string]$s) { if (($s -match '\s') -or $s.Contains('"')) { return '"' + ($s -replace '"', '\"') + '"' }; return $s }
# ★v63（任务安排，2026-11-22）："退出后立刻读文件"是今晚全部冻结的共同点 ⇒ 从默认路径上拿掉它。
#   · SettleSec 默认 0 → 5（所有 RunCap 生效）：退出后先等 5 s（只发 HBX），再碰盘；
#   · WantOut 默认 1（保持现有行为；几十处调用点都在用 out）；
#     危险路径（Dp / attach / p8 探针）显式传 WantOut=0 ⇒ 只读 rc、不读 out/err。
#   为什么没把 WantOut 默认改成 0：out 在全文有几十处使用点（sc.exe query / whoami / wevtutil…），
#   一刀切会让它们静默变空、把"不测"伪装成"红"。分两步：先全局 settle，再逐点标注 WantOut。
function RunCap([string]$exe, [string[]]$argv, [int]$tmoMs, [int]$SettleSec = 5, [int]$WantOut = 1) {
  SetupDet
  # ★v31（任务安排，2026-11-21）：**彻底不用管道**。
  #   现场（gate --only-drv）：dp_write_done 打了、diskpart 进程早退、却 7 分钟没 dp_call_done
  #   ⇒ 卡在 Native 的"读重定向输出"，不是进程。这是 .NET 重定向的经典死锁
  #     （子进程写满管道缓冲 ⇒ 阻塞；父进程等它退出 ⇒ 双向等待）。
  #   现在：RedirectStandardOutput/Error 一律 false，输出由 **cmd 自己** 写进文件；
  #   我们只做「有界轮询 HasExited」+「读文件」（文件读取不会死锁）。
  #   —— 这条同时把 v22（杀进程树）与 v29（轮询退出）保留，只是把最危险的那一步换掉。
  # ★v32（任务安排，2026-11-21）：**整个调用搬到 PowerShell 里**，四段各落一个进门键。
  #   为什么不在 C# 里做：C# 里写不了 HB（HB 是 PS 函数、走 HTTP POST 到宿主），
  #   而"卡死时能看到最后一帧"正是今晚唯一有效的取证手段。
  #   现场（08:46:07）：dp_write_done 之后 9 分钟零心跳、无 dp_call_done，而 cmd/diskpart 子进程数 = 0
  #   ⇒ 子进程已退、我们没走完 RunToFile ⇒ 卡在方法内部。
  #   四个键：rt_enter / rt_spawned / rt_exited / rt_files ⇒ 把
  #   "spawn 前 / 等退出 / taskkill / 读文件" 四段分开。
  #   仍然**不用管道**：cmd 自己把输出重定向进文件，我们只轮询 + 读文件。
  # ★v33（任务安排，2026-11-21）：**rc 恒有值**。现场：dp_call_done rc=（空）——
  #   因为 $exited=$true 时 $rc=$ec，而 $ec 来自 $p.ExitCode，某些进程会给出 $null。
  #   rc 空会让上层判据全变味（比较/拼接都走岔），所以：开头哨兵 -999，任何返回前再兜一次。
  $rc = -999
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $outF = "$DIR\rc_out.txt"
  $errF = "$DIR\rc_err.txt"
  # ★v35（任务安排 + 我这边实测）：**rc 也让它自己写进文件**，别只依赖 .NET 的 ExitCode。
  #   现场：v34 加了 WaitForExit(0) 之后我这边实测（宿主 pwsh7）**全部方式都拿不到 ExitCode**
  #   （none/refresh/wait0/wait100/waitBlock 五种全是空）⇒ 说明"靠 Process.ExitCode"这条路在
  #   某些宿主上根本不可靠。客机是 PS 5.1，行为可能不同，所以两条都留：
  #     优先 rc 文件（cmd 自己 echo %errorlevel%）；文件读不到才回退 ExitCode。
  $rcF = "$DIR\rc_code.txt"
  Remove-Item $outF, $errF, $rcF -Force -ErrorAction SilentlyContinue
  $line = (($argv | ForEach-Object { Quote $_ }) -join ' ')
  # ★v35：cmdLine 末尾追加 "& echo <errorlevel> > rc_code.txt" —— 由 cmd 自己把真实退出码写进文件。
  #   ⚠️ 实测（我这边）：用 %errorlevel% **不行** —— 在 cmd /c 的单条命令行里它在**解析时**就展开，
  #     写出来是空的（现象：rc_code.txt 空 + 控制台打 "ECHO is on."）。
  #   必须用**延迟展开**：cmd /v:on + !errorlevel!（在 /c 里执行到那一刻才展开）。
  $rcTail = ' & echo !errorlevel!> "' + $rcF + '"'
  $cmdLine = '/v:on /c ""' + $exe + '" ' + $line + ' > "' + $outF + '" 2> "' + $errF + '"' + $rcTail + '"'
  # ★v33（任务安排 ③）：**先把 exe 解析成绝对路径**再去同 PATH 赌。
  #   现场：diskpart 那条 rt_enter 有、rt_spawned 没有；powershell 那条两次都成功。
  #   两者的 Start-Process 构造其实**完全相同**（都是 -FilePath cmd.exe + -ArgumentList），
  #   差别只在被调 exe 是 "diskpart.exe"（不带路径）vs "powershell.exe"。
  #   ⇒ 不带路径时由 cmd 的 PATH 去解析；System32 通常在 PATH 里，但**不保证**（尤其这个客机）。
  #   这里用 Get-Command 解析一次并记下来；解析不到就把原样记进 rt_spawn_fail，不再靠猜。
  $exeResolved = $exe
  try {
    $gcmd = Get-Command $exe -ErrorAction SilentlyContinue
    if ($gcmd -and $gcmd.Source) { $exeResolved = [string]$gcmd.Source }
  } catch { }
  if ($exeResolved -ne $exe) {
    $line = (($argv | ForEach-Object { Quote $_ }) -join ' ')
    $cmdLine = '/v:on /c ""' + $exeResolved + '" ' + $line + ' > "' + $outF + '" 2> "' + $errF + '"' + $rcTail + '"'
  }
  HB ("rt_enter exe=" + $exe + " resolved=" + $exeResolved + " tmo=" + $tmoMs + " cmdlen=" + $cmdLine.Length + " self_pid=" + $PID)
  $p = $null
  try {
    # ★v37（任务安排，2026-11-21）：去掉 -NoNewWindow，统一 -WindowStyle Hidden。
    #   现场（r68）：rt_enter → rt_spawned pid=556 → 一条 rt_poll 都没有、20 分钟零心跳。
    #   v36 的 rt_poll 是循环第一轮就必打的（el=0 ⇒ 必打）⇒ 循环一次没进 ⇒ 卡在 Start-Process 返回/收尾。
    #   两条路唯一参数差异：diskpart（会挂）用 -NoNewWindow（子进程共享父进程控制台）；
    #   PS/Mount-DiskImage（没在这点挂过）用 -WindowStyle Hidden。
    #   父进程是计划任务/服务起的、没有可读控制台 ⇒ cmd 打横幅就可能卡在控制台写入。
    $p = Start-Process -FilePath "cmd.exe" -ArgumentList $cmdLine -PassThru -WindowStyle Hidden
  } catch {
    # ★v33：拿不到 rt_spawned 时必须记**原因**（异常类型 + 消息 + 解析后的 exe + cmdLine 长度）。
    HB ("rt_spawn_fail err=" + $_.Exception.GetType().Name + " msg=" + $_.Exception.Message + " exe=" + $exe + " resolved=" + $exeResolved + " cmdlen=" + $cmdLine.Length)
    return @{ rc = -1; out = ("Start-Process 失败：" + $_.Exception.Message); to = $false; killed = $false; killfail = $false; el_ms = [int]$sw.ElapsedMilliseconds }
  }
  # ★v37：hidden=1 确认这轮确实用了 -WindowStyle Hidden（不是又回到 -NoNewWindow）。
  HB ("rt_spawned pid=" + $p.Id + " hidden=1")
  # ★v36（任务安排，2026-11-21，**第六次同形**）：**不再读缓存 Process 对象的状态属性**。
  #   现场：11:14:00 rt_spawned pid=4128 之后 16 分钟零心跳、**60 s 超时根本没触发**，
  #   宿主侧 /hb 冻结在 923 ⇒ 整条流水线卡在**读 $p.HasExited 这一步**（不是 diskpart 卡）。
  #   ⇒ 句柄失效 / 进程被 job 持有 / 权限变化时，$p.HasExited 与 $p.ExitCode 都可能阻塞或返回 null。
  #   正确做法：**每次重新查一次**（Get-Process -Id），或走落盘痕迹（rc 文件，v35 已有）。
  #   另加 rt_poll 心跳（每 5 s）—— 下次就算它又卡，也能看到"卡在轮询里"而不是一片空白。
  #   超时判据始终由我们自己的 $sw 掌握，taskkill 分支不变。
  $exited = $false
  $lastPoll = -1
  # ★v40（任务安排）：**进入循环先无条件打一次 rt_loop_enter**。
  #   旧条件（elapsed%5000 < 250）在 spawn 已耗时 >250 ms 时**第一轮可能不打** ⇒
  #   我们就分不清"没进循环"和"进了但没到时候打"。今晚已经被这点误导过一次。
  HB ("rt_loop_enter pid=" + $p.Id + " el=" + [int]$sw.ElapsedMilliseconds + "ms tmo=" + $tmoMs)
  while ($sw.ElapsedMilliseconds -lt $tmoMs) {
    $alive = $null
    try {
      $alive = (@(Get-Process -Id $p.Id -ErrorAction SilentlyContinue).Count -gt 0)
    } catch { $alive = $null }
    if ($null -eq $alive) { $alive = $false }   # 查不到 ⇒ 当作已退出（保守：继续往下取 rc）
    if (-not $alive) { $exited = $true; break }
    $elNow = [int]$sw.ElapsedMilliseconds
    if (($elNow - $lastPoll) -ge 5000) {
      $lastPoll = $elNow
      HB ("rt_poll pid=" + $p.Id + " el=" + $elNow + "ms alive=1")
    }
    Start-Sleep -Milliseconds 250
  }
  # ★v34（任务安排，2026-11-21）：**ExitCode 只有在 WaitForExit 之后才有值**（.NET 硬事实）。
  #   我们从 v29 起用轮询 HasExited 替代了 WaitForExit ⇒ 再没人调它 ⇒ ExitCode 恒为 null。
  #   现场：09:56:42 dp_call_done rc=-2（"拿不到 ExitCode"哨兵）而 to=False（不是超时）⇒ 就是这个。
  #   教训：把"等"和"取结果"拆成两步时，别忘了第二步。
  #   修法：轮询检测到退出后，**补一次 WaitForExit(0)** —— 进程已退，立即返回，不引入新阻塞；
  #   目的只是让 ExitCode 有值。仍拿不到 ⇒ -3（与 -2 区分）。
  # ★v41（任务安排）：**连 ExitCode 也不读**（HasExited / ExitCode / WaitForExit 三者同族，都可能挂）。
  #   r75 现场：rt_exited 打出后 20 分钟零心跳，紧接着的就是 $p.WaitForExit(0)。
  #   现在 rc 只认 rc 文件（v35 的 /v:on + !errorlevel!）；读不到就 -3 + src=unknown。
  $ec = -3
  HB ("rt_exited=" + [string]$exited + " el=" + [int]$sw.ElapsedMilliseconds + "ms exitcode_skipped=1")
  # ★2026-11-21（维护者）：**删掉 WaitForExit(0)**。
  #   r75 现场：rt_exited 打出来之后 20 分钟零心跳、/hb 请求数冻结 —— 紧接着那一句就是 $p.WaitForExit(0)，
  #   它在这个宿主上“调用即挂”（与 HasExited / ExitCode 同族）。
  #   v29 把“等退出”改成轮询、v34 又为了取 ExitCode 把 WaitForExit 请了回来 ⇒ 卡点就跟着搬到这里。
  #   现在：rc **只走 rc 文件**（v35 的 /v:on + !errorlevel!），拿不到就记 -3 且 src=unknown；
  #   不再从 Process 对象取任何状态。第 5 条纪律的最终形态：
  #   **对 Process 对象的访问一律视为可能阻塞**，结果只认落盘痕迹。
  # ★v41：原来这里是 rt_afterwait（中间还碰了一次 Process）⇒ 现在**直接进 rt_files**，
  #   中间不插任何 Process 成员调用（这是 维护者 明确要求的顺序）。
  $ecAfter = $ec
  $to = $false
  if (-not $exited) {
    $to = $true
    $tkrc = -1
    try {
      # ★v37：taskkill 同样改成 Hidden（同一个"-NoNewWindow 卡控制台"的坑不重复踩）。
      $tk = Start-Process -FilePath "taskkill.exe" -ArgumentList ("/T /F /PID " + $p.Id) -PassThru -WindowStyle Hidden
      $tkSw = [Diagnostics.Stopwatch]::StartNew()
      $tkDone = $false
      # ★v36：同一条纪律 —— taskkill 也用 Get-Process 每次新查，不读缓存对象。
      while ($tkSw.ElapsedMilliseconds -lt 15000) {
        $tkAlive = $null
        try { $tkAlive = (@(Get-Process -Id $tk.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $tkAlive = $null }
        if ($null -eq $tkAlive) { $tkAlive = $false }
        if (-not $tkAlive) { $tkDone = $true; break }
        Start-Sleep -Milliseconds 250
      }
      if ($tkDone) { try { $tkrc = $tk.ExitCode } catch { $tkrc = -1 } }
      HB ("rt_taskkill rc=" + $tkrc + " el=" + [int]$tkSw.ElapsedMilliseconds + "ms done=" + [string]$tkDone)
    } catch { HB ("rt_taskkill_fail: " + $_.Exception.Message) }
    if ($tkrc -ne 0) { try { $p.Kill(); $tkrc = 0 } catch { } }
  }
  # ★v62（任务安排，2026-11-22）：**子进程退出后先 settle，再碰任何文件**。
  #   现场（r102/r103）：04:06:09 rt_files out_len=0 err_len=0 el=4152ms ⇒ 之后整机冻住（连 HBX 都停）。
  #   而 r100/r101 能过 ⇒ 不是必然，是"存储栈在那一刻是否正忙"。
  #   ⇒ 不是 diskpart 挂了，是我们在它收尾时去碰了盘。
  #   settle 期间**只发纯网络心跳**（HBX），不读不写不查进程。
  if ($SettleSec -gt 0) {
    $stSw = [Diagnostics.Stopwatch]::StartNew()
    $stLast = -5
    while ($true) {
      $stEl = [int]$stSw.Elapsed.TotalSeconds
      if ($stEl -ge $SettleSec) { break }
      if (($stEl - $stLast) -ge 5) {
        $stLast = $stEl
        HBX ("rt_settle " + $stEl + "s/" + $SettleSec + "s（等存储栈收尾；只发 HBX）")
      }
      Start-Sleep -Milliseconds 500
    }
    HBX ("rt_settle done " + $SettleSec + "s ⇒ 现在才读 rc 文件")
  }
  $outTxt = ""; $errTxt = ""
  if ($WantOut -eq 0) {
    # ★v63：不读 out/err（危险窗口里少碰两个文件）；需要输出时由调用点显式传 WantOut=1
    $outTxt = "(v63 WantOut=0：不读 out/err)"; $errTxt = ""
    HB ("rt_files_skipped（WantOut=0，settle=" + $SettleSec + "s ⇒ 只读 rc 文件）")
  } else {
    try { if (Test-Path $outF) { $outTxt = [IO.File]::ReadAllText($outF) } } catch { }
    try { if (Test-Path $errF) { $errTxt = [IO.File]::ReadAllText($errF) } } catch { }
  }
  HB ("rt_files out_len=" + $outTxt.Length + " err_len=" + $errTxt.Length + " el=" + [int]$sw.ElapsedMilliseconds + "ms")
  $outAll = $outTxt
  if ($errTxt) { if ($outAll) { $outAll = $outAll + " | " + $errTxt } else { $outAll = $errTxt } }
  # ★v35：**优先用 rc 文件**（cmd 自己写的真实退出码）；文件读不到才回退 WaitForExit(0) 的 ExitCode。
  $rcFromFile = $null
  try {
    if (Test-Path $rcF) {
      $txt = ([IO.File]::ReadAllText($rcF)).Trim()
      $parsed = 0
      if ([int]::TryParse($txt, [ref]$parsed)) { $rcFromFile = $parsed }
      HB ("rt_rcfile raw='" + $txt + "' parsed=" + [string]$rcFromFile)
    } else {
      HB "rt_rcfile <缺失>（cmd 没写出 rc_code.txt）"
    }
  } catch { HB ("rt_rcfile_err: " + $_.Exception.Message) }
  # ★v33/v34：返回前再兜一次 —— rc 必须是**整数**，不许 $null / 空串。
  $rc = -999
  if ($to) { $rc = 124 }
  elseif ($null -ne $rcFromFile) { $rc = [int]$rcFromFile }                      # v35 首选
  elseif ($exited) { $rc = if ($null -eq $ecAfter) { -3 } else { [int]$ecAfter } } # 回退
  else { $rc = -1 }
  if ($null -eq $rc) { $rc = -998 }
  HB ("rt_rc=" + [int]$rc + " src=" + $(if ($null -ne $rcFromFile) { "rcfile" } elseif ($to) { "timeout" } elseif ($exited) { "exitcode" } else { "unknown" }) + " to=" + [string]$to + " exited=" + [string]$exited + " ec_before=" + $ec + " ec_after=" + $ecAfter + " rcfile=" + [string]$rcFromFile)
  return @{ rc = [int]$rc; out = $outAll; to = $to; killed = [bool]$to; killfail = $false; el_ms = [int]$sw.ElapsedMilliseconds }
}
function Native([string]$exe, [string[]]$argv, [int]$tmoMs = 30000) {
  return RunCap $exe $argv $tmoMs
}
# ★2026-12-01（gate-line 取证定案）：本机实测 Get-Item -Path HKLM:\...\Control\StFSDiag 抛「找不到路径」，
#   而**同一进程同一时刻** reg.exe query 对同一个键 rc=0 且返回了 A7/A9/A6 等值
#   ⇒ diag 读到空字典是**量具路径**问题，不是驱动没写键。这里加 reg.exe 兜底（只补读数，不改判据）。
# 2026-12-01 (维护者-named counters): separate "instrument broken" from "value really 0".
$script:DiagEmptyN = 0
$script:DiagRegFallbackN = 0
$script:DiagSrc = ""
$script:DiagRegRc = -99
$script:DiagRegOutLen = -99
$script:DiagTries = ""
function DiagViaReg([string]$k) {
  # ★2026-12-01（设计定调）：不再加读法层级，改**重试 + 每次记录失败原因**。
  #   理由：五轮实测里同一键既有 rc=0/576B（读到）也有 rc=1/30B（当时不存在）⇒ 可读性是**时机**问题，
  #   正确做法是"在可读的时刻读它"。
  #   每轮三元组落 DiagTries：a=次数 rc=返回码 len=输出字节 parsed=解析出的值数 netErr=.NET 是否抛异常。
  #   判读：rc=1 且 len≈30 ⇒ 那一刻键真的不在；rc=0 且 len>0 但 parsed=0 ⇒ 解析坏了（才是 bug）。
  $o = @{}
  $sub = $k -replace "^HKLM:", ""
  $p = $k -replace "^HKLM:", "HKLM"
  $tries = @()
  $netErr = 0
  for ($a = 1; $a -le 8; $a++) {
    $o = @{}
    $netErr = 0
    try {
      $rk = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($sub, $false)
      if ($rk -ne $null) {
        foreach ($n in $rk.GetValueNames()) {
          $o[$n] = $rk.GetValue($n, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        }
        $rk.Close()
      }
    } catch { $netErr = 1 }
    if ($o.Count -gt 0) { $tries += ("a=" + $a + " net=ok n=" + $o.Count); $script:DiagSrc = "net"; $script:DiagRegRc = 0; $script:DiagRegOutLen = -1; break }
    $rc = -99; $len = -1; $parsed = 0
    $r = $null
    try { $r = Native "reg.exe" @("query", $p) 20000 } catch { }
    if ($r) {
      $rc = [int]$r.rc
      $txt = ""
      if ($r.out -is [array]) { $txt = ($r.out -join [char]10) } else { $txt = [string]$r.out }
      $len = $txt.Length
      foreach ($ln in $txt.Split([char]10)) {
        $t = $ln.TrimEnd([char]13)
        if ($t -match '^\s{2,}(\S+)\s+(REG_[A-Z_]+)\s+(.*)$') {
          $n = $Matches[1]; $ty = $Matches[2]; $v = $Matches[3]
          if ($ty -eq "REG_DWORD") { try { $o[$n] = [int][Convert]::ToInt64($v, 16) } catch { $o[$n] = $v } }
          else { $o[$n] = $v }
        }
      }
      $parsed = $o.Count
      $script:DiagRegRc = $rc
      $script:DiagRegOutLen = $len
    }
    $tries += ("a=" + $a + " rc=" + $rc + " len=" + $len + " parsed=" + $parsed + " netErr=" + $netErr)
    if ($o.Count -gt 0) { $script:DiagSrc = "reg"; break }
    Start-Sleep -Milliseconds 1500
  }
  if ($o.Count -eq 0) {
    if ($netErr -eq 1) { $script:DiagSrc = "neterr" } else { $script:DiagSrc = "none" }
  }
  $script:DiagTries = ($tries -join " | ")
  return $o
}
function Diag([string]$k) {
  # ★2026-11-16（环境修复）：原来是「每个值各走一次 Get-ItemProperty -Path -Name」。
  #   diag 键现在有 337 个值 ⇒ TCG 客机实测约 17 s/次；而 p8 的挂载等待循环每轮读整键、
  #   最多 90 轮 ⇒ 单这一处就吃掉 33 min，把 2700 s 的整轮预算耗尽 —— 这正是 2026-11-15
  #   之后每轮「2700 s 收不到上报」的直接来源（时间线见 GATE-ROSTER §2.56）。
  #   改为取一次 RegistryKey 后逐名 GetValue：读到的值完全一致（DWORD/SZ/多字符串同口径），
  #   只是不再为每个值重开一次键。这是量具的代价，不是判据口径。
  $o = @{}
  try {
    $key = Get-Item -Path $k -ErrorAction Stop
    foreach ($n in $key.GetValueNames()) {
      $o[$n] = $key.GetValue($n, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    }
  } catch { }
  # ★2026-12-01：provider 读空时改走 reg.exe 兜底（同一键上面已实测可读，纯量具修复）
  if ($o.Count -eq 0) {
    $script:DiagEmptyN = [int]$script:DiagEmptyN + 1
    try { $o = DiagViaReg $k } catch { }
    if ($o.Count -gt 0) { $script:DiagRegFallbackN = [int]$script:DiagRegFallbackN + 1 }
  }
  return $o
}
function Dp([string[]]$lines, [int]$SettleSec = 0) {
  $f = "$DIR\dp.txt"
  $lines | Out-File -FilePath $f -Encoding ascii
  # ★v29（任务安排）：两个进门键 —— 下一轮就能分清卡在"写文件"还是"等进程"。
  #   dp_write_done  在 Out-File 之后（若卡死时最后一行是它 ⇒ 卡在 Native 里）
  #   dp_call_done   在 Native 返回后（带 el_ms/to/killed，正常路径可据此看每步耗时）
  HB ("dp_write_done f=" + $f + " n=" + @($lines).Count)
  # ★第⑴轮：diskpart 必须有硬上界（60 s）——卷被卡住时它就是第一个永不返回的进程。
  # ★v22：超时会由 RunCap 真的杀整棵进程树；killed/killfail/el_ms 一并返回，HB 里可见。
  # ★v29：Native 内部已改成「计时器 + 轮询 HasExited」，不再依赖 WaitForExit(ms) 的语义。
  # ★v62/v63：attach 路径传 SettleSec（默认 30）；**WantOut=0** —— diskpart 的输出从没被用作判据，
  #   rc + 后续 verified/volfs 就够，少读两个文件就少一次冻的机会。
  $r = RunCap "diskpart.exe" @("/s", $f) 60000 $SettleSec 0
  HB ("dp_call_done rc=" + $r.rc + " to=" + [string]$r.to + " killed=" + [string]$r.killed + " el=" + $r.el_ms + "ms settle=" + $SettleSec)
  if ($r.to -and $r.killed) { W ("diskpart 超时 ⇒ 已杀进程树（killfail=" + [string]$r.killfail + " el=" + $r.el_ms + "ms）") }
  return $r
}
# 挂载机制二：经计划任务以 SYSTEM 最高权限跑 diskpart。
# 起因：agent 自脱壳（WMI→session 0）后令牌受限，直接 diskpart attach 报「客户端没有所需的特权」
#       （rc=0x80070057）。任务宿主进程由计划任务服务以未受限 SYSTEM 令牌创建，故作为回退。
function DpTask([string[]]$lines, [string]$tag) {
  $dpf = "$DIR\dp_$tag.txt"; $outf = "$DIR\dp_$tag.out"; $cf = "$DIR\dp_$tag.cmd"; $tn = "stfs_$tag"
  $lines | Out-File -FilePath $dpf -Encoding ascii
  if (Test-Path $outf) { Remove-Item $outf -Force }
  @("diskpart.exe /s $dpf > $outf 2>&1", "echo rc=%errorlevel% >> $outf") | Out-File -FilePath $cf -Encoding ascii
  try {
    $act = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\cmd.exe" -Argument ('/c ' + $cf)
    $prn = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
    $trg = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(45)
    Register-ScheduledTask -TaskName $tn -Action $act -Principal $prn -Trigger $trg -Force | Out-Null
    Start-ScheduledTask -TaskName $tn
  } catch { }
  $txt = ""; $rc = $null
  for ($i = 0; $i -lt 24; $i++) {
    Start-Sleep -Milliseconds 2500
    if (Test-Path $outf) {
      $txt = (Get-Content $outf -Raw)
      if ($txt -match "rc=(-?\d+)") { $rc = [int]$Matches[1]; break }
    }
  }
  try { Stop-ScheduledTask -TaskName $tn -ErrorAction SilentlyContinue } catch { }
  try { Unregister-ScheduledTask -TaskName $tn -Confirm:$false | Out-Null } catch { }
  if ($null -eq $rc) {
    # ★第⑴轮：到点即止损 —— 结束任务并把可能仍卡在 diskpart 里的进程杀掉
    #   （否则它一直撞着卷，后续每个机制都会跟着挂）。
    try { Get-Process diskpart -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue } catch { }
    return @{ rc = 124; out = ("任务超时（60 s 无结果） || " + $txt).Trim(); to = $true }
  }
  return @{ rc = $rc; out = ($txt | Out-String).Trim(); to = $false }
}
# 机制三：Mount-DiskImage（Storage 模块，另一条 API 路径）
function ImgAttached([string]$vhd) { try { return [bool](Get-DiskImage -ImagePath $vhd -ErrorAction Stop).Attached } catch { return $null } }
function Clip([string]$s, [int]$n) { $t = ($s | Out-String).Trim(); if ($t.Length -gt $n) { return $t.Substring(0, $n) + "…(截断)" }; return $t }
function AttachVhd([string]$vhd) {
  # ★第㉓轮（B6 d26 根因，判据不变）：机制次序改为 **Mount-DiskImage 优先**，diskpart/VDS 只在它失败时才用。
  #   现场：d25/d26 每轮都在 p4 的 diskpart detach 上拿到 E_INVALIDARG(0x80070057)、介质仍被占
  #   ⇒ 走「强制下线 + 再 attach」⇒ 同一个 VHD 被附加两份 ⇒ vds.exe 在 IopParseDevice 里对同一个
  #   VPB 二次解引用 ⇒ 0x13A FREED_POOL_TAG=Vpb_（整机蓝屏，该轮全部证据丢失）。
  #   vhdmp 通道与 Dismount-DiskImage 成对，且闸门自身的能力探测已证明可用（p5.5 caps.probe.mountimage=0）。
  # 幂等：先看真值，已附加就绝不重复附加（双份附加正是蓝屏的入口）。
  $st0 = ImgAttached $vhd
  if ($st0 -eq $true) { return @{ rc = 0; out = "本就已附加（跳过附加动作）"; how = "already"; to = $false; verified = $true } }
  # ★v19（2026-11-20 任务安排）：**所有 attach 统一到 diskpart(VDS) 优先**。
  #   r48 已判定：挂死就在 Mount-DiskImage（Storage/WMI + vhdmp）那条路（pos 换 diskpart 后整轮跑完）；
  #   而 neg2/neg3 这一处调用点还在用旧次序（mount-diskimage 优先）⇒ 下一轮仍可能挂在它们身上。
  #   纪律不变：任一机制 rc=0 就停手、绝不叠加第二个机制（双份附加曾导致 0x13A）。
  $a = Dp @("select vdisk file=$vhd", "attach vdisk"); $a["how"] = "diskpart"
  if ($a.rc -eq 0) { $a["verified"] = ((ImgAttached $vhd) -ne $false); return $a }
  if ($a.to) { W ("attach: diskpart 超时 ⇒ 不再试其它机制（卷可能已被卡住）"); return $a }
  W ("attach: diskpart rc=" + $a.rc + " ⇒ 回退 Mount-DiskImage")
  $mi = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Mount-DiskImage -ImagePath  + $vhd +  -ErrorAction Stop")) 60000
  if ($mi.to) { W "attach: mount-diskimage 超时 ⇒ 不再叠加其它机制"; return @{ rc = $mi.rc; how = "none"; to = $true; out = "mount-diskimage 超时（60 s）" } }
  if ($mi.rc -eq 0) { return @{ rc = 0; out = $mi.out; how = "mount-diskimage"; to = $false; verified = ((ImgAttached $vhd) -ne $false) } }
  $b = DpTask @("select vdisk file=$vhd", "attach vdisk") "att"; $b["how"] = "task"
  if ($b.rc -eq 0) { $b["verified"] = ((ImgAttached $vhd) -ne $false); return $b }
  $fr = $a.rc; if ($fr -eq 0) { $fr = -1 }
  return @{ rc = $fr; how = "none"; to = $false; out = ("mount-diskimage: " + (Clip $mi.out 200) + " || diskpart: " + $a.out + " || 任务: " + $b.out) }
}
# ★2026-11-19（设计批准，件 12 同轮发车）：**带可见进度**的挂载。
#   起因（r28 现场）：死点 = AttachVhd（:1631 那条调用），而它内部对 Mount-DiskImage 有 60 s 上界
#   （RunCap → [StfsRun]::Run 60000），这个上界**没生效** —— 17 分钟没有下一条心跳。
#   所以不是"挂载慢"，而是"计时 / 进程创建 / 等待"整条路径被卡住。
#   本函数语义与 AttachVhd 首机制一致（Mount-DiskImage 优先、成功即停手、绝不叠加第二个机制），
#   只多两件事：
#     ① 每 5 s 一条 HB ⇒ 下次"无界等待"变成"看得见的等待"（能看出卡在第几秒）；
#     ② 上界到点后**本层主动打断子进程**并如实记 to=$true（不再等子进程自己返回）。
function AttachVhdProg([string]$vhd, [int]$capSec = 180, [int]$Force = 0) {
  $st0 = ImgAttached $vhd
  if ($st0 -eq $true) { return @{ rc = 0; out = "本就已附加（跳过附加动作）"; how = "already"; to = $false; verified = $true } }
  # ★v18（2026-11-20 任务安排）：**把附加机制的主次序反过来** —— 先 diskpart（VDS 路径），
  #   再 Mount-DiskImage（Storage 管理模块 / WMI + vhdmp）。
  #   理由（r43/r46/r47 三次现场）：三次挂死都发生在 Mount-DiskImage 这条路上，
  #   而且形态是「子进程活着、img_attached 始终 0、随后整个 VM 静默」⇒ 客机内核在 Storage/WMI 那条路径死锁。
  #   diskpart 走 VDS，是**另一条内核路径** ⇒ 最便宜的一次「换门」。
  #   不动产品、不动判据；只换机制次序 + 加看门狗。
  # ★v40（任务安排，2026-11-21）：**主次对调** —— 先 Mount-DiskImage，diskpart 作回退。
  #   依据（量出来的，不是猜）：
  #     · 今天三次卡死（r68/r69/r74）**全部**在 diskpart 那条路：rt_spawned 之后循环一次没进、20 分钟零心跳；
  #     · Mount-DiskImage 的挂死是 r46/r47 —— 那时代理还没有 v22（真杀进程树）和 v36（Get-Process 轮询）；
  #     · 现在两条路都有有界看门狗 ⇒ 先试 MDI 的代价最多 90 s，失败再走 diskpart。
  #   机制上的理由：diskpart 是**有状态的控制台程序**（读脚本、可能要交互确认），无交互会话里更容易挂；
  #   Mount-DiskImage 走 VDS API、无控制台。
  #   ★v43（任务安排，2026-11-21）：**attach 路径上不读任何本地文件、不查进程、不调 RunCap**。
  #   现场（19:42:36）：rt_exited 之后 14 分钟零心跳、/hb 冻结 787 —— 下一条正是 rt_files（读 out/err/rc）。
  #   今晚第 6 次同形，规律一句话：
  #     **存储栈忙碌时，客机上任何本地 I/O 都会挂**（WMI / 进程查询 / 文件读取 全中），
  #     而 HTTP POST（HB）始终通（网络栈不受存储栈影响）。
  #   ⇒ attach 前后那段"存储栈最忙"的窗口里，**除了发心跳，什么都别做**。
  #   本段因此完全不做：不读 out/err/rc（不调 RunCap）、不查进程（无 Get-Process 轮询）。
  #   成功判据只有一条：**Get-DiskImage 说已附加**；超时判据只有一条：**我们自己的计时器**。
  #   rc 记 -3 + src=skipped；需要 out/err 内容时放到挂载之后的诊断段去读。
  $mdiCmd = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command Mount-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop"
  $mdiSw = [Diagnostics.Stopwatch]::StartNew()
  # ★v60（任务安排，2026-11-22）：**这一句曾把 p4 也一起跳过了** ——
  #   p4 调的也是 AttachVhdProg，而它进门就 return "preattach 跳过" ⇒ 介质从头到尾没附加过。
  #   现场证据：preattach={rc:0, el_s:1, out:"(v47：preattach=1，p8 不附加)"} —— 1 秒 + p8 的文案，
  #   而真附加要 4~5 s；r96 的 disks dump 里只有系统盘 ⇒ 前提是假的。
  #   ⇒ 只有 **p4 显式传 -Force 1** 才真正附加；p8 仍走"跳过"。
  # ★v72：**三行自证之二** —— 每次进 AttachVhdProg 都无条件打入口状态（含将走哪条路）。
  HBX ("p8 v72 attach 入口: NO_ATTACH=" + [int]$script:NO_ATTACH + " PREATTACH=" + [int]$script:PREATTACH + " ATTACH_MODE=" + $script:ATTACH_MODE + " force=" + $Force + " => " + $(if ($script:NO_ATTACH -eq 1) { "跳过(second-disk)" } elseif ($Force -eq 0 -and $script:PREATTACH -ge 1) { "跳过(preattach)" } elseif ($script:ATTACH_MODE -ne "mdi") { "diskpart 优先" } else { "MDI 优先" }))
  # ★v71：Plan B 第 2 步 —— 介质是 qemu 第二块盘（开机即存在）⇒ 绝不做 attach。
  if ($script:NO_ATTACH -eq 1) {
    HBX ("p8 v71 no_attach=1 ⇒ 跳过 attach（介质是开机就存在的第二块盘）；直接进 volfs")
    return @{ rc = 0; to = $false; out = "(v71：no_attach=1，不做 attach)"
              how = "second-disk"; verified = $true; attached = "second-disk"; el_s = 0
              src = "no_attach"; killed = $false; killfail = $false }
  }
  if ((-not $Force) -and ($script:PREATTACH -ge 1)) {   # ★v51：分档 1/2/3 都算 preattach
    # ★v47：preattach 模式 ⇒ 介质在 p4 已附加好，**p8 不再附加**（绕开危险窗口）。
    HBX ("p8 v47 preattach=1 ⇒ 跳过 p8 附加（介质已在 p4）；直接进 volfs")
    $mdi = @{ rc = 0; to = $false; out = "(v47：preattach=1，p8 不附加)"
              how = "preattach"; verified = $true; attached = "preattach"; el_s = 0
              src = "preattach"; killed = $false; killfail = $false }
    return $mdi
  }
  # ★v54（任务安排，2026-11-22）：**attach 换回 diskpart 优先**（默认）。数据说话：
  #   MDI 在这台 TCG 客机上会稳定冻在 45~55 s（r78=52s / r79=40s / r90=40s / r91=45s，连纯网络心跳都停）
  #   ⇒ 冻结发生在**内核里**，用户态怎么改都救不了；
  #   而 r70/r71 用 diskpart 在 p8 附加时 Mounted=1、volfs 有读数、整轮继续推进。
  #   diskpart 走 RunCap（无管道 v31 + rc 走文件 v35 + Get-Process 轮询 v36 + Hidden v37，四条都打磨过）。
  #   --attach mdi 可以切回旧顺序（保留作对照）。
  HBX ("p8 v61 AttachVhdProg 选路：attach_mode=" + $script:ATTACH_MODE + " force=" + $Force + " ⇒ " + $(if ($script:ATTACH_MODE -ne "mdi") { "先 diskpart" } else { "先 MDI" }))
  if ($script:ATTACH_MODE -ne "mdi") {
    $dpSw = [Diagnostics.Stopwatch]::StartNew()
    HB ("p8 v54 attach 主机制=diskpart（VDS，60 s 上界；mode=" + $script:ATTACH_MODE + "）")
    $a0 = $null
    try { $a0 = Dp @("select vdisk file=$vhd", "attach vdisk") $script:ATTACH_SETTLE } catch { $a0 = @{ rc = -1; out = $_.Exception.Message; to = $true } }
    $a0El = [int]$dpSw.Elapsed.TotalSeconds
    $a0Ok = ($a0.rc -eq 0)
    if (-not $a0Ok) { try { $a0Ok = ((ImgAttached $vhd) -eq $true) } catch { $a0Ok = $false } }
    $a0["how"] = "diskpart"; $a0["el_s"] = $a0El; $a0["verified"] = $a0Ok
    HB ("p8 v54 diskpart attach rc=" + $a0.rc + " to=" + [bool]$a0.to + " el=" + $a0El + "s verified=" + $a0Ok + " out=" + (Clip $a0.out 160))
    if ($a0Ok) { $a0["attach_how"] = "diskpart"; return $a0 }
    HB "p8 v54 diskpart 未成功 ⇒ 回退 MDI（60 s）"
  }
  HBX ("p8 v45 attach 主机制=Mount-DiskImage（60 s 计时器；本段只用 HBX 纯网络心跳，不读文件、不查进程、不碰 WMI）")
  $mdiP = $null
  try { $mdiP = Start-Process -FilePath $ps -ArgumentList $mdiCmd -PassThru -WindowStyle Hidden }
  catch { HBX ("p8 v45 mdi spawn_fail: " + $_.Exception.Message) }
  if ($null -ne $mdiP) { HBX ("p8 v45 mdi spawned pid=" + $mdiP.Id) }
  # ★v44（任务安排，2026-11-21）：**等待段彻底不判**，只等固定 60 s。
  #   现场（12:23:44）：mdi wait 52s 之后 13 分钟零心跳、/hb 冻结 819
  #   ⇒ 卡在第 52 s 那次 Get-DiskImage 上（不是 Start-Process、也不是读文件）。
  #   规律至此完全闭合：**介质正在附着这个窗口里，客机本地 I/O 与 WMI 全部会挂**
  #     （文件读 r77 / 进程查询 r74-r75 / Get-CimInstance r68-r69 / Get-DiskImage 现在），
  #   而 **HTTP（HB）始终通** —— 它走网络栈，不碰存储栈。
  #   所以循环体里**没有任何 WMI / 文件 / 进程调用**，只发心跳 + sleep。
  #   60 s 后直接进 volfs 段（那里再 Get-Volume）—— 成败由**终局判据**判。
  #   为什么不是"放弃判据"：目标① 是"Get-Volume 报 StFS 且 dir 能进"；
  #   "VHD 有没有 Attached"只是中间手段，它已经三次卡死我们；
  #   而且 Attached=true 但卷不可用，对我们一样是失败 ⇒ 用终局判据替代，信息量并没有减少。
  $mdiLast = -5
  $mdiEl = 0
  while ($mdiEl -lt 60) {
    if (($mdiEl - $mdiLast) -ge 5) {
      $mdiLast = $mdiEl
      HBX ("p8 v45 mdi wait " + $mdiEl + "s / 60s（纯网络心跳 HBX；成败交给 volfs 终局判）")
    }
    Start-Sleep -Milliseconds 500
    $mdiEl = [int]$mdiSw.Elapsed.TotalSeconds
  }
  # ★v46（任务安排，2026-11-21）：**窗口的边界不在“循环结束”，而在“存储栈真正静下来”**。
  #   现场（21:36:59）：mdi wait 55s 之后 5 分钟零心跳 —— 60 s 到了、循环退出，
  #   而下一句是完整 HB（读日志尾巴 + 写日志 + 写 hb.txt + 锁文件）⇒ 在窗口尾上又挂了。
  #   所以：① 这句 done 也换 HBX；② 再加 settle 30 s（纯 HBX，不动任何本地 I/O）；
  #        ③ settle 之后才发第一条完整 HB，然后进 volfs 段。
  HBX ("p8 v46 mdi wait done el=" + $mdiEl + "s hbx_n=" + [int]$script:hbx_n + " ⇒ 进入 settle（30 s 纯 HBX）")
  $setSw = [Diagnostics.Stopwatch]::StartNew()
  $setLast = -5
  while ($setSw.Elapsed.TotalSeconds -lt 30) {
    $setEl = [int]$setSw.Elapsed.TotalSeconds
    if (($setEl - $setLast) -ge 5) {
      $setLast = $setEl
      HBX ("p8 v46 settle " + $setEl + "s / 30s（等存储栈静下来；只发 HBX）")
    }
    Start-Sleep -Milliseconds 500
  }
  HB ("p8 v46 settle done el=" + [int]$setSw.Elapsed.TotalSeconds + "s hbx_total=" + [int]$script:hbx_n + " ⇒ 第一条完整 HB，进入 volfs 段（attached=unknown）")
  $mdi = @{ rc = -3; to = $false
            out = "(v44：等待段不判 attached；成败由 volfs 终局判)"; how = "mdi-nopoll"
            verified = $null; attached = "unknown"; el_s = [int]$mdiSw.Elapsed.TotalSeconds
            src = "skipped"; killed = $false; killfail = $false }
  HB ("p8 v40 mdi rc=" + $mdi.rc + " to=" + [bool]$mdi.to + " killed=" + [bool]$mdi.killed + " el=" + $mdi["el_s"] + "s verified=" + [string]$mdi["verified"])
  # ★v44：等待段不判成败 ⇒ 不再据此回退 diskpart（否则等于又用 attached 当判据）。
  HB ("p8 v44 mdi 等待段结束 ⇒ 不判成败、不回退 diskpart；el=" + $mdi["el_s"] + "s")
  return $mdi
  # ---- 以下为 v44 之前的两段回退（不可达，保留作参考）----
  $a0 = Dp @("select vdisk file=$vhd", "attach vdisk")
  $a0["how"] = "diskpart"
  # ★v40：把两条路的读数一起带上（最终成功的那条 = attach_how）。
  $a0["mdi_rc"] = $mdi.rc; $a0["mdi_el"] = $mdi["el_s"]; $a0["mdi_killed"] = [bool]$mdi.killed
  if ($a0.rc -eq 0) {
    $a0["verified"] = ((ImgAttached $vhd) -ne $false)
    $a0["attach_how"] = "diskpart"
    HB ("p8 v40 diskpart 成功 rc=0 verified=" + [string]$a0["verified"] + "（mdi 曾失败 rc=" + $mdi.rc + "）")
    return $a0
  }
  HB ("p8 v40 diskpart 也失败 rc=" + $a0.rc + " to=" + [bool]$a0.to)
  # ★v40（维护者 明确要求）：**两段都失败 ⇒ 如实失败，不重试第三次**。
  #   注意：Mount-DiskImage 在函数开头已经试过一次（RunCap 版，90 s 有界）；
  #   下面那段老 MDI 代码（带 v15 diag 抓取）**保留但不可达**，仅作历史参考，不再执行。
  $a0["attach_how"] = "failed"
  W ("attach: 两段都失败（mdi rc=" + $mdi.rc + " / diskpart rc=" + $a0.rc + "）⇒ 如实记失败、不再叠加第三次")
  return $a0
  # ---- 以下为 v40 之前的 MDI 回退段（不可达，保留作参考）----
  $cmd = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command Mount-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop"
  $t0 = Get-Date
  $p = $null
  try { $p = Start-Process -FilePath $ps -ArgumentList $cmd -PassThru -WindowStyle Hidden }
  catch { return @{ rc = -1; out = ("Start-Process 失败：" + $_.Exception.Message); how = "spawn-fail"; to = $false; verified = $false } }
  $to = $false
  $last = -5
  $pollI = 0
  $imgOk = $false
  # ★v32（维护者 猜测 a 的防线）：原来的 while (-not 进程已退出) 把「判退出」放在**循环条件**里 ——
  #   一旦 HasExited 本身阻塞，循环进不去、看门狗也不会跑（那就是无界）。
  #   改成 while(true) + 循环体里 try 着问 HasExited，先到 90 s 看门狗就先杀掉。
  while ($true) {
    # ★v36：同样不读缓存对象 —— 用 Get-Process 每次新查（这里 pid 是那个 pwsh 子进程）。
    $alive3 = $null
    try { $alive3 = (@(Get-Process -Id $p.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $alive3 = $null }
    if ($null -eq $alive3) { $alive3 = $false }
    if (-not $alive3) { break }
    $el = [int]((Get-Date) - $t0).TotalSeconds
    if (($el - $last) -ge 5) {
      $last = $el
      HB ("p8 attach wait " + $el + "s（Mount-DiskImage 未返回）")
      # ★v15（2026-11-20 设计批准）：**等待期间把 diag 抓走** —— 崩前最后一次轮询就是现场。
      #   为什么必须在这里：attach 期间主进程一直被这个循环占着，原来只打 HB、从不取 diag；
      #   而崩点就在这段里 ⇒ 之前所有"崩因键"都拿不到（PoolBuf* / VpbFree* 都是这么消失的）。
      #   纪律：**只读** diag（reg 查询），绝不碰驱动状态、绝不影响子进程；每 5 s 一份，上限与 attach 上界一致。
      try {
        $dp = Diag $KD
        if ($null -ne $dp -and @($dp.Keys).Count -gt 0) {
          try {
          # ★v15（维护者 硬要求）：六个摘要键必须逐条出现（有就写值，没有写 <缺失>）。
          $sum = [ordered]@{}
          foreach ($sk in @('PoolBufN', 'PoolBufFreeN', 'PoolBufLeakN', 'MountTry', 'Mounted', 'StepTry')) {
            if ($dp.ContainsKey($sk) -and $null -ne $dp[$sk]) { $sum[$sk] = $dp[$sk] } else { $sum[$sk] = '<缺失>' }
          }
          try {
            Post ("diag-poll-" + $pollI) (@{ i = $pollI; el = $el; at = (Get-Date).ToString("HH:mm:ss"); n = @($dp.Keys).Count; sum = $sum; diag = $dp } | ConvertTo-Json -Depth 6)
          } catch { }
          } catch { }
          HB ("p8 v15 diag-poll i=" + $pollI + " el=" + $el + "s n=" + @($dp.Keys).Count + " PoolBufN=" + [string]$sum["PoolBufN"] + " FreeN=" + [string]$sum["PoolBufFreeN"] + " LeakN=" + [string]$sum["PoolBufLeakN"] + " MountTry=" + [string]$sum["MountTry"] + " Mounted=" + [string]$sum["Mounted"] + " StepTry=" + [string]$sum["StepTry"])
        }
        # ★v17（2026-11-20 任务安排）：每 10 s 加两条**侧别判定** ——
        #   ① 子进程还活着吗（Get-Process -Id）：活着 ⇒ host 侧卡在 Mount-DiskImage；
        #   ② 介质到底附加了没有（Get-DiskImage）：已附加但没返回 ⇒ 卷/驱动那一侧。
        #   两者都只读、不改状态；和 poll 一起 Post，挂死也能看到最后一帧。
        #   这是把「我们的问题」和「上游（nt/MountMgr/VHD）的问题」一刀切开的唯一便宜办法。
        if (($pollI % 2) -eq 0) {
          $alive = -9; $imgst = -9
          try { if (Get-Process -Id $p.Id -ErrorAction SilentlyContinue) { $alive = 1 } else { $alive = 0 } } catch { $alive = -1 }
          try { if ((Get-DiskImage -ImagePath $vhd -ErrorAction Stop).Attached) { $imgst = 1 } else { $imgst = 0 } } catch { $imgst = -1 }
          if ($imgst -eq 1) { $imgOk = $true }
          try {
            Post ("attach-probe-" + $pollI) (@{ i = $pollI; el = $el; at = (Get-Date).ToString("HH:mm:ss"); pid = $p.Id; child_alive = $alive; img_attached = $imgst } | ConvertTo-Json -Compress)
          } catch { }
          HB ("p8 v17 attach-probe i=" + $pollI + " el=" + $el + "s child_alive=" + $alive + " img_attached=" + $imgst + " pid=" + $p.Id)
          # ★v18 看门狗（设计要求）：子进程还活着、但介质 **90 s 仍未附加** ⇒ 直接 Kill 并如实记超时。
          #   为什么不等 180 s：r43/r46/r47 的形态是「VM 先死」，等到 180 s 时整机已经不响应了，
          #   连“失败”都记不下来。90 s 足够正常附加（正常 40~60 s），又能在整机死前抢回控制权。
          if (($el -ge 90) -and (-not $imgOk)) {
            # ★v22：看门狗也改成**杀整棵树**（taskkill /T /F），并把 killed 事实带进返回值。
            try {
              $psi = New-Object System.Diagnostics.ProcessStartInfo "taskkill.exe", ("/T /F /PID " + $p.Id)
              $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
              $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
              $tk = [System.Diagnostics.Process]::Start($psi)
              # ★v41（任务安排）：**不再对 Process 对象调 WaitForExit/ExitCode**（这个宿主上“调用即挂”）。
              #   改为 Get-Process 每次新查；taskkill 的“成功与否”改用 p 是否还活着来判（见下）。
              if ($tk) {
                $tkSw2 = [Diagnostics.Stopwatch]::StartNew()
                while ($tkSw2.ElapsedMilliseconds -lt 10000) {
                  $tkAlive2 = $null
                  try { $tkAlive2 = (@(Get-Process -Id $tk.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $tkAlive2 = $null }
                  if ($null -eq $tkAlive2) { $tkAlive2 = $false }
                  if (-not $tkAlive2) { break }
                  Start-Sleep -Milliseconds 250
                }
                try { $tk.Dispose() } catch { }
              }
            } catch { }
            # 与 v41 同口径：**成败只看"目标进程还在不在"**，不看 taskkill 的 ExitCode（那也是 Process 状态）。
            $kf = $false
            $targetAlive = $null
            try { $targetAlive = (@(Get-Process -Id $p.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $targetAlive = $null }
            if ($targetAlive -eq $true) { try { $p.Kill() } catch { } }
            try { $targetAlive = (@(Get-Process -Id $p.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $targetAlive = $null }
            if ($targetAlive -eq $true) { $kf = $true }
            HB ("p8 v22 看门狗：el=" + $el + "s 子进程仍活但 img_attached 始终 0 ⇒ 已杀进程树（killfail=" + [string]$kf + "），记 how=timeout-probe")
            return @{ rc = -2; out = ("watchdog: " + $el + " s 内 img_attached 始终 0（子进程仍活，已尝试杀整树）"); how = "timeout-probe"; to = $true; verified = $false; img_final = $imgst; killed = $true; killfail = $kf; el_s = $el }
          }
        }
        $pollI++
      } catch { }
    }
    if ($el -ge $capSec) { $to = $true; break }
    Start-Sleep -Milliseconds 500
  }
  if ($to) {
    $kf = $false
    try {
      $psi = New-Object System.Diagnostics.ProcessStartInfo "taskkill.exe", ("/T /F /PID " + $p.Id)
      $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
      $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
      $tk = [System.Diagnostics.Process]::Start($psi)
      # ★v41：同第一处 —— 不调 WaitForExit/ExitCode，改用 Get-Process 轮询 + "目标还在不在"判成败。
      if ($tk) {
        $tkSw3 = [Diagnostics.Stopwatch]::StartNew()
        while ($tkSw3.ElapsedMilliseconds -lt 10000) {
          $tkAlive3 = $null
          try { $tkAlive3 = (@(Get-Process -Id $tk.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $tkAlive3 = $null }
          if ($null -eq $tkAlive3) { $tkAlive3 = $false }
          if (-not $tkAlive3) { break }
          Start-Sleep -Milliseconds 250
        }
        try { $tk.Dispose() } catch { }
      }
    } catch { }
    try { $p.Kill() } catch { }
    $targetAlive2 = $null
    try { $targetAlive2 = (@(Get-Process -Id $p.Id -ErrorAction SilentlyContinue).Count -gt 0) } catch { $targetAlive2 = $null }
    if ($targetAlive2 -eq $true) { $kf = $true }
    HB ("p8 v22 attach timeout after " + $capSec + "s ⇒ 已杀进程树（killfail=" + [string]$kf + "）")
    return @{ rc = -1; out = ("Mount-DiskImage 超过 " + $capSec + " s 未返回（本层已杀进程树）"); how = "timeout-prog"; to = $true; verified = $false; killed = $true; killfail = $kf; el_s = $capSec }
  }
  # ★v41：**不从 Process 取 ExitCode**（同族会挂）。这里我们只关心"进程正常退出"，用一个我们自己的哨兵：
  #   由于 MDI 的成败已由 ImgAttached 判（上面 verified），rc 只是记录性字段 ⇒ 记 0 表示"进程已退出"。
  $rc = 0
  $elDone = [int]((Get-Date) - $t0).TotalSeconds
  HB ("p8 v41 attach done rc=0(no-process-exitcode) after " + $elDone + "s killed=0")
  if ($rc -eq 0) { return @{ rc = 0; out = "Mount-DiskImage ok"; how = "mount-diskimage-prog"; to = $false; verified = ((ImgAttached $vhd) -ne $false); killed = $false; el_s = $elDone } }
  return @{ rc = $rc; out = ("Mount-DiskImage rc=" + $rc); how = "mount-diskimage-prog"; to = $false; verified = $false; killed = $false; el_s = $elDone }
}

# ★第⑯轮新增：介质文件是否**真能独占打开为写**。
#   这是 PatchInPlace 的唯一前置条件，也是"摘干净了没有"的**事实**判据
#   （d18 现场：Get-DiskImage 的 Attached 与文件占用给出的答案并不一致，
#    真正拦住下一步写入的是后者失败）。
function TestWritable([string]$f) {
  # ★v25（任务安排，r56/r58 现场）：**先问「介质还附着吗」，再谈可写**。
  #   现场：p7 摘介质超时（rc=124 how=locked sec=273）之后，p8 的 patch 循环停在
  #   "patch 等可写 i=0" 再没有心跳 —— 因为 [IO.File]::Open 对一块**仍被存储栈持有的 VHD**
  #   会直接挂住（不是立刻失败）。于是"有界等待循环"被一个无界的 open 吃掉了。
  #   这一条只做一件事：附着中的文件**根本不去 open**，直接判不可写 ⇒ 循环才有界。
  if ($f -match '\.vhd$') {
    try { if ((Get-DiskImage -ImagePath $f -ErrorAction Stop).Attached) { return $false } } catch { }
  }
  try { $h = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::None); $h.Close(); return $true } catch { return $false }
}
function WaitFree([string]$f, [int]$sec) {
  for ($i = 0; $i -lt $sec; $i++) { if (TestWritable $f) { return $i }; Start-Sleep -Seconds 1 }
  return -1
}
function DetachVhd([string]$vhd, [bool]$allowOffline = $false) {
  # ★第㉓轮（B6 d26 根因，判据不变）：机制一改为 Dismount-DiskImage（与 Mount-DiskImage 成对；
  #   它内部先摘卷再摘盘，走的正是「卷已挂上」时的受支持通道），并**删除「强制下线」这一档**：
  #   d25/d26 实测该档之后同一个 VHD 被二次附加，随后 vds.exe 对同一个 VPB 二次释放 ⇒ 蓝屏。
  #   宁可如实记 locked（后续 PatchInPlace 有界重试 + 如实失败），也不把在挂的卷强拉下线。
  $st = ImgAttached $vhd
  if (($st -eq $false) -and (TestWritable $vhd)) { return @{ rc = 0; out = "本就未附加（跳过）"; how = "skip"; to = $false } }
  $dm = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Dismount-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop | Out-Null; 'ok' + [char]32")) 90000
  # ★v25（任务安排 ②）：等待窗口缩短 —— 实测 dismount 之后几乎立刻松手，20 s 是浪费；
  #   而"不松手"时多等也不会好（r58 现场 273 s 仍未松手）。宁可快失败、如实记。
  $w0 = WaitFree $vhd 8
  if ($w0 -ge 0) { return @{ rc = 0; out = ("dismount rc=" + $dm.rc + " : " + (Clip $dm.out 200)); how = "dismount-diskimage"; to = $false } }
  $a = Dp @("select vdisk file=$vhd", "detach vdisk")
  $wa = WaitFree $vhd 8
  if ($wa -ge 0) { return @{ rc = 0; out = ("diskpart rc=" + $a.rc); how = "diskpart"; to = $false } }
  # 「强制下线」这一档已整段删除（见函数头注释）：它是 d25/d26 二次附加的入口。
  $b = DpTask @("select vdisk file=$vhd", "detach vdisk") "det"
  $wb = WaitFree $vhd 5
  if ($wb -ge 0) { return @{ rc = 0; out = ("任务机制 rc=" + $b.rc); how = "task"; to = $false } }
  # ★v25（任务安排 ②）：如实失败 + 明确读数（detach_failed=1 / detach_still_attached），
  #   并把"后续需要可写的动作会跳过"写清楚 —— 不让下游再靠一个无界的 open 去发现这件事。
  $still = 0
  try { if ((Get-DiskImage -ImagePath $vhd -ErrorAction Stop).Attached) { $still = 1 } } catch { }
  W ("detach: 四种动作（dismount/diskpart/任务/等待）都没让介质松手 ⇒ 如实失败（detach_failed=1 still_attached=" + $still + "；后续可写动作将有界失败、无人无限等）")
  return @{ rc = $a.rc; out = ("dismount(rc=" + $dm.rc + "): " + (Clip $dm.out 160) + " || diskpart(rc=" + $a.rc + "): " + (Clip $a.out 200) + " || 任务(rc=" + $b.rc + " to=" + $b.to + ")"); how = "locked"; to = [bool]$b.to; locked = $true }
}
function ReadAt([string]$f, [long]$off, [int]$n) {
  # ★v7：只读若干字节 —— 用于"打完磁盘签名后**回读校验**"（维护者：回读必须进报告）。
  #   与 PatchInPlace 同纪律：有界、绝不抛出；失败返 $null，由调用方如实记。
  $h = $null
  try {
    $h = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    $h.Seek($off, [IO.SeekOrigin]::Begin) | Out-Null
    $b = New-Object byte[]([int]$n)
    $got = $h.Read($b, 0, [int]$n)
    if ($got -ne $n) { return $null }
    return $b
  } catch { return $null } finally { if ($h) { $h.Close() } }
}
function PatchInPlace([string]$f, [long]$off, [byte[]]$bytes) {
  # ★第⑯轮（d18 根因之二）：旧版在这里裸 [IO.File]::Open ⇒ 介质被占用时抛
  #   未处理 IOException ⇒ 整个 worker 当场死掉（exit 9），p1–p8 的全部证据随报告丢失，
  #   宿主只能等到 5400 s 超时、拿到的还是上一轮的 report.json ⇒ 一整轮 90 分钟白跑。
  #   现在：先**有界等待**可写（最多 120 s，每 2 s 探测一次并打心跳）；仍不可写就
  #   **如实失败** —— 返回 $null 并落一条 W，绝不抛出。调用点拿到 $null 会让相关判据
  #   自然偏红（判据只增不减：既不放宽也不新增）。
  # ★v25（任务安排）：等待改为**60 s/0.5 s 且有界**，并采三个读数（patch_try_n / patch_attached / patch_locked）。
  #   附着中就先试一次有界摘除；摘不掉就**不再等**（如实失败），绝不让 open 把循环挂住。
  $script:PATCH_TRY_N = 0
  $script:PATCH_ATTACHED = 0
  $script:PATCH_LOCKED = 0
  $script:PATCH_SKIP_DETACH_MOUNTED = 0
  try { if ((Get-DiskImage -ImagePath $f -ErrorAction Stop).Attached) { $script:PATCH_ATTACHED = 1 } } catch { }
  if ($script:PATCH_ATTACHED -eq 1) {
    # ★v26（任务安排，r58/r59 现场）：
    #   r58 在这条路上挂死（detach 273 s 失败 ⇒ patch 无界等）；
    #   r59 在同一条路上 0x7F double fault（栈在 CmpGetSymbolicLinkTarget 的池分配里）。
    #   两次都出事 ⇒ 结论是「这条路上做什么都会出事，正确做法是别走这条路」。
    #   所以：Mounted=1（卷仍挂在我们驱动上）时不摘、不 patch，直接如实认红；
    #   只有 Mounted=0（卷已摘、只剩盘附着）时才尝试有界摘除。
    #   判据不动：patch 成功才算过，我们只是不再火上浇油。
    $mo = ""
    try { $mo = [string](Diag $KD)["Mounted"] } catch { $mo = "" }
    # ★v27（任务安排的**收紧**，r60 现场）：判断方向必须保守 ——
    #   r60 实测到 "patch: 介质仍附着但 Mounted= ⇒ 做一次有界摘除"，即 **Mounted 键缺失/为空**，
    #   于是 v26 的 "Mounted -eq 1 才跳过" 没命中，又走了那条危险路。
    #   正确口径：**只有明确看到 Mounted=0（卷已摘、只剩盘附着）才允许摘**；
    #   1 / 空 / 缺失 一律跳过（"没观测到"不等于"没挂"——这正是我们反复踩的那条纪律）。
    if ($mo -ne "0") {
      $script:PATCH_SKIP_DETACH_MOUNTED = 1
      W ("patch: 介质仍附着 且 Mounted='" + $mo + "'（非明确 0）⇒ 跳过摘除与 patch（skip_detach_mounted=1 attached=" + $script:PATCH_ATTACHED + "）—— r58 挂死 / r59 0x7F 都在这条路上")
      return $null
    }
    HBN ("patch: 介质仍附着但 Mounted=" + $mo + " ⇒ 做一次有界摘除（60 s 上界）: " + $f)
    try { $dr = DetachVhd $f $false } catch { }
    try { if ((Get-DiskImage -ImagePath $f -ErrorAction Stop).Attached) { $script:PATCH_ATTACHED = 1 } else { $script:PATCH_ATTACHED = 0 } } catch { }
  }
  $h = $null
  for ($i = 0; $i -lt 120; $i++) {
    $script:PATCH_TRY_N = $i + 1
    if (TestWritable $f) {
      try { $h = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::None); break } catch { $h = $null }
    }
    if ($i % 20 -eq 0) { HBN ("patch 等可写 i=" + $i + " try_n=" + $script:PATCH_TRY_N + " attached=" + $script:PATCH_ATTACHED + " " + $f) }
    Start-Sleep -Milliseconds 500
  }
  if ($null -eq $h) {
    $script:PATCH_LOCKED = 1
    W ("patch: 60 s 内打不开 " + $f + " ⇒ 如实失败（patch_locked=1 try_n=" + $script:PATCH_TRY_N + " attached=" + $script:PATCH_ATTACHED + "）")
    return $null
  }
  $h.Seek($off, [IO.SeekOrigin]::Begin) | Out-Null
  $h.Write($bytes, 0, $bytes.Length)
  $h.Close()
  return (Hash $f)
}
# ★第⑲轮（B6 真机端到端·设备访问通道）：p8 的目录/读/文件信息/卷信息/负④ 全部改走 **kernel32 P/Invoke**。
#   现场（d22，2026-10-20）：`cmd.exe /c dir \?\GLOBALROOT\Device\StfsVolume1` 恒报「语法不正确」
#   （cmd 不接受 `\?\GLOBALROOT\` 前缀），`[IO.Directory]::GetFileSystemEntries` 报「参数错误」⇒ 两条通道
#   都测不出驱动能力，6 条目录判据 + 读/文件信息/负④ 全红，且 Hash 在设备路径上返回 $null 触发未处理异常。
#   宿主实测（同一套 P/Invoke）：FindFirstFileW/CreateFileW 对 `\?\GLOBALROOT\Device\...` **可用**
#   （卷根枚举 8 项、不存在的设备报 last=3、对文件报 last=267）⇒ 这才是能真正打到 IRP_MJ_DIRECTORY_CONTROL
#   的通道。判据一字未改：仍是「rc==0 且条目名逐项出现」/「写必须被拒且 HRESULT=0x80070013」。
$csDv = @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
public static class StfsDev {
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] static extern IntPtr FindFirstFileW(string p, IntPtr d);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool FindNextFileW(IntPtr h, IntPtr d);
  [DllImport("kernel32", SetLastError=true)] static extern bool FindClose(IntPtr h);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern IntPtr CreateFileW(string p, uint acc, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32", SetLastError=true)] static extern bool CloseHandle(IntPtr h);
  [StructLayout(LayoutKind.Sequential)] public struct LI { public long Lo; public long Hi; }
  [StructLayout(LayoutKind.Sequential)] public struct FT { public uint Lo, Hi; }
  [StructLayout(LayoutKind.Sequential)]
  public struct BH { public uint Attr; public FT CT, AT, WT; public uint VolSer, SizeHi, SizeLo, Links, IdxHi, IdxLo; }
  [DllImport("kernel32", SetLastError=true)] static extern bool GetFileSizeEx(IntPtr h, out LI sz);
  [DllImport("kernel32", SetLastError=true)] static extern bool GetFileInformationByHandle(IntPtr h, out BH bi);
  [DllImport("kernel32", SetLastError=true)] static extern bool ReadFile(IntPtr h, byte[] buf, uint n, out uint got, IntPtr ov);
  [DllImport("kernel32", SetLastError=true)] static extern bool WriteFile(IntPtr h, byte[] buf, uint n, out uint put, IntPtr ov);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool GetVolumeInformationW(string p, StringBuilder label, uint lcap, out uint ser, out uint mcl, out uint flags, StringBuilder fsname, uint fcap);
  /* ★ D37：GetVolumeInformationW 的两条**替补口径**（都还是"照实读"，不是编值）：
     kernel32 的按路径读法会先对卷根查 FileNameInformation 判"是不是根"，
     拿不到就转符号链接分支（ERROR_DIR_NOT_ROOT 144）。驱动侧已按 NTFS 语义
     让卷根名字以反斜杠收尾；这里再留两条独立的真读通路，任一条成功都算读到。 */
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern bool GetVolumeInformationByHandleW(IntPtr h, StringBuilder label, uint lcap, out uint ser, out uint mcl, out uint flags, StringBuilder fsname, uint fcap);
  [DllImport("ntdll")]
  static extern int NtQueryVolumeInformationFile(IntPtr h, byte[] iosb, byte[] buf, int len, int cls);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CreateDirectoryW(string p, IntPtr sa);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] static extern bool CopyFileW(string a, string b, bool fail);
  public static int Last;
  const uint GR = 0x80000000u, GA = 0x80u, SW = 1u, SO = 2u, SX = 4u;
  const uint OP = 3u, CR = 2u, FLB = 0x02000000u, FLN = 0x80u;
  static IntPtr Open(string p, uint acc, uint disp, uint flags) {
    IntPtr h = CreateFileW(p, acc, SW|SO|SX, IntPtr.Zero, disp, flags, IntPtr.Zero);
    Last = (h == (IntPtr)(-1)) ? Marshal.GetLastWin32Error() : 0; return h; }
  public static string[] Ls(string dir) {
    List<string> res = new List<string>();
    IntPtr buf = Marshal.AllocHGlobal(1024);
    try {
      string pat = dir.TrimEnd((char)92) + (char)92 + "*";
      IntPtr h = FindFirstFileW(pat, buf);
      if (h == (IntPtr)(-1)) { Last = Marshal.GetLastWin32Error(); return new string[0]; }
      try { do {
        string nm = Marshal.PtrToStringUni(IntPtr.Add(buf, 44));
        int attr = Marshal.ReadInt32(buf, 0);
        uint hi = (uint)Marshal.ReadInt32(buf, 28); uint lo = (uint)Marshal.ReadInt32(buf, 32);
        res.Add(nm + "|" + attr + "|" + (((long)hi << 32) | lo));
      } while (FindNextFileW(h, buf)); } finally { FindClose(h); }
    } finally { Marshal.FreeHGlobal(buf); }
    Last = 0; return res.ToArray(); }
  public static byte[] Read(string p) {
    IntPtr h = Open(p, GR|GA, OP, FLN); if (h == (IntPtr)(-1)) return null;
    try { LI sz; if (!GetFileSizeEx(h, out sz)) { Last = Marshal.GetLastWin32Error(); return null; }
      if (sz.Hi != 0 || sz.Lo < 0 || sz.Lo > 67108864L) { Last = -2; return null; }
      int n = (int)sz.Lo; byte[] buf = new byte[n]; int off = 0;
      while (off < n) { uint want = (uint)(n - off); byte[] tmp = new byte[(int)want]; uint got;
        if (!ReadFile(h, tmp, want, out got, IntPtr.Zero)) { Last = Marshal.GetLastWin32Error(); return null; }
        if (got == 0u) break; Array.Copy(tmp, 0, buf, off, (int)got); off += (int)got; }
      if (off != n) { Last = -3; return null; } return buf; } finally { CloseHandle(h); } }
  public static string Stat(string p) {
    IntPtr h = Open(p, GA|GR, OP, FLB|FLN); if (h == (IntPtr)(-1)) return "ERR " + Last;
    try { BH bi; if (!GetFileInformationByHandle(h, out bi)) { Last = Marshal.GetLastWin32Error(); return "ERR " + Last; }
      long sz = ((long)bi.SizeHi << 32) | bi.SizeLo;
      return sz + "|" + bi.Attr + "|" + bi.CT.Hi + "|" + bi.WT.Hi; } finally { CloseHandle(h); } }
  /* 卷标怎么读到的：gvi = GetVolumeInformationW（按路径）；
     gvibh = GetVolumeInformationByHandleW（先开句柄再按句柄问）；
     ntq = NtQueryVolumeInformationFile(FileFsVolumeInformation) 直读；
     err = 三条都失败（Last/How 留现场）。 */
  public static string How;
  public static string Vol(string p) {
    StringBuilder lb = new StringBuilder(300); StringBuilder fs = new StringBuilder(64); uint ser, mcl, fl;
    if (GetVolumeInformationW(p, lb, 300, out ser, out mcl, out fl, fs, 64)) {
      Last = 0; How = "gvi"; return lb.ToString() + "|" + fs.ToString() + "|" + ser.ToString("X8"); }
    int e1 = Marshal.GetLastWin32Error();
    IntPtr h = Open(p, 0x100000u, OP, FLB);   /* SYNCHRONIZE + FILE_FLAG_BACKUP_SEMANTICS（卷根是目录对象） */
    if (h != (IntPtr)(-1)) {
      try {
        lb = new StringBuilder(300); fs = new StringBuilder(64);
        if (GetVolumeInformationByHandleW(h, lb, 300, out ser, out mcl, out fl, fs, 64)) {
          Last = 0; How = "gvibh"; return lb.ToString() + "|" + fs.ToString() + "|" + ser.ToString("X8"); }
        int e2 = Marshal.GetLastWin32Error();
        byte[] ib = new byte[16]; byte[] vb = new byte[1024];
        int st = NtQueryVolumeInformationFile(h, ib, vb, 1024, 1);
        if (st == 0) {
          int lbl = (int)BitConverter.ToUInt32(vb, 12);       /* FILE_FS_VOLUME_INFORMATION::VolumeLabelLength */
          if (lbl < 0 || lbl > 1024 - 18) { lbl = 0; }
          string s = Encoding.Unicode.GetString(vb, 18, lbl); /* 卷标 WCHAR[] 紧随 SupportsObjects（偏移 18） */
          uint sn = BitConverter.ToUInt32(vb, 8);
          Last = 0; How = "ntq"; return s + "||" + sn.ToString("X8"); }
        Last = e2; How = "err"; return "ERR " + e2;
      } finally { CloseHandle(h); }
    }
    Last = e1; How = "err"; return "ERR " + e1; }
  public static bool WriteText(string p, string s) {
    IntPtr h = Open(p, GR|GA, CR, FLN); if (h == (IntPtr)(-1)) return false;
    try { byte[] b = Encoding.ASCII.GetBytes(s); uint put;
      if (!WriteFile(h, b, (uint)b.Length, out put, IntPtr.Zero)) { Last = Marshal.GetLastWin32Error(); return false; }
      Last = 0; return true; } finally { CloseHandle(h); } }
  public static bool MkDir(string p) { bool r = CreateDirectoryW(p, IntPtr.Zero); Last = r ? 0 : Marshal.GetLastWin32Error(); return r; }
  public static bool Copy(string a, string b) { bool r = CopyFileW(a, b, false); Last = r ? 0 : Marshal.GetLastWin32Error(); return r; }
}
'@
$script:DvOk = $false
$script:DvErr = ""
function EnsureDv() {
  if ($script:DvOk) { return $true }
  try {
    if ($null -eq ("StfsDev" -as [type])) { Add-Type -TypeDefinition $csDv -Language CSharp -ErrorAction Stop | Out-Null }
    $script:DvOk = $true
  } catch { $script:DvOk = $false; $script:DvErr = $_.Exception.Message; W ("Dv: Add-Type 失败 ⇒ 回退旧通道（判据将偏红）：" + (Clip $script:DvErr 200)) }
  return $script:DvOk
}

function DevList() {
  # ★第⑲轮：设备名存在性改由 P/Invoke 判（FindFirstFileW 打开目录本身 = 一次 IRP_MJ_CREATE）。
  #   旧通道 `cmd /c dir` 对 GLOBALROOT 前缀恒失败 ⇒ DevList 一直为空，只能靠 DevSeq 兜底。
  if (EnsureDv) {
    $r = @()
    foreach ($i in 0..15) {
      $p = "\\?\GLOBALROOT\Device\StfsVolume$i"
      try { [StfsDev]::Ls($p) | Out-Null; if ([StfsDev]::Last -eq 0) { $r += $i } } catch { }
    }
    return $r
  }
  $r = @()
  foreach ($i in 0..15) {
    $p = "\\?\GLOBALROOT\Device\StfsVolume$i"
    # ★第⑴轮：每个设备名各 8 s 上界（卡死时 16 个路径也不能把整轮拖死）。
    $d = Native "cmd.exe" @("/c", "dir $p") 8000
    if ($d.rc -eq 0) { $r += $i }
  }
  return $r
}

function DevScan([int[]]$idx) {
  # ★第⑰轮（B6 取证）：DevList 只用 cmd dir 一条路；d17–d20 六次运行里它**一次都没成功过**，
  #   于是「设备名根本不存在」与「dir 这条路卡住/被拒」分不开。这里给每个候选名再加一条
  #   **有硬上界**的独立探针：.NET 目录枚举放到子进程里跑（卡住只死子进程，杀得掉）。
  #   结果只写进报告（$R.pos.devscan），**不参与任何判定**。
  #   探针脚本先落盘再用 -File 调用：设备名里带 \ 与 ?，走 -Command 时内层引号会被命令行
  #   解析吃掉（本机实测：内层脚本拿到的是残破文本）⇒ 用文件 + $args 彻底避开引号问题。
  $r = @{}
  $probe = "$DIR\devscan.ps1"
  try {
    $body = @'
try {
  $e = [IO.Directory]::GetFileSystemEntries($args[0])
  "n=" + $e.Count + "|" + (($e | Select-Object -First 2) -join ",")
} catch {
  "ex hr=" + $_.Exception.HResult + " " + $_.Exception.Message
}
'@
    $body | Out-File -FilePath $probe -Encoding utf8
  } catch { W ("devscan 探针脚本写不出：" + $_.Exception.Message) }
  foreach ($i in $idx) {
    $p = "\\?\GLOBALROOT\Device\StfsVolume" + [string]$i
    $cmd = Native "cmd.exe" @("/c", "dir $p") 6000
    $dot = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", $probe, $p) 15000
    $dvl = -1
    if (EnsureDv) { try { [StfsDev]::Ls($p) | Out-Null; $dvl = [int][StfsDev]::Last } catch { } }
    $r["$i"] = @{ cmd_rc = $cmd.rc; cmd_to = [bool]$cmd.to; cmd_out = (Clip $cmd.out 240); dot_rc = $dot.rc; dot_to = [bool]$dot.to; dot_out = (Clip $dot.out 240); dv_last = $dvl }
    HBN ("devscan " + $i + " cmd_rc=" + $cmd.rc + " dot=" + (Clip $dot.out 120))
  }
  return $r
}
# ---- 心跳：宿主侧 hits.txt 里能看到每一步的时间戳；含可用内存（定位资源枯竭） ----
function HBT() {
  # 心跳带日志尾巴：宿主侧只把 POST /report/hb 原文落盘、从不参与判定，
  # 故这里附上日志尾巴就能让宿主**实时**看到访客走到哪一步（B6 排查用，零判据影响）。
  try {
    if (Test-Path $LOG) {
      $t = (Get-Content $LOG -Raw -ErrorAction SilentlyContinue)
      if ($t) { $t = $t.TrimEnd(); if ($t.Length -gt 3000) { return "…" + $t.Substring($t.Length - 3000) }; return $t }
    }
  } catch { }
  return ""
}
function HBP([string]$s) {
  try {
    if ($script:trail.Count -gt 0) { $s = $s + "`n[trail]`n" + ($script:trail -join "`n") }
    $s | Out-File -FilePath "$DIR\hb.txt" -Encoding utf8
    # ★v38（任务安排 ③）：心跳上界 20 s ⇒ **10 s**（心跳是"还活着"的信号，10 s 收不到就该被看见）；
    #   并把管道收尾（| Out-Null）换成重定向到 $null —— 避免"等管道关闭"这一类收尾阻塞
    #   （与今晚第 5/6 条纪律同源：能不改管道就不改）。
    & curl.exe -s -m 10 --max-time 10 -X POST --data-binary "@$DIR\hb.txt" ($script:BASEH + ":" + $script:PORT + "/report/hb") > $null 2>&1
  } catch { }
}
# ★v52（任务安排，2026-11-22）：**把 HB 改成纯网络**，原实现改名 HBF（只在“绝对安全点”用）。
#   根因（r88）：最后两帧是 rt_rc=0（whoami 成功）→ 之后没有下一帧。
#   卡的是“成功之后那一句”——而那通常就是**下一条 HB**（读日志尾巴 + 写日志 + 写 hb.txt + 锁文件）。
#   而 p5.5 时介质已经 preattach（存储栈开始忙）⇒ HB 的本地 I/O 在这里同样会挂。
#   ⇒ “危险窗口”不是 attach 那几十秒，而是**从介质被附加那一刻起、到它被摘掉为止**（p5~p10 全程）。
#   用法约定：
#     HB  $m   = 纯网络（HBX），默认全部用它；
#     HBF $m   = 完整版（HBT 读日志 + Trail/W 写日志 + 锁续期 + HBP 写 hb.txt），
#                只在真正安全点用：p0/p3 写标记、p10 上报前、以及“确认存储栈已静”之后。
function HBF([string]$m) {
  try {
    # ★2026-11-21（维护者）：**心跳不许碰 WMI**。
    #   现场（r68/r69）：p8 的 attach 走存储 WMI（Get-DiskImage / MSFT_DiskImage），
    #   而 HB 之前也走 WMI（Get-CimInstance Win32_OperatingSystem，同属 winmgmt）
    #   ⇒ 存储栈一忙，**心跳自己先卡死**：最后一帧永远停在 rt_spawned 之后的第一次 rt_poll，
    #   客机连 /hb 都不再发，10 分钟零心跳；这也解释了为什么改子进程那侧（Hidden/Get-Process）都治不好。
    #   现在：只用 Win32 API 与本进程自记的起点，拿不到就写 "-"（**如实留空，绝不为它阻塞**）。
    $free = "-"; $virt = "-"; $up = "-"; $boot = "-"
    try {
      $me0 = [System.Diagnostics.Process]::GetCurrentProcess()
      $free = [string][int64][math]::Round($me0.WorkingSet64 / 1KB)
      $virt = [string][int64][math]::Round($me0.VirtualMemorySize64 / 1KB)
      if ($null -ne $script:t_boot) { $up = [string][int]((Get-Date) - $script:t_boot).TotalSeconds }
      if ($null -ne $script:t_boot) { $boot = $script:t_boot.ToString("HH:mm:ss") }
    } catch { }
    $s = (Get-Date).ToString("HH:mm:ss") + " [" + $script:tag + "] pid=" + $PID + " " + $m + " freeK=" + $free + " virtK=" + $virt + " up=" + $up + " boot=" + $boot
    # 心跳即租约续期：持锁实例每到一步就刷一次锁 mtime，于是「锁是否陈旧」只取决于持有者是否还活着。
    # 同时每行心跳带上 pid ⇒ 宿主侧能**直接看出**是否真有多个实例在并发跑（B6 第四轮排查用）。
    # ★第㉖轮（d29 根因之二）：以前只有「锁体内的 pid 仍是自己」才续期。一旦锁文件被别的
    #   实例删掉重建（d29 实况：健康实例 4440 的锁被人换成了已死进程的 pid），续期就变成空操作，
    #   锁 mtime 从那一刻起停止前进 ⇒ 60 秒后另起的实例判定"锁主已死"⇒ 接管 ⇒ 两条流水线并发。
    #   现在：**本实例确实抢到过锁**（$script:claimed）就续期，不管锁体写的是谁 ——
    #   只要流水线还活着，锁就不该被判陈旧。
    if ($script:lock) {
      try { if ($script:claimed -or ((Get-Content $script:lock -Raw -ErrorAction Stop) -match ("^" + $PID + " "))) { (Get-Item $script:lock).LastWriteTime = Get-Date } } catch { }
    }
    $t = HBT; if ($t) { $s = $s + " [tail]" + $t }
    try { Trail ("HB " + $m); W ("hb " + $m) } catch { }
    HBP $s
  } catch { }
}
# ★v45（任务安排，2026-11-21）：**纯网络心跳 HBX** —— 危险窗口内只用它。
#   现场（r79）：mdi wait 滚到 40s 之后又冻住，而 v44 的循环体只有 HB + Start-Sleep
#   ⇒ **挂的就是 HB 自己**。看 HB 的实现：HBT 读日志 → Trail/W 写日志 → 锁文件读/写 →
#     Out-File 写 hb.txt → curl 再读回同一个文件。
#   ⇒ 我们一直说"窗口里只发心跳"，可**心跳的每一步都是本地文件操作**，它当然也会挂。
#   这也解释了为什么卡点总在"某条 HB 之后"：挂的往往就是那条 HB 自己的后半段。
#   HBX 的四条纪律：不读日志、不写日志、不碰锁文件、不经临时文件；
#   字符串**直接**作为 --data-binary 的参数（curl 收 inline 数据，不读文件）。
# ★v52：默认心跳就是 HBX（纯网络）。要完整版（带日志尾巴/写日志/锁续期）请显式用 HBF。
function Prog([string]$s) {
  # ★2026-12-01（维护者 第 2 件）：**相位进展心跳**。每做完一个小节就报一次。
  #   宿主侧判"prog 连续 STFS_E2E_PROG_STALL 秒不变 ⇒ 相位卡住"（心跳还活着也照判）——
  #   因为 §10 那种卡法是"客机活着、相位不动"，旧判据只能等满 timeout。
  try { Post "prog" ((Get-Date).ToString("HH:mm:ss") + " " + $s) } catch { }
}
function HB([string]$m) { HBX ("(x) " + $m) }

function HBX([string]$m) {
  try {
    $script:hbx_n = [int]$script:hbx_n + 1
    $s = (Get-Date).ToString("HH:mm:ss") + " [" + $script:tag + "] pid=" + $PID + " " + $m
    & curl.exe -s -m 10 --max-time 10 -X POST --data-binary $s ($script:BASEH + ":" + $script:PORT + "/report/hb") > $null 2>&1
  } catch { }
}

function HBN([string]$m) {
  try {
    $s = (Get-Date).ToString("HH:mm:ss") + " [" + $script:tag + "] pid=" + $PID + " " + $m
    $t = HBT; if ($t) { $s = $s + " [tail]" + $t }
    try { Trail ("HBN " + $m); W ("hbn " + $m) } catch { }
    HBP $s
  } catch { }
}

# ---- 自脱壳用到的 C# 助手（fire 与「脱壳后再脱壳」共用；Add-Type 幂等） ----
function SetupDet() {
  if (("StfsDet" -as [type]) -and ("StfsRun" -as [type])) { return }
  $cs = @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
public class StfsDet {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  public struct SI {
    public int cb; public string r1; public string desktop; public string title;
    public int dx; public int dy; public int dxs; public int dys; public int dxc; public int dyc;
    public int fill; public int flags; public short show; public short cb2;
    public IntPtr r2; public IntPtr hin; public IntPtr hout; public IntPtr herr;
  }
  [StructLayout(LayoutKind.Sequential)]
  public struct PI { public IntPtr hp; public IntPtr ht; public int pid; public int tid; }
  // Pack=4 是硬要求：Win32 TOKEN_PRIVILEGES 的 LUID 在偏移 4（LUID 天然 4 字节对齐）。
  // 默认 Sequential 会把 8 字节 long 对齐到偏移 8 ⇒ 原生读到 {LowPart=0, HighPart=我们的 LowPart}
  // ⇒ AdjustTokenPrivileges 恒返 TRUE 且 GetLastError=1300(ERROR_NOT_ALL_ASSIGNED)：
  // 这就是前几轮 En() 一直谎报 notheld 的根因（PrivList 走 Marshal.ReadInt64，布局天然正确）。
  [StructLayout(LayoutKind.Sequential, Pack = 4)]
  public struct TP { public int Count; public long Luid; public int Attr; }
  [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr GetCurrentProcess();
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(int acc, bool inherit, int pid);
  [DllImport("kernel32.dll", SetLastError = true)] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetExitCodeProcess(IntPtr h, out uint code);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool IsProcessInJob(IntPtr p, IntPtr j, out bool res);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool QueryInformationJobObject(IntPtr job, int cls, IntPtr buf, int len, out int ret);
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inh, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr h, int acc, out IntPtr tok);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool DuplicateTokenEx(IntPtr tok, int acc, IntPtr sa, int lvl, int typ, out IntPtr dup);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool SetTokenInformation(IntPtr tok, int cls, ref int info, int len);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool LookupPrivilegeValue(string sys, string name, out long luid);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool AdjustTokenPrivileges(IntPtr tok, bool dis, ref TP np, int len, IntPtr prev, IntPtr ret);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessAsUserW(IntPtr tok, string app, string cmd, IntPtr pa, IntPtr ta, bool inh, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessWithTokenW(IntPtr tok, int logonFlags, string app, string cmd, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  // 令牌里到底有没有这条特权（API 真值）：0=在令牌但未启用、4=deny-only、absent=真的不在。
  // 用它给 En() 的 1300（ERROR_NOT_ALL_ASSIGNED）当场定性，免得 whoami 与 AdjustTokenPrivileges 继续打架。
  public static string PrivAttrOf(string nm) {
    long want;
    if (!LookupPrivilegeValue(null, nm, out want)) return "lookup=" + Marshal.GetLastWin32Error();
    IntPtr tk;
    if (!OpenProcessToken(GetCurrentProcess(), 0x0008, out tk)) return "open=" + Marshal.GetLastWin32Error();
    int need = 0; GetTokenInformation(tk, 3, IntPtr.Zero, 0, out need);
    if (need <= 0) { CloseHandle(tk); return "len=" + need; }
    IntPtr buf = Marshal.AllocHGlobal(need);
    try {
      if (!GetTokenInformation(tk, 3, buf, need, out need)) return "gti=" + Marshal.GetLastWin32Error();
      int n = Marshal.ReadInt32(buf, 0);
      for (int i = 0; i < n; i++) {
        long lu = Marshal.ReadInt64(buf, 4 + i * 12);
        if (lu == want) return "tok=" + Marshal.ReadInt32(buf, 12 + i * 12);
      }
      return "tok=absent";
    } finally { Marshal.FreeHGlobal(buf); CloseHandle(tk); }
  }
  static string En(string nm) {
    IntPtr tk; long lu;
    if (!OpenProcessToken(GetCurrentProcess(), 0x0028, out tk)) return nm + ":open=" + Marshal.GetLastWin32Error();
    if (!LookupPrivilegeValue(null, nm, out lu)) { CloseHandle(tk); return nm + ":lookup=" + Marshal.GetLastWin32Error(); }
    TP tp = new TP(); tp.Count = 1; tp.Luid = lu; tp.Attr = 2;
    bool ok = AdjustTokenPrivileges(tk, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero);
    int e = Marshal.GetLastWin32Error(); CloseHandle(tk);
    if (!ok) return nm + ":err=" + e;
    return nm + (e == 1300 ? ":notheld[" + PrivAttrOf(nm) + "]" : ":ok");
  }
  [DllImport("advapi32.dll", SetLastError = true)]
  static extern bool GetTokenInformation(IntPtr tok, int cls, IntPtr buf, int len, out int ret);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool LookupPrivilegeName(string sys, ref long luid, StringBuilder name, ref int len);
  // 令牌特权表 = API 真值（名:属性位）。属性位：0=未启用、2=已启用、4=deny-only（再也开不出来）。
  // 有这个表才能判 whoami 与 AdjustTokenPrivileges 打架时谁在说谎。
  public static string PrivList() {
    IntPtr tk;
    if (!OpenProcessToken(GetCurrentProcess(), 0x0008, out tk)) return "open=" + Marshal.GetLastWin32Error();
    int need = 0;
    GetTokenInformation(tk, 3, IntPtr.Zero, 0, out need);
    if (need <= 0) { CloseHandle(tk); return "len=" + need; }
    IntPtr buf = Marshal.AllocHGlobal(need);
    string s = "";
    try {
      if (!GetTokenInformation(tk, 3, buf, need, out need)) return "gti=" + Marshal.GetLastWin32Error();
      int n = Marshal.ReadInt32(buf, 0);
      for (int i = 0; i < n; i++) {
        long lu = Marshal.ReadInt64(buf, 4 + i * 12);
        int at = Marshal.ReadInt32(buf, 12 + i * 12);
        int ln = 200; StringBuilder sb = new StringBuilder(200);
        string nm = LookupPrivilegeName(null, ref lu, sb, ref ln) ? sb.ToString() : ("luid:" + lu);
        s = s + nm + ":" + at + ";";
      }
      return s;
    } finally { Marshal.FreeHGlobal(buf); CloseHandle(tk); }
  }
  static IntPtr TokenOf(string name, out string info) {
    info = ""; Process[] ps = Process.GetProcessesByName(name);
    foreach (Process p in ps) {
      // 先试 PROCESS_QUERY_LIMITED_INFORMATION(0x1000)：被削减的令牌也能打开系统进程；
      // 0x400 会直接 access=5（第七轮 D1(svc) 就死在 open=5 上，令牌根本没拿到）。
      IntPtr h = OpenProcess(0x1000, false, p.Id);
      if (h == IntPtr.Zero) h = OpenProcess(0x0400, false, p.Id);
      if (h == IntPtr.Zero) { info = info + name + "(" + p.Id + "):open=" + Marshal.GetLastWin32Error() + " "; continue; }
      // 第⑨轮：0xF01FF(TOKEN_ALL_ACCESS) 对受限调用方会被拒（d11: services(776):tok=5）；只要
      // QUERY|DUPLICATE(0x000A) 就能 DuplicateTokenEx，拿得到令牌才是正事。
      IntPtr tk; bool ok = OpenProcessToken(h, 0x000A, out tk); int e = Marshal.GetLastWin32Error();
      if (!ok) { ok = OpenProcessToken(h, 0xF01FF, out tk); e = Marshal.GetLastWin32Error(); }
      CloseHandle(h);
      if (ok) { info = info + name + "(" + p.Id + "):ok"; return tk; }
      info = info + name + "(" + p.Id + "):tok=" + e + " ";
    }
    if (info == "") info = name + ":none";
    return IntPtr.Zero;
  }
  static SI NewSi() { SI s = new SI(); s.cb = Marshal.SizeOf(typeof(SI)); return s; }
  static string Wait(PI pi) {
    uint w = WaitForSingleObject(pi.hp, 9000);
    uint ec = 0; GetExitCodeProcess(pi.hp, out ec); int gle = Marshal.GetLastWin32Error();
    CloseHandle(pi.hp); CloseHandle(pi.ht);
    return " w=0x" + w.ToString("X") + " ec=0x" + ec.ToString("X8") + " gle=" + gle;
  }
  public static string InJob() {
    bool r; bool ok = IsProcessInJob(GetCurrentProcess(), IntPtr.Zero, out r);
    return ok ? (r ? "in_job" : "no_job") : ("jobq=" + Marshal.GetLastWin32Error());
  }
  // Job 限额位（JobObjectExtendedLimitInformation=9，LimitFlags 在 BasicLimitInformation 偏移 16）：
  // 0x800=BREAKAWAY_OK、0x1000=SILENT_BREAKAWAY_OK、0x2000=KILL_ON_JOB_CLOSE。
  // 「副本 5 分钟被静默回收」到底能不能靠 CREATE_BREAKAWAY_FROM_JOB 逃逸，看这里就能定性。
  public static string JobInfo() {
    IntPtr buf = Marshal.AllocHGlobal(1024);
    try {
      for (int i = 0; i < 1024; i += 8) { Marshal.WriteInt64(buf, i, 0); }
      int need = 0;
      if (!QueryInformationJobObject(IntPtr.Zero, 9, buf, 1024, out need)) return "q=" + Marshal.GetLastWin32Error() + " need=" + need;
      int flags = Marshal.ReadInt32(buf, 16);
      return "flags=0x" + flags.ToString("X") + " bo=" + (((flags & 0x800) != 0) ? "1" : "0") + " silent=" + (((flags & 0x1000) != 0) ? "1" : "0") + " koc=" + (((flags & 0x2000) != 0) ? "1" : "0");
    } finally { Marshal.FreeHGlobal(buf); }
  }
  // 别的进程令牌里到底有没有 SeManageVolumePrivilege：跨会话建进程前先把「该偷谁」测清楚。
  public static string PrivOfPid(int pid) {
    IntPtr hp = OpenProcess(0x1000, false, pid);
    if (hp == IntPtr.Zero) { En("SeDebugPrivilege"); hp = OpenProcess(0x0400, false, pid); }
    if (hp == IntPtr.Zero) return "op=" + Marshal.GetLastWin32Error();
    try {
      IntPtr tk;
      if (!OpenProcessToken(hp, 0x0008, out tk)) return "opt=" + Marshal.GetLastWin32Error();
      try {
        int need = 0; GetTokenInformation(tk, 3, IntPtr.Zero, 0, out need);
        if (need <= 0) return "len=" + need;
        IntPtr buf = Marshal.AllocHGlobal(need);
        string s = "";
        try {
          if (!GetTokenInformation(tk, 3, buf, need, out need)) return "gti=" + Marshal.GetLastWin32Error();
          int n = Marshal.ReadInt32(buf, 0);
          for (int i = 0; i < n; i++) {
            long lu = Marshal.ReadInt64(buf, 4 + i * 12);
            int at = Marshal.ReadInt32(buf, 12 + i * 12);
            int len = 64; StringBuilder nm = new StringBuilder(64);
            if (LookupPrivilegeName(null, ref lu, nm, ref len)) s = s + nm.ToString().Replace("Privilege", "") + ":" + at + " ";
          }
          return "n=" + n + " [" + s.Trim() + "]";
        } finally { Marshal.FreeHGlobal(buf); }
      } finally { CloseHandle(tk); }
    } finally { CloseHandle(hp); }
  }
  // 第⑩轮核心修复：「建成」≠「成活」。d12 的三对对照完全一致——带 CREATE_BREAKAWAY_FROM_JOB
  // (0x01000000) 建出的子进程必然 9 秒内 ec=1 自灭（D 宿主 AUB/WT、fire WT(nw,bo) 全是 w=0x0 ec=1），
  // 而不带该位的 WT(nw)/AU 子进程是 w=0x102 ec=0x103 仍活。旧实现建成即 return ⇒ D 通道拿到一个
  // 秒灭的子进程就宣布成功、从不回退到普通 AU（而 D 宿主本就不在 Job 里，压根不需要 breakaway）。
  // 现在：每个变体建完最多等 9 秒，**子进程仍活才算成功**；死的/建不出的记下 w/ec/gle 继续下一个。
  static string tr = "";
  static string Try(string name, string cmd, int mode, IntPtr dup, int flags, bool useWt, string desk) {
    SI s = NewSi();
    if (desk != null) s.desktop = desk;
    PI pi;
    bool ok;
    if (useWt) ok = CreateProcessWithTokenW(dup, 0, null, cmd, flags, IntPtr.Zero, null, ref s, out pi);
    else if (dup != IntPtr.Zero) ok = CreateProcessAsUserW(dup, null, cmd, IntPtr.Zero, IntPtr.Zero, false, flags, IntPtr.Zero, null, ref s, out pi);
    else ok = CreateProcessW(null, cmd, IntPtr.Zero, IntPtr.Zero, false, flags, IntPtr.Zero, null, ref s, out pi);
    if (!ok) { tr = tr + name + "=" + Marshal.GetLastWin32Error() + " "; return null; }
    uint w = WaitForSingleObject(pi.hp, 9000);
    uint ec = 0; GetExitCodeProcess(pi.hp, out ec);
    CloseHandle(pi.hp); CloseHandle(pi.ht);
    if (w == 0x00000102 || ec == 0x00000103) return name + " pid=" + pi.pid + " 活(w=0x" + w.ToString("X") + " ec=0x" + ec.ToString("X8") + ")";
    tr = tr + name + "=死(w=0x" + w.ToString("X") + " ec=0x" + ec.ToString("X8") + ") ";
    return null;
  }
  public static string Go(string cmd, int mode) {
    tr = ""; string pre = ""; IntPtr src = IntPtr.Zero; IntPtr dup = IntPtr.Zero;
    int fdet = 0x00000008 | 0x00000200;
    int fnow = 0x08000000 | 0x00000200;
    int fb = fdet | 0x01000000;
    if (mode == 3) {
      string r3 = Try("Inherit", cmd, mode, IntPtr.Zero, fdet, false, null);
      if (r3 == null) r3 = Try("Inherit(bo)", cmd, mode, IntPtr.Zero, fb, false, null);
      if (r3 == null) return "Inherit 全败 [" + tr + "]";
      return r3 + " tr[" + tr + "]";
    }
    if (mode == 4) {
      pre = En("SeDebugPrivilege") + " ";
      string inf4; src = TokenOf("services", out inf4); pre = pre + "SVC " + inf4 + " ";
    } else if (mode == 1) {
      pre = En("SeDebugPrivilege") + " ";
      string inf; src = TokenOf("winlogon", out inf); pre = pre + inf + " ";
    } else {
      if (!OpenProcessToken(GetCurrentProcess(), 0xF01FF, out src)) return "self:open=" + Marshal.GetLastWin32Error();
      pre = "self:ok ";
    }
    if (src == IntPtr.Zero) return pre + "无令牌";
    if (!DuplicateTokenEx(src, 0x010B, IntPtr.Zero, 2, 1, out dup)) {
      int e2 = Marshal.GetLastWin32Error();
      if (!DuplicateTokenEx(src, 0xF01FF, IntPtr.Zero, 2, 1, out dup)) { int e3 = Marshal.GetLastWin32Error(); CloseHandle(src); return pre + "dup=" + e2 + "/" + e3; }
    }
    int sid = 0; bool s0 = SetTokenInformation(dup, 12, ref sid, 4);
    pre = pre + "sess0=" + (s0 ? "1" : "0") + " ";
    // 变体顺序（第⑩轮重排，全部要**活着**才算成功）：
    //  ①WT(nw) 非 breakaway：走 seclogon 建进程 ⇒ 天然不在调用者的 Job 里；
    //  ②AU 非 breakaway：D 宿主本身不在 Job 里时，这就是「完整令牌 + 非 Job」的正解；
    //  ③breakaway 变体垫底：历史三对对照说明它们建出的子进程必然秒灭。
    string r = Try("WT(nw)", cmd, mode, dup, fnow, true, null);
    if (r == null) r = Try("WT(ng)", cmd, mode, dup, 0x00000200, true, null);
    if (r == null) r = Try("AU", cmd, mode, dup, fdet, false, null);
    if (r == null) r = Try("AU(nw)", cmd, mode, dup, fnow, false, null);
    if (r == null) r = Try("AU(desk)", cmd, mode, dup, fdet, false, "winsta0\\default");
    if (r == null) r = Try("WT(nw,bo)", cmd, mode, dup, fnow | 0x01000000, true, null);
    if (r == null) r = Try("AUB(bo)", cmd, mode, dup, fb, false, null);
    CloseHandle(dup); CloseHandle(src);
    if (r == null) return pre + "全败 [" + tr + "]";
    return pre + r + " tr[" + tr + "]";
  }
  // 开启本令牌**真正持有**的特权（未持有的返回 :notheld）。
  // VHD 附加的硬前提是 SeManageVolumePrivilege（微软 AttachVirtualDisk 文档明写），
  // 而子进程会继承「已启用」状态 ⇒ 开工前在本进程开一次，diskpart / Mount-DiskImage 才有戏。
  public static string PrivHeld() {
    string[] ns = new string[] { "SeManageVolumePrivilege", "SeBackupPrivilege", "SeRestorePrivilege", "SeLoadDriverPrivilege", "SeTcbPrivilege", "SeTakeOwnershipPrivilege", "SeSecurityPrivilege" };
    string r = "";
    for (int i = 0; i < ns.Length; i++) { r = r + En(ns[i]) + " "; }
    return r.Trim();
  }
}


// ★第⑴轮：**有界子进程**助手。根因现场是「挂载路径卡死 ⇒ diskpart 永远不返回」，
// 而无界的 Process.WaitForExit() 会把整个 worker 一起拖死（锁陈旧 ⇒ fire 补实例 ⇒ 日志互踩）。
// 这里只做一件事：到点即 Kill，并把「超时」作为独立事实报上去（RC=124）。
// 异步事件读 stdout/stderr（BeginOutputReadLine）避免管道频繁时的经典死锁；Kill 杀的是**直接子进程**（= diskpart 本体）。
// ★v41（任务安排，2026-11-21）：**整类停用**。
//   r75 现场：rt_exited 打出后 20 分钟零心跳，卡的就是 $p.WaitForExit(0) —— 而这里全套
//   HasExited / ExitCode / WaitForExit 都是同族（对缓存 Process 对象的访问，在这个宿主上“调用即挂”）。
//   这个类**已无调用点**（RunCap 早就搬成 PowerShell 版），保留只会让人误以为它还在用；
//   用 #if 整段停用（不删掉，保留作历史参考），确保编译进 DLL 的代码里一个 WaitForExit 都没有。
#if STFS_NEVER_DEFINED_LEGACY_STFSRUN
public class StfsRun {
  public static string Out = "";
  public static bool TO = false;
  public static int RC = -1;
  // ★v22（2026-11-20 维护者）：超时必须**真的把子进程结束掉**，并把事实暴露出来。
  //   起因：r52 卡在 diskpart attach 里 11 分钟零心跳 —— 旧实现虽然调了 p.Kill()，
  //   但（a）不杀子进程树（diskpart 会自己起子进程），（b）杀不掉也照样继续、不留痕。
  //   现在：超时 ⇒ taskkill /T /F（杀整棵树）⇒ 再等 5 s ⇒ 仍在就记 KILLFAIL 并继续（绝不无限等）。
  public static bool KILLED = false;
  public static bool KILLFAIL = false;
  public static int TKRC = -1;
  public static int EL = 0;
  private static System.Text.StringBuilder _sb;
  // ★v31（任务安排，2026-11-21）：**彻底不用管道** —— 输出重定向到文件，我们只等进程 + 读文件。
  //   现场（gate --only-drv 那轮）：dp_write_done 打了（写 dp.txt 成功），之后 7 分钟零心跳、
  //   dp_call_done 没出现，而 ps 里 **diskpart 进程数 = 0**（子进程早已退出）
  //   ⇒ 卡在"读重定向输出/收尾"，不是进程本身。这是 .NET 重定向的经典死锁：
  //     子进程写满管道缓冲区 ⇒ 阻塞；父进程还在等它退出 ⇒ 双向等待。
  //   v22/v29 两次都在"等退出"上做文章（Kill 进程树、轮询 HasExited），一直没治到"读流"这一步。
  //   现在：RedirectStandardOutput/Error 一律 **false**，输出由 cmd 自己重定向进文件；
  //   我们只做「有界轮询 HasExited」+「读文件」（文件读取不会死锁）。
  public static int RunToFile(string exe, string args, int timeoutMs, string outF, string errF) {
    Out = ""; TO = false; RC = -1; KILLED = false; KILLFAIL = false; TKRC = -1; EL = 0;
    Process p = null;
    try {
      ProcessStartInfo psi = new ProcessStartInfo(exe, args);
      psi.UseShellExecute = false;
      psi.CreateNoWindow = true;
      // **关键**：不重定向 ⇒ 我们这边没有任何管道要读。
      psi.RedirectStandardOutput = false;
      psi.RedirectStandardError = false;
      p = Process.Start(psi);
      if (p == null) { Out = "(启动未成功)"; return -1; }
      var sw = System.Diagnostics.Stopwatch.StartNew();
      bool exited = false;
      while (sw.ElapsedMilliseconds < timeoutMs) {
        try { if (p.HasExited) { exited = true; break; } } catch { exited = true; break; }
        try { System.Threading.Thread.Sleep(200); } catch { }
      }
      if (!exited) {
        TO = true;
        try {
          var psi2 = new ProcessStartInfo("taskkill.exe", "/T /F /PID " + p.Id);
          psi2.UseShellExecute = false; psi2.CreateNoWindow = true;
          psi2.RedirectStandardOutput = false; psi2.RedirectStandardError = false;
          var tk = Process.Start(psi2);
          if (tk != null) { try { tk.WaitForExit(10000); } catch { } try { TKRC = tk.ExitCode; } catch { TKRC = -1; } try { tk.Dispose(); } catch { } }
          KILLED = (TKRC == 0);
          if (!KILLED) { try { p.Kill(); KILLED = true; } catch { } }
          KILLFAIL = !KILLED;
        } catch { KILLED = false; KILLFAIL = true; }
      }
      EL = (int)sw.ElapsedMilliseconds;
      if (exited) { try { RC = p.ExitCode; } catch { RC = -1; } } else { RC = TO ? 124 : -1; }
      // 读文件（不会死锁；读不到就留空，由调用方如实记）
      try { if (System.IO.File.Exists(outF)) { Out = System.IO.File.ReadAllText(outF); } } catch { }
      try { if (System.IO.File.Exists(errF)) { string e2 = System.IO.File.ReadAllText(errF); if (!String.IsNullOrEmpty(e2)) { Out = Out + (Out.Length > 0 ? " | " : "") + e2; } } } catch { }
    } catch (Exception ex) {
      Out = "(异常: " + ex.Message + ")"; RC = -1;
    } finally {
      try { if (p != null) { p.Dispose(); } } catch { }
    }
    return RC;
  }

  public static int Run(string exe, string args, int timeoutMs) {
    Out = ""; TO = false; RC = -1;
    _sb = new System.Text.StringBuilder();
    Process p = new Process();
    try {
      p.StartInfo.FileName = exe;
      p.StartInfo.Arguments = args;
      p.StartInfo.UseShellExecute = false;
      p.StartInfo.CreateNoWindow = true;
      p.StartInfo.RedirectStandardOutput = true;
      p.StartInfo.RedirectStandardError = true;
      p.OutputDataReceived += delegate(object s, DataReceivedEventArgs e) { if (e.Data != null) { lock (_sb) { _sb.AppendLine(e.Data); } } };
      p.ErrorDataReceived += delegate(object s, DataReceivedEventArgs e) { if (e.Data != null) { lock (_sb) { _sb.AppendLine(e.Data); } } };
      if (!p.Start()) { Out = "(启动未成功)"; return -1; }
      p.BeginOutputReadLine();
      p.BeginErrorReadLine();
      var _sw = System.Diagnostics.Stopwatch.StartNew();
      // ★v29（任务安排，2026-11-21）：不用 WaitForExit(ms)，改成「计时器 + 轮询 HasExited」。
      //   现场（gate 那轮）：Dp 里打完 "attach 主机制=diskpart" 之后 40 分钟零心跳，
      //   而 v22 的 taskkill 兜底在 r58/r59 是生效过的（el=61454ms）⇒ 说明这次连"超时"都没到。
      //   最可能的原因：WaitForExit(ms) 在重定向 stdout/stderr + 异步读取下会等"流关闭"，
      //   进程明明还在跑，它却既不返回 false 也不返回 true（.NET 已知陷阱）。
      //   现在改成纯轮询：每 200 ms 问一次 HasExited，到点就自己判超时 —— 语义完全由我们掌控。
      bool _exited = false;
      while (_sw.ElapsedMilliseconds < timeoutMs) {
        try { if (p.HasExited) { _exited = true; break; } } catch { _exited = true; break; }
        try { System.Threading.Thread.Sleep(200); } catch { }
      }
      if (!_exited) {
        TO = true;
        // 杀整棵进程树：PS 5.1 的 .NET Framework 没有 Process.Kill(entireProcessTree)，
        //   所以走 taskkill /T /F（它按 pid 连子进程一起杀）。taskkill 自己也要有上界。
        try {
          var psi = new ProcessStartInfo("taskkill.exe", "/T /F /PID " + p.Id);
          psi.UseShellExecute = false; psi.CreateNoWindow = true;
          psi.RedirectStandardOutput = true; psi.RedirectStandardError = true;
          var tk = Process.Start(psi);
          if (tk != null) {
            try { tk.WaitForExit(10000); } catch { }
            // **以 taskkill 自己的退出码为准**（0 = 已终止）。
            //   不用 p.HasExited/WaitForExit 判：重定向了 stdout/stderr 且用异步读取时，
            //   WaitForExit 会等「流关闭」，进程明明死了它也返回 false（.NET 已知陷阱）。
            try { TKRC = tk.ExitCode; } catch { TKRC = -1; }
            try { tk.Dispose(); } catch { }
          }
          // taskkill 优先（能连子进程一起杀）；它若失败（例如 Access denied），
          //   必须回退到 p.Kill() 杀父进程 —— 否则「超时了但没杀掉」会变成新的无界等待。
          KILLED = (TKRC == 0);
          if (!KILLED) {
            try { p.Kill(); KILLED = true; } catch { }
          }
          // 只有两条路都失败才算 kill 失败；单看 taskkill 会把「本来能杀」误报成失败。
          KILLFAIL = !KILLED;
        } catch { KILLED = false; KILLFAIL = true; }
        try { p.WaitForExit(3000); } catch { }
      }
      // ★v29：原来这里是无参 WaitForExit()（等流关闭）—— 同样可能挂住。
      //   HasExited 已为真时，用有界的一小段时间把异步读取刷出来即可；刷不出来也继续。
      if (!TO) { try { p.WaitForExit(2000); } catch { } }
      EL = (int)_sw.ElapsedMilliseconds;
      RC = TO ? 124 : p.ExitCode;
    } catch (Exception ex) {
      Out = "(异常: " + ex.Message + ")"; RC = -1;
    } finally {
      try { lock (_sb) { Out = _sb.ToString().Trim(); } } catch { }
      try { p.Dispose(); } catch { }
    }
    return RC;
  }
}
#endif

'@
  Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop
}

# ---- 0. 自脱壳（B6 实测结论）：兜底引导是经 sethc 控制台（Winlogon 桌面）拉起的，
#        控制台/会话一旦被系统回收，整棵进程树会被**静默**炸掉——现场是「boot.cmd 连
#        agent rc= 都来不及写、锁随之变陈旧、上一次的工作半途消失」（实测每轮约 5–6 分钟处）。
#        所以真正的工作改由「无控制台父进程」的副本执行，本进程立刻退出。
#        通道选择（B6 第二轮实测结论）：WMI(Win32_Process.Create) 的副本**令牌被削减**：
#        whoami /priv 只剩 10 项（SeDebug/SeShutdown/SeSystemEnvironment/…），
#        缺 SeManageVolumePrivilege / SeBackup / SeRestore / SeTakeOwnership / SeTcb / SeLoadDriver；
#        令牌里没有的特权无法用 AdjustTokenPrivileges 开出 ⇒ diskpart attach vdisk 与
#        Mount-DiskImage 全部返回「客户端没有所需的特权」(ERROR_PRIVILEGE_NOT_HELD=1314)。
#        第三轮实测（2026-10-18）：计划任务宿主在**本基座盘上根本不出进程**——schtasks /create+/run
#        与 Register-ScheduledTask+Start-ScheduledTask 两种建法都零产出；而 boot.log 里的 src=task
#        来自 boot_e2e.cmd 第 13 行「STFS_SRC 为空即标 task」的兜底标签，**不能**当任务执行证据。
#        同一份日志还证明**长寿不是问题**：WMI 副本（会话 0 + 无控制台）持锁连续跑了 33 分钟。
#        故主通道改为 A：从**发起者自己**复制/继承完整令牌 + 无控制台副本（并尽量移入会话 0），
#        计划任务降为 B 兜底、WMI 降为 C 兜底。
if ($args -notcontains "worker" -and $env:STFS_DETACHED -ne "1") {
  if (-not (Test-Path $SELF) -or ((Hash $SELF) -ne (Hash $PSCommandPath))) { Copy-Item -LiteralPath $PSCommandPath -Destination $SELF -Force }
  # 拉起者（fire）自己的令牌先留证：A 通道能否给出完整令牌，全看这里的底子。
  try {
    $sep = [Environment]::NewLine
    $fp = (Native "whoami.exe" @("/priv")).out; $fg = (Native "whoami.exe" @("/groups")).out
    (">>> fire " + (Get-Date).ToString("HH:mm:ss") + $sep + "[priv]" + $sep + $fp + $sep + "[groups]" + $sep + $fg) | Out-File -FilePath "$DIR\fire_priv.txt" -Encoding utf8
  } catch { }
  # 早退：已有**活实例**持锁（锁绑定 pid、<40 分钟）⇒ 本 fire 不再拉起副本。
  # 兜底引导每次 kick 都会跑本脚本一次，重复拉起既浪费也会污染日志。
  $lf = "$DIR\agent.lock"
  if (Test-Path $lf) {
    $lage = (Get-Date) - (Get-Item $lf).LastWriteTime
    $lown = ""
    $lbody = ""
    try { $lbody = (Get-Content $lf -Raw).Trim() } catch { }
    $lf2 = ($lbody -split '\s+')
    $lown = $lf2[0]; $ltick = ""
    if ($lf2.Count -gt 1) { $ltick = $lf2[1] }
    $lalive = $false
    # 第⑨轮：pid 会复用——基座盘里烤进了一条陈旧锁，旧 pid 撞上活进程就会被误判成「活实例持锁」
    # （d11 实测：锁龄 28844 秒却判 pid 活着 ⇒ 每轮 fire 都不作动作）。改比 StartTime 指纹。
    if ($lown -match '^\d+$') {
      $lp = Get-Process -Id ([int]$lown) -ErrorAction SilentlyContinue
      if ($lp -and $ltick -match '^\d+$') { $lalive = ($lp.StartTime.Ticks.ToString() -eq $ltick) }
    }
    if ($lalive) {
      W ("已有活实例持锁（pid " + $lown + "，锁 " + [int]$lage.TotalSeconds + " 秒）⇒ 本 fire 不作动作")
      exit 0
    }
    if ($lage.TotalSeconds -lt 60) {
      # 第四轮补漏：锁主刚死（可能是上一次 fire 脱壳后的交接窗口、或重启窗口）⇒ 让位，
      # 否则「旧实例刚死、新 fire 立刻抢进」会叠跑第二条流水线。
      W ("锁主 pid " + $lown + " 刚死（锁 " + [int]$lage.TotalSeconds + " 秒）⇒ 本 fire 让位不作动作")
      exit 0
    }
  }
  $rv = 1; $how = ""
  # 第⑩轮：$ps 已提升到脚本作用域（D 宿主与 worker 也要用）。原先只在此处赋值 ⇒ D 宿主拼出的
  # 命令行首段是空串，子进程 ec=1 秒灭，D 通道连续两轮一次都没能交棒成功（已修复，见脚本顶部）。
  $cl = '"' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" worker'
  if (Test-Path "$DIR\worker_priv.txt") { Remove-Item "$DIR\worker_priv.txt" -Force }
  if (Test-Path "$DIR\worker_start.txt") { Remove-Item "$DIR\worker_start.txt" -Force }
  if (Test-Path "$DIR\worker_id.txt") { Remove-Item "$DIR\worker_id.txt" -Force }
  # ---- 通道 C（首选·第五轮改序）：先经 WMI 建宿主（**不在 Job 里**），该宿主再做 D（复制 winlogon 的
  #      完整令牌建 worker）⇒ 才能同时拿到「完整令牌（有 SeManageVolumePrivilege）」与「非 Job 宿主」。
  #      第三轮实测：WMI 宿主（会话 0 + 无控制台）持锁连跑 33 分钟；而通道 A 的副本带 Job 身份，
  #      d8 实测每轮启动后约 5 分钟被静默回收（实例存活 5 分钟、相位停在 p5.5、p5.5 结果从未出现）
  #      ⇒ 故 C→D 升为首选，A 降为兜底；C 必须**验证** worker 落标记才算成功，不能只看 WMI rv。
  if ($rv -ne 0) {
    try {
      SetupDet
      W ("Job 限额：" + [StfsDet]::JobInfo() + " ；本 fire " + [StfsDet]::InJob())
      foreach ($pn in @("winlogon", "services", "lsass", "wininit")) {
        $tpz = "取值失败"
        try { $tpid = @(Get-Process -Name $pn -ErrorAction Stop)[0].Id; $tpz = [StfsDet]::PrivOfPid($tpid) } catch { }
        W ("令牌表 " + $pn + "： " + $tpz)
      }
      $cli = 'cmd.exe /c set "STFS_DETACHED=1" && "' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" tag=Chost'
      $wrv = [int](Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = $cli }).ReturnValue
      $how = $how + "C(job=" + [StfsDet]::InJob() + " WMI rv=" + $wrv + ") "
      for ($i = 0; $i -lt 25 -and -not (Test-Path "$DIR\worker_start.txt"); $i++) { Start-Sleep -Seconds 2 }
      $how = $how + "[start=" + (Test-Path "$DIR\worker_start.txt") + " priv=" + (Test-Path "$DIR\worker_priv.txt") + "] "
      if (Test-Path "$DIR\worker_start.txt") {
        for ($i = 0; $i -lt 4 -and -not (Test-Path "$DIR\worker_id.txt"); $i++) { Start-Sleep -Seconds 2 }
        W ("C 落标记： " + (Clip (Get-Content "$DIR\worker_start.txt" -Raw) 220) + " ‖ " + (Clip (Get-Content "$DIR\worker_id.txt" -Raw -ErrorAction SilentlyContinue) 320))
      }
      if ($wrv -eq 0 -and (Test-Path "$DIR\worker_start.txt")) { $rv = 0; $how = $how + "⇒ C→D 副本已落地（非 Job + winlogon 完整令牌）" }
      else { $rv = 1; $how = $how + "⇒ C→D 未落地 " }
    } catch { $rv = 1; $how = $how + "C 通道异常：" + $_.Exception.Message + " " }
  }
  # ---- 通道 A（兜底）：复制 / 继承**发起者自己**的令牌建副本。A 能落地，但副本带 Job 身份，
  #      d4 实测：fire 整棵树在 **Job 对象**里（job=in_job）。Job 内建出的副本会被立刻回收
  #      （AsUser 建成后 9 秒内 ec=0 自灭、不落标记）；WithToken(seclogon) 报 87（DETACHED 不受支持）。
  #      故这里把多种建法一次试全，并记录 w/ec/gle 与 cmd 级见证（h/o 文件，看到底走到哪一步）；
  #      真正的出路是**脱壳后再脱壳**（D 通道）——WMI 宿主不在 Job 里，在它里面复制 winlogon
  #      完整令牌，才能同时拿到「完整令牌 + 非 Job 宿主」。
  if ($rv -ne 0) {
    try {
      SetupDet
      $how = $how + "job=" + [StfsDet]::InJob() + " "
      $cmdexe = '"' + $env:SystemRoot + '\System32\cmd.exe"'
      foreach ($m in @(1, 2, 3)) {
        $hit = "$DIR\h$m.txt"; $wout = "$DIR\o$m.txt"
        foreach ($f in @($hit, $wout, "$DIR\worker_start.txt", "$DIR\worker_priv.txt", "$DIR\worker_id.txt")) { if (Test-Path $f) { Remove-Item $f -Force } }
        $cla = $cmdexe + ' /c "echo A' + $m + '> "' + $hit + '" & "' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" worker tag=A' + $m + ' > "' + $wout + '" 2>&1"'
        $a = [StfsDet]::Go($cla, $m)
        $how = $how + "A" + $m + "(" + $a + ") "
        for ($i = 0; $i -lt 10 -and -not (Test-Path "$DIR\worker_start.txt"); $i++) { Start-Sleep -Seconds 2 }
        $ot = "-"; if (Test-Path $wout) { $ot = Clip (Get-Content $wout -Raw) 200 }
        $how = $how + "[start=" + (Test-Path "$DIR\worker_start.txt") + " hit=" + (Test-Path $hit) + " out=" + $ot + "] "
        if (Test-Path "$DIR\worker_start.txt") {
          for ($i = 0; $i -lt 4 -and -not (Test-Path "$DIR\worker_id.txt"); $i++) { Start-Sleep -Seconds 2 }
          W ("A" + $m + " 落标记： " + (Clip (Get-Content "$DIR\worker_start.txt" -Raw) 220) + " ‖ " + (Clip (Get-Content "$DIR\worker_id.txt" -Raw -ErrorAction SilentlyContinue) 320))
        }
        if ((Test-Path "$DIR\worker_start.txt") -or (Test-Path "$DIR\worker_priv.txt")) { $rv = 0; break }
      }
      if ($rv -eq 0) { $how = $how + "⇒ 副本已落地" } else { $how = $how + "⇒ 未落地 " }
    } catch { $how = $how + "A 通道异常：" + $_.Exception.Message + " " }
  }
  # ---- 通道 B（次选；实测本基座盘上「任务建了、进程不执行」⇒ 只留作兜底）
  if ($rv -ne 0) {
    try {
      $act = New-ScheduledTaskAction -Execute $ps -Argument ('-NoProfile -NonInteractive -ExecutionPolicy Bypass -File ' + $SELF + ' worker')
      $prn = New-ScheduledTaskPrincipal -UserId "SYSTEM" -LogonType ServiceAccount -RunLevel Highest
      $trg = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(45)
      Register-ScheduledTask -TaskName "stfs_worker" -Action $act -Principal $prn -Trigger $trg -Force | Out-Null
      Start-ScheduledTask -TaskName "stfs_worker"
      for ($i = 0; $i -lt 6 -and -not (Test-Path "$DIR\worker_priv.txt"); $i++) { Start-Sleep -Seconds 5 }
      if (Test-Path "$DIR\worker_priv.txt") { $rv = 0; $how = $how + "B(计划任务宿主)⇒ 已落地" }
      else { $how = $how + "B(计划任务 30 秒未落标记) " }
    } catch { $how = $how + "B 通道异常：" + $_.Exception.Message + " " }
  }
  # ---- 通道 C（旧位置已提前到 A 之前；此处不再保留会「未验证即 rv=0」的旧实现）
  W ("自脱壳：" + $how)
  ("rv=" + $rv + " | " + $how) | Out-File -FilePath "$DIR\detach.txt" -Encoding utf8
  HBN ("fire detach " + $how)
  if ($rv -eq 0) { exit 0 }
  W "自脱壳未成功 ⇒ 就地执行（可能被控制台回收杀掉）"
}

# ---- 通道 D（脱壳后再脱壳）：现在这个进程是 WMI 宿主拉起的，**不在 Job 里**。
#      在这里复制 winlogon 的完整令牌建副本，才能同时满足「令牌完整（有 SeManageVolumePrivilege
#      ⇒ diskpart attach vdisk / Mount-DiskImage 可用）」与「不被 Job 回收（能活满整轮）」。
#      落标记即交棒并退出，绝不与副本抢锁。
if ($env:STFS_DETACHED -eq "1" -and $args -notcontains "worker") {
  try {
    SetupDet
    $cmdexe = '"' + $env:SystemRoot + '\System32\cmd.exe"'
    $hd = "$DIR\hd.txt"; $od = "$DIR\od.txt"
    foreach ($f in @($hd, $od, "$DIR\worker_start.txt", "$DIR\worker_priv.txt", "$DIR\worker_id.txt")) { if (Test-Path $f) { Remove-Item $f -Force } }
    # 第⑩轮：D 宿主一律 cmd 包装 + 重定向建副本，把副本 stderr 落到 od.txt（第⑨轮去掉重定向后「副本 ec=1 自灭」无从查起）。
    $scl = (Native "sc.exe" @("start", "seclogon")).out
    W ("D 宿主 seclogon：" + (Clip $scl 160))
    $ad = ""
    foreach ($m in @(1, 4)) {
      $cld = $cmdexe + ' /c "(echo D' + $m + '> "' + $hd + '" & "' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" worker tag=D' + $m + ') > "' + $od + '" 2>&1"'
      $ad = $ad + "D" + $m + "([" + [StfsDet]::Go($cld, $m) + "]) "
      for ($i = 0; $i -lt 6 -and -not (Test-Path "$DIR\worker_start.txt"); $i++) { Start-Sleep -Seconds 2 }
      if (Test-Path "$DIR\worker_start.txt") { break }
    }
    $odt = "-"; if (Test-Path $od) { $odt = Clip (Get-Content $od -Raw) 600 }
    W ("D 通道 " + $ad + " start=" + (Test-Path "$DIR\worker_start.txt") + " hit=" + (Test-Path $hd) + " stderr=" + $odt)
    HBN ("D 通道 " + $ad + " stderr=" + $odt)
    if (Test-Path "$DIR\worker_start.txt") {
      for ($i = 0; $i -lt 4 -and -not (Test-Path "$DIR\worker_id.txt"); $i++) { Start-Sleep -Seconds 2 }
      W ("D 通道交棒成功 ⇒ 本进程退出‖ " + (Clip (Get-Content "$DIR\worker_id.txt" -Raw -ErrorAction SilentlyContinue) 320))
      exit 0
    }
  } catch { HBN ("D 通道异常：" + $_.Exception.Message) }
  W "D 宿主交棒未成 ⇒ 退出"
  HB "D host exit"
  exit 0
}
# worker 副本落标记：让拉起者知道「工作进程真的起来了」（不被削减的令牌证据见 caps.priv）
if ($args -contains "worker") {
  try { ("worker 起于 " + (Get-Date).ToString("HH:mm:ss") + " ; 脚本=" + $PSCommandPath + " ; 目录=" + (Get-Location).Path + " ; 参数=" + ($args -join ",")) | Out-File -FilePath "$DIR\worker_start.txt" -Encoding utf8 } catch { }
  try { ("worker 起于 " + (Get-Date).ToString("HH:mm:ss") + " ; " + (Native "whoami.exe" @("/priv")).out) | Out-File -FilePath "$DIR\worker_priv.txt" -Encoding utf8 } catch { }
  # 第⑨轮：把「谁写的标记」钉死（pid/会话/Job 身份/特权/父进程），避免再靠猜。
  try {
    SetupDet
    $me = Get-CimInstance Win32_Process -Filter ("ProcessId=" + $PID) -ErrorAction Stop
    $pa = $null
    if ([int]$me.ParentProcessId -gt 0) { $pa = Get-CimInstance Win32_Process -Filter ("ProcessId=" + [int]$me.ParentProcessId) -ErrorAction SilentlyContinue }
    $ij = "?"; $mv = "?"
    try { $ij = [StfsDet]::InJob() } catch { }
    try { $mv = [StfsDet]::PrivAttrOf("SeManageVolumePrivilege") } catch { }
    ("身份 pid=" + $PID + " 会话=" + $me.SessionId + " InJob=" + $ij + " mvp=" + $mv + " 父=" + $pa.Name + "(" + $me.ParentProcessId + ") 父命令行=" + (Clip $pa.CommandLine 200) + " 本命令行=" + (Clip $me.CommandLine 260)) | Out-File -FilePath "$DIR\worker_id.txt" -Encoding utf8
  } catch { }
}

# ---- 0.1 全局异常兜底：静默退出会让「谁杀了我」无从查起；任何终止性异常都留下
#        类型/消息/位置，并以 rc=9 退出（boot.log 里能看到 agent rc=9）。
# ★第⑯轮：把"产出报告并上报"抽成函数，供**异常兜底**复用。
#   $R / $REPORT 由调用者作用域提供（PowerShell 动态作用域）；$R 尚未建立时自建最小结构，
#   保证任何时刻都能落盘一份可判定的报告（缺失字段由判定方按偏红处理）。
function PostReport([string]$fatal) {
  try {
    # ★第㉖轮（d29 致命项）：宿主收到 /report/drv-e2e 就认定**本轮结束**并立刻出判定。
    #   所以"报告"只能由真正跑流水线的实例发。以前任何实例（哪怕刚起 3 秒就因写日志失败
    #   而死）都会 POST 一份只有致命信息的空报告，把正在跑到 p8 的健康实例整轮作废。
    #   这里加一道闸：没抢到锁的实例一律不发报告（只在本机留一行日志）。
    if (-not $script:claimed) {
      try { W ("未持锁实例不写报告（避免空报告提前结束本轮）：fatal=" + $fatal) } catch { }
      return $false
    }
    # ★2026-12-01：本轮到此为止 ⇒ 先停独立心跳（否则它会在本轮结束后继续发 [HBW]）。
    try { if ($script:hbw) { Stop-Process -Id $script:hbw.Id -Force -ErrorAction SilentlyContinue; $script:hbw = $null } } catch { }
    if ($null -eq $R) { $R = @{ agent = @{} } }
    if ($null -eq $R.agent) { $R.agent = @{} }
    if ($fatal) { $R.agent.fatal = $fatal }
    $R.agent.post_at = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
    if (-not $R.agent.done) { $R.agent.done = $R.agent.post_at }
    ($R | ConvertTo-Json -Depth 10) | Out-File -FilePath $REPORT -Encoding utf8
    $sent = $false
    for ($i = 0; $i -lt 40; $i++) {
      & curl.exe -s -m 30 -X POST --data-binary "@$REPORT" ($script:BASEH + ":" + $script:PORT + "/report/drv-e2e") | Out-Null
      if ($LASTEXITCODE -eq 0) { $sent = $true; break }
      Start-Sleep -Seconds 15
    }
    return $sent
  } catch { return $false }
}
$script:trapHit = $false
trap {
  if ($script:trapHit) { break }
  $script:trapHit = $true
  try {
    $ex = $_.Exception
    W ("!!! 未处理异常 " + $ex.GetType().Name + ": " + $ex.Message)
    W ("    位置 " + $_.InvocationInfo.PositionMessage)
    W ("    调用栈 " + $_.ScriptStackTrace)
  } catch { }
  try { HB ("fatal " + $_.Exception.GetType().Name) } catch { }
  # ★第⑯轮：异常也**必须**留下可判定的报告。d18 现场：p9 的未处理 IOException 让 worker
  #   直接 exit 9，p1–p8 的全部证据（含 p8 首次"如实挂载成功"）随进程消失，宿主等到超时
  #   也只能看到上一轮的 report.json ⇒ 一整轮 90 分钟白跑（判据本身没变，是证据丢了）。
  try { PostReport ("异常 " + $_.Exception.GetType().Name + ": " + $_.Exception.Message) | Out-Null } catch { }
  try { Uplog } catch { }
  try { Remove-Item "$DIR\agent.lock" -Force -ErrorAction SilentlyContinue } catch { }
  exit 9
}

W ("=== agent start " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss") + " detached=" + $env:STFS_DETACHED + " ===")

# ---- 0. 互斥锁：同一时刻只允许一个实例（onstart 与 minute 可能同时触发）；
#        但锁必须绑定「活着的进程」——崩溃/被杀的实例留下的陈旧锁要能立刻接管，
#        否则基座盘里一条死锁会让后续每一次自启都白跑（B6 实测踩过：40 分钟静默退出）。
# ---- 0.05 令牌准入（第⑨轮）：只有**令牌里确实带 SeManageVolumePrivilege**的实例才配跑流水线。
#      本基座盘上任务/WMI 拉起的 SYSTEM 令牌只有 10 项特权（无 SeManageVolume）⇒ attach vdisk /
#      Mount-DiskImage 必然 ERROR_PRIVILEGE_NOT_HELD，跑了也是白跑，还会抢住锁把有完整令牌的副本
#      挡在门外、并以 p3.6 失败触发重启形成死循环（d11 实测）。故先自检：缺项立刻让位。
$mvpGate = "（未测）"
try { SetupDet; $mvpGate = [StfsDet]::PrivAttrOf("SeManageVolumePrivilege") } catch { $mvpGate = "异常：" + $_.Exception.Message }
if ($mvpGate -eq "tok=absent") {
  W ("令牌准入：本实例令牌缺 SeManageVolumePrivilege（" + $mvpGate + "）⇒ 让位退出，不抢锁、不跑流水线")
  HB ("gate exit mvp=" + $mvpGate)
  exit 0
}
W ("令牌准入：SeManageVolumePrivilege " + $mvpGate + " ⇒ 继续")
$lock = "$DIR\agent.lock"; $script:lock = $lock
# 唯一化（B6 第三/四轮实测结论）：兜底引导每 ~75 秒就再拉起一份 agent。第三轮已删掉「worker 强制接管」，
# 但第四轮实况仍出现多实例并发（同一阶段不同 freeK）——根因是「读—判—写」三段式本身有竞态窗口，
# 且锁主可能是脱壳后立刻退出的 fire（pid 一死就被别人当陈旧锁接管）。
# 故改为**原子独占创建**：CreateNew 成败由文件系统保证，不存在竞态；锁主 = 真正跑流水线的进程（worker），
# 它的每一步心跳都会刷新锁 mtime（见 HB），所以「陈旧」只可能是持有者真的死了。
$claim = $false
for ($k = 0; $k -lt 4 -and -not $claim; $k++) {
  try {
    $fh = [IO.File]::Open($lock, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
    $body = ($PID.ToString() + " " + (Get-Process -Id $PID).StartTime.Ticks.ToString() + " " + ($args -join ",")).Trim()
    $by = [Text.Encoding]::ASCII.GetBytes($body)
    $fh.Write($by, 0, $by.Length); $fh.Close()
    $claim = $true
  } catch {
    $own = ""; $ageS = 9999; $otick = ""
    try { $ob = ((Get-Content $lock -Raw -ErrorAction Stop).Trim() -split '\s+'); $own = $ob[0]; if ($ob.Count -gt 1) { $otick = $ob[1] } } catch { }
    if (Test-Path $lock) { $ageS = [int](((Get-Date) - (Get-Item $lock).LastWriteTime).TotalSeconds) }
    $alive = $false
    if ($own -match '^\d+$') {
      $op = Get-Process -Id ([int]$own) -ErrorAction SilentlyContinue
      if ($op -and $otick -match '^\d+$') { $alive = ($op.StartTime.Ticks.ToString() -eq $otick) }
    }
    if ($alive) {
      HB "锁占用退出"
      W ("另一个实例在跑（持锁 pid " + $own + "，锁 " + $ageS + " 秒）⇒ 本实例退出，不接管")
      exit 0
    }
    if ($ageS -lt 60) {
      HB ("锁宽限退出 age=" + $ageS)
      W ("锁主 pid " + $own + " 已死但锁仅 " + $ageS + " 秒 ⇒ 宽限退出，等下一次引导再来")
      exit 0
    }
    W ("陈旧锁（pid " + $own + " 已不在，锁 " + $ageS + " 秒）⇒ 接管")
    try { Remove-Item $lock -Force -ErrorAction Stop } catch { }
  }
}
if (-not $claim) { HB "锁抢占失败退出"; W "连续 4 次都没抢到锁 ⇒ 退出"; exit 0 }
$script:claimed = $true
# ★2026-12-01（设计裁定步骤 3）：**独立心跳** —— 主流程卡住时心跳不能一起停。
#   为什么必须独立进程：本线多次"卡死"里 HB 与主流程同线程，且每次 HB 都 spawn 一个 curl.exe；
#   主流程一卡，心跳一起停 ⇒ "客机死了"与"我们的线程卡了"在宿主看起来完全一样。
#   这个子进程只做一件事：每 10 s 一条 /report/hb（tag=HBW），不读日志、不碰锁、不碰注册表；
#   2 小时自灭（防溢出），PostReport 时由父进程停掉。
$script:hbw = $null
try {
  $hbwPs = "$DIRhbw.ps1"
  $hbwBody = 'if (-not (Test-Path "C:\stfs")) { New-Item -ItemType Directory -Path "C:\stfs" -Force | Out-Null }
$t0 = Get-Date
while ($true) {
  $s = (Get-Date).ToString("HH:mm:ss") + " [HBW] alive pid=" + $PID
  & curl.exe -s -m 5 --max-time 5 -X POST --data-binary $s ($script:BASEH + ":" + $script:PORT + "/report/hb") > $null 2>&1
  if (((Get-Date) - $t0).TotalMinutes -gt 120) { break }
  Start-Sleep -Seconds 10
}'
  Set-Content -Path $hbwPs -Value $hbwBody -Encoding ascii
  $script:hbw = Start-Process -FilePath "powershell.exe" -ArgumentList @("-NoProfile", "-NonInteractive", "-WindowStyle", "Hidden", "-ExecutionPolicy", "Bypass", "-File", $hbwPs) -PassThru -WindowStyle Hidden
  HB ("hbw start pid=" + $script:hbw.Id + "（独立进程：每 10 s 一条 [HBW]，主流程卡住也照发）")
} catch { HB ("hbw start FAIL: " + $_.Exception.Message) }
$R = @{ agent = @{}; fetch = @{}; caps = @{}; neg1 = @{}; neg2 = @{}; pos = @{}; neg3 = @{}; neg4 = @{} }
HB "p0 lock"
# ★第⑰轮（B6 取证）：把蓝屏的**小型转储**留下来，并在下一次引导时送到宿主。
#   d20 现场：5/5 个 worker 都在 p8→p9 的「强制下线」档之后立刻蓝屏（bugcheck 0x0A，
#   事件 41/1001 齐全），但 C:\Windows\MEMORY.DMP 随 snapshot=on 一起消失 ⇒ 崩溃栈至今无法定位。
#   这里只做两件事：① 打开小型转储（每次 256 KB 左右，落在 %SystemRoot%\Minidump）；
#   ② 把**最新那份**转储 POST 给宿主（/report/minidump；宿主只落盘、不参与任何判定）。
#   崩溃总是发生在**下一个** worker 之前，所以下一轮的 p0 就能把它交出去。
function CrashCtl() {
  $o = @{ }
  $k = "HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl"
  try { $o.old_dump = [string](Get-ItemProperty -Path $k -Name CrashDumpEnabled -ErrorAction SilentlyContinue).CrashDumpEnabled } catch { $o.old_dump = "?" }
  # ★ D33（崩机归因）：d32 的双故障（0x7F/Arg1=8）只留下 509 KB 小型转储，
  #   里面只有三帧（名字解析 → 池分配 → 双故障），
  #   调用链全丢 ⇒ 改要**内核转储**（CrashDumpEnabled=2：全部内核内存 + 所有线程栈，
  #   可在宿主用 cdb 走完整条栈）。内核转储要求页面文件装得下内核占用，
  #   而基座页面文件只有 1920 MB ⇒ **只有页面文件 ≥ 3072 MB 才切内核转储**，
  #   否则仍留小型转储（宁可拿到小的，也不要两头落空）。
  $pfmb = 0
  try { $pfmb = [int]((@(Get-CimInstance -ClassName Win32_PageFileUsage -ErrorAction Stop | Select-Object -First 1))[0].AllocatedBaseSize) } catch { $pfmb = 0 }
  $want = if ($pfmb -ge 3072) { 2 } else { 3 }
  $o.pf_mb = $pfmb; $o.want_dump = $want
  try {
    Set-ItemProperty -Path $k -Name CrashDumpEnabled -Value $want -Type DWord -ErrorAction Stop
    Set-ItemProperty -Path $k -Name Overwrite -Value 1 -Type DWord -ErrorAction Stop
    Set-ItemProperty -Path $k -Name AutoReboot -Value 1 -Type DWord -ErrorAction Stop
    Set-ItemProperty -Path $k -Name DumpFile -Value "%SystemRoot%\MEMORY.DMP" -Type ExpandString -ErrorAction Stop
    Set-ItemProperty -Path $k -Name MinidumpDir -Value "%SystemRoot%\Minidump" -Type ExpandString -ErrorAction Stop
    $o.new_dump = [string](Get-ItemProperty -Path $k -Name CrashDumpEnabled).CrashDumpEnabled
    $o.rc = 0
  } catch { $o.err = $_.Exception.Message; $o.rc = 1 }
  try { $o.pf = (@(Get-CimInstance -ClassName Win32_PageFileUsage -ErrorAction SilentlyContinue | ForEach-Object { [string]$_.Name + ":" + [string]$_.AllocatedBaseSize }) -join ",") } catch { $o.pf = "?" }
  try { $o.free_c_mb = [int](((Get-CimInstance Win32_LogicalDisk -Filter "DeviceID='C:'" -ErrorAction Stop).FreeSpace) / 1MB) } catch { $o.free_c_mb = -1 }
  return $o
}
# ★ D33：把页面文件放大到 4096 MB（内核转储的前提），**用一次重启**让它生效。
#   写 PagingFiles 只在下次启动装配；标记文件保证一轮只重启一次。
#   C: 剩余不足 12 GB 时不动（宁可拿不到内核转储，也不要把机器搞到起不来）。
function PfCtl() {
  $o = @{ }
  $k = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management"
  try { $o.cur = ((@(Get-ItemProperty -Path $k -Name PagingFiles -ErrorAction SilentlyContinue).PagingFiles) -join "|") } catch { $o.cur = "?" }
  try { $o.free_c_mb = [int](((Get-CimInstance Win32_LogicalDisk -Filter "DeviceID='C:'" -ErrorAction Stop).FreeSpace) / 1MB) } catch { $o.free_c_mb = -1 }
  try { $o.auto = [bool](Get-CimInstance Win32_ComputerSystem -ErrorAction Stop).AutomaticManagedPagefile } catch { $o.auto = $null }
  $o.reboot = $false
  # ★2026-12-01：默认**跳过**页面文件放大。
  #   现场：这一步要重启才生效，而本轮客机在 p0 反复重启 —— 每次回来 cur 仍是
  #   "C:\pagefile.sys 0 0"、$DIR\pf4.flag 也不在（客机镜像每轮重建），
  #   于是永远到不了 /report/drv-e2e，宿主只能判装置超时。
  #   页面文件放大**只为抓内核转储**服务，不是每轮必需 ⇒ 改成 opt-in：
  #   要抓内核转储时设环境变量 STFS_E2E_PF=1。
  if ($env:STFS_E2E_PF -ne "1") { $o.state = "skipped(要内核转储请设 STFS_E2E_PF=1)"; return $o }
  if (Test-Path "$DIR\pf4.flag") { $o.state = "already"; return $o }
  if ($o.free_c_mb -lt 12288) { $o.state = "space_low(不放大)"; return $o }
  try {
    if ($o.auto) { Set-CimInstance -InputObject (Get-CimInstance Win32_ComputerSystem) -Property @{ AutomaticManagedPagefile = $false } -ErrorAction Stop | Out-Null }
    Set-ItemProperty -Path $k -Name PagingFiles -Value @("C:\pagefile.sys 4096 4096") -Type MultiString -ErrorAction Stop
    $o.after = ((@(Get-ItemProperty -Path $k -Name PagingFiles).PagingFiles) -join "|")
    ("done " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")) | Out-File -FilePath "$DIR\pf4.flag" -Encoding utf8
    $o.state = "set"; $o.reboot = $true; $o.rc = 0
  } catch { $o.state = "ex"; $o.rc = 1; $o.err = $_.Exception.Message }
  return $o
}
# ★ D33：内核转储动辄 1-2 GB。判据服务的 POST 会把 body 整个读进内存（driver_e2e.py
#   的 do_POST），送它不合适 ⇒ 送到宿主上一个**只落盘**的私有接收端（10.0.2.2:18099）。
#   只在"转储是最近半小时内产生的"才送一次（标记文件防重复）。
function FullDump() {
  $o = @{ }
  try {
    $f = "$env:SystemRoot\MEMORY.DMP"
    if (-not (Test-Path -LiteralPath $f)) { $o.state = "absent"; return $o }
    $it = Get-Item -LiteralPath $f
    $o.len = $it.Length; $o.mtime = $it.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
    if ($it.Length -lt 4194304) { $o.state = "too_small(不传)"; return $o }
    if ($it.Length -gt 6442450944) { $o.state = "too_big(不传)"; return $o }
    if (((Get-Date) - $it.LastWriteTime).TotalMinutes -gt 30) { $o.state = "stale(不传)"; return $o }
    if (Test-Path "$DIR\dump.up") { $o.state = "already_up"; return $o }
    $t0 = Get-Date
    & curl.exe -s -m 3600 -X POST --data-binary "@$f" ($script:BASEH + ":18099/dump") | Out-Null
    $o.post_rc = $LASTEXITCODE; $o.secs = [int](((Get-Date) - $t0).TotalSeconds)
    if ($LASTEXITCODE -eq 0) { ("up " + $o.len + " " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")) | Out-File -FilePath "$DIR\dump.up" -Encoding utf8; $o.state = "posted" }
    else { $o.state = "post_fail" }
  } catch { $o.state = "ex"; $o.err = $_.Exception.Message }
  return $o
}
function MiniDump() {
  $o = @{ }
  try {
    $d = "$env:SystemRoot\Minidump"
    if (-not (Test-Path $d)) { $o.state = "no_dir"; return $o }
    $f = @(Get-ChildItem -LiteralPath $d -Filter *.dmp -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending)
    $o.count = $f.Count
    $o.names = (($f | Select-Object -First 5 | ForEach-Object { $_.Name }) -join ",")
    if ($f.Count -le 0) { $o.state = "empty"; return $o }
    $n = $f[0]
    $o.name = $n.Name; $o.len = $n.Length; $o.mtime = $n.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss")
    if ($n.Length -gt 4194304) { $o.state = "too_big(不传)"; return $o }
    $tmp = "$DIR\minidump.bin"
    Copy-Item -LiteralPath $n.FullName -Destination $tmp -Force
    & curl.exe -s -m 120 -X POST --data-binary "@$tmp" ($script:BASEH + ":" + $script:PORT + "/report/minidump") | Out-Null
# ★维护者 2026-11-19：把客机的 ntoskrnl.exe 捞回宿主（~10 MB，单独 artifact，不进 report.json）。
#   用途：宿主侧用 PE 导出表把崩溃地址 `…D40970` 归到具体函数 —— 在那之前"三轮同一条指令"只算低 6 位一致。
try {
  $ntmp = "$DIR\ntoskrnl.exe"
  Copy-Item "C:\Windows\System32\ntoskrnl.exe" $ntmp -Force -ErrorAction Stop
  $nlen = (Get-Item $ntmp).Length
  & curl.exe -s -m 300 -X POST --data-binary "@$ntmp" ($script:BASEH + ":" + $script:PORT + "/report/ntoskrnl") | Out-Null
  W ("ntoskrnl uploaded len=" + $nlen)
} catch { W ("ntoskrnl upload 失败: " + $_.Exception.Message) }

    $o.post_rc = $LASTEXITCODE
    $o.state = "posted"
  } catch { $o.state = "ex"; $o.err = $_.Exception.Message }
  return $o
}
$R.agent.pfctl = PfCtl
W ("p0 pfctl " + ($R.agent.pfctl | ConvertTo-Json -Compress))
HB ("p0 pfctl state=" + [string]$R.agent.pfctl.state + " cur=" + [string]$R.agent.pfctl.cur + " free_c_mb=" + [string]$R.agent.pfctl.free_c_mb + " auto=" + [string]$R.agent.pfctl.auto)
if ($R.agent.pfctl.reboot) {
  Uplog
  HB "p0 reboot for pagefile 4096"
  & shutdown.exe /r /t 5 /f | Out-Null
  Remove-Item $lock -Force
  exit 0
}
$R.agent.dumpctl = CrashCtl
W ("p0 dumpctl " + ($R.agent.dumpctl | ConvertTo-Json -Compress))
$md = $null
try { $md = MiniDump; $R.agent.minidump = $md; W ("p0 minidump " + ($md | ConvertTo-Json -Compress)) } catch { }
$fd = $null
try { $fd = FullDump; $R.agent.fulldump = $fd; W ("p0 fulldump " + ($fd | ConvertTo-Json -Compress)) } catch { }
HB ("p0 dumpctl rc=" + $R.agent.dumpctl.rc + " dump=" + $R.agent.dumpctl.new_dump + " pfmb=" + [string]$R.agent.dumpctl.pf_mb + " minidump=" + [string]$md.state + " fulldump=" + [string]$fd.state)
$fv = Forensics
W ("p0 forensics " + (Clip $fv 600))
HB "p0 forensics done"
# ---- 0.5 特权自备（B6 第三轮实测结论）：diskpart attach vdisk / Mount-DiskImage 的硬前提是
#      SeManageVolumePrivilege（微软 AttachVirtualDisk 文档明写「调用方没有 SE_MANAGE_VOLUME_PRIVILEGE 就失败」）。
#      本基座盘上 SYSTEM 的令牌只有 10 项特权（caps.priv / caps.fire_priv 实证），没有它
#      ⇒ 三次 attach 全部 ERROR_PRIVILEGE_NOT_HELD(1314)「客户端没有所需的特权」。
#      特权在**登录时**由本机「用户权限分配」装配，令牌里没有的事后用 AdjustTokenPrivileges 开不出来，
#      故就地把 SeManageVolumePrivilege 授给 S-1-5-18 与 S-1-5-32-544，然后**重启一次**让新令牌带上它。
#      两个标记分工：priv.granted = 授权已回读通过（p0.5 写）；priv.ok = 本轮已实测一次真 attach 成功（p3.6 写）。
#      第四轮把两者写成同一个文件，导致 p3.6 守卫恒为假（探测成了死代码）；第五轮拆开。本轮 snapshot=on，标记不跨轮残留。
$PGF = "$DIR\priv.granted"; $se = ""
if (-not (Test-Path $PGF)) {
  try {
    $pi = "$DIR\priv.inf"; $pi2 = "$DIR\priv2.inf"; $pdb = "$DIR\priv.sdb"; $plg = "$DIR\priv.log"
    Native "secedit.exe" @("/export", "/cfg", $pi, "/areas", "USER_RIGHTS") | Out-Null
    if (Test-Path $pi) {
      $t = Get-Content $pi -Raw
      $line = "SeManageVolumePrivilege = *S-1-5-18,*S-1-5-32-544"
      if ($t -match "(?m)^\s*SeManageVolumePrivilege\s*=") { $t2 = $t -replace "(?m)^\s*SeManageVolumePrivilege\s*=.*$", $line }
      else { $t2 = $t.TrimEnd() + [Environment]::NewLine + $line + [Environment]::NewLine }
      [IO.File]::WriteAllText($pi, $t2, [Text.Encoding]::Unicode)
      $g = Native "secedit.exe" @("/configure", "/db", $pdb, "/cfg", $pi, "/areas", "USER_RIGHTS", "/log", $plg)
      Native "secedit.exe" @("/export", "/cfg", $pi2, "/areas", "USER_RIGHTS") | Out-Null
      $v = if (Test-Path $pi2) { (Get-Content $pi2 -Raw) } else { "" }
      $rb = [bool]($v -match "(?m)^\s*SeManageVolumePrivilege\s*=\s*.*S-1-5-18")
      $pw = (Native "whoami.exe" @("/priv")).out
      $se = ((($pw -split '[\r\n]+') | Where-Object { $_ -match '^\s*Se' } | ForEach-Object { ($_ -replace '\s+', ' ').Trim() }) -join '; ')
      $cur = [bool]($pw -match "SeManageVolumePrivilege")
      W ("p0.5 特权自备：secedit rc=" + $g.rc + " 回读含S-1-5-18=" + $rb + " | " + (Clip $g.out 160))
      W ("p0.5 当前令牌特权（whoami 原文）：" + $se)
      HB ("p0.5 priv grant rc=" + $g.rc + " readback=" + $rb + " whoami=" + (Clip $se 520))
      if ($rb) {
        ("granted " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss") + " rc=" + $g.rc + " readback=" + $rb) | Out-File -FilePath $PGF -Encoding utf8
      } else { W "p0.5 特权自备：回读未确认（不写 flag，下一实例再试）" }
    } else { W "p0.5 特权自备：secedit 导出失败（无 INF）" }
  } catch { W ("p0.5 特权自备异常：" + $_.Exception.Message) }
}
# 开工前把本进程令牌**持有**的特权全部开启（子进程继承已启用状态）；这条字符串同时是
# 「令牌到底有哪些特权」的现场证据，随心跳外报。
$privnow = "（未测）"; $privlist = "（未测）"
try { SetupDet; $privnow = [StfsDet]::PrivHeld(); $privlist = [StfsDet]::PrivList() } catch { $privnow = "异常：" + $_.Exception.Message }
W ("特权调整结果（AdjustTokenPrivileges）：" + $privnow)
W ("令牌特权表（GetTokenInformation 真值，名:属性位）：" + $privlist)
$mvp = "（未测）"; try { $mvp = [StfsDet]::PrivAttrOf("SeManageVolumePrivilege") } catch { $mvp = "异常" }
W ("令牌里 SeManageVolumePrivilege 的属性位：" + $mvp)
$R.priv = @{ whoami = $se; held = $privnow; list = $privlist; flag = (Test-Path $PGF) }
HB ("p0.5 priv held=[" + $privnow + "] list=[" + (Clip $privlist 400) + "] mvp=" + $mvp)
# 特权地面真值待验（B6 第四/五轮）：只要本轮还没有一次「真 attach」成功过，就先用介质副本实测一次。
$script:PRIVPEND = -not (Test-Path "$DIR\priv.ok")
if ($script:PRIVPEND) { W "p3.6 将用介质副本实测一次真 attach，作为「令牌到底能不能挂载」的地面真值" }

# ---- 1. 清单（带重试：onstart 早于网络就绪是常态） ----
$job = $null
for ($i = 0; $i -lt 40; $i++) {
  & curl.exe -s -m 30 -o "$DIR\job.txt" "$H/job.txt" | Out-Null
  if ((Test-Path "$DIR\job.txt") -and ((Get-Item "$DIR\job.txt").Length -gt 0)) { $job = (Get-Content "$DIR\job.txt" -Raw); break }
  Start-Sleep -Seconds 30
}
if ($job -eq $null) { W "清单取不到（宿主未服务）⇒ 静默退出"; Remove-Item $lock -Force; exit 0 }
$wanted = @()
foreach ($ln in ($job -split '[\r\n]+')) {
  $t = $ln.Trim()
  if ($t.StartsWith("put ")) { $f = ($t -split '\s+'); $wanted += @{ name = $f[1]; sha = $f[2] } }
}
W ("清单 " + $wanted.Count + " 件")
HB ("p1 job " + $wanted.Count)
# ★v42（任务安排）：**快速通道 --phases**。
#   宿主侧 --phases 会把清单写成 phases.txt（同样走内容寻址清单，所以 sha 也对得上）；
#   这里读它，决定 p6/p7/p9 跑不跑。**缺文件 = 全跑**（与 --phases 默认一致）。
#   纪律：跳过的阶段必须在报告里写成 skipped_phases=[…]，且对应判据标 skipped（不是 pass/fail）——
#        "不测"与"通过"是两种完全不同的结论，绝不许混。
# ★v47（任务安排）：preattach —— 把介质附加挪到**驱动加载之前**（p4），绕开“危险窗口”。
#   危险窗口 = 我们的 FSD 已挂在这块卷上、介质却在附着那一刻；p4 时驱动还没加载 ⇒ 那是普通 VHD 附加。
#   v48：分档 1/2/3（1=只提前附加；2=+存储重扫描；3=+必要时一次 detach/attach）。
#   ★v49（任务安排）：解析要宽容，并且要自证（文件里是什么、解析成什么）。
#   起因（r83）：fetch preattach.txt ok=True 说明取件成功，但 p8 仍走 v45 的 mdi 等待
#   ⇒ 模式没生效。三种可能：CRLF/BOM/尾随空格、变量作用域、读取时机。
#   v49：① 解析前把非数字字符全部去掉（CRLF/BOM/空格都吃掉）；
#        ② p4 之前打一行 p4 v49 preattach_raw=[原文] parsed=<int> —— 下一轮一眼可判。
#   ★v51（任务安排，2026-11-22）：**解析必须挪到 p3 取件之后**。
#   根因（r85）：p1 就打了 preattach=0 / phases=全跑，而 preattach.txt / phases.txt 是 **p3 的 fetch 循环**
#   才下载的 ⇒ 解析时文件还不存在 ⇒ 必然 0 / 全跑。
#   教训（第四条纪律）：**值在什么时候才存在，和值是什么一样重要**。
#   这里只放默认值 + 一行明确标注“未取件、值待定”，真正的解析在 p3 fetch done 之后。
$script:PREATTACH = 0
$script:PREATTACH_RAW = "<未取件>"
$script:PHASES = @('p6', 'p7', 'p8', 'p9')
$script:PHASES_SKIPPED = @()
HB ("p1 phases: <未取件，值待定>（p3 取件后才解析；见 p3 v51 那行）")

# ---- 2. 幂等：作业身份 = sha256(job.txt 并 agent 字节)；同作业已完成则退出 ----
$sha = [Security.Cryptography.SHA256]::Create()
$ms = New-Object IO.MemoryStream
foreach ($buf in @([Text.Encoding]::UTF8.GetBytes($job), [IO.File]::ReadAllBytes($SELF))) { $ms.Write($buf, 0, $buf.Length) }
$jid = ([BitConverter]::ToString($sha.ComputeHash($ms.ToArray())) -replace "-", "").ToLower()
$last = if (Test-Path "$DIR\last_job.txt") { (Get-Content "$DIR\last_job.txt" -Raw).Trim() } else { "" }
if (($jid -eq $last) -and (Test-Path $REPORT)) { W "同作业已完成 ⇒ 退出"; Remove-Item $lock -Force; exit 0 }
$R.agent = @{ id = $jid; stamp = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss") }
# ★v42：跳过的阶段必须写进报告（不许静默跳过）。判据侧据此把对应条目标 skipped。
$R.agent.phases_run = $script:PHASES
$R.agent.phases_skipped = $script:PHASES_SKIPPED
# ★第⑴轮：把「本轮到底是重启了还是卡住了」变成可读事实。
#   d15 现场：访客一直没重启（卡死，不是 bugcheck）——以前只能靠日志推测。
try {
  $osb = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
  $R.agent.boot = $osb.LastBootUpTime.ToString("yyyy-MM-dd HH:mm:ss")
  $script:BOOT = $osb.LastBootUpTime
} catch { $R.agent.boot = "(读不到)" }

# ---- 3. 取件并逐件校验 sha256（坏件绝不用） ----
foreach ($w in $wanted) {
  $dst = "$DIR\" + $w.name
  $ok = $false
  if ((Hash $dst) -eq $w.sha) { $ok = $true; W ("取件 " + $w.name + " 本地已有且 sha 匹配 ⇒ 跳过下载") }
  for ($i = 0; $i -lt 3 -and -not $ok; $i++) {
    & curl.exe -s -m 900 -o $dst "$H/$($w.name)" | Out-Null
    if ((Hash $dst) -eq $w.sha) { $ok = $true; break }
  }
  $R.fetch[$w.name] = @{ sha256 = (Hash $dst); expect = $w.sha; ok = $ok }
  W ("取件 " + $w.name + " ok=" + $ok)
  if (-not $ok) { W "取件校验失败 ⇒ 中止"; Remove-Item $lock -Force; exit 1 }
  HBN ("p3 fetch " + $w.name + " ok=" + $ok)
}
HB "p3 fetch done"
# ★v51：**现在**才解析 preattach.txt / phases.txt（它们就是上面这个循环刚取回来的）。
$script:PREATTACH_RAW = "<文件不存在>"
try {
  if (Test-Path "$DIR\preattach.txt") {
    $script:PREATTACH_RAW = [string]((Get-Content "$DIR\preattach.txt" -Raw))
    $pv = 0
    $digits = ($script:PREATTACH_RAW -replace "[^0-9]", "")
    if (($digits -ne "") -and [int]::TryParse($digits, [ref]$pv)) {
      if ($pv -ge 1 -and $pv -le 3) { $script:PREATTACH = $pv }
    }
  }
} catch { }
$script:PHASES = @('p6', 'p7', 'p8', 'p9')
$script:PHASES_SKIPPED = @()
$script:PHASES_RAW = "<未取件>"
try {
  if (Test-Path "$DIR\phases.txt") {
    $script:PHASES_RAW = [string]((Get-Content "$DIR\phases.txt" -Raw))
    $ptxt = $script:PHASES_RAW.Trim()
    if ($ptxt) {
      $want = @($ptxt -split '[,;\s]+' | ForEach-Object { $_.Trim().ToLower() } | Where-Object { $_ })
      $keep = @($script:PHASES | Where-Object { $want -contains $_ })
      $script:PHASES_SKIPPED = @($script:PHASES | Where-Object { $want -notcontains $_ })
      if ($keep.Count -gt 0) { $script:PHASES = $keep }
    }
  }
} catch { }
# ★v52（设计批准）：probes —— 0 表示跳过"只服务判据取证、不改变状态"的子进程探针。
#   · p5.5 caps 的 whoami 三连 + 任务版（r88 就死在这里）
#   · p8 的 18 条判据探针块
#   保留：mount / volfs / dir / 负对照的状态改变步骤（那些是目标本身）。
$script:PROBES = 1
$script:PROBES_RAW = "<未取件>"
try {
  if (Test-Path "$DIR\probes.txt") {
    $script:PROBES_RAW = [string]((Get-Content "$DIR\probes.txt" -Raw))
    $pd = ($script:PROBES_RAW -replace "[^0-9]", "")
    if ($pd -eq "0") { $script:PROBES = 0 }
  }
} catch { }
# ★v54：attach 机制（diskpart 优先 / mdi 优先）。缺文件 = diskpart（v54 新默认）。
$script:ATTACH_MODE = "diskpart"
$script:ATTACH_RAW = "<未取件>"
try {
  if (Test-Path "$DIR\attach.txt") {
    $script:ATTACH_RAW = [string]((Get-Content "$DIR\attach.txt" -Raw))
    $am = ($script:ATTACH_RAW -replace "[^a-zA-Z]", "").ToLower()
    if ($am -eq "mdi") { $script:ATTACH_MODE = "mdi" }
  }
} catch { }
# ★v71（任务安排）：Plan B 第 2 步 —— 介质是"开机就存在的一块盘"，客机侧不许 attach。
$script:NO_ATTACH = 0
$script:NO_ATTACH_RAW = "<文件不存在>"
try {
  if (Test-Path "$DIR\no_attach.txt") {
    $script:NO_ATTACH_RAW = [string]((Get-Content "$DIR\no_attach.txt" -Raw))
    $nav = ($script:NO_ATTACH_RAW -replace "[^0-9]", "")
    if ($nav -eq "1") { $script:NO_ATTACH = 1 }
  }
} catch { }
$script:SECOND_DISK = 0
$script:SECOND_DISK_RAW = "<文件不存在>"
try {
  if (Test-Path "$DIR\second_disk.txt") {
    $script:SECOND_DISK_RAW = [string]((Get-Content "$DIR\second_disk.txt" -Raw))
    $sdv = ($script:SECOND_DISK_RAW -replace "[^0-9]", "")
    if ($sdv -eq "1") { $script:SECOND_DISK = 1 }
  }
} catch { }
# ★fast-vm（性能线）：挂载轮询预算。
#   p8 的 mounted 轮询与 p9 的 MountFail 轮询原来都写死 90 次 × 5 s：挂不上时各跑满 7.5 分钟。
#   关键：这是 Start-Sleep（不是 CPU），**换加速器也不会变快** —— 实测 WHPX 下 qemu 只占 0.04 核。
#   纪律：默认 90 ⇒ 不传这个文件时行为与原来逐字相同；传了才缩短，且把实际值写进报告。
$script:MOUNT_POLL = 90
$script:MOUNT_POLL_RAW = "<文件不存在>"
try {
  if (Test-Path "$DIR\mount_poll.txt") {
    $script:MOUNT_POLL_RAW = [string]((Get-Content "$DIR\mount_poll.txt" -Raw))
    $mpv = ($script:MOUNT_POLL_RAW -replace "[^0-9]", "")
    if ($mpv -ne "") {
      $mpn = [int]$mpv
      # 只允许 1..90：更大没有意义（那是变慢），0 会让"挂不上"变成必然。
      if ($mpn -ge 1 -and $mpn -le 90) { $script:MOUNT_POLL = $mpn }
    }
  }
} catch { }
# ★v81（任务安排，件 44 段 A）：VolScan 默认 0；要读扫描读数必须设 1，
#   而驱动在 DriverEntry 读这个参数 ⇒ 必须在驱动加载之前（p3）写。
$script:VOLSCAN = -1
$script:VOLSCAN_RAW = "<未取件>"
try {
  if (Test-Path "$DIR\volscan.txt") {
    $script:VOLSCAN_RAW = [string]((Get-Content "$DIR\volscan.txt" -Raw))
    $vsv = ($script:VOLSCAN_RAW -replace "[^0-9]", "")
    if ($vsv -eq "0") { $script:VOLSCAN = 0 } elseif ($vsv -eq "1") { $script:VOLSCAN = 1 }
  }
} catch { }
# ★v82（任务安排，件 53 段 B）：Claim 与 VolScan 同形 —— 驱动 DriverEntry 读 ⇒ 必须 p3 写。
$script:CLAIM = -1
$script:CLAIM_RAW = "<未取件>"
try {
  if (Test-Path "$DIR\claim.txt") {
    $script:CLAIM_RAW = [string]((Get-Content "$DIR\claim.txt" -Raw))
    $clv = ($script:CLAIM_RAW -replace "[^0-9]", "")
    if ($clv -eq "0") { $script:CLAIM = 0 } elseif ($clv -eq "1") { $script:CLAIM = 1 }
  }
} catch { }
# ★v69（任务安排）：Plan B 第 1 步 —— 把客机造的 medium.vhd 回传宿主（分块 base64 POST）。
$script:DUMP_MEDIUM = 0
try {
  if (Test-Path "$DIR\dump_medium.txt") {
    $dmv = ((Get-Content "$DIR\dump_medium.txt" -Raw) -replace "[^0-9]", "")
    if ($dmv -eq "1") { $script:DUMP_MEDIUM = 1 }
  }
} catch { }
# ★v62：attach 路径的 settle 秒数（默认 30；--attach-settle 可调）
$script:ATTACH_SETTLE = 30
$script:ATTACH_SETTLE_RAW = "<默认>"
try {
  if (Test-Path "$DIR\attach_settle.txt") {
    $script:ATTACH_SETTLE_RAW = [string]((Get-Content "$DIR\attach_settle.txt" -Raw))
    $asd = ($script:ATTACH_SETTLE_RAW -replace "[^0-9]", "")
    $asv = 0
    if (($asd -ne "") -and [int]::TryParse($asd, [ref]$asv)) { if ($asv -ge 0 -and $asv -le 600) { $script:ATTACH_SETTLE = $asv } }
  }
} catch { }
# ★v72（任务安排）：**三行自证之一** —— 取件之后、任何使用之前，无条件打出原文与解析值。
# ★v81：在 p3 写 VolScan（早于 p5 装驱动）并回读自证
if ($script:VOLSCAN -ge 0) {
  $vsp = "HKLM:\SYSTEM\CurrentControlSet\Services\stfs\Parameters"
  $vsW = 0; $vsErr = ""; $vsRead = "<未回读>"
  try {
    if (-not (Test-Path $vsp)) { New-Item -Path $vsp -Force -ErrorAction Stop | Out-Null }
    New-ItemProperty -Path $vsp -Name "VolScan" -Value ([int]$script:VOLSCAN) -PropertyType DWord -Force -ErrorAction Stop | Out-Null
    $vsW = 1
    $vsRead = [string]((Get-ItemProperty -Path $vsp -Name "VolScan" -ErrorAction Stop).VolScan)
  } catch { $vsErr = $_.Exception.Message }
  $R.agent.volscan = @{ raw = $script:VOLSCAN_RAW; want = $script:VOLSCAN; written = $vsW; readback = $vsRead; err = $vsErr }
  HB ("p3 v81 volscan_written=" + $vsW + " want=" + $script:VOLSCAN + " path=" + $vsp + "\VolScan readback=" + $vsRead + " err=" + $vsErr)
} else {
  HB ("p3 v81 volscan: raw=[" + ($script:VOLSCAN_RAW -replace "[\r\n]", "") + "] parsed=-1 ⇒ 不动 VolScan（保持驱动默认 0）")
}
# ★v82：p3 写 Claim（紧挨 volscan，同一时机）
if ($script:CLAIM -ge 0) {
  $clp = "HKLM:\SYSTEM\CurrentControlSet\Services\stfs\Parameters"
  $clW = 0; $clErr = ""; $clRead = "<未回读>"
  try {
    if (-not (Test-Path $clp)) { New-Item -Path $clp -Force -ErrorAction Stop | Out-Null }
    New-ItemProperty -Path $clp -Name "Claim" -Value ([int]$script:CLAIM) -PropertyType DWord -Force -ErrorAction Stop | Out-Null
    $clW = 1
    $clRead = [string]((Get-ItemProperty -Path $clp -Name "Claim" -ErrorAction Stop).Claim)
  } catch { $clErr = $_.Exception.Message }
  $R.agent.claim = @{ raw = $script:CLAIM_RAW; want = $script:CLAIM; written = $clW; readback = $clRead; err = $clErr }
  HB ("p3 v82 claim_written=" + $clW + " want=" + $script:CLAIM + " path=" + $clp + "\Claim readback=" + $clRead + " err=" + $clErr)
} else {
  HB ("p3 v82 claim: raw=[" + ($script:CLAIM_RAW -replace "[\r\n]", "") + "] parsed=-1 ⇒ 不动 Claim")
}
HB ("p3 v72 flags: no_attach_raw=[" + ($script:NO_ATTACH_RAW -replace "[\r\n]", "") + "] no_attach=" + [int]$script:NO_ATTACH + " second_disk_raw=[" + ($script:SECOND_DISK_RAW -replace "[\r\n]", "") + "] second_disk=" + [int]$script:SECOND_DISK + " preattach=" + [int]$script:PREATTACH + " probes=" + [int]$script:PROBES + " attach=" + $script:ATTACH_MODE)
HB ("p3 v51 preattach_raw=[" + ($script:PREATTACH_RAW.Replace([string][char]13, "<CR>").Replace([string][char]10, "<LF>")) + "] parsed=" + [int]$script:PREATTACH + " phases=[" + ($script:PHASES_RAW.Replace([string][char]13, "<CR>").Replace([string][char]10, "<LF>")) + "] phases_parsed=[" + ($script:PHASES -join ",") + "] skipped=[" + ($script:PHASES_SKIPPED -join ",") + "] probes_raw=[" + ($script:PROBES_RAW.Replace([string][char]13, "<CR>").Replace([string][char]10, "<LF>")) + "] probes=" + [int]$script:PROBES + " attach_raw=[" + ($script:ATTACH_RAW.Replace([string][char]13, "<CR>").Replace([string][char]10, "<LF>")) + "] attach=" + $script:ATTACH_MODE + " attach_settle_raw=[" + $script:ATTACH_SETTLE_RAW + "] attach_settle=" + [int]$script:ATTACH_SETTLE)
# ★v9（2026-11-19 设计批准）：**verifier 两段式**。
#   实测教训（r38）：Standard 设置的输出末尾明写「需要重新引导系统才能使更改生效」，
#   而那一轮四段 query 全是 "No drivers are currently verified." ⇒ 整轮 verifier 判定作废。
#   ⇒ 现在分两段：
#     第 1 段：query → 设置 Standard（/driver stfs.sys）→ 写标记（标记内容 = 本轮 stfs.sys 期望 sha，
#             跨轮不会误判）→ **释放流水线锁** → shutdown /r → 退出；
#     第 2 段（重启后自动拉起）：query → **必须证明 stfs.sys 已在验证列表**（否则本轮 verifier 作废，
#             但流程继续跑，如实记 verifier_stage=2-marker-but-not-on）→ 继续 p4..p10 → 收尾 reset。
# ★v14 ①（维护者 硬要求：**必须在 sc start 之前**）：重启后先把上一轮残留的 diag 整份捞走。
#   为什么必须早：我们的驱动在挂载/进门时会 flush 甚至清键（r28 见过 diag_before={}），
#   一旦 sc start 之后再读，读到的就是新一轮的空表 ⇒ 等于没做。
#   位置：p3 取件之后、p8 之前（离 sc start 还有全部 p4..p7）⇒ 满足"之前"。
$R.agent.diag_boot = DiagRawAll
$bc = BootCause
$R.agent.boot_cause = $bc
foreach ($k in @($R.agent.diag_boot.Keys)) {
  try { Post ("diag-boot-" + $k) (@{ at = (Get-Date).ToString("HH:mm:ss"); key = ("HKLM\SYSTEM\CurrentControlSet\Control\" + $k); rc = $R.agent.diag_boot[$k].rc; bytes = $R.agent.diag_boot[$k].bytes; text = $R.agent.diag_boot[$k].text } | ConvertTo-Json -Depth 4) } catch { }
}
# ★v16 ①（维护者 进攻要求）：把 MEMORY.DMP 前 64 KB 上传 —— DUMP_HEADER64 里有 bugcheck 记录，
#   verifier 常把违规描述塞在 header 的 Comment 区。这一份可能比再跑一轮更值钱。
try {
  $dmp = "$env:SystemRoot\MEMORY.DMP"
  if (Test-Path $dmp) {
    $fi = Get-Item $dmp
    $h = [IO.File]::OpenRead($dmp)
    $buf = New-Object byte[] 65536
    $got = $h.Read($buf, 0, 65536)
    $h.Close()
    $b64 = [Convert]::ToBase64String($buf[0..($got-1)])
    try { Post "memorydmp-head64k" (@{ size = $fi.Length; mtime = $fi.LastWriteTime.ToString("s"); n = $got; b64 = $b64 } | ConvertTo-Json -Compress) } catch { }
    HB ("p3 v16 MEMORY.DMP head n=" + $got + " size=" + $fi.Length + " mtime=" + $fi.LastWriteTime.ToString("HH:mm:ss"))
    $R.agent.memorydmp = @{ size = $fi.Length; mtime = $fi.LastWriteTime.ToString("s"); n = $got }
  } else { HB "p3 v16 MEMORY.DMP 不存在（本轮没崩过）" }
} catch { HB ("p3 v16 MEMORY.DMP 读取异常 " + $_.Exception.Message) }
$dbN = 0
foreach ($ln in (([string]$R.agent.diag_boot['StFSDiag'].text) -split "`n")) { if ($ln -match 'REG_(DWORD|QWORD|SZ)') { $dbN++ } }
$dbM = 0
foreach ($ln in (([string]$R.agent.diag_boot['StFSDiagMain'].text) -split "`n")) { if ($ln -match 'REG_(DWORD|QWORD|SZ)') { $dbM++ } }
HB ("p3 v14 diag-boot StFSDiag键数=" + $dbN + " Main键数=" + $dbM + " bytes=" + $R.agent.diag_boot['StFSDiag'].bytes)
HB ("p3 v14 boot_cause code=" + (Clip $bc.code 12) + " params=" + ($bc.params -join ",") + " rc=" + $bc.rc + " to=" + $bc.to)
$vmark = "$DIR\ver-set.txt"
$vcur = [string]$R.fetch["stfs.sys"].expect
if (-not $vcur) { $vcur = "<无>" }
$vprev = ""
try { if (Test-Path $vmark) { $vprev = ([string](Get-Content $vmark -Raw -ErrorAction SilentlyContinue)).Trim() } } catch { }
$vqb = VerQuery
$R.agent.verifier_boot = @{ rc = $vqb.rc; out = (Clip $vqb.out 6000); hit = (VerViolationHit $vqb.out); at = (Get-Date).ToString("HH:mm:ss") }
try { Post "verifier-boot" ([string]$vqb.out) } catch { }
$vhas = 0
if (([string]$vqb.out) -match "stfs") { $vhas = 1 }
$R.agent.verifier_was_enabled = $vhas
HB ("p3 verifier boot rc=" + $vqb.rc + " hasStfs=" + $vhas + " marker=" + (Clip $vprev 20) + " cur=" + (Clip $vcur 20) + " bytes=" + ([string]$vqb.out).Length)
# ★v10：**必须证明是本轮那组 flags**（维护者 硬要求：不能只看"stfs 在内"）。
$vexp = $script:VER_FLAGS.ToLower()
$vexpn = "0x" + ([Convert]::ToInt64($vexp, 16)).ToString("x8")
$vseen = (VerFlagsOf ([string]$vqb.out))
$R.agent.verifier_flags_expected = $vexpn
$R.agent.verifier_flags_seen = $vseen
$R.agent.verifier_flags_ok = ($vseen -ne "" -and ([Convert]::ToInt64($vseen, 16) -eq [Convert]::ToInt64($vexp, 16)))
HB ("p3 verifier flags 期望=" + $vexpn + " 实见=" + (Clip $vseen 12) + " ok=" + $R.agent.verifier_flags_ok)
if ($vhas -eq 1 -and $R.agent.verifier_flags_ok) {
  $R.agent.verifier_stage = "2-already-on"
  HB "p3 v10 第 2 段：verifier 已接管且 flags 与期望一致 ⇒ 本轮判定有效"
} elseif ($vhas -eq 1 -and (-not $R.agent.verifier_flags_ok)) {
  $R.agent.verifier_stage = "2-flags-mismatch"
  HB ("p3 v10 第 2 段：stfs 在验证列表，但 flags 与期望不一致（实见=" + (Clip $vseen 12) + " 期望=" + $vexpn + "）⇒ 本轮 verifier 判定作废，不据此下结论")
} elseif ($vprev -eq $vcur) {
  $R.agent.verifier_stage = "2-marker-but-not-on"
  HB "p3 v9 第 2 段：标记在但 verifier 未接管 ⇒ 本轮 verifier 判定作废（流程继续，不重启第二次）"
} else {
  $vs1 = VerSetFlags $script:VER_FLAGS
  $R.agent.verifier_stage = "1-set-and-reboot"
  $R.agent.verifier_stage1 = @{ rc = $vs1.rc; out = (Clip $vs1.out 3000); flags = $script:VER_FLAGS; at = (Get-Date).ToString("HH:mm:ss") }
  try { Post "verifier-stage1" ([string]$vs1.out) } catch { }
  try { Set-Content -Path $vmark -Value $vcur -Encoding ascii } catch { }
  HB ("p3 v10 第 1 段：verifier /flags " + $script:VER_FLAGS + " rc=" + $vs1.rc + " ⇒ 写标记并重启")
  try { if ($script:lock -and (Test-Path $script:lock)) { Remove-Item $script:lock -Force -ErrorAction SilentlyContinue; HB "p3 v9 已释放流水线锁（为重启让路）" } } catch { }
  # 复核：锁确实没了才重启（否则重启后新实例会被"已有活实例持锁"挡住 ⇒ 整轮空转）
  try { HB ("p3 v9 重启前锁仍在=" + ([bool](Test-Path $script:lock))) } catch { }
  try { Post "agent-stage1" ((@{ stage = 1; at = (Get-Date).ToString("HH:mm:ss"); expect = $vcur; verifier_rc = $vs1.rc; out = (Clip $vs1.out 1500) }) | ConvertTo-Json -Depth 4) } catch { }
  try { Uplog } catch { }
  & shutdown.exe /r /t 5 /f | Out-Null
  Start-Sleep -Seconds 8
  exit 0
}
# ---- 3.6 特权地面真值（B6 第四轮）：理论已经打架，只有「真 attach 的 rc」算数 ----
#   p0.5 实测：whoami /priv 说令牌**有** SeManageVolumePrivilege，而 AdjustTokenPrivileges
#   对同一特权报 1300（ERROR_NOT_ALL_ASSIGNED，等于「未分配」）。两者不可能同时为真，
#   而三次 attach 报 1314 又是历史事实 ⇒ 用一份介质**副本**做一次真 attach 当场判死：
#   第五轮：En() 在 1300 时附带 PrivAttrOf() 的令牌属性位（tok=0 在令牌但未启用 / tok=absent 真不在），当场定性。
#   rc=0 ⇒ 挂载能力已在手，直接继续（不重启）；rc≠0 ⇒ 按「授权已在本机策略里」重启**一次**刷新令牌；
#   已经重启过一次还失败 ⇒ 不再重启（避免死循环），照实跑完，让判据红得明明白白。
# ★2026-12-01（设计裁定步骤 2）：**热插拔窄步骤**（宿主 --hotplug-only 下发 hotplug.txt）。
#   只测「attach → 认到 → detach → 释放」这一件事，做完立刻上报并退出，**不进任何主路径相位**。
#   判据由宿主再判一遍（客机只给读数、不给结论）；红了不影响主路径的绿。
$script:HOTPLUG = 0
try {
  if (Test-Path "$DIR\hotplug.txt") {
    if ((([string](Get-Content "$DIR\hotplug.txt" -Raw)) -replace "[^0-9]", "") -eq "1") { $script:HOTPLUG = 1 }
  }
} catch { }
if ($script:HOTPLUG -eq 1) {
  $hpVhd = "$DIR\medium.vhd"
  $hp = @{ at = (Get-Date).ToString("HH:mm:ss"); vhd = "medium.vhd"; steps = @{} }
  $d0 = -1; $v0 = -1
  try { $d0 = @(Get-Disk -ErrorAction SilentlyContinue).Count } catch { }
  try { $v0 = @(Get-Volume -ErrorAction SilentlyContinue).Count } catch { }
  $hp.steps.pre = @{ disks = $d0; vols = $v0 }
  HB ("p-hotplug start（" + $hpVhd + "；disks=" + $d0 + " vols=" + $v0 + "）")
  # 唯一签名：同一块介质可能在别处还挂着（第二块盘/上一轮残留）⇒ 不给同签名双挂的机会。
  try { $hp.sig = [bool]($null -ne (PatchInPlace $hpVhd 440 ([byte[]](0xA5, 0xA6, 0xA7, 0xA8)))) } catch { $hp.sig = $false }
  $t0 = [Diagnostics.Stopwatch]::StartNew()
  $a = $null
  try { $a = Dp @("select vdisk file=$hpVhd", "attach vdisk") 5 } catch { $a = @{ rc = -1; out = $_.Exception.Message; to = $true } }
  $hp.steps.attach = @{ rc = [int]$a.rc; to = [bool]$a.to; el_s = [int]$t0.Elapsed.TotalSeconds; out = (Clip $a.out 200) }
  HB ("p-hotplug attach rc=" + $a.rc + " to=" + [bool]$a.to + " el=" + [int]$t0.Elapsed.TotalSeconds + "s")
  $d1 = -1; $v1 = -1
  try { $d1 = @(Get-Disk -ErrorAction SilentlyContinue).Count } catch { }
  try { $v1 = @(Get-Volume -ErrorAction SilentlyContinue).Count } catch { }
  $ia = $null
  try { $ia = [bool](Get-DiskImage -ImagePath $hpVhd -ErrorAction Stop).Attached } catch { }
  $hp.steps.post = @{ disks = $d1; vols = $v1; attached = $ia
                      recognized = (($d1 -gt $d0) -or ($v1 -gt $v0) -or ($ia -eq $true)) }
  HB ("p-hotplug 认到：disks " + $d0 + "→" + $d1 + " vols " + $v0 + "→" + $v1 + " Attached=" + [string]$ia)
  $t1 = [Diagnostics.Stopwatch]::StartNew()
  $de = $null
  try { $de = DetachVhd $hpVhd } catch { $de = @{ rc = -1; to = $true; locked = $true; out = $_.Exception.Message } }
  $hp.steps.detach = @{ rc = [int]$de.rc; to = [bool]$de.to; locked = [bool]$de.locked
                        el_s = [int]$t1.Elapsed.TotalSeconds; how = [string]$de.how; out = (Clip $de.out 200) }
  HB ("p-hotplug detach rc=" + $de.rc + " to=" + [bool]$de.to + " locked=" + [bool]$de.locked + " how=" + $de.how)
  # 「释放」要有界地看：先看 Attached，再看盘/卷计数回到基线（最多等 15 s）。
  $d2 = -1; $v2 = -1; $ia2 = $true
  for ($k = 0; $k -lt 15; $k++) {
    try { $d2 = @(Get-Disk -ErrorAction SilentlyContinue).Count } catch { }
    try { $v2 = @(Get-Volume -ErrorAction SilentlyContinue).Count } catch { }
    try { $ia2 = [bool](Get-DiskImage -ImagePath $hpVhd -ErrorAction Stop).Attached } catch { $ia2 = $false }
    if (($ia2 -eq $false) -and ($d2 -le $d0)) { break }
    Start-Sleep -Seconds 1
  }
  $hp.steps.after = @{ disks = $d2; vols = $v2; attached = $ia2
                       released = (($ia2 -ne $true) -and ($d2 -le $d0)) }
  HB ("p-hotplug 释放：disks " + $d1 + "→" + $d2 + " vols " + $v1 + "→" + $v2 + " Attached=" + [string]$ia2)
  # ---- C1..C4 观测（维护者 2026-12-01：逆 exfat/NTFS 实证）----
  #   纪律：**只观察、不改行为**；拿不到的键写 <缺失> ⇒ 该条记「未测」，不推断、不算过。
  #   C1（挂载前 CHECK_VERIFY）需要驱动新增行为 ⇒ 本步只记 未测（单独提交、单独判据）。
  $hp.c2 = @{}
  try {
    $dg2 = Diag $KD
    foreach ($kk in @('VpbInDev','MountVolVpbNull','DevObjNameLen','TargetStackSize','MountVolTgtStack','MountVolRc','MountTry','MvnEntryN','VpbTgtEqReal','VpbRealMe','VpbTgtMe')) { $hp.c2[$kk] = $dg2[$kk] }
    HB ('p-hotplug C2 diag: VpbInDev=' + [string]$dg2['VpbInDev'] + ' VpbNull=' + [string]$dg2['MountVolVpbNull'] + ' NameLen=' + [string]$dg2['DevObjNameLen'] + ' Stack=' + [string]$dg2['MountVolTgtStack'] + '/' + [string]$dg2['TargetStackSize'] + ' MountRc=' + [string]$dg2['MountVolRc'] + ' MountTry=' + [string]$dg2['MountTry'])
  } catch { $hp.c2.err = $_.Exception.Message }
  # C3：换介质（detach → 改签名 → 再 attach）之后看挂载/校验读数与 MOUNT_VOLUME 是否重发。
  $hp.c3 = @{}
  try {
    $mt0 = [int]$hp.c2['MountTry']; $mv0 = [int]$hp.c2['MvnEntryN']
    DetachVhd $hpVhd | Out-Null
    [void](PatchInPlace $hpVhd 440 ([byte[]](0xB1, 0xB2, 0xB3, 0xB4)))
    $a2 = Dp @("select vdisk file=$hpVhd", "attach vdisk") 5
    $hp.c3.attach2_rc = [int]$a2.rc; $hp.c3.attach2_to = [bool]$a2.to
    Start-Sleep -Seconds 3
    $dg3 = Diag $KD
    $hp.c3.mount_rc = $dg3['MountVolRc']; $hp.c3.verify_rc = $dg3['VerifyRc']; $hp.c3.wrong_vol = $dg3['WrongVolN']
    $hp.c3.mount_try_delta = ([int]$dg3['MountTry']) - $mt0
    $hp.c3.mvn_delta = ([int]$dg3['MvnEntryN']) - $mv0
    HB ('p-hotplug C3: MountRc=' + [string]$dg3['MountVolRc'] + ' VerifyRc=' + [string]$dg3['VerifyRc'] + ' MountTry+' + [string]$hp.c3.mount_try_delta + ' Mvn+' + [string]$hp.c3.mvn_delta)
    DetachVhd $hpVhd | Out-Null
  } catch { $hp.c3.err = $_.Exception.Message }
  # C4：**最小判据 = 100 次操作不崩**（不真拔盘：用 detach 让下层返错；驱动不可卸载，不测 unload）。
  $hp.c4 = @{ ops = 0; err_n = 0 }
  try {
    for ($q = 0; $q -lt 100; $q++) {
      try { [void][IO.Directory]::GetFileSystemEntries('\\?\GLOBALROOT\Device\StfsVolume0\') } catch { $hp.c4.err_n = [int]$hp.c4.err_n + 1 }
      $hp.c4.ops = $q + 1
    }
    HB ('p-hotplug C4: 100 次打开尝试完成 ops=' + $hp.c4.ops + ' 失败=' + $hp.c4.err_n + '（未崩）')
  } catch { $hp.c4.fatal = $_.Exception.Message }
  try { Post "hotplug" ($hp | ConvertTo-Json -Depth 6) } catch { }
  try { W ("p-hotplug done rc_attach=" + $hp.steps.attach.rc + " released=" + [string]$hp.steps.after.released) } catch { }
  try { Remove-Item $lock -Force -ErrorAction SilentlyContinue } catch { }
  exit 0
}

# ★2026-12-01（设计裁定步骤 1）：主路径不挂盘 ⇒ p3.6 的「真 attach 一次定特权」随之退出主路径。
#   覆盖没丢：attach 能力改由 --hotplug-only 窄步骤单测（它有自己的硬超时与独立结论）。
if ($script:PRIVPEND -and ($script:NO_ATTACH -eq 1)) {
  HB "p3.6 SKIPPED（no_attach：主路径不挂 VHD；attach 能力改由 --hotplug-only 单测）"
  $R.privprobe = @{ skipped = 1; why = "no_attach" }
} elseif ($script:PRIVPEND) {
  try {
    # 第⑩轮：探测副本按 pid 命名，并先清陈旧副本（d12 实测：旧 worker 死后 VHD 仍挂在内核里）
    $pp = "$DIR\m-probe-$PID.vhd"
    foreach ($stale in @(Get-ChildItem "$DIR\m-probe*.vhd" -ErrorAction SilentlyContinue)) {
      try { DetachVhd $stale.FullName | Out-Null } catch { }
      try { Remove-Item -LiteralPath $stale.FullName -Force -ErrorAction Stop } catch { }
    }
    Copy-Item -LiteralPath "$DIR\medium.vhd" -Destination $pp -Force
    # ★第㉔轮（d28 摘卷蓝屏的候选根因之一）：这一档以前直接把 medium.vhd 的**逐字节副本**
    #   attach 上去 ⇒ 同一磁盘签名在系统里同时出现两次，违反 Windows「同签名不得双挂」的铁律
    #   （agent 自己在 p7/p8/p9 都为此给每个副本打了唯一签名，唯独这里与 p5.5 漏了）。
    #   d28 现场：p3.6 attach+detach 之后，p7 摘 medium.vhd 时 vds.exe 在 IopParseDevice
    #   对同一 VPB 二次解引用 ⇒ 0x13A(Vpb_)。这里补打本档唯一签名（A1..A4），不新增任何判据。
    $ppSign = PatchInPlace $pp 440 ([byte[]](0xA1, 0xA2, 0xA3, 0xA4))
    $at = AttachVhd $pp
    $R.privprobe = @{ rc = $at.rc; how = $at.how; timed_out = [bool]$at.to; out = (Clip $at.out 300); sign = [bool]($null -ne $ppSign) }
    W ("p3.6 特权真值：attach rc=" + $at.rc + " how=" + $at.how + " mvp=" + $mvp + " out=" + (Clip $at.out 200))
    HB ("p3.6 priv probe rc=" + $at.rc + " how=" + $at.how + " mvp=" + $mvp)
    DetachVhd $pp | Out-Null
    if ($at.rc -eq 0) {
      ("ok " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")) | Out-File -FilePath "$DIR\priv.ok" -Encoding utf8
      $script:PRIVPEND = $false
      W "p3.6 特权真值：attach rc=0 ⇒ 挂载能力已在手，无需重启"
    } elseif (-not (Test-Path "$DIR\rebooted.flag")) {
      ("rebooted " + (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")) | Out-File -FilePath "$DIR\rebooted.flag" -Encoding utf8
      W "p3.6 特权真值：attach 失败 ⇒ 重启一次刷新令牌（授权已在策略里，本轮只重启一次）"
      Uplog
      HB "p3.6 reboot for priv"
      & shutdown.exe /r /t 5 /f | Out-Null
      Remove-Item $lock -Force
      exit 0
    } else {
      W "p3.6 特权真值：attach 仍失败，且本轮已重启过一次 ⇒ 不再重启，照实继续（判据会红，证据完整）"
      HB "p3.6 priv still failing"
    }
  } catch { W ("p3.6 特权真值异常：" + $_.Exception.Message) }
}

# ---- 4. 干净起点：任一 StFS 驱动已在内核 ⇒ 唯一复位手段是重启 ----
#    （DriverUnload=NULL 是设计选择；stfs/stfsbad 等都不可卸载）
$want = "$DIR\stfs.sys"
$inst = "$DRV\stfs.sys"
if ((Hash $want) -ne (Hash $inst)) { Copy-Item -LiteralPath $want -Destination $inst -Force; W "已更新 drivers\stfs.sys" }
$loaded = @()
foreach ($sv in @("stfs","stfsu","stfsx","stfsbad","stfsbad2")) {
  if ((Native "sc.exe" @("query", $sv)).out -match "RUNNING") { $loaded += $sv }
}
if ($loaded.Count -gt 0) {
  W ("已加载：" + ($loaded -join ",") + " ⇒ 重启（驱动故意不可卸载）")
  HB ("p4 reboot for " + ($loaded -join ","))
  Uplog
  & shutdown.exe /r /t 5 /f | Out-Null
  Remove-Item $lock -Force
  exit 0
}
HB "p4 no-driver-loaded"

# ---- 5. 起点清理：删残留服务、卸介质、清诊断键（判据必须只属本轮） ----
foreach ($sv in @("stfs","stfsu","stfsx","stfsbad","stfsbad2")) { Native "sc.exe" @("delete", $sv) | Out-Null }
# ★第㉓轮：这一档以前把结果丢掉（| Out-Null）⇒ d25/d26 只留下「rc=E_INVALIDARG」一行、没有原文。
#   现在如实记 rc/how/to/out：摘不干净时要能从报告直接看出是哪个机制、哪句报错。
$p4det = DetachVhd "$DIR\medium.vhd"
HB ("p4 detach medium rc=" + $p4det.rc + " how=" + $p4det.how + " to=" + $p4det.to + " out=" + (Clip $p4det.out 240))
# ★v47（任务安排）：**preattach —— 在驱动加载之前就把介质附加好**。
#   这时客机上没有任何我们的 FSD 在跑 ⇒ 这是一次**普通 VHD 附加**（历史上 4~5 s 成功；
#   p5.5 的 probe 就是同样情形下的证据），不在“危险窗口”里 ⇒ 可以放心用完整通道。
#   附加后**不再 detach**（本轮不测热插拔）；p8 也不再附加（见那里的 preattach 分支）。
#   默认（preattach=0）这一整段不执行，行为完全不变。
HB ("p4 v49 preattach_raw=[" + ($script:PREATTACH_RAW.Replace("`r", "\r").Replace("`n", "\n")) + "] parsed=" + [int]$script:PREATTACH)
if ($script:PREATTACH -ge 1) {
  # ★v60：附加前后各数一次 Get-Disk / Get-Volume —— **这是“状态真的变了”的独立证据**。
  #   （今晚第三次被“看起来成功”的读数骗：文案没更新 / pick_how 空 / 现在是 el_s=1 的“附加成功”。）
  $dN0 = -1; $vN0 = -1
  try { $dN0 = @(Get-Disk -ErrorAction SilentlyContinue).Count } catch { }
  try { $vN0 = @(Get-Volume -ErrorAction SilentlyContinue).Count } catch { }
  $paSw = [Diagnostics.Stopwatch]::StartNew()
  HB ("p4 v61 preattach start（驱动未加载；attach_mode=" + $script:ATTACH_MODE + " attach_raw=[" + $script:ATTACH_RAW + "] disks=" + $dN0 + " vols=" + $vN0 + "）：" + $MED)
  $paRes = $null
  try { $paRes = AttachVhdProg $MED 180 1 } catch { $paRes = @{ rc = -1; how = "exception"; out = $_.Exception.Message } }
  $paEl = [int]$paSw.Elapsed.TotalSeconds
  # ★v60：附加后的独立证据 —— 磁盘数、新盘、卷数
  $dN1 = -1; $vN1 = -1
  $newDisk = "<无>"
  try {
    $dk1 = @(Get-Disk -ErrorAction SilentlyContinue)
    $dN1 = $dk1.Count
    $newD = @($dk1 | Where-Object { $_.Number -ne 0 -and ($_.FriendlyName -notmatch "QEMU HARDDISK" -or $_.Number -gt 0) })
    $nd = @($dk1 | Where-Object { $_.Number -gt 0 -or ((($_.Location -match "medium") -or ([string]$_.BusType -eq "File Backed Virtual"))) })
    if ($nd.Count -gt 0) { $newDisk = ("#" + [string]$nd[0].Number + " size=" + [string]$nd[0].Size) }
  } catch { }
  try { $vN1 = @(Get-Volume -ErrorAction SilentlyContinue).Count } catch { }
  $paEffective = ($dN1 -gt $dN0) -and ($dN0 -ge 0) -and ($dN1 -ge 0)
  if (($dN1 -eq $dN0) -and ($dN0 -ge 0)) {
    HB ("p4 v60 *** WARN preattach_effective=0 *** disks " + $dN0 + "→" + $dN1 + " 没变 ⇒ 介质根本没附加，本轮后面所有读数都不要信")
  }
  $R.agent.preattach = @{ rc = $paRes.rc; how = $paRes.how; to = [bool]$paRes.to
                          el_s = $paEl; verified = $paRes.verified; out = (Clip $paRes.out 200)
                          disks_before = $dN0; disks_after = $dN1; vols_before = $vN0; vols_after = $vN1
                          new_disk = $newDisk; effective = $paEffective }
  HB ("p4 v60 preattach 自证：disks " + $dN0 + "→" + $dN1 + " vols " + $vN0 + "→" + $vN1 + " new_disk=" + $newDisk + " effective=" + $paEffective)
  HB ("p4 v47 preattach done rc=" + $paRes.rc + " how=" + $paRes.how + " el=" + $paEl + "s（此后本轮不再 detach）")
}
# ★第㉔轮：这三个变体副本在这一步**还不存在**（要到 p7/p8/p9 才由服务端下发）。
#   旧版对不存在的文件照样调 DetachVhd ⇒ 每个都要走满 dismount(90s)+diskpart(60s)+任务(60s)
#   才放弃，d28 现场白等约 5 分钟（trail 01:25:27 → 01:30:27）。这里先 Test-Path，
#   不存在就如实记 absent（判据不读这一项，纯省时间）。
$p4var = @{}
foreach ($vn in @("m-bad.vhd", "m-pos.vhd", "m-neg3.vhd")) {
  $vp = "$DIR$vn"
  if (Test-Path $vp) { $p4var[$vn] = (DetachVhd $vp).how } else { $p4var[$vn] = "absent" }
}
HB ("p4 detach variants " + (($p4var.GetEnumerator() | Sort-Object Name | ForEach-Object { $_.Key + "=" + $_.Value }) -join " "))
foreach ($k in @($KD, $KD1, $KD2)) { if (Test-Path $k) { Remove-Item $k -Recurse -Force } }
$R.clean = @{ devs0 = @(DevList); services_deleted = $true }
W ("清理完成 devs0=" + (@(DevList) -join ","))
HB ("p5 clean devs0=" + ($R.clean.devs0 -join ","))
# ---- 5.5 能力自检（只增加观测，不动任何判据）：脱壳令牌/会话、VDS 与计划任务服务、各挂载机制实测 ----
# ★v69：介质此刻已经造好（$MED = $DIR\medium.vhd）⇒ 在这里回传宿主（Plan B 第 1 步）。
#   每块 1 MB：读文件 → base64 → 写临时文件 → curl --data-binary @tmp（不走命令行长度上限）。
#   全程在"危险窗口"之外（此时没有任何东西附加过介质）。
# ★v70（任务安排）：**无条件自证**（r111 里 dump 一条没跑，而文件确实取到了）。
#   注意：此时 $MED 还没赋值（它在 p5.5 之后才 = "$DIR\medium.vhd"）—— 这是 v69 的一个隐患，
#   v70 直接硬编码同一路径（等价），并把"读到什么/解析成什么/文件在不在"全打出来。
$dmRaw = "<无文件>"
try { if (Test-Path "$DIR\dump_medium.txt") { $dmRaw = [string]((Get-Content "$DIR\dump_medium.txt" -Raw)) } } catch { }
$dmf = "$DIR\medium.vhd"
$dmExists = (Test-Path $dmf)
$dmLen0 = 0
if ($dmExists) { try { $dmLen0 = [long](Get-Item $dmf).Length } catch { $dmLen0 = -1 } }
HB ("p5 v70 dump_medium raw=[" + ($dmRaw -replace "[\r\n]", "") + "] parsed=" + [int]$script:DUMP_MEDIUM + " path=" + $dmf + " exists=" + $dmExists + " len=" + $dmLen0 + " preattach=" + [int]$script:PREATTACH + " probes=" + [int]$script:PROBES + " MED_is_empty=" + [string]([string]::IsNullOrEmpty([string]$MED)))
if ($script:DUMP_MEDIUM -eq 1) {
  $dmSw = [Diagnostics.Stopwatch]::StartNew()
  $dmOk = 0; $dmN = 0; $dmBytes = 0; $dmSha = "<未算>"; $dmErr = ""
  try {
    if (-not $dmExists) { throw ("med 不存在: " + $dmf) }
    $dmLen = $dmLen0
    $dmBytes = $dmLen
    $dmSha = (Hash $dmf)
    $chunk = 1048576
    $dmN = [int][math]::Ceiling($dmLen / $chunk)
    if ($dmN -lt 1) { $dmN = 1 }
    HB ("p5 v69 dump_medium start bytes=" + $dmLen + " sha=" + $dmSha + " chunks=" + $dmN)
    $fs = [IO.File]::OpenRead($dmf)
    $tmpB64 = "$DIR\dump_chunk.b64"
    try {
      $buf = New-Object byte[] $chunk
      for ($i = 0; $i -lt $dmN; $i++) {
        $rd = $fs.Read($buf, 0, $chunk)
        if ($rd -le 0) { break }
        $b64 = [Convert]::ToBase64String($buf, 0, $rd)
        [IO.File]::WriteAllText($tmpB64, $b64, [Text.Encoding]::ASCII)
        $u = $H + "/report/dump/medium/" + $i
        & curl.exe -s -m 60 --max-time 60 -X POST --data-binary "@$tmpB64" $u > $null 2>&1
        if (($i % 20) -eq 0) { HBX ("p5 v69 dump_medium " + $i + "/" + $dmN) }
      }
      $dmOk = 1
    } finally { try { $fs.Dispose() } catch { } ; try { Remove-Item $tmpB64 -Force -ErrorAction SilentlyContinue } catch { } }
  } catch { $dmErr = $_.Exception.Message }
  $R.agent.dump_medium = @{ ok = $dmOk; bytes = $dmBytes; sha256 = $dmSha; chunks = $dmN
                            el_s = [int]$dmSw.Elapsed.TotalSeconds; err = $dmErr }
  HB ("p5 v69 dump_medium done ok=" + $dmOk + " chunks=" + $dmN + " bytes=" + $dmBytes + " el=" + [int]$dmSw.Elapsed.TotalSeconds + "s err=" + $dmErr)
}
HB "p5.5 caps start"
$MED = "$DIR\medium.vhd"
$caps = @{}
$caps.sessionname = "$env:SESSIONNAME"
if ($script:PROBES -eq 0) {
  # ★v52：probes=0 ⇒ **整段 caps 探针跳过**（r88 就死在这里的 whoami 三连 + 任务版）。
  #   这些都是"只取证、不改状态"的调用，跳过不损失目标① 的任何信息（盘符在 p8 volfs 里判）。
  $caps.skipped = 1
  $R.caps = $caps
  HB "p5.5 v52 probes=0 ⇒ 跳过 caps 探针（whoami×3 + sc/schtasks/wevtutil + 任务版）"
} else {
$caps.user = (Native "whoami.exe" @("/user")).out
$caps.groups = Clip ((Native "whoami.exe" @("/groups")).out) 900
$caps.priv = Clip ((Native "whoami.exe" @("/priv")).out) 1200
$caps.priv_api = Clip $privlist 900
$caps.priv_held = Clip $privnow 900
$caps.svc_vds = ((Native "sc.exe" @("query", "vds")).out -split '[\r\n]+' | Where-Object { $_ -match "STATE|状态" }) -join " "
$caps.svc_schedule = ((Native "sc.exe" @("query", "schedule")).out -split '[\r\n]+' | Where-Object { $_ -match "STATE|状态" }) -join " "
$caps.fire_priv = if (Test-Path "$DIR\fire_priv.txt") { Clip (Get-Content "$DIR\fire_priv.txt" -Raw) 1300 } else { "(无)" }
$caps.task_tick = Clip ((Native "schtasks.exe" @("/query", "/tn", "stfs_e2e_tick", "/v", "/fo", "LIST")).out) 600
$caps.task_boot = Clip ((Native "schtasks.exe" @("/query", "/tn", "stfs_e2e_boot", "/v", "/fo", "LIST")).out) 400
$caps.evt = Clip ((Native "wevtutil.exe" @("qe", "System", "/c:3", "/rd:true", "/f:text")).out) 700
$tf = "$DIR\caps_task.txt"; $tc = "$DIR\caps_task.cmd"
if (Test-Path $tf) { Remove-Item $tf -Force }
@("whoami.exe /priv > $tf 2>&1", "whoami.exe /groups >> $tf 2>&1", "echo rc=%errorlevel% >> $tf") | Out-File -FilePath $tc -Encoding ascii
Native "schtasks.exe" @("/create", "/tn", "stfs_caps", "/tr", "cmd /c $tc", "/sc", "once", "/st", "23:59", "/ru", "SYSTEM", "/rl", "HIGHEST", "/f") | Out-Null
$caps.task_run = (Native "schtasks.exe" @("/run", "/tn", "stfs_caps")).rc
HB "p5.5 caps task probe start"
for ($i = 0; $i -lt 24; $i++) { Start-Sleep -Milliseconds 2500; if ((Test-Path $tf) -and ((Get-Content $tf -Raw) -match "rc=")) { break } }
Native "schtasks.exe" @("/delete", "/tn", "stfs_caps", "/f") | Out-Null
$caps.task_token = if (Test-Path $tf) { Clip (Get-Content $tf -Raw) 1200 } else { "(任务无输出)" }
# ★2026-12-01（设计裁定步骤 1）：主路径不挂盘 ⇒ caps 里的 attach/detach 探针退出主路径。
#   这些探针本来就是"只取证、不改状态"（见 v52 注释）；attach 能力改由 --hotplug-only 单测。
if ($script:NO_ATTACH -eq 1) {
  $caps.probe = @{ skipped = 1; why = "no_attach" }
  HB "p5.5 probe SKIPPED（no_attach：主路径不挂 VHD；attach 能力由 --hotplug-only 单测）"
} else {
$caps.probe = @{}
$caps.probe.diskpart = (Dp @("select vdisk file=$MED", "attach vdisk")).rc
Dp @("select vdisk file=$MED", "detach vdisk") | Out-Null
HB ("p5.5 probe diskpart=" + $caps.probe.diskpart)
$pd = DpTask @("select vdisk file=$MED", "attach vdisk") "pa"; $caps.probe.task = $pd.rc; $caps.probe.task_out = Clip $pd.out 260
DpTask @("select vdisk file=$MED", "detach vdisk") "pd" | Out-Null
HB ("p5.5 probe task=" + $caps.probe.task)
try { Mount-DiskImage -ImagePath $MED -ErrorAction Stop | Out-Null; $caps.probe.mountimage = 0; Dismount-DiskImage -ImagePath $MED -ErrorAction SilentlyContinue | Out-Null } catch { $caps.probe.mountimage = -1; $caps.probe.mountimage_err = Clip $_.Exception.Message 200 }
HB ("p5.5 probe mountimage=" + $caps.probe.mountimage + " err=" + (Clip $caps.probe.mountimage_err 100))
# ★第㉔轮：同上一条 —— 这一次 attach 用的是 medium.vhd 本体（签名与上面的副本相同），
#   若两者在同一时刻都在系统里，就构成"同签名双挂"。这里给本档一个唯一签名（D1..D4），
#   让 p3.6/p5.5 两次探测各自带着不同的磁盘标识，互不冲突。
$caps.probe.chain_sign = [bool]($null -ne (PatchInPlace $MED 440 ([byte[]](0xD1, 0xD2, 0xD3, 0xD4))))
$caps.probe.attach_chain = (AttachVhd $MED).how
HB ("p5.5 probe chain=" + $caps.probe.attach_chain)
}   # v2026-12-01：end of no_attach 判据块（主路径不挂盘时整段跳过）
$caps.detach = if (Test-Path "$DIR\detach.txt") { Clip (Get-Content "$DIR\detach.txt" -Raw) 500 } else { "(无)" }
$caps.worker_priv = if (Test-Path "$DIR\worker_priv.txt") { Clip (Get-Content "$DIR\worker_priv.txt" -Raw) 1100 } else { "(无)" }
$caps.worker_start = if (Test-Path "$DIR\worker_start.txt") { Clip (Get-Content "$DIR\worker_start.txt" -Raw) 400 } else { "(无)" }
$caps.worker_id = if (Test-Path "$DIR\worker_id.txt") { Clip (Get-Content "$DIR\worker_id.txt" -Raw) 700 } else { "(无)" }
$caps.seclogon = ((Native "sc.exe" @("query", "seclogon")).out -split '[\r\n]+' | Where-Object { $_ -match "STATE|状态" }) -join " "
$caps.d_stderr = if (Test-Path "$DIR\od.txt") { Clip (Get-Content "$DIR\od.txt" -Raw) 900 } else { "(无)" }
$caps.d_stderr2 = if (Test-Path "$DIR\od2.txt") { Clip (Get-Content "$DIR\od2.txt" -Raw) 900 } else { "(无)" }
if ($script:NO_ATTACH -ne 1) { DetachVhd $MED | Out-Null }
$R.caps = $caps
W ("能力自检 session=" + $caps.sessionname + " probe=" + ($caps.probe | ConvertTo-Json -Compress))
HB ("p5.5 caps probe=" + ($caps.probe | ConvertTo-Json -Compress))
}   # v52: end of probes>=1 caps block

# ---- 6. 负对照①：未签名 / 魔数坏的 .sys 必须装载失败（testsigning 也不许放行无签名） ----
if ($script:PHASES -notcontains 'p6') { HB "p6 SKIPPED（--phases 未列）" } else {
HB "p6 neg1 start"
foreach ($n in @(@{ sv = "stfsu"; f = "stfs-unsigned.sys" }, @{ sv = "stfsx"; f = "stfs-badmagic.sys" })) {
  $src = "$DIR\" + $n.f
  Copy-Item -LiteralPath $src -Destination "$DRV\$($n.f)" -Force
  Native "sc.exe" @("delete", $n.sv) | Out-Null
  $c = Native "sc.exe" @("create", $n.sv, "type=", "filesys", "start=", "demand", "binPath=", "\SystemRoot\System32\drivers\$($n.f)")
  $s = Native "sc.exe" @("start", $n.sv)
  $q = (Native "sc.exe" @("query", $n.sv)).out
  $R.neg1[$n.sv] = @{ file = $n.f; create_rc = $c.rc; create_out = $c.out; start_rc = $s.rc; start_out = $s.out; state = (($q -split '[\r\n]+') | Where-Object { $_ -match "STATE" }) -join " "; load_failed = ($s.rc -ne 0) }
  W ("负① " + $n.f + " create=" + $c.rc + " start=" + $s.rc + " " + $R.neg1[$n.sv].state)
  HBN ("p6 neg1 " + $n.sv + " start_rc=" + $s.rc)
  Native "sc.exe" @("delete", $n.sv) | Out-Null
}
HB "p6 neg1 done"
}

# ★v48（任务安排）：preattach 模式 >=2 ⇒ 驱动已注册，让 MountMgr **重新广播“卷到达”**。
#   背景（r82）：preattach=1 时 p4 附加，那时 FSD 还没注册 ⇒ 广播没人接；之后没有新事件 ⇒
#   驱动永远收不到 MOUNT_VOLUME ⇒ Mounted=False。重扫描就是为了补这一次广播。
#   读数：rescan_rc / rescan_el / mounted_after（做完立刻看 Mounted）。
# ★v55（任务安排，2026-11-22）：**preattach 之后用 mountvol 指向卷 GUID，触发 MOUNT_VOLUME 广播**。
#   背景（r92）：连 diskpart 也冻（冻在 rt_files）⇒ 在这台 TCG 客机上，**只要介质被附加，
#   存储栈就会在 45~55 s 内冻住整机**，用户态怎么改都救不了。
#   唯一安全路径：p4 提前附加（那时没驱动，1 s 完成）→ p6 驱动加载 → **用 MountMgr 的挂载点接口"认卷"**。
#   mountvol 是 MountMgr 的挂载点管理接口（不是 attach）：它让 MountMgr 去认这块卷，
#   而"认卷"正是触发 MOUNT_VOLUME 广播的路径之一；它不碰 VHD ⇒ 不进那个冻住的窗口。
#   读数：mntvol_rc / mntvol_el / mounted_after / letter / vol_guid。
if ($script:PREATTACH -ge 1) {
  $mvSw = [Diagnostics.Stopwatch]::StartNew()
  $mvRc = -1; $mvOut = ""; $mvGuid = ""; $mvLetter = ""
  # ★v56（任务安排，2026-11-22）：换"找卷"的方式 —— 不再按 FileSystem 找（循环依赖）。
  #   r93 现场：volfs_early = { stfs_n:0, total:3 } ⇒ Get-Volume 看到 3 个卷但**没一个 FileSystem=StFS**，
  #   因为卷正因为没挂上才没有 FS（在 Get-Volume 眼里是 RAW/空 FS）；而我们又用 FS=StFS 找它 ⇒ 鸡生蛋。
  #   v56 改成按"介质所在的盘"找：Get-Disk(Location/FriendlyName 含 medium.vhd 或 BusType=File Backed Virtual)
  #   → Get-Partition → Get-Volume -Partition → Path(\\?\Volume{…}\)；都不行再退"无字母且 FS 空"的那个。
  $mvDiskN = -1; $mvPartN = -1; $mvHow = "none"; $pickWhy = ""
  HB "p8 v56 mountvol 触发：按介质所在盘找卷 → 指派空闲字母 → 等 Mounted=1（最多 60 s）"
  try {
    $gvAll2 = @(Get-Volume -ErrorAction SilentlyContinue)
    $used2 = @($gvAll2 | Where-Object { $_.DriveLetter } | ForEach-Object { [string]$_.DriveLetter })
    foreach ($Lc in @("S","T","U","V","W","X","Y","Z")) {
      if ($used2 -notcontains $Lc) { $mvLetter = $Lc; break }
    }
    $dk = $null
    $diskWhy = ""
    try {
      $allDk = @(Get-Disk -ErrorAction SilentlyContinue)
      $byName = @($allDk | Where-Object {
        ($_.Location -match "medium") -or ($_.FriendlyName -match "medium") -or
        ([string]$_.BusType -eq "File Backed Virtual")
      })
      if ($byName.Count -gt 0) {
        $dk = $byName[0]
        $diskWhy = "disk: byName=" + $byName.Count
      } else {
        # ★v58：放宽 —— 按 Size 找与 medium.vhd 最接近的那块（文件大小可从 p4 取到；这里读 $MED 长度）
        $medLen = 0
        try { $medLen = [long](Get-Item $MED -ErrorAction SilentlyContinue).Length } catch { }
        if ($medLen -gt 0) {
          $bySize = @($allDk | Where-Object { $_.Size -gt 0 -and ([math]::Abs([long]$_.Size - $medLen) -lt (64MB)) })
          if ($bySize.Count -gt 0) {
            $dk = $bySize[0]
            $diskWhy = "disk: bySize=" + $bySize.Count + " medLen=" + $medLen
          }
        }
        if ($null -eq $dk) { $diskWhy = "disk: byName=0 bySize=0 total=" + $allDk.Count }
        # ★v59：把每块盘原样记下来（r95 里 disk_n=-1 说明按名字/BusType 全没命中，得看真实字段）
        $dkDump = @()
        foreach ($d1 in $allDk) {
          $dkDump += ("#" + [string]$d1.Number + " name='" + [string]$d1.FriendlyName +
                      "' bus=" + [string]$d1.BusType + " loc='" + [string]$d1.Location +
                      "' size=" + [string]$d1.Size + " op=" + [string]$d1.OperationalStatus)
        }
        $R.agent.disks = $dkDump
        for ($k2 = 0; $k2 -lt $dkDump.Count; $k2++) { HB ("p8 v59 disk[" + ($k2 + 1) + "] " + $dkDump[$k2]) }
      }
    } catch { $diskWhy = "disk: err=" + $_.Exception.Message }
    if ($null -ne $dk) {
      $mvDiskN = [int]$dk.Number
      $pt = @()
      try { $pt = @(Get-Partition -DiskNumber $mvDiskN -ErrorAction SilentlyContinue) } catch { }
      if ($pt.Count -gt 0) { $mvPartN = [int]$pt[0].PartitionNumber }
      if (($mvPartN -ge 0) -and ($pt.Count -gt 0)) {
        try {
          $vv = @(Get-Volume -Partition $pt[0] -ErrorAction SilentlyContinue) | Select-Object -First 1
          if ($null -ne $vv) {
            $mvGuid = [string]$vv.Path
            if ([string]::IsNullOrWhiteSpace($mvGuid)) { $mvGuid = [string]$vv.UniqueId }
            if (-not [string]::IsNullOrWhiteSpace($mvGuid)) { $mvHow = "disk" }
          }
        } catch { }
      }
      if ([string]::IsNullOrWhiteSpace($mvGuid)) {
        foreach ($p1 in $pt) {
          $ap = @($p1.AccessPaths | Where-Object { $_ -match "Volume" })
          if ($ap.Count -gt 0) { $mvGuid = [string]$ap[0]; $mvHow = "disk"; break }
        }
      }
    }
    # ★v58（任务安排）：**判据放宽到“能试”** —— 宁可试错一次，也不要因为太严而 pick_how=none。
    #   现场：volfs_early={stfs_n:0, total:3} ⇒ C:、D: 之外还有一个**没有盘符**的（我们的介质），
    #   而 Windows 对未格式化卷报的是 "RAW"，不是空串 ⇒ 旧的“FS 为空”判据没命中。
    if ([string]::IsNullOrWhiteSpace($mvGuid)) {
      $noLetter = @($gvAll2 | Where-Object { (-not $_.DriveLetter) -and (-not [string]::IsNullOrWhiteSpace([string]$_.Path)) })
      # ★v59：① 原样记下每一个 noLetter 卷（诊断；r95 只告诉我们“挑到 fs=NTFS”，不够）
      $nlDump = @()
      $ni = 0
      foreach ($v1 in $noLetter) {
        $ni++
        $nlDump += ("#" + $ni + " path=" + [string]$v1.Path + " fs='" + [string]$v1.FileSystem +
                    "' size=" + [string]$v1.Size + " remain=" + [string]$v1.SizeRemaining +
                    " drv=" + [string]$v1.DriveType + " op=" + [string]$v1.OperationalStatus)
      }
      $R.agent.noletters = $nlDump
      for ($k1 = 0; $k1 -lt $nlDump.Count; $k1++) { HB ("p8 v59 noLetter[" + ($k1 + 1) + "] " + $nlDump[$k1]) }
      # 介质虚拟大小（优先 Get-VHD，拿不到用文件长度）
      $medSz = 0
      try { $vhd1 = Get-VHD -Path $MED -ErrorAction SilentlyContinue; if ($null -ne $vhd1) { $medSz = [long]$vhd1.Size } } catch { }
      if ($medSz -le 0) { try { $medSz = [long](Get-Item $MED -ErrorAction SilentlyContinue).Length } catch { } }
      # ② 排除 NTFS（恢复/EFI 常是 NTFS/FAT32）与 <8MB（EFI 很小）
      $afterEx = @($noLetter | Where-Object {
        $fsU1 = ([string]$_.FileSystem).Trim().ToUpper()
        ($fsU1 -ne "NTFS") -and ([long]$_.Size -ge 8MB)
      })
      # ③ 按 Size 最接近 medSz
      $pick = $null
      if ($afterEx.Count -gt 0) {
        if ($medSz -gt 0) {
          $best = $null; $bestD = [long]::MaxValue
          foreach ($c1 in $afterEx) {
            $d1 = [math]::Abs([long]$c1.Size - $medSz)
            if ($d1 -lt $bestD) { $bestD = $d1; $best = $c1 }
          }
          $pick = $best
        } else { $pick = $afterEx[0] }
      }
      if ($null -ne $pick) {
        $mvGuid = [string]$pick.Path
        if ([string]::IsNullOrWhiteSpace($mvGuid)) { $mvGuid = [string]$pick.UniqueId }
        $mvHow = "size"
        $pickWhy = "noLetter=" + $noLetter.Count + " afterExclude=" + $afterEx.Count +
                   " chosen=" + $mvGuid + " size=" + [string]$pick.Size + " medSize=" + $medSz +
                   " fs='" + [string]$pick.FileSystem + "'"
      } else {
        $pickWhy = "none: noLetter=" + $noLetter.Count + " afterExclude=0 medSize=" + $medSz
      }
    }
    if ([string]::IsNullOrWhiteSpace($mvGuid)) {
      $gvSt2 = @($gvAll2 | Where-Object { [string]$_.FileSystem -eq "StFS" })
      if ($gvSt2.Count -gt 0) {
        $mvGuid = [string]$gvSt2[0].Path
        if ([string]::IsNullOrWhiteSpace($mvGuid)) { $mvGuid = [string]$gvSt2[0].UniqueId }
        $mvHow = "fs"
      }
    }
  } catch { $mvOut = "枚举失败:" + $_.Exception.Message }
  if (-not $pickWhy) { $pickWhy = $diskWhy }
  HB ("p8 v58 mountvol 准备: disk_n=" + $mvDiskN + " part_n=" + $mvPartN + " pick_how=" + $mvHow + " pick_why=[" + $pickWhy + "] vol_path='" + $mvGuid + "' letter='" + $mvLetter + "'")
  if ((-not [string]::IsNullOrWhiteSpace($mvGuid)) -and (-not [string]::IsNullOrWhiteSpace($mvLetter))) {
    $mntSpec = $mvLetter + ":"
    $mv = $null
    try { $mv = Native "mountvol.exe" @($mntSpec, $mvGuid) } catch { $mv = @{ rc = -1; out = $_.Exception.Message } }
    $mvRc = $mv.rc; $mvOut = (Clip $mv.out 200)
    HB ("p8 v57 mountvol 指派 rc=" + $mvRc + " target=" + $mntSpec + " guid=" + $mvGuid + " pick_how=" + $mvHow + " out=" + $mvOut)
    if ($mvRc -ne 0) {
      try { Native "mountvol.exe" @($mntSpec, "/p") | Out-Null } catch { }
      try { $mv = Native "mountvol.exe" @($mntSpec, $mvGuid) } catch { $mv = @{ rc = -1; out = "exception" } }
      $mvRc = $mv.rc; $mvOut = (Clip $mv.out 200)
      HB ("p8 v55 mountvol 重试(/p 后) rc=" + $mvRc + " out=" + $mvOut)
    }
  } else {
    # ★v57：文案必须带上 pick_how（r94 就是因为这里还写着 v55 的话，看起来像“没执行”）
    $mvOut = "pick_how=" + $mvHow + " guid='" + $mvGuid + "' letter='" + $mvLetter + "' pick_why=[" + $pickWhy + "] ⇒ 跳过 mountvol"
    HB ("p8 v58 mountvol 跳过: " + $mvOut + " pick_why=[" + $pickWhy + "]")
  }
  # ★v59：**不再读 diag（注册表）** —— r95 里 mounted_after 每次都是空串，说明那一步在窗口里挂了。
  #   改成只看“S: 这个字母有没有出现、FS 变没变”（Get-Volume，比 diag 轻；也是本地调用但只碰卷枚举）。
  $mvLast = -5
  $mvEl = 0
  $mtFinal = "<未测>"
  while ($mvEl -lt 60) {
    if (($mvEl - $mvLast) -ge 5) {
      $mvLast = $mvEl
      $now = "<未测>"
      try {
        $vvv = @(Get-Volume -DriveLetter $mvLetter -ErrorAction SilentlyContinue) | Select-Object -First 1
        if ($null -ne $vvv) { $now = "letter=Y fs='" + [string]$vvv.FileSystem + "' size=" + [string]$vvv.Size }
        else { $now = "letter=N" }
      } catch { $now = "<读失败>" }
      $mtFinal = $now
      HB ("p8 v59 mountvol 等待 " + $mvEl + "s/60s " + $now)
      if ($now -match "fs='(StFS|Stfs)'") { break }
    }
    Start-Sleep -Milliseconds 500
    $mvEl = [int]$mvSw.Elapsed.TotalSeconds
  }
  # ★v57：把"怎么找到的"也写进报告（否则只能从心跳反推）
  $R.agent.mntvol = @{ rc = $mvRc; el_s = [int]$mvSw.Elapsed.TotalSeconds; out = $mvOut
                       vol_guid = $mvGuid; letter = $mvLetter; mounted_after = $mtFinal
                       pick_how = $mvHow; disk_n = $mvDiskN; part_n = $mvPartN; pick_why = $pickWhy }
  HB ("p8 v57 mountvol done rc=" + $mvRc + " el=" + [int]$mvSw.Elapsed.TotalSeconds + "s mounted_after=" + $mtFinal + " letter='" + $mvLetter + "' pick_how=" + $mvHow + " disk_n=" + $mvDiskN + " part_n=" + $mvPartN)
}

if ($script:PREATTACH -ge 2) {
  $rsSw = [Diagnostics.Stopwatch]::StartNew()
  $rsRc = -1; $rsHow = ""
  HB ("p8 v48 preattach mode=" + $script:PREATTACH + " ⇒ 存储重扫描（Update-HostStorageCache + Get-Disk|Update-Disk），补一次卷到达广播")
  try {
    $rs = Native $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", "Update-HostStorageCache; Get-Disk | Update-Disk") 120000
    $rsRc = $rs.rc; $rsHow = "Update-HostStorageCache+Update-Disk"
  } catch { $rsRc = -1; $rsHow = "exception:" + $_.Exception.Message }
  $rsEl = [int]$rsSw.Elapsed.TotalSeconds
  $mtAfter = "<缺失>"
  try { $mtAfter = [string](Diag $KD)["Mounted"] } catch { }
  $R.agent.rescan = @{ rc = $rsRc; how = $rsHow; el_s = $rsEl; mounted_after = $mtAfter }
  HB ("p8 v48 rescan done rc=" + $rsRc + " el=" + $rsEl + "s mounted_after=" + $mtAfter + "（mode=" + $script:PREATTACH + "）")
  # ★v48 方案 B（mode=3）：重扫描仍没挂上 ⇒ **只做一次** detach + attach（两条都有界）。
  #   这一次发生在"驱动已加载"的窗口里 ⇒ 有风险，但只有一次，且 detach/attach 各自有上界。
  if (($script:PREATTACH -eq 3) -and ($mtAfter -ne "1")) {
    $bSw = [Diagnostics.Stopwatch]::StartNew()
    HB "p8 v48 mode=3 ⇒ rescan 未挂上，做一次 detach+attach（B 方案，各 60 s 上界）"
    $bd = $null; $ba = $null
    try { $bd = DetachVhd $MED $false } catch { $bd = @{ rc = -1; how = "exception" } }
    HB ("p8 v48 B detach rc=" + $bd.rc + " how=" + $bd.how)
    # ★v60：B 方案就是要真附加 ⇒ 必须传 Force=1（否则会被 preattach 跳过，等于没做）
    try { $ba = AttachVhdProg $MED 90 1 } catch { $ba = @{ rc = -1; how = "exception" } }
    HB ("p8 v48 B attach rc=" + $ba.rc + " how=" + $ba.how + " el=" + [int]$bSw.Elapsed.TotalSeconds + "s")
    $mtAfter2 = "<缺失>"
    try { $mtAfter2 = [string](Diag $KD)["Mounted"] } catch { }
    $R.agent.preattach_b = @{ detach_rc = $bd.rc; attach_rc = $ba.rc; how = $ba.how
                             el_s = [int]$bSw.Elapsed.TotalSeconds; mounted_after = $mtAfter2 }
    HB ("p8 v48 B done mounted_after=" + $mtAfter2)
  }
}

# ---- 7. 负对照②：坏 spdev 必须在第一个 I/O 之前被拒（IoReads 必须为 0） ----
#    顺序是判据的一部分：唯一的挂载触发是介质到达时的 IRP_MN_MOUNT_VOLUME 广播，
#    新加载的 FSD 不会被“补发”既有卷 ⇒ 变体必须先注册，介质后到达。
#    介质**原地打补丁**（不复制 152 MiB 副本：省内存压力与时间；每次挂载前都换磁盘签名）。
if (($script:PHASES -notcontains 'p7') -or ($script:PREATTACH -ge 1)) { HB "p7 SKIPPED（phases 未列 或 preattach>=1：preattach 下不摘介质）" } else {
HB "p7 neg2 start"
$MED = "$DIR\medium.vhd"
$bad1 = PatchInPlace $MED 440 ([byte[]](0x11, 0x22, 0x33, 0x44))
foreach ($n in @(@{ sv = "stfsbad"; f = "stfs-badspdev.sys" }, @{ sv = "stfsbad2"; f = "stfs-badspsize.sys" })) {
  Copy-Item -LiteralPath "$DIR\$($n.f)" -Destination "$DRV\$($n.f)" -Force
  Native "sc.exe" @("delete", $n.sv) | Out-Null
  $c = Native "sc.exe" @("create", $n.sv, "type=", "filesys", "start=", "demand", "binPath=", "\SystemRoot\System32\drivers\$($n.f)")
  # A/B（2026-11-14，维护者）：坏变体默认 RootSelfReport=1 ⇒ 会在 DriverEntry 里调 IoReportRootDevice，
  # 而我们已把 0xCA 夹到「DriverEntry 返回之后、AddDevice 之前」，那段唯一主动动作就是它。
  # 宿主放 rootself.txt 时把它覆盖成指定值，用来做“关掉 root 自报还崩不崩”的对照。
  if (Test-Path "$DIR\rootself.txt") {
    $rsv = ([string](Get-Content "$DIR\rootself.txt" -Raw -ErrorAction SilentlyContinue)).Trim()
    if ($rsv -ne "") {
      $rk = "HKLM\SYSTEM\CurrentControlSet\Services\" + $n.sv + "\Parameters"
      Native "reg.exe" @("add", $rk, "/v", "RootSelfReport", "/t", "REG_DWORD", "/d", $rsv, "/f") | Out-Null
      W ("neg2 " + $n.sv + " RootSelfReport=" + $rsv)
    }
  }
  $s = Native "sc.exe" @("start", $n.sv)
  $R.neg2[$n.sv + "_start_rc"] = $s.rc
  $R.neg2[$n.sv + "_start_out"] = $s.out
  HBN ("p7 neg2 " + $n.sv + " start_rc=" + $s.rc)
}
HB "p7 neg2 drivers loaded"
Post "trail-p7-pre" ($script:trail -join "`n")
Post "log-p7-pre" ([string](Get-Content $LOG -Raw -ErrorAction SilentlyContinue))
try { Uplog } catch { }
W ("负② pre-attach 设备=" + ((@(DevList)) -join ","))
HB "p7 neg2 pre-attach devs"
$at = AttachVhd $MED
$R.neg2.attach = @{ rc = $at.rc; out = $at.out; how = $at.how; timed_out = [bool]$at.to; medium_sha = $bad1 }
W ("负② attach rc=" + $at.rc + " how=" + $at.how + " to=" + [bool]$at.to + " out=" + (Clip $at.out 300))
Post "log-p7-post" ([string](Get-Content $LOG -Raw -ErrorAction SilentlyContinue))
HB ("p7 neg2 attach rc=" + $at.rc + " how=" + $at.how + " out=" + (Clip $at.out 200))
$offered = $false
for ($i = 0; $i -lt 60; $i++) {
  $d1 = Diag $KD1; $d2 = Diag $KD2
  if (($d1["MountCalls"] -eq 1) -or ($d2["MountCalls"] -eq 1)) { $offered = $true; break }
  if ($i % 6 -eq 0) { HBN ("p7 poll i=" + $i + " d1=" + ($d1 | ConvertTo-Json -Compress) + " d2=" + ($d2 | ConvertTo-Json -Compress)) }
  Start-Sleep -Seconds 5
}
$R.neg2.offered = $offered
# ★2026-11-19（设计批准 · 反例② 修法①）：**静置窗口抓拍**。
#   原来 offered 一为真就立刻读 bad/bad2 ⇒ 采样可能落在"某次挂载进门之后、失败出口之前"，
#   于是读到 MountFail=0 / StepTry=3 / StepOk=2（**进行中现场**），而真正的拒绝点没变
#   （旁证：两次跑 LedgerParseRc 都是 -20、CapacityFail 都缺失）。
#   现在：等 MountFailN **连续两次采样不再增长**（最多 60 s）才采信；并把"第一时间读到的"
#   另存 neg2.bad_immediate，供事后判"差异到底是采样时机还是拒绝点变了"（这是一次可执行的实验，
#   不是猜）。判据侧读 bad（settled），StepTry/StepOk 只作辅助读数。
$R.neg2.bad_immediate = Diag $KD1
$settle_from = [int]$R.neg2.bad_immediate["MountFailN"]
$settle_ok = $false
$prev_n = -1
$spent = 0
for ($j = 0; $j -lt 12; $j++) {
  Start-Sleep -Seconds 5
  $spent = ($j + 1) * 5
  $dx = Diag $KD1
  $dn = [int]$dx["MountFailN"]
  HBN ("p7 settle j=" + $j + " MountFailN=" + $dn + " (from " + $settle_from + ") StepTry=" + [string]$dx["StepTry"])
  if ($dn -eq $prev_n) { $settle_ok = $true; break }
  $prev_n = $dn
}
$R.neg2.bad_settled = Diag $KD1
$R.neg2.bad2_settled = Diag $KD2
$R.neg2.settle = @{ from = $settle_from; to = [int]$R.neg2.bad_settled["MountFailN"]; ok = $settle_ok;
                    waited_s = $spent; imm_step = [string]$R.neg2.bad_immediate["StepTry"];
                    settled_step = [string]$R.neg2.bad_settled["StepTry"];
                    imm_fail = [string]$R.neg2.bad_immediate["MountFail"];
                    settled_fail = [string]$R.neg2.bad_settled["MountFail"] }
HB ("p7 neg2 settle: from=" + $R.neg2.settle.from + " to=" + $R.neg2.settle.to + " ok=" + $R.neg2.settle.ok + " waited=" + $spent + "s imm=" + $R.neg2.settle.imm_fail + "/" + $R.neg2.settle.imm_step + " settled=" + $R.neg2.settle.settled_fail + "/" + $R.neg2.settle.settled_step)
# 判据读 settled 这份（不再读进行中那一刻的快照）
$R.neg2.bad = $R.neg2.bad_settled
$R.neg2.bad2 = $R.neg2.bad2_settled
# ★ 第⑪轮：顺带读**基键**——变体若再漏 TAG_BAD 标签就会污染基键，这里立刻可见。
$R.neg2.base_diag = Diag $KD
W "负② DevList 开始"
$R.neg2.devs = @(DevList)
W ("负② DevList 结束 n=" + $R.neg2.devs.Count)
W ("负② offered=" + $offered + " base=" + ($R.neg2.base_diag | ConvertTo-Json -Compress) + " bad=" + ($R.neg2.bad | ConvertTo-Json -Compress) + " bad2=" + ($R.neg2.bad2 | ConvertTo-Json -Compress))
HB ("p7 neg2 offered=" + $offered + " bad=" + ($R.neg2.bad | ConvertTo-Json -Compress) + " bad2=" + ($R.neg2.bad2 | ConvertTo-Json -Compress))
Post "trail-p7-end" ($script:trail -join "`n")
try { Uplog } catch { }
# ★第㉖轮：摘卷这一步以前**不留任何记录** —— 而 d25/d26/d28 三次蓝屏都紧跟在"摘卷之后"，
#   现场只能靠 trail 的最后一行的时刻去反推"崩在摘卷里"。现在如实记 rc/how/耗时：
#   how=locked 就是"四种动作都没让介质松手"，那正是下一步会踩到二次附加的前兆。
$td0 = Get-Date
$p7det = DetachVhd $MED
$R.neg2.detach = @{ rc = $p7det.rc; how = $p7det.how; to = [bool]$p7det.to; sec = [int]((Get-Date) - $td0).TotalSeconds; out = (Clip $p7det.out 240) }
HB ("p7 detach medium rc=" + $p7det.rc + " how=" + $p7det.how + " sec=" + $R.neg2.detach.sec)
}

# ---- 8. 正对照：签名驱动挂真盘，逐项与宿主 stfs_use 对照 ----
#    介质必须用**与负②不同的磁盘签名**（卷身份必须全新，否则挂载管理器会去重）
Prog "p8:start"
HB "p8 pos start"
# ★第⑰轮（B6 取证）：p8 开始前把当前 diag 键**整份存一份基线**（**不清键**，零判定影响）。
#   r18 新加的 Um*Ok 是自加载起累计的，有了这份基线就能按差值读出「正对照这一段」到底
#   发生了多少次用户态 CREATE / DIR / READ 完成——这正是 d20「DevList 恒空」要分辨的事实。
# ★维护者 2026-11-19（Round 13）：**防「件不对」的硬检查** —— 在客机里算一次已加载驱动的 sha256，
#   与宿主侧首屏 `[件] stfs.sys=…` 并列；不一致 ⇒ 后面所有读数**全部作废**。
#   起因：drv-win 对五个矛盾数的三种解释里，第二种就是"实际装上去的不是那个件"，而这条以前只能靠猜。
$inst = @{}
$inst.at = (Get-Date).ToString("HH:mm:ss")
foreach ($dp in @("C:\Windows\System32\drivers\stfs.sys", "$env:SystemRoot\System32\drivers\stfs.sys")) {
  if ($dp -and (Test-Path $dp)) {
    try { $inst.path = $dp; $inst.sha = (Get-FileHash $dp -Algorithm SHA256).Hash.ToLower(); $inst.len = (Get-Item $dp).Length; break }
    catch { $inst.err = $_.Exception.Message }
  }
}
if (-not $inst.sha) { $inst.err = "客机里找不到 stfs.sys（路径 C:\Windows\System32\drivers\）" }
$R.pos.installed_drv = $inst
HB ("p8 installed_drv: sha=" + $inst.sha + " len=" + $inst.len)
$R.pos.diag_before = Diag $KD
HB ("p8 pos diag_before=" + ($R.pos.diag_before | ConvertTo-Json -Compress))
# ★2026-12-01（维护者 第 1 件）：**换件成功必须是可判读数**。
#   机制（今晚查明）：sc delete 的 rc 原来被 | Out-Null 吞掉；若 delete 因"不可停/仍占用"失败，
#   同名 create 也失败 ⇒ sc start 起的是**那个还活着的旧服务** ⇒ 全程不报错，只是"新件没换上"。
#   现在：delete rc 落键；失败 ⇒ 走**换名分支**（新服务名 + 新文件名），绝不建同名。
$svcName = "stfs"
$drvFile = "stfs.sys"
$del = Native "sc.exe" @("delete", "stfs") 20000
$R.pos.svc_delete_rc = [int]$del.rc
$R.pos.svc_delete_out = (Clip $del.out 200)
HB ("p8 v93 sc delete stfs rc=" + $del.rc + " to=" + [bool]$del.to + " out=" + (Clip $del.out 120))
if ($del.rc -ne 0) {
  # delete 失败（1072 待删 / 1060 不在 / 其它）⇒ 名字仍被旧服务占着，**不能建同名**。
  $sfx = "x"
  try { $sfx = ([string]$R.agent.id).Substring(0, 8) } catch { }
  if (-not $sfx) { $sfx = [string](Get-Random -Minimum 1000 -Maximum 9999) }
  $svcName = "stfs_" + $sfx
  $drvFile = $svcName + ".sys"
  $srcDrv = "$DIR\stfs.sys"
  if (-not (Test-Path $srcDrv)) { $srcDrv = "$DRV\stfs.sys" }
  try { Copy-Item -LiteralPath $srcDrv -Destination "$DRV\$drvFile" -Force } catch { HB ("p8 v93 换名分支：驱动副本失败 " + $_.Exception.Message) }
  HB ("p8 v93 delete 失败 ⇒ 换名分支：svc=" + $svcName + " file=" + $drvFile + "（不再建同名）")
  $R.pos.svc_rename_branch = 1
} else {
  $R.pos.svc_rename_branch = 0
}
HB ("p8 v93 本轮服务名=" + $svcName + " 文件名=" + $drvFile)
# ★2026-11-15（维护者）：主驱动参数 —— `MgrProbe=1` 打开“按 UNIQUE_ID 向 MountMgr 查点表并自建卷符号链接”的回退。
#   起因：正对照卷已挂上（MountVolRc=0 / MountLive=1），MOUNTDEV 四问也被答（ProvNameQ=ProvIdQ=1），
#   但 MgrQPtN=0（MountMgr 点表里没有我们）⇒ 用户态一个 DOS 名都没有（mount_letter=0）。
#   代码里这条路（stfs_win.c:6258-6300）默认关着（g_stfs_mgrprobe=0），而注释记载它曾经把点表查成 2 条并
#   由驱动自建 \??\Volume{GUID} 链接 —— 0x7F 分区没有卷 devnode，正是它要兜的场景。
#   只加参数、不改判据；开了之后若仍红，读数会告诉我们卡在自建链接那一步。
$rkMain = "HKLM\SYSTEM\CurrentControlSet\Services\" + $svcName + "\Parameters"
Native "reg.exe" @("add", $rkMain, "/v", "MgrProbe", "/t", "REG_DWORD", "/d", "1", "/f") | Out-Null   # Round 4：回到 1（已刻画状态）
Native "reg.exe" @("add", $rkMain, "/v", "ChildVol", "/t", "REG_DWORD", "/d", "0", "/f") | Out-Null
# ★维护者 2026-11-19（A/B 实验）：`FsdoAttach=0` = 同一件里**只关 attach 开关**，用来隔离崩溃引入者。
#   路径与代码一致：`HKLM\SYSTEM\CurrentControlSet\Services\stfs\Parameters`（与上面 `$rkMain` 同一个键，
#   也正是脚本在别处写 `RwMount` 的那个键）。只有设了环境变量才写 ⇒ 默认行为不变。
# **跨机器传参的正确通道**（维护者 2026-11-19 认定）：agent 脚本本身就是 payload，
#   `MgrProbe` 就是这么写死的 ⇒ `FsdoAttach` 也必须走**同一个通道**（改这个文件），
#   **不能用 host 的 `$env:`**（agent 在客机里由任务计划器拉起，环境是客机的——今晚已因此作废一轮）。
#   `$FSDO_ATTACH` 留空 = 不写（默认行为）；设成 0/1 = 显式下发该值。
$FSDO_ATTACH = ""    # ← 件 9 轮：**保持默认（attach 开）**，否则没有 PnP 流量，PnpFwdNullSkip 永远不会被踩
if ($FSDO_ATTACH -ne "") {
  Native "reg.exe" @("add", $rkMain, "/v", "FsdoAttach", "/t", "REG_DWORD", "/d", $FSDO_ATTACH, "/f") | Out-Null
  W ("main driver FsdoAttach=" + $FSDO_ATTACH + "（经 agent payload 下发）")
}
W "main driver ChildVol=0"
W "main driver MgrProbe=1"
# ★v12（2026-11-20 维护者）：**不加任何开关** —— 上一轮 VpbFree=0 的实验作废（free_vpb 分支从未执行，
#   崩点在 attach 路径），所以这里回到"不写 VpbFree"的默认状态（驱动侧默认 1 = 现状）。
#   这一轮**只换 verifier flags 一行**（0x9 → 0x1：只开特殊池）。
# ★v9：p8 只**核对** verifier 状态（设置已在第 1 段做过 + 重启；这里**不再设置**，
#   否则又会要求重启 —— r38 的坑）。第 2 段开头已证明接管（verifier_stage=2-already-on）。
$vq0 = VerQuery
$R.agent.verifier_baseline = @{ rc = $vq0.rc; out = (Clip $vq0.out 4000); hit = (VerViolationHit $vq0.out); stage = $R.agent.verifier_stage }
try { Post "verifier-baseline" ([string]$vq0.out) } catch { }
$vhas2 = 0
if (([string]$vq0.out) -match "stfs") { $vhas2 = 1 }
$vseen2 = (VerFlagsOf ([string]$vq0.out))
$R.agent.verifier_baseline_flags_seen = $vseen2
HB ("p8 verifier check stage=" + $R.agent.verifier_stage + " hasStfs=" + $vhas2 + " flags=" + (Clip $vseen2 12) + " bytes=" + ([string]$vq0.out).Length)
if (($R.agent.verifier_stage -eq "2-already-on") -and ($vhas2 -eq 0)) {
  HB "p8 v10 警告：第 2 段开头说已接管，但 p8 复核看不到 stfs ⇒ verifier 状态在途中变了（如实记，不改判定）"
}
if ($vseen2 -ne "" -and ([Convert]::ToInt64($vseen2, 16) -ne [Convert]::ToInt64($script:VER_FLAGS, 16))) {
  HB ("p8 v10 警告：flags 在 p8 变成 " + $vseen2 + "（期望 " + $script:VER_FLAGS + "）⇒ 本轮实验有效性存疑，如实记")
}
$c = Native "sc.exe" @("create", $svcName, "type=", "filesys", "start=", "demand", "binPath=", ("\SystemRoot\System32\drivers\" + $drvFile))
$R.pos.svc_create_rc = [int]$c.rc
$R.pos.svc_create_out = (Clip $c.out 240)
HB ("p8 v93 sc create " + $svcName + " rc=" + $c.rc + " out=" + (Clip $c.out 120))
# ★v92（任务安排，段 B 正路）：provider 角色由**服务名**判定（RegistryPath 以 \stfsvol 结尾）；
#   provider 起总线 FDO，StfsWinProvCreateChildById 可建 child PDO（有 devnode）。
#   现有 e2e 从没装过 stfsvol ⇒ 运行期 bus 不存在 ⇒ 这条正路一直没被走到。
#   ① 先写 claim 侧开关（驱动 DriverEntry 读 ⇒ 必须在 sc start stfs 之前）
$pcPath = "HKLM:\SYSTEM\CurrentControlSet\Services\" + $svcName + "\Parameters"
$pcRc = -1; $pcRead = "<未回读>"; $pcErr = ""
try {
  if (-not (Test-Path $pcPath)) { New-Item -Path $pcPath -Force -ErrorAction Stop | Out-Null }
  New-ItemProperty -Path $pcPath -Name "ProvChild" -Value 1 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
  $pcRc = 0
  $pcRead = [string]((Get-ItemProperty -Path $pcPath -Name "ProvChild" -ErrorAction Stop).ProvChild)
} catch { $pcErr = $_.Exception.Message }
$R.pos.provchild_rc = $pcRc
$R.pos.provchild_readback = $pcRead
HB ("p8 v92 provchild: rc=" + $pcRc + " readback=" + $pcRead + " err=" + $pcErr)
$s = Native "sc.exe" @("start", $svcName) 30000
$q = Native "sc.exe" @("query", $svcName)
# ★2026-12-01（维护者 第 1 件②）：start 的 rc 升为一等读数。
#   1056=已在运行（**旧件还在**）/ 1072=已标记删除 / 1052=服务不可停 / 0=这次真起来了。
$R.pos.svc_start_rc = [int]$s.rc
$R.pos.svc_start_to = [bool]$s.to
$R.pos.svc_start_out = (Clip $s.out 240)
HB ("p8 v93 sc start " + $svcName + " rc=" + $s.rc + " to=" + [bool]$s.to + "（1056=已运行/1072=待删/1052=不可停/0=新起） out=" + (Clip $s.out 120))
# ★2026-12-01（gate-line 取证；不改任何判据）：主键 StFSDiag 为什么读不到？
#   驱动 stfs_win.c 记过「主键 rc=1 读不到、变体键可读」⇒ 怀疑建键时的 SD/DACL 不同。
#   在驱动刚起来之后，把四个键的 reg query rc + 是否存在 + DACL(SDDL) 全记一份 ⇒ 一次定案。
$aclF = @{}
foreach ($kn in @("StFSDiag", "StFSDiagMain", "StFSDiagBad", "StFSDiagBad2")) {
  $pth = "HKLM\SYSTEM\CurrentControlSet\Control\" + $kn
  $rq = Native "reg.exe" @("query", $pth) 8000
  $e = @{ rc = [int]$rq.rc; to = [bool]$rq.to; out = (Clip ([string]$rq.out) 200) }
  try {
    $it = Get-Item -LiteralPath ("HKLM:\SYSTEM\CurrentControlSet\Control\" + $kn) -ErrorAction Stop
    $acl = Get-Acl -LiteralPath ("HKLM:\SYSTEM\CurrentControlSet\Control\" + $kn) -ErrorAction Stop
    $e.exists = 1
    $e.values = @($it.GetValueNames()).Count
    $e.sddl = [string]$acl.Sddl
    $e.owner = [string]$acl.Owner
  } catch { $e.exists = 0; $e.err = [string]$_.Exception.Message }
  $aclF[$kn] = $e
  HB ("p8 acl " + $kn + " rc=" + $e.rc + " exists=" + $e.exists + " sddl=" + ([string]$e.sddl))
}
$R.pos.acl_forensics = $aclF
$aclF["DiagEmptyN"] = [int]$script:DiagEmptyN
$aclF["DiagRegFallbackN"] = [int]$script:DiagRegFallbackN
$aclF["DiagSrc"] = [string]$script:DiagSrc
$aclF["DiagRegRc"] = [int]$script:DiagRegRc
$aclF["DiagRegOutLen"] = [int]$script:DiagRegOutLen
$R.pos.diag_empty_n = [int]$script:DiagEmptyN
$R.pos.diag_reg_fallback_n = [int]$script:DiagRegFallbackN
HB ("p8 counters DiagEmptyN=" + $script:DiagEmptyN + " DiagRegFallbackN=" + $script:DiagRegFallbackN)
try { Post "pos-acl" ($aclF | ConvertTo-Json -Depth 5 -Compress) } catch { }
# ★v92：装并启动 provider 服务（用同一个 driver 文件；服务名决定 provider 角色）
$pvC = Native "sc.exe" @("create", "stfsvol", "type=", "kernel", "start=", "demand", "binPath=", "\SystemRoot\System32\drivers\stfs.sys")
$pvS = Native "sc.exe" @("start", "stfsvol")
$pvQ = Native "sc.exe" @("query", "stfsvol")
$R.pos.svc_prov_create_rc = $pvC.rc
$R.pos.svc_prov_start_rc = $pvS.rc
$R.pos.svc_prov_state = ((($pvQ.out -split '[\r\n]+') | Where-Object { $_ -match "STATE" }) -join " ")
$R.pos.svc_prov_create_out = (Clip $pvC.out 200)
$R.pos.svc_prov_start_out = (Clip $pvS.out 200)
HB ("p8 v92 prov svc: create_rc=" + $pvC.rc + " start_rc=" + $pvS.rc + " state=" + $R.pos.svc_prov_state + " create_out=" + (Clip $pvC.out 120) + " start_out=" + (Clip $pvS.out 120))
$R.pos.service = @{ svc = $svcName; file = $drvFile; rename_branch = $R.pos.svc_rename_branch;
                     delete_rc = $R.pos.svc_delete_rc; create_rc = $c.rc; create_out = (Clip $c.out 240);
                     start_rc = $s.rc; start_out = (Clip $s.out 240); start_to = [bool]$s.to;
                     new_proof = $R.pos.svc_new_proof; new_proof_key = $proofKey;
                     query = (($q.out -split '[\r\n]+') | Where-Object { $_ -match "STATE|TYPE" }) -join " " }
$R.pos.diag_loaded = Diag $KD
# ★2026-12-01（维护者 第 1 件③）：**新件自证**。
#   服务起来了 ≠ 新件上去了（sc start 可能只是把旧服务拉起来）。读一个"只有新件才有"的键：
#   默认 CurVolSecLo；可用 $DIR\newproof.txt 指定别的键名（宿主 --newproof-key）。
$proofKey = "CurVolSecLo"
try {
  if (Test-Path "$DIR\newproof.txt") {
    $t = (Get-Content "$DIR\newproof.txt" -Raw)
    if ($t -and $t.Trim()) { $proofKey = $t.Trim() }
  }
} catch { }
$dgNp = Diag $KD
$npVal = $dgNp[$proofKey]
$hasProof = ($null -ne $npVal)
$R.pos.svc_new_proof = if ($hasProof) { 1 } else { 0 }
$R.pos.svc_new_proof_key = $proofKey
$R.pos.svc_new_proof_val = [string]$npVal
HB ("p8 v93 SvcNewProof=" + [int]$R.pos.svc_new_proof + " key=" + $proofKey + " val=" + [string]$npVal + " start_rc=" + $R.pos.svc_start_rc)
if (-not $hasProof) {
  # 没有自证 ⇒ 视为"没换上"（旧件仍在）。按 设计要求：**直接失败，不跑后续判据**。
  HB ("p8 v93 *** 换件自证失败：svc=" + $svcName + " start_rc=" + $R.pos.svc_start_rc + "，且键 " + $proofKey + " 不存在 ⇒ 判定为旧件仍在，p8 中止 ***")
  try { Post "pos-svcproof" (@{ ok = 0; svc = $svcName; start_rc = $R.pos.svc_start_rc; proof_key = $proofKey } | ConvertTo-Json -Compress) } catch { }
  try { PostReport ("p8 换件自证失败：服务 " + $svcName + "（start_rc=" + $R.pos.svc_start_rc + "），且新件键 " + $proofKey + " 不存在 ⇒ 视为旧件仍在（这是装置没换件，不是判据失败）") } catch { }
  try { Remove-Item "$DIR\lock" -Force -ErrorAction SilentlyContinue } catch { }
  exit 1
}
HB ("p8 pos service start_rc=" + $s.rc)
# ★v79（任务安排）：**把"盘在不在 / 分区在不在"提到 p8 第一件事**（在任何 if/早退之前）。
#   r118 现场：v74/v78 两段 dump 一行没打、agent.disks/parts = null ⇒ 它们被放在
#   "选到设备路径才执行"的块里（no_attach + probes=0 时 $dev 为空 ⇒ 整块跳过）。
#   现在无条件、无依赖：Get-Disk 与 Get-Partition 各 dump 一遍，异常也打出来（不静默 catch）。
HB "p8 v79 disk/part dump start（无条件，任何路径都跑）"
$dkAll = @()
try {
  $dkAll = @(Get-Disk -ErrorAction Stop | ForEach-Object {
    "#" + [string]$_.Number + " name='" + [string]$_.FriendlyName + "' bus=" + [string]$_.BusType +
    " size=" + [string]$_.Size + " loc='" + [string]$_.Location + "' op=" + [string]$_.OperationalStatus
  })
} catch { HB ("p8 v79 *** Get-Disk 异常: " + $_.Exception.Message + " ***") }
$R.agent.disks = $dkAll
for ($kd = 0; $kd -lt $dkAll.Count; $kd++) { HB ("p8 v79 disk[" + ($kd + 1) + "] " + $dkAll[$kd]) }
if ($dkAll.Count -le 1) { HB ("p8 v79 *** WARN disks=" + $dkAll.Count + " ⇒ 只有系统盘 ***") }
$R.agent.parts = @()
try {
  foreach ($dk1 in @(Get-Disk -ErrorAction Stop)) {
    $dn1 = [int]$dk1.Number
    $ps1 = @()
    try { $ps1 = @(Get-Partition -DiskNumber $dn1 -ErrorAction SilentlyContinue) } catch { }
    if ($ps1.Count -eq 0) {
      $line1 = "disk=" + $dn1 + " num=<无> （该盘没有可见分区）"
      HB ("p8 v79 part " + $line1); $R.agent.parts += $line1
      continue
    }
    foreach ($pt1 in $ps1) {
      $ap1 = @($pt1.AccessPaths) -join ";"
      $line1 = "disk=" + $dn1 + " num=" + [string]$pt1.PartitionNumber + " type=" + [string]$pt1.Type +
               " gpt=" + [string]$pt1.GptType + " size=" + [string]$pt1.Size + " offset=" + [string]$pt1.Offset +
               " access=[" + $ap1 + "]"
      HB ("p8 v79 part " + $line1); $R.agent.parts += $line1
    }
  }
} catch { HB ("p8 v79 *** Get-Partition 异常: " + $_.Exception.Message + " ***") }
HB ("p8 v79 disks=" + $dkAll.Count + " parts=" + @($R.agent.parts).Count)
# ★v80（任务安排，件 44）：独立读数通道 —— 把"读数通道挂了"与"被测功能挂了"分开。
#   背景：件 39/42/43 三轮 diag 全空，件 40（scan 关）有 62 键 ⇒ diag 只有一条落盘通道
#   （100 ms pump + 每 100 轮重开键/全量重发布），而 harness 在 p5.1 会删掉 StFSDiag
#   ⇒ 每次改扫描触发时刻，恰好换了一个"读到空窗口"的时刻。
#   两段纯读：① StFSDiagScan 整键（DWORD 原样）；② Test-Path 判 StFSDiag 是否存在。
$R.pos.scantrace = @{}
$stKeys = @("ScanStep","DiagBeat","ScanDiskN","ScanPartN","ScanStfsN","ScanHitLba0","ScanLastRc")
$stLine = @()
try {
  $sk = Get-Item -Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagScan" -ErrorAction Stop
  foreach ($kn in $sk.GetValueNames()) {
    try { $R.pos.scantrace[$kn] = $sk.GetValue($kn, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) } catch { }
  }
} catch { $R.pos.scantrace["_err"] = $_.Exception.Message }
foreach ($kn in $stKeys) {
  if ($R.pos.scantrace.ContainsKey($kn)) { $stLine += ($kn + "=" + [string]$R.pos.scantrace[$kn]) }
  else { $stLine += ($kn + "=<缺失>") }
}
$R.pos.scantrace_n = @($R.pos.scantrace.Keys).Count
HB ("p8 v80 scantrace: " + ($stLine -join " ") + " n=" + $R.pos.scantrace_n)
$diagExists = $false
try { $diagExists = (Test-Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag") } catch { }
$R.agent.diag_exists = $diagExists
$scanExists = $false
try { $scanExists = (Test-Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagScan") } catch { }
$R.agent.scantrace_exists = $scanExists
HB ("p8 v80 diag_exists=" + $diagExists + " scantrace_exists=" + $scanExists + "（区分「键被删」与「键在但值空」）")
# ★v83（任务安排，件 72）：**一次写全 + 结束标记**的独立键 StFSDiagClaim。
#   设计意图：解决"半张读数"问题 —— 没有 ClaimEnd=1 就是**不可信**（不必再猜采样早/被丢/没走到）。
$clDbKeys = @("ClaimBeg","ClaimEnd","ClaimStepDerived","ClaimVpbSkipped","ClaimVpbPfn","ClaimAttachOk",
              "ClaimIfOk","ClaimIfRc","ClaimArrivalOk","ClaimMntAsk","ClaimMntAns")
$R.pos.claimdb = @{}
$clDbPath = "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagClaim"
$clDbExists = $false
try { $clDbExists = (Test-Path $clDbPath) } catch { }
$R.agent.claimdb_exists = $clDbExists
try {
  if ($clDbExists) {
    $cdk = Get-Item -Path $clDbPath -ErrorAction Stop
    foreach ($cdn in $cdk.GetValueNames()) {
      try { $R.pos.claimdb[$cdn] = $cdk.GetValue($cdn, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) } catch { }
    }
  }
} catch { $R.pos.claimdb["_err"] = $_.Exception.Message }
$clDbLine = @()
foreach ($ck2 in $clDbKeys) {
  if ($R.pos.claimdb.ContainsKey($ck2)) { $clDbLine += ($ck2 + "=" + [string]$R.pos.claimdb[$ck2]) }
  else { $clDbLine += ($ck2 + "=<缺失>") }
}
$R.pos.claimdb_n = @($R.pos.claimdb.Keys).Count
Prog "p8:claimdb"
HB ("p8 v83 claimdb: " + ($clDbLine -join " ") + " n=" + $R.pos.claimdb_n + " exists=" + $clDbExists)
if (-not $clDbExists) {
  HB "p8 v83 claimdb_exists=False（键不存在：既没开始，也可能从没建过 —— 与“值读到一半”是两件事）"
} elseif (-not $R.pos.claimdb.ContainsKey("ClaimEnd")) {
  HB "p8 v83 *** claimdb 无 ClaimEnd ⇒ 按件72 约定：本轮认领读数不可信 ***"
}
# ★v82（任务安排）：把 Claim* 前缀的键**单独汇一行**（判 MountMgr 有没有来问我们）。缺失写 <缺失>，不当 0。
$clKeys = @("ClaimQueued","ClaimStep","ClaimVpbPfn","ClaimVpbOk","ClaimAttachOk","ClaimIfOk","ClaimIfRc","ClaimMntAsk","ClaimMntAns")
$clLine = @()
$clFound = 0
foreach ($ck in $clKeys) {
  $v = "<缺失>"
  if ($R.pos.scantrace.ContainsKey($ck)) { $v = [string]$R.pos.scantrace[$ck]; $clFound++ }
  else {
    try {
      $alt = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag" -Name $ck -ErrorAction SilentlyContinue
      if ($null -ne $alt) { $v = [string]$alt.$ck; $clFound++ }
    } catch { }
  }
  $clLine += ($ck + "=" + $v)
}
HB ("p8 v82 claimtrace: " + ($clLine -join " ") + " found=" + $clFound + "/" + $clKeys.Count)
$R.pos.claimtrace = @{ line = $clLine; found = $clFound }
# ★v85（任务安排，件 94）：**单一二进制 Blob**（一次整块写，结构上不可能出现"只写了一半"）。
#   键：HKLM\SYSTEM\CurrentControlSet\Control\StFSDiagScan 值：Blob (REG_BINARY)，小端：
#     u32 magic = 0x53464231 ("SFB1")
#     u32 count
#     u32 seq        （每次写 +1）
#     u32 writtenBytes
#     count × ( u16 nameChars; WCHAR name[nameChars]; u32 value )
#   parsed 与 count 不等 ⇒ 这块 blob 本身不完整（而不是"读的时刻撞在空窗口"）。
$R.pos.traceblob = [ordered]@{}
$R.pos.traceblob_count = -1
$R.pos.traceblob_seq = -1
$R.pos.traceblob_written = -1
$tbMagic = -1; $tbParsed = -1; $tbErr = ""
try {
  $tbp = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagScan" -Name "Blob" -ErrorAction Stop
  $bl = $tbp.Blob
  if ($null -eq $bl) { $tbErr = "<缺失>" }
  else {
    $b = [byte[]]$bl
    if ($b.Length -lt 16) { $tbErr = ("blob 太短: " + $b.Length + " 字节") }
    else {
      $tbMagic = [BitConverter]::ToUInt32($b, 0)
      $cnt = [BitConverter]::ToUInt32($b, 4)
      $R.pos.traceblob_count = [int]$cnt
      $R.pos.traceblob_seq = [int][BitConverter]::ToUInt32($b, 8)
      $R.pos.traceblob_written = [int][BitConverter]::ToUInt32($b, 12)
      $off = 16
      $got = 0
      while (($got -lt $cnt) -and (($off + 2) -le $b.Length)) {
        $nch = [int][BitConverter]::ToUInt16($b, $off); $off += 2
        if (($off + $nch * 2 + 4) -gt $b.Length) { break }
        $nm = [Text.Encoding]::Unicode.GetString($b, $off, $nch * 2); $off += $nch * 2
        $vl = [BitConverter]::ToUInt32($b, $off); $off += 4
        $R.pos.traceblob[$nm] = $vl
        $got++
      }
      $tbParsed = $got
      if ($tbMagic -ne 0x53464231) { $tbErr = ("magic 不符: 0x" + $tbMagic.ToString("X8")) }
      elseif ($got -ne $cnt) { $tbErr = ("parsed=" + $got + " != count=" + $cnt + " ⇒ blob 不完整") }
    }
  }
} catch { $tbErr = "<缺失或异常>:" + $_.Exception.Message }
$R.pos.traceblob_parsed = $tbParsed
$R.pos.traceblob_err = $tbErr
HB ("p8 v85 traceblob: magic=0x" + $tbMagic.ToString("X8") + " count=" + $R.pos.traceblob_count + " seq=" + $R.pos.traceblob_seq + " written=" + $R.pos.traceblob_written + " parsed=" + $tbParsed + " err=" + $tbErr)
if ($R.pos.traceblob.Count -gt 0) {
  # 只打前 12 个键（避免刷屏），其余在报告里
  $tbShow = @()
  $tbI = 0
  foreach ($k5 in $R.pos.traceblob.Keys) { $tbI++; if ($tbI -le 12) { $tbShow += ($k5 + "=" + [string]$R.pos.traceblob[$k5]) } }
  HB ("p8 v85 traceblob sample: " + ($tbShow -join " "))
}
$pos = "$DIR\m-pos.vhd"
# ★v86（任务安排，件 108 配套）：独立于注册表的读数通道（自定义 IOCTL ReturnFixedDiag）。
#   背景：注册表发布者（diag worker）在 ~17 次写入后就停 ⇒ 用发布者诊断发布者是逻辑循环。
#   IOCTL：FILE_DEVICE_UNKNOWN=0x22 / function=0x800 / METHOD_BUFFERED=0 / FILE_ANY_ACCESS=0
#          CTL_CODE = (0x22<<16)|(0<<14)|(0x800<<2)|0 = 0x00222000   ← 若件108 用别的号，改这一处
#   读回固定 64 字节，按小端 u32[16] 解析前 10 个字段。
$v86Ioctl = 0x00222000
$v86Len = 64
$R.pos.drvdiag = @{}
$v86Open = ""; $v86Rc = -1; $v86Hex = ""; $v86Err = ""
try {
  if (-not ("StfsDiagIoctl" -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class StfsDiagIoctl {
  [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
  public static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sec, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inBuf, uint inLen, byte[] outBuf, uint outLen, out uint ret, IntPtr ov);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr h);
  public static int Read(string path, uint code, int len, out string hex) {
    hex = "";
    IntPtr h = CreateFileW(path, 0, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
    if (h == new IntPtr(-1)) { return Marshal.GetLastWin32Error(); }
    try {
      byte[] outBuf = new byte[len];
      uint ret = 0;
      if (!DeviceIoControl(h, code, null, 0, outBuf, (uint)len, out ret, IntPtr.Zero)) {
        return Marshal.GetLastWin32Error();
      }
      int n = (int)ret; if (n > len) n = len;
      hex = BitConverter.ToString(outBuf, 0, n);
      return 0;
    } finally { CloseHandle(h); }
  }
}
'@ -ErrorAction Stop | Out-Null
  }
  foreach ($dev in @("\\.\StfsClaim0", "\\.\StfsDiag")) {
    $hex = ""
    $rc = [StfsDiagIoctl]::Read($dev, [uint32]$v86Ioctl, $v86Len, [ref]$hex)
    if ($rc -eq 0) { $v86Open = $dev; $v86Rc = 0; $v86Hex = $hex; break }
    if ($v86Err) { $v86Err = $v86Err + " ; " }
    $v86Err = $v86Err + ($dev + " rc=" + $rc)
  }
  if (($v86Rc -eq 0) -and $v86Hex) {
    $bb = @($v86Hex.Split("-") | ForEach-Object { [Convert]::ToByte($_, 16) })
    $u32 = @()
    for ($i = 0; ($i + 4) -le $bb.Count; $i += 4) { $u32 += [BitConverter]::ToUInt32($bb, $i) }
    $g32 = { param($ix) if ($u32.Count -gt $ix) { $u32[$ix] } else { "<缺失>" } }
    $R.pos.drvdiag = @{
      DiagPreN = (& $g32 0); DiagPostN = (& $g32 1); DiagErrN = (& $g32 2); DiagLastRc = (& $g32 3)
      TrcSlotN = (& $g32 4); TrcDropN = (& $g32 5); ClaimStageMem = (& $g32 6)
      ClaimRingN = (& $g32 7); ClaimRunN = (& $g32 8); UptimeMs = (& $g32 9); u32_n = $u32.Count
    }
    # ★v94：第一次读也存真 int[16]（r192 的 [None] 就是因为这里没存 raw）
    $arr86 = New-Object int[] 16
    for ($a86 = 0; $a86 -lt 16; $a86++) { if ($u32.Count -gt $a86) { $arr86[$a86] = [int]$u32[$a86] } else { $arr86[$a86] = 0 } }
    $R.pos.drvdiag_raw_p8 = $arr86
  }
} catch { $v86Err = $v86Err + " ; exception:" + $_.Exception.Message }
$R.agent.drvdiag_open = $v86Open
$R.agent.drvdiag_rc = $v86Rc
$R.agent.drvdiag_err = $v86Err
Prog "p8:drvdiag"
HB ("p8 v86 drvdiag: open='" + $v86Open + "' rc=" + $v86Rc + " PreN=" + [string]$R.pos.drvdiag["DiagPreN"] + " PostN=" + [string]$R.pos.drvdiag["DiagPostN"] + " ErrN=" + [string]$R.pos.drvdiag["DiagErrN"] + " LastRc=" + [string]$R.pos.drvdiag["DiagLastRc"] + " RingN=" + [string]$R.pos.drvdiag["ClaimRingN"] + " Stage=" + [string]$R.pos.drvdiag["ClaimStageMem"] + " err=" + $v86Err)
# ★v87（任务安排）：把 IOCTL 读从"一次"改成"多次 + 时间序列"。
#   要回答的问题：ClaimStageMem 现在 7 —— 是"真停在第 7 阶段"还是"我们读得太早"？
#   ⇒ p8 读一次（v86 那段）→ 30 s 后再读 → 结束前再读；三次都带 UptimeMs。
$script:DIAG_IOCTL = 0x00222000
function ReadDrvDiagOnce {
  $hex = ""; $rc = -1; $dev = ""
  foreach ($d in @("\\.\StfsClaim0", "\\.\StfsDiag")) {
    $hex = ""
    $rc = [StfsDiagIoctl]::Read($d, [uint32]$script:DIAG_IOCTL, 64, [ref]$hex)
    if ($rc -eq 0) { $dev = $d; break }
  }
  if (($rc -ne 0) -or (-not $hex)) { return @{ dev = ""; rc = $rc } }
  $bb = @($hex.Split("-") | ForEach-Object { [Convert]::ToByte($_, 16) })
  $u32 = @()
  for ($i = 0; ($i + 4) -le $bb.Count; $i += 4) { $u32 += [BitConverter]::ToUInt32($bb, $i) }
  $g = { param($ix) if ($u32.Count -gt $ix) { $u32[$ix] } else { "<缺失>" } }
  # ★v93（任务安排，件 118）：**原始 16 个 u32 全留着** —— 具名映射会漏掉新槽（现在 [10..13] 是 Desc*）。
  # ★v94（任务安排）：用**真 int[]**（r192 里 @(…) 被序列化成 [None]）
  $raw16 = New-Object int[] 16
  for ($r3 = 0; $r3 -lt 16; $r3++) { if ($u32.Count -gt $r3) { $raw16[$r3] = [int]$u32[$r3] } else { $raw16[$r3] = 0 } }
  # ★v90（任务安排，件 113）：阶段位图 —— u32[10..13] 共 128 bit，bit n set ⇒ 阶段 n 执行过。
  $bits = @()
  for ($bi = 0; $bi -lt 4; $bi++) {
    if ($u32.Count -gt (10 + $bi)) {
      $w = [uint32]$u32[10 + $bi]
      for ($bb2 = 0; $bb2 -lt 32; $bb2++) {
        if (($w -band ([uint32]([uint64]1 -shl $bb2))) -ne 0) { $bits += ($bi * 32 + $bb2) }
      }
    }
  }
  return @{ dev = $dev; rc = $rc
            DiagPreN = (& $g 0); DiagPostN = (& $g 1); DiagErrN = (& $g 2); DiagLastRc = (& $g 3)
            TrcSlotN = (& $g 4); TrcDropN = (& $g 5); ClaimStageMem = (& $g 6)
            ClaimRingN = (& $g 7); ClaimRunN = (& $g 8); UptimeMs = (& $g 9)
            stagebits = $bits; u32_n = $u32.Count; raw = $raw16 }
}
$R.pos.drvdiag_p8 = $R.pos.drvdiag
# ★v89（任务安排）：**逐步标记** —— r183 只落了 drvdiag_p8，后面几格全缺，无法判断是"没执行"还是"执行了没落盘"。
#   每走一步就把标记追加到 pos.drv_steps（报告里永远能看到走到哪一步停下）。
$R.pos.drv_steps = @("p8_read1")
function MarkDrvStep([string]$s) { try { $R.pos.drv_steps += $s } catch { } }
MarkDrvStep "v88_begin"
# ★v90（任务安排）：**默认不再调用 0x00222004** —— r184 证明它会让 agent 永久卡住
#   （drv_steps 只到 v88_begin，调用没返回）。改用 0x00222000 的阶段位图（u32[10..13]）。
#   要重新试探时传 --ring-ioctl 1（默认 0）。
$script:ENABLE_RING = 0
try { if (Test-Path "$DIR\ring_ioctl.txt") { if (((Get-Content "$DIR\ring_ioctl.txt" -Raw) -replace "[^0-9]", "") -eq "1") { $script:ENABLE_RING = 1 } } } catch { }
if ($script:ENABLE_RING -ne 1) {
  $R.pos.drvring = @{ skipped = 1; reason = "v90 default off (0x00222004 hung the agent)" }
  $R.pos.drvring_err = "skipped(v90)"
  HB "p8 v90 drvring: skipped（默认不调用 0x00222004；用 --ring-ioctl 1 才试）"
} else {
MarkDrvStep "v88_call"
# ★v88（任务安排，件 111）：读环快照 IOCTL 0x00222004 —— 不覆盖、带顺序的完整阶段链。
#   输出 u32[2+2N]：[0]=环总条数 [1]=返回条数 N(≤40)，随后 N 对 (u32 名字哈希, u32 值)。
#   名字哈希 = FNV-1a over WCHAR —— 我们自己算，不依赖驱动再改。
$script:RING_IOCTL = 0x00222004
$stageHash = 2166136261
foreach ($sb0 in [Text.Encoding]::Unicode.GetBytes("Stage")) {
  $stageHash = [uint32]($stageHash -bxor $sb0)
  $stageHash = [uint32](([uint64]$stageHash * 16777619) -band 0xFFFFFFFF)
}
$R.pos.drvring = @{ total = -1; returned = -1; stages = @(); pairs = @() }
$ringErr = ""
try {
  $rHex = ""; $rRc = -1
  foreach ($rdd in @("\\.\StfsClaim0", "\\.\StfsDiag")) {
    $rHex = ""
    $rRc = [StfsDiagIoctl]::Read($rdd, [uint32]$script:RING_IOCTL, 328, [ref]$rHex)
    if ($rRc -eq 0) { break }
  }
  if ($rRc -ne 0) { $ringErr = "rc=" + $rRc + "（0x00222004 打不开）" }
  elseif (-not $rHex) { $ringErr = "空返回" }
  else {
    $rb = @($rHex.Split("-") | ForEach-Object { [Convert]::ToByte($_, 16) })
    $ru = @()
    for ($i2 = 0; ($i2 + 4) -le $rb.Count; $i2 += 4) { $ru += [BitConverter]::ToUInt32($rb, $i2) }
    if ($ru.Count -lt 2) { $ringErr = "长度不足: u32=" + $ru.Count }
    else {
      $R.pos.drvring.total = [int]$ru[0]
      $R.pos.drvring.returned = [int]$ru[1]
      $stages = @(); $pairs = @()
      $nIt = [int]$ru[1]
      for ($k2 = 0; ($k2 -lt $nIt) -and ((3 + 2 * $k2) -lt $ru.Count); $k2++) {
        $hh = [uint32]$ru[2 + 2 * $k2]
        $vv = [uint32]$ru[3 + 2 * $k2]
        $pairs += ("0x" + $hh.ToString("X8") + ":" + [string]$vv)
        if ($hh -eq [uint32]$stageHash) { $stages += [int]$vv }
      }
      $R.pos.drvring.stages = $stages
      $R.pos.drvring.pairs = $pairs
    }
  }
} catch { $ringErr = "exception:" + $_.Exception.Message }
$R.pos.drvring_err = $ringErr
MarkDrvStep "v88_done"
HB ("p8 v88 drvring: total=" + $R.pos.drvring.total + " returned=" + $R.pos.drvring.returned + " stageHash=0x" + ([uint32]$stageHash).ToString("X8") + " stages=" + ($R.pos.drvring.stages -join ",") + " err=" + $ringErr)
}   # v90: end of ENABLE_RING branch
MarkDrvStep "sleep30_begin"
Start-Sleep -Seconds 30
MarkDrvStep "sleep30_done"
$d2 = $null
MarkDrvStep "read2_begin"
try { $d2 = ReadDrvDiagOnce } catch { MarkDrvStep ("read2_exc:" + $_.Exception.Message); $d2 = @{ rc = -1; err = $_.Exception.Message } }
$R.pos.drvdiag_p10 = $d2
MarkDrvStep "read2_done"
HB ("p8 v87 drvdiag@" + [string]$d2["UptimeMs"] + "ms: rc=" + $d2["rc"] + " PreN=" + [string]$d2["DiagPreN"] + " PostN=" + [string]$d2["DiagPostN"] + " ErrN=" + [string]$d2["DiagErrN"] + " LastRc=" + [string]$d2["DiagLastRc"] + " SlotN=" + [string]$d2["TrcSlotN"] + " DropN=" + [string]$d2["TrcDropN"] + " Stage=" + [string]$d2["ClaimStageMem"] + " RingN=" + [string]$d2["ClaimRingN"] + " RunN=" + [string]$d2["ClaimRunN"])
$R.pos.drvdiag_stagebits = @($d2["stagebits"])
HB ("p8 v90 stagebits: " + (@($d2["stagebits"]) -join ",") + " u32_n=" + [string]$d2["u32_n"])
# ★v93（任务安排）：原始 16 个 u32 落盘 + 打印 hex + [10..13] 具名（件 118 的 Desc*）
# ★v94（任务安排）：raw 一律用真 int[]（p8 那次已在第一次读里存好）；p10 用 $d2 的 raw。
$R.pos.drvdiag_raw_p10 = $d2["raw"]
$rawHex = @()
foreach ($rx in $d2["raw"]) { $rawHex += ("0x" + ([uint32]$rx).ToString("X8")) }
HB ("p8 v94 raw16: " + ($rawHex -join ",") + " n=" + @($d2["raw"]).Count)
# ★v94：件121 已把 [10..13] 恢复成**阶段位图** ⇒ 只用 stagebits 语义，不再输出 drvdiag_desc（那个名字会误导）
HB ("p8 v94 stagebits(from bits): " + (@($d2["stagebits"]) -join ","))
# ★v91（任务安排）：**决定性事实** —— 0x7F 分区到底有没有卷 devnode？
#   真机上所有卷都是 Enum\STORAGE\Volume\{卷GUID}#{起始偏移} 的形态，且偏移多为 #0000000000100000（LBA 2048）。
#   客机有 ⇒ volmgr 认了卷（该做的是让 FSD 认领）；没有 ⇒ volmgr/partmgr 没为 0x7F 建卷（得自己实现总线驱动）。
$R.pos.enum_storage_volume = @()
try {
  $ev = @(Get-ChildItem -Path "HKLM:\SYSTEM\CurrentControlSet\Enum\STORAGE\Volume" -ErrorAction Stop)
  $evNames = @($ev | ForEach-Object { [string]$_.PSChildName })
  $R.pos.enum_storage_volume = @($evNames | Select-Object -First 20)
  $R.pos.enum_storage_volume_n = $evNames.Count
  $has1mb = @($evNames | Where-Object { $_ -match "#0000000000100000" })
  $R.pos.has_vol_at_1mb = $(if ($has1mb.Count -gt 0) { 1 } else { 0 })
  $R.pos.has_vol_at_1mb_ids = @($has1mb)
} catch { $R.pos.enum_storage_volume_err = $_.Exception.Message }
HB ("p8 v91 enum_volume_n=" + [string]$R.pos.enum_storage_volume_n + " has_vol_at_1mb=" + [string]$R.pos.has_vol_at_1mb + " err=" + [string]$R.pos.enum_storage_volume_err)
foreach ($e1 in @($R.pos.enum_storage_volume)) { HB ("p8 v91 enum[" + [array]::IndexOf(@($R.pos.enum_storage_volume), $e1) + "] " + $e1) }
if (@($R.pos.has_vol_at_1mb_ids).Count -gt 0) { foreach ($h1 in @($R.pos.has_vol_at_1mb_ids)) { HB ("p8 v91 *** 有卷 devnode 在偏移 1MB: " + $h1 + " ***") } }
try { $R.pos.svc_volmgr_start = [string]((Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Services\volmgr" -Name Start -ErrorAction Stop).Start) } catch { $R.pos.svc_volmgr_start = "<缺失>" }
try { $R.pos.svc_partmgr_start = [string]((Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Services\partmgr" -Name Start -ErrorAction Stop).Start) } catch { $R.pos.svc_partmgr_start = "<缺失>" }
HB ("p8 v91 svc_start: volmgr=" + [string]$R.pos.svc_volmgr_start + " partmgr=" + [string]$R.pos.svc_partmgr_start)
# ★v92：读 provider 是否活着（与 FSD 同一个 StFSDiag 键，Prov* 前缀）
$R.pos.prov_mark = @{}
foreach ($pk in @("ProvAlive","ProvBuildId","VolChildN","ProvChildAdd","ProvBusMissing","ProvBusRel")) {
  $pv2 = "<缺失>"
  try {
    $pvk = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag" -Name $pk -ErrorAction SilentlyContinue
    if ($null -ne $pvk) { $pv2 = [string]$pvk.$pk }
  } catch { }
  $R.pos.prov_mark[$pk] = $pv2
}
HB ("p8 v92 prov: alive=" + $R.pos.prov_mark["ProvAlive"] + " build=" + $R.pos.prov_mark["ProvBuildId"] + " VolChildN=" + $R.pos.prov_mark["VolChildN"] + " ChildAdd=" + $R.pos.prov_mark["ProvChildAdd"] + " BusMissing=" + $R.pos.prov_mark["ProvBusMissing"] + " BusRel=" + $R.pos.prov_mark["ProvBusRel"])
$R.pos.gv_now = @()
try { $R.pos.gv_now = @(Get-Volume -ErrorAction SilentlyContinue | ForEach-Object { [string]$_.DriveLetter + ":" + [string]$_.FileSystem }) } catch { }
HB ("p8 v91 gv_now: " + (@($R.pos.gv_now) -join " | "))
$R.pos.mountvol_now = @()
try { $R.pos.mountvol_now = @((& mountvol.exe 2>&1) | Select-Object -First 40) } catch { }
HB ("p8 v91 mountvol_now n=" + (@($R.pos.mountvol_now).Count))
$R.pos.medium_sha = PatchInPlace $MED 440 ([byte[]](0x5E, 0x6F, 0x70, 0x81))
# ---- (d9) **挂载前的 userspace 诊断**（维护者 2026-11-19）：证明"退化卷的盘符摘掉后是什么终态" ----
#   为什么放在**挂载我们介质之前**：要先看客机原始状态（E: 到底是哪个 GUID），再动介质；
#   这是一次性**诊断**（`mountvol E: /D` 走卷库那一路），**不是产品修法** —— 别把它当成修复。
# ★v68（任务安排，2026-11-22）：**p8 要变成"零子进程"段**。
#   r109 现场：p8 在 attach 之前只跑过 premount（mountvol del）这一条子进程，然后冻住。
#   ⇒ attach 之前也不许有子进程。
#   probes=0 的实验模式下**整段跳过 premount**（它只是清理上次残留的挂载点，不改任何判据）；
#   报告记 premount_where = skipped。
$pm = @{}
$pm.at = (Get-Date).ToString("HH:mm:ss")
$pm.skipped = 0
if ($script:PROBES -eq 0) {
  # ★v68：probes=0 ⇒ **p8 从进入到这里起，一条子进程都不跑**
  $pm.skipped = 1
  $pm.del = @{ rc = -1; out = "skipped(v68 probes=0)" }
  $pm.after = @()
  $pm.gv_after = @()
  $pm.ap = ""
  HB "p8 v68 premount=skipped（probes=0；p8 到 attach 之间零子进程）"
} else {
function MvDump {
  $r = Native "mountvol.exe" @() 30000
  $lines = @(($r.out -split "`n") | Where-Object { $_.Trim() -and ($_ -match "Volume\{|:\\") } | ForEach-Object { $_.Trim() })
  return @{ rc = $r.rc; text = (Clip ($lines -join " | ") 1500) }
}
W "premount[1/5] mountvol 基线 开始"; try { $pm.before = MvDump } catch { $pm.before_err = $_.Exception.Message }; W "premount[1/5] 完成"
try {
  $d = Native "mountvol.exe" @("E:", "/D") 30000
  W "premount[2/5] mountvol E: /D 开始"; $pm.del = @{ rc = $d.rc; out = (Clip $d.out 400) }; W ("premount[2/5] 完成 rc=" + $d.rc)
} catch { $pm.del_err = $_.Exception.Message }
W "premount[3/5] mountvol 再看 开始"; try { $pm.after = MvDump } catch { $pm.after_err = $_.Exception.Message }; W "premount[3/5] 完成"
W "premount[4/5] Get-Volume 开始"; try { $pm.gv_after = @(Get-Volume -ErrorAction Stop | Select-Object DriveLetter,FileSystem,Size,UniqueId | ForEach-Object { @{ l = [string]$_.DriveLetter; fs = [string]$_.FileSystem; size = [string]$_.Size; uid = [string]$_.UniqueId } }) } catch { $pm.gv_err = $_.Exception.Message }
W "premount[4/5] 完成"; W "premount[5/5] Get-Partition 开始"; try { $p1q = Get-Partition -DiskNumber 1 -ErrorAction Stop | Select-Object -First 1; $pm.ap = (@($p1q.AccessPaths) -join "; ") } catch { $pm.ap_err = $_.Exception.Message }
$R.pos.premount = $pm
Prog "p8:premount-done"
W "premount[5/5] 完成"; HB ("p8 premount: del_rc=" + $pm.del.rc + " ap=" + (Clip $pm.ap 120))
}   # v68: end of premount (probes=1)
# ★2026-11-19（设计批准 ③·1）：**挂载前再取一次快照并立刻发出去**。
#   起因（r28）：`pos diag_before={}` 之后再没取过 diag —— 因为进程就死在下一句 AttachVhd 里，
#   于是 MountPtSelfTryN / SelfTgtLen / SelfTgtEmpty 这些"判断死在调用前还是调用里"的键**结构上拿不到**。
#   这里在"已进入挂载、尚未挂上"这一刻落一份 diag_premounted：哪怕下一句又卡死，也有读数。
$R.pos.diag_premounted = Diag $KD
# ★v3 修（2026-11-19 实测暴露）：Post 的第二个参数必须是**已序列化的 JSON 串**。
#   v2 直接传了哈希表 ⇒ 落盘只有 33 B 的 "System.Collections.Hashtable"，而这条恰恰是
#   "卡死在挂载里"时唯一能拿到的证据（两轮都因此丢了 62 键的 premounted 快照）。
try { Post "pos-diag-premounted" (@{ at = (Get-Date).ToString("HH:mm:ss"); diag = $R.pos.diag_premounted; src = $script:DiagSrc; emptyN = [int]$script:DiagEmptyN; fbN = [int]$script:DiagRegFallbackN; regRc = [int]$script:DiagRegRc; regLen = [int]$script:DiagRegOutLen; tries = [string]$script:DiagTries } | ConvertTo-Json -Depth 6) } catch { }
HB ("p8 diag_premounted n=" + @($R.pos.diag_premounted.Keys).Count + " SelfTryN=" + [string]$R.pos.diag_premounted["MountPtSelfTryN"] + " SelfTgtLen=" + [string]$R.pos.diag_premounted["SelfTgtLen"] + " SelfTgtEmpty=" + [string]$R.pos.diag_premounted["SelfTgtEmpty"] + " SelfRcProv=" + [string]$R.pos.diag_premounted["MountPtSelfRcProv"])
# ★2026-11-19（设计批准 ③·2）：AttachVhd 前后各一条时间戳心跳（把"已进入挂载"与"卡在挂载里"分开）。
# ★v14 ②（设计要求）：attach **之前**再落一份 diag（diag-pre-attach），与 diag_premounted 并存。
#   理由：崩点在 attach 前后几秒内；只靠 premounted（挂载前）会丢掉"已进入 attach"那一刻的键。
$R.pos.diag_pre_attach = Diag $KD
try { Post "diag-pre-attach" (@{ at = (Get-Date).ToString("HH:mm:ss"); diag = $R.pos.diag_pre_attach; src = $script:DiagSrc; emptyN = [int]$script:DiagEmptyN; fbN = [int]$script:DiagRegFallbackN; tries = [string]$script:DiagTries } | ConvertTo-Json -Depth 6) } catch { }
HB ("p8 v14 diag_pre_attach n=" + @($R.pos.diag_pre_attach.Keys).Count)
$t_att0 = Get-Date
Prog "p8:attach-begin"
HB ("p8 attaching begin at " + $t_att0.ToString("HH:mm:ss") + " medium=" + (Split-Path $MED -Leaf))
$at = AttachVhdProg $MED 180
HB ("p8 attaching end at " + (Get-Date).ToString("HH:mm:ss") + " 用时=" + [int]((Get-Date) - $t_att0).TotalSeconds + "s rc=" + $at.rc + " how=" + $at.how + " to=" + $at.to)
$R.pos.attach = @{ rc = $at.rc; out = $at.out; how = $at.how; timed_out = [bool]$at.to }
Prog "p8:attach-done"
HB ("p8 pos attach rc=" + $at.rc + " how=" + $at.how + " out=" + (Clip $at.out 200))
# ★2026-11-19（设计批准 ③·4）：attach 返回后**再 dump 一次 diag**。
#   理由：件 13 的建点被挪到延迟项里、**挂载后约 2 s** 才发生 ⇒ 只在挂载前 dump 会漏掉它；
#   而下面的 diag_early 要等 Mounted=1 才取，一旦卡住就永远取不到 ⇒ 必须在这一刻先落一份。
#   件 13 的五个键（SelfCtx / SelfDelayMs / SelfTryAt / SelfDoneAt / SelfBudgetOut）就在这里看。
$R.pos.diag_postattach = Diag $KD
# ★v3 修：同上，必须 ConvertTo-Json 后 Post（否则落盘是 "System.Collections.Hashtable"）。
try { Post "pos-diag-postattach" (@{ at = (Get-Date).ToString("HH:mm:ss"); attach = @{ rc = $at.rc; how = $at.how; to = [bool]$at.to }; diag = $R.pos.diag_postattach } | ConvertTo-Json -Depth 6) } catch { }
# ★v14 ②：同名第二份（diag-post-attach）—— 与 pos-diag-postattach 并存，任一失败另一份还在。
try { Post "diag-post-attach" (@{ at = (Get-Date).ToString("HH:mm:ss"); attach = @{ rc = $at.rc; how = $at.how; to = [bool]$at.to }; diag = $R.pos.diag_postattach } | ConvertTo-Json -Depth 6) } catch { }
HB ("p8 v14 diag-post-attach n=" + @($R.pos.diag_postattach.Keys).Count + " PoolBufN=" + [string]$R.pos.diag_postattach["PoolBufN"] + " FreeN=" + [string]$R.pos.diag_postattach["PoolBufFreeN"] + " LeakN=" + [string]$R.pos.diag_postattach["PoolBufLeakN"])
HB ("p8 diag_postattach n=" + @($R.pos.diag_postattach.Keys).Count + " SelfCtx=" + [string]$R.pos.diag_postattach["SelfCtx"] + " SelfDelayMs=" + [string]$R.pos.diag_postattach["SelfDelayMs"] + " SelfTryAt=" + [string]$R.pos.diag_postattach["SelfTryAt"] + " SelfDoneAt=" + [string]$R.pos.diag_postattach["SelfDoneAt"] + " SelfBudgetOut=" + [string]$R.pos.diag_postattach["SelfBudgetOut"])
$mounted = $false
$R.pos.mount_poll_budget = $script:MOUNT_POLL
$R.pos.mount_poll_raw = $script:MOUNT_POLL_RAW
HB ("p8 v-fmv mount poll budget=" + $script:MOUNT_POLL + " 次 × 5 s = 最多 " + ($script:MOUNT_POLL * 5) + " s")
for ($i = 0; $i -lt $script:MOUNT_POLL; $i++) {
  if ((Diag $KD)["Mounted"] -eq 1) { $mounted = $true; break }
  if ($i % 6 -eq 0) { HBN ("p8 poll i=" + $i + " diag=" + ((Diag $KD) | ConvertTo-Json -Compress)) }
  Start-Sleep -Seconds 5
}
# ★fast-vm：把"实际用了几次"记下来 —— 预算缩短时，没有这个数就分不清
#   "这次真的没挂上" 与 "预算用完了还没轮到"。
$R.pos.mount_poll_used = $i
$R.pos.diag = Diag $KD
$R.pos.mounted = $mounted
# ★v67（任务安排）：attach 之后**不许 spawn 子进程**（r109：premount 之后冻，而 attach 还没开始）。
#   probes=0 的实验模式下，attach 后这一段（DevList 走 cmd dir）直接跳过，只留 in-process 的 Get-Volume。
if ($script:PROBES -ge 1) {
  $devs = @(DevList)
} else {
  $devs = @()
  HB "p8 v67 probes=0 ⇒ attach 后跳过 DevList（cmd dir 是子进程）；只用 in-process Get-Volume"
}
$R.pos.devs = $devs
Prog "p8:mounted"
HB ("p8 pos mounted=" + $mounted + " devs=" + ($devs -join ","))
# ★第⑰轮（B6 取证）：正对照「已挂载、尚未做任何探针」这一刻的快照**先发出去**。
#   d20 现场：5/5 个 worker 都在这一段之后 30 秒内蓝屏 ⇒ 必须靠这份先发出去的字节判断，
#   到底是「挂载完就已经异常」还是「探针（dir/读）把它打死的」。只落盘，不参与判定。
$R.pos.diag_after_mount = Diag $KD
# ★维护者 2026-11-18（Round 8b 被截断、零产出）：**取数点不能选在最后一步**。
#   发布链（MountPtSelf* / MgrQPt*）在**挂载时**就跑完了；只要这轮没跑到 p8 就什么都看不到。
#   ⇒ 挂载确认后**立刻**落一份 `diag_early`（与 diag 同源、同一时刻附近），并**先把这一小片发出去**，
#   这样即使整轮被截断，也能拿到 SelfTryN / SelfCand / SelfLastRc / MgrQPt*。
$R.pos.diag_early = Diag $KD
try {
  $early = @{ diag_early = $R.pos.diag_early; mounted = $R.pos.mounted;
              at = (Get-Date).ToString("HH:mm:ss") }
  Post "pos-diag-early" ($early | ConvertTo-Json -Depth 6)
} catch { }
try { Post "pos-evidence-a" ($R.pos | ConvertTo-Json -Depth 8) } catch { }
HB ("p8 evidence-a posted devs_n=" + $devs.Count)
# ★v53（任务安排，2026-11-22）：**volfs 早期快照 —— 在 18 条判据探针之前就把盘符读数拿出来**。
#   理由：volfs（盘符）是现在唯一决定下一步的数；18 条判据要等盘符通了才有意义。
#   这里只做一件事：Get-Volume，看有没有 FileSystem=StFS 的卷、有没有字母，然后立刻发出去。
#   （不改任何状态、不写文件、不做读探针 ⇒ 即使后面探针块卡住，这个数也已经到手。）
$vfE = @{ ok = $false; stfs_n = -1; letter = ""; fs = ""; letters = ""; total = -1 }
try {
  $gvAll = @(Get-Volume -ErrorAction SilentlyContinue)
  $gvStfs = @($gvAll | Where-Object { [string]$_.FileSystem -eq "StFS" })
  $vfE.total = $gvAll.Count
  $vfE.stfs_n = $gvStfs.Count
  $vfE.letters = (@($gvAll | Where-Object { $_.DriveLetter } | ForEach-Object { [string]$_.DriveLetter }) -join ",")
  if ($gvStfs.Count -gt 0) {
    $vfE.ok = $true
    $vfE.letter = [string]$gvStfs[0].DriveLetter
    $vfE.fs = [string]$gvStfs[0].FileSystem
  }
} catch { $vfE.err = $_.Exception.Message }
# ★v74（任务安排）：**任何路径下都在 p8 dump 一次 Get-Disk** —— "盘在不在"永远可查。
#   v59 的 disks dump 只在 mountvol 段跑；no_attach 时没有那段 ⇒ report 里 agent.disks = null。
$dkAll = @()
try {
  $dkAll = @(Get-Disk -ErrorAction SilentlyContinue | ForEach-Object {
    "#" + [string]$_.Number + " name='" + [string]$_.FriendlyName + "' bus=" + [string]$_.BusType +
    " size=" + [string]$_.Size + " loc='" + [string]$_.Location + "' op=" + [string]$_.OperationalStatus
  })
} catch { }
$R.agent.disks = $dkAll
for ($kd = 0; $kd -lt $dkAll.Count; $kd++) { HB ("p8 v74 disk[" + ($kd + 1) + "] " + $dkAll[$kd]) }
if ($dkAll.Count -le 1) {
  HB ("p8 v74 *** WARN disks=" + $dkAll.Count + " ⇒ 只有系统盘（第二块盘没进来）***")
} else {
  HB ("p8 v74 disks=" + $dkAll.Count + "（第二块盘已在；见上面每行 bus/name/size）")
}
# ★v78（任务安排）：**下一层读数 —— 分区在不在**。
#   r117：盘进来了（disks=2）但 volfs_early.total 仍 3 ⇒ 要分清是“分区在但 Windows 不建卷(0x7F 不认)”
#   还是“Windows 根本不认我们的 MBR”。对每块盘 dump 一次 Get-Partition。
$R.agent.parts = @()
try {
  foreach ($dk1 in @(Get-Disk -ErrorAction SilentlyContinue)) {
    $dn1 = [int]$dk1.Number
    $ps1 = @()
    try { $ps1 = @(Get-Partition -DiskNumber $dn1 -ErrorAction SilentlyContinue) } catch { }
    if ($ps1.Count -eq 0) {
      $line1 = "disk=" + $dn1 + " num=<无> （该盘没有可见分区）"
      HB ("p8 v78 part " + $line1)
      $R.agent.parts += $line1
      continue
    }
    foreach ($pt1 in $ps1) {
      $ap1 = @($pt1.AccessPaths) -join ";"
      $line1 = "disk=" + $dn1 + " num=" + [string]$pt1.PartitionNumber + " type=" + [string]$pt1.Type +
               " gpt=" + [string]$pt1.GptType + " size=" + [string]$pt1.Size + " offset=" + [string]$pt1.Offset +
               " access=[" + $ap1 + "]"
      HB ("p8 v78 part " + $line1)
      $R.agent.parts += $line1
    }
  }
} catch { HB ("p8 v78 part dump_err: " + $_.Exception.Message) }
if (@($R.agent.parts).Count -eq 0) { HB "p8 v78 *** WARN 一块盘的分区都没读到 ***" }
$R.pos.volfs_early = $vfE
try { Post "pos-volfs-early" ($vfE | ConvertTo-Json -Depth 4) } catch { }
HB ("p8 v53 volfs_early: ok=" + [string]$vfE.ok + " stfs_n=" + $vfE.stfs_n + " letter='" + $vfE.letter + "' fs='" + $vfE.fs + "' all_letters=[" + $vfE.letters + "] total=" + $vfE.total + " mounted=" + $mounted)
# ★第⑰轮（B6 取证）：DevList 只认 cmd dir，它恒空**不等于**设备不存在 ⇒ 用两条独立探针
#   （cmd dir + 子进程里的 .NET 目录枚举）逐候选名实测，并把 diag 里的 DevSeq 也纳入候选。
$seq0 = $R.pos.diag["DevSeq"]
$cand = @(0, 1, 2, 3)
if ($null -ne $seq0) { $cand = @(@($cand) + @([int]$seq0) | Sort-Object -Unique) }
if ($script:PROBES -ge 1) {
  $R.pos.devscan = DevScan $cand
} else {
  # ★v53：probes=0 ⇒ 跳过 DevScan（它要给四个候选名各跑两条独立探针，是最费的一段）。
  #   注意：后面的"探针路径"用 Get-Volume 定，不依赖 devscan 结果 ⇒ 跳过不影响拿盘符。
  $R.pos.devscan = @{ skipped = 1; reason = "probes=0" }
  HB "p8 v53 probes=0 ⇒ 跳过 DevScan（18 条判据探针块的一部分；盘符仍按 Get-Volume 定）"
}
W ("p8 devscan 候选=" + ($cand -join ",") + " ⇒ " + (Clip ($R.pos.devscan | ConvertTo-Json -Compress) 700))
# ★2026-11-21（维护者）：探针路径**优先真实卷路径**，把"猜设备名"降为最后回退。
#   现场：18 条判据里 16 条的 detail 是「未测（路径指向错对象：pos.dev=\\?\GLOBALROOT\Device\StfsVolume1
#   是按 devsrc=DevSeq 猜的名字）」—— 那不是"判据红"，是**根本没测到对象**。
#   Windows 已经给这个卷分了盘符（Get-Volume 报 FileSystem=StFS），那才是最该用的路径。
#   顺序：Letter（\\?\E:）→ VolumeGuid（\\?\Volume{…}）→ DevList → DevSeq → none。
$dev = ""
$R.pos.devpath = @{ src = "none"; letter = ""; guid = "" }
try {
  $vwS = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { [string]$_.FileSystem -eq "StFS" -and $_.DriveLetter })
  if ($vwS.Count -gt 0) {
    $R.pos.devpath.src = "Letter"
    $R.pos.devpath.letter = [string]$vwS[0].DriveLetter
    $dev = "\\?\" + $R.pos.devpath.letter + ":"
  }
} catch { }
if ($dev -eq "") {
  try {
    $vwG = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { [string]$_.FileSystem -eq "StFS" -and $_.Path })
    if ($vwG.Count -gt 0) {
      $R.pos.devpath.src = "VolumeGuid"
      $R.pos.devpath.guid = [string]$vwG[0].Path
      $dev = ([string]$vwG[0].Path).TrimEnd("\")
    }
  } catch { }
}
if ($dev -eq "" -and $devs.Count -gt 0) {
  $R.pos.devpath.src = "DevList"
  $dev = "\\?\GLOBALROOT\Device\StfsVolume" + [string]$devs[0]
}
if ($dev -eq "" -and $null -ne $seq0) {
  # 最后回退：DevList 恒空但驱动侧确实建过设备（DevSeq 是建设备的自增序号）。
  # 判据仍逐项实测，但路径是**猜的** ⇒ devsrc 记 DevSeq，判据侧必须能看出这一点。
  $R.pos.devpath.src = "DevSeq"
  $dev = "\\?\GLOBALROOT\Device\StfsVolume" + [string]$seq0
  W ("p8 无 Letter/VolumeGuid ⇒ 按 diag.DevSeq=" + $seq0 + " 构造设备名（路径是猜的，devsrc=DevSeq）")
}
$R.pos.dev = $dev
$R.pos.devsrc = $R.pos.devpath.src
HB ("p8 devsrc=" + $R.pos.devsrc + " dev=" + $dev + " letter=" + $R.pos.devpath.letter + " guid=" + $R.pos.devpath.guid)
if ($dev -ne "") {
  try {
  # ★ D32：介质此刻被 Mount-DiskImage 占用 —— 先按常规口径取，失败换共享口径再取一次。
  #   两次都失败就如实留空并把原因记进 err_sha_att（判据红，但不再连带打断后面的取证）。
  $h_att = Hash $MED
  if ($null -eq $h_att) { $h_att = HashShared $MED }
  $R.pos.medium_sha_after_attach = $h_att
  if ($null -eq $h_att) {
    $R.pos.err_sha_att = ([string]$script:HashErr + " || " + [string]$script:HashErr2)
    W ("p8 挂载期取哈希失败：" + $R.pos.err_sha_att)
  } else { $R.pos.hash_how = if ($script:HashErr -eq "") { "Get-FileHash" } else { "shared-stream" } }
  HB ("p8 medium sha attached=" + [string]$h_att)
  # (a) 目录：IRP_MJ_DIRECTORY_CONTROL（FindFirstFileW/FindNextFileW ⇒ QueryDirectory）
  $ls = @{}
  foreach ($p in @("", "\d", "\c", "\lim", "\cap", "\s10")) {
    $one = @{ rc = 1; out = ""; how = "pinvoke" }
    try {
      $ents = @([StfsDev]::Ls($dev + $p))
      $one.rc = [int][StfsDev]::Last
      $one.n = $ents.Count
      $lines = @()
      foreach ($e in $ents) {
        $f = ([string]$e).Split([char]124)
        $kind = if ((([int]$f[1]) -band 0x10) -ne 0) { "[DIR] " } else { "[FILE]" }
        $lines += ($kind + " " + $f[0] + "  size=" + $f[2])
      }
      $one.out = ($lines -join "`r`n")
    } catch { $one.err = $_.Exception.Message }
    # 附加取证：cmd 通道（历史证据：对 GLOBALROOT 恒「语法不正确」），**不参与 rc**
    $dd = Native "cmd.exe" @("/c", "dir $dev$p") 8000
    $one.cmd_rc = $dd.rc; $one.cmd_out = (Clip $dd.out 200)
    $ls[$p] = $one
    HBN ("p8 ls [" + $p + "] rc=" + $one.rc + " n=" + $one.n)
  }
  # 卷标：判据「根目录/卷信息里出现 LABEL」⇒ 用 GetVolumeInformation 如实读，并附到根目录文本
  # ★ D33（崩机归因）：d32 的崩机点就夹在这两条心跳之间（最后一条是 ls [\s10]，
  #   下一条本该是 read）。先把"卷信息进来了没有/回了什么"钉成两条，前后都有心跳。
  HB "p8 vol pre"
  # ★ D36：Vol 失败时**把错误码留在证据里**（以前一律清空 ⇒ 判据现场只剩"卷标没出现"，
  #   分不清"卷标为空"与"GetVolumeInformationW 直接失败"）。
  try { $voltxt = [string]([StfsDev]::Vol($dev + "\")); if ([string]$voltxt -like "ERR *") { $ls[""].vol_err = $voltxt; $ls[""].vol_how = [StfsDev]::How; $voltxt = "" } else { $ls[""].vol_how = [StfsDev]::How; $ls[""].out = ([string]$ls[""].out) + "`r`n" + "vol=" + $voltxt } } catch { }
  HB ("p8 vol post out=" + (Clip ([string]$voltxt) 120))
  $R.pos.ls = $ls
  # (b) 读：IRP_MJ_READ（ReadFile ⇒ 字节数 + sha256 与宿主对照）
  $rd = @{}
  foreach ($p in @("\c\g", "\lim\i1992", "\lim\b100000")) {
    HBN ("p8 read pre [" + $p + "]")
    try {
      $b = [StfsDev]::Read($dev + $p)
      if ($null -eq $b) { $rd[$p] = @{ ok = $false; err = ("pinvoke last=" + [StfsDev]::Last) } }
      else { $rd[$p] = @{ ok = $true; len = $b.Length; sha256 = ([BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($b)) -replace "-", "").ToLower() } }
    } catch { $rd[$p] = @{ ok = $false; err = $_.Exception.Message } }
    HBN ("p8 read [" + $p + "] ok=" + $rd[$p].ok + " len=" + $rd[$p].len)
  }
  $R.pos.reads = $rd
  # (c) 文件信息：IRP_MJ_QUERY_INFORMATION（FileStandardInformation ⇒ 大小/属性）
  $qi = @{ path = "\lim\b100000" }
  try {
    $st1 = [string]([StfsDev]::Stat($dev + "\lim\b100000"))
    if ($st1 -like "ERR *") { $qi.item_ok = $false; $qi.item_err = $st1 } else {
      $f1 = $st1.Split([char]124)
      $qi.item_ok = $true; $qi.length = [long]$f1[0]; $qi.attrs = [int]$f1[1]
    }
  } catch { $qi.item_ok = $false; $qi.item_err = $_.Exception.Message }
  $ddf = Native "cmd.exe" @("/c", "dir $dev\lim\b100000") 8000
  $qi.dir_rc = $ddf.rc; $qi.dir_out = (Clip $ddf.out 200)
  $R.pos.queryinfo = $qi
  # (d) 卷信息：IRP_MJ_QUERY_VOLUME_INFORMATION（GetVolumeInformationW ⇒ 卷标/文件系统/序列号）
  $vvrc = 1; $vt = ""; $vverr = ""
  $vhow = ""
  try { $vt = [string]([StfsDev]::Vol($dev + "\")); $vhow = [string][StfsDev]::How; if ($vt -like "ERR *") { $vverr = $vt; $vt = "" } else { $vvrc = 0 } } catch { $vverr = $_.Exception.Message }
  # (d2) **目标判据的读数**（维护者 2026-11-18 task-10 ③）：Windows 自己认不认这个卷。
  #   预期（B1 superfloppy / B2 0x07 才可能成立）：FileSystem=StFS、能 dir 进卷根。
  #   ⚠️ 只**如实记录**（rc/输出/错误原样）；**不存在就写 <缺失>**，不要补 0、不要编值。
  $vf = @{ }
  # 不写死盘符：**谁是 StFS 就记谁**（B1/B2 下 Windows 自己分盘符，未必是 D:）。
  $vf.gv_count = 0; $vf.gv_stfs = 0; $vf.gv_fs = "<缺失>"; $vf.gv_letter = ""; $vf.dir_rc = -1; $vf.dir_out = ""
  # ★v20（2026-11-20 维护者）：volfs 探测前加**有界等待**（≤20 s，每 0.5 s）。
  #   为什么这不是放宽判据：判据仍是“最终要有 StFS 卷且 dir_rc=1”；
  #   加的是**等待**，并把 wait_ms / poll_n 落进报告 —— 若某轮要等 18 s 才出现，那本身就是重要事实
  #   （说明 MountMgr 那侧很慢）。起因：r48 与 gate --only-drv 两次 link 计数相同（ProvLinkAdd 都是 1），
  #   ArriveLink 的差异被判定为“窗口假象” —— 也就是我们测得太早。
  #   唤醒条件（任一）：出现 StFS 卷 / 出现新盘符 / 驱动 MountPubLinkQ > 0。
  # ★v28（任务安排，2026-11-21）：**等待条件必须用基线差值，不能用累计值**。
  #   现场：v20 的条件之一是 "MountPubLinkQ > 0"，而 MountPubLinkQ 是**开机以来累计**的
  #   LINK_CREATED 次数 ⇒ 只要之前任何一次挂载建过链接，这个条件**从一开始就为真** ⇒ 等待立刻结束。
  #   三组读数完全对上：
  #     gate --only-drv: wait_ms=3039  poll_n=1  gv_stfs=0   ← 条件立刻为真 ⇒ 没等到盘符
  #     harness r49/50/53: wait_ms≈3.8~4.4s  gv_stfs=1      ← 恰好 Diag 慢，等到盘符才 return
  #     harness r61:      wait_ms=49977  gv_stfs=1           ← Diag 更慢（50 s）
  #   ⇒ 不是"MountMgr 慢"，是"我们用累计值当变化量 = 等于没等"。
  #   现在：先取基线（link0 / letters0 / stfs0），唤醒条件全部改成**相对基线的变化**，
  #   并记 trigger（1=新 StFS 卷 / 2=新盘符 / 3=link 计数严格增大）——
  #   哪个条件先满足，一眼可见；三个都没满足就一直等到超时（超时如实记 wait_ms）。
  # ★v39（任务安排，2026-11-21，r70 现场）：**等待循环里绝对不许调 Diag**。
  #   r70：wait_ms=2489616（41 分钟）poll_n=40，原因是循环体每次都 Diag $KD（客机上一轮 ≈ 62 s！）。
  #   现在：
  #     · 循环体**只调 Get-Volume**（几十 ms），完全不碰 diag；
  #     · Diag 只在**进入前取一次基线**、**退出后取一次收尾**（最多两次，≈2 分钟）；
  #     · 上界：20 次 × 500 ms（≈10 s 快轮）+ 每 2 s 一次状态探针，**总上界 ≤ 60 s**；
  #     · poll_n / wait_ms / trigger 口径不变。
  $vf.wait_ms = 0; $vf.poll_n = 0
  $baseLetters = @()
  $link0 = 0
  $stfs0 = 0
  try { $baseLetters = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.DriveLetter } | ForEach-Object { [string]$_.DriveLetter }) } catch { }
  try { $stfs0 = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystem -eq "StFS" }).Count } catch { }
  # 基线 diag：**只取一次**（这一步可能在客机上要 60 s，但只有一次）。
  try { $link0 = [int](Diag $KD)["MountPubLinkQ"] } catch { $link0 = 0 }
  $vf.link0 = $link0; $vf.stfs0 = $stfs0; $vf.letters0 = ($baseLetters -join ","); $vf.trigger = 0
  $t_w = Get-Date
  $pubQnow = $link0
  $probeI = 0
  for ($wi = 0; $wi -lt 20; $wi++) {
    $vf.poll_n = $wi + 1
    $allw = @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.DriveLetter })
    $stfsN = @($allw | Where-Object { [string]$_.FileSystem -eq "StFS" }).Count
    $newW = @($allw | Where-Object { $baseLetters -notcontains [string]$_.DriveLetter })
    if ($stfsN -gt $stfs0) { $vf.trigger = 1; break }
    if ($newW.Count -gt 0) { $vf.trigger = 2; break }
    # link 计数只在**每 2 s 的状态探针**里取（一次 Diag ≈ 60 s ⇒ 总上界仍由下面的 while 控制）
    if ([int]((Get-Date) - $t_w).TotalMilliseconds -ge ($probeI * 2000)) {
      $probeI++
      if ($probeI -le 2) {
        $dgw = $null
        try { $dgw = Diag $KD } catch { $dgw = $null }
        if ($dgw) { try { $pubQnow = [int]$dgw["MountPubLinkQ"] } catch { } }
        if ($pubQnow -gt $link0) { $vf.trigger = 3; break }
      }
    }
    if ([int]((Get-Date) - $t_w).TotalMilliseconds -ge 60000) { break }
    Start-Sleep -Milliseconds 500
  }
  $vf.wait_ms = [int]((Get-Date) - $t_w).TotalMilliseconds
  $vf.pubq_inloop = $pubQnow
  # 收尾 diag：**只取一次**。
  $dgL = $null
  try { $dgL = Diag $KD } catch { $dgL = $null }
  foreach ($lk in @('MountPubLinkQ', 'ArriveLink', 'ArriveAskN', 'ProvLinkAdd', 'MountPubStage', 'PubRc', 'MountPtNextRc', 'MountPtDevLen')) {
    if ($dgL -and $dgL.ContainsKey($lk) -and $null -ne $dgL[$lk]) { $vf[$lk] = $dgL[$lk] } else { $vf[$lk] = '<缺失>' }
  }
  # ★v39（drv-win 口径）：把「链接建成」与「盘符出现」**分开记**，避免被 ArriveLink（窗口相对指标）误导。
  #   ArriveLink 只是"3×100 ms 内 link_add 涨没涨"；ProvLinkAdd>0 才是"链接建成"的硬证据。
  $vf.link_ok = $false
  try { $vf.link_ok = ([int]$vf['ProvLinkAdd'] -gt 0) } catch { $vf.link_ok = $false }
  Prog "p8:volfs"
HB ("p8 v28 volfs 等待完成 wait_ms=" + $vf.wait_ms + " poll_n=" + $vf.poll_n + " trigger=" + $vf.trigger + " link0=" + $vf.link0 + " link_final=" + [string]$vf['MountPubLinkQ'] + " stfs0=" + $vf.stfs0 + " letters0=" + $vf.letters0 + " MountPubLinkQ=" + [string]$vf['MountPubLinkQ'] + " ArriveLink=" + [string]$vf['ArriveLink'] + " ProvLinkAdd=" + [string]$vf['ProvLinkAdd'])
  try {
    $all = @(Get-Volume -ErrorAction Stop | Where-Object { $_.DriveLetter })
    $vf.gv_count = $all.Count
    $vf.gv_list = (($all | ForEach-Object { "" + $_.DriveLetter + ":" + $_.FileSystem }) -join ",")
    $st = @($all | Where-Object { [string]$_.FileSystem -eq "StFS" })
    $vf.gv_stfs = $st.Count
    if ($st.Count -gt 0) {
      $vf.gv_letter = [string]$st[0].DriveLetter
      $vf.gv_fs = [string]$st[0].FileSystem
      $vf.gv_label = [string]$st[0].FileSystemLabel
      $vf.gv_size = [string]$st[0].Size
    }
  } catch { $vf.gv_err = $_.Exception.Message }
  # `dir` 走**资源管理器同一条路径**（盘符根），成功与否原样记。
  # **目标② 三条一起打**（维护者 2026-11-19 Round 15 后）：不能只看一个 `dir` 的 rc。
  if ($vf.gv_letter) {
    $dr = Native "cmd.exe" @("/c", "dir " + $vf.gv_letter + ":\ /a") 15000
    $vf.dir_rc = $dr.rc; $vf.dir_out = (Clip $dr.out 400)
    try {
      # **逐卷打印**（维护者 2026-11-19）：`Get-Volume -DriveLetter E` 可能返回**多个**对象，
      #   对数组直接取属性会摊平成 "0 97611776" / "Unknown Unknown" 这种假读数（Round 16 就是）。
      #   ⇒ 每卷一条：UniqueId / PartitionId / Size / FileSystem / DriveType / HealthStatus。
      $gfull = @(Get-Volume -DriveLetter $vf.gv_letter -ErrorAction Stop)
      $vf.vol_full_n = $gfull.Count
      $vf.vol_full = @()
      foreach ($gv in $gfull) {
        $vf.vol_full += @{ size = [string]$gv.Size; fs = [string]$gv.FileSystem;
                           fs_type = [string]$gv.FileSystemType; label = [string]$gv.FileSystemLabel;
                           dtype = [string]$gv.DriveType; health = [string]$gv.HealthStatus;
                           unique = [string]$gv.UniqueId; pid = [string]$gv.PartitionId;
                           path = [string]$gv.Path; fsreg = [string]$gv.FileSystemTypeDriveType }
      }
      $vf.vol_full_at = (Get-Date).ToString("HH:mm:ss")
    } catch { $vf.vol_full_err = $_.Exception.Message }
    try {
      $gci = Get-ChildItem ($vf.gv_letter + ":\") -ErrorAction Stop | Select-Object -First 5
      $vf.gci_rc = 0; $vf.gci_out = (Clip (($gci | Out-String).Trim()) 300)
    } catch { $vf.gci_rc = -1; $vf.gci_err = $_.Exception.Message }
  }
  # ★v39（drv-win 口径）：letter_ok 与 link_ok 分开记 ⇒「链接建了但没盘符」能一眼归类。
  $vf.letter_ok = (-not [string]::IsNullOrEmpty([string]$vf.gv_letter))
  Prog "p8:volfs-summary"
HB ("p8 v39 volfs 汇总: link_ok=" + [string]$vf.link_ok + " letter_ok=" + [string]$vf.letter_ok + " gv_letter='" + [string]$vf.gv_letter + "' gv_fs='" + [string]$vf.gv_fs + "' dir_rc=" + [string]$vf.dir_rc + " wait_ms=" + [string]$vf.wait_ms + " poll_n=" + [string]$vf.poll_n + " trigger=" + [string]$vf.trigger + " ProvLinkAdd=" + [string]([string]::Concat("", $vf['ProvLinkAdd'])) + " MountPubLinkQ=" + [string]([string]::Concat("", $vf['MountPubLinkQ'])) + " ArriveLink=" + [string]([string]::Concat("", $vf['ArriveLink'])))
  $R.pos.volfs = $vf
  # ---- (d8) **按 GUID 直接进**（维护者 2026-11-19 Round 19）：绕过字母，直接问我们的 FS 要内容 ----
  #   一刀切开两种病：#1 能列 ⇒ 问题纯在"把卷接上字母"；#1 也列不出 ⇒ FS 侧还有第二个病。
  $gt = @{}
  $gt.at = (Get-Date).ToString("HH:mm:ss")
  $gt.targets = @()
  $guids = @()
  try { foreach ($vv in @($vf.vol_full)) { if ($vv.unique) { $guids += [string]$vv.unique } } } catch { }
  foreach ($gp in $guids) {
    $one = @{ guid = $gp; at = (Get-Date).ToString("HH:mm:ss") }
    $root = $gp.TrimEnd("\") + "\"
    try { $r1 = Native "cmd.exe" @("/c", "dir " + $root) 20000;
          $one.cmd_rc = $r1.rc; $one.cmd_out = (Clip $r1.out 300);
          $one.cmd_lines = @(($r1.out -split "`n") | Where-Object { $_.Trim() }).Count } catch { $one.cmd_err = $_.Exception.Message }
    try { $one.test = [string](Test-Path -LiteralPath $root -ErrorAction Stop) } catch { $one.test_err = $_.Exception.Message }
    try { $ls2 = @(Get-ChildItem -LiteralPath $root -ErrorAction Stop | Select-Object -First 5)
          $one.gci_rc = 0; $one.gci_n = $ls2.Count; $one.gci_out = (Clip (($ls2 | Out-String).Trim()) 220) }
    catch { $one.gci_rc = -1; $one.gci_err = $_.Exception.Message }
    $gt.targets += $one
  }
  # `Get-Partition -DiskNumber 1 | fl *` 的五个字段原文
  try { $p1f = Get-Partition -DiskNumber 1 -ErrorAction Stop | Select-Object -First 1
        $gt.part1 = @{ DriveLetter = [string]$p1f.DriveLetter;
                       AccessPaths = (@($p1f.AccessPaths) -join "; ");
                       Guid = [string]$p1f.Guid; Offset = [string]$p1f.Offset; Size = [string]$p1f.Size } }
  catch { $gt.part1_err = $_.Exception.Message }
  # 若存在 F:（任何形态）也测一次
  $gt.fdrive = @{}
  # **`dir F:\ /a` 原样保留**（维护者 2026-11-19）：这是判定目标②的唯一直接证据 ⇒ 保留 1200 字符 + 行数，
#   文件名字段不截断。
try { $r2 = Native "cmd.exe" @("/c", "dir F:\ /a") 20000
      $gt.fdrive.dir_rc = $r2.rc; $gt.fdrive.dir_out = (Clip $r2.out 1200)
      $gt.fdrive.dir_lines = @(($r2.out -split "`n") | Where-Object { $_.Trim() }).Count } catch { $gt.fdrive.dir_err = $_.Exception.Message }
  try { $gvf = Get-Volume -DriveLetter F -ErrorAction Stop | Select-Object -First 1;
        $gt.fdrive.size = [string]$gvf.Size; $gt.fdrive.fs = [string]$gvf.FileSystem;
        $gt.fdrive.unique = [string]$gvf.UniqueId } catch { $gt.fdrive.err = $_.Exception.Message }
  $R.pos.guidtest = $gt
  HB ("p8 guidtest: n=" + @($gt.targets).Count + " f_rc=" + $gt.fdrive.dir_rc)

  # ---- (d9) **按本卷 uuid 的 Volume GUID 定位**取 FS 内容（维护者 2026-11-19 裁决①，与上面那组并存）----
  #   为什么必须并存：上面那组（ls/reads/queryinfo）用的是 pos.dev =
  #     \\?\GLOBALROOT\Device\StfsVolume<DevSeq> —— 名字是 **DevList 恒空时按 diag 序号猜**出来的
  #     （pos.devsrc="DevSeq"）。r27 实测这条通道 dot/cmd 两路都 return ERROR_PATH_NOT_FOUND(3)，
  #     于是"列不出/读不到"里混着"路径根本不存在" ⇒ **不能算 FS 的结论**（判据侧改记「未测」）。
  #   本组只用**已被证明可达**的入口：\\?\Volume{<盘上 uuid>}\（r27：dir 12 行、gci 5 项、卷标正确）。
  #   选中条件是**实测能列出条目**（退化卷 {1d82debf} 必然 0/ERR ⇒ 不会被选中），并把每个候选的
  #   rc/n/vol 原样留下，选中过程可审计。
  $gf = @{ at = (Get-Date).ToString("HH:mm:ss"); cand = @(); dev = "" }
  $gdev = ""
  $gcands = @()
  try { foreach ($vv in @($vf.vol_full)) { if ($vv.unique) { $gcands += [string]$vv.unique } } } catch { }
  foreach ($g in $gcands) {
    $groot = $g.TrimEnd("\") + "\"
    $pc = @{ guid = $groot }
    try { $ge = @([StfsDev]::Ls($groot)); $pc.ls_rc = [int][StfsDev]::Last; $pc.ls_n = $ge.Count } catch { $pc.ls_err = $_.Exception.Message }
    try { $gv2 = [string]([StfsDev]::Vol($groot))
          if ($gv2 -like "ERR *") { $pc.vol_err = $gv2 } else { $pc.vol = (Clip $gv2 120) } } catch { $pc.vol_x = $_.Exception.Message }
    $gf.cand += $pc
    if ((-not $gdev) -and ($pc.ContainsKey("ls_n")) -and ([int]$pc.ls_n -gt 0)) { $gdev = $groot }
  }
  $gf.dev = $gdev
  if ($gdev -ne "") {
    $gls = @{}
    foreach ($p in @("", "\d", "\c", "\lim", "\cap", "\s10")) {
      $one = @{ rc = 1; out = ""; how = "pinvoke" }
      try {
        $ents2 = @([StfsDev]::Ls($gdev + $p))
        $one.rc = [int][StfsDev]::Last
        $one.n = $ents2.Count
        $lines2 = @()
        foreach ($e2 in $ents2) {
          $f2 = ([string]$e2).Split([char]124)
          $kind2 = if ((([int]$f2[1]) -band 0x10) -ne 0) { "[DIR] " } else { "[FILE]" }
          $lines2 += ($kind2 + " " + $f2[0] + "  size=" + $f2[2])
        }
        $one.out = ($lines2 -join "`r`n")
      } catch { $one.err = $_.Exception.Message }
      $gls[$p] = $one
      HBN ("p8 guidfs ls [" + $p + "] rc=" + $one.rc + " n=" + $one.n)
    }
    $gf.ls = $gls
    $grd = @{}
    foreach ($p in @("\c\g", "\lim\i1992", "\lim\b100000")) {
      try {
        $b2 = [StfsDev]::Read($gdev + $p)
        if ($null -eq $b2) { $grd[$p] = @{ ok = $false; err = ("pinvoke last=" + [StfsDev]::Last) } }
        else { $grd[$p] = @{ ok = $true; len = $b2.Length; sha256 = ([BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash($b2)) -replace "-", "").ToLower() } }
      } catch { $grd[$p] = @{ ok = $false; err = $_.Exception.Message } }
      HBN ("p8 guidfs read [" + $p + "] ok=" + $grd[$p].ok)
    }
    $gf.reads = $grd
    $gqi = @{ path = "\lim\b100000" }
    try {
      $st3 = [string]([StfsDev]::Stat($gdev + "\lim\b100000"))
      if ($st3 -like "ERR *") { $gqi.item_ok = $false; $gqi.item_err = $st3 } else {
        $f3 = $st3.Split([char]124); $gqi.item_ok = $true; $gqi.length = [long]$f3[0]; $gqi.attrs = [int]$f3[1]
      }
    } catch { $gqi.item_ok = $false; $gqi.item_err = $_.Exception.Message }
    $gf.queryinfo = $gqi
    # 写保护：与反例④**同一问法**（写文件/建目录/拷文件），只是入口换成 GUID —— 两侧读数可并列比对。
    $gw = @{}
    $wok1 = [StfsDev]::WriteText($gdev + "\wtest.txt", "x")
    $gw.write_ok = $wok1
    if (-not $wok1) {
      $gw.write_last = [int][StfsDev]::Last
      # ★v3 修（2026-11-19 实测暴露）：HRESULT 必须按**有符号 32 位**记 —— 判据比的是
      #   -2147024877 = 0x80070013。v2 只算了无符号值（2147942400 + last），于是 0x80070013
      #   被记成 2147942419 ⇒ 判据假红（第一轮 GUID 组 19 条里唯一那条红就是它）。
      $hr64 = [int64](2147942400L + [int64][StfsDev]::Last)
      if ($hr64 -gt 2147483647L) { $hr64 = $hr64 - 4294967296L }
      $gw.write_hr = [int32]$hr64
    }
    $gw.mkdir_rc = if ([StfsDev]::MkDir($gdev + "\wtest")) { 0 } else { [int][StfsDev]::Last }
    $gw.copy_rc = if ([StfsDev]::Copy("$DIR\ping.txt", $gdev + "\wtest.txt")) { 0 } else { [int][StfsDev]::Last }
    $gf.wr = $gw
    HB ("p8 guidfs wr: w=" + $gw.write_ok + " hr=" + [string]$gw.write_hr + " mk=" + $gw.mkdir_rc + " cp=" + $gw.copy_rc)
  }
  $R.pos.guidfs = $gf
  HB ("p8 guidfs dev=" + (Clip $gdev 80) + " cand=" + @($gf.cand).Count)

  HB ("p8 volfs: gv_ok=" + $vf.gv_ok + " fs=" + $vf.gv_fs + " dir_rc=" + $vf.dir_rc)
  # ---- (d3) **"E: 打开的到底是哪台设备"三步探针**（维护者 2026-11-18 批准，判据侧只读）----
  #   为什么必须做：VR* 八次查询**全部 SUCCESS**（cls 交替 5/1）⇒ 我们确实答了 "StFS"；
  #   于是问题不再是"没人问"，而是"**问到的是不是 E: 那台**"。`PubUseProvName=1 / MountPtDevLen=20`
  #   说明我们把发布名换成了 provider 的 ⇒ MountMgr 眼里"挂载设备"可能是 provider，而不是我们的 fsdo。
  #   口径：每一步**原样记 rc + 时刻**；`Mounted` 在 pos 证据里是 1、在最终 diag 里是 0（收尾已卸卷），
  #   同一份报告里两个值 ⇒ 必须带"抓取时刻 + 当时 Mounted"，否则下一个人会当成矛盾。
  # ★v28（任务安排）：volprobe 进门键 —— 下次卡在"卷已挂上之后"时，能分清卡在哪个子步。
  #   纪律：只加数字序号 + 一个短标签，落盘走 HB（POST /hb），卡死时它就是最后一帧。
  Prog "p8:volprobe-begin"
HB ("p8 step=40 volprobe_begin")
  $vp = @{}
  $vp.at = (Get-Date).ToString("HH:mm:ss")
  try { $vp.mounted_at = [string]$R.pos.diag.Mounted } catch { $vp.mounted_at = "<缺失>" }
  if (-not $vp.mounted_at -or $vp.mounted_at -eq "") { $vp.mounted_at = "<缺失>" }
  # **环的前后差**（维护者 2026-11-18 批准）：我们的卷信息环 VR0..VR7 是**滚动写**的，
  #   "有没有被问"可由**前后差**直接判 —— 不用改驱动、不用重编（本轮驱动产物必须逐字不变）。
  #   注意：VR* 是 last-write-wins 的滚动环 ⇒ **每次调用后立刻取**，不许攒到最后。
  function RingSnap {
    param($D)
    $h = @{}
    # `ProvDispDef` / `ProvDispRc` / `ProvFwdN` 是 drv-win 说的"路由闭环键"；
    #   **可能永远不存在**（B2 的两个真值文件里就没有）—— 键不存在就记 `<缺失>`，**不补 0**：
    #   "缺失"本身是结论（= provider 的 default 分支没被走过）。
    foreach ($k in @("VR0","VR1","VR2","VR3","VR4","VR5","VR6","VR7","VSt","QvCls",
                     "ProvDispDef","ProvDispRc","ProvFwdN")) {
      if ($null -eq $D[$k]) { $h[$k] = "<缺失>" } else { $h[$k] = [string]$D[$k] }
    }
    $h["_at"] = (Get-Date).ToString("HH:mm:ss")
    return $h
  }
  function RingDiff {
    param($X, $Y)
    $o = @()
    foreach ($k in $X.Keys) {
      if ($k -eq "_at") { continue }
      if ([string]$X[$k] -ne [string]$Y[$k]) { $o += ($k + ":" + $X[$k] + "→" + $Y[$k]) }
    }
    return ($o -join "; ")
  }
  $vp.ringA = RingSnap (Diag $KD)
  $vp.diff_note = "A_A1 不同 ⇒ 对 E:\\ 的调用确实问到我们；A1_A2 不同 ⇒ 卷设备路径也问到；三者都不变 ⇒ 一次都没到我们"
  #   ① 对**盘符**调 GetVolumeInformation（managed：DriveInfo.DriveFormat/VolumeLabel）
  $letters = @()
  try { $letters = @($vf.gv_list -split "," | ForEach-Object { ($_ -split ":")[0] } | Where-Object { $_ }) } catch { }
  $vp.letters = ($letters -join ",")
  $vp.by_letter = @()
  foreach ($L in $letters) {
    $one = @{ letter = $L }
    $one.at = (Get-Date).ToString("HH:mm:ss")
    try {
      $di = New-Object System.IO.DriveInfo($L)
      $one.rc = 0
      $one.fs = [string]$di.DriveFormat
      $one.label = [string]$di.VolumeLabel
      $one.drive_type = [string]$di.DriveType
      $one.total = [string]$di.TotalSize
    } catch { $one.rc = -1; $one.err = $_.Exception.Message }
    $vp.by_letter += $one
  }
  # 对**盘符**的调用刚做完 ⇒ **立刻**抓 A1（滚动环，攒到最后就丢）
  $vp.ringA1 = RingSnap (Diag $KD)
  $vp.diff_A_A1 = (RingDiff $vp.ringA $vp.ringA1)
  #   ② 卷 GUID 路径（\\?\\Volume{...}\\）的 GetVolumeInformation
  $vp.by_volume = @()
  try {
    $mvv = Native "mountvol.exe" @() 30000
    $vp.mountvol_rc = $mvv.rc
    $cur = $null
    foreach ($ln in ($mvv.out -split "`n")) {
      if ($ln -match "^\\\?\\Volume\{") { $cur = $ln.Trim() }
      elseif ($cur -and $ln -match "([A-Z]):\\") {
        $Lt = $Matches[1]
        $one = @{ volume = $cur; letter = $Lt; at = (Get-Date).ToString("HH:mm:ss") }
        try {
          $di = New-Object System.IO.DriveInfo($Lt)
          $one.rc = 0; $one.fs = [string]$di.DriveFormat; $one.label = [string]$di.VolumeLabel
        } catch { $one.rc = -1; $one.err = $_.Exception.Message }
        $vp.by_volume += $one
        $cur = $null
      }
    }
  } catch { $vp.mountvol_err = $_.Exception.Message }
  # 对**卷 GUID 路径**的调用刚做完 ⇒ 立刻抓 A2
  $vp.ringA2 = RingSnap (Diag $KD)
  $vp.diff_A1_A2 = (RingDiff $vp.ringA1 $vp.ringA2)
  # **判读规则**（写进结论行，别只看 rc）：
  #   diff(A,A1) 非空 ⇒ E:\ 那次**真问到我们** ⇒ 我们答了却仍不显示 ⇒ 内容/枚举面问题；
  #   diff(A,A1) 空、diff(A1,A2) 非空 ⇒ 盘符路径没到我们、卷设备路径到了 ⇒ MountMgr/符号链接绕过；
  #   两者都空 ⇒ 这次调用**一次都没到我们** ⇒ 走的是别人的设备（配 DevNameResolveAnyRc=0 的发布名查是谁）。
  if ($vp.diff_A_A1) { $vp.verdict_hint = "盘符调用真问到我们 ⇒ 内容/枚举面" }
  elseif ($vp.diff_A1_A2) { $vp.verdict_hint = "盘符绕过去了、卷设备到了我们 ⇒ MountMgr/符号链接" }
  else { $vp.verdict_hint = "一次都没到我们 ⇒ 走的是别人的设备" }
  #   ③ 卷 → 物理盘/偏移（与介质几何对）：Get-Partition 若可用则记 DiskNumber/Offset/Size
  $vp.extents = @()
  foreach ($L in $letters) {
    try {
      $pt = Get-Partition -DriveLetter $L -ErrorAction Stop
      $vp.extents += @{ letter = $L; disk = [string]$pt.DiskNumber; offset = [string]$pt.Offset;
                        size = [string]$pt.Size; at = (Get-Date).ToString("HH:mm:ss") }
    } catch { $vp.extents += @{ letter = $L; rc = -1; err = $_.Exception.Message } }
  }
  $R.pos.volprobe = $vp
  HB ("p8 volprobe: letters=" + $vp.letters + " by_letter=" + $vp.by_letter.Count + " by_volume=" + $vp.by_volume.Count)
  HB ("p8 step=49 volprobe_end")
  # ---- (d4) **逐次**探针（维护者 2026-11-18 批准）：每次调用前后各抓一次环，delta 归到那次 op 名下 ----
  #   为什么要逐次：A/A1/A2 三张快照只能给出"窗口内变了没有"，无法回答"是哪一条调用没有到我们"。
  #   ⚠️ Windows 会按卷缓存卷信息 ⇒ 环没动时**再做一次并标 retry=1**，把"缓存命中"与"根本没到我们"分开。
  function RingSnap2 {
    param($D)
    $h = @{}
    foreach ($k in @("VR0","VR1","VR2","VR3","VR4","VR5","VR6","VR7","VSt","QvCls")) {
      if ($null -eq $D[$k]) { $h[$k] = "<缺失>" } else { $h[$k] = [string]$D[$k] }
    }
    return $h
  }
  function RingDelta2 {
    param($B, $A)
    $o = @()
    foreach ($k in $B.Keys) { if ([string]$B[$k] -ne [string]$A[$k]) { $o += ($k + ":" + $B[$k] + "→" + $A[$k]) } }
    return ($o -join "; ")
  }
  function OpProbe {
    param([string]$Name, [scriptblock]$Body)
    $b = RingSnap2 (Diag $KD)
    $out = "<未执行>"; $err = ""
    try { $out = [string](& $Body) } catch { $err = $_.Exception.Message }
    $a = RingSnap2 (Diag $KD)
    $dl = RingDelta2 $b $a
    $rec = @{ op = $Name; at = (Get-Date).ToString("HH:mm:ss"); out = $out; err = $err;
              delta = $dl; hit = [bool]$dl; retry = 0 }
    if (-not $dl) {
      # 环没动 ⇒ 可能是**缓存命中**（不是"没到我们"）⇒ 再做一次并标注
      $b2 = RingSnap2 (Diag $KD)
      $out2 = "<未执行>"; $err2 = ""
      try { $out2 = [string](& $Body) } catch { $err2 = $_.Exception.Message }
      $a2 = RingSnap2 (Diag $KD)
      $rec.retry = 1; $rec.out2 = $out2; $rec.err2 = $err2
      $rec.delta = (RingDelta2 $b2 $a2); $rec.hit = [bool]$rec.delta
    }
    return $rec
  }
  Prog "p8:volprobe-ops-begin"
HB ("p8 step=50 volprobe_ops_begin")
  $ops = @()
  $E = $null
  # **取字母规则**（维护者 2026-11-18）：`Get-Volume` 里 **fs 名为空** 的那个字母才是"有卷无文件系统"的候选；
  #   取不到 ⇒ `<无盘符>` 并**跳过整组 op**（别像上一轮那样打到 C: 上）。
  try {
    $cand = @()
    foreach ($v in @(Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.DriveLetter })) {
      if ([string]::IsNullOrWhiteSpace([string]$v.FileSystem)) { $cand += [string]$v.DriveLetter }
    }
    if ($cand.Count -gt 0) { $E = $cand[0] }
  } catch { }
  if (-not $E) { try { if ($vf.gv_list -match "E:") { $E = "E" } } catch { } }
  if (-not $E) { $E = "<无盘符>" }   # 取不到就**跳过整组 op**（别打到 C: 上）
  if ($E -eq "<无盘符>") {
    $vp2 = @{ ops = @(); E = $E; at = (Get-Date).ToString("HH:mm:ss"); skipped = "无盘符 ⇒ 整组 op 跳过" }
  }
  if ($E -ne "<无盘符>") {
  $ops += OpProbe ("DriveInfo(" + $E + ")") { (New-Object System.IO.DriveInfo($E)).DriveFormat }
  $ops += OpProbe ("open \\.\" + $E + ":") {
    $fs = [IO.File]::Open("\\.\" + $E + ":", [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    $ok = "opened"; $fs.Close(); $ok }
  $ops += OpProbe ("cmd vol " + $E + ":") { $r = Native "cmd.exe" @("/c", "vol " + $E + ":") 15000; "rc=" + $r.rc + " " + (Clip $r.out 120) }
  $ops += OpProbe ("cmd fsutil volumeinfo " + $E + ":") { $r = Native "cmd.exe" @("/c", "fsutil fsinfo volumeinfo " + $E + ":\\") 20000; "rc=" + $r.rc + " " + (Clip $r.out 200) }
  $ops += OpProbe ("cmd dir " + $E + ":\ /a") { $r = Native "cmd.exe" @("/c", "dir " + $E + ":\ /a") 20000; "rc=" + $r.rc + " " + (Clip $r.out 160) }
  $vp2 = @{ ops = $ops; E = $E; at = (Get-Date).ToString("HH:mm:ss") }
  }
  $R.pos.volprobe_ops = $vp2
  HB ("p8 volprobe_ops: n=" + $ops.Count)
  HB ("p8 step=59 volprobe_ops_end")
  # ---- (d5) **"E: 是谁"媒体映射组**（维护者 2026-11-18：Round 1/2 结论的**前置门**）----
  #   为什么：`open \\.\E:` 成功但 `vol E:` 说没这个驱动器 ⇒ 只可能是"有卷设备、没装文件系统"；
  #   但 **E: 是不是我们那块 145 MB 介质**，之前没有证据（报告里连 DiskNumber/Offset 都没有）。
  $mm = @{}
  $mm.at = (Get-Date).ToString("HH:mm:ss")
  try {
    $mm.disks = @(Get-Disk -ErrorAction Stop | ForEach-Object {
      @{ number = [string]$_.Number; name = [string]$_.FriendlyName; size = [string]$_.Size;
         style = [string]$_.PartitionStyle } })
  } catch { $mm.disks_err = $_.Exception.Message }
  try {
    $mm.partitions = @(Get-Partition -ErrorAction Stop | ForEach-Object {
      @{ disk = [string]$_.DiskNumber; part = [string]$_.PartitionNumber; offset = [string]$_.Offset;
         size = [string]$_.Size; type = [string]$_.Type; letter = [string]$_.DriveLetter } })
  } catch { $mm.partitions_err = $_.Exception.Message }
  try {
    $mv2 = Native "mountvol.exe" @() 30000
    $mm.mountvol = @(($mv2.out -split "`n") | Where-Object { $_ -match "Volume|:" } | ForEach-Object { $_.Trim() })
  } catch { $mm.mountvol_err = $_.Exception.Message }
  # IOCTL_STORAGE_GET_DEVICE_NUMBER(0x2D1080)：直接问"你是哪块盘的哪个分区"（比字符串比对硬）
  $mm.ioctl = @()
  try {
    if ($null -eq ("StfsDevNum" -as [type])) {
  $dnSrc = @"
using System;
using System.Runtime.InteropServices;
public static class StfsDevNum {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  public static extern IntPtr CreateFileW(string n, uint acc, uint share, IntPtr sec, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool DeviceIoControl(IntPtr h, uint code, IntPtr inb, uint inl, byte[] outb, uint outl, out uint ret, IntPtr ov);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr h);
  public static string Ask(string path) {
    IntPtr h = CreateFileW(path, 0, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
    if (h == (IntPtr)(-1)) { return "open_fail=" + Marshal.GetLastWin32Error(); }
    try {
      byte[] buf = new byte[12]; uint got;   // STORAGE_DEVICE_NUMBER = 3 x DWORD = 12 B
      bool ok = DeviceIoControl(h, 0x2D1080u, IntPtr.Zero, 0, buf, 12, out got, IntPtr.Zero);
      if (!ok) { return "ioctl_fail=" + Marshal.GetLastWin32Error(); }
      uint dev = BitConverter.ToUInt32(buf, 0);
      uint part = BitConverter.ToUInt32(buf, 4);
      return "dev=" + dev + " part=" + part + " got=" + got;
    } finally { CloseHandle(h); }
  }
}
"@
      Add-Type -TypeDefinition $dnSrc -Language CSharp -ErrorAction SilentlyContinue | Out-Null
    }
    try { $mm.ioctl += @{ path = "E:"; ans = [StfsDevNum]::Ask("\\.\" + $E + ":") } } catch { }
    foreach ($ln in $mm.mountvol) {
      if ($ln -match "^(\\\?\\Volume\{[^}]+\}\\)") {
        $gp = $Matches[1]
        try { $mm.ioctl += @{ path = $gp; ans = [StfsDevNum]::Ask($gp) } } catch { }
      }
    }
  } catch { $mm.ioctl_err = $_.Exception.Message }
  $R.pos.media_map = $mm
  # ---- (d6) **身份读数**（维护者 2026-11-18 Round 3）：把 E: 钉死到某块盘，并**从客机读 MBR** ----
  $idn = @{}
  $idn.at = (Get-Date).ToString("HH:mm:ss")
  # **显式点名**查 disk1 的分区（维护者 2026-11-18）：之前的"零分区行"可能是**遍历口径**造成 ——
  #   若 `Get-Partition -DiskNumber 1` 有输出，那"零分区行"就是假事实，必须重判。
  try { $idn.part_by_num = ((Get-Partition -DiskNumber 1 -ErrorAction Stop | Out-String).Trim()) }
  catch { $idn.part_by_num_err = $_.Exception.Message }
  try { $idn.part_via_disk = ((Get-Disk 1 -ErrorAction Stop | Get-Partition -ErrorAction Stop | Out-String).Trim()) }
  catch { $idn.part_via_disk_err = $_.Exception.Message }
  try {
    $d1 = Get-Disk -Number 1 -ErrorAction Stop
    $idn.disk1 = @{ size = [string]$d1.Size; style = [string]$d1.PartitionStyle;
                    offline = [string]$d1.IsOffline; readonly = [string]$d1.IsReadOnly;
                    boot = [string]$d1.IsBoot; system = [string]$d1.IsSystem;
                    bus = [string]$d1.BusType; serial = [string]$d1.SerialNumber;
                    op = [string]$d1.OperationalStatus; health = [string]$d1.HealthStatus }
  } catch { $idn.disk1_err = $_.Exception.Message }
  try {
    $gvE = Get-Volume -DriveLetter $E -ErrorAction Stop
    $idn.vol = @{ letter = $E; size = [string]$gvE.Size; fs = [string]$gvE.FileSystem;
                  fs_type = [string]$gvE.FileSystemType; label = [string]$gvE.FileSystemLabel;
                  health = [string]$gvE.HealthStatus }
  } catch { $idn.vol_err = $_.Exception.Message }
  # **客机侧读 disk1 的第 0 扇区**（最硬一条）：宿主侧断言过 0x1BE+4==0x07、start=2048、sect=262144
  $idn.mbr = @{}
  $idn.mbr_all = @()
  foreach ($path in @("\\\\.\\PhysicalDrive1", "\\\\.\\Harddisk1\\Partition0")) {
    try {
      $fsx = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
      $buf = New-Object byte[] 512
      $null = $fsx.Read($buf, 0, 512)
      $fsx.Close()
      $sig = "{0:X2}{1:X2}" -f $buf[510], $buf[511]
      $ptype = $buf[0x1BE + 4]
      $start = [BitConverter]::ToUInt32($buf, 0x1BE + 8)
      $sect = [BitConverter]::ToUInt32($buf, 0x1BE + 12)
      $rec = @{ path = $path; rc = 0; sig = $sig; type = ("0x{0:X2}" -f $ptype);
                start = [string]$start; sect = [string]$sect;
                ok = ($sig -eq "55AA" -and $ptype -eq 0x07 -and $start -eq 2048 -and $sect -eq 262144) }
      $idn.mbr_all += $rec
      if (-not $idn.mbr -or $idn.mbr["ok"] -ne $true) { $idn.mbr = $rec }
    } catch { $idn.mbr_all += @{ path = $path; rc = -1; err = $_.Exception.Message } }
  }
  # ---- (d7) **盘↔字母↔镜像 全表**（维护者 2026-11-18 Round 5）：只读，回答"我们的分区为什么没盘符" ----
  #   要点：对**每个** disk **点名** `Get-Partition -DiskNumber N`（不再全表筛 —— 那就是上一轮假事实的来源）。
  $mt = @{}
  $mt.at = (Get-Date).ToString("HH:mm:ss")
  try { $mt.disks = ((Get-Disk -ErrorAction Stop | Select-Object Number,FriendlyName,Size,PartitionStyle,BusType,Location,Path | Out-String).Trim()) } catch { $mt.disks_err = $_.Exception.Message }
  $mt.parts = @{}
  try { foreach ($d in @(Get-Disk -ErrorAction SilentlyContinue)) {
          $n = [string]$d.Number
          try { $mt.parts[$n] = ((Get-Partition -DiskNumber $d.Number -ErrorAction Stop | Select-Object DiskNumber,PartitionNumber,Offset,Size,Type,DriveLetter | Out-String).Trim()) }
          catch { $mt.parts[$n] = ("err=" + $_.Exception.Message) }
        } } catch { }
  try { $mt.volumes = ((Get-Volume -ErrorAction Stop | Select-Object DriveLetter,FileSystemLabel,FileSystem,Size,HealthStatus,DriveType | Out-String).Trim()) } catch { $mt.volumes_err = $_.Exception.Message }
  # **我们那个分区点名 + 它的卷**
  try {
    $p1 = Get-Partition -DiskNumber 1 -ErrorAction Stop | Select-Object -First 1
    $mt.disk1_part = @{ disk = [string]$p1.DiskNumber; part = [string]$p1.PartitionNumber;
                        offset = [string]$p1.Offset; size = [string]$p1.Size;
                        type = [string]$p1.Type; letter = ("<空>" + [string]$p1.DriveLetter) }
    try { $mt.disk1_vol = ((Get-Volume -Partition $p1 -ErrorAction Stop | Format-List * | Out-String).Trim()) }
    catch { $mt.disk1_vol_err = $_.Exception.Message }
  } catch { $mt.disk1_part_err = $_.Exception.Message }
  # **字母穷举**：确认"没字母"不是"字母被占满"
  $busy = @()
  foreach ($c in [char[]](65..90)) {
    $L = [string]$c
    try { $v = Get-Volume -DriveLetter $L -ErrorAction Stop;
          $busy += ($L + ":=" + [string]$v.FileSystem + "/" + [string]$v.Size) } catch { }
  }
  $mt.letters_busy = ($busy -join "; ")
  # **当前挂载的 VHD 清单**（夹具纪律：neg3 那类负对照 VHD 必须在主测量前卸掉）
  try { $mt.virtual_disks = ((Get-Disk -ErrorAction Stop | Where-Object { [string]$_.BusType -match "Virtual|File" } | Select-Object Number,FriendlyName,Size,BusType,Location | Out-String).Trim()) } catch { }
  # MBR 原始字节：`PhysicalDrive1` 走不通 ⇒ 顺带试 `PhysicalDrive7`（E: 那块），两条各记 rc
  try {
    $mb2 = @()
    foreach ($pp in @("\\.\PhysicalDrive1", "\\.\PhysicalDrive7")) {
      try { $f2 = [IO.File]::Open($pp, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
            $b2 = New-Object byte[] 512; $null = $f2.Read($b2, 0, 512); $f2.Close()
            $mb2 += @{ path = $pp; rc = 0; sig = ("{0:X2}{1:X2}" -f $b2[510], $b2[511]); type = ("0x{0:X2}" -f $b2[0x1BE+4]);
                       start = [string]([BitConverter]::ToUInt32($b2, 0x1BE+8)); sect = [string]([BitConverter]::ToUInt32($b2, 0x1BE+12)) } }
      catch { $mb2 += @{ path = $pp; rc = -1; err = $_.Exception.Message } }
    }
    $mt.mbr = $mb2
  } catch { }
  $R.pos.media_table = $mt
  HB ("p8 media_table: disks=" + @($mt.parts.Keys).Count + " busy=" + $mt.letters_busy.Length)
  $R.pos.media_ident = $idn
  HB ("p8 media_ident: E=" + $E + " mbr_ok=" + $idn.mbr["ok"])

  HB ("p8 media_map: disks=" + @($mm.disks).Count + " parts=" + @($mm.partitions).Count + " ioctl=" + @($mm.ioctl).Count)

  HB ("p8 volprobe_ops: n=" + $ops.Count + " hits=" + (@($ops | Where-Object { $_.hit }).Count))


  $R.pos.queryvolinfo = @{ vol_rc = $vvrc; vol_out = $vt; vol_err = $vverr; vol_how = $vhow; root_out = $R.pos.ls[""].out }
  Prog "p8:meta-done"
HB "p8 meta done"
  # (e) 负对照④：只读卷上任何写都必须失败（写保护，绝不假成功）
  # ★2026-11-19（维护者 裁决①表第三行）：反例④**跟随目标② 的定位 = 盘符**。
  #   原来它走 pos.dev（GLOBALROOT 猜名），r27 现场 4 条全是 pinvoke last=3（ERROR_PATH_NOT_FOUND）
  #   ⇒ 判出来的红是"路径不存在"，不是"写保护没生效"。写拒绝是"卷可用"的一部分，必须走
  #   用户真正会走的入口；GUID 那一侧另有【反例④[GUID 定位]】单列。
  $w = @{}
  $wroot = $dev
  $w_entry = "GLOBALROOT(dev)"
  if ($null -ne $E -and ([string]$E -match '^[A-Za-z]$')) { $wroot = ([string]$E) + ":\"; $w_entry = "letter" }
  $w.entrance = $w_entry
  $w.root = $wroot
  # 源文件必须**真实存在**（d17–d22 的 copy 负对照一直是空转：C:\stfs\ping.txt 从未被创建过）
  try { [IO.File]::WriteAllText("$DIR\ping.txt", "x") } catch { W ("neg4 源文件造不出：" + $_.Exception.Message) }
  $wr = [StfsDev]::WriteText($wroot + "wtest.txt", "x")
  # ★ D36：HRESULT 必须按**有符号 32 位**上报（判据比的是 -2147024877 = 0x80070013）。
  #   以前直接写 2147942419（无符号）⇒ 数值一样、符号相反、判据判红。
  if ($wr) { $w.write_hr = 0 } else {
    $hr64 = [int64](2147942400L + [int64][StfsDev]::Last)
    if ($hr64 -gt 2147483647L) { $hr64 = $hr64 - 4294967296L }
    $w.write_hr = [int32]$hr64; $w.write_msg = ("pinvoke last=" + [StfsDev]::Last)
  }
  $ok1 = [StfsDev]::MkDir($wroot + "wtest"); $w.mkdir_rc = if ($ok1) { 0 } else { [int][StfsDev]::Last }
  $ok2 = [StfsDev]::Copy("$DIR\ping.txt", $wroot + "wtest.txt"); $w.copy_rc = if ($ok2) { 0 } else { [int][StfsDev]::Last }
  $st2 = [string]([StfsDev]::Stat($wroot + "wtest.txt"))
  $w.after_dir_rc = if ($st2 -like "ERR *") { 1 } else { 0 }; $w.after_dir_out = (Clip $st2 120)
  $w.medium_sha_after_writes = Hash $MED
  $R.neg4 = $w
  W ("正对照 mounted=" + $mounted + " dev=" + $dev + " write_hr=" + $w.write_hr)
  HB ("p8 writes done hr=" + $w.write_hr + " mkdir_rc=" + $w.mkdir_rc)
  } catch { W ("!!! p8 主体未处理异常（已如实记红，继续发 evidence-b）：" + $_.Exception.Message); $R.pos.p8_err = $_.Exception.Message
    # ★ D32：把**行号**与调用栈一起留下 —— d31 只报了"不能对 Null 值表达式调用方法"，
    #   整段 p8 里能这样抛的地方有十几处，没有行号就只能靠猜。
    try { $R.pos.p8_err_line = [int]$_.InvocationInfo.ScriptLineNumber } catch { }
    try { $R.pos.p8_err_pos = ([string]$_.InvocationInfo.PositionMessage) -replace "\s+", " " } catch { }
    try { $R.pos.p8_err_stack = ([string]$_.ScriptStackTrace) -replace "\s+", " | " } catch { } }
  # ★第⑰轮：探针跑完后再发一段（含探针之后的 Um*Ok/Um*St、粘性 IoAbandonN）。
  $R.pos.diag_after = Diag $KD
  try { Post "pos-evidence-b" ($R.pos | ConvertTo-Json -Depth 8) } catch { }
  HB "p8 evidence-b posted"
}
# ★v16 ②（维护者 进攻方案）：**压力循环 12 次 mount/dismount**。
#   理由：每次挂载/拆除都会走一遍「VPB 引用计数归零 + 拆除 + 再挂载」，正是疑似双重释放的路径；
#   间歇竞态命中率约 1/2~1/3 ⇒ 一次不崩证明不了什么，12 次里任意一次命中就当场崩（verifier 0x9 会抓）。
#   纪律：只动介质附加/摘除（host 侧 Mount/Dismount-DiskImage），不碰判据；某次失败照记、不中断循环。
$stress = @()
$stressOk = 0
for ($si = 1; $si -le 12; $si++) {
  $t_s = Get-Date
  # ★v19（任务安排）：**真的挂上再拆** —— 上一版 i>=2 时 attach 完 mounted 一直是 0、
  #   mount_calls 全程 1 ⇒ 那 11 次只测了“attach 一个已有卷的盘”，没测“挂载→拆除”，
  #   所以 VpbNotFreed 从来没被写。现在每一步都等状态真的翻转（有界 20 s），并把等待轮数记下来。
  $mvn0 = [string](Diag $KD)["MvnEntryN"]
  $sa = AttachVhdProg $MED 180
  $waitUp = -1
  for ($w = 0; $w -lt 40; $w++) {
    $dw = Diag $KD
    if (([string]$dw["Mounted"]) -eq "1") { $waitUp = $w; break }
    Start-Sleep -Milliseconds 500
  }
  $sda = Diag $KD
  Start-Sleep -Seconds 2
  $sdd = DetachVhd $MED $false
  $waitDn = -1
  for ($w = 0; $w -lt 40; $w++) {
    $dw2 = Diag $KD
    if (([string]$dw2["Mounted"]) -ne "1") { $waitDn = $w; break }
    Start-Sleep -Milliseconds 500
  }
  $sdb = Diag $KD
  $one = @{
    i = $si; at = (Get-Date).ToString("HH:mm:ss"); el = [int]((Get-Date) - $t_s).TotalSeconds
    a_rc = $sa.rc; a_how = $sa.how; d_rc = $sdd.rc; d_how = $sdd.how
    a_mounted = [string]$sda["Mounted"]; d_mounted = [string]$sdb["Mounted"]
    vpb_not_freed = [string]$sdb["VpbNotFreed"]; mount_calls = [string]$sdb["MountCalls"]
    mvn0 = $mvn0; mvn1 = [string]$sdb["MvnEntryN"]; wait_up = $waitUp; wait_dn = $waitDn
    # ★v21（任务安排）：把「进门后停在哪一步」和「回收块看没看见/身份对不对」逐次采下来。
    #   为什么要逐次：首挂是 StepTry=7/StepOk=8，而重挂 11/12 次 Mounted 不置 1 —— 只有逐次才看得出停在第几步。
    #   只采不判，判据一律不动。
    step_try_up = [string]$sda["StepTry"]; step_ok_up = [string]$sda["StepOk"]
    mount_fail_up = [string]$sda["MountFail"]; mount_last_rc_up = [string]$sda["MountLastRc"]
    step_try_dn = [string]$sdb["StepTry"]; step_ok_dn = [string]$sdb["StepOk"]
    mount_fail_dn = [string]$sdb["MountFail"]; mount_last_rc_dn = [string]$sdb["MountLastRc"]
    devname_busy = [string]$sda["DevNameBusy"]
    reclaim_seen = [string]$sda["ReclaimSeen"]; reclaim_ours = [string]$sda["ReclaimOurs"]
    reclaim_ext_sz_real = [string]$sda["ReclaimExtSzReal"]
    reclaim_why = [string]$sda["DevNameReclaimWhy"]; reclaim_n = [string]$sda["DevNameReclaim"]
    # ★v23（任务安排 件33）：单飞四读数 —— 只采不判。
    inflight_rel = [string]$sda["MountInflightRel"]; inflight_held = [string]$sda["MountInflightHeld"]
    winner_step = [string]$sda["MountWinnerStep"]; winner_rc = [string]$sda["MountWinnerRc"]
    busy_exit = [string]$sda["MountBusyExit"]; wait_same = [string]$sda["MountWaitSame"]
    # ★v24（任务安排 件34）：单飞搬到「建设备之前」⇒ 新增 MountLockAt 与几条早门读数，只采不判。
    mount_lock_at = [string]$sda["MountLockAt"]
    devname_try1 = [string]$sda["DevNameTry1"]; mvexit = [string]$sda["MVExit"]
    oem4_c0 = [string]$sda["Oem4C0"]; notstfs_c0 = [string]$sda["NotStfsC0"]
  }
  $stress += $one
  # ok 的判据提高一档：attach/detach 成功 **且** 中途真的挂上过（Mounted=1 在 $sda 里）
  if ($sa.rc -eq 0 -and $sdd.rc -eq 0 -and ([string]$sda["Mounted"]) -eq "1") { $stressOk++ }
  HB ("p8 v24 stress i=" + $si + "/12 a_rc=" + $sa.rc + " d_rc=" + $sdd.rc + " up_mounted=" + [string]$sda["Mounted"] + "(w" + $waitUp + ") LockAt=" + [string]$sda["MountLockAt"] + " WinStep=" + [string]$sda["MountWinnerStep"] + " WinRc=" + [string]$sda["MountWinnerRc"] + " InflightRel=" + [string]$sda["MountInflightRel"] + " BusyExit=" + [string]$sda["MountBusyExit"] + " MVExit=" + [string]$sda["MVExit"] + " StepTry=" + [string]$sda["StepTry"] + " StepOk=" + [string]$sda["StepOk"] + " MountFail=" + [string]$sda["MountFail"] + " MountLastRc=" + [string]$sda["MountLastRc"] + " DevNameBusy=" + [string]$sda["DevNameBusy"] + " ReclaimSeen=" + [string]$sda["ReclaimSeen"] + " ReclaimOurs=" + [string]$sda["ReclaimOurs"] + " ExtSz=" + [string]$sda["ReclaimExtSzReal"] + " MvnEntryN=" + $mvn0 + "->" + [string]$sdb["MvnEntryN"])
  try { Post ("stress-" + $si) ($one | ConvertTo-Json -Depth 5) } catch { }
  Start-Sleep -Seconds 2
}
$R.pos.stress = $stress
Prog "p8:stress-done"
HB ("p8 v16 stress 完成 ok=" + $stressOk + "/12（任一次崩就是量化数据：第几次触发）")
try { Post "stress-summary" (@{ ok = $stressOk; n = 12; at = (Get-Date).ToString("HH:mm:ss"); items = $stress } | ConvertTo-Json -Depth 6) } catch { }
# ★第⑯轮：p8 之后 medium.vhd 仍挂在卷上（正对照**真的挂上了**），旧版在这里无声
#   丢弃摘除结果 ⇒ p9 拿到的是一份被占用的介质。现在留结果并在 p9 复用。
$neg3det = DetachVhd $MED $false
W ("p8 后摘除 medium how=" + $neg3det.how + " rc=" + $neg3det.rc + " out=" + (Clip $neg3det.out 200))
# ★ D32：写后取证的第二口径。判据要的是「写尝试之后介质字节零变化」这个**事实**；
#   介质刚在这里被摘除 ⇒ 若挂载期两次取哈希都失败（见 pos.err_sha_att），就在这里补取一次，
#   并如实标注取证时机（字段语义不变：仍是"写尝试之后"的同一份文件）。
if ($null -ne $R.neg4 -and $null -eq $R.neg4.medium_sha_after_writes) {
  $h_after = Hash $MED
  if ($null -ne $h_after) {
    $R.neg4.medium_sha_after_writes = $h_after
    $R.neg4.medium_sha_note = "摘除后立即取（挂载期 Get-FileHash 与共享流均不可用）"
    W ("p8 写后介质 sha（摘除后补取）=" + $h_after)
  } else { W ("p8 写后介质 sha 仍取不到：" + [string]$script:HashErr) }
}

# ---- 9. 负对照③：总账魔数被破坏 ⇒ 挂载必须失败（绝不是“挂上空目录”） ----
if (($script:PHASES -notcontains 'p9') -or ($script:PREATTACH -ge 1)) { HB "p9 SKIPPED（phases 未列 或 preattach>=1）" } else {
#    偏移由 .tools/mk_neg3.py 实测：1049600 = 分区 VBR 超块（不动）、
#    34603008 = 主管（分区内 LBA 65536）、68157440 = 副总账；两个都破坏。
$R.neg3.dev_prev = @(DevList)
# ★2026-11-19（维护者 裁决②-1，**取数点挪位**）：freshness 基线必须取在**清键之前**。
#   件 15 实测：清键之后 `Diag` 读到 **0 个键**（diag_before keys=0，而 diag 有 526 键）
#   ⇒ freshness 永远拿不到增量 ⇒ 反例③ 永远判「未测」。这是**取数点错**，不是产品缺陷。
#   ⚠️ 但不许因此放宽：没有增量照旧判「未测」；这里只把基线取对。
$R.neg3.diag_preclean = Diag $KD
$R.neg3.preclean_n = @($R.neg3.diag_preclean.Keys).Count
if ($R.neg3.preclean_n -le 0) { $R.neg3.preclean_empty = 1 }
HB ("p9 neg3 diag_preclean keys=" + $R.neg3.preclean_n + " MountCalls=" + [string]$R.neg3.diag_preclean["MountCalls"] + " MountTry=" + [string]$R.neg3.diag_preclean["MountTry"] + " StepTry=" + [string]$R.neg3.diag_preclean["StepTry"] + " MountFailN=" + [string]$R.neg3.diag_preclean["MountFailN"] + " CrVolEnter=" + [string]$R.neg3.diag_preclean["CrVolEnter"] + " PrecleanEmpty=" + [string]$R.neg3.preclean_empty)
if (Test-Path $KD) { Remove-Item $KD -Recurse -Force }   # 判据只属本轮：先清键再挂
# 清键之后的那份仍保留（改名 diag_afterclear），供对照"清键到底清掉了什么"；**判据不读它**。
$R.neg3.diag_afterclear = Diag $KD
$R.neg3.diag_before = $R.neg3.diag_preclean    # 兼容旧判据名：指向同一份（清键前）
HB ("p9 neg3 diag_before MountCalls=" + [string]$R.neg3.diag_before["MountCalls"] + " StepTry=" + [string]$R.neg3.diag_before["StepTry"] + " MountTry=" + [string]$R.neg3.diag_before["MountTry"] + " DevCreateSeq=" + [string]$R.neg3.diag_before["DevCreateSeq"])
HB "p9 neg3 start"
$neg3 = "$DIR\m-neg3.vhd"
# ★第⑰轮（B6 取证 + 去蓝屏）：反例③**改用自己的干净副本**。两条实测理由：
#   ① d20 现场：p8 之后对 $MED 调 DetachVhd，机制一失败后的「强制下线」一档让 5/5 个 worker
#      立刻蓝屏（0x0A、NULL 读、同一代码位置），而那一档只在"我们的 FSD 真的把卷挂上了"时才走到。
#      反例③根本不需要这份介质：它要的是「总账坏掉的介质」。
#   ② 旧的原地改法依赖 $MED 先被摘干净；摘不干净就靠 PatchInPlace 的 120 s 有界重试，常常如实失败。
#   现在：从服务端取一份**未被动过**的 medium.vhd 副本（逐字节 sha 校验），**只破坏两处总账**，
#   后续 attach/摘除只碰这份副本。取件失败才回退旧路径（回退路径 DetachVhd 一律 allowOffline=false）。
# ★2026-11-19（维护者 裁决④·1）：**不再改磁盘签名**。原来为了去蓝屏把签名改成 C1C2C3C4，
#   但那等于**换了一块盘**：我们的卷身份丢了，挂载管线可能根本不认它（r27 现场：
#   StepTry/StepOk/DevCreateSeq 全程不动、MountTry 却从 76 涨到 130），于是这条负对照
#   变成"喂了块别人的盘"，测不到总账解析。负对照要变的**只有总账**这一个变量。
$m3 = $MED
$R.neg3.medium_src = "medium(旧路径)"
$neg3det2 = $neg3det
try {
  $want = $R.fetch["medium.vhd"].expect
  $ok3 = $false
  $h3 = $null
  for ($i = 0; $i -lt 3 -and -not $ok3; $i++) {
    & curl.exe -s -m 900 -o $neg3 "$H/medium.vhd" | Out-Null
    $h3 = Hash $neg3
    if ($h3 -and ($h3 -eq $want)) { $ok3 = $true }
    W ("p9 取干净副本 i=" + $i + " sha=" + $h3 + " want=" + $want + " ok=" + $ok3)
  }
  if ($ok3 -and (TestWritable $neg3)) {
    $m3 = $neg3
    $R.neg3.medium_src = "fresh"
    $R.neg3.fresh_sha = (Hash $neg3)
  } else {
    W "p9 干净副本不可用 ⇒ 回退旧路径（对介质原地打补丁）"
  }
} catch { W ("p9 取干净副本异常 " + $_.Exception.Message) }
$R.neg3.medium = $m3
if ($m3 -eq $MED) {
  # 旧路径：先确认介质松手（**禁用强制下线**），并把结果如实记进报告
  if ($neg3det.locked) { $neg3det2 = DetachVhd $MED $false }
  $R.neg3.detach_before_patch = $neg3det2
  $R.neg3.writable_before_patch = (TestWritable $MED)
  $R.neg3.medium_sha_before_patch = Hash $MED
  HB ("p9 neg3 detach how=" + $neg3det2.how + " rc=" + $neg3det2.rc + " writable=" + $R.neg3.writable_before_patch)
} else {
  $R.neg3.writable_before_patch = (TestWritable $m3)
  $R.neg3.medium_sha_before_patch = (Hash $m3)
  HB ("p9 neg3 干净副本 sha=" + $R.neg3.medium_sha_before_patch + " writable=" + $R.neg3.writable_before_patch)
}
$badb = [byte[]](0xDE, 0xAD, 0xBE, 0xEF)
# ★v7（2026-11-19 维护者 裁决）：负对照必须**先被我们的 FS 认领**，再只坏总账。
#   r34 证据：neg3 阶段 IoReads 133→133、RdN 21856 不变、MountCalls 1→1 ⇒ 42 次广播**零 I/O**；
#   服务端 medium.vhd 的 [440] = f5880244 ≠ 5E6F7081，而 pos 是靠 PatchInPlace 440 打上
#   5E6F7081 才被认领的 ⇒ 这里**也打上我们的签名**（与 pos 同一身份），只坏两处总账。
#   风险（维护者 点名那条）：同一签名两块盘同时存在会歧义 ⇒ 打之前先确认 pos 介质已摘下
#   （DetachVhd allowOffline=false，绝不强拉），并把结果如实记进报告。
$sig = [byte[]](0x5E, 0x6F, 0x70, 0x81)
$sig_before = ReadAt $m3 440 4
if ($null -ne $sig_before) {
  $R.neg3.medium_sig_before = (([BitConverter]::ToString($sig_before)) -replace '-', '').ToLower()
} else { $R.neg3.medium_sig_before = '<读不到>' }
if ($m3 -ne $MED) {
  $posdet3 = DetachVhd $MED $false
  $R.neg3.pos_detach_before_sig = @{ rc = $posdet3.rc; how = $posdet3.how; to = [bool]$posdet3.to }
  HB ("p9 neg3 打签名前 detach pos 介质 how=" + $posdet3.how + " rc=" + $posdet3.rc)
}
$p3 = $true
if ($null -eq (PatchInPlace $m3 440 $sig)) { $p3 = $false }
$R.neg3.signature_patched = $true
$sig_after = ReadAt $m3 440 4
if ($null -ne $sig_after) {
  $R.neg3.medium_sig_after = (([BitConverter]::ToString($sig_after)) -replace '-', '').ToLower()
  $R.neg3.medium_sig_ok = ($R.neg3.medium_sig_after -eq '5e6f7081')
} else { $R.neg3.medium_sig_after = '<读不到>'; $R.neg3.medium_sig_ok = $false }
HB ("p9 neg3 signature before=" + [string]$R.neg3.medium_sig_before + " after=" + [string]$R.neg3.medium_sig_after + " ok=" + [string]$R.neg3.medium_sig_ok + " src=" + $R.neg3.medium_src)
foreach ($o in @(34603008, 68157440)) { if ($null -eq (PatchInPlace $m3 $o $badb)) { $p3 = $false } }
$R.neg3.patch_ok = $p3
$R.neg3.medium_sha = Hash $m3
$at = AttachVhd $m3
$R.neg3.attach = @{ rc = $at.rc; out = $at.out; how = $at.how; timed_out = [bool]$at.to }
HB ("p9 neg3 attach rc=" + $at.rc + " how=" + $at.how + " out=" + (Clip $at.out 200))
$failed = $false
# ★fast-vm：与 p8 同一套预算（默认 90 = 原来写死值）。
$R.neg3.poll_budget = $script:MOUNT_POLL
HB ("p9 v-fmv mountfail poll budget=" + $script:MOUNT_POLL + " 次 × 5 s = 最多 " + ($script:MOUNT_POLL * 5) + " s")
for ($i = 0; $i -lt $script:MOUNT_POLL; $i++) {
  if ((Diag $KD)["MountFail"] -eq 1) { $failed = $true; break }
  if ($i % 6 -eq 0) { HBN ("p9 poll i=" + $i + " diag=" + ((Diag $KD) | ConvertTo-Json -Compress)) }
  Start-Sleep -Seconds 5
}
$R.neg3.poll_used = $i
$R.neg3.diag = Diag $KD
$R.neg3.mount_failed = $failed
$R.neg3.dev_after = @(DevList)
DetachVhd $m3 $false | Out-Null
W ("负③ mount_failed=" + $failed + " diag=" + ($R.neg3.diag | ConvertTo-Json -Compress))
HB ("p9 neg3 failed=" + $failed + " diag=" + ($R.neg3.diag | ConvertTo-Json -Compress))
}

# ★v87：**结束前再读一次** IOCTL（与 p8、p8+30s 组成三点时间序列）。
$d3 = $null
MarkDrvStep "read3_begin"
try { $d3 = ReadDrvDiagOnce } catch { MarkDrvStep ("read3_exc:" + $_.Exception.Message); $d3 = @{ rc = -1; err = $_.Exception.Message } }
$R.pos.drvdiag_end = $d3
# ★v95（任务安排）：结束那一刻也存一份 raw（挂载可能发生在 p8/p10 之后，
#   [14]=LedgerSize 在 23s/37s 都还是 0 ⇒ 必须在结束时再看一次）。
$R.pos.drvdiag_raw_end = $d3["raw"]
$rawHexEnd = @()
foreach ($rx2 in @($d3["raw"])) { $rawHexEnd += ("0x" + ([uint32]$rx2).ToString("X8")) }
HB ("p8 v95 raw16@end: " + ($rawHexEnd -join ",") + " n=" + @($d3["raw"]).Count)
# ★v96（任务安排，A）：**结束时完整转储 StFSDiag 整键**（不过滤、不用开机那份）。
#   背景：MvnEntry/MountTry/LedgerParseRc/MVExit 的真实路径是 /neg2/...（负对照②）⇒ 那几个 -11/-20 不是我们卷的；
#   而 pos.mounted=False、diag_after_mount 空、diag_loaded 里没有任何 Mv*/Mount* ⇒
#   **我们自己的 FSD 有没有收到 MOUNT_VOLUME，之前完全没有读数。**
$R.pos.diag_final = @{}
$diagFinalErr = ""
try {
  $kf1 = Get-Item -Path "HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag" -ErrorAction Stop
  foreach ($nf1 in $kf1.GetValueNames()) {
    try { $R.pos.diag_final[$nf1] = $kf1.GetValue($nf1, $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames) } catch { }
  }
} catch { $diagFinalErr = $_.Exception.Message }
$dfN = @($R.pos.diag_final.Keys).Count
$dfMv = @($R.pos.diag_final.Keys | Where-Object { ($_ -like "Mv*") -or ($_ -like "Mount*") })
$R.pos.diag_final_n = $dfN
$R.pos.diag_final_hasMv = $(if ($dfMv.Count -gt 0) { 1 } else { 0 })
Prog "p8:diag-final"
HB ("p8 v96 diag_final: n=" + $dfN + " hasMv=" + $R.pos.diag_final_hasMv + " MvnEntry=" + [string]$R.pos.diag_final["MvnEntryN"] + " MountTry=" + [string]$R.pos.diag_final["MountTry"] + " mounted=" + [string]$R.pos.diag_final["Mounted"] + " err=" + $diagFinalErr)
if ($dfMv.Count -gt 0) {
  foreach ($mk in $dfMv) { HB ("p8 v96 diag_final[Mv] " + $mk + "=" + [string]$R.pos.diag_final[$mk]) }
} else {
  HB "p8 v96 *** diag_final 里没有任何 Mv*/Mount* ⇒ 我们的 FSD 在结束时也没有卷到达记录 ***"
}
# ★v96（任务安排，B）：卷 GUID 对表 —— 我们的盘 MBR 签名 0x3bfe24d4、分区偏移 0x100000(LBA 2048)
#   ⇒ 期望 MBR 卷 GUID 形如 {3bfe24d4-0000-0000-0000-100000000000}
$R.pos.vol_guid_ours = @()
$R.pos.vol_guid_table = @()
foreach ($ev1 in @($R.pos.enum_storage_volume)) {
  $s1 = [string]$ev1
  $g1 = ""
  $mm = [regex]::Match($s1, "\{[0-9a-fA-F-]{36}\}")
  if ($mm.Success) { $g1 = $mm.Value }
  $R.pos.vol_guid_table += ($s1 + " || guid=" + $g1)
  if ($s1 -like "3bfe24d4*") { $R.pos.vol_guid_ours += $s1 }
}
HB ("p8 v96 vol_guid_ours n=" + @($R.pos.vol_guid_ours).Count + " / enum=" + @($R.pos.enum_storage_volume).Count)
foreach ($vg in @($R.pos.vol_guid_ours)) { HB ("p8 v96 *** 命中我们的 MBR 签名 3bfe24d4: " + $vg + " ***") }
try { $R.pos.drv_steps += "read3_done" } catch { }
HB ("p8 v87 drvdiag@end: rc=" + $d3["rc"] + " PreN=" + [string]$d3["DiagPreN"] + " PostN=" + [string]$d3["DiagPostN"] + " ErrN=" + [string]$d3["DiagErrN"] + " LastRc=" + [string]$d3["DiagLastRc"] + " SlotN=" + [string]$d3["TrcSlotN"] + " DropN=" + [string]$d3["TrcDropN"] + " Stage=" + [string]$d3["ClaimStageMem"] + " RingN=" + [string]$d3["ClaimRingN"] + " RunN=" + [string]$d3["ClaimRunN"] + " UptimeMs=" + [string]$d3["UptimeMs"])
# ---- 10. 上报：本地 JSON + HTTP POST（失败重试；没上报成功就不写 last_job） ----
# 2026-11-15：**成功路径也要取证**。原来这一段直接 POST，不经过 PostReport ⇒
# 之前把取证写进 PostReport 是放错了地方（报告里连 post_at 都没有，就是这个原因）。
# 这里把两个 trace 键读进报告；直接调 reg.exe，rc 与输出都留，失败也看得见。
$R.agent.traceRc = @{}
foreach ($tk in @("StFSDiagTraceMain", "StFSDiagTraceMainBad")) {
  $tp = "HKLM\SYSTEM\CurrentControlSet\Control\" + $tk
  $tout = (& reg.exe query $tp /s 2>&1 | Out-String)
  $trc = $LASTEXITCODE
  if ($null -eq $tout) { $tout = "" }
  if ($tout.Length -gt 4000) { $tout = $tout.Substring(0, 4000) }
  $R.agent.traceRc[$tk] = @{ rc = $trc; out = $tout }
}
# 2026-11-15：主驱动的 diag 镜像键（StFSDiagMain）—— 主键 rc=1 读不到时靠它。
# 和 traceRc 一样：直接调 reg.exe，rc 与输出都留，失败也看得见。
$R.agent.diagMainRc = @{}
foreach ($dk in @("StFSDiagMain")) {
  $dp2 = "HKLM\SYSTEM\CurrentControlSet\Control\" + $dk
  $dout = (& reg.exe query $dp2 /s 2>&1 | Out-String)
  $drc = $LASTEXITCODE
  if ($null -eq $dout) { $dout = "" }
  if ($dout.Length -gt 6000) { $dout = $dout.Substring(0, 6000) }
  $R.agent.diagMainRc[$dk] = @{ rc = $drc; out = $dout }
}
# ★v8（设计要求③+收尾）：整轮结束前抓 verifier 完整报告 → reset → 再 query 确认（前后都留档）。
#   注意：这一步在 report 落盘**之前**，所以 verifier 的读数会一起进 report.json。
$vqf = VerQuery
$vfseen = (VerFlagsOf ([string]$vqf.out))
$R.agent.verifier_final = @{ rc = $vqf.rc; out = (Clip $vqf.out 6000); hit = (VerViolationHit $vqf.out); flags_seen = $vfseen; at = (Get-Date).ToString("HH:mm:ss") }
try { Post "verifier-final" ([string]$vqf.out) } catch { }
HB ("p10 verifier final rc=" + $vqf.rc + " hit=" + $R.agent.verifier_final.hit + " flags=" + (Clip $vfseen 12) + " bytes=" + ([string]$vqf.out).Length)
$vrf = VerReset
$R.agent.verifier_reset_final = @{ rc = $vrf.rc; out = (Clip $vrf.out 2000) }
try { Post "verifier-final-reset" ([string]$vrf.out) } catch { }
$vqa2 = VerQuery
$R.agent.verifier_final_after_reset = @{ rc = $vqa2.rc; out = (Clip $vqa2.out 3000) }
try { Post "verifier-final-after-reset" ([string]$vqa2.out) } catch { }
HB ("p10 verifier reset rc=" + $vrf.rc + "；reset 后 hit=" + (VerViolationHit $vqa2.out))
$R.agent.done = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss")
$R.agent.elapsed_s = [int](((Get-Date) - $script:T0).TotalSeconds)
($R | ConvertTo-Json -Depth 10) | Out-File -FilePath $REPORT -Encoding utf8
HB "p10 report built"
Uplog
$sent = $false
for ($i = 0; $i -lt 40; $i++) {
  & curl.exe -s -m 30 -X POST --data-binary "@$REPORT" ($script:BASEH + ":" + $script:PORT + "/report/drv-e2e") | Out-Null
  if ($LASTEXITCODE -eq 0) { $sent = $true; break }
  Start-Sleep -Seconds 15
}
if ($sent) { $jid | Out-File -FilePath "$DIR\last_job.txt" -Encoding ascii; W ("报告已上报 " + $jid) } else { W "上报失败 ⇒ 不写 last_job（下次重试）" }
Remove-Item $lock -Force