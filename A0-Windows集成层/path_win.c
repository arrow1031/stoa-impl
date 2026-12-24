/*
 * path_win.c —— 包 A0（Windows 集成层）· 批 A0-A：Windows 保留设备名拦截
 * ============================================================================
 * 对应 AC：AC-A0.5（保留设备名，**含带扩展名形式**，被拦截且不传给核心）。
 *
 * 为什么在适配层拦：核心面向多平台，不应内置 Windows 特有规则；但保留名清单在
 * `10-公共约定` §8 已列为强制项 ⇒ **两处都要有**（适配层拦给 Windows 用，核心也拦
 * 以防经 IPC 绕过）。本批只做适配层这一份。
 *
 * 本批**不做**分隔符转换与 WTF-8 转换（那是后续批次：AC-A0.6 的编解码半 + 分隔符替换），
 * 不"顺手加功能"。
 */

#include "stfs_winmap.h"
#include "meta.h"   /* 40 的公开面：名字闸门的**唯一**实现（保留名/禁用字符只有一张表） */

/*
 * ★ 件187 第二笔（2026-12-16）：保留设备名清单**不在本包**了。
 *
 * 为什么删掉本包那张表：清单只能有一份（「保留设备名/非法字符只有一张表」），权威在
 *   40 的 `ledger.c`（`k_np_reserved` + `k_np_illegal`，经 `meta.h` 的
 *   `stfs_meta_check_name_ex` 对外）。**两张表已经漂过一次**：本包原来那份 22 条里
 *   少了 `$MFT`（NTFS 元数据名），于是同一个名字在适配层与核心给出两种结论。
 *
 * 本包保留的是**Windows 侧预处理**，那是路径/名字语法，属适配层：
 *   ① 路径 → 叶名（`/` 与 `\` 都算分隔符，取最后一段）；
 *   ② 去叶名结尾的空格与点（Windows 解析时会静默吃掉它们 ⇒ 不处理等于留绕过口）。
 * 预处理完**只问库**「这个名字的规则原因是什么」，本包不再持有任何名字清单。
 */

/* 本函数只回答**保留设备名**这一件事（AC-A0.5）。清单最长 6 B（`$MFT` / `COM1`），
 * 故基名 > 31 B 时不可能命中 ⇒ 早退；栈缓冲因此定死 32 B（内核侧也安全）。 */
#define STFS_WIN_RESERVED_BASE_MAX 32u

uint32_t stfs_win_is_reserved_name(const char *name)
{
    const char *p;
    const char *base;
    uint32_t n;
    uint32_t i;
    char leaf[STFS_WIN_RESERVED_BASE_MAX];
    stfs_meta_name_reason_t why = STFS_META_NAME_OK;

    if (name == NULL) {
        return 0u;
    }

    /* 1) 取最后一个路径分隔符之后的文件名部分（`/` 与 `\` 都算）。 */
    base = name;
    for (p = name; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }

    /* 2) 去掉结尾的空格与点（Windows 解析时会去掉它们 ⇒ 不处理等于留绕过口）。 */
    n = 0u;
    while (base[n] != '\0') {
        n++;
    }
    while (n > 0u) {
        char c = base[n - 1u];
        if (c == ' ' || c == '.') {
            n--;
        } else {
            break;
        }
    }
    if (n == 0u || n >= STFS_WIN_RESERVED_BASE_MAX) {
        return 0u;
    }

    /* 3) 交给库判（库要 NUL 结尾 ⇒ 拷进定长缓冲；此时 n < 32，越界不可能）。 */
    for (i = 0u; i < n; i++) {
        leaf[i] = base[i];
    }
    leaf[n] = '\0';
    /* 只认「保留设备名」这一个原因：非法字符（`a*b`）等其它拒绝**不算**保留名，
     * 本函数契约（AC-A0.5）不越界去管别的规则。 */
    if (stfs_meta_check_name_ex(leaf, (uint32_t)sizeof(leaf), NULL, &why) != STFS_OK &&
        why == STFS_META_NAME_RESERVED_DEVICE) {
        return 1u;
    }
    return 0u;
}

