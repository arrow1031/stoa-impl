/*
 * test_footprint.c — 包 05 · B10 脚印落地面桥（70 脚印契约 → 50 载荷链接）
 * ============================================================================
 * 这一份用例要证明的是「桥真的存在」，不是「桥被写出来了」：
 *   ① **编码无损**：搬动 / 归还 / 抢占三种脚印编码后解码，逐字段回得来；
 *   ② **零槽不落**：50 的两个槽都不得为 0，所以 0 字段**不落**而不是落成 0；
 *   ③ **非法记录不落半条链**：搬动却没有新块 / 归还却给新块 / kind 越界 ⇒ 拒绝；
 *   ④ **调用真的穿到 50**：拿一个未打开的日志上下文去 append，50 会拒绝；桥必须把
 *      它如实报成 SINK（原始码留档），而不是当成功 —— 这就是“接线”与“假接线”的分界；
 *   ⑤ **未接线就是红**：journal == NULL ⇒ NOT_WIRED（70 据此一个簇都不放）；
 *   ⑥ **填错 ≠ 没接线**：桥状态尺寸不符 ⇒ BADARG，两个事实分开报。
 * 不带 main：由 test_assembly.c 调用（框架硬约定，见 test_host.c 同款）。
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "journal.h"
#include "stfs_block_alloc.h"
#include "stfs_fixture.h"   /* 共用夹具：恢复侧回读必须跑在**真卷镜像**上 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks;
static int g_fails;

#define FCHK(cond) do { \
    g_checks++; \
    if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); g_fails++; } \
} while (0)

static void mk_fp(stfs_defrag_footprint_t *fp, uint64_t seq, uint64_t old_lba, uint64_t new_lba,
                  uint64_t file_id, uint32_t kind, uint32_t clusters) {
    fp->seq = seq;
    fp->old_lba = old_lba;
    fp->new_lba = new_lba;
    fp->file_id = file_id;
    fp->kind = kind;
    fp->clusters = clusters;
}

static void fill_links(stfs_journal_payload_link_t *lk, uint32_t n, uint64_t v, uint32_t t) {
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        lk[i].value = v;
        lk[i].tag = t;
    }
}

int stfs_run_footprint_sink_tests(int *out_checks, int *out_fails) {
    stfs_defrag_footprint_t fp;
    stfs_defrag_footprint_t back;
    stfs_journal_payload_link_t links[STFS_EA_FOOTPRINT_LINK_MAX];
    stfs_ea_footprint_ctx_t ctx;
    stfs_defrag_footprint_wiring_t fw;
    stfs_journal_context_t dead;   /* 未打开的日志上下文：50 必须拒，桥必须如实报 */
    uint32_t n = 0u;
    uint8_t ok = 0u;

    g_checks = 0;
    g_fails = 0;

    /* ── 结构对拍：头里的宏必须真的是两侧的宽度（宏只是给人看的，判据用 sizeof） ── */
    FCHK((uint32_t)sizeof(stfs_defrag_footprint_t) == STFS_EA_FOOTPRINT_BYTES);
    FCHK((uint32_t)sizeof(stfs_journal_payload_link_t) == STFS_EA_FOOTPRINT_LINK_BYTES);
    FCHK((uint32_t)STFS_EA_FOOTPRINT_LINK_MAX <= (uint32_t)STFS_JOURNAL_PAYLOAD_LINK_MAX_ENTRIES);

    /* ── ① 搬动（DATA）：old/new/seq/file/clusters 全回来 ─────────────── */
    mk_fp(&fp, 11u, 100u, 200u, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK && n == 5u);
    FCHK(links[0].tag == 1u && links[0].value == 100u);   /* OLD_LBA */
    FCHK(links[1].tag == 2u && links[1].value == 200u);   /* NEW_LBA */
    FCHK(links[2].tag == 3u && links[2].value == 11u);    /* SEQ */
    FCHK(links[3].tag == 5u && links[3].value == 7u);     /* FILE_ID（kind==0 不落） */
    FCHK(links[4].tag == 6u && links[4].value == 3u);     /* CLUSTERS */
    FCHK(stfs_ea_footprint_decode(links, n, &back, &ok) == STFS_OK && ok == 1u);
    FCHK(back.seq == 11u && back.old_lba == 100u && back.new_lba == 200u &&
         back.file_id == 7u && back.kind == 0u && back.clusters == 3u);

    /* ── ①b 搬动（BOOTABLE）：kind 非 0 ⇒ 多一条 KIND 槽 ──────────────── */
    mk_fp(&fp, 12u, 300u, 400u, 0u, (uint32_t)STFS_FP_KIND_MOVE_BOOTABLE, 2u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK && n == 5u);
    FCHK(links[2].tag == 3u && links[2].value == 12u);     /* SEQ */
    FCHK(links[3].tag == 4u && links[3].value == 1u);      /* KIND（非 0 才落） */
    FCHK(links[4].tag == 6u && links[4].value == 2u);      /* CLUSTERS（file_id==0 不落） */
    FCHK(stfs_ea_footprint_decode(links, n, &back, &ok) == STFS_OK && ok == 1u &&
         back.kind == 1u && back.file_id == 0u && back.new_lba == 400u);

    /* ── ①c 归还（RELEASE）：没有新块，链里就**没有** NEW 槽 ──────────── */
    mk_fp(&fp, 13u, 500u, STFS_CLUSTER_NONE, 42u, (uint32_t)STFS_FP_KIND_RELEASE, 4u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK && n == 5u);
    FCHK(links[0].tag == 1u && links[1].tag == 3u && links[2].tag == 4u &&
         links[3].tag == 5u && links[4].tag == 6u);
    FCHK(stfs_ea_footprint_decode(links, n, &back, &ok) == STFS_OK && ok == 1u &&
         back.new_lba == STFS_CLUSTER_NONE && back.kind == 4u && back.old_lba == 500u && back.file_id == 42u);

    /* ── ①d 抢占（PREEMPT）：身份未知也照落（kind 必须落） ─────────────── */
    mk_fp(&fp, 14u, 600u, STFS_CLUSTER_NONE, 0u, (uint32_t)STFS_FP_KIND_PREEMPT, 1u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK && n == 4u);
    FCHK(stfs_ea_footprint_decode(links, n, &back, &ok) == STFS_OK && ok == 1u &&
         back.kind == 5u && back.file_id == 0u && back.clusters == 1u);

    /* ── ③ 非法记录：一条都不许落（也不许落半条） ────────────────────── */
    /* v1.9.x 裁定后：簇 0 是**合法**簇号 ⇒ 旧的「old_lba==0 即非法」断言作废，
     * 改为正向断言：卷首簇的搬动必须被接受（哨兵已改 STFS_CLUSTER_NONE）。 */
    mk_fp(&fp, 15u, 0u, 200u, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK);
    mk_fp(&fp, 0u, 100u, 200u, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_ERR_INVALID_ARG);
    mk_fp(&fp, 15u, 100u, 200u, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 0u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_ERR_INVALID_ARG);
    mk_fp(&fp, 15u, 100u, 200u, 7u, 7u, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_ERR_INVALID_ARG);
    mk_fp(&fp, 15u, 100u, STFS_CLUSTER_NONE, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_ERR_INVALID_ARG);
    mk_fp(&fp, 15u, 100u, 200u, 7u, (uint32_t)STFS_FP_KIND_RELEASE, 3u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_ERR_INVALID_ARG);
    FCHK(stfs_ea_footprint_encode(0, links, &n) == STFS_ERR_INVALID_ARG);
    FCHK(stfs_ea_footprint_encode(&fp, 0, &n) == STFS_ERR_INVALID_ARG);

    /* ── ② 解码侧的护栏：零槽 / 未知标签 / 重复 / 逆序 / 缺必有槽 ─────── */
    mk_fp(&fp, 16u, 100u, STFS_CLUSTER_NONE, 9u, (uint32_t)STFS_FP_KIND_RELEASE, 2u);
    FCHK(stfs_ea_footprint_encode(&fp, links, &n) == STFS_OK);
    {
        stfs_journal_payload_link_t bad[STFS_EA_FOOTPRINT_LINK_MAX];
        uint32_t i;

        for (i = 0u; i < n; ++i) { bad[i] = links[i]; }
        bad[1].value = 0u;                       /* 零槽 */
        FCHK(stfs_ea_footprint_decode(bad, n, &back, &ok) == STFS_ERR_INVALID_ARG && ok == 0u);
        for (i = 0u; i < n; ++i) { bad[i] = links[i]; }
        bad[0].tag = 7u;                         /* 未知标签 */
        FCHK(stfs_ea_footprint_decode(bad, n, &back, &ok) == STFS_ERR_INVALID_ARG && ok == 0u);
        for (i = 0u; i < n; ++i) { bad[i] = links[i]; }
        bad[2].tag = bad[1].tag;                 /* 重复标签 */
        FCHK(stfs_ea_footprint_decode(bad, n, &back, &ok) == STFS_ERR_INVALID_ARG && ok == 0u);
        for (i = 0u; i < n; ++i) { bad[i] = links[i]; }
        bad[0].tag = 3u;                         /* 链序必须递增 */
        FCHK(stfs_ea_footprint_decode(bad, n, &back, &ok) == STFS_ERR_INVALID_ARG && ok == 0u);
        FCHK(stfs_ea_footprint_decode(links, 0u, &back, &ok) == STFS_ERR_INVALID_ARG);
        FCHK(stfs_ea_footprint_decode(links, (uint32_t)STFS_EA_FOOTPRINT_LINK_MAX + 1u,
                                      &back, &ok) == STFS_ERR_INVALID_ARG);
        /* 少一个 CLUSTERS：不是错误码，而是 ok == 0（“这条链不是一条完整脚印”） */
        FCHK(stfs_ea_footprint_decode(links, n - 1u, &back, &ok) == STFS_OK && ok == 0u);
        for (i = 0u; i < n; ++i) { bad[i] = links[i]; }
        fill_links(bad, n, 1u, 1u);              /* 全 OLD：重复标签 */
        FCHK(stfs_ea_footprint_decode(bad, n, &back, &ok) == STFS_ERR_INVALID_ARG && ok == 0u);
    }

    /* ── ④/⑤/⑥ 接线面：桥把 70 的 sink 接到 50 上 ────────────────────── */
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.reserved0 = 0u;
    ctx.journal = 0;
    ctx.log_cluster = 0u;
    ctx.last_journal_status = STFS_OK;
    ctx.append_calls = 0u;
    ctx.reserved1 = 0u;
    fw.struct_size = 0u;
    fw.reserved0 = 0u;
    fw.sink = 0;
    fw.sink_cookie = 0;
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &ctx) == STFS_OK &&
         fw.struct_size == (uint32_t)sizeof(fw) && fw.sink != 0 && fw.sink_cookie == &ctx);
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw) - 1u, &ctx) == STFS_ERR_INVALID_ARG);
    ctx.reserved0 = 1u;
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &ctx) == STFS_ERR_INVALID_ARG);
    ctx.reserved0 = 0u;
    FCHK(stfs_ea_footprint_wiring_init(0, (uint32_t)sizeof(fw), &ctx) == STFS_ERR_INVALID_ARG);
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), 0) == STFS_ERR_INVALID_ARG);

    /* 未接线（journal == NULL）⇒ NOT_WIRED：这是 70 的 fail-closed 的输入端 */
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &ctx) == STFS_OK);
    mk_fp(&fp, 20u, 700u, 0u, 3u, (uint32_t)STFS_FP_KIND_RELEASE, 1u);
    FCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_ERR_NOT_WIRED && ctx.append_calls == 0u);

    /* 填错 ≠ 没接线：桥状态尺寸不符 ⇒ BADARG（且一次都没到 50） */
    ctx.struct_size = (uint32_t)sizeof(ctx) - 1u;
    FCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_ERR_BADARG && ctx.append_calls == 0u);
    ctx.struct_size = (uint32_t)sizeof(ctx);

    /* 记录本身非法（old_lba == 0）⇒ BADARG，同样一次都没到 50 */
    mk_fp(&fp, 21u, 0u, 0u, 3u, (uint32_t)STFS_FP_KIND_RELEASE, 1u);
    ctx.journal = (void *)&dead;   /* 先接线，确保这次拒绝来自编码而不是接线 */
    FCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_ERR_BADARG && ctx.append_calls == 0u);

    /* **调用真的穿到 50**：未打开的日志上下文 ⇒ 50 拒 ⇒ 桥如实报 SINK + 原始码留档。
     * 这条是“接线”与“假接线”的分界：谁把桥写成直接 return OK，这条立刻红。 */
    mk_fp(&fp, 22u, 800u, 900u, 5u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 2u);
    {
        stfs_journal_context_t zero;
        uint32_t i;

        for (i = 0u; i < (uint32_t)sizeof(zero); ++i) {
            ((uint8_t *)&zero)[i] = 0u;
        }
        ctx.journal = (void *)&zero;
        ctx.last_journal_status = STFS_OK;
        ctx.append_calls = 0u;
        FCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_ERR_SINK);
        FCHK(ctx.append_calls == 1u);
        FCHK(ctx.last_journal_status != STFS_OK);   /* 50 的原始码必须留下 */
    }

    /* ── 50 侧对“零槽”的拒绝是桥的编码前提（同一份规则只写一次） ──────── */
    {
        stfs_journal_payload_link_t zero_slot[2];
        uint32_t slot = 0u;

        zero_slot[0].value = 100u; zero_slot[0].tag = 1u;
        zero_slot[1].value = 0u;   zero_slot[1].tag = 3u;
        FCHK(stfs_journal_payload_link_append_chain(&dead, 100u, zero_slot, 2u, &slot) ==
             STFS_ERR_INVALID_ARG);
    }

    *out_checks = g_checks;
    *out_fails = g_fails;
    return (g_fails == 0) ? 0 : 1;
}

