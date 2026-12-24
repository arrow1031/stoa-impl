# FAST-ROUND：把 StFS Windows 驱动的真机验证轮次压短

> 作者：fast-vm　｜　状态：**WIP**
> 已落定：耗时分解（实测）、WHPX **否决**（实测两次崩溃，§2）、两个显式开关、3 个编排侧 bug 修复。
> 未落定：TCG 快速轮的**整轮墙钟**（§6 的 "≈40 min 量级" 是可算项的减法，不是测出来的）。
> 纪律底线：**任何加速都不许改变"读到的值是否可信"**。本文每个数字都标了来源；
> 没有实测的一律写"待测"，不写"应该会快"。

---

## 1. 现状耗时分解（实测，不是估算）

基线：**r217**，TCG，产物 `drv-out-j143`，**整轮 55.3 min**（14:13:40 → 15:08:58）。
分解用的是报告目录里各产物的文件创建/修改时间（`stat` 的 birth/mtime），不是读日志猜：

| 段 | 起止 | 耗时 | 占比 |
|---|---|---:|---:|
| 宿主造介质（use_e2e → expect.json + medium.img/vhd） | 14:13:40 → 14:13:54 | **0.3 min** | 1% |
| VM 启动 → 客机首个取件产物落地 | 14:14:01 → 14:19:43 | **5.7 min** | 10% |
| p1..p7（取 job.txt、verifier 基座、取件含 152 MB medium、负对照①②） | → 14:46:29（p8 pre-attach） | **26.8 min** | 48% |
| p8 尾 + p9 + p10（含两段 90×5 s 轮询） | → 15:08:35 | **22.1 min** | 40% |
| 收尾判定 + 报告落盘 | → 15:08:58 | 0.4 min | 1% |

稳定复现：r216 = 57.2 min、r217 = 55.3 min（同一构建族，阶段结构一致）。

### 1.1 那 22.1 分钟里有一段是**纯睡**

`verify/driver_e2e_agent.ps1` 两处写死 `for ($i = 0; $i -lt 90; $i++) { ...; Start-Sleep -Seconds 5 }`：

* p8 mounted 轮询（`$i % 6` 打 `p8 poll`）：挂不上时跑满 **90 × 5 s = 7.5 min**
* p9 MountFail 轮询（打 `p9 poll`）：同理 **7.5 min**

⇒ **15 分钟 = 27% 的整轮**，而且 **不随加速器变快**：实测 WHPX 跑着的时候
`qemu-system-x86_64` 只占 **0.04 核**（`Get-Process` 两次采样差），因为它就是在 `Start-Sleep`。

这是"换掉 TCG 之后下一步该动的东西"，也是 `--mount-poll-budget` 的由来（§3.1）。

---

## 2. 硬件加速 WHPX：**能起来，但跑不完一轮 —— 结论是不用**（本轮最重要的一条）

先给结论：**WHPX 在这台宿主上不可用于 30~55 分钟的真机轮次。**
它能起 VM、能进桌面、甚至在 9 分钟时看起来一切正常，然后在第 6~17 分钟之间**自己死掉**，
死法是客机复位/冻结 —— 而这个死法**看起来极像"驱动把客机搞挂了"**，所以它比慢更贵。

### 2.0 两次实测的崩溃现场（这不是驱动问题，两次都在 p8 之前）

| 轮次 | accel / cpu | 死在第几分钟 | 现场 | 判据 |
|---|---|---:|---|---|
| r221 | `whpx` / `max` | **≈6 min** | 客机日志停在 16:57:44（p3 取件中途，末行 `取件 claim.txt ok=True`）；stderr 反复 `failed to get xsave state: Resource temporarily unavailable` 后接 `WHPX: Unexpected VP exit code 4`；冻结后 qemu 只占 **0.002 核** | VM 停了 |
| r223_fast | `whpx` / `host` | **≈17 min** | 9 min 时还正常（223 次请求、`guests=9`、`POST /diag-boot-StFSDiagTraceMain`）；随后 `xsave` 错误 ×4、请求数冻结在 262、客机日志停在 17:21:51；**qemu 反过来占满 1.0 核**（在自旋不是在睡）；`screendump` ⇒ 640×480 黑屏 + `Guest has not initialized the display (yet)` | 客机已复位、卡在早期 |

