/*
 * stfs_translate.h —— 动作 80（翻译层与热缓存）公开头 · 批 80-A
 *
 * 本批范围 = **缓存一致性最小闭环**（世代映射 + 失效通知 + 精确失效）：
 *   AC-80.4  世代号不匹配即失效，且**不依赖**收到失效通知
 *   AC-80.5  失效通知幂等、可丢失、可乱序、可重放（四种乱序注入均正确）
 *   AC-80.6  一次变更只失效它触及的主体（其他主体 gen 与缓存不变）
 *
 * 为什么先做这三条：本包的核心正确性契约不是"转译"，而是
 * **缓存陈旧 = 正确性问题**（见开发包《关键设计点 1》）。这三条只依赖 `stfs.h` 的
 * 责任主体定义（`stfs_subject_t` / `stfs_gen_t` / `stfs_seq_t`），**不依赖任何别包**：
 *   · 缓存键用**最小责任主体** `(kind, a, b)`，不用卷级/全局事务号（AC-80.4 / .6 的自证面）；
 *   · 校验是**版本比较**，不是匹配清单（AC-80.5 四性质的来源）。
 *
 * 边界（本批**不**做，逐条留给后续批次）：
 *   - 不做数据面 ring（AC-80.7 / .8 / .9 / .10 / .11）；
 *   - 不做热路径直读与读路径分级（AC-80.1 / .2）；
 *   - 不做父日志条目同簇布局（AC-80.12，需与包 50 对齐布局）与 `bypass_cache`（AC-80.13）；
 *   - 不做"只缓存已提交事务"的完整提交闸门形态（AC-80.3，属后续批次）；
 *   - 不定义任何盘上结构：`format_header=None`、`format_constants={}`、`struct_sizes=[]`；
 *   - 无动态分配（缓冲区一律由调用方提供）、无全局可变状态、无宿主头、可 freestanding 编译。
 *
 * 返回码：**一律复用 `stfs.h` 既有错误码，本包不新增错误码**（逐条语义见 §1）。
 *
 * ---- 后续批次的追加（上面那段"本批不做"是**批 80-A 的历史边界**，逐字保留）----
 * 批 80-B（§8）：数据面 ring —— `AC-80.7`（顺序半）/ `.9` / `.10`，窗口外单独登记。
 * 批 80-C（§9/§10）：**提交闸门**（暂存 → 提交，`AC-80.3`）＋ **热路径**
 *   （命中直读块 `AC-80.1`、微秒级 `AC-80.2`、不分配 `AC-80.11`、
 *     `bypass_cache` 生效 `AC-80.13`），五条均在**窗口外单独登记**，门禁窗口仍为 `[4,6]`。
 * `AC-80.12`（父日志条目同簇布局）仍**未具备**：它要与包 `50` 的父日志布局对齐。
 *
 * ---- 再追加（批 W3：父日志条目布局接线）----
 * `AC-80.12` **已具备**：包 `50` 的父日志条目布局已定稿（15 B，`child_cluster` u64@+0、
 * `length_clusters` u32@+8、`type` u8@+13），本包按**只引用不复制**的口径在 §11 以编译期断言钉住
 * "偏移字段与类型标记落在**同一簇**内"，并在 `test/test_layout_align.c` 里对三个簇档
 * 逐槽位独立复算。上面 `:18` 那句"本批不做"是**批 80-A 的历史边界**，逐字保留。
 */

#ifndef STFS_TRANSLATE_H_INCLUDED
#define STFS_TRANSLATE_H_INCLUDED

#include "stfs.h"
#include "stfs_journal_layout.h"  /* 包 50：父日志条目布局的**单一真源**（AC-80.12 只引用不复制） */

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. 返回码语义（全部取自 stfs.h，本包不新增）                        */
/* ------------------------------------------------------------------ */
/*
 *   STFS_OK                            查询命中且世代一致
 *   STFS_ERR_NOT_FOUND         (-40)   无该主体的缓存条目（普通 miss，**不是**陈旧）
 *   STFS_ERR_SUBJECT_STALE     (-110)  有条目但**世代不一致** ⇒ 陈旧；条目已被丢弃
 *   STFS_ERR_SUBJECT_UNKNOWN   (-111)  世代映射里没有该主体 ⇒ 无权威可依，不得供值
 *   STFS_ERR_VERSION_MISMATCH  (-5)    权威递增要求**严格变大**，收到不递增的世代
 *   STFS_ERR_INVALID_ARG       (-20)   必需指针为 NULL / kind 非法 / gen 为 0 / seq 为 0
 *   STFS_ERR_STRUCT_SIZE_INVALID (-11) `struct_size` 与编译期不符
 *   STFS_ERR_BUFFER_TOO_SMALL  (-24)   映射/缓存槽位已满，或通知条数超上限
 *
 * 注意"陈旧"与"miss"是**两个不同结果**：前者表示"曾缓存过、但权威世代已前进"，
 * 后者表示"从未缓存/已被丢弃"。把两者合并会让"缓存陈旧"这一正确性问题失去可观察性。
 */

/* ------------------------------------------------------------------ */
/* 2. 容量边界（本包自身边界，**非**盘上常量）                         */
/* ------------------------------------------------------------------ */