/* ==========================================================================
 * B10 回读端（2026-11-13 设计裁定「消费者未建？不等，该做就做」）
 * ==========================================================================
 * 判据形态照抄 50 的 test_checkpoint.c §3c：**写一条链 → 断开重开 → 按槽回读逐字段相同**。
 * 为什么必须"重开"：只读内存里的链，等于连"50 真的落了盘"都没验；重开之后读到的
 * 每一个字节都只能来自镜像 ⇒ 回读端不是"把刚写的东西还给我"。
 *
 * 逐条钉住：
 *   ① 回读入口**只经 50 的公开面**：一次 head_read + 逐槽 payload_link_read
 *      （谁把它实现成"自己解析条目字节"或"直接返回刚写的值"，重开后必红）；
 *   ② 树边槽位不是链首 ⇒ NOT_FOUND（不把树边当脚印）；
 *   ③ 逐字段相同（seq/old/new/file_id/kind/clusters/links/slot）；
 *   ④ 「落地了吗」有**两个方向**的结论：old 段仍 USED ⇒ pending>0 且 landed=0；
 *      全 FREE ⇒ landed=1；**DELAYED 也算落地**（它已离开"占用"）；
 *   ⑤ 状态表覆盖不到 ⇒ judged=0（不猜）；不给状态表 ⇒ 同样 judged=0；
 *   ⑥ 扫面把**两条链**都摆出来（含解不成的由 complete 区分）；
 *      容量不够 ⇒ BUFFER_TOO_SMALL，不静默截断。
 */

