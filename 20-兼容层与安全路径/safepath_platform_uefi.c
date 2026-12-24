/*
 * safepath_platform_uefi.c — UEFI 平台包装（EFI_BLOCK_IO_PROTOCOL）
 * ============================================================================
 *
 * 归属：开发包 `20-兼容层与安全路径`（交付物：safepath_platform_uefi.c）。
 * 同一套安全路径逻辑，两层薄包装——本文件是固件侧那一层（设计稿 §13.3）。
 * 目标：零 EDK2 头依赖（自含最小 EFI 类型），可被 B0 的 .efi 直接链接。
 *
 * ── 超时语义的诚实说明（开发包 20 AC-20.2 在 UEFI 侧的边界）────────────────
 * EFI_BLOCK_IO 的 Read/WriteBlocks 是**同步**调用：一旦进入固件驱动，
 * 引导环境没有任何机制能在 100ms 到点时抢占它。因此本包装的超时是
 * **事后检测**：调用前 SetTimer(相对 100ms)，返回后 CheckEvent——
 * 若定时器已触发则如实置 timed_out=1 并返回 STFS_ERR_TIMEOUT。
 * 契约上"超时必然返回错误"成立；" wall-clock 阻塞不超过 100ms"在 UEFI
 * 同步 BlockIo 下**不可能成立**，这是固件接口的能力边界，不是本包装的选择。
 * 真正的到点必返由用户态包装（Overlapped+CancelIoEx）实现。若宿主不提供
 * timer_fns，则 timed_out 恒为 0（能力缺失可见，不伪造）。
 *
 * ── 4Kn 媒体（BlockSize > 512）────────────────────────────────────────────
 * 读取：跨块边缘经 4 KiB 栈缓冲逐块搬运，任意 512 B 扇区范围可读。
 * 写入：**要求块对齐**——4Kn 上的部分块写需要读-改-写，会把撕裂半径扩大到
 * 相邻数据，安全路径不做 RMW。v1 布局中事件记录按 512 B 扇区粒度落盘，
 * 因此 4Kn 媒体上的事件追加将得到 INVALID_ARG（可见失败）；4Kn 支持待
 * 格式 v2 调整事件区粒度后开启（记录于包 README）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "safepath.h"
#include "safepath_uefi_types.h"

/* memcpy/memset 的来源由 safepath.h 统一处理（freestanding 下无 <string.h>） */
#include <stddef.h>

#define STFS_SP_SECTOR_SIZE 512u

/* ==========================================================================
 * 布局静态锁定（类型定义见 safepath_uefi_types.h）：
 * 任何 ABI 漂移在编译期失败，而不是运行期读错函数指针。
 * 成员序：Revision, Media, Reset, ReadBlocks, WriteBlocks, FlushBlocks。
 *
 * ⚠ 右侧的偏移**字面量取自 UEFI 规范**，不是从本文件的结构体推出来的。
 *   两边不一致时：**改结构体**，永远不要改这里的常数来"让它过"。
 *   反例（已发生）：`LastBlock` 曾写成偏移 20 并配一条 `== 20` 的断言——
 *   断言与结构体同源 ⇒ 自洽但错误，真固件里容量读成 1 块。见 uefi_types.h 修订说明。
 * ========================================================================== */

STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_t, media) == 8, "BlockIo.media 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_t, reset) == 16, "BlockIo.Reset 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_t, read_blocks) == 24, "BlockIo.ReadBlocks 偏移必须为 24");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_t, write_blocks) == 32, "BlockIo.WriteBlocks 偏移必须为 32");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_t, flush_blocks) == 40, "BlockIo.FlushBlocks 偏移必须为 40");
STFS_STATIC_ASSERT(sizeof(stfs_efi_block_io_t) == 48, "BlockIo 结构必须为 48 字节");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, media_id) == 0, "BlockIoMedia.MediaId 偏移必须为 0");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, removable_media) == 4, "BlockIoMedia.RemovableMedia 偏移必须为 4");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, present_media) == 5, "BlockIoMedia.MediaPresent 偏移必须为 5");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, logical_partition) == 6, "BlockIoMedia.LogicalPartition 偏移必须为 6");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, read_only) == 7, "BlockIoMedia.ReadOnly 偏移必须为 7");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, write_caching) == 8, "BlockIoMedia.WriteCaching 偏移必须为 8");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, block_size) == 12, "BlockIoMedia.BlockSize 偏移必须为 12");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, io_align) == 16, "BlockIoMedia.IoAlign 偏移必须为 16");
STFS_STATIC_ASSERT(offsetof(stfs_efi_block_io_media_t, last_block) == 24, "BlockIoMedia.LastBlock 偏移必须为 24（EFI_LBA=UINT64）");

