/* mock_win_types.h -- 驱动切片 mock 的**共用类型层**（唯一来源）。
 *
 * 为什么有这个文件（2026-12-14 gate-sweep 定案，5 条切片同时红）：
 *   每条切片都在自己的 mock 里**手抄一份**「产品类型 + WDK 符号」。产品结构一加
 *   字段（fabc15b 给 FCB 加 declared_*、d63faa0 给 subject 加 gen），抄本不会自己
 *   跟——切片就从「测产品」退化成「测一份过期的抄本」。今晚的红是三种病：
 *     · selftest_driver_io      —— 抽取清单还要求已删除的 WinFsdSync（清单病）；
 *     · rw_position / run_slice —— FCB 抄本缺新字段（类型病，本文件治它）；
 *     · pnp / irpwait           —— WDK 符号（LARGE_INTEGER / LONG64 / P9 宏）缺（同一类型病）。
 *   所以把**跨切片共用**的那一层收成一处：
 *     · WDK 标量与常量/状态码（原来 5 个 mock 各抄一遍，值还有互相矛盾的）；
 *     · 产品公开面（fs-api-design/stfs.h：stfs_subject_t / stfs_status_t /
 *       stfs_handle_t / STFS_OK / STFS_ERR_*）——直接 include 真头，不再手抄；
 *     · 产品内部结构 STFS_WIN_FCB（字段名/顺序/类型与 stfs_win.c **逐字一致**）。
 *
 * 每个 mock 头只保留**它自己建模的**内核对象（IRP / DEVICE_OBJECT / KEVENT /
 * ERESOURCE / MDL / IO_STACK_LOCATION / STFS_WIN_DEV 的切片子集）——那些是
 * 「内核怎么响应」的行为模型，各切片刻意不同（share 要真 ERESOURCE 争用、io 要
 * 显式 IRP 记账、diag 要注册表面），不能共用。共用的是「产品长什么样」。
 *
 * 纪律：
 *   ① 产品加字段/常量 ⇒ 只改这里（+ 产品源码），**不要在 mock 里再抄一份**；
 *   ② STFS_WIN_FCB 下面的 static_assert 钉住 sizeof/关键偏移：改这里忘了改断言
 *      会编译期红，改产品忘了改这里会被 check_mock_types.py 点名（见文件尾）。
 */
#ifndef MOCK_WIN_TYPES_H
#define MOCK_WIN_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <wchar.h>      /* wchar_t：StfsWinDiagFlush 的键类型 */

/* 产品公开面：**唯一来源**是 fs-api-design/stfs.h（stfs_subject_t 40 B、
 * stfs_handle_t = uint64_t、STFS_OK/STFS_ERR_*、stfs_cursor_t 48 B …）。
 * 以前每个 mock 手抄 stfs_handle_t，pnp 抄成了 void*（真值 uint64_t）——这就是
 * 「抄本比产品更像产品」的反面例子。相对路径以本文件所在目录（verify/）为基准。 */
#include "../fs-api-design/stfs.h"

/* ============================ WDK 标量 ============================ */
typedef uint8_t   UCHAR, *PUCHAR;
typedef uint8_t   BOOLEAN, *PBOOLEAN;
typedef uint16_t  USHORT, *PUSHORT;
typedef uint16_t  WCHAR, *PWCHAR;
typedef const WCHAR *PCWSTR;
typedef const char  *PCSTR;
typedef uint32_t  ULONG, *PULONG;
typedef int32_t   LONG, *PLONG;
typedef int64_t   LONGLONG, *PLONGLONG;
typedef uint64_t  ULONGLONG;
typedef uint64_t  ULONG64, *PULONG64;
typedef int64_t   LONG64, *PLONG64;
typedef int64_t   LONG_PTR, *PLONG_PTR;
typedef uint64_t  ULONG_PTR, *PULONG_PTR;
typedef size_t    SIZE_T, *PSIZE_T;
typedef uint32_t  ACCESS_MASK, *PACCESS_MASK;
typedef int32_t   NTSTATUS, *PNTSTATUS;
typedef void     *PVOID, **PPVOID;
typedef void      VOID;
typedef void     *HANDLE, **PHANDLE;
typedef char     *PCHAR, **PPCHAR;
typedef uint8_t   KIRQL, *PKIRQL;
typedef ULONG_PTR KSPIN_LOCK, *PKSPIN_LOCK;
typedef void     *POBJECT_TYPE;
/* 注意：PVPB **不在**这里 —— 各切片的 VPB 是不同模型（io 当不透明 PVOID、pnp 要读
 * RealDevice/Flags/ReferenceCount），共用它会强行把两种模型粘在一起。 */