#define FR_CLUSTER 4096u
#define FR_PAYLOAD (FR_CLUSTER - 8u)
#define FR_SCRATCH STFS_JOURNAL_SCRATCH_BYTES(FR_PAYLOAD)
#define FR_BMP_SLOTS 8u
#define FR_ROOT 16u
#define FR_CLUSTERS_PER_IMAGE_SECTORS 512u

typedef struct fr_vol {
    stfs_fx_volume_t fx;
    uint8_t *image;
    uint64_t bmp_words[FR_BMP_SLOTS * 1024u / 8u];
    uint8_t st_scratch[FR_CLUSTER];
    uint8_t jscratch[FR_SCRATCH];
    uint8_t headbuf[FR_PAYLOAD];
    stfs_journal_context_t jctx;
    int opened;
} fr_vol_t;

static int fr_vol_init(fr_vol_t *v) {
    memset(v, 0, sizeof(*v));
    v->image = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * FR_CLUSTERS_PER_IMAGE_SECTORS);
    if (v->image == NULL) {
        return 0;
    }
    if (stfs_fx_init(&v->fx, v->image,
                     (uint64_t)STFS_FX_VOLUME_SECTORS * FR_CLUSTERS_PER_IMAGE_SECTORS,
                     FR_CLUSTER) != STFS_OK) {
        return 0;
    }
    return stfs_fx_build_minimal(&v->fx) == STFS_OK;
}

