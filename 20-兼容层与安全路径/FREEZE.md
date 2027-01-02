# 包 20 冻结记录（Freeze Record）

> **本文件即动作 20 的冻结公告**：以下钉死的提交与格式版本，即下游
> （`30`/`40`/`50`/`B0`）可依赖的稳定界面；任何行为或磁盘布局改动都必须重新走一遍
> 本记录第 3 节的验证并更新本文件。

---

## 0. 冻结次序（先看这段）

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **首次冻结（一期 · 环节1 只读最小可跑之前）** |
| 基线提交（新增本记录的那次） | `90cf465` |
| 其上的跟进提交 | `d1b6266`（模块化：共享构建/核验库抽到 `verify/stfs_pkg.py`；规范锚点改用 tag `v1.0.1`） |
| 当前指针 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`。本记录提交后指针即指向本记录所在提交（或其后续跟进，列于上一行） | |
| 规范锚点 | tag `v1.0.1`（= `stoa-api-design@b6df004`，ABI 1.1） |
| CI 证据 | run **#4**（`ef741b5`）、**#6**（`90cf465`，冻结提交）、**#7**（`d1b6266`），均 success；另 run #5 为根级改动亦覆盖本包 |

> ⚠️ **本文件只描述"首次冻结"**。最小可用状态做完、经过**合练**之后，预期还会有一次
> 对齐重构，那将产生**第二次冻结**：届时请新增记录或追加一节，
> **不要覆盖或改写本节的首次冻结事实**——两次冻结的对比基准因此始终可用。

### 0.1 后续变更留痕（只追加）

> 首次冻结的事实（基线 `90cf465`、跟进提交、锚点 v1.0.1 / ABI 1.1、CI `#4`/`#6`/`#7`）
> **一字未改**，仍是对比基准。本节记录首次冻结之后落地的改动。

