/*
 * alloc_internal.h — 包 70（文件块与分配）· 批 70-F 的**包内**内部头
 *
 * 为什么要有它：有状态分配器的上下文与"每簇状态码"原语要被 `alloc_state.c`
 * （生命周期 / 查询）与 `alloc_run.c`（分配 / 归还 / 保留）共用。放进公开头会把
 * 实现细节（位图布局、计数器的存在）钉进公开 ABI —— 那是**权属越界**：
 * 公开面只承诺"不透明上下文 + 上述入口"，内部布局随时可演进（P2/P3）。
 *
 * 状态怎么表示（**2 bit / 簇**，一张表）：
 *   - 0 = 空闲（FREE）：唯一可被 `reserve` 发出的状态；
 *   - 1 = 已用·**非**本会话持有：重建期 `note_extent` 登记的盘上真相，
 *         以及 `seal` 时按坏道判据标为已用的坏簇（**永不可发出、也不可 release**）；
 *   - 2 = 本会话**已发出**（reserve）：可 `release` 归还；
 *   - 3 = 本会话**保留**（hold）：`states` 报已用、`reserve` 不发出，只能 `unhold` 撤销。
 * 为什么用"码"而不是三张位图：三个状态互斥且穷尽，码表天然保证"不可能既是保留又是空闲"
 * （两张位图就可能有"空前缀不一致"的组合），且外部存储需求减半（每簇 2 bit）。
 *
 * 纪律：无动态分配、无运行期断言（大小写敏感扫描）、不含宿主头（仅经公开头引入
 * stdint/stddef）。本包**不定义**任何几何常量：簇号、容量一律从入参来。
 */

#ifndef STFS_BLK_ALLOC_INTERNAL_H
#define STFS_BLK_ALLOC_INTERNAL_H

#include "stfs_block_alloc.h"

/* 上下文魔数：挡住"未初始化 / 指针错位 / 结构漂移"的调用（不是安全边界，是判据）。 */
#define STFS_BLK_ALLOC_MAGIC UINT32_C(0x704C4C41)  /* 'p','L','L','A' */

/* 每簇状态码（内部；对外一律折算成 `stfs_cluster_state_t`）。 */
#define STFS_BLK_CODE_FREE     0u  /* 空闲 */
#define STFS_BLK_CODE_USED     1u  /* 已用·非本会话持有（重建登记 / 坏簇） */
#define STFS_BLK_CODE_RESERVED 2u  /* 本会话已发出（可 release） */
#define STFS_BLK_CODE_HELD     3u  /* 本会话保留（可 unhold；不可 release） */

/* 每簇 2 bit ⇒ 每字节 4 簇。 */
#define STFS_BLK_ALLOC_CODES_PER_BYTE 4u

/* ── 公开入参选项的**加性尺寸下限**（2026-12-14）─────────────────────────────
 * 下限 = 本层**真的读**的最后一个字段末端（offsetof + sizeof），**不是**「结构有多大」。
 * 与 05 的 `STFS_EA_*_MIN_BYTES`、40 的 `STFS_VOLUME_OPEN_OPTS_MIN_BYTES` 同一形态：
 *   `struct_size <  下限` ⇒ 拒（本层连自己要读的字段都不全 ⇒ 一个字节都不解释）；
 *   `struct_size >= 下限` ⇒ 收（尾部本层不解释的字段不读；**更长的新头照收**）。
 * **不许**改回 `!= sizeof`：那会把"调用方头比库新"直接判死，而 `struct_size` 机制
 * 承诺的正是加性（stfs.h 的"加项靠 struct_size 管得住、不动 ABI"）。 */
#define STFS_BLK_OPT_MIN_BYTES(type_, last_)                                    \
    ((uint32_t)(offsetof(type_, last_) + sizeof(((type_ *)0)->last_)))

