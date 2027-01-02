# Stoa / StFS v0.3.0-beta —— 预发布（beta）

**项目名**：Stoa（柱廊） · **文件系统名**：StFS

> 这是**预发布（beta）**：用于评估、试验与对照实现，**不保证磁盘格式/行为跨版本兼容**。
> 请勿把唯一一份数据放在 StFS 卷上。源码对应本仓库公开 `main` 的本版快照（无父提交）；同内容源码与二进制见本 Release 的 `stoa-stfs-0.3.0-beta.zip`。

## 这一版改了什么

**一句话：Windows 内核驱动第一次以「真实可写 + 默认开启写准备 + 可验证预测机」的完整形态交付，并补齐了对外文档与公开构建链。**

### 1. Windows 内核驱动（b1378，VM 实测）

- **写路径实机可用**：v2 卷在真实 Win11 客机中挂载、读写、覆盖、随机写、并发拷贝、删除/重建、重启后一致性全部通过；三卷终态 Healthy、零新崩溃转储。
- **`WritePrep=1` 成为默认**：三段式写准备（begin/data/commit）+ 128 KiB 批写 + 提交组；VM A/B 中并发拷贝聚合吞吐从 41/43/44 提升到 51/47/49 MB/s（N=2/4/8），`Parameters\WritePrep=0` 可逐字回退旧同步写。
- **预测机 L1+L2 默认开启**（`STFS_PRED_ENABLE=1`，flags `0x1FF`）：标签校验、失败有界；diag 版 `pred_load3` 实测 0 坏块、Grant = HitBytes 8.4 MB/pass、Waste/Backoff/Throttle = 0；`write_locality`/`write_window` 在驱动侧尚无消费者，属接口就绪。
- **驱动 ABI / 诊断**：公开 `stfs_api_v1_t` 与内核子表（616 B，46 必需 + 29 可选）；2,124 个命名诊断值；prod/diag 双构建共享同一 `build_proof`。
- **本轮修掉的真实缺陷**：
  - b1375 蓝屏根因：WDK 头无 `PsGetProcessImageFileName` 声明，`-Wno-everything` 放过了隐式 `int`；补显式 `NTKERNELAPI PCHAR` 原型，并把 `-Werror=implicit-function-declaration` 设为驱动构建硬门禁（b1376）。
  - 预测机 `app_clock` uint32 回绕导致 LRU/淘汰反向、更新 `util/eff_age/score` int32 溢出，及 `write_locality` 活跃判定口径不一致（b1377）。
  - `app_file` 角色保护：旧 CONFIG 文件约 116 tick 被 20 个新文件逐出 → 引入角色保护窗口 256 tick 与满槽角色上限 4；`app_head` 增加 `image_hash` 归因（不改变结构尺寸），满槽优先逐同镜像头，浪费/未用记到 victim 所属 image；同时清理 `fbuf` 尾部残留两处（b1378）。
  - **H-279 链化目录 rename 判重只看末块**：根目录链化后目标名在早块时 `rename` 返回成功并插入同名条目（枚举出现两个同名文件）→ 改为源/目的全链判重，冲突时在扩块前拒绝（b1378）。
  - **H-279 洞文件 EOF 追加首块实体化后 `first_blk` 仍为洞哨兵**：先 truncate 扩出整洞、再在 EOF 追加 16 B，读回校验判 `CORRUPT` → 新头 `first_blk` 取新映射首段并加回归（b1378）。
  - 宿主工具 `stfs_use` 退出路径不再吞掉 `close` 返回值；`05` 旁路台账补登；`verify/run_all.py` 前置机械判据恢复全绿。

### 2. 公开面与文档

- **根 README 重写**（[中文](README.md) / [English](README.en.md)），反映 2027-01 的真实状态，不再停留在「驱动写入被拒」。
- 新增 [ARCHITECTURE.md](ARCHITECTURE.md)、[BENCHMARKS.md](BENCHMARKS.md)、[ROADMAP.md](ROADMAP.md)、[CONTRIBUTING.md](CONTRIBUTING.md) 与架构图 `assets/architecture.svg`。
- **公开子模块修正**：`fs-api-design`（`arrow1031/stoa-api-design`）从 v1.24.0 快照更新到 **v1.36.0**（含 616 B 内核子表、写准备、预测机 P8 hint）；公开 impl 快照带 gitlink，`git clone --recurse-submodules` 可一次取齐。
- **CI 不再依赖私有凭据**：改为公开子模块 checkout + zig 0.16.0 + Python 3.12，运行 `verify/run_all.py` 与工具面自检。

### 3. 门禁与验证读数

