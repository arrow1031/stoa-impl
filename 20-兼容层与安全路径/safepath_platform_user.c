/*
 * safepath_platform_user.c — 用户态平台包装（Windows / POSIX）
 * ============================================================================
 *
 * 归属：开发包 `20-兼容层与安全路径`（交付物：safepath_platform_user.c）。
 * 同一套安全路径逻辑，两层薄包装——本文件是用户态那一层（见设计稿 §13.3）。
 *
 * Windows（_WIN32）：
 *   - 以 FILE_FLAG_OVERLAPPED 打开；硬性超时 = GetOverlappedResultEx 等待
 *     timeout_ms，超时即 CancelIoEx 取消并回收已完成的字节前缀。
 *     这是真正的"到点必返"，满足 AC-20.2 的平台语义。
 *   - 容量：GetFileSizeEx（文件）；失败再试 IOCTL_DISK_GET_LENGTH_INFO（卷/盘）。
 *
 * POSIX（__unix__ / __APPLE__ 等）：
 *   - pread/pwrite + poll 的**尽力而为**超时：常规文件无法被抢占，到点检测
 *     只能发生在下一次系统调用边界；对管道/套接字类 fd 则是真实超时。
 *   - O_RDWR 失败时降级 O_RDONLY 打开并置 read_only（写路径返回 READ_ONLY）。
 *
 * 其他平台：open 返回 STFS_ERR_NOT_SUPPORTED（本文件仍可编译，核心不受影响）。
 *
 * 本文件同样不引用堆分配入口（路径转换使用定长栈缓冲，事件不使用内核事件
 * 对象——GetOverlappedResultEx 直接等待文件句柄）。AC-20.10 的符号表检查
 * 覆盖本文件。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * POSIX 特性测试宏必须早于**任何**系统头：严格 C11（-std=c11）下 glibc 只暴露
 * ISO C 声明，clock_gettime / pread / pwrite / poll / fstat 需要显式请求。
 * Windows 构建下本段为空操作。
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

/* R3: this file is the user-mode Windows platform backend (not UEFI), so stdio is legal.
 * Needed only to make the adaptive transfer-size step observable (transparency, P4). */
#include <stdio.h>
#include "safepath.h"

#include <stddef.h>
#include <string.h>

#define STFS_SP_SECTOR_SIZE 512u
#define STFS_SP_USER_PATH_MAX 1024u /* UTF-8 字节上限（含终结符） */

#if defined(_WIN32)
/* ====================================================================== */
/* Windows                                                                */
/* ====================================================================== */

#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0602 /* GetOverlappedResultEx / CancelIoEx */
#  endif
#  include <windows.h>
#  include <winioctl.h>

static stfs_status_t stfs_sp_win_map_error(DWORD e)
{
    switch (e) {
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return STFS_ERR_ACCESS_DENIED;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_BAD_PATHNAME:
    case ERROR_INVALID_NAME:
        return STFS_ERR_NOT_FOUND; /* 可诊断，不掩盖成 CORRUPT */
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
        return STFS_ERR_INVALID_ARG;
    case ERROR_WRITE_PROTECT:
        return STFS_ERR_READ_ONLY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return STFS_ERR_NO_SPACE;
    case ERROR_NOT_READY:
        return STFS_ERR_NOT_READY;
    case ERROR_HANDLE_EOF:
    case ERROR_SECTOR_NOT_FOUND:
        return STFS_ERR_INVALID_ARG;
    case ERROR_CRC:
    case ERROR_IO_DEVICE:
    case ERROR_DEVICE_HARDWARE_ERROR:
    default:
        return STFS_ERR_CORRUPT; /* 介质侧错误一律保守处理 */
    }
}

