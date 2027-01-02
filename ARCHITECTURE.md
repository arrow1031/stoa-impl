# 架构（Architecture）

> **English abstract** — StFS is a copy-on-write, log-structured file system for modern hard drives. Its stack separates compatibility/safe paths (20), storage (30), metadata engine (40), logging & recovery (50), cross-file area (60), file blocks & allocation (70), translation/hot cache (80) and program-folder optimisation (90). Package 05 assembles the public ABI and kernel subtable; the Windows kernel driver translates FSD/IRP traffic into those calls and never touches the on-disk format; A0 is the user-mode Windows boundary, B0 is the UEFI read-only driver, D0 handles partitions/volumes and C0 is an experimental compression engine. The predictor (L1+L2) is strictly in-memory, tag-checked and disabled-neutral. This document is in Chinese.

本文说明 StFS 的分层、盘上布局、读写路径、日志与恢复、预测机和驱动 ABI。设计原稿的三条最高原则是：**为现代机械硬盘设计、翻译层最小化、一切以可验证的判据为准**；实现中所有取舍都回到这三条。

## 1. 设计原点

StFS 的最早设计语言可以概括为十条：

1. **只面向现代机械硬盘**：碎片整理随压缩转移完成，不把闪存 FTL 当作前提。
2. **模块化，翻译层最小**：驱动只把 API 请求译成文件系统指令，把指令译回 API；不处理业务逻辑，不碰盘上格式。
3. **日志按文件夹树分层**：根记录偏移 + 摘要；中间层记录偏移与文件夹级操作；底层文件夹记录文件级操作，簇级操作回归顶层。
4. **跨文件操作先落跨文件区**：开始分发时留痕，完成后抹除转译条目并在总区记转移完成，中断可恢复。
5. **删除按树标记 + 空闲向下渗透**：复杂目录删除只标记整棵树，再由后台择机回收；回收站语义挂在删除路径上。
6. **写入尽量连续 + 预留**：为大文件顺序写预留连续区，减少机械盘寻道。
7. **64 位簇号、纯自适应规模**：上限不靠硬编码常量，防呆界限由卷的实际簇数决定。
8. **坏道规避 + SMART**：分片坏道位图、读错误写修复、SMART 归一化与事件上报。
9. **EFI 只读驱动**：固件阶段也能读卷，供引导链与恢复使用。
10. **GATE 机制**：判据不过不上；文档、测试、实现三者不能各说各话。

## 2. 分层与依赖方向

依赖方向是单向的（`verify/check_deps.py` 强制 A~F 级规则），上层只能经公开头调用下层：

```
 windows-driver (.sys)        B0-EFI只读驱动        tools/（宿主工具）
         │                          │                      │
         └──────────────┬───────────┴──────────────────────┘
                        ▼
             05-API装配层（stfs.h ABI + 内核子表）
                        │
   40 元数据引擎 ◄──► 50 日志与恢复 ◄──► 60 跨文件区
        │ ▲                │
        ▼ │                ▼
   70 文件块与分配     80 翻译层与热缓存      90 程序文件夹优化
        │
        ▼
   30 存储抽象层
        │
        ▼
   20 兼容层与安全路径
        │
        ▼
   设备（真实盘 / 卷 / 镜像 / UEFI Block IO）

   D0 卷与分区管理 · C0 压缩引擎（实验） · E0 引用计数
```

