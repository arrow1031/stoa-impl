/*
 * detect.c —— 包 90（程序文件夹优化）· 批 90-A：三层文件类型识别（纯函数）
 * ============================================================================
 * 对应 AC：AC-90.9（三层识别 / 按头处理）、AC-90.10（无法识别 ⇒ 普通文件，不报错不猜测）、
 *          AC-90.11（用户显式标记覆盖自动识别）。
 *
 * 实现纪律（照开发包）：
 *   - **纯函数**：无全局可变状态、无动态分配、无宿主头 ⇒ 可 freestanding 编译；
 *   - **不猜测**：头不认识就返回"头没表态"，由 `stfs_prog_detect` 走第三层兜底；
 *   - **不是安全判定**：本模块只回答"文件头声明的是什么"，不承担权限语义。
 */

#include "stfs_progdetect.h"

/* ------------------------------------------------------------------ */
/* 内部小工具（不分配、不依赖 libc）                                   */
/* ------------------------------------------------------------------ */

/** 三字节扩展名与字面量比较（仅 ASCII 大小写折叠）。 */
static uint32_t ext_eq3(const char *s, const char *lit)
{
    uint32_t i;

    for (i = 0u; i < 3u; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != lit[i]) {
            return 0u;
        }
    }
    return (lit[3] == '\0') ? 1u : 0u;
}

/** 小端读 32 位（PE 的 `e_lfanew`）。 */
static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/** 采样窗口（超过上限只读前 STFS_PROG_HEADER_MAX 字节）。 */
static uint32_t window_len(uint32_t header_len)
{
    return (header_len > STFS_PROG_HEADER_MAX) ? STFS_PROG_HEADER_MAX : header_len;
}

/* ------------------------------------------------------------------ */
/* 公开查询函数                                                        */
/* ------------------------------------------------------------------ */

uint32_t stfs_prog_ext_is_program(const char *name)
{
    const char *p;
    const char *base;
    const char *dot = NULL;
    uint32_t n;

    if (name == NULL) {
        return 0u;
    }

    /* 取最后一个路径分隔符之后的文件名部分（`/` 与 `\` 都算）。 */
    base = name;
    for (p = name; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }

    /* 取最后一个点（Windows 的扩展名语义）。 */
    for (p = base; *p != '\0'; p++) {
        if (*p == '.') {
            dot = p;
        }
    }
    if (dot == NULL || dot == base || dot[1] == '\0') {
        return 0u;              /* 无扩展名 / 隐藏名（点在最前）/ 以点结尾 */
    }

    n = 0u;
    for (p = dot + 1; *p != '\0'; p++) {
        n++;
    }
    if (n != 3u) {
        return 0u;
    }

    /* 扩展名集合 = 设计稿 §6.2（`新文件系统设计稿.txt:322`）点名的 **exe / DLL** 两类。
     * 其余（`sys` / `ocx` …）**不在**集合内 ⇒ 走第二层"按头处理"：若文件头是 PE，
     * 它**仍是程序**（`is_program = 1`），只是类标为 `HEADER_DECIDED`。
     * 扩集合属**新增设计决定**，见 FREEZE.md §5。 */
    if (ext_eq3(dot + 1, "exe") || ext_eq3(dot + 1, "dll")) {
        return 1u;
    }
    return 0u;
}

uint32_t stfs_prog_header_is_pe(const uint8_t *header, uint32_t header_len)
{
    uint32_t lfanew;
    uint32_t n;

    if (header == NULL) {
        return 0u;
    }
    n = window_len(header_len);
    if (n < 0x40u) {
        return 0u;              /* 连 e_lfanew 都读不到 */
    }
    if (header[0] != (uint8_t)'M' || header[1] != (uint8_t)'Z') {
        return 0u;
    }

    lfanew = rd_u32le(header + 0x3Cu);
    if (lfanew > (n - 4u)) {    /* 防溢出：签名必须完整落在采样窗内 */
        return 0u;
    }
    if (header[lfanew] != (uint8_t)'P' || header[lfanew + 1u] != (uint8_t)'E' ||
        header[lfanew + 2u] != 0u || header[lfanew + 3u] != 0u) {
        return 0u;
    }
    return 1u;
}

uint32_t stfs_prog_header_is_known_nonprogram(const uint8_t *header, uint32_t header_len)
{
    if (header == NULL || header_len < 4u) {
        return 0u;
    }
    if (header[0] == 0x7Fu && header[1] == (uint8_t)'E' &&
        header[2] == (uint8_t)'L' && header[3] == (uint8_t)'F') {
        return 1u;
    }
    return 0u;
}

/* ------------------------------------------------------------------ */
/* 三层识别入口                                                        */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_prog_detect(const stfs_prog_sample_t *sample,
                               stfs_prog_verdict_t *out)
{
    uint32_t ext_prog;
    uint32_t hdr_prog;
    uint32_t hdr_nonprog;

    if (sample == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;        /* 不改动 out */
    }
    if (sample->struct_size < (uint32_t)sizeof(stfs_prog_sample_t)) {
        return STFS_ERR_STRUCT_SIZE_INVALID; /* 不改动 out */
    }

    /* 用户显式标记优先（AC-90.11）：覆盖自动识别，**两个方向**都能覆盖。 */
    if (sample->user_forced != 0u) {
        out->class_ = (uint32_t)STFS_FILECLASS_USER_FORCED;
        out->is_program = (sample->user_is_program != 0u) ? 1u : 0u;
        return STFS_OK;
    }

    ext_prog    = stfs_prog_ext_is_program(sample->name);
    hdr_prog    = stfs_prog_header_is_pe(sample->header, sample->header_len);
    hdr_nonprog = stfs_prog_header_is_known_nonprogram(sample->header, sample->header_len);

    if (hdr_prog != 0u) {
        /* 文件头说"是程序"：扩展名同向 ⇒ 第一层（一致）；反向 ⇒ 第二层（按头）。 */
        out->class_ = ext_prog ? (uint32_t)STFS_FILECLASS_PROGRAM
                               : (uint32_t)STFS_FILECLASS_HEADER_DECIDED;
        out->is_program = 1u;
        return STFS_OK;
    }

    if (ext_prog != 0u && hdr_nonprog != 0u) {
        /* 第二层：扩展名说程序、文件头**明确**说不是 ⇒ 按头处理。 */
        out->class_ = (uint32_t)STFS_FILECLASS_HEADER_DECIDED;
        out->is_program = 0u;
        return STFS_OK;
    }

    /* 第三层：无法识别（含"扩展名说程序、但文件头没表态"）⇒ 普通文件。
     * **不报错、不猜测**（AC-90.10）：头没表态不等于头反对，故不判 HEADER_DECIDED。 */
    out->class_ = (uint32_t)STFS_FILECLASS_REGULAR;
    out->is_program = 0u;
    return STFS_OK;
}
