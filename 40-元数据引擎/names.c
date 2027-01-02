/*
 * names.c — 包 40（元数据引擎）· E2（§5.11 草案）目录名字条目的编解码 + 折叠/哈希
 * ============================================================================
 * 纯函数、零分配、freestanding：名字层的所有后续动作（查找/插入/删除/重写）都靠这一层
 * 把字节与结构互转；把"格式算术"关在这里，避免散落在各处各算一遍。
 */

#include "meta_internal.h"   /* 需要 stfs_meta_check_name（包内校验）*/
#include "names_casefold_table.h"   /* D5：Unicode 15.0.0 Simple Case Folding 表（tools/gen_casefold.py 生成）*/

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
 *   **漏掉两类形态**：三元式（`cond ? rc : STFS_ERR_CORRUPT`）与强转式（`return (int32_t)STFS_ERR_CORRUPT;`）。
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
/* ==========================================================================
 * Unicode Simple Case Folding（D5 / task-32）
 * ==========================================================================
 * 口径：Unicode 15.0.0 Simple Case Folding = CaseFolding.txt 的 C+S 状态（1:1 码点映射；
 *   T（Turkic）不取、F（full expansion，如 ß→ss）不取）。参照 NTFS `$UpCase` 的思路：
 *   文件系统名比较走 1:1 简单映射（不扩张长度、不把 ß 与 ss 合并）；名字本身仍按调用方
 *   给的原始字节落盘（CASE_PRESERVING），折叠只用于比较与内存索引的键。
 * 边界：
 *   · 合法 UTF-8（创建/改名入口已由 stfs_meta_check_dirent_name 严格校验）：按码点做
 *     simple fold 比较；折叠可能改变 UTF-8 字节长度（如 U+212A K → k 3→1 字节）⇒ 用码点流
 *     比较，不先比字节长度。
 *   · 非 UTF-8 / WTF-8 未配对代理：创建入口拒（NAME_INVALID）；本层函数若被直接喂坏字节则
 *     **不折叠**，回退逐字节 ASCII A-Z 折叠比较（旧行为；不崩、不误配）。
 *   · 简单折叠不做的等价（不可扩张）：ß≠ss、ﬀ≠ff、İ≠i、全角 Ａ≠ASCII a（不做 NFKC）。
 * 哈希/磁盘兼容：
 *   · 落盘 `name_hash` 仍是旧算法（对原始字节做 ASCII A-Z 折叠 + FNV-1a）——旧卷条目哈希逐位
 *     不变、新写条目也用同一旧算法；旧读者仍能按旧口径查 ASCII/精确非 ASCII 名。
 *   · 内存目录索引改用 fold hash（合法 UTF-8 按折叠后码点的规范 UTF-8 字节 FNV-1a；纯 ASCII
 *     与旧哈希逐位相同）；折叠比较是权威——names.c 的 dirview 查找/插入在 hash 不命中但
 *     任一侧含非 ASCII 字节时仍做折叠比较，旧卷非 ASCII 条目也能按新规则匹配。
 */
static uint32_t names_cstr_len(const char *s)
{
    uint32_t n = 0u;

    while (s[n] != '\0') {
        n++;
    }
    return n;
}

static uint32_t names_has_nonascii(const char *s, uint32_t len)
{
    uint32_t i;

    if (s == NULL) {
        return 0u;
    }
    for (i = 0u; i < len; i++) {
        if ((unsigned char)s[i] >= 0x80u) {
            return 1u;
        }
    }
    return 0u;
}

static uint32_t names_cf_fold_cp(uint32_t cp)
{
    uint32_t lo;
    uint32_t hi;

    if (cp >= 0x41u && cp <= 0x5Au) {
        return cp + 32u;                  /* ASCII A-Z 快路（表里也有，只是省一次二分） */
    }
    lo = 0u;
    hi = (uint32_t)STFS_NAMES_CASEFOLD_TABLE_COUNT;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) / 2u);

        if (g_stfs_names_casefold_table[mid].from < cp) {
            lo = mid + 1u;
        } else if (g_stfs_names_casefold_table[mid].from > cp) {
            hi = mid;
        } else {
            return g_stfs_names_casefold_table[mid].to;
        }
    }
    return cp;
}

