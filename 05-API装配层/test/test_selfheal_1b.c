/*
 * test_selfheal_1b.c — 包 05 · SELFHEAL 1b：内核子表 ⑳ format_resume 的判据
 * ============================================================================
 * 测的是什么（设计 docs/SELFHEAL-DESIGN-2026-12-14.md §十 阶段 1b）：
 *   ① 内核子表成员在位（非 NULL）且可用：真按驱动同样的两段调用（先不带工作内存，
 *      需要时报 BUFFER_TOO_SMALL + need_bytes，再按它分配一次）。
 *   ② 半格式化镜像（意图记录 BEGIN + 只写了前缀）⇒ 补全成完整卷：总账两份、卷头两份、
 *      引导表；marker 置 CLEAR；再调一次是 NOOP 且零写（幂等）。
 *   ③ 负对照（都要求**零写**，读数用夹具的 write_calls）：
 *      · 全零镜像（无意图记录）⇒ CANNOT / why=NO_MARKER；
 *      · 容量不符（几何不符）⇒ CANNOT / why=GEOMETRY；
 *      · 主 marker 残骸（魔数对、CRC 不过）⇒ CANNOT / why=MARKER_RESIDUE；
 *      · 完整卷（marker CLEAR）⇒ NOOP、零写。
 *   ④ TOOL 产出者（origin=TOOL，目标态含根日志区头 S5）⇒ 补全后根日志区头在位。
 *
 * 为什么这算「挂载路径的判据」：驱动挂载漏斗调的就是这一个成员（stfs_win.c 的
 *   AllowFormatResume 段）；同一份 40/50/20/D0 所有者、同一份 d0_resume_plan。真机差的是
 *   「开关=1 时驱动去调」那一步（VM 轮）。
 *
 * 不带 main：由 test/test_assembly.c 的 main 调用（框架硬约定）。
 * ========================================================================== */
#include "stfs_api_assembly.h"
#include "meta.h"
#include "journal.h"
#include "d0_format_marker.h"
#include "stfs_volhead.h"
#include "stfs_fixture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int sh_checks;
static int sh_fails;

#define SH_CHECK(cond, what)                                               \
    do {                                                                   \
        sh_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));        \
            sh_fails++;                                                    \
        }                                                                  \
    } while (0)

#define SH_SECT 512u
#define SH_BYTES ((uint64_t)STFS_FX_VOLUME_SECTORS * (uint64_t)SH_SECT)

static void sh_zero_blocks(uint8_t *img, uint64_t lba, uint64_t n)
{
    (void)memset(img + (size_t)(lba * SH_SECT), 0, (size_t)(n * SH_SECT));
}

static void sh_copy_blocks(uint8_t *dst, const uint8_t *src, uint64_t lba, uint64_t n)
{
    (void)memcpy(dst + (size_t)(lba * SH_SECT), src + (size_t)(lba * SH_SECT),
                 (size_t)(n * SH_SECT));
}

/* 把完整镜像的 marker 取出来、改状态/origin/total_sectors，写到 LBA 3/7。 */
static int sh_marker_set(uint8_t *img, const uint8_t *ref, uint32_t state, uint32_t origin,
                         uint64_t total_sectors)
{
    d0_marker_t m;
    uint8_t sec[SH_SECT];

    (void)memset(&m, 0, sizeof(m));
    if (d0_marker_parse(ref + (size_t)((uint64_t)D0_MARKER_LBA_PRIMARY * SH_SECT), &m) != STFS_OK) {
        return 0;
    }
    m.state = state;
    if (origin != 0u) { m.origin = origin; }
    if (total_sectors != 0u) { m.total_sectors = total_sectors; }
    if (d0_marker_build(sec, &m) != STFS_OK) {
        return 0;
    }
    (void)memcpy(img + (size_t)((uint64_t)D0_MARKER_LBA_PRIMARY * SH_SECT), sec, SH_SECT);
    (void)memcpy(img + (size_t)((uint64_t)D0_MARKER_LBA_BACKUP * SH_SECT), sec, SH_SECT);
    return 1;
}

