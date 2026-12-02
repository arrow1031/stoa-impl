/*
 * stfs_crossfile.h —— 动作 60（跨文件区）公开头 · 批 60-A
 *
 * 本批范围（权威判定与不对称规则）：
 *   AC-60.5  目标侧已确认 + 源侧未抹除  -> 判归目标侧且即刻生效（不对称规则核心）
 *   AC-60.6  源侧仍持有 + 目标侧无确认  -> 不立权，条目进入模糊地带
 *   AC-60.7  批次内部分条目归属模糊时，已确定的条目仍即刻生效（不连坐）
 *
 * 批 60-C 追加段：恢复表（AC-60.4，第 7 节）与移交窗口（AC-60.8 / AC-60.9，第 8 节）。
 * 批 60-D 追加段：移交原子性（AC-60.10）、跨文件区满（AC-60.11）、回收顺序（AC-60.12），见第 9 节。
 *
 * 边界：
 *   - 本头只描述**判定层**的事实输入、归属输出与状态码；
 *     跨文件区的**盘上结构**（布局、几何、偏移、魔数）不在本批定义，留给后续批次。
 *   - 判定层为纯函数：无动态分配、无全局可变状态、无运行期检查宏；
 *     输出缓冲由调用方提供，容量不足时返回明确错误码，绝不静默截断。
 *   - 判定层不依赖包 20/30/40/50 的任何内部结构；两侧事实由调用方组装。
 */

#ifndef STFS_CROSSFILE_H_INCLUDED
#define STFS_CROSSFILE_H_INCLUDED

/*
 * 基础类型的来源：**只有这一处分派点**（照 `fs-api-design/stfs.h` v1.19.1 的同一做法）。
 *
 *   __KERNEL__  —— Linux 内核模块（kbuild）。两条实测事实逼出这一档：
 *     ① kbuild 传 `-nostdinc`，而 Ubuntu 的 `linux-headers-*` 树不补编译器自带头
 *        ⇒ `<stddef.h>` 直接 fatal error；
 *     ② 内核的 `<linux/types.h>` 把 `int64_t` 定义成 `s64`(=long long)，gcc 的
 *        `<stdint.h>` 定义成 `long` ⇒ `stdint-gcc.h:43: conflicting types for 'int64_t'`。
 *     两者都是**内核与 libc 的类型模型不同**，不是写法问题 ⇒ 内核档只能取内核的类型。
 *   __UEFI__ / 其它 —— 用户态、UEFI、Windows：标准 freestanding 头（编译器自带，不拉 libc）。
 *
 * 为什么可以接受在公开头里出现 `__KERNEL__` 分支：它**不改任何布局**，只决定
 * `uint32_t` 这类名字从哪来；三档都必须能编译，布局断言在每档都跑。
 * 判据：用户态 70/60 包全绿 + C11/C++17 双编 + 内核档由 T20 真编。
 *
 * 不用 `-include` 垫片：那会变成**第二个实现点**（另一处就得跟着它同步）。
 */
#if defined(__KERNEL__)
#  include <linux/types.h>    /* 同时给出 uintN_t / intN_t / size_t */
#else
#  include <stddef.h>
#  include <stdint.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. 状态码                                                          */
/* ------------------------------------------------------------------ */

#define STFS_XF_OK                ((int32_t)0)   /* 判定完成 */
#define STFS_XF_ERR_NULL          ((int32_t)-1)  /* 必需指针为 NULL */
#define STFS_XF_ERR_RANGE         ((int32_t)-2)  /* 条数超上限 / 计数非法 */
#define STFS_XF_ERR_CAPACITY      ((int32_t)-3)  /* 输出缓冲不足（不做截断） */
#define STFS_XF_ERR_BADSTATE      ((int32_t)-4)  /* 状态字段不属任何枚举值 */

/* 单批可判定的条目数上限（判定层自身的边界，非盘上常量）。 */
#define STFS_XF_BATCH_MAX_ENTRIES ((uint32_t)256u)

/* ------------------------------------------------------------------ */
/* 2. 事实输入：两侧状态                                              */
/* ------------------------------------------------------------------ */

/* 源侧状态：本批只区分“是否仍持有该条目”。 */
typedef enum {
    STFS_XF_SIDE_ABSENT  = 0,  /* 源侧不持有（不存在，或已抹除） */
    STFS_XF_SIDE_PRESENT = 1   /* 源侧仍持有该条目（未抹除） */
} stfs_xf_side_t;

/* 目标侧状态：是否已确认。 */
typedef enum {
    STFS_XF_DST_UNCONFIRMED = 0,  /* 目标侧无确认 */
    STFS_XF_DST_CONFIRMED   = 1   /* 目标侧已确认 */
} stfs_xf_dst_conf_t;

/* 一条待判定的跨文件区条目的事实。 */
typedef struct {
    uint32_t           entry_id;   /* 条目标识，由调用方决定取值域 */
    stfs_xf_side_t     src_side;   /* 源侧：是否仍持有 */
    stfs_xf_dst_conf_t dst_conf;   /* 目标侧：是否已确认 */
} stfs_xf_entry_t;

/* ------------------------------------------------------------------ */
/* 3. 判定输出：归属与有效性                                          */
/* ------------------------------------------------------------------ */

typedef enum {
    STFS_XF_OWNER_NONE   = 0,  /* 不立权（无可即刻生效的归属） */
    STFS_XF_OWNER_SOURCE = 1,  /* 归源侧 */
    STFS_XF_OWNER_TARGET = 2   /* 归目标侧 */
} stfs_xf_owner_t;

/*
 * 判定结果。
 *   effective == 1 且 ambiguous == 0 ：归属已确定，**即刻生效**（AC-60.5 / AC-60.7）。
 *   effective == 0 且 ambiguous == 1 ：**不立权**，条目进入**模糊地带**（AC-60.6）。
 *   effective == 0 且 ambiguous == 0 ：无条件可立（无主张），不进模糊地带。
 * 两个标志位互斥，不会同时为 1。
 */
