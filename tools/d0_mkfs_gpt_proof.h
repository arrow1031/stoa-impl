#ifndef D0_MKFS_GPT_PROOF_H
#define D0_MKFS_GPT_PROOF_H

/* GPT 写后自证的公开面（实现在 d0_mkfs_gpt_proof.c）。
 *
 * 这里同时放工具内共享的三组常量与小端/CRC 原语：写路径（d0_mkfs.c 的 mk_write_exact）与
 * 写后自证/定位必须用同一组预算与同一份 CRC 实现 —— 分成两份就等于两条判据。 */
#include <stddef.h>
#include <stdint.h>

#include "d0_part_table.h"   /* d0_gpt_table_t / D0_GPT_* / D0_GUID_BYTES（经 d0_guid.h） */
#include "storage.h"         /* stfs_sp_device_t / stfs_status_t / STFS_ST_SECTOR_BYTES */

/* 支持的设备自述逻辑块大小上限（表头要写满整个设备块，栈缓冲上限）。
 * 超出 ⇒ 明确拒（不截断、不假装）：今天校准到的最大格是 4Kn（4096 B）。 */
#define MK_MAX_DEVICE_BLOCK    4096u
/* 写失败的尝试次数与预算上限（有界自适应；语义见 mk_write_exact / mk_gpt_read_region 注释）。 */
#define MK_WRITE_ATTEMPTS       3u
#define MK_WRITE_BUDGET_MAX_MS  60000u

/* 小端读与独立 IEEE CRC32（工具内共享；CRC 为什么独立实现见 .c 顶部注释）。 */
uint32_t mk_le32(const uint8_t *p);
uint64_t mk_le64(const uint8_t *p);
uint32_t mk_crc32_ieee(const uint8_t *buf, size_t len);

/* 写后自证的输入：设备 + 换算 + 首次回读预算（与写路径同一个 mk_io_timeout_ms() 值）。 */
typedef struct mk_gpt_proof_io {
    stfs_sp_device_t *dev;
    uint32_t          mul;           /* 设备块 / 512 */
    uint32_t          entry_sectors; /* 条目数组占的 512 B 扇区数 */
    uint32_t          io_timeout_ms;
} mk_gpt_proof_io_t;

/* TEST-ONLY 负对照：D0_SIM_BAD_BACKUP=be0|bh|both 在落盘之前把将写入的缓冲区写坏 1 字节。 */
stfs_status_t mk_gpt_sim_bad_backup(d0_gpt_table_t *t);

/* 写后自证主体：回读四段 → d0_gpt_verify_mirror()（判据）→ 分类与 CRC 证据。 */
stfs_status_t mk_gpt_postwrite_proof(const d0_gpt_table_t *t, const mk_gpt_proof_io_t *io);

#endif /* D0_MKFS_GPT_PROOF_H */
