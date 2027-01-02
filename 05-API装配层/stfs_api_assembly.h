/*
 * stfs_api_assembly.h - bao 05 (API zhuangpei ceng) - ben bao zi you tou
 *   gui shu yu cai ding: meta cang StFS kai fa bao/jiao jie bao gao/API que kou shen ji yu cai ding.md 5.3 / 5.6
 * San tiao ying ji lv:
 *   1. bu chong xie ren he gui ze: mei ge cheng yuan zhi diao "jiu jin suo you zhe" de shi xian mian;
 *   2. ling ke bian quan ju zhuang tai: wei yi quan ju shi const zhuang pei biao;
 *   3. bu zuo ju bing biao: stfs_handle_t yu he xin shang xia wen tong yi hua/tou chuan.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_API_ASSEMBLY_H
#define STFS_API_ASSEMBLY_H

#include "stfs.h"

/** zhuang pei ceng fa bu fang biao shi (stfs_library_info_t::vendor). */
#define STFS_EA_VENDOR "STFS"

/** zhuang pei ceng gou jian biao shi (stfs_library_info_t::build). */
#define STFS_EA_BUILD "05-E1slice1"

/* B10（2026-12-15）：本包公开头此前漏了 extern "C" 包裹 —— C++ TU 里这些入口拿到
 * C++ 修饰名，与 assembly.c（C 编译）的 C 定义对不上（C++ 侧链接期 undefined symbol）。
 * 与 stfs.h / 其余包公开头一致，声明一律包在同一个 extern "C" 里（仅此一项改动）。 */