typedef struct {
    uint32_t        entry_id;   /* 与输入同源，便于逐条核对 */
    stfs_xf_owner_t owner;      /* 判定出的归属 */
    uint8_t         effective;  /* 1 = 即刻生效 */
    uint8_t         ambiguous;  /* 1 = 进入模糊地带 */
    int32_t         status;     /* 本条判定状态码，成功时为 STFS_XF_OK */
} stfs_xf_verdict_t;

/* ------------------------------------------------------------------ */
/* 4. 判定入口                                                        */
/* ------------------------------------------------------------------ */

/* 单条判定（`judge_entry`）是 `stfs_xf_judge_batch()` 的实现面 ⇒ 声明已收窄到
 * `xf_internal.h`（2026-11-13 公开面收窄批；库外零消费者）。对外请用批量入口。 */

/*
 * 批量判定（AC-60.7：不连坐）。
 *
 * 逐条独立判定：某一条落入模糊地带，**不影响**同批其它已确定条目的立刻生效。
 * entries[0..count) 按原序逐个判定，结果写入 out[0..count)，*out_count 回填已写条数。
 *
 * count == 0 时返回 STFS_XF_OK，且 *out_count = 0（out 允许为 NULL）。
 * count > STFS_XF_BATCH_MAX_ENTRIES 时返回 STFS_XF_ERR_RANGE，*out_count = 0。
 * out_cap < count 时返回 STFS_XF_ERR_CAPACITY，*out_count = 0（绝不部分截断）。
 * 任一条状态字段非法时返回 STFS_XF_ERR_BADSTATE，*out_count = 0。
 * entries / out / out_count 为 NULL（在 count > 0 时）返回 STFS_XF_ERR_NULL。
 */
int stfs_xf_judge_batch(const stfs_xf_entry_t *entries, uint32_t count,
                        stfs_xf_verdict_t *out, uint32_t out_cap,
                        uint32_t *out_count);

/* ------------------------------------------------------------------ */
/* 5. 批次汇总（供上层与测试打印可判读证据）                          */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t total;      /* 已汇总条数 */
    uint32_t effective;  /* effective == 1 的条数 */
    uint32_t ambiguous;  /* ambiguous == 1 的条数 */
    uint32_t none;       /* effective == 0 且 ambiguous == 0 的条数 */
} stfs_xf_batch_summary_t;

/*
 * 汇总一批判定结果：effective / ambiguous / none 三者之和恒等于 total。
 * verdicts 或 out 为 NULL（在 count > 0 时）返回 STFS_XF_ERR_NULL。
 * count > STFS_XF_BATCH_MAX_ENTRIES 返回 STFS_XF_ERR_RANGE。
 * 任一 verdicts[i].status 非 STFS_XF_OK 返回 STFS_XF_ERR_BADSTATE，且不写 *out。
 */
int stfs_xf_summarize(const stfs_xf_verdict_t *verdicts, uint32_t count,
                      stfs_xf_batch_summary_t *out);

/* ------------------------------------------------------------------ */
/* 6. 跨文件区条目表 · 即时提交 · 分发（批 60-B 追加段）               */
/* ------------------------------------------------------------------ */
/*
 * 本段在批 60-A 之上**追加**，上方内容与接口保持原样。
 *
 * 统一口径：
 *   - 本层**不定义任何盘上格式常量**：条目表是内存结构，起始 LBA 与簇数全部
 *     由调用方给出（容量与几何换算归包 30），本层只做顺序分配与分发调度。
 *   - 分发不在即时路径上：提交只动内存表；写序列一律经注入的假写回调交给
 *     调用方（本批不碰真盘、不定义盘上布局）。
 */

#define STFS_XF_TABLE_MAX_ENTRIES ((uint32_t)64u)  /* 内存条目槽位上限（非盘上常量） */
#define STFS_XF_TRACE_MAX_WRITES  ((uint32_t)64u)  /* 写序列记录上限（非盘上常量） */

#define STFS_XF_ERR_FULL      ((int32_t)-5)  /* 条目表已满 */
#define STFS_XF_ERR_DUP       ((int32_t)-6)  /* entry_id 重复 */
#define STFS_XF_ERR_NOTFOUND  ((int32_t)-7)  /* 未找到条目 / 该文件夹无在册条目 */
#define STFS_XF_ERR_IO        ((int32_t)-8)  /* 注入写回调报告失败 */

/* 一条跨文件区条目：入参字段由调用方填写，出参字段由提交填写。 */
typedef struct {
    uint32_t           entry_id;    /* 入参：条目标识，表内唯一 */
    uint32_t           folder_id;   /* 入参：分发聚合键 —— 同一文件夹一次批次 */
    uint32_t           file_id;     /* 入参：文件标识 */
    stfs_xf_side_t     src_side;    /* 入参：源侧事实（与判定层同源） */
    stfs_xf_dst_conf_t dst_conf;    /* 入参：目标侧事实（与判定层同源） */
    uint32_t           clusters;    /* 入参：该条目在跨文件区占用的簇数（> 0） */
    uint64_t           lba;         /* 出参：提交时按顺序分配到的起始 LBA */
    uint8_t            live;        /* 出参：1 = 在册；0 = 分发完成后已抹除 */
} stfs_xf_record_t;

/* 注入的假写入回调：本批不碰真盘，只把写序列交给调用方记录。 */
typedef int32_t (*stfs_xf_write_fn)(void *ctx, uint32_t folder_id,
                                    uint32_t batch_id,
                                    uint64_t lba, uint32_t clusters);

/* 跨文件区条目表（内存态；即时提交只动这张表，不写盘）。 */
typedef struct {
    stfs_xf_record_t records[STFS_XF_TABLE_MAX_ENTRIES];
    uint32_t         count;       /* 已占用槽位数（含已抹除条目） */
    uint32_t         live_count;  /* live == 1 的条数 */
    uint64_t         next_lba;    /* 顺序分配游标：下一条目的起始 LBA */
    uint32_t         next_batch;  /* 下一个分发批次号 */
    stfs_xf_write_fn write_fn;    /* 分发阶段使用的写回调 */
    void            *write_ctx;   /* 写回调上下文 */
} stfs_xf_table_t;

