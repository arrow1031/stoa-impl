/*
 * test_device.h — 包 40 测试用错误注入设备（RAM 镜像 + 定向故障 + 写轨迹）
 * ============================================================================
 *
 * 为什么不复用包 20 / 30 的测试设备：那两个是各自包的**冻结交付面**，
 * 且本包需要的注入面不同——本包要按**具体 LBA** 注入（总账 v1 前缀在固定 LBA），
 * 还要能直接改镜像字节（伪造"手写总账"与篡改校验和）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * include guard 带包号：20/30/40 的测试头曾共用 `STFS_TEST_DEVICE_H`，
 * 同一 TU 同时包含时后者被**静默跳过**（30 早已用 `STFS_TEST30_DEVICE_H`）。
 * 三包统一为 `STFS_TEST<包号>_DEVICE_H`，并由 `verify/check_deps.py` E 段机器强制
 * （跨包同名 guard → FAIL）。见 COORDINATION.md §7 #16。
 */
#ifndef STFS_TEST40_DEVICE_H
#define STFS_TEST40_DEVICE_H

#include "stfs.h"
#include "safepath.h"

#define TDEV_MAX_TRACE 512u
#define TDEV_TRACE_BYTES 4096u   /* 每笔写最多留这么多字节内容（逐版本 diff 用） */
/** B4-③：重排钩子的挂起队列深度（只允许"相邻两笔"级别的乱序，够证伪顺序假设）。 */
#define TDEV_REORDER_MAX 4u

typedef struct tdev {
    stfs_sp_device_t dev;        /* 必须是第一个字段（句柄 = 设备地址） */
    uint8_t *image;              /* capacity_sectors × 512 */
    uint64_t capacity_sectors;
    uint32_t read_only;          /* 设备拒绝任何写（AC-40.10 的只读路径） */

    /* 定向故障注入（-1 = 永久；>0 = 剩余次数） */
    uint64_t fail_read_lba;
    int64_t fail_read_times;
    stfs_status_t fail_read_rc;
    uint64_t fail_write_lba;
    int64_t fail_write_times;
    stfs_status_t fail_write_rc;

    /* ======================================================================
     * B4-③ 撕裂写注入钩子（5 条）。
     *
     * 纪律：**全部旋钮为 0/NULL 时行为与本批之前逐位相同**——既有用例一行不动、
     * 结论不变（判据只增不减）；钩子只由新用例显式装上。
     *
     * 为什么挂在这个替身上：总账 ext↔v1 写序（`ledger.c::led_write_copy`）与
     * CoW 的阶段 C↔D（`cow.c` 新对象→屏障→提交点）都跑在**本包的句柄链**上，
     * 而本包的测试句柄就是这个 `tdev`（`tvol_bind`：`storage.safe.device = &v->dev`）。
     * 钩子必须长在"真被这两条写序穿过"的设备上，否则注入打不到目标。
     * ====================================================================== */
    /* ① 半写：命中 `partial_lba` 的写只落 `partial_sectors` 个扇区就报错
     *    （`partial_sectors > 0` 才启用；`partial_rc` 默认 STFS_ERR_CORRUPT）。
     *    ⇒ 静默半写：介质上留下 k 个新扇区，调用方拿到错误。 */
    uint64_t      partial_lba;
    uint32_t      partial_sectors;
    stfs_status_t partial_rc;

    /* ② 易失缓存：写只进易失视图（`image`）并**立即应答成功**，只有 flush/屏障
     *    才把易失视图整体落到 `media`（= 真正持久的字节）。`media == NULL` ⇒ 未启用。 */
    uint32_t vol_cache;
    uint8_t *media;

    /* ③ 重排：把接下来 `reorder_hold` 笔写挂进队列，释放时**逆序**下发。
     *    ⇒ 设备侧的真实落地顺序被反转（`trace` 记的是**落地**顺序）。 */
    uint32_t reorder_hold;
    uint32_t reorder_pending;
    struct {
        uint64_t lba;
        uint32_t count;
        uint8_t *data;
    } reorder_q[TDEV_REORDER_MAX];

    /* ④ 第 N 笔写后掉电：该笔写被应答后即丢弃**全部未 flush 的写**（易失视图
     *    回落到 `media`），此后一切 I/O 返回 STFS_ERR_NOT_READY。
     *    `power_cut_after < 0` ⇒ 未启用；N 相对 arm 时刻的写计数。 */
    int64_t  power_cut_after;
    uint64_t power_cut_base;
    uint32_t power_dead;

    /* ⑤ 字节级撕裂：命中 `tear_lba` 的写只落前 `tear_bytes` 字节（非 512 倍数即
     *    真撕裂），随后按时序"到点"报超时（`timed_out = 1`，语义 = 可能半写）。 */
    uint64_t tear_lba;
    uint32_t tear_bytes;

    /* 观测（钩子自证有牙：装了就一定被调用过） */
    uint32_t flush_calls;
    uint32_t partial_hits;
    uint32_t tear_hits;
    uint32_t reorder_hits;
    uint32_t power_cuts;

    /* 观测 */
    uint64_t read_calls;
    uint64_t write_calls;
    uint64_t sectors_read;
    uint64_t sectors_written;
    uint64_t trace[TDEV_MAX_TRACE]; /* 写入落在介质上的**起点 LBA**（顺序可断言） */
    uint32_t trace_hash[TDEV_MAX_TRACE];
    /* 该笔写的**内容**（逐版本 diff 用）。**堆上** TDEV_MAX_TRACE 行：以前直接内嵌在
     * tdev_t 里 ⇒ sizeof(tdev_t)=2,107,760 B 全落在声明它的栈帧上（task-167：
     * test_main 峰值 423% / test_capacity 214% of 1 MiB）。仍按设备实例独立：
     * tdev_init 分配（calloc ⇒ 清零，等同旧版 tvol_alloc 的 memset），tdev_release 释放。 */
    uint8_t  (*trace_data)[TDEV_TRACE_BYTES];
    uint32_t trace_bytes[TDEV_MAX_TRACE];
    uint32_t trace_sectors[TDEV_MAX_TRACE]; /* 该笔写请求的扇区数（判「写长度是否递增」） */                  /* 该笔写实际留下的字节数 */ /* 该笔写的**内容指纹**（FNV-1a 32）：判「同一簇被写多次时内容是否相同」 */
    uint32_t trace_count;
    uint32_t trace_overflow;
} tdev_t;

