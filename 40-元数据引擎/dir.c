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

/*
 * ★ 长期能力（维护者 2026-11-13）：把 `-6`（CORRUPT）钉到具体返回点。**默认关闭**。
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
 * ★ 覆盖面补丁（维护者 2026-11-13）：`STFS_RET_CORRUPT()` 只替换 `return STFS_ERR_CORRUPT;`，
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

/** 一块的度量 + 载荷所在缓冲（**借用**：`buf` 属于调用方，下一次块加载即失效）。 */
typedef struct dir_chunk {
    stfs_subject_t subject;    /* 本块所属主体 */
    uint32_t payload_len;      /* 本块对象载荷字节数 */
    uint32_t entry_used;       /* 条目区已用 */
    uint32_t entry_cap;        /* 条目区容量 */
    uint32_t attrs_off;        /* 属性区偏移（块内） */
    uint32_t attrs_cap;        /* 属性区容量 */
    uint32_t next_chunk;       /* 下一块下标 + 1；0 = 末块 */
} dir_chunk_t;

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
static int32_t dir_chain_manifest(stfs_handle_t volume, const stfs_subject_t *base,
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
        rc = stfs_meta_subject_read(volume, &cur, buf, STFS_META_DIR_CAP_BYTES, &got, &gen);
        if (rc == STFS_ERR_NOT_FOUND || rc == STFS_ERR_SUBJECT_UNKNOWN || got == 0u) {
            if (count == 1u) {
                return 1;                    /* 目录还没有对象 = 单块空目录（现场初始化） */
            }
#ifdef STFS_META_TRACE_CORRUPT
            /*
             * ★ 取证（维护者 2026-11-13，只打印、不改逻辑）：链中途断了 —— 5 个值。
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
                    const stfs_meta_subject_entry_t *brow = &ctx->subject_table.entries[bidx];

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

/** 加载块 `index` 到 `buf` 并填 `c`（`buf` 容量 ≥ STFS_META_DIR_CAP_BYTES）。 */
static stfs_status_t dir_chunk_load(stfs_handle_t volume, const stfs_subject_t *base,
                                    uint32_t index, uint8_t *buf, dir_chunk_t *c)
{
    stfs_meta_dir_head_t dh;
    uint32_t got = 0u;
    stfs_gen_t gen = 0u;
    stfs_status_t rc;

    memset(c, 0, sizeof(*c));
    c->subject = dir_chunk_subject(base, index);
    rc = stfs_meta_subject_read(volume, &c->subject, buf, STFS_META_DIR_CAP_BYTES,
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

/** 跨整条链按名字查找。命中块下标由 `out_chunk` 带出；条目本身由 `out` 带出，
 *  **名字指针不可跨调用使用**（它指向 `buf`）。
 */
static stfs_status_t dir_chain_find(stfs_handle_t volume, const stfs_subject_t *base,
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
        stfs_status_t rc = dir_chunk_load(volume, base, i, buf, &c);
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
 */
stfs_status_t stfs_meta_dir_find_chunk_loaded(stfs_handle_t volume,
                                              const stfs_subject_t *dsubj,
                                              const stfs_subject_t *subject,
                                              uint32_t attrs_slot, uint32_t *out_chunk,
                                              uint8_t *buf, stfs_meta_dir_head_t *dh,
                                              stfs_subject_t *out_chunk_subject,
                                              uint32_t *out_got)
{
    int32_t count;
    uint32_t i;

    /* 出参可省：dh / out_got / out_chunk_subject 为 NULL 时等价于旧的"只定位块"，
     * 于是公开入口 stfs_meta_dir_find_chunk_of_entry 只需转发一处实现，不再各写一份走链逻辑。 */
    if (dh != NULL) { memset(dh, 0, sizeof(*dh)); }
    if (out_got != NULL) { *out_got = 0u; }
    if (dsubj == NULL || subject == NULL || out_chunk == NULL || buf == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    count = dir_chain_manifest(volume, dsubj, NULL, 0u, NULL);
    if (count < 0) {
        return (stfs_status_t)count;   /* 原样上浮具体码（不再四合一成 CORRUPT） */
    }
    for (i = 0u; i < (uint32_t)count; i++) {
        dir_chunk_t c;
        stfs_meta_dirview_t v;
        uint32_t cur = 0u;
        stfs_meta_dirent_t e;
        stfs_status_t rc = dir_chunk_load(volume, dsubj, i, buf, &c);

        if (rc != STFS_OK) {
            return rc;
        }
        rc = stfs_meta_dirview_init(&v, stfs_meta_dirhead_entries(buf), c.entry_used,
                                    c.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        while (stfs_meta_dirview_next(&v, &cur, &e) == STFS_OK) {
            if (e.subject.kind == subject->kind && e.subject.a == subject->a &&
                e.subject.b == subject->b && e.attrs_slot == attrs_slot) {
                /* 命中：buf 就是这一块（刚由 dir_chunk_load 读进并校验过）⇒ 只补头/主体/长度。
                 * 这正是旧路径第二次 load_chunk 会做的事，一字不差地在这里做完。 */
                if (dh != NULL) {
                    rc = stfs_meta_dirhead_validate(buf, c.payload_len, dh);
                    if (rc != STFS_OK) {
                        return rc;
                    }
                }
                if (out_chunk_subject != NULL) {
                    *out_chunk_subject = c.subject;
                }
                if (out_got != NULL) {
                    *out_got = c.payload_len;
                }
                *out_chunk = i;
                return STFS_OK;
            }
        }
    }
    return STFS_ERR_NOT_FOUND;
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
    uint8_t  extb[STFS_META_DIR_CAP_BYTES];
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
    rc = dir_chunk_load(volume, dsubj, new_index, buf, &tail);
    if (rc != STFS_OK) {
        return rc;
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
    prev = tail.subject;
    prev_len = tail.payload_len;
    new_index += 1u;
    nsubj = dir_chunk_subject(dsubj, new_index);
    stfs_meta_dirhead_mark_chained(buf);     /* DIR1 → DIR2：旧读者明确拒收，不静默少看 */
    stfs_meta_dirhead_set_next_chunk(buf, new_index);
#ifdef STFS_META_TRACE_CORRUPT
    /*
     * ★ 取证（维护者 2026-11-13）：链的**唯一写入点**就在这里（末块写 next + 新块，同一事务）。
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
    return STFS_OK;
}

stfs_status_t stfs_meta_dir_create(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t program_folder_set,
                                   uint32_t program_folder, stfs_handle_t *out_handle,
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
    dir_chunk_t chunk;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t affected[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint8_t  child_payload[STFS_META_DIR_CAP_BYTES];
    uint32_t nlen;
    uint32_t chunk_index = 0u;
    stfs_status_t rc;

    if (name == NULL || out_handle == NULL) {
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
    rc = stfs_meta_check_name(name, STFS_META_MAX_NAME_BYTES);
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
        stfs_status_t lrc = dir_chunk_load(volume, &psubj, chunk_index, buf, &chunk);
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

        rc = stfs_meta_attrs_area_alloc(attrs, dh.attrs_cap, &slot_idx);
        if (rc != STFS_OK) {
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
        rc = stfs_meta_attrs_area_put(attrs, dh.attrs_cap, slot_idx, &at);
        if (rc != STFS_OK) {
            return rc;
        }
        if (out_attrs != NULL) {
            *out_attrs = at;
        }
        e.attrs_slot = slot_idx;
    }

    rc = stfs_meta_dirview_insert(&dv, &e);
    if (rc != STFS_OK) {
        return rc;
    }
    stfs_meta_dirhead_set_entry_bytes(buf, dv.used);

    /* --- 句柄槽（§5.9）---------------------------------------------------------- */
    cslot = stfs_meta_slot_alloc(volume, STFS_META_SLOT_DIR, &e.subject, 0u);
    if (cslot == NULL) {
        return STFS_ERR_NO_SPACE;
    }
    cslot->parent = psubj;
    cslot->attrs_slot = e.attrs_slot;
    cslot->has_parent = 1u;

    /* --- 子目录对象载荷（空目录）----------------------------------------------- */
    if (stfs_meta_dirhead_init(child_payload, sizeof(child_payload),
                               STFS_META_DIR_ATTRS_PER_CLUSTER * STFS_META_ATTR_REC_BYTES) == 0u) {
        stfs_meta_slot_free(cslot);
        return STFS_ERR_NO_SPACE;
    }

    /* --- 一次事务写两个对象：末块新版本 + 子目录对象（两个用户暂存槽，正好够） ------ */
    csubj = e.subject;
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &chunk.subject,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk.subject.a, 0u, 0u, buf,
                                       chunk.payload_len);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_stage_write(volume, &csubj, (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)csubj.a, 0u, 0u, child_payload,
                                       (uint32_t)sizeof(child_payload));
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        stfs_meta_slot_free(cslot);
        return rc;
    }
    rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, affected, &ac, NULL);
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);
        stfs_meta_slot_free(cslot);
        return rc;
    }
    *out_handle = (stfs_handle_t)(uintptr_t)cslot;
    return STFS_OK;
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
    uint32_t n = 0u;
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
    /* 目录主体：卷句柄 = 根；否则从槽取（必须目录） */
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
     */
    count = dir_chain_manifest(volume, &dsubj, NULL, 0u, NULL);
    if (count <= 0) {
        /* 空目录：从头枚举 ⇒ 0 条；带游标续读 ⇒ 没有更多。 */
        out->struct_size = (uint32_t)sizeof(*out);
        out->entry_count = 0u;
        out->affected_count = 0u;
        out->cursor.progress = 0u;
        out->cursor.more = 0u;
        return (opts->cursor != NULL) ? STFS_ERR_NOT_FOUND : STFS_OK;
    }
    cur = (opts->cursor != NULL) ? (uint32_t)opts->cursor->progress : 0u;
    ci = cur / STFS_META_DIR_CAP_BYTES;
    local = cur % STFS_META_DIR_CAP_BYTES;
    if (ci >= (uint32_t)count) {
        return STFS_ERR_INVALID_ARG;         /* 游标超界 ⇒ 拒（不按越界读） */
    }
    while (n < opts->max_entries && ci < (uint32_t)count) {
        dir_chunk_t c;
        stfs_meta_dirview_t cv;
        uint32_t usable;

        rc = dir_chunk_load(volume, &dsubj, ci, buf, &c);
        if (rc != STFS_OK) {
            if (n != 0u) {
                break;                       /* 已取到条目：如实停在块边界 */
            }
            return rc;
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
            if (stfs_meta_attrs_area_get(buf + c.attrs_off, c.attrs_cap, e.attrs_slot, &at)
                    == STFS_OK) {
                ent->file_id = at.file_id;
                ent->folder_id = at.folder_id;
                ent->size_bytes = at.size_bytes;
                ent->modified_ns = at.modified_ns;
                ent->ntfs_attrs = at.ntfs_attrs;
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
            break;                           /* 本页取满且本块还有 ⇒ 续读（游标停在本块内） */
        }
        /* 本块看完：跳到下一块的块首（空格子不产生游标 → 块内偏移 0）。 */
        ci += 1u;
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
    out->cursor.more = (ci < (uint32_t)count) ? 1u : 0u;
    if (n == 0u) {
        return (opts->cursor != NULL) ? STFS_ERR_NOT_FOUND : STFS_OK;
    }
    return STFS_OK;
}

/* 按父主体删除：把“父句柄解析”与“真正删除”拆开，供 remove_subject 复用（不复制删除逻辑）。 */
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
    return STFS_OK;
}

static stfs_status_t dir_remove_impl(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, uint32_t recursive,
                                    uint32_t mark_only, stfs_subject_t *affected,
                                    uint32_t *affected_count);

/*
 * ★ 释放窗口（维护者 2026-11-13 ③-段1）：rm 会写一个事务对象，而分配前必过 INV-8 空间闸门；
 *   卷接近满时那条闸门会让「删除」也失败 ⇒ 删不掉 ⇒ 永远腾不出空间（死锁形态，实测 free=5.1% 时 rm 全 NO_SPACE）。
 *   这里只做**成对的窗口标记**：真正的“允许借用保留线”在 cow.c 的分配闸门里（depth>0 且 clusters<=32）。
 *   用包装函数而不是改函数体内每个 return：语义等价、出口唯一、不改动这 1000 行里的任何逻辑。
 */
stfs_status_t stfs_meta_dir_remove(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, uint32_t recursive,
                                   uint32_t mark_only, stfs_subject_t *affected,
                                   uint32_t *affected_count)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t mark;
    stfs_status_t rrc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    mark = wctx->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_remove_impl(volume, parent, name, recursive, mark_only, affected, affected_count);
    stfs_meta_release_exit(wctx);
    if (wctx->release_op_depth != mark) {
        return STFS_ERR_CORRUPT;   /* 窗口没配对：宁可响亮失败，也不静默把常驻窗口留在上下文里 */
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
    return dir_remove_entry(ctx, volume, psubj, name, recursive, mark_only, affected,
                            affected_count);
}

static stfs_status_t dir_remove_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
                                      stfs_subject_t psubj, const char *name,
                                      uint32_t recursive, uint32_t mark_only,
                                      stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    dir_chunk_t chunk;
    stfs_txn_id_t txn = 0u;
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *buf;
    uint8_t  childbuf[STFS_META_DIR_CAP_BYTES];
    uint32_t got = 0u;
    uint32_t ci = 0u;
    stfs_status_t rc;

    (void)volume;
    if (name == NULL) {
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
    rc = stfs_meta_check_name(name, STFS_META_MAX_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->obj_scratch_bytes < STFS_META_DIR_CAP_BYTES) {
        return STFS_ERR_NO_SPACE;
    }
    buf = ctx->obj_scratch;
    /*
     * 跨块查：目录可能是**块链**（§5.11 B），条目落在哪一块由 `dir_chain_find` 给出。
     * 只查块 0 会让"第 5 条之后的条目"全部变成 NOT_FOUND。
     */
    rc = dir_chain_find(volume, &psubj, name, buf, &e, &ci, NULL, NULL);
    if (rc != STFS_OK) {
        return rc;                            /* NOT_FOUND / CORRUPT */
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) != 0u) {
        /* 目录：recursive = 0 时非空则拒 —— 用**局部缓冲**读子目录，避免覆盖父目录载荷。 */
        uint32_t cgot = 0u;
        stfs_gen_t cgen = 0u;
        stfs_status_t crc = stfs_meta_subject_read(volume, &e.subject, childbuf,
                                                   (uint32_t)sizeof(childbuf), &cgot, &cgen);
        uint32_t live = 0u;
        if (crc == STFS_OK && cgot > 0u) {
            stfs_meta_dir_head_t ch;
            stfs_meta_dirview_t cdv;
            stfs_meta_dirent_t ce;
            uint32_t cc = 0u;
            if (stfs_meta_dirhead_validate(childbuf, cgot, &ch) == STFS_OK &&
                stfs_meta_dirview_init(&cdv, stfs_meta_dirhead_entries(childbuf),
                                       ch.entry_bytes, ch.entry_cap) == STFS_OK) {
                while (stfs_meta_dirview_next(&cdv, &cc, &ce) == STFS_OK) {
                    live++;
                }
            } else {
                STFS_RET_CORRUPT();
            }
        }
        if (recursive == 0u && live > 0u) {
            return STFS_ERR_DIR_NOT_EMPTY;
        }
    } else if (recursive != 0u) {
        return STFS_ERR_NOT_DIR;              /* 对非目录要求递归 ⇒ 用法错误 */
    }
    /* ★ 必须**重读父载荷**：上面的子目录检查调用了 `subject_read`，而 40 的对象读路径会
     * 用到 `ctx->obj_scratch` ⇒ 父目录载荷（`buf`）已被冲掉（本轮实测：随后一律 -6 CORRUPT）。
     * 重读的必须是**条目所在的那一块**（`ci`），不是块 0。 */
    rc = dir_chunk_load(volume, &psubj, ci, buf, &chunk);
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
        if (rec_en != 0u && rec_grace != 0u && recursive == 0u) {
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
            mark_only = 1u;   /* 属性槽保留：恢复后 size/时间/名字仍在 */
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
        uint32_t slots = dh.attrs_cap / STFS_META_ATTR_REC_BYTES;
        if ((uint32_t)e.attrs_slot < slots) {
            uint8_t *rec = buf + dh.attrs_off +
                           ((uint32_t)e.attrs_slot * STFS_META_ATTR_REC_BYTES);
            uint32_t k;
            for (k = 0u; k < STFS_META_ATTR_REC_BYTES; k++) {
                rec[k] = 0u;
            }
        }
    }
dir_remove_commit:
    rc = stfs_meta_txn_begin(volume, (uint32_t)STFS_TXN_SCOPE_METADATA, 0u, &txn, NULL);
    if (rc == STFS_OK) {
        /* 写回**条目所在块**的主体（可能不是目录自身 ⇒ 用 chunk.subject） */
        rc = stfs_meta_txn_stage_write(volume, &chunk.subject,
                                       (uint32_t)STFS_META_OBJ_FOLDER_LOG,
                                       (uint64_t)chunk.subject.a, 0u, 0u, buf, got);
    }
    if (rc == STFS_OK) {
        rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
    }
    if (rc != STFS_OK) {
        (void)stfs_meta_txn_abort(volume, txn);   /* 错误路径必须收尾（同 dir_create 的教训） */
        return rc;
    }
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


/* ==========================================================================
 * § B4-②  回收站：参数 / 墓碑定位 / 恢复 / 列举 / 清扫
 * ==========================================================================
 * 设计裁定 2026-10-22：「回收站语义默认开启、30 天默认宽限（参数可调、0=立即回收），
 * 期满或手动清空才真正落盘回收。」
 *
 * 落地口径（逐条与裁定对齐，不留灰区）：
 *   · 默认开启：ctx->recycle.struct_size == 0 ⇒ enabled = 1、grace = 30 天；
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
        /* 未配置 = 裁定默认：开启 + 30 天。 */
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
    uint32_t slots = dh->attrs_cap / STFS_META_ATTR_REC_BYTES;

    if ((uint32_t)e->attrs_slot >= slots) {
        return STFS_ERR_NOT_FOUND;
    }
    return stfs_meta_attr_decode(buf + dh->attrs_off +
                                     (uint32_t)e->attrs_slot * STFS_META_ATTR_REC_BYTES,
                                 STFS_META_ATTR_REC_BYTES, out);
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
        stfs_status_t rc = dir_chunk_load(volume, psubj, i, buf, &c);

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
    stfs_meta_dirview_t dv;
    uint32_t off = 0u;
    uint32_t written;
    uint32_t rec_en = 0u;
    uint64_t rec_grace = 0u;
    uint64_t file_id_found = 0u;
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
        uint8_t lbuf[STFS_META_DIR_CAP_BYTES];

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

        if (name == NULL) {
            stfs_file_attrs_t a;

            memset(&a, 0, sizeof(a));
            if (dir_recycle_attrs(ctx->obj_scratch, &dh, &e, &a) == STFS_OK) {
                file_id_found = (uint64_t)a.file_id;
            }
        }
        if (now_ns > 0 && (uint64_t)now_ns >= deleted_ns &&
            (uint64_t)now_ns - deleted_ns > grace_ns) {
            /* 宽限外：**如实拒绝**（不许静默成功，也不许"恢复了但数据已被回收"）。 */
            return STFS_ERR_NOT_FOUND;
        }
    }
    /* 恢复：清回收位、清时间戳（object_cluster 回到"未知提示"的 0）。 */
    e.flags = (uint16_t)(e.flags & (uint16_t)~STFS_META_DIRENT_FLAG_RECYCLE);
    e.object_cluster = 0u;
    {
        /* 偏移 off 是**条目区内**偏移（locate 给出的），容量按视图剩余算。 */
        rc = stfs_meta_dirview_init(&dv, stfs_meta_dirhead_entries(ctx->obj_scratch),
                                    dh.entry_bytes, dh.entry_cap);
        if (rc != STFS_OK) {
            return rc;
        }
        written = stfs_meta_dirent_encode(
            stfs_meta_dirhead_entries(ctx->obj_scratch) + off, dv.cap - off, &e);
        if (written == 0u) {
            STFS_RET_CORRUPT();
        }
        stfs_meta_dirhead_set_entry_bytes(ctx->obj_scratch, dv.used);
    }
    if (name == NULL && file_id_found == 0u) {
        file_id_found = file_id;
    }
    if (out != NULL) {
        dir_recycle_fill_entry(out, &e, &psubj, file_id_found, now_ns, rec_grace);
        out->grace_remaining_ns = (int64_t)(rec_grace * UINT64_C(1000000000));
    }
    rc = dir_recycle_commit_chunk(volume, &chunk, ctx->obj_scratch);
    return rc;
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
    stfs_subject_t dirs[DIR_RECYCLE_MAX_DIRS];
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
    now_ns = stfs_meta_now_ns(ctx);
    ndirs = 0u;
    dirs[ndirs++] = dir_root_subject();
    for (i = 0u; i < ctx->subject_table.head.count; i++) {
        const stfs_meta_subject_entry_t *row = &ctx->subject_table.entries[i];

        if (stfs_meta_dir_row_is_directory(row) == 0) {
            /* 只走**真目录**：块主体 kind 相同、但 a 带 2^62 位，必须排除（P1 根因，见 meta_internal.h 该谓词） */
            continue;
        }
        if (row->subject.a == 0u && row->subject.b == 0u) {
            continue;   /* 根目录：上面已经放进去了（主体表里可能有它的行，别数两遍） */
        }
        if (ndirs >= (uint32_t)(sizeof(dirs) / sizeof(dirs[0]))) {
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

            rc = dir_chunk_load(volume, &dirs[i], c, ctx->obj_scratch, &chunk);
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
static stfs_status_t dir_purge_one_impl(stfs_handle_t volume,
                                          const stfs_subject_t *psubj, uint32_t chunk_index,
                                          uint32_t entry_off, uint64_t *out_clusters);

/* 释放窗口：与 stfs_meta_dir_remove 同形（purge 也写事务对象，也会被保留线挡死）。 */
static stfs_status_t dir_recycle_purge_one(stfs_handle_t volume,
                                           const stfs_subject_t *psubj, uint32_t chunk_index,
                                           uint32_t entry_off, uint64_t *out_clusters)
{
    stfs_meta_context_t *wctx = stfs_meta_ctx_of(volume);
    uint32_t mark;
    stfs_status_t rrc;

    if (wctx == NULL) {
        return STFS_ERR_INVALID_HANDLE;
    }
    mark = wctx->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_purge_one_impl(volume, psubj, chunk_index, entry_off, out_clusters);
    stfs_meta_release_exit(wctx);
    if (wctx->release_op_depth != mark) {
        return STFS_ERR_CORRUPT;
    }
    return rrc;
}

static stfs_status_t dir_purge_one_impl(stfs_handle_t volume,
                                          const stfs_subject_t *psubj, uint32_t chunk_index,
                                          uint32_t entry_off, uint64_t *out_clusters)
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
    uint32_t off = 0u;
    uint32_t written;
    uint32_t i;
    stfs_status_t rc;

    /* 按 (chunk_index, entry_off) 回读：扫描与回收之间不改目录，偏移稳定；
     * 同时校验 RRCYCLE 标志仍在（否则如实报 NOT_FOUND，不误删）。 */
    rc = dir_chunk_load(volume, psubj, chunk_index, ctx->obj_scratch, &chunk);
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
    /* 对象位置以**主体表**为唯一权威（条目上的 object_cluster 已存删除时刻）。 */
    (void)stfs_meta_subject_visible_ref(ctx, &e.subject, &obj_cluster, &obj_clusters, NULL);
    /* 找到主体行（找不到就只回收条目：行不存在 ⇒ 没有簇可交还）。 */
    memset(&saved_row, 0, sizeof(saved_row));
    for (i = 0u; i < ctx->subject_table.head.count; i++) {
        stfs_meta_subject_entry_t *r = &ctx->subject_table.entries[i];

        if (r->subject.kind == e.subject.kind && r->subject.a == e.subject.a &&
            r->subject.b == e.subject.b) {
            row = r;
            saved_row = *r;
            break;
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
        row->obj_cluster = 0u;
        row->obj_clusters = 0u;
        row->dst_cluster = 0u;
        row->dst_clusters = 0u;
        row->cursor = 0u;
    }
    rc = dir_recycle_commit_chunk(volume, &chunk, ctx->obj_scratch);
    if (rc != STFS_OK) {
        if (row != NULL) {
            *row = saved_row;       /* 提交失败：内存镜像回滚（盘上没变） */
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
        /* ★ P0（2026-11-12 维护者 实测）：这里原来只交还 obj_cluster/obj_clusters
         * （= 该行的**对象头**，1 簇），而文件映射与数据簇在主体行置零之后**再无指针可达**
         * ⇒ 永久泄漏；alloc_walk 也随之少报（实测：删 64 KiB 文件只还 1 簇、少报 18 簇，
         * 证据 verify/evidence/r1-reclaim-2026-11-12.txt）。
         * 改为交还**整个对象**（映射分片 + 数据游程 + 对象头），全部走 B10 通道。
         *
         * 身份用主体 id（e.subject.a）：删除事件的稳定标识；b 只是防同名冲突的盐，不作身份。
         * 脚印侧据此回答「这段簇是被哪一次删除放掉的」。 */
        uint64_t rel = stfs_meta_object_release_all_deleted(volume, obj_cluster, obj_clusters,
                                                            e.subject.a);

        if (out_clusters != NULL) {
            *out_clusters += rel;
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
    wmark = wctx->release_op_depth;
    stfs_meta_release_enter(wctx);
    rrc = dir_sweep_impl(volume, force, out);
    stfs_meta_release_exit(wctx);
    if (wctx->release_op_depth != wmark) {
        return STFS_ERR_CORRUPT;
    }
    return rrc;
}

static stfs_status_t dir_sweep_impl(stfs_handle_t volume, uint32_t force,
                                     stfs_meta_recycle_result_t *out)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    stfs_meta_recycle_result_t res;
    dir_recycle_sweep_ctx_t sc;
    uint64_t rec_grace = 0u;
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
    memset(&res, 0, sizeof(res));
    res.struct_size = (uint32_t)sizeof(res);
    stfs_meta_recycle_effective(ctx, NULL, &rec_grace);
    memset(&sc, 0, sizeof(sc));
    sc.grace_seconds = rec_grace;
    sc.res = &res;
    rc = dir_recycle_walk(volume, dir_recycle_sweep_visit, &sc, &considered);
    res.considered = considered;
    if (rc != STFS_OK) {
        if (out != NULL) {
            *out = res;
        }
        return rc;
    }
    for (i = 0u; i < sc.nhits; i++) {
        uint64_t deleted_ns = sc.hits[i].deleted_ns;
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
        prc = dir_recycle_purge_one(volume, &sc.hits[i].parent, sc.hits[i].chunk_index,
                                    sc.hits[i].entry_off, &released);
        if (prc != STFS_OK) {
            if (out != NULL) {
                *out = res;
            }
            return prc;
        }
        res.purged += 1u;
        if (force == 0u) {
            res.expired += 1u;
        }
        res.clusters_released += released;
    }
    if (out != NULL) {
        *out = res;
    }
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
    rc = dir_chunk_load(volume, dsubj, index, buf, &c);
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
    rc = dir_chunk_load(volume, dsubj, (uint32_t)count - 1u, buf, &c);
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

        rc = dir_chunk_load(volume, dsubj, c, buf, &chunk);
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

stfs_status_t stfs_meta_dir_remove_subject(stfs_handle_t volume, const stfs_subject_t *subject,
                                           uint32_t recursive, uint32_t mark_only,
                                           stfs_subject_t *affected, uint32_t *affected_count)
{
    stfs_meta_context_t *ctx = stfs_meta_ctx_of(volume);
    uint8_t *buf;
    uint32_t mark;
    char *namebuf;
    uint32_t i;
    uint32_t total;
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
    mark = ctx->work_used;
    namebuf = (char *)stfs_meta_work_acquire(ctx, (uint32_t)(STFS_META_DIRENT_NAME_BYTES + 1u));
    if (namebuf == NULL) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    /* 根 + 主体表**全部** FOLDER_LOG 行：无边数上限、无 64/4096 截断。 */
    total = ctx->subject_table.head.count;
    for (i = 0u; i <= total; i++) {
        stfs_subject_t dsubj;

        if (i == 0u) {
            dsubj = dir_root_subject();
        } else {
            const stfs_meta_subject_entry_t *row = &ctx->subject_table.entries[i - 1u];

            if (row->subject.kind != (uint32_t)STFS_SUBJECT_FOLDER_LOG ||
                row->obj_clusters == 0u) {
                continue;
            }
            dsubj = row->subject;
        }
        rc = dir_scan_one_for_subject(volume, &dsubj, subject, buf, namebuf);
        if (rc == STFS_ERR_NOT_FOUND) {
            continue;
        }
        if (rc != STFS_OK) {
            ctx->work_used = mark;
            return rc;
        }
        rc = dir_remove_entry(ctx, volume, dsubj, namebuf, recursive, mark_only, affected,
                              affected_count);
        ctx->work_used = mark;
        return rc;
    }
    ctx->work_used = mark;
    return STFS_ERR_NOT_FOUND;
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
    stfs_subject_t acc[8];
    uint32_t ac = 8u;
    stfs_seq_t seq = 0u;
    uint8_t *sbuf;
    stfs_subject_t schunk;          /* 源条目所在块的主体（块 i>0 ≠ 目录自身主体） */
    stfs_subject_t dchunk;          /* 目的目录末块的主体 */
    /* 目的目录载荷的局部缓冲：必须够装**一块**（`dir_chunk_load` 按
     * `STFS_META_DIR_CAP_BYTES` 读；曾用 INIT(2048) ⇒ 栈上越界写 2040 B ⇒ 崩溃）。 */
    uint8_t  dbuf[STFS_META_DIR_CAP_BYTES];
    uint32_t sgot = 0u, dgot = 0u;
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
    rc = stfs_meta_write_allowed(ctx);
    if (rc != STFS_OK) {
        return rc;
    }
    if (ctx->tables_present == 0u) {
        return STFS_ERR_RECOVERY_REQUIRED;
    }
    rc = stfs_meta_check_name(opts->src_name, STFS_META_MAX_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_check_name(opts->dst_name, STFS_META_MAX_NAME_BYTES);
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
            rc = stfs_meta_dir_load_chunk(volume, &ssubj, src_index, sbuf, &sdh, &schunk, &sgot);
            if (rc != STFS_OK) { return rc; }
            rc = stfs_meta_dirview_init(&sdv, stfs_meta_dirhead_entries(sbuf),
                                        sdh.entry_bytes, sdh.entry_cap);
            if (rc != STFS_OK) { return rc; }
            rc = stfs_meta_dir_load_ex(volume, &dsubj, dbuf, &ddv, &ddh, &dgot, &dchunk);
            if (rc != STFS_OK) { return rc; }
            if (stfs_meta_dirview_find(&ddv, opts->dst_name, &e, NULL) == STFS_OK) {
                return STFS_ERR_ALREADY_EXISTS;
            }
            ne = moved;
            ne.name_len = 0u;
            while (ne.name_len < STFS_META_MAX_NAME_BYTES && opts->dst_name[ne.name_len] != '\0') {
                ne.name_len++;
            }
            if (ne.name_len == 0u) { return STFS_ERR_NAME_INVALID; }
            ne.name = opts->dst_name;
            ne.name_hash = stfs_meta_name_hash(opts->dst_name);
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
                    old_pid = stfs_meta_ctx_of(volume)->subject_table.entries[ridx].parent_folder_id;
                    old_slot = stfs_meta_ctx_of(volume)->subject_table.entries[ridx].attrs_slot;
                }
                /* 先改内存行，再提交（这样行与目录项**同一次落盘**）；失败则回滚。 */
                if (is_file != 0u) {
                    stfs_meta_subject_reverse_ptr_set(stfs_meta_ctx_of(volume), &moved.subject,
                                                      (uint32_t)dsubj.a, moved.attrs_slot);
                }
                if (rc == STFS_OK) { rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL); }
                if (rc != STFS_OK) {
                    (void)stfs_meta_txn_abort(volume, txn);
                    if (is_file != 0u && ridx < stfs_meta_ctx_of(volume)->subject_table.head.count) {
                        /* 提交没生效 ⇒ 盘上没变，内存镜像也不能先变 */
                        stfs_meta_ctx_of(volume)->subject_table.entries[ridx].parent_folder_id = old_pid;
                        stfs_meta_ctx_of(volume)->subject_table.entries[ridx].attrs_slot = old_slot;
                    }
                    return rc;
                }
            }
            if (affected != NULL && affected_count != NULL) {
                affected[0] = ssubj; affected[1] = dsubj; *affected_count = 2u;
            } else if (affected_count != NULL) { *affected_count = 2u; }
            return STFS_OK;
        }
    }

    /* 目的目录**先读**进局部缓冲（source 读进 obj_scratch；subject_read 会占用它）。 */
    if (same_parent == 0) {
        rc = stfs_meta_dir_load_ex(volume, &dsubj, dbuf, &ddv, &ddh, &dgot, &dchunk);
        if (rc != STFS_OK) {
            return rc;
        }
        if (stfs_meta_dirview_find(&ddv, opts->dst_name, &e, NULL) == STFS_OK) {
            return STFS_ERR_ALREADY_EXISTS;      /* on_conflict = 0 ⇒ 冲突即拒 */
        }
    }
    rc = stfs_meta_dir_load_ex(volume, &ssubj, sbuf, &sdv, &sdh, &sgot, &schunk);
    if (rc != STFS_OK) {
        return rc;
    }
    rc = stfs_meta_dirview_find(&sdv, opts->src_name, &e, NULL);
    if (rc != STFS_OK) {
        return rc;                               /* NOT_FOUND / CORRUPT */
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
        if (affected != NULL && affected_count != NULL) {
            affected[0] = ssubj;
            *affected_count = 1u;
        } else if (affected_count != NULL) {
            *affected_count = 1u;
        }
        return STFS_OK;
    }

    /* 跨父：源载荷已在 obj_scratch；先在 dbuf 里插新条目，再打源墓碑，最后一次事务写两个主体。 */
    {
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
        rc = stfs_meta_dirview_insert(&ddv, &ne);
        if (rc != STFS_OK) {
            return rc;
        }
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
        uint32_t is_file = ((e.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) ? 1u : 0u;
        uint32_t have_row = 0u;

        if (is_file != 0u && stfs_meta_subject_index(ctx, &e.subject, &ridx) == STFS_OK) {
            have_row = 1u;
            old_pid = ctx->subject_table.entries[ridx].parent_folder_id;
            old_slot = ctx->subject_table.entries[ridx].attrs_slot;
            stfs_meta_subject_reverse_ptr_set(ctx, &e.subject, (uint32_t)dsubj.a, e.attrs_slot);
        }
        if (rc == STFS_OK) {
            rc = stfs_meta_txn_commit(volume, txn, 0u, &seq, acc, &ac, NULL);
        }
        if (rc != STFS_OK) {
            (void)stfs_meta_txn_abort(volume, txn);
            if (have_row != 0u) {
                ctx->subject_table.entries[ridx].parent_folder_id = old_pid;
                ctx->subject_table.entries[ridx].attrs_slot = old_slot;
            }
            return rc;
        }
    }
    if (affected != NULL && affected_count != NULL) {
        affected[0] = ssubj;
        affected[1] = dsubj;
        *affected_count = 2u;
    } else if (affected_count != NULL) {
        *affected_count = 2u;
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
    rc = stfs_meta_check_name(name, STFS_META_MAX_NAME_BYTES);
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
        rc = stfs_meta_attrs_area_alloc(attrs, dh.attrs_cap, &slot_idx);
        if (rc != STFS_OK) {
            return rc;
        }
        memset(&at, 0, sizeof(at));
        at.struct_size = STFS_META_ATTR_REC_BYTES;
        at.class_ = (tslot->kind == STFS_META_SLOT_DIR) ? 1u : 0u;
        at.subject = tslot->subject;
        at.link_count = 1u;
        rc = stfs_meta_attrs_area_put(attrs, dh.attrs_cap, slot_idx, &at);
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
        if (stfs_meta_attrs_area_get(buf + dh.attrs_off, dh.attrs_cap, slot->attrs_slot, &at)
                == STFS_OK) {
            at.in_program_folder = (is_program != 0u) ? 1u : 0u;
            rc = stfs_meta_attrs_area_put(buf + dh.attrs_off, dh.attrs_cap, slot->attrs_slot, &at);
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

/** 回收**一条**目录条目：落真墓碑 + 主体行 DEAD + 经 B10 交还簇。
 *
 * 幂等：条目已经是 TOMB/RECYCLE/空 ⇒ 返回 NOT_FOUND（调用方按「已经没了」处理，不当错误）。
 * 顺序与回收站清扫一致：**先让盘上不再引用，再让分配器可复用**。
 */
static stfs_status_t dir_tree_kill_entry(stfs_meta_context_t *ctx, stfs_handle_t volume,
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
    uint32_t i;
    stfs_status_t rc;

    rc = dir_chunk_load(volume, psubj, chunk_index, ctx->obj_scratch, &chunk);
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
    /* 对象位置以**主体表**为唯一权威（条目上的 object_cluster 可能已被回收站借用）。 */
    (void)stfs_meta_subject_visible_ref(ctx, &e.subject, &obj_cluster, &obj_clusters, NULL);
    memset(&saved_row, 0, sizeof(saved_row));
    for (i = 0u; i < ctx->subject_table.head.count; i++) {
        stfs_meta_subject_entry_t *r = &ctx->subject_table.entries[i];

        if (r->subject.kind == e.subject.kind && r->subject.a == e.subject.a &&
            r->subject.b == e.subject.b) {
            row = r;
            saved_row = *r;
            break;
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
    if (row != NULL) {
        row->state = (uint32_t)STFS_SUBJECT_STATE_DEAD;
        row->obj_cluster = 0u;
        row->obj_clusters = 0u;
        row->dst_cluster = 0u;
        row->dst_clusters = 0u;
        row->cursor = 0u;
    }
    rc = dir_recycle_commit_chunk(volume, &chunk, ctx->obj_scratch);
    if (rc != STFS_OK) {
        if (row != NULL) {
            *row = saved_row;           /* 提交失败：内存镜像回滚（盘上没变） */
        }
        return rc;
    }
    if (obj_cluster != 0u && obj_clusters != 0u) {
        /* ★ P0（2026-11-12 维护者 实测，第二处同型）：整块蒸发这里原来调
         * stfs_meta_object_free()（**绕过** B10 脚印/冷却通道），而且只还对象头 ——
         * 与回收站清扫那处是同一个缺陷的两个实例：
         *   ① 无痕释放 ⇒ 恢复侧无法回答「这批簇是被哪一次蒸发放掉的」；
         *   ② 文件映射与数据簇在主体行置零后无指针可达 ⇒ 永久泄漏。
         * 实测证据：40 套件 A1 的「每个文件对象的簇都在 B10 脚印里」缺 17 个。
         *
         * 改为走与回收站清扫**同一个**入口（整对象 + B10 通道），
         * 身份用主体 id：与回收站清扫同一口径。 */
        uint64_t rel = stfs_meta_object_release_all_deleted(volume, obj_cluster, obj_clusters,
                                                            e.subject.a);

        if (out_clusters != NULL) {
            *out_clusters += rel;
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

            rc = dir_chunk_load(volume, subject, c, ctx->obj_scratch, &chunk);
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

stfs_status_t stfs_meta_tree_delete(stfs_handle_t volume, stfs_handle_t parent,
                                    const char *name, stfs_meta_tree_delete_result_t *out)
{
    stfs_meta_context_t *ctx;
    stfs_meta_handle_slot_t *pslot;
    stfs_subject_t psubj;
    stfs_meta_dirview_t dv;
    stfs_meta_dir_head_t dh;
    stfs_meta_dirent_t e;
    dir_chunk_t chunk;
    uint32_t ci = 0u;
    uint32_t off = 0u;
    uint32_t written;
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
    rc = stfs_meta_check_name(name, STFS_META_MAX_NAME_BYTES);
    if (rc != STFS_OK) {
        return rc;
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
    rc = dir_chain_find(volume, &psubj, name, ctx->obj_scratch, &e, &ci, NULL, NULL);
    if (rc != STFS_OK) {
        return rc;                    /* NOT_FOUND / CORRUPT */
    }
    if ((e.flags & STFS_META_DIRENT_FLAG_DIR) == 0u) {
        return STFS_ERR_NOT_DIR;      /* 整树删除只对目录有意义（文件走 file_remove） */
    }
    /* 重读条目所在块（上面的 find 用过 obj_scratch，且 ci 可能不是块 0）。 */
    rc = dir_chunk_load(volume, &psubj, ci, ctx->obj_scratch, &chunk);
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

stfs_status_t stfs_meta_tree_percolate(stfs_handle_t volume, uint32_t budget,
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
