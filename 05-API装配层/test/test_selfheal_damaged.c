/*
 * test_selfheal_damaged.c — 包 05 · SELFHEAL 2（task-212）：② 态无账只读通道（身份明、内容坏）
 * ============================================================================
 * 测什么：
 *   ① 默认关：总账两副本皆坏 + STFS_MOUNT_READ_ONLY ⇒ volume_open 仍失败（行为逐字不变）；
 *   ② 映射门槛：STFS_MOUNT_ALLOW_DAMAGED_RO 单独给（不带 READ_ONLY）⇒ INVALID_ARG；
 *   ③ 开 + 只读 + 合法簇大小 ⇒ 无账只读打开成功：
 *        read_only=1、ledger.valid=0、ext_valid=0、tables_present=0、
 *        degrade_reason=STFS_META_DEGRADE_DAMAGED_NO_LEDGER、
 *        dirty_verdict=FROM_CRASH、dirty=1、reasons 含 LEDGER_UNUSABLE；
 *        且写一律被拒（stfs_meta_write_allowed == READ_ONLY）；
 *   ④ 簇大小缺失（0）⇒ 仍失败（不猜几何）；
 *   ⑤ 不粘位：随后不带公开位重开 ⇒ 40 内部位被 05 清掉，又回到失败。
 *
 * 走的是 api->volume_open = 产品路径同一个 ea_volume_open（05 的映射点）。
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ========================================================================== */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include "meta.h"
#include <stdio.h>
#include <string.h>

static int sd_checks;
static int sd_fails;

#define SD_CHECK(cond, what)                                               \
    do {                                                                   \
        sd_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            sd_fails++;                                                    \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} sd_ctx;

static void sd_ha_dummy(void) {}

