/*
 * test_assembly.c — 包 05（API 装配层）· 宿主测试：装配点 + 两支入口 + 有牙负对照
 * 对应 AC：AC-E0.1（装配点可用；未装配成员**显式为 NULL** 且 ABI 校验有牙）
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "safepath.h"   /* 断言用的所有者实现面本体（`stfs_sp_get_safepath_v1`） */
#include "meta.h"       /* 同上：包 40 的实现面本体（`stfs_meta_*`） */
#include "journal.h"    /* E6：内核子表的 3 条**真别名**要断言同一性（`stfs_journal_*_ex`） */
#include "storage.h"    /* E6：`stfs_st_cluster_is_bad` / `stfs_st_geometry_default` 的同一性 */
#include "stfs_block_alloc.h"    /* v1.23.0：`consts` 的 70 侧常量对拍 */
#include "stfs_journal_layout.h" /* v1.23.0：`consts` 的 `STFS_JOURNAL_LAYER_TOP` 对拍 */
#include <stdio.h>
#include <string.h>    /* E6：stfs_device_health_t 的清零（只用于把局部结构清零） */

static int g_fails = 0;

/* ── ⑩-P0 夹具（文件作用域静态存储）────────────────────────────────────────
 * 为什么要 union：`ea_volume_open` 的 `ctx_storage` 必须按 40 的上下文对齐，
 * 裸 `uint8_t` 数组不保证 8 字节对齐（对不齐就是 UB，而 UB 在这里不会红）。
 * 1 MiB 只是"够大"，**不是**门槛的替代：门槛由 `stfs_ea_main_bytes()` 给，
 * 下面有 CHECK 保证这块缓冲装得下。 */
static union {
    stfs_meta_context_t align8;
    uint8_t             raw[1u << 20];
} ta_ctx_buf;

/* 这两个回调只为让 `ea_host_alloc_install` **真的**写 host 通道（观察门槛有没有通过）。
 * 不做真分配：返回 NOT_SUPPORTED 是诚实回答，不是"看起来能用"的桩。 */
static stfs_status_t ta_alloc_clusters(void *cookie, uint32_t count, uint32_t purpose,
                                       stfs_cluster_t *out_cluster)
{
    (void)cookie; (void)count; (void)purpose;
    if (out_cluster != NULL) { *out_cluster = 0u; }
    return STFS_ERR_NOT_SUPPORTED;
}
static stfs_status_t ta_free_clusters(void *cookie, stfs_cluster_t cluster, uint32_t count)
{
    (void)cookie; (void)cluster; (void)count;
    return STFS_ERR_NOT_SUPPORTED;
}

/* E5 切片 1 证据用例入口（`test/test_host.c`；该文件**不带 main**，见框架硬约定）。 */
extern int stfs_run_host_tests(int *out_checks, int *out_fails);
/* B10 证据用例入口（`test/test_footprint.c`；同样不带 main）。 */
extern int stfs_run_footprint_sink_tests(int *out_checks, int *out_fails);
extern int stfs_run_footprint_recover_tests(int *out_checks, int *out_fails);
extern int stfs_run_penetrate_tests(int *out_checks, int *out_fails);
extern int stfs_run_recover_chain_tests(int *out_checks, int *out_fails);
/* E3 第一步（2026-11-13）：整理执行面的阻塞项诊断（`test/test_defrag_stall.c`，同样不带 main）。 */
extern int stfs_run_defrag_stall_tests(int *out_checks, int *out_fails);

#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
            g_fails++;                                                   \
        }                                                                \
    } while (0)

