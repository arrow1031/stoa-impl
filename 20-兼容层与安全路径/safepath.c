/*
 * safepath.c — StFS 安全路径（L4）核心：七个入口 + 事件追加例外
 * ============================================================================
 *
 * 归属：开发包 `20-兼容层与安全路径`。规范来源：
 *   - stfs.h §11（stfs_safepath_v1_t 与 stfs_safe_* 结构体，C ABI 单一事实源）
 *   - 10-公共约定 §4 纪律一/二/三、§5 INV-1/2/3、§3 规范常量
 *   - 开发包 20「关键设计点」1~4
 *
 * 五条禁令的落法：
 *   - 零动态分配：所有缓冲区为调用方提供或栈上定长（512 B 扇区缓冲）；
 *     本文件不出现任何堆分配入口符号（CI 做符号表检查，AC-20.10）。
 *   - 零阻塞：每次介质访问都带硬性超时并交由设备后端执行；
 *     timeout_ms == 0 表示用 ctx->io_timeout_ms（默认 100ms），不是"不超时"。
 *   - 零递归：一切下探为迭代；每层下探前用 stfs_sp_check_depth 校验（≤16）。
 *   - 零断言：所有分支都有错误返回路径；无任何检查宏。
 *   - 零复杂状态机：每次调用独立，状态在调用方。唯一例外 event_append，
 *     且其全部"状态"都在盘上事件区里，内存侧同样每次调用独立。
 *
 * 扇区写入的两段式失败模型（本包最精细处，AC-20.3/4/5）：
 *   首次写失败 → out->quick_retry_done = 1（"声明重试"必须是返回值的一部分）
 *              → 执行一次最快最小重试（剥除一切可选环节，只做那一次扇区写）
 *                  ├─ 成功 → 登记 QUICK_RETRY_SUPPLEMENT_PENDING 高优先事件，
 *                            返回 STFS_ERR_SAFEPATH_QUICK_RETRY_DONE
 *                            （quick_retry_succeeded=1, supplement_registered=1；
 *                            非 OK 的原因见 README「裁定记录」R-1）
 *                  └─ 失败 → 终局错误（TIMEOUT / INTEGRITY_UNCERTAIN /
 *                            DEVICE_WRITE_PROTECTED / SAFEPATH_APPEND_UNCERTAIN）
 *   allow_quick_retry 由实现固定为 1：调用方传 0 不改变行为（不可关闭）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "safepath.h"
#include "stfs_disk_layout.h"

/*
 * memcpy/memset 的来源由 safepath.h 统一处理（freestanding 下无 <string.h>）。
 *
 * ⚠️ `<stddef.h>` 也必须分派：kbuild 传 `-nostdinc`，而 Ubuntu 的 `linux-headers-*` 树不补
 * `-isystem $(CC -print-file-name=include)` ⇒ `<stddef.h>` 直接 fatal error（T20 实测第一红点）。
 * 内核档取 `<linux/stddef.h>`（`offsetof` / `NULL`）；`size_t` 由 `safepath.h` →
 * `stfs.h` 的内核档经 `<linux/types.h>` 带进来。**与 safepath.h 的分派同一口径、三档互斥。**
 */
#if defined(__KERNEL__)
#  include <linux/stddef.h>
#else
#  include <stddef.h>
#endif

/* 单次扇区 I/O 的扇数上限：防止 count*512 溢出，也限定单调用工作量。 */
#define STFS_SP_MAX_SECTORS_PER_IO 65536u /* = 32 MiB */

/* 扇区字节数（LBA 口径）。
 * ★2026-12-16：改为**契约别名**（`stfs.h` 的 `STFS_SECTOR_BYTES`）。原先同一个格式事实
 *   在本包（这里的 512）、30 包（`STFS_ST_SECTOR_BYTES`）、Windows 驱动（`STFS_FS_SECTOR`）
 *   各写一份 —— 改口径要三处跟。唯一源收到契约，本宏保留以免动既有调用点。 */
#define STFS_SP_SECTOR_SIZE STFS_SECTOR_BYTES
STFS_STATIC_ASSERT(STFS_SP_SECTOR_SIZE == 512u, "FS 扇区必须恒为 512 B（契约事实，格式演进才动）");

/* 内核文件顺序读的块大小（迭代读，直接读进调用方缓冲，无中转缓冲）。 */
#define STFS_SP_KERNEL_CHUNK_SECTORS 128u /* = 64 KiB */

/* ------------------------------------------------------------------ */
/* 基础校验                                                            */
/* ------------------------------------------------------------------ */

static int stfs_sp_host_is_little_endian(void)
{
    /* 编译期常量折叠；盘上格式仅支持小端宿主。 */
    static const union stfs_sp_endian_probe {
        uint16_t u;
        uint8_t  b[2];
    } probe = { 1 };
    return probe.b[0] == 1;
}

static stfs_sp_device_t *stfs_sp_device_of(const stfs_safe_context_t *ctx)
{
    return (stfs_sp_device_t *)(uintptr_t)ctx->device;
}

