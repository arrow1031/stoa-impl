/*
 * test_device.c — 包 40 测试用错误注入设备实现
 *
 * 契约遵循包 20 `stfs_sp_device_t` 的后端约定：
 *   - 成功：STFS_OK + *sectors_done == count + *timed_out == 0；
 *   - 超时：返回 STFS_ERR_TIMEOUT 并置 *timed_out = 1（**必须置位**：包 20 的
 *     终局写错误映射靠 `timed_out` 区分"数据未写入"与"可能写了一半"，
 *     只返回码不置位会被保守判成 INTEGRITY_UNCERTAIN——那正是 AC-40.11
 *     要区分的三类失败之一，注入端必须精确）；
 *   - 其他错误：返回对应 stfs_status_t，*sectors_done = 已完成前缀扇区数。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_device.h"

#include <stdlib.h>
#include <string.h>

/* 读 LBA 探针（2026-12-16）：证明"某次挂载到底读了哪些扇区"。
 * 只在测试里存在；不进 40 的产品代码。用途：判断"我 patch 的扇区是不是被读到的那个"。 */
uint64_t g_tdev_lba_log[4096];
uint32_t g_tdev_lba_log_n;
uint32_t g_tdev_lba_log_cap;

void tdev_lba_log_reset(uint32_t cap)
{
    g_tdev_lba_log_n = 0u;
    g_tdev_lba_log_cap = cap;
}

static stfs_status_t tdev_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                               uint8_t *buf, uint32_t timeout_ms,
                               uint32_t *sectors_done, uint32_t *timed_out)
{
    tdev_t *d = (tdev_t *)dev;

    (void)timeout_ms;
    d->read_calls += 1u;
    if (g_tdev_lba_log_cap != 0u && g_tdev_lba_log_n + 2u <= g_tdev_lba_log_cap) {
        g_tdev_lba_log[g_tdev_lba_log_n++] = lba;
        g_tdev_lba_log[g_tdev_lba_log_n++] = (uint64_t)count;
    }
    *sectors_done = 0u;
    *timed_out = 0u;
    if (d->power_dead != 0u) {
        return STFS_ERR_NOT_READY;   /* ④ 掉电后：一切 I/O 拒绝（不假装还能读） */
    }
    if (lba + count > d->capacity_sectors) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d->fail_read_times != 0 && lba == d->fail_read_lba) {
        if (d->fail_read_times > 0) {
            d->fail_read_times -= 1;
        }
        if (d->fail_read_rc == STFS_ERR_TIMEOUT) {
            *timed_out = 1u;
        }
        return d->fail_read_rc;
    }
    memcpy(buf, d->image + lba * 512u, (size_t)count * 512u);
    *sectors_done = count;
    d->sectors_read += count;
    return STFS_OK;
}

/* —— B4-③：写路径上的钩子辅助（全部为 0/NULL 时一拍不进，行为与旧版逐位相同） —— */

/** 落地轨迹：记**真正落到介质**的顺序（重排钩子因此能被观测到）。 */
static uint32_t g_tdev_last_hash;
static const uint8_t *g_tdev_last_buf;
static uint32_t g_tdev_last_bytes;

static uint32_t tdev_hash32(const uint8_t *p, uint32_t bytes)
{
    uint32_t h = 2166136261u;
    uint32_t i;

    for (i = 0u; i < bytes; i++) {
        h ^= (uint32_t)p[i];
        h *= 16777619u;
    }
    return h;
}

static void tdev_trace_push(tdev_t *d, uint64_t lba)
{
    if (d->trace_count < TDEV_MAX_TRACE) {
        d->trace[d->trace_count] = lba;
        d->trace_hash[d->trace_count] = g_tdev_last_hash;
        {
            uint32_t tb = g_tdev_last_bytes;

            if (tb > TDEV_TRACE_BYTES) {
                tb = TDEV_TRACE_BYTES;
            }
            if (g_tdev_last_buf != NULL && d->trace_data != NULL) {
                memcpy(d->trace_data[d->trace_count], g_tdev_last_buf, (size_t)tb);
            }
            d->trace_bytes[d->trace_count] = tb;
            d->trace_sectors[d->trace_count] = g_tdev_last_bytes / 512u;
        }
        d->trace_count += 1u;
    } else {
        d->trace_overflow = 1u;
    }
}

