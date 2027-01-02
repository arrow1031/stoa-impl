/*
 * test/test_opcode.c —— 包 05（API 装配层）· O1 的 opcode 派发表判据（工单 #16，2026-12-09）
 * ============================================================================
 * 这份用例要回答四个问题（工单判据逐条对应）：
 *   ① 74 个 op 是不是**逐个可调、返回明确码、无崩溃**（打印 74 行探针）；
 *   ② 桩是不是**不判参**：NULL 与“坏参数”必须得到**同一个码**（-4）；
 *   ③ 表内空位 = 0，且**故意清掉一个槽 ⇒ 自检报错**（负对照，五条）；
 *   ④ （静态面）与 O0 表逐行对账 —— 那件事由 `test/opcode_reconcile.py` 做，`build.py` 每次跑。
 *
 * 为什么不在这份用例里对账 O0 表：C 里没有 markdown 解析器，硬要做只能把 74 行抄一遍
 * —— 抄一遍就是**第二处事实来源**，漂了也没人知道（本仓反复禁止的形态）。文档那侧交给 python，
 * 代码这侧交给编译器（枚举名/符号名），两边各自只有一份。
 *
 * 纪律：本文件**不带 main**（框架硬约定：只有 `test_assembly.c` 有 main，其余由它调用）。
 */
#include <stdio.h>
#include <string.h>

#include "opcode_internal.h"

static unsigned g_checks;
static unsigned g_fails;

/* 负对照③用的“假函数”：只为拿一个**非 NULL 的函数地址**（永远不会被调用）。
 * 它存在的意义是证明自检咬的是“分类与地址是否一致”，不是“地址真不真”。 */
static stfs_status_t op_never_called(const stfs_ea_op_request_t *req)
{
    (void)req;
    return STFS_OK;
}

#define OP_CHECK(cond, what)                                                  \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) { g_fails++; printf("FAIL %s\n", (what)); }               \
    } while (0)

static const char *op_kind_name(uint32_t kind)
{
    if (kind == (uint32_t)STFS_EA_OP_KIND_WIRED) { return "WIRED"; }
    if (kind == (uint32_t)STFS_EA_OP_KIND_STUB) { return "STUB"; }
    if (kind == (uint32_t)STFS_EA_OP_KIND_SENTINEL) { return "SENTINEL"; }
    return "??";
}

static const char *op_why_name(uint32_t why)
{
    if (why == (uint32_t)STFS_EA_OP_WHY_NONE) { return "-"; }
    if (why == (uint32_t)STFS_EA_OP_WHY_ZERO_IMPL) { return "零实现"; }
    if (why == (uint32_t)STFS_EA_OP_WHY_NOT_WIRED) { return "只差接线"; }
    if (why == (uint32_t)STFS_EA_OP_WHY_DRIVER) { return "驱动侧"; }
    return "??";
}

/* 一行的**期望码**：由 `kind` 唯一决定（见 `assembly.c` 的派发体三形态）。
 * 任何一行返回别的码，就是“分类说一套、行为做一套”。 */
static stfs_status_t op_expected(uint32_t kind)
{
    if (kind == (uint32_t)STFS_EA_OP_KIND_WIRED) { return STFS_ERR_NOT_READY; }
    if (kind == (uint32_t)STFS_EA_OP_KIND_STUB) { return STFS_ERR_NOT_SUPPORTED; }
    return STFS_ERR_INVALID_ARG;
}