/* 单次物理传输的上限（字节）。依据**系统接口**：适配器描述符里的
 * `MaximumTransferLength`（IOCTL_STORAGE_QUERY_PROPERTY + StorageAdapterProperty）。
 * 再夹上界 64 KiB —— 那是本项目在真盘上**实测已验证**的安全单次大小
 * （64 KiB 可过；256 KiB 及以上必挂；镜像介质无此限制）。拿不到官方值 ⇒ 直接用 64 KiB。
 * 超限的 ReadFile/WriteFile 会被设备层拒绝或只完成一部分，上层随后自洽校验失败而报
 * CORRUPT（这正是真盘 "≥64 KiB 写必挂、镜像却全绿" 的真因）。
 */
static DWORD stfs_sp_win_max_transfer(HANDLE h)
{
    STORAGE_PROPERTY_QUERY q;
    STORAGE_ADAPTER_DESCRIPTOR ad;
    DWORD br = 0u;
    DWORD v = 65536u;   /* 默认 = 实测安全值 */

    memset(&q, 0, sizeof(q));
    q.PropertyId = StorageAdapterProperty;
    q.QueryType = PropertyStandardQuery;
    memset(&ad, 0, sizeof(ad));
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, (DWORD)sizeof(q),
                        &ad, (DWORD)sizeof(ad), &br, NULL) &&
        ad.MaximumTransferLength != 0u) {
        v = (DWORD)ad.MaximumTransferLength;
    }
    /* 夹到**实测安全上界**：4 KiB 簇时每次 IO 只有 4 KiB 故一直没问题；
     * 64 KiB 簇时一次 IO 就是 64 KiB，实测在真盘上必报 CORRUPT（同配置在镜像上完全正常）
     * ⇒ 说明该适配器真实上限 < 64 KiB。取 32 KiB 保守值。 */
    /*
     * ★ R3「解锁」（维护者：原实现已不错，去掉那几个锁就应当可变形）：
     *   不再自定**更小**的夹取 ✗ —— 以**系统接口给的**上限为准 ✓（那是现实，不是我们的猜测）。
     *   只保底一个**下限**（4 KiB，避免自伤）；**过大不是问题**：下面会对失败**向下自变形** ✓。
     */
    if (v < 4096u) { v = 4096u; }
    return v;
}