#define STFS_TL_GEN_MAP_SLOTS ((uint32_t)64u)
#define STFS_TL_CACHE_SLOTS   ((uint32_t)64u)

/* ------------------------------------------------------------------ */
/* 3. 世代映射（subject -> 当前世代；唯一权威）                        */
/* ------------------------------------------------------------------ */

/** 世代映射槽位：`subject.kind/a/b` 为键，`subject.gen` 为当前世代。 */
typedef struct stfs_tl_gen_slot {
    stfs_subject_t subject;
    uint32_t       used;      /* 0 = 空槽 */
    uint32_t       reserved0;
} STFS_ALIGN8 stfs_tl_gen_slot_t;

/**
 * @brief 世代映射。
 *
 * `last_seq` 是已应用的最高失效通知序号（单调不减），用于把"重复/乱序/重放"的通知
 * 整条忽略；`applied` / `ignored` 是**本批的可观察性计数器**（只增不减），
 * 让"幂等/可乱序/可重放"三性质在门禁输出里可判读。
 */
typedef struct stfs_tl_gen_map {
    uint32_t           struct_size;
    uint32_t           count;
    stfs_seq_t         last_seq;
    stfs_seq_t         applied;
    stfs_seq_t         ignored;
    stfs_tl_gen_slot_t slots[STFS_TL_GEN_MAP_SLOTS];
} STFS_ALIGN8 stfs_tl_gen_map_t;

/* ------------------------------------------------------------------ */
/* 4. 只读元数据缓存（键 = 最小责任主体）                              */
/* ------------------------------------------------------------------ */

/** 缓存条目：`subject.kind/a/b` 为键，`subject.gen` 为**填充时的世代快照**。 */
typedef struct stfs_tl_cache_entry {
    stfs_subject_t subject;
    uint64_t       value;     /* 本批用不透明 64 位值代表被缓存的元数据 */
    uint32_t       used;      /* 0 = 空槽 */
    uint32_t       reserved0;
} STFS_ALIGN8 stfs_tl_cache_entry_t;

typedef struct stfs_tl_cache {
    uint32_t              struct_size;
    uint32_t              count;
    stfs_tl_cache_entry_t entries[STFS_TL_CACHE_SLOTS];
    /* ---- 批 80-C：**提交闸门**的暂存位（`AC-80.3`）----
     * 暂存内容对 `stfs_tl_cache_lookup()` **不可见**：只有 `stage` 之后再 `commit`，
     * 它才进入上面的 `entries[]`。因此"提交前查询"必然是 miss ——
     * 缓存**只**包含已提交事务的元数据（这正是 `AC-80.3` 的字面要求）。 */
    stfs_tl_cache_entry_t staged;
    uint32_t              staged_used;   /* 0 = 暂存位空 */
    uint32_t              reserved1;
} STFS_ALIGN8 stfs_tl_cache_t;

/* ------------------------------------------------------------------ */
/* 5. 头文件内联助手（单一实现点，实现源与测试共用，不重复写）         */
/* ------------------------------------------------------------------ */

/** 两个主体是否**同一缓存键**：只比较 `kind/a/b`，**不比较** `gen`。 */
static inline int stfs_tl_subject_same_key(const stfs_subject_t *lhs,
                                           const stfs_subject_t *rhs)
{
    if (lhs == NULL || rhs == NULL) {
        return 0;
    }
    return (lhs->kind == rhs->kind) && (lhs->a == rhs->a) && (lhs->b == rhs->b);
}

/** `kind` 是否落在 `stfs.h` 的责任主体枚举内（防把任意整数当主体）。 */
static inline int stfs_tl_subject_kind_valid(const stfs_subject_t *subject)
{
    if (subject == NULL) {
        return 0;
    }
    return subject->kind <= (uint32_t)STFS_SUBJECT_DEFERRED_EVENT;
}

STFS_STATIC_ASSERT(STFS_TL_GEN_MAP_SLOTS > 0u, "世代映射槽位数必须为正");
STFS_STATIC_ASSERT(STFS_TL_CACHE_SLOTS > 0u, "缓存槽位数必须为正");
STFS_STATIC_ASSERT(sizeof(stfs_tl_cache_entry_t) >= sizeof(stfs_subject_t) + sizeof(uint64_t),
                   "缓存条目必须能装下（主体键 + 值）");

/* ------------------------------------------------------------------ */
/* 6. 世代映射接口                                                     */
/* ------------------------------------------------------------------ */

/** 初始化（清零）世代映射。 */
stfs_status_t stfs_tl_gen_map_init(stfs_tl_gen_map_t *map);

/** 登记/覆盖一个主体的当前世代（挂载期建立映射用；`gen` 为 0 一律拒绝）。 */
stfs_status_t stfs_tl_gen_map_register(stfs_tl_gen_map_t *map,
                                       const stfs_subject_t *subject);

/** 读某主体的当前世代。映射里没有它 ⇒ `STFS_ERR_SUBJECT_UNKNOWN`。 */
stfs_status_t stfs_tl_gen_map_current(const stfs_tl_gen_map_t *map,
                                      const stfs_subject_t *subject,
                                      stfs_gen_t *out_gen);

