/*
 * stfs_fixture.c — 统一最小可挂载卷镜像夹具的实现
 * ============================================================================
 * 只用包 20 的冻结布局常量与结构写盘（不自建第二份布局），
 * 另含与包 20 测试设备同族的注入语义（超时/按序失败/写保护）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * POSIX 特性测试宏必须早于**任何**系统头：严格 C11（-std=c11）下 glibc 只暴露
 * ISO C 声明，`nanosleep`/`clock_gettime` 等需要显式请求——否则 CI 的 Linux
 * 主机编译会报 "call to undeclared function 'nanosleep'"。
 * Windows 构建下本段为空操作。
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#include "stfs_fixture.h"
/* 总账扩展记录（v2）的布局归包 40 所有：按 §14.4 用所有者头文件，不手抄布局 */
#include "stfs_meta_layout.h"

#include <stddef.h>

#if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#  include <string.h>
#else
#  include <stddef.h>
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
#endif

#define FX_SECTOR 512u

#ifdef _WIN32
#  include <windows.h>
#  define FX_SLEEP(ms) Sleep(ms)
#elif defined(__unix__) || defined(__APPLE__)
#  include <time.h>
static void fx_sleep_ms(uint32_t ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}
#  define FX_SLEEP(ms) fx_sleep_ms(ms)
#else
#  define FX_SLEEP(ms) ((void)(ms))
#endif

/* ---------------------------------------------------------------- 设备后端 */