/* WDK 的这几样在真头里是枚举；mock 只需要「同类型同取值」，用标量 + 宏最省事，
 * 且不会因为两个 mock 各写一个 enum 而互相打架。 */
typedef uint32_t POOL_TYPE;
typedef uint32_t MODE;
typedef uint32_t KWAIT_REASON;
typedef uint32_t EVENT_TYPE;

/* ============================ 基本宏 ============================ */
#ifndef TRUE
#define TRUE  1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define RtlZeroMemory(p, n)       memset((p), 0, (n))
#define NT_SUCCESS(s)             (((NTSTATUS)(s)) >= 0)

#define PASSIVE_LEVEL  0
#define DISPATCH_LEVEL 2

#define IO_NO_INCREMENT      0
#define Executive            0
#define KernelMode           0
#define UserMode             1
#define NotificationEvent    0
#define SynchronizationEvent 1
#define NormalPagePriority   0

/* 池类型：值对 mock 无意义（ExAllocatePoolWithTag 只记账），取 WDK 真值以免
 * 两个 mock 一个写 0 一个写 1u 的分裂。 */
#define NonPagedPool 0u
#define PagedPool    1u

/* ============================ 状态码（WDK 真值） ============================
 * 以前 pnp 把 VOLUME_DISMOUNTED 写成 0xC0000265、rw 写成 0xC000026E，io 写对了；
 * create 把 FILE_IS_A_DIRECTORY / NOT_A_DIRECTORY 两个值写反。断言两侧都用宏，
 * 所以统一到真值不会改变任何判据的语义，只是让「同一个符号」真的同一个值。 */
#define STATUS_SUCCESS                    ((NTSTATUS)0x00000000L)
#define STATUS_PENDING                    ((NTSTATUS)0x00000103L)
#define STATUS_TIMEOUT                    ((NTSTATUS)0x00000102L)
#define STATUS_UNSUCCESSFUL               ((NTSTATUS)0xC0000001L)
#define STATUS_INVALID_HANDLE             ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER          ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_REQUEST     ((NTSTATUS)0xC0000010L)
#define STATUS_END_OF_FILE                ((NTSTATUS)0xC0000011L)
#define STATUS_MORE_PROCESSING_REQUIRED   ((NTSTATUS)0xC0000016L)
#define STATUS_ACCESS_DENIED              ((NTSTATUS)0xC0000022L)
#define STATUS_BUFFER_TOO_SMALL           ((NTSTATUS)0xC0000023L)
#define STATUS_OBJECT_NAME_INVALID        ((NTSTATUS)0xC0000033L)
#define STATUS_OBJECT_NAME_NOT_FOUND      ((NTSTATUS)0xC0000034L)
#define STATUS_OBJECT_NAME_COLLISION      ((NTSTATUS)0xC0000035L)
#define STATUS_UNRECOGNIZED_VOLUME        ((NTSTATUS)0xC000003BL)
#define STATUS_SHARING_VIOLATION          ((NTSTATUS)0xC0000043L)
#define STATUS_DELETE_PENDING             ((NTSTATUS)0xC0000056L)
#define STATUS_DISK_FULL                  ((NTSTATUS)0xC000007FL)
#define STATUS_INSUFFICIENT_RESOURCES     ((NTSTATUS)0xC000009AL)
#define STATUS_DEVICE_DATA_ERROR          ((NTSTATUS)0xC000009CL)
#define STATUS_MEDIA_WRITE_PROTECTED      ((NTSTATUS)0xC00000A2L)
#define STATUS_DEVICE_NOT_READY           ((NTSTATUS)0xC00000A3L)
#define STATUS_IO_TIMEOUT                 ((NTSTATUS)0xC00000B5L)
#define STATUS_FILE_IS_A_DIRECTORY        ((NTSTATUS)0xC00000BAL)
#define STATUS_NOT_SUPPORTED              ((NTSTATUS)0xC00000BBL)
#define STATUS_INVALID_USER_BUFFER        ((NTSTATUS)0xC00000E8L)
#define STATUS_DIRECTORY_NOT_EMPTY        ((NTSTATUS)0xC0000101L)
#define STATUS_NOT_A_DIRECTORY            ((NTSTATUS)0xC0000103L)
#define STATUS_NAME_TOO_LONG              ((NTSTATUS)0xC0000106L)
#define STATUS_INVALID_DEVICE_STATE       ((NTSTATUS)0xC0000184L)
#define STATUS_IO_DEVICE_ERROR            ((NTSTATUS)0xC0000185L)
#define STATUS_VOLUME_DISMOUNTED          ((NTSTATUS)0xC0000264L)
#define STATUS_DEVICE_BUSY                ((NTSTATUS)0x80000011L)