/**
 * @brief **权威**递增：变更提交路径就地推进一个主体的世代。
 *
 * 要求该主体已登记（否则 `STFS_ERR_SUBJECT_UNKNOWN`），且 `new_gen` **严格大于**当前值
 * （否则 `STFS_ERR_VERSION_MISMATCH`）——"世代号只在权威性变更时递增"是契约，不是建议。
 * 本条是 AC-80.4 的关键：它**不经通知通道**推进世代。
 */
stfs_status_t stfs_tl_gen_map_bump(stfs_tl_gen_map_t *map,
                                   const stfs_subject_t *subject,
                                   stfs_gen_t new_gen);

/**
 * @brief 失效通知（可丢失、可重复、可乱序、可重放）。
 *
 * 采用 `stfs.h` 的 `stfs_subject_invalidate_options_t`：通知携带单调 `since_seq`，
 * 接收方只应用 `since_seq > map->last_seq` 的通知，并按主体取**世代最大值**。
 * 因此四种乱序注入都不会改变最终世代与缓存判定（AC-80.5）。
 *
 * 整批语义：**先整批校验、再整批应用**；任一条非法或槽位不足则整条通知拒绝，
 * 不留半截效果（与仓库既有"完整或整批拒绝"口径一致）。
 *
 * **空批合法**（`subject_count == 0`，`subjects` 可为 NULL）：语义是"截至 `since_seq`
 * 无变化"——与"幂等 / 可丢失 / 可乱序 / 可重放"是同一套读法 ⇒ `STFS_OK`、`last_seq` 前进、
 * `applied` 按契约加，且**不凭空创建主体槽**（Lead 2026-11-12 裁定，判据在
 * `test/test_cache_invalidate.c` 的 `test_ac80_5_empty_batch()`）。
 * **上层（05）不得比本层更严**：给它加一条本层没有的拒绝，就是第二套语义——
 * 这条裁定钉在这里，免得下一个人再问一遍。
 */
stfs_status_t stfs_tl_subject_invalidate(stfs_tl_gen_map_t *map,
                                         const stfs_subject_invalidate_options_t *opts);

/* ------------------------------------------------------------------ */
/* 7. 只读元数据缓存接口                                               */
/* ------------------------------------------------------------------ */

/** 初始化（清零）缓存。 */
stfs_status_t stfs_tl_cache_init(stfs_tl_cache_t *cache);

/** 写入/刷新一个条目（记下填充时的世代快照 `gen`；`gen` 为 0 一律拒绝）。 */
stfs_status_t stfs_tl_cache_fill(stfs_tl_cache_t *cache,
                                 const stfs_subject_t *subject,
                                 stfs_gen_t gen,
                                 uint64_t value);

/**
 * @brief 查询：**版本比较**，不是匹配清单。
 *
 * `STFS_OK`               条目存在且 `entry.gen == 当前世代` ⇒ 供值；
 * `STFS_ERR_SUBJECT_STALE` `entry.gen != 当前世代` ⇒ **丢弃条目**并报陈旧（AC-80.4）；
 * `STFS_ERR_SUBJECT_UNKNOWN` 映射里没有该主体 ⇒ 丢弃条目，不供值；
 * `STFS_ERR_NOT_FOUND`    没有该主体的条目。
 *
 * 丢弃是**就地**发生的：陈旧条目不会被再次返回，因此"陈旧只报一次、随后是 miss"，
 * 这一可判读差异正是 AC-80.4 的证据形态。
 */
stfs_status_t stfs_tl_cache_lookup(stfs_tl_cache_t *cache,
                                   const stfs_tl_gen_map_t *map,
                                   const stfs_subject_t *subject,
                                   uint64_t *out_value);

/* ------------------------------------------------------------------ */
/* 8. 数据面 ring 接口（批 80-B：AC-80.7 / .9 / .10）                  */
/* ------------------------------------------------------------------ */
/*
 * 为什么需要它：热路径**不逐操作 IPC**（开发包《关键设计点 5》）。正确性前提（`10-公共约定` §7）：
 *   ① **只有 `COMMITTED` 的槽位可见**；之前的内容一律不可读（防读到**撕裂的元数据**）；
 *   ② 生产者以 **release** 语义发布 `COMMITTED`，消费者以 **acquire** 语义读取；
 *   ③ `acked_seq` **可跳跃**（批量提交允许乱序完成）。
 *
 * 布局硬约束（`stfs.h` 已冻结，本包只消费）：头部 **64 B**、槽位头 **128 B**、载荷 **3968 B**、
 * 槽位总计 **4096 B** ⇒ **槽位数组步长必须是 4096**，否则生产者/消费者**错位**（AC-80.10）。
 *
 * 内存由**调用方提供**（无动态分配）。本批**不碰槽位 CRC 算法**：`crc32c` 由生产者作为入参给出
 * （算法归包 `20`，见 `FREEZE.md` §5），ring 只负责把它**原样发布**，不在此重写一份校验算法。
 */

