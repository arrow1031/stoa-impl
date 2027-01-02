/* ktbl_handshake.h — 内核子表（`stfs_kernel_v1_t`）的**尺寸握手与成员分档**
 * ============================================================================
 * 为什么单独一个头：这段判定必须**能被宿主测试直接跑**（不依赖 NT 头、不依赖驱动全局），
 * 否则「完整 / 缺一个可选 / 缺一个必需」这三条判据只能靠真机冷启动去碰 —— 那是判据，
 * 但它贵到没人会跑。放头里：驱动 include 它、宿主用例也 include 它，**同一份实现**。
 *
 * 口径（尺寸握手，2026-12-16；尾部加性 / 不抬 MINOR；契约侧只改注释，不改布局）：
 *   · 入参：调用方把 `ktbl.struct_size` 填成**自己缓冲的字节数**（0 = 老调用方）。
 *   · 出参：库回报它那边的完整尺寸（协商路径）或兼容前缀长度（0 入参路径）。
 *   · 判定：只要**必需成员前缀**完整 ⇒ 不 fail-closed；缺可选项 ⇒ 降级 + 记账；
 *     缺必需项 ⇒ fail-closed。**判据里不许出现「与自身期望精确相等」**。
 *
 * 必需 vs 可选的判定规则（新增成员必须按这条走）：
 *   · 必需 = 驱动在**每个使用点无条件解引用**的成员（有一处不判 NULL 就会 BSOD）。
 *   · 可选 = 驱动在**每个使用点先判 NULL 并降级**的成员（样板：v1.31 的 `walk_diag`）。
 *   · 位置：必需成员必须全部落在 `STFS_WIN_KTBL_REQUIRED_BYTES` 前缀内；
 *     可选成员只能在这个前缀**之后**（尾追加）。加一个必需成员 = 抬前缀 + 改必需单 + 改驱动调用点。
 */
#ifndef STFS_WIN_KTBL_HANDSHAKE_H
#define STFS_WIN_KTBL_HANDSHAKE_H

#include "stfs.h"
#include <stddef.h>

/* ── 必需前缀：v1.31.0 的 46 个必需成员到 `usn_read` 为止，共 384 字节 ──────────
 * 为什么是 384 而不是 `sizeof`：必需成员的定义不许随「库里又加了什么」漂移。
 * 改这个数字 = 改「旧驱动还能不能挂载」的承诺 ⇒ 必须同时改下面 X 单与驱动调用点。 */
#define STFS_WIN_KTBL_REQUIRED_BYTES 384u
#define STFS_WIN_KTBL_MEMBERS_EXPECTED 46u

/* 必需成员单：**唯一来源**。加成员/删成员只改这里，计数断言与逐成员边界断言自动跟着走。
 * 纪律：这张单子里的每个成员，驱动里**任何**使用点都不得判 NULL 后继续。 */
#define STFS_WIN_KTBL_REQUIRED_MEMBERS(X) \
    X(slots_attach) X(slot_of) X(slot_alloc) X(slot_free) \
    X(name_fold_eq) X(cluster_is_bad) \
    X(blk_alloc_ctx_bytes) X(blk_alloc_init) X(blk_alloc_note_extent) \
    X(blk_alloc_seal) X(blk_alloc_reserve) X(blk_alloc_release) \
    X(blk_alloc_states) X(blk_alloc_space) X(blk_alloc_diag) \
    X(blk_alloc_hold) X(blk_alloc_unhold) \
    X(geometry_default) X(path_resolve) \
    X(journal_head_init) X(journal_ctx_bytes) X(journal_open_ex) \
    X(journal_close_ex) X(journal_head_write_ex) X(journal_head_read_ex) \
    X(journal_attach_storage_ex) X(smart_poll) \
    X(crc32c) X(volume_state) X(volume_set_flags) X(ledger_parse) \
    X(volume_attach_storage) X(slots_bytes) X(meta_mem_plan) X(consts) \
    X(blk_alloc_scratch_bytes) X(journal_scratch_bytes) X(journal_replay) \
    X(journal_region_set_from_geometry_ex) \
    X(blk_cooling_bytes) X(blk_cooling_init) X(blk_cooling_pin) \
    X(blk_cooling_sweep) X(blk_cooling_diag) \
    X(usn_state) X(usn_read)

