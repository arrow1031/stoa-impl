/*
 * stfs_winmap.h —— 包 A0（Windows 集成层）公开头 · 批 A0-A
 * ============================================================================
 * 本批交付 **Win32 ↔ StFS 的纯映射层**（开发包 §职责 的"语义映射"一列）：
 *   打开语义（`CreateFile` 的六种组合）→ `STFS_FILE_FLAG_*`；
 *   共享语义（`FILE_SHARE_*`）→ `STFS_SHARE_*`；
 *   `ntfs_attrs` **裸透传**；
 *   Windows **保留设备名**拦截（含带扩展名形式）。
 *
 * 它**不**做文件系统逻辑、**不**碰驱动、**不**做真实挂载：
 * 全是无状态纯函数 ⇒ 可在没有 Windows SDK 的机器上编译与验收（这正是本批可机器验收的前提）。
 *
 * ⚠ 许可证边界（开发包 §边界）：核心与适配层之间必须是**进程边界**（IPC），不是链接边界。
 *    本批**不**链接、**不**加载 WinFsp/Dokany（真实挂载 = 人工，且 §15 第 3 条禁止在流内装驱动）。
 *
 * ⚠ 两条实现取舍（开发包未写死，已在 `FREEZE.md` §5 登记）：
 *   ① 保留名判定**额外**去掉主名结尾的空格与点（`NUL ` / `NUL.` 也拦）——
 *      Windows 解析时会去掉它们，不处理等于留一个绕过口；
 *   ② "**创建目录**"**明确拒绝**（见 `stfs_win_map_open_flags`），因为
 *      `STFS_FILE_FLAG_CREATE` 与 `STFS_FILE_FLAG_DIRECTORY` **共用 bit0**，
 *      `file_open` 无法表达"创建 + 目录"，必须改走 `dir_create`（开发包 §关键设计点 2）。
 */

#ifndef STFS_WINMAP_H_INCLUDED
#define STFS_WINMAP_H_INCLUDED

#include "stfs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. Win32 ABI 固定值（**镜像自 Windows SDK**，不是本项目的发明词汇）  */
/* ------------------------------------------------------------------ */
/* 为什么不 `#include <windows.h>`：
 *   ① 本批是**平台中立纯逻辑**，必须能在没有 Windows SDK 的机器上（含 Linux 交叉编译）
 *      编译与验收；
 *   ② 许可证/边界纪律：Windows 头不得污染核心侧编译单元。 */

#define STFS_W32_CREATE_NEW         1u   /* CREATE_NEW         */
#define STFS_W32_CREATE_ALWAYS      2u   /* CREATE_ALWAYS      */
#define STFS_W32_OPEN_EXISTING      3u   /* OPEN_EXISTING      */
#define STFS_W32_OPEN_ALWAYS        4u   /* OPEN_ALWAYS        */
#define STFS_W32_TRUNCATE_EXISTING  5u   /* TRUNCATE_EXISTING  */

#define STFS_W32_FILE_SHARE_READ    0x00000001u   /* FILE_SHARE_READ   */
#define STFS_W32_FILE_SHARE_WRITE   0x00000002u   /* FILE_SHARE_WRITE  */
#define STFS_W32_FILE_SHARE_DELETE  0x00000004u   /* FILE_SHARE_DELETE */

/** 合法共享位集合（其余位必须拒绝，**不得透传**）。 */
#define STFS_W32_FILE_SHARE_ALL     0x00000007u

/* 保留名清单**不在本包头里**（件187 第二笔，2026-12-16）：清单唯一一份在 40 的
 * `ledger.c`（`k_np_reserved`，含 `$MFT`），经 `meta.h` 的 `stfs_meta_check_name_ex` 对外。
 * 原先这里的 `STFS_WIN_RESERVED_BASE_COUNT`（22 条）已删 —— 那份清单**漂过**（少了 `$MFT`）。 */

/* ------------------------------------------------------------------ */
/* 2. 映射入口（全部为纯函数）                                          */
/* ------------------------------------------------------------------ */

