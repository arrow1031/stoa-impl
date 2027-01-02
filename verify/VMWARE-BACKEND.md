# VMware 底座（步骤 1）—— 现场事实与阻塞

> 2026-12-01 07:1x / e2e-hang。**判据一个字没改**；QEMU 路径保留（--vm-backend qemu 仍是默认）。
> 本文只记做了什么、验到哪、卡在哪；未验证的不写成结论。

## 1. 客机加网卡（唯一一次 vmx 改动）

| 尝试 | 结果 |
|---|---|
| 直接加 ethernet0.virtualDev=e1000e + NAT | VMware 立刻 panic：No PCIe slot available for Ethernet0 → 0xc0000005（日志：E1000PCI: failed to register e1000e device）|
| 显式 pciSlotNumber=18 / 加 pciBridge4、5 | 仍然 No PCIe slot available |
| virtualHW.version 21→19 + e1000 + slot 18 + 去掉 CD-ROM | **成功**，VM 正常起 |

⇒ 这台 VM 的 vmx 在 HW21 下没有空余 PCIe 槽给网卡；给网卡会把 vmx 打成 access violation。降 HW19 后正常。
备份：w11-clean.vmx.bak-*（改动前）。网卡是 NAT（vmnet8 宿主 192.168.29.1）。

## 2. VNC 通道（步骤 4 提前做）

- 握手 RFB 3.8 / security type None（无口令）/ 1718x859 / 名字 w11-clean。
- 截图可用：裸发 FramebufferUpdateRequest 立刻回 8 个 Raw 矩形。
- 坑一：一发 SetPixelFormat 或 SetEncodings，服务器就不再回帧（实测超时）。
- 坑二：Win 键 keysym 是 0xFFEB（0xFFE8 是 Hyper_L，按了没反应）。
- 坑三：30 ms/字符太快，客机控制台会把命令吃掉/串行（实测乱码）。

## 3. 客机现状（截图实证）

- 已自动登录 Administrator 桌面，有一个管理员 cmd 窗口，D: 与 F: 都在。
- ⚠ 同一客机的控制台正被另一路在打字（截图出现并发输入）⇒ **步骤 1 实跑必须独占客机**。

## 4. 一轮时间（**估算，待实测**）

| 段 | QEMU 实测 | VMware 估算 | 依据 |
|---|---:|---:|---|
| 冷启动到客机报到 | 5.7 min | 2.2 min | 实测 2m11s |
| p1–p7 客机计算 | 26.8 min | 约 3.0 min | 假设约 9 倍（一次对照推出，未实测）|
| 计划内 sleep | 15.0 min | 15.0 min | 刻意等待，不随底座变 |
| 合计 | 55.3 min | 约 22 min | 换底座约 2.5 倍；地板是那 15 min |

9 倍是推断不是结论；步骤 1 跑通后应实测一次再写进对外文档。

## 5. 专用机克隆（2026-12-01 协调事故之后）

为什么克隆：两个 agent 被派到**同一台客机的同一个控制台**，两路输入互相串行、读数都不可信。
`w11-clean` 归 vm-lab 独占；e2e 用专用机 `w11-e2e`（独立目录 / 独立 vmx / 独立 VNC 端口）。

脚本：`verify/vmware_clone.py`（下次重建用同一条命令）：

```
python verify/vmware_clone.py --src-vmx <源.vmx> --dst-dir D:\\vm\\w11-e2e \
       --name w11-e2e --vnc-port 5902
```

它把四条设置一次烘进去（每一条都是踩出来的）：

| # | 设置 | 为什么 |
|---|---|---|
| 1 | `virtualHW.version = 19` | HW21 下没有空余 PCIe 槽，加网卡会让 VMware panic（`No PCIe slot available for Ethernet0` → `0xc0000005`）|
| 2 | `ethernet0`: `e1000` + `nat` + `pciSlotNumber=18` | 同上；`e1000e` 同样撞槽位 |
| 3 | 去掉 CD（`sata0:2.present=FALSE`） | 少一个设备、少一个启动源 |
| 4 | VNC 端口错开（5902，不是 5901） | 两台机同端口 ⇒ 控制台互相抢 |

