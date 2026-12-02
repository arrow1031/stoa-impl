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

/*
 * ★ 长期能力（维护者 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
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
 * ★ 覆盖面补丁（维护者 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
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
    return &ctx->stats;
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
    for (i = 0; i < ctx->snapshot_table.head.count; i++) {
        if (ctx->snapshot_table.entries[i].active != 0u) {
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

stfs_status_t stfs_meta_check_name(const char *name, uint32_t max_bytes)
{
    uint32_t len = 0u;

    if (name == NULL || max_bytes == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    while (len < max_bytes && name[len] != '\0') {
        len += 1u;
    }
    if (len == 0u) {
        return STFS_ERR_NAME_INVALID; /* 空名不是合法卷内名 */
    }
    if (len >= max_bytes) {
        return STFS_ERR_NAME_INVALID; /* 放不进定长字段（含 NUL） */
    }
    /* 保留名拦截（10-公共约定 §8）：Windows 设备名与 NTFS 元数据名，**不分大小写**，
     * 且必须拦住带扩展名的形式（`con.txt` 同样是被 Windows 解释成设备名的写法）。 */
    {
        static const char *const reserved[] = {
            "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5",
            "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4",
            "LPT5", "LPT6", "LPT7", "LPT8", "LPT9", "$MFT"
        };
        uint32_t i;

        for (i = 0; i < (uint32_t)(sizeof(reserved) / sizeof(reserved[0])); i++) {
            const char *r = reserved[i];
            uint32_t j = 0u;

            while (r[j] != '\0' && j < len) {
                char a = name[j];
                char b = r[j];

                if (a >= 'a' && a <= 'z') {
                    a = (char)(a - 'a' + 'A');
                }
                if (b >= 'a' && b <= 'z') {
                    b = (char)(b - 'a' + 'A');
                }
                if (a != b) {
                    break;
                }
                j += 1u;
            }
            if (r[j] == '\0' && (j == len || name[j] == '.')) {
                return STFS_ERR_NAME_INVALID;
            }
        }
    }
    return STFS_OK;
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
    uint32_t i;
    char tmp[16];

    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len == 0u || len > STFS_META_DIRENT_NAME_BYTES) {
        return STFS_ERR_NAME_INVALID;
    }
    if (stfs_meta_utf16_units(name, len, &units) != STFS_OK) {
        return STFS_ERR_NAME_INVALID;
    }
    /* 保留名（Windows 设备名/NTFS 元数据名）：只可能出现在短名前缀，长名不可能命中 */
    if (len < sizeof(tmp)) {
        for (i = 0u; i <= len; i++) {
            tmp[i] = name[i];
        }
        if (stfs_meta_check_name(tmp, (uint32_t)sizeof(tmp)) != STFS_OK) {
            return STFS_ERR_NAME_INVALID;
        }
    }
    return STFS_OK;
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
        if (out_retry != NULL) {
            *out_retry = 1u;
        }
        return STFS_OK; /* 写已生效 */
    case STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED:
    case STFS_ERR_SAFEPATH_APPEND_UNCERTAIN:
        if (out_gap != NULL) {
            *out_gap = 1u;
        }
        return STFS_OK; /* 写已生效，补充登记未完成（缺口可见） */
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
     * **不得**返回 `NOT_SUPPORTED` / `VERSION_MISMATCH`：设计裁定（2026-10-25）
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
     *     绝不把盘判死（维护者总纲：不要因为"不够完美"就拒绝挂载）。
     * 为什么不能继续判 CORRUPT：那会把"你该升级软件"说成"你的盘坏了"，
     * 上层会去修一个根本没坏的盘（B7 的"版本不兼容 ≠ 盘损坏"同理）。
     */
    if (led.version == 0u) {
        STFS_RET_CORRUPT();
    }
    if (led.boot_entry_count > 4u) {
        STFS_RET_CORRUPT();
    }
    if (led.cluster_size != 4096u && led.cluster_size != 16384u &&
        led.cluster_size != 65536u) {
        STFS_RET_CORRUPT();
    }
    *out = led;
    return STFS_OK;
}

static stfs_status_t led_parse_ext(const uint8_t *sec, stfs_meta_ledger_ext_t *out)
{
    stfs_meta_ledger_ext_t ext;

    memcpy(&ext, sec, sizeof(ext));
    if (ext.magic != STFS_META_LEDGER_EXT_MAGIC) {
        STFS_RET_CORRUPT();
    }
    if (ext.struct_size != STFS_META_LEDGER_EXT_BYTES) {
        STFS_RET_CORRUPT();
    }
    if (ext.version != STFS_META_FORMAT_VERSION) {   /* v3：旧格式显式拒绝，不迁移/不分叉 */
        STFS_RET_CORRUPT();
    }
    if (ext.next_obj_id < STFS_META_OBJ_ID_FIRST) {
        STFS_RET_CORRUPT();   /* ID 计数器无效（0/回退）⇒ 坏数据 */
    }
    if (ext.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_meta_ledger_ext_t, crc32c))) {
        STFS_RET_CORRUPT();
    }
    if (ext.format_flags != 0u || ext.reserved0 != 0u || ext.reserved1 != 0u) {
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
 * ★ 三态交叉校验（维护者 2026-11-13 裁定 3）：**"这个槽不是我的"不是错误，是"换下一个"**。
 *
 *   0  = 匹配（这个扩展槽就是当前 v1 的）
 *   1  = 这个槽属于**别的代**（换槽的正常路径，**不是错误**）
 *  < 0 = 真错误（自相矛盾/越界；原样上浮给调用方）
 *
 * 为什么不能继续用 `STFS_ERR_CORRUPT` 表达"换槽"：那等于把**控制流塞进错误空间**，
 *   而且会污染诊断设施 —— 实测每轮提交有两次"旧槽探测"都打一条 `[CORRUPT]`，
 *   差点把 P1 的真 `-6` 淹没（维护者 实测：n=65 全程每轮两条噪音）。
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
    return 0;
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
}

