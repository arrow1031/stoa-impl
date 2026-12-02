/* SPDX-License-Identifier: GPL-2.0 */
/*
 * StFS Linux 薄层 —— 状态码 -> errno 转译表（**用户态可编译部分**）
 *
 * 为什么单独成文件：这是整张转译表里唯一不依赖内核头的一段，
 * 因此可以在没有内核树的机器上用 MSVC /std:c11 **真编译、真运行**（README §0）。
 * 内核侧的同一张表在 stfs_linux.h 的 stfs_linux_errno()；两者必须一致，
 * 由 verify/static_check.py 的 C07 逐码比对（不一致即红）。
 */
#ifndef STFS_ERRNO_MAP_H
#define STFS_ERRNO_MAP_H

#include <stdint.h>

/* 未映射状态码的日志钩子：内核侧接 pr_err_ratelimited，用户态接 fprintf。 */
typedef void (*stfs_errno_logger_t)(int32_t status, const char *what);

void stfs_errno_map_set_logger(stfs_errno_logger_t fn);

/* 返回 0 或负 errno。未映射 => -EIO **并且**调一次 logger（不静默）。 */
int stfs_errno_of(int32_t status, const char *what);

/* 只查询不记日志（测试用）：返回 0 表示"表里没有"。 */
int stfs_errno_lookup(int32_t status);

/* 表里映射了多少条（测试与判据用）。 */
uint32_t stfs_errno_map_count(void);

#endif /* STFS_ERRNO_MAP_H */
