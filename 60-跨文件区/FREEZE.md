# 包 60 跨文件区 · 批 60-A 冻结记录（权威判定与不对称规则）

> **⚠️ 本文件含多次冻结（先看这条）**
> `§1`~`§7` 是**批 60-A 的首冻结原文，按纪律一字不改**（保留首次冻结事实）。
> 但**本包现在已是 12/12 条 AC 全部具备，`build.py` 的 `ac_last = 12`**——
> 因此 **§0 里"窗口 `[5,7]`、`.1`~`.4` 未具备"与 §6 的"未具备项"都是 60-A 当时的快照，
> 现在**已过期**。下游请以 **§8（后续批次冻结注记）** 与 `StFS开发包/60-跨文件区/开发包.md`
> 的验收清单为准。

## 0. 冻结次序（先看这段）

本文件是给下游与本包后续批次的「先看这段」，阅读次序固定：

1. **先读 §0**（本段）——确认本批**冻结了什么**、**没冻结什么**、**不许删什么**。
2. 再读 §2 的 **AC 逐条登记**——本批只对 `AC-60.5` / `AC-60.6` / `AC-60.7` 负责，
   窗口是 `[5,7]`，`.1`~`.4` 明确**未具备**（见 §6），不得据本批推断其已实现。
3. 再读 §3 的**公开接口冻结表**——已落盘的声明只允许**追加**，
   **不许删、不许改名、不许改语义**；新增能力一律以新符号追加。
4. 最后按 §4 复现证据；门禁快照见 §7。

三条硬结论（下游可直接依赖）：

- 本批**只做判定层**（事实输入 → 归属输出），**不定义任何跨文件区盘上结构**（布局/几何/偏移/魔数留给后续批次）。
- 不对称规则已成立：**目标侧已确认即立权并即刻生效**，**源侧是否仍持有不构成否决**。
- 批次内**不连坐**：模糊条目与已确定条目在同一批内互不牵连（`AC-60.7`）。

实机红线：本包全流程**不接触任何物理盘或真实卷**，只做纯内存判定与静态构建，符合 `10-公共约定.md` §15。

## 1. 本批交付物

全部落在 `60-跨文件区/**`，路径相对包目录：

| 文件 | 角色 |
| :--- | :--- |
| `stfs_crossfile.h` | 本批公开头：状态码、事实枚举、结果结构、判定入口 |
| `authority.c` | 判定实现：`AC-60.5` / `AC-60.6` / `AC-60.7` |
| `test/test_authority.c` | 证据用例（自带 `main`，失败必然非零返回） |
| `build.py` | 构建适配器（只声明本批真的落盘的源与测试） |
| `verify_freeze.py` | 冻结前机械核验（与 `build.py` 共用同一份 `SPEC`） |
| `FREEZE.md` | 本文件 |

`README.md` 的补写按门禁进度推进；若已落盘，以磁盘内容为准，其口径不得与本文件冲突。

## 2. AC 覆盖登记（窗口 `[5,7]`，逐条）

- [x] `AC-60.5` 目标侧已确认 + 源侧未抹除 → 判归目标侧并即刻生效
      —— 决定性用例 + 负对照（对等规则会红）；另补 `src=absent dst=confirmed` 同判目标侧。
- [x] `AC-60.6` 源侧存在 + 目标侧无确认 → 不立权，条目进模糊地带
      —— 正例（`present+unconfirmed` → `owner=NONE effective=0 ambiguous=1`）
      + 负对照（仅翻转 `dst_conf` 即翻转为即刻生效）。
- [x] `AC-60.7` 部分条目归属模糊时已确定的条目仍即刻生效（不连坐）
      —— 混合批次 6 条（3 生效 + 2 模糊 + 1 无主张），并带全模糊负对照。

四种状态组合全部覆盖：`present×confirmed`、`present×unconfirmed`、`absent×confirmed`、
`absent×unconfirmed`；其中 `present×unconfirmed` 落模糊地带，`absent×unconfirmed` 为「两侧无主张」，
**不进**模糊地带（模糊地带只登记「存在但未定」的条目）。

## 3. 公开接口冻结（只许追加）

冻结符号（`stfs_crossfile.h`）：

- 状态码：`STFS_XF_OK`、`STFS_XF_ERR_NULL`、`STFS_XF_ERR_RANGE`、
  `STFS_XF_ERR_CAPACITY`、`STFS_XF_ERR_BADSTATE`。
- 边界常量：`STFS_XF_BATCH_MAX_ENTRIES`（判定层自身边界，**非**盘上常量）。
- 事实枚举：`stfs_xf_side_t`（`ABSENT` / `PRESENT`）、`stfs_xf_dst_conf_t`（`UNCONFIRMED` / `CONFIRMED`）。
- 结构：`stfs_xf_entry_t`、`stfs_xf_verdict_t`、`stfs_xf_batch_summary_t`。
- 函数：`stfs_xf_judge_entry`、`stfs_xf_judge_batch`、`stfs_xf_summarize`。