#ifdef __cplusplus
extern "C" {
#endif

/** qu ben bao fa bu de const zhuang pei biao (jin su zhu ce shi yong; sheng chan zou stfs_query_interface). */
/** issue #15（2026-12-09）：装配表里**还有几个函数成员是 NULL**（0 = 完好）。
 * `out_first` 非 NULL 时回填**第一个**空位的成员名（`NULL` = 没有空位），便于定位而不是只说
 * "有空洞"。两处入口（`stfs_ea_table` / `stfs_query_interface`）都拿它做装配自检：
 * 表内 NULL ⇒ 分别返回 `NULL` / `STFS_ERR_NOT_READY`（fail-closed），绝不交出会崩的表。
 * 判据用它在**运行期**问：C 语言没法在编译期发现"某个指定初始化器漏写"（漏写是合法的）。 */
uint32_t stfs_ea_table_gaps(const char **out_first);

const stfs_api_v1_t *stfs_ea_table(void);

/** 实现能力位报告（聚合核心包的 `stfs_meta_impl_caps`）。
 * 为什么要有具名入口：装配层要"**如实**"上报能力，且登记表需要一个可核验的实现符号。 */
stfs_status_t stfs_ea_cap_report(uint64_t *out);

/** C5（API v1.6.0 / MINOR）：把 API 侧"写路径宿主分配回调"校验并装载进挂载上下文。
 * 独立成**可直测**入口：`ea_volume_open` 与单元测试共用同一份判据（不复制逻辑）。
 * `ctx` = 调用方给的挂载上下文，其**声明尺寸**为 `ctx_size` 字节；适配器落在其尾部。
 * `fns == NULL` ⇒ 不装载、把 40 的 host 面清回「未接通道」（struct_size 保留）再返回 OK；
 * 不完整（缺 alloc/free）或尺寸不足 ⇒ `STFS_ERR_INVALID_ARG`（fail-closed，绝不静默降级）。
 * 形参用 `void *`：本包只 include `stfs.h`，不得依赖包 40 的类型（分层/进程边界约定）。 */
stfs_status_t stfs_ea_host_alloc_install(void *ctx, const stfs_host_alloc_fns_t *fns,
                                         uint32_t ctx_size);

/* ==========================================================================
 * 生产消费面（E5）：信封 + 核心侧服务端
 * ==========================================================================
 * 设计要求：`stfs_ea_table` 仅速注册试用；**生产走 `stfs_query_interface`**（本头 :22）。
 * 而审计 C-44 的证据是"表挂满了，**取表者不存在**"（非声明调用者只有测试）
 * ⇒ 本层补一个**真的取表者 + 使用者**：
 *   `stfs_ea_host_open()`  —— 生产入口调用 `stfs_query_interface`（**取表**）；
 *   `stfs_ea_host_serve()` —— 把信封按**操作码平面**派发（`stfs_ea_dispatch`，**使用**）。
 *
 * **为什么消费者在核心侧（显式权衡 · P3）**：
 * `StFS开发包/A0-Windows集成层/开发包.md:29-31` 明写本包与核心之间必须是
 * **进程边界（IPC），不是链接边界**（判据 `AC-A0.1`）；`A0-Windows集成层/README.md §4`
 * 把"真实 IPC 客户端"登记为未具备。函数指针表**跨不过进程边界** ⇒ "持表的一端"
 * 只能在核心侧服务进程里：它取表、按信封操作码派发；适配层（A0）只发信封、不持表。
 * **代价**：多一层信封与一次跨进程往返（每个操作码一次）；**收益**：核心可闭源，
 * 许可证边界不被 WinFsp(Dokany) 的 GPL/LGPL 义务污染。
 * 反过来说：若把 `stfs_query_interface` 直接塞进适配层，就是把核心静态链进 GPL 侧
 * —— 那恰好是开发包点名要避免的事，所以本条不是"绕过"，而是设计指定的接线位置。
 *
 * ★ 2026-12-15（task-61 第二步 / O3 第一件）：**第二套 3 值码表 `stfs_ea_op_t` 已退役**
 *   （`docs/OPCODE-PLANE-DECISION-2026-12-09.md` §3.1：A0 IPC 降级为 B 的跨进程投影）。
 *   信封的 `opcode` 就是契约的 `stfs_opcode_t`（74 值，`stfs.h`）——本层不再自带码表。
 *   `stfs_ea_host_serve()` 是操作码平面 `stfs_ea_dispatch()` 的**第一个生产调用者**：
 *   它把信封字段**原样投影**成 `stfs_ea_op_request_t` 后按码派发，不解释、不改语义。
 *   旧 3 值的去向：
 *     · LIBRARY_INFO → **不是操作码**（`stfs.h` 74 个码里没有库信息）：走函数表成员
 *       `api->info`（`stfs_ea_host_open()` 取表后直接调，它本就不在操作码平面里）；
 *     · VOLUME_FLUSH → `STFS_OP_VOLUME_FLUSH`（0x0104；`flags` bit0 = sync）；
 *     · DIR_ENUM     → `STFS_OP_DIR_ENUM`（0x0301；`in` / `out` 即选项 / 结果）。
 */
/** IPC 信封（**本层是 ABI 的所有者**：适配层不得自行发明操作码/字段序号）。
 * 入参/出参缓冲由**调用方**（适配层）拥有 ⇒ 两端零拷贝、核心侧零自有状态。
 * 字段与 `stfs_ea_op_request_t` 一一对应（投影，不是第二套语义）；`opcode` 是唯一码表。 */
typedef struct stfs_ea_envelope {
    uint32_t        struct_size;   /* = sizeof(stfs_ea_envelope_t) */
    uint32_t        opcode;        /* stfs_opcode_t（stfs.h 的 74 个码） */
    stfs_handle_t   volume;        /* 卷句柄（无卷语义的 op 忽略） */
    stfs_handle_t   object;        /* 对象句柄（文件/目录/流；没有则 0） */
    const void     *in;            /* 入参（语义按 opcode） */
    void           *out;           /* 出参（语义按 opcode） */
    uint32_t        in_bytes;      /* in 的字节数（0 = 未给） */
    uint32_t        out_bytes;     /* out 的字节数（0 = 未给） */
    uint64_t        flags;         /* 按 opcode 解释；未知位必须被忽略 */
    stfs_status_t   status;        /* 服务端回填的 `stfs_status_t` */
} STFS_ALIGN8 stfs_ea_envelope_t;

/** **取表（唯一生产入口）**：调 `stfs_query_interface`，并核验表结构尺寸、
 * ABI 主次版本、以及三支基线成员**非 NULL**（表真的装上了）。
 * 未装配/版本不匹配 ⇒ `STFS_ERR_ABI_MISMATCH` / `STFS_ERR_NOT_READY`，且不写出参。 */
stfs_status_t stfs_ea_host_open(const stfs_api_v1_t **out_api);

/** **使用者**：按 `env->opcode`（`stfs_opcode_t`）把信封派发进操作码平面
 * （`stfs_ea_dispatch`），并回填 `env->status`。无隐藏状态：每次调用都经
 * `stfs_ea_host_open` 现取表（本层唯一全局仍是 `const` 表）。
 * 返回码原样上浮：未登记的码 ⇒ `STFS_ERR_INVALID_ARG`；已登记但未就绪/未编组 ⇒
 * `STFS_ERR_NOT_READY`；桩 ⇒ `STFS_ERR_NOT_SUPPORTED`。 */
stfs_status_t stfs_ea_host_serve(stfs_ea_envelope_t *env);


/* ==========================================================================
 * B10 footprint sink bridge (bao 05 = the only layer that sees 50 and 70)
 * ==========================================================================
 * 70 owns the footprint CONTRACT (fp_wiring->sink, see stfs_block_alloc.h) but must
 * not include 50; 50 owns the payload-link format but must not interpret the tags
 * (journal.h section 3c: the tag domain belongs to the owning layer). This layer is
 * that owner: it turns one footprint into ONE payload-link chain and appends it.
 *
 * Link vocabulary (owned here, not in 50):
 *   tag 1 OLD_LBA  (always)      tag 4 KIND     (only when kind != 0)
 *   tag 2 NEW_LBA  (moves only)  tag 5 FILE_ID  (only when file_id != 0)
 *   tag 3 SEQ      (always)      tag 6 CLUSTERS (always)
 *
 * Why a chain: one payload link = one u64 value + one u32 tag (journal.h), and a
 * footprint carries five numbers. Why "only when": both slots must be non-zero, so
 * a zero cannot be stored -- and in this record a zero means exactly "no new block"
 * (reclaim) / "no identity" (70 already reports that gap honestly).
 *
 * The footprint type is NOT duplicated here: callers pass the real
 * stfs_defrag_footprint_t (stfs_block_alloc.h), so the system keeps one type.
 */
#define STFS_EA_FOOTPRINT_WIRING_BYTES 24u  /* = sizeof(stfs_defrag_footprint_wiring_t) */
#define STFS_EA_FOOTPRINT_LINK_MAX     6u   /* one footprint -> at most six links */
#define STFS_EA_FOOTPRINT_LINK_BYTES   16u  /* = sizeof(stfs_journal_payload_link_t) */
#define STFS_EA_FOOTPRINT_BYTES        40u  /* = sizeof(stfs_defrag_footprint_t) */

/** Bridge state owned by the caller (one per volume/journal); 05 keeps no globals. */
typedef struct stfs_ea_footprint_ctx {
    uint32_t      struct_size;         /* = sizeof(stfs_ea_footprint_ctx_t) */
    uint32_t      reserved0;           /* must be 0 */
    void         *journal;             /* stfs_journal_context_t *; NULL = unwired */
    uint64_t      log_cluster;         /* journal area that receives the chain */
    stfs_status_t last_journal_status; /* raw code of the last append (diagnostics only) */
    uint32_t      append_calls;        /* how many times we actually reached 50 */
    uint32_t      reserved1;
} STFS_ALIGN8 stfs_ea_footprint_ctx_t;

/**
 * Fill a caller-owned stfs_defrag_footprint_wiring_t (passed as an opaque blob so
 * this header stays free of 50/70 types) with 05's sink bound to `ctx`.
 *
 *   wiring == NULL / ctx == NULL / wiring_bytes != sizeof(...) / ctx->reserved0 != 0
 *     => STFS_ERR_INVALID_ARG and NOT ONE BYTE of `wiring` is written;
 *   ctx->journal == NULL => success, the sink is installed but reports NOT_WIRED on
 *     every call (fail-closed: 70 then does not release a single cluster).
 */
stfs_status_t stfs_ea_footprint_wiring_init(void *wiring, uint32_t wiring_bytes,
                                           stfs_ea_footprint_ctx_t *ctx);

/**
 * Encode one footprint (`fp40` = a stfs_defrag_footprint_t, 40 bytes) into
 * `links` (capacity >= 6 * STFS_EA_FOOTPRINT_LINK_BYTES bytes).
 * Every emitted slot is non-zero by construction; zero fields are simply absent.
 * Rejected (STFS_ERR_INVALID_ARG, nothing written): old_lba == 0, seq == 0,
 * clusters == 0, kind outside {0,1,4,5}, a MOVE kind without new_lba, or a
 * RECLAIM kind WITH new_lba (never invent a block that is not there).
 */
stfs_status_t stfs_ea_footprint_encode(const void *fp40, void *links, uint32_t *out_count);


/* 挂载上下文主段的尺寸（**单一推导点**：assembly.c 的 EA_MAIN_BYTES）。
 *
 * 为什么要有函数而不是让调用方自己 sizeof 相加：布局是 05 的实现细节，调用方（测试/驱动）
 * 各自硬编码一次就会漂 —— 今晚已经有四次「按名字/按尺寸猜」的假红假绿。
 *   main = 40 上下文 + 宿主分配通道适配器（**必须**有）
 *   aux  = 80 的 per-volume 实例（给了就绑，不给则 subject_invalidate 返 NOT_SUPPORTED）
 * ★2026-12-10：原来的 `stfs_ea_aux_bytes()` 已删 —— 全仓零调用、零用例（I10），而 aux 段尺寸
 *   对外本来就有**同值字段** `library_info.aux_ctx_bytes`（assembly.c 用 EA_AUX_BYTES 填），
 *   库外消费者取那个字段即可 ⇒ 删掉这条重复通道不丢任何信息。
 * 调用方分配 ctx_storage 时：至少 main；想用 aux 面就再给 aux（尺寸取 library_info.aux_ctx_bytes）。 */
uint32_t stfs_ea_main_bytes(void);

#ifdef __cplusplus
}
#endif

#endif /* STFS_API_ASSEMBLY_H */
