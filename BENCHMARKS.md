# 实测数据（Benchmarks）

> 本文只抄录可复核的读数。每张表都写明构建号、环境与口径；**不同日期/不同宿主状态的读数不能直接横向比**。

## 0. 环境与口径

| 项 | 值 |
| :--- | :--- |
| 宿主 | AMD Ryzen 7 9700X（8C/16T）/ 47.1 GiB RAM / Windows 11 专业工作站版 10.0.26300 |
| 宿主盘 | Disk0：TOSHIBA MG10ADA800E 8 TB SATA HDD（`H:` 上放 VM 镜像）；`M:` 为 NVMe |
| 宿主盘裸速 | HDD 1 GiB 顺序写 + Flush **169.7 MB/s**；NVMe **1,171.6 MB/s**（同一 `fsync` 口径） |
| 客户机 | Windows 11 VM（VMware），StFS `F:` 68,684,873,728 B（约 64 GiB 可用），另挂 `H:` 1 GiB、`I:` 3.18 GB 测试卷 |
| 驱动 | prod/diag 由同一源码经 `windows-driver/drvbuild.py` 生成；每个正式件有 `build_proof` 与 SHA-256 |
| 时间口径 | 所有吞吐为操作区间墙钟（含设备写与 Flush 语义），不是页缓存近似；NTFS 对照走宿主页缓存，单列并注明 |

**读表纪律**：

1. **NTFS 不是同口径对照组**：NTFS 顺序写/拷贝读数来自客户机页缓存，远高于宿主 HDD 裸速（169.7 MB/s）；StFS 读数走真实落盘路径。它们只对“客户机可见延迟”有参考价值。
2. **同一轮内的相对变化比绝对值可信**：VM 后台负载/宿主状态会造成整轮 10–20% 的偏移；对比时看同一轮同向指标的相对增减与多轮复测。
3. **预测命中 ≠ 提速**：预测机目前的收益是读放大下降、命中可验证与预算零浪费；尚未转化为稳定的端到端墙钟提速，不把命中数当性能结论。
4. **构建号**：存储/元数据快速路径的数字对应当时的正式件（b1349 / b1367 / b1376 / b1377）；当前最新交付件见根 README。

## 1. Windows 驱动：并发拷贝与随机/覆盖（VM 实测）

### 1.1 默认配置并发拷贝 `copy_ab`（b1377 prod，默认 WritePrep=1）

源为 8×64 MiB 文件，N 个并发写目标卷 `F:`；每个文件写后逐文件 SHA-256 校验（64/64）、`errs=0`。三轮（第一轮同时创建源，属离群）：

| 轮次 | N=2 聚合 MB/s | N=4 聚合 MB/s | N=8 聚合 MB/s | 校验 |
| :--- | ---: | ---: | ---: | :--- |
| 轮 1（b1377p，自建源，源建立 97.1 s） | 14.1 | 26.0 | 43.2 | 64/64，errs=0 |
| 轮 2（b1377p2，复用源） | 36.2 | 41.4 | 37.2 | 64/64，errs=0 |
| 轮 3（b1377p3，复用源） | 38.0 | 43.9 | 41.1 | 64/64，errs=0 |

- 对照：b1376 prod 轮 2/3 为 **47.2/45.4/43.9** 与 **51.0/48.3/49.2 MB/s**（b1377 整体低 ~10–20%，同时 `RW1M` 写 10–14 ms、`verify` 6.6–6.9 s、`OVR1M`/`RANDW` 同向偏慢）。
- b1377 只改了 `40-元数据引擎/predict.c` 的 LRU/年龄回绕与 int64 打分，不碰写路径；全仓检索确认 `write_locality`/`write_window` 在驱动中无调用。因此判为 **VM/宿主本轮状态偏慢**，不是 b1377 回归。此类偏移可通过下一轮对拍确认；看相对差，不看单点绝对值。
- 同一轮其他读数（b1377 prod）：`OVR1M` 60.59 / 48.04 / 58.28 / 61.64 / 65.58 MB/s；`OVR64K` 8.41 / 8.84 / 8.56 MB/s；`RANDW 500/1000` 9.974 / 11.548 ms/op；`RW1M` 写/读 10.2/4.7 ms，`RW8M` 10.8/4.2 ms。

### 1.1b 默认配置并发拷贝 `copy_ab`（b1378 prod，2027-01-03）