> **表面收窄（2026-11-13）**：`stfs_xf_judge_entry` 的声明已移至 `xf_internal.h`（库外零真实消费者）；
> **对外契约仍是 `stfs_xf_judge_batch` / `stfs_xf_summarize`** —— 单条判定是实现细节，批量入口才是契约。
>
> **纪律（通用）**：**表面收窄必须同时改三处** —— 公开头（删声明）/ 冻结清单（标记收窄 + 指明对外入口）/ 举证命令。
> 只改公开头 = 留下"文档说它是公开 API、头里却找不到"的漂移 —— 那比不收窄更坏。
> （本包 2026-11-13 的收窄批同时挪了 `judge_entry`/`table_find`/`handover_step`/`record_write` 四条，
> 后三条本就不在本 §3 的冻结清单里；只有 `judge_entry` 在清单内，故在此单独标记。）

语义约定（冻结）：

- `effective == 1 && ambiguous == 0`：归属已确定，即刻生效。
- `effective == 0 && ambiguous == 1`：不立权，进模糊地带。
- `effective == 0 && ambiguous == 0`：无可立主张，不进模糊地带。两标志位互斥。
- 输出缓冲不足一律整批拒绝（`STFS_XF_ERR_CAPACITY`），**绝不静默截断**。
- 条数超上限一律 `STFS_XF_ERR_RANGE`；状态字段非法一律 `STFS_XF_ERR_BADSTATE`，且**不写**调用方缓冲。

## 4. 证据与复现

```
python 60-跨文件区/build.py
python verify/check_deps.py
python verify/quality_scan.py
python verify/check_batch_files.py --pkg 60-跨文件区 --files authority.c --min-lines 60
python 60-跨文件区/verify_freeze.py
```

可判读证据形如：

```
AC-60.5 PASS (src=present dst=confirmed -> authority=TARGET effective=1 ambiguous=0)
AC-60.6 PASS (src=present dst=unconfirmed -> authority=NONE effective=0 ambiguous=1)
AC-60.7 PASS (mixed batch: 3 effective + 2 ambiguous + 1 none; ambiguous entries do not block confirmed ones)
```

任一分支失败打印 `AC-60.x FAIL ...` 并让 `main` 返回非零，证据不可能“无声通过”。

## 5. 边界与不变量

- 纯判定层：无动态分配、无全局可变状态、无运行期检查宏、无宿主头依赖（`<stdint.h>` / `<stddef.h>` 之内）。
- 判定为纯函数：相同事实输入恒得相同归属输出；条与条之间不共享中间状态（不连坐的结构保证）。
- 不重写别包公式：本包不复制 20/30/40/50 的推导公式、结构体或几何常量；容量与块几何归包 30。
- 不定义盘上格式：本批 `format_header=None`、`format_constants={}`、`struct_sizes=[]`。
- `stfs_xf_summarize` 恒满足 `effective + ambiguous + none == total`。

## 6. 未具备项（明确留给后续批次，不得据本批推断）

- `AC-60.1` 即时回报：**未具备**。
- `AC-60.2` 逐条抹除：**未具备**。
- `AC-60.3` 分发表：**未具备**。
- `AC-60.4` 恢复表：**未具备**。
- 跨文件区盘上结构（条目编码、区段布局、几何与偏移、魔数）：**未具备**，不属于批 60-A。

## 7. 门禁结果快照

批 60-A 冻结时的门禁状态：构建、依赖权属、质量扫描、批次文件核对四条全绿；
阶段 3 已逐条核对 `AC-60.5` / `AC-60.6` / `AC-60.7` 的 `PASS` 标记；
`authority.c` 有效行满足下限要求。本文件首段（§0）即为下游的阅读入口。

---

## 8. 后续批次冻结注记（**只追加，不覆盖上面任何事实**）

> 本节由统筹在批 **60-D** 收口时补齐：`§1`~`§7` 只覆盖 60-A，而 60-B/60-C/60-D
> 三批的交付从未登记进本文件 —— 这本身就是一处**文档与代码不符**（审计口径下的真问题）。
> 下面按"文件 → 它负责的 AC"登记，**批次与文件的逐条对应**以 `COORDINATION.md` §7
> 和 `分批计划.md` 为准。

### 8.1 全包现状（截至 60-D）

- **AC 覆盖：`AC-60.1` ~ `AC-60.12` 全部具备**，区间 `[1,12]` **逐条**有 `PASS` 标记。
- `build.py`：`ac_first=1`、**`ac_last=12`**、`ac_markers_required=True`（测试二进制是 AC 的证据源）。
- 交付物（都在 `60-跨文件区/**`）：`stfs_crossfile.h`、`authority.c`、`crossfile.c`、
  `distribute.c`、`recover_crossfile.c`、`window.c`、`crossfile_atomic.c`、
  `test/test_authority.c`、`test/test_distribute.c`、`test/test_recover.c`、`test/test_window.c`。

