/*
 * view.c — 包 40（元数据引擎）· B1.2 回收站视图映射：P1 Win 视图的字节格式编解码
 * ============================================================================
 * 归属：40 的视图映射层（纯格式，不碰盘/句柄/上下文）。驱动/05 只做视图目录呈现与
 *   把客户端 I/O 翻译成 40 的内部回收操作；$I 与 FILETIME 的字节口径只在这里实现一次。
 *
 * 本轮（2026-12-21，等 P0 实测）：
 *   · $I v1/v2 编解码 + UTF-8<->UTF-16LE + FILETIME<->Unix ns；
 *   · 口径依据公开取证（libyal/dtformats "Windows Recycle.Bin file formats"）：
 *       +0  u64 版本（1=Vista..8.1，2=Win10+）
 *       +8  u64 原文件大小
 *       +16 u64 删除时间 FILETIME（UTC，100ns since 1601-01-01）
 *       v1：+24 UTF-16LE 原路径 + NUL（变长；读侧容忍尾部填充零，兼容 544 B 固定样本）
 *       v2：+24 u32 字符数（UTF-16 码元数，**含**结尾 NUL）；+28 UTF-16LE 原路径 + NUL
 *   · P0 实测（tools/harness/p0_recycle_io/）回来后：若 Explorer 写入的 v2 字符数/路径
 *     形态与此不同，只改本文件这一处（encode/decode 的 count 口径）并补实测向量的测试。
 *   · 自由函数、零分配、无 libc（UEFI 同源编译）。
 */

#include "meta_internal.h"

#define V_FT_EPOCH_U64 UINT64_C(116444736000000000)   /* 1601-01-01 -> 1970-01-01（100ns 单位） */
#define V_I64_MAX ((int64_t)UINT64_C(0x7FFFFFFFFFFFFFFF))
#define V_I64_MIN (-V_I64_MAX - 1)

static void v_put_u16le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void v_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void v_put_u64le(uint8_t *p, uint64_t v)
{
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
    }
}

static uint32_t v_get_u16le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t v_get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t v_get_u64le(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        v |= ((uint64_t)p[i]) << (i * 8u);
    }
    return v;
}

/*
 * 严格 UTF-8 解码一个码点（拒过长编码/代理码点/>U+10FFFF/截断/坏续字节）。
 * 返回 1 = 成功（推进 *pi、写 *out_cp）；0 = 非法。
 */
static uint32_t v_utf8_next(const uint8_t *s, uint32_t len, uint32_t *pi, uint32_t *out_cp)
{
    uint32_t i = *pi;
    uint32_t c, need, cp, k, b;

    if (i >= len) {
        return 0u;
    }
    c = s[i];
    if (c < 0x80u) {
        *out_cp = c;
        *pi = i + 1u;
        return 1u;
    }
    if (c >= 0xC2u && c <= 0xDFu) {
        need = 1u;
        cp = c & 0x1Fu;
    } else if (c >= 0xE0u && c <= 0xEFu) {
        need = 2u;
        cp = c & 0x0Fu;
    } else if (c >= 0xF0u && c <= 0xF4u) {
        need = 3u;
        cp = c & 0x07u;
    } else {
        return 0u;
    }
    if (len - i <= need) {
        return 0u;
    }
    for (k = 1u; k <= need; k++) {
        b = s[i + k];
        if ((b & 0xC0u) != 0x80u) {
            return 0u;
        }
        cp = (cp << 6) | (b & 0x3Fu);
    }
    if (cp > 0x10FFFFu) {
        return 0u;
    }
    if (cp < 0x80u && need != 0u) {
        return 0u;
    }
    if (cp < 0x800u && need > 1u) {
        return 0u;
    }
    if (cp < 0x10000u && need > 2u) {
        return 0u;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        return 0u;
    }
    *out_cp = cp;
    *pi = i + need + 1u;
    return 1u;
}