/* 可选成员单：**必须**全部位于必需前缀之后（尾追加），且每个使用点先判 NULL。
 * 样板 = v1.31.0 的 `walk_diag`（契约原文：NULL = 实现不认识该观测 ⇒ 调用方跳过、不判失败）。 */
#define STFS_WIN_KTBL_OPTIONAL_MEMBERS(X) \
    X(walk_diag) X(lock_diag)   /* v1.31.1：锁表只观测计数（槽数/峰值/三类拒绝），缺了只降级 */ \
    /* 2026-12-16（驱动薄层化 ①）：首扇区归类。缺了 ⇒ 跳过提示层、直接问 volume_identify
     * （降级不拒绝：负判据上「拿不到证据」必须比「拿到反证」宽，见 stfs.h §13b ⑯）。 */ \
    X(vbr_class) \
    /* 2026-12-16（驱动薄层化 ②）：格式化入参检查。缺了 ⇒ 退回驱动自己的保守判据（逐字旧行为），
     * 不拒绝（可空纪律同 stfs.h §13b ⑰）。 */ \
    X(format_check) \
    /* 2026-12-16（几何/单位算术归库 ③）：`geo_ops` = 整族算术的版本化子结构。
     * 契约里**可选**（缺了降级，同 walk_diag）；但**本壳把它当必需**：拿不到就拒绝挂载
     * （`GeoOps=0` + 分类原因码），绝不退回「驱动自己算」—— 那正是第二份算术的来源。
     * 「谁是必需」是壳的策略（人类 07:01），所以不进必需前缀、不进 ABI。 */ \
    X(geo_ops) \
    /* 2026-12-16（task-152 L4）：70 的**近放置**分配（place_hint 的最后一跳）。
     * 缺了 ⇒ 驱动如实回 NOT_SUPPORTED，40 把这一次记成「未采纳」并退回 alloc_clusters ——
     * **分配照常成功**（可空纪律同 walk_diag：拿不到能力 ≠ 动作失败）。 */ \
    X(blk_alloc_reserve_place) \
    /* 2026-12-16（SELFHEAL 1b）：半格式化补全（内核子表 ⑳ `format_resume`；432 → 440 B）。
     * 驱动只在 `Parameters\AllowFormatResume != 0` 时才调它（默认 0 ⇒ 不读不写、逐字旧行为）；
     * 缺了（老库）⇒ 驱动跳过该能力、不拒绝（挂载路径不变）。 */ \
    X(format_resume) \
    /* 2026-12-17（abi 清账）：30 的提交窗口写合并开关（全局开关，无 handle）。
     * 缺了（老库）⇒ 驱动跳过该开关、不拒绝（挂载行为不变）。 */ \
    X(write_window_set) \
    X(write_window_on) \
    /* 2026-12-20（task-238 abi 清账）：40 压缩空闲作业调度三函数（内核子表 ㉒ csg_defaults /
     * csg_init / csg_tick；456 → 480 B）。驱动 D39 worker 的 StfsWinCompressTick 走 d->ktbl.csg_*；
     * 缺任一（老库）⇒ 跳过 tick、不拒绝（可空纪律同 walk_diag）。 */ \
    X(csg_defaults) \
    X(csg_init) \
    X(csg_tick) \
    /* 2026-12-20（task-239 abi 清账）：40 已用簇位图快照写开关（内核子表 ㉓ used_bitmap_set；
     * 480 → 488 B）。驱动 StfsWinOpenVolumeBody 走 d->ktbl.used_bitmap_set（Parameters\UsedBitmapSnap）；
     * 缺了（老库）⇒ 跳过该开关、不拒绝（可空纪律同 walk_diag）。 */ \
    X(used_bitmap_set) \
    /* 2026-12-20（task-240 236b-05）：40 压缩映射（map3）移交的唯一产品入口（内核子表 ㉔ compress_handoff；
     * 488 → 496 B）。调用方按 d->ktbl.compress_handoff（work==NULL 先问 need_bytes）；缺了（老库）⇒ 如实
     * NOT_SUPPORTED、不拒绝（可空纪律同 walk_diag）。 */ \
    X(compress_handoff) \
    /* 2026-12-20（task-242 236d）：40 压缩待压作业队列表（内核子表 ㉕ compress_queue；496 → 504 B）。
     * 驱动 StfsWinCompressTick 走 d->ktbl.compress_queue（QUERY 喂 queue_pages / RUN 后 CONSUME）；
     * 缺了（老库）⇒ 按 queue_pages=0 旧行为（SKIP_NO_WORK）、不拒绝。 */ \
    X(compress_queue) \
    /* 2026-12-20（task-253）：40 压缩待压**作业**表（带批准载荷；内核子表 ㉖ compress_job；504 → 512 B）。
     * 驱动 StfsWinCompressTick 在 csg 放行（RUN）时 pop 队头并调 ㉔ 执行 / 提交 FSCTL op=1 走本成员 PUSH；
     * 缺了（老库）⇒ 驱动按旧行为（只喂页数账、不执行作业；提交 op=1 如实 NOT_SUPPORTED）、不拒绝。 */ \
    X(compress_job) \
    /* task-133 / B-01：40 卷脏位自写（内核子表 ㉗ volume_attr_mark；512 -> 520 B）。
     * 驱动 FSCTL_MARK_VOLUME_DIRTY 置 NEEDS_REPLAY / 重放成功清位时走本成员；
     * 缺了（老库）⇒ 如实 NOT_SUPPORTED、不写盘、不拒绝挂载。 */ \
    X(volume_attr_mark) \
    /* 2026-12-30（W1）：40 提交组配置/收口/待落数（内核子表 ㉗ commit_group_config /
     * commit_group_close / commit_group_pending；520 → 544 B）。驱动仅在 Parameters\CommitGroupN>1
     * 时在写 IRP 作用域内开组/收口（写外 cg_on=0）；缺了（老库）⇒ 保持 durable-ack、不拒绝（CgSkip）。 */ \
    X(commit_group_config) \
    X(commit_group_close) \
    X(commit_group_pending) \
    /* 2026-12-30（task-6）：40 名字索引按名直查（内核子表 ㉘ dir_lookup_name；544 -> 552 B）。
     * 驱动 StfsWinLookupRaw 命中/ABSENT 一次完成；缺了（老库）⇒ 退回 dir_enum 全链枚举、不拒绝。 */ \
    X(dir_lookup_name) \
    /* 2026-12-30（task-15）：提交组内部计数（cg_count/cg_seq/cg_closes/cg_rollbacks；内表 ㉙ commit_group_stat；552 -> 560 B）。
     * 驱动用它识别 auto-close 失败（rollbacks 增量）与 pending==0 旧 gen；缺了（老库）⇒ 仅靠显式 close 返回码。 */ \
    X(commit_group_stat) \
    /* 2026-12-31（b1350 diag）：40/30 空间闸门 NORMAL 拒绝累计（内表 ㉚ space_gate_nosp；560 -> 568 B）。
     * 驱动 QueryVolume 的 diag 快照写 SpaceGateNoSp；缺了（老库）⇒ 跳过该键、不拒绝。 */ \
    X(space_gate_nosp) \
    /* 2026-12-31（W1B Step D1b）：40 两段式写六成员（内核子表 ㉛；568 -> 616 B）。
     * 可空纪律：任一成员为 NULL（老库）⇒ 驱动保持旧同步 file_write、不拒绝（WritePrep=0 等价）。 */ \
    X(file_write_prep_bytes) \
    /* 可空：老库 NULL ⇒ 旧同步写 */ \
    X(file_write_prepare_begin) \
    /* 可空：老库 NULL ⇒ 旧同步写 */ \
    X(file_write_prepare_data) \
    /* 可空：老库 NULL ⇒ 旧同步写 */ \
    X(file_write_commit) \
    /* 可空：老库 NULL ⇒ 旧同步写 */ \
    X(file_write_abort) \
    /* 可空：老库 NULL ⇒ WritePrep=0 */ \
    X(file_write_prep_info)