/* ============================ IRP / 设备 / IOCTL ============================ */
#define IRP_MJ_CREATE             0x00
#define IRP_MJ_CLOSE              0x02
#define IRP_MJ_READ               0x03
#define IRP_MJ_WRITE              0x04
#define IRP_MJ_FILE_SYSTEM_CONTROL 0x0d
#define IRP_MJ_DEVICE_CONTROL     0x0e
#define IRP_MJ_SHUTDOWN           0x10
#define IRP_MJ_CLEANUP            0x12
#define IRP_MJ_POWER              0x16
#define IRP_MJ_PNP                0x1b
#define IRP_MJ_MAXIMUM_FUNCTION   0x1b

#define IRP_MN_QUERY_REMOVE_DEVICE   0x01
#define IRP_MN_REMOVE_DEVICE         0x02
#define IRP_MN_CANCEL_REMOVE_DEVICE  0x03
#define IRP_MN_SURPRISE_REMOVAL      0x17

#define IRP_NOCACHE           0x00000001
#define IRP_READ_OPERATION    0x00000100
#define IRP_WRITE_OPERATION   0x00000200
#define IRP_PAGING_IO         2u
#define FO_SYNCHRONOUS_IO     2u

#define FILE_DEVICE_CD_ROM            0x00000002
#define FILE_DEVICE_DISK              0x00000007
#define FILE_DEVICE_DISK_FILE_SYSTEM  0x00000008

#define DO_BUFFERED_IO             0x00000004
#define DO_DIRECT_IO               0x00000010
#define SL_OVERRIDE_VERIFY_VOLUME  0x20u

#define METHOD_BUFFERED   0
#define METHOD_IN_DIRECT  1
#define METHOD_OUT_DIRECT 2
#define METHOD_NEITHER    3

#define IOCTL_DISK_GET_LENGTH_INFO     0x0007405C
#define IOCTL_DISK_GET_DRIVE_GEOMETRY  0x00070000
#define IOCTL_CDROM_GET_DRIVE_GEOMETRY 0x00024000

#define VPB_MOUNTED     0x0001
#define VPB_PERSISTENT  0x0004

/* 访问/共享位（与 WDK 同值）。 */
#define FILE_READ_DATA   0x0001u
#define FILE_WRITE_DATA  0x0002u
#define FILE_APPEND_DATA 0x0004u
#define FILE_READ_EA     0x0008u
#define FILE_WRITE_EA    0x0010u
#define FILE_EXECUTE     0x0020u
#define DELETE           0x00010000u
#define GENERIC_READ     0x80000000u
#define GENERIC_WRITE    0x40000000u
#define GENERIC_ALL      0x10000000u
#define FILE_SHARE_READ   0x00000001u
#define FILE_SHARE_WRITE  0x00000002u
#define FILE_SHARE_DELETE 0x00000004u