/** `CreateFile` 的 `dwCreationDisposition`（+ 是否目录）→ `file_open` 的 `flags`。
 *
 * `is_directory != 0` 表示调用方声明"目标是目录"（Win32 的 `FILE_ATTRIBUTE_DIRECTORY`）。
 *
 * 映射表（开发包 §关键设计点 2）：
 *   `OPEN_EXISTING`     → `NONE`
 *   `OPEN_ALWAYS`       → `CREATE`
 *   `CREATE_ALWAYS`     → `CREATE | TRUNCATE`
 *   `CREATE_NEW`        → `CREATE | EXCLUSIVE`
 *   `TRUNCATE_EXISTING` → `TRUNCATE`
 *   目录打开            → 上述结果再 `| DIRECTORY`
 *
 * **必须拒绝**的两类输入（返回 `STFS_ERR_INVALID_ARG`，且不改动 `out_flags`）：
 *   ① 未知 disposition；
 *   ② **"创建 + 目录"** —— `CREATE` 与 `DIRECTORY` 共用 bit0，OR 上去会**静默丢失**
 *      "目录"语义；创建目录必须改走 `dir_create`。 */
stfs_status_t stfs_win_map_open_flags(uint32_t disposition, uint32_t is_directory,
                                      uint64_t *out_flags);

/** `FILE_SHARE_*` → `STFS_SHARE_*`（四个值一一对应：`READ`/`WRITE`/`DELETE` 各自同位，
 *  `STFS_SHARE_ALL == 7`）。**未知位必须拒绝**（返回 `STFS_ERR_INVALID_ARG`），
 *  因为"透传未知位"会把上层拼错的标志悄悄带进核心。 */
stfs_status_t stfs_win_map_share_flags(uint32_t win_share, uint64_t *out_share);

/** `ntfs_attrs` **裸透传**：不做解释、不做掩码、不重解释（开发包 §关键设计点 1）。
 *  返回 `STFS_OK` 且 `*out_attrs == ntfs_attrs_in`。 */
stfs_status_t stfs_win_map_ntfs_attrs(uint32_t ntfs_attrs_in, uint32_t *out_attrs);

/** Windows 保留设备名判定（**含带扩展名形式**，如 `NUL.txt`）。
 *
 * 规则：取最后一个路径分隔符（`/` 或 `\`）之后的文件名部分（= **路径语法**，属本包）→
 * 去掉结尾的空格与点（Windows 解析时会静默吃掉它们）→ **问库**：`stfs_meta_check_name_ex`
 * （40 的公开面）给的名字**原因码**是不是 `STFS_META_NAME_RESERVED_DEVICE`。
 *
 * **清单只有一份**（40 的 `ledger.c`）。本包不再持有任何保留名清单 —— 原先那张 22 条的
 * 副本已经漂过一次（少了 `$MFT`）。命中 ⇒ 1；否则 0。
 *
 * 「核心侧也拦一份」现在是**同一张表、同一个实现**（不是两份）：库在建名入口
 * （file/dir/rename）自己就会拒 ⇒ 经 IPC 绕过也拦得住。 */
uint32_t stfs_win_is_reserved_name(const char *name);

/* ------------------------------------------------------------------ */
/* 3. 适配层骨架：核心操作表**由调用方注入**（AC-A0.9 / .12 的载体）    */
/* ------------------------------------------------------------------ */
/*
 * 为什么用**最小操作表**而不是 `stfs_api_v1` 全表：适配层只需要这几个入口；最小依赖面正是
 * 「**进程边界**」（AC-A0.1）的前提——真实实现里这些函数指针由 **IPC 客户端**填充
 * （跨进程调用），而不是把核心静态链接进来。
 * 下面两个函数指针的**签名与 `stfs.h` 的 `stfs_api_v1` 逐字一致**，故可直接指向同一批函数。
 */