static void fr_vol_release(fr_vol_t *v) {
    if (v->opened != 0) {
        stfs_journal_close(&v->jctx);
        v->opened = 0;
    }
    free(v->image);
    v->image = NULL;
}

static stfs_status_t fr_vol_open(fr_vol_t *v) {
    stfs_journal_open_options_t o;
    stfs_status_t rc;

    memset(&v->jctx, 0, sizeof(v->jctx));
    v->jctx.struct_size = (uint32_t)sizeof(v->jctx);
    v->jctx.meta = NULL;   /* 本用例显式给 root => 不探测总账 */
    stfs_fx_mk_safe_ctx(&v->fx, &v->jctx.storage.safe);
    v->jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
    v->jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
    v->jctx.storage.geometry.cluster_size = FR_CLUSTER;
    v->jctx.storage.geometry.segment_count = 0u;
    v->jctx.storage.cache_memory = (uint8_t *)v->bmp_words;
    v->jctx.storage.cache_slots = FR_BMP_SLOTS;
    /* 2026-11-20：位图缓存的**事实大小**（30 的 open 按格式常量校验）。 */
    v->jctx.storage.cache_bytes =
        (uint32_t)(FR_BMP_SLOTS * (uint32_t)STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES);
    v->jctx.storage.cluster_scratch = v->st_scratch;
    v->jctx.storage.cluster_scratch_bytes = FR_CLUSTER;
    v->jctx.scratch = v->jscratch;
    v->jctx.scratch_bytes = FR_SCRATCH;

    memset(&o, 0, sizeof(o));
    o.struct_size = (uint32_t)sizeof(o);
    o.cluster_size = FR_CLUSTER;
    o.root_cluster = FR_ROOT;
    rc = stfs_journal_open(&v->jctx, &o);
    if (rc == STFS_OK) {
        v->opened = 1;
    }
    return rc;
}