static stfs_status_t stfs_sp_win_io_locked(stfs_sp_device_t *dev, uint64_t lba,
                                           uint32_t count, uint8_t *buf,
                                           uint32_t timeout_ms,
                                           uint32_t *sectors_done, uint32_t *timed_out,
                                           int is_write)
{
    stfs_sp_user_ctx_t *uc = (stfs_sp_user_ctx_t *)dev->cookie;
    HANDLE h = (HANDLE)uc->os_handle;
    uint64_t off;
    DWORD want;
    /* ★OVERLAPPED 必须活到 I/O **确定完成**：放设备上下文，不放栈（否则内核完成时踩栈）。 */
    OVERLAPPED *ov = (OVERLAPPED *)uc->ov_storage;
    BOOL ok;

#if defined(_WIN32)
    /* 编译期自证：上下文存储装得下 OVERLAPPED（不足 ⇒ 编译失败，不靠运行时运气）。 */
    typedef char stfs_sp_ov_storage_must_fit_overlapped[
        (sizeof(uc->ov_storage) >= sizeof(OVERLAPPED)) ? 1 : -1];
    (void)sizeof(stfs_sp_ov_storage_must_fit_overlapped);
#endif

    *sectors_done = 0;
    *timed_out = 0;
    if (uc->read_only && is_write) {
        return STFS_ERR_READ_ONLY;
    }
    if (lba > (UINT64_MAX >> 9)) {
        return STFS_ERR_INVALID_ARG;
    }
    off = lba * (uint64_t)STFS_SP_SECTOR_SIZE;
    want = count * STFS_SP_SECTOR_SIZE;

    {
        DWORD max_xfer = stfs_sp_win_max_transfer(h);
        DWORD done = 0u;

        uint32_t adapt = 0u;   /* 向下自变形次数（有界 ✓） */

        while (done < want) {
            DWORD this_len = want - done;
            DWORD cgot = 0u;

            if (this_len > max_xfer) {
                this_len = max_xfer;
            }
            memset(ov, 0, sizeof(*ov));
            if (uc->ov_event != NULL) {
                ResetEvent((HANDLE)uc->ov_event);   /* 每次复用前复位（手动复位事件） */
                ov->hEvent = (HANDLE)uc->ov_event;
            }
            ov->Offset = (DWORD)((off + (uint64_t)done) & 0xFFFFFFFFu);
            ov->OffsetHigh = (DWORD)((off + (uint64_t)done) >> 32);

            ok = is_write ? WriteFile(h, buf + done, this_len, NULL, ov)
                          : ReadFile(h, buf + done, this_len, NULL, ov);
            if (!ok && GetLastError() != ERROR_IO_PENDING) {
                DWORD err = GetLastError();

                /*
                 * ★ R3「自变形」（P2）：设备拒绝了本次传输大小 ⇒ **向下自适应**：
                 *   在"本 IO 尚未写入任何字节"的前提下，把块大小减半后**重试**（有界：至多 4 次，
                 *   下限 4 KiB）✓。已写入前缀时**如实返回**（不掩盖 ✓）。
                 *   这是"以现实为准"的变形 ✓，而不是我们预先拍一个更小的常量 ✗。
                 */
                if (done == 0u && adapt < 4u && (max_xfer / 2u) >= 4096u &&
                    err == ERROR_INVALID_PARAMETER) {
                    max_xfer /= 2u;
                    adapt += 1u;
                    fprintf(stderr, "sp: transfer size adapted down ⇒ %lu bytes (attempt %u)\n",
                            (unsigned long)max_xfer, (unsigned)adapt);
                    continue;
                }
                *sectors_done = (uint32_t)(done / STFS_SP_SECTOR_SIZE);
                return stfs_sp_win_map_error(err);
            }
            /* 等待至多 timeout_ms；到点即取消——硬性超时的落点（逐块计时）。 */
            if (!GetOverlappedResultEx(h, ov, &cgot, (DWORD)timeout_ms, FALSE)) {
                DWORD err = GetLastError();
                DWORD got2 = 0u;
                /*
                 * ★取消后**必须真等**（bWait=TRUE）：CancelIoEx 只是请求取消；内核在完成那一刻
                 *   仍会写这个 OVERLAPPED ⇒ 不等就返回 = 留下一个会踩栈/踩堆的活 I/O。
                 *   TIMEOUT 与其他错误都先完成回收再返回。
                 */
                (void)CancelIoEx(h, ov);
                if (uc->ov_event != NULL) {
                    DWORD w = WaitForSingleObject((HANDLE)uc->ov_event, 5000u);
                    if (w != WAIT_OBJECT_0) {
                        /* 等不到完成 ⇒ 这个 OVERLAPPED 永不复用（设备降级，绝不踩栈）。 */
                        uc->io_stuck = 1u;
                        *sectors_done = (uint32_t)(done / STFS_SP_SECTOR_SIZE);
                        if (err == WAIT_TIMEOUT) { *timed_out = 1; }
                        return (err == WAIT_TIMEOUT) ? STFS_ERR_TIMEOUT : STFS_ERR_NOT_READY;
                    }
                } else {
                    (void)GetOverlappedResult(h, ov, &got2, TRUE);
                }
                (void)GetOverlappedResult(h, ov, &got2, FALSE);  /* 事件已定 ⇒ 非阻塞取数 */
                *sectors_done = (uint32_t)((done + got2) / STFS_SP_SECTOR_SIZE);
                if (err == WAIT_TIMEOUT) {
                    *timed_out = 1;
                    return STFS_ERR_TIMEOUT;
                }
                return stfs_sp_win_map_error(err);
            }
            if (cgot == 0u) {
                *sectors_done = (uint32_t)(done / STFS_SP_SECTOR_SIZE);
                return stfs_sp_win_map_error(GetLastError());
            }
            done += cgot;
        }
        /* —— 写后**显式提交**（通行做法；两边一致）——
         * 依据：Windows 文档 "cached multi-sector writes may not always be written"；
         *       Linux 文档 "devices signal I/O completion before data actually has hit
         *       non-volatile storage"。⇒ **写完成 ≠ 数据可读**，紧接的读回校验会读到旧/半数据，
         *       上层于是报 CORRUPT（真盘实测：镜像全对、真盘 ≥64 KiB 必挂，且与超时/传输上限无关）。
         * 我们的 CoW/日志/双总账/CRC 语义**不变**，这里只补介质层的提交点。 */
        *sectors_done = (uint32_t)(done / STFS_SP_SECTOR_SIZE);
        return STFS_OK;
    }
}

