# verify/driver_crash_e2e_agent.ps1 -- 判据④ 的设备级中断注入探针（客机侧）
#
# 谁运行我：已烘焙的 boot_e2e.cmd 每次开机去取 /drv-e2e/drv_e2e_agent.ps1 并执行。
#           宿主 verify/driver_crash_e2e.py 的 stage() 把**本文件**按那个名字发出去，
#           所以客机侧一个字都不用改：同一条取件通道、同一个 /report/ 上报端口。
#           （这就是"复用上报通道、不新建第二套服务"：客机上没有第二个监听者。）
# 我做什么：找到宿主挂进来的测试盘（virtio-blk serial = STFSCRASH），然后循环
#           写 1 MiB 确定性载荷 -> 关闭句柄前 FlushFileBuffers -> 成功才 ack。
# 我不做什么：不判定、不自证。盘的绿/红全部由宿主直读**裸介质镜像**得出
#           （tools/build/stfs_use.exe --image ... --start-lba ...）。
#           我上报的 sha256 只用来做"口径一致性"闸门，不当判据。
#
# ack 的定义（判据的唯一口径，改这里等于改判据）：
#   只有 WriteFile 成功 **且** FlushFileBuffers 返回成功之后，才发 crash-ack-<seq>。
#   写完还没 flush 的、flush 抛异常的、flush 后被杀掉没来得及上报的，一律**不算 ack**
#   —— 那些数据本来就允许丢，把它们算成 ack 会冤枉实现。
#
# 载荷公式必须与宿主 verify/driver_crash_e2e.py 的 payload() **一致**：
#   block[i] = (i*37 + seq*101 + 13) & 0xFF，块长 64，按块铺满 n 字节。
#   宿主用同一公式自己算期望 sha256，所以我不需要被信任。
$ErrorActionPreference = 'Continue'
$OutputEncoding = [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)
try { [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 } catch { }

$script:AGENT_PORT = 18080
if ($env:STFS_AGENT_PORT -and ($env:STFS_AGENT_PORT -match '^[0-9]+$')) {
  $script:AGENT_PORT = [int]$env:STFS_AGENT_PORT
}
# 宿主基址**不写死**（票 #9，2026-12-09）：候选由宿主侧 verify/e2e_bind.py 的 guest_bases()
# 枚举（10.0.2.2 + 宿主各网卡 IPv4），driver_crash_e2e.py 的 stage() 把那张表**注入到下面这一行**
# 再送给客机 ⇒ 换一台宿主（vmnet 网段不是 192.168.29.x）也不用改客机脚本、不用重烘焙。
# 下面这行只是**没被注入时的兜底**（旧行为：QEMU 10.0.2.2 / vmnet8 默认宿主 192.168.29.1），不是口径。
# 追加通道：$DIR\hosts.txt（一行一个 http://ip，与写版 agent 同一 ABI）里多出来的地址会去重追加。
$script:HOST_BASES = @('10.0.2.2', '192.168.29.1')
$script:CURL = Join-Path $env:SystemRoot 'System32\curl.exe'
$script:HOST_URL = ''
$H = ''
$DIR = 'C:\stfs'
if (-not (Test-Path -LiteralPath $DIR)) {
  try { New-Item -ItemType Directory -Path $DIR -Force | Out-Null } catch { }
}
# ---- 候选基址的追加通道（票 #9）：宿主投递的 hosts.txt（一行一个 http://ip）----
# 为什么还要这条：注入靠宿主 stage()，但这份 agent 也可能是被**别处**（手工 / 旧装置）送进客机的，
# 那时没有注入；客机至少要能读宿主投递过的清单。读不到就保持默认表 —— 不许把候选变成空集
#（空集的表现是「一条都不发」，与「没起来」分不清）。
try {
  $hbFile = Join-Path $DIR 'hosts.txt'
  if (Test-Path -LiteralPath $hbFile) {
    foreach ($ln in @(Get-Content -LiteralPath $hbFile -ErrorAction SilentlyContinue)) {
      $b = ([string]$ln).Trim().TrimEnd('/')
      if (-not $b) { continue }
      if ($b -match '^[A-Za-z]+://') { $b = $b.Substring($b.IndexOf('//') + 2) }
      if ($b -and ($script:HOST_BASES -notcontains $b)) { $script:HOST_BASES += $b }
    }
  }
} catch { }

$LOG = Join-Path $DIR 'crash.log'
$script:mutex = $null

function W([string]$m) {
  try {
    ((Get-Date).ToString('HH:mm:ss') + ' pid=' + $PID + ' ' + $m) |
      Out-File -FilePath $LOG -Append -Encoding utf8
  } catch { }
}

# ★2026-12-09（票 #9 同案）：这里原来写的是 "$env:SystemRootSystem32curl.exe"（少一个反斜杠）。
# 实测（Windows PowerShell 5.1.26100）：$env: 后面整段被当成**环境变量名** SystemRootSystem32curl
# ⇒ 名字不存在 ⇒ 整个表达式只剩 ".exe"（长度 4），& 它必抛 CommandNotFoundException，被 catch 吞掉
# ⇒ 本函数**永远返回空**、HOST_URL 回落到 HOST_BASES[0]。VMware 底座上就是「取件成、上报全废」的现场。
# 现在路径只拼一次（$script:CURL），探活结果如实返回：同一台宿主的真实监听上，旧写法 RESOLVED=[]
# 新写法 RESOLVED=[http://127.0.0.1:<port>]（探针两次都在 18555 端口的临时服务上跑过）。
function ResolveHostBase {
  # 用**取件 URL**探活（那份 agent 一定在服务端），不用 flags.txt（它可能是可选的）。
  # -sf：HTTP 4xx/5xx 也返回非 0，避免"连上了但没东西"被当成通。
  foreach ($b in $script:HOST_BASES) {
    $u = 'http://' + $b + ':' + [string]$script:AGENT_PORT
    try {
      $null = & $script:CURL -sf -o NUL -m 5 ($u + '/drv-e2e/drv_e2e_agent.ps1')
      if ($LASTEXITCODE -eq 0) { return $u }
    } catch { }
  }
  return ''
}

function Post([string]$name, [string]$body) {
  # 上报走与写版 agent 完全相同的通道：curl POST /drv-e2e/report/<name>。
  # 体用**无 BOM** 的 UTF-8 落临时文件：带 BOM 时宿主 json 解析会失败（口径要一致）。
  try {
    $f = Join-Path $DIR 'crash-post.txt'
    [IO.File]::WriteAllText($f, $body, (New-Object Text.UTF8Encoding($false)))
    $cargs = @('-s', '-m', '20', '-X', 'POST', '--data-binary', ('@' + $f),
               ($H + '/report/' + $name))
    $null = & $script:CURL @cargs
  } catch {
    W ('post fail ' + $name + ': ' + $_.Exception.Message)
  }
}

function ShaBytes([byte[]]$buf) {
  $sha = [Security.Cryptography.SHA256]::Create()
  try {
    return [BitConverter]::ToString($sha.ComputeHash($buf)).Replace('-', '').ToLower()
  } finally {
    $sha.Dispose()
  }
}

function Payload([int]$seq, [int]$n) {
  # 与宿主 payload() 同式：64 B 块，block[i] = (i*37 + seq*101 + 13) & 0xFF，铺满 n B。
  # 用 Array.Copy 铺块（16384 次）而不是逐字节写 1 MiB（那在 5.1 上要几十秒）。
  $blk = New-Object byte[] 64
  for ($i = 0; $i -lt 64; $i++) {
    $blk[$i] = [byte]((($i * 37) + ($seq * 101) + 13) -band 255)
  }
  $buf = New-Object byte[] $n
  $off = 0
  while ($off -lt $n) {
    $take = [Math]::Min(64, $n - $off)
    [Array]::Copy($blk, 0, $buf, $off, $take)
    $off += $take
  }
  return $buf
}

function FetchFlags {
  $out = @{ round = 1; bytes = 1048576; letter = ''; iters = 0; serial = 'STFSCRASH' }
  try {
    $txt = [string](& "$env:SystemRoot\System32\curl.exe" -s -m 10 ($H + '/flags.txt'))
    if ($txt -match 'crash_round=([0-9]+)') { $out.round = [int]$Matches[1] }
    if ($txt -match 'crash_bytes=([0-9]+)') { $out.bytes = [int]$Matches[1] }
    if ($txt -match 'crash_letter=([A-Za-z]:?)') { $out.letter = $Matches[1] }
    if ($txt -match 'crash_iters=([0-9]+)') { $out.iters = [int]$Matches[1] }
    if ($txt -match 'crash_serial=([A-Za-z0-9_-]+)') { $out.serial = $Matches[1] }
    W ('flags: ' + ($txt -replace "[\r\n]+", ' | '))
  } catch {
    W ('flags fetch fail: ' + $_.Exception.Message)
  }
  return $out
}

function ResolveVolume([hashtable]$flags) {
  # 找介质：优先用宿主给的盘符；否则按 serial 找盘再找分区；最后按文件系统名兜底。
  # 每种方式都把"命中方式"报回宿主，装置接错卷时能一眼看出来（那会记未测到，不判实现红）。
  if ($flags.letter -and (Test-Path -LiteralPath ($flags.letter + '\'))) {
    return @{ letter = $flags.letter.TrimEnd(':'); how = 'flags-letter' }
  }
  try {
    $disk = Get-Disk -ErrorAction Stop |
      Where-Object { $_.SerialNumber -and ($_.SerialNumber -match $flags.serial) } |
      Select-Object -First 1
    if ($null -ne $disk) {
      $part = Get-Partition -DiskNumber $disk.Number -ErrorAction Stop |
        Where-Object { $_.DriveLetter } | Select-Object -First 1
      if ($null -ne $part) {
        return @{ letter = [string]$part.DriveLetter; how = ('serial:' + $disk.Number) }
      }
    }
  } catch {
    W ('serial lookup fail: ' + $_.Exception.Message)
  }
  try {
    $vol = Get-Volume -ErrorAction Stop |
      Where-Object { $_.DriveLetter -and $_.FileSystem -and ($_.FileSystem -match '^StFS') } |
      Select-Object -First 1
    if ($null -ne $vol) { return @{ letter = [string]$vol.DriveLetter; how = 'fs-name' } }
  } catch {
    W ('volume lookup fail: ' + $_.Exception.Message)
  }
  return @{ letter = ''; how = 'none' }
}

# ---- 单实例：计划任务每 3 分钟也会 fire，重复实例会把同一 seq 写两遍 ----
try {
  $script:mutex = New-Object Threading.Mutex($false, 'Global\StFSCrashE2E')
  if (-not $script:mutex.WaitOne(0)) { W 'another instance holds mutex, exit'; exit 0 }
} catch {
  W ('mutex fail (continue): ' + $_.Exception.Message)
}

$script:HOST_URL = ResolveHostBase
if (-not $script:HOST_URL) {
  # 如实报「试过哪些」（票 #9）：空返回值不许静默变成"什么都没发生"。
  $tried = @($script:HOST_BASES | ForEach-Object { 'http://' + $_ + ':' + [string]$script:AGENT_PORT })
  W ('no host base reachable: tried ' + ($tried -join ' , ') + ' (fallback=first)')
  $script:HOST_URL = 'http://' + $script:HOST_BASES[0] + ':' + [string]$script:AGENT_PORT
} else {
  W ('host base = ' + $script:HOST_URL)
}
$H = $script:HOST_URL + '/drv-e2e'
function Get-DrvInfo {
  # 客机实际装的是哪版驱动：以**服务登记的 ImagePath** 为准（而不是猜 System32\drivers\stfs.sys），
  # 取文件 sha256 + 长度；宿主拿它与当轮产物比，不一致 ⇒ 整轮读数作废（VOID）。
  $ip = ''
  $start = $null
  try {
    $k = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\stfs' -ErrorAction Stop
    $ip = [string]$k.ImagePath
    $start = $k.Start
  } catch { }
  $p = $ip
  if ([string]::IsNullOrWhiteSpace($p)) {
    $p = Join-Path $env:SystemRoot 'System32\drivers\stfs.sys'
  } else {
    $p = $p.Trim()
    $p = $p -replace '^\\\?\?\\', ''
    $p = $p -replace '^\\SystemRoot\\', ($env:SystemRoot + '\')
    $p = $p -replace '^SystemRoot\\', ($env:SystemRoot + '\')
    if ($p -notmatch '^[A-Za-z]:') { $p = Join-Path $env:SystemRoot $p }
  }
  $len = $null
  $sha = ''
  if (Test-Path -LiteralPath $p) {
    $fi = Get-Item -LiteralPath $p
    $len = [long]$fi.Length
    $sha = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower()
  }
  # ★task-23（2026-12-16）：**构建凭据**。读的是映像文件里的内嵌串（构建期常量，
  #   drvbuild 传 -DSTFS_WIN_BUILD_PROOF_W），**不是** StFSDiag\FsdBuild / BuildProof 键 ——
  #   键跨启动持久、旧驱动关机时还会再刷一次（本轮现场：跑 b1002，键读到 969）。
  #   形状 b<build_id>-<16 hex>；UTF-16LE 两种对齐都试（见 verify/check_build_proof.py 同口径）。
  $proof = ''
  $proofAll = @()
  if ($sha) {
    try {
      $bytes = [IO.File]::ReadAllBytes($p)
      foreach ($off in @(0, 1)) {
        $n = $bytes.Length - $off
        if ($n -le 1) { continue }
        $txt = [Text.Encoding]::Unicode.GetString($bytes, $off, $n - ($n % 2))
        foreach ($m in [regex]::Matches($txt, 'b[0-9]+-[0-9a-f]{16}')) {
          if ($proofAll -notcontains $m.Value) { $proofAll += [string]$m.Value }
        }
      }
      if ($proofAll.Count -gt 0) { $proof = [string]$proofAll[0] }
    } catch { W ('proof scan fail: ' + $_.Exception.Message) }
  }
  $proofKey = ''
  $proofKeyRc = 'absent'
  try {
    $dk = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\StFSDiag' -Name BuildProof -ErrorAction Stop
    if ($null -ne $dk.BuildProof) { $proofKey = [string]$dk.BuildProof; $proofKeyRc = 'present' }
  } catch { }
  $bid = $null
  if ($proof -match '^b([0-9]+)-') { $bid = [int]$Matches[1] }
  W ('build proof file=' + $proof + ' key=' + $proofKey + '(' + $proofKeyRc + ') build_id=' + [string]$bid)
  [pscustomobject]@{ image_path = $ip; path = $p; len = $len; sha = $sha; start = $start;
                     exists = [bool]$sha;
                     build_proof = $proof; build_proof_src = 'file-tag';
                     build_proof_all = $proofAll; build_proof_key = $proofKey;
                     build_id = $bid }
}
$script:DRV = Get-DrvInfo
$script:DRVJSON = ',"installed_drv":' + ($script:DRV | ConvertTo-Json -Compress)
W ('drv path=' + $script:DRV.path + ' len=' + $script:DRV.len + ' sha=' + $script:DRV.sha)


W 'crash agent start'
$flags = FetchFlags
$vol = ResolveVolume $flags
if (-not $vol.letter) {
  # 接不上卷就不写：静默空等会让宿主把"没 ack"错读成"实现丢数据"
  Post 'crash-state' ('{"round":' + $flags.round + ',"phase":"no-volume","letter":"","volume_bytes":0' + $script:DRVJSON + '}')
  W 'no target volume; abort'
  exit 0
}
$ROOT = $vol.letter + ':\'
$vbytes = 0
$vlabel = ''
$vfs = ''
try {
  $v = Get-Volume -DriveLetter $vol.letter -ErrorAction Stop
  $vbytes = [long]$v.Size
  $vlabel = [string]$v.FileSystemLabel
  $vfs = [string]$v.FileSystem
} catch {
  W ('volume info fail: ' + $_.Exception.Message)
}
W ('target ' + $ROOT + ' how=' + $vol.how + ' bytes=' + $vbytes)
Post 'crash-state' ('{"round":' + $flags.round + ',"phase":"ready","letter":"' + $vol.letter +
  '","how":"' + $vol.how + '","volume_bytes":' + $vbytes + ',"label":"' + $vlabel +
  '","file_system":"' + $vfs + '","payload_bytes":' + $flags.bytes + $script:DRVJSON + '}')

$seq = 1
$posted = 0
while ($true) {
  $name = 'crash_f' + $seq.ToString('00000')
  $path = Join-Path $ROOT $name
  $buf = Payload $seq $flags.bytes
  $sha = ShaBytes $buf
  # ① 先报"我要写这个"：宿主据此知道哪些条目属于**未 ack**（那些丢了也不算失败）
  Post ('crash-attempt-' + $seq) ('{"round":' + $flags.round + ',"seq":' + $seq +
    ',"name":"' + $name + '","bytes":' + $flags.bytes + ',"sha256":"' + $sha + '"' + $script:DRVJSON + '}')
  $err = ''
  $flushed = $false
  $fs = $null
  try {
    $fs = [IO.FileStream]::new($path, [IO.FileMode]::Create, [IO.FileAccess]::Write,
                               [IO.FileShare]::None)
    $fs.Write($buf, 0, $buf.Length)
    # ② FlushFileBuffers：这一句返回成功才代表"数据已交给设备"。
    #    判据就是"这句返回之后被杀，数据必须还在"，所以 ack 必须紧跟这句。
    $fs.Flush($true)
    $flushed = $true
  } catch {
    $err = $_.Exception.Message
  }
  if ($flushed) {
    # ③ 只在 flush 返回成功之后 ack（这就是判据里的"已 ack"）
    Post ('crash-ack-' + $seq) ('{"round":' + $flags.round + ',"seq":' + $seq +
      ',"name":"' + $name + '","bytes":' + $flags.bytes + ',"sha256":"' + $sha +
      '","flush_api":"FlushFileBuffers"' + $script:DRVJSON + '}')
    $posted++
    if (($posted % 8) -eq 0) { W ('acked ' + $posted + ' (seq=' + $seq + ')') }
  } else {
    W ('write/flush fail seq=' + $seq + ': ' + $err)
    Post 'crash-state' ('{"round":' + $flags.round + ',"phase":"write-error","seq":' + $seq +
      ',"error":"' + ($err -replace '[\\"\r\n]', ' ') + '"' + $script:DRVJSON + '}')
    Start-Sleep -Milliseconds 500
  }
  if ($null -ne $fs) { try { $fs.Dispose() } catch { } }
  $seq++
  if ($flags.iters -gt 0 -and $seq -gt $flags.iters) { W ('done iters=' + $flags.iters); break }
}
W 'crash agent exit'
exit 0