typedef struct stfs_blk_alloc_ctx {
    uint32_t magic;            /* = STFS_BLK_ALLOC_MAGIC（构造时写入） */
    uint32_t sealed;           /* 1 = 重建已收尾（R7 的闸门） */
    uint32_t flags;            /* STFS_BLK_ALLOC_FLAG_* （原样保存） */
    uint32_t degraded_no_bad;  /* 1 = 正以"未授权未知降级"运行（必须可见） */
    uint64_t first_cluster;    /* 可分配区首簇号（由宿主几何给出） */
    uint64_t total_clusters;   /* 可分配区簇总数 */
    uint32_t cluster_size;     /* 簇大小（字节）；本包只转发，不做几何推导 */
    uint32_t reserved0;
    uint64_t rebuild_epoch;    /* R8：调用方给的代次，只带出、不自造 */
    uint8_t *codes;            /* 每簇 2 bit 的状态码表（调用方 scratch 的前段） */
    uint32_t codes_bytes;      /* 状态码表字节数 = ceil(total/4) */
    uint32_t scratch_bytes;    /* 调用方给的 scratch 总字节数 */
    stfs_blk_bad_query_fn is_bad_cluster;  /* 可选：R2 先验否决 */
    void *bad_cookie;
    uint64_t note_extent_count;     /* 重建期记账次数 */
    uint64_t used_total;            /* 已用簇数（码 1/2/3 的计数，守恒自查的对象） */
    uint64_t held_total;            /* 其中：保留（码 3） */
    uint64_t reserved_total;        /* 本会话累计发出（诊断：也是 §8.2 候选③的"是否已用过"） */
    uint64_t released_total;        /* 本会话累计归还 */
    uint64_t bad_marked_clusters;   /* seal 时按坏道判据标为已用的簇数 */
    uint64_t bad_unknown_clusters;  /* 判据"查不到"的空闲簇数（降级留痕） */
    uint64_t reject_unknown_bad;    /* 因"未知不得当好"被拒发的候选次数 */
    uint64_t bad_skip_clusters;     /* reserve 时因坏簇被跳过的簇数（跳过也要记账） */
    uint64_t reserve_fail_no_space; /* 如实"放不下"的次数 */
    uint64_t last_hold_purpose;     /* 最近一次 hold 的用途（可读留痕） */
    uint64_t cursor;                /* next-fit 起搜点（**相对下标**，0..total-1） */
    /* 2026-12-21（GUI 大文件定因）：**小请求专用 next-fit 游标**（相对下标）。
     *   大请求（数据块分配）用 cursor 顺序推进。默认（未置 SMALL_HIGH flag）：小请求
     *   （映射块/元数据 COW，≤16 簇）自低端 forward、优先复用归还的小洞（旧行为）。
     *   置 `STFS_BLK_ALLOC_FLAG_SMALL_HIGH` 时：小请求**反向**从 vol 高端向低扫、取最高
     *   count 簇；因为驱动密集写时释放被 cooling/soft 钉住、没有洞可复用，旧正向游标会
     *   每笔把元数据插进数据段 frontier（数据段 +1/笔，256 段墙后整链重排）。 */
    uint64_t small_cursor;
    /* ── B10 冷却判据（J2：没冷透的簇在 reserve 时不被发出）────────────────
     * 为什么用"注入判据"而不是给码表加第五个 DELAYED 码：码表是 **2 bit/簇**且四码已用满
     * （FREE/USED/RESERVED/HELD，见上方），加第五码必须改公开宏
     * `STFS_BLK_ALLOC_SCRATCH_BYTES` 的公式 —— 那会波及所有按宏分配 scratch 的调用方。
     * 注入判据则零公开结构变更：上下文是不透明的，字节数由 `stfs_blk_alloc_ctx_bytes()` 给。
     * 判据的**唯一实现点**仍是包 70 的 `stfs_cooling_gate_eval()`（stfs_block_alloc.h），
     * 本分配器只消费它的判词，不发明第二份比较。
     * 语义（与 R2 的坏道判据同规）：
     *   · 未接线（NULL）⇒ **不改变既有行为**（reserve 照旧）；"没接冷却表"这件事由
     *     `stfs_blk_alloc_cooling_diag()` 的 `out_probe_set == 0` 如实暴露，不假装已判过；
     *   · 已接线但答"查不到" ⇒ **fail-closed**（该候选不可发）：未知不得当成"不冷却"。 */
    stfs_blk_cooling_query_fn is_cooling;  /* 可选：冷却判据（B10/J2） */
    void *cooling_cookie;
    uint64_t cooling_skip_clusters;  /* reserve 时因"仍在冷却"被跳过的簇数 */
    uint64_t cooling_unknown_reject; /* 因"冷却判据查不到"被拒发的候选次数 */
} stfs_blk_alloc_ctx_t;

