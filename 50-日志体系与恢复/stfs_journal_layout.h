/*
 * stfs_journal_layout.h — StFS 开发包 50（日志体系与恢复）磁盘格式头
 * ============================================================================
 *
 * 归属：开发包 `50-日志体系与恢复`（`StFS开发包/50-日志体系与恢复/开发包.md`）。
 *
 * 地位（与包 20 / 30 / 40 / 70 / 90 的分工）：
 *   - `stfs.h`（API 仓）是对外 C ABI 的单一事实源，本文件**不重复**其任何定义；
 *   - 分区级固定偏移（总账区 / 事件区 / 引导表 / 副总账）与总账 v1 前缀归包 20 的
 *     `stfs_disk_layout.h`，本文件**只引用、不复制**；
 *   - 簇宽与"簇头 8 B 归存储层、载荷归上层"（`INV-4`）归包 30，本文件只引用其常量；
 *   - **本文件定义**：日志区头记录（自验证标识 + 条目区边界）、**父日志条目**（15 B）。
 *   - **本文件不定义**：目录项布局（`70`/`90` 的载荷语义）、元数据对象与指针（`40`）。
 *     50 只**定位与校验**，不解释载荷——三包各写各的字节，互不解释对方。
 *
 * 术语纪律（`10-公共约定` §1，本包最容易搞混的一条）：
 *   `STFS_SAFEPATH_MAX_DEPTH = 16` 是**契约层**的调用/结构深度；**数据层固定 3 层**
 *   （顶层 / 中间层 / 底层）。本文件里的 `layer` 字段一律指**数据层**；契约层深度不在
 *   本包另立常量（直接用 `STFS_SAFEPATH_MAX_DEPTH`），两者绝不互相换算。
 *
 * 日志区布局（v1；簇号相对卷的数据区，簇大小由卷几何给出）：
 *
 *   日志区起始簇 C0（`INV-10`：一切偏移按簇对齐）
 *   ┌──────────────────────────────────────────────────────────────┐
 *   │ 簇 C0 载荷（= 头记录，4 KiB 簇时 4088 B）                     │
 *   │   [0,80)      头前缀（自验证标识 + 边界 + 世代 + …）           │
 *   │   [80,128)    保留间隙（**尾部追加专用**，v1 全 0，受 CRC 覆盖）│
 *   │   [128,…)     条目区**头段**：父日志条目数组（每条 15 B）        │
 *   │   [head_bytes−4, head_bytes)  CRC32C 尾（覆盖 [0, head_bytes−4)）│
 *   ├──────────────────────────────────────────────────────────────┤
 *   │ 簇 C0+1 … C0+entry_area_clusters−1   条目区**溢出段**（满了才用）│
 *   ├──────────────────────────────────────────────────────────────┤
 *   │ 簇 C0+data_cluster …                数据区（`70`/`90` 的目录项载荷）│
 *   └──────────────────────────────────────────────────────────────┘
 *
 * 为什么**条目区的头段就在头簇里**（本包的关键布局决策，实现理由）：
 *   设计稿 §3.2 要求"恢复时从根逐层向下，每层读一个头簇即可定位跳转"。
 *   若父条目另处一簇，则定位一层就要读两簇（父头 + 父条目），"每层一读"不成立，
 *   `AC-50.1` 的 `读次数 ≤ 层数 + 常数` 也随之落空。故：**日志区第 0 簇同时是头簇
 *   与条目区的头段**——读一簇即同时拿到"本文件夹身份"与"指向下一层的条目"，
 *   于是定位深度 d 的文件夹恰好 d+1 次簇读（根自身 1 次 + 每条边 1 次）。
 *   只有条目数超出头簇内联容量（4 KiB 簇时 263 条）时，才去读溢出簇（该层 +1 读，
 *   见 `stfs_journal_entry_read()` 的读计数契约）。
 *
 * 校验分层（三处各有其职，不重复也不留盲区）：
 *   ① 簇头 CRC32C（8 B 头里的 4 B）——包 30 的职责，覆盖整簇载荷，`INV-4` 下本包不碰；
 *   ② 头记录 CRC32C（本文件的尾部 4 B）——覆盖**整个头记录**（含保留间隙与未用条目槽），
 *      使头簇**不依赖任何其它结构**即可验证自身身份与版本（`AC-50.2` 逐字节翻转）；
 *   ③ 条目校验字节（父日志条目第 15 字节）——1 B 快速筛，覆盖该条目前 14 B。
 *   ②与③都**不替代**①：即使①②都过了，③仍能挡住"载荷被换过但 CRC 被重算"的
 *   局部篡改痕迹；反之③只有 8 位、绝不单独承重（`AC-50.3` 的语义正在于此——
 *   父日志条目是**自带校验的独立结构**，不是通用索引条目）。
 *
 * 单位与端序：与包 20/30/40 一致——簇号 = 簇（`uint32`），长度按簇；全部小端；
 *   v1 只支持小端宿主（大端明确 `STFS_ERR_NOT_SUPPORTED`，绝不静默错读）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_JOURNAL_LAYOUT_H
#define STFS_JOURNAL_LAYOUT_H

#include "stfs.h"
#include "safepath.h"           /* 包 20：stfs_sp_crc32c（CRC32C 的唯一实现点） */
#include "stfs_storage_layout.h" /* 包 30：簇头字节数、簇大小档位 */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 格式版本与魔数
 * ========================================================================== */