typedef struct stfs_win_core_ops {
    uint32_t struct_size;
    uint32_t reserved0;
    /* 目录遍历（签名取自 `stfs.h` 的 `dir_enum`）：**游标在调用方**。 */
    stfs_status_t (*dir_enum)(const stfs_dir_enum_options_t *opts,
                              stfs_dir_enum_result_t *out);
    /* 刷新（签名取自 `stfs.h` 的 `volume_flush`）：`sync != 0` 表示要求落盘。 */
    stfs_status_t (*volume_flush)(stfs_handle_t volume, uint32_t sync);
} STFS_ALIGN8 stfs_win_core_ops_t;

/** 适配层持有的核心视图。**适配层自身不保存遍历状态、不建缓存**（AC-A0.9 / .11）。 */
typedef struct stfs_win_core {
    uint32_t                   struct_size;
    uint32_t                   reserved0;
    const stfs_win_core_ops_t *ops;      /* 由调用方注入（真实实现 = IPC 客户端） */
    stfs_handle_t              volume;   /* 已打开的卷句柄 */
} STFS_ALIGN8 stfs_win_core_t;

STFS_STATIC_ASSERT(sizeof(stfs_win_core_ops_t) == 24, "stfs_win_core_ops_t 必须为 24 字节");
STFS_STATIC_ASSERT(sizeof(stfs_win_core_t) == 24, "stfs_win_core_t 必须为 24 字节");

/** Win32 `FindFirstFile` / `FindNextFile` 的**一步**（**AC-A0.9**）。
 *
 * `cursor_in` = **调用方持有**的游标（NULL = 从头）；结果里的新游标由调用方**自己保存**。
 * 适配层只做转译：不保存、不推导、不缓存任何遍历状态 ⇒ 遍历可随时中断、并按原游标续作。
 * 非法入参（`core` / `out` / `entries` 为 NULL、`max_entries == 0`）⇒ `STFS_ERR_INVALID_ARG`；
 * 未注入操作表（`core->ops == NULL` 或 `ops->dir_enum == NULL`）⇒ `STFS_ERR_NOT_READY`。 */
stfs_status_t stfs_win_enum_step(const stfs_win_core_t *core, uint64_t filter,
                                 const stfs_cursor_t *cursor_in, uint32_t max_entries,
                                 stfs_dir_entry_t *entries,
                                 stfs_dir_enum_result_t *out);

/** Win32 `FlushFileBuffers` → `volume_flush(volume, sync = **1**)`（**AC-A0.12**）。
 *
 * 为什么恒为 `1`：`FlushFileBuffers` 的语义就是"**要求落盘**"，不是"只刷缓存"；
 * 传 `0` 会退化成弱语义——用户以为数据已落盘，其实还在缓存里。
 * 非法入参 / 未注入操作表 ⇒ 负状态码，且**不调用**核心。 */
stfs_status_t stfs_win_flush(const stfs_win_core_t *core);

/* ------------------------------------------------------------------ */
/* 4. 大小写能力协商（AC-A0.7 的**适配层半**）                          */
/* ------------------------------------------------------------------ */
/*
 * 开发包 §关键设计点 4：**不区分大小写查找**与**保留原始大小写**必须**同时**成立才是
 * NTFS 兼容行为——只做前者会丢掉原名，只做后者与 Windows 应用不兼容。
 * 卷侧那一半（目录索引真的两者兼备）归**核心**；适配层这一半是**挂载前的能力协商**：
 * 缺任一能力位 ⇒ **拒绝挂载**，不降级。
 */

#define STFS_WIN_CASE_CAPS_REQUIRED \
    (STFS_CAP_CASE_INSENSITIVE | STFS_CAP_CASE_PRESERVING)

/** 返回 `caps` 里**缺少**的必需能力位（0 = 齐全）。 */
uint64_t stfs_win_case_caps_missing(uint64_t caps);

/** 挂载前检查：两者缺一 ⇒ `STFS_ERR_NOT_SUPPORTED`（**不得**降级挂载）。 */
stfs_status_t stfs_win_require_case_caps(uint64_t caps);

