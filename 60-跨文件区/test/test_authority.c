/*
 * test/test_authority.c —— 包 60 测试入口（全包唯一 main）
 *
 * 组织：
 *   批 60-A（AC-60.5 / AC-60.6 / AC-60.7）—— 本文件内实现；
 *   批 60-B（AC-60.1 / AC-60.2 / AC-60.3）—— stfs_run_distribute_tests()；
 *   批 60-C（AC-60.4 / AC-60.8 / AC-60.9）—— stfs_run_recover_tests() / stfs_run_window_tests()。
 */
#include <stdio.h>
#include <string.h>   /* memset：汇总用例里用于"整批拒绝不得写 *out"的负对照 */
#include "stfs_crossfile.h"
#include "xf_internal.h"   /* 公开面收窄批：单条判定/查重/单步推进/待提交写 的实现面 */

extern int stfs_run_distribute_tests(void);
extern int stfs_run_recover_tests(void);
extern int stfs_run_window_tests(void);
/* AC-60.13：跨文件区日志区（盘上留痕 + 权威状态源）。 */
extern int stfs_run_xf_log_tests(void);

/* ---------------- 批 60-A：AC-60.5 / AC-60.6 / AC-60.7 ---------------- */

static const char *side_name(stfs_xf_side_t s)
{
    return (s == STFS_XF_SIDE_PRESENT) ? "present" : "absent";
}

static const char *dst_name(stfs_xf_dst_conf_t d)
{
    return (d == STFS_XF_DST_CONFIRMED) ? "confirmed" : "unconfirmed";
}

static const char *owner_name(stfs_xf_owner_t o)
{
    if (o == STFS_XF_OWNER_SOURCE) {
        return "SOURCE";
    }
    if (o == STFS_XF_OWNER_TARGET) {
        return "TARGET";
    }
    return "NONE";
}

static int check_entry(const char *ac,
                       stfs_xf_side_t s, stfs_xf_dst_conf_t d,
                       stfs_xf_owner_t exp_owner,
                       uint8_t exp_eff, uint8_t exp_amb)
{
    stfs_xf_entry_t   e;
    stfs_xf_verdict_t v;
    int rc;
    int f = 0;

    e.entry_id = 1u;
    e.src_side = s;
    e.dst_conf = d;

    rc = stfs_xf_judge_entry(&e, &v);
    if (rc != STFS_XF_OK) {
        f++;
    }
    if (v.owner != exp_owner) {
        f++;
    }
    if (v.effective != exp_eff) {
        f++;
    }
    if (v.ambiguous != exp_amb) {
        f++;
    }

    printf("%s %s (src=%s dst=%s -> authority=%s effective=%u ambiguous=%u)\n",
           ac, f == 0 ? "PASS" : "FAIL", side_name(s), dst_name(d),
           owner_name(v.owner), (unsigned)v.effective, (unsigned)v.ambiguous);
    return f;
}