/* --------------------------------------------------------------------------
 * EFI 状态码字面量**取自规范**（UEFI 2.x EFI_STATUS 表），与上一条 media 布局同一纪律：
 * 右侧常数的出处是**规范**，不是本文件/本项目的实现。
 *
 * 反例（已发生，B0 流真固件验收发现）：`STFS_EFI_TIMEOUT` 曾写 **15**、`STFS_EFI_MEDIA_CHANGED`
 * 曾写 **11** —— 15 其实是 `EFI_ACCESS_DENIED`、11 是 `EFI_VOLUME_FULL`。后果：
 * `s == STFS_EFI_TIMEOUT` **永不命中真超时**（真值 18 ⇒ 落通用分支报成 DEVICE_ERROR），
 * 且真 ACCESS_DENIED/VOLUME_FULL 被误判成"超时/换介质"。**只在真固件特定分支现形**。
 * 规范值：INVALID_PARAMETER=2、NOT_READY=6、DEVICE_ERROR=7、WRITE_PROTECTED=8、
 * VOLUME_FULL=11、NO_MEDIA=12、MEDIA_CHANGED=13、ACCESS_DENIED=15、TIMEOUT=18。
 * -------------------------------------------------------------------------- */
STFS_STATIC_ASSERT(STFS_EFI_INVALID_PARAMETER == STFS_EFIERR(2u), "EFI_INVALID_PARAMETER 必须为规范值 2");
STFS_STATIC_ASSERT(STFS_EFI_NOT_READY == STFS_EFIERR(6u), "EFI_NOT_READY 必须为规范值 6");
STFS_STATIC_ASSERT(STFS_EFI_DEVICE_ERROR == STFS_EFIERR(7u), "EFI_DEVICE_ERROR 必须为规范值 7");
STFS_STATIC_ASSERT(STFS_EFI_WRITE_PROTECTED == STFS_EFIERR(8u), "EFI_WRITE_PROTECTED 必须为规范值 8");
STFS_STATIC_ASSERT(STFS_EFI_VOLUME_FULL == STFS_EFIERR(11u), "EFI_VOLUME_FULL 必须为规范值 11");
STFS_STATIC_ASSERT(STFS_EFI_NO_MEDIA == STFS_EFIERR(12u), "EFI_NO_MEDIA 必须为规范值 12");
STFS_STATIC_ASSERT(STFS_EFI_MEDIA_CHANGED == STFS_EFIERR(13u), "EFI_MEDIA_CHANGED 必须为规范值 13");
STFS_STATIC_ASSERT(STFS_EFI_ACCESS_DENIED == STFS_EFIERR(15u), "EFI_ACCESS_DENIED 必须为规范值 15");
STFS_STATIC_ASSERT(STFS_EFI_TIMEOUT == STFS_EFIERR(18u), "EFI_TIMEOUT 必须为规范值 18");
/*
 * `EFI_SUCCESS` 也是**规范值**（= 0），必须与上面九条同口径锁住：
 * 它是 `s == STFS_EFI_SUCCESS` 这类"定时事件已触发"判定的右值（见下面 `check_event`），
 * 一旦被写成非 0，事后超时检测会**静默失效**（永不判超时）——与 `TIMEOUT` 那次同型。
 */
STFS_STATIC_ASSERT(STFS_EFI_SUCCESS == 0, "EFI_SUCCESS 必须为规范值 0");

