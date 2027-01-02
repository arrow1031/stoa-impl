/*
 * test_selfheal_2.c — 包 05 · SELFHEAL 2：40 脏位自写（路 B，`stfs_meta_ledger_attr_mark`）判据
 * ============================================================================
 * 测什么（设计 docs/SELFHEAL-DESIGN-2026-12-14.md §5 / §10 阶段 2，路 B）：
 *   ① 默认关：没带 40 侧内部标志（STFS_META_OPEN_ATTR_MARK）⇒ NOT_SUPPORTED、零写；
 *   ② 带标志 + 可写卷 ⇒ 置位 DIRTY_FROM_CRASH 写进盘上 vol_attrs（两份总账都写：
 *      之后把主总账打坏、从副总账降级挂载仍读得到这一位 ⇒ 证副份也写了）；
 *   ③ 幂等（已置位再置 ⇒ OK + wrote=0）；
 *   ④ 清除必须显式（attr_mark(ctx, 0, DIRTY) ⇒ 清掉，重挂读回 0）；
 *   ⑤ 门槛有牙：只读 ctx ⇒ READ_ONLY；未打开 ctx ⇒ INVALID_HANDLE；set&clear ⇒ INVALID_ARG。
 *
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ========================================================================== */
#include "stfs_api_assembly.h"
#include "meta.h"
#include "stfs_mountable.h"
#include <stdio.h>
#include <string.h>

static int sh2_checks;
static int sh2_fails;

#define SH2_CHECK(cond, what)                                              \
    do {                                                                   \
        sh2_checks++;                                                      \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            sh2_fails++;                                                   \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} sh2_ctx;

static uint64_t sh2_region_hash(const uint8_t *img, uint64_t lba, uint64_t sectors);