/* ── 编译期钉住（不许用 `sizeof == 常量`：那正是旧判据的病根）──────────────────
 *  ① 每个必需成员的末字节都不得越出必需前缀；
 *  ② 每个可选成员必须整块落在必需前缀之后（尾追加）；
 *  ③ 必需单的条数 == MEMBERS_EXPECTED（加了必需成员不改计数 ⇒ 编译不过）。
 * 这三条一起把「加成员」的代价从「驱动重编」降成「看你要不要把它算必需」。 */
#define STFS_WIN_KTBL_ASSERT_REQ_ONE(m) \
    STFS_STATIC_ASSERT(offsetof(stfs_kernel_v1_t, m) + sizeof(((stfs_kernel_v1_t *)0)->m) \
                       <= STFS_WIN_KTBL_REQUIRED_BYTES, \
                       "必需成员 " #m " 越出必需前缀：要么抬前缀，要么把它改成可选");
STFS_WIN_KTBL_REQUIRED_MEMBERS(STFS_WIN_KTBL_ASSERT_REQ_ONE)

#define STFS_WIN_KTBL_ASSERT_OPT_ONE(m) \
    STFS_STATIC_ASSERT(offsetof(stfs_kernel_v1_t, m) >= STFS_WIN_KTBL_REQUIRED_BYTES, \
                       "可选成员 " #m " 落在必需前缀之内：可选成员只能尾追加");
STFS_WIN_KTBL_OPTIONAL_MEMBERS(STFS_WIN_KTBL_ASSERT_OPT_ONE)

#define STFS_WIN_KTBL_COUNT_ONE(m) + 1u
enum {
    STFS_WIN_KTBL_REQ_COUNT =
        STFS_WIN_KTBL_REQUIRED_MEMBERS(STFS_WIN_KTBL_COUNT_ONE)
};
#define STFS_WIN_KTBL_COUNT_OPT_ONE(m) + 1u
enum {
    STFS_WIN_KTBL_OPT_COUNT =
        STFS_WIN_KTBL_OPTIONAL_MEMBERS(STFS_WIN_KTBL_COUNT_OPT_ONE)
};
STFS_STATIC_ASSERT(STFS_WIN_KTBL_REQ_COUNT == STFS_WIN_KTBL_MEMBERS_EXPECTED,
                   "必需成员数与 MEMBERS_EXPECTED 不符：改了必需单没改计数（或反过来）");

/* ── 判定（纯函数，无 NT 依赖）────────────────────────────────────────────── */
typedef enum stfs_win_ktbl_verdict {
    STFS_WIN_KTBL_OK = 0,        /* 前缀完整、可选项齐：全功能 */
    STFS_WIN_KTBL_DEGRADED = 1,  /* 必需齐全，但可选项缺/库比本驱动老：降级 + 记账 */
    STFS_WIN_KTBL_BAD = 2        /* 必需前缀不全：fail-closed */
} stfs_win_ktbl_verdict_t;

typedef struct stfs_win_ktbl_check {
    stfs_win_ktbl_verdict_t verdict;
    uint32_t cap;              /* 驱动声明的容量（= 自己缓冲的字节数） */
    uint32_t lib_bytes;        /* 库回报的尺寸 */
    uint32_t written;          /* 库真正写进本缓存的字节数 = min(cap, lib_bytes) */
    uint32_t extra_bytes;      /* 库比本驱动多认识的字节数（0 = 不多） */
    uint32_t required_missing; /* 缺几个必需成员 */
    uint32_t required_first;   /* 第一个缺的必需成员序号（1 起；0 = 没有） */
    uint32_t optional_missing; /* 缺几个可选成员 */
    uint32_t optional_first;   /* 第一个缺的可选成员序号 */
} stfs_win_ktbl_check_t;

/* 成员是否「在库写进来的那段里」：按**偏移**判，不看 NULL ——
 * 老库根本不知道有这个成员，缓冲里那 8 字节是零，NULL 与「不存在」不可区分；
 * 按 written 判则能区分「库没写到这里」和「库写了 NULL」。 */
#define STFS_WIN_KTBL_MEMBER_EXISTS(written, m) \
    ((offsetof(stfs_kernel_v1_t, m) + sizeof(((stfs_kernel_v1_t *)0)->m)) <= (written))

static void stfs_win_ktbl_judge(const stfs_kernel_v1_t *k, uint32_t cap,
                                stfs_win_ktbl_check_t *out)
{
    uint32_t i;

    out->cap = cap;
    out->lib_bytes = (k != NULL) ? k->struct_size : 0u;
    out->written = (out->lib_bytes < cap) ? out->lib_bytes : cap;
    out->extra_bytes = (out->lib_bytes > cap) ? (out->lib_bytes - cap) : 0u;
    out->required_missing = 0u;
    out->required_first = 0u;
    out->optional_missing = 0u;
    out->optional_first = 0u;
    out->verdict = STFS_WIN_KTBL_OK;
    if (k == NULL) {
        out->verdict = STFS_WIN_KTBL_BAD;
        return;
    }
    /* ① 库回报的尺寸连必需前缀都不到 ⇒ 库太老（或回报坏值），必需成员都可能在段外。 */
    if (out->lib_bytes < STFS_WIN_KTBL_REQUIRED_BYTES) {
        out->verdict = STFS_WIN_KTBL_BAD;
        return;
    }
    /* ② 必需成员逐个查：段外（库没写到）或 NULL（库写了空）都算缺。 */
    i = 0u;
#define STFS_WIN_KTBL_CHECK_REQ(m) \
    do { \
        i++; \
        if (!STFS_WIN_KTBL_MEMBER_EXISTS(out->written, m) || (k->m == NULL)) { \
            out->required_missing++; \
            if (out->required_first == 0u) { out->required_first = i; } \
        } \
    } while (0);
    STFS_WIN_KTBL_REQUIRED_MEMBERS(STFS_WIN_KTBL_CHECK_REQ)
#undef STFS_WIN_KTBL_CHECK_REQ
    if (out->required_missing != 0u) {
        out->verdict = STFS_WIN_KTBL_BAD;
        return;
    }
    /* ③ 可选成员：缺了只记账（降级），不 fail —— 这就是 walk_diag 那条纪律的机械化。 */
    i = 0u;
#define STFS_WIN_KTBL_CHECK_OPT(m) \
    do { \
        i++; \
        if (!STFS_WIN_KTBL_MEMBER_EXISTS(out->written, m) || (k->m == NULL)) { \
            out->optional_missing++; \
            if (out->optional_first == 0u) { out->optional_first = i; } \
        } \
    } while (0);
    STFS_WIN_KTBL_OPTIONAL_MEMBERS(STFS_WIN_KTBL_CHECK_OPT)
#undef STFS_WIN_KTBL_CHECK_OPT
    if (out->optional_missing != 0u) {
        out->verdict = STFS_WIN_KTBL_DEGRADED;
    }
}

#endif /* STFS_WIN_KTBL_HANDSHAKE_H */