/* ================================================================== */
/* 批 A0-B：WTF-8 编解码（AC-A0.6 的**编解码半**）                     */
/* ================================================================== */

/** 单个码点的 WTF-8 字节数（按码点值算，与是否来自代理对无关）。 */
static uint32_t wtf8_len_of(uint32_t cp)
{
    if (cp < 0x80u)    { return 1u; }
    if (cp < 0x800u)   { return 2u; }
    if (cp < 0x10000u) { return 3u; }   /* 含未配对代理码位 0xD800~0xDFFF */
    return 4u;
}

/** 把一个 UTF-16 单元序列解成码点流：返回下一码点，并推进 `*i`。 */
static uint32_t wtf8_next_cp(const uint16_t *units, uint32_t count, uint32_t *i)
{
    uint32_t cp = (uint32_t)units[*i];

    /* 配对的代理对 ⇒ 合成一个码点（占两个单元）。 */
    if (cp >= 0xD800u && cp <= 0xDBFFu && (*i + 1u) < count &&
        units[*i + 1u] >= 0xDC00u && units[*i + 1u] <= 0xDFFFu) {
        uint32_t hi = cp - 0xD800u;
        uint32_t lo = (uint32_t)units[*i + 1u] - 0xDC00u;
        *i += 2u;
        return 0x10000u + (hi << 10) + lo;
    }

    /* 未配对代理码位 / 普通 BMP：**原样**作为一个码点（WTF-8 的全部意义）。 */
    *i += 1u;
    return cp;
}