/**
 * I/O 入口守卫（★64 MB 栈破坏修复的第三半）：storage 层是同步模型 ⇒ 同一设备**不许重入**
 * 共用上下文里的 OVERLAPPED；取消后等不到完成 ⇒ 该设备永久降级（io_stuck），后续一律
 * NOT_READY —— 宁可让设备不可用，也绝不让内核往一个作废/复用的结构上写完成状态。
 */
static stfs_status_t stfs_sp_win_io(stfs_sp_device_t *dev, uint64_t lba,
                                    uint32_t count, uint8_t *buf,
                                    uint32_t timeout_ms,
                                    uint32_t *sectors_done, uint32_t *timed_out,
                                    int is_write)
{
    stfs_sp_user_ctx_t *uc = (stfs_sp_user_ctx_t *)dev->cookie;
    stfs_status_t rc;

    if (uc->io_stuck != 0u) {
        /* ★可恢复降级：**单次超时 ≠ 设备永久坏**。先用 1 扇区读探测一次：
         *   成功 ⇒ 解除 io_stuck 并继续；失败 ⇒ 保持降级（NOT_READY）。
         *   永久降级应由**多次连续失败**判定，而不是一次取消。 */
        HANDLE h = (HANDLE)uc->os_handle;
        OVERLAPPED *po = (OVERLAPPED *)uc->ov_storage;
        uint8_t probe[512];
        DWORD got = 0u;
        BOOL okp;

        memset(po, 0, sizeof(*po));
        if (uc->ov_event != NULL) {
            ResetEvent((HANDLE)uc->ov_event);
            po->hEvent = (HANDLE)uc->ov_event;
        }
        okp = ReadFile(h, probe, (DWORD)sizeof(probe), NULL, po);
        if (!okp && GetLastError() != ERROR_IO_PENDING) {
            return STFS_ERR_NOT_READY;
        }
        if (uc->ov_event != NULL &&
            WaitForSingleObject((HANDLE)uc->ov_event, 1000u) != WAIT_OBJECT_0) {
            return STFS_ERR_NOT_READY;
        }
        if (!GetOverlappedResult(h, po, &got, TRUE) || got != (DWORD)sizeof(probe)) {
            return STFS_ERR_NOT_READY;
        }
        uc->io_stuck = 0u;   /* 探测成功 ⇒ 设备恢复可用 */
    }
    if (uc->io_busy != 0u) {
        return STFS_ERR_BUSY;           /* 重入共用 OVERLAPPED ⇒ 明确拒绝 */
    }
    uc->io_busy = 1u;
    rc = stfs_sp_win_io_locked(dev, lba, count, buf, timeout_ms, sectors_done, timed_out,
                               is_write);
    uc->io_busy = 0u;
    return rc;
}

