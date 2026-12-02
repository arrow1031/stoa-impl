# `tools/vm/` — L2 前置冒烟：真固件 × 真块设备

> **归属**：`tools/**` 属**共享工程工具**（底层/协调），不属任何开发包交付面。
> **它不是 `B0` 驱动**，也不是 `B0` 的替代品。它只回答一个问题：
> 设计稿 §12.2 的复用链「**主总账 → 引导文件表 → 内核文件**」在**真 UEFI 固件**下
> 经 `EFI_BLOCK_IO` 读**真 StFS 镜像**时，是否成立？——而这条链**只用到包 20**。

## 一、为什么值得单独做

`B0`（EFI 只读驱动）的价值全在"固件里能跑"。若把 L2 一次性压在 `B0` 上，
一旦失败就分不清是**包 20 的平台包装**错、还是 `B0` 自己的协议实现/三阶段状态机错。
本冒烟先把**包 20 那一段**在真固件里钉死，于是 L2 的剩余风险面**只剩 `B0` 自身**。

## 二、组成与运行

| 文件 | 角色 |
| :--- | :--- |
| [`uefi_probe.c`](uefi_probe.c) | 自含 UEFI 应用（零 EDK2 依赖）：枚举块设备 → `stfs_sp_uefi_attach` → `ledger_parse` / `boot_table_parse` / `kernel_read` → 打印判定标记 |
| [`../../verify/vm_smoke.py`](../../verify/vm_smoke.py) | **运行器**：建镜像 → 编译探针 → 起 QEMU+OVMF → 抓串口 → 判标记；含**负对照**一轮 |

```bash
# 需要：zig / QEMU / OVMF（见下），以及已构建的宿主工具
python verify/vm_smoke.py
```

**工具链定位**（`verify/stfs_pkg.py` 的 `find_qemu` / `find_ovmf`）：
环境变量 `QEMU` / `OVMF_CODE` / `OVMF_VARS` → `PATH` → `<仓根>/.tools/**` → `../.tools/**`。
本机部署位置（**按用户要求不落 C 盘**，且 `.tools/` 已 gitignore）：
`F:\Workspace\.tools\qemu\qemu-system-x86_64.exe`、`F:\Workspace\.tools\ovmf\edk2-x86_64-code.fd`（+ `edk2-i386-vars.fd`）。

**缺工具链时明确报错、不静默跳过**（"要求了却没做，不许静默跳过"）。
同理，本冒烟**不进 `run_all.py`**：CI runner 没有 QEMU，硬塞进去只会变成一个永远被跳过的阶段。

## 三、判据（**当前 290 项**，0 失败才算过）

> 判据集是**长出来**的：L2-pre 首版 **15 项** → `40`/`50` 上真固件（检查点 / 中断 / 重放、计时锚点、
> 分片读故障注入）→ `60`/`70` 真机接线 → `D0`「分区 + 按偏移打开」取证 → `D0` **格式化入口产出的卷**
> 按偏移打开（`AC-D0.24` / `AC-D0.25`，健康轮与降级轮都在场）。
> **扩充时原断言逐字保留**（协调独立核验：`vm_smoke.py` 删除 0 行、字符串丢失 0）。
> **收尾批（2026-09-27，净增 6 项 → 274）**：① **片内坏道**（注入区间只覆盖区域内**一个簇**的
> 簇内扇区，区域仍**声明可读**）⇒ 同片的兄弟日志区存活、诊断**点名坏簇 1056**，且**存活集严格
> 宽于整片坏**（`shard partial` / `partial_beats_decl` / `partial_nodes_extra`）；② **计时量尺
> 回绕补偿**（`WIRE 50 clock wrap_modulo=` / `wrap_comp=` 自述 + 三个规模点**逐点**自述 `wrap=`，
> 快介质下 `wrap` 全 0、慢介质（`--throttle-iops 200`）下 `wrap=1` 的那次耗时不再是 0）。
> **尾巴批（2026-09-27，净增 **16** 项 → 290）**：① **W1 输入侧坏簇探测**——30 的簇级坏道查询
> （`stfs_st_cluster_is_bad()`）**只对真读失败过的簇**报 `bad=1`，50 以 `bad_probe` 消费；
> ② **W2 盘面区域划分**——`stfs_st_zone_plan()` 是**唯一所有者**（50 只消费并核验 `zone_table`），
> 真几何下 `sum_clusters == total_clusters == 23878`、`segments=2`。**扩充时原断言逐字保留**
> （协调独立核验：`vm_smoke.py` 删除 **0** 行）。