⇒ **换 CPU 型号只是把 6 分钟拖到 17 分钟，没修掉它。** 根因指向宿主已经在跑
Hyper-V/VBS（`systeminfo` 报 "A hypervisor has been detected"）：WHPX 在嵌套虚拟化下存不住
XSAVE 状态 ⇒ VP 状态坏掉 ⇒ 客机复位。这条签名与历史 r106/r107 完全一致。

**所以 `--accel whpx` 不采纳。** 它确实省了开机时间（见 2.1），但代价是
"跑到一半整轮静默报废、且报废现场长得像驱动崩溃"——这正是"看起来绿其实是假的"。

### 2.1 可用性（40 s 冒烟这一层是通的）
```
$ qemu-system-x86_64.exe -accel help
Accelerators supported in QEMU binary:  tcg / whpx      ← 二进制支持
systeminfo: "A hypervisor has been detected" + VBS Status: Running
宿主：ASRock X670E / Ryzen 7 9700X 8C16T / 51 GB；QEMU 版本自带 whpx
```

40 s 冒烟（同一条 qemu 命令行，只换 `-accel`）：

| accel | -cpu | 40 s 后 | stderr | 走到哪 |
|---|---|---|---|---|
| whpx | `max` | 存活（rc=124） | 99 B，仅 `Ignoring request for interrupt vector 0` | OVMF → `starting Boot0002 "UEFI QEMU HARDDISK QM00001"` |
| tcg | 默认 | 存活（rc=124） | 0 B | 同样走到 Boot0002 |

**关键实测**：WHPX 轮里我 `screendump` 抓到了客机桌面（1280×800，SYSTEM 控制台 +
`C:\Windows\System32>`），VM 开机到桌面约 **3.0 min**，同基座 TCG 是 **5.7 min**。
⇒ 开机段大约**省 2.7 min**，且之后所有客机侧 PowerShell/diskpart/fsutil 都会跟着快。

### 2.2 如果将来要再试 WHPX，先验这三条
脚本**不需要改**：`--accel whpx --cpu max|host` 早就支持，启动失败会自动回退 tcg 并打 stderr 尾部。

1. **先跑 ≥20 分钟的空转/半载压测**，别用 40 s~240 s 的冒烟当"稳定"。我这次就是：
   冒烟 40 s 过、9 分钟还正常，**17 分钟复位**。短冒烟对这个故障没有判别力。
2. **判死不看 qemu 是否存活，看三样**：客机侧请求数是否还在涨（我这边冻结在 262）、
   客机日志 mtime 是否还在走、`screendump` 是否还有桌面。
3. **区分"在睡"和"在自旋"**：冻结那次 qemu 只占 0.002 核；复位那次占满 1.0 核。
   同一个"卡住"的表象，底下是两种不同的坏法。

### 2.3 什么时候值得再回来找它
只有当宿主**关掉 Hyper-V/VBS**（或换一台不嵌套的机器）时再试。
在那之前，把 WHPX 从候选里划掉 —— 否则每轮 17 分钟后分不清"驱动挂了"还是"加速器挂了"。

---

## 3. 已交付的两个显式开关（默认值不变 = 行为不变）

### 3.1 `--mount-poll-budget N`（默认 90）
把 p8/p9 两段轮询的次数从写死改成可传，**默认 90 与原来逐字相同**。

* 客机侧把**实际预算**和**实际用了几次**写进报告：
  `pos.mount_poll_budget` / `pos.mount_poll_used` / `neg3.poll_budget` / `neg3.poll_used`
* 为什么必须有 `used`：预算缩短时，没有它分不清"这次真的没挂上"和"预算用完了还没轮到"。
* 传值范围钳在 1..90（更大等于变慢；0 会让"挂不上"变成必然）。

用法：`--mount-poll-budget 24` ⇒ 每段最多 120 s，两段合计省 **~11 min**。
**门禁轮次不要传它**，用它跑的轮次报告里会带 `mount_poll_budget=24`，一眼能认出不是门禁轮。