| 日期 | 变更 | 性质 | 证据 |
| :--- | :--- | :--- | :--- |
| 2026-09-26 | **规范锚点升级：tag `v1.0.1`（ABI 1.1） → tag `v1.1.0`（ABI 1.2）**。API 仓在 `stfs_safe_ledger_result_t` **尾部追加**了副本地址（`secondary_lba` / `boot_table_lba` / `boot_table_backup_lba`），属 MINOR：`struct_size` 机制保证旧调用方仍可工作。**首次冻结的对比基准（v1.0.1）不因此作废**——它仍是"加性变更之前"的锚点 | 上游 ABI MINOR（加性）；本包交付面随之变更 | API 仓 `CHANGELOG.md` v1.1.0 节；`verify/consistency_check.py` **164 项**全过 |
| 2026-09-26 | **§14.5 对齐批次 (a)：规则单点化**。`stfs_disk_layout.h` 新增三个 `static inline` 作为**副总账/副引导表地址的唯一实现点**（R1 公式、R1 可用性判据、R2 加法）；`safepath.c` 原有两处自写公式（`:553` 解析降级、`:655` 副引导表）改为调用之。**`:655` 那条作用在副引导表地址上的判据按协同文件 §4.3 影响面①原样保留**（它与 R1 判据不同址，替换即放宽判据＝行为变更） | 交付面（`stfs_disk_layout.h` / `safepath.c`） | `build.py` **228 项 / 0 失败**（数值未变）；F 段"所有者内部实现点"提示消失 |
| 2026-09-26 | **§14.5 对齐批次 (b)：上报副本地址 + 自洽校验**。`stfs_sp_ledger_from_sector()` 上报三个新字段（取自**盘上自描述值**）；并新增**不依赖容量**的自洽校验（副总账须落在对齐格点、两引导表地址非 0、副引导表 = 副总账 + 总账区扇区数、主引导表 = 布局常量），不一致即判 `STFS_ERR_CORRUPT`。"与容量推导一致"那一半放在**合练 J7** 验证（只有它同时握有夹具字面量、上报值与容量） | 交付面（`safepath.c`）+ 新增语义校验 | `build.py` **228/0**；合练 **165 项 / 0 失败**（J7 覆盖三方一致，且已用变异证明该用例有牙） |
| 2026-09-26 | 以上三行由**统筹代改**（协同文件 §7 #25~#28；§2 权属表规定 `20-兼容层与安全路径/**` 的唯一修改者是 20 流） | —— | **已追认（2026-09-26）**：20 流按任务单**串行**复核全过——`build.py` **228/0**（与首次冻结基线同值 ⇒ 行为零变化）、`verify_freeze.py` 全通过、`check_deps --link-smoke` 自检 **23/23** + A~F PASS、`run_all.py` **exit 0**、合练 **165/0**；并逐行核对 R1/R2 公式与影响面①保留的判据。见协同文件 §7 #31 |
| 2026-09-26 | **L2 真固件冒烟（QEMU+OVMF）揪出的缺陷修正：`stfs_efi_block_io_media_t::last_block` 按 UEFI 规范由 `uint32_t`（偏移 20）改为 `uint64_t`（偏移 **24**），并补显式填充**。规范的 `EFI_BLOCK_IO_MEDIA.LastBlock` 是 `EFI_LBA`＝**UINT64**；旧定义在真固件里把容量读成 `(0+1)*sectors_per_block`，`kernel_read` 的范围检查据此判 `STFS_ERR_INVALID_ARG` ⇒ 固件侧**读不到内核文件**（引导链最后一步必失败）。同批改进：①偏移断言改为**取自规范的字面量**（并写明"不一致时改结构体、永不改常数"）；②新增**金标准字节镜像**用例 `test_uefi_media_spec_layout`（手写规范布局字节序列，**与本结构体成员序无关 ⇒ 能证伪结构体**） | 交付面（`safepath_uefi_types.h` / `safepath_platform_uefi.c` / `test/test_main.c`）。**非公开 ABI**：该类型不在 `stfs.h`，故**不动 ABI、不触发 `ABI_MINOR`** | **用实测判定而非读规范文本**：同一 `media` 指针两种解释对照，128 MiB 镜像得 **262144** 块（规范布局）vs **1** 块（旧定义）。修正后：`build.py` **233 项 / 0 失败**（新增 5 项）、`verify/vm_smoke.py` **15 项 / 0 失败**（OVMF 真固件：健康卷全链 + 篡改主总账后 `from_secondary=1` 且降级链路仍通）、`run_all.py` **exit 0** |
| 2026-09-26 | 上一行由**统筹代改**（协同文件 §7 #46；权属规定见 §2） | —— | **待 20 流追认**（§5.6 三步：§7 有行 ✅、包内本节有标记 ✅、等该包追认 ⏳） |
| 2026-09-26 | **B0 流真固件验收发现的第二个"字面量不取自规范"缺陷：EFI 状态码**。`STFS_EFI_TIMEOUT` 由 `ERR(15)` 改为 **`ERR(18)`**、`STFS_EFI_MEDIA_CHANGED` 由 `ERR(11)` 改为 **`ERR(13)`**，并补上此前**缺失**的 `STFS_EFI_VOLUME_FULL(11)` 与 `STFS_EFI_ACCESS_DENIED(15)`。后果（只在真固件特定分支现形）：`safepath_platform_uefi.c` 里 `if (s == STFS_EFI_TIMEOUT)` **永不命中真超时**（真 18 落通用分支 ⇒ 报成 `DEVICE_ERROR`），且真 `EFI_ACCESS_DENIED(15)` / `EFI_VOLUME_FULL(11)` 会被**误判**成"超时/换介质"——与 media 偏移那次同类 | 交付面（`safepath_uefi_types.h` / `safepath_platform_uefi.c` / `test/test_main.c`）。**非公开 ABI**（该头不在 `stfs.h`）⇒ 不动 ABI、不触发 `ABI_MINOR` | 修法：状态码按规范写，并在 `safepath_platform_uefi.c` 用**规范字面量为右值**加 **9 条静态断言**；金标准用例内追加 4 条运行期数值核对。证据：`build.py` **237 项 / 0 失败**（上批 233，+4） |
| 2026-09-26 | 上一行由**统筹代改**（协同文件 §7 #55） | —— | **待 20 流追认**（§5.6 三步：§7 有行 ✅、包内本节有标记 ✅、等该包追认 ⏳） |
| 2026-09-26 | **S2 第一步加性扩展：卷定位——按分区起始偏移打开**（`AC-D0.25` 的前置）。新增 `stfs_sp_placement_t`（**设备自述**块大小 / 起始字节偏移 / 簇大小）、`stfs_sp_placement_check()`、`stfs_sp_offset_attach()` / `stfs_sp_offset_detach()` 与 `stfs_sp_offset_ctx_t`（宿主提供内存）。四条语义：① 换算一律取**设备自述**块大小（真机要把**同一份镜像**挂成 512 与 4096 两种真设备都对）；② 容量**收缩为卷容量**；③ 卷内越界**一发都不发到底层**（否则会读到相邻分区/分区表）；④ 对齐必须**设备块与簇同时满足**，不满足即报错、**绝不自动取整**，且**零读**。**契约：`inner` 由调用方持有**——本层既不持有也不释放（真机事故见下行） | 交付面**加性**扩展（`safepath.c` +166 / `safepath.h` +77 / `test/` +221）；**既有入口与既有判据零改动** | `build.py` **302 项 / 0 失败**（原 237，+65 = 新增「卷定位」段）；`verify_freeze.py` 除**父仓 gitlink 项**（worktree 下的既有口径）外全通过。**真固件（QEMU+OVMF，`verify/vm_smoke.py`）234 项 / 0 失败**：`PART 512` 与 `PART 4096` 两档真设备都按偏移打开成功（`30 open rc=0`、`cluster_count=23878`、`40 ledger rc=0`）、**`same_512_vs_4096=1`**（两种真设备读出的卷级事实逐项相同）、**`fw child same=1`**（与固件自己的分区子句柄**两条路同义**）、负对照全红：偏移 +1（设备块不对齐）与 +512（块对齐但簇不对齐）与 4Kn 的 +2048 都报 `STFS_ERR_INVALID_ARG(-20)` 且 **reads=0**；错位置（+512 放宽簇 / +4096）读总账 `rc=101`（**判据有牙**：若实现偷偷向下取整回卷起点，这里会变成 rc=0） |
| 2026-09-26 | **真机事故：器具悬空指针（本包无责，但澄清了契约的用法）**。`tools/vm/uefi_probe.c` 的 `stfs_vm_attach_offset()` 把 `inner` 建成**本函数的栈局部** ⇒ 函数一返回 `octx->inner` 即悬空（本层按契约不持有它），前面几步只打印没压栈所以"看着正常"，直到 `stfs_st_open`（30 打开位图 → 真读扇区）把旧栈槽冲掉 ⇒ **`#UD 无效操作码`，RIP `0x00000000000B0000`**，`serial.log` 停在 `PART 512 30 geometry rc=0`。修法：器具改为**自有静态池**持有该存储（同刻最多 2 个包装存活：主设备 + 固件分区子句柄） | 器具（`tools/vm/**`，**非本包交付面**） | 修后同一场景跑通（`StFS-VM-PART OK`）。**三条可复用教训**：① 凡"持有调用方指针"的 API，器具的存储必须**比包装活得久**；② `#UD` 跳到**低位垃圾地址** ⇒ 先怀疑**悬空函数指针**，不是"指令坏了"；③ 这类缺陷**宿主侧零复现**（根本没有那条路径），只能靠真固件暴露。同批还修掉器具自身两处印字缺陷（标签截断上限 40 → 70：`boot_table_backup_lba=` 共 42 字符被切掉 `=`；`p_hex` 标签自带 `0x` 与打印器再加一个 ⇒ 印成 `0x0x…`）与 `vm_smoke.py` 两条主机断言字面（`MKPART` 输出里 `start_lba` 在 `count_sectors` **之前**）——**六条失败全是器具取字/印字，产品事实自始正确** |
| 2026-11-12 | **`__KERNEL__` 档由"头文件注释里的约定"升为**正式契约**（写进 README R-15），并补**机器判据**：`build.py` 新增**阶段 K**（独立于 UEFI 段）——正例 `-D__KERNEL__ -ffreestanding -nostdinc -nostdlibinc -I test/kfake` 编 `safepath.c` ⇒ EXIT=0；负例把内核档临时改回 `<string.h>` ⇒ **必须编不过**（夹具 `test/kfake/poison/string.h` 是一条 `#error`）。成因：drv-linux 重做 T20 负对照时发现"这一档没有任何机器判据"（`KERNEL` 在 `build.py` 与 `verify/stfs_pkg.py` 里零命中） | 交付面**加性**（`build.py` 新阶段 + `test/kfake/` 夹具 + README/FREEZE 文档）；**实现与既有判据零改动**（`safepath.h`/`safepath.c` 的内核档一个字节没动） | 阶段 K 单跑：正例 OK / 负例 EXIT=1（`poison/string.h:10: error`）；本包 **405 项 / 0 失败**（数值未变）；`safepath.c` 内核档真编译通过 |