/**
 * 本包定义的磁盘格式版本。
 *
 * v1 = 初版（头记录 + 父日志条目 + 条目区/数据区边界）。
 * 与包 20 的 `STFS_DISK_FORMAT_VERSION`、包 30 的 `STFS_STORAGE_FORMAT_VERSION`、
 * 包 40 的 `STFS_META_FORMAT_VERSION` 同属"盘上格式家族"，**各自独立演进**。
 */
#define STFS_JOURNAL_FORMAT_VERSION 1u

/** 日志区头记录魔数 `"NXFJ"`（小端 0x4A46584E）。 */
#define STFS_JOURNAL_HEAD_MAGIC 0x4A46584Eu

/* ==========================================================================
 * 2. 头记录（日志区第 0 簇的载荷；自验证、自描述、只允许尾部追加）
 * ========================================================================== */

/** 头记录**固定前缀**字节数（v1 = 80；尾部追加只允许在这之后长，见 `prefix_bytes`）。 */
#define STFS_JOURNAL_HEAD_PREFIX_BYTES 80u

/**
 * 条目区在**头记录内**的起始偏移（v1 = 128）。
 *
 * `[STFS_JOURNAL_HEAD_PREFIX_BYTES, STFS_JOURNAL_ENTRY_AREA_OFFSET)` 是**保留间隙**：
 * 专供后续版本在尾部追加字段（追加后 `prefix_bytes` 变大、`entry_area_off` 随之后移），
 * v1 下必须为 0 且**受头记录 CRC 覆盖**（"含保留字节"正是 `AC-50.2` 的口径）。
 */
#define STFS_JOURNAL_ENTRY_AREA_OFFSET 128u

/** 头记录 CRC32C 尾的字节数（CRC 存放在头记录最后 4 字节）。 */
#define STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES 4u

/* ==========================================================================
 * 3. 父日志条目（15 B）与通用索引条目（12 B）——**两个结构，不得合并**
 * ========================================================================== */

/**
 * 父日志条目宽度：**15 B**（8 + **4** + 1 + 1 + 1；B9 宽化，见下）。
 *
 * ⚠️ **与外部设计稿 §3.4 的差异（如实登记）**：设计稿表体写的是
 * "8 + **2** + 1 + 1 + 1 = 13 B"。B9 把 `length_clusters` 由 u16 宽化为 u32 ⇒ 宽度 15 B。
 * 理由是**同一件事在两处用了不同宽度**：本条目的 `length_clusters`（u16，最多 65535 簇）
 * 与子日志区自己头前缀里的 `log_clusters`（u32）指向同一个量。日志区一旦 > 65535 簇，
 * 子侧记得下、父侧**记得下但记不全**（只能记低 16 位）⇒ 父条目与子区自述**悄悄不一致**，
 * 而结构链是冷启动复读的唯一入口（`AC-50.4` 靠父条目长度 == 子区自述长度做交叉校验）。
 * 宽化后两者同宽，这条不一致从"静默错认"变成**不可表达**。
 *
 * 宽度变化的**口径**（单一格式，无兼容分支）：头前缀里的 `entry_stride` 是**自描述**字段，
 * 读侧按它解释条目宽度；本包只认"恰等于本常量的 stride"，其余一律按**腐败数据**拒绝
 * （`STFS_ERR_CORRUPT`，见 `journal_layout.c` 的头解析）——**不**返回"不认识(旧宽度)"
 * 这种结论，因为设计裁定「旧格式不存在」：任何非本格式的字节都只是坏数据。
 * **不**按版本号做行为分叉（`format_version` 保持 1）。
 *
 * 与 `10-公共约定` §3 的"索引条目宽度 **12 B**"（8 + 2 + 1 + 1）**不是同一结构**：
 * 父日志条目多一个**类型标记**（普通 / 程序），且它是**日志树的结构链接**
 * （指向子日志区），通用索引条目是"起始簇 + 长度 + 状态 + 校验"的通用映射。
 * 两者**都要实现、不得合并**——合并会静默丢掉类型标记或校验之一。
 */
#define STFS_JOURNAL_PARENT_ENTRY_BYTES 15u

/** 通用索引条目宽度：**12 B**（`10-公共约定` §3）。本包只为"两条断言并存"保留形状。 */
#define STFS_JOURNAL_INDEX_ENTRY_BYTES 12u

/* 父日志条目的 `state` 取值（设计稿 §3.4："正常 / 迁移中 / 待回收 / 待变更"）。 */
#define STFS_JOURNAL_ENTRY_STATE_NORMAL           0u /* 正常 */
#define STFS_JOURNAL_ENTRY_STATE_MIGRATING        1u /* 迁移中（扩展区/搬家途中） */
#define STFS_JOURNAL_ENTRY_STATE_RECLAIM_PENDING  2u /* 待回收（子树已删，等回收） */
/** 待变更：延迟升层的载体（开发包 §4）。**它是合法状态且不消耗空间**。 */
#define STFS_JOURNAL_ENTRY_STATE_PENDING_CHANGE   3u