/* ── 状态码原语（内部；对外的状态折算只在这里做一次） ────────────────── */
static inline uint8_t stfs_blk_code_get(const stfs_blk_alloc_ctx_t *ctx, uint64_t index)
{
    uint32_t shift = (uint32_t)(index & 3u) * 2u;
    return (uint8_t)((ctx->codes[index >> 2] >> shift) & 3u);
}

static inline void stfs_blk_code_set(stfs_blk_alloc_ctx_t *ctx, uint64_t index, uint8_t code)
{
    uint32_t shift = (uint32_t)(index & 3u) * 2u;
    uint8_t mask = (uint8_t)(3u << shift);
    uint8_t byte = ctx->codes[index >> 2];
    byte = (uint8_t)((byte & (uint8_t)~mask) | (uint8_t)((code & 3u) << shift));
    ctx->codes[index >> 2] = byte;
}

/** 区间是否落在区域内的**唯一**判据（越界即拒，且不做任何部分生效）。 */
static inline uint8_t stfs_blk_range_ok(const stfs_blk_alloc_ctx_t *ctx,
                                        uint64_t first_cluster,
                                        uint64_t cluster_count)
{
    if (cluster_count == 0u) {
        return 0u;
    }
    if (first_cluster < ctx->first_cluster) {
        return 0u;
    }
    if (first_cluster - ctx->first_cluster > ctx->total_clusters) {
        return 0u;
    }
    return (cluster_count <= ctx->total_clusters - (first_cluster - ctx->first_cluster))
               ? 1u
               : 0u;
}

/* alloc.c 里的**既有**紧急保留判据（5% 保留线）。本批复用它，不复制第二套口径：
 * 常规写入不得占用紧急保留；`reserve_enabled == 0` 是"借用紧急保留"的显式入口。 */
stfs_blk_status_t stfs_alloc_reserve_check(uint64_t used_clusters,
                                           uint64_t capacity_clusters,
                                           uint64_t request_clusters,
                                           uint8_t  reserve_enabled,
                                           uint8_t *allowed_out);

#endif /* STFS_BLK_ALLOC_INTERNAL_H */

