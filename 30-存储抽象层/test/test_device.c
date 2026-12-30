/*
 * test_device.c — 测试设备实现（RAM 镜像 + 错误注入 + S.M.A.R.T./事件桩）
 * ============================================================================
 * 超时模拟契约（与包 20 的测试设备一致）：模拟耗时 min(delay, timeout_ms)；
 * delay > timeout 时睡 timeout_ms 后报超时——等价于"平台层到点掐断"。
 */

/* POSIX 特性测试宏须早于任何系统头（严格 C11 下 glibc 默认只暴露 ISO C 声明） */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "test_device.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <windows.h>
#  define TD_SLEEP(ms) Sleep(ms)
#else
#  include <time.h>
static void td_sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}
#  define TD_SLEEP(ms) td_sleep_ms(ms)
#endif

#define TD_SECTOR 512u

static int td_is_bad(const test_device_t *td, uint64_t lba)
{
    uint32_t i;

    for (i = 0; i < td->bad_count; i++) {
        if (td->bad_lba[i] == lba) {
            return 1;
        }
    }
    return 0;
}

static int td_range_has_bad(const test_device_t *td, uint64_t lba, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        if (td_is_bad(td, lba + i)) {
            return 1;
        }
    }
    return 0;
}

static void td_trace(test_device_t *td, uint32_t op, uint64_t lba, uint32_t count)
{
    if (td->trace_count >= TD_TRACE_MAX) {
        return;
    }
    td->trace_op[td->trace_count] = op;
    td->trace_lba[td->trace_count] = lba;
    td->trace_sectors[td->trace_count] = count;
    td->trace_count++;
}

static stfs_status_t td_fail_status(uint32_t mode)
{
    switch (mode) {
    case TD_FAIL_WRITE_PROTECT:
        return STFS_ERR_ACCESS_DENIED;
    case TD_FAIL_GENERIC:
        return STFS_ERR_NOT_READY;
    case TD_FAIL_CORRUPT:
        return STFS_ERR_CORRUPT;
    case TD_FAIL_TIMEOUT:
    default:
        return STFS_ERR_TIMEOUT;
    }
}

