param(
  [switch]$Collect,
  [switch]$NoMount,
  [switch]$WrapBench,
  [string]$Round = 'wrX',
  [string]$Driver = '',
  [string]$Base = 'F:\Workspace\vm\win11\win11-baked.vhdx',
  [string]$BaseFormat = 'vhdx',
  [string]$MediumSrc = 'F:\Workspace\_t1tmp\gpt-med.img',
  [int]$Window = 420,
  [switch]$SkipRun,
  [switch]$NoMedium,
  [switch]$ProbeOnly
  ,[switch]$DoConvert      # ★2026-12-14：默认**不**把 overlay 转 guest.vhdx（3.4 GB 写盘，孤儿进程曾拖垮存储栈）
  ,[switch]$DoPull         # ★2026-12-14：默认**不**挂载读数据（日志走 HTTP 上传；hive 里也没有活值）
  ,[string]$Load = 'del3'  # ★2026-12-14(V39)：**删除验证默认用 del3**（零注册表读）。del1/del2 是危险负载，见闸门 1b
  ,[switch]$AllowDangerousLoad # ★2026-12-14(V39)：显式放行 del1/del2 这类「逐键 reg query」负载；不给就拒绝跑
  ,[switch]$AllowDriverMismatch # ★2026-12-14（闸门 2）：显式放行「-Driver ≠ deploy-src」；不给就拒绝（那一轮装进去的不是你以为的那件）
  ,[int]$FsdBuildMin = 899 # ★WP1(1.2)：FsdBuild 闸门阈值（驱动 build 号）。低于它 ⇒ 本轮键不可用于判据。**只在这里出现一次**
  ,[switch]$NbdCrossCheck  # ★WP1(1.1)：额外用 WSL qemu-nbd+ntfscat 对拍 image-sys。本机非交互跑不了（sudo 要密码）⇒ 默认关
)
# 2026-12-09 crash-line：**一轮 = 一个脚本 = 一次执行**（人类要求，2026-12-09 21:11）
#   ①装件（一次拷贝+校验）②起机→等→杀 ③qemu-img convert ④**一次**挂载读全部数据 ⑤写一个 report.txt
# ★2026-12-14（装置坑，血泪两条 —— 改本文件前先读）
#   ① **errors=0 不等于能跑**。往 if/else 后面再追加一个 else 会生成「双重 else」：
#      PowerShell 的 Parser **不报错**（第二个 else 被当成命令名解析，errors=0），
#      运行到那一行才炸 `The term 'else' is not recognized as ...`（2026-12-14 本文件亲历）。
#      ⇒ 改完必须两步：① Parser::ParseFile 看 errors=0；② **再真实执行一次**
#        `-SkipRun -ProbeOnly`（不碰 QEMU），看退出码与 report.txt 内容。只看 errors=0 就交付 = 赌。
#   ② **文本补丁工具会弄丢 UTF-8 BOM**（本机 2026-12-10 已踩过一次）。
#      本文件必须是 **UTF-8 with BOM**（PS 5.1 对无 BOM 的 UTF-8 按系统 ACP 解码 ⇒ 中文注释解析失败）。
#      ⇒ 每次用文本替换/追加改完，复核前 3 字节 = ef bb bf；丢了就补回来。
$ErrorActionPreference = 'Continue'
# ★2026-12-14 06:12（E3）：**不再无条件杀 qemu***。
#   原来这行在每轮开跑时把**所有** qemu-system-x86_64 / qemu-img 杀掉 —— 它会杀掉**并发跑的另一轮**。
#   证据：今天多轮以 `shutdown mode=already-exited` 结束，但它们的 serial0.log 是健康的 7564 B
#   （结尾 ASCII `KDTARGET: Refreshing KD connection`、kd240=0）⇒ 客机没挂，是这一行把别人的 qemu 杀了。
#   现在的策略：**只清理本轮自己起的进程**
#     · qemu-system：只认本轮 Start-Process 拿到的 $qp.Id（末尾 CLEANUP-OWN 里兜底）；
#     · qemu-img   ：只认开跑基线（$qemuBasePids）之外的 = 本轮派生的。
#   开跑时发现的外来 qemu 只记进 report.txt（foreign-qemu pid=... start=...），**不杀**。
$qemuSysExe = 'F:\Workspace\.tools\qemu\qemu-system-x86_64.exe'
$qemuImgExe = 'F:\Workspace\.tools\qemu\qemu-img.exe'
$qemuBasePids = @()          # 开跑前就在跑的 qemu*/qemu-img（外来），清理时跳过
$tRound0 = Get-Date          # 本轮起点（E6 用它判断“本轮产生”的落盘文件）
$out = "F:\Workspace\_t1tmp\$Round"
$rep = Join-Path $out 'report.txt'
New-Item -ItemType Directory -Force -Path $out | Out-Null
function W($m) { Add-Content -LiteralPath $rep -Value $m }

# ★2026-12-14（task-71）**文件指纹 FH**：只记大小是误判之源（今晚已经因为「只看大小/计数」误判过多次）。
#   统一形态：size=<字节> sha256=<前16位> head=<首16 B 十六进制> tail=<尾16 B 十六进制>；
#   文本类（.log/.txt/.cmd/.ps1/.csv/.json）再补 lines=<行数> last="<最后一行非空>"。
#   **凡是要拿来「判断/证明」的文件，一律用它，不许再裸写 .Length。**
function FH([string]$p) {
  if (-not (Test-Path -LiteralPath $p)) { return 'MISSING' }
  try {
    $len = (Get-Item -LiteralPath $p).Length
    $sha = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower().Substring(0, 16)
    $head = ''; $tail = ''
    if ($len -gt 0) {
      $fs = [IO.File]::OpenRead($p)
      try {
        $hb = New-Object byte[] ([Math]::Min(16, $len)); $null = $fs.Read($hb, 0, $hb.Length)
        $head = (($hb | ForEach-Object { $_.ToString('x2') }) -join '')
        if ($len -gt 16) {
          $null = $fs.Seek([int64]$len - 16, 'Begin')
          $tb = New-Object byte[] 16; $null = $fs.Read($tb, 0, 16)
          $tail = (($tb | ForEach-Object { $_.ToString('x2') }) -join '')
        } else { $tail = $head }
      } finally { $fs.Dispose() }
    }
    $s = 'size=' + $len + ' sha256=' + $sha + ' head=' + $head + ' tail=' + $tail
    if ($p -match '\.(log|txt|cmd|ps1|csv|json)$') {
      try {
        $ln = @(Get-Content -LiteralPath $p -ErrorAction Stop)
        $s += ' lines=' + $ln.Count
        $last = $ln | Where-Object { $_.Trim() -ne '' } | Select-Object -Last 1
        if ($last) {
          $t = $last.Trim()
          # 串口日志/二进制里有控制字符（ESC 序列等）⇒ 不把乱码当「最后一行」塞进 report
          if ($t -match '[\x00-\x08\x0b\x0c\x0e-\x1f]|\uFFFD') { $s += ' last=omitted(binary)' }
          else { $s += ' last="' + $t.Substring(0, [Math]::Min(80, $t.Length)) + '"' }
        }
      } catch { }
    }
    return $s
  } catch { return 'ERR ' + $_.Exception.Message }
}

$pyExe = 'D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe'
$hmpPy = 'F:\Workspace\_t1tmp\hmp.py'
$wrBaseSize = 'NOT-CHECKED'   # E6：基础镜像里 C:\stfs\wr_load.log 的大小（装件阶段填）
$wrLoadLine = $null           # E6：本轮 wr_load.log 的最终来源行（pull / HTTP 阶段填）
$serialHangWritten = $false   # E1：serial-hang 行是否已写（只写一次，且早于成败判定）
$script:serialHangVal = 'NA'  # ★闸门 3：串口判词（'1'=KD 环 / '0'=健康 / 'NA'=没读到）
$script:kd240Val = 'NA'       # ★闸门 3：KD 环包数（type=7,size=240）
# ★2026-12-14（E1）串口尾分类器：把「内核卡在 KD 环」的判据前移到每轮 report。
#   实现走同目录 serial-hang.py（纯 stdlib）：扫 leader="0000"(u32 0x30303030) + u16 type + u16 size，
#   统计 (type=7,size=240) 的个数，>0 ⇒ KD 环（挂死）；再看结尾 40 B 是否 ASCII（含 KDTARGET）。
#   健康轮典型值：7564 B、(7,274)x20+(3,51)x20、结尾 "KDTARGET: Refreshing KD connection"。
#   ★2026-12-14（V39）**判据必须看到尾部，不能只看 60 s 那一次**：
#   bis921d2 的串口在 08:12:21 还是 7564 B（看起来和健康轮一模一样），08:16:42 已经涨到 22470 B
#   —— 那是 KD 环在灌 STATE_CHANGE。只看 60 s 采样会把「正在挂死」判成健康 ⇒ 本函数看的是
#   **轮末的完整 serial0.log**，另外 60 s 那一刻的大小单独记成 serial-60s=（见起机段），两者要一起读。
#   本行**无条件**写，且写在「判定轮次成功/失败」之前 —— 挂死轮也必须留下它。
function Write-SerialHang {
  if ($script:serialHangWritten) { return }
  $script:serialHangWritten = $true
  $na = '  serial-hang=NA kd240=NA tail=NA size=NA'
  try {
    $sl = Join-Path $out 'serial0.log'
    $hp = Join-Path $PSScriptRoot 'serial-hang.py'
    if (-not (Test-Path -LiteralPath $hp)) { $hp = 'F:\Workspace\_t1tmp\serial-hang.py' }
    if (-not (Test-Path -LiteralPath $sl)) { W ($na + ' note=serial0.log-missing'); return }
    if (-not (Test-Path -LiteralPath $hp)) { W ($na + ' note=serial-hang.py-missing'); return }
    if (-not (Test-Path -LiteralPath $pyExe)) { W ($na + ' note=python-missing'); return }
    $line = (@(& $pyExe $hp $sl 2>&1) -join ' ').Trim()
    if ($line -notmatch '^serial-hang=') { W ($na + ' note=' + $line); return }
    W ('  ' + $line)
    # ★2026-12-14（闸门 3）：把判词留给轮末合成用（round-verdict 要三个条件一起看）
    if ($line -match 'serial-hang=(\d+)') { $script:serialHangVal = $Matches[1] }
    if ($line -match 'kd240=(\d+)') { $script:kd240Val = $Matches[1] }
    # ★2026-12-14（V39）60 s → 轮末的增长：60 s 那刻还「健康」而尾部暴涨 = 典型误判现场
    if ($line -match 'size=(\d+)') {
      $szEnd = [int]$Matches[1]
      if ($script:serSize60 -and $script:serSize60 -ne 'NA') {
        try { W ('  serial-growth=60s→end ' + [int]$script:serSize60 + '→' + $szEnd + ' B（+ ' + ($szEnd - [int]$script:serSize60) + ' B）') } catch { }
      }
    }
    if ($line -match 'serial-hang=1') {
      W '  serial-verdict=KD-LOOP-HANG（内核卡在 KD 环 ⇒ 挂死，不能当“客机主动关机”）'
    } elseif ($line -match 'kdtarget=0') {
      W '  serial-verdict=NO-KD-TARGET（串口没走到 KD 握手 ⇒ 客机死在 boot 早期，不是跑到负载后挂住）'
    } else {
      W '  serial-verdict=HEALTHY（KD 握手完整、无 STATE_CHANGE 环）'
    }
  } catch { W ($na + ' note=' + $_.Exception.Message) }
}
# ★2026-12-14（read-load）：负载选择/安装集中在 loads\loadlib.ps1 —— 装置与离线自检
#   （loads\selftest.ps1）共用同一份实现，避免「装的是这个、跑的是那个」。
#   默认负载 v17（保持既有判据不动）；-Load read1m 换成本次新增的 1 MiB 读回负载。
$loadLib = Join-Path $PSScriptRoot 'loads\loadlib.ps1'
if (-not (Test-Path -LiteralPath $loadLib)) { $loadLib = 'F:\Workspace\_t1tmp\loads\loadlib.ps1' }
if (Test-Path -LiteralPath $loadLib) { . $loadLib } else { $loadLib = $null }
if (-not $SkipRun -or $ProbeOnly) { if (Test-Path $rep) { Remove-Item $rep -Force } }
W ('==== round ' + $Round + ' start ' + (Get-Date -Format 'HH:mm:ss') + ' window=' + $Window)
# ★2026-12-14（E3）开跑快照：把**已经在跑**的 qemu*/qemu-img 记进 report（PID + 启动时间），**不杀**。
#   判据：本轮只负责清理自己起的进程；外来的属于别人的轮次 —— 杀掉它就是今天那几轮 already-exited 的根因。
#   注意：这段必须写在 report.txt 被清空（Remove-Item $rep）之后，否则开跑时记的行会被自己删掉。
foreach ($pn in @('qemu-system-x86_64','qemu-img')) {
  foreach ($p in @(Get-Process -Name $pn -ErrorAction SilentlyContinue)) {
    $st = $null
    try { $st = $p.StartTime.ToString('yyyy-MM-dd HH:mm:ss') } catch { }
    $qemuBasePids += $p.Id
    W ('  foreign-qemu pid=' + $p.Id + ' name=' + $pn + ' start=' + $(if ($st) { $st } else { 'unknown' }) + ' ⇒ 不杀（E3）')
  }
}
if ($qemuBasePids.Count -eq 0) { W '  foreign-qemu none（开跑时没有外来 qemu）' }
else {
  W ('  foreign-qemu count=' + $qemuBasePids.Count + ' pids=' + ($qemuBasePids -join ','))
  # 只提醒、不阻断：外来 qemu-system 在跑意味着同一个 base 镜像被两个客机共用，本轮结果可信度下降。
  if (@(Get-Process -Name 'qemu-system-x86_64' -ErrorAction SilentlyContinue).Count -gt 0) {
    W '  foreign-qemu-warn=有外来 qemu-system 在跑：同一 base 镜像被两个客机共用 ⇒ 本轮结果可信度下降（E3：不杀它，只记账）'
  }
}

