/* slice_errcode_test.c —— 错误码映射切片（#14）的判据：跑的是 stfs_win.c 的**生产原文**。
 *
 * 判据（每条都可判死；对照 docs/ERRCODE-MAP-2026-12-09.md）：
 *   A 码值冻结：52 个 STFS_ERR_* 的数值与冻结表逐值一致（改 stfs.h 的数值 ⇒ 红）；
 *   B 52 行判定表：行数 52、每码恰好一行、无重复无遗漏；
 *   C 归属：每码的组号与判定表一致（不存在「未定」）；
 *   D 对外码：改前已映射的 24 个里 **22 个逐字不变 + 2 个本票改判**（-25/-21），新增 28 个按表；
 *   E 走 default 的数量：52 个码逐个调用，default 增量必须为 0（改前是 28）；
 *   F 域外码（表里没有的码）照旧回 UNSUCCESSFUL，但必须计数 + 留原码；
 *   G keep 不变式：keep=1 ⇔ 该码的对外码与别的码共用（信息不丢的最小条件）；
 *   G2 **零线索码禁令**：表内 52 个码**没有一个**可以回 0xC0000001（它只留给表外码）；
 *   H ★还原原始码：造一条走「合并映射」的错误 ⇒ drain ⇒ 从**事件日志条目**里读回原始库码；
 *   I 次数聚合：同一个码连续 N 次只写 1 条日志、次数=N；重复 drain 不重复写；
 *   J IRQL 护栏：非 PASSIVE 不写日志、次数不丢；
 *   K 分配失败：次数还回去，不静默丢；
 *   L -130（写已成功）按成功回，但仍进遥测（bug 计分板）；
 *   M -90 对外是 STATUS_LOG_FILE_FULL 且 g_status_map_last_rc == -90（CREATE 侧回收判据的新输入；
 *     判据本身改成认这个码，两处的一致性由 run_errcode_test.py 的消费者闸门钉住）；
 *   N 未知码通道（永久报警器）：表外码 ⇒ 调用方 0xC0000001 + 事件日志 **UNMAPPED** 位 +
 *     g_errb_unk_n 计数；**不作全局 0 断言**，只要求测试输出看得见「出现了哪些未知码」。
 *
 * 工具链：zig cc（见 run_errcode_test.py）。切片由 gen_slice.py errcode **机械抽取**，勿手改。
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef int32_t  stfs_status_t;
typedef long     LONG;
typedef int32_t  NTSTATUS;
typedef uint32_t ULONG;
typedef uint16_t USHORT;
typedef unsigned char UCHAR;
typedef unsigned short WCHAR;
typedef unsigned long long ULONGLONG;
typedef int BOOLEAN;
typedef void *PVOID;
#define VOID void
#define TRUE 1
#define FALSE 0

/* NTSTATUS 值：与 WDK ntstatus.h 逐值一致（本机实测见 docs/ERRCODE-MAP-2026-12-09.md 附录）。 */
#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000L)
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001L)
#define STATUS_INVALID_HANDLE           ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000DL)
#define STATUS_ACCESS_DENIED            ((NTSTATUS)0xC0000022L)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)0xC0000023L)
#define STATUS_OBJECT_NAME_INVALID      ((NTSTATUS)0xC0000033L)
#define STATUS_OBJECT_NAME_NOT_FOUND    ((NTSTATUS)0xC0000034L)
#define STATUS_OBJECT_NAME_COLLISION    ((NTSTATUS)0xC0000035L)
#define STATUS_FILE_LOCK_CONFLICT       ((NTSTATUS)0xC0000054L)
#define STATUS_REVISION_MISMATCH        ((NTSTATUS)0xC0000059L)
#define STATUS_DISK_FULL                ((NTSTATUS)0xC000007FL)
#define STATUS_MEDIA_WRITE_PROTECTED    ((NTSTATUS)0xC00000A2L)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)0xC00000A3L)
#define STATUS_DEVICE_BUSY              ((NTSTATUS)0x80000011L)
#define STATUS_IO_TIMEOUT               ((NTSTATUS)0xC00000B5L)
#define STATUS_FILE_IS_A_DIRECTORY      ((NTSTATUS)0xC00000BAL)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BBL)
#define STATUS_NOT_SAME_DEVICE          ((NTSTATUS)0xC00000D4L)
#define STATUS_INTERNAL_ERROR           ((NTSTATUS)0xC00000E5L)
#define STATUS_DIRECTORY_NOT_EMPTY      ((NTSTATUS)0xC0000101L)
#define STATUS_FILE_CORRUPT_ERROR       ((NTSTATUS)0xC0000102L)
#define STATUS_NOT_A_DIRECTORY          ((NTSTATUS)0xC0000103L)
#define STATUS_INVALID_DEVICE_STATE     ((NTSTATUS)0xC0000184L)
#define STATUS_LOG_FILE_FULL            ((NTSTATUS)0xC0000188L)
#define STATUS_TRANSACTION_ABORTED      ((NTSTATUS)0xC000020FL)
#define STATUS_VOLUME_DISMOUNTED        ((NTSTATUS)0xC000026EL)
#define STATUS_QUOTA_EXCEEDED           ((NTSTATUS)0xC0000044L)
#define STATUS_VOLUME_DIRTY             ((NTSTATUS)0xC0000806L)
/* 2026-12-09 细码：值逐个与 WDK ntstatus.h 核对过（10.0.26100.0\shared），Win32 映射用
 * RtlNtStatusToDosError 在本机实测（见 docs/ERRCODE-MAP-2026-12-09.md 的「副作用依据」列）。 */
#define STATUS_NAME_TOO_LONG            ((NTSTATUS)0xC0000106L) /* Win32 206 */
#define STATUS_OBJECT_PATH_SYNTAX_BAD   ((NTSTATUS)0xC000003BL) /* Win32 161 */
#define STATUS_NO_LOG_SPACE             ((NTSTATUS)0xC000017DL) /* Win32 1019 */
#define STATUS_DISK_CORRUPT_ERROR       ((NTSTATUS)0xC0000032L) /* Win32 1393 */
#define STATUS_SHARING_VIOLATION        ((NTSTATUS)0xC0000043L) /* Win32 32 */
#define STATUS_INFO_LENGTH_MISMATCH     ((NTSTATUS)0xC0000004L) /* Win32 24 */
#define STATUS_INVALID_OFFSET_ALIGNMENT ((NTSTATUS)0xC0000474L) /* Win32 327 */
#define STATUS_DATA_CHECKSUM_ERROR      ((NTSTATUS)0xC0000470L) /* Win32 323 */
/* v1.31.1（任务 158）：锁面两枚新对外码（值经本机 ntstatus.h 核对）。 */
#define STATUS_NOT_LOCKED               ((NTSTATUS)0xC000002AL) /* Win32 158 */
#define STATUS_RETRY                    ((NTSTATUS)0xC000022DL) /* Win32 1237 */

/* ---- 内核 API 的 mock（只做切片要用的那几件；语义必须与真实现一致） ---- */
#define PASSIVE_LEVEL 0
static int g_irql = PASSIVE_LEVEL;
static int KeGetCurrentIrql(void) { return g_irql; }
#define RtlZeroMemory(p, n) memset((p), 0, (n))
static LONG InterlockedIncrement(volatile LONG *p) { return ++*p; }
static LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG o = *p; *p = v; return o; }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG x, LONG y)
{ LONG o = *p; if (o == y) { *p = x; } return o; }
static LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { LONG o = *p; *p += v; return o; }
static int g_diag_key_calls;
static void StfsWinDiagFlushKey(const WCHAR *name, ULONG v) { (void)name; (void)v; g_diag_key_calls++; }