### 3.2 `--no-medium`（默认关，且**不免费**）
客机取件里最大的一笔是 `medium.vhd` = 152 MB，走**模拟 e1000e**。

但 p8 里仍在用 `$MED` 做反例④取证（`PatchInPlace $MED 440` → `Hash $MED` →
`neg4.medium_sha_after_writes`），所以：

* 只允许与 `--phases p8` + `--no-attach` + `--second-disk` 同用，否则**直接报错拒绝**；
* 会丢掉 `pos.medium_sha` 与反例④「介质字节零变化」的取证；
* 丢掉的那条在 judge 里记 **skipped（不是 pass）**，并且 `fast_round_compare.py` 会因为
  **键集合变少**把它判成"不等价"—— 不给人误读成"更快还一样绿"的机会。
* **客机侧 4 个 MED 使用点我没改**（没实测就不动判据代码），所以现在用它会在那几处报错/缺失。
  **结论：先别用**，等一次实测再开；文档先如实标"接线已有、客机侧未改"。

---

## 4. 最小阶段集合（拿得到挂载读数的最小组合）

`--phases` **只**控制 p6/p7/p8/p9；p0..p5 与 p10 **永远跑**。所以"只跑 p8"不是"只跑一段"。

| 想要 | 组合 | 代价 |
|---|---|---|
| 挂载主线读数（`pos.diag_final`） | `--phases p8 --probes 0` | p6/p7/p9 在报告里**标 skipped**（不测 ≠ 通过） |
| 门禁（四反例齐全） | 不传 `--phases` | p6/p7/p9 都跑 |

判据键（verify 口径，fast_round_compare.py 会逐个比）：
`LedgerParseRc / Mounted / MVExit / RdW1,RdW2 / IoFill4,IoAfterCall4,IoBounce4 /
Lvl0..3First4 / IfEnumRc,IfEnumN,IfHitLba / ViaDiskSet,ViaDiskFirst4`
外加 `pos.disks / pos.parts / pos.volfs_early / pos.enum_storage_volume / pos.vol_guid_ours /
pos.drv_steps / pos.drvdiag_raw_p8,_p10,_end`。

---

## 5. 试过但**不采纳**的（以及为什么）

### 5.1 直接缩 `--timeout`：无收益
`--timeout` 只是"等客机上报"的**上限**，正常轮次不触发。它不占时间。

### 5.2 把长跑塞进 `| tee` 管道：**踩过，会静默杀死整轮**
r219 跑到 17 min 突然停止响应：python 的 CPU 冻结在 1.27 s 不动。
根因是 **stdout 管道没人读 ⇒ 管道写满 ⇒ python 阻塞在 `print`**。
证据：我排空一次消费者，日志立刻从"等待访客上报（1 分）"跳到"（3 分）"。
⇒ **快速轮次一律 `> file 2>&1`，不经管道、不依赖任何"消费者会一直读"的假设。**
（同理：别用 `run_in_background` 的作业来跑整轮，作业被回收会连带杀掉进程。）

### 5.3 并发跑 2 个 VM：本机**结构上不允许**
客机侧把 `10.0.2.2:18080` **写死在基座镜像里**，同机只能有一个服务在 18080。
两个 VM 会抢同一个端口 + 同一块 `stfs-mbr7f-disk.vhd`。收益是 0，风险是互相污染读数。
（要并发必须先改基座镜像里的端口，那属于动基座，不在本轮范围。）

### 5.4 宿主机上还有一个**不是我**的 qemu：起轮次前必须清场
`netstat -ano | grep 18080` 与 `tasklist | grep qemu` 各查一次。
我自己就被这个坑过一次：`[前置] 端口 18080 已被占用 … 占用者：<无监听进程>`（TIME_WAIT / 别人的常驻服务）。

---

## 6. 快速轮次：命令与预期

### 6.0 一句话结论
**本机的最短可信路径 = TCG + 阶段裁剪 + 轮询预算**，不是 WHPX（§2 已否）。
WHPX 省下的开机时间，抵不上它 6~17 分钟后静默报废一轮的代价。

