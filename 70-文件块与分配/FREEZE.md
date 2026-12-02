# 包 70（文件块与分配）· 冻结记录（批 70-A）

## 0. 冻结次序（先看这段）

- **冻结基准**：第 1 次冻结（批 70-A）。
- **本批冻结范围**：`AC-70.1` ~ `AC-70.5`，连续区间，逐条 `[x]`。
- **本批未具备**：`AC-70.6` ~ `AC-70.14`，逐条登记见 §4；未实现、未验证，不假装验过、不静默跳过。
- **当前指针哈希不在此记录**：指针以父仓 gitlink 为准。
- **阅读次序**：§0 冻结次序 → §1 冻结对象与范围 → §2 证据 → §3 AC 总表 → §4 未具备项登记 → §5 复现命令 → §6 边界与权属。
- **冻结前机械核验**：`python 70-文件块与分配/verify_freeze.py`（与本包 `build.py` 共用同一 `SPEC`，避免两处规格漂移）。
- **冻结后防线**：任何对本批已冻结文件的改动，都必须重走 §5 四道门禁；改动若扩大范围，批号右移。

## 1. 冻结对象与范围

- 包：`70-文件块与分配`（StFS 一期机械盘侧 · 文件块与分配）。
- 批次：**70-A**；机制域 = **预留分档 + 增长三档决策**（**纯判定层**）。
- 层次：本批**不读写磁盘**、**不调包 40/50 的持久化面**；`SPEC.includes=[]`、`SPEC.link_only=[]`。
- 本批落盘文件与职责：

| 文件 | 职责 |
| :--- | :--- |
| `stfs_block_alloc.h` | 公开头：状态码、写入模式、预留档位与查询结构、增长请求/结果结构、判定入口 `stfs_reserve_query` / `stfs_grow_eval`，以及常量关系的编译期锁定。 |
| `reserve.c` | 预留查询实现：小文件取绝对值档（不按比例），大文件按入参 `cluster_size` 向上对齐并做溢出保护。 |
| `grow.c` | 增长三档判定实现：预留内 / 占用间隔 / 按 `WriteMode` 迁移或拒绝；失败路径显式返回码，失败时**不写结果区**（无迁移副作用）。 |
| `test/test_reserve_grow.c` | 宿主侧用例：`AC-70.1`~`AC-70.5` 每条至少一个用例，均带负对照或边界；逐条打印 `AC-70.<n> PASS/FAIL` 标记与汇总行，失败仍返回非零。 |
| `build.py` | 构建适配器：只声明 `SPEC`（sources / headers / tests / uefi_sources / AC 区间等），六阶段构建与静态检查在共享库 `verify/stfs_pkg.py`。 |
| `verify_freeze.py` | 冻结前机械核验：复用 `build.py` 的同一份 `SPEC`，核对 `FREEZE.md` 要点与开发包「实现状态」`[x]` 区间。 |

## 2. 证据

### 2.1 六阶段构建与静态检查（`python 70-文件块与分配/build.py`）

| 阶段 | 内容 | 结论 |
| :--- | :--- | :--- |
| 1 | 编译（宿主编译 `sources` / `tests`） | PASS |
| 2 | 运行测试（`test/test_reserve_grow.c`） | PASS：`==== 64 项检查，0 项失败 ====` |
| 3 | 运行验收测试（**框架只判退出码**；逐条 `AC-70.<n> PASS` 标记由**测试自身打印**，日志可判读） | PASS：退出码 0；日志见 `AC-70.1`~`AC-70.5` 逐条 PASS + `==== 64 项检查，0 项失败 ====` |
| 4 | 对侧平台编译核验（UEFI freestanding 前置） | PASS：`uefi_sources` = `reserve.c` + `grow.c`，零 libc 依赖可编译 |
| 5 | 零分配器 / 无运行期断言扫描 | PASS：实现源无动态分配调用；无运行期断言关键字（大小写敏感扫描） |
| 6 | 头文件 C11 + C++17 双编译 | PASS：`stfs_block_alloc.h` 双标准下均通过 |

### 2.2 测试计数与逐条标记（`test/test_reserve_grow.c`）

运行日志（标记由用例运行期打印，机器可 grep `AC-70.<n>` 与汇总行）：

```
AC-70.1 PASS
AC-70.2 PASS
AC-70.3 PASS
AC-70.4 PASS
AC-70.5 PASS
==== 64 项检查，0 项失败 ====
```

- 汇总行的两个数字来自运行期真实计数（`g_checks` / `g_fails`），不是写死的常数。
- 每条用例的失败路径打印 `AC-70.<n> FAIL (line <L>)` 并让进程返回非零：**标记 + 退出码双重表达**。
- `SPEC.tests` 走**宿主编译**（可含 `<stdio.h>` 仅作日志）；`SPEC.uefi_sources` 才是 freestanding 面。

### 2.3 依赖与质量扫描

| 门禁 | 结论 |
| :--- | :--- |
| `python verify/check_deps.py` | PASS：本包 `build.py` 保持框架版，`SPEC` 可被依赖检查成功导入解析。 |
| `python verify/quality_scan.py` | PASS：`FREEZE.md` 存在且为成品内容；实现源无宿主头、无动态分配、无运行期断言关键字。 |

## 3. AC 总表（本批冻结范围内的结论）