# ★2026-12-14 22:0x（task-72）**自证：我到了**。病灶 = 安静失败分不清「这一步没跑 / 跑了没产出 /
#   产出了被覆盖」。形态：每个关键步一行 `STEP=<序号>:<名>`（跳过写 `skip=1`），脚本末一行
#   `WATCHDOG=<最后触到的步> seq=<n> steps=<执行数> skipped=<跳过数>|total=<应有> rc=<rc>`。
#   读端只有一条规则（同目录 selfproof.ps1）：缺 WATCHDOG / STEP 行数≠seq / 执行+跳过≠total
#   ⇒ **INCOMPLETE 并点名死在哪一步**；该轮读数不得当证据（与「跑完了但失败」是两件事）。
#   ★这不是新判据：不改阈值、不改退出码、不改 round-verdict；只是让 report 看得出「走到哪」。
$script:StepList = @('preflight','image-sys','load-src','install','boot','wait','kill','pull','verdict')
$script:StepSeq = 0
$script:StepSkip = 0
$script:LastStep = 'none'
$script:StepDone = @{}
$script:WatchDone = $false
function Step([string]$name) {
  $script:StepSeq++
  $script:LastStep = $name
  $script:StepDone[$name] = 1
  W ('  STEP=' + $script:StepSeq + ':' + $name)
}
function Skip([string]$name) {
  $script:StepSeq++
  $script:StepSkip++
  $script:LastStep = $name
  $script:StepDone[$name] = 1
  W ('  STEP=' + $script:StepSeq + ':' + $name + ' skip=1')
}
function Watch([int]$rc) {
  if ($script:WatchDone) { return }
  $script:WatchDone = $true
  W ('  WATCHDOG=' + $script:LastStep + ' seq=' + $script:StepSeq + ' steps=' + ($script:StepSeq - $script:StepSkip) +
     ' skipped=' + $script:StepSkip + '|total=' + $script:StepList.Count + ' rc=' + $rc)
}
function Finish([int]$rc) { Watch $rc; exit $rc }
Step 'preflight'