---

## 1. 冻结基准

| 项 | 值 |
| :--- | :--- |
| 实现仓提交 | **本文件所在提交**（由父仓 `stfs` 的子模块 gitlink `stoa-impl` 指向） |
| **规范锚点** | **tag [`v1.0.1`](https://github.com/arrow1031/stoa-api-design/releases/tag/v1.0.1)** —— 附注 tag，指向 `b6df004`（`STFS_API_VERSION "1.0.1"`、`STFS_ABI_MAJOR 1`、`STFS_ABI_MINOR 1`）；**v1 ABI 自该 tag 起冻结** |
| ABI 上游（子模块指针） | `fs-api-design@b6df004` = tag `v1.0.1` 所指提交（tag 对象 `6dec197`） |
| 与前一指针的差异 | `50a9845 → b6df004` 仅文档（设计文档 / CHANGELOG / README），`stfs.h` **零差异** → ABI 完全等价；换用 tag 是为了长期可追溯 |
| 磁盘格式版本 | `STFS_DISK_FORMAT_VERSION = 2`（v2 超级块：`struct_size = 128`、`version = 2`、head CRC32C 覆盖 `[0,32)` / tail CRC32C 覆盖 `[40,struct_size)`、`feature_set_size = 32`、`[128,512)` 必须全 0；常量见 `stfs_disk_layout.h:54,88..91`，判据实现见 `D0-卷与分区管理/d0_selfdesc.c` 的 `d0_selfdesc_build_super()` / `d0_selfdesc_verify()`） |
| 规范依据 | meta 仓 `StFS开发包/20-兼容层与安全路径/开发包.md`（AC-20.1 ~ AC-20.13） |
| 验收状态 | **AC-20.1 ~ AC-20.13 全部通过**（测试 228 项检查 / 0 失败，Windows 宿主） |
| 工具链 | Python ≥ 3.8；zig（CI 实测 0.13.0，本地实测 0.16.0） |
| 冻结范围 | `safepath*.c/.h`、`stfs_disk_layout.h`、`safepath_uefi_types.h`、`test/` 的**行为与磁盘布局**；构建/核验脚本属共享设施（见第 5 节） |

---

## 2. 复现命令

```bash
git clone https://github.com/arrow1031/stoa-impl.git && cd stoa-impl
git submodule update --init                    # 取 stfs.h（指针即 ABI 版本钉）

export ZIG=<zig 可执行文件>                     # 或把 zig 放进 PATH
python verify/run_all.py                       # 六阶段：编译/测试/UEFI/交叉链接/静态检查/双编译
python "20-兼容层与安全路径/verify_freeze.py"    # 冻结前机械核验（本记录第 3 节的自动化部分）
```

---

## 3. 冻结时的验证证据

| 验证 | 环境 | 结果 |
| :--- | :--- | :--- |
| 全量验收（六阶段 + 228 项检查） | Windows / zig 0.16 | ✅ 通过 |
| **干净克隆复现**（从 GitHub 全新克隆 + 子模块后独立构建） | Windows / zig 0.16 | ✅ 通过 |
| CI 全量验收（六阶段 + 225 项检查） | ubuntu-latest / zig 0.13 | ✅ 通过（run #4、#5） |
| `verify_freeze.py` 机械核验 | 工作区 | ✅ 全过：格式常量 vs README、尺寸断言、事件记录锚定规范常量、AC 矩阵 13/13、无陈旧引用、指针一致 |
| Windows ↔ Linux 双向交叉链接 | 本机 + CI | ✅ 通过 |
| 无动态分配（目标文件符号扫描） | 两平台 | ✅ 无 `malloc`/`calloc`/`realloc`/`operator new` |
| 无断言（实现源码扫描，大小写敏感） | 两平台 | ✅ 为空 |
| 头文件 C11 + C++17 双编译 | 两平台 | ✅ 通过 |

> Linux 上为 225 项（比 Windows 少 3 项）：Windows 专有的路径编码检查
> （`GetTempPathW` / `_snwprintf` / `WideCharToMultiByte`）在 POSIX 下不适用，
> 属预期差异，不是覆盖缺失。

---

## 4. 已知边界与延后项（冻结不改，记录在案）

| 项 | 现状 | 归属 |
| :--- | :--- | :--- |
| **UEFI 硬性超时** | 事后检测：`EFI_BLOCK_IO` 为同步调用，固件无法抢占。契约"超时必返回错误"成立；"wall-clock 不超 100ms"在同步 BlockIo 下**不可能**成立 | `B0` 若需更硬行为，须先裁定固件侧可用机制 |
| **4Kn 媒体** | 读支持跨块搬运；写要求块对齐（不做读改写）；事件记录为 **512 B 扇区粒度**，故 4Kn 上事件追加返回确定性错误 | 格式 **v2** 议题（事件区粒度提到块级） |
| **事件区容量** | 主区 256 条 + 紧急借用区 64 条；轮转/排空协议属上层 | `50` / `60` |
| 并发模型与锁粒度 | 未定义；本包按"单线程无锁"这一安全默认实现 | 全局裁定（`10-公共约定` §10） |
| 崩溃一致性分级保证 | 未定义 | 全局裁定 |
| 配额 / send-recv / SMB 锁语义 | 未定义（能力位已预留） | 全局裁定 |
| **混合加速（NAND 缓存 / SLC 缓存）** | **禁止**（做了要出事；人类裁定 2026-11-11）；本包不涉及，**解冻前提不存在** | 本包不涉及 |
| **内核档（`__KERNEL__`）的编译面** | **契约已落地**（README R-15 + 阶段 K 机器判据）。但阶段 K 用**假内核头夹具**（`test/kfake/`）模拟 kbuild 的 `-nostdinc` + FORTIFY 宏；**真内核树**的编译证据仍只在 drv-linux 的 T20 kbuild 那一侧。⚠️ 残留风险：内核模块构建若漏 `-D__KERNEL__` 会落回自声明档、FORTIFY 撞宏复现，而报错指向 `fortify-string.h` 不指向"忘了 `-D__KERNEL__`" | drv-linux（T20 真编译）+ 本包（夹具与阶段 K） |
| **SSD 优化层（含 S2 / discard / TRIM）** | **在范围内 · 优化项**（"优化后可用"）；本包提供 discard capsule（`safepath.h:181/189/199`），驱动侧未接 ⇒ 必须修 | 本包（capsule）+ 驱动 |

---

## 5. 冻结后的变更策略

| 类别 | 例子 | 要求 |
| :--- | :--- | :--- |
| **允许**（不必重跑验收） | 文档措辞、注释、测试增强（不改行为）；`verify/` 共享设施与各包适配器的工程改动 | 直接提交 |
| **必须重跑验收并更新本记录** | `safepath*.c` / `safepath*.h` / `stfs_disk_layout.h` / `test/` 的任何行为或布局改动 | `python verify/run_all.py` 全绿 + `verify_freeze.py` 全过 |
| **属"解冻"，须先裁定** | 磁盘格式 v2、ABI 升版引起的两段式返回值语义变化、4Kn 事件区粒度调整 | 先在 API 仓或全局约定补规范，再动代码 |

> 构建与核验脚本（`build.py` / `verify_freeze.py` / `verify/stfs_pkg.py`）**不在冻结对象内**：
> 它们是全仓共享的工程设施，会随后续动作演进（例如新增包时扩充共享库）。约束只有一条——
> 设施改动后必须继续让本包同一批 `AC-*` 全绿，否则视为破坏冻结。

**下游使用约定**：`30`/`40`/`50`/`B0` 应引用本包 `stfs_disk_layout.h` 的常量与结构
（固定偏移、魔数、事件记录布局），**不得自建副本**；安全路径入口经
`stfs_sp_get_safepath_v1()` 取得，不直接链接内部符号。
新动作开工照 [`verify/template/`](../verify/template/README.md)（骨架 + 继承纪律）。
| 2026-09-26 | **整体化代码审计（单请求）发现的三处修正**（统筹代改）：① 事件扫描未查 `done != 1` ⇒ 后端违约时会用未初始化 `sec` 判槽位，改为返回 `STFS_ERR_CORRUPT`（与读路径 `done != count` 同口径）；② 自洽校验把 `boot_table_backup_lba == 0` 当损坏，导致 `secondary_lba == 0` 时**反而要求** backup != 0，与注释"副总长不存在时副引导表也必须不存在"自相矛盾 ⇒ 改为"同生共死"判定（**这是统筹自己 §14.5 批次引入的缺陷**）；③ `stfs_sp_uefi_io` 中 `set_timer` 失败静默 `armed = 0` ⇒ 违反"不静默降级"（纪律三），改为返回错误 | 交付面（`safepath.c` / `safepath_platform_uefi.c`） | 20 重建 **237 项 / 0 失败**（与修正前同值 ⇒ 无回归）；全仓门禁 **22/22**。来源：`StFS开发包/交接报告/代码审计-2026-09-26.md` #2/#3/#7 |
| 2026-09-26 | 上一行由**统筹代改**（协同文件 §7 #66） | —— | **待 20 流追认**（§5.6 三步：§7 有行 ✅、包内本节有标记 ✅、等该包追认 ⏳） |

---

## 6. 尾巴流 `W5`：规范常量的**字面量锁定**（加性 · 只追加）

> 病根：**字面量不取自规范**。已造成两次**只在真固件现形**的缺陷（`last_block` 偏移 20→24 的
> 容量误读；`STFS_EFI_TIMEOUT` 15→18 / `STFS_EFI_MEDIA_CHANGED` 11→13 的误判）。
> 尾巴流 `W5` 的判定：**补断言只是治标，机械判据才是治本**。

### 6.1 本批改动（`20-兼容层与安全路径/**`，纯加性）

| 文件 | 改动 | 性质 |
| :--- | :--- | :--- |
| `safepath_platform_uefi.c` | 新增 **4** 条取值对拍断言：`STFS_EFI_SUCCESS == 0`、`STFS_EVT_TIMER == 0x80000000u`、`STFS_TPL_CALLBACK == 8u`、`STFS_TIMER_RELATIVE == 0u`（右值一律**照 UEFI 2.x 规范书写**，注释写明出处与"不一致时改常量、永不改右值"） | **纯加性**：既有 24 条断言与实现**一字未改** |
| `build.py` | 新增**阶段 0**：`check_spec_constant_locks()` —— `safepath_uefi_types.h` 里**每一个规范常量**（对象式宏）都必须在 `safepath_platform_uefi.c` 里有一条 `STFS_STATIC_ASSERT(<常量> == ...)`；另带 `--self-test`（**7 例**合成违规）与 `--root`（可对副本目录跑负对照） | 加性；共享设施 `verify/**` **零改动** |

**为什么做在包内而不是共享设施**：本包是"字面量对拍"纪律的**所有者**（该头里全部常量都是
UEFI 规范字面量）；改 `verify/**` 的结构需先上报统筹（`尾巴流-起流.md` §4），包内阶段化检查
是**锁定面内**的加性改动。

### 6.2 机械保证（将来新增常量漏锁会红）

```
python 20-兼容层与安全路径/build.py                    # 常规构建：先跑阶段 0，再跑六阶段
python 20-兼容层与安全路径/build.py --spec-lock-check  # 只跑阶段 0
python 20-兼容层与安全路径/build.py --self-test        # 7 例合成违规，检测器必须有牙
```

实测（本批）：

- 当前交付面：`规范常量 13 个，取值对拍断言覆盖 13 个` ⇒ **PASS**（改动前只覆盖 9 个；
  `EFI_SUCCESS` / `EVT_TIMER` / `TPL_CALLBACK` / `TIMER_RELATIVE` 这 4 个此前**没有任何
  以求值对拍的断言**）；
- `--self-test` **7/7 通过**（含"头里新增常量、断言文件未同步 ⇒ 必红"这条存在理由）；
- **负对照（真的红了）**：把副本里 `STFS_TIMER_RELATIVE` 的断言删掉后
  `--spec-lock-check --root <副本>` ⇒ `FAIL ... 没有取值对拍断言：STFS_TIMER_RELATIVE`、`exit=1`。

### 6.3 门禁（本批）

| 门禁 | 结论 |
| :--- | :--- |
| `python 20-兼容层与安全路径/build.py` | ✅ 阶段 0 PASS + 六阶段**全部通过**（**302 项检查 / 0 失败**，与改动前**同值** ⇒ 测试面零改动） |
| `python 20-兼容层与安全路径/verify_freeze.py` | ✅ 全过（格式常量 / 尺寸断言 / 锚定 / AC 矩阵 / 陈旧引用 / 指针） |
| `verify/check_deps.py` / `header_coexist.py` / `quality_scan.py` | ✅ PASS / 0 失败 0 遮蔽 / PASS |

> **本包的公开头词汇表未变**（`safepath_uefi_types.h` 的常量名与取值一字未改，只加了断言），
> 故不涉跨包词汇、不涉 ABI。

---

## 7. B9 加性硬化：设备句柄绑定闸门（magic + `struct_size`，fail-closed）

**动机（隐患，不是评审建议）**：`stfs_handle_t device` 就是裸指针，"指针即句柄、无注册表"
⇒ **内存里是什么就信什么**。实测过的事故面：未初始化栈块 / 复用堆块 / 已释放句柄会被
当作合法描述符直接调三个函数指针（一跳非法地址）。故按人类指示"有隐患看到了就处理掉"
补一道**加性**闸门，**既有合法调用方行为零变化**。

### 7.1 改动面（加性）

| 位置 | 改动 |
| :--- | :--- |
| `safepath.h` | `stfs_sp_device_t` **尾部**追加 `uint32_t magic; uint32_t reserved2;`（**前成员偏移不变**，`sizeof` **56 → 64**）；新增 `#define STFS_SP_DEVICE_MAGIC 0x31445053u`（小端 `"SPD1"`）与导出声明 `stfs_status_t stfs_sp_device_validate(const stfs_sp_device_t *dev)`；§1c 文档块写明判据与**能力边界** |
| `safepath.c` | 新导出 `stfs_sp_device_validate()`；`stfs_sp_validate_ctx()` / `stfs_sp_offset_attach()` / `stfs_sp_device_can_discard()` 三处出口**先过闸**；`stfs_sp_offset_attach()` 出参补 `magic` |
| 12 个产出侧 | 平台实现（win/posix/uefi）、各包 `test_device.c`、`verify/fixtures/stfs_fixture.c`、`windows-driver/stfs_win.c`、`tools/d0_discard_probe.c` 填 `magic` |
| `40/ledger.c` | `test_volume_open_invalid_device_gate` 之外的**真实开卷路径**：在 `device == STFS_HANDLE_INVALID` 之后、**任何设备 I/O 之前**过闸，失败即回错误码并清 `ctx->magic`/`state` |
| `D0-卷与分区管理/d0_format.c` | 手工尺寸判据换成 `stfs_sp_device_validate()`（历史对"旧尺寸"的 `INVALID_ARG` 语义**保留**，坏 magic 追加拒绝） |

### 7.2 判据（顺序即语义）

`NULL` / 读或写回调为空 / `flags != 0` ⇒ `STFS_ERR_INVALID_ARG`；
`struct_size != 0 && struct_size < sizeof(stfs_sp_device_t)` ⇒ `STFS_ERR_STRUCT_SIZE_INVALID`；
**只有** `struct_size >= sizeof` 时才读 `magic`（**旧尺寸自述绝不越界读**）；
`magic != STFS_SP_DEVICE_MAGIC` 或 `reserved2 != 0` ⇒ `STFS_ERR_INVALID_ARG`。
保留 `struct_size == 0` 的宽松分支与 `INVALID_ARG` 旧码，是为了不打断既有返回码契约。

### 7.3 门禁（本批实测）

| 门禁 | 结论 |
| :--- | :--- |
| `python 20-兼容层与安全路径/build.py` | ✅ 阶段 0 PASS + 六阶段**全部通过**（**340 项检查 / 0 失败**；新增 `test_b9_device_bind_gate()` **17 项**） |
| `python 20-兼容层与安全路径/verify_freeze.py` | ✅ 全过（格式常量 / 尺寸断言 / 锚定 / AC 矩阵 / 陈旧引用 / 指针） |
| `python 40-元数据引擎/build.py` | ✅ **1308 项检查 / 0 失败**（含容量批量 123/0；开卷入口闸门负对照在 `test_volume_open_invalid_device_gate`） |
| `D0` / `B0` / `A0` / `05` / `30` / `50` / `60` / `70` / `80` / `90` / `tools` | ✅ 逐包 `build.py` 退出码 0（日志 `b9-logs/bld-*.log`） |

> **口径订正**：本节两个 "302 项" 是早前批次的历史留档（那时确实同值）；此后 B7 两批
> 动过测试面且未同步 README，故 `README.md` 的检查数前一篇幅一直写着 302。本次一并订正为
> **340 项**（现测值），旧行**不改写**（留档原则：历史行不下笔）。

### 7.4 负对照（有牙）

`test_b9_device_bind_gate()` **17 项**覆盖：合法描述符 ⇒ `STFS_OK`；`magic = 0` /
`magic` 翻一位 / `reserved2 = 1` ⇒ `INVALID_ARG`；`struct_size = sizeof - 8`（旧布局）
⇒ `STRUCT_SIZE_INVALID`（**且不越界读 magic**）；`memset(&dev,0,…)` 与 `NULL` ⇒ `INVALID_ARG`；
`can_discard()` 对未过闸描述符返回 **0**（否则回调会跳非法地址）；
**`0xAB` 毒化句柄过 20 层真实入口** `g_sp.ledger_parse()` ⇒ `INVALID_ARG` **且 `read_calls`/`write_calls` 未增**
（"如实拒绝 + 一发 I/O 都没发"是断言，不是声称）；`STFS_HANDLE_INVALID` ⇒ `INVALID_ARG`（既有闸门保持）；
真句柄 ⇒ `STFS_OK` 且确实发生读（证明闸门不是"一律拒绝"）。

### 7.5 能力边界（不许说大话）

魔数只能证伪"这段内存不是本层描述符"；**无法**证明该地址已映射、未被释放、未被换页——
那需要宿主平台 fail-closed 清零（`40/ledger.c` 同口径注释）。故本闸门把"垃圾数据被当描述符"
这一**实际发生过**的事故面关掉，但**不声称**"任意野指针都安全"。

### 7.6 ABI

`stfs_sp_device_t` 是**宿主接口**（设计仓按 `device_desc_size = sizeof(stfs_sp_device_t)` 引用），
尺寸 **56 → 64** ⇒ **ABI MINOR 1.6 → 1.7**。ABI 常量只存在于**冻结**的
`fs-api-design/stfs.h` / `index.d.ts` / `verify/consistency_check.py`——**本批次不越权修改**；
**已由 Lead 在设计仓同步落地**：提交 **`71e8b86`**（`STFS_ABI_MINOR` 6 → **7**、
`STFS_API_VERSION "1.4.0"`、`consistency_check.py` 期望值同步），本仓随后 **bump 子模块指针**
（`fs-api-design` gitlink → `71e8b86`）使 `verify_freeze.py` §6 的"本仓指针一致"**真绿**。
设计仓只按名引用该结构、未钉字段 ⇒ 除 ABI 号外**不存在字段级同步需求**；
与交接裁决 **R1**（"整批宽化后 ABI 号该怎么动"）一并处理。

## 8. B7：总账 88→104 + 三个簇号 + 旧卷不可读（**本批未抬版本号**）

> 登记缘由：包 20 是冻结包、总账是**盘上格式**。本批把 88 B 前缀加宽到 104 B，而
> **冻结记录里没有一节登记这次格式变更**——"动了格式却没在冻结面登记"比任何遗漏都硬。
> 本节的职责：把变更、旧字节的**实际**行为、以及"为什么不按宽度分叉"登记成可查的事实
> （与 `20/README.md` 的 B7 小节同口径：旧格式不存在 ⇒ 旧字节按魔数/CRC 判 `CORRUPT`）。

### 8.1 改了什么（盘上格式，只增不删）

| 项 | 旧 | 新 | 语义 |
| :--- | :--- | :--- | :--- |
| 总账前缀 | **88 B** | **104 B** | 三个簇号（`checkpoint_cluster` / `root_log_cluster` / `crossfile_start_cluster`）由 u32 宽化为 `stfs_cluster_t`(u64) |
| 簇号类型 | `uint32_t` | `stfs_cluster_t` | 唯一机制（设计仓 `57f72fc`）；本仓按 `sizeof` 跟手，不另立词 |
| 版本号 | `STFS_DISK_FORMAT_VERSION` | **未改动**（仅指本批） | 本批**不抬**盘面版本号：旧卷不解码、新卷照旧版本号写。★**后续已抬到 2**——v2 超级块（提交 `c15dd8c`，2026-12-02）以"特性位必须受 CRC 保护"为由另行解冻，理由与数值见 §8.5 |

### 8.2 旧卷的行为（**以代码为准**，并如实登记一处口径冲突）

**代码事实**（`20-兼容层与安全路径/safepath.c` `stfs_sp_ledger_from_sector()`）：
该函数把扇区 `memcpy` 成当前 `stfs_disk_ledger_t`，随后只做三件事——魔数、CRC32C、
版本/几何自洽——**没有任何按宽度（旧 88 B）分叉的判别路径**。函数上方有明确的口令注释：

> 旧卷不保留判别（人类口令，2026-10-05）：**单一格式、无兼容层** ⇒ 此处**不按宽度分叉**，
> 不为旧格式保留任何判别路径；任何非本版记录一律走既有的"魔数/CRC"判定即可；
> **不得在此加回"旧宽度 ⇒ NOT_SUPPORTED"之类的分叉**。

⇒ 因此读到旧 88 B 字节时，本层按"魔数 / CRC / 版本自洽"判定：CRC 覆盖面已变为 `[0,100)`，
旧记录在新范围上必然不符 ⇒ **`STFS_ERR_CORRUPT`**，**不是** `STFS_ERR_NOT_SUPPORTED`。
旧字节跨主副两本副本后由包 40 呈现为 `STFS_ERR_LEDGER_SECONDARY_CORRUPT`（腐败族终局码）。

**盘上确实有宽度字段**：`stfs_disk_ledger_t.struct_size`（偏移 8，`= 104`，落在 CRC 覆盖内）。
本层**不看**它（见上方口令注释：不按宽度分叉）；校验它的是包 40 的**直接副本读取面**
（`led_parse_v1`：不符 ⇒ `CORRUPT`；本批已把该处从 `NOT_SUPPORTED` 更正为 `CORRUPT`）。

### 8.3 填充与对齐纪律

* 新字段一律追加在原有字段之后，**不改既有字段的偏移与顺序**；
* 前缀按 8 字节对齐填充，填充字节必须**显式清零**（不用结构体赋值绕过）；
* 尺寸表、断言与 README 的数字必须同源（`verify_freeze.py` 会拦不一致）。

### 8.4 门禁

* `python 20-兼容层与安全路径/verify_freeze.py` 绿；
* `python verify/width_audit.py` 产品面 0 红（GATE-ROSTER 第 9 行）；
* `python verify/gate_all.py` 的 ② 段包含上述两项。

### 8.5 为什么可以不抬 `STFS_DISK_FORMAT_VERSION`

裁定「旧格式不存在」之后，**没有需要区分的第二格式**：宽度不符只是"这段字节不是本格式"，
按魔数 / CRC / 结构自述一律判 `CORRUPT`。因此不需要为"旧卷"再抬一个版本号——抬版本号
反而会造出"同一个盘面有两个拒绝理由"（版本不兼容 vs 数据损坏）的歧义。
抬 `STFS_DISK_FORMAT_VERSION` 当时仍属"磁盘格式 v2"的解冻项（本包 FREEZE §5），本批不动。

> ★**该解冻项已落地**（2026-12-02，提交 `c15dd8c`）：B7 的"宽度不符"确实仍只是麻烦（继续按 `CORRUPT` 判、
> 不加判别分支），但同一张盘面上后来出现了**另一种必须区分的形态**——v1 头部只有 36 B，特性位落在 `[36,...)`，
> 而 v1 的 CRC 只覆盖 `[0,32)` ⇒ 破损的特性位会被**静默接受**，可它决定的正是"这卷能不能写"。
> 于是头部按 `STFS-COORD/52` 附二重排成 128 B：`struct_size = 128`、`version = 2`、
> head CRC32C 覆盖 `[0,32)`、tail CRC32C 覆盖 `[40,struct_size)`（即 `[40,128)`）、`feature_set_size = 32`、
> `[128,512)` 预埋大区必须全 0；`STFS_DISK_FORMAT_VERSION` 由 **1 抬到 2**。
> 所以本节的结论只解释"B7 当批为什么可以不抬"，**不构成"现在仍是 1"的事实**：现值 = **2**
> （`stfs_disk_layout.h:54`，构造/校验在 `D0-卷与分区管理/d0_selfdesc.c`）。

### 8.6 **已裁定**：旧格式不存在 ⇒ 无判别路径（`CORRUPT` 即正确结果）

* **现状（代码）**：旧卷 ⇒ `STFS_ERR_CORRUPT`（不按宽度分叉，遵人类口令 2026-10-05）；
* **文档（`20/README.md` B7 小节）**：声称旧卷 ⇒ `STFS_ERR_NOT_SUPPORTED`；
* **为什么不能由实现流自己改**：给旧卷单独判别 = 加兼容层分支，**直接违反**"单一格式、无兼容层"
  的口令；反过来按现有代码去改 README 措辞，又等于替文档所有者改口径。
  两端都越权 ⇒ 只能登记为待裁定（与 R1 同性质）。
* **裁定（人类，2026-10-25）**：「旧卷？我们没发布就不存在旧格式，把那个格式当彻底不存在处理」。
  落地：
  1. **不加**任何宽度判别分支（保持 `safepath.c` 的"单一格式、无兼容层"）；
  2. `20/README.md` 已按裁定更正：不再声称 `struct_size` 自述 + `NOT_SUPPORTED`，
     改写为"旧格式不存在，88 B 字节按魔数/CRC 判定 ⇒ `CORRUPT`，这是有意取舍"；
  3. 负对照（B7-B1）随之确定：喂旧宽度字节 ⇒ 期望 **`STFS_ERR_CORRUPT`**；已落为
     `20/test/test_main.c` 的 `test_b7_old_width_bytes_are_corrupt`（实测 12 项 / 0 失败，
     并断言 **不是** `NOT_SUPPORTED`、**不是** `STFS_OK`）。


#### 8.6.1 ★2026-12-16 追补（task-189，二次裁定）：**这里为什么不需要宽度/版本判别**

背景：驱动的认领闸门原来手解总账时逐条判过 `struct_size` / `version` / `format_minor`；那段手解删掉
（改走本包的 `ledger_parse`）之后，有人（我）第一版把这四条等值检查搬进了 `stfs_sp_ledger_from_sector`。
**20 自己的用例 418/0 全绿，包 40 立刻红三条** —— 于是有了这次二次裁定。

### 三条红各自钉的是什么（40 是权威用例集）

| 用例 | 期望 | 第一版实测 | 结论 |
| :--- | :--- | :--- | :--- |
| `40/test_main.c:923`「包 20 的 L4 不按宽度分叉（无兼容分支）」 | `STFS_OK` | `-101` | 宽度字段改 **88** 且**重算 CRC**（只错宽度）⇒ 20 **必须**读得出来 |
| `40/test_main.c:942`「整卷装载 ⇒ 腐败族码（主账）」 | `-100` | `-101` | 同一份镜像的定性由 **40 自己的副本读取**给；20 抢了判断权就会把 `-100` 变成 `-101` |
| `40/test_main.c:17643`「DEGRADE-3：版本更高也照样挂上」 | `STFS_OK` | `-5` | 版本更高 = **将来的卷**：40 要「只读挂上 + `degrade_reason=版本不认识`」 |

### 为什么本包不需要这三条判别（判据分工，不是省事）

| 字段 | 谁判 | 本包为什么不判 |
| :--- | :--- | :--- |
| `struct_size`（自述宽度） | **没人当版本号用**；「这条记录不是本版」由**魔数 + CRC([0,100)）** 定完 | 宽度不是长度约束：本函数从 512 B 扇区 `memcpy` 104 B，永远读得出来。多判一次等于在 20 层长出**第二个格式判据** |
| `version` | 包 40（`degrade_reason = 版本不认识` ⇒ 只读挂上） | 版本更高是**将来的卷**，不是坏盘；20 一拒，40 连「挂上再降级」的机会都没有。本包只负责**如实回填** `out->version` |
| `format_minor` | 包 40（`ledger.c:2631` 只把**更旧**的次版本当拒的理由） | 更高的次版本不归判死管，同理 |
| `reserved0` | **本包**（唯一保留的拒绝） | 它**不是**版本/宽度判别：布局要求这一格恒 0，且落在 CRC 覆盖内 —— CRC 都过了还非 0，只能是写侧写出了垃圾（本版唯一写侧 `40/ledger.c::led_build_v1` 恒写 0） |

### 与 2026-10-25 裁定（「旧格式不存在 ⇒ 不加任何宽度判别分支」）的关系

**本包现在一条宽度判别都没有** ⇒ 完全遵守。旧宽度字节仍走「魔数/CRC ⇒ `CORRUPT`」（8.6 的落点不变），
`test_b7_old_width_bytes_are_corrupt` 的 ①② 逐条不动、仍绿。
（追补说明：第一版在 CRC 之后加过 `struct_size` 等值检查，码也是 `CORRUPT`、也不降级；它在**语义**上不违反
这条口令，但**事实上**与 40 的 `:923` 冲突 —— 冲突的裁决以 40 的权威用例为准，已整条移除。）

### 判据（防回潮）

`test/test_main.c::test_ledger_forward_compat_contract`（13 项）钉死：宽度更大/更小、版本更高、次版本更高
（主副同坏、CRC 自洽）⇒ **一律 `OK`**，且版本更高时 `out->version` 逐字回填；只有 `reserved0 != 0` 被拒
（只坏主副本 ⇒ 降级 `OK`+`from_secondary=1`；主副同坏 ⇒ `LEDGER_SECONDARY_CORRUPT`）。
把任何一条判别加回来，这条用例立刻红。

### 回归读数

| 命令 | 读数 |
| :--- | :--- |
| `python 20-兼容层与安全路径/build.py` | **418 项 / 0 失败**（含新用例 13 项） |
| `python 40-元数据引擎/build.py` | **4522 项 / 0 失败**（`[B7]`、`[DEGRADE-3]` 均在跑） |
| `python windows-driver/drvbuild.py --shared` | **OK=81 FAIL=0** |

---

## 2026-12-16 变更（几何/单位算术收编，行为零变化）

- `safepath.c` 的 `STFS_SP_SECTOR_SIZE` 由**字面量 512u** 改为**契约别名**（`stfs.h` 的
  `STFS_SECTOR_BYTES`）+ 一条静态断言。理由：同一个格式事实原来在本包、30 包、Windows 驱动
  各写一份（`512u` / `STFS_ST_SECTOR_BYTES` / `STFS_FS_SECTOR`），改口径要三处跟。
- `safepath.c:93` 与 `:905` 的三档簇大小判据改为调用契约的 `STFS_CLUSTER_SIZE_VALID(cs)`
  （包 40 的 `ledger.c`、D0 的 `d0_format_marker.c` 同批收编）。**判据与取值未变**：
  仍只接受 4096 / 16384 / 65536。
- 验收：本包 **418 项 / 0 失败**（与改前同值）。本次**不改任何结构、不改任何行为**，
  故不构成二次冻结，只是「同一事实的副本从 3 份收到 1 份」。