/* 直接走 api->volume_open（05 的 ea_volume_open）—— 不含建表位（建表是写盘动作）。 */
static stfs_status_t sd_open(const stfs_api_v1_t *api, stfs_mnt_t *m, uint64_t flags,
                             uint32_t cluster_size, stfs_handle_t *out_vol,
                             stfs_volume_info_t *out_info)
{
    stfs_volume_open_options_t vo;
    stfs_volume_meta_mem_t mm;
    stfs_handle_t vh = STFS_HANDLE_INVALID;
    stfs_volume_info_t vi;
    stfs_status_t rc;

    (void)sd_ha_dummy;
    (void)stfs_mnt_unmount(m);
    (void)memset(sd_ctx.raw, 0, sizeof(sd_ctx.raw));
    /* 每次开都重新格式化（mnt_bind 在 format 里把 storage/宿主通道填好）→ 再把两份总账的
     *   v1 魔数各清 8 字节：这是 ② 态「身份明（卷头 v3 在）、内容坏（账本读不出来）」的精确形态。 */
    {
        uint64_t slba;
        stfs_status_t frc = stfs_mnt_format(m, "shdmg", 40u, 41u);

        if (frc != STFS_OK) { return frc; }
        slba = stfs_layout_secondary_ledger_lba((uint64_t)m->sectors);
        (void)memset(m->image + (size_t)((uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA * 512ull), 0, 8u);
        (void)memset(m->image + (size_t)(slba * 512ull), 0, 8u);
    }
    memset(&vo, 0, sizeof(vo));
    memset(&vi, 0, sizeof(vi));
    memset(&mm, 0, sizeof(mm));
    mm.struct_size = (uint32_t)sizeof(mm);
    mm.stage = m->stage;
    mm.stage_bytes = m->stage_bytes;
    mm.obj_scratch = m->obj_scratch;
    mm.obj_scratch_bytes = m->obj_scratch_bytes;
    vo.struct_size = (uint32_t)sizeof(vo);
    vo.device = "selfheal-damaged";
    vo.flags = flags;
    vo.cluster_size = cluster_size;
    vo.meta_mem = &mm;
    vo.ctx_storage = (void *)sd_ctx.raw;
    vo.ctx_size = (uint32_t)sizeof(sd_ctx.raw);
    rc = api->volume_open(&vo, &vh, &vi);
    if (out_vol != NULL) { *out_vol = vh; }
    if (out_info != NULL) { *out_info = vi; }
    return rc;
}

static void test_selfheal_damaged(void)
{
    SD_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(sd_ctx.raw), "H-16: sd_ctx.raw >= stfs_ea_main_bytes()");
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_meta_context_t *ctx;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_volume_info_t info;
    uint64_t sec_lba;
    stfs_status_t rc;

    printf("-- SELFHEAL 2b（task-212）：② 态无账只读（身份明、内容坏）--\n");
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    SD_CHECK(rc == STFS_OK && api != NULL && api->volume_open != NULL, "公开面取表成功");
    if (api == NULL || api->volume_open == NULL) { return; }

    memset(&m, 0, sizeof(m));
    rc = stfs_mnt_init(&m, STFS_MNT_DEFAULT_SECTORS, STFS_MNT_DEFAULT_CLUSTER,
                       (void *)sd_ctx.raw, (uint32_t)sizeof(sd_ctx.raw));
    SD_CHECK(rc == STFS_OK, "夹具初始化");
    if (rc != STFS_OK) { return; }
    sec_lba = stfs_layout_secondary_ledger_lba((uint64_t)m.sectors);
    (void)sec_lba;

    /* ① 默认关：只读挂载仍失败。
     * ② 不带 READ_ONLY 的允许位 ⇒ INVALID_ARG（映射点拒绝自相矛盾的组合）。 */
    rc = sd_open(api, &m, (uint64_t)STFS_MOUNT_READ_ONLY, 4096u, &vol, &info);
    printf("   默认(仅只读)        rc=%d\n", (int)rc);
    SD_CHECK(rc != STFS_OK && vol == STFS_HANDLE_INVALID,
             "① 默认关：总账两副本坏 ⇒ volume_open 仍失败（行为逐字不变）");
    rc = sd_open(api, &m, (uint64_t)STFS_MOUNT_ALLOW_DAMAGED_RO, 4096u, &vol, &info);
    printf("   允许位无只读        rc=%d\n", (int)rc);
    SD_CHECK(rc == STFS_ERR_INVALID_ARG, "② ALLOW_DAMAGED_RO 必须与 READ_ONLY 同用（否则 INVALID_ARG）");
    rc = sd_open(api, &m, (uint64_t)(STFS_MOUNT_READ_ONLY | STFS_MOUNT_ALLOW_DAMAGED_RO),
                 0u, &vol, &info);
    printf("   允许位无簇大小      rc=%d\n", (int)rc);
    SD_CHECK(rc != STFS_OK, "④ 簇大小为 0 ⇒ 仍失败（不猜几何）");

    /* ③ 开 + 只读 + 卷头簇大小 ⇒ 无账只读打开成功，且状态如实（不是「已确认」）。 */
    rc = sd_open(api, &m, (uint64_t)(STFS_MOUNT_READ_ONLY | STFS_MOUNT_ALLOW_DAMAGED_RO),
                 4096u, &vol, &info);
    printf("   无账只读            rc=%d vol=%d cluster=%u\n",
           (int)rc, (int)(vol != STFS_HANDLE_INVALID), (unsigned)info.cluster_size);
    SD_CHECK(rc == STFS_OK && vol != STFS_HANDLE_INVALID, "③ ② 态无账只读打开成功");
    if (rc == STFS_OK && vol != STFS_HANDLE_INVALID) {
        ctx = stfs_mnt_ctx(&m);
        SD_CHECK(ctx != NULL && ctx->read_only == 1u, "③ read_only=1（② 态只读放行）");
        SD_CHECK(ctx != NULL && ctx->ledger.valid == 0u && ctx->ledger.ext_valid == 0u,
                 "③ 不造假账：ledger.valid=0 / ext_valid=0");
        SD_CHECK(ctx != NULL && ctx->status.tables_present == 0u, "③ tables_present=0");
        SD_CHECK(ctx != NULL &&
                 ctx->status.degrade_reason == (uint32_t)STFS_META_DEGRADE_DAMAGED_NO_LEDGER,
                 "③ degrade_reason=DAMAGED_NO_LEDGER");
        SD_CHECK(ctx != NULL && ctx->status.dirty_verdict == (uint32_t)STFS_META_DIRTY_FROM_CRASH &&
                 ctx->status.dirty == 1u &&
                 (ctx->status.dirty_reasons & (uint32_t)STFS_META_DIRTY_R_LEDGER_UNUSABLE) != 0u,
                 "③ dirty=FROM_CRASH + LEDGER_UNUSABLE 证据位");
        SD_CHECK(ctx != NULL && stfs_meta_ledger_repair(ctx, 0u, NULL) == STFS_ERR_READ_ONLY,
                 "③ 写一律被拒（写面入口 ledger_repair ⇒ READ_ONLY）");
        SD_CHECK(ctx != NULL && ctx->ledger.cluster_size == 4096u &&
                 info.cluster_size == 4096u, "③ 簇大小来自调用方给的卷头值");
        SD_CHECK(api->volume_close(vol) == STFS_OK, "③ 关闭卷成功");
    }

    /* ⑤ 不粘位：随后不带公开位重开 ⇒ 05 清掉 40 内部位 ⇒ 回到失败。 */
    rc = sd_open(api, &m, (uint64_t)STFS_MOUNT_READ_ONLY, 4096u, &vol, &info);
    printf("   重开不带允许位      rc=%d\n", (int)rc);
    SD_CHECK(rc != STFS_OK && vol == STFS_HANDLE_INVALID,
             "⑤ 不粘位：去掉公开位后回到默认失败");

    stfs_mnt_release(&m);
}

int stfs_run_selfheal_damaged_tests(int *out_checks, int *out_fails)
{
    sd_checks = 0;
    sd_fails = 0;
    test_selfheal_damaged();
    printf("[05-SELFHEAL2B] %s ② 态无账只读，检查 %d 项，失败 %d 项\n",
           (sd_fails == 0) ? "PASS" : "FAIL", sd_checks, sd_fails);
    if (out_checks != NULL) { *out_checks = sd_checks; }
    if (out_fails != NULL) { *out_fails = sd_fails; }
    return (sd_fails == 0) ? 0 : 1;
}
