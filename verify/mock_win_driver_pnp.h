/* 2026-11-15：切片编译需要的两个符号（`STFS_TR_RAW` 与 `ULONGLONG`）—— 它们在 stfs_win.c
 *   更早处定义，不在切片里；给空实现与最小 typedef，判据只关心切片逻辑。 */
/* ★2026-12-14（gate-sweep）：WDK 标量/状态码/IRP 号/Interlocked/产品公开面
 * （stfs.h：stfs_status_t / stfs_handle_t / STFS_OK / stfs_flush_result_t /
 * stfs_api_v1_t）全部来自 verify/mock_win_types.h —— 这里不再手抄。
 * 本文件只保留**本切片建模的**内核对象（IRP/设备/VPB/remove lock/ERESOURCE）
 * 与 STFS_WIN_DEV 的切片子集（只含切片真正引用的成员）。 */
#include "mock_win_types.h"
#define IRP_MJ_QUERY_INFORMATION 0x05
#define IRP_MJ_SET_INFORMATION 0x06
#define IRP_MJ_QUERY_VOLUME_INFORMATION 0x0a
#define IRP_MJ_SET_VOLUME_INFORMATION 0x0b
#define IRP_MJ_DIRECTORY_CONTROL 0x0c
#define IRP_MJ_LOCK_CONTROL 0x11
#define IRP_MJ_QUERY_SECURITY 0x14
#define IRP_MJ_SET_SECURITY 0x15
typedef unsigned long long ULONGLONG;
#ifndef STFS_TR_RAW
#define STFS_TR_RAW(call, obj, verdict) ((void)(call), (void)(obj), (void)(verdict))
#endif
/* 2026-11-15：插桩宏 —— 切片编译（只取 stfs_win.c 的一段）时，
 *   `STFS_TR` 的定义在文件更早的位置、不在切片里 ⇒ 会被当成未声明函数（C99 是错误）。
 *   这里给一个**空实现**：判据只关心切片里的逻辑，不关心 trace。 */
#ifndef STFS_TR
#define STFS_TR(call, obj, verdict) ((void)(call), (void)(obj), (void)(verdict))
#endif
#ifndef MOCK_WIN_DRIVER_PNP_H
#define MOCK_WIN_DRIVER_PNP_H
/* mock_win_driver_pnp.h —— dispatch/PnP/VPB 切片测试的**替身内核**。
 *
 * 只提供被切片生产代码**真正引用**的符号：类型、IRP/设备对象/VPB、remove lock、
 * ERESOURCE、VPB 自旋锁、对象引用记账，以及被调函数的**计数桩**。
 * 桩不替生产代码做判断：它们只记账顺序/次数/参数，由 test_driver_pnp.inc.c 断言。
 */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* NT_ASSERT 是 WDK 的「只在调试构建里断言」；mock 里恒 no-op（本文件唯一自留宏）。 */
#define NT_ASSERT(x) ((void)0)

typedef struct _MOCK_DEVICE MOCK_DEVICE, *PDEVICE_OBJECT;

typedef struct _MOCK_VPB {
    PDEVICE_OBJECT RealDevice;
    PDEVICE_OBJECT DeviceObject;
    ULONG Flags;
    ULONG ReferenceCount;
} MOCK_VPB, *PVPB;

struct _MOCK_DEVICE {
    PVOID DeviceExtension;
    PVPB  Vpb;                 /* 生产代码读 real->Vpb 判"设备是否还持有这块 VPB" */
    int   deleted;
};

