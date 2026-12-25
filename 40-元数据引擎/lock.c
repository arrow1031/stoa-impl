/*
 * lock.c - 包 40（元数据引擎）,**字节范围锁**（API v1.9.0 的 `file_lock` / `file_unlock`）
 * ============================================================================
 * 契约面：`fs-api-design/stfs.h` 的 `stfs_lock_range_t` + `STFS_LOCK_*`（§9 ⑤）。
 *
 * 落点为什么是 40（判决见 `meta.h` 的 `stfs_meta_lock_slot_t` 块注释，这里只记结论）：
 *   锁的主体是**文件对象**，「句柄 → 文件对象」的唯一权威映射是 40 的槽（`slot->subject`）；
 *   锁表是**卷实例**状态；锁**不落盘**（平台惯例：持有者消失即释放、重挂载从空表起）。
 *
 * 纪律：
 *   , 零动态分配 —— 表按 `STFS_META_LOCK_SLOTS` 定长内嵌在卷上下文里（与 `events[]` 同形）；
 *   , 判在执行点 —— 每个拒绝都有**具体依据**（哪个字段 / 哪个位 / 哪段区间），不吞成通用失败；
 *   , 冲突是客观不允许 —— 区间相交 ∧ 至少一把独占 ∧ 持有者不同 ⇒ `STFS_ERR_TXN_CONFLICT`；
 *   , 不发明语义 —— 契约没写的（unlock 的范围口径、表满的码）按能力名/平台惯例取，并在
 *     `meta.h` 与 05 的裁定卡里写明"这是缺口"，不假装契约已经说清。
 */

#include "meta_internal.h"

/* `stfs_lock_range_t` 的**最小可读字节数**：本实现只读前缀字段（到 `owner_id` 末尾）。
 * 为什么不是 `sizeof`：契约的尺寸闸门是**加性**口径（`struct_size` 自述已覆盖的字节），
 * 尾部将来追加字段时，旧调用方（自述到 `owner_id`）不该被拒。 */
#define STFS_META_LOCK_RANGE_MIN_BYTES \
    ((uint32_t)(offsetof(stfs_lock_range_t, owner_id) + \
                sizeof(((stfs_lock_range_t *)0)->owner_id)))

#define STFS_META_LOCK_KNOWN_FLAGS \
    ((uint32_t)(STFS_LOCK_EXCLUSIVE | STFS_LOCK_WAIT | STFS_LOCK_NO_FAIL))

/* 区间端点：`length == 0` = 到文件末尾（**无界**，含之后的增长）⇒ 端点取 UINT64_MAX。
 * 溢出钳到 UINT64_MAX：`offset + length` 溢出时物理上不存在的区间，钳位后仍按"到无穷"判。 */
static uint64_t lock_range_end(uint64_t offset, uint64_t length)
{
    if (length == 0u) {
        return UINT64_MAX;
    }
    if (offset > (UINT64_MAX - length)) {
        return UINT64_MAX;
    }
    return offset + length;
}

/* 两段字节范围是否相交（半开区间 [offset, end)）。`length == 0` 的区间右端 = UINT64_MAX，
 * 故"到文件末尾"的锁与任何起点在它之后的区间都相交 —— 这是 POSIX/Windows 的同一口径。 */
static uint32_t lock_ranges_overlap(uint64_t a_off, uint64_t a_len,
                                    uint64_t b_off, uint64_t b_len)
{
    uint64_t a_end = lock_range_end(a_off, a_len);
    uint64_t b_end = lock_range_end(b_off, b_len);

    return (a_off < b_end && b_off < a_end) ? 1u : 0u;
}

/* 槽位派生的**句柄身份**（同一槽在一次挂载内唯一且稳定）。
 * 为什么用槽下标 + 1：0 保留给"未指定"（`owner_id == 0` 时取本值作默认持有者，故 +1 保证非 0）；
 * 释放后复用槽会换下标 ⇒ 旧句柄的身份不会"继承"给新句柄（这正是防悬垂复用的同一手法）。
 * 两个用途同源但**语义不同**，别混：
 *   · 作为 `owner` —— 调用方没给 owner_id 时的"持有者"；
 *   · 作为 `handle` —— 句柄本身（v1.31.1 起参与记账与关句柄释放）。 */