| 项 | 读数 |
| :--- | :--- |
| 全包 `verify/run_all.py` | 全部包通过；合练 249/0；L1 真实镜像 86/0 |
| 包 40 全量 | **15,200 项检查 / 0 失败**（含 H-279 回归与 task-282 新增 347+ 项） |
| 包 20 / 30 / 50 / 80 / 90 / A0 | 498 / 2,091 / 567+877 / 80-A/B/C+W3+E5 / 348 / 203，全部 0 失败 |
| 随机模型（H-279） | 300 seeds × 70 ops = 21,000 ops；191,663 checks；59,582 verify_ops；340,984,191 B 回读；1,050 remounts；**0 异常** |
| 包 B0 | 宿主 220/0；QEMU+OVMF 真固件 57/0 |
| 驱动门禁 | drv_build_gate PASS、热栈帧 PASS、drv_image 23/0 ×2、PNP 78/0 + 6/6、diag 113/0、mmap 36/0、lib-lock 663/0、ktbl 616 B、slice_prep 52/0+9/9、proof 双 GREEN |
| VM diag b1378 | d0 全绿（PARAMS ABSENT、FsdBuild=1378、proof 对、PrepOn=1、PredOn=1、F/H/I Healthy、零新 dump）；l2_probe_p1/l2_app_probe 干净态与 b1377 逐项一致（+19/+22）；H-279 现场形状 5/5 ok=True；rolefillnew 8 旧 CONFIG 保留（RoleConfig 1→9）、4 新贡献 3 CONFIG+1 Append（非干净起点；40 单测干净起点 +4）、predp1h CONFIG 保留；pred_load3 VERIFY 全 bad=0、Grant=HitBytes=34,471,936、StrN 16→1、Waste/Backoff/Throttle=0、Fill=Hit=526；final 三卷 Healthy、零新 dump。 |
| VM prod b1378 终态 | p_initial 00:04:49（SHA BE90…A17C、PARAMS ABSENT、NO_DIAG、F/H/I Healthy、零新 dump）；默认 copy_ab 轮1 34.9/42.8/46.1 → 轮2 45.0/44.2/40.3 → 轮3 44.2/44.6/44.1 MB/s（全 errs=0 hash 64/64）；OVR1M 59.82/60.32/56.73/48.73/57.27 MB/s；RANDW 500/1000 = 8.893/10.070 ms；wpdel1378 → 重启 → clean1378 → 干净重启 → final_prod 00:21:08：SHA BE90…A17C、PARAMS ABSENT、NO_DIAG、F/H/I 三卷 Healthy、零新 dump；VM 留 b1378 prod 默认。 |

### 4. 驱动件与宿主工具（bin/）

- `bin/stfs.sys`（prod）：SHA-256 **BE9072224C1B2690F48C2167E31B962BC70321186B0F1507D99FF65B1606A17C**，1,253,760 字节；构建证明 `b1378-d361c8e10ea5982d`；构建 ID **1378**。
- **未签名 / 测试用途**：需要测试签名环境或自己的测试签名流程才能加载；不要用于生产。诊断版不随 release 发布（仓库内可自行构建）。
- `bin/stfs_use.exe`、`bin/stfs_image.exe`、`bin/d0_mkfs.exe`（x86_64 Windows，由本版源码重建）。
- 源码包含 `fs-api-design/` v1.36.0 内容；不需要额外克隆私有仓。

### 5. 兼容性与升级提示

- 磁盘格式仍为 **v2**（唯一写入格式）；旧 v1 卷返回 `NOT_SUPPORTED`。格式/行为仍不保证跨版本兼容，beta 评估请使用测试卷。
- 公开 ABI 为 `stfs.h` v1.36.0；旧结构体按旧 `struct_size` 仍可工作（加性字段）。
- 与 v0.2.10-beta 相比，Windows 驱动、写入路径与预测机均已大改；建议新建测试卷后再评估。
- 已知未收口项：4 KiB 小文件删除约 0.9–1.1 s/个（读放大 + 多屏障/提交）、并发拷贝离宿主 HDD 裸写约 2×、预测机尚无显著墙钟提速、`05/assembly.c` 仍经白名单引 40 两个内部头。详见 [ROADMAP.md](ROADMAP.md)。

## 校验方式

```bash
git clone --recurse-submodules https://github.com/arrow1031/stoa-impl.git
cd stoa-impl
python verify/run_all.py
python verify/check_build_proof.py --sys <path-to-stfs.sys>   # 若工具支持；或用仓库 verify/ 内对应脚本
```

作者：[arrow1031](https://github.com/arrow1031) · 许可：[Apache-2.0](LICENSE)