/** ring 视图：指向调用方内存，本包**不持有也不释放**。 */
typedef struct stfs_tl_ring {
    uint32_t            struct_size;
    uint32_t            capacity;      /* 槽位总数，必须是 2 的幂 */
    uint64_t            total_bytes;   /* 64 + capacity * STFS_RING_SLOT_SIZE */
    stfs_ring_header_t *hdr;           /* 内存首部（64 B） */
    uint8_t            *base;          /* 内存基址（= hdr） */
} STFS_ALIGN8 stfs_tl_ring_t;

/** 本包自身的槽位上限（**非**盘上常量）。 */
#define STFS_TL_RING_MAX_SLOTS ((uint32_t)1024u)

STFS_STATIC_ASSERT(sizeof(stfs_ring_slot_t) == STFS_RING_SLOT_HEADER_SIZE,
                   "槽位头必须是 128 字节（本包按此步长寻址）");
STFS_STATIC_ASSERT(STFS_RING_SLOT_SIZE == 4096u, "槽位总计必须是 4096 字节（步长）");

/** 初始化调用方内存为 ring。`bytes` 必须 >= `64 + capacity*4096`；`capacity` 必须是 2 的幂。 */
stfs_status_t stfs_tl_ring_init(void *mem, uint64_t bytes, uint32_t capacity,
                                stfs_tl_ring_t *out);

/** 取第 `index` 个槽位头部指针（**步长 = `STFS_RING_SLOT_SIZE`**，AC-80.10）。 */
stfs_status_t stfs_tl_ring_slot_at(const stfs_tl_ring_t *ring, uint32_t index,
                                   stfs_ring_slot_t **out_slot);

/** 生产者：占用下一个空闲槽位并置 `WRITING`（**此时内容不可读**）。
 *  `FREE` / `ACKED` / `ABORTED` 三种状态可复用；若该下标上的槽位仍 `COMMITTED` / `WRITING`
 *  ⇒ **背压**，返回 `STFS_ERR_BUFFER_TOO_SMALL`。 */
stfs_status_t stfs_tl_ring_produce_begin(stfs_tl_ring_t *ring, uint32_t opcode,
                                         uint64_t session_id, uint32_t *out_index);

/** 生产者：提交（置 `COMMITTED`，**release 发布**；`committed_seq` 单调推进）。
 *  `payload_len` 上限 `STFS_RING_PAYLOAD_MAX`；`crc32c` 由生产者给出、**原样发布**。 */
stfs_status_t stfs_tl_ring_produce_commit(stfs_tl_ring_t *ring, uint32_t index,
                                          uint32_t payload_len, uint32_t crc32c);

/** 生产者：回退（置 `ABORTED`；槽位可被后续 `produce_begin` 复用）。 */
stfs_status_t stfs_tl_ring_produce_abort(stfs_tl_ring_t *ring, uint32_t index);

/**
 * @brief 消费者：读取槽位（**只有 `COMMITTED` 可读**；acquire 语义）。
 *
 * `STFS_OK`                 状态为 `COMMITTED` ⇒ 返回载荷指针与长度；
 * `STFS_ERR_NOT_READY` (-1) 状态为 `WRITING` ⇒ 内容不完整，**必须被拒绝**（AC-80.7）；
 * `STFS_ERR_NOT_FOUND` (-40) `FREE` / `ABORTED` / `ACKED` ⇒ 无可读内容；
 * `STFS_ERR_INVALID_ARG`    指针为空、下标越界、或**槽位自述下标与请求下标不符**（视图错位）。
 *
 * 只认 `COMMITTED` 是**从严**取字面（"只有 `COMMITTED` 槽位可见"）：`ACKED` 之后内容虽仍完整，
 * 也不再提供读取；需要幂等重读请在 `COMMITTED` 期间完成。
 */
stfs_status_t stfs_tl_ring_consume(const stfs_tl_ring_t *ring, uint32_t index,
                                   const uint8_t **out_payload, uint32_t *out_len);

/** 消费者：确认消费（置 `ACKED`；`acked_seq` **取最大值** ⇒ 可跳跃、**不回退**，AC-80.9）。 */
stfs_status_t stfs_tl_ring_ack(stfs_tl_ring_t *ring, uint32_t index);

/* ------------------------------------------------------------------ */
/* 9. 提交闸门：暂存 → 提交（批 80-C：AC-80.3）                        */
/* ------------------------------------------------------------------ */
/*
 * 为什么单独立一节：`stfs_tl_cache_fill()` 是"直接写入可见条目"，它表达不了
 * **"事务尚未提交"** 这个中间态。`AC-80.3` 要求"缓存**只**包含已提交事务的元数据，
 * 提交前查询应 miss" ⇒ 需要一个**对查询不可见**的暂存位，以及一次显式的提升。
 *
 * 口径（与仓库既有的"完整或整批拒绝"一致）：
 *   · 暂存**只写** `staged`，绝不碰 `entries[]` ⇒ 查询看不到它（这就是闸门本身）；
 *   · `commit` 走与 `fill` **同一条**插入路径（唯一实现点），因此提交后的可见性
 *     与世代校验行为与既有的 `fill` 完全一致；
 *   · 暂存位只有一个：再次 `stage` 覆盖上一次（"最后一次暂存有效"），
 *     `stage_abort` 幂等（对空暂存位调用仍返回 `STFS_OK`）。
 */

