/*
 * semantics.c —— 包 A0（Windows 集成层）· 批 A0-A：Win32 ↔ StFS 纯映射层
 * ============================================================================
 * 对应 AC：AC-A0.2（六种 `CreateFile` 组合）、AC-A0.3（`FILE_SHARE_*` 四值一一对应）、
 *          AC-A0.4（`ntfs_attrs` 裸透传）。
 *
 * 实现纪律：
 *   - **纯函数**：无全局可变状态、无动态分配、无宿主头（连 `<windows.h>` 也不引）；
 *   - **拒绝而不是猜测**：未知输入一律返回明确错误码，**不改动输出**；
 *   - **不做解释**：`ntfs_attrs` 是 OS 的属性位，核心与适配层都**不解释**它。
 */

#include "stfs_winmap.h"

/* ------------------------------------------------------------------ */
/* AC-A0.2：打开语义                                                   */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_win_map_open_flags(uint32_t disposition, uint32_t is_directory,
                                      uint64_t *out_flags)
{
    uint64_t f;

    if (out_flags == NULL) {
        return STFS_ERR_INVALID_ARG;
    }

    switch (disposition) {
    case STFS_W32_OPEN_EXISTING:
        f = (uint64_t)STFS_FILE_FLAG_NONE;
        break;
    case STFS_W32_OPEN_ALWAYS:
        f = (uint64_t)STFS_FILE_FLAG_CREATE;
        break;
    case STFS_W32_CREATE_ALWAYS:
        f = (uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_TRUNCATE;
        break;
    case STFS_W32_CREATE_NEW:
        f = (uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_EXCLUSIVE;
        break;
    case STFS_W32_TRUNCATE_EXISTING:
        f = (uint64_t)STFS_FILE_FLAG_TRUNCATE;
        break;
    default:
        return STFS_ERR_INVALID_ARG;   /* 未知 disposition：不猜 */
    }

    if (is_directory != 0u) {
        /* CREATE 与 DIRECTORY 共用 bit0 ⇒ "创建 + 目录"无法用 file_open 表达。
         * 静默 OR 上去会把"目录"语义吃掉，故**明确拒绝**，要求改走 dir_create。 */
        if ((f & (uint64_t)STFS_FILE_FLAG_CREATE) != 0u) {
            return STFS_ERR_INVALID_ARG;
        }
        f |= (uint64_t)STFS_FILE_FLAG_DIRECTORY;
    }

    *out_flags = f;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* AC-A0.3：共享语义                                                   */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_win_map_share_flags(uint32_t win_share, uint64_t *out_share)
{
    uint64_t s = 0u;

    if (out_share == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if ((win_share & ~STFS_W32_FILE_SHARE_ALL) != 0u) {
        return STFS_ERR_INVALID_ARG;   /* 未知位：拒绝，不透传 */
    }

    /* 逐位显式映射（**不**写成恒等赋值）：一旦两侧定义将来分叉，这里必须被看见。 */
    if ((win_share & STFS_W32_FILE_SHARE_READ) != 0u) {
        s |= (uint64_t)STFS_SHARE_READ;
    }
    if ((win_share & STFS_W32_FILE_SHARE_WRITE) != 0u) {
        s |= (uint64_t)STFS_SHARE_WRITE;
    }
    if ((win_share & STFS_W32_FILE_SHARE_DELETE) != 0u) {
        s |= (uint64_t)STFS_SHARE_DELETE;
    }

    *out_share = s;
    return STFS_OK;
}

/* ------------------------------------------------------------------ */
/* AC-A0.4：ntfs_attrs 裸透传                                          */
/* ------------------------------------------------------------------ */

stfs_status_t stfs_win_map_ntfs_attrs(uint32_t ntfs_attrs_in, uint32_t *out_attrs)
{
    if (out_attrs == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* **裸透传**：不掩码、不解释、不重解释。上层给的位原样交给上层。 */
    *out_attrs = ntfs_attrs_in;
    return STFS_OK;
}