typedef struct _MOCK_FILE_OBJECT { PVOID FsContext; PVOID RelatedFileObject; UNICODE_STRING FileName; } MOCK_FILE_OBJECT, *PFILE_OBJECT;
typedef struct _MOCK_IO_STATUS_BLOCK { NTSTATUS Status; ULONG_PTR Information; } MOCK_IO_STATUS_BLOCK;
#define IRP_MN_QUERY_DEVICE_RELATIONS 0x07   /* wdm.h 同值 */
/* H-36：QDR 关系类型（与 WDK wdm.h 同值；切片只比较 TargetDeviceRelation）。 */
typedef enum _DEVICE_RELATION_TYPE {
    BusRelations, EjectionRelations, PowerRelations, RemovalRelations,
    TargetDeviceRelation, SingleBusRelations, TransportRelations
} DEVICE_RELATION_TYPE;
typedef struct _MOCK_IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    PFILE_OBJECT FileObject;
    ULONG FileInformationClass;
    struct { PVOID Vpb; } Parameters_MountVolume;
    union {
        struct { ULONG Options; } Create;
        struct { ULONG FileInformationClass; } QueryFile;
        struct { ULONG FileInformationClass; } SetFile;
        struct { ULONG SecurityInformation; } QuerySecurity;
        struct { ULONG SecurityInformation; } SetSecurity;
        struct { ULONG FsControlCode; } FileSystemControl;
        struct { ULONG IoControlCode; } DeviceIoControl;
        struct { ULONG FsInformationClass; } QueryVolume;
        struct { ULONG FsInformationClass; } SetVolume;
        struct { ULONG FileInformationClass; UNICODE_STRING FileName; } QueryDirectory;
        struct { ULONG Type; } QueryDeviceRelations;   /* H-36: IRP_MN_QUERY_DEVICE_RELATIONS.Type */
    } Parameters;
} MOCK_IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef struct _MOCK_IRP {
    MOCK_IO_STATUS_BLOCK IoStatus;
    struct {
        struct {
            PIO_STACK_LOCATION CurrentStackLocation;
            /* ★2026-12-14（gate-sweep）：StfsWinComplete 用 DriverContext[0] 记入栈时刻、
             *   DriverContext[1] 记主功能号（2026-12-10 的「驱动内部待了多久」）。WDK 的
             *   IRP 本来就有这块 4 槽；mock 漏了 ⇒ 切片 "no member named DriverContext"。 */
            PVOID DriverContext[4];
        } Overlay;
    } Tail;
} MOCK_IRP, *PIRP;

typedef struct _MOCK_KEVENT { int signaled; } MOCK_KEVENT, *PKEVENT;
typedef MOCK_KEVENT KEVENT;
typedef struct _MOCK_IO_REMOVE_LOCK { LONG depth; int delete_pending; int waited; } IO_REMOVE_LOCK, *PIO_REMOVE_LOCK;
typedef struct _MOCK_ERESOURCE { int depth; int exclusive; int deleted; } ERESOURCE, *PERESOURCE;
typedef struct _MOCK_JOURNAL { ULONG bound; } STFS_WIN_JOURNAL;
/* stfs_st_flush_result_t 是**mock 专用占位**：生产里 stfs_meta_volume_flush 的出参类型
 * 不在公开面 stfs.h（它是包内函数），这里只用于声明一个切片不测的函数原型。 */
typedef struct _MOCK_STFS_FLUSH_RESULT { uint32_t struct_size; } stfs_st_flush_result_t;

/* ★B5 起驱动改走公开 API 表 d->api->flush_ex(...)。stfs_api_v1_t / stfs_flush_result_t
 *   现在**直接来自 fs-api-design/stfs.h**（经 mock_win_types.h 引入）：签名由真头钉住，
 *   "24 B 出参" 也由 stfs.h 自己的 STFS_STATIC_ASSERT 负责 —— 这里不再抄第三份。
 *   （2026-12-14：原来这里手抄了 flush_ex 的最小表 + 自己的 24 B 漂移锚，属重复声明。） */

/* 生产结构体的**字段同形**替身：只含切片代码引用的成员（字段名必须与生产一致）。 */
typedef struct _STFS_WIN_DEV {
    PDEVICE_OBJECT      target;
    stfs_handle_t       vol;
    IO_REMOVE_LOCK      remove_lock;
    ERESOURCE           lifecycle_lock;
    ERESOURCE           lib_lock;
    BOOLEAN             lifecycle_ready;
    BOOLEAN             target_referenced;
    volatile LONG       pnp_state;
    volatile LONG       file_objects;
    PDEVICE_OBJECT      real_device;
    PVPB                vpb;
    STFS_WIN_JOURNAL    journal;
    BOOLEAN             opened;          /* 切片内引用；字段名与生产一致 */
    volatile LONG       mountpt_stop;    /* ★task-9：拆除时让挂载点 worker 退出 */
    /* ★B5：QUERY_REMOVE 的"先 flush 后转发"改走公开 API 表（生产 stfs_win.c:2013
     *   `const stfs_api_v1_t *api;`）。不给这个成员，切片里就是
     *   "no member named 'api' in 'struct _STFS_WIN_DEV'"。
     *   mock 必须与真 STFS_WIN_DEV 同源；B5 加了 api/ktbl/slots。
     *   ktbl/slots 切片没引用 ⇒ 不镜像（多一个成员只是假覆盖）。 */
    const stfs_api_v1_t *api;
    /* ★件171：件150 起 StfsWinPnp 里用 io_inflight 判“在途 I/O 未完成 ⇒ 拒绝移除”，
     *   真结构有这个成员、mock 漏了 ⇒ 切片编译失败。镜像一个同名的即可（切片不测计数语义）。 */
    volatile LONG       io_inflight;
} STFS_WIN_DEV;