/* 一次写调用的记录：用于核验“按文件夹聚合”与“LBA 连续”。 */
typedef struct {
    uint64_t lba;        /* 本次写调用的起始 LBA */
    uint32_t clusters;   /* 本次写调用覆盖的簇数 */
    uint32_t folder_id;  /* 所属文件夹 */
    uint32_t batch_id;   /* 所属分发批次号 */
} stfs_xf_write_rec_t;

/* 写序列 trace：由分发路径逐条登记。 */
typedef struct {
    stfs_xf_write_rec_t writes[STFS_XF_TRACE_MAX_WRITES];
    uint32_t            write_count;    /* 已登记写调用数 */
    uint32_t            batch_count;    /* 已发起的分发批次数 */
    uint32_t            total_clusters; /* 已分发簇数合计 */
    uint32_t            overflow;       /* 1 = 容量不足被拒（明确报告，不静默截断） */
} stfs_xf_trace_t;

/*
 * 初始化条目表。
 *   - start_lba 由调用方给出（本层不做容量 / 几何换算）。
 *   - write_fn 允许为 NULL：表仍可用于即时提交与回收，但不能执行分发。
 *   - t 为 NULL 返回 STFS_XF_ERR_NULL；成功返回 STFS_XF_OK。
 */
int stfs_xf_table_init(stfs_xf_table_t *t, uint64_t start_lba,
                       stfs_xf_write_fn write_fn, void *write_ctx);

/* 按 entry_id 查重（`table_find`）是 `commit` / `commit_durable` 自带的预校验面 ⇒
 * 声明已收窄到 `xf_internal.h`（2026-11-13）。对外不需要自己查重。 */

/*
 * 即时提交（AC-60.1：即时回报，不等分发完成）。
 *   - 只写内存条目表：分配 extents（lba = next_lba，长度 = rec->clusters）、
 *     置 live = 1，随即返回；**绝不调用 write_fn**。
 *   - 成功返回 STFS_XF_OK 且不修改调用方传入的 rec。
 *   - t / rec 为 NULL 返回 STFS_XF_ERR_NULL。
 *   - 表满返回 STFS_XF_ERR_FULL；entry_id 重复返回 STFS_XF_ERR_DUP。
 *   - clusters == 0 或 next_lba + clusters 溢出返回 STFS_XF_ERR_RANGE。
 */
int stfs_xf_commit(stfs_xf_table_t *t, const stfs_xf_record_t *rec);

/*
 * 清零 trace。trace 为 NULL 返回 STFS_XF_ERR_NULL；成功返回 STFS_XF_OK。
 */
int stfs_xf_trace_init(stfs_xf_trace_t *trace);

/*
 * 分发一个文件夹（AC-60.2 逐条抹除 / AC-60.3 按文件夹聚合、一次顺序写入）。
 *   - 只处理 live == 1 且 folder_id 相符的条目，按 lba 升序各发一次写调用；
 *   - 整批共用一个 batch_id，批次号只自增一次（不是每文件一次）；
 *   - 整批写入**全部成功后**才把这些条目逐条置 live = 0；其它条目逐项不变；
 *   - 任一次写回调失败 -> 返回 STFS_XF_ERR_IO，且不抹除任何条目；
 *   - trace 容量不足 -> 返回 STFS_XF_ERR_CAPACITY，且不写、不抹除（绝不截断）；
 *   - 该文件夹没有在册条目 -> 返回 STFS_XF_ERR_NOTFOUND；
 *   - 表已满导致批次号无法自增 -> 返回 STFS_XF_ERR_FULL；
 *   - write_fn 未注入 -> 返回 STFS_XF_ERR_NULL；t 为 NULL 返回 STFS_XF_ERR_NULL；
 *   - trace 允许为 NULL（只做分发与回收，不记 trace）。
 */
int stfs_xf_distribute(stfs_xf_table_t *t, uint32_t folder_id,
                       stfs_xf_trace_t *trace);

/* ------------------------------------------------------------------ */
/* 7. 恢复表（AC-60.4）· 批 60-C 追加段                               */
/* ------------------------------------------------------------------ */
/*
 * 恢复表共 5 行：把重启后观测到的**持久转移状态**映射到唯一恢复动作。
 *   行 1 COMMITTED   已提交、未分发            -> 重新分发
 *   行 2 DISTRIBUTED 已分发、目标未确认        -> 标记模糊地带
 *   行 3 CONFIRMED   目标已确认、源未抹除      -> 抹除源侧
 *   行 4 COMPLETED   源已抹除、目标已确认      -> 无操作（已完成）
 *   行 5 DANGLING    源已抹除、目标未确认      -> 回滚恢复源
 * 本层只判定、不执行任何 I/O；动作由调用方落实。
 */

/* 恢复动作（恢复表右列）。 */
typedef enum {
    STFS_XF_REC_NONE    = 0,  /* 无操作：转移已完成 */
    STFS_XF_REC_REDO    = 1,  /* 重新分发 */
    STFS_XF_REC_AMBIG   = 2,  /* 标记模糊地带 */
    STFS_XF_REC_ERASE   = 3,  /* 抹除源侧 */
    STFS_XF_REC_RESTORE = 4   /* 回滚恢复源 */
} stfs_xf_recovery_action_t;

/* 恢复表行号（1..5），与上表一一对应。 */
typedef enum {
    STFS_XF_RROW_COMMITTED   = 1,  /* 已提交、未分发 */
    STFS_XF_RROW_DISTRIBUTED = 2,  /* 已分发、目标未确认 */
    STFS_XF_RROW_CONFIRMED   = 3,  /* 目标已确认、源未抹除 */
    STFS_XF_RROW_COMPLETED   = 4,  /* 源已抹除、目标已确认 */
    STFS_XF_RROW_DANGLING    = 5   /* 源已抹除、目标未确认 */
} stfs_xf_recovery_row_t;