/* --------------------------------------------------------------------------
 * 事件类型 / TPL / 定时器类型字面量**取自 UEFI 规范**（UEFI 2.x）：
 *   · `EVT_TIMER`      = 0x80000000（事件类型位，规范 `EVT_TIMER`）
 *   · `TPL_CALLBACK`   = 8（任务优先级，规范 `TPL_CALLBACK`）
 *   · `TimerRelative`  = 0（定时器类型，规范 `EFI_TIMER_RELATIVE`）
 *
 * 这三条是"**字面量不取自规范**"这一病根的**同一处残余**（前两次已造成真机缺陷：
 * `last_block` 偏移 20→24 的容量误读、`TIMEOUT` 15→18 / `MEDIA_CHANGED` 11→13 的误判）。
 * 它们此前**没有任何"以求值对拍"的断言**（只有结构偏移与状态码族被锁住）。
 * 后果同型且**只在真固件现形**：`create_event` 的类型位写错 ⇒ 事件根本不会被投递，
 * `SetTimer`/`CheckEvent` 的返回值判定随之失真，而宿主侧假实现照抄同一常量 ⇒ 用例全绿。
 *
 * 右侧字面量一律**照规范书写**；与实现不一致时**改常量**，永不改这里的右值。
 * 机械保证（将来新增常量漏锁会红）见 `20-兼容层与安全路径/build.py` 的
 * `check_spec_constant_locks()`（本头里**每个**规范常量都必须有一条取值对拍断言）。
 * -------------------------------------------------------------------------- */
STFS_STATIC_ASSERT(STFS_EVT_TIMER == 0x80000000u, "EVT_TIMER 必须为规范值 0x80000000");
STFS_STATIC_ASSERT(STFS_TPL_CALLBACK == 8u, "TPL_CALLBACK 必须为规范值 8");
STFS_STATIC_ASSERT(STFS_TIMER_RELATIVE == 0u, "TimerRelative 必须为规范值 0");

static stfs_status_t stfs_sp_uefi_map(stfs_efi_status_t s)
{
    if (!STFS_EFI_IS_ERROR(s)) {
        return STFS_OK;
    }
    if (s == STFS_EFI_WRITE_PROTECTED) {
        return STFS_ERR_READ_ONLY; /* 写路径由核心映射为 DEVICE_WRITE_PROTECTED */
    }
    if (s == STFS_EFI_TIMEOUT) {
        return STFS_ERR_TIMEOUT;
    }
    if (s == STFS_EFI_NO_MEDIA || s == STFS_EFI_MEDIA_CHANGED || s == STFS_EFI_NOT_READY) {
        return STFS_ERR_NOT_READY;
    }
    return STFS_ERR_CORRUPT; /* 固件设备错误一律保守处理 */
}

/* ==========================================================================
 * 设备后端实现
 * ========================================================================== */