与 1.1 同口径（8×64 MiB 源、逐文件 SHA-256 64/64、errs=0）；第一轮自建源，后两轮复用源：

| 轮次 | N=2 聚合 MB/s | N=4 聚合 MB/s | N=8 聚合 MB/s | 校验 |
| :--- | ---: | ---: | ---: | :--- |
| 轮 1（b1378p，自建源 86.3 s） | 34.9 | 42.8 | 46.1 | 64/64，errs=0 |
| 轮 2（b1378p2，复用源） | **45.0** | **44.2** | **40.3** | 64/64，errs=0 |
| 轮 3（b1378p3，复用源） | **44.2** | **44.6** | **44.1** | 64/64，errs=0 |

- 同轮其他读数：`OVR1M` 59.82 / 60.32 / 56.73 / 48.73 / 57.27 MB/s；`RANDW 500/1000` 8.893 / 10.070 ms/op（hash 校验 OK）；`RW1M` 写/读约 10.0/4.7 ms、`RW8M` 约 11.3/4.1 ms；`verify` 7.0–8.0 s。
- 环境判断：`verify` 7.0–8.0 s、写 10–12 ms，与 b1377 同属偏慢一轮（b1376 时为 5.8–6.7 s）；b1378 的吞吐 40–45 MB/s 与 b1377 的 36–44 同档且轮 2/3 更稳。b1378 只改 40 的预测机/目录/append_fast 路径与两处 fbuf 卫生，不碰并发写批处理；无回归证据。
- 终态：`wpdel1378`（Parameters names 均空、`STFSDIAG_DELETED=True`）→ 重启 → `clean1378` → `final_prod`（结果见下方 1.1c/VM 报告）。

### 1.1c b1378 prod 终态

- 终态：`wpdel1378`（00:15:02；Parameters names 均空、`STFSDIAG_DELETED=True`）→ 重启 → `clean1378`（00:17:51；删 `wpab_b1378p`、`wpab_t267`；F 短暂 Warning）→ 干净重启 → **final_prod 00:21:08**：SHA `BE9072224C1B2690F48C2167E31B962BC70321186B0F1507D99FF65B1606A17C`、PARAMS ABSENT、NO_DIAG、**F/H/I 三卷 Healthy**、零新 dump（仅旧 12-31 件）；VM 留 b1378 prod 默认。
- 同轮补充：`OVR64K` 8.36 / 8.36 / 8.37 MB/s；`RW1M` 写 9.5–11.8 ms、`verify` 7.0–8.0 s。

### 1.2 真卷对照与并发拷贝基线（b1349，2026-12-31）

同一 VM、2 轮交错，StFS `F:` vs NTFS `N:`（2000 MiB vmdk，同放宿主 HDD 上的 VM 镜像）：

| 项目 | StFS F: r1 / r2 | NTFS N: r1 / r2 | 说明 |
| :--- | :--- | :--- | :--- |
| 1 GiB 顺序写 + Flush | 24,740 / 12,118 ms → **41.4 / 84.5 MB/s** | 4,272 / 1,973 ms → 239.7 / 519 MB/s | NTFS 为页缓存 |
| 1 GiB 顺序读（写后即读） | 6,006 / 8,315 ms → 170.5 / 123.2 MB/s | 137 / 112 ms → 7,474 / 9,143 MB/s | NTFS 全缓存 |
| 8 MiB 顺序写 + Flush | 204 / 121 ms → 39.2 / 66.1 MB/s | 32 / 18 ms → 250 / 444 MB/s | NTFS 页缓存 |
| 4 KiB 随机写 ×1000（无 flush） | 8.465 / 10.999 ms/op（中位 8/9，p95 14/22） | 0.003 / 0.004 ms/op | NTFS 页缓存 |
| 4 KiB 随机写 ×1000（每笔 Flush(true)） | 17.03 / 18.25 ms/op（中位 16/17，p95 23/25） | 10.67 / 0.27 ms/op | 长尾差异大 |
| 4 KiB 随机读 ×1000 | 1.38 / 1.32 ms/op（中位 1，p95 3） | ~0.004 ms/op | NTFS 页缓存 |
| 20×0 B create / delete | create 17.0 / 17.4 ms 个；**delete 453 / 564 ms 个** | ~0 / ~0 ms | 删除固定开销 |
| 20×4 KiB create / delete | create 21.3 / 30.2 ms 个；**delete 900 / 1,113 ms 个** | ~1 / ~0 ms | 见下“已知问题” |
| 删 64 MiB / 删 1 GiB | 899 / 861 ms；877 / 1,345 ms | 4 / 4 ms；48 / 54 ms | |

