/*
 * stfs_efi_boot.c — B0：引导阶段状态机
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`。
 *
 * 设计稿 §12.4 的三阶段：
 *   阶段一（第一批已做）：UEFI 固件 → 读主总账 → 读引导文件表 → 读内核文件；
 *   阶段二（**收口批已落地交接**）：EFI 驱动保留为只读转发层，且必须**无缓存直读**；
 *   阶段三（**收口批已落地交接**）：用户态高级驱动为权威方。
 *
 * 交接的实现形态（第二批 · 收口批，AC-B0.8 / `.9` / `.10` / `.11`）见
 * `stfs_b0_boot_handover()`：只推进 + 必须声明作废 EFI 侧缓存 + 世代只涨一次 +
 * 数据盘不参与。**只手艺**——本文件不引入任何缓存结构（故"无缓存直读"不是靠
 * "记得去 invalidate"，而是靠**根本没有缓存**；`kernel_reads` 是它可观测的证据）。
 *
 * 阶段一硬约束（开发包 §12.4、`10-公共约定` API 冻结）：**零恢复依赖**。
 * 只允许"固定偏移 + 固定结构体 + CRC 校验 + 副总账降级"——即**只经包 20**。
 * 本文件不 include、不调用任何重放/检查点/跨文件区/日志模块
 * （机器判据见 `test/static_checks.py` 的 AC-B0.4 段）。
 *
 * **仍未落地的消费侧接线**（不在本包职责内，如实登记，见 FREEZE.md §9）：
 * ① `80` 侧按交接发布的卷级世代作废热缓存；② `A0` 侧按 `out->authority` 决定
 * 谁改写元数据；③ `90`+`50` 在保护性关机时把长期稳定区写进引导表/父日志。
 *
 * INV-6（内核文件豁免物理迁移）与 INV-7（可引导能力 ≠ 卷可引导）见
 * `stfs_efi.h` 与 README「不变量」节。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_efi.h"
#include "stfs_efi_internal.h"   /* 驱动内部 helper（2026-11-13 表面收窄） */

