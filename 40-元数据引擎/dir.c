/*
 * dir.c — 包 40（元数据引擎）· E2：目录/文件对象层（本批只落 `dir_create`）
 * ============================================================================
 * 配方出处：审计 §5.13。骨架照抄 `subvol.c`（守卫 → 校验 → 改 → 暂存 → 提交 → 回滚），
 * 对象写入照抄 `t_commit_one`（`txn_begin` / `txn_stage_write` / `txn_commit`）。
 *
 * 原子性：父目录条目与子目录对象在**同一事务**内暂存 ⇒ 一次提交，二者同生。
 * 目录内容变更 = 该 `FOLDER_LOG` 主体的新版本（§5.11），故这里是"写主体"，不是"改原地"。
 */

#include "meta_internal.h"

/* H-44：目录链分批收缩/kill 的批量阈值（每批 ≤4 尾块；最终 kill 剩 ≤6 块 ⇒ 最多 6 主体+父块 =7 ≤8）。 */
#define H44_DIR_KILL_MAX_CHUNKS 6u
#define H44_DIR_SHRINK_BATCH   4u

/*
 * ★ 长期能力（Lead 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
 * 用法：构建时加 `-DSTFS_META_TRACE_CORRUPT` ⇒ 每个 CORRUPT 返回点先打 `[CORRUPT] <file>:<行号>`，
 *   然后**照常返回**（不改语义）。宏包住 return：否则 `if (x) return ...;` 这种无花括号分支会变成
 *   两条语句 ⇒ return 无条件执行 ⇒ 语义被改。默认关：freestanding（驱动/T20）没有 stdio。
 */
#ifdef STFS_META_TRACE_CORRUPT
#include <stdio.h>
#define STFS_RET_CORRUPT()                                                     \
    do {                                                                       \
        (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__);        \
        return STFS_ERR_CORRUPT;                                               \
    } while (0)
#else
#define STFS_RET_CORRUPT() return STFS_ERR_CORRUPT
#endif

/*
 * ★ 覆盖面补丁（Lead 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_CORRUPT_CODE();`）。
 *   这两个宏补上那两类，**不改控制流**（三元仍是三元、return 仍是 return）。
 *   `STFS_CORRUPT_CODE()` 是可嵌入表达式的**逗号式**：先打 trace，再取 CORRUPT 的值。
 */
#ifdef STFS_META_TRACE_CORRUPT
#define STFS_TRACE_CORRUPT()                                                   \
    (void)fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__)
#define STFS_CORRUPT_CODE()                                                    \
    (fprintf(stderr, "[CORRUPT] %s:%d\n", __FILE__, __LINE__), STFS_ERR_CORRUPT)
#else
#define STFS_TRACE_CORRUPT() ((void)0)
#define STFS_CORRUPT_CODE() STFS_ERR_CORRUPT
#endif

/** 根目录主体（约定）：`{FOLDER_LOG, 0, 0}`。 */
/* 结构性修改后必须把已用长度写回头（块头 helper；本文件的多个路径共用）。 */
extern void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes);

static stfs_subject_t dir_root_subject(void)
{
    stfs_subject_t s;
    memset(&s, 0, sizeof(s));
    s.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    return s;
}

static uint32_t dir_strlen(const char *s, uint32_t max)
{
    uint32_t n = 0u;
    while (n < max && s[n] != '\0') {
        n++;
    }
    return n;
}

/* I7（2026-12-15）：改名 = 两条 USN 记录（旧名 + 新名，Windows USN 同形）。 */
static void dir_usn_rename(stfs_meta_context_t *ctx, uint64_t file_id,
                           uint64_t old_parent, const char *old_name,
                           uint64_t new_parent, const char *new_name)
{
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_RENAME_OLD_NAME, file_id, old_parent,
                       old_name, dir_strlen(old_name, STFS_META_MAX_NAME_BYTES));
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_RENAME_NEW_NAME, file_id, new_parent,
                       new_name, dir_strlen(new_name, STFS_META_MAX_NAME_BYTES));
}

/* ==========================================================================
 * 目录容量扩展（§5.11 B「链式扩展块」）——本批追加的簇链层
 * ==========================================================================
 *
 * 一个目录 = 1..N 个**簇块**（N **没有固定上限**，按需增长直到盘上分配不出元数据对象），
 * 每块是一个独立元数据对象（`STFS_META_OBJ_FOLDER_LOG`），载荷 = `[32 B 头][条目区][属性槽区]`：
 *
 *   · 块 0 = 目录自身的 FOLDER_LOG 主体（`{FOLDER_LOG, dir_a, 0}`）；
 *   · 块 i>0 = "续建子项"主体 `{FOLDER_LOG, dir_a + STFS_META_DIR_EXT_SUBJECT_BASE, i}`，
 *     用**独立主体**而不是"一个对象多簇"：每块自身仍受单对象簇数上限约束；
 *   · 头第 28 字节 = 下一块的**主体下标**（0 = 末块），落在既有 `reserved0` 上，
 *     初始块无后继时与 v1 逐字节同构 ⇒ 旧镜像/旧读者不受影响。
 *
 * 为什么每块都必须自带属性槽区：`§5.12` 定属性记录存在**那个目录对象的载荷**里，
 * 且条目的 `attrs_slot` 是**该块内**的下标（`file.c` 用 `dh.attrs_cap` 校验）。
 * 若把条目块与属性块分开，`attrs_slot` 就会指向另一个对象 —— 那会改掉已冻结的语义。
 * 故容量 = Σ(每块属性槽数)，**没有封顶**：末块槽满就再挂一块（`stfs_meta_dir_ensure_room`），
 * 唯一的防呆界限是**卷的总簇数**（链长不可能超过它，且链指针必须严格递增）。
 */

/** dir_chunk_t 定义已移入 predict_internal.h（包内共享；字段/语义不变）。 */

/* ★2026-12-02（性能，可关）：目录枚举的"分页是否走整链"开关。
 *   0 = 新路径（默认）：分页只读**当前块**，下一页由块头的 `next_chunk` 给出 ⇒ 每页 O(1) 次块读。
 *       `next` 必须**严格递增**且指到的块必须存在（否则 CORRUPT）——与按名查找同一条判据，
 *       同一坏链不会出现「枚举 OK、按名 CORRUPT」两个答案（2026-12-15 #2 方案 A）。
 *   1 = 旧路径（逐字保留）：每页先 dir_chain_manifest() 把整条链走一遍拿总块数
 *       ⇒ 复杂度 O(页数 × 块数) = O(N²/16)。实测一次 miss 查找 6,006 次对象加载里
 *       有 5,929 次是这条旧路走出来的（77 页 × 77 块）。
 *   关掉开关必须能逐字复现旧读数——这就是 C3 的回退证明入口。 */
static int g_dir_enum_legacy = 0;

void stfs_meta_dir_enum_set_legacy(int on)
{
    g_dir_enum_legacy = (on != 0) ? 1 : 0;
}

/** 目录块的"续建子项"主体（i = 0 时就是目录自身的主体）。 */
static stfs_subject_t dir_chunk_subject(const stfs_subject_t *base, uint32_t i)
{
    stfs_subject_t s = *base;
    if (i != 0u) {
        s.a = base->a + STFS_META_DIR_EXT_SUBJECT_BASE;
        s.b = (uint32_t)i;
    }
    return s;
}

/** 链序：`subjects[0..count-1]` 依次是目录的块 0、1、…。返回块数（0/负 = 失败）。
 *
 *  `subjects == NULL` ⇒ 调用方只要**块数**（不收集主体），此时 `max` 不参与判据
 *  （早期版本把 `max = 0` 当成"最多 0 块" ⇒ 干净卷上第一次 `dir_create` 就误判
 *  "链断" 而报 CORRUPT —— 实测 143 项失败即由此而来）。
 *  链的**长度本身不设功能上限**（裁定：目录条目随文件数持续增长、无固定上限）；
 *  只保留两条**防呆**判据：块索引必须**严格递增**（防环）且不超过卷容量量级。
 */
static int32_t dir_chain_manifest_walk(stfs_handle_t volume, const stfs_subject_t *base,
                                  stfs_subject_t *subjects, uint32_t max,
                                  uint32_t *out_lens)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t cur = *base;
    uint32_t count = 0u;
    uint8_t *buf;
    uint64_t sanity_max;

    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return (int32_t)STFS_ERR_INVALID_HANDLE;   /* 环境/配置问题，不是链损坏 */
    }
    stfs_meta_ctx_i(ctx)->stats.dir_manifest_calls++;
    buf = ctx->obj_scratch;
    /* 防呆上限：与**卷容量**同量级（一块至少占 1 簇 ⇒ 块数不可能超过簇数）；
     * 容量未知时退回**簇号位宽**允许的极大值。这不是功能上限。
     * B7：地址域宽到 u64 后，旧退回值 0xFFFFFFFF 已是一个**合法簇号**（4 KiB 簇约 16 TiB 处），
     * 拿它当"无限大"会把 16 TiB 以上的正常目录链判成"超上限" ⇒ 退回值随类型改为 UINT64_MAX。 */
    sanity_max = (uint64_t)ctx->storage.cluster_count;
    if (sanity_max == 0u) {
        sanity_max = UINT64_MAX;
    }
    for (;;) {
        stfs_meta_dir_head_t dh;
        uint32_t got = 0u;
        stfs_gen_t gen = 0u;
        stfs_status_t rc;

        if (subjects != NULL && count >= max) {
            return (int32_t)STFS_ERR_BUFFER_TOO_SMALL;  /* 调用方缓冲上限：**不是**损坏 */
        }
        if ((uint64_t)count >= sanity_max) {
            /* 链比卷能容纳的簇数还长 ⇒ 这才是**真损坏**（防呆上限，不是功能上限） */
            return (int32_t)STFS_CORRUPT_CODE();
        }
        if (subjects != NULL) {
            subjects[count] = cur;
        }
        count += 1u;
        /* 头是**自描述**的：用整簇容量的缓冲读，由 `got` 决定实际布局（新旧镜像通吃）。 */
        rc = stfs_meta_subject_read_core(volume, &cur, buf, STFS_META_DIR_CAP_BYTES, &got, &gen);
        if (rc == STFS_ERR_NOT_FOUND || rc == STFS_ERR_SUBJECT_UNKNOWN || got == 0u) {
            if (count == 1u) {
                return 1;                    /* 目录还没有对象 = 单块空目录（现场初始化） */
            }
#ifdef STFS_META_TRACE_CORRUPT
            /*
             * ★ 取证（Lead 2026-11-13，只打印、不改逻辑）：链中途断了 —— 5 个值。
             *   判 (a) 悬空（absorb 改链没更新 next）还是 (b) 起点错（走了一条旧链）。
             */
            (void)fprintf(stderr,
                          "[CHAIN-BREAK] count=%u cur(k=%u a=%llu b=%u g=%u) "
                          "start(k=%u a=%llu b=%u g=%u) rc=%d got=%u\n",
                          (unsigned)count, (unsigned)cur.kind, (unsigned long long)cur.a,
                          (unsigned)cur.b, (unsigned)cur.gen, (unsigned)base->kind,
                          (unsigned long long)base->a, (unsigned)base->b, (unsigned)base->gen,
                          (int)rc, (unsigned)got);
            /*
             * 额外一条（分辨 (a)/(b) 的关键）：**起点主体在表里还在不在、gen 与我们持有的是否一致**。
             *   · base 不在表里 / gen 变了 ⇒ (b) 起点已过期（走的是旧链）；
             *   · base 在且 gen 一致，而 cur（= f(base, next)）不存在 ⇒ (a) 悬空 next。
             */
            {
                uint32_t bidx = 0u;

                if (stfs_meta_subject_index(ctx, base, &bidx) != STFS_OK) {
                    (void)fprintf(stderr, "[CHAIN-BREAK] base NOT in subject table ⇒ 起点已过期\n");
                } else {
                    const stfs_meta_subject_entry_t *brow = &stfs_meta_ctx_i(ctx)->subject_table.entries[bidx];

                    (void)fprintf(stderr,
                                  "[CHAIN-BREAK] base in table: held_gen=%u table_gen=%u same=%d\n",
                                  (unsigned)base->gen, (unsigned)brow->subject.gen,
                                  (brow->subject.gen == base->gen) ? 1 : 0);
                }
            }
            if (subjects != NULL && count >= 2u) {
                const stfs_subject_t *prev = &subjects[count - 2u];

                (void)fprintf(stderr,
                              "[CHAIN-BREAK] prev_chunk(k=%u a=%llu b=%u g=%u) == cur ? %d\n",
                              (unsigned)prev->kind, (unsigned long long)prev->a, (unsigned)prev->b,
                              (unsigned)prev->gen,
                              (prev->kind == cur.kind && prev->a == cur.a && prev->b == cur.b) ? 1 : 0);
            } else {
                (void)fprintf(stderr, "[CHAIN-BREAK] subjects == NULL（调用方没要块主体列表）\n");
            }
#endif
            return (int32_t)STFS_CORRUPT_CODE();   /* 链中途断了：真损坏，不假装末块 */
        }
        if (rc != STFS_OK) {
            return (int32_t)rc;              /* **原样上浮**底层错误（超时/坏道/权限…不是损坏） */
        }
        if (out_lens != NULL) {
            out_lens[count - 1u] = got;
        }
        rc = stfs_meta_dirhead_validate(buf, got, &dh);
        if (rc != STFS_OK) {
            return (int32_t)rc;              /* 目录头校验失败：上浮它的具体码 */
        }
        if (dh.reserved0 == 0u) {
            return (int32_t)count;
        }
        if (dh.reserved0 <= count - 1u) {
            return (int32_t)STFS_CORRUPT_CODE();   /* 链指针必须严格递增（自环/回环 ⇒ 损坏） */
        }
        cur = dir_chunk_subject(base, dh.reserved0);
    }
}

/* ==========================================================================
 * 目录名内存索引（2026-12-03；**空壳阶段**：结构 + 失效钩子 + 统计，查表恒"没有索引"）
 * ==========================================================================
 * 要解决的是**结构性**成本：一次名字查找是线性扫目录链（305 条目 = 77 块），
 * 而一次创建要付 4 趟整链（查重 / 落点 / 校验）≈ 298 次设备读（实测见
 * PERF-READ-AMPLIFICATION-2026-12-02.md §19、§26）。索引把"名字 → (块, 块内偏移)"
 * 变成一次内存查表 ⇒ 命中后只读那**一块**。
 *
 * 为什么第一步只落空壳：索引的全部风险在"失效点漏一个 ⇒ 查不到刚建的文件"。
 * 所以第一个提交只落**结构 + 9 个提交点的失效钩子 + 统计**，并证明两件事：
 *   · 钩子真的在改目录的地方被调用（dir_idx_invalidations 会涨，行号可查）；
 *   · **行为逐字不变**（本阶段 lookup 恒返回"没有可用索引" ⇒ 仍走原来的全链扫描，
 *     dir-walk / io-count 读数与改前逐字相同）。这两条是后面开索引（C3）与
 *     写变异负对照的地基。
 *
 * C2（有界、零分配）：定长静态表（与链长缓存同一手法，内存由调用方/静态给，
 *   不做任何动态分配）。**容量不足就不建索引**——绝不"部分索引"：部分索引会把
 *   "表里没有"当成"盘上没有"，那是静默错误。
 * C3（可关）：g_dir_idx_on，默认 0 = 逐字旧行为；关掉时 hits/builds 必须为 0。
 * C4（并发）：沿用本层既有假设（调用方串行，驱动侧即 lib_lock），不新增要求。
 * ========================================================================== */
/* ★2026-12-15（task-35）：表体是 **ctx 成员**（ctx->dir_idx，类型与字段注释见 meta.h）——
 *   原来是 `static dir_index_t g_dir_idx[4]`（≈49 KB）这一张**全进程共享**表：两张卷同时
 *   挂载时 4 个目录槽被两卷争用（`owner` / `mount_seq` 只保证键不混，槽位仍先到先得）。
 *   搬进 ctx 后每卷自带 4 个槽、互不串；49 KB 不再常驻进程全局（内存随调用方给的上下文走）。
 *   下面两个宏只是编译期别名，保持本文件调用点可读。 */
#define DIR_IDX_MAX_DIRS STFS_META_DIR_IDX_SLOTS
#define DIR_IDX_MAX_ROWS STFS_META_DIR_IDX_ROWS
typedef stfs_meta_dir_idx_row_t  dir_idx_row_t;
typedef stfs_meta_dir_idx_slot_t dir_index_t;

/* C3：默认档由 STFS_DIR_IDX_DEFAULT 一处决定（现在是 1 = 开；关掉 = 逐字旧行为）。 */
static int32_t  g_dir_idx_on = STFS_DIR_IDX_DEFAULT;
/* 每目录行数上限（默认 = 编译期上界）。测试/容量实验可下调；0 = 一律不建索引。 */
static uint32_t g_dir_idx_rows_cap = DIR_IDX_MAX_ROWS;
/* 第二条查找线（(主体, 属性槽)）的开关：与名字线分开拨，收益/读数也分开量。 */
static int32_t  g_dir_subj_idx_on = STFS_DIR_SUBJ_IDX_DEFAULT;
/* 开关世代：以前 set(0) 会逐槽把全局表的 valid 清成 0；表搬进 ctx 后 setter 没有 ctx 参数
 * 可清，改为把世代 +1 ⇒ 旧槽的 epoch 与当前不符（不再同键），下一次查找重建。
 * 「关着不查表、重开不沿用关之前的表」与 C3 的逐字旧行为一致。 */
static uint32_t g_dir_idx_epoch = 0u;

void stfs_meta_dir_subj_index_set(int on)
{
    g_dir_subj_idx_on = (on != 0) ? 1 : 0;
    if (g_dir_subj_idx_on == 0) {
        /* 只丢"属性查找"的能力？不行：表是两条线共用的，关一条只能整表作废
         * （否则一条线用着过期表，另一条不用——那才是分不清的状态）。
         * 表在 ctx 里 ⇒ 归世代作废（见 g_dir_idx_epoch 的注释）。 */
        g_dir_idx_epoch += 1u;
    }
}

void stfs_meta_dir_index_set_capacity(uint32_t rows)
{
    g_dir_idx_rows_cap = (rows > DIR_IDX_MAX_ROWS) ? DIR_IDX_MAX_ROWS : rows;
}

void stfs_meta_dir_index_set(int on)
{
    g_dir_idx_on = (on != 0) ? 1 : 0;
    if (g_dir_idx_on == 0) {
        g_dir_idx_epoch += 1u;   /* 旧表不再同键 ⇒ 重开后重建（同 subj setter） */
    }
}

/** 失效：只清标志，不释放（内存是静态的）。**每个改变目录内容的地方，提交成功后调用。**
 *
 *  为什么"提交成功后才失效"：提交失败 ⇒ 盘上状态未变 ⇒ 索引仍然正确，不必清；
 *  反过来"提交成功后忘了清"才会留下指向不存在条目的索引——那才是错的（清单 A）。
 *  失效**不**看 g_dir_idx_on：钩子是否真的被调用必须可观测（空壳阶段的判据），
 *  而清标志本身不改变任何读写路径的行为。 */
void stfs_meta_dir_index_invalidate(stfs_meta_context_t *ctx, const stfs_subject_t *dir)
{
    uint32_t i;

    if (ctx == NULL || dir == NULL) {
        return;
    }
    stfs_meta_ctx_i(ctx)->stats.dir_idx_invalidations += 1u;
    stfs_pred_name_invalidate(ctx, dir);
    for (i = 0u; i < DIR_IDX_MAX_DIRS; i++) {
        dir_index_t *x = &stfs_meta_ctx_i(ctx)->dir_idx[i];

        if (x->valid != 0u && x->epoch == g_dir_idx_epoch && x->owner == (const void *)ctx &&
            x->dir.a == dir->a && x->dir.b == dir->b && x->dir.kind == dir->kind) {
            x->valid = 0u;
            x->count = 0u;
            x->skipped = 0u;   /* 失效后允许再试一次（条目可能已删掉，容量就够了） */
        }
    }
}

/** 全局失效：本上下文的**所有**目录索引作废（批量改动 / 收尾用，如整树删除/清扫）。 */
void stfs_meta_dir_index_flush(stfs_meta_context_t *ctx)
{
    uint32_t i;

    if (ctx == NULL) {
        return;
    }
    stfs_meta_ctx_i(ctx)->stats.dir_idx_invalidations += 1u;
    stfs_pred_name_invalidate(ctx, NULL);
    for (i = 0u; i < DIR_IDX_MAX_DIRS; i++) {
        dir_index_t *x = &stfs_meta_ctx_i(ctx)->dir_idx[i];

        if (x->owner == (const void *)ctx) {
            x->valid = 0u;
            x->count = 0u;
            x->skipped = 0u;
        }
    }
}

/* 查表/建表的返回码：**谁都不许把"没有索引"当成"名字不存在"**（那就是静默错误）。 */
#define DIR_IDX_LOOKUP_UNKNOWN 0   /* 没有可用索引（未启用 / 未建 / 容量不足）⇒ 调用方走全链扫描 */
#define DIR_IDX_LOOKUP_HIT     1   /* 命中：(out_chunk, out_slot) 可用 */
#define DIR_IDX_LOOKUP_ABSENT  2   /* 表完整且有效，但**没有**这个名字 ⇒ 可直接 NOT_FOUND（0 次块读） */

/* 两个"块级"函数定义在本文件后半段（目录块加载/查找）；索引要先用到，故前置声明。 */
static stfs_status_t dir_chunk_load(stfs_handle_t volume, const stfs_subject_t *base,
                                    uint32_t index, uint8_t *buf, dir_chunk_t *c,
                                    uint32_t site);
static stfs_status_t dir_chunk_find(const uint8_t *buf, const dir_chunk_t *c, const char *name,
                                    stfs_meta_dirent_t *out, uint32_t *out_off);
static stfs_status_t dir_chunk_read_present(stfs_handle_t volume, const stfs_subject_t *base,
                                            uint32_t index, uint8_t *buf, dir_chunk_t *c,
                                            int *out_present, uint32_t site);

/** 取（或分配）某目录的索引槽：**同键复用**（owner + mount_seq + 主体），没有同键才用空槽，
 *  都满才轮转覆盖（丢弃只需清标志，不用写盘）。与链长缓存同一条纪律。 */
static dir_index_t *dir_idx_pick(stfs_meta_context_t *ctx, const stfs_subject_t *dir)
{
    uint32_t i;
    uint32_t free_i = DIR_IDX_MAX_DIRS;

    for (i = 0u; i < DIR_IDX_MAX_DIRS; i++) {
        dir_index_t *x = &stfs_meta_ctx_i(ctx)->dir_idx[i];

        if (x->epoch == g_dir_idx_epoch && x->owner == (const void *)ctx &&
            x->mount_seq == ctx->mount_seq &&
            x->dir.a == dir->a && x->dir.b == dir->b && x->dir.kind == dir->kind) {
            return x;                 /* 同键：有效就用，无效就留给下面重建 */
        }
        if (free_i == DIR_IDX_MAX_DIRS &&
            (x->owner == NULL || x->epoch != g_dir_idx_epoch)) {
            free_i = i;
        }
    }
    if (free_i != DIR_IDX_MAX_DIRS) {
        return &stfs_meta_ctx_i(ctx)->dir_idx[free_i];
    }
    {
        dir_index_t *x = &stfs_meta_ctx_i(ctx)->dir_idx[stfs_meta_ctx_i(ctx)->dir_idx_rr % DIR_IDX_MAX_DIRS];

        stfs_meta_ctx_i(ctx)->dir_idx_rr += 1u;
        return x;                     /* 轮转：把最旧的那份丢掉（只丢标志，无害） */
    }
}

static int dir_idx_same(const dir_index_t *x, stfs_meta_context_t *ctx,
                        const stfs_subject_t *dir)
{
    return (x->epoch == g_dir_idx_epoch && x->owner == (const void *)ctx &&
            x->mount_seq == ctx->mount_seq &&
            x->dir.a == dir->a && x->dir.b == dir->b && x->dir.kind == dir->kind) ? 1 : 0;
}

/* task-8 Phase2c：名字哈希 → 桶下标（混洗低位，避免同一块内相近名字只靠低位碰撞）。
 * 桶数 1024 为 2 的幂；键仍是 D5 折叠哈希（stfs_meta_name_fold_hash*），语义不变。 */
static uint32_t dir_idx_bucket_of(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    return h & (STFS_META_DIR_IDX_BUCKETS - 1u);
}

static void dir_idx_buckets_reset(dir_index_t *x)
{
    uint32_t b;

    for (b = 0u; b < STFS_META_DIR_IDX_BUCKETS; b++) {
        x->bucket[b] = (uint16_t)STFS_META_DIR_IDX_NONE;
    }
}

/**
 * 建表：**一次走链**（每块只读一次），把每个**活**条目的 (name_hash, subject.a) →
 * (块下标, 块内偏移) 写进表里。
 *
 * 三条纪律：
 *   · 先作废再填、填完才置有效：半成品绝不能被读到（读到半个表 = 把"还没建完"当成
 *     "名字不存在"，那是静默错误）；
 *   · **容量不足就不建**（C2）：不留"部分索引"，并记 skipped，避免每次查找都白走一遍链；
 *   · 读链失败（含链指针异常）也**不建**，把判定权交回原来的全链扫描——扫描里有完整的
 *     越界/回环/严格递增判据（见 PERF 报告 §17：那趟校验是牙齿，不能被索引绕过）。
 *
 * @return 1 = 建成；0 = 没建（保持 valid = 0，调用方走扫描）。
 */
static int32_t dir_index_build(stfs_handle_t volume, stfs_meta_context_t *ctx,
                               const stfs_subject_t *dir)
{
    dir_index_t *x = dir_idx_pick(ctx, dir);
    uint8_t *buf = ctx->obj_scratch;
    uint32_t chunk_i = 0u;
    uint32_t rows = 0u;
    uint64_t sanity_max;

    if (buf == NULL || ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return 0;                      /* 没有块缓冲 ⇒ 不建（调用方走扫描，那里会如实报错） */
    }
    if (g_dir_idx_rows_cap == 0u) {
        return 0;                      /* 容量给 0 ⇒ 一律不建（设计 §9.4 的第一条） */
    }
    /* 与 dir_chain_manifest_walk 同一条防呆上限：块数不可能超过卷的簇数。 */
    sanity_max = (uint64_t)ctx->storage.cluster_count;
    if (sanity_max == 0u) {
        sanity_max = UINT64_MAX;
    }
    /* 先作废：从这里到 valid = 1 之间，任何读者都只能看到「没有可用索引」。 */
    x->valid = 0u;
    x->count = 0u;
    x->skipped = 0u;
    x->owner = (const void *)ctx;
    x->dir = *dir;
    x->mount_seq = ctx->mount_seq;
    x->built_at = stfs_meta_ctx_i(ctx)->stats.objects_written;
    x->epoch = g_dir_idx_epoch;
    dir_idx_buckets_reset(x);

    for (;;) {
        dir_chunk_t c;
        stfs_meta_dirview_t v;
        uint32_t cur = 0u;
        stfs_meta_dirent_t e;
        int present = 0;
        stfs_status_t rc = dir_chunk_read_present(volume, dir, chunk_i, buf, &c, &present, STFS_DIR_LOAD_BUILD);

        if (rc != STFS_OK) {
            return 0;                  /* 读不到 ⇒ 不建；扫描会给出具体错误码 */
        }
        if (present == 0) {
            if (chunk_i == 0u) {
                /* 还没有对象 = 单块空目录（现场初始化）⇒ 合法的空表。 */
                x->count = 0u;
                x->valid = 1u;
                stfs_meta_ctx_i(ctx)->stats.dir_idx_builds += 1u;
                return 1;
            }
            return 0;                  /* 链中途缺块 = 真损坏 ⇒ 不建，让扫描去报 CORRUPT */
        }
        if ((uint64_t)chunk_i >= sanity_max) {
            return 0;                  /* 与 manifest 同一条防呆判据 */
        }
        rc = stfs_meta_dirview_init(&v, stfs_meta_dirhead_entries(buf), c.entry_used,
                                    c.entry_cap);
        if (rc != STFS_OK) {
            return 0;
        }
        while (stfs_meta_dirview_next(&v, &cur, &e) == STFS_OK) {
            uint32_t bytes = stfs_meta_dirent_bytes((uint32_t)e.name_len);
            uint32_t off;

            if (bytes == 0u || bytes > cur) {
                return 0;              /* 视图异常 ⇒ 不建（让扫描去报 CORRUPT） */
            }
            off = cur - bytes;         /* next 之后游标指向条目末尾 */
            if (rows >= g_dir_idx_rows_cap) {
                x->count = 0u;
                x->skipped = 1u;       /* C2：装不下就不建，不留部分索引；下次失效再试 */
                return 0;
            }
            /* D5：内存索引键用 Unicode 折叠哈希（旧落盘 e.name_hash 保持旧口径不动）。 */
            x->rows[rows].name_hash = stfs_meta_name_fold_hash_n(e.name, (uint32_t)e.name_len);
            x->rows[rows].subject_a = e.subject.a;
            x->rows[rows].chunk = chunk_i;
            x->rows[rows].slot = (uint16_t)off;
            x->rows[rows].attrs_slot = (uint16_t)((e.attrs_slot > 0xFFFFu) ? 0xFFFFu : e.attrs_slot);
            {
                uint16_t nb = (uint16_t)dir_idx_bucket_of(x->rows[rows].name_hash);

                x->next[rows] = x->bucket[nb];
                x->bucket[nb] = (uint16_t)rows;
            }
            stfs_pred_name_store_n(ctx, dir, e.name, (uint32_t)e.name_len, (uint32_t)e.subject.a,
                                   chunk_i, (uint16_t)off, x->rows[rows].attrs_slot);
            rows += 1u;
        }
        if (c.next_chunk == 0u) {
            break;                     /* 末块 */
        }
        if (c.next_chunk <= chunk_i) {
            return 0;                  /* 链指针必须严格递增（自环/回环交给扫描报 CORRUPT） */
        }
        chunk_i = c.next_chunk;
    }
    x->count = rows;
    x->valid = 1u;
    stfs_meta_ctx_i(ctx)->stats.dir_idx_builds += 1u;
    return 1;
}
/**
 * 查表（**第二条线**：(主体, 属性槽) → 块）。语义与名字那条完全同构：
 * HIT 给出块下标；ABSENT 表示"表完整且有效、但这一对不在表里" ⇒ **可以**直接答 NOT_FOUND；
 * UNKNOWN 表示"没有可用索引"⇒ 调用方走原来的全链扫描。
 *
 * 为什么同一份表能服务两条查找：表的一行本来就是"一个活条目"，同时记着它的
 * 名字哈希（名字查找的键）与 (主体 a, 属性槽)（属性查找的键）。名字查找按哈希扫描，
 * 属性查找按 (a, slot) 扫描——≤4096 行（task-8 Phase2）的内存线性扫，代价可以忽略。
 */
static int32_t dir_index_lookup_subject(stfs_handle_t volume, stfs_meta_context_t *ctx,
                                        const stfs_subject_t *dir, const stfs_subject_t *subject,
                                        uint32_t attrs_slot, uint32_t *out_chunk, uint16_t *out_slot)
{
    dir_index_t *x;
    uint32_t i;

    if (ctx == NULL || dir == NULL || subject == NULL || out_chunk == NULL || out_slot == NULL) {
        return DIR_IDX_LOOKUP_UNKNOWN;
    }
    if (g_dir_idx_on == 0 || g_dir_subj_idx_on == 0) {
        return DIR_IDX_LOOKUP_UNKNOWN;    /* C3：关掉时连计数都不动（逐字旧行为） */
    }
    x = dir_idx_pick(ctx, dir);
    if (dir_idx_same(x, ctx, dir) != 0 && x->skipped != 0u) {
        stfs_meta_ctx_i(ctx)->stats.dir_subj_misses += 1u;
        return DIR_IDX_LOOKUP_UNKNOWN;    /* 明确不建（容量不足）：别每次查找都重走一遍链 */
    }
    if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
        if (dir_index_build(volume, ctx, dir) != 1) {
            stfs_meta_ctx_i(ctx)->stats.dir_subj_misses += 1u;
            return DIR_IDX_LOOKUP_UNKNOWN;
        }
        x = dir_idx_pick(ctx, dir);
        if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
            stfs_meta_ctx_i(ctx)->stats.dir_subj_misses += 1u;
            return DIR_IDX_LOOKUP_UNKNOWN;
        }
    }
    for (i = 0u; i < x->count; i++) {
        if (x->rows[i].subject_a == subject->a &&
            (uint32_t)x->rows[i].attrs_slot == attrs_slot) {
            *out_chunk = x->rows[i].chunk;
            *out_slot = x->rows[i].slot;
            return DIR_IDX_LOOKUP_HIT;
        }
    }
    stfs_meta_ctx_i(ctx)->stats.dir_subj_misses += 1u;
    return DIR_IDX_LOOKUP_ABSENT;
}
/**
 * 查表：HIT / ABSENT / UNKNOWN 三种结论，**只有 ABSENT 才允许直接答"没有"**。
 *
 * 为什么 ABSENT 可以不经扫描：表的语义是"该目录**全部活条目**的完整快照"，
 * 由 build 从完整走链得来，并由每个改目录内容的提交点在成功后失效（见 8 个钩子）。
 * 于是"表里没有"= "盘上没有"；这条正是收益的来源（不存在的名字 0 次块读）。
 * 也正因为如此，失效点漏一个的后果是 **false NOT_FOUND**——变异负对照专门钉这一点。
 */
/**
 * 维护（不是失效）：某目录**刚成功插入一条活条目**，且它的表当前有效 ⇒ 把这一行追加上去。
 * 入参 name_hash 自 D5 起是 **Unicode 折叠哈希**（stfs_meta_name_fold_hash_n；内存索引键），
 * 不是落盘 name_hash（旧 ASCII-fold 口径）。
 *
 * 为什么需要它（这是 §7 那组读数能不能成立的关键）：若 create 一律"作废"，下一次查重
 * 就要重走整条链建表（实测 5.75 块/次创建，只比关掉索引快 1.9 倍）。追加一行则等价于
 * "重建后必然得到的那一行"（名字哈希、主体 a、块下标、块内偏移**都是已知的**）⇒ 保持不变。
 * 三条纪律：
 *   · 表本来就不存在/已失效 ⇒ **什么都不做**（绝不凭空造表，那会造出不完整的快照）；
 *   · 表有效但装不下（容量满 / 偏移超 u16）⇒ **作废**（保不了完整就退回扫描，不留部分索引）；
 *   · 只在**提交成功之后**调用（失败时盘上没变，表仍然正确）。
 */
void stfs_meta_dir_index_note_insert(stfs_meta_context_t *ctx, const stfs_subject_t *dir,
                                  uint32_t name_hash, uint32_t subject_a, uint32_t chunk,
                                  uint32_t off, uint32_t attrs_slot)
{
    dir_index_t *x;

    if (ctx == NULL || dir == NULL || g_dir_idx_on == 0) {
        return;
    }
    x = dir_idx_pick(ctx, dir);
    if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
        return;                            /* 没有可用表：不维护（下次查找会建） */
    }
    if (x->count >= g_dir_idx_rows_cap || off > 0xFFFFu) {
        stfs_meta_ctx_i(ctx)->stats.dir_idx_invalidations += 1u;
        x->valid = 0u;                     /* 保不了完整 ⇒ 作废，绝不追加半个表 */
        x->count = 0u;
        x->skipped = 0u;
        return;
    }
    x->rows[x->count].name_hash = name_hash;
    x->rows[x->count].subject_a = subject_a;
    x->rows[x->count].chunk = chunk;
    x->rows[x->count].slot = (uint16_t)off;
    x->rows[x->count].attrs_slot = (uint16_t)((attrs_slot > 0xFFFFu) ? 0xFFFFu : attrs_slot);
    {
        uint32_t nb = dir_idx_bucket_of(name_hash);

        x->next[x->count] = x->bucket[nb];
        x->bucket[nb] = (uint16_t)x->count;
    }
    x->count += 1u;
}
/**
 * 维护（删除/改名离开）：某目录**刚成功移除/墓碑化一条活条目** ⇒ 从有效表里删掉该行。
 * 双键 (subject_a, attrs_slot)：与属性查找同键（硬链接安全）。
 * 表本来无效/不匹配 ⇒ 什么都不做；表有效却找不到该行 ⇒ 整表作废（保守自愈，下次重建）。
 * 只在提交成功后调用。
 */
void stfs_meta_dir_index_note_remove(stfs_meta_context_t *ctx, const stfs_subject_t *dir,
                                     uint32_t subject_a, uint32_t attrs_slot)
{
    dir_index_t *x;
    uint32_t i;
    uint32_t slot = (attrs_slot > 0xFFFFu) ? 0xFFFFu : attrs_slot;

    if (ctx == NULL || dir == NULL || g_dir_idx_on == 0) {
        return;
    }
    x = dir_idx_pick(ctx, dir);
    if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
        return;                            /* 没有可用表：不维护 */
    }
    for (i = 0u; i < x->count; i++) {
        if (x->rows[i].subject_a == subject_a &&
            (uint32_t)x->rows[i].attrs_slot == slot) {
            uint32_t last = x->count - 1u;
            uint32_t hb = dir_idx_bucket_of(x->rows[i].name_hash);
            uint16_t *pp = &x->bucket[hb];
            uint32_t guard = 0u;

            /* 先从名字哈希桶链摘下第 i 行（链尾 NONE；步数受 count 约束）。 */
            while (*pp != (uint16_t)STFS_META_DIR_IDX_NONE && *pp != (uint16_t)i &&
                   guard <= x->count) {
                pp = &x->next[*pp];
                guard += 1u;
            }
            if (*pp != (uint16_t)i) {
                break;                     /* 桶链坏 ⇒ 走下方整表作废（下次重建） */
            }
            *pp = x->next[i];
            if (i != last) {
                uint32_t last_hash = x->rows[last].name_hash;
                uint32_t lb = dir_idx_bucket_of(last_hash);
                uint16_t *lp = &x->bucket[lb];

                guard = 0u;
                while (*lp != (uint16_t)STFS_META_DIR_IDX_NONE && *lp != (uint16_t)last &&
                       guard <= x->count) {
                    lp = &x->next[*lp];
                    guard += 1u;
                }
                if (*lp != (uint16_t)last) {
                    break;                 /* 桶链坏 ⇒ 整表作废 */
                }
                /* 摘下尾行，换到 i 位置，再按它的桶链头重新挂回。 */
                *lp = x->next[last];
                x->rows[i] = x->rows[last];
                x->next[i] = x->bucket[lb];
                x->bucket[lb] = (uint16_t)i;
            }
            x->next[last] = (uint16_t)STFS_META_DIR_IDX_NONE;
            x->count = last;
            return;
        }
    }
    stfs_meta_ctx_i(ctx)->stats.dir_idx_invalidations += 1u;
    x->valid = 0u;
    x->count = 0u;
    x->skipped = 0u;
}
static int32_t dir_index_lookup(stfs_handle_t volume, stfs_meta_context_t *ctx,
                                const stfs_subject_t *dir, const char *name,
                                uint32_t *out_chunk, uint16_t *out_slot, uint32_t *out_subject_a)
{
    dir_index_t *x;
    uint32_t h;

    if (ctx == NULL || dir == NULL || name == NULL || out_chunk == NULL || out_slot == NULL ||
        out_subject_a == NULL) {
        return DIR_IDX_LOOKUP_UNKNOWN;
    }
    if (g_dir_idx_on == 0) {
        return DIR_IDX_LOOKUP_UNKNOWN;    /* C3：关掉时连计数都不动（逐字旧行为） */
    }
    x = dir_idx_pick(ctx, dir);
    if (dir_idx_same(x, ctx, dir) != 0 && x->skipped != 0u) {
        stfs_meta_ctx_i(ctx)->stats.dir_idx_misses += 1u;
        return DIR_IDX_LOOKUP_UNKNOWN;    /* 明确不建（容量不足）：别每次查找都重走一遍链 */
    }
    if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
        if (dir_index_build(volume, ctx, dir) != 1) {
            stfs_meta_ctx_i(ctx)->stats.dir_idx_misses += 1u;
            return DIR_IDX_LOOKUP_UNKNOWN;
        }
        x = dir_idx_pick(ctx, dir);
        if (dir_idx_same(x, ctx, dir) == 0 || x->valid == 0u) {
            stfs_meta_ctx_i(ctx)->stats.dir_idx_misses += 1u;
            return DIR_IDX_LOOKUP_UNKNOWN;
        }
    }
    h = stfs_meta_name_fold_hash(name);
    {
        uint32_t b = dir_idx_bucket_of(h);
        uint16_t ri = x->bucket[b];
        uint32_t guard = 0u;

        while (ri != (uint16_t)STFS_META_DIR_IDX_NONE) {
            if ((uint32_t)ri >= x->count || guard > x->count) {
                /* 桶链坏（不应发生）：保守作废并退回全链扫描，绝不当 ABSENT。 */
                stfs_meta_ctx_i(ctx)->stats.dir_idx_invalidations += 1u;
                x->valid = 0u;
                x->count = 0u;
                x->skipped = 0u;
                return DIR_IDX_LOOKUP_UNKNOWN;
            }
            if (x->rows[ri].name_hash == h) {
                *out_chunk = x->rows[ri].chunk;
                *out_slot = x->rows[ri].slot;
                *out_subject_a = x->rows[ri].subject_a;
                return DIR_IDX_LOOKUP_HIT;
            }
            ri = x->next[ri];
            guard += 1u;
        }
    }
    stfs_meta_ctx_i(ctx)->stats.dir_idx_misses += 1u;
    return DIR_IDX_LOOKUP_ABSENT;
}
/* ---------------------------------------------------------------------------
 * 链长缓存（2026-12-02，可关）：同一份盘上状态不重复“整链校验+取长度”。
 *
 * **不是取消校验**：§17 教训——那趟走链是校验（越界/回环/严格递增 ⇒ CORRUPT），取消=静默少看。
 * 这里只是同一份状态不重复校验。
 *
 * **失效键（三条同时相等才算命中）**：
 *   · ctx->mount_seq                     —— **挂载身份**（每次 open 递增）；
 *   · ctx->stats.objects_written         —— 任何对象写都会变 ⇒ 任何改动失效；
 *   · ctx->subject_table.head.epoch      —— 主体表世代。
 * 第一条是 2026-12-02 实测补上的：只前两条时，重挂载后指针/计数会撞回同值 ⇒
 * 缓存跨挂载存活 ⇒ 改坏的链指针不再被发现（负对照红）。
 *
 * 语义边界（如实登记）：同一挂载内若盘被**外部**篡改（绕过本层写），缓存不察觉——
 * 这与“主体表只在挂载时装载一次”的既有姿态一致。负对照流程是“改坏 → **重挂载** → 再查”，
 * 走冷缓存，必须仍报 CORRUPT。
 * ------------------------------------------------------------------------- */
#define STFS_DIR_CHAIN_CACHE_SLOTS 4u
typedef struct dir_chain_cache_slot {
    const void *owner;      /* ctx 指针：防跨卷串味 */
    uint64_t    mount_seq;  /* ★挂载身份 */
    uint64_t    a;
    uint64_t    b;
    uint64_t    written_at;
    uint64_t    epoch_at;
    int32_t     count;
    int         valid;
} dir_chain_cache_slot_t;

static dir_chain_cache_slot_t g_dir_chain_cache[STFS_DIR_CHAIN_CACHE_SLOTS];
static int32_t g_dir_chain_cache_on = 1;      /* C3：0 ⇒ 逐字旧行为（每次重新校验） */

void stfs_meta_dir_chain_cache_set(int on)
{
    g_dir_chain_cache_on = (on != 0) ? 1 : 0;
    if (g_dir_chain_cache_on == 0) {
        uint32_t i;
        for (i = 0u; i < STFS_DIR_CHAIN_CACHE_SLOTS; i++) { g_dir_chain_cache[i].valid = 0; }
    }
}

static dir_chain_cache_slot_t *dir_chain_cache_pick(stfs_meta_context_t *ctx,
                                                   const stfs_subject_t *base);

/* ★2026-12-21（包内测试专用）：在 manifest walk 返回、盖章之前调用一次；
 *   test_main.c 用它重入一次 dir_create 模拟并发/重入写。产品路径不设置（NULL）。 */
typedef void (*dir_chain_manifest_postwalk_fn)(stfs_meta_context_t *ctx,
                                                const stfs_subject_t *base);
static dir_chain_manifest_postwalk_fn g_dir_chain_manifest_postwalk_hook;
void stfs_meta_dir_chain_manifest_postwalk_set_for_test(dir_chain_manifest_postwalk_fn fn)
{
    g_dir_chain_manifest_postwalk_hook = fn;
}

static int32_t dir_chain_manifest(stfs_handle_t volume, const stfs_subject_t *base,
                                  stfs_subject_t *subjects, uint32_t max, uint32_t *out_lens)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t i;
    uint64_t wmark, emark;
    int32_t count;

    /* 只有“只要长度、不要主体”的调用才走缓存（要主体的调用必须真读） */
    if (g_dir_chain_cache_on == 0 || ctx == NULL || base == NULL || subjects != NULL) {
        return dir_chain_manifest_walk(volume, base, subjects, max, out_lens);
    }
    /* ★2026-12-21（f4r 根目录尾链丢失拔源）：盖章必须用**走链前**捕获的写计数/主体表世代。
     *   旧写法在 walk 之后才读当前计数；若走链与盖章之间有并发/重入写（尤其重入建项把
     *   链从 3 块扩到 4 块并 seed 新长度），旧写法会把**走链时的旧 count 3** 用新写计数
     *   盖成有效槽 ⇒ 短 count 缓存把后续 4 号块藏掉。现在窗口内计数一变就不盖章（不覆盖
     *   重入写已 seed 的新值）；本次调用的返回值仍是走链时的快照，需要新值由 ensure_room
     *   的 tail.next_chunk 守护兜底重走。 */
    wmark = stfs_meta_ctx_i(ctx)->stats.objects_written;
    emark = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
    for (i = 0u; i < STFS_DIR_CHAIN_CACHE_SLOTS; i++) {
        const dir_chain_cache_slot_t *s = &g_dir_chain_cache[i];

        if (s->valid != 0 && s->owner == (const void *)ctx &&
            s->mount_seq == ctx->mount_seq && s->a == base->a && s->b == base->b &&
            s->written_at == wmark && s->epoch_at == emark) {
            stfs_meta_ctx_i(ctx)->stats.dir_chain_cache_hits++;
            return s->count;
        }
    }
    count = dir_chain_manifest_walk(volume, base, subjects, max, out_lens);
    /* 包内测试钩子（默认 NULL）：在 walk 返回后、盖章前重入一次写，复现走链→盖章窗口。 */
    if (g_dir_chain_manifest_postwalk_hook != NULL) {
        g_dir_chain_manifest_postwalk_hook(ctx, base);
    }
    if (count > 0) {
        dir_chain_cache_slot_t *s;

        if (stfs_meta_ctx_i(ctx)->stats.objects_written != wmark ||
            stfs_meta_ctx_i(ctx)->subject_table.head.epoch != emark) {
            return count;              /* 窗口内发生写/重入：不盖章（绝不把旧 count 盖成新） */
        }
        /* ★2026-12-03：同一目录只用**一个**槽（见 dir_chain_cache_pick 的注释）。 */
        s = dir_chain_cache_pick(ctx, base);

        /* 先置无效再填字段、最后置有效：并发读者不会看到“有效但字段是半新半旧”的槽。
         * 本层对并发的假设与 ctx 其它字段一致（调用方按既有锁约定串行调用，驱动侧即 lib_lock），
         * 这里只是把“槽自身的一致性”关掉，不新增任何并发要求。 */
        s->valid = 0;
        s->owner = (const void *)ctx;
        s->mount_seq = ctx->mount_seq;
        s->a = base->a;
        s->b = base->b;
        s->written_at = wmark;
        s->epoch_at = emark;
        s->count = count;
        s->valid = 1;
    }
    return count;
}

/* ★2026-12-02：**扩块成功后直接把缓存种上**。
 *   为什么这是安全的：链只在 stfs_meta_dir_ensure_room 里增长（dir.c 该处注释自述
 *   "链的**唯一写入点**就在这里"），增长后的长度 = 旧长 + 1 是确定的；提交已完成，
 *   objects_written / epoch 都已变成提交后的值 ⇒ 种进去的条目与"刚重新校验一遍"的结果等价。
 *   缩小/其它改动仍然是**任何对象写**（objects_written 变）⇒ 自动失效、下次重新校验，
 *   不需要新增任何失效点。 */
static void dir_chain_cache_seed(stfs_meta_context_t *ctx, const stfs_subject_t *base,
                                uint32_t new_count)
{
    dir_chain_cache_slot_t *s;

    if (g_dir_chain_cache_on == 0 || ctx == NULL || base == NULL || new_count == 0u) {
        return;
    }
    s = dir_chain_cache_pick(ctx, base);
    s->valid = 0;
    s->owner = (const void *)ctx;
    s->mount_seq = ctx->mount_seq;
    s->a = base->a;
    s->b = base->b;
    s->written_at = stfs_meta_ctx_i(ctx)->stats.objects_written;
    s->epoch_at = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
    s->count = (int32_t)new_count;
    s->valid = 1;
}
/* ★2026-12-03：**同一目录只保留一份缓存条目**。
 *   原来每次写入都轮转一个新槽 ⇒ 同一目录可能同时存在新旧两份（长度不同）；
 *   "结转"若取到旧的那份就会把过期长度盖回去（实测：第 66 个文件写入报 -40）。
 *   这里先找同键槽（owner + 挂载身份 + a + b），找到就覆写它；找不到才轮转。 */
static dir_chain_cache_slot_t *dir_chain_cache_pick(stfs_meta_context_t *ctx,
                                                   const stfs_subject_t *base)
{
    static uint32_t rr = 0u;
    uint32_t i;

    for (i = 0u; i < STFS_DIR_CHAIN_CACHE_SLOTS; i++) {
        dir_chain_cache_slot_t *s = &g_dir_chain_cache[i];

        if (s->valid != 0 && s->owner == (const void *)ctx &&
            s->mount_seq == ctx->mount_seq && s->a == base->a && s->b == base->b) {
            return s;
        }
    }
    for (i = 0u; i < STFS_DIR_CHAIN_CACHE_SLOTS; i++) {
        if (g_dir_chain_cache[i].valid == 0) {
            return &g_dir_chain_cache[i];
        }
    }
    {
        dir_chain_cache_slot_t *s = &g_dir_chain_cache[rr % STFS_DIR_CHAIN_CACHE_SLOTS];
        rr++;
        return s;
    }
}
/* ★2026-12-03：**结转**（carry）——链长没变、只是别的对象被写了时，把已校验的长度按当前
 *   objects_written / epoch 重新登记，省掉"条目写提交后又重新走一遍整链"。
 *
 *   为什么安全：目录链长**只**在 ensure_room 追加块时变化（那里会种新长度）、或在释放路径变短
 *   （那里会让 objects_written 变化 ⇒ 缓存失效 ⇒ 重新校验）。条目写入本身**不改变链长**，
 *   所以"把同一长度重新盖章"等价于重新校验的结果。
 *   若槽里没有该目录的有效条目（缓存关/未命中），本函数什么都不做 —— 绝不再造一个长度。 */
void stfs_meta_dir_chain_cache_carry(stfs_meta_context_t *ctx, const stfs_subject_t *base)
{
    if (g_dir_chain_cache_on == 0 || ctx == NULL || base == NULL) {
        return;
    }
    {
        dir_chain_cache_slot_t *s = dir_chain_cache_pick(ctx, base);

        if (s->valid == 0) {
            return;                 /* 没有已校验过的长度可用 ⇒ 什么都不做（不凭空造长度） */
        }
        s->written_at = stfs_meta_ctx_i(ctx)->stats.objects_written;
        s->epoch_at = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
    }
}
/** ★2026-12-21（f4r 根目录尾链丢失回归用；**包内测试专用**，不进公开头）：
 *  把某目录的链长缓存槽强制成 count 并盖当前 written_at/epoch —— 模拟「缓存长度比真实链短」
 *  （f4r 现场：ensure_room 据此把非末块误当末块扩块，重写 next/覆盖后块 ⇒ 尾链整段不可达）。
 *  只给 test_main.c 的负对照/正向用例造确定输入；产品路径不调用。 */
void stfs_meta_dir_chain_cache_force_for_test(stfs_meta_context_t *ctx,
                                              const stfs_subject_t *base, int32_t count)
{
    dir_chain_cache_slot_t *s;

    if (g_dir_chain_cache_on == 0 || ctx == NULL || base == NULL || count <= 0) { return; }
    s = dir_chain_cache_pick(ctx, base);
    s->valid = 0;
    s->owner = (const void *)ctx;
    s->mount_seq = ctx->mount_seq;
    s->a = base->a;
    s->b = base->b;
    s->written_at = stfs_meta_ctx_i(ctx)->stats.objects_written;
    s->epoch_at = stfs_meta_ctx_i(ctx)->subject_table.head.epoch;
    s->count = count;
    s->valid = 1;
}

/** 与 dir_chunk_load 同一度量，但**不**把「对象不存在」当成「空目录」（不初始化、不假装末块）。
 *
 *  索引建表必须用这一版：dir_chunk_load 对 NOT_FOUND 的处理是「现场初始化一块空目录」
 *  （那是**建目录**路径需要的语义），而建表时链中途缺块 = **真损坏**，必须让扫描去报
 *  CORRUPT。用 dir_chunk_load 会把越界的链指针当成「末块」⇒ 索引建成功、命中块 0 直接
 *  返回 ⇒ 把坏链藏起来（capacity 用例「链指针越界 ⇒ CORRUPT」当场变红，2026-12-03 实测）。
 */
static stfs_status_t dir_chunk_read_present(stfs_handle_t volume, const stfs_subject_t *base,
                                            uint32_t index, uint8_t *buf, dir_chunk_t *c,
                                            int *out_present, uint32_t site)
{
    stfs_meta_dir_head_t dh;
    uint32_t got = 0u;
    stfs_gen_t gen = 0u;
    stfs_status_t rc;

    *out_present = 0;
    memset(c, 0, sizeof(*c));
    c->subject = dir_chunk_subject(base, index);
    c->payload_len = 0u;
    if (stfs_meta_ctx_of(volume) != NULL &&
        stfs_pred_dir_lookup(stfs_meta_ctx_of(volume), &c->subject, buf, c) != 0) {
        *out_present = 1;
        return STFS_OK;
    }
    if (stfs_meta_ctx_of(volume) != NULL) {
        stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->stats.dir_chunk_loads++;
        stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->stats.dir_chunk_loads_by_site[
            (site < STFS_META_DIR_LOAD_SITES) ? site : (uint32_t)STFS_DIR_LOAD_OTHER]++;
    }
    rc = stfs_meta_subject_read_core(volume, &c->subject, buf, STFS_META_DIR_CAP_BYTES, &got, &gen);
    if (rc == STFS_ERR_NOT_FOUND || rc == STFS_ERR_SUBJECT_UNKNOWN || got == 0u) {
        return STFS_OK;                    /* 缺失：present = 0，由调用方判「链断/空目录」 */
    }
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(buf, got, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    c->payload_len = got;
    c->entry_used = dh.entry_bytes;
    c->entry_cap = dh.entry_cap;
    c->attrs_off = dh.attrs_off;
    c->attrs_cap = dh.attrs_cap;
    c->next_chunk = dh.reserved0;
    *out_present = 1;
    if (stfs_meta_ctx_of(volume) != NULL) {
        stfs_pred_dir_store(stfs_meta_ctx_of(volume), &c->subject, buf, c->payload_len, c);
    }
    return STFS_OK;
}
/* 2026-12-21：目录载荷头 version（偏移 4）→ 属性槽步长（152/256；坏头 0）。 */
static uint32_t dir_payload_stride(const uint8_t *payload)
{
    uint32_t ver;
    if (payload == NULL) { return 0u; }
    ver = (uint32_t)payload[4] | ((uint32_t)payload[5] << 8) |
          ((uint32_t)payload[6] << 16) | ((uint32_t)payload[7] << 24);
    return stfs_meta_attr_stride_for_version(ver);
}

/** 加载块 index 到 buf 并填 c（buf 容量 ≥ STFS_META_DIR_CAP_BYTES）。 */
static stfs_status_t dir_chunk_load(stfs_handle_t volume, const stfs_subject_t *base,
                                    uint32_t index, uint8_t *buf, dir_chunk_t *c,
                                    uint32_t site)
{
    stfs_meta_dir_head_t dh;
    uint32_t got = 0u;
    uint32_t was_present = 0u;
    stfs_gen_t gen = 0u;
    stfs_status_t rc;

    {
        stfs_meta_context_t *dc_ = stfs_meta_ctx_of(volume);
        if (dc_ != NULL) {
            stfs_meta_ctx_i(dc_)->stats.dir_chunk_loads++;
            /* 分桶：越界一律落 OTHER（新调用点忘了给桶会显式露出来，而不是悄悄并进总数）。 */
            if (site < STFS_META_DIR_LOAD_SITES) {
                stfs_meta_ctx_i(dc_)->stats.dir_chunk_loads_by_site[site]++;
            } else {
                stfs_meta_ctx_i(dc_)->stats.dir_chunk_loads_by_site[STFS_DIR_LOAD_OTHER]++;
            }
        }
    }
    memset(c, 0, sizeof(*c));
    c->subject = dir_chunk_subject(base, index);
    if (stfs_meta_ctx_of(volume) != NULL &&
        stfs_pred_dir_lookup(stfs_meta_ctx_of(volume), &c->subject, buf, c) != 0) {
        return STFS_OK;
    }
    rc = stfs_meta_subject_read_core(volume, &c->subject, buf, STFS_META_DIR_CAP_BYTES,
                                &got, &gen);
    if (rc == STFS_ERR_NOT_FOUND || rc == STFS_ERR_SUBJECT_UNKNOWN || got == 0u) {
        /*
         * 目录还没有对象：现场初始化一块**空目录**。容量取"能放多大放多大"。
         * 注意：**旧目录仍按旧尺寸读**（`got` 来自盘上对象的自述长度），
         * 因此既有镜像与既有用例（读回长度 == STFS_META_DIR_INIT_BYTES）保持不变。
         */
        uint32_t attrs_cap = STFS_META_DIR_ATTRS_PER_CLUSTER * STFS_META_ATTR_REC_BYTES;
        if (stfs_meta_dirhead_init(buf, STFS_META_DIR_CAP_BYTES, attrs_cap) == 0u) {
            return STFS_ERR_NO_SPACE;
        }
        got = STFS_META_DIR_CAP_BYTES;
    } else if (rc != STFS_OK) {
        return rc;
    } else {
        was_present = 1u;
    }
    rc = stfs_meta_dirhead_validate(buf, got, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    c->payload_len = got;
    c->entry_used = dh.entry_bytes;
    c->entry_cap = dh.entry_cap;
    c->attrs_off = dh.attrs_off;
    c->attrs_cap = dh.attrs_cap;
    c->next_chunk = dh.reserved0;
    if (was_present != 0u && stfs_meta_ctx_of(volume) != NULL) {
        stfs_pred_dir_store(stfs_meta_ctx_of(volume), &c->subject, buf, c->payload_len, c);
    }
    return STFS_OK;
}

/* ===== ★2026-12-21（oldtix3 残③④）：卷根目录属性（落点 = 根目录块 0 属性区一个槽；块头 flags 记槽号） ===== */

/** 无记录时的根属性：根目录与卷同生 ⇒ 三时间 = 总账 created_ns（盘上真值；不再恒 0）。 */
static void dir_root_attr_default(stfs_meta_context_t *ctx, stfs_meta_attr_v2_t *out)
{
    stfs_file_attrs_t v1;
    int64_t t = (int64_t)ctx->ledger.created_ns;

    memset(&v1, 0, sizeof(v1));
    v1.struct_size = STFS_META_ATTR_REC_BYTES;
    v1.class_ = (uint32_t)STFS_META_ATTR_CLASS_DIR;
    v1.subject.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    v1.link_count = 1u;
    v1.ntfs_attrs = (uint32_t)STFS_META_WIN_ATTR_DIRECTORY;
    v1.created_ns = t;
    v1.modified_ns = t;
    v1.accessed_ns = t;
    (void)stfs_meta_attr_v2_from_v1(&v1, out);
}

/* 内部无 guard 实现体（写路径内部也可调用）；公共入口 stfs_meta_root_attr_get 包 guard。 */
stfs_status_t stfs_meta_root_attr_get_core(stfs_handle_t volume, stfs_meta_attr_v2_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t rsubj;
    dir_chunk_t c;
    stfs_meta_dir_head_t dh;
    uint8_t *buf;
    uint32_t flags, stride, slot;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    rsubj = dir_root_subject();
    buf = ctx->obj_scratch;
    rc = dir_chunk_load(volume, &rsubj, 0u, buf, &c, STFS_DIR_LOAD_OTHER);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_dirhead_validate(buf, c.payload_len, &dh);
    if (rc != STFS_OK) { return rc; }
    flags = stfs_meta_dirhead_flags(buf);
    if ((flags & STFS_META_DIR_FLAG_ROOT_ATTR) == 0u) {
        dir_root_attr_default(ctx, out);
        return STFS_OK;
    }
    slot = flags & STFS_META_DIR_FLAG_ROOT_SLOT_MASK;
    stride = stfs_meta_attr_stride_for_version(dh.version);
    if (stride == 0u || slot >= dh.attrs_cap / stride) {
        return STFS_ERR_CORRUPT;
    }
    return stfs_meta_attrs_area_get_v2(buf + dh.attrs_off, dh.attrs_cap, stride, slot,
                                       NULL, out);
}

/* 公共读入口（W1B）：有挂起提交组时先 retire 再服务读。 */
stfs_status_t stfs_meta_root_attr_get(stfs_handle_t volume, stfs_meta_attr_v2_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rrc;

    if (ctx == NULL || ctx->obj_scratch == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rrc = stfs_meta_read_retire_ctx(ctx);
    if (rrc != STFS_OK) { return rrc; }
    return stfs_meta_root_attr_get_core(volume, out);
}

stfs_status_t stfs_meta_root_attr_set(stfs_handle_t volume, const stfs_meta_attr_v2_t *attr)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t rsubj;
    dir_chunk_t c;
    stfs_meta_dir_head_t dh;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint32_t flags, stride, slot = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL || attr == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_attr_v2_validate(attr);
    if (rc != STFS_OK) { return rc; }
    if (attr->v1.struct_size != STFS_META_ATTR_REC_BYTES ||
        attr->v1.subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
        attr->v1.subject.a != 0u || attr->v1.subject.b != 0u ||
        attr->v1.class_ != (uint32_t)STFS_META_ATTR_CLASS_DIR) {
        return STFS_ERR_INVALID_ARG;       /* 根属性记录只描述卷根主体 */
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    if (ctx->tables_present == 0u) { return STFS_ERR_RECOVERY_REQUIRED; }
    rsubj = dir_root_subject();
    buf = ctx->obj_scratch;
    rc = dir_chunk_load(volume, &rsubj, 0u, buf, &c, STFS_DIR_LOAD_OTHER);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_dirhead_validate(buf, c.payload_len, &dh);
    if (rc != STFS_OK) { return rc; }
    stride = stfs_meta_attr_stride_for_version(dh.version);
    if (stride == 0u) { return STFS_ERR_CORRUPT; }
    if (stride == STFS_META_ATTR_REC_BYTES) {
        stfs_meta_attr_v2_t chk;
        const uint8_t *pa = (const uint8_t *)attr;
        const uint8_t *pb = (const uint8_t *)&chk;
        uint32_t bi;
        int diff = 0;

        rc = stfs_meta_attr_v2_from_v1(&attr->v1, &chk);
        if (rc != STFS_OK) { return rc; }
        for (bi = 0u; bi < (uint32_t)sizeof(chk); bi++) {
            if (pa[bi] != pb[bi]) { diff = 1; break; }
        }
        if (diff != 0) {
            return STFS_ERR_NOT_SUPPORTED;     /* v1 块只存 v1 字段；v2 扩展如实拒 */
        }
    }
    flags = stfs_meta_dirhead_flags(buf);
    if ((flags & STFS_META_DIR_FLAG_ROOT_ATTR) != 0u) {
        slot = flags & STFS_META_DIR_FLAG_ROOT_SLOT_MASK;
        if (slot >= dh.attrs_cap / stride) { return STFS_ERR_CORRUPT; }
    } else {
        rc = stfs_meta_attrs_area_alloc_any(buf + dh.attrs_off, dh.attrs_cap, stride, &slot);
        if (rc == STFS_ERR_NO_SPACE) {
            /* ★2026-12-21（oldtix4，final3 实机 SetFileTime 根 → ERROR_DISK_FULL）：根块 0 的 4 个属性槽
             *   被根子项占满。把条目区富余（entry_cap - entry_bytes）划一槽给属性区：
             *   v1 块先就地升 v2（仍 4 槽，之后才能继续加槽），再把 attrs 区下移一步长、
             *   entry_cap 缩一步长；付不出（无富余 / 升级容量不足）⇒ 如实 NO_SPACE。 */
            if (dh.version == 1u) {
                stfs_meta_dir_head_t nh;
                rc = stfs_meta_dirhead_upgrade_v2(buf, c.payload_len, buf, c.payload_len, &nh);
                if (rc != STFS_OK) { return rc; }
                dh = nh;
                stride = stfs_meta_attr_stride_for_version(dh.version);
                rc = stfs_meta_attrs_area_alloc_any(buf + dh.attrs_off, dh.attrs_cap, stride, &slot);
            }
            if (rc == STFS_ERR_NO_SPACE) {
                uint32_t necap, nacap, old_off, bi;
                if (dh.entry_cap < dh.entry_bytes + stride) { return STFS_ERR_NO_SPACE; }
                necap = dh.entry_cap - stride;
                nacap = dh.attrs_cap + stride;
                old_off = dh.attrs_off;
                for (bi = 0u; bi < dh.attrs_cap; bi++) {
                    buf[old_off - stride + bi] = buf[old_off + bi];
                }
                for (bi = 0u; bi < stride; bi++) {
                    buf[old_off + dh.attrs_cap - stride + bi] = 0u;
                }
                stfs_meta_dirhead_relayout(buf, necap, nacap);
                dh.entry_cap = necap;
                dh.attrs_off = old_off - stride;
                dh.attrs_cap = nacap;
                rc = stfs_meta_attrs_area_alloc_any(buf + dh.attrs_off, dh.attrs_cap, stride, &slot);
            }
        }
        if (rc != STFS_OK) { return rc; }
    }
    if (stride == STFS_META_ATTR_REC_V2_BYTES) {
        rc = stfs_meta_attrs_area_put_v2(buf + dh.attrs_off, dh.attrs_cap, stride, slot, attr);
    } else {
        rc = stfs_meta_attrs_area_put_v1_any(buf + dh.attrs_off, dh.attrs_cap, stride, slot,
                                             &attr->v1);
    }
    if (rc != STFS_OK) { return rc; }
    flags = (flags & ~STFS_META_DIR_FLAG_ROOT_SLOT_MASK) | STFS_META_DIR_FLAG_ROOT_ATTR |
            (slot & STFS_META_DIR_FLAG_ROOT_SLOT_MASK);
    stfs_meta_dirhead_set_flags(buf, flags);
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &c.subject, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)c.subject.a, 0u, 0u, buf, c.payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    return STFS_OK;
}

/** 在一块里按名字找条目（折叠比较，跳过墓碑）。 */
static stfs_status_t dir_chunk_find(const uint8_t *buf, const dir_chunk_t *c, const char *name,
                                    stfs_meta_dirent_t *out, uint32_t *out_off)
{
    stfs_meta_dirview_t v;
    stfs_status_t rc = stfs_meta_dirview_init(&v, stfs_meta_dirhead_entries((uint8_t *)buf),
                                              c->entry_used, c->entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    return stfs_meta_dirview_find(&v, name, out, out_off);
}

/** 跨整条链按名字查找（**原路扫描** = 索引不可用时的唯一退路，也是判据的基准）。
 *  命中块下标由 out_chunk 带出；条目本身由 out 带出，名字指针指向 buf（借用）。
 */
static stfs_status_t dir_chain_find_scan(stfs_handle_t volume, const stfs_subject_t *base,
                                         const char *name, uint8_t *buf, stfs_meta_dirent_t *out,
                                         uint32_t *out_chunk, uint32_t *out_payload_len,
                                         stfs_subject_t *out_cs)
{
    int32_t count = dir_chain_manifest(volume, base, NULL, 0u, NULL);
    uint32_t i;

    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    for (i = 0u; i < (uint32_t)count; i++) {
        dir_chunk_t c;
        stfs_status_t rc = dir_chunk_load(volume, base, i, buf, &c, STFS_DIR_LOAD_NAME_SCAN);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = dir_chunk_find(buf, &c, name, out, NULL);
        if (rc == STFS_OK) {
            if (out_chunk != NULL) {
                *out_chunk = i;
            }
            /* 命中块此刻就在 buf 里 ⇒ 顺手把关它的长度与主体带出去，
             * 调用方不必再 load 一次同一块（见 stfs_meta_dir_find_entry_loaded）。 */
            if (out_payload_len != NULL) { *out_payload_len = c.payload_len; }
            if (out_cs != NULL) { *out_cs = c.subject; }
            return STFS_OK;
        }
        if (rc != STFS_ERR_NOT_FOUND) {
            return rc;                       /* CORRUPT 等照原样上报 */
        }
    }
    return STFS_ERR_NOT_FOUND;
}

#ifdef STFS_DIR_IDX_SHADOW
#include <stdio.h>

/**
 * 影子对照（**只在 -DSTFS_DIR_IDX_SHADOW 的测试构建里编译**，不进发布构建）：
 * 同一个问题再用全链扫描算一遍，结论必须与索引路径一致；不一致就记一次 +
 * 打印 (name, idx_kind, idx_chunk, idx_slot, scan_chunk)，把"索引在撒谎"变成可判读的事实。
 *
 * 为什么值得让成本翻倍：索引的错误只会在"某个失效点漏了"时出现，而那种错误是
 * **false NOT_FOUND**（文件明明建好了却查不到），不打断点根本看不出。影子对照把
 * 这条从"希望没漏"变成"一次运行就知道"。
 */
static void dir_index_shadow_check(stfs_handle_t volume, const stfs_subject_t *base,
                                   const char *name, uint8_t *buf, int32_t idx_kind,
                                   uint32_t idx_chunk, uint32_t idx_slot,
                                   uint32_t idx_subject_a, uint32_t idx_attrs_slot)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_dirent_t se;
    uint32_t scan_chunk = 0u;
    stfs_status_t src;

    if (ctx == NULL) {
        return;
    }
    memset(&se, 0, sizeof(se));
    src = dir_chain_find_scan(volume, base, name, buf, &se, &scan_chunk, NULL, NULL);
    stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_checks += 1u;
    if (idx_kind == DIR_IDX_LOOKUP_ABSENT) {
        if (src != STFS_ERR_NOT_FOUND) {
            stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_bad += 1u;
            (void)fprintf(stderr,
                          "[DIR-IDX-SHADOW] 索引说没有、扫描却有：name=%s scan_rc=%d chunk=%u\n",
                          name, (int)src, (unsigned)scan_chunk);
        }
        return;
    }
    if (src != STFS_OK || scan_chunk != idx_chunk || se.subject.a != idx_subject_a ||
        se.attrs_slot != idx_attrs_slot) {
        stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_bad += 1u;
        (void)fprintf(stderr,
                      "[DIR-IDX-SHADOW] 结论不一致：name=%s scan_rc=%d scan_chunk=%u "
                      "idx_chunk=%u idx_slot=%u scan_a=%llu idx_a=%llu\n",
                      name, (int)src, (unsigned)scan_chunk, (unsigned)idx_chunk,
                      (unsigned)idx_slot, (unsigned long long)se.subject.a,
                      (unsigned long long)idx_subject_a);
    }
}
#endif

/** 跨整条链按名字查找：**先问索引，命中只读一块**；索引不可用/不符时退回原路扫描。 */
static stfs_status_t dir_chain_find(stfs_handle_t volume, const stfs_subject_t *base,
                                    const char *name, uint8_t *buf, stfs_meta_dirent_t *out,
                                    uint32_t *out_chunk, uint32_t *out_payload_len,
                                    stfs_subject_t *out_cs)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint32_t idx_chunk = 0u;
    uint16_t idx_slot = 0u;
    uint32_t idx_a = 0u;

    /* task-10 P5：path-target 仅作推测起点；命中后仍走块加载 + 同一条交叉校验，失败回退原路径。 */
    if (ctx != NULL && stfs_pred_sub_on(ctx, STFS_PRED_BIT_NAME) != 0) {
        uint32_t n_chunk = 0u, n_a = 0u;
        uint16_t n_slot = 0u, n_attrs = 0u;

        if (stfs_pred_name_lookup(ctx, base, name, &n_chunk, &n_slot, &n_a, &n_attrs) != 0) {
            dir_chunk_t nc;
            stfs_status_t nrc = dir_chunk_load(volume, base, n_chunk, buf, &nc, STFS_DIR_LOAD_NAME_HIT);
            uint32_t ok = 0u;

            if (nrc == STFS_OK) {
                uint32_t entries_off = (uint32_t)(stfs_meta_dirhead_entries(buf) - buf);
                if ((uint32_t)n_slot + STFS_META_DIRENT_HEAD_BYTES <= nc.entry_used) {
                    stfs_meta_dirent_t pe;
                    memset(&pe, 0, sizeof(pe));
                    if (stfs_meta_dirent_decode(buf + entries_off + (uint32_t)n_slot,
                                                nc.entry_used - (uint32_t)n_slot,
                                                &pe) == STFS_OK &&
                        pe.name_len != 0u && pe.subject.a == n_a &&
                        stfs_meta_name_fold_eq_n(pe.name, (uint32_t)pe.name_len, name,
                                                 dir_strlen(name, STFS_META_MAX_NAME_BYTES)) == 1u) {
                        ok = 1u;
                    }
                }
            }
            if (ok != 0u) {
                uint32_t noff = 0u;
                nrc = dir_chunk_find(buf, &nc, name, out, &noff);
                if (nrc == STFS_OK) {
                    if (out_chunk != NULL) { *out_chunk = n_chunk; }
                    if (out_payload_len != NULL) { *out_payload_len = nc.payload_len; }
                    if (out_cs != NULL) { *out_cs = nc.subject; }
                    stfs_pred_name_store(ctx, base, name, out->subject.a, n_chunk,
                                         (uint16_t)noff, out->attrs_slot);
                    return STFS_OK;
                }
            }
            stfs_meta_ctx_i(ctx)->pred.n_name_bad += 1u;
            stfs_meta_dbg_name_bad_n += 1ull;
            stfs_pred_name_invalidate(ctx, base);
        }
    }

    if (ctx != NULL && g_dir_idx_on != 0) {
        int32_t lk = dir_index_lookup(volume, ctx, base, name, &idx_chunk, &idx_slot, &idx_a);

        if (lk == DIR_IDX_LOOKUP_ABSENT) {
            /* 表是完整快照 ⇒ "表里没有"就是"盘上没有"：0 次块读直接答 NOT_FOUND。
             * 这条是本索引的收益来源，也是变异负对照要钉的判据（失效漏一个就变 false NOT_FOUND）。 */
#ifdef STFS_DIR_IDX_SHADOW
            dir_index_shadow_check(volume, base, name, buf, lk, idx_chunk, idx_slot, idx_a, 0u);
#endif
            return STFS_ERR_NOT_FOUND;
        }
        if (lk == DIR_IDX_LOOKUP_HIT) {
            dir_chunk_t c;
            stfs_status_t rc = dir_chunk_load(volume, base, idx_chunk, buf, &c, STFS_DIR_LOAD_NAME_HIT);

            if (rc == STFS_OK) {
                /* §4.1 交叉校验：索引行必须仍然指着"同一条条目"。不符 ⇒ 绝不用它的结果。 */
                uint32_t ok = 0u;
                uint32_t entries_off =
                    (uint32_t)(stfs_meta_dirhead_entries(buf) - buf);
                if ((uint32_t)idx_slot + STFS_META_DIRENT_HEAD_BYTES <= c.entry_used) {
                    stfs_meta_dirent_t pe;
                    memset(&pe, 0, sizeof(pe));
                    if (stfs_meta_dirent_decode(buf + entries_off + (uint32_t)idx_slot,
                                                c.entry_used - (uint32_t)idx_slot,
                                                &pe) == STFS_OK &&
                        pe.name_len != 0u && pe.subject.a == idx_a &&
                        stfs_meta_name_fold_eq_n(pe.name, (uint32_t)pe.name_len, name,
                                                 dir_strlen(name, STFS_META_MAX_NAME_BYTES)) == 1u) {
                        ok = 1u;
                    }
                }
                if (ok != 0u) {
                    rc = dir_chunk_find(buf, &c, name, out, NULL);
                    if (rc == STFS_OK) {
                        stfs_meta_ctx_i(ctx)->stats.dir_idx_hits += 1u;
                        if (out_chunk != NULL) { *out_chunk = idx_chunk; }
                        if (out_payload_len != NULL) { *out_payload_len = c.payload_len; }
                        if (out_cs != NULL) { *out_cs = c.subject; }
                        stfs_pred_name_store(ctx, base, name, out->subject.a, idx_chunk,
                                             (uint16_t)idx_slot, out->attrs_slot);
#ifdef STFS_DIR_IDX_SHADOW
                        dir_index_shadow_check(volume, base, name, buf, DIR_IDX_LOOKUP_HIT,
                                               idx_chunk, idx_slot, out->subject.a,
                                               out->attrs_slot);
#endif
                        return STFS_OK;
                    }
                }
            }
            /* 命中但不符/块读失败 ⇒ 记 mismatch + 自愈（作废该目录索引）+ 退回扫描。
             * 绝不把索引的结论当答案——那正是"静默错误"的入口（设计 §4.1）。 */
            stfs_meta_ctx_i(ctx)->stats.dir_idx_mismatch += 1u;
            stfs_meta_dir_index_invalidate(ctx, base);
        }
    }
    return dir_chain_find_scan(volume, base, name, buf, out, out_chunk, out_payload_len, out_cs);
}

/** 包内公开版：全链按名字查条目（`buf` 需 ≥ STFS_META_DIR_CAP_BYTES）。 */
stfs_status_t stfs_meta_dir_find_entry(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                       const char *name, stfs_meta_dirent_t *out,
                                       uint32_t *out_chunk, uint8_t *buf)
{
    if (out == NULL || name == NULL || buf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return dir_chain_find(volume, dsubj, name, buf, out, out_chunk, NULL, NULL);
}

/** 一次走链同时完成「按名定位条目」+「带回命中块的头/主体/长度」（省一次重复读）。 */
stfs_status_t stfs_meta_dir_find_entry_loaded(stfs_handle_t volume,
                                              const stfs_subject_t *dsubj, const char *name,
                                              stfs_meta_dirent_t *out, uint32_t *out_chunk,
                                              uint8_t *buf, stfs_meta_dir_head_t *dh,
                                              stfs_subject_t *out_chunk_subject,
                                              uint32_t *out_got)
{
    uint32_t plen = 0u;
    stfs_status_t rc;

    if (out == NULL || name == NULL || buf == NULL || dh == NULL || out_got == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    memset(dh, 0, sizeof(*dh));
    *out_got = 0u;
    rc = dir_chain_find(volume, dsubj, name, buf, out, out_chunk, &plen, out_chunk_subject);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(buf, plen, dh);
    if (rc != STFS_OK) {
        return rc;
    }
    *out_got = plen;
    return STFS_OK;
}

/**
 * 按 (主体, 属性槽) 定位条目所在的**块下标**。
 *
 * 为什么必须两个键：属性记录存在目录块的属性区里，槽号只在**一块内**唯一；
 * 硬链接会让同一主体在多个块里各有一条记录。只按主体找会读错记录；
 * 只按末块找（旧做法）在块链下会读到别的块的空槽。
 *
 * ★2026-12-03（第二条查找线）：先问内存索引（(主体 a, 属性槽) → 块），命中只读 1 块；
 *   表完整且没有这一对 ⇒ 直接 NOT_FOUND（0 次块读）；索引不可用/不符 ⇒ 退回全链扫描。
 */

/** 在一块里按 (主体, 属性槽) 找条目：命中 ⇒ 按全链扫描的同一口径补 dh/块主体/长度。 */
static stfs_status_t dir_chunk_find_subject(const uint8_t *buf, const dir_chunk_t *c,
                                            const stfs_subject_t *subject, uint32_t attrs_slot,
                                            stfs_meta_dir_head_t *dh,
                                            stfs_subject_t *out_cs, uint32_t *out_got)
{
    stfs_meta_dirview_t v;
    uint32_t cur = 0u;
    stfs_meta_dirent_t e;
    stfs_status_t rc = stfs_meta_dirview_init(&v, stfs_meta_dirhead_entries((uint8_t *)buf),
                                              c->entry_used, c->entry_cap);

    if (rc != STFS_OK) {
        return rc;
    }
    while (stfs_meta_dirview_next(&v, &cur, &e) == STFS_OK) {
        if (e.subject.kind == subject->kind && e.subject.a == subject->a &&
            e.subject.b == subject->b && e.attrs_slot == attrs_slot) {
            if (dh != NULL) {
                rc = stfs_meta_dirhead_validate((uint8_t *)buf, c->payload_len, dh);
                if (rc != STFS_OK) {
                    return rc;
                }
            }
            if (out_cs != NULL) {
                *out_cs = c->subject;
            }
            if (out_got != NULL) {
                *out_got = c->payload_len;
            }
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/** 全链扫描版（索引不可用时的唯一退路，也是影子对照的基准）。 */
static stfs_status_t dir_chain_find_subject_scan(stfs_handle_t volume,
                                                 const stfs_subject_t *base,
                                                 const stfs_subject_t *subject,
                                                 uint32_t attrs_slot, uint8_t *buf,
                                                 uint32_t *out_chunk,
                                                 stfs_meta_dir_head_t *dh,
                                                 stfs_subject_t *out_cs, uint32_t *out_got)
{
    int32_t count = dir_chain_manifest(volume, base, NULL, 0u, NULL);
    uint32_t i;

    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    for (i = 0u; i < (uint32_t)count; i++) {
        dir_chunk_t c;
        stfs_status_t rc = dir_chunk_load(volume, base, i, buf, &c, STFS_DIR_LOAD_SUBJ_SCAN);

        if (rc != STFS_OK) {
            return rc;
        }
        rc = dir_chunk_find_subject(buf, &c, subject, attrs_slot, dh, out_cs, out_got);
        if (rc == STFS_OK) {
            *out_chunk = i;
            return STFS_OK;
        }
        if (rc != STFS_ERR_NOT_FOUND) {
            return rc;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

#ifdef STFS_DIR_IDX_SHADOW
/** 影子对照（(主体,属性槽) 那条）：索引的结论必须与全链扫描一致。 */
static void dir_index_shadow_check_subject(stfs_handle_t volume, const stfs_subject_t *base,
                                           const stfs_subject_t *subject, uint32_t attrs_slot,
                                           uint8_t *buf, int32_t idx_kind, uint32_t idx_chunk)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_dirent_t se;
    uint32_t scan_chunk = 0u;
    stfs_status_t src;

    if (ctx == NULL) {
        return;
    }
    memset(&se, 0, sizeof(se));
    /* 出参已经拷到调用方的标量/结构里，所以这里可以放心复用 buf。 */
    src = dir_chain_find_subject_scan(volume, base, subject, attrs_slot, buf, &scan_chunk,
                                      NULL, NULL, NULL);
    stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_checks += 1u;
    if (idx_kind == DIR_IDX_LOOKUP_ABSENT) {
        if (src != STFS_ERR_NOT_FOUND) {
            stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_bad += 1u;
            (void)fprintf(stderr,
                          "[DIR-IDX-SHADOW] (主体,槽) 索引说没有、扫描却有：a=%llu slot=%u rc=%d\n",
                          (unsigned long long)subject->a, (unsigned)attrs_slot, (int)src);
        }
        return;
    }
    if (src != STFS_OK || scan_chunk != idx_chunk) {
        stfs_meta_ctx_i(ctx)->stats.dir_idx_shadow_bad += 1u;
        (void)fprintf(stderr,
                      "[DIR-IDX-SHADOW] (主体,槽) 结论不一致：a=%llu slot=%u scan_rc=%d "
                      "scan_chunk=%u idx_chunk=%u\n",
                      (unsigned long long)subject->a, (unsigned)attrs_slot, (int)src,
                      (unsigned)scan_chunk, (unsigned)idx_chunk);
    }
}
#endif

stfs_status_t stfs_meta_dir_find_chunk_loaded(stfs_handle_t volume,
                                              const stfs_subject_t *dsubj,
                                              const stfs_subject_t *subject,
                                              uint32_t attrs_slot, uint32_t *out_chunk,
                                              uint8_t *buf, stfs_meta_dir_head_t *dh,
                                              stfs_subject_t *out_chunk_subject,
                                              uint32_t *out_got)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    /* 出参可省：dh / out_got / out_chunk_subject 为 NULL 时等价于旧的"只定位块"，
     * 于是公开入口 stfs_meta_dir_find_chunk_of_entry 只需转发一处实现，不再各写一份走链逻辑。 */
    if (dh != NULL) { memset(dh, 0, sizeof(*dh)); }
    if (out_got != NULL) { *out_got = 0u; }
    if (dsubj == NULL || subject == NULL || out_chunk == NULL || buf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* --- 索引路径（命中只读 1 块 / 表里没有就直接 NOT_FOUND） ------------------- */
    if (ctx != NULL && g_dir_idx_on != 0 && g_dir_subj_idx_on != 0) {
        uint32_t ic = 0u;
        uint16_t is = 0u;
        int32_t slk = dir_index_lookup_subject(volume, ctx, dsubj, subject, attrs_slot, &ic, &is);

        if (slk == DIR_IDX_LOOKUP_ABSENT) {
#ifdef STFS_DIR_IDX_SHADOW
            dir_index_shadow_check_subject(volume, dsubj, subject, attrs_slot, buf, slk, 0u);
#endif
            return STFS_ERR_NOT_FOUND;
        }
        if (slk == DIR_IDX_LOOKUP_HIT) {
            dir_chunk_t c;
            stfs_status_t rc = dir_chunk_load(volume, dsubj, ic, buf, &c, STFS_DIR_LOAD_SUBJ_HIT);

            if (rc == STFS_OK) {
                /* 交叉校验：那个偏移处的条目必须**还是同一主体 + 同一属性槽**。
                 * 不符 ⇒ 索引过期 ⇒ 记 mismatch、作废、退回全链扫描（绝不用错结果）。 */
                uint32_t ok = 0u;
                uint32_t entries_off = (uint32_t)(stfs_meta_dirhead_entries(buf) - buf);

                if ((uint32_t)is + STFS_META_DIRENT_HEAD_BYTES <= c.entry_used) {
                    stfs_meta_dirent_t pe;

                    memset(&pe, 0, sizeof(pe));
                    if (stfs_meta_dirent_decode(buf + entries_off + (uint32_t)is,
                                                c.entry_used - (uint32_t)is, &pe) == STFS_OK &&
                        pe.name_len != 0u && pe.subject.a == subject->a &&
                        pe.subject.kind == subject->kind && pe.attrs_slot == attrs_slot) {
                        ok = 1u;
                    }
                }
                if (ok != 0u) {
                    rc = dir_chunk_find_subject(buf, &c, subject, attrs_slot, dh,
                                                out_chunk_subject, out_got);
                    if (rc == STFS_OK) {
                        stfs_meta_ctx_i(ctx)->stats.dir_subj_hits += 1u;
                        *out_chunk = ic;
#ifdef STFS_DIR_IDX_SHADOW
                        dir_index_shadow_check_subject(volume, dsubj, subject, attrs_slot, buf,
                                                       DIR_IDX_LOOKUP_HIT, ic);
#endif
                        return STFS_OK;
                    }
                }
            }
            stfs_meta_ctx_i(ctx)->stats.dir_subj_mismatch += 1u;
            stfs_meta_dir_index_invalidate(ctx, dsubj);   /* 自愈：下次重建 */
        }
    }
    /* --- 原路全链扫描（索引不可用 / 未启用 / 不符时的唯一退路） ------------------ */
    /* 与影子对照用的是**同一个**函数 ⇒ 两条路不可能各自漂移。 */
    return dir_chain_find_subject_scan(volume, dsubj, subject, attrs_slot, buf, out_chunk,
                                       dh, out_chunk_subject, out_got);
}
stfs_status_t stfs_meta_dir_find_chunk_of_entry(stfs_handle_t volume,
                                                const stfs_subject_t *dsubj,
                                                const stfs_subject_t *subject,
                                                uint32_t attrs_slot, uint32_t *out_chunk,
                                                uint8_t *buf)
{
    /* 单一实现：与 stfs_meta_dir_find_chunk_loaded 共用同一条走链，出参省掉即可。 */
    return stfs_meta_dir_find_chunk_loaded(volume, dsubj, subject, attrs_slot, out_chunk,
                                           buf, NULL, NULL, NULL);
}

/* 2026-12-21（属性并集 v2 · 旧卷回退）：按主体全树扫描定位父目录与属性槽。
 *   动机：v2 属性 get/set 原来只认主体表行的反向指针（R9）。旧卷/无反向指针的行
 *   （has_parent=0 且行里没有 parent_folder_id/attrs_slot）会回 NOT_SUPPORTED；
 *   这里按目录块扫描找回 (父目录主体, 属性槽)，调用方缓存进句柄槽即可继续 v2 读写。
 *   只读、零写盘；只扫活目录的活条目（墓碑/回收站跳过）。复杂度 O(目录数×块数)：
 *   只在无反向指针时进入（不是热路径）。坏目录链不拖垮其它目录（记首个错误，找不到再上浮）。 */
/* 内部无 guard 实现体（写路径 touch-parent 等会调）；公共入口包 guard。 */
stfs_status_t dir_find_subject_any_core(stfs_handle_t volume, const stfs_subject_t *target,
                                        stfs_subject_t *out_parent,
                                        uint32_t *out_attrs_slot)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint8_t *buf;
    uint32_t i, total;
    stfs_status_t first_err = STFS_OK;

    if (ctx == NULL || ctx->obj_scratch == NULL || target == NULL ||
        out_parent == NULL || out_attrs_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    buf = ctx->obj_scratch;
    total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    /* i == 0：卷根 {FOLDER_LOG, 0, 0}（表里可能没有根行）；i >= 1：主体表里的活目录行
     * （kind == FOLDER_LOG、非 DEAD、b == 0 ⇒ 目录身份，不是续建块主 体 {a+EXT_BASE, i}）。 */
    for (i = 0u; i <= total; i++) {
        stfs_subject_t dsubj;
        int32_t count;
        uint32_t ci;

        if (i == 0u) {
            memset(&dsubj, 0, sizeof(dsubj));
            dsubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
        } else {
            const stfs_meta_subject_entry_t *row =
                &stfs_meta_ctx_i(ctx)->subject_table.entries[i - 1u];

            if (row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD ||
                row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                row->subject.b != 0u) {
                continue;
            }
            dsubj = row->subject;
        }
        count = dir_chain_manifest(volume, &dsubj, NULL, 0u, NULL);
        if (count < 0) {
            if (first_err == STFS_OK) { first_err = (stfs_status_t)count; }
            continue;
        }
        for (ci = 0u; ci < (uint32_t)count; ci++) {
            dir_chunk_t c;
            stfs_meta_dirview_t dv;
            stfs_meta_dirent_t e;
            uint32_t cur = 0u;
            stfs_status_t rc = dir_chunk_load(volume, &dsubj, ci, buf, &c,
                                              STFS_DIR_LOAD_SUBJ_SCAN);

            if (rc != STFS_OK) {
                if (first_err == STFS_OK) { first_err = rc; }
                break;
            }
            rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf),
                                        c.entry_used, c.entry_cap);
            if (rc != STFS_OK) { return rc; }
            while (stfs_meta_dirview_next(&dv, &cur, &e) == STFS_OK) {
                if ((e.flags & (uint16_t)(STFS_META_DIRENT_FLAG_TOMB |
                                          STFS_META_DIRENT_FLAG_RECYCLE)) != 0u) {
                    continue;
                }
                if (e.subject.kind == target->kind && e.subject.a == target->a &&
                    e.subject.b == target->b) {
                    *out_parent = dsubj;
                    *out_attrs_slot = (uint32_t)e.attrs_slot;
                    return STFS_OK;
                }
            }
        }
    }
    return (first_err != STFS_OK) ? first_err : STFS_ERR_NOT_FOUND;
}

/* 公共读入口（W1B）：有挂起提交组时先 retire 再服务读。 */
stfs_status_t stfs_meta_dir_find_subject_any(stfs_handle_t volume, const stfs_subject_t *target,
                                             stfs_subject_t *out_parent,
                                             uint32_t *out_attrs_slot)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_status_t rrc;

    if (ctx == NULL || ctx->obj_scratch == NULL || target == NULL ||
        out_parent == NULL || out_attrs_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rrc = stfs_meta_read_retire_ctx(ctx);
    if (rrc != STFS_OK) { return rrc; }
    return dir_find_subject_any_core(volume, target, out_parent, out_attrs_slot);
}

/* B1.2 F+（2026-12-21 16:05）：Shell 回收站命名空间标记的辅助（定义在删除段；此处前向声明供
 * dir_create/ensure_room/rename 用）。 */
static int dir_is_recycle_bin_name(const char *name);

/**
 * 保证末块还能再放一条条目（属性槽满 / 条目区放不下 ⇒ 扩一块）。
 *
 * 两次提交（扩块一次、插条目一次）的取舍见 `meta_internal.h` 的注释：一次提交需要
 * 3 个用户暂存槽（末块 + 新块 + 子对象），而 `STFS_META_TXN_SLOTS = 2` 是 v1 冻结值。
 * 中间态"多一个空块"对读者不可见，且失败可自愈。
 */
stfs_status_t stfs_meta_dir_ensure_room(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                        const char *name)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint8_t *extb;                   /* H-37：ctx->dir_scratch（原栈 4088 B） */
    uint8_t *buf;
    dir_chunk_t tail;
    stfs_subject_t nsubj;
    stfs_subject_t prev;
    uint32_t prev_len;
    uint32_t attrs_cap;
    uint32_t new_index;
    uint32_t nlen;
    uint32_t got = 0u;
    int32_t count;
    stfs_txn_id_t txn = 0u;
    stfs_seq_t seq = 0u;
    stfs_status_t rc;

    if (ctx == NULL || dsubj == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    extb = stfs_meta_ctx_i(ctx)->dir_scratch;
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;

    count = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    new_index = (uint32_t)count - 1u;
    rc = dir_chunk_load(volume, dsubj, new_index, buf, &tail, STFS_DIR_LOAD_ENSURE_ROOM);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★2026-12-21（根目录丢尾条目 f4r）：链长缓存若比实际短，上面拿到的“末块”
     *   `next_chunk != 0`（不是真末块）。继续扩块会把它重写成新块，尾链整段被摘掉
     *   （实测：加 e15 时 e11b..e14 + $Recycle.Bin 消失）。
     *   绝不拿带 next 的块当末块：强制全链走一遍，按真实末块重来，并把真长度种回缓存。 */
    if (tail.next_chunk != 0u) {
        count = dir_chain_manifest_walk(volume, dsubj, NULL, 0u, NULL);
        if (count <= 0) {
            return (count < 0) ? (stfs_status_t)count : STFS_ERR_CORRUPT;
        }
        new_index = (uint32_t)count - 1u;
        rc = dir_chunk_load(volume, dsubj, new_index, buf, &tail, STFS_DIR_LOAD_ENSURE_ROOM);
        if (rc != STFS_OK) {
            return rc;
        }
        if (tail.next_chunk != 0u) {
            return STFS_ERR_CORRUPT;
        }
        dir_chain_cache_seed(ctx, dsubj, (uint32_t)count);
    }
    nlen = 0u;
    if (name != NULL) {
        while (nlen < STFS_META_MAX_NAME_BYTES && name[nlen] != '\0') {
            nlen += 1u;
        }
    }
    if (stfs_meta_dirhead_needs_ext(buf, tail.payload_len, nlen) == 0u) {
        return STFS_OK;                      /* 末块还有位置：不扩 */
    }

    /* --- 扩一块：新块（空） + 末块（带链指针，初始块顺带改成 DIR2 表态） ------------- */
    attrs_cap = STFS_META_DIR_ATTRS_PER_CLUSTER * STFS_META_ATTR_REC_BYTES;
    if (stfs_meta_dirhead_ext_init(extb, STFS_META_DIR_CAP_BYTES, attrs_cap, 0u) == 0u) {
        return STFS_ERR_NO_SPACE;
    }
    /* B1.2 F+：同目录链的每一块都带 NO_SOFT_RETAIN（删除时看父目录命中块的头 flags）。 */
    if ((stfs_meta_dirhead_flags(buf) & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) != 0u) {
        stfs_meta_dirhead_set_flags(extb, stfs_meta_dirhead_flags(extb) |
                                          STFS_META_DIR_FLAG_NO_SOFT_RETAIN);
    }
    prev = tail.subject;
    prev_len = tail.payload_len;
    new_index += 1u;
    nsubj = dir_chunk_subject(dsubj, new_index);
    stfs_meta_dirhead_mark_chained(buf);     /* DIR1 → DIR2：旧读者明确拒收，不静默少看 */
    stfs_meta_dirhead_set_next_chunk(buf, new_index);
#ifdef STFS_META_TRACE_CORRUPT
    /*
     * ★ 取证（Lead 2026-11-13）：链的**唯一写入点**就在这里（末块写 next + 新块，同一事务）。
     *   打出来是为了对上 `[CHAIN-BREAK] cur`：若某个 next 指向的 nsubj 行从未落盘，这里会露出来。
     */
    (void)fprintf(stderr,
                  "[CHAIN-WRITE] base(k=%u a=%llu b=%u) prev(k=%u a=%llu b=%u) next=%u "
                  "nsubj(k=%u a=%llu b=%u g=%u)\n",
                  (unsigned)dsubj->kind, (unsigned long long)dsubj->a, (unsigned)dsubj->b,
                  (unsigned)prev.kind, (unsigned long long)prev.a, (unsigned)prev.b,
                  (unsigned)new_index, (unsigned)nsubj.kind, (unsigned long long)nsubj.a,
                  (unsigned)nsubj.b, (unsigned)nsubj.gen);
#endif

    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &prev, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)prev.a, 0u, 0u, buf, prev_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &nsubj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)nsubj.a, 0u, 0u, extb,
                                       STFS_META_DIR_CAP_BYTES);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, NULL, &got, NULL);
#ifdef STFS_META_TRACE_CORRUPT
        (void)fprintf(stderr, "[CHAIN-WRITE] commit rc=%d（next=%u nsubj_b=%u）\n", (int)rc,
                      (unsigned)new_index, (unsigned)nsubj.b);
#endif
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;                            /* 分类错误码原样上抛（不换成别的码） */
    }
    /* ★2026-12-02：链已增长 1（本函数是链的**唯一写入点**）⇒ 直接把缓存种上。
     *   下一次查找因此不必再走一遍整链校验，而语义与"刚校验过"等价：
     *   长度确定、epoch/objects_written 都是提交后的值；任何后续写都会让 objects_written 变 ⇒ 自动失效。 */
    dir_chain_cache_seed(ctx, dsubj, new_index + 1u);
    /* ★2026-12-03（**清单 A 的 ensure_room 行：故意不钩**，这是有判据的取舍）：
     *   扩块只是**追加一个空块**，条目的 (名字 → 块, 偏移) 一个都没变；新块是空的，
     *   所以索引仍然是"该目录全部活条目的完整快照"。
     *   证伪它的办法只能是"故意不漏钩" ⇒ 找不到任何一条用例能变红（变异负对照实测见
     *   提交正文）。而留着它**有害**：每次扩块（≈每 4 条条目）都会作废索引，紧接着的
     *   查重查找就要重走一整条链——正是本索引要消掉的那笔成本。
     *   ⇒ 按设计 §9.2「变不红的点就是不需要的点，删掉而不是留着当保险」删掉这个钩子。 */
    return STFS_OK;
}

/* H-42(a)：在已载入的目录块载荷里推进属性槽 modified_ns（与 dir_touch_subj_core 同一口径）。
 * 块版本保持原样（v1 仍 v1 / v2 仍 v2）；不发 USN。changed=0 表示时钟不可用/无改动。 */
static stfs_status_t dir_attr_touch_payload(stfs_meta_context_t *ctx, uint8_t *buf,
                                            const stfs_meta_dir_head_t *dh, uint32_t aslot,
                                            int64_t now_ns, uint32_t *out_changed)
{
    stfs_meta_attr_v2_t a;
    uint32_t stride;
    stfs_status_t rc;

    if (out_changed != NULL) { *out_changed = 0u; }
    stride = stfs_meta_attr_stride_for_version(dh->version);
    if (stride == 0u) { return STFS_ERR_CORRUPT; }
    memset(&a, 0, sizeof(a));
    rc = stfs_meta_attrs_area_get_v2(buf + dh->attrs_off, dh->attrs_cap, stride, aslot, NULL, &a);
    if (rc != STFS_OK) { return rc; }
    if (now_ns <= 0) { now_ns = stfs_meta_now_ns(ctx); }
    if (now_ns <= 0) { return STFS_OK; }
    if (now_ns <= a.v1.modified_ns) { now_ns = a.v1.modified_ns + 1; }
    a.v1.modified_ns = now_ns;
    if (stride == STFS_META_ATTR_REC_V2_BYTES) {
        rc = stfs_meta_attrs_area_put_v2(buf + dh->attrs_off, dh->attrs_cap, stride, aslot, &a);
    } else {
        rc = stfs_meta_attrs_area_put_v1_any(buf + dh->attrs_off, dh->attrs_cap, stride, aslot, &a.v1);
    }
    if (rc == STFS_OK && out_changed != NULL) { *out_changed = 1u; }
    return rc;
}

/* ★2026-12-21（oldtix2 残①）：父目录 mtime 随子项增/删/改名推进。
 *   Windows 语义：在目录里新增 / 删除 / 改名子项 ⇒ 该目录的 LastWriteTime
 *   （属性槽 modified_ns）前进。改前 40 只建/删/改子项条目，父目录属性槽从不动
 *   ⇒ 目录 LastWriteTime 恒 = 创建时刻。实现 = 复用 v2 属性通道（读属性→改
 *   modified_ns→写回，独立元数据事务）。best-effort：调用方在子项事务已提交后调，
 *   返回值不改子项结果。根目录无属性槽（残③）：如实 OK 无动作。
 *   单调保证：now <= 当前 modified_ns 时取 当前+1（时钟粒度内连续两次也单调）。 */
static stfs_status_t dir_touch_subj_core(stfs_handle_t volume, const stfs_subject_t *gp,
                                         const stfs_subject_t *psubj, uint32_t aslot,
                                         int64_t now_ns)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_dir_head_t dh;
    stfs_subject_t cs;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint32_t ci = 0u, got = 0u, changed = 0u;
    stfs_status_t rc;

    buf = ctx->obj_scratch;
    memset(&dh, 0, sizeof(dh));
    rc = stfs_meta_dir_find_chunk_loaded(volume, gp, psubj, aslot, &ci, buf, &dh, &cs, &got);
    if (rc != STFS_OK) { return rc; }
    rc = dir_attr_touch_payload(ctx, buf, &dh, aslot, now_ns, &changed);
    if (rc != STFS_OK) { return rc; }
    if (changed == 0u) { return STFS_OK; }
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &cs, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)cs.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    /* 链长缓存结转：touch 提交推进了 objects_written，但链长未变；不结转则每次 touch
     * 之后下一次目录操作都要重走整链校验（task-7）。gp=被touch条目所在目录，psubj=被touch
     * 的目录本身（其自身链长也未变）。 */
    stfs_meta_dir_chain_cache_carry(ctx, gp);
    if (psubj->kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && psubj->b == 0u) {
        stfs_meta_dir_chain_cache_carry(ctx, psubj);
    }
    return STFS_OK;
}

/* ★2026-12-21（oldtix4：按主体路径（驱动 CLEANUP 的 dir_remove_subject）也要推进父 mtime）：
 *   无父句柄，按父主体反查父它自己的条目/属性槽。根主体（卷根）无属性槽 ⇒ OK 无动作。 */
static stfs_status_t dir_touch_parent_subj(stfs_handle_t volume, const stfs_subject_t *psubj,
                                           int64_t now_ns)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t gp;
    uint32_t aslot = 0u;
    stfs_status_t rc;

    if (ctx == NULL || psubj == NULL) { return STFS_ERR_INVALID_ARG; }
    if (psubj->kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && psubj->a == 0u && psubj->b == 0u) {
        return STFS_OK;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    if (ctx->tables_present == 0u) { return STFS_ERR_RECOVERY_REQUIRED; }
    /* task-8 Phase2c（delete 慢根因）：先走 R9 反向指针（父目录行自带 parent_folder_id /
     * attrs_slot）直达祖父目录块 —— O(1)。旧实现每删一个条目都调 dir_find_subject_any_core
     * 从根起逐目录走整条链找 psubj 的条目：卷上目录/条目越多，删除越慢且读放大（实测
     * prod 0B 删除 ~0.5s/个、4KiB ~1s/个，读量随 volume 内容增长；40 微基准 dir400 下
     * 每次删除读整棵目录树）。旧卷/指针缺失（NOT_FOUND）才退回全树扫描，行为不变。 */
    {
        uint32_t ridx = 0u;

        if (stfs_meta_subject_index(ctx, psubj, &ridx) == STFS_OK) {
            const stfs_meta_subject_entry_t *prow = &stfs_meta_ctx_i(ctx)->subject_table.entries[ridx];

            if (prow->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                memset(&gp, 0, sizeof(gp));
                gp.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
                gp.a = prow->parent_folder_id;   /* 0 = 卷根（合法父） */
                gp.b = 0u;
                aslot = prow->attrs_slot;
                rc = dir_touch_subj_core(volume, &gp, psubj, aslot, now_ns);
                if (rc != STFS_ERR_NOT_FOUND && rc != STFS_ERR_SUBJECT_UNKNOWN) {
                    return rc;
                }
            }
        }
    }
    rc = dir_find_subject_any_core(volume, psubj, &gp, &aslot);
    if (rc != STFS_OK) { return rc; }
    return dir_touch_subj_core(volume, &gp, psubj, aslot, now_ns);
}


/* H-42(a)：简单删除与父目录 mtime touch 合并的准备 —— 走父目录行 R9 反向指针定位祖父
 * 目录块，载入到 gbuf 并返回 (chunk subject, payload 长度, 头)。只用 dir_chunk_load 的
 * 公开路径（内部 object_load 会用 ctx->obj_scratch！调用方必须先把父目录块 stage 掉再调）。 */
static stfs_status_t dir_touch_parent_prepare(stfs_handle_t volume, const stfs_subject_t *psubj,
                                              uint8_t *gbuf, stfs_subject_t *out_gp,
                                              stfs_subject_t *out_cs, uint32_t *out_got,
                                              stfs_meta_dir_head_t *out_dh, uint32_t *out_aslot)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    const stfs_meta_subject_entry_t *prow;
    stfs_subject_t gp;
    uint32_t ridx = 0u, ci = 0u;

    if (ctx == NULL || psubj == NULL || gbuf == NULL || out_gp == NULL || out_cs == NULL ||
        out_got == NULL || out_dh == NULL || out_aslot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (psubj->kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && psubj->a == 0u && psubj->b == 0u) {
        return STFS_ERR_NOT_FOUND;       /* 卷根无属性槽：无 touch 可合并 */
    }
    if (stfs_meta_subject_index(ctx, psubj, &ridx) != STFS_OK) {
        return STFS_ERR_NOT_FOUND;       /* 旧卷/行缺失：降级旧 best-effort touch */
    }
    prow = &stfs_meta_ctx_i(ctx)->subject_table.entries[ridx];
    if (prow->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
        return STFS_ERR_NOT_FOUND;
    }
    memset(&gp, 0, sizeof(gp));
    gp.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    gp.a = prow->parent_folder_id;       /* 0 = 卷根（合法父） */
    gp.b = 0u;
    *out_gp = gp;
    *out_aslot = prow->attrs_slot;
    memset(out_dh, 0, sizeof(*out_dh));
    *out_got = 0u;
    return stfs_meta_dir_find_chunk_loaded(volume, &gp, psubj, *out_aslot, &ci, gbuf, out_dh,
                                           out_cs, out_got);
}

stfs_status_t stfs_meta_dir_touch_parent_mtime(stfs_handle_t volume, stfs_handle_t parent,
                                               int64_t now_ns)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_handle_slot_t *pslot;
    stfs_subject_t psubj;
    uint32_t aslot = 0u;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (parent == STFS_HANDLE_INVALID || parent == volume) { return STFS_OK; }
    pslot = stfs_meta_slot_of(parent, volume);
    if (pslot == NULL || pslot->kind != STFS_META_SLOT_DIR) { return STFS_OK; }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) { return rc; }
    if (ctx->tables_present == 0u) { return STFS_ERR_RECOVERY_REQUIRED; }
    if (pslot->has_parent == 0u) {
        rc = dir_find_subject_any_core(volume, &pslot->subject, &psubj, &aslot);
        if (rc != STFS_OK) { return rc; }
        pslot->parent = psubj;
        pslot->attrs_slot = aslot;
        pslot->has_parent = 1u;
    }
    return dir_touch_subj_core(volume, &pslot->parent, &pslot->subject, pslot->attrs_slot, now_ns);
}

static stfs_status_t dir_create_impl(stfs_handle_t volume, stfs_handle_t parent,
                                      const char *name,
                                      const stfs_meta_name_policy_t *name_policy,
                                      uint32_t program_folder_set,
                                      uint32_t program_folder,
                                      uint32_t create_special_bits, stfs_handle_t *out_handle,
                                      stfs_file_attrs_t *out_attrs)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *pslot;
    stfs_meta_handle_slot_t *cslot;
    stfs_subject_t psubj;
    stfs_subject_t csubj;
    stfs_meta_dirent_t e;
    stfs_meta_dirent_t exi;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_create_ctx_t cc;
    uint32_t cg_saved = 0u, cg_forced = 0u;
    dir_chunk_t chunk;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t affected[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint8_t *child_payload;          /* H-37：ctx->dir_scratch（原栈 4088 B） */
    uint32_t nlen;
    uint32_t chunk_index = 0u;
    uint32_t new_entry_off = 0u;   /* 新条目在落点块里的偏移（维护索引用） */
    stfs_status_t rc;

    if (name == NULL || out_handle == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    child_payload = stfs_meta_ctx_i(ctx)->dir_scratch;
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    rc = stfs_meta_check_name_at(name, STFS_META_MAX_NAME_BYTES, name_policy,
                                 (parent == volume || parent == STFS_HANDLE_INVALID) ? 1u : 0u,
                                 NULL);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->handle_slots == NULL || ctx->handle_capacity == 0u) {
        return STFS_ERR_NO_SPACE;            /* 没有句柄空间 ⇒ 明确失败，不退化 */
    }
    nlen = dir_strlen(name, STFS_META_MAX_NAME_BYTES);
    if (nlen == 0u || nlen > STFS_META_MAX_NAME_BYTES) {
        return STFS_ERR_NAME_INVALID;
    }
    /* 配额：目录也是对象（占一个 inode）。卷级 `limit_inodes` 硬限制在**动作点**判，
     * 与建文件同一份实现（`stfs_meta_quota_gate_create`）；无配额时是一次判空。 */
    rc = stfs_meta_quota_gate_create(volume);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- 父目录主体：卷句柄 = 根 ------------------------------------------------ */
    if (parent == volume || parent == STFS_HANDLE_INVALID) {
        psubj = dir_root_subject();
    } else {
        pslot = stfs_meta_slot_of(parent, volume);
        if (pslot == NULL) {
            return STFS_ERR_INVALID_HANDLE;
        }
        if (pslot->kind != STFS_META_SLOT_DIR) {
            return STFS_ERR_INVALID_ARG;     /* 只有目录能当父 */
        }
        psubj = pslot->subject;
    }

    buf = ctx->obj_scratch;
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }

    /* --- 全链查重：同名条目可能落在链上任意一块 -------------------------------
     * 错误码**保持 v1 口径**：dir_create 撞名报 STFS_ERR_NAME_CONFLICT
     * （旧实现在 dirview_insert 里报 -45；换码会让既有 AC/A0 映射对不上）。 */
    rc = stfs_meta_dir_find_entry(volume, &psubj, name, &exi, &chunk_index, buf);
    if (rc == STFS_OK) {
        return STFS_ERR_NAME_CONFLICT;
    }
    if (rc != STFS_ERR_NOT_FOUND) {
        return rc;
    }

    /* --- 保证末块还能放一条（满则按需扩一块；扩容规则只在 ensure_room 一处） ------- */
    rc = stfs_meta_dir_ensure_room(volume, &psubj, name);
    if (rc != STFS_OK) {
        return rc;
    }

    /* --- 读末块（新条目落点） ---------------------------------------------------- */
    {
        int32_t count = dir_chain_manifest(volume, &psubj, NULL, 0u, NULL);
        if (count < 0) {
            return (stfs_status_t)count;     /* 原样上浮具体码（链断才 CORRUPT） */
        }
        chunk_index = (uint32_t)count - 1u;
    }
    {
        stfs_status_t lrc = dir_chunk_load(volume, &psubj, chunk_index, buf, &chunk, STFS_DIR_LOAD_CREATE_TAIL);
        if (lrc != STFS_OK) {
            return lrc;
        }
    }
    {
        stfs_status_t vrc = stfs_meta_dirhead_validate(buf, chunk.payload_len, &dh);
        if (vrc != STFS_OK) {
            return vrc;
        }
    }
    {
        stfs_status_t irc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf),
                                                   dh.entry_bytes, dh.entry_cap);
        if (irc != STFS_OK) {
            return irc;
        }
    }

    /* --- 新条目（指向子目录主体）----------------------------------------------- */
    memset(&e, 0, sizeof(e));
    e.name_len = (uint16_t)nlen;
    e.flags = STFS_META_DIRENT_FLAG_DIR;
    if (program_folder_set != 0u && program_folder != 0u) {
        e.flags = (uint16_t)(e.flags | STFS_META_DIRENT_FLAG_PROG);
    }
    e.object_cluster = 0u;                    /* 子目录对象在本次事务里建立 */
    e.attrs_slot = 0u;
    e.subject = dir_root_subject();           /* 目录主体：{FOLDER_LOG, id, 0} */
    {
        uint64_t oid = 0u;
        stfs_status_t irc = stfs_meta_obj_id_alloc(ctx, &oid);

        if (irc != STFS_OK) {                 /* v3：身份 = 持久唯一 ID（单调、不复用） */
            return irc;
        }
        e.subject.a = oid;
    }
    e.name = name;                            /* 借用：encode 期间有效 */
    e.name_hash = stfs_meta_name_hash(name);

    /* --- 属性槽：分配 + 写入（§5.12）------------------------------------------- */
    {
        uint32_t slot_idx = 0u;
        uint8_t *attrs = buf + dh.attrs_off;
        stfs_file_attrs_t at;
        uint32_t want_v2 = 0u;
        stfs_status_t crc;

        /* 2026-12-21 ②：创建模板/父继承（keep_block=buf：内部读父记录/父 blob 后恢复父块） */
        crc = stfs_meta_create_prepare(volume, parent, create_special_bits, buf,
                                       chunk.payload_len, &cc);
        if (crc != STFS_OK) {
            return crc;
        }
        want_v2 = (cc.profile_set != 0u || cc.parent_sec != 0u || cc.create_special != 0u ||
                   cc.sd_cluster != 0u || cc.xa_cluster != 0u) ? 1u : 0u;
        if (dh.version == STFS_META_DIR_VERSION_V2) {
            want_v2 = 1u;
        }
        if (want_v2 != 0u && dh.version == 1u) {
            stfs_meta_dir_head_t nh;

            crc = stfs_meta_dirhead_upgrade_v2(buf, chunk.payload_len, buf, chunk.payload_len, &nh);
            if (crc == STFS_OK) {
                dh = nh;
                crc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes, dh.entry_cap);
            }
            if (crc != STFS_OK) {
                stfs_meta_create_discard(ctx, &cc);
                return crc;
            }
            attrs = buf + dh.attrs_off;
        } else if (dh.version != STFS_META_DIR_VERSION_V2 && dh.version != 1u) {
            stfs_meta_create_discard(ctx, &cc);
            return STFS_ERR_CORRUPT;
        }
        rc = stfs_meta_attrs_area_alloc_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), &slot_idx);
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;                        /* ensure_room 之后仍满 ⇒ 如实报（不静默） */
        }
        memset(&at, 0, sizeof(at));
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        at.class_ = 1u;                       /* 目录 */
        at.subject = e.subject;
        at.file_id = 0u;                      /* 目录不是文件 */
        at.folder_id = e.subject.a;           /* 目录自身即文件夹：folder_id = 自身 FolderId */
        at.in_program_folder = (program_folder_set != 0u) ? program_folder : 0u;
        at.link_count = 1u;
        /* 2026-12-20（目录时间戳恒 1601）：与 file_create 同一口径 —— 属性槽本来就有三时间，
         * 旧实现 memset 后不写 ⇒ OS 看到 1601/1/1 8:00。这里写真实的库时钟（Unix ns）。 */
        {
            int64_t now_ns = (int64_t)stfs_meta_now_ns(ctx);
            at.created_ns = now_ns;
            at.modified_ns = now_ns;
            at.accessed_ns = now_ns;
        }
        if (want_v2 != 0u) {
            rc = stfs_meta_create_attr_write(ctx, &cc, 1u, attrs, dh.attrs_cap,
                                             stfs_meta_attr_stride_for_version(dh.version), slot_idx, &at);
        } else {
            rc = stfs_meta_attrs_area_put_v1_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), slot_idx, &at);
        }
        if (rc != STFS_OK) {
            stfs_meta_create_discard(ctx, &cc);
            return rc;
        }
        if (out_attrs != NULL) {
            *out_attrs = at;
        }
        e.attrs_slot = slot_idx;
    }

    rc = stfs_meta_dirview_insert(&dv, &e);
    if (rc != STFS_OK) {
        stfs_meta_create_discard(ctx, &cc);
        return rc;
    }
    stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
    {
        /* 新条目的块内偏移：在**内存视图**里查一次（零 I/O），维护索引时要用它。 */
        uint32_t ins_off = 0u;

        if (stfs_meta_dirview_find(&dv, name, NULL, &ins_off) != STFS_OK) {
            ins_off = 0xFFFFFFFFu;   /* 查不到 ⇒ 维护时按"超界"处理（作废索引，走安全侧） */
        }
        new_entry_off = ins_off;
    }
    (void)new_entry_off;   /* 变异构建里维护被 ifndef 关掉时压住 unused */

    /* --- 句柄槽（§5.9）---------------------------------------------------------- */
    cslot = stfs_meta_slot_alloc(volume, STFS_META_SLOT_DIR, &e.subject, 0u);
    if (cslot == NULL) {
        stfs_meta_create_discard(ctx, &cc);
        return STFS_ERR_NO_SPACE;
    }
    cslot->parent = psubj;
    cslot->attrs_slot = e.attrs_slot;
    cslot->has_parent = 1u;

    /* --- 子目录对象载荷（空目录）----------------------------------------------- */
    if (stfs_meta_dirhead_init(child_payload, STFS_META_DIR_CAP_BYTES,
                               STFS_META_DIR_ATTRS_PER_CLUSTER * STFS_META_ATTR_REC_BYTES) == 0u) {
        stfs_meta_slot_free(cslot);
        stfs_meta_create_discard(ctx, &cc);
        return STFS_ERR_NO_SPACE;
    }
    /* B1.2 F+：子目录继承父目录的回收站 scope 位；名字为 `$RECYCLE.BIN`（任意层）自己成为
     * scope 根（Shell 自管 bin）。 */
    {
        uint32_t cf = stfs_meta_dirhead_flags(buf) & STFS_META_DIR_FLAG_NO_SOFT_RETAIN;

        if (dir_is_recycle_bin_name(name) != 0) {
            cf |= STFS_META_DIR_FLAG_NO_SOFT_RETAIN;
        }
        if (cf != 0u) {
            stfs_meta_dirhead_set_flags(child_payload,
                                        stfs_meta_dirhead_flags(child_payload) | cf);
        }
    }

    /* --- 一次事务写两个对象：末块新版本 + 子目录对象（两个用户暂存槽，正好够） ------ */
    csubj = e.subject;
    /* H-33②：按继承 blob 数做容量预检（够则零开销）；提交成功后登记 UNDO_NEW_BLOB。 */
    rc = stfs_meta_cg_precommit(ctx, ((cc.sd_cluster != 0u) ? 1u : 0u) +
                                     ((cc.xa_cluster != 0u) ? 1u : 0u),
                                &cg_saved, &cg_forced);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &chunk.subject,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk.subject.a, 0u, 0u, buf,
                                       chunk.payload_len);
    }
    if (rc == STFS_OK) {
    rc = stfs_meta_txn_stage_write(volume, &csubj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)csubj.a, (uint32_t)psubj.a,
                                       (uint32_t)(e.attrs_slot | 0x80000000u), child_payload,
                                       (uint32_t)STFS_META_DIR_CAP_BYTES);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, affected, &ac, NULL);
    }
    stfs_meta_cg_precommit_end(ctx, cg_saved, cg_forced);
    if (rc != STFS_OK) {
        if (txn != 0u) { (void)stfs_meta_txn_abort(volume, txn); }
        stfs_meta_slot_free(cslot);
        stfs_meta_create_discard(ctx, &cc);
        return rc;
    }
    stfs_meta_create_cg_undo_blobs(ctx, &cc);   /* H-33②：pending 组内创建回滚归还继承 blob */
    /* ★2026-12-03：条目写提交后**结转**链长（插入条目不改变链长）⇒ 后续同一次操作里的',
     *   链路调用不必再走一遍整链校验。 */
    stfs_meta_dir_chain_cache_carry(ctx, &psubj);
    /* ★2026-12-03：父目录多了 1 条条目 ⇒ 父目录的目录名索引作废（**提交成功之后**）。
     *   MUT_CREATE（仅测试构建）：跳过本钩子 ⇒ 用例必须红（插入后立刻 find 会假报不存在）。 */
#ifndef STFS_DIR_IDX_MUT_CREATE
    /* 维护而不是作废：追加"重建后必然得到的那一行"⇒ 表继续有效（§7 的读数靠这条）。
     * 保不了完整（容量满 / 偏移超出 u16）时 dir_index_note_insert 自己作废，退回扫描。 */
    stfs_meta_dir_index_note_insert(ctx, &psubj, stfs_meta_name_fold_hash_n(e.name, (uint32_t)e.name_len),
                                    e.subject.a, chunk_index, new_entry_off, e.attrs_slot);
#endif
    *out_handle = (stfs_handle_t)(uintptr_t)cslot;
    /* I7：变更流（提交已成功；file_id = 目录主体 a，parent = 父目录主体 a）。 */
    stfs_meta_usn_note(ctx, STFS_META_USN_REASON_FILE_CREATE, (uint64_t)csubj.a,
                       (uint64_t)psubj.a, name, nlen);
    /* ★oldtix2 残①：新增子目录 ⇒ 父目录 modified_ns 前进（子项事务已提交） */
    (void)stfs_meta_dir_touch_parent_mtime(volume, parent, 0);
    return STFS_OK;
}

stfs_status_t stfs_meta_dir_create_ex(stfs_handle_t volume, stfs_handle_t parent,
                                      const char *name,
                                      const stfs_meta_name_policy_t *name_policy,
                                      uint32_t program_folder_set,
                                      uint32_t program_folder, stfs_handle_t *out_handle,
                                      stfs_file_attrs_t *out_attrs)
{
    return dir_create_impl(volume, parent, name, name_policy, program_folder_set,
                           program_folder, 0u, out_handle, out_attrs);
}

stfs_status_t stfs_meta_dir_create_special(stfs_handle_t volume, stfs_handle_t parent,
                                           const char *name, uint32_t program_folder_set,
                                           uint32_t program_folder, uint32_t create_special_bits,
                                           stfs_handle_t *out_handle, stfs_file_attrs_t *out_attrs)
{
    return dir_create_impl(volume, parent, name, NULL, program_folder_set,
                           program_folder, create_special_bits, out_handle, out_attrs);
}

stfs_status_t stfs_meta_dir_create(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t program_folder_set,
                                   uint32_t program_folder, stfs_handle_t *out_handle,
                                   stfs_file_attrs_t *out_attrs)
{
    /* 公开/默认入口：默认名字策略（NULL = Windows 全开，含回收站视图保留名闸门）。 */
    return stfs_meta_dir_create_ex(volume, parent, name, NULL, program_folder_set,
                                   program_folder, out_handle, out_attrs);
}

stfs_status_t stfs_meta_dir_enum(stfs_handle_t volume,
                                 const stfs_dir_enum_options_t *opts,
                                 stfs_dir_enum_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *slot;
    stfs_subject_t dsubj;
    stfs_meta_dirent_t e;
    uint8_t *buf;
    uint32_t cur;
    uint32_t local;
    uint32_t ci;
    uint32_t prev_ci = UINT32_MAX;   /* 新路：本次调用上一次真正读过的块下标（防「不前进」） */
    uint32_t n = 0u;
    uint32_t cont_after = 0u;    /* 新路：本页之后还有没有条目（由块头 next_chunk 决定） */
    int from_link = 0;           /* 1 = 当前块是上一块的 next_chunk 指过来的（缺块即坏链） */
    int32_t count;
    stfs_status_t rc;

    if (opts == NULL || out == NULL || out->entries == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->max_entries == 0u) {
        return STFS_ERR_INVALID_ARG;         /* API：必须 > 0 */
    }
    if (opts->filter != 0u) {
        /* API 未定义任何过滤位 ⇒ 按保留处理，不发明语义（要加就走 MINOR）。 */
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* 目录主体：卷句柄 = 根；否则从槽取（必须目录）。H-07：参数校验先于 guard。 */
    if (opts->handle == volume || opts->handle == STFS_HANDLE_INVALID) {
        dsubj = dir_root_subject();
    } else {
        slot = stfs_meta_slot_of(opts->handle, volume);
        if (slot == NULL) {
            return STFS_ERR_INVALID_HANDLE;
        }
        if (slot->kind != STFS_META_SLOT_DIR) {
            return STFS_ERR_INVALID_ARG;
        }
        dsubj = slot->subject;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    buf = ctx->obj_scratch;

    /*
     * 名字指针**指向本块载荷**（`buf`），因此本调用**只返回一个块的条目**：
     * 只要不再读第二块，`buf` 在本调用内不会被覆盖，调用方在返回后仍能读名字。
     *
     * 为什么不做"一次返回整条链的一页"：`name` 是借用指针（API 无名字缓冲），
     * 而 40 的**任何一次对象读都会冲掉 `obj_scratch`**（对象读把整簇写进它，
     * 主体表对象更是上百簇）。本轮实测：把名字拷贝到 `obj_scratch` 尾部"自留地"
     * 也会被后续读冲成零/别人的字节（`dir_enum` 一页里 3 条名为空）。
     * 结论：**块边界就是本实现的页边界**——跨块续读由 `cursor.more` 交给调用方，
     * 名字的有效期与既有约定一致（"下一次同卷调用之前"）。
     */
    /*
     * 跨块枚举：游标 = `chunk_index * STFS_META_DIR_CAP_BYTES + offset_in_chunk`。
     * 为什么这样编码：`stfs_cursor_t::progress` 只有一个 u64，而目录是**块链**；
     * 把"块下标"和"块内偏移"放进同一个整数里，续读就不必额外状态，也不怕重挂载。
     * 注意 v1 单块目录下它与"块内偏移"完全同值（向后兼容）。
     * `local == 0` 表示「块首」：续读时它不是块内位置，而是“下一页从这块开始”，
     * 因此块首却读不到块 ⇒ 声明过的后继缺失 ⇒ CORRUPT（见缺块分支）。
     */
    if (g_dir_enum_legacy != 0) {
        count = dir_chain_manifest(volume, &dsubj, NULL, 0u, NULL);
        /* ★2026-12-15（旁路清点 #1）：**错误与空目录必须分开**。
         *   原来 `count <= 0` 把「manifest 返回负数（坏链 / 超时 / 环境）」和「空目录」
         *   并成「OK + 0 条」—— 坏链在 legacy 路径上被静默报成空目录（该路径可达产品：
         *   `STFS_DIR_ENUM_LEGACY=1` 经 tools/stfs_use.c:1914 打开）⇒ 两个公开面结论相反。
         *   负数一律**原样上浮**（CORRUPT 就是 CORRUPT）；真空目录由 manifest 的 1（块 0
         *   现场初始化）走正常路径返回 0 条，`count == 0` 只作防御保留。 */
        if (count < 0) {
            return (stfs_status_t)count;
        }
        if (count == 0) {
            /* 防御：空目录从头枚举 ⇒ 0 条；带游标续读 ⇒ 没有更多。 */
            out->struct_size = (uint32_t)sizeof(*out);
            out->entry_count = 0u;
            out->affected_count = 0u;
            out->cursor.progress = 0u;
            out->cursor.more = 0u;
            return (opts->cursor != NULL) ? STFS_ERR_NOT_FOUND : STFS_OK;
        }
    } else {
        count = 1;   /* 新路：不走 manifest，按链指针导航（见循环尾部）；count 只作占位 */
    }
    cur = (opts->cursor != NULL) ? (uint32_t)opts->cursor->progress : 0u;
    ci = cur / STFS_META_DIR_CAP_BYTES;
    local = cur % STFS_META_DIR_CAP_BYTES;
    if (g_dir_enum_legacy != 0 && ci >= (uint32_t)count) {
        return STFS_ERR_INVALID_ARG;         /* 游标超界 ⇒ 拒（不按越界读） */
    }
    /* 新路导航的防呆上限（与 manifest 同口径）：块下标不可能超过卷的簇数；
     * 另加游标编码上限（`progress = ci * CAP + local` 会被读成 u32）——越界即坏链。 */
    {
        uint32_t enum_max = (uint32_t)(UINT32_MAX / STFS_META_DIR_CAP_BYTES);
        if (g_dir_enum_legacy == 0 && ctx->storage.cluster_count != 0u &&
            ctx->storage.cluster_count < (uint64_t)enum_max) {
            enum_max = (uint32_t)ctx->storage.cluster_count;
        }
        if (g_dir_enum_legacy == 0) {
            if (ci >= enum_max) {
                return (ci == 0u) ? STFS_ERR_NOT_FOUND : STFS_ERR_CORRUPT;
            }
        }
    }
    while (n < opts->max_entries) {
        dir_chunk_t c;
        stfs_meta_dirview_t cv;
        uint32_t usable;
        int have_c = 0;      /* 1 = c 已由本次循环那次读填好（新路合并探测与装载） */

        if (g_dir_enum_legacy == 0) {
            /* 2026-12-15 挂死修复的结构化兜底：同一次调用里同一块被读第二次，只可能是链没前进
             * （合法链的 next 严格递增）。这里宁可报 CORRUPT，也不让调用方在「读同一块 /
             * 重置 local / n==0 再读」的形态里永久转圈：坏链必须是一个可判读的错误码，不是挂死。 */
            if (ci == prev_ci) {
                return STFS_ERR_CORRUPT;
            }
            prev_ci = ci;
            /* 新路：读一次 = **存在性探测 + 把块读进 buf**（原来先探一次再读一遍 ⇒
             * 2.0 读/页，见 README §R-22 / PERF §31）。用 dir_chunk_read_present 读一次 +
             * 校验头 + 用 present 区分「缺失」；它**不**会像 dir_chunk_load 那样把缺对象
             * 就地初始化成空块 ⇒ 末块（合法链尾）与坏链（声明了后继却缺块）仍可分辨。 */
            int present = 0;

            rc = dir_chunk_read_present(volume, &dsubj, ci, buf, &c, &present, STFS_DIR_LOAD_ENUM);
            if (rc != STFS_OK) {
                return rc;
            }
            if (present == 0) {
                /* ★2026-12-15（#2 方案 A）：**声明了后继却不存在 = 坏链**，不再当链尾少看。
                 *   `from_link` = 这一块由上一块的 `next_chunk` 指过来（同一次调用内已声明后继）；
                 *   跨页续读没有上一块可查，由下面「块首游标（local == 0）却缺块」兜住：
                 *   游标是我们发的 ⇒ 上一页的 more=1 来自声明的 next ⇒ 缺块就是 CORRUPT。
                 *   其余语义与旧路对齐（AC 钉住）：ci == 0 ⇒ 空目录 ⇒ NOT_FOUND；
                 *   块内偏移续读（local > 0）的越界/自造游标 ⇒ INVALID_ARG。 */
                if (from_link != 0) {
                    return STFS_ERR_CORRUPT;
                }
                cont_after = 0u;
                if (n == 0u && opts->cursor != NULL) {
                    if (ci == 0u) {
                        return STFS_ERR_NOT_FOUND;
                    }
                    if (local == 0u) {
                        return STFS_ERR_CORRUPT;
                    }
                    return STFS_ERR_INVALID_ARG;
                }
                break;
            }
            have_c = 1;                  /* 这一块已经在 buf 里（上面那次读）⇒ 不再读第二遍 */
        } else if (ci >= (uint32_t)count) {
            break;
        }
        if (have_c == 0) {
            rc = dir_chunk_load(volume, &dsubj, ci, buf, &c, STFS_DIR_LOAD_ENUM);
            if (rc != STFS_OK) {
                if (n != 0u) {
                    break;                   /* 已取到条目：如实停在块边界 */
                }
                return rc;
            }
        }
        usable = c.entry_used;
        if (local > usable) {
            return STFS_ERR_INVALID_ARG;     /* 块内游标超界 ⇒ 拒 */
        }
        rc = stfs_meta_dirview_init(&cv, stfs_meta_dirhead_entries(buf), c.entry_used,
                                    c.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        for (;;) {
            uint32_t before = local;
            stfs_file_attrs_t at;
            stfs_dir_entry_t *ent;

            if (n >= opts->max_entries) {
                break;
            }
            rc = stfs_meta_dirview_next(&cv, &local, &e);
            if (rc != STFS_OK) {
                local = before;              /* 没取到就不前进 */
                break;
            }
            /*
             * 条目起点 = 游标（`next` 之后指向**条目末尾**）减去本条目字节数。
             * ⚠️ 不能像旧代码那样用"进入本次 next 之前的游标"：`next` 会**跳过墓碑**，
             * 于是前一条是墓碑时该值指向墓碑记录 ⇒ 读到的名字是空的/别人的
             * （本轮实测：一页 4 条里 3 条名为空）。条目字节数 = 头 + 名，4 字节对齐。
             */
            {
                uint32_t bytes = (STFS_META_DIRENT_HEAD_BYTES + (uint32_t)e.name_len + 3u) & ~3u;
                uint32_t entry_off = (local >= bytes) ? (local - bytes) : 0u;
                ent = &out->entries[n];
                memset(ent, 0, sizeof(*ent));
                ent->struct_size = (uint32_t)sizeof(*ent);
                ent->class_ = ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) ? 1u : 0u;
                ent->name_len = (uint32_t)e.name_len;
                /* 指向**本块载荷**里的名字（本调用只读这一块 ⇒ 返回后仍有效） */
                ent->name = (const char *)(stfs_meta_dirhead_entries(buf) + entry_off +
                                           STFS_META_DIRENT_HEAD_BYTES);
            }
            ent->program_folder = (e.flags & STFS_META_DIRENT_FLAG_PROG) ? 1u : 0u;
            ent->subject = e.subject;
            /* 属性（§5.12）：**本块**的属性槽区（`attrs_slot` 是块内下标） */
            at.struct_size = (uint32_t)sizeof(at);
            if (stfs_meta_attrs_area_get_any(buf + c.attrs_off, c.attrs_cap,
                                             dir_payload_stride(buf), e.attrs_slot, &at)
                    == STFS_OK) {
                ent->file_id = at.file_id;
                ent->folder_id = at.folder_id;
                ent->size_bytes = at.size_bytes;
                ent->modified_ns = at.modified_ns;
                ent->ntfs_attrs = at.ntfs_attrs;
                ent->created_ns = at.created_ns;    /* v1.31.4：属性槽里的真实时间（0 = 未设置） */
                ent->accessed_ns = at.accessed_ns;
                if (ent->class_ == 0u) {
                    ent->class_ = at.class_;
                }
            }
            n++;
            if (opts->want_subjects != 0u && out->affected != NULL && n <= opts->max_entries) {
                out->affected[n - 1u] = e.subject;
            }
        }
        if (n >= opts->max_entries && local < usable) {
            cont_after = 1u;                 /* 本页取满且本块还有 ⇒ 一定还有 */
            break;
        }
        /* 本块看完：旧路 ci += 1（总块数由 manifest 回答 more）；新路**按链指针导航**。 */
        if (g_dir_enum_legacy != 0) {
            cont_after = (c.next_chunk != 0u) ? 1u : 0u;
            ci += 1u;
        } else if (c.next_chunk == 0u) {
            cont_after = 0u;                       /* 末块 */
            if (n == 0u) {
                /* 2026-12-15 挂死修复·正主：末块里没有活条目（整块都是墓碑/空）时，没有下一块
                 * 可看。原来这里只置 cont_after=0，随后 local=0 且 n==0 继续循环 ⇒ 重读同一块，
                 * ci 不变 ⇒ 死循环。实测：目录里唯一文件被删后，只读挂载 ls 永久不返回
                 * （改前 TIMEOUT 30024ms）。语义不变：本页 0 条、more=0，只是必须停下来。 */
                break;
            }
        } else {
            uint32_t enum_max = (uint32_t)(UINT32_MAX / STFS_META_DIR_CAP_BYTES);
            if (ctx->storage.cluster_count != 0u &&
                ctx->storage.cluster_count < (uint64_t)enum_max) {
                enum_max = (uint32_t)ctx->storage.cluster_count;
            }
            if (c.next_chunk <= ci || c.next_chunk >= enum_max) {
                return STFS_ERR_CORRUPT;           /* 自环 / 回环 / 非严格递增 / 越界到不可能存在的块 */
            }
            ci = c.next_chunk;                     /* 下一页 = 块头声明的后继（不是 ci+1） */
            cont_after = 1u;
            from_link = 1;
        }
        local = 0u;
        if (n != 0u) {
            break;                           /* ★ 只返回一个块：名字指针只在块缓冲里有效 */
        }
        /* n == 0：本块全是墓碑/空块 ⇒ 继续看下一块（不返回空页，免得调用方提前停） */
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->entry_count = n;
    out->affected_count = 0u;                /* 只读操作：如实为 0 */
    memset(&out->cursor, 0, sizeof(out->cursor));
    out->cursor.progress = (uint64_t)ci * STFS_META_DIR_CAP_BYTES + (uint64_t)local;
    /* 旧路逐字保留（C3 回退证明）；新路用块头的 next_chunk 回答"还有没有更多"（并已按它导航）。 */
    out->cursor.more = (g_dir_enum_legacy != 0) ? ((ci < (uint32_t)count) ? 1u : 0u)
                                                : cont_after;
    if (n == 0u) {
        return (opts->cursor != NULL) ? STFS_ERR_NOT_FOUND : STFS_OK;
    }
    return STFS_OK;
}

/* 按父主体删除：把“父句柄解析”与“真正删除”拆开，供 remove_subject 复用（不复制删除逻辑）。 */
static stfs_status_t dir_tree_delete_core(stfs_handle_t volume, const stfs_subject_t *psubj,
                                          const char *name,
                                          stfs_meta_tree_delete_result_t *out);
static stfs_status_t dir_remove_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                      stfs_subject_t psubj, const char *name,
                                      uint32_t recursive, uint32_t mark_only,
                                      stfs_subject_t *affected, uint32_t *affected_count);

stfs_status_t stfs_meta_dir_close(stfs_handle_t volume, stfs_handle_t dir)
{
    stfs_meta_handle_slot_t *slot = stfs_meta_slot_of(dir, volume);

    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->kind != STFS_META_SLOT_DIR) {
        return STFS_ERR_INVALID_HANDLE;   /* 文件槽 / 卷句柄：不在这里静默接受（同 file_close 纪律） */
    }
    stfs_meta_slot_free(slot);            /* 只释放槽，**不改盘**（目录内容仍在盘上） */
    /*
     * ★2026-12-03（清单 A 的第 9 行：close）：这里**故意不加**目录名索引的失效钩子。
     *   判据是"该入口会不会改目录内容"——本函数只释放内存里的句柄槽，一个字节都不写盘
     *   （上面这行的既有注释就是"只释放槽，不改盘"）。盘上状态没变 ⇒ 索引仍然正确，
     *   失效它只会让下一次查找白白重建一遍（O(链长) 次设备读）。
     *   设计 §9.2 的纪律正是这一条：变不红的失效点就是不需要的失效点，删掉而不是留着当保险。
     */
    return STFS_OK;
}

static stfs_status_t dir_remove_impl(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, uint32_t recursive,
                                    uint32_t mark_only, stfs_subject_t *affected,
                                    uint32_t *affected_count);

/*
 * ★ 释放窗口（Lead 2026-11-13 ③-段1）：rm 会写一个事务对象，而分配前必过 INV-8 空间闸门；
 *   卷接近满时那条闸门会让「删除」也失败 ⇒ 删不掉 ⇒ 永远腾不出空间（死锁形态，实测 free=5.1% 时 rm 全 NO_SPACE）。
 *   这里只做**成对的窗口标记**：真正的“允许借用保留线”在 cow.c 的分配闸门里（depth>0 且 clusters<=32）。
 *   用包装函数而不是改函数体内每个 return：语义等价、出口唯一、不改动这 1000 行里的任何逻辑。
 */
/* F+（2026-12-21）：回收站根目录 `$Recycle.Bin` 的删除必须真删（TOMB），不走 7 天软保留；
 * 否则 Shell 清空/重建 bin 时留下不可见但占名的 RECYCLE 条目（"mkdir 已存在却看不见"）。 */
static int dir_is_recycle_bin_name(const char *name)
{
    static const char k[] = "$recycle.bin";
    uint32_t i;

    if (name == NULL) { return 0; }
    for (i = 0u; k[i] != '\0'; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') { c = (char)(c - 'A' + 'a'); }
        if (c != k[i]) { return 0; }
    }
    return (name[i] == '\0') ? 1 : 0;
}

stfs_status_t stfs_meta_dir_remove(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t recursive,
                                   uint32_t mark_only, stfs_subject_t *affected,
                                   uint32_t *affected_count)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t mark;
    stfs_status_t rrc;
    stfs_subject_t usn_parent;
    uint64_t usn_file = 0u;
    uint32_t usn_have = 0u;
    uint32_t usn_nlen = 0u;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    /* I7：删除前先定位目标（报告 FILE_DELETE 用；查找失败不影响删除本身）。 */
    if (name != NULL && wctx->obj_scratch != NULL &&
        wctx->obj_scratch_bytes >= STFS_META_DIR_CAP_BYTES) {
        if (stfs_meta_dir_parent_subject(volume, parent, &usn_parent) == STFS_OK) {
            stfs_meta_dirent_t ue;
            uint32_t uci = 0u;
            if (stfs_meta_dir_find_entry(volume, &usn_parent, name, &ue, &uci,
                                         wctx->obj_scratch) == STFS_OK) {
                usn_file = (uint64_t)ue.subject.a;
                usn_nlen = dir_strlen(name, STFS_META_MAX_NAME_BYTES);
                usn_have = 1u;
            }
        }
    }
    mark = stfs_meta_ctx_i(wctx)->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_remove_impl(volume, parent, name, recursive, mark_only, affected, affected_count);
    stfs_meta_release_exit(wctx);
    if (stfs_meta_ctx_i(wctx)->release_op_depth != mark) {
        return STFS_ERR_CORRUPT;   /* 窗口没配对：宁可响亮失败，也不静默把常驻窗口留在上下文里 */
    }
    if (rrc == STFS_OK && usn_have != 0u) {
        stfs_meta_usn_note(wctx, STFS_META_USN_REASON_FILE_DELETE, usn_file,
                           (uint64_t)usn_parent.a, name, usn_nlen);
    }
    return rrc;
}

static stfs_status_t dir_remove_impl(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, uint32_t recursive,
                                    uint32_t mark_only, stfs_subject_t *affected,
                                    uint32_t *affected_count)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *pslot;
    stfs_subject_t psubj;

    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (parent == volume || parent == STFS_HANDLE_INVALID) {
        psubj = dir_root_subject();
    } else {
        pslot = stfs_meta_slot_of(parent, volume);
        if (pslot == NULL) {
            return STFS_ERR_INVALID_HANDLE;
        }
        if (pslot->kind != STFS_META_SLOT_DIR) {
            return STFS_ERR_INVALID_ARG;
        }
        psubj = pslot->subject;
    }
    /* ★oldtix4：touch 改到 dir_remove_entry 里（按父主体）——驱动 CLEANUP 走 dir_remove_subject，
     *   不经本函数；放在公共层才能两路都覆盖，且不重复。 */
    return dir_remove_entry(ctx, volume, psubj, name, recursive, mark_only, affected,
                            affected_count);
}

/* 2026-12-21：删除→提交同一条 24KiB 内核栈链上，`dir_remove_entry` 的
 * `childbuf[STFS_META_DIR_CAP_BYTES]`(4KiB) + `acc[8]` 使该帧达 5216B（dump
 * 122126-10109-01：del 触发 0x7F，stack limit e000，dir_remove_entry 5216B +
 * txn_commit_inner 4864B + lower-dispatch 深栈）。移入工作区（本函数独占），
 * 栈帧降到 ~500B；语义/顺序不变。 */
typedef struct dir_remove_work {
    uint8_t childbuf[STFS_META_DIR_CAP_BYTES];
    stfs_subject_t acc[8];
    /* 2026-12-21 hot-stack：256B 属性 v2 临时量从 impl 栈移入工作区；
     * dir_remove_entry_impl 栈帧须 <= 1024B（check_hot_stack_frames；H-37 实测 968B）。 */
    stfs_meta_attr_v2_t attr_tmp;
    /* H-42(a)：saved_row 从 ctx->dir_scratch 移到工作区（dir_scratch 让给祖父目录块）；
     * touch_* 保存合并 touch 预载状态/成功标志（全部放工作区，不占 impl 栈帧）。 */
    stfs_meta_subject_entry_t saved_row;
    stfs_subject_t touch_gp;
    stfs_subject_t touch_cs;
    stfs_meta_dir_head_t touch_dh;
    uint32_t touch_aslot;
    uint32_t touch_got;
    uint32_t touch_ready;
    uint32_t touch_merged;
    uint32_t chain_n;          /* H-44：判空扫描的目录链条数（从栈挪到工作区，压 dir_remove_entry_impl 帧） */
} dir_remove_work_t;

static stfs_status_t dir_tree_kill_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                         const stfs_subject_t *psubj, uint32_t chunk_index,
                                         uint32_t entry_off, uint64_t *out_clusters);
static stfs_status_t dir_chain_shrink_tail(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                           const stfs_subject_t *base, uint32_t keep,
                                           uint64_t *out_clusters);
static stfs_status_t dir_purge_recycle_entries(stfs_handle_t volume, const stfs_subject_t *dsubj);


/* ==========================================================================
 * H-44 P1-1（复审）：TREE 隐藏待续清目录的发现与续清。
 *   >6 块空目录现改为先缩尾再直删（失败时仍可见）；但递归/旧路径已打 TREE 占位的目录
 *   在 shrink 失败后对活查询隐藏：重试按名/按主体删除必须能发现它并 percolate 续清，
 *   续清完成才返回 OK；未清完（失败/无进展）返回错误而不是 NOT_FOUND/假装成功。
 * ========================================================================== */
static stfs_status_t dir_find_tree_hidden_in_dir(stfs_handle_t volume,
                                                 const stfs_subject_t *pdir,
                                                 const char *name,
                                                 const stfs_subject_t *want,
                                                 stfs_meta_dirent_t *out_e,
                                                 uint32_t *out_ci, uint32_t *out_off)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    int32_t count;
    uint32_t ci;
    if (ctx == NULL || pdir == NULL || out_e == NULL || out_ci == NULL || out_off == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    count = dir_chain_manifest_walk(volume, pdir, NULL, 0u, NULL);
    if (count < 0) { return (stfs_status_t)count; }
    for (ci = 0u; ci < (uint32_t)count; ci++) {
        dir_chunk_t c;
        stfs_meta_dir_head_t dh;
        stfs_meta_dirview_t dv;
        stfs_meta_dirent_t e;
        uint32_t cursor = 0u, off = 0u;
        stfs_status_t rc;
        rc = dir_chunk_load(volume, pdir, ci, ctx->obj_scratch, &c, STFS_DIR_LOAD_TREE_SWEEP);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dirhead_validate(ctx->obj_scratch, c.payload_len, &dh);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                    dh.entry_bytes, dh.entry_cap);
        if (rc != STFS_OK) { return rc; }
        while (stfs_meta_dirview_next_raw(&dv, &cursor, &e, &off) == STFS_OK) {
            if ((e.flags & STFS_META_DIRENT_FLAG_TREE) == 0u ||
                (e.flags & (STFS_META_DIRENT_FLAG_TOMB | STFS_META_DIRENT_FLAG_RECYCLE)) != 0u) {
                continue;
            }
            if (want != NULL) {
                if (e.subject.kind == want->kind && e.subject.a == want->a &&
                    e.subject.b == want->b) {
                    *out_e = e; *out_ci = ci; *out_off = off; return STFS_OK;
                }
            } else if (name != NULL) {
                uint32_t nl = 0u;
                while (name[nl] != '\0') { nl++; }
                if (e.name_len == nl &&
                    stfs_meta_name_fold_eq_n(e.name, (uint32_t)e.name_len, name, nl) == 1u) {
                    *out_e = e; *out_ci = ci; *out_off = off; return STFS_OK;
                }
            }
        }
    }
    return STFS_ERR_NOT_FOUND;
}

static stfs_status_t dir_find_tree_hidden_global(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                                 const stfs_subject_t *want,
                                                 stfs_meta_dirent_t *out_e)
{
    stfs_subject_t dsubj;
    uint32_t total, i;
    if (ctx == NULL || want == NULL || out_e == NULL) { return STFS_ERR_INVALID_ARG; }
    total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    for (i = 0u; i <= total; i++) {
        uint32_t ci = 0u, off = 0u;
        stfs_status_t rc;
        if (i == 0u) {
            dsubj = dir_root_subject();
        } else {
            const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i - 1u];
            if (row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                row->subject.b != 0u || row->obj_clusters == 0u ||
                row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                continue;
            }
            dsubj = row->subject;
        }
        rc = dir_find_tree_hidden_in_dir(volume, &dsubj, NULL, want, out_e, &ci, &off);
        if (rc == STFS_OK) { return STFS_OK; }
        if (rc != STFS_ERR_NOT_FOUND) { return rc; }
    }
    return STFS_ERR_NOT_FOUND;
}

static stfs_status_t dir_tree_resume_hidden(stfs_handle_t volume, const stfs_subject_t *gone)
{
    uint32_t rounds;
    stfs_status_t rc;
    (void)gone;
    for (rounds = 0u; rounds < 4096u; rounds++) {
        stfs_meta_tree_percolate_result_t pr;
        memset(&pr, 0, sizeof(pr));
        pr.struct_size = (uint32_t)sizeof(pr);
        rc = stfs_meta_tree_percolate(volume, 64u, &pr);
        if (rc != STFS_OK) { return rc; }
        if (pr.pending_roots == 0u) { return STFS_OK; }
        if (pr.nodes_reclaimed == 0u && pr.roots_evaporated == 0u) {
            return STFS_ERR_RECOVERY_REQUIRED;
        }
    }
    return STFS_ERR_RECOVERY_REQUIRED;
}

static void dir_free_slots_for_subject(stfs_meta_context_t *ctx, const stfs_subject_t *gone)
{
    uint32_t hi;
    if (ctx == NULL || gone == NULL || ctx->handle_slots == NULL) { return; }
    for (hi = 0u; hi < ctx->handle_capacity; hi++) {
        stfs_meta_handle_slot_t *s = &ctx->handle_slots[hi];
        if (s->kind != STFS_META_SLOT_NONE && s->subject.kind == gone->kind &&
            s->subject.a == gone->a && s->subject.b == gone->b) {
            stfs_meta_slot_free(s);
        }
    }
}


/* H-44 P1-1 按名 TREE 隐藏续清（拆成独立函数，避免大局部变量撑大 dir_remove_entry_impl 栈帧）。 */
static stfs_status_t dir_remove_entry_hidden_retry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                                   const stfs_subject_t *psubj, const char *name,
                                                   stfs_subject_t *affected,
                                                   uint32_t *affected_count)
{
    stfs_meta_dirent_t he;
    uint32_t hci = 0u, hoff = 0u;
    stfs_status_t rc;
    rc = dir_find_tree_hidden_in_dir(volume, psubj, name, NULL, &he, &hci, &hoff);
    if (rc != STFS_OK) { return rc; }
    {
        stfs_subject_t gone = he.subject;
        rc = dir_tree_resume_hidden(volume, &gone);
        if (rc != STFS_OK) { return rc; }
        dir_free_slots_for_subject(ctx, &gone);
        if (affected != NULL && affected_count != NULL) {
            affected[0] = gone; *affected_count = 1u;
        } else if (affected_count != NULL) {
            *affected_count = 1u;
        }
    }
    return STFS_OK;
}

static stfs_status_t dir_remove_entry_impl(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                           stfs_subject_t psubj, const char *name,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count,
                                           stfs_subject_t *acc, uint8_t *childbuf,
                                           stfs_meta_attr_v2_t *olda, dir_remove_work_t *ws)
{
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    dir_chunk_t chunk;
    stfs_txn_id_t txn = 0u;
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint32_t got = 0u;
    uint32_t ci = 0u;
    stfs_meta_subject_entry_t *row = NULL;
    stfs_cluster_t rel_obj = 0u;      /* 真删（TOMB）要交还的对象区间，提交成功后释放 */
    uint32_t rel_obj_clusters = 0u;
    stfs_cluster_t rel_sd = 0u, rel_xa = 0u;   /* 属性槽里的 blob 引用（提交成功后回收） */
    uint32_t rel_sd_bytes = 0u, rel_xa_bytes = 0u;
    uint32_t reclaim_object = 0u;
    uint32_t dir_live = 0u;           /* 目录目标的活条目数（空目录直删判定） */
    uint32_t dir_has_tree = 0u;       /* 目录目标含 TREE 隐藏条目（待渗透子树根） */
    stfs_status_t rc;

    (void)volume;
    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL || ctx->obj_scratch == NULL || ws == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    ws->chain_n = 0u;
    /* B1.2 裁定：删除不查名字闸门（老 .Trash / $RECYCLE.BIN 等要能被清掉）。 */
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;
    /*
     * 跨块查：目录可能是**块链**（§5.11 B），条目落在哪一块由 `dir_chain_find` 给出。
     * 只查块 0 会让"第 5 条之后的条目"全部变成 NOT_FOUND。
     */
    rc = dir_chain_find(volume, &psubj, name, buf, &e, &ci, NULL, NULL);
    if (rc == STFS_ERR_NOT_FOUND && mark_only == 0u) {
        /* P1-1：名字被 TREE 占位隐藏（上次删除中途失败）⇒ 续清到 pending=0 才报成功；
         *   续清失败/无进展如实上浮错误（不让 H-43 救援把隐藏目录当已删）。 */
        stfs_status_t hrc = dir_remove_entry_hidden_retry(ctx, volume, &psubj, name,
                                                          affected, affected_count);
        if (hrc == STFS_OK) { return STFS_OK; }
        if (hrc != STFS_ERR_NOT_FOUND) { return hrc; }
    }
    if (rc != STFS_OK) {
        return rc;                            /* NOT_FOUND / CORRUPT */
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
        /* 目录判空必须遍历**整条块链的所有 chunk**（复审 P0：只读 chunk 0 会把
         * chunk0 已空而 chunk1+ 仍有子项的多块目录误判为空并直删，子项成孤儿）。
         * 与 dir_index_build 同一条链遍历判据；任何一块读/校验失败原样上浮，不当空。
         * 用局部缓冲 childbuf（对象读路径会复用 ctx->obj_scratch，父载荷之后会重读）。 */
        uint32_t cidx = 0u, live = 0u, has_tree = 0u, has_recycle = 0u;
        uint64_t sanity_max = (uint64_t)ctx->storage.cluster_count;

        if (sanity_max == 0u) { sanity_max = UINT64_MAX; }
        for (;;) {
            dir_chunk_t cch;
            stfs_meta_dirview_t cdv;
            stfs_meta_dirent_t ce;
            uint32_t cc = 0u, roff = 0u;
            int present = 0;
            stfs_status_t crc, lrc;

            /* P2：上界检查放在读盘之前（越界链指针根本不读）。 */
            if ((uint64_t)cidx >= sanity_max) { STFS_RET_CORRUPT(); }
            crc = dir_chunk_read_present(volume, &e.subject, cidx, childbuf,
                                         &cch, &present, STFS_DIR_LOAD_REMOVE);
            if (crc != STFS_OK) { return crc; }
            if (present == 0) {
                if (cidx == 0u) { break; }       /* 还没有对象 = 单块空目录 */
                STFS_RET_CORRUPT();              /* 链中途缺块 = 损坏 */
            }
            ws->chain_n++;
            if (stfs_meta_dirview_init(&cdv, stfs_meta_dirhead_entries(childbuf),
                                       cch.entry_used, cch.entry_cap) != STFS_OK) {
                STFS_RET_CORRUPT();
            }
            /* 复审 P1：用 raw 视图同时统计隐藏条目（TREE/RECYCLE）——只看活条目会把
             * 只剩 TREE 子树的目录误判为空（子树孤儿化），或把只剩 RECYCLE 条目的目录
             * 直删而漏释放属性槽里的 SD/XATTR blob。P2：终止码不是 NOT_FOUND（CORRUPT）
             * 必须原样上浮，不能当循环正常结束。 */
            while ((lrc = stfs_meta_dirview_next_raw(&cdv, &cc, &ce, &roff)) == STFS_OK) {
                if ((ce.flags & STFS_META_DIRENT_FLAG_TREE) != 0u) {
                    has_tree += 1u;
                } else if ((ce.flags & STFS_META_DIRENT_FLAG_RECYCLE) != 0u) {
                    has_recycle += 1u;
                } else {
                    live += 1u;
                }
            }
            if (lrc != STFS_ERR_NOT_FOUND) { return lrc; }
            if (cch.next_chunk == 0u) { break; }
            if (cch.next_chunk <= cidx) { STFS_RET_CORRUPT(); }   /* 防环 */
            cidx = cch.next_chunk;
        }
        dir_live = live;
        dir_has_tree = has_tree;
        if (recursive == 0u && live > 0u) {
            return STFS_ERR_DIR_NOT_EMPTY;
        }
        /* 复审 P1：真正要删这个目录（recursive!=0，或 live==0 且要删）且链内有 RECYCLE
         * 隐藏条目 ⇒ 先逐条清算（清属性槽 + 回收 SD/xattr blob + 落真墓碑），再走直删/
         * TREE 面；否则父目录链对象一释放，这些属性槽里的 blob 引用就再没人归还。 */
        if (mark_only == 0u && has_recycle != 0u && (recursive != 0u || live == 0u)) {
            rc = dir_purge_recycle_entries(volume, &e.subject);
            if (rc != STFS_OK) { return rc; }
        }
    } else if (recursive != 0u) {
        return STFS_ERR_NOT_DIR;              /* 对非目录要求递归 ⇒ 用法错误 */
    }
    /*
     * 目录删除统一走**整树删除**面（meta.h 裁定 1）：
     *   · dir_tree_delete_core 只把父目录那条条目打 TREE 标记（一次提交，子树立刻从
     *     命名空间消失，代价与子树规模无关）；
     *   · 再用有界预算的 stfs_meta_tree_percolate 向下渗透：逐节点落墓碑、交还对象簇
     *     （整块蒸发走 B10 归还通道）。非递归空目录也走这条并回收目录对象自身；
     *     旧路径只 dirview_tombstone，对象簇与 recursive=1 的整棵子树永久失联。
     *   · 循环有界（budget=64/轮、最多 4096 轮）：大子树没渗透完的部分留在盘上
     *     TREE 标记里，后续 percolate/调度器可续做（幂等）。
     * 文件路径（DIR 位为 0）不动。
     */
    /* task-17②：**空目录**（live==0 && recursive==0）不进整树面：直接走 dir_tree_kill_entry
     * （它已覆盖父条目墓碑 + 子目录链主体整体 DEAD + 对象链 B10 归还），避免
     * dir_tree_delete_core + percolate 的全卷目录走查与 tree_pending 二次走查。
     * 非空/递归目录仍走下面的 TREE 面（子树可留盘续做）。 */
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u && mark_only == 0u &&
        recursive == 0u && dir_live == 0u && dir_has_tree == 0u) {
        stfs_subject_t gone = e.subject;
        uint32_t eoff = 0u;

        /* H-44 P1-1（复审）：长链空目录先把尾链分批缩到 ≤6（此刻目录仍可见，缩尾失败返回错误，
         *   直接重试可续；不再先打 TREE 隐藏），再走一次性 direct kill（最终事务 ≤7 主体/脏片）。
         *   chain_n 来自上面的判空扫描（不额外走链，避免推高 dir_chunk_loads）。 */
        if (ws->chain_n > H44_DIR_KILL_MAX_CHUNKS) {
            rc = dir_chain_shrink_tail(ctx, volume, &gone, H44_DIR_KILL_MAX_CHUNKS, NULL);
            if (rc != STFS_OK) { return rc; }
        }
        memset(&chunk, 0, sizeof(chunk));
        rc = dir_chunk_load(volume, &psubj, ci, buf, &chunk, STFS_DIR_LOAD_REMOVE);
        if (rc != STFS_OK) { return rc; }
        got = chunk.payload_len;
        rc = stfs_meta_dirhead_validate(buf, got, &dh);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes,
                                    dh.entry_cap);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dirview_find(&dv, name, &e, &eoff);
        if (rc != STFS_OK) { return rc; }
        rc = dir_tree_kill_entry(ctx, volume, &psubj, ci, eoff, NULL);
        if (rc != STFS_OK) { return rc; }
        if (ctx->handle_slots != NULL) {
            uint32_t hi;
            for (hi = 0u; hi < ctx->handle_capacity; hi++) {
                stfs_meta_handle_slot_t *s = &ctx->handle_slots[hi];
                if (s->kind != STFS_META_SLOT_NONE &&
                    s->subject.kind == gone.kind &&
                    s->subject.a == gone.a &&
                    s->subject.b == gone.b) {
                    stfs_meta_slot_free(s);
                }
            }
        }
        if (affected != NULL && affected_count != NULL) {
            affected[0] = gone;
            *affected_count = 1u;
        } else if (affected_count != NULL) {
            *affected_count = 1u;
        }
        return STFS_OK;
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u && mark_only == 0u) {
        stfs_meta_tree_delete_result_t td;
        stfs_meta_tree_percolate_result_t pr;
        stfs_subject_t gone = e.subject;
        uint32_t rounds;

        memset(&td, 0, sizeof(td));
        td.struct_size = (uint32_t)sizeof(td);
        rc = dir_tree_delete_core(volume, &psubj, name, &td);
        if (rc != STFS_OK) {
            return rc;
        }
        for (rounds = 0u; rounds < 4096u; rounds++) {
            memset(&pr, 0, sizeof(pr));
            pr.struct_size = (uint32_t)sizeof(pr);
            rc = stfs_meta_tree_percolate(volume, 64u, &pr);
            if (rc != STFS_OK) {
                break;
            }
            if (pr.pending_roots == 0u ||
                (pr.nodes_reclaimed == 0u && pr.roots_evaporated == 0u)) {
                break;
            }
        }
        if (rc != STFS_OK) {
            return rc;
        }
        /* task-17②：kill_entry 提交后已按增量 note_remove 维护父目录索引；这里不再重复
         * note_remove（重复调用找不到行会触发整表作废重建）。 */
        if (ctx->handle_slots != NULL) {
            uint32_t hi;
            for (hi = 0u; hi < ctx->handle_capacity; hi++) {
                stfs_meta_handle_slot_t *s = &ctx->handle_slots[hi];
                if (s->kind != STFS_META_SLOT_NONE &&
                    s->subject.kind == gone.kind && s->subject.a == gone.a &&
                    s->subject.b == gone.b) {
                    stfs_meta_slot_free(s);
                }
            }
        }
        if (affected != NULL && affected_count != NULL) {
            affected[0] = gone;
            *affected_count = 1u;
        } else if (affected_count != NULL) {
            *affected_count = 1u;
        }
        return STFS_OK;
    }
    /* ★ 必须**重读父载荷**：上面的子目录检查调用了 `subject_read`，而 40 的对象读路径会
     * 用到 `ctx->obj_scratch` ⇒ 父目录载荷（`buf`）已被冲掉（本轮实测：随后一律 -6 CORRUPT）。
     * 重读的必须是**条目所在的那一块**（`ci`），不是块 0。 */
    rc = dir_chunk_load(volume, &psubj, ci, buf, &chunk, STFS_DIR_LOAD_REMOVE);
    if (rc != STFS_OK) {
        return rc;
    }
    got = chunk.payload_len;
    rc = stfs_meta_dirhead_validate(buf, got, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes,
                                dh.entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    /*
     * ★ #26（2026-12-09）：先把**主体行**找出来（纯内存查表，不读盘）。真删（下面走 TOMB 的
     *   分支）要在同一次提交里把这一行转 DEAD 并清掉对象指针，否则：
     *     · 行留在 ACTIVE、仍指着文件对象 ⇒ 挂载期 `stfs_meta_alloc_walk_used` 会把它
     *       报成已用（对象 + 映射块 + 每段数据）⇒ 分配器永远不收回这些簇（卷只涨不落）；
     *     · 且每次挂载都要逐行展开这些死文件的文件头与映射块 ⇒ 元数据读随删除次数放大。
     *   对象区间取**行里的权威值**（与回收站清扫同一口径），条目上的 object_cluster 不权威。
     */
    memset(&ws->saved_row, 0, sizeof(ws->saved_row));
    {
        uint32_t ridx = 0u;
        if (stfs_meta_subject_index(ctx, &e.subject, &ridx) == STFS_OK) {
            row = &stfs_meta_ctx_i(ctx)->subject_table.entries[ridx];
            ws->saved_row = *row;   /* task-8 Phase2b：走主体表哈希索引（原全表线性扫） */
        }
    }
    /*
     * B4-②：回收站打开时，**不打空洞墓碑**，改成"保留名字的墓碑"：
     * `FLAG_RECYCLE` + 删除时刻（epoch 秒）记在 `object_cluster`。
     * 语义差异是这次补全的核心——TOMB 之后名字当场丢、数据再也无名字可依；
     * RECYCLE 之后名字/主体/属性槽全在，只是对所有活查询不可见。
     * 递归删除（整棵子树）仍走旧路径：子树恢复涉及逐级重建目录项，本批不做，
     * 如实写在 README/FREEZE 的"未具备"里，不假装目录树也能回收。
     */
    {
        uint32_t rec_en = 0u;
        uint64_t rec_grace = 0u;

        stfs_meta_recycle_effective(ctx, &rec_en, &rec_grace);
        /* grace == 0 = **立即回收**：根本不进回收站（走旧 TOMB 路径）⇒ undelete 必失败。 */
        /* B1.2 F+：Shell 回收站 scope 内（父目录块 flags 带 NO_SOFT_RETAIN）的删除不走软保留；
         * root `$RECYCLE.BIN` 本身另外由名字强制 TOMB（compress 15:58）。 */
        /* 2026-12-21 18:00（实测 B）：`$Recycle.Bin` **根**必须仍走软保留（盘上留 RECYCLE 隐藏条目）。
         *   Shell 只有在盘上该隐藏条目仍在时才会走回收站流程（重新建 bin/SID 并写 $I/$R）；
         *   a35/10ff 把 bin 根改真删后 Shell 直接回退 DeleteFileW(DELETE_ON_CLOSE)。
         *   子树真删仍由 10ff scope 位（父块 $Recycle.Bin 带 NO_SOFT_RETAIN）决定。 */
        if (rec_en != 0u && rec_grace != 0u && recursive == 0u &&
            (stfs_meta_dirhead_flags(buf) & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) == 0u) {
            uint32_t off = 0u;
            uint32_t written;
            int64_t now = stfs_meta_now_ns(ctx);
            uint64_t sec = (now > 0) ? ((uint64_t)now / UINT64_C(1000000000)) : 0u;

            rc = stfs_meta_dirview_find(&dv, name, &e, &off);
            if (rc != STFS_OK) {
                return rc;
            }
            e.flags = (uint16_t)(e.flags | STFS_META_DIRENT_FLAG_RECYCLE);
            e.object_cluster = (sec > UINT64_C(0xFFFFFFFF))
                                   ? 0xFFFFFFFFu
                                   : (uint32_t)sec;   /* 删除时刻（epoch 秒） */
            /* 偏移是**条目区内**偏移 ⇒ 基址必须是条目区起点，不是载荷起点。 */
            written = stfs_meta_dirent_encode(stfs_meta_dirhead_entries(buf) + off,
                                             dv.cap - off, &e);
            if (written == 0u) {
                STFS_RET_CORRUPT();
            }
            stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
            mark_only = 1u;   /* 属性槽保留：条目元数据（名字/大小/时间）留作回收站记录 */
            /* 2026-12-21（B1 软宽限，取代旧硬保留 30 天）：真删时刻即软释放数据簇 ——
             *   · 文件对象簇经提交后的 `stfs_meta_object_release_all_deleted` → host.release_cooled
             *     （驱动软池：明面 free 回升 / 不优先分配 / 紧张可用 / 7d 后归 normal）；
             *   · 行转 DEAD + 清对象指针（重启后 alloc_walk 不再算已用 = 零泄漏）；
             *   · 条目保留 RECYCLE+删除时刻（7d 后 sweep 清条目）；旧 undelete 硬语义废弃。 */
            if ((e.flags & (uint16_t)STFS_META_DIRENT_FLAG_DIR) == 0u) {
                if (row != NULL) {
                    rel_obj = row->obj_cluster;
                    rel_obj_clusters = row->obj_clusters;
                }
                if (rel_obj != 0u && rel_obj_clusters != 0u &&
                    stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
                    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += rel_obj_clusters;
                    rel_obj = 0u;
                    rel_obj_clusters = 0u;
                }
                if (row != NULL && rel_obj != 0u && rel_obj_clusters != 0u) {
                    row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
                    stfs_meta_subject_dead_notify(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
                    row->obj_cluster = 0u;
                    row->obj_clusters = 0u;
                    row->dst_cluster = 0u;
                    row->dst_clusters = 0u;
                    row->cursor = 0u;
                    stfs_meta_subject_dirty_note(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
                    reclaim_object = 1u;
                }
            }
            goto dir_remove_commit;
        }
    }
    /* 打墓碑（保留槽位尺寸；墓碑函数内部自行按名字查找） */
    rc = stfs_meta_dirview_tombstone(&dv, name);
    if (rc != STFS_OK) {
        return rc;
    }
    {
        /* ★ 固化 `entry_bytes` 教训：结构性修改后必须把已用长度写回头 */
        extern void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes);
        stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
    }
    if (mark_only == 0u) {
        /* ★ 释放属性槽（清零该记录 = 空闲）。不释放会让目录**泄漏槽位**：槽满之后再建新项
         * 一律 `-70 NO_SPACE`（本轮实测）。`mark_only != 0` 时按语义**保留**属性（只标记）。 */
        {
            uint32_t dstride = stfs_meta_attr_stride_for_version(dh.version);
            uint32_t slots = (dstride != 0u) ? (dh.attrs_cap / dstride) : 0u;
            if ((uint32_t)e.attrs_slot < slots) {
                /* 2026-12-21（B 段）：槽被清之前把 v2 blob 引用抄下来，提交成功后再回收
                 * （先"盘上不再引用"再"可复用"，与对象簇回收同序）。
                 * hot-stack：olda 由 work 区传入（不再占 impl 栈 256B）。 */
                memset(olda, 0, sizeof(*olda));
                if (stfs_meta_attrs_area_get_v2(buf + dh.attrs_off, dh.attrs_cap, dstride,
                                                (uint32_t)e.attrs_slot, NULL, olda) == STFS_OK) {
                    stfs_meta_attr_v2_blob_get_ref(olda, STFS_META_ATTR_BLOB_SD,
                                                   &rel_sd, &rel_sd_bytes, NULL);
                    stfs_meta_attr_v2_blob_get_ref(olda, STFS_META_ATTR_BLOB_XATTR,
                                                   &rel_xa, &rel_xa_bytes, NULL);
                }
                stfs_meta_attrs_area_clear_any(buf + dh.attrs_off, dh.attrs_cap, dstride,
                                               (uint32_t)e.attrs_slot);
            }
        }
    }
    /*
     * ★ #26（2026-12-09，票「删除不回收空间 + 轮次越多越慢」）：走到这里 = **真删**
     *   （回收站关闭，或宽限 0 ⇒ 立即回收）。改前这里只打 TOMB + 释放属性槽：一个簇都不还，
     *   主体行一律留在 ACTIVE 且仍指着文件对象 ⇒ 两个现象同源：
     *     ① 空间：挂载期分配器只认 `stfs_meta_alloc_walk_used` 报的簇，而这些死文件
     *        （对象头 + 映射块 + 每段数据）一直被报成已用 ⇒ 卷只涨不落；
     *     ② 延迟：每次挂载/分配器重建都要逐行展开它们 ⇒ 元数据读随删除次数放大。
     *   与回收站清扫（`dir_purge_one_impl`）**同一口径**：主体行转 DEAD + 指针清零进同一笔提交，
     *   提交成功之后再经 B10 归还通道交还**整个对象**（对象头 → 映射分片 → 数据游程）。
     *   两条约束（本批不越界）：
     *     · 目录条目**不在这里**回收：目录对象是块链，整链交还要走目录专用入口
     *       （`stfs_meta_tree_delete` / `stfs_meta_tree_percolate` 那条线），本函数不猜；
     *     · **有冻结视图（快照/子卷）就不回收**：快照行可能正指着同一个对象（快照不复制数据，
     *       见 `snapshot.c` 的 `root_cluster`），交还会把快照读到的簇发给别人。这与
     *       `cow.c` 旧像处理同一条纪律（有快照 ⇒ 只记 `orphan_clusters`，不还）；
     *     · `mark_only != 0`（只标记不真删）保持原语义 —— 不摘行、不回收。
     */
    if ((e.flags & (uint16_t)STFS_META_DIRENT_FLAG_DIR) == 0u) {
        if (row != NULL) {
            rel_obj = row->obj_cluster;
            rel_obj_clusters = row->obj_clusters;
        }
        if (mark_only == 0u && rel_obj != 0u && rel_obj_clusters != 0u &&
            stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += rel_obj_clusters;   /* 可见：这批簇因快照暂不回收 */
            rel_obj = 0u;
            rel_obj_clusters = 0u;
        }
        if (mark_only == 0u && row != NULL && rel_obj != 0u && rel_obj_clusters != 0u) {
            row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
            stfs_meta_subject_dead_notify(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
            row->obj_cluster = 0u;
            row->obj_clusters = 0u;
            row->dst_cluster = 0u;
            row->dst_clusters = 0u;
            row->cursor = 0u;
            stfs_meta_subject_dirty_note(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
            reclaim_object = 1u;
        }
    }
dir_remove_commit:
    ws->touch_ready = 0u;
    ws->touch_merged = 0u;
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        /* 写回**条目所在块**的主体（可能不是目录自身 ⇒ 用 chunk.subject） */
        rc = stfs_meta_txn_stage_write(volume, &chunk.subject,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk.subject.a, 0u, 0u, buf, got);
    }
    /* H-42(a)：父目录 mtime touch 合并进同一事务（第 2 个用户槽 = 祖父目录块）。
     * 顺序：先 stage 父目录块（payload 已拷进 stage_memory，obj_scratch 可复用），
     * 再用 dir_scratch 载祖父目录块并推进 modified_ns；任何一步失败只放弃合并
     * （touch_ready=0），删除提交照常（随后 body 仍按旧 best-effort 路径单独 touch）。 */
    if (rc == STFS_OK) {
        uint8_t *tbuf = stfs_meta_ctx_i(ctx)->dir_scratch;
        uint32_t changed = 0u;

        if (dir_touch_parent_prepare(volume, &psubj, tbuf, &ws->touch_gp, &ws->touch_cs,
                                     &ws->touch_got, &ws->touch_dh, &ws->touch_aslot) == STFS_OK &&
            dir_attr_touch_payload(ctx, tbuf, &ws->touch_dh, ws->touch_aslot, 0, &changed) == STFS_OK &&
            changed != 0u) {
            if (stfs_meta_txn_stage_write(volume, &ws->touch_cs, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                          (uint64_t)ws->touch_cs.a, 0u, 0u, tbuf,
                                          ws->touch_got) == STFS_OK) {
                ws->touch_ready = 1u;
            }
        }
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);   /* 错误路径必须收尾（同 dir_create 的教训） */
        if (row != NULL) {
            *row = ws->saved_row;                /* 提交失败：内存镜像回滚（盘上没变） */
        }
        return rc;
    }
    if (ws->touch_ready != 0u) {
        ws->touch_merged = 1u;
        /* 与 dir_touch_subj_core 同口径结转链长缓存（两者链长均未变） */
        stfs_meta_dir_chain_cache_carry(ctx, &ws->touch_gp);
        if (psubj.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && psubj.b == 0u) {
            stfs_meta_dir_chain_cache_carry(ctx, &psubj);
        }
    }
    /* 盘上已经不再引用这个对象（条目与主体行都落了盘），**这才**把簇交给分配器。
     * 顺序与回收站清扫逐条一致：先「不再引用」，再「可复用」。 */
    if (reclaim_object != 0u && rel_obj != 0u && rel_obj_clusters != 0u) {
        (void)stfs_meta_object_release_all_deleted(volume, rel_obj, rel_obj_clusters,
                                                   e.subject.a);
    }
    /* 属性 blob 引用同样在提交成功后回收（快照/批守卫由 release_ref 内部判，不提前放）。 */
    if (rel_sd != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_sd, rel_sd_bytes); }
    if (rel_xa != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_xa, rel_xa_bytes); }
    /* ★2026-12-03：条目已改（TOMB 或 RECYCLE）⇒ 父目录的目录名索引作废（**提交成功之后**）。
     *   本函数是 rm 与 remove_subject 的**同一实现**（后者只是先按主体找到父目录再调进来），
     *   所以清单里的两个入口在这里只有一个钩子——多一个钩子只会多一次无效的清标志。 */
#ifndef STFS_DIR_IDX_MUT_REMOVE
    stfs_meta_dir_index_note_remove(ctx, &psubj, e.subject.a, e.attrs_slot);
#endif
    /* 释放该对象的句柄槽（若有）—— 按主体匹配，只动本层自己的槽表 */
    if (ctx->handle_slots != NULL) {
        uint32_t i;
        for (i = 0u; i < ctx->handle_capacity; i++) {
            stfs_meta_handle_slot_t *s = &ctx->handle_slots[i];
            if (s->kind != STFS_META_SLOT_NONE &&
                s->subject.kind == e.subject.kind &&
                s->subject.a == e.subject.a &&
                s->subject.b == e.subject.b) {
                stfs_meta_slot_free(s);
            }
        }
    }
    (void)mark_only;                          /* mark_only 与完整墓碑在当前实现下同路径 */
    if (affected != NULL && affected_count != NULL) {
        affected[0] = e.subject;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

/* 删除入口：把 childbuf/acc 放进工作区，再进 5216B→~500B 的实现。
 * H-27：rm/整目录删除在提交后手工归还旧文件对象+属性 blob，且可能走多次提交/无界目录链 ⇒
 *   入口强制同步 D/E（cg_suspend=1 并先关闭已有 pending 组），彻底消除提前释放旧簇的窗口。 */
static stfs_status_t dir_remove_entry_body(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                           stfs_subject_t psubj, const char *name,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count);
static stfs_status_t dir_remove_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                      stfs_subject_t psubj, const char *name,
                                      uint32_t recursive, uint32_t mark_only,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    uint32_t saved_suspend = 0u;
    stfs_status_t brc, rrc;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    brc = stfs_meta_cg_force_sync_begin(ctx, &saved_suspend);
    if (brc != STFS_OK) {
        stfs_meta_cg_force_sync_end(ctx, saved_suspend);
        return brc;
    }
    rrc = dir_remove_entry_body(ctx, volume, psubj, name, recursive, mark_only, affected, affected_count);
    stfs_meta_cg_force_sync_end(ctx, saved_suspend);
    return rrc;
}
static stfs_status_t dir_remove_entry_body(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                           stfs_subject_t psubj, const char *name,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count)
{
    dir_remove_work_t *ws;
    uint32_t mark, merged = 0u;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    mark = stfs_meta_ctx_i(ctx)->work_used;
    ws = (dir_remove_work_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*ws));
    if (ws == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /* H-42(a) P1（lib-fix2 复审）：工作区跨调用复用，而空目录直删/整树删除等 early-return
     *   路径不进 dir_remove_commit、不写 touch_merged。这里不先清零就会读到上一次普通文件
     *   删除留下的 touch_merged=1 ⇒ 本次错误跳过 dir_touch_parent_subj，父目录 mtime 不前进。
     *   只清 H-42(a) 的 touch 状态（缓冲/acc 在 impl 内先写后用；childbuf 4KiB 不清避免热路径成本）。 */
    ws->touch_ready = 0u;
    ws->touch_merged = 0u;
    ws->touch_aslot = 0u;
    ws->touch_got = 0u;
    memset(&ws->touch_gp, 0, sizeof(ws->touch_gp));
    memset(&ws->touch_cs, 0, sizeof(ws->touch_cs));
    memset(&ws->touch_dh, 0, sizeof(ws->touch_dh));
    rc = dir_remove_entry_impl(ctx, volume, psubj, name, recursive, mark_only,
                               affected, affected_count, ws->acc, ws->childbuf,
                               &ws->attr_tmp, ws);
    merged = ws->touch_merged;
    stfs_meta_ctx_i(ctx)->work_used = mark;
    /* ★oldtix2 残① + oldtix4：删除成功（不论调用方是 dir_remove 还是 dir_remove_subject）⇒
     *   父目录 modified_ns 前进（按父主体定位；best-effort，不改删除结果）。
     *   H-42(a)：简单删除已把 touch 并入同一提交（merged=1）⇒ 不再单独提交；只有
     *   根目录/旧卷无 R9 指针/槽或读失败降级时才走旧 best-effort 独立 touch。 */
    if (rc == STFS_OK && merged == 0u) {
        (void)dir_touch_parent_subj(volume, &psubj, 0);
    }
    return rc;
}


/* ==========================================================================
 * § B4-②  回收站：参数 / 墓碑定位 / 恢复 / 列举 / 清扫
 * ==========================================================================
 * 2026-12-21（取代 2026-10-22 的 30 天硬保留）：软宽限 7 天 —— 删除即软释放数据簇（明面 free 回升），
 * 期满或手动清空才真正落盘回收。」
 *
 * 落地口径（逐条与裁定对齐，不留灰区）：
 *   · 默认开启：ctx->recycle.struct_size == 0 ⇒ enabled = 1、grace = 7 天（软保留，不挡分配）；
 *   · 可调：调用方在**挂载前**填 ctx->recycle（或 stfs_meta_recycle_configure）；
 *   · 0 = 立即回收：此时 rm **完全不进回收站**（走旧的 TOMB 路径，名字当场消失、
 *     数据在随后的回收里交还）⇒ undelete 必然 NOT_FOUND（这就是负对照）；
 *   · 期满/手动清空才落盘：只有 sweep（force=0 过期 / force=1 清空）才把条目落成
 *     TOMB **并**把对象簇交还宿主分配器（host.free_clusters）。
 *   · 递归删除不进回收站（整棵子树恢复要逐级重建，本批不做，如实登记"未具备"）。
 * ========================================================================== */

stfs_status_t stfs_meta_recycle_configure(stfs_meta_context_t *ctx,
                                          const stfs_meta_recycle_config_t *cfg)
{
    if (ctx == NULL || cfg == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (cfg->struct_size != 0u &&
        cfg->struct_size < (uint32_t)sizeof(stfs_meta_recycle_config_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (cfg->reserved0 != 0u) {
        return STFS_ERR_INVALID_ARG;      /* 保留位非 0：不认识的东西不猜 */
    }
    ctx->recycle = *cfg;
    if (ctx->recycle.struct_size == 0u) {
        ctx->recycle.struct_size = (uint32_t)sizeof(stfs_meta_recycle_config_t);
    }
    return STFS_OK;
}

void stfs_meta_recycle_effective(const stfs_meta_context_t *ctx, uint32_t *enabled,
                                 uint64_t *grace_seconds)
{
    if (ctx == NULL || ctx->recycle.struct_size == 0u) {
        /* 未配置 = 默认：开启 + 7 天软保留（2026-12-21）。 */
        if (enabled != NULL) {
            *enabled = 1u;
        }
        if (grace_seconds != NULL) {
            *grace_seconds = STFS_META_RECYCLE_DEFAULT_GRACE_SECONDS;
        }
        return;
    }
    if (enabled != NULL) {
        *enabled = (ctx->recycle.enabled != 0u) ? 1u : 0u;
    }
    if (grace_seconds != NULL) {
        *grace_seconds = ctx->recycle.grace_seconds;
    }
}

/** 删除时刻（epoch 秒）→ ns；条目上的 u32 秒是"已删除"的唯一时间凭据。 */
static uint64_t dir_recycle_deleted_ns(const stfs_meta_dirent_t *e)
{
    return (uint64_t)e->object_cluster * UINT64_C(1000000000);
}

/** 条目的属性记录（属性区在**父目录载荷**里；拿不到就返回 NOT_FOUND，不猜）。 */
static stfs_status_t dir_recycle_attrs(const uint8_t *buf,
                                       const stfs_meta_dir_head_t *dh,
                                       const stfs_meta_dirent_t *e,
                                       stfs_file_attrs_t *out)
{
    uint32_t stride = stfs_meta_attr_stride_for_version(dh->version);
    uint32_t slots = (stride != 0u) ? (dh->attrs_cap / stride) : 0u;

    if (stride == 0u || (uint32_t)e->attrs_slot >= slots) {
        return STFS_ERR_NOT_FOUND;
    }
    return stfs_meta_attrs_area_get_any(buf + dh->attrs_off, dh->attrs_cap, stride,
                                        (uint32_t)e->attrs_slot, out);
}

/**
 * 在父目录的整条块链里找**回收站条目**（活查询永远看不见它们）。
 *
 * 匹配规则：给了 name 按名字（折叠比较）；只给 file_id 就比属性记录里的 file_id。
 * 都不给 ⇒ INVALID_ARG（"猜一个"是这类恢复接口最坏的错法）。
 */
static stfs_status_t dir_recycle_locate(stfs_handle_t volume,
                                        const stfs_subject_t *psubj,
                                        const char *name, uint64_t file_id,
                                        uint8_t *buf, dir_chunk_t *out_chunk,
                                        stfs_meta_dir_head_t *out_dh,
                                        stfs_meta_dirent_t *out_e, uint32_t *out_off)
{
    int32_t count = dir_chain_manifest(volume, psubj, NULL, 0u, NULL);
    uint32_t i;

    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    for (i = 0u; i < (uint32_t)count; i++) {
        dir_chunk_t c;
        stfs_meta_dir_head_t dh;
        stfs_meta_dirview_t dv;
        stfs_meta_dirent_t e;
        uint32_t cursor = 0u;
        uint32_t off = 0u;
        stfs_status_t rc = dir_chunk_load(volume, psubj, i, buf, &c, STFS_DIR_LOAD_RECYCLE);

        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirhead_validate(buf, c.payload_len, &dh);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes,
                                    dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        while (stfs_meta_dirview_next_raw(&dv, &cursor, &e, &off) == STFS_OK) {
            uint32_t match = 0u;

            if ((e.flags & STFS_META_DIRENT_FLAG_RECYCLE) == 0u) {
                continue;
            }
            if (name != NULL) {
                uint32_t want_len = 0u;

                while (name[want_len] != '\0') { want_len++; }
                /* decode 的名字是**借用、非 NUL 终止**：必须按 name_len 比较，
                 * 否则会越过条目边界（name_len % 4 == 0 时无填充 0）。 */
                match = (stfs_meta_name_fold_eq_n(e.name, (uint32_t)e.name_len,
                                                  name, want_len) == 1u) ? 1u : 0u;
            } else if (file_id != 0u) {
                stfs_file_attrs_t a;

                memset(&a, 0, sizeof(a));
                if (dir_recycle_attrs(buf, &dh, &e, &a) == STFS_OK &&
                    (uint64_t)a.file_id == file_id) {
                    match = 1u;
                }
            }
            if (match != 0u) {
                *out_chunk = c;
                *out_dh = dh;
                *out_e = e;
                *out_off = off;
                return STFS_OK;
            }
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/** 把一块目录载荷（原地改过的）提交回去。 */
static stfs_status_t dir_recycle_commit_chunk(stfs_handle_t volume,
                                              const dir_chunk_t *chunk, uint8_t *buf)
{
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    stfs_status_t rc;

    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &chunk->subject,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk->subject.a, 0u, 0u, buf,
                                       chunk->payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
    }
    return rc;
}

/* ==========================================================================
 * B1.2 F+（2026-12-21 16:05）：Shell 回收站命名空间 scope 位维护
 * ==========================================================================
 * 盘上记在目录块头 flags 的 STFS_META_DIR_FLAG_NO_SOFT_RETAIN（bit16；同目录链所有块）。
 * 删除路径（dir_remove_entry_impl）按**父目录命中块**的该位决定是否绕过 B1.1 软保留。
 * 这里提供：单目录全链设/清 + 目录子树迭代设/清（目录 rename 跨进/跨出 scope 用）。
 * best-effort：rename 已提交后调用；失败最多退回 B1.1 软保留（不损坏数据），不改变改名结果。
 */

/** 单目录：把整条链每一块头 flags 的 scope 位设成 set（只改标志位，其它 bits 保留）。 */
static stfs_status_t dir_scope_flag_one(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                        uint32_t set)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint8_t *buf;
    int32_t count;
    uint32_t ci;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL || dsubj == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;
    count = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
    if (count < 0) {
        return (stfs_status_t)count;
    }
    for (ci = 0u; ci < (uint32_t)count; ci++) {
        dir_chunk_t c;
        stfs_meta_dir_head_t dh;
        uint32_t f, nf;

        rc = dir_chunk_load(volume, dsubj, ci, buf, &c, STFS_DIR_LOAD_OTHER);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirhead_validate(buf, c.payload_len, &dh);
        if (rc != STFS_OK) {
            return rc;
        }
        (void)dh;
        f = stfs_meta_dirhead_flags(buf);
        nf = (set != 0u) ? (f | STFS_META_DIR_FLAG_NO_SOFT_RETAIN)
                         : (f & ~STFS_META_DIR_FLAG_NO_SOFT_RETAIN);
        if (nf != f) {
            stfs_meta_dirhead_set_flags(buf, nf);
            rc = dir_recycle_commit_chunk(volume, &c, buf);
            if (rc != STFS_OK) {
                return rc;
            }
        }
    }
    return STFS_OK;
}

#define DIR_SCOPE_MAX_PENDING 64u

/** 目录子树：迭代栈（先序）把 root 及所有活子目录的整条链设/清 scope 位。 */
static void dir_scope_flag_subtree(stfs_handle_t volume, const stfs_subject_t *root, uint32_t set)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t *pend;            /* H-37：ctx->dir_scratch（原栈 2560 B） */
    uint32_t sp = 0u;

    if (ctx == NULL || root == NULL || ctx->obj_scratch == NULL ||
        ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return;
    }
    pend = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;
    pend[sp++] = *root;
    while (sp != 0u) {
        stfs_subject_t dsubj = pend[--sp];
        uint8_t *buf = ctx->obj_scratch;
        int32_t count;
        uint32_t ci;

        (void)dir_scope_flag_one(volume, &dsubj, set);
        count = dir_chain_manifest(volume, &dsubj, NULL, 0u, NULL);
        if (count < 0) {
            continue;
        }
        for (ci = 0u; ci < (uint32_t)count; ci++) {
            dir_chunk_t c;
            stfs_meta_dir_head_t dh;
            stfs_meta_dirview_t dv;
            stfs_meta_dirent_t e;
            uint32_t cur = 0u;

            if (dir_chunk_load(volume, &dsubj, ci, buf, &c, STFS_DIR_LOAD_SUBJ_SCAN) != STFS_OK) {
                continue;
            }
            if (stfs_meta_dirhead_validate(buf, c.payload_len, &dh) != STFS_OK) {
                continue;
            }
            if (stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf),
                                       dh.entry_bytes, dh.entry_cap) != STFS_OK) {
                continue;
            }
            while (stfs_meta_dirview_next(&dv, &cur, &e) == STFS_OK) {
                if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u &&
                    sp < DIR_SCOPE_MAX_PENDING) {
                    pend[sp++] = e.subject;
                }
            }
        }
    }
}

/** rename 后：目录在 scope 内的状态变了才递归设/清子树。 */
static void dir_scope_flag_on_rename(stfs_handle_t volume, const stfs_subject_t *subject,
                                     uint32_t is_dir, uint32_t have, uint32_t want)
{
    if (is_dir != 0u && have != want) {
        dir_scope_flag_subtree(volume, subject, want);
    }
}

static void dir_recycle_fill_entry(stfs_meta_recycle_entry_t *out,
                                   const stfs_meta_dirent_t *e,
                                   const stfs_subject_t *parent, uint64_t file_id,
                                   int64_t now_ns, uint64_t grace_seconds)
{
    uint64_t deleted_ns = dir_recycle_deleted_ns(e);

    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->is_dir = ((e->flags & STFS_META_DIRENT_FLAG_DIR) != 0u) ? 1u : 0u;
    out->subject = e->subject;
    out->parent = *parent;
    out->deleted_at_ns = deleted_ns;
    out->file_id = file_id;
    out->flags = e->flags;
    {
        uint32_t nlen = (uint32_t)e->name_len;

        /* decode 已保证 name_len ≤ STFS_META_MAX_NAME_BYTES；这里再夹一次纯属防御，
         * 若真的越界说明上游坏了，此处**只**保证不越界读，不掩盖坏长度（decode 会拒）。 */
        if (nlen > STFS_META_MAX_NAME_BYTES) {
            nlen = STFS_META_MAX_NAME_BYTES;
        }
        memset(out->name, 0, sizeof(out->name));
        memcpy(out->name, e->name, nlen);      /* 有界：按实际 name_len，不固定 765 B */
    }
    {
        uint64_t grace_ns = grace_seconds * UINT64_C(1000000000);
        int64_t used = (now_ns > 0) ? ((int64_t)deleted_ns + (int64_t)grace_ns - now_ns)
                                    : (int64_t)grace_ns;

        out->grace_remaining_ns = used;
    }
}

stfs_status_t stfs_meta_dir_undelete(stfs_handle_t volume, stfs_handle_t parent,
                                     const char *name, uint64_t file_id,
                                     stfs_meta_recycle_entry_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_subject_t psubj;
    dir_chunk_t chunk;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    uint32_t off = 0u;
    uint32_t rec_en = 0u;
    uint64_t rec_grace = 0u;
    int64_t now_ns;
    stfs_status_t rc;

    if (name == NULL && file_id == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    stfs_meta_recycle_effective(ctx, &rec_en, &rec_grace);
    if (rec_en == 0u) {
        return STFS_ERR_NOT_FOUND;   /* 回收站关着：没有可恢复的东西 */
    }
    rc = stfs_meta_dir_parent_subject(volume, parent, &psubj);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★同名双活项防护：活目录里已有同名项 ⇒ 拒绝（删除只标 RECYCLE，活查询看不见它，
     *   于是同名新项可以建出来；此时按名字 undelete 会把旧项恢复成“第二个同名活项”）。
     *   调用方要覆盖，必须先显式删掉活项（让意图可见），本层不按名字猜。 */
    if (name != NULL) {
        stfs_meta_dirent_t live;
        uint32_t live_chunk = 0u;

        memset(&live, 0, sizeof(live));
        rc = stfs_meta_dir_find_entry(volume, &psubj, name, &live, &live_chunk,
                                      ctx->obj_scratch);
        if (rc == STFS_OK) {
            return STFS_ERR_ALREADY_EXISTS;   /* 活目录已有同名项 ⇒ 拒绝，不制造双活 */
        }
        if (rc != STFS_ERR_NOT_FOUND) {
            return rc;
        }
    }
    rc = dir_recycle_locate(volume, &psubj, name, file_id, ctx->obj_scratch, &chunk, &dh, &e,
                            &off);
    if (rc != STFS_OK) {
        return rc;
    }
    /* ★按 file_id 恢复也必须查同名：名字是被恢复条目自己的属性，不是调用方式决定的。
     *   （同一不变量有两条入口，只堵一条等于没堵。）用独立缓冲查，避免冲掉 locate 的 chunk。 */
    if (name == NULL) {
        char nm[STFS_META_MAX_NAME_BYTES + 1u];
        stfs_meta_dirent_t live;
        uint32_t live_chunk = 0u;
        uint8_t *lbuf = stfs_meta_ctx_i(ctx)->dir_scratch;   /* H-37：原栈 4088 B */

        if (e.name == NULL || e.name_len == 0u ||
            (uint32_t)e.name_len > (uint32_t)STFS_META_MAX_NAME_BYTES) {
            STFS_RET_CORRUPT();
        }
        memcpy(nm, e.name, (size_t)e.name_len);
        nm[e.name_len] = '\0';
        memset(&live, 0, sizeof(live));
        rc = stfs_meta_dir_find_entry(volume, &psubj, nm, &live, &live_chunk, lbuf);
        if (rc == STFS_OK) {
            return STFS_ERR_ALREADY_EXISTS;
        }
        if (rc != STFS_ERR_NOT_FOUND) {
            return rc;
        }
    }
    now_ns = stfs_meta_now_ns(ctx);
    {
        uint64_t deleted_ns = dir_recycle_deleted_ns(&e);
        uint64_t grace_ns = rec_grace * UINT64_C(1000000000);

        if (now_ns > 0 && (uint64_t)now_ns >= deleted_ns &&
            (uint64_t)now_ns - deleted_ns > grace_ns) {
            /* 宽限外：**如实拒绝**（不许静默成功，也不许"恢复了但数据已被回收"）。 */
            return STFS_ERR_NOT_FOUND;
        }
    }
    /* 2026-12-30（#20：honest 口径）：软宽限删除在删除时刻已把文件对象交还分配器、
     *   主体行置 DEAD/清指针（见本文件 dir_remove_entry 的 RECYCLE 分支），条目本身
     *   只剩名字/属性槽记录。清 RECYCLE 位只能恢复一个指向空对象的“活条目”，
     *   那是假成功。无法保真恢复 ⇒ 如实返回 NOT_SUPPORTED；不改条目、不动回收站记录，
     *   留给 sweep 按期清扫。宽限外/不存在仍按上面口径返回 NOT_FOUND。 */
    (void)out;
    (void)file_id;
    (void)off;
    (void)chunk;
    (void)dh;
    return STFS_ERR_NOT_SUPPORTED;
}

/** 回收站命中的内部记录（清扫要先"收齐再动"，边遍历边改会踩同一块载荷）。 */
#define DIR_RECYCLE_MAX_HITS 32u
typedef struct dir_recycle_hit {
    stfs_subject_t parent;
    uint32_t       chunk_index;   /* 回读用：不持有名字字节（避免 32×766 B 栈） */
    uint32_t       entry_off;
    uint16_t       name_len;
    uint16_t       flags;
    uint64_t       deleted_ns;
} dir_recycle_hit_t;

/**
 * 遍历本卷**所有目录**（根目录 + 主体表里 kind = FOLDER_LOG 的行）的每一个回收项。
 *
 * 为什么要走主体表而不是"从根目录递归"：递归要读每一层的载荷且可能很深的树；
 * 主体表是**盘上唯一的目录全集**（行里有对象位置），一维扫描更短也更不容易漏。
 * `fn` 返回非 OK 即中止（错误原样上浮，不吞）。
 */
typedef stfs_status_t (*dir_recycle_visit_fn)(void *cookie, const stfs_subject_t *parent,
                                            uint32_t chunk_index, uint32_t entry_off,
                                              const stfs_meta_dirent_t *e,
                                              const stfs_file_attrs_t *attrs,
                                              int64_t now_ns);

static stfs_status_t dir_walk_entries(stfs_handle_t volume, uint16_t mask,
                                     dir_recycle_visit_fn fn, void *cookie,
                                     uint32_t *out_considered)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
#define DIR_RECYCLE_MAX_DIRS 64u
    stfs_subject_t *dirs;            /* H-37：ctx->dir_scratch（原栈 2560 B） */
    uint32_t ndirs = 0u;
    uint32_t i;
    int64_t now_ns;
    stfs_status_t rc;

    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    dirs = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;
    now_ns = stfs_meta_now_ns(ctx);
    ndirs = 0u;
    dirs[ndirs++] = dir_root_subject();
    for (i = 0u; i < stfs_meta_ctx_i(ctx)->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

        if (stfs_meta_dir_row_is_directory(row) == 0) {
            /* 只走**真目录**：块主体 kind 相同、但 a 带 2^62 位，必须排除（P1 根因，见 meta_internal.h 该谓词） */
            continue;
        }
        if (row->subject.a == 0u && row->subject.b == 0u) {
            continue;   /* 根目录：上面已经放进去了（主体表里可能有它的行，别数两遍） */
        }
        if (ndirs >= (uint32_t)DIR_RECYCLE_MAX_DIRS) {
            break;
        }
        dirs[ndirs++] = row->subject;
    }
    for (i = 0u; i < ndirs; i++) {
        int32_t chunks = dir_chain_manifest(volume, &dirs[i], NULL, 0u, NULL);
        uint32_t c;

        if (chunks < 0) {
            return (stfs_status_t)chunks;    /* 原样上浮具体码 */
        }
        for (c = 0u; c < (uint32_t)chunks; c++) {
            dir_chunk_t chunk;
            stfs_meta_dir_head_t dh;
            stfs_meta_dirview_t dv;
            stfs_meta_dirent_t e;
            uint32_t cursor = 0u;
            uint32_t off = 0u;

            rc = dir_chunk_load(volume, &dirs[i], c, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_WALK_ENTRIES);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                        dh.entry_bytes, dh.entry_cap);
            if (rc != STFS_OK) {
                return rc;
            }
            while (stfs_meta_dirview_next_raw(&dv, &cursor, &e, &off) == STFS_OK) {
                stfs_file_attrs_t attrs;

                if ((e.flags & mask) == 0u) {
                    continue;
                }
                memset(&attrs, 0, sizeof(attrs));
                (void)dir_recycle_attrs(ctx->obj_scratch, &dh, &e, &attrs);
                if (out_considered != NULL) {
                    *out_considered += 1u;
                }
                rc = fn(cookie, &dirs[i], c, off, &e, &attrs, now_ns);
                if (rc != STFS_OK) {
                    return rc;
                }
            }
        }
    }
    return STFS_OK;
}

/* 回收站口径：只把 RECYCLE 条目交给访问者（裁定 1 的整树渗透另用 mask = TREE）。 */
static stfs_status_t dir_recycle_walk(stfs_handle_t volume, dir_recycle_visit_fn fn,
                                      void *cookie, uint32_t *out_considered)
{
    return dir_walk_entries(volume, (uint16_t)STFS_META_DIRENT_FLAG_RECYCLE, fn, cookie,
                            out_considered);
}

/* —— list 的访问者：填调用方数组 —— */
typedef struct dir_recycle_list_ctx {
    stfs_meta_recycle_entry_t *out;
    uint32_t                   cap;
    uint32_t                   need;
    uint64_t                   grace_seconds;
} dir_recycle_list_ctx_t;

static stfs_status_t dir_recycle_list_visit(void *cookie, const stfs_subject_t *parent,
                                            uint32_t chunk_index, uint32_t entry_off,
                                            const stfs_meta_dirent_t *e,
                                            const stfs_file_attrs_t *attrs, int64_t now_ns)
{
    dir_recycle_list_ctx_t *lc = (dir_recycle_list_ctx_t *)cookie;

    (void)chunk_index;
    (void)entry_off;

    if (lc->need < lc->cap) {
        dir_recycle_fill_entry(&lc->out[lc->need], e, parent, (uint64_t)attrs->file_id,
                               now_ns, lc->grace_seconds);
    }
    lc->need += 1u;
    return STFS_OK;
}

stfs_status_t stfs_meta_recycle_list(stfs_handle_t volume, stfs_meta_recycle_entry_t *out,
                                     uint32_t cap, uint32_t *count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    dir_recycle_list_ctx_t lc;
    uint64_t rec_grace = 0u;
    uint32_t considered = 0u;
    stfs_status_t rc;

    if (ctx == NULL || count == NULL || (out == NULL && cap != 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    stfs_meta_recycle_effective(ctx, NULL, &rec_grace);
    memset(&lc, 0, sizeof(lc));
    lc.out = out;
    lc.cap = cap;
    lc.grace_seconds = rec_grace;
    rc = dir_recycle_walk(volume, dir_recycle_list_visit, &lc, &considered);
    *count = lc.need;
    if (rc != STFS_OK) {
        return rc;
    }
    if (lc.need > cap) {
        return STFS_ERR_BUFFER_TOO_SMALL;   /* 真值已给出：*count 比 cap 大 */
    }
    return STFS_OK;
}

/* —— sweep 的访问者：先收齐（最多 32 条），再逐条真正回收 —— */
typedef struct dir_recycle_sweep_ctx {
    dir_recycle_hit_t hits[DIR_RECYCLE_MAX_HITS];
    uint32_t           nhits;
    uint32_t           more;
    uint64_t           grace_seconds;
    stfs_meta_recycle_result_t *res;
} dir_recycle_sweep_ctx_t;

static stfs_status_t dir_recycle_sweep_visit(void *cookie, const stfs_subject_t *parent,
                                             uint32_t chunk_index, uint32_t entry_off,
                                             const stfs_meta_dirent_t *e,
                                             const stfs_file_attrs_t *attrs, int64_t now_ns)
{
    dir_recycle_sweep_ctx_t *sc = (dir_recycle_sweep_ctx_t *)cookie;
    uint64_t deleted_ns = dir_recycle_deleted_ns(e);

    (void)attrs;
    (void)now_ns;
    if (sc->nhits >= DIR_RECYCLE_MAX_HITS) {
        sc->more = 1u;             /* 本轮装不下：如实说"还有"，下一轮继续 */
        return STFS_OK;
    }
    memset(&sc->hits[sc->nhits], 0, sizeof(sc->hits[sc->nhits]));
    sc->hits[sc->nhits].parent = *parent;
    sc->hits[sc->nhits].chunk_index = chunk_index;
    sc->hits[sc->nhits].entry_off = entry_off;
    sc->hits[sc->nhits].name_len = e->name_len;
    sc->hits[sc->nhits].deleted_ns = deleted_ns;
    sc->hits[sc->nhits].flags = e->flags;
    sc->nhits += 1u;
    return STFS_OK;
}

/** 真正回收一条：落 TOMB + 主体行 DEAD + 对象簇交还宿主。 */
/*
 * ==========================================================================
 * ★ task-197（2026-12-16）：回收站清扫的「逐条提交」包成一个批
 * ==========================================================================
 * 为什么落在这里（**产品路径可达性要用调用链证明，不能靠直觉**）：
 *   Windows 驱动的 `WinRecycleSweepOnce()`（`stfs_win.c:7281-7310`，worker 每
 *   `RecycleSweepIntervalMs`＝5 min 一拍）→ `api->recycle_sweep(vol, 0)`（`stfs_win.c:7302`）
 *   → 本包 `stfs_meta_recycle_sweep()` → 本文件的 `dir_sweep_impl()` 逐条循环。
 *   一轮最多 `DIR_RECYCLE_MAX_HITS`(32) 条 ⇒ 改前是 **32 笔提交 + 32 次屏障**
 *   （写入耐久性默认开启后 64 次），而每笔真正要写的只有「这一条的目录块版本」。
 *
 * 批消灭的正是**共享的那一半**（主体表根索引 + 脏分片 + 提交点 + 顺序屏障），
 * 与 task-157 的边界文档逐条一致：每条仍是「用户对象（目录块）+ 主体表镜像」，
 * 不含结构变更 / 移交 / 表类对象 ⇒ 形状上可进批（`stfs_meta_batch_can_defer`）。
 *
 * 两条纪律（Lead 2026-12-16 的条件①、②）：
 *   ① **释放必须在 `batch_end` 之后**：批内提交点还没落，盘上版本仍指着这些簇（判据 157-J1）。
 *      批内只把「待放」记进 `pend[]`，`batch_end` **成功之后**才调
 *      `stfs_meta_object_release_all_deleted()`。守卫在簇归还的**唯一**入口
 *      （`cow.c::stfs_meta_object_release_deleted`）：批开着时它零释放并计数，绝不提前放。
 *   ② **失败全有或全无**：一批 K 条要么全可见、要么全不可见（`batch_abort` 回滚 + 镜像重载）。
 *      回收项本身幂等（RECYCLE 标志还在 ⇒ 下一轮还能再收）⇒ 重跑安全。
 *
 * 容量账（可证，不是"大概够"）：
 *   · 对象：每条 1 个（目录块版本）⇒ K ≤ `STFS_META_BATCH_MAX_OBJECTS`(8) ✓
 *   · 脏行：每条最多 2 行（块版本 1 + 子主体行转 DEAD 1）；同一行多次改动只算 1 行
 *     ⇒ 脏片 ≤ 脏行 ≤ 2K。取 K=4 ⇒ ≤8 = `STFS_META_SUBJECT_DIRTY_MAX` 的上限
 *     （契约是「**超过** 8 片」才拒 ⇒ 恰好 8 片合法、不越界）。
 *
 * 开不成批不是错误（引用计数表开着 / 登记表满 / 只读）⇒ 退回逐条提交 = 今天逐字行为。
 * 批是性能与耐久性形状，**不是正确性前提**。
 * ==========================================================================
 */
#define DIR_PURGE_BATCH_MAX 4u

typedef struct dir_purge_pending {
    stfs_cluster_t cluster;
    uint32_t       clusters;
    uint64_t       file_id;   /* 归还脚印的身份（与删除事件同一个 id 口径） */
} dir_purge_pending_t;

typedef struct dir_purge_batch {
    stfs_handle_t       volume;
    uint32_t            open;    /* 1 = 批开着（begin 成功） */
    uint32_t            items;   /* 批内已并入的条数（= 批内提交笔数） */
    uint32_t            pend_n;  /* 待释放条数（batch_end 之后才放） */
    dir_purge_pending_t pend[DIR_PURGE_BATCH_MAX];
} dir_purge_batch_t;

/* 不变量：`pend_n <= items <= DIR_PURGE_BATCH_MAX`（flush 后两者一起清零）。 */

/** 开批（开不成 ⇒ `open = 0`，调用方照旧逐条提交）。 */
static void dir_purge_batch_open(dir_purge_batch_t *pb, stfs_handle_t volume)
{
    memset(pb, 0, sizeof(*pb));
    pb->volume = volume;
    if (stfs_meta_batch_begin(volume, 0u, NULL) == STFS_OK) {
        pb->open = 1u;
    }
}

/**
 * 收批：`batch_end` 落提交点（+ 屏障）**成功之后**才放簇。
 * 失败 ⇒ 整批已由 `batch_end` 回滚、镜像重载到盘上 ⇒ 待放清单**直接丢弃**
 * （那些对象仍被盘上版本引用着，一个都不能放）。
 */
static stfs_status_t dir_purge_batch_flush(dir_purge_batch_t *pb, uint64_t *out_released)
{
    stfs_status_t rc;
    uint32_t i;

    if (pb->open == 0u) {
        return STFS_OK;   /* 没批：pend[] 必然为空（见 purge 的推迟判据） */
    }
    pb->open = 0u;
    rc = stfs_meta_batch_end(pb->volume, NULL);
    if (rc != STFS_OK) {
        pb->pend_n = 0u;
        pb->items = 0u;
        return rc;
    }
    for (i = 0u; i < pb->pend_n; i++) {
        uint64_t rel = stfs_meta_object_release_all_deleted(pb->volume, pb->pend[i].cluster,
                                                            pb->pend[i].clusters,
                                                            pb->pend[i].file_id);
        if (out_released != NULL) {
            *out_released += rel;
        }
    }
    pb->pend_n = 0u;
    pb->items = 0u;
    return STFS_OK;
}

/** 放弃本批（错误路径）：整批作废，**一个簇都不放**。 */
static void dir_purge_batch_discard(dir_purge_batch_t *pb)
{
    if (pb->open != 0u) {
        (void)stfs_meta_batch_abort(pb->volume);
    }
    pb->open = 0u;
    pb->pend_n = 0u;
    pb->items = 0u;
}

/** 真正回收一条：落 TOMB + 主体行 DEAD + 对象簇交还宿主（批开着时只排队）。 */
static stfs_status_t dir_purge_one_impl(stfs_handle_t volume,
                                          const stfs_subject_t *psubj, uint32_t chunk_index,
                                          uint32_t entry_off, uint64_t *out_clusters,
                                          dir_purge_batch_t *pb);

/* 释放窗口：与 stfs_meta_dir_remove 同形（purge 也写事务对象，也会被保留线挡死）。
 * H-27：回收站清扫在提交后手工归还对象簇/blob（且 sweep 会循环多条）⇒ 入口强制同步 D/E。 */
static stfs_status_t dir_recycle_purge_one(stfs_handle_t volume,
                                           const stfs_subject_t *psubj, uint32_t chunk_index,
                                           uint32_t entry_off, uint64_t *out_clusters,
                                           dir_purge_batch_t *pb)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t mark, saved_suspend = 0u;
    stfs_status_t rrc, brc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    brc = stfs_meta_cg_force_sync_begin(wctx, &saved_suspend);
    if (brc != STFS_OK) {
        stfs_meta_cg_force_sync_end(wctx, saved_suspend);
        return brc;
    }
    mark = stfs_meta_ctx_i(wctx)->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_purge_one_impl(volume, psubj, chunk_index, entry_off, out_clusters, pb);
    stfs_meta_release_exit(wctx);
    stfs_meta_cg_force_sync_end(wctx, saved_suspend);
    if (stfs_meta_ctx_i(wctx)->release_op_depth != mark) {
        return STFS_ERR_CORRUPT;
    }
    return rrc;
}

static stfs_status_t dir_purge_one_impl(stfs_handle_t volume,
                                          const stfs_subject_t *psubj, uint32_t chunk_index,
                                          uint32_t entry_off, uint64_t *out_clusters,
                                          dir_purge_batch_t *pb)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    dir_chunk_t chunk;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    stfs_meta_dirview_t dv;
    stfs_meta_subject_entry_t saved_row;
    stfs_meta_subject_entry_t *row = NULL;
    stfs_cluster_t obj_cluster = 0u;
    uint32_t obj_clusters = 0u;
    stfs_cluster_t rel_sd = 0u, rel_xa = 0u;   /* 属性槽里的 blob 引用（落墓碑后回收） */
    uint32_t rel_sd_bytes = 0u, rel_xa_bytes = 0u;
    uint32_t off = 0u;
    uint32_t written;
    stfs_status_t rc;

    /* 按 (chunk_index, entry_off) 回读：扫描与回收之间不改目录，偏移稳定；
     * 同时校验 RRCYCLE 标志仍在（否则如实报 NOT_FOUND，不误删）。 */
    rc = dir_chunk_load(volume, psubj, chunk_index, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_PURGE);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    off = entry_off;
    rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch), dh.entry_bytes,
                                dh.entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirent_decode(stfs_meta_dirhead_entries(ctx->obj_scratch) + off,
                                 dv.cap - off, &e);
    if (rc != STFS_OK) {
        return rc;
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_RECYCLE) == 0u) {
        return STFS_ERR_NOT_FOUND;
    }
    /* 2026-12-21（B 段）：条目落墓碑前把属性槽里的 blob 引用抄下并清掉（同一事务写回），
     * 提交成功后再回收簇（同对象簇顺序：先不再引用，再可复用）。 */
    {
        uint32_t aslot = (uint32_t)e.attrs_slot;
        uint32_t pstride = stfs_meta_attr_stride_for_version(dh.version);
        uint32_t pslots = (pstride != 0u) ? (dh.attrs_cap / pstride) : 0u;

        if (aslot < pslots) {
            stfs_meta_attr_v2_t ta;
            uint8_t *pbuf;
            stfs_status_t arc;

            memset(&ta, 0, sizeof(ta));
            pbuf = ctx->obj_scratch + dh.attrs_off;
            arc = stfs_meta_attrs_area_get_v2(pbuf, dh.attrs_cap, pstride, aslot, NULL, &ta);
            if (arc == STFS_ERR_NOT_FOUND) {
                /* 空属性槽（合法）：没有 blob 可清 */
            } else if (arc != STFS_OK) {
                /* H-02①（复审 5205b83 P2）：v2 属性记录 decode/validate 失败 ⇒ fail-closed。
                 * 修前：get_v2 失败是“静默跳过”，随后照样把条目 tombstone、attrs_slot 清 0，
                 * 再按读到的（空的）blob 引用继续 ⇒ 若实际槽里仍有 blob 引用，会被永久悬挂；
                 * 读不到的属性槽也不能假装“没有 blob”。 */
                return arc;
            } else {
                if (stfs_meta_attr_v2_validate(&ta) != STFS_OK) {
                    return STFS_ERR_CORRUPT;
                }
                stfs_meta_attr_v2_blob_get_ref(&ta, STFS_META_ATTR_BLOB_SD, &rel_sd,
                                               &rel_sd_bytes, NULL);
                stfs_meta_attr_v2_blob_get_ref(&ta, STFS_META_ATTR_BLOB_XATTR, &rel_xa,
                                               &rel_xa_bytes, NULL);
                if (rel_sd != 0u || rel_xa != 0u) {
                    (void)stfs_meta_attr_v2_blob_put_ref(&ta, STFS_META_ATTR_BLOB_SD, 0u, 0u, 0u);
                    (void)stfs_meta_attr_v2_blob_put_ref(&ta, STFS_META_ATTR_BLOB_XATTR, 0u, 0u, 0u);
                    if (stfs_meta_attr_v2_validate(&ta) != STFS_OK) {
                        return STFS_ERR_CORRUPT;
                    }
                    if (stfs_meta_attrs_area_put_v2(pbuf, dh.attrs_cap, pstride, aslot, &ta) != STFS_OK) {
                        return STFS_ERR_CORRUPT;
                    }
                }
            }
        }
    }
    /* 对象位置以**主体表**为唯一权威（条目上的 object_cluster 已存删除时刻）。 */
    (void)stfs_meta_subject_visible_ref(ctx, &e.subject, &obj_cluster, &obj_clusters, NULL);
    /* 找到主体行（找不到就只回收条目：行不存在 ⇒ 没有簇可交还）。 */
    memset(&saved_row, 0, sizeof(saved_row));
    {
        uint32_t ridx = 0u;
        if (stfs_meta_subject_index(ctx, &e.subject, &ridx) == STFS_OK) {
            row = &stfs_meta_ctx_i(ctx)->subject_table.entries[ridx];
            saved_row = *row;    /* task-8 Phase2b：走主体表哈希索引（原全表线性扫） */
        }
    }
    rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch), dh.entry_bytes,
                                dh.entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 落成真墓碑：名字消失、槽位尺寸不变（否则条目序列错位）。 */
    e.flags = (uint16_t)((e.flags & (uint16_t)~STFS_META_DIRENT_FLAG_RECYCLE) |
                         STFS_META_DIRENT_FLAG_TOMB);
    e.object_cluster = 0u;
    e.attrs_slot = 0u;
    /* 名字字节就在 obj_scratch 的条目区里（decode 是借用指针）：原地清零 */
    memset(stfs_meta_dirhead_entries(ctx->obj_scratch) + off + STFS_META_DIRENT_HEAD_BYTES,
           0, (size_t)e.name_len);
    written = stfs_meta_dirent_encode(stfs_meta_dirhead_entries(ctx->obj_scratch) + off,
                                     dv.cap - off, &e);
    if (written == 0u) {
        STFS_RET_CORRUPT();
    }
    stfs_meta_dirhead_set_entry_bytes(ctx->obj_scratch, dv.used);
    if (row != NULL) {
        row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
        stfs_meta_subject_dead_notify(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
        row->obj_cluster = 0u;
        row->obj_clusters = 0u;
        row->dst_cluster = 0u;
        row->dst_clusters = 0u;
        row->cursor = 0u;
        stfs_meta_subject_dirty_note(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
    }
    rc = dir_recycle_commit_chunk(volume, &chunk, ctx->obj_scratch);
    if (rc != STFS_OK) {
        if (row != NULL) {
            *row = saved_row;       /* 提交失败：内存镜像回滚（盘上没变） */
            stfs_meta_subject_dead_reset(ctx);
            stfs_meta_subject_dirty_reset(ctx);
        }
        return rc;
    }
    /* 元数据已经一致，才交还簇（顺序：先让盘上"不再引用"，再让分配器可复用）。
     *
     * ★ B10（2026-11-11 库-40 审计）：这里从 `stfs_meta_object_free()`（直落
     * `host.free_clusters`，无脚印无冷却）改为 `stfs_meta_object_release_deleted()`
     * —— 删除是**用户可见事件**，归还必须走脚印/冷却通道；未接线时直落但**计数可见**。
     * 判据见 `meta.h` 该函数注释与 `cow.c` 实现。 */
    if (obj_cluster != 0u && obj_clusters != 0u) {
        /* ★ P0（2026-11-12 Lead 实测）：这里原来只交还 obj_cluster/obj_clusters
         * （= 该行的**对象头**，1 簇），而文件映射与数据簇在主体行置零之后**再无指针可达**
         * ⇒ 永久泄漏；alloc_walk 也随之少报（实测：删 64 KiB 文件只还 1 簇、少报 18 簇，
         * 证据 verify/evidence/r1-reclaim-2026-11-12.txt）。
         * 改为交还**整个对象**（映射分片 + 数据游程 + 对象头），全部走 B10 通道。
         *
         * 身份用主体 id（e.subject.a）：删除事件的稳定标识；b 只是防同名冲突的盐，不作身份。
         * 脚印侧据此回答「这段簇是被哪一次删除放掉的」。 */
        if (pb != NULL && pb->open != 0u) {
            /*
             * ★ task-197：批内**只排队**，`batch_end` 落定之后由 flush 放（判据 157-J1）。
             * 此刻盘上版本仍是「批开始前」的那个、仍指着这段簇 ⇒ 提前放手 = 崩在批中间时
             * 把在用的簇当空闲发出去。不变量 `pend_n <= items <= DIR_PURGE_BATCH_MAX`
             * 由 sweep 循环保证（每并入 MAX 条就 flush 一次）。
             */
            pb->pend[pb->pend_n].cluster = obj_cluster;
            pb->pend[pb->pend_n].clusters = obj_clusters;
            pb->pend[pb->pend_n].file_id = e.subject.a;
            pb->pend_n += 1u;
        } else {
            uint64_t rel = stfs_meta_object_release_all_deleted(volume, obj_cluster, obj_clusters,
                                                                e.subject.a);

            if (out_clusters != NULL) {
                *out_clusters += rel;
            }
        }
    }
    if (rel_sd != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_sd, rel_sd_bytes); }
    if (rel_xa != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_xa, rel_xa_bytes); }
    return STFS_OK;
}

/* 复审 P1：清算某目录链内全部 RECYCLE 隐藏条目（清属性槽 + 回收 SD/XATTR blob +
 * 落真墓碑）。目录删除（直删或 TREE 面）释放目录链对象前必须调用，否则这些属性槽里的
 * blob 引用随块消失、blob 簇永久悬挂（重挂载 alloc_walk 也找不到）。 */
static stfs_status_t dir_purge_recycle_entries(stfs_handle_t volume, const stfs_subject_t *dsubj)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);

    if (ctx == NULL || dsubj == NULL) { return STFS_ERR_INVALID_ARG; }
    {
        int32_t chunks = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
        uint32_t c;

        if (chunks < 0) { return (stfs_status_t)chunks; }
        /* H-02②（复审 5205b83 P2）：原实现每条 RECYCLE 都重走整条目录链（O(R×C) 次
         * dir_chunk_load）。现按块顺序走一遍：每块只装载/扫一次（游标跨重载保留——
         * tombstone 不改条目偏移），每清一条才重新装载本块一次（仍在同一块）。
         * 扫描总装载 ≤ C + R，不再随 R 乘 C。 */
        for (c = 0u; c < (uint32_t)chunks; c++) {
            uint32_t cursor = 0u;
            for (;;) {
                dir_chunk_t chunk;
                stfs_meta_dir_head_t dh;
                stfs_meta_dirview_t dv;
                stfs_meta_dirent_t re;
                uint32_t off = 0u;
                stfs_status_t lrc = STFS_ERR_NOT_FOUND;
                stfs_status_t rc;

                rc = dir_chunk_load(volume, dsubj, c, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_PURGE);
                if (rc != STFS_OK) { return rc; }
                rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
                if (rc != STFS_OK) { return rc; }
                rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                            dh.entry_bytes, dh.entry_cap);
                if (rc != STFS_OK) { return rc; }
                while ((lrc = stfs_meta_dirview_next_raw(&dv, &cursor, &re, &off)) == STFS_OK) {
                    if ((re.flags & STFS_META_DIRENT_FLAG_RECYCLE) != 0u) {
                        break;
                    }
                }
                if (lrc == STFS_ERR_NOT_FOUND) {
                    break;                          /* 本块没有更多 RECYCLE ⇒ 下一块 */
                }
                if (lrc != STFS_OK) { return lrc; }
                rc = dir_recycle_purge_one(volume, dsubj, c, off, NULL, NULL);
                if (rc == STFS_ERR_NOT_FOUND) {
                    continue;                       /* 已不在：游标已前进，重载本块继续 */
                }
                if (rc != STFS_OK) { return rc; }
                /* 清掉一条：游标停在它之后；重载本块继续扫后面的条目 */
            }
        }
    }
    return STFS_OK;
}

static stfs_status_t dir_sweep_impl(stfs_handle_t volume, uint32_t force,
                                     stfs_meta_recycle_result_t *out);

/* 释放窗口：与 rm / purge 同形（sweep 也写事务对象，也会被保留线挡死）。 */
stfs_status_t stfs_meta_recycle_sweep(stfs_handle_t volume, uint32_t force,
                                      stfs_meta_recycle_result_t *out)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t wmark;
    stfs_status_t rrc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    wmark = stfs_meta_ctx_i(wctx)->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_sweep_impl(volume, force, out);
    stfs_meta_release_exit(wctx);
    if (stfs_meta_ctx_i(wctx)->release_op_depth != wmark) {
        return STFS_ERR_CORRUPT;
    }
    return rrc;
}

static stfs_status_t dir_sweep_impl(stfs_handle_t volume, uint32_t force,
                                     stfs_meta_recycle_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_recycle_result_t res;
    dir_recycle_sweep_ctx_t *sc;   /* H-38：命中表（hits[32] ≈2.3KB）移入 work arena（原帧 2408B） */
    dir_purge_batch_t pb;
    uint32_t wmark;
    uint64_t rec_grace = 0u;
    uint64_t batch_rel = 0u;    /* 各批 flush 成功后实际放出的簇数（累计） */
    uint64_t direct_rel = 0u;   /* 未包批时逐条放出的簇数（累计） */
    uint32_t in_batch = 0u;     /* 当前这一批里已并入、尚未落定的条数 */
    uint32_t considered = 0u;
    uint32_t i;
    stfs_status_t rc;

    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    wmark = stfs_meta_ctx_i(ctx)->work_used;
    sc = (dir_recycle_sweep_ctx_t *)stfs_meta_work_acquire(ctx, (uint32_t)sizeof(*sc));
    if (sc == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    stfs_meta_recycle_effective(ctx, NULL, &rec_grace);
    memset(sc, 0, sizeof(*sc));
    sc->grace_seconds = rec_grace;
    sc->res = &res;
    rc = dir_recycle_walk(volume, dir_recycle_sweep_visit, sc, &considered);
    res.considered = considered;
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        stfs_meta_ctx_i(ctx)->work_used = wmark;
        return rc;
    }
    /*
     * ★ task-197：开批（开不成 ⇒ `open = 0` ⇒ 逐条提交 = 今天逐字行为）。
     * 位置在**枚举之后、动手之前**：`stfs_meta_batch_begin()` 要求当前没有进行中的事务，
     * 而 `dir_recycle_walk` 只读不写 ⇒ 这里是最早能开的点（也让 begin 的失败复用了
     * 同一条"退回逐条"的分支，不必在循环里判两次）。
     */
    memset(&pb, 0, sizeof(pb));
    dir_purge_batch_open(&pb, volume);
    for (i = 0u; i < sc->nhits; i++) {
        uint64_t deleted_ns = sc->hits[i].deleted_ns;
        uint64_t grace_ns = rec_grace * UINT64_C(1000000000);
        int64_t now_ns = stfs_meta_now_ns(ctx);
        uint32_t expired = 0u;
        uint64_t released = 0u;
        stfs_status_t prc;

        if (now_ns > 0 && (uint64_t)now_ns >= deleted_ns) {
            expired = ((uint64_t)now_ns - deleted_ns > grace_ns) ? 1u : 0u;
        }
        if (force == 0u && expired == 0u) {
            continue;               /* 没过宽限：一簇都不动（裁定的"期满才落盘"） */
        }
        prc = dir_recycle_purge_one(volume, &sc->hits[i].parent, sc->hits[i].chunk_index,
                                    sc->hits[i].entry_off, &released, &pb);
        if (prc != STFS_OK) {
            /*
             * 失败 ⇒ 本批整批作废（全有或全无）：批内已并入的条目**一条都没落盘** ⇒
             * 计数如实退回（不许把"没发生"记成发生过）。它们仍是 RECYCLE 条目 ⇒
             * 下一轮 sweep 会重新看到并重做（幂等、重跑安全）。
             */
            res.purged -= in_batch;
            if (force == 0u) {
                res.expired -= in_batch;
            }
            in_batch = 0u;
            dir_purge_batch_discard(&pb);
            res.clusters_released = direct_rel + batch_rel;
            if (out != NULL) {
                *out = res;
            }
            stfs_meta_ctx_i(ctx)->work_used = wmark;
            return prc;
        }
        res.purged += 1u;
        if (force == 0u) {
            res.expired += 1u;
        }
        direct_rel += released;          /* 未包批时 released 就是本条；包批时它为 0 */
        in_batch += 1u;
        if (pb.open != 0u && in_batch >= DIR_PURGE_BATCH_MAX) {
            uint32_t n_this = in_batch;

            in_batch = 0u;
            prc = dir_purge_batch_flush(&pb, &batch_rel);
            if (prc != STFS_OK) {
                /* 这一批回滚了（提交点没落、释放一个都没做）⇒ 计数同样如实退回 */
                res.purged -= n_this;
                if (force == 0u) {
                    res.expired -= n_this;
                }
                res.clusters_released = direct_rel + batch_rel;
                if (out != NULL) {
                    *out = res;
                }
                stfs_meta_ctx_i(ctx)->work_used = wmark;
                return prc;
            }
        }
    }
    /* 收尾：最后不满一批的那几条 */
    rc = dir_purge_batch_flush(&pb, &batch_rel);
    if (rc != STFS_OK) {
        res.purged -= in_batch;
        if (force == 0u) {
            res.expired -= in_batch;
        }
        in_batch = 0u;
        res.clusters_released = direct_rel + batch_rel;
        if (out != NULL) {
            *out = res;
        }
        stfs_meta_ctx_i(ctx)->work_used = wmark;
        return rc;
    }
    res.clusters_released = direct_rel + batch_rel;
    if (out != NULL) {
        *out = res;
    }
    stfs_meta_ctx_i(ctx)->work_used = wmark;
    return STFS_OK;
}

/** 解析父句柄 → 目录主体（卷句柄 = 根；否则槽里取；非目录拒）。 */
stfs_status_t stfs_meta_dir_parent_subject(stfs_handle_t volume, stfs_handle_t parent,
                                        stfs_subject_t *out)
{
    stfs_meta_handle_slot_t *slot;

    if (parent == volume || parent == STFS_HANDLE_INVALID) {
        *out = dir_root_subject();
        return STFS_OK;
    }
    slot = stfs_meta_slot_of(parent, volume);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->kind != STFS_META_SLOT_DIR) {
        return STFS_ERR_INVALID_ARG;
    }
    *out = slot->subject;
    return STFS_OK;
}

/*
 * task-8：**只读**路径解析（把 STFS_ERR_NOT_FOUND 拆成「叶缺失 / 中间目录缺失」）。
 * 语义与错误码见 meta.h 的声明注释。这里只做三件确定的事：
 *   ① 起始句柄 → 目录主体（复用 parent_subject：卷句柄 = 根，非目录句柄如实拒）；
 *   ② 逐分量按**全链**名字查（find_entry —— 与 dir_create / file_open 是同一条查名实现，
 *      不另写一套比较规则，否则"谁算存在"会出现第二种口径）；
 *   ③ 中间分量命中后按条目的 DIR 位判它是不是目录，是文件就如实 NOT_DIR。
 * 不占句柄、不写盘：中间目录直接用命中的 subject 继续，不 slot_alloc。
 */
stfs_status_t stfs_meta_path_resolve(stfs_handle_t volume, stfs_handle_t base,
                                     const char *path, stfs_path_resolve_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_subject_t cur;
    stfs_meta_dirent_t e;
    char name[STFS_META_MAX_NAME_BYTES + 1u];
    const char *p;
    uint32_t total = 0u;
    uint32_t idx = 0u;
    uint32_t chunk = 0u;
    uint32_t len;
    stfs_status_t rc;

    if (out == NULL || path == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out->struct_size != 0u && out->struct_size != (uint32_t)sizeof(*out)) {
        return STFS_ERR_INVALID_ARG;      /* 尺寸闸门：不按未知布局写字 */
    }
    out->struct_size = (uint32_t)sizeof(*out);
    out->components = 0u;
    out->missing_index = 0u;
    out->missing_is_leaf = 0u;

    /* 先数分量：missing_is_leaf 要回答"缺的是不是最后一个"，而 NOT_FOUND 是边查边发现的
     * ⇒ 只能先数一遍。纯扫描，不碰盘。 */
    for (p = path; *p != '\0';) {
        while (*p == '/') { p++; }
        if (*p == '\0') { break; }
        total++;
        while (*p != '\0' && *p != '/') { p++; }
    }
    out->components = total;
    if (total == 0u) {
        return STFS_OK;                   /* 根 / 空路径：没有分量可缺 */
    }

    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;         /* 与 dir_enum 同口径：没有对象暂存区就不猜 */
    }
    { stfs_status_t _rrc = stfs_meta_read_retire_ctx(ctx); if (_rrc != STFS_OK) { return _rrc; } }
    rc = stfs_meta_dir_parent_subject(volume, base, &cur);
    if (rc != STFS_OK) {
        return rc;
    }

    for (p = path; idx < total;) {
        while (*p == '/') { p++; }
        len = 0u;
        while (p[len] != '\0' && p[len] != '/') { len++; }
        if (len > (uint32_t)STFS_META_MAX_NAME_BYTES) {
            return STFS_ERR_NAME_INVALID;
        }
        if ((len == 1u && p[0] == '.') ||
            (len == 2u && p[0] == '.' && p[1] == '.')) {
            return STFS_ERR_INVALID_PATH; /* 本层没有父链句柄 ⇒ 不猜 */
        }
        memcpy(name, p, (size_t)len);
        name[len] = '\0';
        rc = stfs_meta_dir_find_entry(volume, &cur, name, &e, &chunk, ctx->obj_scratch);
        if (rc != STFS_OK) {
            if (rc == STFS_ERR_NOT_FOUND) {
                out->missing_index = idx;
                out->missing_is_leaf = ((idx + 1u) == total) ? 1u : 0u;
            }
            return rc;
        }
        idx++;
        if (idx == total) {
            return STFS_OK;               /* 末分量存在（文件/目录都算"路径到达"） */
        }
        if ((e.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) {
            return STFS_ERR_NOT_DIR;      /* 中间分量是文件：如实拒，不继续往下猜 */
        }
        cur = e.subject;                  /* 只要主体：不占句柄槽 */
        p += len;
    }
    return STFS_OK;
}

/**
 * 读一个目录对象并建好视图（载荷读进 `buf`）。
 *
 * 本批改为**读末块**（链上最后一块）：调用方（`file.c` 的 `file_open`、`dir_*`）拿到的
 * 视图是"新条目要落进去的那一块"，因此既有的"查/插/打墓碑"单块逻辑**原样可用**；
 * 跨块的**查找**由调用方先走 `dir_chain_find`（`dir_create`/`file_open` 已接）。
 */
stfs_status_t stfs_meta_dir_load_chunk(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                       uint32_t index, uint8_t *buf,
                                       stfs_meta_dir_head_t *dh,
                                       stfs_subject_t *out_chunk_subject, uint32_t *out_got)
{
    dir_chunk_t c;
    stfs_status_t rc;

    if (buf == NULL || dh == NULL || out_got == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_got = 0u;
    rc = dir_chunk_load(volume, dsubj, index, buf, &c, STFS_DIR_LOAD_LOAD_CHUNK);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(buf, c.payload_len, dh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_chunk_subject != NULL) {
        *out_chunk_subject = c.subject;
    }
    *out_got = c.payload_len;
    return STFS_OK;
}

stfs_status_t stfs_meta_dir_load(stfs_handle_t volume, const stfs_subject_t *dsubj, uint8_t *buf,
                              stfs_meta_dirview_t *dv, stfs_meta_dir_head_t *dh,
                              uint32_t *out_got)
{
    return stfs_meta_dir_load_ex(volume, dsubj, buf, dv, dh, out_got, NULL);
}

/**
 * 同 `stfs_meta_dir_load`，但把"这一块自己的主体"也带出来（`out_chunk_subject`）。
 *
 * 为什么必须带出来：目录块 i>0 的主体是 `{FOLDER_LOG, base.a + EXT_BASE, i}`，
 * **不是**目录自身的主体 `base`。任何"改写末块"的调用方都必须用**块的主体**去暂存，
 * 否则会把末块的内容写进块 0 的主体对象里（链错乱、块 0 内容被顶掉）。
 */
stfs_status_t stfs_meta_dir_load_ex(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                    uint8_t *buf, stfs_meta_dirview_t *dv,
                                    stfs_meta_dir_head_t *dh, uint32_t *out_got,
                                    stfs_subject_t *out_chunk_subject)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    int32_t count;
    dir_chunk_t c;
    stfs_status_t rc;

    if (ctx == NULL || buf == NULL || out_got == NULL || dv == NULL || dh == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_got = 0u;
    count = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    /* 末块 = count-1；空目录（count==1 且无对象）由 dir_chunk_load 现场初始化。 */
    rc = dir_chunk_load(volume, dsubj, (uint32_t)count - 1u, buf, &c, STFS_DIR_LOAD_LOAD_EX);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(buf, c.payload_len, dh);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out_chunk_subject != NULL) {
        *out_chunk_subject = c.subject;
    }
    *out_got = c.payload_len;
    return stfs_meta_dirview_init(dv, stfs_meta_dirhead_entries(buf), dh->entry_bytes,
                                  dh->entry_cap);
}

/* 在单个目录主体里找 subject 的当前条目；名字按 name_len 全量拷入 out_name（不截断）。 */
static stfs_status_t dir_scan_one_for_subject(stfs_handle_t volume, const stfs_subject_t *dsubj,
                                              const stfs_subject_t *want, uint8_t *buf,
                                              char *out_name)
{
    int32_t chunks = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
    uint32_t c;
    stfs_status_t rc;

    if (chunks < 0) {
        return (stfs_status_t)chunks;        /* 原样上浮具体码 */
    }
    for (c = 0u; c < (uint32_t)chunks; c++) {
        dir_chunk_t chunk;
        stfs_meta_dir_head_t dh;
        stfs_meta_dirview_t dv;
        stfs_meta_dirent_t e;
        uint32_t cur = 0u;

        rc = dir_chunk_load(volume, dsubj, c, buf, &chunk, STFS_DIR_LOAD_SCAN_ONE);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirhead_validate(buf, chunk.payload_len, &dh);
        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(buf), dh.entry_bytes,
                                    dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        while (stfs_meta_dirview_next(&dv, &cur, &e) == STFS_OK) {
            if (e.subject.kind == want->kind && e.subject.a == want->a &&
                e.subject.b == want->b) {
                uint32_t n = (uint32_t)e.name_len;

                if (n > STFS_META_MAX_NAME_BYTES) {
                    STFS_RET_CORRUPT();
                }
                memcpy(out_name, e.name, n);
                out_name[n] = '\0';
                return STFS_OK;
            }
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/* task-7：在已经装载进 buf 的某一块里按 (subject, attrs_slot) 取条目名（索引命中路径，
 * 只读 1 块）。名称全量拷出；找不到/越界如实返回。 */
static stfs_status_t dir_name_in_loaded_chunk(const uint8_t *buf, const stfs_meta_dir_head_t *dh,
                                              const stfs_subject_t *want, uint32_t attrs_slot,
                                              char *out_name)
{
    stfs_meta_dirview_t dv;
    uint32_t cur = 0u;
    stfs_meta_dirent_t e;
    stfs_status_t rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries((uint8_t *)buf),
                                              dh->entry_bytes, dh->entry_cap);

    if (rc != STFS_OK) {
        return rc;
    }
    while (stfs_meta_dirview_next(&dv, &cur, &e) == STFS_OK) {
        if (e.subject.kind == want->kind && e.subject.a == want->a &&
            e.subject.b == want->b && e.attrs_slot == attrs_slot) {
            uint32_t n = (uint32_t)e.name_len;

            if (n > STFS_META_MAX_NAME_BYTES) {
                STFS_RET_CORRUPT();
            }
            memcpy(out_name, e.name, n);
            out_name[n] = '\0';
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/*
 * ★ 2026-12-14（CORRUPT 根因修复）：**兜底扫描** —— 只在「反向指针这条路走不通」时才到这里。
 *
 * 旧实现把这条扫描当**主路径**，并且对每个候选**先走完整条链校验**、把任一候选返回的非 OK
 * 原样当成这次删除的结论（旧 3377-3380）⇒ 卷上任何一处目录链/块头异常，都会让每一个按主体
 * 删除在真正看到目标条目前返回 -6（实测：Windows Delete 返回 rc=0、文件还在，
 * CleanupDelRc = -6 = CORRUPT）。这里把两件事分开：
 *   · 别人的错只**记一笔**（errors / first_err），继续看下一个候选；
 *   · **只有确认这个候选就是目标父目录**（`have_pid && dsubj.a == pid`，pid 来自目标自己的
 *     主体行）时，它的错误才是本次删除的结论。
 * 候选过滤照 `file_query_by_id` 的纪律补两条：跳过 DEAD 行；跳过续建块（`b != 0` 的
 * FOLDER_LOG 行是块 i>0 的主体，拿它当 base 会把 a 再加一次 `EXT_SUBJECT_BASE` ⇒ 一个
 * 不可能存在的主体 ⇒ 假 CORRUPT）。
 */
static stfs_status_t dir_remove_subject_scan(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                             const stfs_subject_t *subject,
                                             uint32_t recursive, uint32_t mark_only,
                                             stfs_subject_t *affected, uint32_t *affected_count,
                                             char *namebuf, uint8_t *buf,
                                             uint32_t have_pid, uint32_t pid)
{
    uint32_t total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    uint32_t i;
    uint32_t errors = 0u;
    stfs_status_t first_err = STFS_OK;

    /* 根 + 主体表**全部** FOLDER_LOG 行：无边数上限、无 64/4096 截断。 */
    for (i = 0u; i <= total; i++) {
        stfs_subject_t dsubj;
        stfs_status_t rc;

        if (i == 0u) {
            dsubj = dir_root_subject();
        } else {
            const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i - 1u];

            if (row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                row->obj_clusters == 0u || row->subject.b != 0u ||
                row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                continue;
            }
            dsubj = row->subject;
        }
        rc = dir_scan_one_for_subject(volume, &dsubj, subject, buf, namebuf);
        if (rc == STFS_ERR_NOT_FOUND) {
            continue;
        }
        if (rc != STFS_OK) {
            if (have_pid != 0u && dsubj.a == pid) {
                return rc;               /* 这就是目标父目录：错误属于本次删除 */
            }
            if (errors == 0u) {
                first_err = rc;          /* 别人的坏链/坏块：记一笔，继续 */
            }
            errors += 1u;
            continue;
        }
        return dir_remove_entry(ctx, volume, dsubj, namebuf, recursive, mark_only, affected,
                                affected_count);
    }
    /*
     * 一个都没找到、但有候选读不出来 ⇒ **不许**把「没看到」说成「没有」：NOT_FOUND 会让
     * 调用方认定对象不存在。如实上浮第一个非 OK；全都没出错才是真的 NOT_FOUND。
     */
    if (errors != 0u) {
        return first_err;
    }
    return STFS_ERR_NOT_FOUND;
}

/* task-8 Phase2c：按主体在主体表里找第一条**活**行（哈希索引 O(1)；索引给出的首行
 * 是 DEAD/不一致时退回逐行扫，保证与旧线性循环选中的行一致：首个非 DEAD 的匹配行）。 */
static stfs_status_t dir_find_live_subject_row(stfs_meta_context_t *ctx,
                                               const stfs_subject_t *subject,
                                               uint32_t *out_index)
{
    uint32_t idx = 0u;
    uint32_t i, total;

    if (ctx == NULL || subject == NULL || out_index == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    if (stfs_meta_subject_index(ctx, subject, &idx) == STFS_OK && idx < total) {
        const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[idx];

        if (row->state != (uint32_t)STFS_SUBJECT_STATE_DEAD &&
            row->subject.kind == subject->kind && row->subject.a == subject->a &&
            row->subject.b == subject->b) {
            *out_index = idx;
            return STFS_OK;
        }
    }
    for (i = 0u; i < total; i++) {
        const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

        if (row->subject.kind == subject->kind && row->subject.a == subject->a &&
            row->subject.b == subject->b && row->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) {
            *out_index = i;
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

static stfs_status_t dir_remove_subject_impl(stfs_handle_t volume, const stfs_subject_t *subject,
                                             uint32_t recursive, uint32_t mark_only,
                                             stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint8_t *buf;
    uint32_t mark;
    char *namebuf;
    uint32_t i;
    uint32_t have_pid;
    uint32_t pid;
    uint32_t aslot = 0u;
    stfs_status_t rc;

    if (subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (subject->kind != (uint32_t)STFS_SUBJECT_FILE &&
        subject->kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;
    /* 名字缓冲放工作区（≤766 B），不占栈；嵌套目录扫描期间 obj_scratch 反复复用。 */
    mark = stfs_meta_ctx_i(ctx)->work_used;
    namebuf = (char *)stfs_meta_work_acquire(ctx, (uint32_t)(STFS_META_DIRENT_NAME_BYTES + 1u));
    if (namebuf == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /*
     * ★ 2026-12-14（CORRUPT 根因修复）：**主路径 = 反向指针直达父目录**。
     *
     * 为什么必须改（实测，不是推测）：旧实现拿「根 + 主体表全部 FOLDER_LOG 行」当**主路径**
     *   线性扫描候选目录，而 `dir_scan_one_for_subject` 对每个候选**先走完整条链校验**；
     *   任一候选返回非 OK 就被原样当成**这次删除**的结论 ⇒ 卷上任何一处目录链/块头异常，
     *   都会让每一个按主体删除在真正看到目标条目前返回 -6（Windows Delete 返回 rc=0、
     *   文件还在，CleanupDelRc = -6 = CORRUPT）。
     *
     * 修法照 `file.c` 的 `stfs_meta_file_query_by_id` 既有范式（R9 反向指针是权威：`file.c`
     *   建行时在**同一提交**里写下 `parent_folder_id`，改名/移动走
     *   `stfs_meta_subject_reverse_ptr_set` 更新它）：
     *   ① 按 (FILE, a) 找主体行（**跳过 DEAD**）⇒ 取 `parent_folder_id`；
     *   ② 按 (FOLDER_LOG, pid) 定位父目录主体（**0 = 根目录，合法值**，不是「未知」）；
     *   ③ 只在**这个目录**里按主体找条目 ⇒ `dir_remove_entry`。
     *   ⇒ 一次删除只碰目标自己的目录：别人的坏链与本次删除无关；O(目录数×链长) 变 O(1)。
     *
     * 目录主体（FOLDER_LOG）没有这条指针（`dir_create` 的 stage_write 不带 owner_a/owner_b，
     *   行里恒为 0）⇒ 直接走兜底扫描，行为与改前一致。
     */
    have_pid = 0u;
    pid = 0u;
    if (subject->kind == (uint32_t)STFS_SUBJECT_FILE ||
        (subject->kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG && subject->b == 0u)) {
        /* task-17②：目录主体同样用 R9 反向指针（dir_create 写入/跨父 rename 维护）。
         * 原实现只对 FILE 取指针 ⇒ 目录删除走 dir_remove_subject_scan 全卷目录链扫描。 */
        if (dir_find_live_subject_row(ctx, subject, &i) == STFS_OK) {
            const stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];

            pid = row->parent_folder_id; /* R9：0 = 根目录（合法值） */
            aslot = row->attrs_slot;
            have_pid = 1u;
        }
    }
    if (have_pid != 0u) {
        stfs_subject_t psubj;

        memset(&psubj, 0, sizeof(psubj));
        psubj.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
        psubj.a = pid;
        psubj.b = 0u;
        if (pid != 0u) {
            uint32_t have = 0u;
            stfs_subject_t pkey;

            memset(&pkey, 0, sizeof(pkey));
            pkey.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
            pkey.a = pid;
            pkey.b = 0u;
            if (dir_find_live_subject_row(ctx, &pkey, &i) == STFS_OK) {
                psubj = stfs_meta_ctx_i(ctx)->subject_table.entries[i].subject; /* 带 b（盐）⇒ 才能定位对象 */
                have = 1u;
            }
            if (have == 0u) {
                have_pid = 0u;           /* 父目录行不在 ⇒ 反向指针走不通，退兜底 */
            }
        }
        if (have_pid != 0u) {
            /* task-7：先用 (subject, attrs_slot) 索引定位（命中只读目标块 1 块）；
             * 索引不可用/缺失时由 find_chunk_loaded 自己退回全链扫描。 */
            uint32_t ci = 0u;
            uint32_t got = 0u;
            stfs_meta_dir_head_t dh;
            stfs_subject_t cs;

            memset(&dh, 0, sizeof(dh));
            rc = stfs_meta_dir_find_chunk_loaded(volume, &psubj, subject, aslot, &ci, buf, &dh,
                                                &cs, &got);
            if (rc == STFS_OK) {
                rc = dir_name_in_loaded_chunk(buf, &dh, subject, aslot, namebuf);
                if (rc == STFS_OK) {
                    rc = dir_remove_entry(ctx, volume, psubj, namebuf, recursive, mark_only,
                                          affected, affected_count);
                    stfs_meta_ctx_i(ctx)->work_used = mark;
                    return rc;
                }
            }
            if (rc != STFS_ERR_NOT_FOUND) {
                /* 目标**自己的**目录链坏了：这确实是本次删除的结论（不是别人的错） */
                stfs_meta_ctx_i(ctx)->work_used = mark;
                return rc;
            }
            /* 条目不在反向指针指出的目录里（旧卷未写指针 / 指针过期）⇒ 退兜底扫描；
             * 也覆盖索引完整但 ABSENT 的情形（扫描确认 NOT_FOUND）。 */
        }
    }
    rc = dir_remove_subject_scan(ctx, volume, subject, recursive, mark_only, affected,
                                 affected_count, namebuf, buf, have_pid, pid);
    if (rc == STFS_ERR_NOT_FOUND && mark_only == 0u &&
        subject->kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        /* P1-1：目录已被 TREE 占位隐藏（上次递归/旧路径删除中途失败）⇒ 按主体找到 TREE
         *   条目并 percolate 续清；续清完才返回 OK，失败/无进展上浮错误（不把待续清当已删）。 */
        stfs_meta_dirent_t he;
        stfs_status_t hrc = dir_find_tree_hidden_global(ctx, volume, subject, &he);
        if (hrc == STFS_OK) {
            stfs_subject_t gone = he.subject;
            hrc = dir_tree_resume_hidden(volume, &gone);
            if (hrc != STFS_OK) {
                stfs_meta_ctx_i(ctx)->work_used = mark;
                return hrc;
            }
            dir_free_slots_for_subject(ctx, &gone);
            if (affected != NULL && affected_count != NULL) {
                affected[0] = gone; *affected_count = 1u;
            } else if (affected_count != NULL) {
                *affected_count = 1u;
            }
            stfs_meta_ctx_i(ctx)->work_used = mark;
            return STFS_OK;
        }
        if (hrc != STFS_ERR_NOT_FOUND) {
            stfs_meta_ctx_i(ctx)->work_used = mark;
            return hrc;
        }
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return rc;
}
/*
 * H-41（2026-12-31）：按主体删除是**驱动 CLEANUP 的唯一删除入口**（见 stfs_win.c 的
 *   StfsWinCleanupBody → dir_remove_subject），但这里长期漏了释放窗口：旧实现只给按名删除
 *   `stfs_meta_dir_remove` 包了 release_enter/exit，按主体删（以及它的兜底扫描）没有 ⇒
 *   卷 free 低于 70 的 5% 保留线时，删除事务的元数据分配被 NORMAL 闸门拒成 NO_SPACE；
 *   CLEANUP 失败后驱动保留 DEL 墓碑，对象永久 DELETE_PENDING、空间不回收。
 *
 * 这里在所有出口外层统一开窗（与 stfs_meta_dir_remove 同款）：窗口内的小额分配
 *   （≤ STFS_META_RELEASE_BORROW_MAX 簇/次）转 EMERGENCY 借保留线完成删除；退出后
 *   断言 depth 回到进入时水位（不成对即 CORRUPT，不把常驻窗口留进上下文）。
 */
stfs_status_t stfs_meta_dir_remove_subject(stfs_handle_t volume, const stfs_subject_t *subject,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t mark;
    stfs_status_t rrc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    mark = stfs_meta_ctx_i(wctx)->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_remove_subject_impl(volume, subject, recursive, mark_only, affected, affected_count);
    stfs_meta_release_exit(wctx);
    if (stfs_meta_ctx_i(wctx)->release_op_depth != mark) {
        return STFS_ERR_CORRUPT;   /* 窗口没配对：宁可响亮失败，也不静默把常驻窗口留在上下文里 */
    }
    return rrc;
}
/* 跨块/跨父改名：属性记录存在**父目录块**的属性槽区（attrs_slot 是块内下标）。
 * 只把 dirent 抄到新块、不搬属性槽 ⇒ 新块读到空槽：枚举看得到名字（大小/属性为空或 0），
 * 按名/按属性查不到（B-09 跨目录 Move-Item 丢数据的实因）。
 * 这里把源块属性记录迁到目的块的新槽（文件改 folder_id 到新父；目录记录 folder_id=自身不动），
 * 清除源槽，并返回目的槽号给调用方写回 ne.attrs_slot 与主体行 attrs_slot。
 * 只在两份调用方缓冲里改，失败返回时盘上未变。 */
static stfs_status_t dir_rename_attr_move(uint8_t *sbuf, const stfs_meta_dir_head_t *sdh,
                                          uint32_t src_slot, uint32_t is_file,
                                          uint32_t new_parent_id,
                                          uint8_t *dbuf, const stfs_meta_dir_head_t *ddh,
                                          uint32_t *out_dst_slot)
{
    uint32_t sstride, dstride, dst_slot = 0u;
    uint8_t *sattrs, *dattrs;
    stfs_file_attrs_t v1;
    stfs_meta_attr_v2_t v2;
    stfs_status_t rc;

    if (sbuf == NULL || sdh == NULL || dbuf == NULL || ddh == NULL || out_dst_slot == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    sstride = stfs_meta_attr_stride_for_version(sdh->version);
    dstride = stfs_meta_attr_stride_for_version(ddh->version);
    sattrs = sbuf + sdh->attrs_off;
    dattrs = dbuf + ddh->attrs_off;
    rc = stfs_meta_attrs_area_get_v2(sattrs, sdh->attrs_cap, sstride, src_slot, &v1, &v2);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_attrs_area_alloc_any(dattrs, ddh->attrs_cap, dstride, &dst_slot);
    if (rc != STFS_OK) { return rc; }
    if (is_file != 0u) { v1.folder_id = new_parent_id; }
    if (dstride == STFS_META_ATTR_REC_V2_BYTES) {
        v2.v1 = v1;
        rc = stfs_meta_attrs_area_put_v2(dattrs, ddh->attrs_cap, dstride, dst_slot, &v2);
    } else if (sstride == STFS_META_ATTR_REC_V2_BYTES) {
        /* 2026-12-21（跨父 Move e2e 0x80070032）：源父目录已升 v2、目标父目录还是 v1 时，
         * 旧实现一律 NOT_SUPPORTED。若源 v2 记录尾部全是 v1 默认值（mode 0755/0644、uid/gid 0、
         * SD/xattr 空、reserved 0）⇒ 写 v1 无损，放行；有真实 v2 尾部（ACL/mode/owner 等）仍如实拒。 */
        uint32_t want_mode = (is_file != 0u) ? 0644u : 0755u;
        int lossless = (v2.attr_ver == STFS_META_ATTR_V2_VERSION && v2.attr_flags == 0u &&
                        v2.uid == 0u && v2.gid == 0u &&
                        v2.special_bits == (v1.ntfs_attrs & STFS_META_ATTR_SPECIAL_MASK) &&
                        v2.sd_cluster == 0ull && v2.sd_bytes == 0u && v2.sd_crc32c == 0u &&
                        v2.xattr_cluster == 0ull && v2.xattr_bytes == 0u && v2.xattr_crc32c == 0u &&
                        v2.sec_flags == 0u && v2.reserved0 == 0u) ? 1 : 0;
        if (lossless != 0) {
            uint32_t ri;
            for (ri = 0u; ri < 40u; ri++) {
                if (v2.reserved[ri] != 0u) { lossless = 0; break; }
            }
        }
        if ((v1.ntfs_attrs & STFS_META_WIN_ATTR_READONLY) != 0u) { want_mode &= ~0222u; }
        if (v2.posix_mode != want_mode) { lossless = 0; }
        if (lossless == 0) { return STFS_ERR_NOT_SUPPORTED; }
        rc = stfs_meta_attrs_area_put_v1_any(dattrs, ddh->attrs_cap, dstride, dst_slot, &v1);
    } else {
        rc = stfs_meta_attrs_area_put_v1_any(dattrs, ddh->attrs_cap, dstride, dst_slot, &v1);
    }
    if (rc != STFS_OK) { return rc; }
    stfs_meta_attrs_area_clear_any(sattrs, sdh->attrs_cap, sstride, src_slot);
    *out_dst_slot = dst_slot;
    return STFS_OK;
}

/* 跨父移动时若源块属性是 v2、目的父目录仍 v1：把目的块就地升 v2，才能无损搬 SD/xattr 尾。
 * 否则 dir_rename_attr_move 对带真实 SD 的 v2 源只能 NOT_SUPPORTED（Move e2e 0x80070032）。 */
static stfs_status_t dir_rename_dst_v2_ready(uint8_t *dbuf, uint32_t dgot,
                                             const stfs_meta_dir_head_t *sdh,
                                             stfs_meta_dir_head_t *ddh,
                                             stfs_meta_dirview_t *ddv)
{
    stfs_meta_dir_head_t nh;
    stfs_status_t rc;

    if (stfs_meta_attr_stride_for_version(sdh->version) !=
        stfs_meta_attr_stride_for_version(STFS_META_DIR_VERSION_V2)) {
        return STFS_OK;
    }
    if (ddh->version == STFS_META_DIR_VERSION_V2) { return STFS_OK; }
    if (ddh->version != 1u) { return STFS_ERR_CORRUPT; }
    rc = stfs_meta_dirhead_upgrade_v2(dbuf, dgot, dbuf, dgot, &nh);
    if (rc != STFS_OK) { return rc; }
    *ddh = nh;
    return stfs_meta_dirview_init(ddv, stfs_meta_dirhead_entries(dbuf),
                                  ddh->entry_bytes, ddh->entry_cap);
}

/* 改名的另一条尾巴：改名**前已打开**的句柄槽仍记着旧 parent / 旧 attrs_slot。
 * 属性槽换了块/目录之后，拿同一句柄读属性（size/时间/NTFS 位）会读旧槽（空槽）⇒ 假失败/0。
 * 提交成功后按主体刷新所有同主体打开槽；提交失败不调用（盘上未变）。 */
static void dir_rename_refresh_slots(stfs_meta_context_t *ctx, const stfs_subject_t *subject,
                                     const stfs_subject_t *new_parent, uint32_t new_slot)
{
    uint32_t i;

    if (ctx == NULL || subject == NULL || new_parent == NULL || ctx->handle_slots == NULL) {
        return;
    }
    for (i = 0u; i < ctx->handle_capacity; i++) {
        stfs_meta_handle_slot_t *s = &ctx->handle_slots[i];
        if (s->magic == STFS_META_SLOT_MAGIC && s->kind != STFS_META_SLOT_NONE &&
            s->subject.kind == subject->kind && s->subject.a == subject->a &&
            s->subject.b == subject->b) {
            s->parent = *new_parent;
            s->attrs_slot = new_slot;
            s->has_parent = 1u;
        }
    }
}

/* ★2026-12-21（oldtix2 残①）：改名成功 ⇒ 源父目录（以及跨父时的目标父目录）
 *   modified_ns 前进（best-effort；同父只推一次）。 */
static void dir_rename_touch_parents(stfs_handle_t volume,
                                     const stfs_rename_options_t *opts, int same_parent)
{
    (void)stfs_meta_dir_touch_parent_mtime(volume, opts->src_parent, 0);
    if (same_parent == 0) {
        (void)stfs_meta_dir_touch_parent_mtime(volume, opts->dst_parent, 0);
    }
}

/* 目录改名的环检查：沿 dst_parent 的主体表父指针上溯，是否遇到 src 目录主体。
 * 命中（dst_parent 是 src 自身或其后代）⇒ INVALID_ARG；不让 rename 把目录挂进自己的子树
 * （形成环后整棵子树从命名空间不可达，且后续遍历/删除都会绕圈）。 */
static stfs_status_t dir_rename_check_no_cycle(stfs_meta_context_t *ctx,
                                              const stfs_subject_t *src,
                                              const stfs_subject_t *dst_parent)
{
    uint32_t cur;
    uint32_t total;
    uint32_t guard;

    if (ctx == NULL || src == NULL || dst_parent == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (src->kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        return STFS_OK;                 /* 文件改名不可能形成目录环 */
    }
    cur = (uint32_t)dst_parent->a;
    total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
    for (guard = 0u; guard <= total + 1u; guard++) {
        uint32_t i;
        uint32_t next = 0u;
        uint32_t found = 0u;

        if ((uint64_t)cur == src->a) {
            return STFS_ERR_INVALID_ARG; /* dst_parent 是 src 自身或其子孙 */
        }
        if (cur == 0u) {
            return STFS_OK;             /* 到根目录：不是子孙 */
        }
        for (i = 0u; i < total; i++) {
            const stfs_meta_subject_entry_t *row =
                &stfs_meta_ctx_i(ctx)->subject_table.entries[i];
            if (row->subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG &&
                row->subject.b == 0u && row->subject.a == (uint64_t)cur &&
                row->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) {
                next = row->parent_folder_id;
                found = 1u;
                break;
            }
        }
        if (found == 0u) {
            return STFS_OK;             /* 父链缺行：不凭空猜测为环 */
        }
        cur = next;
    }
    return STFS_ERR_INVALID_ARG;        /* 父链成环/过长：畸形结构，拒改 */
}

stfs_status_t stfs_meta_dir_rename(stfs_handle_t volume,
                                   const stfs_rename_options_t *opts,
                                   stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *ctx;
    stfs_subject_t ssubj, dsubj;
    stfs_meta_dirview_t sdv, ddv;
    stfs_meta_dir_head_t sdh, ddh;
    stfs_meta_dirent_t e;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t *acc;             /* H-37：dir_scratch 尾槽（原栈 320 B） */
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *sbuf;
    stfs_subject_t schunk;          /* 源条目所在块的主体（块 i>0 ≠ 目录自身主体） */
    stfs_subject_t dchunk;          /* 目的目录末块的主体 */
    /* 目的目录载荷的局部缓冲：必须够装**一块**（`dir_chunk_load` 按
     * `STFS_META_DIR_CAP_BYTES` 读；曾用 INIT(2048) ⇒ 栈上越界写 2040 B ⇒ 崩溃）。 */
    uint8_t *dbuf;                   /* H-37：ctx->dir_scratch（原栈 4088 B） */
    uint32_t sgot = 0u, dgot = 0u;
    uint32_t s_last_index = 0u, d_last_index = 0u;
    stfs_status_t rc;
    int same_parent;

    if (opts == NULL || opts->src_name == NULL || opts->dst_name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->on_conflict != 0u || opts->allow_cross_subvol != 0u) {
        /* API 有这两个字段，但本实现未落地其语义 ⇒ 如实报不支持（不发明）。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    dbuf = stfs_meta_ctx_i(ctx)->dir_scratch;
    acc = (stfs_subject_t *)(void *)(stfs_meta_ctx_i(ctx)->dir_scratch + STFS_META_DIR_CAP_BYTES);
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    /* B1.2 裁定（2026-12-21 12:00）：名字闸门只管「改到该名」（目的名）；
     * 源名是改名离开（把老名字挪走）⇒ 不查（老 .Trash 目录可 ren 走）。 */
    rc = stfs_meta_check_name_at(opts->dst_name, STFS_META_MAX_NAME_BYTES, NULL,
                                 (opts->dst_parent == volume || opts->dst_parent == STFS_HANDLE_INVALID)
                                     ? 1u : 0u, NULL);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_INIT_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    rc = stfs_meta_dir_parent_subject(volume, opts->src_parent, &ssubj);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dir_parent_subject(volume, opts->dst_parent, &dsubj);
    if (rc != STFS_OK) {
        return rc;
    }
    same_parent = (ssubj.kind == dsubj.kind && ssubj.a == dsubj.a && ssubj.b == dsubj.b) ? 1 : 0;
    /*
     * ★2027-01-02（H-279）：同父/跨父都必须在**全链**上判重，不能只看末块。
     *   根目录链化后旧名条目可能落在块 i<last：只读末块会漏掉"目标名已存在"，
     *   于是改名照常插入而制造两个同名活条目（枚举见两个 f1、open 取到旧对象）。
     *   源先查（源缺 ⇒ NOT_FOUND，保持原错误优先序），命中后若目标名已存在
     *   ⇒ ALREADY_EXISTS；且在 ensure_room（可能扩块）之前完成，冲突时不改盘。
     *   dbuf（dir_scratch）此刻空闲：source/dest 块还没载入。
     */
    {
        stfs_meta_dirent_t chk_e;
        uint32_t chk_idx = 0u;
        stfs_status_t chk_rc = stfs_meta_dir_find_entry(volume, &ssubj, opts->src_name,
                                                       &chk_e, &chk_idx, dbuf);
        if (chk_rc != STFS_OK) {
            return chk_rc;                /* NOT_FOUND / CORRUPT */
        }
        chk_rc = stfs_meta_dir_find_entry(volume, &dsubj, opts->dst_name,
                                          &chk_e, &chk_idx, dbuf);
        if (chk_rc == STFS_OK) {
            return STFS_ERR_ALREADY_EXISTS;   /* on_conflict = 0 ⇒ 冲突即拒（任意块） */
        }
        if (chk_rc != STFS_ERR_NOT_FOUND) {
            return chk_rc;
        }
    }
    /* 2026-12-21（F+ Recycle 第二刀：rename 目标目录 `$Recycle.Bin\<SID>` 已有 desktop.ini + $I + $R
     *   共 3 槽，Shell 先建新 $I ⇒ 4 槽满；随后 FileRenameInformation 要把源 $R 移进来，
     *   旧 dir_rename 不调 ensure_room，dir_rename_attr_move/dirview_insert 满槽直接 NO_SPACE
     *   (-70) ⇒ 驱动映成 STATUS_DISK_FULL(0xC000007F) ⇒ Shell 弹『空间不足…需要 3 字节』。
     *   与 dir_create 同一道扩容闸：在读取源/目标载荷与 obj_scratch 之前先保证目标目录
     *   末块既有空闲属性槽也放得下新条目（跨父/同父都走；同父源在旧块时也能扩到新块）。 */
    rc = stfs_meta_dir_ensure_room(volume, &dsubj, opts->dst_name);
    if (rc != STFS_OK) {
        return rc;
    }
    sbuf = ctx->obj_scratch;

    /* 同父目录也可能已经链化：源条目不一定在末块。旧实现只查末块，
     * 因此根目录超过单块容量后 wa_tmp 等早期条目会被误报 NOT_FOUND。
     * 对“源在早块、目标落末块”单独走双缓冲事务；同块仍由下方原路径处理。 */
    if (same_parent != 0) {
        int32_t chain_count = dir_chain_manifest(volume, &ssubj, NULL, 0u, NULL);
        uint32_t src_index = 0u;
        uint32_t dst_index;
        stfs_meta_dirent_t moved;
        if (chain_count < 0) { return (stfs_status_t)chain_count; }
        dst_index = (uint32_t)chain_count - 1u;
        rc = dir_chain_find(volume, &ssubj, opts->src_name, sbuf, &moved, &src_index, NULL, NULL);
        if (rc != STFS_OK) { return rc; }
        if (src_index != dst_index) {
            stfs_meta_dirent_t ne;
            uint32_t new_slot = moved.attrs_slot;
            /* 目的块先读进局部 dbuf（load_ex 的 dir_chain_manifest 会借用 obj_scratch，
             * 所以源块 sbuf=obj_scratch 必须后读，否则会被目的链校验覆盖）。 */
            rc = stfs_meta_dir_load_ex(volume, &dsubj, dbuf, &ddv, &ddh, &dgot, &dchunk);
            if (rc != STFS_OK) { return rc; }
            if (stfs_meta_dirview_find(&ddv, opts->dst_name, &e, NULL) == STFS_OK) {
                return STFS_ERR_ALREADY_EXISTS;
            }
            rc = stfs_meta_dir_load_chunk(volume, &ssubj, src_index, sbuf, &sdh, &schunk, &sgot);
            if (rc != STFS_OK) { return rc; }
            rc = stfs_meta_dirview_init(&sdv, stfs_meta_dirhead_entries(sbuf),
                                        sdh.entry_bytes, sdh.entry_cap);
            if (rc != STFS_OK) { return rc; }
            rc = dir_rename_dst_v2_ready(dbuf, dgot, &sdh, &ddh, &ddv);
            if (rc != STFS_OK) { return rc; }
            ne = moved;
            ne.name_len = 0u;
            while (ne.name_len < STFS_META_MAX_NAME_BYTES && opts->dst_name[ne.name_len] != '\0') {
                ne.name_len++;
            }
            if (ne.name_len == 0u) { return STFS_ERR_NAME_INVALID; }
            ne.name = opts->dst_name;
            ne.name_hash = stfs_meta_name_hash(opts->dst_name);
            rc = dir_rename_attr_move(sbuf, &sdh, moved.attrs_slot,
                                      ((moved.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) ? 1u : 0u,
                                      (uint32_t)dsubj.a, dbuf, &ddh, &new_slot);
            if (rc != STFS_OK) { return rc; }
            ne.attrs_slot = new_slot;
            rc = stfs_meta_dirview_insert(&ddv, &ne);
            if (rc != STFS_OK) { return rc; }
            rc = stfs_meta_dirview_tombstone(&sdv, opts->src_name);
            if (rc != STFS_OK) { return rc; }
            stfs_meta_dirhead_set_entry_bytes(sbuf, sdv.used);
            stfs_meta_dirhead_set_entry_bytes(dbuf, ddv.used);
            rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
            if (rc == STFS_OK) {
                rc = stfs_meta_txn_stage_write(volume, &schunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                               (uint64_t)schunk.a, 0u, 0u, sbuf, sgot);
            }
            if (rc == STFS_OK) {
                rc = stfs_meta_txn_stage_write(volume, &dchunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                               (uint64_t)dchunk.a, 0u, 0u, dbuf, dgot);
            }
            /*
             * ★ R9：**跨目录**改名必须把反向指针跟着改（查到旧父目录是「看起来完全正常」的最坏错误）。
             *   必须在**同一次提交**里写：主体表行与目录项一起落盘，否则中途掉电会留下
             *   「条目在新目录、行还指旧目录」的形态。
             *   失败要回滚内存镜像（提交没生效时盘上没变，内存不能先变）。
             */
            {
                uint32_t old_pid = 0u, old_slot = 0u;
                uint32_t ridx = 0u;
                uint32_t is_file = ((moved.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) ? 1u : 0u;

                if (is_file != 0u &&
                    stfs_meta_subject_index(stfs_meta_ctx_of(volume), &moved.subject, &ridx) ==
                        STFS_OK) {
                    old_pid = stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->subject_table.entries[ridx].parent_folder_id;
                    old_slot = stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->subject_table.entries[ridx].attrs_slot;
                }
                /* 先改内存行，再提交（这样行与目录项**同一次落盘**）；失败则回滚。 */
                if (is_file != 0u) {
                    stfs_meta_subject_reverse_ptr_set(stfs_meta_ctx_of(volume), &moved.subject,
                                                      (uint32_t)dsubj.a, new_slot);
                }
                if (rc == STFS_OK) { rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL); }
                if (rc != STFS_OK) {
                    (void)stfs_meta_txn_abort(volume, txn);
                    if (is_file != 0u && ridx < stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->subject_table.head.count) {
                        /* 提交没生效 ⇒ 盘上没变，内存镜像也不能先变 */
                        stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->subject_table.entries[ridx].parent_folder_id = old_pid;
                        stfs_meta_ctx_i(stfs_meta_ctx_of(volume))->subject_table.entries[ridx].attrs_slot = old_slot;
                    }
                    return rc;
                }
            }
            /* ★2026-12-03：源/目标两侧的条目都变了（旧名 TOMB、新名插入）⇒ 两个目录索引都作废。
             *   MUT_RENAME（仅测试构建）：跳过 ⇒ 改名后按新名查找必须红。 */
            dir_rename_refresh_slots(ctx, &moved.subject, &dsubj, new_slot);
#ifndef STFS_DIR_IDX_MUT_RENAME
            {
                uint32_t new_off = 0u;

                if (stfs_meta_dirview_find(&ddv, opts->dst_name, NULL, &new_off) == STFS_OK) {
                    stfs_meta_dir_index_note_remove(ctx, &ssubj, moved.subject.a, moved.attrs_slot);
                    stfs_meta_dir_index_note_insert(ctx, &dsubj, stfs_meta_name_fold_hash(opts->dst_name),
                                                    moved.subject.a, dst_index, new_off, new_slot);
                } else {
                    stfs_meta_dir_index_invalidate(ctx, &ssubj);
                    stfs_meta_dir_index_invalidate(ctx, &dsubj);
                }
            }
#endif
            if (affected != NULL && affected_count != NULL) {
                affected[0] = ssubj; affected[1] = dsubj; *affected_count = 2u;
            } else if (affected_count != NULL) { *affected_count = 2u; }
            dir_usn_rename(ctx, (uint64_t)moved.subject.a, (uint64_t)ssubj.a,
                           opts->src_name, (uint64_t)dsubj.a, opts->dst_name);
            dir_rename_touch_parents(volume, opts, same_parent);
            if ((moved.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
                uint32_t pf = ((sdh.flags & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) != 0u) ? 1u : 0u;
                uint32_t have = (pf != 0u || dir_is_recycle_bin_name(opts->src_name) != 0) ? 1u : 0u;
                uint32_t want = (pf != 0u || dir_is_recycle_bin_name(opts->dst_name) != 0) ? 1u : 0u;

                dir_scope_flag_on_rename(volume, &moved.subject, 1u, have, want);
            }
            return STFS_OK;
        }
    }

    /* 目的目录**先读**进局部缓冲（source 读进 obj_scratch；subject_read 会占用它）。 */
    if (same_parent == 0) {
        int32_t dcount = dir_chain_manifest(volume, &dsubj, NULL, 0u, NULL);
        if (dcount < 0) { return (stfs_status_t)dcount; }
        d_last_index = (uint32_t)dcount - 1u;
        rc = stfs_meta_dir_load_ex(volume, &dsubj, dbuf, &ddv, &ddh, &dgot, &dchunk);
        if (rc != STFS_OK) {
            return rc;
        }
        if (stfs_meta_dirview_find(&ddv, opts->dst_name, &e, NULL) == STFS_OK) {
            return STFS_ERR_ALREADY_EXISTS;      /* on_conflict = 0 ⇒ 冲突即拒 */
        }
    }
    if (same_parent == 0) {
        /* 2026-12-21（跨父 Move e2e：根目录已链化后 RenMetaRc=40）：旧代码只读源目录**末块**，
         * 源条目在早块（如根的 rt3 被 13 个后续目录项挤到前一块）⇒ 假 NOT_FOUND。
         * 跨父必须全链定位源条目，再把**源块**装进 sbuf 供属性搬移/墓碑；目的块仍留 dbuf。 */
        int32_t scount = dir_chain_manifest(volume, &ssubj, NULL, 0u, NULL);
        uint32_t sinx = 0u;
        stfs_meta_dirent_t se;

        if (scount < 0) { return (stfs_status_t)scount; }
        rc = dir_chain_find(volume, &ssubj, opts->src_name, sbuf, &se, &sinx, NULL, NULL);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dir_load_chunk(volume, &ssubj, sinx, sbuf, &sdh, &schunk, &sgot);
        if (rc != STFS_OK) { return rc; }
        rc = stfs_meta_dirview_init(&sdv, stfs_meta_dirhead_entries(sbuf),
                                   sdh.entry_bytes, sdh.entry_cap);
        if (rc != STFS_OK) { return rc; }
    } else {
        int32_t pcount = dir_chain_manifest(volume, &ssubj, NULL, 0u, NULL);
        if (pcount < 0) { return (stfs_status_t)pcount; }
        s_last_index = (uint32_t)pcount - 1u;
        rc = stfs_meta_dir_load_ex(volume, &ssubj, sbuf, &sdv, &sdh, &sgot, &schunk);
        if (rc != STFS_OK) {
            return rc;
        }
    }
    rc = stfs_meta_dirview_find(&sdv, opts->src_name, &e, NULL);
    if (rc != STFS_OK) {
        return rc;                               /* NOT_FOUND / CORRUPT */
    }
    if (same_parent == 0 && (e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
        rc = dir_rename_check_no_cycle(ctx, &e.subject, &dsubj);
        if (rc != STFS_OK) {
            return rc;                           /* 目录移入自身/自身子孙 ⇒ 拒 */
        }
    }
    if (same_parent == 1) {
        /* 同父：先插新名（可能因空间/冲突失败），再打旧墓碑；**同一主体只暂存一次**。 */
        stfs_meta_dirent_t ne = e;
        uint16_t nlen = 0u;
        while (nlen < STFS_META_MAX_NAME_BYTES && opts->dst_name[nlen] != '\0') {
            nlen++;
        }
        if (nlen == 0u) {
            return STFS_ERR_NAME_INVALID;
        }
        ne.name_len = nlen;
        ne.name = opts->dst_name;
        ne.name_hash = stfs_meta_name_hash(opts->dst_name);
        {
            /* 目的名预检：语义上"目标已存在"应报 ALREADY_EXISTS（而非让插入器报 NAME_CONFLICT）*/
            stfs_meta_dirent_t tmp;
            if (stfs_meta_dirview_find(&sdv, opts->dst_name, &tmp, NULL) == STFS_OK) {
                return STFS_ERR_ALREADY_EXISTS;
            }
        }
        rc = stfs_meta_dirview_insert(&sdv, &ne);
        if (rc != STFS_OK) {
            return rc;                           /* NAME_CONFLICT / NO_SPACE */
        }
        rc = stfs_meta_dirview_tombstone(&sdv, opts->src_name);
        if (rc != STFS_OK) {
            return rc;
        }
        stfs_meta_dirhead_set_entry_bytes(sbuf, sdv.used);
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_stage_write(volume, &schunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                           (uint64_t)schunk.a, 0u, 0u, sbuf, sgot);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
        }
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            return rc;
        }
        /* task-7：改名 = 旧行移除 + 新行插入（同表增量维护；失败才整表作废）。 */
#ifndef STFS_DIR_IDX_MUT_RENAME
        {
            uint32_t new_off = 0u;

            if (stfs_meta_dirview_find(&sdv, opts->dst_name, NULL, &new_off) == STFS_OK) {
                stfs_meta_dir_index_note_remove(ctx, &ssubj, e.subject.a, e.attrs_slot);
                stfs_meta_dir_index_note_insert(ctx, &ssubj, stfs_meta_name_fold_hash(opts->dst_name),
                                                e.subject.a, s_last_index, new_off, e.attrs_slot);
            } else {
                stfs_meta_dir_index_invalidate(ctx, &ssubj);
            }
        }
#endif
        if (affected != NULL && affected_count != NULL) {
            affected[0] = ssubj;
            *affected_count = 1u;
        } else if (affected_count != NULL) {
            *affected_count = 1u;
        }
        dir_usn_rename(ctx, (uint64_t)e.subject.a, (uint64_t)ssubj.a,
                       opts->src_name, (uint64_t)dsubj.a, opts->dst_name);
        dir_rename_touch_parents(volume, opts, same_parent);
        if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
            uint32_t pf = ((sdh.flags & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) != 0u) ? 1u : 0u;
            uint32_t have = (pf != 0u || dir_is_recycle_bin_name(opts->src_name) != 0) ? 1u : 0u;
            uint32_t want = (pf != 0u || dir_is_recycle_bin_name(opts->dst_name) != 0) ? 1u : 0u;

            dir_scope_flag_on_rename(volume, &e.subject, 1u, have, want);
        }
        return STFS_OK;
    }

    /* 跨父：源载荷已在 obj_scratch；先在 dbuf 里插新条目，再打源墓碑，最后一次事务写两个主体。 */
    rc = dir_rename_dst_v2_ready(dbuf, dgot, &sdh, &ddh, &ddv);
    if (rc != STFS_OK) { return rc; }
    uint32_t dst_attr_slot = e.attrs_slot;
    {
        stfs_meta_dirent_t ne = e;
        uint16_t nlen = 0u;
        uint32_t new_slot = e.attrs_slot;
        while (nlen < STFS_META_MAX_NAME_BYTES && opts->dst_name[nlen] != '\0') {
            nlen++;
        }
        if (nlen == 0u) {
            return STFS_ERR_NAME_INVALID;
        }
        ne.name_len = nlen;
        ne.name = opts->dst_name;
        ne.name_hash = stfs_meta_name_hash(opts->dst_name);
        rc = dir_rename_attr_move(sbuf, &sdh, e.attrs_slot,
                                  ((e.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) ? 1u : 0u,
                                  (uint32_t)dsubj.a, dbuf, &ddh, &new_slot);
        if (rc != STFS_OK) { return rc; }
        ne.attrs_slot = new_slot;
        rc = stfs_meta_dirview_insert(&ddv, &ne);
        if (rc != STFS_OK) {
            return rc;
        }
        dst_attr_slot = new_slot;
        stfs_meta_dirhead_set_entry_bytes(dbuf, ddv.used);
    }
    rc = stfs_meta_dirview_tombstone(&sdv, opts->src_name);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_dirhead_set_entry_bytes(sbuf, sdv.used);
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &schunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)schunk.a, 0u, 0u, sbuf, sgot);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &dchunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)dchunk.a, 0u, 0u, dbuf, dgot);
    }
    /*
     * ★ R9：**跨父目录**改名 ⇒ 反向指针必须跟着改（这是本函数的**主**路径；
     *   上面 `same_parent` 分支另有一处同样处理）。必须在**同一次提交**里写，
     *   否则中途掉电会留下「条目在新目录、行还指旧目录」的形态。
     */
    {
        uint32_t old_pid = 0u, old_slot = 0u;
        uint32_t ridx = 0u;
        uint32_t have_row = 0u;

        /* 文件与目录都要跟随跨父移动更新反向指针：目录的 parent_folder_id 是
         * 上述环检查与重开句柄取属性的父链权威，留在旧父会让下一次移入检查读错链。 */
        if (stfs_meta_subject_index(ctx, &e.subject, &ridx) == STFS_OK) {
            have_row = 1u;
            old_pid = stfs_meta_ctx_i(ctx)->subject_table.entries[ridx].parent_folder_id;
            old_slot = stfs_meta_ctx_i(ctx)->subject_table.entries[ridx].attrs_slot;
            stfs_meta_subject_reverse_ptr_set(ctx, &e.subject, (uint32_t)dsubj.a, dst_attr_slot);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
        }
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            if (have_row != 0u) {
                stfs_meta_ctx_i(ctx)->subject_table.entries[ridx].parent_folder_id = old_pid;
                stfs_meta_ctx_i(ctx)->subject_table.entries[ridx].attrs_slot = old_slot;
            }
            return rc;
        }
    }
    /* task-7：跨父改名 ⇒ 源表移除旧行 + 目标表插入新行（失败才整表作废）。 */
    dir_rename_refresh_slots(ctx, &e.subject, &dsubj, dst_attr_slot);
#ifndef STFS_DIR_IDX_MUT_RENAME
    {
        uint32_t new_off = 0u;

        if (stfs_meta_dirview_find(&ddv, opts->dst_name, NULL, &new_off) == STFS_OK) {
            stfs_meta_dir_index_note_remove(ctx, &ssubj, e.subject.a, e.attrs_slot);
            stfs_meta_dir_index_note_insert(ctx, &dsubj, stfs_meta_name_fold_hash(opts->dst_name),
                                            e.subject.a, d_last_index, new_off, dst_attr_slot);
        } else {
            stfs_meta_dir_index_invalidate(ctx, &ssubj);
            stfs_meta_dir_index_invalidate(ctx, &dsubj);
        }
    }
#endif
    if (affected != NULL && affected_count != NULL) {
        affected[0] = ssubj;
        affected[1] = dsubj;
        *affected_count = 2u;
    } else if (affected_count != NULL) {
        *affected_count = 2u;
    }
    dir_usn_rename(ctx, (uint64_t)e.subject.a, (uint64_t)ssubj.a,
                   opts->src_name, (uint64_t)dsubj.a, opts->dst_name);
    dir_rename_touch_parents(volume, opts, same_parent);
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
        uint32_t have = (((sdh.flags & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) != 0u) ||
                         dir_is_recycle_bin_name(opts->src_name) != 0) ? 1u : 0u;
        uint32_t want = (((ddh.flags & STFS_META_DIR_FLAG_NO_SOFT_RETAIN) != 0u) ||
                         dir_is_recycle_bin_name(opts->dst_name) != 0) ? 1u : 0u;

        dir_scope_flag_on_rename(volume, &e.subject, 1u, have, want);
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_dir_link(stfs_handle_t volume, stfs_handle_t target,
                                 stfs_handle_t parent, const char *name, uint32_t symbolic)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *tslot;
    stfs_subject_t psubj;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    stfs_meta_dirent_t tmp;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    stfs_subject_t pchunk;
    uint32_t got = 0u;
    uint32_t chunk_index = 0u;
    uint32_t l_last_index = 0u;
    uint32_t nlen;
    stfs_status_t rc;

    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (symbolic != 0u) {
        /* 符号链接的载荷格式未定义 ⇒ 如实报不支持，不发明盘上格式。 */
        return STFS_ERR_NOT_SUPPORTED;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    rc = stfs_meta_check_name_at(name, STFS_META_MAX_NAME_BYTES, NULL,
                                 (parent == volume || parent == STFS_HANDLE_INVALID) ? 1u : 0u,
                                 NULL);
    if (rc != STFS_OK) {
        return rc;
    }
    tslot = stfs_meta_slot_of(target, volume);
    if (tslot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_dir_parent_subject(volume, parent, &psubj);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_INIT_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    /* 全链查重（条目可能在链上任意一块） */
    rc = stfs_meta_dir_find_entry(volume, &psubj, name, &tmp, &chunk_index, buf);
    if (rc == STFS_OK) {
        return STFS_ERR_ALREADY_EXISTS;
    }
    if (rc != STFS_ERR_NOT_FOUND) {
        return rc;
    }
    /* 满则按需扩一块（扩容规则只在 ensure_room 一处），再读末块并取**块主体** */
    rc = stfs_meta_dir_ensure_room(volume, &psubj, name);
    if (rc != STFS_OK) {
        return rc;
    }
    {
        int32_t lcount = dir_chain_manifest(volume, &psubj, NULL, 0u, NULL);
        if (lcount < 0) { return (stfs_status_t)lcount; }
        l_last_index = (uint32_t)lcount - 1u;
    }
    rc = stfs_meta_dir_load_ex(volume, &psubj, buf, &dv, &dh, &got, &pchunk);
    if (rc != STFS_OK) {
        return rc;
    }
    nlen = 0u;
    while (nlen < STFS_META_MAX_NAME_BYTES && name[nlen] != '\0') {
        nlen++;
    }
    if (nlen == 0u) {
        return STFS_ERR_NAME_INVALID;
    }
    memset(&e, 0, sizeof(e));
    e.name_len = (uint16_t)nlen;
    e.flags = (tslot->kind == STFS_META_SLOT_DIR) ? STFS_META_DIRENT_FLAG_DIR : 0u;
    e.subject = tslot->subject;
    e.name_hash = stfs_meta_name_hash(name);
    e.name = name;
    /* 属性：在本目录属性区新建一条（复制目标的属性）。**没有反向指针** ⇒ 目标目录的
     * `link_count` 本版不递增（如实声明，属后续批次）。 */
    {
        uint32_t slot_idx = 0u;
        uint8_t *attrs = buf + dh.attrs_off;
        stfs_file_attrs_t at;
        rc = stfs_meta_attrs_area_alloc_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), &slot_idx);
        if (rc != STFS_OK) {
            return rc;
        }
        memset(&at, 0, sizeof(at));
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        at.class_ = (tslot->kind == STFS_META_SLOT_DIR) ? 1u : 0u;
        at.subject = tslot->subject;
        at.link_count = 1u;
        rc = stfs_meta_attrs_area_put_v1_any(attrs, dh.attrs_cap, stfs_meta_attr_stride_for_version(dh.version), slot_idx, &at);
        if (rc != STFS_OK) {
            return rc;
        }
        e.attrs_slot = slot_idx;
    }
    rc = stfs_meta_dirview_insert(&dv, &e);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_dirhead_set_entry_bytes(buf, dv.used);
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &pchunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)pchunk.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    /* ★2026-12-03：目标目录多了 1 条（硬链接）条目 ⇒ 该目录索引作废（**提交成功之后**）。
     *   MUT_LINK（仅测试构建）：跳过 ⇒ 建链后按名字查找必须红。 */
#ifndef STFS_DIR_IDX_MUT_LINK
    {
        uint32_t new_off = 0u;

        if (stfs_meta_dirview_find(&dv, name, NULL, &new_off) == STFS_OK) {
            stfs_meta_dir_index_note_insert(ctx, &psubj, stfs_meta_name_fold_hash_n(e.name, (uint32_t)e.name_len),
                                            e.subject.a, l_last_index, new_off, e.attrs_slot);
        } else {
            stfs_meta_dir_index_invalidate(ctx, &psubj);
        }
    }
#endif
    return STFS_OK;
}

stfs_status_t stfs_meta_dir_set_program_folder(stfs_handle_t volume, stfs_handle_t handle,
                                               uint32_t is_program, uint32_t propagate,
                                               stfs_subject_t *affected,
                                               uint32_t *affected_count)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *slot;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t txseq = 0u;
    uint8_t *buf;
    stfs_subject_t schunk;
    uint32_t got = 0u;
    uint32_t cur = 0u;
    uint32_t off = 0u;
    uint32_t found = 0u;
    uint32_t written;
    stfs_status_t rc;

    if (propagate != 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 子树传播留后续批次（不发明语义） */
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    slot = stfs_meta_slot_of(handle, volume);
    if (slot == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (slot->kind != STFS_META_SLOT_DIR) {
        return STFS_ERR_INVALID_ARG;        /* 只对目录设"程序文件夹" */
    }
    if (slot->has_parent == 0u) {
        return STFS_ERR_NOT_SUPPORTED;      /* 未知父目录 ⇒ 无法定位条目/属性（不猜） */
    }
    buf = ctx->obj_scratch;
    rc = stfs_meta_dir_load_ex(volume, &slot->parent, buf, &dv, &dh, &got, &schunk);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 按**主体匹配**找该条目的偏移（游标在 next 之后指向"该条目末尾"） */
    while (stfs_meta_dirview_next(&dv, &cur, &e) == STFS_OK) {
        if (e.subject.kind == slot->subject.kind && e.subject.a == slot->subject.a &&
            e.subject.b == slot->subject.b) {
            off = cur;                      /* 暂时记末尾；下面回退 */
            break;
        }
    }
    if (off == 0u) {
        return STFS_ERR_NOT_FOUND;          /* 父目录里找不到该主体（不一致） */
    }
    {
        uint32_t bytes = stfs_meta_dirent_bytes((uint32_t)e.name_len);
        if (bytes == 0u || bytes > off) {
            STFS_RET_CORRUPT();
        }
        off -= bytes;                       /* 回到条目起点 */
    }
    if (is_program != 0u) {
        e.flags = (uint16_t)(e.flags | STFS_META_DIRENT_FLAG_PROG);
    } else {
        e.flags = (uint16_t)(e.flags & (uint16_t)~STFS_META_DIRENT_FLAG_PROG);
    }
    written = stfs_meta_dirent_encode(buf + (uint32_t)(stfs_meta_dirhead_entries(buf) - buf) + off,
                                      dh.entry_cap - off, &e);
    if (written == 0u) {
        STFS_RET_CORRUPT();
    }
    /* 属性记录同步（两处一致） */
    {
        stfs_file_attrs_t at;
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        uint32_t dstride = stfs_meta_attr_stride_for_version(dh.version);
        if (stfs_meta_attrs_area_get_any(buf + dh.attrs_off, dh.attrs_cap, dstride,
                                         slot->attrs_slot, &at) == STFS_OK) {
            at.in_program_folder = (is_program != 0u) ? 1u : 0u;
            rc = stfs_meta_attrs_area_put_v1_any(buf + dh.attrs_off, dh.attrs_cap, dstride,
                                                 slot->attrs_slot, &at);
            if (rc != STFS_OK) {
                return rc;
            }
        }
    }
    found = 1u;
    (void)found;
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &schunk, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)slot->parent.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &txseq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        return rc;
    }
    /* ★2026-12-03（**清单 A 的 set_program_folder 行：故意不钩**）：
     *   本函数只改条目里的 PROG 位与属性记录，**名字与主体都没变**；而索引行存的是
     *   "名字哈希 → (块, 偏移) + 主体 a"，命中路径会到那个偏移**重新解码条目**，返回的
     *   flags / 属性槽都是块里的**当前值** ⇒ 索引不可能给出过期的属性。
     *   同样找不到任何能变红的用例（设计 §9.2），留着只是让下一次查找白重建一遍。 */
    if (affected != NULL && affected_count != NULL) {
        affected[0] = slot->parent;
        *affected_count = 1u;
    } else if (affected_count != NULL) {
        *affected_count = 1u;
    }
    return STFS_OK;
}

/* ==========================================================================
 * § 裁定 1（2026-11-12）：整树删除标记 + 空闲向下渗透 + 整块蒸发
 * ==========================================================================
 * 原文（四、删除与回收）见 meta.h 同名注释块。本段**只复用既有原语**：
 *   条目解码/编码、单块提交（dir_recycle_commit_chunk）、主体表可见引用、
 *   B10 归还通道（stfs_meta_object_release_deleted）。
 * 不新造盘上格式 —— 唯一新增是 dirent 的一个标志位（STFS_META_DIRENT_FLAG_TREE）。
 */

/* ==========================================================================
 * 2026-12-30（#19 + 复审 P1#4/P2#5）：目录整树回收覆盖**整条目录链**（块 0 + 全部续建块）。
 *   1) 所有扩展块行在**同一事务**里置 DEAD；对象区间暂存到 dst_cluster/dst_clusters
 *      （DEAD 行的未用字段），提交后按暂存值经 B10 通道还簇并清回 0，再落一次表把
 *      清零持久化。不设链长上限、不存在“逐块批提交中途失败留下父墓碑+活扩展行”的窗口。
 *   2) subject_index 找不到任一扩展主体 ⇒ 先整体校验后动手，返回 CORRUPT，不跳过。
 *   3) 无引用计数但有快照（refcount_enabled==0 && has_snapshots!=0）时，旧对象仍被快照
 *      引用：只记 orphan_clusters，绝不直接还簇（与文件删除路径 2913/2987 同口径）。
 * ========================================================================== */
static stfs_status_t dir_chain_mark_dead_stash(stfs_meta_context_t *ctx,
                                               const stfs_subject_t *base,
                                               uint32_t first, uint32_t last)
{
    uint32_t i;

    /* 先整体校验：任一扩展主体缺失 ⇒ CORRUPT（不动任何行）。 */
    for (i = first; i < last; i++) {
        stfs_subject_t s = dir_chunk_subject(base, i);
        uint32_t idx = 0u;

        if (stfs_meta_subject_index(ctx, &s, &idx) != STFS_OK) {
            return STFS_CORRUPT_CODE();
        }
    }
    for (i = first; i < last; i++) {
        stfs_subject_t s = dir_chunk_subject(base, i);
        uint32_t idx = 0u;
        stfs_meta_subject_entry_t *row;

        if (stfs_meta_subject_index(ctx, &s, &idx) != STFS_OK) {
            return STFS_CORRUPT_CODE();
        }
        row = &stfs_meta_ctx_i(ctx)->subject_table.entries[idx];
        row->dst_cluster = row->obj_cluster;
        row->dst_clusters = row->obj_clusters;
        row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
        stfs_meta_subject_dead_notify(ctx, idx);
        row->obj_cluster = 0u;
        row->obj_clusters = 0u;
        row->cursor = 0u;
        stfs_meta_subject_dirty_note(ctx, idx);
    }
    return STFS_OK;
}

typedef struct dir_stash_rel {
    stfs_cluster_t cluster;
    uint32_t       clusters;
    uint32_t       id;
} dir_stash_rel_t;

static stfs_status_t dir_commit_subject_table(stfs_handle_t volume);

/* 扩展块暂存区回收：**先整体校验、再清零并提交、成功后才还簇**。
 * 复审 P1（二次）：DEAD 行的 dst 是回收暂存不是活引用（ledger walker 已跳过 DEAD）；
 * 清零提交成功前绝不释放簇——否则提交失败/崩溃会留下“已释放却被当活引用”的字段。
 * subject_index 缺失 ⇒ CORRUPT（不静默跳过）。分批提交以复用固定工作区。 */
static stfs_status_t dir_release_stashed_exts(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                              const stfs_subject_t *base, uint32_t first, uint32_t last,
                                              uint64_t *out_clusters)
{
    uint32_t i;
    uint32_t mark;
    const uint32_t cap_n = 256u;
    dir_stash_rel_t *cap;
    stfs_status_t rc = STFS_OK;

    if (last <= first) { return STFS_OK; }
    for (i = first; i < last; i++) {
        stfs_subject_t s = dir_chunk_subject(base, i);
        uint32_t idx = 0u;
        if (stfs_meta_subject_index(ctx, &s, &idx) != STFS_OK) {
            return STFS_CORRUPT_CODE();   /* 主体缺失：不静默跳过 */
        }
    }
    mark = stfs_meta_ctx_i(ctx)->work_used;
    cap = (dir_stash_rel_t *)stfs_meta_work_acquire(ctx, cap_n * (uint32_t)sizeof(*cap));
    if (cap == NULL) { return STFS_ERR_BUFFER_TOO_SMALL; }
    i = first;
    while (i < last) {
        uint32_t n = 0u;
        uint32_t j;

        while (i < last && n < cap_n) {
            stfs_subject_t s = dir_chunk_subject(base, i);
            uint32_t idx = 0u;
            stfs_meta_subject_entry_t *row;
            if (stfs_meta_subject_index(ctx, &s, &idx) != STFS_OK) {
                stfs_meta_ctx_i(ctx)->work_used = mark;
                return STFS_CORRUPT_CODE();
            }
            row = &stfs_meta_ctx_i(ctx)->subject_table.entries[idx];
            cap[n].cluster = row->dst_cluster;
            cap[n].clusters = row->dst_clusters;
            cap[n].id = row->subject.a;
            row->dst_cluster = 0u;
            row->dst_clusters = 0u;
            stfs_meta_subject_dirty_note(ctx, idx);
            n += 1u;
            i += 1u;
        }
        rc = dir_commit_subject_table(volume);
        if (rc != STFS_OK) {
            (void)stfs_meta_tables_load(ctx);
            stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：镜像重载 ⇒ rdc 旧代不可信任 */
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;   /* R1：镜像重载后 map-shard 缓存不可信 */
            stfs_meta_ctx_i(ctx)->work_used = mark;
            return rc;                    /* 清零未落盘：不还簇，如实上浮 */
        }
        for (j = 0u; j < n; j++) {
            if (cap[j].cluster != 0u && cap[j].clusters != 0u) {
                if (stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
                    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += cap[j].clusters;
                } else {
                    uint64_t rel = stfs_meta_object_release_all_deleted(volume, cap[j].cluster,
                                                                        cap[j].clusters, cap[j].id);
                    if (out_clusters != NULL) { *out_clusters += rel; }
                }
            }
        }
    }
    stfs_meta_ctx_i(ctx)->work_used = mark;
    return STFS_OK;
}

/* 只落主体表（无用户对象）的提交：把扩展行清零的 dst 暂存字段持久化。 */
static stfs_status_t dir_commit_subject_table(stfs_handle_t volume)
{
    stfs_txn_id_t txn = 0u;
    stfs_seq_t seq = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_status_t rc;

    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc != STFS_OK) { return rc; }
    rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    if (rc != STFS_OK) { (void)stfs_meta_txn_abort(volume, txn); }
    return rc;
}

/** 回收**一条**目录条目：落真墓碑 + 主体行 DEAD + 经 B10 交还簇。
 *
 * 幂等：条目已经是 TOMB/RECYCLE/空 ⇒ 返回 NOT_FOUND（调用方按「已经没了」处理，不当错误）。
 * 顺序与回收站清扫一致：**先让盘上不再引用，再让分配器可复用**。
 */
/* ==========================================================================
 * H-44 P1-2（复审）：DEAD 行 dst 暂存的可重入清扫（全局）。
 *   缩尾第一笔把尾块行 DEAD+dst 暂存落盘，第二笔清 dst 失败/两笔间崩溃 ⇒ 尾块已不在链上，
 *   旧行留下 dst 字段（ledger 跳过 DEAD、cow 拒复用、release 只处理当前链）⇒ 簇不还、槽不可复用。
 *   这里按主体表全局扫描 DEAD 且 dst!=0 的行：每批 ≤4 行先清 dst 并提交（成功前绝不还簇），
 *   提交成功后才按 B10 还簇（无引用计数且有快照时只记 orphan_clusters，与删除同口径）。
 *   调用点：shrink 入口 / percolate 入口 / 挂载恢复（ledger.c RW 普通挂载）。
 * ========================================================================== */
stfs_status_t stfs_meta_dead_stash_reclaim(stfs_meta_context_t *ctx)
{
    stfs_handle_t volume;
    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    if (ctx->tables_present == 0u || stfs_meta_ctx_i(ctx)->subject_table.entries == NULL) { return STFS_OK; }
    volume = (stfs_handle_t)(uintptr_t)ctx;
    for (;;) {
        uint32_t total = stfs_meta_ctx_i(ctx)->subject_table.head.count;
        uint32_t idx[4], n = 0u, i;
        stfs_cluster_t clu[4];
        uint32_t cls[4], ids[4];
        stfs_status_t rc;
        for (i = 0u; i < total && n < 4u; i++) {
            stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[i];
            if (row->state != (uint32_t)STFS_SUBJECT_STATE_DEAD) { continue; }
            if (row->dst_cluster == 0u && row->dst_clusters == 0u) { continue; }
            idx[n] = i;
            clu[n] = row->dst_cluster;
            cls[n] = row->dst_clusters;
            ids[n] = (uint32_t)row->subject.a;
            n += 1u;
        }
        if (n == 0u) { return STFS_OK; }
        for (i = 0u; i < n; i++) {
            stfs_meta_subject_entry_t *row = &stfs_meta_ctx_i(ctx)->subject_table.entries[idx[i]];
            row->dst_cluster = 0u;
            row->dst_clusters = 0u;
            stfs_meta_subject_dirty_note(ctx, idx[i]);
        }
        rc = dir_commit_subject_table(volume);
        if (rc != STFS_OK) {
            (void)stfs_meta_tables_load(ctx);
            stfs_meta_dir_index_flush(ctx);
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;
            return rc;
        }
        for (i = 0u; i < n; i++) {
            if (clu[i] != 0u && cls[i] != 0u) {
                if (stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
                    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += cls[i];
                } else {
                    (void)stfs_meta_object_release_all_deleted(volume, clu[i], cls[i], ids[i]);
                }
            }
        }
    }
}

/* ==========================================================================
 * H-44（-82 TXN_TOO_LARGE 修复）：目录链分批收缩。
 *   400 个文件即可把目录撑到 ~100 块（每块属性区只放少量属性槽）；空目录直接删除
 *   dir_tree_kill_entry_body 把整条链扩展主体行（99 行）同笔置 DEAD ⇒ 脏分片超
 *   STFS_META_SUBJECT_DIRTY_MAX=8 返回 -82（CLEANUP 失败留 DELETE_PENDING 墓碑）。
 *   这里按尾部分批摘链：每批 ≤4 个尾块，一笔提交（前驱块 next=0 + 尾块行 DEAD/暂存），
 *   随后清零暂存并释放簇（失败/崩溃：链始终自洽，父条目 TREE 占位仍在，percolate 可续）。
 *   keep = 6 ⇒ 最终 kill 一笔只改 base+≤5 ext 行 + 父块对象（≤7 主体/脏片 ≤7≤8）。
 * ========================================================================== */
static stfs_status_t dir_chain_shrink_tail(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                           const stfs_subject_t *base, uint32_t keep,
                                           uint64_t *out_clusters)
{
    uint8_t *buf = ctx->obj_scratch;
    uint32_t final_count = 0u;
    int changed = 0;
    stfs_status_t rc;
    /* P1-2：先清掉上次缩尾/失败遗留的 DEAD+dst 行（否则尾块脱链后永远没人还簇）。 */
    rc = stfs_meta_dead_stash_reclaim(ctx);
    if (rc != STFS_OK) { return rc; }
    for (;;) {
        int32_t count = dir_chain_manifest_walk(volume, base, NULL, 0u, NULL);
        uint32_t n, k, pos, cur, prev_idx = 0u, i, got = 0u;
        stfs_subject_t prev_subj;
        stfs_subject_t tail_subj[H44_DIR_SHRINK_BATCH];
        stfs_cluster_t tail_clu[H44_DIR_SHRINK_BATCH];
        uint32_t tail_clusters[H44_DIR_SHRINK_BATCH], tail_id[H44_DIR_SHRINK_BATCH];
        dir_chunk_t c;
        stfs_txn_id_t txn = 0u;
        stfs_seq_t seq = 0u;
        stfs_subject_t acc[8];
        uint32_t ac = 8u;
        if (count < 0) { return (stfs_status_t)count; }
        n = (uint32_t)count;
        if (n <= keep) { final_count = n; break; }
        k = n - keep;
        if (k > H44_DIR_SHRINK_BATCH) { k = H44_DIR_SHRINK_BATCH; }
        /* 走链拿前驱下标与尾部 k 个块下标（严格递增校验，防坏链被当短链）。 */
        cur = 0u;
        for (pos = 0u; pos < n; pos++) {
            rc = dir_chunk_load(volume, base, cur, buf, &c, STFS_DIR_LOAD_REMOVE);
            if (rc != STFS_OK) { return rc; }
            if (pos == n - k - 1u) { prev_idx = cur; }
            if (pos >= n - k) {
                uint32_t ti = pos - (n - k);
                tail_subj[ti] = dir_chunk_subject(base, cur);
            }
            if (pos + 1u < n) {
                if (c.next_chunk <= cur) { STFS_RET_CORRUPT(); }
                cur = c.next_chunk;
            } else if (c.next_chunk != 0u) {
                STFS_RET_CORRUPT();
            }
        }
        /* 前驱块重载 → 断开指向尾部的链（同一事务与尾块行 DEAD 一起提交）。 */
        rc = dir_chunk_load(volume, base, prev_idx, buf, &c, STFS_DIR_LOAD_REMOVE);
        if (rc != STFS_OK) { return rc; }
        prev_subj = dir_chunk_subject(base, prev_idx);
        got = c.payload_len;
        stfs_meta_dirhead_set_next_chunk(buf, 0u);
        for (i = 0u; i < k; i++) {
            uint32_t idx = 0u;
            stfs_meta_subject_entry_t *row;
            rc = stfs_meta_subject_index(ctx, &tail_subj[i], &idx);
            if (rc != STFS_OK) { STFS_RET_CORRUPT(); }
            row = &stfs_meta_ctx_i(ctx)->subject_table.entries[idx];
            if (row->state == (uint32_t)STFS_SUBJECT_STATE_DEAD) { STFS_RET_CORRUPT(); }
            tail_clu[i] = row->obj_cluster;
            tail_clusters[i] = row->obj_clusters;
            tail_id[i] = (uint32_t)row->subject.a;
            row->dst_cluster = row->obj_cluster;
            row->dst_clusters = row->obj_clusters;
            row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
            stfs_meta_subject_dead_notify(ctx, idx);
            row->obj_cluster = 0u;
            row->obj_clusters = 0u;
            row->cursor = 0u;
            stfs_meta_subject_dirty_note(ctx, idx);
        }
        rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_stage_write(volume, &prev_subj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                           (uint64_t)prev_subj.a, 0u, 0u, buf, got);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
        }
        if (rc != STFS_OK) {
            if (txn != 0u) { (void)stfs_meta_txn_abort(volume, txn); }
            (void)stfs_meta_tables_load(ctx);
            stfs_meta_dir_index_flush(ctx);
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;
            return rc;
        }
        /* 清零 DEAD 行的回收暂存并持久化（成功前不还簇；与 dir_release_stashed_exts 同口径）。 */
        for (i = 0u; i < k; i++) {
            uint32_t idx = 0u;
            rc = stfs_meta_subject_index(ctx, &tail_subj[i], &idx);
            if (rc != STFS_OK) { STFS_RET_CORRUPT(); }
            stfs_meta_ctx_i(ctx)->subject_table.entries[idx].dst_cluster = 0u;
            stfs_meta_ctx_i(ctx)->subject_table.entries[idx].dst_clusters = 0u;
            stfs_meta_subject_dirty_note(ctx, idx);
        }
        rc = dir_commit_subject_table(volume);
        if (rc != STFS_OK) {
            (void)stfs_meta_tables_load(ctx);
            stfs_meta_dir_index_flush(ctx);
            stfs_meta_ctx_i(ctx)->cache_epoch += 1u;
            if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
            stfs_meta_ctx_i(ctx)->map_epoch += 1u;
            return rc;
        }
        for (i = 0u; i < k; i++) {
            if (tail_clu[i] != 0u && tail_clusters[i] != 0u) {
                if (stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
                    stfs_meta_ctx_i(ctx)->stats.orphan_clusters += tail_clusters[i];
                } else {
                    uint64_t rel = stfs_meta_object_release_all_deleted(volume, tail_clu[i],
                                                                        tail_clusters[i],
                                                                        tail_id[i]);
                    if (out_clusters != NULL) { *out_clusters += rel; }
                }
            }
        }
        final_count = n - k;
        changed = 1;
    }
    if (changed != 0) { dir_chain_cache_seed(ctx, base, final_count); }
    return STFS_OK;
}

static stfs_status_t dir_tree_kill_entry_body(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                              const stfs_subject_t *psubj, uint32_t chunk_index,
                                              uint32_t entry_off, uint64_t *out_clusters);
static stfs_status_t dir_tree_kill_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                         const stfs_subject_t *psubj, uint32_t chunk_index,
                                         uint32_t entry_off, uint64_t *out_clusters)
{
    uint32_t saved_suspend = 0u;
    stfs_status_t brc, rrc;

    if (ctx == NULL) { return STFS_ERR_INVALID_HANDLE; }
    brc = stfs_meta_cg_force_sync_begin(ctx, &saved_suspend);
    if (brc != STFS_OK) {
        stfs_meta_cg_force_sync_end(ctx, saved_suspend);
        return brc;
    }
    rrc = dir_tree_kill_entry_body(ctx, volume, psubj, chunk_index, entry_off, out_clusters);
    stfs_meta_cg_force_sync_end(ctx, saved_suspend);
    return rrc;
}
static stfs_status_t dir_tree_kill_entry_body(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                              const stfs_subject_t *psubj, uint32_t chunk_index,
                                              uint32_t entry_off, uint64_t *out_clusters)
{
    dir_chunk_t chunk;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirview_t dv;
    stfs_meta_dirent_t e;
    stfs_meta_subject_entry_t *row = NULL;
    stfs_meta_subject_entry_t saved_row;
    stfs_cluster_t obj_cluster = 0u;
    uint32_t obj_clusters = 0u;
    uint32_t written;
    stfs_txn_id_t txn = 0u;
    stfs_seq_t txseq = 0u;
    stfs_subject_t *acc = (stfs_subject_t *)(void *)stfs_meta_ctx_i(ctx)->dir_scratch;  /* H-37：原栈 320 B */
    uint32_t ac = 8u;
    uint32_t chain_chunks = 1u;
    uint32_t kill_attrs_slot = 0u;
    stfs_meta_attr_v2_t olda;
    stfs_cluster_t rel_sd = 0u, rel_xa = 0u;
    uint32_t rel_sd_bytes = 0u, rel_xa_bytes = 0u;
    stfs_status_t rc;

    /* H-44 P1-2（lib-fix2 复审）：直删（空目录 ≤6 块，含缩尾到 ≤6 后的原地重试）不经 shrink/
     *   percolate/mount 任一入口，必须在这里先清 DEAD+dst 暂存（在任何 obj_scratch/txn 使用前）。 */
    rc = stfs_meta_dead_stash_reclaim(ctx);
    if (rc != STFS_OK) { return rc; }
    rc = dir_chunk_load(volume, psubj, chunk_index, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_TREE_KILL);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch), dh.entry_bytes,
                                dh.entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    if (entry_off >= dv.used) {
        return STFS_ERR_NOT_FOUND;
    }
    rc = stfs_meta_dirent_decode(stfs_meta_dirhead_entries(ctx->obj_scratch) + entry_off,
                                 dv.cap - entry_off, &e);
    if (rc != STFS_OK) {
        return rc;
    }
    if (e.name_len == 0u ||
        (e.flags & (STFS_META_DIRENT_FLAG_TOMB | STFS_META_DIRENT_FLAG_RECYCLE)) != 0u) {
        return STFS_ERR_NOT_FOUND;      /* 已经没了（上次渗透或别处先回收）：幂等 */
    }
    kill_attrs_slot = e.attrs_slot;     /* 下面 tombstone 会把 e.attrs_slot 清 0；索引移除要用原槽 */
    /* 复审 P1：父目录属性槽与 SD/XATTR blob 引用（tombstone 把 e.attrs_slot 清 0，但属性
     * 记录本体在父块属性区；必须与墓碑同一笔提交清掉槽，blob 在提交成功后回收 —— 直删
     * 路径与旧 TREE 路径都经过这里，统一收口）。 */
    {
        uint32_t astride = stfs_meta_attr_stride_for_version(dh.version);
        uint32_t aslots = (astride != 0u) ? (dh.attrs_cap / astride) : 0u;

        if (kill_attrs_slot < aslots) {
            memset(&olda, 0, sizeof(olda));
            if (stfs_meta_attrs_area_get_v2(ctx->obj_scratch + dh.attrs_off, dh.attrs_cap,
                                            astride, kill_attrs_slot, NULL, &olda) == STFS_OK) {
                stfs_meta_attr_v2_blob_get_ref(&olda, STFS_META_ATTR_BLOB_SD,
                                               &rel_sd, &rel_sd_bytes, NULL);
                stfs_meta_attr_v2_blob_get_ref(&olda, STFS_META_ATTR_BLOB_XATTR,
                                               &rel_xa, &rel_xa_bytes, NULL);
            }
            stfs_meta_attrs_area_clear_any(ctx->obj_scratch + dh.attrs_off, dh.attrs_cap,
                                           astride, kill_attrs_slot);
        }
    }
    /* 对象位置以**主体表**为唯一权威（条目上的 object_cluster 可能已被回收站借用）。 */
    (void)stfs_meta_subject_visible_ref(ctx, &e.subject, &obj_cluster, &obj_clusters, NULL);
    memset(&saved_row, 0, sizeof(saved_row));
    {
        uint32_t ridx = 0u;
        if (stfs_meta_subject_index(ctx, &e.subject, &ridx) == STFS_OK) {
            row = &stfs_meta_ctx_i(ctx)->subject_table.entries[ridx];
            saved_row = *row;    /* task-8 Phase2b：走主体表哈希索引（原全表线性扫） */
        }
    }
    /* 落成真墓碑：名字消失、槽位尺寸不变（否则条目序列错位）。TREE 位一并清掉。 */
    e.flags = (uint16_t)((e.flags & (uint16_t)~(STFS_META_DIRENT_FLAG_TREE |
                                            STFS_META_DIRENT_FLAG_RECYCLE)) |
                         STFS_META_DIRENT_FLAG_TOMB);
    e.object_cluster = 0u;
    e.attrs_slot = 0u;
    memset(stfs_meta_dirhead_entries(ctx->obj_scratch) + entry_off + STFS_META_DIRENT_HEAD_BYTES,
           0, (size_t)e.name_len);
    written = stfs_meta_dirent_encode(stfs_meta_dirhead_entries(ctx->obj_scratch) + entry_off,
                                     dv.cap - entry_off, &e);
    if (written == 0u) {
        STFS_RET_CORRUPT();
    }
    {
        extern void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes);
        stfs_meta_dirhead_set_entry_bytes(ctx->obj_scratch, dv.used);
    }
    /* 先暂存父目录块墓碑（stage 复制载荷）⇒ obj_scratch 可复用去走目录链。 */
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc != STFS_OK) {
        if (row != NULL) { *row = saved_row; stfs_meta_subject_dead_reset(ctx); stfs_meta_subject_dirty_reset(ctx); }
        return rc;
    }
    rc = stfs_meta_txn_stage_write(volume, &chunk.subject,
                                   (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                   (uint64_t)chunk.subject.a, 0u, 0u,
                                   ctx->obj_scratch, chunk.payload_len);
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        if (row != NULL) { *row = saved_row; stfs_meta_subject_dead_reset(ctx); stfs_meta_subject_dirty_reset(ctx); }
        return rc;
    }
    /* 目录条目：把子目录整条链（主对象 + 全部续建块）的块主体找齐。必须在把主行
     * 置 DEAD/清指针之前走链（走链靠主体行的对象指针读块头）。 */
    if ((e.flags & (uint16_t)STFS_META_DIRENT_FLAG_DIR) != 0u &&
        e.subject.kind == (uint32_t)STFS_SUBJECT_FOLDER_LOG) {
        int32_t cc = dir_chain_manifest_walk(volume, &e.subject, NULL, 0u, NULL);

        if (cc < 0) {
            (void)stfs_meta_txn_abort(volume, txn);
            if (row != NULL) { *row = saved_row; stfs_meta_subject_dead_reset(ctx); stfs_meta_subject_dirty_reset(ctx); }
            return (stfs_status_t)cc;
        }
        chain_chunks = (uint32_t)cc;
        /* H-44：长链先分批收缩尾部（每批 ≤4 块），再重入本函数走一次性 kill。
         *   此刻父块只 stage 进未提交 txn（盘上仍是原样，含父条目 TREE 占位），
         *   尚未改任何主体行 ⇒ abort 回滚内存后缩尾，重入时链 ≤6（最终事务 ≤7 主体/脏片）。
         *   dir_chain_manifest_walk 会用 ctx->obj_scratch 冲掉父块缓冲 ⇒ 必须重入重读。 */
        if (chain_chunks > H44_DIR_KILL_MAX_CHUNKS) {
            (void)stfs_meta_txn_abort(volume, txn);
            if (row != NULL) { *row = saved_row; stfs_meta_subject_dead_reset(ctx); stfs_meta_subject_dirty_reset(ctx); }
            rc = dir_chain_shrink_tail(ctx, volume, &e.subject, H44_DIR_KILL_MAX_CHUNKS, out_clusters);
            if (rc != STFS_OK) { return rc; }
            return dir_tree_kill_entry_body(ctx, volume, psubj, chunk_index, entry_off, out_clusters);
        }
    }
    /* P2#5（复审）：扩展块主体先整体校验并暂存到 DEAD 行的 dst 字段，再随父墓碑同一次
     * 提交落盘；任一块主体缺失 ⇒ 整体 CORRUPT 中止（不跳过、不留半回收链）。 */
    if (chain_chunks > 1u) {
        rc = dir_chain_mark_dead_stash(ctx, &e.subject, 1u, chain_chunks);
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            if (row != NULL) { *row = saved_row; stfs_meta_subject_dead_reset(ctx); stfs_meta_subject_dirty_reset(ctx); }
            return rc;
        }
    }
    if (row != NULL) {
        row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
        stfs_meta_subject_dead_notify(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
        row->obj_cluster = 0u;
        row->obj_clusters = 0u;
        row->dst_cluster = 0u;
        row->dst_clusters = 0u;
        row->cursor = 0u;
        stfs_meta_subject_dirty_note(ctx, (uint32_t)(row - stfs_meta_ctx_i(ctx)->subject_table.entries));
    }
    rc = stfs_meta_txn_commit(volume, txn, 0u, &txseq, acc, &ac, NULL);
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        (void)stfs_meta_tables_load(ctx);   /* 内存镜像回到盘上版本（行全回原样） */
        stfs_meta_dir_index_flush(ctx);   /* 镜像重载 ⇒ 目录名内存索引作废 */
        stfs_meta_ctx_i(ctx)->cache_epoch += 1u;   /* P0/F2：镜像重载/回退 ⇒ rdc 旧代不可信任 */
        if (stfs_pred_is_on(ctx) != 0) { stfs_meta_pred_epoch_bump(ctx); }
        stfs_meta_ctx_i(ctx)->map_epoch += 1u;   /* R1：镜像重载后 map-shard 缓存不可信 */
        return rc;
    }
    /* task-17②：条目已在盘上墓碑/消失 ⇒ 父目录名索引增量移除该行（提交成功后）。
     * 原实现不在此维护，tree 分支再 note_remove 时行已不在（或已被 sweep 移走）
     * ⇒ note_remove「找不到就整表作废」⇒ 每次删目录都重建整张目录索引。 */
#ifndef STFS_DIR_IDX_MUT_REMOVE
    stfs_meta_dir_index_note_remove(ctx, psubj, e.subject.a, kill_attrs_slot);
#endif
    /* 复审 P1：属性 blob 引用在提交成功（盘上不再引用）之后回收。 */
    if (rel_sd != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_sd, rel_sd_bytes); }
    if (rel_xa != 0u) { (void)stfs_meta_attr_blob_release_ref(ctx, rel_xa, rel_xa_bytes); }
    if (obj_cluster != 0u && obj_clusters != 0u) {
        /* ★ P0（2026-11-12 Lead 实测，第二处同型）：整块蒸发这里原来调
         * stfs_meta_object_free()（**绕过** B10 脚印/冷却通道），而且只还对象头 ——
         * 与回收站清扫那处是同一个缺陷的两个实例：
         *   ① 无痕释放 ⇒ 恢复侧无法回答「这批簇是被哪一次蒸发放掉的」；
         *   ② 文件映射与数据簇在主体行置零后无指针可达 ⇒ 永久泄漏。
         * 实测证据：40 套件 A1 的「每个文件对象的簇都在 B10 脚印里」缺 17 个。
         *
         * 改为走与回收站清扫**同一个**入口（整对象 + B10 通道），
         * 身份用主体 id：与回收站清扫同一口径。 */
        if (stfs_meta_refcount_enabled(ctx) == 0u && stfs_meta_has_snapshots(ctx) != 0u) {
            /* 复审 P1#4：快照仍持有旧主体根 ⇒ 不还簇，只记孤儿（与文件删除同口径）。 */
            stfs_meta_ctx_i(ctx)->stats.orphan_clusters += obj_clusters;
        } else {
            uint64_t rel = stfs_meta_object_release_all_deleted(volume, obj_cluster, obj_clusters,
                                                                e.subject.a);
            if (out_clusters != NULL) { *out_clusters += rel; }
        }
    }
    if (chain_chunks > 1u) {
        rc = dir_release_stashed_exts(ctx, volume, &e.subject, 1u, chain_chunks, out_clusters);
        if (rc != STFS_OK) {
            return rc;                    /* 清零提交失败如实上浮（不吞）；行仍是 DEAD，不影响可见性 */
        }
    }
    return STFS_OK;
}

/* —— 向下渗透：从一棵被标记的子树根开始，逐节点回收 ----------------------------
 *
 * 返回值恒 OK（错误才上浮）；进度靠 out 参数：
 *   budget  入参是**剩余预算**（每个被回收的节点扣 1），扣到 0 就原样返回，
 *           **不半途放弃已做的**（每节点各自一次提交，天然可中断）；
 *   out_empty 出参 1 = 本目录已无活条目（调用方可以把自己的这条条目也回收掉）。
 *
 * 为什么每轮都**重读块**：子目录递归会用到 ctx->obj_scratch（同一块缓冲），
 * 与 dir_remove_entry 里踩过的坑同源；重读比"复制一份父载荷"省得多。
 */
static stfs_status_t dir_tree_sweep(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                    const stfs_subject_t *subject, uint32_t depth,
                                    uint32_t *budget, uint64_t *clusters,
                                    uint32_t *nodes, uint32_t *out_empty)
{
    int32_t chunks;
    uint32_t c;
    stfs_status_t rc;

    if (out_empty != NULL) {
        *out_empty = 0u;
    }
    if (depth > 64u) {
        STFS_RET_CORRUPT();        /* 深度异常：如实报，不猜着往下走 */
    }
    /* H-02③（复审 5205b83 P2）：不再在入口额外调 dir_purge_recycle_entries 重扫整链 ——
     * RECYCLE 条目在下面**本块的同一次装载内**先清算（链对象仍活着），再处理活条目；
     * 没有 RECYCLE 的目录因此只扫一遍。 */
    chunks = dir_chain_manifest(volume, subject, NULL, 0u, NULL);
    if (chunks < 0) {
        return (stfs_status_t)chunks;        /* 原样上浮具体码 */
    }
    for (c = 0u; c < (uint32_t)chunks; c++) {
        for (;;) {
            dir_chunk_t chunk;
            stfs_meta_dir_head_t dh;
            stfs_meta_dirview_t dv;
            stfs_meta_dirent_t e;
            uint32_t cursor = 0u;
            uint32_t off = 0u;
            uint32_t found = 0u;

            rc = dir_chunk_load(volume, subject, c, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_TREE_SWEEP);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
            if (rc != STFS_OK) {
                return rc;
            }
            rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                        dh.entry_bytes, dh.entry_cap);
            if (rc != STFS_OK) {
                return rc;
            }
            /* 先把本块里的 RECYCLE 隐藏条目逐条清算（清属性槽 + 回收 SD/xattr blob +
             * 落真墓碑），链对象释放前清干净；每清一条重读本块继续。 */
            {
                uint32_t rcursor = 0u;
                uint32_t roff = 0u;
                stfs_meta_dirent_t re;
                stfs_status_t lrc;

                while ((lrc = stfs_meta_dirview_next_raw(&dv, &rcursor, &re, &roff)) == STFS_OK) {
                    if ((re.flags & STFS_META_DIRENT_FLAG_RECYCLE) != 0u) {
                        stfs_status_t prc = dir_recycle_purge_one(volume, subject, c, roff, NULL, NULL);
                        if (prc != STFS_OK && prc != STFS_ERR_NOT_FOUND) {
                            return prc;
                        }
                        break;
                    }
                }
                if (lrc != STFS_OK && lrc != STFS_ERR_NOT_FOUND) {
                    return lrc;
                }
                if (lrc == STFS_OK) {
                    continue;           /* 本块清掉/碰到一条 RECYCLE：重读本块再继续 */
                }
            }
            while (stfs_meta_dirview_next_raw(&dv, &cursor, &e, &off) == STFS_OK) {
                if (e.name_len == 0u ||
                    (e.flags & (STFS_META_DIRENT_FLAG_TOMB |
                                STFS_META_DIRENT_FLAG_RECYCLE)) != 0u) {
                    continue;           /* 空洞/回收站项：不归整树渗透管 */
                }
                found = 1u;
                if (*budget == 0u) {
                    return STFS_OK;     /* 预算用完：本目录还没空，调用方下次接着来 */
                }
                if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
                    stfs_subject_t child = e.subject;
                    uint32_t child_empty = 0u;

                    rc = dir_tree_sweep(ctx, volume, &child, depth + 1u, budget, clusters,
                                        nodes, &child_empty);
                    if (rc != STFS_OK) {
                        return rc;
                    }
                    if (child_empty == 0u) {
                        return STFS_OK; /* 子目录还没空（预算或更深层没做完）：本层留着 */
                    }
                    rc = dir_tree_kill_entry(ctx, volume, subject, c, off, clusters);
                    if (rc == STFS_ERR_NOT_FOUND) {
                        rc = STFS_OK;   /* 已被上层/别处回收：幂等 */
                    }
                    if (rc != STFS_OK) {
                        return rc;
                    }
                    *nodes += 1u;
                    *budget -= 1u;
                } else {
                    rc = dir_tree_kill_entry(ctx, volume, subject, c, off, clusters);
                    if (rc == STFS_ERR_NOT_FOUND) {
                        rc = STFS_OK;
                    }
                    if (rc != STFS_OK) {
                        return rc;
                    }
                    *nodes += 1u;
                    *budget -= 1u;
                }
                break;              /* 每次回收一条就重读块（偏移稳定，但缓冲已被提交用过） */
            }
            if (found == 0u) {
                break;              /* 本块已无活条目 ⇒ 看下一块 */
            }
        }
    }
    if (out_empty != NULL) {
        *out_empty = 1u;
    }
    return STFS_OK;
}

/* —— 被标记子树的发现：复用回收站那条「扫全部目录全部条目」的走法 ------------- */
#define DIR_TREE_MAX_HITS 8u

typedef struct dir_tree_hit {
    stfs_subject_t parent;      /* 被标记条目所在的目录主体 */
    stfs_subject_t root;        /* 被标记的子树根主体 */
    uint32_t       chunk_index; /* 父目录里的块下标 */
    uint32_t       entry_off;   /* 块内条目偏移 */
} dir_tree_hit_t;

typedef struct dir_tree_hits {
    dir_tree_hit_t hit[DIR_TREE_MAX_HITS];
    uint32_t       n;
    uint32_t       overflow;    /* 1 = 还有没装下的（下一轮继续，不丢） */
} dir_tree_hits_t;

static stfs_status_t dir_tree_find_visit(void *cookie, const stfs_subject_t *parent,
                                         uint32_t chunk_index, uint32_t entry_off,
                                         const stfs_meta_dirent_t *e,
                                         const stfs_file_attrs_t *attrs, int64_t now_ns)
{
    dir_tree_hits_t *hs = (dir_tree_hits_t *)cookie;

    (void)attrs;
    (void)now_ns;
    if (hs == NULL || e == NULL || parent == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((e->flags & STFS_META_DIRENT_FLAG_TREE) == 0u) {
        return STFS_OK;
    }
    if (hs->n >= DIR_TREE_MAX_HITS) {
        hs->overflow = 1u;              /* 装不下：本轮先做这 8 棵，剩下的下轮 */
        return STFS_OK;
    }
    hs->hit[hs->n].parent = *parent;
    hs->hit[hs->n].root = e->subject;
    hs->hit[hs->n].chunk_index = chunk_index;
    hs->hit[hs->n].entry_off = entry_off;
    hs->n += 1u;
    return STFS_OK;
}

/* 整树删除标记的按主体实现：公开入口解析父句柄后调用；目录删除路径直接复用。 */
static stfs_status_t dir_tree_delete_core(stfs_handle_t volume, const stfs_subject_t *psubj,
                                          const char *name,
                                          stfs_meta_tree_delete_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    dir_chunk_t chunk;
    uint32_t ci = 0u;
    uint32_t off = 0u;
    uint32_t written;
    stfs_status_t rc;

    if (name == NULL || psubj == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = dir_chain_find(volume, psubj, name, ctx->obj_scratch, &e, &ci, NULL, NULL);
    if (rc != STFS_OK) {
        return rc;                    /* NOT_FOUND / CORRUPT */
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) {
        return STFS_ERR_NOT_DIR;      /* 整树删除只对目录有意义（文件走 file_remove） */
    }
    /* 重读条目所在块（上面的 find 用过 obj_scratch，且 ci 可能不是块 0）。 */
    rc = dir_chunk_load(volume, psubj, ci, ctx->obj_scratch, &chunk, STFS_DIR_LOAD_TREE_DELETE);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirhead_validate(ctx->obj_scratch, chunk.payload_len, &dh);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch), dh.entry_bytes,
                                dh.entry_cap);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirview_find(&dv, name, &e, &off);
    if (rc != STFS_OK) {
        return rc;
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_TREE) != 0u) {
        /* 已经标记过：幂等返回（不重复提交、不改盘）。 */
        if (out != NULL) {
            memset(out, 0, sizeof(*out));
            out->struct_size = (uint32_t)sizeof(*out);
            out->marked = 1u;
            out->pending = 1u;
            out->root = e.subject;
        }
        return STFS_OK;
    }
    /* ★ 整树标记 = **只改这一条条目**：名字/主体/属性槽全部保留（渗透要靠它们）。 */
    e.flags = (uint16_t)(e.flags | STFS_META_DIRENT_FLAG_TREE);
    written = stfs_meta_dirent_encode(stfs_meta_dirhead_entries(ctx->obj_scratch) + off,
                                     dv.cap - off, &e);
    if (written == 0u) {
        STFS_RET_CORRUPT();
    }
    {
        extern void stfs_meta_dirhead_set_entry_bytes(uint8_t *payload, uint32_t entry_bytes);
        stfs_meta_dirhead_set_entry_bytes(ctx->obj_scratch, dv.used);
    }
    rc = dir_recycle_commit_chunk(volume, &chunk, ctx->obj_scratch);
    if (rc != STFS_OK) {
        return rc;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->struct_size = (uint32_t)sizeof(*out);
        out->marked = 1u;
        out->pending = 1u;
        out->root = e.subject;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_tree_delete(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, stfs_meta_tree_delete_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *pslot;
    stfs_subject_t psubj;
    stfs_status_t rc;

    if (name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    /* B1.2 裁定：删除不查名字闸门（老保留名目录也允许清掉）。 */
    if (parent == volume || parent == STFS_HANDLE_INVALID) {
        psubj = dir_root_subject();
    } else {
        pslot = stfs_meta_slot_of(parent, volume);
        if (pslot == NULL) {
            return STFS_ERR_INVALID_HANDLE;
        }
        if (pslot->kind != STFS_META_SLOT_DIR) {
            return STFS_ERR_INVALID_ARG;
        }
        psubj = pslot->subject;
    }
    /* H-27：整树删除入口强制同步 D/E（先关已有 pending 组）。 */
    {
        uint32_t saved_suspend = 0u;
        stfs_status_t brc = stfs_meta_cg_force_sync_begin(ctx, &saved_suspend);
        if (brc != STFS_OK) {
            stfs_meta_cg_force_sync_end(ctx, saved_suspend);
            return brc;
        }
        rc = dir_tree_delete_core(volume, &psubj, name, out);
        stfs_meta_cg_force_sync_end(ctx, saved_suspend);
        return rc;
    }
}

static stfs_status_t stfs_meta_tree_percolate_body(stfs_handle_t volume, uint32_t budget,
                                                  stfs_meta_tree_percolate_result_t *out);
stfs_status_t stfs_meta_tree_percolate(stfs_handle_t volume, uint32_t budget,
                                       stfs_meta_tree_percolate_result_t *out)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t saved_suspend = 0u;
    stfs_status_t brc, rrc;

    if (wctx == NULL || wctx->obj_scratch == NULL) { return STFS_ERR_INVALID_HANDLE; }
    brc = stfs_meta_cg_force_sync_begin(wctx, &saved_suspend);
    if (brc != STFS_OK) {
        stfs_meta_cg_force_sync_end(wctx, saved_suspend);
        return brc;
    }
    rrc = stfs_meta_tree_percolate_body(volume, budget, out);
    stfs_meta_cg_force_sync_end(wctx, saved_suspend);
    return rrc;
}
static stfs_status_t stfs_meta_tree_percolate_body(stfs_handle_t volume, uint32_t budget,
                                                  stfs_meta_tree_percolate_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_tree_percolate_result_t res;
    dir_tree_hits_t hs;
    uint32_t considered = 0u;
    uint32_t left = budget;
    uint32_t i;
    stfs_status_t rc;

    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    memset(&hs, 0, sizeof(hs));
    if (left == 0u) {
        if (out != NULL) {
            *out = res;               /* budget == 0：什么都不做（调度方可以每轮都调） */
        }
        return STFS_OK;
    }
    /* P1-2：进入渗透前先清掉上次缩尾遗留的 DEAD+dst 行（失败上浮，不带着泄漏继续）。 */
    rc = stfs_meta_dead_stash_reclaim(ctx);
    if (rc != STFS_OK) {
        if (out != NULL) { *out = res; }
        return rc;
    }
    rc = dir_walk_entries(volume, (uint16_t)STFS_META_DIRENT_FLAG_TREE, dir_tree_find_visit,
                          &hs, &considered);
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    for (i = 0u; i < hs.n && left > 0u; i++) {
        uint32_t empty = 0u;

        rc = dir_tree_sweep(ctx, volume, &hs.hit[i].root, 0u, &left,
                            &res.clusters_released, &res.nodes_reclaimed, &empty);
        if (rc != STFS_OK && rc != STFS_ERR_NOT_FOUND) {
            if (out != NULL) {
                *out = res;
            }
            return rc;
        }
        if (empty == 0u) {
            continue;                 /* 预算用完：这棵留到下一轮 */
        }
        /* 整棵子树已空 ⇒ **整块蒸发**的最后一步：把根条目也回收掉。 */
        rc = dir_tree_kill_entry(ctx, volume, &hs.hit[i].parent, hs.hit[i].chunk_index,
                                 hs.hit[i].entry_off, &res.clusters_released);
        if (rc == STFS_OK) {
            res.nodes_reclaimed += 1u;
            res.roots_evaporated += 1u;
        } else if (rc != STFS_ERR_NOT_FOUND) {
            if (out != NULL) {
                *out = res;
            }
            return rc;
        }
    }
    /* 剩余子树数：预算没用完 ⇒ 权威重数一次；用完了 ⇒ 如实报「至少还有」不假装数清。 */
    if (left > 0u) {
        uint32_t pending = 0u;

        if (stfs_meta_tree_pending(volume, &pending) == STFS_OK) {
            res.pending_roots = pending;
        }
    } else {
        res.pending_roots = (hs.n > i) ? (hs.n - i) : 1u;
    }
    if (out != NULL) {
        *out = res;
    }
    return STFS_OK;
}

typedef struct dir_tree_count_ctx {
    uint32_t n;
} dir_tree_count_ctx_t;

static stfs_status_t dir_tree_count_visit(void *cookie, const stfs_subject_t *parent,
                                          uint32_t chunk_index, uint32_t entry_off,
                                          const stfs_meta_dirent_t *e,
                                          const stfs_file_attrs_t *attrs, int64_t now_ns)
{
    dir_tree_count_ctx_t *cc = (dir_tree_count_ctx_t *)cookie;

    (void)parent;
    (void)chunk_index;
    (void)entry_off;
    (void)attrs;
    (void)now_ns;
    if (cc != NULL && e != NULL && (e->flags & STFS_META_DIRENT_FLAG_TREE) != 0u) {
        cc->n += 1u;
    }
    return STFS_OK;
}

stfs_status_t stfs_meta_tree_pending(stfs_handle_t volume, uint32_t *out_pending)
{
    stfs_meta_context_t *ctx;
    dir_tree_count_ctx_t cc;
    uint32_t considered = 0u;
    stfs_status_t rc;

    if (out_pending == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL || ctx->obj_scratch == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    memset(&cc, 0, sizeof(cc));
    rc = dir_walk_entries(volume, (uint16_t)STFS_META_DIRENT_FLAG_TREE, dir_tree_count_visit,
                          &cc, &considered);
    if (rc != STFS_OK) {
        return rc;
    }
    *out_pending = cc.n;
    return STFS_OK;
}

/**
 * 渗透调度器（裁定 §1 后半句，40 侧）：**续做起点来自盘上**。
 *
 * 为什么调度在 40：它是"树与主体"的所有者（裁定原文）；50 只把"做到哪一批"变成盘上事实。
 * 两者之间隔着装配层（依赖方向 50 -> 40，40 不能 include 50 的头）⇒ 两个盘上动作以回调交进来。
 *
 * 判据（改坏会怎样红，见 `test_tree_penetrate_schedule`）：
 *   · 批次号写成常数 1 而不取 `max_batch_id + 1` ⇒ 第二次调度仍报批次 1 ⇒ 红（重号 = 盘上两条
 *     留痕互相覆盖语义，"续做"退化成"每轮从头"）；
 *   · 有待渗透子树却没注册回调时先跑一轮 ⇒ 调用方见到 pending 变了 ⇒ 红（不假装）；
 *   · 留痕失败被吞掉 ⇒ 调度器仍报 `batch_recorded = 1` ⇒ 红（"做过了"是假事实）。
 */
stfs_status_t stfs_meta_tree_penetrate_schedule(stfs_handle_t volume, uint32_t budget,
                                                stfs_meta_penetrate_read_fn read_fn,
                                                stfs_meta_penetrate_note_fn note_fn, void *user,
                                                stfs_meta_tree_schedule_result_t *out)
{
    stfs_meta_context_t               *ctx;
    stfs_meta_penetrate_progress_t     pg;
    stfs_meta_tree_percolate_result_t  pres;
    stfs_meta_tree_schedule_result_t   res;
    stfs_status_t                      rc;
    uint32_t                           pending = 0u;

    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    ctx = stfs_meta_ctx_of(volume);
    if (ctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    rc = stfs_meta_tree_pending(volume, &pending);
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    res.pending_before = pending;
    res.pending_after = pending;
    if (pending == 0u || budget == 0u) {
        /* 没有待渗透子树（或本轮预算为 0）⇒ 什么都不做，**连盘都不读**：
         * 调度方可以每一拍都调它，不必自己先问一次 pending。 */
        if (out != NULL) {
            *out = res;
        }
        return STFS_OK;
    }
    if (read_fn == NULL || note_fn == NULL) {
        /* 有活要干，但没有"把进度留到盘上"的通道 ⇒ 如实拒绝，且**一个节点都不动**。
         * 先跑一轮再报错会让调用方以为盘上记下了（"空闲时做"= "没做"）。 */
        if (out != NULL) {
            *out = res;
        }
        return STFS_ERR_NOT_SUPPORTED;
    }
    memset(&pg, 0, sizeof(pg));
    pg.struct_size = (uint32_t)sizeof(pg);
    rc = read_fn(user, &pg);
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    res.resumed_from_disk = (pg.notes != 0u) ? 1u : 0u;
    res.notes = pg.notes;
    res.gaps = pg.gaps;
    res.disk_clusters_total = pg.clusters_total;
    /* ★ 续做起点：盘上最大批次号 + 1（journal.h 契约原文）。不是本地计数器，也不从 1 重来。 */
    res.batch_id = pg.max_batch_id + 1u;

    memset(&pres, 0, sizeof(pres));
    pres.struct_size = (uint32_t)sizeof(pres);
    rc = stfs_meta_tree_percolate(volume, budget, &pres);
    res.pending_after = pres.pending_roots;
    res.nodes_reclaimed = pres.nodes_reclaimed;
    res.roots_evaporated = pres.roots_evaporated;
    res.clusters_released = pres.clusters_released;
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    if (pres.clusters_released == 0u) {
        /* 这一轮没有交还任何簇 ⇒ **不留痕**（留痕契约：簇数 > 0）。批次号也不前进。 */
        if (out != NULL) {
            *out = res;
        }
        return STFS_OK;
    }
    if (pres.clusters_released > (uint64_t)UINT32_MAX) {
        /* 留痕面的簇数是 uint32；宁可如实失败，也不静默截断成一个假数字。 */
        if (out != NULL) {
            *out = res;
        }
        return STFS_ERR_INVALID_ARG;
    }
    rc = note_fn(user, res.batch_id, (uint32_t)pres.clusters_released);
    if (rc != STFS_OK) {
        /* 留痕失败 ⇒ 本批**没记上**：原样上浮，且不许把它当"做过了"。 */
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    res.batch_recorded = 1u;
    if (out != NULL) {
        *out = res;
    }
    return STFS_OK;
}