/* ══════════════════════════════════════════════════════════════════════
 * B10-P3 · 脚印**退化策略**（包内；公开面只留等级与四个读数/入口）
 * --------------------------------------------------------------------------
 * 为什么在包内头（2026-12-14）：这条策略的**执行者**只有本包（`evict()` 改的是本包的
 * 内存环），而它的**触发者**是集成层（见公开头的触发段）。公开头因此只承诺「等级值域 +
 * 四个入口」；淘汰的判据（`complete`）与逐条元数据读数（`meta_at`）是包内实现细节，
 * 今天只有 `defrag.c` 的生产路径用（登记回读 / 淘汰策略），没有包外消费者。
 * --------------------------------------------------------------------------
 * 设计说明（原样搬自公开头，2026-12-14）：完整性不可牺牲，牺牲时间与规模
 *
 * 人类裁定（2026-12-14）：「脚印要保证完整性，但时间可以在紧急时牺牲（只留新脚印，
 *   只留一步，冷数据不留脚印）」「空间紧张时脚印机制只保证文件快速转移和平稳落地」。
 *
 * 四级（`level`，默认 0 = **今天的行为，一字不变**）：
 *   ① NORMAL   完整脚印：环按 16 槽先进先出，满了覆盖最旧（今天唯一的行为）。
 *   ② RECENT   只留新脚印：只保留**最近 KEEP_NEW 条**登记，更旧的整体丢弃。
 *   ③ ONE_STEP 只留一步：每个身份只保留**最近一条**（链身丢、链头留）。
 *   ④ HOT_ONLY 冷数据不留脚印：在 ③ 之上再丢掉**冷身份**的全部条目（热身份仍各留一条）。
 *
 * 三条不可让的硬口径：
 *   ① **淘汰单位是整条**：一条一条地进、一条一条地出；绝不截断字段、绝不"留半条"。
 *      `stfs_defrag_footprint_complete()` 就是这条的**判据**（不是注释里的口号）。
 *   ② **留下的每条仍是完整凭据**：淘汰只"少记几条"，不改写任何幸存条目的任何字节
 *      （用例按 `memcmp` 逐字节比对淘汰前后的幸存条目，不是逐字段抽查）。
 *   ③ **退化只降不升**：淘汰不可逆 ⇒ `evict()` 只在**同级或升级**时继续淘汰；
 *      降级（例如 3 → 1）只改模式读数、**不再删任何一条**——否则"恢复"会变成二次破坏。
 *
 * 触发：**显式调用**，不由本包自己猜。理由是本包**没有**判断压力的三样东西：
 *   · 没有空闲簇视图（簇几何属于包 30）；
 *   · 没有时钟（本包只用逻辑序号，不含宿主头）；
 *   · 不知道日志区还剩多少（属于包 50）。
 *   ⇒ 由**知道压力的一方**（集成层）在自己的检查点调 `stfs_defrag_footprint_evict()`。
 *   本包不设阈值、不自动升级：猜出来的阈值在不同卷上错得不一样，而"什么时候牺牲
 *   历史"是策略决定，不该藏在一个判定函数里。
 *
 * 新/旧、热/冷怎么定（本包**只有**逻辑序号可用）：
 *   · 新/旧 = `seq`（本包分配、单调递增）。**不用墙钟**：本包没有时钟源，注入时钟会新增
 *     ABI 且把"谁的时间"变成跨包歧义（40 的访问时间、50 的日志时间、宿主的 tick 都不同）。
 *   · 热 = 该身份在最近 HOT_WINDOW 次登记内被碰过，**或**在册条数 ≥ 2（在环窗口内被
 *     搬过不止一次 = 正在被整理/被反复写）；冷 = 两者都不成立。
 *   · 身份未知（`file_id == 0`）不构成"一个对象"：只留一步时把**整个未知桶**当作一个
 *     对象只留最新一条。保留多条会假装它们是不同对象——本包认不出，就不许替它们编身份。
 *
 * 淘汰顺序（"最旧 → 最冷 → 非最近一步"）由各等级的**保留集合**表达：
 *   ② 保留"最新 KEEP_NEW 条" ⇔ 从最旧的开始整条丢；
 *   ③ 保留"每个身份的最近一条" ⇔ 先丢链身、链头留下；
 *   ④ 在 ③ 之上丢掉冷身份的全部条目 ⇔ 冷的先走、热的最后走。
 * ② 与 ③ 是**两条轴**（按时间收紧 / 按步数收紧），数量上不必然包含；必须成立的
 * 唯一包含关系是 **④ 的保留集合 ⊆ ③ 的保留集合**，用例对这条有断言。
 *
 * **为什么不在 40 B 的脚印记录尾部加字段**（这是本批唯一一处"想加而没加"）：
 *   `stfs_defrag_footprint_t` **没有** `struct_size`，它的 40 B 宽度就是**已冻结的落盘格式**：
 *   05 的 `stfs_ea_footprint_encode()` 把它编成 ≤6 个 16 B 载荷链接槽，`footprint_sink.c`
 *   还静态断言了 `sizeof == 40`。尾部加字段 = 改**线上格式**（新旧宿主互相解错链），那是
 *   MAJOR，不是可以随手付的 MINOR。故退化侧元数据放在**记录旁边**（本包的并行环），
 *   由 `stfs_defrag_footprint_meta_at()` 读出；落地面收到的仍是逐字节相同的 40 B。
 *   ⇒ 因此 `evict()` **不调落地面**（持久面的回收属于包 50 的权属）：它只压缩内存面，
 *   并把**代数**（`stfs_defrag_footprint_generation()`）交给宿主，由宿主决定把旧代数的
 *   链标记为放弃。本包不碰日志区，也不假装自己回收了它。
 * ══════════════════════════════════════════════════════════════════════ */