/* 一行恢复判定的事实输入（三个持久标志，取值 0/1）。 */
typedef struct {
    uint32_t entry_id;       /* 条目标识（回填，便于逐行核对） */
    uint8_t  distributed;    /* 1 = 已发起分发 */
    uint8_t  dst_confirmed;  /* 1 = 目标侧已确认 */
    uint8_t  src_erased;     /* 1 = 源侧已抹除 */
} stfs_xf_recovery_input_t;

/* 一行恢复判定的输出。 */
typedef struct {
    uint32_t                  entry_id;  /* 与输入同源 */
    stfs_xf_recovery_row_t    row;       /* 命中的行号 1..5 */
    stfs_xf_recovery_action_t action;    /* 该行的恢复动作 */
    stfs_xf_owner_t           owner;     /* 恢复后的归属 */
    int32_t                   status;    /* 成功时为 STFS_XF_OK */
} stfs_xf_recovery_verdict_t;

/*
 * 逐行判定（AC-60.4）。
 *   in / out 为 NULL 返回 STFS_XF_ERR_NULL，且不写 *out。
 *   三个标志位任一非 0/1 返回 STFS_XF_ERR_BADSTATE，且不写 *out。
 *   成功返回 STFS_XF_OK 且 *out 已被完整填写。
 */
int stfs_xf_recover_row(const stfs_xf_recovery_input_t *in,
                        stfs_xf_recovery_verdict_t *out);

/* 行号名（供证据打印），永不返回 NULL。 */
const char *stfs_xf_recovery_row_name(stfs_xf_recovery_row_t row);

/* 恢复动作名（供证据打印），永不返回 NULL。 */
const char *stfs_xf_recovery_action_name(stfs_xf_recovery_action_t action);

/* ------------------------------------------------------------------ */
/* 8. 移交窗口（AC-60.8 / AC-60.9）· 批 60-C 追加段                   */
/* ------------------------------------------------------------------ */
/*
 * 窗口是一次跨文件移交的执行区间：
 *   crossed_half  越半：窗口内写入越过中点；
 *   handed_over   移交：权威方是否已从源侧交给目标侧。
 * 关键规则：**越半不等于移交**。
 *   - crossed_half == 1 且 handed_over == 0 -> 权威方仍为源侧、世代号 gen 不变（AC-60.8）。
 *   - 空窗口（count == 0）完全无操作：handed_over_count == 0、mutated_subjects == 0（AC-60.9）。
 *   - handed_over == 1 而 crossed_half == 0 为**非法组合**，整窗口拒绝、不改动任何字段。
 */

#define STFS_XF_WINDOW_MAX_SUBJECTS  ((uint32_t)64u)   /* 窗口内主体槽位上限（非盘上常量） */
#define STFS_XF_ERR_INVALID_HANDOVER ((int32_t)-9)     /* 未越半却移交：非法组合 */

/* 窗口内一个主体（跨文件转移的承载者）。 */
typedef struct {
    uint32_t        subject_id;  /* 主体标识，窗口内唯一 */
    stfs_xf_owner_t authority;   /* 该主体的权威方 */
    uint32_t        gen;         /* 该主体的世代号 */
} stfs_xf_subject_t;

/* 移交窗口。 */
typedef struct {
    stfs_xf_subject_t subjects[STFS_XF_WINDOW_MAX_SUBJECTS];
    uint32_t          count;         /* 窗口内主体数；0 = 空窗口 */
    uint8_t           crossed_half;  /* 是否越半 */
    uint8_t           handed_over;   /* 是否已移交 */
    stfs_xf_owner_t   authority;     /* 窗口权威方：初始为源侧 */
    uint32_t          gen;           /* 窗口世代号 */
} stfs_xf_window_t;

/* 窗口执行结果（供证据打印）。 */
typedef struct {
    uint8_t         crossed_half;       /* 回显 */
    uint8_t         handed_over;        /* 回显 */
    stfs_xf_owner_t authority;          /* 执行后的权威方 */
    uint32_t        gen;                /* 执行后的世代号 */
    uint32_t        handed_over_count;  /* 本次真正移交的主体数 */
    uint32_t        mutated_subjects;   /* 本次被改动的主体数 */
    int32_t         status;             /* STFS_XF_OK 或错误码 */
} stfs_xf_window_result_t;

/*
 * 初始化窗口：主体数清零、未越半、未移交，权威方为源侧，世代号 = gen。
 * w 为 NULL 返回 STFS_XF_ERR_NULL；成功返回 STFS_XF_OK。
 */
int stfs_xf_window_init(stfs_xf_window_t *w, uint32_t gen);

/*
 * 向窗口追加一个主体（初始权威方 = authority，世代号 = gen）。
 * w 为 NULL 返回 STFS_XF_ERR_NULL；窗口已满返回 STFS_XF_ERR_FULL；
 * subject_id 重复返回 STFS_XF_ERR_DUP；authority 非法返回 STFS_XF_ERR_BADSTATE。
 */
int stfs_xf_window_add_subject(stfs_xf_window_t *w, uint32_t subject_id,
                               stfs_xf_owner_t authority, uint32_t gen);

/*
 * 执行窗口（AC-60.8 / AC-60.9）。
 *   - 空窗口（count == 0）：完全无操作，handed_over_count = 0、mutated_subjects = 0，
 *     权威方与世代号原样回显，返回 STFS_XF_OK。
 *   - crossed_half == 1 且 handed_over == 0：越半未移交，权威方仍为源侧、gen 不变，
 *     两个计数均为 0，不触碰任何主体，返回 STFS_XF_OK（AC-60.8）。
 *   - crossed_half == 1 且 handed_over == 1：移交——每个主体权威方置目标侧、gen 自增 1，
 *     窗口权威方置目标侧、gen 自增 1，handed_over_count = mutated_subjects = count。
 *   - crossed_half == 0（无论 handed_over）：不提权，权威方与 gen 不变、两个计数为 0；
 *     若此时 handed_over == 1 则为非法组合，返回 STFS_XF_ERR_INVALID_HANDOVER，
 *     且不写 *out 的计数字段、不改动窗口与主体。
 *   - w / out 为 NULL 返回 STFS_XF_ERR_NULL。
 */