/* 严格 UTF-8 单码点解码（拒绝过长编码/孤立续字节/代理区/越界）。返回 1=成功。 */
static uint32_t names_utf8_next(const char *s, uint32_t len, uint32_t *io, uint32_t *out_cp)
{
    uint32_t i = *io;
    unsigned char c;
    uint32_t cp;
    uint32_t need;
    uint32_t min_cp;
    uint32_t k;

    if (i >= len) {
        return 0u;
    }
    c = (unsigned char)s[i];
    i += 1u;
    if (c < 0x80u) {
        cp = (uint32_t)c;
        need = 0u;
        min_cp = 0u;
    } else if (c >= 0xC2u && c <= 0xDFu) {
        cp = (uint32_t)(c & 0x1Fu);
        need = 1u;
        min_cp = 0x80u;
    } else if (c >= 0xE0u && c <= 0xEFu) {
        cp = (uint32_t)(c & 0x0Fu);
        need = 2u;
        min_cp = 0x800u;
    } else if (c >= 0xF0u && c <= 0xF4u) {
        cp = (uint32_t)(c & 0x07u);
        need = 3u;
        min_cp = 0x10000u;
    } else {
        return 0u;
    }
    for (k = 0u; k < need; k++) {
        unsigned char cc;

        if (i >= len) {
            return 0u;
        }
        cc = (unsigned char)s[i];
        i += 1u;
        if ((cc & 0xC0u) != 0x80u) {
            return 0u;
        }
        cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
    }
    if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        return 0u;
    }
    *io = i;
    *out_cp = cp;
    return 1u;
}

static uint32_t names_utf8_valid(const char *s, uint32_t len)
{
    uint32_t i = 0u;
    uint32_t cp = 0u;

    while (i < len) {
        if (names_utf8_next(s, len, &i, &cp) == 0u) {
            return 0u;
        }
    }
    return 1u;
}

static uint32_t names_fold_valid_eq(const char *a, uint32_t alen, const char *b, uint32_t blen)
{
    uint32_t ia = 0u;
    uint32_t ib = 0u;
    uint32_t ca;
    uint32_t cb;

    for (;;) {
        if (ia >= alen || ib >= blen) {
            return (ia == alen && ib == blen) ? 1u : 0u;
        }
        if (names_utf8_next(a, alen, &ia, &ca) == 0u) {
            return 0u;
        }
        if (names_utf8_next(b, blen, &ib, &cb) == 0u) {
            return 0u;
        }
        if (names_cf_fold_cp(ca) != names_cf_fold_cp(cb)) {
            return 0u;
        }
    }
}

/* 非 UTF-8 回退：逐字节 ASCII A-Z 折叠比较（与旧口径逐字一致；长度必须相同）。 */
static uint32_t names_ascii_fold_eq(const char *a, uint32_t alen, const char *b, uint32_t blen)
{
    uint32_t i;

    if (alen != blen) {
        return 0u;
    }
    for (i = 0u; i < alen; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];

        if (ca >= (unsigned char)'A' && ca <= (unsigned char)'Z') {
            ca = (unsigned char)(ca - (unsigned char)'A' + (unsigned char)'a');
        }
        if (cb >= (unsigned char)'A' && cb <= (unsigned char)'Z') {
            cb = (unsigned char)(cb - (unsigned char)'A' + (unsigned char)'a');
        }
        if (ca != cb) {
            return 0u;
        }
    }
    return 1u;
}

uint32_t stfs_meta_name_hash(const char *name)
{
    uint32_t len = 0u;

    if (name == NULL) {
        return 0u;
    }
    while (name[len] != '\0') {
        len++;
    }
    /*
     * 单一实现：NUL 结尾版只是"按 strlen 截断"的 _n 版。
     * 为什么委托：目录项里的名字（name_len 可达 765 B）不保证 NUL 结尾，
     * 长名/借用名路径必须走 _n；两处各写一份 FNV 迟早漂移。
     */
    return stfs_meta_name_hash_n(name, len);
}

uint32_t stfs_meta_name_hash_n(const char *name, uint32_t len)
{
    uint32_t h = 2166136261u;
    uint32_t i;
    if (name == NULL) {
        return 0u;
    }
    for (i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c >= (unsigned char)'A' && c <= (unsigned char)'Z') {
            c = (unsigned char)(c - (unsigned char)'A' + (unsigned char)'a');
        }
        h ^= (uint32_t)c;
        h *= 16777619u;
    }
    return h;
}