int main(void)
{
    const stfs_api_v1_t *t = stfs_ea_table();
    stfs_library_info_t  li;
    const stfs_api_v1_t *out = (const stfs_api_v1_t *)0x1; /* 哨兵：验证失败时不改写 */
    int e5_checks = 0;                                     /* E5 生产消费面用例计数 */

    /* --- 正面：装配表结构自洽 --------------------------------------------- */
    CHECK(t != NULL);
    CHECK(t->struct_size == (uint32_t)sizeof(stfs_api_v1_t));
    CHECK(t->abi_major == (uint32_t)STFS_ABI_MAJOR);
    CHECK(t->abi_minor == (uint32_t)STFS_ABI_MINOR);
    CHECK(t->info == stfs_library_info);          /* 切片 1 唯一已装配成员 */

    /* --- 正面：两支入口 ---------------------------------------------------- */
    CHECK(stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &out) == STFS_OK);
    CHECK(out == t);
    CHECK(stfs_library_info(&li) == STFS_OK);
    CHECK(li.struct_size == (uint32_t)sizeof(stfs_library_info_t));
    CHECK(li.abi_major == (uint16_t)STFS_ABI_MAJOR);
    CHECK(li.abi_minor == (uint16_t)STFS_ABI_MINOR);
    CHECK(li.api_version != NULL);
    CHECK(li.vendor != NULL);
    CHECK(li.build != NULL);

    /* --- E1-3：能力位如实上报（不再是 0 占位）---------------------------------- */
    {
        uint64_t caps = 0ull;
        CHECK(stfs_ea_cap_report(&caps) == STFS_OK);
        CHECK(caps != 0ull);                       /* 40 申报了快照/子卷等能力 */
        CHECK((caps & STFS_CAP_NAND_CACHE) == 0ull);  /* 二期冻结项不得出现 */
        CHECK(li.impl_caps == caps);               /* library_info 取的就是这份报告 */
        CHECK(li.supports_safepath == 1u);         /* 已接线 ⇒ 如实 1 */
        CHECK(li.supports_batch == 0u);            /* 未接线 ⇒ 如实 0 */
    }

    /* --- 有牙负对照 ①：major 不等 ⇒ 拒，且**不写 out** --------------------- */
    out = (const stfs_api_v1_t *)0x1;
    CHECK(stfs_query_interface((uint16_t)(STFS_ABI_MAJOR + 1u), 0u, &out) == STFS_ERR_ABI_MISMATCH);
    CHECK(out == (const stfs_api_v1_t *)0x1);

    /* --- 有牙负对照 ②：minor 高于本库 ⇒ 拒，且**不写 out** ----------------- */
    out = (const stfs_api_v1_t *)0x1;
    CHECK(stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)(STFS_ABI_MINOR + 1u), &out)
          == STFS_ERR_ABI_MISMATCH);
    CHECK(out == (const stfs_api_v1_t *)0x1);

    /* --- 有牙负对照 ②b：minor **低于**本库也必须拒（精确匹配）-----------------
     * 为什么必须补这条：实现原来只拒"更高的 minor"，更小的照样给表；而 `stfs.h` §15
     * 明写 v1.8.0 起必须精确匹配，理由是 v1.5.0 调整过 `stfs_safe_ledger_result_t`
     * 的字段次序（非加性变更却只走 MINOR）⇒ 旧调用方拿新表会按旧布局**静默错读**。
     * 只测 +1 不测 -1，就等于"判据存在但问错了问题"：改回 `>` 时这条会红，+1 那条不会。 */
    CHECK((uint16_t)STFS_ABI_MINOR >= 1u);   /* 否则 minor-1 无从构造（本版 = 20） */
    out = (const stfs_api_v1_t *)0x1;
    CHECK(stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)(STFS_ABI_MINOR - 1u), &out)
          == STFS_ERR_ABI_MISMATCH);
    CHECK(out == (const stfs_api_v1_t *)0x1);

    /* --- 有牙负对照 ③：空出参 / 空结构 ⇒ 拒，且不得崩溃 -------------------- */
    CHECK(stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, NULL)
          == STFS_ERR_INVALID_ARG);
    CHECK(stfs_library_info(NULL) == STFS_ERR_INVALID_ARG);

    /* --- E1-2a：已装配 `safepath`（归属包 20）——**别名同一性**断言 ----------
     * 不只断言非 NULL：还断言它**就是**包 20 的实现面本体（`stfs_sp_get_safepath_v1`）。
     * 这是"接线接对了"的**最强形式** —— 若有人把它指向一个自造 stub，本断言立刻红。 */
    CHECK(t->safepath != NULL);
    CHECK(t->safepath == stfs_sp_get_safepath_v1);
    /* --- E1-4：子表成员必须被**真实实现**填充（14 行"已具备"的直接取证）------------
     * 授权依据：包 20 的 `stfs_sp_get_safepath_v1()` 以具名实现填表
     * （`stfs_sp_op_sector_read` / `_sector_write` / `_verify_crc32c` / `_ledger_parse`
     *  / `_boot_table_parse` / `_kernel_read` / `stfs_sp_event_append`）。
     * 牙在哪：若这些成员是 NULL，本段立刻红 —— 登记表的「已具备」就不成立。 */
    {
        stfs_safepath_v1_t sp;
        sp.struct_size = (uint32_t)sizeof(sp);
        sp.reserved0 = 0u;
        CHECK(t->safepath(&sp) == STFS_OK);
        CHECK(sp.struct_size == (uint32_t)sizeof(sp));
        CHECK(sp.sector_read      != NULL);
        CHECK(sp.sector_write     != NULL);
        CHECK(sp.verify_crc32c    != NULL);
        CHECK(sp.ledger_parse     != NULL);
        CHECK(sp.boot_table_parse != NULL);
        CHECK(sp.kernel_read      != NULL);
        CHECK(sp.event_append     != NULL);
    }

    /* --- E1-2b：包 40 的 6 条 —— 同样断言**别名同一性**（不是"非 NULL 就算数"）--- */
    CHECK(t->volume_close     == stfs_meta_volume_close);
    CHECK(t->snapshot_destroy == stfs_meta_snapshot_destroy);
    CHECK(t->snapshot_list    == stfs_meta_snapshot_list);
    /* --- E2：snapshot_clone 适配器（行为有牙：坏句柄必须拒）------------------------- */
    CHECK(t->snapshot_clone != NULL);
    CHECK(t->snapshot_clone(STFS_HANDLE_INVALID, 0u, "x", 0u, NULL) != STFS_OK);

    CHECK(t->subvol_destroy   == stfs_meta_subvol_destroy);
    CHECK(t->subvol_list      == stfs_meta_subvol_list);

    /* --- E2-A：卷作用域包装面（40 侧新增）—— 同一性断言 --------------------------- */
    CHECK(t->device_health     == stfs_meta_device_health);
    /* --- API v1.3.0：volume_open 的上下文存储契约（有牙）+ _ex 形态 ------------------ */
    {
        stfs_volume_open_options_t vo;
        stfs_handle_t vh = STFS_HANDLE_INVALID;
        stfs_volume_info_t vi;
        uint8_t small[8];

        vo.struct_size = (uint32_t)sizeof(vo);
        vo.device = "test-device";
        vo.ctx_storage = NULL;
        vo.ctx_size = 0u;
        CHECK(t->volume_open != NULL);
        CHECK(t->volume_open(&vo, &vh, &vi) == STFS_ERR_INVALID_ARG);   /* 没给存储 ⇒ 必须拒 */
        vo.ctx_storage = small;
        vo.ctx_size = (uint32_t)sizeof(small);
        CHECK(t->volume_open(&vo, &vh, &vi) == STFS_ERR_INVALID_ARG);   /* 存储过小 ⇒ 必须拒 */
        /* 有牙：谁把它实现成"自己搞一块内存/全局"，这两条立刻红。 */

        CHECK(t->txn_abort_ex == stfs_meta_txn_abort);
    /* --- E2：dir_create 适配器（行为有牙：坏句柄必须拒）---------------------------- */
    CHECK(t->dir_create != NULL);
    /* --- E2：dir_enum 适配器（行为有牙：空 opts 必须拒）---------------------------- */
    CHECK(t->dir_enum != NULL);
    /* --- E2：dir_remove 适配器（行为有牙：坏父句柄必须拒）-------------------------- */
    CHECK(t->dir_remove != NULL);
    /* --- E2：dir_rename 适配器（行为有牙：空 opts / 空名字必须拒）------------------ */
    {
        stfs_rename_options_t rq2;
        rq2.struct_size = (uint32_t)sizeof(rq2);
        rq2.reserved0 = 0u;
        rq2.src_parent = STFS_HANDLE_INVALID;
        rq2.src_name = "a";
        rq2.dst_parent = STFS_HANDLE_INVALID;
        rq2.dst_name = "b";
        rq2.on_conflict = 0u;
        rq2.allow_cross_subvol = 0u;
        CHECK(t->dir_rename != NULL);
    /* --- E2：dir_link 与 40 的实现面**签名逐字一致** ⇒ 直接别名 + 同一性断言 --------- */
    CHECK(t->dir_link == stfs_meta_dir_link);
    /* --- API v1.14.0：dir_close（对称 `file_close`）—— 同一性 + 有牙 -----------------
     * 同一性：谁把它换成自造 stub 立刻红。
     * 有牙：坏句柄必须被 40 拒（证明调用真的穿到 40，不是本层吞掉）。
     * ⚠️ "**对文件槽**调 `dir_close` ⇒ `INVALID_HANDLE`" 那条取证在 40 的
     * `test/test_main.c`（B8：`stfs_meta_dir_close(tvol, fh) == INVALID_HANDLE`）——
     * 本层没有挂载夹具（造不出真文件槽），故这里**不冒充**验它，只验转发。 */
    CHECK(t->dir_close == stfs_meta_dir_close);
    CHECK(t->dir_close(STFS_HANDLE_INVALID, STFS_HANDLE_INVALID) != STFS_OK);
    /* --- E2：file_open / file_close 与 40 的实现面**签名逐字一致** ⇒ 直接别名 --------- */
    CHECK(t->file_open  == stfs_meta_file_open);
    CHECK(t->file_close == stfs_meta_file_close);
    /* --- E2：file_get_attr / file_set_attr 适配器（行为有牙：坏句柄必须拒）----------- */
    CHECK(t->file_get_attr != NULL);
    CHECK(t->file_set_attr != NULL);
    /* --- E2：file_seek 适配器（行为有牙：坏句柄返回 STFS_ERR_INVALID_HANDLE 负值）---- */
    CHECK(t->file_seek != NULL);
    /* --- E2：file_ioctl 适配器（行为有牙：坏句柄必须拒）---------------------------- */
    CHECK(t->file_ioctl != NULL);
    /* --- E2：file_read 适配器（行为有牙：坏句柄 / 空 opts 必须拒）------------------- */
    CHECK(t->file_read != NULL);
    /* --- E2：file_truncate 适配器（行为有牙：坏句柄必须拒）------------------------- */
    CHECK(t->file_truncate != NULL);
    /* --- E2：file_write 适配器（行为有牙：坏句柄 / 空 opts 必须拒）------------------ */
    CHECK(t->file_write != NULL);
    CHECK(t->file_write(NULL, NULL) == STFS_ERR_INVALID_ARG);

    CHECK(t->file_truncate(STFS_HANDLE_INVALID, 0u, NULL, NULL) == STFS_ERR_INVALID_HANDLE);

    CHECK(t->file_read(NULL, NULL) == STFS_ERR_INVALID_ARG);

    CHECK(t->file_ioctl(STFS_HANDLE_INVALID, 0x4D460001u, NULL, 0u, NULL, NULL)
          == STFS_ERR_INVALID_HANDLE);

    /* --- E2：dir_set_program_folder 适配器（行为有牙：坏句柄必拒）------------------- */
    CHECK(t->dir_set_program_folder != NULL);
    CHECK(t->dir_set_program_folder(STFS_HANDLE_INVALID, 1u, 0u, NULL, NULL)
          == STFS_ERR_INVALID_HANDLE);

    CHECK(t->file_seek(STFS_HANDLE_INVALID, 0, (uint32_t)STFS_SEEK_SET)
          == (int64_t)STFS_ERR_INVALID_HANDLE);

    CHECK(t->file_get_attr(STFS_HANDLE_INVALID, 0u, NULL) == STFS_ERR_INVALID_HANDLE);
    CHECK(t->file_set_attr(STFS_HANDLE_INVALID, NULL, NULL, NULL) == STFS_ERR_INVALID_HANDLE);



        CHECK(t->dir_rename(NULL, NULL, NULL) == STFS_ERR_INVALID_ARG);
        rq2.src_name = NULL;
        CHECK(t->dir_rename(&rq2, NULL, NULL) == STFS_ERR_INVALID_ARG);
    }

    CHECK(t->dir_remove(STFS_HANDLE_INVALID, "x", 0u, 0u, NULL, NULL) == STFS_ERR_INVALID_ARG);

    CHECK(t->dir_enum(NULL, NULL) == STFS_ERR_INVALID_ARG);

    {
        stfs_handle_t hh = STFS_HANDLE_INVALID;
        CHECK(t->dir_create(STFS_HANDLE_INVALID, "x", 0u, 0u, &hh, NULL) == STFS_ERR_INVALID_ARG);
        /* 注意：**不得**用魔数句柄去探测 —— 槽判别会解引用它（未对齐/非法地址）。
         * 本项目已在别处踩过同一陷阱（UBSan 抓过）。只断言安全的那条。 */
        CHECK(t->dir_create(STFS_HANDLE_INVALID, "x", 0u, 0u, &hh, NULL)
              == STFS_ERR_INVALID_ARG);
    }
                  /* 逐字一致 ⇒ 别名 */
        CHECK(t->txn_begin != NULL);
    {
        stfs_txn_id_t tb = 0u;
        CHECK(t->txn_begin(STFS_HANDLE_INVALID, 0u, 0u, &tb) != STFS_OK);
        CHECK(t->txn_begin(STFS_HANDLE_INVALID, 0u, 0u, NULL) != STFS_OK);
    }
    CHECK(t->txn_commit_ex != NULL);
    /* --- E4：volume_format（双通道缺一 ⇒ 如实 NOT_SUPPORTED；坏参数 ⇒ 分类错误）---------- */
    {
        stfs_volume_format_options_t vfo;
        stfs_volume_format_result_t  vfr;
        CHECK(t->volume_format != NULL);
        vfo.struct_size = (uint32_t)sizeof(vfo);
        vfo.reserved0 = 0u;
        vfo.device = NULL;
        vfo.volume_sectors = 2048u;
        vfo.cluster_size = 0u;
        vfo.label_len = 0u;
        vfo.label = NULL;
        vfo.features = 0u;
        vfo.flags = 0u;
        vfo.device_desc = NULL;
        vfo.device_desc_size = 0u;
        vfo.ctx_storage = NULL;
        vfo.ctx_size = 0u;
        vfr.struct_size = (uint32_t)sizeof(vfr);
        CHECK(t->volume_format(&vfo, &vfr) == STFS_ERR_NOT_SUPPORTED);  /* 双通道缺一 */
        vfo.volume_sectors = 0u;
        CHECK(t->volume_format(&vfo, &vfr) == STFS_ERR_NOT_SUPPORTED);
        vfo.volume_sectors = 2048u;
        CHECK(t->volume_format(NULL, &vfr) == STFS_ERR_INVALID_ARG);
        CHECK(t->volume_format(&vfo, NULL) == STFS_ERR_INVALID_ARG);
        vfo.struct_size = 0u;
        CHECK(t->volume_format(&vfo, &vfr) == STFS_ERR_STRUCT_SIZE_INVALID);
    }

    /* --- E4：reclaim / compact / defrag（簇状态通道；未绑定 ⇒ 如实 NOT_SUPPORTED）--------- */
    {
        stfs_reclaim_options_t ropts;
        stfs_defrag_options_t  dopts;
        stfs_progress_t        prog;

        CHECK(t->reclaim != NULL && t->compact != NULL && t->defrag != NULL);

        ropts.struct_size          = (uint32_t)sizeof(ropts);
        ropts.waste_threshold      = 3000u;
        ropts.stale_days           = 180u;
        ropts.stale_use_threshold  = 2000u;
        ropts.wait                 = 1u;
        ropts.reserved0            = 0u;
        prog.struct_size           = (uint32_t)sizeof(prog);

        /* 坏句柄 ⇒ 40 的容量换算如实报错（不是"无事可做"） */
        CHECK(t->reclaim(STFS_HANDLE_INVALID, &ropts, &prog) != STFS_OK);
        CHECK(t->compact(STFS_HANDLE_INVALID, &ropts, &prog) != STFS_OK);
        CHECK(t->reclaim(STFS_HANDLE_INVALID, NULL, &prog) == STFS_ERR_INVALID_ARG);
        CHECK(t->reclaim(STFS_HANDLE_INVALID, &ropts, NULL) == STFS_ERR_INVALID_ARG);
        ropts.struct_size = 0u;
        CHECK(t->reclaim(STFS_HANDLE_INVALID, &ropts, &prog) == STFS_ERR_STRUCT_SIZE_INVALID);
        ropts.struct_size = (uint32_t)sizeof(ropts);
        ropts.waste_threshold = 20000u;   /* 万分比越界 */
        CHECK(t->reclaim(STFS_HANDLE_INVALID, &ropts, &prog) == STFS_ERR_INVALID_ARG);
        ropts.waste_threshold = 3000u;

        dopts.struct_size             = (uint32_t)sizeof(dopts);
        dopts.fragment_threshold      = 2000u;
        dopts.allow_large_file_move   = 0u;
        dopts.allow_kernel_file_move  = 0u;
        dopts.wait                    = 1u;
        dopts.reserved0               = 0u;
        CHECK(t->defrag(STFS_HANDLE_INVALID, &dopts, &prog) != STFS_OK);
        dopts.allow_kernel_file_move = 2u;   /* 只能是 0/1 */
        CHECK(t->defrag(STFS_HANDLE_INVALID, &dopts, &prog) == STFS_ERR_INVALID_ARG);
    }

    /* --- E4：checkpoint（行为有牙：未绑定日志上下文 / wait=0 / 坏参数都必须拒）---------- */
    {
        stfs_checkpoint_options_t copts;
        stfs_progress_t           prog;
        CHECK(t->checkpoint != NULL);
        copts.struct_size = (uint32_t)sizeof(copts);
        copts.scope       = (uint32_t)STFS_CHECKPOINT_TREE_TOP_DOWN;
        copts.force       = 0u;
        copts.wait        = 1u;
        prog.struct_size  = (uint32_t)sizeof(prog);
        /* 未绑定日志上下文（本用例不挂卷）⇒ 必须如实报 NOT_SUPPORTED，不假装"已检查点" */
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, &prog) == STFS_ERR_NOT_SUPPORTED);
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, NULL, &prog) == STFS_ERR_INVALID_ARG);
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, NULL) == STFS_ERR_INVALID_ARG);
        copts.scope = 99u;
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, &prog) == STFS_ERR_INVALID_ARG);
        copts.scope = (uint32_t)STFS_CHECKPOINT_ALL;
        copts.wait  = 0u;
        /* wait == 0（要求不阻塞）⇒ 本档同步推进，如实报 NOT_SUPPORTED（不发明异步引擎） */
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, &prog) == STFS_ERR_NOT_SUPPORTED);
        /* 出参 / 入参的 struct_size 必须校验（新变异 M5 的牙） */
        copts.wait = 1u;
        prog.struct_size = 0u;
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, &prog) == STFS_ERR_STRUCT_SIZE_INVALID);
        prog.struct_size = (uint32_t)sizeof(prog);
        copts.struct_size = 0u;
        CHECK(t->checkpoint(STFS_HANDLE_INVALID, &copts, &prog) == STFS_ERR_STRUCT_SIZE_INVALID);
        copts.struct_size = (uint32_t)sizeof(copts);
    }

        CHECK(t->txn_commit_ex((stfs_handle_t)0, 0u, 1u, NULL, NULL, NULL) != STFS_OK);
    }

    /* --- E2 补取证解锁：三条（1 别名 + 2 薄适配器）--------------------------------- */
    CHECK(t->volume_query == stfs_meta_volume_query);
    {
        const stfs_handle_t badk = (stfs_handle_t)0;
        stfs_subject_t sj;
        sj.kind = (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD;
        sj.a = 0u; sj.b = 0u;
        CHECK(t->volume_flush     != NULL);
        CHECK(t->subject_handover != NULL);
        CHECK(t->volume_flush(badk, 1u) != STFS_OK);
        CHECK(t->subject_handover(badk, &sj, &sj) != STFS_OK);
    }

    CHECK(t->bad_sector_report == stfs_meta_bad_sector_report);

    /* --- E2-B'：subject_* 四条（2 别名 + 2 薄适配器）---------------------------- */
    CHECK(t->subject_query   == stfs_meta_subject_query);

    /* --- E2：fs_check 与 40 的卷作用域实现**逐字一致** ⇒ 直接别名 ------------------ */
    CHECK(t->fs_check == stfs_meta_fs_check);

    CHECK(t->subject_gen_map == stfs_meta_subject_gen_map);
    {
        const stfs_handle_t bad2 = (stfs_handle_t)0;   /* 必须 NULL：卷句柄是指针 */
        stfs_subject_t s;
        s.kind = (uint32_t)STFS_SUBJECT_BAD_SECTOR_SHARD;
        s.a = 0u;
        s.b = 0u;
        CHECK(t->subject_freeze   != NULL);
        CHECK(t->subject_freeze(bad2, &s) != STFS_OK);
    }

    /* --- E1-2c：三个薄适配器 —— 用**行为**取证（适配层函数不能用"同一性"断言）----
     * 手法：拿**坏句柄**经适配器打到 40 的校验里，必须返回**非** `STFS_OK`。
     * 牙在哪：谁把适配器换成"直接 return STFS_OK"的 stub，这三条立刻红；
     * 同时它也证明"调用真的穿过了适配层到达 40"，而不是被本层吞掉。 */
    {
        /* 探针必须用 **NULL** 而不是任意魔数：包 40 的卷句柄**就是上下文指针**
         * （`stfs_meta_ctx_of()` 解引用并校验 `magic`）⇒ 传未对齐的假地址是 UB
         * （实测被 UBSan 抓：member access within misaligned address）。
         * NULL 会被 40 的校验**安全拒绝**，同样能证明"调用真的到达 40 且返回非 OK"。 */
        const stfs_handle_t bad = (stfs_handle_t)0;
        stfs_subvol_id_t   sid  = 0u;
        stfs_snapshot_id_t snap = 0u;
        CHECK(t->snapshot_create != NULL);
        CHECK(t->subvol_create   != NULL);
        CHECK(t->subvol_create(bad, "x", 0u, &sid) != STFS_OK);
        CHECK(t->snapshot_create(bad, "x", 0u, 0u, 0u, &snap) != STFS_OK);
    }
    /* --- 未装配成员：**显式为 NULL**（尚未接线；`volume_open` 需 ctx ⇒ E1-2c）-- */
    /* volume_open 已于 API v1.3.0 接线（见下方"上下文存储契约"断言）*/

    /* --- E6：内核子表（`stfs_kernel_v1_t`，27 个成员；v1.21.0 追加 `smart_poll`）---
     * 判据三层，缺一层就"看起来接了"：
     *   ① 生产者可用：`kernel(&tbl)` 返回 OK，且头部四个字段自填正确；
     *   ② **27 个成员逐个非 NULL**（少一个，drv-win 那条路径就在运行期空指针崩）；
     *   ③ 5 个真别名断言**同一性**（不是"非 NULL 就算数"）：谁把它指向自造 stub 立刻红。
     * 再加一组**行为**取证（适配器不能用同一性断言）：拿坏入参经适配器打到包根实现，
     * 必须返回该实现自己的码 —— 证明"调用真的穿过了适配层"。
     */
    {
        stfs_kernel_v1_t ktbl;
        uint32_t kbad = 0u;
        stfs_kernel_st_geometry_t kgeo;

        CHECK(t->kernel != NULL);
        ktbl.struct_size = 0u;                 /* 让生产者自己填，并验证它真的填了 */
        ktbl.abi_major = 0u;
        ktbl.abi_minor = 0u;
        ktbl.reserved0 = 1u;
        CHECK(t->kernel(&ktbl) == STFS_OK);
        CHECK(ktbl.struct_size == (uint32_t)sizeof(stfs_kernel_v1_t));
        CHECK(ktbl.abi_major == (uint32_t)STFS_ABI_MAJOR);
        CHECK(ktbl.abi_minor == (uint32_t)STFS_ABI_MINOR);
        CHECK(ktbl.reserved0 == 0u);
        /* 契约侧的静态断言（`stfs.h` §13b）：表必须是 **232** 字节（224 + v1.21.0 的
         * `smart_poll`）—— 少一个成员它会红。 */
        CHECK(sizeof(stfs_kernel_v1_t) == 328u);   /* v1.25.0：320 + 几何登记（39 成员） */

        /* ① 句柄槽 4（适配器：槽在契约侧是不透明 `void *`） */
        CHECK(ktbl.slots_attach != NULL);
        CHECK(ktbl.slot_of      != NULL);
        CHECK(ktbl.slot_alloc   != NULL);
        CHECK(ktbl.slot_free    != NULL);
        /* ② 5 个**真别名**：断言同一性 */
        CHECK(ktbl.name_fold_eq  == stfs_meta_name_fold_eq);
        CHECK(ktbl.cluster_is_bad == stfs_st_cluster_is_bad);
        CHECK(ktbl.journal_ctx_bytes     == stfs_journal_ctx_bytes);
        CHECK(ktbl.journal_close_ex      == stfs_journal_close_ex);
        CHECK(ktbl.journal_head_write_ex == stfs_journal_head_write_ex);
        /* ③ 分配器 11（适配器） */
        CHECK(ktbl.blk_alloc_ctx_bytes   != NULL);
        CHECK(ktbl.blk_alloc_init        != NULL);
        CHECK(ktbl.blk_alloc_note_extent != NULL);
        CHECK(ktbl.blk_alloc_seal        != NULL);
        CHECK(ktbl.blk_alloc_reserve     != NULL);
        CHECK(ktbl.blk_alloc_release     != NULL);
        CHECK(ktbl.blk_alloc_states      != NULL);
        CHECK(ktbl.blk_alloc_space       != NULL);
        CHECK(ktbl.blk_alloc_diag        != NULL);
        CHECK(ktbl.blk_alloc_hold        != NULL);
        CHECK(ktbl.blk_alloc_unhold      != NULL);
        /* ④ 存储几何 / ⑤ 路径解析 */
        CHECK(ktbl.geometry_default != NULL);
        CHECK(ktbl.path_resolve     != NULL);
        /* ⑥ 日志 7（3 别名已在上面的同一性断言里，其余 4 条适配器） */
        CHECK(ktbl.journal_head_init         != NULL);
        CHECK(ktbl.journal_open_ex           != NULL);
        CHECK(ktbl.journal_head_read_ex      != NULL);
        CHECK(ktbl.journal_attach_storage_ex != NULL);
        /* ⑦ S.M.A.R.T. 周期采样（v1.21.0） */
        CHECK(ktbl.smart_poll != NULL);
        /* ⑨ v1.22.0：让「驱动零包内头」可达的 4 个（签名里不得出现包内类型） */
        CHECK(ktbl.crc32c           != NULL);
        CHECK(ktbl.volume_state     != NULL);
        CHECK(ktbl.volume_set_flags != NULL);
        CHECK(ktbl.ledger_parse     != NULL);

        /* ⑩ v1.23.0：清包内 include 的 6 个。**每条都要有负对照**，
         * 否则"接了线"与"永远返回 OK 的桩"在这一层分不出来。 */
        CHECK(ktbl.volume_attach_storage   != NULL);
        CHECK(ktbl.slots_bytes             != NULL);
        CHECK(ktbl.meta_mem_plan           != NULL);
        CHECK(ktbl.consts                  != NULL);
        CHECK(ktbl.blk_alloc_scratch_bytes != NULL);
        CHECK(ktbl.journal_scratch_bytes   != NULL);

        /* ⑩-2 slots_bytes：尺寸的推导点在 40（`sizeof` 在那里求），这里只核"可复算"。 */
        CHECK(ktbl.slots_bytes(0u) == 0u);
        CHECK(ktbl.slots_bytes(1u) == (uint64_t)sizeof(stfs_meta_handle_slot_t));
        CHECK(ktbl.slots_bytes(1024u) ==
              (uint64_t)1024u * (uint64_t)sizeof(stfs_meta_handle_slot_t));

        /* ⑩-3 meta_mem_plan：两个字节数必须等于 40 的**带参宏**（不是等于某个数字）。 */
        {
            stfs_kernel_meta_mem_sizes_t msz;
            (void)memset(&msz, 0, sizeof(msz));
            msz.struct_size = (uint32_t)sizeof(msz);
            CHECK(ktbl.meta_mem_plan(4096u, &msz) == STFS_OK);
            CHECK(msz.stage_bytes ==
                  (uint32_t)STFS_META_STAGE_BYTES(4096u - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES));
            CHECK(msz.obj_scratch_bytes ==
                  (uint32_t)STFS_META_OBJ_SCRATCH_BYTES(4096u - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES));
            /* 负对照①：簇大小 <= 簇头 ⇒ 没有载荷可算，必须拒（不返回 0 字节假装成功） */
            CHECK(ktbl.meta_mem_plan((uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES, &msz) == STFS_ERR_INVALID_ARG);
            /* 负对照②：out 的 struct_size 不符 ⇒ 拒（不按错的布局写） */
            msz.struct_size = (uint32_t)sizeof(msz) - 4u;
            CHECK(ktbl.meta_mem_plan(4096u, &msz) == STFS_ERR_INVALID_ARG);
            CHECK(ktbl.meta_mem_plan(4096u, NULL) == STFS_ERR_INVALID_ARG);
            /*
             * 负对照③（维护者 2026-11-20，审计发现）：**超大簇会回绕**。
             *   两个尺寸宏是 u32 算术，无上界时：
             *     payload = 13,421,568（cs = 13,421,576）⇒ 640·payload + 131072 = 2^33 ⇒ stage 回绕成 0；
             *     payload = 33,554,432（cs = 33,554,440）⇒ 128·payload = 2^32         ⇒ obj_sratch 回绕成 0。
             *   ⇒ 必须**拒绝**，绝不返回小值/0（0 会让驱动 fail-closed，把库的缺陷伪装成“驱动挂载失败”）。
             *   边界用宏算，不写死数字（否则又是一份会漂的常量）。
             */
            {
                uint32_t pl_max_stage =
                    (uint32_t)((UINT32_MAX - (uint32_t)STFS_META_WORK_BYTES) /
                               (uint32_t)STFS_META_STAGE_CLUSTERS);
                uint32_t cs_just_over =
                    pl_max_stage + 1u + (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES;

                (void)memset(&msz, 0, sizeof(msz));
                msz.struct_size = (uint32_t)sizeof(msz);
                CHECK(ktbl.meta_mem_plan(cs_just_over, &msz) == STFS_ERR_INVALID_ARG);
                /* 审计里算出的那个“恰好回绕成 0”的输入也必须被拒 */
                (void)memset(&msz, 0, sizeof(msz));
                msz.struct_size = (uint32_t)sizeof(msz);
                CHECK(ktbl.meta_mem_plan(13421576u, &msz) == STFS_ERR_INVALID_ARG);
                /* 正对照：最大合法簇（64 KiB）必须成功，且与宏对拍 */
                (void)memset(&msz, 0, sizeof(msz));
                msz.struct_size = (uint32_t)sizeof(msz);
                CHECK(ktbl.meta_mem_plan(65536u, &msz) == STFS_OK);
                CHECK(msz.stage_bytes > 0u);
                CHECK(msz.stage_bytes == (uint32_t)STFS_META_STAGE_BYTES(
                                              65536u - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES));
                CHECK(msz.obj_scratch_bytes > 0u);
                CHECK(msz.obj_scratch_bytes == (uint32_t)STFS_META_OBJ_SCRATCH_BYTES(
                                                    65536u - (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES));
            }
        }

        /* ⑩-4 consts：**逐字段对拍各包宏** —— 这就是"05 不许写第二份常量"的机械判据。
         * 断言右侧一律是**包根头的宏**，不是字面量：谁在适配器里写死一个数，这里就红。 */
        {
            stfs_kernel_consts_t kc;
            (void)memset(&kc, 0, sizeof(kc));
            kc.struct_size = (uint32_t)sizeof(kc);
            CHECK(ktbl.consts(&kc) == STFS_OK);
            CHECK(kc.st_open_read_only == (uint32_t)STFS_ST_OPEN_READ_ONLY);
            CHECK(kc.st_bitmap_cache_slots == (uint32_t)STFS_ST_BITMAP_CACHE_SLOTS);
            CHECK(kc.storage_default_cluster_size == (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE);
            CHECK(kc.storage_cluster_head_bytes == (uint32_t)STFS_STORAGE_CLUSTER_HEAD_BYTES);
            /* ★ 2026-11-20：**不再与宏比**（那是恒真式：填表用的就是同一个 #define）。
             * 改成与 30 的**盘上记录结构尺寸**比 —— 这样"有人改了宏没改结构"（30 的静态
             * 断言也会抓）与"有人改了结构没改宏"两条都能在这里被看见。
             * 真正的强制绑定在**运行期**：30 的 `stfs_st_open` 用这个跨步校验调用方的
             * `cache_bytes`（不足 ⇒ `BUFFER_TOO_SMALL`），所以"表值 ≠ 30 跨步"第一次挂载就拒。 */
            CHECK(kc.storage_bitmap_shard_record_bytes ==
                  (uint32_t)sizeof(stfs_storage_bitmap_shard_t));
            CHECK(kc.meta_slot_dir == (uint32_t)STFS_META_SLOT_DIR);
            CHECK(kc.journal_scratch_head_off == (uint32_t)STFS_JOURNAL_SCRATCH_HEAD_OFF);
            CHECK(kc.journal_layer_top == (uint32_t)STFS_JOURNAL_LAYER_TOP);
            CHECK(kc.safepath_io_timeout_ms == (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS);
            CHECK(kc.safepath_max_depth == (uint32_t)STFS_SAFEPATH_MAX_DEPTH);
            CHECK(kc.sp_device_magic == (uint32_t)STFS_SP_DEVICE_MAGIC);
            CHECK(kc.blk_alloc_purpose_reclaim == (uint32_t)STFS_BLK_ALLOC_PURPOSE_RECLAIM);
            CHECK(kc.blk_alloc_purpose_normal == (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL);
            CHECK(kc.blk_alloc_purpose_emergency == (uint32_t)STFS_BLK_ALLOC_PURPOSE_EMERGENCY);
            CHECK(kc.blk_alloc_flag_allow_unknown_bad ==
                  (uint32_t)STFS_BLK_ALLOC_FLAG_ALLOW_UNKNOWN_BAD);
            /* 负对照：struct_size 不符 ⇒ 拒（不许按旧布局写） */
            kc.struct_size = (uint32_t)sizeof(kc) - 4u;
            CHECK(ktbl.consts(&kc) == STFS_ERR_INVALID_ARG);
            CHECK(ktbl.consts(NULL) == STFS_ERR_INVALID_ARG);
        }

        /* ⑩-5/⑩-6 两个公式：**只转调包宏**，故"与宏相等"就是全部判据
         * （能相等说明没有第二份推导；不等说明它自己算了一遍）。 */
        CHECK(ktbl.blk_alloc_scratch_bytes(0u)  == (uint64_t)STFS_BLK_ALLOC_SCRATCH_BYTES(0u));
        CHECK(ktbl.blk_alloc_scratch_bytes(1u)  == (uint64_t)STFS_BLK_ALLOC_SCRATCH_BYTES(1u));
        CHECK(ktbl.blk_alloc_scratch_bytes(5u)  == (uint64_t)STFS_BLK_ALLOC_SCRATCH_BYTES(5u));
        CHECK(ktbl.blk_alloc_scratch_bytes(5u)  == 2u);   /* 与 70 自带的锁值同口径 */
        CHECK(ktbl.journal_scratch_bytes(4088u) == (uint32_t)STFS_JOURNAL_SCRATCH_BYTES(4088u));
        CHECK(ktbl.journal_scratch_bytes(0u)    == (uint32_t)STFS_JOURNAL_SCRATCH_BYTES(0u));

        /* ⑩-1 volume_attach_storage：展开结果必须与"驱动手写 ctx"逐字段一致。
         * 这里只核**可判的几个**（device/flags/cluster_size/io_timeout/max_depth +
         * 三个 struct_size 自填）；逐字段的权威仍是 test_kernel_types.c 的映射函数。 */
        {
            stfs_meta_context_t mctx2;
            stfs_meta_context_t before;
            stfs_kernel_st_config_t scfg;

            (void)memset(&mctx2, 0, sizeof(mctx2));
            (void)memset(&scfg, 0, sizeof(scfg));
            scfg.struct_size   = (uint32_t)sizeof(scfg);
            scfg.device        = (stfs_handle_t)0x1234u;
            scfg.flags         = (uint32_t)STFS_ST_OPEN_READ_ONLY;
            scfg.cluster_size  = (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE;
            scfg.io_timeout_ms = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
            scfg.max_depth     = (uint32_t)STFS_SAFEPATH_MAX_DEPTH;
            CHECK(ktbl.volume_attach_storage(&mctx2, &scfg) == STFS_OK);
            CHECK(mctx2.storage.struct_size == (uint32_t)sizeof(stfs_st_context_t));
            CHECK(mctx2.storage.safe.device == (stfs_handle_t)0x1234u);
            CHECK(mctx2.storage.flags == (uint32_t)STFS_ST_OPEN_READ_ONLY);
            CHECK(mctx2.storage.safe.cluster_size == (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE);
            CHECK(mctx2.storage.safe.io_timeout_ms == (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS);
            CHECK(mctx2.storage.safe.max_depth == (uint32_t)STFS_SAFEPATH_MAX_DEPTH);
            /* 负对照①：cfg 的 struct_size 不符 ⇒ 拒，且**一个字节都不写** */
            {
                (void)memcpy(&before, &mctx2, sizeof(before));
                scfg.struct_size = (uint32_t)sizeof(scfg) - 4u;
                CHECK(ktbl.volume_attach_storage(&mctx2, &scfg) == STFS_ERR_STRUCT_SIZE_INVALID);
                CHECK(memcmp(&before, &mctx2, sizeof(before)) == 0);
                scfg.struct_size = (uint32_t)sizeof(scfg);
            }
            /* 负对照②：ctx / cfg 为 NULL ⇒ INVALID_ARG（不崩） */
            CHECK(ktbl.volume_attach_storage(NULL, &scfg) == STFS_ERR_INVALID_ARG);
            CHECK(ktbl.volume_attach_storage(&mctx2, NULL) == STFS_ERR_INVALID_ARG);
        }
        /* ⑩-P0（2026-11-13）：`volume_open` 的 **ctx_size 门槛**。
         *
         * 起因：驱动一直传 `opts.ctx_size = sizeof(stfs_meta_context_t)`，而本层要求
         * `>= EA_MAIN_BYTES = sizeof(40 上下文) + sizeof(宿主通道适配器)` ⇒ **恒小至少 16 B**
         * ⇒ `volume_open` 必返 `INVALID_ARG` ⇒ 驱动把它映射成"盘不认识"。
         * 切片测试用 mock 表，所以 70 项全绿也照不出这条 —— 这就是"判据没盖到"。
         * 下面的三条把它钉死：**门槛是"大于上下文尺寸"这个事实**，不是某个具体数字。 */
        CHECK(stfs_ea_main_bytes() > (uint32_t)sizeof(stfs_meta_context_t));
        {
            stfs_volume_open_options_t vo;
            stfs_volume_info_t vinf;
            stfs_handle_t vh = STFS_HANDLE_INVALID;
            stfs_meta_context_t small_ctx;
            stfs_meta_context_t small_before;

            (void)memset(&vo, 0, sizeof(vo));
            (void)memset(&vinf, 0, sizeof(vinf));
            (void)memset(&small_ctx, 0, sizeof(small_ctx));
            (void)memcpy(&small_before, &small_ctx, sizeof(small_before));
            stfs_host_alloc_fns_t haf;

            vo.struct_size = (uint32_t)sizeof(vo);
            vo.ctx_storage = (void *)&small_ctx;
            /* 负对照①：**恰好**只有 40 上下文的尺寸（= 驱动改前的行为）⇒ 必须拒 */
            vo.ctx_size = (uint32_t)sizeof(small_ctx);
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_INVALID_ARG);
            /* 而且**一个字节都不写**（fail-closed：不许把半装好的上下文留在调用方内存里） */
            CHECK(memcmp(&small_before, &small_ctx, sizeof(small_ctx)) == 0);
            /* ⚠️ 诚实边界（我自己实测过，别把它写成"判别性判据"）：
             * 把第一道门槛从 `EA_MAIN_BYTES` 改成 `sizeof(stfs_meta_context_t)`，
             * 下面这几条**仍然全绿** —— 因为 `stfs_ea_host_alloc_install` 里有一道**同阈值**的
             * 检查，它在写任何字段**之前**就返回 `INVALID_ARG`。
             * 两道门槛是**冗余**的（第一道只让错误码指向更准的位置），所以这里**不可能**
             * 用"写没写 host 字段"把第一道单独判出来。能判的事实只有三件：
             *   ① 需要的尺寸**大于** 40 上下文尺寸（驱动改前的 `sizeof(d->mctx)` 一定不够）；
             *   ② 给 `sizeof(d->mctx)` 这种尺寸 ⇒ **挂载失败**（不是"看起来成功"）；
             *   ③ 给够尺寸 ⇒ host 通道**真的被装上**（证明这个门槛可满足，不是永远拒绝）。 */
            (void)memset(&haf, 0, sizeof(haf));
            haf.struct_size   = (uint32_t)sizeof(haf);
            haf.alloc_clusters = ta_alloc_clusters;
            haf.free_clusters  = ta_free_clusters;
            vo.host_alloc = &haf;
            CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(ta_ctx_buf.raw));
            /* ③ 尺寸够（EA_MAIN_BYTES）⇒ install 真的写了 host 通道（门槛可满足） */
            {
                stfs_meta_context_t *bc = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
                (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
                vo.ctx_storage = (void *)bc;
                vo.ctx_size = stfs_ea_main_bytes();
                (void)stfs_ea_table()->volume_open(&vo, &vh, &vinf);   /* rc 由 40 决定，这里不看 */
                CHECK(bc->host.struct_size == (uint32_t)sizeof(stfs_meta_host_fns_t));
                CHECK(bc->host.alloc_clusters != NULL);
            }
            /* ② 尺寸差 1 字节 ⇒ 拒绝且**一个字节都不写**（同一份 host_alloc；见上面"诚实边界"） */
            {
                stfs_meta_context_t *bc = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
                (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
                vo.ctx_storage = (void *)bc;
                vo.ctx_size = stfs_ea_main_bytes() - 1u;
                CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_INVALID_ARG);
                CHECK(bc->host.struct_size == 0u);
                CHECK(bc->host.alloc_clusters == NULL);
            }
            vo.host_alloc = NULL;
            /* 负对照②：比门槛少 1 字节 ⇒ 拒 */
            vo.ctx_size = stfs_ea_main_bytes() - 1u;
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_INVALID_ARG);
            /* 负对照③：没给存储 ⇒ 拒（不猜、不自己分配） */
            vo.ctx_storage = NULL;
            vo.ctx_size = stfs_ea_main_bytes();
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_INVALID_ARG);
            CHECK(vh == STFS_HANDLE_INVALID);   /* 失败不写句柄 */
        }
        /* REV:2026-12-02-1 建表位**按请求置/清**（回归：粘性位把"只读回退"变成"仍然建表"）。
         *
         * 现场形状：驱动「可写首开」带 STFS_MOUNT_INIT_TABLES → 失败 → 它退回"只读"重开
         * （opts.flags = 0）→ 但本层原来只 `|=` 不清位，位留在**同一块 ctx** 上 ⇒ 40 的建表
         * 闸门照旧触发 ⇒ 同一条失败原样重演 ⇒ **整卷挂不上**（dir 报"不包含可识别的文件系统"）。
         * 这里用**同一块 ctx 连续两次 open** 复现那个形状：第二次必须看到位已被清掉。
         * 不依赖挂载成功：位映射发生在调 40 之前，40 的 rc 由夹具（无设备）决定，这里不看。 */
        {
            stfs_meta_context_t *bc = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
            stfs_volume_open_options_t v2;
            stfs_volume_info_t vi2;
            stfs_handle_t vh2 = STFS_HANDLE_INVALID;

            (void)memset(&v2, 0, sizeof(v2));
            (void)memset(&vi2, 0, sizeof(vi2));
            v2.struct_size = (uint32_t)sizeof(v2);
            v2.ctx_storage = (void *)bc;
            v2.ctx_size = stfs_ea_main_bytes();
            /* ① 请求建表 ⇒ 位必须置上（否则"可写首开"根本不建表） */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            v2.flags = (uint64_t)STFS_MOUNT_INIT_TABLES;
            (void)stfs_ea_table()->volume_open(&v2, &vh2, &vi2);
            CHECK((bc->flags & (uint32_t)STFS_META_OPEN_INIT_TABLES) != 0u);
            /* ② 同一块 ctx 再以"不建表"打开 ⇒ 位必须被清掉（旧代码：位留着 ⇒ 回退仍在建表） */
            v2.flags = 0ull;
            (void)stfs_ea_table()->volume_open(&v2, &vh2, &vi2);
            CHECK((bc->flags & (uint32_t)STFS_META_OPEN_INIT_TABLES) == 0u);
            /* ③ 只读 + 建表 = 自相矛盾 ⇒ 拒，且**不改**位（失败不半改上下文） */
            v2.flags = (uint64_t)STFS_MOUNT_INIT_TABLES | (uint64_t)STFS_MOUNT_READ_ONLY;
            CHECK(stfs_ea_table()->volume_open(&v2, &vh2, &vi2) == STFS_ERR_INVALID_ARG);
            CHECK((bc->flags & (uint32_t)STFS_META_OPEN_INIT_TABLES) == 0u);
        }

        /* ⑧ 主表 A 类接线（2026-11-12）：flush_ex / dir_remove_subject
         *   取证面放在本包（适配器是本包的），所以 api-coverage 的 owner 也写 05。 */
        CHECK(stfs_ea_table()->flush_ex           != NULL);
        CHECK(stfs_ea_table()->dir_remove_subject != NULL);
        CHECK(stfs_ea_table()->discard            != NULL);
        CHECK(stfs_ea_table()->volume_identify    != NULL);
        if (stfs_ea_table()->volume_identify != NULL) {
            stfs_volume_identity_t vid;
            stfs_sp_device_t dev;
            (void)memset(&vid, 0, sizeof(vid));
            (void)memset(&dev, 0, sizeof(dev));
            /* device_desc == NULL / 太小 / out == NULL ⇒ INVALID_ARG（不猜） */
            CHECK(stfs_ea_table()->volume_identify(NULL, (uint32_t)sizeof(dev), 0u, &vid) == STFS_ERR_INVALID_ARG);
            CHECK(stfs_ea_table()->volume_identify(&dev, 4u, 0u, &vid) == STFS_ERR_INVALID_ARG);
            CHECK(stfs_ea_table()->volume_identify(&dev, (uint32_t)sizeof(dev), 0u, NULL) == STFS_ERR_INVALID_ARG);
            /* 没有读后端 ⇒ INVALID_ARG（什么也判不了，不猜） */
            CHECK(stfs_ea_table()->volume_identify(&dev, (uint32_t)sizeof(dev), 0u, &vid) == STFS_ERR_INVALID_ARG);
        }
        if (stfs_ea_table()->discard != NULL) {
            stfs_discard_result_t dr;
            stfs_discard_options_t dopts;
            (void)memset(&dr, 0, sizeof(dr));
            (void)memset(&dopts, 0, sizeof(dopts));
            dr.struct_size = (uint32_t)sizeof(dr);
            /* opts == NULL / out == NULL / ranges == NULL / range_count == 0 ⇒ INVALID_ARG */
            CHECK(stfs_ea_table()->discard(STFS_HANDLE_INVALID, NULL, &dr) == STFS_ERR_INVALID_ARG);
            CHECK(stfs_ea_table()->discard(STFS_HANDLE_INVALID, &dopts, NULL) == STFS_ERR_INVALID_ARG);
            /* struct_size 不符 ⇒ fail-closed（不按错的布局写） */
            dr.struct_size = (uint32_t)sizeof(dr) - 1u;
            dopts.struct_size = (uint32_t)sizeof(dopts);
            dopts.range_count = 1u;
            CHECK(stfs_ea_table()->discard(STFS_HANDLE_INVALID, &dopts, &dr) == STFS_ERR_INVALID_ARG);
        }
        if (stfs_ea_table()->flush_ex != NULL) {
            stfs_flush_result_t fr;
            /* struct_size 不符 ⇒ fail-closed（不许按错的布局写） */
            fr.struct_size = (uint32_t)sizeof(fr) - 1u;
            CHECK(stfs_ea_table()->flush_ex(STFS_HANDLE_INVALID, 1u, &fr) == STFS_ERR_INVALID_ARG);
            /* out == NULL ⇒ INVALID_ARG（不崩） */
            CHECK(stfs_ea_table()->flush_ex(STFS_HANDLE_INVALID, 1u, NULL) == STFS_ERR_INVALID_ARG);
        }
        if (stfs_ea_table()->dir_remove_subject != NULL) {
            stfs_subject_t subj;
            (void)memset(&subj, 0, sizeof(subj));
            /* flags 保留必须为 0：非 0 ⇒ INVALID_ARG（不猜语义） */
            CHECK(stfs_ea_table()->dir_remove_subject(STFS_HANDLE_INVALID, &subj, 1u) == STFS_ERR_INVALID_ARG);
        }
        /* ⑨ alloc_walk（2026-11-12）：40 的「角色 → API 簇状态」逐值映射 + 回调自持分页。
         *   取证面放在本包（适配器是本包的），api-coverage 的 owner 也写 05。
         *   负对照**全走 fail-closed 分支**：数组/布局/句柄任一不对都必须在**碰 40 之前**
         *   拒绝 —— 谁把守卫删掉，下面任一条立刻红。 */
        CHECK(stfs_ea_table()->alloc_walk != NULL);
        if (stfs_ea_table()->alloc_walk != NULL) {
            stfs_alloc_walk_result_t wr;
            stfs_alloc_walk_options_t wopts;
            stfs_alloc_entry_t arr[2];
            (void)memset(&wr, 0, sizeof(wr));
            (void)memset(&wopts, 0, sizeof(wopts));
            (void)memset(arr, 0, sizeof(arr));
            wr.struct_size = (uint32_t)sizeof(wr);
            wopts.entry_size  = (uint32_t)sizeof(stfs_alloc_entry_t);
            wopts.max_entries = 2u;
            wopts.entries     = arr;
            /* opts == NULL / out == NULL ⇒ INVALID_ARG */
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, NULL, &wr) == STFS_ERR_INVALID_ARG);
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, NULL) == STFS_ERR_INVALID_ARG);
            /* out->struct_size 不符 ⇒ fail-closed（不按错的布局写） */
            wr.struct_size = (uint32_t)sizeof(wr) - 1u;
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_ARG);
            wr.struct_size = (uint32_t)sizeof(wr);
            /* entry_size 不符 ⇒ 绝不按自己的布局写调用方内存（同尺寸≠同布局的牙） */
            wopts.entry_size = 32u;
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_ARG);
            wopts.entry_size = (uint32_t)sizeof(stfs_alloc_entry_t);
            /* max_entries == 0 / entries == NULL ⇒ INVALID_ARG */
            wopts.max_entries = 0u;
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_ARG);
            wopts.max_entries = 2u;
            wopts.entries = NULL;
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_ARG);
            wopts.entries = arr;
            /* flags 只定义 bit0（只发非空闲）：其余位 ⇒ INVALID_ARG（不猜语义） */
            wopts.flags = 2u;
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_ARG);
            wopts.flags = 0u;
            /* 参数全对 + 句柄无效 ⇒ INVALID_HANDLE：证明守卫之后**真的**走到 40（不是本地 return OK） */
            CHECK(stfs_ea_table()->alloc_walk(STFS_HANDLE_INVALID, &wopts, &wr) == STFS_ERR_INVALID_HANDLE);
        }


        /* --- 行为取证（**每一段都先判非 NULL 再调用**）-------------------------
         * 为什么要 if：负对照把某个成员置 NULL 时，判据应当以**一行 FAIL** 收场
         * （RUN_EXIT=1），而不是"调用空指针崩在 printf 之前"—— 后者 exit 139，
         * 崩溃点掩盖了失败原因，读日志的人只能猜。**先断言、后调用**是这里的纪律。 */

        /* ① 折叠比较走的是**真实现**（1 = 相同）：换成恒 0 的 stub，第一条立刻红。 */
        if (ktbl.name_fold_eq != NULL) {
            CHECK(ktbl.name_fold_eq("Abc.TXT", "abc.txt") == 1u);
            CHECK(ktbl.name_fold_eq("abc", "abd") == 0u);
        }
        /* ② 坏簇查询 —— 坏句柄必须被 30 拒（不是"返回 0 = 不坏"）。
         * 这条正是契约注释强调的那个坑：0 **不等于**"这一簇是好的"。 */
        if (ktbl.cluster_is_bad != NULL) {
            CHECK(ktbl.cluster_is_bad(STFS_HANDLE_INVALID, 0u, &kbad) != STFS_OK);
        }
        /* ③ 分配器上下文字节数（真算，不是恒 0）：70 的口径是 NULL 与合法选项返回
         * **同一个**尺寸，且为 8 的倍数。 */
        if (ktbl.blk_alloc_ctx_bytes != NULL) {
            CHECK(ktbl.blk_alloc_ctx_bytes(NULL) > 0ull);
            CHECK((ktbl.blk_alloc_ctx_bytes(NULL) % 8ull) == 0ull);
        }
        /* ④ 默认几何 —— 分区过小必须拒；合法分区必须真算出来。出参是**内核侧结构**
         * （布局镜像），故这同时证明"整块按位交出"没把字段写歪。 */
        if (ktbl.geometry_default != NULL) {
            CHECK(ktbl.geometry_default(0ull, 0u, &kgeo) == STFS_ERR_INVALID_ARG);
            CHECK(ktbl.geometry_default(33554432ull, 4096u, &kgeo) == STFS_OK);
            CHECK(kgeo.segment_count >= 1u);
            CHECK(kgeo.cluster_size == 4096u);
        }
        /* ④b S.M.A.R.T. 采样：**无效句柄必须被 30 拒**（证明真穿到 30，不是空壳）。
         * 反面口径：无 S.M.A.R.T. 的宿主**不报错**（返回 OK + `smart_available == 0`），
         * 所以这条只能用"坏句柄"取证，不能用"没传感器"取证。 */
        if (ktbl.smart_poll != NULL) {
            stfs_device_health_t dh;
            memset(&dh, 0, sizeof dh);
            dh.struct_size = (uint32_t)sizeof(dh);
            CHECK(ktbl.smart_poll(STFS_HANDLE_INVALID, &dh) != STFS_OK);
        }
        /* ⑤ 存储配置展开的**两道闸门**（本表唯一真展开）：空配置 / struct_size 不符
         * ⇒ 必须拒。入参都是空/零，能返回 `STRUCT_SIZE_INVALID` 就说明是**适配器自己**
         * 拒的（不是 50 判 jctx 拒的）。 */
        if (ktbl.journal_attach_storage_ex != NULL) {
            stfs_kernel_st_config_t kcfg;   /* 只为取地址；内容不用（两条都会被拒） */
            CHECK(ktbl.journal_attach_storage_ex(NULL, 0u, NULL) == STFS_ERR_INVALID_ARG);
            kcfg.struct_size = (uint32_t)sizeof(stfs_kernel_st_config_t) + 4u;
            CHECK(ktbl.journal_attach_storage_ex(NULL, 0u, &kcfg)
                  == STFS_ERR_STRUCT_SIZE_INVALID);
        }
    }

    /* --- 空闲向下渗透桥（2026-11-13）：40 的调度器 ↔ 50 的留痕面 ---------------
     * 这一段的判据是**入口自身**的三件事（不伪造"跑通一轮"）：
     *   ① 未装配的入参必须在**到达 40 之前**就被拒（填错 ≠ 没接线）；
     *   ② 40 的错误码**原样上浮**（拿无效卷句柄试：40 回 INVALID_HANDLE ⇒ 本层不许吞成 OK）；
     *   ③ 出参真的被本层写过（struct_size 置好）⇒ 证明调用穿到了本层而不是空壳。
     * ⚠️ 诚实边界：真正"跑通一轮调度（pending_before/after、batch_id 前进）"需要**已挂载且
     *    有待渗透子树**的卷；本包测试还没有可挂载卷的夹具（volume_open 的用例只到"上下文装配"
     *    这一层，见上）。这条缺口**如实登记**，不用假用例糊过去。 */
    {
        stfs_ea_penetrate_bridge_t pb;
        stfs_meta_tree_schedule_result_t sr;

        (void)memset(&pb, 0, sizeof(pb));
        (void)memset(&sr, 0, sizeof(sr));
        CHECK(stfs_ea_penetrate_step(STFS_HANDLE_INVALID, 16u, NULL, &sr) ==
              STFS_ERR_INVALID_HANDLE);          /* 40 的码原样上浮（不吞） */
        /* ★ 判据纪律（FREEZE.md §4.1）：**失败时出参留不留半份，要单独断言**。
         * 40 在卷句柄无效时**返回前不写出参**（`40/dir.c:3305-3307`）⇒ 本层若把未初始化的
         * 内部结构整份拷出来，调用方拿到的是栈垃圾。这两条就是抓它的（"返回值对不对"那条一直
         * 是对的、抓不到）：① 出参被本层写过（struct_size 置好）；② 结论字段仍是干净初值。 */
        CHECK(sr.struct_size == (uint32_t)sizeof(sr));   /* 出参被本层写过 */
        CHECK(sr.pending_before == 0u && sr.batch_id == 0u);  /* 失败不留半份结论 */

        CHECK(stfs_ea_penetrate_step(STFS_HANDLE_INVALID, 16u, &pb, NULL) ==
              STFS_ERR_INVALID_ARG);

        pb.struct_size = (uint32_t)sizeof(pb);
        pb.reserved0 = 1u;
        CHECK(stfs_ea_penetrate_step(STFS_HANDLE_INVALID, 16u, &pb, &sr) ==
              STFS_ERR_INVALID_ARG);             /* 填错 ≠ 没接线 */
        pb.reserved0 = 0u;
        pb.struct_size = (uint32_t)sizeof(pb) - 1u;
        CHECK(stfs_ea_penetrate_step(STFS_HANDLE_INVALID, 16u, &pb, &sr) ==
              STFS_ERR_INVALID_ARG);
    }

    /* --- E5 切片 1（审计 C-44）：**生产取表者 + 使用者** --------------------------
     * 与上面"装配点"用例的分界：上面验"表挂满了"（`stfs_ea_table()` 直接取），
     * 这里验"**有人按生产入口取表并真的用**"（`stfs_ea_host_open/serve`），
     * 且信封里的调用必须**穿到核心实现**（无效句柄 ⇒ 40 的 INVALID_HANDLE）。 */
    {
        int h_checks = 0;
        int h_fails = 0;
        stfs_run_host_tests(&h_checks, &h_fails);
        e5_checks = h_checks;
        g_fails += h_fails;
    }

    /* --- B10：脚印落地面桥（70 的 sink 契约 → 50 的载荷链接）--------------------
     * 与上面同一手法：**调用真的穿到 50**（拿未打开的日志上下文去 append，50 必须拒绝，
     * 桥必须如实报 SINK 并留原始码）⇒ 谁把桥写成 "return OK" 的 stub，这条立刻红。 */
    {
        int fp_checks = 0;
        int fp_fails = 0;

        stfs_run_footprint_sink_tests(&fp_checks, &fp_fails);
        g_fails += fp_fails;
        if (fp_fails == 0) {
            printf("OK  B10 脚印落地面桥（05）：编码/解码无损 + 零槽不落 + 调用真的穿到 50，"
                   "用例 %d 项全过\n", fp_checks);
        }
    }

    /* --- B10 **回读端**（2026-11-13 设计裁定「消费者未建？不等，该做就做」）--------
     * 这是 `stfs_journal_payload_link_read` 的**真实生产消费者**（之前只有 50 自己的用例调它）。
     * 判据形态照抄 50 的 test_checkpoint.c §3c：写一条链 → **断开重开** → 按槽回读逐字段相同
     * ⇒ 只读内存里那份值（不真的落盘/重开）的假接线在这里必红。 */
    {
        int fr_checks = 0;
        int fr_fails = 0;

        stfs_run_footprint_recover_tests(&fr_checks, &fr_fails);
        g_fails += fr_fails;
        if (fr_fails == 0) {
            printf("OK  B10 脚印回读端（05）：写链 → 断开重开 → 按槽逐字段回读 + "
                   "「归还落地了吗」两向判定，用例 %d 项全过\n", fr_checks);
        }
    }

    /* --- 渗透桥端到端（真挂载卷；夹具 verify/fixtures/stfs_mountable.c）---------
     * ① 可挂载卷（建卷 → 格式化 → 挂载建表）；② 没接线 ⇒ NOT_SUPPORTED 且不动节点；
     * ③ 接线后一轮跑完：pending 1→0、batch_id=1、盘上 +1 条留痕；④ 同桥回读能读出链。 */
    {
        int pn_checks = 0;
        int pn_fails = 0;

        stfs_run_penetrate_tests(&pn_checks, &pn_fails);
        g_fails += pn_fails;
        if (pn_fails == 0) {
            printf("OK  渗透桥端到端（05）：真挂载卷 pending 1→0 / batch_id 前进 / 未接线如实拒，"
                   "用例 %d 项全过\n", pn_checks);
        }
    }

    /* --- A4/A5：读回链跑在**装好的桥**上（断线 → 重挂 → 逐字段回读 + 簇区间恢复清单）--- */
    {
        int rc2_checks = 0;
        int rc2_fails = 0;

        stfs_run_recover_chain_tests(&rc2_checks, &rc2_fails);
        g_fails += rc2_fails;
        if (rc2_fails == 0) {
            printf("OK  A4/A5 读回链（05）：断线丢状态 → 重挂 → 逐字段回读 + 「哪些簇没归还」"
                   "（簇区间），用例 %d 项全过\n", rc2_checks);
        }
    }
    /* --- E3 第一步（2026-11-13）：整理执行面的**阻塞项诊断**（只判不搬）---
     * 为什么单独成段：`ea_defrag` 对"需要搬日志区"的卷如实回 NOT_SUPPORTED，
     * 而"为什么搬不了"必须可判（否则 NOT_SUPPORTED 与本层无能力分不开）。 */
    {
        int ds_checks = 0;
        int ds_fails = 0;

        if (stfs_run_defrag_stall_tests(&ds_checks, &ds_fails) == 0 && ds_fails == 0) {
            printf("OK  E3 阻塞项诊断（05）：%d 项全过（缺哪样由位图回答，不吞成通用失败）\n", ds_checks);
        }
        g_fails += ds_fails;
    }

    if (g_fails == 0) {
        /* 计数口径（可复核，不是手抄）：assembly.c 里 static const stfs_api_v1_t g_api
         * 的指定初始化器共 **57 条非 NULL**，其中 **4 条是表头字段**
         * （struct_size / abi_major / abi_minor / reserved0）⇒ **53 条是函数成员**。
         * 结构体 stfs_api_v1_t 共 **76 个函数成员** ⇒ 23 个未装配，且这 23 个**逐条有登记**
         * （10 条明确排除/延后 + 13 条 B 类真缺口，见 verify/api-coverage.md 与
         * STFS-COORD/06-05装配缺口-2026-11-12.md）。**不许**把「没装配」说成「全表零 NULL」。
         * 上一版此处写「已装配成员 46 个 + 一长串名单」：那串名单自 ⑧ 段接入
         * flush_ex/discard/volume_identify/dir_remove_subject 之后就**已经过期**（少列 4 条），
         * 是个「读起来很顺但没核过」的数字 ⇒ 改为可复核口径 + 三个真实计数。 */
        printf("OK  05-API装配层：装配点 + 两支入口 + 3 条有牙负对照全过"
               "（g_api 57 条非 NULL = 4 条表头字段 + **53 个函数成员**；"
               "结构体共 76 个函数成员 ⇒ 23 个未装配且逐条有登记；"
               "本段新增 alloc_walk；薄适配器与直接别名混用，逐条取证见本文件 ⑧/⑨ 段）\n");
        printf("OK  E5 生产消费面（C-44）：取表者 + 使用者用例 %d 项全过"
               "（信封派发到真实表成员；无效句柄 ⇒ 40 的 INVALID_HANDLE）\n", e5_checks);
    }
    return g_fails == 0 ? 0 : 1;
}