static stfs_status_t td_io(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                           uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                           uint32_t *timed_out, int is_write)
{
    test_device_t *td = (test_device_t *)dev->cookie;
    uint32_t delay;
    int fail = 0;

    *sectors_done = 0;
    *timed_out = 0;
    if (is_write) {
        td->write_calls++;
    } else {
        td->read_calls++;
    }
    td_trace(td, is_write ? 1u : 0u, lba, count);

    if (lba >= td->sectors || (uint64_t)count > td->sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    if (is_write != 0) {
        if (td->fail_next_writes > 0u) {
            td->fail_next_writes--;
            fail = 1;
        }
    } else {
        if (td_range_has_bad(td, lba, count)) {
            fail = 1; /* 模拟坏道：读不到（超时） */
        } else if (td->fail_next_reads > 0u) {
            td->fail_next_reads--;
            fail = 1;
        }
    }

    delay = is_write ? td->write_delay_ms : td->read_delay_ms;
    if (delay > 0u) {
        uint32_t sim = (delay > timeout_ms) ? timeout_ms : delay;
        if (sim > 0u) {
            TD_SLEEP(sim);
        }
        if (delay > timeout_ms) {
            *timed_out = 1;
            return STFS_ERR_TIMEOUT;
        }
    }
    if (fail != 0) {
        uint32_t mode = is_write ? td->write_fail_mode : td->read_fail_mode;
        if (!is_write && td_range_has_bad(td, lba, count)) {
            mode = TD_FAIL_TIMEOUT;
        }
        if (mode == TD_FAIL_TIMEOUT) {
            *timed_out = 1;
        }
        return td_fail_status(mode);
    }

    if (is_write != 0) {
        memcpy(td->image + lba * TD_SECTOR, buf, (size_t)count * TD_SECTOR);
        td->sectors_written += count;
    } else {
        memcpy(buf, td->image + lba * TD_SECTOR, (size_t)count * TD_SECTOR);
        td->sectors_read += count;
    }
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t td_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                             uint8_t *buf, uint32_t timeout_ms, uint32_t *sectors_done,
                             uint32_t *timed_out)
{
    return td_io(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t td_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms,
                              uint32_t *sectors_done, uint32_t *timed_out)
{
    /* 测试设备不改动写入缓冲；去 const 只为匹配 L4 的写回调签名。 */
    return td_io(dev, lba, count, (uint8_t *)(void *)buf, timeout_ms, sectors_done,
                 timed_out, 1);
}

static stfs_status_t td_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    test_device_t *td = (test_device_t *)dev->cookie;

    *out_sectors = td->sectors;
    return STFS_OK;
}

stfs_status_t td_init(test_device_t *td, uint64_t sectors)
{
    if (td == NULL || sectors == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(td, 0, sizeof(*td));
    td->image = (uint8_t *)malloc((size_t)sectors * TD_SECTOR);
    if (td->image == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    memset(td->image, 0, (size_t)sectors * TD_SECTOR);
    td->sectors = sectors;
    td->dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    td->dev.magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（20/safepath.h §1c） */
    td->dev.flags = 0;
    td->dev.cookie = td;
    td->dev.read_sectors = td_read;
    td->dev.write_sectors = td_write;
    td->dev.capacity_sectors = td_capacity;
    return STFS_OK;
}

void td_free(test_device_t *td)
{
    if (td == NULL) {
        return;
    }
    if (td->image != NULL) {
        free(td->image);
        td->image = NULL;
    }
}

void td_mk_safe_ctx(const test_device_t *td, stfs_safe_context_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = 4096u;
    out->device = (stfs_handle_t)(uintptr_t)&td->dev;
    out->io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    out->max_depth = STFS_SAFEPATH_MAX_DEPTH;
}

void td_trace_clear(test_device_t *td)
{
    td->trace_count = 0;
    memset(td->trace_op, 0, sizeof(td->trace_op));
    memset(td->trace_lba, 0, sizeof(td->trace_lba));
    memset(td->trace_sectors, 0, sizeof(td->trace_sectors));
}

uint8_t *td_at(test_device_t *td, uint64_t lba)
{
    if (td == NULL || td->image == NULL || lba >= td->sectors) {
        return NULL;
    }
    return td->image + lba * TD_SECTOR;
}

void td_zero(test_device_t *td, uint64_t lba, uint64_t sectors)
{
    uint8_t *p = td_at(td, lba);

    if (p == NULL || sectors == 0u || sectors > td->sectors - lba) {
        return;
    }
    memset(p, 0, (size_t)sectors * TD_SECTOR);
}

void td_add_bad(test_device_t *td, uint64_t lba)
{
    if (td->bad_count >= TD_MAX_BAD) {
        return;
    }
    td->bad_lba[td->bad_count] = lba;
    td->bad_count++;
}

stfs_status_t td_smart_read(void *cookie, stfs_st_smart_attr_t *attrs,
                            uint32_t capacity, uint32_t *count)
{
    test_device_t *td = (test_device_t *)cookie;
    uint32_t n;

    td->smart_read_calls++;
    if (td->smart_not_supported != 0u) {
        return STFS_ERR_NOT_SUPPORTED;
    }
    n = td->attr_count;
    if (n > capacity) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (n > 0u) {
        memcpy(attrs, td->attrs, (size_t)n * sizeof(stfs_st_smart_attr_t));
    }
    *count = n;
    return STFS_OK;
}

stfs_status_t td_notify(void *cookie, uint32_t kind, const stfs_subject_t *subject,
                        uint64_t offset, uint64_t length)
{
    test_device_t *td = (test_device_t *)cookie;

    td->notify_calls++;
    td->last_notify_kind = kind;
    if (subject != NULL) {
        td->last_notify_subject = *subject;
    }
    td->last_notify_offset = offset;
    td->last_notify_length = length;
    if (td->notify_fail != 0u) {
        return STFS_ERR_NOT_READY;
    }
    return STFS_OK;
}
