# 最小功能体分割表（系统工程 · 可并行）

> 2026-11-11 | **目的**：把 StFS 切成「一块 AI 一次能做完、且能独立验证」的最小功能体。
> 每个功能体独立文档、独立判据、独立负责人；接合处由上层按设计合起来。

## 一、切分原则

```
1. 一个功能体 = 一个能独立说清「输入 → 输出 → 判据」的最小单元
2. 判据必须**外部可观测**（不读组件自报的键）
3. 每个功能体一份独立文档，含：设计依据 / 契约 / 判据 / 依赖 / 状态
4. 功能体之间只通过**声明的接口**交互；接口变了要改文档，不是偷偷改代码
5. 上层功能体 = 若干下层的组合，不引入新机制，只做编排
```

## 二、功能体登记格式（每个都按这个写）

```
ID          F.<包>.<序号>
名称        一句话
设计依据    原文 file:line（必须能追到）
输入契约    调用方给什么
输出契约    返回什么 / 副作用是什么
判据        外部可观测的通过条件（含反向自检）
依赖        必须先成立的功能体
状态        ✅ 已验 / ⚠️ 做了但没接上 / ❌ 没做 / ⛔ 假绿
负责人      agent 名
```

## 三、第一批：根基（必须先成立，否则上面全是空中楼阁）

### F.DRV.01 卷被 Windows 认出来