/*
 * 父日志条目的 `type` 取值（设计稿 §3.4 第 4 行"类型标记：普通 / 程序"；
 * 设计稿 §6.1"程序文件夹下的子文件夹默认继承，可显式覆盖"）。
 *
 * **三值域**（W3 落盘接线）：设计稿 §6.1 的"默认继承 + 可显式覆盖"要求在盘上把
 * "未显式设置"与"显式设为非程序"分开——否则"改父标记后未显式覆盖的子项立即跟随"
 * （`AC-90.3`）与"显式覆盖的子项不跟随"（`AC-90.4`）在**冷启动复读**后无法区分。
 * 90 的三态标记（`STFS_PROG_MARK_*`）与本值域**同值域**，90 侧以编译期断言钉住对齐。
 *
 * `0 = 未设置`是**安全缺省**：头簇里未用条目槽是零填充，读出来就是"未设置"（继承），
 * 而不是"显式普通"。
 */
#define STFS_JOURNAL_ENTRY_TYPE_UNSET   0u /* 未显式设置 ⇒ 向上继承最近的显式标记 */
#define STFS_JOURNAL_ENTRY_TYPE_NORMAL  1u /* 显式"不是程序文件夹" */
#define STFS_JOURNAL_ENTRY_TYPE_PROGRAM 2u /* 显式"是程序文件夹" */

/*
 * ── B10 追加：`type` 的**第二族**「载荷链接条目」（add-only，值 3）──────────
 *
 * 上面三值是**标记族**（父条目描述"这个子文件夹是不是程序文件夹"）。B10 要在同一条
 * 15 B 父条目里再承载一类**非树边**信息——由**归属层**（70 分配/脚印、40 元数据意图、
 * 90 标记层）自定语义的"载荷链接"：
 *
 * · 本包**只认结构**：`value` → `child_cluster` 槽（u64），`tag` → `length_clusters` 槽（u32），
 *   `state` 恒 `NORMAL`，`type` = 本值；两个槽都非 0（0 = "无对象"哨兵，与既有解码规则同源）；
 * · 本包**不解释载荷**（INV-4）：`tag` 的取值域归归属层，本包只回读两个槽的原值；
 * · **步长仍是 15 B，绝不动 `entry_stride`**：要承载更多信息就用**多条目链**
 *   （链序 = 追加序 = 槽位单调，见 `stfs_journal_payload_link_append_chain()`）；
 * · 它**不是树边**：遍历/直寻/一致性检查一律不下探，否则会把**值槽**当子日志区簇号去读。
 *   判据的唯一实现点是 `stfs_journal_entry_is_tree_edge()`。
 *
 * 为什么不复用 `UNSET`(0)：头簇未用槽是零填充，拿 0 当"载荷"会让**未用槽**被读成一条链接
 * （假数据）；新值不参与任何"继承"语义，因此也不改 `AC-90.3`/`AC-90.4` 的口径。
 */
#define STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK 3u /* 非树边：载荷链接条目（语义归归属层） */

/**
 * 父日志条目 `length_clusters` 的**上界**：该字段是 **u32** ⇒ 一段日志区最多 **4294967295** 簇。
 *
 * B9 之前它是 16 位（上界 65535 簇）——那是**下一个天花板**（4 KiB 簇 ⇒ 256 MiB）：子日志区
 * 自述的 `log_clusters` 是 u32，父条目却只能用 u16 记它，超过 65535 簇就只能记低 16 位
 * ⇒ 父条目与子区自述**静默不一致**。宽化后两侧同宽，天花板随之取消（该常量现在是
 * "u32 的上界"，仍单列成常量：包 `90` 的 `AC-90.12` 落盘接线要判"这段区记得下吗"，
 * 引用本常量而不是自己写一个字面量，`10-公共约定` §14.4）。
 */
#define STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS 4294967295u

/**
 * 日志区之间的最小隔离带（**1 簇**）。
 *
 * 出处是 `10-公共约定` §3 策略参数表的"日志区隔离带：子文件夹日志区之间 ≥ 1 簇"，
 * 与设计稿 §3.5/§11.1 的"日志区之间预留 ≥1 簇隔离带"是同一条。
 * 本常量是这条规则的**唯一实现点**：`journal_alloc.c` 用它校验请求，
 * 测试侧独立复算时按 1 簇硬编码（测试就该抓常量漂移，见 §14.4 登记表）。
 */
#define STFS_JOURNAL_ISOLATION_MIN_CLUSTERS 1u

/* 数据层（**不是**契约层深度；见文件头术语纪律）。 */
#define STFS_JOURNAL_LAYER_TOP    0u /* 顶层（根层）：只记当前状态 */
#define STFS_JOURNAL_LAYER_MIDDLE 1u /* 中间层：文件夹级操作 + 摘要 */
#define STFS_JOURNAL_LAYER_BOTTOM 2u /* 底层：完整文件级事务 */
#define STFS_JOURNAL_LAYER_COUNT  3u /* 数据层固定 3 层（与 STFS_SAFEPATH_MAX_DEPTH 无关） */