| 层 | 职责 | 关键点 |
| :-- | :--- | :--- |
| **05 API 装配层** | 把各包能力装配成 `stfs_api_v1_t` 与内核子表（`stfs_kernel_*`） | 42 个公开成员；内核子表 616 B（46 必需 + 29 可选）；未装配成员显式为 `NULL`；aarch64 弱内存序客机门禁 |
| **20 兼容层与安全路径** | 盘上布局 v2 唯一实现、CRC32C、安全设备路径、按分区偏移打开（S2） | 已冻结；498 项检查；盘面读写必须过范围/对齐/CRC 校验 |
| **30 存储抽象层** | 簇/字节 IO、预留闸门、读错误写修复、分片坏道位图、SMART、区域规划 | 已冻结；2,091 项检查；批量与 ring 机制 |
| **40 元数据引擎** | CoW、事务、总账、主体表、目录索引、映射分片、快照、子卷、回收站、写准备、提交组、预测机 | 全量 15,200 项检查；不透明上下文 3,117,312 B（调用方分配，零内部动态分配） |
| **50 日志体系与恢复** | 三层文件夹日志、检查点、升降层、重放、跨文件区协议 | 主测试 567 项 + 第三批 877 项；失败注入与片内坏道粒度 |
| **60 跨文件区** | 待分发队列、后台分发、移交裁定 | AC-60.1~12；按 LBA 升序写、不落盘负对照 |
| **70 文件块与分配** | 文件夹块、预留、间隔、增长、回收、脚印遥测 | AC 全过；114 项检查 |
| **80 翻译层与热缓存** | 请求转译、责任主体缓存、每卷世代映射 | 已冻结；80-A/B/C + W3/E5 全过 |
| **90 程序文件夹优化** | 程序标记、块内分区、类型识别 | 348 项检查 |
| **A0 Windows 集成层** | Win32 API → 核心的用户态平台边界 | 203 项检查；**不是**内核 `.sys`，两者是独立实现面 |
| **B0 EFI 只读驱动** | UEFI 协议、三阶段引导、句柄交接 | 宿主 220/0；QEMU+OVMF 真固件 57/0 |
| **D0 卷与分区管理** | MBR/GPT 读写、建/删/调、格式化入口 | AC 31/31；S1 159 项；`vm_smoke` 290/0 |
| **C0 压缩引擎** | 压缩/索引原型与度量工具 | 实验面，独立于核心正确性判据 |
| **E0 引用计数** | 共享对象引用计数辅助 | 随核心验收 |

## 3. 盘上布局（格式 v2）

- **卷首固定 32 MiB 兼容区**；最小分区 136,832 扇区（66.8 MiB），最小可用约 32.5 MiB。
- **超级块 128 B**：魔数、版本、几何、根指针、双 CRC、三组特性位、卷标签与预埋区。
- **总账（ledger）**：记录卷级表的位置与版本；挂载时先核验总账，再载入主体表、目录索引与日志根。
- **主体表**：以 `stfs_subject_t` 标识文件/目录/日志等对象；行内存由调用方提供（容量随需求线性扩展），有哈希索引与 DEAD 行池。
- **目录名索引**：哈希桶（1024 桶，行内 `next` 链）把新名查重从 O(N) 行扫降到平均 O(1)；目录链按需增长，链指针严格递增，回环/自环判 `CORRUPT`。
- **文件数据映射**：块链（`next_blk`）与映射分片；按本次读范围校验，缓存 `map-shard LRU`。
- **三层日志区**：文件夹树根/中间/叶日志，记录物理偏移（按簇），子日志位置符合条件时独立分隔以降低“坏道一起死”。
- **跨文件区**：待分发作业与移交记录；完成一项抹一项。
- **快照/子卷/回收站/稀疏/压缩索引**：以元数据对象与特性位表达。
- **唯一格式**：写入只产生 v2；旧 v1 卷返回 `NOT_SUPPORTED`（不是 `CORRUPT`）。

## 4. 写路径

### 4.1 两条路径

```
Windows IRP WRITE
      │  windows-driver: 校验、分片、并发窗口、内存分配
      ▼
stfs_api_v1_t (05)  → 40 元数据引擎
      │
      ├── WritePrep=1 且 ≤ PrepMaxBytes、未 draining、共享组无 pending：
      │      file_write_prepare_begin （解析/预留，分配 token）
      │      file_write_prepare_data  （写入独立 staging，128 KiB 批）
      │      file_write_prepare_commit（一次提交，批量写盘）
      │      —— 失败/超限/新文件首写/共享组 pending 时回退同步写
      │
      └── 否则：file_write → append_fast / overwrite_fast / relayout
             │
             ▼
         CoW 分配新簇 → 修改元数据 → 提交点（D 段准备 / E 段落盘）
             │
         50 日志（文件夹日志 / 跨文件区） → 30 簇 IO（128 KiB 批）→ 20 布局校验 → 设备
```

- **WritePrep（默认开）**：把一次写的准备、取数据、提交三段拆开。准备在锁外完成，token 含约 128 KiB staging 与内容捷径快照（4 KiB 簇下约 175 KB/深度，PrepDepth=8 ⇒ 峰值约 1.34 MiB NonPaged/卷）。顺序与对齐覆盖的满块按最多 32 簇（128 KiB）一批写；首尾跨块仍走 RMW。
- **批写基础**：`stfs_st_write_clusters_headed` 以 `io_scratch`（驱动给 139,264 B，含 128 KiB 批区）为单位合并连续簇写；元数据写另有提交窗口合并（`WcWin`，默认关；1 MiB 负载 28→15 次、4 KiB 19→5 次，写字节不变）。
- **提交组**：默认组宽 8、5 ms 边界；组内多个提交点的 D/E 段合批，pending 时写准备回退旧路径。
- **回退与安全**：`WritePrep=0` 或任一前置条件不满足时逐字走旧同步写；token 分配前先查共享组 pending，避免白分配。
- **覆盖/追加/重布局**：`append_fast`、`overwrite_fast`、`file_data_relayout` 各走对应快路径；工作区状态在入口全字段清零（避免残留字段误走洞末块实体化）。