| 项 | 内容 |
| --- | --- |
| 设计依据 | `原始设计语言.txt` 八「必须无论在什么情况下它都能坚实的执行基础的操作」 |
| 输入 | 一块 0x7F 分区（**不改类型**） |
| 输出 | Windows 侧存在该卷：有盘符或卷 GUID 路径，可读写 |
| **缺口（2026-11-11 更正）** | 原判「没人问」只对了一半：答端确实齐，但 `ArriveSent=1` 早就在发，**打不开目标** —— 现场 `ArriveRc=0xC0000008`（拿 FSD 卷设备名当 ARRIVAL 目标，MountMgr 打不开它）。真正的起始端缺口 = **没有一台「既能被 MountMgr 打开、又能答 MOUNTDEV 四问」的设备**。层②（`Get-Volume`）另属结构性不可达，见「已知限制」 |
| 下一步（已完成一部分） | ① provider FDO 起名 + 改打它 = **已完成（build 530）**；② 真机读数判 `ArriveProvRc`/`ArriveXtra`/`MountPubStage` = **待 qemu-golden**；③ 按裁定 A 用「名字在 + 能建文件读回 sha」判通过 |
| 判据（2026-11-11 人类裁定 · A） | ① **层① 名字在**：`mountvol` / `HKLM\SYSTEM\MountedDevices` / `\DosDevices\X:` 任一命中本卷（按 MountMgr 实际派生的名字核，**不许写死签名派生的 GUID**）② **能用该名字或盘符建文件并读回 sha 一致**（硬红线）③ 反向自检必须能把这两条打回 FAIL |
| 可选证据（不判红） | `Get-Volume` / `Get-Partition.AccessPaths` 列出本卷 —— 属层②，见下「已知限制」 |
| 状态 | **正向两条已真机通过（2026-11-11 15:37，build 530b** `cbab4a02…`**）**：① 层① 名字在 —— `dir D:\` / `vol D:` 报 `驱动器 D 中的卷是 StFS-VOL / 序列号 D300-AB44`；② 建文件读回 sha 一致 —— 262144 B，`sha_source = sha_ondisk = sha_readback = F62A84E8…`，第二个文件读回一致，清理 OK。**反向自检（判据③）尚未做** ⇒ 仍不判 ✅ |
| 落地（2026-11-11 · build 530） | ① 给 provider FDO 起名 `\Device\StfsVolProv<N>`（原来是匿名设备，没名字就无从宣告）② MountPt 延迟 worker 向 MountMgr 发 ARRIVAL（目标 = provider FDO 名；旧目标 FSD 卷名只作兜底，可由 `Parameters\ArriveFsd=0` 关掉）③ 返回码分开落盘：`ArriveProvTry/Rc`、`ArriveFsdTry/Rc`、`ArriveSrc`、`ArriveAskN/ArriveXtra/ArriveLink` ④ 诚实分档 `MountPubStage`(0–6) + `MountPubReal`(≥4 才 1) |
| 反向自检（已执行） | `Parameters\Arrive=0`（无需重编）或注释掉 ARRIVAL 调用 ⇒ `ArriveOff=1` / `ArriveRc=0xC0000010`，判据 1 必须 FAIL。**执行结果：判据 1 仍 PASS ⇒ 按预注册判读照实改判（见下一行）** |
| **★因果更正（反向自检，2026-11-11 15:5x）** | `Parameters\Arrive=0` 重启后：`ArriveOff=1`、`ArriveRc=0xC0000010`，但 `dir D:\` 仍是 `StFS-VOL / D300-AB44`、旧文件还在、写 4096 B 读回 sha 一致、`D_openable=True`。**⇒ ARRIVAL 让 MountMgr 发问（`ArriveXtra=1`）成立，但**不是**卷可用的必要条件。** 首次发布真正起作用的是 **PnP 接口到达 + `MountedDevices` 持久映射**。⇒ 「落地」一行的标题改读法为「宣告能力已建，但不是本功能体的因果」，不许给自己记功。**ARRIVAL 的真正用武之地在 F.DRV.03 的恢复路径**（见该节）。 |
| **已知限制（层②，登记而非静默）** | `0x7F` 是未分配 MBR 类型 ⇒ volmgr 不建卷 devnode ⇒ **`Get-Volume` / `Get-Partition.AccessPaths` 结构性不可达**。这不是缺陷，是分区类型的已知后果；人类已裁定**不改类型**、**不退回用户态**。**代价**：依赖层②的功能**本版本不可用** —— Explorer/Shell 的卷呈现、`Format-Volume`/`format` 入口、`Get-Partition` 的 `AccessPaths` 全部落空。⇒ 这些是**已知限制**，不是「以后再说」；提升为可用必须重开产品决策，不能顺手改类型绕过 |

### F.DRV.02 基础读写可用

| 项 | 内容 |
| --- | --- |
| 输入 | 已挂载的 StFS 卷 |
| 输出 | 创建/写入/读回/删除，内容逐字节一致 |
| 判据 | 写 N 字节 → 读回 sha 一致；跨重启仍一致 |
| 状态 | ⚠️ 写入在宿主侧验过，真机因 F.DRV.01 未通过而**无法验收** |

### F.DRV.03 不蓝屏 / 不冻死

| 项 | 内容 |
| --- | --- |
| 设计依据 | `原始设计语言.txt` 八「不允许蓝屏警告」 |
| 判据 | 摘-挂循环 ≥20 次无冻死；错误注入下只返回错误码，不崩 |
| 状态（2026-11-11 真机） | ❌ **不是冻死，是「同会话内摘了之后挂不回来」**（T4 实测 20/20 INCOMPLETE） |
| **真缺陷形态（T4 原始记录）** | 每轮 `off_offline=True off_openable=False off_link=48` → `on_offline=False on_openable=False on_link=48`，`verdict=INCOMPLETE`。**offline 成功后，online 不会重新触发 `IRP_MN_MOUNT_VOLUME`（`MountCalls` 不涨）**，而**重启后 D: 立刻可用、前一轮写的文件还在** ⇒ 设备与盘上数据都没坏，是**恢复路径没有主动重新认卷**。 |
| 根因判断（待验证） | 正常卷靠 volmgr 在 disk online 时**新建卷 devnode** 来触发重新挂载；**0x7F 没有卷 devnode**（层② 结构性不可达，见 F.DRV.01「已知限制」）⇒ **没有任何东西会再广播一次**。⇒ 恢复必须由**我们主动再宣告 / 再使能接口**，否则同一会话内永远回不来。 |
| 判据（补齐） | ① 每轮 `off` 与 `on` **两半都成立**（`off_openable=False` 且 `on_openable=True`），20/20；② `on` 之后能建文件读回 sha 一致；③ `MountedDevices` 条目数守恒（已过：2→2，`STFSVOL1` 仅一条字母 ⇒ 无泄漏）；④ 全程无冻死/蓝屏。**现只有 ③ 过，① 与 ② 全红。** |
| **成功侧诊断面是空的（缺口）** | 现状：`Mounted` 只有挂载路径写、且被**每一次尝试**（含无关设备的拒挂）覆盖 ⇒ last-writer；**没有「成功挂载次数」**。⇒ 摘挂循环无法用内部键判「这一轮到底挂上过几次」，T4 的 INCOMPLETE 就是这个盲区的直接产物。待加键见本节末。 |
| **① 成功侧键已实现（2026-11-11 · build d550b679，零行为）** | `MountOkN`（成功次数，**仅 DriverEntry 清零**，判增量）、`MountOkSeq`（最近一次成功的 epoch 秒，覆盖不累加）、`MountLive`（**实时** 0/1；成功=1，拆除引用 / FSCTL DISMOUNT / CTL RELEASE =0；**失败不无条件写 0**，只在 `g_stfs_mounted_dev==NULL` 时清，否则记 `MountLiveKeep` —— 防止无关设备的拒挂广播染红在挂的卷）、`MountLastRc`（最近一次挂载动作的 NTSTATUS）。 |
| **死键分类（2026-11-11 现场归纳 · 四类）** | `A. 布尔当次数`：`MountCalls` / `MountPtBeg` / `ProvLinkAdd` 都是常量 1（`StfsWinProvMark/StfsWinDiag(name,1u)`），读的人会当成次数。真计数是 `MountTry` / `MountPubLinkQ` / `ArriveLink`。 `B. 派生常量当证据`：`MountPtLinkLen` 恒 48（= `\??\Volume{` 10 + GUID 38），每次从 uuid 现算，从不反映链接是否建立。 `C. 条件写导致失败态无值`：`LnkResolveRc` 原只在 `MountPtSeen=1` 且 `mount_letter!=0` 时写 ⇒ 最想看的失败态反而没值。⇒ 纪律：**诊断键的写点不许用「只在成功时记」的条件包裹**；失败态才是证据来源。 `D. 无区分力的探针`：`DosResolveRc` 在健康基线与 offline+online 后**同为** `0xC00000BA` ⇒ 值在，但不含信息。⇒ 造键第三问：**这个键在最想看的失败态下会写出与健康态不同的值吗？** || **⚠️ 死键更正：`MountCalls` 是布尔** | 源码是常量 1（每进一次挂载分支就写 1）⇒「多次采样恒为 1」是设计使然，**不能**证明「online 后没有重新广播」。真次数键是 `MountTry`（每个 MOUNT_VOLUME IRP 过闸 +1，从不清零，判增量）。**据此推翻 H1 的定案证据**：同映像 15:34→15:38 `MountTry 6→12`，同期 `CapacitySectorsLo=32768`（无名 16 MB）⇒ 更像「广播来了但来的是错设备」。 |
| **（a)(b) 已实现（2026-11-11 · build df179aaa，零行为）** | (a) `MountLive` 加**身份守卫**（只有 `g_stfs_mounted_dev==d` 才清，否则 `MountLiveKeep=2`；与 `StfsWinFreeDev:2346` 一致）；`LnkResolveRc` 改**无条件**（无自有字母时写 `0xFFFFFFFF`＝未测≠失败）。(b) `PubRunN`（**量**，仅 DriverEntry 清零）、`PubSeq`（**覆盖**，epoch 秒）、`PubRc`（**覆盖**，0=本次到 stage6，1–5=停在该档）、`DosResolveRc`（**覆盖**，内核 `IoGetDeviceObjectPointer("\\??\\<字母>:")` 的 rc）+ 伴随键 `DosLetter`（让 rc 可解码）；`MountLiveKeep` 区分 1=别的设备挂载失败 / 2=过期设备拆除。**(c) 未做。** |
| **（c-1) 发布流水线键已实现（2026-11-11 · build 67c482a3，零行为）** | `PubQueueN`（**量**，仅 DriverEntry 清零，真排队次数）、`PubQSkip`（**覆盖**原因码：0=已排 1=参数空 2=MountPt 开关关 3=同一 d 重复排队）、`PubWorkerN`（**量**，worker 进入次数；`MountPtWork` 是常量 1 不许当次数）、`PubWorkSkip`（**覆盖**原因码：0=已进 publish 1=remove-lock 失败 2=stop 或未 opened 3=d 无效早退）。**4 个而不是 1 个**：从「挂载成功」到「publish 真跑」之间有 **6 个跳过点**（排队侧 3 + worker 侧 3），只加一个只能回答「排没排」。 || **`DosResolveRc` 已判为第四类死键（勿用作信号）** | 健康基线与 offline+online 后**同为** `0xC00000BA` ⇒ 无区分力。但它反证了一条更重要的前提：`0xC00000BA` 只可能由本层 CREATE 产生 ⇒ 那个时刻 `\??\D:` **仍然解析到了我们的卷设备**⇒ **「重挂时没人重建 `\??\D:`」这个前提不成立** ⇒ 用户态打不开的原因不在链接层。维持「先不改行为」。 |
| **★噪声源查明：那个「无名 16 MB 设备」= 系统盘 Reserved/MSR 分区**（2026-11-11） | 现场 `CapacitySectorsLo=32734` / `32768` 与 disk0 的 Partition1（16759808 B ÷512 = **32734**）、Partition3（16777216 B ÷512 = **32768**）**逐扇区对得上**。⇒ 它不是谁造出来的怪设备，是**系统盘上本来就没有文件系统的 Reserved 分区**；`TgtNameLen=0`、`Oem4=0` 都符合。⇒ 盘 offline 期间 `MountTry` 4→6→12 的那些广播**不是给我们的**，是存储栈重扫/VDS 枚举反复打开那些分区造成的；我们的 VBR 门每次都正确拒绝（`MountNotStfs` 在涨）。**⇒ 判读纪律**：`CapSec` 不在 {83000000} 的采样一律**不是本卷**，`MountOem4/MountFailRc` 也随之不可用。 || **★恢复入口被自己掐断：设备名每次挂载都变 ⇒ `\??\D:` 悬垂**（2026-11-11） | `StfsWinDevName:3839` 用 `InterlockedIncrement(&StfsWinDevSeq)` 生成 `\Device\StfsVolume<N>` ⇒ **N 每次挂载 +1**。MountMgr 把 `\??\D:` 建成指向**那一次**的设备名；卸载删设备后链接悬垂；重挂后新设备叫 `<N+1>` ⇒ 用户态开 `D:` **在名字解析阶段就失败（0xC000003A）**，**根本到不了分区 PDO** ⇒ 不会产生 `MOUNT_VOLUME`（这正是点火实验 `B_delta=0` 的原因）。⇒ 所以「恢复不可靠」应改写为「**恢复的入口被命名方式掐断**」；候选修法 = **(c) 设备名由盘上 uuid 派生且稳定**（风险：同名冲突时须「同名重试 + 有界等待」而不是换 seq）。 |
| **★C1 已实现：卷设备名固定（2026-11-11 · build 1ba1932b，**行为变化**）** | `StfsWinDevName:3826` 名字改为固定 `\Device\StfsVol`（去掉序号；二进制已核旧名 `\Device\StfsVolume` 不存在）；冲突重试从「换 seq」改为「**同名重试 3 × 100 ms**」，仍冲突 ⇒ `DevNameBusy=1` + 挂载如实失败（绝不偷偷换名，否则等于把 `\??\D:` 悬垂带回来）；`DevSeq`/`DevCreateSeq` 注释改义（只表示第几次建设备，判挂载次数用 `MountOkN`）。文件名注释写明 **C1 = 单卷模型的显式声明**，多卷需求出现时改 C2（uuid 派生，需在 `IoCreateDevice` 前从总账 v2 扩展取 uuid）。验收：① 首次开机不退化；② **重挂后 `D:\` 可用**（唯一目标）；③ 重挂后 `DosResolveRc=0xC00000BA`（解析到我们设备）而不是 `0xC0000034`；④ 若②假而③为 0xC00000BA ⇒ 悬垂不是唯一原因，转查 MountMgr 是否重建链接。 |
| **★DUP 闸门已实现（2026-11-11 · build 692359f1，**行为变化**）** | 挂载入口（child-skip 之后、`MountCalls/MountTry` 之前）加「同一 target 已挂 ⇒ 显式 no-op」：`cur->opened && cur->pnp_state<2 && cur->target==target` ⇒ `MountDupN++` + 回 `STATUS_UNRECOGNIZED_VOLUME`（**不用 SUCCESS**：该 IRP 的 VPB 我们没初始化，回成功等于拿状态说谎）；否则记 `MountDupStale++` 并**放行**（陈旧指针不许挡住真重挂）。缺陷背景：本函数原来**没有任何「这个目标已挂过」的检查** ⇒ C1 之前（名字带 seq）重复 MOUNT_VOLUME 会**建成第二台设备**，`vpb->DeviceObject` 被后一次覆盖，前一台既没卸载也没人指向 ——「`\??\D:` 永远指向最老那台」的候选根因。 || **⚠️ 查清 DevNameBusy 的两台候选（2026-11-11）** | ① 自己卷的**重复挂载**（同 target）→ 被 DUP 闸门挡住；② **16 MB Reserved 分区**的 spurious 尝试（不同 target）→ **挡不住**，因为 VBR 身份门在 `StfsWinOpenVolume` 里（`stfs_win.c:2928-2954`），而它在 `IoCreateDevice` **之后**才调用 ⇒ spurious 尝试也先建成 `\Device\StfsVol`、再被 VBR 拒、再删 ⇒ 期间持有名字 ⇒ 真挂载撞名 → `DevNameBusy`。⇒ 下一轮单变量 = **身份先于设备**（`WinRawIo(FALSE,target,...)` 在建设备前读 LBA0 验 OEM）。 |
| **★身份前移已实现（2026-11-11 · build 58453952，**行为变化**）** | 把 OEM4 校验从 `StfsWinOpenVolume`（`:2933` 一带）**前移到** `IoCreateDevice` 之前：`WinDeviceSectorSize(target)` + `WinQueryBytes(target,&bytes)` ⇒ `MaxSectors=bytes/512`（**真容量**）⇒ `WinRawIo(FALSE,target,vbr512,0,1,...)` 查 OEM4；非 StFS ⇒ `MountNotStfs=1`+`MountVolRc=0xC000014F`+**直接返回，不建设备**。取不到真容量 ⇒ `MountIdEarlySkip=1`（`WinQueryBytes` 失败）/`=2`（预读失败或超时）⇒ **不预读、退回旧路径**，绝不编假容量。晚门保留作纵深防御：进块写 `MountIdLate=1`（布尔，非计数），拒绝记 `MountIdLateRej=1`，**不再写 `MountNotStfs`/`MountOem4`**。背景：DUP 验收证实 `MountDupN/MountDupStale` 全 absent ⇒ **重复挂载从未发生** ⇒ `DevNameBusy=1` 全部来自 16 MB Reserved 分区的 spurious 尝试（VBR 门原来在建设备之后，spurious 尝试会先占名字）。验收预注册：`DevNameBusy=0` 且 `MountIdEarlySkip` 不出现 且 `MountIdLate≥1` ⇒ 早门生效；若 `DevNameBusy=0` 但 `MountIdEarlySkip=1/2` ⇒ **本轮等于没改**（假绿防线）。 |
| **待加键（(c-2) 恢复路径 + 拆除侧，未实现）** | 原则：**把「最后一次成功」与「最后一次尝试」拆成两族**，任何 last-writer 键都不许单独当状态。① 成功侧：`MountOkN`（since boot 成功次数）、`MountOkSec`（最后一次成功的 epoch 秒）、`MountOkCapLo/Hi`（成功目标的容量扇区，与 `CapacitySectorsLo`=最后一次尝试区分）、`MountOkDevLo`（成功目标设备对象指针低 32 位，同启动内可判「是不是同一台设备」）② 拒绝侧：`MountRejN`、`MountRejCapLo`（一眼认出那个无名 16 MB）③ 拆除侧：`VolDownN`、`VolDownRc`（摘挂循环缺的另一半）④ 恢复侧：`RemountTryN`、`RemountRc` —— **现在根本没有「主动重新认卷」这个动作，所以恒 0 本身就是「没做」的证据**。落点：成功在 `stfs_win.c:7090`（`Mounted=1` 旁）、拒绝在 VBR/身份门 `MountNotStfs` 旁、拆除在 `StfsWinReleaseVolumeRefs`/`StfsWinMountDevUnregister`、恢复钩子挂在 provider 的 PnP 面（`StfsWinProvPnp` 已处理 REMOVE/SURPRISE，可加 START/online 时重发 ARRIVAL + `IoSetDeviceInterfaceState(TRUE)`）。**判据用法**：一轮摘挂后 `MountOkN` 必须 +1、`VolDownN` 必须 +1，任一不涨即该半未成立。 |
| 已知修掉的蓝屏点（2026-11-11 · build 530） | **未初始化就使用的 UNICODE_STRING**（`StfsWinMountPtPublish`：旧 GUID 建点段被 task-24 撤掉时把初始化一起撤了，只剩使用点）。`StfsWinMountMgrScanAll` 只在 `link->Length != 0` 时比较 ⇒ 栈垃圾一旦非零就拿**野指针**做 `RtlEqualMemory` ⇒ 任意内核地址读。每次挂载 2 s 后都会走到。已显式清零 + 按盘上 uuid 重建名字。**同族症状**：`MountPtQLinkRc=0xC000000D` 不是"查询被拒"，而是 `link.Length==0` 走假值分支 ⇒ 「按我们自己的链接名查」这条诊断从未真正执行过（假绿变体）。 |
| 同族扫描（2026-11-11，只扫挂载发布段） | 编译器数据流：`-O1 -Wconditional-uninitialized` 全文件，HEAD 检出 2 处（`qrc` 在发布段、`areq` 在 CREATE 卷根路径），当前树剩 1 处（`areq`，见下）。结构体局部变量扫描：HEAD 1 处（就是 `link`，已修），当前 0 处。粗粒度全量：18 个候选逐条核过，全是取地址/强转/sizeof/`RtlZeroMemory`。**剩 `areq`（`stfs_win.c:8061`，不在本功能体写域）**：卷根/相对目录打开时复制了未填充的 `areq`，按现有判据推不出可见后果（该路径强制 `sh_*=1`、`acc_*=0` 语义），但属同类 UB，建议由 create 路径 owner 补 `RtlZeroMemory`。 |

## 四、第二批：数据完整性

| ID | 名称 | 设计依据 | 状态 | 备注 |
| --- | --- | --- | --- | --- |
| F.40.01 | R-16 提交链屏障 | `40/README:460-472` | ⚠️ | 代码已接（`stfs_win.c:3065`），真机 `FlushCount=1` 但写入增量未采 |
| F.40.02 | 提交点原子性（掉电） | `40/FREEZE:580` | ⚠️ | 宿主侧有注入用例（含戊组），真机未做 |
| F.50.01 | 日志重放 | `50/README` | ❓ | 未核 |
| F.40.03 | 快照/子卷 | `40/meta.h` | ❓ | 未核 |

## 五、第三批：回收与自恢复（同一链的两端）

| ID | 名称 | 设计依据 | 状态 | 备注 |
| --- | --- | --- | --- | --- |
| F.70.01 | B10 脚印生产（`stfs_defrag_block_footprinted`） | `70/FREEZE:314-336` | ⚠️ | 实现有，**零生产调用者** |
| F.70.02 | B10 冷却闸门（`stfs_cooling_gate_eval`） | 同上 | ⚠️ | 同上 |
| F.50.02 | 载荷链接（`stfs_journal_payload_link_append_chain`） | `50/journal.h §3c` | ⚠️ | 同上 |
| F.40.04 | 回收走 B10（不走 object_free 直调） | `40/小文件合并-设计说明:56-59` | ❌ | 设计明令「不新增旁路」；`2aee2de` 已撤（`9a74ea8`） |
| F.40.05 | 30 天宽限执行（sweep 触发） | `40/meta.h:1284-1295` | ❌ | sweep 实现有，**生产零调用**；触发时机**无设计依据**（U1） |
| F.40.06 | 删除形态（逐层渗透 vs 整块蒸发） | 原始设计语言 §四 vs D11 | ❓ | **D11 未裁定** |

## 六、第四批：设备协同

| ID | 名称 | 设计依据 | 状态 | 备注 |
| --- | --- | --- | --- | --- |
| F.30.01 | S.M.A.R.T. 协同 | `原始设计语言:61` + 抢救稿:177 | ⛔ | 定调要求，驱动零接线 ⇒ 必须修 |
| F.30.02 | 坏道规避 | 原始设计语言 §七 | ❓ | 未核 |
| F.30.03 | discard/TRIM（S2） | `30/storage.h:659-682` | ⛔ | T19 假绿；驱动 `caps=0` |
| F.30.04 | 事件上报 | `30/storage.h:251` | ⚠️ | 无赋值，降级无 diag |
| F.30.05 | 30 层 stats 可观测 | `30/storage.h:284` | ⚠️ | 15 个计数器产品不可见 |

## 七、第五批：性能（最后做）

| ID | 名称 | 状态 | 备注 |
| --- | --- | --- | --- |
| F.40.07 | 批数据写（io_scratch） | ✅ | 277→29 ops，扇区数一字不差 |
| F.40.08 | 一次走链合并 | ✅ | 16→14 |
| F.40.09 | 读映射复用（422× 读放大） | ⚠️ | 只解决 10×，根因 `file_map_validate` |
| F.40.10 | 连续元数据簇合并 | ❌ | 需写回语义，等屏障门 |

## 七点五、动手前的五问（2026-11-11 新增，硬性）

> 起因：一天内把「没接上」当成「没做过」重复了三次 —— 回收站接了旁路、提议改 0x7F（做过被否决）、
> 把 journal 所有权当成缺失（设计早定了 40 所有）。

**而且：本项目由 AI 编写，注释密度高于多数人工项目的 README —— 注释本身就是第一手线索。**

```
① 注释里有没有写这件事？（优先搜「尚未」「不接」「暂不」「已被证明」「不新增」「只允许」）
② 设计里有没有明确定过？（设计总纲 / 原始设计语言 / FREEZE / README）
③ 有没有做过后来被撤/被否决的记录？（git log 含 revert、handoff、AUDIT）
④ 有没有做了但没接上的证据？（不接 ≠ 没做）
⑤ 五条都「没有」⇒ 才算新工作
```

**今天所有决定性发现都来自注释**：`stfs_win.c:249-252`（0x7F 不建 devnode ⇒ 整条根因）、
`:245-247`（CREATE_POINT 恒 0xC000000D ⇒ 否决理由）、`journal.h:173/223`（40 是所有者）、
`40/小文件合并:56-59`（不新增旁路）、`stfs_win.c:67-68`（只读时代遗留）。

| 结论 | 处置 |
| --- | --- |
| 做了但没接上 | 必须修（不是待排期） |
| 做过了被否决 | 不是缺口；写下否决理由，防重犯 |
| 根本没做过 | 才算新工作 |

## 八、执行纪律

```
1. **一个 agent 只做一个功能体**，写入域互不重叠
2. 每个功能体先写文档（本表填一行），再动手
3. 判据必须含**反向自检**：故意去掉实现 ⇒ 判据必须 FAIL
4. 接口变更必须改本表，不许偷偷改
5. 根基（F.DRV.01/02/03）未通过前，不启动第三批以后的接线
6. **诊断键的价值不在它有值，而在它能被解码成可核对的事实**（2026-11-11 人类裁定）
   设计新键时必须先回答：「拿到这个数，能不能还原出原物？」不能 ⇒ 那是死键。
   正例：`MountPtMatchSym0=4456540` → UTF-16LE → `\Dos` + `SymLen=28 B` → `\DosDevices\<X>:`，
   于是「系统已分配盘符」从猜测变成事实。反例：`MountPtQLinkRc=0xC000000D` 看着像一个真状态码，
   实际是 `link.Length==0` 的假值分支 ⇒ 那条诊断口径**从未执行过**（同族：`replayed=4` 的零写）。
7. **降级判据 ≠ 放弃功能**：判据可以因结构性不可达降为「可选证据」，但**代价必须登记**
   （见 F.DRV.01「已知限制」：Explorer/Shell/Format-Volume 本版本不可用）。不许静默降级。
8. **外部行为矛盾时，先找「共享的失败出口」**（2026-11-11，F.DRV.01 实证）
   不要逐个现象分别归因。先问：有没有**一个**公共出口能同时解释两者？
   本例：`IoGetDeviceObjectPointer` 是 MountMgr 打开卷用的**同一个 API**，
   它在我们的卷上回 `0xC00000BA`（我们自己的 root-decide 拒的）⇒ 所有用设备指针的
   调用方都会失败 ⇒ 一句话解释「MountedDevices 里有映射、但卷打不开」这个看似矛盾的组合。
   反例（不许再用）：把「名字在但打不开」拆成「链接没建 + 权限问题」两条独立缺陷各自修。
9. **last-writer 键不能当状态键**（2026-11-11，F.DRV.01 实证）
   `Mounted` / `MountOem4` / `MountFailRc` / `CreSt` / `UmCreSt` 都是**最后一次写它的人**留下的值。
   现场：一台**卷可用、能写、sha 对**的机器上，一个**无名 16 MB 设备**的挂载广播
   （`CapacitySectorsLo=32768`、`TgtNameLen=0`、`MountOem4=0`、`MountVbrRc=-999`）
   把这三条键全部染红 ⇒ 差点把「能用」判成「不能用」。
   ⇒ 判据只认**外部可观测结果**（`dir` / `vol` / 建文件读回 sha）；内部键只作归因，且必须与
   「同一时刻的实际 IO 能不能成」交叉核对。
10. **跨启动的键只能判增量，采样必须带启动标记**（2026-11-11，F.DRV.03 实证）
   diag 键是**注册表持久**的：静态变量在 DriverEntry 归零，但**本轮没被写过的键仍是旧值**。
   现场反例：同一次采样里 `MountOkN=1` 而 `MountTry=0` —— 在本代码里不可能同时为真
   （MountTry 在成功之前就 +1）⇒ 至少一个跨了启动 ⇒ 该轮「X 没有涨」**不能**推出「X 没发生」。
   ⇒ 硬规则：① 每次采样必须带 `FsdBootSec`（驱动加载时写）；② 只判**两次采样之间的增量**；
   ③ 「量」键两次都不动且 `MountTry` 也不动 ⇒ 本轮没有挂载发生，全部读数作废。
11. **观测者效应：会 open 设备的探针，可能触发它要观测的事件**（2026-11-11，F.DRV.03）
   `IRP_MN_MOUNT_VOLUME` 由 I/O 管理器在「有人打开一个 VPB 未挂的卷设备」时广播。
   所以任何在驱动里 `IoGetDeviceObjectPointer(...)` 的诊断探针，都可能**自己点着一次挂载**：
   现场 `MountTry` 出现 +4~+6 的轮次，怀疑就是 publish worker 里那几次探针打开造成的。
   ⇒ 纪律：加任何「打开设备」的探针前先问 **这个探针会不会触发它要观测的事件？**
   ⇒ 自检判据：**健康基线（卷挂着）时 `MountTry` 必须平**；它自己往上走 = 探针在自激，停用该探针。
```

## 九、当前最该做的一个

**F.DRV.01** —— 因为：

```
它挡着所有真机验收（读写、屏障、掉电、回收全部无法在真机上验证）
它缺口明确（答端齐、缺宣告）
它判据外部可观测（mountvol 能不能列出来）
它符合「最简单可读可写可用」：不改分区类型、不退回用户态，只补一个宣告
```