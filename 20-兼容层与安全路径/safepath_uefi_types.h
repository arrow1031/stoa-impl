/*
 * safepath_uefi_types.h — 最小 EFI 类型（safepath_platform_uefi.c 与测试共用）
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径`。自含、零 EDK2 依赖；
 * 布局符合 UEFI 规范 2.x（x64：指针 8 字节、MS 调用约定）。
 * 仅 UEFI 宿主与测试使用；用户态/内核宿主不需要这些类型。
 *
 * 【2025 修订·L2 冒烟实测发现】原 `stfs_efi_block_io_media_t::last_block` 写成
 * `uint32_t`（偏移 20）。UEFI 规范的 `EFI_BLOCK_IO_MEDIA.LastBlock` 是 `EFI_LBA`
 * ＝**UINT64**，8 字节对齐后落在偏移 **24**。后果：真固件里读到的容量恒为
 * `(0+1)*sectors_per_block`，`kernel_read` 的范围检查据此判越界，LBA 70000 的
 * 内核文件读**必失败**（`STFS_ERR_INVALID_ARG`）。该偏差用**真 OVMF 实测**判定
 * （`tools/vm/uefi_probe.c` 的规范布局量尺：同一 `media` 指针两种解释对照，
 * 128 MiB 镜像得 262144 块 vs 旧定义得 1 块），不靠读规范文本推断。
 *
 * 教训：原来的编译期断言 `STFS_STATIC_ASSERT(offsetof(last_block) == 20)` 断言的是
 *       "本结构体自洽"，而假 media 又用同一个结构体构造 ⇒ **测试镜像了缺陷，断言没有牙**。
 *       现在改为：偏移字面量取自规范 + 用**规范布局的金标准字节镜像**验证容量。
 * 本类型是 UEFI 宿主的内部平台类型，**不属于 `stfs.h` 公开 ABI** ⇒ 本次修正不动 ABI。
 */

#ifndef STFS_SAFEPATH_UEFI_TYPES_H
#define STFS_SAFEPATH_UEFI_TYPES_H

#include "safepath.h"

typedef struct {
    uint32_t media_id;
    uint8_t  removable_media;
    uint8_t  present_media;
    uint8_t  logical_partition;
    uint8_t  read_only;
    uint8_t  write_caching;
    uint8_t  pad0[3];        /* 显式对齐填充（对应规范里 BlockSize 前的 3 字节） */
    uint32_t block_size;
    uint32_t io_align;
    uint8_t  pad1[4];        /* 显式对齐填充（对应规范里 LastBlock 前的 4 字节） */
    uint64_t last_block;     /* EFI_LBA：规范为 **UINT64**，偏移 24 */
} stfs_efi_block_io_media_t;

typedef stfs_efi_status_t (*stfs_efi_reset_fn)(void *this_, uint8_t extended_verification);
typedef stfs_efi_status_t (*stfs_efi_rw_fn)(void *this_, uint32_t media_id,
                                            uint64_t lba, uint64_t buffer_size,
                                            void *buffer);
typedef stfs_efi_status_t (*stfs_efi_flush_fn)(void *this_);

typedef struct {
    uint64_t                  revision;
    stfs_efi_block_io_media_t *media;
    stfs_efi_reset_fn         reset;
    stfs_efi_rw_fn            read_blocks;
    stfs_efi_rw_fn            write_blocks;
    stfs_efi_flush_fn         flush_blocks;
} stfs_efi_block_io_t;

/* EFI 状态码（本包装用到的子集）。
 *
 * 【2025 修订·B0 流真固件验收发现】原 `STFS_EFI_TIMEOUT` 写成 ERR(15)、`STFS_EFI_MEDIA_CHANGED`
 * 写成 ERR(11)，**与 UEFI 规范不符**：规范的 `EFI_TIMEOUT` = **18**、`EFI_MEDIA_CHANGED` = **13**；
 * 而 15 是 `EFI_ACCESS_DENIED`、11 是 `EFI_VOLUME_FULL`。后果（只在真固件特定分支现形）：
 *   - `safepath_platform_uefi.c` 里 `if (s == STFS_EFI_TIMEOUT)` **永不命中真超时**
 *     （真 18 落通用分支 ⇒ 报成 `DEVICE_ERROR`）；
 *   - 真 `EFI_ACCESS_DENIED(15)` / `EFI_VOLUME_FULL(11)` 会被**误判**成"超时/换介质"。
 * 与 media 偏移那次同类：**字面量不取自规范 ⇒ 只在真固件才现形**。故：
 * 规范值一律写成下面这样（并在 `safepath_platform_uefi.c` 用**取自规范的字面量**静态锁定）。
 */
#define STFS_EFIERR(n)           (0x8000000000000000ULL | (uint64_t)(n))
#define STFS_EFI_SUCCESS         ((stfs_efi_status_t)0)
#define STFS_EFI_INVALID_PARAMETER STFS_EFIERR(2)
#define STFS_EFI_NOT_READY       STFS_EFIERR(6)
#define STFS_EFI_DEVICE_ERROR    STFS_EFIERR(7)
#define STFS_EFI_WRITE_PROTECTED STFS_EFIERR(8)   /* 规范 8 */
#define STFS_EFI_VOLUME_FULL     STFS_EFIERR(11)  /* 规范 11（补：此前缺失，且 11 被 MEDIA_CHANGED 误占） */
#define STFS_EFI_NO_MEDIA        STFS_EFIERR(12)  /* 规范 12 */
#define STFS_EFI_MEDIA_CHANGED   STFS_EFIERR(13)  /* 规范 13（修正：原写 11 = VOLUME_FULL） */
#define STFS_EFI_ACCESS_DENIED   STFS_EFIERR(15)  /* 规范 15（补：此前缺失，且 15 被 TIMEOUT 误占） */
#define STFS_EFI_TIMEOUT         STFS_EFIERR(18)  /* 规范 18（修正：原写 15 = ACCESS_DENIED） */
#define STFS_EFI_IS_ERROR(s)     (((int64_t)(s)) < 0)

/* 事件类型 / TPL / 定时器类型（UEFI 规范取值）。 */
#define STFS_EVT_TIMER       0x80000000u
#define STFS_TPL_CALLBACK    8u
#define STFS_TIMER_RELATIVE  0u

#endif /* STFS_SAFEPATH_UEFI_TYPES_H */