**踩坑补充**：磁盘拷贝是**预分配**的 —— `ls` 一开始就能看到完整大小，但数据还没写完。
这时起 VM 会报 `Cannot open the disk ... / Failed to start the virtual machine`。
必须等拷贝进程真正结束（`robocopy` 退出）再起机。

## 6. 控制台为什么永远不闲（2026-12-01 08:00 更正归因）

**真因不是计划任务，是光驱里的脚本。** vm-lab 在 w11-clean 里查过：Run 键只有 VMware Tools、
C:\acc 无自启项、schtasks 无 cement/stfs/reach 任务；而它的操作流程是 `reset → E:\D1NH.CMD`，
`E:` 就是**光驱**（stfs-tools.iso / CDFS / 卷标 STFSTOOLS）。克隆机继承了那块 CD，于是开机就自己执行。

⇒ `sata0:2.present = FALSE`（去 CD）不是洁癖，是**这个真因的修法**；新克隆 vmx 里已无任何 CD/ISO 设备。

**判据（先确认闲了再动手）**：`verify/vnc_idle.py` 每 2 s 抓帧、算缩小后的像素哈希，
要求连续 N 秒不变才认为空闲。实测 w11-clean 克隆机 100+ s 一次都不满足（那台继承着 CD 脚本）；
去掉 CD 之后的母本克隆机**一帧都不动**（锁屏），两种极端它都能分辨。

## 7. 一条这轮验证过的纪律

**从干净基线克隆 > 修补现状。** 这一轮两份时间都花在"修一台已经被部署过的机器"上：
继承的自动化、继承的口令策略、继承的磁盘脏状态。正确顺序是：

1. 先在**基线**上把该停的自动化停掉、该设的口令设好；
2. 再 `verify/vmware_clone.py` 克隆；
3. 之后所有实验都从克隆机起，控制台永远空闲、`runProgramInGuest` 直接可用。

## 8. 母本克隆机的硬阻塞：**VNC 输入到不了锁屏**（2026-12-01 08:13 实测）

从 `I:/VM/Windows11.vmx` 克隆出来的 `w11-e2e2`：冷启动正常、无 CD、控制台干净，
但它停在 **Windows 锁屏**（没有人登录）。三条通道全部堵住：

| 通道 | 结果 |
|---|---|
| VNC 键盘 | ❌ 锁屏（安全桌面）**收不到合成输入**：注入 Enter+'a' 前后截图 sha256 完全相同 |
| `vmrun listProcessesInGuest` / `runProgramInGuest` | ❌ 不报错也不返回（**挂住**）—— Windows 上没有已登录会话时 guest 操作不可用 |
| 空口令 / 猜口令 | ❌ 无法验证（连输入都进不去）|

**结论**：母本镜像**没有配自动登录**（w11-clean 有，所以那台的克隆能直接进桌面）。
要在无人值守下用它，必须先在**基线**上开自动登录（`AutoAdminLogon=1` + `DefaultPassword`），
再克隆；否则只能由有 VMware GUI 的人**手工输一次口令**，而且下一台克隆又要再来一次。

另：母本 vmdk 描述符里有两项 `rawDisk`（scsi0:0 → Windows11-1.vmdk、sata0:0 → Windows11-2.vmdk，
直通宿主物理盘）。克隆时必须把这两组设备条目**整段删除**、且不要拷贝那两个描述符文件；
本仓库的 `verify/vmware_clone.py` 不处理 rawDisk，克隆母本时要么手工摘、要么走 `mk_e2e2_vmx.py` 那种过滤写法。

## 9. 步骤 1 改走**文件通道**（2026-12-01 09:10 裁决）

实测（w11-e2e3，2026-12-01 09:0x）：