static void led_build_v1(const stfs_meta_ledger_view_t *v, uint8_t *sec)
{
    stfs_disk_ledger_t led;

    memset(&led, 0, sizeof(led));
    led.magic = STFS_LEDGER_MAGIC;
    led.struct_size = (uint32_t)sizeof(led);
    led.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
    /*
     * ★ R9（维护者 2026-11-13 裁定）：本实现写出的卷**含**反向指针 ⇒ 写新 minor。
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
    memset(sec, 0, STFS_ST_SECTOR_BYTES);
    ext.crc32c = stfs_sp_crc32c((const uint8_t *)&ext,
                                offsetof(stfs_meta_ledger_ext_t, crc32c));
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
        if (led_parse_ext(sec, &ext) != STFS_OK) {
            continue;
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
        ctx->ext_slot = slot;
        break;
    }
    if (found == 0u) {
        /*
         * v1 可读但没有一致的扩展：本副本"不完整"。如实告知（ext_valid = 0），
         * 由调用方决定是否改挑另一副本——**不假装表指针可用**。
         */
        out->ext_valid = 0u;
        /* 若某个槽是**真损坏**（<0）⇒ 上浮它，而不是笼统的 corrupt_code */
        return (real_err != 0) ? (stfs_status_t)real_err : corrupt_code;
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
         * ★ 2026-11-13（维护者 派 A2 ②）：**"冗余副本整块不可用"这件事装载时就在手上**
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
            ctx->stats.ledger_degraded_reads += 1u;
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
        ctx->stats.ledger_degraded_reads += 1u;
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

stfs_status_t stfs_meta_ledger_commit(stfs_meta_context_t *ctx,
                                      const stfs_meta_ledger_commit_t *edit,
                                      stfs_meta_commit_result_t *out)
{
    stfs_meta_ledger_view_t view;
    stfs_meta_commit_result_t res;
    stfs_status_t rc, rc2;
    uint32_t slot, gap = 0u, retry = 0u;

    if (ctx == NULL || ctx->magic != STFS_META_CONTEXT_MAGIC ||
        ctx->state != STFS_META_STATE_OPEN) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (edit == NULL || edit->struct_size < sizeof(stfs_meta_ledger_commit_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->storage_handle == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_HANDLE; /* 总账写入必须在存储层打开之后 */
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);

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

    /* 换到另一个扩展槽：旧扩展因此始终还在（半写窗口自动回滚）。 */
    slot = ctx->ext_slot ^ 1u;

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
    ctx->ext_slot = slot;
    ctx->mounted_at_seq = view.txn_id;
    ctx->stats.ledger_commits += 1u;
    res.txn_id = view.txn_id;
    res.commit_seq = view.txn_id;
    res.committed = 1u;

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
    rc = led_write_copy(ctx, target, &ctx->ledger, ctx->ext_slot ^ 1u, &gap, &retry);
    if (rc != STFS_OK) {
        return rc;
    }
    if (target == STFS_META_LEDGER_PRIMARY) {
        ctx->ext_slot ^= 1u; /* 主副本的当前槽跟着走 */
    }
    /*
     * ★ 2026-11-13：计数**两个副本都算**。原来只在 target == PRIMARY 时 +1 ⇒
     *   "修副副本"这条动作在观测面上**不存在**：挂载路径按分叉去修副副本时，
     *   `ledger_repairs` 恒 0，"挂载到底有没有调过修复"根本没法判（实测：先用例红）。
     *   计数是判据的**唯一**可观测面（干净卷上修复没有可观测副作用），所以它必须
     *   如实反映"发生过一次修复"，与是哪个副本无关。
     */
    ctx->stats.ledger_repairs += 1u;
    if (out_repaired != NULL) {
        *out_repaired = 1u;
    }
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
    ctx->state = STFS_META_STATE_CLOSED;
    if (ctx->safepath.sector_read == NULL || ctx->safepath.sector_write == NULL) {
        memset(&ctx->safepath, 0, sizeof(ctx->safepath));
        rc = stfs_sp_get_safepath_v1(&ctx->safepath);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    led_prepare_l4(ctx);
    if (req->cluster_size != 4096u && req->cluster_size != 16384u &&
        req->cluster_size != 65536u) {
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
    ctx->ext_slot = 0u;
    ctx->mounted_at_seq = view.txn_id;
    ctx->stats.ledger_commits += 1u;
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
        ctx->stats.forced_checkpoint_decisions += 1u;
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

    if (ctx->tables_present == 0u || ctx->subject_table.head.next_id == 0u) {
        return;
    }
    if (stfs_meta_has_snapshots(ctx) != 0u) {
        ctx->subject_table.head.next_id = 0u; /* 旧像可能被快照引用：不记也不用 */
        ctx->subject_table.reserved0 = 0u;
        return;
    }
    /* B7：回收记录拆成两处 —— `next_id` = 首簇，根容器 `reserved0` = 簇数。 */
    cl = ctx->subject_table.head.next_id;
    n = ctx->subject_table.reserved0;
    if (cl == 0u || n == 0u || n > STFS_META_OBJECT_MAX_CLUSTERS ||
        (cl == ctx->ledger.subject_table_cluster &&
         n == ctx->ledger.subject_table_clusters) ||
        (ctx->storage.cluster_count != 0u &&
         (uint64_t)cl + (uint64_t)n > (uint64_t)ctx->storage.cluster_count) ||
        ctx->host.query_states == NULL) {
        ctx->subject_table.head.next_id = 0u;
        ctx->subject_table.reserved0 = 0u;
        return;
    }
    memset(states, 0, sizeof(states));
    if (ctx->host.query_states(ctx->host.cookie, (uint64_t)cl, n, states) != STFS_OK) {
        ctx->subject_table.head.next_id = 0u; /* 问不到 ⇒ 不猜 */
        ctx->subject_table.reserved0 = 0u;
        return;
    }
    for (i = 0u; i < n; i++) {
        if (states[i] != 2u) { /* 2 = USED（与包 70 `stfs_cluster_state_t` 同值） */
            ctx->subject_table.head.next_id = 0u; /* 报空闲 ⇒ 本会话可能已被别人拿走 */
            ctx->subject_table.reserved0 = 0u;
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
        if (ctx->snapshot_table.entries[(uint32_t)idx].active == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
        root = ctx->snapshot_table.entries[(uint32_t)idx].root_cluster;
        clusters = ctx->snapshot_table.entries[(uint32_t)idx].root_clusters;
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
        if (ctx->subvol_table.entries[(uint32_t)idx].active == 0u) {
            return STFS_ERR_NOT_FOUND;
        }
        root = ctx->subvol_table.entries[(uint32_t)idx].root_cluster;
        clusters = ctx->subvol_table.entries[(uint32_t)idx].root_clusters;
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
        ctx->subject_table.head.count = 0u;
        ctx->subject_table.reserved0 = 0u;
        ctx->subject_chain.cluster = 0u;
        ctx->subject_chain.clusters = 0u;
        ctx->subject_chain.shard_count = 0u;
        memset(ctx->subject_chain.slots, 0,
               (size_t)ctx->subject_chain.slots_capacity * sizeof(stfs_meta_subject_slot_t));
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

    memset(&ctx->snapshot_table, 0, sizeof(ctx->snapshot_table));
    memset(&ctx->subvol_table, 0, sizeof(ctx->subvol_table));
    ctx->tables_present = 0u;
    /*
     * C-46：主体表行镜像**不再内嵌定长**——挂接行内存（调用方给，或取暂存区主体槽）
     * 与分片索引内存，并据此得到 `rows_capacity`（上限 = 盘空间 + 调用方内存）。
     */
    rc = stfs_meta_subject_mirror_attach(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&ctx->subject_table.head, 0, sizeof(ctx->subject_table.head));
    ctx->subject_table.head.magic = STFS_META_TABLE_MAGIC;
    ctx->subject_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    ctx->subject_table.head.version = STFS_META_FORMAT_VERSION;
    ctx->subject_table.head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    ctx->subject_table.head.capacity = ctx->subject_table.rows_capacity;

    if (ctx->ledger.subject_table_cluster == 0u) {
        if (ctx->ledger.ext_valid == 0u) {
            return STFS_OK; /* 扩展不可用：表指针无从谈起（调用方按 ext_valid 处置） */
        }
        return STFS_OK; /* 尚未建立（空卷）：首次读写挂载时建 */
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
                                STFS_META_SNAPSHOT_CAPACITY, &ctx->snapshot_table,
                                (uint32_t)sizeof(ctx->snapshot_table));
        if (rc != STFS_OK) {
            return rc;
        }
    }
    if (ctx->ledger.subvol_table_cluster != 0u) {
        rc = led_table_load_one(ctx, ctx->ledger.subvol_table_cluster,
                                ctx->ledger.subvol_table_clusters,
                                (uint32_t)STFS_META_OBJ_SUBVOL_TABLE,
                                STFS_META_SUBVOL_ENTRY_BYTES, STFS_META_SUBVOL_CAPACITY,
                                &ctx->subvol_table, (uint32_t)sizeof(ctx->subvol_table));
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

    memset(&ctx->snapshot_table, 0, sizeof(ctx->snapshot_table));
    memset(&ctx->subvol_table, 0, sizeof(ctx->subvol_table));
    rc = stfs_meta_subject_mirror_attach(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&ctx->subject_table.head, 0, sizeof(ctx->subject_table.head));
    ctx->subject_table.head.magic = STFS_META_TABLE_MAGIC;
    ctx->subject_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    ctx->subject_table.head.version = STFS_META_FORMAT_VERSION;
    ctx->subject_table.head.kind = (uint32_t)STFS_META_OBJ_SUBJECT_TABLE;
    ctx->subject_table.head.capacity = ctx->subject_table.rows_capacity;
    ctx->subject_table.head.count = 0u;
    ctx->subject_chain.cluster = 0u;
    ctx->subject_chain.clusters = 0u;
    ctx->subject_chain.shard_count = 0u;
    memset(ctx->subject_chain.slots, 0,
           (size_t)ctx->subject_chain.slots_capacity * sizeof(stfs_meta_subject_slot_t));
    ctx->snapshot_table.head.magic = STFS_META_TABLE_MAGIC;
    ctx->snapshot_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    ctx->snapshot_table.head.version = STFS_META_FORMAT_VERSION;
    ctx->snapshot_table.head.kind = (uint32_t)STFS_META_OBJ_SNAPSHOT_TABLE;
    ctx->snapshot_table.head.capacity = STFS_META_SNAPSHOT_CAPACITY;
    ctx->subvol_table.head.magic = STFS_META_TABLE_MAGIC;
    ctx->subvol_table.head.struct_size = (uint32_t)sizeof(stfs_meta_table_head_t);
    ctx->subvol_table.head.version = STFS_META_FORMAT_VERSION;
    ctx->subvol_table.head.kind = (uint32_t)STFS_META_OBJ_SUBVOL_TABLE;
    ctx->subvol_table.head.capacity = STFS_META_SUBVOL_CAPACITY;
    ctx->snapshot_table.head.next_id = 1u;
    ctx->subvol_table.head.next_id = 1u;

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
    ctx->stats.table_writes += 3u;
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
        if (ctx->snapshot_table.head.capacity != 0u) {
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
    if (stfs_st_space_query(ctx->storage_handle, &space) == STFS_OK) {
        info->free_bytes = space.free_bytes;
        info->emergency_reserve_bytes = space.reserved_bytes;
    }
    info->snapshot_count = ctx->ledger.snapshot_count;
    info->subvol_count = ctx->ledger.subvol_count;
    info->mounted_at_seq = ctx->mounted_at_seq;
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
 * 卷身份三态探测（设计裁定 2026-11-12：`volume_identify` **归 40**，入参用 30 的上下文）
 * ==========================================================================
 * 为什么归 40（设计要求给出的三条理由，逐字采纳）：
 *   ① 「读总账副本 + CRC + 交叉校验 + 降级链」这套逻辑**已经在 40**，重写一遍就是第二个实现点；
 *   ② 20 的职责是**设备读**，它不该知道总账怎么解析；
 *   ③ `stfs_st_context_t` 里已有 device + safepath ⇒ **"裸设备上下文"不需要新建类型**。
 *
 * 三态（API `stfs_volume_identity_t` 的语义）：
 *   · 是我的卷        ⇒ `STFS_OK` + `is_stfs = 1`（uuid/版本/簇大小如实填）；
 *   · **不是**我的卷  ⇒ `STFS_OK` + `is_stfs = 0`（**不是错误码**：「不是我的」是合法答案）；
 *   · 是我的但坏了    ⇒ `STFS_ERR_CORRUPT`（第三态必须是错误，**不许混进「不是我的」**）。
 *
 * 怎么分辨「不是我的」与「是我的但坏了」：先只看**魔数**——两份副本的 v1 魔数都不对 ⇒ 不是我的；
 * 只要有一份魔数对得上，就走完整的 L4 解析（CRC/交叉校验/降级链），失败即 **是我的但坏了**。
 */
stfs_status_t stfs_meta_identify_probe(const stfs_st_context_t *st,
                                       stfs_volume_identity_t *out)
{
    stfs_safepath_v1_t sp;
    stfs_safe_sector_options_t opts;
    stfs_safe_io_result_t io;
    stfs_safe_ledger_result_t l4;
    stfs_disk_ledger_t v1;
    uint8_t sec[STFS_ST_SECTOR_BYTES];
    uint64_t lba_pri = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA;
    uint32_t magic_ok = 0u;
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

    /* ① 只看魔数：主副本 */
    memset(sec, 0, sizeof(sec));
    memset(&opts, 0, sizeof(opts));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.count = 1u;
    opts.lba = lba_pri;
    opts.buf = sec;
    opts.allow_quick_retry = 1u;
    memset(&io, 0, sizeof(io));
    io.struct_size = (uint32_t)sizeof(io);
    if (sp.sector_read((stfs_safe_context_t *)(uintptr_t)&st->safe, &opts, &io) == STFS_OK) {
        memcpy(&v1, sec, sizeof(v1));
        if (v1.magic == STFS_LEDGER_MAGIC) {
            magic_ok = 1u;
        }
    }
    /* ② 主副本魔数不对 ⇒ 再看副总账（副总账在哪由 L4 的解析给；这里用布局常量兜底） */
    if (magic_ok == 0u) {
        uint64_t lba_sec = (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA +
                           (uint64_t)STFS_LAYOUT_LEDGER_SECTORS;

        memset(sec, 0, sizeof(sec));
        opts.lba = lba_sec;
        opts.buf = sec;
        memset(&io, 0, sizeof(io));
        io.struct_size = (uint32_t)sizeof(io);
        if (sp.sector_read((stfs_safe_context_t *)(uintptr_t)&st->safe, &opts, &io) == STFS_OK) {
            memcpy(&v1, sec, sizeof(v1));
            if (v1.magic == STFS_LEDGER_MAGIC) {
                magic_ok = 1u;
            }
        }
    }
    if (magic_ok == 0u) {
        /* 两份魔数都不对 ⇒ **不是我的卷**：合法答案，返回 OK + is_stfs = 0 */
        out->is_stfs = 0u;
        return STFS_OK;
    }

    /* ③ 是我的卷：走完整 L4 解析（CRC / 交叉校验 / 降级链）；失败 ⇒ 是我的但坏了 */
    memset(&l4, 0, sizeof(l4));
    l4.struct_size = (uint32_t)sizeof(l4);
    rc = sp.ledger_parse((stfs_safe_context_t *)(uintptr_t)&st->safe, &l4);
    if (rc != STFS_OK) {
        STFS_RET_CORRUPT();      /* 第三态：是我的但坏了（不混进「不是我的」） */
    }
    out->is_stfs = 1u;
    out->cluster_size = l4.cluster_size;
    out->total_sectors = st->partition_sectors;   /* vol_attrs 由下面的扩展记录填（L4 不报它） */
    out->format_version_disk = v1.version;
    out->format_version_meta = STFS_META_FORMAT_VERSION;
    /* 扩展记录里才有 uuid / 各层版本；读主副本第 1、2 槽（与 ledger_read_copy 同一布局） */
    {
        uint32_t slot;

        for (slot = 0u; slot < (uint32_t)STFS_META_LEDGER_EXT_SLOTS; slot++) {
            stfs_meta_ledger_ext_t ext;

            memset(sec, 0, sizeof(sec));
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
    if (ctx->storage_handle != STFS_HANDLE_INVALID) {
        (void)stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
    }
    stfs_meta_txn_reg_detach(ctx);
    ctx->magic = 0u;
    ctx->state = STFS_META_STATE_CLOSED;
}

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
    uint32_t read_only = 0u, allow_degraded = 0u;

    if (ctx == NULL || opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != 0u && ctx->struct_size < sizeof(stfs_meta_context_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->struct_size != 0u && opts->struct_size < sizeof(stfs_volume_open_options_t)) {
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

    memset(&ctx->ledger, 0, sizeof(ctx->ledger));
    ctx->ledger.struct_size = (uint32_t)sizeof(ctx->ledger);
    memset(&ctx->status, 0, sizeof(ctx->status));
    ctx->status.struct_size = (uint32_t)sizeof(ctx->status);
    memset(&ctx->txn, 0, sizeof(ctx->txn));
    ctx->view_snapshot = 0u;   /* B4-①：每次挂载从"活动层"起步，视图由 6a 段决定 */
    ctx->view_subvol = 0u;
    ctx->read_only = read_only;
    ctx->flags_effective = ctx->flags;
    ctx->storage_handle = STFS_HANDLE_INVALID;
    ctx->magic = STFS_META_CONTEXT_MAGIC;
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
    if (rc == STFS_ERR_LEDGER_PRIMARY_CORRUPT) {
        /* 降级必须由调用方显式允许（纪律三：不静默降级）。 */
        if (allow_degraded == 0u) {
            return rc;
        }
        ctx->status.degraded = 1u;
        ctx->status.primary_corrupt = 1u;
    } else if (rc != STFS_OK) {
        return rc;
    }
    ctx->ledger = view;
    if (view.ext_valid == 0u) {
        ctx->status.tables_present = 0u;
    }
    ctx->status.copies_differ = view.secondary_differ;
    /* 冗余副本整块不可用（装载时就判出来了，不需要额外 I/O）：与 copies_differ 同一批事实。 */
    ctx->status.secondary_corrupt = view.secondary_corrupt;
    /*
     * REV:2026-12-02-3 旧 `format_minor` 的"只读降级"**已撤**（原 8246d99 的那条）：
     * 维护者当天又裁定「V1 兼容允许撤，现在全世界没有 V1 的盘存重要数据」——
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
    ctx->partition_sectors = ctx->storage.partition_sectors;
    ctx->stage_stride = STFS_META_OBJECT_MAX_CLUSTERS * ctx->payload_bytes;
    ctx->work_used = 0u;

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
            ctx->stats.bitmap_rescans += 1u;
            ctx->status.bitmap_needs_rescan = ctx->storage.bitmap_needs_rescan;
        }
    }
    /* 无论走哪条分支，可信度一律**透传 30 的判词**（见 led_bitmap_trusted 头注释）。 */
    ctx->status.bitmap_trusted = led_bitmap_trusted(ctx);

    /* txn → volume 解析登记（A 类 #1/#2；见 txn.c 头注释）。挂载成功前就登记，关闭时注销。 */
    stfs_meta_txn_reg_attach(ctx);

    /* 5b. 多进程 L2（设计裁定 2026-11-12）：**读写挂载取卷头 owner 租约**。
     *
     * 为什么在这里：租约必须早于任何写路径（建表/提交），否则两个写者可能都先写再发现冲突。
     * **只读挂载完全不碰租约**（读路径零改动 —— 这是 L2 的成本前提）。
     * 拿不到 ⇒ 原样上抛（`STFS_ERR_ALREADY_MOUNTED` 是可区分码，不是权限类）。
     */
    if (read_only == 0u) {
        uint8_t owner[STFS_META_LEASE_OWNER_BYTES];
        uint32_t i;

        if (led_lease_owner_nonzero(ctx->lease_owner) != 0u) {
            memcpy(owner, ctx->lease_owner, sizeof(owner));   /* 调用方给了稳定身份 */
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

    /* 5c. **主副分叉就地回归一致**（2026-11-13，维护者 派「修复能力零生产调用者」）------------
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

    /* 6. 元数据表：装载；空卷在读写挂载下建立。 */
    rc = stfs_meta_tables_load(ctx);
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
     *   · 视图挂载一律**只读**（快照是冻结视图；子卷根的回写本批未实现，
     *     详见 `stfs_meta_mount_view_route()` 的头注释）⇒ 对快照/子卷写必拒
     *     （`stfs_meta_write_allowed` 只看 `ctx->read_only`）；
     *   · 因此也不做 6b 的回收授权（那只对可写挂载有意义）。
     */
    if (opts->snapshot != 0u || opts->subvol != 0u) {
        if (opts->snapshot != 0u && opts->subvol != 0u) {
            (void)stfs_st_close(ctx->storage_handle);
            ctx->storage_handle = STFS_HANDLE_INVALID;
            ctx->magic = 0u;
            ctx->state = STFS_META_STATE_CLOSED;
            return STFS_ERR_INVALID_ARG;    /* 两个视图互斥：不猜调用方想要哪个 */
        }
        rc = stfs_meta_mount_view_route(ctx, opts->snapshot, opts->subvol);
        if (rc != STFS_OK) {
            led_open_fail(ctx);        /* REV:2026-12-02-2：失败不留租约/登记 */
            return rc;
        }
        read_only = 1u;
        ctx->read_only = 1u;
    }

    /*
     * 6b. 挂载期回收授权（配合 `cow.c` §3b 的回收日志）：判定"上一版被取代的表像"
     * 那一段本会话能否原地复用。必须在挂载时做：操作自己的分配（例如文件数据块、
     * v2 位置映射块）发生在提交之前；若等到提交时才现场判定，"同一会话刚分配到的
     * 活对象"与"上一会话留下的死区"都会报"已用"，无法区分（实测：4096 B 文件读回
     * MISMATCH，映射块被新表像覆盖）。挂载时本会话一个簇都还没分配 ⇒ 只有它的"已用"
     * 才算授权。本函数**只读**（不改位图、不分配、不释放）。
     * 只读挂载绝不做（只读不改任何状态，也不需要授权）。
     */
    if (read_only == 0u) {
        led_mount_reclaim_gate(ctx);
    }

    /* 7. 卷属性探测（挂载时探测，不是声明：INV-7）。 */
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    if (stfs_meta_boot_probe(ctx, &probe) == STFS_OK && probe.bootable != 0u) {
        ctx->ledger.vol_attrs |= STFS_VOLATTR_BOOTABLE;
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
    ctx->state = STFS_META_STATE_OPEN;
    ctx->mounted_at_seq = ctx->ledger.txn_id;
    led_fill_volume_info(ctx, out_info);
    *out_volume = (stfs_handle_t)(uintptr_t)ctx;
    return STFS_OK;
}

/*
 * 挂载入口（REV/2026-12-02-2）：可写在"版本/特性类"失败上**自动退成只读**，
 * 绝不因为"不够完美"把整卷拒掉（维护者总纲；盘上已经有真卷，拒=把用户数据锁死）。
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
        return STFS_OK;
    }
    if (ctx == NULL || opts == NULL || out_volume == NULL || out_info == NULL) {
        return rc;
    }
    if (rc != STFS_ERR_NOT_SUPPORTED && rc != STFS_ERR_VERSION_MISMATCH) {
        return rc;
    }
    if ((opts->flags & (uint64_t)STFS_MOUNT_READ_ONLY) != 0u) {
        return rc;   /* 本来就是只读请求 ⇒ "只读也失败"就是真失败，不再试第二次 */
    }
    ro = *opts;
    ro.flags = (opts->flags & ~(uint64_t)STFS_MOUNT_INIT_TABLES) |
               (uint64_t)STFS_MOUNT_READ_ONLY;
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
    return STFS_OK;
}

stfs_status_t stfs_meta_volume_close(stfs_handle_t volume)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rc = STFS_OK;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->txn.state == STFS_META_TXN_BEGUN) {
        /*
         * 有未提交事务时不得关闭：静默丢弃暂存内容会让调用方以为已提交。
         * 明确失败，由调用方决定 abort 还是 commit。
         */
        return STFS_ERR_TXN_CONFLICT;
    }
    /* 多进程 L2：先释放租约（在关存储层之前，因为释放要写盘），再关存储层。 */
    if (ctx->lease_held != 0u && ctx->storage_handle != STFS_HANDLE_INVALID) {
        stfs_status_t lrc = stfs_meta_lease_release(ctx);

        ctx->lease_held = 0u;
        if (lrc != STFS_OK && rc == STFS_OK) {
            rc = lrc;      /* 释放失败如实上浮（租约到期后仍可被抢，不静默） */
        }
    }
    if (ctx->storage_handle != STFS_HANDLE_INVALID) {
        rc = stfs_st_close(ctx->storage_handle);
        ctx->storage_handle = STFS_HANDLE_INVALID;
    }
    ctx->state = STFS_META_STATE_CLOSED;
    stfs_meta_txn_reg_detach(ctx);
    ctx->magic = 0u;
    return rc;
}

/*
 * ★ 位图可信度：**透传包 30 的判词**，不在本层重算（2026-11-11 设计裁定）。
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
    /* 每次读都问一次 30（"本次挂载之后位图还可信吗"是**实时**事实，不能缓存跨调用）。 */
    ctx->status.bitmap_trusted = led_bitmap_trusted(ctx);
    *out = ctx->status;
    out->struct_size = (uint32_t)sizeof(*out);
    out->allocated_clusters = ctx->stats.clusters_allocated;
    out->freed_clusters = ctx->stats.clusters_freed;
    out->orphan_clusters = ctx->stats.orphan_clusters;
    out->needs_recovery = (ctx->txn.state == STFS_META_TXN_UNCERTAIN) ? 1u : 0u;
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
         * ★ T6（2026-11-11 设计裁定）：坏道登记成功 ⇒ 向卷内事件队列**真投递**一条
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
 * 记一次"宽容跳过"（维护者 2026-11-11 裁定 A）。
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
/**
 * 一行主体引用的簇：对象本体（obj + dst）+ 文件对象的映射块/数据簇。
 *
 * `strict` 的含义：活行（state == ACTIVE）读不出来就是**卷坏了**，必须上行报错
 * （否则分配器会拿着不完整的占用集去发簇）；冻结视图里的行读不出来只跳过
 * （见 led_walk_frozen_root 的头注释）。
 */
static stfs_status_t led_walk_subject_row(stfs_meta_context_t *ctx, stfs_meta_walk_state_t *w,
                                          const stfs_meta_subject_entry_t *e,
                                          stfs_cluster_t obj_cluster, uint32_t obj_clusters,
                                          uint32_t strict)
{
    stfs_meta_object_head_t oh;
    const uint8_t *pl = NULL;
    stfs_meta_file_head_t fh;
    stfs_cluster_t first[STFS_META_FILE_MAP_MAX_CHAIN_RUNS];
    uint32_t len[STFS_META_FILE_MAP_MAX_CHAIN_RUNS];
    uint32_t nrun = 0u;
    uint32_t k;
    stfs_status_t rc;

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

        rc = stfs_meta_subject_read((stfs_handle_t)(uintptr_t)ctx, &e->subject, plv,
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
         * stfs_meta_subject_read() 的做法一致。 */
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
    if (!fh.first_blk) {
        return STFS_OK;
    }
    if (fh.map_version != STFS_META_FILE_MAP_VERSION_BLOCK || fh.map_blk == 0u) {
        return (strict != 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
    }
    memset(first, 0, sizeof(first));
    memset(len, 0, sizeof(len));
    rc = stfs_meta_file_map_load_cap((stfs_handle_t)(uintptr_t)ctx, fh.map_blk,
                                     (uint64_t)fh.block_count, first, len,
                                     STFS_META_FILE_MAP_MAX_CHAIN_RUNS, &nrun);
    if (rc != STFS_OK) {
        return (strict != 0u) ? rc : STFS_OK;
    }
    rc = stfs_meta_walk_emit(w, fh.map_blk, 1u, STFS_META_USED_FILE_MAP);
    if (rc != STFS_OK) {
        return rc;
    }
    for (k = 0u; k < nrun; k++) {
        rc = stfs_meta_walk_emit(w, first[k], len[k], STFS_META_USED_FILE_DATA);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    return STFS_OK;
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

            memcpy(&row, pl + sizeof(*th) + (size_t)i * sizeof(row), sizeof(row));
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

                    memcpy(&row, sh_pl + sizeof(*th) + (size_t)r * sizeof(row), sizeof(row));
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
stfs_status_t stfs_meta_alloc_walk_used(stfs_handle_t volume, stfs_meta_used_extent_fn fn, void *cookie, stfs_meta_used_extent_stats_t *out) {
 stfs_meta_context_t *ctx=stfs_meta_ctx_of(volume); stfs_meta_walk_state_t w; uint64_t end,log; uint32_t i,s; stfs_status_t rc;
    if (!ctx) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (!fn || !out) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size && out->struct_size < sizeof(*out)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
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
 rc=stfs_meta_walk_emit(&w,ctx->ledger.subject_table_cluster,ctx->ledger.subject_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc; rc=stfs_meta_walk_emit(&w,ctx->ledger.snapshot_table_cluster,ctx->ledger.snapshot_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc; rc=stfs_meta_walk_emit(&w,ctx->ledger.subvol_table_cluster,ctx->ledger.subvol_table_clusters,STFS_META_USED_TABLE_ROOT);if(rc!=STFS_OK)return rc;
 for(s=0;s<ctx->subject_chain.shard_count;s++){rc=stfs_meta_walk_emit(&w,ctx->subject_chain.slots[s].cluster,1,STFS_META_USED_TABLE_SHARD);if(rc!=STFS_OK)return rc;} if(ctx->snapshot_table.head.count>STFS_META_SNAPSHOT_CAPACITY||ctx->subvol_table.head.count>STFS_META_SUBVOL_CAPACITY)STFS_RET_CORRUPT();
 /* ★ 冻结视图必须走进去（只报根簇是 P0 的根因）：分片 + 只被该视图引用的旧对象。 */
 for(i=0;i<ctx->snapshot_table.head.count;i++){const stfs_meta_snapshot_entry_t *snap=&ctx->snapshot_table.entries[i];if(!snap->active||!snap->root_clusters)continue;rc=led_walk_frozen_root(ctx,&w,snap->root_cluster,snap->root_clusters,STFS_META_USED_SNAPSHOT_ROOT);if(rc!=STFS_OK)return rc;}
 for(i=0;i<ctx->subvol_table.head.count;i++){const stfs_meta_subvol_entry_t *sv=&ctx->subvol_table.entries[i];if(!sv->active||!sv->root_clusters)continue;rc=led_walk_frozen_root(ctx,&w,sv->root_cluster,sv->root_clusters,STFS_META_USED_SUBVOL_ROOT);if(rc!=STFS_OK)return rc;}
 for(i=0;i<ctx->subject_table.head.count;i++){const stfs_meta_subject_entry_t *e=&ctx->subject_table.entries[i];rc=led_walk_subject_row(ctx,&w,e,e->obj_cluster,e->obj_clusters,(e->state==0u)?1u:0u);if(rc!=STFS_OK)return rc;}
 return STFS_OK;
}

/* ==========================================================================
 * 分页续扫（`stfs_meta_alloc_walk_paged`）—— 维护者 2026-11-11 裁定：选项 1（不透明令牌）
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
    case 1u: return (ix < 3u) ? 1u : 0u;
    case 2u: return (ix < ctx->subject_chain.shard_count) ? 1u : 0u;
    case 3u: return (ix < ctx->snapshot_table.head.count) ? 1u : 0u;
    case 4u: return (ix < ctx->subvol_table.head.count) ? 1u : 0u;
    case 5u: return (ix < ctx->subject_table.head.count) ? 1u : 0u;
    default: return 0u;
    }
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
        return stfs_meta_walk_emit(w, ctx->ledger.subvol_table_cluster,
                                   ctx->ledger.subvol_table_clusters,
                                   STFS_META_USED_TABLE_ROOT);
    }
    case 2u:
        return stfs_meta_walk_emit(w, ctx->subject_chain.slots[ix].cluster, 1u,
                                   STFS_META_USED_TABLE_SHARD);
    case 3u: {
        const stfs_meta_snapshot_entry_t *snap = &ctx->snapshot_table.entries[ix];

        if (snap->active == 0u || snap->root_clusters == 0u) {
            return STFS_OK;              /* 非活动条目：一项，发 0 条（不是跳过：没有引用） */
        }
        return led_walk_frozen_root(ctx, w, snap->root_cluster, snap->root_clusters,
                                    STFS_META_USED_SNAPSHOT_ROOT);
    }
    case 4u: {
        const stfs_meta_subvol_entry_t *sv = &ctx->subvol_table.entries[ix];

        if (sv->active == 0u || sv->root_clusters == 0u) {
            return STFS_OK;
        }
        return led_walk_frozen_root(ctx, w, sv->root_cluster, sv->root_clusters,
                                    STFS_META_USED_SUBVOL_ROOT);
    }
    case 5u: {
        const stfs_meta_subject_entry_t *e = &ctx->subject_table.entries[ix];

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
    if (ctx->snapshot_table.head.count > STFS_META_SNAPSHOT_CAPACITY ||
        ctx->subvol_table.head.count > STFS_META_SUBVOL_CAPACITY) {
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
         *    设计裁定（2026-11-12）：专用码 `STFS_ERR_VOLUME_LEASED` **打包进 v1.20.0**（与 A-5/A-6 一起抬一次 MINOR），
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
            qctx->last_progress = *out;
            qctx->last_progress.struct_size = (uint32_t)sizeof(qctx->last_progress);
            qctx->has_last_progress = 1u;
        }
    }
    out->cancellable  = 0u;
    out->cancelled    = 0u;
    out->done_items   = (rc == STFS_OK) ? 1ull : 0ull;
    out->total_items  = 1ull;
    out->eta_ns       = 0;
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
    if (ctx->has_last_progress != 0u && ctx->last_progress.opcode == opcode) {
        *out = ctx->last_progress;              /* 结构按值返回，尺寸由实现置好（记录里已含） */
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