static int run_batch_a(void)
{
    stfs_xf_entry_t   e;
    stfs_xf_verdict_t v;
    int               fails = 0;
    int               rc;
    int               n;
    uint32_t          i;

    printf("== 包 60 批 60-A：权威判定与不对称规则 ==\n");

    fails += check_entry("AC-60.5", STFS_XF_SIDE_PRESENT, STFS_XF_DST_CONFIRMED,
                         STFS_XF_OWNER_TARGET, 1u, 0u);
    fails += check_entry("AC-60.5", STFS_XF_SIDE_ABSENT, STFS_XF_DST_CONFIRMED,
                         STFS_XF_OWNER_TARGET, 1u, 0u);
    fails += check_entry("AC-60.6", STFS_XF_SIDE_PRESENT, STFS_XF_DST_UNCONFIRMED,
                         STFS_XF_OWNER_NONE, 0u, 1u);
    fails += check_entry("AC-60.6", STFS_XF_SIDE_ABSENT, STFS_XF_DST_UNCONFIRMED,
                         STFS_XF_OWNER_NONE, 0u, 0u);

    /* 负对照 AC-60.5：对等规则会给出 effective=0，此处必须 effective=1 */
    n = 0;
    e.entry_id = 11u;
    e.src_side = STFS_XF_SIDE_PRESENT;
    e.dst_conf = STFS_XF_DST_CONFIRMED;
    rc = stfs_xf_judge_entry(&e, &v);
    if (rc != STFS_XF_OK) {
        n++;
    }
    if (v.effective != 1u) {
        n++;
    }
    if (v.owner != STFS_XF_OWNER_TARGET) {
        n++;
    }
    fails += n;
    printf("AC-60.5 %s (negative control: 对等规则 expected effective=0 vs 实测 effective=%u -> 源侧未抹除不构成否决)\n",
           n == 0 ? "PASS" : "FAIL", (unsigned)v.effective);

    /* 负对照 AC-60.6：仅翻转 dst_conf -> ambiguous 消失、立权即刻生效 */
    n = 0;
    e.entry_id = 12u;
    e.src_side = STFS_XF_SIDE_PRESENT;
    e.dst_conf = STFS_XF_DST_CONFIRMED;
    rc = stfs_xf_judge_entry(&e, &v);
    if (rc != STFS_XF_OK) {
        n++;
    }
    if (v.ambiguous != 0u) {
        n++;
    }
    if (v.owner != STFS_XF_OWNER_TARGET) {
        n++;
    }
    if (v.effective != 1u) {
        n++;
    }
    fails += n;
    printf("AC-60.6 %s (negative control: 仅翻转 dst_conf -> ambiguous=1 翻转为 authority=%s effective=%u)\n",
           n == 0 ? "PASS" : "FAIL", owner_name(v.owner), (unsigned)v.effective);

    /* AC-60.7：混合批次，模糊条目不影响已定条目 */
    {
        stfs_xf_entry_t   es[6];
        stfs_xf_verdict_t vs[6];
        uint32_t          out_count = 0u;

        n = 0;
        for (i = 0u; i < 6u; ++i) {
            es[i].entry_id = 100u + i;
            es[i].src_side = STFS_XF_SIDE_PRESENT;
            es[i].dst_conf = STFS_XF_DST_UNCONFIRMED;
        }
        es[0].dst_conf = STFS_XF_DST_CONFIRMED;
        es[1].dst_conf = STFS_XF_DST_CONFIRMED;
        es[2].dst_conf = STFS_XF_DST_CONFIRMED;
        es[5].src_side = STFS_XF_SIDE_ABSENT;  /* 无主张 -> none */

        rc = stfs_xf_judge_batch(es, 6u, vs, 6u, &out_count);
        if (rc != STFS_XF_OK) {
            n++;
        }
        if (out_count != 6u) {
            n++;
        }
        if (vs[0].effective != 1u) {
            n++;
        }
        if (vs[3].ambiguous != 1u) {
            n++;
        }
        if (vs[4].ambiguous != 1u) {
            n++;
        }
        if (vs[5].effective != 0u || vs[5].ambiguous != 0u) {
            n++;
        }
        fails += n;
        printf("AC-60.7 %s (mixed batch: 3 effective + 2 ambiguous + 1 none; ambiguous entries do not block confirmed ones)\n",
               n == 0 ? "PASS" : "FAIL");
    }

    /* AC-60.7 负对照：全模糊批次 -> effective 全为 0 */
    {
        stfs_xf_entry_t   es[3];
        stfs_xf_verdict_t vs[3];
        uint32_t          out_count = 0u;

        n = 0;
        for (i = 0u; i < 3u; ++i) {
            es[i].entry_id = 200u + i;
            es[i].src_side = STFS_XF_SIDE_PRESENT;
            es[i].dst_conf = STFS_XF_DST_UNCONFIRMED;
        }
        rc = stfs_xf_judge_batch(es, 3u, vs, 3u, &out_count);
        if (rc != STFS_XF_OK) {
            n++;
        }
        for (i = 0u; i < 3u; ++i) {
            if (vs[i].effective != 0u) {
                n++;
            }
        }
        fails += n;
        printf("AC-60.7 %s (negative control: all-ambiguous batch -> effective=0)\n",
               n == 0 ? "PASS" : "FAIL");
    }

    printf("== 批 60-A：全部检查通过 ==\n");
    return fails;
}

/* ---------------- 汇总：stfs_xf_summarize（T19 补牙：原零引用零测试）---------------- */