/** 暂存一个**尚未提交**的条目（写 `staged`，不碰 `entries[]`）。`gen` 为 0 / 主体非法 ⇒ `-20`。 */
stfs_status_t stfs_tl_cache_stage(stfs_tl_cache_t *cache,
                                  const stfs_subject_t *subject,
                                  stfs_gen_t gen,
                                  uint64_t value);

/** 提交：把暂存内容**提升**为可见条目。暂存位空 ⇒ `STFS_ERR_NOT_FOUND`（不是"静默成功"）。 */
stfs_status_t stfs_tl_cache_commit(stfs_tl_cache_t *cache);

/** 丢弃暂存内容（事务回滚）。暂存位空 ⇒ 仍 `STFS_OK`（幂等）。 */
stfs_status_t stfs_tl_cache_stage_abort(stfs_tl_cache_t *cache);

/* ------------------------------------------------------------------ */
/* 10. 热路径：命中**直接读块**，不经过用户态模块（批 80-C）           */
/* ------------------------------------------------------------------ */
/*
 * 覆盖：`AC-80.1`（命中直接读块、不经用户态模块 ⇒ 打桩计数）、
 *       `AC-80.2`（命中延迟达微秒级，不含寻道 ⇒ 计时）、
 *       `AC-80.11`（热路径不分配 ⇒ 源码/符号表检查，见 `test/static_checks.py`）、
 *       `AC-80.13`（`bypass_cache` 生效 ⇒ 对照测试）。
 *
 * 设计（对应开发包《关键设计点 5》"热路径不逐操作 IPC"）：
 *   · 缓存里存的是该主体元数据的**位置**（本批用不透明 64 位 = 块地址），
 *     不是值本身 —— 因为"直接读块"意味着**命中时仍要读一次块**，只是**不问用户态**；
 *   · **两个注入点**分得很清：`block_read` = 直读通道（设备侧，命中与未命中都走它），
 *     `module_locate` = 用户态模块（**只有未命中或 bypass 才允许调用**）。
 *     调用计数就是 `AC-80.1` 的判据：命中后 `module_calls` 必须**不增加**；
 *   · `bypass_cache != 0` 取自 `stfs.h` 既有词汇（`stfs_read_options_t.bypass_cache` /
 *     `file_get_attr(..., bypass_cache, ...)`）：**跳过命中判定**、直接取最新位置并刷新缓存。
 *   · 本文件**零分配、零全局可变状态**：全部缓冲与结构由调用方提供。
 */

/** 调用方的**块读取器**（直读通道；不经过用户态模块）。`out_len` 回写实际长度。 */
typedef stfs_status_t (*stfs_tl_block_read_fn)(void *ctx, uint64_t location,
                                               uint8_t *out, uint32_t out_cap,
                                               uint32_t *out_len);

/** 用户态模块的**元数据定位**入口（慢路径；每次调用都意味着"走了一次用户态"）。 */
typedef stfs_status_t (*stfs_tl_module_locate_fn)(void *ctx,
                                                  const stfs_subject_t *subject,
                                                  uint64_t *out_location);

/**
 * @brief 热路径视图：指向调用方持有的缓存与世代映射，本包**不分配也不释放**。
 *
 * `hits` / `misses` / `block_calls` / `module_calls` / `bypasses` 是**只增不减**的
 * 可观察性计数器：`AC-80.1` 的判据就是"命中之后 `module_calls` 没有变化"。
 */
typedef struct stfs_tl_hotpath {
    uint32_t                  struct_size;
    uint32_t                  reserved0;
    stfs_tl_cache_t          *cache;       /* 调用方持有 */
    stfs_tl_gen_map_t        *map;         /* 调用方持有（世代权威） */
    stfs_tl_block_read_fn     block_read;
    stfs_tl_module_locate_fn  module_locate;
    void                     *block_ctx;
    void                     *module_ctx;
    uint64_t                  hits;
    uint64_t                  misses;
    uint64_t                  block_calls;
    uint64_t                  module_calls;
    uint64_t                  bypasses;
    uint64_t                  reserved1;
} STFS_ALIGN8 stfs_tl_hotpath_t;

/** 初始化热路径视图（计数器清零）。`cache` / `map` 与两个读入口都必须给出。 */
stfs_status_t stfs_tl_hotpath_init(stfs_tl_hotpath_t *hp,
                                   stfs_tl_cache_t *cache,
                                   stfs_tl_gen_map_t *map,
                                   stfs_tl_block_read_fn block_read, void *block_ctx,
                                   stfs_tl_module_locate_fn module_locate,
                                   void *module_ctx);