### 6.1 现在就能用的快速轮（TCG，已删掉 WHPX）
```bash
cd /f/Workspace/nxfs-impl-wt-rename
export STFS_TOOLS=/f/Workspace/.tools
export QEMU='F:\Workspace\.tools\qemu\qemu-system-x86_64.exe'
export OVMF_CODE='F:\Workspace\.tools\ovmf\edk2-x86_64-code.fd'
export OVMF_VARS='F:\Workspace\.tools\ovmf\edk2-i386-vars.fd'
export STFS_E2E_TS=1          # 可选的逐行墙钟前缀：一轮自己就是阶段耗时表

# 起 VM 前清场（两个都要看）
netstat -ano | grep 18080 ; tasklist | grep qemu-system

# ★ 快速轮：TCG（不传 --accel）+ 只要挂载主线 + 轮询预算 24（每段 ≤120 s）
python -u verify/driver_e2e.py --skip-build \
  --artifacts-dir F:/Workspace/_vprobe/drv-out-jNNN \
  --report-dir    F:/Workspace/_vprobe/rNNN_report \
  --timeout 3600 --probes 0 --no-attach --volscan 1 --claim 1 \
  --second-disk F:/Workspace/_vprobe/media/stfs-mbr7f-disk.vhd --second-disk-bus ahci \
  --phases p8 --mount-poll-budget 24 \
  > F:/Workspace/_vprobe/rNNN.log 2>&1     # ← 不接管道
```

预期（**诚实标注：整轮墙钟还没测完，下面每一行都写清"实测"还是"机械可算"**）：

| 段 | 全量（r217 实测） | 快速轮 | 这个数怎么来的 |
|---|---:|---:|---|
| 宿主造介质 | 0.3 min | 0.3 min | 实测，不变 |
| 开机 → 客机取件 | 5.7 min | 5.7 min | 实测，**TCG 下不变**（WHPX 能压到 ~3 但那路不通，§2） |
| p1..p7 | 26.8 min | 26.8 min | 实测；内部还没切细（`STFS_E2E_TS=1` 已就位，下轮直接出） |
| p8 mounted 轮询 | 7.5 min | **2.0 min** | 90→24 次 × 5 s，机械可算 |
| p9（含 MountFail 轮询 7.5 min + 负③） | ~7.5+ min | **0** | `--phases p8` 整段标 skipped |
| **整轮** | **55.3 min** | **≈40 min 量级，待测** | 只把上表可算的两项减掉，不叠加想象中的收益 |

> 「≈40 min」不是承诺：p9 除了轮询还有负③ 的取证工作，我没有单独量到它。
> 我宁可交一个"能算的 11~15 分钟"也不写一个漂亮的 35。
> 想拿到确切值：等 18080 还给我，跑一轮就有（命令即上面这条）。

### 6.2 如果先把"常驻客机快循环"接上，整轮概念会变
Lead 正在做的是"VM 常驻 + 只换 `job.ps1`"= 一轮 20~60 s。那是**更高一档**的方案，
和本文的"冷启动轮次"不冲突：冷启动轮次仍然是**换驱动 `.sys` 后必须做**的那一步（换件要重启加载）。
两者叠加才是最短路径：
1. 常驻循环负责"同一驱动、只改参数/只重跑"⇒ 秒级；
2. 本文负责"换了 `.sys` 需要重启加载"⇒ 从 55 min 往下压。

---

## 7. 风险与回退

| 改动 | 风险 | 回退 |
|---|---|---|
| `--accel whpx --cpu max` | WHPX 下 VP exit 4 崩（历史 r106/r107）；Hyper-V 被别的软件抢占 | 去掉这两个参数即回到 TCG（命令行级，零代码回退）；崩溃时脚本会自动回退并打 stderr 尾部 |
| `--mount-poll-budget <90` | "预算内没挂上"被误读成"挂不上" | 不传即 90（原行为）；报告里 `mount_poll_budget`/`poll_used` 可自证 |
| `--phases p8` | p6/p7/p9 未测 | 不传即全跑；报告 `agent.phases_skipped` 显式列出 |
| `--no-medium` | 丢反例④介质取证 | 默认关；judge 记 skipped；比对工具判"不等价" |
| `STFS_E2E_TS=1` | 日志多一个前缀列 | 不设即与原来逐字相同 |