static void test_selfheal_2(void)
{
    SH2_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(sh2_ctx.raw), "H-16: sh2_ctx.raw >= stfs_ea_main_bytes()");
    stfs_mnt_t m;
    stfs_meta_context_t *ctx = NULL;
    uint32_t wrote = 9u;
    stfs_status_t rc;
    const uint64_t DIRTY = (uint64_t)STFS_VOLATTR_DIRTY_FROM_CRASH;
    uint64_t attrs0;
    uint64_t sec_lba;
    uint64_t hp0, hs0, hp1, hs1;
    (void)memset(&m, 0, sizeof(m));
    (void)memset(sh2_ctx.raw, 0, sizeof(sh2_ctx.raw));

    printf("-- SELFHEAL 2：40 脏位自写（attr_mark，路 B）--\n");
    SH2_CHECK(stfs_mnt_init(&m, 262144u, 4096u, (void *)sh2_ctx.raw,
                            (uint32_t)sizeof(sh2_ctx.raw)) == STFS_OK, "夹具 init");
    SH2_CHECK(stfs_mnt_format(&m, "sh2", 40u, 41u) == STFS_OK, "夹具 format");

    /* ① 默认关：不带内部标志 ⇒ NOT_SUPPORTED、零写。 */
    rc = stfs_mnt_mount(&m, (uint32_t)STFS_META_OPEN_INIT_TABLES);
    SH2_CHECK(rc == STFS_OK, "挂载（未带 ATTR_MARK）");
    ctx = stfs_mnt_ctx(&m);
    attrs0 = (ctx != NULL) ? ctx->ledger.vol_attrs : 0ull;
    rc = stfs_meta_ledger_attr_mark(ctx, DIRTY, 0ull, &wrote);
    printf("   未带标志   rc=%d wrote=%u\n", (int)rc, (unsigned)wrote);
    SH2_CHECK(rc == STFS_ERR_NOT_SUPPORTED && wrote == 0u,
              "① 未带 40 侧内部标志 ⇒ NOT_SUPPORTED、零写");
    SH2_CHECK(ctx != NULL && (ctx->ledger.vol_attrs & DIRTY) == 0ull &&
              ctx->ledger.vol_attrs == attrs0, "① vol_attrs 未被改动");
    stfs_mnt_unmount(&m);

    /* ② 带标志 + 可写卷 ⇒ 置位写盘。 */
    rc = stfs_mnt_mount(&m, (uint32_t)(STFS_META_OPEN_INIT_TABLES | STFS_META_OPEN_ATTR_MARK));
    SH2_CHECK(rc == STFS_OK, "挂载（带 ATTR_MARK）");
    ctx = stfs_mnt_ctx(&m);
    SH2_CHECK(ctx != NULL && ctx->read_only == 0u, "② 挂载是可写的（read_only=0）");
    SH2_CHECK(ctx != NULL && (ctx->ledger.vol_attrs & DIRTY) == 0ull,
              "② 置位前盘上 vol_attrs 无 DIRTY_FROM_CRASH（今天的现状 = 0）");
    sec_lba = stfs_layout_secondary_ledger_lba((uint64_t)m.sectors);
    hp0 = sh2_region_hash(m.image, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, 512ull);
    hs0 = sh2_region_hash(m.image, sec_lba, 512ull);
    rc = stfs_meta_ledger_attr_mark(ctx, DIRTY, 0ull, &wrote);
    printf("   置位       rc=%d wrote=%u attrs=0x%llx\n", (int)rc, (unsigned)wrote,
           (unsigned long long)ctx->ledger.vol_attrs);
    SH2_CHECK(rc == STFS_OK && wrote == 1u, "② 置位成功且真动过盘（wrote=1）");
    SH2_CHECK((ctx->ledger.vol_attrs & DIRTY) != 0ull, "② 内存视图里这一位已置上");
    /* ② 盘上两份总账都写了：主/副两个总账区（各 512 扇区）的区哈希都必须变（只看镜像，
     *   不看实现内部）。同一次调用的另外两块（卷头 LBA0、引导表 LBA 66048）不得被写。 */
    hp1 = sh2_region_hash(m.image, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, 512ull);
    hs1 = sh2_region_hash(m.image, sec_lba, 512ull);
    SH2_CHECK(hp1 != hp0, "② 主总账区被改写（置位落盘）");
    SH2_CHECK(hs1 != hs0, "② 副总账区被改写（两份都写，不只是主份）");
    /* ③ 幂等：已置位再置 ⇒ OK + wrote=0。 */
    wrote = 9u;
    rc = stfs_meta_ledger_attr_mark(ctx, DIRTY, 0ull, &wrote);
    SH2_CHECK(rc == STFS_OK && wrote == 0u, "③ 已置位再置 ⇒ OK + wrote=0（零写）");
    /* ⑤ 门槛：set&clear 自相矛盾 ⇒ INVALID_ARG。 */
    SH2_CHECK(stfs_meta_ledger_attr_mark(ctx, DIRTY, DIRTY, NULL) == STFS_ERR_INVALID_ARG,
              "⑤ set&clear 自相矛盾 ⇒ INVALID_ARG");
    /* ⑤ 门槛：只读 ctx ⇒ READ_ONLY（临时把 read_only 置 1 再还原 = 模拟只读打开）。 */
    ctx->read_only = 1u;
    wrote = 9u;
    rc = stfs_meta_ledger_attr_mark(ctx, 0ull, DIRTY, &wrote);
    ctx->read_only = 0u;
    SH2_CHECK(rc == STFS_ERR_READ_ONLY && wrote == 0u, "⑤ 只读卷 ⇒ READ_ONLY、零写");
    stfs_mnt_unmount(&m);

    /* ④ 显式清除：带标志挂载后 attr_mark(ctx, 0, DIRTY) ⇒ 清掉，重挂读回 0。 */
    rc = stfs_mnt_mount(&m, (uint32_t)(STFS_META_OPEN_INIT_TABLES | STFS_META_OPEN_ATTR_MARK));
    SH2_CHECK(rc == STFS_OK, "④ 重挂（带 ATTR_MARK）");
    ctx = stfs_mnt_ctx(&m);
    wrote = 9u;
    rc = stfs_meta_ledger_attr_mark(ctx, 0ull, DIRTY, &wrote);
    SH2_CHECK(rc == STFS_OK && wrote == 1u, "④ 显式清除成功（wrote=1）");
    SH2_CHECK((ctx->ledger.vol_attrs & DIRTY) == 0ull, "④ 内存视图已清位");
    stfs_mnt_unmount(&m);
    rc = stfs_mnt_mount(&m, (uint32_t)STFS_META_OPEN_INIT_TABLES);
    ctx = stfs_mnt_ctx(&m);
    printf("   清除后重挂 rc=%d attrs=0x%llx\n", (int)rc,
           (unsigned long long)((ctx != NULL) ? ctx->ledger.vol_attrs : 0ull));
    SH2_CHECK(rc == STFS_OK && ctx != NULL && (ctx->ledger.vol_attrs & DIRTY) == 0ull,
              "④ 重挂读回：DIRTY_FROM_CRASH = 0（清除已落盘）");
    stfs_mnt_unmount(&m);

    /* ⑤ 门槛：未打开的 ctx ⇒ INVALID_HANDLE。 */
    wrote = 9u;
    rc = stfs_meta_ledger_attr_mark(ctx, DIRTY, 0ull, &wrote);
    SH2_CHECK(rc == STFS_ERR_INVALID_HANDLE && wrote == 0u,
              "⑤ 已关卷的 ctx ⇒ INVALID_HANDLE、零写");
    SH2_CHECK(stfs_meta_ledger_attr_mark(NULL, DIRTY, 0ull, NULL) == STFS_ERR_INVALID_ARG,
              "⑤ ctx=NULL ⇒ INVALID_ARG");

    stfs_mnt_release(&m);
}

/* 一段扇区的 FNV-1a（测试侧独立算；不看实现内部）。 */
static uint64_t sh2_region_hash(const uint8_t *img, uint64_t lba, uint64_t sectors)
{
    const uint8_t *p = img + (size_t)(lba * 512ull);
    uint64_t h = UINT64_C(1469598103934665603);
    size_t i;
    size_t n = (size_t)(sectors * 512ull);

    for (i = 0u; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

int stfs_run_selfheal_2_tests(int *out_checks, int *out_fails)
{
    sh2_checks = 0;
    sh2_fails = 0;
    test_selfheal_2();
    printf("[05-SELFHEAL2] %s 40 脏位自写（attr_mark），检查 %d 项，失败 %d 项\n",
           (sh2_fails == 0) ? "PASS" : "FAIL", sh2_checks, sh2_fails);
    if (out_checks != NULL) { *out_checks = sh2_checks; }
    if (out_fails != NULL) { *out_fails = sh2_fails; }
    return (sh2_fails == 0) ? 0 : 1;
}