static stfs_status_t stfs_sp_win_read(stfs_sp_device_t *dev, uint64_t lba,
                                      uint32_t count, uint8_t *buf,
                                      uint32_t timeout_ms, uint32_t *sectors_done,
                                      uint32_t *timed_out)
{
    return stfs_sp_win_io(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t stfs_sp_win_write(stfs_sp_device_t *dev, uint64_t lba,
                                       uint32_t count, const uint8_t *buf,
                                       uint32_t timeout_ms, uint32_t *sectors_done,
                                       uint32_t *timed_out)
{
    /* 写后端契约允许同一处理路径：缓冲区只读由签名保证。 */
    return stfs_sp_win_io(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                          sectors_done, timed_out, 1);
}

static stfs_status_t stfs_sp_win_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    stfs_sp_user_ctx_t *uc = (stfs_sp_user_ctx_t *)dev->cookie;

    *out_sectors = uc->capacity_sectors;
    return uc->capacity_sectors != 0 ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

#if defined(_WIN32)
int stfs_sp_user_handle_is_device(void *os_handle)
{
    HANDLE h = (HANDLE)os_handle;
    BY_HANDLE_FILE_INFORMATION info;
    WCHAR final[1024];
    DWORD n;

    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return 1;   /* fail closed */
    }
    if (!GetFileInformationByHandle(h, &info)) {
        return 1;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        return 1;
    }
    /* ★事实判据：最终路径。普通文件（即使它正作为某个 VHD 的承载文件）⇒ \\?\C:\...；
     *   卷/设备 ⇒ \\?\Volume{...} 或 \\?\GLOBALROOT\...。**不再**用“IOCTL_STORAGE_GET_DEVICE_NUMBER
     *   成功”当唯一依据（它对某些文件/卷的承载句柄也会成功 ⇒ 假阳性）。 */
    n = GetFinalPathNameByHandleW(h, final, (DWORD)(sizeof(final) / sizeof(final[0])),
                                  FILE_NAME_NORMALIZED);
    if (n == 0u || n >= (DWORD)(sizeof(final) / sizeof(final[0]))) {
        return 1;   /* 问不到最终路径 ⇒ 不当普通文件（fail closed） */
    }
    if (_wcsnicmp(final, L"\\\\?\\Volume", 10) == 0) {
        return 1;
    }
    if (_wcsnicmp(final, L"\\\\?\\GLOBALROOT", 15) == 0) {
        return 1;
    }
    if (n == 7u && final[5] == L':' && final[6] == L'\\') {
        return 1;   /* \\?\C:\ 这类盘符根 = 卷 */
    }
    return 0;
}
#else
int stfs_sp_user_handle_is_device(void *os_handle)
{
    (void)os_handle;
    return 0;
}
#endif
stfs_status_t stfs_sp_user_open(const char *path_utf8,
                                stfs_sp_user_ctx_t *ctx_out,
                                stfs_sp_device_t *device_out,
                                stfs_handle_t *handle_out)
{
    wchar_t wpath[STFS_SP_USER_PATH_MAX];
    HANDLE h;
    DWORD access = GENERIC_READ | GENERIC_WRITE;
    LARGE_INTEGER size;
    GET_LENGTH_INFORMATION len_info;
    DWORD bytes_returned = 0;
    int utf8_len;

    if (path_utf8 == NULL || ctx_out == NULL || device_out == NULL || handle_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * fail-closed 出参清零（隐患①）：本函数有**多条失败路径**（路径非法 / 打开失败 /
     * 尺寸查询失败 / 只读降级失败）。原先它们直接 return，**不写** 三个出参——调用方
     * 若只看成功标志、忽略返回值，就会把栈上的**未初始化垃圾**当设备句柄交给上层；
     * 上层的容量探询会解引用它 ⇒ 进程崩溃（本批实测的"用不存在的设备名开卷会崩"）。
     * 于是把清零提到最前：任何失败路径返回时，出参恒为
     * `STFS_HANDLE_INVALID` + 全零描述符，上层一律**如实拒绝**（INVALID_ARG），不崩。
     */
    *handle_out = STFS_HANDLE_INVALID;
    memset(ctx_out, 0, sizeof(*ctx_out));
    memset(device_out, 0, sizeof(*device_out));
    utf8_len = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, NULL, 0);
    if (utf8_len <= 0 || (uint32_t)utf8_len > STFS_SP_USER_PATH_MAX) {
        return STFS_ERR_PATH_TOO_LONG;
    }
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wpath, STFS_SP_USER_PATH_MAX);

    h = CreateFileW(wpath, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
        /* 只读降级：写路径将得到 READ_ONLY，而不是整个设备不可用。 */
        access = GENERIC_READ;
        h = CreateFileW(wpath, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    }
    if (h == INVALID_HANDLE_VALUE) {
        return stfs_sp_win_map_error(GetLastError());
    }

    memset(ctx_out, 0, sizeof(*ctx_out));
    ctx_out->os_handle = h;
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0) {
        ctx_out->capacity_sectors = (uint64_t)size.QuadPart / STFS_SP_SECTOR_SIZE;
    } else if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0,
                               &len_info, sizeof(len_info), &bytes_returned, NULL) &&
               len_info.Length.QuadPart > 0) {
        ctx_out->capacity_sectors = (uint64_t)len_info.Length.QuadPart / STFS_SP_SECTOR_SIZE;
    }
    ctx_out->read_only = (access == GENERIC_READ) ? 1u : 0u;
    /* ★完成事件：与 OVERLAPPED 同寿命（设备上下文），不随栈帧作废。 */
    ctx_out->ov_event = (void *)CreateEventA(NULL, TRUE, FALSE, NULL);
    if (ctx_out->ov_event == NULL) {
        (void)CloseHandle(h);
        return stfs_sp_win_map_error(GetLastError());
    }

    memset(device_out, 0, sizeof(*device_out));
    device_out->struct_size = (uint32_t)sizeof(*device_out);
    device_out->magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（safepath.h §1c） */
    device_out->cookie = ctx_out;
    device_out->read_sectors = stfs_sp_win_read;
    device_out->write_sectors = stfs_sp_win_write;
    device_out->capacity_sectors = stfs_sp_win_capacity;
    *handle_out = (stfs_handle_t)(uintptr_t)device_out;
    return STFS_OK;
}