static uint32_t lock_slot_id(const stfs_meta_context_t *ctx,
                             const stfs_meta_handle_slot_t *slot)
{
    const stfs_meta_handle_slot_t *base = ctx->handle_slots;

    if (base == NULL || slot < base || (uint64_t)(slot - base) >= (uint64_t)ctx->handle_capacity) {
        return 0u;   /* 不可达：`stfs_meta_slot_of` 只会返回本表内的槽 */
    }
    return (uint32_t)(slot - base) + 1u;
}

/* 解析并校验一次请求的公共部分。成功返回 0 并填好出参；失败返回错误码（原因见各分支）。 */
static stfs_status_t lock_resolve(stfs_handle_t volume, const stfs_lock_range_t *lock,
                                  stfs_meta_context_t **out_ctx,
                                  stfs_meta_handle_slot_t **out_slot,
                                  uint32_t *out_owner,
                                  uint32_t *out_handle)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *slot;
    uint32_t owner;
    uint32_t handle;

    if (lock == NULL) {
        return STFS_ERR_INVALID_ARG;   /* 没有请求就没有语义可解释 */
    }
    /* 尺寸闸门：本实现只读前缀字段，但调用方必须自述到 `owner_id` 末尾。
     * 一个比这更短的自述 = "你的结构里没有我发现的那个字段" ⇒ 拒绝，不按当前布局猜。 */
    if (lock->struct_size < STFS_META_LOCK_RANGE_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    /* 保留位：契约只定义三位，其余位**没有语义**。接受它们等于替契约发明行为。 */
    if ((lock->flags & ~STFS_META_LOCK_KNOWN_FLAGS) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* `NO_FAIL`（只探测、且"立即失败"是它的另一半）与 `WAIT`（冲突时等）自相矛盾：
     * 一个说"别登记、冲突就报"，一个说"等到能登记为止"。契约没有给这种组合定义，
     * 按"自相矛盾 ⇒ 拒绝"处理（与 05 对"只读 + 建表"同一纪律），不替调用方选一边。 */
    if ((lock->flags & (STFS_LOCK_NO_FAIL | STFS_LOCK_WAIT)) ==
        (STFS_LOCK_NO_FAIL | STFS_LOCK_WAIT)) {
        return STFS_ERR_INVALID_ARG;
    }
    /* `WAIT`：契约给了位，但同步接口没有"等多久 / 谁来取消"的通道。
     * 如实拒绝而不是"偷偷按失败返回"（那会把阻塞语义变成静默的 fail-fast）。
     * ★ v1.31.1：专用码 `LOCK_WOULD_BLOCK`（-83），**不是** -4 ——
     *   调用方要能分辨"现在拿不到、等等再来"与"这个能力没做"，前者重试是对的。 */
    if ((lock->flags & STFS_LOCK_WAIT) != 0u) {
        ctx = stfs_meta_ctx_of(volume);
        if (ctx != NULL) {
            stfs_meta_ctx_i(ctx)->lock_would_block_n += 1u;
        }
        return STFS_ERR_LOCK_WOULD_BLOCK;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;   /* 卷句柄无效 / 未挂载 / 已关闭 */
    }
    slot = stfs_meta_slot_of(lock->file, volume);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;   /* 文件句柄无效 / 别的卷 / 不是槽句柄 */
    }
    if (slot->kind != STFS_META_SLOT_FILE) {
        /* 目录槽没有字节范围可锁。契约未给专用码 ⇒ 用"句柄类型不对"的既有码，
         * 并在 05 的裁定卡里登记这个缺口（不说成 NOT_SUPPORTED：那不是能力问题）。 */
        return STFS_ERR_INVALID_HANDLE;
    }
    handle = lock_slot_id(ctx, slot);
    if (handle == 0u) {
        return STFS_ERR_INVALID_HANDLE;   /* 句柄身份派不出来 = 槽不属于本卷表 */
    }
    owner = (lock->owner_id != 0u) ? lock->owner_id : handle;
    if (owner == 0u) {
        return STFS_ERR_INVALID_HANDLE;   /* 默认持有者派不出来 = 槽不属于本卷表 */
    }
    *out_ctx = ctx;
    *out_slot = slot;
    *out_owner = owner;
    *out_handle = handle;
    return STFS_OK;
}

/* 找与请求**冲突**的第一把锁（客观不允许：区间相交 ∧ 至少一把独占 ∧ 持有者不同）。
 * 返回 1 = 有冲突；0 = 没有冲突。**不建"冲突详情"旁路**：契约的入参结构没有出参，
 * 报不出"和谁冲突、冲突区间在哪"（缺口登记在 meta.h 与本文件头），所以这里不造一个
 * 没有出口的详情结构。 */
