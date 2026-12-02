# 冻结记录 · 40 元数据引擎

> 本文件是**动作 40 的冻结公告**：记录冻结基准、验证证据、已知边界与冻结后变更策略。
> 规范层看 meta 仓的 [`开发包.md`](https://github.com/arrow1031/stoa/blob/main/StFS开发包/40-元数据引擎/开发包.md)；
> 代码层说明看同目录 [`README.md`](README.md)。

---

## 0. 冻结次序（先看这段）

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **首次冻结（一期 · 环节1 只读最小可跑之前）** |
| 基线提交（新增本记录的那次） | `e558096` |
| 其上的跟进提交 | `2156cfb`（清两处悬空声明，含**代码**）、`f982891`（补 CI 证据，仅文档） |
| 当前指针 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`。本记录提交后指针即指向本记录所在提交（或其后续跟进，列于上一行） |
| 规范锚点 | tag `v1.0.1`（= `stoa-api-design@b6df004`，ABI 1.1） |
| CI 证据 | run **#16**（head `2156cfb`，本包首次上 CI）、run **#17**（head `f982891`），均 success |

> ⚠️ **本文件只描述"首次冻结"**。最小可用状态做完、经过**合练**之后，预期还会有一次
> **大规模对齐重构**（见 §6 的"预期待对齐项"），那将产生**第二次冻结**：
> 届时请新增记录或在 §5.6 追加一段，**不要覆盖或改写本节的首次冻结事实**。
> 两次冻结的对比基准因此始终可用：首次 = `e558096`/`f982891`。

### 0.1 第二次冻结（一期 · 环节1 合练收尾）

> **本节是追加**：上面首次冻结的事实（基线 `e558096`、跟进 `2156cfb`/`f982891`、
> 首次 CI `#16`/`#17`）**一字未改**，仍是对比基准。

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **第二次冻结（一期 · 环节1 合练收尾之后）** |
| 触发 | **行为面已变**（不再是纯文档）：① 降级口径 O-1——`ledger_view.primary_corrupt` 与 `status.primary_corrupt` 口径一致（降级分支同时置位视图字段）；② 修 §3 越界——不再调用包 30 **第 15 节**的包内函数，改由公开标志推导；③ 新增**加性**入口 `stfs_meta_object_load_reported()`（`stfs_meta_object_load()` 变薄包装，签名不变） |
| 相关提交 | `8b0fe5c`（参与环节1 首次合练 + 修 O-1）、`687090f`（修 §3 越界 + U2 的 40 侧）、`d03a07b`（§14.5 登记为 §6 第 6 行，纯文档） |
| 基线提交 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`（本记录不写死哈希） |
| 规范锚点 | tag `v1.0.1`（= `stoa-api-design@b6df004`，ABI 1.1）——**未变** |
| 验收面 | `build.py` **396 项 / 0 失败**；`verify_freeze.py` 全通过；`check_deps.py --link-smoke` A~F PASS；合练 **146 项 / 0 失败**（J1~J6-a；首次冻结时合练基座尚不存在）；`mutate.py` **14/14** |
| CI 证据 | run **#29**（`687090f`）：20=225、30=781、**40=396**，全 0 失败；该 run 唯一失败点是**共享夹具**缺 POSIX 特性宏（非 40 问题）。run **#32**（`83bb66b`）success（夹具修复 + 合练并入 CI）。**本轮的结论**见 §5.6 追加行 |

**边界（未因本次冻结改变）**：目录枚举不可用（`STFS_META_OBJ_FOLDER_LOG` 的载荷语义属 `70`/`90`）；
容量档位改动＝布局变更，须走对齐批次（同步 `verify_freeze.py` 常量表与 `AC-40.8`）；
`§14.5(a)(b)`（副总账推导单点化 / 副本地址上报 MINOR 1.1）属**环节2 对齐批次**、与包 20 同批——
已登记为 §6 第 6 行。

### 0.2 §14.5 对齐批次已开批并落地（只追加）

> 首次冻结与 §0.1 第二次冻结的事实**均未改动**。本节记录**对齐批次本身**的落地。

| 项 | 值 |
| :--- | :--- |
| 规范锚点 | 升级为 tag **`v1.1.0`（ABI 1.2）**：API 仓在 `stfs_safe_ledger_result_t` **尾部追加**副本地址（MINOR）。**首次冻结的对比基准 v1.0.1 不因此作废** |
| **(a) 单点化** | `led_secondary_lba()` 由"重写公式"改为**适配层**（只做"探询容量 + 无立足区返回 0"，公式与判据全部来自包 20 的 `stfs_disk_layout.h`）；`:825` / `:1050` 的副引导表地址改调 `stfs_layout_boot_table_backup_lba()`。**本包不再有任何容量推导公式** |
| **(b) 消费上报值** | `:664`（双副本比对）改为**优先使用包 20 上报的 `l4.secondary_lba`**（盘上自描述、权威），仅在缺失时回落到本包适配层。读/写/格式化路径仍需现场推导（那时**没有** parse 结果），此即 §14.5 核实结论第 2 条的落地 |
| F 段登记 | `verify/rule_registry.py` 的 `registered` 行**已删除**（债务清零）；F 段同时新增"**所有者必须真的提供唯一实现点**"检查（零重写 ≠ 已单点化） |
| 门禁 | `build.py` **396 项 / 0 失败**、`verify_freeze.py` 全通过、`check_deps --link-smoke` **自检 23/23 + A~F PASS**、合练 **165 项 / 0 失败**（新增 J7：夹具事实 == 20 上报 == 容量推导）、`mutate.py` 14/14 |
| 属权 | 全部改动由**统一代改**（协同文件 §7 #25~#28）⇒ **已追认（2026-09-26，追认行见协同文件 §7 #30 与本文件 §5.6）**。`§6` 第 6 行所述"40 五处改调用、函数整段删除"的最终形态为：**五处改调用已做，函数保留为无线公式的适配层**（读/写/格式化路径无 parse 结果，仍需现场推导） |

---

## 1. 冻结基准

| 项 | 值 |
| :--- | :--- |
| 冻结范围 | `40-元数据引擎/` 下的**全部交付面**：`ledger.c` / `txn.c` / `cow.c` / `snapshot.c` / `subvol.c` / `subject.c` / `meta.h` / `meta_internal.h` / `stfs_meta_layout.h` / `test/` / `build.py` / `verify_freeze.py` |
| 冻结基准 | **首次冻结**：`e558096`（新增本记录的那次提交；`2156cfb` / `f982891` 为其上的两次跟进，指针见 §0） |
| 规范锚点 | tag **`v1.0.1`**（= `stoa-api-design@b6df004`，ABI 1.1） |
| 磁盘格式 | 家族 v1；本包追加 v2 记录 **`STFS_META_FORMAT_VERSION = 1`**（总账扩展 + 元数据对象 + 三张表，见实现仓 README §四） |
| 依赖面（只读消费） | 包 30 `storage.h` / `stfs_storage_layout.h`；包 20 `safepath.h` / `stfs_disk_layout.h` |
| 验收标准 | meta 仓 `开发包.md` 的 `AC-40.1` ~ `AC-40.12` **全部 `[x]`** |

**这不是"不再改动"的承诺**，而是"改动必须留下同等证据"的承诺：冻结后任何改动都要
重跑本节第 2 条的全套验证，并在本文件追加变更记录。

---

## 2. 验证证据（复现方式见 README §一）

| 验证 | 命令 | 结果 |
| :--- | :--- | :--- |
| 六阶段构建（主机编译 / 测试链接 / 跑测试 / UEFI freestanding + 交叉链接 / 无动态分配与无断言 / 头文件 C11+C++17 双编译） | `python 40-元数据引擎/build.py --clean` | 六阶段全绿；测试 **388 项检查 / 0 失败**（§5.1） |
| 全仓聚合验收（包 20 + 30 + 40 一起验） | `python verify/run_all.py` | 三包全 pass（§5.2） |
| 冻结前机械核验（格式常量 vs README、结构尺寸断言、尺寸锚点、AC 矩阵与证据函数存在性、陈旧引用、子模块指针） | `python 40-元数据引擎/verify_freeze.py` | 全部通过（§5.3） |
| **变异测试**（自查，非交付面） | `python 40-元数据引擎/mutate.py` | 注入 **14 处**定向缺陷，**14/14** 被对应 AC 抓到，**0 漏**（§5.4） |
| **CI**（GitHub Actions：deploy key 取 ABI 头 → 全部实现包构建与验收） | `python gh\ghctl.py runs arrow1031/stoa-impl` | run **#16**（head `2156cfb`）**success**（§5.5） |
| 只读路径证据（环节1 目标） | `build.py` 的 `AC-40.1` / `AC-40.10` 用例 | 只读挂载**零设备写**；主总账损坏 → `LEDGER_PRIMARY_CORRUPT` 并可降级/修复 |

### 2.1 全仓聚合验收

见 §5.2。

### 2.2 冻结前机械核验

见 §5.3。

### 2.3 变异测试明细（14/14）

| 注入的缺陷 | 由谁抓到 |
| :--- | :--- |
| 卷信息不取自总账（硬编码 `mounted_at_seq`） | `AC-40.1` |
| 提交只写一半对象（原子性破坏） | `AC-40.2` |
| `affected` 永不与实际变更匹配 | `AC-40.3` |
| 每次提交都递增 `VOLUME` 世代 | `AC-40.4` |
| 冻结主体被静默接受 | `AC-40.6` |
| 移交完成不递增目标世代、不认领对象 | `AC-40.7` |
| `COW` 克隆也复制数据 | `AC-40.8` |
| 可引导卷不强制内核文件豁免 | `AC-40.9` |
| 主总账降级被藏起来（返回 `STFS_OK`） | `AC-40.10` |
| 不确定的提交被当成可重试 | `AC-40.11` |
| 日志量上限判定用 `>=`（边界错） | `AC-40.12` |
| 忽略 `needs_rescan` 契约 | 附加·位图契约 |
| 保留名大小写拦截失效 | 附加·名称纪律 |
| 不校验元数据对象头 CRC32C | 附加·对象头分层校验 |

> **现值（B9 复核）**：上表与 §2.2 那一行是**冻结时点**的 **14 处**；`mutate.py` 现值 **15 处**——
> 批 R1-v1 退役（§7.1）追加了「v1 内嵌链闸门失效」，期望由用例内负对照 `neg⑥v1` 抓红。
> B9 复核实测 **15/15、漏 0**，`README.md` 的计数已随之更正。历史行不改写。
>
> 自查另有**真实缺陷**收获：AC-40.7 的"分次做完 vs 一次做完"等价性断言抓到
> 转换游标的 off-by-one（实现仓 README R-10）——分工序与一次性用例各自单跑都是绿的，
> 只有对照着比才暴露。这条用例因此是**必留**的回归防线。

---

## 3. 已知边界（冻结时如实记录）

1. **单线程无锁**（`10-公共约定` §10 的安全默认）：同一卷同时只允许一个进行中的事务
   （`txn_begin` 二次调用返回 `TXN_CONFLICT`）。并发模型是全局未定项，本包不发明。
2. **崩溃一致性只有下限**：只保证"仅缓存已提交事务的元数据"与"提交点 = 主总账 v1 写入"。
   分级保证强度是全局未定项。
3. **UNCERTAIN 状态需要恢复流程**：`INTEGRITY_UNCERTAIN` 后事务不可重试、不可回滚，
   必须靠 CRC32C 事后核验 + 降级链（`ledger_verify` / `ledger_repair`）处置；
   本包只提供事实链，恢复策略归包 50。
4. **不做引用计数**：有活跃快照时旧版本簇只计入 `orphan_clusters`（可观测），
   回收归包 70。
5. **目录枚举尚不可用**：本包提供元数据表与文件夹日志**对象**，但文件夹日志的载荷
   语义（目录项布局）属 `70`/`90`。故"挂载并读出目录"这一步要等环节2。
6. **容量与容量档位**：单对象簇数上限 2、主体表容量 32 条、快照/子卷表各 16 条、
   表名 32 字节——都是 v1 的**显式上限**（超出即明确失败，不静默截断）。
7. **格式 v2 议题（记录在案，未实施）**：按卷配置数据区起点；簇号超出 `uint32` 的卷；
   跨文件区与日志量上限的联动。

---

## 4. 冻结后变更策略

| 情形 | 要求 |
| :--- | :--- |
| 改本包任何交付面文件（含磁盘格式常量与表布局） | 重跑 `build.py --clean` + `verify/run_all.py` + `verify_freeze.py` + `mutate.py`，并在本文件追加"变更记录"（改了什么、为什么、证据） |
| 改磁盘布局（扩展字段、对象头宽度、表容量/条目宽度） | 同上，且必须同步更新实现仓 `README.md` §四与包内静态断言（不一致即格式漂移，`verify_freeze.py` 会拦下） |
| **改包 30 的任何冻结文件**（`storage*.c` / `stfs_storage_layout.h`） | 按包 30 `FREEZE.md` §5 执行；**只读消费不受限**，但本包不得顺手改 30——需要新入口时走"先补规范、再动代码"的解冻流程 |
| 改包 20 的冻结文件（`safepath*` / `stfs_disk_layout.h`） | 同上（且它是 L4 的稳定面，改动影响面更大） |
| 改 `stfs.h`（ABI） | **不可以**：它已冻结（`v1.0.1`）。发现规范与实现矛盾时走 meta 仓的勘误/裁定流程，不各自解释 |
| 新增验收标准 | 沿用 `AC-40.<序>` 前缀，在 meta 仓 `开发包.md` 追加条目并标记 `[x]`（附测试函数名），不删除原条目 |

---

## 5. 验证记录

> 以下为冻结提交前的实跑留痕（Windows 宿主，zig 0.16.0，Python 3.12）。

### 5.1 `python 40-元数据引擎/build.py --clean`（六阶段）

```
=== [1/6] 主机目标编译（C11 -Wall -Wextra -Werror） ===
  OK    ledger.c / txn.c / cow.c / snapshot.c / subvol.c / subject.c
=== [2/6] 测试可执行文件 ===
  OK    stfs_ac40_test.exe
=== [3/6] 运行验收测试 ===
  OK    全部测试通过            （=== 结果：388 项检查，0 项失败 ===）
=== [4/6] UEFI freestanding + 对侧平台编译核验 ===
  OK    6 份实现源（x86_64-uefi）
  OK    x86_64-linux-gnu 交叉链接测试二进制（POSIX 分支核验，不运行）
=== [5/6] 无动态分配 + 无断言 ===
  OK    6 个实现目标文件均未出现分配器符号
  OK    实现源码扫描为空（大小写敏感 assert）
=== [6/6] 头文件 C11 与 C++17 双编译 ===
  OK    C11 编译头文件 / C++17 编译头文件
================ 构建与验收结果 ================
  全部通过
```

### 5.2 `python verify/run_all.py`（包 20 + 30 + 40）

```
================ 汇总 ================
  20-兼容层与安全路径              pass
  30-存储抽象层                 pass
  40-元数据引擎                 pass

全部包通过
```

三个包各自的 `[3/6] 运行验收测试` 均为"全部测试通过"（本包 387 项检查 / 0 失败）。

### 5.3 `python 40-元数据引擎/verify_freeze.py`（冻结前机械核验）

```
=== 1. 磁盘格式常量 vs README ===      OK  18 个格式常量与 README 一致
=== 2. 结构尺寸断言 ===               OK  224 / 72 / 48 / 120 / 88 / 80 六项，README 亦有
=== 3. 尺寸锚定规范常量 ===            OK  stfs_meta_ledger_ext_t 尺寸引用 STFS_META_LEDGER_EXT_BYTES
=== 4. 验收矩阵（需要 meta 仓） ===     OK  AC-40.1 ~ AC-40.12 全部标记 [x]
=== 5. 陈旧引用 ===                   OK  无陈旧引用
=== 6. 指针一致性（需要工作区布局） ===  OK  fs-api-design gitlink == 子模块 HEAD（b6df004）
                                     OK  父仓 stoa-impl gitlink == 本仓 HEAD
================ 冻结前核验结果 ================
  全部通过
```

### 5.4 `python 40-元数据引擎/mutate.py`（变异测试）

```
变异测试：14/14 被对应 AC 抓到，漏 0
```

### 5.5 CI（GitHub Actions）

```
#16    verify   completed  success   head=2156cfb   ← 本包唯一一次代码变更的 CI 结论
最近一次运行 #16 的步骤：
  [success] Set up job / actions/checkout / 安装 zig / 安装 Python
  [success] 取 ABI 头（只读 deploy key，SSH）
  [success] 全部实现包构建与验收            ← 包 20 + 30 + 40 一起跑
  [success] Complete job
```

推送顺序（**先 impl、后 meta**）：meta 的 gitlink 在推送前已指向 impl 的新提交，
先推 meta 会让父仓引用远端尚不存在的子模块提交。

### 5.6 变更记录

| 日期 | 变更 | 证据 |
| :--- | :--- | :--- |
| 2026-09-26 | 初版冻结：总账扩展（双槽）+ 元数据对象 + 三张表 + 事务/CoW/快照/子卷/主体转换 | §1、§2、§5.1~§5.4 |
| 2026-09-26 | 收尾：清掉两处悬空声明（`stfs_meta_object_write` / `stfs_meta_subject_register`） | 复跑 `build.py` 六阶段全绿、387 项检查 / 0 失败 |
| 2026-09-26 | 补 CI 证据 | run **#16**（head `2156cfb`）success，见 §5.5 |
| 2026-09-26 | 标注**首次冻结**次序与基线 SHA（§0）+ 登记"预期待对齐项"（§6） | 文档变更；`verify_freeze.py` 复跑全部通过；CI 见 §5.5 同规格 |
| 2026-09-26 | §6 增第 **6** 行：把 `10-公共约定` §14.5（副总账推导规则重复）登记为接口缝；(a)/(b) 两段的执行时机与变更面按规范原文写明 | 纯文档（**不含代码变更**）；`verify_freeze.py` 复跑全部通过 |
| 2026-09-26 | **参与环节1 首次合练（20+30+40）**——按权属**只做 40 这一侧**：① 修合练观察项 **O-1**（降级时 `ledger_view.primary_corrupt` 与 `status.primary_corrupt` 口径不一致 → 降级分支同时置位视图字段），并在 `AC-40.10` 证据里加 1 条断言钉住；② 合练的参与方式与"40 侧夹具约定"写入 `README.md` §七末；③ 20/40 测试头 guard 撞名仅作**观察记录**（不必要改，本包未改代码，建议共享设施扩展 E 段） | 六阶段全绿、**388 项检查 / 0 失败**（原 387 + 1）；`verify_freeze.py` 全部通过；`check_deps.py --link-smoke` A~F PASS；**共享设施合练 126 项 / 0 失败**（`verify/joint/run_joint.py`，O-1 观察项已消失）；`mutate.py` 14/14 |
| 2026-09-26 | `mutate.py` 加固：拒绝在**脏交付面**上运行、写入改原子替换 + 重试、恢复失败时**报警并给出 git 恢复命令** | 起因：上一轮 Windows 偶发 `OSError(EINVAL)` 打断恢复，把 M5 注入的两个缺陷留在了工作区（`git status` 抓到并已 `git checkout` 复原） |
| 2026-09-26 | **按协同文件 `COORDINATION.md` 收口**：① 修 §3 越界——去掉对包 30 **第 15 节**（包内共享）`stfs_st_write_allowed()` 的调用，改为从公开打开标志推导只读/写保护（R-12）；② 实现 **U2 的 40 侧那半**——新增**加性**入口 `stfs_meta_object_load_reported()`，把包 30 报的 `bad_cluster` / `bad_lba` 经 40 读栈上浮（R-13），原 `stfs_meta_object_load()` 变薄包装、签名不变；③ 变更请求记入 `COORDINATION.md` §7 | 六阶段全绿、**396 项检查 / 0 失败**（388 + U2 断言 8）；`verify_freeze.py` 全部通过；`check_deps.py --link-smoke` A~F PASS；合练 **126 项 / 0 失败**；`mutate.py` 14/14 |
| 2026-09-26 | **第二次冻结注记（§0.1）+ 本轮共享设施三件**（底层/协调执行）：① **合练 J6-a 落地**——用 §5.6 上一行的 `stfs_meta_object_load_reported()` 断言"数据簇 CRC 失败经 40 读栈上浮 `bad_cluster`/`bad_lba`"，含**正对照**与分层校验，合练 126 → **146**；② 夹具几何收敛（30 侧残留的 `TD_VOLUME_SECTORS` 字面量改为夹具别名）并补齐 `verify/fixtures/README.md`；③ **测试头 include guard 改名**：20/40 由 `STFS_TEST_DEVICE_H` 改为 `STFS_TEST<包号>_DEVICE_H`（30 本就是），`check_deps.py` E 段扩到 `test/`——跨包同名 guard → **FAIL**。本包只动 `test/test_device.h`（guard 与注释），`ledger.c`/`cow.c` **零改动** | 本包 `build.py` **396 项 / 0 失败**、`verify_freeze.py` 全通过、`check_deps.py --link-smoke` **自检 21/21 + A~F PASS**、合练 **146 项 / 0 失败**、`run_all.py` 退出码 0；CI 见下一条 |
| 2026-09-26 | **补 CI 证据**（上一条全批：J6-a + 夹具几何收敛 + 守卫改名 + §0.1 注记） | **CI run #34（head `e1abad6`）success**，日志实录：自检 **21/21**、E 段 PASS、本包 **396 项 / 0 失败**、**J6-a 在 CI 上 RUN + OK**、合练 **146 项 / 0 失败**、对侧平台 `x86_64-windows-gnu` 交叉编译通过、全部包通过；`mutate.py` 在干净树上 **14/14 全中、漏 0** |
| 2026-09-26 | **§14.5 对齐批次落地（统一代改，见 §0.2）→ 40 流追认**：`led_secondary_lba()` 降为**适配层**（本包零容量公式）、`:825`/`:1050` 改调 `stfs_layout_boot_table_backup_lba()`、`:664` 优先消费 `l4.secondary_lba`（API 仓 `v1.1.0` / ABI 1.2 尾部追加三字段）；本包**零代码回改**，仅在协同文件 §7 追加追认行（#30） | 按任务单**串行**复核：`build.py` **396 项 / 0 失败**（与基线同值 ⇒ **行为零变化**）、`verify_freeze.py` 全部通过、`check_deps --link-smoke` **自检 23/23 + A~F PASS**（F 段对本包**零重写提示**，仅剩两处"测试侧独立复算（允许）"，按任务单**保留不删**）、合练 **165 项 / 0 失败**（J1~J7）、`mutate.py` 干净树 **14/14**；**无异议**——J7 的"上报值 == 容量推导值"从严是正确的：上报值由同一次推导写出，偏离只可能来自损坏/篡改或布局变更，而后者应由 `version` 表达，不该靠放宽判据容纳 |
| 2026-12-02 | **批 1-①：映射校验按本次读的块范围（加性开关 + 有意的检测范围收窄）** —— `file_map_validate()` 保留为整图入口，新增 `file_map_range_of()`（增益 k=1.0、最小比例 8 块）与 `file_map_validate_range()`；`stfs_meta_file_read` 热路径改调 range；`stfs_meta_context_t` 尾部加性追加 `map_validate_scope` / `map_scope_reserved[3]` / `map_validate_min_blocks`；`meta.h` 增 `STFS_META_MAP_SCOPE_RANGE/FULL` 与 `STFS_META_MAP_MIN_BLOCKS_DEFAULT` | **交付面加性变更 + 行为收窄（代价方向，设计裁定 A 接受）**：磁盘布局零改动、返回码语义零改动；**范围外的块不再被小读顺带校验**（口径见 `README.md` R-19 三条） | 本包 `build.py` 六阶段 **3,311 项 / 0 失败** + 容量批 **126 / 0**；读数 4 KiB 读 **548 → 29**（67,617,280 → 143,872 B）、1 字节 **546 → 27**、64 KiB **578 → 59**；range/full 输出 sha256 逐字节一致；`drvbuild.py --all` PASS（`stfs.sys` 638,336 B） |

> 说明：自上表**第五行（合练）起含代码变更**（`ledger.c` 的 O-1 修复；`cow.c` 的 U2 可报告入口；
> 测试头 include guard 改名；以及末行 §14.5 对齐批次对 `ledger.c` 的三处改动——由统一代改、40 已追认）。
> 此前各行均为纯文档。
> **§14.5(a) 已在该批次提前落地**（唯一实现点导出于包 20，40 侧同批改为适配层并改调），
> `verify/rule_registry.py` 的 `registered` 行已随之删除；因此原"§14.5(a) 属**环节2** 批次、
> 本包不单方面先删"的表述**已作废**——本行即更正，规则重写这一类在本包的债务**已清零**。

---

## 6. 预期待对齐项（合练 / 大规模对齐重构的输入）

最小可用状态做完、经过**合练**之后，预期会有一次大规模对齐重构。以下是本包实现时刻意
留下的**显式接口缝**（不是隐藏假设）：合练若在这些方向上给出新裁定，改动应落在这些缝里。

| # | 现状（首次冻结） | 预期动因 | 变更面（是否动冻结文件 / 哪些 AC 受影响） |
| :-: | :--- | :--- | :--- |
| 1 | `stfs_meta_txn_commit` / `txn_abort` 在包内接口上**显式带卷句柄**（ABI 的 `txn_commit` 只带 `txn_id`） | 顶层装配需要 id → 卷 的登记；而并发/会话模型是 `10-公共约定` §10 的未定项 | **只动装配层**（80/A0）；40 的接口与 AC 不动。若裁定改为全局登记，40 可提供一个只读的 `ctx_of` 入口 |
| 2 | 簇空间只有 `stfs_st_geometry_default()` **一份**推导；总账扩展里**不放**数据区几何 | 若要按卷配置数据区起点，需先在 API/账本层补字段（格式 v2 议题） | 动 `stfs_meta_layout.h`（扩展加段表）+ `ledger.c` 装载 + README §五；`AC-40.1`（字段与总账一致）、`AC-40.10`（扩展交叉校验）需扩证据 |
| 3 | `STFS_META_OBJ_FOLDER_LOG` 的**载荷语义未定义**（本包只搬对象、管表、换指针） | 70/90 定义目录项布局后，可能需要 40 提供"按主体批量读写 / 目录项索引"之类入口 | **加接口**（不改已有语义）；新 AC 走 `AC-40.<序>` 追加，不动旧条目 |
| 4 | 容量档位：主体表 32 条 / 快照表 16 / 子卷表 16 / 单对象 2 簇 | 合练规模超出档位 | 改布局（`stfs_meta_layout.h` 常量 + 表大小断言 + README §4.3）；`verify_freeze.py` 的格式常量表需同步，`AC-40.8`（空间核算）需重算 |
| 5 | 命名与保留名策略在 `stfs_meta_check_name`（Windows 设备名 + `$MFT`，含大小写与带扩展名形式） | 与 A0/90 的文件名策略对齐（含 WTF-8 细则） | 多半只动 `ledger.c` 里那张表；附加用例（名称纪律）随之扩 |
| 6 | ~~`led_secondary_lba()` 在包内**重写**了副总账推导（注释自陈"与包 20 一字不差"）；盘上 `secondary_lba` 自描述字段（`stfs_disk_layout.h:123`）被 20 的解析丢弃~~ | 消除规则重复（`10-公共约定` §14.4 / **§14.5**）；上层需要"另一份副本的地址" | ✅ **已闭环（2026-09-26，见 §0.2）**：**(a)** 规则单点化到 `20/stfs_disk_layout.h`，本包 `led_secondary_lba()` 降为**无线公式的适配层**、`:825`/`:1050` 改调 R2；**(b)** API **`v1.1.0`（ABI 1.2）**尾部追加三个副本地址，`:664` 优先消费上报值。`AC-40.1`/`AC-40.10` 无改动。追认见 §5.6 末行与协同文件 §7 #30 |

> **本表状态（协调结算，2026-09-26）**：6 行中**第 6 行已闭环**，**其余 5 行仍为开放预期**
> （① txn 卷句柄装配＝等全局裁定；② 几何单点/按卷配置＝格式 v2 议题；③ `FOLDER_LOG` 载荷语义＝等 `70`/`90`；
> ④ 容量档位＝布局变更批次；⑤ 命名策略＝与 `A0`/`90` 对齐）。
> 上次结算曾报"现存 4 条"，**漏算了第 2 行**（几何单点）——第 2 行并未因 §14.4 的机器强制而消失：
> F 段保证"没有第二处推导"，但"**按卷配置数据区起点**"仍需格式 v2 补字段，故仍在册。

**流程要求**：把对齐重构当一次**显式解冻批次**做——
① 先出"改动清单 + 影响面（哪些冻结文件、哪些 AC 会红）"；
② 再改代码；
③ 最后重跑 `build.py` + `verify/run_all.py` + `verify_freeze.py` + `mutate.py`，
并在本文件 §5.6 追加变更记录。
改到包 20/30 的冻结文件时按其各自 `FREEZE.md` 的变更策略走；**只读消费不受限**。

---

## 7. 批 R1-v1退役：**内嵌 `next_blk` 的数据链退役**（只追加）

> **§0~§6 一字未改**，仍是对比基准。
> 性质：**退役一条旧表示**（§H「不保留 V1/V2/V3」+ §H.6「取其实，不存其形」），
> 不是"加一层兼容"，也不是"为旧卷加只读面"。
> **⚠️ 旧卷不再保证可读**：`map_version == 0` 且 `first_blk != 0`（= 旧 v1 链卷）现在被
> **明确拒绝**（`STFS_ERR_NOT_SUPPORTED`）。这是**刻意的**、**响亮的**退役，不是静默丢弃。

### 7.1 改了什么

| 面 | 位置 | 改动 |
| :--- | :--- | :--- |
| 头闸门 | `file.c` `stfs_meta_filehead_validate()` | **新增**：`map_version == 0` 且 `first_blk != 0` ⇒ **`CORRUPT`**（旧 v1 链字节响亮拒绝；B7 收口把返回码由 `NOT_SUPPORTED` 更正为腐败，单一格式不按布局字段分叉）。`map_version == 0` 现在**只允许**"载荷内单块"（`first_blk == 0`，没有链） |
| 删链判据 | `file.c` `file_chain_validate()` | **删除**（v1 内嵌链的 7 条判据）。其**思想**（指针域内 / 已分配 / `used ≤ cap` / 非末块满 / `Σused ≥ size`）一条不丢地由 `file_map_validate()` 承接，并**多**了块头自校验 CRC32C 那条（判据只增不减 ✓） |
| 删链释放 | `file.c` `file_chain_release()` | **删除**；旧版本释放只剩一条路：`file_map_release()`（按旧**映射**释放数据块 + 映射块） |
| 删链读游标 | `file.c` `file_reader_advance()` / `file_reader_init()` | **删除** `mode == 1`（内嵌链）分支；游标只剩 `mode 0`（载荷内单块）与 `mode 2`（位置映射） |
| 删链度量 | `file.c` `stfs_meta_file_ioctl(FILE_EXTENTS)` | **删除**"按 `next_blk` 走一遍链算 runs"的分支（§H.2 反屎山：不留第二份实现）；独立簇文件的 runs/count 只由**映射**回答 |
| 删链定位 | `file.c` `STFS_SEEK_DATA_CLUSTER` | **删除**"按 `next_blk` 走链找簇→文件偏移"的分支 |
| 删链读回 | `tools/stfs_use.c` `disk_read_payload_data()` | **删除**工具侧"自己顺链走一遍"的第二份实现；独立簇文件缺映射 ⇒ 如实报"不支持"（不猜） |
| 顺带修 | `tools/stfs_use.c` `cmd_get` | 头校验失败时先 `memset(&fh,0,…)`：`stfs_meta_filehead_validate()` 失败**不写** `*out`，原先会把**栈上野值**当"文件头字段"打印（"编数字"，违反透明即义务） |

**为什么这样最小**：v2（位置映射）**已经存在且已接线**（T6/T12）——"链/映射"的思想**早就被吸收**，
本批只把"**内嵌 `next_blk` 这一表示**"删掉（§H.6 判据：吸收 = 拿现成的用，不重写 ✓），
**没有**新增读旧卷的路径、**没有**兼容分支/垫片/双代号。

### 7.2 判据（why）

- **P1 位置为权威**：内嵌 `next` 把"下一块在哪"钉死在**占据者内部** ⇒ 违反 P1；位置真相应在**映射**里。
- **它是真实的缺陷来源（改前实测，不是推测）**：v1 数据链**不在主体表里**，而 70 分配器的跨会话重建
  按"主体表里的对象 + 水印"推导已用簇 ⇒ **看不见这条链** ⇒ 把仍在用的数据块当**空闲**发出去。
  实测（工具侧，同一镜像）：`alloc_states_result: OK first=100 count=2 used=0 free=2`
  （这两个簇正被 `/x/f` 的数据链占用）⇒ 随后写入一个大文件把分配前沿推过 100 ⇒
  `/x/f` 读回 `get_result: MISMATCH`（**数据丢失**）。
- **§H 明令**：不保留 V1/V2/V3、不做旧卷读路径、多版本分支收敛为单一版本；"旧账不要求兼容"。

### 7.3 验证证据（本批实测）

| 面 | 结论 |
| :--- | :--- |
| 包内六阶段 | ✅ **全部通过**（`build.py`：**1220 项检查 / 0 失败**、`RESULT OK`；`AC-40.1`~`AC-40.12` 逐条 PASS） |
| 容量批次自测 | ✅ `test_capacity.c`：123 项检查 / 0 失败 |
| `verify_freeze.py` | ✅ 全部通过（格式常量 / 结构尺寸 / 尺寸锚定 / AC 矩阵 `[x]` / 陈旧引用 0 / gitlink 一致） |
| 工具侧 | ✅ `python tools/use_e2e.py` ⇒ `通过 129 项，失败 0 项`（退出码 0） |
| 负对照（用例内） | ✅ `neg⑥v1`：手搓的**合法** v1 链（顺链可走到末块 ✓）⇒ 读回 **`CORRUPT`**（B7 收口更正；响亮拒绝，不是 CRC 假红）；半 v2（声明映射却无映射块）⇒ 仍 `CORRUPT`；未知布局版本 ⇒ **`CORRUPT`** |

### 7.4 原文行（改前 → 改后，同一镜像、同一命令）

改前（`map_version=0` 的 v1 链卷**被当作可读**；其数据块被 70 分配器当空闲）：
```
disk_layout          : 独立簇块链 first_blk=100 block_count=2 块容量=4072
盘上逐字节比对       : MATCH（5000 B 全部相同）
alloc_states_result: OK first=100 count=2 used=0 free=2
get_result: MISMATCH
```
改后（同一镜像，`map_version=0` + `first_blk != 0` ⇒ 响亮拒绝）：
```
file_head            : rc=-4 (NOT_SUPPORTED) magic=0x00000000 ver=0 block_kind=0 first_blk/block_count=0/0 flags=0x0
file_read(公开面)    : rc=-4 (NOT_SUPPORTED)  bytes_read=0 / size=5000  <-- **API 语义读回**：不完整/失败
get_result: MISMATCH
```

### 7.5 如实登记的代价 / 未做

1. **旧卷不再保证可读**：v1 链字节被 **`CORRUPT`** 拒绝（B7 收口更正；单一格式不按布局字段分叉），**不做转换、不做迁移**（§H 明文）。
2. **载荷内单块（`first_blk == 0`）仍用原 16 B 块头布局**（`used` 在偏移 4）。它**不涉及链**，
   故不属于"v1 数据链"；本批**没有**动它 ⇒ 块头布局仍是两种（按**数据落位**分：载荷内单块 / 独立簇块），
   而**版本（`map_version`）**这一维度上，链只剩**一种**表示（位置映射）。**这一条单列，不私了。**
3. **70 分配器的保守重建未换精确重建**：见 `70-文件块与分配/FREEZE.md` §7.4.5。

---

## 8. 批 B7 形变清单：**簇号 u32 → u64**（只追加）

> **§0~§7 一字未改**，仍是对比基准。
> 性质：**加宽一条既有表示**（簇号宽度），不是"加一层兼容"，也不是"为旧卷保留只读面"。
> 配套裁定：设计要求「**旧卷不保留判别**」（2026-10-05）⇒ **单一格式、无兼容层**，
> 不为旧宽度留任何判别路径（台账 `stfs-放宽许可与进度台账.md` §C.8）。
> **⚠️ B7 之前落盘的卷不再保证可读**：宽度不符是**可判定结论**，如实响亮拒绝（见 §8.2、§8.4）。

### 8.1 本包对外可见形变（旧 → 新）

| 面 | 唯一实现点 | 旧 → 新 | 依据 |
| :--- | :--- | :--- | :--- |
| 簇号类型 | `stfs_cluster_t`（包 20 `stfs_disk_layout.h:244`，断言已写明 B7） | u32 → **u64** | commit `a871c35`；台账 §C.8 ① |
| 总账 v1 前缀尺寸 | 包 20 `stfs_disk_ledger_t`（`20-兼容层与安全路径/stfs_disk_layout.h:244`~`:245`，断言消息含「B7：三个簇号 u32→u64」） | 88 → **104 B** | `a871c35`（结构由包 20 承担；本包 README/头注释随之同步） |
| 总账扩展尺寸 | `STFS_META_LEDGER_EXT_BYTES`（`stfs_meta_layout.h:80`） | 224 → **240 B** | `a871c35`；静态断言 `stfs_meta_layout.h:496`（`== 240`） |
| 扩展内字段偏移 | `stfs_meta_ledger_ext_t`（`:117`、`:120`~`:124`、`:146`） | `cluster_size` 24 → **192**；`label` 88 → **128**；`crc32c` 216 → **232**（CRC 覆盖面 `[0,216)` → `[0,232)`） | `a871c35`；断言 `:498`~`:504` |
| 主体表条目 | `STFS_META_SUBJECT_ENTRY_BYTES`（`:249`） | 120 → **128 B** | `a871c35`；断言 `:518`~`:519` |
| 快照表条目 | `STFS_META_SNAPSHOT_ENTRY_BYTES`（`:432`） | 88 → **96 B** | `a871c35`；断言 `:521`~`:522` |
| 子卷表条目 | `STFS_META_SUBVOL_ENTRY_BYTES`（`:436`） | 80 → **88 B** | `a871c35`；断言 `:524`~`:525` |
| 根索引分片指针条数 | `STFS_META_SUBJECT_INDEX_SLOTS`（`:292`~`:296`：除数 `4u` → `sizeof(stfs_cluster_t)`） | 4 KiB 簇 1008 → **504** 条；16 KiB 簇 4080 → **2040** 条 | `a871c35`；`subject.c:135`~`:137` 同改 |
| 分片索引槽（内存态） | `stfs_meta_subject_slot_t`（`:388`~`:391`） | 8 → **`sizeof(stfs_meta_subject_slot_t)`**（u64 首簇 + u32 CRC + 8 B 对齐填充）⇒ 调用方缓冲可装槽数减半 | `a871c35`（`subject.c:224`~`:225` 改用 `sizeof`） |
| 回收记录表示 | 主体表根容器头 `head.next_id`（首簇）+ `reserved0`（簇数）（`:372`；`subject.c:290`~`:293`；`cow.c:815`~`:829` 写、`:1000`~`:1004` 读、`:1071`~`:1072` 清） | 打包 `(首簇 << 32) + 簇数` → **两字段直接承载**；`cow_reclaim_pack()` / `cow_reclaim_unpack()` **整体删除** | `a871c35`（`cow.c` 47 行）；`cow.c:459`~`:465` |
| 满容量表簇数（文档派生值） | README §4 `STFS_META_SUBJECT_TABLE_FULL_CLUSTERS` | 121 → **129** | `f36b194` |

**断言增删**：40 侧**零判据删除、零判据放宽**——B7 在 40 只**加**：静态断言 **10 条**期望值随宽度更新（`stfs_meta_layout.h:496`、`:500`、`:502`、`:504`、`:518`~`:519`、`:521`~`:522`、`:524`~`:525`，含 3 条 `offsetof`；`:498` 的 `txn_id == 16` 未变）；运行期判据**收紧**一处：`reserved0` 承载簇数 ⇒ 无首簇时必须为 0、有首簇时必须 ≤ 对象簇数上限（`subject.c:290`~`:293`）。

**闸门删除：不在本包**（`git show --stat` 实证）。`155d4b9`（删旧宽度判别 + 其负对照测试，2 文件 **+6/−101**）只动 `20-兼容层与安全路径/safepath.c` 与 `20-兼容层与安全路径/test/test_main.c`；`2e122ae`（启用宽度闸门）只动 `20-兼容层与安全路径/safepath.c`。**40 侧保留**宽度自述门：`ledger.c:368`~`:370`（v1 前缀 `struct_size` 不符 ⇒ `NOT_SUPPORTED`，**先于** CRC；理由见该处注释与包 20 `safepath.c` 同处）。

> ⚠ **已被 §10 更正（2026-10-26）**：裁定「旧格式不存在」后，该门的返回码由 `NOT_SUPPORTED` 改为
> **`CORRUPT`**（不再按宽度分叉）；本行留作历史，现行口径见 §10「宽度字段的返回码」。

**格式版本 / ABI**：`STFS_META_FORMAT_VERSION` 仍为 **1**（`stfs_meta_layout.h:55`）——宽度**不靠**版本号表达，靠各结构的 `struct_size` 自述。本包**内部面**（`meta.h` / `stfs_meta_layout.h`）的结构尺寸随宽度变化（`stfs_meta_ledger_ext_t` 224→240；`stfs_meta_subject_chain_t::cluster`、`stfs_meta_snapshot_entry_t::root_cluster`、`stfs_meta_subvol_entry_t::root_cluster` 等 u32→u64）⇒ 消费方需**重编译**（全部经 `sizeof`，源级兼容）；公开 API 的版本号由 API 仓承担，不在本包。

### 8.2 未变 / 未动（如实）

- 元数据对象头 72 B、表容器头 48 B、主体表镜像预留 `STFS_META_SUBJECT_MIRROR_OFFSET` 120 B **未变**（`stfs_meta_layout.h:172`、`:246`、`:319`~`:320`）。
- ⚠ **B8 已改（见 §8.5）**：文件头在 B7 批**未变**（当时 32 B = 6 个 u32 + 8 B 保留，`meta.h:588` 旧注释）；`a871c35` 对 `file.c` **只改 1 行**（`file_alloc_blocks()` 局部变量 `uint32_t c` → `stfs_cluster_t c`）。
- 主体表空表簇数 `STFS_META_SUBJECT_TABLE_CLUSTERS` 仍为 **1**（`:329`）。

### 8.3 未随 B7 加宽（如实登记，**待设计裁定**，本批不自定）

> ⚠ **本节结论已被 B8 取代**：设计裁定「完整统一放宽，避免多格式混淆」「数字冲突该动就动」（2026-10-07）
> ⇒ 文件层地址域**已放宽为 u64**。下文保留 B7 当时的登记原貌（历史留痕），**现行口径以 §8.5 为准**。

> ⚠ **本节结论已被 B8 取代**：设计裁定「完整统一放宽，避免多格式混淆」「数字冲突该动就动」（2026-10-07）
> ⇒ 文件层地址域**已放宽为 u64**。下文保留 B7 当时的登记原貌（历史留痕），**现行口径以 §8.5 为准**。

- **文件层地址域仍是 u32**：`meta.h:530`（`uint32_t first_blk`；`file.c:148`/`:152`/`:181` 逐字段 u32 读写）、映射块簇号 `STFS_META_FILE_OFF_MAP_BLK`（`meta.h:618`；`file.c:2522` `uint32_t map_blk`）、独立映射块记录内的段 `first`（`meta.h:622`）、块填充入口 `file_block_fill(..., uint32_t cluster, ...)`（`file.c:584`、`:2057`）。
- 后果（如实）：这些字段按设计稿 §5.14 原文（`meta.h:588` 的 6 个 u32）保持 32 位 ⇒ **文件层仍受 16 TiB（4 KiB 簇）簇号上限**；而包 30 侧该上限已随 B7 拆除（台账 §C.8 ④）。
- 要加宽＝改 §5.14 定稿布局（属格式变更）；本批**未动**，登记待裁定。
- **【B8 处理结果，2026-10-07】** 地址域三处（`first_blk`、`map_blk`、独立映射块记录内的段 `first`）**已放宽为 u64**（`meta.h:541` `STFS_META_FILEHEAD_BYTES 40u`；7 条 `STFS_STATIC_ASSERT` 钉住偏移/尺寸）；计数域（`block_count`、段 `len`）**保持 u32** —— 设计裁定口径「**地址域 u64 / 计数域 u32**」，**计数域不放宽**。
  故**簇号上限不再存在**；新的诚实天花板由计数域表达：`block_count ≤ UINT32_MAX` ⇒ 4 KiB 簇（块上限 4072 B）≈ **16 TiB 数据量**，超出由 `file_chain_write()` 如实返回 `NO_SPACE`（`file.c:2310`~`:2311` 前置判断），**绝不截断**。详见 §8.5。
- **【B8 处理结果，2026-10-07】** 地址域三处（`first_blk`、`map_blk`、独立映射块记录内的段 `first`）**已放宽为 u64**（`meta.h:541` `STFS_META_FILEHEAD_BYTES 40u`；7 条 `STFS_STATIC_ASSERT` 钉住偏移/尺寸）；计数域（`block_count`、段 `len`）**保持 u32** —— 设计裁定口径「**地址域 u64 / 计数域 u32**」，**计数域不放宽**。
  故**簇号上限不再存在**；新的诚实天花板由计数域表达：`block_count ≤ UINT32_MAX` ⇒ 4 KiB 簇（块上限 4072 B）≈ **16 TiB 数据量**，超出由 `file_chain_write()` 如实返回 `NO_SPACE`（`file.c:2310`~`:2311` 前置判断），**绝不截断**。详见 §8.5。

### 8.4 如实登记的代价 / 未做

1. **旧卷不再保证可读**：宽度不符 ⇒ 如实拒绝，**不做转换、不做迁移**（§H 明文）。
2. **旧宽度症状不对称（实证登记，本批未改）**：v1 前缀宽度不符 ⇒ `NOT_SUPPORTED`（`ledger.c:368`~`:370`，B7 新增）；v2 扩展宽度不符 ⇒ 仍 `CORRUPT`（`ledger.c:400`~`:402`，B7 **未改**此处）。是否按 §H 口径（版本不兼容 ≠ 盘损坏）对齐：**待裁定**。
   **【2026-10-26 更正】** 已裁定：旧格式不存在 ⇒ v1 宽度不符也改判 **`CORRUPT`**；两处口径统一，见 §10。
3. **满 4096 条「单对象整表」形态**：条目 128 B 后需 **129 簇 > `STFS_META_OBJECT_MAX_CLUSTERS`(128)** ⇒ 该形态不可落地；其写路径本批已如实拒绝（`cow.c:858`~`:863`）⇒ 不受影响，现行走「根索引 + 分片」（`:252`~`:282`）。
4. **未做**：本包不自行跑闸门（`verify/gate_all.py` 由协调统一跑）。器具跟格式走的偏移/容量复算（`verify/image_e2e.py`、`50/mutate.py` 锚点、B0 探针容量 893→807（批 B9 ③ 父条目 13 B→15 B 后重算）等）见台账 §C.8，非本包代码变更。

### 8.5 批 B8：文件层地址域放宽为 u64（只追加）

> 裁定：设计要求「**完整统一放宽，避免多格式混淆**」「**数字冲突该动就动**」（2026-10-07）。
> 口径：**地址域（簇号）= u64；计数域（簇数、字节长度）= u32**，库内**单一**口径；**计数域未放宽**。
> **格式版本不变**：`STFS_META_FORMAT_VERSION` 仍为 **1**（`stfs_meta_layout.h:55`）—— 宽度**不靠**版本号
> 表达，靠各结构 `struct_size` 自述（与 §8.1 同一口径）；因此**没有**任何"旧卷/新卷"版本判别分支、
> 也没有多格式兼容层。包 30 同一裁定落地为 `STFS_STORAGE_FORMAT_VERSION 2u → 1u`（`30-存储抽象层/FREEZE.md` §8）。

| 面 | 旧 → 新 | 位置 |
| :--- | :--- | :--- |
| 文件头尺寸 | 32 B → **40 B** | `meta.h:541` `STFS_META_FILEHEAD_BYTES 40u`（+7 条 `STFS_STATIC_ASSERT`） |
| 文件头 `first_blk` | u32 → **u64**（偏移 16） | `meta.h:643` `STFS_META_FILE_OFF_FIRST_BLK` |
| 文件头 `block_count` | u32，**保持**（偏移 24） | `meta.h:644` `STFS_META_FILE_OFF_BLOCK_COUNT` |
| 文件头 `map_blk` | u32 → **u64**（偏移 32，原 `reserved0`） | `meta.h:652` `STFS_META_FILE_OFF_MAP_BLK` |
| 独立映射块记录 | 8 B → **12 B**（`{first u64, len u32}`） | `meta.h:658` `STFS_META_FILE_MAP_RUN_BYTES 12u` |
| 映射块整块 | `8 + 12n`；`STFS_META_MAP_MAX_RUNS` **128**（原 32；2026-10-10 演进，见下） ⇒ 上限 **1544 B**（原 392 B） | `meta.h:675`（原记 `:659`，行号亦为 2026-10-10 复核） |
| 载荷内联可写数据 | 2000 B → **1992 B**（= 2048 − 40 头 − 16 块头） | `meta.h:694`；判点 `file.c:2581` |
| 块头（16 B，含 `next`） | **未变**（`next` 历来恒写 0，故未加宽） | — |
| 单次写入的 4 GiB 墙 | **删除**（`file.c:2943` 起），换 u64 诚实上限 | `file.c:2943`~`:2955` |

**旧宽度镜像的症状（实证：无静默误读通路）**：

1. 旧**布局 B**（独立簇块链，位置映射 `map_version == 1`）：旧载荷**恰好 32 B**（旧头全宽）< 40 B ⇒
   读头时长度不足 ⇒ **`STFS_ERR_INVALID_ARG`**（如实拒绝，不误读）。
2. 旧**布局 A**（载荷内联，`first_blk == 0`）：旧 `block_count = 1` 落在新 `first_blk` 的**高 32 位**
   ⇒ 新解析出 `first_blk != 0` 而 `map_version == 0` ⇒ 命中既有判据「v1 内嵌链**已退役**」
   ⇒ **`STFS_ERR_CORRUPT`**（`file.c` v1 退役分支；B7 收口更正，不再报 `NOT_SUPPORTED`）。
3. 两个方向都走**如实拒绝**：不转换、不迁移、不做"旧卷只读面"（与 §H 口径一致）。

**旧的 4 GiB 前台墙（`file.c:2943`~`:2955`）**：B7 曾以 `len > UINT32_MAX ⇒ INVALID_ARG` 表达该墙，
且该墙打在**症状**上 —— 真正的截断点是被窄化到 u32 的中间量（`file.c:2232` 注释留痕：`rest` 曾为 `uint32_t`）。
B8 按裁定删除该墙，并**反向**收紧了源头：`rest` / `n_new64` 改为 u64，向上取整后再判
`> UINT32_MAX`（`file.c:2310`~`:2311`）⇒ 溢出既**不静默回绕**也**不截断**。

**新的诚实上限（数字复算，2026-10-07）**：地址域 u64 ⇒ 簇号不再设界；界的来源改为**计数域**：
`block_count ≤ UINT32_MAX`，4 KiB 簇下块上限 = 4088 − 16 = **4072 B** ⇒ 单文件数据量 ≈ **16 TiB**
（`file.c:802` 注释同口径）；超出 ⇒ `file_chain_write()` 返回 **`NO_SPACE`**。
**附**：`file.c:2581` 的内联判点随之由 2000 B 降到 **1992 B**（实测：1992 B ⇒ 内联单块；
1993 B ⇒ 独立簇块链），`tools/use_e2e.py` 的边界断言同步钉在 1992/1993（实测值，见 `tools/README.md` D7'）。

**段数上限放宽（数字复算，2026-10-10）**：`STFS_META_MAP_MAX_RUNS` 由 **32** 改为 **128**
（`meta.h:675`；公式与**所有判别判据一字未动**）⇒ `STFS_META_FILE_MAP_BYTES` 由 **392 B** 变为 **1544 B**
（`8 + 12×128`），映射块整块 = 16 + 1544 = **1560 B** < 簇载荷 4072 B（容器算术上限 n ≤ 337 **未**用满）。
上表「映射块整块」行的 `32 ⇒ 392 B` 是**改动前的文档事实**，此处按"数字该动就动 ＋ 有日期的演进注、
不许静默改数"同批更新（本条即留档；原文字未删、只就地改为新值并注明原值）。
**为什么取 128（不是 337/336）**：真实上游可达上限是 `file.c` 的 `FILE_CHAIN_MAX_SEGS`（= 128u，
`file_alloc_blocks()` 在**每个**公开写路径上的段数上界）⇒ 抬到 128 后写侧两处段数墙**结构性不可达**
（诚实容量，不是"把墙挪走"）；`file.c` 另有编译期断言
`STFS_STATIC_ASSERT(STFS_META_MAP_MAX_RUNS >= FILE_CHAIN_MAX_SEGS, …)` 把这条耦合钉死在编译期。
**栈代价**：本常数给 `file.c` 的 **21 处数组**定尺寸，128 时最坏一组帧增长 ≈ **3.75 KiB**（336 时 ≈ 11.9 KiB）；
尺寸全落在私有 typedef `file_reader_t` 与函数栈局部 ⇒ **无公开 ABI 影响**。
**兼容性**：盘上格式**不是**判别分支（映射块的 `run_count` 本就是 u32、记录长度由 `8 + 12n` **精确**判定）
⇒ n ≤ 32 的老卷**编码逐字节不变**、仍合法可读；33..128 段的卷**单向**（旧二进制按 `n > cap` 判
`CORRUPT` 拒绝 ⇒ "降级二进制约等于丢文件"，须写进发布说明）。

**未做 / 如实登记**：① 无版本判别分支、无多格式兼容层（设计裁定明文）；② 计数域**未**放宽（`block_count` /
段 `len` 仍 u32）；③ `meta.h` 只**加**静态断言，未删未放宽任何判据。
④ **【同批数字复算，依同一口令「数字冲突该动就动」】** 与主体表分片相关的三处旧数字随**条目宽度 120 B → 128 B**（B7）失效，
本批一并复算并留前后对照：每片行数 **33 → 31**（= ((4088 − 72 对象头) − 48 容器头) ÷ 128）、满表簇数 **121 → 129**、
跨片点 **第 34 个 → 第 32 个主体**；落点：`cow.c:443`~`444`、`stfs_meta_layout.h:274`~`278`、
`tools/stfs_use.c:1348`~`1351`、`test/test_capacity.c:1108`~`1110`（后两处是宿主契约的对照面；
31 行 / 129 簇 / 跨片点均已由 `test/test_capacity.c:412` 与 `:1097` 机器核验）。
`next=41` 是**某卷在 2026-09-30 的历史实测值**（随卷布局而变、**不是常量**），故只保留形态描述与日期。

---

## 9. 批 B9：开卷入口的设备句柄绑定闸门（只追加）

**动机（隐患，不是评审建议）**：`ctx->storage.safe.device` 是**裸指针**，包 40 的
`stfs_meta_open` 只挡了 `device == STFS_HANDLE_INVALID`（0），**没挡**"指针合法但指向的
内存不是 `stfs_sp_device_t`"——未初始化栈块 / 复用堆块会被当成"三个回调 + cookie"
**直接下探**（一跳非法地址）。按维护者指示"有隐患看到了就处理掉"补闸。

### 9.1 改动（加性）

| 位置 | 改动 |
| :--- | :--- |
| `ledger.c`（开卷路径） | 在 `device == STFS_HANDLE_INVALID` 判据**之后**、**任何设备 I/O 之前**调 `stfs_sp_device_validate((const stfs_sp_device_t *)(uintptr_t)ctx->storage.safe.device)`；返回其错误码并清 `ctx->magic` / `ctx->state`（fail-closed） |
| `ledger.c:~1624` 注释 | 重写：闸门能证伪"内存不是描述符"；**不能**证明地址已映射/未释放——那要宿主平台 fail-closed 清零 |
| `test/test_main.c` `test_volume_open_invalid_device_gate()` | 追加 **①b** 三例（**+8 项检查**）：`0xAB` 毒化句柄 ⇒ `INVALID_ARG` **且零 I/O**；`magic = 0` ⇒ `INVALID_ARG` **且读次数不增**；`struct_size = sizeof - 8` ⇒ **`STFS_ERR_STRUCT_SIZE_INVALID`** **且读次数不增** |

**判据不放松**：闸门只做**追加拒绝**；既有"合法调用方"（含历史 `struct_size == 0` 宽松分支）
的返回码一字未改，也**没有**版本判别分支。

### 9.2 门禁（本批实测）

| 门禁 | 结论 |
| :--- | :--- |
| `python 40-元数据引擎/build.py` | ✅ 六阶段全绿，**1308 项检查 / 0 失败**（`RESULT OK`）；容量批次 **123 项 / 0 失败** |
| `mutate.py` | ✅ **15/15** 被对应 AC 抓到、0 漏（本批未新增变异点：闸门负对照已由上面 8 项常驻检查覆盖） |

> **口径订正**：`README.md` 的"1251 项"是早前批次留档，B7/B8 动过测试面后未同步；
> 本节按**复跑实测**写 1308。历史行（§5/§7 的 388/396/1220 等）**不改写**（留档原则）。

---

## 10. 批 B7 收口：内存/API 面地址域宽化 + 目录项头 56→60 B（只追加，2026-10-24；节号由 §8.6 更正为 §10，仅标题）

> 裁定依据：设计要求「地址宽度该做就做，不保留 V1V2V3、不要求对旧账兼容」；本批**只做地址宽度**
> （簇大小推导、尾簇打包、转义 extent、`STFS_META_MAP_MAX_RUNS`、`OBJECT_MAX_CLUSTERS` 一律不动）。
> 口径：**地址域（绝对簇号）= `stfs_cluster_t`（u64）；计数域（簇数/字节长度）= `uint32_t`**。

| 面 | 旧 → 新 | 位置 |
| :--- | :--- | :--- |
| 总账视图 6 个簇号 | u32 → `stfs_cluster_t` | `meta.h` `stfs_meta_ledger_view_t`（`checkpoint_cluster`/`crossfile_start_cluster`/`root_log_cluster` + 三张表首簇） |
| 总账提交请求 6 个簇号 | u32 → `stfs_cluster_t` | `meta.h` `stfs_meta_ledger_commit_t` |
| 格式化请求 3 个簇号 | u32 → `stfs_cluster_t` | `meta.h` `stfs_meta_format_request_t` |
| 快照/子卷结果 `root_cluster` | u32 → `stfs_cluster_t` | `meta.h` `stfs_meta_snapshot_result_t` / `stfs_meta_subvol_result_t` |
| 句柄槽 `cluster`（内存态） | u32 → `stfs_cluster_t` | `meta.h` `stfs_meta_handle_slot_t`；`stfs_meta_slot_alloc()` 形参同步 |
| **目录项头** `object_cluster` | u32 → u64；头 **56 → 60 B** | `meta.h` `stfs_meta_dirent_t` + `STFS_META_DIRENT_HEAD_BYTES 60u`；`names.c` 编解码 `object_cluster@8`(u64)/`attrs_slot@16`/`subject@20` |
| 目录链防呆上限的退回值 | `0xFFFFFFFF` → `UINT64_MAX` | `dir.c` `dir_chain_manifest()`：u64 地址下 0xFFFFFFFF 是**合法簇号**，旧退回值会把 >16 TiB 的正常链判成"超上限" |

**断言随实现同步改（不是拿断言凑绿）**
- `test/test_main.c`：`stfs_meta_dirent_bytes(0) 56→60`、`(5) 64→68`、墓碑编码长度 `56→60`，
  文案如实写明"B7：头 56→60"（不留"格式未变"这种已变成假话的旧话）。
- **新增有牙用例**：目录项 `object_cluster = 0x1FFFFFFFF`（> 2^32）编解码往返必须**不截断**。

**格式变更登记（§H.2/§H.3 强制）**：目录项头 56→60 B ⇒ **旧字节的目录项不可读**：解码按
"头 60 B + 名字 + 4 字节对齐"解释，旧布局在这里必然字段错位/长度不符 ⇒ 判 `INVALID_ARG`/`CORRUPT`。
**不做转换、不留兼容读路径**。本包 `STFS_META_FORMAT_VERSION` 已升 **2**（见 §B8）：单一格式，不靠版本号
表达宽度，也不为旧宽度保留任何判别分支（裁定「旧格式不存在」）。

**宽度字段的返回码（B7 收口更正）**：总账 `struct_size` 不符 ⇒ **`STFS_ERR_CORRUPT`**
（原 `NOT_SUPPORTED`；见 `ledger.c` 的 `led_parse_v1`，与包 20 `safepath.c` 同一纪律）。
负向字节 fixture：`test_b7_struct_size_field_is_corrupt`（`struct_size=88` 且 CRC 重算有效 ⇒
唯一变量是宽度字段；并断言包 20 的 L4 不按宽度分叉）。

**实测**：`40/build.py` = **2165 项检查 / 0 失败**（含新增 2 项高簇号往返）+ 容量批次 **123/0**；
13 个 .c 的 `x86_64-uefi` 交叉编译全绿；`40/verify_freeze.py` 全部通过。


## §B8 名字上限 32→765 B / 255 UTF-16 单元（FORMAT_VERSION 1→2，未发布无兼容）

**口径**：目录项名字上限 `STFS_META_DIRENT_NAME_BYTES = 765`（255 个 UTF-16 code unit 的最坏
UTF-8 展开，3 B/字符）；判据是**单元数**不是码点数：`stfs_meta_utf16_units()` 严格解码 UTF-8，
非 BMP 码点（≥0x10000，如 emoji）记 **2** 单元，代理区/过长编码/坏续字节一律 `NAME_INVALID`。
`stfs_meta_check_dirent_name()` = 字节 ≤765 ∧ 单元 ≤255，外加 Windows 保留名拦截。

**快照/子卷名**：`STFS_META_NAME_BYTES 32→255`（字节域，定长）。依据：两者住定长表条目、表是
单簇对象（载荷 4088、表头 48）；255 B ⇒ 条目 `SNAPSHOT 96→320`/`SUBVOL 88→312`，容量
**16→12**（12×320+48=3888 ≤ 4088 ✓；若取 765 则条目 832 B、容量只能 4）。

**目录项名字内存态改为借用指针**：`stfs_meta_dirent_t.name` 是 `const char *` + `name_len`，
**不**内联缓冲；头文件写明生命周期契约（结构存续期内源存储不得释放/覆写）。原因：内联 766 B
会让 40 内 ~20 处栈上 dirent 各涨 ~0.7 KiB，并让回收站清扫的 `hits[32]` 变成 **24.5 KiB 栈**。

**回收站清扫 offset 化（语义保留，不是降级）**：`dir_recycle_hit_t` 由“名字快照”改为
`{parent, chunk_index, entry_off, name_len, flags, deleted_ns}`；purge 时按 (块索引, 条目偏移)
**回读**该块并校验 `RECYCLE` 标志仍在（否则 `NOT_FOUND`，不误删）。原语义全部保留：先收齐再
回收、未过宽限一簇不动、主体行置 `DEAD`、对象簇交还宿主、提交失败内存回滚。

**格式变更登记**：`STFS_META_FORMAT_VERSION 1→2`（未发布，无旧格式读路径/转换）；
旧 32 B 名字的目录项在新解码器下名字长度仍合法，但盘上布局常量/条目尺寸已变，属**单一格式内**
的一致演进，不设兼容分支。

**实测（2026-10-26）**：`40/build.py` = **2421 项 / 0 失败**（含新增 B8 用例：36 B 中文名、
255 ASCII、255 中文=765 B、128 emoji=256 单元拒绝、127 emoji=254 单元通过、766 B 拒绝、
非法 UTF-8 拒绝、借用生命周期、长名建/查/枚举/墓碑）；20/30/50/70 套件全绿。
## §B9 v3：持久唯一对象身份 ID（next_obj_id）
- `stfs_meta_ledger_ext_t` 在 `format_flags` 前新增 `uint64_t next_obj_id`（**CRC 覆盖区内**，crc32c 偏移 232→240）；扩展记录 240→248 B，仍独占一扇区。
- `STFS_META_FORMAT_VERSION` 2→3：装载/对象头 `version != 3` **显式拒绝**（旧格式不存在，不迁移、不分叉）。
- 分配：`stfs_meta_obj_id_alloc()` 单调 `++`，`UINT64_MAX` ⇒ `NO_SPACE`（不 wrap）、`<FIRST` ⇒ `CORRUPT`；FILE/FOLDER_LOG 的 `subject.a` = 该 ID，`b` 恒 0；`name_hash` 仅作查找筛选，比较必须先 `name_len` 再全名。
- attrs：文件 `file_id=subject.a`、`folder_id=parent.a`；目录 `file_id=0`、`folder_id=自身 subject.a`。
- 崩溃原子性：ID 分配与创建行/项/attr 同一次 ledger 提交（ledger 是唯一原子点）；失败/回滚后未对外可见的 ID 允许复用，已提交/可见 ID 永不回收。
- 回归：`test_b8_obj_identity`（重复祖先同名三 ID、FNV 碰撞对 c693596/c1170850 不同 ID 且全名命中、删后重建新 ID、rename+reopen 保 ID）、`test_b8_collision_delete`（删其一后另一仍可查/改名）。

## §D-4 债务登记：`STFS_META_OBJECT_MAX_CLUSTERS == 128` 是**临时闸门**（只追加，2026-11-12）

> **定性（设计裁定 2026-11-12，裁定 5）**：128 **不是设计上限**，是**一期实现的临时闸门**。
> 依据《原始设计语言》六：「有关块的一切都做了解限制」「块是纯自适应大小」
> 「不只是文件块大小适应，**数量也有破锁适应**」。把它写成"设计上限"直接违反第六节。

| 项 | 内容 |
| :--- | :--- |
| 编号 | **D-4** |
| 定性 | 临时闸门（**债务**，不是规格） |
| 到期 | **B4 之前必须拆除**；到期未拆 ⇒ **门禁红**（不是"记一笔"） |
| 现状 | 主体表已由 **C-46 分片链**绕过它；剩余硬依赖 = `cow.c` 的对象读/写/转换路径 + `ledger.c` 的表簇数校验 |
| 禁止表述 | 「设计上限」「与卷容量同量级」（后者是原裁定对**防呆上限**的要求，口径不同，别混用） |

**判据（机械可核，改坏会红）**：
```bash
# ① 定义点必须带 D-4 定性（按符号定位，不按行号）
grep -A3 'define STFS_META_OBJECT_MAX_CLUSTERS' 40-元数据引擎/stfs_meta_layout.h >/dev/null
awk '/STFS_META_OBJECT_MAX_CLUSTERS 128u/{found=1} /D-4/{d4=1} END{exit !(d4)}' 40-元数据引擎/stfs_meta_layout.h
# ② 40 包内**断言性**使用「设计上限」= 0
#    命中面说明（同 01-铁则 的教训：判据的命中面必须写清，否则自己的禁令文本会把它判红）：
#      · **禁止/否定语境**（"禁止表述为…"、"不是设计上限"、"直接违反"）合规 ⇒ 排除；
#      · **判据自身的注释行**（以 # 开头的命令行，它只是在命名被禁的字串）合规 ⇒ 排除；
#      · 其余任何命中 = **断言**，必须为 0。
grep -rn '设计上限' 40-元数据引擎 | grep -vE '禁止|不许|不是设计上限|违反' | grep -vE ':[0-9]+:#' | wc -l   # 期望 0
```
**负对照**：把 `stfs_meta_layout.h` 定义点注释里的 `D-4` 删掉 ⇒ 判据 ① 非零退出 ⇒ 红。
## §D-5 债务登记：**稀疏洞的盘上形态尚未实现**（只追加，2026-11-12）

> **定性（设计裁定 2026-11-12）**：`STFS_CLUSTER_NONE` 在 `file.c` 里 **0 命中** ⇒ 洞的**盘上编码**
> 还不存在。这属**格式层**改动（要新编码 + 版本），**不是** `extent_query` 接线的副产品。
> 按「不发明」：适配器先把 `first == STFS_CLUSTER_NONE ⇒ STFS_EXTENT_HOLE` 的发射逻辑写好，
> 等稀疏落地自动生效；**不**为今天硬造一个洞形态。

| 项 | 内容 |
| :--- | :--- |
| 编号 | **D-5** |
| 定性 | **未实现**（债务，不是「已排除」） |
| 时点 | 稀疏写（`stfs_write_options_t.sparse = 1` 的**洞记账**语义）落地时**必须**同时补齐；到期未补 ⇒ 门禁红 |
| 现状 | ① `file.c` 里 `STFS_CLUSTER_NONE` 0 命中、`STFS_META_FILE_FLAG_SPARSE` 只有定义；② 段表里不存在洞段；③ `extent_query` 的洞分支已写好但**今天走不到**（`stfs_meta_file_extent_query`） |
| 连带 | `stfs_write_options_t.sparse` 在 40 里**零读取**（`grep sparse 40-元数据引擎/file.c` = 0）⇒ 数据不丢（照常写零、照常分配），但调用方**无从得知** `sparse=1` 被忽略（`stfs_write_result_t` 没有回填字段） |
| 禁止表述 | 「已支持稀疏」「洞已实现」「sparse 已生效」 |
| **契约文字要改**（API 层，不归 40 单方面改） | `fs-api-design/stfs.h` 的 `stfs_write_options_t.sparse` 注释现写「实现不支持稀疏 ⇒ 仍写零、**如实回填**」，但 `stfs_write_result_t` **没有**任何可回填字段 ⇒ 这句话**不可实现**。维护者 2026-11-12 裁定：不改 API（加字段要 MINOR + 判据，收益小于成本），但**必须改契约文字** —— 删掉「如实回填」，或改成「本实现忽略 `sparse`：数据照常写、照常分配，调用方**无法**从返回值得知是否生效」。由 维护者/API 所有者落笔。 |

**判据（机械可核，改坏会红）**：
```bash
# ① 洞的盘上形态仍未实现：`FLAG_SPARSE` 只被**定义**、从未被任何 .c 写入
#    （注意：不能用 `grep STFS_CLUSTER_NONE file.c` 当代理 —— extent_query 的洞分支自己就用了它，
#     命中面必须写清，这是 01-铁则 那条教训的第二次实例）
grep -c 'STFS_META_FILE_FLAG_SPARSE' 40-元数据引擎/*.c   # 今天期望 0
# ② extent_query 的洞分支必须**在**（等稀疏落地自动生效，不许届时要改适配器）
grep -c "STFS_EXTENT_HOLE" 40-元数据引擎/file.c         # 期望 >= 1
# ③ 适配器契约里必须写明这条债务（防止下一个人把「没有洞」读成「洞已支持」）
grep -c "D-5" 40-元数据引擎/meta.h                      # 期望 >= 1
```
**负对照**：把 `extent_query` 里的洞分支（`first == STFS_CLUSTER_NONE ⇒ HOLE`）删掉 ⇒ 判据 ② 为 0 ⇒ 红。
## §S-1 表面收窄：6 条从 `meta.h` 收回 `meta_internal.h`（只追加，2026-11-13）

> **依据（设计裁定：公开头冻结与"表面收窄"不冲突，三条同时成立）**：① 该符号**库外零真实消费者**；
> ② 不是删除，而是**挪进本包内部头**，实现一行不改；③ 本条记录在 FREEZE。
> ⇒ 不是破坏兼容，是**把"可见性高于实际需要"的东西收回去**。

| 符号 | 原声明位置 | 新位置 | 理由 |
| :--- | :--- | :--- | :--- |
| `stfs_meta_object_free` | `meta.h`（对象归还） | `meta_internal.h` | 内部旧像归还/失败清理，唯一消费者是 40 自己的 CoW 退役路径 |
| `stfs_meta_object_release_deleted` | `meta.h`（B10 通道） | `meta_internal.h` | 删除面的"怎么还簇"，对外语义应由删除 API 承载 |
| `stfs_meta_object_release_all_deleted` | `meta.h`（P0 整对象归还） | `meta_internal.h` | 唯一调用者是 `dir.c` 的回收站清扫，属内部实现细节 |
| `stfs_meta_lease_acquire` | `meta.h`（租约） | `meta_internal.h` | 唯一消费者是 40 自己的 `volume_open` |
| `stfs_meta_lease_release` | `meta.h`（租约） | `meta_internal.h` | 唯一消费者是 40 自己的 `volume_close` |
| `stfs_meta_pack_absorb` | `meta.h`（B2 收纳） | `meta_internal.h` | 唯一消费者是 `file_close` 的"关闭时自动收纳" |

**⚠️ 租约能力对外只剩一个入口**：`stfs_meta_lease_query`（**仍是公开面**，已登记 B 类，消费者=驱动）。
`acquire`/`release` 是挂载/卸载的内部动作 —— **别以为"租约能力没了"**。

**举证命令（三条，均须为空/0）**：
```bash
# ① 库外零真实消费者（tools 的命中全是**注释**，已逐条核过）
grep -rn "stfs_meta_object_free\|stfs_meta_object_release_deleted\|stfs_meta_object_release_all_deleted\|stfs_meta_lease_acquire\|stfs_meta_lease_release\|stfs_meta_pack_absorb" \
    50-日志与事务 60-跨文件区 70-分配与回收 05-API装配层 A0-Windows集成层 B0-引导 D0-分区 2>/dev/null | wc -l   # 期望 0
# ② 公开头里只剩"已移入内部头"的说明行，不再有声明
grep -c "^stfs_status_t stfs_meta_object_free" 40-元数据引擎/meta.h        # 期望 0
grep -c "^stfs_status_t stfs_meta_pack_absorb" 40-元数据引擎/meta.h        # 期望 0
# ③ 内部头里有声明
grep -c "stfs_meta_pack_absorb" 40-元数据引擎/meta_internal.h             # 期望 >= 1
```
**负对照**：把任一声明从 `meta_internal.h` 删掉 ⇒ 40 构建失败（`implicit declaration`）⇒ 红。


## §R9 `file_query` 反向指针 = **版本门控**（格式语义变更，只追加，2026-11-12）

> **裁定（维护者 2026-11-12，R9）**：`stfs_meta_subject_entry_t` 的两个 `reserved` 字段改名为
> `parent_folder_id` / `attrs_slot`，**仅当格式标记置位时有效**。
> **标记落点 = `format minor`**（维护者 2026-11-12 定，**不用** `vol_attrs`）：`vol_attrs` 是探测副本，
> 探测路径一有分支（只读挂载 / 降级 / 旧卷探测失败）就可能拿不到它 ⇒ 会引入「标记可能丢」的不可判失败。
> **minor 的语义 = 「主体表行含反向指针」**（不许只写数字）。
> **三条硬要求**：① minor 低**不得拒绝挂载**（只读/降级都行），只是 `file_query` 返 `NOT_SUPPORTED`；
>   **①的限定（REV:2026-12-02-3）**：本条只约束**本格式**的卷；对外来/已退役格式（v1、旧 `format_minor`）
>   **如实 `NOT_SUPPORTED` 拒收，不适用**（拒收不是 `CORRUPT`：不认识格式 ≠ 卷坏了）。
>   原来那半「旧卷只读挂载」随「V1 兼容允许撤」一起退役 ⇒ **R9 不是被推翻，是被限定**；
> ② 新卷 format 时写新 minor，**旧卷不做原地升级**（升级是另一个动作）；③ 宽度/版本锁与本表同步。
> **不许用 0 当「未知」**：根目录 FolderId 可能为 0、`attrs_slot = 0` 是合法槽 ⇒ 哨兵会与值域撞车
> （与 `STFS_CLUSTER_NONE` 取全 1、`first_cluster == NONE` 才表示洞是同一条纪律）。

| 项 | 内容 |
| :--- | :--- |
| 编号 | **R9**（格式语义变更） |
| 旧卷行为 | 无格式标记 ⇒ `file_query` 如实 `STFS_ERR_NOT_SUPPORTED`（**不猜**，不返回 memset 过的 attrs） |
| 新卷行为 | 有标记 ⇒ 两字段**权威**（`parent_folder_id = 0` 就是根目录，`attrs_slot = 0` 就是 0 号槽） |
| 错误码 | `NOT_FOUND` = 没有这个文件；`NOT_SUPPORTED` = 这个卷查不了。**两者不许混** |
| 单一写入点 | `file_open(CREATE)` / `dir_rename` / 移动路径**统一填**；改名/移动后**必须更新**（查到旧父目录 = 「看起来查到了」的最坏错误） |
| 唯一入口 | `stfs_meta_file_query_by_id(volume, file_id, out_parent, out_dirent, out_attrs)`；05 只做结构转换 |

**为什么写在这里而不是只写代码注释**：这两个字段原注释是「必须为 0」，下一个人看代码只会以为它们仍是保留位；
只有 FREEZE/`STFS-RULINGS.md` 的 R9 才能说明「为什么它们不再是 0」。

**判据（实现后必须成立）**：N=8（含 2 层子目录、含**删后重建同名**）逐个按 `file_id` 查，属性逐字段 == `file_get_attr(handle)`；
负例：不存在 id ⇒ `NOT_FOUND`、旧卷 ⇒ `NOT_SUPPORTED`；负对照：注掉写入点 ⇒ 查到 0 或错父目录 ⇒ 必红。
## §D-6 债务登记：**属性区压实没有入口**（只追加，2026-11-13）

> **事实（不是「待做」）**：40 里只有 `stfs_meta_attrs_area_alloc` / `_put` / `_get`（`attrs.c`），
> **没有** `attrs_area_compact`（或任何等价压实入口）⇒ 「属性区被压实过的卷」这个场景**没有生产者**。
> 所以 `file_query_by_id` 的「压实后仍读到正确属性」这条判据**今天造不出来** —— 这是「没有触发路径」，
> 不是「实现没做」。

| 项 | 内容 |
| :--- | :--- |
| 编号 | **D-6** |
| 定性 | **能力缺失**（债务） |
| owner | 包 40（压实入口的实现者）+ 包 70（谁需要压实：回收/碎片整理侧） |
| 时点 | **前提是先有压实入口**；压实入口本身是另一个能力（谁要它？—— 目前没有任何消费者提出） |
| 今天已覆盖的同类风险 | **槽号复用**：`test_r9_attr_slot_reuse_reads_own_attrs` 断言「复用旧槽的新文件按 id 查到的是**它自己**的属性」；负对照 = 把查询槽号改成 `aslot ^ 1`（读邻槽）⇒ 4 项红 |
| 禁止表述 | 「属性压实已验证」「压实后读取已覆盖」（今天**没有**这条判据，因为造不出场景） |

**判据（机械可核）**：
```bash
# ① 40 里确实没有压实入口（本债务成立的前提）
grep -c "attrs_area_compact" 40-元数据引擎/*.c 40-元数据引擎/*.h    # 今天期望 0
# ② 槽复用这条**必须**在（它是压实风险的今天可达形态）
grep -c "test_r9_attr_slot_reuse_reads_own_attrs" 40-元数据引擎/test/test_main.c   # 期望 >= 1
```
**负对照**：把 `file_query_by_id` 里的 `attrs_area_get(..., aslot, ...)` 改成 `aslot ^ 1u` ⇒ 槽复用用例必红（实测 4 项）。

---

## §F-1 结论：**-O0 与 -O2 检查数差 5** 的根因 = 库内读未初始化出参（只追加，2026-11-13）

> 这一条不是"调参调绿"，是**一个真缺陷 + 一个静默跳过**的定位记录。

**现象（如实）**：同一镜像、同一份源，`-O0` **3063** 项检查、`-O2` **3058** 项检查，**两者都 0 失败**。
差 5 且两边全绿 —— 这正是"少跑的判据不会喊"的形态。

**定位三步**：
1. 给 73 个 `test_*` 调用加**每用例**计数（镜像内临时补丁，不入库）⇒ 差 5 全落在 `test_event_faces`（O0=41 / O2=36）。
2. 该用例 T6 段的形状是 `if (rc == STFS_OK) { 5 项判据 } else { printf("[skip] ...") }`；`-O2` 上打出
   `[skip] T6：本卷坏道登记不可用（rc=-11）` ⇒ 5 项判据整块消失，且**不报失败**。
3. `rc=-11` = `STFS_ERR_STRUCT_SIZE_INVALID`。根因在 `ledger.c` 的
   `stfs_meta_bad_sector_report()`：它把**未初始化**的 `stfs_st_report_result_t r` 交给包 30，
   而 30 的契约（`storage_badsector.c:751`）是
   `out->struct_size != 0u && out->struct_size < sizeof(...)` ⇒ 拒。
   `-O0` 时栈上碰巧是 **0**（30 把 0 当作"调用方没声明尺寸"放行），`-O2` 时栈上是**小非零值** ⇒ -11。
   **读未初始化内存是 UB：一条判据能不能跑，不能由栈上的垃圾值决定。**

**修法（两处，各一件事）**：
| # | 位置 | 改动 | 为什么 |
| :--- | :--- | :--- | :--- |
| ① | `ledger.c` `stfs_meta_bad_sector_report()` | 调 30 之前 `memset(&r,0,sizeof r); r.struct_size = (uint32_t)sizeof r;` | 出参尺寸由**调用方**声明，这是 30 契约的原文要求 |
| ② | `test_main.c` T6 的 `else` 分支 | 加 `CHECK_EQ_I(rc, STFS_ERR_NOT_SUPPORTED, "只允许成功或如实 NOT_SUPPORTED；其它码是真缺陷")` | 把"静默跳过"变成"红"：只有"本卷确实不支持"才允许不覆盖 |

**证据（可复现）**：
- 修后：`-O0` **3063 / 0 失败**，`-O2` **3063 / 0 失败**；且 `-O2` 输出里 `[skip] T6` 出现次数 = **0**
  ⇒ T6 那 5 条判据在两个优化档**都真的跑了**（不是"数对上了"）。
- 负对照（**只改镜像**，不碰仓库）：删掉 ① 那两行 ⇒ `-O2` **3059 项检查、1 项失败**，
  红在 `test_main.c:2258`：`实际 -11，期望 -4`。修前同一条件只是打一行 `[skip]`、**0 失败**。
- 同类扫查（防止只修这一处）：40 的 13 个源文件里 `stfs_st_*_t` 局部出参共 **23** 处（`test/` 与 `io_trace.c` 里另有 24 处，按候选清单归 §D-7），逐点核对
  `memset` + `struct_size`；缺的**只有**这一处。其余三类均已核对为安全：
  30 层自己 `memset(out,...)`（如 `stfs_st_geometry_default` `storage.c:320`、
  `stfs_st_flush` `storage.c:797`）、或 40 侧显式写全字段、或 `memset` 在调用点之后更远处
  （`file.c:5466 res` 在 5525 处 memset，我第一版 40 行窗口漏看了 —— 窗口要按**调用点**取，不是按声明点）。

**禁止表述**：
- 「-O0/-O2 检查数一致 ⇒ 没问题」—— 一致是**修好之后**的结果，不是判据；修之前两边也都 0 失败。
- 「T6 已覆盖」在 `-O2` 上曾经是**假的**（5 条判据没跑），别拿旧记录当证据。

---

## §D-7 债务登记：**测试侧 16 处纯出参未初始化**（只追加，2026-11-13）

> 与 §F-1 同一机制（读未初始化出参），只是发生在**测试**侧：今天全绿，是因为栈上的垃圾**碰巧**是 0；
> 换优化档/换编译器/换相邻栈帧就可能变成 `STFS_ERR_STRUCT_SIZE_INVALID` 或**判据静默少跑**。

| 项 | 内容 |
| :--- | :--- |
| 编号 | **D-7** |
| 定性 | **隐患**（不是已知错误：今天 0 失败） |
| 位置（按**符号**定位，不写行号） | 两个测试文件里凡"局部声明 `stfs_volume_info_t` / `stfs_meta_object_head_t` / `stfs_file_attrs_t`，随后取 `&x` 当出参，且声明处没有 `memset`"的位置。2026-11-13 机械扫描得 **61 处候选**（`test_main.c` 54、`test_capacity.c` 7）。**其中大多数是安全的**：被调方（`tvol_make_rw` → `stfs_meta_volume_open`、`stfs_meta_object_head` 读取等）自己 `memset(out,...)`，出参尺寸由被调方给默认值 ⇒ 不读未初始化内存。**今天已证"真的读了未初始化"的只有 §F-1 那一处**（库内，已修） |
| 修法（机械） | 每处声明后 `memset(&x, 0, sizeof x);`（纯出参不需要预置 `struct_size`，因为 40 侧同样把 0 当"未声明"） |
| 判据 | 用 **0xA5 哨兵**：把栈填充成 0xA5 后跑，未初始化出参必然被读到 ⇒ 出参与预期不符即红；或直接 `-ftrivial-auto-var-init=pattern`（zig 支持时）跑一遍。**判据必须是"扫全部候选"，不是"逐个打补丁"** —— §F-1 就是这样漏掉的：它不在候选清单里（那是个库内局部变量） |
| 时点 | **与 verify 的出参完整性判据同批**（一次把"出参必须先声明/先清零"变成机械判据，而不是逐处打补丁） |
| 禁止表述 | 「出参完整性已验证」（今天**没有**这条机械判据，只有 §F-1 那一处的实测反例） |

---

## §P-1 渗透调度器：**续做起点来自盘上**（裁定 §1 后半句 40 侧已落，只追加，2026-11-13）

> 设计裁定「消费者未建？不等，该做就做，这是实现设计」⇒ 40 侧把"空闲向下渗透"的**调度器**建起来，
> 并且**真的用**盘上回读的批次号当续做起点（不是为了清债造一个"调了但不管返回值"的空壳）。

**分工与边界（必须先说清）**
- 40 —— 决定「这一轮扫哪、批次号是几、还要不要再来」：`stfs_meta_tree_penetrate_schedule()`（`dir.c`）；
- 50 —— 把"渗透做到哪一批"变成**盘上事实**（回读 / 留痕两条面，契约见 journal.h「裁定 §1 另半句」）；
- **40 不能 include 50 的头**：依赖方向是 50 -> 40（`meta.h` 的上下文注释原文），且 `40/build.py` 的
  `includes` 只有 30/20（没有 50 的 `-I`）⇒ 50 的两个调用必须由**装配层（05）以回调形态**交进来
  （与 `journal_hook` 同一手法）。未注册 ⇒ 调度器如实 `STFS_ERR_NOT_SUPPORTED`，且**一个节点都不动**。

**接口（加性，全部在 `meta.h`）**
| 元素 | 作用 |
| :--- | :--- |
| `stfs_meta_penetrate_progress_t` | 盘上进度的 40 侧镜像（`max_batch_id` / `clusters_total` / `notes` / `gaps`） |
| `stfs_meta_penetrate_read_fn` / `_note_fn` | 05 提供的两个盘上动作（分别转调 50 的回读 / 留痕） |
| `stfs_meta_tree_schedule_result_t` | 调度结果（pending 前后、`batch_id`、`resumed_from_disk`、`batch_recorded`、`gaps`…） |
| `stfs_meta_tree_penetrate_schedule()` | 调度一跳：回读 → `max_batch_id + 1` → 跑一轮有界渗透 → 交还簇 > 0 才留痕 |

**关键语义（每条都配了会红的判据）**
1. 待渗透子树为 0 或 `budget == 0` ⇒ 直接 OK 且**不读盘**（调度方每一拍都可以调它）；
2. 有活要干但没有回调 ⇒ `NOT_SUPPORTED` 且**pending 不变**（不是"先做一轮再报错"）；
3. 本轮交还簇数为 0 ⇒ **不留痕**、批次号不前进（"渗透了 0 个簇"不是事实 —— 50 契约原文）；
4. 留痕失败 ⇒ 原样上浮错误且 `batch_recorded = 0`（不做成"做过了"）；
5. `gaps` 原样转出，**40 不解释**"断层算不算没做"（那是 50 契约交给上层的）。

**证据（本批实测）**
- 两档全绿且**检查数相同**：`-O0` **3104 / 0 失败**、`-O2` **3104 / 0 失败**（新增 41 项）。
- **三个负对照（只改镜像，不碰仓库）都真咬**：
  | 注入 | 红在哪 |
  | :--- | :--- |
  | 批次号写成常数 `1` | **4 项**：`实际 1，期望 2`（含"批次号 = 盘上 max+1"、"盘上批次号前进一格"） |
  | 没回调时**先跑一轮**再报错 | **9 项**，头一条 `T7：被拒之后一个节点都没蒸发（实际 0，期望 1）` |
  | 吞掉留痕失败 | **2 项**：`T7：留痕失败 ⇒ 原样上浮错误（实际 0，期望 -70）`、`不许报「已留痕」（实际 1，期望 0）` |
- 续做判据：用例先跑一轮（批次 1..N 逐轮 +1），**卸载重挂**后再标记一棵树 ⇒ 批次号 = 盘上 `max+1`
  （**不是从 1 重来，也不是内存计数器**）；对应 50 侧 `t_penetrate_resume()` 的盘上事实。

**未做 / 明确的边界**
- `stfs_journal_penetrate_progress` 的**符号引用点必须在 05 的装配层**（3~8 行胶水：把 50 的回读/留痕
  包成两个回调）。本批**没有**改 05（那是 lib-20-30 的写域）⇒ `header_surface` 的 C 债务**不会因为我这边变少**。
  谁贴那段胶水，谁就让这笔债务清零 —— 这是结构决定的，不是漏做。
- 台账同步：新增的 `stfs_meta_tree_penetrate_schedule` 归 **B 类**（零生产消费者）→ 登记进
  `verify/wired-baseline.txt`；`stfs_meta_tree_percolate` 因调度器**生产性调用**它而不再是零消费者 ⇒
  移到 C 类台账并判「长期内部面」（理由写在该行）。

---

## §L-1 主副分叉：**挂载路径就地修复**（A2 普查项已接，只追加，2026-11-13）

> design-audit 普查：`stfs_meta_ledger_repair()` 全仓唯一调用者是测试 ⇒「主/副总账分叉」这条
> **已实现**的修复能力在生产挂载路径上**从来没被调用过**。挂载只把 `secondary_differ` 记进
> `ctx->status.copies_differ`（**只报警、不修**）⇒ 副副本永远停在旧代。本批把门打开。

**接在哪**：`stfs_meta_volume_open()` 的新 **5c 段**（`ledger.c`）——总账装载之后、**写租约到手之后**（5b）、
建表之前。选这个位置的三条理由：① 装载已经把"两份不同代"判出来了（就地判定，不是再扫一遍）；
② 写完租约才写盘（否则两个写者各修各的）；③ 那时 `state == OPEN` 且存储已打开（repair 的前置门槛）。

**前置条件（缺一不修 —— 这就是"挂载时自动改盘"的风险收敛方式）**

| 条件 | 为什么 |
| :--- | :--- |
| `copies_differ != 0` | 只读探测的结论。**没有分叉就一次都不调**（修复不是例行公事） |
| `primary_corrupt == 0` | 受信副本必须是**主**。提交点先写主、后写副 ⇒ 副只可能**落后**，绝不拿旧副覆盖新主。主坏而**降级挂载**那条路**不自动改主副本**（"把损坏修好"属运维动作，留给显式 repair；`status.primary_corrupt` 保持可见）。⚠️ 如实登记：这条闸门今天**不可独立触发**（主坏时另一份的 `v1` 读不到 ⇒ `copies_differ` 本来就恒 0）⇒ **防御性口径、未覆盖** |
| `read_only == 0` | 只读挂载不写盘（L2 的成本前提：读路径零改动）。与 repair 内部的 `write_allowed` 是双保险 |
| 非视图挂载 | `opts->snapshot/subvol` 任一非 0 ⇒ 冻结只读视图，绝不改盘 |

失败**不阻断挂载**：主副本可信 ⇒ 卷可用；但**不静默**：`copies_differ` 保持 1（`fs_check` 仍判红），
下次挂载再试（幂等）。**成功才**把 `copies_differ` 清 0（状态跟着盘上事实走）。

**顺带修掉一个真缺陷（先用例红暴露的）**
`stats.ledger_repairs` 原来只在 `target == PRIMARY` 时 +1 ⇒「修副副本」这个动作在观测面上**不存在**：
挂载路径按分叉去修副副本时计数恒 0，"到底有没有调过修复"根本判不了。计数是干净卷上**唯一**可观测面
（修与不修没有别的副作用）⇒ 改成**两个副本都计数**。

**证据（本批实测）**
- 两档全绿且检查数相同：`-O0` **3132 / 0 失败**、`-O2` **3132 / 0 失败**（+28 项）。
- 判据（`test_ledger_autorepair_on_mount`，`test_main.c`）：
  ① 分叉卷（主 txn=7、副 txn=6）可写挂载后 `ledger_repairs == 1`、`status.copies_differ == 0`、
  `ledger_verify` 读回 `copies_differ == 0` 且 `secondary_txn_id == primary_txn_id == 7`（**盘上真修了**）；
  ② 干净卷 `ledger_repairs == 0`（**一次都不调**）；③ 只读挂载 + 分叉：`ledger_repairs == 0`、
  `copies_differ == 1`、副副本仍是 6（**没写盘**）；④ 再挂一次已修好的卷 ⇒ `ledger_repairs == 0`（幂等）。
- **三个负对照（只改镜像）都真咬**：
  | 注入 | 红在哪 |
  | :--- | :--- |
  | 去掉「`copies_differ != 0` 才修」的闸门 | **2 项**：`没有分叉 ⇒ 一次都不调修复（实际 1，期望 0）`、`第二次挂载一次都不修（实际 1，期望 0）` |
  | 修完不清 `status.copies_differ`（"调了不管结果"） | **1 项**：`修完之后状态如实为「两份同代」（实际 1，期望 0）` |
  | 只读闸门 + repair 内部 `write_allowed` 同时拿掉 | **4 项**：只读挂载居然修了（`实际 1，期望 0`）、磁盘被改（副 txn `实际 7，期望 6`）、状态不再保留分叉 |

**未做（如实登记）**
- **副副本整个损坏**（不是落后）不触发自动修：`copies_differ` 需要两份 `v1` 都可读；副副本坏 ⇒ 该位为 0。
  这条留给 `fs_check`/显式 repair，属于"要不要在挂载时探副副本"的另一个决定（多一次扇区读）。
- 驱动侧没有任何改动：自动修发生在 40 的挂载里，驱动只是照常 `volume_open`。

**台账同步**：`stfs_meta_ledger_repair` 因获得**生产调用者**（挂载 5c 段）从 B 类（零消费者）进入 C 类（仅包内引用）
⇒ 登记 `verify/header-surface-internal.txt` 并判「长期内部面」（理由：修**主**副本是运维动作，05/tools 只能
include 公开头；`stfs.h` 无该成员 ⇒ 不是对外 ABI）。`header_surface` 自此 **5/5 全绿、C 债务 0**。

### §L-1b 扩门槛：**副副本整块坏掉**（不是落后）也重建（2026-11-13，设计裁定）

> 理由一句：冗余副本的存在意义就是**扛住副副本整块坏掉**；只修「落后」不修「坏掉」，冗余就是装饰。

**关键事实：不需要加一次 I/O。** 装载读另一份副本的 `v1` 前缀时就已经算出了判词（`other_ok`），
此前它只用于「两份是否同代」，出了那个块就被丢掉 ⇒ 挂载路径只知道「旧了」，不知道「坏了」。
本批把它抬到 `view.secondary_corrupt` → `status.secondary_corrupt`（**复用原 `reserved1`**，尺寸不变），
5c 段门槛随之扩为：
```
(copies_differ != 0 || secondary_corrupt != 0) && primary_corrupt == 0 && read_only == 0 && 非视图挂载
```
其余三条前置**不变**（尤其 `primary_corrupt == 0`：主也不可用时没有可信源，**绝不能修**）。
重建成功 ⇒ 两个报警位（`copies_differ` / `secondary_corrupt`）**一起清 0**（状态跟着盘上事实走）。

**如实登记的两条边界**：
- 这里判的是 **v1 前缀不可读 / CRC 不符**。「v1 好、扩展坏」那种要整份读（= 一次额外 I/O），
  不在挂载路径做，继续由 `fs_check` 判。
- `primary_corrupt == 0` 这条闸门**今天不可独立触发**（主坏时另一份 `v1` 也读不到 ⇒ `copies_differ` 恒 0，
  且 `secondary_corrupt` 只在受信副本是主时才抬位）。它是**防御性口径，不是已覆盖的判据** ——
  **不许**为了让它可以触发去改装载逻辑；将来真出现「两份 v1 都能读但主坏」的形态再补用例。

**证据（本批实测）**
- 两档全绿且检查数相同：`-O0` **3149 / 0 失败**、`-O2` **3149 / 0 失败**（+17 项）。
- ⑤ 副副本整块坏 + 可写挂载：`ledger_repairs == 1`、`status.secondary_corrupt == 0`、`copies_differ == 0`、
  `ledger_verify` **读盘**得 `secondary_ok == 1` 且 `secondary_txn_id == primary_txn_id == 9`（重建真的落盘）。
- ⑥ 副副本整块坏 + **只读**挂载：`ledger_repairs == 0`、`status.secondary_corrupt == 1`（**仍可见**）、
  `verify.secondary_ok == 0`（盘上确实没写）。
- **负对照（只改镜像）**：把 `|| secondary_corrupt != 0` 从门槛里拿掉 ⇒ **5 项红**
  （`ledger_repairs 实际 0，期望 1`；`secondary_corrupt 实际 1，期望 0`；`secondary_ok 实际 0，期望 1`；副 txn `实际 0，期望 9`）。

### §L-1c 判据纪律：**观测面不存在的能力，等于没做**（2026-11-13，维护者 定）

> 本批接线时被一条**先用例红**逼出来的教训：`stfs_meta_ledger_repair()` 修**副**副本时
> `stats.ledger_repairs` 不 +1（原来只在 `target == PRIMARY` 时计）⇒「修副副本」这个动作在观测面上
> **根本不存在**：挂载到底有没有调过修复，谁都判不了（干净卷上修复没有任何别的可观测副作用）。
> 修完这一条，`ledger_repairs` 才成为「分叉才修 / 干净卷一次都不调」这两条判据的唯一支点。

**纪律（今后对 40 的所有能力适用）**：
1. 一条能力上线时，**必须**同时给出「它被调用过」的**可观测面**（计数 / 状态位 / 事件），否则判据只能写
   「代码里有这一行」—— 那不是判据，是注释；
2. 可观测面必须**覆盖该能力的全部形态**（本批教训：只计主副本 ⇒ 副副本形态不可观测）；
3. 新增或修改计数与状态位时，同批补一条「它真的会动」的用例（本批：`ledger_repairs == 1` 与 `== 0` 双向）。

---

## §K-1 已知缺陷（**未修**）：chain_e2e 第 102 个交错文件的**映射块 CORRUPT**（只追加，2026-11-13）

> 来源：verify/chain_e2e.py（B1 段表链化闸门）红。维护者 派「判它是 bug 还是单位变了」。
> 结论：**是真 bug，不是单位变了**；但那三条 FAIL 里只有第一条指向它，后两条是用例自己的记数 bug。

**结论 B（单位变了）＝ 假**：extents 的 runs 仍然按**簇段**报，没有改成按 pack 数 —— 
- /sp/s0100.bin（33 簇、物理连续）⇒ runs=1 blocks=33；
- /target.bin（102 次 128 KiB 追加）⇒ runs=102 blocks=3284（一个 chunk 恰好一段）。
所以 runs(102) < 128 的真实原因是用例在**第 101 轮就 break**（只跑了 101 轮），不是粒度变化。
**因此 DEFAULT_FLOOR = 128 不许下调**：口径是「真造出 >128 段」，132 轮跑完就该有约 132 段。

**结论 A（真 bug）＝ 是，但不是「多读一个 pack」**：
- 多出的 131072 B 来自**用例记账**：每轮先写 target（成功），再写占位文件；第 101 轮占位文件的
  putfile 失败 ⇒ done 没 +1 ⇒ 用例按 101 个 chunk 期望，而 target 确实已经写了 102 个。
  证据：prefix equal: True（读回 = 101 个 chunk 的**正确前缀** + 第 102 个 chunk），CRC 差异纯粹由长度差引起。
- **真正的缺陷**：那个占位文件 /sp/s0101.bin 盘上**映射块坏掉** —— 
  · stat 正常：size=131072 block_count=33 map_version=1 map_blk=7850（文件头/大小/块数都对）；
  · getfile ⇒ file_read @0 rc=-6 (CORRUPT)，0 字节；extents ⇒ rc=-6 runs=0；
  · 同一个进程里 putfile 的收尾自证先报的是 **head 读回 OK、tail 读回失败**（edge=tail unable_to_read_back）
    ⇒ 那一刻映射块已「前 32 条链可用、第 33 条不可用」，卸载重挂后整份不可读。
  · 102 个占位文件里**只有它一个**坏；重写一遍即恢复（映射重建）。

**触发条件（本批实测）**：

| 实验 | 结果 |
| :--- | :--- |
| 132 轮交错（target 每轮 +128 KiB，占位每轮一个 128 KiB 文件） | 第 101 轮占位 putfile 失败；仅该文件 CORRUPT，**两次复现都在 101** |
| 只写 105 个占位文件（不与 target 交错） | **0 个 CORRUPT** ⇒ 需要 target 的持续追加参与，不是「文件多了就坏」 |

**下一步（未做，按优先级）**：
1. 用镜像里带 -DSTFS_META_TRACE_CORRUPT 的 40 重编 tools/stfs_use，重跑同一序列 ⇒ 拿到是哪条不变量报 CORRUPT
   （dir_chain_manifest 的 sanity / 映射块 CRC / 链接非单调）；本批工具是预编译 exe，没有 trace。
2. 二分触发面：target 增长量（128 KiB/轮 → 更小）× 占位文件数，定位是「target 的 CoW 退役簇被复用」
   还是「映射块写入本身没落」；前者对应 led_mount_reclaim_gate 的授权口径，后者对应 file.c 的 v2 映射写序。
3. 修好后**不需要改任何判据**：132 轮 ⇒ runs 约 132 ≥ 128，逐字节/CRC 也会一起变绿。

**顺带发现的用例缺陷（不属 40，建议 verify 改）**：chain_e2e.py 只在**一整轮成功后**才 done += 1，
于是「占位那一步失败」会被记成「读回比写入多一个 CHUNK + CRC 不一致」，把真缺陷写成了一句误导性的话。
建议：① 任一步 rc≠0 就立刻把该步输出打出来并判红（工具的 putfile_result: PROBLEM … unable_to_read_back 已写明原因）；
② done 在 **target 写入成功后**就 +1（那是「已写入盘上的事实」），占位失败另记一条红。**下限 128 一字不动。**

### §K-1b 根因收窄：**分配了但没写**（镜像逐簇实测，2026-11-13）

用 维护者 编好的 trace 版 `tools/build/stfs_use.exe`（已确认二进制里含 `[CORRUPT]` 串）复跑同一序列：
失败点**没有任何 `[CORRUPT]` 行** ⇒ 这个 `-6` **不是 40 的 CORRUPT 返回点报的**（40 的 3 类返回形态都已插桩）。
再直接读镜像（簇 N 的字节偏移 = (2048 + 67393 + 8N) × 512，`STFS_STORAGE_DEFAULT_DATA_START_LBA=67393`）：

| 文件 | 首块 | 34 个簇里全零的 |
| :--- | :--- | :--- |
| `/sp/s0101.bin`（坏的那个） | 7817 | **18 个：7833..7850**（= 第 16..32 块 + 映射块 7850） |
| `/sp/s0100.bin`（好） | 7740 | 0 |
| `/sp/s0099.bin`（好） | 7661 | 0 |

⇒ **结论：那 18 个簇被分配器记成「已用」（`alloc states` 实测 [7816,7854) 已用），但盘上是全零** ——
写路径把「前 16 块（65,408 B）」落盘后就停了，**既没报错**（`putfile: ... map_links=33`、`writes=13`），
又照样把 `size=131072 / block_count=33` 记进了文件头。读侧遇到全零簇 ⇒ 30 的簇头 CRC 校验失败 ⇒ `-6 CORRUPT`。
同一进程内收尾自证「head OK / tail FAIL」也由此解释：刚写的簇在 30 的缓存里（head 读到），没写的簇读盘（tail 失败）。

**下一步（精确到可下手的地方）**：写侧要能回答「这一批块到底落没落」。建议先在 `putfile` 里加一条
「逐块写后回读块头 CRC」的自证（工具侧，维护者 域），或直接在 40 的 `file.c` 写批处理收尾处加一次
**写后计数校验**（计划写 N 块 / 实际提交 N' 块，不等即 `STFS_ERR_CORRUPT` + 印记），
这样「分配了没写」就不会再被静默带过。修好后 132 轮 ⇒ runs≈132，判据一条都不用改。

### §K-2 判据纪律：**「判据说的」和「事实是什么」不是一回事**（2026-11-13，维护者 定）

> 这次的红有**两层**：真缺陷（映射块 CORRUPT）+ 用例记账把真缺陷写成了「长度差 128 KiB / CRC 不一致」。
> 结果连 维护者 都先怀疑到「pack 单位变了」—— 修的人会去修错的地方。

**纪律（对 40 与所有闸门都适用）**：
1. 一条红在写进报告前，必须先回答「**它报的是哪个事实**」。答不上来就说明这条判据把两个事实混成了一个信号；
2. 判据必须**直接度量它想证明的那件事**：本例要证的是「>128 段可写可读」，
   因此失败时必须能看到「第几轮、哪一步、工具原文」，而不是一个派生出来的长度差；
3. 派生量（长度、CRC、差值）**只能做补充证据，不能当第一现场**：它们天然会把「少做了一步」和「做错了」混在一起；
4. 任何「记账式」计数器（本批的 `done`）都必须以**已经发生的事实**为准（target 写成功即 +1），
   并且失败时**另记一条独立的红**，不许并进别的判据里。

### §K-1c 写后计数校验已落地（2026-11-13）：**但根因还没修完**，如实登记

**先说清是哪一种（设计要求先判再修）**：把目标簇（7817..7850）在跑序列**之前**预填 0xAA，
跑完失败轮后逐簇读盘 ⇒ 7817..7832 = 数据、**7833..7850 = 0xAA 原样还在**。
⇒ 那 18 簇**从来没被写过**（不是写了又被抹，也不是落到别处）——
而 30 的 clusters_touched 仍等于请求量、工具侧 writes=13 / write_bytes=164864 也像是写了。
**「写调用说 OK」与「盘上有没有」在这条路径上不是同一件事** —— 这正是必须用回读来判的原因。

**落地的东西（file.c）**：新增「②b 写后计数校验」，位于新块/新映射块刚写完、**提交点还没落**的位置：
1. 便宜不变量：Σsegs[].count == n_new 且 new_map != 0（不等即 CORRUPT）；
2. **末块回读**：对最后一块读回块头并校验 v2 块头 CRC —— 唯一能证明「数据真的在它该在的簇上」的手段；
3. 失败一律 STFS_ERR_CORRUPT + 印记：stfs_debug_site = write-count-mismatch、
   stfs_debug_wc_plan / _committed / _first_missing（工具侧可打），并沿 append_abort **整批收回**。
成本：**每次写操作多 1 次块头回读**（不做全量回读：那会把写放大 2×）。

**A/B/C 实测（同一序列、132 轮）：**

| 变体 | 结果 |
| :--- | :--- |
| A：当前源码 **+ 写后校验** | **132/132 轮全过**（105 轮处无失败，继续到 132 也全过） |
| B：当前源码 **去掉写后校验**（同一次构建，只剥掉 ②b） | 仍在**第 101 轮**占位 putfile 失败 |
| C：更旧的预编译工具（e2e 目录里那份） | 同样第 101 轮失败 |

⇒ **校验点的回读改变了失败条件**：这**不是**把数据写得更全，而是这条路径的状态被那次回读扰动了
（最可疑的两条：① 工具按**实测速度**动态调 io_batch_bytes，多一次读就换了批大小；
② 30 的「未写簇」标记 / 缓存在读之后状态不同）。**这是 heisenbug 的典型特征，不许当成已修。**

**目前的诚实结论**：
1. 校验必须留：它把「写调用 OK 但盘上没有」从**静默**变成**响亮的 CORRUPT + 可定位印记**，这条不可让步；
2. **根因未定**：为什么第 101 轮那批写会「报 OK 却没落」，仍需下一轮用带校验的工具 + io-count / 批大小对比来钉；
3. chain_e2e 用**带校验的工具**跑是绿的（132 轮），但这是因为失败条件被扰动，不能据此宣布缺陷已修。

**下一步（精确）**：用带校验的工具跑同一序列，对比失败轮附近的 io-count 与 io_batch_bytes；
再把校验退化成「只读不判」（保留 I/O、不返回 CORRUPT）跑一次 —— 若仍然绿，就证明**是那次 I/O 本身**
改变了状态（而不是判断分支），据此去 30 / 工具的速度自适应里找。

### §K-1e 观测面缺陷（外部包，已转 lib-20-30）：`cluster_reads/cluster_writes` 是**调用次数**不是簇数

**事实（2026-11-13 实测）**：30 的 `storage.c:1194/1224` 在**每次**调用上 `++`；一次覆盖 N 簇的**范围写只算 1 次**。
按簇的数是 `sectors_written`（扇区）或 `stfs_st_io_result_t::clusters_touched`。

**后果（已发生）**：本批排障据此把「调用次数」当「簇数」，推出一整套错误的写放大比例（「读簇 309 / 写簇 300」那组），连带把「9×」的归属判错两次。
**教训**：计数器的名字必须与口径写在一起，否则它会被当成另一个量。

**已转 lib-20-30**（30 的头不在 40 写域）：建议在 `stfs_st_stats_t` 加 `clusters_written_total`（真正按簇），并加机械判据：**写 N 簇范围 ⇒ 该数 +N 而 `cluster_writes` +1**。

**本批仍成立的口径**：媒体级（夹具 tdev trace 按 LBA→簇号归并）是**按簇**的：一次 append 不同簇 52~106、其中 32~56 簇各写 9 次、单簇最多 9 次。

### §K-1f 消融记录：`STFS_META_SLOT_MAX 8→4` **无影响**（2026-11-13）

维护者 提的候选「9 = 8 槽 + 1」：镜像里把 `STFS_META_SLOT_MAX` 改 4 重编，三档读数**逐字不变**
（条目=1：28/25/最多 2；条目=5：193/58/最多 9；条目=20：338/74/最多 9）⇒ **槽数不是因子**，候选否掉。

**仍待消融**：① 台账 A/B 双副本；② 表镜像/分片写入；③ 日志留痕 `journal_hook`；④ 影子/提交点写入。
每项都在**镜像里假关掉**，看同簇写次数降到几；关掉后必须仍让 `chain_e2e` 的逐字节/CRC 正确（否则关的是数据本身）。

### K-1g PENDING (visible debt): K-1b teeth not yet verified in fixture (2026-11-13)  -- RESOLVED 2026-11-13 (see K-1g-R below)

WHAT IS OWED: when a write returns OK but never lands on media, does K-1b return CORRUPT with site=write-count-mismatch and does the call-site three-way split surface it (instead of falling back to whole-chain relayout)?

ALREADY PROVEN (CLI, real tool built with -DSTFS_META_TRACE_CORRUPT): [K1B] plan==commit==n_new=32, applied=1, lastb==mblk-1 => the check does NOT misfire on the clean path.

WHY THE FIXTURE VERSION IS NOT DONE (five rounds, all harness problems, none product): reverse-inferring lastb from the write trace was off by one; the lastb==mblk-1 rule still missed; switching to the self-reported stfs_debug_k1b_lastb fixed the reading method, but phase 1 and phase 2 used two separately allocated volumes so the allocation landed on different clusters and the injection missed; the same-volume snapshot/restore version is not implemented yet (a half-done version would create an unexplained red, which is worse than a visible debt).

COMPLETION CONDITION: on ONE volume: snapshot image -> phase 1 to read L1 -> restore image + tvol_close/bind/open (rebuild context) + reopen file + re-read attrs -> assert extents == S1 -> reset stfs_debug_k1b_lastb = 0 -> prefill L1 cluster with 0xAA + tdev_fail_write(lba,-1,STFS_OK) -> phase 2 -> all three assertions green (rc==CORRUPT / site==write-count-mismatch / extents still == S1). Then delete the PENDING branch and this section.

### K-1h Pre-existing debt: 3 mutants in mutate.py not caught (judged 2026-11-13)

NOT INTRODUCED TODAY (git diff ec5dff8^):
- ledger.c: 0 changed lines; cow.c: 0 changed lines => mutants (a) ignore needs_rescan, (b) skip metadata object-head CRC target files untouched this session.
- file.c: only +15 lines ([K1B] trace print + stfs_debug_k1b_lastb); `git diff | grep MAP_VERSION_NONE` is EMPTY => the v1 embedded-chain gate (mutant c) is untouched too.
=> all three are pre-existing **and, as it turned out, NOT coverage gaps at all**.

#### K-1h RESOLVED 2026-11-13 (维护者) -- the diagnosis above was wrong

All three were **defects of the mutation apparatus**, not missing assertions. Measured, one by one:

| mutant | real cause | fix |
| :--- | :--- | :--- |
| ignore needs_rescan | the mutated line (`ctx->status.bitmap_trusted = 0u;`, ledger.c:2192) is **dead storage**: line 2218 `bitmap_trusted = led_bitmap_trusted(ctx)` overwrites it unconditionally. No test could ever catch a change to it. | retargeted at the real verdict `return (bs.trusted != 0u) ? 1u : 0u;` |
| skip object-head CRC | anchor text drifted: source now uses the macro `STFS_RET_CORRUPT();`, anchor still said `return STFS_ERR_CORRUPT();` => `MISS ... 锚点未命中`, mutated nothing. | anchor synced |
| v1 chain gate | same anchor drift | anchor synced |

Result: `40 mutate.py` **15/15 caught, 0 missed** (was 3 missed).

**Two rules learned (both recorded in verify/GATE-ROSTER §2.21):**
1. A criterion/mutant must be asked: *under what input do the good and the bad implementation differ?* A mutant on dead code cannot go red -- that is necessity, not a coverage gap.
2. `MISS ... anchor not found` must NOT be reported as `not caught`. They are different facts (mutated nothing vs mutated and test survived); merging them hid the real cause for a long time.

OWED: negative coverage for (a) bitmap needs_rescan honored, (b) object-head CRC rejection, (c) loud rejection of retired v1 embedded chain. OWNER: unassigned. Do NOT patch tests to make mutation green; decide the missing assertions first, one at a time.




### K-1g-R RESOLVED (2026-11-13): the real defect was NOT the readback -- CORRUPT was swallowed before it

WHAT WAS FOUND: the single-volume fixture proved the fast path DID run (site=alloc-blocks, nn=9) but bailed at the
last data block write with rc = STFS_ERR_CORRUPT (-6). file.c's write-bail branch then did 'file_chain_release_segs();
return STFS_OK;' -- i.e. it swallowed CORRUPT, silently fell back to whole-chain relayout and reported success
(rc=0, extents 8/258 -> 1/290 = a second truth on disk). K-1b never even executed (k1b_lastb stayed 0).

FIX (file.c, same shape at both silent-bail points: write block + map emit):
  rc == NO_SPACE or BUFFER_TOO_SMALL  -> release + return STFS_OK   (benign: switching paths writes the same thing)
  everything else (CORRUPT / INTEGRITY_UNCERTAIN / unknown) -> release + return rc  (fail-closed: switching would
  write a second truth, which is worse than failing)

EVIDENCE AFTER FIX: phase 2 rc = -6, extents unchanged 8/258 (no relayout), 40 = 3283 checks / 0 failures / 0 PENDING.
INVERSE GUARD: reverting 'return rc;' back to 'return STFS_OK;' makes the case fall back to a visible non-pass state.

REMAINING DEBT (not covered by this case, recorded so nobody claims coverage):
  - the fixture can only produce the path where packet 30's own write verification fires FIRST (site=bail-write);
    the path where K-1b's post-write readback is the ONLY detector (site=write-count-mismatch) is still not
    reproducible here. Both are accepted as 'loud detection points' by criterion 2 (closed set), but only the
    first is exercised. Owner: unassigned; needs a device-level 'write returns OK but nothing lands' facility that
    packet 30's own check does not catch first.

REPORTING: 40 may only be reported as '3251 checks / 0 failures / 1 PENDING (K-1g)'. Never as 'all green'.








