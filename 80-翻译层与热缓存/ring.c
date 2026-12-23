/*
 * ring.c —— 包 80（翻译层与热缓存）· 批 80-B：数据面 ring（共享内存 + 批量提交）
 * ============================================================================
 * 对应 AC：AC-80.7（只有 COMMITTED 可见；WRITING 读取必须被拒绝）、
 *          AC-80.9（acked_seq 跳跃时行为正确）、AC-80.10（槽位数组步长 == 4096）。
 *
 * 实现纪律：
 *   - **无动态分配**：内存由调用方提供（`stfs_tl_ring_init` 只做布局与清零）；
 *   - **无宿主头**、无全局可变状态 ⇒ 可 freestanding 编译；
 *   - **不重写校验算法**：槽位 `crc32c` 由生产者作为入参给出（算法归包 20），ring 原样发布；
 *   - **内存序**：生产者以 release 发布 `COMMITTED`，消费者以 acquire 读取。**注意**
 *     "在弱内存序架构上验证"是 AC-80.8 的要求，属**人工/ARM 环境**，x86_64 通过不构成证据。
 */

#include "stfs_translate.h"

/* 内存序原语：GCC/Clang 内建（freestanding 可用，不引任何头）。 */
#if defined(__GNUC__) || defined(__clang__)
#  define TL_STATE_STORE(ptr, val) __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#  define TL_STATE_LOAD(ptr)       __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#else
#  define TL_STATE_STORE(ptr, val) (*(ptr) = (val))
#  define TL_STATE_LOAD(ptr)       (*(ptr))
#endif

/* ------------------------------------------------------------------ */
/* 内部小工具（不分配、不依赖 libc）                                   */
/* ------------------------------------------------------------------ */

static void tl_zero(void *dst, uint64_t n)
{
    uint8_t *p = (uint8_t *)dst;
    uint64_t i;

    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}

static int tl_is_pow2(uint32_t v)
{
    return (v != 0u) && ((v & (v - 1u)) == 0u);
}

/** 第 index 个槽位的字节地址：base + 头部大小 + index * **4096**（步长硬约束）。 */
static uint8_t *tl_slot_bytes(const stfs_tl_ring_t *ring, uint32_t index)
{
    return ring->base + (uint64_t)sizeof(stfs_ring_header_t)
                       + ((uint64_t)index * (uint64_t)STFS_RING_SLOT_SIZE);
}