/* ============================ 共用内核结构 ============================ */
typedef union _LARGE_INTEGER {
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;

typedef struct _MOCK_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWCHAR Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

/* 与 WDK 同形：匿名 union ⇒ 生产代码写 iosb.Status 即可（不需要 DUMMYUNIONNAME）。 */
typedef struct _MOCK_WIN_IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID    Pointer;
    };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

/* Cc 的挂点：产品 STFS_WIN_STREAM 首成员（task-204 S2 之后 SOP 从 STFS_WIN_FCB 搬进 stream）。 */
typedef struct _SECTION_OBJECT_POINTERS {
    PVOID DataSectionObject;
    PVOID SharedCacheMap;
    PVOID ImageSectionObject;
} SECTION_OBJECT_POINTERS, *PSECTION_OBJECT_POINTERS;

/* ============================ 产品常量 ============================ */
#define STFS_WIN_NAME_UTF8_MAX 766u   /* = stfs_win.c:9204（765 B + NUL） */
#ifndef STFS_WIN_TAG
#define STFS_WIN_TAG 'StFS'           /* = stfs_win.c:152 */
#endif

/* ============================ Interlocked（WDK 同语义） ============================
 * 5 个 mock 各写一遍（pnp 甚至用非原子的 ++），其中 rw_position 的
 * InterlockedCompareExchange 恒返回 v —— 那是个会让判据假绿的替身。这里给一份
 * **同 WDK 语义**的实现（Increment/Add 返回新值；Exchange/CompareExchange 返回旧值），
 * 谁都不许再抄。static inline ⇒ 没用到也不触发 -Wunused-function。 */
