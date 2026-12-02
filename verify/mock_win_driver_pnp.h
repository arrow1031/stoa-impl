/* 2026-11-15：切片编译需要的两个符号（`STFS_TR_RAW` 与 `ULONGLONG`）—— 它们在 stfs_win.c
 *   更早处定义，不在切片里；给空实现与最小 typedef，判据只关心切片逻辑。 */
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

typedef long NTSTATUS;
typedef unsigned long ULONG;
typedef long LONG;
typedef unsigned char UCHAR;
typedef unsigned char BOOLEAN;
typedef unsigned char KIRQL;
typedef KIRQL *PKIRQL;
typedef uintptr_t ULONG_PTR;
typedef void *PVOID;
typedef void VOID;
typedef const wchar_t *PCWSTR;

#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define NT_ASSERT(x) ((void)0)
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define IO_NO_INCREMENT 0
#define Executive 0
#define KernelMode 0
#define NotificationEvent 0

#define STATUS_SUCCESS                    ((NTSTATUS)0x00000000L)
#define STATUS_UNSUCCESSFUL               ((NTSTATUS)0xC0000001L)
#define STATUS_PENDING                    ((NTSTATUS)0x00000103L)
#define STATUS_MORE_PROCESSING_REQUIRED   ((NTSTATUS)0xC0000016L)
#define STATUS_DELETE_PENDING             ((NTSTATUS)0xC0000056L)
#define STATUS_DEVICE_BUSY                ((NTSTATUS)0x80000011L)
#define STATUS_VOLUME_DISMOUNTED          ((NTSTATUS)0xC0000265L)
#define STATUS_DEVICE_NOT_READY           ((NTSTATUS)0xC00000A3L)
#define STATUS_INVALID_DEVICE_REQUEST     ((NTSTATUS)0xC0000010L)

#define IRP_MJ_CREATE               0x00
#define IRP_MJ_CLOSE                0x02
#define IRP_MJ_READ                 0x03
#define IRP_MJ_FILE_SYSTEM_CONTROL  0x0d
#define IRP_MJ_SHUTDOWN             0x10
#define IRP_MJ_CLEANUP              0x12
#define IRP_MJ_PNP                  0x1b
/* ★D-34：电源 IRP 在**取生命周期锁之前**分派（可在 DISPATCH_LEVEL 到达）。 */
#define IRP_MJ_POWER                0x16
#define IRP_MJ_MAXIMUM_FUNCTION     0x1b

#define IRP_MN_QUERY_REMOVE_DEVICE   0x01
#define IRP_MN_REMOVE_DEVICE         0x02
#define IRP_MN_CANCEL_REMOVE_DEVICE  0x03
#define IRP_MN_SURPRISE_REMOVAL      0x17

#define VPB_MOUNTED      0x0001
#define VPB_PERSISTENT   0x0004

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

typedef struct _MOCK_FILE_OBJECT { PVOID FsContext; } MOCK_FILE_OBJECT, *PFILE_OBJECT;
typedef struct _MOCK_IO_STATUS_BLOCK { NTSTATUS Status; ULONG_PTR Information; } MOCK_IO_STATUS_BLOCK;
typedef struct _MOCK_IO_STACK_LOCATION {
    UCHAR MajorFunction;
    UCHAR MinorFunction;
    PFILE_OBJECT FileObject;
    struct { PVOID Vpb; } Parameters_MountVolume;
} MOCK_IO_STACK_LOCATION, *PIO_STACK_LOCATION;

typedef struct _MOCK_IRP {
    MOCK_IO_STATUS_BLOCK IoStatus;
    struct { struct { PIO_STACK_LOCATION CurrentStackLocation; } Overlay; } Tail;
} MOCK_IRP, *PIRP;

typedef struct _MOCK_KEVENT { int signaled; } MOCK_KEVENT, *PKEVENT;
typedef MOCK_KEVENT KEVENT;
typedef struct _MOCK_IO_REMOVE_LOCK { LONG depth; int delete_pending; int waited; } IO_REMOVE_LOCK, *PIO_REMOVE_LOCK;
typedef struct _MOCK_ERESOURCE { int depth; int exclusive; int deleted; } ERESOURCE, *PERESOURCE;
typedef struct _MOCK_JOURNAL { ULONG bound; } STFS_WIN_JOURNAL;
typedef struct _MOCK_STFS_FLUSH_RESULT { uint32_t struct_size; } stfs_st_flush_result_t;
typedef int stfs_status_t;
typedef void *stfs_handle_t;
#define STFS_OK 0