全部 `errs=0`。

**多文件并发拷贝（8×64 MiB，每轮新目录，逐文件 SHA-256 8/8）**：

| 目标 | N | r1 聚合 MB/s | r2 聚合 MB/s | per-file r1/r2 MB/s |
| :--- | :-: | ---: | ---: | :--- |
| StFS F: | 1 | 49.7 | 94.8 | 49.7 / 94.8 |
| StFS F: | 2 | 92.1 | 89.4 | 46.0 / 44.7 |
| StFS F: | 4 | 88.9 | 91.8 | 22.2 / 23.0 |
| StFS F: | 8 | 94.0 | 98.3 | 11.8 / 12.3 |
| NTFS N:（页缓存） | 1/2/4/8 | 2,381 / 3,710 / 4,129 / 4,197 | 1,816 / 4,376 / 3,938 / 3,606 | — |

- StFS 聚合吞吐在 N=2 起饱和于 **88–98 MB/s**，约为宿主 HDD 裸写（169.7 MB/s）的 **53–58%**；per-file 随 N 线性摊薄（N=8 约 12 MB/s）。
- **已知问题（当时登记 H-42）**：删除/大目录创建存在 O(N) 与每删多屏障固定开销。40 核心已消除创建侧 O(N) 来源（DEAD 行池、目录哈希桶、脏分片提示），但 VM 端删除/创建复测尚未收口；因此上表删除数字仍是公开在案的性能债，不是“已修复”。

### 1.3 WritePrep 的 VM A/B（b1367 prod）

| 配置 | N=2 聚合 MB/s | N=4 聚合 MB/s | N=8 聚合 MB/s | 校验 |
| :--- | ---: | ---: | ---: | :--- |
| `WritePrep=0` | 41.3 | 43.2 | 44.0 | 64/64，errs=0 |
| `WritePrep=1`（默认） | **51.1** | **46.9** | **49.4** | 64/64，errs=0 |

- 历史对照：b1362 时 WP=1 还是 11.4/13.1/14.5 MB/s（prepare_data 逐簇 4 KiB 写、258 次/1 MiB），经 128 KiB 批写与 head 等待修复后才有上表的提升。
- 默认翻 1 之前做了覆盖/随机/小写/多卷覆盖审查：4 KiB 随机覆盖与首写不会进 prep 或直接回退旧写；`Parameters\WritePrep=0` 可逐字回退。

## 2. 元数据 I/O 合并（提交窗口，宿主文件镜像）

`WcWin` 默认关；开窗时合并同簇元数据写（b1349 前身，2026-12-16）：

| 负载 | 设备写次数（关 → 开） | 单次最大请求 | 写字节 | 读次数 | 读字节 |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 1 MiB `putpat` | **28 → 15** | 不变 | 1,124,352（同） | 103（同） | 117,760（同） |
| 4 KiB `putpat` | **19 → 5** | 不变 | 74,752（同） | 102（同） | 116,736（同） |

- 分桶：1 MiB 档 `cluster_span` 15→3 次、`cluster_headed` 3→2 次；`run_headed` 8 次/1 MiB 不变；字节逐项相同 ⇒ 只改“一次请求覆盖几簇”，不改一个字节。
- 驱动在 4 KiB 簇下给库 139,264 B（`io_scratch`，落 `ScratchStaging=1`）；写准备另用独立 staging（32 簇 / 128 KiB 批）。

## 3. 预测机（b1377 diag，VM 实测）

`pred_load3`（顺序/随机/拷贝混合负载，256 MiB 顺序读 ×3 + 随机读 + 拷贝，逐块校验；以下为 **b1378 diag**，与 b1376/b1377 同口径）：