/**
 * @brief 热路径读一次元数据。
 *
 * `STFS_OK`                    读到内容（`*out_len` 为实际长度）
 * `STFS_ERR_NOT_READY` (-1)    `block_read` / `module_locate` 未注入
 * `STFS_ERR_INVALID_ARG`       `hp` / `subject` / `out` / `out_len` 为空，或 `out_cap` 为 0
 * `STFS_ERR_SUBJECT_UNKNOWN`   世代映射里没有该主体（未命中且无权威可依 ⇒ 不供值、不填缓存）
 * 其它负值                      由 `module_locate` / `block_read` **原样透传**（不吞错、不改写）
 *
 * 命中路径（`bypass_cache == 0` 且 `lookup == STFS_OK`）：
 *     `hits++` ⇒ **只**调 `block_read`（`block_calls++`），**不调** `module_locate`。
 * 未命中路径：`misses++` ⇒ `module_locate`（`module_calls++`）取位置 ⇒ 按当前世代
 *     `stfs_tl_cache_fill()` ⇒ `block_read`（`block_calls++`）。
 * `bypass_cache != 0`：`bypasses++` ⇒ 跳过 `lookup`，直接 `module_locate` 取**最新**位置
 *     ⇒ 刷新缓存 ⇒ `block_read`（`AC-80.13`：绕过后必须读到最新值）。
 */
stfs_status_t stfs_tl_hot_read(stfs_tl_hotpath_t *hp,
                               const stfs_subject_t *subject,
                               uint32_t bypass_cache,
                               uint8_t *out, uint32_t out_cap, uint32_t *out_len);

/* ------------------------------------------------------------------ */
/* 11. 父日志条目同簇布局对齐（批 W3：AC-80.12）                       */
/* ------------------------------------------------------------------ */
/*
 * 判据（开发包 `AC-80.12`，逐字）：**父日志条目中偏移与类型标记在同一簇内**；
 * 验证方式：**布局断言**。出处是设计稿 §6.1（`新文件系统设计稿.txt:313`）：
 *   "翻译层读取子文件夹偏移时，**同一簇内**顺手拿到类型标记。"
 *
 * 为什么这条归本包、且重要：热路径与日志树直寻都建立在"**读一簇**即同时拿到
 * '往哪跳'（偏移）与'是不是程序文件夹'（类型标记）"之上。若条目跨簇，
 * 一次簇读就拿不全两个字段 —— "顺手取"失效，要么多读一簇，要么拿到半截。
 *
 * 单一真源（`10-公共约定` §14.4）：布局常量与三个推导宏**全部**取自包 `50` 的
 * `stfs_journal_layout.h` —— 父日志条目宽 `STFS_JOURNAL_PARENT_ENTRY_BYTES`、
 * 条目区起点 `STFS_JOURNAL_ENTRY_AREA_OFFSET`、CRC 尾宽
 * `STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES`、内联容量 `STFS_JOURNAL_INLINE_CAPACITY`、
 * 每簇条数 `STFS_JOURNAL_ENTRIES_PER_CLUSTER`。**本包不复制任何一个数字**：
 * 下面的宏只把 50 的推导**代进"同簇"这个判据**，没有第二份容量/偏移规则。
 *
 * 同簇成立的两个条件（都是 50 布局的**推论**，不是本包新增的规则）：
 *   ① 头簇内联段：`entry_area_off + inline_cap × stride + CRC尾 <= head_bytes`
 *      ⇒ 内联条目整条落在头簇载荷内；
 *   ② 溢出段：`per_cluster × stride <= head_bytes`
 *      ⇒ 溢出条目整条落在它所在簇的载荷内（50 的 `ENTRIES_PER_CLUSTER` 向下取整，
 *        余下的零头字节**不参与条目数组**，正是为了不跨簇）。
 * 两条件同时成立 ⇒ 对**任意**槽位，偏移字段（`+0`）与类型标记（`+13`）
 * 必落在同一个簇里。
 *
 * 断言形态与 `50/stfs_journal_layout.h` §5 同一做法：**编译期**钉死（布局漂移 =
 * 本包编译失败），运行期另有 `test/test_layout_align.c` 逐槽位独立复算 + 负对照。
 */

/** 条件①：头簇内联段整条落在头簇载荷内（代入包 50 的推导）。 */
#define STFS_TL_ENTRY_INLINE_INSIDE_ONE_CLUSTER(head_bytes)                        \
    ((STFS_JOURNAL_ENTRY_AREA_OFFSET +                                             \
      STFS_JOURNAL_INLINE_CAPACITY((head_bytes), STFS_JOURNAL_ENTRY_AREA_OFFSET,   \
                                   STFS_JOURNAL_PARENT_ENTRY_BYTES) *              \
          STFS_JOURNAL_PARENT_ENTRY_BYTES +                                        \
      STFS_JOURNAL_HEAD_CRC_TRAILER_BYTES) <= (head_bytes))

/** 条件②：溢出段每条整条落在它所在簇的载荷内（代入包 50 的推导）。 */
#define STFS_TL_ENTRY_SPILL_INSIDE_ONE_CLUSTER(head_bytes)                         \
    (STFS_JOURNAL_ENTRIES_PER_CLUSTER((head_bytes),                                \
                                      STFS_JOURNAL_PARENT_ENTRY_BYTES) *           \
         STFS_JOURNAL_PARENT_ENTRY_BYTES <= (head_bytes))

/** `AC-80.12` 的判据本体：两条件同时成立 ⇒ 偏移与类型标记同簇。 */
#define STFS_TL_PARENT_ENTRY_SAME_CLUSTER(head_bytes)                              \
    (STFS_TL_ENTRY_INLINE_INSIDE_ONE_CLUSTER(head_bytes) &&                        \
     STFS_TL_ENTRY_SPILL_INSIDE_ONE_CLUSTER(head_bytes))