/* ② 保留的"新脚印"条数 = 环容量的 1/4：留下一个批次的空间，环还能继续接新登记。 */
#define STFS_DEFRAG_FOOTPRINT_KEEP_NEW   4u
/* 温度窗口 = 环容量的一半：最近 8 次登记内被碰过算"热"。 */
#define STFS_DEFRAG_FOOTPRINT_HOT_WINDOW 8u

/** 冷/热（`stfs_defrag_footprint_meta_t::tier` 的取值域）。 */
typedef enum stfs_footprint_tier {
    STFS_FP_TIER_COLD = 0, /* 冷：最近 HOT_WINDOW 次登记内没再动过，且在册只搬过一次 */
    STFS_FP_TIER_HOT  = 1  /* 热：最近窗口内动过，或在册搬动次数 ≥ 2 */
} stfs_footprint_tier_t;

/** 一条**在册**脚印的退化侧读数（**不改动 40 B 的脚印记录**，理由见上）。 */
typedef struct stfs_defrag_footprint_meta {
    uint64_t seq;            /* 与 `stfs_defrag_footprint_at(index)` 是**同一条** */
    uint64_t last_touch_seq; /* 该身份在册最近一条的序号（它自己是最新时 == seq） */
    uint32_t generation;     /* 该条登记时所在的退化代数（0 = 从未退化过） */
    uint32_t tier;           /* STFS_FP_TIER_COLD / HOT（按 last_touch_seq 与在册条数判） */
    uint32_t moves;          /* 该身份在册条数（1..SLOTS；身份未知的整桶算一个对象） */
    uint32_t pad;            /* 显式填充，恒 0 */
} stfs_defrag_footprint_meta_t;

/* 在册第 `index` 条的退化侧读数（下标 0 = 最旧，与 `_at()` 同序）。
 * 越界 ⇒ `NO_FOOTPRINT`（与 `_at()` 同规："没有"就说没有，不返回空条目）。 */
stfs_blk_status_t stfs_defrag_footprint_meta_at(uint64_t index,
                                                stfs_defrag_footprint_meta_t *out);

/* 一条脚印是否**结构自洽**（"整条留或整条丢"的判据，恢复侧可直接复用）：
 *   `seq >= 1` ∧ `clusters >= 1` ∧ `old_lba != STFS_CLUSTER_NONE` ∧
 *   `kind ∈ {0,1,4,5}` ∧（搬动面：`new_lba != STFS_CLUSTER_NONE`；
 *                   归还面：`new_lba == STFS_CLUSTER_NONE`）。
 * 与 05 的编码器同一条"能不能落盘"判据，另加一条生产侧不变量（旧块必须是真簇号）。
 * `file_id == 0` **不算残缺**：身份未知是已登记的缺口，不是被截断的字段。
 * 返回 `OK` 且 `*ok == 1/0`；指针为空 ⇒ `BADARG`（不返回"看着像 OK"的假绿）。 */
stfs_blk_status_t stfs_defrag_footprint_complete(const stfs_defrag_footprint_t *fp,
                                                 uint8_t *ok);


/* ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 · **整块蒸发**（文件夹整树回收）的留痕通道（包内）
 * --------------------------------------------------------------------------
 * 2026-12-14：从公开头下移。理由 = 上面 P3 同一条：今天**没有包外代码消费者**
 * （`verify/wired-baseline.txt` 登记在案），而公开面只该承诺真有人在用的东西。
 * 宿主 / 40 的整树删除接上时，**整段上移**回公开头并登记跨包接线。
 * ══════════════════════════════════════════════════════════════════════
 * 裁定 2026-11-12 §1 · **整块蒸发**（文件夹整树回收）的留痕通道
 *
 * 原文（四、删除与回收）：「把每个文件夹和里头的所有文件都视为统一的一个文件
 * 『蒸发』掉，这样回收也能很快」。
 *
 * 为什么需要**一个新入口**（不是循环调 `stfs_free_footprinted()`）：
 *   ① 一次蒸发是**一个事件**，不是 N 次互不相干的释放 —— 循环调用会让恢复侧看到
 *      N 条独立脚印，无法回答「这一批簇是不是同一次蒸发」；
 *   ② 循环调用**不是原子的**：第 3 段登记失败时前 2 段已经改了状态表 ⇒ 留下一个
 *      「半蒸发」的子树。那是本仓判据学里最坏的一类（有痕迹、但不是事实）。
 *   ③ 本入口先整批预校验、再整批登记、最后整批写状态 ⇒ 失败时**一个簇都不动**。
 *
 * **一次蒸发 = 一个连续的 `seq` 区间**（`footprint_first_seq .. footprint_last_seq`，
 * 长度恰为 `extent_count`）。区间就是"同一次蒸发"的身份：恢复侧按区间取整批，
 * 区间不完整（`footprint_range_complete == 0`）⇒ **整段丢弃**，不许拿半份历史去修。
 * 每个 extent 一条脚印（`kind` 同批一致、`file_id` 同批一致、`new_lba` 恒为哨兵
 * `STFS_CLUSTER_NONE`）—— 单条脚印只有一对 `{old_lba, clusters}`，装不下 N 段，
 * 所以"统一的一个文件"落在**同一区间 + 同一身份**上，而不是硬塞进一条记录。
 *
 * 判据方向（裁定 §1）：**正向面必须有** —— 正常蒸发 ⇒ 脚印齐全（区间完整、逐段可读回）
 * 且可重放；负对照 = 绕过本入口直接改状态表 ⇒ 蒸发后 `alloc_walk` 看不到这批簇的去向
 * （状态表里已经 FREE、脚印里查不到）⇒ 必红。
 * ══════════════════════════════════════════════════════════════════════ */

/** 蒸发区间里的一段（簇号与簇数一律从入参来，本包不定义几何）。 */
typedef struct stfs_evaporate_extent {
    uint64_t cluster;      /* 首簇号（0 是**合法**簇号；"无对象"的哨兵是 STFS_CLUSTER_NONE） */
    uint64_t clusters;     /* 簇数（≥ 1；须装进脚印的 u32 字段，超了报 BADARG，不截断） */
} stfs_evaporate_extent_t;

/** 一次蒸发的请求。`extents` 里的段**不许互相重叠**（重叠 ⇒ 同一批簇被放走两次）。 */
typedef struct stfs_evaporate_request {
    /** 簇状态表（in / out）：给了就由本包按判词整批写成 FREE / DELAYED；
     *  `NULL` ⇒ 本包**一个状态都不写**（`state_written == 0`），只登记脚印 + 给判词。 */
    stfs_cluster_state_t *states;
    uint64_t state_count;                 /* 表容量（簇数），由包 30 / 40 给出 */
    uint64_t file_id;                     /* 被蒸发主体的身份（文件夹 / 文件）；0 = 本层拿不到 */
    const stfs_evaporate_extent_t *extents; /* 区间数组（≥ 1 段，≤ STFS_EVAPORATE_EXTENT_MAX） */
    uint32_t extent_count;                /* 段数 */
    uint8_t  preempt;                     /* 0 = 规范：没冷透只进 DELAYED；1 = 压力取舍 */
    uint8_t  pad[7];                      /* 显式填充 */
} stfs_evaporate_request_t;