uint32_t stfs_meta_name_fold_eq(const char *a, const char *b)
{
    uint32_t alen;
    uint32_t blen;

    if (a == NULL || b == NULL) {
        return (a == b) ? 1u : 0u;
    }
    alen = names_cstr_len(a);
    blen = names_cstr_len(b);
    if (names_utf8_valid(a, alen) != 0u && names_utf8_valid(b, blen) != 0u) {
        return names_fold_valid_eq(a, alen, b, blen);
    }
    return names_ascii_fold_eq(a, alen, b, blen);
}

uint32_t stfs_meta_name_fold_eq_n(const char *a, uint32_t alen,
                                  const char *b, uint32_t blen)
{
    if (a == NULL || b == NULL) {
        return 0u;
    }
    if (names_utf8_valid(a, alen) != 0u && names_utf8_valid(b, blen) != 0u) {
        return names_fold_valid_eq(a, alen, b, blen);
    }
    return names_ascii_fold_eq(a, alen, b, blen);
}

static uint32_t names_fnv_byte(uint32_t h, uint32_t c)
{
    h ^= c;
    h *= 16777619u;
    return h;
}

uint32_t stfs_meta_name_fold_hash_n(const char *name, uint32_t len)
{
    uint32_t h = 2166136261u;
    uint32_t i = 0u;
    uint32_t cp = 0u;

    if (name == NULL) {
        return 0u;
    }
    if (names_utf8_valid(name, len) == 0u) {
        return stfs_meta_name_hash_n(name, len);   /* 坏字节：与旧落盘哈希同口径回退 */
    }
    while (i < len) {
        if (names_utf8_next(name, len, &i, &cp) == 0u) {
            return stfs_meta_name_hash_n(name, len);
        }
        cp = names_cf_fold_cp(cp);
        if (cp < 0x80u) {
            h = names_fnv_byte(h, cp);
        } else if (cp < 0x800u) {
            h = names_fnv_byte(h, 0xC0u | (cp >> 6));
            h = names_fnv_byte(h, 0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            h = names_fnv_byte(h, 0xE0u | (cp >> 12));
            h = names_fnv_byte(h, 0x80u | ((cp >> 6) & 0x3Fu));
            h = names_fnv_byte(h, 0x80u | (cp & 0x3Fu));
        } else {
            h = names_fnv_byte(h, 0xF0u | (cp >> 18));
            h = names_fnv_byte(h, 0x80u | ((cp >> 12) & 0x3Fu));
            h = names_fnv_byte(h, 0x80u | ((cp >> 6) & 0x3Fu));
            h = names_fnv_byte(h, 0x80u | (cp & 0x3Fu));
        }
    }
    return h;
}

uint32_t stfs_meta_name_fold_hash(const char *name)
{
    if (name == NULL) {
        return 0u;
    }
    return stfs_meta_name_fold_hash_n(name, names_cstr_len(name));
}

uint32_t stfs_meta_dirent_bytes(uint32_t name_len)
{
    if (name_len > STFS_META_MAX_NAME_BYTES) {
        return 0u;
    }
    return (STFS_META_DIRENT_HEAD_BYTES + name_len + 3u) & ~3u;   /* 4 字节对齐 */
}

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xffffffffu));
    put_u32(p + 4u, (uint32_t)((v >> 32) & 0xffffffffu));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4u) << 32);
}