/* 字段偏移锚在包 50 的结构上（本包不另写一套"我以为是 +13"）。 */
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, child_cluster) == 0,
                   "AC-80.12：偏移字段必须在条目首字节（包 50 的布局）");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, type) == 13,
                   "AC-80.12：类型标记必须在条目 +13（包 50 的布局；B9 宽化 length_clusters 后由 +11 变为 +13）");
STFS_STATIC_ASSERT(offsetof(stfs_journal_parent_entry_t, type) + sizeof(uint8_t) <=
                       sizeof(stfs_journal_parent_entry_t),
                   "AC-80.12：类型标记必须整条落在同一个父日志条目内");

/* 三个默认簇档逐个断言"同簇"（与包 50 的 4/16/64 KiB 断言同一批档位）。 */
STFS_STATIC_ASSERT(STFS_TL_PARENT_ENTRY_SAME_CLUSTER(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(4096u)),
                   "AC-80.12：4 KiB 簇上头簇内联与溢出条目都不得跨簇");
STFS_STATIC_ASSERT(STFS_TL_PARENT_ENTRY_SAME_CLUSTER(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(16384u)),
                   "AC-80.12：16 KiB 簇上头簇内联与溢出条目都不得跨簇");
STFS_STATIC_ASSERT(STFS_TL_PARENT_ENTRY_SAME_CLUSTER(
                       STFS_STORAGE_CLUSTER_PAYLOAD_BYTES(65536u)),
                   "AC-80.12：64 KiB 簇上头簇内联与溢出条目都不得跨簇");


/* ------------------------------------------------------------------ */
/* 12. 卷级缓存实例（E5 装配面；批 E5-补 2026-11-11）                  */
/* ------------------------------------------------------------------ */
/*
 * 为什么需要这一节：本包的 13 条入口此前**没有一条有生产消费者**——
 * `stfs_translate.h` 的跨包 include 次数为 0，`05-API装配层/assembly.c` 的 include
 * 清单里也没有它。审计（`verify/T19-生产消费者普查.md:76-84`）把 9 条判为
 * "公开但库内无任何非测试引用"，处置口径是"**接上层（或装配表）**"。
 *
 * 装配层要的不是 13 个零件，而是**一个卷级实例 + 若干动作**：
 *   bind（建实例：缓存 + 世代映射 + 热路径一次装配好）
 *   read（读一次元数据：命中只读块、不问用户态）
 *   stage / commit / abort（提交闸门）
 *   invalidate（权威递增）/ apply_invalidate（应用一条失效通知）
 *   batch_begin / batch_commit / batch_abort（数据面 ring）
 * 于是 `05` 只需为每个卷持有一个 `stfs_tl_volume_t`，**不再自己拼装零件**。
 *
 * 纪律不变：内存与设备面**全部由调用方提供**；本层零分配、零全局可变状态；
 * 所有动作只做"校验 + 转调**既有唯一实现点**"，不新增任何第二份语义。
 */

/** 卷级缓存实例。**整块由调用方持有**（通常放在卷上下文里），本包不分配也不释放。 */
typedef struct stfs_tl_volume {
    uint32_t          struct_size;
    uint32_t          ready;       /* 1 = bind 成功；0 = 未装配（所有动作返回 NOT_READY） */
    stfs_tl_cache_t   cache;       /* 只读元数据缓存 */
    stfs_tl_gen_map_t gen_map;     /* 世代映射（失效权威） */
    stfs_tl_hotpath_t hotpath;     /* 热路径视图（指向上面两个） */
    stfs_tl_ring_t    ring;        /* 数据面 ring 视图（内存由 bind_ring 交给调用方） */
    uint32_t          ring_ready;  /* 1 = bind_ring 成功 */
    uint32_t          reserved0;
} STFS_ALIGN8 stfs_tl_volume_t;

/**
 * 卷级实例的**尺寸下限**（字节）——**唯一事实源**，调用方与 `stfs_library_info()` 都用它，
 * **不要写字面量**（数值会随结构演进变；2026-11-11 实测为 6912，只作快照不作契约）。
 *
 * 与 `stfs_tl_volume_bind()` 的 `vol_bytes` 入参**同一个事实**：
 * `vol_bytes < STFS_TL_VOLUME_BYTES` ⇒ `bind` 返回 `STFS_ERR_NO_SPACE` **且一个字节都不写**。
 * 装配层把它填进 `library_info.aux_ctx_bytes`（**填公式、不填死数**，Lead 2026-11-12 口径）。
 */
#define STFS_TL_VOLUME_BYTES ((uint32_t)sizeof(stfs_tl_volume_t))

