/*
 * test_device.c — 测试设备实现（RAM 镜像 + 错误注入 + 卷构建器）
 * ============================================================================
 * 超时模拟契约：模拟耗时 min(delay, timeout_ms)；delay > timeout 时
 * 睡 timeout_ms 后报超时——等价于"平台层到点掐断"的真实观感。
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
/* nanosleep 属 POSIX.1-2001；usleep 在 _POSIX_C_SOURCE=200809L 下已不可见 */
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

static int td_is_event_lba(uint64_t lba)
{
    uint64_t lo = STFS_LAYOUT_EVENT_LOG_LBA;
    uint64_t hi = STFS_LAYOUT_EVENT_BORROW_LBA + STFS_LAYOUT_EVENT_BORROW_SECTORS;
    return lba >= lo && lba < hi;
}

static stfs_status_t td_rw(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                           uint8_t *buf, uint32_t timeout_ms,
                           uint32_t *sectors_done, uint32_t *timed_out,
                           int is_write)
{
    test_device_t *td = (test_device_t *)dev->cookie;
    uint32_t delay;
    int is_event;

    *sectors_done = 0;
    *timed_out = 0;

    if (is_write) {
        td->write_calls++;
        is_event = td_is_event_lba(lba);
        if (is_event) {
            td->event_write_calls++;
            td->last_event_lba = lba;
        } else {
            td->data_write_calls++;
        }
    } else {
        td->read_calls++;
        is_event = 0;
    }

    /* 模拟耗时 / 到点掐断 */
    delay = is_write ? td->write_delay_ms : td->read_delay_ms;
    if (delay > 0) {
        uint32_t sim = delay > timeout_ms ? timeout_ms : delay;
        if (sim > 0) {
            TD_SLEEP(sim);
        }
        if (delay > timeout_ms) {
            *timed_out = 1;
            return STFS_ERR_TIMEOUT;
        }
    }

    /* 事件区写注入（优先于普通写注入） */
    if (is_write && is_event && td->fail_appends > 0) {
        td->fail_appends--;
        if (td->inject_generic_error) {
            return STFS_ERR_NOT_READY;
        }
        if (td->inject_write_protect) {
            return STFS_ERR_ACCESS_DENIED;
        }
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    /* 顺序失败注入：第 read_fail_after 次成功读之后一律超时 */
    if (!is_write && td->read_fail_after != 0 && td->read_calls > td->read_fail_after) {
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    if (is_write && td->fail_next_writes > 0) {
        td->fail_next_writes--;
        if (td->inject_generic_error) {
            return STFS_ERR_NOT_READY;
        }
        if (td->inject_write_protect) {
            return STFS_ERR_ACCESS_DENIED;
        }
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    if (!is_write && td->fail_next_reads > 0) {
        td->fail_next_reads--;
        if (td->inject_generic_error) {
            return STFS_ERR_NOT_READY;
        }
        if (td->inject_write_protect) {
            return STFS_ERR_ACCESS_DENIED;
        }
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }

    /* 正常执行 */
    if (lba >= td->sectors || (uint64_t)count > td->sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    if (is_write) {
        memcpy(td->image + lba * TD_SECTOR, buf, (size_t)count * TD_SECTOR);
    } else {
        memcpy(buf, td->image + lba * TD_SECTOR, (size_t)count * TD_SECTOR);
    }
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t td_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                             uint8_t *buf, uint32_t timeout_ms,
                             uint32_t *sectors_done, uint32_t *timed_out)
{
    return td_rw(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t td_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms,
                              uint32_t *sectors_done, uint32_t *timed_out)
{
    return td_rw(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                 sectors_done, timed_out, 1);
}

static stfs_status_t td_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    test_device_t *td = (test_device_t *)dev->cookie;
    *out_sectors = td->sectors;
    return STFS_OK;
}

stfs_status_t td_init(test_device_t *td, uint64_t sectors)
{
    memset(td, 0, sizeof(*td));
    td->sectors = sectors;
    td->image = (uint8_t *)calloc(1, (size_t)(sectors * TD_SECTOR));
    if (td->image == NULL) {
        return STFS_ERR_NOT_READY;
    }
    td->dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    td->dev.magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（safepath.h §1c） */
    td->dev.cookie = td;
    td->dev.read_sectors = td_read;
    td->dev.write_sectors = td_write;
    td->dev.capacity_sectors = td_capacity;
    return STFS_OK;
}

void td_free(test_device_t *td)
{
    free(td->image);
    td->image = NULL;
}

/* ------------------------------------------------------------------ */
/* 卷构建器                                                            */
/* ------------------------------------------------------------------ */

static void put_ledger(uint8_t *image, uint64_t lba, uint64_t txn_id,
                       uint64_t secondary_lba, uint64_t bt_lba, uint64_t bt_backup_lba)
{
    stfs_disk_ledger_t led;
    memset(&led, 0, sizeof(led));
    led.magic = STFS_LEDGER_MAGIC;
    led.struct_size = (uint32_t)sizeof(led);
    led.version = STFS_DISK_FORMAT_VERSION;
    led.cluster_size = 4096u;
    led.boot_entry_count = 1u;
    led.txn_id = txn_id;
    led.checkpoint_cluster = 100u;
    led.root_log_cluster = 200u;
    led.crossfile_start_cluster = 300u;
    led.crossfile_clusters = 400u;
    led.journal_total_bytes = 0x10000ull;
    led.secondary_lba = secondary_lba;
    led.boot_table_lba = bt_lba;
    led.boot_table_backup_lba = bt_backup_lba;
    led.reserved0 = 0;
    led.crc32c = stfs_sp_crc32c((const uint8_t *)&led,
                                offsetof(stfs_disk_ledger_t, crc32c));
    memcpy(image + lba * TD_SECTOR, &led, sizeof(led));
}

static void put_boot_table(uint8_t *image, uint64_t lba,
                           const stfs_safe_boot_entry_t *entries, uint32_t count)
{
    stfs_disk_boot_table_t bt;
    uint32_t i;
    memset(&bt, 0, sizeof(bt));
    bt.magic = STFS_BOOT_TABLE_MAGIC;
    bt.struct_size = (uint32_t)sizeof(bt);
    bt.entry_count = count;
    for (i = 0; i < 4u; i++) {
        if (i < count) {
            bt.entries[i] = entries[i];
        } else {
            memset(&bt.entries[i], 0, sizeof(bt.entries[i]));
            bt.entries[i].role = STFS_BOOT_ROLE_UNUSED;
        }
    }
    bt.reserved0 = 0;
    bt.crc32c = stfs_sp_crc32c((const uint8_t *)&bt,
                               offsetof(stfs_disk_boot_table_t, crc32c));
    memcpy(image + lba * TD_SECTOR, &bt, sizeof(bt));
}

static uint32_t put_kernel(uint8_t *image, uint64_t lba, uint32_t size)
{
    uint32_t i;
    for (i = 0; i < size; i++) {
        image[lba * TD_SECTOR + i] = (uint8_t)(i * 7u + 3u);
    }
    return stfs_sp_crc32c(image + lba * TD_SECTOR, size);
}

void td_build_volume_at(test_device_t *td, uint64_t base_lba)
{
    stfs_safe_boot_entry_t entries[4];
    uint32_t kernel_crc;

    memset(td->image, 0, (size_t)(td->sectors * TD_SECTOR));

    /* 主总账（txn_id=0x1111）与副总账（txn_id=0x2222，用于区分降级来源） */
    put_ledger(td->image, base_lba + STFS_LAYOUT_LEDGER_PRIMARY_LBA, 0x1111ull,
               TD_SECONDARY_LBA, STFS_LAYOUT_BOOT_TABLE_LBA, TD_BT_BACKUP_LBA);
    put_ledger(td->image, base_lba + TD_SECONDARY_LBA, 0x2222ull,
               TD_SECONDARY_LBA, STFS_LAYOUT_BOOT_TABLE_LBA, TD_BT_BACKUP_LBA);

    /* 内核文件 + 引导文件表（主/副同内容）；表里记的 LBA 仍是**卷内相对值** */
    kernel_crc = put_kernel(td->image, base_lba + TD_KERNEL_LBA, TD_KERNEL_BYTES);
    memset(entries, 0, sizeof(entries));
    entries[0].lba = TD_KERNEL_LBA;
    entries[0].size_bytes = TD_KERNEL_BYTES;
    entries[0].crc32c = kernel_crc;
    entries[0].role = STFS_BOOT_ROLE_KERNEL;
    put_boot_table(td->image, base_lba + STFS_LAYOUT_BOOT_TABLE_LBA, entries, 1u);
    put_boot_table(td->image, base_lba + TD_BT_BACKUP_LBA, entries, 1u);
}

void td_build_volume(test_device_t *td)
{
    td_build_volume_at(td, 0u);
}

void td_mk_ctx(const test_device_t *td, stfs_safe_context_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = 4096u;
    out->device = (stfs_handle_t)(uintptr_t)&td->dev;
    out->io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    out->max_depth = STFS_SAFEPATH_MAX_DEPTH;
}