/* ------------------------------------------------------------------ */
/* 5. WTF-8 编解码与路径转换（AC-A0.6 的**编解码半**）                  */
/* ------------------------------------------------------------------ */
/*
 * 开发包 §关键设计点 5：Windows 文件名可以含**未配对代理对**，故 `UNICODE_STRING` → 字节
 * **必须用 WTF-8**（严格 UTF-8 编码器会拒绝它、或替换成 U+FFFD，名字就变了）。
 *
 * ⚠ **本包只做编解码半**：开发包《完成判据》明写 `AC-A0.6`（WTF-8）**必须真机验证，
 *    不能只靠单元测试** ⇒ 本半通过**不**等于 `AC-A0.6` 已具备（见 `FREEZE.md` §9.6）。
 *
 * 编码规则（WTF-8 = UTF-8 的扩展）：
 *   ① 配对的代理对（高 `0xD800`~`0xDBFF` + 低 `0xDC00`~`0xDFFF`）合成**一个**码点，按 UTF-8 编 4 字节；
 *   ② **未配对**的代理码位**原样**按 3 字节编码（这正是严格 UTF-8 拒绝的那一段）；
 *   ③ 其余 BMP 码位按 UTF-8 常规编码。
 */

/** UTF-16 单元序列 → WTF-8（AC-A0.6 编解码半）。
 *
 * `count` 是**单元数**（不是字节数）。成功时写 `*out_len`（**字节数**，不含结尾 NUL；
 * 本函数**不写** NUL，调用方自行处理）。
 * 缓冲区不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL` 且**不写** `out`（先算长度、后编码 ⇒ 无半截输出）；
 * 指针非法 ⇒ `STFS_ERR_INVALID_ARG`。 */
stfs_status_t stfs_win_utf16_to_wtf8(const uint16_t *units, uint32_t count,
                                     char *out, uint32_t out_cap, uint32_t *out_len);

/** WTF-8 → UTF-16 单元序列（AC-A0.6 编解码半）。
 *
 * 非法 WTF-8（截断 / 过长编码 / `0xC0` / `0xC1` / `0xF5`+ / 超过 `U+10FFFF`）⇒
 * `STFS_ERR_INVALID_ARG` 且**不写** `out`；单元缓冲不足 ⇒ `STFS_ERR_BUFFER_TOO_SMALL`。
 * **未配对代理对会被原样还原**（这是往返恒等的前提）。 */
stfs_status_t stfs_win_wtf8_to_utf16(const char *in, uint32_t in_len,
                                     uint16_t *out, uint32_t out_cap_units,
                                     uint32_t *out_count);

/** Windows 路径 → StFS 路径：**只做分隔符替换**（`\` → `/`）。
 *
 * 开发包 §关键设计点 6：适配层**不得**做 `..` 解析（那是核心的路径规范化职责，
 * 两边解析结果不一致会出事）⇒ `..` **原样保留**。
 * 输出含结尾 NUL ⇒ 需要 `out_cap >= *out_len + 1`。 */
stfs_status_t stfs_win_path_to_stfs(const char *win_path, char *out,
                                    uint32_t out_cap, uint32_t *out_len);

/** **就地**分隔符替换（与上一个入口同语义，只是不需要第二个缓冲）。
 *
 * 为什么需要它：内核侧（`windows-driver/stfs_win.c`）的路径缓冲是自有可写池块，
 * 原来在两处（CREATE / RENAME）各写一遍 `if (p[i]=='\\') p[i]='/'` 的就地循环 ——
 * 那正是"驱动复刻适配层能力"。本入口让那两处循环归零（CEMENT-FLOW 铁律 1）。
 *
 * 契约：`path` 必须是可写的 NUL 终止串；`out_len` 可为 NULL；
 * `path == NULL` ⇒ `STFS_ERR_INVALID_ARG`；`..` 与 `.` **原样保留**（同上一入口）。 */
stfs_status_t stfs_win_path_to_stfs_inplace(char *path, uint32_t *out_len);