/* 统计 UTF-16 码元数（含代理对拆 2）并验证整串合法；失败返回 0。 */
static uint32_t v_utf8_units(const uint8_t *s, uint32_t len, uint32_t *out_units)
{
    uint32_t i = 0u;
    uint32_t units = 0u;

    while (i < len) {
        uint32_t cp = 0u;

        if (v_utf8_next(s, len, &i, &cp) == 0u) {
            return 0u;
        }
        units += (cp > 0xFFFFu) ? 2u : 1u;
        if (units > 0x3FFFFFFFu) {
            return 0u;
        }
    }
    *out_units = units;
    return 1u;
}

/* 把 UTF-8 写成 UTF-16LE（不含结尾 NUL）；调用前已验证。返回写入字节数。 */
static uint32_t v_utf8_to_units(const uint8_t *s, uint32_t len, uint8_t *out)
{
    uint32_t i = 0u;
    uint32_t off = 0u;

    while (i < len) {
        uint32_t cp = 0u;

        if (v_utf8_next(s, len, &i, &cp) == 0u) {
            break;
        }
        if (cp > 0xFFFFu) {
            uint32_t t = cp - 0x10000u;

            v_put_u16le(out + off, 0xD800u + (t >> 10));
            off += 2u;
            v_put_u16le(out + off, 0xDC00u + (t & 0x3FFu));
            off += 2u;
        } else {
            v_put_u16le(out + off, cp);
            off += 2u;
        }
    }
    return off;
}

/* 计算 UTF-16LE 序列转 UTF-8 的字节数并校验（含孤立代理/内嵌 NUL 检查）；非法返回 0。 */
static uint64_t v_utf16_utf8_need(const uint8_t *p, uint32_t units)
{
    uint32_t i = 0u;
    uint64_t bytes = 0u;

    while (i < units) {
        uint32_t u = v_get_u16le(p + (uint64_t)i * 2u);
        uint32_t cp;

        if (u >= 0xD800u && u <= 0xDBFFu) {
            uint32_t lo;

            if (i + 1u >= units) {
                return 0u;
            }
            lo = v_get_u16le(p + ((uint64_t)i + 1u) * 2u);
            if (lo < 0xDC00u || lo > 0xDFFFu) {
                return 0u;
            }
            cp = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
            i += 2u;
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return 0u;
        } else {
            cp = u;
            i += 1u;
        }
        if (cp == 0u) {
            return 0u;
        }
        bytes += (cp < 0x80u) ? 1u : ((cp < 0x800u) ? 2u : ((cp < 0x10000u) ? 3u : 4u));
        if (bytes > (uint64_t)UINT32_C(0xFFFFFFFE)) {
            return 0u;
        }
    }
    return bytes;
}

