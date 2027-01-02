/*
 * test_assembly.c — 包 05（API 装配层）· 宿主测试：装配点 + 两支入口 + 有牙负对照
 * 对应 AC：AC-E0.1（装配点可用；未装配成员**显式为 NULL** 且 ABI 校验有牙）
 */
#include "stfs_api_assembly.h"
#include "footprint_internal.h"
#include "safepath.h"   /* 断言用的所有者实现面本体（`stfs_sp_get_safepath_v1`） */
#include "meta.h"       /* 同上：包 40 的实现面本体（`stfs_meta_*`） */
#include "meta_internal.h" /* b1350：ktbl space_gate_nosp 适配器用例调 stfs_meta_alloc_clusters */
#include "journal.h"    /* E6：内核子表的 3 条**真别名**要断言同一性（`stfs_journal_*_ex`） */
#include "storage.h"    /* E6：`stfs_st_cluster_is_bad` / `stfs_st_geometry_default` 的同一性 */
#include "stfs_block_alloc.h"    /* v1.23.0：`consts` 的 70 侧常量对拍 */
#include "stfs_journal_layout.h" /* v1.23.0：`consts` 的 `STFS_JOURNAL_LAYER_TOP` 对拍 */
#include "stfs_mountable.h"      /* 事务旧形态真接线用例：**真挂载卷**夹具（verify/fixtures） */
#include "stfs_disk_layout.h"    /* 2026-12-14：引导条目 role 的唯一来源（`STFS_BOOT_ROLE_*`） */
#include "stfs_translate.h" /* task-37：80 卷级实例（aux 区）接线判据 */
#include "stfs_api_assembly_internal.h" /* task-37：ea_host_alloc_ctx_t.tl_state */
#include <stdio.h>
#include <string.h>    /* E6：stfs_device_health_t 的清零（只用于把局部结构清零） */
#include <stdlib.h>    /* task-63：窗口正例要真开一份日志上下文（malloc/free） */
#include <stddef.h>    /* task-63：struct_size 加性下限的负对照用 offsetof */

static int g_fails = 0;

/* ── ⑩-P0 夹具（文件作用域静态存储）────────────────────────────────────────
 * 为什么要 union：`ea_volume_open` 的 `ctx_storage` 必须按 40 的上下文对齐，
 * 裸 `uint8_t` 数组不保证 8 字节对齐（对不齐就是 UB，而 UB 在这里不会红）。
 * 1 MiB 只是"够大"，**不是**门槛的替代：门槛由 `stfs_ea_main_bytes()` 给，
 * 下面有 CHECK 保证这块缓冲装得下。 */
static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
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

/* ── ⑨-2 夹具（b962）：内核表 ledger_parse 的假设备 —— 只应答主/副总账那两个扇区。 ─────
 *   为什么放文件作用域：read_sectors 回调只收 `cookie`，夹具必须活过整次调用。 */
typedef struct ta_ledger_fixture {
    stfs_disk_ledger_t primary;
    stfs_disk_ledger_t secondary;
    uint64_t           secondary_lba;
} ta_ledger_fixture_t;

static stfs_status_t ta_ledger_read(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                    uint8_t *buf, uint32_t timeout_ms,
                                    uint32_t *sectors_done, uint32_t *timed_out)
{
    const ta_ledger_fixture_t *fx = (const ta_ledger_fixture_t *)dev->cookie;

    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    if (dev == NULL || fx == NULL || buf == NULL || count != 1u || timeout_ms == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    (void)memset(buf, 0, 512u);
    if (lba == (uint64_t)STFS_LAYOUT_LEDGER_PRIMARY_LBA) {
        (void)memcpy(buf, &fx->primary, sizeof(fx->primary));
    } else if (lba == fx->secondary_lba && fx->secondary_lba != 0ull) {
        (void)memcpy(buf, &fx->secondary, sizeof(fx->secondary));
    } else {
        return STFS_ERR_INVALID_ARG; /* 夹具只服务总账路径：别的 LBA 一律读错 */
    }
    if (sectors_done != NULL) { *sectors_done = 1u; }
    return STFS_OK;
}
static stfs_status_t ta_ledger_write(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                     const uint8_t *buf, uint32_t timeout_ms,
                                     uint32_t *sectors_done, uint32_t *timed_out)
{
    (void)dev; (void)lba; (void)count; (void)buf; (void)timeout_ms;
    if (sectors_done != NULL) { *sectors_done = 0u; }
    if (timed_out != NULL) { *timed_out = 0u; }
    return STFS_ERR_READ_ONLY;
}
static stfs_status_t ta_ledger_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    (void)dev;
    if (out_sectors != NULL) { *out_sectors = 262144ull; }
    return STFS_OK;
}

/* E5 切片 1 证据用例入口（`test/test_host.c`；该文件**不带 main**，见框架硬约定）。 */
extern int stfs_run_host_tests(int *out_checks, int *out_fails);
/* B10 证据用例入口（`test/test_footprint.c`；同样不带 main）。 */
extern int stfs_run_footprint_sink_tests(int *out_checks, int *out_fails);
extern int stfs_run_footprint_recover_tests(int *out_checks, int *out_fails);
extern int stfs_run_penetrate_tests(int *out_checks, int *out_fails);
extern int stfs_run_recover_chain_tests(int *out_checks, int *out_fails);
extern int stfs_run_fp_owner_tests(int *out_checks, int *out_fails);
extern int stfs_run_fp_wire_tests(int *out_checks, int *out_fails);
/* E3 第一步（2026-11-13）：整理执行面的阻塞项诊断（`test/test_defrag_stall.c`，同样不带 main）。 */
extern int stfs_run_defrag_stall_tests(int *out_checks, int *out_fails);
/* O1（工单 #16，2026-12-09）：opcode 派发表 + 未实现项的桩（`test/test_opcode.c`，同样不带 main）。 */
extern int stfs_run_opcode_tests(int *out_checks, int *out_fails);
/* task-63 / D4（2026-12-15）：window_* 公开面 + 与 50 同脚本对拍（`test/test_window_public.c`）。 */
extern int stfs_run_window_public_tests(int *out_checks, int *out_fails);
/* task-51 / I5（2026-12-15）：snapshot_clone 公开面（`test/test_snapshot_clone_public.c`）。 */
extern int stfs_run_snapshot_clone_public_tests(int *out_checks, int *out_fails);
/* task-131（2026-12-16）：回收站宽限秒数的接线（`test/test_recycle_grace.c`）。 */
extern int stfs_run_recycle_grace_tests(int *out_checks, int *out_fails);
extern int stfs_run_refcount_channel_tests(int *out_checks, int *out_fails);
/* task-232（2026-12-20）：已用簇位图快照写开关通道（`test/test_used_bitmap_channel.c`）。 */
extern int stfs_run_used_bitmap_channel_tests(int *out_checks, int *out_fails);
extern int stfs_run_create_profile_tests(int *out_checks, int *out_fails); /* v1.33.0 ② */
/* SELFHEAL 1b（2026-12-16）：内核子表 ⑳ format_resume（`test/test_selfheal_1b.c`）。 */
extern int stfs_run_selfheal_1b_tests(int *out_checks, int *out_fails);
/* SELFHEAL 2（2026-12-16）：40 脏位自写 attr_mark（`test/test_selfheal_2.c`）。 */
extern int stfs_run_selfheal_2_tests(int *out_checks, int *out_fails);
/* SELFHEAL 2b（task-212）：② 态无账只读通道（`test/test_selfheal_damaged.c`）。 */
extern int stfs_run_selfheal_damaged_tests(int *out_checks, int *out_fails);

#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
            g_fails++;                                                   \
        }                                                                \
    } while (0)

/* 内核子表用例的**坏道判据替身**：全部已知且全好（seal 的 R2 闸门要求判据在场，
 * 否则「查不到」会 fail-closed 成 BAD_CLUSTER —— 那正是它该做的事）。 */
static uint8_t ta_k_bad_oracle(void *cookie, uint64_t cluster, uint8_t *out_bad)
{
    (void)cookie;
    (void)cluster;
    if (out_bad != NULL) { *out_bad = 0u; }
    return 1u;
}

int main(void);