### 4.2 事务与 CoW

元数据修改先在内存中构建编辑集，经显式提交点落盘：D 段写新对象/日志，屏障，E 段提交根指针/检查点，再释放旧簇。提交失败时整组回滚（`CgRollbackN` 可观测）。每次写入不原地修改在用块；文件数据链变更走重布局，旧链在提交点后释放。

## 5. 读路径

```
IRP READ / file_read → 映射校验（map-shard LRU，按范围带 CRC）→ 块链读取
   → 数据块（30 簇读，坏道/CRC 校验）→ 命中 L1 窗口/预取则直接取缓存
   → L2 应用缓存（镜像/角色）只在标签命中时交付
   → 返回调用方缓冲
```

- **范围校验**：校验成本与本次读范围成比例，并设最小比例下限，防碎片化绕过。
- **L1 预测/缓存**：三个检测器（顺序、步长、区域）+ hashed perceptron / TAGE-lite / 2-bit PHT；64 KiB 写缓冲（dbuf）、映射分片 LRU、目录块缓存、128 条 path-target、2×64 KiB next-window 预取；`cache_epoch` 单调递增防 `txn_id` 回滚误命中。
- **L2 应用负载预测**：每镜像一阶/二阶 Markov、5 类文件角色（append / rewrite / cache / asset / config）、内容预测（全零页 / 别名页）；8 个镜像槽、每镜像 8 个文件槽，淘汰使用回绕安全的无符号年龄差 + int64 打分。
- **强标签纪律**：所有缓存与预取产物在消费点先核 `(mount_seq, cache_epoch, txn, gen, subject, offset/len)`；不符即 miss，绝不交付。
- **不越界**：预取上限不超过 `at.size_bytes`；EOF/短读/`allow_partial` 语义不受预测影响。

## 6. 日志与恢复

- **三层文件夹日志**：底层记录文件级操作，中间层记录文件夹级操作，根只放偏移与摘要；越复杂的文件夹根记录越简单。
- **跨文件区**：跨目录操作先写分发意图，完成后迁移到目标文件夹日志并在总区留完成记录；中途掉电可据此继续或回滚。
- **检查点**：定期把日志折叠为检查点；重放从最近检查点开始，按物理偏移校验每条记录。
- **脏语义**：元数据提交后卷标 dirty，直到 flush 完成才清；实测 `Get-Volume` 在未 flush 时可能显示 Warning，`fsutil volume flush` 后恢复 Healthy（`FlushErrN=0`），这是设计内的 dirty-until-flush。
- **故障注入**：包 50 覆盖检查点/中断/重放、计时锚点、分片读故障注入与片内坏道粒度；断言失败即红。

## 7. 预测机不变量

| # | 不变量 |
| :-: | :--- |
| A1 | 关闭所有预测开关后，返回值、错误码、字节数、文件大小、分配量、盘上字节、设备写序列与改前逐字相同 |
| A2 | 预测只写 `ctx->pred`，不改总账、属性、文件头、位图、世代号或返回结构体 |
| A3 | 命中物凭标签，不凭信任 |
| A4 | 失败低代价、有界：令牌桶 + 每流静默 + 最大 ahead 64 KiB；错误吞掉，不重试、不上抛 |
| A5 | 不越 EOF、不越可读范围、不补零 |
| A6 | 不分配、不写盘、不改格式；全部来自 `ctx` 不透明尾部 |
| A7 | 单锁纪律：只在既有库调用内运行，不加锁、不睡眠、不回调宿主、不碰注册表 |
| A8 | 写路径语义零改动：提示只作局部性/调度建议，不改变分配总量、CoW 顺序、提交点、屏障次数 |
| A9 | 可观测：命中/失败/丢弃都有计数器，prod 只保留轻量计数 |

当前默认 `STFS_PRED_ENABLE=1`，flags `0x1FF`。预算命中与浪费在 diag 版中逐项可见；正常负载下 `PredWaste/Backoff/Throttle = 0`。

## 8. Windows 内核驱动