/* 把 UTF-16LE（不含 NUL、已校验）写成 UTF-8；调用方保证 out 容量足够。 */
static uint32_t v_utf16_to_utf8(const uint8_t *p, uint32_t units, uint8_t *out)
{
    uint32_t i = 0u;
    uint32_t off = 0u;

    while (i < units) {
        uint32_t u = v_get_u16le(p + (uint64_t)i * 2u);
        uint32_t cp;

        if (u >= 0xD800u && u <= 0xDBFFu) {
            uint32_t lo = v_get_u16le(p + ((uint64_t)i + 1u) * 2u);

            cp = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
            i += 2u;
        } else {
            cp = u;
            i += 1u;
        }
        if (cp < 0x80u) {
            out[off++] = (uint8_t)cp;
        } else if (cp < 0x800u) {
            out[off++] = (uint8_t)(0xC0u | (cp >> 6));
            out[off++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            out[off++] = (uint8_t)(0xE0u | (cp >> 12));
            out[off++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            out[off++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        } else {
            out[off++] = (uint8_t)(0xF0u | (cp >> 18));
            out[off++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            out[off++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            out[off++] = (uint8_t)(0x80u | (cp & 0x3Fu));
        }
    }
    return off;
}

uint64_t stfs_meta_view_filetime_from_unix_ns(int64_t unix_ns)
{
    if (unix_ns >= 0) {
        return V_FT_EPOCH_U64 + ((uint64_t)unix_ns / UINT64_C(100));
    } else {
        uint64_t abs_ns = (uint64_t)(-(unix_ns + 1)) + 1u;
        uint64_t ticks = (abs_ns + UINT64_C(99)) / UINT64_C(100);   /* 向下取整到 100ns */

        return (ticks >= V_FT_EPOCH_U64) ? 0u : (V_FT_EPOCH_U64 - ticks);
    }
}

int64_t stfs_meta_view_unix_ns_from_filetime(uint64_t filetime)
{
    if (filetime >= V_FT_EPOCH_U64) {
        uint64_t d = filetime - V_FT_EPOCH_U64;

        if (d > (uint64_t)V_I64_MAX / UINT64_C(100)) {
            return V_I64_MAX;
        }
        return (int64_t)(d * UINT64_C(100));
    } else {
        uint64_t d = V_FT_EPOCH_U64 - filetime;

        if (d > (uint64_t)V_I64_MAX / UINT64_C(100)) {
            return V_I64_MIN;
        }
        return -(int64_t)(d * UINT64_C(100));
    }
}

stfs_status_t stfs_meta_view_ifile_encode(uint32_t version, uint64_t original_size,
                                          uint64_t deleted_filetime,
                                          const char *original_path_utf8,
                                          uint8_t *out, uint32_t cap, uint32_t *out_len)
{
    uint32_t plen = 0u;
    uint32_t units = 0u;
    uint32_t off;
    uint64_t need;

    if (original_path_utf8 == NULL || out_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (version != STFS_META_VIEW_IFILE_VERSION_1 &&
        version != STFS_META_VIEW_IFILE_VERSION_2) {
        return STFS_ERR_INVALID_ARG;
    }
    while (original_path_utf8[plen] != '\0') {
        if (plen >= UINT32_C(0xFFFFFF00)) {
            return STFS_ERR_INVALID_ARG;
        }
        plen++;
    }
    if (plen == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v_utf8_units((const uint8_t *)original_path_utf8, plen, &units) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    need = (uint64_t)((version == STFS_META_VIEW_IFILE_VERSION_2)
                          ? STFS_META_VIEW_IFILE_V2_HEADER_BYTES
                          : STFS_META_VIEW_IFILE_HEADER_BYTES) +
           ((uint64_t)units + 1u) * 2u;
    if (need > (uint64_t)UINT32_C(0xFFFFFFFF)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_len = (uint32_t)need;
    if (out == NULL || cap < (uint32_t)need) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    v_put_u64le(out, (uint64_t)version);
    v_put_u64le(out + 8, original_size);
    v_put_u64le(out + 16, deleted_filetime);
    if (version == STFS_META_VIEW_IFILE_VERSION_2) {
        v_put_u32le(out + 24, units + 1u);   /* 含结尾 NUL */
        off = 28u;
    } else {
        off = 24u;
    }
    off += v_utf8_to_units((const uint8_t *)original_path_utf8, plen, out + off);
    v_put_u16le(out + off, 0u);
    return STFS_OK;
}

stfs_status_t stfs_meta_view_ifile_decode(const uint8_t *buf, uint32_t len,
                                          stfs_meta_view_ifile_info_t *out_info,
                                          char *path_utf8, uint32_t path_cap,
                                          uint32_t *path_len)
{
    uint32_t version;
    uint64_t original_size;
    uint64_t deleted_filetime;
    uint32_t units = 0u;
    uint32_t path_units = 0u;
    uint64_t need;
    const uint8_t *pu;

    if (buf == NULL || out_info == NULL || path_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (len < STFS_META_VIEW_IFILE_HEADER_BYTES) {
        return STFS_ERR_CORRUPT;
    }
    version = (uint32_t)v_get_u64le(buf);
    if (version != STFS_META_VIEW_IFILE_VERSION_1 &&
        version != STFS_META_VIEW_IFILE_VERSION_2) {
        return STFS_ERR_CORRUPT;
    }
    original_size = v_get_u64le(buf + 8);
    deleted_filetime = v_get_u64le(buf + 16);
    if (version == STFS_META_VIEW_IFILE_VERSION_2) {
        uint32_t count;
        uint32_t i;

        if (len < STFS_META_VIEW_IFILE_V2_HEADER_BYTES) {
            return STFS_ERR_CORRUPT;
        }
        count = v_get_u32le(buf + 24);
        if (count == 0u || count > (len - 28u) / 2u) {
            return STFS_ERR_CORRUPT;
        }
        pu = buf + 28;
        for (i = 0u; i < count; i++) {
            uint32_t u = v_get_u16le(pu + (uint32_t)(i * 2u));

            if (i + 1u == count) {
                if (u != 0u) {
                    return STFS_ERR_CORRUPT;
                }
            } else if (u == 0u) {
                return STFS_ERR_CORRUPT;
            }
        }
        units = count - 1u;
        path_units = count;
    } else {
        uint32_t avail;
        uint32_t i;
        uint32_t found = 0u;

        if (((len - 24u) & 1u) != 0u) {
            return STFS_ERR_CORRUPT;
        }
        pu = buf + 24;
        avail = (len - 24u) / 2u;
        for (i = 0u; i < avail; i++) {
            if (v_get_u16le(pu + (uint32_t)(i * 2u)) == 0u) {
                found = 1u;
                break;
            }
            units++;
        }
        if (found == 0u) {
            return STFS_ERR_CORRUPT;
        }
        path_units = units + 1u;
    }
    if (units == 0u) {
        return STFS_ERR_CORRUPT;
    }
    need = v_utf16_utf8_need(pu, units);
    if (need == 0u) {
        return STFS_ERR_CORRUPT;
    }
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->version = version;
    out_info->original_size = original_size;
    out_info->deleted_filetime = deleted_filetime;
    out_info->path_units = path_units;
    out_info->flags = 0u;
    *path_len = (uint32_t)need + 1u;
    if (path_utf8 == NULL || path_cap < (uint32_t)need + 1u) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    (void)v_utf16_to_utf8(pu, units, (uint8_t *)path_utf8);
    path_utf8[need] = '\0';
    return STFS_OK;
}

/* ==========================================================================
 * P2：Linux XDG Trash 的 .trashinfo 编解码（纯格式）
 * ==========================================================================
 * freedesktop Trash Specification 1.0（2014-01-02）：
 *   - 首行 MUST [Trash Info]；Path= 为 URL 转义字节（RFC 2396 第 2 节），$topdir 下
 *     SHOULD 相对 $topdir；DeletionDate= 为本地时间 YYYY-MM-DDThh:mm:ss（RFC 3339 形状；
 *     规范示例误写成 YYYYMMDDThh:mm:ss ⇒ 解码两种都收，编码只写带连字符标准形）。
 *   - 其它行忽略；重复键取第一次出现。
 *   - 本层不判断时区/夏令时（调用方给本地时间字段）；UTF-8 必须合法（40 名字域是 UTF-8）。
 */

static void v_put_digits2(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)('0' + (v / 10u) % 10u);
    p[1] = (uint8_t)('0' + v % 10u);
}

static uint32_t v_uri_unreserved(uint8_t c)
{
    return ((c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
            (c >= (uint8_t)'a' && c <= (uint8_t)'z') ||
            (c >= (uint8_t)'0' && c <= (uint8_t)'9') ||
            c == (uint8_t)'-' || c == (uint8_t)'_' || c == (uint8_t)'.' ||
            c == (uint8_t)'~' || c == (uint8_t)'/') ? 1u : 0u;
}

static uint32_t v_hexval(uint8_t c)
{
    if (c >= (uint8_t)'0' && c <= (uint8_t)'9') {
        return (uint32_t)(c - (uint8_t)'0');
    }
    if (c >= (uint8_t)'A' && c <= (uint8_t)'F') {
        return (uint32_t)(c - (uint8_t)'A') + 10u;
    }
    if (c >= (uint8_t)'a' && c <= (uint8_t)'f') {
        return (uint32_t)(c - (uint8_t)'a') + 10u;
    }
    return 16u;
}

static uint32_t v_digits_u32(const uint8_t *s, uint32_t n, uint32_t *out)
{
    uint32_t v = 0u;
    uint32_t i;

    for (i = 0u; i < n; i++) {
        if (s[i] < (uint8_t)'0' || s[i] > (uint8_t)'9') {
            return 0u;
        }
        v = v * 10u + (uint32_t)(s[i] - (uint8_t)'0');
    }
    *out = v;
    return 1u;
}

static uint32_t v_days_in_month(uint32_t y, uint32_t m)
{
    static const uint8_t d[12] = { 31u, 28u, 31u, 30u, 31u, 30u,
                                   31u, 31u, 30u, 31u, 30u, 31u };

    if (m < 1u || m > 12u) {
        return 0u;
    }
    if (m == 2u && ((y % 4u == 0u && y % 100u != 0u) || y % 400u == 0u)) {
        return 29u;
    }
    return d[m - 1u];
}

static uint32_t v_parse_time(const uint8_t *s, uint32_t n, stfs_meta_view_local_time_t *out)
{
    uint32_t y = 0u, mo = 0u, d = 0u, h = 0u, mi = 0u, se = 0u;
    uint32_t ok;

    if (n == 19u) {
        if (s[4] != (uint8_t)'-' || s[7] != (uint8_t)'-' || s[10] != (uint8_t)'T' ||
            s[13] != (uint8_t)':' || s[16] != (uint8_t)':') {
            return 0u;
        }
        ok = v_digits_u32(s, 4u, &y) & v_digits_u32(s + 5u, 2u, &mo) &
             v_digits_u32(s + 8u, 2u, &d) & v_digits_u32(s + 11u, 2u, &h) &
             v_digits_u32(s + 14u, 2u, &mi) & v_digits_u32(s + 17u, 2u, &se);
    } else if (n == 17u) {
        if (s[8] != (uint8_t)'T' || s[11] != (uint8_t)':' || s[14] != (uint8_t)':') {
            return 0u;
        }
        ok = v_digits_u32(s, 4u, &y) & v_digits_u32(s + 4u, 2u, &mo) &
             v_digits_u32(s + 6u, 2u, &d) & v_digits_u32(s + 9u, 2u, &h) &
             v_digits_u32(s + 12u, 2u, &mi) & v_digits_u32(s + 15u, 2u, &se);
    } else {
        return 0u;
    }
    if (ok == 0u) {
        return 0u;
    }
    if (y < 1970u || y > 9999u || mo < 1u || mo > 12u ||
        d < 1u || d > v_days_in_month(y, mo) ||
        h > 23u || mi > 59u || se > 59u) {
        return 0u;
    }
    out->year = (uint16_t)y;
    out->month = (uint8_t)mo;
    out->day = (uint8_t)d;
    out->hour = (uint8_t)h;
    out->minute = (uint8_t)mi;
    out->second = (uint8_t)se;
    return 1u;
}

static uint32_t v_time_valid(const stfs_meta_view_local_time_t *t)
{
    if (t->year < 1970u || t->year > 9999u || t->month < 1u || t->month > 12u) {
        return 0u;
    }
    if (t->day < 1u || t->day > v_days_in_month((uint32_t)t->year, (uint32_t)t->month) ||
        t->hour > 23u || t->minute > 59u || t->second > 59u) {
        return 0u;
    }
    return 1u;
}

/* 流式 UTF-8 校验器（避免为校验再分配/暂存整份解码结果）。 */
typedef struct v_utf8_state {
    uint32_t need;
    uint32_t cp;
    uint32_t min;
} v_utf8_state_t;

static uint32_t v_utf8_feed(v_utf8_state_t *st, uint8_t b)
{
    if (st->need == 0u) {
        if (b < 0x80u) {
            return 1u;
        } else if (b >= 0xC2u && b <= 0xDFu) {
            st->need = 1u;
            st->cp = (uint32_t)(b & 0x1Fu);
            st->min = 0x80u;
        } else if (b >= 0xE0u && b <= 0xEFu) {
            st->need = 2u;
            st->cp = (uint32_t)(b & 0x0Fu);
            st->min = 0x800u;
        } else if (b >= 0xF0u && b <= 0xF4u) {
            st->need = 3u;
            st->cp = (uint32_t)(b & 0x07u);
            st->min = 0x10000u;
        } else {
            return 0u;
        }
        return 1u;
    }
    if ((b & 0xC0u) != 0x80u) {
        return 0u;
    }
    st->cp = (st->cp << 6) | (uint32_t)(b & 0x3Fu);
    st->need--;
    if (st->need == 0u) {
        if (st->cp < st->min || st->cp > 0x10FFFFu ||
            (st->cp >= 0xD800u && st->cp <= 0xDFFFu)) {
            return 0u;
        }
        st->cp = 0u;
        st->min = 0u;
    }
    return 1u;
}

/* 取一行（到 \n 或末尾）；*line_len 不含行尾 \r；返回下一行起点下标。 */
static uint32_t v_next_line(const uint8_t *buf, uint32_t len, uint32_t start,
                            uint32_t *line_len)
{
    uint32_t i = start;
    uint32_t end;

    while (i < len && buf[i] != (uint8_t)'\n') {
        i++;
    }
    end = i;
    if (end > start && buf[end - 1u] == (uint8_t)'\r') {
        end--;
    }
    *line_len = end - start;
    return (i < len) ? (i + 1u) : i;
}

static uint32_t v_mem_eq(const uint8_t *a, uint32_t alen, const char *lit)
{
    uint32_t i = 0u;

    for (i = 0u; i < alen && lit[i] != '\0'; i++) {
        if (a[i] != (uint8_t)lit[i]) {
            return 0u;
        }
    }
    return (i == alen && lit[i] == '\0') ? 1u : 0u;
}

stfs_status_t stfs_meta_view_trashinfo_encode(const char *path_utf8,
                                              const stfs_meta_view_local_time_t *deletion,
                                              uint8_t *out, uint32_t cap, uint32_t *out_len)
{
    static const char hdr[] = "[Trash Info]\nPath=";
    static const char dk[] = "DeletionDate=";
    static const uint8_t hex[16] = { (uint8_t)'0', (uint8_t)'1', (uint8_t)'2', (uint8_t)'3',
                                     (uint8_t)'4', (uint8_t)'5', (uint8_t)'6', (uint8_t)'7',
                                     (uint8_t)'8', (uint8_t)'9', (uint8_t)'A', (uint8_t)'B',
                                     (uint8_t)'C', (uint8_t)'D', (uint8_t)'E', (uint8_t)'F' };
    uint32_t plen = 0u, esc = 0u, units = 0u, i, off;
    uint64_t need;

    if (path_utf8 == NULL || deletion == NULL || out_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (v_time_valid(deletion) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    while (path_utf8[plen] != '\0') {
        if (plen >= UINT32_C(0xFFFFFF00)) {
            return STFS_ERR_INVALID_ARG;
        }
        plen++;
    }
    if (plen == 0u || v_utf8_units((const uint8_t *)path_utf8, plen, &units) == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    (void)units;
    for (i = 0u; i < plen; i++) {
        esc += (v_uri_unreserved((uint8_t)path_utf8[i]) != 0u) ? 1u : 3u;
    }
    need = (uint64_t)sizeof(hdr) - 1u + (uint64_t)esc + 1u + (uint64_t)sizeof(dk) - 1u +
           19u + 1u;
    if (need > (uint64_t)UINT32_C(0xFFFFFFFF)) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_len = (uint32_t)need;
    if (out == NULL || cap < (uint32_t)need) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    off = 0u;
    for (i = 0u; hdr[i] != '\0'; i++) {
        out[off++] = (uint8_t)hdr[i];
    }
    for (i = 0u; i < plen; i++) {
        uint8_t c = (uint8_t)path_utf8[i];

        if (v_uri_unreserved(c) != 0u) {
            out[off++] = c;
        } else {
            out[off++] = (uint8_t)'%';
            out[off++] = hex[(c >> 4) & 0x0Fu];
            out[off++] = hex[c & 0x0Fu];
        }
    }
    out[off++] = (uint8_t)'\n';
    for (i = 0u; dk[i] != '\0'; i++) {
        out[off++] = (uint8_t)dk[i];
    }
    v_put_digits2(out + off, ((uint32_t)deletion->year / 100u) % 100u);
    v_put_digits2(out + off + 2u, (uint32_t)deletion->year % 100u);
    off += 4u;
    out[off++] = (uint8_t)'-';
    v_put_digits2(out + off, deletion->month);
    off += 2u;
    out[off++] = (uint8_t)'-';
    v_put_digits2(out + off, deletion->day);
    off += 2u;
    out[off++] = (uint8_t)'T';
    v_put_digits2(out + off, deletion->hour);
    off += 2u;
    out[off++] = (uint8_t)':';
    v_put_digits2(out + off, deletion->minute);
    off += 2u;
    out[off++] = (uint8_t)':';
    v_put_digits2(out + off, deletion->second);
    off += 2u;
    out[off++] = (uint8_t)'\n';
    return STFS_OK;
}

stfs_status_t stfs_meta_view_trashinfo_decode(const uint8_t *buf, uint32_t len,
                                              stfs_meta_view_local_time_t *out_deletion,
                                              char *path_utf8, uint32_t path_cap,
                                              uint32_t *path_len)
{
    uint32_t pos, llen = 0u;
    uint32_t have_path = 0u, have_date = 0u;
    uint32_t pstart = 0u, plen = 0u, dstart = 0u, dlen = 0u;
    uint32_t i, need = 0u;
    stfs_meta_view_local_time_t tm;
    v_utf8_state_t ust;

    if (buf == NULL || out_deletion == NULL || path_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    pos = v_next_line(buf, len, 0u, &llen);
    if (v_mem_eq(buf, llen, "[Trash Info]") == 0u) {
        return STFS_ERR_CORRUPT;
    }
    while (pos < len) {
        uint32_t start = pos;

        pos = v_next_line(buf, len, pos, &llen);
        if (llen == 0u) {
            continue;
        }
        if (have_path == 0u && llen >= 5u && v_mem_eq(buf + start, 5u, "Path=") != 0u) {
            pstart = start + 5u;
            plen = llen - 5u;
            have_path = 1u;
        } else if (have_date == 0u && llen >= 13u &&
                   v_mem_eq(buf + start, 13u, "DeletionDate=") != 0u) {
            dstart = start + 13u;
            dlen = llen - 13u;
            have_date = 1u;
        }
    }
    if (have_path == 0u || have_date == 0u || plen == 0u) {
        return STFS_ERR_CORRUPT;
    }
    tm.struct_size = (uint32_t)sizeof(tm);
    tm.year = 0u;
    tm.month = 0u;
    tm.day = 0u;
    tm.hour = 0u;
    tm.minute = 0u;
    tm.second = 0u;
    tm.reserved0 = 0u;
    if (v_parse_time(buf + dstart, dlen, &tm) == 0u) {
        return STFS_ERR_CORRUPT;
    }
    ust.need = 0u;
    ust.cp = 0u;
    ust.min = 0u;
    for (i = 0u; i < plen; ) {
        uint32_t c = buf[pstart + i];
        uint32_t outb;

        if (c == (uint32_t)'%') {
            uint32_t hi, lo;

            if (i + 2u >= plen) {
                return STFS_ERR_CORRUPT;
            }
            hi = v_hexval(buf[pstart + i + 1u]);
            lo = v_hexval(buf[pstart + i + 2u]);
            if (hi > 15u || lo > 15u) {
                return STFS_ERR_CORRUPT;
            }
            outb = (hi << 4) | lo;
            i += 3u;
        } else {
            outb = c;
            i++;
        }
        if (outb == 0u || need >= UINT32_C(0xFFFFFFFE)) {
            return STFS_ERR_CORRUPT;
        }
        if (v_utf8_feed(&ust, (uint8_t)outb) == 0u) {
            return STFS_ERR_CORRUPT;
        }
        need++;
    }
    if (ust.need != 0u || need == 0u) {
        return STFS_ERR_CORRUPT;
    }
    out_deletion->struct_size = (uint32_t)sizeof(*out_deletion);
    out_deletion->year = tm.year;
    out_deletion->month = tm.month;
    out_deletion->day = tm.day;
    out_deletion->hour = tm.hour;
    out_deletion->minute = tm.minute;
    out_deletion->second = tm.second;
    out_deletion->reserved0 = 0u;
    *path_len = need + 1u;
    if (path_utf8 == NULL || path_cap < need + 1u) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    {
        uint32_t w = 0u;

        for (i = 0u; i < plen; ) {
            uint32_t c = buf[pstart + i];
            uint32_t outb;

            if (c == (uint32_t)'%') {
                outb = (v_hexval(buf[pstart + i + 1u]) << 4) |
                       v_hexval(buf[pstart + i + 2u]);
                i += 3u;
            } else {
                outb = c;
                i++;
            }
            path_utf8[w++] = (char)outb;
        }
        path_utf8[w] = '\0';
    }
    return STFS_OK;
}

/* ==========================================================================
 * B1.2 视图映射：40 侧接口骨架（stub）
 * ==========================================================================
 * 当前只承诺「不假成功」：参数坏 INVALID_ARG；其余一律 NOT_SUPPORTED，直到 P0 gate-off
 * 读数与 Arrow 裁定（F/V）后实现三态（VIEW/RECYCLE/RELEASED）与驱动合成层。
 */

stfs_status_t stfs_meta_view_list(stfs_handle_t volume, uint32_t view_kind,
                                  stfs_meta_view_item_t *out, uint32_t cap, uint32_t *count)
{
    (void)view_kind;
    (void)out;
    (void)cap;
    if (volume == STFS_HANDLE_INVALID || count == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *count = 0u;
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_meta_view_stage(stfs_handle_t volume, stfs_handle_t parent,
                                   const char *name, stfs_meta_view_item_t *out)
{
    (void)parent;
    (void)name;
    (void)out;
    if (volume == STFS_HANDLE_INVALID || name == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_meta_view_restore(stfs_handle_t volume, const stfs_meta_view_item_t *item)
{
    (void)item;
    if (volume == STFS_HANDLE_INVALID || item == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_meta_view_purge(stfs_handle_t volume, const stfs_meta_view_item_t *item,
                                   uint32_t all, stfs_meta_recycle_result_t *out)
{
    (void)item;
    (void)all;
    (void)out;
    if (volume == STFS_HANDLE_INVALID || (item == NULL && all == 0u)) {
        return STFS_ERR_INVALID_ARG;
    }
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_meta_view_item_path(stfs_handle_t volume, const stfs_meta_view_item_t *item,
                                       char *path_utf8, uint32_t path_cap, uint32_t *path_len)
{
    (void)path_utf8;
    (void)path_cap;
    (void)item;
    if (volume == STFS_HANDLE_INVALID || path_len == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *path_len = 0u;
    return STFS_ERR_NOT_SUPPORTED;
}