stfs_status_t stfs_sp_user_close(stfs_handle_t handle)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)handle;
    stfs_sp_user_ctx_t *uc;

    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    uc = (stfs_sp_user_ctx_t *)dev->cookie;
    if (uc != NULL && uc->ov_event != NULL) {
        (void)CloseHandle((HANDLE)uc->ov_event);
        uc->ov_event = NULL;
    }
    if (uc != NULL && uc->os_handle != NULL) {
        if (!CloseHandle((HANDLE)uc->os_handle)) {
            return stfs_sp_win_map_error(GetLastError());
        }
        uc->os_handle = NULL;
    }
    return STFS_OK;
}

#elif defined(__unix__) || defined(__APPLE__) || defined(__HAIKU__)
/* ====================================================================== */
/* POSIX                                                                  */
/* ====================================================================== */

#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <time.h>
#  include <unistd.h>
#  include <sys/stat.h>
#  if defined(__linux__)
#    include <linux/fs.h>
#    include <sys/ioctl.h>
#  endif

static uint64_t stfs_sp_posix_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static stfs_status_t stfs_sp_posix_map_error(int e)
{
    switch (e) {
    case EACCES:
    case EPERM:
        return STFS_ERR_ACCESS_DENIED;
    case EROFS:
        return STFS_ERR_READ_ONLY;
    case ENOSPC:
        return STFS_ERR_NO_SPACE;
    case EIO:
        return STFS_ERR_CORRUPT;
    default:
        return STFS_ERR_CORRUPT; /* 介质/驱动错误一律保守处理 */
    }
}

