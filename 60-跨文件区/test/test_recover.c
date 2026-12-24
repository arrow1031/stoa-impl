/* test/test_recover.c —— AC-60.4 恢复表 5 行逐行证据（无 main） */
#include <stdio.h>
#include "stfs_crossfile.h"

typedef struct {
    int                       lineno;
    uint8_t                   d;   /* distributed */
    uint8_t                   c;   /* dst_confirmed */
    uint8_t                   e;   /* src_erased */
    stfs_xf_recovery_row_t    exp_row;
    stfs_xf_recovery_action_t exp_act;
    stfs_xf_recovery_action_t wrong_act;  /* 若该行判定"写反"会得到这个 */
} rec_case_t;

static int run_one(const rec_case_t *tc)
{
    stfs_xf_recovery_input_t   in;
    stfs_xf_recovery_verdict_t v;
    int rc;
    int fails = 0;
    int neg;

    in.entry_id      = (uint32_t)tc->lineno;
    in.distributed   = tc->d;
    in.dst_confirmed = tc->c;
    in.src_erased    = tc->e;

    rc = stfs_xf_recover_row(&in, &v);
    if (rc != STFS_XF_OK) {
        printf("AC-60.4 FAIL (row %d rc=%d)\n", tc->lineno, (int)rc);
        return 1;
    }
    if (v.row != tc->exp_row) {
        fails++;
    }
    if (v.action != tc->exp_act) {
        fails++;
    }
    printf("AC-60.4 %s (row %d: d/c/e=%u/%u/%u -> row=%s action=%s)\n",
           fails == 0 ? "PASS" : "FAIL", tc->lineno,
           (unsigned)tc->d, (unsigned)tc->c, (unsigned)tc->e,
           stfs_xf_recovery_row_name(v.row),
           stfs_xf_recovery_action_name(v.action));

    /*
     * 负对照：若该行动作判定写反，v.action 会等于 wrong_act。
     * wrong_act 刻意与 exp_act 不同，因此上面正例在"写反实现"下必红。
     */
    neg = 0;
    if (tc->wrong_act == tc->exp_act) {
        neg = 1;   /* 用例自检：写反动作必须与正解不同 */
    }
    if (v.action == tc->wrong_act) {
        neg = 1;
    }
    fails += neg;
    printf("AC-60.4 %s (negative control row %d: 写反得到 %s, 实测 %s)\n",
           neg == 0 ? "PASS" : "FAIL", tc->lineno,
           stfs_xf_recovery_action_name(tc->wrong_act),
           stfs_xf_recovery_action_name(v.action));

    return fails;
}

int stfs_run_recover_tests(void)
{
    static const rec_case_t cases[5] = {
        { 1, 0u, 0u, 0u, STFS_XF_RROW_COMMITTED,   STFS_XF_REC_REDO,    STFS_XF_REC_AMBIG   },
        { 2, 1u, 0u, 0u, STFS_XF_RROW_DISTRIBUTED, STFS_XF_REC_AMBIG,   STFS_XF_REC_REDO    },
        { 3, 1u, 1u, 0u, STFS_XF_RROW_CONFIRMED,   STFS_XF_REC_ERASE,   STFS_XF_REC_NONE    },
        { 4, 1u, 1u, 1u, STFS_XF_RROW_COMPLETED,   STFS_XF_REC_NONE,    STFS_XF_REC_ERASE   },
        { 5, 1u, 0u, 1u, STFS_XF_RROW_DANGLING,    STFS_XF_REC_RESTORE, STFS_XF_REC_NONE    }
    };
    int      fails = 0;
    uint32_t i;

    for (i = 0u; i < 5u; ++i) {
        fails += run_one(&cases[i]);
    }

    /* 边界：非法标志位必须整条拒绝。 */
    {
        stfs_xf_recovery_input_t   in;
        stfs_xf_recovery_verdict_t v;
        int rc;
        in.entry_id      = 99u;
        in.distributed   = 2u;   /* 非 0/1 */
        in.dst_confirmed = 0u;
        in.src_erased    = 0u;
        rc = stfs_xf_recover_row(&in, &v);
        if (rc != STFS_XF_ERR_BADSTATE) {
            fails++;
        }
        printf("AC-60.4 %s (boundary: 非法标志位 -> rc=%d)\n",
               rc == STFS_XF_ERR_BADSTATE ? "PASS" : "FAIL", (int)rc);
    }

    return fails;
}