/* 生产文件顶部的全局（切片只引用，不包含定义）*/
PVOID g_stfs_mounted_dev;
/* ★件171：以下 extern 是件150/155/157 陆续加进 StfsWinPnp/StfsWinDispatch 的计数与助手，
 *   被抽取的函数里引用它们，而 mock 是手写副本 ⇒ 必须同步声明，否则切片编译失败。
 *   删改前先确认被抽取函数里不再引用同名符号。 */
/* 这些符号在生产文件里是 static/定义在别处；切片不抽取它们 ⇒ mock 提供定义（不是 extern，否则链接失败）。 */
volatile LONG g_qryremove_n = 0;      /* QryRemove 到达次数（StfsWinPnp） */
volatile LONG g_qryremove_busy = 0;   /* QryRemove 因在途 I/O 被拒次数 */
volatile LONG g_removelock_out = 0;   /* IoAcquireRemoveLock 失败次数（StfsWinDispatch） */
/* ★件229：StfsWinComplete 里回填轨迹环 rc 需要这两个符号（pnp 切片只抽函数，不含全局定义）。
 *   切片里不产生轨迹，因此给零成本替身即可（语义：无待回填槽）。 */
#define STFS_WIN_TR_RING 16u
static ULONG g_tr_rc[STFS_WIN_TR_RING];
static volatile LONG g_tr_pending = 0;
static __inline VOID StfsWinDiagFlushKey(const unsigned short *name, ULONG val) { (void)name; (void)val; }
static __inline VOID StfsWinDropDiskRef(struct _STFS_WIN_DEV *d) { (void)d; }

static __inline PVOID InterlockedExchangePointer(PVOID *Target, PVOID Value)
{
    PVOID old = *Target;
    *Target = Value;
    return old;
}

/* ---- 记账（测试清零后断言） ---- */
extern int   g_seq;
extern int   g_seq_drain, g_seq_forward, g_seq_free_dev, g_seq_release_refs, g_seq_delete;
extern int   g_calls_forward, g_calls_drain, g_calls_free_dev, g_calls_delete;
extern int   g_calls_fcb_free, g_last_fcb_core_alive;
extern int   g_calls_dispatch_impl, g_calls_fscontrol;
extern int   g_calls_free_pool, g_calls_ob_ref, g_calls_ob_deref;
extern int   g_free_pool_under_vpb_lock;
extern int   g_enter_critical, g_leave_critical;
extern int   g_lib_lock_acq, g_lib_lock_rel, g_lifecycle_acq, g_lifecycle_rel;
extern int   g_vpb_lock_held;
extern LONG  g_state_seen_in_forward;
extern NTSTATUS g_forward_status;
extern int   g_forward_calls_before_drain;
extern ULONG_PTR g_forward_information;   /* H-36：lower 在 IoStatus.Information 里放的结果 */
extern PDEVICE_OBJECT g_stfs_control_device;
extern int   g_calls_power, g_calls_mount_live, g_mock_mount_live;
extern int   g_calls_flush_ex, g_flush_sync_seen, g_flush_struct_size_seen, g_seq_flush;

/* ---- 内核原语 ---- */
static __inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp)
{ return Irp->Tail.Overlay.CurrentStackLocation; }
static __inline void IoCopyCurrentIrpStackLocationToNext(PIRP Irp) { (void)Irp; }
static __inline void IoSetCompletionRoutine(PIRP Irp, PVOID a, PVOID b, BOOLEAN c, BOOLEAN d, BOOLEAN e)
{ (void)Irp; (void)a; (void)b; (void)c; (void)d; (void)e; }
/* H-36：完成次数要被计数（旧 PnpForward 空 target 自行完成 + 调用方再完成 = 双完成） */
static int g_calls_complete = 0;
static __inline void IoCompleteRequest(PIRP Irp, int inc) { (void)Irp; (void)inc; g_calls_complete++; }
static __inline void KeInitializeEvent(PKEVENT e, int t, BOOLEAN s) { (void)t; e->signaled = s; }
static __inline LONG KeSetEvent(PKEVENT e, int inc, BOOLEAN w) { (void)inc; (void)w; e->signaled = 1; return 0; }
static __inline int KeWaitForSingleObject(PVOID o, int a, int b, BOOLEAN c, PVOID d)
{ (void)o; (void)a; (void)b; (void)c; (void)d; return 0; }
static __inline void KeEnterCriticalRegion(void) { g_enter_critical++; }
static __inline void KeLeaveCriticalRegion(void) { g_leave_critical++; }
/* ★2026-12-14（gate-sweep）：StfsWinComplete 用 KeQueryPerformanceCounter 结算
 * 「在驱动内部待了多久」。给一个单调递增的假时钟（每次调用 +1ms，频率 1000）：
 * 判据只断言"有读数、不是 0"，不断言绝对耗时。 */