| 指标 | 读数 |
| :--- | :--- |
| 校验 | RAND4K PRE / 2000 读各 2,000 次 **bad=0**；SEQ 64K PASS1/2/3 + POSTRAND 各 268,435,456 B **bad=0 / badB=0**；COPY16M 16,777,216 B **bad=0** |
| 预测流槽 | `PredStrN` 16 → 1（老化只清有效位，不清 recent 环） |
| 预算命中 | `Grant = HitBytes = 34,471,936 B`（≈8.4 MB/pass；分项精确相加：+8,519,680 / +8,257,536 / +8,388,608 / +131,072 / +8,519,680 / +655,360） |
| 失败预算 | Waste = 0、Backoff = 0、Throttle = 0 |
| 窗口 | `NextWinFill = NextWinHit = 526` |
| 请求 | Attempt = 16,906 / Hit = 16,884；Abstain = 68 / Miss = 20（均为 D0 已有，pred 期间零新增；与 b1376p1/b1377p1 的 Hit 相同） |
| 读带宽（同轮，仅参考） | 顺序 64 KiB 读 21.0–23.3 MB/s（与 b1376 的 22.5–23.1 同档） |

L2 应用预测探针（**b1378 diag**）：`l2_probe_p1` 干净态 `AppPredHit +19 / Pref +22`，FINAL 与 b1377 逐项相同（Hit20/Miss1/Pref25/Bytes1000/Wasted40/WrPredLoc9/RoleClass4/RoleConfig1/AppImgN1）；`l2_app_probe` 6 轮 `+2/+3、+3/+3、+4/+4、+4/+4、+3/+4、+3/+4`（终值 Hit39/Pref47 与 b1377 相同）。

`l2aging`（b1378 diag）：`rolefillnew` 中 8 个旧 CONFIG 全部保留（`RoleConfigN` 1→9、`RoleClassN` 5→13）；4 个新文件轮转 8 轮贡献 **3 CONFIG + 1 Append**（NR5 RoleConfig +1；NR6 RoleConfig +2/RoleClass +2；`RoleConfigN` 9→12、`RoleClassN` 13→17），AppPred Hit 39→63（+24）/Pref 47→76（+29）。**起点差异**：本 run 的起点带着 clean probes 留下的 5 个 role 条目（RoleConfig1/Append3/Cache1），不是干净起点；40 单测 `predrolecap` 在干净起点为 4 新全部 CONFIG（+4）。`predp1h`：新建 1 CONFIG 后 `RoleConfigN` 12→13、`RoleClassN` 17→18；10 个无角色文件与 `CFG6_AGAIN` 均不改变 → CONFIG 保留。per-victim-image 的 wasted/miss 归因未新增 diag 键（由 40 单测 `predheadimg` 覆盖）；聚合 `AppPrefWastedN=40`、`AppPredMissN=1` 全程不变。

多镜像探针（b1376b，策略未变）：`AppImgN` 0→9，8 槽满后 LRU 淘汰重建、驻留镜像热命中（保持计数）。

> 这些数字说明预测机**可验证、预算受控、不污染正确性**；不是端到端提速声明。

## 4. 怎么复跑

宿主侧负载（不装驱动）：

```bash
python tools/build_d0_mkfs.py && python tools/build_stfs_use.py
tools/build/d0_mkfs.exe --whole-disk --image bench.img --start-lba 2048 --count-sectors 524288 --label BENCH
# 写入/读回校验（示例 1 MiB）；更大规模可配 --io-batch-kb 等参数
tools/build/stfs_use.exe --image bench.img putpat /big.bin 1048576
tools/build/stfs_use.exe --image bench.img get /big.bin --seed 0
```

VM 侧：用 `windows-driver/README.md` 所述方法构建 prod/diag `.sys`，在测试 VM 中加载后按“真实卷 + 并发拷贝 + 逐文件 SHA-256”的口径复测；诊断版通过注册表 `StFSDiag` 快照读取 `Pred*/Prep*` 等计数。本文列出的具体 VM 自动化脚本属于私有测试设施，不随公开快照发布；公开的 `verify/` 提供包级与真固件（QEMU+OVMF）验收。

## 5. 还没解决的性能问题

1. **4 KiB 删除慢**（约 0.9–1.1 s/个）：删除读放大 + 每次多屏障/提交固定开销；核心侧 create O(N) 已处理，delete 侧待收口。
2. **并发拷贝到物理墙还有约 2 倍空间**：当前聚合 88–98 MB/s vs 宿主 HDD 裸写 170 MB/s；写准备/提交组/预留策略仍在调。
3. **预测机缺少墙钟收益**：命中率与预算控制已量化，但读路径的墙钟主要受宿主/VM 带宽限制；需要更细的 online 调参与端到端对比。
4. **跨版本/跨机波动**：同一构建在不同宿主、不同 VM 状态下可差 10–20%，所以发布说明里同时给绝对读数与同向对照。