- **健康卷全链**：固件里认出 StFS 卷（`ledger version` / `cluster_size` / `secondary_lba` /
  `boot_table_lba`）→ 引导表 1 条 → 指向内核 `LBA 70000` / `size 1536` →
  `kernel_read` 成功 → **固件侧独立复算 CRC32C** 与引导表字段一致。
- **负对照（必须有牙）**：篡改**主总账**一字节后重跑 ⇒ 固件里必须看到
  `from_secondary=1`（如实上报降级），且**降级后链路仍然走通**。
- **片内坏道（收尾批 A 项，加性）**：`stfs_vm_io_fault_arm()` 只覆盖**区域 1 内簇 1056 的簇内
  扇区**（`region1_lo..region1_hi` 是整片，`partial_lo..partial_hi` 是片内**一个**簇）⇒ 50 只丢该
  日志区、同片的 A(1024) 与另一支 C/D 全数在册（`nodes_total` 4 对整片坏的 3）；若哪天把
  "实测到的单个坏簇"当成整片不可读处理，存活集差异判据 `partial_beats_decl` 必红。
- **计时量尺回绕补偿（收尾批 E 项，加性）**：ACPI PM_TMR 是 **24 位**（3579545 Hz ⇒ ≈4.69 s
  回绕一次）；`wrap=1` 时按 `ticks = (2^24 − t0) + t1` **补偿**，**仅** `clock kind=1`（`kind=2`
  的 `GetNextMonotonicCount` 是 64 位单调计数器，不回绕 ⇒ **不补偿**）。回绕**逐点**自述
  （不是全局粘性），于是"耗时随规模单调上升"在慢介质下仍可核对。
- 标记：`StFS-VM-PROBE OK` / `StFS-VM-PROBE FAIL <原因>`；
  **QEMU 的退出码不参与判定**（固件自己会退出，码不可靠）。

## 四、决策 D4：用"量尺"对照，而不是读规范文本

探针里有一把**独立量尺** `probe_spec_media_t`：把同一个 `media` 指针按**规范布局**再解释一遍，
与包 20 的读法对比。这不是洁癖，是**已经抓到过真缺陷**：

- 包 20 的 `stfs_efi_block_io_media_t::last_block` 曾写作 `uint32_t`（偏移 20）；
- UEFI 规范的 `EFI_BLOCK_IO_MEDIA.LastBlock` 是 `EFI_LBA`＝**UINT64**（偏移 **24**）；
- 后果：真固件里容量恒为 `(0+1)*sectors_per_block` ⇒ `kernel_read` 的范围检查判
  `STFS_ERR_INVALID_ARG` ⇒ **固件读不到内核文件**；
- 实测对照（128 MiB 镜像）：规范布局 **262144** 块 ↔ 旧定义 **1** 块。
  修正与追认见 `20-兼容层与安全路径/FREEZE.md` §0.1 末两行；防回归用例见包 20 的
  `test_uefi_media_spec_layout`（**金标准字节镜像**，与本结构体成员序无关）。

> 教训：包 20 原来那条 `STFS_STATIC_ASSERT(offsetof(last_block) == 20)` 断言的是
> **本结构体自洽**，而假 media 又用同一结构体构造 ⇒ 测试镜像了缺陷。
> **断言的字面量必须来自外部规范/夹具，否则它没有牙。**

## 五、本冒烟暴露的 `B0` 前置（写进 B0 开工清单）

1. **`__chkstk`**：x64 Windows ABI 下栈帧 > 4 KB 的函数会引用它；包 20 的
   `stfs_sp_uefi_io()` 有 4 KB 栈缓冲 ⇒ `B0` 链接时需自带实现（EDK II `BaseLib` 已有）
   或由包 20 评估改为静态缓冲。
2. **`_fltused`**：MSVC ABI 的"用过浮点"标记，UEFI 目标链接时需要。
3. **包 20 的阶段 4 只编译不链接** ⇒ 上述两类问题它在自己的验收里**看不见**；
   `B0` 必须**真链接一次**（本冒烟就是那次真链接的最小版）。

## 六、已知未覆盖（不要误当成"已验证"）

- **写路径**：本冒烟只读（只读镜像 + 只读链）。写入/挂载属 `B0` 之后的正式测试。
- **分区表**：不需要。QEMU 的 VVFAT 把宿主目录当 FAT 盘给固件（放 `.EFI` 应用），
  StFS 镜像作**第二块裸盘**由 `EFI_BLOCK_IO` 直读；整盘分区表 + "按偏移打开"
  （`stfs_sp_user_open_at`）是 **L3/实机**前置。
- **EFI 文件系统读取**：`B0` 需要"从 ESP 读配置/内核文件"的能力，本冒烟不经 ESP 读 StFS 数据。