static uint32_t lock_find_conflict(const stfs_meta_context_t *ctx,
                                   const stfs_subject_t *subject, uint32_t owner,
                                   uint32_t exclusive, uint64_t offset, uint64_t length)
{
    uint32_t i;

    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        const stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used == 0u) {
            continue;
        }
        if (e->subject.kind != subject->kind || e->subject.a != subject->a ||
            e->subject.b != subject->b) {
            continue;                    /* 不是同一个文件对象 */
        }
        if (e->owner == owner) {
            continue;                    /* 同一持有者不与自己冲突（POSIX fcntl 口径） */
        }
        if ((e->flags & STFS_LOCK_EXCLUSIVE) == 0u && exclusive == 0u) {
            continue;                    /* 共享 + 共享：允许 */
        }
        if (lock_ranges_overlap(offset, length, e->offset, e->length) == 0u) {
            continue;                    /* 字节范围不相交 */
        }
        return 1u;
    }
    return 0u;
}

void stfs_meta_locks_reset(stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx == NULL) {
        return;
    }
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        stfs_meta_ctx_i(ctx)->locks[i].used = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].flags = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.kind = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.reserved0 = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.a = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.b = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.gen = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].subject.reserved1 = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].offset = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].length = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].owner = 0u;
        stfs_meta_ctx_i(ctx)->locks[i].handle = 0u;
    }
    ctx->lock_count = 0u;
    /* 只观测计数一并清零：它们与锁表同寿命（挂载期累计、重挂载从 0 起），
     * 否则「关句柄后 peak 还在」会让诊断键说一个已经不存在的事实。 */
    stfs_meta_ctx_i(ctx)->lock_conflict_n = 0u;
    stfs_meta_ctx_i(ctx)->lock_would_block_n = 0u;
    stfs_meta_ctx_i(ctx)->lock_not_locked_n = 0u;
    stfs_meta_ctx_i(ctx)->lock_peak = 0u;
}

stfs_status_t stfs_meta_file_lock(stfs_handle_t volume, const stfs_lock_range_t *lock)
{
    stfs_meta_context_t *ctx = NULL;
    stfs_meta_handle_slot_t *slot = NULL;
    uint32_t owner = 0u;
    uint32_t handle = 0u;
    uint32_t exclusive;
    uint32_t i;
    stfs_status_t rc;

    rc = lock_resolve(volume, lock, &ctx, &slot, &owner, &handle);
    if (rc != STFS_OK) {
        return rc;
    }
    exclusive = ((lock->flags & STFS_LOCK_EXCLUSIVE) != 0u) ? 1u : 0u;
    /* 冲突判定在**执行点**：只有"这段区间 + 这两个持有者"的现场事实能判，
     * 不在入口处预判（预判会把"以后会不会冲突"当成"现在不许"）。 */
    if (lock_find_conflict(ctx, &slot->subject, owner, exclusive,
                           lock->offset, lock->length) != 0u) {
        /* `NO_FAIL`：只探测不获取 —— 探测结论就是"有冲突"本身（返回码即答案）。 */
        return STFS_ERR_TXN_CONFLICT;
    }
    if ((lock->flags & STFS_LOCK_NO_FAIL) != 0u) {
        return STFS_OK;   /* 探测通过：**不登记**（契约"只探测不获取"） */
    }
    /* 同一持有者的**同一范围同一位型**重复加锁：幂等成功（POSIX 的合并口径里这是"没有变化"）。
     * 不同范围/位型 ⇒ 另占一槽（区间锁允许一个持有者持有多段）。
     * ★ v1.31.1：合并的条件多了**句柄**（`(owner, handle)` 记账）——
     *   不同句柄即使 owner_id 相同也各记一条，否则「关 A 释放 A 的锁」会连 B 的那把一起放掉。 */
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used == 0u) {
            continue;
        }
        if (e->subject.kind == slot->subject.kind && e->subject.a == slot->subject.a &&
            e->subject.b == slot->subject.b && e->owner == owner && e->handle == handle &&
            e->offset == lock->offset && e->length == lock->length &&
            (e->flags & STFS_LOCK_EXCLUSIVE) == (exclusive != 0u ? STFS_LOCK_EXCLUSIVE : 0u)) {
            return STFS_OK;   /* 已经是这个状态，不重复登记 */
        }
    }
    if (ctx->lock_count >= STFS_META_LOCK_SLOTS) {
        /* 容量边界如实拒绝：`STFS_ERR_BUSY`(-2) —— 语义是"资源正被占用、现在不成"，
         * 不是"参数错"、也不是"设备没空间"（后者会把内存账说成盘账）。
         * v1.31.1 契约已把这条写明（既有码，不新增），不再是缺口。 */
        return STFS_ERR_BUSY;
    }
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used != 0u) {
            continue;
        }
        e->used = 1u;
        e->flags = (exclusive != 0u) ? STFS_LOCK_EXCLUSIVE : 0u;
        e->subject = slot->subject;
        e->offset = lock->offset;
        e->length = lock->length;
        e->owner = owner;
        e->handle = handle;
        ctx->lock_count += 1u;
        if (ctx->lock_count > stfs_meta_ctx_i(ctx)->lock_peak) {
            stfs_meta_ctx_i(ctx)->lock_peak = ctx->lock_count;
        }
        return STFS_OK;
    }
    return STFS_ERR_BUSY;   /* 不可达：上面已按 `lock_count` 判过容量 */
}

