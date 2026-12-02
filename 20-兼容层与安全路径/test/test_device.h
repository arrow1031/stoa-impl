/*
 * test_device.h — 测试用错误注入设备 + 合法卷镜像构建器（仅测试使用）
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径` test/。
 * 允许使用堆分配（禁令只约束安全路径核心实现）。
 */

#ifndef STFS_TEST20_DEVICE_H
#define STFS_TEST20_DEVICE_H

#include "safepath.h"
#include "stfs_disk_layout.h"
/*
 * 最小卷参数与摆放：**以共享夹具为唯一来源**（`verify/fixtures/stfs_fixture.h`，
 * 见 `COORDINATION.md` §4.1 U3）。原先本文件与夹具各写一套同值字面量，
 * 两处漂移时跨包比对会"对不上"——现在名字保留（`test_main.c` 零改动），
 * 值由夹具给出。
 */
#include "stfs_fixture.h"

#define TD_VOLUME_SECTORS    STFS_FX_VOLUME_SECTORS   /* 128 MiB */
#define TD_SECONDARY_LBA     STFS_FX_SECONDARY_LBA    /* 夹具的测试侧独立复算值 */
#define TD_BT_BACKUP_LBA     STFS_FX_BT_BACKUP_LBA
#define TD_KERNEL_LBA        STFS_FX_KERNEL_LBA
#define TD_KERNEL_BYTES      STFS_FX_KERNEL_BYTES     /* 3 扇区 */
#define TD_SCRATCH_LBA       200000u                  /* 本包写测试专用空地，与夹具无关 */

typedef struct test_device {
    stfs_sp_device_t dev;          /* 传给 ctx->device 的描述符（嵌在首位） */

    uint8_t *image;                /* RAM 卷镜像 */
    uint64_t sectors;

    /* —— 注入旋钮 —— */
    uint32_t read_delay_ms;        /* 每次读的模拟耗时（> timeout 时模拟到点掐断） */
    uint32_t write_delay_ms;       /* 每次写的模拟耗时 */
    uint32_t fail_next_reads;      /* 接下来 N 次读失败（超时模式或写保护模式） */
    uint32_t fail_next_writes;     /* 接下来 N 次写失败 */
    uint32_t fail_appends;         /* 接下来 N 次"事件区写"失败 */
    uint32_t read_fail_after;      /* 0=关闭；否则第 read_fail_after 次成功读之后的读超时 */
    int      inject_write_protect; /* 1 = 注入失败返回 ACCESS_DENIED；0 = 模拟超时 */
    int      inject_generic_error; /* 1 = 注入失败返回 STFS_ERR_NOT_READY（非超时/非写保护） */

    /* —— 观测计数 —— */
    uint32_t read_calls;
    uint32_t write_calls;          /* 全部写调用（含事件区） */
    uint32_t data_write_calls;     /* 非事件区的写调用 */
    uint32_t event_write_calls;    /* 事件区写调用 */
    uint64_t last_event_lba;
} test_device_t;

/* 建设备（RAM 镜像清零）。失败返回错误码。 */
stfs_status_t td_init(test_device_t *td, uint64_t sectors);
void td_free(test_device_t *td);

/* 写入一份合法卷：主/副总账、引导表主/副、内核文件。 */
void td_build_volume(test_device_t *td);

/*
 * 同上，但整卷**相对镜像起点平移 base_lba 个扇区**——用于"卷躺在分区里"的
 * 按偏移打开用例（加性扩展，S2）。总账里记录的字段仍是**卷内相对 LBA**
 * （这正是"偏移打开与偏移 0 打开得到同一份事实"的前提）。
 */
void td_build_volume_at(test_device_t *td, uint64_t base_lba);

/* 便捷：填一个合法的 stfs_safe_context_t。 */
void td_mk_ctx(const test_device_t *td, stfs_safe_context_t *out);

#endif /* STFS_TEST20_DEVICE_H */