static stfs_status_t stfs_sp_uefi_io(stfs_sp_device_t *dev, uint64_t lba,
                                     uint32_t count, uint8_t *buf,
                                     uint32_t timeout_ms,
                                     uint32_t *sectors_done, uint32_t *timed_out,
                                     int is_write)
{
    stfs_sp_uefi_ctx_t *uc = (stfs_sp_uefi_ctx_t *)dev->cookie;
    stfs_efi_block_io_t *bio;
    STFS_ALIGN8 uint8_t blk[4096]; /* 单块中转缓冲：spb ≤ 8 ⇒ spb*512 ≤ 4096 */
    uint64_t pos, remaining;
    uint8_t *dst;
    stfs_status_t rc = STFS_OK;
    int armed;

    *sectors_done = 0;
    *timed_out = 0;
    if (uc->media_read_only && is_write) {
        return STFS_ERR_READ_ONLY;
    }
    if (lba > (UINT64_MAX >> 9) || uc->sectors_per_block == 0) {
        return STFS_ERR_INVALID_ARG;
    }
    if (is_write && uc->sectors_per_block > 1 &&
        ((lba % uc->sectors_per_block) != 0 || (count % uc->sectors_per_block) != 0)) {
        return STFS_ERR_INVALID_ARG; /* 4Kn 写入不做读改写（见文件头说明） */
    }

    bio = (stfs_efi_block_io_t *)uc->bio;
    pos = lba;
    remaining = (uint64_t)count;
    dst = buf;
    if (uc->have_timer) {
        stfs_efi_status_t st = uc->timer_fns.set_timer(uc->timer_event, STFS_TIMER_RELATIVE,
                                                       (uint64_t)timeout_ms * 10000u /* 100ns */);
        if (STFS_EFI_IS_ERROR(st)) {
            /* 宿主**提供了**定时服务却设不上：明确报错，**不静默降级**（纪律三）。
             * 静默 `armed = 0` 会让"事后超时检测"整条失效——那正是本包装的超时语义所在。
             * 来源：整体化代码审计发现（`交接报告/代码审计-2026-09-26.md` #7）。 */
            return stfs_sp_uefi_map(st);
        }
        armed = 1;
    } else {
        armed = 0; /* 宿主未提供定时服务：`stfs_sp_uefi_attach` 已拒绝过，这里保守置 0 */
    }

    while (remaining > 0) {
        uint32_t spb = uc->sectors_per_block;
        if (pos % spb == 0 && remaining >= spb) {
            /* 块对齐主段：一次调用直达调用方缓冲。 */
            uint64_t k = (remaining / spb) * spb;
            stfs_efi_status_t st = is_write
                ? bio->write_blocks(bio, uc->media_id, pos / spb, k * STFS_SP_SECTOR_SIZE, dst)
                : bio->read_blocks(bio, uc->media_id, pos / spb, k * STFS_SP_SECTOR_SIZE, dst);
            if (STFS_EFI_IS_ERROR(st)) {
                rc = stfs_sp_uefi_map(st);
                break;
            }
            pos += k;
            dst += (size_t)(k * STFS_SP_SECTOR_SIZE);
            remaining -= k;
        } else {
            /* 跨块边缘：整块读入栈缓冲，拷出所需扇区（仅读路径可达）。 */
            uint64_t block_start = pos - (pos % spb);
            uint32_t off_in_block = (uint32_t)(pos % spb);
            uint32_t take = remaining < (uint64_t)(spb - off_in_block)
                                ? (uint32_t)remaining
                                : (uint32_t)(spb - off_in_block);
            stfs_efi_status_t st;

            if (is_write) {
                rc = STFS_ERR_INVALID_ARG; /* 防御：前面已挡，不应到达 */
                break;
            }
            st = bio->read_blocks(bio, uc->media_id, block_start / spb,
                                  (uint64_t)spb * STFS_SP_SECTOR_SIZE, blk);
            if (STFS_EFI_IS_ERROR(st)) {
                rc = stfs_sp_uefi_map(st);
                break;
            }
            memcpy(dst, blk + (size_t)off_in_block * STFS_SP_SECTOR_SIZE,
                   (size_t)take * STFS_SP_SECTOR_SIZE);
            pos += take;
            dst += (size_t)take * STFS_SP_SECTOR_SIZE;
            remaining -= take;
        }
    }

    *sectors_done = (uint32_t)((uint64_t)count - remaining);
    if (rc != STFS_OK) {
        return rc; /* 真实设备错误优先于事后超时（信息量更大） */
    }
    if (armed && uc->timer_fns.check_event(uc->timer_event) == STFS_EFI_SUCCESS) {
        /* 定时事件已触发：本次 I/O 超过了 timeout_ms（事后检测）。 */
        *timed_out = 1;
        return STFS_ERR_TIMEOUT;
    }
    return STFS_OK;
}

