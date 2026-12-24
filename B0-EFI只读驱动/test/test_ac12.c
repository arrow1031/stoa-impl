/*
 * test/test_ac12.c — AC-B0.12：可引导卷上内核文件 LBA 在**任何整理后都不变**
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`（`test/` 下的验收器具；**不是**驱动交付面）。
 *
 * 为什么这条不许简化：设计稿 §6.2 允许大文件独立成块、§8.2 允许块级整理"更新父日志偏移"。
 * 若内核文件被迁移，则下次冷启动时阶段一按**总账记载的 LBA 直读**会读到已蒸发或已复用的块
 * ⇒ 引导失败——而这正是"绝不蓝屏"要防的事（INV-6）。所以：
 *   · `70` 的 `defrag` 在**可引导卷**上必须把内核文件当硬闸门，**即使调用方传
 *     `allow_kernel_file_move = 1` 也不迁移**；
 *   · 本用例把"整理前 / 整理后"的**内核文件块 LBA 集合逐项比对**（不是只比首项或总数），
 *     并证明**判据有牙**：把闸门关掉（`enforce_kernel_gate = 0`，`70` 提供的负对照入口）
 *     ⇒ 同一套比对必须报"不相等"。
 *
 * 器具（都是真件，不是替身）：
 *   · 整理：`70` 的 `stfs_defrag_block()`（唯一实现点，本包不自建第二份）；
 *   · 卷参数：共享夹具头 `verify/fixtures/stfs_fixture.h`（**卷参数唯一来源**，只读引用）；
 *   · B0 侧接口不变量：`STFS_B0_ALLOW_KERNEL_FILE_MOVE` +
 *     `stfs_b0_kernel_lba_move_allowed()`（本批新增的只读查询，恒 0）。
 *
 * 模型边界（如实写清）：本用例把"内核文件占若干**块**、每块若干簇"当作整理单位；
 * 块内簇数由调用方给出（`70` 的契约如此），这里取 4。生产路径里这些 LBA 来自引导表条目
 * （B0 经包 20 的 `kernel_read` 直读），**不由本文件的字面量表给出**。
 *
 * 纪律：无动态分配、无运行期断言、测试侧不碰设备（纯计算结果，写盘为零）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include "stfs_efi.h"            /* B0 面：STFS_B0_ALLOW_KERNEL_FILE_MOVE 等 */
#include "stfs_block_alloc.h"    /* 70：defrag（整理的唯一实现点） */
#include "stfs_fixture.h"        /* 共享夹具：内核 LBA / 字节数（卷参数唯一来源） */

/* 内核文件在夹具卷上占 3 个**块**；块 LBA 刻意取非连续值，
 * 好让"逐项比对"真的能区分"整体搬家"与"只动中间一块"。 */
#define AC12_BLOCKS      3u
#define AC12_CLUSTERS    4u      /* 每块 4 簇（整理请求里由调用方给出） */
#define AC12_LBA_STEP    8u
#define AC12_MOVE_TO     90000u  /* 负对照里"被搬去"的目标块起始 LBA */

static uint64_t g_before[AC12_BLOCKS];
static uint64_t g_after[AC12_BLOCKS];
static stfs_cluster_state_t g_states[AC12_BLOCKS][AC12_CLUSTERS];

static void ac12_before(void)
{
    uint32_t i;
    for (i = 0u; i < AC12_BLOCKS; ++i) {
        g_before[i] = (uint64_t)STFS_FX_KERNEL_LBA + (uint64_t)i * (uint64_t)AC12_LBA_STEP;
        g_after[i] = g_before[i];
    }
}

/**
 * 对内核文件的每个块跑一次**真整理**，把"整理后引导表必须记的位置"写回 `g_after[]`。
 *
 * @param gate            1 = 规范口径（可引导卷闸门开启）；0 = 负对照（闸门关闭）
 * @param out_migrated    实际发生迁移的块数
 * @param out_offset_new  整理后"内容位置已指向新块"的块数（= 引导表会记错的块数）
 * @return 0 = 整理调用全部成功；非 0 = 有调用失败（此时本用例必须判红）
 */