### 8.2 文件 → AC 登记

| 文件 | 负责的 AC |
| :--- | :--- |
| `authority.c` + `test/test_authority.c` | `AC-60.5` / `.6` / `.7`（首冻结，见 §2） |
| `crossfile.c` / `distribute.c` + `test/test_distribute.c` | `AC-60.1` / `.2` / `.3` |
| `recover_crossfile.c` + `test/test_recover.c` | `AC-60.4`（恢复表 5 行，逐行判定 + 逐行负对照） |
| `window.c` + `test/test_window.c` | `AC-60.8` / `.9`（越半不接管；空窗口零副作用） |
| `crossfile_atomic.c` + `test/test_window.c`（追加段） | **`AC-60.10` / `.11` / `.12`**（本批 60-D） |

### 8.3 批 60-D 追加的公开符号（只追加，未改任何既有签名）

- 错误码：`STFS_XF_ERR_REGION_FULL`（−10）、`STFS_XF_ERR_ORDER`（−11）、
  `STFS_XF_ERR_NOT_UNIQUE`（−12）。
- 接口：`stfs_journal_layout.h` → `stfs_crossfile.h` 第 9 节（移交原子 / 区满 / 回收顺序）。

### 8.4 批 60-D 的证据（可复现）

```
python 60-跨文件区/build.py
```

可判读证据：

```
AC-60.10 中断点 0..3 重放后 auth=2                      （逐点中断，归属唯一且与未中断一致）
AC-60.10 PASS (negative control: 部分翻转检测到两个权威方 rc=-12)
AC-60.11 PASS (capacity=10 used=9 rc=-10 条目总数=5)      （区满不丢条目）
AC-60.11 PASS (negative control: 区满返回 -10，未静默丢弃)
AC-60.12 PASS (confirm=1 reclaim=2 顺序正确)
```

### 8.5 本轮同时修正的过期文档

`README.md` 原先把 `AC-60.1` ~ `.12` 一律写成"**未具备**"（60-A 时期的快照），
与"全包 12/12"矛盾 ⇒ 已改为逐批说明并指向本 §8。


---

## 附：公开面**收窄**批（2026-11-13，只追加；实现一行未改）

**裁定依据**（Lead 2026-11-13）：公开头冻结（只许追加）与"表面收窄"不冲突，三条同时成立即可 ——
① 该符号**库外零消费者**；② 不是删除，而是**挪到本包内部头**，实现一行不改；
③ 在 FREEZE 追加本条记录（符号 / 原位置 / 新位置 / 理由 / 举证命令）。

**原位置 → 新位置**：`60-跨文件区/stfs_crossfile.h` → **新建的 `60-跨文件区/xf_internal.h`**

| 符号 | 原声明位置 | 理由（为什么它不需要公开可见） |
| :--- | :--- | :--- |
| `stfs_xf_judge_entry` | `stfs_crossfile.h` §4 判定入口 | 单条判定是 `stfs_xf_judge_batch()` 的实现面；对外是批量入口 |
| `stfs_xf_table_find` | `stfs_crossfile.h` 条目表段 | 按 `entry_id` 查重是 `commit` / `commit_durable` 自带的预校验面 |
| `stfs_xf_handover_step` | `stfs_crossfile.h` 移交段 | 单步推进是 `window_run` / `handover_replay` 的实现面 |
| `stfs_xf_record_write` | `stfs_crossfile.h` 日志区段 | 写一条待提交记录是 `stfs_xf_commit_durable()` 的实现面 |

**没有动的那一个**：`stfs_xf_record_read`（2026-11-13 接线后判为**长期内部面**）仍留在公开头 ——
它是"按槽读一条记录"的单一实现点，恢复侧要按 `skipped_slot[]` 点名复核，删掉导出会逼调用方自己解码（第二份口径）。
`write` 收窄、`read` 保留：这不是笔误，是两者**消费者不同**（写只有 `commit_durable`，读还有恢复侧）。

**改动范围**：只搬声明（含注释）+ 给包内调用方补 `#include "xf_internal.h"`。
**签名、实现、行为、ABI 一字未改**；公开头里每处留了一行指针注释说明去哪了。
**50 与 60 的内部头互不包含**（依赖方向：internal → 本包 public；绝不跨包 include 内部头）。

**举证命令**（四条都应为空）：
```
grep -rn "stfs_xf_judge_entry|stfs_xf_table_find|stfs_xf_handover_step|stfs_xf_record_write" \
     tools windows-driver linux-driver B0-EFI只读驱动 05-API装配层 2>/dev/null
```