/**
 * 装配一个卷级实例。
 *
 * `vol_bytes` = **调用方缓冲的实际字节数**（不是"我认为够"）。
 *   `vol_bytes < STFS_TL_VOLUME_BYTES` ⇒ `STFS_ERR_NO_SPACE`，且**一个字节都不写**
 *   （连 `struct_size` 都不写 —— 尺寸闸门在任何一次访问之前）；
 *   `vol_bytes > STFS_TL_VOLUME_BYTES` ⇒ 只用前 `sizeof(stfs_tl_volume_t)` 字节，**尾部不碰**。
 *   为什么把尺寸做成入参而不是靠调用方先比宏（2026-11-12 人类裁定）：缓冲给小了是
 *   **静默越界写**——不可观测、没有判据会红，比"改签名"严重一个数量级；且现在仓外零消费者，
 *   改签名成本最低。**不留 `_ex` 双路径**（本仓反复出现"两条都在、没人敢删旧的"）。
 * `struct_size` 是**出参**：`bind` 成功后由它填好，调用方不需要预置。
 *
 * `volume_subject` 非 NULL ⇒ 顺带把"卷主体"登记进世代映射（挂载期建立映射）。
 * 注意 `stfs_tl_gen_map_register()` **拒绝 gen == 0**（"0 表示无世代"）⇒ 调用方给的
 * 卷主体必须带一个 >= 1 的世代。
 * **NULL 与 gen=1 的区别不是"缺省值"，是失败形态**（Lead 2026-11-12 口径）：
 *   NULL  ⇒ 不登记 ⇒ 之后 `volume_read` / `volume_stage` / `volume_invalidate` 对任何主体
 *           都返回 `STFS_ERR_SUBJECT_UNKNOWN` —— **显式失败**，调用方立刻知道"这卷还没建映射"；
 *   gen=1 ⇒ 看起来能用，但重挂 / 重格式化之后旧缓存条目会被当成**有效** —— **静默错**。
 *   所以在"还没有卷世代计数器"的阶段，**宁可传 NULL，也不要编一个世代**。
 * `block_read` / `module_locate` 的语义与 `stfs_tl_hotpath_init()` 完全一致，且**两个都必须非 NULL**
 * （缺一个 ⇒ `STFS_ERR_NOT_READY`：没有直读通道就不叫热路径）。
 * `block_read` 收到的 `location` 是本层**完全不解释**的不透明 64 位值（由 `module_locate` 产出）：
 * 调用方可以定义成簇号 / LBA / 字节偏移，只要两侧同一套；读失败按返回码**原样透传**（不改写、不猜）。
 * 失败时 `vol->ready` 保持 0（半装配的实例不许被当成可用）。
 */
stfs_status_t stfs_tl_volume_bind(stfs_tl_volume_t *vol, uint32_t vol_bytes,
                                  const stfs_subject_t *volume_subject,
                                  stfs_tl_block_read_fn block_read, void *block_ctx,
                                  stfs_tl_module_locate_fn module_locate, void *module_ctx);

/** 给实例挂上数据面 ring（内存与容量由调用方给；本层不持有也不释放）。 */
stfs_status_t stfs_tl_volume_bind_ring(stfs_tl_volume_t *vol, void *mem, uint64_t bytes,
                                       uint32_t capacity);

/** 读一次元数据（转调 `stfs_tl_hot_read()`：命中只调 `block_read`、不问用户态）。 */
stfs_status_t stfs_tl_volume_read(stfs_tl_volume_t *vol, const stfs_subject_t *subject,
                                  uint32_t bypass_cache, uint8_t *out, uint32_t out_cap,
                                  uint32_t *out_len);

/** 暂存一个未提交条目（世代取映射里的当前值；主体未登记 ⇒ `SUBJECT_UNKNOWN`）。 */
stfs_status_t stfs_tl_volume_stage(stfs_tl_volume_t *vol, const stfs_subject_t *subject,
                                   uint64_t value);

/** 提交暂存位（暂存位空 ⇒ `NOT_FOUND`，不静默成功）。 */
stfs_status_t stfs_tl_volume_commit(stfs_tl_volume_t *vol);

/** 丢弃暂存位（幂等）。 */
stfs_status_t stfs_tl_volume_abort(stfs_tl_volume_t *vol);

/** **权威递增**：把该主体的世代推进一格（不经通知通道）。主体未登记 ⇒ `SUBJECT_UNKNOWN`。 */
stfs_status_t stfs_tl_volume_invalidate(stfs_tl_volume_t *vol, const stfs_subject_t *subject);

/** 应用一条失效通知（转调 `stfs_tl_subject_invalidate()`：整批校验后整批应用）。 */
stfs_status_t stfs_tl_volume_apply_invalidate(
    stfs_tl_volume_t *vol, const stfs_subject_invalidate_options_t *opts);

/** 生产者：占位（`WRITING`，此时内容不可读）。未挂 ring ⇒ `NOT_READY`。 */
stfs_status_t stfs_tl_volume_batch_begin(stfs_tl_volume_t *vol, uint32_t opcode,
                                         uint64_t session_id, uint32_t *out_index);

/** 生产者：提交（release 发布 `COMMITTED`）。 */
stfs_status_t stfs_tl_volume_batch_commit(stfs_tl_volume_t *vol, uint32_t index,
                                          uint32_t payload_len, uint32_t crc32c);

/** 生产者：回退（`ABORTED`，槽位可复用）。 */
stfs_status_t stfs_tl_volume_batch_abort(stfs_tl_volume_t *vol, uint32_t index);

#ifdef __cplusplus
}
#endif

#endif /* STFS_TRANSLATE_H_INCLUDED */