- **定位**：`.sys` 是 Windows API ⇄ StFS API 的翻译层：FSD 分发、IRP 语义、缓存/锁、并发与取消、挂载点、卷通知；**绝不碰盘上格式**。
- **唯一接缝**：`stfs_api_v1_t` 公开 ABI 表 + `stfs_sp_device_t` 设备回调。挂载第一步 `stfs_query_interface` 并校验表大小/版本/必需成员，失败即拒挂。
- **内核子表**：616 B，46 个必需成员 + 29 个可选尾追加成员；版本协商失败走旧行为或显式 `NOT_SUPPORTED`。
- **并发契约**：每卷独立状态、`lib_lock` 串行化库调用、异步 IRP 的取消/等待纪律；栈帧有预算表并进门禁（如 `dir_remove_entry_impl` 984 B ≤ 1024 B、`file_append_fast_impl` 584 B ≤ 640 B）。
- **诊断面**：diag 构建带 2,124 个命名诊断值（注册表 `StFSDiag` 快照，重启重建）；prod 默认不输出诊断表，只有轻量计数；构建 ID / proof 可从 `.sys` 校验。
- **构建与 provenance**：`windows-driver/drvbuild.py` 以 zig 链 WDK 头生成 `.sys`；`build_proof` = `b<id>-<source_digest16>`，`verify/check_build_proof.py --sys` 同时校验 prod/diag。
- **与 A0 的区别**：A0 是 Win32 → 核心的用户态平台集成层（203 项检查）；`.sys` 是内核 FSD 实现（b1377 VM 实测）。两者都经公开 ABI，但代码与验收面独立。

## 9. UEFI 与卷/分区

- **B0**：只读 UEFI 驱动按三阶段引导，提供块设备与只读卷视图，并在退出前交接句柄；QEMU + OVMF 真固件验证 57 项。
- **D0**：MBR/GPT 分区表读写、建/删/调分区；格式化入口的摆位只经包 20 的布局唯一实现点，卷结构产出委托包 40 的 `stfs_meta_ledger_format`。`vm_smoke` 290 项覆盖“D0 建卷 → 20 按偏移打开 → 30/40 读同一份事实”。

## 10. 工程体系与证据层级

| 层级 | 含义 | 工具 |
| :-- | :--- | :--- |
| L0 | 头文件 C11/C++17 双编译、依赖方向、无分配/无断言扫描、机械判据 | `run_all.py` 前置、`gate_all.py` |
| L1 | 真实镜像文件上的端到端：格式化 → 只读挂载 → 读写 → 校验 | `verify/image_e2e.py`、`tools/stfs_use` |
| L1.5 | 介质偏移模式（分区内卷），与真盘同路径 | `tools/stfs_use --image` |
| L2 | 真实固件（QEMU+OVMF）与 Windows 虚拟机 + 真实 `.sys` | `verify/vm_smoke.py`、VM 实测脚本 |

- **六阶段构建**：主机编译（C11 `-Wall -Wextra -Werror`）→ 链接 → AC 测试 → UEFI freestanding + 对侧平台交叉链接 → 无动态分配/无断言扫描 → 头文件双编译。
- **变异与负对照**：关键判据都有“故意破坏必须红”的自检（如旁路形状、memcpy 边界、编译证明）；门禁不绿不合并。
- **驱动门禁**：`drv_build_gate`、热栈帧、镜像结构检查（23/0 ×2）、PNP（78/0 + 6/6）、diag 113/0、mmap 36/0、库锁平衡（663 函数 / 0 违规）、依赖表生成块一致（214 去重符号）、内核 ABI 握手 616 B。

## 11. 术语

| 词 | 含义 |
| :--- | :--- |
| CoW | 写时复制：修改产生新对象/新簇，提交点后释放旧版本 |
| 总账 ledger | 卷级入口结构，记录各表与日志根的位置/版本 |
| 主体 subject | 文件/目录/日志等对象的统一标识（a/b 分量） |
| 日志树 | 按文件夹层级组织的日志，记录物理偏移而非指针 |
| 跨文件区 | 跨目录分发操作的意图/完成记录区 |
| WritePrep | 驱动的三段式写准备（begin/data/commit），默认开 |
| WcWin | 提交窗口元数据写合并（默认关） |
| ktbl | 内核子表：驱动与核心之间的可选尾追加函数表（616 B） |
| pred | 预测机状态，位于 `ctx` 不透明尾部约 225 KB |
| prod / diag | 不带/带诊断键表的驱动构建；两者共享同一源码证明 |
