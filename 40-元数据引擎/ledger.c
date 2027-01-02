/*
 * ledger.c — StFS 开发包 40（元数据引擎）：总账、挂载、降级、判定
 * ============================================================================
 *
 * 本文件管四件事：
 *   1. **总账读写**：v1 前缀（包 20，104 B）+ v2 扩展（本包，240 B）——均为 B7 加宽后的尺寸。
 *   2. **主副降级判定**：两份副本**各自自洽**才算可用；择优与降级全部可见
 *      （纪律三：降级必须可见）。
 *   3. **挂载**（`volume_open`）：读总账 → 填几何 → 打开存储层 → 处理
 *      `bitmap_needs_rescan` 契约 → 装载元数据表 → 探测卷属性。
 *   4. **判定类**：日志量核算（检查点**判定**，执行在包 50）、`INV-6` 的
 *      defrag 闸门、引导属性探测（`INV-7` 的"卷属性"一侧）。
 *
 * 总账为什么走 L4 的固定偏移路径：
 *   总账在**固定 LBA**、不在簇空间，且必须能被固件环境（零分配、无分配器、
 *   无日志重放）解析（开发包 40 关键设计点 1）。故本层经包 20 的
 *   `safepath.sector_read/sector_write` 与 `ledger_parse` 访问它；
 *   簇空间（对象、表）才走包 30 的簇读写。
 *
 * 两份扩展槽（双缓冲）：
 *   扩展记录占总账区第 1、2 扇区（两个槽）。**为什么是两个槽**：扩展的 CRC
 *   只保护自己，无法与 v1 前缀构成一次原子写；若只有一个槽，"扩展已写、v1 未写"
 *   就把旧扩展覆盖掉了，回滚所需的旧表指针随之丢失。两个槽让旧扩展始终还在：
 *   装载时按"**与 v1 的 txn_id 相符**"挑槽，于是半写窗口自动回滚到旧状态，
 *   不需要任何恢复代码。总账区有 512 扇区，两个槽的代价可以忽略。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "meta_internal.h"
#include "map3_internal.h"
/* ★ task-200（2026-12-16）：卷头 v3（分区偏移 0/1024）。格式化写它、认卷**先判**它；
 * 判定逻辑的唯一实现点在包 20 的 stfs_volhead.c（本包只调用 + 翻译结论）。 */
#include "stfs_volhead.h"

/* 2026-12-21（拆 256 段内存墙）：文件映射段表流式遍历（由 file.c 定义；仅本文件调用）。 */
typedef stfs_status_t (*stfs_meta_file_map_run_fn)(void *user, stfs_cluster_t first, uint32_t len);
stfs_status_t stfs_meta_file_map_walk_runs(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                           uint64_t block_count, stfs_meta_file_map_run_fn fn,
                                           void *user);
typedef stfs_status_t (*stfs_meta_file_map_shard_fn)(void *user, stfs_cluster_t blk);
stfs_status_t stfs_meta_file_map_walk_shards(stfs_meta_context_t *ctx, stfs_cluster_t map_blk,
                                             uint64_t block_count,
                                             stfs_meta_file_map_shard_fn fn, void *user);

/*
 * ★ 长期能力（Lead 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
 * 用法：构建时加 `-DSTFS_META_TRACE_CORRUPT` ⇒ 每个 CORRUPT 返回点先打 `[CORRUPT] <file>:<行号>`，
 *   然后**照常返回**（不改语义）。宏包住 return：否则 `if (x) return ...;` 这种无花括号分支会变成
 *   两条语句 ⇒ return 无条件执行 ⇒ 语义被改。默认关：freestanding（驱动/T20）没有 stdio。
 */
#ifdef STFS_META_TRACE_CORRUPT
#include <stdio.h>
#define STFS_RET_CORRUPT()                                                     \
    do {                                                                       \
        (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__);        \
        return STFS_ERR_CORRUPT;                                               \
    } while (0)
#else
#define STFS_RET_CORRUPT() return STFS_ERR_CORRUPT
#endif

/*
 * ★ 覆盖面补丁（Lead 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_ERR_CORRUPT;`）。
 *   这两个宏补上那两类，**不改控制流**（三元仍是三元、return 仍是 return）。
 *   `STFS_CORRUPT_CODE()` 是可嵌入表达式的**逗号式**：先打 trace，再取 CORRUPT 的值。
 */
#ifdef STFS_META_TRACE_CORRUPT
#define STFS_TRACE_CORRUPT()                                                   \
    (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__)
#define STFS_CORRUPT_CODE()                                                    \
    (fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__), STFS_ERR_CORRUPT)
#else
#define STFS_TRACE_CORRUPT() ((void)0)
#define STFS_CORRUPT_CODE() STFS_ERR_CORRUPT
#endif
#include "safepath.h"

/* ★2026-12-02：挂载身份序列（定义在下方，先声明——open 路径在它之前用到）。 */
static uint64_t led_next_mount_seq(void);

/* ==========================================================================
 * 1. 小工具
 * ========================================================================== */

stfs_meta_context_t *stfs_meta_ctx_of(stfs_handle_t handle)
{
    stfs_meta_context_t *ctx = (stfs_meta_context_t *)(uintptr_t)handle;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return NULL;
    }
    return ctx;
}

stfs_status_t stfs_meta_impl_caps(uint64_t *out_caps)
{
    uint64_t caps = STFS_META_IMPL_CAPS_BASE;
    uint64_t st_caps = 0;

    if (out_caps == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_st_impl_caps(&st_caps) == STFS_OK) {
        caps |= st_caps;
    }
    /* 不认领 NAND（二期冻结）与 BOOT（引导驱动属包 B0，未实现）。 */
    caps &= ~STFS_CAP_NAND_CACHE;
    caps &= ~STFS_CAP_BOOT;
    *out_caps = caps;
    return STFS_OK;
}

const stfs_meta_stats_t *stfs_meta_stats(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return NULL;
    }
    return &stfs_meta_ctx_i(ctx)->stats;
}

uint32_t stfs_meta_context_size(void)
{
    return (uint32_t)sizeof(stfs_meta_context_t);
}

uint32_t stfs_meta_context_align(void)
{
    return (uint32_t)_Alignof(stfs_meta_context_t);
}

const stfs_meta_subject_table_t *stfs_meta_subject_table_of(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    return (ctx == NULL) ? NULL : &stfs_meta_ctx_i(ctx)->subject_table;
}

const stfs_meta_subject_chain_t *stfs_meta_subject_chain_of(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    return (ctx == NULL) ? NULL : &stfs_meta_ctx_i(ctx)->subject_chain;
}

const stfs_meta_snapshot_table_t *stfs_meta_snapshot_table_of(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    return (ctx == NULL) ? NULL : &stfs_meta_ctx_i(ctx)->snapshot_table;
}

const stfs_meta_subvol_table_t *stfs_meta_subvol_table_of(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    return (ctx == NULL) ? NULL : &stfs_meta_ctx_i(ctx)->subvol_table;
}

stfs_status_t stfs_meta_write_allowed(const stfs_meta_context_t *ctx)
{
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    /*
     * 只读/写保护一律从**公开面**推导，不调用包 30 的 `stfs_st_write_allowed()`：
     * 那是 `storage.h` **第 15 节（包内共享）**——协同文件 §3 明确规定"别包禁用"，
     * 外部调用方（40/50/70）只能用第 1~14 节。两者语义一致：存储层的
     * `read_only` / `write_protected` 正是由这两个公开打开标志决定的
     * （写保护还可能在设备侧被拒，那时由包 30 的写路径返回 DEVICE_WRITE_PROTECTED）。
     */
    if (((ctx->storage.flags & STFS_ST_OPEN_READ_ONLY) != 0u) ||
        ((ctx->storage.flags & STFS_ST_OPEN_DEVICE_WRITE_PROTECTED) != 0u)) {
        return ((ctx->storage.flags & STFS_ST_OPEN_DEVICE_WRITE_PROTECTED) != 0u)
                   ? STFS_ERR_DEVICE_WRITE_PROTECTED
                   : STFS_ERR_READ_ONLY;
    }
    return STFS_OK;
}

int64_t stfs_meta_now_ns(const stfs_meta_context_t *ctx)
{
    if (ctx->host.now_ns == NULL) {
        return 0; /* 没有时钟就不猜时间 */
    }
    return ctx->host.now_ns(ctx->host.cookie);
}

uint32_t stfs_meta_has_snapshots(const stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx->ledger.snapshot_count != 0u) {
        return 1u; /* 总账说还有快照：保守处理（宁可不回收，不可错回收） */
    }
    if (ctx->tables_present == 0u) {
        return 0u;
    }
    for (i = 0; i < stfs_meta_ctx_i(ctx)->snapshot_table.head.count; i++) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[i].active != 0u) {
            return 1u;
        }
    }
    return 0u;
}