typedef struct stfs_evaporate_result {
    uint64_t footprint_first_seq;    /* 区间首序号（0 = 没登记） */
    uint64_t footprint_last_seq;     /* 区间末序号；与首连续、长度 = extents_registered */
    uint64_t extents_registered;     /* 真的登记成功的段数（全成或 0，不出现"记了一半"） */
    uint64_t clusters_total;         /* 请求里所有段的簇数之和 */
    uint64_t released_clusters;      /* 真写成 FREE 的簇数（`states` 缺失时恒 0） */
    uint64_t delayed_clusters;       /* 真写成 DELAYED 的簇数（`states` 缺失时恒 0） */
    uint64_t footprint_sink_calls;   /* 落地面实际被调用次数（整批 = 段数） */
    uint64_t file_id;                /* 身份原样带出；0 = 身份未知 */
    uint32_t kind;                   /* 落进脚印的原因（`stfs_footprint_kind_t`） */
    uint8_t  footprint_registered;   /* 1 = 整批登记成功（任何状态改写之前） */
    uint8_t  footprint_range_complete; /* 1 = [first..last] 恰好是整批（恢复侧可整段采信） */
    uint8_t  footprint_unwired;      /* 1 = 脚印面未接线 ⇒ 红（一个簇都不动） */
    uint8_t  footprint_failed;       /* 1 = 落地面拒绝 / 内存面看不见 ⇒ 一个簇都不动 */
    uint8_t  footprint_identity_reported; /* 1 = file_id 非 0；0 = 身份未知已登记 */
    uint8_t  cooling_checked;        /* 1 = 本次真的过了闸门 */
    uint8_t  cooling_reusable;       /* 1 = 闸门说"冷透" */
    uint8_t  preempted;              /* 1 = 没冷透但按压力取舍收回可用池（kind = PREEMPT） */
    uint8_t  cooling_unwired;        /* 1 = 冷却面未接线 ⇒ 红 */
    uint8_t  state_written;          /* 1 = 本函数真的改写过状态表 */
    uint8_t  pad[6];                 /* 显式填充，避免未初始化字节 */
} stfs_evaporate_result_t;

/** 一次蒸发最多多少段（= 脚印环槽数：装不下的整批拒绝，不许只记一半）。 */
#define STFS_EVAPORATE_EXTENT_MAX STFS_DEFRAG_FOOTPRINT_SLOTS

/* 整块蒸发的留痕入口（裁定 2026-11-12 §1）。
 *
 * 失败一律**一个簇都不动**（状态表按入参原样留在内存里、脚印环回到调用前）：
 *   · `extents == NULL` / `extent_count == 0` / 某段 `clusters == 0` / 簇数超出 u32 ⇒ BADARG；
 *   · 段与段**重叠** ⇒ `OVERLAP`（同一批簇放走两次 = 两个权威）；
 *   · 区间越界 ⇒ `RANGE`；段里出现"空闲"簇 ⇒ `STATE`（放走别人的块）；
 *   · 脚印环装不下整批 ⇒ `FP_FULL`（**整批拒绝**：区间不完整的历史比没有历史更坏）；
 *   · 未接线 ⇒ `NOT_WIRED`（`footprint_unwired` / `cooling_unwired` 分清是哪一面）；
 *   · 落地面返回非 OK ⇒ **原样透传**该码 + `footprint_failed = 1`，内存面**回滚**到调用前
 *     （内存面不许比日志记得更多，也不许比它更少）。
 * 成功语义与 `stfs_free_footprinted()` 同一套判词：冷透 ⇒ FREE；没冷透且未授权抢占 ⇒
 * DELAYED；没冷透但授权抢占 ⇒ FREE + `kind = PREEMPT`（取舍被允许，留痕不被免除）。 */
stfs_blk_status_t stfs_evaporate_footprinted(const stfs_evaporate_request_t *req,
                                             const stfs_defrag_footprint_wiring_t *fp_wiring,
                                             const stfs_cooling_gate_t *gate,
                                             stfs_evaporate_result_t *out);