**代码回退**：以上全部是**新增开关**，默认值一律等于原行为 ⇒ `git revert` 单个提交即可，
不需要改调用方。

---

## 8. 复现与工具

`verify/fast_round_compare.py` 现在**跨形态**：QEMU 的 `report.json`（JSON）与
VMware 的虚拟串口 `com1.log`（文本 `DIAG KEY=VALUE`）都能吃，输出同一张「键 → 值」对照表。

```bash
# 两轮 QEMU（墙钟 + 键集合 + 17 个验收键 + POS 判据块）
python verify/fast_round_compare.py r217 r221_whpx

# 跨环境：QEMU ↔ VMware 串口
python verify/fast_round_compare.py r217 F:/Workspace/_vprobe/vmware/w11-sata/com1.log

# 同一个 com1.log 里有多份快照（脚本每跑一遍追加一块）
python verify/fast_round_compare.py com1.log --list
python verify/fast_round_compare.py com1.log com1.log --block A=0 --block B=6

# 只看差异、不看缺键（缺键仍会写在摘要与判定里，不会被藏掉）
python verify/fast_round_compare.py r217 com1.log --only-diff --hide-missing
```

判定口径：
* **键集合少一个就判"不可比"** —— 不许"少几个键但都绿"；
* **两侧都缺**同一个键 ≠ 两侧不一致：那是"本轮采集没覆盖"，单独警告（`--strict` 下算失败）；
* 验收键逐个比；
* 值**先规整再比**：`-1` 与 `4294967295`、进制/大小写不同算同值并标 `同≈`
  （跨环境时 QEMU 走注册表有符号 int、VMware 走串口文本无符号，不规整会冒出几十个**假差异**）；
* 值天然易变的键（指针/FILETIME/计数）标 `异*`，照打印但不作等价判据；
* `pos.drvdiag_raw_*` 里前两位是调用计数（逐轮自然不同），其余位（含 `[14]=LedgerSize`、
  `[15]=spdev.magic`）参与比对。

自测（都跑过）：
* `r216(j142) vs r217(j143)` → 正确判成不可比（`Lvl*First4` 新增、`DiskChFound` 等消失）；
* `r217 vs r217`、`com1.log 块0 vs 块0` → `RC=0`「可比且一致」；
* `com1.log 块0 vs 块6` → 不可比（B 缺 197 键）。

### 8.1 验收键清单改为**从构建二进制推导**（不再写死）

写死清单会过期：原来是按 r217 那版手整理的 17 个，换构建（j143→j144 多 10 个键）就跟不上。
现在：

```bash
python verify/fast_round_compare.py r217 com1.log --accept-list          # 看"本次可比键集"
python verify/fast_round_compare.py r217 com1.log --accept-from <产物.stfs.sys>
```

* 键名从 `.sys` 里抽（驱动把 DIAG 键名当**宽字符串**编进去；ASCII 侧命中的是导入符号
  `IoCreateDevice` 之类，那是噪声，所以只取 UTF-16）；
* 再与"本次实际出现的键"取交集 ⇒ **本次可比键集**；
* 构建里根本没有的键不参与验收（否则永远缺）；构建有、本次没出现的单独列出（见 §8.2）。

实测：j144 抽出 **268** 个、j143 抽出 **258** 个（差异与"j144 多出来的键"一致）。

### 8.2 两种"没有挂载读数"必须分开报（否则会读错方向）

拿现有 `com1.log`（7 块）核过，`MountTry` 的实际情况是：

| 块 | 键数 | MountTry | Mounted | MountFail | 含义 |
|---|---:|---:|---:|---:|---|
| [0] 17:24 | 258 | **49** | 0 | 1 | **挂载被发起 49 次，全失败** |
| [4] 23:01 | 61 | 缺 | 缺 | 缺 | **这一轮 dump 没覆盖挂载状态** |
| [6] 23:29 | 61 | 缺 | 缺 | 缺 | 同上 |