/*
 * 1 字节打包：盘上记录的**字段偏移**必须与编译器无关。
 *
 * 与包 30 的簇头不同，父日志条目**不跨 ABI 边界**（它只在磁盘上、只由本包解释），
 * 因此不受 `10-公共约定` §8 的 `STFS_ALIGN8` 约束；反过来，若给它 `STFS_ALIGN8`，
 * 自然对齐下 sizeof 会变成 16（尾部补齐），与本包的 15 B 直接矛盾，
 * 而且"校验字节在第 15 字节"这条会被编译器悄悄改掉——那才是真正的跨平台风险。
 */
#if defined(_MSC_VER)
#  define STFS_JOURNAL_PACK_BEGIN _Pragma("pack(push, 1)")
#  define STFS_JOURNAL_PACK_END   _Pragma("pack(pop)")
#else
#  define STFS_JOURNAL_PACK_BEGIN
#  define STFS_JOURNAL_PACK_END
#endif
#if defined(__GNUC__) || defined(__clang__)
#  define STFS_JOURNAL_PACKED __attribute__((packed))
#else
#  define STFS_JOURNAL_PACKED
#endif

/**
 * 父日志条目（**盘上结构 = 内存结构**，正好 15 B，小端）。
 *
 * 它是日志树的**结构链接**：`child_cluster` 给出子文件夹日志区的**物理起始簇**
 * （设计稿 §3.2"父文件夹日志记录子文件夹的物理偏移"，`INV-10` 按簇对齐）。
 */
STFS_JOURNAL_PACK_BEGIN
typedef struct stfs_journal_parent_entry {
    stfs_cluster_t child_cluster; /* +0 子文件夹日志区起始**簇号**（INV-10 按簇对齐；B7 宽化 u32→u64） */
    uint32_t length_clusters; /* +8 日志区大小（簇；≥ 1；B9 宽化 u16→u32，与子区 log_clusters 同宽） */
    uint8_t  state;           /* +12 STFS_JOURNAL_ENTRY_STATE_* */
    uint8_t  type;            /* +13 STFS_JOURNAL_ENTRY_TYPE_*（本条与 12 B 结构的唯一差别）*/
    uint8_t  check;           /* +14 条目校验 = CRC32C(前 14 B) 的低 8 位 */
} STFS_JOURNAL_PACKED stfs_journal_parent_entry_t;
STFS_JOURNAL_PACK_END

/**
 * 通用索引条目（`10-公共约定` §3 的形状：8 B 簇号 + 2 B 长度 + 1 B 状态 + 1 B 校验）。
 *
 * ⚠️ **这不是本包的数据结构，本包也绝不使用它**。它在此处只为一件事存在：
 * 让 `AC-50.3` 的"父日志条目 = 15 B"与"通用索引条目 = 12 B"**两条断言在同一头文件里
 * 并存**——并存本身就证明两者没有被合并成一个。真正的使用者（分配/映射侧）应以其
 * 所有者包的定义为准，不要引用本类型。
 */
STFS_JOURNAL_PACK_BEGIN
typedef struct stfs_journal_index_entry {
    stfs_cluster_t cluster; /* +0 簇号（INV-10 按簇对齐；B7 宽化 u32→u64） */
    uint16_t length;  /* +8 长度（簇） */
    uint8_t  state;   /* +10 状态 */
    uint8_t  check;   /* +11 校验 */
} STFS_JOURNAL_PACKED stfs_journal_index_entry_t; /* B7：1 字节打包收口到正好 12 B（u64 首字段自然对齐会变 16）*/
STFS_JOURNAL_PACK_END

/**
 * ── B10 追加：**载荷链接**的双槽视图（本包只给形状，不给语义）────────────────
 *
 * 它与 `stfs_journal_parent_entry_t` 的映射是固定的：`value` → `child_cluster` 槽（u64）、
 * `tag` → `length_clusters` 槽（u32）、`state` 恒 `NORMAL`、`type` = `..._TYPE_PAYLOAD_LINK`。
 *
 * **它本身不落盘**（落盘的是 15 B 父条目），所以不受 §5 的 15 B 断言约束：本结构只为
 * "追加/回读一条链接"提供不带 `state`/`type` 两个**本包自有字段**的干净入参——让上层去填
 * 那两个字段就等于多了一个可以塞错的地方（例如把链接标成 `MIGRATING`，重放会按"迁移中"办它）。
 *
 * 两个槽都不得为 0（0 = "无对象"哨兵）。`tag` 的取值域**归归属层**，本包不设枚举、不按值分派。
 */
typedef struct stfs_journal_payload_link {
    uint64_t value; /* 值槽 → 父条目 child_cluster（本包不解释） */
    uint32_t tag;   /* 标签槽 → 父条目 length_clusters（本包不解释，但必须非 0） */
} stfs_journal_payload_link_t;