stfs_status_t stfs_win_utf16_to_wtf8(const uint16_t *units, uint32_t count,
                                     char *out, uint32_t out_cap, uint32_t *out_len)
{
    uint32_t i;
    uint32_t need = 0u;

    if (out_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (units == NULL && count != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out == NULL && out_cap != 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 第一遍：**先算总长度**（这样缓冲区不足时不会留下半截输出）。 */
    for (i = 0u; i < count; ) {
        need += wtf8_len_of(wtf8_next_cp(units, count, &i));
    }
    if (need > out_cap) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /* 第二遍：编码。 */
    i = 0u;
    need = 0u;
    while (i < count) {
        uint32_t cp = wtf8_next_cp(units, count, &i);
        if (cp < 0x80u) {
            out[need++] = (char)cp;
        } else if (cp < 0x800u) {
            out[need++] = (char)(0xC0u | (cp >> 6));
            out[need++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            out[need++] = (char)(0xE0u | (cp >> 12));
            out[need++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[need++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            out[need++] = (char)(0xF0u | (cp >> 18));
            out[need++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            out[need++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[need++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    *out_len = need;
    return STFS_OK;
}

/** 从 WTF-8 里解一个码点：成功推进 `*pos`；非法**不前进**。 */
static stfs_status_t wtf8_decode_one(const char *in, uint32_t len, uint32_t *pos,
                                     uint32_t *out_cp)
{
    uint32_t i = *pos;
    uint32_t b0;
    uint32_t cp;
    uint32_t extra;
    uint32_t k;

    if (i >= len) {
        return STFS_ERR_INVALID_ARG;
    }
    b0 = (uint32_t)(uint8_t)in[i];

    if (b0 < 0x80u) {
        *out_cp = b0;
        *pos = i + 1u;
        return STFS_OK;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {        /* 0xC0/0xC1 = 过长编码，直接非法 */
        cp = b0 & 0x1Fu; extra = 1u;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        cp = b0 & 0x0Fu; extra = 2u;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) { /* 0xF5+ 超出 U+10FFFF */
        cp = b0 & 0x07u; extra = 3u;
    } else {
        return STFS_ERR_INVALID_ARG;
    }
    if (i + extra >= len) {
        return STFS_ERR_INVALID_ARG;         /* 截断 */
    }
    for (k = 1u; k <= extra; k++) {
        uint32_t bx = (uint32_t)(uint8_t)in[i + k];
        if ((bx & 0xC0u) != 0x80u) {
            return STFS_ERR_INVALID_ARG;     /* 续字节格式非法 */
        }
        cp = (cp << 6) | (bx & 0x3Fu);
    }
    /* 拒绝过长编码（同一码点必须用最短形式）。 */
    if (extra == 1u && cp < 0x80u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (extra == 2u && cp < 0x800u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (extra == 3u && (cp < 0x10000u || cp > 0x10FFFFu)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_cp = cp;
    *pos = i + extra + 1u;
    return STFS_OK;
}

stfs_status_t stfs_win_wtf8_to_utf16(const char *in, uint32_t in_len,
                                     uint16_t *out, uint32_t out_cap_units,
                                     uint32_t *out_count)
{
    uint32_t i;
    uint32_t n = 0u;

    if (out_count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (in == NULL && in_len != 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (out == NULL && out_cap_units != 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 第一遍：校验并算单元数（不写 out ⇒ 失败时不留半截）。 */
    i = 0u;
    while (i < in_len) {
        uint32_t cp = 0u;
        stfs_status_t rc = wtf8_decode_one(in, in_len, &i, &cp);
        if (rc != STFS_OK) {
            return rc;
        }
        n += (cp > 0xFFFFu) ? 2u : 1u;
    }
    if (n > out_cap_units) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /* 第二遍：还原（未配对代理码位 ⇒ 原样写回**单个**单元）。 */
    i = 0u;
    n = 0u;
    while (i < in_len) {
        uint32_t cp = 0u;
        stfs_status_t rc = wtf8_decode_one(in, in_len, &i, &cp);
        if (rc != STFS_OK) {
            return rc;   /* 第一遍已校验过；这里只是防御，不产生 UB */
        }
        if (cp > 0xFFFFu) {
            uint32_t v = cp - 0x10000u;
            out[n++] = (uint16_t)(0xD800u + (v >> 10));
            out[n++] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        } else {
            out[n++] = (uint16_t)cp;
        }
    }
    *out_count = n;
    return STFS_OK;
}

stfs_status_t stfs_win_path_to_stfs(const char *win_path, char *out,
                                    uint32_t out_cap, uint32_t *out_len)
{
    uint32_t i;
    uint32_t n = 0u;

    if (win_path == NULL || out == NULL || out_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; win_path[i] != '\0'; i++) {
        n++;
    }
    if (out_cap < n + 1u) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    for (i = 0u; i < n; i++) {
        char c = win_path[i];
        /* **只换分隔符**：`..` 与 `.` 一律原样保留（§关键设计点 6）。 */
        out[i] = (c == '\\') ? '/' : c;
    }
    out[n] = '\0';
    *out_len = n;
    return STFS_OK;
}

/*
 * 就地版：与 `stfs_win_path_to_stfs` **同语义**（只换分隔符、`..` 原样保留），
 * 但不需要第二个缓冲 —— 内核侧（windows-driver/stfs_win.c）的路径缓冲本来就是
 * 自有可写池块，拷一遍只会多一次失败点。
 *
 * 为什么是新增而不是改签名：CEMENT-FLOW 铁律 3「已导出的入口不改签名、不删」。
 * 判据（外部事实）：内核侧两处就地循环（CREATE 与 RENAME 各一处）改为调用本函数后，
 * stfs_win.c 里不再出现反斜杠字符比较（grep "== '\\\\'" 归零）。
 */
stfs_status_t stfs_win_path_to_stfs_inplace(char *path, uint32_t *out_len)
{
    uint32_t i;
    uint32_t n = 0u;

    if (path == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; path[i] != '\0'; i++) {
        if (path[i] == '\\') {
            path[i] = '/';
        }
        n++;
    }
    if (out_len != NULL) {
        *out_len = n;
    }
    return STFS_OK;
}