/* task-193：配额拒绝计数（生产里定义在 errcode 切片**之外**；这里只让切片编得过）。
 *   语义：-71 的唯一漏斗自增；本切片判的是**映射**（-71 → STATUS_QUOTA_EXCEEDED），不判计数。 */
static void StfsWinQuotaNoteReject(void) { }

/* 生产文件里在切片之外的全局（本切片引用它们）：语义与驱动一致。 */
static volatile LONG g_status_map_last_rc = 0;  /* 最后一次从库回来的失败码 */
static volatile LONG g_status_map_default_n = 0;/* 走到 default 的次数 */
/* 未知码来源指纹（生产里定义在 errcode 段之外、由分派器/FnMark 写）：语义与驱动一致。 */
static volatile LONG g_errb_cur_major = 0xFF;   /* 当前 IRP 主功能号（0xFF = 无上下文）*/
static volatile LONG g_errb_cur_fn = 0;         /* 当前处理函数编号 */
typedef union MOCK_LARGE_INTEGER { struct { ULONG LowPart; LONG HighPart; }; long long QuadPart; }
    LARGE_INTEGER, *PLARGE_INTEGER;
/* 与生产一致：用 *Precise 变体（共享导入库只导出它）；值随便给一个非 0 的 1601-based 计数。 */
static void KeQuerySystemTimePrecise(PLARGE_INTEGER t) { t->QuadPart = 0x01DC1234567890ABLL; }

typedef struct MOCK_DRIVER_OBJECT { int dummy; } MOCK_DRIVER_OBJECT;
typedef MOCK_DRIVER_OBJECT *PDRIVER_OBJECT;
static MOCK_DRIVER_OBJECT g_drv_obj;
static PDRIVER_OBJECT g_stfs_driver_object = &g_drv_obj;

/* IO_ERROR_LOG_PACKET：**按 x64 的真实布局**（wdm.h）。下面两条断言把假设钉死，
 * 布局一变就红 —— 事件日志的解码依赖 DumpData 的偏移。 */
typedef struct MOCK_IO_ERROR_LOG_PACKET {
    UCHAR    MajorFunctionCode;
    UCHAR    RetryCount;
    USHORT   DumpDataSize;
    USHORT   NumberOfStrings;
    USHORT   StringOffset;
    USHORT   EventCategory;
    NTSTATUS ErrorCode;
    ULONG    UniqueErrorValue;
    NTSTATUS FinalStatus;
    ULONG    SequenceNumber;
    ULONG    IoControlCode;
    struct { long long QuadPart; } DeviceOffset;
    ULONG    DumpData[1];
} IO_ERROR_LOG_PACKET, *PIO_ERROR_LOG_PACKET;

#define MOCK_PKT_MAX 8
static unsigned char  g_pktbuf[MOCK_PKT_MAX][128];
static UCHAR          g_pktsz[MOCK_PKT_MAX];
static int            g_pkt_n;      /* 已分配 */
static int            g_pkt_written;/* 已写进日志 */
static int            g_alloc_fail;

static PVOID IoAllocateErrorLogEntry(PVOID obj, UCHAR sz)
{
    (void)obj;
    if (g_alloc_fail != 0 || g_pkt_n >= MOCK_PKT_MAX) { return NULL; }
    memset(g_pktbuf[g_pkt_n], 0, sizeof(g_pktbuf[0]));
    g_pktsz[g_pkt_n] = sz;
    g_pkt_n++;
    return g_pktbuf[g_pkt_n - 1];
}
static void IoWriteErrorLogEntry(PVOID ent) { (void)ent; g_pkt_written++; }

static void cap_reset(void)
{
    memset(g_pktbuf, 0, sizeof(g_pktbuf));
    memset(g_pktsz, 0, sizeof(g_pktsz));
    g_pkt_n = 0; g_pkt_written = 0; g_alloc_fail = 0;
}
static IO_ERROR_LOG_PACKET *cap_pkt(int i) { return (IO_ERROR_LOG_PACKET *)g_pktbuf[i]; }

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_errcode.inc"
#endif
#ifndef CODES_INC_FILE
#define CODES_INC_FILE "errcode_codes.inc"
#endif

/* 库错误码：由 run_errcode_test.py 从 fs-api-design/stfs.h **机械生成**（不手抄，避免漂移）。 */
#include CODES_INC_FILE

/* 生产原文（组表 + 映射 switch + 遥测 + 事件日志）。 */
#include SLICE_INC_FILE

static int g_checks, g_fail;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

/* ---- 冻结表：55 个码的**期望**（码值 / 组号 / 对外码 / 改前已映射 / 本票改判；v1.31.1 起 52 → 55） ---- */
typedef struct EXP {
    const char *name;
    stfs_status_t rc;
    NTSTATUS st;
    ULONG grp;
    int pre;        /* 1 = 改前已显式映射（24 个），0 = 本票新增（31 个；v1.31.1 再 +3） */
    int chg;        /* 1 = 本票**改判**了对外码（只允许 -25/-21 两个，见判定表） */
} EXP;