/**
 * 一次追加的载荷链接**条目数上界**。
 *
 * 链本身就是"多条目"，所以这不是容量（容量仍由日志区大小决定），只是**误用护栏**：
 * 一次忘传 `count` 不该变成一次巨大的栈拷贝。超界 ⇒ `STFS_ERR_INVALID_ARG`（动盘之前）。
 */
#define STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES 8u

/**
 * 头记录前缀（v1 = 80 B，落在头记录 `[0, 80)`）。
 *
 * 它是"自验证标识"的落法：文件夹身份（`folder_id` / `parent_folder_id` / `parent_slot`）、
 * 格式版本、条目区边界、数据区边界、世代号全在里面，**不依赖任何其它结构**。
 * 布局一经冻结只能靠 `format_version` + 尾部追加（`prefix_bytes` 自描述增长）。
 */
typedef struct stfs_journal_head_prefix {
    uint32_t magic;                /* +0  STFS_JOURNAL_HEAD_MAGIC */
    uint16_t format_version;       /* +4  STFS_JOURNAL_FORMAT_VERSION */
    uint16_t prefix_bytes;         /* +6  本前缀字节数（≥ 80；尾部追加后变大） */
    uint32_t folder_id;            /* +8  本日志区所属文件夹 ID（自验证标识的主体） */
    uint32_t parent_folder_id;     /* +12 父文件夹 ID（0 = 根）；供结构链自校验 */
    uint32_t parent_slot;          /* +16 本日志区在**父条目区**中的槽位下标 */
    uint32_t log_clusters;         /* +20 本日志区总簇数（含头簇；≥ 1） */
    uint32_t entry_area_off;       /* +24 条目区在头记录内的起始偏移（≥ 128） */
    uint32_t entry_stride;         /* +28 父日志条目宽度（v1 = 15；≠ 本常量 ⇒ CORRUPT，不按宽度分叉） */
    uint32_t entry_capacity;       /* +32 条目总容量（头簇内联 + 溢出段） */
    uint32_t entry_count;          /* +36 已用条目数（≤ entry_capacity） */
    uint32_t entry_area_clusters;  /* +40 条目区占用簇数（= 1 + 溢出簇数；≥ 1） */
    uint32_t data_cluster;         /* +44 数据区起始（**日志区内簇偏移**；≥ entry_area_clusters）*/
    uint32_t data_clusters;        /* +48 数据区簇数 */
    uint32_t layer;                /* +52 STFS_JOURNAL_LAYER_*（数据层，不是契约层深度） */
    uint32_t flags;                /* +56 保留位（v1 必须为 0；读取时忽略未知位） */
    uint32_t head_bytes;           /* +60 本头记录字节数（= 簇载荷字节数；CRC 位置的权威） */
    uint64_t generation;           /* +64 本日志区世代号（0 非法；首建即 1） */
    uint32_t reserved1;            /* +72 保留（v1 = 0；尾部追加用） */
    uint32_t reserved2;            /* +76 保留（v1 = 0；尾部追加用） */
} STFS_ALIGN8 stfs_journal_head_prefix_t;

/* ==========================================================================
 * 4. 容量与边界的唯一推导（**规则的唯一实现点在本文件**）
 *
 * 由 `entry_area_off` / `entry_stride` / `head_bytes` 推出的三个量，全包只此一处：
 *   · 头簇**内联**条目容量；
 *   · 溢出簇的**每簇**条目容量；
 *   · 条目区簇数（1 + 溢出簇数）。
 * 70/90 若需要这些量，只调用本文件的 inline 或包 50 的接口，**不要自己再算一遍**
 * （`10-公共约定` §14.4：一条规则只有一个实现点）。
 * ========================================================================== */

/*
 * 规则本体写成**宏**（而非只用 static inline）：C11 的静态断言只吃整数常量表达式，
 * 而函数调用（即便被内联）不满足，`STFS_STATIC_ASSERT` 会当场拒绝。
 * 下面三个 inline 是同一规则的薄包装，供运行期调用——规则仍然只有一处文字。
 *
 * ⚠️ 内联容量**必须扣掉 CRC 尾**：条目区若一路铺到头记录末尾，最后一条会压在
 * [head_bytes−4−k, head_bytes−4) 里、与 CRC 尾 [head_bytes−4, head_bytes) 重叠。
 * 这条 off-by-one 是 9 B 条目宽度时代自查抓到的真缺陷（见 README §六 R-1）；旧 13 B 宽度下
 * 扣与不扣都取整到 304、看不出差别，但规则本身必须留在宏里——宽度一旦变化（或条目区
 * 偏移调整）两者立刻分岔（B9 宽化到 15 B 后就分岔了：263 与 264），故用静态断言钉住默认档的数字。
 */
#define STFS_JOURNAL_INLINE_CAPACITY(head_bytes, entry_area_off, entry_stride)   \
    ((((head_bytes) >                                                            \
       ((entry_area_off) + STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES)) &&              \
      ((entry_stride) != 0u))                                                    \
         ? (((head_bytes) - (entry_area_off) - STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES) / \
            (entry_stride))                                                      \
         : 0u)

#define STFS_JOURNAL_ENTRIES_PER_CLUSTER(head_bytes, entry_stride)               \
    (((entry_stride) == 0u) ? 0u : ((head_bytes) / (entry_stride)))