| AC | 状态 | 用例函数 | 一句话结论 |
| :--- | :--- | :--- | :--- |
| `AC-70.1` | `[x]` | `t_ac_70_1_in_place` | 预留内一律就地扩展，`migrated==0`、`new_subject==subject`，不自行升级。 |
| `AC-70.2` | `[x]` | `t_ac_70_2_use_gap` | 预留用尽但间隔足够时占用间隔，仍 `migrated==0`；`reserved+gap` 边界与 `+1` 边界均有用例。 |
| `AC-70.3` | `[x]` | `t_ac_70_3_mode_respected` | 间隔不足时按调用方 `WriteMode` 执行：`IN_PLACE_ONLY` 明确失败且无副作用；允许迁移时缺候选报 `NO_TARGET`。 |
| `AC-70.4` | `[x]` | `t_ac_70_4_migrate_report` | 迁移时 `migrated==1`、`new_subject==migrate_candidate` 且新预留覆盖目标并按 `cluster_size` 对齐。 |
| `AC-70.5` | `[x]` | `t_ac_70_5_reserve_absolute` | 小文件预留取绝对值（≥64 KiB），1 字节与 32 KiB 拿到同一预留，证不按比例。 |
| `AC-70.6` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.7` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.8` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.9` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.10` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.11` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.12` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.13` | `[ ]` | — | 未具备，见 §4。 |
| `AC-70.14` | `[ ]` | — | 未具备，见 §4。 |

## 4. 未具备项登记（`AC-70.6` ~ `AC-70.14`）

| AC | 状态 | 未具备原因 / 依赖 |
| :--- | :--- | :--- |
| `AC-70.6` 删除即时回报 | `[ ]` | 需 `free.c`（整块蒸发 + 延迟释放）与 5 万文件计时基线（基线口径由协调给） |
| `AC-70.7` 回收按 extent 批量 | `[ ]` | 需 `free.c` + 包 40 的位图/世代面 |
| `AC-70.8` 新写入不用"延迟释放"簇 | `[ ]` | 需 `alloc.c` 的簇状态机 |
| `AC-70.9` 紧急保留 5% 不可占 | `[ ]` | 需 `alloc.c` + 容量阈值判定 |
| `AC-70.10` 迁入路径紧凑 | `[ ]` | 需 70 的迁入路径与碎片率测量 |
| `AC-70.11` 旧块释放晚于父日志偏移更新 | `[ ]` | 需 `defrag.c` + 50 的日志偏移写序 |
| `AC-70.12` 内核文件不迁移 | `[ ]` | 需 `defrag.c` + 90 的长期稳定区（`INV-6`） |
| `AC-70.13` 预留回收双条件 | `[ ]` | 需 `reclaim.c` |
| `AC-70.14` 封块正常返回 | `[ ]` | 需 `block.c`（头尾日志区 + 封块阈值） |

> 以上 9 条**未实现、未验证**，本批不认领；后续批次（70-B ~ 70-E）逐条销账。

## 5. 复现命令

```
python 70-文件块与分配/build.py
python 70-文件块与分配/verify_freeze.py
```

整包门禁（四道全绿才算完成）：

```
python 70-文件块与分配/build.py && python verify/check_deps.py && python verify/quality_scan.py && python 70-文件块与分配/verify_freeze.py
```

## 6. 边界与权属

- **簇几何 / 块几何 / 容量换算 / LBN 换算归包 30**；本包**不定义**任何几何常量，只在入参里接收 `cluster_size` 与容量类参数，并仅用它做对齐。
- 落位动作将来经包 40 公开头（`storage.h` / `meta.h`）调用；日志可见性经包 50（`journal.h`）。**本批是纯判定层，尚未接线**。
- 本包不复制 20/30/40/50 的推导公式、结构体或几何常量。
- 实机红线：不打开 / 不写入物理盘或真实卷（只读也算）；不跑 diskpart / sgdisk / parted / mkfs / format；不装驱动 / 过滤层；不让 QEMU 指向物理盘。写入面仅限 `F:\Workspace\**` 镜像、内存夹具与 QEMU 客户机内部。

## 7. 后续变更留痕（只追加）

> 规则：本节只**追加**，首次冻结事实（§0~§6）一字不改。冻结后**任何**已冻结文件的改动，
> 都在此登记"改了什么 / 为什么 / 门禁结果"，并重走 §5 四道门禁。

### 7.1 D-70：公开头重定义了冻结 API 已拥有的两个类型（2026-09-26 晚，统一代改，待 70 流追认）

- **触发**：上游令"接线丢虚拟机测试"——把 30/60/70 放进**同一个编译单元**做真机接线时，
  编译立刻失败：`stfs_block_alloc.h` 重定义了 `stfs_write_mode` / `stfs_subject_state`，
  且**取值与冻结 API 不同**（`IN_PLACE_ONLY` 0 vs 1；`DEAD` 2 vs 3）。
  完整根因、危险性与通用规则见 **`verify/反面案例/D-70-重定义冻结API类型.md`**。
- **裁定**（上游令）：**全部保持孤岛 + 不做依赖的完全对齐**——本包继续零依赖
  （不 include `stfs.h`），但系统里不得存在第二套词汇。
- **改了什么**：
  1. `stfs_write_mode_t` → **`stfs_blk_write_mode_t`**：**带包前缀 + 与 API 逐值等同**
     （0~4 五档）。新增编译期锁定 `STFS_BLK_LOCK(write_mode_values_match_api, ...)`；
     合成层（`tools/vm/uefi_wiring.c`）另有跨包静态断言逐值对拍。
     `grow.c` 语义随之收紧：`IN_PLACE_ONLY` 与 `DEFAULT` ⇒ 不迁移；`ALLOW_SPLIT`/`APPEND`
     超出本包模型 ⇒ 显式 `STFS_BLK_ERR_BADARG`。**对既有两档调用方行为逐位不变**。
  2. `stfs_subject_state_t` → 删除，改为 **`stfs_blk_subject_slot_t`**：本包**不再拥有、
     也不解释**主体状态的取值（那是包 40 的词汇），只做"取值为 `expect` 时改成 `mark`"。
- **受影响文件**：`stfs_block_alloc.h`、`grow.c`、`free.c`、`test/test_reserve_grow.c`、`README.md`；
  `build.py` / `verify_freeze.py` 未动（本节列的文件都在 §1 的冻结清单内，故按 §0 规则留痕）。
- **`AC-70.6` 用例加强**：新增"**取值不可知性**"断言——换一组完全不同的调用方取值（`7 → 9`）
  也必须照写；若将来本包又自建主体状态取值，该断言立刻变红。
- **门禁结果**（重走 §5 四道）：
  - `build.py`：**114 项检查 / 0 项失败**，`AC-70.1`~`AC-70.14` 逐条 PASS；
  - `verify/check_deps.py` / `verify/quality_scan.py` / `verify_freeze.py`：见提交记录；
  - **新增判据** `verify/header_coexist.py`：单包基线 7/7 OK、两两共存 **21/21 OK**
    （修复前：70 对其余 6 个包**全 FAIL**）；
  - 真机：`verify/vm_smoke.py` 里 30+60+70 进同一固件镜像，70 的迁入写回调在**真卷**上搬簇并读回逐字节一致。

### 7.2 `W4`：两条**同机相对判据**的口径写实与机器化（只追加）

- **触发**：meta `70-文件块与分配/开发包.md:254` 登记——`AC-70.6` 的计时与 `AC-70.10` 的碎片率
  均为**同机相对判据**（已在用例内实测打印），"跨机绝对值口径仍待协调统一"。
  口径没说死 + 没有机器防线 ⇒ 将来极易被当成**绝对阈值**（换台机器就假红/假绿）。
- **裁定（`尾巴流-起流.md` `W4` 取②：保留同机相对口径，但三件事都做）**：

  1. **口径写进 AC 文字**（本节即其落地面；meta 侧同文由协调回写）：

     | AC | 口径原文（**判据只此一份，不许当绝对值**） |
     | :--- | :--- |
     | `AC-70.6` | `T_del * 10 <= T_trav`，**且** `T_del` 在 5000 / 50000 两规模下增长不超过 **2 倍**。`T_del` / `T_trav` **必须取自同一次运行的同一台机器**；判据形态是**比值 + 规模无关性**，**不可跨机比较**——`T_del=0.015us` 这类绝对微秒数只是该次运行的**打印值**，不是判据。 |
     | `AC-70.10` | `mig_frag <= base_frag / 5`：基线 `base_frag` 是**同一次运行内**的对照路径碎片率；判据形态是**相对基线的比值 + 上界**，**不可跨机比较**——`mig_frag=0 / base_frag=1133` 是打印值，不是判据。 |

  2. **包内 `FREEZE.md` 写清"不可跨机比较"**：本行以下逐字成立 ——
     **`AC-70.6` 的计时与 `AC-70.10` 的碎片率均为同机相对判据，不可跨机比较。**
     两处被比较的量必须在**同一次运行**内取得；任何跨机器 / 跨负载 / 跨构建的绝对时间或
     绝对碎片率比较**不构成本包的判据**，据此判红或判绿都无效。
  3. **机械判据防止将来被当成绝对阈值**（见下）。

- **机械判据**（做在**本包** `build.py` 的阶段 0，属锁定面内的加性改动；共享设施 `verify/**` **零改动**）：
  - **R1 禁止绝对时间阈值**：`test/*.c` 里不得出现"时间量与常数比较"的三种形态
    （`ms <= 60` / `elapsed_ms < 100` / `> 500us`）。把毫秒值当**入参**（`r->idle_ms = 10000u`）
    或**打印**仍然允许——被禁的是"拿机器相关的常数当判据上界"。
  - **R2 口径在场**：本文件必须出现「同机相对」与「不可跨机比较」两条口径（删掉即红）。
  - **自带牙**：`python 70-文件块与分配/build.py --self-test` ⇒ 合成违规 **8 例全过**
    （三种绝对阈值形态各一条 + 注释散文不误伤 + 两条口径缺失各一条 + 组合违例）。
- **红线遵守**：**判据只增不减**——`AC-70.6` / `AC-70.10` 的**阈值与结论一字未改**，
  本批只**新增**口径表述与机器判据；`test/*.c` 的既有断言零改动。

### 7.3 批 70-F：包 70 升级为**有状态空闲空间分配器**（`AC-70.15` / `AC-70.16`，只追加）

> §0~§6 按本节规则**保持原文**（那三节写的是 70-A 首次冻结时的事实，含"6~14 未具备"）；
> **最新总表**以 `README.md` §1.1 与 meta `70-文件块与分配/开发包.md`「实现状态」为准。

- **触发**：维护者令"**把包 70 升级为有状态空闲空间分配器**，并**同一批**接到工具侧真实消费者"。
  设计总纲 `:1070-1073`：空闲段的**权威在 70 / 宿主**，落点在**工具侧**；
  `:1103`：完成 = **生产路径可达 + 真实消费者 + 闸门真执行**。
- **第 0 步（先查"我设计里不是有吗"）**：先清点本包**已有**的回收/清理/压缩设计，**复用**而不是新发明：
  - 已有且复用：`free.c` 的"整块蒸发即时标记 + 按 extent 批量回收 + 延迟释放状态机"（70-B）、
    `reclaim.c` 的**时间 ∧ 使用率**双条件回收（70-E `AC-70.13`）、`defrag.c` 的块级整理**顺序闸门**
    （先更偏移后释放旧块，70-E `AC-70.11`）、`block.c` 的紧凑化度量 `stfs_compact_tail_gap`。
  - 已有但**缺"标回已用"的接口**：`meta.h` 现无该面（设计总纲 `:1073` 已写明）。
  - **缺口**：① 一个**有状态**的空闲空间账（谁已分配/谁空闲）本包原先没有（纯判定层）；
    ② 重建时"哪些簇已被占用"的**盘上凭据**不足 —— 40 的 `FILE_EXTENTS` 只回
    `[runs][block_count]`（8 B），**拿不到**文件数据链的簇区间。故本批**保守重建**
    （`[0, 水印)` 一律记为已用，宁可浪费不误发），并把这个缺口登记为后续项。
- **改了什么**（新增为主，零格式改动）：
  1. **新增** `alloc_internal.h`（内部头：上下文布局 / 每簇 2 bit 状态码 FREE/USED/RESERVED/HELD）、
     `alloc_state.c`（`ctx_bytes`/`init`/`note_extent`/`seal`/`states`/`space`/`diag`）、
     `alloc_run.c`（`reserve`/`release`/`hold`/`unhold` + next-fit 候选段判定）；
     `stfs_block_alloc.h` 追加公开面（状态码、用途码、标志、容量公式、坏道判据回调）与编译期锁定。
  2. **语义**（规格 `决策-有状态分配器.md` §7 R1/R2/R4/R5/R6/R7/R8 + §8.2/§8.3）：
     `reserve` ⇒ 已发出（可 `release`）；`hold` ⇒ **保留**（占用但不发出，`states` 一律报**已用**）；
     重建登记的既有占用 ⇒ 不发也不可 `release`，回收走 `hold`+`unhold` **授权通道**（§8.3）。
     「查不到坏道**不得当好**」：未授权即 `BAD_CLUSTER` 且**无部分效果**；显式授权才降级且
     `diag.degraded_no_bad` **可见**。
  3. **同批接线（工具侧真实消费者）**：`tools/stfs_use.c` 的**位图替身（`use_bit_get/set`/
     `use_find_run*`/`use_alloc_clusters`/`use_free_clusters`/`use_query_states`）整段删除**，
     宿主五件套全部改接本包；新增 `alloc <info|states|check>` / `defrag <path>` 触发面，
     `reclaim [path]` 改走授权通道（`free_clusters` 命中"重建登记"区间时用 `hold(RECLAIM)`+`unhold`）。
     `tools/build_stfs_use.py` 的 `TOOL_PKGS` 加入本包。
  4. **文档同步**：`README.md`（§1 本批范围 / §1.1 前序批次 / §2 文件清单 / §3 AC 表 / §5 未具备）、
     meta `70-文件块与分配/开发包.md`（验收标准 +2 行、实现状态 +2 行 `[x]` + 批 70-F 说明）。
- **门禁结果**（重走 §5）：
  - `build.py`：`checks=114 fails=0`、`RESULT OK`，`AC-70.1`~`AC-70.16` 逐条 PASS；
  - `verify_freeze.py`：`AC-70.1 ~ AC-70.16 全部标记 [x]` ⇒ **全部通过**（此前 15/16 未标记 ⇒ 红）；
  - `verify/wired_consumer.py`：`无新增（棘轮成立）`（394 个公开符号；新符号全部有工具侧消费者）；
  - `verify/quality_scan.py --only 70-文件块与分配`：**PASS（无发现）**；
  - 工具侧：`python tools/build_stfs_use.py` ⇒ `OK`；`python tools/use_e2e.py` ⇒
    `==== stfs_use 设备承载模式端到端：通过 129 项，失败 0 项 ====`（退出码 0）。
    > **计数更正（不许悄悄改数，写明原因）**：此处原文写 **98 项** —— 那是**批 70-E 时代**的旧数。
    > 批 70-F 补进 `alloc`/`defrag` 触发面后实测已不止 98；批 70-G（本节 §7.4）再补 12 条
    > （`defrag` 实测判据 3 条 + `defrag-journal` 正片 5 条 + 三个负对照 4 条）⇒ **本批实测 = 129 项 / 0 失败**。
    > **原因：用例数变了**（不是放宽、不是删断言）；判据**一条未删**，只增。
- **负对照实测（有牙，红/绿两态原文）**：
  - 注入 ①（`alloc_run.c` 的 `hold` 里把 `STFS_BLK_CODE_HELD` 改成 `STFS_BLK_CODE_FREE`）：
    `  [fail] 保留区在 states 里必须报已用（报空闲 ⇒ R1 破 ⇒ 必红）` → `AC-70.16 FAIL`、
    `checks=114 fails=12`、`RESULT FAIL`（同一次运行里 `AC-70.15 PASS`，故障被**定位**在 70.16）。
  - 注入 ②（`alloc_run.c` 的 `reserve` 里 `ctx->sealed == 0u` 闸门改为恒假）：
    `  [fail] seal 之前 reserve 必须 NOT_READY（少这道闸门必红）` → `AC-70.15 FAIL`。
  - 两次注入后**按字节还原**（SHA-256 `A9547359…50AE` 还原后一致）⇒ 再跑：
    `AC-70.15 PASS` / `AC-70.16 PASS` / `RESULT OK` / `全部通过`（退出码 0）。
- **未达成 / 受限（如实登记；本批收口后改口径）**：
  1. 跨会话**精确**重建 —— **障碍已消除，实现待做**（改口径，见 §7.4.5）：
     原登记"缺 40 的『文件数据链簇区间』公开面"⇒ 工具侧保守重建（`[0, 水印)`）。
     批 R1-v1退役（`40-元数据引擎/FREEZE.md` 新增节）把**内嵌 `next_blk` 的旧数据链**从格式里退役 ⇒
     块序的唯一真相变成**位置映射**，而映射**本来就有公开读面**（`stfs_meta_file_map_load`）⇒
     不再需要新增 40 公开面。**本批仍未把保守重建换成精确重建**（那是紧随其后的一件），
     故此处**不宣称已闭合**，只登记"卡点消失"。
  2. 只读挂载窗口内的**整卷**坏道判据 —— ✅ **本批闭合**（30 层收口，见 `30-存储抽象层/FREEZE.md` §7
     与 `README.md` R-9）：淘汰脏片时"落盘被拒且原因为**只读/写保护**"⇒ **照样淘汰 + 可见计数**
     （`stats.bitmap_evict_unpersisted` + `bitmap_needs_rescan`），**仍用 8 槽**达成
     `查不到 0 簇` / `degraded=0` 常态；负对照（可写挂载 + 介质写超时，**非**写权限类错误）仍原样抛错。
  3. `AC-70.11` 的"真实调 50 日志偏移接口" —— ✅ **本批闭合**（§7.4）：新增实测入口
     `stfs_defrag_block_wired()` + 两个可见结论码，工具侧 `defrag-journal` **真用 50 的公开读面**
     读父条目 `child_cluster` 作实测值。

---

## 7.4 批 70-G：整理的**真实接线**（`AC-70.11`：自述 → 实测，只追加）

> **§0~§7.3 保持原文**（其"未达成/受限"三条已按本节口径在 §7.3 就地改口径并注明）。
> 性质：**闭合一条被显式授权的功能降级**（原状 = "偏移是否已指向新块"由本包**自述**，无实测凭据）。
> **零盘上格式改动**（本包不落盘）；既有公开函数签名与返回码语义**零改动**（只**新增**）。

### 7.4.1 改了什么

| 面 | 位置 | 改动 |
| :--- | :--- | :--- |
| 探针契约 | `stfs_block_alloc.h` | **新增** `stfs_defrag_offset_probe_fn` + `stfs_defrag_wiring_t`（**独立接线结构**，不塞进既有 `stfs_defrag_request_t`）；**新增**两个可见结论码 `STFS_BLK_ERR_NOT_WIRED = 15`（测不到）/ `STFS_BLK_ERR_OFFSET_MISMATCH = 16`（测到不符）；结果结构尾部**加性**新增 `offset_cluster` / `offset_probe_calls` / `offset_measured` / `offset_matches_new` / `offset_probe_failed` / `offset_self_reported` |
| 实测入口 | `defrag.c` `stfs_defrag_block_wired()` | 调 `wiring->offset_probe` **实测**父日志偏移；**只有实测值 == `new_lba`** 才落 `OFFSET_UPDATE(seq=1)` 并继续释放旧块；测不到 ⇒ `NOT_WIRED`、测到不符 ⇒ `OFFSET_MISMATCH`，**两种都一个簇都不放**（fail-closed） |
| 旧面保留 + 自述标签 | `defrag.c` `stfs_defrag_block()` | ABI/行为**一字不动**；但结果里 `offset_self_reported = 1` / `offset_measured = 0` / `offset_probe_calls = 0` ⇒ "自述"与"实测"在**结果面**分得开（包 90 `layout.c` / B0 用例走内核闸门路径，一个字节都不用改） |
| 工具侧生产接线 | `tools/stfs_use.c` | **新增** `defrag-journal` 子命令：**真用 50 的公开读面**（`stfs_journal_head_read` + `stfs_journal_entry_read`）读父条目 `child_cluster` 作为实测值；`defrag <path>` 改用 `stfs_defrag_block_wired()`，探针真查 40 公开面主体表行 `obj_cluster` |
| 用例 | `test/test_defrag_reclaim.c`、`mutate.py`、`tools/use_e2e.py` | 四种探针（已指向目标 / 仍指旧块 / 读不到 / 根本没注入）+ 旧面自述标签；`mutate.py` 加 3 条针对"自述 vs 实测"边界的变异；`use_e2e.py` 加 12 条（含三个负对照） |

### 7.4.2 判据（why）

- **"测不到"与"测到不符"必须是两个不同的可见结论码**：前者是"还没接线"，后者是"接了线但偏移真的没更新"；
  同码即静默误判（`STFS_BLK_LOCK(defrag_wiring_codes_distinct, …)` 编译期锁住三者互不相等）。
- **fail-closed 是唯一安全方向**：`new_lba` 只说明"目标在哪"，**不说明"偏移已经改过去"**。
  偏移仍指着旧块时释放旧块 ⇒ 悬空引用 ⇒ 数据损坏；故实测未成立时**一律不释放**。
- **为什么不把探针塞进 `stfs_defrag_request_t`**：该请求已有跨包调用方在栈上**逐字段赋值、不整块清零**；
  往中间加函数指针会让它们把**未初始化的野指针**传进来（跨包 UB 且静默）⇒
  独立结构 + 显式 `struct_size` 让"接线"成为调用方的**显式动作**。

### 7.4.3 验证证据（本批实测）

| 面 | 结论 |
| :--- | :--- |
| 包内六阶段 | ✅ 全部通过（`build.py` `RESULT OK`；`AC-70.1`~`AC-70.16` 逐条 PASS） |
| `verify/wired_consumer.py` | ✅ 棘轮成立：`stfs_defrag_state_consistent` / `stfs_defrag_trace_order_ok` 由"无消费者"移出基线（**棘轮只减不增**，`verify/wired-baseline.txt` −2 行） |
| 工具侧 | ✅ `python tools/use_e2e.py` ⇒ `==== stfs_use 设备承载模式端到端：通过 129 项，失败 0 项 ====`（退出码 0） |

### 7.4.4 原文行（改前 → 改后）

改前（判据由本包**自述**，无实测凭据）：
```
AC-70.11 raw G: rc=0 migrated=1 self_reported=1 measured=0 probe_calls=0 trace.count=2
```
改后（**实测**面：探针真的被调用，且只有实测值 == 目标才落顺序）：
```
defrag_wired: rc=0 probe_calls=1 measured=1 self_reported=0 offset_cluster=1564 new_obj=1564 matches=1 trace.count=2 seq=(1,2) released=1 migrated=1 interrupted=0 no_move=0
defrag_journal_result: OK mode=ok rc=0 expect_rc=0 observe_A_free=1 released=1 measured=1578
```
负对照（都必须红，实测均非 0 退出）：
```
defrag_wired: rc=15 probe_calls=0 measured=0 self_reported=0 ... （--no-probe）
defrag_journal_result: REFUSED-AS-DESIGNED mode=no-probe rc=15 expect_rc=15 observe_A_free=0 released=0
defrag_journal_result: REFUSED-AS-DESIGNED mode=lie-offset rc=16 expect_rc=16 observe_A_free=0 released=0
defrag_journal_result: INTERRUPTED-AS-DESIGNED mode=stop-after-offset rc=0 expect_rc=0 observe_A_free=0 released=0
```

### 7.4.5 与 ①（精确重建）的关系（只登记，不宣称已闭合）

见 §7.3 第 1 条的改口径：**卡点（缺 40 的数据链区间公开面）已由"v1 内嵌链退役"消除**
（`40-元数据引擎/FREEZE.md` 新增节），但**把保守重建换成精确重建仍属后续一件**，
本批**不宣称 ① 已闭合**。

---

## 7.5 批 B10：搬动脚印（生产面 ＋ 内存面）与冷却闸门（**只追加**）

> 阅读口径：§0~§7.4 **逐字保留**；本节只登记 B10 在 70 侧的增量。
> **零盘上格式改动**（本包不落盘）；既有公开函数签名与返回码语义**零改动**（只**新增**）。
> 定位（B10 ②）：**谁产生脚印** = 整理（本节）；**谁消费脚印** = 包 50 的载荷链接条目
> （`journal.h` §3c ＋ `stfs_journal_payload_link_append_chain()`）；**旧块什么时候可复用** = 本节的冷却闸门。

### 7.5.1 改了什么（旧 → 新）

| 面 | 位置 | 旧 | 新 |
| :--- | :--- | :--- | :--- |
| 脚印生产面 | `defrag.c` `stfs_defrag_block_footprinted()` ＋ `stfs_block_alloc.h` | 整理释放只有"实测偏移 → 释放"（§7.4） | 整理的**脚印版**：= `stfs_defrag_block_wired()` 的全部纪律（偏移仍须**实测**成立）＋ 一条硬顺序「**先登记脚印 → 后释放旧块**」 |
| 脚印落地面 | `stfs_block_alloc.h` | —— | `stfs_defrag_footprint_t{seq, old_lba, new_lba, file_id, kind, clusters}` ＋ `stfs_defrag_footprint_sink_fn` ＋ **独立**接线结构 `stfs_defrag_footprint_wiring_t{struct_size, sink, sink_cookie}`（不塞进既有 `stfs_defrag_request_t`） |
| 结果面 | 同上 | trace 序 `OFFSET_UPDATE(1) < FREE_OLD(2)` | 尾部**加性**新增 `footprint_seq` / `footprint_old_lba` / `footprint_new_lba` / `footprint_file_id` / `footprint_sink_calls` / `footprint_registered` / `footprint_unwired` / `footprint_failed` / `footprint_identity_reported`；顺序面新增 `FOOTPRINT(2)` ⇒ trace 序 `OFFSET_UPDATE(1) < FOOTPRINT(2) < FREE_OLD(3)` |
| 内存面 | `defrag.c` | —— | 定长环（`STFS_DEFRAG_FOOTPRINT_SLOTS = 16`，**无动态分配**）：`stfs_defrag_footprint_count/total/at/latest_for/reset`；环满**覆盖最旧**，但 `total`（累计成功登记次数）仍看得见 |
| 冷却闸门 | `stfs_block_alloc.h` ＋ `defrag.c` ＋ `free.c` | "释放过的簇何时可复用"由各入口自定 | `stfs_cooling_gate_t`（40 B）＋ `stfs_cooling_gate_eval()`（**唯一实现点**，头内 `static inline`）；两条释放路径调**同一个判词** |
| 冷却版释放入口 | 同上 | —— | 普通释放 `stfs_delayed_release_cooled()`（闸门 ＋ 既有 `stfs_delayed_release()`）；整理释放 `stfs_defrag_block_cooled()`（脚印 ＋ 闸门） |

旧入口 `stfs_delayed_release()` / `stfs_defrag_block()` / `stfs_defrag_block_wired()` /
`stfs_defrag_block_footprinted()` 的 ABI、行为与结果字段**一字不动**（旧断言与旧期望值因此不变）。

### 7.5.2 判据（why）

- **脚印必须先于释放**：脚印是"旧块 → 新块"的唯一凭据；先释放 ⇒ 旧块没了，脚印里的旧块指向空。
- **未接线就是红**：`fp_wiring == NULL` / `sink == NULL` ⇒ `NOT_WIRED` ＋ `footprint_unwired = 1`，
  **旧块一个簇都不放**；落地面返回非 OK ⇒ **原样透传该码** ＋ `footprint_failed = 1`，同样不放（fail-closed）。
- `footprint_identity_reported` 把"身份未知"（`file_id == 0`）**显式登记**成缺口，而不是悄悄记一条查不到的脚印。
- **冷却阈值只从入参来**：阈值 0 ⇒ `BADARG`——0 **不是**"冷却期 0 / 水位 0"，
  那是把"没给阈值"当成"冷透了"＝假绿；不想冷却的调用方走**不带闸门的入口**。
- **比较方向与回收侧同一口径**（`stfs_reserve_reclaim_eval()`，`AC-70.13`）：时间
  `idle_ms >= idle_threshold_ms`、水位 `usage_ratio_permille < usage_threshold_permille`；回收侧本批**一字不动**。
- **闸门在 `release_safe` 之前** ⇒ `release_safe == 1` 也绕不过闸门（冷透是物理前提）；
  没冷透的簇进**延迟释放**（`DELAYED` ⇒ 不可被新写占用——这条 70-B 就有的规则本批不动）。
- **为什么闸门本体是头里的 `static inline`**：90 / B0 / `vm_smoke` 只链接 70 的**一部分** `.c`，
  闸门若只放在 `.c` 里会链接不到；放头里让"只有一处判词"与"各链接子集都能用"同时成立。

### 7.5.3 验证证据（本批实测）

```
python 70-文件块与分配/build.py     # 六阶段全过；checks=282 fails=0
```

- `== 包 70 B10 追加测试：搬动脚印（生产面 ＋ 内存面）==` ⇒
  `B10 PASS (footprint registered before FREE_OLD: 85 checks, sink observed USED states, unwired/refused fail-closed, memory face capped at 16 slots)`；
- `== 包 70 B10-S4 追加测试：冷却闸门（释放过的簇什么时候才可复用）==` ⇒
  `B10-S4 PASS (one cooling verdict shared by both release paths: 168 checks, not-cooled ⇒ DELAYED stays unreusable, no FREE_OLD on the trace)`；
- 既有 `AC-70.1` ~ `AC-70.16` 逐条 PASS（旧断言一行未改）。

### 7.5.4 未做 / 边界

- **本包不落盘**：脚印只是**登记动作**的凭据；真正把它写进日志的是**包 50** 的
  `stfs_journal_payload_link_append_chain()`（`journal.h` §3c）——落地面由宿主 / 集成层提供。
- 冷却的时间值是**同机相对**量（只与同一次调用里的阈值比，**不可跨机比较**），与 §7.2 的口径同源。
- `require_both = 1`（时间 ∧ 水位）是**规范口径**；`0`（或）只作为**负对照入口**存在，不改变规范语义。
- **不引入任何版本判别分支**；既有实现面（`alloc.c` 的"`DELAYED` 不可用"、回收侧双条件）一字不改。

---

## 7.6 批 B10-R：**回收面**（删除 / 回收 / 压力抢占 的脚印与冷却）（**只追加**）

> 阅读口径：§0~§7.5 **逐字保留**；本节只登记 B10-R 在 70 侧的增量。
> **零盘上格式改动**（本包不落盘）；既有公开函数签名、返回码语义与结果结构**零改动**（只**新增**）。
> 定位：B10 说清了"搬动要留脚印"；本节补的是"**归还**（删除 / 回收 / 压力抢占）也要留脚印"。

### 7.6.1 改了什么（旧 → 新）

| 面 | 位置 | 旧 | 新 |
| :--- | :--- | :--- | :--- |
| 回收入口 | `stfs_block_alloc.h` ＋ `defrag.c` | 回收（删除后归还簇）只能走 `stfs_reclaim_extents()`（extent 批量落地，**无脚印**）或 `stfs_delayed_release()`（状态机，**无脚印**） | `stfs_free_footprinted()`：**先登记脚印 → 再过闸门 → 才写状态表**；未接线 / 落地面拒绝 ⇒ 一个簇都不动 |
| 脚印原因 | 同上 | `kind` 只承载卷属性（搬动面） | `stfs_footprint_kind_t`：`0/1` 与卷属性**同值**（旧面原样），`4 = RELEASE`、`5 = PREEMPT`（归还原因，取值域不重叠） |
| 登记点 | `defrag.c` | `fp_register()` 内联"落地面 → 内存面 → 回读校验" | 抽出 `fp_commit()`，搬动面与回收面**共用**一个登记点；`fp_register()` 行为逐字不变（旧断言 85 条照旧） |
| 结果面 | `stfs_block_alloc.h` | —— | `stfs_free_footprint_result_t`：`footprint_seq/registered/unwired/failed/identity_reported` ＋ `cooling_checked/reusable/preempted` ＋ `released_clusters/delayed_clusters/state_written`（判词与动作分开报） |

### 7.6.2 判据（why）

- **登记先于状态改写**：脚印是"这块曾经归谁、现在被归还"的唯一凭据；先改状态（FREE）再登记，
  中间断电就留下"簇已可复用、链上却没有它"的静默损坏。
- **未接线就是红**：`fp_wiring == NULL` / `sink == NULL` / `gate == NULL` ⇒ `NOT_WIRED`
  且一个簇都不动（分别置 `footprint_unwired` / `cooling_unwired`）；`struct_size` 不符 /
  `reserved0 != 0` ⇒ `BADARG` 且 `out` 一字未写（**填错 ≠ 没接线**）。
- **抢占有据**（设计裁定 2026-11-11）：压力下允许越过冷却窗口（`preempt = 1`），但脚印
  **照记**且 `kind = PREEMPT`；冷透了才放的记 `RELEASE`——**不把没发生的事写成证据**。
- **没冷透不是失败**：只进 `DELAYED`（不可被新写入占用，`stfs_alloc_cluster_usable()` 的
  70-B 规则本批一字不动），冷透后再放；`released_clusters == 0` 如实为 0。
- **区间与状态整段预校验**：越界 ⇒ `RANGE`，区间里混入"空闲"簇 ⇒ `STATE`（回收一个不属
  任何主体的空闲簇 = 把别人的块放走，最坏的一种静默损坏）。
- **`states == NULL` 是通道面**：只登记脚印 + 给判词，`state_written == 0`、
  `released_clusters == 0`——**绝不**在没有状态表的时候谎称"已放"。
- **索引/身份口径沿用**：`clusters` 装不进 u32 ⇒ `BADARG`（不截断）；`file_id == 0` ⇒
  `footprint_identity_reported == 0`（"身份未知"登记成缺口，不编一个身份）。

### 7.6.3 验证证据（本批实测）

```
python 70-文件块与分配/build.py     # 六阶段全过；checks=328 fails=0
```

- `== 包 70 B10-R 追加测试：回收面的脚印与冷却（删除 / 回收 / 压力抢占）==`
  ⇒ `B10-R PASS (reclaim carries a footprint too: 214 checks, not-cooled stays unreusable,
  preemption still leaves a trace, the criterion FAILs when the footprint is removed)`；
- 既有 `B10 PASS (85 checks)` / `B10-S4 PASS (168 checks)` / `AC-70.1`~`AC-70.16` 逐条 PASS
  （旧断言一行未改；`stfs_defrag_result_t` 仍是 192 字节）。

**反向自检（判据有牙，实测）**：把 `stfs_free_footprinted()` 里的 `fp_commit()` 调用换成
`rc = STFS_BLK_OK;` 后复跑 ⇒ `RESULT FAIL` / `checks=328 fails=1`，12 条检查变红：
`B10-R (1) footprint registered, first seq is 1`、`…the memory face can walk back to {old block, owner}`、
`B10-R (5) positive control: criterion 1 PASSes where a footprint exists` 等。
恢复登记后复跑 ⇒ 全绿。这一条证明：判据 1 真的能区分"登记过"与"没登记"，
不是"看起来绿但其实没测"。

### 7.6.4 未做 / 边界

- **本包不落盘**：脚印的持久面仍是注入的 sink；库内实现见
  `05-API装配层/footprint_sink.c`（把一条脚印翻译成 50 的载荷链接链，标签词汇归 05）。
- **生产调用方仍未接**（如实登记，不是"已完成"）：
  `40-元数据引擎/dir.c` 清扫站点仍调 `stfs_meta_object_free()`（直落 `host.free_clusters`）；
  `tools/stfs_use.c` 的 `use_release_cooled()` 仍自己调闸门 + 直接归还；
  `90-程序文件夹优化/layout.c` 仍在旧面 `stfs_defrag_block()`。逐条见
  `handoff-2026-11-11/B10-R-接入报告.md`。
- **不引入任何版本判别分支**：`stfs_delayed_release()` / `stfs_defrag_block()` /
  `stfs_defrag_block_wired()` / `stfs_defrag_block_footprinted()` / `stfs_defrag_block_cooled()`
  的 ABI 与行为**一字不动**。
## 7.7 裁定 2026-11-12 §1：**整块蒸发**的留痕通道（**只追加**）

### 7.7.1 改了什么（旧 → 新）

| 项 | 改前 | 改后 |
| :--- | :--- | :--- |
| 整树蒸发 | 只能循环调 `stfs_free_footprinted()`（N 条互不相干的脚印、**非原子**） | `stfs_evaporate_footprinted()`：整批预校验 → 整批登记 → 整批写状态 |
| 脚印的身份 | 单条（`seq` 一个数） | **一次蒸发 = 一个连续 `seq` 区间**（`footprint_first_seq`/`last_seq` + `footprint_range_complete`） |
| 失败语义 | 前几段已改状态表 ⇒ "半蒸发" | 任一步失败 ⇒ **一个簇都不动**、脚印环**回滚**、结果里 `extents_registered == 0` |
| 错误码 | — | `STFS_BLK_ERR_FP_FULL = 18`（尾追加；`NO_FOOTPRINT = 17` 未改号） |
| 旧面 | `stfs_free_footprinted()` / `stfs_defrag_block_footprinted()` / `fp_commit()` | **一字不动** |

### 7.7.2 判据（why）

1. **正向面必须有**（裁定原话）：正常蒸发 ⇒ 区间完整 + 逐段可读回 + 落地面收到的与内存环逐字段相同；
2. `alloc_walk 看不到这批簇` **不能单独当判据** —— 蒸发生效时它在好坏两种实现上都是真的。
   真正的判据是 `evap_range_readback()`：**区间能不能说出这批簇去了哪**；
3. 负对照 A（无痕蒸发）⇒ 读不回来 ⇒ 必红；B/C/D/E/F/G 见 README §10。

### 7.7.3 验证证据（本批实测）

```
checks=531 fails=0        # 原 485 + 蒸发 46
EVAP PASS (evaporate: complete seq range, per-extent readback, batch rollback; footprint-less evaporation goes RED)
```

**变异（5 个，各自编译通过）**：E1 不登记只编 `seq` ⇒ 红 7 项；E2 不回滚 ⇒ **恰 1 项**；
E3 删环容量预检 ⇒ **恰 2 项**；E4 删重叠检查 ⇒ **恰 2 项**；E5 `new_lba` 用 0 ⇒ 5 项。

### 7.7.4 未做 / 边界

- **本包不落盘**：持久面仍是注入的 sink；"区间"要求宿主**整段**采信或整段丢弃。
- **生产调用方仍未接**：`40/dir.c` 的整树回收、`tools/stfs_use.c` 的删除路径都还走旧面。
- **"空闲向下渗透"的日志留痕归 40 + 50**（裁定 §1 的另半句）。