int stfs_run_opcode_tests(int *out_checks, int *out_fails)
{
    const stfs_ea_op_table_t *tab;
    stfs_status_t rc_null;
    stfs_status_t rc_junk;
    stfs_status_t want;
    stfs_ea_op_request_t junk;
    stfs_ea_op_entry_t mut[STFS_EA_OPCODE_COUNT];
    stfs_ea_op_table_t mut_tab;
    uint32_t wired = 0u;
    uint32_t stub = 0u;
    uint32_t sentinel = 0u;
    uint32_t why_zero = 0u;
    uint32_t why_not_wired = 0u;
    uint32_t why_driver = 0u;
    uint32_t grp_o2 = 0u;
    uint32_t grp_direct = 0u;
    uint32_t grp_envelope = 0u;
    uint32_t grp_wired_none = 0u;
    uint32_t grp_nonwired = 0u;
    uint32_t holes;
    uint32_t first_op = 0u;
    const char *first_name = NULL;
    uint32_t i;

    g_checks = 0u;
    g_fails = 0u;

    tab = stfs_ea_opcode_table();
    OP_CHECK(tab != NULL, "opcode 表必须可交出（装配自检：空位 = 0）");
    if (tab == NULL) {
        /* 自检已经红了：**不要**持表调用（那是 0xC0000005 的现场），让上面那条 FAIL 成为唯一证据。 */
        if (out_checks != NULL) { *out_checks = (int)g_checks; }
        if (out_fails != NULL) { *out_fails = (int)g_fails; }
        return (int)g_fails;
    }
    OP_CHECK(tab->struct_size == (uint32_t)sizeof(stfs_ea_op_table_t), "表头 struct_size");
    OP_CHECK(tab->count == STFS_EA_OPCODE_COUNT, "表行数必须是 74（O0 表 C：74 = 库 72 + 驱动 2）");
    OP_CHECK(tab->entries != NULL, "entries 非空");

    /* --- 自检在**干净表**上必须安静（不然负对照分不清“能红”和“恒红”）------------ */
    first_op = 0x12345678u;
    first_name = "sentinel-not-touched";
    holes = stfs_ea_opcode_holes(tab, &first_op, &first_name);
    OP_CHECK(holes == 0u, "干净表：空位必须为 0");
    OP_CHECK(first_op == 0xFFFFFFFFu, "干净表：不出第一个空位（码用 0xFFFFFFFF 表示“没有”）");
    OP_CHECK(first_name == NULL, "干净表：不出第一个空位名");

    /* --- 表形：升序 + 唯一 + 首尾 ------------------------------------------------- */
    for (i = 0u; i < tab->count; i++) {
        const stfs_ea_op_entry_t *e = &tab->entries[i];

        if (e->kind == (uint32_t)STFS_EA_OP_KIND_WIRED) { wired++; }
        else if (e->kind == (uint32_t)STFS_EA_OP_KIND_STUB) {
            stub++;
            if (e->why == (uint32_t)STFS_EA_OP_WHY_ZERO_IMPL) { why_zero++; }
            else if (e->why == (uint32_t)STFS_EA_OP_WHY_NOT_WIRED) { why_not_wired++; }
            else if (e->why == (uint32_t)STFS_EA_OP_WHY_DRIVER) { why_driver++; }
        } else if (e->kind == (uint32_t)STFS_EA_OP_KIND_SENTINEL) { sentinel++; }

        /* task-61：**推进分组**（只读标注；派发体不读 ⇒ 下面 74 行的 rc 判据不受分组影响）。
         * 三条分布与两条"缺失/越界"判据：任何一行归错组或漏组，这里立刻红。
         * 机械复核由 `test/opcode_groups.py` 做（规则从代码导出，不是这 54 行的口味）。 */
        if (e->kind == (uint32_t)STFS_EA_OP_KIND_WIRED) {
            if (e->group == (uint32_t)STFS_EA_OP_GROUP_O2) { grp_o2++; }
            else if (e->group == (uint32_t)STFS_EA_OP_GROUP_O3_DIRECT) { grp_direct++; }
            else if (e->group == (uint32_t)STFS_EA_OP_GROUP_O3_ENVELOPE) { grp_envelope++; }
            else { grp_wired_none++; }
        } else if (e->group != (uint32_t)STFS_EA_OP_GROUP_NONE) {
            grp_nonwired++;
        }

        /* 升序 ⇒ 顺带证明无重复；`fn`/`name`/`owner`/`target` 的非空与一致性由
         * `stfs_ea_opcode_holes() == 0` 统一判（省 4 x 74 条重复判据，失败定位也不丢）。 */
        if (i > 0u) {
            OP_CHECK(tab->entries[i - 1u].opcode < e->opcode, "表按 opcode 严格升序且无重复");
        }
        OP_CHECK(stfs_ea_opcode_lookup(e->opcode) == e, "按码查回来的就是这一行");
    }
    /* 分布 = O0 表 C 的底子（54 / 19 / 1）+ task-63 接上的窗口 3 行 + 2026-12-14（W3-4）
     * 接上的字节范围锁 2 行 + 2026-12-15（W3-7）接上的配额 2 行 ⇒ 61 / 12 / 1；
     * 桩里 9 零实现 + 1 只差接线（boot_stage）+ 2 驱动侧。**改这四组数时必须同时改 O0 表 C、
     * `opcode_groups.py` 与本段** —— 三处各写一遍是故意的：任一处漏改，这里就红
     * （它们是同一事实的三个观测点）。 */
    OP_CHECK(wired == 61u, "WIRED 必须是 61 行（O0 表 C 的“已实现 54” + window 3 + 锁 2 + 配额 2）");
    OP_CHECK(stub == 12u, "STUB 必须是 12 行（19 - 3 窗口 - 2 锁 - 2 配额）");
    OP_CHECK(sentinel == 1u, "SENTINEL 必须是 1 行（0x0000）");
    OP_CHECK(why_zero == 9u, "零实现桩 9 行（quota 两行已移出）");
    OP_CHECK(why_not_wired == 1u, "只差接线桩 1 行（boot_stage；window x3 已接）");
    OP_CHECK(why_driver == 2u, "驱动侧桩 2 行（0x0901 / 0x0902）");
    /* task-51/I5（2026-12-15）：驱动 FSCTL 调 d->api->snapshot_clone ⇒ SNAPSHOT_CLONE 升 O2。 */
    /* 2026-12-16（task-158）：FILE_LOCK/UNLOCK 接上 IRP_MJ_LOCK_CONTROL ⇒ 机械规则把它俩从 O3_DIRECT 升 O2，
       故 17→19 / 36→34（总数仍 61，只挪两行）。改分组必须同时改这里与 opcode_groups.py 的 EXPECTED_COUNTS。 */
    /* task-212（SELFHEAL 2）：驱动深校验经 d->api->fs_check 调同一内部函数 ⇒ FS_CHECK 升 O2
     * （O2 19→20 / O3-direct 34→33）。 */
    OP_CHECK(grp_o2 == 20u, "G-O2 必须 20 行（驱动经函数表已在调同一内部函数；含锁 2）");
    OP_CHECK(grp_direct == 33u, "G-O3-direct 必须 33 行（in/out 能直接承载；含配额 2）");
    OP_CHECK(grp_envelope == 8u, "G-O3-envelope 必须 8 行（要 §6 信封扩字段）");
    OP_CHECK(grp_wired_none == 0u, "WIRED 行不许 GROUP_NONE（分组缺失 = 分类在骗人）");
    OP_CHECK(grp_nonwired == 0u, "STUB / SENTINEL 行不许带推进分组（它们不参与 O2/O3）");
    OP_CHECK(tab->entries[0].opcode == (uint32_t)STFS_OP_NONE, "第 0 行是 STFS_OP_NONE 哨兵");
    OP_CHECK(tab->entries[tab->count - 1u].opcode == (uint32_t)STFS_OP_SAFE_EVENT_APPEND,
             "末行是 STFS_OP_SAFE_EVENT_APPEND（0x0A07）");

    /* --- 探针：74 行逐个可调 + 桩不判参 ----------------------------------------
     * `junk` 是**刻意做坏**的请求：`struct_size` 是垃圾、`in`/`out` 是野指针（1/2 号地址）、
     * 句柄全 1。桩连看都不看它 ⇒ 得到与 NULL **完全一样**的码；若哪天有人给桩加了判参，
     * 这一行立刻变成 -20 / -11，探针当场红 —— 这就是“桩不是半实现”的判据。 */
    junk.struct_size = 0xDEADBEEFu;
    junk.opcode = 0xFFFFu;
    junk.volume = (stfs_handle_t)0xFFFFFFFFFFFFFFFFull;
    junk.object = (stfs_handle_t)1ull;
    junk.in = (const void *)1;
    junk.out = (void *)2;
    junk.in_bytes = 0xFFFFFFFFu;
    junk.out_bytes = 0u;
    junk.flags = 0xFFFFFFFFFFFFFFFFull;

    printf("  -- O1 探针：74 个 opcode 逐个调用（rc = 返回码；junk = 坏参数请求）--\n");
    for (i = 0u; i < tab->count; i++) {
        const stfs_ea_op_entry_t *e = &tab->entries[i];

        want = op_expected(e->kind);
        rc_null = stfs_ea_dispatch(e->opcode, NULL);
        rc_junk = stfs_ea_dispatch(e->opcode, &junk);
        printf("  [0x%04X] %-32s %-9s %-8s %-8s target=%-30s impl=%-10s rc(NULL)=%d rc(junk)=%d\n",
               (unsigned)e->opcode, e->name, e->owner, op_kind_name(e->kind),
               op_why_name(e->why), e->target,
               (e->impl != NULL) ? "有地址" : "（无）", (int)rc_null, (int)rc_junk);
        OP_CHECK(rc_null == want, "该行的返回码必须与它的分类一致（分类说一套、行为做一套即红）");
        OP_CHECK(rc_junk == rc_null, "坏参数必须与 NULL 同码（桩不判参 / 未就绪也不判参）");
    }
    printf("  -- 探针结束：74 行（WIRED %u / STUB %u / SENTINEL %u）--\n",
           (unsigned)wired, (unsigned)stub, (unsigned)sentinel);

    /* --- O3 编组（2026-12-15，task-61 第二步）：已编组行用**合法请求**必须到达落点 ------
     * 口径：`struct_size` 合法、volume/object = 0（无效句柄）、in/out 指向清零的缓冲。
     * 已编组的 20 行（`assembly.c` 的 `ea_op_wired` 上方有清单）回的是落点自己的码
     * （-20/-23/-11…，**不是 -1**）；未编组的 WIRED 行对同一请求仍回 -1 ⇒ 这一条能把
     * "编组真的接上了"与"还是占位 -1"分开（变异：删掉 switch 里任一 case ⇒ 该行回 -1 ⇒ 红）。 */
    {
        static const uint32_t marshalled[] = {
            (uint32_t)STFS_OP_VOLUME_QUERY, (uint32_t)STFS_OP_VOLUME_FLUSH,
            (uint32_t)STFS_OP_FILE_CLOSE, (uint32_t)STFS_OP_FILE_EXTENT_QUERY,
            (uint32_t)STFS_OP_FILE_LOCK, (uint32_t)STFS_OP_FILE_UNLOCK,
            (uint32_t)STFS_OP_DIR_ENUM, (uint32_t)STFS_OP_FS_CHECK,
            (uint32_t)STFS_OP_DEFRAG, (uint32_t)STFS_OP_COMPACT,
            (uint32_t)STFS_OP_RECLAIM, (uint32_t)STFS_OP_EVENT_DRAIN,
            (uint32_t)STFS_OP_DEVICE_HEALTH, (uint32_t)STFS_OP_DISCARD,
            (uint32_t)STFS_OP_ALLOC_WALK, (uint32_t)STFS_OP_QUOTA_GET,
            (uint32_t)STFS_OP_QUOTA_SET, (uint32_t)STFS_OP_SUBJECT_QUERY,
            (uint32_t)STFS_OP_SUBJECT_INVALIDATE, (uint32_t)STFS_OP_SUBJECT_FREEZE
        };
        stfs_ea_op_request_t good;
        unsigned char zin[512];
        unsigned char zout[512];
        uint32_t k;
        uint32_t live = 0u;

        for (k = 0u; k < (uint32_t)sizeof(zin); k++) { zin[k] = 0u; zout[k] = 0u; }
        good.struct_size = (uint32_t)sizeof(good);
        good.volume = (stfs_handle_t)0;
        good.object = (stfs_handle_t)0;
        good.in = zin;
        good.out = zout;
        good.in_bytes = (uint32_t)sizeof(zin);
        good.out_bytes = (uint32_t)sizeof(zout);
        good.flags = 0u;

        printf("  -- O3：已编组行（合法请求 ⇒ 到达落点，rc != -1）--\n");
        for (k = 0u; k < (uint32_t)(sizeof(marshalled) / sizeof(marshalled[0])); k++) {
            stfs_status_t rc;
            good.opcode = marshalled[k];
            rc = stfs_ea_dispatch(marshalled[k], &good);
            printf("  [0x%04X] 合法请求 rc=%d\n", (unsigned)marshalled[k], (int)rc);
            OP_CHECK(rc != STFS_ERR_NOT_READY, "已编组行：合法请求必须到达落点（不能还是 -1）");
            if (rc != STFS_ERR_NOT_READY) { live++; }
        }
        OP_CHECK(live == (uint32_t)(sizeof(marshalled) / sizeof(marshalled[0])),
                 "已编组行全数到达落点");

        /* --- R-10/task-31：O2 sidecar + VOLUME_CLOSE/CHECKPOINT 合法请求探针（rc != -1） --- */
        {
            stfs_ea_o2_vopen_args_t vopen; stfs_ea_o2_videntify_args_t vid;
            stfs_ea_o2_fopen_args_t fop; stfs_ea_o2_fread_args_t frd;
            stfs_ea_o2_fwrite_args_t fwr; stfs_ea_o2_fgetattr_args_t fga;
            stfs_ea_o2_dcreate_args_t dcr; stfs_ea_o2_dremove_args_t drm;
            unsigned char z1[512]; unsigned char z2[512];
            uint32_t z;
            for (z = 0u; z < (uint32_t)sizeof(z1); z++) { z1[z] = 0u; z2[z] = 0u; }
            memset(&vopen, 0, sizeof(vopen)); vopen.struct_size = (uint32_t)sizeof(vopen);
            vopen.opts = (const stfs_volume_open_options_t *)z1; vopen.out_volume = (stfs_handle_t *)z2;
            vopen.out_info = (stfs_volume_info_t *)z2;
            memset(&vid, 0, sizeof(vid)); vid.struct_size = (uint32_t)sizeof(vid);
            vid.device_desc = z1; vid.device_desc_size = 0u; vid.timeout_ms = 0u;
            memset(&fop, 0, sizeof(fop)); fop.struct_size = (uint32_t)sizeof(fop);
            fop.volume = (stfs_handle_t)0; fop.opts = (const stfs_file_open_options_t *)z1;
            fop.out_handle = (stfs_handle_t *)z2; fop.out_attrs = (stfs_file_attrs_t *)z2;
            fop.out_created = (uint32_t *)z2;
            memset(&frd, 0, sizeof(frd)); frd.struct_size = (uint32_t)sizeof(frd);
            frd.opts = (const stfs_read_options_t *)z1; frd.out = (stfs_read_result_t *)z2;
            memset(&fwr, 0, sizeof(fwr)); fwr.struct_size = (uint32_t)sizeof(fwr);
            fwr.opts = (const stfs_write_options_t *)z1; fwr.out = (stfs_write_result_t *)z2;
            memset(&fga, 0, sizeof(fga)); fga.struct_size = (uint32_t)sizeof(fga);
            fga.handle = (stfs_handle_t)0; fga.out = (stfs_file_attrs_t *)z2;
            memset(&dcr, 0, sizeof(dcr)); dcr.struct_size = (uint32_t)sizeof(dcr);
            dcr.parent = (stfs_handle_t)0; dcr.name = ""; dcr.out_handle = (stfs_handle_t *)z2;
            dcr.out_attrs = (stfs_file_attrs_t *)z2;
            memset(&drm, 0, sizeof(drm)); drm.struct_size = (uint32_t)sizeof(drm);
            drm.parent = (stfs_handle_t)0; drm.name = ""; drm.affected = (stfs_subject_t *)z2;
            drm.affected_count = (uint32_t *)z2;
            {
                struct { uint32_t op; const void *side; } o2p[] = {
                    { (uint32_t)STFS_OP_VOLUME_OPEN, &vopen },
                    { (uint32_t)STFS_OP_VOLUME_IDENTIFY, &vid },
                    { (uint32_t)STFS_OP_FILE_OPEN, &fop },
                    { (uint32_t)STFS_OP_FILE_READ, &frd },
                    { (uint32_t)STFS_OP_FILE_WRITE, &fwr },
                    { (uint32_t)STFS_OP_FILE_GET_ATTR, &fga },
                    { (uint32_t)STFS_OP_DIR_CREATE, &dcr },
                    { (uint32_t)STFS_OP_DIR_REMOVE, &drm },
                };
                uint32_t q;
                for (q = 0u; q < (uint32_t)(sizeof(o2p) / sizeof(o2p[0])); q++) {
                    stfs_status_t orc;
                    good.opcode = o2p[q].op;
                    good.volume = (stfs_handle_t)0;
                    good.in = o2p[q].side;
                    orc = stfs_ea_dispatch(o2p[q].op, &good);
                    printf("  [0x%04X] O2 sidecar rc=%d\n", (unsigned)o2p[q].op, (int)orc);
                    OP_CHECK(orc != STFS_ERR_NOT_READY, "O2 sidecar：合法请求必须到达落点（不能还是 -1）");
                }
            }
            good.opcode = (uint32_t)STFS_OP_VOLUME_CLOSE;
            good.volume = (stfs_handle_t)0;
            good.in = z1; good.out = z2;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_CLOSE, &good) != STFS_ERR_NOT_READY,
                     "O2 VOLUME_CLOSE：合法请求必须到达落点");
            good.opcode = (uint32_t)STFS_OP_CHECKPOINT;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_CHECKPOINT, &good) != STFS_ERR_NOT_READY,
                     "O2 CHECKPOINT：合法请求必须到达落点");
        }

        /* --- H-17：O2 sidecar 逐字段实参映射探针（字段为 NULL/坏尺寸时必须由落点报自己的码，
         *     不是 -1；字段互换/漏传会改变这些返回码） --- */
        {
            stfs_ea_o2_vopen_args_t vp; stfs_ea_o2_videntify_args_t vi;
            stfs_ea_o2_fopen_args_t fo; stfs_ea_o2_fread_args_t fr;
            stfs_ea_o2_fwrite_args_t fw; stfs_ea_o2_dcreate_args_t dc;
            stfs_ea_o2_dremove_args_t dr; stfs_ea_o2_fgetattr_args_t fg;
            stfs_volume_open_options_t zo; stfs_file_open_options_t zfo;
            unsigned char pz1[512]; unsigned char pz2[512];
            uint32_t zz;
            for (zz = 0u; zz < (uint32_t)sizeof(pz1); zz++) { pz1[zz] = 0u; pz2[zz] = 0u; }
            memset(&zo, 0, sizeof(zo)); memset(&zfo, 0, sizeof(zfo));
            good.opcode = (uint32_t)STFS_OP_VOLUME_OPEN;
            memset(&vp, 0, sizeof(vp)); vp.struct_size = (uint32_t)sizeof(vp);
            vp.opts = &zo; vp.out_volume = (stfs_handle_t *)pz2; vp.out_info = (stfs_volume_info_t *)pz2;
            good.in = &vp;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_OPEN, &good) == STFS_ERR_STRUCT_SIZE_INVALID,
                     "H-17 vopen: opts struct_size 坏 ⇒ STRUCT_SIZE_INVALID（opts 字段到达落点）");
            vp.opts = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_OPEN, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 vopen: opts=NULL ⇒ INVALID_ARG");
            vp.opts = &zo; vp.out_volume = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_OPEN, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 vopen: out_volume=NULL ⇒ INVALID_ARG（out_volume 字段到达落点）");
            vp.out_volume = (stfs_handle_t *)pz2; vp.out_info = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_OPEN, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 vopen: out_info=NULL ⇒ INVALID_ARG（out_info 字段到达落点）");
            good.opcode = (uint32_t)STFS_OP_VOLUME_IDENTIFY;
            memset(&vi, 0, sizeof(vi)); vi.struct_size = (uint32_t)sizeof(vi);
            vi.device_desc = pz1; vi.device_desc_size = 512u;
            vi.timeout_ms = 0u; vi.out = (stfs_volume_identity_t *)pz2;
            good.in = &vi;
            vi.device_desc = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_IDENTIFY, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 videntify: device_desc=NULL ⇒ INVALID_ARG");
            vi.device_desc = pz1; vi.out = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_VOLUME_IDENTIFY, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 videntify: out=NULL ⇒ INVALID_ARG（out 字段到达落点）");
            good.opcode = (uint32_t)STFS_OP_FILE_OPEN;
            memset(&fo, 0, sizeof(fo)); fo.struct_size = (uint32_t)sizeof(fo);
            fo.volume = (stfs_handle_t)0; fo.opts = &zfo;
            fo.out_handle = (stfs_handle_t *)pz2; fo.out_attrs = (stfs_file_attrs_t *)pz2;
            fo.out_created = (uint32_t *)pz2; good.in = &fo;
            fo.opts = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_OPEN, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 fopen: opts=NULL ⇒ INVALID_ARG");
            fo.opts = &zfo; fo.out_handle = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_OPEN, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 fopen: out_handle=NULL ⇒ INVALID_ARG（out_handle 字段到达落点）");
            good.opcode = (uint32_t)STFS_OP_FILE_READ;
            memset(&fr, 0, sizeof(fr)); fr.struct_size = (uint32_t)sizeof(fr);
            fr.opts = NULL; fr.out = (stfs_read_result_t *)pz2; good.in = &fr;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_READ, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 fread: opts=NULL ⇒ INVALID_ARG");
            good.opcode = (uint32_t)STFS_OP_FILE_WRITE;
            memset(&fw, 0, sizeof(fw)); fw.struct_size = (uint32_t)sizeof(fw);
            fw.opts = NULL; fw.out = (stfs_write_result_t *)pz2; good.in = &fw;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_WRITE, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 fwrite: opts=NULL ⇒ INVALID_ARG");
            good.opcode = (uint32_t)STFS_OP_FILE_GET_ATTR;
            memset(&fg, 0, sizeof(fg)); fg.struct_size = (uint32_t)sizeof(fg);
            fg.handle = STFS_HANDLE_INVALID; fg.bypass_cache = 0u;
            fg.out = (stfs_file_attrs_t *)pz2; good.in = &fg;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_GET_ATTR, &good) == STFS_ERR_INVALID_HANDLE,
                     "H-22 fgetattr: handle=INVALID ⇒ INVALID_HANDLE（handle 字段到达落点）");
            fg.handle = STFS_HANDLE_INVALID; fg.out = NULL;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_FILE_GET_ATTR, &good) == STFS_ERR_INVALID_HANDLE,
                     "H-22 fgetattr: out=NULL 仍先按 handle 报 INVALID_HANDLE（不先解引用 out）");
            good.opcode = (uint32_t)STFS_OP_DIR_CREATE;
            memset(&dc, 0, sizeof(dc)); dc.struct_size = (uint32_t)sizeof(dc);
            dc.parent = STFS_HANDLE_INVALID; dc.name = "";
            dc.out_handle = (stfs_handle_t *)pz2; dc.out_attrs = (stfs_file_attrs_t *)pz2; good.in = &dc;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_DIR_CREATE, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 dcreate: parent=INVALID ⇒ INVALID_ARG（parent 字段到达落点）");
            good.opcode = (uint32_t)STFS_OP_DIR_REMOVE;
            memset(&dr, 0, sizeof(dr)); dr.struct_size = (uint32_t)sizeof(dr);
            dr.parent = STFS_HANDLE_INVALID; dr.name = "";
            dr.affected = (stfs_subject_t *)pz2; dr.affected_count = (uint32_t *)pz2; good.in = &dr;
            OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_DIR_REMOVE, &good) == STFS_ERR_INVALID_ARG,
                     "H-17 dremove: parent=INVALID ⇒ INVALID_ARG（parent 字段到达落点）");
        }

        /* 未编组的 WIRED 行（TXN_BEGIN 0x0401）同一请求仍 -1；未编组≠坏 */
        good.opcode = (uint32_t)STFS_OP_TXN_BEGIN;
        OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_TXN_BEGIN, &good) == STFS_ERR_NOT_READY,
                 "未编组 WIRED 行：合法请求仍 -1（本轮只编组清单内的 20 行）");
        /* 门在编组前：已编组行 + NULL 请求仍回 -1（老 74 行探针口径不变） */
        OP_CHECK(stfs_ea_dispatch((uint32_t)STFS_OP_QUOTA_GET, NULL) == STFS_ERR_NOT_READY,
                 "已编组行 + NULL 请求 ⇒ -1");
    }

    /* --- 契约外的码：不在 74 行里 ⇒ 调用方传错，不是“未实现” ---------------------- */
    OP_CHECK(stfs_ea_opcode_lookup(0xBEEFu) == NULL, "未登记的操作码查不到");
    OP_CHECK(stfs_ea_opcode_lookup(0xFFFFu) == NULL, "0xFFFF 不是操作码");
    OP_CHECK(stfs_ea_dispatch(0xBEEFu, NULL) == STFS_ERR_INVALID_ARG, "未登记的操作码 ⇒ -20");
    OP_CHECK(stfs_ea_dispatch(0xFFFFu, &junk) == STFS_ERR_INVALID_ARG, "0xFFFF（带坏请求）⇒ -20");
    OP_CHECK(stfs_ea_dispatch_with(NULL, (uint32_t)STFS_OP_VOLUME_QUERY, NULL) == STFS_ERR_NOT_READY,
             "没有表 ⇒ NOT_READY（fail-closed）");

    /* --- 负对照①：清掉一个槽的派发体 ⇒ 自检必须报**那一个**，且派发不崩 ------------- */
    for (i = 0u; i < tab->count; i++) { mut[i] = tab->entries[i]; }
    mut_tab.struct_size = (uint32_t)sizeof(stfs_ea_op_table_t);
    mut_tab.count = tab->count;
    mut_tab.entries = &mut[0];
    mut[33].fn = NULL;   /* 任一槽都行；取中间那个，避免“恰好第一行”的巧合 */
    holes = stfs_ea_opcode_holes(&mut_tab, &first_op, &first_name);
    OP_CHECK(holes == 1u, "负对照①：清掉一个槽 ⇒ 空位必须是 1");
    OP_CHECK(first_op == mut[33].opcode, "负对照①：必须报出**那一个**槽的码（定位而不是只说“有洞”）");
    OP_CHECK(first_name != NULL && first_name == mut[33].name, "负对照①：必须报出那一个槽的名字");
    OP_CHECK(stfs_ea_dispatch_with(&mut_tab, mut[33].opcode, NULL) == STFS_ERR_NOT_READY,
             "负对照①：槽被清掉 ⇒ 派发如实回 NOT_READY（绝不拿空指针调）");
    OP_CHECK(stfs_ea_opcode_table() != NULL, "负对照①：改坏的是副本，本层唯一的表不受影响");

    /* --- 负对照②：WIRED 行却没有地址 ⇒ 分类在骗人 -------------------------------- */
    for (i = 0u; i < tab->count; i++) { mut[i] = tab->entries[i]; }
    mut[1].impl = NULL;   /* 第 1 行是 WIRED（0x0101） */
    if (mut[1].kind != (uint32_t)STFS_EA_OP_KIND_WIRED) {
        /* 行序被人动过 ⇒ 换个找法，别让负对照靠“第 1 行恰好是 WIRED”这种巧合。 */
        for (i = 0u; i < tab->count; i++) {
            if (mut[i].kind == (uint32_t)STFS_EA_OP_KIND_WIRED) { mut[i].impl = NULL; break; }
        }
    }
    holes = stfs_ea_opcode_holes(&mut_tab, &first_op, &first_name);
    OP_CHECK(holes == 1u, "负对照②：WIRED 却丢地址 ⇒ 空位必须是 1");

    /* --- 负对照③：STUB 行却指着函数 ⇒ 同样是分类在骗人 ---------------------------- */
    for (i = 0u; i < tab->count; i++) { mut[i] = tab->entries[i]; }
    for (i = 0u; i < tab->count; i++) {
        if (mut[i].kind == (uint32_t)STFS_EA_OP_KIND_STUB) {
            mut[i].impl = (void (*)(void))op_never_called;
            break;
        }
    }
    holes = stfs_ea_opcode_holes(&mut_tab, &first_op, &first_name);
    OP_CHECK(holes == 1u, "负对照③：STUB 却指向函数 ⇒ 空位必须是 1");

    /* --- 负对照④：归属/落点写成空串 ⇒ 这一行等于没登记 ---------------------------- */
    for (i = 0u; i < tab->count; i++) { mut[i] = tab->entries[i]; }
    mut[7].owner = "";
    holes = stfs_ea_opcode_holes(&mut_tab, &first_op, &first_name);
    OP_CHECK(holes == 1u, "负对照④：归属是空串 ⇒ 空位必须是 1");
    mut[7].owner = tab->entries[7].owner;
    mut[7].target = NULL;
    holes = stfs_ea_opcode_holes(&mut_tab, &first_op, &first_name);
    OP_CHECK(holes == 1u, "负对照④：落点是 NULL ⇒ 空位必须是 1");

    /* --- 负对照⑤：没有表 / 空表 ⇒ 自检报 1 个空位，码用 0xFFFFFFFF ----------------- */
    OP_CHECK(stfs_ea_opcode_holes(NULL, &first_op, &first_name) == 1u, "负对照⑤：NULL 表 ⇒ 1 个空位");
    OP_CHECK(first_op == 0xFFFFFFFFu, "负对照⑤：NULL 表 ⇒ 第一个空位码报 0xFFFFFFFF");
    mut_tab.entries = NULL;
    OP_CHECK(stfs_ea_opcode_holes(&mut_tab, NULL, NULL) == 1u, "负对照⑤：entries 为 NULL ⇒ 1 个空位");
    mut_tab.entries = &mut[0];
    mut_tab.count = 0u;
    OP_CHECK(stfs_ea_opcode_holes(&mut_tab, NULL, NULL) == 1u, "负对照⑤：空表 ⇒ 1 个空位");

    if (out_checks != NULL) { *out_checks = (int)g_checks; }
    if (out_fails != NULL) { *out_fails = (int)g_fails; }
    return (int)g_fails;
}