#define STFS_JOURNAL_HEAD_CRC_BYTES(head_bytes)                                  \
    (((head_bytes) > STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES)                        \
         ? ((head_bytes) - STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES)                  \
         : 0u)

/** 头簇内联条目容量（向下取整）。 */
static inline uint32_t stfs_journal_inline_capacity(uint32_t head_bytes,
                                                    uint32_t entry_area_off,
                                                    uint32_t entry_stride)
{
    return (uint32_t)STFS_JOURNAL_INLINE_CAPACITY(head_bytes, entry_area_off,
                                                  entry_stride);
}

/** 溢出簇的每簇条目容量（溢出簇载荷整体作条目数组，无头前缀）。 */
static inline uint32_t stfs_journal_entries_per_cluster(uint32_t head_bytes,
                                                        uint32_t entry_stride)
{
    return (uint32_t)STFS_JOURNAL_ENTRIES_PER_CLUSTER(head_bytes, entry_stride);
}

/** 头记录 CRC32C 覆盖的字节数（= head_bytes − 尾部 4 B）。 */
static inline uint32_t stfs_journal_head_crc_bytes(uint32_t head_bytes)
{
    return (uint32_t)STFS_JOURNAL_HEAD_CRC_BYTES(head_bytes);
}

/**
 * 头记录尾部 CRC32C（**覆盖整个头记录**，即 `[0, head_bytes − 4)`）。
 *
 * 末尾 4 字节自身不计入——这是"CRC 覆盖自己"这一自指问题的标准处置（包 20/30/40
 * 的做法都是"CRC 字段不入覆盖范围"）。保留间隙与未用条目槽都在 `[0, head_bytes−4)` 内，
 * 因此**逐字节翻转一律可检出**（含保留字节），这正是 `AC-50.2` 的口径。
 */
static inline uint32_t stfs_journal_head_crc(const uint8_t *head, uint32_t head_bytes)
{
    return stfs_sp_crc32c(head, (size_t)stfs_journal_head_crc_bytes(head_bytes));
}

/**
 * 父日志条目的**校验字节** = CRC32C(条目前 12 B) 的低 8 位。
 *
 * 为什么是"复用 CRC32C 后截断"而不是另立一个和/异或：CRC32C 的实现点只有一个
 * （包 20 的 `stfs_sp_crc32c()`，其软/硬件两条路径已由 `AC-20.13` 交叉验证过），
 * 另立第二个多项式就是漂移的温床（`10-公共约定` §14.4）。
 * 1 字节只有 8 位，**不单独承重**：真正的主力是头记录 CRC 与包 30 的簇头 CRC。
 */
static inline uint8_t stfs_journal_entry_check(const uint8_t *entry8)
{
    return (uint8_t)(stfs_sp_crc32c(entry8, (size_t)(STFS_JOURNAL_PARENT_ENTRY_BYTES - 1u)) &
                     0xFFu);
}

/**
 * 父日志条目的 `type` 字段是否落在**合法取值域**内（该域的唯一实现点）。
 *
 * 为什么单列一个函数：`type` 的合法域有三处会问到它——本包的解码校验、包 `90` 的
 * "标记 → 类型字节"落盘映射、包 `80` 的"偏移与类型标记同簇"断言。散着各写一遍就是
 * 漂移的温床（`10-公共约定` §14.4：一条规则只有一个实现点）。
 *
 * 合法域（B10 后）= **标记族三值** + **载荷链接一值**：
 * 未设置(0) / 普通(1) / 程序(2) / 载荷链接(3)；其余一律非法（**不猜测**）。
 * 0/1/2 的编号是格式的一部分（下方 §5 的编译期断言钉住它），B10 **只追加**值 3，
 * 一个旧值也不挪位——否则旧盘上的标记会被新代码读成另一件事。
 */