void tdev_init(tdev_t *d, uint8_t *image, uint64_t capacity_sectors);
/** 释放 tdev_init 分配的写轨迹缓冲（tdev_t 在栈上/嵌入宿主结构时由宿主调用）。 */
void tdev_release(tdev_t *d);
/** 对某个 LBA 的写注入故障：times < 0 = 永久；times > 0 = 剩余次数。 */
void tdev_fail_write(tdev_t *d, uint64_t lba, int64_t times, stfs_status_t rc);
void tdev_fail_read(tdev_t *d, uint64_t lba, int64_t times, stfs_status_t rc);
void tdev_clear_injection(tdev_t *d);
/** 直接读写镜像（测试构造/断言用；不计入设备调用统计）。 */
void tdev_poke(tdev_t *d, uint64_t offset, const void *src, uint32_t bytes);
void tdev_peek(const tdev_t *d, uint64_t offset, void *dst, uint32_t bytes);
/** 翻转镜像中某个字节（伪造校验和错误）。 */
void tdev_flip(tdev_t *d, uint64_t offset);

/* ==========================================================================
 * B4-③ 撕裂写注入钩子（5 条）
 *
 * 与上面的 `tdev_fail_write` 的分工：那一档只覆盖"整笔不落盘"，五种`TD_FAIL_*`
 * 都是如此 ⇒ "写了一半""已应答未持久化""相邻两笔重排""第 N 笔掉电"全部无法注入，
 * 于是 ext↔v1 与 C↔D 的写序假设**无法证伪**。这五条补的正是这个缝。
 * ========================================================================== */

/** ① 半写：对 `lba` 的写只落 `sectors` 个扇区（>=1）后报 `rc`（非 OK）。 */
void tdev_hook_partial_write(tdev_t *d, uint64_t lba, uint32_t sectors, stfs_status_t rc);
/** ⑤ 字节级撕裂：对 `lba` 的写只落前 `bytes` 字节（非 512 倍数 = 真撕裂）。 */
void tdev_hook_tear(tdev_t *d, uint64_t lba, uint32_t bytes);
/** ② 易失缓存：启用"写即应答、flush 才持久"（惰性分配介质影子镜像）。 */
int  tdev_hook_volatile(tdev_t *d);
/** ③ 重排：把接下来 `hold` 笔写挂起，释放时逆序下发。 */
void tdev_hook_reorder(tdev_t *d, uint32_t hold);
/** ④ 第 `after_writes` 笔写后掉电（`< 0` = 关）。 */
void tdev_hook_power_cut(tdev_t *d, int64_t after_writes);
/** 关闭全部钩子（保留观测计数；释放介质影子镜像）。既可用例不受影响。 */
void tdev_hooks_clear(tdev_t *d);

/** 设备屏障：把易失视图整体落到介质。返回 1 = 真落了（启用了易失缓存），0 = 无缓存。 */
int  tdev_media_flush(tdev_t *d);
/** ④ 立即掉电（不等第 N 笔写）：丢弃未 flush 的写并停止应答。 */
void tdev_power_cut_now(tdev_t *d);
/** 上电：**镜像回落到介质**（未 flush 的写丢失）+ 清掉电标记。 */
void tdev_power_on(tdev_t *d);
/** 某 LBA 在**介质**上的字节（绕过易失视图；断言"到底持久了没有"用）。 */
const uint8_t *tdev_media_at(const tdev_t *d, uint64_t lba);

#endif /* STFS_TEST40_DEVICE_H */