/* task-37 判据用：80 卷级实例的两个注入回调（bind 要求非 NULL；本用例不走向热读命中路径）。 */
static stfs_status_t ta37_block_read(void *ctx, uint64_t location, uint8_t *out,
                                     uint32_t out_cap, uint32_t *out_len)
{
    (void)ctx; (void)location; (void)out; (void)out_cap; (void)out_len;
    return STFS_ERR_NOT_SUPPORTED;
}
static stfs_status_t ta37_module_locate(void *ctx, const stfs_subject_t *subject,
                                        uint64_t *out_location)
{
    (void)ctx; (void)subject; (void)out_location;
    return STFS_ERR_NOT_FOUND;
}
int main(void)
{
    const stfs_api_v1_t *t = stfs_ea_table();
    stfs_library_info_t  li;
    const stfs_api_v1_t *out = (const stfs_api_v1_t *)0x1; /* 哨兵：验证失败时不改写 */
    int e5_checks = 0;                                     /* E5 生产消费面用例计数 */

    /* --- 正面：装配表结构自洽 --------------------------------------------- */
    CHECK(t != NULL);
    if (t == NULL) {
        /* issue #15（2026-12-09）：装配自检已失败（表内有 NULL 成员）⇒ **不许**往下持表
         * 调用 —— 那正是 0xC0000005 的现场。这里早退，让上面的 FAIL 行成为唯一的失败证据，
         * 而不是让用例自己崩在下一行（崩溃会把「判据」变成「谁来读 core」）。 */
        printf("FAIL 装配表不可用（表内有 NULL 成员）—— 用 stfs_ea_table_gaps 定位\n");
        return 1;
    }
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
        /* task-151（2026-12-16）：\`batch_open\` 的拒绝要**有牙**，不能只是"报 0 就完事"：
         *   ① 桩必须返回 NOT_SUPPORTED（不是 OK+空映射，也不是 INVALID_ARG 那种"你参数错了"）；
         *   ② 两个出参**一个字节都不写**（拿了 NOT_SUPPORTED 的调用方不该读到一个像地址的值）；
         *   ③ 坏句柄也走同一条拒绝（拒绝发生在任何状态检查之前，不猜调用方意图）。
         * 为什么这三条值得钉：这条 ABI 是"数据面 ring"的入口，接错一次的后果是**调用方
         * 拿着一个假映射去写**——那是静默数据损坏的形状，比"没接"坏得多。
         * 理由与"差什么"写在 \`docs/BATCH-OPEN-REFUSAL-2026-12-16.md\`。 */
        {
            const stfs_api_v1_t *t0 = stfs_ea_table();
            void *map = (void *)(uintptr_t)0x1;
            stfs_ring_header_t *hdr = (stfs_ring_header_t *)(uintptr_t)0x1;

            CHECK(t0 != NULL && t0->batch_open != NULL);
            if (t0 != NULL && t0->batch_open != NULL) {
                CHECK(t0->batch_open(STFS_HANDLE_INVALID, 4u, (uint32_t)STFS_RING_SLOT_SIZE, 0u,
                                     &map, &hdr) == STFS_ERR_NOT_SUPPORTED);
                CHECK(map == (void *)(uintptr_t)0x1);
                CHECK(hdr == (stfs_ring_header_t *)(uintptr_t)0x1);
            }
        }
        /* --- 工单 #17：能力位必须与**实测行为**一致（逐位表：verify/capability-bits.md）----
         * 这里只钉「宣称值」；「真能不能用」的硬证据在各包用例里，两边由
         * `verify/capability_bits.py` 对齐（改了位却没改证据/表 ⇒ 门禁红）。 */
        CHECK((caps & STFS_CAP_CASE_PRESERVING) != 0ull);  /* 40 名字原始字节 + test_cap_case_preserving */
        CHECK((caps & STFS_CAP_PROGRAM_FOLDERS) != 0ull);  /* 40 标记面 + test_dir_program_folder */
        CHECK((caps & STFS_CAP_CASE_INSENSITIVE) != 0ull); /* D5：Unicode 15.0.0 Simple Case Folding + test_casefold_unicode */
        CHECK((caps & STFS_CAP_CROSSFILE_REGION) == 0ull); /* 60 引擎仅测试可用，产品路径零调用 */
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
    CHECK(t->volume_close     != NULL);   /* task-37：薄适配器（卸载前 abort 80 暂存），不再直接别名 */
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

    /* --- v1.27.0：`recycle_sweep` 适配器（行为有牙：坏句柄必拒、struct_size 不对必拒、NULL out 合法）---
     * 这一组的用处：证明「守卫之后**真的**走到 40」（错误码原样上浮），而不是本层自己 return 一个好看的值。
     * 注意它**不**证明「清扫能放簇」—— 那需要真卷（取证在 `tools/api_write_probe.c` 齿④/齿⑥）；
     * 这里只证适配面本身没有把语义吞掉。 */
    {
        stfs_recycle_result_t rr;

        CHECK(t->recycle_sweep != NULL);
        /* ① 坏句柄 ⇒ 40 的 INVALID_HANDLE **原样上浮** */
        memset(&rr, 0, sizeof(rr));
        rr.struct_size = (uint32_t)sizeof(rr);
        CHECK(t->recycle_sweep(STFS_HANDLE_INVALID, 0u, &rr) == STFS_ERR_INVALID_HANDLE);
        /* ② `struct_size` 不对 ⇒ 本层 fail-closed（不按错的布局写；同 `ea_flush_ex` 纪律） */
        rr.struct_size = 0u;
        CHECK(t->recycle_sweep(STFS_HANDLE_INVALID, 0u, &rr) == STFS_ERR_INVALID_ARG);
        /* ③ `out == NULL` 合法（调用方只要副作用）—— 错误码仍来自 40，不是本层编的 */
        CHECK(t->recycle_sweep(STFS_HANDLE_INVALID, 0u, NULL) == STFS_ERR_INVALID_HANDLE);
        /* ④ `force` 原样透传：`force=1` 也不能在坏句柄上「看起来成功」 */
        rr.struct_size = (uint32_t)sizeof(rr);
        CHECK(t->recycle_sweep(STFS_HANDLE_INVALID, 1u, &rr) == STFS_ERR_INVALID_HANDLE);
    }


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

    /* --- task-108（2026-12-14）：公共输入选项结构的 struct_size 闸门改**加性** ---------
     * 形态（与 f16122d / cdcbe9e 的 MIN_BYTES、4ebded7 的 40 侧同一写法）：
     *   下限 = 本层**真的读**的最后一个字段末端（offsetof + sizeof）；
     *   struct_size <  下限 ⇒ STRUCT_SIZE_INVALID，且**一个字节都不读**（闸门在任何
     *   opts-> 字段读之前，只读 struct_size 本身）；
     *   struct_size >= 下限 ⇒ 收（尾部本层不解释的字段不读；更长的新头也照收）。
     * 每处成对用例：① 旧写法（= 下限）仍能过（rc 与"按本版 sizeof 自述"的基线逐值相同）
     *               ② 截断（下限-4）+ 边界探针仍被拒（探针若被读会变成别的码，抓得到）
     *               ③ 更长（sizeof+8）+ 尾部毒饵照收（毒饵被读就会改 rc）。
     * 诚实边界：checkpoint 的下限 == sizeof，所以只有 ③ 能分辨 != 与 >=；
     * 另 4 处下限 < sizeof（尾部 wait/reserved0/reserved1 本层不读）⇒ ① 也有判别力。
     * "声明之外的非零字节 ⇒ 拒"这条**不做也做不到**：未声明的字节本层无权读（读了就是
     * 越界），能立的判据只有"尾部毒饵不读"（③）；这与 stfs.h 的加性承诺同口径。 */
    {
        stfs_progress_t prog0;

        (void)memset(&prog0, 0, sizeof(prog0));
        prog0.struct_size = (uint32_t)sizeof(prog0);

        /* ① stfs_checkpoint_options_t：下限 = wait 末端（今天 = 16 = sizeof） */
        {
            union {
                stfs_checkpoint_options_t o;
                uint8_t raw[sizeof(stfs_checkpoint_options_t) + 16u];
            } u;
            const uint32_t min_b =
                (uint32_t)(offsetof(stfs_checkpoint_options_t, wait) +
                           sizeof(((stfs_checkpoint_options_t *)0)->wait));
            stfs_status_t rc_cur;

            CHECK(min_b == (uint32_t)sizeof(stfs_checkpoint_options_t));
            (void)memset(&u, 0, sizeof(u));
            u.o.scope       = (uint32_t)STFS_CHECKPOINT_ALL;
            u.o.wait        = 1u;
            u.o.struct_size = (uint32_t)sizeof(stfs_checkpoint_options_t);
            rc_cur = t->checkpoint(STFS_HANDLE_INVALID, &u.o, &prog0);
            CHECK(rc_cur == STFS_ERR_NOT_SUPPORTED);      /* 未绑日志上下文：如实拒 */

            u.o.struct_size = min_b;                       /* ① 旧写法 ⇒ 仍能过 */
            CHECK(t->checkpoint(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);

            /* ② 截断（12）+ 边界探针 wait = 0（在声明之外）⇒ 仍被拒。
             * 若闸门之前就读了 wait，这里会得到"要求不阻塞"的 NOT_SUPPORTED，不是 -11。 */
            u.o.struct_size = min_b - 4u;
            u.o.wait        = 0u;
            CHECK(t->checkpoint(STFS_HANDLE_INVALID, &u.o, &prog0)
                  == STFS_ERR_STRUCT_SIZE_INVALID);
            u.o.wait        = 1u;

            /* ③ 更长（24，比本版头多 8 B）+ 尾部毒饵 ⇒ 照收，rc 与基线逐值相同 */
            u.o.struct_size = (uint32_t)sizeof(stfs_checkpoint_options_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_checkpoint_options_t)) = 0xDEADBEEFu;
            CHECK(t->checkpoint(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);
        }

        /* ② stfs_reclaim_options_t（ea_reclaim）：下限 = stale_use_threshold 末端（= 16） */
        {
            union {
                stfs_reclaim_options_t o;
                uint8_t raw[sizeof(stfs_reclaim_options_t) + 16u];
            } u;
            const uint32_t min_b =
                (uint32_t)(offsetof(stfs_reclaim_options_t, stale_use_threshold) +
                           sizeof(((stfs_reclaim_options_t *)0)->stale_use_threshold));
            stfs_status_t rc_cur;

            CHECK(min_b < (uint32_t)sizeof(stfs_reclaim_options_t));
            (void)memset(&u, 0, sizeof(u));
            u.o.waste_threshold     = 3000u;
            u.o.stale_days          = 180u;
            u.o.stale_use_threshold = 2000u;
            u.o.wait                = 1u;
            u.o.struct_size         = (uint32_t)sizeof(stfs_reclaim_options_t);
            rc_cur = t->reclaim(STFS_HANDLE_INVALID, &u.o, &prog0);
            CHECK(rc_cur != STFS_OK && rc_cur != STFS_ERR_STRUCT_SIZE_INVALID);

            /* ① 旧写法（只自述到 stale_use_threshold 末端；wait/reserved0 在声明之外，
             *    铺毒饵 ⇒ 被读也不改变结论，没被读则 rc 与基线相同） */
            u.o.struct_size = min_b;
            *(uint32_t *)(void *)(u.raw + min_b)       = 0xDEADBEEFu;  /* wait */
            *(uint32_t *)(void *)(u.raw + min_b + 4u)  = 0xDEADBEEFu;  /* reserved0 */
            CHECK(t->reclaim(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);

            /* ② 截断（12）+ 探针 stale_use_threshold = 20000（万分比越界，落在声明之外）
             * ⇒ 仍被拒；若先读了它，会得到 INVALID_ARG 而不是 -11。 */
            u.o.struct_size         = min_b - 4u;
            u.o.stale_use_threshold = 20000u;
            CHECK(t->reclaim(STFS_HANDLE_INVALID, &u.o, &prog0)
                  == STFS_ERR_STRUCT_SIZE_INVALID);
            u.o.stale_use_threshold = 2000u;

            /* ③ 更长（32）+ 尾部毒饵 ⇒ 照收，rc 与基线逐值相同 */
            u.o.struct_size = (uint32_t)sizeof(stfs_reclaim_options_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_reclaim_options_t)) = 0xDEADBEEFu;
            CHECK(t->reclaim(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);
        }

        /* ③ stfs_reclaim_options_t（ea_compact，同结构第二处）：同一组三段 */
        {
            union {
                stfs_reclaim_options_t o;
                uint8_t raw[sizeof(stfs_reclaim_options_t) + 16u];
            } u;
            const uint32_t min_b =
                (uint32_t)(offsetof(stfs_reclaim_options_t, stale_use_threshold) +
                           sizeof(((stfs_reclaim_options_t *)0)->stale_use_threshold));
            stfs_status_t rc_cur;

            (void)memset(&u, 0, sizeof(u));
            u.o.waste_threshold = 3000u;
            u.o.struct_size     = (uint32_t)sizeof(stfs_reclaim_options_t);
            rc_cur = t->compact(STFS_HANDLE_INVALID, &u.o, &prog0);
            CHECK(rc_cur != STFS_OK && rc_cur != STFS_ERR_STRUCT_SIZE_INVALID);

            u.o.struct_size = min_b;                                  /* ① 旧写法 */
            CHECK(t->compact(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);

            u.o.struct_size         = min_b - 4u;                     /* ② 截断 + 探针 */
            u.o.stale_use_threshold = 0xDEADBEEFu;
            CHECK(t->compact(STFS_HANDLE_INVALID, &u.o, &prog0)
                  == STFS_ERR_STRUCT_SIZE_INVALID);
            u.o.stale_use_threshold = 0u;

            u.o.struct_size = (uint32_t)sizeof(stfs_reclaim_options_t) + 8u;  /* ③ 更长 */
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_reclaim_options_t)) = 0xDEADBEEFu;
            CHECK(t->compact(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);
        }

        /* ④ stfs_defrag_options_t：下限 = allow_kernel_file_move 末端（= 16） */
        {
            union {
                stfs_defrag_options_t o;
                uint8_t raw[sizeof(stfs_defrag_options_t) + 16u];
            } u;
            const uint32_t min_b =
                (uint32_t)(offsetof(stfs_defrag_options_t, allow_kernel_file_move) +
                           sizeof(((stfs_defrag_options_t *)0)->allow_kernel_file_move));
            stfs_status_t rc_cur;

            CHECK(min_b < (uint32_t)sizeof(stfs_defrag_options_t));
            (void)memset(&u, 0, sizeof(u));
            u.o.fragment_threshold      = 2000u;
            u.o.allow_kernel_file_move  = 0u;
            u.o.wait                    = 1u;
            u.o.struct_size             = (uint32_t)sizeof(stfs_defrag_options_t);
            rc_cur = t->defrag(STFS_HANDLE_INVALID, &u.o, &prog0);
            CHECK(rc_cur != STFS_OK);

            u.o.struct_size = min_b;                                  /* ① 旧写法 */
            CHECK(t->defrag(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);

            /* ② 截断（12）+ 探针 allow_kernel_file_move = 2（只许 0/1，落在声明之外）
             * ⇒ 仍被拒；若先读了它，会得到 INVALID_ARG 而不是 -11。 */
            u.o.struct_size            = min_b - 4u;
            u.o.allow_kernel_file_move = 2u;
            CHECK(t->defrag(STFS_HANDLE_INVALID, &u.o, &prog0)
                  == STFS_ERR_STRUCT_SIZE_INVALID);
            u.o.allow_kernel_file_move = 0u;

            /* ③ 更长（32）+ 尾部毒饵 ⇒ 照收 */
            u.o.struct_size = (uint32_t)sizeof(stfs_defrag_options_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_defrag_options_t)) = 0xDEADBEEFu;
            CHECK(t->defrag(STFS_HANDLE_INVALID, &u.o, &prog0) == rc_cur);
        }

        /* ⑤ stfs_kernel_st_config_t（ea_k_expand_st_config）：下限 = cluster_scratch_bytes
         * 末端（= 212，今天 sizeof = 216）⇒ 少一个 reserved1 的旧头仍能展开。 */
        {
            union {
                stfs_kernel_st_config_t o;
                uint8_t raw[sizeof(stfs_kernel_st_config_t) + 16u];
            } u;
            const uint32_t min_b =
                (uint32_t)(offsetof(stfs_kernel_st_config_t, cluster_scratch_bytes) +
                           sizeof(((stfs_kernel_st_config_t *)0)->cluster_scratch_bytes));
            stfs_kernel_v1_t kt2;
            static stfs_meta_context_t mctx3;
            static stfs_meta_context_t mbefore;

            (void)memset(&kt2, 0, sizeof(kt2));
            /* v1.31.1：要完整形状 ⇒ 先**声明容量**（协商路径）。`struct_size == 0` 表示「老调用方
             *   未声明容量」，只回报 392 B 稳定前缀 —— 这条用例要用 400 B 里的成员，所以走协商。 */
            kt2.struct_size = (uint32_t)sizeof(kt2);
            CHECK(t->kernel(&kt2) == STFS_OK);
            /* 这一格走的是**协商路径**（上面先声明了容量 = 本版形状）⇒ 库回报的是**库侧完整
             * 形状**，两边相等是握手本身的要求。不要写死 392/400/408：那一格属于兼容路径
             * （`struct_size == 0`），写死数字会把「再加一个尾成员」变成一条测试红灯 ——
             * 2026-12-16 的 rebase 正是这么红过一次（vbr_class 与 lock_diag 撞在同一天）。 */
            CHECK(kt2.struct_size == (uint32_t)sizeof(stfs_kernel_v1_t));
            CHECK(min_b < (uint32_t)sizeof(stfs_kernel_st_config_t));

            (void)memset(&u, 0, sizeof(u));
            u.o.device       = (stfs_handle_t)0x4321u;
            u.o.flags        = (uint32_t)STFS_ST_OPEN_READ_ONLY;
            u.o.cluster_size = (uint32_t)STFS_STORAGE_DEFAULT_CLUSTER_SIZE;

            /* 基线：按本版 sizeof 自述 */
            u.o.struct_size = (uint32_t)sizeof(stfs_kernel_st_config_t);
            (void)memset(&mctx3, 0, sizeof(mctx3));
            CHECK(kt2.volume_attach_storage(&mctx3, &u.o) == STFS_OK);
            CHECK(mctx3.storage.safe.device == (stfs_handle_t)0x4321u);

            /* ① 旧写法（= 下限：短于 reserved1）⇒ 仍能过，展开结果逐值相同 */
            u.o.struct_size = min_b;
            (void)memset(&mctx3, 0, sizeof(mctx3));
            CHECK(kt2.volume_attach_storage(&mctx3, &u.o) == STFS_OK);
            CHECK(mctx3.storage.safe.device == (stfs_handle_t)0x4321u);
            CHECK(mctx3.storage.flags == (uint32_t)STFS_ST_OPEN_READ_ONLY);

            /* ② 截断（下限-4 = 208，cluster_scratch_bytes 正好落在声明之外）⇒ 拒，
             *    且 ctx 一个字节都不写（铺 0 后 memcmp 相同）。 */
            u.o.struct_size           = min_b - 4u;
            u.o.cluster_scratch_bytes = 0xDEADBEEFu;
            (void)memset(&mctx3, 0, sizeof(mctx3));
            (void)memcpy(&mbefore, &mctx3, sizeof(mbefore));
            CHECK(kt2.volume_attach_storage(&mctx3, &u.o) == STFS_ERR_STRUCT_SIZE_INVALID);
            CHECK(memcmp(&mbefore, &mctx3, sizeof(mbefore)) == 0);
            u.o.cluster_scratch_bytes = 0u;

            /* ③ 更长（sizeof+8，内核头比库新）+ 尾部毒饵 ⇒ 照收；毒饵不读 */
            u.o.struct_size = (uint32_t)sizeof(stfs_kernel_st_config_t) + 8u;
            *(uint32_t *)(void *)(u.raw + sizeof(stfs_kernel_st_config_t)) = 0xDEADBEEFu;
            (void)memset(&mctx3, 0, sizeof(mctx3));
            CHECK(kt2.volume_attach_storage(&mctx3, &u.o) == STFS_OK);
            CHECK(mctx3.storage.safe.device == (stfs_handle_t)0x4321u);
        }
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
        /* 兼容路径（老调用方口径）：**整块清零**后调 —— `struct_size == 0` 就是「未声明容量」，
         * 生产者只承诺 v1.31 的稳定前缀（392 B），并把前缀长度回报出来（老驱动的精确比较仍成立）。 */
        (void)memset(&ktbl, 0, sizeof(ktbl));
        ktbl.struct_size = 0u;                 /* 让生产者自己填，并验证它真的填了 */
        ktbl.abi_major = 0u;
        ktbl.abi_minor = 0u;
        ktbl.reserved0 = 1u;
        CHECK(t->kernel(&ktbl) == STFS_OK);
        CHECK(ktbl.struct_size == 392u);       /* v1.31.0 定稿的稳定前缀（兼容路径的回报值） */
        CHECK(ktbl.abi_major == (uint32_t)STFS_ABI_MAJOR);
        CHECK(ktbl.abi_minor == (uint32_t)STFS_ABI_MINOR);
        CHECK(ktbl.reserved0 == 0u);
        /* 契约侧的静态断言（`stfs.h` §13b）钉住的是当前形状；这里只断言「兼容前缀 <= 本版形状」
         * —— 表长本身由契约的 STFS_STATIC_ASSERT 管，不由本层复述一个具体数字。 */
        CHECK(sizeof(stfs_kernel_v1_t) >= 392u);
        CHECK((uint32_t)sizeof(stfs_kernel_v1_t) >= ktbl.struct_size);   /* 兼容前缀不会超过本版 */
        /* v1.31.1：`lock_diag` 必须整体落在 392 B 稳定前缀**之后** —— 这条与契约 §13b 的
         * 免抬 MINOR 条件 ② 同源：落在前缀里就会改动老驱动已经理解的那段，等于破坏兼容。 */
        CHECK(offsetof(stfs_kernel_v1_t, lock_diag) >= 392u);

        /* --- 尺寸握手（2026-12-16，尾部加性 / 不抬 MINOR）：容量入参 / 容量出参的三条路 ------------------
         * 判据要的正是「库加一个成员、驱动还没重编」这一格：老调用方（392 B 缓冲）
         * 不能收到第 393 个字节，也不能被判失败。这里用**哨兵字节**证明「没写出去」，
         * 而不是只看返回值 —— 越界写不会让返回值变红。 */
        {
            /* ① 协商路径：容量 == 本版形状 ⇒ 写满、回报完整形状、哨兵不动。 */
            union {
                struct {
                    stfs_kernel_v1_t t;
                    uint8_t          guard[16];
                } s;
                uint64_t a;                      /* 只为把基址抬到 8 字节对齐 */
            } cap_full;
            uint32_t gi;
            int      guard_ok = 1;

            (void)memset(&cap_full, 0xEE, sizeof(cap_full));
            cap_full.s.t.struct_size = (uint32_t)sizeof(stfs_kernel_v1_t);
            CHECK(t->kernel(&cap_full.s.t) == STFS_OK);
            CHECK(cap_full.s.t.struct_size == (uint32_t)sizeof(stfs_kernel_v1_t));
            CHECK(cap_full.s.t.walk_diag != NULL);
            /* v1.31.1：⑮ `lock_diag` 必须被填（可选成员也要有接线判据，否则"可选"退化成"没有"）。 */
            CHECK(cap_full.s.t.lock_diag != NULL);
            for (gi = 0u; gi < (uint32_t)sizeof(cap_full.s.guard); gi++) {
                if (cap_full.s.guard[gi] != 0xEEu) { guard_ok = 0; }
            }
            CHECK(guard_ok == 1);               /* 容量之外一个字节都没写 */

            /* ② 老调用方（容量只到 v1.31 的 392 B）：写满 392、第 393 字节起是哨兵、
             *   回报值 == 库侧完整尺寸（调用方据此知道「库比我多认识 N 字节」）。
             *   这一格是 walk_diag 那次越界（写 16 B 到 d->geo 里）的**直接回归**。 */
            union {
                struct {
                    uint8_t raw[392];
                    uint8_t guard[16];
                } s;
                uint64_t a;
            } cap_old;
            stfs_kernel_v1_t *kt_old = (stfs_kernel_v1_t *)(void *)cap_old.s.raw;

            (void)memset(&cap_old, 0xEE, sizeof(cap_old));
            kt_old->struct_size = 392u;
            CHECK(t->kernel(kt_old) == STFS_OK);
            CHECK(kt_old->struct_size == (uint32_t)sizeof(stfs_kernel_v1_t));
            CHECK(kt_old->usn_read != NULL);    /* 必需前缀（<= 392）必须都在 */
            guard_ok = 1;
            for (gi = 0u; gi < (uint32_t)sizeof(cap_old.s.guard); gi++) {
                if (cap_old.s.guard[gi] != 0xEEu) { guard_ok = 0; }
            }
            CHECK(guard_ok == 1);               /* 老缓冲之外零写入 */

            /* ③ 容量连表头都放不下 ⇒ 明确拒绝，且一个字节都不改。 */
            {
                stfs_kernel_v1_t tiny;

                (void)memset(&tiny, 0xEE, sizeof(tiny));
                tiny.struct_size = 8u;
                CHECK(t->kernel(&tiny) == STFS_ERR_STRUCT_SIZE_INVALID);
                CHECK(tiny.abi_major == 0xEEEEEEEEu);   /* 没有任何字段被改写 */
            }
        }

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
        /* ⑫ v1.26.0：到期驱动器 5 条（割接前必须真的在表里，否则「开关一开就能证明归零」
         * 这句话没有执行者）。 */
        CHECK(ktbl.blk_cooling_bytes != NULL);
        CHECK(ktbl.blk_cooling_init  != NULL);
        CHECK(ktbl.blk_cooling_pin   != NULL);
        CHECK(ktbl.blk_cooling_sweep != NULL);
        CHECK(ktbl.blk_cooling_diag  != NULL);
        /* ⑬ v1.28.0：I7 USN 风格变更流（状态适配器 + 读面别名） */
        CHECK(ktbl.usn_state != NULL);
        CHECK(ktbl.usn_read  != NULL);
        CHECK(ktbl.usn_read  == stfs_meta_usn_read);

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
        /* ⑨-2（b962，-6 根因回归）：内核表 `ledger_parse` 必须把**全部字段**从盘上总账搬出来。
         *   旧实现只填 cluster_size/txn_id（其余 11 格恒 0）⇒ 驱动的「按总账预标系统区」只标
         *   [0,1) ⇒ 建表分配落簇 1..4（checkpoint 簇 + 根日志区）⇒ 日志/后续写覆盖表像 ⇒
         *   再挂载读表 CRC 不等 → STFS_ERR_CORRUPT(-6)。这里用假设备只应答总账扇区，
         *   断言内核镜像每个字段逐值 == 盘上值，并覆盖「主坏→副」降级分支（from_secondary）。 */
        if (ktbl.ledger_parse != NULL) {
            static ta_ledger_fixture_t lfx;
            static stfs_sp_device_t ldev;
            stfs_kernel_device_desc_t ld;
            stfs_kernel_ledger_t lk;

            (void)memset(&lfx, 0, sizeof(lfx));
            lfx.primary.magic = STFS_LEDGER_MAGIC;
            lfx.primary.struct_size = (uint32_t)sizeof(lfx.primary);
            lfx.primary.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
            lfx.primary.cluster_size = 4096u;
            lfx.primary.boot_entry_count = 3u;
            lfx.primary.txn_id = UINT64_C(0x1122334455667788);
            lfx.primary.checkpoint_cluster = UINT64_C(1);
            lfx.primary.root_log_cluster = UINT64_C(2);
            lfx.primary.crossfile_start_cluster = UINT64_C(4);
            lfx.primary.crossfile_clusters = 8u;
            lfx.primary.journal_total_bytes = UINT64_C(65536);
            lfx.primary.secondary_lba = UINT64_C(131072);
            lfx.primary.boot_table_lba = UINT64_C(66048);
            lfx.primary.boot_table_backup_lba = UINT64_C(131584);
            lfx.primary.format_minor = STFS_DISK_FORMAT_MINOR_REVERSE_PTR;
            lfx.primary.crc32c = stfs_sp_crc32c((const uint8_t *)(const void *)&lfx.primary,
                                                offsetof(stfs_disk_ledger_t, crc32c));

            (void)memset(&ldev, 0, sizeof(ldev));
            ldev.struct_size = (uint32_t)sizeof(ldev);
            ldev.magic = STFS_SP_DEVICE_MAGIC;
            ldev.cookie = &lfx;
            ldev.read_sectors = ta_ledger_read;
            ldev.write_sectors = ta_ledger_write;
            ldev.capacity_sectors = ta_ledger_capacity;

            (void)memset(&ld, 0, sizeof(ld));
            ld.struct_size = (uint32_t)sizeof(ld);
            ld.device = (stfs_handle_t)(uintptr_t)&ldev;
            ld.cluster_size = 4096u;
            ld.io_timeout_ms = (uint32_t)STFS_SAFEPATH_IO_TIMEOUT_MS;
            ld.max_depth = (uint32_t)STFS_SAFEPATH_MAX_DEPTH;

            (void)memset(&lk, 0xA5, sizeof(lk));   /* 哨兵：没搬到的格必须看得出来 */
            lk.struct_size = (uint32_t)sizeof(lk);
            CHECK(ktbl.ledger_parse(&ld, &lk) == STFS_OK);
            CHECK(lk.version == (uint32_t)STFS_DISK_FORMAT_VERSION);
            CHECK(lk.cluster_size == 4096u);
            CHECK(lk.boot_entry_count == 3u);
            CHECK(lk.txn_id == UINT64_C(0x1122334455667788));
            CHECK(lk.checkpoint_cluster == 1ull);
            CHECK(lk.root_log_cluster == 2ull);
            CHECK(lk.crossfile_start_cluster == 4ull);
            CHECK(lk.crossfile_clusters == 8u);
            CHECK(lk.journal_total_bytes == UINT64_C(65536));
            CHECK(lk.secondary_lba == 131072ull);
            CHECK(lk.boot_table_lba == 66048ull);
            CHECK(lk.boot_table_backup_lba == 131584ull);
            CHECK(lk.from_secondary == 0u);

            /* 降级分支：主扇区清零（不是总账）→ 20 落到副扇区 → from_secondary=1 且值来自副。 */
            (void)memset(&lfx.primary, 0, sizeof(lfx.primary));
            lfx.secondary = lfx.primary;
            lfx.secondary.magic = STFS_LEDGER_MAGIC;
            lfx.secondary.struct_size = (uint32_t)sizeof(lfx.secondary);
            lfx.secondary.version = (uint32_t)STFS_DISK_FORMAT_VERSION;
            lfx.secondary.cluster_size = 4096u;
            lfx.secondary.boot_entry_count = 4u;
            lfx.secondary.txn_id = UINT64_C(0x2233445566778899);
            lfx.secondary.checkpoint_cluster = UINT64_C(11);
            lfx.secondary.root_log_cluster = UINT64_C(12);
            lfx.secondary.crossfile_start_cluster = UINT64_C(14);
            lfx.secondary.crossfile_clusters = 5u;
            lfx.secondary.journal_total_bytes = UINT64_C(131072);
            lfx.secondary.secondary_lba = UINT64_C(131072);
            lfx.secondary.boot_table_lba = (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA;
            lfx.secondary.boot_table_backup_lba = UINT64_C(131584);
            lfx.secondary.crc32c = stfs_sp_crc32c((const uint8_t *)(const void *)&lfx.secondary,
                                                   offsetof(stfs_disk_ledger_t, crc32c));
            lfx.secondary_lba = UINT64_C(131072);
            (void)memset(&lk, 0xA5, sizeof(lk));
            lk.struct_size = (uint32_t)sizeof(lk);
            CHECK(ktbl.ledger_parse(&ld, &lk) == STFS_OK);
            CHECK(lk.from_secondary == 1u);
            CHECK(lk.txn_id == UINT64_C(0x2233445566778899));
            CHECK(lk.checkpoint_cluster == 11ull);
            CHECK(lk.root_log_cluster == 12ull);
            CHECK(lk.crossfile_start_cluster == 14ull);
            CHECK(lk.crossfile_clusters == 5u);
            CHECK(lk.journal_total_bytes == UINT64_C(131072));
            CHECK(lk.boot_table_lba == (uint64_t)STFS_LAYOUT_BOOT_TABLE_LBA);
            CHECK(lk.boot_entry_count == 4u);
        }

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
             * 负对照③（Lead 2026-11-20，审计发现）：**超大簇会回绕**。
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
            static stfs_meta_context_t mctx2;
            static stfs_meta_context_t before;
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
            /* 负对照①：cfg 的 struct_size **低于加性下限** ⇒ 拒，且**一个字节都不写**。
             * 2026-12-14（task-108）：本层闸门由 `!= sizeof` 改成「≥ 下限」后，
             * `sizeof - 4`（= 212）是**合法的旧尺寸**（短于尾部 `reserved1`）⇒ 不再按尺寸拒；
             * 判决用例改到 `sizeof - 8`（= 208 < 下限 212），"旧尺寸照收"见 task-108 新段。 */
            {
                (void)memcpy(&before, &mctx2, sizeof(before));
                scfg.struct_size = (uint32_t)sizeof(scfg) - 16u; /* task-100: 224-16=208 < 下限212 */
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
            static stfs_meta_context_t small_ctx;
            static stfs_meta_context_t small_before;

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
            /* H-22 P2：raw 必须同时装下主上下文 + 05 尾部 aux 区（STFS_TL_VOLUME_BYTES）。 */
            CHECK(stfs_ea_main_bytes() + (uint32_t)STFS_TL_VOLUME_BYTES <= (uint32_t)sizeof(ta_ctx_buf.raw));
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
        /* ★ 2026-12-14：`meta_mem` 的 `struct_size` 闸门必须是**加性**，不是精确等长。
         *
         * 起因（v1.23.0 留下的账）：`stfs.h:1076` 对 `stfs_volume_meta_mem_t` 的尾部追加
         * 承诺"旧调用方按旧 `struct_size` 自述，实现侧不读新字段（零行为变化）"，
         * 而 `assembly.c` 原来写的是 `!= sizeof(*mm)` ⇒ 只加字段不改闸门，旧宿主挂载
         * 直接吃 `-11`（整卷挂不上），不是承诺里的静默降级。
         *
         * 三段判据（两边都钉住：宏改成 52 或 60 都会红）：
         *   ① 旧尺寸（只到 `io_batch_bytes`）⇒ **不被闸门拒**，且 rc 与"当前尺寸"基线**相同**
         *      （= 零行为变化；不是"没被拒但走了别的路"）；
         *   ② 更小的尺寸（旧末字段都不全）⇒ `STRUCT_SIZE_INVALID`，且 per-volume 缓冲
         *      字段**一个都没写**（fail-closed；把 0xDEADBEEF 摆在旧末字段上，被读了就会露）；
         *   ③ 更长的尺寸（将来更长的头）⇒ 照收 —— 这一条才是 `!=` 与 `>=` 的**可分辨**差别：
         *      今天 `MIN_BYTES == sizeof`，所以单靠 ① 分不出两个闸门。
         * "旧尺寸"用 `offsetof(io_batch_bytes) + sizeof` 算，**不用** `sizeof(结构)`：
         * 将来真在尾部加字段时，本用例仍测的是"旧尺寸"，不会悄悄变成"新尺寸"。 */
        {
            stfs_volume_open_options_t vo;
            stfs_volume_info_t vinf;
            stfs_handle_t vh = STFS_HANDLE_INVALID;
            union {
                stfs_volume_meta_mem_t mm;
                uint8_t raw[sizeof(stfs_volume_meta_mem_t) + 8u];
            } mmbuf;
            const uint32_t old_bytes =
                (uint32_t)(offsetof(stfs_volume_meta_mem_t, io_batch_bytes) +
                           sizeof(((stfs_volume_meta_mem_t *)0)->io_batch_bytes));
            stfs_status_t rc_cur;
            stfs_status_t rc_old;

            /* 旧末字段必须仍在当前结构内（否则"旧尺寸"这个说法本身就不成立） */
            CHECK(old_bytes <= (uint32_t)sizeof(stfs_volume_meta_mem_t));

            (void)memset(&vo, 0, sizeof(vo));
            (void)memset(&vinf, 0, sizeof(vinf));
            vo.struct_size = (uint32_t)sizeof(vo);
            vo.ctx_storage = (void *)ta_ctx_buf.raw;
            vo.ctx_size    = stfs_ea_main_bytes();

            /* 基线：按当前 sizeof 自述（今天 `==`/`>=` 都放行） */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            (void)memset(&mmbuf, 0, sizeof(mmbuf));
            mmbuf.mm.struct_size = (uint32_t)sizeof(stfs_volume_meta_mem_t);
            vo.meta_mem = &mmbuf.mm;
            rc_cur = stfs_ea_table()->volume_open(&vo, &vh, &vinf);

            /* ① 旧尺寸 ⇒ 必须**不**是 STRUCT_SIZE_INVALID；rc 与基线逐值相同 */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            (void)memset(&mmbuf, 0, sizeof(mmbuf));
            mmbuf.mm.struct_size = old_bytes;
            rc_old = stfs_ea_table()->volume_open(&vo, &vh, &vinf);
            CHECK(rc_old != STFS_ERR_STRUCT_SIZE_INVALID);
            CHECK(rc_old == rc_cur);

            /* ② 连旧末字段都不全（少 4 字节）⇒ 拒，且一个字节都不写 */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            (void)memset(&mmbuf, 0, sizeof(mmbuf));
            mmbuf.mm.struct_size    = old_bytes - 4u;
            mmbuf.mm.io_batch_bytes = 0xDEADBEEFu;   /* 若被读进去，mctx 就会带上它 */
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_STRUCT_SIZE_INVALID);
            {
                const stfs_meta_context_t *bc =
                    (const stfs_meta_context_t *)(const void *)ta_ctx_buf.raw;
                CHECK(bc->io_batch_bytes == 0u);
                CHECK(bc->stage_memory == NULL);
                CHECK(bc->obj_scratch == NULL);
                CHECK(bc->io_scratch == NULL);
            }

            /* ③ 更长的尺寸（调用方头比库新）⇒ 照收；只读旧字段，尾部新字段不读 */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            (void)memset(&mmbuf, 0, sizeof(mmbuf));
            mmbuf.mm.struct_size = old_bytes + 8u;
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == rc_cur);
            {
                const stfs_meta_context_t *bc =
                    (const stfs_meta_context_t *)(const void *)ta_ctx_buf.raw;
                CHECK(bc->io_batch_bytes == 0u);
            }
            /* ④ v1.31.2（建通道）：尾部新字段 `commit_flush` 的两头都要钉住 ——
             *    存在时**值必须到 40**（否则通道是"填了但丢了"，产品侧永远读不到）；
             *    不存在时（旧调用方自述 56 B）**一个字节都不许读**：把 1 摆在 commit_flush
             *    上、把 struct_size 说成旧尺寸 ⇒ 挂载照常、40 上下文里仍是 0。
             *    这两条合起来才是"这条通道对旧宿主零行为变化"。 */
            {
                const stfs_meta_context_t *bc =
                    (const stfs_meta_context_t *)(const void *)ta_ctx_buf.raw;

                (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
                (void)memset(&mmbuf, 0, sizeof(mmbuf));
                mmbuf.mm.struct_size  = (uint32_t)sizeof(stfs_volume_meta_mem_t);
                mmbuf.mm.commit_flush = 1u;
                CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == rc_cur);
                CHECK(bc->commit_flush == 1u);           /* ★通道：值真的到了 40 */

                (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
                (void)memset(&mmbuf, 0, sizeof(mmbuf));
                mmbuf.mm.struct_size  = old_bytes;       /* 旧调用方：覆盖不到新字段 */
                mmbuf.mm.commit_flush = 1u;              /* 毒饵：被读了就会进 ctx */
                CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == rc_cur);
                CHECK(bc->commit_flush == 0u);            /* ★加性：旧尺寸不读新字段 */
            }
            vo.meta_mem = NULL;
        }
        /* ★ 2026-12-14：`stfs_volume_open_options_t` 的 `struct_size` 闸门 + **逐字段**判存在性。
         *
         * 起因（越界读，比 `-11` 更危险）：`ea_volume_open` 原来**完全不校验**
         * `opts->struct_size`，却无条件读 `ctx_storage`(v1.3.0) / `host_alloc`(v1.6.0) /
         * `meta_mem`(v1.23.0) 三个尾部追加字段。旧调用方按旧尺寸自述时（`stfs.h:1076`
         * 对 meta_mem 明写"实现侧不读本字段"），那三次读**越过结构末尾**去取指针，
         * 拿到相邻内存里的垃圾并**真的拿去用**（写 ctx / 解引用 host）—— 不是错误返回。
         *
         * 判据（三段 + 两个逐字段，两边都钉住）：
         *   ① 旧尺寸（v1.10.0 = `meta_mem` 之前）⇒ 不被本层闸门拒：证据是本层已把 host
         *      通道写进 ctx（本层拒的话**一个字节都不写**），而摆在 `meta_mem` 上的
         *      0xDEADBEEF 毒饵**没进** ctx（字段不存在 ⇒ 当 NULL）；
         *   ② 低于下限 4 字节 ⇒ `-11`，且 ctx **一个字节都不写**：先把 ctx 铺 0xA5，
         *      若旧代码照读，它会用"越界处"的可用指针去写 ctx / 装 host / 抄 0xDEADBEEF，
         *      三条 0xA5 断言立刻红；
         *   ③ 更长尺寸（调用方头比库新）⇒ 照收，rc 与当前 sizeof 基线**逐值相同**
         *      —— 这一条才是 `< 下限` 与 `!= sizeof` / `< sizeof` 的可分辨差别；
         *   ④ 只自述到 `host_alloc` 之前 ⇒ 该字段当"没给"（只读挂载），位后的有效
         *      host 通道**不得**被装上 —— "只判一次总闸门"就分不出这一条；
         *   ⑤ 只自述到旧版末端（= 下限）⇒ 闸门放行、但 `ctx_storage` 不存在 ⇒
         *      `INVALID_ARG`（不是 `-11`：那是闸门的事）。
         * 尺寸一律用 `offsetof + sizeof` 算，**不用** `sizeof(结构)` 的近似值。 */
        {
            stfs_volume_open_options_t vo;
            stfs_volume_info_t vinf;
            stfs_handle_t vh = STFS_HANDLE_INVALID;
            stfs_host_alloc_fns_t haf;
            stfs_volume_meta_mem_t mm;
            const uint32_t min_bytes =
                (uint32_t)(offsetof(stfs_volume_open_options_t, reserved2) +
                           sizeof(((stfs_volume_open_options_t *)0)->reserved2));
            const uint32_t old_bytes =
                (uint32_t)offsetof(stfs_volume_open_options_t, meta_mem);
            const uint32_t host_off =
                (uint32_t)offsetof(stfs_volume_open_options_t, host_alloc);
            stfs_meta_context_t *bc = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
            stfs_status_t rc_cur;

            /* 下限的语义锚：它必须**正好**是 v1.3.0 追加 `ctx_storage` 的起点（旧版末端）。
             * 这条一红说明"推导点"与历史布局脱钩了（例如有人往中间插了字段）。 */
            CHECK(min_bytes == (uint32_t)offsetof(stfs_volume_open_options_t, ctx_storage));
            CHECK(old_bytes > min_bytes);                       /* meta_mem 之前还有 ctx/host 两段 */
            CHECK(host_off > min_bytes && host_off < old_bytes);

            /* 有效 host 通道 + 毒饵 meta_mem（都摆在"越界处"，被读了就会留下痕迹） */
            (void)memset(&haf, 0, sizeof(haf));
            haf.struct_size    = (uint32_t)sizeof(haf);
            haf.alloc_clusters = ta_alloc_clusters;
            haf.free_clusters  = ta_free_clusters;
            (void)memset(&mm, 0, sizeof(mm));
            mm.struct_size    = (uint32_t)sizeof(mm);
            mm.stage          = ta_ctx_buf.raw + (1u << 19);  /* 真可写内存：被读了就会写进去 */
            mm.stage_bytes    = 0xDEADBEEFu;                  /* 0xDEADBEEF：被读了就会进 ctx */
            mm.io_batch_bytes = 0xDEADBEEFu;

            (void)memset(&vo, 0, sizeof(vo));
            (void)memset(&vinf, 0, sizeof(vinf));
            vo.ctx_storage = (void *)ta_ctx_buf.raw;
            vo.ctx_size    = stfs_ea_main_bytes();
            vo.host_alloc  = &haf;

            /* 基线：按当前 sizeof 自述（`<` 与 `!=` 都放行） */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            vo.struct_size = (uint32_t)sizeof(vo);
            vo.meta_mem    = NULL;
            rc_cur = stfs_ea_table()->volume_open(&vo, &vh, &vinf);
            CHECK(rc_cur != STFS_ERR_STRUCT_SIZE_INVALID);   /* 基线本身必须过两道闸门 */

            /* ① 旧尺寸 ⇒ 本层不拒（host 已装进 ctx），但 meta_mem 不被读 */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            vo.struct_size = old_bytes;
            vo.meta_mem    = &mm;
            /* 本层要证的是"我放行了"，判据因此是**副作用**（host 已装进 ctx、毒饵 meta_mem
             * 没被读），不是 40 的 rc。
             * ⚠️ 2026-12-14：这里原来断言 `== STFS_ERR_STRUCT_SIZE_INVALID`，靠的正是 40 的
             * **精确闸门**给的 -11（旧 `ledger.c`）。40 改成加性（`>= 旧末字段末端` = 64）后，
             * 104 是**合法的旧尺寸** ⇒ 40 不再按尺寸拒（这正是那条加性承诺要的效果）。
             * 断言随之改成"不是尺寸拒绝"；副作用断言逐条不变。 */
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) != STFS_ERR_STRUCT_SIZE_INVALID);
            CHECK(bc->host.struct_size == (uint32_t)sizeof(stfs_meta_host_fns_t));
            CHECK(bc->host.alloc_clusters != NULL);
            CHECK(bc->stage_memory == NULL);      /* 毒饵没被读 */
            CHECK(bc->stage_bytes == 0u);
            CHECK(bc->io_batch_bytes == 0u);

            /* ② 低于下限 4 字节 ⇒ 拒，且**一个字节都不读**（ctx 保持 0xA5 铺底） */
            (void)memset(ta_ctx_buf.raw, 0xA5, sizeof(ta_ctx_buf.raw));
            vo.struct_size = min_bytes - 4u;
            vo.meta_mem    = &mm;
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_STRUCT_SIZE_INVALID);
            CHECK(vh == STFS_HANDLE_INVALID);     /* 失败不写句柄 */
            CHECK(bc->host.struct_size == 0xA5A5A5A5u);
            CHECK(bc->stage_bytes == 0xA5A5A5A5u);
            CHECK(bc->io_batch_bytes == 0xA5A5A5A5u);

            /* ③ 更长尺寸 ⇒ 照收（与基线逐值相同） */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            vo.struct_size = (uint32_t)sizeof(vo) + 8u;
            vo.meta_mem    = NULL;
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == rc_cur);

            /* ④ 只自述到 `host_alloc` 之前 ⇒ 该字段当"没给"：位后的有效通道不得被装上 */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            vo.struct_size = host_off;
            vo.meta_mem    = &mm;
            /* 同上：80 是合法的旧尺寸 ⇒ 40 不再按尺寸拒（它自己会在设备闸门上拒）。 */
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) != STFS_ERR_STRUCT_SIZE_INVALID);
            /* 2026-12-15：host_alloc=NULL 现在会把 host 面**清成「未接通道」**（struct_size 保留）——
             * 不再是一个字节都不写。理由见 footprint_sink.c stfs_ea_host_alloc_install 注释
             * （同一块 ctx 上二次 open 时，上一次 install 的 now_ns/cookie 必须被擦掉）。 */
            CHECK(bc->host.struct_size == (uint32_t)sizeof(stfs_meta_host_fns_t));
            CHECK(bc->host.alloc_clusters == NULL);
            CHECK(bc->stage_memory == NULL);

            /* ⑤ 只自述到旧版末端（= 下限）⇒ 闸门放行，但 `ctx_storage` 不存在 ⇒ INVALID_ARG */
            (void)memset(ta_ctx_buf.raw, 0, sizeof(ta_ctx_buf.raw));
            vo.struct_size = min_bytes;
            vo.meta_mem    = &mm;
            CHECK(stfs_ea_table()->volume_open(&vo, &vh, &vinf) == STFS_ERR_INVALID_ARG);
            CHECK(vh == STFS_HANDLE_INVALID);
            CHECK(bc->host.struct_size == 0u);
            CHECK(bc->stage_bytes == 0u);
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
        /* ⑤ 存储配置展开的**两道闸门**（本表唯一真展开）：空配置 / struct_size **低于
         * 加性下限** ⇒ 必须拒。入参都是空/零，能返回 `STRUCT_SIZE_INVALID` 就说明是
         * **适配器自己**拒的（不是 50 判 jctx 拒的）。
         * 2026-12-14（task-108）：`sizeof + 4` 现在是**合法**的加性情形（内核头比库新）
         * ⇒ 判决用例改到 `sizeof - 8`；"更长照收"的成对用例见 task-108 新段。 */
        if (ktbl.journal_attach_storage_ex != NULL) {
            stfs_kernel_st_config_t kcfg;   /* 只为取地址；内容不用（两条都会被拒） */
            CHECK(ktbl.journal_attach_storage_ex(NULL, 0u, NULL) == STFS_ERR_INVALID_ARG);
            /* task-100：config 216→224（尾部 deallocate），下限仍 212 ⇒ 用 sizeof-16(=208) 取"低于下限"。 */
            kcfg.struct_size = (uint32_t)sizeof(stfs_kernel_st_config_t) - 16u;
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

    /* --- B10 **回读端**（2026-11-13 人类裁定「消费者未建？不等，该做就做」）--------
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
                   "「归还落地了吗」三态判定（归我 / 归别人 / 不知道），用例 %d 项全过\n", fr_checks);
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
    /* --- 2026-12-14（脚印重新分配危害）：恢复侧**归属校验** ----------------------
     * 危害："这段现在是 USED"不等于"这段仍归我"；冷却到期后重新分配是设计允许的
     * ⇒ 旧判据会把别人的簇判成"我的归还还没落地"，重放就放走别人的数据。
     * 判据：同一张状态表、只换归属，判词必须翻；清单里只许出现"确认归我"的段。 */
    {
        int fo_checks = 0;
        int fo_fails = 0;

        stfs_run_fp_owner_tests(&fo_checks, &fo_fails);
        g_fails += fo_fails;
        if (fo_fails == 0) {
            printf("OK  恢复侧归属校验（05）：真卷 alloc-walk owner 判\"归我/归别人/不知道\" + "
                   "清单只发可安全重放的段，用例 %d 项全过\n", fo_checks);
        }
    }

    /* --- 2026-12-14（P4）：脚印接进**生产释放路径**（best-effort，默认关）----
     * 判据：开关=0 ⇒ 与今天逐字等价（一次不调、一条不落）；开关=1 ⇒ 脚印真的落在
     * 日志区（回读端逐字段读回来）+ FootprintOkN > 0；登记失败/缺信息 ⇒ **释放照旧
     * 发生**（best-effort，不是 fail-closed）。 */
    {
        int fw_checks = 0;
        int fw_fails = 0;

        stfs_run_fp_wire_tests(&fw_checks, &fw_fails);
        g_fails += fw_fails;
        if (fw_fails == 0) {
            printf("OK  脚印接线（P4/05）：开关=0 与今天等价 + 开关=1 脚印真登记 + "
                   "登记失败仍释放，用例 %d 项全过\n", fw_checks);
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

    /* --- issue #15（2026-12-09）：表内 NULL = 0 + 20 个未实现成员**如实拒** --------------
     * 缺陷现场（实测，audit §3.1）：表里 20 个成员是 NULL ⇒ 持表调用 `quota_get` 直接
     * 0xC0000005（进程当场没了），而同一程序调已装配的 `volume_query` 返回 0。判据分两层：
     *   ① **表内 NULL = 0** —— 用 `stfs_ea_table_gaps` 现数，不数初始化器的行数（手抄的行数
     *      已经错过一次：本文件末尾的文案写过"53 个函数成员"，实测 56，见 audit §0.7）；
     *   ② **每个桩逐个真的调一次**，逐行打印 rc，必须全是 `STFS_ERR_NOT_SUPPORTED`(-4)。
     *      （原 15 个：`boot_table_read` 2026-12-14 已接 40 的探测，取证见本文件后面的同名段；
     *       `file_lock`/`file_unlock` 2026-12-14（W3-4）已接 40 的 `lock.c`，取证见下方
     *       「字节范围锁」段。本段**不再**把它们当桩调用，否则就是在测一个已经不存在的桩。）
     *      （原 20 个；`txn_commit`/`txn_abort` 2026-12-09 曾换真适配器，2026-12-31 v1.35.0 退休回 -4 桩，取证见下一段。）
     * 参数**故意**给最省事的坏值（NULL / 0 / 无效句柄）：桩若先判参就会回 -20（INVALID_ARG），
     * 这条立刻红 —— 那正是"未实现"与"参数错"的分界（本票的硬要求）。
     * "不崩"本身就是判据：任何一行落在 NULL 表位，进程在那一行就没了，后面的行打不出来。
     */
    {
        const char *first_null = NULL;
        const uint32_t nulls = stfs_ea_table_gaps(&first_null);
        stfs_status_t st;

        printf("-- issue #15：表内 NULL 自检 + 未实现成员逐个如实拒 --\n");
        if (nulls != 0u) {
            printf("FAIL 表内还有 %u 个 NULL 成员（第一个 = %s）—— 持表调用必崩\n",
                   (unsigned)nulls, (first_null != NULL) ? first_null : "?");
            g_fails++;
        } else {
            printf("   表内 NULL = 0（77 个函数成员逐个判空；总数由 assembly.c 的编译期闸门钉住）\n");
        }

#define EA_CALL_STUB(name, call)                                             \
        do {                                                                 \
            st = (call);                                                     \
            printf("   桩 %-16s rc=%d\n", name, (int)st);                   \
            CHECK(st == STFS_ERR_NOT_SUPPORTED);                             \
        } while (0)
        /* `boot_handover` 留在这里是**如实**的：实现只在 B0（`stfs_b0_boot_handover()`），
         * EFI freestanding + `stfs_b0_volume_t*` 入参，05 的 `link_only` 不链接 B0 ⇒ 库侧
         * 没有可调的落点；契约又把单一判据点钉在 B0（`stfs.h:2159`）。差什么见 assembly.c ③ 段。 */
        EA_CALL_STUB("boot_handover",   t->boot_handover(STFS_HANDLE_INVALID, NULL, NULL));
        EA_CALL_STUB("boot_stage",      t->boot_stage(STFS_HANDLE_INVALID, NULL));
        EA_CALL_STUB("batch_open",      t->batch_open(STFS_HANDLE_INVALID, 0u, 0u, 0u, NULL, NULL));
        EA_CALL_STUB("stream_enum",     t->stream_enum(STFS_HANDLE_INVALID, NULL, NULL));
        EA_CALL_STUB("stream_remove",   t->stream_remove(STFS_HANDLE_INVALID, STFS_HANDLE_INVALID, NULL, 0u));
        EA_CALL_STUB("send_begin",      t->send_begin(STFS_HANDLE_INVALID, NULL, NULL));
        EA_CALL_STUB("send_read",       t->send_read(STFS_HANDLE_INVALID, NULL));
        EA_CALL_STUB("send_end",        t->send_end(STFS_HANDLE_INVALID));
        EA_CALL_STUB("recv_stream",     t->recv_stream(STFS_HANDLE_INVALID, NULL, NULL, 0u, NULL));
#undef EA_CALL_STUB
    }

    /* --- SSD 语义化放置（place_hint）：改前是如实 -4 的桩，现在是**分类**的接受者 -----
     * 本段只钉"它现在说的是哪一类话"（OK 路径由 40 套件用真通道证；本套件不装 near 通道）：
     *   ① 坏入参 ⇒ -20（BADARG）：建议读不懂，跟"不支持这个作用域"是两件事；
     *   ② 卷档（target_kind = 0）⇒ 如实 -4：没有参照簇可言；
     *   ③ 目录档 ⇒ 如实 -4：本版没有目录段视图；
     *   ④ 文件档 + 真文件 ⇒ 走到"查首段首簇"这一步（本条只证它不再是桩）。
     */
    {
        stfs_mnt_t           m2;
        stfs_meta_context_t *mctx2 = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t        vol2 = STFS_HANDLE_INVALID;
        stfs_place_hint_t    ph;
        stfs_status_t        prc;

        printf("-- SSD 语义化放置（place_hint）：分类而不是桩 --\n");
        prc = stfs_mnt_init(&m2, 262144u, 4096u, (void *)mctx2, (uint32_t)sizeof(*mctx2));
        CHECK(prc == STFS_OK);
        if (prc == STFS_OK) {
            CHECK(stfs_mnt_format(&m2, "placehint", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m2, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            vol2 = stfs_mnt_volume(&m2);
        }
        if (vol2 != STFS_HANDLE_INVALID) {
            memset(&ph, 0, sizeof(ph));
            ph.struct_size = (uint32_t)sizeof(ph);
            ph.target_kind = 1u;
            prc = t->place_hint(vol2, NULL);
            printf("   hint=NULL                      rc=%d（期望 -20）\n", (int)prc);
            CHECK(prc == STFS_ERR_INVALID_ARG);
            ph.target_kind = 0u;
            prc = t->place_hint(vol2, &ph);
            printf("   卷档（target_kind=0）           rc=%d（期望 -4：没有参照簇）\n", (int)prc);
            CHECK(prc == STFS_ERR_NOT_SUPPORTED);
            ph.target_kind = 2u;
            prc = t->place_hint(vol2, &ph);
            printf("   目录档（target_kind=2）         rc=%d（期望 -4：本版无目录段视图）\n", (int)prc);
            CHECK(prc == STFS_ERR_NOT_SUPPORTED);
            ph.target_kind = 3u;
            prc = t->place_hint(vol2, &ph);
            printf("   未定义档（target_kind=3）       rc=%d（期望 -20）\n", (int)prc);
            CHECK(prc == STFS_ERR_INVALID_ARG);
            ph.target_kind = 1u;
            ph.flags = 1u;
            prc = t->place_hint(vol2, &ph);
            printf("   保留位（flags=1）               rc=%d（期望 -20：不猜）\n", (int)prc);
            CHECK(prc == STFS_ERR_INVALID_ARG);
            ph.flags = 0u;
            ph.struct_size = 4u;
            prc = t->place_hint(vol2, &ph);
            printf("   struct_size 低于加性下限        rc=%d（期望 -20）\n", (int)prc);
            CHECK(prc == STFS_ERR_INVALID_ARG);
            ph.struct_size = (uint32_t)sizeof(ph);
            ph.target = STFS_HANDLE_INVALID;
            prc = t->place_hint(vol2, &ph);
            printf("   文件档 + 坏句柄                 rc=%d（不是 0，也不是「这个动作不支持」）\n", (int)prc);
            CHECK(prc != STFS_OK && prc != STFS_ERR_NOT_SUPPORTED);
        }
        if (vol2 != STFS_HANDLE_INVALID || prc == STFS_OK) {
            stfs_mnt_release(&m2);
        }
    }

    /* --- 配额（API v1.9.0 的 `quota_get`/`quota_set`）：真挂载卷上的真配额 -------------
     * 本段是 W3-7 的行为判据。改前这两个成员是 `assembly.c` 的桩（上面那段曾逐个打印
     * `rc=-4`）；改后 `g_api.quota_get/quota_set` 是 40 `quota.c` 的**直接别名**——本段走的是
     * 产品入口（持表调用者），不是绕过表直接调 40。
     * 判据三层：① 不是 -4（`quota_set(limit=1024)` ⇒ 0）；② 语义对得上（读回 1024 / 7，
     * 未设上限的主体读回 `limit_* == 0`，那是"没设配额"不是 NOT_FOUND）；③ 有牙（坏句柄
     * -23、out=NULL -20、struct_size 不足 -11）。 */
    {
        stfs_mnt_t           m;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t        vol = STFS_HANDLE_INVALID;
        stfs_subject_t       subj;
        stfs_quota_t         q;
        stfs_status_t        rc;
        uint32_t             mounted = 0u;

        printf("-- 配额（quota_get/quota_set）：真挂载卷 → 设上限 → 读回 --\n");
        memset(&m, 0, sizeof(m));
        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            CHECK(stfs_mnt_format(&m, "quota", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
            mounted = (vol != STFS_HANDLE_INVALID) ? 1u : 0u;
        }
        memset(&subj, 0, sizeof(subj));
        subj.kind = (uint32_t)STFS_SUBJECT_VOLUME;
        if (mounted != 0u) {
            /* ② 未设上限：可查，limit 全 0 */
            memset(&q, 0x5A, sizeof(q));
            rc = t->quota_get(vol, &subj, &q);
            printf("   配额 get（未设上限）   rc=%d limit_bytes=%llu limit_inodes=%llu\n",
                   (int)rc, (unsigned long long)q.limit_bytes,
                   (unsigned long long)q.limit_inodes);
            CHECK(rc == STFS_OK);
            CHECK(q.limit_bytes == 0u);
            CHECK(q.limit_inodes == 0u);
            /* ① set(limit=1024) ⇒ 0（改前是 -4） */
            memset(&q, 0, sizeof(q));
            q.struct_size  = (uint32_t)sizeof(q);
            q.subject      = subj;
            q.flags        = 0u;
            q.limit_bytes  = 1024u;
            q.limit_inodes = 7u;
            rc = t->quota_set(vol, &q);
            printf("   配额 set(limit=1024)   rc=%d\n", (int)rc);
            CHECK(rc == STFS_OK);
            memset(&q, 0, sizeof(q));
            rc = t->quota_get(vol, &subj, &q);
            printf("   配额 get（读回）       rc=%d used_bytes=%llu limit_bytes=%llu used_inodes=%llu limit_inodes=%llu\n",
                   (int)rc, (unsigned long long)q.used_bytes,
                   (unsigned long long)q.limit_bytes,
                   (unsigned long long)q.used_inodes,
                   (unsigned long long)q.limit_inodes);
            CHECK(rc == STFS_OK);
            CHECK(q.limit_bytes == 1024u);
            CHECK(q.limit_inodes == 7u);
            /* ③ 有牙 */
            CHECK(t->quota_get(STFS_HANDLE_INVALID, &subj, &q) == STFS_ERR_INVALID_HANDLE);
            CHECK(t->quota_get(vol, &subj, NULL) == STFS_ERR_INVALID_ARG);
            q.struct_size = (uint32_t)sizeof(q) - 1u;
            CHECK(t->quota_set(vol, &q) == STFS_ERR_STRUCT_SIZE_INVALID);
            CHECK(t->quota_set(vol, NULL) == STFS_ERR_INVALID_ARG);
        }
        if (rc == STFS_OK || mounted != 0u) {
            stfs_mnt_release(&m);
        }
    }


    /* --- 内核子表 ⑲：place_hint 的最后一跳（`blk_alloc_reserve_place`，task-152 L4）------
     * 这一层要证的是「表里有这个成员、且它真的到得了 70 的近邻选段」：
     *   ① 成员非 NULL（05 填了）；② 带偏好时落点贴着参照簇、`adopted = 1`；
     *   ③ 上界不足时 `adopted = 0` 而簇**照样发出**（未采纳 ≠ 分配失败）；
     *   ④ 不带偏好时与 `blk_alloc_reserve` 逐项相同（默认路径不变）。
     * 驱动侧的 shim（`WinAllocClustersNear`）只做「取表成员 → 透传 → 如实回填」三件事，
     * 它自己有 NULL 判（老库 ⇒ NOT_SUPPORTED），这里用「成员为 NULL 时 40 记 rejected」已覆盖。
     */
    {
        stfs_kernel_v1_t               k;
        stfs_kernel_blk_alloc_options_t ko;
        uint8_t                        pscr[16];       /* 64 簇 ⇒ ceil(64/4) */
        uint64_t                       pctx[192];
        stfs_status_t                  prc;
        uint64_t                       pat = 0u;
        uint64_t                       pat2 = 0u;
        uint32_t                       padopted = 9u;

        printf("-- 内核子表 ⑲：近放置（place_hint 的最后一跳）--\n");
        memset(&k, 0, sizeof(k));
        k.struct_size = (uint32_t)sizeof(k);
        CHECK(t->kernel(&k) == STFS_OK);
        printf("   ktbl blk_alloc_reserve_place = %s\n",
               (k.blk_alloc_reserve_place != NULL) ? "非 NULL（05 已填）" : "NULL（未填）");
        CHECK(k.blk_alloc_reserve_place != NULL);

        memset(&ko, 0, sizeof(ko));
        ko.struct_size    = (uint32_t)sizeof(ko);
        ko.total_clusters = 64u;
        ko.first_cluster  = 100u;
        ko.cluster_size   = 4096u;
        ko.scratch        = pscr;
        ko.scratch_bytes  = (uint32_t)sizeof(pscr);
        ko.flags          = 0u;
        ko.rebuild_epoch  = 1u;
        ko.is_bad_cluster = ta_k_bad_oracle;
        ko.bad_cookie     = NULL;
        prc = k.blk_alloc_init((void *)pctx, &ko);
        printf("   init rc=%d (ctx_bytes=%llu opts=%u)\n", (int)prc,
               (unsigned long long)k.blk_alloc_ctx_bytes(&ko), (unsigned)ko.struct_size);
        CHECK(prc == STFS_KB_OK);
        /* 已用：idx 1..56 ⇒ 空闲：idx 0（一块）与 idx 57..63（七块）。
         * 停在 56 的理由：70 的紧急保留线是 95%（64×0.95 = 60.8 ⇒ 最多发到 60 簇已用）。
         * 本段要连发 3 簇（56+3 = 59 ≤ 60），再往上就会撞配额闸门 —— 那要证的
         * 是「就近发」，不是「放不下」。 */
        prc = k.blk_alloc_note_extent((void *)pctx, 101u, 56u);
        printf("   note rc=%d\n", (int)prc);
        CHECK(prc == STFS_KB_OK);
        prc = k.blk_alloc_seal((void *)pctx);
        printf("   seal rc=%d\n", (int)prc);
        CHECK(prc == STFS_KB_OK);

        /* ④ 不带偏好：next-fit 从 cursor 0 起 ⇒ idx 0（绝对 100） */
        CHECK(k.blk_alloc_reserve((void *)pctx, 1u,
                                  (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, &pat) == STFS_KB_OK &&
              pat == 100u);

        /* ② 带偏好（参照 idx 30 = 绝对 130，故意落在已用带中间；不限距离）⇒
         *    最近的空闲段起点是 idx 57（环形距离 27）⇒ 落 157，采纳。 */
        prc = k.blk_alloc_reserve_place((void *)pctx, 1u,
                                        (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, 130u, 0u,
                                        &pat2, &padopted);
        printf("   带偏好 near=130 maxd=0   rc=%d first=%llu adopted=%u（期望 157 / 1）\n",
               (int)prc, (unsigned long long)pat2, (unsigned)padopted);
        CHECK(prc == STFS_KB_OK);
        CHECK(pat2 == 157u);
        CHECK(padopted == 1u);

        /* ③ 上界不足（最近的可发段距离 28 > 上界 5）⇒ adopted = 0，而簇**照样发出**
         *    （退回 next-fit；cursor 在 idx 58 ⇒ 落 158）。未采纳 ≠ 分配失败。 */
        padopted = 9u;
        prc = k.blk_alloc_reserve_place((void *)pctx, 1u,
                                        (uint32_t)STFS_BLK_ALLOC_PURPOSE_NORMAL, 130u, 5u,
                                        &pat2, &padopted);
        printf("   带偏好 near=130 maxd=5   rc=%d first=%llu adopted=%u（期望 adopted=0）\n",
               (int)prc, (unsigned long long)pat2, (unsigned)padopted);
        CHECK(prc == STFS_KB_OK);
        CHECK(padopted == 0u);
        CHECK(pat2 == 158u);
    }

    /* --- 字节范围锁（API v1.9.0 的 `file_lock`/`file_unlock`）：真挂载卷上的真锁 -------
     * 本段是 W3-4 的行为判据。改前这两个成员是 `assembly.c` 的桩（上面那段曾逐个打印
     * `rc=-4`）；改后 `g_api.file_lock/unlock` 是 40 `lock.c` 的**直接别名**——本段走的是
     * 产品入口（持表调用者），不是绕过表直接调 40。
     *
     * 每条判据都钉一个**客观事实**（能红，且失败原因可判）：
     *   ① 共享 + 共享：两个不同持有者 ⇒ 都 OK（共享不互斥）；
     *   ② 独占与别人的共享锁重叠 ⇒ `STFS_ERR_TXN_CONFLICT`(-81)；且失败**不登记**
     *      （随后同一段的共享锁仍能取到 = 那把独占没有留在表里）；
     *   ③ `NO_FAIL`（只探测）⇒ 冲突时回 -81、空闲时回 OK **且不登记**；
     *   ④ 两类**客观拒绝**（都不是"能力没做"）：
     *        `STFS_LOCK_WAIT`（阻塞）⇒ -4 —— 契约有位、没有"等多久 / 谁来取消"的通道；
     *        `flags` 的保留位        ⇒ -20 —— 契约只定义三位，其余位没有语义；
     *   ⑤ 释放是**精确范围**（`STFS_CAP_CIFS_SEMANTICS` 的字面）：同段再释放 ⇒ **-48（NOT_LOCKED）**；
     *      只差一个字节的长度 ⇒ -48（不是 POSIX 的子区间释放）；
     *      （v1.31.1 起有专用码：-40 泛指"路径/名字不存在"，锁面用它就分不清"文件不在"与"没这把锁"）
     *   ⑥ 句柄面：目录句柄 / 卷句柄当 `file` ⇒ -23；NULL 请求 ⇒ -20；尺寸自述不够 ⇒ -11；
     *   ⑦ 持有者不是句柄：两个句柄用**同一个**非 0 `owner_id` ⇒ 不互相冲突（POSIX 口径），
     *      但 v1.31.1 起**不跨句柄合并**：各记一条、各随各自句柄释放（占用槽数用 `lock_diag(1)` 数）；
     *   ⑧ 不持久：卸载 → 手工把上一世的锁槽弄脏 → 再挂载 ⇒ 表已清空（同一范围能再取独占）。
     *      为什么"手工弄脏"：`stfs_mnt_*` 每次挂载会把 ctx 整块 memset（夹具的诚实做法），
     *      只卸载再挂载**测不出** `volume_open` 的清表 —— 而驱动恰恰是复用同一块 ctx。
     */
    {
        stfs_mnt_t               lm;
        stfs_handle_t            lvol = STFS_HANDLE_INVALID;
        stfs_handle_t            fa = STFS_HANDLE_INVALID;
        stfs_handle_t            fb = STFS_HANDLE_INVALID;
        stfs_handle_t            fdir = STFS_HANDLE_INVALID;
        stfs_handle_t            f2 = STFS_HANDLE_INVALID;
        stfs_meta_handle_slot_t  lslots[8];
        stfs_meta_context_t     *lmctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_file_open_options_t lo;
        stfs_file_attrs_t        lat;
        stfs_lock_range_t        r;
        stfs_status_t            lrc;
        uint32_t                 lock_before;
        uint32_t                 lock_slots_a, lock_slots_b;

        printf("-- 字节范围锁（file_lock / file_unlock）：真挂载卷 → 真锁表 --\n");
        memset(&lm, 0, sizeof(lm));
        lrc = stfs_mnt_init(&lm, 262144u, 4096u, (void *)lmctx, (uint32_t)sizeof(*lmctx));
        CHECK(lrc == STFS_OK);
        if (lrc == STFS_OK) {
            CHECK(stfs_mnt_format(&lm, "lock", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&lm, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            lvol = stfs_mnt_volume(&lm);
            CHECK(lvol != STFS_HANDLE_INVALID);
            memset(lslots, 0, sizeof(lslots));
            stfs_meta_slots_attach(stfs_mnt_ctx(&lm), lslots, 8u);

            memset(&lo, 0, sizeof(lo));
            lo.struct_size = (uint32_t)sizeof(lo);
            lo.dir = lvol;
            lo.component = "lock.bin";
            lo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
            lo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            memset(&lat, 0, sizeof(lat));
            lrc = t->file_open(lvol, &lo, &fa, &lat, NULL);
            printf("   file_open(lock.bin)#1（建）              rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            lo.flags = 0u;
            lrc = t->file_open(lvol, &lo, &fb, &lat, NULL);
            printf("   file_open(lock.bin)#2（同一文件的第二把句柄）rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            CHECK(t->dir_create(lvol, "lockdir", 0u, 0u, &fdir, &lat) == STFS_OK);

            /* ① 共享 + 共享：两个持有者不互斥 */
            memset(&r, 0, sizeof(r));
            r.struct_size = (uint32_t)sizeof(r);
            r.file = fa;
            r.offset = 0u;
            r.length = 100u;
            lrc = t->file_lock(lvol, &r);
            printf("   共享锁 fa [0,100)                        rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            r.file = fb;
            lrc = t->file_lock(lvol, &r);
            printf("   共享锁 fb [0,100)（同文件、另一持有者） rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);

            /* ② 独占与别人的共享锁重叠 ⇒ -81（客观不允许），且失败不登记 */
            r.file = fb;
            r.flags = STFS_LOCK_EXCLUSIVE;
            r.offset = 50u;
            r.length = 10u;
            lrc = t->file_lock(lvol, &r);
            printf("   独占 fb [50,60) 压在 fa 的共享锁上     rc=%d（期望 -81）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_TXN_CONFLICT);
            r.flags = 0u;      /* 同一段的共享锁仍能取到 ⇒ 上面那把独占没有留在表里 */
            r.offset = 55u;
            r.length = 1u;
            lrc = t->file_lock(lvol, &r);
            printf("   共享 fb [55,56)（冲突失败后未留半把）   rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);

            /* ③ NO_FAIL：冲突回 -81；空闲回 OK 且**不登记** */
            r.flags = STFS_LOCK_NO_FAIL | STFS_LOCK_EXCLUSIVE;
            r.offset = 0u;
            r.length = 1u;
            lrc = t->file_lock(lvol, &r);
            printf("   探测 NO_FAIL fb [0,1)（与共享相交）     rc=%d（期望 -81）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_TXN_CONFLICT);
            r.offset = 400u;
            r.length = 8u;
            lrc = t->file_lock(lvol, &r);
            printf("   探测 NO_FAIL fb [400,408)（空闲）        rc=%d（期望 0=OK，不获取）\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            r.flags = STFS_LOCK_EXCLUSIVE;   /* 真取同一段：探测没登记才能成功 */
            lrc = t->file_lock(lvol, &r);
            printf("   独占 fb [400,408)（探测后真取）          rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);

            /* ④ 两类客观拒绝 */
            r.flags = STFS_LOCK_EXCLUSIVE | STFS_LOCK_WAIT;
            lrc = t->file_lock(lvol, &r);
            /* v1.31.1（任务 158）：阻塞**本版不支持**，但拒绝要**诚实分类** ——
             * 专用码 -83 说的是"现在拿不到、等等再来"，-4 说的是"这个能力没做"，
             * 两者混用会让调用方要么永不重试、要么重试到天荒地老。 */
            printf("   WAIT（阻塞）                            rc=%d（期望 -83=WOULD_BLOCK）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_LOCK_WOULD_BLOCK);
            r.flags = STFS_LOCK_EXCLUSIVE | (1u << 3);   /* 保留位：契约只定义 0..2 */
            lrc = t->file_lock(lvol, &r);
            printf("   flags 保留位 bit3                       rc=%d（期望 -20）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_INVALID_ARG);
            r.flags = STFS_LOCK_WAIT | STFS_LOCK_NO_FAIL;  /* 自相矛盾的一对 */
            lrc = t->file_lock(lvol, &r);
            printf("   WAIT|NO_FAIL（自相矛盾）               rc=%d（期望 -20）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_INVALID_ARG);

            /* ⑤ 释放：精确范围 */
            r.flags = 0u;
            r.file = fa;
            r.offset = 0u;
            r.length = 100u;
            lrc = t->file_unlock(lvol, &r);
            printf("   释放 fa [0,100)（与锁全等）              rc=%d\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            lrc = t->file_unlock(lvol, &r);
            printf("   再释放同一段（已没有这把锁）            rc=%d（期望 -48=NOT_LOCKED）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_NOT_LOCKED);
            r.file = fb;
            r.offset = 0u;
            r.length = 99u;   /* fb 的锁是 [0,100)：长度不等 ⇒ 精确匹配不命中 */
            lrc = t->file_unlock(lvol, &r);
            printf("   释放 fb [0,99)（只差 1 字节，非精确）   rc=%d（期望 -48）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_NOT_LOCKED);
            r.length = 100u;
            CHECK(t->file_unlock(lvol, &r) == STFS_OK);

            /* ⑥ 句柄面 */
            r.file = fdir;
            lrc = t->file_lock(lvol, &r);
            printf("   目录句柄当 file                         rc=%d（期望 -23）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_INVALID_HANDLE);
            r.file = lvol;
            lrc = t->file_lock(lvol, &r);
            printf("   卷句柄当 file                           rc=%d（期望 -23）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_INVALID_HANDLE);
            lrc = t->file_lock(lvol, NULL);
            printf("   NULL 请求                               rc=%d（期望 -20）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_INVALID_ARG);
            r.file = fa;
            r.struct_size = 8u;   /* 自述只到 flags：本层要读到 owner_id 末尾 */
            lrc = t->file_lock(lvol, &r);
            printf("   struct_size=8（自述不足）               rc=%d（期望 -11）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_STRUCT_SIZE_INVALID);
            r.struct_size = (uint32_t)sizeof(r);

            /* ⑦ v1.31.1（任务 158）：**句柄级记账** —— 同 owner_id 的两个句柄不因 owner 相同而互斥
             *    （POSIX fcntl 的进程语义不变），但**不跨句柄合并**：各记一条、各自随各自的句柄释放。
             *    为什么要改（这是本批唯一的行为变化）：合并了就没有"这条锁属于哪个句柄"的答案，
             *    「关 A 释放 A 的锁」必然连 B 的那把一起放掉 —— 而 B 还开着。
             *    判据不靠"看返回值猜"：占用槽数用 `lock_diag(1)` 数出来。 */
            r.flags = STFS_LOCK_EXCLUSIVE;
            r.file = fa;
            r.owner_id = 99u;
            r.offset = 200u;
            r.length = 10u;
            CHECK(t->file_lock(lvol, &r) == STFS_OK);
            CHECK(stfs_meta_lock_diag(lvol, 1u, &lock_slots_a) == STFS_OK);
            r.file = fb;
            lrc = t->file_lock(lvol, &r);
            printf("   独占 fb [200,210) owner=99（同 owner 另一句柄）rc=%d（期望 0=OK，owner 级不互斥）\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            CHECK(stfs_meta_lock_diag(lvol, 1u, &lock_slots_b) == STFS_OK);
            printf("   占用槽数 %u → %u（期望 +1：两条独立记录，不跨句柄合并）\n",
                   (unsigned)lock_slots_a, (unsigned)lock_slots_b);
            CHECK(lock_slots_b == lock_slots_a + 1u);
            /* 各释放各的：先放 fb 那条。再放 fa 那条**仍然 OK** —— 这正是"不合并"的直接后果
             *   （旧口径在这里回 -40，因为两把被合成了同一条：那是歧义，不是省事）。 */
            CHECK(t->file_unlock(lvol, &r) == STFS_OK);
            r.file = fa;
            lrc = t->file_unlock(lvol, &r);
            printf("   同 owner 第二次释放（另一句柄的独立记录）rc=%d（期望 0=OK）\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            lrc = t->file_unlock(lvol, &r);
            printf("   第三次释放（真的没有了）                rc=%d（期望 -48）\n", (int)lrc);
            CHECK(lrc == STFS_ERR_NOT_LOCKED);
            r.owner_id = 0u;

            /* ⑧ 锁表是**内存态**，且挂载会清表（`volume_open` → `stfs_meta_locks_reset`）。
             * 分两步取证：
             *   a) 单元面：手里有一把锁时调用清表 ⇒ 表空、那把锁不存在（`lock_count == 0`）；
             *   b) 端到端：卸载 → 再挂载 → 同一文件同一段能重新取独占（上一世的锁没复活）。
             * ⚠️ 诚实边界：`stfs_mnt_*` 每次挂载会把 ctx 整块 memset，故 (b) 单独**测不出**
             *   `volume_open` 里那一行清表；(a) 才是那一行的行为判据，(b) 是整卷属性。 */
            r.flags = STFS_LOCK_EXCLUSIVE;
            r.file = fa;
            r.owner_id = 0u;
            r.offset = 0u;
            r.length = 10u;
            lock_before = lmctx->lock_count;
            CHECK(t->file_lock(lvol, &r) == STFS_OK);
            printf("   取锁后表占用 %u → %u 槽\n", (unsigned)lock_before,
                   (unsigned)lmctx->lock_count);
            CHECK(lmctx->lock_count == lock_before + 1u);
            stfs_meta_locks_reset(lmctx);
            CHECK(lmctx->lock_count == 0u);
            /* v1.31.1（任务 158）：`lock_diag` 的**行为**取证 —— 同一性断言（非 NULL）不够，
             *   它必须真的读到 40 的锁表：清表后占用 = 0、取一把 = 1、不认识的 what ⇒ -20（不静默回 0）。 */
            {
                stfs_kernel_v1_t ktl;
                uint32_t         ln = 123u;

                (void)memset(&ktl, 0, sizeof(ktl));
                ktl.struct_size = (uint32_t)sizeof(ktl);
                CHECK(t->kernel(&ktl) == STFS_OK && ktl.lock_diag != NULL);
                if (ktl.lock_diag != NULL) {
                    CHECK(ktl.lock_diag(lvol, 1u, &ln) == STFS_OK);
                    printf("   清表后 lock_diag(1) 占用槽数 = %u\n", (unsigned)ln);
                    CHECK(ln == 0u);   /* lock158：清表后占用槽数 = 0（对外可查） */
                    ln = 0u;
                    CHECK(ktl.lock_diag(lvol, 9u, &ln) == STFS_ERR_INVALID_ARG);
                    r.file = fa;
                    r.owner_id = 0u;
                    r.offset = 0u;
                    r.length = 10u;
                    r.flags = STFS_LOCK_EXCLUSIVE;
                    CHECK(t->file_lock(lvol, &r) == STFS_OK);
                    ln = 0u;
                    CHECK(ktl.lock_diag(lvol, 1u, &ln) == STFS_OK && ln == 1u);
                    CHECK(ktl.lock_diag(lvol, 2u, &ln) == STFS_OK && ln >= 1u);   /* 峰值 */
                    CHECK(t->file_unlock(lvol, &r) == STFS_OK);
                }
            }
            r.owner_id = 4242u;
            lrc = t->file_lock(lvol, &r);
            printf("   清表后另一持有者再取同一段            rc=%d（期望 0=OK）\n", (int)lrc);
            CHECK(lrc == STFS_OK);
            r.owner_id = 0u;

            stfs_mnt_unmount(&lm);
            CHECK(stfs_mnt_mount(&lm, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            lvol = stfs_mnt_volume(&lm);
            CHECK(lvol != STFS_HANDLE_INVALID);
            memset(lslots, 0, sizeof(lslots));
            stfs_meta_slots_attach(stfs_mnt_ctx(&lm), lslots, 8u);
            lo.flags = 0u;
            CHECK(t->file_open(lvol, &lo, &f2, &lat, NULL) == STFS_OK);
            r.file = f2;
            r.owner_id = 7777u;
            lrc = t->file_lock(lvol, &r);
            printf("   重挂载后独占 [0,10) owner=7777          rc=%d（期望 0=OK：锁不持久）\n",
                   (int)lrc);
            CHECK(lrc == STFS_OK);

            stfs_mnt_release(&lm);
        }
    }

    /* --- task-6（2026-12-31 补门禁）：ktbl 尾成员 dir_lookup_name 05 适配器 ---------
     * 真挂载卷：命中（目录/文件/Unicode 折叠名）返回 class/subject/attrs；缺名明确
     * NOT_FOUND；struct_size 闸门；坏父句柄穿透到 40 校验；名字借用 40 obj_scratch。 */
    {
        int t6_fails_before = g_fails;
        stfs_mnt_t           m;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t        vol = STFS_HANDLE_INVALID;
        stfs_handle_t        dh = STFS_HANDLE_INVALID;
        stfs_handle_t        fh = STFS_HANDLE_INVALID;
        stfs_meta_handle_slot_t slots[8];
        stfs_kernel_v1_t     k;
        stfs_dir_entry_t     ent;
        stfs_file_attrs_t    dat;
        stfs_file_attrs_t    fat;
        stfs_file_open_options_t fo;
        stfs_status_t        rc;
        const char *const    n_upper = "\xC3\x84" "rger.txt";
        const char *const    n_lower = "\xC3\xA4" "rger.txt";

        printf("-- task-6：ktbl dir_lookup_name 05 适配器（真挂载卷）--\n");
        memset(&k, 0, sizeof(k));
        k.struct_size = (uint32_t)sizeof(k);
        CHECK(t->kernel(&k) == STFS_OK);
        CHECK(k.dir_lookup_name != NULL);
        memset(&m, 0, sizeof(m));
        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            CHECK(stfs_mnt_format(&m, "dlookup", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            memset(slots, 0, sizeof(slots));
            stfs_meta_slots_attach(mctx, slots, 8u);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
        }
        if (vol != STFS_HANDLE_INVALID) {
            memset(&dat, 0, sizeof(dat));
            dat.struct_size = (uint32_t)sizeof(dat);
            rc = t->dir_create(vol, "subdir", 0u, 0u, &dh, &dat);
            CHECK(rc == STFS_OK);
            if (rc == STFS_OK) { CHECK(t->dir_close(vol, dh) == STFS_OK); }
            /* b1350：ktbl 可选成员 space_gate_nosp 适配器（40/30 闸门 NORMAL 拒数） */
            CHECK(k.space_gate_nosp != NULL);
            if (k.space_gate_nosp != NULL) {
                uint64_t sg0 = k.space_gate_nosp();
                stfs_cluster_t sgcl = 0u;
                stfs_status_t sgrc = stfs_meta_alloc_clusters(mctx, 0x00FFFFFFu,
                                                              (uint32_t)STFS_ST_PURPOSE_NORMAL, &sgcl);
                CHECK(sgrc == STFS_ERR_NO_SPACE);
                CHECK(k.space_gate_nosp() == sg0 + 1u);
            }
            memset(&ent, 0, sizeof(ent));
            ent.struct_size = (uint32_t)sizeof(ent);
            rc = k.dir_lookup_name(vol, vol, "subdir", &ent);
            CHECK(rc == STFS_OK);
            CHECK(ent.class_ == 1u);
            CHECK(ent.name_len == 6u && ent.name != NULL && memcmp(ent.name, "subdir", 6u) == 0);
            CHECK(ent.subject.a == dat.subject.a && ent.subject.kind == dat.subject.kind);
            CHECK(ent.folder_id == dat.folder_id && ent.file_id == dat.file_id);

            memset(&fo, 0, sizeof(fo));
            fo.struct_size = (uint32_t)sizeof(fo);
            fo.dir = vol;
            fo.component = "plain.bin";
            fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
            fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            memset(&fat, 0, sizeof(fat));
            fat.struct_size = (uint32_t)sizeof(fat);
            rc = t->file_open(vol, &fo, &fh, &fat, NULL);
            CHECK(rc == STFS_OK);
            /* 文件句柄当父目录：slot kind != DIR ⇒ INVALID_ARG（在 close 前验） */
            if (rc == STFS_OK) {
                memset(&ent, 0, sizeof(ent));
                ent.struct_size = (uint32_t)sizeof(ent);
                rc = k.dir_lookup_name(vol, fh, "plain.bin", &ent);
                CHECK(rc == STFS_ERR_INVALID_ARG);
                CHECK(t->file_close(fh) == STFS_OK);
            }
            memset(&ent, 0, sizeof(ent));
            ent.struct_size = (uint32_t)sizeof(ent);
            rc = k.dir_lookup_name(vol, vol, "PLAIN.BIN", &ent);
            CHECK(rc == STFS_OK);
            CHECK(ent.class_ == 0u);
            CHECK(ent.name_len == 9u && ent.name != NULL && memcmp(ent.name, "plain.bin", 9u) == 0);
            CHECK(ent.subject.a == fat.subject.a && ent.file_id == fat.file_id);
            CHECK(ent.size_bytes == fat.size_bytes && ent.modified_ns == fat.modified_ns &&
                  ent.ntfs_attrs == fat.ntfs_attrs);

            /* D5 Unicode 折叠名：创建 Ärger.txt，按 ärger.txt 查应返回同一主体 */
            memset(&fo, 0, sizeof(fo));
            fo.struct_size = (uint32_t)sizeof(fo);
            fo.dir = vol;
            fo.component = n_upper;
            fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
            fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            memset(&fat, 0, sizeof(fat));
            fat.struct_size = (uint32_t)sizeof(fat);
            rc = t->file_open(vol, &fo, &fh, &fat, NULL);
            CHECK(rc == STFS_OK);
            if (rc == STFS_OK) { CHECK(t->file_close(fh) == STFS_OK); }
            memset(&ent, 0, sizeof(ent));
            ent.struct_size = (uint32_t)sizeof(ent);
            rc = k.dir_lookup_name(vol, vol, n_lower, &ent);
            CHECK(rc == STFS_OK);
            CHECK(ent.subject.a == fat.subject.a && ent.class_ == 0u);
            CHECK(ent.name_len == 10u && ent.name != NULL && memcmp(ent.name, n_upper, 10u) == 0);

            /* 缺名：明确 NOT_FOUND */
            memset(&ent, 0, sizeof(ent));
            ent.struct_size = (uint32_t)sizeof(ent);
            rc = k.dir_lookup_name(vol, vol, "no_such_entry", &ent);
            CHECK(rc == STFS_ERR_NOT_FOUND);
            /* struct_size 闸门 / NULL / 坏父句柄 */
            ent.struct_size = 1u;
            rc = k.dir_lookup_name(vol, vol, "plain.bin", &ent);
            CHECK(rc == STFS_ERR_INVALID_ARG);
            ent.struct_size = (uint32_t)sizeof(ent);
            rc = k.dir_lookup_name(vol, vol, NULL, &ent);
            CHECK(rc == STFS_ERR_INVALID_ARG);
            rc = k.dir_lookup_name(vol, vol, "plain.bin", NULL);
            CHECK(rc == STFS_ERR_INVALID_ARG);
            /* 已关闭的目录槽（dh 与 fh 共用槽 0，现为空闲槽）⇒ INVALID_HANDLE；
             * 不用任意整数：40 的句柄是槽指针，slot_of 会解引用（契约外 UB）。 */
            rc = k.dir_lookup_name(vol, dh, "plain.bin", &ent);
            CHECK(rc == STFS_ERR_INVALID_HANDLE);
        }
        if (vol != STFS_HANDLE_INVALID || rc == STFS_OK) { stfs_mnt_release(&m); }
        if (g_fails == t6_fails_before) {
            printf("OK  task-6 ktbl dir_lookup_name 05 适配器（真挂载卷）：目录/文件/Unicode折叠名命中 + "
                   "字段/attrs/NOT_FOUND/struct_size/NULL/坏父句柄 断言全过\n");
        }
    }

    /* --- 事务旧形态（**无 volume**）**已退休**（R-12 D3 / task-27，v1.35.0）-------------------
     * 裁定 D′：ABI 槽位保留、实现真删、契约退休。判据（都有牙）：
     *   ① 退休桩任意入参恒回 STFS_ERR_NOT_SUPPORTED(-4)：txn=0 / 陌生 id / 进行中事务
     *      （旧真适配器曾对进行中事务回 OK、对反查不到回 -23，故这条能把"偷偷接回旧实现"打红）；
     *   ② 不触碰事务状态/不出参：退休调用后 out_commit_seq 哨兵不变、txn_state 仍 BEGUN，
     *      随后用 _ex 形态仍可正常 commit/abort（证明确实没改状态、没触卷）；
     *   ③ 两成员仍在表内（X 宏表完整性保留；表内 NULL = 0 另一段已验）。
     * 真挂载卷：确保"进行中事务"是真实事务，不是空句柄。 */
    {
        stfs_mnt_t           m;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t        vol = STFS_HANDLE_INVALID;
        stfs_txn_id_t        tx = 0u;
        stfs_txn_id_t        tx2 = 0u;
        stfs_seq_t           seq = 0u;
        uint32_t             st = 0u;
        stfs_status_t        rc;

        printf("-- 事务旧形态（无 volume）：v1.35.0 退休桩 → 恒 -4、不触卷；_ex 仍正常 --\n");
        memset(&m, 0, sizeof(m));
        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            CHECK(stfs_mnt_format(&m, "txn", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
        }

        /* ① 退休桩对三类入参都恒 -4（含 txn=0 / 陌生 id） */
        rc = t->txn_commit((stfs_txn_id_t)0u, 0u, &seq, NULL, NULL);
        printf("   退休桩 txn_commit(txn=0)            rc=%d（期望 -4）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);
        rc = t->txn_abort((stfs_txn_id_t)0u);
        printf("   退休桩 txn_abort (txn=0)            rc=%d（期望 -4）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);
        rc = t->txn_commit((stfs_txn_id_t)987654u, 0u, NULL, NULL, NULL);
        printf("   退休桩 txn_commit(txn=987654)       rc=%d（期望 -4）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);
        rc = t->txn_abort((stfs_txn_id_t)987654u);
        printf("   退休桩 txn_abort (txn=987654)       rc=%d（期望 -4）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);

        if (vol != STFS_HANDLE_INVALID) {
            /* ② 进行中事务：旧形态恒 -4、不改状态；随后 _ex 仍能正常 commit */
            CHECK(t->txn_begin(vol, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &tx) == STFS_OK);
            CHECK(tx != 0u);
            seq = (stfs_seq_t)0x5a5a5a5au;
            rc = t->txn_commit(tx, 0u, &seq, NULL, NULL);
            printf("   退休桩 txn_commit(进行中 %llu)     rc=%d（期望 -4）\n",
                   (unsigned long long)tx, (int)rc);
            CHECK(rc == STFS_ERR_NOT_SUPPORTED);
            CHECK(seq == (stfs_seq_t)0x5a5a5a5au);   /* 出参不写 */
            st = 0u;
            CHECK(stfs_meta_txn_state(vol, &st) == STFS_OK && st == (uint32_t)STFS_META_TXN_BEGUN);
            rc = t->txn_commit_ex(vol, tx, 0u, &seq, NULL, NULL);
            printf("   随后 _ex txn_commit_ex(进行中)      rc=%d（期望 0=OK）\n", (int)rc);
            CHECK(rc == STFS_OK);

            /* ③ abort 同构：进行中 abort 旧形态恒 -4、状态仍是 BEGUN；随后 _ex abort 成功 */
            CHECK(t->txn_begin(vol, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &tx2) == STFS_OK);
            CHECK(tx2 != 0u);
            rc = t->txn_abort(tx2);
            printf("   退休桩 txn_abort (进行中 %llu)     rc=%d（期望 -4）\n",
                   (unsigned long long)tx2, (int)rc);
            CHECK(rc == STFS_ERR_NOT_SUPPORTED);
            st = 0u;
            CHECK(stfs_meta_txn_state(vol, &st) == STFS_OK && st == (uint32_t)STFS_META_TXN_BEGUN);
            rc = t->txn_abort_ex(vol, tx2);
            printf("   随后 _ex txn_abort_ex(进行中)       rc=%d（期望 0=OK）\n", (int)rc);
            CHECK(rc == STFS_OK);
        }
        stfs_mnt_release(&m);
    }

    /* --- 2026-12-14（批 W）：`boot_table_read` 接 40 的 `stfs_meta_boot_probe` ----------------
     * 为什么目标是 40 而不是 20：两边都有真实现（20 的 `boot_table_parse` 按**布局公式**算 LBA；
     * 40 的 `boot_probe` 按**盘上总账记录**的 LBA 读 + 主→副降级），而"结构位置只有盘上记录
     * 这一个来源"是 2026-12 的裁定 ⇒ 卷作用域的 API 用 40 的探测，20 那份仍是引导期入口。
     * 判据（三条都能红）：
     *   ① **与桩可区分**：桩对任何输入回 -4；这里在真挂载卷上回 OK，且 entry_count / 条目
     *      与**格式化时写进去的那份逐字段相等**（不是"非 -4 就算过"）。
     *   ② **有牙负对照**：NULL out ⇒ -20；struct_size 小于本版 ⇒ -11；卷**关闭之后**再调 ⇒ -23
     *      （桩对这三者都回 -4）。
     *   ③ **变异自证**：把 `ea_boot_table_read` 的函数体改回 `return STFS_ERR_NOT_SUPPORTED;`
     *      ⇒ 本段红（还原后绿）。
     */
    {
        stfs_mnt_t                    m;
        stfs_meta_context_t          *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_meta_format_request_t    freq;
        stfs_handle_t                 vol = STFS_HANDLE_INVALID;
        stfs_safe_boot_table_result_t btr;
        stfs_status_t                 rc;

        printf("-- 2026-12-14：boot_table_read（40 的 boot_probe 是唯一实现点）--\n");
        memset(&m, 0, sizeof(m));
        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            /* 夹具的 format 只写 entry_count=0（空引导表）——那样"读到 0 条"与桩分不开。
             * 这里再用 40 的**同一个公开面**写一份带内核条目的引导表（不另造盘上格式）。 */
            CHECK(stfs_mnt_format(&m, "boot", 40u, 41u) == STFS_OK);
            memset(&freq, 0, sizeof(freq));
            freq.struct_size        = (uint32_t)sizeof(freq);
            freq.cluster_size       = 4096u;
            freq.boot_entry_count   = 1u;
            freq.root_log_cluster   = 40u;
            freq.checkpoint_cluster = 41u;
            freq.boot_entries[0].lba        = 40960u;   /* 扇区；落在数据区，避开总账区 */
            freq.boot_entries[0].size_bytes = 8192u;
            freq.boot_entries[0].crc32c     = 0x12345678u;
            freq.boot_entries[0].role       = STFS_BOOT_ROLE_KERNEL;
            CHECK(stfs_meta_ledger_format(mctx, &freq, NULL) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
        }

        memset(&btr, 0, sizeof(btr));
        btr.struct_size = (uint32_t)sizeof(btr);
        rc = t->boot_table_read(vol, &btr);
        printf("   boot_table_read(真挂载卷)           rc=%d entry_count=%u from_secondary=%u\n",
               (int)rc, (unsigned)btr.entry_count, (unsigned)btr.from_secondary);
        CHECK(rc == STFS_OK);
        CHECK(btr.struct_size == (uint32_t)sizeof(btr));
        CHECK(btr.entry_count == 1u);
        CHECK(btr.from_secondary == 0u);
        CHECK(btr.entries[0].role == STFS_BOOT_ROLE_KERNEL);
        CHECK(btr.entries[0].lba == 40960u);
        CHECK(btr.entries[0].size_bytes == 8192u);
        CHECK(btr.entries[0].crc32c == 0x12345678u);
        CHECK(btr.entries[1].role == STFS_BOOT_ROLE_UNUSED);  /* count 之外的条目按盘上约定 */

        /* ② 参数/句柄闸门：桩在这些输入上都回 -4，正是"桩 vs 参数错"的分界。 */
        rc = t->boot_table_read(vol, NULL);
        printf("   boot_table_read(out=NULL)           rc=%d（期望 -20）\n", (int)rc);
        CHECK(rc == STFS_ERR_INVALID_ARG);
        memset(&btr, 0, sizeof(btr));
        btr.struct_size = (uint32_t)sizeof(btr) - 1u;
        rc = t->boot_table_read(vol, &btr);
        printf("   boot_table_read(struct_size 小)     rc=%d（期望 -11）\n", (int)rc);
        CHECK(rc == STFS_ERR_STRUCT_SIZE_INVALID);
        btr.struct_size = (uint32_t)sizeof(btr);   /* 恢复本版布局，下一格才测到句柄闸门 */
        rc = t->boot_table_read(STFS_HANDLE_INVALID, &btr);
        printf("   boot_table_read(坏句柄)             rc=%d（期望 -23，不是 -4）\n", (int)rc);
        CHECK(rc == STFS_ERR_INVALID_HANDLE);

        if (vol != STFS_HANDLE_INVALID) {
            /* 关闭后再读：上下文 magic/state 由 40 清 ⇒ 只能 -23（不读悬空指针、不读旧值）。 */
            stfs_mnt_unmount(&m);
            memset(&btr, 0, sizeof(btr));
            btr.struct_size = (uint32_t)sizeof(btr);
            rc = t->boot_table_read(vol, &btr);
            printf("   boot_table_read(卷已关闭)           rc=%d（期望 -23）\n", (int)rc);
            CHECK(rc == STFS_ERR_INVALID_HANDLE);
        }
        stfs_mnt_release(&m);
    }

    /* --- task-63：window_begin/commit/status = 05→50 的薄适配器（**不是桩**）-------------------
     * 判据（每格都写清它为什么能红）：
     *   ① **与桩可区分**：桩对任何输入都回 -4；这里同一个成员给出 -20 / -11 / -4(🟦) / BUSY /
     *      OK / NOT_FOUND —— 后四种桩做不出来。
     *   ② **50 的判词原样透出**：没窗口 ⇒ NOT_FOUND（不是 OK+0）；窗口号不符 ⇒ -20；二次 begin ⇒ BUSY。
     *   ③ **空窗口完全无操作**：commit 回 OK 且 handed_over/mutated = 0，之后 status 回 NOT_FOUND
     *      （窗口真的关了）。这是今天 API 唯一可无损表达的形态（主体集窗口 = 🟥，见 assembly.c 段头）。
     *   ④ **拒绝性质**：wait=1 与未绑日志都回 -4，且都是 🟦 客观不允许；且都在**动作内**判（参数不被
     *      支持），不在派发点判 —— 按人类 2026-12-14「不下发 vs 不执行」原则，这里不属于派发决策。
     *      🟥 的两处（mutated 缓冲容量 / A-5 两字段）今天不可达，**这里不假装测过**。
     *   ⑤ **变异自证**（本轮实做）：把 `wres.window_id == wid` 的期望改成 0 ⇒ 本段红；
     *      把适配器的 wait 分支删掉 ⇒ wait=1 那格从 -4 变 0 ⇒ 本段红。还原后绿。
     */
    {
        stfs_mnt_t                   m;
        stfs_meta_context_t         *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t                vol = STFS_HANDLE_INVALID;
        stfs_fx_volume_t             fx;
        stfs_journal_context_t       jctx;
        stfs_journal_open_options_t  jopts;
        stfs_window_options_t        wopts;
        stfs_window_result_t         wres;
        uint8_t                     *jimg = NULL;
        uint8_t                     *jst = NULL;
        uint8_t                     *jscratch = NULL;
        uint64_t                    *jwords = NULL;
        uint64_t                     wid = 0u;
        uint64_t                     wid2 = 0u;
        int                          jopened = 0;
        stfs_status_t                rc;

        printf("-- task-63：window_begin/commit/status（真挂载卷 + 真打开的日志上下文）--\n");
        memset(&m, 0, sizeof(m));
        memset(&fx, 0, sizeof(fx));
        memset(&jctx, 0, sizeof(jctx));

        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            CHECK(stfs_mnt_format(&m, "win", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
        }

        /* 日志上下文**真打开**（不伪造 magic/state）：共享夹具的最小镜像 + 50 的 open，
         * 与 50 自己的用例同一手法（`ck_vol_open(..., facts.root_log_cluster)`）。 */
        jimg     = (uint8_t *)malloc((size_t)STFS_FX_VOLUME_SECTORS * 512u);
        jwords   = (uint64_t *)malloc(8u * 1024u * sizeof(uint64_t));
        jst      = (uint8_t *)malloc(4096u);
        jscratch = (uint8_t *)malloc(2u * (4096u - 8u));
        CHECK(jimg != NULL && jwords != NULL && jst != NULL && jscratch != NULL);
        if (jimg != NULL && jwords != NULL && jst != NULL && jscratch != NULL) {
            CHECK(stfs_fx_init(&fx, jimg, (uint64_t)STFS_FX_VOLUME_SECTORS * 512u, 4096u) == STFS_OK);
            CHECK(stfs_fx_build_minimal(&fx) == STFS_OK);
            jctx.struct_size = (uint32_t)sizeof(jctx);
            jctx.meta = NULL;
            stfs_fx_mk_safe_ctx(&fx, &jctx.storage.safe);
            jctx.storage.struct_size = (uint32_t)sizeof(stfs_st_context_t);
            jctx.storage.geometry.struct_size = (uint32_t)sizeof(stfs_st_geometry_t);
            jctx.storage.geometry.cluster_size = 4096u;
            jctx.storage.geometry.segment_count = 0u;
            jctx.storage.cache_memory = (uint8_t *)jwords;
            jctx.storage.cache_slots = 8u;
            jctx.storage.cache_bytes = 8u * STFS_STORAGE_BITMAP_SHARD_RECORD_BYTES;
            jctx.storage.cluster_scratch = jst;
            jctx.storage.cluster_scratch_bytes = 4096u;
            jctx.scratch = jscratch;
            jctx.scratch_bytes = (uint32_t)(2u * (4096u - 8u));
            memset(&jopts, 0, sizeof(jopts));
            jopts.struct_size  = (uint32_t)sizeof(jopts);
            jopts.cluster_size = 4096u;
            jopts.root_cluster = fx.facts.root_log_cluster;
            rc = stfs_journal_open(&jctx, &jopts);
            CHECK(rc == STFS_OK);   /* 打不开 ⇒ 下面的正例没有意义，先在这里红 */
            jopened = (rc == STFS_OK) ? 1 : 0;
            if (jopened != 0 && vol != STFS_HANDLE_INVALID) {
                /* task-165：非空窗口的 commit 要经 40 执行移交 ⇒ 与 open_ex 同口径绑 meta。 */
                jctx.meta = mctx;
                jctx.meta_handle = vol;
            }
        }

        memset(&wopts, 0, sizeof(wopts));
        wopts.struct_size = (uint32_t)sizeof(wopts);
        memset(&wres, 0, sizeof(wres));
        wres.struct_size = (uint32_t)sizeof(wres);

        /* 参数闸门 + 未绑日志（🟦） */
        rc = t->window_begin(vol, NULL, &wid);
        CHECK(rc == STFS_ERR_INVALID_ARG);
        rc = t->window_begin(vol, &wopts, NULL);
        CHECK(rc == STFS_ERR_INVALID_ARG);
        wopts.struct_size = (uint32_t)(offsetof(stfs_window_options_t, wait) +
                                       sizeof(((stfs_window_options_t *)0)->wait) - 1u);
        rc = t->window_begin(vol, &wopts, &wid);
        CHECK(rc == STFS_ERR_STRUCT_SIZE_INVALID);
        wopts.struct_size = (uint32_t)sizeof(wopts);
        rc = t->window_begin(vol, &wopts, &wid);
        printf("   window_begin(未绑日志)             rc=%d（🟦 卷上没有日志引擎）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);
        wopts.wait = 1u;
        rc = t->window_begin(vol, &wopts, &wid);
        printf("   window_begin(wait=1)               rc=%d（🟦 50 没有等待点）\n", (int)rc);
        CHECK(rc == STFS_ERR_NOT_SUPPORTED);
        wopts.wait = 0u;

        if (vol != STFS_HANDLE_INVALID && jopened != 0) {
            CHECK(stfs_meta_journal_bind(vol, &jctx, (uint32_t)sizeof(jctx)) == STFS_OK);

            /* 没开窗 ⇒ NOT_FOUND（**不是** OK+0） */
            memset(&wres, 0, sizeof(wres));
            wres.struct_size = (uint32_t)sizeof(wres);
            rc = t->window_status(vol, &wres);
            CHECK(rc == STFS_ERR_NOT_FOUND);

            rc = t->window_begin(vol, &wopts, &wid);
            printf("   window_begin(空窗口)               rc=%d wid=%llu\n",
                   (int)rc, (unsigned long long)wid);
            CHECK(rc == STFS_OK);
            CHECK(wid != 0u);

            /* 一次只允许一个窗口：二次 begin ⇒ BUSY（不许静默覆盖上一个窗口的待办） */
            wid2 = 0u;
            rc = t->window_begin(vol, &wopts, &wid2);
            printf("   window_begin(已有在途窗口)         rc=%d（期望 BUSY=-2）\n", (int)rc);
            CHECK(rc == STFS_ERR_BUSY);
            CHECK(wid2 == 0u);

            memset(&wres, 0, sizeof(wres));
            wres.struct_size = (uint32_t)sizeof(wres);
            rc = t->window_status(vol, &wres);
            CHECK(rc == STFS_OK);
            CHECK(wres.window_id == wid);   /* 窗口号来自公开 ctx 字段（唯一账本） */
            CHECK(wres.handed_over_count == 0u);
            CHECK(wres.mutated_count == 0u);

            /* 窗口号不符 ⇒ 50 的 INVALID_ARG（本层不重写） */
            memset(&wres, 0, sizeof(wres));
            wres.struct_size = (uint32_t)sizeof(wres);
            rc = t->window_commit(vol, wid + 1u, &wres);
            CHECK(rc == STFS_ERR_INVALID_ARG);

            memset(&wres, 0, sizeof(wres));
            wres.struct_size = (uint32_t)sizeof(wres);
            rc = t->window_commit(vol, wid, &wres);
            printf("   window_commit(空窗口)              rc=%d handed=%u mutated=%u\n",
                   (int)rc, (unsigned)wres.handed_over_count, (unsigned)wres.mutated_count);
            CHECK(rc == STFS_OK);
            CHECK(wres.window_id == wid);
            CHECK(wres.handed_over_count == 0u);
            CHECK(wres.mutated_count == 0u);
            CHECK(wres.converted_entries == 0u);
            CHECK(wres.deferred_entries == 0u);

            /* commit 后窗口真的关了 ⇒ NOT_FOUND */
            memset(&wres, 0, sizeof(wres));
            wres.struct_size = (uint32_t)sizeof(wres);
            rc = t->window_status(vol, &wres);
            CHECK(rc == STFS_ERR_NOT_FOUND);

            /* — task-165：非空主体集窗口（40 圈定集合 → 05 begin → 50 commit 执行） — */
            {
                stfs_subject_t             s_old;
                stfs_subject_t             s_new;
                stfs_txn_id_t              txn = 0u;
                stfs_meta_commit_result_t  cres;
                stfs_subject_t             affected[4];
                uint32_t                   acount = 4u;
                uint8_t                    pl[300];
                stfs_subject_query_result_t q;
                stfs_subject_t             mut[4];
                uint64_t                   wid3 = 0u;

                memset(&s_old, 0, sizeof(s_old));
                s_old.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
                s_old.a = 920u;
                s_new.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
                s_new.a = 921u;
                memset(pl, 0x5Au, sizeof(pl));
                /* 预置源/目标两个主体（40 公开面：txn_begin → stage_write → commit）。 */
                memset(&cres, 0, sizeof(cres));
                cres.struct_size = (uint32_t)sizeof(cres);
                CHECK(stfs_meta_txn_begin(vol, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn,
                                          NULL) == STFS_OK);
                CHECK(stfs_meta_txn_stage_write(vol, &s_old,
                                                (uint32_t)STFS_META_OBJ_FOLDER_LOG, 920u,
                                                0u, 0u, pl, 300u) == STFS_OK);
                memset(affected, 0, sizeof(affected));
                acount = 4u;
                CHECK(stfs_meta_txn_commit(vol, txn, 0u, NULL, affected, &acount,
                                           &cres) == STFS_OK);
                memset(&cres, 0, sizeof(cres));
                cres.struct_size = (uint32_t)sizeof(cres);
                CHECK(stfs_meta_txn_begin(vol, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn,
                                          NULL) == STFS_OK);
                CHECK(stfs_meta_txn_stage_write(vol, &s_new,
                                                (uint32_t)STFS_META_OBJ_FOLDER_LOG, 921u,
                                                0u, 0u, pl, 300u) == STFS_OK);
                memset(affected, 0, sizeof(affected));
                acount = 4u;
                CHECK(stfs_meta_txn_commit(vol, txn, 0u, NULL, affected, &acount,
                                           &cres) == STFS_OK);
                /* 冻结源主体 ⇒ 成为 40 眼中的「待移交」主体。 */
                CHECK(stfs_meta_subject_freeze(vol, &s_old, &s_new) == STFS_OK);

                /* 开窗：API 无主体集合入参；05 从 40 圈定集合喂给 50。 */
                wid3 = 0u;
                rc = t->window_begin(vol, &wopts, &wid3);
                printf("   window_begin(非空主体集)           rc=%d wid=%llu\n",
                       (int)rc, (unsigned long long)wid3);
                CHECK(rc == STFS_OK);
                CHECK(wid3 != 0u && wid3 != wid);

                memset(&wres, 0, sizeof(wres));
                wres.struct_size = (uint32_t)sizeof(wres);
                memset(mut, 0, sizeof(mut));
                wres.mutated_subjects = mut;
                wres.mutated_capacity = 4u;
                rc = t->window_commit(vol, wid3, &wres);
                CHECK(rc == STFS_OK);
                CHECK(wres.window_id == wid3);
                CHECK(wres.empty_window == 0u);
                CHECK(wres.handed_over_count == 1u);
                CHECK(wres.mutated_count == 1u);
                CHECK(wres.mutated_subjects[0].a == 921u);

                /* 提交后状态：目标 handed_over=1、世代 1→2；源 DEAD。 */
                memset(&q, 0, sizeof(q));
                q.struct_size = (uint32_t)sizeof(q);
                CHECK(stfs_meta_subject_query(vol, &s_new, &q) == STFS_OK);
                CHECK(q.handed_over == 1u);
                CHECK(q.subject.gen == 2u);
                memset(&q, 0, sizeof(q));
                q.struct_size = (uint32_t)sizeof(q);
                CHECK(stfs_meta_subject_query(vol, &s_old, &q) == STFS_OK);
                CHECK(q.state == (uint32_t)STFS_SUBJECT_STATE_DEAD);

                /* 没有待移交主体后，再开窗回到空窗口（现状不变）。 */
                wid3 = 0u;
                CHECK(t->window_begin(vol, &wopts, &wid3) == STFS_OK);
                memset(&wres, 0, sizeof(wres));
                wres.struct_size = (uint32_t)sizeof(wres);
                CHECK(t->window_commit(vol, wid3, &wres) == STFS_OK);
                CHECK(wres.empty_window == 1u);
                CHECK(wres.mutated_count == 0u);
            }

            CHECK(stfs_meta_journal_bind(vol, NULL, 0u) == STFS_OK);   /* 摘桥，别留野指针 */
        } else {
            printf("FAIL 窗口用例：卷/日志上下文没就绪，正例无法执行（不跳过）\n");
            g_fails++;
        }

        if (jopened != 0) { stfs_journal_close(&jctx); }
        free(jscratch); jscratch = NULL;
        free(jst);      jst = NULL;
        free(jwords);   jwords = NULL;
        free(jimg);     jimg = NULL;
        stfs_mnt_release(&m);
    }
    /* --- task-37：80 卷级实例接线（写路径权威递增 + 卸载 abort 暂存）---------------------
     * 走产品入口（持表调用 file_write / volume_close），不直接调 80 的入口，断言的读数是
     * 80 实例里的**世代映射 / 暂存位**（aux 区是调用方内存，测试可以按其公开结构读）。
     * 判据：
     *   ① 写提交把受影响主体的世代推进 ⇒ 映射里已登记的主体被 80 的权威入口推进到 40 给的世代；
     *      未登记的主体不被凭空塞进映射（映射是缓存索引，不存在可失效的条目）；
     *   ② volume_close 前暂存一个未提交条目 ⇒ 关闭后暂存位已清（abort 真的跑了）、tl_state=0。
     * 变异：删掉 ea_file_write 里的 bump / ea_volume_close 里的 abort ⇒ 对应断言变红。 */
    {
        stfs_mnt_t               tm;
        stfs_handle_t            tvol = STFS_HANDLE_INVALID;
        stfs_handle_t            tfh = STFS_HANDLE_INVALID;
        stfs_meta_handle_slot_t  tslots[8];
        stfs_meta_context_t     *tmctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_file_open_options_t fo;
        stfs_file_attrs_t        fat;

        stfs_tl_volume_t        *tl;
        ea_host_alloc_ctx_t     *hac;
        stfs_subject_t           key;
        stfs_gen_t               before = 0u, after = 0u;
        stfs_subject_t           aff[8];
        uint32_t                 ac = 0u;
        uint32_t                 i;
        int                      matched = 0;
        stfs_status_t            trc;

        printf("-- task-37：80 卷级实例接线（file_write 权威递增 / volume_close abort 暂存）--\n");
        memset(&tm, 0, sizeof(tm));
        memset(tslots, 0, sizeof(tslots));
        trc = stfs_mnt_init(&tm, 262144u, 4096u, (void *)tmctx, (uint32_t)sizeof(*tmctx));
        CHECK(trc == STFS_OK);
        if (trc == STFS_OK) {
            CHECK(stfs_mnt_format(&tm, "tl37", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&tm, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            tvol = stfs_mnt_volume(&tm);
            CHECK(tvol != STFS_HANDLE_INVALID);
            stfs_meta_slots_attach(stfs_mnt_ctx(&tm), tslots, 8u);

            /* aux 区（80 实例）：与 ea_volume_open 同一布局 —— 主区后紧跟 EA_AUX_BYTES。 */
            hac = (ea_host_alloc_ctx_t *)(void *)((uint8_t *)tmctx + sizeof(stfs_meta_context_t));
            tl  = (stfs_tl_volume_t *)(void *)((uint8_t *)tmctx + stfs_ea_main_bytes());
            CHECK(stfs_tl_volume_bind(tl, (uint32_t)STFS_TL_VOLUME_BYTES, NULL,
                                      ta37_block_read, NULL, ta37_module_locate, NULL) == STFS_OK);
            hac->tl_state = 1u;

            memset(&fo, 0, sizeof(fo));
            fo.struct_size = (uint32_t)sizeof(fo);
            fo.dir = tvol;
            fo.component = "tl37.bin";
            fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
            fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            memset(&fat, 0, sizeof(fat));
            trc = t->file_open(tvol, &fo, &tfh, &fat, NULL);
            CHECK(trc == STFS_OK);
            if (trc == STFS_OK) {
                stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(tfh, tvol);
                CHECK(slot != NULL);
                if (slot != NULL) {
                    key = slot->parent;   /* file_truncate 的 affected[0] = 所在目录主体（40 口径） */
                    if (key.gen == 0u) { key.gen = 1u; }
                    CHECK(stfs_tl_gen_map_register(&tl->gen_map, &key) == STFS_OK);
                    CHECK(stfs_tl_gen_map_current(&tl->gen_map, &key, &before) == STFS_OK);
                } else {
                    memset(&key, 0, sizeof(key));
                }

                memset(aff, 0, sizeof(aff));
                ac = 8u;
                trc = t->file_truncate(tfh, 16u, aff, &ac);
                printf("   file_truncate(16 B)                    rc=%d affected=%u\n",
                       (int)trc, (unsigned)ac);
                CHECK(trc == STFS_OK);
                CHECK(ac != 0u);
                for (i = 0u; i < ac; i++) {
                    if (stfs_tl_subject_same_key(&aff[i], &key) != 0) {
                        matched = 1;
                    }
                }
                if (matched != 0) {
                    CHECK(stfs_tl_gen_map_current(&tl->gen_map, &key, &after) == STFS_OK);
                    printf("   80 gen map: before=%u after=%u\n", (unsigned)before, (unsigned)after);
                    CHECK(after > before);
                } else {
                    printf("FAIL task-37：写提交的 affected 里没有已登记的主体（判据夹具需核对）\n");
                    g_fails++;
                }

                /* 暂存一条未提交条目 ⇒ volume_close 必须 abort 掉它（暂存不跨卸载存活）。 */
                CHECK(stfs_tl_volume_stage(tl, &key, 0x1234u) == STFS_OK);
                CHECK(tl->cache.staged_used == 1u);
                CHECK(t->volume_close(tvol) == STFS_OK);
                printf("   volume_close 后 staged_used=%u tl_state=%u\n",
                       (unsigned)tl->cache.staged_used, (unsigned)hac->tl_state);
                CHECK(tl->cache.staged_used == 0u);
                CHECK(hac->tl_state == 0u);
                tvol = STFS_HANDLE_INVALID;
            }
        }
        stfs_mnt_release(&tm);
    }
    /* --- O1（工单 #16，2026-12-09）：74 个 opcode 逐个可调 ---------------------------------
     * 与上面 #15 那段的分工：#15 判的是**函数表**（`stfs_api_v1_t` 的 76 个成员），
     * 这段判的是**操作码平面**（`stfs.h` 的 74 个 `STFS_OP_*`）—— 两者今天没有任何自动连接，
     * 所以必须各判一次：函数表全绿不代表“按码调用”能走通（反过来也是）。
     * 判据（`test/test_opcode.c`）：可调用指针空位 = 0；74 行逐个调用并打印 rc；
     * 桩对坏参数与 NULL 同码；五条负对照（清掉一个槽 / 丢地址 / 乱指 / 空串 / 没表）逐条能红。 */
    {
        int op_checks = 0;
        int op_fails = 0;

        (void)stfs_run_opcode_tests(&op_checks, &op_fails);
        g_fails += op_fails;
        if (op_fails == 0) {
            printf("OK  O1 opcode 派发表（05）：74 个 op 逐个可调、桩不判参、空位自检能红，"
                   "用例 %d 项全过\n", op_checks);
        }
    }
    {
        int wp_checks = 0;
        int wp_fails = 0;

        (void)stfs_run_window_public_tests(&wp_checks, &wp_fails);
        g_fails += wp_fails;
        if (wp_fails == 0) {
            printf("OK  task-63/D4 窗口公开面：经 stfs_query_interface 的三接口 + 与 50 对拍，"
                   "用例 %d 项全过\n", wp_checks);
        }
    }
    {
        int sc_checks = 0;
        int sc_fails = 0;

        (void)stfs_run_snapshot_clone_public_tests(&sc_checks, &sc_fails);
        g_fails += sc_fails;
        if (sc_fails == 0) {
            printf("OK  task-51/I5 snapshot_clone 公开面：经 stfs_query_interface 的"
                   "FULL 成功 / COW 如实拒 -4，用例 %d 项全过\n", sc_checks);
        }
    }
    {
        int rg_checks = 0;
        int rg_fails = 0;

        (void)stfs_run_recycle_grace_tests(&rg_checks, &rg_fails);
        g_fails += rg_fails;
        if (rg_fails == 0) {
            printf("OK  task-131 回收站宽限接线：meta_mem 给了 2 秒 ⇒ 40 上下文真的是 2 秒；"
                   "给 0 / 旧 struct_size ⇒ 仍是默认 7 天软保留，用例 %d 项全过\n", rg_checks);
        }
    }
    {
        int rc_checks = 0;
        int rc_fails = 0;

        (void)stfs_run_refcount_channel_tests(&rc_checks, &rc_fails);
        g_fails += rc_fails;
        if (rc_fails == 0) {
            printf("OK  task-208 引用计数缓冲通道：meta_mem 开 ⇒ 40 attach 真开；"
                   "关 / 旧 struct_size ⇒ 不读不调，用例 %d 项全过\n", rc_checks);
        }
    }
    { int cp_checks = 0, cp_fails = 0; (void)stfs_run_create_profile_tests(&cp_checks, &cp_fails); g_fails += cp_fails; if (cp_fails != 0) { printf("FAIL create_profile checks=%d fails=%d\n", cp_checks, cp_fails); } }
    {
        int ub_checks = 0;
        int ub_fails = 0;

        (void)stfs_run_used_bitmap_channel_tests(&ub_checks, &ub_fails);
        g_fails += ub_fails;
        if (ub_fails == 0) {
            printf("OK  task-232 位图快照写开关通道：05 set(1) ⇒ 40 位开、干净卸载写快照、重挂后 alloc_walk 走快路径；关 ⇒ 不写。用例 %d 项全过\n", ub_checks);
        }
    }
    {
        int sh_checks = 0;
        int sh_fails = 0;

        (void)stfs_run_selfheal_1b_tests(&sh_checks, &sh_fails);
        g_fails += sh_fails;
        if (sh_fails == 0) {
            printf("OK  SELFHEAL 1b 半格式化补全（格式 ⑳ format_resume）：用例 %d 项全过\n",
                   sh_checks);
        }
    }
    {
        int sh2_checks = 0;
        int sh2_fails = 0;

        (void)stfs_run_selfheal_2_tests(&sh2_checks, &sh2_fails);
        g_fails += sh2_fails;
        if (sh2_fails == 0) {
            printf("OK  SELFHEAL 2 脏位自写（attr_mark）：用例 %d 项全过\n",
                   sh2_checks);
        }
    }
    {
        int sd_checks = 0;
        int sd_fails = 0;

        (void)stfs_run_selfheal_damaged_tests(&sd_checks, &sd_fails);
        g_fails += sd_fails;
        if (sd_fails == 0) {
            printf("OK  SELFHEAL 2b ② 态无账只读（身份明、内容坏）：用例 %d 项全过\n",
                   sd_checks);
        }
    }
    /* 2026-12-21（属性并集 v2 公开面）：file_get_attr/file_set_attr 按 struct_size 分派 v2（文件+目录）。
     *   判据：v2 读 get 默认值；v2 写 mode/uid/gid/特殊位 + NTFS 位；再读保真；v1 152 形态仍可用；
     *   v2 目录句柄（属性落父目录槽 + 首次写触发 v1 目录块升 v2）；负对照（SD/xattr/size 未落盘 ⇒ NOT_SUPPORTED）。 */
    {
        stfs_mnt_t               avm;
        stfs_handle_t            avol = STFS_HANDLE_INVALID;
        stfs_handle_t            afh = STFS_HANDLE_INVALID;
        stfs_handle_t            adh = STFS_HANDLE_INVALID;
        stfs_meta_handle_slot_t  aslots[8];
        stfs_meta_context_t     *amctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_file_open_options_t afo;
        stfs_file_attrs_v2_t     av2, agot;
        stfs_file_attrs_patch_v2_t ap;
        stfs_file_attrs_t        av1;
        stfs_subject_t           aaff;
        uint32_t                 aac = 0u;
        stfs_status_t            arc;

        printf("-- 属性并集 v2 公开面（v2 get/set 经 05 适配到 40；文件+目录）--\n");
        memset(&avm, 0, sizeof(avm));
        memset(aslots, 0, sizeof(aslots));
        arc = stfs_mnt_init(&avm, 262144u, 4096u, (void *)amctx, (uint32_t)sizeof(*amctx));
        CHECK(arc == STFS_OK);
        if (arc == STFS_OK) {
            CHECK(stfs_mnt_format(&avm, "av2", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&avm, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            avol = stfs_mnt_volume(&avm);
            CHECK(avol != STFS_HANDLE_INVALID);
            stfs_meta_slots_attach(stfs_mnt_ctx(&avm), aslots, 8u);
            memset(&afo, 0, sizeof(afo));
            afo.struct_size = (uint32_t)sizeof(afo);
            afo.dir = avol;
            afo.component = "av2.bin";
            afo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            arc = t->file_open(avol, &afo, &afh, NULL, NULL);
            CHECK(arc == STFS_OK);
            arc = t->dir_create(avol, "av2d", 0u, 0u, &adh, NULL);
            CHECK(arc == STFS_OK);
            if (arc == STFS_OK) {
                /* v2 读文件：默认 0644 / uid=gid=0 / v1 字段同旧 */
                memset(&av2, 0, sizeof(av2));
                av2.v1.struct_size = (uint32_t)sizeof(av2);
                arc = t->file_get_attr(afh, 0u, &av2.v1);
                CHECK(arc == STFS_OK);
                CHECK(av2.v1.struct_size == (uint32_t)sizeof(av2));
                CHECK(av2.attr_ver == (uint32_t)STFS_FILE_ATTRS_V2_VERSION);
                CHECK(av2.posix_mode == 0644u);
                CHECK(av2.uid == 0u && av2.gid == 0u);
                CHECK((av2.v1.ntfs_attrs & 0x20u) != 0u);
                CHECK(av2.v1.class_ == 0u);
                /* v2 写文件：mode 0640 + uid/gid + HIDDEN|SYSTEM */
                memset(&ap, 0, sizeof(ap));
                ap.v1.struct_size = (uint32_t)sizeof(ap);
                ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_POSIX_MODE | (uint64_t)STFS_ATTR_PATCH_UID |
                             (uint64_t)STFS_ATTR_PATCH_GID | (uint64_t)STFS_ATTR_PATCH_SPECIAL_BITS |
                             (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS;
                ap.posix_mode = 0640u;
                ap.uid = 1000u;
                ap.gid = 1001u;
                ap.special_bits = 0x06u;   /* HIDDEN|SYSTEM */
                ap.v1.ntfs_attrs = 0x00000006u;
                memset(&aaff, 0, sizeof(aaff));
                aac = 0u;
                arc = t->file_set_attr(afh, &ap.v1, &aaff, &aac);
                CHECK(arc == STFS_OK);
                CHECK(aac == 1u);
                memset(&agot, 0, sizeof(agot));
                agot.v1.struct_size = (uint32_t)sizeof(agot);
                arc = t->file_get_attr(afh, 0u, &agot.v1);
                CHECK(arc == STFS_OK);
                CHECK(agot.posix_mode == 0640u);
                CHECK(agot.uid == 1000u && agot.gid == 1001u);
                CHECK((agot.v1.ntfs_attrs & 0x06u) == 0x06u);
                CHECK((agot.v1.ntfs_attrs & 0x10u) == 0u);
                /* 旧 v1 形态（152）仍可读，struct_size 回 152 */
                memset(&av1, 0, sizeof(av1));
                av1.struct_size = (uint32_t)sizeof(av1);
                arc = t->file_get_attr(afh, 0u, &av1);
                CHECK(arc == STFS_OK);
                CHECK(av1.struct_size == (uint32_t)sizeof(av1));
                CHECK((av1.ntfs_attrs & 0x06u) == 0x06u);
                /* v2 目录：默认 mode 0755 / class=1 / DIRECTORY；写 mode 0700 + HIDDEN|SYSTEM */
                memset(&av2, 0, sizeof(av2));
                av2.v1.struct_size = (uint32_t)sizeof(av2);
                arc = t->file_get_attr(adh, 0u, &av2.v1);
                CHECK(arc == STFS_OK);
                CHECK(av2.posix_mode == 0755u);
                CHECK(av2.v1.class_ == 1u);
                CHECK((av2.v1.ntfs_attrs & 0x10u) != 0u);
                memset(&ap, 0, sizeof(ap));
                ap.v1.struct_size = (uint32_t)sizeof(ap);
                ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_POSIX_MODE | (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS;
                ap.posix_mode = 0700u;
                ap.v1.ntfs_attrs = 0x00000016u;   /* DIRECTORY|HIDDEN|SYSTEM */
                arc = t->file_set_attr(adh, &ap.v1, &aaff, &aac);
                CHECK(arc == STFS_OK);
                memset(&agot, 0, sizeof(agot));
                agot.v1.struct_size = (uint32_t)sizeof(agot);
                arc = t->file_get_attr(adh, 0u, &agot.v1);
                CHECK(arc == STFS_OK);
                CHECK(agot.posix_mode == 0700u);
                CHECK((agot.v1.ntfs_attrs & 0x16u) == 0x16u);
                CHECK(agot.v1.class_ == 1u);
                /* 负对照：阶段 B 字段 / 改尺寸 / 未定义位 / 非目录 DIRECTORY 位 */
                memset(&ap, 0, sizeof(ap));
                ap.v1.struct_size = (uint32_t)sizeof(ap);
                ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_SD_REF;
                CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_NOT_SUPPORTED);
                ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_SIZE_BYTES;
                CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_NOT_SUPPORTED);
                ap.v1.mask = (uint64_t)1u << 40;
                CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_INVALID_ARG);
                ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_NTFS_ATTRS;
                ap.v1.ntfs_attrs = 0x00000010u;   /* 文件写 DIRECTORY ⇒ 拒 */
                CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_INVALID_ARG);
                /* 坏句柄 + v2 struct_size */
                CHECK(t->file_get_attr(STFS_HANDLE_INVALID, 0u, &agot.v1) == STFS_ERR_INVALID_HANDLE);
                CHECK(t->file_set_attr(STFS_HANDLE_INVALID, &ap.v1, NULL, NULL) == STFS_ERR_INVALID_HANDLE);
                /* v1.32.0（B 段）：属性 blob 通道经公开表 + sec_flags 补丁 + raw ref 仍拒 */
                {
                    uint8_t bs[40], bx[56], bbuf[80];
                    uint32_t bl = 0u, bi;
                    stfs_file_attrs_v2_t ap2;
                    for (bi = 0u; bi < (uint32_t)sizeof(bs); bi++) { bs[bi] = (uint8_t)(0x20u + bi); }
                    for (bi = 0u; bi < (uint32_t)sizeof(bx); bi++) { bx[bi] = (uint8_t)(0x60u + bi); }
                    CHECK(t->attr_blob_get(afh, STFS_ATTR_BLOB_SD, bbuf, (uint32_t)sizeof(bbuf), &bl) == STFS_ERR_NOT_FOUND);
                    CHECK(t->attr_blob_set(afh, STFS_ATTR_BLOB_SD, bs, 40u, &aaff, &aac) == STFS_OK);
                    CHECK(t->attr_blob_set(afh, STFS_ATTR_BLOB_XATTR, bx, 56u, NULL, NULL) == STFS_OK);
                    CHECK(t->attr_blob_get(afh, STFS_ATTR_BLOB_SD, NULL, 0u, &bl) == STFS_ERR_BUFFER_TOO_SMALL && bl == 40u);
                    memset(bbuf, 0, sizeof(bbuf)); CHECK(t->attr_blob_get(afh, STFS_ATTR_BLOB_SD, bbuf, 80u, &bl) == STFS_OK && bl == 40u && memcmp(bbuf, bs, 40u) == 0);
                    memset(&ap2, 0, sizeof(ap2)); ap2.v1.struct_size = (uint32_t)sizeof(ap2);
                    CHECK(t->file_get_attr(afh, 0u, &ap2.v1) == STFS_OK);
                    CHECK(ap2.sd_cluster != 0u && ap2.sd_bytes == 40u && ap2.xattr_cluster != 0u && ap2.xattr_bytes == 56u && (ap2.attr_flags & 0x6u) == 0x6u);
                    CHECK(t->attr_blob_set(afh, STFS_ATTR_BLOB_XATTR, NULL, 0u, NULL, NULL) == STFS_OK);
                    CHECK(t->attr_blob_get(afh, STFS_ATTR_BLOB_XATTR, bbuf, 80u, &bl) == STFS_ERR_NOT_FOUND);
                    memset(&ap, 0, sizeof(ap)); ap.v1.struct_size = (uint32_t)sizeof(ap);
                    ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_SEC_FLAGS; ap.sec_flags = (uint32_t)STFS_ATTR_SEC_INHERIT_SD;
                    CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_OK);
                    memset(&ap2, 0, sizeof(ap2)); ap2.v1.struct_size = (uint32_t)sizeof(ap2);
                    CHECK(t->file_get_attr(afh, 0u, &ap2.v1) == STFS_OK && ap2.sec_flags == (uint32_t)STFS_ATTR_SEC_INHERIT_SD);
                    ap.sec_flags = 0x80000000u; CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_INVALID_ARG);
                    ap.v1.mask = (uint64_t)STFS_ATTR_PATCH_XATTR_REF; CHECK(t->file_set_attr(afh, &ap.v1, NULL, NULL) == STFS_ERR_NOT_SUPPORTED);
                    CHECK(t->attr_blob_set(afh, 99u, bs, 40u, NULL, NULL) == STFS_ERR_INVALID_ARG);
                    CHECK(t->attr_blob_set(STFS_HANDLE_INVALID, STFS_ATTR_BLOB_SD, bs, 40u, NULL, NULL) == STFS_ERR_INVALID_HANDLE);
                }
            }
            stfs_meta_slots_attach(stfs_mnt_ctx(&avm), NULL, 0u);
            (void)t->volume_close(avol);
            stfs_mnt_release(&avm);
        }
    }

    /* --- W1B Step D1b：ktbl ㉛ 两段式 file_write 六成员（568 → 616 B）----------
     * ① 表尺寸/六成员非 NULL；② 旧 568 B 调用方容量只写前缀、尾部不碰；
     * ③ prep_info/prep_bytes 能力与边界；④ 真挂载卷上 begin→data→commit 与
     *    begin→data→abort 经 05 适配器行为（内容读回逐字节校验）。 */
    {
        stfs_kernel_v1_t k;
        stfs_kernel_v1_t oldk;
        stfs_write_prep_info_t info;
        stfs_write_prepare_result_t pr;
        stfs_write_result_t wr;
        stfs_write_options_t wo;
        stfs_read_options_t ro;
        stfs_read_result_t rr;
        stfs_buffer_segment_t seg;
        stfs_buffer_segment_t rseg;
        stfs_file_open_options_t fo;
        stfs_file_attrs_t fat;
        stfs_mnt_t m;
        stfs_meta_context_t *mctx = (stfs_meta_context_t *)(void *)ta_ctx_buf.raw;
        stfs_handle_t vol = STFS_HANDLE_INVALID;
        stfs_handle_t fh = STFS_HANDLE_INVALID;
        stfs_meta_handle_slot_t slots[8];
        static union { uint64_t a; uint8_t raw[262144]; } tok;   /* H-262：prep token 含 128KiB staging（驱动上限 256KiB） */
        static uint8_t p1[5000], p2[10000], p3[50], rbuf[15000];
        uint32_t tokb, i;
        stfs_status_t rc;
        int m_ok = 0;

        printf("-- W1B D1b：ktbl ㉛ file_write_prep_* 六成员（05 适配器）--\n");
        CHECK(sizeof(stfs_kernel_v1_t) == 616u);
        CHECK(sizeof(stfs_write_prepare_result_t) == 32u);
        CHECK(sizeof(stfs_write_prep_info_t) == 24u);
        memset(&k, 0, sizeof(k));
        k.struct_size = (uint32_t)sizeof(k);
        CHECK(t->kernel(&k) == STFS_OK);
        CHECK(k.file_write_prep_bytes != NULL);
        CHECK(k.file_write_prepare_begin != NULL);
        CHECK(k.file_write_prepare_data != NULL);
        CHECK(k.file_write_commit != NULL);
        CHECK(k.file_write_abort != NULL);
        CHECK(k.file_write_prep_info != NULL);
        /* 旧 568 B 调用方：只写容量前缀，568..615 必须原样（0xAA 哨兵）；回报库侧 616。 */
        memset(&oldk, 0xAA, sizeof(oldk));
        oldk.struct_size = 568u;
        CHECK(t->kernel(&oldk) == STFS_OK);
        CHECK(oldk.struct_size == 616u);
        for (i = 568u; i < (uint32_t)sizeof(oldk); i++) {
            if (((const uint8_t *)&oldk)[i] != 0xAAu) { break; }
        }
        CHECK(i == (uint32_t)sizeof(oldk));
        CHECK(oldk.space_gate_nosp != NULL);

        /* prep_bytes：1..1MiB 有效，0 / >1MiB 返回 0 */
        CHECK(k.file_write_prep_bytes(0u) == 0u);
        CHECK(k.file_write_prep_bytes((1u << 20) + 1u) == 0u);
        tokb = k.file_write_prep_bytes(1u << 20);
        CHECK(tokb > 0u && tokb <= 262144u);
        CHECK(tokb == k.file_write_prep_bytes(5000u));
        CHECK((tokb % 8u) == 0u);
        CHECK(tokb <= (uint32_t)sizeof(tok.raw));

        /* prep_info：caps/max_write_len/max_runs/token_bytes_hint + struct_size 闸门 */
        memset(&info, 0, sizeof(info));
        info.struct_size = (uint32_t)sizeof(info);
        CHECK(k.file_write_prep_info(&info) == STFS_OK);
        CHECK(info.struct_size == (uint32_t)sizeof(info));
        CHECK((info.caps & STFS_WRITE_PREP_CAP_OVERWRITE) != 0u);
        CHECK((info.caps & STFS_WRITE_PREP_CAP_APPEND) != 0u);
        CHECK((info.caps & STFS_WRITE_PREP_CAP_PARTIAL_TAIL) != 0u);
        CHECK((info.caps & STFS_WRITE_PREP_CAP_SPARSE) == 0u);
        CHECK(info.max_write_len == (1u << 20));
        CHECK(info.max_runs > 0u && info.max_runs <= 64u);
        CHECK(info.token_bytes_hint == tokb);
        CHECK(info.reserved0 == 0u);
        info.struct_size = 4u;
        CHECK(k.file_write_prep_info(&info) == STFS_ERR_STRUCT_SIZE_INVALID);
        CHECK(k.file_write_prep_info(NULL) == STFS_ERR_INVALID_ARG);
        info.struct_size = 0u;
        CHECK(k.file_write_prep_info(&info) == STFS_OK && info.struct_size == (uint32_t)sizeof(info));

        /* 真挂载卷：build 初始文件（旧 file_write），再走两段式 append / abort / overwrite */
        memset(&m, 0, sizeof(m));
        rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)mctx, (uint32_t)sizeof(*mctx));
        CHECK(rc == STFS_OK);
        if (rc == STFS_OK) {
            m_ok = 1;
            CHECK(stfs_mnt_format(&m, "prepd1b", 40u, 41u) == STFS_OK);
            CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK);
            memset(slots, 0, sizeof(slots));
            stfs_meta_slots_attach(mctx, slots, 8u);
            vol = stfs_mnt_volume(&m);
            CHECK(vol != STFS_HANDLE_INVALID);
        }
        if (vol != STFS_HANDLE_INVALID) {
            for (i = 0u; i < (uint32_t)sizeof(p1); i++) { p1[i] = (uint8_t)(i * 7u + 3u); }
            for (i = 0u; i < (uint32_t)sizeof(p2); i++) { p2[i] = (uint8_t)(i * 11u + 5u); }
            for (i = 0u; i < (uint32_t)sizeof(p3); i++) { p3[i] = (uint8_t)(0xA0u + i); }
            memset(&fo, 0, sizeof(fo));
            fo.struct_size = (uint32_t)sizeof(fo);
            fo.dir = vol;
            fo.component = "prep.bin";
            fo.access = (uint64_t)STFS_ACCESS_READ | (uint64_t)STFS_ACCESS_WRITE;
            fo.flags = (uint64_t)STFS_FILE_FLAG_CREATE;
            memset(&fat, 0, sizeof(fat));
            fat.struct_size = (uint32_t)sizeof(fat);
            rc = t->file_open(vol, &fo, &fh, &fat, NULL);
            CHECK(rc == STFS_OK);
        }
        if (fh != STFS_HANDLE_INVALID) {
            memset(&seg, 0, sizeof(seg));
            seg.offset = 0u; seg.length = (uint32_t)sizeof(p1);
            memset(&wo, 0, sizeof(wo));
            wo.struct_size = (uint32_t)sizeof(wo);
            wo.handle = fh;
            wo.offset = 0u;
            wo.base = p1;
            wo.segment_count = 1u;
            wo.segments = &seg;
            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            CHECK(t->file_write(&wo, &wr) == STFS_OK);
            CHECK(wr.bytes_written == (uint64_t)sizeof(p1));

            /* ① append 10000（尾块非块边界：TAIL_REPLACE + 新增块） */
            seg.length = (uint32_t)sizeof(p2);
            wo.offset = (uint64_t)sizeof(p1);
            wo.base = p2;
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = (uint32_t)sizeof(pr);
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, tokb, &pr) == STFS_OK);
            CHECK(pr.struct_size == (uint32_t)sizeof(pr));
            CHECK(pr.flags == (STFS_WRITE_PREP_FLAG_APPEND | STFS_WRITE_PREP_FLAG_TAIL_REPLACE));
            CHECK(pr.reserved_clusters == 3u);
            CHECK(pr.runs >= 1u);
            CHECK(pr.data_bytes == (uint64_t)sizeof(p2));
            CHECK(k.file_write_prepare_data(vol, tok.raw, &wo) == STFS_OK);
            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            CHECK(k.file_write_commit(vol, tok.raw, &wr) == STFS_OK);
            CHECK(wr.bytes_written == (uint64_t)sizeof(p2));
            memset(rbuf, 0, sizeof(rbuf));
            memset(&rseg, 0, sizeof(rseg));
            rseg.offset = 0u; rseg.length = (uint32_t)sizeof(rbuf);
            memset(&ro, 0, sizeof(ro));
            ro.struct_size = (uint32_t)sizeof(ro);
            ro.handle = fh;
            ro.offset = 0u;
            ro.base = rbuf;
            ro.segment_count = 1u;
            ro.verify = (uint32_t)STFS_VERIFY_NONE;
            ro.allow_partial = 0u;
            ro.segments = &rseg;
            memset(&rr, 0, sizeof(rr));
            rr.struct_size = (uint32_t)sizeof(rr);
            CHECK(t->file_read(&ro, &rr) == STFS_OK);
            CHECK(rr.bytes_read == (uint64_t)sizeof(rbuf));
            CHECK(memcmp(rbuf, p1, sizeof(p1)) == 0);
            CHECK(memcmp(rbuf + sizeof(p1), p2, sizeof(p2)) == 0);

            /* ② 覆盖 begin → data → abort：内容必须保持 append 后的结果 */
            seg.length = (uint32_t)sizeof(p3);
            wo.offset = 100u;
            wo.base = p3;
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = (uint32_t)sizeof(pr);
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, tokb, &pr) == STFS_OK);
            CHECK(pr.flags == STFS_WRITE_PREP_FLAG_OVERWRITE && pr.reserved_clusters == 1u);
            CHECK(k.file_write_prepare_data(vol, tok.raw, &wo) == STFS_OK);
            k.file_write_abort(vol, tok.raw);
            memset(rbuf, 0, sizeof(rbuf));
            CHECK(t->file_read(&ro, &rr) == STFS_OK);
            CHECK(memcmp(rbuf, p1, sizeof(p1)) == 0 && memcmp(rbuf + sizeof(p1), p2, sizeof(p2)) == 0);

            /* ③ 覆盖 begin → data → commit：只改 [100,150) */
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = (uint32_t)sizeof(pr);
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, tokb, &pr) == STFS_OK);
            CHECK(k.file_write_prepare_data(vol, tok.raw, &wo) == STFS_OK);
            memset(&wr, 0, sizeof(wr));
            wr.struct_size = (uint32_t)sizeof(wr);
            CHECK(k.file_write_commit(vol, tok.raw, &wr) == STFS_OK);
            CHECK(wr.bytes_written == (uint64_t)sizeof(p3));
            memset(rbuf, 0, sizeof(rbuf));
            CHECK(t->file_read(&ro, &rr) == STFS_OK);
            CHECK(memcmp(rbuf, p1, 100u) == 0);
            CHECK(memcmp(rbuf + 100u, p3, sizeof(p3)) == 0);
            CHECK(memcmp(rbuf + 150u, p1 + 150u, sizeof(p1) - 150u) == 0);
            CHECK(memcmp(rbuf + sizeof(p1), p2, sizeof(p2)) == 0);

            /* ④ struct_size / token_bytes / 状态闸门（经适配器） */
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = 4u;
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, tokb, &pr) == STFS_ERR_STRUCT_SIZE_INVALID);
            pr.struct_size = (uint32_t)sizeof(pr);
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, 8u, &pr) == STFS_ERR_BUFFER_TOO_SMALL);
            CHECK(k.file_write_prepare_begin(vol, &wo, tok.raw, tokb, NULL) == STFS_ERR_INVALID_ARG);
            CHECK(k.file_write_prepare_data(vol, tok.raw, &wo) == STFS_ERR_INVALID_ARG);
            CHECK(k.file_write_commit(vol, tok.raw, &wr) == STFS_ERR_INVALID_ARG);
            CHECK(k.file_write_prep_bytes(5001u) == tokb);
            CHECK(k.file_write_prepare_begin(vol, &wo, NULL, tokb, &pr) == STFS_ERR_INVALID_ARG);

            CHECK(t->file_close(fh) == STFS_OK);
            fh = STFS_HANDLE_INVALID;
        }
        if (m_ok != 0) {
            stfs_meta_slots_attach(mctx, NULL, 0u);
            (void)t->volume_close(vol);
            stfs_mnt_release(&m);
        }
    }

    if (g_fails == 0) {
        /* 计数口径（COMMENT-STANDARD R7：**不写会漂的数字**，写得住的是这三个事实）：
         *   ① `stfs_ea_table_gaps()` 现数 ⇒ 表内 NULL = 0；
         *   ② 结构体成员数是**布局事实**（编译期 `sizeof` 定）；
         *   ③ "还有几个桩"以**本段逐个调用**的输出为准（上面那一段逐行打印 rc），
         *      不在这里手抄一个数 —— 2026-12-09 audit §0.7 的反例正是手抄计数。 */
        printf("OK  05-API装配层：装配点 + 两支入口 + 3 条有牙负对照全过"
                 "（表内 NULL = 0（现数）；结构体共 82 个函数成员 ⇒ 如实 NOT_SUPPORTED 的桩"
                 "见上方逐行 rc，计数不进文案；"
               "本段新增 alloc_walk；薄适配器与直接别名混用，逐条取证见本文件 ⑧/⑨ 段）\n");
        printf("OK  E5 生产消费面（C-44）：取表者 + 使用者用例 %d 项全过"
               "（信封派发到真实表成员；无效句柄 ⇒ 40 的 INVALID_HANDLE）\n", e5_checks);
    }
    return g_fails == 0 ? 0 : 1;
}