static inline int stfs_journal_entry_type_valid(uint8_t type)
{
    return (type <= (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK) ? 1 : 0;
}

/**
 * 该类型的条目**是不是树边**（遍历/直寻/一致性检查要不要顺着 `child_cluster` 下探）。
 *
 * 这是"哪些条目构成日志树"这条规则的**唯一实现点**：只有标记族（0/1/2）的
 * `child_cluster` 是子日志区簇号；载荷链接（3）的同一个槽是**值槽**，顺着它下探就是
 * 把任意值当簇号去读——那正是"猜"，而且会把它读成"悬空引用"制造假红。
 */
static inline int stfs_journal_entry_is_tree_edge(uint8_t type)
{
    return (type <= (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PROGRAM) ? 1 : 0;
}

/* ==========================================================================
 * 5. 布局静态锁定（sizeof / 字段偏移漂移一律编译期失败）
 * ========================================================================== */

/* —— 两条"并存"断言：父日志条目 15 B 与通用索引条目 12 B —— */
STFS_STATIC_ASSERT(sizeof(stfs_journal_parent_entry_t) == STFS_JOURNAL_PARENT_ENTRY_BYTES,
                   "父日志条目必须锚定 STFS_JOURNAL_PARENT_ENTRY_BYTES");
STFS_STATIC_ASSERT(sizeof(stfs_journal_parent_entry_t) == 15,
                   "父日志条目必须为 15 字节（8+4+1+1+1；B9 宽化 u16→u32，见头部差异登记）");
STFS_STATIC_ASSERT(STFS_JOURNAL_PARENT_ENTRY_BYTES == 15,
                   "父日志条目字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(sizeof(((stfs_journal_parent_entry_t *)0)->length_clusters) == 4,
                   "length_clusters 必须与子区 log_clusters 同宽（u32）——B9 的宽化判据");
STFS_STATIC_ASSERT(sizeof(((stfs_journal_parent_entry_t *)0)->length_clusters) ==
                       sizeof(((stfs_journal_head_prefix_t *)0)->log_clusters),
                   "父条目长度与子区自述长度必须同宽（否则大区只能记低 16 位）");
STFS_STATIC_ASSERT(sizeof(stfs_journal_index_entry_t) == STFS_JOURNAL_INDEX_ENTRY_BYTES,
                   "通用索引条目必须锚定 STFS_JOURNAL_INDEX_ENTRY_BYTES");
STFS_STATIC_ASSERT(sizeof(stfs_journal_index_entry_t) == 12,
                   "通用索引条目必须为 12 字节（10-公共约定 §3）");
STFS_STATIC_ASSERT(STFS_JOURNAL_INDEX_ENTRY_BYTES == 12,
                   "通用索引条目字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(STFS_JOURNAL_PARENT_ENTRY_BYTES != STFS_JOURNAL_INDEX_ENTRY_BYTES,
                   "父日志条目与通用索引条目**不是**同一结构，不得合并");

/* 父日志条目的字段偏移（错一个字节 = 整棵日志树错位） */
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, child_cluster) == 0,
                   "父日志条目 child_cluster 偏移必须为 0");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, length_clusters) == 8,
                   "父日志条目 length_clusters 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, state) == 12,
                   "父日志条目 state 偏移必须为 12（B9：长度字段占 +8..+11）");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, type) == 13,
                   "父日志条目 type 偏移必须为 13（12 B 结构没有这一格）");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, check) == 14,
                   "父日志条目 check 偏移必须为 14（第 15 字节）");
STFS_STATIC_ASSERT(STFS_JOURNAL_PARENT_ENTRY_BYTES - STFS_JOURNAL_INDEX_ENTRY_BYTES == 3u,
                   "父条目比索引条目多的就是『长度多 2 B + 类型标记 1 B』（B9 后 = 3）");

/* 载荷链接的两个槽必须与父条目里被复用的那两格**同宽**（否则链上会静默截断） */
STFS_STATIC_ASSERT(sizeof(((stfs_journal_payload_link_t *)0)->value) ==
                       sizeof(((stfs_journal_parent_entry_t *)0)->child_cluster),
                   "载荷链接的值槽必须与父条目 child_cluster 同宽（u64）");
STFS_STATIC_ASSERT(sizeof(((stfs_journal_payload_link_t *)0)->tag) ==
                       sizeof(((stfs_journal_parent_entry_t *)0)->length_clusters),
                   "载荷链接的标签槽必须与父条目 length_clusters 同宽（u32）");

/*
 * `type` 的**合法取值域**（三值）也是格式的一部分：值漂移即格式漂移。
 * 用整数常量表达式写（`STFS_STATIC_ASSERT` 不吃函数调用，见 §4 的同一教训）。
 */
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_TYPE_UNSET == 0u,
                   "type 的 0 值必须是『未设置』：头簇未用条目槽零填充，读出即『未设置』");
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_TYPE_NORMAL == 1u &&
                   STFS_JOURNAL_ENTRY_TYPE_PROGRAM == 2u,
                   "type 合法域必须是 0/1/2 三值（未设置 / 普通 / 程序）");
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_TYPE_NORMAL != STFS_JOURNAL_ENTRY_TYPE_PROGRAM,
                   "『普通』与『程序』必须可区分（否则继承与显式覆盖无法区分）");
/*
 * B10 追加：值 3 的**编号**同样是格式的一部分（值漂移即格式漂移），且**只追加**。
 * 上面那条「0/1/2」断言钉的是**标记族**的编号，B10 一个字都不动它。
 */
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK == 3u,
                   "载荷链接条目必须是值 3（B10 追加；旧值 0/1/2 一律不挪位）");
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK != STFS_JOURNAL_ENTRY_TYPE_PROGRAM &&
                   STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK != STFS_JOURNAL_ENTRY_TYPE_NORMAL &&
                   STFS_JOURNAL_ENTRY_TYPE_PAYLOAD_LINK != STFS_JOURNAL_ENTRY_TYPE_UNSET,
                   "载荷链接必须与三个标记值都可区分（否则遍历会把值槽当子日志区簇号）");

/* 通用索引条目的字段偏移（与 10-公共约定 §3 逐项对应） */
STFS_STATIC_ASSERT(offsetof(stfs_journal_index_entry_t, cluster) == 0,
                   "通用索引条目 cluster 偏移必须为 0");
