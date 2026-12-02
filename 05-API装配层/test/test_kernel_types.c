/* test_kernel_types.c — 内核类型头的**防漂移一致性断言**
 *
 * 做法：同时包含 stfs_kernel_types.h（抄写，带 stfs_kernel_ 前缀）与各包根头（权威），
 * 逐字段断言 sizeof / offsetof 相同。**改了包根头而没改抄写头 ⇒ 这里红。**
 * 抄写本身不可怕，抄写无人核对才可怕。
 */
#include <stddef.h>
#include <string.h>   /* memset：只用于把两个结构清零（C11 与 C++17 对 `{0}` 的告警口径不同） */
#include "stfs.h"            /* 它会在 §13b 之前自动包含 stfs_kernel_types.h */
#include "stfs_block_alloc.h"
#include "journal.h"
#include "storage.h"
#include "stfs_journal_layout.h"
#include "safepath.h"        /* v1.23.0：设备描述符镜像的对拍对象（20 的权威） */
#include "meta.h"            /* v1.23.0：槽类型/常量口径的对拍对象（40 的权威） */

#define SAME_SIZE(a, b) \
    STFS_STATIC_ASSERT(sizeof(a) == sizeof(b), #a " 与 " #b " 尺寸不一致（抄写头过期）")
#define SAME_OFF(ta, tb, f) \
    STFS_STATIC_ASSERT(offsetof(ta, f) == offsetof(tb, f), #ta "." #f " 偏移不一致（抄写头过期）")
/* 单字段**宽度**断言：只比 `sizeof`/`offsetof` 会漏掉「被尾部填充吃掉」的漂移 ——
 * 实测：把 `smart_attr.raw` 从 u64 改成 u32，结构仍是 16 字节、`raw` 仍在偏移 8，
 * 两条判据**全绿**，而语义已经从"低 48 位原值"变成"低 32 位截断"。
 * ⇒ 每个 POD 的每个字段都要单独比宽度。 */
#define SAME_FIELD_SIZE(ta, tb, f) \
    STFS_STATIC_ASSERT(sizeof(((ta *)0)->f) == sizeof(((tb *)0)->f), \
                       #ta "." #f " 宽度不一致（抄写头过期）")

SAME_SIZE(stfs_kernel_blk_status_t, stfs_blk_status_t);
SAME_SIZE(stfs_kernel_cluster_state_t, stfs_cluster_state_t);
SAME_SIZE(stfs_kernel_blk_alloc_options_t, stfs_blk_alloc_options_t);
SAME_SIZE(stfs_kernel_blk_alloc_diag_t, stfs_blk_alloc_diag_t);
SAME_SIZE(stfs_kernel_journal_open_options_t, stfs_journal_open_options_t);
SAME_SIZE(stfs_kernel_journal_head_init_options_t, stfs_journal_head_init_options_t);

/* 逐字段偏移（只抽容易漂的：含指针/64 位/尾部的那些）。 */
SAME_OFF(stfs_kernel_blk_alloc_options_t, stfs_blk_alloc_options_t, scratch);
SAME_OFF(stfs_kernel_blk_alloc_options_t, stfs_blk_alloc_options_t, rebuild_epoch);
SAME_OFF(stfs_kernel_blk_alloc_options_t, stfs_blk_alloc_options_t, bad_cookie);
SAME_OFF(stfs_kernel_blk_alloc_diag_t, stfs_blk_alloc_diag_t, used_clusters);
SAME_OFF(stfs_kernel_blk_alloc_diag_t, stfs_blk_alloc_diag_t, flags_seen);
SAME_OFF(stfs_kernel_journal_open_options_t, stfs_journal_open_options_t, meta_handle);
SAME_OFF(stfs_kernel_journal_head_init_options_t, stfs_journal_head_init_options_t, generation);

/* 枚举值逐值相同（状态码被抄错/映射错就是静默丢语义）。 */
#define SAME_VAL(k, a) STFS_STATIC_ASSERT((int)(k) == (int)(a), #k " 与 " #a " 取值不一致（抄写头过期）")
SAME_VAL(STFS_KB_OK,                  STFS_BLK_OK);
SAME_VAL(STFS_KB_ERR_BADARG,          STFS_BLK_ERR_BADARG);
SAME_VAL(STFS_KB_ERR_NO_FREE,         STFS_BLK_ERR_NO_FREE);
SAME_VAL(STFS_KB_ERR_OVERLAP,         STFS_BLK_ERR_OVERLAP);
SAME_VAL(STFS_KB_ERR_NOT_HELD,        STFS_BLK_ERR_NOT_HELD);
SAME_VAL(STFS_KB_ERR_BAD_CLUSTER,     STFS_BLK_ERR_BAD_CLUSTER);
SAME_VAL(STFS_KB_ERR_NOT_WIRED,       STFS_BLK_ERR_NOT_WIRED);
SAME_VAL(STFS_KB_ERR_NO_FOOTPRINT,    STFS_BLK_ERR_NO_FOOTPRINT);
/* v1.20.0 补齐：此前只对拍了 8/18 个值，剩下 10 个**没有断言**。
 * 危险在哪：70 若在中间插一个值，这 10 个会**整体错位**，而 `SAME_SIZE` 仍然全绿
 * （枚举尺寸不变）⇒ 驱动在 `NOT_READY`/`RANGE` 上的分支会**静默进错**。
 * 这与「`NOT_HELD` 被映射掉」是同一类事故，只是这次是**断言没盖到**。
 * ⇒ 18 个值必须**逐个**对拍，不许只挑"重要的几个"。 */
SAME_VAL(STFS_KB_ERR_IN_PLACE_ONLY,   STFS_BLK_ERR_IN_PLACE_ONLY);
SAME_VAL(STFS_KB_ERR_NO_TARGET,       STFS_BLK_ERR_NO_TARGET);
SAME_VAL(STFS_KB_ERR_NOT_GROWING,     STFS_BLK_ERR_NOT_GROWING);
SAME_VAL(STFS_KB_ERR_STATE,           STFS_BLK_ERR_STATE);
SAME_VAL(STFS_KB_ERR_RANGE,           STFS_BLK_ERR_RANGE);
SAME_VAL(STFS_KB_ERR_SINK,            STFS_BLK_ERR_SINK);
SAME_VAL(STFS_KB_ERR_NOT_RELEASABLE,  STFS_BLK_ERR_NOT_RELEASABLE);
SAME_VAL(STFS_KB_ERR_NOT_READY,       STFS_BLK_ERR_NOT_READY);
SAME_VAL(STFS_KB_ERR_NO_SCRATCH,      STFS_BLK_ERR_NO_SCRATCH);
SAME_VAL(STFS_KB_ERR_OFFSET_MISMATCH, STFS_BLK_ERR_OFFSET_MISMATCH);
SAME_VAL(STFS_KCLUSTER_FREE,          STFS_CLUSTER_FREE);
SAME_VAL(STFS_KCLUSTER_DELAYED,       STFS_CLUSTER_DELAYED);
SAME_VAL(STFS_KCLUSTER_USED,          STFS_CLUSTER_USED);

/* v1.16.0：存储几何与路径解析结果。 */
SAME_SIZE(stfs_kernel_st_segment_t, stfs_st_segment_t);
SAME_SIZE(stfs_kernel_st_geometry_t, stfs_st_geometry_t);
SAME_SIZE(stfs_kernel_path_resolve_result_t, stfs_path_resolve_result_t);
STFS_STATIC_ASSERT(STFS_KERNEL_MAX_SEGMENTS == STFS_STORAGE_MAX_SEGMENTS,
                   "MAX_SEGMENTS 抄写值与包根头不一致");

/* v1.18.0：日志头前缀（POD 抄写）。 */
SAME_SIZE(stfs_kernel_journal_head_prefix_t, stfs_journal_head_prefix_t);
SAME_OFF(stfs_kernel_journal_head_prefix_t, stfs_journal_head_prefix_t, generation);
SAME_OFF(stfs_kernel_journal_head_prefix_t, stfs_journal_head_prefix_t, head_bytes);

/* v1.19.0：30 的宿主胶水（**布局镜像**）与存储配置（**可配子集**）。 */
SAME_SIZE(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t);
SAME_OFF(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t, raw);
SAME_FIELD_SIZE(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t, id);
SAME_FIELD_SIZE(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t, sem);
SAME_FIELD_SIZE(stfs_kernel_st_smart_attr_t, stfs_st_smart_attr_t, raw);
SAME_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t);
SAME_OFF(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, cookie);
SAME_OFF(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, barrier);
SAME_OFF(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, event_notify);
SAME_OFF(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, reserved1);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, struct_size);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, cookie);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, smart_read);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, barrier);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, event_notify);
SAME_FIELD_SIZE(stfs_kernel_st_host_fns_t, stfs_st_host_fns_t, reserved1);