| 测点 | 结果 |
|---|---|
| `listProcessesInGuest`（口令 Stfs#2026!Aa） | **rc=0，97 个进程** —— 客机停在锁屏也能用 |
| 文件往返 | **双向通**：推 run.cmd 进去 → 执行 → 把 e2e.log 拉回来 |
| 客机 `Test-NetConnection 192.168.29.1:18080` | **TcpTestSucceeded=False**，ping TimedOut（客机 192.168.29.135）|
| 客机 `curl -v` 宿主 18080 | `Connection timed out after 8003 ms`（rc=28）|
| **宿主自己** `curl http://192.168.29.1:18080/drv-e2e/job.txt` | **200**（服务在听、地址对）|
| 宿主防火墙 | Public 档 ON；已加 `stfs-e2e-18080` 入站放行（三档全开）⇒ **加规则后仍不通** |

⇒ 结论：**guest 操作全通，HTTP 这条被宿主侧网络/防火墙挡住**。Lead 裁决：**改走文件通道**，
理由是判据形态 —— 别信返回值，信留下的文件；开端口只是方便，换来的却是不可控的失败面。

`verify/vmware_link.py` 已重写为文件通道版：

```
取件：copyFileFromHostToGuest 推 job.txt + agent 到 C:\\stfs\\in\\
执行：推 run_link.cmd 再执行文件（**内联引号会 rc=1 空跑**，实测）
上报：客机写 C:\\stfs\\out\\fired.txt（含 job.txt 的 sha256）与 hb.txt（N 条心跳）
判据：拉回这两个文件，**按内容**判 /fired 与 /hb（不看 vmrun 返回值）
```

自测：`python verify/vmware_link.py --selftest --vmx x --vm-pass y --report-dir <dir>`
→ `全好=True 缺心跳=False 缺sha=False`（期望 True/False/False）。

## 10. 客机该试哪些宿主基址 —— 不是「两条写死」（票 #9，2026-12-09）

第 15 行记的 `192.168.29.1` 是**这台机器 vmnet8 的默认宿主地址**，不是口径。之前各装置各自写死
`10.0.2.2` / `192.168.29.1` 两条 ⇒ 换一台宿主（vmnet 网段不同 / 走桥接 / 别的虚拟网卡）就
「取件成、上报全废」：取件那个地址恰好还在两条里，agent 的每条上报却打向两个不存在的地址。

现在唯一口径是 `verify/e2e_bind.py`：

| 函数 | 作用 |
| :--- | :--- |
| `host_ipv4s()` | 读 ipconfig 枚举宿主各网卡 IPv4（VMnet8 优先；丢掉回环 / 169.254.* / 重复） |
| `guest_bases()` | 有序候选：`10.0.2.2`（QEMU 首条，QEMU 轮逐字不变）→ VMnet8 → 其余 VMnet* → 其它网卡 |
| `hosts_txt()` | 客机 `C:\stfs\hosts.txt` 的内容（**ABI 不变**：一行一个 `http://ip`） |
| `probe_guest_bases()` | 按序 TCP 探活；全不可达时如实回「试过 N 个：每个的失败原因」 |
| `bases_readout()` | 日志里那一行「试过哪些、各自来历」 |
| `rewrite_boot_cmd()` / `boot_cmd_bytes()` | 把 boot.cmd 模板的 BASE 段整块重写成 `guest_bases()` 候选（逐条轮询；缺标记/空候选直接抛错） |

装置从这条口径取数：`driver_crash_e2e.py` 的 `stage()` 把枚举结果**注入**客机探针的
`$script:HOST_BASES`（客机脚本一个字不用改、不用重烘焙）；`driver_e2e.py` 写 `hosts.txt` 也用它。
`boot_e2e.cmd` 的**第一跳**（#9 第二跳，2026-12-10）走同一份口径：`driver_crash_e2e.py` / `driver_e2e.py` /
`driver_write_e2e.py` 的 stage 不再原样复制模板，而是用 `boot_cmd_bytes()` 重写 BASE 段（轮询全部候选，
而不是只试 10.0.2.2 / 192.168.29.1）；boot.log 记 `bases n=N ...` 与 `get_code=.. m=.. base=..`，放弃时记
`giveup m=.. tried=N candidates=...`。
自检：`python verify/e2e_bind.py --selftest`（19 项：假网卡注入的集合/顺序、兼容、全不可达的失败路径、正对照、boot.cmd 注入/缺标记抛错）。