static inline LONG InterlockedIncrement(volatile LONG *p)
{
    return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedDecrement(volatile LONG *p)
{
    return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedExchange(volatile LONG *p, LONG v)
{
    return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{
    LONG old = c;
    if (__atomic_compare_exchange_n(p, &old, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { return c; }
    return old;
}
static inline PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID v, PVOID c)
{
    void *old = (void *)c;
    if (__atomic_compare_exchange_n((void * volatile *)p, &old, (void *)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { return c; }
    return (PVOID)old;
}
static inline LONG64 InterlockedExchange64(volatile LONG64 *p, LONG64 v)
{
    return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *p, LONG64 v, LONG64 c)
{
    LONG64 old = c;
    if (__atomic_compare_exchange_n(p, &old, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { return c; }
    return old;
}
static inline LONG64 InterlockedAdd64(volatile LONG64 *p, LONG64 v)
{
    return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST);
}
static inline LONG64 InterlockedExchangeAdd64(volatile LONG64 *p, LONG64 v)
{
    return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);   /* WDK：返回**旧值** */
}

/* ============================ 产品结构：STFS_WIN_FCB ============================
 * **逐字段镜像** windows-driver/stfs_win.c:11859-11945（字段名、顺序、类型一致）。
 * task-204（S2）：Sop 已从 FCB 搬进 STFS_WIN_STREAM，FCB 尾多 stream/cc_dead/cc_pad2 三个字段。
 * check_mock_types.py 逐字段比对；漂了直接点名。
 * 这是本任务的核心：以前 rw_position 抄 5 个字段、cleanup 抄 7 个、lifetime 抄 9 个，
 * 产品加了 declared_size/declared_set/can_write_meta 之后三份抄本全掉队 ⇒
 * rw_position 与 run_slice_test 一起红（cleanup 的变异体连编译都过不去）。
 * 现在只有这一份；加字段只改这里。
 * ⚠️ 改这里必须同步改文件尾的 static_assert（钉住 sizeof 与关键偏移）。 */
typedef struct STFS_WIN_FCB {
    ULONG            magic;              /* = STFS_WIN_FCB_MAGIC */
    ULONG            is_dir;             /* 1 = 目录（含根） */
    ULONG            owns_slot;          /* 1 = handle 是本层分配的槽（根 = 0） */
    ULONG            reserved0;
    stfs_subject_t   subject;            /* 本对象的主体 */
    stfs_handle_t    handle;             /* 40 层对象句柄（卷句柄 = 根目录句柄） */
    uint64_t         size;               /* 文件字节数（目录 = 0） */
    uint64_t         declared_size;      /* 调用方声明的文件大小（未落盘） */
    uint32_t         declared_set;       /* 1 = declared_size 有效且 > size */
    uint32_t         declared_pad;
    uint64_t         position;           /* 当前偏移（库 file_seek 无状态） */
    stfs_cursor_t    dir_cursor;         /* 目录枚举续读令牌 */
    uint32_t         dir_started;        /* 1 = 游标有效 */
    uint32_t         dir_more;           /* 1 = 库说还有下一页 */
    uint32_t         dir_dots;           /* 合成 . / .. 的进度 0/1/2 */
    uint64_t         dir_returned;       /* 已返回条目数 */
    uint64_t         dir_last_prog;      /* 上一次交给库的 progress */
    uint32_t         dir_same_prog_hits; /* 连续「游标没前进」次数 */
    stfs_folder_id_t dir_id;             /* 目录身份（根 = 主体 FOLDER_LOG 的 FolderId） */
    stfs_file_id_t   dir_file_id;        /* 目录条目的 file_id（根没有 ⇒ 0） */
    uint64_t         dir_size;           /* 目录条目上的字节数（根 = 0） */
    int64_t          dir_modified_ns;    /* 目录条目上的修改时间（根 = 0 未知） */
    uint32_t         dir_ntfs_attrs;     /* 目录条目的 ntfs 属性位 */
    uint32_t         dir_known;          /* 1 = 值来自目录条目 */
    uint32_t         can_write;          /* 数据写许可 */
    uint32_t         can_write_meta;     /* 元数据写许可（卷可写即可） */
    uint32_t         sparse_write;       /* 1 = 稀疏句柄（task-166：写选项 opts.sparse=1） */
    stfs_handle_t    dir_parent;         /* 父目录句柄 */
    uint32_t         dir_parent_own;     /* 1 = 本 FCB 拥有该槽（CLEANUP 要还） */
    uint32_t         name_len;           /* 叶子名 UTF-8 字节数（0 = 没有名字） */
    char             name[STFS_WIN_NAME_UTF8_MAX];
    uint32_t         pending_delete;     /* 1 = CLEANUP 时打墓碑 */
    uint64_t         open_token;         /* 打开表令牌（0 = 未登记） */
    uint32_t         open_linked;        /* 1 = 已登记（CLOSE 时必须 LEAVE） */
    struct STFS_WIN_STREAM *stream;      /* task-204（S2）：本句柄所属 stream（NULL = 未挂） */
    uint32_t         cc_dead;            /* 1 = 本 FO 的 Cc 初始化失败 ⇒ 永久直读 */
    uint32_t         cc_pad2;
    volatile LONG    job_refs;           /* task-253：1（FCB）+ 在途待压作业数；归零才释放池块 */
    ULONG            job_dead;           /* task-253：1 = 槽已还（dropSlots）⇒ 在途作业跳过 */
    int64_t          dir_created_ns;     /* 2026-12-20：目录条目属性槽的创建时间（0 = 未设置/根） */
    int64_t          dir_accessed_ns;    /* 2026-12-20：目录条目属性槽的访问时间（0 = 未设置/根） */
} STFS_WIN_FCB, *PSTFS_WIN_FCB;

/* 钉住镜像的形状（x86_64 / LLP64）。若产品 FCB 改了字段类型/顺序而这里没跟，
 * 这组断言会在**所有**用到本头的切片里一起编译失败——而不是让测试静默测错布局。 */
_Static_assert(sizeof(SECTION_OBJECT_POINTERS) == 24, "Sop 必须是 3 个指针");
_Static_assert(sizeof(stfs_subject_t) == 40, "stfs_subject_t 必须是 40 B（stfs.h 也这么断言）");
_Static_assert(sizeof(stfs_cursor_t) == 48, "stfs_cursor_t 必须是 48 B");
_Static_assert(offsetof(STFS_WIN_FCB, magic) == 0, "FCB.magic 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, subject) == 16, "FCB.subject 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, handle) == 56, "FCB.handle 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, size) == 64, "FCB.size 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, declared_size) == 72, "FCB.declared_size 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, declared_set) == 80, "FCB.declared_set 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, position) == 88, "FCB.position 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, can_write) == 224, "FCB.can_write 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, can_write_meta) == 228, "FCB.can_write_meta 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, sparse_write) == 232, "FCB.sparse_write 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, open_token) == 1032, "FCB.open_token 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, stream) == 1048, "FCB.stream 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, cc_dead) == 1056, "FCB.cc_dead 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, job_refs) == 1064, "FCB.job_refs 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, job_dead) == 1068, "FCB.job_dead 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, dir_created_ns) == 1072, "FCB.dir_created_ns 偏移变了");
_Static_assert(offsetof(STFS_WIN_FCB, dir_accessed_ns) == 1080, "FCB.dir_accessed_ns 偏移变了");
_Static_assert(sizeof(STFS_WIN_FCB) == 1088, "FCB 总大小变了：先核对 stfs_win.c 再改这里");

