/* SPDX-License-Identifier: GPL-2.0 */
/*
 * 转译表判据（用户态，可运行）
 *
 * 判据只认外部事实：期望值来自 POSIX errno 与 stfs.h 的错误码定义，
 * 不来自本组件的自报计数器。
 *
 * 含**负对照**（有牙）：注入一个未映射码，必须得到 -EIO 且 logger 被调用；
 * 若实现改成"静默返回 0"，本测试必红。
 */
#include "stfs_errno_map.h"
#include "stfs.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

/* 与 stfs_errno_map.c 同一份兼容层（必须放在 <errno.h> 之后，见该文件注释）。 */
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

static int g_fail;
static int g_log_calls;

static void on_log(int32_t status, const char *what)
{
    g_log_calls++;
    printf("  [logger] status=%d what=%s\n", (int)status, what ? what : "(null)");
}

#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (cond) {                                                          \
            printf("  ok   %s\n", msg);                                      \
        } else {                                                             \
            printf("  FAIL %s  (%s:%d)\n", msg, __FILE__, __LINE__);          \
            g_fail++;                                                        \
        }                                                                    \
    } while (0)

int main(void)
{
    stfs_errno_map_set_logger(on_log);

    printf("---- A：表规模 ----\n");
    CHECK(stfs_errno_map_count() >= 20u, "表至少 20 条映射");

    printf("---- B：逐码对照（外部事实：POSIX errno）----\n");
    CHECK(stfs_errno_of(STFS_OK, "ok") == 0, "STFS_OK -> 0");
    CHECK(stfs_errno_of(STFS_ERR_NOT_FOUND, "nf") == -ENOENT, "-40 -> -ENOENT");
    CHECK(stfs_errno_of(STFS_ERR_ALREADY_EXISTS, "ae") == -EEXIST, "-41 -> -EEXIST");
    CHECK(stfs_errno_of(STFS_ERR_NOT_DIR, "nd") == -ENOTDIR, "-42 -> -ENOTDIR");
    CHECK(stfs_errno_of(STFS_ERR_IS_DIR, "id") == -EISDIR, "-43 -> -EISDIR");
    CHECK(stfs_errno_of(STFS_ERR_DIR_NOT_EMPTY, "ne") == -ENOTEMPTY, "-44 -> -ENOTEMPTY");
    CHECK(stfs_errno_of(STFS_ERR_NO_SPACE, "ns") == -ENOSPC, "-70 -> -ENOSPC");
    CHECK(stfs_errno_of(STFS_ERR_ACCESS_DENIED, "ad") == -EACCES, "-60 -> -EACCES");
    CHECK(stfs_errno_of(STFS_ERR_READ_ONLY, "ro") == -EROFS, "-61 -> -EROFS");
    CHECK(stfs_errno_of(STFS_ERR_TIMEOUT, "to") == -ETIMEDOUT, "-3 -> -ETIMEDOUT");
    CHECK(stfs_errno_of(STFS_ERR_CORRUPT, "co") == -EUCLEAN, "-6 -> -EUCLEAN");
    CHECK(stfs_errno_of(STFS_ERR_NOT_SUPPORTED, "np") == -EOPNOTSUPP, "-4 -> -EOPNOTSUPP");
    CHECK(stfs_errno_of(STFS_ERR_INTEGRITY_UNCERTAIN, "iu") == -EIO, "-120 -> -EIO");
    CHECK(stfs_errno_of(STFS_ERR_RECOVERY_REQUIRED, "rr") == -EUCLEAN, "-102 -> -EUCLEAN");

    printf("---- C：负对照（未映射码必须留痕 + 报 -EIO）----\n");
    g_log_calls = 0;
    CHECK(stfs_errno_of(-9999, "bogus") == -EIO, "未映射码 -> -EIO");
    CHECK(g_log_calls == 1, "未映射码调了一次 logger（不静默）");
    CHECK(stfs_errno_lookup(-9999) == 0, "lookup 对未知码返回 0（不猜）");

    printf("---- D：一致性（-EIO 不得被当成\"成功\"）----\n");
    CHECK(stfs_errno_of(STFS_ERR_INTEGRITY_UNCERTAIN, "iu") != 0, "-120 不等于 0");

    printf("\n%s（fails=%d）\n", g_fail ? "FAILED" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