本机实测（2026-12-09，这台宿主；ipconfig 真值）：

```
5 个（按序）：http://10.0.2.2:18080[QEMU 用户网络] → http://192.168.29.1:18080[VMnet8（VMware NAT 宿主）]
  → http://192.168.87.1:18080[VMnet*] → http://192.168.1.2:18080[以太网 2] → http://192.168.56.1:18080[VirtualBox Host-Only]
```

同案修掉客机探针里的 `$env:SystemRootSystem32curl.exe`（少一个反斜杠）：实测该表达式只剩 `.exe`
（`$env:...SystemRootSystem32curl` 被当成不存在的环境变量名），`&` 它必抛 CommandNotFoundException、
被 catch 吞掉 ⇒ 探活函数**永远返回空**、上报回落到 `HOST_BASES[0]` —— 这正是「取件成、上报全废」本身。
同一台宿主的真实监听上对比：旧写法 `RESOLVED=[]`，新写法 `RESOLVED=[http://127.0.0.1:18555]`。

**未在客机验证**（装置在本线之外）：真机轮的取件/上报要在客机上跑一轮才算数。

## 11. 烘焙产物的引导链自检 + 驱动版本对账（票 #29，2026-12-09）

离线挂 `win11-baked.vhdx` 读出的事实（只读挂载 + `reg load`；原始读数 `vm/win11/crash-evidence/bakechain-probe.{txt,json}`）：

| 检查项 | 读数 |
| :--- | :--- |
| `ControlSet001\Services\StfsBake` | **曾存在**：`Type=0x10`(OWN_PROCESS) / `ImagePath="C:\Windows\System32\cmd.exe" /c "C:\stfs\boot_e2e.cmd"` / `Start=0x2` / `ObjectName=LocalSystem` ⇒ 已删（本单） |
| 任务 `stfs_e2e_boot` | 在（3,142 B）：`<Command>C:\stfs\boot_e2e.cmd</Command>` + `BootTrigger` |
| 任务 `stfs_e2e_tick` | 在（3,402 B）：同 Command + `TimeTrigger` / `PT3M` |
| 任务 `stfsd4` | **曾存在**（3,286 B，2026-10-16 08:41）：`powershell -File C:\stfs\d4.ps1` + `BootTrigger` ⇒ 已删（本单；备份 `stfsd4.before-20261209`） |
| `C:\stfs\boot_e2e.cmd` | 2,212 B，sha `635cbf73…`；仍从 `:18080` 拉 `/drv-e2e/drv_e2e_agent.ps1`（语义没被动过） |
| 驱动服务 `stfs` | `Start=0x2`（这是 crash-line 的控制组变量，本单不碰） |
| 其它 | 服务 `stfsbad`/`stfsbad2`（`Start=0x3` 按需，负对照用件，**有意保留**）；Run/RunOnce 无 stfs；GPO `ar-boot.cmd` 是第三条腿 |

### 11.1 两个「残留」都会改变你测的东西

**① `StfsBake` 服务（已删）**：`cmd.exe` 不是服务宿主，永不向 SCM 报到 ⇒ 每次启动 SCM 空等 45 s（事件 7009），
对引导链贡献为 0（链只有两条腿：两个计划任务 + 本地 GPO 的 `ar-boot.cmd`）。

**② `stfsd4` 任务（已删）**：每次启动跑 `d4.ps1`，它做四件事：