static int fr_make_area(fr_vol_t *v) {
    stfs_journal_head_init_options_t init;

    memset(&init, 0, sizeof(init));
    init.struct_size = (uint32_t)sizeof(init);
    init.layer = STFS_JOURNAL_LAYER_TOP;
    init.folder_id = 100u;
    init.parent_folder_id = 0u;
    init.parent_slot = 0u;
    init.log_clusters = 2u;
    init.entry_area_clusters = 1u;
    init.data_cluster = 1u;
    init.data_clusters = 1u;
    init.generation = 1u;
    if (stfs_journal_head_init(v->headbuf, FR_PAYLOAD, &init) != STFS_OK) {
        return 0;
    }
    return stfs_journal_head_write(&v->jctx, FR_ROOT, v->headbuf, FR_PAYLOAD) == STFS_OK;
}

/* 一条树边（= 日志区的**正常**条目）：回读端必须分得清"这是树边，不是脚印"。 */
static uint32_t fr_add_tree_edge(fr_vol_t *v, stfs_cluster_t child) {
    stfs_journal_parent_entry_t e;
    uint32_t slot = 0xFFFFFFFFu;

    memset(&e, 0, sizeof(e));
    e.child_cluster = child;
    e.length_clusters = 2u;
    e.state = STFS_JOURNAL_ENTRY_STATE_NORMAL;
    e.type = STFS_JOURNAL_ENTRY_TYPE_NORMAL;
    if (stfs_journal_entry_append(&v->jctx, FR_ROOT, &e, &slot) != STFS_OK) {
        return 0xFFFFFFFFu;
    }
    return slot;
}