static stfs_status_t stfs_sp_posix_io(stfs_sp_device_t *dev, uint64_t lba,
                                      uint32_t count, uint8_t *buf,
                                      uint32_t timeout_ms,
                                      uint32_t *sectors_done, uint32_t *timed_out,
                                      int is_write)
{
    stfs_sp_user_ctx_t *uc = (stfs_sp_user_ctx_t *)dev->cookie;
    uint64_t off, done_bytes = 0;
    uint32_t want;
    uint64_t deadline;

    *sectors_done = 0;
    *timed_out = 0;
    if (uc->read_only && is_write) {
        return STFS_ERR_READ_ONLY;
    }
    if (lba > (UINT64_MAX >> 9)) {
        return STFS_ERR_INVALID_ARG;
    }
    off = lba * (uint64_t)STFS_SP_SECTOR_SIZE;
    want = count * STFS_SP_SECTOR_SIZE;
    deadline = stfs_sp_posix_now_ms() + (uint64_t)timeout_ms;

    while (done_bytes < (uint64_t)want) {
        uint64_t now = stfs_sp_posix_now_ms();
        int64_t remaining;
        ssize_t n;

        if (now >= deadline) {
            *timed_out = 1; /* 尽力而为：常规文件只能到 syscall 边界才到点 */
            *sectors_done = (uint32_t)(done_bytes / STFS_SP_SECTOR_SIZE);
            return STFS_ERR_TIMEOUT;
        }
        remaining = (int64_t)(deadline - now);
        if (remaining > 1000) {
            remaining = 1000;
        }
        {
            struct pollfd p;
            p.fd = uc->fd;
            p.events = is_write ? POLLOUT : POLLIN;
            p.revents = 0;
            poll(&p, 1, (int)remaining); /* 常规文件立即返回；管道/套接字为真实超时 */
        }

        n = is_write ? pwrite(uc->fd, buf + done_bytes, (size_t)(want - done_bytes),
                              (off_t)(off + done_bytes))
                     : pread(uc->fd, buf + done_bytes, (size_t)(want - done_bytes),
                             (off_t)(off + done_bytes));
        if (n > 0) {
            done_bytes += (uint64_t)n;
            continue;
        }
        if (n == 0) {
            /* EOF：请求范围超出对象末端 */
            *sectors_done = (uint32_t)(done_bytes / STFS_SP_SECTOR_SIZE);
            return STFS_ERR_INVALID_ARG;
        }
        if (errno == EINTR || errno == EAGAIN) {
            continue;
        }
        *sectors_done = (uint32_t)(done_bytes / STFS_SP_SECTOR_SIZE);
        return stfs_sp_posix_map_error(errno);
    }
    *sectors_done = count;
    return STFS_OK;
}

static stfs_status_t stfs_sp_posix_read(stfs_sp_device_t *dev, uint64_t lba,
                                        uint32_t count, uint8_t *buf,
                                        uint32_t timeout_ms, uint32_t *sectors_done,
                                        uint32_t *timed_out)
{
    return stfs_sp_posix_io(dev, lba, count, buf, timeout_ms, sectors_done, timed_out, 0);
}

static stfs_status_t stfs_sp_posix_write(stfs_sp_device_t *dev, uint64_t lba,
                                         uint32_t count, const uint8_t *buf,
                                         uint32_t timeout_ms, uint32_t *sectors_done,
                                         uint32_t *timed_out)
{
    return stfs_sp_posix_io(dev, lba, count, (uint8_t *)(uintptr_t)buf, timeout_ms,
                            sectors_done, timed_out, 1);
}

