/*
 * stfs_progdetect.h —— 包 90（程序文件夹优化）公开头 · 批 90-A
 * ============================================================================
 * 本批只交付**三层文件类型识别**（设计稿 §6.5）：一组**纯函数**——无状态、无分配、
 * 无 IO、不依赖 CoW / 事务 / 日志（开发包 §关键设计点 5 明写"纯函数，可以先做"）。
 *
 * 三层规则（开发包 §验收标准 AC-90.9 / AC-90.10 / AC-90.11）：
 *   第一层：扩展名与文件头**一致** ⇒ 按对应类型处理（`PROGRAM` / `REGULAR`）；
 *   第二层：扩展名与文件头**不一致** ⇒ **按文件头处理**，并标记 `HEADER_DECIDED`；
 *   第三层：**无法识别** ⇒ 按普通文件处理（`REGULAR`），**不报错、不猜测**；
 *   用户显式标记 ⇒ 覆盖自动识别（`USER_FORCED`），两个方向都能覆盖。
 *
 * ⚠ 本批的两处**实现取舍**（开发包与设计稿都未列举，已在 `FREEZE.md` §5 与 `README.md` §4
 *    如实登记，**不是**默默发明）：
 *   ① **签名集最小化**：程序签名只认 **PE/COFF**（`MZ` + `e_lfanew` 处的 `PE\0\0`）；
 *      "已识别的非程序"只认 **ELF**（`\x7FELF`）。其余一律 `UNKNOWN`（走第三层兜底）。
 *   ② **"扩展名说程序、但文件头没表态"走第三层**（判 `REGULAR`），不判为"不一致"——
 *      因为"头没有表态"不等于"头反对"（后者才是第二层"按头处理"的语义）。
 *
 * 边界：
 *   - 本头**不新增 `stfs.h` 符号**（ABI 零变化），只消费 `stfs_file_class_t` 与通用状态码。
 *   - 识别的是"**文件头声明的类型**"，用于**放置与读路径决策**，**不是**安全判定
 *     （开发包 §常见坑 5）：`.txt` 改名成 `.exe` 不会因此被当成真程序，反之亦然。
 */

#ifndef STFS_PROGDETECT_H_INCLUDED
#define STFS_PROGDETECT_H_INCLUDED

#include "stfs.h"
#include "stfs_journal_layout.h"  /* 包 50：父日志条目布局 —— 程序标记 1 B 字段的**单一真源** */