/** ④ 掉电：丢弃全部未 flush 的写（易失视图回落到介质），并停止应答。 */
static void tdev_cut_power(tdev_t *d)
{
    if (d->media != NULL) {
        memcpy(d->image, d->media, (size_t)d->capacity_sectors * 512u);
    }
    d->power_dead = 1u;
    d->power_cuts += 1u;
}

/** ③ 释放挂起队列：**逆序**下发（后到的先落地）。 */
static void tdev_reorder_release(tdev_t *d)
{
    while (d->reorder_pending > 0u) {
        uint32_t i = d->reorder_pending - 1u;

        tdev_trace_push(d, d->reorder_q[i].lba);
        memcpy(d->image + d->reorder_q[i].lba * 512u, d->reorder_q[i].data,
               (size_t)d->reorder_q[i].count * 512u);
        d->sectors_written += d->reorder_q[i].count;
        free(d->reorder_q[i].data);
        d->reorder_q[i].data = NULL;
        d->reorder_q[i].lba = 0u;
        d->reorder_q[i].count = 0u;
        d->reorder_pending -= 1u;
    }
}

static stfs_status_t tdev_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                const uint8_t *buf, uint32_t timeout_ms,
                                uint32_t *sectors_done, uint32_t *timed_out)
{
    tdev_t *d = (tdev_t *)dev;

    (void)timeout_ms;
    d->write_calls += 1u;
    *sectors_done = 0u;
    *timed_out = 0u;
    if (d->power_dead != 0u) {
        return STFS_ERR_NOT_READY;   /* ④：掉电之后不接受任何写 */
    }
    if (lba + count > d->capacity_sectors) {
        return STFS_ERR_INVALID_ARG;
    }
    if (d->read_only != 0u) {
        return STFS_ERR_DEVICE_WRITE_PROTECTED;
    }
    if (d->fail_write_times != 0 && lba == d->fail_write_lba) {
        if (d->fail_write_times > 0) {
            d->fail_write_times -= 1;
        }
        if (d->fail_write_rc == STFS_ERR_TIMEOUT) {
            *timed_out = 1u;
        }
        return d->fail_write_rc;
    }

    /* ③ 重排：先进挂起队列，攒够/放完再逆序落地。 */
    if (d->reorder_hold > 0u || d->reorder_pending > 0u) {
        if (d->reorder_pending >= TDEV_REORDER_MAX) {
            tdev_reorder_release(d);
        }
        if (d->reorder_pending < TDEV_REORDER_MAX) {
            uint8_t *copy = (uint8_t *)malloc((size_t)count * 512u);

            if (copy == NULL) {
                return STFS_ERR_NO_SPACE;
            }
            memcpy(copy, buf, (size_t)count * 512u);
            d->reorder_q[d->reorder_pending].lba = lba;
            d->reorder_q[d->reorder_pending].count = count;
            d->reorder_q[d->reorder_pending].data = copy;
            d->reorder_pending += 1u;
            d->reorder_hits += 1u;
        }
        if (d->reorder_hold > 0u) {
            d->reorder_hold -= 1u;
        }
        if (d->reorder_hold == 0u && d->reorder_pending >= 2u) {
            tdev_reorder_release(d);
        }
        *sectors_done = count;
        return STFS_OK;
    }

    /* ① 半写：只落 k 个扇区就报错。 */
    if (d->partial_sectors > 0u && lba == d->partial_lba) {
        uint32_t k = (d->partial_sectors < count) ? d->partial_sectors : count;

        if (k > 0u) {
            memcpy(d->image + lba * 512u, buf, (size_t)k * 512u);
        }
        g_tdev_last_hash = tdev_hash32(buf, count * 512u);
        g_tdev_last_buf = buf;
        g_tdev_last_bytes = count * 512u;
        tdev_trace_push(d, lba);
        d->sectors_written += k;
        d->partial_hits += 1u;
        *sectors_done = k;
        if (d->partial_rc == STFS_ERR_TIMEOUT) {
            *timed_out = 1u;
        }
        return d->partial_rc;
    }

    /* ⑤ 字节级撕裂：只落前 m 字节（非 512 倍数即真撕裂），随后按"可能半写"回报。 */
    if (d->tear_bytes > 0u && lba == d->tear_lba) {
        uint32_t m = d->tear_bytes;
        uint32_t bytes = count * 512u;

        if (m > bytes) {
            m = bytes;
        }
        memcpy(d->image + lba * 512u, buf, m);
        g_tdev_last_hash = tdev_hash32(buf, count * 512u);
        g_tdev_last_buf = buf;
        g_tdev_last_bytes = count * 512u;
        tdev_trace_push(d, lba);
        d->sectors_written += m / 512u;
        d->tear_hits += 1u;
        *sectors_done = m / 512u;
        /* 契约（20/safepath.h）：非 OK 且非超时 ⇒ "*sectors_done = 已完成前缀扇区数"。
         * 真撕裂即"前缀少量扇区已落、整笔不可信" ⇒ 报设备自述损坏（40 侧按半写丢弃）。 */
        *timed_out = 0u;
        return STFS_ERR_CORRUPT;
    }

    memcpy(d->image + lba * 512u, buf, (size_t)count * 512u);
    g_tdev_last_hash = tdev_hash32(buf, count * 512u);
        g_tdev_last_buf = buf;
        g_tdev_last_bytes = count * 512u;
    tdev_trace_push(d, lba);
    *sectors_done = count;
    d->sectors_written += count;

    /* ④ 第 N 笔写后掉电：这一笔已应答，然后未 flush 的全部丢失。 */
    if (d->power_cut_after >= 0 && d->media != NULL &&
        (d->write_calls - d->power_cut_base) >= (uint64_t)d->power_cut_after) {
        tdev_cut_power(d);
    }
    return STFS_OK;
}