stfs_status_t stfs_b0_boot_stage_one(stfs_b0_volume_t *vol)
{
    stfs_status_t rc;
    uint32_t i;

    if (vol == NULL || vol->in_use == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    vol->have_kernel_entry = 0u;
    vol->bootable = 0u;
    /* INV-7：默认是**显式状态**，不是"引导相关调用会失败"这种隐式约定
     * （混淆二者是同一块盘换台机器就行为不一致的常见来源）。 */
    vol->stage = (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;
    memset(&vol->kernel_entry, 0, sizeof(vol->kernel_entry));

    /* —— 第 1 步：主总账（认卷 + 降级链，唯一实现点在 20）—— */
    rc = vol->sp.ledger_parse(&vol->safe, &vol->led);
    stfs_b0_volume_note_status(vol, rc);
    if (rc != STFS_OK) {
        return rc;                       /* 设备/超时类错误如实上浮，不伪装成"数据盘" */
    }
    vol->safe.cluster_size = vol->led.cluster_size;

    /* —— 第 2 步：引导文件表（主表 → 副表，判据在 20）—— */
    rc = vol->sp.boot_table_parse(&vol->safe, &vol->bt);
    if (rc != STFS_OK) {
        stfs_b0_volume_note_status(vol, rc);
        if (rc == STFS_ERR_CORRUPT) {
            /* 表不存在/损坏 ⇒ 本卷不承担引导：**显式** NOT_BOOT_VOLUME（INV-7），
             * 而不是把 CORRUPT 当成"引导链坏了"往上抛。 */
            stfs_b0_volume_note_status(vol, STFS_ERR_NOT_BOOT_VOLUME);
            return STFS_ERR_NOT_BOOT_VOLUME;
        }
        return rc;
    }

    /* —— 第 3 步：按 `role` 找内核条目（**不按索引**：索引会随镜像/机器漂移）—— */
    for (i = 0u; i < vol->bt.entry_count && i < STFS_SAFE_BOOT_ENTRIES; i++) {
        const stfs_safe_boot_entry_t *e = &vol->bt.entries[i];
        if (e->role == STFS_BOOT_ROLE_KERNEL && e->lba != 0u && e->size_bytes != 0u) {
            vol->kernel_entry = *e;
            vol->have_kernel_entry = 1u;
            break;
        }
    }
    if (vol->have_kernel_entry == 0u) {
        stfs_b0_volume_note_status(vol, STFS_ERR_NOT_BOOT_VOLUME);   /* 没有内核条目 ⇒ 数据盘 */
        return STFS_ERR_NOT_BOOT_VOLUME;
    }

    vol->bootable = 1u;
    vol->stage = (uint32_t)STFS_BOOT_STAGE_FIRMWARE;   /* 阶段一 */
    stfs_b0_volume_note_status(vol, STFS_OK);
    return STFS_OK;
}

stfs_status_t stfs_b0_boot_load_kernel(stfs_b0_volume_t *vol, uint8_t *buf, size_t buf_len,
                                       uint64_t *out_bytes, uint32_t *out_crc32c,
                                       uint32_t *out_crc_matches)
{
    stfs_safe_io_result_t io;
    stfs_status_t rc;
    uint32_t crc;

    if (vol == NULL || buf == NULL || out_crc_matches == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out_bytes != NULL) {
        *out_bytes = 0u;
    }
    if (out_crc32c != NULL) {
        *out_crc32c = 0u;
    }
    *out_crc_matches = 0u;
    if (vol->have_kernel_entry == 0u) {
        return STFS_ERR_NOT_BOOT_VOLUME;
    }
    io.struct_size = (uint32_t)sizeof(io);
    /* 20 的 kernel_read：整份读、缓冲不足即报错（不截断）、内部已做 CRC32C 校验。
     * 经 `stfs_b0_kernel_read_pass()` 走 —— 那是"真下设备"的**唯一**计数点（AC-B0.9）。 */
    rc = stfs_b0_kernel_read_pass(vol, &vol->kernel_entry, buf, buf_len, &io);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 调用方再独立算一遍，并与**引导表字段**（盘上事实）对照：
     * 这是"读到正确内核字节"的可观测面（AC-B0.2），也是载荷被篡改时的牙齿。 */
    crc = stfs_sp_crc32c(buf, (size_t)vol->kernel_entry.size_bytes);
    if (out_crc32c != NULL) {
        *out_crc32c = crc;
    }
    if (out_bytes != NULL) {
        *out_bytes = vol->kernel_entry.size_bytes;
    }
    *out_crc_matches = (crc == vol->kernel_entry.crc32c) ? 1u : 0u;
    if (*out_crc_matches == 0u) {
        stfs_b0_volume_note_status(vol, STFS_ERR_CORRUPT);
        return STFS_ERR_CORRUPT;
    }
    return STFS_OK;
}

uint32_t stfs_b0_boot_stage(const stfs_b0_volume_t *vol)
{
    if (vol == NULL) {
        return (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;
    }
    return vol->stage;
}

/* 交接选项的**加性尺寸下限** = 本层真的读的最后一个字段末端（2026-12-14）。
 *
 * 本层读 `target` 与 `flags`（作废位必填的判据）+ `struct_size` ⇒ 最远读到
 * `flags` 末端 = 16；三字段之后没有"本层不读的尾巴" ⇒ 今天下限 **等于** sizeof。
 * 加性只体现"更长照收"这一半：调用方头比库新（跨版本 UEFI 应用）不再被判死。
 * **不许**改回 `!= sizeof`。 */
#define STFS_B0_HANDOVER_OPTS_MIN_BYTES                                         \
    ((uint32_t)(offsetof(stfs_boot_handover_options_t, flags) +                 \
                sizeof(((stfs_boot_handover_options_t *)0)->flags)))

stfs_status_t stfs_b0_boot_handover(stfs_b0_volume_t *vol,
                                    const stfs_boot_handover_options_t *opts,
                                    stfs_boot_handover_result_t *out)
{
    uint32_t prev, target;

    if (vol == NULL || vol->in_use == 0u || opts == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 入参结构是**调用形态**（不是盘上布局）⇒ 按**加性下限**判（下限 = 本层真的读的
     * 最后一个字段末端；今天 == sizeof）；`out` 是**输出**结构，由本函数填 `struct_size`。 */
    if (opts->struct_size < STFS_B0_HANDOVER_OPTS_MIN_BYTES) {
        stfs_b0_volume_note_status(vol, STFS_ERR_STRUCT_SIZE_INVALID);
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    prev = vol->stage;
    target = opts->target;
    out->struct_size = (uint32_t)sizeof(*out);
    out->previous = prev;
    out->current = prev;                 /* 拒收时**必须如实**报"没动过" */
    out->authority = vol->authority;
    out->volume_gen = vol->volume_gen;
    /* AC-B0.11：数据盘不承担引导 ⇒ 引导 API 不参与（显式 NOT_BOOT_VOLUME，
     * 而不是"静默不动"或"假装推进"）。它排在标志位/值域检查之前：卷状态比入参更根本。 */
    if (vol->bootable == 0u || prev == (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME) {
        stfs_b0_volume_note_status(vol, STFS_ERR_NOT_BOOT_VOLUME);
        return STFS_ERR_NOT_BOOT_VOLUME;
    }
    /* AC-B0.8：值域（`255` 不是阶段）+ 只允许推进；AC-B0.9 的落地形态：作废位**必填**。 */
    if ((opts->flags & STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE) == 0u ||
        target > (uint32_t)STFS_BOOT_STAGE_ADVANCED_DRIVER || target < prev) {
        stfs_b0_volume_note_status(vol, STFS_ERR_INVALID_ARG);
        return STFS_ERR_INVALID_ARG;
    }
    if (target == prev) {
        stfs_b0_volume_note_status(vol, STFS_OK);     /* 幂等：不推进、不涨世代 */
        return STFS_OK;
    }
    /* AC-B0.10：**仅成功推进**的那一次涨世代（且只涨一次）；权威方随之转移。
     * 缺口的裁定（统筹 · 收口批）：交给阶段二后是"移交进行中（窗口内）仍为源侧"，
     * 交给阶段三后源侧退出 ⇒ LOCAL。 */
    vol->stage = target;
    vol->volume_gen += 1u;
    vol->authority = (target == (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT)
                         ? (uint32_t)STFS_AUTHORITY_HANDOVER_PENDING
                         : (uint32_t)STFS_AUTHORITY_LOCAL;
    out->current = target;
    out->authority = vol->authority;
    out->volume_gen = vol->volume_gen;
    /* 发布面同步走**同一个**填充函数（不手写第二份字段拷贝，免得两处漂移）。 */
    stfs_b0_volume_info_fill(vol);
    stfs_b0_volume_note_status(vol, STFS_OK);
    return STFS_OK;
}

uint8_t stfs_b0_kernel_lba_move_allowed(void)
{
    /* INV-6 的接口形态：可引导卷上内核文件豁免物理迁移。
     * 返回常量 0（不随卷/阶段变化）；执行点在 `70` 的 `defrag`，本包不重写该规则。 */
    return STFS_B0_ALLOW_KERNEL_FILE_MOVE;
}