#ifdef __cplusplus
extern "C" {
#endif

/** 文件头采样上限（字节）。
 *
 * 为什么是 **512**：PE 的 `e_lfanew`（偏移 `0x3C`）实测多在 `0x80`~`0x100`，
 * 取**一个扇区**的窗口既能覆盖绝大多数真实 PE，又不会让调用方为"顺手取类型"多读一次；
 * 采样更少则只能识别 `e_lfanew` 很小的样本（见 `AC-90.10` 的边界用例）。 */
#define STFS_PROG_HEADER_MAX   ((uint32_t)512u)

/** 识别输入：调用方给出文件名与文件头采样（两者**都可为 NULL**）。 */
typedef struct stfs_prog_sample {
    uint32_t       struct_size;      /* 必须 >= sizeof(stfs_prog_sample_t) */
    uint32_t       reserved0;
    const char    *name;             /* 文件名或路径（UTF-8）；只看最后一个分隔符之后 */
    const uint8_t *header;           /* 文件头前若干字节；NULL = 无采样 */
    uint32_t       header_len;       /* header 的有效字节数；超过上限只读前 STFS_PROG_HEADER_MAX */
    uint32_t       user_forced;      /* 非 0 = 用户显式标记（覆盖自动识别） */
    uint32_t       user_is_program;  /* user_forced 非 0 时的显式值：0 = 显式"不是程序" */
    uint32_t       reserved1;
} STFS_ALIGN8 stfs_prog_sample_t;

/** 识别输出：`class_` 是 ABI 的 `stfs_file_class_t`；`is_program` 是本包解析出的程序性结论。
 *
 * 为什么要多给一个 `is_program`：`HEADER_DECIDED` 只说明"**按头**处理"，**不带方向**——
 * `notes.txt` 带 PE 头与 `fake.exe` 带 ELF 头都会得到 `HEADER_DECIDED`，调用方（70/80）
 * 无法只凭该值判断程序性。本包在**自己的公开面**上补这一位，**不改 `stfs.h`**。 */
typedef struct stfs_prog_verdict {
    uint32_t       class_;           /* stfs_file_class_t */
    uint32_t       is_program;       /* 1 = 程序 */
} STFS_ALIGN8 stfs_prog_verdict_t;

STFS_STATIC_ASSERT(sizeof(stfs_prog_sample_t) == 40, "stfs_prog_sample_t 必须为 40 字节");
STFS_STATIC_ASSERT(sizeof(stfs_prog_verdict_t) == 8, "stfs_prog_verdict_t 必须为 8 字节");

/** 扩展名是否属于**程序扩展名**集合（**`exe` / `dll`**，不区分大小写；取自设计稿 §6.2 点名的 exe/DLL）。
 *
 * 只取最后一个路径分隔符（`/` 或 `\`）之后的**最后一个点**之后的部分；
 * 无点、点在最前（`.exe` 这类隐藏名）、以点结尾 ⇒ 都算"无扩展名" ⇒ 返回 0。 */
uint32_t stfs_prog_ext_is_program(const char *name);

/** 文件头是否为 PE/COFF 映像（`MZ` + `e_lfanew` 处 `PE\0\0`）。 */
uint32_t stfs_prog_header_is_pe(const uint8_t *header, uint32_t header_len);

/** 文件头是否被**识别为非程序**（本批只认 ELF）。未识别 ⇒ 0（即"头没表态"）。 */
uint32_t stfs_prog_header_is_known_nonprogram(const uint8_t *header, uint32_t header_len);

/** 三层识别入口。
 *
 * 返回 `STFS_OK` 且 `out` 已填；**无法识别不是错误**（`class_ = REGULAR`）。
 * 参数非法 ⇒ 负状态码且**不改动 `out`**：
 *   `sample` / `out` 为 NULL ⇒ `STFS_ERR_INVALID_ARG`；
 *   `struct_size` 小于结构体实际大小 ⇒ `STFS_ERR_STRUCT_SIZE_INVALID`。 */
stfs_status_t stfs_prog_detect(const stfs_prog_sample_t *sample,
                               stfs_prog_verdict_t *out);

/* ------------------------------------------------------------------ */
/* 批 90-B：程序标记的继承 / 可覆盖 / 三态 / 主体归属（AC-90.1 ~ AC-90.5） */
/* ------------------------------------------------------------------ */
/*
 * 规格（开发包 §关键设计点 1 / 2）：
 *   ① 标记存在**父日志条目的 1 字节类型字段**里，取值只有 **普通 / 程序** 两个（必须节流）；
 *   ② 传播是**继承 + 可覆盖**，**不是复制**：有效值在**读取时沿链向上解析**，
 *      树上只存"**显式设置**"的那一层 ⇒ 改父项对未显式覆盖的子项**立即**生效；
 *   ③ 类型标记是 `PARENT_LOG_ENTRY` 主体的内容 ⇒ 变更时**只递增该主体世代**，
 *      **不动文件夹主体**（否则会引发无谓的文件夹级失效）；
 *   ④ `dir_create` 的三态：`program_folder_set == 0` ⇒ 继承（**忽略**取值）；
 *      `== 1` ⇒ `program_folder` 才是显式值。
 *
 * 本批只做**纯逻辑模型**：树与节点内存由调用方提供（无分配、无 IO、不定义任何盘上布局）。
 * 盘上"父日志条目 1 字节字段"的落位归包 `50`，本包只消费该语义。
 */

/** 节点的显式标记（**只存显式设置**；未设置 = 继承）。三态，不是二态。 */
#define STFS_PROG_MARK_UNSET          ((uint32_t)0u)  /* 未显式设置 ⇒ 向上继承 */
#define STFS_PROG_MARK_EXPLICIT_FALSE ((uint32_t)1u)  /* 显式"不是程序文件夹" */
#define STFS_PROG_MARK_EXPLICIT_TRUE  ((uint32_t)2u)  /* 显式"是程序文件夹" */

/** 根节点没有父：`stfs_prog_node_t.parent` 取该值。 */
#define STFS_PROG_NODE_ROOT  ((uint32_t)0xFFFFFFFFu)

/** 链式解析的最大跳数（**兼作防环闸门**）。真实目录树远小于此；超过即判非法。 */
#define STFS_PROG_MARK_MAX_DEPTH  ((uint32_t)64u)

/** 目录树节点（调用方提供的内存；本包**不持有也不释放**）。 */
typedef struct stfs_prog_node {
    uint32_t struct_size;   /* 必须 >= sizeof(stfs_prog_node_t) */
    uint32_t mark;          /* STFS_PROG_MARK_*（**只存显式设置**） */
    uint32_t parent;        /* 父节点下标；根 = STFS_PROG_NODE_ROOT */
    uint32_t folder_id;     /* 该目录的 FolderId（构造主体时的 a） */
    uint32_t entry_index;   /* 该目录的父日志条目下标（构造主体时的 b） */
    uint32_t reserved0;
} STFS_ALIGN8 stfs_prog_node_t;

/** 目录树视图。 */
typedef struct stfs_prog_tree {
    uint32_t          struct_size;
    uint32_t          count;
    stfs_prog_node_t *nodes;   /* 调用方提供的数组 */
} STFS_ALIGN8 stfs_prog_tree_t;

STFS_STATIC_ASSERT(sizeof(stfs_prog_node_t) == 24, "stfs_prog_node_t 必须为 24 字节");
STFS_STATIC_ASSERT(sizeof(stfs_prog_tree_t) == 16, "stfs_prog_tree_t 必须为 16 字节");

/** `dir_create` 三态 ⇒ 节点显式标记（**AC-90.5**）。
 *
 * `program_folder_set == STFS_PROGRAM_FOLDER_INHERIT` ⇒ 写 `STFS_PROG_MARK_UNSET`，
 * 此时 `program_folder` **被忽略**（这正是"未指定"与"显式设为 false"必须可区分的原因）；
 * `== STFS_PROGRAM_FOLDER_EXPLICIT` ⇒ `program_folder != 0` 取 `EXPLICIT_TRUE`、否则 `EXPLICIT_FALSE`；
 * 其余取值 ⇒ `STFS_ERR_INVALID_ARG` 且**不写** `*out_mark`（不猜测）。 */
stfs_status_t stfs_prog_mark_from_dir_create(uint32_t program_folder_set,
                                             uint32_t program_folder,
                                             uint32_t *out_mark);

/** 链式解析有效值：向上找**最近的显式标记**（**AC-90.2 / .3 / .4**）。
 *
 * 走到根仍无显式标记 ⇒ `*out_is_program = 0`（不是程序文件夹；**安全兜底、不猜**）。
 * 只读、无分配、无写操作。
 * 非法（`tree` / `out_is_program` 为 NULL、`nodes` 为 NULL、下标越界、父下标越界、
 * `struct_size` 不足、`mark` 取值非法、**成环或深度超限**）⇒ 负状态码且**不写** `out_is_program`。 */
stfs_status_t stfs_prog_mark_resolve(const stfs_prog_tree_t *tree, uint32_t index,
                                     uint32_t *out_is_program);

/** 该节点的**待失效主体**：恒为 `STFS_SUBJECT_PARENT_LOG_ENTRY`，
 * `a = folder_id`、`b = entry_index`（**AC-90.1**）。
 *
 * 本函数是"标记归属哪个主体"的**唯一实现点**：实现侧**不得**另造 `FOLDER_LOG` 主体。
 * `gen` 字段置 0 —— 世代由世代映射（包 `80`）填，本包不持有世代。 */
stfs_status_t stfs_prog_mark_subject_of(const stfs_prog_node_t *node, stfs_subject_t *out);

/** 设置**该层**的显式标记，并把**待失效主体**交给调用方（**AC-90.1 / .5**）。
 *
 * 只写这一个节点的 `mark`，**不触碰任何子项**（有效值靠读取时解析 ⇒ 改父立即生效）。
 * `out_subject` 可为 NULL（调用方只要改值）；非 NULL 时填 `stfs_prog_mark_subject_of` 的结果。 */
stfs_status_t stfs_prog_mark_set(stfs_prog_tree_t *tree, uint32_t index, uint32_t mark,
                                 stfs_subject_t *out_subject);

/* ------------------------------------------------------------------ */
/* 批 E4-补：`propagate` 所需的**子树枚举原语**（无策略）                */
/* ------------------------------------------------------------------ */
/*
 * 背景：`stfs.h:1681-1686` 的 `dir_set_program_folder(handle, is_program, propagate,
 * affected, affected_count)` 里 **`propagate` 是公开参数**，而实现侧
 * （`40-元数据引擎/dir.c:2485-2487`）此前一律 `STFS_ERR_NOT_SUPPORTED`。
 *
 * 为什么枚举原语归包 90：包 90 是"程序文件夹语义层"，"哪些节点属于某节点的子树"
 * 是**树模型**的事，不是元数据引擎的事（40 只持有 dirview，不该重建树语义）。
 * 本原语**只回答"受影响的是谁"**，不规定"传播要怎么写"——后者是策略，须由
 * 统筹/人类裁定（本包不发明语义，见 FREEZE 的"两处实现取舍"惯例）。
 *
 * 语义（逐条可判）：
 *   · `include_self` 非 0 ⇒ 把 `index` 自身的主体也写进 `out`（`affected` 通常要它）；
 *   · 顺序**确定**：按节点下标**升序**（同一棵树同一入参，输出逐字节可复现）；
 *   · 主体一律由 `stfs_prog_mark_subject_of()` 给出（**唯一实现点**，恒 `PARENT_LOG_ENTRY`）；
 *   · **容量不足 ⇒ `STFS_ERR_NO_SPACE` 且一个字都不写**，但 `*out_count` 回填**所需个数**
 *     （调用方据此扩容后重试；不截断、不半写）；
 *   · 防环/防深：向上追溯超过 `STFS_PROG_MARK_MAX_DEPTH` 跳即不再认为可达（不挂死）。
 */
stfs_status_t stfs_prog_mark_subtree_subjects(const stfs_prog_tree_t *tree, uint32_t index,
                                              uint32_t include_self, stfs_subject_t *out,
                                              uint32_t capacity, uint32_t *out_count);

/* ------------------------------------------------------------------ */
/* 批 W3：程序标记的**落盘侧**（父日志条目的 1 字节 `type` 字段）        */
/* ------------------------------------------------------------------ */
/*
 * 规格（开发包 §关键设计点 1："标记存在**父日志条目的『类型标记』字段**（1 字节，见 `50` 包）"；
 * 设计稿 §6.1 `:312`："程序文件夹作为文件夹级属性，**标记在父日志条目里**"）。
 *
 * 落盘侧 = "90 的三态标记 ↔ 包 50 的 `type` 字节"这一层映射。
 * **布局单一真源在包 50**：本包只**引用**它的常量（下面的编译期断言钉住同值域），
 * 不复制任何布局数字、不自己拼字节 —— 父日志条目的字节编码/解码归包 50 的
 * `stfs_journal_entry_encode()` / `stfs_journal_entry_decode()`（本包**不链接**它的实现）。
 *
 * 为什么必须三值：设计稿 §6.1 的"默认继承 + 可显式覆盖"要在**冷启动复读**之后仍然成立
 * ⇒ "未显式设置"必须与"显式设为非程序"在盘上**可区分**。50 的 `type` 合法域恰为
 * 未设置(0) / 普通(1) / 程序(2)，与本包三态**同值域**。
 */
STFS_STATIC_ASSERT(STFS_PROG_MARK_UNSET == (uint32_t)STFS_JOURNAL_ENTRY_TYPE_UNSET,
                   "AC-90.1~.5 落盘侧：『未设置』必须与包 50 的 type 0 同值");
STFS_STATIC_ASSERT(STFS_PROG_MARK_EXPLICIT_FALSE == (uint32_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL,
                   "AC-90.1~.5 落盘侧：『显式非程序』必须与包 50 的 type 1 同值");
STFS_STATIC_ASSERT(STFS_PROG_MARK_EXPLICIT_TRUE == (uint32_t)STFS_JOURNAL_ENTRY_TYPE_PROGRAM,
                   "AC-90.1~.5 落盘侧：『显式程序』必须与包 50 的 type 2 同值");

/* 三态标记 → `type` 字节的映射（`stfs_prog_mark_entry_type()`）**不在本公开头**（2026-11-13 表面收窄）：
 * 它的唯一合法消费者在 90 **下方**（包 40 写 `type` 字节，但 §1.1 依赖只允许向上 ⇒ 40 不得 include 本头），
 * 或需要 05 传参（`stfs_meta_dir_create()` 只收 `program_folder_set` / `program_folder`，**没有**三态→字节的通道）
 * ⇒ 库内库外都无合法调用者。声明已挪进包内 SPI `stfs_progdetect_internal.h`。
 * 判据：`verify/header_surface.py` 的 `*_internal.h` 不计入公开面（Lead 2026-11-13 裁定 A）。
 * 三态取值域与包 50 的 `type` 同值域这条**契约**仍由上面的三条编译期断言钉在本头（契约公开、实现内聚）。 */

#ifdef __cplusplus
}
#endif

#endif /* STFS_PROGDETECT_H_INCLUDED */