```
copy /y C:\stfs\stfs.sys C:\Windows\System32\drivers\stfs.sys   ← 把烘焙的新驱动换回旧件
sc.exe start stfs
diskpart attach C:\stfs\medium.vhd                                 ← 自带介质，会和装置介质抢 0 号
探 \\?\GLOBALROOT\Device\StfsVolume<N>  →  POST /report/d4          ← 上报走的是别的路径
```

读数（同一份镜像）：`C:\stfs\stfs.sys` = 661,376 B / `8751e666…`（12-03 旧件），
`drivers\stfs.sys`（烘进去的）= 664,960 B / `561b9700…`（12-08 23:37）。
⇒ 不删它，**下一次启动就把烘焙的新驱动覆盖回旧件**，而且介质被换掉、上报打到 `/report/d4`。

### 11.2 驱动版本对账（这一条比删残留更重要）

今晚同一个病栽了两次：`boot_e2e.cmd` 冻的是 12-03 旧版、`drivers\stfs.sys` 会被 `d4.ps1` 换回旧件
⇒ **装置缺「版本对账」这一环**。现在自检把它变成判据：

```powershell
pwsh -File verify/bake_chain_check.ps1 -Image F:\Workspace\vm\win11\win11-baked.vhdx \
     -ExpectSysSha <宿主当轮构建产物 sha256>        # 离线（需管理员）
pwsh -File verify/bake_chain_check.ps1 -Root P:\ -ExpectSysSha <sha>   # 已挂载
pwsh -File verify/bake_chain_check.ps1 -Live -ExpectSysSha <sha>        # 客机内
```

- 不一致 ⇒ `[FAIL] driver.sys.version`，并打印 `expected/actual/len/mtime` 四项；
- **不给期望值不算绿**（`[FAIL] … 未给 -ExpectSysSha`）；真要跳过必须显式 `-AllowUnknownDriver`
  —— 这是刻意的：这一环的价值就在于「不许说没对过」。
- 客机侧对应实现：`driver_e2e_bake.cmd` 末尾也会算 `BAKE_DRV_SHA`，与
  `%STFS_EXPECT_SYS_SHA%` 或 `C:\stfs\expect-sys.sha` 比对，写 `BAKE_DRV_VERDICT=MATCH|MISMATCH|UNKNOWN`。

判据（任一 FAIL ⇒ exit 1）：`StfsBake` 不存在（或 `Start=4`）/ 两任务在且 `<Command>` 指向 `boot_e2e.cmd` /
tick 有 `TimeTrigger`+`PT3M` / `stfsd4` 不存在 / `boot_e2e.cmd` 仍从 `:18080` 拉 agent /
驱动服务 `stfs` `Start=0x2` / **驱动 sha256 == `-ExpectSysSha`**。

### 11.3 实测读数（2026-12-09，同一份镜像）

```
修前：BAKE_CHAIN_CHECK=FAIL  service.StfsBake.absent  残留服务仍在：Start=0x2
修后：PASS（五项）
新判据上线后：不给期望值 → FAIL（2 项）；期望 561b9700（镜像里那份）→ 只红 stfsd4；期望 73205f78（宿主最新构建）→ FAIL driver.sys.version
负对照①：Tasks\stfs_e2e_tick 改名 ⇒ FAIL（rc=1）；改回 ⇒ PASS（rc=0）
负对照②：stfsd4 删除前 ⇒ FAIL task.stfsd4.absent（rc=1）
驱动版本漂移：镜像 drivers\stfs.sys = 561b9700（664,960 B / 12-08 23:37）
              宿主最新构建 F:\drv-out\stfs.sys = 73205f78（681,856 B / 12-09 06:34）
```

烘焙脚本 `driver_e2e_bake.cmd` 现在：① 先删 `StfsBake` 残留（`sc stop/delete` + `reg delete` 兜底）；
①b 删 `stfsd4`；② 建两个任务；③ 自检（服务/两任务/stfsd4/驱动 sha）写 `BAKE_CHAIN_*` + `BAKE_GATE` +
`BAKE_DRV_VERDICT`，不是 PASS 就 `exit /b 1`。