# ★闸门 1b（V39，2026-12-14）：**危险负载闸门** —— del1/del2 这类「逐键 reg query」负载默认拒绝。
#   证据（bisect-boot，同一支驱动）：
#     · del3（零注册表读）⇒ serial-hang=0 kd240=0，串口 7564 B 健康；
#     · del2（15 键 × 2 次 `reg query /v`；而 write_boot V38 把负载 start 了 3 次 ⇒ 90 次逐键查询）
#       ⇒ serial-hang=1 kd240=202、KD 环 59 KB。
#   ⇒ 不是驱动的问题，是「负载 + 装置」把注册表打爆。装置侧的重复 start 已修（write_boot 模板 V39），
#     但逐键查询本身仍是危险模式：它和整键 dump 抢同一个键。所以默认拒绝；确实要跑必须显式 -AllowDangerousLoad。
$DangerousLoads = @('del1','del2')
if (($DangerousLoads -contains $Load) -and -not $AllowDangerousLoad) {
  W ''
  W '  ########################################################################'
  W ('  #  GATE-FAIL  load=' + $Load + ' 是**危险负载**（逐键 reg query），本轮拒绝执行')
  W '  #  证据：bis921d2（del2）kd240=202 / KD 环 59 KB；bis921（del3）kd240=0 健康'
  W '  #  删除验证请用 -Load del3（默认）。确实要跑就加 -AllowDangerousLoad。'
  W '  ########################################################################'
  W ''
  W ('  round-verdict=GATE-REFUSED（load=' + $Load + ' 属危险负载，未起机）')
  W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
  Finish 6
}
# ★2026-12-14（闸门 1，最高优先）**签名闸门** —— 未签名的 .sys 在客机上根本不会被加载。
#   实测（mount-bisect，2026-12-14）：927 构建（40b773d4 / 657408 B）Authenticode = **NotSigned**；
#   925/921/b919/b920/b924 全部有签名。未签名 ⇒ Windows 拒绝加载 ⇒ StFSDiag 键整个不存在 ⇒
#   D: 永远不出现 ⇒ 120 s 超时。重签后（5e896e38 / 658816 B）FsdBuild=0x39f=927 正常初始化。
#   ⇒ 拿未签名产物起机，等于花 6 分钟证明「驱动没被加载」，这一轮没有任何判据价值。
#
#   ★判据写法（差点写错，写死在这里）：
#     我们的产物是**自签名**证书 ⇒ Get-AuthenticodeSignature 的 Status 是 **UnknownError**
#     （证书不在信任根里），但 SignerCertificate **有值**。
#     ⇒ 判据只能是「SignerCertificate -ne $null」（或「Status -ne 'NotSigned'」）。
#     ⇒ **绝对不要**用 Status -eq 'Valid'：自签名永远不是 Valid，那会把所有健康产物全拒掉。
$drvSha = $null; $drvLen = $null
if ($Driver -ne '') {
  if (-not (Test-Path -LiteralPath $Driver)) {
    W ''
    W '  ########################################################################'
    W ('  #  GATE-FAIL -Driver 不存在：' + $Driver)
    W '  ########################################################################'
    W ''
    W ('  round-verdict=GATE-REFUSED（driver-missing: ' + $Driver + '）')
    W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
    Finish 9
  }
  $drvFI = Get-Item -LiteralPath $Driver
  $drvLen = $drvFI.Length
  $drvSha = (Get-FileHash -LiteralPath $Driver -Algorithm SHA256).Hash.ToLower()
  $sigStatus = 'ERR'; $sigSigner = 'NONE'; $sigSubject = 'NONE'; $sigThumb = 'NONE'
  try {
    $sig = Get-AuthenticodeSignature -LiteralPath $Driver
    $sigStatus = [string]$sig.Status
    if ($null -ne $sig.SignerCertificate) {
      $sigSigner = 'PRESENT'
      $sigSubject = [string]$sig.SignerCertificate.Subject
      $sigThumb = [string]$sig.SignerCertificate.Thumbprint
    }
  } catch { $sigStatus = 'ERR ' + $_.Exception.Message }
  W ('  driver-src path=' + $Driver + ' size=' + $drvLen + ' sha256=' + $drvSha)
  W ('  driver-sig status=' + $sigStatus + ' signer-cert=' + $sigSigner + ' thumbprint=' + $sigThumb)
  if ($sigSigner -eq 'PRESENT') { W ('  driver-sig-subject=' + $sigSubject) }
  # 判据：SignerCertificate 有值 = 有签名（自签名也算）；Status=NotSigned / 无证书 = 未签名 ⇒ 拒绝起机。
  if ($sigSigner -ne 'PRESENT' -or $sigStatus -eq 'NotSigned') {
    W ''
    W '  ########################################################################'
    W '  #  GATE-FAIL 未签名 = 不可加载 ⇒ 本轮拒绝起机'
    W ('  #  file=' + $Driver)
    W ('  #  Authenticode status=' + $sigStatus + ' signer-cert=' + $sigSigner)
    W '  #  证据：927 未签名产物（657408 B）起机后 StFSDiag 键整个不存在、D: 不出现、120 s 超时；'
    W '  #        重签后（658816 B）FsdBuild=0x39f=927 正常初始化。'
    W '  #  注意：自签名产物的 Status 是 UnknownError（不在信任根里）**不是** NotSigned；'
    W '  #        判据只看 SignerCertificate 有没有值，不看 Status -eq Valid。'
    W '  ########################################################################'
    W ''
    W ('  round-verdict=GATE-REFUSED（driver-unsigned: ' + $Driver + '）')
    W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
    Finish 9
  }
}
# ★2026-12-14（task-82）：**无条件**记两行二进制证据，不依赖装件是否被跳过。
#   起因：wr159–wr169 用 -NoMount 时整段装件被跳过，report.txt 里一条 install 行都没有，
#   没人能证明那轮客机加载的是哪个 .sys（wr165 还因端口占用根本没起机）。
#   deploy-src = 我们打算装的那个；image-sys = 镜像里实际躺着的那个。
#   两者不一致 ⇒ 部署没生效；两者一致但结果异常 ⇒ 问题在运行时，不在部署。
$depSrc = 'F:\Workspace\.tools\drv-out\stfs.sys'
$depSha = $null
$depLen = $null
try {
  if (Test-Path -LiteralPath $depSrc) {
    $di0 = Get-Item -LiteralPath $depSrc
    $depSha = (Get-FileHash -LiteralPath $depSrc -Algorithm SHA256).Hash.ToLower()
    $depLen = $di0.Length
    W ('  deploy-src sha256=' + $depSha + ' size=' + $di0.Length + ' mtime=' + $di0.LastWriteTime.ToString('yyyy-MM-dd HH:mm:ss'))
  } else { W '  deploy-src MISSING' }
} catch { W ('  deploy-src MISSING: ' + $_.Exception.Message) }
# ★2026-12-14（闸门 2）**一致性闸门** —— 装进去的必须就是你以为在测的那一件。
#   实测事故（v39del3b/d、v39del2b/c）：report 里
#     deploy-src sha256=40b773d4… size=657408（927 未签名）
#     install   stfs\stfs.sys 680320 B MATCH（其实是 921）
#   —— 装置把两个数字都记下来了，却从来没把它们对不上当报警；于是三轮「927 验证」装的全是 921，
#   结论自然对不上。⇒ 这里把三条链（deploy-src / -Driver / install 行）**逐字节**对齐：
#     ① -Driver 必须等于 deploy-src（否则你给的是另一件，report 第一行会误导所有人）；
#     ② install 行（装完之后回读的 size+sha）必须等于 -Driver。
#   任一条不成立 ⇒ GATE-FAIL，**在起 QEMU 之前**退出。
#   确实要测另一件（例如 artifacts 里的旧 build）就显式加 -AllowDriverMismatch，本行会记下这个例外。
$consistencyOk = $true
if ($Driver -ne '' -and $drvSha) {
  if (-not $depSha) {
    W '  consistency deploy-src-vs-driver=UNKNOWN（没有 deploy-src 可比）'
  } elseif ($depSha -eq $drvSha -and $depLen -eq $drvLen) {
    W ('  consistency deploy-src-vs-driver=MATCH（' + $drvLen + ' B ' + $drvSha.Substring(0,16) + '）')
  } else {
    $consistencyOk = $false
    W ('  consistency deploy-src-vs-driver=MISMATCH  deploy-src=' + $depLen + ' B ' + $(if ($depSha) { $depSha.Substring(0,16) } else { 'NA' }) + '  -Driver=' + $drvLen + ' B ' + $drvSha.Substring(0,16))
    if (-not $AllowDriverMismatch) {
      W ''
      W '  ########################################################################'
      W '  #  GATE-FAIL 装进去的不是你给的那件（deploy-src ≠ -Driver）'
      W ('  #  deploy-src = ' + $depSrc + '  ' + $depLen + ' B')
      W ('  #  -Driver    = ' + $Driver + '  ' + $drvLen + ' B')
      W '  #  ⇒ 这一轮如果跑下去，report 的 deploy-src 行会写着一件、客机加载的是另一件。'
      W '  #  确实要测另一件就加 -AllowDriverMismatch（会记进 report）。'
      W '  ########################################################################'
      W ''
      W ('  round-verdict=GATE-REFUSED（deploy-src≠-Driver）')
      W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
      Finish 10
    }
    W '  consistency-note=已用 -AllowDriverMismatch 显式放行（deploy-src 行不代表本轮装的那件）'
  }
} else { W '  consistency deploy-src-vs-driver=SKIPPED（没给 -Driver）' }
$imgSysPy = Join-Path $PSScriptRoot 'img-sys-sha.py'
if (-not (Test-Path -LiteralPath $imgSysPy)) { $imgSysPy = 'F:\Workspace\_t1tmp\img-sys-sha.py' }
$imgPy = $pyExe   # 同一个解释器（E1/E6 也用它）
# ★2026-12-14（WP1-1.1）image-sys 换成**两个读器 + 判词**；当晚 21:3x（task-112）查清 py 那侧错在哪并修掉。
#   实测根因（win11-baked.vhdx，同一镜像、同一条命令、连跑 12 次全部一致）：
#   ① 分区**没有**选错：GPT 第 3 分区（Basic / 127 GiB / offset 122683392 = LBA 239616）才是 Windows；
#      第 4 分区 870318080 B（830 MB）是 Recovery/WinRE。
#   ② 错在**读磁盘那一层**：img-sys-sha.py 自己按 VHDX BAT 表算「块号 -> 文件偏移」，算错了，
#      而且错得像成功：size 完全正确（663936 B）、exit 0、打印 OK。同一个文件，四个读法：
#        Windows VHDX 驱动（只读挂载）  sha256=45aafe1a…（PE TimeDateStamp=0x6b1fb178）
#        裸卷读（\\.\P: 同一簇号）     sha256=45aafe1a…
#        qemu（qemu-io -f vhdx）         sha256=45aafe1a…
#        img-sys-sha.py（旧版自算 BAT）  sha256=bfe659fb…（首字节 00 00，根本不是 PE）
#      ⇒ 两个独立实现 + 裸卷读三方一致，只有自算的 BAT 偏移说另一个值；
#        NTFS 那一层是对的（$MFT 记录号与 fsutil 报的 0x1c3c3 逐位相同，size/时间戳也与挂载视图一致）。
#   ③ 修法（同轮）：img-sys-sha.py 不再自算块映射，虚拟磁盘读交给 **qemu-io**（qemu 本就在装置里，
#      不起 VM、不挂载、不碰 nbd），并强制 PE 自检——读出来不是 PE 就 ERR 退出 1，宁可说「读不出」。
#      修后 py=45aafe1a… 与 windrv 一致 ⇒ 这行对拍**现在是有意义的判据**，不再是「已知会错」的装饰。
#   ④ 权威口径不变：sha 的**权威值只认 Windows VHDX 驱动**（只读挂载、用完立刻 Dismount，不写一个字节）；
#      py 是对拍。两家不一致 ⇒ 有读器坏了，**两者都不许单独当部署证据**（见下面 MISMATCH 那段判词）。
#   ⑤ Lead 首选的 nbd+ntfscat 在本机**非交互跑不了**：WSL 里 modprobe nbd 要 root、sudo -n 要密码。
#      留 -NbdCrossCheck 给有人在场敲密码时用，默认关（见文件末尾那段）。
#   ★时序要求：本段必须在**起 QEMU 之前**跑完并 detach —— 它就在脚本顶部，早于 ② 起机。
Step 'image-sys'
$imgSysPath = '/Windows/System32/drivers/stfs.sys'
$imgSysSha = $null        # 权威值（Windows VHDX 驱动）
$imgSysPySha = $null      # 对拍值（img-sys-sha.py；2026-12-14 21:3x 起读盘走 qemu-io，不再自算 BAT）
$imgSysVerdict = 'SKIPPED'
$winRoot = $null
try {
  if (-not (Test-Path -LiteralPath $Base)) { throw ('image missing (' + $Base + ')') }
  $imgDisk = Mount-DiskImage -ImagePath $Base -Access ReadOnly -PassThru -ErrorAction Stop
  try {
    Start-Sleep -Seconds 3
    $imgParts = @(Get-Partition -DiskNumber $imgDisk.Number -ErrorAction SilentlyContinue)
    foreach ($p in $imgParts) {
      foreach ($ap in $p.AccessPaths) {
        if ($ap -and -not $winRoot -and (Test-Path -LiteralPath (Join-Path $ap 'Windows\System32\config\SYSTEM'))) { $winRoot = $ap }
      }
    }
    if (-not $winRoot) { throw 'no partition carries Windows\System32\config\SYSTEM' }
    $imgFile = Join-Path $winRoot ($imgSysPath.TrimStart('/').Replace('/', '\'))
    if (-not (Test-Path -LiteralPath $imgFile)) { throw ('file missing in image: ' + $imgSysPath) }
    $imgFI = Get-Item -LiteralPath $imgFile
    $imgSysSha = (Get-FileHash -LiteralPath $imgFile -Algorithm SHA256).Hash.ToLower()
    W ('  image-sys sha256=' + $imgSysSha + ' size=' + $imgFI.Length + ' src=windrv(ReadOnly-mount) root=' + $winRoot)
  } finally { Dismount-DiskImage -ImagePath $Base -ErrorAction SilentlyContinue | Out-Null }
} catch { W ('  image-sys SKIPPED(windrv): ' + $_.Exception.Message) }
# --- 读器 B：img-sys-sha.py（纯用户态对拍；2026-12-14 起读盘走 qemu-io，正常应与 windrv 一致）---
try {
  if (-not (Test-Path -LiteralPath $imgSysPy)) { W ('  image-sys-py SKIPPED: helper missing (' + $imgSysPy + ')') }
  elseif (-not (Test-Path -LiteralPath $imgPy)) { W ('  image-sys-py SKIPPED: python missing (' + $imgPy + ')') }
  elseif (-not (Test-Path -LiteralPath $Base)) { W '  image-sys-py SKIPPED: image missing' }
  else {
    $isw = [Diagnostics.Stopwatch]::StartNew()
    $iso = (@(& $imgPy $imgSysPy $Base $imgSysPath 2>&1) -join ' ').Trim()
    $isw.Stop()
    if ($iso -match '^OK sha256=([0-9a-fA-F]{64}) size=(\d+)') {
      $imgSysPySha = $Matches[1].ToLower()
      W ('  image-sys-py sha256=' + $imgSysPySha + ' size=' + $Matches[2] + ' ms=' + $isw.ElapsedMilliseconds + ' note=对拍用')
    } else { W ('  image-sys-py SKIPPED: ' + $iso) }
  }
} catch { W ('  image-sys-py SKIPPED: ' + $_.Exception.Message) }
# --- 判词：只有两个读器一致才叫可信 ---
if ($imgSysSha -and $imgSysPySha) {
  if ($imgSysSha -eq $imgSysPySha) { $imgSysVerdict = 'MATCH' } else { $imgSysVerdict = 'MISMATCH' }
} elseif ($imgSysSha) { $imgSysVerdict = 'windrv-only' }
elseif ($imgSysPySha) { $imgSysVerdict = 'py-only' }
W ('  image-sys-crosscheck=' + $imgSysVerdict)
if ($imgSysVerdict -eq 'MISMATCH') {
  W '  image-sys-warn=两个读器不一致：**以 windrv 为准、且两者都不许单独当部署证据**（先查 py 那个读器是不是又坏了：它 2026-12-14 21:3x 之前会读回旧 build）'
}
if ($imgSysVerdict -eq 'py-only') {
  W '  image-sys-warn=只有 py 读到了值 ⇒ **不可信**（没有第二个读器能对拍；size 相同更不能当作一致），本轮不要拿它当部署证据'
}
if ($imgSysSha) { W ('  image-sys-trusted=' + $imgSysSha) } else { W '  image-sys-trusted=NA（本轮没有可信读器）' }
if ($depSha -and $imgSysSha) {
  # 注意：这行读的是**装件之前**的镜像状态。DIFF 是常态（本轮就是要把它换成 deploy-src），不是失败；
  # 只有装件之后 install 行报 MISMATCH 才是真失败。别把 DIFF 当报警。
  W ('  deploy-vs-image=' + $(if ($depSha -eq $imgSysSha) { 'MATCH（装件前镜像里就已经是同一件 ⇒ install 是空操作）' } else { 'DIFF（装件前镜像里是旧件；本轮 install 会换成 deploy-src —— 这是常态，不是失败）' }))
} else { W '  deploy-vs-image=NA（缺 deploy-src 或 image-sys）' }
Step 'load-src'
# ★2026-12-14（read-load）：无条件记「本轮打算跑哪个负载」——-NoMount 轮也要有这行，
#   否则和 wr159–wr169 的 install 行一样：没人能证明客机跑的是哪个负载。
try {
  if (-not $loadLib) { W ('  load-src name=' + $Load + ' MISSING: loadlib.ps1 not found') }
  else {
    $li = Get-LoadInfo $Load
    if ($li) { W ('  load-src name=' + $li.Name + ' path=' + $li.Path + ' size=' + $li.Size + ' sha256=' + $li.Sha256) }
    else { W ('  load-src name=' + $Load + ' MISSING (expected ' + (Join-Path $loadDir ($Load + '.cmd')) + ')') }
  }
} catch { W ('  load-src ERR ' + $_.Exception.Message) }
# ★闸门 1（Lead 21:24 要求）：可用空间 < 40 GB 直接退出（F 盘满过两次，转换被截断过）
$freeGB = [math]::Round((Get-PSDrive F).Free / 1GB, 1)
W ('  free_space_gb=' + $freeGB)
if ($freeGB -lt 40) { W ('GATE-FAIL free_space_gb=' + $freeGB + ' < 40 ⇒ 退出'); Finish 2 }
$Keys = @('FsdBuild','MountEnterN','Mounted','RwMounted','MountVolRc','MountStep','MountOkN','MountSuccN','DevCreateOkN','DevDeleteN','DevLiveN','MountedArrN','IdemHitN','ReMountRc','OursArrN','OursArrStage','OursArrReason','ArrKind1N','ArrKind3N','ArrDevChanges','NotReadyN','NotReadyZeroN','NotReadyGiveUp','ClaimOffRc','Off0Rc','Off0Got','DirEnterN','DirCompN','DirLastRc','DirLastMinor','StepOk','MountLastRc','DiagAutoDumpN','DiagAutoDumpNow','DiagDumpDoneN','DiagTickN','DiagLastCycleMs','CreateEnterN','CreateCompN','CreateLastRc','NotReadyN','OursArrN','IdemHitN','DevLiveN','OursVolName','OursVolNameTick','CreateLastPath','CreateBucketN_Vol','CreateBucketN_Dir','CreateBucketN_File','CreateBucketN_Other','CreateFailN','CreateFailRcLast','CreateLastTickMs','OursVolDev','OursVolDevLen','OursVolDevSeen','OursVolDevRc','OursVolDosName','OursVolDosLen','VpbFlags','MountRcLast','CrVolN1','CrVolN2','VioEnterN','VioLast','CrNmN1','CrNmN2','CrDispS1','CrDispS2','SioN','SioToN','SioFirstLastMs','SioFirstMaxMs','SioGraceLastMs','SioGraceMaxMs','CsCallLastMs','CsCallMaxMs','CsTailLastMs','CsTailMaxMs','CsTotalLastMs','CsTotalMaxMs','CrNmLastMs','CrNmMaxMs','CrNmSlowN','CrVolNotReadyN','CrVolNrDevLo','CrVolNrDevHi','CrVolNrPubLo','CrVolNrPubHi','CrVolNrPubNull','AttachDidPhase','AttachRc','AttachLowerLo','AttachLowerHi','AttachTargetLo','AttachTargetHi','FsdoLowerNullAfter','AttachStorageOk','AttachIrqlBefore','AttachIrqlAfter')

if ($ProbeOnly -or $Driver -eq '' -or $NoMount) { Skip 'install' }
else { Step 'install' }
if (-not $ProbeOnly) {
  # ① 装件（一次挂载、一次拷贝、一次校验）
  if ($Driver -ne '' -and -not $NoMount) {
    $src = $Driver
    $want = (Get-FileHash $src -Algorithm SHA256).Hash
    & fsutil.exe sparse setflag $Base 0 2>$null | Out-Null
    try {
      $null = Mount-DiskImage -ImagePath $Base -Access ReadWrite -PassThru -ErrorAction Stop
      Start-Sleep -Seconds 3
      $di = Get-DiskImage -ImagePath $Base
      $root = $null
      foreach ($p in (Get-Partition -DiskNumber $di.Number)) { foreach ($ap in $p.AccessPaths) { if ($ap -and (Test-Path -LiteralPath (Join-Path $ap 'Windows\System32\config\SYSTEM'))) { $root = $ap; break } }; if ($root) { break } }
      # ★2026-12-14（闸门 2）：install 行现在记 size+sha，并且**逐条判定**：装完之后回读的
      #   size 和 sha 必须同时等于 -Driver。只看 sha 不看 size 会漏掉「size 对不上」这类；
      #   只看 MATCH 不看具体值会漏掉「装进去的是另一件但自己跟自己对上了」这类。
      $installBad = 0; $installN = 0
      foreach ($rel in @('stfs\stfs.sys','Windows\System32\drivers\stfs.sys')) {
        $dst = Join-Path $root $rel
        Copy-Item -LiteralPath $src -Destination $dst -Force
        $dstFI = Get-Item -LiteralPath $dst
        $got = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash.ToLower()
        $wantL = $want.ToLower()
        $okSha = ($got -eq $wantL)
        $okSize = ($null -eq $drvLen) -or ($dstFI.Length -eq $drvLen)
        $installN++
        if (-not ($okSha -and $okSize)) { $installBad++ }
        W ('  install ' + $rel + ' ' + $dstFI.Length + ' B sha256=' + $got.Substring(0,16) + ' ' + $(if ($okSha -and $okSize) { 'MATCH' } else { 'MISMATCH（sha=' + $(if ($okSha) { 'ok' } else { 'DIFF' }) + ' size=' + $(if ($okSize) { 'ok' } else { 'DIFF' }) + '）' }))
      }
      W ('  consistency install-vs-driver=' + $(if ($installBad -eq 0) { 'MATCH' } else { 'MISMATCH' }) + '（' + $installN + ' 条 install 行）')
      if ($installBad -gt 0) {
        W ''
        W '  ########################################################################'
        W '  #  GATE-FAIL 装进去的不是你给的那件（install 行 ≠ -Driver）⇒ 拒绝起机'
        W ('  #  -Driver = ' + $Driver + '  ' + $drvLen + ' B ' + $drvSha)
        W '  ########################################################################'
        W ''
        W ('  round-verdict=GATE-REFUSED（install≠-Driver）')
        W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
        Finish 11
      }
      # ★2026-12-14（E6）：**wr_load.log 来源标注**。基础镜像现在**没有** C:\stfs\wr_load.log，
      #   所以「本轮 MISSING」有两种含义，必须先分清：镜像里本来就没有（⇒ 客机压根没跑到负载脚本），
      #   还是镜像里有、本轮删掉后没再写（⇒ 跑到了但没写出来）。装件挂的正是基础镜像，就在删之前读一次。
      try {
        $wlf = Join-Path $root 'stfs\wr_load.log'
        $wrBaseSize = FH $wlf    # ★task-71：原来只记字节数 ⇒ 「上轮留下的日志」与「本轮没写」分不开
      } catch { $wrBaseSize = 'ERR ' + $_.Exception.Message }
      W ('  wr-load-log-base=' + $wrBaseSize + '（基础镜像 C:\stfs\wr_load.log，删日志前读；内容指纹）')
      foreach ($n in @('wr.log','md.txt','src.txt','wr_load.log')) { $f = Join-Path $root ('stfs\' + $n); if (Test-Path -LiteralPath $f) { Remove-Item -LiteralPath $f -Force } }
# ★2026-12-11（Lead）：把客机日志搬到 D:（StFS 卷）——bench.log 里有同启动的 CEILING 读数，
#   但现在取不出来（它只写在 C:）。做法：把 bench.ps1 换成一层 wrapper，先跑原脚本，再把日志复制到 D:。
#   之后用 stfs_use 离线读 medium.img 的 D:\bench.txt 即可，不需要再挂任何镜像。
$benchDst = Join-Path $root 'stfs\bench.ps1'
$benchOrig = Join-Path $root 'stfs\bench_orig.ps1'
if (-not $Collect) {
  # ★2026-12-11：install 阶段挂载的是**基础镜像** ⇒ -Collect 换上去的 bench.ps1 会**永久留在基础镜像里**。
  #   所以非采集轮必须把它换回原版，否则每一轮都在跑采集脚本（wr67 之后正是这样）。
  $orig = 'F:\Workspace\_t1tmp\bench_fixed.ps1'   # ★2026-12-11：原版在 PS5.1 上第 11 行就崩（File.Open 六参重载不存在）
  if (Test-Path -LiteralPath $orig) {
    Copy-Item -LiteralPath $orig -Destination (Join-Path $root 'stfs\bench.ps1') -Force
    W '  bench.ps1 installed (FIXED: FileStream ctor)'
  }
}
# ★2026-12-11（Lead）：**给 bench 调用装前后标记**——区分“没启动”和“启动了但挂住”。
#   现状：wr.log 只到 DUMPER-started 就没有 BENCH-done，且 bench.log 不存在 ⇒ 两种可能都活着。
#   WRB-PATCH：在 write_boot.cmd 里 powershell 那行前后各插一个 echo。
$wrb = Join-Path $root 'stfs\write_boot.cmd'
  # ★2026-12-14（V39）**write_boot 每次装件都用模板覆盖**（不是打补丁）。
  #   原因：镜像里那份 V38 已经长成 4163 B / 82 行 —— 3 段 UPLOAD-snap，每段各 start 一次负载
  #   ⇒ 负载并发跑 3 份（del2 = 15 键 x 2 次逐键查询 x 3 份 = 90 次 /v 查询）⇒ 客机 KD 环（bis921d2）。
  #   文本补丁只能加不能减，永远删不掉重复块 ⇒ 改成「模板覆盖 + 计数自证」：
  #   模板在 _t1tmp\write_boot.template.cmd（快照在 tools\harness\write_boot.cmd），sha256 每轮写进 report。
  $wbSrc = $null
  # 顺序要紧：**模板名优先**。_t1tmp\write_boot.cmd 是 2026-12-09 留下的旧探针（699 B，没有 wr_load），
  # 只有从 tools\harness\ 直接跑时才用同目录的 write_boot.cmd（那是快照本身）。
  foreach ($c in @((Join-Path $PSScriptRoot 'write_boot.template.cmd'), 'F:\Workspace\_t1tmp\write_boot.template.cmd', (Join-Path $PSScriptRoot 'write_boot.cmd'))) {
    if ($c -and (Test-Path -LiteralPath $c)) { $wbSrc = $c; break }
  }
  if (-not $wbSrc) {
    W 'GATE-FAIL write_boot 模板缺失（找过 write_boot.cmd / write_boot.template.cmd）⇒ 不敢用镜像里那份旧的，退出'
    Finish 7
  }
  Copy-Item -LiteralPath $wbSrc -Destination $wrb -Force
  $wbSha = (Get-FileHash -LiteralPath $wrb -Algorithm SHA256).Hash.ToLower()
  $wbTxt = Get-Content -LiteralPath $wrb -Raw -Encoding Default
  $wbCode = (@($wbTxt -split "`r?`n") | Where-Object { $_ -notmatch '^\s*rem\b' }) -join "`n"
  $nStart = ([regex]::Matches($wbCode, '(?im)^\s*start\s')).Count
  $nCall  = ([regex]::Matches($wbCode, '(?im)^\s*call\s+.*wr_load\.cmd')).Count
  $nRegQ  = ([regex]::Matches($wbCode, 'reg(\.exe)?\s+query', 'IgnoreCase')).Count
  # ★2026-12-20（task-132）：模板必须**先删** StFSDiag 再 call wr_load —— 键跨启动持久（旧驱动关机时
  #   还会再刷一次自己的 FsdBuild：本轮装 b1002 键读到 969）⇒ 每轮用模板覆盖时不许把删除句顶掉。
  $nRegD  = ([regex]::Matches($wbCode, 'reg(\.exe)?\s+delete', 'IgnoreCase')).Count
  $mDel   = [regex]::Match($wbCode, 'reg(\.exe)?\s+delete[^\r\n]*StFSDiag[^\r\n]*', 'IgnoreCase')
  $mLoad  = [regex]::Match($wbCode, '(?im)^\s*call\s+.*wr_load\.cmd')
  $delBeforeLoad = ($mDel.Success -and $mLoad.Success -and $mDel.Index -lt $mLoad.Index)
  W ('  write_boot-src=' + $wbSrc + ' ' + (Get-Item -LiteralPath $wrb).Length + ' B sha256=' + $wbSha)
  W ('  write_boot-count start=' + $nStart + ' load-call=' + $nCall + ' reg-query=' + $nRegQ + ' reg-delete=' + $nRegD + ' delete-before-load=' + $delBeforeLoad + '（闸门：start<=1、load-call=1、reg-query<=2、reg delete StFSDiag 且在 call wr_load 之前）')
  # 拒绝时**说清是哪一条**：start 多了（并发多份负载）/ 调用次数不是 1 / reg query 成环。
  $wbWhy = @()
  if ($nStart -gt 1) { $wbWhy += ('start 出现 ' + $nStart + ' 次（负载会被并发拉起多份）') }
  if ($nCall -ne 1) { $wbWhy += ('调用 wr_load 的次数是 ' + $nCall + '（必须是 1）') }
  if ($nRegQ -gt 2) { $wbWhy += ('reg query 出现 ' + $nRegQ + ' 次（>2 = 又在循环里 dump 注册表）') }
  if ($nRegD -lt 1) { $wbWhy += ('模板里没有 reg delete StFSDiag（' + $nRegD + ' 次）：StFSDiag 键跨启动持久 ⇒ 本轮必须先删再负载') }
  elseif (-not $delBeforeLoad) { $wbWhy += 'reg delete StFSDiag 不在 call wr_load 之前：删键必须在负载写之前' }
  if ($wbWhy.Count -gt 0) {
    W ('GATE-FAIL write_boot 模板自检失败：' + ($wbWhy -join '；') + ' ⇒ 拒绝起机')
    Finish 8
  }
if (Test-Path -LiteralPath $wrb) {
  $lines = Get-Content -LiteralPath $wrb -Encoding Default
  # V39：模板里已经没有 bench.ps1 那行了，这两个老补丁步骤必须**同时**要求「有 bench 行」才动手，
  # 否则每轮都会写一行 'patched (WRB-PATCH markers)' 而实际什么都没改（日志骗人）。
  if (-not ($lines -match 'WRB-PATCH') -and ($lines -match 'powershell.*bench\.ps1')) {
    $out2 = @()
    foreach ($ln in $lines) {
      if ($ln -match 'powershell.*bench\.ps1') {
        $out2 += ('>> "%L%" echo %DATE% %TIME% WRB-PATCH-before-bench')
        $out2 += $ln
        $out2 += ('>> "%L%" echo %DATE% %TIME% WRB-PATCH-after-bench rc=%ERRORLEVEL%')
      } else { $out2 += $ln }
    }
    Set-Content -LiteralPath $wrb -Value $out2 -Encoding Default
    W '  write_boot.cmd patched (WRB-PATCH markers)'
  }
  # ★2026-12-11（Lead）第二道探针：PowerShell **自己**能不能启动？
  #   wr73 已证明 bench 调用前后标记只出现“前” ⇒ 调用没返回；但“PS 启动即挂”和“bench 内容有问题”还没分开。
  # ★2026-12-11（Lead）第三道：**把 PowerShell 从关键是路上摘掉**——bench 调用换成 cmd 负载。
  # ★2026-12-14（read-load）：负载由 -Load 选，默认 v17；装完立刻回读哈希自证（同 stfs.sys 的做法）。
  if (-not $loadLib) { W ('GATE-FAIL loadlib.ps1 missing ⇒ 不装负载，退出'); Finish 4 }
  if (-not (Install-Load $Load (Join-Path $root 'stfs') { param($m) W $m })) { W ('GATE-FAIL load=' + $Load + ' 安装/校验失败 ⇒ 退出'); Finish 4 }
  $lines3 = Get-Content -LiteralPath $wrb -Encoding Default
  if (-not ($lines3 -match 'wr_load') -and ($lines3 -match 'powershell.*bench\.ps1')) {
    $out4 = @()
    foreach ($ln in $lines3) {
      if ($ln -match 'powershell.*bench\.ps1') {
        $out4 += ('>> "%L%" echo %DATE% %TIME% WRB-LOAD-cmd-mode')
        $out4 += ('call "%D%\wr_load.cmd"')
      } else { $out4 += $ln }
    }
    Set-Content -LiteralPath $wrb -Value $out4 -Encoding Default
    W '  write_boot.cmd switched to CMD-ONLY workload (wr_load.cmd)'
  }
    # ★2026-12-11（Lead）：把 PS-PROBE **删掉**——它已经完成任务（证明 PowerShell 能启动、并抓到 bench 第 11 行报错），
  #   而现在它自己成了唯一挡路的东西：它的 powershell 进程会偶发挂住（wr74 34 s 完成，wr76/wr81 8 分钟不返回），
  #   排在它后面的 call wr_load.cmd 因此永远等不到。
  # ★2026-12-11（Lead）第四道：**最小探针**——分开“文件没装进去”与“装进去但执行卡住”。
  $lines4 = Get-Content -LiteralPath $wrb -Encoding Default
  if (-not ($lines4 -match 'WRB-CALL-PREP')) {
    $out6 = @()
    foreach ($ln in $lines4) {
      if ($ln -match 'call\s+"%D%\\wr_load\.cmd"') {
        $out6 += ('>> "%L%" echo %DATE% %TIME% WRB-CALL-PREP')
        $out6 += ('if exist "%D%\wr_load.cmd" ( >> "%L%" echo %DATE% %TIME% WRB-FILE-PRESENT ) else ( >> "%L%" echo %DATE% %TIME% WRB-FILE-MISSING )')
        $out6 += $ln
      } else { $out6 += $ln }
    }
    Set-Content -LiteralPath $wrb -Value $out6 -Encoding Default
    W '  write_boot.cmd patched (WRB-CALL-PREP probe)'
  }
  $lines5 = Get-Content -LiteralPath $wrb -Encoding Default
  if ($lines5 -match 'PS-PROBE') {
    $out5 = @()
    foreach ($ln in $lines5) { if ($ln -notmatch 'PS-PROBE' -and $ln -notmatch 'PS-OK') { $out5 += $ln } }
    Set-Content -LiteralPath $wrb -Value $out5 -Encoding Default
    W '  PS-PROBE-REMOVED (boot path no longer waits on PowerShell)'
  }
$lines2 = Get-Content -LiteralPath $wrb -Encoding Default
}
if ($Collect) {
  Copy-Item -LiteralPath 'F:\Workspace\_t1tmp\collect_bench.ps1' -Destination $benchDst -Force
  W '  COLLECT mode: collect_bench.ps1 installed (bounded workload + self shutdown)'
} elseif ($WrapBench -and (Test-Path -LiteralPath $benchDst) -and -not (Test-Path -LiteralPath $benchOrig)) {
  Move-Item -LiteralPath $benchDst -Destination $benchOrig -Force
  $wrap = @(
    '$ErrorActionPreference = "Continue"',
    '& (Join-Path $env:SystemDrive "stfs\bench_orig.ps1")',
    'try { Copy-Item C:\stfs\bench.log D:\bench.txt -Force -ErrorAction Stop } catch { }',
    'try { Copy-Item C:\stfs\wr.log   D:\wr.txt   -Force -ErrorAction Stop } catch { }'
  ) -join "`r`n"
  Set-Content -LiteralPath $benchDst -Value $wrap -Encoding ASCII
  W '  bench wrapper installed (logs will be copied to D:)'
}
foreach ($n in @('write_boot.cmd','bench.ps1','bench.log','coll.log','dumper.cmd','bake.cmd','boot_e2e.cmd')) { $f = Join-Path $root ('stfs\' + $n); if (Test-Path -LiteralPath $f) { Copy-Item -LiteralPath $f -Destination (Join-Path $out ('guest-' + $n)) -Force; W ('  pulled guest script: ' + $n) } }
      W '  guest logs cleared'
    } catch { W ('  INSTALL ERR ' + $_.Exception.Message) } finally { Dismount-DiskImage -ImagePath $Base -ErrorAction SilentlyContinue | Out-Null }
  }
  # ② 起机 → 等 → 杀
  $med = Join-Path $out 'medium.img'
  if (-not $NoMedium) {
    Copy-Item $MediumSrc $med -Force
    W ('  medium before sha256=' + (Get-FileHash $med -Algorithm SHA256).Hash.Substring(0,32))
  } else { W '  **NO-MEDIUM ARM: the StFS test disk is NOT attached this round**' }
  $ov = Join-Path $out 'ov.qcow2'
  if (Test-Path $ov) { Remove-Item $ov -Force }
  & $qemuImgExe create -f qcow2 -b $Base -F $BaseFormat $ov 2>&1 | Out-Null
  $vars = Join-Path $out 'vars.fd'
  Copy-Item 'F:\Workspace\.tools\ovmf\edk2-i386-vars.fd' $vars -Force
  attrib -R $vars
  $env:TMP = $out; $env:TEMP = $out
  $qargs = @('-accel','whpx','-cpu','host','-machine','q35','-nodefaults','-vga','std','-no-reboot','-no-shutdown','-m','8192','-smp','4',
    '-nic','user,model=e1000e',
    '-drive','if=pflash,format=raw,readonly=on,file=F:\Workspace\.tools\ovmf\edk2-x86_64-code.fd',
    '-drive',('if=pflash,format=raw,file=' + $vars),
    '-drive',('file=' + $ov + ',format=qcow2,media=disk'),
    '-device','ahci,id=ahci0')
  if (-not $NoMedium) {
    $qargs += @('-drive',('file=' + $med + ',format=raw,media=disk,if=none,id=med0,cache=none,aio=threads'),
                '-device','ide-hd,drive=med0,bus=ahci0.1')
  }
  # 2026-12-11（Lead）：tcp,server,nowait **只接受一次连接**，探活即烧掉唯一弹药 ⇒ 改 telnet，可重连
$qargs += @('-monitor','telnet:127.0.0.1:4526,server,nowait')
  # ★2026-12-11（Lead）：串口落盘。5 次失败轮的截图都是纯黑（dark_ratio≈1.0），
#   说明客机很可能连启动画面都没进入；没有串口就永远只能猜。加一份 serial0.log，
#   失败时至少留下固件/引导阶段的痕迹。
$qargs += @('-serial', ('file:' + (Join-Path $out 'serial0.log')))   # 本机 qemu 只认 冒号语法，不认 file=
W ('  qemu-args=' + ($qargs -join ' '))   # 2026-12-14：把实际生效的 CPU 模型等记进 report（此前无从标注）
Step 'boot'
$qp = Start-Process -FilePath $qemuSysExe -ArgumentList $qargs -PassThru -WindowStyle Hidden -RedirectStandardError (Join-Path $out 'qemu.err')
  # ★2026-12-14（E2）：记下**本轮自己的** pid 与启动时间，退出时用来分辨「被外部杀」与「客机自己走」。
  $qPid0 = $qp.Id
  $qStart0 = $null; try { $qStart0 = $qp.StartTime.ToString('yyyy-MM-dd HH:mm:ss') } catch { }
  W ('  qemu pid=' + $qp.Id + ' start=' + $(if ($qStart0) { $qStart0 } else { 'unknown' }) + ' T0=' + (Get-Date -Format 'HH:mm:ss'))
  Step 'wait'
  # ★2026-12-09（Lead 批）：开机后 60 s 截一张、kill 前再截一张 —— 用来分开「探针卡」与「客机冻」
  Start-Sleep -Seconds 60
  # ★2026-12-14（V39）**把 60 s 那一刻的串口大小记下来**（bis921d2 的误判现场）：
  #   08:12:21 看 7564 B 会判「健康」，08:16:42 才涨到 22470 B。这里只记数，判据仍看轮末尾部。
  $script:serSize60 = 'NA'
  try { $s60f = Join-Path $out 'serial0.log'; if (Test-Path -LiteralPath $s60f) { $script:serSize60 = (Get-Item -LiteralPath $s60f).Length } } catch { }
  W ('  serial-60s=' + $script:serSize60 + ' B（只看这一刻会误判健康；判据看轮末尾部，见 serial-growth）')
  W ('  serial-60s-fingerprint=' + (FH (Join-Path $out 'serial0.log')))   # ★task-71：补内容指纹（大小同、内容不同分得开）
  & 'D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe' 'F:\Workspace\_t1tmp\hmp.py' 4526 ('screendump ' + (Join-Path $out 'shot60.ppm')) 2>&1 | Out-Null
  Start-Sleep -Seconds ($Window - 60)
  & 'D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe' 'F:\Workspace\_t1tmp\hmp.py' 4526 ('screendump ' + (Join-Path $out 'shotEnd.ppm')) 2>&1 | Out-Null
  Start-Sleep -Seconds 2
  # 2026-12-10（Lead）: kill 会让 NTFS 停在未干净卸载状态 ⇒ 卷脏 ⇒ 后面的日志读不出来。
  # 改成先发 ACPI system_powerdown（由内核处理，不依赖用户态），等它自己退出；
  # 30 s 不退再 fallback 到 Kill()，并把「怎么退的」写进 report。
  # ★2026-12-14（E2）：**记录退出原因**，不再只记 already-exited / kill 两个词。
  #   判读规则（写死在这里，别再靠记忆）：
  #     · HasExited 且 ExitCode=0  ⇒ 客机自己请求了重启/关机后正常退出；
  #     · HasExited 且 ExitCode≠0  ⇒ 不是客机主动关：QEMU 自己报错，或被人 TerminateProcess；
  #       （本装置带 -no-reboot -no-shutdown：客机真关机/重启时 QEMU 是**暂停**而不是退出，
  #        所以 already-exited + ExitCode≠0 + 串口健康 = 几乎只能是**被外部杀**）
  #     · 没退出但串口 BINARY / kd240>0 ⇒ 内核卡在 KD 环（挂死），与退出码无关（看 E1 那行）。
  #   「是否被外部杀」用**自己记录的 pid + 启动时间**对比：本轮没发 powerdown、没 Kill，它却先没了 ⇒ suspected。
  $exitMode = 'unknown'
  $weKilled = $false
  if ($qp.HasExited) {
    $exitMode = 'already-exited'
  } else {
    & $pyExe $hmpPy 4526 'system_powerdown' 2>&1 | Out-Null
    if ($qp.WaitForExit(30000)) { $exitMode = 'powerdown' }
    else { $qp.Kill(); $weKilled = $true; $exitMode = 'kill-after-30s' }
  }
  # Start-Process -PassThru 拿到的对象要 Refresh 才有 ExitCode/ExitTime
  try { $qp.Refresh() } catch { }
  $qHasExited = $null; $qExitCode = $null; $qExitTime = $null
  try { $qHasExited = $qp.HasExited } catch { }
  if ($qHasExited) {
    try { $qExitCode = $qp.ExitCode } catch { }
    try { $qExitTime = $qp.ExitTime.ToString('yyyy-MM-dd HH:mm:ss') } catch { }
  }
  $qStartNow = $null; try { $qStartNow = $qp.StartTime.ToString('yyyy-MM-dd HH:mm:ss') } catch { }
  $pidReused = $false
  if ($qp.Id -ne $qPid0) { $pidReused = $true }
  elseif ($qStartNow -and $qStart0 -and ($qStartNow -ne $qStart0)) { $pidReused = $true }
  $extKill = 'no'
  if ($qHasExited -and -not $weKilled) {
    if ($exitMode -eq 'already-exited') { $extKill = 'suspected（本轮既没发 powerdown 也没 Kill，它自己先没了）' }
    elseif ($null -ne $qExitCode -and $qExitCode -ne 0) { $extKill = 'suspected（没等 powerdown 就非 0 退出）' }
  }
  $qErrSize = 'MISSING'; try { $qErrSize = (Get-Item -LiteralPath (Join-Path $out 'qemu.err')).Length } catch { }
  $qErrPrint = FH (Join-Path $out 'qemu.err')   # ★task-71：大小之外还要内容指纹（qemu 自己报错时）
  # qemu.err 平时只有一条无害 warning（99 B）；变大就把尾巴带出来 —— 那是「QEMU 自己报错」的直接证据。
  $qErrTail = ''
  try {
    $ef = Join-Path $out 'qemu.err'
    if ((Test-Path -LiteralPath $ef) -and ((Get-Item -LiteralPath $ef).Length -gt 130)) {
      $qErrTail = ' qemu.err-tail=' + (((Get-Content -LiteralPath $ef -Tail 3) -join ' / ').Trim())
    }
  } catch { }
  # 活了多少秒：窗口没走完就没了 ⇒ 客机自己关/崩，或**被外部杀**（今天 already-exited 就是这一类）。
  $aliveSec = 'NA'
  if ($qHasExited -and $qExitTime -and $qStartNow) { try { $aliveSec = [int](([datetime]$qExitTime - [datetime]$qStartNow).TotalSeconds) } catch { } }
  $diedEarly = 'NA'
  if ($aliveSec -ne 'NA') {
    if ([int]$aliveSec -lt ($Window - 5)) { $diedEarly = 'yes（窗口 ' + $Window + ' s 没走完就没了）' } else { $diedEarly = 'no' }
  }
  Step 'kill'
  W ('  qemu-exit pid=' + $qp.Id + ' own-pid=' + $qPid0 + ' pidReused=' + $pidReused + ' start=' + $(if ($qStartNow) { $qStartNow } else { 'unknown' }) + ' mode=' + $exitMode + ' hasExited=' + $qHasExited + ' exitCode=' + $(if ($null -eq $qExitCode) { 'NA' } else { $qExitCode }) + ' exitTime=' + $(if ($qExitTime) { $qExitTime } else { 'NA' }) + ' aliveSec=' + $aliveSec + ' diedBeforeWindow=' + $diedEarly + ' selfKill=' + $weKilled + ' external-kill=' + $extKill + ' qemu.err=' + $qErrSize + $qErrTail + ' qemu.err-fingerprint=' + $qErrPrint)
  W ('  shutdown mode=' + $exitMode)
  Start-Sleep -Seconds 4
if (-not $NoMedium) { W ('  killed at ' + (Get-Date -Format 'HH:mm:ss') + ' medium after sha256=' + (Get-FileHash $med -Algorithm SHA256).Hash.Substring(0,32)) }
  else { W ('  killed at ' + (Get-Date -Format 'HH:mm:ss') + ' (no medium arm)') }
# ★2026-12-14（E1）：**先写串口判据，再判成败**。qemu 已退出、serial0.log 已落盘，
#   这一行就是「这轮到底挂没挂」的第一手证据；后面的 convert / 挂载 / gate 都可能在这之后失败，
#   所以它必须写在这些判定之前（挂死轮也要有）。
Write-SerialHang
# ★2026-12-14（E3）：**只杀本轮派生的 qemu-img**（开跑基线之外的），不再按名字一锅端。
#   杀 qemu 之后 qemu-img convert 会变孤儿，继续把 3.4 GB 覆盖层往 guest.vhdx 里写，
#   是宿主存储栈被拖垮的直接原因；但按名字一锅端会连**并发那一轮**的 convert 一起掐断（截断件）。
$ownImg = @(Get-Process qemu-img -ErrorAction SilentlyContinue | Where-Object { $qemuBasePids -notcontains $_.Id })
foreach ($pi in $ownImg) { try { Stop-Process -Id $pi.Id -Force -ErrorAction SilentlyContinue } catch { } }
W ('  cleanup-own qemu-img killed=' + $ownImg.Count + $(if ($ownImg.Count -gt 0) { ' pids=' + (($ownImg | ForEach-Object { $_.Id }) -join ',') } else { '' }))
if ($DoConvert) {   # ★2026-12-14：默认不转（3.4 GB 写盘 + 孤儿 qemu-img 曾拖垮存储栈）
  & $qemuImgExe convert -f qcow2 -O vhdx $ov (Join-Path $out 'guest.vhdx') 2>&1 | Out-Null
  $cv = Join-Path $out 'guest.vhdx'
  $cvGB = [math]::Round((Get-Item $cv).Length / 1GB, 2)
  W ('  convert done ' + (Get-Date -Format 'HH:mm:ss') + ' size_gb=' + $cvGB)
  # ★截图亮度统计：黑屏/纯色 vs 有内容的画面，能分开「客机冻在准备设备」与「探针卡」
  foreach ($sn in @('shot60.ppm','shotEnd.ppm')) {
    $sp = Join-Path $out $sn
    if (Test-Path $sp) {
      $py = 'import sys,PIL.Image as I; im=I.open(sys.argv[1]).convert("L"); px=list(im.getdata()); n=len(px); dark=sum(1 for v in px if v<16); print("%s size=%sx%s dark_ratio=%.4f mean=%.1f" % (sys.argv[1].split(chr(92))[-1], im.width, im.height, dark/float(n), sum(px)/float(n)))'
      $res = & 'D:\DSH\dsh-home\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe' -c $py $sp 2>&1
      W ('  shot ' + ($res -join ' '))
    } else { W ('  shot ' + $sn + ' MISSING') }
  }
  # ★闸门 2：转换产物必须 ≈15 GiB；明显偏小判废件（曾出过 1.35 GiB 的截断件）
  if ($cvGB -lt 12) { W ('GATE-FAIL convert_size_gb=' + $cvGB + ' < 12 ⇒ 判废件，不读数据'); Finish 3 }
} else { W '  convert SKIPPED（默认不转；-DoConvert 打开）'; $cvGB = 0 }
}

# ④ 一次挂载，读全部数据
if ($DoPull -and (Test-Path (Join-Path $out 'guest.vhdx'))) {   # ★2026-12-14：默认不挂载（日志走 HTTP 上传）
$img = Join-Path $out 'guest.vhdx'
& fsutil.exe sparse setflag $img 0 2>$null | Out-Null
try {
  $null = Mount-DiskImage -ImagePath $img -Access ReadOnly -PassThru -ErrorAction Stop
  Start-Sleep -Seconds 5
  $di = Get-DiskImage -ImagePath $img
  $root = $null
  foreach ($p in (Get-Partition -DiskNumber $di.Number)) { foreach ($ap in $p.AccessPaths) { if ($ap -and (Test-Path -LiteralPath (Join-Path $ap 'Windows\System32\config\SYSTEM'))) { $root = $ap; break } }; if ($root) { break } }
  # ★2026-12-11（Lead）：**客机运行时写的文件只存在于 overlay 里**，install 阶段挂的是基础镜像、永远带不出来。
  #   这里挂的正是 overlay（为读 SYSTEM hive），顺手把日志也带出来——coll.log / bench.log / wr.log。
  foreach ($g in @('coll.log','bench.log','wr.log','wr_load.log','drv.log')) {
    $src = Join-Path $root ('stfs\' + $g)
    if (Test-Path -LiteralPath $src) {
      Copy-Item -LiteralPath $src -Destination (Join-Path $out ('runtime-log-' + $g)) -Force
      W ('  runtime-log pulled: ' + $g)
    } else { W ('  runtime-log MISSING: ' + $g) }
  }
  Step 'pull'
  # ★2026-12-14（E6）：wr_load.log 的**来源**写死。这里挂的是 overlay，读到的就是本轮客机写的。
  try {
    $wl2 = Join-Path $out 'runtime-log-wr_load.log'
    if (Test-Path -LiteralPath $wl2) { $script:wrLoadLine = 'wr-load-log=' + (FH $wl2) + ' src=overlay-mount（本轮产生）' }   # task-71：内容指纹，不只看大小
    else { $script:wrLoadLine = 'wr-load-log=MISSING src=overlay-mount（overlay 里没有 ⇒ 客机没写到这一步）' }
  } catch { $script:wrLoadLine = 'wr-load-log=NA src=overlay-mount err=' + $_.Exception.Message }
  W ('  ' + $script:wrLoadLine)
  & reg.exe load 'HKLM\RB' (Join-Path $root 'Windows\System32\config\SYSTEM') 2>&1 | Out-Null
  # ★2026-12-11（Lead）：打开驱动文件日志通道（驱动里默认 0；本装置每轮显式开，便于取证）
  #   写 ControlSet00N 全部 —— SYSTEM hive 里 CurrentControlSet 是符号链接，离线不可用。
  try {
    # 关键：驱动里的 g_stfs_reg_path 来自 DriverEntry 的 RegistryPath = Services\<名字>，
    # 所以开关必须写在服务键下，而不是 Control\StFSDiag（wr96/97 证明了这一点）。
    $setN = 0
    foreach ($sv in (Get-ChildItem 'HKLM:\RB\ControlSet001\Services' -ErrorAction SilentlyContinue | Where-Object { $_.PSChildName -like 'stfs*' })) {
      New-ItemProperty -LiteralPath $sv.PSPath -Name 'DrvFileLog' -Value 1 -PropertyType DWord -Force -ErrorAction SilentlyContinue | Out-Null
      $setN++
    }
    W ('  DrvFileLog=1 set in ' + $setN + ' control set(s)')
  } catch { W ('  DrvFileLog set FAILED: ' + $_.Exception.Message) }
  try {
    $k = 'HKLM\RB\ControlSet001\Control\StFSDiag'
    # ★2026-12-14（WP1-1.3）：**这段是化石高危区，先贴警示再 dump。**
    #   证据：dcap2 与 free1 两份 report 的 StFSDiag 整键块**逐字节相同**，连每启动必变的
    #   A7 seq / A9 boot 都一样 ⇒ 这段不是本轮写的，是从 overlay hive 读出来的、hive 里的值
    #   来自 SYSTEM.LOG 重放（kill-after-30s 硬杀让本轮新值根本没落盘）。
    #   ⇒ 判据请用 up\diag.txt（客机 HTTP 自证）；本段的用途只剩「看键在不在」，不能当本轮值。
    W ''
    W '# ⚠ 本段来自 overlay hive，可能是上一次干净关机的化石值；判据请用 up\diag.txt'
    W '#   （证据：dcap2 与 free1 的 StFSDiag 整键块逐字节相同，连每启动必变的 A7 seq / A9 boot 都一样）'
    W '#   ⇒ 下面每一行都只说明「键存在」，**不能**证明是本轮写入的值。'
    # ★2026-12-10（Lead）：**整键兜底**排在名单之前 —— 名单只是“便于阅读的摘要”，不再是唯一来源。
    #   起因：$Keys 白名单把 REG_SZ 键（OursVolName/CreateLastPath）永久排除在证据之外，
    #   与更早那次「dump 文件清单里没有 p3.log」是同一类错：白名单决定什么算证据。
    $rawAll = @(& reg.exe query $k 2>$null)
    W ('  整键原始（' + $rawAll.Count + ' 行，含 type=；新增键不必再改名单）:')
    if ($rawAll.Count -gt 0) { $rawAll | ForEach-Object { W ('  | ' + $_) } } else { W '  | (整键读不到)' }
    # ★2026-12-14（WP1-1.3）：diag-block-fresh=1|0|unknown —— 用 A9 boot 与**上轮**比，判这段是不是本轮的。
    #   1 = A9 boot 变了（本键块有新写入，可以当本轮值看）；
    #   0 = A9 boot 与上轮完全相同（整键块没刷新 ⇒ 化石，别拿它当判据）；
    #   unknown = 没有基线 / hive 里没有 A9（**不猜**）。
    #   基线落盘在 _t1tmp\last-A9-boot.txt（跨轮持久；并发跑两轮时这个文件会互相覆盖，只作提示用）。
    $a9Boot = $null
    foreach ($rl in $rawAll) { if ($rl -match '\bA9\b.*boot=(\d+)') { $a9Boot = $Matches[1]; break } }
    $freshV = 'unknown'; $freshNote = ''
    $stF = 'F:\Workspace\_t1tmp\last-A9-boot.txt'
    try {
      if (-not $a9Boot) { $freshNote = 'hive 里没有 A9 boot 行' }
      else {
        $prevA9 = $null
        if (Test-Path -LiteralPath $stF) { $prevA9 = (Get-Content -LiteralPath $stF -Raw -ErrorAction SilentlyContinue) }
        if ($prevA9) { $prevA9 = $prevA9.Trim() }
        if (-not $prevA9) { $freshNote = '首轮，无上轮基线（A9=' + $a9Boot + '）' }
        elseif ($prevA9 -eq $a9Boot) { $freshV = '0'; $freshNote = 'A9 boot=' + $a9Boot + ' 与上轮相同 ⇒ 整键块没刷新，是化石' }
        else { $freshV = '1'; $freshNote = 'A9 boot=' + $a9Boot + ' ≠ 上轮 ' + $prevA9 + ' ⇒ 本键块有新写入' }
        Set-Content -LiteralPath $stF -Value $a9Boot -Encoding ascii -ErrorAction SilentlyContinue
      }
    } catch { $freshV = 'unknown'; $freshNote = '读基线失败: ' + $_.Exception.Message }
    W ('  diag-block-fresh=' + $freshV)
    if ($freshNote) { W ('  diag-block-fresh-note=' + $freshNote) }
    $present = 0
    $missing = @()
    foreach ($n in $Keys) {
      $v = (& reg.exe query $k /v $n 2>$null | Where-Object { $_ -match 'REG_' })
      if ($v) { $present++; W ('  ' + $v.Trim()) } else { $missing += $n; W ('  ' + $n + ' = NA') }
    }
    W ('  采集清单: ' + $Keys.Count + ' 项 → 存在 ' + $present + ' 项，缺失 ' + $missing.Count + ' 项' + $(if ($missing.Count -gt 0) { ' [' + ($missing -join ',') + ']' } else { '' }))
  } finally { & reg.exe unload 'HKLM\RB' 2>&1 | Out-Null }
  # ★2026-12-09：除了 wr.log，还把 C:\stfs 下所有 *.log 都抓出来（服务链证据：alive.log / svc*.log）
  $sd = Join-Path $root 'stfs'
  if (Test-Path -LiteralPath $sd) {
    W '--- C:\stfs 目录（log/cmd）'
    Get-ChildItem -LiteralPath $sd -File | Where-Object { $_.Extension -in @('.log','.cmd','.txt') } | Sort-Object Name | ForEach-Object { W ('  ' + $_.Name + '  ' + $_.Length + ' B  ' + $_.LastWriteTime.ToString('HH:mm:ss') + '  ' + (FH $_.FullName)) }   # task-71：列表也带内容指纹
  }
  # ★2026-12-09（Lead 批）：不止记「有文件」，还要记「文件说什么」——壳的心跳/子进程 tick 就在这里
  foreach ($n in @('shell_boot.log','svc.log','alive2.log','alive.log','hb.log','hb3.log','hb4b.log','p3.log','p5.log','p6.log','p7.log','p8.log','p9.log','p10.log','p11.log','p12.log','p13.log','p14.log','diagclear.log')) {
    $p3 = Join-Path $sd $n
    if (Test-Path -LiteralPath $p3) { W ('--- ' + $n + ' (' + (Get-Item -LiteralPath $p3).Length + ' B)'); $ln = @(Get-Content -LiteralPath $p3)
    W ('  [行数=' + $ln.Count + '；下为头 3 + 尾 25]')
    ($ln | Select-Object -First 3) | ForEach-Object { W ('  | ' + $_) }
    if ($ln.Count -gt 3) { ($ln | Select-Object -Last 25) | ForEach-Object { W ('  | ' + $_) } }
  }
  }
  $w = Join-Path $root 'stfs\wr.log'
  if (Test-Path -LiteralPath $w) { W ('--- wr.log ' + (Get-Item -LiteralPath $w).Length + ' B'); (Get-Content -LiteralPath $w) | ForEach-Object { W ('  ' + $_) } } else { W '--- wr.log 不存在' }
  foreach ($n in 1..4) { foreach ($suf in @('r.txt','s.txt')) { $f = Join-Path $root ('stfs\o_' + $n + $suf); if (Test-Path -LiteralPath $f) { W ('--- o_' + $n + $suf); (Get-Content -LiteralPath $f) | Select-Object -First 6 | ForEach-Object { W ('  ' + $_) } } } }
} catch { W ('PROBE ERR ' + $_.Exception.Message) } finally { Dismount-DiskImage -ImagePath $img -ErrorAction SilentlyContinue | Out-Null }
}   # ★2026-12-14：pull 块结束
# ★2026-12-14（E6）wr_load.log 来源标注（**每轮都写**）：
#   三路证据能分就分，分不了就写「来源未证」——
#     ① 基础镜像里本来就有：wr-load-log-base=...（装件阶段读的）；
#     ② 本轮 overlay 挂载读到：src=overlay-mount（-DoPull 才可能）；
#     ③ 负载自己 HTTP POST 到 18080 落盘：src=http-upload（read1m 走这条，serve-reports\up_*.bin）。
if (-not $wrLoadLine) {
  $line6 = 'wr-load-log=MISSING src=未证'
  try {
    $ups = @(Get-ChildItem 'F:\Workspace\_t1tmp\serve-reports' -Filter 'up_wr_load*.bin' -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -ge $tRound0 })
    if ($ups.Count -gt 0) {
      $u = $ups | Sort-Object LastWriteTime -Descending | Select-Object -First 1
      $line6 = 'wr-load-log=' + (FH $u.FullName) + ' src=http-upload（本轮产生 ' + $u.Name + '）'   # task-71：内容指纹
    }
  } catch { }
  if ($line6 -eq 'wr-load-log=MISSING src=未证') {
    $line6 += '（本轮没开 -DoPull、也没有 HTTP 上传 ⇒ 客机写没写看不见；base=' + $wrBaseSize + '）'
  }
  $wrLoadLine = $line6
}
W ('  ' + $wrLoadLine)
if ($wrBaseSize -eq 'NOT-CHECKED') { W '  wr-load-log-base=NOT-CHECKED（本轮没装件：-Driver 为空 ⇒ 没挂基础镜像，读不到）' }
else { W ('  wr-load-log-base=' + $wrBaseSize + '（基础镜像里的值；本轮写的见上一行）') }
# ★2026-12-14（E3）：本轮自己的 qemu 若还活着（异常路径），只杀它自己 —— 绝不按名字一锅端。
if ($qp -and -not $qp.HasExited) {
  try { $qp.Kill(); W ('  cleanup-own qemu pid=' + $qp.Id + ' killed（轮末仍存活）') } catch { W ('  cleanup-own qemu pid=' + $qp.Id + ' kill FAILED: ' + $_.Exception.Message) }
}
# ★2026-12-14（E1）兜底：正常路径已在杀机后写过；这里只防「起机块抛异常导致漏写」。
Write-SerialHang
# ★2026-12-14（WP1-1.2）**FsdBuild 闸门** —— 今晚唯一可信的「跑的是不是新代码」自证。
#   取值来源**只认客机 HTTP 自证**：hostsrv\up\diag.txt（客机自己 dump 的 StFSDiag 整键）。
#   **不认** report.txt 的注册表段：那段来自 overlay hive，可能是 SYSTEM.LOG 重放的化石值（见 1.3）。
#   阈值参数化在 -FsdBuildMin（默认 899），本文件里只此一处。
#   判读：< 阈值 ⇒ round-verdict=INVALID，并明说「这一轮的键不可用于判据」；
#         拿不到本轮的 diag.txt ⇒ UNKNOWN（**不猜**），同样不许当证据。
$fsdBuild = $null
$fsdSrc = 'none'
try {
  if ($ProbeOnly) { $fsdSrc = 'ProbeOnly（没起机，本来就不会有本轮 diag）' }
  else {
    # 判据改口（2026-12-14）：FsdBuild 改读 POINT0（up\diag0.txt），POINT1 只作兜底。
    #   POINT0 在负载之前上传（模板第一段），挂死轮也拿得到；POINT1 在负载之后，
    #   实测已变成化石/空文件（up\diag.txt 只有 38 B，内容是「系统找不到指定的注册表项或值」）
    #   ⇒ 旧代码报 fsd-build=NA src=diag.txt-STALE，把一轮健康 927 轮判成 UNKNOWN（mb927s 09:47）；
    #   同一轮 POINT0 里就有 FsdBuild=0x39f=927。两个候选都要「本轮产生」才算数，POINT0 优先。
    $fsdCands = @(
      [pscustomobject]@{ Path = 'F:\Workspace\_t1tmp\hostsrv\up\diag0.txt'; Tag = 'POINT0-http-diag0' },
      [pscustomobject]@{ Path = 'F:\Workspace\_t1tmp\hostsrv\up\diag.txt'; Tag = 'POINT1-http-diag1' }
    )
    foreach ($c in $fsdCands) {
      if ($null -ne $fsdBuild) { break }
      if (-not (Test-Path -LiteralPath $c.Path)) { $fsdSrc = $c.Tag + '-missing'; continue }
      $ci = Get-Item -LiteralPath $c.Path
      if ($ci.LastWriteTime -lt $tRound0) {
        $fsdSrc = $c.Tag + '-STALE（mtime=' + $ci.LastWriteTime.ToString('HH:mm:ss') + ' 早于本轮起点 ' + $tRound0.ToString('HH:mm:ss') + '）'
        continue
      }
      $hit = @(Select-String -LiteralPath $c.Path -Pattern '^\s*FsdBuild\s+REG_DWORD\s+0x([0-9a-fA-F]+)' -ErrorAction SilentlyContinue | Select-Object -First 1)
      if ($hit.Count -eq 0) { $fsdSrc = $c.Tag + '-无 FsdBuild 行'; continue }
      if ($hit[0].Line -match '0x([0-9a-fA-F]+)') { $fsdBuild = [Convert]::ToInt64($Matches[1], 16) }
      $fsdSrc = $c.Tag + '（mtime=' + $ci.LastWriteTime.ToString('HH:mm:ss') + '）'
    }
  }
} catch { $fsdSrc = 'ERR ' + $_.Exception.Message }
W ('  fsd-build=' + $(if ($null -eq $fsdBuild) { 'NA' } else { $fsdBuild }) + ' min=' + $FsdBuildMin + ' src=' + $fsdSrc)
# ★2026-12-14（闸门 3）**挂载判据改口：不再要 Mounted=1**。
#   实测（mount-bisect / dcap2 / a1v925）：成功轮里 Mounted 也是 0 —— 它只反映 MountVol IRP 那条路
#   （MountVolRc=0xc000014f 在成功轮里同样失败），最后一次写赢就把 1 覆盖成 0。
#   ⇒ 判据改成 del3 日志里的 DEL3-vol-ready waited=Ns free_bytes=...：那是负载自己
#   「D: 真的能访问了」的第一手证据；Mounted 是驱动的瞬时值，两者不能互相替代。
#   取数顺序：up\del3_log.txt（负载自己 POST 的完整日志）> up\wr_load.log（模板最后一段推的）
#            > 本轮 overlay 挂载读到的 runtime-log-wr_load.log（-DoPull 才可能）。三路都要「本轮产生」。
$mountReady = $null; $mountWaited = 'NA'; $mountFree = 'NA'; $mountSrc = 'none'
try {
  if ($ProbeOnly) { $mountSrc = 'ProbeOnly（没起机）' }
  else {
    $upDir = 'F:\Workspace\_t1tmp\hostsrv\up'
    $mCands = @()
    foreach ($n in @('del3_log.txt','wr_load.log')) {
      $f = Join-Path $upDir $n
      if (Test-Path -LiteralPath $f) {
        $fi = Get-Item -LiteralPath $f
        if ($fi.LastWriteTime -ge $tRound0) { $mCands += [pscustomobject]@{ Path = $f; Tag = 'http-upload(' + $n + ')'; Mtime = $fi.LastWriteTime } }
      }
    }
    $rl = Join-Path $out 'runtime-log-wr_load.log'
    if (Test-Path -LiteralPath $rl) { $mCands += [pscustomobject]@{ Path = $rl; Tag = 'overlay-mount(wr_load.log)'; Mtime = (Get-Item -LiteralPath $rl).LastWriteTime } }
    if ($mCands.Count -eq 0) { $mountSrc = 'no-fresh-log（up\del3_log.txt 与 up\wr_load.log 都不是本轮写的）' }
    else {
      $mc = $mCands | Sort-Object Mtime -Descending | Select-Object -First 1
      $mhit = @(Select-String -LiteralPath $mc.Path -Pattern 'DEL3-vol-ready\s+waited=(\d+)s\s+free_bytes=(\d+)' -ErrorAction SilentlyContinue | Select-Object -First 1)
      if ($mhit.Count -eq 0) { $mountSrc = 'log 里没有 DEL3-vol-ready（' + $mc.Tag + '）' }
      else {
        if ($mhit[0].Line -match 'waited=(\d+)s free_bytes=(\d+)') { $mountWaited = $Matches[1]; $mountFree = $Matches[2] }
        $mountReady = $true
        $mountSrc = $mc.Tag + ' mtime=' + $mc.Mtime.ToString('HH:mm:ss')
      }
    }
  }
} catch { $mountSrc = 'ERR ' + $_.Exception.Message }
W ('  mount-criterion=' + $(if ($mountReady) { 'DEL3-vol-ready waited=' + $mountWaited + 's free_bytes=' + $mountFree } else { 'MISSING' }) + ' src=' + $mountSrc)
W '  mount-criterion-note=Mounted=0 不是失败判据（只反映 MountVol IRP；实测成功轮里也是 0）—— 判据是上面这行'
# ★2026-12-14（闸门 3）**轮末判据合成**：三个条件同时成立才叫 OK，缺哪个就明说是哪个。
#   ① FsdBuild >= -FsdBuildMin（自证跑的是新代码；读 POINT0）
#   ② 串口尾部没有 KD 环（serial-hang=0 且 kd240=0；看轮末，不看 60 s 采样）
#   ③ del3 日志出现 DEL3-vol-ready（卷真的就绪了；不是 Mounted=1）
# ★task-72：这一步没跑就**显式声明**跳过 —— 不许「没跑就等于没发生」（读端要能算 steps+skipped==total）
if (-not $script:StepDone.ContainsKey('boot')) { Skip 'boot'; Skip 'wait'; Skip 'kill' }
if (-not $script:StepDone.ContainsKey('pull')) { Skip 'pull' }
Step 'verdict'
$okFsd = ($null -ne $fsdBuild -and $fsdBuild -ge $FsdBuildMin)
$okMnt = ($mountReady -eq $true)
if ($ProbeOnly) {
  W '  round-verdict=PROBE-ONLY（没起机：闸门自检轮，不产生判据）'
} elseif ($null -ne $fsdBuild -and -not $okFsd) {
  W ('  round-verdict=INVALID（FsdBuild=' + $fsdBuild + ' < ' + $FsdBuildMin + '）')
  W '  ！！！！ 本轮客机跑的是旧驱动：这一轮的键不可用于判据（report 里其它键值一律不得当证据）！！！！'
} elseif ($script:serialHangVal -eq '1') {
  W ('  round-verdict=HANG（serial-hang=1 kd240=' + $script:kd240Val + '）⇒ 内核卡在 KD 环，本轮不可用')
} elseif (-not $okFsd) {
  W ('  round-verdict=UNKNOWN（没拿到本轮的 FsdBuild：' + $fsdSrc + '）⇒ 本轮不能自证跑的是新代码，键不可用于判据')
} elseif (-not $okMnt) {
  W ('  round-verdict=NO-MOUNT（没看到 DEL3-vol-ready：' + $mountSrc + '）⇒ 卷没就绪，判据①不成立')
} else {
  W ('  round-verdict=OK（FsdBuild=' + $fsdBuild + ' serial-hang=0 kd240=0 DEL3-vol-ready waited=' + $mountWaited + 's free_bytes=' + $mountFree + '）')
}
# ★2026-12-14（WP1-1.1）**可选的 nbd 对拍**（Lead 首选方案，本机默认跑不了）：
#   为什么默认关：WSL 里 `modprobe nbd` 要 root，而 `sudo -n` 在本机要密码 ⇒ 非交互会卡住等人敲密码。
#   有人在场、愿意敲一次密码时加 -NbdCrossCheck：调用同目录 nbd-image-sys.sh 拿 nbd+ntfscat 的第三方读数，
#   与 windrv 值对拍。只读 attach（--read-only），脚本自己 trap 里 detach，不 pkill 别人的 qemu-nbd。
if ($NbdCrossCheck) {
  try {
    $shLocal = Join-Path $PSScriptRoot 'nbd-image-sys.sh'
    if (-not (Test-Path -LiteralPath $shLocal)) { $shLocal = 'F:\Workspace\_t1tmp\nbd-image-sys.sh' }
    $wslImg = '/mnt/' + $Base.Substring(0, 1).ToLower() + ($Base.Substring(2).Replace('\', '/'))
    $wslSh = '/mnt/' + $shLocal.Substring(0, 1).ToLower() + ($shLocal.Substring(2).Replace('\', '/'))
    $nb = & wsl.exe -d Ubuntu -- bash $wslSh $wslImg 2>&1
    $nbLine = (@($nb) -join ' ').Trim()
    W ('  image-sys-nbd=' + $nbLine)
    if ($nbLine -match 'nbd sha256=([0-9a-fA-F]{64})') {
      W ('  image-sys-nbd-vs-windrv=' + $(if ($imgSysSha -and $imgSysSha -eq $Matches[1].ToLower()) { 'MATCH' } else { 'DIFF' }))
    }
  } catch { W ('  image-sys-nbd=ERR ' + $_.Exception.Message) }
}
# ★轮末清理（Lead 21:24：每轮结束删覆盖层与转换产物，只留 report）
foreach ($f in @('ov.qcow2','guest.vhdx','guest2.vhdx')) { $p2 = Join-Path $out $f; if (Test-Path $p2) { Remove-Item $p2 -Force -ErrorAction SilentlyContinue } }
W ('  cleanup done, free_space_gb=' + [math]::Round((Get-PSDrive F).Free / 1GB, 1))
W ('==== round ' + $Round + ' end ' + (Get-Date -Format 'HH:mm:ss'))
Watch 0      # ★task-72：自证末行（缺它 ⇒ 读端判 INCOMPLETE，不得当证据）
