/*
 * test_device.h — 测试用错误注入设备 + S.M.A.R.T./事件回调桩（仅测试使用）
 * ============================================================================
 * 归属：开发包 `30-存储抽象层` test/。
 *
 * 为什么本包自建一套而不是复用 20 包的 `test/test_device.c`：
 *   - 包 20 的测试设备是**它自己的**冻结交付面（20 包已冻结，不得为其加旋钮）；
 *   - 包 30 需要的注入面不同：坏道列表（永久读失败）、LBA 轨迹（AC-30.8 的顺序
 *     断言）、S.M.A.R.T. 属性注入、事件回调计数。
 * 结构照 20 包的做法：RAM 镜像 + 旋钮 + 观测计数（见 20 包的 test/test_device.c）。
 *
 * 允许使用堆分配（禁令只约束实现核心，不约束测试）。
 */

#ifndef STFS_TEST30_DEVICE_H
#define STFS_TEST30_DEVICE_H

#include "storage.h"
#include "stfs_fixture.h"   /* 卷参数**唯一来源**（共享夹具）：本包不再自带同值字面量 */

/**
 * 测试卷大小：取共享夹具的卷参数（`10-公共约定` §14 / 协同文件 U3）。
 *
 * 值未变（仍 128 MiB）——收敛的是**来源**，不是数值：
 * 三处同值字面量（夹具、20 包测试、本包测试）曾各写一遍，夹具才是唯一权威；
 * 名字保留（`TD_*`）以免动 `test_main.c`。
 */
#define TD_VOLUME_SECTORS STFS_FX_VOLUME_SECTORS

#define TD_MAX_BAD 8u
#define TD_TRACE_MAX 64u
#define TD_MAX_ATTRS 16u

/* 注入的失败形态 */
#define TD_FAIL_TIMEOUT 0        /* 模拟到点掐断（STFS_ERR_TIMEOUT） */
#define TD_FAIL_WRITE_PROTECT 1  /* 模拟介质写保护（STFS_ERR_ACCESS_DENIED） */
#define TD_FAIL_GENERIC 2        /* 模拟一般错误（STFS_ERR_NOT_READY） */
#define TD_FAIL_CORRUPT 3        /* 模拟设备自报损坏（STFS_ERR_CORRUPT） */

typedef struct test_device {
    stfs_sp_device_t dev;         /* 传给 ctx->safe.device 的描述符（嵌在首位） */

    uint8_t *image;               /* RAM 卷镜像 */
    uint64_t sectors;

    /* —— 注入旋钮 —— */
    uint32_t read_delay_ms;
    uint32_t write_delay_ms;
    uint32_t fail_next_reads;     /* 接下来 N 次读失败 */
    uint32_t fail_next_writes;    /* 接下来 N 次写失败 */
    uint32_t read_fail_mode;      /* TD_FAIL_* */
    uint32_t write_fail_mode;     /* TD_FAIL_* */
    uint64_t bad_lba[TD_MAX_BAD]; /* 永久读失败的 LBA（模拟坏道，可被重扫发现） */
    uint32_t bad_count;

    /* —— S.M.A.R.T. 注入 —— */
    stfs_st_smart_attr_t attrs[TD_MAX_ATTRS];
    uint32_t attr_count;
    uint32_t smart_not_supported; /* 1 = 回调返回 STFS_ERR_NOT_SUPPORTED */
    uint32_t smart_read_calls;

    /* —— 低优先事件回调观测 —— */
    uint32_t notify_calls;
    uint32_t notify_fail;         /* 1 = 回调返回 STFS_ERR_NOT_READY */
    uint32_t last_notify_kind;
    stfs_subject_t last_notify_subject;
    uint64_t last_notify_offset;
    uint64_t last_notify_length;

    /* —— 观测计数 —— */
    uint32_t read_calls;
    uint32_t write_calls;
    uint64_t sectors_read;
    uint64_t sectors_written;
    uint32_t trace_count;
    uint32_t trace_op[TD_TRACE_MAX];      /* 0 = 读，1 = 写 */
    uint64_t trace_lba[TD_TRACE_MAX];
    uint32_t trace_sectors[TD_TRACE_MAX];
} test_device_t;

/** 建设备（镜像清零）。失败返回错误码。 */
stfs_status_t td_init(test_device_t *td, uint64_t sectors);
void td_free(test_device_t *td);

/** 填一个合法的 stfs_safe_context_t（device 指向本设备）。 */
void td_mk_safe_ctx(const test_device_t *td, stfs_safe_context_t *out);

/** 清空 LBA 轨迹（AC-30.8 前调用）。 */
void td_trace_clear(test_device_t *td);

/** 直接拿到某 LBA 的镜像指针（用于绕过存储层篡改/清空，如 AC-30.2 / AC-30.4）。 */
uint8_t *td_at(test_device_t *td, uint64_t lba);
/** 把 [lba, lba+sectors) 清零。 */
void td_zero(test_device_t *td, uint64_t lba, uint64_t sectors);
/** 标记一个永久坏扇区（模拟坏道）。 */
void td_add_bad(test_device_t *td, uint64_t lba);

/** 宿主胶水桩：S.M.A.R.T. 读取与低优先事件上报。 */
stfs_status_t td_smart_read(void *cookie, stfs_st_smart_attr_t *attrs,
                            uint32_t capacity, uint32_t *count);
stfs_status_t td_notify(void *cookie, uint32_t kind, const stfs_subject_t *subject,
                        uint64_t offset, uint64_t length);

#endif /* STFS_TEST30_DEVICE_H */