static int ac12_defrag(uint8_t gate, uint32_t *out_migrated, uint32_t *out_offset_new)
{
    uint32_t i, j;

    *out_migrated = 0u;
    *out_offset_new = 0u;
    for (i = 0u; i < AC12_BLOCKS; ++i) {
        stfs_defrag_request_t req;
        stfs_defrag_result_t res;

        for (j = 0u; j < AC12_CLUSTERS; ++j) {
            g_states[i][j] = STFS_CLUSTER_USED;   /* 内核文件的簇：全部在用 */
        }
        req.kind = STFS_VOLUME_BOOTABLE;          /* 可引导卷 */
        req.file_id = 0x1000u + (uint64_t)i;      /* 块标识（测试侧给定） */
        req.old_lba = g_before[i];
        req.new_lba = (uint64_t)AC12_MOVE_TO + (uint64_t)i * (uint64_t)AC12_LBA_STEP;
        req.old_block_states = g_states[i];
        req.old_block_clusters = AC12_CLUSTERS;
        req.is_kernel_file = 1u;                  /* 引导文件表所指文件 */
        req.allow_kernel_file_move = 1u;          /* 最坏情况：调用方**请求**搬移 */
        req.enforce_kernel_gate = gate;
        req.stop_after_offset_update = 0u;

        if (stfs_defrag_block(&req, &res) != STFS_BLK_OK) {
            return 1;
        }
        if (res.migrated != 0u) {
            *out_migrated += 1u;
            g_after[i] = res.new_lba;             /* 内容真被搬走：引导表若还用旧 LBA 就错了 */
        } else {
            g_after[i] = res.old_lba;             /* 未迁移：位置不变 */
        }
        if (res.offset_points_to_new != 0u) {
            *out_offset_new += 1u;
        }
    }
    return 0;
}

/** 逐项比对（下标一一对应）：返回**不相等**的项数。0 = 逐项相等。 */
static uint32_t ac12_mismatch_items(void)
{
    uint32_t i, bad = 0u;
    for (i = 0u; i < AC12_BLOCKS; ++i) {
        if (g_before[i] != g_after[i]) {
            bad += 1u;
        }
    }
    return bad;
}

/** AC-B0.12 的验收入口（由 `test/test_main.c` 调用）。返回 0 = 通过。 */
int stfs_b0_ac12_run(void)
{
    int fail = 0;
    uint32_t migrated = 0u, offset_new = 0u, bad = 0u;

    printf("== AC-B0.12：可引导卷上内核文件在整理后 LBA 不变（真 defrag + 夹具卷参数）==\n");

    /* ① 接口不变量：可引导卷上内核文件**不得**被迁移（契约常量 + 只读查询，两处都要为 0） */
    if (STFS_B0_ALLOW_KERNEL_FILE_MOVE != 0u) {
        printf("  [FAIL] STFS_B0_ALLOW_KERNEL_FILE_MOVE != 0\n");
        fail = 1;
    }
    if (stfs_b0_kernel_lba_move_allowed() != 0u) {
        printf("  [FAIL] stfs_b0_kernel_lba_move_allowed() != 0\n");
        fail = 1;
    }

    /* ② 正片：规范口径（闸门开启），且调用方**请求**搬移 ⇒ 仍一次都不许迁移 */
    ac12_before();
    if (ac12_defrag(1u, &migrated, &offset_new) != 0) {
        printf("  [FAIL] 整理调用失败（70 的 stfs_defrag_block 未返回 OK）\n");
        return 1;
    }
    bad = ac12_mismatch_items();
    if (migrated != 0u || offset_new != 0u || bad != 0u) {
        printf("  [FAIL] 正片：迁移 %u 项 / 指向新块 %u 项 / LBA 不等 %u 项（期望全 0）\n",
               migrated, offset_new, bad);
        fail = 1;
    } else {
        printf("  [ OK ] 正片：整理 %u 个内核块，迁移 0 项；整理前后 LBA 逐项相等（%u/%u 项）\n",
               AC12_BLOCKS, AC12_BLOCKS, AC12_BLOCKS);
    }

    /* ③ 负对照（必须有牙）：把闸门关掉 ⇒ 必须真的迁移，且**同一套逐项比对**必须报不等 */
    ac12_before();
    if (ac12_defrag(0u, &migrated, &offset_new) != 0) {
        printf("  [FAIL] 负对照：整理调用失败\n");
        return 1;
    }
    bad = ac12_mismatch_items();
    if (migrated != AC12_BLOCKS || offset_new != AC12_BLOCKS || bad != AC12_BLOCKS) {
        printf("  [FAIL] 负对照**没有牙**：闸门关掉后只迁移 %u/%u 项、LBA 不等 %u 项"
               "（期望都等于 %u——否则正片的'不迁移'无从证明）\n",
               migrated, AC12_BLOCKS, bad, AC12_BLOCKS);
        fail = 1;
    } else {
        printf("  [ OK ] 负对照：闸门关闭 ⇒ %u/%u 块被迁移、LBA 逐项不等 %u 项"
               "（判据确实由闸门把住，不是恒真）\n",
               migrated, AC12_BLOCKS, bad);
    }

    /* ④ 结论行（build.py 输出里可肉眼核对；机器判据见 build.py 的 AC-B0.12 段） */
    if (fail == 0) {
        printf("AC-B0.12 PASS (defrag 前后内核文件 LBA 逐项相等：%u 项；allow_move=0；"
               "负对照 %u/%u 迁移)\n", AC12_BLOCKS, AC12_BLOCKS, AC12_BLOCKS);
    } else {
        printf("AC-B0.12 FAIL (见上方逐条)\n");
    }
    return fail;
}