/* 按 1a 的 k 模型从完整镜像剪出状态 k（掉电前缀）——★task-212：步序 = 真实落盘顺序：
 *   k=1 卷头主(LBA0) / 2 +卷头副(LBA2) / 3 +引导表主 / 4 +引导表副 / 5 +总账主 / 6 +总账副。
 *   k=8 = 完整卷（marker CLEAR）。0 = 只留 marker（其余全空）。 */
static void sh_make_state(uint8_t *img, const uint8_t *ref, uint32_t k, uint32_t origin,
                          uint64_t secondary_lba, uint64_t boot_backup_lba)
{
    if (k >= 8u) {
        (void)memcpy(img, ref, (size_t)SH_BYTES);
        return;
    }
    (void)memcpy(img, ref, (size_t)SH_BYTES);
    sh_zero_blocks(img, 0u, 3u);
    sh_zero_blocks(img, (uint64_t)D0_MARKER_LBA_PRIMARY, 1u);
    sh_zero_blocks(img, (uint64_t)D0_MARKER_LBA_BACKUP, 1u);
    sh_zero_blocks(img, (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA, 1u);
    sh_zero_blocks(img, boot_backup_lba, 1u);
    sh_zero_blocks(img, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, 512u);
    sh_zero_blocks(img, secondary_lba, 512u);
    if (k >= 1u) { sh_copy_blocks(img, ref, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, 1u); }
    if (k >= 2u) { sh_copy_blocks(img, ref, (uint64_t)STFS_VOLHEAD_COPY_LBA, 1u); }
    if (k >= 3u) { sh_copy_blocks(img, ref, (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA, 1u); }
    if (k >= 4u) { sh_copy_blocks(img, ref, boot_backup_lba, 1u); }
    if (k >= 5u) { sh_copy_blocks(img, ref, (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA, 512u); }
    if (k >= 6u) { sh_copy_blocks(img, ref, secondary_lba, 512u); }
    (void)sh_marker_set(img, ref, D0_MARKER_STATE_BEGIN, origin, 0u);
}

/* 与驱动挂载漏斗同样的**两段调用**：先不带工作内存；BUFFER_TOO_SMALL 时按 need_bytes 再调一次。 */
static stfs_status_t sh_resume(stfs_kernel_v1_t *kt, stfs_fx_volume_t *fx,
                               stfs_kernel_format_resume_out_t *out, uint32_t *out_need)
{
    stfs_volume_format_options_t ro;
    stfs_status_t rc;
    uint8_t *blk = NULL;

    (void)memset(&ro, 0, sizeof(ro));
    ro.struct_size = (uint32_t)sizeof(ro);
    ro.device_desc = (void *)(&fx->dev);
    ro.device_desc_size = (uint32_t)sizeof(fx->dev);
    ro.volume_sectors = fx->sectors;
    (void)memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    rc = kt->format_resume(&ro, out);
    if (out_need != NULL) { *out_need = 0u; }
    if (rc == STFS_ERR_BUFFER_TOO_SMALL && out->need_bytes != 0u) {
        if (out_need != NULL) { *out_need = out->need_bytes; }
        blk = (uint8_t *)calloc(1u, (size_t)out->need_bytes);
        if (blk == NULL) {
            return STFS_ERR_NO_SPACE;
        }
        ro.ctx_storage = (void *)blk;
        ro.ctx_size = out->need_bytes;
        (void)memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        rc = kt->format_resume(&ro, out);
        free(blk);
    }
    return rc;
}

static uint32_t sh_volhead_ok(const uint8_t *img, uint64_t lba, uint32_t self_lba)
{
    stfs_volhead_t vh;

    (void)memset(&vh, 0, sizeof(vh));
    vh.struct_size = (uint32_t)sizeof(vh);
    return (stfs_volhead_verify(img + (size_t)(lba * SH_SECT), SH_SECT, self_lba, &vh) == STFS_OK)
               ? 1u : 0u;
}

static int sh_marker_state(const uint8_t *img, uint64_t lba, uint32_t *out_state)
{
    d0_marker_t m;

    (void)memset(&m, 0, sizeof(m));
    if (d0_marker_parse(img + (size_t)(lba * SH_SECT), &m) != STFS_OK) {
        return 0;
    }
    if (out_state != NULL) { *out_state = m.state; }
    return 1;
}

/* 根日志区头在位？（走 30 的簇→LBA 唯一实现点；只读） */
static uint32_t sh_journal_head_present(uint8_t *img, uint64_t sectors, uint32_t cs,
                                        stfs_cluster_t root_cluster)
{
    stfs_fx_volume_t fx;
    stfs_st_context_t sctx;
    stfs_handle_t h = STFS_HANDLE_INVALID;
    uint8_t *scratch = NULL;
    uint8_t *cache = NULL;
    uint64_t lba = 0ull;
    uint32_t ok = 0u;
    uint32_t magic = 0u;

    if (stfs_fx_init(&fx, img, sectors * (uint64_t)SH_SECT, cs) != STFS_OK) {
        return 0u;
    }
    scratch = (uint8_t *)calloc(1u, (size_t)cs);
    cache = (uint8_t *)calloc(1u, (size_t)((uint64_t)8u *
              (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES));
    if (scratch == NULL || cache == NULL) {
        free(scratch); free(cache);
        return 0u;
    }
    (void)memset(&sctx, 0, sizeof(sctx));
    sctx.struct_size = (uint32_t)sizeof(sctx);
    stfs_fx_mk_safe_ctx(&fx, &sctx.safe);
    sctx.safe.cluster_size = cs;
    sctx.flags = STFS_ST_OPEN_READ_ONLY;
    sctx.cluster_scratch = scratch;
    sctx.cluster_scratch_bytes = cs;
    sctx.cache_memory = cache;
    sctx.cache_slots = 8u;
    sctx.cache_bytes = (uint32_t)((uint64_t)8u *
                                  (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    sctx.partition_sectors = sectors;
    sctx.geometry.struct_size = (uint32_t)sizeof(sctx.geometry);
    sctx.geometry.cluster_size = cs;
    sctx.geometry.partition_sectors = sectors;
    if (stfs_st_open(&sctx, &h) == STFS_OK &&
        stfs_st_cluster_lba(&sctx, root_cluster, &lba) == STFS_OK) {
        (void)memcpy(&magic, img + (size_t)(lba * SH_SECT) + STFS_STORAGE_CLUSTER_HEAD_BYTES,
                     sizeof(magic));
        ok = (magic == (uint32_t)STFS_JOURNAL_HEAD_MAGIC) ? 1u : 0u;
    }
    if (h != STFS_HANDLE_INVALID) { (void)stfs_st_close(h); }
    free(scratch);
    free(cache);
    return ok;
}

static void test_selfheal_1b(void)
{
    const stfs_api_v1_t *api = stfs_ea_table();
    stfs_kernel_v1_t kt;
    uint8_t *ref = NULL;
    uint8_t *img = NULL;
    stfs_fx_volume_t fx;
    stfs_volume_format_options_t fo;
    stfs_volume_format_result_t fres;
    stfs_kernel_format_resume_out_t out;
    void *fctx = NULL;
    uint64_t sec_lba = 0ull;
    uint64_t bootbk_lba = 0ull;
    stfs_status_t rc;
    uint32_t k;

    printf("-- SELFHEAL 1b：内核子表 ⑳ format_resume（半格式化补全）--\n");
    SH_CHECK(sizeof(stfs_kernel_format_resume_out_t) == 48u,
             "出参镜像尺寸为 48 B（与契约一致）");
    (void)memset(&kt, 0, sizeof(kt));
    kt.struct_size = (uint32_t)sizeof(kt);
    SH_CHECK(api != NULL && api->kernel != NULL && api->kernel(&kt) == STFS_OK,
             "取内核子表成功");
    SH_CHECK(kt.format_resume != NULL, "内核子表 ⑳ format_resume 非 NULL（05 已填）");
    if (kt.format_resume == NULL) {
        return;
    }

    ref = (uint8_t *)calloc(1u, (size_t)SH_BYTES);
    img = (uint8_t *)calloc(1u, (size_t)SH_BYTES);
    fctx = calloc(1u, (size_t)(sizeof(stfs_meta_context_t) + 4096u + 4096u +
                            8u * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES));
    if (ref == NULL || img == NULL || fctx == NULL) {
        SH_CHECK(0, "测试内存分配");
        free(ref); free(img); free(fctx);
        return;
    }
    SH_CHECK(stfs_fx_init(&fx, ref, SH_BYTES, 4096u) == STFS_OK, "夹具初始化");

    /* 先做一次**完整格式化**（API 路径：写 marker S0/S8 + 卷头 + 引导表 + 总账），作为参考镜像。 */
    (void)memset(&fo, 0, sizeof(fo));
    fo.struct_size = (uint32_t)sizeof(fo);
    fo.device = "stfs-selftest-1b";
    fo.volume_sectors = fx.sectors;
    fo.cluster_size = 4096u;
    fo.flags = STFS_FORMAT_ZERO_METADATA;
    fo.device_desc = (void *)(&fx.dev);
    fo.device_desc_size = (uint32_t)sizeof(fx.dev);
    fo.ctx_storage = fctx;
    fo.ctx_size = (uint32_t)(sizeof(stfs_meta_context_t) + 4096u + 4096u +
                             8u * (uint64_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    (void)memset(&fres, 0, sizeof(fres));
    fres.struct_size = (uint32_t)sizeof(fres);
    rc = api->volume_format(&fo, &fres);
    SH_CHECK(rc == STFS_OK, "参考镜像：完整格式化成功（volume_format）");
    if (rc != STFS_OK) {
        free(ref); free(img); free(fctx);
        return;
    }
    sec_lba = fres.secondary_lba;
    bootbk_lba = stfs_layout_boot_table_backup_lba(sec_lba);
    SH_CHECK(sh_volhead_ok(ref, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, 0u) != 0u &&
             sh_volhead_ok(ref, (uint64_t)STFS_VOLHEAD_COPY_LBA, (uint32_t)STFS_VOLHEAD_COPY_LBA) != 0u,
             "参考镜像：卷头两份校验通过");

    /* ② 半格式化状态 k=1..6（API 参考镜像：没有根日志区头）⇒ 补全成完整卷 + 幂等。 */
    for (k = 1u; k <= 6u; k++) {
        uint32_t st = 0u;
        uint32_t need0 = 0u;
        uint32_t wr0;

        sh_make_state(img, ref, k, 0u, sec_lba, bootbk_lba);
        SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（工作镜像）");
        /* 修前读数：k<2 时卷头不完整（卷认不出 / 不可用）；k>=2 卷头两份已在（真实顺序） */
        if (k < 2u) {
            SH_CHECK(!(sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, 0u) != 0u &&
                         sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_COPY_LBA,
                                       (uint32_t)STFS_VOLHEAD_COPY_LBA) != 0u),
                     "修前：k<2 卷头不完整（此刻卷不可用）");
        }
        rc = sh_resume(&kt, &fx, &out, &need0);
        printf("   k=%u rc=%d action=%u why=%u k_obs=%u wrote=%u need=%u\n",
               (unsigned)k, (int)rc, (unsigned)out.action, (unsigned)out.why,
               (unsigned)out.observed_k, (unsigned)out.wrote, (unsigned)need0);
        SH_CHECK(rc == STFS_OK, "补全调用返回 STFS_OK");
        /* API 产出者的目标态不含 S5 ⇒ 观测步数是 5（卷头 + 引导表主/副 + 总账主/副）；
         * k=6 在 1a 的编号里是「除清 marker 外全齐」⇒ 计划结论是 DONE 且 why=CLEAR_ONLY。 */
        SH_CHECK(out.action == (uint32_t)D0_ACT_DONE, "计划结论 DONE");
        if (k == 6u) {
            SH_CHECK(out.why == (uint32_t)D0_ACT_WHY_CLEAR_ONLY && out.observed_k == 5u,
                     "k=6：仅清 marker（why=CLEAR_ONLY，observed_k=5）");
        }
        SH_CHECK(out.wrote == 1u, "确实写了（wrote=1）");
        SH_CHECK(sh_marker_state(img, (uint64_t)D0_MARKER_LBA_PRIMARY, &st) != 0 &&
                 st == (uint32_t)D0_MARKER_STATE_CLEAR, "marker 已置 CLEAR（主份）");
        SH_CHECK(sh_marker_state(img, (uint64_t)D0_MARKER_LBA_BACKUP, &st) != 0 &&
                 st == (uint32_t)D0_MARKER_STATE_CLEAR, "marker 已置 CLEAR（备份）");
        SH_CHECK(sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, 0u) != 0u &&
                 sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_COPY_LBA,
                               (uint32_t)STFS_VOLHEAD_COPY_LBA) != 0u,
                 "修后：卷头两份校验通过");
        /* 幂等：再调一次是 NOOP、零写 */
        stfs_fx_reset_counters(&fx);
        wr0 = fx.write_calls;
        rc = sh_resume(&kt, &fx, &out, &need0);
        SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_NOOP && out.wrote == 0u,
                 "再调一次：NOOP + wrote=0");
        SH_CHECK(fx.write_calls == wr0, "再调一次：零写（write_calls 不变）");
    }

    /* ③ 负对照：全零镜像（无意图记录）⇒ CANNOT/NO_MARKER、零写 */
    (void)memset(img, 0, (size_t)SH_BYTES);
    SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（零镜像）");
    stfs_fx_reset_counters(&fx);
    rc = sh_resume(&kt, &fx, &out, NULL);
    printf("   零镜像     rc=%d action=%u why=%u wrote=%u\n", (int)rc,
           (unsigned)out.action, (unsigned)out.why, (unsigned)out.wrote);
    SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_CANNOT &&
             out.why == (uint32_t)D0_ACT_WHY_NO_MARKER && out.wrote == 0u,
             "零镜像：CANNOT / why=NO_MARKER / wrote=0");
    SH_CHECK(fx.write_calls == 0u, "零镜像：零写（write_calls=0）");

    /* ③ 几何不符：marker 记的容量与介质容量不一致 ⇒ CANNOT/GEOMETRY、零写 */
    sh_make_state(img, ref, 1u, 0u, sec_lba, bootbk_lba);
    (void)sh_marker_set(img, ref, D0_MARKER_STATE_BEGIN, 0u, fx.sectors + 8u);
    SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（几何不符）");
    stfs_fx_reset_counters(&fx);
    rc = sh_resume(&kt, &fx, &out, NULL);
    printf("   几何不符   rc=%d action=%u why=%u wrote=%u\n", (int)rc,
           (unsigned)out.action, (unsigned)out.why, (unsigned)out.wrote);
    SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_CANNOT &&
             out.why == (uint32_t)D0_ACT_WHY_GEOMETRY && out.wrote == 0u,
             "几何不符：CANNOT / why=GEOMETRY / wrote=0");
    SH_CHECK(fx.write_calls == 0u, "几何不符：零写");

    /* ③ marker 残骸（主份魔数在、CRC 不过；备份全 0）⇒ CANNOT/MARKER_RESIDUE、零写 */
    sh_make_state(img, ref, 1u, 0u, sec_lba, bootbk_lba);
    img[(size_t)((uint64_t)D0_MARKER_LBA_PRIMARY * SH_SECT) + 20u] ^= 0x02u;
    sh_zero_blocks(img, (uint64_t)D0_MARKER_LBA_BACKUP, 1u);
    SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（残骸）");
    stfs_fx_reset_counters(&fx);
    rc = sh_resume(&kt, &fx, &out, NULL);
    printf("   marker残骸 rc=%d action=%u why=%u wrote=%u\n", (int)rc,
           (unsigned)out.action, (unsigned)out.why, (unsigned)out.wrote);
    SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_CANNOT &&
             out.why == (uint32_t)D0_ACT_WHY_MARKER_RESIDUE && out.wrote == 0u,
             "marker 残骸：CANNOT / why=MARKER_RESIDUE / wrote=0");
    SH_CHECK(fx.write_calls == 0u, "marker 残骸：零写（残骸一字节不动）");

    /* ③ 完整卷（marker CLEAR + 卷头在）⇒ NOOP、零写（调 resumes 不会碰正常卷） */
    (void)memcpy(img, ref, (size_t)SH_BYTES);
    SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（完整卷）");
    stfs_fx_reset_counters(&fx);
    rc = sh_resume(&kt, &fx, &out, NULL);
    printf("   完整卷     rc=%d action=%u why=%u wrote=%u\n", (int)rc,
           (unsigned)out.action, (unsigned)out.why, (unsigned)out.wrote);
    SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_NOOP && out.wrote == 0u,
             "完整卷：NOOP / wrote=0（零工作内存也能判，不分配）");
    SH_CHECK(fx.write_calls == 0u, "完整卷：零写");

    /* ④ TOOL 产出者（origin=TOOL，目标态含 S5 根日志区头）
     *    k=0（只有 marker）⇒ 补 S1..S8 全部：总账+卷头+引导表+根日志区头+清 marker。 */
    sh_make_state(img, ref, 0u, (uint32_t)D0_MARKER_ORIGIN_TOOL, sec_lba, bootbk_lba);
    SH_CHECK(stfs_fx_init(&fx, img, SH_BYTES, 4096u) == STFS_OK, "夹具重绑（TOOL）");
    rc = sh_resume(&kt, &fx, &out, NULL);
    printf("   TOOL k=0   rc=%d action=%u why=%u k_obs=%u wrote=%u\n", (int)rc,
           (unsigned)out.action, (unsigned)out.why, (unsigned)out.observed_k,
           (unsigned)out.wrote);
    SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_DONE && out.wrote == 1u,
             "TOOL origin：补全成功（wrote=1）");
    SH_CHECK(sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_PRIMARY_LBA, 0u) != 0u &&
             sh_volhead_ok(img, (uint64_t)STFS_VOLHEAD_COPY_LBA,
                           (uint32_t)STFS_VOLHEAD_COPY_LBA) != 0u,
             "TOOL origin：卷头两份校验通过");
    SH_CHECK(sh_journal_head_present(img, fx.sectors, 4096u, (stfs_cluster_t)32u) != 0u,
             "TOOL origin：根日志区头在位（S5 写到了根日志区，走 30 的簇→LBA）");
    {
        uint32_t st = 0u;
        stfs_fx_reset_counters(&fx);
        rc = sh_resume(&kt, &fx, &out, NULL);
        SH_CHECK(rc == STFS_OK && out.action == (uint32_t)D0_ACT_NOOP,
                 "TOOL origin：再调一次 NOOP（幂等）");
        SH_CHECK(fx.write_calls == 0u, "TOOL origin：再调一次零写");
        SH_CHECK(sh_marker_state(img, (uint64_t)D0_MARKER_LBA_PRIMARY, &st) != 0 &&
                 st == (uint32_t)D0_MARKER_STATE_CLEAR, "TOOL origin：marker CLEAR");
    }

    /* 入参门槛（有牙）：out->struct_size 不符 ⇒ STRUCT_SIZE_INVALID；缺设备描述符 ⇒ NOT_SUPPORTED */
    {
        stfs_volume_format_options_t ro;
        stfs_kernel_format_resume_out_t o2;

        (void)memset(&ro, 0, sizeof(ro));
        ro.struct_size = (uint32_t)sizeof(ro);
        ro.volume_sectors = fx.sectors;
        (void)memset(&o2, 0, sizeof(o2));
        o2.struct_size = (uint32_t)sizeof(o2) - 4u;
        SH_CHECK(kt.format_resume(&ro, &o2) == STFS_ERR_STRUCT_SIZE_INVALID,
                 "入参：out->struct_size 不符 ⇒ STRUCT_SIZE_INVALID");
        o2.struct_size = (uint32_t)sizeof(o2);
        SH_CHECK(kt.format_resume(&ro, &o2) == STFS_ERR_NOT_SUPPORTED,
                 "入参：缺设备描述符 ⇒ NOT_SUPPORTED（不猜）");
        SH_CHECK(kt.format_resume(NULL, &o2) == STFS_ERR_INVALID_ARG,
                 "入参：opts=NULL ⇒ INVALID_ARG");
    }

    free(ref);
    free(img);
    free(fctx);
}

int stfs_run_selfheal_1b_tests(int *out_checks, int *out_fails)
{
    sh_checks = 0;
    sh_fails = 0;
    test_selfheal_1b();
    printf("[05-SELFHEAL1B] %s 半格式化补全 format_resume（清理），检查 %d 项，失败 %d 项\n",
           (sh_fails == 0) ? "PASS" : "FAIL", sh_checks, sh_fails);
    if (out_checks != NULL) { *out_checks = sh_checks; }
    if (out_fails != NULL) { *out_fails = sh_fails; }
    return (sh_fails == 0) ? 0 : 1;
}