/* S1 mmap：切片测试不测 mmap，但被抽取的读/写/清理函数会提到这些判据。
 * 真实定义在 stfs_win.c；这里给零值替身，保证旧切片只测原来的契约。
 * task-204（S2）：清理切片现在读 stream->sfc_ready / stream->Sfcb.size —— mock 的
 * stream 必须带上这两个字段（不多抄其它：切片不碰）。 */
typedef struct STFS_WIN_SFCB { uint64_t size; } STFS_WIN_SFCB;
typedef struct STFS_WIN_STREAM { int lock; STFS_WIN_SFCB Sfcb; ULONG sfc_ready; } STFS_WIN_STREAM;
#ifndef STFS_WIN_MMAP_IS_PAGING
#define STFS_WIN_MMAP_IS_PAGING(irp, fo)           0u
#endif
#ifndef STFS_WIN_MMAP_PAGING_DEFER
#define STFS_WIN_MMAP_PAGING_DEFER(dev, irp)       ((NTSTATUS)0)
#endif
#ifndef STFS_WIN_MMAP_SECTION_LIVE
#define STFS_WIN_MMAP_SECTION_LIVE(fo)             0u
#endif
#ifndef STFS_WIN_MMAP_CLEANUP_DEFER
#define STFS_WIN_MMAP_CLEANUP_DEFER(fo)            0u
#endif
#ifndef STFS_WIN_MMAP_STREAM_OF
#define STFS_WIN_MMAP_STREAM_OF(fo)                ((STFS_WIN_STREAM *)0)
#endif
#ifndef STFS_WIN_MMAP_IRQL
#define STFS_WIN_MMAP_IRQL()                       PASSIVE_LEVEL
#endif
#ifndef STFS_WIN_MMAP_WRITE_BLOCKED
#define STFS_WIN_MMAP_WRITE_BLOCKED(has, live)     0u
#endif
#ifndef STFS_WIN_MMAP_DETACH
#define STFS_WIN_MMAP_DETACH(fo)                   ((void)0)
#endif
#ifndef APC_LEVEL
#define APC_LEVEL                                  1
#endif
static volatile LONG g_sec_paging_n = 0;
static volatile LONG g_sec_gate_n = 0;
static volatile LONG g_sec_cleanup_defer_n = 0;
#define StfsWinMmapNoteAttach() ((void)0)
#define StfsWinMmapNotePaging() ((void)0)
#define StfsWinMmapNotePagingDefer() ((void)0)
#define StfsWinMmapNoteGate() ((void)0)
#define StfsWinMmapNoteCleanupDefer() ((void)0)
#define StfsWinMmapNoteSectionLive() ((void)0)

#endif /* MOCK_WIN_TYPES_H */