int stfs_xf_window_run(stfs_xf_window_t *w, stfs_xf_window_result_t *out);

/* ------------------------------------------------------------------ */
/* 9. 移交原子性 · 区满 · 回收顺序（AC-60.10 / .11 / .12）· 批 60-D   */
/* ------------------------------------------------------------------ */
/*
 * 本段在批 60-A..C 之上**追加**，上方接口保持原样。
 *
 * 统一口径：
 *   - 与判定层一致：纯内存计算，不定义任何盘上布局 / 几何 / 偏移常量；
 *     区起始 LBA 与区容量全部由调用方给出（容量与几何换算归包 30）。
 *   - 无动态分配、无全局可变状态、无运行期检查宏；所有失败都有明确返回码。
 */

/* 追加状态码。 */
#define STFS_XF_ERR_REGION_FULL ((int32_t)-10)  /* 跨文件区已满（AC-60.11） */
#define STFS_XF_ERR_ORDER       ((int32_t)-11)  /* 回收动作先于目标侧确认（AC-60.12） */
#define STFS_XF_ERR_NOT_UNIQUE  ((int32_t)-12)  /* 归属不唯一：存在两个权威方（AC-60.10） */

/* ------------------------- 9.1 移交原子性（AC-60.10） ---------------------- */

#define STFS_XF_HANDOVER_MAX_SUBJECTS ((uint32_t)64u)  /* 移交主体槽位上限（非盘上常量） */
#define STFS_XF_HANDOVER_MAX_STEPS    ((uint32_t)16u)  /* 移交关键点上限（非盘上常量） */

/* 一个移交主体：移交前后归属由 source / target 决定。 */
typedef struct {
    uint32_t        subject_id;  /* 主体标识，移交内唯一 */
    stfs_xf_owner_t owner;       /* 该主体当前归属 */
} stfs_xf_handover_subject_t;

/*
 * 一次跨文件移交（原子）。
 *   - 移交是**原子**的：全部主体在**同一提交点**由 source 一次性翻转为 target；
 *     提交点之前的任何关键点中断、重放后归属仍唯一（全 source 或全 target），
 *     绝不存在“部分主体已翻转、部分未翻转”的中间态（AC-60.10）。
 *   - steps_total 为关键点总数（1..MAX_STEPS），每推进一个关键点都可能中断。
 *   - committed == 1 表示原子提交已生效（全部主体归 target）。
 */
typedef struct {
    stfs_xf_handover_subject_t subjects[STFS_XF_HANDOVER_MAX_SUBJECTS];
    uint32_t        count;        /* 已登记主体数 */
    stfs_xf_owner_t source;       /* 移交前归属 */
    stfs_xf_owner_t target;       /* 移交后归属 */
    uint32_t        steps_total;  /* 关键点总数（1..MAX_STEPS） */
    uint32_t        steps_done;   /* 已推进关键点数（0..steps_total） */
    uint8_t         committed;    /* 1 = 原子提交已生效 */
} stfs_xf_handover_t;

/*
 * 初始化移交：主体数清零、未提交、已推进关键点数 = 0，全部主体归属在提交前保持 source。
 *   - source / target 必须为 SOURCE / TARGET 且互不相同；
 *   - steps_total 取 1..STFS_XF_HANDOVER_MAX_STEPS。
 *   - h 为 NULL 返回 STFS_XF_ERR_NULL；参数非法返回 STFS_XF_ERR_BADSTATE。
 */
int stfs_xf_handover_init(stfs_xf_handover_t *h, stfs_xf_owner_t source,
                          stfs_xf_owner_t target, uint32_t steps_total);

/*
 * 追加一个主体（初始归属 = source）。
 *   - h 为 NULL 返回 STFS_XF_ERR_NULL；已满返回 STFS_XF_ERR_FULL；
 *     subject_id 重复返回 STFS_XF_ERR_DUP；已提交后追加返回 STFS_XF_ERR_BADSTATE。
 */
int stfs_xf_handover_add(stfs_xf_handover_t *h, uint32_t subject_id);

/* 移交的单步推进（`handover_step`）是 `window_run` / `handover_replay` 的实现面 ⇒
 * 声明已收窄到 `xf_internal.h`（2026-11-13）。对外用整窗运行或重放入口。 */

/*
 * 重放：把移交从当前持久状态带到一致终态（幂等，AC-60.10）。
 *   - 未提交：补齐剩余关键点直至原子提交，全部主体归 target；
 *   - 已提交：不改动（幂等）；
 *   - 重放后归属必与未中断执行一致（均为 target）。
 *   - h 为 NULL 返回 STFS_XF_ERR_NULL。
 */
int stfs_xf_handover_replay(stfs_xf_handover_t *h);

/*
 * 查询当前唯一归属（AC-60.10 的“不存在两个权威方”）：
 *   - 全部主体归属一致 -> *out_authority 写该归属，返回 STFS_XF_OK；
 *   - 归属不一致（存在两个权威方）-> 返回 STFS_XF_ERR_NOT_UNIQUE，且不写 *out_authority；
 *   - 主体数为 0 -> *out_authority = source，返回 STFS_XF_OK。
 *   - h 或 out_authority 为 NULL 返回 STFS_XF_ERR_NULL。
 */
int stfs_xf_handover_authority(const stfs_xf_handover_t *h,
                               stfs_xf_owner_t *out_authority);

/* ------------------------- 9.2 跨文件区满（AC-60.11） --------------------- */

/*
 * 跨文件区（内存态容量账本）。
 *   - start_lba / capacity 全部由调用方给出（本层不做几何 / 容量换算）；
 *   - used 为已预留簇数，恒满足 used <= capacity。
 */
typedef struct {
    uint64_t start_lba;  /* 区起始 LBA（调用方给出） */
    uint64_t capacity;   /* 区容量（簇数，> 0） */
    uint64_t used;       /* 已占用簇数 */
} stfs_xf_region_t;