static __inline LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER out_freq)
{
    static LONGLONG tick = 0;
    LARGE_INTEGER now;
    if (out_freq != NULL) { out_freq->QuadPart = 1000; }   /* 1 tick = 1 ms */
    now.QuadPart = ++tick;
    return now;
}

/* InterlockedIncrement/Decrement/Exchange/CompareExchange 与 64 位族现在在
 * mock_win_types.h（同 WDK 语义、原子实现）；本文件只保留 pnp 专属的两条。 */
/* ★件171：件157 的 PnpMinorBit 用 InterlockedOr 置位；mock 原先没有该内建 ⇒ 补一个等价实现。 */
static __inline LONG InterlockedOr(volatile LONG *p, LONG v) { LONG old = *p; *p = old | v; return old; }

static __inline NTSTATUS IoInitializeRemoveLock(PIO_REMOVE_LOCK l, ULONG tag, ULONG a, ULONG b)
{ (void)tag; (void)a; (void)b; l->depth = 0; l->delete_pending = 0; l->waited = 0; return STATUS_SUCCESS; }
NTSTATUS IoAcquireRemoveLock(PIO_REMOVE_LOCK Lock, PVOID Tag);
void     IoReleaseRemoveLock(PIO_REMOVE_LOCK Lock, PVOID Tag);
void     IoReleaseRemoveLockAndWait(PIO_REMOVE_LOCK Lock, PVOID Tag);

static __inline NTSTATUS ExInitializeResourceLite(PERESOURCE r)
{ r->depth = 0; r->exclusive = 0; r->deleted = 0; return STATUS_SUCCESS; }
ERESOURCE *ExAcquireResourceSharedLite(PERESOURCE r, BOOLEAN wait);
ERESOURCE *ExAcquireResourceExclusiveLite(PERESOURCE r, BOOLEAN wait);
void ExReleaseResourceLite(PERESOURCE r);
void ExDeleteResourceLite(PERESOURCE r);

static __inline void IoAcquireVpbSpinLock(PKIRQL irql) { *irql = 0; g_vpb_lock_held++; }
static __inline void IoReleaseVpbSpinLock(KIRQL irql) { (void)irql; g_vpb_lock_held--; }

static __inline PVOID ExAllocatePoolWithTag(int t, size_t n, ULONG tag)
{ (void)t; (void)tag; return malloc(n); }
void ExFreePool(PVOID p);
void ObReferenceObject(PVOID o);
void ObDereferenceObject(PVOID o);
void IoDeleteDevice(PDEVICE_OBJECT Dev);
NTSTATUS IoCallDriver(PDEVICE_OBJECT Target, PIRP Irp);

/* ---- 生产代码的被调函数（桩；只记账） ---- */
void     StfsWinDiag(PCWSTR name, ULONG value);
void     StfsWinDiagFlush(PCWSTR name, ULONG value);
void     StfsWinUmDone(PIRP Irp, NTSTATUS st);
void     StfsWinFreeDev(STFS_WIN_DEV *d);
void     StfsWinFcbFree(STFS_WIN_DEV *d, PFILE_OBJECT fo, BOOLEAN core_alive);
NTSTATUS StfsWinDispatchImpl(PDEVICE_OBJECT Dev, PIRP Irp, UCHAR major);
NTSTATUS StfsWinFsControl(PDEVICE_OBJECT Dev, PIRP Irp);
/* StfsWinComplete 本身是被切片的生产函数，不在这里声明。 */
NTSTATUS StfsWinStatus(stfs_status_t rc);
/* ★B5：这两个也被切片调用、但定义在切片区间之外（StfsWinPower:5010、MountLiveSet:5215）。
 *   切片里原本就是"call to undeclared function"；语义由 inc.c 的记账桩补齐。 */
NTSTATUS StfsWinPower(PDEVICE_OBJECT Dev, PIRP Irp);
void     StfsWinMountLiveSet(LONG live);
NTSTATUS stfs_meta_volume_flush(stfs_handle_t vol, uint32_t sync, stfs_st_flush_result_t *out);

#endif /* MOCK_WIN_DRIVER_PNP_H */