所以"挂载链的键一个都没写"有两种完全不同的原因，必须分开报：

* `MountTry=0` ⇒ **上游未发生**（一次都没发起）→ 返回码 **3**；
* `MountTry` 在构建里存在、但本次两侧都没写 ⇒ **挂载状态未采集** → 返回码 **4**；
  这是"这份读数回答不了挂载问题"，不是"没发起"。

以前把这两种都塞进"不可比"，第一反应会去查环境，方向就错了。

### 8.3 跨环境的坑：先看"介质指纹"

测试时 A=QEMU r217、B=VMware 块0，出现的差异里
`CapacitySectorsLo 262144→522112`、`RdLba 131072→260096` 看着像回归，
其实只是**两边介质/几何不同**。所以工具在跨环境时会先打一行：
`SectorSize / ClusterSize / CapacitySectorsLo / ClusterCountLo`，
两侧不同就显式提醒"先确认是不是同一块介质"。

同一组对比里真正有价值的是：`MountTry 1→49`、`MountFailN 1→46`、`IoSent 13→1837` ——
这些才是"同一构建在两套存储栈上行为不同"的证据。

---

## 9. 下一步（按收益排序）

1. **跑一轮 TCG 快速轮（§6.1 那条命令）**填掉 §6 最后一行。这是唯一还没落定的数。
   ~~TCG vs WHPX 两臂~~ —— WHPX 已否决（§2），不必再花 35 分钟验证一个会自己死的加速器。
2. p1..p7 的 26.8 min 内部还没切细 —— `STFS_E2E_TS=1` 已就位，下一轮直接出逐行耗时，
   再决定要不要动 verifier 基座段与 152 MB 取件。
3. 客机快照复用（qcow2 `savevm`/`loadvm`）：把"开机 + agent 就绪"那 5~6 min 也省掉。
   设计要点：快照点必须落在**驱动尚未安装**处，否则换 `.sys` 后回到旧驱动状态 ⇒ 读数假绿。
   未做（需要能写基座镜像的窗口）。

---

## 10. 本轮顺手修掉的编排侧真 bug（它们会**整轮**吃掉时间，但和驱动无关）

做加速时最容易踩的不是驱动，是"这轮根本没跑起来却没人知道"。三个都实测命中并已提交：

| bug | 现场 | 后果 | 提交 |
|---|---|---|---|
| 客机 agent 丢了 **UTF-8 BOM** | `--check` 报"缺 UTF-8 BOM（PS 5.1 会按 ACP 解码）" | PS 5.1 按系统 ACP 解码 ⇒ 中文串乱码、agent 早期退出 ⇒ 一路空等到 `BOOT_WAIT` | `ed7f25b` |
| `port_free()` **裸 bind 假占用** | 「端口 18080 已被占用 / 占用者：<无监听进程>」（自相矛盾） | 真服务端是 `ThreadingHTTPServer(allow_reuse_address=1)`，**能**绑上；裸 bind 因 TIME_WAIT 失败 ⇒ 刚跑完一轮，下一轮直接被前置挡掉 | `ed7f25b` |
| `_port_listening()` **netstat 正则少字段** | 我的 `/drv-e2e/job.txt` 404，而别人的 `/job.ps1` 200 | 把"真在监听"判成空闲 ⇒ 0.0.0.0 与别人的 127.0.0.1 双绑 ⇒ 请求被对方吃掉 ⇒ 假 404，两臂各 55 s 退 | `f53a9de` |

**踩坑后固化的两条规矩**（写进流程，别靠记）：

1. **看 LISTENING 行本身，不要看 `<无监听进程>`**。
   Windows 上 `netstat -ano` 的 LISTENING 行 PID 列**可能是 0**，`tasklist` 查不到归属，
   `port_owner()` 就会打印"占用者：<无监听进程>"。那句自相矛盾的话本身就是 bug 信号，不是"真没人占"。
2. **改过 `.ps1` 或 `driver_e2e.py` 之后，先跑一次 `python verify/driver_e2e.py --check`**。
   它把"缺 BOM / 端口被占 / 基座缺失"这类**会让整轮白跑**的前置做成硬门 ——
   在 55 分钟一轮的代价面前，这 2 秒是最便宜的保险。本轮 3 个 bug 里有 2 个就是它抓出来的。