static stfs_status_t tdev_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    tdev_t *d = (tdev_t *)dev;

    *out_sectors = d->capacity_sectors;
    return STFS_OK;
}

void tdev_init(tdev_t *d, uint8_t *image, uint64_t capacity_sectors)
{
    memset(d, 0, sizeof(*d));
    /* ⑤/① 的 ">0 才启用" 与 ④ 的 "<0 才关" 是刻意的：默认零字节即"钩子全关"，
     * 于是既有用例拿到的是与上一版**逐位相同**的设备。 */
    d->power_cut_after = -1;
    d->image = image;
    d->capacity_sectors = capacity_sectors;
    d->dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    d->dev.magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（20/safepath.h §1c） */
    d->dev.flags = 0u;
    d->dev.cookie = d;
    d->dev.read_sectors = tdev_read;
    d->dev.write_sectors = tdev_write;
    d->dev.capacity_sectors = tdev_capacity;
    /* 2 MiB 写轨迹缓冲走堆：留在 tdev_t 里就会跟着宿主夹具整个压在栈上（task-167）。
     * 每设备一份，隔离语义不变；calloc ⇒ 零初始化，与旧版 tvol_alloc 的 memset 等价。 */
    d->trace_data = (uint8_t (*)[TDEV_TRACE_BYTES])calloc(TDEV_MAX_TRACE,
                                                          TDEV_TRACE_BYTES);
}

void tdev_release(tdev_t *d)
{
    if (d == NULL) {
        return;
    }
    free(d->trace_data);
    d->trace_data = NULL;
    d->trace_count = 0u;
    d->trace_overflow = 0u;
}

void tdev_fail_write(tdev_t *d, uint64_t lba, int64_t times, stfs_status_t rc)
{
    d->fail_write_lba = lba;
    d->fail_write_times = times;
    d->fail_write_rc = rc;
}

void tdev_fail_read(tdev_t *d, uint64_t lba, int64_t times, stfs_status_t rc)
{
    d->fail_read_lba = lba;
    d->fail_read_times = times;
    d->fail_read_rc = rc;
}

void tdev_clear_injection(tdev_t *d)
{
    d->fail_read_times = 0;
    d->fail_write_times = 0;
}

void tdev_poke(tdev_t *d, uint64_t offset, const void *src, uint32_t bytes)
{
    if (offset + bytes <= d->capacity_sectors * 512u) {
        memcpy(d->image + offset, src, bytes);
    }
}