/* ★B5 起驱动不再直连包内 flush，而是走 API 表 `d->api->flush_ex(d->vol, 1u, &fr)`，
 *   出参换成 fs-api-design/stfs.h 的 stfs_flush_result_t（24 B，尾部追加字段的老表设计）。
 *   mock 必须与真 STFS_WIN_DEV 同源；B5 加了 api/ktbl/slots —— 这里只镜像切片**真正引用**的
 *   成员（flush_ex），其余主表/内核子表成员一个都不加：多镜像一个成员就等于假装测到了它。 */
typedef struct stfs_flush_result {
    uint32_t struct_size;
    uint32_t shards_written;
    uint64_t device_barrier;
    uint64_t bytes_flushed;
} stfs_flush_result_t;

typedef struct stfs_api_v1 {
    stfs_status_t (*flush_ex)(stfs_handle_t volume, uint32_t sync, stfs_flush_result_t *out);
} stfs_api_v1_t;

/* 漂移锚：24 B 出自 fs-api-design/stfs.h:2145 的 STFS_STATIC_ASSERT。真头一改尺寸，
 * 这里先红；slice 里 `fr.struct_size = sizeof(fr)` 与 S1b 的运行时断言跟着一起判。 */
_Static_assert(sizeof(stfs_flush_result_t) == 24, "stfs_flush_result_t 必须 24 字节（同真 stfs.h）");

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

static __inline PVOID InterlockedCompareExchangePointer(PVOID *Destination, PVOID Exchange, PVOID Comparand)
{
    PVOID old = *Destination;
    if (old == Comparand) { *Destination = Exchange; }
    return old;
}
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
extern PDEVICE_OBJECT g_stfs_control_device;
extern int   g_calls_power, g_calls_mount_live, g_mock_mount_live;
extern int   g_calls_flush_ex, g_flush_sync_seen, g_flush_struct_size_seen, g_seq_flush;

/* ---- 内核原语 ---- */
static __inline PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp)
{ return Irp->Tail.Overlay.CurrentStackLocation; }
static __inline void IoCopyCurrentIrpStackLocationToNext(PIRP Irp) { (void)Irp; }
static __inline void IoSetCompletionRoutine(PIRP Irp, PVOID a, PVOID b, BOOLEAN c, BOOLEAN d, BOOLEAN e)
{ (void)Irp; (void)a; (void)b; (void)c; (void)d; (void)e; }
static __inline void IoCompleteRequest(PIRP Irp, int inc) { (void)Irp; (void)inc; }
static __inline void KeInitializeEvent(PKEVENT e, int t, BOOLEAN s) { (void)t; e->signaled = s; }
static __inline LONG KeSetEvent(PKEVENT e, int inc, BOOLEAN w) { (void)inc; (void)w; e->signaled = 1; return 0; }
static __inline int KeWaitForSingleObject(PVOID o, int a, int b, BOOLEAN c, PVOID d)
{ (void)o; (void)a; (void)b; (void)c; (void)d; return 0; }
static __inline void KeEnterCriticalRegion(void) { g_enter_critical++; }
static __inline void KeLeaveCriticalRegion(void) { g_leave_critical++; }

static __inline LONG InterlockedCompareExchange(volatile LONG *p, LONG x, LONG c)
{ LONG old = *p; if (old == c) { *p = x; } return old; }
/* ★件171：件157 的 PnpMinorBit 用 InterlockedOr 置位；mock 原先没有该内建 ⇒ 补一个等价实现。 */
static __inline LONG InterlockedOr(volatile LONG *p, LONG v) { LONG old = *p; *p = old | v; return old; }
static __inline LONG InterlockedExchange(volatile LONG *p, LONG v) { LONG old = *p; *p = v; return old; }
static __inline LONG InterlockedIncrement(volatile LONG *p) { return ++(*p); }
static __inline LONG InterlockedDecrement(volatile LONG *p) { return --(*p); }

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
static __inline void RtlZeroMemory(PVOID p, size_t n) { memset(p, 0, n); }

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