/* 回调类型用「赋值兼容」判，不用 `SAME_SIZE`（函数指针的尺寸永远相同，比尺寸等于没比）：
 * 下面把「参数用内核侧类型写的函数」赋给 30 的回调类型 —— 两侧类型漂移时
 * `-Wincompatible-pointer-types`（MSVC 是 C4047/C4024）在 `-Werror`/`/WX` 下必红。 */
static stfs_status_t kt_barrier(void *c, uint32_t s, uint32_t t)
{ (void)c; (void)s; (void)t; return STFS_OK; }
static stfs_status_t kt_notify(void *c, uint32_t k, const stfs_subject_t *s,
                               uint64_t o, uint64_t l)
{ (void)c; (void)k; (void)s; (void)o; (void)l; return STFS_OK; }

void stfs_kernel_types_callback_compat(void)
{
    stfs_st_barrier_fn      b = kt_barrier;
    stfs_st_event_notify_fn c = kt_notify;
    (void)b; (void)c;
}

/* `smart_read` **不能**用这条判据：它的形参里有包私有结构 `stfs_st_smart_attr_t`，
 * 而内核侧抄成了**另一个**结构类型 —— 两个不同的 struct 指针类型在 C 里**永不兼容**
 * （哪怕布局逐字节相同），赋值判据在这里只会恒红。
 * ⇒ 它的兼容性**只剩"布局同一"这一条**，已由上面 `SAME_SIZE`/`SAME_OFF` 断言钉死；
 * 05 适配器把 `cfg.host → ctx.host` 时必须**显式 cast** `smart_read`，
 * 而这个 cast **唯一的安全性来源**就是那两条断言 —— 断言红，cast 就是 UB。
 * （`barrier` / `event_notify` 的形参全是整数 + `stfs_subject_t`（公开面），
 *  所以能用赋值判，见上。） */