改镜像前的备份：整盘 `vm/win11/win11-baked.bak-bakechain-20261209.vhdx`（16,785,604,608 B）；
SYSTEM hive `crash-evidence/SYSTEM.before-bakechain-20261209.hive`（11,010,048 B，回读确认仍含 StfsBake）；
BCD `crash-evidence/BCD.before-bakechain-20261209`（40,960 B，取自带盘符 `Q:` 的 ESP）；
`stfsd4` 任务文件备份 `crash-evidence/stfsd4.before-20261209`。

**未验证 / 下一轮该看到什么**：本单只做离线改 + 静态校验，没起 VM。当前在跑的 `win11-baked.vmdk`
是从**修前**镜像转出来的（有 `.lck`），所以本轮 45 s 与旧驱动都还在；下一轮从修后 vhdx 重转
（`verify/vmware_convert_base.py`）或重跑一次 `bake.cmd`，应看到 `C:\stfs\bake.log` 里
`BAKE_CHAIN_SVC=ABSENT` + `BAKE_CHAIN_TASK_D4=ABSENT` + `BAKE_GATE=PASS` + `BAKE_DRV_VERDICT=MATCH`，
且启动事件里不再有 7009。

## 12. 跑轮循环的 VMware 后端补齐（task-14，2026-12-15）

`driver_crash_e2e.py` 的 `--backend auto|qemu|vmware` 分派、VMware 起机/硬杀双源复核已在
`b998175` 接入；本轮补齐它剩下的洞，并把 `driver_e2e.py` 的 VMware 路径接进同一条纪律：

- **`driver_crash_e2e.py`**
  - 硬杀后双源复核改成**按 vmx 逐条判**：`vmrun list` 不再列出这条 vmx + 进程表无该 vmx 的
    `vmware-vmx.exe`（`vmware_kill_verify`）。原来要求全局 `Total running VMs == 0`，同机还有
    别的 VM（如 vm-e2e）时必然误判失败；`vmrun list` 取不到或进程表枚举失败也不算归零。
  - 起机等待抽成 `wait_vmware_pid`（可注入时钟），超时抛「VMware 起机超时」。
  - `_preflight`：QEMU / OVMF 缺失只在 `backend=qemu` 时才是阻断项（原来会拿 QEMU 的输入卡 VMware 轮）。
  - `--selftest-judge`：底座/vmx/硬杀/起机超时断言 11 → 20 条（新增双源复核 6 条有牙断言 +
    起机超时 3 条），总数 12 场景 + 7 认进程 + 20 + 5 驱动一致性。
- **`driver_e2e.py`**
  - 正式底座参数 `--backend qemu|vmware`（`--vm-backend` 保留为兼容别名，`--backend` 优先）。
  - VMware 路径跑轮前先过 `preflight_vmware`（`--vmx` 存在、`vmrun` 存在、取件文件在、端口空闲），
    `--check` 与真轮同一口径：不满足 `rc=2`，不再直接进 `run_vmware_min`。
  - 关机后用 `vmware_gone` 做同样双源复核（vmrun list + 提权进程表）。
  - 新增 `--selftest-judge`（离线，不碰 VM）：底座分派 4 / 双源复核 6 / 起机超时 2 / 前置闸门 1。

读数（2026-12-15，离线）：`driver_crash_e2e.py --selftest-judge` rc=0；`driver_e2e.py --selftest-judge` rc=0；
`driver_e2e.py --check --backend vmware`（无 vmx）rc=2 并列出 `--vmx` 阻断项；
`driver_crash_e2e.py --check --backend vmware` OK 8 / 阻断 3（缺 vmx、缺 medium、缺 driver-sys，都是环境输入）。
变异自证：crash 双源忽略进程表 ⇒ 2 项红；crash 超时改判成功 ⇒ 1 项红；driver 分派忽略 `--backend` ⇒ 2 项红；
driver 双源忽略进程表 ⇒ 2 项红。**未跑真 VM**（vm-e2e 在用）。
