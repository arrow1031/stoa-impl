/* slice_dirrow_test.c —— QueryDirectory 行组装切片（机械抽取生产 StfsWinDirRowFill 原文）的 mock 回归。
 *
 * 判据（2026-12-20，vm-harvest：`Get-ChildItem` 的 CreationTime/LastAccessTime 恒 1601）：
 *   旧 StfsWinDirRowFill 把 CreationTime/LastAccessTime 硬编码 0（注释「库条目未提供」）；
 *   40 的 stfs_dir_entry_t 自 v1.31.4 起已带 created_ns/accessed_ns ⇒ 行里两格必须真填。
 * 钉住：
 *  A 目录/文件行：CreationTime==row.created_time、LastAccessTime==row.access_time、
 *    LastWriteTime==row.write_time、ChangeTime==row.write_time（modified_ns）；
 *  B 各类通用前缀一致（FileDirectory / FileBoth / FileIdExtd 共用前缀）；
 *  C `.`/`..` 零初始化行 ⇒ 四时间仍为 0（未设置不编）；
 *  D FileNamesInformation 不受影响（无时间字段）；
 *  E 小缓冲 ⇒ BUFFER_OVERFLOW + need；未知类 ⇒ INVALID_INFO_CLASS。
 * 牙的证明（run_slice_test --self-test m14）：把 CreationTime 改回硬编码 0 ⇒ A 组必红。
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef int32_t  NTSTATUS;
typedef uint32_t ULONG;
typedef uint16_t WCHAR;
typedef void    *PVOID;
typedef uint8_t *PUCHAR;
typedef struct { int64_t QuadPart; } LARGE_INTEGER;
typedef uint32_t FILE_INFORMATION_CLASS;

/* zig cc 的 UBSan 会对 &((T*)0)->f 直接 panic ⇒ 用编译器内建的常量偏移（与 WDK 宏同值）。 */
#define FIELD_OFFSET(t, f) ((size_t)__builtin_offsetof(t, f))
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define STATUS_SUCCESS               ((NTSTATUS)0x00000000L)
#define STATUS_BUFFER_OVERFLOW       ((NTSTATUS)0x80000005L)
#define STATUS_INVALID_INFO_CLASS    ((NTSTATUS)0xC0000003L)

enum {
    FileDirectoryInformation = 1,
    FileFullDirectoryInformation = 2,
    FileBothDirectoryInformation = 3,
    FileNamesInformation = 12,
    FileIdBothDirectoryInformation = 37,
    FileIdFullDirectoryInformation = 38,
    FileIdExtdDirectoryInformation = 60
};

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    WCHAR FileName[1];
} FILE_DIRECTORY_INFORMATION, *PFILE_DIRECTORY_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    uint32_t EaSize;
    WCHAR FileName[1];
} FILE_FULL_DIR_INFORMATION, *PFILE_FULL_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    uint32_t EaSize;
    uint8_t ShortNameLength;
    uint8_t pad[3];
    WCHAR ShortName[12];
    WCHAR FileName[1];
} FILE_BOTH_DIR_INFORMATION, *PFILE_BOTH_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    uint32_t EaSize;
    uint8_t ShortNameLength;
    uint8_t pad[3];
    WCHAR ShortName[12];
    LARGE_INTEGER FileId;
    WCHAR FileName[1];
} FILE_ID_BOTH_DIR_INFORMATION, *PFILE_ID_BOTH_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    uint32_t EaSize;
    LARGE_INTEGER FileId;
    WCHAR FileName[1];
} FILE_ID_FULL_DIR_INFORMATION, *PFILE_ID_FULL_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;
    uint32_t EaSize;
    uint32_t ReparsePointTag;
    struct { uint8_t Identifier[16]; } FileId;
    WCHAR FileName[1];
} FILE_ID_EXTD_DIR_INFORMATION, *PFILE_ID_EXTD_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    uint32_t FileNameLength;
    WCHAR FileName[1];
} FILE_NAMES_INFORMATION, *PFILE_NAMES_INFORMATION;

static NTSTATUS StfsWinUnknownInfoClass(void) { return STATUS_INVALID_INFO_CLASS; }

typedef int64_t LONGLONG;
/* 生产侧定义在 stfs_win.c（函数之前）；切片只抽函数 ⇒ mock 提供同名行结构（字段与生产逐字一致）。 */
typedef struct STFS_WIN_DIRROW {
    ULONG         file_index;
    LARGE_INTEGER write_time;
    LARGE_INTEGER created_time;
    LARGE_INTEGER access_time;
    uint64_t      end_of_file;
    ULONG         attrs;
    uint64_t      file_id;
    const WCHAR  *name;
    ULONG         name_bytes;
} STFS_WIN_DIRROW;

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_dirrow.inc"
#endif
#include SLICE_INC_FILE

static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

#define CT  ((int64_t)132000000000000000LL)
#define AT  ((int64_t)133000000000000000LL)
#define WT  ((int64_t)134000000000000000LL)