uint32_t stfs_meta_dirent_encode(uint8_t *buf, uint32_t buf_len,
                                 const stfs_meta_dirent_t *e)
{
    uint32_t need;
    uint32_t i;

    if (buf == NULL || e == NULL) {
        return 0u;
    }
    if (e->name == NULL || e->name_len > STFS_META_MAX_NAME_BYTES) {
        return 0u;
    }
    need = stfs_meta_dirent_bytes((uint32_t)e->name_len);
    if (need == 0u || buf_len < need) {
        return 0u;                       /* 不足即拒：**不写半成品** */
    }
    put_u16(buf + 0u, e->name_len);
    put_u16(buf + 2u, e->flags);
    put_u32(buf + 4u, e->name_hash);
    put_u64(buf + 8u, e->object_cluster);   /* B7：地址域 u64（头 56→60 B） */
    put_u32(buf + 16u, e->attrs_slot);
    /* subject：8 个 4 字节字段（与 stfs_subject_t 的线格式一致：a/b/kind/pad/... ）。
     * 这里按字段逐个写，避免依赖内存布局与对齐（盘上格式必须自洽、与编译器无关）。 */
    put_u32(buf + 20u, e->subject.a);
    put_u32(buf + 24u, e->subject.b);
    put_u32(buf + 28u, e->subject.kind);
    put_u32(buf + 32u, 0u);
    put_u32(buf + 36u, 0u);
    put_u32(buf + 40u, 0u);
    put_u32(buf + 44u, 0u);
    put_u32(buf + 48u, 0u);
    for (i = 0u; i < (uint32_t)e->name_len; i++) {
        buf[STFS_META_DIRENT_HEAD_BYTES + i] = (uint8_t)e->name[i];
    }
    for (i = STFS_META_DIRENT_HEAD_BYTES + (uint32_t)e->name_len; i < need; i++) {
        buf[i] = 0u;                     /* 对齐填充显式归零 ⇒ 编码结果可复现 */
    }
    return need;
}