STFS_STATIC_ASSERT(offsetof(stfs_journal_index_entry_t, length) == 8,
                   "通用索引条目 length 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_journal_index_entry_t, state) == 10,
                   "通用索引条目 state 偏移必须为 10");
STFS_STATIC_ASSERT(offsetof(stfs_journal_index_entry_t, check) == 11,
                   "通用索引条目 check 偏移必须为 11（第 12 字节）");

/* 头前缀：尺寸与关键偏移 */
STFS_STATIC_ASSERT(sizeof(stfs_journal_head_prefix_t) == STFS_JOURNAL_HEAD_PREFIX_BYTES,
                   "头前缀必须锚定 STFS_JOURNAL_HEAD_PREFIX_BYTES");
STFS_STATIC_ASSERT(sizeof(stfs_journal_head_prefix_t) == 80,
                   "头前缀必须为 80 字节");
STFS_STATIC_ASSERT(STFS_JOURNAL_HEAD_PREFIX_BYTES == 80,
                   "头前缀字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(offsetof(stfs_journal_head_prefix_t, folder_id) == 8,
                   "头前缀 folder_id 偏移必须为 8（自验证标识锚点）");
STFS_STATIC_ASSERT(offsetof(stfs_journal_head_prefix_t, entry_area_off) == 24,
                   "头前缀 entry_area_off 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_journal_head_prefix_t, entry_stride) == 28,
                   "头前缀 entry_stride 偏移必须为 28");
STFS_STATIC_ASSERT(offsetof(stfs_journal_head_prefix_t, generation) == 64,
                   "头前缀 generation 偏移必须为 64");
STFS_STATIC_ASSERT(offsetof(stfs_journal_head_prefix_t, head_bytes) == 60,
                   "头前缀 head_bytes 偏移必须为 60");

/* 常量之间的一致性（防两处各写一个字面量而漂移） */
STFS_STATIC_ASSERT(STFS_JOURNAL_ENTRY_AREA_OFFSET == 128,
                   "条目区起始偏移常量必须与 README 一致");
STFS_STATIC_ASSERT(STFS_JOURNAL_HEAD_PREFIX_BYTES <= STFS_JOURNAL_ENTRY_AREA_OFFSET,
                   "头前缀不得越过条目区起始（保留间隙 = 尾追空间）");
STFS_STATIC_ASSERT(STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES == 4,
                   "头记录 CRC 尾字节数常量必须与 README 一致");
STFS_STATIC_ASSERT(STFS_JOURNAL_LAYER_COUNT == 3,
                   "数据层固定 3 层（与契约层深度 STFS_SAFEPATH_MAX_DEPTH 无关）");
STFS_STATIC_ASSERT(STFS_JOURNAL_ISOLATION_MIN_CLUSTERS >= 1u,
                   "日志区隔离带下限是 1 簇（10-公共约定 §3）");
STFS_STATIC_ASSERT(STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES == sizeof(uint32_t),
                   "头记录 CRC 尾必须正好放得下一个 CRC32C");

/*
 * 4 KiB 簇（卷几何的默认档）下：头记录 4088 B，内联容量 263 条 = (4088 − 128 − 4) / 15，
 * 余 11 B 为保留（受 CRC 覆盖）。这条断言把"默认档下布局不浪费、且不与 CRC 尾重叠"钉死；
 * 换档（16 KiB / 64 KiB）由下面两条保证仍有空间。
 */
STFS_STATIC_ASSERT(STFS_JOURNAL_INLINE_CAPACITY(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096u),
                       STFS_JOURNAL_ENTRY_AREA_OFFSET,
                       STFS_JOURNAL_PARENT_ENTRY_BYTES) == 263u,
                   "4 KiB 簇的头簇内联条目容量必须为 263（(4088-128-4)/15）");
STFS_STATIC_ASSERT(STFS_JOURNAL_INLINE_CAPACITY(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096u),
                       STFS_JOURNAL_ENTRY_AREA_OFFSET,
                       STFS_JOURNAL_PARENT_ENTRY_BYTES) *
                           STFS_JOURNAL_PARENT_ENTRY_BYTES +
                       STFS_JOURNAL_ENTRY_AREA_OFFSET +
                       STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES <=
                   STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096u),
                   "条目区不得压到 CRC 尾上（内联容量必须扣掉 CRC 尾）");
STFS_STATIC_ASSERT(STFS_JOURNAL_INLINE_CAPACITY(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(16384u),
                       STFS_JOURNAL_ENTRY_AREA_OFFSET,
                       STFS_JOURNAL_PARENT_ENTRY_BYTES) >= 1u,
                   "16 KiB 簇的头簇必须至少放得下 1 条父日志条目");
STFS_STATIC_ASSERT(STFS_JOURNAL_INLINE_CAPACITY(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(65536u),
                       STFS_JOURNAL_ENTRY_AREA_OFFSET,
                       STFS_JOURNAL_PARENT_ENTRY_BYTES) >= 1u,
                   "64 KiB 簇的头簇必须至少放得下 1 条父日志条目");

#ifdef __cplusplus
}
#endif

#endif /* STFS_JOURNAL_LAYOUT_H */
