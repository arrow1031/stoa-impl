#ifndef D0_MKFS_GPT_LOCATE_H
#define D0_MKFS_GPT_LOCATE_H

/* --partition --table gpt 的按 GPT 定位（实现在 d0_mkfs_gpt_locate.c；只读）。 */
#include <stdint.h>

#include "storage.h"         /* stfs_sp_device_t / stfs_status_t */

typedef struct mk_gpt_locate_io {
    stfs_sp_device_t *dev;
    uint32_t          device_block_size;  /* 实测设备块（4Kn 的 LBA 单位来源） */
    uint32_t          io_timeout_ms;      /* 每次读的预算（= mk_io_timeout_ms()） */
} mk_gpt_locate_io_t;

stfs_status_t mk_find_partition_gpt(const mk_gpt_locate_io_t *io, uint64_t disk_sectors,
                                    uint64_t want_start, uint64_t want_count, int have_count,
                                    uint64_t *out_start, uint64_t *out_count);

#endif /* D0_MKFS_GPT_LOCATE_H */