static stfs_status_t stfs_sp_uefi_read(stfs_sp_device_t *dev, uint64_t lba,
                                       uint32_t count, uint8_t *buf,
                                       uint32_t timeout_ms, uint32_t *sectors_done,
                                       uint32_t *timed_out)
{
    return stfs_sp_uefi_io(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t stfs_sp_uefi_write(stfs_sp_device_t *dev, uint64_t lba,
                                        uint32_t count, const uint8_t *buf,
                                        uint32_t timeout_ms, uint32_t *sectors_done,
                                        uint32_t *timed_out)
{
    return stfs_sp_uefi_io(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                           sectors_done, timed_out, 1);
}

static stfs_status_t stfs_sp_uefi_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    stfs_sp_uefi_ctx_t *uc = (stfs_sp_uefi_ctx_t *)dev->cookie;

    *out_sectors = uc->capacity_sectors;
    return uc->capacity_sectors != 0 ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

/* ==========================================================================
 * 安装 / 卸载
 * ========================================================================== */

stfs_status_t stfs_sp_uefi_attach(void *block_io,
                                  const stfs_sp_uefi_timer_fns_t *timer_fns,
                                  stfs_sp_uefi_ctx_t *ctx_out,
                                  stfs_sp_device_t *device_out,
                                  stfs_handle_t *handle_out)
{
    stfs_efi_block_io_t *bio;
    stfs_efi_block_io_media_t *media;
    uint32_t block_size;

    if (block_io == NULL || ctx_out == NULL || device_out == NULL || handle_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    bio = (stfs_efi_block_io_t *)block_io;
    media = bio->media;
    if (media == NULL || bio->read_blocks == NULL || bio->write_blocks == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    block_size = media->block_size;
    if (block_size == 0 || (block_size % STFS_SP_SECTOR_SIZE) != 0 || block_size > 4096u) {
        return STFS_ERR_NOT_SUPPORTED; /* v1：512B..4KB 块 */
    }

    memset(ctx_out, 0, sizeof(*ctx_out));
    ctx_out->bio = block_io;
    ctx_out->media_id = media->media_id;
    ctx_out->sectors_per_block = block_size / STFS_SP_SECTOR_SIZE;
    ctx_out->media_read_only = media->read_only ? 1u : 0u;
    ctx_out->capacity_sectors =
        ((uint64_t)media->last_block + 1u) * (uint64_t)ctx_out->sectors_per_block;

    if (timer_fns != NULL) {
        stfs_efi_status_t st;
        if (timer_fns->struct_size != 0 &&
            timer_fns->struct_size < sizeof(stfs_sp_uefi_timer_fns_t)) {
            return STFS_ERR_STRUCT_SIZE_INVALID;
        }
        if (timer_fns->create_event == NULL || timer_fns->set_timer == NULL ||
            timer_fns->check_event == NULL || timer_fns->close_event == NULL) {
            return STFS_ERR_INVALID_ARG;
        }
        st = timer_fns->create_event(STFS_EVT_TIMER, STFS_TPL_CALLBACK, NULL, NULL,
                                     &ctx_out->timer_event);
        if (STFS_EFI_IS_ERROR(st)) {
            /* 宿主提供了定时服务却不可用：可见失败，不静默降级（纪律三）。 */
            return stfs_sp_uefi_map(st);
        }
        ctx_out->timer_fns = *timer_fns;
        ctx_out->have_timer = 1;
    }

    memset(device_out, 0, sizeof(*device_out));
    device_out->struct_size = (uint32_t)sizeof(*device_out);
    device_out->magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（safepath.h §1c） */
    device_out->cookie = ctx_out;
    device_out->read_sectors = stfs_sp_uefi_read;
    device_out->write_sectors = stfs_sp_uefi_write;
    device_out->capacity_sectors = stfs_sp_uefi_capacity;
    *handle_out = (stfs_handle_t)(uintptr_t)device_out;
    return STFS_OK;
}

stfs_status_t stfs_sp_uefi_detach(stfs_handle_t handle)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)handle;
    stfs_sp_uefi_ctx_t *uc;

    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    uc = (stfs_sp_uefi_ctx_t *)dev->cookie;
    if (uc != NULL && uc->have_timer) {
        uc->timer_fns.close_event(uc->timer_event);
        uc->have_timer = 0;
        uc->timer_event = NULL;
    }
    return STFS_OK;
}
