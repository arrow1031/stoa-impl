# verify/driver_write_e2e_agent.ps1 —— ★B6 驱动**写路径（RW）**端到端：访客机侧两阶段代理
#
# 谁运行我：guest 内的计划任务（onstart / 每 3 分）经 boot_e2e.cmd 取回本脚本后用 Windows
#           PowerShell 执行（无人值守、SYSTEM 权限）。宿主侧见 verify/driver_write_e2e.py。
# 输入：  http://10.0.2.2:18082/drv-e2e/job.txt（清单：stfs.sys / medium.vhd / 本 agent）
# 输出：  POST /report/drv-write-e2e（合成报告，含 RO 阶段观测 + RW 阶段观测；宿主 judge_write）
#         POST /report/rw-medium（访客交回的 medium.tgz，宿主 verify_host_medium 重新挂载核对）
#         心跳 POST /report/hb（逐阶段，宿主 hits.txt 可见每一步时间戳）
#
# 两阶段设计（judge 纪律 = 宿主侧判定，本脚本只如实记录观测）：
#   阶段 RO：驱动**不带 RwMount** 装载 ⇒ 三个写意图探针必须全被拒（0x80070013）
#            且介质 sha 零变化；随后写 Parameters\RwMount=1 ⇒ 重启。
#   阶段 RW：驱动**带 RwMount** 装载 ⇒ 走通 C3-C8 生命周期（创建/写/读回/改名/属性/截断/删除）
#            + 8192 B 见证文件；交回介质由宿主重新挂载核对落盘（H1/H2/H3）。
#   为什么必须重启：RwMount 只在 DriverEntry 读一次（stfs_win.c:1448-1495, 4270-4272），
#   且 DriverUnload=NULL（装载后不可换模式）⇒ 同机取「无 opt-in 被拒」与「opt-in 真落盘」
#   两条证据必须换模式重启。RO 版 e2e 的"重启接力"（boot_e2e.cmd + 计划任务）原样复用。
$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)
# 宿主机端口由启动命令用环境变量带进来（同机多台 VM 并行时每台用不同端口）。
$script:AGENT_PORT = 18082
if ($env:STFS_AGENT_PORT -and ($env:STFS_AGENT_PORT -match '^[0-9]+$')) { $script:AGENT_PORT = [int]$env:STFS_AGENT_PORT }
$script:HOST_URL = 'http://10.0.2.2:' + [string]$script:AGENT_PORT
$H = $script:HOST_URL + '/drv-e2e'
# boot probe: report as early as possible (before anything can fail)
try { & curl.exe -s -m 8 -X POST --data-binary ("boot pid=" + $PID) ($H + '/hb-boot-' + $PID) | Out-Null } catch { }
  # ★2026-11-08：运行期开关走宿主 serve 目录里的 flags.txt（不是注入命令里的环境变量，
  #   注入串越短越不容易丢键）。缺文件 = 全部按默认（dev-fast 关闭），绝不因读不到而放行。
  $script:SKIP_UI = $false
  $script:PARTTYPE_HONOR_ENABLED = $false
  $script:CHILDVOL_ENABLED = $false   # ★R1：原生卷设备（默认关）
  $script:MGRPROBE_ENABLED = $false   # ★Q7 复测：MountMgr 三条非 PnP 通道（默认关）
  $script:REPORTED_DEV = $false       # ★S1：驱动自报 root 设备（默认关；只在 S1 轮置 1）
  $script:RAW_OOB_SELFTEST = $false   # ★③负对照：挂载后自打一次越界 LBA（默认关）
  $script:GUARD_SELFTEST = $false   # ★②①负对照：只测选盘判据（不碰真实盘）
  $script:DEPLOY_ONLY = $false
  $script:BASE_MARK_PHASE = ''          # write=写可验证落盘标记 / verify=重启后复读
  $script:BASE_MARK_ID = ''
  $script:DEPLOY_SKIP_CYCLE = $false
  $script:DEPLOY_PROBE_ONLY = $false
  $script:HBFAIL = 0                # HB POST 失败/超时计数（静默阻塞要能自证）   # 只读探针：不部署，只报 dev_state/problem/build  # A/B：跳过 PnP disable/enable（仍记录 dev_state）            # 期望的 build_id           # ★重建基座时只做“部署驱动 + 报 build”，不进入 RO/RW 阶段
  $script:A4_BYTES = -1             # ★宿主给的 A4 空盘期望字节（flags: a4_bytes=）；-1 = 未给     # ★②①负对照：只测选盘判据（不碰真实盘）
  $script:PROVIDER_MODE = 'keep'      # ★S1：provider 处置 keep|demand（默认 keep 保持现状）
  try {
    $flagTxt = [string](& curl.exe -s -m 10 ($H + '/flags.txt'))
    if ($flagTxt -match 'skip_ui=1') { $script:SKIP_UI = $true }
    $script:PARTTYPE_HONOR_ENABLED = ($flagTxt -match 'parttype_honor=1')
    $script:CHILDVOL_ENABLED = ($flagTxt -match 'childvol=1')
    $script:MGRPROBE_ENABLED = ($flagTxt -match 'mgrprobe=1')
    $script:REPORTED_DEV = ($flagTxt -match 'reported_dev=1')
    $script:RAW_OOB_SELFTEST = ($flagTxt -match 'raw_oob_selftest=1')
    $script:GUARD_SELFTEST = ($flagTxt -match 'guard_selftest=1')
    if ($flagTxt -match 'provider=demand') { $script:PROVIDER_MODE = 'demand' }
    if ($flagTxt -match 'a4_bytes=([0-9]+)') { $script:A4_BYTES = [int64]$Matches[1] }
    if ($flagTxt -match 'deploy_only=1') { $script:DEPLOY_ONLY = $true }
    if ($flagTxt -match 'base_mark_phase=([a-z]+)') { $script:BASE_MARK_PHASE = $Matches[1] }
    if ($flagTxt -match 'base_mark_id=([0-9]+)') { $script:BASE_MARK_ID = $Matches[1] }
    if ($flagTxt -match 'deploy_skip_cycle=1') { $script:DEPLOY_SKIP_CYCLE = $true }
    if ($flagTxt -match 'probe_only=1') { $script:DEPLOY_PROBE_ONLY = $true }
  } catch { }
$DIR = 'C:\stfs'
$LOG = "$DIR\drv-write-e2e.log"
$REPORT = "$DIR\drv-write-e2e.json"
$ROJSON = "$DIR\ro_result.json"
$SELF = "$DIR\agent_run.ps1"

# ★UAC 阻塞兜底：未提权 ⇒ 立即上报 NOT_ELEVATED 并退出（把“静默等 6 分钟”变成“30 秒明确报错”）。
#   背景：宿主注入的 k.cmd 走非提权 PowerShell；agent 里 Register-ScheduledTask -Principal SYSTEM
#   需要提权 ⇒ 弹 UAC，无人点击 ⇒ 心跳停 6 分钟。
$script:ELEVATED = $false
try {
  $wi = [Security.Principal.WindowsIdentity]::GetCurrent()
  $wp = New-Object Security.Principal.WindowsPrincipal($wi)
  $script:ELEVATED = $wp.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
} catch { $script:ELEVATED = $false }
if (-not $script:ELEVATED) {
  $msg = 'NOT_ELEVATED pid=' + $PID + ' user=' + $env:USERNAME
  try { & curl.exe -s -m 8 -X POST --data-binary $msg ($H + '/hb-not-elevated') | Out-Null } catch { }
  try { Set-Content -Path (Join-Path $DIR 'status.txt') -Value ('status=NOT_ELEVATED ' + $msg) -Encoding UTF8 } catch { }
  Write-Output ('NOT_ELEVATED: ' + $msg + '（代理未提权，UAC 会阻塞计划任务注册）')
  exit 1
}
$KD  = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
# ★R1：把我们自己的服务键 Parameters 路径**只定义一次**。上一版是内联字面量，
#   结果反斜杠被生成工具吃掉，写进注册表的是一个不存在的路径（New-Item 抛错被 catch 吞掉），
# 于是驱动读到的 ChildVol 永远是 0 —— 现场表现为"开了没效果"。路径只放这里，别再内联。
$KD_SVC_PARAMS = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfs\Parameters'
# ---- 访问掩码（★agent-2）：PowerShell 里 0xC0000000 / 0x80000000 是 **Int32 字面量**：
#   0xC0000000 被解析成 -1073741824，[uint32] 转换在 P/Invoke 之前就抛异常 —— 表现成
#   "create_generic_write 异常 0xC0000000"，其实**根本没进驱动**，RO 负对照等于没测。
#   这里用十进制显式构造 [uint32]，只替换 PowerShell 侧的调用实参；C# 源码里的 uint 字面量不动。
$GENERIC_READ_U32  = [uint32]2147483648   # 0x80000000
$GENERIC_WRITE_U32 = [uint32]1073741824   # 0x40000000
$RW_ACCESS_U32     = [uint32]3221225472   # 0xC0000000 = GENERIC_READ -bor GENERIC_WRITE
$DRV = $env:SystemRoot + '\System32\drivers'
$SIGBAK = "$DIR\orig_sig.bin"   # ★B6-37：介质原始磁盘签名（4 B）的备份 —— 便于取件前还原
New-Item -ItemType Directory -Force -Path $DIR | Out-Null
$script:tag = 'w'
$script:trail = @()
$script:claimed = $false
$script:agentLockHandle = $null
# ★R1（2026-11-08）：卷设备开关**尽早**写，不依赖 p4 的执行顺序（驱动每次挂载重读该值）。
#   现场教训：run-71 的 --child-vol 已经进了 flags.txt，但驱动侧 ProvDynStep=3 说明它读到的是 0 ——
#   "没开"与"开了没效果"在报告里长得一样，所以这里既写注册表也落一个独立探针文件。
if ($script:CHILDVOL_ENABLED) {
  try {
    $ckEarly = $KD_SVC_PARAMS
    New-Item -Path $ckEarly -Force -ErrorAction Stop | Out-Null
    Set-ItemProperty -Path $ckEarly -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
    # ★2026-11-08：同开关下让 provider 在 AddDevice（延迟工作项）里造一个测试 child ——
    #   用来单独回答「child PDO → 卷 FDO → MountMgr 能否给出卷 GUID（层①）」，
    #   不依赖 FSD 投递、不依赖挂载成功。证据键：ProvTestSeen/ProvTestKeyRc/ProvTestValRc/
    #   ProvTestFlag/ProvTestChildRc/ProvChildAdd/ProvChildFdo/ProvChildIfRc/ProvNameQ/ProvLinkAdd。
    try { Set-ItemProperty -Path $ckEarly -Name 'ChildVolTest' -Value 1 -Type DWord -ErrorAction Stop } catch { }
    # ★Q7 复测开关：MgrProbe=1 才走 MountMgr 的 arrival / NEXT_DRIVE_LETTER+CREATE_POINT 三通道。
    try { if ($script:MGRPROBE_ENABLED) { Set-ItemProperty -Path $ckEarly -Name 'MgrProbe' -Value 1 -Type DWord -ErrorAction Stop } } catch { }
    # ★provider 的 AddDevice 钩子读的是 **stfsvol** 服务键（不是 stfs）：必须单独建并写。
    try {
      $pk = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfsvol\Parameters'
      New-Item -Path $pk -Force -ErrorAction Stop | Out-Null
      Set-ItemProperty -Path $pk -Name 'ChildVolTest' -Value 1 -Type DWord -ErrorAction Stop
    } catch { }
    $probe = (Get-ItemProperty -Path $ckEarly -Name 'ChildVol' -ErrorAction Stop).ChildVol
    ('early ChildVol=' + [string]$probe) | Out-File -FilePath (Join-Path $DIR 'childvol-probe.txt') -Encoding utf8
  } catch {
    ('early ChildVol write FAILED: ' + $_.Exception.Message) | Out-File -FilePath (Join-Path $DIR 'childvol-probe.txt') -Encoding utf8
  }
}

# ★S1（volid2 的根因假设）：pristine-devnode 快照里 provider（stfsvol，devnode
#   ROOT\SYSTEM\0001）是 **present 且开机自启**；两次 S1 冻结都发生在**装新驱动之前**，
#   窗口正好是旧 provider 在活动（claim/mount 阶段卡死客机）。
#   provider 本就该是**按需**载入的组件（只有 format.com 需要它），常驻自启既无必要，
#   又在存储栈上制造风险 ⇒ 改成 demand start **本身就是正确的产品配置**，不是绕过。
#   只在 provider_mode=demand 时做（S1 不需要 provider；A4 需要，默认 keep 不动）。
#   证据三件套缺一即红：provider_disabled / provider_disable_rc / provider_state_after。
$script:PROVIDER_DISABLED = 0
$script:PROVIDER_DISABLE_RC = 0
$script:PROVIDER_STATE_AFTER = 'kept'
$script:PROVIDER_DETAIL = @()
if ($script:PROVIDER_MODE -eq 'demand') {
  $script:PROVIDER_DISABLE_RC = 0
  try {
    $o1 = (& sc.exe config stfsvol start= demand 2>&1 | Out-String)
    $script:PROVIDER_DETAIL += ('config rc=' + $LASTEXITCODE + ' ' + $o1.Trim())
    if ($LASTEXITCODE -ne 0) { $script:PROVIDER_DISABLE_RC = $LASTEXITCODE }
  } catch { $script:PROVIDER_DETAIL += ('config err=' + $_.Exception.Message); $script:PROVIDER_DISABLE_RC = -1 }
  try {
    $o2 = (& sc.exe stop stfsvol 2>&1 | Out-String)
    $script:PROVIDER_DETAIL += ('stop rc=' + $LASTEXITCODE + ' ' + $o2.Trim())
  } catch { $script:PROVIDER_DETAIL += ('stop err=' + $_.Exception.Message) }
  try {
    $devs = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
      ($_.InstanceId -like 'ROOT\SYSTEM\*') -and (($_.Service -eq 'stfsvol') -or ($_.FriendlyName -match 'StFS'))
    })
    foreach ($dv in $devs) {
      $o3 = (& pnputil /disable-device "$($dv.InstanceId)" 2>&1 | Out-String)
      $script:PROVIDER_DETAIL += ('disable ' + $dv.InstanceId + ' rc=' + $LASTEXITCODE + ' ' + $o3.Trim())
      if ($LASTEXITCODE -ne 0) { $script:PROVIDER_DISABLE_RC = $LASTEXITCODE }
    }
    $script:PROVIDER_DISABLED = 1
  } catch { $script:PROVIDER_DETAIL += ('disable err=' + $_.Exception.Message); $script:PROVIDER_DISABLE_RC = -1 }
  try {
    $st = 'absent'
    try { $st = [string](Get-Service stfsvol -ErrorAction Stop).Status } catch { $st = 'absent' }
    $dstate = ''
    try {
      $dv2 = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
        ($_.InstanceId -like 'ROOT\SYSTEM\*') -and (($_.Service -eq 'stfsvol') -or ($_.FriendlyName -match 'StFS')) })
      $dstate = (@($dv2 | ForEach-Object { [string]$_.Status }) -join ',')
    } catch { }
    $script:PROVIDER_STATE_AFTER = ('svc=' + $st + ';dev=' + $dstate)
  } catch { $script:PROVIDER_STATE_AFTER = 'readback-failed' }
}

# ★S1（volid2 b58aefc）：驱动**只在 DriverEntry 读一次** Parameters\ReportedDev ⇒
#   必须在**启动驱动之前**写进去，写在挂载时是没用的。默认保持 0（不写即 0）；
#   只有 S1 轮由起轮参数把 reported_dev=1 传进来。
#   证据：reported_dev_set / reported_dev_rc —— "没开"与"开了没效果"必须能分开。
$script:REPORTED_DEV_SET = 0
$script:REPORTED_DEV_RC = -1
$script:PARAMS_REWRITE_N = 0   # ★S1：挂盘前补写参数次数；>1 说明服务键被重建清空过
try {
  $rdk = $KD_SVC_PARAMS
  $rdv = $(if ($script:REPORTED_DEV) { 1 } else { 0 })
  New-Item -Path $rdk -Force -ErrorAction Stop | Out-Null
  Set-ItemProperty -Path $rdk -Name 'ReportedDev' -Value $rdv -Type DWord -ErrorAction Stop
  $script:REPORTED_DEV_SET = [int](Get-ItemProperty -Path $rdk -Name 'ReportedDev' -ErrorAction Stop).ReportedDev
  $script:REPORTED_DEV_RC = 0
      # ★全局开关（不依赖服务名）：驱动在服务 Parameters 读到 0 时会回退读 HKLM\SOFTWARE\StFS\ReportedDev。
      try {
        if (-not (Test-Path 'HKLM:\SOFTWARE\StFS')) { New-Item -Path 'HKLM:\SOFTWARE\StFS' -Force | Out-Null }
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\StFS' -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop
      } catch { }
      # ★S1：驱动 role 不同（stfs / stfsvol），另一个服务键存在时也补写一次（只写已存在的键）。
      try {
        $P2 = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfsvol\Parameters'
        if (Test-Path $P2) { Set-ItemProperty -Path $P2 -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop }
      } catch { }
} catch { $script:REPORTED_DEV_RC = -1 }

# Pure coordination helpers, AST-loaded by selftest_driver_bootstrap.ps1.
function Get-AgentIdentity {
  $p = Get-Process -Id $PID -ErrorAction Stop
  return @{ pid = $PID; started_ticks = $p.StartTime.ToUniversalTime().Ticks.ToString() }
}
function Test-AgentIdentity($Identity) {
  try {
    if ($null -eq $Identity -or [int]$Identity.pid -le 0) { return $false }
    $p = Get-Process -Id ([int]$Identity.pid) -ErrorAction Stop
    return ($p.StartTime.ToUniversalTime().Ticks.ToString() -eq [string]$Identity.started_ticks)
  } catch { return $false }
}
function Enter-AgentLock([string]$Path) {
  if ($null -ne $script:agentLockHandle) { return $false }
  $stream = $null
  try {
    # The OS excludes writers and releases the handle on process death.
    $stream = [IO.File]::Open($Path, [IO.FileMode]::OpenOrCreate, [IO.FileAccess]::ReadWrite, [IO.FileShare]::Read)
    $id = Get-AgentIdentity
    $bytes = [Text.Encoding]::ASCII.GetBytes(([string]$id.pid + ' ' + $id.started_ticks))
    $stream.SetLength(0)
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
    $script:agentLockHandle = $stream
    $script:claimed = $true
    return $true
  } catch {
    if ($null -ne $stream) { $stream.Dispose() }
    return $false
  }
}
function Release-AgentLock {
  if ($null -ne $script:agentLockHandle) {
    $script:agentLockHandle.Dispose()
    $script:agentLockHandle = $null
  }
  $script:claimed = $false
  # Never unlink after close: another process may already own the file.
}
function Write-AgentHandoff([string]$Directory, [string]$Role, [string]$Nonce) {
  if ($Nonce -notmatch '^[a-f0-9]{32}$' -or $Role -notin @('firehost','worker')) { return }
  $record = Get-AgentIdentity
  $record.role = $Role
  $record.nonce = $Nonce
  $path = Join-Path $Directory ('handoff-' + $Nonce + '.json')
  $tmp = $path + '.' + $PID + '.tmp'
  [IO.File]::WriteAllText($tmp, ($record | ConvertTo-Json -Compress), (New-Object Text.UTF8Encoding($false)))
  Move-Item -LiteralPath $tmp -Destination $path -Force -ErrorAction Stop
}
function Test-AgentHandoff([string]$Directory, [string]$Role, [string]$Nonce, [int]$ExpectedPid = 0) {
  if ($Nonce -notmatch '^[a-f0-9]{32}$') { return $false }
  try {
    $path = Join-Path $Directory ('handoff-' + $Nonce + '.json')
    $record = Get-Content -LiteralPath $path -Raw -ErrorAction Stop | ConvertFrom-Json -ErrorAction Stop
    if ($record.nonce -ne $Nonce -or $record.role -ne $Role) { return $false }
    if ($ExpectedPid -gt 0 -and [int]$record.pid -ne $ExpectedPid) { return $false }
    return (Test-AgentIdentity $record)
  } catch { return $false }
}

# ---- 验收用（A1/A2/A3/A5）：只走真实系统入口 ----
#   ★禁止 DefineDosDevice / 设备路径别名冒充盘符：卷必须由 MountMgr 认领（Add-PartitionAccessPath），
#     且以 Get-Partition 的 AccessPaths 里真的出现 "S:\" 为准。
function Get-AcceptVolume([string]$imgPath) {
  # 只按本次介质定位：Get-DiskImage -ImagePath → .Number → Get-Partition -DiskNumber。
  # 严禁按标签/名字搜任意磁盘或任意卷（会误认 guest 系统卷）。
  # 根因1：自定义 MBR 类型不会被 MountMgr 自动认领 ⇒ AccessPaths 里可能没有 Volume GUID。
  #   GUID 缺失不再直接判死：只要分区在，就走真实系统入口挂盘符，由
  #   "Get-Partition 回读 AccessPaths 实测含 <letter>:\ 且盘符可打开" 裁决。
  #   禁止 DefineDosDevice / 设备路径别名。
  $o = @{ ok = $false; device_path = $imgPath; disk_number = -1; partition_count = 0;
          guids = @(); guid = ''; parts = @(); err = ''; has_partition = $false }
  try {
    $di = Get-DiskImage -ImagePath $imgPath -ErrorAction Stop
    if ($null -ne $di) { try { $o.disk_number = [int]$di.Number } catch { } }
  } catch { $o.err = 'Get-DiskImage: ' + $_.Exception.Message }
  if ($o.disk_number -lt 0) { if (-not $o.err) { $o.err = 'disk-number-unresolved' }; return $o }
  try { $o.parts = @(Get-Partition -DiskNumber $o.disk_number -ErrorAction Stop) }
  catch { $o.err = 'Get-Partition: ' + $_.Exception.Message }
  $o.partition_count = @($o.parts).Count
  $o.has_partition = ($o.partition_count -ge 1)
  $g = @()
  foreach ($p in @($o.parts)) {
    foreach ($ap in @($p.AccessPaths)) { if ([string]$ap -like '\\?\Volume*') { $g += [string]$ap } }
  }
  $o.guids = @($g)
  if (@($g).Count -ge 1) { $o.guid = [string]$g[0] }
  if (-not $o.has_partition) {
    if (-not $o.err) { $o.err = 'no-partition (superfloppy or not mounted)' }
    return $o
  }
  $o.ok = $true
  return $o
}
function Get-AcceptVolumeBounded([string]$imgPath, [int]$ms = 30000) {
  # Storage cmdlets can block below a mounted third-party FSD.  Run the exact
  # discovery in a child PowerShell so RunCap can enforce a hard deadline.
  $lit = ([string]$imgPath).Replace("'", "''")
  $cmd = "`$ErrorActionPreference='Stop'; `$di=Get-DiskImage -ImagePath '$lit' -ErrorAction Stop; `$ps=@(Get-Partition -DiskNumber ([int]`$di.Number) -ErrorAction Stop); [pscustomobject]@{disk_number=[int]`$di.Number; parts=@(`$ps | ForEach-Object { [pscustomobject]@{PartitionNumber=[int]`$_.PartitionNumber; DiskNumber=[int]`$_.DiskNumber; AccessPaths=@(`$_.AccessPaths); DriveLetter=[string]`$_.DriveLetter; Size=[int64]`$_.Size; Type=[string]`$_.Type} })} | ConvertTo-Json -Depth 6 -Compress"
  $r = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$cmd) $ms
  $o = @{ ok = $false; disk_number = -1; partition_count = 0; guids = @(); guid = ''; parts = @(); err = ''; timed_out = [bool]$r.to; rc = [int]$r.rc; elapsed_ms = [int]$r.elapsed_ms }
  if ([bool]$r.to) { $o.err = 'bounded storage discovery timeout'; return $o }
  if ([int]$r.rc -ne 0) { $o.err = 'bounded storage discovery rc=' + [string]$r.rc + ': ' + [string]$r.out; return $o }
  try {
    $j = ([string]$r.out).Trim() | ConvertFrom-Json -ErrorAction Stop
    $o.disk_number = [int]$j.disk_number
    $o.parts = @($j.parts)
    $o.partition_count = @($o.parts).Count
    foreach ($p in @($o.parts)) {
      foreach ($ap in @($p.AccessPaths)) {
        if ([string]$ap -like '\\?\Volume*') { $o.guids += [string]$ap }
      }
    }
    $o.guids = @($o.guids)
    if (@($o.guids).Count -gt 0) { $o.guid = [string]$o.guids[0] }
    $o.has_partition = ($o.partition_count -ge 1)
    if (-not $o.has_partition) { $o.err = 'no-partition (bounded discovery)' ; return $o }
    $o.ok = $true
  } catch { $o.err = 'bounded storage JSON: ' + $_.Exception.Message + ' out=' + [string]$r.out }
  return $o
}
function Set-AcceptMountPoint($vi, [string]$letter) {
  # 真实系统入口挂盘符（round-4 修正：该 cmdlet 没有 -DriveLetter 参数）：
  #   ① $p | Add-PartitionAccessPath -AccessPath 'S:\'
  #   ② $p | Set-Partition -NewDriveLetter S
  #   ③ diskpart /s <script>（真执行，记录 rc/stdout/stderr）
  #   判定：Get-Partition 回读 AccessPaths 实测含该盘符 且 盘符可打开。
  #   另落三张表原文（Get-Disk / Get-Partition / Get-Volume），用于区分"没卷"与"没读到"。
  $o = @{ mp = ($letter + ':\'); set_rc = -1; set_err = ''; accesspaths = @();
          mp_in_accesspaths = $false; by_letter_ok = $false; dir_ok = $false;
          entries = @(); err = ''; attempts = @(); mounted_via = ''; guid = '';
          getdisk = ''; getpart = ''; getvol = '' }
  if (-not $vi.ok) { $o.err = 'volume-not-resolved: ' + [string]$vi.err; return $o }
  $o.guid = [string]$vi.guid
  $pn = 0
  $pObj = $null
  foreach ($p in @($vi.parts)) { $pn = [int]$p.PartitionNumber; $pObj = $p; break }
  # 清理其它分区残留的同一盘符；仍走 MountMgr cmdlet。
  try {
    foreach ($op in @(Get-Partition -ErrorAction Stop)) {
      $opn = [int]$op.PartitionNumber; $od = [int]$op.DiskNumber
      # Remove stale S: even from the target partition; the fresh add below
      # forces MountMgr to publish a current path after provider startup.
      if (@($op.AccessPaths | Where-Object { [string]$_ -eq $o.mp }).Count -gt 0) {
        try {
          $op | Remove-PartitionAccessPath -AccessPath $o.mp -ErrorAction Stop
          $o.attempts += @{ how = 'Remove-PartitionAccessPath stale'; rc = 0; out = '' }
        } catch {
          $o.attempts += @{ how = 'Remove-PartitionAccessPath stale'; rc = 1; out = [string]$_.Exception.Message }
        }
      }
    }
  } catch { $o.attempts += @{ how = 'Remove-PartitionAccessPath stale-enumeration'; rc = 1; out = [string]$_.Exception.Message } }
  try {
    foreach ($p2 in @(Get-Partition -DiskNumber ([int]$vi.disk_number) -ErrorAction Stop)) {
      if ([int]$p2.PartitionNumber -eq $pn) { $pObj = $p2; break }
    }
  } catch { }
  $targetAlreadyMounted = $false
  if ($null -ne $pObj) { $targetAlreadyMounted = (@($pObj.AccessPaths | Where-Object { [string]$_ -eq $o.mp }).Count -gt 0) }
  if ($targetAlreadyMounted) {
    $o.set_rc = 0
    $o.mounted_via = 'existing-accesspath'
    $o.attempts += @{ how = 'existing-accesspath'; rc = 0; out = 'target partition already exposes S:\\ via MountMgr' }
  }
  # ① 对象上挂 AccessPath
  if ($null -ne $pObj) {
    try {
      $pObj | Add-PartitionAccessPath -AccessPath $o.mp -ErrorAction Stop
      $o.set_rc = 0
      $o.mounted_via = 'Add-PartitionAccessPath -AccessPath'
      $o.attempts += @{ how = 'Add-PartitionAccessPath -AccessPath'; rc = 0; out = '' }
    } catch {
      $o.set_err = $_.Exception.Message
      $o.attempts += @{ how = 'Add-PartitionAccessPath -AccessPath'; rc = 1; out = [string]$_.Exception.Message }
    }
    # ② 对象上直接给盘符
    if ($o.set_rc -ne 0) {
      try {
        $pObj | Set-Partition -NewDriveLetter $letter -ErrorAction Stop
        $o.set_rc = 0
        $o.mounted_via = 'Set-Partition -NewDriveLetter'
        $o.attempts += @{ how = 'Set-Partition -NewDriveLetter'; rc = 0; out = '' }
      } catch {
        $o.attempts += @{ how = 'Set-Partition -NewDriveLetter'; rc = 1; out = [string]$_.Exception.Message }
      }
    }
  }
  # ③ diskpart 兜底：真执行 + 真捕获（不再留"看起来存在"的分支）
  if ($o.set_rc -ne 0) {
    $nl = [string][char]13 + [string][char]10
    $sc = 'select disk ' + [int]$vi.disk_number + $nl + 'select partition ' + $pn + $nl + 'assign letter=' + $letter
    $scPath = "$DIR\assign.txt"
    $scWritten = $false
    try { [IO.File]::WriteAllText($scPath, $sc); $scWritten = $true } catch { }
    $dpOut = ''; $dpErr = ''; $dpRc = -1
    if ($scWritten) {
      $dp = RunCap 'diskpart.exe' @('/s', $scPath) 90000
      $dpRc = [int]$dp.rc
      $dpOut = Clip ([string]($dp.out | Out-String)) 400
    } else { $dpOut = 'assign.txt write failed' }
    $o.attempts += @{ how = 'diskpart'; rc = $dpRc; out = $dpOut; err = $dpErr }
    if ($dpRc -eq 0) { $o.set_rc = 0; $o.mounted_via = 'diskpart' }
  }
  # 三张表原文（长度>0 即"读到了"，空则如实空）
  try { $o.getdisk = Clip ((Get-Disk -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getdisk = 'ERR: ' + $_.Exception.Message }
  try { $o.getpart = Clip ((Get-Partition -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getpart = 'ERR: ' + $_.Exception.Message }
  try { $o.getvol = Clip ((Get-Volume -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getvol = 'ERR: ' + $_.Exception.Message }
  $aps = @()
  try {
    foreach ($p in @(Get-Partition -DiskNumber ([int]$vi.disk_number) -ErrorAction Stop)) {
      foreach ($ap in @($p.AccessPaths)) { if ([string]$ap -ne '') { $aps += [string]$ap } }
    }
  } catch { }
  $o.accesspaths = @($aps)
  $o.mp_in_accesspaths = [bool](@($aps | Where-Object { $_ -eq $o.mp }).Count -ge 1)
  try { $null = Get-Item -LiteralPath $o.mp -ErrorAction Stop; $o.by_letter_ok = $true }
  catch { $o.err = 'letter-not-openable: ' + $_.Exception.Message }
  try {
    $o.entries = @(Get-ChildItem -LiteralPath $o.mp -Force -ErrorAction Stop | ForEach-Object { $_.Name })
    $o.dir_ok = $true
  } catch { }
  return $o
}
function Invoke-AcceptCopy([string]$src, [string]$dst) {
  # 真实 Shell 复制（SHFileOperationW / FO_COPY），不是 Copy-Item。
  $o = @{ api = 'SHFileOperationW'; rc = -1; aborted = $false; err = '';
          sha_src = ''; sha_dst = ''; src_ticks = 0; dst_ticks = 0;
          src_attrs = 0; dst_attrs = 0; src_size = -1; dst_size = -1; dst_exists = $false; src_stat_rc = -1; dst_stat_rc = -1 }
  $ab = 0
  try {
    if (-not (EnsureDv)) { $o.err = 'Add-Type failed'; return $o }
    $o.rc = [StfsAccept]::Copy($src, $dst, [ref]$ab)
    $o.aborted = ([int]$ab -ne 0)
  } catch { $o.err = $_.Exception.Message; return $o }
  try { $o.sha_src = (Get-FileHash -LiteralPath $src -Algorithm SHA256 -ErrorAction Stop).Hash.ToLower() } catch { }
  try {
    if (Test-Path -LiteralPath $dst) {
      $o.dst_exists = $true
      $o.sha_dst = (Get-FileHash -LiteralPath $dst -Algorithm SHA256 -ErrorAction Stop).Hash.ToLower()
    }
  } catch { }
  # ★2026-11-08（判据审计 S5）：Stat 失败时 *_attrs 保持 0，而宿主"属性位一致"只比 0==0 就判绿 ——
  #   所以判据侧已改成"两次 Stat 都必须 rc=0"。这里保持同一口径：只在 rc=0 时填值。
  $a = 0; $t = 0; $sz = 0
  try { $o.dst_stat_rc = [StfsAccept]::Stat($dst, [ref]$a, [ref]$t, [ref]$sz); if ($o.dst_stat_rc -eq 0) { $o.dst_attrs = $a; $o.dst_ticks = $t; $o.dst_size = $sz } } catch { $o.dst_stat_rc = -1 }
  # ★#81/#82/#85（源侧证据从来没采集过）：旧实现只 Stat 目标盘，src_stat_rc 恒 -1、src_size 恒 -1
  #   ⇒ 宿主那三条判据（A2 属性位一致、源/目标大小、时间戳）必然红，而且红得像"驱动行为不对"。
  #   补上源 Stat，并保持 fail-closed：Stat 失败就留 src_stat_rc≠0，宿主据此判红 —— 绝不拿 0 冒充。
  $sa = 0; $st = 0; $ssz = 0
  try {
    $o.src_stat_rc = [StfsAccept]::Stat($src, [ref]$sa, [ref]$st, [ref]$ssz)
    if ($o.src_stat_rc -eq 0) { $o.src_attrs = $sa; $o.src_ticks = $st; $o.src_size = $ssz }
  } catch { $o.src_stat_rc = -1 }
  return $o
}

# --- RW diag 采样与「本轮挂载」证明（纯函数；由 selftest_driver_bootstrap.ps1 用 AST 抽取测试，
#     不执行脚本本体、不产生任何文件/注册表/WinAPI 副作用）。
#   背景：Get-ItemProperty -Name a,b,c -ErrorAction Stop 在**任一名字缺失**时整条命令抛错，
#     旧实现因此把整份样本丢掉、再用 [pscustomobject]@{Mounted=0;RwMounted=0} 冒充 —— 缺键与真 0
#     不可分辨，上一轮的旧值也可能被当成本轮。现在只做「读全表 + 显式判缺失」，绝不合成值。
function Get-DiagInt($Diag, [string]$Name) {
  # 返回 $null（缺失 / 无法解析）或 [int]。**绝不把 $null / 空串 / 非数字当 0**。
  if ($null -eq $Diag) { return $null }
  $v = $null
  if ($Diag -is [System.Collections.IDictionary]) {
    if (-not $Diag.Contains($Name)) { return $null }
    $v = $Diag[$Name]
  } else {
    $p = $Diag.PSObject.Properties[$Name]
    if ($null -eq $p) { return $null }
    $v = $p.Value
  }
  if ($null -eq $v) { return $null }
  $s = [string]$v
  if ($s -notmatch '^[0-9]+$') { return $null }
  try { return [int]$s } catch { return $null }
}
function Get-DiagMissing($Diag, [string[]]$Names) {
  $miss = @()
  foreach ($n in $Names) {
    if ($null -eq (Get-DiagInt $Diag $n)) { $miss += $n }
  }
  return $miss
}
function Test-RwMountProof($Diag, $BaseDevSeq, [bool]$BaseMissing) {
  # 判定「本轮 RW 真的挂上了」——三个条件在同一份快照里同时成立：
  #   ① Mounted=1；② RwMounted=1（B6-129：只看 Mounted 会被上一台幽灵卷的旧值满足）；
  #   ③ DevSeq 在场且 **大于** 基线 ⇒ 本轮新挂载。
  #   生产侧已修：每次 mount 起始重置 Mounted=0/RwMounted=0；早期 create 序号改名 DevCreateSeq；
  #   DevSeq 只在「库打开 + 生命周期资源/VPB 完成 + 清 DO_INITIALIZING」之后写，随后 Mounted=1。
  #   因此 ③ + ①② 一起成立时，早期 create 序号与上一轮的 Rw1 都不会再冒充本轮。
  #   基线缺失时 base_missing=true，仅把基线按 0 参与比较（如实标注，不伪称真实 0）。
  # ★基线必须“真实在场且可解析”——缺失/非法时**不能**按 0 授权绿：
  #   0 只适用于“本轮之前确实没有过 DevSeq”，而读不到与真没有无法区分 ⇒ fail-closed。
  $baseOk = ($null -ne $BaseDevSeq)
  $base = 0
  if ($baseOk) {
    $bs = [string]$BaseDevSeq
    if ($bs -notmatch '^[0-9]+$') { $baseOk = $false }
    else { try { $base = [int]$bs } catch { $baseOk = $false } }
  }
  $m = Get-DiagInt $Diag "Mounted"
  $rw = Get-DiagInt $Diag "RwMounted"
  $dev = Get-DiagInt $Diag "DevSeq"
  $seqNew = ($null -ne $dev) -and ($dev -gt $base)
  $why = "ok"
  if ($BaseMissing -or $null -eq $BaseDevSeq) { $why = "baseline-missing" }
  elseif (-not $baseOk) { $why = "baseline-invalid" }
  elseif ($null -eq $m -or $m -ne 1) { $why = "no-mount" }
  elseif ($null -eq $rw -or $rw -ne 1) { $why = "rw-not-mounted" }
  elseif ($null -eq $dev) { $why = "devseq-missing" }
  elseif (-not $seqNew) { $why = "stale-devseq" }
  return @{
    proven       = ($why -eq "ok")
    why          = $why
    mounted      = $m
    rwmounted    = $rw
    dev          = $dev
    base         = $base
    base_missing = $BaseMissing
    base_ok      = $baseOk
    seq_new      = $seqNew
    missing      = @(Get-DiagMissing $Diag @("Mounted", "RwMounted", "DevSeq"))
  }
}

function Invoke-SysAcc([object]$fmt) {
  # ★CONFORMANCE §5：**系统自带工具**对同一卷的读数 —— 这是"对外唯一口径"，
  #   只信原文：每条都存 raw（缺命令/缺输出 ⇒ 判据红），不把"解析成布尔"当证据。
  #   A4（资源管理器）与 A6/A7（chkdsk）暂不在此（GUI 自动化 / 导出未接）。
  $o = @{ letter = ''; a1_raw = ''; a1_fs = ''; a1_size = -1
          a2_raw = ''; a2_access = ''
          a3_raw = ''; a3_hit = $false
          a5_raw = ''
          a8_disk_raw = ''; a8_part_raw = ''; a8_ok = $false; err = '' }
  try {
    $L = ''
    # ★根因修复：$fmt.letter 是数字（'D' ⇒ 3），不能直接当盘符用；优先取字符串 $fmt.drive（'D:' ⇒ 'D'）。
    if ($null -ne $fmt) { $L = ([string]$fmt.drive).TrimEnd(':') }
    if (-not $L -and $null -ne $fmt) {
      $n = $fmt.letter
      if (($n -is [int]) -or ([string]$n -match '^[0-9]+$')) { $L = [string][char](65 + [int]$n) } else { $L = ([string]$n).TrimEnd(':') }
    }
    if (-not $L -and $null -ne $fmt -and $null -ne $fmt.disk) { $L = ([string]$fmt.disk.drive).TrimEnd(':') }
    $o.letter = $L
    if (-not $L) { $o.err = 'no-drive-letter'; return $o }
    # A1 Get-Volume
    try {
      $vol = Get-Volume -DriveLetter $L -ErrorAction Stop
      $o.a1_raw = ($vol | Format-List * | Out-String)
      $o.a1_fs = [string]$vol.FileSystem
      try { $o.a1_size = [long]$vol.Size } catch { }
    } catch { $o.a1_raw = 'Get-Volume error: ' + $_.Exception.Message }
    # A2 Get-Partition（AccessPaths）
    try {
      $pt = Get-Partition -DriveLetter $L -ErrorAction Stop
      $o.a2_raw = ($pt | Format-List * | Out-String)
      $o.a2_access = (@($pt.AccessPaths) -join ';')
    } catch { $o.a2_raw = 'Get-Partition error: ' + $_.Exception.Message }
    # A3 mountvol
    try {
      $mv = (& mountvol 2>&1 | Out-String)
      $o.a3_raw = $mv
      $o.a3_hit = ($mv -match ([regex]::Escape($L + ':\')))
    } catch { $o.a3_raw = 'mountvol error: ' + $_.Exception.Message }
    # A5 fsutil fsinfo volumeinfo
    try { $o.a5_raw = (& fsutil fsinfo volumeinfo ($L + ':') 2>&1 | Out-String) }
    catch { $o.a5_raw = 'fsutil error: ' + $_.Exception.Message }
    # A8 Get-Disk / Get-Partition 容量一致性
    try {
      $pt2 = Get-Partition -DriveLetter $L -ErrorAction Stop
      $o.a8_part_raw = ($pt2 | Format-List * | Out-String)
      $o.a8_disk_raw = (Get-Disk -Number ([int]$pt2.DiskNumber) -ErrorAction Stop | Format-List * | Out-String)
      $o.a8_ok = ([long]$pt2.Size -gt 0)
    } catch { $o.a8_part_raw = 'Get-Disk/Get-Partition error: ' + $_.Exception.Message }
  } catch { $o.err = $_.Exception.Message }
  return $o
}

# ★②① 判据的唯一实现：选盘拒绝码（'' = 通过）。真实路径与 guard_selftest mock 都调它，避免两套逻辑漂移。
function Get-DiskReject($d, [int]$matchCount, [int64]$expBytes) {
  if ($matchCount -ne 1) { return 'serial-match-count' }
  if ($d -eq $null) { return 'no-candidate' }
  if ($null -eq $d.is_boot -or $null -eq $d.is_system) { return 'system-disk-unknown' }
  if ($d.is_boot -or $d.is_system) { return 'system-disk' }
  if ($expBytes -gt 0 -and (([int64]$d.size -lt ($expBytes - 512)) -or ([int64]$d.size -gt ($expBytes + 512)))) { return 'size-mismatch' }
  return ''
}
function Invoke-AcceptFormat([hashtable]$A) {
  # ---- p7.9 A4：系统建卷/格式化入口（uStfs.dll + format.com/Format-Volume）----
  $fmt = @{ disk = @{ found = $false; serial = ''; is_boot = $null; is_system = $null; bus_type = ''; err = ''; disks = @() };
            dll_copied = $false; dll_export_ok = $false; dll_err = '';
            part_rc = -1; part_err = ''; letter = -1;
            format_how = ''; format_rc = -1; format_out = '';
            format_rc2 = -1; format_out2 = '';
            volume_fs = ''; volume_label = '';
            copy_sha_src = ''; copy_sha_dst = ''; copy_rc = -1; err = '';
            ustfs_trace_tail = ''; ustfs_trace_lines = -1; ustfs_trace_path = '';
            ustfs_trace_upload_rc = -1; crashdump_path = ''; crashdump_count = 0;
            crashdump_size = -1; crashdump_upload_rc = -1; wer_dump_dir = ''; wer_err = '' }
  $A.fmt = $fmt
  # ★guard_selftest（默认关）：只测“选盘判据”本身，不碰真实盘、不 attach。
  #   打开时报告标 control=guard_selftest（这轮通过 ≠ 真实盘通过）。
  if ($script:GUARD_SELFTEST) {
    $exp = [int64]134217728
    $mk = { param($ib, $isy, $sz) @{ serial = 'STFSFMT'; is_boot = $ib; is_system = $isy; size = $sz; bus = 'SATA'; number = 1 } }
    $tri = @()
    $tri += @{ case = 'is_boot-unknown';    want = 'system-disk-unknown'; got = (Get-DiskReject (& $mk $null  $false $exp) 1 $exp) }
    $tri += @{ case = 'serial-match-count'; want = 'serial-match-count';  got = (Get-DiskReject (& $mk $false $false $exp) 2 $exp) }
    $tri += @{ case = 'size-mismatch';      want = 'size-mismatch';       got = (Get-DiskReject (& $mk $false $false ($exp + 1048576)) 1 $exp) }
    $ok = $true
    foreach ($x in $tri) { if ($x.got -ne $x.want) { $ok = $false } }
    $fmt.control = 'guard_selftest'
    $fmt.attach_attempted = $false
    $fmt.guard_ok = $ok
    $fmt.guard_trials = @($tri)
    W ('p7.9a guard_selftest ok=' + $ok + ' control=guard_selftest')
    HB ('p7.9a guard_selftest ok=' + $ok)
    return $fmt
  }
  try {
    # ① 只按 serial 定位（绝不按编号猜），并断言不是系统/引导盘
    $dk = $null
    $allDisks = @()
    try { $fmt.disk.getdisk_raw = Clip ((Get-Disk -ErrorAction Stop | Format-List * | Out-String)) 4000 }
    catch { $fmt.disk.getdisk_raw = 'ERR: ' + $_.Exception.Message }
    try {
      $fmt.disks_cim = @(Get-CimInstance Win32_DiskDrive -ErrorAction Stop | ForEach-Object {
        @{ index = [int]$_.Index; serial = [string]$_.SerialNumber; model = [string]$_.Model;
           iface = [string]$_.InterfaceType; size = [int64]$_.Size } })
    } catch { $fmt.disks_cim = @(); $fmt.disks_cim_err = $_.Exception.Message }
    try {
      $allDisks = @(Get-Disk -ErrorAction Stop | ForEach-Object {
        @{ number = [int]$_.Number; serial = [string]$_.SerialNumber; model = [string]$_.FriendlyName;
           bus = [string]$_.BusType; is_boot = $_.IsBoot; is_system = $_.IsSystem;   # ★三态：保留 $null（未知）
           size = [int64]$_.Size } })
    } catch { $fmt.disk.err = 'Get-Disk: ' + $_.Exception.Message }
    $fmt.disks = @($allDisks)
    try { $dk = @($allDisks | Where-Object { [string]$_.serial -eq 'STFSFMT' }) } catch { }
    # 串号不匹配 ⇒ 立即判红并**停止 A4**（绝不回退到 Disk 0 / 任意盘）
    $fmt.disk.matched_by = 'serial'
    if (-not $dk -or @($dk).Count -lt 1) {
      $fmt.disk.found = $false
      $fmt.disk.is_boot = $null
      $fmt.disk.is_system = $null
      $fmt.disk.err = 'serial-mismatch: no disk with SerialNumber==STFSFMT (A4 stopped, no fallback)'
      W ('p7.9a fmt: 未找到 STFSFMT ⇒ A4 直接红并停止（不 fallback）；disks=' + (@($allDisks).Count))
      HB ('p7.9a fmt serial-mismatch disks=' + (@($allDisks).Count))
      return $fmt
    }
    if (@($dk).Count -ge 1) {
      $fmt.disk.match_count = @($dk).Count
      # ★① 唯一匹配：多匹配/容量不符一律拒绝（不许取第一个）
      if (@($dk).Count -ne 1) {
        $fmt.disk.reject = 'serial-match-count'
        $fmt.disk.reject_reason = ('matches=' + @($dk).Count)
        W ('p7.9a fmt: 串号匹配 ' + @($dk).Count + ' 块 ⇒ 拒绝（不 attach/不分区/不格式化）')
        HB ('p7.9a fmt reject serial-match-count n=' + @($dk).Count)
        return $fmt
      }
      $d0 = @($dk)[0]
      $fmt.disk.found = $true
      $fmt.disk.serial = [string]$d0.serial
      $fmt.disk.is_boot = $d0.is_boot
      $fmt.disk.is_system = $d0.is_system
      $fmt.disk.bus_type = [string]$d0.bus
      $fmt.disk.number = [int]$d0.number
      # ★①+② 统一判据（唯一实现 Get-DiskReject）：多匹配 / 未知属性 / 系统盘 / 容量不符 ⇒ 拒绝
      $expBytes = -1
      if ($script:A4_BYTES -gt 0) {
        # ★A4 空盘的期望容量**只能来自宿主**（blank.vhd 去页脚）；
        #   旧实现拿 RW 的 $MED 长度顶替 ⇒ 与 A4 盘不符 ⇒ size-mismatch ⇒ 从未格式化。
        $expBytes = $script:A4_BYTES
        $fmt.disk.size_source = 'host-flags(a4_bytes)'
      } else {
        try { $expBytes = [int64]((Get-Item -LiteralPath $MED).Length - 512); $fmt.disk.size_source = 'fallback($MED)' } catch { }
      }
      $fmt.disk.expected_bytes = $expBytes
      $rj = Get-DiskReject $d0 $fmt.disk.match_count $expBytes
      if ($rj) {
        $fmt.disk.reject = $rj
        $fmt.disk.reject_reason = ('match_count=' + $fmt.disk.match_count + ' exp~' + $expBytes)
        W ('p7.9a fmt: reject=' + $rj + '（不 attach/不分区/不格式化）')
        HB ('p7.9a fmt reject ' + $rj)
        return $fmt
      }
    } else { $fmt.disk.err = 'no disk with serial STFSFMT' }
    W ('p7.9a fmt disk found=' + $fmt.disk.found + ' serial=' + $fmt.disk.serial + ' boot=' + $fmt.disk.is_boot + ' sys=' + $fmt.disk.is_system + ' bus=' + $fmt.disk.bus_type)
    HB ('p7.9a fmt disk found=' + $fmt.disk.found + ' bus=' + $fmt.disk.bus_type)
    # ② uStfs.dll → System32，并验证导出
    $dllSrc = "$DIR\uStfs.dll"
    $dllDst = "$env:SystemRoot\System32\uStfs.dll"
    $fmt.dll_src = $dllSrc
    $fmt.dll_dst = $dllDst
    $fmt.dll_src_exists = (Test-Path -LiteralPath $dllSrc)
    $fmt.dll_src_size = -1
    if ($fmt.dll_src_exists) { try { $fmt.dll_src_size = [int64](Get-Item -LiteralPath $dllSrc).Length } catch { } }
    if ($fmt.dll_src_exists) {
      try {
        Copy-Item -LiteralPath $dllSrc -Destination $dllDst -Force -ErrorAction Stop
        $fmt.dll_copied = (Test-Path -LiteralPath $dllDst)
      } catch { $fmt.dll_err = ([string]$_.Exception.Message + ' | src=' + $dllSrc + ' | dst=' + $dllDst) }
    } else { $fmt.dll_err = 'uStfs.dll not delivered: ' + $dllSrc }
    if ($fmt.dll_copied) {
      try { $fmt.dll_export_ok = ([StfsUi]::ProbeDll($dllDst, 'FormatEx') -eq 0) } catch { $fmt.dll_err = $_.Exception.Message }
      if (-not $fmt.dll_export_ok) {
        try { $fmt.dll_export_ok = ([StfsUi]::ProbeDll($dllDst, 'Format') -eq 0) } catch { }
      }
    }
    W ('p7.9b dll copied=' + $fmt.dll_copied + ' export=' + $fmt.dll_export_ok + ' err=' + $fmt.dll_err)
    HB ('p7.9b dll copied=' + $fmt.dll_copied + ' export=' + $fmt.dll_export_ok)
    if ($fmt.disk.found -and (-not $fmt.disk.reject) -and (-not $fmt.disk.is_boot) -and (-not $fmt.disk.is_system) -and $fmt.disk.bus_type -ne 'USB') {
      # ③ Initialize MBR + 全盘分区 + 盘符
      try {
        Initialize-Disk -Number ([int]$fmt.disk.number) -PartitionStyle MBR -ErrorAction Stop | Out-Null
        $pt = New-Partition -DiskNumber ([int]$fmt.disk.number) -UseMaximumSize -AssignDriveLetter -ErrorAction Stop
        $fmt.part_rc = 0
        $fmt.letter = [int]$pt.DriveLetter[0] - 65
        $fmt.drive = ([string]$pt.DriveLetter) + ':'
      } catch { $fmt.part_err = $_.Exception.Message }
      W ('p7.9c part rc=' + $fmt.part_rc + ' drive=' + $fmt.drive + ' err=' + $fmt.part_err)
      HB ('p7.9c part rc=' + $fmt.part_rc + ' drive=' + $fmt.drive)
      if ($fmt.part_rc -eq 0) {
        $dv = [string]$fmt.drive
        # ★task-22 崩溃取证（只加观测，**不改行为**）：崩溃点在
        #   格式化链路是三级转调；定位问题按模块名加日志断点即可。
        #   ① USTFS_TRACE=1 ⇒ uStfs.dll 写 %TEMP%\uStfs-trace.log（子进程继承环境变量）；
        #   ② WER LocalDumps ⇒ format.com 崩溃时落 full dump（DumpType=2）到可取回目录。
        #   不 try/catch 掩盖任何失败，也不碰 format.com 的返回值。
        $fmt.wer_dump_dir = 'C:\stfs\uStfsDumps'
        try { New-Item -ItemType Directory -Force -Path $fmt.wer_dump_dir | Out-Null } catch { }
        $env:USTFS_TRACE = '1'
        try {
          $werKey = 'HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\format.com'
          New-Item -Path $werKey -Force | Out-Null
          New-ItemProperty -Path $werKey -Name DumpFolder -Value $fmt.wer_dump_dir -PropertyType ExpandString -Force | Out-Null
          New-ItemProperty -Path $werKey -Name DumpType -Value 2 -PropertyType DWord -Force | Out-Null
          New-ItemProperty -Path $werKey -Name DumpCount -Value 3 -PropertyType DWord -Force | Out-Null
        } catch { $fmt.wer_err = $_.Exception.Message }
        W ('p7.9d0 取证已开 USTFS_TRACE=1 wer=' + $fmt.wer_dump_dir + ' err=' + $fmt.wer_err)
        # ④ 系统入口：format.com 优先，失败再试 Format-Volume（两者都记）
        $f1 = Native 'format.com' @($dv, '/FS:STFS', '/Q', '/Y') 120000
        $fmt.format_how = 'format.com'
        $fmt.format_rc = [int]$f1.rc
        $fmt.format_out = ([string]($f1.out | Out-String)).Trim()

        # ★task-22 取证回收（**必须在 Format-Volume 兜底之前**）：trace 由 uStfs.dll 写，
        #   format.com 崩在哪一行就停在哪一行；若在兜底之后才读，PowerShell 侧的
        #   Format-Volume 会继续往同一个 trace 追加（甚至成功收尾），把崩溃点盖掉。
        #   末行是判崩溃点的唯一依据，所以这里立刻拍快照，再上传宿主。
        #   ★%TEMP% 可能不是用户的（agent 走 winlogon 令牌 ⇒ format.com 的 %TEMP% 很可能是
        #   C:\Windows\Temp）。所以**三个位置都找**，并把"找过哪些、在哪找到"写清楚：
        #   找不到时必须能区分「压根没生成」与「找错地方」——后者不许写成"崩溃未产生证据"。
        try {
          $traceCands = @()
          if ($env:TEMP) { $traceCands += (Join-Path $env:TEMP 'uStfs-trace.log') }
          $traceCands += 'C:\Windows\Temp\uStfs-trace.log'
          $traceCands += 'C:\Users\Administrator\AppData\Local\Temp\uStfs-trace.log'
          $fmt.ustfs_trace_searched = @($traceCands)
          $tp = ''
          foreach ($c in $traceCands) {
            if (Test-Path -LiteralPath $c) {
              # 取修改时间最新的一份（可能多处都在）
              if (-not $tp) { $tp = $c }
              elseif ((Get-Item -LiteralPath $c).LastWriteTime -gt (Get-Item -LiteralPath $tp).LastWriteTime) { $tp = $c }
            }
          }
          $fmt.ustfs_trace_path = $tp
          if ($tp) {
            $tl = @(Get-Content -LiteralPath $tp -ErrorAction Stop)
            $fmt.ustfs_trace_lines = $tl.Count
            if ($tl.Count -gt 0) { $fmt.ustfs_trace_tail = [string]$tl[$tl.Count - 1] }
            $fmt.ustfs_trace_last8 = [string](($tl | Select-Object -Last 8) -join ' | ')
            $fmt.ustfs_trace_snapshot = [string](($tl | Select-Object -Last 40) -join ([string][char]13 + [string][char]10))
            try {
              # 流式上传（--data-binary @file 由 curl 直接读文件，不进 PowerShell 内存）
              $null = & curl.exe -s -m 120 -X POST --data-binary "@$tp" ($script:HOST_URL + '/report/ustfs-trace') 2>&1
              $fmt.ustfs_trace_upload_rc = 0
            } catch { $fmt.ustfs_trace_upload_rc = -1 }
          } else {
            # 区分"没生成"与"找错地方"：三个候选都查过仍为空 ⇒ 标 search_exhausted
            $fmt.ustfs_trace_missing = 'searched-3-paths'
          }
        } catch { $fmt.ustfs_trace_err = $_.Exception.Message }
        if ($fmt.format_rc -ne 0) {
          # Keep format.com's primary result immutable: a fallback must never
          # turn a provider crash into a green A4 result.  Format-Volume is
          # diagnostic-only for StFS and its status is recorded separately.
          $fmt.format_primary_rc = $fmt.format_rc
          $fmt.format_primary_out = $fmt.format_out
          try {
            Format-Volume -DriveLetter ([char]$dv[0]) -FileSystem STFS -Confirm:$false -ErrorAction Stop | Out-Null
            $fmt.format_how = 'format.com+Format-Volume'
            $fmt.format_rc2 = 0
            $fmt.format_fallback_ok = $true
          } catch {
            $fmt.format_rc2 = -1
            $fmt.format_fallback_ok = $false
            $fmt.format_out2 = $_.Exception.Message
            $fmt.format_how = 'format.com+Format-Volume'
          }
        }
        W ('p7.9d format how=' + $fmt.format_how + ' rc=' + $fmt.format_rc + ' rc2=' + $fmt.format_rc2)
        HB ('p7.9d format rc=' + $fmt.format_rc)

        try {
          # WER 是在进程退出后异步落盘的：立刻扫可能扫空，有界轮询几次（每轮 700 ms）。
          # WER 异步落盘；开了 LocalDumps 时 dmp 也可能进 ReportQueue/ReportArchive
          # 而不是 DumpFolder —— 两处都要找，且要有界轮询（否则会扫空，写成"没生成"）。
          $dumpRoots = @(
            $fmt.wer_dump_dir,
            'C:\ProgramData\Microsoft\Windows\WER\ReportQueue',
            'C:\ProgramData\Microsoft\Windows\WER\ReportArchive',
            'C:\Windows\Temp'
          )
          $fmt.crashdump_searched = @($dumpRoots)
          $dmps = @()
          for ($dw = 0; $dw -lt 8; $dw++) {
            $dmps = @()
            foreach ($dr in $dumpRoots) {
              if (-not (Test-Path -LiteralPath $dr)) { continue }
              try {
                $dmps += @(Get-ChildItem -LiteralPath $dr -Filter 'format.com*.dmp' -Recurse -Depth 2 -ErrorAction SilentlyContinue)
              } catch { }
            }
            if ($dmps.Count -gt 0) { break }
            Start-Sleep -Milliseconds 700
          }
          $dmps = @($dmps | Sort-Object LastWriteTime -Descending)
          $fmt.crashdump_count = $dmps.Count
          if ($dmps.Count -gt 0) {
            $fmt.crashdump_path = [string]$dmps[0].FullName
            $fmt.crashdump_size = [int]$dmps[0].Length
            try {
              $du = & curl.exe -s -m 600 -X POST --data-binary "@$($dmps[0].FullName)" ($script:HOST_URL + '/report/a4-crashdump.dmp') 2>&1
              $fmt.crashdump_upload_rc = 0
            } catch { $fmt.crashdump_upload_rc = -1 }
          }
        } catch { $fmt.crashdump_err = $_.Exception.Message }
        W ('p7.9d1 取证 trace_tail=[' + $fmt.ustfs_trace_tail + '] lines=' + $fmt.ustfs_trace_lines + ' dumps=' + $fmt.crashdump_count + ' dmp=' + $fmt.crashdump_path)
        HB ('p7.9d1 forensics tail=' + $fmt.ustfs_trace_tail + ' dmp=' + $fmt.crashdump_count)
        # ⑤ Get-Volume 必须报 StFS
        try {
          $v2 = Get-Volume -DriveLetter ([char]$dv[0]) -ErrorAction Stop
          $fmt.volume_fs = [string]$v2.FileSystem
          $fmt.volume_label = [string]$v2.FileSystemLabel
        } catch { $fmt.err = 'Get-Volume: ' + $_.Exception.Message }
        W ('p7.9e volume fs=' + $fmt.volume_fs + ' label=' + $fmt.volume_label)
        HB ('p7.9e volume fs=' + $fmt.volume_fs)
        # ⑥ 格式化产物可用性：Shell 复制 + 读回 sha
        if ($fmt.format_rc -eq 0) {
          $srcF = "$DIR\fmt_src.bin"
          try {
            [IO.File]::WriteAllBytes($srcF, (New-Object byte[] 4096))
            $cpf = Invoke-AcceptCopy $srcF ($dv + '\fmt_dst.bin')
            $fmt.copy_rc = [int]$cpf.rc
            $fmt.copy_sha_src = [string]$cpf.sha_src
            $fmt.copy_sha_dst = [string]$cpf.sha_dst
          } catch { $fmt.err = 'fmt copy: ' + $_.Exception.Message }
        }
        W ('p7.9f fmt copy rc=' + $fmt.copy_rc + ' sha_eq=' + ($fmt.copy_sha_src -eq $fmt.copy_sha_dst))
        HB ('p7.9f fmt copy rc=' + $fmt.copy_rc)
      }
    }
  } catch { $fmt.err = $_.Exception.Message }
  $A.fmt = $fmt
  return $fmt
}

function Invoke-AcceptUi([hashtable]$A) {
  # ★2026-11-08（开发迭代模式）：STFS_SKIP_UI=1 时**不**做 UI 段（本环境无交互登录用户，
  #   这段恒失败且要空等 180 s）。跳过 = 如实记 skipped，**不**伪造任何真值；
  #   对应的 UI 判据在宿主侧照旧判红（判据一条没减）。门禁验收只能看完整跑。
  if ($script:SKIP_UI -eq $true) {
    $ui = @{ ok = $false; console_session = -1; how = ''; error = 'skipped-by-dev-fast'; err_code = 0;
             helper_rc = -1; explorer_pid = 0; session = -1; hwnd = 0; visible = $false;
             rect = @(); screen = @(); location = ''; title = ''; json = '';
             user = ''; helper_user = ''; same_user = $false; input_desktop = ''; exe = '';
             waited_s = 0; login_ready = $false; skipped = $true }
    $A.ui = $ui
    HB 'p7.8 ui skipped by STFS_SKIP_UI=1（本环境无交互登录用户；判据照旧判红）'
    return $ui
  }
  # ---- p7.8 UI：真实交互登录用户的 Explorer 窗口证据（禁止 API 冒充 UI）----
  $ui = @{ ok = $false; console_session = -1; how = ''; error = ''; err_code = 0;
           helper_rc = -1; explorer_pid = 0; session = -1; hwnd = 0; visible = $false;
           rect = @(); screen = @(); location = ''; title = ''; json = '';
           user = ''; helper_user = ''; same_user = $false; input_desktop = ''; exe = '';
           waited_s = 0; login_ready = $false }
  $A.ui = $ui
  try {
    $ui.console_session = [int][StfsUi]::ConsoleSession()
    $ui.screen = @([StfsUi]::ScreenW(), [StfsUi]::ScreenH())
    $helperPath = "$DIR\ui_probe.ps1"
    $uiJson = "$DIR\ui.json"
    if (Test-Path $uiJson) { Remove-Item $uiJson -Force -ErrorAction SilentlyContinue }
    # ① 等真实交互登录（最多 180 s）：WTSQueryUserToken 必须拿到**登录用户**令牌
    # ★B6-110：ui-login-ready 原先只在 p0.5 自举段发（拿到锁的 live-owner worker 会跳过 p0.5），
    #   而宿主 worker 必须等到这个心跳才注入登录键 ⇒ 双方互等，180 s 后必然
    #   no-interactive-user-in-console-session。这里先发一次、等待期间每 10 s 重发；
    #   login_ready 只在**真拿到用户令牌**时置 true（不再写死）。
    HB ('ui-login-ready stage=p7.8 console_session=' + $ui.console_session)
    try { HB ('p7.8 pid_session=' + [int](Get-Process -Id $PID).SessionId + ' console=' + [int]$ui.console_session) } catch { }
    # 2026-11-09: record what the box actually says about sessions. Without this we cannot
    # tell 'nobody logged in' from 'token query failed' when the helper reports no user.
    try {
      $qs = (Native 'query.exe' @('session') 10000).out -join ' '
      $qu = (Native 'query.exe' @('user') 10000).out -join ' '
      HB ('p7.8 sessions=' + ($qs -replace '\s+',' '))
      HB ('p7.8 users=' + ($qu -replace '\s+',' '))
    } catch { HB 'p7.8 query failed' }
    $ut = [IntPtr]::Zero
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $uiPulse = 0
    while ($sw.Elapsed.TotalSeconds -lt 180) {
      $ut = [StfsUi]::UserToken([uint32]$ui.console_session)
      if ($ut -ne [IntPtr]::Zero) { break }
      $uiPulse += 5
      if (($uiPulse % 10) -eq 0) {
        HB ('p7.8 ui waiting interactive-user waited=' + [int]$sw.Elapsed.TotalSeconds)
        HB ('ui-login-ready stage=p7.8 retry=' + [int]$uiPulse)
      }
      Start-Sleep -Seconds 5
    }
    $ui.waited_s = [int]$sw.Elapsed.TotalSeconds
    # 2026-11-09: same-session fallback (Startup autostart lacks SeTcbPrivilege)
    if ($ut -eq [IntPtr]::Zero) {
      $mySid = -1
      try { $mySid = [int](Get-Process -Id $PID).SessionId } catch { }
      if ($mySid -eq [int]$ui.console_session) {
        $ut = [IntPtr]1
        $ui.same_session = $true
        HB ('p7.8 ui same-session fallback pid_session=' + $mySid)
      }
    }
    if ($ut -eq [IntPtr]::Zero) {
      $ui.error = 'no-interactive-user-in-console-session'
      W ('p7.8 ui: 180s 内控制台会话无交互登录用户 ⇒ 红（不伪造） waited=' + $ui.waited_s)
      HB ('p7.8 ui no-interactive-user waited=' + $ui.waited_s)
    } else {
      $ui.login_ready = $true
      $ui.user = [StfsUi]::TokenUser($ut)
      $ui.how = 'WTSQueryUserToken(console)'
      W ('p7.8 ui: 交互用户=' + $ui.user + ' session=' + $ui.console_session)
      $helperBody = @'
param([string]$Out)
$ErrorActionPreference = 'Continue'
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices; using System.Text;
public static class W {
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern IntPtr GetThreadDesktop(uint tid);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
  public static void KeyChord(byte mod, byte key) {
    keybd_event(mod, 0, 0, UIntPtr.Zero);
    keybd_event(key, 0, 0, UIntPtr.Zero);
    keybd_event(key, 0, 2, UIntPtr.Zero);
    keybd_event(mod, 0, 2, UIntPtr.Zero);
  }
  [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern bool GetUserObjectInformationW(IntPtr h, int idx, StringBuilder buf, int len, out int need);
  [StructLayout(LayoutKind.Sequential)] public struct R { public int l; public int t; public int r; public int b; }
  public static string DesktopName() {
    IntPtr d = GetThreadDesktop((uint)AppDomain.GetCurrentThreadId());
    var sb = new StringBuilder(256); int need;
    if (GetUserObjectInformationW(d, 2, sb, 512, out need)) return sb.ToString();
    return "";
  }
}
"@
$res = @{ ok = $false; explorer_pid = 0; session = -1; hwnd = 0; visible = $false; rect = @(); screen = @();
          location = ''; title = ''; err = ''; user = ''; desktop = ''; exe = '' }
try { $res.user = [Security.Principal.WindowsIdentity]::GetCurrent().Name } catch { }
try { $res.desktop = [W]::DesktopName() } catch { }
for ($i = 0; $i -lt 45; $i++) {
  try {
    $sh = New-Object -ComObject Shell.Application
    foreach ($w2 in @($sh.Windows())) {
      try {
        $hwnd = [int64]$w2.HWND
        if ($hwnd -le 0) { continue }
        if (-not [W]::IsWindowVisible([IntPtr]$hwnd)) { continue }
        $r = New-Object W+R
        if (-not [W]::GetWindowRect([IntPtr]$hwnd, [ref]$r)) { continue }
        $pid2 = 0
        [void][W]::GetWindowThreadProcessId([IntPtr]$hwnd, [ref]$pid2)
        $pr = Get-Process -Id $pid2 -ErrorAction SilentlyContinue
        $res.ok = $true; $res.hwnd = $hwnd; $res.visible = $true
        $res.rect = @($r.l, $r.t, $r.r, $r.b)
        $res.location = [string]$w2.LocationURL
        $res.title = [string]$w2.LocationName
        $res.explorer_pid = [int]$pid2
        if ($null -ne $pr) { $res.session = [int]$pr.SessionId; $res.exe = [string]$pr.ProcessName }
        break
      } catch { }
    }
  } catch { $res.err = $_.Exception.Message }
  if ($res.ok) { break }
  Start-Sleep -Seconds 2
}
# ★真实 UI 操作：把该 Explorer 窗口置前，Ctrl+Shift+N 新建文件夹；卷上出现新目录才算"UI 真的能用"
$res.op_ok = $false; $res.op_name = ''; $res.unlocked = $false; $res.capture_ready = $false
if ($res.ok) {
  try {
    $before = @(Get-ChildItem -LiteralPath 'S:\' -Force -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    [void][W]::SetForegroundWindow([IntPtr]$res.hwnd)
    Start-Sleep -Seconds 1
    [W]::KeyChord(0x11, 0x10)      # Ctrl + Shift
    Start-Sleep -Milliseconds 150
    [W]::keybd_event(0x4E, 0, 0, [UIntPtr]::Zero)   # N
    [W]::keybd_event(0x4E, 0, 2, [UIntPtr]::Zero)
    for ($j = 0; $j -lt 20; $j++) {
      Start-Sleep -Seconds 1
      $after = @(Get-ChildItem -LiteralPath 'S:\' -Force -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
      $newDirs = @($after | Where-Object { $before -notcontains $_.Name })
      $mk = @($newDirs | Where-Object { (Get-Item -LiteralPath ('S:\' + $_) -ErrorAction SilentlyContinue).PSIsContainer })
      if ($mk.Count -ge 1) { $res.op_ok = $true; $res.op_name = [string]$mk[0]; break }
    }
    if ($res.op_ok) {
      # 清场：把 UI 新建的目录删掉，避免污染根目录精确列表
      try { Remove-Item -LiteralPath ('S:\' + $res.op_name) -Recurse -Force -ErrorAction Stop } catch { }
    }
  } catch { $res.err = $res.err + ' ; uiop: ' + $_.Exception.Message }
}
$res.unlocked = ([string]$res.desktop -ieq 'Default')
$res.capture_ready = [bool]($res.ok -and $res.op_ok -and $res.unlocked)
($res | ConvertTo-Json -Compress) | Out-File -FilePath $Out -Encoding utf8
exit 0
'@
      [IO.File]::WriteAllText($helperPath, $helperBody, (New-Object Text.UTF8Encoding($true)))
      # ② 用**登录用户令牌**在同一会话 Default 桌面启动 Explorer，导航到本卷
      $pidE = 0
      $rcE = [StfsUi]::StartWith($ut, 'explorer.exe S:\', 'winsta0\default', [ref]$pidE)
      $ui.err_code = [int]$rcE
      if ($rcE -eq 0) { $ui.how = 'WTSQueryUserToken+CreateProcessAsUser(explorer,winsta0\default)' }
      else { $ui.error = 'explorer-launch-rc=' + $rcE }
      Start-Sleep -Seconds 5
      # ③ 同用户同会话起 helper（只观察，不替代 UI）
      $pidH = 0
      $rcH = [StfsUi]::StartWith($ut, ('"' + $ps + '" -NoProfile -ExecutionPolicy Bypass -File "' + $helperPath + '" -Out "' + $uiJson + '"'), 'winsta0\default', [ref]$pidH)
      $ui.helper_rc = [int]$rcH
      for ($k2 = 0; $k2 -lt 60; $k2++) { if (Test-Path $uiJson) { break }; Start-Sleep -Seconds 2 }
      if (Test-Path $uiJson) {
        try {
          $raw = (Get-Content $uiJson -Raw) | ConvertFrom-Json
          $ui.json = [string]($raw | ConvertTo-Json -Compress)
          $ui.ok = [bool]$raw.ok
          $ui.explorer_pid = [int]$raw.explorer_pid
          $ui.session = [int]$raw.session
          $ui.hwnd = [int64]$raw.hwnd
          $ui.visible = [bool]$raw.visible
          $ui.rect = @($raw.rect)
          $ui.location = [string]$raw.location
          $ui.title = [string]$raw.title
          $ui.helper_user = [string]$raw.user
          $ui.input_desktop = [string]$raw.desktop
          $ui.exe = [string]$raw.exe
          $ui.same_user = [bool]($ui.helper_user -and ($ui.helper_user -ieq $ui.user))
          try { $ui.op_ok = [bool]$raw.op_ok; $ui.op_name = [string]$raw.op_name } catch { }
          try { $ui.unlocked = [bool]$raw.unlocked } catch { }
          try { $ui.capture_ready = [bool]$raw.capture_ready } catch { }
        } catch { $ui.error = $ui.error + ' ; ui.json: ' + $_.Exception.Message }
      } else { $ui.error = $ui.error + ' ; ui.json missing' }
    }
  } catch { $ui.error = $ui.error + ' ; ui: ' + $_.Exception.Message }
  $A.ui = $ui
  W ('p7.8 ui ok=' + $ui.ok + ' user=' + $ui.user + ' helper_user=' + $ui.helper_user + ' same=' + $ui.same_user + ' desktop=' + $ui.input_desktop + ' exe=' + $ui.exe + ' pid=' + $ui.explorer_pid + ' ses=' + $ui.session + '/' + $ui.console_session + ' hwnd=' + $ui.hwnd + ' loc=' + $ui.location + ' err=' + $ui.error)
  HB ('p7.8 ui ok=' + $ui.ok + ' same_user=' + $ui.same_user + ' desktop=' + $ui.input_desktop + ' waited=' + $ui.waited_s)
  # ★task-27：只有"同用户 helper 已导航 + 真实 UI 操作成功 + Default 桌面未锁"才发 capture-ready；
  #   host 见到该标志才截屏（缺标志屏不计绿）。
  if ($ui.ok -and $ui.capture_ready) {
    HB ('ui-capture-ready stage=p7.8 user=' + $ui.user + ' session=' + $ui.session + ' desktop=' + $ui.input_desktop + ' op=' + $ui.op_name)
  } else {
    HB ('ui-capture-pending stage=p7.8 ok=' + $ui.ok + ' op_ok=' + $ui.op_ok + ' unlocked=' + $ui.unlocked)
  }
  return $ui
}

function Invoke-MountIdentityProbe([string]$imgPath, [string]$letter, [string]$shape) {
  # 卷身份探针（架构审计后的判据主轴）：只回答一个问题 ——
  #   Windows 到底有没有为这块介质建立「卷身份」：真实 Volume GUID（\\?\Volume{…}\）
  #   + AccessPaths + FSCTL_IS_VOLUME_MOUNTED + 枚举失败的精确 Win32 码。
  #   "给了个盘符"、"Add-PartitionAccessPath rc=0" 都不算证据（round-11 实测 rc=0 却无卷）。
  #   同时把驱动 diag 全量快照带回，用于回答「FSD 到底有没有收到 IRP_MN_MOUNT_VOLUME」。
  $o = @{ shape = $shape; image = $imgPath; mounted = $false; disk_number = -1; partition_count = 0;
          accesspaths = @(); volume_guid = ''; has_guid = $false; attempts = @(); mounted_via = '';
          mp = ($letter + ':\'); err = ''; getdisk = ''; getpart = ''; getvol = '';
          win32vol = ''; mountvol = ''; open_vol = @{}; is_mounted_letter = @{};
          mountvol_chars = -1; mountvol_truncated = $false; mountvol_skipped = 0;
          win32vol_chars = -1; win32vol_truncated = $false;
          is_mounted_guid = @{}; enum_letter = @{}; diag = @{}; diag_missing = @();
          released = $false; release_err = '' }
  # ★B6-109：本探针直接调 [StfsVol]；Add-Type 没装时 PowerShell 抛「找不到类型 [StfsVol]」
  #   ⇒ 整组卷身份证据退化成 {}（实测 4 红全由此而来）。先 EnsureDv，拿不到就如实红。
  if (-not (EnsureDv)) { $o.err = 'Add-Type failed (StfsVol helpers)'; return $o }
  # Never call Storage cmdlets in-process: a vhdmp/VDS lock can strand the worker.
  $mi = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',("Mount-DiskImage -ImagePath '" + $imgPath + "' -ErrorAction Stop | Out-String")) 60000
  if ([bool]$mi.to -or [int]$mi.rc -ne 0) { $o.err = 'Mount-DiskImage bounded rc=' + $mi.rc + ' to=' + $mi.to; return $o }
  $o.mounted = $true
  try {
    $vi = Get-AcceptVolume $imgPath
    $o.disk_number = [int]$vi.disk_number
    $o.partition_count = [int]$vi.partition_count
    try { $o.getdisk = Clip ((Get-Disk -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getdisk = 'ERR: ' + $_.Exception.Message }
    try { $o.getpart = Clip ((Get-Partition -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getpart = 'ERR: ' + $_.Exception.Message }
    try { $o.getvol = Clip ((Get-Volume -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getvol = 'ERR: ' + $_.Exception.Message }
    try {
      $w32o = ClipEvidence ((Get-CimInstance Win32_Volume -ErrorAction Stop | Format-Table -AutoSize DriveLetter, Label, FileSystem, DriveType, DeviceID | Out-String)) 3000
      $o.win32vol = $w32o.text; $o.win32vol_chars = $w32o.raw_len; $o.win32vol_truncated = $w32o.truncated
    } catch { $o.win32vol = 'ERR: ' + $_.Exception.Message; $o.win32vol_chars = -1; $o.win32vol_truncated = $true }
    try {
      # ★task-15：跳过 mountvol 的用法横幅，从第一个 \?\Volume{ 开始取；上限 8000（每卷约 70 字，够几十卷）。
      $mvo = ClipEvidence ((& mountvol.exe 2>&1 | Out-String)) 8000 '\?\Volume{'
      $o.mountvol = $mvo.text; $o.mountvol_chars = $mvo.raw_len
      $o.mountvol_truncated = $mvo.truncated; $o.mountvol_skipped = $mvo.skipped
    } catch { $o.mountvol = 'ERR: ' + $_.Exception.Message; $o.mountvol_chars = -1; $o.mountvol_truncated = $true; $o.mountvol_skipped = 0 }
    $aps = @()
    foreach ($pp in @($vi.parts)) { foreach ($ap in @($pp.AccessPaths)) { $aps += [string]$ap } }
    $o.accesspaths = @($aps)
    foreach ($ap in @($aps)) { if ($ap -like '\\?\Volume{*') { $o.volume_guid = $ap; $o.has_guid = $true; break } }
    $mo = Set-AcceptMountPoint $vi $letter
    $o.attempts = @($mo.attempts)
    $o.mounted_via = [string]$mo.mounted_via
    # ① 盘符设备本身：能否打开、是否「已挂载」
    $devLetter = ('\\.\' + $letter + ':')
    $ov = [StfsVol]::OpenVol($devLetter)
    $o.open_vol = @{ ok = ([int]$ov[0] -eq 1); last = [int]$ov[1] }
    $im = [StfsVol]::IsVolMounted($devLetter)
    $o.is_mounted_letter = @{ ok = ([int]$im[0] -eq 1); last = [int]$im[1] }
    $en = [StfsVol]::EnumDir($o.mp)
    $o.enum_letter = @{ ok = ([int]$en[0] -eq 1); last = [int]$en[1] }
    # ② 有 Volume GUID 时在卷设备正门上问同一个问题
    if ($o.has_guid) {
      $gp = $o.volume_guid
      if (-not $gp.EndsWith('\')) { $gp = $gp + '\' }
      $ig = [StfsVol]::IsVolMounted($gp)
      $o.is_mounted_guid = @{ ok = ([int]$ig[0] -eq 1); last = [int]$ig[1] }
    }
    # ★task-28（卷诞生条件改轴）：层① 到达通道证据块。层②（Get-Partition.AccessPaths /
    #   Get-Volume）对 0x7F 是平台边界（volmgr 只为 IsRecognizedPartition 白名单建卷设备），
    #   所以「不出现在 AccessPaths」是**预期**，不能当通过条件；真正要证明的是下面四条。
    $l1 = @{ guid = [string]$o.volume_guid
             guid_open_ok = $false; guid_open_last = -1
             letter = $letter
             dos_open_ok = [bool]$o.open_vol.ok; dos_open_last = [int]$o.open_vol.last
             fsctl_mounted_ok = [bool]$o.is_mounted_letter.ok
             fsctl_mounted_last = [int]$o.is_mounted_letter.last
             query_points_rc = -1; query_points_guid = ''
             query_points_note = 'not-implemented: 需 DeviceIoControl(IOCTL_MOUNTMGR_QUERY_POINTS=0x6D0014) 于 \\.\MountPointManager（下一批 Agent 实现）'
             accesspaths = @($o.accesspaths)
             accesspaths_seen = [bool](@($o.accesspaths | Where-Object { $_ -is [string] -and $_.StartsWith('\\?\Volume{') }).Count -ge 1) }
    if ($o.has_guid) {
      $g2 = [string]$o.volume_guid
      if (-not $g2.EndsWith('\')) { $g2 = $g2 + '\' }
      try {
        $go = [StfsVol]::OpenVol($g2)
        $l1.guid_open_ok = ([int]$go[0] -eq 1)
        $l1.guid_open_last = [int]$go[1]
      } catch { $l1.guid_open_last = -2 }
    }
    $o.layer1 = $l1
    # ③ 驱动 diag 全量快照 + 缺失键（MountVolIrp/MountVolRc 为驱动侧待补）
    $d = Diag $KD
    $o.diag = $d
    $o.diag_missing = @(Get-DiagMissing $d @('MountVolIrp', 'MountVolRc'))
    try { Remove-PartitionAccessPath -DiskNumber ([int]$vi.disk_number) -PartitionNumber ([int](@($vi.parts)[0].PartitionNumber)) -AccessPath $o.mp -ErrorAction SilentlyContinue } catch { }
  } catch { $o.err = 'probe: ' + $_.Exception.Message }
  for ($t = 0; $t -lt 3; $t++) {
    try { Dismount-DiskImage -ImagePath $imgPath -ErrorAction Stop | Out-Null; $o.released = $true; break }
    catch { $o.release_err = [string]$_.Exception.Message; Start-Sleep -Seconds 2 }
  }
  return $o
}
function Invoke-KernelVolumeProbe([long]$pOff, [long]$pSize, [int]$diskNumber) {
  # ★task-31（DISCRIMINATE.md 第 1 步，**决定性观测**）：内核里到底有没有一块卷设备，其
  #   extent 正好落在**我们的分区**上？\Device\HarddiskVolumeN 只由内核卷管理器创建；
  #   用 IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS 逐个问 extent，与 (PartitionOffset, PartitionSize)
  #   **精确相等**的那一个，就是"我们的卷在内核里存不存在"。
  #   **不许**拿 Get-Volume/Get-Partition 顶替 —— 那正是本步要绕开的用户态视图。
  #   三态：present（匹配到）/ absent（枚举成功但没有我们的）/ unknown（全失败 ⇒ 不可判）。
  $o = @{ state = 'unknown'; matched = $false; part_offset = $pOff; part_size = $pSize
          disk = $diskNumber; volumes = @(); ok_n = 0; open_fail = 0; ioctl_fail = 0
          other = 0; err = ''; ioctl = '0x00560000' }
  if ($pOff -le 0 -or $pSize -le 0) { $o.err = 'partition-geometry-unavailable'; return $o }
  $code = @'
using System;
using System.Runtime.InteropServices;
public static class StfsVolExt {
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
  public static extern IntPtr CreateFileW(string p, uint access, uint share, IntPtr sa,
      uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool DeviceIoControl(IntPtr h, uint code, IntPtr inb, int inl,
      byte[] outb, int outl, out int ret, IntPtr ov);
  [DllImport("kernel32.dll", SetLastError=true)]
  public static extern bool CloseHandle(IntPtr h);
  public static long g_err;
  public static int Probe(string dev, out long off, out long len, out int disk) {
    off = -1; len = -1; disk = -1;
    IntPtr h = CreateFileW(dev, 0x80, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
    if (h == (IntPtr)(-1)) { g_err = Marshal.GetLastWin32Error(); return 1; }
    byte[] buf = new byte[1024]; int ret = 0;
    bool ok = DeviceIoControl(h, 0x00560000, IntPtr.Zero, 0, buf, buf.Length, out ret, IntPtr.Zero);
    g_err = ok ? 0 : Marshal.GetLastWin32Error();
    CloseHandle(h);
    if (!ok) return 2;
    int n = BitConverter.ToInt32(buf, 0);
    if (n < 1) return 3;
    disk = BitConverter.ToInt32(buf, 4);
    off  = BitConverter.ToInt64(buf, 8);
    len  = BitConverter.ToInt64(buf, 16);
    return 0;
  }
}
'@
  try { Add-Type -TypeDefinition $code -ErrorAction Stop } catch {
    if (-not ([System.Management.Automation.PSTypeName]'StfsVolExt').Type) { $o.err = 'add-type: ' + $_.Exception.Message; return $o }
  }
  $rows = @()
  for ($i = 1; $i -le 64; $i++) {
    $dev = '\\.\GLOBALROOT\Device\HarddiskVolume' + $i
    $off = [long]0; $len = [long]0; $dn2 = -1
    $r = -1
    try { $r = [StfsVolExt]::Probe($dev, [ref]$off, [ref]$len, [ref]$dn2) } catch { $r = -4 }
    if ($r -eq 0) { $o.ok_n++ } elseif ($r -eq 1) { $o.open_fail++ } elseif ($r -eq 2) { $o.ioctl_fail++ } else { $o.other++ }
    if ($r -eq 0) { $rows += @{ vol = $i; disk = $dn2; start = $off; length = $len } }
  }
  $o.volumes = @($rows)
  $hit = @($rows | Where-Object { $_.disk -eq $diskNumber -and $_.start -eq $pOff -and $_.length -eq $pSize })
  if ($hit.Count -ge 1) {
    $o.state = 'present'; $o.matched = $true; $o.matched_vol = $hit[0].vol
  } elseif ($o.ok_n -ge 1) {
    $o.state = 'absent'
  } else {
    $o.state = 'unknown'
    $o.err = ('all-probes-failed: open=' + $o.open_fail + ' ioctl=' + $o.ioctl_fail + ' other=' + $o.other)
  }
  return $o
}
function Invoke-ClaimProbe([string]$imgPath, [string]$letter, [string]$shape) {
  # A/B 对照实验（0x7F 能否被 MountMgr 认领）：挂载 → 三张表原文 → AccessPaths 原值 →
  # 正确参数集认领 → 再 dump 三张表 + 枚举 → 卸载（失败重试并留现场）。
  $o = @{ shape = $shape; image = $imgPath; mounted = $false; disk_number = -1; err = '';
          getdisk = ''; getpart = ''; getvol = ''; accesspaths = @(); has_guid = $false;
          attempts = @(); mounted_via = ''; mp = ($letter + ':\');
          getdisk_after = ''; getpart_after = ''; getvol_after = ''; vol_total = -1; vol_mine = -1; vol_mine_after = -1;
          letter_open = $false; enum_ok = $false; enum_n = 0; released = $false; release_err = '';
          letters_before = @(); letters_after = @(); new_letters = @(); new_letter_ok = $false;
          mountvol_chars = -1; mountvol_truncated = $false; mountvol_skipped = 0;
          win32vol_chars = -1; win32vol_truncated = $false }
  try {
  try { $o.letters_before = @([IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name }) } catch { }
    $mi = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',("Mount-DiskImage -ImagePath '" + $imgPath + "' -ErrorAction Stop | Out-String")) 60000
    if ([bool]$mi.to -or [int]$mi.rc -ne 0) { $o.err = 'Mount-DiskImage bounded rc=' + $mi.rc + ' to=' + $mi.to; return $o }
    $o.mounted = $true
  } catch { $o.err = 'Mount-DiskImage: ' + $_.Exception.Message; return $o }
  try {
    HB ('claim ' + $shape + ' Get-AcceptVolume begin')
    $vi = Get-AcceptVolumeBounded $imgPath 30000
    HB ('claim ' + $shape + ' Get-AcceptVolume end disk=' + $vi.disk_number + ' parts=' + $vi.partition_count + ' rc=' + $vi.rc + ' to=' + $vi.timed_out)
    if (-not $vi.ok) { throw ('bounded Get-AcceptVolume failed: ' + [string]$vi.err) }
    $o.disk_number = [int]$vi.disk_number
    # 三张表**按目标盘收窄**（全量表会被 4000 字符截断，正好切掉 disk 1 ⇒ 证据失效）。
    $dn = [int]$vi.disk_number
    try { $o.getdisk = Clip ((Get-Disk -Number $dn -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getdisk = 'ERR: ' + $_.Exception.Message }
    try { $o.getpart = Clip ((Get-Partition -DiskNumber $dn -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { $o.getpart = 'ERR: ' + $_.Exception.Message }
    try {
      $vols = @(Get-Volume -ErrorAction Stop)
      $mine = @()
      try { $mine = @($vi.parts | Get-Volume -ErrorAction Stop) } catch { $mine = @() }
      $vtxt = ($vols | Format-Table -AutoSize DriveLetter, FileSystemLabel, FileSystem, DriveType, HealthStatus, Size | Out-String)
      $vtxt += "`n-- 本盘分区关联的卷（Get-Partition | Get-Volume）--`n"
      $vtxt += (($mine | Format-List * | Out-String))
      $o.getvol = Clip $vtxt 4000
      $o.vol_total = [int]$vols.Count
      $o.vol_mine = [int]$mine.Count
    } catch { $o.getvol = 'ERR: ' + $_.Exception.Message }
    $aps = @()
    foreach ($pp in @($vi.parts)) { foreach ($ap in @($pp.AccessPaths)) { $aps += [string]$ap } }
    $o.accesspaths = @($aps)
    $o.has_guid = [bool](@($aps | Where-Object { $_ -like '\\?\Volume*' }).Count -ge 1)
    $mo = Set-AcceptMountPoint $vi $letter
    $o.attempts = @($mo.attempts)
    $o.mounted_via = [string]$mo.mounted_via
    try { $o.getdisk_after = Clip ((Get-Disk -Number $dn -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { }
    try { $o.getpart_after = Clip ((Get-Partition -DiskNumber $dn -ErrorAction Stop | Format-List * | Out-String)) 4000 } catch { }
    try {
      $mineA = @()
      try { $mineA = @($vi.parts | Get-Volume -ErrorAction Stop) } catch { $mineA = @() }
      $o.getvol_after = Clip (((($mineA | Format-List * | Out-String)) + "`n-- 全部卷 --`n" + ((Get-Volume -ErrorAction SilentlyContinue | Format-Table -AutoSize DriveLetter, FileSystem, DriveType, HealthStatus, Size | Out-String)))) 4000
      $o.vol_mine_after = [int]$mineA.Count
    } catch { }
    # ★ 卷对象的**全量**旁证：Storage 的 Get-Volume 会滤掉"隐藏/未识别"卷，
    #   而 Win32_Volume（CIM）与 mountvol 会如实列出所有 \\??\\Volume{GUID} —— 用来区分
    #   「系统里根本没有这个卷」与「有卷但 WMI 视图滤掉了它」。
    try {
      $w32o = ClipEvidence ((Get-CimInstance Win32_Volume -ErrorAction Stop | Format-Table -AutoSize DriveLetter, Label, FileSystem, DriveType, DeviceID | Out-String)) 3000
      $o.win32vol = $w32o.text; $o.win32vol_chars = $w32o.raw_len; $o.win32vol_truncated = $w32o.truncated
    } catch { $o.win32vol = 'ERR: ' + $_.Exception.Message; $o.win32vol_chars = -1; $o.win32vol_truncated = $true }
    try {
      # ★task-15：跳过 mountvol 的用法横幅，从第一个 \?\Volume{ 开始取；上限 8000（每卷约 70 字，够几十卷）。
      $mvo = ClipEvidence ((& mountvol.exe 2>&1 | Out-String)) 8000 '\?\Volume{'
      $o.mountvol = $mvo.text; $o.mountvol_chars = $mvo.raw_len
      $o.mountvol_truncated = $mvo.truncated; $o.mountvol_skipped = $mvo.skipped
    } catch { $o.mountvol = 'ERR: ' + $_.Exception.Message; $o.mountvol_chars = -1; $o.mountvol_truncated = $true; $o.mountvol_skipped = 0 }
    try { $null = Get-Item -LiteralPath $o.mp -ErrorAction Stop; $o.letter_open = $true } catch { }
    try { $o.enum_n = @([IO.Directory]::GetFileSystemEntries($o.mp)).Count; $o.enum_ok = $true } catch { }
      # 盘符出现后卷可能尚未就绪 ⇒ 最多重试 5 s（不许把"还没就绪"记成"不可用"）
      for ($w = 0; $w -lt 10 -and -not $o.new_letter_ok; $w++) {
        Start-Sleep -Milliseconds 500
        $o.letters_after = @([IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name })
        $o.new_letters = @($o.letters_after | Where-Object { $o.letters_before -notcontains $_ })
        foreach ($nl0 in $o.new_letters) {
          try {
            $n3 = @([IO.Directory]::GetFileSystemEntries($nl0)).Count
            $o.new_letter_ok = $true; $o.new_letter_n = $n3; $o.mp = $nl0; $o.letter_open = $true
            break
          } catch { $o.new_letter_err = [string]$_.Exception.Message }
        }
        if ($o.new_letter_ok) { break }
      }
    # ★ 不预设字母：盘符由 MountMgr 分配（IOCTL_MOUNTMGR_NEXT_DRIVE_LETTER），
    #   所以按"挂载前后盘符集合之差"取本卷字母，并真的枚举一次。
    try {
      $o.letters_after = @([IO.DriveInfo]::GetDrives() | ForEach-Object { $_.Name })
      $o.new_letters = @($o.letters_after | Where-Object { $o.letters_before -notcontains $_ })
      foreach ($nl in $o.new_letters) {
        try {
          $n2 = @([IO.Directory]::GetFileSystemEntries($nl)).Count
          $o.new_letter_ok = $true; $o.new_letter_n = $n2; $o.mp = $nl; $o.letter_open = $true
          break
        } catch { }
      }
    } catch { }
    try { Remove-PartitionAccessPath -DiskNumber ([int]$vi.disk_number) -PartitionNumber ([int](@($vi.parts)[0].PartitionNumber)) -AccessPath $o.mp -ErrorAction SilentlyContinue } catch { }
  } catch { $o.err = 'probe: ' + $_.Exception.Message }
  for ($t = 0; $t -lt 3; $t++) {
    try { Dismount-DiskImage -ImagePath $imgPath -ErrorAction Stop | Out-Null; $o.released = $true; break }
    catch { $o.release_err = [string]$_.Exception.Message; Start-Sleep -Seconds 2 }
  }
  return $o
}
function W([string]$m) {
  # ★分阶段状态：p* 日志同时 POST /hb-stage（限速 2s）⇒ 挂死时宿主能看到最后一步，而不是只有心跳停止。
  try {
    if ($m -match '^p[0-9]') {
      $nowStage = [DateTime]::UtcNow
      if (($m -match '^p5\.1\.') -or (-not $script:lastStageAt) -or (($nowStage - $script:lastStageAt).TotalSeconds -ge 2)) {
        $script:lastStageAt = $nowStage
        $shortStage = $m.Substring(0, [Math]::Min(180, $m.Length))
        & curl.exe -s -m 3 -X POST --data-binary ('stage=' + $shortStage) ($H + '/hb-stage') | Out-Null
      }
    }
  } catch { }  for ($i = 0; $i -lt 3; $i++) {
    try { (('[' + $script:tag + '#' + $PID + '] ' + $m) | Out-String).Trim() | Out-File -FilePath $LOG -Append -Encoding utf8; return } catch { Start-Sleep -Milliseconds 200 }
  }
}
function Uplog([switch]$withPid) {
  # ★B6-80-run56：**节流**。此前每次 HB/HBN 都 Uplog，而 Uplog 是 `curl -m 60` **× 2 次**（最多 120 s）。
  #   p5.1 的五次服务心跳累计可达 10 分钟，表现就是「卡住不动」——run55 #4944 停在 `p5.1 q=stfsx` 即由此，
  #   并非进程死亡。日志上传是观测手段，绝不能拖慢主流程 ⇒ 最短间隔 15 s。
  $nowAt = Get-Date
  if (-not $script:uplogAt) { $script:uplogAt = [datetime]::MinValue }
  if (((($nowAt) - $script:uplogAt).TotalSeconds -lt 15)) { return }
  $script:uplogAt = $nowAt
  if (Test-Path $LOG) {
    $n = 'drv-write-e2e-log'
    if ($withPid) { $n = $n + '-' + $PID }   # 每实例一份日志：并行实例不互相覆盖（可观测性，不参与判定）
    for ($j = 0; $j -lt 2; $j++) { & curl.exe -s -m 60 -X POST --data-binary "@$LOG" (($script:HOST_URL + '/report/') + $n) | Out-Null; if ($LASTEXITCODE -eq 0) { break }; Start-Sleep -Seconds 3 }
  }
}
# ---- 通道 D（RO 版第㉑-㉖轮唯一验证过的特权路径）----
#  任务宿主令牌被削减（缺 SeManageVolumePrivilege，第六/七/八/九轮 whoami 双真值坐实），
#  且 secedit 授权 + 自举重启后令牌仍不刷新（w#1108 现场）。RO 版 66/0 的实际路径：
#  fire（受限令牌）→ 复制 winlogon（开机完整 SYSTEM 令牌）→ WT 建 worker 副本 → 落标记交棒。
#  worker 副本整个主流程都在完整令牌里跑 ⇒ Mount-DiskImage/Dismount-DiskImage 直接可用。
$script:tag = 'fire'
if ($args -contains 'worker') { $script:tag = 'W' }
elseif ($env:STFS_DETACHED -eq '1') { $script:tag = 'W' }   # 第十一轮实测 $args 可能没到位 ⇒ 环境变量兜底
try {
  # 令牌真值兜底：winlogon 完整令牌副本才有 SeManageVolumePrivilege（第十二轮：cmd 包装层把 powershell 吞了，
  # 参数/环境变量都没到位；令牌是唯一可靠的身份判据）
  $wpv = (& whoami.exe /priv 2>$null) -join "`n"
  if ($wpv -match 'SeManageVolume') { $script:tag = 'W' }
} catch { }
# 无条件落真值：worker 副本到底以什么身份启动（tag/$args/环境变量/pid/脚本路径）——不依赖任何分支判定
try {
  ('boot ' + (Get-Date).ToString('HH:mm:ss') + ' pid=' + $PID + ' tag=' + $script:tag + ' args=[' + ($args -join '|') + '] STFS_DETACHED=' + $env:STFS_DETACHED + ' cmd=' + $PSCommandPath) | Out-File -FilePath ("$DIR\worker_boot_" + $PID + '.txt') -Encoding utf8
} catch { }
# Copy to the stable child path only after acquiring the pipeline lock below.
# ★B6-52-run29：worker 全局 trap —— 未处理异常落盘，区分「进程被外部终止」与「脚本自身崩溃」。
#   run28 取证：detach k=0 完成后、p5.3 装载前的几秒内 worker 与看门狗再次同时消失（wd 停在 up=93），
#   无任何异常行；若 trap.txt 有内容即脚本崩溃，若为空且接管 alive=False 即被外部 TerminateProcess。
$script:wErr = $null
trap { try { $script:wErr = $_.Exception.Message; ("[TRAP " + (Get-Date).ToString('HH:mm:ss') + "] " + $_.Exception.Message) | Out-File -FilePath "$DIR\trap.txt" -Append -Encoding utf8 } catch { } }

# ★B6-53-run30：fire 每次启动先把上一实例残留的 trap.txt 打进日志（trap.txt 在 guest 内，宿主拿不到）
if ($script:tag -ne 'W') {
  # Each VM snapshot can retain the previous append-only log.  Clear it before
  # the new fire/worker handoff so host UI gates cannot match stale heartbeats.
  try { if (Test-Path $LOG) { Remove-Item -LiteralPath $LOG -Force -ErrorAction SilentlyContinue } } catch { }
  try { if (Test-Path "$DIR\trap.txt") { $tc = Get-Content "$DIR\trap.txt" -Raw; W ('trap.txt 残留：' + $tc) } } catch { }
}
# Acknowledgement identifies this exact live child, not worker_start.txt.
$script:launchRole = if ($args -contains 'firehost') { 'firehost' } elseif ($args -contains 'worker') { 'worker' } else { 'fire' }
$script:launchNonce = if ($args.Count -ge 2) { [string]$args[1] } else { '' }
try { Write-AgentHandoff $DIR $script:launchRole $script:launchNonce } catch { W ('handoff write failed: ' + $_.Exception.Message) }
function Trail([string]$m) {
  try {
    $script:trail += ((Get-Date).ToString('HH:mm:ss') + ' pid=' + $PID + ' ' + $m)
    if ($script:trail.Count -gt 24) { $script:trail = @($script:trail[($script:trail.Count - 24)..($script:trail.Count - 1)]) }
  } catch { }
}
function Post([string]$name, [string]$body) {
  try {
    $f = "$DIR\post-$PID.txt"
    [string]$body | Out-File -FilePath $f -Encoding utf8
    & curl.exe -s -m 30 -X POST --data-binary "@$f" (($script:HOST_URL + '/report/') + $name) | Out-Null
  } catch { }
}
function Hash([string]$f) {
  try {
    if (Test-Path $f) { return (Get-FileHash -LiteralPath $f -Algorithm SHA256).Hash.ToLower() } else { return $null }
  } catch { return $null }
}
function HashShared([string]$f) {
  try {
    $fs = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    $sha = [Security.Cryptography.SHA256]::Create()
    $h = [BitConverter]::ToString($sha.ComputeHash($fs)).Replace('-', '').ToLower()
    $fs.Close(); return $h
  } catch { return $null }
}
# ★B6-85：从「第二块只读虚拟盘」（宿主把已生成好的 medium.vhd 以 raw 只读方式挂进来）直接复制，
#   绕开 slirp 网络下载 152 MB 的固有开销（实测 15~20 分钟/轮）。
#   安全性：① 只读打开；② 只有长度精确等于期望值才读；③ 复制后必须 sha256 与清单逐字节一致才采用。
function CopyFromLocalDisk([string]$dst, [long]$expectBytes, [string]$expectSha) {
  # Query disk inventory first; never probe arbitrary PhysicalDrive numbers because an
  # unopened system disk can block the worker indefinitely while PnP settles.
  $ids = @()
  try { $ids = @(Get-CimInstance Win32_DiskDrive -ErrorAction Stop | Where-Object { [long]$_.Size -eq $expectBytes } | ForEach-Object { [int]$_.Index }) } catch { }
  foreach ($n in $ids) {
    HB ('localdisk try n=' + $n)
    $dev = '\\.\PhysicalDrive' + $n
    $fs = $null
    try {
      $fs = [IO.File]::Open($dev, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
      HB ('localdisk opened n=' + $n + ' len=' + $fs.Length)
      if ($fs.Length -ne $expectBytes) { $fs.Close(); $fs = $null; continue }
      $out = [IO.File]::Create($dst)
      try {
        $buf = New-Object byte[] 1048576
        while (($r = $fs.Read($buf, 0, $buf.Length)) -gt 0) { $out.Write($buf, 0, $r) }
      } finally { $out.Close() }
      $fs.Close(); $fs = $null
      if ((Hash $dst) -eq $expectSha) { return $n }
    } catch { if ($null -ne $fs) { try { $fs.Close() } catch { } } }
  }
  return 0
}
# ★B6-91-run72：**DiagSnap 必须在全局定义**。
#   run71 硬证据：worker #4652 停在 `p5.4 ro sig` 的 HB 之后、`DiagSnap` 调用之前 ——
#   而那两点之间正是上一版**在 while 循环内部**写的 `function DiagSnap {...}` 定义块。
#   移到全局函数区（与 Hash/HashShared 同处）后即可正常调用。
function DiagSnap([string]$tag) {
  try {
    $dk = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
    # Reuse bounded reg.exe path; Registry provider can hang while the FSD is mounting.
    $d = Diag $dk
    if ($d.Count -gt 0) {
      $pairs = @()
      foreach ($key in @($d.Keys)) { $pairs += ($key + '=' + $d[$key]) }
      HB ('diag ' + $tag + ' ' + ($pairs -join ','))
    } elseif ($script:lastDiagErr) {
      HB ('diag ' + $tag + ' read fail: ' + $script:lastDiagErr)
    } else {
      HB ('diag ' + $tag + ' (key absent)')
    }
  } catch { HB ('diag ' + $tag + ' read fail: ' + $_.Exception.Message) }
}
function HashSharedNorm([string]$f) {
  # ★P5（只增）：与宿主 norm_sha() 同构 —— 整文件读入、把磁盘签名位 440..443 归零、再算 sha256（小写）。
  #   用途：让「探针后介质零变化」这条事实锚在**宿主算出的**基线上，而不是访客自己比自己。
  #   打开参数与 HashShared 一致（挂载期间磁介被 VHD 驱动占用）；任何异常返回 $null ⇒ 宿主判红。
  try {
    $fs = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    $ms = New-Object IO.MemoryStream
    $fs.CopyTo($ms)
    $fs.Close()
    $b = $ms.ToArray()
    $ms.Close()
    if ($b.Length -ge 444) { $b[440] = 0; $b[441] = 0; $b[442] = 0; $b[443] = 0 }
    $sha = [Security.Cryptography.SHA256]::Create()
    return ([BitConverter]::ToString($sha.ComputeHash($b)).Replace('-', '').ToLower())
  } catch { return $null }
}
function Quote([string]$s) { if (($s -match '\s') -or $s.Contains('"')) { return '"' + ($s -replace '"', '\"') + '"' }; return $s }
function RunCap($exe, [string[]]$argv, [int]$ms) {
  $to = $false; $o = $null; $e = $null; $rc = -1; $exited = $false
  $resolvedExe = [string]$exe
  # Never resolve a bare native command through the worker CWD/PATH: the worker may
  # temporarily be executing on a StFS volume whose provider is the subject under test.
  if ($resolvedExe -notmatch '[\\/]') {
    $resolvedExe = Join-Path $env:SystemRoot ('System32\' + $resolvedExe)
  }
  $swRun = [Diagnostics.Stopwatch]::StartNew()
  try {
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $resolvedExe; $psi.UseShellExecute = $false
    # Keep child creation off a mounted StFS current directory. After RW mount,
    # resolving the inherited working directory can re-enter the FSD before the
    # bounded runner starts; an absolute system directory makes it truly bounded.
    $psi.WorkingDirectory = $env:SystemRoot
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $q = @()
    foreach ($a in $argv) { $q += Quote $a }
    $psi.Arguments = ($q -join ' ')
    $pr = New-Object Diagnostics.Process
    $pr.StartInfo = $psi
    if (-not $pr.Start()) { return @{ rc = -2; out = 'start failed'; to = $false; exe = $resolvedExe; elapsed_ms = [int]$swRun.ElapsedMilliseconds; hung = $false } }
    # Start asynchronous drains before polling.  A child that fills either redirected
    # pipe must not block the worker while the hard deadline is being enforced.
    $soT = $null; $seT = $null
    try { $soT = $pr.StandardOutput.ReadToEndAsync() } catch { }
    try { $seT = $pr.StandardError.ReadToEndAsync() } catch { }
    $deadline = [DateTime]::UtcNow.AddMilliseconds($ms)
    while ([DateTime]::UtcNow -lt $deadline) {
      try { if ($pr.HasExited) { $exited = $true; break } } catch { $exited = $true; break }
      Start-Sleep -Milliseconds 50
    }
    if (-not $exited) {
      # Do not call Process.Kill(): a target blocked below the filesystem stack can
      # make TerminateProcess itself stall the worker.  Spawn an absolute taskkill
      # without waiting; any stuck killer is isolated from this worker.
      $to = $true
      try {
        $tsi = New-Object Diagnostics.ProcessStartInfo
        $tsi.FileName = Join-Path $env:SystemRoot 'System32\taskkill.exe'
        $tsi.Arguments = '/T /F /PID ' + [string]$pr.Id
        $tsi.UseShellExecute = $false; $tsi.CreateNoWindow = $true
        [void][Diagnostics.Process]::Start($tsi)
      } catch { }
    }
    # Give both async drains a short bounded chance to reach EOF after exit/kill.
    # A timeout is an observation, not the child’s eventual exit status: normalize it
    # to the same 124 contract used by the other bounded runners.
    try { if ($soT -and $soT.Wait(500)) { $o = $soT.Result } } catch { }
    try { if ($seT -and $seT.Wait(500)) { $e = $seT.Result } } catch { }
    if ($to) { $rc = 124 } else { try { $rc = $pr.ExitCode } catch { $rc = -1 } }
  } catch { $e = $_.Exception.Message }
  $swRun.Stop()
  return @{ rc = $rc; out = (($o + $e) | Out-String).Trim(); to = $to; exe = $resolvedExe; elapsed_ms = [int]$swRun.ElapsedMilliseconds; hung = (-not $exited) }
}
# Launch a service-control command without waiting on SCM/device-stack teardown.
# RunCap remains the bounded observer for query/attach operations; this launcher only
# needs to hand the request to a detached child and return immediately.
function StartDetached([string]$exe, [string[]]$argv) {
  $resolvedExe = [string]$exe
  if ($resolvedExe -notmatch '[\/]') { $resolvedExe = Join-Path $env:SystemRoot ('System32\' + $resolvedExe) }
  try {
    $q = @(); foreach ($a in $argv) { $q += Quote $a }
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $resolvedExe; $psi.Arguments = ($q -join ' ')
    $psi.WorkingDirectory = $env:SystemRoot; $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $pr = New-Object Diagnostics.Process
    $pr.StartInfo = $psi
    if (-not $pr.Start()) { return @{ rc = -2; to = $false; pid = 0; err = 'start failed' } }
    return @{ rc = 0; to = $false; pid = $pr.Id; err = '' }
  } catch { return @{ rc = -1; to = $false; pid = 0; err = $_.Exception.Message } }
}
# Wrap PnP operations through cmd.exe so CreateProcess returns before a device-stack
# transition.  Direct Process.Start(pnputil.exe) can block inside PnP while an old
# provider FDO is being torn down; RunCap's deadline cannot cover that launch call.
function RunCapShell([string]$exe, [string[]]$argv, [int]$ms = 30000) {
  $q = @((Quote $exe)); foreach ($a in $argv) { $q += (Quote $a) }
  return RunCap 'cmd.exe' @('/d', '/s', '/c', ($q -join ' ')) $ms
}
function Native([string]$exe, [string[]]$argv, [int]$ms = 30000) { return RunCap $exe $argv $ms }
# ★2026-11-09（run-97 现场）：`pnputil /add-driver /install` 会挂住，而 RunCap 的 60 s 上界**没有生效**
#   （日志只有 begin、没有 end，也没有 to=True）。这里给"装驱动"这一步一个真正硬的墙钟上界：
#   输出重定向到文件（不占管道）、到点 `Stop-Process -Force`、结果如实记 timed_out。
function RunFileBounded([string]$exe, [string[]]$argv, [int]$ms = 90000) {
  $log = Join-Path $DIR ('rb-' + [Guid]::NewGuid().ToString('N').Substring(0,8) + '.log')
  try {
    $argLine = (($argv | ForEach-Object { Quote ([string]$_) }) -join ' ')
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $exe; $psi.Arguments = $argLine
    $psi.UseShellExecute = $false; $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    $pr = [Diagnostics.Process]::Start($psi)
    $soBuf = New-Object Text.StringBuilder; $seBuf = New-Object Text.StringBuilder
    $soTask = $pr.StandardOutput.ReadToEndAsync(); $seTask = $pr.StandardError.ReadToEndAsync()
    $to = $false
    if (-not $pr.WaitForExit($ms)) {
      $to = $true
      try { $pr.Kill() } catch { }
      try { [void]$pr.WaitForExit(5000) } catch { }
    }
    try { [void]$soBuf.Append($soTask.Result) } catch { }
    try { [void]$seBuf.Append($seTask.Result) } catch { }
    $txt = ([string]$soBuf + [string]$seBuf)
    try { $txt | Out-File -FilePath $log -Encoding utf8 } catch { }
    # ★task-21：超时记 rc=-1，而"压根没跑"的占位码也是 -1 —— 同形。这里显式给出 state，
    #   让报告/判据能区分三态：timeout（跑了但超时）/ exit（真退出，rc 是真实错误码）。
    #   "not-run" 由调用方保留 rc=-1 且不设 to 表达（判据侧统一口径见 bounded_rc_state）。
    return @{ rc = $(if ($to) { -1 } else { [int]$pr.ExitCode }); out = @($txt); to = $to; state = $(if ($to) { 'timeout' } else { 'exit' }); err = '' }
  } catch {
    return @{ rc = -2; out = @(); to = $false; err = $_.Exception.Message }
  }
}
function Diag([string]$k) {
  $script:lastDiagErr = ''
  $o = @{}
  $sub = [string]$k
  $sub = $sub -replace '^(?i)HKLM:', ''
  $sub = $sub -replace '^(?i)HKEY_LOCAL_MACHINE:', ''
  $sub = $sub -replace '^(?i)HKLM\\', ''
  $sub = $sub -replace '^(?i)HKEY_LOCAL_MACHINE\\', ''
  $sub = $sub -replace '^\\+', ''
  # ★2026-11-07 现场修（run-05 的致命失明）：原实现只走"子进程 cmd + 文件重定向"一条路，
  #   而本轮该路**每次都抛** `read-failed: RuntimeException`（消息为空、类型名也无从加细）
  #   ⇒ diag 恒为 {} ⇒ 设备索引 -1、Mounted 无法证实 ⇒ 宿主 123 条红。
  #   改为双路径：**默认**用 .NET 注册表 API 直读（无子进程、无管道、无 ShellExecute，
  #   不受会话/令牌/Job 影响）；直读失败才回退到原来的文件重定向子进程。用 diag_src 标明走了哪条。
  try {
    $regKey = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($sub)
    if ($null -eq $regKey) { $script:lastDiagErr = 'inproc-key-missing'; }
    else {
      try {
        foreach ($vn in $regKey.GetValueNames()) {
          $val = $regKey.GetValue($vn)
          if ($null -eq $val) { continue }
          if (($val -is [int]) -or ($val -is [long]) -or ($val -is [int64]) -or ($val -is [uint32])) { $o[$vn] = [int64]$val }
          elseif ($val -is [string]) { $o[$vn] = $val }
          elseif ($val -is [byte[]]) { $o[$vn] = ([BitConverter]::ToString($val) -replace '-', '') }
          else { $o[$vn] = [string]$val }
        }
      } finally { try { $regKey.Close() } catch { } }
    }
    if ($o.Count -gt 0) { $o['diag_src'] = 'inproc'; return $o }
  } catch { $script:lastDiagErr = ('inproc-failed: ' + $_.Exception.GetType().Name + ': ' + [string]$_.Exception.Message) }
  # ---- 回退路径：子进程 + 文件重定向（原实现；ShellExecute 改为 CreateNoWindow 直启）----
  $tmp = $null
  try {
    $rk = ([string]$k) -replace '^HKLM:', 'HKLM'
    $tempDir = if ($env:TEMP) { $env:TEMP } else { $DIR }
    $tmp = Join-Path $tempDir ('stfs-diag-' + $PID + '-' + [guid]::NewGuid().ToString('N') + '.txt')
    $comspec = if ($env:ComSpec) { $env:ComSpec } else { (Join-Path $env:SystemRoot 'System32\cmd.exe') }
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $comspec
    $psi.Arguments = '/d /c reg.exe query "' + $rk + '" > "' + $tmp + '" 2>&1'
    $psi.WorkingDirectory = $env:SystemRoot
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $pr = New-Object Diagnostics.Process
    $pr.StartInfo = $psi
    try { if (-not $pr.Start()) { $script:lastDiagErr = 'reg-start-failed'; return $o } }
    catch { $script:lastDiagErr = ('reg-start-threw: ' + $_.Exception.GetType().Name + ': ' + [string]$_.Exception.Message); return $o }
    $deadline = [DateTime]::UtcNow.AddSeconds(2)
    $done = $false
    while ([DateTime]::UtcNow -lt $deadline) {
      try { if ($pr.HasExited) { $done = $true; break } } catch { $done = $true; break }
      Start-Sleep -Milliseconds 50
    }
    if (-not $done) {
      try { $tsi = New-Object Diagnostics.ProcessStartInfo; $tsi.FileName = (Join-Path $env:SystemRoot 'System32\taskkill.exe'); $tsi.Arguments = '/T /F /PID ' + [string]$pr.Id; $tsi.UseShellExecute = $false; $tsi.CreateNoWindow = $true; [void][Diagnostics.Process]::Start($tsi) } catch { }
      $script:lastDiagErr = 'reg-timeout'; return $o
    }
    $rout = if (Test-Path -LiteralPath $tmp) { Get-Content -LiteralPath $tmp -Raw -ErrorAction Stop } else { '' }
    if (-not $rout) { $script:lastDiagErr = 'reg-empty'; return $o }
    foreach ($ln in @(([string]$rout) -split "`r?`n")) {
      $m = [regex]::Match($ln, '^\s{2,}(\S+)\s+REG_(DWORD|QWORD|SZ)\s+(.+?)\s*$')
      if (-not $m.Success) { continue }
      $name = $m.Groups[1].Value; $val = $m.Groups[3].Value.Trim()
      if ($val -match '^0x[0-9a-fA-F]+$') { try { $o[$name] = [Convert]::ToInt64($val.Substring(2), 16); continue } catch { } }
      if ($val -match '^-?[0-9]+$') { try { $o[$name] = [int64]$val; continue } catch { } }
      $o[$name] = $val
    }
    if ($o.Count -eq 0) { $script:lastDiagErr = 'reg-no-values' } else { $o['diag_src'] = 'child' }
  } catch { $script:lastDiagErr = ('read-failed: ' + $_.Exception.GetType().Name + ': ' + [string]$_.Exception.Message) }
  finally { if ($tmp) { try { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } catch { } } }
  return $o
}
function HRFROMWIN32([int]$w) {
  if ($w -eq 0) { return 0 }
  $v = 0x80070000L -bor ($w -band 0xFFFF)
  if ($v -ge 0x80000000L) { $v = $v - 0x100000000L }
  return [int]$v
}
function Dp([string[]]$lines) {
  $f = "$DIR\dp.txt"
  $lines | Out-File -FilePath $f -Encoding ascii
  # ★第⑴轮：diskpart 必须有硬上界（60 s）——卷被卡住时它就是第一个永不返回的进程。
  return Native "diskpart.exe" @("/s", $f) 20000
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
    HB 'DpTask Start 已发出'
  } catch { }
  $txt = ""; $rc = $null
  for ($i = 0; $i -lt 8; $i++) {
    Start-Sleep -Milliseconds 2500
    if (Test-Path $outf) {
      $txt = (Get-Content $outf -Raw)
      if ($txt -match "rc=(-?\d+)") { $rc = [int]$Matches[1]; break }
    }
  }
  HB ('DpTask 轮询结束 rc=' + $rc)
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
function TaskWhoami() {
  # Do not launch a second whoami child here: this guest's process-creation path has
  # hung despite RunCap's bound.  The current-process token above is authoritative;
  # leave this optional channel explicitly unprobed rather than inventing evidence.
  return 'unprobed (current-process token is authoritative)'
}
# ---- PrivRun：经 StfsPriv（winlogon 完整令牌）跑一条命令，输出/rc 落 priv_<tag>.out 轮询取回。
#     与 DpTask 同构，但宿主不是计划任务（RO 版实证其零产出），而是复制令牌的子进程。
function PrivRun([string]$cmdline, [string]$tag, [int]$rounds = 24) {
  if ($null -eq ('StfsPriv' -as [type])) {
    try { Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop | Out-Null }
    catch { W ('priv<' + $tag + '> Add-Type 失败：' + $_.Exception.Message); return @{ rc = -3; out = 'Add-Type 失败'; to = $false } }
  }
  $sl = Native 'sc.exe' @('start', 'seclogon') 30000
  W ('priv<' + $tag + '> seclogon rc=' + $sl.rc + ' out=' + (Clip $sl.out 120))
  $outf = "$DIR\priv_$tag.out"; $cf = "$DIR\priv_$tag.cmd"
  @($cmdline, ('echo rc=%errorlevel% >> ' + $outf)) | Out-File -FilePath $cf -Encoding ascii
  if (Test-Path $outf) { Remove-Item $outf -Force }
  $sp = [StfsPriv]::Spawn(('cmd.exe /c "' + $cf + '"'))
  W ('priv<' + $tag + '> spawn=' + $sp)
  $txt = ''; $rc = $null
  for ($i = 0; $i -lt $rounds; $i++) {
    Start-Sleep -Milliseconds 2500
    if (Test-Path $outf) { $txt = Get-Content $outf -Raw; if ($txt -match 'rc=(-?\d+)') { $rc = [int]$Matches[1]; break } }
  }
  if ($null -eq $rc) { return @{ rc = 124; out = ('priv 超时（' + ($rounds * 5 / 2) + ' s 无结果） || ' + $txt).Trim(); to = $true } }
  return @{ rc = $rc; out = ($txt | Out-String).Trim(); to = $false }
}
function ImgAttached([string]$vhd) { try { return [bool](Get-DiskImage -ImagePath $vhd -ErrorAction Stop).Attached } catch { return $null } }
# ★B6-69-run45：**挂载状态下 in-proc Get-DiskImage 会卡死**（run44 硬证据：attach k=0 rc=0 成功后
#   `detach warmup rc=-1 to=True`，紧接着 DetachVhd 的 in-proc ImgAttached 卡住、worker 与看门狗同停 up=46）。
#   改用**子进程**查询挂载真值（RunCap 60 s 硬上界）：超时或无法解析一律返回 $null，
#   语义与 RO 的 ImgAttached 完全一致（$null = 未知，调用方按放行处理）。
function ImgAttachedSafe([string]$vhd) {
  $r = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("[string]((Get-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop).Attached)")) 60000
  if ($r.to) { return $null }
  $s = ([string]($r.out | Out-String)).Trim()
  if ($s -match "True") { return $true }
  if ($s -match "False") { return $false }
  return $null
}
# ★B6-102：服务状态查询**不再用 Get-Service**（它在 worker 受限身份下出现过卡死/被静默终止 ——
#   B6 死亡层 #13）。统一走 sc.exe query + 硬上界，并把结果归一成 Get-Service 的字符串口径，
#   这样调用点（caps / p5 / p6.0）判据字段不变。失败一律回 '(读不到)'，绝不编状态。
function SvcState([string]$n) {
  W ('SvcState 进入 ' + $n)
  $q = RunCap 'sc.exe' @('query', $n) 20000
  W ('SvcState sc 返回 ' + $n + ' rc=' + $q.rc + ' to=' + $q.to)
  if ($q.to) { return '(超时)' }
  $txt = ([string](($q.out | Out-String)))
  if ($txt -match 'RUNNING') { return 'Running' }
  if ($txt -match 'STOP_PENDING') { return 'StopPending' }
  if ($txt -match 'START_PENDING') { return 'StartPending' }
  if ($txt -match 'STOPPED') { return 'Stopped' }
  return '(读不到)'
}
function Clip([string]$s, [int]$n) { $t = ($s | Out-String).Trim(); if ($t.Length -gt $n) { return $t.Substring(0, $n) + '…(截断)' }; return $t }
function ClipEvidence([string]$s, [int]$n, [string]$from = '') {
  # ★task-15：证据原文**既不许被静默切掉，也要能自证有没有被切**。
  #   旧写法 Clip(...,2000) 对 mountvol 是灾难：不带参数时它先打 ~1.5 KB 用法横幅，
  #   卷列表从第一个 \?\Volume{ 之后才开始 ⇒ 2000 字正好把列表切光（现场原文 1498 字，
  #   全是横幅），判据于是分不清「这台机器上确实没这个卷」与「列表被截断没读到」。
  #   $from 非空时先跳过它之前的噪音段，再按上限截取；返回 text/raw_len/truncated/skipped。
  #   判据读 mountvol_chars/mountvol_truncated ⇒ "没卷" 与 "没读全" 不再是同一件事。
  $t = ($s | Out-String).Trim()
  $o = @{ text = ''; raw_len = $t.Length; truncated = $false; skipped = 0 }
  if ($from) {
    $i = $t.IndexOf($from)
    if ($i -gt 0) { $o.skipped = $i; $t = $t.Substring($i) }
  }
  if ($t.Length -gt $n) { $o.text = $t.Substring(0, $n) + '…(截断)'; $o.truncated = $true }
  else { $o.text = $t }
  return $o
}
# ★R1（2026-11-08 现场定因）：卷设备开关必须在**每次挂盘之前**重新写一遍。
#   根因链（run-71/73/74 三轮证据）：
#     ① p4 写 → 被 p5.1 的 `sc.exe delete stfs` 连整个 Services\stfs 键一起删掉
#        （p5.1 对"存在但非 RUNNING"的服务就删）；
#     ② p5.3 再 `sc create stfs` 重建，Parameters 是空的；
#     ③ 驱动每次挂载都重读 Parameters\ChildVol ⇒ 读到"不存在" ⇒ 走旧路径（ProvChildVolOn=0）。
#   写在这里（挂盘前）而不是阶段里：不依赖阶段顺序，重排也不会失效。
#   **只在服务键已存在时写**：否则会提前创建 Services\stfs，让后面的 `sc create` 报 1073。
function Ensure-ChildVol {
  # ★S1：ReportedDev 也必须在**每次挂盘前**重写——p5.3 的 sc create 会重建服务键，Parameters 清空。
  #   现场：S1Enter=1 但 ReportDetRc 缺失 ⇒ 延迟初始化跑到了，参数已被 p5.3 的 sc create 清掉。
  if (-not $script:CHILDVOL_ENABLED -and -not $script:REPORTED_DEV -and -not $script:RAW_OOB_SELFTEST) { return }
  try {
    if (-not (Test-Path $KD_SVC_PARAMS)) { return }
    if ($script:REPORTED_DEV) {
      $script:PARAMS_REWRITE_N = [int]$script:PARAMS_REWRITE_N + 1
      Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop
      $script:REPORTED_DEV_SET = [int](Get-ItemProperty -Path $KD_SVC_PARAMS -Name 'ReportedDev' -ErrorAction Stop).ReportedDev
      $script:REPORTED_DEV_RC = 0
      # ★全局开关（不依赖服务名）：驱动在服务 Parameters 读到 0 时会回退读 HKLM\SOFTWARE\StFS\ReportedDev。
      try {
        if (-not (Test-Path 'HKLM:\SOFTWARE\StFS')) { New-Item -Path 'HKLM:\SOFTWARE\StFS' -Force | Out-Null }
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\StFS' -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop
      } catch { }
      # ★S1：驱动 role 不同（stfs / stfsvol），另一个服务键存在时也补写一次（只写已存在的键）。
      try {
        $P2 = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfsvol\Parameters'
        if (Test-Path $P2) { Set-ItemProperty -Path $P2 -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop }
      } catch { }
    }
    if ($script:RAW_OOB_SELFTEST) {
      Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'RawOobSelfTest' -Value 1 -Type DWord -ErrorAction Stop
    }
    if ($script:CHILDVOL_ENABLED) {
      Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
      try {
        if (-not (Test-Path 'HKLM:\SOFTWARE\StFS')) { New-Item -Path 'HKLM:\SOFTWARE\StFS' -Force | Out-Null }
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\StFS' -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
      } catch { }
      # provider 的 AddDevice 钩子读 stfsvol 键；安装会重建服务键，所以每次挂盘前都补写一次。
      try {
        $pv = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfsvol\Parameters'
        New-Item -Path $pv -Force -ErrorAction SilentlyContinue | Out-Null
        Set-ItemProperty -Path $pv -Name 'ChildVolTest' -Value 1 -Type DWord -ErrorAction SilentlyContinue
      } catch { }
      $v = (Get-ItemProperty -Path $KD_SVC_PARAMS -Name 'ChildVol' -ErrorAction Stop).ChildVol
      if (-not $script:childvolLogged) {
        $script:childvolLogged = $true
        W ('ChildVol=1 已写（挂盘前）并回读=' + [string]$v)
      }
    }
  } catch { W ('ChildVol 写入失败：' + $_.Exception.Message) }
}

function AttachVhd([string]$vhd) {
  Ensure-ChildVol
  # ★第㉓轮（B6 d26 根因，判据不变）：机制次序改为 **Mount-DiskImage 优先**，diskpart/VDS 只在它失败时才用。
  #   现场：d25/d26 每轮都在 p4 的 diskpart detach 上拿到 E_INVALIDARG(0x80070057)、介质仍被占
  #   ⇒ 走「强制下线 + 再 attach」⇒ 同一个 VHD 被附加两份 ⇒ vds.exe 在 IopParseDevice 里对同一个
  #   VPB 二次解引用 ⇒ 0x13A FREED_POOL_TAG=Vpb_（整机蓝屏，该轮全部证据丢失）。
  #   vhdmp 通道与 Dismount-DiskImage 成对，且闸门自身的能力探测已证明可用（p5.5 caps.probe.mountimage=0）。
  # ★B6-68-run44：**先子进程预热 Storage，再走 RO 的 in-proc ImgAttached**。
  #   run43 硬证据：worker #4600 走到 `p5.2 k=0 patch后 sha=...` 之后再无任何心跳、看门狗同停（up=34）。
  #   RO 版 AttachVhd 第一行就是 `$st0 = ImgAttached $vhd`（in-proc Get-DiskImage，**无超时**），
  #   故日志里连一行都留不下 —— 死点正是它。子进程预热（RunCap 60 s 硬上界）先把 Storage/vhdmp 拉起，
  #   in-proc 调用随即变快；且子进程即便卡住也只损失 60 s，不会把 worker 一起带走。
  # ★B6-70-run46：run45 硬证据 —— attach 的**子进程预热自己**也超时（attach warmup rc=-1 to=True），
  #   紧接着 AttachVhd 的 in-proc ImgAttached 卡死、worker 与看门狗同停（up=24 后新实例接管）。
  #   故：① 预热改为**最多 3 次 × 30 s 的就绪等待**（每次结果落心跳，任一不超时即停）；
  #        ② in-proc ImgAttached 一并换成 ImgAttachedSafe（子进程、60 s 硬上界、语义一致）。
  #   Storage 在本环境可用性随机（run44 k=0 rc=0，run45 首轮就超时），故必须让**每一次**调用都有上界。
  # ★B6-73-run48：**回退为单次 60 s 预热**（与 run44 的成功配置一致）。
  #   run47 反证：把预热改成「3 次 × 30 s 探测」后，attach 反而在 Mount-DiskImage 期间被静默终止
  #   （attach st0= 之后 ~29 s worker 与看门狗同停，没走到 attach 返回）；
  #   而 run44 用单次 60 s 预热时同一位置拿到 rc=0 how=mount-diskimage。
  #   说明反复打扰 vhdmp 会加剧问题 —— 最小改动优先。ImgAttachedSafe 的防卡保留。
  $wp = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Get-DiskImage -ImagePath '" + $vhd + "' | Out-Null; 'ok'")) 60000
  HBN ('attach storage 预热 rc=' + $wp.rc + ' to=' + $wp.to)
  # 幂等：先看真值，已附加就绝不重复附加（双份附加正是蓝屏的入口）。
  $st0 = ImgAttachedSafe $vhd
  HBN ('attach st0=' + $st0)
  if ($st0 -eq $true) { return @{ rc = 0; out = "本就已附加（跳过附加动作）"; how = "already"; to = $false; verified = $true } }
  $mi = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Mount-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop | Out-String")) 60000
  if ($mi.to) { W "attach: mount-diskimage 超时 ⇒ 不再叠加其它机制"; return @{ rc = $mi.rc; how = "none"; to = $true; out = "mount-diskimage 超时（60 s）" } }
  # 纪律：任一机制返回 rc=0 就**停手**（不再叠加第二个机制），只把真值记进 verified。
  #   verified 语义：$false 只代表"Get-DiskImage 明确说没附加"；查询本身失败($null)按未知放行，
  #   免得把一个真挂上的介质判成没挂上（那是**空洞通过**的反面——会凭空置红）。
  # ★2026-11-08（判据审计 S1，改严）：原来写 verified = (ImgAttachedSafe -ne $false) —— 查询超时/异常
  #   返回 $null 时 "$null -ne $false" 是 True，于是"未知"被当成"已验证"（空值冒充真值）。
  #   现在只有**明确读到 True** 才算 verified；未知单独记 verify_unknown，宿主可区分两种情况。
  #   这只会更严：不放宽任何既有判据。
  if ($mi.rc -eq 0) { $vv = ImgAttachedSafe $vhd; return @{ rc = 0; out = $mi.out; how = "mount-diskimage"; to = $false; verified = ($vv -eq $true); verify_unknown = ($null -eq $vv) } }
  $a = Dp @("select vdisk file=$vhd", "attach vdisk"); $a["how"] = "diskpart"
  if ($a.rc -eq 0) { $vv = ImgAttachedSafe $vhd; $a["verified"] = ($vv -eq $true); $a["verify_unknown"] = ($null -eq $vv); return $a }
  if ($a.to) { W ("attach: diskpart 超时 ⇒ 不再试其它机制（卷可能已被卡住）"); return $a }
  $b = DpTask @("select vdisk file=$vhd", "attach vdisk") "att"; $b["how"] = "task"
  if ($b.rc -eq 0) { $vv = ImgAttachedSafe $vhd; $b["verified"] = ($vv -eq $true); $b["verify_unknown"] = ($null -eq $vv); return $b }
  $fr = $a.rc; if ($fr -eq 0) { $fr = -1 }
  return @{ rc = $fr; how = "none"; to = $false; out = ("mount-diskimage: " + (Clip $mi.out 200) + " || diskpart: " + $a.out + " || 任务: " + $b.out) }
}
# ★第⑯轮新增：介质文件是否**真能独占打开为写**。
#   这是 PatchInPlace 的唯一前置条件，也是"摘干净了没有"的**事实**判据
#   （d18 现场：Get-DiskImage 的 Attached 与文件占用给出的答案并不一致，
#    真正拦住下一步写入的是后者失败）。
function TestWritable([string]$f) {
  # File.Open can block below vhdmp, and Process.Start is not itself bounded
  # on this guest. StfsProbe uses one background native thread and a bounded
  # Join; a stuck probe is reused rather than multiplying blocked workers.
  try {
    if (-not (EnsureDv)) { return $false }
    return [bool][StfsProbe]::WriteOpen($f, 2000)
  } catch { return $false }
}
function TouchLock() {
  try {
    if ($script:lock -and $script:claimed) { (Get-Item $script:lock -ErrorAction Stop).LastWriteTime = Get-Date }
  } catch { }
}
function WaitFree([string]$f, [int]$sec) {
  for ($i = 0; $i -lt $sec; $i++) { if (TestWritable $f) { return $i }; Start-Sleep -Seconds 1 }
  return -1
}
# ★2026-11-07（按官方文档）：摘盘之前必须先把卷**锁住并卸载**，否则 VHDMP 会等一个永远不会到来的
#   空闲态 ⇒ Dismount-DiskImage 30 s 超时（rc=124），而且根本走不到驱动的 FSCTL（diag 里没有 Vol* 键）。
#   文档依据：FSCTL_LOCK_VOLUME Remarks「卷上有打开的文件则失败；成功即证明没有打开的文件」、
#   「a locked volume is treated as a dismounted volume」；FSCTL_DISMOUNT_VOLUME「若卷被别的进程锁住则失败」。
# ★2026-11-07（run-18 证据）：**盘符路径不可用** —— 在卷仍挂载的 RO 摘盘前，
#   `\\.\T:` / `\\.\S:` 都返回 opened=0 lock=2(ERROR_FILE_NOT_FOUND)，说明 Set-AcceptMountPoint
#   汇报的盘符并没有真正立起。改用**卷 GUID 路径** `\\?\Volume{...}\`：它不依赖盘符，卷在就一定在。
function MediumVolumePaths([string]$vhd) {
  $out = @()
  try {
    $img = Get-DiskImage -ImagePath $vhd -ErrorAction Stop
    $dsk = $img | Get-Disk
    foreach ($pt in (Get-Partition -DiskNumber $dsk.Number -ErrorAction SilentlyContinue)) {
      foreach ($ap in $pt.AccessPaths) { if ($ap -like '\\?\Volume*') { $out += $ap } }
    }
  } catch { }
  return $out
}
# ★2026-11-07：驱动侧兜底 —— 用 GLOBALROOT 设备路径请驱动自己清 VPB_MOUNTED。
function ReleaseByDevSeq([int]$seq) {
  $o = @{ ok = $false; seq = $seq; dev = ''; opened = 0; rc = -1; err = '' }
  try {
    $o.dev = '\\?\GLOBALROOT\Device\StfsVolume' + $seq
    $r = [StfsVol]::ReleaseViaDevice($o.dev)
    $o.opened = $r[0]; $o.rc = $r[1]; $o.ok = (($r[0] -eq 1) -and ($r[1] -eq 0))
  } catch { $o.err = $_.Exception.Message }
  return $o
}
function ReleaseVolume([string]$dev) {
  $o = @{ ok = $false; dev = $dev; opened = 0; lock = -1; dismount = -1; err = '' }
  try {
    $r = [StfsVol]::LockDismount($dev)
    $o.opened = $r[0]; $o.lock = $r[1]; $o.dismount = $r[2]
    $o.ok = (($r[0] -eq 1) -and ($r[1] -eq 0))
  } catch { $o.err = $_.Exception.Message }
  return $o
}
# ★2026-11-08：驱动侧 worker 自释放（run-32 现场：IOCTL 打 FSDO 根的 5 种掩码全失败，
#   用户态根本拿不到句柄 ⇒ 改由驱动自己的 diag worker 执行）。协议：用户态在 StFSDiag 里
#   写 ReleaseVol=1（worker 每 100ms 一轮、拿的是 KEY_WRITE|KEY_READ 的句柄，能读也能写回），
#   worker 见到 1 就清 VPB_MOUNTED 并发布 VolReleaseWorker=1（同一轮或下一轮 flush 落盘），
#   用户态轮询 diag 见到 VolReleaseWorker 才算成立。**不设超时静默成功**：没见到就是没做。
function MarkReleaseWorker([int]$seq) {
  $o = @{ ok = $false; marked = $false; seen = $false; wait_ms = 0; err = ''; key_exists = $false; diag = @{} }
  # ★2026-11-08：握手专用键（harness 的 p5.1 只删 StFSDiag/Bad/Bad2，不动这一个）。
  #   用 StFSDiag 时驱动手里那个句柄可能指向已被删除的键对象 ⇒ 写看不见、读读不到。
  $dk = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiagRel'
  try {
    if (-not (Test-Path $dk)) { New-Item -Path $dk -Force | Out-Null }
    Set-ItemProperty -Path $dk -Name 'ReleaseVol' -Value 1 -Type DWord -ErrorAction Stop
    $o.marked = $true
    $o.key_exists = (Test-Path $dk)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt 8000) {
      $d = Diag $dk
      $o.diag = $d
      if ($d.ContainsKey('VolReleaseWorker') -and ([int64]$d['VolReleaseWorker']) -eq 1) { $o.seen = $true; break }
      Start-Sleep -Milliseconds 150
    }
    $o.wait_ms = [int]$sw.ElapsedMilliseconds
    $o.ok = $o.seen
  } catch { $o.err = $_.Exception.Message }
  try { Set-ItemProperty -Path $dk -Name 'ReleaseVol' -Value 0 -Type DWord -ErrorAction SilentlyContinue } catch { }
  return $o
}
function DetachVhd([string]$vhd, [bool]$allowOffline = $false) {
  # ★第㉓轮（B6 d26 根因，判据不变）：机制一改为 Dismount-DiskImage（与 Mount-DiskImage 成对；
  #   它内部先摘卷再摘盘，走的正是「卷已挂上」时的受支持通道），并**删除「强制下线」这一档**：
  #   d25/d26 实测该档之后同一个 VHD 被二次附加，随后 vds.exe 对同一个 VPB 二次释放 ⇒ 蓝屏。
  #   宁可如实记 locked（后续 PatchInPlace 有界重试 + 如实失败），也不把在挂的卷强拉下线。
  # ★2026-11-07：这里**不**做锁卷/卸载 —— run-15/16 实测到了这一步盘符已经悬空
  #   （T: 先是 ERROR_ACCESS_DENIED 后变 ERROR_FILE_NOT_FOUND），开了也白开。
  #   锁卷+卸载已挪到 accept 的格式化之前（那时卷仍挂载、盘符仍有效）。
  # ★B6-68-run44：同 AttachVhd —— in-proc ImgAttached 前先子进程预热（它无超时，是最危险的一行）。
  BR 'detach:warmup-begin'
  $wp2 = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Get-DiskImage -ImagePath '" + $vhd + "' | Out-Null; 'ok'")) 8000
  BR ('detach:warmup-end rc=' + $wp2.rc + ' to=' + $wp2.to)
  HBN ('detach warmup rc=' + $wp2.rc + ' to=' + $wp2.to)
  BR 'detach:attached-query-begin'
  $st = ImgAttachedSafe $vhd
  BR ('detach:attached-query-end st=' + $st)
  HBN ('detach st=' + $st)
  if (($st -eq $false) -and (TestWritable $vhd)) { return @{ rc = 0; out = "本就未附加（跳过）"; how = "skip"; to = $false } }
  # ★B6-75-run50（P4，采纳 rw-e2e-draft 审计）：**删除打头的 DpTask**，恢复 RO 的三档同序同数：
  #   Dismount-DiskImage → diskpart → DpTask，每档只试一次。
  #   run47 铁证：把 DpTask 提到第一位后仍然死 ⇒ 换次序无用；而原写法对同一 VHD 做了**两次 diskpart detach**
  #   （本档 + 末尾 DpTask 之后），正是 d25/d26 蓝屏（0x13A Vpb_）的签名 —— 次数才是问题。
  HB '档1 Dismount 开始'
  BR 'detach:dismount-begin'
  $dm = RunCap $ps @("-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ("Dismount-DiskImage -ImagePath '" + $vhd + "' -ErrorAction Stop | Out-Null; 'ok' + [char]32")) 8000
  BR ('detach:dismount-end rc=' + $dm.rc + ' to=' + $dm.to)
  HB ('档1 Dismount 返回 rc=' + $dm.rc + ' to=' + $dm.to)
  $w0 = WaitFree $vhd 20
  # ★2026-11-08（判据审计 S8）：这里只要介质被释放（WaitFree 成功）就记 rc=0，会把
  #   "Dismount-DiskImage 其实失败了"包装成成功。结论口径保持（介质确实自由了），但把机制
  #   自己的 rc 与错误文本单独记成 mech_rc/mech_err，宿主归因时能看出是哪条路真的生效。
  if ($w0 -ge 0) { return @{ rc = 0; out = ("dismount rc=" + $dm.rc + " : " + (Clip $dm.out 200)); how = "dismount-diskimage"; to = [bool]$dm.to; mech_rc = $dm.rc; mech_err = (Clip $dm.out 200); waitfree_ms = $w0 } }
  HB '档2 diskpart 开始'
  $a = Dp @("select vdisk file=$vhd", "detach vdisk")
  HB ('档2 diskpart 返回 rc=' + $a.rc + ' to=' + $a.to)
  $wa = WaitFree $vhd 15
  if ($wa -ge 0) { return @{ rc = 0; out = ("diskpart rc=" + $a.rc); how = "diskpart"; to = [bool]$a.to } }
  # 「强制下线」这一档已整段删除（见函数头注释）：它是 d25/d26 二次附加的入口。
  HB '档3 DpTask 开始'
  $b = DpTask @("select vdisk file=$vhd", "detach vdisk") "det"
  HB ('档3 DpTask 返回 rc=' + $b.rc + ' to=' + $b.to)
  $wb = WaitFree $vhd 10
  if ($wb -ge 0) { return @{ rc = 0; out = ("任务机制 rc=" + $b.rc); how = "task"; to = [bool]$b.to } }
  W "detach: 四种动作（dismount/diskpart/任务/等待）都没让介质松手 ⇒ 如实失败（不抛出；后续写入走有界重试或如实失败）"
  return @{ rc = $a.rc; out = ("dismount(rc=" + $dm.rc + "): " + (Clip $dm.out 160) + " || diskpart(rc=" + $a.rc + "): " + (Clip $a.out 200) + " || 任务(rc=" + $b.rc + " to=" + $b.to + ")"); how = "locked"; to = [bool]$b.to; locked = $true }
}
function PatchInPlace([string]$f, [long]$off, [byte[]]$bytes) {
  $h = $null
  for ($i = 0; $i -lt 60; $i++) {
    if (TestWritable $f) {
      try { $h = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Write, [IO.FileShare]::None); break } catch { $h = $null }
    }
    if ($i % 6 -eq 0) { HBN ('patch 等可写 i=' + $i + ' ' + $f) }
    Start-Sleep -Seconds 2
  }
  if ($null -eq $h) { W ('patch: 120 s 内打不开 ' + $f + ' ⇒ 如实失败'); return $null }
  $h.Seek($off, [IO.SeekOrigin]::Begin) | Out-Null
  $h.Write($bytes, 0, $bytes.Length)
  $h.Close()
  return (Hash $f)
}
# ★B6-37（根因，判据不变）：每次 attach 前必须换一个**全新磁盘签名**（VHD 内偏移 440 = 磁盘签名位）。
#   现场（run13）：W#3644 attach rc=0 成功，但 diag 只有 DriverLoaded/DevExtBytes，**没有 MountCalls/StepTry**
#   ⇒ 挂载管理器把"同签名的卷"当成已知卷去重，压根没向刚装载的 FSD 广播 IRP_MN_MOUNT_VOLUME。
#   RO 版正对照（driver_e2e_agent.ps1:1513）正是每次 attach 前 PatchInPlace 440 换签名，
#   且宿主 norm_sha() 的实现说明（"访客交回的介质里那 4 字节被换成了写版签名"）本就预期这一补丁
#   ⇒ 打签名不影响任何判据（宿主比对前把 440..443 归零）。
$script:Rng = New-Object System.Random
function NewSig() {
  $b = New-Object byte[] 4
  $script:Rng.NextBytes($b)
  if (($b[0] -eq 0) -and ($b[1] -eq 0) -and ($b[2] -eq 0) -and ($b[3] -eq 0)) { $b[3] = 1 }
  return $b
}
# 读介质偏移 440 处的 4 字节（磁盘签名位）。读不出来就返回 $null（如实，不编值）。
function ReadSig([string]$f) {
  try {
    $fs = [IO.File]::Open($f, [IO.FileMode]::Open, [IO.FileAccess]::Read, ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
    try {
      $null = $fs.Seek(440, [IO.SeekOrigin]::Begin)
      $b = New-Object byte[] 4
      $n = $fs.Read($b, 0, 4)
      if ($n -eq 4) { return $b }
      return $null
    } finally { $fs.Close() }
  } catch { return $null }
}
# 把介质偏移 440 处的 4 字节换成给定字节（复用 PatchInPlace 的有界重试语义）。
function WriteSig([string]$f, [byte[]]$bytes) { return (PatchInPlace $f 440 $bytes) }

# ---- kernel32 P/Invoke（设备通道：FindFirstFileW/CreateFileW 对 \?\GLOBALROOT\Device\... 可用，
#       cmd dir 与 .NET 目录枚举对 GLOBALROOT 前缀都不行 —— RO 版第⑲轮实测）----
$cs = @'
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using System.IO;
using System.Threading;
public static class StfsW {
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] public static extern IntPtr FindFirstFileW(string p, IntPtr d);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
  static extern uint QueryDosDeviceW(string name, StringBuilder target, int max);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool FindNextFileW(IntPtr h, IntPtr d);
  [DllImport("kernel32", SetLastError=true)] public static extern bool FindClose(IntPtr h);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
  public static extern IntPtr CreateFileW(string p, uint acc, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32", SetLastError=true)] public static extern bool CloseHandle(IntPtr h);
  [DllImport("kernel32", SetLastError=true)] public static extern bool GetFileSizeEx(IntPtr h, out long sz);
  [DllImport("kernel32", SetLastError=true)] public static extern bool ReadFile(IntPtr h, byte[] buf, uint n, out uint got, IntPtr ov);
  [DllImport("kernel32", SetLastError=true)] public static extern bool WriteFile(IntPtr h, byte[] buf, uint n, out uint put, IntPtr ov);
  [DllImport("kernel32", SetLastError=true)] public static extern bool FlushFileBuffers(IntPtr h);
  [DllImport("kernel32", SetLastError=true)] public static extern bool SetFileInformationByHandle(IntPtr h, int cls, byte[] buf, int len);
  [StructLayout(LayoutKind.Sequential)] public struct IOSB { public IntPtr Status; public UIntPtr Information; }
  [DllImport("ntdll.dll")] static extern int NtSetInformationFile(IntPtr h, out IOSB iosb, byte[] buf, uint len, int cls);
  [DllImport("ntdll.dll")] static extern uint RtlNtStatusToDosError(int status);
  [DllImport("kernel32", SetLastError=true)] public static extern bool GetFileInformationByHandle(IntPtr h, out BH bi);
  [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool CreateDirectoryW(string p, IntPtr sa);
  [StructLayout(LayoutKind.Sequential)] public struct FT { public uint Lo, Hi; }
  [StructLayout(LayoutKind.Sequential)]
  public struct BH { public uint Attr; public FT CT, AT, WT; public uint VolSer, SizeHi, SizeLo, Links, IdxHi, IdxLo; }
  public static int Last;
  const uint GR = 0x80000000u, GA = 0x80u, GW = 0x40000000u, DEL = 0x00010000u;
  const uint SW = 1u, SO = 2u, SX = 4u;
  const uint OP = 3u, CR = 2u, CW = 1u;
  const uint FLB = 0x02000000u, FLN = 0x80u;
  static IntPtr Open(string p, uint acc, uint disp, uint flags) {
    IntPtr h = CreateFileW(p, acc, SW|SO|SX, IntPtr.Zero, disp, flags, IntPtr.Zero);
    Last = (h == (IntPtr)(-1)) ? Marshal.GetLastWin32Error() : 0; return h; }
  static uint ToDisp(string mode) { return mode == "c" ? CW : (mode == "r" ? OP : CR); }
  /* 只读句柄（C4 读回 / C5 新名读回 / C6 读回） */
  public static byte[] Read(string p, string mode) {
    IntPtr h = Open(p, GR|GA, ToDisp(mode), FLN); if (h == (IntPtr)(-1)) return null;
    try { long sz; if (!GetFileSizeEx(h, out sz)) { Last = Marshal.GetLastWin32Error(); return null; }
      if (sz < 0 || sz > 67108864L) { Last = -2; return null; }
      int n = (int)sz; byte[] buf = new byte[n]; int off = 0;
      /* 短读修正：每次读到**临时缓冲**再拷到 off，否则第二次读会覆盖 buf[0] */
      while (off < n) {
        int want = n - off;
        byte[] tmp = new byte[want];
        uint got;
        if (!ReadFile(h, tmp, (uint)want, out got, IntPtr.Zero)) { Last = Marshal.GetLastWin32Error(); return null; }
        if (got == 0u) break;
        Array.Copy(tmp, 0, buf, off, (int)got);
        off += (int)got;
      }
      if (off != n) { Last = -3; return null; } return buf; } finally { CloseHandle(h); } }
  /* 写路径（C3 创建 / 两笔写 / flush；C7 截断后读回走 Read；witness 创建） */
  public static int Fmt(string p, string mode, out IntPtr h) {
    h = Open(p, GR|GA|GW|DEL, ToDisp(mode), FLN); return Last; }
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool SetFilePointerEx(IntPtr h, long dist, IntPtr newPtr, int method);
  /* 越界写负对照用：显式偏移写（不依赖文件指针语义） */
  public static bool WrAt(IntPtr h, byte[] buf, long off, out uint put) {
    put = 0; Last = 0;
    if (!SetFilePointerEx(h, off, IntPtr.Zero, 0)) { Last = Marshal.GetLastWin32Error(); return false; }
    if (!WriteFile(h, buf, (uint)buf.Length, out put, IntPtr.Zero)) { Last = Marshal.GetLastWin32Error(); return false; }
    return true;
  }
  public static bool Wr(IntPtr h, byte[] buf, out uint put) { return WriteFile(h, buf, (uint)buf.Length, out put, IntPtr.Zero); }
  public static bool Fl(IntPtr h) { return FlushFileBuffers(h); }
  /* 属性（C6）：FILE_BASIC_INFO = 4×FILETIME + DWORD attributes（40 B） */
  public static int SetBasic(string p, long wt, uint attr) {
    IntPtr h = Open(p, GR|GA|GW|DEL, OP, FLB); if (h == (IntPtr)(-1)) return Last;
    try { byte[] b = new byte[40];
      byte[] t = BitConverter.GetBytes(wt); Array.Copy(t, 0, b, 0, 8);       /* Creation */
      Array.Copy(t, 0, b, 8, 8); Array.Copy(t, 0, b, 16, 8); Array.Copy(t, 0, b, 24, 8);
      BitConverter.GetBytes(attr).CopyTo(b, 32);
      /* ★ 类号取自 **FILE_INFO_BY_HANDLE_CLASS**（SetFileInformationByHandle 的枚举），
       *   不是内核的 FILE_INFORMATION_CLASS：FileBasicInfo = 0。
       *   旧版写 4 = FileDispositionInfo（删除处置！）⇒ 属性判据永远红，还可能把文件标删。 */
      if (!SetFileInformationByHandle(h, 0, b, 40)) { Last = Marshal.GetLastWin32Error(); return Last; }
      Last = 0; return 0; } finally { CloseHandle(h); } }
  public static string StatFull(string p) {
    IntPtr h = Open(p, GA|GR, OP, FLB|FLN); if (h == (IntPtr)(-1)) return "ERR " + Last;
    try { BH bi; if (!GetFileInformationByHandle(h, out bi)) { Last = Marshal.GetLastWin32Error(); return "ERR " + Last; }
      long sz = ((long)bi.SizeHi << 32) | bi.SizeLo;
      long wt = ((long)bi.WT.Hi << 32) | bi.WT.Lo;
      return sz + "|" + bi.Attr + "|" + wt; } finally { CloseHandle(h); } }
  /* 改名（C5）：FILE_RENAME_INFORMATION(class 3) 的 x64 布局
       flags@0 · RootDirectory@ptr · FileNameLength@ptr+8 · FileName@ptr+12
     x64: flags@0 → RootDirectory@8 → FileNameLength@16 → FileName@20
     x86: flags@0 → RootDirectory@4 → FileNameLength@8  → FileName@12
     ★目标名只发**裸叶名**（NT 语义：RootDirectory=NULL ⇒ 相对 src 父目录；以单个 '\' 开头
       ⇒ 卷根绝对）。绝不拼盘符/父路径：卷根下 parent 自带尾分隔符，"S:\" + "\" + leaf 会拼出
       "S:\\leaf"，FSD 按相对名解析到含 ':' 的名字 ⇒ STATUS_OBJECT_NAME_INVALID(123)
       （round-13/14 实测 4 种形态全 123，且 ABI 自检在 NTFS 上正例绿 ⇒ 结构体没问题）。 */
  public static int RenNameOff() { return (IntPtr.Size == 8 ? 8 : 4) + IntPtr.Size + 4; }
  public static int RenRootOff() { return IntPtr.Size; }
  /* 兼容入口：含盘符的完整 Win32 路径仍走旧口径（RenAbiProbe 的 NTFS 正例用它）；
     裸叶名一律走 RenLeaf（FSD 的正确形态）。 */
  public static int Ren(string p, string newName) {
    string s = (newName == null) ? "" : newName.Trim();
    if (s.IndexOf(':') >= 0) {
      /* 带盘符的完整路径只在**同卷**时才交给旧口径；跨卷/拼错的（如卷根上拼出
         "S:\\wb_tmp"）在此如实拒 123，不送下去让 FSD 去撞。 */
      bool sameDrive = (p.Length >= 2 && s.Length >= 2 && s[1] == ':' &&
                        char.ToUpperInvariant(s[0]) == char.ToUpperInvariant(p[0]));
      if (!sameDrive) { Last = 123; return Last; }
      return RenFull(p, s);
    }
    return RenLeaf(p, s);
  }
  /* 裸叶名：先转为卷设备全路径；Win32 RootDirectory=NULL + 裸叶名会在
     I/O 管理器层返回 ERROR_NOT_SAME_DEVICE，不能作为 FSD 的正例。 */
  public static int RenLeaf(string p, string newName) { return RenNtDevice(p, newName); }
  /* 裸叶名 + 显式父目录句柄（RootDirectory 按 x64/x86 正确偏移写入；可选路径）。
     ★Win32 SetFileInformationByHandle 的 FileRenameInfo 会**拒绝**非 NULL RootDirectory ⇒ 87
       （本机 NTFS 实测 GR / GR|DEL / 0 三种访问权限全 87）；这条必须走 NtSetInformationFile
       (class 10 = FileRenameInformationEx)，同一布局下 NTFS 实测 rc=0，才叫"结构正确"。 */
  public static int RenWithParent(string p, string newName) {
    string parent = System.IO.Path.GetDirectoryName(p);
    if (string.IsNullOrEmpty(parent)) { Last = 3; return Last; }
    IntPtr dh = Open(parent, GR, OP, FLB);
    if (dh == (IntPtr)(-1)) { return Last; }
    try { return RenCoreNt(p, dh, newName); } finally { CloseHandle(dh); }
  }
  static int RenCoreNt(string p, IntPtr rootDir, string newName) {
    IntPtr h = Open(p, DEL|GR|GA, OP, FLN); if (h == (IntPtr)(-1)) return Last;
    try {
      string leaf = (newName == null) ? "" : newName.Trim();
      bool abs = leaf.StartsWith("\\");
      leaf = leaf.TrimStart('\\', '/');
      if (leaf.Length == 0 || leaf.IndexOf(':') >= 0 || leaf.IndexOf('\\') >= 0 || leaf.IndexOf('/') >= 0) {
        Last = 123; return Last;
      }
      if (abs) { leaf = "\\" + leaf; }
      byte[] nm = Encoding.Unicode.GetBytes(leaf);
      int nameOff = RenNameOff();
      byte[] b = new byte[nameOff + nm.Length];
      /* class 10 的 Flags 是 DWORD@0（class 3 才是 BOOLEAN），这里恒 0 = ReplaceIfExists 关。 */
      BitConverter.GetBytes(0u).CopyTo(b, 0);
      if (!abs && rootDir != IntPtr.Zero) {
        byte[] rb = (IntPtr.Size == 8) ? BitConverter.GetBytes(rootDir.ToInt64())
                                       : BitConverter.GetBytes(rootDir.ToInt32());
        Array.Copy(rb, 0, b, RenRootOff(), rb.Length);
      }
      BitConverter.GetBytes((uint)nm.Length).CopyTo(b, nameOff - 4);
      Array.Copy(nm, 0, b, nameOff, nm.Length);
      IOSB iosb;
      int st = NtSetInformationFile(h, out iosb, b, (uint)b.Length, 10);
      if (st != 0) { Last = (int)RtlNtStatusToDosError(st); return Last; }
      Last = 0; return 0;
    } finally { CloseHandle(h); } }
  /* NT 原生口径：RootDirectory=NULL 时必须传卷设备全路径；Win32 裸叶名/\leaf
     会在 I/O 管理器层被判 ERROR_NOT_SAME_DEVICE，根本到不了 FSD。 */
  public static int RenNtDevice(string p, string newName) {
    IntPtr h = Open(p, DEL|GR|GA, OP, FLN); if (h == (IntPtr)(-1)) return Last;
    try {
      string leaf = (newName == null) ? "" : newName.Trim();
      if (leaf.Length == 0 || leaf.IndexOf(':') >= 0 || leaf.IndexOf('\\') >= 0 || leaf.IndexOf('/') >= 0) { Last = 123; return Last; }
      string nt = null;
      /* The RW positive path supplies a native \\?\GLOBALROOT\Device\StfsVolumeN\... source.
         Keep that device prefix intact: QueryDosDevice only accepts DOS drive names and
         rejecting native sources before NtSetInformationFile made every valid C5 probe
         report ERROR_INVALID_NAME (123) without reaching the FSD. */
      if (p != null && p.StartsWith("\\\\?\\GLOBALROOT\\Device\\", StringComparison.OrdinalIgnoreCase)) {
        /* FILE_RENAME_INFORMATION carries an NT namespace path, not the Win32
           \\?\GLOBALROOT alias accepted by CreateFileW. Strip the alias so
           the FSD receives \\Device\StfsVolumeN\leaf, matching QueryDosDevice. */
        string globalRoot = "\\\\?\\GLOBALROOT";
        string native = p.Substring(globalRoot.Length);
        int cut = native.LastIndexOf('\\');
        if (cut <= 0 || cut >= native.Length - 1) { Last = 123; return Last; }
        nt = native.Substring(0, cut) + "\\" + leaf;
      } else {
        string drive = (p != null && p.Length >= 2 && p[1] == ':') ? p.Substring(0, 2) : null;
        if (drive == null) { Last = 123; return Last; }
        StringBuilder dev = new StringBuilder(512);
        uint n = QueryDosDeviceW(drive, dev, dev.Capacity);
        if (n == 0u) { Last = Marshal.GetLastWin32Error(); return Last; }
        string target = dev.ToString().TrimEnd('\0');
        nt = target + "\\" + leaf;
      }
      byte[] nm = Encoding.Unicode.GetBytes(nt);
      int nameOff = RenNameOff();
      byte[] b = new byte[nameOff + nm.Length];
      BitConverter.GetBytes(0u).CopyTo(b, 0);
      BitConverter.GetBytes((uint)nm.Length).CopyTo(b, nameOff - 4);
      Array.Copy(nm, 0, b, nameOff, nm.Length);
      IOSB iosb;
      int st = NtSetInformationFile(h, out iosb, b, (uint)b.Length, 10);
      if (st != 0) { Last = (int)RtlNtStatusToDosError(st); return Last; }
      Last = 0; return 0;
    } finally { CloseHandle(h); }
  }
  /* 旧口径：完整 Win32 路径 + RootDirectory=NULL。 */
  public static int RenFull(string p, string newName) { return RenCore(p, IntPtr.Zero, newName, true); }
  static int RenCore(string p, IntPtr rootDir, string newName, bool fullPath) {
    IntPtr h = Open(p, DEL|GR|GA, OP, FLN); if (h == (IntPtr)(-1)) return Last;
    try {
      string leaf = (newName == null) ? "" : newName.Trim();
      bool abs = false;
      if (!fullPath) {
        abs = leaf.StartsWith("\\");
        leaf = leaf.TrimStart('\\', '/');
        /* 叶名里再出现分隔符或 ':' ⇒ 调用方拼错了（"S:\\x" / "dir\\x"），如实拒绝，不送下去。 */
        if (leaf.Length == 0 || leaf.IndexOf(':') >= 0 || leaf.IndexOf('\\') >= 0 || leaf.IndexOf('/') >= 0) {
          Last = 123; return Last;
        }
        leaf = abs ? ("\\" + leaf) : leaf;
      }
      byte[] nm = Encoding.Unicode.GetBytes(leaf);
      int nameOff = RenNameOff();
      byte[] b = new byte[nameOff + nm.Length];
      if (!fullPath && !abs && rootDir != IntPtr.Zero) {
        byte[] rb = (IntPtr.Size == 8) ? BitConverter.GetBytes(rootDir.ToInt64())
                                       : BitConverter.GetBytes(rootDir.ToInt32());
        Array.Copy(rb, 0, b, RenRootOff(), rb.Length);
      }
      BitConverter.GetBytes((uint)nm.Length).CopyTo(b, nameOff - 4);
      Array.Copy(nm, 0, b, nameOff, nm.Length);
      if (!SetFileInformationByHandle(h, 3, b, b.Length)) { Last = Marshal.GetLastWin32Error(); return Last; }
      Last = 0; return 0;
    } finally { CloseHandle(h); } }
  /* 布局自检：在 NTFS 临时目录上跑“正例(存在源→改名成功)+负例(不存在源→2)”，
     证明结构体确实被内核接受；结果进报告（不通过也不影响既有判据，只是把 ABI 事实钉住）。 */
  public static string RenAbiProbe(string dir) {
    string a = System.IO.Path.Combine(dir, "ren_abi_a.tmp");
    string b = System.IO.Path.Combine(dir, "ren_abi_b.tmp");
    try {
      try { if (System.IO.File.Exists(a)) System.IO.File.Delete(a); } catch { }
      try { if (System.IO.File.Exists(b)) System.IO.File.Delete(b); } catch { }
      System.IO.File.WriteAllBytes(a, new byte[16]);
      int rc1 = Ren(a, b);
      bool ok1 = (rc1 == 0) && System.IO.File.Exists(b);
      int rc2 = Ren(a, System.IO.Path.Combine(dir, "ren_abi_b2.tmp"));
      bool ok2 = (rc2 == 2);
      return "nameOff=" + RenNameOff() + "|pos_rc=" + rc1 + "|pos_ok=" + ok1 + "|neg_rc=" + rc2 + "|neg_ok=" + ok2;
    } catch (Exception ex) { return "nameOff=" + RenNameOff() + "|err=" + ex.Message; }
  }
  /* 截断（C7）：FILE_END_OF_FILE_INFO(class 6)：LARGE_INTEGER（8 B） */
  public static int SetEnd(string p, long size) {
    IntPtr h = Open(p, GR|GA|GW|DEL, OP, FLN); if (h == (IntPtr)(-1)) return Last;
    try { byte[] b = BitConverter.GetBytes(size);
      if (!SetFileInformationByHandle(h, 6, b, 8)) { Last = Marshal.GetLastWin32Error(); return Last; }
      Last = 0; return 0; } finally { CloseHandle(h); } }
  /* 删除（C8）：FILE_DISPOSITION_INFO(class 13)：BOOLEAN（关闭时删除） */
  public static int Del(string p) {
    IntPtr h = Open(p, DEL|GR|GA, OP, FLN); if (h == (IntPtr)(-1)) return Last;
    try { byte[] b = new byte[1]; b[0] = 1;
      /* FileDispositionInfo = 4（旧版写 13 ⇒ 恒失败，删除判据因此永远是红）。 */
      if (!SetFileInformationByHandle(h, 4, b, 1)) { Last = Marshal.GetLastWin32Error(); return Last; }
      CloseHandle(h); Last = 0; return 0; } finally { try { CloseHandle(h); } catch { } } }
  public static bool MkDir(string p) { bool r = CreateDirectoryW(p, IntPtr.Zero); Last = r ? 0 : Marshal.GetLastWin32Error(); return r; }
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
}
// ---- StfsPriv：特权子进程（RO 版 B6 通道 D 的最小移植，全部逐条来自已 66/0 验证的 driver_e2e_agent.ps1）----
// 依据（RO 版现场）：任务宿主进程的 SYSTEM 令牌是**削减过**的（缺 SeManageVolumePrivilege，
// 本写版第五/六轮实测同样如此；RO 版 caps.priv 亦然），且 Register/Start-ScheduledTask 两种建法
// 「零产出」（RO 版 L794 注释）。唯一被生产验证过的特权来源：复制 **winlogon**（开机完整 SYSTEM 令牌）
// 的令牌建子进程 —— 子进程继承其特权；再配合 secedit 授予 + 自举重启，令牌里就有 SeManageVolumePrivilege。
public static class StfsPriv {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  public struct SI { public int cb; public string r1; public string desktop; public string title; public int dx; public int dy; public int dxs; public int dys; public int dxc; public int dyc; public int fill; public int flags; public short show; public short cb2; public IntPtr r2; public IntPtr hin; public IntPtr hout; public IntPtr herr; }
  [StructLayout(LayoutKind.Sequential)]
  public struct PI { public IntPtr hp; public IntPtr ht; public int pid; public int tid; }
  [StructLayout(LayoutKind.Sequential, Pack = 4)]
  public struct TP { public int Count; public long Luid; public int Attr; }
  [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(int acc, bool inherit, int pid);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr h);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool OpenProcessToken(IntPtr h, int acc, out IntPtr tok);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool DuplicateTokenEx(IntPtr tok, int acc, IntPtr sa, int lvl, int typ, out IntPtr dup);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool SetTokenInformation(IntPtr tok, int cls, ref int info, int len);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool LookupPrivilegeValue(string sys, string name, out long luid);
  [DllImport("advapi32.dll", SetLastError = true)] static extern bool AdjustTokenPrivileges(IntPtr tok, bool dis, ref TP np, int len, IntPtr prev, IntPtr ret);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessAsUserW(IntPtr tok, string app, string cmd, IntPtr pa, IntPtr ta, bool inh, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessWithTokenW(IntPtr tok, int logonFlags, string app, string cmd, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  [DllImport("kernel32.dll", SetLastError = true)] static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool IsProcessInJob(IntPtr h, IntPtr j, out bool r);
  [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
  // 本进程是否身处 Job 对象（RO 版通道 D 的 InJob 检测；写版 worker 若在 Job 会被「Job 关闭连坐」回收）
  public static bool InJob() { bool r = false; try { if (IsProcessInJob(GetCurrentProcess(), IntPtr.Zero, out r)) return r; } catch { } return false; }
  [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetExitCodeProcess(IntPtr h, out uint code);
  // RO 版 TokenOf：先 0x1000(QUERY_LIMITED) 再 0x400；令牌只要 QUERY|DUPLICATE(0x000A) 就够 DuplicateTokenEx。
  static IntPtr TokenOf(string name, out string info) {
    info = ""; Process[] ps = Process.GetProcessesByName(name);
    foreach (Process p in ps) {
      IntPtr h = OpenProcess(0x1000, false, p.Id);
      if (h == IntPtr.Zero) h = OpenProcess(0x0400, false, p.Id);
      if (h == IntPtr.Zero) { info = info + name + "(" + p.Id + "):open=" + Marshal.GetLastWin32Error() + " "; continue; }
      IntPtr tk; bool ok = OpenProcessToken(h, 0x000A, out tk); int e = Marshal.GetLastWin32Error();
      if (!ok) { ok = OpenProcessToken(h, 0xF01FF, out tk); e = Marshal.GetLastWin32Error(); }
      CloseHandle(h);
      if (ok) { info = info + name + "(" + p.Id + "):ok"; return tk; }
      info = info + name + "(" + p.Id + "):tok=" + e + " ";
    }
    if (info == "") info = name + ":none";
    return IntPtr.Zero;
  }
  // 对**复制出的令牌**开特权（子进程继承「已启用」状态）；未持有返回 :notheld（1300）。
  static string EnDup(IntPtr tok, string nm) {
    long lu; if (!LookupPrivilegeValue(null, nm, out lu)) return nm + ":lookup";
    TP tp = new TP(); tp.Count = 1; tp.Luid = lu; tp.Attr = 2;
    bool ok = AdjustTokenPrivileges(tok, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero);
    int e = Marshal.GetLastWin32Error();
    return nm + (ok ? (e == 1300 ? ":notheld" : ":ok") : (":err=" + e));
  }
  static SI NewSi() { SI s = new SI(); s.cb = Marshal.SizeOf(typeof(SI)); return s; }
  // 用 winlogon 的完整令牌建子进程跑 cmdline；9 秒内退出返回 done+ec，否则返回 alive（PS 侧轮询产物文件）。
  // RO 版通道 D 同款：winlogon 完整令牌建副本进程。SELF/pw 由 PS 传进来（避免脚本内再引号）。
  /* 给 UI 取证用：拿到 winlogon 完整令牌（调用方负责 CloseHandle） */
  public static IntPtr TokenEx(string name) { string inf; return TokenOf(name, out inf); }
  public static string GoD(string cmdline) {
    return Spawn(cmdline);
  }
  public static string Spawn(string cmdline) {
    string pre = ""; string inf; IntPtr src = TokenOf("winlogon", out inf); pre = pre + inf + " ";
    if (src == IntPtr.Zero) return pre + "无令牌";
    IntPtr dup;
    if (!DuplicateTokenEx(src, 0xF01FF, IntPtr.Zero, 2, 1, out dup)) {   // 全权副本：后续才能 EnDup 开特权
      int e2 = Marshal.GetLastWin32Error();
      if (!DuplicateTokenEx(src, 0x010B, IntPtr.Zero, 2, 1, out dup)) { int e3 = Marshal.GetLastWin32Error(); CloseHandle(src); return pre + "dup=" + e2 + "/" + e3; }
    }
    int sid = 0; bool s0 = SetTokenInformation(dup, 12, ref sid, 4);
    pre = pre + "sess0=" + (s0 ? "1" : "0") + " ";
    pre = pre + EnDup(dup, "SeManageVolumePrivilege") + " " + EnDup(dup, "SeLoadDriverPrivilege") + " ";
    SI s = NewSi(); PI pi;
    // ★B6-51-run28：**显式钉死目标会话的桌面**。run27 单轮预热仍在 detach 处静默（看门狗停在 up=66）
    //   ⇒ 轮次不是主因。RO 绿版的 worker 由 WMI 宿主（真实 session 0）经 cmd.exe 启动，桌面与会话一致；
    //   写版用 SetTokenInformation 把令牌改成 session 0，但 lpDesktop=NULL 会继承**调用者 fire 的桌面**
    //   （fire 是 kick 注入的 session 1 用户进程）⇒ 令牌会话=0、桌面会话=1，Storage/vds 的 COM 调用在这种
    //   不一致下会静默终止客户端进程，这正是 worker 与看门狗（同会话桌面）一起消失、而 fire 不受影响的原因。
    // ★B6-54-run31：改回 NULL（继承调用者桌面）。此时调用者是 WMI 拉起的 session-0 宿主，
    //   令牌会话与桌面会话同为 0，一致；若仍写死 "winsta0\default" 在某些服务会话下反而无桌面。
    s.desktop = null;
    // ★B6-49-run26：Job 检测 + CREATE_BREAKAWAY_FROM_JOB。run25 实证：worker、看门狗（worker 子进程）与
    //   fire 侧观察者（非 worker 进程树）在同一秒同时消失 ⇒ 三者同处一个 Job（fire 继承 kick 宿主 Job，
    //   worker/观察者/看门狗都继承 fire 的 Job），Job 被回收时连坐。RO 版通道 D 的 worker 是 WMI 宿主
    //   拉起的、明确不在 Job 里（driver_e2e_agent.ps1:920-922）⇒ 能活满整轮。
    bool inJob = InJob();
    // ★B6-59-run36：**不再强制 breakaway**。run35 硬证据 `GoD=winlogon(740):ok ... inJob=1 brk=1 WTbrk=5 WTnoBrk AU=5`：
    //   在 Job 不允许 breakaway 时，CREATE_BREAKAWAY_FROM_JOB 直接返回 ACCESS_DENIED(5) ⇒ 所有变体全败、worker 建不出来。
    //   而 CreateProcessWithTokenW 走 seclogon 建出的进程**天然不在调用者 Job 里**（RO ①WT(nw) 注释原文），无需 breakaway。
    int brk = 0;
    int fdet = 0x00000008 | 0x00000200 | brk;  // DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP（RO 版 fdet）
    int fnow = 0x08000000 | 0x00000200 | brk;  // CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP（RO 版 fnow）
    pre = pre + "inJob=" + (inJob ? "1" : "0") + " brk=" + (brk != 0 ? "1" : "0") + " ";
    bool ok = CreateProcessWithTokenW(dup, 0, null, cmdline, fnow, IntPtr.Zero, null, ref s, out pi);
    if (ok) { pre = pre + "WT "; }
    else {
      int e1 = Marshal.GetLastWin32Error(); pre = pre + "WTbrk=" + e1 + " ";
      if (inJob) { ok = CreateProcessWithTokenW(dup, 0, null, cmdline, fnow & ~brk, IntPtr.Zero, null, ref s, out pi); if (ok) pre = pre + "WTnoBrk "; else { int e4 = Marshal.GetLastWin32Error(); pre = pre + "WTnoBrk=" + e4 + " "; } }
      if (!ok) ok = CreateProcessAsUserW(dup, null, cmdline, IntPtr.Zero, IntPtr.Zero, false, fdet, IntPtr.Zero, null, ref s, out pi);
      if (!ok) { int e2 = Marshal.GetLastWin32Error(); CloseHandle(dup); CloseHandle(src); return pre + "AU=" + e2 + " 全败"; }
      pre = pre + "AU ";
    }
    uint w = WaitForSingleObject(pi.hp, 9000);
    uint ec = 0; GetExitCodeProcess(pi.hp, out ec);
    CloseHandle(pi.hp); CloseHandle(pi.ht); CloseHandle(dup); CloseHandle(src);
    if (w == 0x00000102) return pre + "alive pid=" + pi.pid;
    return pre + "done pid=" + pi.pid + " ec=0x" + ec.ToString("X8");
  }
}

public static class StfsAccept {
  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  public struct SHFILEOPSTRUCTW {
    public IntPtr hwnd; public uint wFunc; public string pFrom; public string pTo;
    public ushort fFlags; public int fAnyOperationsAborted; public IntPtr hNameMappings; public string lpszProgressTitle;
  }
  [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
  static extern int SHFileOperationW(ref SHFILEOPSTRUCTW op);
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool GetDiskFreeSpaceExW(string dir, out ulong freeAvail, out ulong total, out ulong totalFree);
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool GetFileAttributesExW(string p, int level, out WIN32_FILE_ATTRIBUTE_DATA d);
  [StructLayout(LayoutKind.Sequential)]
  public struct WIN32_FILE_ATTRIBUTE_DATA {
    public uint attrs; public uint ftCreateLo; public uint ftCreateHi;
    public uint ftAccessLo; public uint ftAccessHi; public uint ftWriteLo; public uint ftWriteHi;
    public uint sizeHi; public uint sizeLo;
  }
  public static int Last = 0;
  /* FO_COPY=2；FOF_SILENT|FOF_NOCONFIRMATION|FOF_NOERRORUI|FOF_NOCONFIRMMKDIR */
  public static int Copy(string from, string to, out int aborted) {
    SHFILEOPSTRUCTW op = new SHFILEOPSTRUCTW();
    op.wFunc = 2; op.pFrom = from + "\0"; op.pTo = to + "\0";
    op.fFlags = (ushort)(0x0004 | 0x0010 | 0x0400 | 0x0200);
    op.fAnyOperationsAborted = 0;
    int rc = SHFileOperationW(ref op);
    aborted = op.fAnyOperationsAborted;
    Last = rc;
    return rc;
  }
  public static int FreeSpace(string dir, out ulong freeAvail, out ulong total, out ulong totalFree) {
    bool ok = GetDiskFreeSpaceExW(dir, out freeAvail, out total, out totalFree);
    Last = ok ? 0 : Marshal.GetLastWin32Error();
    return Last;
  }
  /* 属性/时间/大小（Explorer 属性页的等价面）；返回 0=成功 */
  public static int Stat(string p, out uint attrs, out long writeUtcTicks, out long size) {
    attrs = 0; writeUtcTicks = 0; size = 0;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p, 0, out d)) { Last = Marshal.GetLastWin32Error(); return Last; }
    attrs = d.attrs;
    long ft = ((long)d.ftWriteHi << 32) | d.ftWriteLo;
    writeUtcTicks = ft <= 0 ? 0 : DateTime.FromFileTimeUtc(ft).Ticks;
    size = ((long)d.sizeHi << 32) | d.sizeLo;
    Last = 0; return 0;
  }
}


public static class StfsVol {
  /* 卷身份探针用：只回答"Windows 有没有把这个设备当卷"——不复用任何写路径句柄。 */
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool DeviceIoControl(IntPtr h, uint code, IntPtr inBuf, uint inSz, IntPtr outBuf, uint outSz, out uint ret, IntPtr ov);
  [DllImport("kernel32.dll", SetLastError = true)]
  static extern bool CloseHandle(IntPtr h);
  public const uint FsctlIsVolumeMounted = 0x000900F8;
  public const uint FsctlLockVolume = 0x00090018;
  public const uint FsctlUnlockVolume = 0x0009001C;
  public const uint FsctlDismountVolume = 0x00090020;
  /* ★2026-11-07：驱动侧卸载兜底（见 stfs_win.c 的 STFS_CTL_RELEASE_VOLUME）。
   *   用 GLOBALROOT 设备路径打到 FSDO，不依赖盘符/卷 GUID 路径。 */
  public const uint CtlReleaseVolume = 0x00092280;
  public static int[] ReleaseViaDevice(string path) {
    /* ★2026-11-08（run-30/31 现场，两次都栽在"访问掩码"上）：
     *   run-30：`GENERIC_READ|GENERIC_WRITE` 打只读卷 ⇒ rc=19 ERROR_WRITE_PROTECT；
     *   run-31：`GENERIC_READ` 打 FSDO 根 ⇒ rc=5 ERROR_ACCESS_DENIED（卷根打开的策略）。
     *   我们的控制码是 FILE_ANY_ACCESS，**不需要数据访问权限** ⇒ 依次尝试多种掩码，
     *   只要能拿到句柄就能发 IOCTL，一个都不行为才如实失败。 */
    uint[] masks = new uint[] { 0x00000080u, 0x00020000u, 0x80000000u, 0xC0000000u, 0u };
    IntPtr h = (IntPtr)(-1);
    int lastErr = 0;
    for (int mi = 0; mi < masks.Length; mi++) {
      h = CreateFileW(path, masks[mi], 7u, IntPtr.Zero, 3u, 0x80, IntPtr.Zero);
      if (h != (IntPtr)(-1)) { break; }
      lastErr = Marshal.GetLastWin32Error();
    }
    if (h == (IntPtr)(-1)) { return new int[] { 0, lastErr }; }
    uint rr = 0;
    bool ok = DeviceIoControl(h, CtlReleaseVolume, IntPtr.Zero, 0, IntPtr.Zero, 0, out rr, IntPtr.Zero);
    int code = ok ? 0 : Marshal.GetLastWin32Error();
    CloseHandle(h);
    return new int[] { 1, code };
  }
  /* LockDismount -> [opened?1:0, lockStatus, dismountStatus]（0 = 成功，否则 win32 码）。
   * 官方文档要求：句柄必须是**直接访问打开的卷**（\\.\X:）且 dwShareMode 含 FILE_SHARE_READ|FILE_SHARE_WRITE；
   * 卷上有打开的文件时 LOCK 会失败（成功即证明没有打开的文件）；
   * "a locked volume is treated as a dismounted volume" ⇒ 之后 Dismount-DiskImage 才不会被拖到超时。 */
  public static int[] LockDismount(string path) {
    /* ★2026-11-07（run-15 现场）：**不能用 GENERIC_READ|GENERIC_WRITE 去开只读挂载的卷** ——
     *   实测 `CreateFile('\\.\T:', 0xC0000000)` 直接失败、GetLastError=19 (ERROR_WRITE_PROTECT)，
     *   于是 "锁卷+卸载" 整条链根本没执行。改为只请求 GENERIC_READ：
     *   它仍是"直接访问打开的卷"（文档要求），且是非元数据权限 ⇒ 同时满足挂载触发的口径。 */
    IntPtr h = CreateFileW(path, 0x80000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
    if (h == (IntPtr)(-1)) { return new int[] { 0, Marshal.GetLastWin32Error(), -1 }; }
    uint r1 = 0;
    bool okL = DeviceIoControl(h, FsctlLockVolume, IntPtr.Zero, 0, IntPtr.Zero, 0, out r1, IntPtr.Zero);
    int lockCode = okL ? 0 : Marshal.GetLastWin32Error();
    uint r2 = 0;
    bool okD = DeviceIoControl(h, FsctlDismountVolume, IntPtr.Zero, 0, IntPtr.Zero, 0, out r2, IntPtr.Zero);
    int dismCode = okD ? 0 : Marshal.GetLastWin32Error();
    CloseHandle(h);
    return new int[] { 1, lockCode, dismCode };
  }
  /* OpenVol -> [ok?1:0, lastError]：卷设备能否被打开 */
  public static int[] OpenVol(string path) {
    IntPtr h = CreateFileW(path, 0x80000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
    if (h == (IntPtr)(-1)) { return new int[] { 0, Marshal.GetLastWin32Error() }; }
    CloseHandle(h);
    return new int[] { 1, 0 };
  }
  /* IsVolMounted -> [ok?1:0, lastError]：1005=UNRECOGNIZED_VOLUME（卷设备在、没人认领） */
  public static int[] IsVolMounted(string path) {
    IntPtr h = CreateFileW(path, 0x80000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
    if (h == (IntPtr)(-1)) { return new int[] { 0, Marshal.GetLastWin32Error() }; }
    uint ret = 0;
    bool ok = DeviceIoControl(h, FsctlIsVolumeMounted, IntPtr.Zero, 0, IntPtr.Zero, 0, out ret, IntPtr.Zero);
    int last = ok ? 0 : Marshal.GetLastWin32Error();
    CloseHandle(h);
    return new int[] { ok ? 1 : 0, last };
  }
  /* EnumDir -> [ok?1:0, countOnOk | win32OnFail]：枚举失败的精确 Win32 码 */
  public static int[] EnumDir(string path) {
    try {
      string[] a = System.IO.Directory.GetFileSystemEntries(path);
      return new int[] { 1, a.Length };
    } catch (System.Exception e) {
      return new int[] { 0, e.HResult & 0xFFFF };
    }
  }
}
public static class StfsUi {
  [DllImport("wtsapi32.dll", SetLastError = true)]
  static extern bool WTSQueryUserToken(uint sessionId, out IntPtr tok);
  [DllImport("advapi32.dll", SetLastError = true)]
  static extern bool GetTokenInformation(IntPtr tok, int cls, IntPtr buf, int len, out int need);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool LookupAccountSidW(string sys, IntPtr sid, System.Text.StringBuilder name, ref int cch, System.Text.StringBuilder dom, ref int cchDom, out int use);
  /* 控制台会话里登录用户的令牌；无交互登录用户时返回 IntPtr.Zero（明确失败，不伪造） */
  public static IntPtr UserToken(uint sessionId) {
    IntPtr t;
    if (!WTSQueryUserToken(sessionId, out t)) { Last = Marshal.GetLastWin32Error(); return IntPtr.Zero; }
    Last = 0; return t;
  }
  public static string TokenUser(IntPtr tok) {
    int need = 0; GetTokenInformation(tok, 1, IntPtr.Zero, 0, out need);
    if (need <= 0) return "";
    IntPtr buf = Marshal.AllocHGlobal(need);
    try {
      int got;
      if (!GetTokenInformation(tok, 1, buf, need, out got)) return "";
      IntPtr sid = Marshal.ReadIntPtr(buf);
      var nm = new System.Text.StringBuilder(256); var dm = new System.Text.StringBuilder(256);
      int cn = 256, cd = 256; int use;
      if (!LookupAccountSidW(null, sid, nm, ref cn, dm, ref cd, out use)) return "";
      return dm.ToString() + "\\" + nm.ToString();
    } finally { Marshal.FreeHGlobal(buf); }
  }

  [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
  public struct SI { public int cb; public string r1; public string desktop; public string title; public int dx; public int dy; public int cx; public int cy; public int x; public int y; public int fill; public int flags; public short show; public short r2; public IntPtr r3; public IntPtr in2; public IntPtr out2; public IntPtr err2; }
  public struct PI { public IntPtr hp; public IntPtr ht; public int pid; public int tid; }
  [DllImport("kernel32.dll")] public static extern uint WTSGetActiveConsoleSessionId();
  [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool CreateProcessAsUser(IntPtr tok, string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, int flags, IntPtr env, string cwd, ref SI si, out PI pi);
  [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern bool LogonUserW(string u, string d, string p, int type, int prov, out IntPtr tok);
  [DllImport("advapi32.dll", SetLastError = true)]
  static extern bool SetTokenInformation(IntPtr tok, int cls, ref uint info, int len);
  [DllImport("advapi32.dll", SetLastError = true)]
  static extern bool DuplicateTokenEx(IntPtr tok, int access, IntPtr sa, int itype, int ttype, out IntPtr dup);
  [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int l; public int t; public int r; public int b; }
  public static int Last = 0;
  public static uint ConsoleSession() { return WTSGetActiveConsoleSessionId(); }
  public static int ScreenW() { return GetSystemMetrics(0); }
  public static int ScreenH() { return GetSystemMetrics(1); }
  /* 用给定令牌在指定桌面启动进程；返回 0=成功 */
  public static int StartWith(IntPtr srcTok, string cmdline, string desktop, out int pid) {
    pid = 0; IntPtr dup; Last = 0;
    if (!DuplicateTokenEx(srcTok, 0x000F01FF, IntPtr.Zero, 2, 1, out dup)) { Last = Marshal.GetLastWin32Error(); return Last; }
    try {
      SI si = new SI(); si.cb = Marshal.SizeOf(typeof(SI)); si.desktop = desktop;
      PI pi;
      if (!CreateProcessAsUser(dup, null, cmdline, IntPtr.Zero, IntPtr.Zero, false, 0x08000000, IntPtr.Zero, null, ref si, out pi)) { Last = Marshal.GetLastWin32Error(); return Last; }
      pid = pi.pid; CloseHandle(pi.hp); CloseHandle(pi.ht); return 0;
    } finally { CloseHandle(dup); }
  }
  /* 备用路径：本地用户登录 + 把令牌会话改成控制台会话 + 在该桌面启动 */
  public static int LogonAndStart(string user, string pwd, string cmdline, string desktop, out int pid) {
    pid = 0; IntPtr tok; Last = 0;
    if (!LogonUserW(user, ".", pwd, 2, 0, out tok)) { Last = Marshal.GetLastWin32Error(); return Last; }
    try {
      uint ses = WTSGetActiveConsoleSessionId();
      if (!SetTokenInformation(tok, 12, ref ses, 4)) { Last = Marshal.GetLastWin32Error(); return Last; }
      return StartWith(tok, cmdline, desktop, out pid);
    } finally { CloseHandle(tok); }
  }
  /* helper 报告窗口三连（由 helper 自己调用；这里只暴露给 PS 的 P/Invoke 备用） */
  /* uStfs.dll 加载自检：System32 里放好后必须能 LoadLibrary 且导出存在 */
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
  static extern IntPtr LoadLibraryW(string p);
  [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Ansi)]
  static extern IntPtr GetProcAddress(IntPtr h, string name);
  public static int ProbeDll(string path, string export) {
    IntPtr h = LoadLibraryW(path);
    if (h == IntPtr.Zero) { Last = Marshal.GetLastWin32Error(); return Last; }
    IntPtr f = GetProcAddress(h, export);
    if (f == IntPtr.Zero) { Last = Marshal.GetLastWin32Error(); return 1; }
    Last = 0; return 0;
  }
  public static int WindowInfo(IntPtr hwnd, out int vis, out int l, out int t, out int r, out int b, out uint pid) {
    vis = 0; l = t = r = b = 0; pid = 0; RECT rc;
    if (!IsWindowVisible(hwnd)) { Last = Marshal.GetLastWin32Error(); return 1; }
    if (!GetWindowRect(hwnd, out rc)) { Last = Marshal.GetLastWin32Error(); return 2; }
    GetWindowThreadProcessId(hwnd, out pid);
    vis = 1; l = rc.l; t = rc.t; r = rc.r; b = rc.b; Last = 0; return 0;
  }
}
public static class StfsProbe {
  static readonly object Gate = new object();
  static Thread Active;
  public static bool WriteOpen(string path, int timeoutMs) {
    lock (Gate) { if (Active != null && Active.IsAlive) return false; }
    bool ok = false;
    Thread t = new Thread(delegate() {
      try { using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.None)) { ok = true; } }
      catch { ok = false; }
    });
    t.IsBackground = true;
    lock (Gate) { Active = t; }
    t.Start();
    if (!t.Join(timeoutMs)) return false;
    return ok;
  }
}
'@
$script:DvOk = $false
function EnsureDv() {
  if ($script:DvOk) { return $true }
  try {
    if (($null -eq ('StfsW' -as [type])) -or ($null -eq ('StfsPriv' -as [type])) -or ($null -eq ('StfsVol' -as [type]))) { Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop | Out-Null }
    $script:DvOk = $true
  } catch { $script:DvOk = $false; W ('Dv: Add-Type 失败 ⇒ 判据将偏红：' + $_.Exception.Message) }
  return $script:DvOk
}
function DevList() {
  $r = @()
  if (EnsureDv) {
    # DevSeq is monotonically increasing; prefer the driver's authoritative value.
    $cands = @()
    try {
      $dd = Diag $KD
      if ($null -ne $dd.DevSeq) { $cands += [int]$dd.DevSeq }
    } catch { }
    foreach ($i in 0..255) { $cands += $i }
    foreach ($i in ($cands | Select-Object -Unique)) {
      $p = '\\?\GLOBALROOT\Device\StfsVolume' + $i
      try { [StfsW]::Ls($p) | Out-Null; if ([StfsW]::Last -eq 0) { $r += $i } } catch { }
    }
  }
  return $r
}

# ---- 心跳（宿主 hits.txt 可见每一步时间戳）----
function HBN([string]$m) {
  try {
    $f = "$DIR\hb-$PID.txt"
    ('[' + (Get-Date).ToString('HH:mm:ss') + '] ' + $m) | Out-File -FilePath $f -Encoding utf8
    $swHb = [System.Diagnostics.Stopwatch]::StartNew()
    & curl.exe -s -m 10 -X POST --data-binary "@$f" ($script:HOST_URL + '/report/hb-' + $PID) | Out-Null
    $swHb.Stop()
    if ($LASTEXITCODE -ne 0) {
      $script:HBFAIL++
      BR ('hb-fail n=' + $script:HBFAIL + ' rc=' + $LASTEXITCODE + ' ms=' + [int]$swHb.ElapsedMilliseconds)
    } elseif ($swHb.ElapsedMilliseconds -ge 5000) {
      BR ('hb-slow ms=' + [int]$swHb.ElapsedMilliseconds)
    }
    # Do not synchronously upload the growing log from a heartbeat. A large log
    # can block curl below the guest storage stack and stall the worker itself;
    # the heartbeat POST above is the bounded progress channel.
    # ★B6-37-run15：心跳即租约续期（对照 RO L475-476）。持锁实例每跳一次就刷一次锁 mtime，
    #   于是「锁是否陈旧」只取决于持有者是否还活着 —— 不再因 worker 合法长跑而误判陈旧被接管，
    #   也就不会出现「接管者 sc stop+sc delete 污染服务」的级联。
    if ($script:lock) {
      try { if ($script:claimed -or ((Get-Content $script:lock -Raw -ErrorAction Stop) -match ("^" + $PID + " "))) { (Get-Item $script:lock).LastWriteTime = Get-Date } } catch { }
    }
  } catch { }
}
function HB([string]$m) { W ('HB ' + $m); HBN $m }
# ★2026-11-09（现场取证）：worker 会在**单点**被带走（看门狗活着、worker 死），进程内心跳留不下证据。
#   面包屑写盘 + 由看门狗每 5 s 把 br.txt 一并 POST ⇒ 即使 worker 立刻死，也能看到它最后走到哪一行。
function BR([string]$m) {
  try { ((Get-Date).ToString('HH:mm:ss') + ' ' + $m) | Out-File -FilePath "$DIR\br.txt" -Append -Encoding utf8 } catch { }
}

$ps = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"

# ---- 0.1 全局异常兜底：任何终止性异常都留下可判定报告并退出（RO 版同款纪律）----
function PostReport([string]$fatal) {
  try {
    if (-not $script:claimed) {
      try { W ('未持锁实例不写报告：fatal=' + $fatal) } catch { }
      return $false
    }
    if ($null -eq $R) { $R = @{ agent = @{} } }
    if ($null -eq $R.agent) { $R.agent = @{} }
    if ($fatal) { $R.agent.fatal = $fatal }
    $R.agent.post_at = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
    if (-not $R.agent.done) { $R.agent.done = $R.agent.post_at }
    ($R | ConvertTo-Json -Depth 12) | Out-File -FilePath $REPORT -Encoding utf8
    $sent = $false
    for ($i = 0; $i -lt 30; $i++) {
      & curl.exe -s -m 30 -X POST --data-binary "@$REPORT" ($script:HOST_URL + '/report/drv-write-e2e') | Out-Null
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
  try { W ('!!! 未处理异常 ' + $_.Exception.GetType().Name + ': ' + $_.Exception.Message) } catch { }
  try { HB ('fatal ' + $_.Exception.GetType().Name) } catch { }
  try { PostReport ('异常 ' + $_.Exception.GetType().Name + ': ' + $_.Exception.Message) | Out-Null } catch { }
  try { Uplog } catch { }
  try { Release-AgentLock } catch { }
  exit 9
}

W ('=== agent start ' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss') + ' ===')

# ---- 0. One live owner: OS-held handle, including during bootstrap. ----
$lock = "$DIR\agent.lock"
$script:lock = $lock
$claim = $false
$lockRounds = if ($script:launchRole -eq 'worker') { 60 } else { 1 }
for ($k = 0; $k -lt $lockRounds -and -not $claim; $k++) {
  $claim = Enter-AgentLock $lock
  if (-not $claim -and $k + 1 -lt $lockRounds) { Start-Sleep -Seconds 2 }
}
if (-not $claim) {
  HB 'lock busy: another live process owns the open handle'
  exit 0
}
$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
if ($PSCommandPath -and (Test-Path -LiteralPath $PSCommandPath) -and ([IO.Path]::GetFullPath($PSCommandPath) -ne [IO.Path]::GetFullPath($SELF))) {
  if ((-not (Test-Path $SELF)) -or ((Hash $SELF) -ne (Hash $PSCommandPath))) {
    Copy-Item -LiteralPath $PSCommandPath -Destination $SELF -Force -ErrorAction Stop
  }
}
$script:workerPriv = ($script:launchRole -eq 'worker')
$R = @{ agent = @{}; fetch = @{}; caps = @{}; ro = @{}; rw = @{} }
# 2026-11-08：第一件事就先发一次心跳。以前第一条 HB 在拿锁之后，于是「没心跳」分不清
#   「脚本根本没跑起来」和「跑起来但锁冲突退出」。这一条把两者分开，不改变任何判据。
# ★只读探针（deploy-probe-only）：不做任何部署/写盘，只读 dev_state/problem/build 并上报。
if ($script:DEPLOY_PROBE_ONLY) {
  $pd = @{}
  try {
    $devs = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { ($_.InstanceId -like 'ROOT\StfsVolume*') -or ($_.Service -eq 'stfsvol') })
    if ($devs.Count -gt 0) {
      $pd.dev_state = [string]$devs[0].Status
      $pd.prov_dev_problem = [string]$devs[0].Problem
      $pd.prov_dev_problem_desc = [string]$devs[0].ProblemDescription
      $pd.prov_dev_instance = [string]$devs[0].InstanceId
    }
  } catch { $pd.err = $_.Exception.Message }
  try { $pd.build = [string]((Diag $KD)['ProvBuildId']) } catch { }
  $pd.base_mark_phase = 'probe'
  try { Post 'deploy-base' ($pd | ConvertTo-Json -Compress) } catch { }
  exit 0
}
try { HB 'p0 alive (pre-lock)' } catch { }
HB 'p0 lock'

# ---- 0.5 特权自备（RO 版同款：diskpart/Mount-DiskImage 硬前提 SeManageVolumePrivilege；
#      令牌里没有 ⇒ 就地把特权授给 S-1-5-18 与 S-1-5-32-544 后重启一次刷新令牌）----
$PGF = "$DIR\priv.granted"
if (-not (Test-Path $PGF)) {
  try {
    HB 'p0.5 secedit 开始'
    $pi = "$DIR\priv.inf"; $pi2 = "$DIR\priv2.inf"; $pdb = "$DIR\priv.sdb"; $plg = "$DIR\priv.log"
    Native 'secedit.exe' @('/export', '/cfg', $pi, '/areas', 'USER_RIGHTS') | Out-Null
    if (Test-Path $pi) {
      $t = Get-Content $pi -Raw
      $line = 'SeManageVolumePrivilege = *S-1-5-18,*S-1-5-32-544'
      if ($t -match '(?m)^\s*SeManageVolumePrivilege\s*=') { $t2 = $t -replace '(?m)^\s*SeManageVolumePrivilege\s*=.*$', $line }
      else { $t2 = $t.TrimEnd() + [Environment]::NewLine + $line + [Environment]::NewLine }
      [IO.File]::WriteAllText($pi, $t2, [Text.Encoding]::Unicode)
      $g = Native 'secedit.exe' @('/configure', '/db', $pdb, '/cfg', $pi, '/areas', 'USER_RIGHTS', '/log', $plg)
      Native 'secedit.exe' @('/export', '/cfg', $pi2, '/areas', 'USER_RIGHTS') | Out-Null
      $v = if (Test-Path $pi2) { Get-Content $pi2 -Raw } else { '' }
      $rb = [bool]($v -match '(?m)^\s*SeManageVolumePrivilege\s*=\s*.*S-1-5-18')
      W ('p0.5 特权自备：secedit rc=' + $g.rc + ' 回读含S-1-5-18=' + $rb)
      HB ('p0.5 priv grant rc=' + $g.rc + ' readback=' + $rb)
      if ($rb) { ('granted ' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) | Out-File -FilePath $PGF -Encoding utf8 }
    } else { W 'p0.5 特权自备：secedit 导出失败（无 INF）' }
  } catch { W ('p0.5 特权自备异常：' + $_.Exception.Message) }
}
# 令牌刷新门（RO 版同款「自举重启」）：secedit 改的是**策略**；当前进程令牌是开机时建的，
# 特权不在令牌里 ⇒ diskpart/Mount-DiskImage 走 vds 会 CO_E_SERVER_EXEC_FAILURE(0x80080005)。
# 令牌真值用 whoami /priv 读（特权名不随语言变），确认不在就重启一次（最多一次，靠标记文件）。
BR 'p0.5 whoami begin'
$pvt = (Native 'whoami.exe' @('/priv') 30000).out
BR 'p0.5 whoami end'
$tokHas = [bool]($pvt -match 'SeManageVolume')
W ('p0.5 本实例令牌特权（whoami 原文）：' + (Clip $pvt 900))
HB 'p0.5 whoami 完成，即将 TaskWhoami'
BR 'p0.5 TaskWhoami begin'
$tvt = TaskWhoami
BR 'p0.5 TaskWhoami end (unprobed unless changed)'
HB 'p0.5 TaskWhoami 完成'
$taskHas = [bool]($tvt -match 'SeManageVolume')
W ('p0.5 计划任务宿主令牌 SeManageVolume=' + $taskHas + ' | ' + (Clip $tvt 900))
$R.priv = @{ flag = (Test-Path $PGF); token = $tokHas; task_token = $taskHas; whoami = (Clip $pvt 900); task_whoami = (Clip $tvt 900) }
W ('p0.5 令牌特权 SeManageVolume=' + $tokHas + ' 任务宿主=' + $taskHas)
HB ('p0.5 token SeManageVolume=' + $tokHas + ' task=' + $taskHas + ' hb_fail_n=' + $script:HBFAIL)
# ★B6-72-run48：worker 进程身份取证。run44/46 的 attach 成功、run47 的 attach 期间被静默终止，
#   RO 版在同一环境却全程绿 ⇒ 差异只可能在 worker 进程的会话/桌面/完整性身份上。此前没把这些字段落盘，
#   无法与 RO 对照。这里只用内置 API（不起子进程、不碰 Storage），零成本取证。
try {
  $ip = [System.Diagnostics.Process]::GetCurrentProcess()
  $inJobText = 'not-loaded'
  if ($null -ne ('StfsPriv' -as [type])) { $inJobText = [string][StfsPriv]::InJob() }
  $idt = 'sess=' + $ip.SessionId + ' user=' + ([System.Security.Principal.WindowsIdentity]::GetCurrent().Name) + ' job=' + $inJobText + ' pid=' + $PID + ' role=' + $script:launchRole
  W ('p0.5 身份：' + $idt)
  HB ('p0.5 id ' + $idt)
  # ★B6-75-run50（P5）：把「是否整机重启」变成可判事实。此前 $R.agent.boot 采了却从不输出，
  #   五轮都没人看出「静默终止」其实是蓝屏重启后进程树整体消失。uptime 很小 ⇒ 刚重启。
  try { HB ('p0.5 boot uptime_min=' + [int]([Environment]::TickCount64 / 60000) + ' now=' + (Get-Date).ToString('HH:mm:ss')) } catch { }
} catch { HB ('p0.5 id 取证失败：' + $_.Exception.Message) }
# ★B6-83-run61：**只有 worker 才考虑自举重启**。fire 没有 SeManageVolume 是**正常且预期**的
#   （它本来就靠 GoD 复制 winlogon 令牌建 worker），对它重启毫无意义。
#   run59/60 死循环根因：fire 同时满足三个条件 ⇒ 每次 boot 都判定「需要重启」；
#   而 priv.reboot 标记写在 C:\stfs\（VM 是 snapshot=on）⇒ 重启后立刻还原、标记消失 ⇒ 再判定再重启，
#   永远到不了 p1/p3（现场：p0.5 TaskWhoami 完成之后反复出现新实例）。
#   双保险：本次 boot 的 uptime < 3 分钟 ⇒ 刚重启过，不再重启。
$bootUpMin = [int]([Environment]::TickCount64 / 60000)
# ★硬规则（run83/84/86/88 现场）：**guest 绝不自杀式重启，重启只由宿主驱动**。
#   旧代码在这里 shutdown /r；而 priv.reboot 标记在 snapshot=on 的 C:\stfs 里重启即消失 ⇒
#   uptime>=3 又成立 ⇒ 无限重启，表现是 p0.5 之后 stage 不再前进、出现多个 guest PID。
#   现在：deploy/probe 模式直接跳过；其它模式只**请求**宿主重启（HB reboot_request=1）并退出。
$script:selfRebootBlocked = 0
if ((-not $tokHas) -and $script:workerPriv -and ($bootUpMin -ge 3) -and (-not (Test-Path "$DIR\priv.reboot"))) {
  $script:selfRebootBlocked = 1
  if ($script:DEPLOY_ONLY -or $script:DEPLOY_PROBE_ONLY) {
    W 'p0.5 deploy/probe：拒绝自举重启（重启只由宿主驱动）'
    HB 'prov_self_reboot_blocked=1 reason=deploy_only'
  } else {
    ('requested ' + (Get-Date).ToString('s')) | Out-File -FilePath "$DIR\priv.reboot" -Encoding utf8
    W 'p0.5 令牌缺特权 ⇒ 请求宿主重启（agent 不自行 shutdown）'
    HB 'reboot_request=1'
    HB 'prov_self_reboot_blocked=1 reason=request_only'
    try { $R.agent.reboot_request = 1 } catch { }
    Uplog -withPid
    Release-AgentLock
    exit 0
  }
}
if ((-not $tokHas) -and (-not $script:workerPriv) -and ($env:STFS_DETACHED -ne '1')) {
  # 重启后令牌仍缺（w#1108 现场）⇒ 走 RO 版通道 D：复制 winlogon 完整令牌建 worker 副本，
  # 副本拿锁后跑完整主流程（p0.5 重入时 STFS_DETACHED=1 ⇒ 直接跳过本段不递归）。
  # task-27：host 生成的**一次性**凭据随 job 暂存为 ui-cred.txt；这里只落地账号，绝不回写/打印口令
  try {
    $credPath = "$DIR\ui-cred.txt"
    $uiUser = 'Administrator'
    $uiPwd = ''
    if (Test-Path -LiteralPath $credPath) {
      foreach ($ln in @(Get-Content -LiteralPath $credPath)) {
        if ($ln -match '^user=(.*)$') { $uiUser = $Matches[1].Trim() }
        elseif ($ln -match '^pass=(.*)$') { $uiPwd = $Matches[1].Trim() }
      }
    }
    if ($uiPwd) {
      $null = & net.exe user $uiUser $uiPwd 2>&1
      $null = & net.exe user $uiUser /active:yes 2>&1
      $script:uiUser = $uiUser
      HB ('ui-login-ready stage=p0.5 user=' + $uiUser + ' cred_path=' + $credPath)
      W ('p0.5 ui-login-ready user=' + $uiUser)
    } else { HB 'ui-login-failed stage=p0.5 reason=ui-cred-missing path=' }
  } catch { HB ('ui-login-prepare-failed: ' + $_.Exception.Message) }
  W 'p0.5 重启后令牌仍缺 ⇒ 通道 D：复制 winlogon 令牌建 worker 副本'
  HB 'p0.5 token still missing ⇒ GoD'
  try {
    $sl = Native 'sc.exe' @('start', 'seclogon') 30000; W ('p0.5 GoD seclogon rc=' + $sl.rc)
    if ($null -eq ('StfsPriv' -as [type])) { Add-Type -TypeDefinition $cs -Language CSharp -ErrorAction Stop | Out-Null }
    if ($script:launchRole -ne 'firehost') {
      # Launch PowerShell directly; match WMI ProcessId to this nonce's record.
      $nonce = [Guid]::NewGuid().ToString('N')
      $dcli = '"' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" firehost ' + $nonce
      Release-AgentLock
      $created = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = $dcli } -ErrorAction Stop
      HB ('p0.5 WMI rc=' + $created.ReturnValue + ' child=' + $created.ProcessId + ' nonce=' + $nonce)
      $hostReady = $false
      if ([int]$created.ReturnValue -eq 0) {
        for ($i = 0; $i -lt 45; $i++) {
          if (Test-AgentHandoff $DIR 'firehost' $nonce ([int]$created.ProcessId)) { $hostReady = $true; break }
          if (($i % 10) -eq 0) { HB ('p0.5 wait WMI child=' + $created.ProcessId + ' i=' + $i) }
          Start-Sleep -Seconds 2
        }
      }
      HB ('p0.5 WMI handoff ready=' + $hostReady + ' child=' + $created.ProcessId)
      # On timeout do not overwrite a child's lock. Later fires must acquire it.
      exit 0
    }
    $nonce = [Guid]::NewGuid().ToString('N')
    $wc = '"' + $ps + '" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + $SELF + '" worker ' + $nonce
    $gd = [StfsPriv]::GoD($wc)
    W ('p0.5 GoD=' + $gd + ' nonce=' + $nonce)
    $landed = $false
    $workerPid = 0
    if ($gd -match 'pid=(\d+)') { $workerPid = [int]$Matches[1] }
    for ($i = 0; $i -lt 60 -and $workerPid -gt 0; $i++) {
      if (Test-AgentHandoff $DIR 'worker' $nonce $workerPid) { $landed = $true; Release-AgentLock; break }
      if (($i % 10) -eq 0) { HB ('p0.5 wait worker nonce=' + $nonce + ' i=' + $i) }
      Start-Sleep -Seconds 1
    }
    W ('p0.5 GoD 交棒 worker 落标记=' + $landed)
    HB ('p0.5 GoD handoff landed=' + $landed)
    if ($landed) {
      # ★B6-48-run25：fire 侧独立观察者 —— 关掉「worker 进程树被终止」与「session 级清理」的二义性。
      #   看门狗是 worker 的**子进程**，两者一起消失时无法判断是父进程被 terminate 连坐，还是环境级
      #   清理。观察者由 fire 启动，fire 退出后它成为孤儿、不在 worker 的进程树里：
      #     · 若 worker 死后观察者仍持续写 alive=False ⇒ worker 是**单独**被终止（进程树/Job 连坐）；
      #     · 若观察者也同时停笔 ⇒ 是 session/桌面级清理或整机级事件。
      try {
        $OBP = "$DIR\stfs_ob.ps1"
        $obBody = @'
param([int]$WP, [string]$D2, [string]$H2)
$t0 = Get-Date
while ($true) {
  $a = ((Get-Process -Id $WP -ErrorAction SilentlyContinue) -ne $null)
  $el = [int]((Get-Date) - $t0).TotalSeconds
  $l = (Get-Date).ToString('HH:mm:ss') + ' ob w=' + $WP + ' alive=' + $a + ' up=' + $el
  try { $l | Out-File -FilePath ("$D2\ob-$WP.txt") -Append -Encoding utf8 } catch { }
  try { & curl.exe -s -m 8 -X POST --data-binary ("@$D2\ob-$WP.txt") ($H2 + '/ob-' + $WP) | Out-Null } catch { }
  Start-Sleep -Seconds 3
  if ((-not $a) -and ($el -gt 240)) { break }
}
'@
        [IO.File]::WriteAllText($OBP, $obBody, (New-Object Text.UTF8Encoding($true)))
        $wpid = 0
        if ($gd -match 'pid=(\d+)') { $wpid = [int]$Matches[1] }
        if ($wpid -gt 0) {
          Start-Process $ps -ArgumentList @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $OBP, '-WP', $wpid, '-D2', $DIR, '-H2', $H) -WindowStyle Hidden
          W ('p0.5 观察者已启动 ob-w=' + $wpid)
          HB ('p0.5 observer started w=' + $wpid)
        } else { W ('p0.5 观察者：无法从 GoD 结果解析 worker pid（' + (Clip $gd 160) + '）') }
      } catch { W ('p0.5 观察者启动失败：' + $_.Exception.Message) }
      # 交棒成功：fire 让位（**必须释放锁**，否则 worker 永远抢不到锁 ⇒ 死锁）
      Release-AgentLock
      $script:claimed = $false
    } else {
      W 'p0.5 worker acknowledgement timed out; process exit releases the handle'
    }
  } catch { W ('p0.5 GoD 异常：' + $_.Exception.Message) }
  Uplog -withPid
  exit 0
}

# ---- 1. 取件清单（带重试：onstart 早于网络就绪是常态）----
$job = $null
for ($i = 0; $i -lt 40; $i++) {
  & curl.exe -s -m 30 -o "$DIR\job.txt" "$H/job.txt" | Out-Null
  if ((Test-Path "$DIR\job.txt") -and ((Get-Item "$DIR\job.txt").Length -gt 0)) { $job = Get-Content "$DIR\job.txt" -Raw; break }
  Start-Sleep -Seconds 30
}
if ($null -eq $job) { W '清单取不到（宿主未服务）⇒ 静默退出'; Release-AgentLock; exit 0 }
$wanted = @()
foreach ($ln in ($job -split '[\r\n]+')) {
  $t = $ln.Trim()
  if ($t.StartsWith('put ')) { $f = ($t -split '\s+'); $wanted += @{ name = $f[1]; sha = $f[2] } }
}
W ('清单 ' + $wanted.Count + ' 件')

  $script:wInJob = $false
  if ($null -ne ('StfsPriv' -as [type])) { try { $script:wInJob = [StfsPriv]::InJob() } catch { } }
  HB ('p1 job ' + $wanted.Count + ' inJob=' + $script:wInJob)

# ---- 2. 幂等：作业身份 = sha256(job.txt 并 agent 字节)；同作业已完成则退出 ----
$sha = [Security.Cryptography.SHA256]::Create()
$ms = New-Object IO.MemoryStream
foreach ($buf in @([Text.Encoding]::UTF8.GetBytes($job), [IO.File]::ReadAllBytes($SELF))) { $ms.Write($buf, 0, $buf.Length) }
$jid = ([BitConverter]::ToString($sha.ComputeHash($ms.ToArray())) -replace '-', '').ToLower()
$ljob = if (Test-Path "$DIR\last_wjob.txt") { (Get-Content "$DIR\last_wjob.txt" -Raw).Trim() } else { '' }
if (($jid -eq $ljob) -and (Test-Path $REPORT)) {
  W '同作业已完成 ⇒ 退出'; Release-AgentLock; exit 0
}
$R.agent = @{ id = $jid; stamp = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss') }
try {
  $osb = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop
  $R.agent.boot = $osb.LastBootUpTime.ToString('yyyy-MM-dd HH:mm:ss')
} catch { $R.agent.boot = '(读不到)' }

  # ★B6-84-run62：**把 vds 拉起提前到 p3 取件之前**。
  #   run61 硬证据：worker #2344 的最后心跳是 `p3 fetch stfs-badmagic.sys ok=True`（取件前两件成功），
  #   第三件是 medium.vhd —— 取件前会走 ImgAttachedSafe → DetachVhd（B6-37 的"取件前摘干净"），
  #   而 DetachVhd 经 vds，此时 vds 还停着（原本要到 p5 才拉起）⇒ 卡在 detach 链上。
  #   故在任何 Storage 操作之前就把 vds 拉起；p5 处的判定逻辑保留（判据要求首次 attach 前 vds Running）。
  $vdsEarly = StartDetached 'sc.exe' @('start', 'vds')
  HBN ('p3 vds early launch_rc=' + $vdsEarly.rc + ' pid=' + $vdsEarly.pid + ' err=' + $vdsEarly.err)

# ---- 3. 取件并逐件校验 sha256（坏件绝不用）----
foreach ($w in $wanted) {
  $dst = $DIR + '\' + $w.name
  $ok = $false
  # ★B6-37（修 run13 连锁失败）：上一轮卡死的 worker 会把 medium.vhd 留在"已附加"状态，
  #   文件被 VHD 驱动独占 ⇒ 本次 curl -o 写不进去 ⇒ sha 不匹配 ⇒ 「取件校验失败 ⇒ 中止」
  #   ⇒ 之后每一轮都重复同一失败（run13 就这样空转到 3600 s 超时，宿主只见 ConnectionReset）。
  #   处理：取件前先把介质**摘干净**（有界等待可写；仍不可写则如实记，交给后面判据）。
  if ($w.name -eq 'medium.vhd') {
    # Fast path is deliberately hash-first: on a clean snapshot the local
    # medium already matches the content-addressed manifest.  Querying
    # Get-DiskImage before that read can re-enter a stale VHD/Storage stack and
    # strand this process before the bounded child runner is even entered.
    $preHash = Hash $dst
    if ($preHash -ne $w.sha) {
      # ★B6-70-run46：只有内容不匹配时才查询挂载真值（in-proc 在挂载态会卡死）。
      $st = ImgAttachedSafe $dst
      if ($st -eq $true) {
        W '取件前发现介质仍处于已附加状态 ⇒ 先摘除'
        $dd = DetachVhd $dst
        W ('取件前摘除 rc=' + $dd.rc + ' how=' + $dd.how)
        $null = WaitFree $dst 30
      }
      # ★B6-37：RO 阶段给介质打过全新磁盘签名 ⇒ 本地 sha 与清单不再相等。先尝试把原签名**还原**，
      #   还原后若与清单 sha 一致就不必重下 152 MB，也保证"取件 sha256 == 清单"判据仍逐字节成立。
      if (Test-Path $SIGBAK) {
        try {
          $orig = [IO.File]::ReadAllBytes($SIGBAK)
          if ($null -ne $orig -and $orig.Length -eq 4) {
            $rs = WriteSig $dst $orig
            W ('取件前还原原磁盘签名 sha=' + $rs)
          }
        } catch { W ('还原原磁盘签名失败：' + $_.Exception.Message) }
      }
    }
  }
  if ((Hash $dst) -eq $w.sha) { $ok = $true; W ('取件 ' + $w.name + ' 本地已有且 sha 匹配 ⇒ 跳过下载') }
  # ★B6-85：medium.vhd 优先从宿主挂进来的只读虚拟盘复制（virtio 本地读，比 slirp 快一个数量级）。
  if (-not $ok -and $w.name -eq 'medium.vhd') {
    $dn = CopyFromLocalDisk $dst 152044032 $w.sha
    HBN ('p3 localdisk n=' + $dn + ' ok=' + ($dn -gt 0))
    if ($dn -gt 0) { $ok = $true; W ('取件 ' + $w.name + ' 从本地盘#' + $dn + ' 复制并校验通过') }
  }
  for ($i = 0; $i -lt 3 -and -not $ok; $i++) {
    & curl.exe -s -m 900 -o $dst "$H/$($w.name)" | Out-Null
    if ((Hash $dst) -eq $w.sha) { $ok = $true; break }
  }
  $R.fetch[$w.name] = @{ sha256 = (Hash $dst); expect = $w.sha; ok = $ok }
  W ('取件 ' + $w.name + ' ok=' + $ok)
  if (-not $ok) { W '取件校验失败 ⇒ 中止'; Release-AgentLock; exit 1 }
  HBN ('p3 fetch ' + $w.name + ' ok=' + $ok)
}
HB 'p3 fetch done'
# ★B6-77（E2，采纳 rw-e2e-draft 建议）：把「上次是否蓝屏重启」变成可判事实。
#   之前的「静默终止」假设从未取证；BugCheck(1001)/Kernel-Power(41)/意外关机(6008) 一旦出现，
#   就证明 worker 是被整机重启带走的，而不是被谁杀了进程。查询有 30 s 硬上界，失败不影响主流程。
try {
  $evt = RunCap 'wevtutil.exe' @("qe", "System", "/q:*[System[(EventID=1001 or EventID=41 or EventID=6008)]]", "/c:6", "/rd:true", "/f:text") 30000
  $evtTxt = ([string](($evt.out | Out-String))).Trim()
  if (-not $evt.to) { $evtTxt | Out-File -FilePath "$DIR\forensics-evt.txt" -Encoding utf8 }
  HB ('p3 evt rc=' + $evt.rc + ' to=' + $evt.to + ' len=' + $evtTxt.Length)
} catch { HBN ('p3 evt 取证失败：' + $_.Exception.Message) }
# ★B6-63（run39/41 实验已完成：证明 attach 可用、根因在 ImgAttached 幂等检查）——早期探测已移除。
# ---- 4. 装驱动副本（无签名变体：写版只要一个可加载签名驱动）----
$want = "$DIR\stfs.sys"
$inst = "$DRV\stfs.sys"
$wantFsd = "$DIR\stfs-fsd.sys"
$instFsd = "$DRV\stfs-fsd.sys"
# ★2026-11-08（防御性校验，事故驱动）：原来这里是 `Copy-Item -Force` 且**没有 -ErrorAction Stop、
#   也没有复制后的校验** —— 旧驱动仍被加载时复制会失败，只写一条错误就继续跑，结果**整轮用旧驱动**：
#   harness 明明构建了 325,008 B 的新映像，客机里一直是 323,472 B 的旧映像，十几轮的驱动改动全部无效。
#   ⇒ 复制必须 Stop 失败可见，且**复制后按 sha256 复核**，不一致就 fail-closed 中止本轮。
# ★2026-11-08（run-33 现场，真实根因）：p4 的复制已经是 fail-closed 的，但**上一轮 p4 自己造出来的
#   root-enumerated provider devnode 会跨重启存活**，开机时 PnP 就按 INF 的 Service=stfsvol
#   把 `System32\drivers\stfs.sys` 装进内核 ⇒ 文件被锁 ⇒ 新映像永远复制不进去。
#   run-33 的观测：`复制 drivers\stfs.sys 失败：正由另一进程使用` + 副本 sha 不一致 ⇒ 整轮 C1/C2 全 None
#   （错的是 fail-closed 守住了，不是它判错）。真实修法是在复制前用 PnP 正规通道把 devnode 剪掉，
#   而不是等"旧驱动自然卸掉"。判据不放宽：剪不掉就如实中止并写清原因。
$prePurge = @{ sids = @(); removed = @(); kept = @(); sids_left = @(); disabled = @(); services = @();
                ok = $false; err = ''; enum_src = ''; sids_present_after = @() }
try {
  $psx = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
  # ★task-19②（volid2 逐行读出来的假阴性）：旧计数只认
  #     InstanceId -like 'ROOT\StfsVolume*'  OR  Service -eq 'stfsvol'
  #   而标准 INF 安装是 **System 类** root 设备，PnP 实际把它落成 `ROOT\SYSTEM\####`
  #   （本脚本 2774 行自己就写死 `ROOT\SYSTEM\0001`）⇒ 真实存在的 devnode 被数成 0，
  #   于是"没有可禁用的设备" ⇒ 旧映像继续占着 stfs.sys，而计数还回报"干净"。
  #   现在同时认 ROOT\SYSTEM\####（按**设备描述** "StFS Volume" 认，与后面 devcon
  #   findall =System 的扫描口径一致），与 Get-PnpDevice 两源取并集，并记下用了哪些源。
  $enum = "Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { (`$_.InstanceId -like 'ROOT\StfsVolume*') -or (`$_.Service -eq 'stfsvol') -or ((`$_.InstanceId -like 'ROOT\SYSTEM\*') -and ((`$_.FriendlyName -match '(?i)StFS\s+Volume') -or (`$_.Service -eq 'stfsvol'))) } | ForEach-Object { `$_.InstanceId }"
  $pe = RunCap $psx @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-Command', $enum) 60000
  if ($pe.to) { $prePurge.err = 'enum-timeout' }
  foreach ($ln in (([string]$pe.out) -split '[\r\n]+')) {
    $t = $ln.Trim()
    if ($t -match '^ROOT\\') { $prePurge.sids += $t }
  }
  $prePurge.enum_src = 'Get-PnpDevice'
  # 第二源：devcon findall =System —— 对 **disabled 实例**仍会列出（Get-PnpDevice -PresentOnly
  # 在部分状态下列不出来）。描述匹配与下面 stale 扫描同一条正则，不另立口径。
  try {
    if (Test-Path -LiteralPath "$DIR\devcon.exe") {
      $fd0 = RunCapShell "$DIR\devcon.exe" @('findall', '=System') 30000
      foreach ($ln in ([string]$fd0.out -split '[\r\n]+')) {
        if ($ln -match '(?i)^(ROOT\\[A-Z0-9_]+\\[0-9A-F]+)\s*:\s*.*StFS\s+Volume') { $prePurge.sids += $Matches[1] }
      }
      $prePurge.enum_src = 'Get-PnpDevice+devcon-findall'
    }
  } catch { $prePurge.enum_src = 'Get-PnpDevice(devcon-findall-failed)' }
  $prePurge.sids = @($prePurge.sids | Select-Object -Unique)
  HB ('p4 pre-purge 候选 devnode n=' + @($prePurge.sids).Count + ' : ' + (@($prePurge.sids) -join '|'))
  # ★2026-11-09（run-100 现场）：**不再删 devnode**。
  #   删掉之后本轮只能走 `devcon install`，而那一步会弹"无法验证发布者"并永久卡住（多种组合都已验证）。
  #   保留基座镜像里已装好的 devnode，就能走"停服务 → 覆盖 stfs.sys → devcon restart"这条路，
  #   既不触发安装交互，又能让 PnP 从同一路径装载本轮新映像。
  # 2026-11-09 (run-102): keeping the devnode makes `sc stop` return 1052 (PnP driver not stoppable)
  # so the file stays locked. Correct move: **disable the device** (unloads the image -> file unlocked),
  # then **enable** it after the copy. No remove-device (that forces `devcon install`), no sc stop.
  # 2026-11-09: stop the FSD first. Disabling the provider while a volume is still mounted
  # has wedged the guest (frozen clock) more than once; with no mount there is nothing to fight over.
  try { Native 'sc.exe' @('stop', 'stfs') 20000 | Out-Null } catch { }
  for ($fk = 0; $fk -lt 8; $fk++) {
    $fq = Native 'sc.exe' @('query', 'stfs') 8000
    if ($fq.rc -ne 0) { break }
    if (($fq.out -join ' ') -notmatch 'RUNNING') { break }
    Start-Sleep -Milliseconds 500
  }
  foreach ($sid in @($prePurge.sids)) {
    # ★task-19②：**只禁用，不删除**。禁用会卸载映像（stfs.sys 解锁），devnode 本身留在
    #   PnP 里 ⇒ 下一轮它还在、A 路（INF 安装产物）可被长期验证。
    $dd2 = RunFileBounded 'pnputil.exe' @('/disable-device', $sid) 60000
    # 2026-11-09: pnputil disable can return 0 while the driver stays loaded; try devcon too.
    $dd3 = RunFileBounded "$DIR\devcon.exe" @('disable', ('@' + $sid)) 60000
    HB ('p4 pre-purge devcon-disable ' + $sid + ' rc=' + $dd3.rc + ' to=' + $dd3.to)
    HB ('p4 pre-purge disable ' + $sid + ' rc=' + $dd2.rc + ' to=' + $dd2.to)
    $prePurge.kept += $sid
    $prePurge.disabled += @{ sid = $sid; rc = [int]$dd2.rc; devcon_rc = [int]$dd3.rc }
  }
  Start-Sleep -Milliseconds 800
  # 2026-11-09: when the devnode is already gone the *service* may still hold stfs.sys;
  # fall back to sc stop + wait so the copy can succeed.
  for ($k2 = 0; $k2 -lt 12; $k2++) {
    $q4 = Native 'sc.exe' @('query', 'stfsvol') 10000
    if ($q4.rc -ne 0) { break }
    if (($q4.out -join ' ') -notmatch 'RUNNING') { break }
    Native 'sc.exe' @('stop', 'stfsvol') 20000 | Out-Null
    Start-Sleep -Milliseconds 700
  }
  $prePurge.stop_fallback = 'done'

  # ★2026-11-08（provider 长期陈旧的根源）：p4 用的是 pnputil /add-driver + /add-device，
  #   PnP 会把 stfs.inf 与它的 .sys **复制进 DriverStore**（FileRepository），装载用的可能是
  #   那一份而不是 drivers\ 下我们刚更新的。于是 drivers\stfs.sys 显示"已更新"，内核里跑的
  #   仍是旧映像（这正是 BuildTag 探针在报告里始终不出现的头号嫌疑）。
  #   做法：pre-purge 阶段把已发布的 stfs.inf 包整体删掉（/uninstall /force），下一轮 add-driver
  #   会重新拷一份新的 .sys 进 DriverStore。
  # run-57 硬证据：driverstore n=2 : stfs-fsd.sys=6dd157b3,stfs.sys=6dd157b3，而 drivers\ 下已是新构建
  #   ⇒ PnP 从 DriverStore 装载旧映像。原因：pnputil /add-driver 发现 DriverStore 里已有同名同版本包
  #   就不再复制新文件。所以必须把已发布的包整体删掉。
  #   不用 pnputil /enum-drivers（输出随语言变化，之前那个正则没匹配上，删除根本没发生），
  #   改用 DISM 的 Get-WindowsDriver（字段名与语言无关）。
  $drvDel = @()
  try {
    $pss3 = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $qw = "Get-WindowsDriver -Online -ErrorAction Stop | Where-Object { `$_.OriginalFileName -match '(?i)stfs\.inf$' } | ForEach-Object { `$_.Driver }"
    $wd = RunCap $pss3 @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$qw) 180000
    foreach ($ln in (([string]$wd.out) -split '[\r\n]+')) {
      $t = $ln.Trim()
      if ($t -match '^(?i)oem\d+\.inf$') { $drvDel += $t }
    }
    HB ('p4 pre-purge dism 列出 stfs 驱动包 n=' + @($drvDel).Count + ' : ' + ($drvDel -join ',') + ' rc=' + $wd.rc)
  } catch { HB ('p4 pre-purge dism 异常：' + $_.Exception.Message) }
  # ★2026-11-08（run-92 现场）：**不要再删驱动包**。包删干净之后 `pnputil /add-device`
  #   在本 Win11 版本不支持（rc=1），退路 `devcon install` 会弹出"无法验证发布者"确认框并
  #   永远卡住（`p4 provider devcon-install begin` 之后零上报）。
  #   保留包在 DriverStore 里，只做"删 devnode + 停服务 + 覆盖 System32\drivers\stfs.sys"，
  #   装载的映像照样是本轮新二进制（run-76/78 拿到过 ProvBuildId=348/349 就是这条路径）。
  foreach ($oem in ($drvDel | Select-Object -Unique)) {
    $prePurge.services += ($oem + ':kept')
  }
  # ★task-19②：**不再 `sc delete stfsvol`**。删服务是销毁性操作 —— devnode 还挂在 PnP 上、
  #   服务键却被删掉，下一轮只能退回"重新安装"（会弹发布者确认并永久卡住）；更要紧的是
  #   服务/设备一旦被销毁，devnode 就不可能跨轮存活，A 路（标准 INF 安装）永远拿不到长期证据。
  #   只停不删；新映像靠 unique-image 文件名 + 下面改写 ImagePath + 重启设备装载。
  foreach ($svc in @('stfsvol')) {
    $q = Native 'sc.exe' @('query', $svc) 15000
    if ($q.rc -ne 0) { $prePurge.services += ($svc + ':absent(kept)'); continue }
    if (($q.out -join "`n") -match 'RUNNING') {
      $dq = Native 'sc.exe' @('stop', $svc) 30000
      $prePurge.services += ($svc + ':stop=' + $dq.rc + '(kept)')
    } else {
      $prePurge.services += ($svc + ':not-running(kept)')
    }
  }
  # 复核：devnode 现在**故意保留**（只禁用、不删除），所以这里记的是"禁用后仍在场的实例"，
  #   不再当"残留失败"。判干净的口径改成：候选全部拿到 disable 回执（或本来就没有候选）。
  $pe2 = RunCap $psx @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-Command', $enum) 60000
  foreach ($ln in (([string]$pe2.out) -split '[\r\n]+')) {
    $t = $ln.Trim()
    if ($t -match '^ROOT\\') { $prePurge.sids_present_after += $t }
  }
  $prePurge.sids_present_after = @($prePurge.sids_present_after | Select-Object -Unique)
  $prePurge.sids_left = @($prePurge.sids_present_after)   # 兼容旧字段名（读报告的脚本还在用）
  # ★2026-11-08（run-91 现场）：删服务/删 devnode **不等于**驱动的映像已卸载 ——
  #   `stfsvol` 仍是 RUNNING，`System32\drivers\stfs.sys` 就被它锁着，拷贝必然失败，
  #   于是"驱动副本校验 ok=False ⇒ fail-closed 中止"，整轮白跑（这一条已连续作废多轮）。
  #   这里显式停服务并**等它真的不在 RUNNING**（最多约 10 s），再进入拷贝。
  for ($k = 0; $k -lt 12; $k++) {
    $q2 = Native 'sc.exe' @('query', 'stfsvol') 10000
    if ($q2.rc -ne 0) { $prePurge.stop_wait = 'gone'; break }
    if (($q2.out -join "`n") -notmatch 'RUNNING') { $prePurge.stop_wait = 'stopped'; break }
    Native 'sc.exe' @('stop', 'stfsvol') 20000 | Out-Null
    Start-Sleep -Milliseconds 800
  }
  if (-not $prePurge.stop_wait) {
    # PnP 设备驱动不能被 sc stop 停：直接禁/启 devnode 逼它卸载，再复核。
    Native 'pnputil.exe' @('/disable-device', 'ROOT\SYSTEM\0001') 20000 | Out-Null
    Start-Sleep -Milliseconds 600
    Native 'pnputil.exe' @('/enable-device', 'ROOT\SYSTEM\0001') 20000 | Out-Null
    $q3 = Native 'sc.exe' @('query', 'stfsvol') 10000
    $prePurge.stop_wait = if ($q3.rc -ne 0) { 'gone-after-toggle' } elseif (($q3.out -join "`n") -match 'RUNNING') { 'still-running' } else { 'stopped-after-toggle' }
  }
  HB ('p4 pre-purge 停服务结果 stop_wait=' + $prePurge.stop_wait)
  $badDisable = @($prePurge.disabled | Where-Object { [int]$_.rc -ne 0 })
  $prePurge.ok = ($badDisable.Count -eq 0)
  HB ('p4 pre-purge 完成 ok=' + $prePurge.ok + ' 候选=' + @($prePurge.sids).Count +
      ' 禁用失败=' + (@($badDisable | ForEach-Object { $_.sid + ':' + $_.rc }) -join '|') +
      ' 仍在场(保留)=' + (@($prePurge.sids_present_after) -join '|') +
      ' src=' + $prePurge.enum_src + ' svc=' + ($prePurge.services -join ','))
} catch { $prePurge.err = $_.Exception.Message; HB ('p4 pre-purge 异常：' + $prePurge.err) }
if ($null -eq $R.p4) { $R.p4 = @{} }
$R.p4.pre_copy_purge = $prePurge
  # 2026-11-09: wipe the diag key while NO driver holds it, so DriverEntry claims land.
  try { $null = RunCap "reg.exe" @("delete", "HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag", "/f") 20000 } catch { }
  HB "p4 diag key wiped before driver load"
$hWant = Hash $want; $hInst = Hash $inst
# 2026-11-09 structural fix: do NOT fight the locked stfs.sys. Copy this build to a
# build-unique filename and point both services at it, so the image can always be
# replaced even while the previous one is still loaded.
$uniq = "stfs-" + ([string]$hWant).Substring(0,8) + ".sys"
$instUniq = Join-Path $env:SystemRoot ("System32\drivers\" + $uniq)
$hUniq = if (Test-Path -LiteralPath $instUniq) { Hash $instUniq } else { "" }
if ($hUniq -ne $hWant) {
  for ($ui = 0; $ui -lt 5; $ui++) {
    try { Copy-Item -LiteralPath $want -Destination $instUniq -Force -ErrorAction Stop; break } catch { Start-Sleep -Milliseconds 500 }
  }
  $hUniq = Hash $instUniq
}
foreach ($sv in @("stfs","stfsvol")) {
  $sk = "HKLM:\SYSTEM\CurrentControlSet\Services\$sv"
  if (Test-Path $sk) { Set-ItemProperty -Path $sk -Name ImagePath -Value ("\SystemRoot\System32\drivers\" + $uniq) -ErrorAction SilentlyContinue }
}
HB ("p4 unique-image " + $uniq + " sha=" + $hUniq)
$inst = $instUniq   # 后续校验一律针对本轮唯一文件名
$hInst = $hUniq# 2026-11-09: wait until drivers\stfs.sys is really writable before copying. A leftover
# stfsvol from the previous run keeps it locked; the old 4x900ms retry was too short and
# the whole run then failed closed on "driver copy ok=False".
if ($hInst -ne $hWant) {
  for ($lk = 0; $lk -lt 20; $lk++) {
    try { $fslk = [IO.File]::Open($inst, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None); $fslk.Close(); break } catch { Start-Sleep -Milliseconds 700 }
  }
}
if ($hInst -ne $hWant) {
  for ($ai = 0; $ai -lt 4; $ai++) {
    try { Copy-Item -LiteralPath $want -Destination $inst -Force -ErrorAction Stop; W '已更新 drivers\stfs.sys' }
    catch { W ('复制 drivers\stfs.sys 失败(第' + ($ai + 1) + '次)：' + $_.Exception.Message) }
    $hInst = Hash $inst
    if ($hInst -eq $hWant) { break }
    Start-Sleep -Milliseconds 900
  }
}
$hWantFsd = Hash $wantFsd; $hInstFsd = Hash $instFsd
if ($hInstFsd -ne $hWantFsd) {
  try { Copy-Item -LiteralPath $wantFsd -Destination $instFsd -Force -ErrorAction Stop; W '已更新 drivers\stfs-fsd.sys' }
  catch { W ('复制 drivers\stfs-fsd.sys 失败：' + $_.Exception.Message) }
  $hInstFsd = Hash $instFsd
}
$drvOk = (($hInst -eq $hWant) -and ($hInstFsd -eq $hWantFsd))
# ★2026-11-08（证据缺口，run-30..45 现场）：上面那条 `if ($null -ne $R.provider)` 在 p4 时
#   恒为假（$R.provider 要到 p4 之后才初始化）⇒ guest 侧驱动副本的 sha **从来没进过报告**，
#   于是"到底装的是哪一份映像"只能靠猜。改为就地建哈希表，并额外做一次**盘上字节探针**：
#   在 guest 的 drivers\stfs.sys 里搜 UTF-16LE 的 BuildTag 标记，直接回答"新代码在不在载入的映像里"。
if ($null -eq $R.provider) { $R.provider = @{} }
$tagIn = $false
try {
  $bytes = [IO.File]::ReadAllBytes($inst)
  $needle = [Text.Encoding]::Unicode.GetBytes('BuildTag')
  $lim = $bytes.Length - $needle.Length - 1
  for ($bi = 0; $bi -lt $lim; $bi++) {
    if ($bytes[$bi] -eq $needle[0]) {
      $hit = $true
      for ($bj = 1; $bj -lt $needle.Length; $bj++) { if ($bytes[$bi + $bj] -ne $needle[$bj]) { $hit = $false; break } }
      if ($hit) { $tagIn = $true; break }
    }
  }
} catch { HB ('driver buildtag probe error=' + $_.Exception.Message) }
if ($null -eq $R.p4) { $R.p4 = @{} }
$R.p4.driver_copy = @{ want = $hWant; inst = $hInst; ok = $drvOk; fsd_want = $hWantFsd; fsd_inst = $hInstFsd; buildtag_in_inst = $tagIn }
HB ('p4 driver copy 证据 want=' + (([string]$hWant + '                ').Substring(0,16)) + ' inst=' + (([string]$hInst + '                ').Substring(0,16)) + ' fsd_inst=' + (([string]$hInstFsd + '                ').Substring(0,16)) + ' buildtag=' + $tagIn)
W ('驱动副本校验 ok=' + $drvOk + ' stfs.sys=' + ([string]$hInst).Substring(0,[Math]::Min(16,[string]$hInst.Length)) + ' 期望=' + ([string]$hWant).Substring(0,[Math]::Min(16,[string]$hWant.Length)))
# ★2026-11-08：把"内核里到底跑的是哪一份映像"写成可判事实 —— 光比 drivers\ 下文件的 sha 不够，
#   PnP 可能从 DriverStore 装载。这里枚举 stfs* 的系统驱动（名字/状态/路径/文件 sha）。
try {
  $pss = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
  $q = "Get-CimInstance Win32_SystemDriver | Where-Object { `$_.Name -like 'stfs*' } | ForEach-Object { `$_.Name + '~' + `$_.State + '~' + `$_.PathName }"
  $lr = RunCap $pss @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-Command', $q) 60000
  $lds = @()
  foreach ($ln in (([string]$lr.out) -split '[\r\n]+')) {
    $t = $ln.Trim()
    if ($t -match '^stfs[a-z0-9]*~') {
      $pp = $t -split '~', 3
      $ph = ''
      $lp = ($pp[2] -replace '^\\\?\?', '') -replace '^\\SystemRoot', $env:SystemRoot
      try { if (Test-Path $lp) { $ph = Hash $lp } } catch { }
      $lds += [pscustomobject]@{ name = $pp[0]; state = $pp[1]; path = $pp[2]; sha = $ph }
    }
  }
  if ($null -eq $R.p4) { $R.p4 = @{} }
  $R.p4.loaded_drivers = @($lds)
  HB ('p4 loaded drivers n=' + @($lds).Count + ' : ' + (($lds | ForEach-Object { $_.name + '=' + $_.state + '/' + ([string]$_.sha).Substring(0, [Math]::Min(12, [string]$_.sha.Length)) }) -join ','))
} catch { HB ('p4 loaded drivers 异常：' + $_.Exception.Message) }
# ★2026-11-08：PnP 也可能从 DriverStore 装载。把 FileRepository 里 stfs* 的副本连 sha 一起落盘，
#   否则「drivers\ 下已是新的」与「内核跑的是旧的」可以同时成立而无法归因。
try {
  $dsRoot = Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository'
  $dsList = @()
  Get-ChildItem -LiteralPath $dsRoot -Directory -Filter 'stfs*' -ErrorAction SilentlyContinue | ForEach-Object {
    $d = $_
    Get-ChildItem -LiteralPath $d.FullName -Filter '*.sys' -ErrorAction SilentlyContinue | ForEach-Object {
      $dsList += [pscustomobject]@{ dir = $d.Name; file = $_.Name; sha = (Hash $_.FullName) }
    }
  }
  if ($null -eq $R.p4) { $R.p4 = @{} }
  $R.p4.driver_store = @($dsList)
  HB ('p4 driverstore n=' + @($dsList).Count + ' : ' + (($dsList | ForEach-Object { $_.file + '=' + ([string]$_.sha).Substring(0, [Math]::Min(12, [string]$_.sha.Length)) }) -join ','))
  # DriverStore 里若还留着不是本轮构建的 stfs*.sys，PnP 就会装旧映像，而 drivers\ 下的 sha 又完全正常
  #   —— 这正是十几轮改了没生效的根源。如实标红，不让整轮在旧映像上跑出漂亮但无效的数字。
  $dsStale = @($dsList | Where-Object { $_.sha -and ($_.sha -ne $hWant) -and ($_.sha -ne $hWantFsd) })
  if ($null -eq $R.p4) { $R.p4 = @{} }
  $R.p4.driver_store_stale = @($dsStale)
  if (@($dsStale).Count -gt 0) { HB ('p4 driverstore STALE n=' + @($dsStale).Count + ' => 旧映像会被装进内核') }
} catch { HB ('p4 driverstore 异常：' + $_.Exception.Message) }
HB ('p4 driver copy ok=' + $drvOk)
if (-not $drvOk) {
  W '驱动副本与清单不一致（多半是被已加载的旧驱动锁住）⇒ fail-closed 中止，不拿旧驱动冒充本轮'
  PostReport '驱动副本校验失败：drivers\stfs.sys 与清单 sha256 不一致（旧驱动仍被加载？）' | Out-Null
  Uplog
  Release-AgentLock
  exit 1
}

# ★B6-native：安装并枚举 root-enumerated provider。只走 Windows PnP 工具链，禁止
#   DefineDosDevice/固定卷 GUID/手工路径替代；pnputil 返回值与驱动诊断键全部留证。
# A previous provider image cannot be replaced while its stfsvol service remains
# registered.  Clear a stopped stale service before pnputil /add-driver; if it is
# still running, preserve the fact and let the bounded PnP commands fail closed.
try {
  $pvq = Native 'sc.exe' @('query', 'stfsvol') 15000
  if ($pvq.rc -eq 0 -and ([string]$pvq.out -match 'RUNNING')) {
    W 'ProvInstall stfsvol is still RUNNING; do not guess-stop a non-unloadable provider'
    HB 'p4 provider stale stfsvol running'
  } elseif ($pvq.rc -eq 0) {
    # ★task-19②：**不再 sc delete stfsvol**。服务键是 devnode 的绑定目标；删它等于把
    #   "标准 INF 安装产物"拆掉一半，下一轮只能重新安装（会弹发布者确认并卡住），
    #   而且 devnode 再也不可能稳定跨轮存在 ⇒ A 路永远无法被长期验证。
    W 'ProvInstall stale stfsvol 已停止：保留服务键（只禁用不删除），由后面 pnputil /add-driver 更新'
    HB 'p4 provider stale stfsvol kept(stopped)'
  }
} catch { W ('ProvInstall stfsvol cleanup error=' + $_.Exception.Message) }
$R.provider = @{ inf = "$DIR\stfs.inf"; add_driver_rc = -1; add_device_rc = -1; devcon_rc = -1; enum_rc = -1;
  add_driver_out = ''; add_device_out = ''; devcon_out = ''; setupapi = '';
  enum_text = ''; ProvAdd = -1; ProvIfRc = -1; ProvEnableRc = -1; ProvNameQ = -1; ProvIdQ = -1; cert_import_root_rc = -1; cert_import_publisher_rc = -1; cert_import_root_out = ''; cert_import_publisher_out = '' }
# ★B6-native trust bootstrap: the catalog is signed by the host test certificate.
# Import only the staged public certificate; never transfer a private key.
try {
  $cert = "$DIR\nxfs-test-driver.cer"
  if (-not (Test-Path -LiteralPath $cert)) { throw "public signing certificate missing: $cert" }
  HB 'p4 provider cert-root begin'
  $cr = RunCap 'certutil.exe' @('-f', '-addstore', 'Root', $cert) 30000
  HB ('p4 provider cert-root end rc=' + $cr.rc + ' to=' + $cr.to)
  $R.provider.cert_import_root_rc = $cr.rc
  $R.provider.cert_import_root_out = [string]$cr.out
  HB 'p4 provider cert-publisher begin'
  $cpub = RunCap 'certutil.exe' @('-f', '-addstore', 'TrustedPublisher', $cert) 30000
  HB ('p4 provider cert-publisher end rc=' + $cpub.rc + ' to=' + $cpub.to)
  $R.provider.cert_import_publisher_rc = $cpub.rc
  $R.provider.cert_import_publisher_out = [string]$cpub.out
  W ('ProvTrust root_rc=' + $cr.rc + ' publisher_rc=' + $cpub.rc)
} catch { W ('ProvTrust error=' + $_.Exception.Message) }
try {
  $inf = "$DIR\stfs.inf"
  if (-not (Test-Path -LiteralPath $inf)) { throw "stfs.inf missing: $inf" }
  # ★2026-11-09（run-94 现场）：`pnputil /add-driver` 遇到**同名同版本**包时会直接复用 DriverStore 里的旧映像
  #   （日志：`driverstore STALE n=2 => 旧映像会被装进内核`，随后 driver copy ok=False ⇒ fail-closed 白跑）。
  #   而删包又会把安装逼到 `devcon install` 的"无法验证发布者"确认框上永久卡住。
  #   第三条路：**每轮给 INF 换一个新的 DriverVer**（版本号取本轮驱动的 sha 前 4 字节），
  #   这样 pnputil 看到的是新版本包，会正常替换旧包并更新 DriverStore —— 不需要删包、也不会弹框。
  # 2026-11-09: DriverVer rewrite REMOVED — bumping it made every run look like a brand-new
  # package install, which is exactly the path that pops the publisher-confirmation UI and hangs.
  HB 'p4 provider pnputil-add-driver begin'
  # ★2026-11-09（对照实验定案）：`/install` 会让 pnputil 进入会挂的那条路（旧驱动同样挂 ⇒ 与代码无关）。
  #   改为**只把包放进 DriverStore**（不带 /install，不绑设备、不弹确认），然后靠"重启设备"让 PnP
  #   从 `System32\drivers\stfs.sys`（已被本轮拷贝更新）重新装载新映像。
  # ★2026-11-09（run-99 定案）：**完全跳过 pnputil**。
  #   证据：run-97（RunCapShell+/install）、run-98（RunFileBounded+/install）、run-99（RunFileBounded+无/install）
  #   以及旧驱动的对照轮 —— 四种组合都在 `pnputil-add-driver begin` 之后零输出，
  #   说明挂的不是"参数/驱动"，而是**这一步的进程创建本身**。
  #   基座镜像里 provider 包本来就已安装，本轮只需要"覆盖 System32\drivers\stfs.sys + 重启设备"。
  # ★task-19②（volid2 的归因前提）：**必须把这轮那份 INF（含 root\stfs）装进 DriverStore**。
  #   不装的话，内核自报出来的 data device 在 PnP 里匹配不到我们，报告只剩
  #   "ProvRootRptRc=0 且 ProvAdd=0" —— 而"INF 未匹配"和"PnP 拒绝"长得一模一样，无法归因。
  #   只用 stage（不带 /install）：/install 会走会挂的那条路（run-97/98/99 四种组合全挂）。
  #   用 RunCapShell（有界）执行；超时/非零如实记账，不中止本轮（缺证据由判据判红，不在这里炸）。
  # ★task-27（volid2 定因，"装旧映像"第三次复发）：add-driver rc=0 **不代表**已换映像。
  #   现场：pnputil /add-driver 成功、devnode 没被更新 ⇒ ProvBuildId 仍缺/仍旧。
  #   所以这里前后各读一次构建号，并落 prov_img_sha；不一致时做**真正的更新**。
  try { $R.provider.prov_img_sha = (Hash $want) } catch { $R.provider.prov_img_sha = '' }
  # ★S1 证据：驱动启动前写进去的 ReportedDev 真值（0=关/1=开）+ 写入 rc
  $R.provider.reported_dev_set = [int]$script:REPORTED_DEV_SET
  $R.provider.raw_oob_selftest_set = [int]($(if ($script:RAW_OOB_SELFTEST) { 1 } else { 0 }))
  $R.provider.params_rewrite_n = [int]$script:PARAMS_REWRITE_N
  $R.provider.reported_dev_rc = [int]$script:REPORTED_DEV_RC
  # ★S1：provider 处置证据（缺失即红；见 judge_provider_gate）
  $R.provider.provider_mode = [string]$script:PROVIDER_MODE
  $R.provider.provider_disabled = [int]$script:PROVIDER_DISABLED
  $R.provider.provider_disable_rc = [int]$script:PROVIDER_DISABLE_RC
  $R.provider.provider_state_after = [string]$script:PROVIDER_STATE_AFTER
  $R.provider.provider_detail = @($script:PROVIDER_DETAIL)
  try { $R.provider.build_before = [string]((Diag $KD)['ProvBuildId']) } catch { $R.provider.build_before = '' }
  # ★task-27②：**服务实际指向的映像文件** sha（before/after）——ProvBuildId 之外的第二把尺。
  #   add-driver rc=0 但 devnode 没换映像时，sha 也一字不变 ⇒ 两条证据互相印证。
  function Get-ProvImageSha {
    try {
      $q = RunCap 'reg.exe' @('query', 'HKLM\SYSTEM\CurrentControlSet\Services\stfsvol', '/v', 'ImagePath') 15000
      $txt = [string](($q.out | Out-String))
      $m = [regex]::Match($txt, '(?i)(System32\\drivers\\[^\s"]+)')
      if ($m.Success) {
        $rel = $m.Groups[1].Value -replace '\\\\', '\'
        $p = Join-Path $env:SystemRoot $rel
        if (Test-Path -LiteralPath $p) { return (Hash $p) }
      }
    } catch { }
    return ''
  }
  try { $R.provider.prov_img_sha_before = Get-ProvImageSha } catch { $R.provider.prov_img_sha_before = '' }
  $pa = @{ rc = -1; out = @(''); to = $false }
  try {
    HB 'p4 provider pnputil-add-driver(real) begin'
    $pa = RunCapShell 'pnputil.exe' @('/add-driver', $inf) 90000
    HB ('p4 provider pnputil-add-driver end rc=' + $pa.rc + ' to=' + $pa.to)
    W ('ProvInstall add-driver(stage) rc=' + $pa.rc + ' to=' + $pa.to)
  } catch {
    $pa = @{ rc = -2; out = @('exception: ' + $_.Exception.Message); to = $false }
    HB ('p4 provider pnputil-add-driver threw: ' + $_.Exception.Message)
  }
  $R.provider.add_driver_rc = $pa.rc
  # ★task-21：超时标记必须与 rc 同框落盘，否则 rc=-1 无法归因（超时 vs 没跑）。
  $R.provider.add_driver_to = [bool]$pa.to
  $R.provider.add_driver_state = $(if ($pa.to) { 'timeout' } elseif ([int]$pa.rc -eq 0) { 'ok' } elseif ([int]$pa.rc -eq -1) { 'not-run' } else { 'exit' })
  $R.provider.add_driver_out = [string]$pa.out
  W ('ProvInstall add-driver rc=' + $pa.rc + ' to=' + $pa.to)
  # ★2026-11-09：装包之后**重启设备**，让 PnP 从 System32\drivers\stfs.sys 重新装载本轮映像。
  #   只 stage 不 install 的意义就在这里：不触发会挂的安装交互，但设备仍能拿到新文件。
  # 2026-11-09: re-enable the devnodes disabled before the copy (PnP reloads from the new file).
  foreach ($sid in @($prePurge.kept)) {
    $en2 = RunFileBounded 'pnputil.exe' @('/enable-device', $sid) 60000
    HB ('p4 provider enable ' + $sid + ' rc=' + $en2.rc + ' to=' + $en2.to)
    # ★task-27：rc=50 (ERROR_NOT_SUPPORTED) **绝不能**当"已启用" —— 那是"这条设备不支持
    #   这种启用方式"，设备可能仍是停的。回退 devcon disable/enable 逼它重新装载。
    if ([int]$en2.rc -eq 50) {
      $fb1 = RunFileBounded "$DIR\devcon.exe" @('disable', ('@' + $sid)) 60000
      Start-Sleep -Milliseconds 400
      $fb2 = RunFileBounded "$DIR\devcon.exe" @('enable', ('@' + $sid)) 60000
      $R.provider.enable_fallback = ('devcon disable=' + $fb1.rc + ' enable=' + $fb2.rc + ' sid=' + $sid)
      HB ('p4 provider enable-fallback ' + ' + $sid + ' + ' ' + $R.provider.enable_fallback)
    }
  }
  # ★task-27：重启设备之后再复读一次构建号。与 before 相同 ⇒ 映像**根本没换**
  #   （pnputil /add-driver rc=0 只说明包装进了 DriverStore，不说明既存 devnode 用了它）。
  #   这时做真正的更新：/update-driver <inf> /install；还不行就 delete-driver /uninstall
  #   后再 add-driver /install（**不许只 add-driver**）。
  Start-Sleep -Milliseconds 800
  try { $R.provider.build_after = [string]((Diag $KD)['ProvBuildId']) } catch { $R.provider.build_after = '' }
  $R.provider.update_action = 'none'
  if ([string]$R.provider.build_after -eq [string]$R.provider.build_before) {
    $up = RunCapShell 'pnputil.exe' @('/update-driver', $inf, '/install') 120000
    $R.provider.update_driver_rc = [int]$up.rc
    $R.provider.update_action = 'update-driver/install'
    W ('ProvUpdate update-driver rc=' + $up.rc + ' to=' + $up.to)
    Start-Sleep -Milliseconds 800
    try { $R.provider.build_after = [string]((Diag $KD)['ProvBuildId']) } catch { }
    if ([string]$R.provider.build_after -eq [string]$R.provider.build_before) {
      $infLeaf = Split-Path -Leaf $inf
      $udi = RunCapShell 'pnputil.exe' @('/delete-driver', $infLeaf, '/uninstall') 120000
      $R.provider.delete_driver_rc = [int]$udi.rc
      $ada = RunCapShell 'pnputil.exe' @('/add-driver', $inf, '/install') 120000
      $R.provider.add_driver_install_rc = [int]$ada.rc
      $R.provider.update_action = 'delete-driver/uninstall+add-driver/install'
      W ('ProvUpdate delete/add rc=' + $udi.rc + '/' + $ada.rc)
      Start-Sleep -Milliseconds 800
      try { $R.provider.build_after = [string]((Diag $KD)['ProvBuildId']) } catch { }
    }
  }
  # ★task-27 修正（第⑥轮实测）：stfsvol 是 **PnP 驱动的服务身份**，SCM 的 sc stop/start 对它无效
  #   （实测 stop_rc=1052 ERROR_SERVICE_CANNOT_ACCEPT_CTRL / start_rc=1056 ALREADY_RUNNING）。
  #   正确做法是**设备级** disable →（文件已在上面替换）→ add-driver 已 stage → enable ⇒ 才重新装载新映像。
  $R.provider.prov_disable_rc = -1
  $R.provider.prov_enable_rc = -1
  $R.provider.prov_cycle_skipped = 0
  try {
    $devs = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { ($_.InstanceId -like 'ROOT\StfsVolume*') -or ($_.Service -eq 'stfsvol') })
    # ★竞争场景（ProvAddDup）：可能同时有“赢的 OK”和“输的 Error”两个 devnode；
    #   必须优先选 OK 的那个读状态，否则会把落败者当故障。
    $devOK = @($devs | Where-Object { [string]$_.Status -eq 'OK' })
    $pick = if ($devOK.Count -gt 0) { $devOK[0] } elseif ($devs.Count -gt 0) { $devs[0] } else { $null }
    $inst = if ($null -ne $pick) { [string]$pick.InstanceId } else { '' }
    $R.provider.prov_dev_nodes = (@($devs | ForEach-Object { [string]$_.InstanceId + '=' + [string]$_.Status + '/' + [string]$_.Problem }) -join ';')
    $R.provider.prov_dev_instance = $inst
    if ($inst -ne '') {
      $R.provider.prov_dev_state_before = [string]$pick.Status
      $curBuild = ''
      try { $curBuild = [string]((Diag $KD)['ProvBuildId']) } catch { }
      $R.provider.prov_build_precycle = $curBuild
      $targetBuild = [string]$script:BASE_MARK_ID
      $sf = @(Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue)
      if ($script:DEPLOY_SKIP_CYCLE) {
        $R.provider.prov_cycle_skipped = 1
        $R.provider.prov_disable_rc = -2
        $R.provider.prov_enable_rc = -2
        $R.provider.prov_cycle_skip_reason = 'deploy_skip_cycle=1'
        $R.provider.prov_dev_state_after = if ($sf.Count -gt 0) { [string]$sf[0].Status } else { '' }
      } elseif ($targetBuild -ne '' -and $curBuild -eq $targetBuild) {
        $R.provider.prov_cycle_skipped = 1
        $R.provider.prov_disable_rc = -3
        $R.provider.prov_enable_rc = -3
        $R.provider.prov_cycle_skip_reason = 'already_target_build'
        $R.provider.prov_dev_state_after = if ($sf.Count -gt 0) { [string]$sf[0].Status } else { '' }
      } else {
        $d = Native 'pnputil.exe' @('/disable-device', $inst) 30000
        $R.provider.prov_disable_rc = [int]$d.rc
        $toD = (Get-Date).AddSeconds(10)
        while ((Get-Date) -lt $toD) {
          $sd = @(Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue)
          if ($sd.Count -gt 0 -and ([string]$sd[0].Status -match 'Disconnected|Unknown|Error|Disabled')) { break }
          Start-Sleep -Milliseconds 400
        }
        $e = Native 'pnputil.exe' @('/enable-device', $inst) 30000
        $R.provider.prov_enable_rc = [int]$e.rc
        $toE = (Get-Date).AddSeconds(10)
        while ((Get-Date) -lt $toE) {
          $se = @(Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue)
          if ($se.Count -gt 0 -and ([string]$se[0].Status -eq 'OK')) { break }
          Start-Sleep -Milliseconds 400
        }
        $sf = @(Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue)
        $R.provider.prov_dev_state_after = if ($sf.Count -gt 0) { [string]$sf[0].Status } else { '' }
        if ($R.provider.prov_dev_state_after -ne 'OK') {
          # 一次 /restart-device 兜底；仍不行 ⇒ 由后面的判据置 effective=0
          $rj = Native 'pnputil.exe' @('/restart-device', $inst) 30000
          $R.provider.prov_restart_rc = [int]$rj.rc
          Start-Sleep -Milliseconds 1200
          $sf = @(Get-PnpDevice -InstanceId $inst -ErrorAction SilentlyContinue)
          $R.provider.prov_dev_state_after = if ($sf.Count -gt 0) { [string]$sf[0].Status } else { '' }
        }
      }
      try {
        if ($sf.Count -gt 0) {
          $R.provider.prov_dev_problem = [string]$sf[0].Problem
          $R.provider.prov_dev_problem_desc = [string]$sf[0].ProblemDescription
          $R.provider.prov_dev_problem_status = [string]$sf[0].Status
        }
      } catch { }
    } else {
      $R.provider.prov_dev_err = 'no ROOT\StfsVolume devnode (service=stfsvol)'
    }
  } catch { $R.provider.prov_dev_err = [string]$_.Exception.Message }
  Start-Sleep -Milliseconds 800
  try { $R.provider.build_after = [string]((Diag $KD)['ProvBuildId']) } catch { }
  $R.provider.prov_deploy_effective = [int](([string]$R.provider.build_after -ne [string]$R.provider.build_before) -and ([string]$R.provider.build_after -ne ''))
  if (($R.provider.prov_dev_state_after -ne 'OK') -and ($R.provider.prov_dev_state_after -ne '')) {
    $R.provider.prov_deploy_effective = 0
    $R.provider.prov_deploy_reason = 'devnode_error_after_cycle'
  }

  if (-not $R.provider.prov_deploy_effective) {
    $R.provider.prov_deploy_reason = 'build_unchanged_after_pnputil_disable_replace_enable'
  }
  try { $R.provider.prov_img_sha_after = Get-ProvImageSha } catch { $R.provider.prov_img_sha_after = '' }

  # ★重建基座（--rebuild-base）：只做“部署驱动 + 复读构建号”，在进入 RO/RW 之前退出。
  #   宿主据此判断“新映像已落到客机”，再 poweroff/startvm/打快照；不碰被测磁盘。
  if ($script:DEPLOY_ONLY) {
    # ★基座可写自证（独立于驱动部署）：write 阶段写 C:\stfs\base-mark.txt=id；
    #   verify 阶段（宿主 poweroff→startvm 之后）复读：不存在/内容不对 ⇒ base_mark_ok=0。
    # ★phase=copy：设备扛不住启停 ⇒ 直接覆盖系统驱动文件（比 pnputil stage 确定），下次重启自然加载。
    $copyOk = -1
    $copyDetail = ''
    if ($script:BASE_MARK_PHASE -eq 'copy') {
      try {
        $pairs = @()
        $pairs += @{ s = (Join-Path $DIR 'stfs.sys'); d = (Join-Path $env:SystemRoot 'System32\drivers\stfs.sys') }
        $pairs += @{ s = (Join-Path $DIR 'stfs-fsd.sys'); d = (Join-Path $env:SystemRoot 'System32\drivers\stfs-fsd.sys') }
        $copyOk = 1
        foreach ($pr in $pairs) {
          if (-not (Test-Path -LiteralPath $pr.s)) { continue }
          if (-not (Test-Path -LiteralPath (Split-Path -Parent $pr.d))) { continue }
          Copy-Item -LiteralPath $pr.s -Destination $pr.d -Force -ErrorAction Stop
          $hs = (Get-FileHash -LiteralPath $pr.s -Algorithm SHA256).Hash
          $hd = (Get-FileHash -LiteralPath $pr.d -Algorithm SHA256).Hash
          if ($hs -ne $hd) { $copyOk = 0; $copyDetail += ('sha-mismatch:' + $pr.d + ';') }
        }
      } catch { $copyOk = 0; $copyDetail += ('copy-error:' + $_.Exception.Message) }
    }
    $markVal = ''
    $markOk = 0
    $markPath = 'C:\stfs\base-mark.txt'
    if ($script:BASE_MARK_PHASE -eq 'write') {
      try {
        # ★必须 fsync：宿主随后 controlvm poweroff 是**硬断电**；Set-Content 只写缓存，重启会读到 NUL。
        $sw = [System.IO.StreamWriter]::new($markPath, $false, [System.Text.Encoding]::ASCII)
        $sw.Write([string]$script:BASE_MARK_ID)
        $sw.Flush()
        $sw.BaseStream.Flush($true)
        $sw.Close()
        $markVal = [string](Get-Content -LiteralPath $markPath -Raw -ErrorAction Stop).Trim()
        if ($markVal -eq [string]$script:BASE_MARK_ID) { $markOk = 1 }
      } catch { $markVal = 'write-error:' + $_.Exception.Message }
    } elseif ($script:BASE_MARK_PHASE -eq 'verify') {
      try {
        $markVal = [string](Get-Content -LiteralPath $markPath -Raw -ErrorAction Stop).Trim()
        if ($markVal -eq [string]$script:BASE_MARK_ID) { $markOk = 1 }
      } catch { $markVal = 'missing' }
    }
    $dd = @{ build_before = [string]$R.provider.build_before; build_after = [string]$R.provider.build_after;
             sha = [string]$R.provider.prov_img_sha_after; deploy_effective = [int]$R.provider.prov_deploy_effective;
             disable_rc = [int]$R.provider.prov_disable_rc; enable_rc = [int]$R.provider.prov_enable_rc;
             base_mark_ok = $markOk; base_mark_value = $markVal; base_mark_phase = [string]$script:BASE_MARK_PHASE;
             base_copy_ok = $copyOk; base_copy_detail = $copyDetail;
             cycle_skipped = [int]$R.provider.prov_cycle_skipped; cycle_skip_reason = [string]$R.provider.prov_cycle_skip_reason;
             self_reboot_blocked = [int]$script:selfRebootBlocked; prov_dev_nodes = [string]$R.provider.prov_dev_nodes;
             prov_dev_problem = [string]$R.provider.prov_dev_problem; prov_dev_problem_desc = [string]$R.provider.prov_dev_problem_desc;
             dev_state = [string]$R.provider.prov_dev_state_after }
    W ('deploy_only: build_before=' + $dd.build_before + ' after=' + $dd.build_after + ' sha=' + $dd.sha + ' eff=' + $dd.deploy_effective)
    try { Post 'deploy-base' ($dd | ConvertTo-Json -Compress) } catch { }
    try { HB ('deploy_only: build_after=' + $dd.build_after) } catch { }
    exit 0
  }
  HB ('p4 provider build before=' + $R.provider.build_before + ' after=' + $R.provider.build_after + ' action=' + $R.provider.update_action + ' sha=' + $R.provider.prov_img_sha_before + '->' + $R.provider.prov_img_sha_after)
  try {
    $ex = RunFileBounded "$DIR\devcon.exe" @('findall', 'root\StfsVolume') 30000
    $hasDev = (([string]($ex.out -join ' ')) -match 'StfsVolume')
    HB ('p4 provider 设备存在=' + $hasDev)
    if ($hasDev) {
      $rs = RunFileBounded "$DIR\devcon.exe" @('restart', 'root\StfsVolume') 60000
      HB ('p4 provider devcon restart rc=' + $rs.rc + ' to=' + $rs.to)
      $R.provider.restart_rc = $rs.rc
    } else {
      $dc0 = RunFileBounded "$DIR\devcon.exe" @('install', $inf, 'root\StfsVolume') 90000
      HB ('p4 provider devcon install(无设备时) rc=' + $dc0.rc + ' to=' + $dc0.to)
      $R.provider.devcon_rc = $dc0.rc
    }
  } catch { HB ('p4 provider 设备重启异常：' + $_.Exception.Message) }
  # ★R1（2026-11-08）：卷设备开关必须在**第一次挂载之前**写进服务键 —— 驱动每次挂载重读
  #   Parameters\ChildVol，写晚了这一轮就还是旧路径（那会把"没开"误读成"开了但没效果"）。
  if ($script:CHILDVOL_ENABLED) {
    try {
      $ck = $KD_SVC_PARAMS
      New-Item -Path $ck -Force | Out-Null
      Set-ItemProperty -Path $ck -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
      $ckv = (Get-ItemProperty -Path $ck -Name 'ChildVol' -ErrorAction Stop).ChildVol
      W ('ChildVol=1 已写入并回读 ' + $ck + ' => ' + [string]$ckv)
    } catch { W ('ChildVol 写入失败：' + $_.Exception.Message) }
  } else {
    try {
      $ck = $KD_SVC_PARAMS
      if (Test-Path $ck) { Remove-ItemProperty -Path $ck -Name 'ChildVol' -ErrorAction SilentlyContinue }
      W 'ChildVol 未启用（默认旧路径）'
    } catch { }
  }
  # ★task-19②/volid2 读码结论：**不再 remove-device**。
  #   旧实现每轮把 provider devnode 删掉（devcon remove / pnputil /remove-device
  #   ROOT\SYSTEM\####），后果有两个，都很贵：
  #     ① devnode 不可能跨轮存活 ⇒ A 路（标准 INF 安装产物）永远拿不到长期证据，
  #        在客户机悄悄失效也看不出来；
  #     ② 删掉之后每轮都退回"重新安装"，而安装会弹发布者确认并永久卡住。
  #   现在改成：**先找已有实例**（按设备描述 "StFS Volume" 认，不按 instance id 猜；
  #   与 pre-purge 的计数同一条正则）——有就复用（只禁/启，让 PnP 从本轮 ImagePath
  #   指向的新映像装载），没有才走标准安装（只有那一步才需要创建 devnode）。
  # ★task-23（volid2 定因）：**实例去重**。agent 每轮同时跑 pnputil /add-device 与
  #   devcon install 且不先去重 ⇒ 去掉 sc delete/remove-device 之后实例累积成
  #   ROOT\SYSTEM\0001/2/3 ⇒ 多个 provider FDO 抢同一个 \Device\StfsProvider，
  #   占名的那个被停/删后 FSD 按名字打开就得到 0xC000000E。所以安装前先枚举、已有就跳过
  #   add-device；多余实例只在这里（p4）清一次，并把 before/after 计数落证据。
  $provExisting = @()
  try {
    if (Test-Path -LiteralPath "$DIR\devcon.exe") {
      $fdE = RunCapShell "$DIR\devcon.exe" @('findall', '=System') 30000
      foreach ($ln in ([string]$fdE.out -split '[\r\n]+')) {
        if ($ln -match '(?i)^(ROOT\\[A-Z0-9_]+\\[0-9A-F]+)\s*:\s*.*StFS\s+Volume') { $provExisting += $Matches[1] }
      }
    }
    # 第二源只认**本驱动自己的硬件 ID**（原来的 /class System 会把无关 root 设备也吃进来）。
    $neD = RunCapShell 'pnputil.exe' @('/enum-devices', '/deviceid', 'ROOT\STFS') 30000
    foreach ($m in [regex]::Matches([string]$neD.out, '(?i)ROOT\\(?:SYSTEM|STFSVOLUME)\\[0-9A-F]+')) {
      if ($m.Value -notin $provExisting) { $provExisting += $m.Value }
    }
    $neD2 = RunCapShell 'pnputil.exe' @('/enum-devices', '/deviceid', 'ROOT\StfsVolume') 30000
    foreach ($m in [regex]::Matches([string]$neD2.out, '(?i)ROOT\\(?:SYSTEM|STFSVOLUME)\\[0-9A-F]+')) {
      if ($m.Value -notin $provExisting) { $provExisting += $m.Value }
    }
  } catch { W ('ProvInstall existing-devnode scan error=' + $_.Exception.Message) }
  $provExisting = @($provExisting | Sort-Object -Unique)
  $R.provider.existing_devnodes = @($provExisting)
  $R.provider.devnode_count_before = [int]@($provExisting).Count
  $R.provider.dedup_removed = @()
  if (@($provExisting).Count -gt 1) {
    # 去重：留第一个（编号最小 ⇒ PnP 最早建的那个），其余只在 p4 清一次。
    $keep = [string]@($provExisting)[0]
    foreach ($dup in @($provExisting | Select-Object -Skip 1)) {
      $rm = RunCapShell 'pnputil.exe' @('/remove-device', [string]$dup, '/force') 60000
      $R.provider.dedup_removed += ([string]$dup + ':rc=' + $rm.rc)
      W ('ProvInstall dedup remove ' + $dup + ' rc=' + $rm.rc + ' to=' + $rm.to)
    }
    $provExisting = @($keep)
    W ('ProvInstall dedup kept=' + $keep + ' removed=' + (@($R.provider.dedup_removed) -join '|'))
  }
  $R.provider.devnode_count_after = [int]@($provExisting).Count
  $provReused = (@($provExisting).Count -gt 0)
  W ('ProvInstall provider devnode before=' + $R.provider.devnode_count_before + ' after=' + $R.provider.devnode_count_after + ' : ' + (@($provExisting) -join '|') + ' reuse=' + $provReused)
  # ★task-19②：devnode 已存在就**复用**（不删、不装）；只有确实没有时才走标准安装。
  #   复用路径只做 "disable → enable"，让 PnP 从本轮 ImagePath 指向的 unique 映像重新装载；
  #   这样 A 路（INF 安装产物）既能跨轮存活、又每轮都被真实使用（不是只当兜底）。
  if ($provReused) {
    HB ('p4 provider reuse existing devnode n=' + @($provExisting).Count + '（不安装、不删除）')
    $R.provider.add_device_rc = 0
    $R.provider.add_device_out = 'reused-existing-devnode'
    $R.provider.reused_devnode = $true
    foreach ($sid in @($provExisting)) {
      $rsD = RunFileBounded 'pnputil.exe' @('/disable-device', $sid) 60000
      Start-Sleep -Milliseconds 400
      $rsE = RunFileBounded 'pnputil.exe' @('/enable-device', $sid) 60000
      HB ('p4 provider reuse ' + $sid + ' disable=' + $rsD.rc + ' enable=' + $rsE.rc)
    }
  }
  # /add-device creates the root devnode and binds the [Manufacturer] model.
  if (-not $provReused) {
    HB 'p4 provider pnputil-add-device begin'
    $pd = RunCapShell 'pnputil.exe' @('/add-device', $inf, '/install') 60000
    HB ('p4 provider pnputil-add-device end rc=' + $pd.rc + ' to=' + $pd.to)
    $R.provider.add_device_rc = $pd.rc
    $R.provider.add_device_out = [string]$pd.out
    W ('ProvInstall add-device rc=' + $pd.rc + ' to=' + $pd.to)
    # 官方 WDK devcon 是 pnputil 不创建 root devnode 时的标准 PnP 等价入口。
    if ($pd.rc -ne 0 -and (Test-Path -LiteralPath "$DIR\devcon.exe")) {
      HB 'p4 provider devcon-install begin'
      $dc = RunFileBounded "$DIR\devcon.exe" @('install', $inf, 'root\StfsVolume') 90000
      HB ('p4 provider devcon-install end rc=' + $dc.rc + ' to=' + $dc.to)
      $R.provider.devcon_rc = $dc.rc
      $R.provider.devcon_out = [string]$dc.out
      W ('ProvInstall devcon install rc=' + $dc.rc + ' to=' + $dc.to)
    }
  } else {
    $R.provider.reused_devnode = $true
  }
  HB 'p4 provider enum begin'
  $pe = RunCapShell 'pnputil.exe' @('/enum-devices', '/deviceid', 'ROOT\StfsVolume') 30000
  HB ('p4 provider enum end rc=' + $pe.rc + ' to=' + $pe.to)
  $R.provider.enum_rc = $pe.rc
  $R.provider.enum_text = (([string](($pe.out | Out-String))).Trim())
  W ('ProvEnum rc=' + $pe.rc + ' text=' + $R.provider.enum_text)
  # pnputil/devcon can create a root node in the disabled state on Win11 when
  # the instance was previously removed/reenumerated.  A disabled node never
  # receives IRP_MN_START_DEVICE, so AddDevice may have run while ENABLE/
  # interface publication remain absent.  Enable only the StFS provider
  # instances reported by the native PnP enumeration; do not use a guessed
  # ROOT\SYSTEM\#### path and do not touch unrelated devices.
  $R.provider.enable_device_rc = -1
  $R.provider.enable_device_out = ''
  try {
    $provIds = @()
    foreach ($m in [regex]::Matches([string]$R.provider.enum_text, '(?i)ROOT\\[A-Z0-9_]+\\[A-Z0-9_]+')) {
      if ($m.Value -notin $provIds) { $provIds += $m.Value }
    }
    foreach ($instanceId in $provIds) {
      HB ('p4 provider pnputil-enable begin id=' + $instanceId)
      $en = RunCapShell 'pnputil.exe' @('/enable-device', $instanceId) 30000
      HB ('p4 provider pnputil-enable end id=' + $instanceId + ' rc=' + $en.rc + ' to=' + $en.to)
      $R.provider.enable_device_rc = $en.rc
      $R.provider.enable_device_to = [bool]$en.to
      $R.provider.enable_device_out = [string]$en.out
      W ('ProvEnableDevice id=' + $instanceId + ' rc=' + $en.rc + ' to=' + $en.to)
    }
    if ($provIds.Count -eq 0) { W 'ProvEnableDevice no provider instance reported by native enumeration' }
  } catch { W ('ProvEnableDevice error=' + $_.Exception.Message) }
  # ★task-19②：挂盘前必须让 PnP **扫描**一次。刚 stage 的 INF 不会自动匹配到
  #   内核自报出来的 data device；不 scan 时自报路必然失败，而且报告里区分不出
  #   "INF 没装/没匹配" 与 "PnP 拒绝绑定"（这正是 volid2 点名的两类同形故障）。
  $R.provider.scan_devices_rc = -1
  $R.provider.scan_devices_out = ''
  try {
    $scn = RunCapShell 'pnputil.exe' @('/scan-devices') 90000
    $R.provider.scan_devices_rc = [int]$scn.rc
    $R.provider.scan_devices_to = [bool]$scn.to
    $R.provider.scan_devices_state = $(if ($scn.to) { 'timeout' } elseif ([int]$scn.rc -eq 0) { 'ok' } elseif ([int]$scn.rc -eq -1) { 'not-run' } else { 'exit' })
    $R.provider.scan_devices_out = [string](($scn.out | Out-String)).Trim()
    HB ('p4 provider scan-devices rc=' + $scn.rc + ' to=' + $scn.to)
    W ('ProvScanDevices rc=' + $scn.rc + ' out=' + $R.provider.scan_devices_out)
  } catch { W ('ProvScanDevices error=' + $_.Exception.Message) }
  # 两条**必须落报告**的证据：本卷硬件 ID 的设备枚举 + 服务状态。
  #   有它们才能回答"自报设备到底绑上没有 / 绑到哪个实例上"。
  foreach ($did in @('ROOT\STFS', 'ROOT\StfsVolume')) {
    try {
      $eq = RunCapShell 'pnputil.exe' @('/enum-devices', '/deviceid', $did) 30000
      $tag = if ($did -eq 'ROOT\STFS') { 'enum_rootstfs' } else { 'enum_rootstfsvol' }
      $R.provider[$tag + '_rc'] = [int]$eq.rc
      $R.provider[$tag + '_text'] = [string](($eq.out | Out-String)).Trim()
      W ('ProvEnumDeviceId ' + $did + ' rc=' + $eq.rc + ' text=' + $R.provider[$tag + '_text'])
    } catch { W ('ProvEnumDeviceId ' + $did + ' error=' + $_.Exception.Message) }
  }
  try {
    $sq = Native 'sc.exe' @('query', 'stfsvol') 15000
    $R.provider.svc_stfsvol_rc = [int]$sq.rc
    $R.provider.svc_stfsvol_state = [string]((($sq.out -split '[\r\n]+') | Where-Object { $_ -match 'STATE|状态' }) -join ' ')
    W ('ProvSvc stfsvol rc=' + $sq.rc + ' state=' + $R.provider.svc_stfsvol_state)
  } catch { W ('ProvSvc stfsvol error=' + $_.Exception.Message) }
  HB 'p4 setupapi begin'
  try {
    $sa = RunCap 'findstr.exe' @('/i', 'stfs StfsVolume 0xE0 error', 'C:\Windows\INF\setupapi.dev.log') 10000
    $R.provider.setupapi = [string]$sa.out
    HB ('p4 setupapi end rc=' + $sa.rc + ' to=' + $sa.to)
  } catch { HB ('p4 setupapi error=' + $_.Exception.Message) }
} catch { W ('ProvInstall error=' + $_.Exception.Message) }
try {
  HB 'p4 ProvDiag bounded begin'
  $dk = 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag'
  # Read through the bounded reg.exe file path; Get-ItemProperty can re-enter
  # a mounted provider and strand the worker without returning.
  for ($pi = 0; $pi -lt 10; $pi++) {
    $dp = Diag $dk
    # ★2026-11-08：把 **child / 构建号 / 链接** 也一起抓 —— 现场 agent 会在 p4.5 之后挂住，
    #   而 child 是在 p4 安装瞬间建的；只抓那 5 个键就会把答案丢在缝里。
    foreach ($n in @('ProvAdd','ProvIfRc','ProvEnableRc','ProvNameQ','ProvIdQ',
                     'ProvBuildId','ProvTestSeen','ProvTestQueued','ProvTestWorkerRun','ProvTestFlag',
                     'ProvTestChildRc','ProvChildAdd','ProvChildReuse','ProvChildFdo','ProvChildFdoRc',
                     'ProvChildIfRc','ProvChildRc','ProvChildIoctlRc','ProvChildNoBusPdo','ProvBusRel',
                     'ProvLinkAdd','ProvSuggestQ','ProvBusMissing')) {
      if ($dp.Contains($n)) { $R.provider[$n] = [int]$dp[$n] }
    }
    if ($R.provider.ProvEnableRc -ne -1 -and $R.provider.ProvNameQ -ne -1 -and $R.provider.ProvIdQ -ne -1) { break }
    Start-Sleep -Seconds 1
  }
  HB ('p4 ProvDiag bounded end add=' + $R.provider.ProvAdd + ' if=' + $R.provider.ProvIfRc + ' enable=' + $R.provider.ProvEnableRc + ' nameq=' + $R.provider.ProvNameQ + ' idq=' + $R.provider.ProvIdQ +
      ' build=' + $R.provider.ProvBuildId + ' seen=' + $R.provider.ProvTestSeen + ' queued=' + $R.provider.ProvTestQueued +
      ' wrun=' + $R.provider.ProvTestWorkerRun + ' flag=' + $R.provider.ProvTestFlag + ' childrc=' + $R.provider.ProvTestChildRc +
      ' childadd=' + $R.provider.ProvChildAdd + ' childfdo=' + $R.provider.ProvChildFdo + ' childif=' + $R.provider.ProvChildIfRc +
      ' busrel=' + $R.provider.ProvBusRel + ' link=' + $R.provider.ProvLinkAdd + ' suggest=' + $R.provider.ProvSuggestQ +
      ' err=' + $script:lastDiagErr)
} catch { HB ('p4 ProvDiag bounded error=' + $_.Exception.Message) }

# ---- 5. 阶段判定：rwphase.txt（ro → rw）；rw-done.txt 存在即早退 ----
# Each host validation boot starts from a persistent guest work directory.  Clear
# phase markers only after acquiring the live-owner lock, so stale markers from a
# killed prior run cannot skip the mandatory RO window; the in-process RO→RW
# switch below recreates them after this one-time cleanup.
HB 'p4.1 phase-marker cleanup begin'
foreach ($stale in @('rwphase.txt','sameboot.txt','ro_result.json','rw-done.txt')) {
  try { Remove-Item -LiteralPath (Join-Path $DIR $stale) -Force -ErrorAction SilentlyContinue } catch { }
}
HB 'p4.1 phase-marker cleanup end'
# ★2026-11-07 交接修（问题3）：原来这里先删 rw-done.txt 再 Test-Path ⇒ 判据恒假，
#   下面的早退分支永远不可能命中（交接文件点名的"不能靠恒假/恒真判据"）。
#   真正的单次执行保证是 rwlock 独占：抢不到锁的实例 $script:claimed=false ⇒ PostReport 直接不写。
#   rw-done.txt 从此只作"本轮结果已落盘"的痕迹，不再充当早退判据；把清理动作如实记进报告备查。
$R.agent.markers_cleaned = $true
$R.agent.single_run_guard = 'rwlock'
HB 'p4.2 markers cleaned (single-run guard = rwlock)'
$phase = if (Test-Path "$DIR\rwphase.txt") { (Get-Content "$DIR\rwphase.txt" -Raw).Trim() } else { 'ro' }

# ★B6-102（第2版）：**同进程内切阶段**（不再派生第二个实例）。
#   run89/90 铁证：派生的子进程会在 p6.0 之后被静默收走 —— 无异常、无 trap、无报告，
#   而 SvcState/RunCap 全都有硬上界（四个实例在同一位置消失）。最可能是父进程退出时
#   任务对象（Job —— GoD 建 worker 时本来就在 Job 里，见 L670 的 inJob=1）跟着收人。
#   既然切模式只是"改注册表 + 重新挂一次"，同一个进程接着跑就行，连令牌继承都不必赌。
$phaseRounds = 0
while ($true) {
  $phaseRounds++
  if ($phaseRounds -gt 3) { W '阶段循环超上限 3 ⇒ 退出'; exit 0 }
if ($phase -eq 'ro') {
  # ---- worker（通道 D 副本，完整令牌）：拿到锁即视为已具备特权 ⇒ 跳过 p0.5 的自举/GoD 段 ----
#      （RO 版 worker 同样只跑主流程；p0.5 的授权动作 fire 已做过，副本重入时会再次 secedit，幂等）
# ================= 阶段 RO：无 opt-in ⇒ 写意图全被拒 + 介质零变化 ⇒ 写 opt-in ⇒ 重启 =================
# [worker 占位]
  # ★A/B 对照实验：A=现状 MBR(0x7F) 介质；B=superfloppy（若随件交付 sf.vhd）
  try {
    $claim = @()
    # 清理上一轮被强制终止后遗留的测试盘符。Storage provider 在挂载 FSD
    # 时可能永不返回；把整个枚举/摘除动作隔离到 RunCap 子进程，不能让
    # 认领探针在这里无限等待。仅触碰本测试保留的 Q/R/S/T/U 盘符。
    HB 'p4.5 stale-letter cleanup begin'
    $staleCmd = "`$ErrorActionPreference='SilentlyContinue'; foreach (`$l in @('Q','R','S','T','U')) { `$ap=(`$l + ':' + [char]92); foreach (`$sp in @(Get-Partition -AccessPath `$ap -ErrorAction SilentlyContinue)) { Remove-PartitionAccessPath -DiskNumber ([int]`$sp.DiskNumber) -PartitionNumber ([int]`$sp.PartitionNumber) -AccessPath `$ap -ErrorAction SilentlyContinue } }; 'done'"
    $staleRun = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$staleCmd) 60000
    $R.stale_letter_cleanup = @{ rc = [int]$staleRun.rc; timed_out = [bool]$staleRun.to; out = (Clip $staleRun.out 240) }
    HB ('p4.5 stale-letter cleanup end rc=' + $staleRun.rc + ' to=' + $staleRun.to)
    # ★这一段的 $MED 曾经**还是空串**（第 2066 行才赋值）⇒ Mount-DiskImage 报
    #   "参数 ImagePath 为空字符串"，A 组等于没跑（round-4 实测：getdisk/getpart/getvol 全空）。
    #   这里按 A 组介质在 job 里的固定落点先定住，后续赋值同值，不改语义。
    $MED = "$DIR\medium.vhd"
    # ★盘符：'A'/'B' 是保留给软驱的字母，Windows 不给分区分配 ⇒ 必须用真可用字母。
    #   各组字母互斥且**不与主流程 S 冲突**：无卷分区的 Remove-PartitionAccessPath 会静默失败，
    #   用 S 做探针会留下"already in use"的挂载点，主流程 A1 直接红（round-11 实测）。
    #   A 组 Q / C 组 R / sf 组 T / GPT 组 U。
    $claim += Invoke-ClaimProbe $MED 'Q' 'mbr-0x7f'
    # ★C 组（判定实验）：同一份介质只把分区类型字节改成 0x07 —— 隔离"类型是否决定卷的诞生"
    $m07 = "$DIR\medium07.vhd"
    if (Test-Path -LiteralPath $m07) { $claim += Invoke-ClaimProbe $m07 'R' 'mbr-0x07' }
    $sfPath = "$DIR\sf.vhd"
    if (Test-Path -LiteralPath $sfPath) { $claim += Invoke-ClaimProbe $sfPath 'T' 'superfloppy' }
    else { $claim += @{ shape = 'superfloppy'; image = $sfPath; mounted = $false; err = 'sf.vhd not delivered' } }
    # ★D 组：冻结 StFS GPT GUID；只观察 Windows 存储栈认领，不改变产品常量。
    $gptPath = "$DIR\gpt.vhd"
    if (Test-Path -LiteralPath $gptPath) { $claim += Invoke-ClaimProbe $gptPath 'U' 'gpt-custom-guid' }
    else { $claim += @{ shape = 'gpt-custom-guid'; image = $gptPath; mounted = $false; err = 'gpt.vhd not delivered' } }
    $R.claim = $claim
    foreach ($c in $claim) {
      W ('claim shape=' + $c.shape + ' mounted=' + $c.mounted + ' guid=' + $c.has_guid + ' via=' + $c.mounted_via + ' letter_open=' + $c.letter_open + ' enum=' + $c.enum_ok + ' err=' + $c.err)
      HB ('claim shape=' + $c.shape + ' mounted=' + $c.mounted + ' via=' + $c.mounted_via + ' open=' + $c.letter_open)
    }
  } catch { $R.claim = @(@{ shape = 'error'; err = $_.Exception.Message }) }
  # ★卷身份探针（只问 Windows 有没有给出真实卷身份；与 claim 的"认领尝试"分开记，判据不混）
  try {
    $mi = @()
    $mi += Invoke-MountIdentityProbe $MED 'Q' 'mbr-0x7f'
    $R.mount_identity = $mi
    foreach ($x in $mi) {
      W ('identity shape=' + $x.shape + ' guid=' + $x.volume_guid + ' open=' + $x.open_vol.ok + '/' + $x.open_vol.last + ' mounted=' + $x.is_mounted_letter.ok + '/' + $x.is_mounted_letter.last + ' enum=' + $x.enum_letter.ok + '/' + $x.enum_letter.last + ' diag_missing=' + (@($x.diag_missing) -join ','))
      HB ('identity shape=' + $x.shape + ' guid=' + [bool]$x.has_guid + ' mounted=' + $x.is_mounted_letter.ok + '/' + $x.is_mounted_letter.last + ' enum=' + $x.enum_letter.last)
    }
  } catch { $R.mount_identity = @(@{ shape = 'error'; err = $_.Exception.Message }) }
  W '=== 阶段 RO ==='
  HB 'p5 phase=ro'
  # ★B6-79-run54：**run52 决定性证据** —— svc 取证拿到 `vds~Stopped,vhdmp~Running`。
  #   Virtual Disk Service 停止时，Mount-DiskImage / diskpart 全部经它 ⇒ 表现为超时、0x80070057、
  #   或调用进程在事务中途被收走（即此前误判的「静默终止」）。这里用最保守的方式拉起它。
  # ★task-6：拉起动作保留，但**状态要可判**：记拉起前状态、Start-Service 的 rc、以及拉起后的**回读**状态
  #   （Start-Service 报成功不等于服务真到 Running；宿主会对「vds 拉起后 == Running」直接判红绿）。
  $vdsBefore = '(unknown)'; $vdsStartRc = $null; $vdsStartErr = ''
  W 'vds 查询开始'
  $vdsBefore = SvcState 'vds'
  W ('vds 查询完成 before=' + $vdsBefore)
  # ★B6-82-run59：**Start-Service 是无超时的 cmdlet** —— run58 显示 worker 停在 `p5 phase=ro` 之后、
  #   vds 心跳之前，即卡在 Start-Service（vds 启动慢/等依赖时会无限等）。改用 sc.exe + RunCap，45 s 硬上界。
  W 'vds 拉起开始'
  $vdsStart = StartDetached 'sc.exe' @('start', 'vds')
  W ('vds 拉起已发出 launch_rc=' + $vdsStart.rc + ' pid=' + $vdsStart.pid)
  $vdsStartRc = $vdsStart.rc
  $vdsStartErr = [string]$vdsStart.err
  Start-Sleep -Seconds 2
  $vdsAfter = '(unknown)'
  $vdsAfter = SvcState 'vds'
  W ('p5 vds before=' + $vdsBefore + ' start_rc=' + $vdsStartRc + ' after=' + $vdsAfter)
  HB ('p5 vds before=' + $vdsBefore + ' start_rc=' + $vdsStartRc + ' after=' + $vdsAfter)
  # ★B6-70-run46：Storage 可用性随机的取证 —— vhdmp/vds/VirtualDisk 服务状态。
  $svcCmd = '(Get-Service vhdmp,vds -ErrorAction SilentlyContinue | ForEach-Object { $_.Name + [char]126 + $_.Status }) -join [char]44'
  HB 'p5 caps 取证开始'
  # ★B6-87-run68：**caps 取证改用 sc.exe query**。run67 的 worker 停在 `p5 caps 取证开始` 之后数分钟，
  #   而该步的 RunCap 只有 30 s 上界 ⇒ 说明 `Get-Service`（PS 服务查询栈）在 worker 会话下会挂住、
  #   连 RunCap 的 WaitForExit 都收不回来。sc.exe 是同一事实的更底层通道，且有 15 s 硬上界。
  #   输出格式保持 `name~STATUS,name~STATUS,...`（STATUS 用 sc 的原始大写名，判据对大小写不敏感且白名单是下划线形态）。
  $svcParts = @()
  # ★task-27：只查**真实存在的服务**（vds/vhdmp）。VirtualDisk 不是服务名，sc query 必 NOTFOUND；
  #   修生产端，不放宽宿主白名单。
  foreach ($sn in @('vds', 'vhdmp')) {
    $oq = RunCap 'sc.exe' @('query', $sn) 15000
    $stName = 'NOTFOUND'
    if ($oq.rc -eq 0) {
      $jt = (($oq.out | Out-String))
      if ($jt -match 'START_PENDING') { $stName = 'START_PENDING' }
      elseif ($jt -match 'STOP_PENDING') { $stName = 'STOP_PENDING' }
      elseif ($jt -match 'PAUSED_PENDING') { $stName = 'PAUSED_PENDING' }
      elseif ($jt -match 'CONTINUE_PENDING') { $stName = 'CONTINUE_PENDING' }
      elseif ($jt -match 'RUNNING') { $stName = 'RUNNING' }
      elseif ($jt -match 'STOPPED') { $stName = 'STOPPED' }
      elseif ($jt -match 'PAUSED') { $stName = 'PAUSED' }
    }
    $svcParts += ($sn + [char]126 + $stName)
  }
  $svc = @{ rc = 0; to = $false; out = @(($svcParts -join [char]44)) }
  HB ('p5 caps svc(完整)=' + ($svcParts -join [char]59))
  HB ('p5 caps 取证完成 rc=' + $svc.rc + ' to=' + $svc.to)
  HBN ('p5 svc=' + ([string]($svc.out | Out-String)).Trim() + ' to=' + $svc.to)
  # ★task-6（维护者 采纳建议 3）：vds 状态从心跳变成判据 —— 落 report.caps：
  #   svc = 拉起后的 vhdmp/vds/VirtualDisk 三行取证（与 run52 决定性证据同一口径），
  #   vds_before/vds_start_rc/vds_after = 拉起前状态、Start-Service rc、拉起后的回读。
  $R.caps = @{ svc = (([string]($svc.out | Out-String)).Trim()); vds_before = $vdsBefore;
               vds_start_rc = $vdsStartRc; vds_start_err = $vdsStartErr; vds_after = $vdsAfter }
  HB ('p5 caps svc=' + $R.caps.svc + ' vds_before=' + $vdsBefore + ' start_rc=' + $vdsStartRc + ' after=' + $vdsAfter)
  # ★B6-42-run19：尸检看门狗（只增观测，不动任何判据）。
  #   run15/16/17/18 的 worker 一律在 p5.2/p5.4 的 attach→dismount 链上消失，且无 trap 行、无 BSOD、
  #   无 OOM。要区分『worker 被单独终止』与『整机挂死/重启』，只能靠**独立进程**在旁记录：
  #   看门狗每 5 s 写一行（本实例是否存活 + 最近 System 事件）并 POST 宿主；worker 死了它还活着
  #   ⇒ 单独终止；两者同时停 ⇒ 整机级。日志文件名 wd-<workerpid>.txt，宿主按普通件接收。
  try {
    $WDP = "$DIR\stfs_wd.ps1"
    # ★B6-43-run20：看门狗最小化 —— 去掉 Get-WinEvent（事件日志查询可能挂起，run19 看门狗即因此
    #   以 alive=True 结尾，无法区分『worker 单独死』与『进程树/整机被回收』）。纯循环 + 每条即时 POST。
    $wdBody = @'
param([int]$WP, [string]$D2, [string]$H2)
$t0 = Get-Date
while ($true) {
  $a = ((Get-Process -Id $WP -ErrorAction SilentlyContinue) -ne $null)
  $l = (Get-Date).ToString('HH:mm:ss') + ' w=' + $WP + ' alive=' + $a + ' up=' + [int]((Get-Date) - $t0).TotalSeconds
  try { $l | Out-File -FilePath ("$D2\wd-$WP.txt") -Append -Encoding utf8 } catch { }
  try {
    if (Test-Path "$D2\br.txt") { try { (Get-Content "$D2\br.txt" -Tail 6 | Out-String).Trim() | Out-File -FilePath ("$D2\wd-$WP.txt") -Append -Encoding utf8 } catch { } }
  } catch { }
  try { & curl.exe -s -m 8 -X POST --data-binary ("@$D2\wd-$WP.txt") ($H2 + '/wd-' + $WP) | Out-Null } catch { }
  Start-Sleep -Seconds 5
}
'@
    [IO.File]::WriteAllText($WDP, $wdBody, (New-Object Text.UTF8Encoding($true)))
    HB 'p5 看门狗启动前（即将 .NET Process::Start）'
    # ★B6-82-task7：Start-Process 在 run56/run57 中会卡死且无返回/异常，改用 .NET ProcessStartInfo。
    #   看门狗纯观测、不参与判据；两条启动路都失败时仅记录并继续主流程（可选化，不能反过来卡死被测程序）。
    $wdArgs = @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $WDP, '-WP', $PID, '-D2', $DIR, '-H2', $H)
    $wdArgLine = (($wdArgs | ForEach-Object { Quote ([string]$_) }) -join ' ')
    $wdStarted = $false
    try {
      $wdPsi = New-Object Diagnostics.ProcessStartInfo
      $wdPsi.FileName = $ps; $wdPsi.Arguments = $wdArgLine
      $wdPsi.UseShellExecute = $false; $wdPsi.CreateNoWindow = $true
      $wdPsi.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
      $wdProc = [Diagnostics.Process]::Start($wdPsi)
      if ($null -ne $wdProc) { $wdStarted = $true; W ('p5 .NET watchdog returned pid=' + $wdProc.Id); HB ('p5 .NET watchdog started pid=' + $wdProc.Id) }
      else { HB 'p5 .NET watchdog returned null' }
    } catch { HB ('p5 .NET watchdog failed: ' + $_.Exception.Message) }
    if (-not $wdStarted) {
      try {
        $cmdArgs = '/d /c start "stfs-wd" /b ' + (Quote $ps) + ' ' + $wdArgLine
        $wdPsi2 = New-Object Diagnostics.ProcessStartInfo
        $wdPsi2.FileName = $env:ComSpec; $wdPsi2.Arguments = $cmdArgs
        $wdPsi2.UseShellExecute = $false; $wdPsi2.CreateNoWindow = $true
        $wdProc2 = [Diagnostics.Process]::Start($wdPsi2)
        if ($null -ne $wdProc2) { $wdStarted = $true; W ('p5 cmd watchdog returned pid=' + $wdProc2.Id); HB ('p5 cmd watchdog started pid=' + $wdProc2.Id) }
        else { HB 'p5 cmd watchdog returned null' }
      } catch { HB ('p5 cmd watchdog failed: ' + $_.Exception.Message) }
    }
    if (-not $wdStarted) { W 'p5 看门狗不可用，主流程继续（可选观测）'; HB 'p5 watchdog optional: unavailable' }
  } catch { HB ('看门狗启动失败：' + $_.Exception.Message) }
  # 5.1 干净起点（★B6-37-run15：对照 RO p4 语义）。DriverUnload=NULL ⇒ 已装载的 StFS 驱动
  #   只能靠重启卸掉；对运行中的服务做 sc stop+sc delete 只会把服务标记为删除，
  #   后续 sc create 一律 rc=1072、sc start 一律 rc=1058（run14 W#1036 现场）。
  #   故：任一 StFS 服务 RUNNING ⇒ 重启接力（下一启动即全新装载）；否则才删残留服务/诊断键。
  $needReboot = $false
  HB 'p5.1 服务清理开始（5 个服务）'
  # ★B6-88-run69：**服务清单精简为 stfs/stfsu/stfsx**。
  #   理由：stfsbad/stfsbad2 只是坏变体（neg② ）留下的占位服务，它们的残留**不影响**好驱动 stfs 的装载；
  #   而 run68 硬证据显示 `sc delete stfsbad` 会挂在"待删除"状态（服务有句柄时 SCM 不返回）。
  #   清不掉就不清，如实记录即可 —— 这条清理从来不是判据。
  # ★2026-11-07 交接修（B6 死循环真因）：本清单**必须不含 stfsvol**。
  #   与上方 B6-88-run69 的结论一致（"服务清单精简为 stfs/stfsu/stfsx"），但代码漏改；
  #   而 p4 会**故意**装入并启用 provider 设备（服务名 stfsvol，映像 stfs.sys）——
  #   于是 p5.1 每轮都把"自己刚装好的 provider"判成"残留 RUNNING"：旧代码 ⇒ shutdown /r ⇒
  #   guest 再也不上线；新代码 ⇒ fail-closed 判红。两条都是死路，故在此纠正。
  #   RO/RW 阶段装载的是**另一个文件** stfs-fsd.sys（服务名 stfs），与 stfsvol 不冲突。
  #   stfsvol 仍被查询并如实写进报告（只作诊断，不作阻断判据）。
  $p51i = 0
  foreach ($svc in @('stfs', 'stfsu', 'stfsx')) {
    $p51i++
    $q = Native 'sc.exe' @('query', $svc) 15000
    HBN ('p5.1 q=' + $svc + ' rc=' + $q.rc)
    # ★每服务一行 p5.1.i ⇒ /hb-stage 能区分“第几次卡住”（五次同一 stage 等于没进度）。
    W ('p5.1.' + $p51i + ' q=' + $svc + ' rc=' + $q.rc)
    if ($q.rc -eq 0 -and (($q.out -join "`n") -match 'RUNNING')) {
      W ("残留服务 $svc 处于 RUNNING（驱动不可卸载）⇒ 重启接力")
      HB ('p5.1 running ' + $svc + ' ⇒ reboot')
      $needReboot = $true
    } elseif ($q.rc -eq 0) {
      $dq = Native 'sc.exe' @('delete', $svc) 10000
      if ($dq.to) { HB ('p5.1 删除超时（忽略，不影响装载）：' + $svc) } else { W ('已删残留服务 ' + $svc) }
      W ("已删残留服务 $svc")
    }
  }
  # provider（stfsvol）现状只作诊断记录：它是 p4 自己装出来的，不该阻断 RO 阶段。
  try {
    $qvol = Native 'sc.exe' @('query', 'stfsvol') 15000
    $R.provider.p5_1_stfsvol_rc = $qvol.rc
    $R.provider.p5_1_stfsvol_state = [string]((($qvol.out -split '[\r\n]+') | Where-Object { $_ -match 'STATE|状态' }) -join ' ')
    W ('p5.1 provider stfsvol 诊断 rc=' + $qvol.rc + ' state=' + $R.provider.p5_1_stfsvol_state)
  } catch { W ('p5.1 provider 诊断异常：' + $_.Exception.Message) }
  HB ('p5.1 清理完成 needReboot=' + $needReboot)
  if ($needReboot) {
    # ★2026-11-07 交接修（问题4）：原来这里是裸 `shutdown.exe /r /t 5 /f`，没有 job 级重启计数、
    #   也不上报结果，正是纪律里要消除的"禁止循环重启"路径。
    #   现场依据（run83/84/86/88 一致）：guest 重启后再也不上线，HMP system_reset 也救不回；
    #   而且 VM 是 snapshot=on ⇒ 计数/标记文件重启即还原消失，guest 侧任何"持久化计数"都不可能成立。
    #   故改为 fail-closed：不重启、如实上报红点后退出。重启 VM 只由宿主 VBoxVm 生命周期负责
    #   （poweroff + start 会还原快照），那是唯一可观测、可重入的重启路径。
    $R.agent.reboot = @{ attempted = $false; blocked_by = 'residual-running-service'; need = $true }
    W 'p5.1 残留 StFS 服务 RUNNING（驱动不可卸载）⇒ 拒绝 guest 自重启，交宿主重启 VM'
    HB 'p5.1 reboot refused fail-closed'
    PostReport 'p5.1：残留 StFS 服务处于 RUNNING，驱动不可卸载；按纪律拒绝 guest 自重启（交宿主重启 VM）' | Out-Null
    Release-AgentLock
    exit 1
  }
  # ★B6-86-run67：**注册表递归删除改 reg.exe + 硬上界**。
  #   run66 的 worker #4504 走过 .NET 看门狗与 p5.1（`已删残留服务 stfsbad/stfsbad2`）之后 1 小时无更新，
  #   而 `p5.2 warmup skipped` 的心跳没出现 ⇒ 死点就在这三处 `Remove-Item -Recurse -Force` 注册表删除上：
  #   PS 5.1 对已存在键逐项递归删除、无超时、遇占用/权限会长时间重试。改用 reg.exe（有 RunCap 30 s 上界）。
  $rkList = @('HKLM\SYSTEM\CurrentControlSet\Control\StFSDiagBad', 'HKLM\SYSTEM\CurrentControlSet\Control\StFSDiagBad2')
  foreach ($rk in $rkList) {
    $rd = RunCap 'reg.exe' @('delete', $rk, '/f') 30000
    if ($rd.rc -eq 0) { W ('已删注册表键 ' + $rk) }
  }
  HB 'p5.1 注册表清理完成'
  # 5.2 介质基准 sha
  #   ★B6-37（run13 根因，判据不变）：attach 前**必须**换全新磁盘签名（偏移 440）。
  #     证据：W#3644 attach rc=0 但 diag 里只有 DriverLoaded/DevExtBytes，**没有 MountCalls/StepTry**
  #     ⇒ 挂载管理器按"同签名 = 已知卷"去重，没向刚装载的 FSD 广播 IRP_MN_MOUNT_VOLUME。
  #     RO 版正对照每次 attach 前都 PatchInPlace 440 换签名（"卷身份必须全新，否则挂载管理器会去重"）；
  #     宿主 norm_sha() 的实现说明也写明"访客交回的介质里那 4 字节被换成了写版签名"——
  #     即本步本就该打签名；宿主比对前把 440..443 归零，故打签名不改变任何判据。
  #     sha_patch 记录在**打签名之后**，"探针后零变化"判据原样成立。
  $MED = "$DIR\medium.vhd"
  $R.ro.sha_patch = $null
  W ('RO 介质基准 sha（打签名前）=' + (Hash $MED))
  # ★B6-58-run35：预热再增到 **3 轮**。RO 绿版正对照（p8）之前有 p3.6 / p5.5 / p7 **三次** attach/detach，
#   其正对照是当次启动的**第 3 次** attach 才拿到 MountCalls:1；写版 2 轮预热后正对照仍无 Mounted，故对齐 3 轮。
#   run33/34 已走通「预热→装载→正对照 attach」，说明 Mount 优先 + 宿主链已稳定。
# ★B6-57-run34：预热**恢复 2 轮**。run33 已走通「预热→装载→正对照 attach」，但 diag 只有
#   {DriverLoaded, DevExtBytes}、没有 Mounted ⇒ 驱动从未收到 MOUNT_VOLUME；RO 绿盘的正对照是当次启动
#   **第 3 次** attach 才拿到 MountCalls:1。此前 run26 的「第 2 轮预热即死」已定位为 diskpart 污染 vds
#   （B6-56 已把 Mount 提到首位、diskpart 降为兜底），故可安全恢复 2 轮。判据不变。
# ★B6-41-run18：预热**移到装载驱动之前**（对齐 RO 绿盘真实顺序：RO 版 p5.5 caps.probe 在驱动装载前
  #   就把 medium.vhd attach/detach 过；p8 正对照是当次启动第 3 次 attach 才拿到 MountCalls:1）。
  #   run15/16/17 三轮硬证据：预热放在 sc create/start 之后时，驱动一旦在 MOUNT_VOLUME 里认领卷并
  #   持有 VPb 引用，随后的 Dismount-DiskImage 就会长时间卡住（RunCap 90 s 超时都到不了），
  #   worker 在 attach/detach 链上反复消失、锁被下一实例接管 ⇒ 每轮只能走到 p5.4 就重启。
  #   预热只动挂载管理器侧的卷身份，不写介质内容；签名位 440..443 宿主 norm_sha 归零，判据不变。
  $R.ro.warmup = @()
  # ★B6-74-run49：**删除 p5.2 预热，对齐 RO**。
  #   RO 的 agent 里根本没有 p5.2 预热：它的阶段序列是 p3 → p3.6 → p4 → p5.5 caps → p6 neg1 → p7 neg2 → p8 pos，
  #   每次 attach 前只用 PatchInPlace 换磁盘签名（RO 源第 1513 行附近的注释），没有"先预热 3 轮"这一步。
  #   写版的 3 轮预热是 B6-37 时代为解决「挂载管理器去重」自行加的；而正对照自身也已换签名 ⇒ 预热是冗余的。
  #   run44/46/47 三轮铁证：预热阶段的 attach 本身就是被静默终止的那一处（run47：attach st0= 之后约 29 s 同停）。
  #   故直接把预热整段删除，让流程变成 RO 的形状：装载驱动 → 负对照 → 正对照（每次 attach 前换签名）。
  $R.ro.warmup = @()
  HB 'p5.2 warmup skipped（对齐 RO：无预热）'
  # 5.25 负对照①（P6，只增）：坏 MZ 的驱动变体**必须装载失败**。
  #   ★为什么这一条不占额外启动：坏镜像永远不会真的装载成功 ⇒ 不存在「装载后不可卸载」
  #     的冲突（DriverUnload=NULL ⇒ 切模式必须重启）。可装载但必须拦住的变体（neg②/③）才需要单独一轮。
  #   ★牙齿：只断言 start_rc≠0 会被「服务没建出来 / 路径写错」糊弄过去 ⇒ 同时要求
  #     create_rc=0（服务确实存在）与 query 的 STATE 在场且不含 RUNNING；紧接着的 5.3 好驱动
  #     create/start 都 rc=0 ⇒ 差异只能来自镜像本身（宿主还有一条正对照：好驱动 STATE 含 RUNNING）。
  $neg1 = @{ present = $false }
  try {
    $nv = "$DIR\stfs-badmagic.sys"
    if ((Test-Path $nv) -and ((Get-Item $nv).Length -gt 0)) {
      Copy-Item -LiteralPath $nv -Destination "$DRV\stfs-badmagic.sys" -Force
      Native 'sc.exe' @('delete', 'stfsx') 30000 | Out-Null
      $c1 = Native 'sc.exe' @('create', 'stfsx', 'type=', 'filesys', 'start=', 'demand', 'binPath=', '\SystemRoot\System32\drivers\stfs-badmagic.sys') 30000
      $s1 = Native 'sc.exe' @('start', 'stfsx') 60000
      $q1s = (Native 'sc.exe' @('query', 'stfsx') 30000).out
      $d1 = Native 'sc.exe' @('delete', 'stfsx') 30000
      $st1 = (($q1s -split '[\r\n]+') | Where-Object { $_ -match 'STATE|状态' }) -join ' '
      $neg1 = @{ present = $true; file = 'stfs-badmagic.sys'; create_rc = $c1.rc; create_out = (Clip $c1.out 160);
                 start_rc = $s1.rc; start_out = (Clip $s1.out 240); state = $st1; delete_rc = $d1.rc }
      W ('负① stfs-badmagic.sys create=' + $c1.rc + ' start=' + $s1.rc + ' state=' + $st1)
      HB ('p5.25 neg1 start_rc=' + $s1.rc + ' state=' + $st1 + ' delete=' + $d1.rc)
    } else {
      $neg1 = @{ present = $false; err = '取件里没有 stfs-badmagic.sys（或长度为 0）' }
      W '负① 变体缺失 ⇒ 如实记录（宿主判红）'
      HB 'p5.25 neg1 variant missing'
    }
  } catch { $neg1 = @{ present = $false; err = $_.Exception.Message }; W ('负① 异常：' + $_.Exception.Message) }
  $R.ro.neg1 = $neg1
  # ★2026-11-07：装载 FSD 的整段已**移到首次 attach 之后**（见下面 if ($k -eq 0) 块）。
  #   原因见该处注释：先有卷、后加载 FSD 才会收到 IRP_MN_MOUNT_VOLUME。
  # 5.4 打全新磁盘签名 ⇒ 挂介质 ⇒ 等挂载（附带记 RwMounted —— 必须 ≠1）
  #   每轮尝试都换一个**新的**磁盘签名；挂不上就先摘干净再换签名重来（有界 3 轮）。
  #
  # ★B6-37-run15：正对照 attach 之前先做**预热 attach/detach 周期**（对照 RO 的实际绿盘顺序）。
  #   run14 硬证据：写路径当次启动的**第一次** attach（W#896，rc=0 how=mount-diskimage，
  #   驱动全新装载 rc=0/0）40×3s 内 diag 始终只有 {DriverLoaded,DevExtBytes} —— **没有 MountCalls**，
  #   即 IRP_MN_MOUNT_VOLUME 从未被派发到 StFS（MountCalls 是 MOUNT_VOLUME 分支的第一条语句）。
  #   RO 绿盘的 p8 正对照则是当次启动的**第 3 次** attach（此前 p3.6/p5.5/p7 已各自 attach/detach 过），
  #   它拿到了 MountCalls:1 Mounted:1。⇒ 首次 attach 不触发对已装载 FSD 的挂载广播，
  #   先用预热周期把介质在挂载管理器侧"走一遍"，正对照 attach 才能收到广播。
  #   预热每轮同样换新签名（440..443，宿主 norm_sha 归零，不影响任何判据），attach 后立刻 detach。
  $R.ro.attempts = @()
  $mounted = $false
  $d = @{}
  $at = $null
  for ($k = 0; $k -lt 3 -and -not $mounted; $k++) {
    # 第一次打签名前先备份**原始**磁盘签名（取件阶段要靠它还原，保证清单 sha 逐字节成立）
    if ($k -eq 0 -and -not (Test-Path $SIGBAK)) {
      $orig = ReadSig $MED
      # ★B6-94-run76：**把"第二块只读虚拟盘"下线，再 attach 副本**。
      #   假设：宿主把 medium.vhd 以 raw 只读方式挂进来时，挂载管理器在 boot 阶段就可能把它识别成
      #   一个 StFS 卷（占用卷身份）⇒ 之后我们 attach 同一介质的副本时，按"同卷已挂载"去重、不再广播 MOUNT_VOLUME。
      #   这与 diag 里始终没有 MountCalls、而 attach 本身 rc=0 的现象完全吻合。
      #   做法：attach 之前用 diskpart 把 disk 1 offline（只下线，不删除、不写数据）。
        $off = Dp @('select disk 1', 'offline disk')
        HB ('p5.3 disk1 offline rc=' + $off.rc + ' to=' + $off.to)
      if ($null -ne $orig) { [IO.File]::WriteAllBytes($SIGBAK, $orig); W ('RO 已备份原始磁盘签名=' + ([BitConverter]::ToString($orig))) }
    }
    # 顺序要紧：重试时必须**先摘除**（否则介质被 VHD 独占，PatchInPlace 写不进去），
    # 再打新签名，再挂。
    if ($k -gt 0) {
      $dd = DetachVhd $MED; $null = WaitFree $MED 60
      W ('RO 重试前摘除 rc=' + $dd.rc + ' how=' + $dd.how)
      HB ('p5.4 ro detach k=' + $k + ' rc=' + $dd.rc + ' how=' + $dd.how)
    }
    $sig = NewSig
    $sigSha = PatchInPlace $MED 440 $sig
    if ($null -eq $sigSha) { W ('RO 打签名失败（k=' + $k + '，介质仍被独占？）⇒ 如实记录'); }
    $R.ro.sha_patch = $sigSha
    W ('RO 打磁盘签名 k=' + $k + ' sig=' + ([BitConverter]::ToString($sig)) + ' sha=' + $sigSha)
    HB ('p5.4 ro sig k=' + $k + ' sha=' + $sigSha)
    # ★B6-89-run70：**attach 前先把驱动 diag 基线读出来并上传**。
    #   run69 卡在 p5.4 之后 6 分钟，而 guest 还活着（fire 心跳持续）⇒ 不是整机死锁，是 attach/MOUNT_VOLUME 环节。
    #   若驱动收到了 IRP_MN_MOUNT_VOLUME，diag 里会出现 MountCalls；没有就是广播没到驱动。
    #   这一步只看注册表，不起子进程、不碰 Storage，零风险。
    DiagSnap 'p5.4后(attach前)'
  # ★B6-90-run71：**驱动装载后的 Storage 探测**。此前的 DiagSnap 只读注册表（不走 Storage），
  #   所以不能证明那时 vds 还可用。这里在真正 attach 之前先打三枪，每枪都有硬上界：
  #   ① sc query vds（SCM，不经 vds 的 COM）② Get-DiskImage（vds/vhdmp 的 COM）③ Get-Disk（存储栈枚举）。
  #   若 ① 通而 ② 卡 ⇒ 问题在 vds 的 COM 层；若 ① 也卡 ⇒ 整个存储栈已被拖住。
  $pr1 = RunCap 'sc.exe' @('query', 'vds') 15000
  HB ('probe1 sc query vds rc=' + $pr1.rc + ' to=' + $pr1.to)
  $pr2 = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command', ("Get-DiskImage -ImagePath '" + $MED + "' | Out-Null; 'ok'")) 20000
  HB ('probe2 Get-DiskImage rc=' + $pr2.rc + ' to=' + $pr2.to)
  $pr3 = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command', 'Get-Disk | Out-Null; "ok"') 20000
  HB ('probe3 Get-Disk rc=' + $pr3.rc + ' to=' + $pr3.to)
    # Mounted is a last-attempt latch; a changed DevSeq is durable attach proof.
    $roBaseSnap = Diag $KD
    $roBaseDev = Get-DiagInt $roBaseSnap 'DevSeq'
    $roBaseMounted = Get-DiagInt $roBaseSnap 'Mounted'
    $roBaseMissing = ($null -eq $roBaseDev)
    $at = AttachVhd $MED
    $R.ro.attempts += @{ k = $k; sig = ([BitConverter]::ToString($sig)); sha = $sigSha; rc = $at.rc; how = $at.how; to = [bool]$at.to; base_dev = $roBaseDev; base_missing = $roBaseMissing; base_mounted = $roBaseMounted }
    W ('RO attach k=' + $k + ' rc=' + $at.rc + ' how=' + $at.how)
    HB ('p5.4 ro attach k=' + $k + ' rc=' + $at.rc + ' how=' + $at.how)
    # ★2026-11-07：**顺序反转 —— 先把介质挂上，再装载 FSD**。
    #   实验（.tools/probe-mount.png）：卷先存在、后 sc start ⇒ MountVolIrp=1 / MountCalls=1 /
    #   MountVolRc=0 / Mounted=1 / MountPublished=1 / MountPublishRc=0，且 RwMounted=0（正是 RO 基线）。
    #   而原顺序（先 sc start 再 attach）下，当次启动的 attach 不产生挂载广播；
    #   本文件 2867 行的历史注释也记着同一现象，只是用"预热 attach"绕过。既然有更直接的解，按证据来。
    if ($k -eq 0) {
  # 5.3 装载服务（不写 RwMount —— opt-in 缺失 ⇒ 默认只读）
  HB 'p5.3 装载前（create）'
  # 2026-11-09 physics: load the FSD from a build-unique file and recreate the service,
  # so a stale service binPath or a locked stfs-fsd.sys can never keep us on an old image.
  $fsdUniq = "stfs-fsd-" + ([string]$hWantFsd).Substring(0,8) + ".sys"
  $fsdPath = Join-Path $env:SystemRoot ("System32\drivers\" + $fsdUniq)
  try {
    if ((Hash $fsdPath) -ne $hWantFsd) { Copy-Item -LiteralPath $wantFsd -Destination $fsdPath -Force -ErrorAction Stop }
  } catch { HB ("p5.3 fsd unique copy failed: " + $_.Exception.Message) }
  HB ("p5.3 fsd image " + $fsdUniq + " sha=" + (Hash $fsdPath))
  $null = Native "sc.exe" @("delete", "stfs") 20000
  $sc0 = Native "sc.exe" @("create", "stfs", "type=", "filesys", "start=", "demand", "binPath=", ("\SystemRoot\System32\drivers\" + $fsdUniq)) 30000
  HB ('p5.3 create rc=' + $sc0.rc)
  $R.ro.load = @{ create_rc = $sc0.rc; create_out = (Clip $sc0.out 160) }
  HBN 'p5.3 create 完成，开始 start'
  $sc1 = Native 'sc.exe' @('start', 'stfs') 60000
  HB ('p5.3 start rc=' + $sc1.rc)
  $R.ro.load.start_rc = $sc1.rc
  $R.ro.load.query = (Clip $sc1.out 160)
  # ★sc create 会重建服务键 ⇒ Parameters 被清空。把本轮需要的参数在**挂载前**补写回去，
  #   否则驱动挂载时重读为 0（S1Enter=1 但 ReportDetRc 缺失、RawOobSelf 不跑，都是这个原因）。
  try {
    if (Test-Path $KD_SVC_PARAMS) {
      if ($script:REPORTED_DEV) {
        Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop
        $script:REPORTED_DEV_SET = [int](Get-ItemProperty -Path $KD_SVC_PARAMS -Name 'ReportedDev' -ErrorAction Stop).ReportedDev
        $script:REPORTED_DEV_RC = 0
      # ★全局开关（不依赖服务名）：驱动在服务 Parameters 读到 0 时会回退读 HKLM\SOFTWARE\StFS\ReportedDev。
      try {
        if (-not (Test-Path 'HKLM:\SOFTWARE\StFS')) { New-Item -Path 'HKLM:\SOFTWARE\StFS' -Force | Out-Null }
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\StFS' -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop
      } catch { }
      # ★S1：驱动 role 不同（stfs / stfsvol），另一个服务键存在时也补写一次（只写已存在的键）。
      try {
        $P2 = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfsvol\Parameters'
        if (Test-Path $P2) { Set-ItemProperty -Path $P2 -Name 'ReportedDev' -Value 1 -Type DWord -ErrorAction Stop }
      } catch { }
      }
      if ($script:RAW_OOB_SELFTEST) {
        Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'RawOobSelfTest' -Value 1 -Type DWord -ErrorAction Stop
      }
      if ($script:CHILDVOL_ENABLED) {
        Set-ItemProperty -Path $KD_SVC_PARAMS -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
      try {
        if (-not (Test-Path 'HKLM:\SOFTWARE\StFS')) { New-Item -Path 'HKLM:\SOFTWARE\StFS' -Force | Out-Null }
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\StFS' -Name 'ChildVol' -Value 1 -Type DWord -ErrorAction Stop
      } catch { }
      }
      $script:PARAMS_REWRITE_N = [int]$script:PARAMS_REWRITE_N + 1
      HBN ('p5.3 params rewritten after sc create n=' + $script:PARAMS_REWRITE_N)
    }
  } catch { W ('p5.3 params rewrite failed: ' + $_.Exception.Message) }
  # ★P6：正对照——好驱动装载后的 STATE 必须真能看到 RUNNING，否则负①那条「不含 RUNNING」就是瞎子。
  $st0 = ((Native 'sc.exe' @('query', 'stfs') 30000).out -split '[\r\n]+') | Where-Object { $_ -match 'STATE|状态' }
  $R.ro.load.state = (@($st0) -join ' ')
  W ('RO sc create rc=' + $sc0.rc + ' start rc=' + $sc1.rc + ' state=' + $R.ro.load.state)
  HB ('p5.3 ro sc rc=' + $sc0.rc + '/' + $sc1.rc + ' state=' + $R.ro.load.state)
  DiagSnap 'p5.3后'
  # ★B6-37-run15：装载失败即本轮失败（run14 W#1036 现场：create rc=1072 / start rc=1058 ——
  #   服务已被上一实例标记删除、驱动并未注册；此时若继续 attach，介质虽挂上却无人接收挂载广播，
  #   表现为 diag={} 永远等不到 MountCalls，白等一轮）。这里如实记录并干净退出，等下一次启动重来。
  if ($sc0.rc -ne 0 -or $sc1.rc -ne 0) {
    $R.ro.load.failed = $true
    $R.ro.load.fail_reason = ('sc create rc=' + $sc0.rc + ' / sc start rc=' + $sc1.rc)
    W ('RO 装载失败 ⇒ 本轮终止：' + $R.ro.load.fail_reason)
    HB ('p5.3 ro load failed ' + $R.ro.load.fail_reason)
    PostReport ('RO 阶段装载失败：' + $R.ro.load.fail_reason) | Out-Null
    Uplog
    Release-AgentLock
    exit 0
  }
    }
    # B6：挂载证明必须在有“本轮挂载”键的诊断快照上完成。若 Mounted/DevSeq
    # 都缺失，驱动没有进入挂载处理路径；继续空转 90×5 s 只会掩盖失败并耗尽
    # 宿主预算，所以 fail-closed 记录原因后立即结束本次等待。
    # ★2026-11-07（按 NT 规范，非猜测）：**挂载广播只在"非直接打开"卷设备时才发起**。
    #   名字解析的公开实现（ReactOS `ntoskrnl/io/iomgr/file.c`，GPL-2.0，仅作行为对照）明确：
    #     DirectOpen = 无剩余名 && 无 RelatedFileObject && DesiredAccess 只含
    #                 (SYNCHRONIZE|FILE_READ_ATTRIBUTES|READ_CONTROL|ACCESS_SYSTEM_SECURITY|WRITE_OWNER|WRITE_DAC)
    #     且 `if (DeviceObject->Vpb && !DirectOpen) IopCheckVpbMounted(...)` 才尝试挂载。
    #   所以 Get-Volume / Get-Partition / Add-PartitionAccessPath / 纯元数据打开**全都不会挂载**。
    #   实测（probe8）：`dir S:\`（FILE_LIST_DIRECTORY）之后 MountVolIrp=1 / MountCalls=1 /
    #   Mounted=1 / MountVolRc=0 / StepOk=8，且能列出真实目录 ⇒ 必须先用非直接打开踢一次。
    $kick = @{ ok = $false; how = ''; err = '' }
    try {
      $viK = Get-AcceptVolume $MED
      if ($viK.ok) {
        # ★2026-11-07：**用专用盘符 T: 做触发**，不要占用 S: —— RO 介质因 detach=locked 摘不掉，
        #   若这里占了 S:，后续 accept/RW 的 Add-PartitionAccessPath 会报
        #   "The requested access path is already in use"，A1/A2/A3/UI 成片红（run-11 实测）。
 $mpK = Set-AcceptMountPoint $viK 'T'
        $kick.how = 'letter:' + [string]$mpK.mp
        for ($kt = 0; $kt -lt 3 -and -not $kick.ok; $kt++) {
          try { $null = [IO.Directory]::GetFileSystemEntries('T:\'); $kick.ok = $true }
          catch { $kick.err = $_.Exception.Message; Start-Sleep -Seconds 2 }
        }
      } else { $kick.how = 'volume-unresolved'; $kick.err = [string]$viK.err }
    } catch { $kick.how = 'kick-exception'; $kick.err = $_.Exception.Message }
    $R.ro.mount_kick = $kick
    W ('RO mount kick ok=' + $kick.ok + ' how=' + $kick.how + ' err=' + $kick.err)
    HB ('p5.4 ro mount kick ok=' + $kick.ok + ' how=' + $kick.how)
    $roWaitWhy = 'timeout'
    $roWaitIters = 0
    $roWaitKeys = @()
    $roWaitErrors = @()
    $roDiagEvidence = @{}
    for ($i = 0; $i -lt 12; $i++) {
      $roWaitIters = $i + 1
      if ($i -eq 0) { HB 'p5.4 ro wait diag begin' }
      $d = Diag $KD
      $diagErr = [string]$script:lastDiagErr
      if ($diagErr) {
        $roWaitErrors += @{ iter = $i; error = $diagErr }
        HB ('p5.4 ro wait diag error k=' + $k + ' i=' + $i + ' err=' + $diagErr)
      }
      if ($i -eq 0) { HB ('p5.4 ro wait diag end err=' + $diagErr) }
      # Keep the last non-empty snapshot: a transient reg.exe failure must not
      # erase the useful pre-failure mount evidence from the final report.
      if ($d.Count -gt 0) {
        $roDiagEvidence = $d
        $roWaitKeys = @($d.Keys | ForEach-Object { [string]$_ } | Sort-Object)
      }
      $roDevNow = Get-DiagInt $d 'DevSeq'
      # Mounted is only fresh evidence when the baseline explicitly said it was
      # not mounted. If that baseline field is absent, require a changed DevSeq.
      $mountedFresh = ($d.Mounted -eq 1 -and $null -ne $roBaseMounted -and $roBaseMounted -ne 1)
      $devFresh = ($null -ne $roDevNow -and $null -ne $roBaseDev -and $roDevNow -ne $roBaseDev)
      if ($mountedFresh -or $devFresh) {
        $mounted = $true
        $roWaitWhy = 'mounted'
        HB ('p5.4 ro wait mounted k=' + $k + ' i=' + $i + ' keys=' + ($roWaitKeys -join ','))
        break
      }
      if (-not $d.ContainsKey('Mounted') -and $null -eq $roDevNow) {
        $roWaitWhy = 'diag-keys-missing'
        HB ('p5.4 ro wait abort k=' + $k + ' i=' + $i + ' why=diag-keys-missing keys=' + ($roWaitKeys -join ','))
        break
      }
      HBN ('p5.4 ro wait mount k=' + $k + ' i=' + $i + ' diag=' + (($d | ConvertTo-Json -Compress) | Out-String).Trim())
      Start-Sleep -Seconds 5
    }
    $roDiagForReport = $d
    if ($roDiagEvidence.Count -gt 0) { $roDiagForReport = $roDiagEvidence }
    $d = $roDiagForReport
    $R.ro.wait = @{ iters = $roWaitIters; why = $roWaitWhy; keys = ($roWaitKeys -join ','); errors = @($roWaitErrors); base_mounted = $roBaseMounted; diag = $roDiagForReport }
  }
  # ★task-6：AttachVhd 早就在返回里算了 verified（子进程 Get-DiskImage 真值），但旧记录没把它带出来
  #   ⇒ 宿主那条「挂载后独立真值自证」在 mount-diskimage 路径上**永远不可能绿**。这里如实带出。
  $R.ro.attach = @{ rc = $at.rc; how = $at.how; timed_out = [bool]$at.to; out = (Clip $at.out 240); verified = ($at.verified -eq $true) }
  $R.ro.mounted = $mounted
  # Report the last non-empty wait snapshot, not an empty transient read.
  $R.ro.diag = $roDiagForReport
  $devs = DevList
  $devIdx = -1
  if ($devs.Count -gt 0) { $devIdx = $devs[0] }
  W ('RO 设备索引=' + $devIdx)
  W ('RO mounted=' + $mounted + ' diag=' + (($d | ConvertTo-Json -Compress) | Out-String).Trim())
  HB ('p5.4 ro mounted=' + $mounted + ' RwMounted=' + $d.RwMounted)
  # 5.5 三个写意图探针（只记观测；红绿由宿主判）
  $probes = @()
  $probeNames = @(
    @{ n = 'create_generic_write'; kind = 'c' },
    @{ n = 'delete_existing';        kind = 'd' },
    @{ n = 'mkdir_probe';            kind = 'm' })
  foreach ($pb in $probeNames) {
    $rec = @{ name = $pb.n }
    try {
      if ($devIdx -ge 0) {
        $rp = '\\?\GLOBALROOT\Device\StfsVolume' + $devIdx
        if ($pb.kind -eq 'c') {
          $h = [StfsW]::CreateFileW(($rp + '\wp_probe'), $RW_ACCESS_U32, 7, [IntPtr]::Zero, 2, 0x80, [IntPtr]::Zero)
          if ($h -ne [IntPtr](-1)) { $rec.ok = $true; $rec.last = 0; $rec.hr = 0; [StfsW]::CloseHandle($h) | Out-Null }
          else { $rec.ok = $false; $rec.last = [Runtime.InteropServices.Marshal]::GetLastWin32Error(); $rec.hr = HRFROMWIN32 $rec.last }
        } elseif ($pb.kind -eq 'd') {
          $h = [StfsW]::CreateFileW(($rp + '\c\g'), 0x00010000, 7, [IntPtr]::Zero, 3, 0x80, [IntPtr]::Zero)
          if ($h -ne [IntPtr](-1)) { $rec.ok = $true; $rec.last = 0; $rec.hr = 0; [StfsW]::CloseHandle($h) | Out-Null }
          else { $rec.ok = $false; $rec.last = [Runtime.InteropServices.Marshal]::GetLastWin32Error(); $rec.hr = HRFROMWIN32 $rec.last }
        } else {
          $rec.ok = [StfsW]::MkDir(($rp + '\wp_dir_probe'))
          if ($rec.ok) { $rec.last = 0; $rec.hr = 0 } else { $rec.last = [StfsW]::Last; $rec.hr = HRFROMWIN32 $rec.last }
        }
      } else {
        $rec.ok = $false; $rec.last = -1; $rec.hr = -1; $rec.err = '没有可用 StfsVolume 设备名'
      }
    } catch { $rec.ok = $false; $rec.err = $_.Exception.Message }
    W ('RO 探针 ' + $pb.n + ' ok=' + $rec.ok + ' last=' + $rec.last + ' hr=' + $rec.hr)
    $probes += $rec
  }
  $R.ro.probes = $probes
  # ---- p5.5b 验收 A5：RO 卷上真实 Shell 复制必须被拒（写入保护），源/介质零变化 ----
  #   注意：**目的地不存在本身不算证据**；必须真的发起 SHFileOperation 且拿到错误/中止，
  #   同时源文件 sha 前后一致（本段之后紧接着就算介质 sha_after_ops）。
  $RA = @{ copy = @{} }
  try {
    $vi0 = Get-AcceptVolume $MED
    if ($vi0.ok) {
      $mp0 = Set-AcceptMountPoint $vi0 'R'
      $srcP0 = "$DIR\acc_ro_src.bin"
      [IO.File]::WriteAllBytes($srcP0, (New-Object byte[] 4096))
      $shaB = ''
      try { $shaB = (Get-FileHash -LiteralPath $srcP0 -Algorithm SHA256 -ErrorAction Stop).Hash.ToLower() } catch { }
      $cp0 = Invoke-AcceptCopy $srcP0 'R:\acc_ro_dst.bin'
      $shaA = ''
      try { $shaA = (Get-FileHash -LiteralPath $srcP0 -Algorithm SHA256 -ErrorAction Stop).Hash.ToLower() } catch { }
      $cp0.sha_src_before = $shaB
      $cp0.sha_src_after = $shaA
      $cp0.vol = @{ ok = $vi0.ok; guid = $vi0.guid; mp = $mp0.mp; set_rc = $mp0.set_rc;
                    by_letter_ok = $mp0.by_letter_ok; mp_in_accesspaths = $mp0.mp_in_accesspaths }
      try {
        $pn0 = 0
        foreach ($p in @($vi0.parts)) { $pn0 = [int]$p.PartitionNumber; break }
        Remove-PartitionAccessPath -DiskNumber ([int]$vi0.disk_number) -PartitionNumber $pn0 -AccessPath ('R:' + [char]92) -ErrorAction Stop
      } catch { }
      $RA.copy = $cp0
    } else {
      $RA.copy = @{ api = 'SHFileOperationW'; rc = -1; dst_exists = $false;
                    err = ('volume-not-resolved: ' + $vi0.err) }
    }
  } catch { $RA.copy = @{ api = 'SHFileOperationW'; rc = -1; dst_exists = $false; err = $_.Exception.Message } }
  $R.ro.accept = $RA
  W ('p5.5b ro copy rc=' + $RA.copy.rc + ' aborted=' + $RA.copy.aborted + ' dst_exists=' + $RA.copy.dst_exists + ' err=' + $RA.copy.err)
  HB ('p5.5b ro copy rc=' + $RA.copy.rc + ' aborted=' + $RA.copy.aborted + ' dst=' + $RA.copy.dst_exists + ' err=' + $RA.copy.err)

  # 5.6 探针后介质 sha（须与签名补丁后 sha 相等 = 零变化）
  $R.ro.sha_after_ops = HashShared $MED
  W ('RO sha_after_ops=' + $R.ro.sha_after_ops)
  # ★P5（只增）：宿主权威锚定。上面那条零变化是访客自己比自己（打签名后的 sha vs 探针后的 sha）；
  #   这里另算一份「签名位 440..443 归零后」的归一化 sha，由宿主拿它与**供件 vhd 的归一化 sha**直接对账。
  $R.ro.norm_sha_after_ops = HashSharedNorm $MED
  W ('RO norm_sha_after_ops=' + $R.ro.norm_sha_after_ops)
  # 5.7 摘除 → 写 opt-in → 落 RO 观测 → 重启进 RW
  # ★2026-11-07（run-17 现场）：RO 摘盘前也要先让卷自愿卸下 —— 否则 RO detach 必然 124，
  #   介质留在挂载态 ⇒ RW 阶段的 attach 只能是 `already`（C2 判据明确不许 already），
  #   同时 C1 的 4 条摘除判据也全红。
  #   run-18/19 又证伪了"用户态开卷"：盘符不立起、卷 GUID 访问路径为空 ⇒ 改走驱动兜底 IOCTL。
  try {
    $dvSeq = Get-DiagInt (Diag $KD) 'DevSeq'
    if ($null -ne $dvSeq -and $dvSeq -ge 0) {
      $rel = ReleaseByDevSeq ([int]$dvSeq)
      HB ('RO release-ioctl dev=' + $rel.dev + ' opened=' + $rel.opened + ' rc=' + $rel.rc + ' err=' + $rel.err)
    } else { HB 'RO release-ioctl skipped (no DevSeq)' }
  } catch { HB ('RO release-ioctl error=' + $_.Exception.Message) }
  foreach ($vp in (MediumVolumePaths $MED)) {
    $rvr = ReleaseVolume $vp
    HB ('RO pre-detach release ' + $vp + ' opened=' + $rvr.opened + ' lock=' + $rvr.lock + ' dismount=' + $rvr.dismount + ' err=' + $rvr.err)
  }
  try {
    $wr = MarkReleaseWorker ([int]($dvSeq))
    $R.ro.release_diag = @{ key_exists = $wr.key_exists; values = $wr.diag }
    HB ('RO worker-release marked=' + $wr.marked + ' seen=' + $wr.seen + ' wait_ms=' + $wr.wait_ms + ' err=' + $wr.err)
  } catch { HB ('RO worker-release error=' + $_.Exception.Message) }
  HB 'p5.7 detach 开始'
  $dt = DetachVhd $MED
  HB ('p5.7 detach 返回 rc=' + $dt.rc + ' how=' + $dt.how)
  # ★task-6：detach 补两个字段：超时（to，来自具体机制的 RunCap）与**独立真值** verified
  #   （摘完后子进程 Get-DiskImage 必须说 Attached=False）。宿主新增三条 detach 判据就用它们。
  HB 'p5.7 detach 真值查询开始'
  $dtVer = ((ImgAttachedSafe $MED) -eq $false)
  HB ('p5.7 detach verified=' + $dtVer)
  $R.ro.detach = @{ rc = $dt.rc; how = $dt.how; out = (Clip $dt.out 160); timed_out = [bool]$dt.to; verified = $dtVer }
  W ('RO detach verified=' + $dtVer + ' to=' + [bool]$dt.to)
  W ('RO detach rc=' + $dt.rc)
  try {
    HB 'p5.7 写 RwMount 开始'
    $svcKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\stfs'
    New-Item -Path ($svcKey + '\Parameters') -Force | Out-Null
    Set-ItemProperty -Path ($svcKey + '\Parameters') -Name 'RwMount' -Value 1 -Type DWord
    # ★2026-11-08（实验开关）：把分区类型应答改写补丁也打开（默认关；驱动侧按 VBR 确认是 StFS 才改写）。
    if ($script:PARTTYPE_HONOR_ENABLED) { Set-ItemProperty -Path ($svcKey + '\Parameters') -Name 'PartTypeHonor' -Value 1 -Type DWord }
    # ★B6-110：二分实验开关（本轮置 1：挂载成功即停）。正式跑时删掉这一行即可。
    Set-ItemProperty -Path ($svcKey + '\Parameters') -Name 'BisectStopAfterMount' -Value 0 -Type DWord
    $rv = (Get-ItemProperty -Path ($svcKey + '\Parameters') -Name 'RwMount').RwMount
    $R.ro.rwmount_written = ($rv -eq 1)
  } catch { $R.ro.rwmount_written = $false; W ('写 RwMount 失败：' + $_.Exception.Message) }
  W ('RO RwMount written=' + $R.ro.rwmount_written)
  # 5.8 落 RO 观测（重启后由 RW 实例嵌入最终报告）+ 阶段标记
  ($R | ConvertTo-Json -Depth 12) | Out-File -FilePath $ROJSON -Encoding utf8
  # ★B6-98-run85：**ROJSON 必须上传**。它是 RO 阶段全部观测（含 mounted/diag/探针/detach）的唯一载体，
  #   而 RW 阶段要把它嵌入最终报告。此前只写在 guest 的 C:\stfs\ 里，而 VM 是 snapshot=on ⇒
  #   一旦重启（无论正常还是卡住后被强杀）这份文件就没了。用 Post 把它送一份到宿主留底。
    try { $roTxt = [string]((Get-Content $ROJSON -Raw)) ; Post 'rojson' $roTxt ; W ('ROJSON 已上传 len=' + $roTxt.Length) } catch { W ('ROJSON 上传失败：' + $_.Exception.Message) }
  'rw' | Out-File -FilePath "$DIR\rwphase.txt" -Encoding ascii
  # ★B6-102（免重启切模式）：**同一次启动内**从 RO 切到 RW。
  #   机制：驱动改成"每次挂载重读 RwMount"（windows-driver/stfs_win.c 的 StfsWinRefreshRwOptin），
  #   于是 opt-in 的生效点是**卷挂载**而不是"驱动装载" ⇒ 改注册表 + 重新挂一次即可，不必重启。
  #   为什么必须换路：run83/84/86/88 现场一致 —— `shutdown /r` 之后 guest 再也不上线
  #   （HMP system_reset 也救不回），两阶段流程永远停在 p5.8。判据一个字都没改：
  #   RO 段仍是未 opt-in 的窗口（RwMounted≠1 ∧ 三个探针全 0x80070013 ∧ 介质零变化），
  #   RW 段仍是 opt-in 生效后的窗口（RwMounted=1 ∧ JrnBound=1 ∧ C3-C8 全生命周期）。
  '1' | Out-File -FilePath "$DIR\sameboot.txt" -Encoding ascii
  W 'RO 阶段完成 ⇒ 同一次启动内切 RW（不重启；驱动在挂载期重读 RwMount）'
  Uplog
  # ★2026-11-07：RO 没挂上就**不带病切 RW**。
  #   现场 run-06：RO mounted=False，介质在 p5.7 处于 locked（四档全 rc=124），
  #   仍然硬切 RW ⇒ 客机随后整机挂死（截图纯黑 2367 B），20 分钟白跑且不留证据。
  #   改为：RO 未挂载 ⇒ 如实上报并退出（判红），等下一轮修好驱动再来。
  if (-not $mounted) {
    W 'RO 未挂载 ⇒ 不切 RW（避免带 locked 介质把客机拖死），本轮如实判红'
    HB 'p5.8 abort ro-not-mounted'
    PostReport 'RO 阶段未挂载：按纪律不切换 RW（避免带 locked 介质拖死客机），本轮如实失败' | Out-Null
    Uplog
    Release-AgentLock
    exit 0
  }
  HB 'p5.8 ro done single-boot switch'
  # ★B6-102（第2版）：**不派生任何子进程** —— 同一个进程直接继续跑 RW 段。
  #   把"特权刷新重启"这道门也关上（万一令牌不足，宁可如实跑红，也绝不再进 shutdown）。
  ('same-boot switch ' + (Get-Date).ToString('s')) | Out-File -FilePath "$DIR\priv.reboot" -Encoding utf8
  $phase = 'rw'
  W 'RO 阶段完成 ⇒ 同进程继续跑 RW 阶段（不重启、不派生）'
  Uplog
  HB 'p5.8b switch in-process'
  continue
}
else {
  # ================= 阶段 RW：opt-in 生效 ⇒ 生命周期 C3-C8 + 见证文件 + 交回介质 =================
  W '=== 阶段 RW ==='
  HB 'p6 phase=rw'
  # ★B6-102：本次 RW 是"同一次启动内的切换"还是"重启后的新启动"——它决定 6.2 的 sc start
  #   语义（1056 = 沿用 RO 已装载的实例）与 6.1 的预热是否必要。两条路都如实上报给宿主。
  $sameBoot = (Test-Path "$DIR\sameboot.txt")
  $R.rw.same_boot = $sameBoot
  W ('RW same_boot=' + $sameBoot)
  HB ('p6.0b same_boot=' + $sameBoot)
  $MED = "$DIR\medium.vhd"
  # 6.0 把 RO 观测读入最终报告（RO 实例写、本实例嵌）
  #   ★B6-102：**逐步落痕**。run89 的两个实例都在 p6.0b 之后**静默消失**（无异常、无报告、
  #   锁被判陈旧后由下一实例接管，下一实例又在同一处消失）⇒ 这 4 步必须有各自的落痕，
  #   否则永远分不清是读 ROJSON、是服务查询，还是后面的启动/挂起。
  W 'p6.0c ROJSON 读取开始'
  if ((-not ($R.ro -and $R.ro.diag)) -and (Test-Path $ROJSON)) {
    try {
      $rojson = Get-Content $ROJSON -Raw | ConvertFrom-Json
      if ($rojson.ro) { $R.ro = $rojson.ro }
      if ($rojson.caps) {
        # ★B6-102：ConvertFrom-Json 给的是 PSCustomObject，**不能**用 $obj['k']=v 赋值
        #   （PS 5.1 实测：RuntimeException "Unable to index into an object of type PSObject"）。
        #   RW 段后面全是 $R.caps["rw_vds_*"] = ... 的写法 ⇒ 这里先归一成 Hashtable。
        $h = @{}
        foreach ($p in $rojson.caps.PSObject.Properties) { $h[$p.Name] = $p.Value }
        $R.caps = $h
      }
    } catch { W '读 ro_result.json 失败' }
  }
  W ('p6.0c ROJSON 读取完成 ro_keys=' + @($R.ro.Keys).Count + ' caps=' + @($R.caps.Keys).Count)
  # ★task-6：RW 是**另一次启动**，vds 同样可能停在 Stopped ⇒ 预热/attach 会整体退化。
  #   与 RO 阶段同款保守拉起，并把状态记进 caps（宿主据此判「vds 退化」）。
  if ($null -eq $R.caps) { $R.caps = @{} }
  $vdsBefore = '(unknown)'; $vdsStartRc = $null; $vdsStartErr = ''
  W 'vds 查询开始'
  $vdsBefore = SvcState 'vds'
  W ('vds 查询完成 before=' + $vdsBefore)
  # ★B6-82-run59：**Start-Service 是无超时的 cmdlet** —— run58 显示 worker 停在 `p5 phase=ro` 之后、
  #   vds 心跳之前，即卡在 Start-Service（vds 启动慢/等依赖时会无限等）。改用 sc.exe + RunCap，45 s 硬上界。
  W 'vds 拉起开始'
  $vdsStart = StartDetached 'sc.exe' @('start', 'vds')
  W ('vds 拉起已发出 launch_rc=' + $vdsStart.rc + ' pid=' + $vdsStart.pid)
  $vdsStartRc = $vdsStart.rc
  $vdsStartErr = [string]$vdsStart.err
  W ('vds 拉起归一 rc=' + $vdsStartRc + ' err_len=' + ([string]$vdsStartErr).Length)
  Start-Sleep -Seconds 2
  W 'vds 复查开始'
  $vdsAfter = SvcState 'vds'
  W ('vds 复查完成 after=' + $vdsAfter)
  $R.caps["rw_vds_before"] = $vdsBefore
  W 'caps 写1 ok'
  $R.caps["rw_vds_start_rc"] = $vdsStartRc
  W 'caps 写2 ok'
  $R.caps["rw_vds_start_err"] = $vdsStartErr
  W 'caps 写3 ok'
  $R.caps["rw_vds_after"] = $vdsAfter
  W 'caps 写4 ok'
  W ('p6.0 rw vds before=' + $vdsBefore + ' start_rc=' + $vdsStartRc + ' after=' + $vdsAfter)
  HB ('p6.0 rw vds before=' + $vdsBefore + ' start_rc=' + $vdsStartRc + ' after=' + $vdsAfter)
  # 6.1 确认 opt-in 已生效（注册表回读；使用有界 reg.exe，避免 worker 下 Get-ItemProperty 无界等待）
  $rv = -1
  # Registry provider/cmdlet calls can block while the FSD is servicing mount
  # requests. Read the value through the native RegistryKey API instead: this
  # keeps the evidence query in-process and avoids a child reg.exe pipe that can
  # strand the guest worker after the RW vds probe.
  W 'RW RwMount registry read begin'
  try {
    $rk = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
      [Microsoft.Win32.RegistryHive]::LocalMachine,
      [Microsoft.Win32.RegistryView]::Registry64)
    try {
      $sub = $rk.OpenSubKey('SYSTEM\CurrentControlSet\Services\stfs\Parameters', $false)
      try {
        if ($null -ne $sub) {
          $val = $sub.GetValue('RwMount', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
          if ($null -ne $val) { $rv = [int]$val }
        }
      } finally { if ($null -ne $sub) { $sub.Dispose() } }
    } finally { if ($null -ne $rk) { $rk.Dispose() } }
  } catch { W ('RW RwMount registry read error=' + $_.Exception.Message) }
  $R.rw.rwmount_reg = $rv
  W ('RW RwMount registry read end value=' + $rv)
  # ★B6-41-run18：同上 —— RW 阶段预热必须在 sc start 之前完成（驱动一旦装载，摘盘就会卡）。
  $R.rw.warmup = @()
  # ★B6-102：同启动切换时**不需要预热** —— 预热是为了绕开"驱动装载晚于介质附加 ⇒ 首次 attach
  #   不广播 IRP_MN_MOUNT_VOLUME"的固有行为；本次驱动早在 RO 段就装载并成功挂过一次，广播可用。
  #   跳过是流程优化，不是判据放松：挂载成功与否仍由 6.3 的 verified + diag(Mounted=1) 决定。
  if ($sameBoot) { W '同启动切换 ⇒ 跳过预热（驱动已装载）'; HB 'p6.1 rw warmup skipped sameboot' }
  for ($w = 0; -not $sameBoot -and $w -lt 3; $w++) {
    try {
      $wsig = NewSig
      $wSha = PatchInPlace $MED 440 $wsig
      $wat = AttachVhd $MED
      $R.rw.warmup += @{ k = $w; sig = ([BitConverter]::ToString($wsig)); sha = $wSha; rc = $wat.rc; how = $wat.how }
      W ('RW 预热 attach k=' + $w + ' rc=' + $wat.rc + ' how=' + $wat.how)
      HB ('p6.1 rw warmup attach k=' + $w + ' rc=' + $wat.rc + ' how=' + $wat.how)
      $wdd = DetachVhd $MED
      $null = WaitFree $MED 60
      W ('RW 预热 detach k=' + $w + ' rc=' + $wdd.rc + ' how=' + $wdd.how)
      HB ('p6.1 rw warmup detach k=' + $w + ' rc=' + $wdd.rc + ' how=' + $wdd.how)
    } catch { W ('RW 预热周期异常 k=' + $w + '：' + $_.Exception.Message) }
  }
  # 6.2 启动服务（服务键已在 RO 阶段建好）
  # ★B6-102：同启动切换时驱动**早已装载** ⇒ `sc start` 必然回 1056（服务已在运行）。
  #   这既不是失败也不是"跳过"：原始码如实进 start_raw_rc / already_running，
  #   而 start_rc 记"此刻服务是否真在跑"，并附 sc query 的 STATE 作独立真值 ——
  #   宿主据此可以区分"沿用了 RO 的实例"与"真的重新装载成功"。
  $sc1 = Native 'sc.exe' @('start', 'stfs') 60000
  $scRaw = $sc1.rc
  $already = ($scRaw -eq 1056)
  $R.rw.load = @{ start_raw_rc = $scRaw; already_running = $already; query = (Clip $sc1.out 160) }
  if ($already) { $R.rw.load.start_rc = 0 } else { $R.rw.load.start_rc = $scRaw }
  $scq = Native 'sc.exe' @('query', 'stfs') 30000
  $stTxt = ([string](($scq.out | Out-String))).Trim()
  $R.rw.load.state = (Clip $stTxt 200)
  $R.rw.load.state_running = [bool]($stTxt -match 'RUNNING')
  W ('RW sc start raw=' + $scRaw + ' start_rc=' + $R.rw.load.start_rc + ' already=' + $already + ' state_running=' + $R.rw.load.state_running)
  HB ('p6.2 rw sc raw=' + $scRaw + ' already=' + $already + ' state_running=' + $R.rw.load.state_running)
  # ★B6-37-run15：RW 阶段同样"装载失败即本轮失败"（run14：sc start rc=1058 时驱动没起来，
  #   之后 attach 成功但无人接收挂载广播，diag 恒 {}）。
  if (-not $R.rw.load.state_running) {
    $R.rw.load.failed = $true
    $R.rw.load.fail_reason = ('sc start raw=' + $scRaw + ' state=' + (Clip $stTxt 80))
    W ('RW 装载失败 ⇒ 本轮终止：' + $R.rw.load.fail_reason)
    HB ('p6.2 rw load failed ' + $R.rw.load.fail_reason)
    PostReport ('RW 阶段装载失败：' + $R.rw.load.fail_reason) | Out-Null
    Uplog
    Release-AgentLock
    exit 0
  }
  # 6.3 换全新磁盘签名 ⇒ 挂介质 ⇒ 等挂载
  #   ★B6-37：同 RO 阶段 —— 挂载管理器按磁盘签名去重，签名不换 ⇒ 不广播 IRP_MN_MOUNT_VOLUME ⇒ 挂不上。
  #     签名位（440..443）宿主比对前归零（norm_sha），故不影响任何判据。
  # ★B6-37-run15：RW 是**重启后的新启动**，介质同样是该次启动的第一次 attach ⇒ 同样需要预热。
  #   （与 RO 阶段 5.4 同源问题：首次 attach 不触发对已装载 FSD 的挂载广播。）
  $sigRw = NewSig
  $sigRwSha = PatchInPlace $MED 440 $sigRw
  $R.rw.medium_sha_before = $sigRwSha
  W ('RW 打磁盘签名 sig=' + ([BitConverter]::ToString($sigRw)) + ' sha=' + $sigRwSha)
  HB ('p6.3 rw sig sha=' + $sigRwSha)
  $mounted = $false; $g = $null; $proof = $null
  $at = $null
  $R.rw.attempts = @()
  $R.rw.dev_baselines = @()
  $R.rw.proof = @()
  # RW mount holds registry/VPB paths that can block a full registry enumeration.
  # Observe the mount in a bounded window, detach, then read the same-run snapshot;
  # reattach once for the actual RW operation phase.
  $rwDeferredDetached = $false
  for ($k = 0; $k -lt 3 -and -not $mounted; $k++) {
    if ($k -gt 0) {
      $dd = DetachVhd $MED; $null = WaitFree $MED 30
      W ('RW 重试前摘除 rc=' + $dd.rc + ' how=' + $dd.how)
      $sigRw = NewSig
      $sigRwSha = PatchInPlace $MED 440 $sigRw
      $R.rw.medium_sha_before = $sigRwSha
      W ('RW 重试打签名 sig=' + ([BitConverter]::ToString($sigRw)) + ' sha=' + $sigRwSha)
    }
    # ★agent-1：本轮 attach **之前**取基线（只用于比较；缺失如实标注，不伪称真实 0）。
    $baseSnap = Diag $KD
    $baseDev = Get-DiagInt $baseSnap 'DevSeq'
    $baseDevErr = $script:lastDiagErr
    # In the same-boot RO→RW path the live diagnostic registry key can be
    # invalidated when the RO volume detaches. Reuse the authoritative RO
    # snapshot from this exact run when it carries DevSeq; treating that
    # observed sequence as a missing baseline would make every RW proof
    # fail closed before the real mount is even attempted.
    if ($null -eq $baseDev -and $null -ne $R.ro -and $null -ne $R.ro.diag) {
      $roBaseDev = Get-DiagInt $R.ro.diag 'DevSeq'
      if ($null -ne $roBaseDev) {
        $baseSnap = $R.ro.diag
        $baseDev = $roBaseDev
        $baseDevErr = 'live-diag-missing; using same-run RO snapshot'
      }
    }
    $baseMissing = ($null -eq $baseDev)
    $R.rw.dev_baselines += @{ k = $k; dev = $baseDev; missing = $baseMissing; err = $baseDevErr }
    $at = AttachVhd $MED
    $R.rw.attempts += @{ k = $k; sig = ([BitConverter]::ToString($sigRw)); rc = $at.rc; how = $at.how; to = [bool]$at.to }
    W ('RW attach k=' + $k + ' rc=' + $at.rc + ' how=' + $at.how + ' baseDev=' + $baseDev + ' baseMissing=' + $baseMissing)
    HB ('p6.3 rw attach k=' + $k + ' rc=' + $at.rc + ' how=' + $at.how)
    # ★B6-37-run15：等待窗口对齐 RO p8 的 90×5s。
    # Limit diagnostic work; missing uploaded lines alone do not prove a stall.
    W ('p6.3 rw wait enter k=' + $k)
    for ($i = 0; $i -lt 90; $i++) {
      # RW 挂载期间整表注册表枚举可能等待内核挂载路径；不要在该窗口发第二个
      # Registry IRP。先保持卷挂载一个有界窗口，再真实摘除并读取同一次挂载快照。
      if (-not $rwDeferredDetached) {
        Start-Sleep -Seconds 10
        $ddObs = DetachVhd $MED
        HBN ('p6.3 rw deferred detach rc=' + $ddObs.rc + ' how=' + $ddObs.how + ' to=' + $ddObs.to)
        $g = Diag $KD
        $diagErr = $script:lastDiagErr
        $proof = Test-RwMountProof $g $baseDev $baseMissing
        $rwDeferredDetached = $true
        $mounted = [bool]$proof.proven
        $R.rw.proof += @{ k = $k; base = $baseDev; base_missing = $baseMissing;
                          proven = [bool]$proof.proven; why = $proof.why; dev = $proof.dev;
                          mounted = $proof.mounted; rwmounted = $proof.rwmounted;
                          missing = @($proof.missing); observation = 'detach-then-read' }
        if ($mounted) { break }
        continue
      }
      # ★agent-1：**读全表**（不带 -Name ⇒ 任一键缺失不会让整份样本消失）；缺键显式记进 missing。
      $g = Diag $KD
      $diagErr = $script:lastDiagErr
      $proof = Test-RwMountProof $g $baseDev $baseMissing
      # 诊断顺序取证：是否先看到「旧序号」再看到「新序号」（驱动每次 mount 起始重置双标志并重写 DevSeq）。
      if ($null -ne $proof.dev) {
        if (-not $script:rwSawOldSeq) { $script:rwSawOldSeq = ($proof.dev -le $proof.base) }
      }
      if ($proof.proven) { $mounted = $true; break }
      if ($i % 5 -eq 0) {
        HBN ('p6.3 rw wait mount k=' + $k + ' i=' + $i + ' why=' + $proof.why +
             ' dev=' + $proof.dev + ' base=' + $proof.base + ' missing=[' + (@($proof.missing) -join ',') + ']' +
             ' diagerr=' + $diagErr)
      }
      Start-Sleep -Seconds 5
    }
    $R.rw.proof += @{ k = $k; base = $baseDev; base_missing = $baseMissing;
                      proven = [bool]$proof.proven; why = $proof.why; dev = $proof.dev;
                      mounted = $proof.mounted; rwmounted = $proof.rwmounted;
                      missing = @($proof.missing) }
  }
  if ($mounted -and $rwDeferredDetached) {
    # Reattach only after the authoritative same-run snapshot is safely read.
    $at = AttachVhd $MED
    W ('RW operation attach rc=' + $at.rc + ' how=' + $at.how + ' to=' + $at.to)
    HB ('p6.3 rw operation attach rc=' + $at.rc + ' how=' + $at.how)
    if ($at.rc -ne 0 -or $at.to) { $mounted = $false }
  }
  # ★task-6：同 RO —— verified 必须带出，否则宿主的 verified 判据永远红（不是“真红”而是“永不可达”）。
  $R.rw.attach = @{ rc = $at.rc; how = $at.how; timed_out = [bool]$at.to; out = (Clip $at.out 240); verified = ($at.verified -eq $true) }
  $R.rw.mounted = $mounted
  # ★agent-1：diag_after 原样落盘（可能是空表/缺键），**不再合成 Mounted=0/RwMounted=0**；
  #   缺键清单、证明结论、基线与读取错误一并记，宿主既有判据的读取路径与字段形状不变。
  $R.rw.diag_after = $g
  # ★2026-11-07（纯观测，不改判据）：把**挂载时刻**的快照单独留一份。
  #   现场：run-13 的 HB 显示 `p6.3 rw mounted=True RwMounted=1`，而宿主判 C2 时读到的
  #   `rw.diag_after.RwMounted=0` ⇒ 需要能直接对比"挂载时刻"与"最终"两份读数，
  #   否则分不清是挂载真没成、还是最终读取点的问题。
  $R.rw.diag_at_mount = $g
  # Capture provider installation/PDO evidence after the real StFS PDO has mounted.
  # The pre-mount StFSDiag key may be invalidated by driver initialization, so
  # this post-mount snapshot is authoritative for the host-side provider judge.
  $R.provider.provider_after = @{}
  try {
    # Use the same-run snapshot captured after the first RW mount was detached;
    # querying this key while the volume is live can block behind the mount path.
    foreach ($nAfter in @('ProvAdd','ProvIfRc','ProvRealIfRc','ProvEnableRun','ProvEnableStop','ProvEnableRc','ProvNameQ','ProvIdQ','ProvMarkFail')) {
      if ($null -ne $g -and $null -ne $g.$nAfter) { $R.provider.provider_after[$nAfter] = [int]$g.$nAfter }
    }
    W ('ProvDiag after-mount add=' + $R.provider.provider_after.ProvAdd + ' if=' + $R.provider.provider_after.ProvIfRc + ' enable=' + $R.provider.provider_after.ProvEnableRc + ' nameq=' + $R.provider.provider_after.ProvNameQ + ' idq=' + $R.provider.provider_after.ProvIdQ)
  } catch { W ('ProvDiag after-mount read error=' + $_.Exception.Message) }
  foreach ($nAfter in @('cert_import_root_rc','cert_import_publisher_rc','add_driver_rc','add_driver_out','add_device_rc','devcon_rc','enum_rc','enum_text')) {
    if ($R.provider.PSObject.Properties.Name -contains $nAfter) { $R.provider.provider_after[$nAfter] = $R.provider.$nAfter }
  }
  $R.rw.diag_missing = @(if ($null -ne $proof) { $proof.missing } else { @() })
  $R.rw.diag_err = $script:lastDiagErr
  $R.rw.dev_now = if ($null -ne $proof) { $proof.dev } else { $null }
  $R.rw.diag_order = @{ saw_old_seq = [bool]$script:rwSawOldSeq }
  W ('RW mounted=' + $mounted + ' diag=' + (($g | ConvertTo-Json -Compress) | Out-String).Trim())
  W ('RW diag missing=[' + (@($R.rw.diag_missing) -join ',') + '] err=' + $R.rw.diag_err + ' dev=' + $R.rw.dev_now)
  $R.rw.optin_seen = Get-DiagInt $g 'RwOptinSeen'
  $R.rw.optin_rc = Get-DiagInt $g 'RwOptinRc'
  W ('RW opt-in seen=' + $R.rw.optin_seen + ' rc=' + $R.rw.optin_rc + ' (0xC0000034=值不存在)')
  HB ('p6.3 rw mounted=' + $mounted + ' why=' + ($proof.why) + ' dev=' + $R.rw.dev_now + ' RwMounted=' + (Get-DiagInt $g 'RwMounted'))
  # ★B6-110【二分实验，默认关闭】：run99/100 两次都是 **RW 挂载成功的下一瞬间整机停摆**
  #   （连心跳都没了 ⇒ 内核侧死锁，不是 worker 卡住）。为了把"挂载本身"与"挂载后的第一次操作"
  #   分开，这里留一个开关：置 1 就在挂载成功后**立刻交报告退出**，不再碰任何设备。
  #   默认 0 ⇒ 行为与正式判据路径逐字相同。
  # Read this optional bisect switch before any RW mount; querying the registry after
  # a mounted StFS volume can block behind the kernel mount path and hide the real
  # post-mount boundary. The normal run remains enabled (0).
  $bisectStop = 0
  # ★B6-112：二分档 2 —— 挂载后只做 EnsureDv 与 Diag（不碰设备），然后交报告退出。
  #   用来判断"整机停摆"是发生在 P/Invoke 壳准备/注册表读，还是发生在第一条设备 IRP。
  if ($bisectStop -eq 2) {
    W 'p6.4a EnsureDv 开始（二分2）'
    $dvB = EnsureDv
    W ('RW EnsureDv=' + $dvB)
    $dbgB = Diag $KD
    W ('RW Diag keys=' + @($dbgB.Keys).Count + ' DevSeq=' + $dbgB.DevSeq)
    $R.rw.bisect_stop = 2
    HB 'p6.3c bisect2 before-any-device-irp'
    PostReport ('二分2：EnsureDv+Diag 之后停止（尚未发任何设备 IRP）') | Out-Null
    Uplog
    Release-AgentLock
    exit 0
  }
  if ($bisectStop -eq 1) {
    W '二分：RW 挂载成功 ⇒ 立即交报告退出（不再碰设备）'
    HB 'p6.3b bisect stop after mount'
    $R.rw.bisect_stop = $true
    PostReport ('二分实验：RW 挂载后停止（判断整机挂死是挂载本身还是挂载后的第一次操作）') | Out-Null
    Uplog
    Release-AgentLock
    exit 0
  }
  # 6.4 设备索引 + 生命周期前 diag 快照（先走一次设备名枚举 = 一次卷根打开，触发第 8 步）
  # ★B6-104：**优先用驱动自己报的 DevSeq**（挂载时落盘的事实），不再靠 16 次设备探测去猜。
  #   run92 现场：RW 挂载全绿之后，DevList 的探测把整机拖死（此后零请求）。
  #   枚举只在拿不到 DevSeq 时兜底（另一次启动/无 diag 的极端情况）。
  $devIdx = -1
  try { if ($null -ne $g -and $null -ne $g.DevSeq) { $devIdx = [int]$g.DevSeq } } catch { }
  if ($devIdx -lt 0) {
    $devs = DevList
    if ($devs.Count -gt 0) { $devIdx = $devs[0] }
  }
  $root = '\\?\GLOBALROOT\Device\StfsVolume' + $devIdx
  # ★B6-105（run95 现场，lockdiag 直接给出答案）：驱动现场 DevSeq=3，而本实例用的是 2 ——
  #   重挂会让设备号变大（每挂一次 +1），旧号对应的设备对象已被 IoDeleteDevice 摘掉，
  #   于是 CreateFileW 得到 **0xC000003A（OBJECT_PATH_NOT_FOUND）**，介质上一个字节都没写
  #   （IoWrites=0）。这里改成"拿最新 DevSeq 起、向下最多试 4 个号，第一个能枚举成功的才用"——
  #   不猜、不猜中也能看出（根可用=False 会如实进报告）。
  # ★B6-108（run98 现场）：这里原本再调一次 `Diag $KD`（整份注册表读），而日志连下一行 W 都没打出来
  #   ⇒ 该调用是可疑死点。改用**挂载时已经拿到的 $g**（同一次挂载的 diag，DevSeq 就在里面），
  #   关键路径上不再多做一次无上界的注册表读。
  $R.rw.dev_seq_now = if ($null -ne $g -and $null -ne $g.DevSeq) { [int]$g.DevSeq } else { -1 }
  $cands = @()
  if ($R.rw.dev_seq_now -ge 0) { for ($q = 0; $q -lt 4; $q++) { $cands += ($R.rw.dev_seq_now - $q) } }
  if ($devIdx -ge 0) { $cands += $devIdx }
  # DevSeq is a monotonically increasing kernel device-object sequence, not a
  # small array index.  Keep the bounded retry list but do not discard valid
  # values observed from the driver's authoritative diagnostic snapshot.
  $cands = @($cands | Where-Object { $_ -ge 0 -and $_ -le 4095 } | Select-Object -Unique)
  $rootOk = $true      # ★B6-108：语义改为"按 DevSeq 直接用"，真正的验证在 C3（create_tries）
  $rootTries = @()
  # ★B6-107（run97 现场：四个候选的失败码全是 -2 = 调用抛异常）：`[StfsW]` 这个 P/Invoke 壳
  #   是 EnsureDv 里 Add-Type 出来的；RO 段的 DevList 会顺带装，但**不能假定**本实例装过
  #   （重入/换实例/Add-Type 失败都会让 `[StfsW]::Ls` 直接抛）。这里先显式装一次并留痕。
  W ('p6.4a EnsureDv 开始 devseq_now=' + $R.rw.dev_seq_now)
  $dvOk = EnsureDv
  W ('RW EnsureDv=' + $dvOk)
  # ★B6-111（run101 二分给出结论）：**RW 挂载后不碰设备 ⇒ 整机正常；碰一下 ⇒ 整机停摆**。
  #   所以把"用 Ls 预探根可用"整段删掉 —— 不在挂载后第一时间发目录 IRP。
  #   设备号直接按挂载时 diag 的 DevSeq 用，真正的判据交给 C3 的建文件探测（create_tries）。
  W ('p6.4b 选号完成 devIdx=' + $devIdx + ' cands=' + ($cands -join ','))
  # Give the RW partition a real MountMgr DOS path for FileRenameInformation.
  # Device-only GLOBALROOT paths have no DOS namespace context, so a NULL
  # RootDirectory target is rejected by the I/O manager as cross-volume (17).
  # Keep this mapping bounded and record every attempt; p7 removes it before
  # reusing S: for the acceptance/UI evidence.
  $rwDos = @{}
  $dosRoot = ''
  try {
    $viRw = Get-AcceptVolume $MED
    if ($viRw.ok) {
      $mpRw = Set-AcceptMountPoint $viRw 'S'
      $rwDos = $mpRw
      if ($mpRw.by_letter_ok -and $mpRw.mp_in_accesspaths) { $dosRoot = [string]$mpRw.mp }
      W ('RW DOS mount mp=' + $mpRw.mp + ' set_rc=' + $mpRw.set_rc + ' inAP=' + $mpRw.mp_in_accesspaths + ' open=' + $mpRw.by_letter_ok)
      HB ('p6.4c rw dos-mount mp=' + $mpRw.mp + ' rc=' + $mpRw.set_rc + ' open=' + $mpRw.by_letter_ok)
    } else {
      $rwDos = @{ ok = $false; err = ('volume-not-resolved: ' + $viRw.err) }
      W ('RW DOS mount skipped: ' + $viRw.err)
      HB ('p6.4c rw dos-mount skipped err=' + $viRw.err)
    }
  } catch {
    $rwDos = @{ ok = $false; err = $_.Exception.Message }
    W ('RW DOS mount error=' + $_.Exception.Message)
    HB ('p6.4c rw dos-mount error')
  }
  $R.rw.dos_mount = $rwDos
  # ★task-31（DISCRIMINATE 第 1 步 + 三组语义键 + 采集时序）：与"看到卷"同一时刻采集，
  #   否则 MountPtSeen=0 可能是"采集过早"的假红。未知一律 unknown（判红），不许写成"没有"。
  try {
    $kvOff = [long]0; $kvSize = [long]0
    $aps = @()
    if (@($viRw.parts).Count -ge 1) {
      $p0 = @($viRw.parts)[0]
      try { $kvOff = [long]$p0.Offset } catch { }
      try { $kvSize = [long]$p0.Size } catch { }
      foreach ($pp in @($viRw.parts)) { foreach ($ap in @($pp.AccessPaths)) { $aps += [string]$ap } }
    }
    $kv = Invoke-KernelVolumeProbe $kvOff $kvSize ([int]$viRw.disk_number)
    # 三组语义键：AccessPaths == [""]（一个空串）与 []（空数组）**语义不同**，今天一直被混着说。
    $kv.access_paths = @($aps)
    $kv.access_paths_count = [int]@($aps).Count
    $kv.access_paths_0_len = if (@($aps).Count -ge 1) { ([string](@($aps)[0])).Length } else { -1 }
    $kv.partition_offset = $kvOff; $kv.partition_size = $kvSize
    for ($kk = 0; $kk -lt 3; $kk++) {
      if ($kv.state -ne 'unknown') { break }
      Start-Sleep -Milliseconds 700          # 等一拍：挂载/发布是异步的
      $kv = Invoke-KernelVolumeProbe $kvOff $kvSize ([int]$viRw.disk_number)
      $kv.access_paths = @($aps)
      $kv.access_paths_count = [int]@($aps).Count
      $kv.access_paths_0_len = if (@($aps).Count -ge 1) { ([string](@($aps)[0])).Length } else { -1 }
      $kv.partition_offset = $kvOff; $kv.partition_size = $kvSize
      $kv.retry = $kk + 1
    }
    $kv.sampled_at = (Get-Date).ToString('HH:mm:ss.fff')
    $kv.dev_seq = if ($null -ne $g -and $null -ne $g.DevSeq) { [int]$g.DevSeq } else { -1 }
    # mountmgr 侧视图（与 extent 判别并列的第二把尺）
    $kv.mountmgr_volume_count = [int]$kv.ok_n
    $kv.mountmgr_has_ours = [bool]$kv.matched
    try {
      $gv = @(Get-Volume -ErrorAction SilentlyContinue)
      $kv.volume_count = [int]$gv.Count
      $letters = @($gv | Where-Object { $_.DriveLetter } | ForEach-Object { [string]$_.DriveLetter })
      $kv.volume_device_ids = @($gv | ForEach-Object { [string]$_.DeviceID })
      $kv.volume_letters = $letters
    } catch { $kv.volume_err = $_.Exception.Message }
    $R.rw.kernel_volume = $kv
    W ('kernel_volume state=' + $kv.state + ' matched=' + $kv.matched + ' ok=' + $kv.ok_n + ' open_fail=' + $kv.open_fail + ' ioctl_fail=' + $kv.ioctl_fail + ' retry=' + $kv.retry + ' ap_count=' + $kv.access_paths_count + ' ap0_len=' + $kv.access_paths_0_len + ' at=' + $kv.sampled_at)
    HB ('p6.4d kernel_volume state=' + $kv.state + ' matched=' + $kv.matched)
  } catch { W ('kernel_volume probe error=' + $_.Exception.Message) }
  W ('RW 设备索引=' + $devIdx + ' root=' + $root + ' 可用=' + $rootOk + ' devseq_now=' + $R.rw.dev_seq_now + ' cands=' + ($cands -join ',') + ' 失败码=' + (($rootTries | ConvertTo-Json -Compress) -replace '\s',''))
  $R.rw.dev_idx = $devIdx
  # The before snapshot was captured after the observation mount was detached.
  $R.rw.diag_before = $g
  # A mount can finish its PASSIVE worker just after the bounded proof loop.
  # Refresh the authoritative snapshot before constructing the user-mode device
  # path; otherwise a stale pre-mount DevSeq selects a deleted StfsVolumeN.
  try {
    $freshDev = if ($null -ne $R.rw.diag_before -and $null -ne $R.rw.diag_before.DevSeq) { [int]$R.rw.diag_before.DevSeq } else { -1 }
    if ($freshDev -ge 0) {
      $R.rw.dev_seq_now = $freshDev
      $devIdx = $freshDev
      $root = '\\?\GLOBALROOT\Device\StfsVolume' + $devIdx
      $cands = @()
      for ($q = 0; $q -lt 4; $q++) { if (($freshDev - $q) -ge 0) { $cands += ($freshDev - $q) } }
      $cands = @($cands | Where-Object { $_ -ge 0 -and $_ -le 4095 } | Select-Object -Unique)
    }
  } catch { W ('RW fresh DevSeq read error=' + $_.Exception.Message) }
  # Keep diag_after as the post-mount truth used by the host judge.
  # ★2026-11-07 交接修（问题5，同上）：不再把 diag_after 占位成 diag_before。
  # 载荷生成式（宿主 pat_a/pat_w 各自独立同式；访客绝不自证）
  $A = New-Object byte[] 6144
  for ($i = 0; $i -lt 6144; $i++) { $A[$i] = [byte]((($i * 31) + 7) -band 0xFF) }
  $Wp = New-Object byte[] 8192
  for ($i = 0; $i -lt 8192; $i++) { $Wp[$i] = [byte]((($i * 17) + 3) -band 0xFF) }
  $shaC = [Security.Cryptography.SHA256]::Create()
  $ops = @{}
  # C3 创建 + 两笔写 + flush
  $h = [IntPtr]::Zero
  # ★B6-108：**用"能不能建出文件"当设备号的判据**（真实探测，不再靠 Ls 猜）。
  #   每试一个候选都记下 (i, rc)，最后一个成功的才是本轮的根；全失败则如实进报告。
  # 2026-11-09: re-capture the kernel baseline **after** the RW mount and before any
  # file operation. The earlier snapshot was taken before the RW mount, i.e. before
  # the driver publishes Um*Ok=0 at mount time -> host saw before=None and had to
  # judge red even though the counters were fine.
  # 2026-11-09: the driver's counters land asynchronously; a single read right after mount
  # can miss Wr/Si while Cre (published long ago) is already there. Poll briefly until the
  # three counters we need are present, then take the baseline. Judgement stays strict:
  # if they never appear, before remains None and the check still fails.
  for ($ba = 0; $ba -lt 12; $ba++) {
    try { $R.rw.diag_before = Diag $KD } catch { }

    # 2026-11-09: the re-capture loop BELOW is what advances DevSeq (mount worker finishes late).
    # devIdx/root/cands were derived from the earlier snapshot, so a stale DevSeq selected a
    # deleted StfsVolumeN and every create failed with rc=3/31 (~20 checks cascaded red).
    # Keep the index in sync with whichever snapshot is now authoritative.
    try {
      $bdNow = $R.rw.diag_before
      if ($bdNow -and $bdNow.ContainsKey('DevSeq')) {
        $dvNow = [int]$bdNow.DevSeq
        if ($dvNow -ge 0 -and $dvNow -ne $devIdx) {
          $devIdx = $dvNow
          $root = '\\?\GLOBALROOT\Device\StfsVolume' + $devIdx
          $cands = @()
          for ($q2 = 0; $q2 -lt 4; $q2++) { if (($dvNow - $q2) -ge 0) { $cands += ($dvNow - $q2) } }
          $cands = @($cands | Where-Object { $_ -ge 0 -and $_ -le 4095 } | Select-Object -Unique)
          HB ('p6.5a dev index resynced devIdx=' + $devIdx)
        }
      }
    } catch { }
    $bd = $R.rw.diag_before
    if ($bd -and $bd.ContainsKey('UmWrOk') -and $bd.ContainsKey('UmSiOk') -and $bd.ContainsKey('UmCreOk')) { break }
    Start-Sleep -Milliseconds 400
  }
  HB ('p6.5a diag_before re-captured keys=' + @($R.rw.diag_before.Keys).Count + ' tries=' + $ba)
  # 2026-11-09: heartbeat lines get truncated, so post the full key list to its own endpoint.
  try {
    $klist = (@($R.rw.diag_before.Keys) | Sort-Object) -join ','
    & curl.exe -s -m 10 -X POST --data-binary $klist ($H + '/guest-diagkeys') | Out-Null
  } catch { }
  $createTries = @()
  $rcCre = -1
  foreach ($c in $cands) {
    $rp3 = '\\?\GLOBALROOT\Device\StfsVolume' + $c
    $h3 = [IntPtr]::Zero
    $rc3 = -1
    try { $rc3 = [StfsW]::Fmt(($rp3 + '\wa_tmp'), 'c', [ref]$h3) } catch { $rc3 = -3 }
    $createTries += @{ i = $c; rc = $rc3 }
    W ('C3 试建 idx=' + $c + ' rc=' + $rc3)
    if ($rc3 -eq 0) { $root = $rp3; $devIdx = $c; $h = $h3; $rcCre = 0; break }
    $rcCre = $rc3
  }
  $R.rw.create_tries = $createTries
  $R.rw.dev_idx_final = $devIdx
  # ★B6-108：`root_ok` 的口径改为"**真的建出了文件**"（而不是"按 DevSeq 选了个号"）。
  #   判据要求的是可寻址 + 可建，这条对齐得比原来更严。
  $rootOk = ($rcCre -eq 0)
  $R.rw.root_ok = $rootOk
  $ops.create = @{ ok = ($rcCre -eq 0); last = $rcCre }
  if ($rcCre -eq 0) {
    $w1 = New-Object byte[] 1992
    [Array]::Copy($A, 0, $w1, 0, 1992)
    $put1 = [uint32]0
    $ok1 = [StfsW]::Wr($h, $w1, [ref]$put1)
    $w2 = New-Object byte[] 4152
    [Array]::Copy($A, 1992, $w2, 0, 4152)
    $put2 = [uint32]0
    $ok2 = [StfsW]::Wr($h, $w2, [ref]$put2)
    $ops.writes = @(
      @{ ok = $ok1; put = [int]$put1; last = [StfsW]::Last },
      @{ ok = $ok2; put = [int]$put2; last = [StfsW]::Last })
    $ops.write_ops = 2
    $ops.flush = @{ ok = [StfsW]::Fl($h); last = [StfsW]::Last }
    [StfsW]::CloseHandle($h) | Out-Null
  } else {
    $ops.writes = @(); $ops.write_ops = 0; $ops.flush = @{ ok = $false; last = -1 }
    W ('C3 建文件失败 last=' + $rcCre)
  }
  # C4 读回（独立只读句柄）
  $buf = [StfsW]::Read(($root + '\wa_tmp'), 'r')
  if ($null -ne $buf) {
    $ops.readback = @{ ok = $true; len = $buf.Length; sha256 = ([BitConverter]::ToString($shaC.ComputeHash($buf)) -replace '-', '').ToLower() }
  } else { $ops.readback = @{ ok = $false; len = -1; sha256 = ''; err = ('last=' + [StfsW]::Last) } }
  # C5 改名 wa_tmp → wb_tmp（NT 语义：目标名**只发裸叶名**，绝不拼盘符/父路径）
  #   ★旧实现 parent + '\' + name 在卷根下拼出 "S:\\wb_tmp"（GetDirectoryName("S:\wa_tmp") = "S:\"，
  #     自带尾分隔符），FSD 按相对名解析到含 ':' 的名字 ⇒ 123。现在三次尝试都是**真实合法**形态：
  #     ① RootDirectory=NULL + 裸叶名（驱动用本 FCB 的父目录）  ② RootDirectory=父目录句柄（结构体
  #     按指针宽度正确落位）  ③ 单 '\' 开头 = 卷根绝对。attempts 逐条记 leaf/via/rc。
  $waPath = ($root + '\wa_tmp')
  $rn = -1
  $renameAttempts = @()
  $rnTries = @()
  # A fully-qualified DOS target gives the I/O manager same-volume context;
  # without a DOS path, RootDirectory=NULL targets the caller's C: context and
  # returns ERROR_NOT_SAME_DEVICE before StFS receives IRP_MJ_SET_INFORMATION.
  if ($dosRoot -eq 'S:\') {
    $rnTries += @{ via = 'dos-full'; leaf = ($dosRoot + 'wb_tmp'); run = { [StfsW]::Ren(($dosRoot + 'wa_tmp'), ($dosRoot + 'wb_tmp')) } }
  }
  $rnTries += @(
    @{ via = 'NT-device-full';  leaf = 'wb_tmp';  run = { [StfsW]::RenNtDevice($waPath, 'wb_tmp') } },
    @{ via = 'RootDir=NULL';    leaf = 'wb_tmp';  run = { [StfsW]::Ren($waPath, 'wb_tmp') } },
    @{ via = 'RootDir=parent';  leaf = 'wb_tmp';  run = { [StfsW]::RenWithParent($waPath, 'wb_tmp') } },
    @{ via = 'volume-root-abs'; leaf = '\wb_tmp'; run = { [StfsW]::Ren($waPath, '\wb_tmp') } })
  foreach ($t in $rnTries) {
    $rr = -2
    try { $rr = [int](& $t.run) } catch { $rr = -3 }
    $renameAttempts += @{ target = [string]$t.leaf; leaf = [string]$t.leaf; via = [string]$t.via; rc = $rr }
    $rn = $rr
    if ($rr -eq 0) { break }
  }
  $ops.rename = @{ ok = ($rn -eq 0); last = $rn; attempts = $renameAttempts }
  # rename 成功 ⇒ C6/C7/C8 用 wb_tmp；失败 ⇒ 用**实际存在**的 wa_tmp（不串联不存在的名字）。
  $renLeaf = if ($rn -eq 0) { 'wb_tmp' } else { 'wa_tmp' }
  $ops.rename_leaf = $renLeaf
  W ('rename ok=' + ($rn -eq 0) + ' last=' + $rn + ' leaf=' + $renLeaf + ' attempts=' + (($renameAttempts | ConvertTo-Json -Compress) -replace '\s',''))
  $h2 = [StfsW]::CreateFileW(($root + '\wa_tmp'), $GENERIC_READ_U32, 7, [IntPtr]::Zero, 3, 0x80, [IntPtr]::Zero)
  if ($h2 -eq [IntPtr](-1)) { $ops.old_open_last = [Runtime.InteropServices.Marshal]::GetLastWin32Error() } else { $ops.old_open_last = 0; [StfsW]::CloseHandle($h2) | Out-Null }
  $nb = [StfsW]::Read(($root + '\wb_tmp'), 'r')
  if ($null -ne $nb) { $ops.new_open = @{ ok = $true; sha256 = ([BitConverter]::ToString($shaC.ComputeHash($nb)) -replace '-', '').ToLower() } } else { $ops.new_open = @{ ok = $false; sha256 = '' } }
  # 目录枚举（供 C5/C8 判旧名消失/新名出现）
  $ls = [StfsW]::Ls($root)
  $ops.ls_after = (($ls | Out-String).Trim())
  # C6 属性：设置 WT=2021-03-04T05:06:07Z + READONLY；读回；清 READONLY；再读回
  #   ★目标名 = rename 成功时的 wb_tmp，或 rename 失败时**实际存在**的 wa_tmp
  #     （旧实现写死 wb_tmp ⇒ C5 一红就把 C6/C7/C8 全带成 last=2，红得不可归因；C5 判据不放宽）。
  $tgt = ($root + '\' + $renLeaf)
  $dt0 = [DateTime]::new(2021, 3, 4, 5, 6, 7, [DateTimeKind]::Utc)
  $ft = $dt0.ToFileTimeUtc()
  $setrc = [StfsW]::SetBasic($tgt, $ft, 1)
  $stat = [StfsW]::StatFull($tgt)
  $gotWt = -1; $gotAttr = 0
  $parts = @()
  if ($stat -ne $null) { $parts = $stat.Split('|') }
  if ($parts.Count -ge 3) { $gotAttr = [int]$parts[1]; $gotWt = [long]$parts[2] }
  $ops.attrs = @{ set_ok = ($setrc -eq 0); set_last = $setrc; got_wt_ft = $gotWt; got_attr = $gotAttr; has_readonly = (($gotAttr -band 1) -eq 1) }
  $clr = [StfsW]::SetBasic($tgt, $ft, 0)
  $stat2 = [StfsW]::StatFull($tgt)
  $parts2 = @()
  if ($stat2 -ne $null) { $parts2 = $stat2.Split('|') }
  $attr2 = 0
  if ($parts2.Count -ge 3) { $attr2 = [int]$parts2[1] }
  $ops.attrs.clear_ok = ($clr -eq 0)
  $ops.attrs.readonly_after_clear = (($attr2 -band 1) -eq 1)
  $ops.si_ops = 4
  # C7 截断：FileEndOfFileInfo → 4096；读回 4096 B sha == 期望前 4096
  $trn = [StfsW]::SetEnd($tgt, 4096)
  $tb = [StfsW]::Read($tgt, 'r')
  if ($null -ne $tb) { $ops.trunc = @{ ok = ($trn -eq 0); last = $trn; len = $tb.Length; sha256 = ([BitConverter]::ToString($shaC.ComputeHash($tb)) -replace '-', '').ToLower() } } else { $ops.trunc = @{ ok = ($trn -eq 0); last = $trn; len = -1; sha256 = '' } }
  # C8 删除：FileDispositionInfo TRUE + 关闭
  $dl = [StfsW]::Del($tgt)
  $ops.delete = @{ ok = ($dl -eq 0); last = $dl }
  $h3 = [StfsW]::CreateFileW($tgt, $GENERIC_READ_U32, 7, [IntPtr]::Zero, 3, 0x80, [IntPtr]::Zero)
  if ($h3 -eq [IntPtr](-1)) { $ops.reopen_after_delete_last = [Runtime.InteropServices.Marshal]::GetLastWin32Error() } else { $ops.reopen_after_delete_last = 0; [StfsW]::CloseHandle($h3) | Out-Null }
  $lsDel = [StfsW]::Ls($root)
  $ops.ls_after_del = (($lsDel | Out-String).Trim())
  # 见证文件 wp_witness（8192 B，不删）
  $hw = [IntPtr]::Zero
  $rcw = [StfsW]::Fmt(($root + '\wp_witness'), 'c', [ref]$hw)
  if ($rcw -eq 0) {
    $putw = [uint32]0
    $okw = [StfsW]::Wr($hw, $Wp, [ref]$putw)
    [StfsW]::Fl($hw) | Out-Null
    [StfsW]::CloseHandle($hw) | Out-Null
    $wb = [StfsW]::Read(($root + '\wp_witness'), 'r')
    if ($null -ne $wb) { $ops.witness = @{ ok = $okw; len = $wb.Length; sha256 = ([BitConverter]::ToString($shaC.ComputeHash($wb)) -replace '-', '').ToLower() } } else { $ops.witness = @{ ok = $okw; len = -1; sha256 = '' } }
  } else { $ops.witness = @{ ok = $false; len = -1; sha256 = '' } }
  $R.rw.ops = $ops
  # 6.5 生命周期后 diag（Um 增量由宿主比对 diag_before/diag_after）
  # Defer the after snapshot until the final detach; registry reads while live can block.
  # ★2026-11-07 交接修（问题5）：这里原来把 diag_after 占位成 diag_before。
  #   Diag 在任何失败时都返回空表，而 PostReport 照发现状 —— 占位值会让宿主把
  #   '挂载前的旧值'当成'生命周期后的真值'（Mounted=1 这类判据可被占位值假绿）。
  #   改为不赋占位：真正的最终读数在 p6.7 之后由 `$R.rw.diag_after = Diag $KD` 落一次，
  #   中间未读到时 diag_after 保持缺省 ⇒ 宿主 fail-closed 判红，不会拿到假绿。
  W ('RW ops: create=' + $ops.create.ok + ' readback_len=' + $ops.readback.len + ' rename=' + $ops.rename.ok + ' delete=' + $ops.delete.ok + ' witness=' + $ops.witness.ok)
  # ★2026-11-07（run-15 现场定案，第二次修正读取点）：**权威生命周期读数必须取在这里** ——
  #   C3–C8 全部做完、**accept/格式化之前**。原因：A4 的格式化验收必然卸载本卷，
  #   实测 pre-detach 时已经是 `Mounted=0 RwMounted=0 StepOk=4`（而 p6.3 是 RwMounted=1），
  #   判据因此永远读不到真值。
  $R.rw.diag_after = Diag $KD
  W ('RW diag_after(post-ops,pre-accept) Mounted=' + (Get-DiagInt $R.rw.diag_after 'Mounted') + ' RwMounted=' + (Get-DiagInt $R.rw.diag_after 'RwMounted') + ' StepOk=' + (Get-DiagInt $R.rw.diag_after 'StepOk') + ' JrnBound=' + (Get-DiagInt $R.rw.diag_after 'JrnBound') + ' err=' + $script:lastDiagErr)
  HB ('p6.5 rw ops done witness_len=' + $ops.witness.len)
  # 越界写负对照（两种形状都跑；superfloppy 下是"分区外写穿"判据的等价形式）：
  #   在卷末尾之外发一次写，必须**如实失败**且字节数为 0（更强的判据：不仅没变，还必须被拒）。
  try {
    $oob = @{ attempted = $false; rc = -1; err = ''; bytes = 0; off = -1; vol_bytes = -1 }
    $volBytes = 0
    try {
      $viOob = Get-AcceptVolume $MED
      if ($viOob.ok) {
        $pv = $null
        foreach ($pp in @($viOob.parts)) { $pv = $pp; break }
        if ($null -ne $pv) { try { $volBytes = [int64]$pv.Size } catch { } }
      }
    } catch { }
    $oob.vol_bytes = $volBytes
    if ($volBytes -gt 0) {
      $hOob = [IntPtr]::Zero
      # 用真实卷设备（\\.\S:）而不是自拼的 \Device 名：拼错只会得到 PATH_NOT_FOUND=3，
      # 那等于"没做负对照"，报告里 attempted 会一直是 false。
      # 2026-11-07 交接修（问题2 另一半）：原实现是 $devPath = $root，而 $root 是
      # '\\?\GLOBALROOT\Device\StfsVolumeN' 这种自拼设备名 —— 与上面注释相反。
      # 负对照必须打在**真实卷设备**上，否则失败码是路径不存在(3)，等于没做负对照。
      # 取 p6.4c 的真实 MountMgr DOS 挂载点（S:\），退一步读 rw.dos_mount.mp。
      $devPath = ''
      try {
        $dvMp = [string]$dosRoot
        if ($dvMp -match '^[A-Za-z]:') { $devPath = ('\\.\' + $dvMp.Substring(0, 2)) }
      } catch { }
      if (-not $devPath) {
        try { $dvMp2 = [string]$R.rw.dos_mount.mp; if ($dvMp2 -match '^[A-Za-z]:') { $devPath = ('\\.\' + $dvMp2.Substring(0, 2)) } } catch { }
      }
      if (-not $devPath) {
        $oob.err = 'volume-device-path-unknown'
      } else {
        $hOob = [StfsW]::CreateFileW($devPath, $RW_ACCESS_U32, 7, [IntPtr]::Zero, 3, 0x80, [IntPtr]::Zero)
        # ★#107（错误码被吞成 0）：这里调的是**裸 P/Invoke CreateFileW**，它不会维护
        #   [StfsW]::Last（那是 Open() 包装的职责）⇒ 失败时 Last 还是上一次留下的 0，
        #   报告里只剩 "oob-open-failed: 0"，分不清"卷没挂 / 被拒 / 没权限"。
        #   紧跟着立刻取一次真值，并把设备路径的存在性一起留证（两者缺一都不可归因）。
        $oobOpenErr = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        $oob.path_exists = [bool](Test-Path -LiteralPath $devPath)
        $oob.dev_path = $devPath
        if ($hOob -ne [IntPtr](-1)) {
          try {
            $oob.attempted = $true
            $oob.off = $volBytes
            $buf = New-Object byte[] 4096
            $putOob = [uint32]0
            $pr = [StfsW]::WrAt($hOob, $buf, [int64]$volBytes, [ref]$putOob)
            $oob.bytes = [int]$putOob
            if ($pr) { $oob.rc = 0 } else { $oob.rc = [StfsW]::Last; $oob.err = ('win32=' + [StfsW]::Last) }
          } finally { [StfsW]::CloseHandle($hOob) | Out-Null }
        } else {
          $oob.open_err = [int]$oobOpenErr
          $oob.err = ('oob-open-failed: win32=' + [int]$oobOpenErr + ' dev=' + $devPath + ' exists=' + [string]$oob.path_exists)
        }
      }
    } else { $oob.err = 'volume-size-unknown' }
    $R.rw.oob = $oob
    W ('oob write off=' + $oob.off + ' rc=' + $oob.rc + ' bytes=' + $oob.bytes + ' err=' + $oob.err)
    HB ('oob write rc=' + $oob.rc + ' bytes=' + $oob.bytes)
  } catch { $R.rw.oob = @{ attempted = $false; err = $_.Exception.Message } }
  # 根因3：改名 ABI 布局自检必须在 NTFS 上运行；C:\stfs 是被测卷，不能把宿主 ABI 对照混入 FS 语义路径。
  $abiDir = Join-Path $env:TEMP ('stfs-ren-abi-' + [guid]::NewGuid().ToString('N'))
  try {
    New-Item -ItemType Directory -Path $abiDir -Force -ErrorAction Stop | Out-Null
    $R.abi = @{ rename = [StfsW]::RenAbiProbe($abiDir) }
  } catch { $R.abi = @{ rename = ('probe-error: ' + $_.Exception.Message) } }
  finally { try { if (Test-Path -LiteralPath $abiDir) { Remove-Item -LiteralPath $abiDir -Recurse -Force -ErrorAction SilentlyContinue } } catch { } }
  W ('abi rename=' + [string]$R.abi.rename)
  HB ('abi rename=' + [string]$R.abi.rename)
  # Release the temporary RW S: mapping before p7 reuses that letter for
  # the acceptance/UI path.  Removal is real MountMgr cleanup, not DefineDosDevice.
  try {
    $viCleanup = Get-AcceptVolume $MED
    if ($viCleanup.ok) {
      $pnCleanup = 0
      foreach ($pc in @($viCleanup.parts)) { $pnCleanup = [int]$pc.PartitionNumber; break }
      $rmDos = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',("Remove-PartitionAccessPath -DiskNumber " + [int]$viCleanup.disk_number + " -PartitionNumber " + $pnCleanup + " -AccessPath ('S:' + [char]92) -ErrorAction Stop; 'ok'")) 60000
      $R.rw.dos_unmount = @{ rc = $rmDos.rc; timed_out = [bool]$rmDos.to; out = (Clip $rmDos.out 200) }
      HB ('p6.5b rw dos-unmount rc=' + $rmDos.rc + ' to=' + $rmDos.to)
    }
  } catch { $R.rw.dos_unmount = @{ rc = -1; err = $_.Exception.Message } }
  # ---- p7 验收（A1/A2/A3）：真实 MountMgr 卷入口 + Shell 复制 + 属性/容量 ----
  #   所有失败只记录、由宿主判据裁决（缺字段=红）；绝不在此放宽任何既有判据。
  $A = @{ vol = @{}; copy = @{}; props = @{}; err = '' }
  try {
    $vi = Get-AcceptVolume $MED
    $A.vol = @{ ok = $vi.ok; disk_number = $vi.disk_number; partition_count = $vi.partition_count;
                guid = $vi.guid; guids = @($vi.guids); device_path = $vi.device_path; err = $vi.err;
                getdisk = $vi.getdisk; getpart = $vi.getpart; getvol = $vi.getvol }
    W ('p7.1 vol disk=' + $vi.disk_number + ' parts=' + $vi.partition_count + ' guid=' + $vi.guid + ' err=' + $vi.err)
    HB ('p7.1 vol disk=' + $vi.disk_number + ' guid=' + $vi.guid + ' ok=' + $vi.ok)
    if ($vi.ok) {
      $mp = Set-AcceptMountPoint $vi 'S'
      foreach ($k in @('mp', 'set_rc', 'set_err', 'accesspaths', 'mp_in_accesspaths',
                       'by_letter_ok', 'dir_ok', 'entries', 'err', 'attempts', 'mounted_via',
                       'guid', 'getdisk', 'getpart', 'getvol')) { $A.vol[$k] = $mp[$k] }
      W ('p7.2 mp=' + $mp.mp + ' set_rc=' + $mp.set_rc + ' inAP=' + $mp.mp_in_accesspaths +
         ' letter_ok=' + $mp.by_letter_ok + ' dir_ok=' + $mp.dir_ok + ' entries=' + (@($mp.entries).Count))
      HB ('p7.2 mp set_rc=' + $mp.set_rc + ' inAP=' + $mp.mp_in_accesspaths + ' dir=' + $mp.dir_ok)
      # A2：源文件写死**整秒 UTC**时间戳，命中则要求 dst ticks 与 src **完全相等**（不用任意容差）。
      $srcP = "$DIR\acc_src.bin"
      $dstP = 'S:\acc_dst.bin'
      $fixedTicks = (New-Object DateTime(2026, 1, 2, 3, 4, 5, [DateTimeKind]::Utc)).Ticks
      try {
        [IO.File]::WriteAllBytes($srcP, (New-Object byte[] 8192))
        [IO.File]::SetLastWriteTimeUtc($srcP, (New-Object DateTime($fixedTicks, [DateTimeKind]::Utc)))
        $A.copy = Invoke-AcceptCopy $srcP $dstP
      } catch { $A.copy = @{ api = 'SHFileOperationW'; rc = -1; err = $_.Exception.Message } }
      $A.copy.src_fixed_ticks = $fixedTicks
      W ('p7.4 copy rc=' + $A.copy.rc + ' aborted=' + $A.copy.aborted + ' dst_exists=' + $A.copy.dst_exists +
         ' sha_eq=' + ($A.copy.sha_src -eq $A.copy.sha_dst) + ' ticks=' + $A.copy.src_ticks + '/' + $A.copy.dst_ticks)
      HB ('p7.4 copy rc=' + $A.copy.rc + ' aborted=' + $A.copy.aborted + ' sha_eq=' + ($A.copy.sha_src -eq $A.copy.sha_dst))
      # A3：容量（Explorer 属性页等价面）+ 属性/时间/大小
      $fa = [uint64]0; $tot = [uint64]0; $tf = [uint64]0
      $fr = 1
      try { $fr = [StfsAccept]::FreeSpace('S:\', [ref]$fa, [ref]$tot, [ref]$tf) } catch { }
      $A.props = @{ free_rc = $fr; free_avail = $fa; total = $tot; total_free = $tf;
                    copy_src_attrs = $A.copy.src_attrs; copy_dst_attrs = $A.copy.dst_attrs;
                    copy_src_ticks = $A.copy.src_ticks; copy_dst_ticks = $A.copy.dst_ticks;
                    copy_src_size = $A.copy.src_size; copy_dst_size = $A.copy.dst_size }
      W ('p7.5 free rc=' + $fr + ' avail=' + $fa + ' total=' + $tot)
      HB ('p7.5 free rc=' + $fr + ' total=' + $tot)
  # ---- p7.6 A2b：Shell.Application 名字空间枚举 + GetDetailsOf（Explorer 同一 COM 面）----
  if ($vi.ok) {
    $ns = @{ api = 'Shell.Application'; ok = $false; count = 0; names = @();
             target = 'acc_dst.bin'; size = ''; modified = ''; detail_size = -1; err = '' }
    try {
      $sh = New-Object -ComObject Shell.Application
      $folder = $sh.NameSpace('S:\')
      if ($null -ne $folder) {
        $items = @($folder.Items())
        $ns.count = $items.Count
        $ns.names = @($items | ForEach-Object { $_.Name })
        foreach ($it in $items) {
          if ($it.Name -eq 'acc_dst.bin') {
            $ns.size = [string]$folder.GetDetailsOf($it, 1)
            $ns.modified = [string]$folder.GetDetailsOf($it, 3)
            # Explorer localizes the Size column (for example `8.00 KB`).
            # Keep the raw display and parse the binary unit instead of stripping
            # digits (`8.00 KB` must be 8192, not the false 800).
            try {
              $m = [regex]::Match($ns.size, '^\s*([0-9]+(?:[.,][0-9]+)?)\s*(B|KB|MB|GB|TB)?', [Text.RegularExpressions.RegexOptions]::IgnoreCase)
              if ($m.Success) {
                $num = [double]::Parse($m.Groups[1].Value.Replace(',', '.'), [Globalization.CultureInfo]::InvariantCulture)
                $mul = switch ($m.Groups[2].Value.ToUpperInvariant()) {
                  'KB' { 1024 }
                  'MB' { 1048576 }
                  'GB' { 1073741824 }
                  'TB' { 1099511627776 }
                  default { 1 }
                }
                $ns.detail_size = [int64][Math]::Round($num * $mul)
              }
            } catch { }
          }
        }
        $ns.ok = $true
      }
    } catch { $ns.err = $_.Exception.Message }
    $A.shell_ns = $ns
    W ('p7.6 shellns ok=' + $ns.ok + ' count=' + $ns.count + ' size=' + $ns.size + ' modified=' + $ns.modified + ' err=' + $ns.err)
    HB ('p7.6 shellns ok=' + $ns.ok + ' count=' + $ns.count)
    if ($null -eq $A.shell_ns) { $A.shell_ns = $ns }
  }


      # 释放盘符（MountMgr；失败只记录）
      try {
        $pn2 = 0
        foreach ($p in @($vi.parts)) { $pn2 = [int]$p.PartitionNumber; break }
        # Storage cmdlet may block in the provider stack; isolate it behind RunCap.
        $rmCmd = "Remove-PartitionAccessPath -DiskNumber $($vi.disk_number) -PartitionNumber $pn2 -AccessPath ('S:' + [char]92) -ErrorAction Stop; 'ok'"
        $rm = RunCap $ps @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$rmCmd) 60000
        $A.vol.released = (-not [bool]$rm.to -and [int]$rm.rc -eq 0)
        if (-not $A.vol.released) { $A.vol.release_err = 'bounded rc=' + $rm.rc + ' to=' + $rm.to + ' out=' + (Clip $rm.out 240) }
      } catch { $A.vol.released = $false; $A.vol.release_err = $_.Exception.Message }
    }
  } catch { $A.err = $_.Exception.Message }
  $R.rw.accept = $A
  # ★A4 独立执行：卷入口(vi)失败时也必须跑格式化验收（各自归因，不整组跳过）
  # ★2026-11-07（文档口径 + run-15/16 现场）：**格式化之前先让卷自愿卸下**。
  #   到这里为止 A1/A2/A3/UI 都做完了（它们需要卷在挂载态），而格式化必然要卸载本卷；
  #   先 LOCK+DISMOUNT（FSCTL_LOCK_VOLUME 成功即证明卷上没有别的打开），
  #   格式化与随后的摘盘才有确定的起点，不再 depend on VHDMP 盲等。
  foreach ($vp in (MediumVolumePaths $MED)) {
    $rv = ReleaseVolume $vp
    HB ('accept pre-format release ' + $vp + ' opened=' + $rv.opened + ' lock=' + $rv.lock + ' dismount=' + $rv.dismount + ' err=' + $rv.err)
  }
  try { $A.fmt = Invoke-AcceptFormat $A } catch { $A.fmt = @{ err = $_.Exception.Message } }
  # ★CONFORMANCE §5：系统自带工具验收（A1/A2/A3/A5/A8），原文入报告
  try { $A.sysacc = Invoke-SysAcc $A.fmt } catch { $A.sysacc = @{ err = $_.Exception.Message } }
  # 根因4：UI 段独立执行，不依赖 A 组/卷入口是否成功
  try { $A.ui = Invoke-AcceptUi $A } catch { $A.ui = @{ ok = $false; error = ('ui-stage: ' + $_.Exception.Message) } }
  $R.rw.accept = $A
  $R.rw.accept = $A
  # ★2026-11-07（run-14 现场定案）：**权威生命周期读数必须在摘盘之前取**。
  #   原来读在 detach 之后（注释写"read only after the live volume is detached"），
  #   但摘盘会让驱动把 Mounted/RwMounted/StepOk 清零 ⇒ 判据永远读到
  #   `Mounted=0 RwMounted=0 StepOk=4`，而同一轮日志里 p6.3 明明是 `RwMounted=1`。
  #   当年挪到摘盘之后是为了避开"活卷读注册表可能阻塞"；现在 Diag 已是进程内直读，
  #   而且在活卷上被调用过几十次（p5.4 等待循环、p6.x）从未阻塞 ⇒ 该顾虑已不成立。
  # ★2026-11-07：这里改为**观测**（accept/格式化已经把卷卸掉了，读数不再代表生命周期真值）。
  $R.rw.diag_pre_detach = Diag $KD
  W ('RW diag_pre_detach keys=' + @($R.rw.diag_after.Keys).Count + ' Mounted=' + (Get-DiagInt $R.rw.diag_after 'Mounted') + ' RwMounted=' + (Get-DiagInt $R.rw.diag_after 'RwMounted') + ' StepOk=' + (Get-DiagInt $R.rw.diag_after 'StepOk') + ' err=' + $script:lastDiagErr)
  # 6.6 摘除 → 打 tgz → 交回介质（宿主重新挂载核对 H1/H2/H3）
  $dt = DetachVhd $MED
  # ★task-6：同 RO —— RW 最后这次摘盘直接决定 152 MB 介质能不能交回（H1/H2），必须有真值。
  $dtVer = ((ImgAttachedSafe $MED) -eq $false)
  $R.rw.detach = @{ rc = $dt.rc; how = $dt.how; out = (Clip $dt.out 160); timed_out = [bool]$dt.to; verified = $dtVer }
  # ★2026-11-07：摘盘后再读一份，**仅作观测**（这时 Mounted/RwMounted 已被驱动清零）。
  #   权威判据用的是上面摘盘前那份 diag_after；这份只用来核对"摘盘确实把卷卸掉了"。
  $R.rw.diag_post_detach = Diag $KD
  W ('RW diag_post_detach keys=' + @($R.rw.diag_post_detach.Keys).Count + ' Mounted=' + (Get-DiagInt $R.rw.diag_post_detach 'Mounted') + ' err=' + $script:lastDiagErr)
  W ('RW detach verified=' + $dtVer + ' to=' + [bool]$dt.to)
  W ('RW detach rc=' + $dt.rc + ' how=' + $dt.how)
  $tgz = "$DIR\medium.tgz"
  if (Test-Path $tgz) { Remove-Item $tgz -Force -ErrorAction SilentlyContinue }
  Native 'tar.exe' @('-czf', $tgz, '-C', $DIR, 'medium.vhd') 300000 | Out-Null
  $up_ok = $false
  if ((Test-Path $tgz) -and ((Get-Item $tgz).Length -gt 0)) {
    for ($i = 0; $i -lt 3 -and -not $up_ok; $i++) {
      & curl.exe -s -m 600 -X POST --data-binary "@$tgz" ($script:HOST_URL + '/report/rw-medium') | Out-Null
      if ($LASTEXITCODE -eq 0) { $up_ok = $true }
      else { Start-Sleep -Seconds 20 }
    }
    $R.rw.medium_upload = @{ ok = $up_ok; bytes = (Get-Item $tgz).Length; how = 'tgz' }
  } else {
    $R.rw.medium_upload = @{ ok = $false; bytes = 0; how = 'tgz' }
    W 'RW tgz 打不出来 ⇒ 尝试原样交回 VHD'
    for ($i = 0; $i -lt 3; $i++) {
      & curl.exe -s -m 600 -X POST --data-binary "@$MED" ($script:HOST_URL + '/report/rw-medium') | Out-Null
      if ($LASTEXITCODE -eq 0) { $R.rw.medium_upload = @{ ok = $true; bytes = (Get-Item $MED).Length; how = 'raw' }; break }
      Start-Sleep -Seconds 20
    }
  }
  W ('RW 介质交回 ok=' + $R.rw.medium_upload.ok)
  HB ('p6.6 rw upload ok=' + $R.rw.medium_upload.ok)
  # 6.7 最终报告（ro + rw 合成；宿主 judge_write 依据）
  # ★2026-11-08（吞吐修）：跑完把 p4 自己造出来的 provider devnode 剪掉。它跨轮存活 ⇒ 下一轮**开机**
  #   就把 stfs.sys 装进内核（驱动没有 unload 例程 ⇒ 文件被锁）⇒ 下一轮 p4 复制必然失败，
  #   白白烧掉一整轮（run-33/36/46/49/51 全是这样）。剪掉之后下一轮开机干净、一次就能装上。
  $R.agent.devnode_purge = @{ removed = @(); disabled = @(); left = @(); err = '' }
  try {
    # ★task-19②：原来这里把 provider devnode **删掉**（pnputil /remove-device /force），理由是
    #   "它跨轮存活会锁 stfs.sys"。这个理由现在不成立了 —— 每轮用 build-unique 文件名
    #   (stfs-<sha8>.sys) + 改写 ImagePath，旧映像锁不锁都不影响本轮；反倒是删掉之后
    #   A 路（标准 INF 安装产物）永远不能跨轮存活，「两条路都真实可用」就成了空话。
    #   改为**只禁用**（卸载映像、保留 devnode），计数口径与 pre-purge 同一条正则：
    #   同时认 ROOT\SYSTEM\####（按设备描述 StFS Volume 认），旧口径漏掉它们 ⇒ n 假阴性。
    $psx2 = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    $q2 = 'Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { ($_.InstanceId -like "ROOT\StfsVolume*") -or ($_.Service -eq "stfsvol") -or (($_.InstanceId -like "ROOT\SYSTEM\*") -and (($_.FriendlyName -match "(?i)StFS\s+Volume") -or ($_.Service -eq "stfsvol"))) } | ForEach-Object { $_.InstanceId }'
    $e2 = RunCap $psx2 @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$q2) 60000
    $sids2 = @()
    foreach ($ln in (([string]$e2.out) -split '[\r\n]+')) { $t = $ln.Trim(); if ($t -match '^ROOT\\') { $sids2 += $t } }
    try {
      $fd2 = RunCapShell "$DIR\devcon.exe" @('findall', '=System') 30000
      foreach ($ln2 in ([string]$fd2.out -split '[\r\n]+')) {
        if ($ln2 -match '(?i)^(ROOT\\[A-Z0-9_]+\\[0-9A-F]+)\s*:\s*.*StFS\s+Volume') { $sids2 += $Matches[1] }
      }
    } catch { }
    foreach ($sid in ($sids2 | Select-Object -Unique)) {
      $rr2 = RunCapShell 'pnputil.exe' @('/disable-device', $sid) 60000
      $R.agent.devnode_purge.disabled += ($sid + ':rc=' + $rr2.rc)
    }
    $e3 = RunCap $psx2 @('-NoProfile','-NonInteractive','-ExecutionPolicy','Bypass','-Command',$q2) 60000
    foreach ($ln in (([string]$e3.out) -split '[\r\n]+')) { $t = $ln.Trim(); if ($t -match '^ROOT\\') { $R.agent.devnode_purge.left += $t } }
    HB ('p6.7 devnode 只禁用(不删除) disabled=' + ($R.agent.devnode_purge.disabled -join ',') + ' left=' + ($R.agent.devnode_purge.left -join ','))
  } catch { $R.agent.devnode_purge.err = $_.Exception.Message; HB ('p6.7 devnode purge 异常：' + $_.Exception.Message) }
  # ★2026-11-08（大杠杆验证）：驱动现在有 DriverUnload 了。这里在收尾时**实测**一次：
  #   停掉 FSD 服务（sc stop stfs）后，drivers\stfs-fsd.sys 是否真的解锁（能读写打开）。
  #   解锁 ⇒ 同一开机内换映像可行（开发迭代从"整机重启 26 分钟"降到分钟级）；
  #   不解锁 ⇒ 如实记 locked，下一步再查（不外推）。
  $R.agent.unload_probe = @{ stop_rc = -1; stop_out = ''; unlocked = $false; err = '' }
  try {
    $sq = Native "sc.exe" @("query", "stfs") 30000
    $was_running = (($sq.out -join "`n") -match "RUNNING")
    if ($was_running) {
      $sp = Native "sc.exe" @("stop", "stfs") 60000
      $R.agent.unload_probe.stop_rc = [int]$sp.rc
      $R.agent.unload_probe.stop_out = (Clip ($sp.out -join " ") 200)
      Start-Sleep -Seconds 2
    }
    $probe = Join-Path $env:SystemRoot "System32\drivers\stfs-fsd.sys"
    try {
      $fsProbe = [IO.File]::Open($probe, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::Read)
      $fsProbe.Close()
      $R.agent.unload_probe.unlocked = $true
    } catch { $R.agent.unload_probe.err = $_.Exception.Message }
    HB ("p6.8 unload probe stop_rc=" + $R.agent.unload_probe.stop_rc + " unlocked=" + $R.agent.unload_probe.unlocked + " err=" + $R.agent.unload_probe.err)
  } catch { $R.agent.unload_probe.err = $_.Exception.Message; HB ("p6.8 unload probe 异常：" + $_.Exception.Message) }
  $R.agent.done = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
  $sent = PostReport ''
  Uplog
  W ('RW 报告已上报=' + $sent)
  if ($sent) {
    $jid | Out-File -FilePath "$DIR\last_wjob.txt" -Encoding ascii
    ('done ' + (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) | Out-File -FilePath "$DIR\rw-done.txt" -Encoding utf8
  }
  Release-AgentLock
  exit 0
}
}