int stfs_run_footprint_recover_tests(int *out_checks, int *out_fails) {
    fr_vol_t v;
    stfs_ea_footprint_ctx_t fctx;
    stfs_defrag_footprint_wiring_t fw;
    stfs_defrag_footprint_t fp;
    stfs_defrag_footprint_t fp2;
    stfs_ea_footprint_pending_t rec;
    stfs_ea_footprint_pending_t list[4];
    stfs_journal_head_prefix_t head;
    uint8_t states[1024];
    uint32_t cnt = 0u;
    uint32_t slot_edge;
    uint32_t i;

    g_checks = 0;
    g_fails = 0;

    if (!fr_vol_init(&v)) {
        FCHK(0);   /* 夹具建不起来：后面全部无从谈起，且必须红（不许静默跳过） */
        *out_checks = g_checks;
        *out_fails = g_fails;
        return 1;
    }
    FCHK(fr_vol_open(&v) == STFS_OK);
    FCHK(fr_make_area(&v));

    /* 槽 0 放一条**树边**：链从槽 1 开始，回读端要能分开这两件事。 */
    slot_edge = fr_add_tree_edge(&v, 20u);
    FCHK(slot_edge == 0u);

    /* ── 桥状态 + 真的落一条链（走 70 的 sink 契约，不经测试旁路）──────────── */
    memset(&fctx, 0, sizeof(fctx));
    fctx.struct_size = (uint32_t)sizeof(fctx);
    fctx.journal = (void *)&v.jctx;
    fctx.log_cluster = FR_ROOT;
    FCHK(stfs_ea_footprint_wiring_init(&fw, (uint32_t)sizeof(fw), &fctx) == STFS_OK);

    mk_fp(&fp, 101u, 100u, STFS_CLUSTER_NONE, 42u, (uint32_t)STFS_FP_KIND_RELEASE, 3u);
    FCHK(fw.sink(fw.sink_cookie, &fp) == STFS_BLK_OK);
    FCHK(fctx.append_calls == 1u);

    /* 链长 = 5（OLD/SEQ/KIND/FILE_ID/CLUSTERS）：head 的 entry_count 必须对得上。
     * 这是"链真的落了盘"的**非平凡性**前置 —— 少了它，后面"回读到 0 条"也能过。 */
    FCHK(stfs_journal_head_read(&v.jctx, FR_ROOT, v.headbuf, FR_PAYLOAD, &head) == STFS_OK);
    FCHK(head.entry_count == 6u);   /* 1 条树边 + 5 条链接 */
    FCHK(head.entry_stride == (uint32_t)STFS_JOURNAL_PARENT_ENTRY_BYTES);

    /* ── 断开重开：之后的每个字节都只能来自镜像 ──────────────────────────── */
    stfs_journal_close(&v.jctx);
    v.opened = 0;
    for (i = 0u; i < (uint32_t)sizeof(v.headbuf); ++i) {
        v.headbuf[i] = 0xEEu;   /* 打脏：若回读端偷看上次留在缓冲里的东西，这里必红 */
    }
    FCHK(fr_vol_open(&v) == STFS_OK);
    fctx.journal = (void *)&v.jctx;   /* 地址不变，重新绑定（重开后 storage 已重填） */

    /* ── ② 树边槽位不是链首 ────────────────────────────────────────────── */
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 0u, NULL, 0u, &rec) ==
         STFS_ERR_NOT_FOUND);

    /* ── ④ 方向一：old 段仍 USED ⇒ 归还**没有**落地 ────────────────────── */
    for (i = 0u; i < (uint32_t)sizeof(states); ++i) {
        states[i] = (uint8_t)STFS_EA_FP_STATE_FREE;
    }
    states[100] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[101] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[102] = (uint8_t)STFS_EA_FP_STATE_USED;
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 1u, states,
                                     (uint64_t)sizeof(states), &rec) == STFS_OK);
    /* ── ③ 逐字段相同 ─────────────────────────────────────────────────*/
    FCHK(rec.slot == 1u);
    FCHK(rec.links == 5u);
    FCHK(rec.complete == 1u);
    FCHK(rec.seq == fp.seq);
    FCHK(rec.old_lba == fp.old_lba);
    FCHK(rec.new_lba == fp.new_lba);
    FCHK(rec.file_id == fp.file_id);
    FCHK(rec.kind == fp.kind);
    FCHK(rec.clusters == fp.clusters);
    FCHK(rec.judged == 1u);
    FCHK(rec.clusters_pending == 3u);
    FCHK(rec.landed == 0u);          /* 磁盘上写着要还，状态表说还占着 ⇒ 没落地 */

    /* ── ④ 方向二：全 FREE ⇒ 已落地 ────────────────────────────────────── */
    states[100] = (uint8_t)STFS_EA_FP_STATE_FREE;
    states[101] = (uint8_t)STFS_EA_FP_STATE_FREE;
    states[102] = (uint8_t)STFS_EA_FP_STATE_FREE;
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 1u, states,
                                     (uint64_t)sizeof(states), &rec) == STFS_OK);
    FCHK(rec.judged == 1u && rec.clusters_pending == 0u && rec.landed == 1u);

    /* ── ④ DELAYED 也算落地（已离开"占用"，只是还没被复用）─────────────── */
    states[100] = (uint8_t)STFS_EA_FP_STATE_DELAYED;
    states[102] = (uint8_t)STFS_EA_FP_STATE_DELAYED;
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 1u, states,
                                     (uint64_t)sizeof(states), &rec) == STFS_OK);
    FCHK(rec.clusters_pending == 0u && rec.landed == 1u);

    /* ── ⑤ 覆盖不到 ⇒ judged = 0（不猜）；不给状态表 ⇒ 同样不判 ─────────── */
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 1u, states, 101u, &rec) ==
         STFS_OK);
    FCHK(rec.complete == 1u && rec.judged == 0u && rec.landed == 0u);
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 1u, NULL, 0u, &rec) ==
         STFS_OK);
    FCHK(rec.complete == 1u && rec.judged == 0u);

    /* ── 越界槽位：没有脚印（NOT_FOUND，不是错误码）───────────────────── */
    rec.struct_size = (uint32_t)sizeof(rec);
    FCHK(stfs_ea_footprint_chain_read(&fctx, v.headbuf, FR_PAYLOAD, 6u, states,
                                     (uint64_t)sizeof(states), &rec) == STFS_ERR_NOT_FOUND);

    /* ── 第二条链（搬动面）：让它落在槽 6 起 ──────────────────────────── */
    mk_fp(&fp2, 102u, 200u, 300u, 7u, (uint32_t)STFS_FP_KIND_MOVE_DATA, 2u);
    FCHK(fw.sink(fw.sink_cookie, &fp2) == STFS_BLK_OK);
    FCHK(stfs_journal_head_read(&v.jctx, FR_ROOT, v.headbuf, FR_PAYLOAD, &head) == STFS_OK);
    FCHK(head.entry_count == 11u);   /* 1 树边 + 5 + 5 */

    /* ── ⑥ 扫面：两条链都要在，字段各归各的 ──────────────────────────── */
    states[100] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[200] = (uint8_t)STFS_EA_FP_STATE_USED;
    states[201] = (uint8_t)STFS_EA_FP_STATE_USED;
    cnt = 0u;
    FCHK(stfs_ea_footprint_pending_scan(&fctx, v.headbuf, FR_PAYLOAD, states,
                                       (uint64_t)sizeof(states), list, 4u, &cnt) == STFS_OK);
    FCHK(cnt == 2u);
    FCHK(list[0].slot == 1u && list[0].links == 5u && list[0].complete == 1u &&
         list[0].seq == 101u && list[0].clusters_pending == 1u && list[0].landed == 0u);
    FCHK(list[1].slot == 6u && list[1].links == 5u && list[1].complete == 1u &&
         list[1].seq == 102u && list[1].old_lba == 200u && list[1].new_lba == 300u &&
         list[1].file_id == 7u && list[1].clusters == 2u &&
         list[1].clusters_pending == 2u && list[1].landed == 0u);

    /* 容量不够 ⇒ 如实报 BUFFER_TOO_SMALL（恢复清单宁可报"还有"，也不静默丢记录） */
    cnt = 0u;
    FCHK(stfs_ea_footprint_pending_scan(&fctx, v.headbuf, FR_PAYLOAD, states,
                                       (uint64_t)sizeof(states), list, 1u, &cnt) ==
         STFS_ERR_BUFFER_TOO_SMALL);
    FCHK(cnt == 1u);

    /* ── 负对照：参数/接线错误都在**动盘之前**失败，链一字不少 ───────────── */
    {
        stfs_ea_footprint_ctx_t off;

        memset(&off, 0, sizeof(off));
        off.struct_size = (uint32_t)sizeof(off);
        off.log_cluster = FR_ROOT;
        rec.struct_size = (uint32_t)sizeof(rec);
        FCHK(stfs_ea_footprint_chain_read(&off, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_NOT_SUPPORTED);   /* 未接线 ⇒ NOT_SUPPORTED */
        FCHK(stfs_ea_footprint_pending_scan(&off, v.headbuf, FR_PAYLOAD, states,
                                           (uint64_t)sizeof(states), list, 4u, &cnt) ==
             STFS_ERR_NOT_SUPPORTED);
        cnt = 12345u;
        FCHK(stfs_ea_footprint_pending_scan(&off, v.headbuf, FR_PAYLOAD, states,
                                           (uint64_t)sizeof(states), list, 4u, NULL) ==
             STFS_ERR_INVALID_ARG);

        off.journal = (void *)&v.jctx;
        off.reserved0 = 1u;
        FCHK(stfs_ea_footprint_chain_read(&off, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_INVALID_ARG);     /* 填错 ≠ 没接线 */
        off.reserved0 = 0u;
        off.struct_size = (uint32_t)sizeof(off) - 1u;
        FCHK(stfs_ea_footprint_chain_read(&off, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_INVALID_ARG);
        off.struct_size = (uint32_t)sizeof(off);
        FCHK(stfs_ea_footprint_chain_read(&off, NULL, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_INVALID_ARG);     /* 空头记录缓冲：本层不在栈上摊一个簇 */
        FCHK(stfs_ea_footprint_chain_read(&off, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), NULL) ==
             STFS_ERR_INVALID_ARG);
        FCHK(stfs_ea_footprint_chain_read(NULL, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_INVALID_ARG);
        rec.struct_size = 0u;
        FCHK(stfs_ea_footprint_chain_read(&off, v.headbuf, FR_PAYLOAD, 1u, states,
                                         (uint64_t)sizeof(states), &rec) ==
             STFS_ERR_STRUCT_SIZE_INVALID);
    }

    /* 负对照跑完，链一条没少（都在 head_read 之后的只读路径里失败）。 */
    FCHK(stfs_journal_head_read(&v.jctx, FR_ROOT, v.headbuf, FR_PAYLOAD, &head) == STFS_OK);
    FCHK(head.entry_count == 11u);

    stfs_journal_close(&v.jctx);
    v.opened = 0;
    fr_vol_release(&v);

    *out_checks = g_checks;
    *out_fails = g_fails;
    return (g_fails == 0) ? 0 : 1;
}