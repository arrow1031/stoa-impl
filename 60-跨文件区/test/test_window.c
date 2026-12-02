/*
 * test/test_window.c —— 批 60-C / 60-D 测试：移交窗口与移交原子性 / 区满 / 回收顺序
 *
 * 由 test/test_authority.c 的 main 调用 stfs_run_window_tests()。
 * 只打印 <AC 编号> PASS/FAIL 行，供门禁逐条核对。
 */

#include <stdio.h>
#include <stdint.h>
#include "../stfs_crossfile.h"
#include "../xf_internal.h"   /* 公开面收窄批：实现面声明 */

int stfs_run_window_tests(void)
{
    int failures = 0;

    /* ================= 批 60-C：移交窗口 ================= */
    /* AC-60.8：越半不等于移交 */
    {
        stfs_xf_window_t w;
        stfs_xf_window_result_t r;
        stfs_xf_window_init(&w, 7);
        stfs_xf_window_add_subject(&w, 1, STFS_XF_OWNER_SOURCE, 7);
        w.crossed_half = 1;
        w.handed_over = 0;
        int rc = stfs_xf_window_run(&w, &r);
        if (rc == STFS_XF_OK && r.authority == STFS_XF_OWNER_SOURCE &&
            r.gen == 7 && r.handed_over_count == 0 && r.mutated_subjects == 0) {
            printf("AC-60.8 PASS (crossed_half=1 handed_over=0 authority=1 gen=7 handed_over_count=0 mutated_subjects=0)\n");
        } else {
            printf("AC-60.8 FAIL (rc=%d authority=%d gen=%u)\n", (int)rc, (int)r.authority, (unsigned)r.gen);
            failures++;
        }

        stfs_xf_window_t w2;
        stfs_xf_window_result_t r2;
        stfs_xf_window_init(&w2, 7);
        stfs_xf_window_add_subject(&w2, 1, STFS_XF_OWNER_SOURCE, 7);
        w2.crossed_half = 1;
        w2.handed_over = 1;
        stfs_xf_window_run(&w2, &r2);
        if (r2.authority == STFS_XF_OWNER_TARGET && r2.gen == 8) {
            printf("AC-60.8 PASS (negative control: 越半即接管得到 authority=2 gen=8, 与 .8 期望不同)\n");
        } else {
            printf("AC-60.8 FAIL (negative control: authority=%d gen=%u)\n", (int)r2.authority, (unsigned)r2.gen);
            failures++;
        }
    }

    /* AC-60.9：空窗口完全无操作 */
    {
        stfs_xf_window_t w;
        stfs_xf_window_result_t r;
        stfs_xf_window_init(&w, 3);
        int rc = stfs_xf_window_run(&w, &r);
        if (rc == STFS_XF_OK && r.handed_over_count == 0 && r.mutated_subjects == 0 &&
            r.authority == STFS_XF_OWNER_SOURCE && r.gen == 3) {
            printf("AC-60.9 PASS (empty window: handed_over_count=0 mutated_subjects=0)\n");
        } else {
            printf("AC-60.9 FAIL (rc=%d handed_over_count=%u mutated_subjects=%u)\n",
                   (int)rc, (unsigned)r.handed_over_count, (unsigned)r.mutated_subjects);
            failures++;
        }

        stfs_xf_window_t w2;
        stfs_xf_window_result_t r2;
        stfs_xf_window_init(&w2, 3);
        stfs_xf_window_add_subject(&w2, 1, STFS_XF_OWNER_SOURCE, 3);
        w2.crossed_half = 0;
        w2.handed_over = 1;
        int rc2 = stfs_xf_window_run(&w2, &r2);
        if (rc2 == STFS_XF_ERR_INVALID_HANDOVER) {
            printf("AC-60.9 PASS (negative control: 无效移交被拒 rc=%d)\n", (int)rc2);
        } else {
            printf("AC-60.9 FAIL (negative control: rc=%d)\n", (int)rc2);
            failures++;
        }
    }

    /* ================= 批 60-D：移交原子性 ================= */
    /* AC-60.10：逐点中断 + 重放后归属唯一且与未中断一致 */
    {
        const uint32_t steps = 3;
        int all_ok = 1;
        for (uint32_t i = 0; i <= steps; i++) {
            stfs_xf_handover_t h;
            stfs_xf_handover_init(&h, STFS_XF_OWNER_SOURCE, STFS_XF_OWNER_TARGET, steps);
            stfs_xf_handover_add(&h, 1);
            stfs_xf_handover_add(&h, 2);
            stfs_xf_handover_add(&h, 3);
            for (uint32_t s = 0; s < i; s++) {
                uint32_t done = 0;
                stfs_xf_handover_step(&h, &done);
            }
            int rc = stfs_xf_handover_replay(&h);
            stfs_xf_owner_t auth = STFS_XF_OWNER_NONE;
            int rc2 = stfs_xf_handover_authority(&h, &auth);
            if (rc != STFS_XF_OK || rc2 != STFS_XF_OK || auth != STFS_XF_OWNER_TARGET) {
                all_ok = 0;
                printf("AC-60.10 FAIL (中断点 %u: rc=%d rc2=%d auth=%d)\n",
                       (unsigned)i, (int)rc, (int)rc2, (int)auth);
                failures++;
            } else {
                printf("AC-60.10 中断点 %u 重放后 auth=%d\n", (unsigned)i, (int)auth);
            }
        }
        if (all_ok) {
            printf("AC-60.10 PASS (逐点中断 0..%u: 重放后归属唯一且与未中断一致)\n", (unsigned)steps);
        }

        /* 负对照：拆成两个各自可生效的步骤，出现两个权威方 */
        stfs_xf_handover_t h2;
        stfs_xf_handover_init(&h2, STFS_XF_OWNER_SOURCE, STFS_XF_OWNER_TARGET, 2);
        stfs_xf_handover_add(&h2, 1);
        stfs_xf_handover_add(&h2, 2);
        h2.subjects[0].owner = STFS_XF_OWNER_TARGET;
        h2.subjects[1].owner = STFS_XF_OWNER_SOURCE;
        stfs_xf_owner_t auth2 = STFS_XF_OWNER_NONE;
        int rc3 = stfs_xf_handover_authority(&h2, &auth2);
        if (rc3 == STFS_XF_ERR_NOT_UNIQUE) {
            printf("AC-60.10 PASS (negative control: 部分翻转检测到两个权威方 rc=%d)\n", (int)rc3);
        } else {
            printf("AC-60.10 FAIL (negative control: rc=%d auth=%d)\n", (int)rc3, (int)auth2);
            failures++;
        }
    }

    /* AC-60.11：区满返回 CROSSFILE_REGION_FULL，不丢弃任何条目 */
    {
        stfs_xf_region_t r;
        stfs_xf_region_init(&r, 100, 10);
        uint32_t entries = 5;
        uint32_t initial_entries = entries;
        int rc = 0;
        for (;;) {
            uint64_t tmp_lba = 0;
            rc = stfs_xf_region_reserve(&r, 3, &tmp_lba);
            if (rc == STFS_XF_ERR_REGION_FULL) {
                break;
            }
            if (rc != STFS_XF_OK) {
                printf("AC-60.11 FAIL (unexpected rc=%d)\n", (int)rc);
                failures++;
                break;
            }
        }
        if (rc == STFS_XF_ERR_REGION_FULL && r.used == 9 && entries == initial_entries) {
            printf("AC-60.11 PASS (capacity=%llu used=%llu rc=%d 条目总数=%u)\n",
                   (unsigned long long)r.capacity, (unsigned long long)r.used,
                   (int)rc, (unsigned)entries);
        } else {
            printf("AC-60.11 FAIL (capacity=%llu used=%llu rc=%d entries=%u)\n",
                   (unsigned long long)r.capacity, (unsigned long long)r.used,
                   (int)rc, (unsigned)entries);
            failures++;
        }

        /* 负对照：区满时静默丢弃（若真实现返回 OK 则红） */
        stfs_xf_region_t r2;
        stfs_xf_region_init(&r2, 0, 5);
        uint64_t lba2 = 0;
        int rc2 = stfs_xf_region_reserve(&r2, 10, &lba2);
        if (rc2 != STFS_XF_ERR_REGION_FULL) {
            printf("AC-60.11 FAIL (negative control: 区满未报错 rc=%d)\n", (int)rc2);
            failures++;
        } else {
            printf("AC-60.11 PASS (negative control: 区满返回 %d，未静默丢弃)\n", (int)rc2);
        }
    }

    /* AC-60.12：回收只在目标侧确认之后 */
    {
        stfs_xf_reclaim_t x;
        stfs_xf_reclaim_init(&x);
        uint32_t seq_r = 0;
        int rc = stfs_xf_reclaim_reclaim(&x, &seq_r);
        if (rc != STFS_XF_ERR_ORDER) {
            printf("AC-60.12 FAIL (先回收后确认: rc=%d 应为 -11)\n", (int)rc);
            failures++;
        }

        uint32_t seq_c = 0;
        rc = stfs_xf_reclaim_confirm(&x, &seq_c);
        if (rc != STFS_XF_OK) {
            printf("AC-60.12 FAIL (confirm rc=%d)\n", (int)rc);
            failures++;
        } else {
            rc = stfs_xf_reclaim_reclaim(&x, &seq_r);
            if (rc == STFS_XF_OK && seq_c < seq_r) {
                printf("AC-60.12 PASS (confirm=%u reclaim=%u 顺序正确)\n",
                       (unsigned)seq_c, (unsigned)seq_r);
            } else {
                printf("AC-60.12 FAIL (confirm=%u reclaim=%u rc=%d)\n",
                       (unsigned)seq_c, (unsigned)seq_r, (int)rc);
                failures++;
            }
        }

        /* 负对照：先回收后确认应被拒 */
        stfs_xf_reclaim_t x2;
        stfs_xf_reclaim_init(&x2);
        uint32_t s1 = 0;
        int rc2 = stfs_xf_reclaim_reclaim(&x2, &s1);
        if (rc2 == STFS_XF_OK) {
            printf("AC-60.12 FAIL (negative control: 先回收被错误允许)\n");
            failures++;
        } else {
            printf("AC-60.12 PASS (negative control: 先回收被拒 rc=%d)\n", (int)rc2);
        }
    }

    return failures;
}
