/*
 * test/test_volume.c — `AC-D0.20`（创建：重叠/越界）/ `AC-D0.21`（移除与空洞）
 *                       / `AC-D0.22`（空间调整：扩与缩）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。入口 `d0_run_volume()` 由 `test_guid.c` 的 main 调用。
 *
 * 本文件里的区间一律按**半开** `[start, start+count)` 读：
 * 相邻分区（前者末尾 == 后者起始）**不算重叠**——这是最容易写错的地方，
 * 每个正例都配了专门打这一点的负对照。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_volume.h"
#include "d0_geometry.h"
#include <stdio.h>

static int g_fail;
static int g_checks;

static void d0_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static void d0_zero(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0u; i < n; ++i) {
        b[i] = 0u;
    }
}

static void vol_part(d0_partition_t *p, uint64_t start, uint64_t count)
{
    d0_zero(p, sizeof(*p));
    p->start_lba = start;
    p->count = count;
    p->type_byte = 0x83u;      /* 非本 FS 的真实 MBR 类型：D0 只搬运（AC-D0.16） */
    p->present = 1u;
}

/* 几何：块 512 / 簇 4096（LBA 必须是 8 的倍数）；盘 262144 扇区（128 MiB）。 */
static void vol_setup(d0_part_set_t *set, d0_geometry_t *g, d0_usable_t *u)
{
    d0_expect(d0_volume_init(set) == STFS_OK, "集合初始化");
    d0_expect(d0_geometry_init(g, 512u, 4096u, 262144u) == STFS_OK, "几何初始化");
    d0_expect(d0_geometry_usable_mbr(262144u, u) == STFS_OK, "可用区间");
}

/* ---------------------------------------------------------------- AC-D0.20 */