/*
 * 初始化区：start_lba 为区首，capacity 为可容纳簇数，used 清零。
 *   - r 为 NULL 返回 STFS_XF_ERR_NULL；capacity == 0 返回 STFS_XF_ERR_RANGE。
 */
int stfs_xf_region_init(stfs_xf_region_t *r, uint64_t start_lba, uint64_t capacity);

/*
 * 在区内预留 clusters 簇（AC-60.11：区满时明确报告，**不丢弃任何条目**）：
 *   - 成功：*out_lba = start_lba + used，used += clusters，返回 STFS_XF_OK；
 *   - 区已满（used + clusters > capacity）：返回 STFS_XF_ERR_REGION_FULL，
 *     **used 保持不变**、**不写 *out_lba** —— 调用方据此保留原条目，绝不静默丢弃；
 *   - r 或 out_lba 为 NULL 返回 STFS_XF_ERR_NULL；clusters == 0 返回 STFS_XF_ERR_RANGE。
 */
int stfs_xf_region_reserve(stfs_xf_region_t *r, uint32_t clusters, uint64_t *out_lba);

/* ------------------------- 9.3 回收顺序（AC-60.12） ----------------------- */

/*
 * 回收台账：以动作序号记录“目标侧确认”与“回收”两个动作的先后。
 *   - 序号自 1 起单调递增；0 表示该动作尚未发生；
 *   - 回收**只在目标侧确认之后**允许（AC-60.12）。
 */
typedef struct {
    uint32_t next_seq;      /* 下一个动作序号（自 1 起） */
    uint32_t seq_confirm;   /* 目标侧确认的动作序号；0 = 尚未确认 */
    uint32_t seq_reclaim;   /* 回收的动作序号；0 = 尚未回收 */
    uint8_t  confirmed;     /* 1 = 目标侧已确认 */
    uint8_t  reclaimed;     /* 1 = 已回收 */
} stfs_xf_reclaim_t;

/*
 * 初始化回收台账：序号清零、未确认、未回收。
 *   - x 为 NULL 返回 STFS_XF_ERR_NULL；成功返回 STFS_XF_OK。
 */
int stfs_xf_reclaim_init(stfs_xf_reclaim_t *x);

/*
 * 记录目标侧确认：序号自增并记入 seq_confirm，confirmed = 1。
 *   - 已确认后重复确认返回 STFS_XF_ERR_BADSTATE；
 *   - x 为 NULL 返回 STFS_XF_ERR_NULL；out_seq 允许为 NULL。
 */
int stfs_xf_reclaim_confirm(stfs_xf_reclaim_t *x, uint32_t *out_seq);

/*
 * 记录回收：**只在目标侧确认之后**允许（AC-60.12）。
 *   - 未确认 -> 返回 STFS_XF_ERR_ORDER（回收先于确认），不消耗序号、不改台账；
 *   - 已确认 -> 序号自增并记入 seq_reclaim，reclaimed = 1，保证 seq_confirm < seq_reclaim；
 *   - 已回收后重复回收返回 STFS_XF_ERR_BADSTATE；
 *   - x 为 NULL 返回 STFS_XF_ERR_NULL；out_seq 允许为 NULL。
 */
int stfs_xf_reclaim_reclaim(stfs_xf_reclaim_t *x, uint32_t *out_seq);

/* ------------------------------------------------------------------ */
/* 10. 跨文件区日志区（AC-60.13）· 盘上留痕 + 权威状态源                */
/* ------------------------------------------------------------------ */
/*
 * 为什么有这一段（维护者 2026-11-11 裁定 A6）：
 *   60 自述"盘上结构不在本批定义"，`stfs_xf_commit()` 只动内存表、**绝不调用 write_fn**，
 *   而既有 `stfs_xf_write_fn` 的签名 `(ctx, folder_id, batch_id, lba, clusters)` **没有字节参数**
 *   —— 它只是"调度通知"，不是字节落地。⇒ 根因不是"忘了接线"，是 60 从来没有过
 *   "一条记录长什么样"的格式。没有格式就无从留痕。
 *
 * 本段的立场：
 *   1. **盘上是权威状态源**，`stfs_xf_table_t` 降级为缓存；重放是唯一重建路径。
 *   2. **一个事实只有一份解释**：`state` 取值与 §7 恢复表 5 行**逐值对应**——
 *      另立一套词汇就会出现两份"转移进行到哪一步"的解释。
 *   3. **提交点单一**：先写记录、后写头 `committed`。半写窗口里那条记录**不可见**。
 *   4. **不碰几何**：区域起点、簇数、簇载荷、记录区起点、槽数**全部由调用方给**
 *      （簇内 head_bytes 与 capacity 的关系属卷几何事实，归 30/D0；本层不猜）。
 *   5. **校验算法由调用方注入**（`stfs_xf_check_fn`）：本仓两套做法并存
 *      （50 用 CRC32C 尾随、40 的属性记录用加法校验），本层不替它们选。
 */

/* ── 格式常量（构建期与 README 对拍；改任一个都是格式版本变更） ────────── */
#define STFS_XF_LOG_FORMAT_VERSION   1u   /* 记录/头的格式版本 */
#define STFS_XF_LOG_REC_BYTES        32u  /* 一条记录 32 B（见 stfs_xf_log_rec_t 的字段表） */
#define STFS_XF_LOG_HEAD_BYTES       64u  /* 日志区头 64 B；调用方给的 head_bytes 必须 >= 它 */
#define STFS_XF_LOG_HEAD_MAGIC       827082328u /* 'XFL1' 小端 = 0x314C4658 */
#define STFS_XF_LOG_REC_MAGIC        827475544u /* 'XFR1' 小端 = 0x31524658 */
#define STFS_XF_LOG_SLOT_MAX         64u  /* 单区记录槽上限（与 STFS_XF_TABLE_MAX_ENTRIES 同值） */

