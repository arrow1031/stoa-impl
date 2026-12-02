# 反面案例 D-70：包重定义了冻结 API 已拥有的类型

> 记录人：底层/协调（代改，待 70 流追认）　发现时刻：2026-09-26 晚　判定：**必须修 · 已修**
> 触发场景：把 30/60/70 放进**同一个编译单元**做真机接线（上游令「接线丢虚拟机测试」）

## 一、症状

`tools/vm/uefi_wiring.c` 首次同时 `#include "storage.h"`（30，间接含 `stfs.h`）与
`#include "stfs_block_alloc.h"`（70），立刻编译失败：

```
70-文件块与分配/stfs_block_alloc.h:47:14: error: redefinition of 'stfs_write_mode'
70-文件块与分配/stfs_block_alloc.h:48:5:  error: redefinition of enumerator 'STFS_WRITE_IN_PLACE_ONLY'
70-文件块与分配/stfs_block_alloc.h:148:14: error: redefinition of 'stfs_subject_state'
```

**两个类型的名字与冻结 API 完全相同，取值却不同：**

| 类型 | 70 原本 | 冻结 API（`fs-api-design/stfs.h`） |
| :-- | :-- | :-- |
| `stfs_write_mode_t` | `IN_PLACE_ONLY=0`、`ALLOW_MIGRATE=1` | `DEFAULT=0`、`IN_PLACE_ONLY=1`、`ALLOW_MIGRATION=2`、`ALLOW_SPLIT=3`、`APPEND=4` |
| `stfs_subject_state_t` | `LIVE=0`、`DELETING=1`、`DEAD=2` | `ACTIVE=0`、`FROZEN=1`、`CONVERTING=2`、`DEAD=3` |

注意 `IN_PLACE_ONLY` 一个是 **0** 一个是 **1**；`DEAD` 一个是 **2** 一个是 **3** —— 都是
**同名反向/错位**，不是简单缺项。

## 二、为什么这是"必须修"，而不是"编不过就算了"

同 TU 编不过是**幸运**的分支。危险的是另一条路：

- **拆成两个编译单元就不报错了** —— 编译器看不见对方，链接器只看符号名、不看取值；
- 而 70 的 `stfs_delete_request_t.state_slot` 注释自己写着"**由包 40 的元数据面持有**"，
  即 70 写的正是 40 的那个 `stfs_subject_t.state` 字段（`stfs_meta_layout.h` 亦注明
  `/* stfs_subject_state_t */`）。
- 于是"70 把 `DEAD` 写成 2、40 按 API 读成 `CONVERTING`"这类错误会**静默发生**，
  没有任何机器会报警。这正是设计稿最忌讳的"两套口径"。

## 三、根因：权属封口查的是 include，不是**词汇表**

`verify/check_deps.py` 的 A~F 段是**依赖方向**封口（谁能 include 谁的公开头、有没有越界读包内
符号），它**按设计**看不见"两个公开头各自定义了同名类型"。70 的 `SPEC.headers` 里没有 `stfs.h`，
于是 70 从未与 API 对过词汇；它的单包构建、验收、冻结核验**全部绿**——因为那些过程里
**API 头根本不在场**。

> 教训：**"接口面"包含词汇表。** 判"接口无风险"必须同时过两道：
> ① `check_deps.py --link-smoke`（权属方向）② `verify/header_coexist.py`（两两同 TU 能否编译）。

## 四、机器判据（防复发）

新增 `verify/header_coexist.py`，两层：

1. **共存矩阵**：任取两个包的公开头，各编一个 TU（均先 `#include "stfs.h"`，用与真实构建
   同形状的 `zig cc -c`——实测 `-fsyntax-only` 或 `%TEMP%` 源文件会产生伪 `FileNotFound`）。
2. **符号遮蔽扫描**：把 `stfs.h` 拥有的类型名 / 标签名 / `STFS_*` 宏名做成清单，扫每个包的
   公开头，**谁再定义一次就点名报错** —— 这样即使两个头从不同框也不会漏。

已并入 `verify/gate_all.py` 第 1 阶段。