stfs_status_t stfs_meta_dirent_decode(const uint8_t *buf, uint32_t buf_len,
                                      stfs_meta_dirent_t *out)
{
    uint32_t need;
    uint16_t nlen;

    if (buf == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (buf_len < STFS_META_DIRENT_HEAD_BYTES) {
        return STFS_ERR_INVALID_ARG;
    }
    nlen = get_u16(buf + 0u);
    if ((uint32_t)nlen > STFS_META_MAX_NAME_BYTES) {
        return STFS_ERR_INVALID_ARG;     /* 长度越界 ⇒ 拒，不得按越界长度读 */
    }
    need = stfs_meta_dirent_bytes((uint32_t)nlen);
    if (need == 0u || buf_len < need) {
        return STFS_ERR_INVALID_ARG;
    }
    out->name_len = nlen;
    out->flags = get_u16(buf + 2u);
    out->name_hash = get_u32(buf + 4u);
    out->object_cluster = get_u64(buf + 8u);   /* B7：地址域 u64 */
    out->attrs_slot = get_u32(buf + 16u);
    out->subject.a = get_u32(buf + 20u);
    out->subject.b = get_u32(buf + 24u);
    out->subject.kind = get_u32(buf + 28u);
    out->name = (const char *)(const void *)(buf + STFS_META_DIRENT_HEAD_BYTES);
    return STFS_OK;
}

/* ------------------------------------------------------------------------- */
/* 目录视图：条目序列上的查/插/墓碑/遍历（纯函数）                              */
/* ------------------------------------------------------------------------- */

/** 读一个条目的名字长度并算出占用字节数；越界 ⇒ 0（调用方据此判 CORRUPT）。 */
static uint32_t dv_entry_bytes(const stfs_meta_dirview_t *v, uint32_t off, uint16_t *out_nlen)
{
    if (off + 2u > v->used) {
        return 0u;
    }
    *out_nlen = get_u16(v->buf + off);
    if ((uint32_t)*out_nlen > STFS_META_MAX_NAME_BYTES) {
        return 0u;
    }
    return stfs_meta_dirent_bytes((uint32_t)*out_nlen);
}

stfs_status_t stfs_meta_dirview_init(stfs_meta_dirview_t *v, uint8_t *buf,
                                     uint32_t used, uint32_t cap)
{
    if (v == NULL || buf == NULL || cap == 0u || used > cap) {
        return STFS_ERR_INVALID_ARG;
    }
    v->buf = buf;
    v->used = used;
    v->cap = cap;
    return STFS_OK;
}

stfs_status_t stfs_meta_dirview_find(const stfs_meta_dirview_t *v, const char *name,
                                     stfs_meta_dirent_t *out, uint32_t *out_off)
{
    uint32_t off = 0u;
    uint32_t want_hash;
    uint32_t want_len = 0u;
    uint32_t want_nonascii;

    if (v == NULL || v->buf == NULL || name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    want_hash = stfs_meta_name_hash(name);
    while (name[want_len] != '\0') { want_len++; }
    want_nonascii = names_has_nonascii(name, want_len);
    while (off < v->used) {
        uint16_t nlen = 0u;
        uint32_t bytes = dv_entry_bytes(v, off, &nlen);
        if (bytes == 0u || off + bytes > v->used) {
            STFS_RET_CORRUPT();          /* 视图被破坏：不得继续按越界读 */
        }
        /* B4-②：回收站里的条目对**所有**活查询不可见（否则"删了还能打开"）。
         * 唯一能看见它的是回收站自己的扫描入口（stfs_meta_dirview_next_raw）。 */
        /* 裁定 1：整树删除标记同属「活查询不可见」——一次标记即藏整棵子树。 */
        if (((get_u16(v->buf + off + 2u) &
              (STFS_META_DIRENT_FLAG_TOMB | STFS_META_DIRENT_FLAG_RECYCLE |
               STFS_META_DIRENT_FLAG_TREE)) == 0u) &&
            nlen != 0u) {
            /* D5：落盘 name_hash 仍是旧 ASCII-fold 口径（旧卷兼容）；非 ASCII 折叠可能让
             * 哈希不同却折叠相等（如 Ä/ä、K/k、Σ/ς）⇒ hash 不命中但任一侧含非 ASCII 字节时
             * 仍做折叠比较；纯 ASCII ↔ 纯 ASCII 在旧哈希不命中时不可能折叠相等，可安全跳过。 */
            const char *en = (const char *)(const void *)(v->buf + off + STFS_META_DIRENT_HEAD_BYTES);
            uint32_t cmp = (get_u32(v->buf + off + 4u) == want_hash) ? 1u : 0u;

            if (cmp == 0u && (want_nonascii != 0u ||
                              names_has_nonascii(en, (uint32_t)nlen) != 0u)) {
                cmp = 1u;
            }
            if (cmp != 0u) {
                stfs_meta_dirent_t e;
                if (stfs_meta_dirent_decode(v->buf + off, bytes, &e) != STFS_OK) {
                    STFS_RET_CORRUPT();
                }
                if (stfs_meta_name_fold_eq_n(e.name, (uint32_t)e.name_len,
                                              name, want_len) == 1u) {
                    if (out != NULL) {
                        *out = e;
                    }
                    if (out_off != NULL) {
                        *out_off = off;
                    }
                    return STFS_OK;
                }
            }
        }
        off += bytes;
    }
    return STFS_ERR_NOT_FOUND;
}

stfs_status_t stfs_meta_dirview_insert(stfs_meta_dirview_t *v, const stfs_meta_dirent_t *e)
{
    uint32_t need;
    uint32_t off = 0u;
    uint32_t reuse_off = 0u;
    uint32_t have_reuse = 0u;
    uint32_t written;
    uint32_t new_nonascii;

    if (v == NULL || v->buf == NULL || e == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (e->name_len == 0u || e->name_len > STFS_META_MAX_NAME_BYTES) {
        return STFS_ERR_NAME_INVALID;
    }
    if (stfs_meta_check_dirent_name(e->name, (uint32_t)e->name_len) != STFS_OK) {
        return STFS_ERR_NAME_INVALID;
    }
    need = stfs_meta_dirent_bytes((uint32_t)e->name_len);
    if (need == 0u) {
        return STFS_ERR_NAME_INVALID;
    }
    new_nonascii = names_has_nonascii(e->name, (uint32_t)e->name_len);
    /* 一遍扫描：查冲突 + 找可用墓碑槽（不重复走两遍）。
     * ★2026-12-14（**同名重建被永久挡死**；stfs_use 现场可复现）：
     *   可见性判据必须与 `stfs_meta_dirview_find` **同一口径** —— TOMB / RECYCLE / TREE
     *   三种条目对**所有活查询**都不可见（find 那侧 :291-293 早就这么写）。
     *   旧写法这里只跳 TOMB ⇒ 回收站条目（RECYCLE，名字按设计**保留**）永远占着名字：
     *     mkdir /d → create /d/f → rm /d/f(rc=0) → ls /d(0 条)
     *     → create /d/f = **-45 NAME_CONFLICT**，而 rm /d/f、stat /d/f = -40 NOT_FOUND。
     *   这正是驱动侧两个"功能 bug"的库侧根因：同名再建一律撞名（Windows 侧看到"已存在"），
     *   而枚举/Test-Path 说"不存在" ⇒ 看起来像"静默空操作"。
     * 复用规则**不跟着放宽**：只有 TOMB 槽可复用 —— RECYCLE / TREE 条目还带着名字、主体与
     *   属性槽（undelete / 整树删除都要靠它们），覆盖它就等于把回收站静默毁掉。
     * 契约早就写在同一包的 dir.c:2532-2534（dir_undelete 的"同名双活项防护"）：
     *   「删除只标 RECYCLE，活查询看不见它，**于是同名新项可以建出来**；此时按名字 undelete 会把
     *    旧项恢复成第二个同名活项」⇒ 它显式拒绝"活目录已有同名项"的恢复。本函数是那条契约的
     *   另一半：建的时候必须真的能建出来。两边都按 TOMB|RECYCLE|TREE 口径，才不会互相打脸。 */
    while (off < v->used) {
        uint16_t nlen = 0u;
        uint32_t bytes = dv_entry_bytes(v, off, &nlen);
        if (bytes == 0u || off + bytes > v->used) {
            STFS_RET_CORRUPT();
        }
        if (nlen == 0u) {
            if (have_reuse == 0u && bytes == need) {   /* 空槽：等尺寸可复用 */
                reuse_off = off;
                have_reuse = 1u;
            }
        } else {
            uint16_t fl = get_u16(v->buf + off + 2u);

            if ((fl & (uint16_t)(STFS_META_DIRENT_FLAG_TOMB |
                                 STFS_META_DIRENT_FLAG_RECYCLE |
                                 STFS_META_DIRENT_FLAG_TREE)) == 0u) {
                /* D5：同 dirview_find——含非 ASCII 时哈希不同也可能折叠同名（旧卷 hash 口径）。 */
                const char *en = (const char *)(const void *)(v->buf + off + STFS_META_DIRENT_HEAD_BYTES);
                uint32_t cmp = (get_u32(v->buf + off + 4u) == e->name_hash) ? 1u : 0u;

                if (cmp == 0u && (new_nonascii != 0u ||
                                  names_has_nonascii(en, (uint32_t)nlen) != 0u)) {
                    cmp = 1u;
                }
                if (cmp != 0u) {
                    stfs_meta_dirent_t cur;
                    if (stfs_meta_dirent_decode(v->buf + off, bytes, &cur) != STFS_OK) {
                        STFS_RET_CORRUPT();
                    }
                    if (stfs_meta_name_fold_eq_n(cur.name, (uint32_t)cur.name_len,
                                                  e->name, (uint32_t)e->name_len) == 1u) {
                        return STFS_ERR_NAME_CONFLICT;   /* 折叠同名 ⇒ 冲突 */
                    }
                }
            } else if ((fl & (uint16_t)STFS_META_DIRENT_FLAG_TOMB) != 0u &&
                       have_reuse == 0u && bytes == need) {
                reuse_off = off;                        /* 只复用**等尺寸**墓碑槽，避免留下缝隙 */
                have_reuse = 1u;
            }
        }
        off += bytes;
    }
    if (have_reuse == 1u) {
        written = stfs_meta_dirent_encode(v->buf + reuse_off, v->cap - reuse_off, e);
        return (written == 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
    }
    if (v->used + need > v->cap) {
        return STFS_ERR_NO_SPACE;                /* 容量不足：明确失败，不退化 */
    }
    written = stfs_meta_dirent_encode(v->buf + v->used, v->cap - v->used, e);
    if (written == 0u) {
        STFS_RET_CORRUPT();
    }
    v->used += written;
    return STFS_OK;
}

stfs_status_t stfs_meta_dirview_tombstone(stfs_meta_dirview_t *v, const char *name)
{
    stfs_meta_dirent_t e;
    stfs_status_t rc;
    uint32_t off = 0u;
    uint32_t written;

    if (v == NULL || name == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_meta_dirview_find(v, name, &e, &off);
    if (rc != STFS_OK) {
        return rc;
    }
    /* 尺寸**不变**：保留 name_len（= 槽位尺寸），只打标志 + 清名字字节 + 清对象引用。
     * 若把 name_len 改小，条目序列会错位（本轮实测：后续扫描一律 CORRUPT）。 */
    e.flags = (uint16_t)(e.flags | STFS_META_DIRENT_FLAG_TOMB);
    e.object_cluster = 0u;
    e.attrs_slot = 0u;
    /* 名字字节就在 v->buf 里（decode 是借用指针）：原地清零，再按原 name_len 重编码 */
    memset(v->buf + off + STFS_META_DIRENT_HEAD_BYTES, 0, (size_t)e.name_len);
    written = stfs_meta_dirent_encode(v->buf + off, v->cap - off, &e);
    return (written == 0u) ? STFS_CORRUPT_CODE() : STFS_OK;
}

uint32_t stfs_meta_dirview_tomb_count(const stfs_meta_dirview_t *v)
{
    uint32_t off = 0u;
    uint32_t n = 0u;

    if (v == NULL || v->buf == NULL) {
        return 0u;
    }
    while (off < v->used) {
        uint16_t nlen = 0u;
        uint32_t bytes = dv_entry_bytes(v, off, &nlen);
        if (bytes == 0u || off + bytes > v->used) {
            return n;                            /* 破坏即停（不计半成品） */
        }
        if ((get_u16(v->buf + off + 2u) & STFS_META_DIRENT_FLAG_TOMB) != 0u) {
            n++;
        }
        off += bytes;
    }
    return n;
}

stfs_status_t stfs_meta_dirview_next(const stfs_meta_dirview_t *v, uint32_t *cursor,
                                     stfs_meta_dirent_t *out)
{
    uint32_t off;

    if (v == NULL || v->buf == NULL || cursor == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    off = *cursor;
    while (off < v->used) {
        uint16_t nlen = 0u;
        uint32_t bytes = dv_entry_bytes(v, off, &nlen);
        if (bytes == 0u || off + bytes > v->used) {
            STFS_RET_CORRUPT();
        }
        off += bytes;
        if (nlen != 0u &&
            (get_u16(v->buf + off - bytes + 2u) &
             (STFS_META_DIRENT_FLAG_TOMB | STFS_META_DIRENT_FLAG_RECYCLE |
              STFS_META_DIRENT_FLAG_TREE)) == 0u) {
            if (stfs_meta_dirent_decode(v->buf + off - bytes, bytes, out) != STFS_OK) {
                STFS_RET_CORRUPT();
            }
            *cursor = off;
            return STFS_OK;
        }
    }
    *cursor = off;
    return STFS_ERR_NOT_FOUND;
}

/**
 * B4-②：游标遍历**含回收站条目**（只跳过真正的空洞 TOMB）。
 *
 * 为什么不给 next 加一个参数：活查询的"看不见"是**安全属性**（删掉的条目绝不能被
 * open/stat/ls 撞见）；把它做成默认行为、回收站另开一条显式入口，才不会有人
 * "顺手"多传一个 true 就把安全属性关掉。
 * out_off 回填条目在视图里的偏移（原地改写用）。
 */
stfs_status_t stfs_meta_dirview_next_raw(const stfs_meta_dirview_t *v, uint32_t *cursor,
                                         stfs_meta_dirent_t *out, uint32_t *out_off)
{
    uint32_t off;

    if (v == NULL || v->buf == NULL || cursor == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    off = *cursor;
    while (off < v->used) {
        uint16_t nlen = 0u;
        uint32_t bytes = dv_entry_bytes(v, off, &nlen);

        if (bytes == 0u || off + bytes > v->used) {
            STFS_RET_CORRUPT();
        }
        if (nlen != 0u &&
            (get_u16(v->buf + off + 2u) & STFS_META_DIRENT_FLAG_TOMB) == 0u) {
            if (stfs_meta_dirent_decode(v->buf + off, bytes, out) != STFS_OK) {
                STFS_RET_CORRUPT();
            }
            if (out_off != NULL) {
                *out_off = off;
            }
            *cursor = off + bytes;
            return STFS_OK;
        }
        off += bytes;
    }
    *cursor = off;
    return STFS_ERR_NOT_FOUND;
}