/* 记录状态值域：**与 §7 恢复表的 5 行逐值对应**（不另立词汇）。 */
#define STFS_XF_REC_STATE_COMMITTED   0u  /* 已提交、未分发（恢复表行 1） */
#define STFS_XF_REC_STATE_DISTRIBUTED 1u  /* 已分发、目标未确认（行 2） */
#define STFS_XF_REC_STATE_CONFIRMED   2u  /* 目标已确认、源未抹除（行 3） */
#define STFS_XF_REC_STATE_COMPLETED   3u  /* 源已抹除、目标已确认（行 4，终态） */
#define STFS_XF_REC_STATE_DANGLING    4u  /* 源已抹除、目标未确认（行 5，需回滚） */
#define STFS_XF_REC_STATE_COUNT       5u  /* 已知状态个数；>= 它的取值一律按"未知语义"处理 */

#define STFS_XF_ERR_UNKNOWN_STATE ((int32_t)-9)  /* 重放遇到未知 state：**不猜** */
#define STFS_XF_ERR_CHECK         ((int32_t)-10) /* 校验字节不符 */

/* 一条盘上记录（**布局即格式**：字段顺序/宽度不可改，改就是版本变更）。 */
typedef struct {
    uint32_t magic;       /* STFS_XF_LOG_REC_MAGIC */
    uint32_t entry_id;    /* 条目标识（表内唯一） */
    uint32_t folder_id;   /* 分发聚合键 */
    uint32_t file_id;     /* 文件标识 */
    uint64_t lba;         /* 该条目在跨文件区的起始 LBA */
    uint32_t clusters;    /* 簇数（>= 1） */
    uint8_t  state;       /* STFS_XF_REC_STATE_* */
    uint8_t  src_side;    /* 与 stfs_xf_side_t 同值域 */
    uint8_t  dst_conf;    /* 与 stfs_xf_dst_conf_t 同值域 */
    uint8_t  check;       /* 前 31 B 的校验字节（算法由调用方注入） */
} stfs_xf_log_rec_t;

/* 校验算法：由调用方注入（本层不替 50/40 选 CRC 还是加法）。
 * `bytes/len` 是要被校验的那一段（记录时 len == 31，即末字节之前）。 */
typedef uint8_t (*stfs_xf_check_fn)(void *ctx, const uint8_t *bytes, uint32_t len);

/* 字节落地回调：`byte_offset` 是**相对日志区起点**的字节偏移。
 * 换算成 (lba, 簇内偏移) 是包 30 的几何职责，本层不做。 */
typedef int32_t (*stfs_xf_log_write_fn)(void *ctx, uint64_t byte_offset,
                                        const uint8_t *bytes, uint32_t len);

/* 字节读回回调：与 write 同一坐标（相对日志区起点的字节偏移）。
 * **重放必须能读**——只有写回调的话"掉电后从盘上重放"这条判据根本无法成立。 */
typedef int32_t (*stfs_xf_log_read_fn)(void *ctx, uint64_t byte_offset,
                                       uint8_t *bytes, uint32_t len);

/* 日志区绑定（调用方填；本层一个几何常量都不定义）。 */
typedef struct {
    uint64_t base_byte;      /* 日志区起点在卷内的字节偏移（调用方按几何换算） */
    uint32_t clusters;       /* 区域簇数（>= 1） */
    uint32_t cluster_payload;/* 每簇可用载荷字节（由 30 给） */
    uint32_t head_bytes;     /* 记录区起点 = 头区字节数；必须 >= STFS_XF_LOG_HEAD_BYTES */
    uint32_t capacity;       /* 记录槽数；必须 <= STFS_XF_LOG_SLOT_MAX 且整区装得下 */
    uint64_t generation;     /* 代次（调用方给；提交时自增） */
    stfs_xf_log_write_fn write_fn;  /* 必填：字节落地 */
    void                *write_ctx;
    stfs_xf_log_read_fn  read_fn;   /* 必填：字节读回（重放用） */
    void                *read_ctx;
    stfs_xf_check_fn     check_fn;  /* 必填：校验算法 */
    void                *check_ctx;
    /* —— bind 填充（之后由本层维护） —— */
    uint32_t             committed; /* 已提交槽数（bind 置 0；replay 读头后回填） */
    uint32_t             pending_slot; /* 在途提交的槽号（begin 写） */
    uint8_t              bound;     /* 1 = 已 bind */
    uint8_t              pending;   /* 1 = 有在途提交（begin 与 end 之间） */
    uint16_t             pad0;
} stfs_xf_log_t;

/* 重放报告（**任何结局下都已填好**）。 */
typedef struct {
    uint32_t struct_size;
    uint32_t head_ok;        /* 1 = 头记录通过校验 */
    uint32_t committed;      /* 头里记的已提交槽数 */
    uint32_t count;          /* 成功重放的记录数 */
    uint32_t skipped;        /* 校验不过而跳过的槽数（**点名**在 skipped_slot[]） */
    uint32_t unknown_state;  /* state 取值超出已知值域的记录数（**必上报**） */
    uint32_t truncated;      /* 1 = 点名被容量截断（截断必须自述） */
    int32_t  first_error;    /* 收场错误码（0 = 无） */
    uint64_t generation;     /* 头里的代次 */
    uint64_t write_calls;    /* 本次重放**发出**的写调用数（判据：必须为 0） */
    uint32_t skipped_slot[STFS_XF_LOG_SLOT_MAX];
    stfs_xf_log_rec_t records[STFS_XF_LOG_SLOT_MAX];
} stfs_xf_replay_report_t;

/*
 * 绑定日志区（**不读不写**）：只校验入参与几何自洽，把配置装进 log。
 *   - 任指针 NULL / capacity == 0 / capacity > SLOT_MAX / clusters == 0 /
 *     cluster_payload == 0 / head_bytes < HEAD_BYTES ⇒ STFS_XF_ERR_NULL / _RANGE；
 *   - **整区装得下**：head_bytes + capacity*REC_BYTES <= clusters*cluster_payload ⇒ 否则 _RANGE；
 *   - 成功返回 STFS_XF_OK，committed 置 0（要读盘上的头请用 stfs_xf_replay_run）。
 */
