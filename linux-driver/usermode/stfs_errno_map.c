/* SPDX-License-Identifier: GPL-2.0 */
/*
 * 状态码 -> errno 转译表（用户态可编译）
 * 来源：fs-api-design/stfs.h:247-342 的错误码定义；口径见 drv-linux.md §1.4。
 * 状态：**已用 MSVC /std:c11 编译并运行**（见 README §0 与 §6）。
 */
#include "stfs_errno_map.h"
#include "stfs.h"

#include <errno.h>
#include <stddef.h>

/*
 * 宿主 errno 兼容层（**实测发现**，见 drv-linux.md §6）：
 * MSVC 的 <errno.h> 没有 Linux 专有码 EUCLEAN(117)，且 EOPNOTSUPP 的数值与 Linux 不同
 * （MSVC=129，Linux=95）。转译表描述的是**目标平台 Linux**，所以把数值钉死，
 * 并在 Linux 上静态断言它们与 libc 一致 —— 否则"在 Windows 上验证 Linux 的表"会假绿。
 * 必须放在 <errno.h> **之后**（放前面会被 ucrt 的 errno.h 重定义，实测 C4005）。
 */
#if defined(_MSC_VER)
#  ifndef EUCLEAN
#    define EUCLEAN 117
#  endif
#  undef  EOPNOTSUPP
#  define EOPNOTSUPP 95
#endif
#if defined(__linux__)
_Static_assert(EUCLEAN == 117, "Linux EUCLEAN 应为 117");
_Static_assert(EOPNOTSUPP == 95, "Linux EOPNOTSUPP 应为 95");
#endif

static stfs_errno_logger_t g_logger;

void stfs_errno_map_set_logger(stfs_errno_logger_t fn)
{
    g_logger = fn;
}

struct stfs_errno_row {
    stfs_status_t code;
    int           err;
};

static const struct stfs_errno_row g_rows[] = {
    { STFS_OK,                        0 },
    { STFS_ERR_NOT_FOUND,             -ENOENT },
    { STFS_ERR_ALREADY_EXISTS,        -EEXIST },
    { STFS_ERR_NOT_DIR,               -ENOTDIR },
    { STFS_ERR_IS_DIR,                -EISDIR },
    { STFS_ERR_DIR_NOT_EMPTY,         -ENOTEMPTY },
    { STFS_ERR_NAME_CONFLICT,         -EEXIST },
    { STFS_ERR_NO_SPACE,              -ENOSPC },
    { STFS_ERR_JOURNAL_FULL,          -ENOSPC },
    { STFS_ERR_ACCESS_DENIED,         -EACCES },
    { STFS_ERR_READ_ONLY,             -EROFS },
    { STFS_ERR_TIMEOUT,               -ETIMEDOUT },
    { STFS_ERR_BUSY,                  -EBUSY },
    { STFS_ERR_TXN_CONFLICT,          -EBUSY },
    { STFS_ERR_CORRUPT,               -EUCLEAN },
    { STFS_ERR_INTEGRITY_UNCERTAIN,   -EIO },
    { STFS_ERR_NOT_SUPPORTED,         -EOPNOTSUPP },
    { STFS_ERR_INVALID_ARG,           -EINVAL },
    { STFS_ERR_INVALID_HANDLE,        -EBADF },
    { STFS_ERR_BUFFER_TOO_SMALL,      -ENOBUFS },
    { STFS_ERR_NAME_INVALID,          -EINVAL },
    { STFS_ERR_PATH_TOO_LONG,         -ENAMETOOLONG },
    { STFS_ERR_ABI_MISMATCH,          -EPROTONOSUPPORT },
    { STFS_ERR_RECOVERY_REQUIRED,     -EUCLEAN },
};

int stfs_errno_lookup(int32_t status)
{
    size_t i;

    for (i = 0; i < sizeof(g_rows) / sizeof(g_rows[0]); i++) {
        if ((int32_t)g_rows[i].code == status)
            return g_rows[i].err;
    }
    return 0;
}

uint32_t stfs_errno_map_count(void)
{
    return (uint32_t)(sizeof(g_rows) / sizeof(g_rows[0]));
}

int stfs_errno_of(int32_t status, const char *what)
{
    size_t i;

    for (i = 0; i < sizeof(g_rows) / sizeof(g_rows[0]); i++) {
        if ((int32_t)g_rows[i].code == status)
            return g_rows[i].err;
    }
    /* 未映射：必须留下痕迹再报 -EIO（"不静默降级"）。 */
    if (g_logger)
        g_logger(status, what);
    return -EIO;
}