int main(void)
{
    static unsigned char buf[512];
    static const WCHAR nm[4] = { 'd', 't', 'm', 'x' };
    STFS_WIN_DIRROW r;
    PFILE_DIRECTORY_INFORMATION o;
    ULONG need = 0u;
    NTSTATUS rc;

    printf("== dirrow：QueryDirectory 行时间（生产原文 StfsWinDirRowFill）==\n");
    memset(&r, 0, sizeof(r));
    r.file_index = 7u;
    r.created_time.QuadPart = CT;
    r.access_time.QuadPart = AT;
    r.write_time.QuadPart = WT;
    r.end_of_file = 12345ull;
    r.attrs = 0x20u;
    r.file_id = 99ull;
    r.name = nm;
    r.name_bytes = (ULONG)sizeof(nm);

    memset(buf, 0xAA, sizeof(buf));
    rc = StfsWinDirRowFill(FileDirectoryInformation, buf, sizeof(buf), &r, &need);
    CHECK(rc == STATUS_SUCCESS, "A FileDirectoryInformation 成功");
    o = (PFILE_DIRECTORY_INFORMATION)buf;
    CHECK(o->CreationTime.QuadPart == CT, "A CreationTime 取 row.created_time（不再硬编码 0）");
    CHECK(o->LastAccessTime.QuadPart == AT, "A LastAccessTime 取 row.access_time（不再硬编码 0）");
    CHECK(o->LastWriteTime.QuadPart == WT, "A LastWriteTime 取 row.write_time");
    CHECK(o->ChangeTime.QuadPart == WT, "A ChangeTime 取 modified_ns（= write_time）");
    CHECK(o->AllocationSize.QuadPart == 0, "A AllocationSize 仍如实 0");
    CHECK(o->EndOfFile.QuadPart == 12345, "A EndOfFile 取 size_bytes");
    CHECK(o->FileAttributes == 0x20u, "A FileAttributes 透传");
    CHECK(o->FileNameLength == (ULONG)sizeof(nm), "A FileNameLength=name_bytes");
    CHECK(memcmp((unsigned char *)buf + FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName[0]), nm, sizeof(nm)) == 0,
          "A 名字写在 FileName 偏移处");
    CHECK(need == (ULONG)(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName[0]) + sizeof(nm)), "A need 准确");

    /* B：共用前缀的另外两类（模拟 Get-ChildItem 实际用的 FileIdExtd 与 Both） */
    memset(buf, 0xAA, sizeof(buf));
    rc = StfsWinDirRowFill(FileBothDirectoryInformation, buf, sizeof(buf), &r, &need);
    o = (PFILE_DIRECTORY_INFORMATION)buf;
    CHECK(rc == STATUS_SUCCESS && o->CreationTime.QuadPart == CT && o->LastAccessTime.QuadPart == AT &&
          o->LastWriteTime.QuadPart == WT && o->ChangeTime.QuadPart == WT,
          "B FileBothDirectoryInformation 四时间同来源");
    memset(buf, 0xAA, sizeof(buf));
    rc = StfsWinDirRowFill(FileIdExtdDirectoryInformation, buf, sizeof(buf), &r, &need);
    o = (PFILE_DIRECTORY_INFORMATION)buf;
    CHECK(rc == STATUS_SUCCESS && o->CreationTime.QuadPart == CT && o->LastAccessTime.QuadPart == AT &&
          o->LastWriteTime.QuadPart == WT && o->ChangeTime.QuadPart == WT,
          "B FileIdExtdDirectoryInformation 四时间同来源");

    /* C：零初始化行（生产侧的 . / .. 合成行）⇒ 四时间如实 0，不编 */
    {
        STFS_WIN_DIRROW z;
        memset(&z, 0, sizeof(z));
        z.attrs = 0x10u;
        z.name = nm;
        z.name_bytes = 2u;
        memset(buf, 0xAA, sizeof(buf));
        rc = StfsWinDirRowFill(FileDirectoryInformation, buf, sizeof(buf), &z, &need);
        o = (PFILE_DIRECTORY_INFORMATION)buf;
        CHECK(rc == STATUS_SUCCESS && o->CreationTime.QuadPart == 0 && o->LastAccessTime.QuadPart == 0 &&
              o->LastWriteTime.QuadPart == 0 && o->ChangeTime.QuadPart == 0,
              "C 零行（. / ..）四时间如实 0");
    }

    /* D：FileNamesInformation 不走时间前缀 */
    {
        PFILE_NAMES_INFORMATION fno;
        memset(buf, 0xAA, sizeof(buf));
        rc = StfsWinDirRowFill(FileNamesInformation, buf, sizeof(buf), &r, &need);
        fno = (PFILE_NAMES_INFORMATION)buf;
        CHECK(rc == STATUS_SUCCESS && fno->FileIndex == 7u && fno->FileNameLength == (ULONG)sizeof(nm),
              "D FileNamesInformation 仍按原样填 FileIndex/长度");
    }

    /* E：小缓冲 / 未知类 */
    need = 0u;
    rc = StfsWinDirRowFill(FileDirectoryInformation, buf, 8u, &r, &need);
    CHECK(rc == STATUS_BUFFER_OVERFLOW && need == (ULONG)(FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName[0]) + sizeof(nm)),
          "E 小缓冲 ⇒ BUFFER_OVERFLOW + need（不改语义）");
    rc = StfsWinDirRowFill(999u, buf, sizeof(buf), &r, &need);
    CHECK(rc == STATUS_INVALID_INFO_CLASS, "E 未知类 ⇒ INVALID_INFO_CLASS");

    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}