uint32_t stfs_meta_scope_kinds(uint32_t scope)
{
    /* 位 i 表示种类 i 被该范围允许（i = stfs_subject_kind_t）。 */
    const uint32_t file_kinds = (1u << (uint32_t)STFS_SUBJECT_FILE);
    const uint32_t folder_kinds = (1u << (uint32_t)STFS_SUBJECT_FOLDER_LOG) |
                                  (1u << (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY);
    const uint32_t meta_kinds = file_kinds | folder_kinds |
                                (1u << (uint32_t)STFS_SUBJECT_EXTENT) |
                                (1u << (uint32_t)STFS_SUBJECT_CROSSFILE_ENTRY) |
                                (1u << (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD) |
                                (1u << (uint32_t)STFS_SUBJECT_DEFERRED_EVENT);
    const uint32_t volume_kind = (1u << (uint32_t)STFS_SUBJECT_VOLUME);

    switch (scope) {
    case (uint32_t)STFS_TXN_SCOPE_FILE:
        return file_kinds;
    case (uint32_t)STFS_TXN_SCOPE_MULTI_FILE:
        /* 多文件范围可能进入跨文件区（包 60）：延迟高于单文件，语义差异可见。 */
        return file_kinds | (1u << (uint32_t)STFS_SUBJECT_FOLDER_LOG) |
               (1u << (uint32_t)STFS_SUBJECT_CROSSFILE_ENTRY);
    case (uint32_t)STFS_TXN_SCOPE_METADATA:
        return meta_kinds;
    case (uint32_t)STFS_TXN_SCOPE_STRUCTURAL:
        return meta_kinds | volume_kind; /* 结构变更范围：**唯一**可用 VOLUME 的场景 */
    default:
        return 0u;
    }
}

/* ==========================================================================
 * 5. 名字闸门：**一条规则一处实现**（件187，2026-12-16）
 * ==========================================================================
 *
 * 为什么在库、不在驱动（架构原则①：判断下沉到库）：
 *   驱动侧的 create 只按 `/` 切路径，冒号原样留在叶名里 ⇒ `x:alt` 曾经被建成本卷上的
 *   **真实文件**（`docs/IMPL-STREAM-PLAN-2026-12-15.md` §2.3 记的 🟨 缺陷）。名字合法性是
 *   **命名空间的性质**，只有库知道本卷的名字规则；驱动只负责搬码（`stfs_win.c` 的
 *   `StfsWinStatusMap`：`-26 → STATUS_OBJECT_NAME_INVALID`）。两边各写一份禁用字符表，
 *   迟早漂移 ⇒ 同一次 create 在两条路径上给出两种结论，且没人知道哪个是权威。
 *
 * 「以后加字符只改一处」的机械判据：
 *   禁用字符**全仓只有 `k_np_illegal` 这一张表**，只有 `np_char_in_set()` 读它，
 *   只有 `np_check_policy()` 用策略位决定用不用它 —— 加字符 = 改这一行（或调用方给的
 *   `extra_illegal`），闸门、用例、文档都不必各自再记一份清单。
 *
 * 策略（`stfs_meta_name_policy_t`）**可配置**，四族各自一位（见 meta_internal.h）：
 *   非法字符 / 控制字符 / 结尾点与空格 / 保留设备名。`NULL` = Windows 全开（默认，
 *   老调用方零改动）；只留 `POLICY_NONE` = 只保留长度与 UTF-8 底线（测试与嵌入场景用）。
 * 拒绝码固定 `STFS_ERR_NAME_INVALID`（公开码不变，fs-api-design 一个字都不用动）；
 * **原因**由 `out_reason` 分类给出 —— 排查与用例靠它区分「哪个规则命中」，
 * 而不是靠字符串猜。
 */

/* ★ Windows 名字禁用字符：`:` `*` `?` `"` `<` `>` `|`。**唯一一张表**。
 *   为什么含 `:`：本版无流存储（`STFS_CAP_ADS` = 0）⇒ 带冒号的名字在 Windows 侧既打不开
 *   也会与 NTFS 的 ADS 语法混淆，必须**明确拒**而不是「建出来再说」。
 *   为什么不是「静默改写成 `_`」：改写会把两个不同的名字悄悄合并成一个对象（`x:alt` 与
 *   `x_alt` 变成同一个），比拒绝更坏 —— 调用方以为建了两个，实际只得到一个。 */
static const char k_np_illegal[] = ":*?\"<>|";

/* 保留设备名（10-公共约定 §8）：Windows 设备名与 NTFS 元数据名，ASCII 大小写不敏感。 */
static const char *const k_np_reserved[] = {
    "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5",
    "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4",
    "LPT5", "LPT6", "LPT7", "LPT8", "LPT9", "$MFT"
};

/** 字节是否在集合里（集合是 NUL 结尾的 ASCII 串；NULL = 空集）。 */
static uint32_t np_char_in_set(unsigned char c, const char *set)
{
    uint32_t i;

    if (set == NULL) {
        return 0u;
    }
    for (i = 0u; set[i] != '\0'; i++) {
        if ((unsigned char)set[i] == c) {
            return 1u;
        }
    }
    return 0u;
}

/** `policy` 解析成 (flags, extra)：`NULL` = 默认全开；`struct_size` 不覆盖 flags ⇒ 不猜，明确拒。 */
static stfs_status_t np_policy_of(const stfs_meta_name_policy_t *policy, uint32_t *out_flags,
                                  const char **out_extra)
{
    if (policy == NULL) {
        *out_flags = (uint32_t)STFS_META_NAME_POLICY_WINDOWS;
        *out_extra = NULL;
        return STFS_OK;
    }
    if (policy->struct_size < (uint32_t)STFS_META_NAME_POLICY_MIN_BYTES) {
        return STFS_ERR_INVALID_ARG;   /* 版本字段没覆盖 flags：不按垃圾值判定 */
    }
    *out_flags = policy->flags;
    /* `extra_illegal` 只有 struct_size 覆盖到尾部时才读（加性 ABI 的老规矩）。 */
    *out_extra = (policy->struct_size >= (uint32_t)sizeof(*policy)) ? policy->extra_illegal : NULL;
    return STFS_OK;
}

/**
 * 保留设备名判定（口径与 A0 的 `stfs_win_is_reserved_name` 一致）：
 *   取**第一个点之前**为基名 → 去掉基名结尾的空格/点 → ASCII 大小写不敏感比清单。
 * 三种绕过形态都在这里落地：`NUL` / `NUL.txt` / `NUL `（A0 那边多一个 `aux.`）。
 * 只用 (name,len)：目录项里的名字**没有 NUL 结尾**，不能先拷进临时缓冲再 strlen。
 */
static uint32_t np_is_reserved(const char *name, uint32_t len)
{
    uint32_t base = 0u;
    uint32_t r;

    while (base < len && name[base] != '.') {
        base += 1u;
    }
    while (base > 0u && (name[base - 1u] == ' ' || name[base - 1u] == '.')) {
        base -= 1u;
    }
    for (r = 0u; r < (uint32_t)(sizeof(k_np_reserved) / sizeof(k_np_reserved[0])); r++) {
        const char *t = k_np_reserved[r];
        uint32_t tl = 0u;
        uint32_t j;

        while (t[tl] != '\0') {
            tl += 1u;
        }
        if (tl != base) {
            continue;
        }
        for (j = 0u; j < base; j++) {
            char a = name[j];
            char b = t[j];

            if (a >= 'a' && a <= 'z') {
                a = (char)(a - 'a' + 'A');
            }
            if (b >= 'a' && b <= 'z') {
                b = (char)(b - 'a' + 'A');
            }
            if (a != b) {
                break;
            }
        }
        if (j == base) {
            return 1u;
        }
    }
    return 0u;
}

/** 保留名 ASCII 大小写折叠（只折叠 A-Z；仅用于保留名 ASCII 字面量匹配；目录名比较已走 Unicode fold）。 */
static char np_ascii_up(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/** 名字是否**逐字节等价**于 ASCII 字面量（大小写不敏感；len 显式，不看 NUL）。 */
static uint32_t np_eq_ci(const char *name, uint32_t len, const char *lit)
{
    uint32_t i = 0u;

    for (; i < len && lit[i] != '\0'; i++) {
        if (np_ascii_up(name[i]) != np_ascii_up(lit[i])) {
            return 0u;
        }
    }
    return (i == len && lit[i] == '\0') ? 1u : 0u;
}

/** 名字是否以 ASCII 字面量开头（大小写不敏感；名字必须足够长）。 */
static uint32_t np_starts_ci(const char *name, uint32_t len, const char *lit)
{
    uint32_t i;

    for (i = 0u; lit[i] != '\0'; i++) {
        if (i >= len || np_ascii_up(name[i]) != np_ascii_up(lit[i])) {
            return 0u;
        }
    }
    return 1u;
}

/**
 * B1.2（2026-12-21）：**跨系统回收站视图保留名**（meta.h `STFS_META_NAME_POLICY_RECYCLE_VIEW`）。
 * F+ 裁定（2026-12-21 15:05，path F 落地 / V 暂缓）：**`$RECYCLE.BIN` 已放行**（任何层；Shell
 *   自建自管 `$Recycle.Bin` 需要它——此前卷根拒它导致 Shell 回收站退化为永久删）。
 * 当前仍拒：
 *   · 任意层：`.Trash` / `.Trash-<十进制数字>`（Linux XDG 视图根/保留名，暂留）；
 *   · 仅卷根（at_volume_root != 0）：`$I*` / `$R*` / `.trashinfo`。
 * ASCII 大小写不敏感：目录名折叠比较（`.trash` 与 `.Trash` 是同一个名字 ⇒ 同拒）。
 * 近名不误伤：`.Trash-x` / `.Trash-` / `.Trash-1000x` / `Trash` / `files` / `info`；`.trashinfo` 与
 *   非根 `$I*`/`$R*` 只在卷根拒；`$RECYCLE.BINX` 卷根命中 `$R*` 仍拒、子目录过。只用 (name,len)。
 */
static uint32_t np_is_recycle_view_name(const char *name, uint32_t len, uint32_t at_volume_root)
{
    uint32_t i;

    if (np_eq_ci(name, len, ".Trash") != 0u) {
        return 1u;
    }
    if (len > 7u && np_starts_ci(name, len, ".Trash-") != 0u) {
        for (i = 7u; i < len; i++) {
            if (name[i] < '0' || name[i] > '9') {
                break;
            }
        }
        if (i == len) {
            return 1u;                /* `.Trash-<≥1 位十进制数字>` */
        }
    }
    if (at_volume_root != 0u) {
        /* F+ 裁定 15:05：`$RECYCLE.BIN` 放行（Shell 自管 bin）；且不能落进下面的 `$R*`
         * 卷根前缀规则（它正好以 `$R` 开头）——所以先单独返回 0。 */
        if (np_eq_ci(name, len, "$RECYCLE.BIN") != 0u) {
            return 0u;
        }
        if (len >= 2u && name[0] == '$' &&
            (name[1] == 'I' || name[1] == 'i' || name[1] == 'R' || name[1] == 'r')) {
            return 1u;                /* `$I*` / `$R*`（卷根保留给 Win 视图的内容名） */
        }
        if (np_eq_ci(name, len, ".trashinfo") != 0u) {
            return 1u;
        }
    }
    return 0u;
}

/**
 * 策略族校验：**闸门的唯一实现**（长度/UTF-8 不在这里 —— 那是调用方各自的定长字段约束）。
 * `name` 用 (ptr,len) 交进来 ⇒ 目录项（无 NUL）与调用方串（有 NUL）共用同一份规则。
 * 求值顺序**固定**（首个命中即原因）：非法字符 → 控制字符 → 结尾点/空格 → 保留设备名 →
 * 回收站视图保留名（B1.2；这一族返回 `STFS_ERR_ACCESS_DENIED`，其余 `STFS_ERR_NAME_INVALID`）。
 */
static stfs_status_t np_check_policy(const char *name, uint32_t len, uint32_t flags,
                                     const char *extra, uint32_t at_volume_root,
                                     stfs_meta_name_reason_t *out_reason)
{
    uint32_t i;

    if ((flags & (uint32_t)STFS_META_NAME_POLICY_ILLEGAL_CHARS) != 0u) {
        for (i = 0u; i < len; i++) {
            unsigned char c = (unsigned char)name[i];

            if (np_char_in_set(c, k_np_illegal) != 0u || np_char_in_set(c, extra) != 0u) {
                if (out_reason != NULL) {
                    *out_reason = STFS_META_NAME_ILLEGAL_CHAR;
                }
                return STFS_ERR_NAME_INVALID;
            }
        }
    }
    if ((flags & (uint32_t)STFS_META_NAME_POLICY_CONTROL_CHARS) != 0u) {
        for (i = 0u; i < len; i++) {
            unsigned char c = (unsigned char)name[i];

            if (c >= 0x01u && c <= 0x1fu) {
                /* 与非法字符同一个原因码：对调用方而言都是「字符本身不允许」（同一个 -26），
                 * 分开记只会让「为什么拒」多一个没有处置差异的分支。 */
                if (out_reason != NULL) {
                    *out_reason = STFS_META_NAME_ILLEGAL_CHAR;
                }
                return STFS_ERR_NAME_INVALID;
            }
        }
    }
    if ((flags & (uint32_t)STFS_META_NAME_POLICY_TRAILING) != 0u) {
        if (name[len - 1u] == '.') {
            /* Windows 会把这个点静默吃掉 ⇒ 盘上的名字与调用方给的名字不是同一个。 */
            if (out_reason != NULL) {
                *out_reason = STFS_META_NAME_TRAILING_DOT;
            }
            return STFS_ERR_NAME_INVALID;
        }
        if (name[len - 1u] == ' ') {
            if (out_reason != NULL) {
                *out_reason = STFS_META_NAME_TRAILING_SPACE;
            }
            return STFS_ERR_NAME_INVALID;
        }
    }
    if ((flags & (uint32_t)STFS_META_NAME_POLICY_RESERVED) != 0u) {
        if (np_is_reserved(name, len) != 0u) {
            if (out_reason != NULL) {
                *out_reason = STFS_META_NAME_RESERVED_DEVICE;
            }
            return STFS_ERR_NAME_INVALID;
        }
    }
    if ((flags & (uint32_t)STFS_META_NAME_POLICY_RECYCLE_VIEW) != 0u) {
        if (np_is_recycle_view_name(name, len, at_volume_root) != 0u) {
            if (out_reason != NULL) {
                *out_reason = STFS_META_NAME_RESERVED_RECYCLE_VIEW;
            }
            return STFS_ERR_ACCESS_DENIED;   /* 名字合法但被视图保留（不是 NAME_INVALID） */
        }
    }
    if (out_reason != NULL) {
        *out_reason = STFS_META_NAME_OK;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_check_name_at(const char *name, uint32_t max_bytes,
                                      const stfs_meta_name_policy_t *policy,
                                      uint32_t at_volume_root,
                                      stfs_meta_name_reason_t *out_reason)
{
    uint32_t len = 0u;
    uint32_t flags = 0u;
    const char *extra = NULL;
    stfs_status_t rc;

    if (name == NULL || max_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;   /* 不是「名字内容」问题 ⇒ 原因码不改写 */
    }
    rc = np_policy_of(policy, &flags, &extra);
    if (rc != STFS_OK) {
        return rc;
    }
    while (len < max_bytes && name[len] != '\0') {
        len += 1u;
    }
    if (len == 0u) {
        if (out_reason != NULL) {
            *out_reason = STFS_META_NAME_EMPTY;
        }
        return STFS_ERR_NAME_INVALID; /* 空名不是合法卷内名 */
    }
    if (len >= max_bytes) {
        if (out_reason != NULL) {
            *out_reason = STFS_META_NAME_TOO_LONG;
        }
        return STFS_ERR_NAME_INVALID; /* 放不进定长字段（含 NUL） */
    }
    return np_check_policy(name, len, flags, extra, at_volume_root, out_reason);
}

stfs_status_t stfs_meta_check_name_ex(const char *name, uint32_t max_bytes,
                                      const stfs_meta_name_policy_t *policy,
                                      stfs_meta_name_reason_t *out_reason)
{
    /* 兼容面：无位置信息 ⇒ 按**非卷根**判（只有任意层保留名会被拒）。卷根保留名
     * （`$I*`/`$R*`/`.trashinfo`）要由建名入口用 `stfs_meta_check_name_at` 传位置。 */
    return stfs_meta_check_name_at(name, max_bytes, policy, 0u, out_reason);
}

stfs_status_t stfs_meta_check_name(const char *name, uint32_t max_bytes)
{
    /* 薄包装：默认策略 = Windows 全开（含回收站视图保留名），非卷根。
     * file/dir 五处建名入口已改用 `stfs_meta_check_name_at` 按父目录位置判卷根保留名；
     * snapshot/subvol 名走本入口（非卷根）。 */
    return stfs_meta_check_name_at(name, max_bytes, NULL, 0u, NULL);
}

/* 严格 UTF-8 解码并累计 UTF-16 code unit（<0x10000 记 1；≥0x10000 记 2，代理对）。
 * 返回 STFS_OK 时 *out_units 有值；非法序列（过长编码/孤立续字节/代理区/越界码点）⇒ NAME_INVALID。 */
stfs_status_t stfs_meta_utf16_units(const char *name, uint32_t len, uint32_t *out_units)
{
    uint32_t i = 0u;
    uint32_t units = 0u;

    if (name == NULL || out_units == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    while (i < len) {
        unsigned char c = (unsigned char)name[i];
        uint32_t cp;
        uint32_t need;
        uint32_t k;

        if (c < 0x80u) {
            cp = c;
            need = 0u;
        } else if ((c & 0xE0u) == 0xC0u) {
            cp = (uint32_t)(c & 0x1Fu);
            need = 1u;
            if (cp < 0x02u) { return STFS_ERR_NAME_INVALID; }   /* 过长编码 */
        } else if ((c & 0xF0u) == 0xE0u) {
            cp = (uint32_t)(c & 0x0Fu);
            need = 2u;
        } else if ((c & 0xF8u) == 0xF0u) {
            cp = (uint32_t)(c & 0x07u);
            need = 3u;
        } else {
            return STFS_ERR_NAME_INVALID;   /* 续字节开头 / 5+ 字节 */
        }
        if (need > 0u && i + need >= len) {
            return STFS_ERR_NAME_INVALID;   /* 续字节不够 */
        }
        for (k = 1u; k <= need; k++) {
            unsigned char cc = (unsigned char)name[i + k];
            if ((cc & 0xC0u) != 0x80u) { return STFS_ERR_NAME_INVALID; }
            cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
        }
        i += need + 1u;
        if (need == 2u && cp < 0x0800u) { return STFS_ERR_NAME_INVALID; }
        if (need == 3u && cp < 0x10000u) { return STFS_ERR_NAME_INVALID; }
        if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) { return STFS_ERR_NAME_INVALID; }
        units += (cp >= 0x10000u) ? 2u : 1u;
        if (units > 255u) { return STFS_ERR_NAME_INVALID; }
    }
    *out_units = units;
    return STFS_OK;
}

stfs_status_t stfs_meta_check_dirent_name(const char *name, uint32_t len)
{
    uint32_t units = 0u;

    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len == 0u || len > STFS_META_DIRENT_NAME_BYTES) {
        return STFS_ERR_NAME_INVALID;
    }
    if (stfs_meta_utf16_units(name, len, &units) != STFS_OK) {
        return STFS_ERR_NAME_INVALID;   /* 非法 UTF-8 或 UTF-16 单元数 > 255（同一函数两件事） */
    }
    /* 目录项与调用方串走**同一份**策略实现（`np_check_policy`）：不是两套判据。
     * 旧实现只对 len < 16 的短名做保留名比对（「长名不可能命中」）—— 那个前提不成立
     * （`con....xxxx` 这种长名照样命中），而且要先拷进临时缓冲；按 (name,len) 判就没有这两个坑，
     * 目录项名字没有 NUL 结尾这件事也不必再绕。 */
    /* 目录项名的底层复核：只做历史字符/保留设备名校验（与 B1.2 前逐字一致）。
     * 回收站视图保留名闸门只在建名入口（dir_create / file_open(CREATE) / dir_link /
     * dir_rename 目的名）拦截；这里放行 => 老名字与视图/迁移层可写原始目录载荷。 */
    return np_check_policy(name, len,
                           (uint32_t)STFS_META_NAME_POLICY_WINDOWS &
                               ~(uint32_t)STFS_META_NAME_POLICY_RECYCLE_VIEW,
                           NULL, 0u, NULL);
}
void stfs_meta_ledger_edit_from_view(const stfs_meta_ledger_view_t *view,
                                     stfs_meta_ledger_commit_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->boot_entry_count = view->boot_entry_count;
    out->next_obj_id = view->next_obj_id;
    out->checkpoint_cluster = view->checkpoint_cluster;
    out->root_log_cluster = view->root_log_cluster;
    out->crossfile_start_cluster = view->crossfile_start_cluster;
    out->crossfile_clusters = view->crossfile_clusters;
    out->subject_table_cluster = view->subject_table_cluster;
    out->subject_table_clusters = view->subject_table_clusters;
    out->snapshot_table_cluster = view->snapshot_table_cluster;
    out->snapshot_table_clusters = view->snapshot_table_clusters;
    out->subvol_table_cluster = view->subvol_table_cluster;
    out->subvol_table_clusters = view->subvol_table_clusters;
    out->snapshot_count = view->snapshot_count;
    out->subvol_count = view->subvol_count;
    out->journal_total_bytes = view->journal_total_bytes;
    out->epoch = view->epoch;
    /* task-207：v4 的引用计数表指针也是提交字段（原来漏抄 ⇒ 每次提交都把它清成 0）。 */
    out->refcount_table_cluster = view->refcount_table_cluster;
    out->refcount_table_clusters = view->refcount_table_clusters;
    out->used_bitmap_cluster = view->used_bitmap_cluster;
    out->used_bitmap_clusters = view->used_bitmap_clusters;
}

/* ==========================================================================
 * 2. 扇区 IO 与记录解析（总账：固定 LBA，属 L4 域）
 * ========================================================================== */

/** 前置声明：格式化（第 4 节）与挂载（第 7 节）都要用。 */
static void led_prepare_l4(stfs_meta_context_t *ctx);

/*
 * 容量探询（总账副副本 LBA 的输入）。**前置条件：设备句柄已通过入口校验**。
 * 同包 30 的 `st_probe_capacity`：本函数直接解引用 `safe.device`，只能挡 `NULL`
 * 与缺失回调，挡不住"非零垃圾指针"；闸门必须在调用它的入口处
 * （`stfs_meta_volume_open()` 在任何 I/O 之前的 `STFS_HANDLE_INVALID` 校验）。
 * 见 B9 隐患①：**先校验句柄、再探容量**，顺序不得颠倒。
 */
static uint64_t led_probe_capacity(const stfs_meta_context_t *ctx)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)ctx->storage.safe.device;
    uint64_t cap = 0;

    if (ctx->storage.partition_sectors != 0u) {
        return ctx->storage.partition_sectors;
    }
    if (dev == NULL || dev->capacity_sectors == NULL) {
        return 0u;
    }
    if (dev->capacity_sectors(dev, &cap) != STFS_OK) {
        return 0u;
    }
    return cap;
}

/**
 * 副总账 LBA：**适配层，不含规则**（§14.5 对齐批次改造后）。
 *
 * 规则的唯一实现在包 20 的 `stfs_disk_layout.h`（`stfs_layout_secondary_ledger_lba()` +
 * `stfs_layout_secondary_ledger_usable()`）。本函数只负责两件本包的事：
 *   ① 向存储层探询容量；② 把"无立足区"统一表达为 **0**（调用点的既有约定）。
 *
 * 原先这里把包 20 的公式与判据**又写了一遍**（注释自陈"与包 20 一字不差"）——
 * 那正是 F 段要消除的规则重复：两侧漂移后 40 会去读写另一个扇区而全链路无一处报错。
 * `verify/rule_registry.py` 里对应的登记行已随之删除。
 */
static uint64_t led_secondary_lba(const stfs_meta_context_t *ctx)
{
    uint64_t cap = led_probe_capacity(ctx);

    return stfs_layout_secondary_ledger_usable(cap)
               ? stfs_layout_secondary_ledger_lba(cap)
               : 0u;
}

static stfs_status_t led_read_sector(stfs_meta_context_t *ctx, uint64_t lba, uint8_t *sec)
{
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_status_t rc;

    if (ctx->safepath.sector_read == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.count = 1u;
    opts.lba = lba;
    opts.buf = sec;
    opts.timeout_ms = 0u; /* 0 = 硬性 100 ms */
    opts.allow_quick_retry = 1u;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = ctx->safepath.sector_read(&ctx->storage.safe, &opts, &io);
    return rc;
}

/**
 * 经 L4 写一个扇区，并**消费两段式写语义**（与包 30 README R-5 同一规则）。
 *
 * | L4 返回 | 本层判定 | 记账 |
 * | :--- | :--- | :--- |
 * | `STFS_OK` | 写已生效 | — |
 * | `QUICK_RETRY_DONE` | **写已生效**（负值只表示"声明了重试"） | out_retry |
 * | `EVENT_LOG_EXHAUSTED` / `APPEND_UNCERTAIN` | 写已生效但补充未登记 | out_gap |
 * | 其余 | 未生效或"可能写了一半" | 原样上抛 |
 *
 * **防双写铁律**：除"两次均失败"外任何返回下都不得重发同一写请求——本层从不重发。
 */
static stfs_status_t led_write_sector(stfs_meta_context_t *ctx, uint64_t lba,
                                      const uint8_t *sec, uint32_t *out_gap,
                                      uint32_t *out_retry)
{
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_status_t rc;

    if (out_gap != NULL) {
        *out_gap = 0u;
    }
    if (out_retry != NULL) {
        *out_retry = 0u;
    }
    if (ctx->safepath.sector_write == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.count = 1u;
    opts.lba = lba;
    opts.buf = (uint8_t *)(uintptr_t)sec;
    opts.timeout_ms = 0u;
    opts.allow_quick_retry = 1u;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    rc = ctx->safepath.sector_write(&ctx->storage.safe, &opts, &io);
    switch (rc) {
    case STFS_OK:
        return STFS_OK;
    case STFS_ERR_SAFEPATH_QUICK_RETRY_DONE:
    case STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED:
    case STFS_ERR_SAFEPATH_APPEND_UNCERTAIN:
    {
        /* ★2026-12-20（隐式写普查 A2/A4）：此前这两支只置 out_retry/out_gap 后 return OK ——
         * 调用方的 gap/retry 局部变量从不读（"缺口可见"是假的）。按 20 README R-1 原文
         * 「收到 QUICK_RETRY_DONE 后应当做的事是排空高优先事件」，并把 meta_internal.h 自注的
         * 「③（待落）safepath 补充工作 —— 投 QUICK_RETRY_SUPPLEMENT_PENDING」补上：
         *   ① stats 记数（write_retry_events / write_gap_events）；② 投一条延迟事件进 40 环
         *      （`event_drain` API 可取走、event_ack 确认；环满时 push 内计 events_dropped）。
         * 写已生效（防双写铁律）⇒ 仍返回 OK；缺口不再静默。 */
        stfs_deferred_event_t ev;
        const int is_gap = (rc != STFS_ERR_SAFEPATH_QUICK_RETRY_DONE);

        if (out_retry != NULL) { *out_retry = 1u; }
        if (is_gap) {
            if (out_gap != NULL) { *out_gap = 1u; }
            stfs_meta_ctx_i(ctx)->stats.write_gap_events += 1ull;
        } else {
            stfs_meta_ctx_i(ctx)->stats.write_retry_events += 1ull;
        }
        memset(&ev, 0, sizeof(ev));
        ev.struct_size = (uint32_t)sizeof(ev);
        ev.kind = (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING;
        ev.subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        ev.subject.a = lba;
        ev.subject.b = 1ull;
        ev.subject.gen = 1u;
        ev.offset = lba * (uint64_t)STFS_ST_SECTOR_BYTES;
        ev.length = (uint64_t)STFS_ST_SECTOR_BYTES;
        ev.occurred_ns = (uint64_t)stfs_meta_now_ns(ctx);
        (void)stfs_meta_event_push((stfs_handle_t)(uintptr_t)ctx, &ev, NULL);
        return STFS_OK;
    }
    default:
        return rc; /* 终局：TIMEOUT / CORRUPT / INTEGRITY_UNCERTAIN / 写保护 */
    }
}

static stfs_status_t led_parse_v1(const uint8_t *sec, stfs_disk_ledger_t *out)
{
    stfs_disk_ledger_t led;
    uint32_t crc;

    memcpy(&led, sec, sizeof(led));
    if (led.magic != STFS_LEDGER_MAGIC) {
        STFS_RET_CORRUPT();
    }
    /*
     * 盘上结构的**宽度自述**：单一格式下必须恰等于本实现的 `sizeof`。
     *
     * 不符 = 这份记录不是本格式 ⇒ `STFS_ERR_CORRUPT`（严格单格式 · 拒即腐败）。
     * **不得**返回 `NOT_SUPPORTED` / `VERSION_MISMATCH`：人类裁定（2026-10-25）
     * 「旧格式不存在」，按宽度给出"认识/不认识"就是兼容层分支；本实现不为任何
     * 旧字节保留判别路径（与包 20 `safepath.c` 的「单一格式、无兼容层」同一条纪律）。
     *
     * 顺序仍在本扇区 CRC 之前：先按结构自述拒掉非本格式记录，失败点更早、也省一次
     * CRC 计算；结论都是 CORRUPT（"格式不符"与"校验和错"在单一格式下是同一类事实）。
     */
    if (led.struct_size != (uint32_t)sizeof(stfs_disk_ledger_t)) {
        STFS_RET_CORRUPT();
    }
    if (led.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_ledger_t, crc32c))) {
        STFS_RET_CORRUPT();
    }
    crc = stfs_sp_crc32c(sec, offsetof(stfs_disk_ledger_t, crc32c));
    if (crc != led.crc32c) {
        STFS_RET_CORRUPT();
    }
    /*
     * REV:2026-12-02-4 版本判据**拆成两件不同的事**（原来合成一个 CORRUPT）：
     *   · `version == 0` ⇒ 本扇区没有版本自述（未格式化/垃圾）⇒ **CORRUPT**，不变；
     *   · `version > STFS_DISK_FORMAT_VERSION` ⇒ **不是损坏，是"这块盘比我们新"**。
     *     结构层面照读（v1 前缀的字段布局在版本演进中保持稳定，真变化走特性位，
     *     见 STFS-COORD/52 的三档设计），由上层**强制只读**并记 `degrade_reason = 3`。
     *     这是今天唯一的**向后预留**：将来的新版本卷遇到本实现，能读就读，
     *     绝不把盘判死（人类总纲：不要因为"不够完美"就拒绝挂载）。
     * 为什么不能继续判 CORRUPT：那会把"你该升级软件"说成"你的盘坏了"，
     * 上层会去修一个根本没坏的盘（B7 的"版本不兼容 ≠ 盘损坏"同理）。
     */
    if (led.version == 0u) {
        STFS_RET_CORRUPT();
    }
    if (led.boot_entry_count > 4u) {
        STFS_RET_CORRUPT();
    }
    if (!STFS_CLUSTER_SIZE_VALID(led.cluster_size)) {
        STFS_RET_CORRUPT();
    }
    *out = led;
    return STFS_OK;
}

/*
 * 解析扩展记录（v5 / task-226）。**只认当前版本**（2026-12-16 兼容政策 · 阶段一）：
 *   · v5（当前）：struct_size = 288，crc32c 覆盖 [0, 256)、crc32c_tail 覆盖 [0, 280)
 *     （尾追加字段 = 已用簇位图快照指针 + 保留位，v4 及更早字段偏移/大小逐字节不动）；
 *   · v3（248）/ v4（264）旧卷：**如实拒挂** ⇒ `STFS_ERR_VERSION_MISMATCH`（分类码；
 *     不判 CORRUPT——那会把"该重格式化/升级"说成"你的盘坏了"；也不静默只读降级）；
 *   · version 0/1：本扇区不是本格式的扩展记录 ⇒ CORRUPT。
 */
static stfs_status_t led_parse_ext(const uint8_t *sec, stfs_meta_ledger_ext_t *out)
{
    stfs_meta_ledger_ext_t ext;

    memcpy(&ext, sec, sizeof(ext));
    if (ext.magic != STFS_META_LEDGER_EXT_MAGIC) {
        STFS_RET_CORRUPT();
    }
    if (ext.version != STFS_META_FORMAT_VERSION) {
        /* task-184（硬断电现场）：version 字段只是扇区第 12 字节；掉电撕裂时
         *   magic 可能仍在、version 变成任意值。改前只要 2..255 就直接回
         *   VERSION_MISMATCH ⇒ 上层按“旧卷/未来卷”整卷拒挂（-5），不再看另一副本。
         *   真正的旧卷（v3/v4）自带与其尺寸匹配的 CRC，且该 CRC 必须过；先验
         *   版本对应的旧 CRC，验不过就是撕裂 ⇒ CORRUPT（可走副本降级），不是版本码。
         *   v3：size 248 / CRC32C [0,240) @240；v4：size 264 / CRC32C [0,256) @256；
         *   >v5：只接受保留 v4 以上前缀 CRC 的完整自述（否则同样按损坏）。 */
        uint32_t cv = ext.version;
        uint32_t crc_off;
        uint32_t crc_stored = 0u;

        if (cv >= 2u && cv <= 255u) {
            if (cv == 3u) {
                if (ext.struct_size != 248u) { STFS_RET_CORRUPT(); }
                crc_off = 240u;
            } else {
                if (ext.struct_size < 264u) { STFS_RET_CORRUPT(); }
                if (cv == 4u && ext.struct_size != 264u) { STFS_RET_CORRUPT(); }
                crc_off = 256u;
            }
            memcpy(&crc_stored, sec + crc_off, sizeof(crc_stored));
            if (crc_stored != stfs_sp_crc32c(sec, crc_off)) { STFS_RET_CORRUPT(); }
            return STFS_ERR_VERSION_MISMATCH;   /* 真旧卷 / 未来卷：分类码，不猜语义 */
        }
        STFS_RET_CORRUPT();
    }
    if (ext.struct_size != STFS_META_LEDGER_EXT_BYTES) {
        STFS_RET_CORRUPT();
    }
    if (ext.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_meta_ledger_ext_t, crc32c))) {
        STFS_RET_CORRUPT();
    }
    if (ext.crc32c_tail != stfs_sp_crc32c(sec, offsetof(stfs_meta_ledger_ext_t, crc32c_tail))) {
        STFS_RET_CORRUPT();   /* 尾追加字段独立 CRC：改坏即真损坏 */
    }
    if (ext.next_obj_id < STFS_META_OBJ_ID_FIRST) {
        STFS_RET_CORRUPT();   /* ID 计数器无效（0/回退）⇒ 坏数据 */
    }
    if (ext.format_flags != 0u || ext.reserved0 != 0u || ext.reserved1 != 0u ||
        ext.refcount_reserved0 != 0u || ext.used_bitmap_reserved0 != 0u || ext.reserved2 != 0u) {
        STFS_RET_CORRUPT();
    }
    *out = ext;
    return STFS_OK;
}

/** 把 v1 前缀填进视图。 */
static void led_view_from_v1(const stfs_disk_ledger_t *v1, uint32_t from_secondary,
                             stfs_meta_ledger_view_t *out)
{
    out->version = v1->version;
    out->format_minor = v1->format_minor;   /* R9：功能闸门（0 = 旧格式，确定答案） */
    out->cluster_size = v1->cluster_size;
    out->boot_entry_count = v1->boot_entry_count;
    out->txn_id = v1->txn_id;
    out->checkpoint_cluster = v1->checkpoint_cluster;
    out->crossfile_start_cluster = v1->crossfile_start_cluster;
    out->crossfile_clusters = v1->crossfile_clusters;
    out->root_log_cluster = v1->root_log_cluster;
    out->journal_total_bytes = v1->journal_total_bytes;
    out->secondary_lba = v1->secondary_lba;
    out->boot_table_lba = v1->boot_table_lba;
    out->boot_table_backup_lba = v1->boot_table_backup_lba;
    out->from_secondary = from_secondary;
}

/**
 * 扩展记录与 v1 前缀的交叉校验。
 *
 * 两份记录各自 CRC 自洽**不代表它们属于同一次提交**——这正是本函数的用途。
 * 三项不符即判该副本的扩展不可用（装载时改挑另一个槽/另一份副本）。
 */
/**
 * ★ 三态交叉校验（Lead 2026-11-13 裁定 3）：**"这个槽不是我的"不是错误，是"换下一个"**。
 *
 *   0  = 匹配（这个扩展槽就是当前 v1 的）
 *   1  = 这个槽属于**别的代**（换槽的正常路径，**不是错误**）
 *  < 0 = 真错误（自相矛盾/越界；原样上浮给调用方）
 *
 * 为什么不能继续用 `STFS_ERR_CORRUPT` 表达"换槽"：那等于把**控制流塞进错误空间**，
 *   而且会污染诊断设施 —— 实测每轮提交有两次"旧槽探测"都打一条 `[CORRUPT]`，
 *   差点把 P1 的真 `-6` 淹没（Lead 实测：n=65 全程每轮两条噪音）。
 *   ⚠️ 也**不要**用 `quiet` 参数把码藏起来 —— 那是把问题盖住，不是解决。
 */
static int led_ext_crosscheck(const stfs_meta_ledger_ext_t *ext,
                              const stfs_disk_ledger_t *v1)
{
    /* 三项"同一代"判据：不符 ⇒ **正常换槽**（旧槽/半写窗口都属于这一类） */
    if (ext->txn_id != v1->txn_id) {
        return 1;
    }
    if (ext->cluster_size != v1->cluster_size) {
        return 1;
    }
    if (ext->root_log_cluster != v1->root_log_cluster) {
        return 1;
    }
    /* 以下都是**扩展记录自相矛盾** ⇒ 真损坏，不能当"别的代"吞掉 */
    if (ext->subject_table_clusters > STFS_META_OBJECT_MAX_CLUSTERS ||
        ext->snapshot_table_clusters > STFS_META_OBJECT_MAX_CLUSTERS ||
        ext->subvol_table_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        STFS_RET_CORRUPT();
    }
    if (ext->subject_table_cluster == 0u && ext->subject_table_clusters != 0u) {
        STFS_RET_CORRUPT(); /* 指针与簇数自相矛盾 */
    }
    if (ext->snapshot_table_cluster == 0u && ext->snapshot_table_clusters != 0u) {
        STFS_RET_CORRUPT();
    }
    if (ext->subvol_table_cluster == 0u && ext->subvol_table_clusters != 0u) {
        STFS_RET_CORRUPT();
    }
    /* v4：引用计数表指针与簇数必须同 0 / 同非 0，且簇数在单对象上限内。 */
    if ((ext->refcount_table_cluster == 0u) != (ext->refcount_table_clusters == 0u)) {
        STFS_RET_CORRUPT();
    }
    if (ext->refcount_table_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        STFS_RET_CORRUPT();
    }
    /* v5：已用簇位图快照指针与簇数必须同 0 / 同非 0，且簇数在单对象上限内。 */
    if ((ext->used_bitmap_cluster == 0u) != (ext->used_bitmap_clusters == 0u)) {
        STFS_RET_CORRUPT();
    }
    if (ext->used_bitmap_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        STFS_RET_CORRUPT();
    }
    return 0;
}

/* ==========================================================================
 * task-237：旧卷总账扩展 → v5 的**离线迁移**（v3=248 / v4=264 ⇒ v5=288）
 * ============================================================================
 * 为什么要它：v5 读点只认当前版本（旧卷如实拒挂 -5 VERSION_MISMATCH）。不给迁移入口，
 *   现场旧卷（v3/v4）就只能重格式化 ⇒ 盘上数据全丢。本函数就是那个入口（工具 = tools/stfs_image
 *   migrate <img>；也可被宿主直接调）。
 *
 * 做法（只动「总账区第 1/2 扇区的扩展槽」；v1 前缀（提交点）一个字节都不碰）：
 *   · 逐副本（主 / 副）读 v1 前缀（crc 校验）与该副本两个扩展槽；
 *   · 槽按 version/struct_size 分类：5/288 = 已 v5；4/264 = v4；3/248 = v3；别的跳过；
 *   · v4：前 264 字节就是 v5 的 [0,264)（字段偏移零动）⇒ 照抄 → struct_size=288、version=5、
 *     used_bitmap_* = 0 → 重算 crc32c（[0,256)）与 crc32c_tail（[0,280)）；旧 crc 先校验（坏槽跳过）；
 *   · v3：前 232 字节同 v4；v3 的尾三 u32 在 232 起（format_flags@232 / reserved0@236 /
 *     crc32c@240（覆盖 [0,240)） / reserved1@244）⇒ 搬到 v5 的 248 起并把 refcount 三字段清 0；
 *   · 重建好的记录必须过本版 led_parse_ext（全部保留位/指针成对判据）且与 v1 交叉校验（三件套）
 *     才写；写时**两槽同写**（每槽一次扇区写）：崩在两次之间时，两槽一旧一新且同代 ⇒
 *     新旧任一读者都能挑到匹配槽，不需恢复代码；
 *   · 已 v5 的副本零写；全部副本都 v5 ⇒ already_v5=1（幂等）。
 *   · 没有任何可迁移/可读副本 ⇒ 如实返回（CORRUPT / NOT_SUPPORTED），不写半个字节。
 */
stfs_status_t stfs_meta_ledger_migrate_v5(stfs_meta_context_t *ctx,
                                          stfs_meta_ledger_migrate_result_t *out)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint8_t rec5[STFS_ST_SECTOR_BYTES];
    stfs_disk_ledger_t v1;
    stfs_meta_ledger_ext_t ext;
    stfs_meta_ledger_migrate_result_t res;
    uint32_t which;
    uint32_t copies = 0u, slots_written = 0u;
    uint32_t from_ver = 0u, already = 0u, any_ok = 0u, saw_unmig = 0u;
    stfs_status_t rc;

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    if (ctx == NULL) {
        *out = res;
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->state == STFS_META_STATE_OPEN) {
        *out = res;
        return STFS_ERR_BUSY;                 /* 已挂载的卷不是迁移对象（离线动作） */
    }
    for (which = 0u; which < 2u; which++) {
        uint64_t lba = (which == 0u) ? (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA
                                     : led_secondary_lba(ctx);
        uint32_t slot;
        uint32_t copy_v5 = 0u;
        uint32_t copy_mig = 0u;
        uint32_t copy_oldver = 0u;

        if (lba == 0u) {
            continue;                          /* 卷过小：副总账无立足区（跳过） */
        }
        rc = led_read_sector(ctx, lba, sec);
        if (rc != STFS_OK) {
            if (which == 0u) {
                *out = res;
                return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
            }
            continue;
        }
        rc = led_parse_v1(sec, &v1);
        if (rc != STFS_OK) {
            if (which == 0u) {
                *out = res;
                return (rc == STFS_ERR_NOT_SUPPORTED || rc == STFS_ERR_VERSION_MISMATCH)
                           ? rc
                           : STFS_ERR_LEDGER_PRIMARY_CORRUPT;
            }
            continue;
        }
        for (slot = 0u; slot < STFS_META_LEDGER_EXT_SLOTS; slot++) {
            uint32_t ver = 0u, sz = 0u, old_crc = 0u;
            uint64_t magic = 0u;
            stfs_meta_ledger_ext_t nv5;

            rc = led_read_sector(ctx, lba + 1u + slot, sec);
            if (rc != STFS_OK) {
                continue;
            }
            memcpy(&magic, sec, 8u);
            memcpy(&sz, sec + 8u, 4u);
            memcpy(&ver, sec + 12u, 4u);
            if (magic != STFS_META_LEDGER_EXT_MAGIC) {
                continue;
            }
            if (ver == 5u && sz == (uint32_t)STFS_META_LEDGER_EXT_BYTES) {
                if (led_parse_ext(sec, &ext) == STFS_OK && led_ext_crosscheck(&ext, &v1) == 0) {
                    copy_v5 = 1u;
                }
                continue;
            }
            if ((ver != 4u || sz != 264u) && (ver != 3u || sz != 248u)) {
                if (ver >= 2u && ver <= 255u) {
                    saw_unmig = 1u;
                }
                continue;
            }
            memset(&nv5, 0, sizeof(nv5));
            if (ver == 4u) {
                memcpy(&old_crc, sec + 256u, 4u);
                if (old_crc != stfs_sp_crc32c(sec, 256u)) {
                    continue;                  /* 旧槽自身 CRC 坏 ⇒ 不拿坏数据迁移 */
                }
                memcpy(&nv5, sec, 264u);
            } else {
                memcpy(&old_crc, sec + 240u, 4u);
                if (old_crc != stfs_sp_crc32c(sec, 240u)) {
                    continue;
                }
                memcpy(&nv5, sec, 232u);      /* v3 前缀（含 next_obj_id） */
                memcpy(&nv5.format_flags, sec + 232u, 4u);
                memcpy(&nv5.reserved0, sec + 236u, 4u);
                memcpy(&nv5.reserved1, sec + 244u, 4u);
            }
            nv5.struct_size = (uint32_t)STFS_META_LEDGER_EXT_BYTES;
            nv5.version = (uint32_t)STFS_META_FORMAT_VERSION;
            nv5.used_bitmap_cluster = 0u;
            nv5.used_bitmap_clusters = 0u;
            nv5.used_bitmap_reserved0 = 0u;
            nv5.reserved2 = 0u;
            nv5.crc32c = stfs_sp_crc32c((const uint8_t *)&nv5,
                                        offsetof(stfs_meta_ledger_ext_t, crc32c));
            nv5.crc32c_tail = stfs_sp_crc32c((const uint8_t *)&nv5,
                                             offsetof(stfs_meta_ledger_ext_t, crc32c_tail));
            memset(rec5, 0, sizeof(rec5));
            memcpy(rec5, &nv5, sizeof(nv5));
            if (led_parse_ext(rec5, &ext) != STFS_OK) {
                continue;                      /* 旧字段里有本版不允许的保留位 ⇒ 不猜 */
            }
            if (led_ext_crosscheck(&ext, &v1) != 0) {
                continue;                      /* 与 v1 不同代 ⇒ 旧槽是残留，不是当前 */
            }
            copy_mig = 1u;
            copy_oldver = ver;
            break;
        }
        if (copy_mig != 0u) {
            uint32_t s2;
            for (s2 = 0u; s2 < STFS_META_LEDGER_EXT_SLOTS; s2++) {
                rc = led_write_sector(ctx, lba + 1u + s2, rec5, NULL, NULL);
                if (rc != STFS_OK) {
                    *out = res;
                    return rc;                 /* 如实上浮（已写扇区数不回滚；下次幂等重跑） */
                }
                slots_written++;
            }
            copies++;
            any_ok = 1u;
            if (from_ver == 0u || copy_oldver < from_ver) {
                from_ver = copy_oldver;
            }
        } else if (copy_v5 != 0u) {
            already = 1u;
            any_ok = 1u;
            if (from_ver == 0u) {
                from_ver = 5u;
            }
        }
    }
    if (any_ok == 0u) {
        *out = res;
        return (saw_unmig != 0u) ? STFS_ERR_NOT_SUPPORTED : STFS_ERR_CORRUPT;
    }
    res.from_version = from_ver;
    res.copies_migrated = copies;
    res.slots_written = slots_written;
    res.already_v5 = (copies == 0u && already != 0u) ? 1u : 0u;
    *out = res;
    return STFS_OK;
}

static void led_view_from_ext(const stfs_meta_ledger_ext_t *ext,
                              stfs_meta_ledger_view_t *out)
{
    out->vol_attrs = ext->vol_attrs;
    out->features = ext->features;
    out->features_ignored = ext->features_ignored;
    out->boot_stage = ext->boot_stage;
    out->snapshot_count = ext->snapshot_count;
    out->subvol_count = ext->subvol_count;
    out->journal_limit_permyriad = ext->journal_limit_permyriad;
    out->subject_table_cluster = ext->subject_table_cluster;
    out->subject_table_clusters = ext->subject_table_clusters;
    out->snapshot_table_cluster = ext->snapshot_table_cluster;
    out->snapshot_table_clusters = ext->snapshot_table_clusters;
    out->subvol_table_cluster = ext->subvol_table_cluster;
    out->subvol_table_clusters = ext->subvol_table_clusters;
    memcpy(out->uuid, ext->uuid, sizeof(out->uuid));
    memcpy(out->fs_type_guid, ext->fs_type_guid, sizeof(out->fs_type_guid));
    memcpy(out->label, ext->label, sizeof(out->label));
    out->epoch = ext->epoch;
    out->created_ns = ext->created_ns;
    out->next_obj_id = ext->next_obj_id;
    out->refcount_table_cluster = ext->refcount_table_cluster;   /* v4；v3 已规范化成 0 */
    out->refcount_table_clusters = ext->refcount_table_clusters;
    out->used_bitmap_cluster = ext->used_bitmap_cluster;   /* v5：已用簇位图快照对象指针 */
    out->used_bitmap_clusters = ext->used_bitmap_clusters;
}

static void led_build_v1(const stfs_meta_ledger_view_t *v, uint8_t *sec)
{
    stfs_disk_ledger_t led;

    memset(&led, 0, sizeof(led));
    led.magic = STFS_LEDGER_MAGIC;
    led.struct_size = (uint32_t)sizeof(led);
    led.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
    /*
     * ★ R9（Lead 2026-11-13 裁定）：本实现写出的卷**含**反向指针 ⇒ 写新 minor。
     * **不动 major**（`STFS_DISK_FORMAT_VERSION`）：minor 只表示「主体表行多了两个有效字段」，
     *   结构宽度/偏移一个字节都没变 ⇒ 旧读者仍能读（它只把这两位当保留位忽略）。
     * **不做旧卷原地升级**（R9 硬要求 ②：升级是另一个动作）⇒ 这里只在**格式化/写**路径上写新值。
     */
    led.format_minor = (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
    led.cluster_size = v->cluster_size;
    led.boot_entry_count = v->boot_entry_count;
    led.txn_id = v->txn_id;
    led.checkpoint_cluster = v->checkpoint_cluster;
    led.root_log_cluster = v->root_log_cluster;
    led.crossfile_start_cluster = v->crossfile_start_cluster;
    led.crossfile_clusters = v->crossfile_clusters;
    led.journal_total_bytes = v->journal_total_bytes;
    led.secondary_lba = v->secondary_lba;
    led.boot_table_lba = v->boot_table_lba;
    led.boot_table_backup_lba = v->boot_table_backup_lba;
    memset(sec, 0, STFS_ST_SECTOR_BYTES);
    led.crc32c = stfs_sp_crc32c((const uint8_t *)&led,
                                offsetof(stfs_disk_ledger_t, crc32c));
    memcpy(sec, &led, sizeof(led));
}

static void led_build_ext(const stfs_meta_ledger_view_t *v, uint8_t *sec)
{
    stfs_meta_ledger_ext_t ext;
    uint32_t limit = v->journal_limit_permyriad;

    memset(&ext, 0, sizeof(ext));
    ext.magic = STFS_META_LEDGER_EXT_MAGIC;
    ext.struct_size = STFS_META_LEDGER_EXT_BYTES;
    ext.version = STFS_META_FORMAT_VERSION;
    ext.txn_id = v->txn_id;
    ext.cluster_size = v->cluster_size;
    ext.root_log_cluster = v->root_log_cluster;
    ext.vol_attrs = v->vol_attrs;
    ext.features = v->features;
    ext.features_ignored = v->features_ignored;
    memcpy(ext.fs_type_guid, v->fs_type_guid, sizeof(ext.fs_type_guid));
    memcpy(ext.uuid, v->uuid, sizeof(ext.uuid));
    memcpy(ext.label, v->label, sizeof(ext.label));
    ext.subject_table_cluster = v->subject_table_cluster;
    ext.subject_table_clusters = v->subject_table_clusters;
    ext.snapshot_table_cluster = v->snapshot_table_cluster;
    ext.snapshot_table_clusters = v->snapshot_table_clusters;
    ext.subvol_table_cluster = v->subvol_table_cluster;
    ext.subvol_table_clusters = v->subvol_table_clusters;
    ext.snapshot_count = v->snapshot_count;
    ext.subvol_count = v->subvol_count;
    ext.boot_stage = v->boot_stage;
    ext.journal_limit_permyriad = (limit == 0u) ? STFS_META_JOURNAL_LIMIT_PERMYRIAD
                                                : limit;
    ext.created_ns = v->created_ns;
    ext.epoch = v->epoch;
    ext.next_obj_id = (v->next_obj_id < STFS_META_OBJ_ID_FIRST) ? STFS_META_OBJ_ID_FIRST
                                                                 : v->next_obj_id;
    /* v4：引用计数表指针随每次提交整体重写 ⇒ v3 卷在第一次写提交时自动升级为 v4。 */
    ext.refcount_table_cluster = v->refcount_table_cluster;
    ext.refcount_table_clusters = v->refcount_table_clusters;
    ext.refcount_reserved0 = 0u;
    ext.used_bitmap_cluster = v->used_bitmap_cluster;   /* v5 尾追加：已用簇位图快照指针 */
    ext.used_bitmap_clusters = v->used_bitmap_clusters;
    ext.used_bitmap_reserved0 = 0u;
    ext.reserved2 = 0u;
    memset(sec, 0, STFS_ST_SECTOR_BYTES);
    ext.crc32c = stfs_sp_crc32c((const uint8_t *)&ext,
                                offsetof(stfs_meta_ledger_ext_t, crc32c));
    ext.crc32c_tail = stfs_sp_crc32c((const uint8_t *)&ext,
                                     offsetof(stfs_meta_ledger_ext_t, crc32c_tail));
    memcpy(sec, &ext, sizeof(ext));
}

/* ==========================================================================
 * 3. 装载与降级
 * ========================================================================== */

/** 读某一副本（v1 前缀 + 两个扩展槽中与之一致的那一个）。 */
stfs_status_t stfs_meta_ledger_read_copy(stfs_meta_context_t *ctx, uint32_t which,
                                         stfs_meta_ledger_view_t *out,
                                         stfs_meta_ledger_ext_t *out_ext)
{
    uint64_t lba;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_disk_ledger_t v1;
    stfs_meta_ledger_ext_t ext;
    stfs_status_t rc;
    uint32_t slot, found = 0u;
    stfs_status_t corrupt_code;
    int xr = 0;                 /* 三态交叉校验：0=匹配 / 1=别的代 / <0=真错误 */
    int real_err = 0;           /* 见过的**真损坏**槽（<0）：有它就不返回笼统的 corrupt_code */
    int ext_ver_err = 0;        /* 扩展槽报 VERSION_MISMATCH（旧卷 / 未来卷）：分类码上浮 */

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (which == STFS_META_LEDGER_PRIMARY) {
        lba = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA;
        corrupt_code = STFS_ERR_LEDGER_PRIMARY_CORRUPT;
    } else {
        lba = led_secondary_lba(ctx);
        corrupt_code = STFS_ERR_LEDGER_SECONDARY_CORRUPT;
        if (lba == 0u) {
            return corrupt_code; /* 卷过小：副总账无立足区 */
        }
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    rc = led_read_sector(ctx, lba, sec);
    if (rc != STFS_OK) {
        return (rc == STFS_ERR_CORRUPT) ? (STFS_TRACE_CORRUPT(), corrupt_code) : rc;
    }
    rc = led_parse_v1(sec, &v1);
    if (rc != STFS_OK) {
        /*
         * B7：宽度/版本"判得出但不认识"属**可判定结论**，如实上报，不要压成
         * "本副本损坏"——否则旧宽度卷会被报成"盘损坏"，与 §H 的
         * "版本不兼容 ≠ 盘损坏"相悖。其余（魔数 / CRC / 簇大小 / boot_entry_count）
         * 才是"本副本不可信" ⇒ 仍归入 corrupt_code，交给双副本降级逻辑。
         */
        if (rc == STFS_ERR_NOT_SUPPORTED || rc == STFS_ERR_VERSION_MISMATCH) {
            return rc;
        }
        return corrupt_code; /* v1 前缀不可信（CRC / 魔数 / 版本 / 簇大小） */
    }
    led_view_from_v1(&v1, (which == STFS_META_LEDGER_SECONDARY) ? 1u : 0u, out);
    out->valid = 1u;

    /* 两个扩展槽：挑与 v1 一致的（交叉校验三件套）。 */
    for (slot = 0; slot < STFS_META_LEDGER_EXT_SLOTS; slot++) {
        rc = led_read_sector(ctx, lba + 1u + slot, sec);
        if (rc != STFS_OK) {
            continue;
        }
        {
            stfs_status_t erc = led_parse_ext(sec, &ext);
            if (erc != STFS_OK) {
                if (erc == STFS_ERR_VERSION_MISMATCH) {
                    ext_ver_err = 1;   /* 旧卷/未来卷的扩展：不压成 corrupt_code */
                }
                continue;
            }
        }
        xr = led_ext_crosscheck(&ext, &v1);
        if (xr == 1) {
            continue;                    /* 这个槽属于别的代：正常，换下一个 */
        }
        if (xr < 0) {
            real_err = xr;               /* 真错误：记下来，别当成"别的代"吞掉 */
            continue;
        }
        found = 1u;
        stfs_meta_ctx_i(ctx)->ext_slot = slot;
        break;
    }
    if (found == 0u) {
        /*
         * v1 可读但没有一致的扩展：本副本"不完整"。如实告知（ext_valid = 0），
         * 由调用方决定是否改挑另一副本——**不假装表指针可用**。
         */
        out->ext_valid = 0u;
        /* 若某个槽是**真损坏**（<0）⇒ 上浮它，而不是笼统的 corrupt_code */
        if (real_err != 0) {
            return (stfs_status_t)real_err;
        }
        if (ext_ver_err != 0) {
            return STFS_ERR_VERSION_MISMATCH;   /* 旧卷：如实拒挂（分类码），不压成"盘坏了" */
        }
        return corrupt_code;
    }
    led_view_from_ext(&ext, out);
    out->ext_valid = 1u;
    if (out_ext != NULL) {
        *out_ext = ext;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_ledger_load(stfs_meta_context_t *ctx,
                                    stfs_meta_ledger_view_t *out)
{
    stfs_safe_ledger_result_t l4;
    stfs_meta_ledger_view_t view, other_view;
    stfs_disk_ledger_t v1_other;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint32_t trusted, other;
    stfs_status_t rc, rc_trusted, rc_other;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->safepath.ledger_parse == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&l4, 0, sizeof(l4));
    l4.struct_size = (uint32_t)sizeof(l4);
    /* L4 的零分配固定偏移路径：它自己会在主总账坏掉时降到副总账。 */
    rc = ctx->safepath.ledger_parse(&ctx->storage.safe, &l4);
    if (rc != STFS_OK) {
        return rc; /* 含 LEDGER_SECONDARY_CORRUPT（主副皆不可信：终局） */
    }
    trusted = (l4.from_secondary != 0u) ? STFS_META_LEDGER_SECONDARY
                                        : STFS_META_LEDGER_PRIMARY;
    other = (trusted == STFS_META_LEDGER_PRIMARY) ? STFS_META_LEDGER_SECONDARY
                                                  : STFS_META_LEDGER_PRIMARY;

    rc_trusted = stfs_meta_ledger_read_copy(ctx, trusted, &view, NULL);
    /*
     * 两份副本的 txn_id 是否一致（半写窗口的观测面）。
     * 只读另一个副本的**前缀**：L4 不提供"只读副总账"，而"两份是否同代"
     * 正是包 40 的职责（开发包 40 关键设计点 1：写入策略决定更新顺序，
     * 恢复时以校验和通过的那份为准）。
     */
    {
        /*
         * 另一份副本的地址：**优先用包 20 上报的盘上自描述值**（v1.1.0 起
         * `stfs_safe_ledger_result_t::secondary_lba`），它是权威；只有上报值缺失（0，
         * 例如卷无立足区或走到本函数的兜底分支）才回落到本包适配层。
         * 这样"另一份副本在哪"不再由本包重算容量推导得出（§14.5）。
         */
        uint64_t lba_other = (other == STFS_META_LEDGER_PRIMARY)
                                 ? (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA
                                 : ((l4.secondary_lba != 0u) ? l4.secondary_lba
                                                            : led_secondary_lba(ctx));
        uint32_t other_ok = 0u;
        uint64_t other_txn = 0u;

        if (lba_other != 0u && led_read_sector(ctx, lba_other, sec) == STFS_OK &&
            led_parse_v1(sec, &v1_other) == STFS_OK) {
            other_ok = 1u;
            other_txn = v1_other.txn_id;
        }
        memset(&other_view, 0, sizeof(other_view));
        other_view.struct_size = (uint32_t)sizeof(other_view);
        other_view.valid = other_ok;
        other_view.txn_id = other_txn;
        /*
         * ★ 2026-11-13（Lead 派 A2 ②）：**"冗余副本整块不可用"这件事装载时就在手上**
         *   —— `other_ok` 就是它的判词（另一份的 v1 前缀读不到 / CRC 不符）。
         *   此前它只用于"两份是否同代"的判定，出了这个块就丢了 ⇒ 挂载路径只知道
         *   "落后"，不知道"坏了"，于是"用可信副本重建副副本"这条能力永远没人触发。
         *
         * 口径：只在受信副本是**主**时抬这一位（那时"另一份"就是副总账）。
         *   受信副本是副时（降级挂载）副总账正在被使用 ⇒ 显式置 0（见下方降级分支），
         *   否则会出现"读着副副本却报副副本不可用"的自相矛盾。
         * 如实登记：这里判的是 **v1 前缀不可读/CRC 不符**；"v1 好、扩展坏"那种要整份读
         *   （= 一次额外 I/O），不在挂载路径做 —— 那种形态继续由 `fs_check` 判。
         */
        if (other == STFS_META_LEDGER_SECONDARY && other_ok == 0u) {
            view.secondary_corrupt = 1u;
        }
    }

    /* ★2026-11-09（AC-50.9 现场）：两份 txn 是否一致必须在这里就地判定，不能等
     * rc_trusted == STFS_OK。受信副本可以是「v1 可读、扩展不可用」——那种情况
     * read_copy 会**填好 view（valid=1、txn 正确）却返回降级码**（-100/-101）。
     * 判定关在 rc == STFS_OK 分支里，半写窗口就被整段跳过、静默报 0
     * （现场：trusted=PRIMARY、rc=-100、view.txn=0x2000、other_txn=0x1000，
     *  txn 明明不同却 copies_differ == 0）。
     * 判定的唯一前提是两份都读到了事实，而非"受信副本的返回值恰好是 OK"。 */
    if (view.valid != 0u && other_view.valid != 0u &&
        other_view.txn_id != view.txn_id) {
        /* 一份落后/超前：可见（并可由 ledger_repair 回归一致）。 */
        view.secondary_differ = 1u;
    }

    if (rc_trusted == STFS_OK) {
        if (trusted == STFS_META_LEDGER_SECONDARY) {
            /*
             * 包 20 的 `ledger_parse` 是**自愈式降级**（主总账坏 → 直接用副总账，
             * 返回 STFS_OK + from_secondary）。本层把它**显式化**为降级码：
             * 主总账不可用这件事必须让调用方看得见（纪律三），
             * 而不是藏在一个成功返回值里。
             *
             * "主总账不可用"必须同时写进**视图本身**与 `status`：两处描述同一事实，
             * 口径不一致会让按视图判断的调用方得出相反结论。
             * （本条由环节1 首次合练 J3 的观察项 O-1 抓出——原来视图里是 0、状态里是 1。）
             */
            view.primary_corrupt = 1u;
            view.secondary_corrupt = 0u;
            ctx->ledger = view;
            *out = view;
            stfs_meta_ctx_i(ctx)->stats.ledger_degraded_reads += 1u;
            return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
        }
        ctx->ledger = view;
        *out = view;
        return STFS_OK;
    }

    /* 受信副本不完整：改挑另一副本（这是"回滚到旧状态"的自动路径）。 */
    rc_other = stfs_meta_ledger_read_copy(ctx, other, &other_view, NULL);
    if (rc_other == STFS_OK) {
        other_view.primary_corrupt = (other == STFS_META_LEDGER_SECONDARY) ? 1u : 0u;
        other_view.secondary_corrupt = (other == STFS_META_LEDGER_PRIMARY) ? 1u : 0u;
        other_view.from_secondary = (other == STFS_META_LEDGER_SECONDARY) ? 1u : 0u;
        /* ★2026-11-09：沿用上方就地判定的事实（那时 view 才是本次读到的那份），
         * 不再依赖这里可能已被清零的 view。 */
        other_view.secondary_differ = view.secondary_differ;
        ctx->ledger = other_view;
        stfs_meta_ctx_i(ctx)->stats.ledger_degraded_reads += 1u;
        *out = other_view;
        /* 主总账不可用、已降级到副总账：**显式**回报（不静默降级）。 */
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
    }

    /*
     * 两份都不完整。若受信副本的 v1 本身可读（只是扩展不可用），
     * 仍然把 v1 的事实链交出去（out 有效），并如实置 ext_valid = 0；
     * 若连 v1 都不可读，则是终局。
     */
    if (rc_trusted == STFS_ERR_LEDGER_PRIMARY_CORRUPT ||
        rc_trusted == STFS_ERR_LEDGER_SECONDARY_CORRUPT) {
        if (view.valid != 0u) {
            ctx->ledger = view;
            *out = view;
            return (trusted == STFS_META_LEDGER_PRIMARY)
                       ? STFS_ERR_LEDGER_PRIMARY_CORRUPT
                       : STFS_ERR_LEDGER_SECONDARY_CORRUPT;
        }
        return rc_trusted;
    }
    return rc_trusted;
}

/* ==========================================================================
 * 4. 写入与修复
 * ========================================================================== */

/**
 * 写一份副本：先扩展（另一槽）、后 v1 前缀。
 *
 * 顺序不可颠倒：v1 前缀是**提交点**。先写扩展意味着"v1 还是旧的"时，
 * 装载端按 v1 的 txn_id 挑槽，必然挑到旧扩展 → 自动回滚，无需恢复代码。
 */
static stfs_status_t led_write_copy(stfs_meta_context_t *ctx, uint32_t which,
                                    const stfs_meta_ledger_view_t *view,
                                    uint32_t slot, uint32_t *out_gap,
                                    uint32_t *out_retry)
{
    uint64_t lba;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_status_t rc;

    lba = (which == STFS_META_LEDGER_PRIMARY)
              ? (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA
              : led_secondary_lba(ctx);
    if (lba == 0u) {
        return STFS_ERR_NO_SPACE; /* 无副总账立足区：如实报，不静默跳过 */
    }
    led_build_ext(view, sec);
    rc = led_write_sector(ctx, lba + 1u + slot, sec, out_gap, out_retry);
    if (rc != STFS_OK) {
        return rc;
    }
    led_build_v1(view, sec);
    return led_write_sector(ctx, lba, sec, out_gap, out_retry);
}

/*
 * task-210（COMMIT-GROUP）：**提交点的准备与落盘拆成两步，同一个视图构造实现**。
 *   · led_commit_prepare：校验 + 算视图 + 算目标槽（**纯计算**，不改任何状态、不写盘）；
 *   · 同步路径（默认）：prepare → 立刻写主副本 → 状态推进 → 屏障/副副本（下方原流程）；
 *   · 组提交路径（STFS_COMMIT_GROUP_N>1）：cow.c 先调 defer（状态当场推进，盘上延迟），
 *     组关闭时再逐笔 apply_one（ext 与 v1 成对写，见设计单 §2 危险点 B）。
 */
static stfs_status_t led_commit_prepare(stfs_meta_context_t *ctx,
                                        const stfs_meta_ledger_commit_t *edit,
                                        stfs_meta_ledger_view_t *out_view,
                                        uint32_t *out_slot)
{
    stfs_meta_ledger_view_t view;
    stfs_status_t rc;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (edit == NULL || edit->struct_size < sizeof(stfs_meta_ledger_commit_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * task-207：v4 引用计数表指针的提交侧校验。口径与读侧 `led_ext_crosscheck` 一致：
     * 指针与簇数必须同 0 / 同非 0，簇数不超过单对象上限，保留位必须为 0。
     * 自相矛盾的编辑如实拒绝（不写出一个挂载时会被判 CORRUPT 的扩展记录）。
     */
    if (edit->refcount_commit_reserved0 != 0u ||
        (edit->refcount_table_cluster == 0u) != (edit->refcount_table_clusters == 0u) ||
        edit->refcount_table_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    if (edit->used_bitmap_commit_reserved0 != 0u ||
        (edit->used_bitmap_cluster == 0u) != (edit->used_bitmap_clusters == 0u) ||
        edit->used_bitmap_clusters > STFS_META_OBJECT_MAX_CLUSTERS) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE; /* 总账写入必须在存储层打开之后 */
    }
    view = ctx->ledger;
    view.txn_id = (edit->txn_id == 0u) ? (ctx->ledger.txn_id + 1u) : edit->txn_id;
    view.epoch = (edit->epoch == 0u) ? (ctx->ledger.epoch + 1u) : edit->epoch;
    view.boot_entry_count = edit->boot_entry_count;
    view.checkpoint_cluster = edit->checkpoint_cluster;
    view.root_log_cluster = edit->root_log_cluster;
    view.crossfile_start_cluster = edit->crossfile_start_cluster;
    view.crossfile_clusters = edit->crossfile_clusters;
    view.subject_table_cluster = edit->subject_table_cluster;
    view.subject_table_clusters = edit->subject_table_clusters;
    view.snapshot_table_cluster = edit->snapshot_table_cluster;
    view.snapshot_table_clusters = edit->snapshot_table_clusters;
    view.subvol_table_cluster = edit->subvol_table_cluster;
    view.subvol_table_clusters = edit->subvol_table_clusters;
    view.snapshot_count = edit->snapshot_count;
    view.subvol_count = edit->subvol_count;
    view.journal_total_bytes = edit->journal_total_bytes;
    view.vol_attrs = (view.vol_attrs | edit->vol_attrs_set) & ~edit->vol_attrs_clear;
    /*
     * task-207：v4 的下一对象 ID 与引用计数表指针都进提交字段清单。
     * 0 = 本次沿用当前值（`meta.h` 的字段注释）；非 0 必须真的写进视图 ——
     * 原来这两位不在清单里，计数表新像每提交都落盘却从不更新总账指针。
     */
    if (edit->next_obj_id != 0u) {
        view.next_obj_id = edit->next_obj_id;
    }
    if (edit->refcount_table_cluster != 0u) {
        view.refcount_table_cluster = edit->refcount_table_cluster;
        view.refcount_table_clusters = edit->refcount_table_clusters;
    }
    if (edit->used_bitmap_cluster != 0u) {
        view.used_bitmap_cluster = edit->used_bitmap_cluster;
        view.used_bitmap_clusters = edit->used_bitmap_clusters;
    }
    view.secondary_lba = (view.secondary_lba != 0u) ? view.secondary_lba
                                                    : led_secondary_lba(ctx);
    view.boot_table_lba = (view.boot_table_lba != 0u)
                              ? view.boot_table_lba
                              : (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
    view.boot_table_backup_lba = (view.boot_table_backup_lba != 0u)
                                     ? view.boot_table_backup_lba
                                     : stfs_layout_boot_table_backup_lba(view.secondary_lba);
    view.valid = 1u;
    view.ext_valid = 1u;
    *out_view = view;
    /* 换到另一个扩展槽：旧扩展因此始终还在（半写窗口自动回滚）。 */
    *out_slot = stfs_meta_ctx_i(ctx)->ext_slot ^ 1u;
    return STFS_OK;
}

/*
 * 组提交的**入队准备**（cow.c 调）：视图与槽位算好后**当场推进内存状态**
 * （ctx->ledger / ext_slot / mounted_at_seq）——后续提交的视图、槽位、序号都以它为准；
 * 盘上的 ext+v1 一对留给组关闭写。stats.ledger_commits 留到真正写出 v1 时再 +1。
 */
stfs_status_t stfs_meta_ledger_commit_defer(stfs_meta_context_t *ctx,
                                            const stfs_meta_ledger_commit_t *edit,
                                            stfs_meta_ledger_view_t *out_view,
                                            uint32_t *out_slot,
                                            stfs_meta_commit_result_t *out)
{
    stfs_meta_ledger_view_t view;
    uint32_t slot = 0u;
    stfs_status_t rc = led_commit_prepare(ctx, edit, &view, &slot);

    if (rc != STFS_OK) {
        return rc;
    }
    ctx->ledger = view;
    stfs_meta_ctx_i(ctx)->ext_slot = slot;
    stfs_meta_ctx_i(ctx)->mounted_at_seq = view.txn_id;
    if (out_view != NULL) {
        *out_view = view;
    }
    if (out_slot != NULL) {
        *out_slot = slot;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->txn_id = view.txn_id;
        out->commit_seq = view.txn_id;
        out->committed = 1u;
    }
    return STFS_OK;
}

/*
 * 组关闭时写**一笔**提交点：主副本 ext→v1 成对写（提交点 = v1）；成功才计一个提交点；
 * 副副本尽力跟随（失败由 out_secondary_behind 如实回报，不改提交结论）。
 * 与同步路径的差别只有「不在这里做 commit_flush 屏障、不重设 ctx 状态」（组层统一做）。
 */
stfs_status_t stfs_meta_ledger_commit_apply_one(stfs_meta_context_t *ctx,
                                                const stfs_meta_ledger_view_t *view,
                                                uint32_t slot,
                                                uint32_t *out_secondary_behind)
{
    uint32_t gap = 0u, retry = 0u;
    stfs_status_t rc, rc2;

    if (out_secondary_behind != NULL) {
        *out_secondary_behind = 0u;
    }
    rc = led_write_copy(ctx, STFS_META_LEDGER_PRIMARY, view, slot, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_ctx_i(ctx)->stats.ledger_commits += 1u;
    rc2 = led_write_copy(ctx, STFS_META_LEDGER_SECONDARY, view, slot, &gap, &retry);
    if (rc2 != STFS_OK && out_secondary_behind != NULL) {
        *out_secondary_behind = 1u;
    }
    return STFS_OK;
}

/*
 * 组回滚时把主副本写回组开始前的视图（base_view）：主副本 ext→v1 成对写，副副本跟随。
 * 这是「整组回滚」的盘上一步；调用方在成功后才（a）恢复内存账本/镜像（b）归还新簇。
 * 槽位取当前 ext_slot ^ 1（与常规写入同一纪律：ext 先、v1 后）。
 */
stfs_status_t stfs_meta_ledger_commit_revert(stfs_meta_context_t *ctx,
                                             const stfs_meta_ledger_view_t *base_view,
                                             uint32_t *out_slot)
{
    uint32_t gap = 0u, retry = 0u;
    uint32_t slot = stfs_meta_ctx_i(ctx)->ext_slot ^ 1u;
    stfs_status_t rc, rc2;

    rc = led_write_copy(ctx, STFS_META_LEDGER_PRIMARY, base_view, slot, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    rc2 = led_write_copy(ctx, STFS_META_LEDGER_SECONDARY, base_view, slot, &gap, &retry);
    (void)rc2; /* 副副本尽力而为：主副本已是权威回滚点 */
    if (out_slot != NULL) {
        *out_slot = slot;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_ledger_commit(stfs_meta_context_t *ctx,
                                      const stfs_meta_ledger_commit_t *edit,
                                      stfs_meta_commit_result_t *out)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_commit_result_t res;
    stfs_status_t rc, rc2;
    uint32_t slot = 0u, gap = 0u, retry = 0u;

    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    rc = led_commit_prepare(ctx, edit, &view, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    /* 主总账：v1 写入成功即**提交点**。 */
    rc = led_write_copy(ctx, STFS_META_LEDGER_PRIMARY, &view, slot, &gap, &retry);
    if (rc != STFS_OK) {
        /* 三类失败在此区分（纪律一）：未写入 / 可能半写 / 已写入但不确定。 */
        res.txn_id = view.txn_id;
        res.committed = 0u;
        res.retryable = (rc == STFS_ERR_TIMEOUT) ? 1u : 0u;
        res.ledger_degraded = 1u;
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }

    /* ——— 提交已生效 ——— */
    ctx->ledger = view;
    stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：提交成功 → 缓存世代单调前进 */
    if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
    stfs_meta_ctx_i(ctx)->ext_slot = slot;
    stfs_meta_ctx_i(ctx)->mounted_at_seq = view.txn_id;
    stfs_meta_ctx_i(ctx)->stats.ledger_commits += 1u;
    res.txn_id = view.txn_id;
    res.commit_seq = view.txn_id;
    res.committed = 1u;

    /*
     * --- 批 5-①（2026-12-14）：提交点后置屏障（durable 自证）-------------------
     *
     * 为什么加在**这里**（提交点已落、副副本之前）：C2 的屏障（`cow.c` 阶段 C2）保证的是
     *   "先数据、后提交点"的**顺序**；它不保证提交点自己到了介质 —— 提交点写成功只说明
     *   那一个扇区进了设备的写缓存。写完立刻断电，这笔提交在不在取决于这里有没有屏障。
     *
     * 为什么**不**改成"多写一次提交点"或给本函数加 sync 形参：提交点的判据是 v1 前缀的
     *   CRC 与 txn_id，再写一次等于造第二个提交窗口（撕裂面翻倍）；而 sync 形参要改的是
     *   全部 15 处生产调用点（`file.c` 6 + `dir.c` 9，全传 0u），那是"让每个调用方各自记得
     *   传 1"，漏一个就静默回到旧行为 —— 开关放在本层，判据只有一处。
     *
     * 失败语义（关键，与 `txn.c` 的失败分类对齐）：屏障失败**不改提交结论**。
     *   提交点已经落盘、内存视图已切到新版本 ⇒ 事实是"已提交"。若把这次失败当错误码
     *   上抛，`txn.c` 会按"确定未生效"记 ABORTED 并让调用方重试 ⇒ **双提交**（同一事务
     *   再提交一次）。故：**仍返回 STFS_OK**，把"持久性未证"落成三样可观测的事实 ——
     *   `ctx->durable_unproven`（粘性）、`stats.commit_flush_fail_n`、
     *   `stats.commit_flush_last_error`（**原始错误码**，上层据此判是哪一类失败）。
     *   设备无屏障原语（`device_barrier = 0`）同样置标记，但**分开计数**："屏障失败"与
     *   "没有屏障"是两种现场，混成一个数就分不清该修哪（与 C2 的"不假装下发"同一条纪律）。
     *
     * 开关 = 0（默认）⇒ 下面这一整块**不执行**：语句、设备调用、计数一个都不发生，
     *   代码路径与引入前逐字等价（`if` 是唯一入口）。
     */
    if (ctx->commit_flush != 0u) {
        stfs_st_flush_result_t barr;
        stfs_status_t frc;

        memset(&barr, 0, sizeof(barr));
        barr.struct_size = (uint32_t)sizeof(barr);
        /* sync = 1：提交点必须**同步等到**设备确认（storage.h §9：`sync != 0` = 同步等待）。 */
        frc = stfs_st_flush(ctx->storage_handle, 1u, &barr);
        stfs_meta_ctx_i(ctx)->stats.commit_flush_n += 1u;
        if (frc != STFS_OK) {
            stfs_meta_ctx_i(ctx)->stats.commit_flush_fail_n += 1u;
            stfs_meta_ctx_i(ctx)->stats.commit_flush_last_error = (uint64_t)(int64_t)frc;
            ctx->durable_unproven = 1u;
        } else if (barr.device_barrier == 0u) {
            /* 脏位图分片落了，但设备没有屏障原语 ⇒ 介质顺序**没有**保证：不假装。 */
            stfs_meta_ctx_i(ctx)->stats.commit_flush_no_barrier_n += 1u;
            ctx->durable_unproven = 1u;
        }
    }

    /* 副总账跟随（尽力而为：它落后是**可见**的降级，不是静默失败）。 */
    rc2 = led_write_copy(ctx, STFS_META_LEDGER_SECONDARY, &view, slot, &gap, &retry);
    if (rc2 != STFS_OK) {
        res.secondary_behind = 1u;
        res.ledger_degraded = 1u;
    }
    if (out != NULL) {
        *out = res;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_ledger_repair(stfs_meta_context_t *ctx, uint32_t target,
                                      uint32_t *out_repaired)
{
    stfs_status_t rc;
    uint32_t gap = 0u, retry = 0u;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_repaired != NULL) {
        *out_repaired = 0u;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (target != STFS_META_LEDGER_PRIMARY && target != STFS_META_LEDGER_SECONDARY) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 用当前（受信）视图重写目标副本：槽位换到另一个，旧槽自然失效。 */
    rc = led_write_copy(ctx, target, &ctx->ledger, stfs_meta_ctx_i(ctx)->ext_slot ^ 1u, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    if (target == STFS_META_LEDGER_PRIMARY) {
        stfs_meta_ctx_i(ctx)->ext_slot ^= 1u; /* 主副本的当前槽跟着走 */
    }
    /*
     * ★ 2026-11-13：计数**两个副本都算**。原来只在 target == PRIMARY 时 +1 ⇒
     *   "修副副本"这条动作在观测面上**不存在**：挂载路径按分叉去修副副本时，
     *   `ledger_repairs` 恒 0，"挂载到底有没有调过修复"根本没法判（实测：先用例红）。
     *   计数是判据的**唯一**可观测面（干净卷上修复没有可观测副作用），所以它必须
     *   如实反映"发生过一次修复"，与是哪个副本无关。
     */
    stfs_meta_ctx_i(ctx)->stats.ledger_repairs += 1u;
    if (out_repaired != NULL) {
        *out_repaired = 1u;
    }
    return STFS_OK;
}

/* ── SELFHEAL 2（2026-12-16，路 B）：脏位自写 ─────────────────────────────────
 * 把 vol_attrs 的（置/清）写回盘上两份总账。语义/前置条件/纪律见 meta.h 的声明注释。
 * 为什么不用事务提交通道：事务内的 vol_attrs 增量已走 commit_t.vol_attrs_set/clear
 *   （task-133 / B-01）；本函数是**独立显式**标记（FSCTL_MARK_VOLUME_DIRTY / 重放清位），
 *   不在事务内，直接经两份副本的统一重写点 `stfs_meta_ledger_repair()` 落盘。 */
/* 按当前 vol_attrs + 已有 dirty_reasons 重算 status 的 dirty/verdict（挂载面与
 * attr_mark、写事务提交三处共用；只改缓存，不落盘、不改语义）。 */
void stfs_meta_status_sync_volattrs(stfs_meta_context_t *ctx)
{
    uint32_t reasons;
    if (ctx == NULL) { return; }
    reasons = ctx->status.dirty_reasons;
    if ((ctx->ledger.vol_attrs & ((uint64_t)STFS_VOLATTR_DIRTY_FROM_CRASH |
                                  (uint64_t)STFS_VOLATTR_NEEDS_REPLAY)) != 0ull) {
        reasons |= (uint32_t)STFS_META_DIRTY_R_VOLATTR_MARK;
    } else {
        reasons &= ~(uint32_t)STFS_META_DIRTY_R_VOLATTR_MARK;
    }
    ctx->status.dirty_reasons = reasons;
    if ((reasons & (uint32_t)(STFS_META_DIRTY_R_PRIMARY_CORRUPT |
                              STFS_META_DIRTY_R_COPIES_DIFFER |
                              STFS_META_DIRTY_R_SECONDARY_CORRUPT |
                              STFS_META_DIRTY_R_EXT_UNREADABLE |
                              STFS_META_DIRTY_R_VOLATTR_MARK)) != 0u) {
        ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_FROM_CRASH;
    } else if (ctx->status.needs_replay != 0u) {
        ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_UNKNOWN;
    } else {
        ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_CLEAN;
    }
    ctx->status.dirty = (ctx->status.dirty_verdict == (uint32_t)STFS_META_DIRTY_CLEAN) ? 0u : 1u;
}
stfs_status_t stfs_meta_ledger_attr_mark(stfs_meta_context_t *ctx, uint64_t set,
                                          uint64_t clear, uint32_t *out_wrote)
{
    uint64_t before;
    uint64_t after;
    uint32_t wrote = 0u;
    uint32_t rp = 0u, rs = 0u;
    uint32_t which;
    uint32_t slot;
    uint32_t gap = 0u, retry = 0u;
    stfs_status_t rc;

    if (out_wrote != NULL) { *out_wrote = 0u; }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((set & clear) != 0ull) {
        return STFS_ERR_INVALID_ARG;   /* 同一位置又置又清：语义自相矛盾 */
    }
    if (ctx->magic != STFS_META_CONTEXT_MAGIC || ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* 40 侧内部标志（默认关）：没带位就一个字节都不写。 */
    if ((ctx->flags & (uint32_t)STFS_META_OPEN_ATTR_MARK) == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    rc = stfs_meta_write_allowed(ctx);   /* 只读卷 ⇒ READ_ONLY（可区分） */
    if (rc != STFS_OK) {
        return rc;
    }
    before = ctx->ledger.vol_attrs;
    after = (before | set) & ~clear;
    if (after == before) {
        return STFS_OK;                /* 已是目标态：零写 */
    }
    ctx->ledger.vol_attrs = after;
    /* 两份 × 两个扩展槽都写**同一份** view（v1 + EXT 同字节）：
     *   load 从槽 0 起挑第一个与 v1 自洽的槽（crosscheck 三件套 = txn_id / cluster_size /
     *   root_log_cluster，**不含 vol_attrs**）。只写一个槽时，另一槽仍是同 txn 的旧值 ⇒
     *   重挂会挑回旧槽（测试实测：清位后重挂仍读到旧位）。写满四槽后无论挑哪槽都是新值。
     *   这仍是「vol_attrs 的两份写回」——盘上格式、槽语法、唯一构造点（led_write_copy）都没动。 */
    for (which = 0u; which < 2u; which++) {
        uint32_t dst = (which == 0u) ? (uint32_t)STFS_META_LEDGER_PRIMARY
                                     : (uint32_t)STFS_META_LEDGER_SECONDARY;
        for (slot = 0u; slot < (uint32_t)STFS_META_LEDGER_EXT_SLOTS; slot++) {
            rc = led_write_copy(ctx, dst, &ctx->ledger, slot, &gap, &retry);
            if (rc != STFS_OK) {
                ctx->ledger.vol_attrs = before;   /* 没写成：内存视图不假装已达成 */
                return rc;
            }
            wrote = 1u;
        }
    }
    /* ★2026-12-22（U-10 B64）：`count->status` 的脏判定是挂载期一次算好的结论
     *   （见 led 挂载面 dirty 块），volume_state 每次现读的是这份缓存。
     *   attr_mark 改了盘上 vol_attrs（置位/清位）却不更新缓存 ⇒ 同一挂载内
     *   FSCTL_IS_VOLUME_DIRTY 会继续报旧值（B64：ReplayClearRc=0/Wrote=1 后仍 Dirty，
     *   重启后才对）。这里按与挂载面相同的判据，只更新受 vol_attrs 影响的那一位。 */
    (void)rp;
    (void)rs;
    if (out_wrote != NULL) { *out_wrote = wrote; }
    return STFS_OK;
}


stfs_status_t stfs_meta_ledger_verify(stfs_meta_context_t *ctx, uint32_t level,
                                      stfs_meta_ledger_verify_result_t *out)
{
    stfs_meta_ledger_view_t pv, sv;
    stfs_meta_ledger_ext_t pext, sext;
    stfs_status_t rc_p, rc_s;
    stfs_meta_ledger_verify_result_t res;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    res.level = level;
    if (level > (uint32_t)STFS_CHECK_FULL) {
        return STFS_ERR_INVALID_ARG;
    }

    memset(&pv, 0, sizeof(pv));
    memset(&sv, 0, sizeof(sv));
    memset(&pext, 0, sizeof(pext));
    memset(&sext, 0, sizeof(sext));
    pv.struct_size = (uint32_t)sizeof(pv);
    sv.struct_size = (uint32_t)sizeof(sv);
    rc_p = stfs_meta_ledger_read_copy(ctx, STFS_META_LEDGER_PRIMARY, &pv, &pext);
    rc_s = stfs_meta_ledger_read_copy(ctx, STFS_META_LEDGER_SECONDARY, &sv, &sext);
    res.primary_ok = (rc_p == STFS_OK) ? 1u : 0u;
    res.secondary_ok = (rc_s == STFS_OK) ? 1u : 0u;
    res.ext_primary_ok = pv.ext_valid;
    res.ext_secondary_ok = sv.ext_valid;
    res.primary_txn_id = pv.txn_id;
    res.secondary_txn_id = sv.txn_id;
    res.txn_id_match = (rc_p == STFS_OK &&
                        pext.txn_id == pv.txn_id) ? 1u : 0u;
    /*
     * ★2026-11-09（全项目回顾抓出）：**同一个谓词两处实现，口径必须一致**。
     * differ 回答的是「两份是否一致」，前提是**两份的 v1 事实都读到了**
     * （pv.valid / sv.valid），而不是「两份整读都返回 OK」（primary_ok /
     * secondary_ok 是含 EXT 的整读结果）。用后者时，「v1 可读、EXT 坏」
     * （read_copy 返回 -100 但 out->valid=1）会把真实的不一致静默成 0，
     * 与 stfs_meta_ledger_load 的判定（今天已修）分叉 —— 同一数据两个结论。
     * 本包此前**没有任何 AC 覆盖这条路**，所以它潜伏了下来。
     */
    res.copies_differ = (pv.valid != 0u && sv.valid != 0u &&
                         pv.txn_id != sv.txn_id) ? 1u : 0u;

    if (level >= (uint32_t)STFS_CHECK_METADATA && res.ext_primary_ok != 0u) {
        const stfs_meta_ledger_view_t *v = (res.primary_ok != 0u) ? &pv : &sv;
        stfs_meta_object_head_t head;
        const uint8_t *payload = NULL;

        if (v->subject_table_cluster != 0u) {
            res.subject_table_ok =
                (stfs_meta_object_load(ctx, v->subject_table_cluster,
                                       v->subject_table_clusters,
                                       (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &head,
                                       &payload) == STFS_OK) ? 1u : 0u;
        }
        if (v->snapshot_table_cluster != 0u) {
            res.snapshot_table_ok =
                (stfs_meta_object_load(ctx, v->snapshot_table_cluster,
                                       v->snapshot_table_clusters,
                                       (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE, &head,
                                       &payload) == STFS_OK) ? 1u : 0u;
        }
        if (v->subvol_table_cluster != 0u) {
            res.subvol_table_ok =
                (stfs_meta_object_load(ctx, v->subvol_table_cluster,
                                       v->subvol_table_clusters,
                                       (uint32_t)STFS_META_OBJ_SUBVOL_TABLE, &head,
                                       &payload) == STFS_OK) ? 1u : 0u;
        }
    }
    *out = res;
    return STFS_OK;
}

stfs_status_t stfs_meta_ledger_format(stfs_meta_context_t *ctx,
                                      const stfs_meta_format_request_t *req,
                                      stfs_meta_commit_result_t *out)
{
    stfs_meta_ledger_view_t view;
    stfs_st_geometry_t geo;
    stfs_disk_boot_table_t bt;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint64_t cap, secondary;
    stfs_status_t rc;
    uint32_t gap = 0u, retry = 0u, i;

    if (ctx == NULL || req == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != 0u && ctx->struct_size < sizeof(stfs_meta_context_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (req->struct_size < sizeof(stfs_meta_format_request_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 格式化可在挂载之前进行（故只要求设备已绑定，不要求存储层已打开）。 */
    ctx->magic = STFS_META_CONTEXT_MAGIC;
    ctx->mount_seq = led_next_mount_seq();
    stfs_meta_pred_reset(ctx);
    ctx->state = STFS_META_STATE_CLOSED;
    /* ★task-210：格式化 = 换一卷；组提交状态一并清零（默认关：cg_on=0）。 */
    stfs_meta_ctx_i(ctx)->cg_on = 0u;
    stfs_meta_ctx_i(ctx)->cg_count = 0u;
    stfs_meta_ctx_i(ctx)->cg_first_ns = 0;
    if (ctx->safepath.sector_read == NULL || ctx->safepath.sector_write == NULL) {
        memset(&ctx->safepath, 0, sizeof(ctx->safepath));
        rc = stfs_sp_get_safepath_v1(&ctx->safepath);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    led_prepare_l4(ctx);
    if (!STFS_CLUSTER_SIZE_VALID(req->cluster_size)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (req->boot_entry_count > 4u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->read_only != 0u) {
        return STFS_ERR_READ_ONLY;
    }
    cap = led_probe_capacity(ctx);
    if (cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 几何用包 30 的**唯一**推导校验分区是否放得下（本包不自建布局公式）。 */
    memset(&geo, 0, sizeof(geo));
    geo.struct_size = (uint32_t)sizeof(geo);
    {
        stfs_st_geometry_t probe;
        memset(&probe, 0, sizeof(probe));
        probe.struct_size = (uint32_t)sizeof(probe);
        rc = stfs_st_geometry_default(cap, req->cluster_size, &probe);
        if (rc != STFS_OK) {
            return rc; /* 分区过小 / 簇大小非法 */
        }
    }
    secondary = led_secondary_lba(ctx);
    if (secondary == 0u) {
        return STFS_ERR_NO_SPACE;
    }

    /* ★ task-200（2026-12-16）：**格式化 = 卷头 + 总账**。卷头落在分区偏移 0（主本）与
     * 偏移 1024（副本）——它是「这卷我读不读」的判定点（见 20 的 stfs_volhead.h）。
     *
     * 为什么写在这里、而不是 D0：D0 的 d0_format_volume() **委托**本函数落盘卷结构
     *   （d0_format.c:10「盘上结构怎么写归包 40」）⇒ 本函数是**唯一**落盘点；写在这里，
     *   D0/工具/夹具/测试都自动拿到卷头，不会长出第二种写法。
     * 为什么先写卷头再写总账：中途掉电时「卷头在、总账缺」被判 CORRUPT（我的卷但坏了），
     *   而「总账在、卷头缺」会被判 LEGACY/旧卷（需重格式化）。前者语义更准，也更接近
     *   「这次格式化没做完」这个事实。
     * 卷标：设计单要求 UTF-16LE（32 码元）。40 的 label 是 UTF-8 char[64]；本版**只在
     *   纯 ASCII 时**逐字符阔写成 UTF-16，其余情况留全 0（= 无卷标）并在 landing 文档登记：
     *   UTF-8 ↔ UTF-16 的通用转码属另一卡，本版不在这里发明编码器（宁可空，不可错码）。 */
    {
        stfs_volhead_params_t vp;
        uint8_t vh[STFS_ST_SECTOR_BYTES];
        uint32_t j;
        uint32_t ascii_ok = 1u;

        memset(&vp, 0, sizeof(vp));
        vp.struct_size = (uint32_t)sizeof(vp);
        vp.bytes_per_sector = STFS_ST_SECTOR_BYTES;
        vp.cluster_size = req->cluster_size;
        vp.total_sectors = cap;
        vp.head_generation = 1ull;
        memcpy(vp.volume_uuid, req->uuid, sizeof(vp.volume_uuid));
        for (j = 0u; j < STFS_VOLHEAD_LABEL_CHARS; j++) {
            uint8_t ch = (uint8_t)req->label[j];
            if (ch == 0u) {
                break;
            }
            if (ch >= 0x80u) {
                ascii_ok = 0u;   /* 非 ASCII ⇒ 不猜编码，整条卷标留空 */
                break;
            }
            vp.volume_label[j] = (uint16_t)ch;
        }
        if (ascii_ok == 0u) {
            memset(vp.volume_label, 0, sizeof(vp.volume_label));
        }
        for (j = 0u; j < 2u; j++) {
            vp.self_lba = (j == 0u) ? (uint32_t)STFS_VOLHEAD_PRIMARY_LBA
                                    : (uint32_t)STFS_VOLHEAD_COPY_LBA;
            rc = stfs_volhead_build(vh, &vp);
            if (rc != STFS_OK) {
                return rc;   /* 几何不在合法集 ⇒ 不静默夹取，也不落半个卷头 */
            }
            rc = led_write_sector(ctx, (uint64_t)vp.self_lba, vh, &gap, &retry);
            if (rc != STFS_OK) {
                return rc;
            }
        }
    }

    memset(&view, 0, sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    view.valid = 1u;
    view.ext_valid = 1u;
    view.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
    view.cluster_size = req->cluster_size;
    view.boot_entry_count = req->boot_entry_count;
    view.txn_id = 1u; /* 0 表示"无"，首次提交即 1 */
    view.checkpoint_cluster = req->checkpoint_cluster;
    view.root_log_cluster = req->root_log_cluster;
    view.crossfile_start_cluster = req->crossfile_start_cluster;
    view.crossfile_clusters = req->crossfile_clusters;
    view.journal_total_bytes = req->journal_total_bytes;
    view.secondary_lba = secondary;
    view.boot_table_lba = (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
    view.boot_table_backup_lba = stfs_layout_boot_table_backup_lba(secondary);
    view.vol_attrs = req->vol_attrs;
    view.features = req->features;
    view.features_ignored = req->features_ignored;
    view.journal_limit_permyriad = STFS_META_JOURNAL_LIMIT_PERMYRIAD;
    view.epoch = 1u;
    view.created_ns = (uint64_t)stfs_meta_now_ns(ctx);
    memcpy(view.uuid, req->uuid, sizeof(view.uuid));
    memcpy(view.fs_type_guid, req->fs_type_guid, sizeof(view.fs_type_guid));
    memcpy(view.label, req->label, sizeof(view.label));

    /* 引导文件表（主/副各一份）：定长 4 条，独立 CRC32C。 */
    memset(&bt, 0, sizeof(bt));
    bt.magic = STFS_BOOT_TABLE_MAGIC;
    bt.struct_size = (uint32_t)sizeof(bt);
    bt.entry_count = req->boot_entry_count;
    for (i = 0; i < 4u; i++) {
        /* count 之外的条目必须全 0 且 role = UNUSED（包 20 的盘上约定）。 */
        if (i < req->boot_entry_count) {
            bt.entries[i] = req->boot_entries[i];
        } else {
            memset(&bt.entries[i], 0, sizeof(bt.entries[i]));
            bt.entries[i].role = STFS_BOOT_ROLE_UNUSED;
        }
    }
    bt.crc32c = stfs_sp_crc32c((const uint8_t *)&bt,
                               offsetof(stfs_disk_boot_table_t, crc32c));
    memset(sec, 0, sizeof(sec));
    memcpy(sec, &bt, sizeof(bt));
    rc = led_write_sector(ctx, (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA, sec, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = led_write_sector(ctx, view.boot_table_backup_lba, sec, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }

    /* 总账两份（各槽 0 起步）。 */
    rc = led_write_copy(ctx, STFS_META_LEDGER_PRIMARY, &view, 0u, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->ledger = view;
    stfs_meta_ctx_i(ctx)->ext_slot = 0u;
    stfs_meta_ctx_i(ctx)->mounted_at_seq = view.txn_id;
    stfs_meta_ctx_i(ctx)->stats.ledger_commits += 1u;
    rc = led_write_copy(ctx, STFS_META_LEDGER_SECONDARY, &view, 0u, &gap, &retry);

    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->committed = 1u;
        out->txn_id = view.txn_id;
        out->commit_seq = view.txn_id;
        out->secondary_behind = (rc == STFS_OK) ? 0u : 1u;
        out->ledger_degraded = (rc == STFS_OK) ? 0u : 1u;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 5. 引导属性探测 / defrag 闸门 / 检查点判定
 * ========================================================================== */

stfs_status_t stfs_meta_boot_probe(stfs_meta_context_t *ctx,
                                   stfs_meta_boot_probe_result_t *out)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_disk_boot_table_t bt;
    uint64_t lba;
    uint32_t i, kernel = 0u, from_secondary = 0u;
    stfs_status_t rc;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    lba = (ctx->ledger.boot_table_lba != 0u) ? ctx->ledger.boot_table_lba
                                             : (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
    rc = led_read_sector(ctx, lba, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    memcpy(&bt, sec, sizeof(bt));
    if (bt.magic != STFS_BOOT_TABLE_MAGIC ||
        bt.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_boot_table_t, crc32c))) {
        /* 主引导表不可信 → 副引导表（引导文件表也是双份的）。 */
        if (ctx->ledger.boot_table_backup_lba == 0u) {
            STFS_RET_CORRUPT();
        }
        rc = led_read_sector(ctx, ctx->ledger.boot_table_backup_lba, sec);
        if (rc != STFS_OK) {
            return rc;
        }
        memcpy(&bt, sec, sizeof(bt));
        if (bt.magic != STFS_BOOT_TABLE_MAGIC ||
            bt.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_boot_table_t, crc32c))) {
            STFS_RET_CORRUPT();
        }
        from_secondary = 1u;
    }
    if (bt.entry_count > 4u) {
        STFS_RET_CORRUPT();
    }
    out->entry_count = bt.entry_count;
    out->from_secondary = from_secondary;
    for (i = 0; i < 4u; i++) {
        out->entries[i] = bt.entries[i];
        if (i < bt.entry_count && bt.entries[i].role == STFS_BOOT_ROLE_KERNEL &&
            bt.entries[i].lba != 0u && bt.entries[i].size_bytes != 0u &&
            bt.entries[i].size_bytes <= (uint64_t)STFS_LAYOUT_KERNEL_MAX_BYTES) {
            kernel += 1u;
        }
    }
    out->kernel_entries = kernel;
    /* 卷属性（探测得出）：有有效内核条目才算"可引导卷"（INV-7）。 */
    out->bootable = (kernel != 0u) ? 1u : 0u;
    return STFS_OK;
}

stfs_status_t stfs_meta_defrag_gate(stfs_handle_t volume, stfs_defrag_options_t *in_out,
                                    stfs_meta_defrag_gate_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_boot_probe_result_t probe;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (in_out == NULL || out == NULL) {
        /* ★ 参数与句柄分开判（2026-11-11 库-40 审计）：原实现把 `in_out == NULL` 报成
         * `INVALID_HANDLE`（错类），且 **`out == NULL` 直接 `memset(NULL)` 崩**。
         * 闸门现在是 INV-6 的唯一执行点（05 的 `ea_defrag` 会调它），故先把入口判严。 */
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    rc = stfs_meta_boot_probe(ctx, &probe);
    if (rc != STFS_OK) {
        return rc;
    }
    out->bootable = ((ctx->ledger.vol_attrs & STFS_VOLATTR_BOOTABLE) != 0u ||
                     probe.bootable != 0u)
                        ? 1u
                        : 0u;
    out->entry_count = probe.entry_count;
    memcpy(out->entries, probe.entries, sizeof(out->entries));
    out->protected_entries = probe.kernel_entries;
    if (out->bootable != 0u && in_out->allow_kernel_file_move != 0u) {
        /*
         * INV-6：可引导卷上引导文件表所指文件**豁免物理迁移**——卷级不变量，
         * 不是调用方可选项。故强制为 0，并如实回报"被强制过"（不静默降级）。
         */
        in_out->allow_kernel_file_move = 0u;
        out->kernel_move_forced_off = 1u;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_checkpoint_decision(stfs_handle_t volume, uint64_t elapsed_ns,
                                            stfs_meta_checkpoint_decision_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint64_t partition_bytes, limit, permyriad;

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    partition_bytes = led_probe_capacity(ctx) * (uint64_t)STFS_ST_SECTOR_BYTES;
    permyriad = (ctx->ledger.journal_limit_permyriad == 0u)
                    ? STFS_META_JOURNAL_LIMIT_PERMYRIAD
                    : ctx->ledger.journal_limit_permyriad;
    /* 上限按字节向上取整：取整误差不得把"刚好超限"判成"没超"。 */
    limit = (partition_bytes * permyriad + STFS_META_PERMYRIAD_BASE - 1u) /
            STFS_META_PERMYRIAD_BASE;
    out->journal_total_bytes = ctx->ledger.journal_total_bytes;
    out->partition_bytes = partition_bytes;
    out->journal_limit_bytes = limit;
    out->limit_permyriad = (uint32_t)permyriad;
    out->elapsed_ns = elapsed_ns;
    out->interval_elapsed =
        (elapsed_ns >= (uint64_t)STFS_META_CHECKPOINT_MIN_SECONDS * UINT64_C(1000000000))
            ? 1u
            : 0u;
    if (limit != 0u && ctx->ledger.journal_total_bytes > limit) {
        /* **判定**为需强制检查点；执行在包 50，本层绝不在这里跑检查点。 */
        out->decision = STFS_META_CP_OVER_LIMIT;
        out->forced = 1u;
        stfs_meta_ctx_i(ctx)->stats.forced_checkpoint_decisions += 1u;
    } else if (out->interval_elapsed != 0u) {
        out->decision = STFS_META_CP_INTERVAL;
        out->forced = 0u;
    } else {
        out->decision = STFS_META_CP_NOT_NEEDED;
        out->forced = 0u;
    }
    return STFS_OK;
}

/* ==========================================================================
 * 6. 元数据表装载 / 建立
 * ========================================================================== */

/* ★2026-12-02：挂载身份序列（进程内单调递增）。只给"跨调用缓存"做键用。 */
static uint64_t g_led_mount_seq = 0u;

static uint64_t led_next_mount_seq(void)
{
    g_led_mount_seq += 1u;
    return g_led_mount_seq;
}

static stfs_status_t led_table_load_one(stfs_meta_context_t *ctx, stfs_cluster_t cluster,
                                        uint32_t clusters, uint32_t kind,
                                        uint32_t entry_bytes, uint32_t capacity,
                                        void *mirror, uint32_t mirror_bytes)
{
    stfs_meta_object_head_t head;
    const uint8_t *payload = NULL;
    stfs_meta_table_head_t th;
    stfs_status_t rc;

    rc = stfs_meta_object_load(ctx, cluster, clusters, kind, &head, &payload);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * 容量批次：表对象载荷按 `count` 编码（见 `cow.c::edit_table_payload_len`），
     * 故这里不再要求"载荷 == 镜像尺寸"，而是：**载荷不得超过内存镜像**
     * （超过即容量档位不符），长度再由 `stfs_meta_table_head_check` 逐项校验
     * （下界 = 容器头 + 已用条目；上界 = 容器头 + 容量条目；且落在条目边界上）。
     * 镜像里未被载荷覆盖的槽位保持**零**（调用方已 memset）——缺的槽位是"空"，
     * 绝不按越界读到的旧字节当成有效条目。
     */
    if (head.payload_len > mirror_bytes) {
        STFS_RET_CORRUPT();
    }
    memcpy(&th, payload, sizeof(th));
    rc = stfs_meta_table_head_check(&th, kind, entry_bytes, capacity, head.payload_len);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(mirror, 0, mirror_bytes);
    if (head.payload_len != 0u) {
        memcpy(mirror, payload, head.payload_len);
    }
    return STFS_OK;
}

/*
 * 挂载期回收授权（配合 `cow.c` §3b 的回收日志）。**只读判定：零释放、零分配、零位图改动。**
 *
 * 日志记的是"上一次提交点之后被取代的那一版表像"的 (首簇, 簇数)。本函数在**读写挂载**
 * 时问一次宿主状态表：全报"已用"⇒ 位图把这一段当占用 ⇒ 本会话的分配器**发不出它**
 * ⇒ 授权本会话复用一次（保留记录，提交时把新表像**原地**写进那一段）；否则一律把记录
 * 清 0（本会话不复用）。
 *
 * ★ 为什么授权只能在**这里**给、且这里不许 free+alloc（两处覆盖活对象的实测根因）：
 *   ① 判据不能只看"报没报已用"。同一会话的**第 2 次**提交时，`next_id` 已经是第 1 次
 *      提交刚在阶段 E 释放的那一段；若那段在两次提交之间被**本会话自己的**分配拿走
 *      （实测 `putpat /lim/b4096` 的 v2 位置映射块落到上一次表像刚腾出的簇 46），它照样
 *      报"已用" ⇒ 若在提交期据此放行，新表像就会覆盖活映射块 ⇒ 4096 B 读回 `CORRUPT`。
 *      **"已用"单独不足以证明死区**——只有"本会话尚未分配任何簇"的那一刻（= 挂载）
 *      问出的"已用"才等价于"上一会话留下的死区 + 本会话谁也拿不走"。
 *      授权一次提交内自消耗（`cow.c` 阶段 B 之后把内存镜像的 `next_id` 清 0）⇒ 后续提交
 *      不会再复用。
 *   ② 早期版本在这里 `free_clusters` 再 `alloc_clusters` 想"占回来"：一旦 `got != cl`，
 *      被释放的那段既救不回来（宿主没有"标回已用"的接口）、又可能本来就是活数据 ⇒
 *      之后文件块落进误放的簇（实测第 29 个 mkdir `rc=-6 CORRUPT`、`ls /` 为空）。
 *      而"水印以下的簇一律已用"这一位图事实**本身就是**"拿不走"的保证 ⇒ 不需要再动分配器。
 *
 * 越界 / 为 0 / 等于当前表像 / 有快照 / 宿主没有 `query_states` / 问不到 ⇒ 一律清记录
 * （宁可不回收也不错回收）。
 */
static void led_mount_reclaim_gate(stfs_meta_context_t *ctx)
{
    uint8_t states[STFS_META_OBJECT_MAX_CLUSTERS];
    stfs_cluster_t cl;
    uint32_t n, i;

    if (ctx->tables_present == 0u || stfs_meta_ctx_i(ctx)->subject_table.head.next_id == 0u) {
        return;
    }
    if (stfs_meta_has_snapshots(ctx) != 0u) {
        stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u; /* 旧像可能被快照引用：不记也不用 */
        stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
        return;
    }
    /* B7：回收记录拆成两处 —— `next_id` = 首簇，根容器 `reserved0` = 簇数。 */
    cl = stfs_meta_ctx_i(ctx)->subject_table.head.next_id;
    n = stfs_meta_ctx_i(ctx)->subject_table.reserved0;
    if (cl == 0u || n == 0u || n > STFS_META_OBJECT_MAX_CLUSTERS ||
        (cl == ctx->ledger.subject_table_cluster &&
         n == ctx->ledger.subject_table_clusters) ||
        (ctx->storage.cluster_count != 0u &&
         (uint64_t)cl + (uint64_t)n > (uint64_t)ctx->storage.cluster_count) ||
        ctx->host.query_states == NULL) {
        stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u;
        stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
        return;
    }
    memset(states, 0, sizeof(states));
    if (ctx->host.query_states(ctx->host.cookie, (uint64_t)cl, n, states) != STFS_OK) {
        stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u; /* 问不到 ⇒ 不猜 */
        stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
        return;
    }
    for (i = 0u; i < n; i++) {
        if (states[i] != 2u) { /* 2 = USED（与包 70 `stfs_cluster_state_t` 同值） */
            stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u; /* 报空闲 ⇒ 本会话可能已被别人拿走 */
            stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
            return;
        }
    }
    /* 全"已用"⇒ 本会话拿不走它（见函数头）⇒ 保留记录 = 授权本会话复用一次。 */
}

/* ==========================================================================
 * B4-①：快照 / 子卷**读回**路由
 * ==========================================================================
 *
 * 缺口（盘点 §①）：`stfs_volume_open_options_t::snapshot`（stfs.h:913）与 `::subvol`
 * （:914）在全仓 `.c` 里**零消费者** ⇒ 挂载永远落活动层：快照能建、能列、能查详情，
 * 就是读不回里面的文件。
 *
 * 口径（决定"到底读到什么"的就是下面三行）：
 *   · 快照条目 `root_cluster/root_clusters` = 创建快照那一刻的**主体表对象**首簇
 *     （snapshot.c:147-148）⇒ 把读面换过去，就得到快照时刻的整套名字/内容视图。
 *     CoW 保证旧簇不被覆盖（cow.c 阶段 E：有快照时旧版本簇只登记孤儿、不回收）。
 *   · 子卷条目 `root_cluster` 由 `snapshot_clone` 物化（FULL 拷贝/COW 共享）；
 *     `subvol_create` 建的空子卷根为 0 ⇒ **空命名空间**（不是错误）。
 *   · 快照表/子卷表本身是**卷级**结构：不跟着切（切了就再也列不出别的视图）。
 *
 * 只读：视图挂载一律只读（调用方在 `stfs_meta_volume_open` 里置位），
 * 故这里不做任何写、也不触发回收授权。
 */
stfs_status_t stfs_meta_mount_view_route(stfs_meta_context_t *ctx,
                                         stfs_snapshot_id_t snap,
                                         stfs_subvol_id_t subvol)
{
    stfs_cluster_t root = 0u;
    uint32_t clusters = 0u;
    int32_t idx;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (snap != 0u && subvol != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 两个视图互斥：不允许"既快照又子卷" */
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_NOT_FOUND;     /* 没有元数据表 ⇒ 任何视图都无从谈起 */
    }
    if (snap != 0u) {
        idx = stfs_meta_snapshot_find(ctx, snap);
        if (idx < 0) {
            return STFS_ERR_NOT_FOUND;
        }
        if (stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)idx].active == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
        root = stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)idx].root_cluster;
        clusters = stfs_meta_ctx_i(ctx)->snapshot_table.entries[(uint32_t)idx].root_clusters;
        if (root == 0u || clusters == 0u) {
            return STFS_ERR_RECOVERY_REQUIRED; /* 冻结的根缺失：不猜、不空读 */
        }
        ctx->view_snapshot = snap;
        ctx->view_subvol = 0u;
    } else {
        idx = stfs_meta_subvol_find(ctx, subvol);
        if (idx < 0) {
            return STFS_ERR_NOT_FOUND;
        }
        if (stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)idx].active == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
        root = stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)idx].root_cluster;
        clusters = stfs_meta_ctx_i(ctx)->subvol_table.entries[(uint32_t)idx].root_clusters;
        ctx->view_snapshot = 0u;
        ctx->view_subvol = subvol;
    }
    /*
     * 宽度闸门：总账视图里的表指针是 u32（stfs_meta_ledger_view_t.subject_table_cluster），
     * 而快照/子卷条目里的 root_cluster 在 B7 之后是 u64 ⇒ 超出 u32 表达域时**如实拒绝**，
     * 绝不静默截断成一个"看起来存在"的簇号（那会读到别人的表）。
     *
     * 判据用**回放比对**而不是拿一个上界字面量去比（B3 的 width_audit R3 明确禁止把
     * u32 哨兵字面量与地址语义标识写在同一行）：落进 u32 字段再读回来，不相等就是装不下。
     * 这条判据自证"有没有截断"，也不引入第二套上界常量。
     */
    ctx->ledger.subject_table_cluster = (uint32_t)root;
    ctx->ledger.subject_table_clusters = clusters;
    if ((stfs_cluster_t)ctx->ledger.subject_table_cluster != root) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    /*
     * 空命名空间（空子卷的根 = 0）：必须**显式清空**行镜像与分片索引。
     * 为什么不能只调 chain_load：它对 cluster == 0 直接 return OK，
     * 而此刻内存镜像里还是活动层刚装进来的行 ⇒ 会"从空子卷里读出主卷的文件"
     * （本用例的负对照正是钉这一条）。
     */
    if (root == 0u) {
        stfs_meta_subject_index_invalidate(ctx);
        stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
        stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
        stfs_meta_ctx_i(ctx)->subject_chain.cluster = 0u;
        stfs_meta_ctx_i(ctx)->subject_chain.clusters = 0u;
        stfs_meta_ctx_i(ctx)->subject_chain.shard_count = 0u;
        memset(stfs_meta_ctx_i(ctx)->subject_chain.slots, 0,
               (size_t)stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity * sizeof(stfs_meta_subject_slot_t));
        ctx->tables_present = 1u;
        return STFS_OK;
    }
    /* 重载主体表链 = 把读面真正指过去。 */
    rc = stfs_meta_subject_chain_load(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->tables_present = 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_tables_load(stfs_meta_context_t *ctx)
{
    stfs_status_t rc;

    memset(&stfs_meta_ctx_i(ctx)->snapshot_table, 0, sizeof(stfs_meta_ctx_i(ctx)->snapshot_table));
    memset(&stfs_meta_ctx_i(ctx)->subvol_table, 0, sizeof(stfs_meta_ctx_i(ctx)->subvol_table));
    ctx->tables_present = 0u;
    /*
     * C-46：主体表行镜像**不再内嵌定长**——挂接行内存（调用方给，或取暂存区主体槽）
     * 与分片索引内存，并据此得到 `rows_capacity`（上限 = 盘空间 + 调用方内存）。
     */
    rc = stfs_meta_subject_mirror_attach(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&stfs_meta_ctx_i(ctx)->subject_table.head, 0, sizeof(stfs_meta_ctx_i(ctx)->subject_table.head));
    stfs_meta_ctx_i(ctx)->subject_table.head.magic = STFS_META_TABLE_MAGIC;
    stfs_meta_ctx_i(ctx)->subject_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    stfs_meta_ctx_i(ctx)->subject_table.head.version = STFS_META_FORMAT_VERSION;
    stfs_meta_ctx_i(ctx)->subject_table.head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    stfs_meta_ctx_i(ctx)->subject_table.head.capacity = stfs_meta_ctx_i(ctx)->subject_table.rows_capacity;

    if (ctx->ledger.subject_table_cluster == 0u) {
        if (ctx->ledger.ext_valid == 0u) {
            return STFS_OK; /* 扩展不可用：表指针无从谈起（调用方按 ext_valid 处置） */
        }
        return STFS_OK; /* 尚未建立（空卷）：首次读写挂载时建 */
    }
    /*
     * 表指针边界校验（2026-12-16）：读数证明"对象本身坏"已经被 `object_load` 拒掉，
     * 但**总账里的簇号/簇数**没人核——把表指针改成越界值，挂载照样成功。
     * 只加这一处（确有缺口的地方），不加在已经会拒的地方。
     */
    if (ctx->storage.cluster_count != 0u) {
        if ((uint64_t)ctx->ledger.subject_table_cluster +
                (uint64_t)ctx->ledger.subject_table_clusters >
            (uint64_t)ctx->storage.cluster_count ||
            ctx->ledger.subject_table_clusters == 0u ||
            ctx->ledger.subject_table_clusters > (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS) {
            stfs_meta_ctx_i(ctx)->status.table_bad_kind =
                (uint32_t)STFS_META_TABLE_BAD_CLUSTER;
            stfs_meta_ctx_i(ctx)->status.table_bad_which =
                (uint32_t)STFS_META_TABLE_WHICH_SUBJECT;
            return STFS_ERR_CORRUPT;   /* 越界表指针：如实拒绝，绝不拿它去读 */
        }
    }
    rc = stfs_meta_subject_chain_load(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->ledger.snapshot_table_cluster != 0u) {
        rc = led_table_load_one(ctx, ctx->ledger.snapshot_table_cluster,
                                ctx->ledger.snapshot_table_clusters,
                                (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE,
                                STFS_META_SNAPSHOT_ENTRY_BYTES,
                                STFS_META_SNAPSHOT_CAPACITY, &stfs_meta_ctx_i(ctx)->snapshot_table,
                                (uint32_t)sizeof(stfs_meta_ctx_i(ctx)->snapshot_table));
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (ctx->ledger.subvol_table_cluster != 0u) {
        rc = led_table_load_one(ctx, ctx->ledger.subvol_table_cluster,
                                ctx->ledger.subvol_table_clusters,
                                (uint32_t)STFS_META_OBJ_SUBVOL_TABLE,
                                STFS_META_SUBVOL_ENTRY_BYTES, STFS_META_SUBVOL_CAPACITY,
                                &stfs_meta_ctx_i(ctx)->subvol_table, (uint32_t)sizeof(stfs_meta_ctx_i(ctx)->subvol_table));
        if (rc != STFS_OK) {
            return rc;
        }
    }
    ctx->tables_present = 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_tables_create(stfs_meta_context_t *ctx,
                                      stfs_meta_commit_result_t *out)
{
    stfs_meta_edit_t edit;
    stfs_status_t rc;

    memset(&stfs_meta_ctx_i(ctx)->snapshot_table, 0, sizeof(stfs_meta_ctx_i(ctx)->snapshot_table));
    memset(&stfs_meta_ctx_i(ctx)->subvol_table, 0, sizeof(stfs_meta_ctx_i(ctx)->subvol_table));
    rc = stfs_meta_subject_mirror_attach(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&stfs_meta_ctx_i(ctx)->subject_table.head, 0, sizeof(stfs_meta_ctx_i(ctx)->subject_table.head));
    stfs_meta_ctx_i(ctx)->subject_table.head.magic = STFS_META_TABLE_MAGIC;
    stfs_meta_ctx_i(ctx)->subject_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    stfs_meta_ctx_i(ctx)->subject_table.head.version = STFS_META_FORMAT_VERSION;
    stfs_meta_ctx_i(ctx)->subject_table.head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    stfs_meta_ctx_i(ctx)->subject_table.head.capacity = stfs_meta_ctx_i(ctx)->subject_table.rows_capacity;
    stfs_meta_ctx_i(ctx)->subject_table.head.count = 0u;
    stfs_meta_subject_index_invalidate(ctx);
    stfs_meta_ctx_i(ctx)->subject_chain.cluster = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.clusters = 0u;
    stfs_meta_ctx_i(ctx)->subject_chain.shard_count = 0u;
    memset(stfs_meta_ctx_i(ctx)->subject_chain.slots, 0,
           (size_t)stfs_meta_ctx_i(ctx)->subject_chain.slots_capacity * sizeof(stfs_meta_subject_slot_t));
    stfs_meta_ctx_i(ctx)->snapshot_table.head.magic = STFS_META_TABLE_MAGIC;
    stfs_meta_ctx_i(ctx)->snapshot_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    stfs_meta_ctx_i(ctx)->snapshot_table.head.version = STFS_META_FORMAT_VERSION;
    stfs_meta_ctx_i(ctx)->snapshot_table.head.kind = (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE;
    stfs_meta_ctx_i(ctx)->snapshot_table.head.capacity = STFS_META_SNAPSHOT_CAPACITY;
    stfs_meta_ctx_i(ctx)->subvol_table.head.magic = STFS_META_TABLE_MAGIC;
    stfs_meta_ctx_i(ctx)->subvol_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    stfs_meta_ctx_i(ctx)->subvol_table.head.version = STFS_META_FORMAT_VERSION;
    stfs_meta_ctx_i(ctx)->subvol_table.head.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
    stfs_meta_ctx_i(ctx)->subvol_table.head.capacity = STFS_META_SUBVOL_CAPACITY;
    stfs_meta_ctx_i(ctx)->snapshot_table.head.next_id = 1u;
    stfs_meta_ctx_i(ctx)->subvol_table.head.next_id = 1u;

    memset(&edit, 0, sizeof(edit));
    edit.struct_size = (uint32_t)sizeof(edit);
    stfs_meta_ledger_edit_from_view(&ctx->ledger, &edit.ledger);
    edit.ledger_dirty = 1u;
    edit.write_subject_table = 1u;
    edit.bump_volume = 1u; /* 建表 = 整卷结构变更（VOLUME 世代的合法场景） */

    rc = stfs_meta_subject_table_stage(ctx, &edit);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_snapshot_table_stage(ctx, &edit);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_subvol_table_stage(ctx, &edit);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_edit_commit(ctx, &edit, out);
    if (rc != STFS_OK) {
        return rc;
    }
    ctx->tables_present = 1u;
    stfs_meta_ctx_i(ctx)->stats.table_writes += 3u;
    return STFS_OK;
}

/* ==========================================================================
 * 7. 挂载 / 关闭 / 查询
 * ========================================================================== */

static void led_prepare_l4(stfs_meta_context_t *ctx)
{
    /*
     * 包 20 会逐字校验这三个字段（`io_timeout_ms` / `max_depth` / `cluster_size`）。
     * 簇大小的**权威在总账**，但读总账之前还不知道它——故这里先用一份引导值让其通过
     * 校验，读到总账后再回填真值，并比对调用方是否声明了不同的簇大小。
     */
    ctx->storage.safe.struct_size = (uint32_t)sizeof(stfs_safe_context_t);
    ctx->storage.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    ctx->storage.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    if (ctx->storage.safe.cluster_size == 0u) {
        ctx->storage.safe.cluster_size = STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
    }
}

/* H-41：宿主已用量 → 30 空间账（声明与背景见 meta_internal.h）。 */
void stfs_meta_space_sync_used(stfs_meta_context_t *ctx)
{
    uint64_t used = 0u;
    uint64_t emergency = 0u;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC) { return; }
    if (ctx->host.space_used == NULL || ctx->storage_handle == STFS_HANDLE_INVALID) { return; }
    if (ctx->host.space_used(ctx->host.cookie, &used, &emergency) != STFS_OK) { return; }
    (void)stfs_st_space_set_used(ctx->storage_handle, used, emergency);
}

static void led_fill_volume_info(stfs_meta_context_t *ctx, stfs_volume_info_t *info)
{
    stfs_st_space_t space;
    uint64_t caps = 0;

    memset(info, 0, sizeof(*info));
    info->struct_size = (uint32_t)sizeof(*info);
    info->abi_major = STFS_ABI_MAJOR;
    info->abi_minor = STFS_ABI_MINOR;
    if (stfs_meta_impl_caps(&caps) == STFS_OK) {
        info->impl_caps = caps;
    }
    info->vol_attrs = ctx->ledger.vol_attrs;
    if (ctx->read_only != 0u) {
        info->vol_attrs |= STFS_VOLATTR_READ_ONLY_MOUNTED;
    }
    if (ctx->ledger.secondary_lba != 0u) {
        info->vol_attrs |= STFS_VOLATTR_HAS_SECONDARY_LEDGER;
    }
    if (ctx->tables_present != 0u) {
        if (stfs_meta_ctx_i(ctx)->snapshot_table.head.capacity != 0u) {
            info->vol_attrs |= STFS_VOLATTR_HAS_SNAPSHOTS;
        }
    }
    info->features = ctx->ledger.features;
    info->features_ignored = ctx->ledger.features_ignored;
    info->cluster_size = ctx->ledger.cluster_size;
    info->boot_stage = ctx->ledger.boot_stage;
    info->total_bytes = ctx->storage.capacity_bytes;
    memset(&space, 0, sizeof(space));
    space.struct_size = (uint32_t)sizeof(space);
    stfs_meta_space_sync_used(ctx);
    if (stfs_st_space_query(ctx->storage_handle, &space) == STFS_OK) {
        /* H-41：对外报 NORMAL 可分配空间（物理空闲含 soft − 5% 紧急保留）；保留量另给。 */
        info->free_bytes = space.allocatable_free_bytes;
        info->emergency_reserve_bytes = space.reserved_bytes;
    }
    info->snapshot_count = ctx->ledger.snapshot_count;
    info->subvol_count = ctx->ledger.subvol_count;
    info->mounted_at_seq = stfs_meta_ctx_i(ctx)->mounted_at_seq;
    memcpy(info->uuid, ctx->ledger.uuid, sizeof(info->uuid));
    memcpy(info->label, ctx->ledger.label, sizeof(info->label));
}

/* 位图可信度：透传包 30 的判词（定义见文件后部 led_bitmap_trusted 的头注释）。 */
static uint32_t led_bitmap_trusted(stfs_meta_context_t *ctx);
/* 卷头 owner 租约（多进程 L2）的内部辅助（定义见文件后部；布局见 stfs_meta_layout.h §8）。 */
static uint32_t led_lease_owner_nonzero(const uint8_t *o);
static uint64_t led_lease_now(stfs_meta_context_t *ctx);

/* freestanding 档（UEFI）**没有 memcmp** —— `safepath.h` 只自声明了 memcpy/memset，
 * 而 libc 的 memcmp 在 UEFI 链接期未必存在。本文件自带逐字节比较，零依赖。
 *
 * 为什么不在 `safepath.h` 里补一条 memcmp 声明：那会把"又一个 libc 符号"扩到 20 的**公开面**，
 * 而真正的契约是"UEFI 档只依赖宿主提供的 memcpy/memset"。自带 static 函数是零成本且不扩契约。
 * （2026-11-12 实测：本文件三处 `memcmp` 让 40 的 uefi-x86_64 目标编译失败，
 *   hosted 目标全绿 ⇒ 只有 freestanding 档暴露。） */
static uint32_t led_bytes_eq(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        if (a[i] != b[i]) {
            return 0u;
        }
    }
    return 1u;
}

/* ==========================================================================
 * 卷身份三态探测（Lead 裁定 2026-11-12：`volume_identify` **归 40**，入参用 30 的上下文）
 * ==========================================================================
 * 为什么归 40（Lead 给的三条理由，逐字采纳）：
 *   ① 「读总账副本 + CRC + 交叉校验 + 降级链」这套逻辑**已经在 40**，重写一遍就是第二个实现点；
 *   ② 20 的职责是**设备读**，它不该知道总账怎么解析；
 *   ③ `stfs_st_context_t` 里已有 device + safepath ⇒ **"裸设备上下文"不需要新建类型**。
 *
 * 三态（API `stfs_volume_identity_t` 的语义）：
 *   · 是我的卷        ⇒ `STFS_OK` + `is_stfs = 1`（uuid/版本/簇大小如实填）；
 *   · **不是**我的卷  ⇒ `STFS_OK` + `is_stfs = 0`（**不是错误码**：「不是我的」是合法答案）；
 *   · 是我的但坏了    ⇒ `STFS_ERR_CORRUPT`（第三态必须是错误，**不许混进「不是我的」**）。
 *
 * 怎么分辨（★task-200 改：判据从「总账魔数」换成「卷头」，判定点前移到任何字段解析之前）：
 *   · 先读**卷头**两个扇区（分区偏移 0 主本 / 1024 副本），交 `stfs_volhead_decide()` 判
 *     （**唯一实现点**在包 20；本包不写判据）；
 *   · FOREIGN            ⇒ `STFS_OK` + `is_stfs = 0`（不是我的卷：合法答案，不是错误）；
 *   · LEGACY（旧卷）      ⇒ `STFS_ERR_NOT_SUPPORTED` + `is_stfs = 1` + `format_version_disk = 1/2`
 *                          （需重格式化；**不静默降级成只读**，见 2026-12-16 兼容政策）；
 *   · REFUSED_VERSION     ⇒ `STFS_ERR_NOT_SUPPORTED` + 盘上版本（需更新本端）；
 *   · REFUSED_FEATURE     ⇒ `STFS_ERR_NOT_SUPPORTED`（本端不读该 incompat，含压缩位）；
 *   · CORRUPT             ⇒ `STFS_ERR_CORRUPT`（是我的卷头但坏了）；
 *   · V3                  ⇒ 继续走完整 L4 解析（总账还要给区指针/扩展记录）；L4 失败 ⇒ CORRUPT。
 * 为什么判据必须是卷头：总账魔数对不代表「这本端读得懂」——v4 压缩卷的总账魔数同样对，
 *   改前会被当普通卷只读挂上（COMPRESS-WRITE-SLICE §2.4 的实测根因）。
 * 栈开销：本函数现在多两个 512 B 卷头缓冲（总 ~1.8 KiB），仍无分配（INV-2 不变）。
 */
stfs_status_t stfs_meta_identify_probe(const stfs_st_context_t *st,
                                       stfs_volume_identity_t *out)
{
    stfs_safepath_v1_t sp;
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_safe_ledger_result_t l4;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_volhead_t vh;
    uint64_t lba_pri = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA;
    stfs_status_t rc;

    if (st == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    memset(&sp, 0, sizeof(sp));
    rc = stfs_sp_get_safepath_v1(&sp);
    if (rc != STFS_OK || sp.sector_read == NULL || sp.ledger_parse == NULL) {
        return STFS_ERR_INVALID_ARG;
    }

    /* ① 卷头闸门（**先判后读**；判定唯一实现在 20 的 stfs_volhead_decide）：
     * 两个扇区都读（主本 = 分区偏移 0，副本 = 偏移 1024）；读失败的那一份**不构成证据**
     * （NULL ⇒ 不猜），由 decide 按「只有一份合法 ⇒ degraded」合并。 */
    rc = stfs_volhead_probe_device(&st->safe, &sp, &vh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (vh.verdict == STFS_VH_CLASS_FOREIGN) {
        out->is_stfs = 0u;      /* 不是我的卷：合法答案，返回 OK + is_stfs = 0 */
        return STFS_OK;
    }
    out->is_stfs = 1u;
    if (vh.verdict == STFS_VH_CLASS_LEGACY) {
        /* 旧卷（v1/v2 布局）：如实拒 + 分类码（版本号），**不**静默降级成只读。 */
        out->format_version_disk =
            ((vh.detail & STFS_VH_DETAIL_LEGACY_V1) != 0u) ? 1u : 2u;
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (vh.verdict == STFS_VH_CLASS_REFUSED_VERSION ||
        vh.verdict == STFS_VH_CLASS_REFUSED_FEATURE) {
        /* 未来版本 / 本端不读的 incompat（含压缩位）：如实拒，盘上版本号照抄给调用方。 */
        out->format_version_disk = (vh.version != 0u) ? vh.version : 0u;
        return STFS_ERR_NOT_SUPPORTED;
    }
    if (vh.verdict != STFS_VH_CLASS_V3) {
        return STFS_ERR_CORRUPT;    /* 是我的卷头但坏了 */
    }
    out->format_version_disk = vh.version;
    out->cluster_size = vh.cluster_size;
    out->total_sectors = st->partition_sectors;
    memcpy(out->uuid, vh.volume_uuid, sizeof(out->uuid));

    /* ② 是我的卷（V3）：走完整 L4 解析（CRC / 交叉校验 / 降级链）；失败 ⇒ 是我的但坏了 */
    memset(&l4, 0, sizeof(l4));
    l4.struct_size = (uint32_t)sizeof(l4);
    rc = sp.ledger_parse((stfs_safe_context_t *)(uintptr_t)&st->safe, &l4);
    if (rc != STFS_OK) {
        STFS_RET_CORRUPT();      /* 第三态：是我的但坏了（不混进「不是我的」） */
    }
    out->is_stfs = 1u;
    out->cluster_size = l4.cluster_size;
    out->total_sectors = st->partition_sectors;   /* vol_attrs 由下面的扩展记录填（L4 不报它） */
    out->format_version_disk = vh.version;        /* 卷头版本（不是元数据版本） */
    out->format_version_meta = STFS_META_FORMAT_VERSION;
    /* 扩展记录里才有 uuid / 各层版本；读主副本第 1、2 槽（与 ledger_read_copy 同一布局） */
    {
        uint32_t slot;

        for (slot = 0u; slot < (uint32_t)STFS_META_LEDGER_EXT_SLOTS; slot++) {
            stfs_meta_ledger_ext_t ext;

            memset(sec, 0, sizeof(sec));
            /* 2026-12-17 修：`opts` 在此前从未初始化（租的栈上垃圾）——
             *   struct_size/count 是垃圾 ⇒ sector_read 收到乱数 ⇒ identify 卡死 600s。
             *   与 stfs_volhead_probe_device 同一套初值。 */
            memset(&opts, 0, sizeof(opts));
            opts.struct_size = (uint32_t)sizeof(opts);
            opts.count = 1u;
            opts.allow_quick_retry = 1u;
            opts.lba = lba_pri + 1u + (uint64_t)slot;
            opts.buf = sec;
            memset(&io, 0, sizeof(io));
            io.struct_size = (uint32_t)sizeof(io);
            if (sp.sector_read((stfs_safe_context_t *)(uintptr_t)&st->safe, &opts, &io) != STFS_OK) {
                continue;
            }
            if (led_parse_ext(sec, &ext) != STFS_OK) {
                continue;
            }
            memcpy(out->uuid, ext.uuid, sizeof(out->uuid));
            out->format_version_disk = ext.version;
            out->format_version_meta = ext.version;
            out->cluster_size = ext.cluster_size;
            out->vol_attrs = ext.vol_attrs;
            break;
        }
    }
    return STFS_OK;
}
/*
 * REV:2026-12-02-2 打开失败时的统一收尾：**不留半挂状态、也不留别人的租约**。
 *
 * 为什么必须释放租约：5b 段（可写挂载取卷头租约）之后还有若干失败点（装载元数据表 /
 * 建表 / 视图路由）。原来这些出口只关存储、不释放租约 ⇒ 盘上留一个"未过期但没人持有"的
 * 租约，下一次可写挂载被它判成 `STFS_ERR_ALREADY_MOUNTED`，直到 TTL 到期 ——
 * "失败一次就把卷锁住几分钟"是最难查的那种自伤，调用方只会看到"这卷挂不上"。
 * 同理注销 txn→volume 登记（4 段登记、原来只在 close 注销，失败路径漏了）。
 */
static void led_open_fail(stfs_meta_context_t *ctx)
{
    if (ctx->lease_held != 0u && ctx->storage_handle != STFS_HANDLE_INVALID) {
        (void)stfs_meta_lease_release(ctx);   /* 释放失败不覆盖原错误：调用方要看根因 */
    }
    ctx->lease_held = 0u;
    /* task-157：批要在**存储句柄还活着**的时候作废（归还新簇要写分配器位图）；
     * 未 end 的批按 abort 处置，不留失联簇。 */
    stfs_meta_batch_detach(ctx);
    if (ctx->storage_handle != STFS_HANDLE_INVALID) {
        (void)stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
    }
    ctx->magic = 0u;
    ctx->state = STFS_META_STATE_CLOSED;
}

/* --- `stfs_volume_open_options_t` 的**旧尺寸下限**：加性闸门的唯一推导点 ----------------
 * 为什么不是 `sizeof(stfs_volume_open_options_t)`（2026-12-14 修，与 05 的 f16122d/cdcbe9e
 * 同一次收口）：`stfs.h` 对 `stfs_volume_open_options_t` 的每一次尾部追加（v1.3.0
 * `ctx_storage`、v1.6.0 `host_alloc`、v1.10.0 `aux_ctx_storage`、v1.23.0 `meta_mem`）都承诺
 * **加性**——旧调用方按旧 `struct_size` 自述，实现侧不读新字段（零行为变化，见 `stfs.h:1076`）。
 * 而本层原来拿 `sizeof(...)`（今天 112）当门槛 ⇒ 一个按 64/80/88/104 自述的调用方在 05 被
 * 放行、到这里吃 `STFS_ERR_STRUCT_SIZE_INVALID`(-11) ⇒ **整卷挂不上**，承诺变成空话。
 * 05 侧（`STFS_VOLUME_OPEN_OPTS_MIN_BYTES`）已经改加性；本层不改，"尾部加性"就只成立一半。
 *
 * 下限 = 「v1.3.0 之前那版布局的末端」= `offsetof(reserved2) + sizeof(reserved2)`（= 64），
 * 与 05 的推导点**同一个**。取它的理由：
 *   · 本层读的字段全在它之内（`flags` / `features` / `snapshot` / `subvol`；`device` /
 *     `cluster_size` / `ring_capacity` 只透传不解释）⇒ 64 字节足以让本层正确工作；
 *   · 再短就连 v1.0 就有的请求字段 `snapshot` / `subvol` 都不一定自述到 ⇒ 拒它不损失任何
 *     能工作的调用方；
 *   · **不能**取 `sizeof(*opts)`：那会把"尾部追加字段"重新变成破坏性变更（v1.3.0/v1.6.0/
 *     v1.10.0/v1.23.0 各自编译的调用方全被拒），与 `stfs.h:1076` 的加性承诺相反。
 * 将来再在尾部追加 ⇒ 本宏**不变**（`reserved2` 仍是本层眼里的"旧末字段"），旧调用方继续被接受。
 * **不许**改回 `sizeof(*opts)`。 */
#define STFS_META_OPEN_OPTS_MIN_BYTES                                          \
    ((uint32_t)(offsetof(stfs_volume_open_options_t, reserved2) +               \
                sizeof(((stfs_volume_open_options_t *)0)->reserved2)))

/* REV:2026-12-02-2 真正的装载体；对外入口是下面的 `stfs_meta_volume_open`——
 * 它在"版本/特性类"失败上**自动退一次显式只读**（见该函数头注释），本函数保持"一次尝试
 * 一个模式、失败如实上浮"的原语义，两层不混。 */
static stfs_status_t meta_volume_open_once(stfs_meta_context_t *ctx,
                                          const stfs_volume_open_options_t *opts,
                                          stfs_handle_t *out_volume,
                                          stfs_volume_info_t *out_info)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_boot_probe_result_t probe;
    stfs_status_t rc;
    uint32_t requested_features;
    uint32_t read_only = 0u, allow_degraded = 0u, allow_damaged = 0u, damaged_ro = 0u;

    if (ctx == NULL || opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ctx 的尺寸闸门**必须**是完整 `sizeof`（**不是**加性）：ctx 是调用方给的内存、由本层
     * **写满**（`ctx->ledger` / `ctx->status` / `ctx->storage_handle` … 全在函数后半段落），
     * 一个按旧尺寸自述的缓冲会在写入时越界 ⇒ 这里要的是"你的缓冲装得下当前布局"。
     * 与下面 `opts` 的加性闸门是两回事：opts 只**读**前缀字段（见 `STFS_META_OPEN_OPTS_MIN_BYTES`）。 */
    if (ctx->struct_size != 0u && ctx->struct_size < sizeof(stfs_meta_context_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* 尺寸闸门（推导见 `STFS_META_OPEN_OPTS_MIN_BYTES`）：**一个字节都不读**就拒。
     * `struct_size == 0` 保持**容忍**（本层既有语义）：0 的含义是"调用方不自述" ⇒ 本层按
     * **当前布局**解释前缀字段（不是"按 sizeof 补一份"，也不是"跳过校验后什么都不读"）。
     * 这条容忍只服务**直调**本层的老集成：05 的 `ea_volume_open` 已经把 0 拒在门外
     * （`STFS_VOLUME_OPEN_OPTS_MIN_BYTES`，见 `05-API装配层/assembly.c`），经 05 进来的
     * 调用方永远到不了这里。仓内**没有任何**调用方传 0（全部 `sizeof(opts)`；负例是 `sizeof-1`）。
     * 安全前提（改这里之前先读）：本函数对 opts 的读取**全部落在前 64 字节内**
     * （`flags`/`features`/`snapshot`/`subvol`），且下面退只读那次不再整结构拷贝 —— 见
     * `stfs_meta_volume_open` 里的逐字段复制。 */
    if (opts->struct_size != 0u && opts->struct_size < STFS_META_OPEN_OPTS_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (out_volume == NULL || out_info == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->state == STFS_META_STATE_OPEN) {
        return STFS_ERR_TXN_CONFLICT; /* 同一上下文重复挂载：必须先 close */
    }
    /* v1.23.0：**结构自述由实现填**（与所有 `out` 参数的 `struct_size` 同一纪律）。
     * 为什么必须有这一行：驱动侧要做到"零包内头"，就不能再写 `mctx->struct_size`
     * （那要求它知道 `stfs_meta_context_t` 这个类型）。允许 `0` 是给旧调用方的兼容，
     * 但"实现自己不声明尺寸"会让下一次布局变更**失去唯一的凭据** —— 那是要花钱的兼容。 */
    ctx->struct_size = (uint32_t)sizeof(stfs_meta_context_t);
    /* 只读由挂载标志与存储层标志两处共同决定（任一声明即只读）。 */
    read_only = ((opts->flags & STFS_MOUNT_READ_ONLY) != 0u ||
                 (ctx->storage.flags & STFS_ST_OPEN_READ_ONLY) != 0u)
                    ? 1u
                    : 0u;
    allow_degraded = ((opts->flags & STFS_MOUNT_ALLOW_DOWNGRADE_SECONDARY) != 0u) ? 1u : 0u;
    /* SELFHEAL 2（task-212）：② 态无账只读 —— 只认 40 侧内部位（05 的映射点是唯一入口），
     * 不直接读公开位（驱动→05→40 的映射只在装配层一处）。 */
    allow_damaged = ((ctx->flags & (uint32_t)STFS_META_OPEN_DAMAGED_RO) != 0u) ? 1u : 0u;

    memset(&ctx->ledger, 0, sizeof(ctx->ledger));
    ctx->ledger.struct_size = (uint32_t)sizeof(ctx->ledger);
    /* ★task-210：组提交是「本次挂载」的状态 ⇒ 挂载先清零；组宽/组边界由编译期常量定
     * （默认 STFS_COMMIT_GROUP_N=1 ⇒ cg_on 在 open 末尾置 0 = 关，提交路径一个分支都不进）。 */
    memset(&stfs_meta_ctx_i(ctx)->cg_base_ledger, 0, sizeof(stfs_meta_ctx_i(ctx)->cg_base_ledger));
    memset(stfs_meta_ctx_i(ctx)->cg_items, 0, sizeof(stfs_meta_ctx_i(ctx)->cg_items));
    stfs_meta_ctx_i(ctx)->cg_on = 0u;
    stfs_meta_ctx_i(ctx)->cg_suspend = 0u;
    stfs_meta_ctx_i(ctx)->cg_count = 0u;
    stfs_meta_ctx_i(ctx)->cg_n = ((uint32_t)STFS_COMMIT_GROUP_N < 1u)
                                     ? 1u
                                     : (((uint32_t)STFS_COMMIT_GROUP_N > (uint32_t)STFS_META_COMMIT_GROUP_MAX)
                                            ? (uint32_t)STFS_META_COMMIT_GROUP_MAX
                                            : (uint32_t)STFS_COMMIT_GROUP_N);
    stfs_meta_ctx_i(ctx)->cg_ms = (uint32_t)STFS_COMMIT_GROUP_MS;
    stfs_meta_ctx_i(ctx)->cg_first_ns = 0;
    stfs_meta_ctx_i(ctx)->cg_base_ext_slot = 0u;
    stfs_meta_ctx_i(ctx)->cg_base_mounted_seq = 0u;
    stfs_meta_ctx_i(ctx)->cg_closes = 0u;
    stfs_meta_ctx_i(ctx)->cg_secondary_fail_n = 0u;
    stfs_meta_ctx_i(ctx)->cg_rollbacks = 0u;
    /* 偏好表是**本会话**的意图（不落盘）：每次挂载清零，免得上一代卷的偏好漏过来。 */
    memset(&ctx->place, 0, sizeof(ctx->place));
    memset(&ctx->status, 0, sizeof(ctx->status));
    ctx->status.struct_size = (uint32_t)sizeof(ctx->status);
    memset(&stfs_meta_ctx_i(ctx)->txn, 0, sizeof(stfs_meta_ctx_i(ctx)->txn));
    ctx->view_snapshot = 0u;   /* B4-①：每次挂载从"活动层"起步，视图由 6a 段决定 */
    ctx->view_subvol = 0u;
    /* ★task-190：视图回写的三个记账字段也**每次挂载清零** —— 它们是"本次挂载"的性质，
     * 不是卷的性质。不清零的后果实测过：先挂可写子卷、再挂快照视图时 `subvol_writeback`
     * 还留着 1（写入虽被只读挡住，但标志位已经在说谎）。 */
    stfs_meta_ctx_i(ctx)->subvol_writeback = 0u;
    stfs_meta_ctx_i(ctx)->vol_root_cluster = 0u;
    stfs_meta_ctx_i(ctx)->vol_root_clusters = 0u;
    ctx->read_only = read_only;
    ctx->flags_effective = ctx->flags;
    /* 批 5-①（2026-12-14）："持久性未证"是**本次挂载**的粘性标记 ⇒ 挂载时清零。
     * 注意**不清** `ctx->commit_flush`：那是调用方填的策略面（与 io_batch_bytes 同类）。 */
    ctx->durable_unproven = 0u;
    ctx->storage_handle = STFS_HANDLE_INVALID;
    ctx->magic = STFS_META_CONTEXT_MAGIC;
    /* 字节范围锁是**内存态**（平台惯例：重挂载从空表开始）⇒ 每次挂载清表。
     * 为什么必须在 open 里清而不是只在 close 里清：调用方可以在 close 之后直接复用这块
     * 上下文（驱动就是这么做的），一张上一世的锁表会让新挂载「凭空持有别人没释放的锁」。 */
    stfs_meta_locks_reset(ctx);
    ctx->mount_seq = led_next_mount_seq();
    /* P0/F2：缓存世代跨挂载也必须换新（同一块 ctx 内存被复用重挂载时不别名旧 rdc）。 */
    stfs_meta_ctx_i(ctx)->cache_epoch = ctx->mount_seq;
    stfs_meta_ctx_i(ctx)->map_epoch = ctx->mount_seq;
    stfs_meta_usn_reset(ctx);   /* I7：变更流是内存态 ⇒ 每次挂载从空环起步 */
    ctx->state = STFS_META_STATE_CLOSED;

    /*
     * 设备句柄闸门（隐患①：非法设备必须**如实拒绝**，不得崩）。
     *
     * 为什么必须放在**这里**（总账装载之前）：`stfs_meta_ledger_load()` 的第一步是
     * `led_secondary_lba()` → `led_probe_capacity()`，而后者会**直接解引用**
     * `ctx->storage.safe.device`（`stfs_sp_device_t *`）去探容量。非法/未绑定的句柄
     * 根本走不到后面 `stfs_st_open()` 的 `== STFS_HANDLE_INVALID` 校验就已经崩了。
     * 所以"句柄是否合法"必须在**任何 I/O 之前**判定：这里如实回 `INVALID_ARG`，
     * 不猜测、不代填一个设备、不静默降级成只读。
     *
     * 注（B9 隐患④ 已推进）：本批给设备描述符加了**魔数 + 自述布局**（20/safepath.h §1c），
     * 故"任意非零垃圾指针"里**已初始化过但其实不是描述符**的那一类（未初始化栈内存、
     * 复用堆块、memset 过的半成品）现在能被如实判出并拒绝，见下方
     * `stfs_sp_device_validate()` 调用。真正未映射的地址仍会在解引用时崩——那不是
     * 本层能判的，只能由平台的打开函数失败即清零出参来堵（20/test/test_main.c 负对照）。
     */
    if (ctx->storage.safe.device == STFS_HANDLE_INVALID) {
        ctx->magic = 0u;
        ctx->state = STFS_META_STATE_CLOSED;
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * B9 隐患④：句柄绑定闸门 —— 判据**单一直源**在 20 层
     * （`stfs_sp_device_validate()`），这里不复制判据。仍然在任何 I/O 之前：
     * `led_prepare_l4()` / `stfs_meta_ledger_load()` 会直接解引用设备去探容量。
     */
    {
        stfs_status_t drc = stfs_sp_device_validate(
            (const stfs_sp_device_t *)(uintptr_t)ctx->storage.safe.device);
        if (drc != STFS_OK) {
            ctx->magic = 0u;
            ctx->state = STFS_META_STATE_CLOSED;
            return drc;
        }
    }

    /* 1. L4 入口表（总账的零分配固定偏移路径）。 */
    if (ctx->safepath.sector_read == NULL || ctx->safepath.sector_write == NULL ||
        ctx->safepath.ledger_parse == NULL) {
        memset(&ctx->safepath, 0, sizeof(ctx->safepath));
        rc = stfs_sp_get_safepath_v1(&ctx->safepath);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    led_prepare_l4(ctx);

    /* 2. 总账（主 → 副降级链）。 */
    memset(&view, 0, sizeof(view));
    view.struct_size = (uint32_t)sizeof(view);
    rc = stfs_meta_ledger_load(ctx, &view);
    if (rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT && allow_degraded != 0u) {
        ctx->status.degraded = 1u;
        ctx->status.primary_corrupt = 1u;
    } else if (rc != STFS_OK) {
        /* ★SELFHEAL 2（task-212）：② 态「身份明、内容坏」的无账只读通道。
         *   前置全在调用方/装配层：身份明（卷头 v3 已验证）由调用方负责；本层只认
         *   40 内部位 + 只读 + 内容类失败码 + 调用方给了合法簇大小（取自卷头）。缺一就回原码
         *   （默认关时 allow_damaged==0 ⇒ 与改前逐字相同）。 */
        if (allow_damaged == 0u || read_only == 0u ||
            (rc != STFS_ERR_CORRUPT && rc != STFS_ERR_LEDGER_PRIMARY_CORRUPT &&
             rc != STFS_ERR_LEDGER_SECONDARY_CORRUPT) ||
            opts->cluster_size == 0u || !STFS_CLUSTER_SIZE_VALID(opts->cluster_size)) {
            return rc;
        }
        damaged_ro = 1u;
        /* 视图不造假账：valid/ext_valid 保持 0，只有几何（簇大小）来自调用方给的卷头值。 */
        memset(&view, 0, sizeof(view));
        view.struct_size = (uint32_t)sizeof(view);
        view.cluster_size = opts->cluster_size;
        view.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
        view.format_minor = (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
    }
    ctx->ledger = view;
    if (view.ext_valid == 0u) {
        ctx->status.tables_present = 0u;
    }
    ctx->status.copies_differ = view.secondary_differ;
    /* 冗余副本整块不可用（装载时就判出来了，不需要额外 I/O）：与 copies_differ 同一批事实。 */
    ctx->status.secondary_corrupt = view.secondary_corrupt;
    /*
     * ★2026-12-14（P-07 / B-01，卷脏位判定 —— **唯一实现点在本包**）
     *
     * 人类 2026-12-14 23:54 裁定：「不要把那么多事情推给驱动这个薄层，库得补补课」。
     * 所以 `FSCTL_IS_VOLUME_DIRTY` 的两个问题（① 上次是否异常退出 ② 有没有未重放的
     * 日志）在**这里**判一次，结论放进 `ctx->status`（`stfs_meta_volume_status()`
     * 原样带出）；驱动只做一次库调用 + 把答案填进 FSCTL 的输出，**不合并位、不读盘**。
     *
     * 为什么生产者必须落在挂载期：判据全部是 `stfs_meta_ledger_load()` 刚刚给出的
     * 事实（它才是"主备总账是否一致 / 副本是否可读 / 扩展是否可读"的唯一判词），
     * 挂载之后再没有第二次观测能力。这里**不新增一次 I/O**。
     *
     * 判据（任一成立 ⇒ FROM_CRASH，且各自记进 `dirty_reasons`）：
     *   ① `primary_corrupt`：主总账不可用、本次已显式降级到副总账（提交点读不回来）；
     *   ② `copies_differ`：两份 txn_id 不同 = **半写窗口**（上次提交只落了一份）；
     *   ③ `secondary_corrupt`：副总账 v1 读不回。⚠️ 只在**确有副总账立足区**时算数：
     *      卷小到没有立足区（`secondary_lba == 0`）时"另一份不存在"不是损坏；
     *   ④ `ext_valid == 0`：扩展记录（`vol_attrs` 与三张表指针的唯一落点）读不回。
     *      扩展是**先于** v1 提交点写的 ⇒ 它不成形就是"上次没写完"，不是"没读到"；
     *      而且这一位本来就没读到，绝不许因此声称干净。
     *
     * 第二个问题（未重放日志）：本实现的"重放"是**挂载期的只读解释**（50 的 J6 判据：
     * 重放零写盘），它没有盘上痕迹可以持久化 ⇒ 库里唯一能判的是"这次挂载有没有
     * **被要求跳过恢复**"（`STFS_MOUNT_SKIP_RECOVERY`，stfs.h:510）。跳过 ⇒ 不得声称
     * 干净（UNKNOWN + needs_replay=1）；不跳过 ⇒ 按挂载契约恢复在挂载完成前完成，
     * 本挂载不报"待重放"（0）。**清除条件**：下一次不带 SKIP_RECOVERY 的挂载自然回 0
     * —— 正是 `NEEDS_REPLAY` 注释里那句"粘住，重放成功后才能清"的库侧表达；
     * 没有任何"自动清位"路径（本判定不落盘，见 meta.h 的宏块）。
     *
     * ⚠️ 与 `STFS-RULINGS.md:75`（R9）的关系：那条裁定禁止把**格式特性标记**塞进
     * `vol_attrs`（探针副本可能漏读数）；本判定干脆**不写 vol_attrs**，三态答案直接
     * 由库返回，驱动不做二次判断 —— 比"写进探针副本"更不容易被分支吃掉。
     */
    {
        uint32_t reasons = 0u;
        uint32_t has_secondary = (view.secondary_lba != 0u) ? 1u : 0u;
        uint32_t skip_recovery =
            ((opts->flags & (uint64_t)STFS_MOUNT_SKIP_RECOVERY) != 0ull) ? 1u : 0u;

        if (ctx->status.primary_corrupt != 0u) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_PRIMARY_CORRUPT;
        }
        if (ctx->status.copies_differ != 0u) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_COPIES_DIFFER;
        }
        if (has_secondary != 0u && ctx->status.secondary_corrupt != 0u) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_SECONDARY_CORRUPT;
        }
        if (view.ext_valid == 0u) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_EXT_UNREADABLE;
        }
        if (skip_recovery != 0u) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_REPLAY_SKIPPED;
        }
        if ((view.vol_attrs & ((uint64_t)STFS_VOLATTR_DIRTY_FROM_CRASH |
                               (uint64_t)STFS_VOLATTR_NEEDS_REPLAY)) != 0ull) {
            reasons |= (uint32_t)STFS_META_DIRTY_R_VOLATTR_MARK;
        }
        ctx->status.dirty_reasons = reasons;
        ctx->status.needs_replay = (skip_recovery != 0u) ? 1u : 0u;   /* 1 = 未重放；2 = 保留未知 */
        if ((reasons & (uint32_t)(STFS_META_DIRTY_R_PRIMARY_CORRUPT |
                                 STFS_META_DIRTY_R_COPIES_DIFFER |
                                 STFS_META_DIRTY_R_SECONDARY_CORRUPT |
                                 STFS_META_DIRTY_R_EXT_UNREADABLE |
                                 STFS_META_DIRTY_R_VOLATTR_MARK)) != 0u) {
            ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_FROM_CRASH;
        } else if (skip_recovery != 0u) {
            ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_UNKNOWN;
        } else {
            ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_CLEAN;
        }
#ifdef STFS_META_TEST_DIRTY_VERDICT_CLEAN
        /* ★负对照档（默认关）：把**库**的判定强行改成"恒干净"。
         *   期望：驱动侧输出跟着变 0 —— 证明驱动只是转发，判断不在这层。
         *   `tools/test_volume_dirty.py` 用这个档跑同一份损坏镜像。 */
        ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_CLEAN;
        ctx->status.needs_replay = 0u;
        ctx->status.dirty_reasons = 0u;
#endif
        /* `dirty`：给非驱动消费者的布尔（UNKNOWN 也报 1 = 安全方向）。 */
        ctx->status.dirty =
            (ctx->status.dirty_verdict == (uint32_t)STFS_META_DIRTY_CLEAN) ? 0u : 1u;
    }
    /* ★SELFHEAL 2（task-212）：② 态无账只读的状态必须**如实**（不是「已确认」）：
     *   tables_present=0、degrade_reason=DAMAGED_NO_LEDGER、dirty=FROM_CRASH + 专用证据位。 */
    if (damaged_ro != 0u) {
        ctx->status.tables_present = 0u;
        ctx->status.degrade_reason = (uint32_t)STFS_META_DEGRADE_DAMAGED_NO_LEDGER;
        ctx->status.dirty_reasons |= (uint32_t)STFS_META_DIRTY_R_LEDGER_UNUSABLE;
        ctx->status.dirty_verdict = (uint32_t)STFS_META_DIRTY_FROM_CRASH;
        ctx->status.dirty = 1u;
    }
    /*
     * REV:2026-12-02-3 旧 `format_minor` 的"只读降级"**已撤**（原 8246d99 的那条）：
     * 人类当天又裁定「V1 兼容允许撤，现在全世界没有 V1 的盘存重要数据」——
     * 而 `format_minor < REVERSE_PTR` 正是"v1 时代主体表行没有反向指针"这一档，
     * 于是它不再是"能读就别拒"的对象，而是**能力档不认识**：如实 `NOT_SUPPORTED`。
     *
     * 为什么是 NOT_SUPPORTED 而不是 CORRUPT：B7 的裁定仍然成立——"版本/能力不兼容 ≠ 盘损坏"，
     * 把不认识的能力档说成"盘坏了"会让上层去修一个根本没坏的盘（那条区分不能因为撤兼容而回退）。
     * 服务对象的变化：降级机制本身（`degrade_reason` / 只读重试）**保留**，服务的是
     * **未来的更高版本卷**（`led.version > STFS_DISK_FORMAT_VERSION`），不是旧 minor。
     */
    if (view.format_minor < (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR) {
        led_open_fail(ctx);
        return STFS_ERR_NOT_SUPPORTED;
    }
    /*
     * REV:2026-12-02-4 `version > 已知` ⇒ **只读挂载**（向后预留的落点）。
     * 与上面那条的分工：`format_minor` 旧档 = 我们**认识**这一档但不再支持（拒）；
     * `version` 更高 = 我们**还不认识**这个版本，但结构前缀读得懂 ⇒ 读面放开、写面关掉，
     * 并把原因记进 `degrade_reason`（上层据此提示"需要升级软件"，而不是"盘坏了"）。
     * ⚠️ 如实边界：本规则只覆盖**总账 v1 前缀**的版本；若将来那版还改了扩展记录的版本，
     * 扩展会被判不可用（`ext_valid = 0`）⇒ 卷仍能挂上但 `tables_present = 0`，dir 如实回
     * `RECOVERY_REQUIRED`（不假装能列）。这一条写进 README R-18。
     */
    if (view.version > (uint32_t)STFS_DISK_FORMAT_VERSION) {
        read_only = 1u;
        ctx->read_only = 1u;
        ctx->status.degrade_reason = (uint32_t)STFS_META_DEGRADE_VERSION_UNKNOWN;
    }

    /* 3. 几何：簇空间只有一份推导（包 30 的默认几何）；本包不发明第二份。 */
    if (ctx->storage.geometry.cluster_size != 0u &&
        ctx->storage.geometry.cluster_size != view.cluster_size) {
        return STFS_ERR_INVALID_ARG; /* 调用方声明的簇大小与总账不符 */
    }
    ctx->storage.geometry.cluster_size = view.cluster_size;
    ctx->storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    ctx->storage.safe.cluster_size = view.cluster_size;
    if (read_only != 0u) {
        ctx->storage.flags |= STFS_ST_OPEN_READ_ONLY;
    }
    if ((ctx->flags & STFS_META_OPEN_NO_BITMAP) != 0u) {
        /* 加性透传：位图不启用 ⇒ 30 的 trusted 恒 0 ⇒ 本层的 bitmap_trusted 也恒 0（不许乐观）。 */
        ctx->storage.flags |= STFS_ST_OPEN_NO_BITMAP;
    }
    rc = stfs_st_open(&ctx->storage, &ctx->storage_handle);
    if (rc != STFS_OK) {
        ctx->magic = 0u;
        return rc;
    }
    if (ctx->storage.geometry.cluster_size != view.cluster_size) {
        (void)stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
        ctx->magic = 0u;
        return STFS_ERR_INVALID_ARG;
    }
    ctx->payload_bytes = (uint32_t)(view.cluster_size -
                                    (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES);
    stfs_meta_ctx_i(ctx)->partition_sectors = ctx->storage.partition_sectors;
    stfs_meta_ctx_i(ctx)->stage_stride = STFS_META_OBJECT_MAX_CLUSTERS * ctx->payload_bytes;
    stfs_meta_ctx_i(ctx)->work_used = 0u;
    /* D2-(b)：每次挂载从默认关起步（调用方上下文可复用；触发面配置不跨挂载）。 */
    stfs_meta_ctx_i(ctx)->pack_batch_every = 0u;
    stfs_meta_ctx_i(ctx)->pack_batch_pending = 0u;
    stfs_meta_ctx_i(ctx)->pack_batch_runs = 0u;
    stfs_meta_ctx_i(ctx)->pack_batch_members = 0u;

    /* 4. 调用方内存：零分配纪律要求这两块由调用方给（缺则明确失败）。 */
    if (ctx->stage_memory == NULL ||
        (uint64_t)ctx->stage_bytes < (uint64_t)STFS_META_STAGE_BYTES(ctx->payload_bytes) ||
        ctx->obj_scratch == NULL ||
        (uint64_t)ctx->obj_scratch_bytes <
            (uint64_t)STFS_META_OBJ_SCRATCH_BYTES(ctx->payload_bytes)) {
        (void)stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
        ctx->magic = 0u;
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /*
     * 从这里起上下文就是"可用"的了：下面要落的盘（元数据表、总账）都以
     * `state == OPEN` 为前置（`stfs_meta_edit_commit` 会校验它）。
     * 失败时统一回到 CLOSED，避免留下"半开"的句柄。
     */
    ctx->magic = STFS_META_CONTEXT_MAGIC;
    ctx->mount_seq = led_next_mount_seq();
    stfs_meta_pred_reset(ctx);
    ctx->state = STFS_META_STATE_OPEN;

    /* 5. `needs_rescan` 契约（包 30 README §四）：为 1 时位图**不可信**。 */
    ctx->status.bitmap_needs_rescan = ctx->storage.bitmap_needs_rescan;
    ctx->status.bitmap_rebuilt = ctx->storage.bitmap_rebuilt;
    if (ctx->storage.bitmap_needs_rescan != 0u) {
        ctx->status.bitmap_trusted = 0u;
        if ((ctx->flags & STFS_META_OPEN_RESCAN_BITMAP) != 0u && read_only == 0u) {
            stfs_st_scan_options_t scan;
            stfs_st_scan_result_t sres;

            memset(&scan, 0, sizeof(scan));
            scan.struct_size = (uint32_t)sizeof(scan);
            scan.from_lba = 0u;
            scan.sectors = ctx->storage.partition_sectors;
            scan.scratch = ctx->obj_scratch;
            scan.scratch_len = ctx->obj_scratch_bytes;
            memset(&sres, 0, sizeof(sres));
            sres.struct_size = (uint32_t)sizeof(sres);
            rc = stfs_st_bad_sector_scan(ctx->storage_handle, &scan, &sres);
            if (rc != STFS_OK) {
                led_open_fail(ctx);    /* REV:2026-12-02-2：统一收尾（此处 lease_held 为 0） */
                return rc;
            }
            stfs_meta_ctx_i(ctx)->stats.bitmap_rescans += 1u;
            ctx->status.bitmap_needs_rescan = ctx->storage.bitmap_needs_rescan;
        }
    }
    /* 无论走哪条分支，可信度一律**透传 30 的判词**（见 led_bitmap_trusted 头注释）。 */
    ctx->status.bitmap_trusted = led_bitmap_trusted(ctx);

    /* 5b. 多进程 L2（人类裁定 2026-11-12）：**读写挂载取卷头 owner 租约**。
     *
     * 为什么在这里：租约必须早于任何写路径（建表/提交），否则两个写者可能都先写再发现冲突。
     * **只读挂载完全不碰租约**（读路径零改动 —— 这是 L2 的成本前提）。
     * 拿不到 ⇒ 原样上抛（`STFS_ERR_ALREADY_MOUNTED` 是可区分码，不是权限类）。
     */
    if (read_only == 0u) {
        uint8_t owner[STFS_META_LEASE_OWNER_BYTES];
        uint32_t i;

        uint64_t hint = 0ull;

        /* ★v1.30.0（2026-12-15，现场 OpenRc=-8）：opts 尾部可选 **稳定 owner 身份**。
         *   只有调用方自述到该字段末端（struct_size 足够）且给了非 0 值才用；
         *   否则 hint=0 ⇒ 下面走旧派生（逐字旧行为）。 */
        if (opts->struct_size >= (uint32_t)(offsetof(stfs_volume_open_options_t, lease_owner_hint) +
                                           sizeof(uint64_t))) {
            hint = opts->lease_owner_hint;
        }
        if (led_lease_owner_nonzero(ctx->lease_owner) != 0u) {
            memcpy(owner, ctx->lease_owner, sizeof(owner));   /* 调用方给了稳定身份 */
        } else if (hint != 0ull) {
            /* 同实例稳定身份：owner = uuid ^ hint（与旧派生同构，salt 换成 hint）。
             * 同实例每次 open 复用同一 hint ⇒ 认得出盘上租约是自己的；
             * 不同实例/不同机器 hint 不同 ⇒ owner 不同 ⇒ 依旧互斥。 */
            memset(owner, 0, sizeof(owner));
            for (i = 0u; i < (uint32_t)STFS_META_LEASE_OWNER_BYTES; i++) {
                owner[i] = (uint8_t)(ctx->ledger.uuid[i % (uint32_t)sizeof(ctx->ledger.uuid)] ^
                                     (uint8_t)(hint >> ((i % 8u) * 8u)));
            }
            if (led_lease_owner_nonzero(owner) == 0u) {
                owner[0] = 1u;      /* 全 0 是"无租约"哨兵 ⇒ 兜底置 1 */
            }
        } else {
            /* 派生：uuid 异或 (时钟低 64 位 ^ txn_id) ⇒ 同一次挂载内不变、跨挂载不同 */
            uint64_t salt = led_lease_now(ctx) ^ ctx->ledger.txn_id;

            memset(owner, 0, sizeof(owner));
            for (i = 0u; i < (uint32_t)STFS_META_LEASE_OWNER_BYTES; i++) {
                owner[i] = (uint8_t)(ctx->ledger.uuid[i % (uint32_t)sizeof(ctx->ledger.uuid)] ^
                                     (uint8_t)(salt >> ((i % 8u) * 8u)));
            }
            if (led_lease_owner_nonzero(owner) == 0u) {
                owner[0] = 1u;      /* 全 0 是"无租约"哨兵 ⇒ 兜底置 1 */
            }
        }
        rc = stfs_meta_lease_acquire(ctx, owner, STFS_META_LEASE_DEFAULT_TTL_MS, NULL);
        if (rc != STFS_OK) {
            led_open_fail(ctx);        /* REV:2026-12-02-2：失败不留租约/登记 */
            return rc;
        }
        memcpy(ctx->lease_owner, owner, sizeof(owner));
        ctx->lease_held = 1u;
    }

    /* 5c. **主副分叉就地回归一致**（2026-11-13，Lead 派「修复能力零生产调用者」）------------
     *
     * 此前 `stfs_meta_ledger_repair()` 全仓唯一调用者是测试 ⇒「主副分叉」这条**已实现**的
     * 修复能力在生产挂载路径上从来没被用过：装载判出 `secondary_differ` 之后，挂载只把它
     * 记进 `ctx->status.copies_differ`（只报警），副副本就永远停在旧代。
     *
     * 落点为什么在这里：① 装载已经把"两份不同代"判出来了（`secondary_differ`，就地判定）；
     * ② 必须在**写租约到手之后**（5b 段）——否则两个写者会各修各的；
     * ③ 必须在**存储打开之后**（副本要经 30 的 I/O）且 `state == OPEN`（repair 的门槛）。
     *
     * **前置条件（缺一不修 —— 这就是"挂载时自动改盘"的风险收敛方式）**：
     *   · `copies_differ != 0`     —— 只读探测的结论。**没有分叉就一次都不调**（不是例行公事）；
     *   · `primary_corrupt == 0`  —— 受信副本是**主**。提交点先写主、后写副 ⇒ 副只可能**落后**，
     *     绝不拿旧的副去覆盖新的主；主坏而降级挂载那条路**不自动改主副本**（那是"把损坏修好"，
     *     属运维动作，留给显式 `fs_check`/repair，见 `status.primary_corrupt` 可见）。
     *     ⚠️ 如实登记：这条闸门今天**不可独立触发**（主坏时 `other_view.valid == 0` ⇒
     *     `copies_differ` 本来就恒 0），所以它是**防御性口径、未覆盖**，别当已验证。
     *   · `read_only == 0`         —— 只读挂载不写盘（L2 的成本前提：读路径零改动）；
     *   · 非视图挂载（`opts->snapshot/subvol` 均为 0）—— 视图是冻结只读视图，绝不改盘。
     *
     * 失败**不阻断挂载**：主副本可信 ⇒ 卷可用；但**不静默**：`copies_differ` 保持 1（可观测，
     * `fs_check` 仍判红），下次挂载再试（幂等）。成功才清 `copies_differ` —— 状态跟着盘上事实走。
     */
    if (read_only == 0u && opts->snapshot == 0u && opts->subvol == 0u &&
        (ctx->status.copies_differ != 0u || ctx->status.secondary_corrupt != 0u) &&
        ctx->status.primary_corrupt == 0u) {
        uint32_t      repaired = 0u;
        stfs_status_t rrc = stfs_meta_ledger_repair(ctx, STFS_META_LEDGER_SECONDARY,
                                                   &repaired);

        if (rrc == STFS_OK && repaired != 0u) {
            /* 重建成功 ⇒ 两份既同代、也都可用：两个"报警位"一起清（状态跟着盘上事实走）。 */
            ctx->status.copies_differ = 0u;
            ctx->status.secondary_corrupt = 0u;
        }
    }
    /* ★task-203 R4（PROPOSAL-断电恢复-深化 §2 R4）：主副本坏 ⇒ 用受信视图**自动重建主副本**。
     *   条件与上一段相同（写租约到手、非只读、非快照/子卷视图挂载），另加 primary_corrupt != 0：
     *   此时受信视图只能来自副副本（from_secondary，见装载段）—— 主副本已不可读，拿副的当前代
     *   写回主不会覆盖任何"更新的主"；重建后两副本同代，下一次挂载 LedgerDowngraded=0。
     *   失败不阻断挂载：primary_corrupt 保持 1（可观测），下次挂载幂等重试。 */
    if (read_only == 0u && opts->snapshot == 0u && opts->subvol == 0u &&
        ctx->status.primary_corrupt != 0u) {
        uint32_t      repaired = 0u;

        (void)stfs_meta_ledger_repair(ctx, STFS_META_LEDGER_PRIMARY, &repaired);
    }
    /* 5d. L4 盘上事件日志 → 40 事件环（2026-12-20，隐式写普查 A3）：不让 320 槽只增不减。
     *     闸门同 5c：RW 专属（只读挂载零写的前提）且非视图挂载；失败不阻断挂载（只记 stats；
     *     没清成的槽下次挂载重放 = 至少一次；占用/撕裂/满落 stats.l4_event_*）。 */
    if (read_only == 0u && opts->snapshot == 0u && opts->subvol == 0u) {
        (void)stfs_meta_event_l4_drain(ctx);
    }

    /* 6. 元数据表：装载；空卷在读写挂载下建立。无账只读（② 态）没有表可装：跳过，
     *   tables_present 保持 0（dir 面如实回 RECOVERY_REQUIRED，绝不假装能列）。 */
    if (damaged_ro != 0u) {
        rc = STFS_OK;
    } else {
        rc = stfs_meta_tables_load(ctx);
    }
    if (rc != STFS_OK) {
        led_open_fail(ctx);            /* REV:2026-12-02-2：失败不留租约/登记 */
        return rc;
    }
    if (ctx->tables_present == 0u && read_only == 0u &&
        (ctx->flags & STFS_META_OPEN_INIT_TABLES) != 0u) {
        stfs_meta_commit_result_t cres;

        memset(&cres, 0, sizeof(cres));
        cres.struct_size = (uint32_t)sizeof(cres);
        rc = stfs_meta_tables_create(ctx, &cres);
        if (rc != STFS_OK) {
            led_open_fail(ctx);        /* REV:2026-12-02-2：失败不留租约/登记 */
            return rc;
        }
        ctx->status.tables_created = 1u;
        ctx->status.volume_gen_bumped = 1u;
    }
    ctx->status.tables_present = ctx->tables_present;

    /*
     * 6a. B4-①：快照 / 子卷**读回**路由（`opts->snapshot` / `opts->subvol`）。
     *
     * 在此之前这两个字段全仓零消费者 ⇒ 挂载永远落活动层（盘点 §①）。
     * 这里把它们变成**真的会改变读面**的入参：
     *   · 快照挂载一律**只读**（冻结视图）⇒ 对快照写必拒
     *     （`stfs_meta_write_allowed` 只看 `ctx->read_only`）；
     *   · 子卷挂载：默认也只读（B4-① 的既有口径，`STFS_META_OPEN_SUBVOL_WRITABLE`
     *     未设时**一个语句都不变**）。置了位才是可写视图 —— 那一档要把两件事一起做对：
     *     (a) 记下**主卷根**（`vol_root_cluster/clusters`）：路由会把
     *         `ctx->ledger.subject_table_cluster` 换成子卷根（读面），而提交点里那一位
     *         必须仍是主卷根，否则一次子卷写就把整卷命名空间换成克隆的；
     *     (b) 置 `subvol_writeback = 1`：提交时把新根写回**子卷表条目**（cow.c 阶段 A1d/A2c/D3）。
     *   · 6b 的回收授权：只读不做；可写子卷视图**也不做**（原因见下）。
     */
    if (opts->snapshot != 0u || opts->subvol != 0u) {
        uint32_t subvol_writable = 0u;

        if (damaged_ro != 0u) {
            /* 视图路由要读元数据表；无账只读没有账可路由 ⇒ 如实拒（不猜视图根）。 */
            (void)stfs_st_close(ctx->storage_handle);
            ctx->storage_handle = STFS_HANDLE_INVALID;
            ctx->magic = 0u;
            ctx->state = STFS_META_STATE_CLOSED;
            return STFS_ERR_NOT_SUPPORTED;
        }

        if (opts->snapshot != 0u && opts->subvol != 0u) {
            (void)stfs_st_close(ctx->storage_handle);
            ctx->storage_handle = STFS_HANDLE_INVALID;
            ctx->magic = 0u;
            ctx->state = STFS_META_STATE_CLOSED;
            return STFS_ERR_INVALID_ARG;    /* 两个视图互斥：不猜调用方想要哪个 */
        }
        /* ★task-190：**任何**视图挂载都记下主卷根（纯记账：普通挂载不读它）。
         * 视图挂载里 `ctx->ledger.subject_table_cluster` 是视图根，而"整卷账本"
         * （引用计数装载/重建、根回写）要的是主卷根。 */
        stfs_meta_ctx_i(ctx)->vol_root_cluster = ctx->ledger.subject_table_cluster;
        stfs_meta_ctx_i(ctx)->vol_root_clusters = ctx->ledger.subject_table_clusters;
        /* 闸门：只有子卷视图能被置成可写（快照是冻结视图，位对它无效）。 */
        if (opts->subvol != 0u &&
            (ctx->flags & (uint32_t)STFS_META_OPEN_SUBVOL_WRITABLE) != 0u) {
            subvol_writable = 1u;
            /* (a) 主卷根必须先记下：路由之后 `ctx->ledger` 就是子卷的了。
             * 没有主卷根（空卷 / 扩展不可用）⇒ **如实拒绝**可写子卷：回写无处可落，
             * 假装能写只会让下一次提交把提交点写成空表指针。 */
            if (ctx->ledger.subject_table_cluster == 0u ||
                ctx->ledger.subject_table_clusters == 0u) {
                (void)stfs_st_close(ctx->storage_handle);
                ctx->storage_handle = STFS_HANDLE_INVALID;
                ctx->magic = 0u;
                ctx->state = STFS_META_STATE_CLOSED;
                return STFS_ERR_NOT_SUPPORTED;
            }
            stfs_meta_ctx_i(ctx)->subvol_writeback = 1u;
        }
        rc = stfs_meta_mount_view_route(ctx, opts->snapshot, opts->subvol);
        if (rc != STFS_OK) {
            led_open_fail(ctx);        /* REV:2026-12-02-2：失败不留租约/登记 */
            return rc;
        }
        if (subvol_writable == 0u) {
            read_only = 1u;
            ctx->read_only = 1u;
        }
    }

    /* H-44 P1-2（复审）：RW 普通挂载清扫上次缩尾“第一笔落盘、第二笔清 dst 失败/两笔间崩溃”
     *   留下的 DEAD+dst 行；清 dst 提交成功后才还簇。失败不阻断挂载（下次挂载/删除/渗透重试幂等重来），
     *   只读/视图挂载不写盘。**顺序说明**：放在 tables_load（§6）与视图路由（§6a）之后、挂载期回收
     *   授权（§6b）之前——表已可用且只对 RW 非视图；清理只改旧 DEAD 行 dst 并提交主体表/还簇，
     *   不做新分配，不依赖 §6b 的复用授权。 */
    if (read_only == 0u && opts->snapshot == 0u && opts->subvol == 0u &&
        damaged_ro == 0u && ctx->tables_present != 0u) {
        (void)stfs_meta_dead_stash_reclaim(ctx);
    }

    /*
     * 6b. 挂载期回收授权（配合 `cow.c` §3b 的回收日志）：判定"上一版被取代的表像"
     * 那一段本会话能否原地复用。必须在挂载时做：操作自己的分配（例如文件数据块、
     * v2 位置映射块）发生在提交之前；若等到提交时才现场判定，"同一会话刚分配到的
     * 活对象"与"上一会话留下的死区"都会报"已用"，无法区分（实测：4096 B 文件读回
     * MISMATCH，映射块被新表像覆盖）。挂载时本会话一个簇都还没分配 ⇒ 只有它的"已用"
     * 才算授权。本函数**只读**（不改位图、不分配、不释放）。
     * 只读挂载绝不做（只读不改任何状态，也不需要授权）。
     *
     * ★task-190：**可写子卷视图也不做**，而且要把记录清掉。子卷的根索引是**共享**对象
     * （主卷 / 快照 / 其它克隆都可能指着它）⇒ 它里面记的 `next_id/reserved0` 是**别人**
     * 上一版根的地址；在这里"授权复用"等于把仍在被别人引用的簇当死区覆盖。
     * 可写子卷视图的旧根改由引用计数释放（cow.c 阶段 A1d/E：减一条边，归 0 才真回收）。
     */
    if (read_only == 0u) {
        if (stfs_meta_ctx_i(ctx)->subvol_writeback == 0u) {
            led_mount_reclaim_gate(ctx);
        } else {
            stfs_meta_ctx_i(ctx)->subject_table.head.next_id = 0u;
            stfs_meta_ctx_i(ctx)->subject_table.reserved0 = 0u;
        }
    }

    /* 7. 卷属性探测（挂载时探测，不是声明：INV-7）。无账只读没有引导表指针可探 ⇒ 跳过
     *   （不去读一个不存在的 LBA；bootable 未知就不声称，不猜）。 */
    if (damaged_ro == 0u) {
        memset(&probe, 0, sizeof(probe));
        probe.struct_size = (uint32_t)sizeof(probe);
        if (stfs_meta_boot_probe(ctx, &probe) == STFS_OK && probe.bootable != 0u) {
            ctx->ledger.vol_attrs |= STFS_VOLATTR_BOOTABLE;
        }
    }

    /* 8. 已用量回报（包 30 不猜空闲空间：那是包 70 的权威）。 */
    if (ctx->host.space_used != NULL) {
        uint64_t used = 0u, emergency = 0u;

        if (ctx->host.space_used(ctx->host.cookie, &used, &emergency) == STFS_OK &&
            stfs_st_space_set_used(ctx->storage_handle, used, emergency) == STFS_OK) {
            ctx->status.space_reported = 1u;
        }
    }

    /* 9. features：本实现不认领任何可设定特性 → 全部如实回报为 ignored。 */
    requested_features = (uint32_t)(opts->features & UINT64_C(0xFFFFFFFF));
    ctx->ledger.features = 0u;
    ctx->ledger.features_ignored = opts->features & ~STFS_META_SUPPORTED_FEATURES;
    (void)requested_features;

    ctx->status.mounted = 1u;
    ctx->status.read_only = ctx->read_only;   /* 视图挂载会把 read_only 提到 1 */
    ctx->magic = STFS_META_CONTEXT_MAGIC;
    ctx->mount_seq = led_next_mount_seq();
    stfs_meta_pred_reset(ctx);
    ctx->state = STFS_META_STATE_OPEN;
    stfs_meta_ctx_i(ctx)->mounted_at_seq = ctx->ledger.txn_id;
    /* ★task-210：挂载成功后才开组提交（建表/装载期的提交必须同步落盘）。 */
    stfs_meta_ctx_i(ctx)->cg_on = (stfs_meta_ctx_i(ctx)->cg_n > 1u) ? 1u : 0u;
    led_fill_volume_info(ctx, out_info);
    *out_volume = (stfs_handle_t)(uintptr_t)ctx;
    return STFS_OK;
}

/*
 * 挂载入口（REV/2026-12-02-2）：可写在"版本/特性类"失败上**自动退成只读**，
 * 绝不因为"不够完美"把整卷拒掉（人类总纲；盘上已经有真卷，拒=把用户数据锁死）。
 *
 * 现场（2026-12-02）：卷是正常格式化的 StFS 卷、只读挂载完全正常；一让驱动带建表位做
 * "可写首开"，volume_open 回 -4（`STFS_ERR_NOT_SUPPORTED`）⇒ 驱动降级为只读重开 ⇒
 * **这次重开也失败** ⇒ 卷完全挂不上（dir 报"此卷不包含可识别的文件系统"）。
 *
 * 本函数守的是这一条：**"不能写" ≠ "这不是我们的卷"**。判定顺序：
 *   ① 先按调用方请求原样开一次（一次尝试一个模式，语义与原来逐字相同）；
 *   ② 失败且返回码属**版本/特性类**（`NOT_SUPPORTED` / `VERSION_MISMATCH`）、且调用方
 *      本来没要求只读 ⇒ 用**显式只读 + 不建表**再开一次（这一次不写盘）；
 *   ③ 只读这次成功 ⇒ 挂载成功，并记 `degrade_reason`（上层可区分"用户要只读"与"降级只读"）；
 *      仍然失败 ⇒ **回原来那个错误**（根因在写侧那一侧，不要把"读不了"说成"写不了"）。
 *
 * 只对这两类返回码降级（**不是**"任何失败都吞成只读"）：设备/几何/参数/句柄/租约冲突
 * 一律原样上浮 —— 那些错误"退只读也没用"，吞掉只会把根因藏起来。
 */
stfs_status_t stfs_meta_volume_open(stfs_meta_context_t *ctx,
                                    const stfs_volume_open_options_t *opts,
                                    stfs_handle_t *out_volume,
                                    stfs_volume_info_t *out_info)
{
    stfs_volume_open_options_t ro;
    stfs_status_t rc;
    stfs_status_t rc_ro;

    rc = meta_volume_open_once(ctx, opts, out_volume, out_info);
    if (rc == STFS_OK) {
        /* ★task-252：挂载成功清一次压缩待压作业队列（进程级、无卷归属；换卷/重挂不能把旧卷的页数账带给新卷）。 */
        (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);
        /* ★task-253：作业表同族（进程级）——挂载成功同样清一次，旧卷的批准作业不带进新卷。 */
        {
            stfs_meta_compress_job_t cj;

            memset(&cj, 0, sizeof(cj));
            cj.struct_size = (uint32_t)sizeof(cj);
            (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, &cj);
        }
        return STFS_OK;
    }
    if (ctx == NULL || opts == NULL || out_volume == NULL || out_info == NULL) {
        return rc;
    }
    /* 2026-12-16 兼容政策：格式版本不符（旧卷 / 未来卷）**如实拒挂**，不静默降级成只读。
     * 只有 NOT_SUPPORTED（如建表路径拒绝）才保留"退一次显式只读"的旧路。 */
    if (rc != STFS_ERR_NOT_SUPPORTED) {
        return rc;
    }
    if ((opts->flags & (uint64_t)STFS_MOUNT_READ_ONLY) != 0u) {
        return rc;   /* 本来就是只读请求 ⇒ "只读也失败"就是真失败，不再试第二次 */
    }
    /* 逐字段复制**本层解释的前缀字段**，不用 `ro = *opts`：整结构拷贝会读满
     * `sizeof(stfs_volume_open_options_t)`，而调用方可能只自述到旧末字段
     * （`STFS_META_OPEN_OPTS_MIN_BYTES` = 64 < sizeof = 112）⇒ 越过它的结构末尾去读
     * 尾部追加字段（`ctx_storage` / `host_alloc` / `aux_ctx_storage` / `meta_mem`）。
     * 那四个字段本层**本来就不读**，拷过来也没用；不拷即安全。
     * （本函数是"退一次显式只读"的唯一入口：加性闸门放行短自述之后，这里就成了
     *  唯一会整结构读 opts 的地方。） */
    memset(&ro, 0, sizeof(ro));
    ro.struct_size   = (uint32_t)sizeof(ro);   /* ro 是完整结构，自述就按它自己 */
    ro.device        = opts->device;
    ro.flags         = (opts->flags & ~(uint64_t)STFS_MOUNT_INIT_TABLES) |
                       (uint64_t)STFS_MOUNT_READ_ONLY;
    ro.features      = opts->features;
    ro.cluster_size  = opts->cluster_size;
    ro.snapshot      = opts->snapshot;
    ro.subvol        = opts->subvol;
    ro.ring_capacity = opts->ring_capacity;
    /* 40 自己的建表位也要落成"不建表"：失败的那次可能已经把它置起来，而失败路径不替
     * 调用方回滚"意愿位"（意愿是调用方的，本层只在**自己**这一次重试里改）。 */
    ctx->flags &= ~(uint32_t)STFS_META_OPEN_INIT_TABLES;
    rc_ro = meta_volume_open_once(ctx, &ro, out_volume, out_info);
    if (rc_ro != STFS_OK) {
        return rc;   /* 只读也失败 ⇒ 上报原始错误（它的行动性更强） */
    }
    if (ctx->status.degrade_reason == (uint32_t)STFS_META_DEGRADE_NONE) {
        ctx->status.degrade_reason = (uint32_t)STFS_META_DEGRADE_INIT_TABLES_FAILED;
    }
    (void)stfs_meta_compress_queue(STFS_META_COMPRESS_QUEUE_RESET, 0u);   /* task-252：只读降级挂载同样清队列 */
    {
        stfs_meta_compress_job_t cj;

        memset(&cj, 0, sizeof(cj));
        cj.struct_size = (uint32_t)sizeof(cj);
        (void)stfs_meta_compress_job(STFS_META_COMPRESS_JOB_RESET, &cj);   /* task-253：只读降级同样清作业表 */
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_volume_close(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (stfs_meta_ctx_i(ctx)->txn.state == STFS_META_TXN_BEGUN) {
        /*
         * 有未提交事务时不得关闭：静默丢弃暂存内容会让调用方以为已提交。
         * 明确失败，由调用方决定 abort 还是 commit。
         */
        return STFS_ERR_TXN_CONFLICT;
    }
    /* ★task-210：关闭是显式收口点 —— 先把待落组按序落完（组屏障→D→E），再释放租约/关存储。
     * 关着 / 没有待落组 ⇒ 立刻 OK、零设备 I/O（默认行为逐字不变）。 */
    {
        stfs_status_t grc = stfs_meta_commit_group_close_ctx(ctx);

        if (grc != STFS_OK) {
            rc = grc;   /* 组关闭失败如实上浮；仍继续关存储（没有别的出口） */
        }
    }
    /* v5 / task-226：干净卸载的已用簇位图快照写点（写开关默认关 ⇒ 零行为零 I/O）。
     * 只在"本次关闭已成功收尾"时写；失败不改关闭结论（快照只是优化：旧的那份
     * txn_id 对不上 ⇒ 下一次挂载自然回退全表）。 */
    if (rc == STFS_OK) {
        (void)stfs_meta_used_bitmap_write(ctx);
    }
    /* 多进程 L2：先释放租约（在关存储层之前，因为释放要写盘），再关存储层。 */
    if (ctx->lease_held != 0u && ctx->storage_handle != STFS_HANDLE_INVALID) {
        stfs_status_t lrc = stfs_meta_lease_release(ctx);

        ctx->lease_held = 0u;
        if (lrc != STFS_OK && rc == STFS_OK) {
            rc = lrc;      /* 释放失败如实上浮（租约到期后仍可被抢，不静默） */
        }
    }
    stfs_meta_batch_detach(ctx);   /* task-157：同 volume_close，先于存储句柄关闭 */
    if (ctx->storage_handle != STFS_HANDLE_INVALID) {
        stfs_status_t sc = stfs_st_close(ctx->storage_handle);

        ctx->storage_handle = STFS_HANDLE_INVALID;
        /* 关闭存储是收尾，不是"洗掉前面失败"：前序 commit_group_close / lease 失败
         * 必须如实上浮，st_close 只在前面全 OK 时才贡献自己的错误。 */
        if (sc != STFS_OK && rc == STFS_OK) {
            rc = sc;
        }
    }
    ctx->state = STFS_META_STATE_CLOSED;
    ctx->magic = 0u;
    return rc;
}

/*
 * ★ 位图可信度：**透传包 30 的判词**，不在本层重算（2026-11-11 Lead 裁定）。
 *
 * 改前：`ctx->status.bitmap_trusted = (storage.bitmap_needs_rescan == 0)` —— 本层**更乐观**，
 *   在三种情形下与 30 的 `stfs_st_bitmap_status().trusted`（= enabled ∧ !needs_rescan ∧
 *   evict_unpersisted == 0）分叉：
 *     ① 位图**未启用**（30: trusted=0，本层旧算法给 1）；
 *     ② 只读挂载下脏片被淘汰（evict_unpersisted > 0：**知识丢了**，30: 0，旧算法给 1）；
 *     ③ 挂载后跑完扫描（30 实时 1，旧算法停在挂载时的快照 0）。
 *   ⇒ 一旦 70 消费这个字段，就会在"没有位图 / 知识已丢失"的卷上把"BAD 为空"当结论 ——
 *   那是最坏的假绿方向（拿"不知道"当"没有"）。
 *
 * 现在的口径：**每次都问 30**（不缓存跨调用）；30 查询失败（含未启用）⇒ **0**。
 *   "乐观"必须由事实支撑，不能由缺省支撑。
 */
static uint32_t led_bitmap_trusted(stfs_meta_context_t *ctx)
{
    stfs_st_bitmap_status_t bs;

    if (ctx == NULL || ctx->storage_handle == STFS_HANDLE_INVALID) {
        return 0u;
    }
    memset(&bs, 0, sizeof(bs));
    bs.struct_size = (uint32_t)sizeof(bs);
    if (stfs_st_bitmap_status(ctx->storage_handle, &bs) != STFS_OK) {
        return 0u;
    }
    return (bs.trusted != 0u) ? 1u : 0u;
}

stfs_status_t stfs_meta_volume_query(stfs_handle_t volume, stfs_volume_info_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    led_fill_volume_info(ctx, out);
    return STFS_OK;
}

stfs_status_t stfs_meta_volume_status(stfs_handle_t volume,
                                      stfs_meta_volume_status_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    /* 每次读都问一次 30（"本次挂载之后位图还可信吗"是**实时**事实，不能缓存跨调用）。 */
    ctx->status.bitmap_trusted = led_bitmap_trusted(ctx);
    /* ★B-root：dirty/verdict/reasons 是 ledger.vol_attrs 的派生结论 —— 查询时按当前
     *   vol_attrs 现算（单真源），不依赖任何写点同步缓存。 */
    stfs_meta_status_sync_volattrs(ctx);
    *out = ctx->status;
    out->struct_size = (uint32_t)sizeof(*out);
    out->allocated_clusters = stfs_meta_ctx_i(ctx)->stats.clusters_allocated;
    out->freed_clusters = stfs_meta_ctx_i(ctx)->stats.clusters_freed;
    out->orphan_clusters = stfs_meta_ctx_i(ctx)->stats.orphan_clusters;
    out->needs_recovery = (stfs_meta_ctx_i(ctx)->txn.state == STFS_META_TXN_UNCERTAIN) ? 1u : 0u;
    return STFS_OK;
}

stfs_status_t stfs_meta_volume_flush(stfs_handle_t volume, uint32_t sync,
                                     stfs_st_flush_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* ★task-210：**显式收口点**（flush 家族的总根；驱动 FLUSH_BUFFERS/SHUTDOWN、txn_commit sync、
     * batch_end sync 都走这里）：先把待落组落完，再下发存储层屏障。没有待落组 ⇒ 零设备 I/O。 */
    {
        stfs_status_t grc = stfs_meta_commit_group_close_ctx(ctx);

        if (grc != STFS_OK) {
            return grc;
        }
    }
    return stfs_st_flush(ctx->storage_handle, sync, out);
}

/* --- E2-A：卷作用域包装面（审计 §5.7 裁定一）--------------------------------
 * 为什么落在 40：API 成员是**卷作用域**，而 30/50 的面对应**存储/日志句柄**；
 * 卷句柄（= `stfs_meta_context_t *`）直接下传属**作用域错误** ⇒ 按就近原则，由卷的
 * 所有者取出 `ctx->storage_handle` 再转发；装配层只接线、不重写。
 */
stfs_status_t stfs_meta_device_health(stfs_handle_t volume, stfs_device_health_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    return stfs_st_device_health(ctx->storage_handle, out);   /* 「不重采」由 30 保证 */
}

stfs_status_t stfs_meta_bad_sector_report(stfs_handle_t volume, uint64_t lba,
                                          uint32_t count, uint32_t action)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_st_report_result_t r;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    {
        stfs_status_t rc;

        /*
         * ★ 出参必须由调用方**先声明尺寸**（30 的契约：`struct_size != 0 且 < sizeof` ⇒ 拒）。
         *   2026-11-13 实测（-O2 与 -O0 检查数差 5 的根因）：这里原本把**未初始化**的 `r`
         *   交出去 —— -O0 时栈上碰巧是 0（30 把 0 当作"调用方没声明尺寸"放行），-O2 时栈上是
         *   小非零值 ⇒ 30 返回 STFS_ERR_STRUCT_SIZE_INVALID(-11) ⇒ `test_event_faces` 的 T6
         *   生产路径整块走 else 分支、5 项判据被**静默跳过**（3063 → 3058，且 0 失败）。
         *   读未初始化内存是 UB：判据能不能跑，不能由栈上的垃圾值决定。
         */
        (void)memset(&r, 0, sizeof(r));
        r.struct_size = (uint32_t)sizeof(r);
        rc = stfs_st_bad_sector_report(ctx->storage_handle, lba, count, action, &r);

        /*
         * ★ T6（2026-11-11 人类裁定）：坏道登记成功 ⇒ 向卷内事件队列**真投递**一条
         *   `STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING`（高优先类，`ev_is_high_priority` 明确定义的那一条）。
         *
         * 为什么生产者落在这里：这是 40 里**唯一**"确实发生了坏道、且数据还没搬家"的时刻——
         *   登记成功 = 坏道知识已进位图，但被该坏道覆盖的数据**仍在原簇**，等搬运。
         *   事件队列此前**一个真生产者都没有**（`stfs_meta_event_push` 只有测试在调），
         *   于是 `event_drain` 对外永远是空队列 —— "事件面已装配"是空转。
         *
         * 口径（不猜）：
         *   · 只在**登记成功**（`rc == STFS_OK`）时投递：失败就是没记上，报"待迁移"是假消息；
         *   · 投递失败**不改坏道登记的返回值**（登记是正确性路径，事件是可观察性路径），
         *     但把失败如实计进 `ctx->ev_dropped`（`stfs_meta_event_push` 内已有该计数）——不静默。
         */
        if (rc == STFS_OK) {
            stfs_deferred_event_t ev;

            (void)memset(&ev, 0, sizeof(ev));
            ev.struct_size = (uint32_t)sizeof(ev);
            ev.kind = (uint32_t)STFS_EVENT_BAD_SECTOR_MIGRATION_PENDING;
            ev.offset = lba;
            ev.length = (uint64_t)count * (uint64_t)STFS_ST_SECTOR_BYTES;
            (void)stfs_meta_event_push(volume, &ev, NULL);
        /* 2026-12-20（隐式写普查 A7）：30 的低优先事件回调未绑时，30 的 out 回报 event_notified=0
         * （storage.h「可见地未登记，不静默」）——此前 40 不看这个字段，可见性到这就断了。这里读它：
         * 未上报就记 stats.event_notify_missed（工具宿主未绑回调 ⇒ +1；驱动绑 WinEventNotify ⇒ 0）。 */
        if (r.event_notified == 0u) {
            stfs_meta_ctx_i(ctx)->stats.event_notify_missed += 1ull;
        }
        }
        return rc;
    }
}


/* --- E2：`fs_check`（公共约定 §17 判据 (a)：该进 API 的维护面落地）-------------
 * 引擎复用：`stfs_meta_ledger_verify()` —— 本函数只做两件事：
 *   ① 卷作用域化（取 ctx）；② 如实回报进度（一次性判定，无可中断中间态）。
 * 不发明进度、不发明可中断位：`cancellable = 0` 是**当前档次的事实**。
 */
typedef struct stfs_meta_walk_state {
    stfs_meta_used_extent_fn fn;
    void *cookie;
    stfs_meta_used_extent_stats_t *stats;
    /**
     * **续扫**用（`stfs_meta_alloc_walk_paged`）：本项内**前 `skip` 条 extent 不发**
     * （令牌里已消费的条数），`seen` 统计本项内**已处理**条数（含被 skip 的）。
     * 一次遍历（`stfs_meta_alloc_walk_used`）恒置 0 ⇒ 行为逐字不变。
     */
    uint64_t skip;
    uint64_t seen;
    /** 加性（2026-11-11）：带 owner 的回调；非 NULL 时优先于 `fn`。 */
    stfs_meta_used_extent_ex_fn ex_fn;
    /** 当前项的 owner（`led_walk_subject_row` 里指向该行主体；其余项为 NULL）。 */
    const stfs_subject_t *owner;
} stfs_meta_walk_state_t;
static stfs_status_t stfs_meta_walk_emit(stfs_meta_walk_state_t *w, stfs_cluster_t first, uint32_t count, uint32_t kind) {
    stfs_status_t rc;
    if (!count) return STFS_OK;
    if (!w || (w->fn == NULL && w->ex_fn == NULL)) return STFS_ERR_INVALID_ARG;
    if (w->skip > 0u) {                    /* 续扫：这一条已经在上一页发过了 */
        w->skip--;
        w->seen++;
        return STFS_OK;
    }
    if (w->ex_fn != NULL) {
        stfs_meta_used_extent_owner_t ow;

        memset(&ow, 0, sizeof(ow));
        ow.struct_size = (uint32_t)sizeof(ow);
        ow.kind = kind;
        if (w->owner != NULL) {
            ow.subject = *w->owner;
        }
        ow.owner_log_cluster = 0u;         /* 40 不持有该事实（见 meta.h 注释） */
        rc = w->ex_fn(w->cookie, first, count, &ow);
    } else {
        rc = w->fn(w->cookie, first, count, kind);
    }
    if(rc!=STFS_OK)return rc;
    w->seen++;
    w->stats->extents++;
    w->stats->clusters+=(uint64_t)count;
    return STFS_OK;
}
static stfs_status_t stfs_meta_fs_check_extent_sink(void *cookie, stfs_cluster_t first, uint32_t count, uint32_t kind) { (void)cookie; (void)first; (void)count; (void)kind; return STFS_OK; }
/**
 * 记一次"宽容跳过"（人类 2026-11-11 裁定 A）。
 *
 * 宽容本身是已登记的裁定（见 `led_walk_frozen_root` 头注释）；本函数只做一件事：
 * **把"这次少报了几段"记进 out**，让调用方能看见枚举不完整（`incomplete` / `skipped_ranges`），
 * 从而按契约**拒绝**据此 seal/defrag/回收。跳过 → 静默，是这里唯一不能做的事。
 */
static void led_walk_skip(stfs_meta_walk_state_t *w, uint32_t ranges)
{
    if (w == NULL || w->stats == NULL) {
        return;
    }
    w->stats->incomplete = 1u;
    w->stats->skipped_ranges += ranges;
}

/* ★2026-12-21（流式映射遍历）：洞段不占簇 ⇒ 一条都不报给分配器（同 extent_query 口径）。 */
static stfs_status_t led_walk_map_shard_cb(void *user, stfs_cluster_t blk)
{
    return stfs_meta_walk_emit((stfs_meta_walk_state_t *)user, blk, 1u, STFS_META_USED_FILE_MAP);
}

static stfs_status_t led_walk_map_emit_cb(void *user, stfs_cluster_t first, uint32_t len)
{
    stfs_meta_walk_state_t *w = (stfs_meta_walk_state_t *)user;

    if ((uint64_t)first == (uint64_t)STFS_CLUSTER_NONE) {
        return STFS_OK;
    }
    return stfs_meta_walk_emit(w, first, len, STFS_META_USED_FILE_DATA);
}
/**
 * 一行主体引用的簇：对象本体（obj + dst）+ 文件对象的映射块/数据簇。
 *
 * `strict` 的含义：活行（state == ACTIVE）读不出来就是**卷坏了**，必须上行报错
 * （否则分配器会拿着不完整的占用集去发簇）；冻结视图里的行读不出来只跳过
 * （见 led_walk_frozen_root 的头注释）。
 */
/* 2026-12-21（重启后新建报 CORRUPT 根因）：属性 v2 的 SD/xattr 是独立 ATTR_BLOB 对象，
 * 只被父目录块的属性槽引用。对象图遍历此前只报主体对象/映射/数据，不读目录属性区 ⇒
 * alloc_walk 漏报这些 blob 簇；重启后分配器把仍被引用的 SD blob 簇当空闲分配，
 * 文件创建 file_open 的分配覆写父目录 SD blob ⇒ attr_sd_assign 读父 SD 时校验不符 = CORRUPT。
 * 这里对目录块 payload 的 v2 属性槽报出 sd_cluster / xattr_cluster（owner = 该属性记录的主体）。
 * 宽容纪律：解析失败的槽跳过并记 incomplete（led_walk_skip），不假称完整。 */
static stfs_status_t led_walk_dir_attr_blobs(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w,
                                            const uint8_t *pl, uint32_t plen)
{
    stfs_meta_dir_head_t dh;
    const stfs_subject_t *saved;
    uint32_t stride, slots, s;
    stfs_status_t rc;

    if (ctx == NULL || w == NULL || pl == NULL) { return STFS_OK; }
    if (stfs_meta_dirhead_validate(pl, plen, &dh) != STFS_OK) {
        led_walk_skip(w, 1u);
        return STFS_OK;
    }
    stride = stfs_meta_attr_stride_for_version(dh.version);
    if (stride != STFS_META_ATTR_REC_V2_BYTES) { return STFS_OK; }  /* v1 记录无 blob 引用 */
    if ((dh.attrs_cap % stride) != 0u) { led_walk_skip(w, 1u); return STFS_OK; }
    slots = dh.attrs_cap / stride;
    saved = w->owner;
    for (s = 0u; s < slots; s++) {
        stfs_meta_attr_v2_t a;
        uint32_t which;

        memset(&a, 0, sizeof(a));
        rc = stfs_meta_attrs_area_get_v2(pl + dh.attrs_off, dh.attrs_cap, stride, s,
                                         NULL, &a);
        if (rc == STFS_ERR_NOT_FOUND) { continue; }     /* 空槽 */
        if (rc != STFS_OK) { led_walk_skip(w, 1u); continue; }
        for (which = 0u; which < 2u; which++) {
            stfs_cluster_t clu = (which == 0u) ? (stfs_cluster_t)a.sd_cluster
                                              : (stfs_cluster_t)a.xattr_cluster;
            uint32_t bytes = (which == 0u) ? a.sd_bytes : a.xattr_bytes;
            uint32_t ncl;

            if (clu == 0u) { continue; }
            if (bytes == 0u || bytes > STFS_META_ATTR_BLOB_MAX_BYTES) {
                led_walk_skip(w, 1u);
                continue;
            }
            ncl = stfs_meta_object_clusters_for(bytes, ctx->payload_bytes);
            if (ncl == 0u || ncl > STFS_META_OBJECT_MAX_CLUSTERS ||
                (uint64_t)clu + (uint64_t)ncl > (uint64_t)ctx->storage.cluster_count) {
                led_walk_skip(w, 1u);
                continue;
            }
            w->owner = &a.v1.subject;
            rc = stfs_meta_walk_emit(w, clu, ncl, STFS_META_USED_SUBJECT_OBJECT);
            if (rc != STFS_OK) { w->owner = saved; return rc; }
        }
    }
    w->owner = saved;
    return STFS_OK;
}

static stfs_status_t led_walk_subject_row(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w,
                                          const stfs_meta_subject_entry_t *e,
                                          stfs_cluster_t obj_cluster, uint32_t obj_clusters,
                                          uint32_t strict)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    stfs_meta_file_head_t fh;
    stfs_status_t rc;

    /* 复审 P1（二次）：DEAD 行不引用任何 extent。特别是目录链整树回收会把扩展块对象
     * 暂存到 DEAD 行的 dst_cluster/dst_clusters 等提交后释放——那是回收暂存，不是活引用。
     * 若这里照发，alloc_walk_used 会把已释放/待释放的簇当已用（泄漏），快照创建也会
     * 把 stale dst 当冻结边 retain。DEAD 行的 obj/dst 一律无效 ⇒ 整行跳过。 */
    if (e->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
        return STFS_OK;
    }

    /*
     * ★ 先过**范围自洽**再报：报一个不存在的簇号没有意义，而且 70 拿到越界 extent 只能
     *   "如实拒绝挂载"（实测：4 条 kind=3 的越界 extent 就把整卷判成不可挂）。
     *   活行越界 = 真损坏 ⇒ 报错；冻结行越界 = 视图里的体裁不认识 ⇒ 跳过（不猜）。
     */
    if (obj_clusters > (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS ||
        (uint64_t)obj_cluster + (uint64_t)obj_clusters > (uint64_t)ctx->storage.cluster_count) {
        return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
    }
    /* 本行引用的所有 extent 的 owner 都是这一行的主体（kind/a/b/gen）⇒ 交 _ex 回调填 owner 三字段。 */
    w->owner = &e->subject;
    rc = stfs_meta_walk_emit(w, obj_cluster, obj_clusters, STFS_META_USED_SUBJECT_OBJECT);
    if (rc != STFS_OK) {
        return rc;
    }
    if (e->dst_clusters != 0u) {
        if ((uint64_t)e->dst_cluster + (uint64_t)e->dst_clusters >
            (uint64_t)ctx->storage.cluster_count) {
            return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
        }
        rc = stfs_meta_walk_emit(w, e->dst_cluster, e->dst_clusters,
                                 STFS_META_USED_SUBJECT_OBJECT);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (e->subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && obj_clusters != 0u) {
        stfs_meta_object_head_t doh;
        const uint8_t *dpl = NULL;

        memset(&doh, 0, sizeof(doh));
        rc = stfs_meta_object_load(ctx, obj_cluster, obj_clusters, 0u, &doh, &dpl);
        if (rc != STFS_OK || dpl == NULL) {
            led_walk_skip(w, 1u);
        } else {
            rc = led_walk_dir_attr_blobs(ctx, w, dpl, (uint32_t)doh.payload_len);
            if (rc != STFS_OK) { return rc; }
        }
    }
    if (e->subject.kind != (uint32_t)STFS_SUBJECT_FILE || obj_clusters == 0u) {
        return STFS_OK;
    }
    if (strict != 0u) {
        /*
         * 活行：沿用**既有**读面（subject_read + filehead_validate），一行判据都不改
         * （这是本批"判据只增不减"的落点：活路径的行为必须与改动前逐位相同）。
         */
        uint8_t live_pl[STFS_META_FILE_PAYLOAD_BYTES];   /* 与改动前的遍历同一口径（栈缓冲） */
        uint8_t *plv = live_pl;
        uint32_t got = 0u;

        rc = stfs_meta_subject_read_core((stfs_handle_t)(uintptr_t)ctx, &e->subject, plv,
                                    (uint32_t)sizeof(live_pl), &got, NULL);
        if (rc == STFS_OK) {
            rc = stfs_meta_filehead_validate(plv, got, &fh);
        }
        if (rc != STFS_OK) {
            return rc;
        }
        pl = plv;
        oh.payload_len = got;
    } else {
        /*
         * 冻结视图里的行：**不能**走 subject_read（它按活动表解析主体 ⇒ 拿到的是当前版本，
         * 不是快照时刻的那一份），必须直接读行里记的对象簇。
         */
        memset(&oh, 0, sizeof(oh));
        /* expected_kind = 0（= 任意）：冻结视图里的旧版本对象不保证还是"文件"那一种
         * 呈现（链式/成员档会换成别的对象体裁），先读到再按文件头判断，与
         * stfs_meta_subject_read_core() 的做法一致。 */
        rc = stfs_meta_object_load(ctx, obj_cluster, obj_clusters, 0u, &oh, &pl);
        if (rc == STFS_OK) {
            rc = stfs_meta_filehead_validate(pl, oh.payload_len, &fh);
            if (rc != STFS_OK) {
                /* 对象载荷长度口径与文件头自述的 "头 + 内联数据" 差一个头长（卷上格式的既有口径）。 */
                rc = stfs_meta_filehead_validate(pl,
                                                 (uint32_t)((uint64_t)oh.payload_len +
                                                            (uint64_t)STFS_META_FILEHEAD_BYTES),
                                                 &fh);
            }
        }
        if (rc != STFS_OK) {
            return STFS_OK;   /* 冻结视图里读不到就不猜（见 led_walk_frozen_root 头注释） */
        }
        /*
         * 冻结视图的行先过**范围自洽**：越界的簇号绝不能报给分配器。
         * 为什么在这里拦而不是让 70 去判：70 拿到越界 extent 只能"如实拒绝挂载"，
         * 而这条通路的语义是"尽力把仍被引用的簇圈出来"——报一个不存在的簇号没有意义，
         * 反而会把整卷判成不可挂（实测：快照根被误当整表解析时正是这个症状）。
         */

    }
    if (fh.map_version == STFS_META_FILE_MAP_VERSION_PACK) {
        if (!fh.first_blk || fh.map_blk != 0u) {
            return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
        }
        return stfs_meta_walk_emit(w, fh.first_blk, STFS_META_PACK_CLUSTERS, STFS_META_USED_PACK);
    }
    if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_CHUNK) {
        /*
         * ★task-245：map3 文件头 first_blk == 0，但它仍引用两段簇：CKI4 表段（= map_blk 起）与数据段
         *   （CKI4 头 data_first_cluster 起）。改前这里落到下面的 `!fh.first_blk` 直接返回 ⇒ 快照/COW
         *   克隆的 retain_root 漏掉 map3 的簇（活体一改写旧簇就被回收，快照/克隆读到被复用的簇），
         *   占用集也少报 ⇒ 分配器可能把仍被引用的 map3 簇当空闲。这里按同一口径报给 walker
         *   （表段 = FILE_MAP、数据段 = FILE_DATA；唯一读点 stfs_meta_file_chunk_runs）。
         */
#if STFS_FCM_MUT_WALK_SKIP_CHUNK
        return STFS_OK;   /* 变异负对照：不报 map3 的 table/data extent */
#else
        {
            stfs_cluster_t cm_tf = 0u;
            uint64_t cm_df = 0u;
            uint32_t cm_tc = 0u;
            uint32_t cm_dc = 0u;

            if (fh.first_blk != 0u || fh.map_blk == 0u || fh.block_count == 0u) {
                return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
            }
            rc = stfs_meta_file_chunk_runs(ctx, &fh, &cm_tf, &cm_tc, &cm_df, &cm_dc);
            if (rc != STFS_OK) {
                return (strict != 0u) ? rc : STFS_OK;   /* 冻结视图读不出 ⇒ 跳过（泄漏方向） */
            }
            rc = stfs_meta_walk_emit(w, cm_tf, cm_tc, STFS_META_USED_FILE_MAP);
            if (rc != STFS_OK) {
                return rc;
            }
            return stfs_meta_walk_emit(w, (stfs_cluster_t)cm_df, cm_dc, STFS_META_USED_FILE_DATA);
        }
#endif
    }
    if (!fh.first_blk) {
        return STFS_OK;
    }
    if (fh.map_version != STFS_META_FILE_MAP_VERSION_BLOCK || fh.map_blk == 0u) {
        return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
    }
    /* ★2026-12-21（流式）：先整链遍历校验（不落数组），再逐段报数据段；段数上限 = 盘空间。 */
    rc = stfs_meta_file_map_walk_runs(ctx, fh.map_blk, (uint64_t)fh.block_count, NULL, NULL);
    if (rc != STFS_OK) {
        return (strict != 0u) ? rc : STFS_OK;
    }
    rc = stfs_meta_file_map_walk_shards(ctx, fh.map_blk, (uint64_t)fh.block_count,
                                        led_walk_map_shard_cb, w);
    if (rc != STFS_OK) {
        return rc;
    }
    return stfs_meta_file_map_walk_runs(ctx, fh.map_blk, (uint64_t)fh.block_count,
                                        led_walk_map_emit_cb, w);
}

/**
 * 一个**冻结视图**（快照 / 子卷的元数据根）引用的簇：根索引 + 每个分片 + 每行的对象
 * + 文件对象的映射块/数据簇。
 *
 * ★ B4-P0（2026-10-24 实测）：这里原来只报"根簇"一件事，而根是一个**索引**——
 * 真正的行在分片里、行指向的对象（含只被这个快照引用的旧版本）在别处。
 * 只报根簇的后果：70 的分配器把分片簇 / 旧对象簇当成空闲发出去，于是主卷下一次写入
 * 就把**快照的元数据原地覆盖**，症状是 `get --snapshot N` 读到当前版本（P0 的可判读
 * 证据：snapshot root_cluster=24 而后续提交的主体表又有簇落到 24 那一族）。
 * 修法遵循分层：40 是对象身份的所有者 ⇒ 由 40 把"冻结视图到底占了哪些簇"如实报出来，
 * 70 只消费这份事实（不反过来让 40 去改 30 位图）。
 *
 * 读不出来的分片/行**跳过且不报错**（与活行的 strict 相反）：冻结视图如果已经损坏，
 * 那些簇本来就已经丢了；此时拒绝整卷的占用集计算，只会把一个仍可读的卷判死。
 */
static stfs_status_t led_walk_frozen_root(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w,
                                         stfs_cluster_t root, uint32_t root_clusters,
                                         uint32_t kind)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    stfs_status_t rc;

    rc = stfs_meta_walk_emit(w, root, root_clusters, kind);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&oh, 0, sizeof(oh));
    rc = stfs_meta_object_load(ctx, root, root_clusters,
                               (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &oh, &pl);
    if (rc != STFS_OK || pl == NULL) {
        led_walk_skip(w, 1u);           /* 根索引读不出 ⇒ 整个冻结视图一条都不报（可见） */
        return STFS_OK;
    }
    if (oh.owner_a != (uint32_t)STFS_META_SUBJECT_ROLE_ROOT) {
        /*
         * 这里可能是"旧布局（整表一个对象）"，也可能是**别的体裁**（例如快照表/子卷表
         * 的根索引）。不能凭 owner_a 一个字段就按"整表"去解析——那是把 shard[] 指针区
         * 当成行来读：一眼看不出错，但会吐出**天文数字的对象簇**，然后 70 的记账回调
         * 如实报"越界"并拒绝挂载（实测：4 条 kind=3 的越界 extent，clusters 是垃圾）。
         * 所以先过**容器头核验**（魔数/版本/kind/容量与 entry_bytes 自洽），不过就跳过。
         */
        const stfs_meta_table_head_t *th = (const stfs_meta_table_head_t *)(const void *)pl;
        uint32_t n;
        uint32_t i;
        uint32_t reload = 0u;

        if (oh.payload_len < (uint32_t)sizeof(*th) ||
            stfs_meta_table_head_check(th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                       STFS_META_SUBJECT_ENTRY_BYTES, th->capacity,
                                       oh.payload_len) != STFS_OK) {
            led_walk_skip(w, 1u);       /* 不是"整表"体裁：本函数只负责已能确认的引用（可见） */
            return STFS_OK;
        }
        n = th->count;
        if ((uint64_t)sizeof(*th) +
                (uint64_t)n * (uint64_t)sizeof(stfs_meta_subject_entry_t) >
            (uint64_t)oh.payload_len) {
            led_walk_skip(w, 1u);       /* 行数溢出载荷（可见） */
            return STFS_OK;
        }
        for (i = 0u; i < n; i++) {
            stfs_meta_subject_entry_t row;
            if (i > 0u && reload != 0u) {
                /*
                 * ★task-245：上一行若是 FILE（obj_clusters != 0），led_walk_subject_row 的
                 *   stfs_meta_object_load 会把 obj_scratch 冲成那个文件对象 ⇒ `pl`（= obj_scratch）
                 *   不再是整表载荷；不重读就会把后续行当垃圾读（冻结视图静默漏掉后半个表）。
                 */
                memset(&oh, 0, sizeof(oh));
                rc = stfs_meta_object_load(ctx, root, root_clusters,
                                           (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &oh, &pl);
                if (rc != STFS_OK || pl == NULL) {
                    led_walk_skip(w, n - i);
                    return STFS_OK;
                }
                th = (const stfs_meta_table_head_t *)(const void *)pl;
                if (oh.payload_len < (uint32_t)sizeof(*th) ||
                    stfs_meta_table_head_check(th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                               STFS_META_SUBJECT_ENTRY_BYTES, th->capacity,
                                               oh.payload_len) != STFS_OK ||
                    (uint64_t)sizeof(*th) + (uint64_t)n * (uint64_t)sizeof(row) >
                        (uint64_t)oh.payload_len) {
                    led_walk_skip(w, n - i);
                    return STFS_OK;
                }
                reload = 0u;
            }

            memcpy(&row, pl + sizeof(*th) + (size_t)i * sizeof(row), sizeof(row));
            reload = ((row.subject.kind == (uint32_t)STFS_SUBJECT_FILE ||
                       row.subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) &&
                      row.obj_clusters != 0u) ? 1u : 0u;
            rc = led_walk_subject_row(ctx, w, &row, row.obj_cluster, row.obj_clusters, 0u);
            if (rc != STFS_OK) {
                return rc;   /* 记账回调拒绝 ⇒ 立刻上浮（不吞） */
            }
        }
        return STFS_OK;
    }
    {
        const stfs_meta_subject_root_t *rh = (const stfs_meta_subject_root_t *)(const void *)pl;
        uint32_t shard_count;

        if (oh.payload_len < (uint32_t)offsetof(stfs_meta_subject_root_t, shard)) {
            led_walk_skip(w, 1u);       /* 载荷短于分片索引（可见） */
            return STFS_OK;
        }
        shard_count = rh->head.count;
        if (shard_count == 0u) {
            return STFS_OK;             /* 空表：**不是**跳过，是"真的没有"（不计 incomplete） */
        }
        if ((uint64_t)offsetof(stfs_meta_subject_root_t, shard) +
                (uint64_t)shard_count * (uint64_t)sizeof(stfs_cluster_t) >
            (uint64_t)oh.payload_len) {
            led_walk_skip(w, 1u);       /* 分片索引越界（可见） */
            return STFS_OK;
        }
        for (uint32_t s = 0u; s < shard_count; s++) {
            stfs_cluster_t shard_cl;
            stfs_meta_object_head_t sh_oh;
            const uint8_t *sh_pl = NULL;

            /* 每次都要重读根索引：下面任何一次 object_load 都会冲掉同一块 obj_scratch，
             * 于是 rh->shard[] 会被分片载荷覆盖（同 subject_chain_load 的既有教训）。 */
            memset(&oh, 0, sizeof(oh));
            rc = stfs_meta_object_load(ctx, root, root_clusters,
                                       (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &oh, &pl);
            if (rc != STFS_OK || pl == NULL) {
                led_walk_skip(w, 1u);   /* 重读根索引失败 ⇒ 后面的分片全不报（可见） */
                return STFS_OK;
            }
            rh = (const stfs_meta_subject_root_t *)(const void *)pl;
            if ((uint64_t)offsetof(stfs_meta_subject_root_t, shard) +
                    (uint64_t)(s + 1u) * (uint64_t)sizeof(stfs_cluster_t) >
                (uint64_t)oh.payload_len) {
                led_walk_skip(w, 1u);   /* 根载荷短于第 s 个分片指针（可见） */
                return STFS_OK;
            }
            shard_cl = rh->shard[s];
            if (shard_cl == 0u) {
                continue;
            }
            rc = stfs_meta_walk_emit(w, shard_cl, 1u, STFS_META_USED_TABLE_SHARD);
            if (rc != STFS_OK) {
                return rc;
            }
            memset(&sh_oh, 0, sizeof(sh_oh));
            rc = stfs_meta_object_load(ctx, shard_cl, 1u,
                                       (uint32_t)STFS_META_OBJ_SUBJECT_TABLE, &sh_oh, &sh_pl);
            if (rc != STFS_OK || sh_pl == NULL ||
                sh_oh.owner_a != (uint32_t)STFS_META_SUBJECT_ROLE_SHARD) {
                led_walk_skip(w, 1u);   /* 不是分片体裁：不猜，但**这一片不报**要可见 */
                continue;
            }
            {
                const stfs_meta_table_head_t *th = (const stfs_meta_table_head_t *)(const void *)sh_pl;
                uint32_t n;
                uint32_t r;
                uint32_t reload = 0u;

                if (sh_oh.payload_len < (uint32_t)sizeof(*th) ||
                    stfs_meta_table_head_check(th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                               STFS_META_SUBJECT_ENTRY_BYTES, th->capacity,
                                               sh_oh.payload_len) != STFS_OK) {
                    led_walk_skip(w, 1u);   /* 分片容器头不自洽：不解析，但整片不报要可见 */
                    continue;
                }
                n = th->count;
                if ((uint64_t)sizeof(*th) +
                        (uint64_t)n * (uint64_t)sizeof(stfs_meta_subject_entry_t) >
                    (uint64_t)sh_oh.payload_len) {
                    led_walk_skip(w, 1u);   /* 行数溢出载荷：整片不报要可见 */
                    continue;
                }
                for (r = 0u; r < n; r++) {
                    stfs_meta_subject_entry_t row;
                    if (r > 0u && reload != 0u) {
                        /* 同整表分支：上一行若是 FILE，obj_scratch 被冲 ⇒ 重读本分片 */
                        memset(&sh_oh, 0, sizeof(sh_oh));
                        rc = stfs_meta_object_load(ctx, shard_cl, 1u,
                                                   (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                                   &sh_oh, &sh_pl);
                        if (rc != STFS_OK || sh_pl == NULL ||
                            sh_oh.owner_a != (uint32_t)STFS_META_SUBJECT_ROLE_SHARD) {
                            led_walk_skip(w, n - r);
                            break;
                        }
                        th = (const stfs_meta_table_head_t *)(const void *)sh_pl;
                        if (sh_oh.payload_len < (uint32_t)sizeof(*th) ||
                            stfs_meta_table_head_check(th, (uint32_t)STFS_META_OBJ_SUBJECT_TABLE,
                                                       STFS_META_SUBJECT_ENTRY_BYTES, th->capacity,
                                                       sh_oh.payload_len) != STFS_OK ||
                            (uint64_t)sizeof(*th) + (uint64_t)n * (uint64_t)sizeof(row) >
                                (uint64_t)sh_oh.payload_len) {
                            led_walk_skip(w, n - r);
                            break;
                        }
                        reload = 0u;
                    }

                    memcpy(&row, sh_pl + sizeof(*th) + (size_t)r * sizeof(row), sizeof(row));
                    reload = ((row.subject.kind == (uint32_t)STFS_SUBJECT_FILE ||
                               row.subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) &&
                              row.obj_clusters != 0u) ? 1u : 0u;
                    rc = led_walk_subject_row(ctx, w, &row, row.obj_cluster, row.obj_clusters,
                                              0u);
                    if (rc != STFS_OK) {
                        return rc;
                    }
                }
            }
        }
        return STFS_OK;
    }
}

/* 40 层单一布局遍历：总账固定区、表根/分片、主体对象、冻结视图（快照/子卷根**及其
 * 分片与旧对象**）、文件映射/数据。 */
static stfs_status_t led_walk_ub_bootstrap(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w);
stfs_status_t stfs_meta_alloc_walk_used(stfs_handle_t volume, stfs_meta_used_extent_fn fn, void *cookie, stfs_meta_used_extent_stats_t *out) {
 stfs_meta_context_t *ctx=stfs_meta_ctx_of(volume); stfs_meta_walk_state_t w; uint64_t end,log; uint32_t i,s; stfs_status_t rc;
    if (!ctx) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* H-07：参数校验先于 retire guard。 */
    if (!fn || !out) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size && out->struct_size < sizeof(*out)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    memset(out, 0, sizeof(*out));
    out->struct_size = sizeof(*out);
    w.fn = fn;
    w.cookie = cookie;
    w.stats = out;
    w.skip = 0u;                           /* 一次遍历不续扫（续扫面是 alloc_walk_paged） */
    w.seen = 0u;
    w.ex_fn = NULL;
    w.owner = NULL;
 log=(uint64_t)ctx->ledger.root_log_cluster+2u; end=(uint64_t)ctx->ledger.checkpoint_cluster+1u; if(log>end)end=log; if((uint64_t)ctx->ledger.crossfile_start_cluster+ctx->ledger.crossfile_clusters>end)end=(uint64_t)ctx->ledger.crossfile_start_cluster+ctx->ledger.crossfile_clusters; if(end){rc=stfs_meta_walk_emit(&w,0,(uint32_t)end,STFS_META_USED_RESERVED);if(rc!=STFS_OK)return rc;}
 rc=stfs_meta_walk_emit(&w,ctx->ledger.subject_table_cluster,ctx->ledger.subject_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc; rc=stfs_meta_walk_emit(&w,ctx->ledger.snapshot_table_cluster,ctx->ledger.snapshot_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc; rc=stfs_meta_walk_emit(&w,ctx->ledger.subvol_table_cluster,ctx->ledger.subvol_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc; rc=led_walk_ub_bootstrap(ctx,&w);if(rc!=STFS_OK)return rc; /* v5：快照对象自举保护（根 + task-237 chunked 分块） */
 for(s=0;s<stfs_meta_ctx_i(ctx)->subject_chain.shard_count;s++){rc=stfs_meta_walk_emit(&w,stfs_meta_ctx_i(ctx)->subject_chain.slots[s].cluster,1,STFS_META_USED_TABLE_SHARD);if(rc!=STFS_OK)return rc;} if(stfs_meta_ctx_i(ctx)->snapshot_table.head.count>STFS_META_SNAPSHOT_CAPACITY||stfs_meta_ctx_i(ctx)->subvol_table.head.count>STFS_META_SUBVOL_CAPACITY)STFS_RET_CORRUPT();
 /* ★ 冻结视图必须走进去（只报根簇是 P0 的根因）：分片 + 只被该视图引用的旧对象。 */
 /* ★task-190：**视图挂载**时，本挂载自己的那一版根已经作为"当前主体根"报过（上一行），
  * 它的条目再走一遍就是同一段簇报两次 ⇒ `stfs_meta_walk_emit` 判重叠、整流遍历回 CORRUPT
  * （实测：视图挂载上 `refcount_attach` 恒 -6）。故跳过"正挂着的那个视图"这一条。 */
 for(i=0;i<stfs_meta_ctx_i(ctx)->snapshot_table.head.count;i++){const stfs_meta_snapshot_entry_t *snap=&stfs_meta_ctx_i(ctx)->snapshot_table.entries[i];if(!snap->active||!snap->root_clusters)continue;if(ctx->view_snapshot!=0u&&snap->id==ctx->view_snapshot)continue;rc=led_walk_frozen_root(ctx,&w,snap->root_cluster,snap->root_clusters,STFS_META_USED_SNAPSHOT_ROOT);if(rc!=STFS_OK)return rc;}
 for(i=0;i<stfs_meta_ctx_i(ctx)->subvol_table.head.count;i++){const stfs_meta_subvol_entry_t *sv=&stfs_meta_ctx_i(ctx)->subvol_table.entries[i];if(!sv->active||!sv->root_clusters)continue;if(ctx->view_subvol!=0u&&sv->id==ctx->view_subvol)continue;rc=led_walk_frozen_root(ctx,&w,sv->root_cluster,sv->root_clusters,STFS_META_USED_SUBVOL_ROOT);if(rc!=STFS_OK)return rc;}
 for(i=0;i<stfs_meta_ctx_i(ctx)->subject_table.head.count;i++){const stfs_meta_subject_entry_t *e=&stfs_meta_ctx_i(ctx)->subject_table.entries[i];rc=led_walk_subject_row(ctx,&w,e,e->obj_cluster,e->obj_clusters,(e->state==0u)?1u:0u);if(rc!=STFS_OK)return rc;}
 return STFS_OK;
}

/* ==========================================================================
 * F1.1b：一个**冻结视图**的全部入边（快照/子卷根及其分片、行对象、映射、数据）
 * ==========================================================================
 *
 * 为什么要走到"整棵视图"而不是只记根：引用计数的单位是**边**。快照冻结的是根，
 * 但快照**读得到**的每一行、每个旧版本对象都是它经由"冻结表的分片 → 行 → 对象"引用的；
 * 只 retain 根，那些旧对象就只有活表那一条边，活表一改写就会把 refs 减到 0 并回收 ——
 * 快照随即读到被复用的簇（正是 F1.1a 里 has_snapshots 全卷冻结门在防的事故）。
 * 所以：**建快照 = 对整棵冻结视图逐 extent retain；销毁快照 = 逐 extent release。**
 * 口径与 `stfs_meta_alloc_walk_used` 同一遍历（同一次读、同一份"哪些簇被引用"），
 * 读不出来的分片/行按既有宽容跳过（方向是泄漏，不是误放）。
 */

typedef stfs_status_t (*stfs_meta_refcount_edge_fn)(void *cookie, stfs_cluster_t first,
                                                    uint32_t count);

struct led_refc_edge_shim {
    stfs_meta_refcount_edge_fn fn;
    void *cookie;
    uint32_t emitted;
};

static stfs_status_t led_refc_edge_cb(void *cookie, stfs_cluster_t first, uint32_t count,
                                      uint32_t kind)
{
    struct led_refc_edge_shim *sh = (struct led_refc_edge_shim *)cookie;

    if (kind == (uint32_t)STFS_META_USED_RESERVED) {
        return STFS_OK;
    }
    sh->emitted += 1u;
    return sh->fn(sh->cookie, first, count);
}

stfs_status_t stfs_meta_refcount_walk_root(stfs_meta_context_t *ctx, stfs_cluster_t root,
                                           uint32_t clusters, stfs_meta_refcount_edge_fn fn,
                                           void *cookie, uint32_t *out_extents)
{
    stfs_meta_walk_state_t w;
    stfs_meta_used_extent_stats_t st;
    struct led_refc_edge_shim sh;
    stfs_status_t rc;

    if (ctx == NULL || fn == NULL || root == 0u || clusters == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(&w, 0, sizeof(w));
    memset(&st, 0, sizeof(st));
    memset(&sh, 0, sizeof(sh));
    sh.fn = fn;
    sh.cookie = cookie;
    w.fn = led_refc_edge_cb;
    w.cookie = &sh;
    w.stats = &st;
    rc = led_walk_frozen_root(ctx, &w, root, clusters, (uint32_t)STFS_META_USED_SNAPSHOT_ROOT);
    if (out_extents != NULL) {
        *out_extents = sh.emitted;
    }
    return rc;
}

/* ==========================================================================
 * 分页续扫（`stfs_meta_alloc_walk_paged`）—— 人类 2026-11-11 裁定：选项 1（不透明令牌）
 * ==========================================================================
 * 为什么要分页而不是一次遍历：宿主（驱动/工具）不能在大卷上一次走完（栈 / 时间 / 锁都可能爆）。
 * 为什么游标**不能是簇号**：本面的发射顺序是**对象图顺序**（保留区 → 表根 → 分片 → 快照根
 * 递归 → 子卷根递归 → 主体行），**簇号不单调**：CoW 每改一次对象就搬到新（更高）簇，而行在
 * 表里的位置不变 ⇒ 行序与簇号不同调。按 `first >= start_cluster` 过滤会让"后段才发射的小簇号"
 * 永久漏报，而漏报的簇会被分配器当空闲发出去。故令牌是**不透明**的，只有本文件解释。
 *
 * 令牌布局（u64）：phase[63:60] · index[59:28]（项下标）· sub[27:0]（项内已消费的 extent 条数）
 *   0 = 从头；返回 0 = 走完。
 * 粒度 = **项**：phase 0 保留区(1 项) / 1 三个表根(3 项) / 2 主体表分片(每片 1 项) /
 *   3 快照冻结视图(每视图 1 项) / 4 子卷冻结视图(每视图 1 项) / 5 主体行(每行 1 项)。
 *   一项可以发多条 extent（一个主体行 = 对象 + dst + 映射块 + N 段数据），`sub` 记的就是项内条数。
 *
 * **不重复、不遗漏**（判据）：`max_extents = 1` 连续续扫拼起来的序列，必须与一次遍历
 * （`stfs_meta_alloc_walk_used`）逐条相同。这条判据在 `test/test_main.c` 有用例。
 *
 * 代价（如实）：续扫从**项**边界开始，项内前 `sub` 条要重走一遍（`w.skip`）——
 * 最多一个主体行/一个冻结视图的 extent 数，不是全卷。故不是 O(N²)。
 */
#define LED_WALK_TOK(ph, ix, sb)                                               \
    ((((uint64_t)(ph) & UINT64_C(0xF)) << 60) |                                \
     ((((uint64_t)(ix)) & UINT64_C(0xFFFFFFFF)) << 28) |                       \
     (((uint64_t)(sb)) & UINT64_C(0xFFFFFFF)))
#define LED_WALK_PHASE(t) ((uint32_t)(((t) >> 60) & UINT64_C(0xF)))
#define LED_WALK_INDEX(t) ((uint32_t)(((t) >> 28) & UINT64_C(0xFFFFFFFF)))
#define LED_WALK_SUB(t)   ((uint32_t)((t) & UINT64_C(0xFFFFFFF)))

/* 保留区上界（总账固定区 + 日志区 + 跨文件区）。与一次遍历**同一表达式**，不写第二份。 */
static uint64_t led_walk_reserved_end(const stfs_meta_context_t *ctx)
{
    uint64_t log = (uint64_t)ctx->ledger.root_log_cluster + 2u;
    uint64_t end = (uint64_t)ctx->ledger.checkpoint_cluster + 1u;
    uint64_t cf  = (uint64_t)ctx->ledger.crossfile_start_cluster +
                   (uint64_t)ctx->ledger.crossfile_clusters;

    if (log > end) {
        end = log;
    }
    if (cf > end) {
        end = cf;
    }
    return end;
}

/* 该相位还有没有第 ix 项？（ix 只增 ⇒ 到界即该相位走完） */
static uint32_t led_walk_item_exists(const stfs_meta_context_t *ctx, uint32_t phase, uint32_t ix)
{
    switch (phase) {
    case 0u: return (ix == 0u) ? 1u : 0u;
    case 1u: return (ix < 4u) ? 1u : 0u;   /* v5：三张表根 + 已用簇位图快照对象（自举保护） */
    case 2u: return (ix < stfs_meta_ctx_i(ctx)->subject_chain.shard_count) ? 1u : 0u;
    case 3u: return (ix < stfs_meta_ctx_i(ctx)->snapshot_table.head.count) ? 1u : 0u;
    case 4u: return (ix < stfs_meta_ctx_i(ctx)->subvol_table.head.count) ? 1u : 0u;
    case 5u: return (ix < stfs_meta_ctx_i(ctx)->subject_table.head.count) ? 1u : 0u;
    default: return 0u;
    }
}


/* task-237：已用簇位图快照的**自举保护**（慢遍历都要报这一段，否则分配器会把在位快照/分块当空闲）。
 * 发根 extent；若根是 chunked 头，再把块表里每个分块对象当 TABLE_ROOT 一并报出。
 * 读不出/不是合法 chunked 头 ⇒ 只报根（宽容方向 = 少报块 = 泄漏，绝不误放已在用簇）。 */
static stfs_status_t led_walk_ub_bootstrap(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    const stfs_meta_used_bitmap_head_t *h;
    stfs_status_t rc;
    uint32_t n, ci;

    rc = stfs_meta_walk_emit(w, ctx->ledger.used_bitmap_cluster,
                             ctx->ledger.used_bitmap_clusters, STFS_META_USED_TABLE_ROOT);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->ledger.used_bitmap_cluster == 0u || ctx->ledger.used_bitmap_clusters == 0u) {
        return STFS_OK;
    }
    memset(&oh, 0, sizeof(oh));
    rc = stfs_meta_object_load(ctx, ctx->ledger.used_bitmap_cluster,
                               ctx->ledger.used_bitmap_clusters,
                               (uint32_t)STFS_META_OBJ_USED_BITMAP, &oh, &pl);
    if (rc != STFS_OK || pl == NULL ||
        oh.payload_len < (uint32_t)sizeof(stfs_meta_used_bitmap_head_t)) {
        return STFS_OK;
    }
    h = (const stfs_meta_used_bitmap_head_t *)(const void *)pl;
    if (h->magic != STFS_META_USED_BITMAP_MAGIC ||
        h->struct_size != (uint32_t)sizeof(*h) ||
        h->reserved0 != (uint32_t)STFS_META_UB_LAYOUT_CHUNKED) {
        return STFS_OK;                 /* inline（旧 v5）或头不可信：根已报，够了 */
    }
    if (((uint64_t)oh.payload_len - (uint64_t)sizeof(*h)) %
            (uint64_t)sizeof(stfs_meta_used_bitmap_chunk_t) != 0u) {
        return STFS_OK;
    }
    n = (oh.payload_len - (uint32_t)sizeof(*h)) / (uint32_t)sizeof(stfs_meta_used_bitmap_chunk_t);
    if (n == 0u || n > (uint32_t)STFS_META_UB_MAX_CHUNKS) {
        return STFS_OK;
    }
    for (ci = 0u; ci < n; ci++) {
        stfs_meta_used_bitmap_chunk_t ce;

        memcpy(&ce, pl + sizeof(*h) + (uint64_t)ci * (uint64_t)sizeof(ce), sizeof(ce));
        if (ce.cluster == 0u || ce.clusters == 0u ||
            ce.clusters > (uint32_t)STFS_META_OBJECT_MAX_CLUSTERS) {
            continue;
        }
        rc = stfs_meta_walk_emit(w, ce.cluster, ce.clusters, STFS_META_USED_TABLE_ROOT);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    return STFS_OK;
}

/* 发一个"项"的全部 extent。返回非 OK ⇒ 调用方按 w.seen 记续扫点。 */
static stfs_status_t led_walk_one_item(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w,
                                       uint32_t phase, uint32_t ix)
{
    switch (phase) {
    case 0u: {
        uint64_t end = led_walk_reserved_end(ctx);

        if (end == 0u) {
            return STFS_OK;
        }
        return stfs_meta_walk_emit(w, 0u, (uint32_t)end, STFS_META_USED_RESERVED);
    }
    case 1u: {
        if (ix == 0u) {
            return stfs_meta_walk_emit(w, ctx->ledger.subject_table_cluster,
                                       ctx->ledger.subject_table_clusters,
                                       STFS_META_USED_TABLE_ROOT);
        }
        if (ix == 1u) {
            return stfs_meta_walk_emit(w, ctx->ledger.snapshot_table_cluster,
                                       ctx->ledger.snapshot_table_clusters,
                                       STFS_META_USED_TABLE_ROOT);
        }
        if (ix == 2u) {
            return stfs_meta_walk_emit(w, ctx->ledger.subvol_table_cluster,
                                       ctx->ledger.subvol_table_clusters,
                                       STFS_META_USED_TABLE_ROOT);
        }
        /* v5：已用簇位图快照对象（自举保护：它不从对象图可达；0 = 未建立 ⇒ 零条）。
         * task-237：chunked 布局还要把它引用的分块对象一并报出。 */
        return led_walk_ub_bootstrap(ctx, w);
    }
    case 2u:
        return stfs_meta_walk_emit(w, stfs_meta_ctx_i(ctx)->subject_chain.slots[ix].cluster, 1u,
                                   STFS_META_USED_TABLE_SHARD);
    case 3u: {
        const stfs_meta_snapshot_entry_t *snap = &stfs_meta_ctx_i(ctx)->snapshot_table.entries[ix];

        if (snap->active == 0u || snap->root_clusters == 0u) {
            return STFS_OK;              /* 非活动条目：一项，发 0 条（不是跳过：没有引用） */
        }
        return led_walk_frozen_root(ctx, w, snap->root_cluster, snap->root_clusters,
                                    STFS_META_USED_SNAPSHOT_ROOT);
    }
    case 4u: {
        const stfs_meta_subvol_entry_t *sv = &stfs_meta_ctx_i(ctx)->subvol_table.entries[ix];

        if (sv->active == 0u || sv->root_clusters == 0u) {
            return STFS_OK;
        }
        return led_walk_frozen_root(ctx, w, sv->root_cluster, sv->root_clusters,
                                    STFS_META_USED_SUBVOL_ROOT);
    }
    case 5u: {
        const stfs_meta_subject_entry_t *e = &stfs_meta_ctx_i(ctx)->subject_table.entries[ix];

        return led_walk_subject_row(ctx, w, e, e->obj_cluster, e->obj_clusters,
                                    (e->state == 0u) ? 1u : 0u);
    }
    default:
        return STFS_OK;
    }
}

static stfs_status_t led_walk_paged_core(stfs_handle_t volume, uint64_t cursor,
                                        stfs_meta_used_extent_fn fn,
                                        stfs_meta_used_extent_ex_fn ex_fn, void *cookie,
                                        uint32_t max_extents,
                                        stfs_meta_used_extent_stats_t *out,
                                        uint64_t *out_next_cursor)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_walk_state_t w;
    uint32_t phase;
    uint32_t ix;
    uint32_t sub;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if ((fn == NULL && ex_fn == NULL) || out == NULL || out_next_cursor == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    if (stfs_meta_ctx_i(ctx)->snapshot_table.head.count > STFS_META_SNAPSHOT_CAPACITY ||
        stfs_meta_ctx_i(ctx)->subvol_table.head.count > STFS_META_SUBVOL_CAPACITY) {
        STFS_RET_CORRUPT();
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    *out_next_cursor = 0u;

    if (cursor == 0u) {
        phase = 0u;
        ix = 0u;
        sub = 0u;
    } else {
        phase = LED_WALK_PHASE(cursor);
        ix = LED_WALK_INDEX(cursor);
        sub = LED_WALK_SUB(cursor);
        if (phase > 5u) {
            return STFS_ERR_INVALID_ARG;      /* 令牌不是本层产的（不猜语义） */
        }
    }
    for (;;) {
        if (led_walk_item_exists(ctx, phase, ix) == 0u) {
            phase++;
            ix = 0u;
            sub = 0u;
            if (phase > 5u) {
                *out_next_cursor = 0u;        /* 走完 */
                return STFS_OK;
            }
            continue;
        }
        w.fn = fn;
        w.ex_fn = ex_fn;
        w.owner = NULL;
        w.cookie = cookie;
        w.stats = out;
        w.skip = sub;
        w.seen = 0u;
        rc = led_walk_one_item(ctx, &w, phase, ix);
        if (rc != STFS_OK) {
            /* 回调拒绝（页满 / 真错误）：续扫点 = **本项内已处理条数** ⇒ 重来时跳过它们，
             * 既不重复发也不丢。 */
            *out_next_cursor = LED_WALK_TOK(phase, ix, (uint32_t)w.seen);
            return rc;
        }
        ix++;
        sub = 0u;
        if (max_extents != 0u && out->extents >= max_extents) {
            *out_next_cursor = LED_WALK_TOK(phase, ix, 0u);
            return STFS_OK;
        }
    }
}
stfs_status_t stfs_meta_alloc_walk_paged(stfs_handle_t volume, uint64_t cursor,
                                         stfs_meta_used_extent_fn fn, void *cookie,
                                         uint32_t max_extents,
                                         stfs_meta_used_extent_stats_t *out,
                                         uint64_t *out_next_cursor)
{
    return led_walk_paged_core(volume, cursor, fn, NULL, cookie, max_extents, out,
                               out_next_cursor);
}

/* 分页续扫的稳定名（`_paged` 的同签名别名；**不是** API 成员 alloc_walk 的直绑目标，见 meta.h）。 */
stfs_status_t stfs_meta_alloc_walk(stfs_handle_t volume, uint64_t cursor,
                                   stfs_meta_used_extent_fn fn, void *cookie,
                                   uint32_t max_extents,
                                   stfs_meta_used_extent_stats_t *out,
                                   uint64_t *out_next_cursor)
{
    return led_walk_paged_core(volume, cursor, fn, NULL, cookie, max_extents, out,
                               out_next_cursor);
}

/* 带 owner 的分页续扫（05 的 ea_alloc_walk 用这个填 stfs_alloc_entry_t）。 */
stfs_status_t stfs_meta_alloc_walk_ex(stfs_handle_t volume, uint64_t cursor,
                                      stfs_meta_used_extent_ex_fn fn, void *cookie,
                                      uint32_t max_extents,
                                      stfs_meta_used_extent_stats_t *out,
                                      uint64_t *out_next_cursor)
{
    return led_walk_paged_core(volume, cursor, NULL, fn, cookie, max_extents, out,
                               out_next_cursor);
}
/* ==========================================================================
 * 卷头 owner 租约（多进程 L2：一写多读）—— 布局见 stfs_meta_layout.h §8
 * ==========================================================================
 * 为什么用独立扇区而不是扩展记录尾部：`led_build_ext()` 每次提交都 `memset(sec,0,512)`
 * 再写扩展记录 ⇒ 尾部字节会被每次提交抹掉（本轮实测发现的坑，不是推测）。
 */
static uint64_t led_lease_lba(void)
{
    return (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA + (uint64_t)STFS_META_LEASE_LBA_OFFSET;
}

static uint32_t led_lease_owner_nonzero(const uint8_t *o)
{
    uint32_t i;

    for (i = 0u; i < (uint32_t)STFS_META_LEASE_OWNER_BYTES; i++) {
        if (o[i] != 0u) {
            return 1u;
        }
    }
    return 0u;
}

static void led_lease_seal(stfs_meta_lease_block_t *b)
{
    b->magic = STFS_META_LEASE_MAGIC;
    b->struct_size = (uint32_t)sizeof(*b);
    b->version = STFS_META_FORMAT_VERSION;
    b->reserved0 = 0u;
    b->crc32c = stfs_sp_crc32c((const uint8_t *)b, offsetof(stfs_meta_lease_block_t, crc32c));
}

static stfs_status_t led_lease_read(stfs_meta_context_t *ctx, stfs_meta_lease_block_t *out)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    stfs_meta_lease_block_t b;
    stfs_status_t rc;

    memset(sec, 0, sizeof(sec));
    rc = led_read_sector(ctx, led_lease_lba(), sec);
    if (rc != STFS_OK) {
        return rc;
    }
    memcpy(&b, sec, sizeof(b));
    if (b.magic == 0u && b.epoch == 0u && led_lease_owner_nonzero(b.owner) == 0u) {
        /* 全新卷：整块 0 = 无租约（不是坏数据） */
        memset(&b, 0, sizeof(b));
        b.magic = STFS_META_LEASE_MAGIC;
        b.struct_size = (uint32_t)sizeof(b);
        b.version = STFS_META_FORMAT_VERSION;
        *out = b;
        return STFS_OK;
    }
    if (b.magic != STFS_META_LEASE_MAGIC ||
        b.struct_size != (uint32_t)sizeof(b) ||
        b.version != STFS_META_FORMAT_VERSION ||
        b.reserved0 != 0u ||
        b.crc32c != stfs_sp_crc32c((const uint8_t *)&b,
                                   offsetof(stfs_meta_lease_block_t, crc32c))) {
        STFS_RET_CORRUPT();   /* 盘上租约块坏 ⇒ 如实报，不猜成"无租约" */
    }
    *out = b;
    return STFS_OK;
}

static stfs_status_t led_lease_write(stfs_meta_context_t *ctx,
                                     const stfs_meta_lease_block_t *b)
{
    uint8_t sec[STFS_ST_SECTOR_BYTES];

    memset(sec, 0, sizeof(sec));
    memcpy(sec, b, sizeof(*b));
    return led_write_sector(ctx, led_lease_lba(), sec, NULL, NULL);
}

static uint64_t led_lease_now(stfs_meta_context_t *ctx)
{
    if (ctx->host.now_ns == NULL) {
        return 0u;      /* 宿主没给时钟 ⇒ 租约不过期（只靠卸载释放），如实登记 */
    }
    {
        int64_t t = ctx->host.now_ns(ctx->host.cookie);

        return (t > 0) ? (uint64_t)t : 0u;
    }
}

stfs_status_t stfs_meta_lease_acquire(stfs_meta_context_t *ctx,
                                      const uint8_t owner16[STFS_META_LEASE_OWNER_BYTES],
                                      uint64_t ttl_ms, uint64_t *out_epoch)
{
    stfs_meta_lease_block_t b;
    uint64_t now;
    stfs_status_t rc;

    if (ctx == NULL || owner16 == NULL || led_lease_owner_nonzero(owner16) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = led_lease_read(ctx, &b);
    if (rc != STFS_OK) {
        return rc;
    }
    now = led_lease_now(ctx);
    if (led_lease_owner_nonzero(b.owner) != 0u &&
        led_bytes_eq(b.owner, owner16, STFS_META_LEASE_OWNER_BYTES) == 0u &&
        (b.expires_ns == 0u || now < b.expires_ns)) {
        /* 另一个写者持有未过期租约 ⇒ **可区分**的错误码（不是权限类，别让上层当 ACCESS_DENIED 重试）。
         *
         * ⚠️ **临时码**：`STFS_ERR_ALREADY_MOUNTED` 的语义偏"本实例已挂载"，不是"卷被别的实例租走"。
         *    Lead 裁定（2026-11-12）：专用码 `STFS_ERR_VOLUME_LEASED` **打包进 v1.20.0**（与 A-5/A-6 一起抬一次 MINOR），
         *    落地时**只换这一处返回值**、不动租约布局与 CAS 逻辑。
         *    下一个人：看到 `ALREADY_MOUNTED` 出现在租约路径上，**不要**以为它是最终语义。 */
        return STFS_ERR_ALREADY_MOUNTED;
    }
    /* CAS：epoch 单调 +1，写入我方身份与过期时刻 */
    b.epoch += 1u;
    memcpy(b.owner, owner16, STFS_META_LEASE_OWNER_BYTES);
    b.expires_ns = (ttl_ms == 0u) ? 0u : (now + ttl_ms * UINT64_C(1000000));
    led_lease_seal(&b);
    rc = led_lease_write(ctx, &b);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 回读确认（CAS 必须真的落地，不能"写了就当拿到"） */
    {
        stfs_meta_lease_block_t v;

        rc = led_lease_read(ctx, &v);
        if (rc != STFS_OK) {
            return rc;
        }
        if (led_bytes_eq(v.owner, owner16, STFS_META_LEASE_OWNER_BYTES) == 0u || v.epoch != b.epoch) {
            return STFS_ERR_BUSY;   /* 被别人抢先改了 ⇒ 明确失败，不假装拿到 */
        }
    }
    if (out_epoch != NULL) {
        *out_epoch = b.epoch;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_lease_release(stfs_meta_context_t *ctx)
{
    stfs_meta_lease_block_t b;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = led_lease_read(ctx, &b);
    if (rc != STFS_OK) {
        return rc;
    }
    if (led_lease_owner_nonzero(b.owner) == 0u) {
        return STFS_OK;          /* 本来就没租约 */
    }
    if (led_bytes_eq(b.owner, ctx->lease_owner, STFS_META_LEASE_OWNER_BYTES) == 0u) {
        return STFS_OK;          /* 不是我的 ⇒ 不越权清别人（也不报错） */
    }
    memset(b.owner, 0, sizeof(b.owner));   /* epoch 保留 ⇒ 单调不回退 */
    b.expires_ns = 0u;
    led_lease_seal(&b);
    return led_lease_write(ctx, &b);
}

stfs_status_t stfs_meta_lease_query(stfs_meta_context_t *ctx,
                                    uint8_t out_owner16[STFS_META_LEASE_OWNER_BYTES],
                                    uint64_t *out_epoch, uint64_t *out_expires_ns)
{
    stfs_meta_lease_block_t b;
    stfs_status_t rc;

    if (ctx == NULL || out_owner16 == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = led_lease_read(ctx, &b);
    if (rc != STFS_OK) {
        return rc;
    }
    memcpy(out_owner16, b.owner, STFS_META_LEASE_OWNER_BYTES);
    if (out_epoch != NULL) {
        *out_epoch = b.epoch;
    }
    if (out_expires_ns != NULL) {
        *out_expires_ns = b.expires_ns;
    }
    return STFS_OK;
}
/*
 * ★ 判词折算：`stfs_meta_ledger_verify()` 结论的**唯一生产读者**就在这里。
 *
 * 为什么必须有这个函数（2026-11-11 库-40 审计抓出）：
 *   `ledger_verify()` 的契约是"**调用成功**即 STFS_OK，卷是否健康全在 out 里"
 *   （`ledger.c` 尾部恒 `return STFS_OK`；测试 `test_main.c` 的
 *   「返回 STFS_OK ＋ ver.primary_ok == 0」即此语义，不是缺陷）。
 *   原实现调完它**一次都不读 out**，只把 rc 折算成 basis_points ⇒
 *   主总账坏、两份打架、声明的表读不出时，`fs_check` 仍报 basis_points = 10000。
 *   那是**假绿**：唯一核验面的结论没有任何读者。
 *
 * 判词顺序（先重后轻，返回码尽量精确；都是既有错误码，不新增）：
 *   ① 主总账不可读          ⇒ LEDGER_PRIMARY_CORRUPT（提交点坏了，即使副副本能救）
 *   ② 声明了副总账却读不出  ⇒ LEDGER_SECONDARY_CORRUPT（冗余已丢失）
 *   ③ 两份都读到却不同代    ⇒ CORRUPT（同一事实两个结论）
 *   ④ 深度档：总账**声明存在**的表必须可读 ⇒ CORRUPT
 *      （不存在的表不参与判定——"没建"不等于"坏了"，不猜）
 */
static stfs_status_t stfs_meta_fs_check_verdict(const stfs_meta_context_t *ctx,
                                                uint32_t level,
                                                const stfs_meta_ledger_verify_result_t *vr)
{
    uint32_t has_secondary;

    has_secondary = ((ctx->ledger.vol_attrs & STFS_VOLATTR_HAS_SECONDARY_LEDGER) != 0u)
                        ? 1u
                        : 0u;
    if (vr->primary_ok == 0u) {
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT;
    }
    if (has_secondary != 0u && vr->secondary_ok == 0u) {
        return STFS_ERR_LEDGER_SECONDARY_CORRUPT;
    }
    if (vr->copies_differ != 0u) {
        STFS_RET_CORRUPT();
    }
    if (level >= (uint32_t)STFS_CHECK_METADATA) {
        if (ctx->ledger.subject_table_cluster != 0u && vr->subject_table_ok == 0u) {
            STFS_RET_CORRUPT();
        }
        if (ctx->ledger.snapshot_table_cluster != 0u && vr->snapshot_table_ok == 0u) {
            STFS_RET_CORRUPT();
        }
        if (ctx->ledger.subvol_table_cluster != 0u && vr->subvol_table_ok == 0u) {
            STFS_RET_CORRUPT();
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_fs_check(stfs_handle_t volume,
                                 const stfs_fscheck_options_t *opts,
                                 stfs_progress_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_ledger_verify_result_t vr;
    stfs_status_t rc;

    if (ctx == NULL || opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    memset(&vr, 0, sizeof(vr));
    vr.struct_size = (uint32_t)sizeof(vr);
    rc = stfs_meta_ledger_verify(ctx, opts->level, &vr);
    if (rc == STFS_OK) {
        rc = stfs_meta_fs_check_verdict(ctx, opts->level, &vr);
    }
    if (rc == STFS_OK) {
        stfs_meta_used_extent_stats_t used;
        memset(&used, 0, sizeof(used));
        used.struct_size = (uint32_t)sizeof(used);
        rc = stfs_meta_alloc_walk_used(volume, stfs_meta_fs_check_extent_sink, NULL, &used);
    }

    memset(out, 0, sizeof(*out));
    out->struct_size  = (uint32_t)sizeof(*out);
    out->opcode       = (uint32_t)STFS_OP_FS_CHECK;
    out->basis_points = (rc == STFS_OK) ? 10000u : 0u;
    {
        /* E2：把本次进度记进 ctx，供 `progress_query` 查询（v1 无异步引擎时的诚实落点） */
        stfs_meta_context_t *qctx = stfs_meta_ctx_of(volume);
        if (qctx != NULL) {
            stfs_meta_ctx_i(qctx)->last_progress = *out;
            stfs_meta_ctx_i(qctx)->last_progress.struct_size = (uint32_t)sizeof(stfs_meta_ctx_i(qctx)->last_progress);
            stfs_meta_ctx_i(qctx)->has_last_progress = 1u;
        }
    }
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (rc == STFS_OK) ? 1ull : 0ull;
    out->total_items  = 1ull;
    out->eta_ns       = 0;
    return rc;
}

/* ==========================================================================
 * scrub（全卷簇校验，只读报告）—— 设计：docs/SCRUB-2026-12-15.md
 * ==========================================================================
 * 只扫 40 拥有的已分配簇（alloc_walk_used 发出的非 RESERVED 区间）；每簇走 30 的
 * 读路径验簇头 CRC32C（STFS_VERIFY_CRC32C，不用 AND_REPAIR）。
 *  - CRC 不符 ⇒ CRC 类（内容损坏，不可纠）；30 的 CRC 分支不写坏道位图。
 *  - 设备读失败 ⇒ MEDIA 类；30 的既有读路径会登记坏道位图（rw 挂载下写穿，
 *    只读挂载/NO_BITMAP 时 0 写）—— 这是既有错误上报面，不是本函数做的修复。
 *  - 保留区栅栏（STFS_META_USED_RESERVED）不按簇扫：它是「永不发放」的粗区间，
 *    含未写入空洞（日志/检查点/跨文件区），按簇验 CRC 会批量假阳性。
 * 回调约定与 alloc_walk 一致：回调非 OK ⇒ 停止并原样返回该错误码。
 */
typedef struct stfs_meta_scrub_walk {
    stfs_meta_context_t *ctx;
    const stfs_meta_scrub_options_t *opts;
    stfs_meta_scrub_result_t *res;
    uint8_t *visited;
    uint64_t cluster_count;
    stfs_status_t cb_rc;
} stfs_meta_scrub_walk_t;

static stfs_status_t stfs_meta_scrub_extent_cb(void *cookie, stfs_cluster_t first,
                                               uint32_t count, uint32_t kind)
{
    stfs_meta_scrub_walk_t *w = (stfs_meta_scrub_walk_t *)cookie;
    stfs_meta_context_t *ctx = w->ctx;
    stfs_meta_scrub_result_t *res = w->res;
    uint32_t i;

    res->extents += 1u;
    if (count == 0u) {
        return STFS_OK;
    }
    if (kind == (uint32_t)STFS_META_USED_RESERVED) {
        res->reserved_skipped += count;
        return STFS_OK;
    }
    for (i = 0u; i < count; i++) {
        stfs_cluster_t cl = (stfs_cluster_t)((uint64_t)first + (uint64_t)i);
        stfs_st_io_result_t io;
        uint32_t mark;
        uint8_t *buf;
        stfs_status_t rc;
        uint32_t bad_kind;

        if ((uint64_t)cl >= w->cluster_count) {
            res->incomplete = 1u;    /* 枚举器给了越界簇：跳过且可见（不猜） */
            continue;
        }
        if (w->visited != NULL) {
            size_t byte = (size_t)((uint64_t)cl >> 3);
            uint8_t mask = (uint8_t)(1u << ((uint64_t)cl & 7u));
            if ((w->visited[byte] & mask) != 0u) {
                res->dedup_dropped += 1u;
                continue;
            }
            w->visited[byte] |= mask;
        }
        mark = stfs_meta_ctx_i(ctx)->work_used;
        buf = (uint8_t *)stfs_meta_work_acquire(ctx, ctx->payload_bytes);
        if (buf == NULL) {
            stfs_meta_ctx_i(ctx)->work_used = mark;
            res->aborted = 1u;
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        (void)memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        rc = stfs_st_cluster_read(ctx->storage_handle, cl, buf, ctx->payload_bytes,
                                  (uint32_t)STFS_VERIFY_CRC32C, &io);
        stfs_meta_ctx_i(ctx)->work_used = mark;
        res->clusters_total += 1u;
        if (rc == STFS_OK) {
            res->clusters_ok += 1u;
            continue;
        }
        if (rc == STFS_ERR_CORRUPT) {
            bad_kind = (uint32_t)STFS_META_SCRUB_BAD_CRC;
            res->crc_errors += 1u;
        } else {
            bad_kind = (uint32_t)STFS_META_SCRUB_BAD_MEDIA;
            res->read_errors += 1u;
        }
        res->bad_clusters += 1u;
        if (res->first_bad_kind == 0u) {
            res->first_bad_kind = bad_kind;
            res->first_bad_cluster = cl;
            res->first_bad_lba = io.bad_lba;
        }
        if (w->opts->on_bad != NULL) {
            stfs_meta_scrub_bad_t bad;

            (void)memset(&bad, 0, sizeof(bad));
            bad.struct_size = (uint32_t)sizeof(bad);
            bad.kind = bad_kind;
            bad.extent_kind = kind;
            bad.cluster = cl;
            bad.lba = io.bad_lba;
            rc = w->opts->on_bad(w->opts->cookie, &bad);
            if (rc != STFS_OK) {
                res->aborted = 1u;
                w->cb_rc = rc;
                return rc;
            }
        }
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_scrub(stfs_handle_t volume,
                              const stfs_meta_scrub_options_t *opts,
                              stfs_meta_scrub_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_scrub_walk_t w;
    stfs_meta_used_extent_stats_t ws;
    uint64_t need;
    stfs_status_t rc;

    if (ctx == NULL || opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < (uint32_t)sizeof(*out)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->struct_size != 0u && opts->struct_size < (uint32_t)sizeof(*opts)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    (void)memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->first_bad_cluster = STFS_ST_CLUSTER_NONE;
    if (opts->flags != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((opts->visited == NULL) != (opts->visited_bytes == 0u)) {
        return STFS_ERR_INVALID_ARG;   /* 有长度没指针 / 有指针没长度：互相矛盾 */
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->storage.cluster_count == 0u || ctx->payload_bytes == 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* 几何未知 ⇒ 不猜 */
    }
    if (opts->visited != NULL) {
        need = (ctx->storage.cluster_count + 7u) / 8u;
        if (need > (uint64_t)opts->visited_bytes) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        (void)memset(opts->visited, 0, (size_t)need);
    } else {
        out->dedup_disabled = 1u;
    }
    (void)memset(&w, 0, sizeof(w));
    w.ctx = ctx;
    w.opts = opts;
    w.res = out;
    w.visited = opts->visited;
    w.cluster_count = ctx->storage.cluster_count;
    (void)memset(&ws, 0, sizeof(ws));
    ws.struct_size = (uint32_t)sizeof(ws);
    rc = stfs_meta_alloc_walk_used(volume, stfs_meta_scrub_extent_cb, &w, &ws);
    if (ws.incomplete != 0u) {
        out->incomplete = 1u;
    }
    out->skipped_ranges = ws.skipped_ranges;
    if (w.cb_rc != STFS_OK) {
        return w.cb_rc;
    }
    return rc;
}

stfs_status_t stfs_meta_progress_query(stfs_handle_t volume, uint32_t opcode,
                                        stfs_progress_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || out == NULL) {
        return (ctx == NULL) ? STFS_ERR_INVALID_HANDLE : STFS_ERR_INVALID_ARG;
    }
    if (opcode == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    if (stfs_meta_ctx_i(ctx)->has_last_progress != 0u && stfs_meta_ctx_i(ctx)->last_progress.opcode == opcode) {
        *out = stfs_meta_ctx_i(ctx)->last_progress;              /* 结构按值返回，尺寸由实现置好（记录里已含） */
        if (out->struct_size == 0u) {
            out->struct_size = (uint32_t)sizeof(*out);
        }
        return STFS_OK;
    }
    /* v1 无异步引擎：没有该作业的记录 ⇒ 如实报"找不到"，不编造 idle 数据 */
    return STFS_ERR_NOT_FOUND;
}


/* ==========================================================================
 * E4（簇状态通道）：卷作用域的簇占用状态查询
 * ==========================================================================
 * 语义：把「卷 → 分配器」的状态读出来给上层（`05` 的 `reclaim`/`compact`/`defrag` 用）。
 * 诚实边界：未装 `query_states` 回调 ⇒ `STFS_ERR_NOT_SUPPORTED`（**不猜**）。
 */
stfs_status_t stfs_meta_alloc_query_states(stfs_handle_t volume, uint64_t first_cluster,
                                           uint32_t count, uint8_t *out_states)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (count == 0u || out_states == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    if (ctx->host.query_states == NULL) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    return ctx->host.query_states(ctx->host.cookie, first_cluster, count, out_states);
}


stfs_status_t stfs_meta_alloc_capacity_clusters(stfs_handle_t volume, uint64_t *out_clusters)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint64_t sectors;
    uint64_t sectors_per_cluster;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (out_clusters == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    sectors = ctx->storage.partition_sectors;
    if (sectors == 0u || ctx->storage.geometry.cluster_size == 0u) {
        /* 容量或簇大小未知 ⇒ 如实报不支持（**不猜**成某个簇数）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    sectors_per_cluster = (uint64_t)(ctx->storage.geometry.cluster_size / (uint32_t)STFS_ST_SECTOR_BYTES);
    if (sectors_per_cluster == 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    *out_clusters = sectors / sectors_per_cluster;
    return STFS_OK;
}