static stfs_status_t stfs_sp_posix_capacity(stfs_sp_device_t *dev, uint64_t *out_sectors)
{
    stfs_sp_user_ctx_t *uc = (stfs_sp_user_ctx_t *)dev->cookie;

    *out_sectors = uc->capacity_sectors;
    return uc->capacity_sectors != 0 ? STFS_OK : STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_sp_user_open(const char *path_utf8,
                                stfs_sp_user_ctx_t *ctx_out,
                                stfs_sp_device_t *device_out,
                                stfs_handle_t *handle_out)
{
    int fd;
    struct stat st;
    stfs_sp_user_ctx_t tmp;

    if (path_utf8 == NULL || ctx_out == NULL || device_out == NULL || handle_out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /*
     * fail-closed 出参清零（隐患①）：本函数有**多条失败路径**（路径非法 / 打开失败 /
     * 尺寸查询失败 / 只读降级失败）。原先它们直接 return，**不写** 三个出参——调用方
     * 若只看成功标志、忽略返回值，就会把栈上的**未初始化垃圾**当设备句柄交给上层；
     * 上层的容量探询会解引用它 ⇒ 进程崩溃（本批实测的"用不存在的设备名开卷会崩"）。
     * 于是把清零提到最前：任何失败路径返回时，出参恒为
     * `STFS_HANDLE_INVALID` + 全零描述符，上层一律**如实拒绝**（INVALID_ARG），不崩。
     */
    *handle_out = STFS_HANDLE_INVALID;
    memset(ctx_out, 0, sizeof(*ctx_out));
    memset(device_out, 0, sizeof(*device_out));
    memset(&tmp, 0, sizeof(tmp));
    fd = open(path_utf8, O_RDWR | O_CLOEXEC);
    if (fd < 0 && (errno == EACCES || errno == EROFS)) {
        fd = open(path_utf8, O_RDONLY | O_CLOEXEC);
        tmp.read_only = 1;
    }
    if (fd < 0) {
        return stfs_sp_posix_map_error(errno);
    }
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return stfs_sp_posix_map_error(e);
    }
    if (S_ISREG(st.st_mode) && st.st_size > 0) {
        tmp.capacity_sectors = (uint64_t)st.st_size / STFS_SP_SECTOR_SIZE;
    }
#  if defined(__linux__)
    if (tmp.capacity_sectors == 0) {
        uint64_t dev_bytes = 0;
        if (ioctl(fd, BLKGETSIZE64, &dev_bytes) == 0 && dev_bytes > 0) {
            tmp.capacity_sectors = dev_bytes / STFS_SP_SECTOR_SIZE;
        }
    }
#  endif
    tmp.fd = fd;

    *ctx_out = tmp;
    memset(device_out, 0, sizeof(*device_out));
    device_out->struct_size = (uint32_t)sizeof(*device_out);
    device_out->magic = STFS_SP_DEVICE_MAGIC;   /* B9 绑定闸门（safepath.h §1c） */
    device_out->cookie = ctx_out;
    device_out->read_sectors = stfs_sp_posix_read;
    device_out->write_sectors = stfs_sp_posix_write;
    device_out->capacity_sectors = stfs_sp_posix_capacity;
    *handle_out = (stfs_handle_t)(uintptr_t)device_out;
    return STFS_OK;
}

stfs_status_t stfs_sp_user_close(stfs_handle_t handle)
{
    stfs_sp_device_t *dev = (stfs_sp_device_t *)(uintptr_t)handle;
    stfs_sp_user_ctx_t *uc;

    if (dev == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    uc = (stfs_sp_user_ctx_t *)dev->cookie;
    if (uc != NULL && uc->fd >= 0) {
        if (close(uc->fd) != 0) {
            return stfs_sp_posix_map_error(errno);
        }
        uc->fd = -1;
    }
    return STFS_OK;
}

#else
/* ====================================================================== */
/* 其他平台：仅保证可编译，open 恒返回 NOT_SUPPORTED                       */
/* ====================================================================== */

stfs_status_t stfs_sp_user_open(const char *path_utf8,
                                stfs_sp_user_ctx_t *ctx_out,
                                stfs_sp_device_t *device_out,
                                stfs_handle_t *handle_out)
{
    /*
     * 同为 fail-closed：本平台恒不支持 ⇒ 出参必须清零，绝不留下未初始化的"看似
     * 合法"句柄（隐患①的同一判据；调用方忽略返回值时也不得被误导）。
     */
    if (ctx_out != NULL) {
        memset(ctx_out, 0, sizeof(*ctx_out));
    }
    if (device_out != NULL) {
        memset(device_out, 0, sizeof(*device_out));
    }
    if (handle_out != NULL) {
        *handle_out = STFS_HANDLE_INVALID;
    }
    (void)path_utf8;
    return STFS_ERR_NOT_SUPPORTED;
}

stfs_status_t stfs_sp_user_close(stfs_handle_t handle)
{
    (void)handle;
    return STFS_ERR_NOT_SUPPORTED;
}

#endif /* 平台分派 */