/* `stfs_kernel_st_config_t` **不是** `stfs_st_context_t` 的镜像（前者只含"调用方必须给"的
 * 字段，后者还含 open 填充的运行时不变量），所以**不能**用 `SAME_SIZE` 硬凑 —— 硬凑相同
 * 才是骗人。这里逐字段做**赋值**：两侧同名成员类型漂移时编译器必报（`-Werror` 下即红），
 * 同时这段代码本身就是"cfg → ctx 怎么映射"的唯一权威（05 适配器照它写）。 */
void stfs_kernel_config_map_compat(void)
{
    stfs_st_context_t      ctx;
    stfs_kernel_st_config_t cfg;

    memset(&ctx, 0, sizeof ctx);
    memset(&cfg, 0, sizeof cfg);

    ctx.safe.device         = cfg.device;
    ctx.flags               = cfg.flags;
    ctx.safe.cluster_size   = cfg.cluster_size;
    ctx.safe.io_timeout_ms  = cfg.io_timeout_ms;
    ctx.safe.max_depth      = cfg.max_depth;
    ctx.partition_sectors   = cfg.partition_sectors;
    /* geometry / host 两个整块成员不在本函数里比：它们的"逐字段 + 尺寸 + 偏移"
     * 已由文件顶部的 `SAME_SIZE`/`SAME_OFF` 断言钉死，这里再写一遍
     * 只会写成 `*(stfs_st_geometry_t *)&cfg.geometry` 这种**靠 reinterpret 骗过编译器**的
     * 假判据 —— 那种写法一旦两侧真的漂移，它照样绿。 */
    STFS_STATIC_ASSERT(sizeof(cfg.geometry) == sizeof(ctx.geometry),
                       "geometry 整块尺寸不一致（抄写头过期）");
    STFS_STATIC_ASSERT(sizeof(cfg.host) == sizeof(ctx.host),
                       "host 整块尺寸不一致（抄写头过期）");
    /*
     * ★ 2026-11-20：`stfs_kernel_st_config_t` 的 `reserved0` **改名**为 `cache_bytes`
     * （30 需要"这块缓存多大"的事实；见 `stfs_st_context_t.cache_bytes` 的说明）。
     *
     * 这是**改语义、不改布局**：类型 u32、偏移 188（原 reserved0 的位置）、
     * 总额 216 B 全部不变 ⇒ 既有 `struct_size` 校验与 05 的装载零改动。
     * 三条断言把它钉住（不是注释）：谁若"顺手"插字段/挪顺序，这里是编译期红。
     * 将来真要加字段：同步改这三条并**升 API MINOR**（`struct_size` 也要抬）。
     */
    STFS_STATIC_ASSERT(sizeof(stfs_kernel_st_config_t) == 216u,
                       "stfs_kernel_st_config_t 必须保持 216 B（reserved0→cache_bytes 是改语义不改布局）");
    STFS_STATIC_ASSERT(offsetof(stfs_kernel_st_config_t, cache_bytes) == 188u,
                       "cache_bytes 必须占原 reserved0 的偏移 188");
    STFS_STATIC_ASSERT(offsetof(stfs_kernel_st_config_t, cache_memory) == 192u,
                       "cache_memory 偏移必须仍为 192（布局未动）");
    ctx.cache_slots         = cfg.cache_slots;
    ctx.cache_bytes         = cfg.cache_bytes;   /* 2026-11-20：事实大小（原 reserved0） */
    ctx.cache_memory        = cfg.cache_memory;
    ctx.cluster_scratch     = cfg.cluster_scratch;
    ctx.cluster_scratch_bytes = cfg.cluster_scratch_bytes;
    (void)ctx; (void)cfg;
}