stfs_status_t stfs_meta_file_unlock(stfs_handle_t volume, const stfs_lock_range_t *lock)
{
    stfs_meta_context_t *ctx = NULL;
    stfs_meta_handle_slot_t *slot = NULL;
    uint32_t owner = 0u;
    uint32_t handle = 0u;
    uint32_t i;
    stfs_status_t rc;

    rc = lock_resolve(volume, lock, &ctx, &slot, &owner, &handle);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 释放的范围口径：**精确匹配**（subject + owner + offset + length 全等）。
     * 依据是契约把这一族挂在 `STFS_CAP_CIFS_SEMANTICS` 上：CIFS/Windows 的 `UnlockFile`
     * 要求"与之前锁定的同一范围"；POSIX 的"释放交集子区间"是另一套语义，契约没选它。
     * v1.31.1 已把这条口径写进契约（§⑤ 记账与归属 ⑤），不再是本层自取。
     * ★ 匹配键含**句柄**：Windows `UnlockFile` 要求同一文件句柄；而且句柄级记账下
     *   「同 owner 的两把锁」本来就是两条记录，不认句柄就会放错一条。 */
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used == 0u) {
            continue;
        }
        if (e->subject.kind != slot->subject.kind || e->subject.a != slot->subject.a ||
            e->subject.b != slot->subject.b) {
            continue;
        }
        if (e->owner != owner) {
            continue;                    /* 别人的锁：调用方无从释放（不是"参数错"） */
        }
        if (e->handle != handle) {
            continue;                    /* 同一 owner 的**另一个句柄**的锁：不代它释放 */
        }
        if (e->offset != lock->offset || e->length != lock->length) {
            continue;                    /* 不是同一范围：精确匹配口径下不算命中 */
        }
        e->used = 0u;
        e->flags = 0u;
        e->owner = 0u;
        e->handle = 0u;
        ctx->lock_count -= 1u;
        return STFS_OK;
    }
    /* 没有这段锁：v1.31.1 起有专用码 `STFS_ERR_NOT_LOCKED`(-48)。
     * 为什么不继续用 -40（`NOT_FOUND` 也是"不存在"）：-40 在这一族里泛指"路径/名字不存在"，
     * 锁面用它会让调用方分不清"文件不在"与"没这把锁"；也不用 -4（那是"能力没做"，永真）。 */
    stfs_meta_ctx_i(ctx)->lock_not_locked_n += 1u;
    return STFS_ERR_NOT_LOCKED;
}
/* --- 句柄关闭 ⇒ 该句柄持有的锁**全部**释放（v1.31.1；契约 §⑤ 记账与归属 ①）------------
 * 为什么必须是"按句柄"而不是"按 owner"：锁的归属是 (owner_id, handle_id) 二元组；
 *   同 owner 的另一个句柄的锁**不因此消失**（Windows 关文件对象 / POSIX close 都是这个粒度）。
 * 为什么放在 lock.c：判定逻辑只有这一处（"哪条锁属于这个句柄"），file.c 只负责在正确的时机调它。
 * 返回释放条数：file.c 不用它做判定（关闭语义不受影响），但判据要能数出"放了几把"。
 * 调用点（`stfs_meta_file_close`）保证 `slot` 仍然有效（先调本函数，再 `stfs_meta_slot_free`）。 */