int stfs_xf_log_bind(stfs_xf_log_t *log, uint64_t base_byte, uint32_t clusters,
                     uint32_t cluster_payload, uint32_t head_bytes, uint32_t capacity,
                     uint64_t generation,
                     stfs_xf_log_write_fn write_fn, void *write_ctx,
                     stfs_xf_log_read_fn  read_fn,  void *read_ctx,
                     stfs_xf_check_fn     check_fn, void *check_ctx);

/*
 * 提交点开始：记下"待提交槽号" = 当前 committed。
 * 已有在途提交 ⇒ STFS_XF_ERR_BADSTATE（一次只允许一个在途提交）。
 */
int stfs_xf_region_commit_begin(stfs_xf_log_t *log);

/* 写一条待提交记录（`record_write`）是 `stfs_xf_commit_durable()` 的实现面 ⇒
 * 声明已收窄到 `xf_internal.h`（2026-11-13）。对外用 `commit_durable`（先落盘、后跟表）；
 * 只读侧 `record_read` 仍是公开面（长期内部面，见台账）。 */

/*
 * 提交点结束：**先**把记录写稳（write 已在上一步完成）**后**写头 committed = 待提交槽+1、
 * generation 自增。写头失败 ⇒ 返回 _IO 且 log->committed **不变**（该条仍不可见）。
 * 没有在途提交 ⇒ STFS_XF_ERR_BADSTATE。
 */
int stfs_xf_region_commit_end(stfs_xf_log_t *log);

/*
 * 读第 `slot` 槽并校验（只读，不写盘）。
 *   - 槽号 >= capacity ⇒ _RANGE；
 *   - 魔数或校验字节不符 ⇒ _CHECK（**不返回半条记录**）；
 *   - 成功返回 STFS_XF_OK 并写 *out。
 */
int stfs_xf_record_read(stfs_xf_log_t *log, uint32_t slot, stfs_xf_log_rec_t *out);

/*
 * 掉电重放（**只读勘察**）：读头 → 逐槽读到 committed 为止。
 * 收场码优先级：① 头不可信 ⇒ _CHECK；② 有未知 state ⇒ _UNKNOWN_STATE；
 * ③ 有槽校验不过 ⇒ 仍返回 _CHECK 但其余槽**照常重放**（不整片放弃）；④ 全过 ⇒ OK。
 * 判据：`report.write_calls` **必须为 0**（重放不写盘）。
 */
int stfs_xf_replay_run(stfs_xf_log_t *log, stfs_xf_replay_report_t *report);

/*
 * 把重放结果**灌回条目表**（盘上是权威状态源 ⇒ 表只是缓存，重建是唯一路径）。
 *
 * 口径（每条都能被用例证伪）：
 *   · 表先按 `start_lba` 清空（复用 `stfs_xf_table_init`，`write_fn`/`write_ctx` 原样保留）；
 *   · 每条记录**用记在盘上的 lba**（不是重新顺序分配），但提交仍走 `stfs_xf_commit` —— 
 *     重复 entry_id / 容量满 / lba 溢出这些不变量**只有那一份实现**，本函数不复刻；
 *   · `live` 由 state 推出：**只有 COMMITTED（未分发）算在册**；其余四态都是"分发已发生"⇒ live = 0；
 *   · 全部灌完后 `next_lba` 取**高水位**（max(lba + clusters)），不是最后一条的末尾；
 *   · `report->count == 0` 合法（空区 ⇒ 空表，OK）。
 *
 * 返回：NULL 指针 ⇒ `STFS_XF_ERR_NULL`；条数超表上限 ⇒ `STFS_XF_ERR_RANGE`；
 *       其余错误码来自 `stfs_xf_commit`（DUP / FULL / RANGE），**原样上抛不吞**。
 */
int stfs_xf_table_rebuild_from_replay(stfs_xf_table_t *t,
                                      const stfs_xf_replay_report_t *report,
                                      uint64_t start_lba);

/*
 * **带落盘的即时提交**（裁定 2026-11-12 §3）。
 *
 * 为什么要有它：`stfs_xf_commit()` 只动内存表、**绝不调用 write_fn** —— 那是实现缺陷，
 * 不是设计选择。定调原文（三、日志与事务）要的正是「跨文件的日志先划一个跨文件区…
 * 落实后再挪到新文件夹，**这样即使中途意外停止，那也有老文件夹 + 跨越区的日志支持**」。
 * 只有内存表的提交在"中途停住"时什么都留不下。
 *
 * 顺序（每一步失败都不留半份效果）：
 *   ① **先做表侧预校验**（重复 `entry_id` / 容量满 / lba 溢出）——不先把"落不了地"的
 *      东西写进盘上日志；
 *   ② 取表当前游标作为本条 lba（表与日志必须记同一个 lba）；
 *   ③ `region_commit_begin` → `record_write` → `region_commit_end` ⇒ **这一刻记录已在盘上**；
 *   ④ 再 `stfs_xf_commit()` 把表跟上（它把 lba 分到同一个值）。
 *
 * ③ 与 ④ 之间断电 ⇒ 盘上有记录、内存表没有 ⇒ **重放能把它找回来**（这正是本条要的）。
 * ④ 失败（预校验已挡住绝大多数）⇒ 盘上多一条记录，重放会重建它 ⇒ **不会丢**，只是表暂时落后。
 *
 * 返回：`STFS_XF_OK` / `_NULL` / `_RANGE`（clusters==0、state 越界、lba 溢出）/
 *       `_DUP` / `_FULL`（预校验拒，**一个字节都不写**）/ `_IO`（日志落盘失败）/ 其余为日志层原样上抛。
 */
int stfs_xf_commit_durable(stfs_xf_table_t *t, stfs_xf_log_t *log,
                           const stfs_xf_record_t *rec, uint8_t state);

#ifdef __cplusplus
}
#endif

#endif /* STFS_CROSSFILE_H_INCLUDED */