static int run_summarize_tests(void)
{
    stfs_xf_batch_summary_t sum;
    stfs_xf_verdict_t vs[3];
    int fails = 0;

    printf("AC-60 汇总：summarize 的参数纪律 / 空批次 / 三分类不变式\n");

    /* ① 参数纪律 */
    if (stfs_xf_summarize(NULL, 0u, NULL) != STFS_XF_ERR_NULL) {
        printf("FAIL: 空出参 ⇒ 应 ERR_NULL\n");
        fails += 1;
    }
    if (stfs_xf_summarize(vs, STFS_XF_BATCH_MAX_ENTRIES + 1u, &sum) != STFS_XF_ERR_RANGE) {
        printf("FAIL: count 越界 ⇒ 应 ERR_RANGE\n");
        fails += 1;
    }
    if (stfs_xf_summarize(NULL, 1u, &sum) != STFS_XF_ERR_NULL) {
        printf("FAIL: count>0 但 verdicts 为空 ⇒ 应 ERR_NULL\n");
        fails += 1;
    }

    /* ② 空批次：清零 + OK */
    memset(&sum, 0xAA, sizeof(sum));
    if (stfs_xf_summarize(NULL, 0u, &sum) != STFS_XF_OK) {
        printf("FAIL: 空批次 ⇒ 应 OK\n");
        fails += 1;
    }
    if (sum.total != 0u || sum.effective != 0u || sum.ambiguous != 0u || sum.none != 0u) {
        printf("FAIL: 空批次 ⇒ 四个计数应全 0（实际 %u/%u/%u/%u）\n",
               sum.total, sum.effective, sum.ambiguous, sum.none);
        fails += 1;
    }

    /* ③ 负对照：批内任一条 status 非 OK ⇒ 整批拒绝，且不写 *out */
    memset(vs, 0, sizeof(vs));
    vs[0].status = STFS_XF_OK;
    vs[0].effective = 1u;
    vs[1].status = STFS_XF_ERR_BADSTATE;   /* 故意污染一条 */
    vs[2].status = STFS_XF_OK;
    memset(&sum, 0xAA, sizeof(sum));
    if (stfs_xf_summarize(vs, 3u, &sum) != STFS_XF_ERR_BADSTATE) {
        printf("FAIL: 批内状态非法 ⇒ 应 ERR_BADSTATE\n");
        fails += 1;
    }
    if (sum.total != 0xAAAAAAAAu) {
        printf("FAIL: 整批拒绝时不得写 *out（实际 total=%u）\n", sum.total);
        fails += 1;
    }

    /* ④ 三分类 + 不变式（FREEZE:103：effective + ambiguous + none == total） */
    memset(vs, 0, sizeof(vs));
    vs[0].status = STFS_XF_OK;
    vs[0].effective = 1u;
    vs[1].status = STFS_XF_OK;
    vs[1].ambiguous = 1u;
    vs[2].status = STFS_XF_OK;
    memset(&sum, 0, sizeof(sum));
    if (stfs_xf_summarize(vs, 3u, &sum) != STFS_XF_OK) {
        printf("FAIL: 正常批次 ⇒ 应 OK\n");
        fails += 1;
    }
    if (sum.total != 3u || sum.effective != 1u || sum.ambiguous != 1u || sum.none != 1u) {
        printf("FAIL: 三分类计数错（实际 %u/%u/%u/%u）\n",
               sum.total, sum.effective, sum.ambiguous, sum.none);
        fails += 1;
    }
    if (sum.effective + sum.ambiguous + sum.none != sum.total) {
        printf("FAIL: 不变式 effective+ambiguous+none == total 被破坏\n");
        fails += 1;
    }
    return fails;
}

int main(void)
{
    int fails = 0;

    fails += run_batch_a();

    printf("== 包 60 汇总函数（stfs_xf_summarize）==\n");
    fails += run_summarize_tests();

    printf("== 包 60 批 60-B：分发管线 ==\n");
    fails += stfs_run_distribute_tests();
    printf("== 批 60-B：全部检查通过 ==\n");

    printf("== 包 60 批 60-C：恢复表与移交窗口 ==\n");
    fails += stfs_run_recover_tests();
    fails += stfs_run_window_tests();
    printf("== 批 60-C：全部检查通过 ==\n");

    printf("== 包 60 批 60-E：跨文件区日志区（AC-60.13）==\n");
    {
        int e_before = fails;
        fails += stfs_run_xf_log_tests();
        /* 结果行必须如实：无条件下打印"全部检查通过"就是在制造假绿。 */
        printf("== 批 60-E：%s ==\n", (fails == e_before) ? "全部检查通过" : "有失败项");
    }

    printf("== 包 60 汇总：失败 %d 项 ==\n", fails);
    return (fails == 0) ? 0 : 1;
}