还有一个不是 bug、但同样会静默杀轮的：见 §5.2 的输出反压（`| tee` 消费者一停，python 卡死在 stdout）。
## 11. 2026-12-01 实测：p8 第一段 **134 OK / 0 FAIL**，然后 §10 卡住（装置读数，不是判据红）

### 11.1 真结果（必须先记下来，别被后面的卡住冲掉）
`--phases p8`（不挂盘 + 第二块盘）这一轮：
```
=== 6. rm → 再校验                     OK
=== 6b. 第三个硬上限（主体表容量）       OK
=== 7. 写入中途杀进程 → 重启读回（6 轮） OK
=== 8. 介质级多 MiB（8 MiB）            OK
=== 9. T15：journal 触发面              OK
=== 10. §4.3-1 零覆盖面补测             ← 新相位起来后卡住
合计：134 条 OK / 0 条 FAIL（§1~§9 全过，含「5. 布局分界」1992/1993/2001/4096/100000 B 逐字节 MATCH）
```
§10 是**装置读数**：新相位取完件后 13 分钟零进展，而心跳还在跳（独立心跳 [HBW] 生效）。

### 11.2 服务生命周期的代码事实（读 `verify/driver_e2e_agent.ps1`，未上机）
| 问 | 结论 | 行号 |
|---|---|---|
| ① 有没有 `sc stop` / `Stop-Service` / 等"服务已停" | **一处都没有**（全文 0 处）；因此也**没有 1052 的处理** —— 我们自己从不 stop | 全文 grep |
| ② 装件流程 | **删→建同名→起**：`sc delete stfs`（**rc 被 Out-Null 丢掉**）→ `sc create stfs ... binPath=...\drivers\stfs.sys` → `sc start stfs` → `sc query stfs`（只记输出） | 3140 / 3183 / 3199-3211 |
| ②' 换件的真正兜底 | p4 进门先查 5 个服务名，任一是 `RUNNING` ⇒ **重启**（NOT_STOPPABLE ⇒ 只能靠重启换件） | 2601-2612 |
| ②'' 同一件起两次 | 同一个 `.sys` 还被建成第二个服务 `stfsvol`（`sc create stfsvol` + `sc start stfsvol`）⇒ 同一镜像两个服务实例（多 FSD 抢卷风险） | 3202-3203 |
| ③ 有没有"等 STATE=4" | **没有**。`sc query` 的输出只被拼进报告字符串，**从不等**；所有 `sc` 调用走 `Native`（30 s 上界） | 3199-3211 |

**结论**：Lead 的假设（"stop 撞 1052 ⇒ 无限等"）在**本仓库的 agent 里不成立** —— 它根本不 stop。
若新相位是另一套 runner，请在那边找 `sc stop`/`Stop-Service`/`Get-Service` 轮询。

### 11.3 真正的无界调用清单（这才是"心跳在跳、主线程不动"的候选）
- 今天已修：`DiagRawAll` 的 `& reg.exe query /s`（无超时）⇒ 改 `Native` 有界（9e63900）+ 少读（119d6db）。
- 仍然无超时的同步调用（p8 路径）：`Get-Disk` / `Get-Volume` / `Get-Partition` / `Get-CimInstance` / `Get-FileHash`。
- 装置级兜底：`--boot-timeout`（默认 600 s）只在"首个取件"之前有效；**进入相位后**仍靠整轮 timeout。

### 11.4 给"每相位换件"的最小修法（待裁定，本次未改码）
1. **每个相位用不同的服务名 + 不同文件名**（`StFS313BC` / `StFS1201Gates3` 这种），不需要 stop；
2. `sc start` 的 rc 必须是**一等读数**：`1056`(已运行) / `1072`(待删) / `1052`(不可停) 全部落键，
   **不许再 `| Out-Null`** —— 否则"以为换了件、其实还是旧件"永远看不见；
3. 换件前若检测到同名服务仍 RUNNING ⇒ **重启客机**（p4 已这么做），不要试图 stop。