static const EXP g_exp[] = {
    /* —— 改前已映射的 24 个：22 个逐字不变 + 2 个本票改判（chg=1） —— */
    { "STFS_ERR_NOT_FOUND",                   STFS_ERR_NOT_FOUND,                   STATUS_OBJECT_NAME_NOT_FOUND, STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_ALREADY_EXISTS",              STFS_ERR_ALREADY_EXISTS,              STATUS_OBJECT_NAME_COLLISION, STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_NOT_DIR",                     STFS_ERR_NOT_DIR,                     STATUS_NOT_A_DIRECTORY,       STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_IS_DIR",                      STFS_ERR_IS_DIR,                      STATUS_FILE_IS_A_DIRECTORY,   STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_DIR_NOT_EMPTY",               STFS_ERR_DIR_NOT_EMPTY,               STATUS_DIRECTORY_NOT_EMPTY,   STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_NAME_INVALID",                STFS_ERR_NAME_INVALID,                STATUS_OBJECT_NAME_INVALID,   STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_NAME_CONFLICT",               STFS_ERR_NAME_CONFLICT,               STATUS_OBJECT_NAME_COLLISION, STFS_WIN_SGRP_NAME,   1, 0 },
    { "STFS_ERR_PATH_TOO_LONG",               STFS_ERR_PATH_TOO_LONG,               STATUS_NAME_TOO_LONG,         STFS_WIN_SGRP_NAME,   1, 1 },
    { "STFS_ERR_INVALID_PATH",                STFS_ERR_INVALID_PATH,                STATUS_OBJECT_PATH_SYNTAX_BAD,STFS_WIN_SGRP_NAME,   1, 1 },
    { "STFS_ERR_INVALID_HANDLE",              STFS_ERR_INVALID_HANDLE,              STATUS_INVALID_HANDLE,        STFS_WIN_SGRP_ARG,    1, 0 },
    { "STFS_ERR_INVALID_ARG",                 STFS_ERR_INVALID_ARG,                 STATUS_INVALID_PARAMETER,     STFS_WIN_SGRP_ARG,    1, 0 },
    { "STFS_ERR_BUFFER_TOO_SMALL",            STFS_ERR_BUFFER_TOO_SMALL,            STATUS_BUFFER_TOO_SMALL,      STFS_WIN_SGRP_ARG,    1, 0 },
    { "STFS_ERR_ACCESS_DENIED",               STFS_ERR_ACCESS_DENIED,               STATUS_ACCESS_DENIED,         STFS_WIN_SGRP_AUTH,   1, 0 },
    { "STFS_ERR_READ_ONLY",                   STFS_ERR_READ_ONLY,                   STATUS_MEDIA_WRITE_PROTECTED, STFS_WIN_SGRP_RO,     1, 0 },
    { "STFS_ERR_NO_SPACE",                    STFS_ERR_NO_SPACE,                    STATUS_DISK_FULL,             STFS_WIN_SGRP_SPACE,  1, 0 },
    { "STFS_ERR_QUOTA_EXCEEDED",              STFS_ERR_QUOTA_EXCEEDED,              STATUS_QUOTA_EXCEEDED,        STFS_WIN_SGRP_SPACE,  1, 0 },
    { "STFS_ERR_NOT_SUPPORTED",               STFS_ERR_NOT_SUPPORTED,               STATUS_NOT_SUPPORTED,         STFS_WIN_SGRP_VER,    1, 0 },
    { "STFS_ERR_VERSION_MISMATCH",            STFS_ERR_VERSION_MISMATCH,            STATUS_REVISION_MISMATCH,     STFS_WIN_SGRP_VER,    1, 0 },
    { "STFS_ERR_ABI_MISMATCH",                STFS_ERR_ABI_MISMATCH,                STATUS_REVISION_MISMATCH,     STFS_WIN_SGRP_VER,    1, 0 },
    { "STFS_ERR_CORRUPT",                     STFS_ERR_CORRUPT,                     STATUS_FILE_CORRUPT_ERROR,    STFS_WIN_SGRP_DATA,   1, 0 },
    { "STFS_ERR_RECOVERY_REQUIRED",           STFS_ERR_RECOVERY_REQUIRED,           STATUS_VOLUME_DIRTY,          STFS_WIN_SGRP_VOL,    1, 0 },
    { "STFS_ERR_NOT_READY",                   STFS_ERR_NOT_READY,                   STATUS_DEVICE_NOT_READY,      STFS_WIN_SGRP_VOL,    1, 0 },
    { "STFS_ERR_BUSY",                        STFS_ERR_BUSY,                        STATUS_DEVICE_BUSY,           STFS_WIN_SGRP_VOL,    1, 0 },
    { "STFS_ERR_TIMEOUT",                     STFS_ERR_TIMEOUT,                     STATUS_IO_TIMEOUT,            STFS_WIN_SGRP_VOL,    1, 0 },
    /* —— 本票新增的 31 个（与 docs/ERRCODE-MAP-2026-12-09.md 逐行对应；v1.31.1 锁面 +3） —— */
    { "STFS_ERR_CROSS_VOLUME",                STFS_ERR_CROSS_VOLUME,                STATUS_NOT_SAME_DEVICE,       STFS_WIN_SGRP_NAME,   0, 0 },
    { "STFS_ERR_INVALID_ENVELOPE",            STFS_ERR_INVALID_ENVELOPE,            STATUS_INVALID_PARAMETER,     STFS_WIN_SGRP_ARG,    0, 0 },
    { "STFS_ERR_ALIGN_INVALID",               STFS_ERR_ALIGN_INVALID,               STATUS_INVALID_OFFSET_ALIGNMENT,STFS_WIN_SGRP_ARG,    0, 0 },
    { "STFS_ERR_IS_CONTAINED",                STFS_ERR_IS_CONTAINED,                STATUS_ACCESS_DENIED,         STFS_WIN_SGRP_ARG,    0, 0 },
    { "STFS_ERR_TXN_TOO_LARGE",               STFS_ERR_TXN_TOO_LARGE,               STATUS_INVALID_PARAMETER,     STFS_WIN_SGRP_ARG,    0, 0 },
    { "STFS_ERR_NOT_BOOT_VOLUME",             STFS_ERR_NOT_BOOT_VOLUME,             STATUS_ACCESS_DENIED,         STFS_WIN_SGRP_AUTH,   0, 0 },
    { "STFS_ERR_SUBJECT_FROZEN",              STFS_ERR_SUBJECT_FROZEN,              STATUS_ACCESS_DENIED,         STFS_WIN_SGRP_AUTH,   0, 0 },
    { "STFS_ERR_SUBJECT_UNKNOWN",             STFS_ERR_SUBJECT_UNKNOWN,             STATUS_ACCESS_DENIED,         STFS_WIN_SGRP_AUTH,   0, 0 },
    { "STFS_ERR_EMERGENCY_RESERVE_CONSUMED",  STFS_ERR_EMERGENCY_RESERVE_CONSUMED,  STATUS_DISK_FULL,             STFS_WIN_SGRP_SPACE,  0, 0 },
    { "STFS_ERR_CROSSFILE_REGION_FULL",       STFS_ERR_CROSSFILE_REGION_FULL,       STATUS_DISK_FULL,             STFS_WIN_SGRP_SPACE,  0, 0 },
    { "STFS_ERR_JOURNAL_FULL",                STFS_ERR_JOURNAL_FULL,                STATUS_LOG_FILE_FULL,         STFS_WIN_SGRP_SPACE,  0, 0 },
    { "STFS_ERR_DEVICE_WRITE_PROTECTED",      STFS_ERR_DEVICE_WRITE_PROTECTED,      STATUS_MEDIA_WRITE_PROTECTED, STFS_WIN_SGRP_RO,     0, 0 },
    { "STFS_ERR_NOT_MOUNTED",                 STFS_ERR_NOT_MOUNTED,                 STATUS_VOLUME_DISMOUNTED,     STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_ALREADY_MOUNTED",             STFS_ERR_ALREADY_MOUNTED,             STATUS_INVALID_DEVICE_STATE,  STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_LEDGER_PRIMARY_CORRUPT",      STFS_ERR_LEDGER_PRIMARY_CORRUPT,      STATUS_DISK_CORRUPT_ERROR,    STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_LEDGER_SECONDARY_CORRUPT",    STFS_ERR_LEDGER_SECONDARY_CORRUPT,    STATUS_DISK_CORRUPT_ERROR,    STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_VOLUME_LEASED",               STFS_ERR_VOLUME_LEASED,               STATUS_SHARING_VIOLATION,     STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED", STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED, STATUS_NO_LOG_SPACE,          STFS_WIN_SGRP_VOL,    0, 0 },
    { "STFS_ERR_DISTRIBUTION_PENDING",        STFS_ERR_DISTRIBUTION_PENDING,        STATUS_DEVICE_BUSY,           STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_SUBJECT_STALE",               STFS_ERR_SUBJECT_STALE,               STATUS_DEVICE_BUSY,           STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_INTEGRITY_UNCERTAIN",         STFS_ERR_INTEGRITY_UNCERTAIN,         STATUS_DATA_CHECKSUM_ERROR,   STFS_WIN_SGRP_DATA,   0, 0 },
    { "STFS_ERR_SAFEPATH_APPEND_UNCERTAIN",   STFS_ERR_SAFEPATH_APPEND_UNCERTAIN,   STATUS_DATA_CHECKSUM_ERROR,   STFS_WIN_SGRP_DATA,   0, 0 },
    { "STFS_ERR_STRUCT_SIZE_INVALID",         STFS_ERR_STRUCT_SIZE_INVALID,         STATUS_INFO_LENGTH_MISMATCH,  STFS_WIN_SGRP_VER,    0, 0 },
    { "STFS_ERR_TXN_ABORTED",                 STFS_ERR_TXN_ABORTED,                 STATUS_TRANSACTION_ABORTED,   STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_TXN_CONFLICT",                STFS_ERR_TXN_CONFLICT,                STATUS_FILE_LOCK_CONFLICT,    STFS_WIN_SGRP_TXN,    0, 0 },
    /* v1.31.1（任务 158）：锁面三个码。pre=0（本批新增）、chg=0（不是"改判"）。 */
    { "STFS_ERR_LOCK_CONFLICT",               STFS_ERR_LOCK_CONFLICT,               STATUS_FILE_LOCK_CONFLICT,    STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_LOCK_WOULD_BLOCK",            STFS_ERR_LOCK_WOULD_BLOCK,            STATUS_RETRY,                 STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_NOT_LOCKED",                  STFS_ERR_NOT_LOCKED,                  STATUS_NOT_LOCKED,            STFS_WIN_SGRP_TXN,    0, 0 },
    { "STFS_ERR_SAFEPATH_QUICK_RETRY_DONE",   STFS_ERR_SAFEPATH_QUICK_RETRY_DONE,   STATUS_SUCCESS,               STFS_WIN_SGRP_INTERNAL,0, 0 },
    { "STFS_ERR_SAFEPATH_DEPTH_EXCEEDED",     STFS_ERR_SAFEPATH_DEPTH_EXCEEDED,     STATUS_INTERNAL_ERROR,        STFS_WIN_SGRP_INTERNAL,0, 0 },
    { "STFS_ERR_SAFEPATH_FORBIDDEN",          STFS_ERR_SAFEPATH_FORBIDDEN,          STATUS_INTERNAL_ERROR,        STFS_WIN_SGRP_INTERNAL,0, 0 },
};
#define EXP_N ((int)(sizeof(g_exp) / sizeof(g_exp[0])))

/* 码值冻结表：宏（来自 stfs.h，机械生成） vs 期望数值。改数值 ⇒ 这一项红。 */
typedef struct FROZEN { const char *name; int32_t got; int32_t want; } FROZEN;
static const FROZEN g_frozen[] = {
    { "STFS_ERR_NOT_READY", STFS_ERR_NOT_READY, -1 },
    { "STFS_ERR_BUSY", STFS_ERR_BUSY, -2 },
    { "STFS_ERR_TIMEOUT", STFS_ERR_TIMEOUT, -3 },
    { "STFS_ERR_NOT_SUPPORTED", STFS_ERR_NOT_SUPPORTED, -4 },
    { "STFS_ERR_VERSION_MISMATCH", STFS_ERR_VERSION_MISMATCH, -5 },
    { "STFS_ERR_CORRUPT", STFS_ERR_CORRUPT, -6 },
    { "STFS_ERR_NOT_MOUNTED", STFS_ERR_NOT_MOUNTED, -7 },
    { "STFS_ERR_ALREADY_MOUNTED", STFS_ERR_ALREADY_MOUNTED, -8 },
    { "STFS_ERR_ABI_MISMATCH", STFS_ERR_ABI_MISMATCH, -10 },
    { "STFS_ERR_STRUCT_SIZE_INVALID", STFS_ERR_STRUCT_SIZE_INVALID, -11 },
    { "STFS_ERR_INVALID_ARG", STFS_ERR_INVALID_ARG, -20 },
    { "STFS_ERR_INVALID_PATH", STFS_ERR_INVALID_PATH, -21 },
    { "STFS_ERR_INVALID_ENVELOPE", STFS_ERR_INVALID_ENVELOPE, -22 },
    { "STFS_ERR_INVALID_HANDLE", STFS_ERR_INVALID_HANDLE, -23 },
    { "STFS_ERR_BUFFER_TOO_SMALL", STFS_ERR_BUFFER_TOO_SMALL, -24 },
    { "STFS_ERR_PATH_TOO_LONG", STFS_ERR_PATH_TOO_LONG, -25 },
    { "STFS_ERR_NAME_INVALID", STFS_ERR_NAME_INVALID, -26 },
    { "STFS_ERR_ALIGN_INVALID", STFS_ERR_ALIGN_INVALID, -27 },
    { "STFS_ERR_NOT_FOUND", STFS_ERR_NOT_FOUND, -40 },
    { "STFS_ERR_ALREADY_EXISTS", STFS_ERR_ALREADY_EXISTS, -41 },
    { "STFS_ERR_NOT_DIR", STFS_ERR_NOT_DIR, -42 },
    { "STFS_ERR_IS_DIR", STFS_ERR_IS_DIR, -43 },
    { "STFS_ERR_DIR_NOT_EMPTY", STFS_ERR_DIR_NOT_EMPTY, -44 },
    { "STFS_ERR_NAME_CONFLICT", STFS_ERR_NAME_CONFLICT, -45 },
    { "STFS_ERR_IS_CONTAINED", STFS_ERR_IS_CONTAINED, -46 },
    { "STFS_ERR_CROSS_VOLUME", STFS_ERR_CROSS_VOLUME, -47 },
    { "STFS_ERR_ACCESS_DENIED", STFS_ERR_ACCESS_DENIED, -60 },
    { "STFS_ERR_READ_ONLY", STFS_ERR_READ_ONLY, -61 },
    { "STFS_ERR_NOT_BOOT_VOLUME", STFS_ERR_NOT_BOOT_VOLUME, -62 },
    { "STFS_ERR_SUBJECT_FROZEN", STFS_ERR_SUBJECT_FROZEN, -63 },
    { "STFS_ERR_NO_SPACE", STFS_ERR_NO_SPACE, -70 },
    { "STFS_ERR_QUOTA_EXCEEDED", STFS_ERR_QUOTA_EXCEEDED, -71 },
    { "STFS_ERR_EMERGENCY_RESERVE_CONSUMED", STFS_ERR_EMERGENCY_RESERVE_CONSUMED, -72 },
    { "STFS_ERR_TXN_ABORTED", STFS_ERR_TXN_ABORTED, -80 },
    { "STFS_ERR_TXN_CONFLICT", STFS_ERR_TXN_CONFLICT, -81 },
    { "STFS_ERR_TXN_TOO_LARGE", STFS_ERR_TXN_TOO_LARGE, -82 },
    { "STFS_ERR_JOURNAL_FULL", STFS_ERR_JOURNAL_FULL, -90 },
    { "STFS_ERR_CROSSFILE_REGION_FULL", STFS_ERR_CROSSFILE_REGION_FULL, -91 },
    { "STFS_ERR_DISTRIBUTION_PENDING", STFS_ERR_DISTRIBUTION_PENDING, -92 },
    { "STFS_ERR_LEDGER_PRIMARY_CORRUPT", STFS_ERR_LEDGER_PRIMARY_CORRUPT, -100 },
    { "STFS_ERR_LEDGER_SECONDARY_CORRUPT", STFS_ERR_LEDGER_SECONDARY_CORRUPT, -101 },
    { "STFS_ERR_RECOVERY_REQUIRED", STFS_ERR_RECOVERY_REQUIRED, -102 },
    { "STFS_ERR_SUBJECT_STALE", STFS_ERR_SUBJECT_STALE, -110 },
    { "STFS_ERR_SUBJECT_UNKNOWN", STFS_ERR_SUBJECT_UNKNOWN, -111 },
    { "STFS_ERR_INTEGRITY_UNCERTAIN", STFS_ERR_INTEGRITY_UNCERTAIN, -120 },
    { "STFS_ERR_DEVICE_WRITE_PROTECTED", STFS_ERR_DEVICE_WRITE_PROTECTED, -121 },
    { "STFS_ERR_SAFEPATH_QUICK_RETRY_DONE", STFS_ERR_SAFEPATH_QUICK_RETRY_DONE, -130 },
    { "STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED", STFS_ERR_SAFEPATH_EVENT_LOG_EXHAUSTED, -131 },
    { "STFS_ERR_SAFEPATH_DEPTH_EXCEEDED", STFS_ERR_SAFEPATH_DEPTH_EXCEEDED, -132 },
    { "STFS_ERR_SAFEPATH_FORBIDDEN", STFS_ERR_SAFEPATH_FORBIDDEN, -133 },
    { "STFS_ERR_SAFEPATH_APPEND_UNCERTAIN", STFS_ERR_SAFEPATH_APPEND_UNCERTAIN, -134 },
    { "STFS_ERR_VOLUME_LEASED", STFS_ERR_VOLUME_LEASED, -135 },
    /* v1.31.1（任务 158）：锁面三个码的值冻结。取值的理由见 docs/ERRCODE-MAP-2026-12-09.md。 */
    { "STFS_ERR_NOT_LOCKED", STFS_ERR_NOT_LOCKED, -48 },
    { "STFS_ERR_LOCK_WOULD_BLOCK", STFS_ERR_LOCK_WOULD_BLOCK, -83 },
    { "STFS_ERR_LOCK_CONFLICT", STFS_ERR_LOCK_CONFLICT, -84 },
};
#define FROZEN_N ((int)(sizeof(g_frozen) / sizeof(g_frozen[0])))

/* ---- 小工具 ---- */
static LONG pend_sum(void)
{
    ULONG i;
    LONG s = 0;

    for (i = 0u; i < STFS_WIN_ERRROW_N; i++) { s += g_errb_pend[i]; }
    return s;
}
static BOOLEAN is_shared(stfs_status_t rc)
{
    NTSTATUS st = StfsWinStatusMap(rc);
    ULONG i;
    int same = 0;

    if (st == STATUS_SUCCESS) { return TRUE; }   /* 与 STFS_OK 无法区分 ⇒ 也算共用 */
    for (i = 0u; i < STFS_WIN_ERRROW_N; i++) {
        if (StfsWinStatusMap((stfs_status_t)g_errrows[i].rc) == st) { same++; }
    }
    return (BOOLEAN)(same > 1 ? TRUE : FALSE);
}
static LONG pend_of(stfs_status_t rc)
{
    ULONG i;

    for (i = 0u; i < STFS_WIN_ERRROW_N; i++) {
        if (g_errrows[i].rc == (int32_t)rc) { return g_errb_pend[i]; }
    }
    return -1;
}

/* 把当前积累的次数全部排空（判据各自从干净状态开始）。 */
static void drain_all(void)
{
    int guard = 0;

    do {
        cap_reset();
        g_irql = PASSIVE_LEVEL;
        StfsWinErrBeaconDrain();
    } while ((pend_sum() > 0 || g_errb_unk_pend > 0) && ++guard < 16);
    cap_reset();
}

int main(void)
{
    int i, bad, pre_n = 0, new_n = 0, chg_n = 0, zn = 0;
    ULONG k, keep_n = 0u;
    IO_ERROR_LOG_PACKET *p;

    printf("== 结构假设（事件日志解码依赖它）==\n");
    CHECK(sizeof(IO_ERROR_LOG_PACKET) == 48 && offsetof(IO_ERROR_LOG_PACKET, DumpData) == 40,
          "日志条目结构：sizeof/偏移与 wdm.h x64 一致");

    printf("== A 码值冻结（55 个 STFS_ERR_*）==\n");
    bad = 0;
    for (i = 0; i < FROZEN_N; i++) {
        if (g_frozen[i].got != g_frozen[i].want) {
            printf("  [INFO] 码值漂移：%s got=%ld want=%ld\n",
                   g_frozen[i].name, (long)g_frozen[i].got, (long)g_frozen[i].want);
            bad++;
        }
    }
    CHECK(FROZEN_N == 55 && bad == 0, "码值冻结：55 个 STFS_ERR_* 数值未变（v1.31.1 起 52 → 55）");

    printf("== B 判定表 55 行（不重不漏）==\n");
    bad = 0;
    for (i = 0; i < EXP_N; i++) {
        int seen = 0;

        for (k = 0u; k < STFS_WIN_ERRROW_N; k++) {
            if (g_errrows[k].rc == g_exp[i].rc) { seen++; }
        }
        if (seen != 1) {
            printf("  [INFO] %s 在表里出现 %d 次\n", g_exp[i].name, seen);
            bad++;
        }
    }
    CHECK(STFS_WIN_ERRROW_N == 55 && EXP_N == 55 && bad == 0, "判定表 55 行（不重不漏；v1.31.1 起 52 → 55）");

    printf("== C 归属：每码有组号，不存在「未定」==\n");
    bad = 0;
    for (i = 0; i < EXP_N; i++) {
        int found = 0;

        for (k = 0u; k < STFS_WIN_ERRROW_N; k++) {
            if (g_errrows[k].rc != g_exp[i].rc) { continue; }
            found = 1;
            if (g_errrows[k].grp != g_exp[i].grp) {
                printf("  [INFO] %s 组号 %lu，期望 %lu\n", g_exp[i].name,
                       (unsigned long)g_errrows[k].grp, (unsigned long)g_exp[i].grp);
                bad++;
            }
        }
        if (found == 0) { bad++; }
    }
    CHECK(bad == 0, "每码的组号与判定表一致（无「未定」）");

    printf("== D 对外码：改前 24 个（22 不变 + 2 改判）+ 新增 28 个按表 ==\n");
    bad = 0;
    for (i = 0; i < EXP_N; i++) {
        NTSTATUS got;

        if (g_exp[i].pre != 1 || g_exp[i].chg != 0) { continue; }
        pre_n++;
        got = StfsWinStatusMap(g_exp[i].rc);
        if (got != g_exp[i].st) {
            printf("  [INFO] %s 对外 0x%08lX，改前是 0x%08lX\n", g_exp[i].name,
                   (unsigned long)(uint32_t)got, (unsigned long)(uint32_t)g_exp[i].st);
            bad++;
        }
    }
    CHECK(bad == 0 && pre_n == 22, "改前已映射的 24 个：除本票改判的 2 个外逐字不变");
    bad = 0;
    for (i = 0; i < EXP_N; i++) {
        NTSTATUS got;

        if (g_exp[i].chg != 1) { continue; }
        chg_n++;
        got = StfsWinStatusMap(g_exp[i].rc);
        if (got != g_exp[i].st) {
            printf("  [INFO] %s 对外 0x%08lX，判定表是 0x%08lX\n", g_exp[i].name,
                   (unsigned long)(uint32_t)got, (unsigned long)(uint32_t)g_exp[i].st);
            bad++;
        }
    }
    CHECK(bad == 0 && chg_n == 2, "本票改判的 2 个（-25→NAME_TOO_LONG / -21→PATH_SYNTAX_BAD）按表");
    bad = 0;
    for (i = 0; i < EXP_N; i++) {
        NTSTATUS got;

        if (g_exp[i].pre != 0) { continue; }
        new_n++;
        got = StfsWinStatusMap(g_exp[i].rc);
        if (got != g_exp[i].st) {
            printf("  [INFO] %s 对外 0x%08lX，判定表是 0x%08lX\n", g_exp[i].name,
                   (unsigned long)(uint32_t)got, (unsigned long)(uint32_t)g_exp[i].st);
            bad++;
        }
    }
    CHECK(bad == 0 && new_n == 31, "本票新增 31 个码的对外码与判定表一致（v1.31.1 再 +3）");

    printf("== E 走 default 的数量（改前 28 / 目标 0）==\n");
    g_status_map_default_n = 0;
    for (i = 0; i < EXP_N; i++) { (void)StfsWinStatus(g_exp[i].rc); }
    printf("DEFAULT_COUNT_AFTER=%ld\n", (long)g_status_map_default_n);
    CHECK(g_status_map_default_n == 0, "55 个码都不走 default（改前 28 个）");
    drain_all();

    printf("== F 域外码（表里没有的码）==\n");
    g_status_map_default_n = 0;
    {
        NTSTATUS st = StfsWinStatus((stfs_status_t)-999);

        CHECK(st == STATUS_UNSUCCESSFUL && g_status_map_default_n == 1 &&
              g_errb_unk_pend > 0 && g_status_map_last_rc == -999,
              "域外码仍回 UNSUCCESSFUL、留原码、计数 +1");
    }
    CHECK(g_status_map_default_n == 1, "default 计数只统计域外码");
    drain_all();

    printf("== G keep 不变式（信息不丢的最小条件）==\n");
    bad = 0;
    for (k = 0u; k < STFS_WIN_ERRROW_N; k++) {
        int want = is_shared((stfs_status_t)g_errrows[k].rc) ? 1 : 0;

        if ((int)g_errrows[k].keep != want) {
            printf("  [INFO] rc=%ld keep=%lu，但「对外码共用」=%d\n", (long)g_errrows[k].rc,
                   (unsigned long)g_errrows[k].keep, want);
            bad++;
        }
        keep_n += g_errrows[k].keep;
    }
    CHECK(bad == 0, "keep 与对外码共用一致（信息不丢的最小条件）");
    printf("KEEP_ROWS=%lu\n", (unsigned long)keep_n);
    printf("SPECIFIC_ROWS=%lu\n", (unsigned long)(STFS_WIN_ERRROW_N - keep_n));

    printf("== H ★还原原始码：造一条合并映射的错误，从事件日志读回 ==\n");
    cap_reset();
    (void)StfsWinStatus(STFS_ERR_LEDGER_PRIMARY_CORRUPT);
    (void)StfsWinStatus(STFS_ERR_LEDGER_PRIMARY_CORRUPT);
    (void)StfsWinStatus(STFS_ERR_LEDGER_PRIMARY_CORRUPT);
    g_irql = PASSIVE_LEVEL;
    StfsWinErrBeaconDrain();
    p = (g_pkt_n > 0) ? cap_pkt(0) : NULL;
    CHECK(g_pkt_n == 1 && g_pkt_written == 1 && p != NULL &&
          p->UniqueErrorValue == (ULONG)(uint32_t)STFS_ERR_LEDGER_PRIMARY_CORRUPT,
          "事件日志能读回原始库码（合并映射的 -100）");
    CHECK(p != NULL && p->DumpData[0] == STFS_WIN_ERRB_MAGIC &&
          (p->DumpData[1] & 0xFFu) == STFS_WIN_SGRP_VOL &&
          (p->DumpData[1] >> 8) == STFS_WIN_ERRB_VER &&
          p->DumpData[2] == (ULONG)(uint32_t)STFS_ERR_LEDGER_PRIMARY_CORRUPT &&
          p->DumpData[3] == (ULONG)(uint32_t)STATUS_DISK_CORRUPT_ERROR &&
          p->FinalStatus == STATUS_DISK_CORRUPT_ERROR &&
          p->SequenceNumber >= 1u,
          "事件日志里的组号/对外码/版本/magic 都对得上（-100 ⇒ DISK_CORRUPT_ERROR 0xC0000032）");
    if (p != NULL) {
        printf("EVID pkt: rc=%ld final=0x%08lX group=%lu ver=%lu seal_times=%lu seq=%lu magic=0x%08lX\n",
               (long)(int32_t)p->UniqueErrorValue, (unsigned long)(uint32_t)p->FinalStatus,
               (unsigned long)(p->DumpData[1] & 0xFFu), (unsigned long)(p->DumpData[1] >> 8),
               (unsigned long)p->DumpData[4], (unsigned long)p->SequenceNumber,
               (unsigned long)p->DumpData[0]);
    }
    CHECK(p != NULL && p->DumpData[4] == 3u, "同码连续 N 次只写 1 条、次数=N");

    printf("== I 重复 drain 不重复写 ==\n");
    cap_reset();
    StfsWinErrBeaconDrain();
    CHECK(g_pkt_n == 0 && g_pkt_written == 0, "重复 drain 不重复写");

    printf("== J IRQL 护栏 ==\n");
    cap_reset();
    (void)StfsWinStatus(STFS_ERR_EMERGENCY_RESERVE_CONSUMED);   /* keep=1：有遥测 */
    g_irql = 2;   /* DISPATCH_LEVEL */
    StfsWinErrBeaconDrain();
    CHECK(g_pkt_n == 0, "IRQL 护栏：非 PASSIVE 不写日志");
    g_irql = PASSIVE_LEVEL;
    StfsWinErrBeaconDrain();
    CHECK(g_pkt_n == 1 && cap_pkt(0)->DumpData[2] == (ULONG)(uint32_t)STFS_ERR_EMERGENCY_RESERVE_CONSUMED,
          "IRQL 护栏：次数不丢（回到 PASSIVE 后补写）");

    printf("== K 分配失败：次数还回去 ==\n");
    cap_reset();
    (void)StfsWinStatus(STFS_ERR_DEVICE_WRITE_PROTECTED);
    g_alloc_fail = 1;
    StfsWinErrBeaconDrain();
    CHECK(g_pkt_n == 0 && g_errb_fail_n > 0 && pend_of(STFS_ERR_DEVICE_WRITE_PROTECTED) == 1,
          "分配失败：次数还回去、不静默");
    g_alloc_fail = 0;
    StfsWinErrBeaconDrain();
    CHECK(g_pkt_n == 1 && cap_pkt(0)->DumpData[2] == (ULONG)(uint32_t)STFS_ERR_DEVICE_WRITE_PROTECTED,
          "分配失败后下一轮补写（次数不丢）");

    printf("== L -130：写已成功，不许回失败，但必须留痕 ==\n");
    cap_reset();
    {
        NTSTATUS st = StfsWinStatus(STFS_ERR_SAFEPATH_QUICK_RETRY_DONE);

        CHECK(st == STATUS_SUCCESS && pend_of(STFS_ERR_SAFEPATH_QUICK_RETRY_DONE) == 1,
              "-130（写已成功）按成功回，但仍进遥测（bug 计分板）");
    }
    drain_all();

    printf("== M -90：CREATE 侧回收判据的输入（改为 LOG_FILE_FULL） ==\n");
    {
        NTSTATUS st = StfsWinStatus(STFS_ERR_JOURNAL_FULL);

        CHECK(st == STATUS_LOG_FILE_FULL && g_status_map_last_rc == STFS_ERR_JOURNAL_FULL,
              "-90 对外是 LOG_FILE_FULL(0xC0000188)，last_rc == -90（回收判据认这个码）");
    }

    printf("== G2 零线索码禁令：表内 55 个码没有一个回 0xC0000001 ==\n");
    {
        for (i = 0; i < EXP_N; i++) {
            if (StfsWinStatusMap(g_exp[i].rc) == STATUS_UNSUCCESSFUL) {
                printf("  [INFO] %s 对外是 0xC0000001（只知道原因却回零线索码）\n", g_exp[i].name);
                zn++;
            }
        }
        CHECK(zn == 0, "已知码零线索码行数 = 0（0xC0000001 只留给表外码）");
        printf("ZERO_CLUE_ROWS=%d\n", zn);
    }

    printf("== N 遥测只覆盖 keep=1 的码 ==\n");
    {
        LONG s0 = pend_sum();
        LONG u0 = g_errb_unk_pend;

        for (i = 0; i < EXP_N; i++) { (void)StfsWinStatus(g_exp[i].rc); }
        CHECK(pend_sum() - s0 == (LONG)keep_n && g_errb_unk_pend == u0,
              "遥测只覆盖 keep=1 的码（其余不进环）");
    }

    printf("== O 未知码通道（永久报警器，不断言全局为 0）==\n");
    drain_all();          /* 先把上段积累的次数排空，这一段只看 -999 自己 */
    cap_reset();
    {
        LONG u0 = g_errb_unk_n;
        LONG u1;

        g_errb_cur_major = 4;   /* IRP_MJ_WRITE */
        g_errb_cur_fn = 8;      /* FnMark：8 = Write */
        (void)StfsWinStatus((stfs_status_t)-999);
        g_irql = PASSIVE_LEVEL;
        StfsWinErrBeaconDrain();
        u1 = g_errb_unk_n;
        CHECK(g_pkt_n == 1 && cap_pkt(0)->UniqueErrorValue == (ULONG)(uint32_t)-999 &&
              cap_pkt(0)->FinalStatus == STATUS_UNSUCCESSFUL,
              "表外码：调用方拿到 0xC0000001（不假装成功）且原码进事件日志");
        CHECK((cap_pkt(0)->DumpData[1] & STFS_WIN_ERRB_UNMAPPED) != 0u,
              "表外码的事件日志带 UNMAPPED 标记位（DumpData[1] bit7）");
        CHECK(u1 - u0 == 1 && g_errb_unk_rpt_n > 0,
              "表外码计数 +1，且与「已写进日志的条数」分开记（可聚合看趋势）");
        CHECK(cap_pkt(0)->DumpData[5] == 4u && cap_pkt(0)->DumpData[6] == 8u,
              "来源指纹：事件日志带入口(WRITE=4) + 函数(Write=8)");
        CHECK(cap_pkt(0)->DumpData[7] != 0u,
              "来源指纹：带首次出现时间（UTC 100ns 低 32 位）");
    }

    printf("== P 已知路径只产生已知码（**窄判据**：只覆盖这 52 个已知码）==\n");
    {
        LONG u0 = g_errb_unk_n;

        for (i = 0; i < EXP_N; i++) { (void)StfsWinStatus(g_exp[i].rc); }
        CHECK(g_errb_unk_n == u0,
              "55 个已知码逐个调用 ⇒ 未知计数增量 = 0（已知路径不产生表外码）");
        printf("KNOWN_PATH_UNKNOWN_DELTA=%ld\n", (long)(g_errb_unk_n - u0));
    }

    /* ══ task-198（2026-12-16）：失败环 = **原码回传通道** ═══════════════════════════════
     * 人类口径 07:12「状态码要有能报出原码的窗口」+ 07:15「留 何时-什么错误码-形状简写 的 log，
     * 且做成可选开关」。判据按卡面四条：
     *   ① 开关关：零记录、零足迹；② 开关开：N 类错误逐条能对上（码/入口/形状/顺序）；
     *   ③ 环满：按环形覆盖，不增长；④ 查询面：两种读出一致，文本能被**独立解析器**判读。
     * 另加两条本仓口径的钉子：默认关的初值（变异成 1 ⇒ 红）、清空不动序号（单调账）。 */
    printf("== Q 失败环：结构 + 开关默认关 ==\n");
    CHECK(g_fring_on == 0,
          "开关初始值是 0（默认关）——与「诊断默认零写」同口径");
    CHECK(STFS_WIN_FRING_N == 32u && sizeof(STFS_WIN_FRING_ENT) == 32u &&
          sizeof(STFS_WIN_FRING_HDR) == 32u,
          "环是定长结构：32 槽 × 32 B（线格式不会悄悄变）");
    printf("FRING_DEFAULT_ON=%d\n", (int)g_fring_on);
    /* 一行一个 key=value：宿主解析器按「行内第一个 =」切，两个 key 挤一行会被读成一个串。 */
    printf("FRING_CAP=%u\n", (unsigned)STFS_WIN_FRING_N);
    printf("FRING_ENT_BYTES=%u\n", (unsigned)sizeof(STFS_WIN_FRING_ENT));
    printf("FRING_TEXT_MAX=%u\n", (unsigned)STFS_WIN_FRING_TEXT_MAX);

    printf("== R 开关关：零记录、零足迹（判据①）==\n");
    {
        int   dk0 = g_diag_key_calls;
        LONG  seq0 = g_fring_seq;
        LONG  over0 = g_fring_over;
        int   zero = 1;
        ULONG b;

        for (i = 0; i < EXP_N; i++) { (void)StfsWinStatus(g_exp[i].rc); }
        for (b = 0u; b < STFS_WIN_FRING_N; b++) {
            if (g_fring[b].seq != 0u || g_fring[b].seq2 != 0u ||
                g_fring[b].lib_rc != 0u || g_fring[b].out_st != (NTSTATUS)0) { zero = 0; }
        }
        CHECK(seq0 == g_fring_seq && over0 == g_fring_over && zero == 1,
              "开关关：55 个已知码逐个调用 ⇒ 环里一个字都没写（seq/over 不动）");
        CHECK(dk0 == g_diag_key_calls,
              "开关关：映射点没多写任何诊断键（零足迹）");
    }

    printf("== S 开关开：造 6 类错误 + 1 个表外码，逐条对得上（判据②）==\n");
    {
        static const stfs_status_t rc_set[6] = {
            STFS_ERR_NOT_LOCKED,                /* 专属：-48 → NOT_LOCKED */
            STFS_ERR_LOCK_CONFLICT,             /* 归族：-84 → FILE_LOCK_CONFLICT */
            STFS_ERR_TXN_CONFLICT,              /* 归族：-81 → 同一个 NTSTATUS（族内靠原码分）*/
            STFS_ERR_QUOTA_EXCEEDED,            /* 专属：-71 → QUOTA_EXCEEDED */
            STFS_ERR_CORRUPT,                   /* 专属：-6 → FILE_CORRUPT_ERROR */
            STFS_ERR_SAFEPATH_QUICK_RETRY_DONE, /* 特例：-130 按成功回，但仍进环 */
        };
        static const ULONG kind_set[7] = { 0u, 1u, 1u, 0u, 0u, 3u, 2u };
        STFS_WIN_FRING_ENT e;
        ULONG n;
        int   bad = 0;

        g_errb_cur_major = 8;   /* IRP_MJ_SET_INFORMATION（入口）*/
        g_errb_cur_fn = 6;      /* FnMark：6 = SetInfo（函数）*/
        StfsWinFailRingSet(1u); /* = FSCTL op=1（生产里由 StfsWinErrRingFsctl 调同一个函数）*/
        for (i = 0; i < 6; i++) { (void)StfsWinStatus(rc_set[i]); }
        (void)StfsWinStatus((stfs_status_t)-999);   /* 记录点②：表外码 */
        n = StfsWinFailRingCount();
        CHECK(n == 7u, "开关开：7 条错误 ⇒ 环里正好 7 条");
        for (k = 0u; k < n; k++) {
            if (StfsWinFailRingAt(k, &e) == 0) { bad++; continue; }
            if (e.seq != k + 1u) { bad++; }
            if (e.lib_rc != (ULONG)(uint32_t)((k < 6u) ? rc_set[k] : (stfs_status_t)-999)) { bad++; }
            if (e.out_st != ((k < 6u) ? StfsWinStatusMap(rc_set[k]) : STATUS_UNSUCCESSFUL)) { bad++; }
            if (((e.shape >> 20) & 0x3u) != kind_set[k]) { bad++; }
            if (((e.shape >> 16) & 0xFu) != e.grp) { bad++; }
            if ((e.shape & 0xFFu) != 8u || ((e.shape >> 8) & 0xFFu) != 6u) { bad++; }
        }
        CHECK(bad == 0, "原码/对外码/顺序/kind/形状（入口8·函数6）逐条对得上");
        {
            STFS_WIN_FRING_ENT ea;
            STFS_WIN_FRING_ENT eb;

            (void)StfsWinFailRingAt(1u, &ea);
            (void)StfsWinFailRingAt(2u, &eb);
            CHECK(ea.out_st == eb.out_st && ea.lib_rc != eb.lib_rc,
                  "归族族内可区分：-84 与 -81 对外码相同、环里的原码不同");
        }
        CHECK(StfsWinFailRingAt(6u, NULL) != 0 && StfsWinFailRingAt(7u, NULL) == 0,
              "表外码也进环（记录点②），且正好到第 7 条为止");
        printf("FRING_RECORDS_SWITCH_ON=%u\n", (unsigned)n);
    }

    printf("== T 环满：按环形覆盖，不增长（判据③）==\n");
    {
        ULONG j;
        STFS_WIN_FRING_ENT first;
        STFS_WIN_FRING_ENT last;
        ULONG n;

        for (j = 0u; j < STFS_WIN_FRING_N + 5u; j++) {
            (void)StfsWinStatus(STFS_ERR_TIMEOUT);
        }
        n = StfsWinFailRingCount();
        (void)StfsWinFailRingAt(0u, &first);
        (void)StfsWinFailRingAt(n - 1u, &last);
        CHECK(n == STFS_WIN_FRING_N, "环满后条数恒等于容量（不增长）");
        CHECK((ULONG)g_fring_seq == 7u + STFS_WIN_FRING_N + 5u,
              "序号单调：7 + 37 = 44（一条都没丢账）");
        CHECK((ULONG)g_fring_over == (ULONG)g_fring_seq - STFS_WIN_FRING_N,
              "覆盖次数 = 序号 - 容量（丢了几条一目了然）");
        /* 覆盖后的保留区间 = [seq - N + 1, seq]：44 - 32 + 1 = 13 ⇒ 环里是 seq 13..44，
         * 前 12 条被冲掉（与 FRING_OVER=12 是同一个事实的两种读法）。 */
        CHECK(first.seq == 13u && last.seq == 44u,
              "最旧的被覆盖：环里留下 seq 13..44（前 12 条被冲掉）");
        CHECK(sizeof(g_fring) == 1024u, "容器是定长静态数组（1 KiB）：不可能 OOM、不可能长");
        printf("FRING_SEQ=%u\n", (unsigned)g_fring_seq);
        printf("FRING_OVER=%u\n", (unsigned)g_fring_over);
        printf("FRING_N=%u\n", (unsigned)n);
    }

    printf("== U 查询面①：定长二进制（判据④）==\n");
    {
        static unsigned char bin[sizeof(STFS_WIN_FRING_HDR) +
                                 STFS_WIN_FRING_N * sizeof(STFS_WIN_FRING_ENT)];
        STFS_WIN_FRING_HDR *h = (STFS_WIN_FRING_HDR *)bin;
        STFS_WIN_FRING_ENT *ents = (STFS_WIN_FRING_ENT *)(h + 1);
        ULONG got = StfsWinFailRingFillBinary(bin, (ULONG)sizeof(bin));
        ULONG j;
        int   bad = 0;

        CHECK(got == (ULONG)sizeof(bin) && h->magic == STFS_WIN_FRING_MAGIC &&
              h->ver == STFS_WIN_FRING_VER && h->on == 1u && h->cap == STFS_WIN_FRING_N &&
              h->n == STFS_WIN_FRING_N && h->rsv == 0u,
              "头部自描述：magic/ver/on/cap=32/n=32 全部对得上");
        for (j = 0u; j < h->n; j++) {
            STFS_WIN_FRING_ENT e;

            if (StfsWinFailRingAt(j, &e) == 0) { bad++; continue; }
            if (memcmp(&e, &ents[j], sizeof(e)) != 0) { bad++; }
        }
        CHECK(bad == 0, "二进制读出与环内存逐字段一致（同一份数据，不另算一份）");
        CHECK(StfsWinFailRingFillBinary(bin, (ULONG)sizeof(bin) - 1u) == 0u,
              "缓冲差 1 字节 ⇒ 如实回 0（绝不给半截环）");
    }

    printf("== V 查询面②：可机读文本（判据④：独立解析器读回来必须一致）==\n");
    {
        static char txt[STFS_WIN_FRING_TEXT_MAX];
        ULONG n = StfsWinFailRingFillText(txt, (ULONG)sizeof(txt));
        char *p2;
        unsigned ver = 0u, on = 99u, cap = 0u, hn = 0u, hseq = 0u, hover = 0u;
        int   got_hdr;
        int   lines = 0, bad = 0;
        ULONG maxlen = 0u;

        CHECK(n > 0u && n < (ULONG)sizeof(txt), "文本读出成功且远小于 TEXT_MAX（不会被截断）");
        got_hdr = sscanf(txt, "FRING1 ver=%u on=%u cap=%u n=%u seq=%u over=%u",
                         &ver, &on, &cap, &hn, &hseq, &hover);
        CHECK(got_hdr == 6 && ver == STFS_WIN_FRING_VER && on == 1u &&
              cap == STFS_WIN_FRING_N && hn == STFS_WIN_FRING_N && hseq == (unsigned)g_fring_seq &&
              hover == (unsigned)g_fring_over,
              "头行可按固定文法解析（ver/on/cap/n/seq/over 六格都读得出来）");
        p2 = strchr(txt, 10);
        while (p2 != NULL && *(p2 + 1) != 0) {
            char *eol;
            size_t len;
            unsigned seq = 0u, grp = 0u, shape = 0u, kind = 0u;
            int      rc = 0;
            unsigned st = 0u;
            unsigned long long t = 0ull;
            int      got;
            STFS_WIN_FRING_ENT want;

            p2++;
            eol = strchr(p2, 10);
            if (eol == NULL) { break; }
            len = (size_t)(eol - p2);
            if (len > maxlen) { maxlen = (ULONG)len; }
            got = sscanf(p2, "E seq=%u time=0x%llx rc=%d st=0x%x grp=%u shape=0x%x kind=%u",
                         &seq, &t, &rc, &st, &grp, &shape, &kind);
            if (got != 7) { bad++; }
            if (StfsWinFailRingAt((ULONG)lines, &want) == 0) { bad++; }
            if (want.seq != seq || want.lib_rc != (ULONG)(uint32_t)rc ||
                (unsigned)want.out_st != st || want.grp != grp || want.shape != shape ||
                (ULONG)((want.shape >> 20) & 0x3u) != kind || want.time != (ULONGLONG)t) { bad++; }
            lines++;
            p2 = eol;
        }
        CHECK(bad == 0 && (ULONG)lines == hn,
              "文本逐行被独立解析器读回，与原码/对外码/形状/时间逐字段一致");
        CHECK(maxlen <= 120u, "单行长度 ≤ 120 字符（TEXT_MAX 的余量是算过的，不是拍的）");
        printf("FRING_TEXT_LINES=%d\n", lines);
        printf("FRING_TEXT_MAXLINE=%u\n", (unsigned)maxlen);
        CHECK(StfsWinFailRingFillText(txt, 64u) == 0u,
              "文本缓冲不够 ⇒ 如实回 0（不给半截文本）");
    }

    printf("== W 关回 + 清空（判据①的闭环）==\n");
    {
        LONG seq0 = g_fring_seq;

        StfsWinFailRingSet(0u);
        (void)StfsWinStatus(STFS_ERR_NOT_LOCKED);
        CHECK(g_fring_seq == seq0, "关回去以后不再记录（序号不再增长）");
        StfsWinFailRingReset();
        CHECK(StfsWinFailRingCount() == 0u && g_fring_over == 0 && g_fring_seq == seq0,
              "清空只清条目与覆盖计数，**不动序号**（单调账）");
    }
    /* 报警器可见性：**红的是「看不见」，不是「有未知码」**（人类 03:52）。
     * 所以这里只打印「本次出现未知码 N 个 + 列表」，N=0 也要打印出来。 */
    printf("UNKNOWN_SEEN=%ld\n", (long)g_errb_unk_n);
    printf("UNKNOWNS: total=%ld rpt=%ld codes=-999\n",
           (long)g_errb_unk_n, (long)g_errb_unk_rpt_n);

    printf("RESULT: %s checks=%d failed=%d\n", g_fail == 0 ? "PASS" : "FAIL", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
