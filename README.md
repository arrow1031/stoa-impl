# StFS — Stoic File System

> **中文** | [English](README.en.md)

**为现代机械硬盘设计的写时复制文件系统：从 UEFI 只读驱动、用户态库到 Windows 内核驱动，整条栈都在这个仓库里，有自己的验收判据和真实环境实测。**

A copy-on-write, log-structured file system designed for modern hard drives — implemented end to end, from a UEFI read-only driver to a native Windows kernel driver, with its own acceptance criteria and real-machine measurements.

![license](https://img.shields.io/badge/license-Apache--2.0-blue.svg)
![status](https://img.shields.io/badge/status-beta-orange.svg)
![checks](https://img.shields.io/badge/verify-15%2C200%20checks%20%2F%200%20fail-brightgreen.svg)
![driver](https://img.shields.io/badge/Windows%20driver-b1378%20VM--verified-success.svg)

---

> [!WARNING]
> **激进开发中，不保证跨版本兼容。** 磁盘格式与内部结构仍在演进：未标 `FREEZE` 的包随时可能变化，冻结包也可能为修缺陷追加字段。除 `stfs.h` 的 v1 ABI 外，不承诺任何跨版本兼容。**请勿把唯一一份数据放在 StFS 卷上。**
>
> 写入只产生 **v2** 格式；已退役的 v1 卷会被如实拒收（`NOT_SUPPORTED`，不是 `CORRUPT`）。

## 这是什么

StFS 是一个从零实现的文件系统项目，目标是回答一个问题：**如果一开始就只面向现代大容量机械硬盘来设计文件系统，它能长成什么样？**

- **CoW + 事务 + 日志**：元数据写时复制，每次修改走显式提交点；日志按文件夹树分层，跨文件夹操作先落在跨文件区，提交后再分发。
- **机械盘优先**：顺序写尽量连续、成批提交，写路径从文件系统核心到驱动分层配合；不把 SSD 的 FTL 当作设计前提。
- **翻译层最小化**：驱动只做操作系统请求 ⇄ 文件系统接口的翻译，不碰盘上格式；核心能力经一张版本化的内核 ABI 表暴露，挂载时校验，失败即拒绝。
- **可验证的缓存与预测**：L1（块/流/目录/预取）+ L2（应用镜像/文件角色）预测机只写自己的内存缓存，标签不符即 miss、失败有界，**关掉后盘上字节与返回值逐字不变**。
- **证据先行**：每个包都有 `AC-*` 验收项、构建门禁、负对照和变异自证；关键路径还会在真实固件（QEMU + OVMF）和 Windows 虚拟机里的真实驱动上复测。

## 现在能跑到哪（2027-01）

**已交付的 Windows 内核驱动 = b1378**（`crash77.sys`，1,253,760 B）。默认启用 `WritePrep=1` 与预测机（`STFS_PRED_ENABLE=1`，flags `0x1FF`）。交付前完成了：

- 14 个实现包 + 驱动的本地门禁：40 全量 **15,200 项检查 / 0 失败**；API 装配、原生 ABI、热栈帧、内嵌诊断、PNP、mmap、锁平衡、内核 ABI 握手（616 B / 46 必需 + 29 可选）全过；**300 seeds × 70 ops 随机模型测试**（21,000 ops、191,663 检查、340 MB 回读、1,050 次重挂载）零异常，并抓出、修掉两处真实正确性缺陷（链化目录 rename 同名漏判、整洞文件 EOF 追加后读 `CORRUPT`）。
- **Windows 虚拟机实测**（真实 Win11 客机 + 真实卷 + 真实 `.sys`）：三卷挂载/读写/覆盖/随机/并发拷贝/删除/重建/重启后一致性；diag 版完成 9 镜像 LRU 与系统进程（`powershell.exe` / `cmd.exe`）行为、`rolefillnew`/`predp1h`、数据完整性、`pred_load3`（校验全 0 坏、预算命中 8.4 MB/pass、零浪费/退避/节流）；H-279 两处缺陷的现场形状 5/5 通过。
- **公开驱动二进制的安装/退场与零崩溃**：VM 终态三卷 Healthy、参数表干净、零新 dump。

### 包状态

| 包 | 职责 | 状态（以仓库门禁为准） |
| :--: | :--- | :--- |
| [05](05-API装配层/) | API 装配层：`stfs_query_interface` / 内核 ABI 表 | 已冻结；42 个公开成员；内核子表 616 B |
| [20](20-兼容层与安全路径/) | 兼容层与安全路径（布局 v2、CRC32C、按分区偏移打开） | 已冻结；498 项检查 |
| [30](30-存储抽象层/) | 存储抽象层（簇 IO、坏道位图、SMART、区域规划） | 已冻结；2,091 项检查 |
| [40](40-元数据引擎/) | 元数据引擎（CoW、事务、总账、快照、子卷、目录、映射、分配、预测机、压缩接口） | 主测试全量 **15,200 项 / 0 失败** |
| [50](50-日志体系与恢复/) | 日志体系与恢复（三层日志、检查点、升降层、重放） | 主测试 567 项 + 第三批 877 项 / 0 失败 |
| [60](60-跨文件区/) | 跨文件区（待分发队列、移交裁定） | AC-60.1~12 全部通过 |
| [70](70-文件块与分配/) | 文件块与分配（预留、增长、回收） | AC 全过；114 项检查 |
| [80](80-翻译层与热缓存/) | 翻译层与热缓存 | 已冻结；80-A/B/C + W3/E5 全过 |
| [90](90-程序文件夹优化/) | 程序文件夹优化（程序标记、类型识别） | 348 项检查 / 0 失败 |
| [A0](A0-Windows集成层/) | Windows 集成层（用户态平台边界；**不是**内核 `.sys`） | 203 项检查 / 0 失败 |
| [B0](B0-EFI只读驱动/) | UEFI 只读驱动 | 宿主单测 220/0；QEMU+OVMF 真固件 57/0 |
| [C0](C0-压缩引擎/) | 压缩引擎与待压队列（实验面） | 独立原型与度量，非核心正确性判据 |
| [D0](D0-卷与分区管理/) | 卷与分区管理（MBR/GPT、建/删/调、格式化入口） | AC-D0 31/31；S1 159 项 |
| [E0](E0-引用计数/) | 引用计数辅助面 | 实现完成，随核心验收 |
| [windows-driver](windows-driver/) | Windows 内核驱动（FSD/IRP ⇄ StFS ABI） | **b1378**：229 源文件，2,124 个诊断名，VM 实测通过 |
| [linux-driver](linux-driver/) | Linux 侧外壳（实验） | 未做真机验证 |
| [windows-format](windows-format/) | Windows 侧格式化/工具面 | 随 D0/40 实现 |

> 检查数来自各包当前 `build.py` / 核心全量入口。命令与门禁清单见下方「怎么验证」；详细读数见 [BENCHMARKS.md](BENCHMARKS.md)。

## 值得看一眼的地方

1. **设计不是纸上谈兵**：从最小卷格式化、只读挂载、日志树定位，到完整读写、删除/回收、并发拷贝、崩溃后重启，每一层都有可复跑的验收脚本和真实镜像/真固件/虚拟机证据；随机模型测试（300 seeds / 21,000 ops）还在 2027-01 抓出并修掉两处真实正确性缺陷。
2. **驱动是一层薄翻译，不是第二个文件系统**：`.sys` 经 `stfs_api_v1_t` 公开 ABI 表调用核心，挂载第一步校验表版本与大小，fail-closed；盘上格式的唯一实现留在库里。
3. **写路径做了真正的合批与准备**：`WritePrep=1` 默认开启，顺序写按 128 KiB 批提交并支持异步准备深度；VM A/B 中并发拷贝聚合吞吐从 41/43/44 MB/s 提到 51/47/49 MB/s（N=2/4/8），同时保留 `WritePrep=0` 逐字回退。
4. **元数据 I/O 合并**：提交窗口把同簇元数据写并成单次设备请求，1 MiB 负载设备写 28 → 15 次、4 KiB 负载 19 → 5 次，写字节逐项不变。
5. **可证伪的预测机**：不变量 A1 要求关掉所有预测开关后行为与盘上字节逐字一致；每次命中都带 `(mount_seq, cache_epoch, txn, gen, subject, offset)` 标签，失败只消耗有界预算。
6. **工程纪律公开**：机械判据（三元同值、close 返回值、统一出口、memcpy 边界、旁路形状、注释危险模式）、无动态分配/无断言扫描、跨包依赖方向、头文件共存矩阵都在 `verify/` 里，失败即红。

## 实测一瞥

| 项目 | 读数 | 环境 |
| :--- | :--- | :--- |
| Windows 驱动并发拷贝（默认 `WritePrep=1`） | N=2/4/8 聚合 **40–45 MB/s**（轮2/3：45.0/44.2/40.3、44.2/44.6/44.1），逐文件哈希 64/64、errs=0 | Win11 VM，真实 `.sys` + 真实卷，b1378 |
| 1 GiB 顺序写 + Flush（对照 NTFS，同一宿主盘） | StFS **41–85 MB/s**；NTFS 240–519 MB/s（页缓存） | Win11 VM，b1349，宿主 HDD 裸写 170 MB/s |
| 多文件并发拷贝 N=2/4/8（8×64 MiB） | StFS 聚合 **88–98 MB/s**（≈宿主 HDD 裸写 53–58%）；NTFS 为页缓存读数 | Win11 VM，b1349 |
| 提交窗口写合并（`WcWin` 开） | 1 MiB 负载设备写 **28 → 15**；4 KiB **19 → 5** | 宿主文件镜像 |
| 预测机 `pred_load3` | 校验 **0 坏块**；Grant = HitBytes **34,471,936 B**（8.4 MB/pass）；Waste/Backoff/Throttle = 0；Fill=Hit=526 | Win11 VM diag，b1378 |
| 4K 随机写（无 flush，500/1000 ops） | **8.9 / 10.1 ms/op** | Win11 VM，b1378 |

读数口径、环境、波动和「哪些数字不能横向比」都写在 [BENCHMARKS.md](BENCHMARKS.md)。**不把预测命中数说成提速**：预测机目前的收益是读放大下降与命中可验证，端到端墙钟提速仍待调优。b1378 的 VM 环境 `verify` 耗时 7.0–8.0 s、写 10–12 ms，仍属偏慢一轮；同向指标与多轮复测见 BENCHMARKS。

## 快速开始

需要 Python 3.8+ 与 zig（用于 C/C++ 编译）。宿主机工具只在本机读写镜像文件，不需要装驱动：

```bash
git clone --recurse-submodules https://github.com/arrow1031/stoa-impl.git
cd stoa-impl

# 1) 构建宿主工具
python tools/build_d0_mkfs.py
python tools/build_stfs_use.py

# 2) 先建一个 70 MiB 镜像文件（d0_mkfs 只格式化已存在的镜像路径）
python -c "open('demo.img','wb').truncate(70*1024*1024)"
tools/build/d0_mkfs.exe --whole-disk --image demo.img --start-lba 2048 --count-sectors 140000 --label DEMO

# 3) 真读写：写 1 MiB 确定性模式（默认 seed=1），再逐字节读回校验
#    带分区的整盘镜像必须带 --start-lba 2048；否则工具会把 LBA 0 当卷起点
tools/build/stfs_use.exe --image demo.img --start-lba 2048 putpat /big.bin 1048576
tools/build/stfs_use.exe --image demo.img --start-lba 2048 get /big.bin --seed 1
tools/build/stfs_use.exe --image demo.img --start-lba 2048 ls /
```

> 命令参数以各工具当前 `--help` 为准；Windows 上用 `.exe`，其他平台按 `tools/*.py` 的产物名调用。

想试 Windows 内核驱动：请先读 [windows-driver/README.md](windows-driver/README.md) 的构建与诊断章节。驱动只建议在测试虚拟机里加载；当前不提供已签名安装包，加载未签名测试驱动需要自己的测试签名环境。

## 怎么验证

```bash
python verify/run_all.py        # 全包构建 + AC 验收 + 合练 + L1 真实镜像端到端（推荐入口）
python verify/gate_all.py       # 36 步总门禁（依赖方向 / 头文件共存 / 机械判据 / 变异 / 质量扫描 / aarch64 步）
python verify/vm_smoke.py       # QEMU + OVMF 真固件冒烟（当前 290 项 / 0 失败）
python verify/check_public_sync.py   # 公开面敏感词/句式扫描（同步公开仓前必须 rc=0）
```

- 单包构建：`python 40-元数据引擎/build.py`（六阶段：C11 `-Werror` 编译、链接、AC 测试、UEFI/交叉链接、无分配/无断言扫描、头文件 C/C++ 双编译）。
- 驱动构建与门禁是独立工具链，说明集中在 [windows-driver/README.md](windows-driver/README.md)；产物可用 `verify/check_build_proof.py` 校验 provenance。
- `vm_smoke.py` 含计时断言，运行时不要并发做重构建，也不要同时起两个 guest。

## 架构一览

![StFS architecture](assets/architecture.svg)

```
          Windows 应用 / Win32 文件 API                  UEFI 固件
                       │                                  │
              windows-driver (.sys)                 B0 EFI 只读驱动
            FSD / IRP ⇄ ABI 翻译，不碰盘上格式              │
                       │                                  │
                       └──────────┬───────────────────────┘
                                  ▼
                       05 API 装配层（stfs.h / 内核子表）
                                  │
      ┌──────────────┬────────────┼──────────────┬───────────────┐
      ▼              ▼            ▼              ▼               ▼
  40 元数据引擎   50 日志与恢复  60 跨文件区   70 文件块与分配   80 翻译/热缓存
  (CoW/事务/总账/  (三层日志/     (待分发/      (预留/增长/      (请求转译/
   快照/子卷/预测)  检查点/重放)   移交裁定)     回收)           责任缓存)
      └──────────────┴────────────┼──────────────┴───────────────┘
                                  ▼
                  30 存储抽象层（簇 IO / 坏道 / SMART / 区域）
                                  ▼
                  20 兼容层与安全路径（布局 v2 / CRC32C / 偏移）
                                  ▼
                     设备：真实卷 / 镜像 / UEFI Block IO
                                  ▲
                D0 卷与分区（MBR/GPT）   C0 压缩引擎   E0 引用计数
```

分层职责、写路径与读路径的完整调用链、关键不变量（事务/日志/预测/驱动 ABI）见 [ARCHITECTURE.md](ARCHITECTURE.md)。

## 目录地图

| 路径 | 内容 |
| :--- | :--- |
| `05-API装配层/` … `E0-引用计数/` | 与设计包一一对应的实现，每包含 `README.md`、`FREEZE.md`（如适用）、`build.py` 与测试 |
| `windows-driver/` | Windows 内核驱动（Python 构建脚本 + C 实现 + 诊断与测试） |
| `linux-driver/`、`windows-format/` | 其他平台外壳与格式化工具面（实验） |
| `tools/` | 宿主侧工具：`stfs_image`、`d0_mkfs`、`stfs_use` 等 |
| `verify/` | 共享构建/验收基础设施、总门禁、真固件冒烟、公开面扫描 |
| `fs-api-design/` | `stoa-api-design` 子模块：公开 C ABI `stfs.h`（单一事实源） |
| `.github/` | CI 工作流与 issue / PR 模板 |

## 已知边界（不藏着）

- **不保证跨版本兼容**；详见文首警示。
- Windows 驱动目前只建议在测试 VM 中使用；无签名发行包。
- **删除路径偏慢**：4 KiB 小文件删除在 1 GiB 级卷上实测约 0.9–1.1 s/个（NTFS 近 0，但走页缓存），已定位到删除读放大与每次多屏障/多提交的固定开销；创建侧 O(N) 已消除，删除侧尚未收口。
- 并发拷贝聚合吞吐已到宿主机械盘裸写的一半左右，离物理墙仍有空间；预测机尚未换来显著的端到端墙钟提速。
- `05-API装配层/assembly.c` 仍直接引 40 包两个内部头（`chunk_sched_internal.h`、`meta_internal.h`）作内核子表适配，已在旁路白名单登记为待收口债务；正确落点是 40 出公开契约。
- 快照/子卷/回收站/压缩等扩展面已实现并有核心包验收，但用户态文档与端到端场景覆盖仍在补齐。
- 不同宿主机、VM 后台负载会造成 10–20% 的整体吞吐波动；对比数据时看同向指标与多轮复测。

## 路线图

近期、中期与研究方向列在 [ROADMAP.md](ROADMAP.md)。最想推进的三件事：

1. **写/删/并发吞吐继续逼近机械盘物理墙**（删除读放大与屏障合并、写准备与提交组调参、预测机的真实收益）。
2. **把预测机从「可验证」推到「可感知」**（在线调参、跨镜像归因、冲突与碰撞边界）。
3. **让外部人更容易上手**（可安装的测试 VM 镜像、更多真实硬件/版本矩阵、端到端用例与文档）。

## 参与

欢迎 issue、设计质疑、失败案例和真机数据——尤其是反例。指南见 [CONTRIBUTING.md](CONTRIBUTING.md)。

- 所有实现包遵守无动态分配、无断言、单一实现点、头文件双编译等纪律，见根目录 `COMMENT-STANDARD.md`、`STFS-RULINGS.md`。
- 公开仓只承载清洗后的当前快照，不承载开发历史；API 设计在 [arrow1031/stoa-api-design](https://github.com/arrow1031/stoa-api-design)。
- 设计讨论与问题跟踪：[arrow1031/stoa-impl issues](https://github.com/arrow1031/stoa-impl/issues)。

## 许可

[Apache License 2.0](LICENSE)。源文件以 SPDX 标识声明；未写 SPDX 的文件遵循根 `LICENSE`。详见 [LICENSING.md](LICENSING.md)。

---

作者：[arrow1031](https://github.com/arrow1031)。如果这个项目对你有用或有启发，一个 star、一个复现实验、一条反例，都比客套话有用。