static void vol_case_create(void)
{
    d0_part_set_t set;
    d0_geometry_t g;
    d0_usable_t u;
    d0_partition_t p;
    uint32_t cases = 0u;
    int f0 = g_fail;

    vol_setup(&set, &g, &u);

    /* ① 三个分区，逐个相邻（半开区间上"贴着"必须都能建） */
    vol_part(&p, 2048u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_OK, "第一个分区建立");
    cases++;
    vol_part(&p, 3048u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_OK, "与前者末尾相邻：必须成功");
    cases++;
    vol_part(&p, 4048u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_OK, "继续相邻：必须成功");
    cases++;
    d0_expect(set.count == 3u, "集合里确有 3 个分区");

    /* ② 重叠：与中间分区部分相交 ⇒ 明确报错 */
    vol_part(&p, 3000u, 400u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_ERR_ALREADY_EXISTS,
              "部分相交 ⇒ STFS_ERR_ALREADY_EXISTS");
    cases++;
    /* ③ 重叠：完全包含既有分区 ⇒ 同样报错 */
    vol_part(&p, 2048u, 3000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_ERR_ALREADY_EXISTS,
              "包含既有分区 ⇒ STFS_ERR_ALREADY_EXISTS");
    cases++;
    /* ④ 越界 ⇒ 明确报错 */
    vol_part(&p, 262000u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_ERR_INVALID_ARG,
              "越界 ⇒ STFS_ERR_INVALID_ARG");
    cases++;
    /* ⑤ 起始不对齐 ⇒ 明确报错（不得自动向上取整） */
    vol_part(&p, 2049u, 100u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_ERR_ALIGN_INVALID,
              "起始不对齐 ⇒ STFS_ERR_ALIGN_INVALID");
    cases++;
    d0_expect(set.count == 3u, "被拒的请求不得改变集合");

    printf("[D0-AC-D0.20] %s cases=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)cases);

    /* 负对照：相邻不重叠必须成功；而"多占 1 扇区"必须报错——两条都跑 */
    f0 = g_fail;
    {
        d0_part_set_t s2;
        d0_partition_t q;
        vol_setup(&s2, &g, &u);
        vol_part(&p, 2048u, 1000u);
        d0_expect(d0_volume_create(&s2, &p, &g, &u) == STFS_OK, "前件：建立 [2048,3048)");
        vol_part(&q, 3048u, 1000u);
        d0_expect(d0_volume_create(&s2, &q, &g, &u) == STFS_OK,
                  "恰好相邻（3048 == 2048+1000）必须成功（半开区间，不得当闭区间）");
        d0_expect(s2.parts[0].start_lba + s2.parts[0].count == s2.parts[1].start_lba,
                  "相邻关系确实成立");
        vol_part(&q, 3040u, 9u);
        d0_expect(d0_volume_create(&s2, &q, &g, &u) == STFS_ERR_ALREADY_EXISTS,
                  "只多占 1 扇区（[3040,3049) 撞 [3048,4048)）必须报错");
    }
    printf("[D0-AC-D0.20-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.21 */

static void vol_case_remove(void)
{
    d0_part_set_t set;
    d0_geometry_t g;
    d0_usable_t u;
    d0_partition_t p1, p2, p3, before1, before3;
    d0_gap_t gap;
    d0_gap_report_t rep;
    int f0 = g_fail;

    vol_setup(&set, &g, &u);
    vol_part(&p1, 2048u, 1000u);
    vol_part(&p2, 3048u, 1000u);
    vol_part(&p3, 4048u, 1000u);
    d0_expect(d0_volume_create(&set, &p1, &g, &u) == STFS_OK, "建立 p1");
    d0_expect(d0_volume_create(&set, &p2, &g, &u) == STFS_OK, "建立 p2");
    d0_expect(d0_volume_create(&set, &p3, &g, &u) == STFS_OK, "建立 p3");
    before1 = set.parts[0];
    before3 = set.parts[2];

    /* ① 移除不存在的分区 ⇒ 明确报错 */
    d0_expect(d0_volume_remove(&set, 3u, NULL) == STFS_ERR_NOT_FOUND,
              "移除不存在的分区 ⇒ STFS_ERR_NOT_FOUND");
    d0_expect(set.count == 3u, "失败的移除不得改变集合");

    /* ② 移除中间分区：只释放它，两侧分区**各自完整** */
    gap.start_lba = 0u;
    gap.count = 0u;
    d0_expect(d0_volume_remove(&set, 1u, &gap) == STFS_OK, "移除中间分区成功");
    d0_expect(set.count == 2u, "移除后只剩 2 个");
    d0_expect(set.parts[0].start_lba == before1.start_lba &&
              set.parts[0].count == before1.count,
              "左侧分区不得被误扩（start/count 一字不改）");
    d0_expect(set.parts[1].start_lba == before3.start_lba &&
              set.parts[1].count == before3.count,
              "右侧分区不得被误扩");
    d0_expect(gap.start_lba == 3048u && gap.count == 1000u,
              "被释放的区间必须如实报告（空洞位置）");

    /* ③ 空洞报告：三处空闲（被释放的那段在中间） */
    d0_expect(d0_volume_gaps(&set, &u, &rep) == STFS_OK, "空洞报告");
    d0_expect(rep.count == 3u, "移除中间分区后有 3 段空闲");
    d0_expect(rep.gaps[1].start_lba == 3048u && rep.gaps[1].count == 1000u,
              "中间那一段空闲正是被释放的区间");
    printf("[D0-AC-D0.21] %s gaps=%u\n", (g_fail == f0) ? "PASS" : "FAIL",
           (unsigned)rep.count);

    /* 负对照：把分区全部移除后，相邻空闲**只在报告里**合并为一段 */
    f0 = g_fail;
    d0_expect(d0_volume_remove(&set, 0u, NULL) == STFS_OK, "移除剩下的第一个");
    d0_expect(d0_volume_remove(&set, 0u, NULL) == STFS_OK, "移除剩下的第二个");
    d0_expect(set.count == 0u, "集合已空");
    d0_expect(d0_volume_gaps(&set, &u, &rep) == STFS_OK, "空集合的空洞报告");
    d0_expect(rep.count == 1u, "相邻空闲在报告里合并为 1 段");
    d0_expect(rep.gaps[0].start_lba == 1u && rep.gaps[0].count == 262143u,
              "合并后的空闲区间 = 整个可用区");
    d0_expect(rep.total_free == 262143u, "空闲总量 = 可用区大小");
    printf("[D0-AC-D0.21-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.22 */

static void vol_case_resize(void)
{
    d0_part_set_t set;
    d0_geometry_t g;
    d0_usable_t u;
    d0_partition_t p;
    int f0 = g_fail;

    vol_setup(&set, &g, &u);
    vol_part(&p, 2048u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_OK, "建立 p1 = [2048, 3048)");
    vol_part(&p, 3048u, 1000u);
    d0_expect(d0_volume_create(&set, &p, &g, &u) == STFS_OK, "建立后邻 p2 = [3048, 4048)");

    /* 缩到恰好等于已用空间 ⇒ 成功 */
    d0_expect(d0_volume_resize(&set, 0u, 600u, 600u, &u) == STFS_OK,
              "缩到恰好等于已用空间：成功");
    /* 扩回原尺寸 ⇒ 成功（此时与后邻相邻，不算重叠） */
    d0_expect(d0_volume_resize(&set, 0u, 1000u, 0u, &u) == STFS_OK,
              "扩回原尺寸（与后邻相邻）：成功");
    d0_expect(set.parts[0].count == 1000u, "调整后长度被更新");
    printf("[D0-AC-D0.22] %s\n", (g_fail == f0) ? "PASS" : "FAIL");

    /* 负对照：三条都跑（缩小于已用 / 扩与后邻重叠 / 扩到恰好上限成功） */
    f0 = g_fail;
    /* ① 缩到小于已用空间 ⇒ 必须报错 */
    d0_expect(d0_volume_resize(&set, 0u, 500u, 600u, &u) == STFS_ERR_INVALID_ARG,
              "缩到小于已用空间 ⇒ 必须报错");
    d0_expect(set.parts[0].count == 1000u, "被拒的缩不得改变长度");
    /* ② 扩到与后邻重叠（多 1 扇区即侵 3048）⇒ 必须报错 */
    d0_expect(d0_volume_resize(&set, 0u, 1001u, 0u, &u) == STFS_ERR_ALREADY_EXISTS,
              "扩到与后邻重叠 ⇒ 必须报错");
    /* ③ 移除后邻后，扩到**恰好等于上限** ⇒ 必须成功 */
    d0_expect(d0_volume_remove(&set, 1u, NULL) == STFS_OK, "移除后邻");
    d0_expect(d0_volume_resize(&set, 0u, (262143u - 2048u + 1u), 0u, &u) == STFS_OK,
              "扩到恰好等于可用上限：必须成功");
    d0_expect(set.parts[0].start_lba + set.parts[0].count - 1u == 262143u,
              "末 LBA 恰好等于上限");
    /* 再多 1 扇区 ⇒ 必须报错 */
    d0_expect(d0_volume_resize(&set, 0u, (262143u - 2048u + 2u), 0u, &u) == STFS_ERR_INVALID_ARG,
              "超出上限 1 扇区 ⇒ 必须报错");
    printf("[D0-AC-D0.22-NEG] %s cases=3\n", (g_fail == f0) ? "PASS" : "FAIL");
}

int d0_run_volume(void)
{
    vol_case_create();
    vol_case_remove();
    vol_case_resize();
    printf("    （卷管理检查项 %d；失败 %d）\n", g_checks, g_fail);
    return g_fail;
}