/* ------------------------------------------------------------------ */
/* 6. IPC 客户端：取表 + 填操作表（批 A0-D；审计 C-44 的接线落地）        */
/* ------------------------------------------------------------------ */
/*
 * 设计要求与出处：
 *   · `StFS开发包/A0-Windows集成层/开发包.md:252`：本包交付物含 `ipc_client.c`
 *     = "**与核心的 IPC 客户端**"（该文件在改前**不存在**）。
 *   · `A0-Windows集成层/README.md §4`：真实 IPC 客户端属**未具备**（判据取决于
 *     尚未选定的适配框架）；`AC-A0.1` 要求适配层与核心之间是**进程边界**。
 *   · `05-API装配层/stfs_api_assembly.h:22`：**生产走 `stfs_query_interface`**。
 *
 * 因此本节的形态是**解析器注入**：
 *   · `stfs_win_ipc_attach(query, ...)` —— query 由调用方给（真实部署里 = 跨进程
 *     信封的编解码；本仓可构建的形态 = 库入口直连），本层**不绑定**任何具体通道；
 *   · `stfs_win_ipc_attach_default(...)` —— 直连形态：把 `stfs_query_interface`
 *     作为解析器传进去（**这是适配层侧的生产取表调用点**）。
 * 为什么不让适配层直接持有函数指针表：表**跨不过进程边界**（AC-A0.1），
 * 且把核心静态链进适配层会把核心拖进 WinFsp/Dokany 的 GPL/LGPL 义务
 * （开发包 §许可证边界）。代价 = 多一次解析器跳转（直连形态下就是一次函数调用），
 * 收益 = 通道可替换、许可边界不破。
 *
 * 纪律：本节的绑定结果**由调用方持有存储**（`stfs_win_ipc_binding_t`），
 * 适配层依旧**零自有状态、零缓存**（AC-A0.11）。
 */

/** 取表解析器：签名与库入口 `stfs_query_interface` **逐字一致** ⇒ 直连形态可直接传它。 */
typedef stfs_status_t (*stfs_win_api_query_fn)(uint16_t major, uint16_t minor,
                                               const stfs_api_v1_t **out);

/** 绑定结果（**调用方提供存储**）。`core.ops` 指向本结构内的 `ops` ⇒ 绑定后**不得移动**。 */
typedef struct stfs_win_ipc_binding {
    uint32_t            struct_size;
    uint32_t            reserved0;
    stfs_win_core_ops_t ops;   /* 由 attach 按核心表成员填充（签名逐字一致 ⇒ 直接别名） */
    stfs_win_core_t     core;  /* ops + volume ⇒ 直接喂给 `stfs_win_enum_step` / `stfs_win_flush` */
    stfs_library_info_t peer;  /* 对端自报的库信息（握手取回；供能力协商 `stfs_win_require_case_caps`） */
} STFS_ALIGN8 stfs_win_ipc_binding_t;

/** **取表 + 填操作表**（生产入口）。步骤与拒绝路径：
 *   ① `query` 取表（`STFS_ABI_MAJOR/MINOR`）—— 失败原样返回（如 `ABI_MISMATCH`）；
 *   ② 核验表：`struct_size` / `abi_major` / `abi_minor` / 本层要用的成员非 NULL
 *      ⇒ 不符即 `STFS_ERR_ABI_MISMATCH` / `STFS_ERR_NOT_READY`（**不装配半张表**）；
 *   ③ **握手**：真的调表成员 `info` 取对端自报信息，取不到 / 字段为 NULL ⇒ `NOT_READY`；
 *   ④ 全部通过后才写出参 —— 失败时 `binding` **一字不动**。
 * `volume` = 核心侧卷句柄（消费侧协商得到）；`binding` = 调用方存储。 */
stfs_status_t stfs_win_ipc_attach(stfs_win_api_query_fn query, stfs_handle_t volume,
                                 stfs_win_ipc_binding_t *binding);

/** 直连形态：解析器 = `stfs_query_interface`（**适配层侧的生产取表调用点**）。 */
stfs_status_t stfs_win_ipc_attach_default(stfs_handle_t volume,
                                         stfs_win_ipc_binding_t *binding);

#ifdef __cplusplus
}
#endif

#endif /* STFS_WINMAP_H_INCLUDED */