static stfs_status_t stfs_sp_validate_ctx(const stfs_safe_context_t *ctx,
                                          stfs_sp_device_t **dev_out)
{
    stfs_sp_device_t *dev;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->struct_size != 0 && ctx->struct_size < sizeof(stfs_safe_context_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (ctx->device == STFS_HANDLE_INVALID) {
        return STFS_ERR_INVALID_ARG;
    }
    /* cluster_size / 512 的整倍关系在此先行校验（开发包 20「接口」节要求）。 */
    if (!STFS_CLUSTER_SIZE_VALID(ctx->cluster_size)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx->io_timeout_ms != STFS_SAFEPATH_IO_TIMEOUT_MS ||
        ctx->max_depth != STFS_SAFEPATH_MAX_DEPTH) {
        return STFS_ERR_INVALID_ARG;
    }
    dev = stfs_sp_device_of(ctx);
    /* B9 隐患④：绑定闸门（单一直源，含魔数）；判据顺序与历史返回值一致，只增不减。 */
    {
        stfs_status_t drc = stfs_sp_device_validate(dev);
        if (drc != STFS_OK) {
            return drc;
        }
    }
    if (dev_out != NULL) {
        *dev_out = dev;
    }
    return STFS_OK;
}

static stfs_status_t stfs_sp_validate_out(void *out, uint32_t declared, size_t need)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (declared != 0 && (size_t)declared < need) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* S2：可选设备能力 discard（不支持者**空操作**，行为与未接本能力时相同） */
/* ------------------------------------------------------------------ */

/*
 * B9 隐患④：绑定闸门（判据与理由见 safepath.h §1c）。
 *
 * 判据顺序**刻意**与历史行为逐字对齐（先 NULL 回调、再尺寸、再 flags），只在末尾
 * **追加**魔数/reserved2 两条 —— 既有负对照的返回值（INVALID_ARG / STRUCT_SIZE_INVALID）
 * 一个都没变，新增的拒绝只发生在"自述当前布局但魔数不符"这一类上。
 */
stfs_status_t stfs_sp_device_validate(const stfs_sp_device_t *dev)
{
    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (dev->read_sectors == NULL || dev->write_sectors == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (dev->struct_size != 0u && (size_t)dev->struct_size < sizeof(stfs_sp_device_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (dev->flags != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * 只在"自述尺寸已到当前布局"时才读尾部字段：旧尺寸（或未声明尺寸）描述符的
     * 内存到不了 magic 的偏移，读它就是越界读 —— 那种情况交给上面的尺寸闸门。
     */
    if ((size_t)dev->struct_size >= sizeof(stfs_sp_device_t)) {
        if (dev->magic != STFS_SP_DEVICE_MAGIC) {
            return STFS_ERR_INVALID_ARG;
        }
        if (dev->reserved2 != 0u) {
            return STFS_ERR_INVALID_ARG;
        }
    }
    return STFS_OK;
}

int stfs_sp_device_can_discard(const stfs_sp_device_t *dev)
{
    if (dev == NULL || dev->discard_sectors == NULL) {
        return 0;
    }
    /*
     * struct_size 闸门有两层作用：① 不接受"没声明尺寸"的半成品描述符；
     * ② 保证读 caps 这个尾部字段时该字段确实存在（旧尺寸结构体在
     *    safepath.c 的校验处就已经被拒，这里只是不让旁路调用踩到它）。
     */
    if (dev->struct_size < sizeof(stfs_sp_device_t)) {
        return 0;
    }
    /*
     * B9 隐患④：能力判定也要过绑定闸门 —— 一个"看起来有能力"但魔数不符的描述符
     * （宿主把别的内存当设备交上来）必须在**下发 discard 之前**被判为"无能力"，
     * 否则这次回调就跳到非函数指针地址上去了。本判据只能把 1 变 0，绝不会把 0 变 1。
     */
    if (stfs_sp_device_validate(dev) != STFS_OK) {
        return 0;
    }
    /* 能力位与回调**同时**成立才算支持——一个未 memset 的指针不足为凭。 */
    return ((dev->caps & STFS_SP_DEV_CAP_DISCARD) != 0u) ? 1 : 0;
}

/**
 * 范围是否落在 [0, cap) 内（S2 的 discard 用）。
 *
 * **为什么不就地写一条与读写路径同样的 `if (lba >= cap || ...)`**：
 * `20-兼容层与安全路径/mutate.py` 的注入锚点按"文件里第一次出现"命中，
 * 若本函数写成一模一样的文本，那条"可越界读写设备"的变异就会改到这里、
 * 而读写路径的越界判据毫发无伤 ⇒ 用例**抓不到**那个缺陷（本批实测踩到过，
 * 变异从 4/4 掉到 3/4）。抽成一个有名函数既避开文本撞车，也让判据只有一处。
 */
static int stfs_sp_range_within(uint64_t lba, uint64_t count, uint64_t cap)
{
    if (cap == 0u || lba >= cap) {
        return 0;
    }
    return (count <= cap - lba) ? 1 : 0;
}

/**
 * 内部分块实现：`sectors` 用 64 位，因为整卷（2 TiB = 2^32 个 512 B 扇区）会
 * 越过 `uint32_t`；单次下发的上限沿用本包既有常量（32 MiB），与读写路径同口径。
 */
static stfs_status_t stfs_sp_discard_range64(stfs_sp_device_t *dev, uint64_t lba,
                                             uint64_t sectors, uint32_t timeout_ms,
                                             stfs_sp_discard_result_t *out)
{
    uint64_t done = 0;
    uint64_t remaining = sectors;

    while (remaining != 0u) {
        uint32_t chunk = (remaining > (uint64_t)STFS_SP_MAX_SECTORS_PER_IO)
                             ? STFS_SP_MAX_SECTORS_PER_IO
                             : (uint32_t)remaining;
        stfs_status_t rc = dev->discard_sectors(dev, lba + done, chunk, timeout_ms);

        if (rc == STFS_ERR_NOT_SUPPORTED) {
            /*
             * 设备在下发时才自述"我不会" ⇒ 按**空操作**收尾，不报错中断。
             * 已经发出去的部分如实回报（不谎称"全丢了"或"一个没丢"）。
             */
            out->supported = (out->ranges > 0u) ? 1u : 0u;
            out->sectors_discarded = done;
            return STFS_OK;
        }
        if (rc != STFS_OK) {
            out->supported = 1u;
            out->sectors_discarded = done; /* 错误路径也给出"丢到哪儿为止" */
            return rc;
        }
        done += (uint64_t)chunk;
        remaining -= (uint64_t)chunk;
        out->ranges++;
    }
    out->supported = 1u;
    out->sectors_discarded = done;
    return STFS_OK;
}

stfs_status_t stfs_sp_device_discard(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                     uint32_t timeout_ms, stfs_sp_discard_result_t *out)
{
    stfs_status_t rc;
    uint64_t cap = 0;

    if (dev == NULL || out == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_sp_validate_out(out, out->struct_size, sizeof(*out));
    if (rc != STFS_OK) {
        return rc;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    if (!stfs_sp_device_can_discard(dev)) {
        return STFS_OK; /* 空操作：supported == 0、sectors_discarded == 0、零 I/O */
    }
    /* 容量闸门：容量读不到就**不猜**（与 offset 包装层同一纪律）。 */
    if (dev->capacity_sectors == NULL ||
        dev->capacity_sectors(dev, &cap) != STFS_OK || cap == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (stfs_sp_range_within(lba, (uint64_t)count, cap) == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    return stfs_sp_discard_range64(dev, lba, (uint64_t)count, timeout_ms, out);
}

stfs_status_t stfs_sp_device_discard_whole(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                           stfs_sp_discard_result_t *out)
{
    stfs_status_t rc;
    uint64_t cap = 0;

    if (dev == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_sp_validate_out(out, out->struct_size, sizeof(*out));
    if (rc != STFS_OK) {
        return rc;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);

    if (!stfs_sp_device_can_discard(dev)) {
        return STFS_OK; /* 空操作 */
    }
    if (dev->capacity_sectors == NULL ||
        dev->capacity_sectors(dev, &cap) != STFS_OK || cap == 0u) {
        return STFS_ERR_NOT_SUPPORTED; /* 容量不可知 ⇒ 拒绝而不是猜一个范围 */
    }
    return stfs_sp_discard_range64(dev, 0u, cap, timeout_ms, out);
}

static uint32_t stfs_sp_effective_timeout(const stfs_safe_context_t *ctx,
                                          const stfs_safe_sector_options_t *opts)
{
    /* timeout_ms == 0 表示用默认值，不是"不超时"（开发包 20 常见坑 7）。 */
    if (opts != NULL && opts->timeout_ms != 0) {
        return opts->timeout_ms;
    }
    return ctx->io_timeout_ms;
}

static stfs_status_t stfs_sp_check_range(stfs_sp_device_t *dev,
                                         uint64_t lba, uint32_t count)
{
    uint64_t cap = 0;
    stfs_status_t rc;

    if (dev->capacity_sectors == NULL) {
        return STFS_OK; /* 无容量探测能力：范围交由后端与上层把关 */
    }
    rc = dev->capacity_sectors(dev, &cap);
    if (rc != STFS_OK) {
        return rc;
    }
    if (lba >= cap || (uint64_t)count > cap - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

/* 读/写入口共用的校验与公共准备（顺序与返回码属契约：ctx → opts 形状/count →
 * struct_size → out → 范围 → count/timeout/memset(out)）。一份实现，读/写不会漂。
 * 成功时回填 dev / count / timeout 三个出参，并已把 out 清零。 */
static stfs_status_t stfs_sp_io_prologue(const stfs_safe_context_t *ctx,
                                          const stfs_safe_sector_options_t *opts,
                                          stfs_safe_io_result_t *out,
                                          stfs_sp_device_t **out_dev,
                                          uint32_t *out_count, uint32_t *out_timeout)
{
    stfs_sp_device_t *dev = NULL;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    if (opts == NULL || opts->buf == NULL || opts->count == 0 ||
        opts->count > STFS_SP_MAX_SECTORS_PER_IO) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != 0 && opts->struct_size < sizeof(stfs_safe_sector_options_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    rc = stfs_sp_validate_out(out, out != NULL ? out->struct_size : 0,
                              sizeof(stfs_safe_io_result_t));
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_check_range(dev, opts->lba, opts->count);
    if (rc != STFS_OK) {
        return rc;
    }
    *out_dev = dev;
    *out_count = opts->count;
    *out_timeout = stfs_sp_effective_timeout(ctx, opts);
    memset(out, 0, sizeof(*out));
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 扇区读（AC-20.1 / AC-20.2）                                         */
/* ------------------------------------------------------------------ */

static stfs_status_t stfs_sp_op_sector_read(const stfs_safe_context_t *ctx,
                                            const stfs_safe_sector_options_t *opts,
                                            stfs_safe_io_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    uint32_t count = 0, timeout = 0, done = 0, timed_out = 0;
    stfs_status_t rc;

    rc = stfs_sp_io_prologue(ctx, opts, out, &dev, &count, &timeout);
    if (rc != STFS_OK) {
        return rc;
    }

    rc = dev->read_sectors(dev, opts->lba, count, opts->buf, timeout, &done, &timed_out);
    if (rc == STFS_OK && done != count) {
        rc = STFS_ERR_CORRUPT; /* 后端违约：声称成功但扇数不符 */
    }
    out->sectors_done = done;
    out->timed_out = timed_out;
    if (rc == STFS_OK) {
        return STFS_OK;
    }
    if (timed_out != 0) {
        return STFS_ERR_TIMEOUT; /* 读无快速重试（禁令：仅写入有一次） */
    }
    return rc;
}

/* ------------------------------------------------------------------ */
/* 事件追加（安全路径唯一"有状态"例外，显式列出）                       */
/* ------------------------------------------------------------------ */

/* 判定槽位：kind != 0 且 CRC 通过 = 占用；其余（空/损坏）= 可覆盖。 */
static int stfs_sp_event_slot_occupied(const uint8_t *sec)
{
    uint32_t kind, crc_stored, crc_calc;

    memcpy(&kind, sec + offsetof(stfs_disk_event_record_t, kind), sizeof(kind));
    if (kind == 0) {
        return 0;
    }
    memcpy(&crc_stored, sec + offsetof(stfs_disk_event_record_t, crc32c),
           sizeof(crc_stored));
    crc_calc = stfs_sp_crc32c(sec, offsetof(stfs_disk_event_record_t, crc32c));
    return crc_stored == crc_calc ? 1 : 0;
}

static stfs_status_t stfs_sp_event_append(const stfs_safe_context_t *ctx,
                                          const stfs_safe_event_append_options_t *opts,
                                          stfs_safe_event_append_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    stfs_disk_event_record_t rec;
    stfs_status_t rc;
    uint32_t timeout, done, timed_out;
    uint64_t slot_lba;
    uint32_t i, slot;
    uint32_t borrowed;
    uint32_t region_lba, region_sectors;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    if (opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size != 0 && opts->struct_size < sizeof(stfs_safe_event_append_options_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    rc = stfs_sp_validate_out(out, out != NULL ? out->struct_size : 0,
                              sizeof(stfs_safe_event_append_result_t));
    if (rc != STFS_OK) {
        return rc;
    }
    /* vtable 约定：安全路径只登记高优先事件（kind 低位为 1）。
     * 低优先事件的排队与调度属上层策略，进入 L4 即返回 FORBIDDEN（INV-1）。 */
    if (opts->kind == 0 || !STFS_EVENT_IS_HIGH_PRIORITY(opts->kind)) {
        return STFS_ERR_SAFEPATH_FORBIDDEN;
    }
    if (opts->length > 0xFFFFFFFFu) {
        return STFS_ERR_INVALID_ARG; /* 落盘记录的 length 为 u32；更大范围以 subject.a/b 表达 */
    }
    rc = stfs_sp_check_depth(ctx, 1);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 畸形卷（小到容不下事件区）应报确定性入参错误，而不是让后端读失败掩盖成 CORRUPT */
    if (dev->capacity_sectors != NULL) {
        uint64_t cap = 0;
        const uint64_t event_end = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
                                   STFS_LAYOUT_EVENT_BORROW_SECTORS;
        rc = dev->capacity_sectors(dev, &cap);
        if (rc != STFS_OK) {
            return rc;
        }
        if (cap < event_end) {
            return STFS_ERR_INVALID_ARG;
        }
    }

    /* 顺序扫描事件区找第一个可写槽（空或已损坏）。迭代、有界（256+64 扇区）。 */
    timeout = ctx->io_timeout_ms;
    for (borrowed = 0; borrowed < 2; borrowed++) {
        region_lba = borrowed ? STFS_LAYOUT_EVENT_BORROW_LBA : STFS_LAYOUT_EVENT_LOG_LBA;
        region_sectors = borrowed ? STFS_LAYOUT_EVENT_BORROW_SECTORS
                                  : STFS_LAYOUT_EVENT_LOG_SECTORS;
        for (i = 0; i < region_sectors; i++) {
            done = 0;
            timed_out = 0;
            rc = dev->read_sectors(dev, (uint64_t)(region_lba + i), 1, sec, timeout,
                                   &done, &timed_out);
            if (rc != STFS_OK) {
                /* 扫描失败：尚未写入任何数据，调用方可以重试整个追加。 */
                return timed_out ? STFS_ERR_TIMEOUT : rc;
            }
            if (done != 1u) {
                /* 后端违约（报成功却没读满 1 个扇区）：`sec` 内容不可信，**绝不拿它判槽位**。
                 * 与读路径同一口径（`stfs_sp_op_sector_read` 检查 `done != count`）。
                 * 来源：整体化代码审计发现（`交接报告/代码审计-2026-09-26.md` #2）。 */
                return STFS_ERR_CORRUPT;
            }
            if (!stfs_sp_event_slot_occupied(sec)) {
                slot = i;
                slot_lba = (uint64_t)(region_lba + i);
                goto found;
            }
        }
    }
    /* 事件区（含借用的紧急空间）满：终局（AC-20.8 的补全分支）。 */
    return STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED;

found:
    memset(&rec, 0, sizeof(rec));
    rec.kind = opts->kind;
    rec.subject = opts->subject;
    rec.offset = opts->offset;
    rec.length = (uint32_t)opts->length;
    rec.crc32c = stfs_sp_crc32c((const uint8_t *)&rec,
                                offsetof(stfs_disk_event_record_t, crc32c));

    memset(sec, 0, sizeof(sec));
    memcpy(sec, &rec, sizeof(rec)); /* 记录独占一扇区：追加 = 单扇区写 */

    done = 0;
    timed_out = 0;
    rc = dev->write_sectors(dev, slot_lba, 1, sec, timeout, &done, &timed_out);
    if (rc != STFS_OK || done != 1) {
        /* 追加失败：数据可能已写入但完整性不确定。终局、不可重试——
         * 重试会制造第二次不确定（纪律一）。绝不静默丢弃高优先事件。 */
        return STFS_ERR_SAFEPATH_APPEND_UNCERTAIN;
    }

    out->borrowed_emergency = borrowed; /* AC-20.8：借用紧急空间必须可见 */
    out->seq = (uint64_t)slot + (borrowed ? (uint64_t)STFS_LAYOUT_EVENT_LOG_SECTORS : 0);
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 盘上事件日志：读 / 消费 / 容量（加性，2026-11-11；契约见 safepath.h §3b） */
/* ------------------------------------------------------------------ */

/** 槽号 → 盘上扇区 LBA；顺带回报是否落在借用区（同一换算只有一个实现点）。 */
static uint64_t stfs_sp_event_slot_lba(uint32_t slot, uint32_t *out_borrowed)
{
    if (slot < (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS) {
        if (out_borrowed != NULL) {
            *out_borrowed = 0u;
        }
        return (uint64_t)STFS_LAYOUT_EVENT_LOG_LBA + (uint64_t)slot;
    }
    if (out_borrowed != NULL) {
        *out_borrowed = 1u;
    }
    return (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
           (uint64_t)(slot - (uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS);
}

/** 该扇区是否"被占用"（`kind != 0`）：只判空/非空，**不校验 CRC**（容量统计要分开数撕裂）。 */
static int stfs_sp_event_slot_kind_nonzero(const uint8_t *sec)
{
    uint32_t kind;

    memcpy(&kind, sec + offsetof(stfs_disk_event_record_t, kind), sizeof(kind));
    return kind != 0u;
}

stfs_status_t stfs_sp_event_scan(const stfs_safe_context_t *ctx, uint32_t from_slot,
                                 uint32_t max, stfs_sp_event_view_t *out,
                                 uint32_t *out_count)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    uint32_t total = STFS_SP_EVENT_SLOT_TOTAL;
    uint32_t slot;
    uint32_t n = 0u;
    uint32_t done, timed_out;
    stfs_status_t rc;

    if (out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_count = 0u;
    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out == NULL || max == 0u || from_slot >= total) {
        return STFS_ERR_INVALID_ARG;
    }
    if (max > total - from_slot) {
        max = total - from_slot; /* 有界：绝不多读一个槽 */
    }

    for (slot = from_slot; slot < total && n < max; slot++) {
        uint32_t borrowed = 0u;
        uint64_t lba = stfs_sp_event_slot_lba(slot, &borrowed);

        done = 0u;
        timed_out = 0u;
        rc = dev->read_sectors(dev, lba, 1u, sec, ctx->io_timeout_ms, &done, &timed_out);
        if (rc != STFS_OK) {
            /* 扫描失败：已填的条目仍然有效（*out_count 如实回报），错误上浮。 */
            *out_count = n;
            return timed_out ? STFS_ERR_TIMEOUT : rc;
        }
        if (done != 1u) {
            *out_count = n;
            return STFS_ERR_CORRUPT; /* 后端违约：内容不可信，绝不拿它当记录 */
        }
        /* 空槽与 CRC 不符的槽都**不返回**：后者按布局定义可被 append 覆盖。 */
        if (!stfs_sp_event_slot_occupied(sec)) {
            continue;
        }
        memset(&out[n], 0, sizeof(out[n]));
        out[n].struct_size = (uint32_t)sizeof(stfs_sp_event_view_t);
        out[n].slot = slot;
        out[n].borrowed = borrowed;
        memcpy(&out[n].record, sec, sizeof(out[n].record));
        n++;
    }
    *out_count = n;
    return STFS_OK;
}

stfs_status_t stfs_sp_event_consume(const stfs_safe_context_t *ctx, uint32_t slot)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    uint64_t lba;
    uint32_t done, timed_out;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    if (slot >= STFS_SP_EVENT_SLOT_TOTAL) {
        return STFS_ERR_INVALID_ARG;
    }
    lba = stfs_sp_event_slot_lba(slot, NULL);

    /* 先读一遍：已是空槽 ⇒ 直接 OK（**幂等**：重复 consume 必须安全，
     * 这是 O1「至少一次」语义成立的前提）。 */
    done = 0u;
    timed_out = 0u;
    rc = dev->read_sectors(dev, lba, 1u, sec, ctx->io_timeout_ms, &done, &timed_out);
    if (rc != STFS_OK) {
        return timed_out ? STFS_ERR_TIMEOUT : rc;
    }
    if (done != 1u) {
        return STFS_ERR_CORRUPT;
    }
    if (!stfs_sp_event_slot_kind_nonzero(sec)) {
        return STFS_OK; /* 已经空了（或从未写过） */
    }

    /* 清槽：写一整扇区 0（kind = 0 = 空槽）。单扇区写 ⇒ 撕裂只影响本条：
     * 结果要么是旧记录（下次重放）、要么是空槽（已消费），两者对排空器都安全。 */
    memset(sec, 0, sizeof(sec));
    done = 0u;
    timed_out = 0u;
    rc = dev->write_sectors(dev, lba, 1u, sec, ctx->io_timeout_ms, &done, &timed_out);
    if (rc != STFS_OK || done != 1u) {
        /* 不清除就不算 ack：返回"追加不确定"同一档错误，调用方须重扫确认。
         * 与数据写不同，本操作**允许重试**（清槽是幂等的）。 */
        return STFS_ERR_SAFEPATH_APPEND_UNCERTAIN;
    }
    return STFS_OK;
}

stfs_status_t stfs_sp_event_capacity(const stfs_safe_context_t *ctx,
                                     stfs_sp_event_capacity_t *out)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    uint32_t total = STFS_SP_EVENT_SLOT_TOTAL;
    uint32_t slot;
    uint32_t done, timed_out;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size < sizeof(stfs_sp_event_capacity_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->total = total;

    for (slot = 0u; slot < total; slot++) {
        uint32_t borrowed = 0u;
        uint64_t lba = stfs_sp_event_slot_lba(slot, &borrowed);

        done = 0u;
        timed_out = 0u;
        rc = dev->read_sectors(dev, lba, 1u, sec, ctx->io_timeout_ms, &done, &timed_out);
        if (rc != STFS_OK) {
            return timed_out ? STFS_ERR_TIMEOUT : rc;
        }
        if (done != 1u) {
            return STFS_ERR_CORRUPT;
        }
        if (!stfs_sp_event_slot_kind_nonzero(sec)) {
            continue; /* 空槽 */
        }
        if (stfs_sp_event_slot_occupied(sec)) {
            out->used++;
            if (borrowed != 0u) {
                out->borrowed_used++;
            }
        } else {
            /* kind != 0 但 CRC 不符：撕裂/损坏。按布局定义可被 append 覆盖 ⇒ **不算已用**，
             * 但必须如实计数（否则"看起来还有空位"与"实际会覆盖一条撕裂记录"分不清）。 */
            out->corrupted++;
        }
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 扇区写：两段式失败模型（AC-20.3 / AC-20.4 / AC-20.5）                */
/* ------------------------------------------------------------------ */

static stfs_status_t stfs_sp_terminal_write_error(stfs_status_t backend_rc,
                                                  uint32_t timed_out)
{
    if (timed_out != 0) {
        return STFS_ERR_TIMEOUT; /* 数据未写入一类（纪律一） */
    }
    if (backend_rc == STFS_ERR_DEVICE_WRITE_PROTECTED ||
        backend_rc == STFS_ERR_ACCESS_DENIED ||
        backend_rc == STFS_ERR_READ_ONLY) {
        return STFS_ERR_DEVICE_WRITE_PROTECTED;
    }
    /*
     * 确定性入参/能力错误原样透传：这类失败与介质状态无关（如 4Kn 媒体的
     * 未对齐写、不支持的块大小），"写未发生"是确定的，不该伪装成
     * INTEGRITY_UNCERTAIN——那会让调用方误判"可能已写入"。
     */
    if (backend_rc == STFS_ERR_INVALID_ARG || backend_rc == STFS_ERR_ALIGN_INVALID ||
        backend_rc == STFS_ERR_BUFFER_TOO_SMALL || backend_rc == STFS_ERR_NOT_SUPPORTED ||
        backend_rc == STFS_ERR_PATH_TOO_LONG || backend_rc == STFS_ERR_CORRUPT ||
        backend_rc == STFS_ERR_INTEGRITY_UNCERTAIN) {
        return backend_rc;
    }
    /* 其余失败一律保守映射：数据可能已写入一半、完整性不确定（纪律一）。 */
    return STFS_ERR_INTEGRITY_UNCERTAIN;
}

static stfs_status_t stfs_sp_op_sector_write(const stfs_safe_context_t *ctx,
                                             const stfs_safe_sector_options_t *opts,
                                             stfs_safe_io_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    uint32_t count = 0, timeout = 0, done = 0, timed_out = 0;
    stfs_status_t rc;

    rc = stfs_sp_io_prologue(ctx, opts, out, &dev, &count, &timeout);
    if (rc != STFS_OK) {
        return rc;
    }

    /* 首次写入。 */
    rc = dev->write_sectors(dev, opts->lba, count, opts->buf, timeout, &done, &timed_out);
    if (rc == STFS_OK && done != count) {
        rc = STFS_ERR_CORRUPT; /* 后端违约 */
    }
    if (rc == STFS_OK) {
        out->sectors_done = count;
        return STFS_OK;
    }
    out->sectors_done = done;
    out->timed_out = timed_out;
    out->quick_retry_done = 1; /* "声明重试"必须是返回值的一部分，不能只写日志 */

    /* 一次最快最小重试：无分配、无日志、无状态机，只做那一次扇区写。
     * 仅此一次：第二次失败即终局（调用方观察到恰好 2 次后端写调用）。 */
    done = 0;
    timed_out = 0;
    rc = dev->write_sectors(dev, opts->lba, count, opts->buf, timeout, &done, &timed_out);
    if (rc == STFS_OK && done != count) {
        rc = STFS_ERR_CORRUPT;
    }
    if (rc == STFS_OK) {
        stfs_safe_event_append_options_t ev;
        stfs_safe_event_append_result_t ev_out;

        out->sectors_done = count;
        out->timed_out = 0;
        out->quick_retry_succeeded = 1;

        /* 补充工作登记为高优先事件：若由上层登记，存在"重试成功→上层登记前
         * 断电"窗口，事实会永久丢失——这正是数据完整性缺口。 */
        memset(&ev, 0, sizeof(ev));
        ev.struct_size = (uint32_t)sizeof(ev);
        ev.kind = (uint32_t)STFS_EVENT_QUICK_RETRY_SUPPLEMENT_PENDING;
        ev.subject.kind = (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
        ev.subject.a = opts->lba;        /* v1 约定：受影响位置 */
        ev.subject.b = (uint64_t)count;  /* v1 约定：受影响扇数 */
        ev.subject.gen = 1;              /* 0 为非法世代号 */
        ev.offset = opts->lba * (uint64_t)STFS_SP_SECTOR_SIZE;
        ev.length = (uint64_t)count * (uint64_t)STFS_SP_SECTOR_SIZE;
        ev.occurred_ns = 0; /* v1 落盘记录不含时间戳，排空时由上层重新计时 */

        memset(&ev_out, 0, sizeof(ev_out));
        rc = stfs_sp_event_append(ctx, &ev, &ev_out);
        if (rc == STFS_OK) {
            out->supplement_registered = 1;
            return STFS_ERR_SAFEPATH_QUICK_RETRY_DONE; /* 非终局（见 README R-1） */
        }
        /* 事件登记失败（EXHAUSTED / APPEND_UNCERTAIN）：写已成功但补充未登记。
         * 事实链完整保留在 out 各字段中，返回终局事件错误。 */
        out->supplement_registered = 0;
        return rc;
    }

    /* 快速重试失败：终局，不再重试。 */
    out->quick_retry_succeeded = 0;
    out->supplement_registered = 0;
    out->sectors_done = done;
    out->timed_out = timed_out;
    return stfs_sp_terminal_write_error(rc, timed_out);
}

/* ------------------------------------------------------------------ */
/* CRC32C 校验入口                                                     */
/* ------------------------------------------------------------------ */

static int stfs_sp_op_verify_crc32c(const uint8_t *buf, size_t len, uint32_t expected)
{
    return stfs_sp_verify_crc32c(buf, len, expected);
}

/* ------------------------------------------------------------------ */
/* 总账解析（固定偏移 + 固定结构体 + 校验和；AC-20.7）                  */
/* ------------------------------------------------------------------ */

/*
 * 对齐约定：**由调用方的局部数组保证**（`STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE]`）。
 * 这里**不**给指针形参加 `STFS_ALIGN8`：GCC 13 对「指针形参携带对齐属性」直接报错
 * （Linux `-Werror` 会红），而本函数只把 `sec` 当**字节缓冲**用（交给 read_sectors /
 * memcpy / crc32c），不按 8 字节对齐做结构体成员访问 ⇒ 去掉属性**不改变任何运行期契约**。
 */
static stfs_status_t stfs_sp_read_one(stfs_sp_device_t *dev, uint64_t lba,
                                      uint32_t timeout, uint8_t *sec)
{
    uint32_t done = 0, timed_out = 0;
    stfs_status_t rc = dev->read_sectors(dev, lba, 1, sec, timeout, &done, &timed_out);
    if (rc == STFS_OK && done != 1) {
        rc = STFS_ERR_CORRUPT;
    }
    if (rc != STFS_OK && timed_out != 0) {
        return STFS_ERR_TIMEOUT;
    }
    return rc;
}

static stfs_status_t stfs_sp_ledger_from_sector(const uint8_t *sec,
                                                stfs_safe_ledger_result_t *out,
                                                uint32_t from_secondary)
{
    stfs_disk_ledger_t led;

    memcpy(&led, sec, sizeof(led));
    if (led.magic != STFS_LEDGER_MAGIC) {
        return STFS_ERR_CORRUPT;
    }
    /*
     * 旧卷不保留判别（人类口令，2026-10-05）：**单一格式、无兼容层** ⇒ 此处**不按宽度分叉**，
     * 不为旧格式保留任何判别路径（§H.2 删除优先、不留双路径/垫片）。任何非本版记录一律
     * 走既有的魔数/CRC 判定即可；不得在此加回「旧宽度 ⇒ NOT_SUPPORTED」之类的分叉。
     */
    if (led.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_ledger_t, crc32c))) {
        return STFS_ERR_CORRUPT;
    }

    /*
     * ★2026-12-16（task-189 P1，Lead 二次裁定：**以 40 的既有判据为准**）：
     *   这段**不做宽度/版本/次版本判别**，只拒一条「写侧垃圾」。
     *
     * 为什么不需要判别（三条，各自都有用例钉着）：
     *   ① 宽度不是版本号。`struct_size` 是盘上结构的**自述宽度**，而单一格式下
     *      「记录不是本版」已经由**魔数 + CRC（覆盖 [0,100)）** 判定完毕；再拿宽度去做
     *      等值判别，等于在 20 层长出第二个格式判据。40 的 B7 用例逐条钉的是这个口径：
     *      把宽度字段改成 88（CRC 重算、只错宽度）⇒ **包 20 的 L4 必须读 OK**（`test_main.c:923`
     *      「不按宽度分叉（无兼容分支）」），而「这份记录是坏的」由 **40 自己的副本读取**判
     *      （`:929` ⇒ `LEDGER_PRIMARY_CORRUPT`）。两层各管一段，不重叠。
     *   ② 版本更高 = **将来的卷**，不是坏盘。40 的 DEGRADE-3（`:17643`）要求这种卷**照样挂上**、
     *      只读 + `degrade_reason = 版本不认识`。本函数若先拒，40 连「挂上再降级」的机会都没有。
     *      （如实记录的那一半已经由出参承担：`out->version` 逐字回填盘上值。）
     *   ③ 次版本更高同理：40 只把 `format_minor < REVERSE_PTR`（**认识的旧档**）当拒的理由
     *      （`ledger.c:2631`），更高的次版本不归判死管。
     *
     * 唯一保留的拒绝：`reserved0 != 0`。它**不是**版本/宽度判别，而是「这一格布局要求恒 0、
     * 且落在 CRC 覆盖内」——CRC 都过了还非 0，只能是写侧写出了垃圾（本版唯一的写侧
     * `40/ledger.c::led_build_v1` 恒写 0）。码取 `CORRUPT`（本副本自身不可信 ⇒ 可降级副本）。
     */
    if (led.reserved0 != 0u) {
        return STFS_ERR_CORRUPT;
    }
    if (led.boot_entry_count > STFS_SAFE_BOOT_ENTRIES ||
        !STFS_CLUSTER_SIZE_VALID(led.cluster_size)) {
        return STFS_ERR_CORRUPT;
    }

    /*
     * 盘上自描述地址的**自洽校验**（v1.1.0 / §14.5(b) 的裁定落地）。
     *
     * 为什么在这里而不是"与容量推导比对"：本函数拿不到容量，而多取一次容量会改变设备调用
     * 次数（会动 AC-20.* 的可观测面）。故此处只做**不依赖容量**的自洽校验——
     *   · 副总账 LBA 必须落在对齐格点上（这正是 R1 公式的结构性质）；
     *   · 两个引导表地址必须非 0；
     *   · 副引导表地址必须等于"副总账 + 总账区扇区数"（R2）；
     *   · 副总账不存在时，副引导表也必须不存在（不许半自描述）。
     * "与容量推导一致"这一半在**合练**里机械断言（夹具已知容量，见 `verify/joint/` 的 J7）：
     * 同一磁盘格式版本内不一致即判损坏——布局演进必须走 `version`，不得静默漂移。
     */
    if ((led.secondary_lba != 0u &&
         (led.secondary_lba & ((uint64_t)STFS_LAYOUT_SECONDARY_ALIGN_SECTORS - 1u)) != 0u) ||
        led.boot_table_lba == 0u ||
        /* 副引导表与副总账**同生共死**：副总账不存在（`secondary_lba == 0`）时副引导表必须为 0；
         * 存在时必须等于推导地址。此前这里写成"backup == 0 即损坏"，于是 `secondary_lba == 0`
         * 反而**要求** backup != 0，与本节注释"副总账不存在时副引导表也必须不存在"自相矛盾。
         * 来源：整体化代码审计发现（`交接报告/代码审计-2026-09-26.md` #3），统筹修正。 */
        (led.secondary_lba == 0u
             ? led.boot_table_backup_lba != 0u
             : led.boot_table_backup_lba !=
                   stfs_layout_boot_table_backup_lba(led.secondary_lba)) ||
        led.boot_table_lba != (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA) {
        return STFS_ERR_CORRUPT; /* 自描述不一致：宁可判损坏，也不拿可疑地址去读写 */
    }

    out->version = led.version;
    out->cluster_size = led.cluster_size;
    out->boot_entry_count = led.boot_entry_count;
    out->txn_id = led.txn_id;
    out->checkpoint_cluster = led.checkpoint_cluster;
    out->crossfile_start_cluster = led.crossfile_start_cluster;
    out->crossfile_clusters = led.crossfile_clusters;
    out->root_log_cluster = led.root_log_cluster;
    out->from_secondary = from_secondary;
    out->journal_total_bytes = led.journal_total_bytes;
    /* v1.1.0 尾部追加：上报**盘上自描述**的副本地址（上层据此定位另一份副本/引导表，
     * 不必自己重算容量推导——那正是规则重复的来源）。 */
    out->secondary_lba = led.secondary_lba;
    out->boot_table_lba = led.boot_table_lba;
    out->boot_table_backup_lba = led.boot_table_backup_lba;
    return STFS_OK;
}

static stfs_status_t stfs_sp_op_ledger_parse(const stfs_safe_context_t *ctx,
                                             stfs_safe_ledger_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    uint64_t cap = 0, secondary_lba;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_validate_out(out, out != NULL ? out->struct_size : 0,
                              sizeof(stfs_safe_ledger_result_t));
    if (rc != STFS_OK) {
        return rc;
    }
    if (!stfs_sp_host_is_little_endian()) {
        return STFS_ERR_NOT_SUPPORTED; /* v1 磁盘格式为小端；不静默错读 */
    }
    memset(out, 0, sizeof(*out));

    /* 主总账：固定偏移（总账区首扇区）。 */
    rc = stfs_sp_read_one(dev, STFS_LAYOUT_LEDGER_PRIMARY_LBA, ctx->io_timeout_ms, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_ledger_from_sector(sec, out, 0);
    if (rc == STFS_OK) {
        return STFS_OK;
    }
    /*
     * B7：**版本/宽度判据（若出现）必须穿透副本降级** —— 它们描述的是**整卷**性质，不是
     * 「这一份副本坏了」。若把 `STFS_ERR_NOT_SUPPORTED` / `STFS_ERR_VERSION_MISMATCH` 也一律
     * 当成「主账不可信」去做副本降级，两本都会判同一个版本/宽度，终局落到
     * `STFS_ERR_LEDGER_SECONDARY_CORRUPT`：「盘是另一个版本」这条**可判定**的事实又被伪装成
     * 「两本总账都坏了」。故与包 40 `stfs_meta_ledger_read_copy` 同口径 —— 这一族**如实上报**，
     * 只有「本副本自身不可信」（CRC / 自描述不一致 / 读失败）才走副本降级。
     * ★2026-12-16（task-189 二次裁定）：`from_sector` 现在**不产生**这两个码（宽度/版本/次版本
     *   一律不做判别，见该函数里的说明）；这段保留是因为它是**契约层的分流规则**：将来真正
     *   出现「整卷不认识」的判据时，必须走这条路而不是被吞成副本损坏。`reserved0` 走 CORRUPT
     *   （本副本不可信）⇒ 照常降级，故它**不在**这条分流里。
     */
    if (rc == STFS_ERR_NOT_SUPPORTED || rc == STFS_ERR_VERSION_MISMATCH) {
        return rc;
    }

    /* 主总账损坏 → 副总账（分区中部，向下 1024 扇区对齐）。
     * 全程零分配、零扫描、无日志重放：纯固件环境可完成（关键设计点 3）。 */
    rc = stfs_sp_check_depth(ctx, 2);
    if (rc != STFS_OK) {
        return rc;
    }
    if (dev->capacity_sectors == NULL) {
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT; /* 无法定位副总账 */
    }
    rc = dev->capacity_sectors(dev, &cap);
    if (rc != STFS_OK) {
        return rc;
    }
    /* R1 的唯一实现点在 `stfs_disk_layout.h`（§14.4）；本处只调用 + 本层的错误映射。 */
    if (!stfs_layout_secondary_ledger_usable(cap)) {
        return STFS_ERR_LEDGER_PRIMARY_CORRUPT; /* 卷过小/布局非法，副总账无立足区 */
    }
    secondary_lba = stfs_layout_secondary_ledger_lba(cap);
    rc = stfs_sp_read_one(dev, secondary_lba, ctx->io_timeout_ms, sec);
    if (rc != STFS_OK) {
        return rc; /* 副总账读失败：其错误更具行动性 */
    }
    rc = stfs_sp_ledger_from_sector(sec, out, 1);
    if (rc != STFS_OK) {
        return STFS_ERR_LEDGER_SECONDARY_CORRUPT; /* 主、副皆不可信：终局 */
    }
    out->from_secondary = 1;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 引导文件表解析（固定偏移 + 固定结构体）                              */
/* ------------------------------------------------------------------ */

static stfs_status_t stfs_sp_boot_table_from_sector(const uint8_t *sec,
                                                    stfs_safe_boot_table_result_t *out,
                                                    uint32_t from_secondary)
{
    stfs_disk_boot_table_t bt;
    uint32_t i;

    memcpy(&bt, sec, sizeof(bt));
    if (bt.magic != STFS_BOOT_TABLE_MAGIC) {
        return STFS_ERR_CORRUPT;
    }
    if (bt.crc32c != stfs_sp_crc32c(sec, offsetof(stfs_disk_boot_table_t, crc32c))) {
        return STFS_ERR_CORRUPT;
    }
    if (bt.entry_count > STFS_SAFE_BOOT_ENTRIES) {
        return STFS_ERR_CORRUPT;
    }
    for (i = 0; i < 4u; i++) {
        const stfs_safe_boot_entry_t *e = &bt.entries[i];
        if (i >= bt.entry_count) {
            memset(&out->entries[i], 0, sizeof(out->entries[i]));
            out->entries[i].role = STFS_BOOT_ROLE_UNUSED;
            continue;
        }
        if (e->role > STFS_BOOT_ROLE_UNUSED || e->lba == 0 ||
            e->size_bytes == 0 || e->size_bytes > STFS_LAYOUT_KERNEL_MAX_BYTES ||
            e->lba > (UINT64_MAX >> 9)) {
            return STFS_ERR_CORRUPT;
        }
        out->entries[i] = *e;
    }
    out->entry_count = bt.entry_count;
    out->from_secondary = from_secondary;
    return STFS_OK;
}

static stfs_status_t stfs_sp_op_boot_table_parse(const stfs_safe_context_t *ctx,
                                                 stfs_safe_boot_table_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    STFS_ALIGN8 uint8_t sec[STFS_SP_SECTOR_SIZE];
    uint64_t cap = 0, backup_lba;
    const uint64_t borrow_end = (uint64_t)STFS_LAYOUT_EVENT_BORROW_LBA +
                                STFS_LAYOUT_EVENT_BORROW_SECTORS;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_validate_out(out, out != NULL ? out->struct_size : 0,
                              sizeof(stfs_safe_boot_table_result_t));
    if (rc != STFS_OK) {
        return rc;
    }
    if (!stfs_sp_host_is_little_endian()) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    memset(out, 0, sizeof(*out));

    /* 主引导文件表：固定偏移（主总账区后第一扇区）。 */
    rc = stfs_sp_read_one(dev, STFS_LAYOUT_BOOT_TABLE_LBA, ctx->io_timeout_ms, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    if (stfs_sp_boot_table_from_sector(sec, out, 0) == STFS_OK) {
        return STFS_OK;
    }

    /* 主表损坏 → 副本（副总账区后第一扇区，与副总账同源于"分区中部"）。 */
    rc = stfs_sp_check_depth(ctx, 2);
    if (rc != STFS_OK) {
        return rc;
    }
    if (dev->capacity_sectors == NULL) {
        return STFS_ERR_CORRUPT;
    }
    rc = dev->capacity_sectors(dev, &cap);
    if (rc != STFS_OK) {
        return rc;
    }
    /* R2 的唯一实现点同样在 `stfs_disk_layout.h`；下面的合法性判据**作用在副引导表地址上**
     * （与 R1 的判据不同址，故按 §4.3 影响面①原样保留，不替换成 usable()）。 */
    backup_lba = stfs_layout_boot_table_backup_lba(stfs_layout_secondary_ledger_lba(cap));
    if (cap < STFS_LAYOUT_MIN_PARTITION_SECTORS ||
        backup_lba <= borrow_end + STFS_LAYOUT_SECONDARY_GAP_SECTORS) {
        return STFS_ERR_CORRUPT;
    }
    rc = stfs_sp_read_one(dev, backup_lba, ctx->io_timeout_ms, sec);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_boot_table_from_sector(sec, out, 1);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 内核文件读取（顺序读 + 固定分块，直接进调用方缓冲）                  */
/* ------------------------------------------------------------------ */

static stfs_status_t stfs_sp_op_kernel_read(const stfs_safe_context_t *ctx,
                                            const stfs_safe_boot_entry_t *entry,
                                            uint8_t *buf, size_t buf_len,
                                            stfs_safe_io_result_t *out)
{
    stfs_sp_device_t *dev = NULL;
    uint64_t sectors, done_sectors = 0;
    uint32_t timeout;
    stfs_status_t rc;

    rc = stfs_sp_validate_ctx(ctx, &dev);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_sp_validate_out(out, out != NULL ? out->struct_size : 0,
                              sizeof(stfs_safe_io_result_t));
    if (rc != STFS_OK) {
        return rc;
    }
    if (entry == NULL || buf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (entry->role > STFS_BOOT_ROLE_CONFIG) {
        return STFS_ERR_INVALID_ARG; /* UNUSED 条目不可读 */
    }
    if (entry->lba == 0 || entry->size_bytes == 0 ||
        entry->size_bytes > STFS_LAYOUT_KERNEL_MAX_BYTES ||
        entry->lba > (UINT64_MAX >> 9)) {
        return STFS_ERR_INVALID_ARG;
    }
    if (buf_len < entry->size_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL; /* 容量不足：报错，不截断（常见坑 8） */
    }
    rc = stfs_sp_check_depth(ctx, 1);
    if (rc != STFS_OK) {
        return rc;
    }
    sectors = (entry->size_bytes + (STFS_SP_SECTOR_SIZE - 1u)) / STFS_SP_SECTOR_SIZE;
    rc = stfs_sp_check_range(dev, entry->lba, (uint32_t)sectors);
    if (rc != STFS_OK) {
        return rc;
    }

    timeout = ctx->io_timeout_ms;
    memset(out, 0, sizeof(*out));

    while (done_sectors < sectors) {
        uint64_t remain = sectors - done_sectors;
        uint32_t chunk = remain > (uint64_t)STFS_SP_KERNEL_CHUNK_SECTORS
                             ? (uint32_t)STFS_SP_KERNEL_CHUNK_SECTORS
                             : (uint32_t)remain;
        uint32_t done = 0, timed_out = 0;
        uint8_t *dst = buf + done_sectors * (size_t)STFS_SP_SECTOR_SIZE;

        rc = dev->read_sectors(dev, entry->lba + done_sectors, chunk, dst, timeout,
                               &done, &timed_out);
        done_sectors += done;
        if (rc != STFS_OK || done != chunk) {
            out->sectors_done = (uint32_t)done_sectors;
            out->timed_out = timed_out;
            if (timed_out != 0) {
                return STFS_ERR_TIMEOUT;
            }
            return rc != STFS_OK ? rc : STFS_ERR_CORRUPT;
        }
    }

    out->sectors_done = (uint32_t)sectors;
    if (stfs_sp_crc32c(buf, entry->size_bytes) != entry->crc32c) {
        return STFS_ERR_CORRUPT; /* 内容损坏：靠 CRC32C 识别（纪律一） */
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 深度下探检查与入口表                                                */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_sp_check_depth(const stfs_safe_context_t *ctx, uint32_t depth)
{
    if (ctx == NULL || depth == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    if (depth > ctx->max_depth) {
        return STFS_ERR_SAFEPATH_DEPTH_EXCEEDED; /* AC-20.6：上限 16，不递归 */
    }
    return STFS_OK;
}

stfs_status_t stfs_sp_get_safepath_v1(stfs_safepath_v1_t *out)
{
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0 && out->struct_size < sizeof(stfs_safepath_v1_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->reserved0 = 0;
    out->sector_read = stfs_sp_op_sector_read;
    out->sector_write = stfs_sp_op_sector_write;
    out->verify_crc32c = stfs_sp_op_verify_crc32c;
    out->ledger_parse = stfs_sp_op_ledger_parse;
    out->boot_table_parse = stfs_sp_op_boot_table_parse;
    out->kernel_read = stfs_sp_op_kernel_read;
    out->event_append = stfs_sp_event_append;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 卷定位：按分区起始偏移打开（加性扩展，S2；见 safepath.h §5）           */
/*                                                                    */
/* 为什么放在包 20：设备块大小 ↔ 512 B FS 扇区的换算只有一个所有者（§16.1）。 */
/* 为什么**先判对齐、再碰设备**：不对齐时若仍去探测容量/读扇区，就等于        */
/* "按错误位置打开了卷"；要求是"明确报错、且不得读到任何卷数据"。            */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_sp_placement_check(const stfs_sp_placement_t *p)
{
    if (p == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (p->struct_size != 0 && p->struct_size < sizeof(*p)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (p->reserved0 != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 设备块大小必须是 512 的整数倍（FS 内部扇区单位恒 512，§16.1） */
    if (p->device_block_size == 0 ||
        (p->device_block_size % STFS_SP_SECTOR_SIZE) != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    if (p->cluster_size == 0 || (p->cluster_size % STFS_SP_SECTOR_SIZE) != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 对齐判据①②：**同时**满足设备块大小与簇大小；不满足即报错，绝不取整。 */
    if ((p->start_byte_offset % (uint64_t)p->device_block_size) != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((p->start_byte_offset % (uint64_t)p->cluster_size) != 0) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}

uint64_t stfs_sp_placement_start_lba(const stfs_sp_placement_t *p)
{
    if (p == NULL) {
        return 0;
    }
    return p->start_byte_offset / (uint64_t)STFS_SP_SECTOR_SIZE;
}

static stfs_status_t stfs_sp_offset_io(stfs_sp_device_t *dev, uint64_t lba,
                                       uint32_t count, uint8_t *buf,
                                       uint32_t timeout_ms,
                                       uint32_t *sectors_done, uint32_t *timed_out,
                                       int is_write)
{
    stfs_sp_offset_ctx_t *oc = (stfs_sp_offset_ctx_t *)dev->cookie;
    uint64_t abs;

    *sectors_done = 0;
    *timed_out = 0;
    if (oc == NULL || oc->inner == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 卷内越界：**不发到底层**（否则会读到相邻分区/分区表） */
    if (oc->capacity_sectors != 0 &&
        (lba >= oc->capacity_sectors || (uint64_t)count > oc->capacity_sectors - lba)) {
        return STFS_ERR_INVALID_ARG;
    }
    abs = oc->start_lba + lba; /* 相对底层的绝对扇区（对齐已由 attach 保证） */
    if (is_write) {
        return oc->inner->write_sectors(oc->inner, abs, count, buf, timeout_ms,
                                        sectors_done, timed_out);
    }
    return oc->inner->read_sectors(oc->inner, abs, count, buf, timeout_ms,
                                   sectors_done, timed_out);
}

static stfs_status_t stfs_sp_offset_read(stfs_sp_device_t *dev, uint64_t lba,
                                         uint32_t count, uint8_t *buf,
                                         uint32_t timeout_ms, uint32_t *sectors_done,
                                         uint32_t *timed_out)
{
    return stfs_sp_offset_io(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t stfs_sp_offset_write(stfs_sp_device_t *dev, uint64_t lba,
                                          uint32_t count, const uint8_t *buf,
                                          uint32_t timeout_ms, uint32_t *sectors_done,
                                          uint32_t *timed_out)
{
    return stfs_sp_offset_io(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                             sectors_done, timed_out, 1);
}

static stfs_status_t stfs_sp_offset_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    stfs_sp_offset_ctx_t *oc = (stfs_sp_offset_ctx_t *)dev->cookie;

    if (oc == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_sectors = oc->capacity_sectors;
    return oc->capacity_sectors != 0 ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/**
 * S2：把卷内 discard 映射到**底层绝对扇区**再转发。
 *
 * 为什么必须经过包装层统一换算（而不是让上层自己加偏移）：偏移换算是偏移包装的
 * 唯一职责（`10-公共约定` §16.2：设备块大小 ↔ 512 B 扇区的换算所有者固定）。
 * 这里复用 `stfs_sp_offset_io` 里同一条越界判据——越界**不发到底层**，
 * 否则会 discard 掉相邻分区甚至分区表。
 *
 * 底层不支持 discard 时本函数不会被安装为回调（见 attach），因此不存在
 * "调用 NULL 底层回调"的路径。
 */
static stfs_status_t stfs_sp_offset_discard(stfs_sp_device_t *dev, uint64_t lba,
                                            uint32_t count, uint32_t timeout_ms)
{
    stfs_sp_offset_ctx_t *oc = (stfs_sp_offset_ctx_t *)dev->cookie;

    if (oc == NULL || oc->inner == NULL || count == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (oc->capacity_sectors != 0 &&
        (lba >= oc->capacity_sectors || (uint64_t)count > oc->capacity_sectors - lba)) {
        return STFS_ERR_INVALID_ARG;
    }
    return oc->inner->discard_sectors(oc->inner, oc->start_lba + lba, count, timeout_ms);
}

stfs_status_t stfs_sp_offset_attach(stfs_sp_device_t *inner,
                                    const stfs_sp_placement_t *placement,
                                    stfs_sp_offset_ctx_t *ctx_out,
                                    stfs_sp_device_t *device_out,
                                    stfs_handle_t *handle_out)
{
    stfs_status_t rc;
    uint64_t cap = 0, start_lba;

    if (inner == NULL || ctx_out == NULL || device_out == NULL || handle_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* B9 隐患④：底层句柄同样先过绑定闸门（含魔数）——包装出一个 view 之前，
     * 必须确认"底层"真的是一份被本层初始化过的描述符。 */
    rc = stfs_sp_device_validate(inner);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ① 先判定位：不合法就地失败，**不触碰底层设备**（连容量都不探）。 */
    rc = stfs_sp_placement_check(placement);
    if (rc != STFS_OK) {
        return rc;
    }
    start_lba = stfs_sp_placement_start_lba(placement);

    /* ② 底层容量：有则收缩成"卷容量"，无则如实缺失（不假装知道）。 */
    if (inner->capacity_sectors != NULL) {
        rc = inner->capacity_sectors(inner, &cap);
        if (rc != STFS_OK) {
            return rc;
        }
        if (cap <= start_lba) {
            return STFS_ERR_INVALID_ARG; /* 偏移落在设备之外 */
        }
        cap -= start_lba;
    }

    memset(ctx_out, 0, sizeof(*ctx_out));
    ctx_out->inner = inner;
    ctx_out->start_lba = start_lba;
    ctx_out->capacity_sectors = cap;
    ctx_out->device_block_size = placement->device_block_size;

    memset(device_out, 0, sizeof(*device_out));
    device_out->struct_size = (uint32_t)sizeof(*device_out);
    device_out->magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门：view 也是本层描述符 */
    device_out->cookie = ctx_out;
    device_out->read_sectors = stfs_sp_offset_read;
    device_out->write_sectors = stfs_sp_offset_write;
    device_out->capacity_sectors =
        (inner->capacity_sectors != NULL) ? stfs_sp_offset_capacity : NULL;
    /*
     * S2：可选 discard 能力**随底层**（不是本层发明的能力）。底层没有 ⇒
     * 包装层也报"没有"（caps 保持 0、回调保持 NULL）⇒ 上层照旧空操作，
     * 与底层行为逐字一致。
     */
    if (stfs_sp_device_can_discard(inner)) {
        device_out->caps = STFS_SP_DEV_CAP_DISCARD;
        device_out->discard_sectors = stfs_sp_offset_discard;
    } else {
        device_out->caps = 0;
        device_out->discard_sectors = NULL;
    }
    *handle_out = (stfs_handle_t)(uintptr_t)device_out;
    return STFS_OK;
}

stfs_status_t stfs_sp_offset_detach(stfs_handle_t handle)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)handle;

    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 底层设备所有权归调用方：本层只解除包装，**不关闭底层**。 */
    return STFS_OK;
}