uint32_t stfs_meta_lock_release_slot(stfs_meta_context_t *ctx,
                                     const stfs_meta_handle_slot_t *slot)
{
    uint32_t i;
    uint32_t handle;
    uint32_t released = 0u;

    if (ctx == NULL || slot == NULL) {
        return 0u;
    }
    handle = lock_slot_id(ctx, slot);
    if (handle == 0u) {
        return 0u;                    /* 槽不属于本卷表 ⇒ 不可能有锁归它 */
    }
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used == 0u) {
            continue;
        }
        if (e->subject.kind != slot->subject.kind || e->subject.a != slot->subject.a ||
            e->subject.b != slot->subject.b) {
            continue;
        }
        if (e->handle != handle) {
            continue;                 /* 别的句柄（哪怕同 owner）的锁：不动 */
        }
        e->used = 0u;
        e->flags = 0u;
        e->owner = 0u;
        e->handle = 0u;
        if (ctx->lock_count > 0u) {
            ctx->lock_count -= 1u;
        }
        released += 1u;
    }
    return released;
}

/* --- 读/写入口的**强制**检查点（v1.31.1；契约 §⑤ 记账与归属 ②）----------------------
 * 冲突口径（客观不允许，逐条都有依据）：
 *   · 区间相交（半开；`length == 0` = 到文件末尾，与取锁同一套端点规则）；
 *   · 不是**本句柄**自己的锁 —— I/O 面的"自己"是句柄（Windows 口径：同一文件对象的锁不挡
 *     自己的读写；**不是** owner 级：同 owner 的另一个句柄的锁挡住本句柄的读写，正是 Windows 行为）；
 *   · 读：被**独占**锁挡；写：被**任何**锁挡（共享锁挡写、独占比读更严 —— 共享锁本就是"我要读"）。
 * 语义是**整次拒绝**：调用方一旦拿到 -84，本次调用的所有段都一个字节没动（检查在写/读盘之前）。
 * 空表零开销：`lock_count == 0` 直接返回（热路径不多一次遍历）。 */
stfs_status_t stfs_meta_file_lock_check(stfs_handle_t volume, stfs_handle_t file,
                                        uint64_t offset, uint64_t length, uint32_t is_write)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *slot;
    uint32_t handle;
    uint32_t i;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->lock_count == 0u) {
        return STFS_OK;
    }
    slot = stfs_meta_slot_of(file, volume);
    if (slot == NULL || slot->kind != STFS_META_SLOT_FILE) {
        return STFS_ERR_INVALID_HANDLE;   /* 调用点已验过；这里不静默放行 */
    }
    handle = lock_slot_id(ctx, slot);
    for (i = 0u; i < STFS_META_LOCK_SLOTS; i++) {
        const stfs_meta_lock_slot_t *e = &stfs_meta_ctx_i(ctx)->locks[i];

        if (e->used == 0u) {
            continue;
        }
        if (e->subject.kind != slot->subject.kind || e->subject.a != slot->subject.a ||
            e->subject.b != slot->subject.b) {
            continue;
        }
        if (e->handle == handle) {
            continue;                 /* 自己的锁不挡自己的 I/O */
        }
        if (is_write == 0u && (e->flags & STFS_LOCK_EXCLUSIVE) == 0u) {
            continue;                 /* 读 vs 别人的共享锁：允许（两边都只想读） */
        }
        if (lock_ranges_overlap(offset, length, e->offset, e->length) == 0u) {
            continue;
        }
        stfs_meta_ctx_i(ctx)->lock_conflict_n += 1u;
        return STFS_ERR_LOCK_CONFLICT;
    }
    return STFS_OK;
}

/* --- 锁表的**只观测**计数（v1.31.1；契约内核子表 ⑮ `lock_diag` 的唯一来源）------------
 * 纪律（与 `walk_diag` 同一条）：纯观测，任何判定都不许读它；调用方不得据它改行为。
 * 不认识的 `what` ⇒ `INVALID_ARG`，**不静默回 0**：那会把"问法不认识"伪装成"计数为 0"。 */
stfs_status_t stfs_meta_lock_diag(stfs_handle_t volume, uint32_t what, uint32_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    switch (what) {
    case 1u: *out = ctx->lock_count; break;
    case 2u: *out = stfs_meta_ctx_i(ctx)->lock_peak; break;
    case 3u: *out = stfs_meta_ctx_i(ctx)->lock_conflict_n; break;
    case 4u: *out = stfs_meta_ctx_i(ctx)->lock_would_block_n; break;
    case 5u: *out = stfs_meta_ctx_i(ctx)->lock_not_locked_n; break;
    default: return STFS_ERR_INVALID_ARG;
    }
    return STFS_OK;
}