static stfs_status_t fx_rw(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                           uint8_t *buf, uint32_t timeout_ms,
                           uint32_t *sectors_done, uint32_t *timed_out, int is_write)
{
    stfs_fx_volume_t *v = (stfs_fx_volume_t *)dev->cookie;
    uint32_t delay;
    int is_event;

    *sectors_done = 0;
    *timed_out = 0;

    if (is_write) {
        v->write_calls++;
        is_event = (lba >= STFS_LAYOUT_EVENT_LOG_LBA &&
                    lba < STFS_LAYOUT_EVENT_BORROW_LBA + STFS_LAYOUT_EVENT_BORROW_SECTORS);
        if (is_event) {
            v->event_write_calls++;
        } else {
            v->data_write_calls++;
        }
        v->last_write_lba = lba;
    } else {
        v->read_calls++;
    }

    delay = is_write ? v->write_delay_ms : v->read_delay_ms;
    if (delay > 0u) {
        uint32_t sim = (delay > timeout_ms) ? timeout_ms : delay;
        if (sim > 0u) {
            FX_SLEEP(sim);
        }
        if (delay > timeout_ms) {
            *timed_out = 1;
            return STFS_ERR_TIMEOUT;
        }
    }

    if (!is_write && v->read_fail_after != 0u && v->read_calls > v->read_fail_after) {
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    if (is_write && v->fail_next_writes > 0u) {
        v->fail_next_writes--;
        if (v->generic_error) {
            return STFS_ERR_NOT_READY;
        }
        if (v->write_protect) {
            return STFS_ERR_ACCESS_DENIED;
        }
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    if (!is_write && v->fail_next_reads > 0u) {
        v->fail_next_reads--;
        if (v->generic_error) {
            return STFS_ERR_NOT_READY;
        }
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }

    if (lba >= v->sectors || (uint64_t)count > v->sectors - lba) {
        return STFS_ERR_INVALID_ARG;
    }
    if (is_write) {
        if (v->write_protect) {
            return STFS_ERR_ACCESS_DENIED;
        }
        memcpy(v->image + lba * FX_SECTOR, buf, (size_t)count * FX_SECTOR);
    } else {
        memcpy(buf, v->image + lba * FX_SECTOR, (size_t)count * FX_SECTOR);
    }
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t fx_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                             uint8_t *buf, uint32_t timeout_ms,
                             uint32_t *sectors_done, uint32_t *timed_out)
{
    return fx_rw(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t fx_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                              const uint8_t *buf, uint32_t timeout_ms,
                              uint32_t *sectors_done, uint32_t *timed_out)
{
    return fx_rw(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                 sectors_done, timed_out, 1);
}

static stfs_status_t fx_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    stfs_fx_volume_t *v = (stfs_fx_volume_t *)dev->cookie;
    *out_sectors = v->sectors;
    return STFS_OK;
}

/* ---------------------------------------------------------------- 写盘助手 */

/* `put_guid_bytes` 已**上收**为 `stfs_fixture.h` 的 `stfs_fx_guid_to_bytes()`
 * （唯一实现点，宿主镜像工具也用它）——此处不再保留第二份。 */

static void put_ledger(stfs_fx_volume_t *v, uint64_t lba, uint64_t txn_id)
{
    stfs_disk_ledger_t led;
    stfs_meta_ledger_ext_t ext;

    memset(&led, 0, sizeof(led));
    led.magic = STFS_LEDGER_MAGIC;
    led.struct_size = (uint32_t)sizeof(led);
    led.version = v->facts.version;
    /* REV:2026-12-02-2 夹具必须镜像写侧后置条件：`stfs_meta_ledger_format` 总把
     * `format_minor` 写成 `STFS_DISK_FORMAT_MINOR_REVERSE_PTR`（= 1，反向指针能力）。
     * 原来这里漏填 ⇒ 手写出来的"当前格式健康卷"其实是 `minor = 0`（旧格式卷），
     * 于是 40 的**只读降级**规则（旧 minor ⇒ 只读挂载）会把合练/e2e 里的"健康卷"判成旧卷，
     * 读写用例集体变只读。夹具是"当前格式"的样本，不是旧格式样本 ⇒ 必须与写侧一致。
     * （与下文 ext.next_obj_id 同一条纪律：镜像写侧后置条件，不只镜像字段布局。） */
    led.format_minor = (uint32_t)STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
    led.cluster_size = v->facts.cluster_size;
    led.boot_entry_count = v->facts.boot_entry_count;
    led.txn_id = txn_id;
    led.checkpoint_cluster = v->facts.checkpoint_cluster;
    led.root_log_cluster = v->facts.root_log_cluster;
    led.crossfile_start_cluster = v->facts.crossfile_start_cluster;
    led.crossfile_clusters = v->facts.crossfile_clusters;
    led.journal_total_bytes = v->facts.journal_total_bytes;
    led.secondary_lba = v->facts.secondary_lba;
    led.boot_table_lba = v->facts.boot_table_lba;
    led.boot_table_backup_lba = v->facts.boot_table_backup_lba;
    led.reserved0 = 0u;
    led.crc32c = stfs_sp_crc32c((const uint8_t *)&led,
                                offsetof(stfs_disk_ledger_t, crc32c));
    memcpy(v->image + lba * FX_SECTOR, &led, sizeof(led));

    /*
     * 总账扩展记录（包 40 的 v2 扩展）：**装载可用性的必要条件**——
     * 缺了它，40 会把该副本判为 primary_corrupt（这正是合练第一次跑出来的事实）。
     * 槽位于总账区第 1 扇区；装载端按"与 v1 的 txn_id 相符"挑槽（双缓冲）。
     */
    memset(&ext, 0, sizeof(ext));
    ext.magic = STFS_META_LEDGER_EXT_MAGIC;
    ext.struct_size = (uint32_t)sizeof(ext);
    ext.version = STFS_META_FORMAT_VERSION;
    /* ★task-35（真 bug，负对照永远算不出 differ 的根因）：夹具漏了 next_obj_id。
     *   库的写侧（40/ledger.c:644）总把它钳到 ≥ STFS_META_OBJ_ID_FIRST；读侧
     *   （ledger.c:497）把 0 当"ID 计数器无效 ⇒ 坏数据"。夹具只按 struct 布局填字段、
     *   没复刻这条**写侧后置条件** ⇒ 样本"字段形状合法但语义违法" ⇒ EXT 校验不过 ⇒
     *   副本被判 invalid ⇒ copies_differ 恒 0。
     *   **测试夹具必须镜像写侧的后置条件，不只是字段布局。** 必须在算 CRC 之前赋值。 */
    ext.next_obj_id = STFS_META_OBJ_ID_FIRST;
    ext.txn_id = txn_id;                                 /* 交叉校验：与 v1 相符 */
    ext.cluster_size = v->facts.cluster_size;            /* 交叉校验 */
    ext.root_log_cluster = v->facts.root_log_cluster;    /* 交叉校验 */
    ext.vol_attrs = 0ull;
    ext.features = 0ull;
    ext.features_ignored = 0ull;
    stfs_fx_guid_to_bytes(ext.fs_type_guid, STFS_GPT_TYPE_GUID); /* 唯一实现点见 fixtures/README */
    {
        uint32_t i;
        for (i = 0u; i < 16u; i++) {
            ext.uuid[i] = (uint8_t)(0x10u + i);
        }
    }
    memcpy(ext.label, "StFS-FIXTURE", 13u);
    /* 表指针全 0：最小夹具不含元数据表（挂载后 tables_present == 0） */
    ext.subject_table_cluster = 0u;
    ext.subject_table_clusters = 0u;
    ext.snapshot_table_cluster = 0u;
    ext.snapshot_table_clusters = 0u;
    ext.subvol_table_cluster = 0u;
    ext.subvol_table_clusters = 0u;
    ext.snapshot_count = 0u;
    ext.subvol_count = 0u;
    ext.boot_stage = 0u;                 /* UEFI 阶段（引导阶段枚举首值） */
    ext.journal_limit_permyriad = 0u;    /* 0 → 取默认 100（1%） */
    ext.created_ns = 1700000000000000000ll;
    ext.epoch = 1ull;
    ext.format_flags = 0u;
    ext.reserved0 = 0u;
    ext.reserved1 = 0u;
    ext.crc32c = stfs_sp_crc32c((const uint8_t *)&ext,
                                offsetof(stfs_meta_ledger_ext_t, crc32c));
    /* v5（task-226）：尾追加字段的独立 CRC（覆盖 [0,280)，含 crc32c 与位图快照指针） */
    ext.crc32c_tail = stfs_sp_crc32c((const uint8_t *)&ext,
                                     offsetof(stfs_meta_ledger_ext_t, crc32c_tail));
    memcpy(v->image + (lba + STFS_META_LEDGER_EXT_SECTOR_OFFSET) * FX_SECTOR,
           &ext, sizeof(ext));
}

static void put_boot_table(stfs_fx_volume_t *v, uint64_t lba)
{
    stfs_disk_boot_table_t bt;
    memset(&bt, 0, sizeof(bt));
    bt.magic = STFS_BOOT_TABLE_MAGIC;
    bt.struct_size = (uint32_t)sizeof(bt);
    bt.entry_count = v->facts.boot_entry_count;
    bt.entries[0].lba = v->facts.kernel_lba;
    bt.entries[0].size_bytes = v->facts.kernel_bytes;
    bt.entries[0].crc32c = v->facts.kernel_crc32c;
    bt.entries[0].role = v->facts.kernel_role;
    bt.entries[1].role = STFS_BOOT_ROLE_UNUSED;
    bt.entries[2].role = STFS_BOOT_ROLE_UNUSED;
    bt.entries[3].role = STFS_BOOT_ROLE_UNUSED;
    bt.reserved0 = 0u;
    bt.crc32c = stfs_sp_crc32c((const uint8_t *)&bt,
                               offsetof(stfs_disk_boot_table_t, crc32c));
    memcpy(v->image + lba * FX_SECTOR, &bt, sizeof(bt));
}

/* 内核文件内容：确定性图案（跨包比对时不依赖时间/随机） */
static void put_kernel(stfs_fx_volume_t *v)
{
    uint32_t i;
    uint8_t *p = v->image + v->facts.kernel_lba * FX_SECTOR;
    for (i = 0; i < (uint32_t)v->facts.kernel_bytes; i++) {
        p[i] = (uint8_t)(i * 7u + 3u);
    }
    v->facts.kernel_crc32c = stfs_sp_crc32c(p, (size_t)v->facts.kernel_bytes);
}

/* ---------------------------------------------------------------- 对外 API */

stfs_status_t stfs_fx_init(stfs_fx_volume_t *v, uint8_t *image, uint64_t bytes,
                           uint32_t cluster_size)
{
    if (v == NULL || image == NULL || bytes == 0u || (bytes % FX_SECTOR) != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cluster_size != 4096u && cluster_size != 16384u && cluster_size != 65536u) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(v, 0, sizeof(*v));
    v->image = image;
    v->image_bytes = bytes;
    v->sectors = bytes / FX_SECTOR;
    v->cluster_size = cluster_size;
    v->dev.struct_size = (uint32_t)sizeof(stfs_sp_device_t);
    v->dev.magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（20/safepath.h §1c） */
    v->dev.cookie = v;
    v->dev.read_sectors = fx_read;
    v->dev.write_sectors = fx_write;
    v->dev.capacity_sectors = fx_capacity;
    return STFS_OK;
}

stfs_status_t stfs_fx_build_minimal(stfs_fx_volume_t *v)
{
    if (v == NULL || v->image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v->sectors < (uint64_t)STFS_FX_BT_BACKUP_LBA + STFS_LAYOUT_LEDGER_SECTORS ||
        v->sectors < (uint64_t)STFS_FX_KERNEL_LBA + (STFS_FX_KERNEL_BYTES / FX_SECTOR)) {
        return STFS_ERR_NO_SPACE; /* 镜像太小，容不下夹具布局 */
    }
    memset(v->image, 0, (size_t)v->image_bytes);
    memset(&v->facts, 0, sizeof(v->facts));
    v->facts.version = STFS_DISK_FORMAT_VERSION;
    v->facts.cluster_size = v->cluster_size;
    v->facts.boot_entry_count = 1u;
    v->facts.txn_primary = 0x1000ull;   /* 健康态：两份一致（半写窗口另设） */
    v->facts.txn_secondary = 0x1000ull;
    v->facts.checkpoint_cluster = 1u;
    v->facts.root_log_cluster = 2u;
    v->facts.crossfile_start_cluster = 4u;
    v->facts.crossfile_clusters = 8u;
    v->facts.journal_total_bytes = 65536ull;
    v->facts.secondary_lba = STFS_FX_SECONDARY_LBA;
    v->facts.boot_table_lba = STFS_LAYOUT_BOOT_TABLE_LBA;
    v->facts.boot_table_backup_lba = STFS_FX_BT_BACKUP_LBA;
    v->facts.kernel_lba = STFS_FX_KERNEL_LBA;
    v->facts.kernel_bytes = STFS_FX_KERNEL_BYTES;
    v->facts.kernel_role = STFS_BOOT_ROLE_KERNEL;

    put_kernel(v);
    return stfs_fx_rewrite_ledgers(v);
}

stfs_status_t stfs_fx_rewrite_ledgers(stfs_fx_volume_t *v)
{
    if (v == NULL || v->image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    put_ledger(v, STFS_LAYOUT_LEDGER_PRIMARY_LBA, v->facts.txn_primary);
    put_ledger(v, v->facts.secondary_lba, v->facts.txn_secondary);
    put_boot_table(v, v->facts.boot_table_lba);
    put_boot_table(v, v->facts.boot_table_backup_lba);
    return STFS_OK;
}

stfs_status_t stfs_fx_corrupt_primary(stfs_fx_volume_t *v)
{
    if (v == NULL || v->image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 改结构体内一个字节 → CRC32C 必不过（触发降级链，而不是"恰好还合法"） */
    v->image[(uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * FX_SECTOR + 10u] ^= 0xFFu;
    return STFS_OK;
}

stfs_status_t stfs_fx_corrupt_secondary(stfs_fx_volume_t *v)
{
    if (v == NULL || v->image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    v->image[v->facts.secondary_lba * FX_SECTOR + 10u] ^= 0xFFu;
    return STFS_OK;
}

stfs_status_t stfs_fx_set_txn(stfs_fx_volume_t *v, uint64_t primary, uint64_t secondary)
{
    if (v == NULL || v->image == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    v->facts.txn_primary = primary;
    v->facts.txn_secondary = secondary;
    return stfs_fx_rewrite_ledgers(v);
}

void stfs_fx_reset_counters(stfs_fx_volume_t *v)
{
    v->read_calls = 0u;
    v->write_calls = 0u;
    v->data_write_calls = 0u;
    v->event_write_calls = 0u;
    v->last_write_lba = 0u;
    v->read_delay_ms = 0u;
    v->write_delay_ms = 0u;
    v->fail_next_reads = 0u;
    v->fail_next_writes = 0u;
    v->read_fail_after = 0u;
    v->write_protect = 0;
    v->generic_error = 0;
}

void stfs_fx_mk_safe_ctx(const stfs_fx_volume_t *v, stfs_safe_context_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->cluster_size = v->cluster_size;
    out->device = (stfs_handle_t)(uintptr_t)&v->dev;
    out->io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    out->max_depth = STFS_SAFEPATH_MAX_DEPTH;
}