/* ══════════════════════════════════════════════════════════════════════
 * v1.23.0：设备描述符镜像 + 常量口径的对拍
 * ══════════════════════════════════════════════════════════════════════ */

/* 20 的 `stfs_sp_device_t`（64 B）：**必须逐字节同布局**。
 * 为什么这条是本文件里最硬的一条：20 的句柄语义是"指针即句柄"，
 * 驱动把 `&dev` 当 `stfs_handle_t` 交给库，库按**它自己**的结构解引用那块内存。
 * 布局差 1 字节 = 库读到野指针（且崩在第一次 I/O，看不出是布局问题）。 */
SAME_SIZE(stfs_kernel_device_t, stfs_sp_device_t);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, cookie);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, read_sectors);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, write_sectors);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, capacity_sectors);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, caps);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, discard_sectors);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, magic);
SAME_OFF(stfs_kernel_device_t, stfs_sp_device_t, reserved2);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, struct_size);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, cookie);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, read_sectors);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, discard_sectors);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, magic);
STFS_STATIC_ASSERT(STFS_KERNEL_DEVICE_MAGIC == STFS_SP_DEVICE_MAGIC,
                   "设备魔数抄写值与 20 包根头不一致（两处字面量 = 第二份常量）");

/* 四个回调**不能**用赋值兼容判（形参是"两个不同的 struct 指针类型"，C 里永不兼容，
 * 与 `smart_read` 同一个道理）。它们的兼容性只剩"布局同一"这一条 —— 由上面钉死。
 * 下面这条断言保证"回调槽宽度"也一致（函数指针宽度在不同目标上可能不同）。 */
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, write_sectors);
SAME_FIELD_SIZE(stfs_kernel_device_t, stfs_sp_device_t, capacity_sectors);

/* 常量口径：**只比"值能装下"，值本身由 05 的 consts 用例逐字段对拍各包宏**
 * （常量在编译期能比，但那要求这里再写一遍宏名 —— 那正是 05 适配器该做的事，
 *  放到测试里就等于测试替实现写了一份；这里只保证宽度不会把值截断）。 */
STFS_STATIC_ASSERT(sizeof(((stfs_kernel_consts_t *)0)->sp_device_magic) == sizeof(uint32_t),
                   "consts 的魔数槽必须 32 位（20 的魔数是 uint32_t）");
STFS_STATIC_ASSERT(sizeof(stfs_kernel_consts_t) % 8u == 0u,
                   "consts 必须 8 字节对齐可整除（ABI 结构不得有隐式尾部填充差异）");
STFS_STATIC_ASSERT(sizeof(stfs_kernel_meta_mem_sizes_t) % 8u == 0u,
                   "meta_mem_sizes 必须 8 字节对齐可整除");

/* 50 的重放计时结果：**布局镜像**（与 `stfs_replay_timing_t` 逐字段对齐）。
 * 为什么用镜像而不是"给个出参类型"：驱动要读 6 个值打诊断 + 两个 fail-closed 判据，
 * 若出参类型是 50 的包根类型，驱动就永远删不掉 `journal.h`。
 * 镜像的**唯一安全性来源**是下面这些断言：字段错了这里当场炸，而不是让现场诊断静默读 0。 */
SAME_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, entries_seen);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, entries_rejected);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, tree_ok);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, nodes);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, elapsed_ms);
SAME_OFF(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, generation);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, struct_size);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, entries_seen);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, entries_replayed);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, entries_rejected);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, tree_ok);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, nodes);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, elapsed_ms);
SAME_FIELD_SIZE(stfs_kernel_journal_replay_diag_t, stfs_replay_timing_t, generation);

/* **本 TU 没有 `main`**：全部判据都是编译期 `STFS_STATIC_ASSERT`（尺寸/偏移/枚举值/赋值兼容），
 * 编译过一次就等于跑过一次。05 的测试是**多文件链成一个可执行文件**（只有一个 `main`），
 * 所以这里不能自带 `main`（实测：`duplicate symbol: main`）。
 * 两个 `void` 函数留在 TU 里是为了让"逐字段赋值兼容"这条**必须编译**才能验的判据有落点。 */