/* ------------------------------------------------------------------ */
/* 布局与视图                                                          */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_ring_init(void *mem, uint64_t bytes, uint32_t capacity,
                                stfs_tl_ring_t *out)
{
    stfs_ring_header_t *h;
    uint64_t total;

    if (mem == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (capacity == 0u || capacity > STFS_TL_RING_MAX_SLOTS || !tl_is_pow2(capacity)) {
        return STFS_ERR_INVALID_ARG;
    }

    total = (uint64_t)sizeof(stfs_ring_header_t)
            + ((uint64_t)capacity * (uint64_t)STFS_RING_SLOT_SIZE);
    if (bytes < total) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /* 清零本 ring 真正占用的区域（不碰调用方给的多余空间）。 */
    tl_zero(mem, total);

    h = (stfs_ring_header_t *)mem;
    h->magic = STFS_RING_MAGIC;
    h->struct_size = (uint32_t)sizeof(stfs_ring_header_t);
    h->abi_major = (uint16_t)STFS_ABI_MAJOR;
    h->abi_minor = (uint16_t)STFS_ABI_MINOR;
    h->capacity = capacity;
    h->slot_size = STFS_RING_SLOT_SIZE;
    h->total_bytes = total;
    h->head = 0u;
    h->committed_seq = 0u;
    h->acked_seq = 0u;
    h->free_slots = capacity;
    h->flags = 0u;

    out->struct_size = (uint32_t)sizeof(stfs_tl_ring_t);
    out->capacity = capacity;
    out->total_bytes = total;
    out->hdr = h;
    out->base = (uint8_t *)mem;
    return STFS_OK;
}

stfs_status_t stfs_tl_ring_slot_at(const stfs_tl_ring_t *ring, uint32_t index,
                                   stfs_ring_slot_t **out_slot)
{
    if (ring == NULL || out_slot == NULL || ring->base == NULL || ring->hdr == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (index >= ring->capacity) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_slot = (stfs_ring_slot_t *)(void *)tl_slot_bytes(ring, index);
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 生产者                                                              */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_ring_produce_begin(stfs_tl_ring_t *ring, uint32_t opcode,
                                         uint64_t session_id, uint32_t *out_index)
{
    stfs_ring_slot_t *slot;
    stfs_status_t     rc;
    stfs_seq_t        seq;
    uint32_t          index;
    uint32_t          st;

    if (ring == NULL || out_index == NULL || ring->hdr == NULL || ring->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }

    index = (uint32_t)(ring->hdr->head % (uint64_t)ring->capacity);
    rc = stfs_tl_ring_slot_at(ring, index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    /* 可复用的三种状态：FREE / ACKED（消费者已确认）/ ABORTED（生产者已回退）。
     * COMMITTED（还没人消费）与 WRITING（正在写）⇒ **背压**，不覆盖。 */
    st = (uint32_t)TL_STATE_LOAD(&slot->state);
    if (st != (uint32_t)STFS_SLOT_FREE &&
        st != (uint32_t)STFS_SLOT_ACKED &&
        st != (uint32_t)STFS_SLOT_ABORTED) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    seq = ring->hdr->head + 1u;
    ring->hdr->head = seq;

    /* 清零上一轮残留（保留区不得把上轮内容泄漏给消费者）。 */
    tl_zero(slot, (uint64_t)STFS_RING_SLOT_HEADER_SIZE);

    slot->index = index;          /* 自述下标：消费者据此检测视图错位 */
    slot->seq = seq;
    slot->opcode = opcode;
    slot->session_id = session_id;

    TL_STATE_STORE(&slot->state, (uint32_t)STFS_SLOT_WRITING);
    if (ring->hdr->free_slots > 0u) {
        ring->hdr->free_slots--;
    }

    *out_index = index;
    return STFS_OK;
}

stfs_status_t stfs_tl_ring_produce_commit(stfs_tl_ring_t *ring, uint32_t index,
                                          uint32_t payload_len, uint32_t crc32c)
{
    stfs_ring_slot_t *slot;
    stfs_status_t     rc;
    uint32_t          st;

    if (ring == NULL || ring->hdr == NULL || ring->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (payload_len > STFS_RING_PAYLOAD_MAX) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_tl_ring_slot_at(ring, index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    st = (uint32_t)TL_STATE_LOAD(&slot->state);
    if (st != (uint32_t)STFS_SLOT_WRITING) {
        return STFS_ERR_INVALID_ARG;   /* 只能提交自己正在写的槽位 */
    }

    slot->payload_len = payload_len;
    slot->crc32c = crc32c;

    /* release 发布：此前对槽位内容的写入对"看到 COMMITTED 的消费者"可见。 */
    TL_STATE_STORE(&slot->state, (uint32_t)STFS_SLOT_COMMITTED);
    if (slot->seq > ring->hdr->committed_seq) {
        ring->hdr->committed_seq = slot->seq;
    }
    return STFS_OK;
}

stfs_status_t stfs_tl_ring_produce_abort(stfs_tl_ring_t *ring, uint32_t index)
{
    stfs_ring_slot_t *slot;
    stfs_status_t     rc;
    uint32_t          st;

    if (ring == NULL || ring->hdr == NULL || ring->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_tl_ring_slot_at(ring, index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    st = (uint32_t)TL_STATE_LOAD(&slot->state);
    if (st != (uint32_t)STFS_SLOT_WRITING) {
        return STFS_ERR_INVALID_ARG;
    }

    TL_STATE_STORE(&slot->state, (uint32_t)STFS_SLOT_ABORTED);
    if (ring->hdr->free_slots < ring->hdr->capacity) {
        ring->hdr->free_slots++;
    }
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* 消费者                                                              */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_tl_ring_consume(const stfs_tl_ring_t *ring, uint32_t index,
                                   const uint8_t **out_payload, uint32_t *out_len)
{
    stfs_ring_slot_t *slot;
    stfs_status_t     rc;
    uint32_t          st;

    if (ring == NULL || out_payload == NULL || out_len == NULL ||
        ring->hdr == NULL || ring->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_tl_ring_slot_at(ring, index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    /* acquire：只有"看到 COMMITTED"之后才读内容（AC-80.7 的唯一门）。 */
    st = (uint32_t)TL_STATE_LOAD(&slot->state);
    if (st == (uint32_t)STFS_SLOT_WRITING) {
        return STFS_ERR_NOT_READY;          /* 内容不完整 ⇒ 必须拒绝 */
    }
    if (st != (uint32_t)STFS_SLOT_COMMITTED) {
        return STFS_ERR_NOT_FOUND;          /* FREE / ABORTED / ACKED */
    }
    if (slot->index != index) {
        return STFS_ERR_INVALID_ARG;        /* 视图错位：自述下标与请求不符 */
    }
    if (slot->payload_len > STFS_RING_PAYLOAD_MAX) {
        return STFS_ERR_INVALID_ARG;        /* 自述长度越界 ⇒ 不供值 */
    }

    *out_payload = (const uint8_t *)slot + (uint64_t)STFS_RING_SLOT_HEADER_SIZE;
    *out_len = slot->payload_len;
    return STFS_OK;
}

stfs_status_t stfs_tl_ring_ack(stfs_tl_ring_t *ring, uint32_t index)
{
    stfs_ring_slot_t *slot;
    stfs_status_t     rc;
    uint32_t          st;

    if (ring == NULL || ring->hdr == NULL || ring->base == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_tl_ring_slot_at(ring, index, &slot);
    if (rc != STFS_OK) {
        return rc;
    }

    st = (uint32_t)TL_STATE_LOAD(&slot->state);
    if (st != (uint32_t)STFS_SLOT_COMMITTED) {
        return STFS_ERR_INVALID_ARG;        /* 只能确认已提交的槽位 */
    }

    TL_STATE_STORE(&slot->state, (uint32_t)STFS_SLOT_ACKED);

    /* **取最大值**：ack 允许跳跃（乱序完成），且**绝不回退**（AC-80.9）。 */
    if (slot->seq > ring->hdr->acked_seq) {
        ring->hdr->acked_seq = slot->seq;
    }
    if (ring->hdr->free_slots < ring->hdr->capacity) {
        ring->hdr->free_slots++;
    }
    return STFS_OK;
}