## 五、裁定与改法（上游令：**全部保持孤岛 + 不做依赖的完全对齐**）

原则：**70 不 include `stfs.h`（保持零依赖孤岛），但系统里不得存在第二套词汇。**
两类冲突按**不同**办法解决 —— 因为它们的性质本来就不同：

### 5.1 写模式：**同义、逐值等同**（概念本来就是同一个）

`stfs_write_mode_t` 是**全系统共用的写模式词汇**（`stfs.h:1005` 的请求结构体就带它；
`StFS开发包/70-文件块与分配/开发包.md:179` 也已把 `DEFAULT/IN_PLACE_ONLY/ALLOW_MIGRATION/
ALLOW_SPLIT/APPEND` 写成 70 的接口面）。⇒ 70 声明**带包前缀的同义词**，名字不撞、**取值一字不差**：

```c
typedef enum stfs_blk_write_mode {          /* 名字带包前缀；取值 = API */
    STFS_BLK_WRITE_DEFAULT = 0, STFS_BLK_WRITE_IN_PLACE_ONLY = 1,
    STFS_BLK_WRITE_ALLOW_MIGRATION = 2, STFS_BLK_WRITE_ALLOW_SPLIT = 3,
    STFS_BLK_WRITE_APPEND = 4
} stfs_blk_write_mode_t;
```

- "等同"不是口头承诺：70 头内有 `STFS_BLK_LOCK(write_mode_values_match_api, ...)`，
  合成者（`tools/vm/uefi_wiring.c`）另有**跨包静态断言**逐值对拍 ⇒ 跨包赋值是**位级恒等**。
- 语义收紧（原实现只有两档，现在五档都要有明确归宿）：`IN_PLACE_ONLY` 与 `DEFAULT`
  ⇒ 不迁移（DEFAULT 按"块内预留增长规则"）；`ALLOW_SPLIT` / `APPEND` **超出本包模型**
  ⇒ 显式 `STFS_BLK_ERR_BADARG`（不猜、不吞）。**对既有两档调用方行为逐位不变。**

### 5.2 主体状态：**交出取值所有权**（概念本来就不是同一个）

70 的 `LIVE/DELETING/DEAD` 是"**删除 → 回收入账**"的进展；API 的
`ACTIVE/FROZEN/CONVERTING/DEAD` 是"冻结 / 转换"生命周期。**概念不同、只是撞了名字**。
"统一"它们反而是错的（会凭空造出"70 也能冻结主体"的假语义）。

而 70 写的又是 **40 持有的字段**。⇒ 正确解不是给 70 再发一套取值，而是**让 70 不再拥有取值**：

```c
typedef struct stfs_blk_subject_slot {
    uint32_t *state;   /* 指向包 40 元数据面持有的状态字段（70 不解释其取值） */
    uint32_t  expect;  /* 允许被即时标记时的取值；不匹配 ⇒ STATE，一字不改 */
    uint32_t  mark;    /* 标记后写入的取值（由 40 侧给出） */
} stfs_blk_subject_slot_t;
```

70 只做"取值为 `expect` 时改成 `mark`"这一个动作 ⇒ **系统里只剩一套主体状态词汇（40 的）**，
70 依旧零依赖、不解释、不内建。

用例里专门留了一条"**取值不可知性**"断言：换一组完全不同的调用方取值（`7 → 9`）也必须照写。
哪天 70 又内建/自造了一套主体状态取值，这条立刻红。

## 六、可复用的通用规则（已入 `COORDINATION.md` §5.8）

1. **新包冻结前，公开头的每个 `typedef` / `enum` / `struct` 标签名都要与 `stfs.h` 对一遍。**
2. 撞名时的默认裁定：**API 是冻结的设计面，改的必须是包**。
3. 但"改包"不等于"加依赖"：先判**概念是否同一个** ——
   - 同一个概念 ⇒ **同义（同值）+ 包前缀**，并在合成层做静态断言证明等同；
   - 不同概念 ⇒ **交出所有权**或**改名**，让系统里只剩一个所有者。
4. 任何"两套口径靠人记住别搞混"的设计都不可接受 —— 必须落到**机器判据**上。