void tdev_peek(const tdev_t *d, uint64_t offset, void *dst, uint32_t bytes)
{
    if (offset + bytes <= d->capacity_sectors * 512u) {
        memcpy(dst, d->image + offset, bytes);
    }
}

void tdev_flip(tdev_t *d, uint64_t offset)
{
    if (offset < d->capacity_sectors * 512u) {
        d->image[offset] = (uint8_t)(d->image[offset] ^ 0xFFu);
    }
}

/* ==========================================================================
 * B4-③ 撕裂写注入钩子（5 条）的实现
 * ========================================================================== */

void tdev_hook_partial_write(tdev_t *d, uint64_t lba, uint32_t sectors, stfs_status_t rc)
{
    if (d == NULL || sectors == 0u) {
        return;
    }
    d->partial_lba = lba;
    d->partial_sectors = sectors;
    d->partial_rc = (rc == STFS_OK) ? STFS_ERR_CORRUPT : rc;
}

void tdev_hook_tear(tdev_t *d, uint64_t lba, uint32_t bytes)
{
    if (d == NULL || bytes == 0u) {
        return;
    }
    d->tear_lba = lba;
    d->tear_bytes = bytes;
}

int tdev_hook_volatile(tdev_t *d)
{
    if (d == NULL) {
        return 0;
    }
    if (d->media == NULL) {
        d->media = (uint8_t *)malloc((size_t)d->capacity_sectors * 512u);
        if (d->media == NULL) {
            return 0;
        }
        /* 承接此刻镜像 = 此刻的持久状态（装上钩子之前的写都算已落盘）。 */
        memcpy(d->media, d->image, (size_t)d->capacity_sectors * 512u);
    }
    d->vol_cache = 1u;
    return 1;
}

void tdev_hook_reorder(tdev_t *d, uint32_t hold)
{
    if (d == NULL) {
        return;
    }
    d->reorder_hold = hold;
}

void tdev_hook_power_cut(tdev_t *d, int64_t after_writes)
{
    if (d == NULL) {
        return;
    }
    d->power_cut_after = after_writes;
    d->power_cut_base = d->write_calls;   /* N 相对 arm 时刻，不相对开机以来 */
}

void tdev_hooks_clear(tdev_t *d)
{
    uint32_t i;

    if (d == NULL) {
        return;
    }
    while (d->reorder_pending > 0u) {
        i = d->reorder_pending - 1u;
        free(d->reorder_q[i].data);
        d->reorder_q[i].data = NULL;
        d->reorder_q[i].lba = 0u;
        d->reorder_q[i].count = 0u;
        d->reorder_pending -= 1u;
    }
    d->reorder_hold = 0u;
    d->partial_sectors = 0u;
    d->partial_rc = STFS_OK;
    d->tear_bytes = 0u;
    d->power_cut_after = -1;
    d->power_dead = 0u;
    d->vol_cache = 0u;
    if (d->media != NULL) {
        memcpy(d->media, d->image, (size_t)d->capacity_sectors * 512u);
        free(d->media);
        d->media = NULL;
    }
}

int tdev_media_flush(tdev_t *d)
{
    if (d == NULL || d->media == NULL) {
        return 0;
    }
    memcpy(d->media, d->image, (size_t)d->capacity_sectors * 512u);
    d->flush_calls += 1u;
    return 1;
}

void tdev_power_cut_now(tdev_t *d)
{
    if (d == NULL || d->power_dead != 0u) {
        return;
    }
    tdev_cut_power(d);
}

void tdev_power_on(tdev_t *d)
{
    if (d == NULL) {
        return;
    }
    /* 上电 = 从介质重新读出：未 flush 的写一律丢失（这与 tdev_cut_power 的口径一致，
     * 只是多覆盖"掉电前还有别的未 flush 写"的情形）。 */
    if (d->media != NULL) {
        memcpy(d->image, d->media, (size_t)d->capacity_sectors * 512u);
    }
    d->power_dead = 0u;
}

const uint8_t *tdev_media_at(const tdev_t *d, uint64_t lba)
{
    const uint8_t *base;

    if (d == NULL || lba >= d->capacity_sectors) {
        return NULL;
    }
    base = (d->media != NULL) ? d->media : d->image;
    return base + lba * 512u;
}
