/* mock_win_driver_io.h -- single-threaded scriptable Windows kernel API mock
 * used by verify/selftest_driver_io.py. Header-only; the generated TU includes
 * it *before* the mechanically extracted production slices, so the production
 * WinFsdSync / WinIoctlSync / WinXferPriv / WinXferCaller / WinRawIo code is
 * exercised directly -- there is no second implementation.
 *
 * SCOPE (what this mock actually models, and what it does NOT):
 *   Modelled: the *explicit* IRP model the production code now uses on this path --
 *   IoAllocateIrp + IoAllocateMdl + IoCallDriver + caller-owned IoFreeIrp. For that
 *   model the driver, not the I/O manager, frees the IRP (that is why production's
 *   completion routine calls IoFreeIrp itself), so the mock checks:
 *     - IoFreeIrp exactly once, with MdlAddress already NULL;
 *     - an MDL must be freed before the IRP that carries it;
 *     - a pool block must not be freed while a live IRP/MDL references it;
 *     - no double free, no interior/unknown free;
 *     - ObReferenceObject/ObDereferenceObject balance (target/thread refs).
 *   NOT modelled (deliberately): IRPs built by IoBuildDeviceIoControlRequest /
 *   IoBuildSynchronousFsdRequest (the I/O manager completes and frees those; this
 *   file does not encode that contract), real lower-driver timing, cancellation,
 *   DMA locking, IRQL transitions, or concurrency. The mock is single-threaded:
 *   "completion" is driven by the scripted plan, and late completion is fired by
 *   the test through mock_fire_late().
 *   Values that also exist in real Windows (NTSTATUS/MODE/KernelMode) match the
 *   real ABI only where the tests depend on them.
 */
#ifndef MOCK_WIN_DRIVER_IO_H
#define MOCK_WIN_DRIVER_IO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

typedef uint8_t  UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t USHORT, *PUSHORT;
typedef uint16_t WCHAR;
typedef uint32_t ULONG, *PULONG;
typedef int32_t  LONG, *PLONG;
typedef uint32_t ACCESS_MASK;
typedef uint64_t ULONG64, *PULONG64;
typedef int64_t  LONGLONG;
typedef uint64_t ULONG_PTR;
typedef size_t   SIZE_T;
typedef int32_t  NTSTATUS;
typedef void    *PVOID;
typedef void     VOID;
typedef char    *PCHAR;

#define TRUE  1
#define FALSE 0
#ifndef NULL
#define NULL ((void *)0)
#endif

#define UNREFERENCED_PARAMETER(p) ((void)(p))
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#define NT_ERROR(s)   (((NTSTATUS)(s)) < 0)

typedef enum { NonPagedPool = 0, PagedPool = 1 } POOL_TYPE;
typedef uint8_t KIRQL, *PKIRQL;
typedef enum { Executive = 0 } KWAIT_REASON;
typedef enum { KernelMode = 0, UserMode = 1 } MODE;
typedef enum { NotificationEvent = 0, SynchronizationEvent = 1 } EVENT_TYPE;

#define PASSIVE_LEVEL  0
#define IO_NO_INCREMENT 0

#define STATUS_SUCCESS                    ((NTSTATUS)0x00000000L)
#define STATUS_TIMEOUT                    ((NTSTATUS)0x00000102L)
#define STATUS_PENDING                    ((NTSTATUS)0x00000103L)
#define STATUS_UNSUCCESSFUL               ((NTSTATUS)0xC0000001L)
#define STATUS_INVALID_PARAMETER          ((NTSTATUS)0xC000000DL)
#define STATUS_INVALID_DEVICE_STATE       ((NTSTATUS)0xC0000184L)
#define STATUS_DEVICE_DATA_ERROR          ((NTSTATUS)0xC000009CL)
#define STATUS_IO_DEVICE_ERROR            ((NTSTATUS)0xC0000185L)
#define STATUS_IO_TIMEOUT                 ((NTSTATUS)0xC00000B5L)
#define STATUS_INSUFFICIENT_RESOURCES     ((NTSTATUS)0xC000009AL)
#define STATUS_MORE_PROCESSING_REQUIRED   ((NTSTATUS)0xC0000016L)
#define STATUS_OBJECT_NAME_INVALID        ((NTSTATUS)0xC0000033L)
#define STATUS_OBJECT_NAME_NOT_FOUND      ((NTSTATUS)0xC0000034L)
#define STATUS_BUFFER_TOO_SMALL           ((NTSTATUS)0xC0000023L)
#define STATUS_NOT_SUPPORTED              ((NTSTATUS)0xC00000BBL)
#define STATUS_ACCESS_DENIED              ((NTSTATUS)0xC0000022L)
#define STATUS_DEVICE_NOT_READY           ((NTSTATUS)0xC00000A3L)
#define STATUS_UNRECOGNIZED_VOLUME        ((NTSTATUS)0xC000003BL)
#define STATUS_MEDIA_WRITE_PROTECTED      ((NTSTATUS)0xC00000A2L)
#define STATUS_VOLUME_DISMOUNTED          ((NTSTATUS)0xC0000264L)
#define STATUS_FILE_IS_A_DIRECTORY        ((NTSTATUS)0xC00000BAL)
#define STATUS_NOT_A_DIRECTORY            ((NTSTATUS)0xC0000103L)
#define STATUS_DIRECTORY_NOT_EMPTY        ((NTSTATUS)0xC0000101L)
#define STATUS_OBJECT_NAME_COLLISION      ((NTSTATUS)0xC0000035L)
#define STATUS_DISK_FULL                  ((NTSTATUS)0xC000007FL)

#define IRP_MJ_CREATE            0x00
#define IRP_MJ_READ              0x03
#define IRP_MJ_WRITE             0x04
#define IRP_MJ_DEVICE_CONTROL    0x0e
#define IRP_MJ_MAXIMUM_FUNCTION  0x1b

#define FILE_DEVICE_CD_ROM            0x00000002
#define FILE_DEVICE_DISK              0x00000007
#define FILE_DEVICE_DISK_FILE_SYSTEM  0x00000008

#define DO_BUFFERED_IO  0x00000004
#define DO_DIRECT_IO    0x00000010
#define SL_OVERRIDE_VERIFY_VOLUME 0x20u

/* IRP flags used by production (values are irrelevant to the mock). */
#define IRP_NOCACHE           0x00000001
#define IRP_READ_OPERATION    0x00000100
#define IRP_WRITE_OPERATION   0x00000200

/* METHOD_* encoded in the low two bits of an IOCTL code. */
#define METHOD_BUFFERED   0
#define METHOD_IN_DIRECT  1
#define METHOD_OUT_DIRECT 2
#define METHOD_NEITHER    3

#define IOCTL_DISK_GET_LENGTH_INFO        0x0007405C
#define IOCTL_DISK_GET_DRIVE_GEOMETRY     0x00070000
#define IOCTL_CDROM_GET_DRIVE_GEOMETRY    0x00024000

typedef struct _LARGE_INTEGER { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER;

typedef struct _KEVENT {
    int          signaled;
    unsigned int wait_n;
} KEVENT, *PKEVENT, *PRKEVENT;

typedef struct _IO_STATUS_BLOCK {
    union { NTSTATUS Status; PVOID Pointer; };
    ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

typedef struct _DEVICE_OBJECT DEVICE_OBJECT, *PDEVICE_OBJECT;
typedef struct _IRP IRP, *PIRP;
typedef struct _MDL MDL, *PMDL;
typedef struct _FILE_OBJECT FILE_OBJECT, *PFILE_OBJECT;
typedef struct _DRIVER_OBJECT DRIVER_OBJECT, *PDRIVER_OBJECT;
typedef struct _ETHREAD MOCK_ETHREAD, *PETHREAD;
typedef PVOID PVPB;

typedef NTSTATUS (*PIO_COMPLETION_ROUTINE)(PDEVICE_OBJECT, PIRP, PVOID);

typedef struct _IO_STACK_LOCATION {
    UCHAR  MajorFunction;
    UCHAR  MinorFunction;
    UCHAR  Flags;
    UCHAR  Control;
    union {
        struct { ULONG Length; ULONG Key; LARGE_INTEGER ByteOffset; } Read;
        struct { ULONG Length; ULONG Key; LARGE_INTEGER ByteOffset; } Write;
        struct { ULONG OutputBufferLength; ULONG InputBufferLength; ULONG IoControlCode;
                 PVOID Type3InputBuffer; } DeviceIoControl;
    } Parameters;
    PDEVICE_OBJECT DeviceObject;
    PFILE_OBJECT   FileObject;
    PIO_COMPLETION_ROUTINE CompletionRoutine;
    PVOID          Context;
} IO_STACK_LOCATION, *PIO_STACK_LOCATION;

struct _FILE_OBJECT { void *FsContext; void *FsContext2; };

struct _ETHREAD { long MockRefs; };

struct _DEVICE_OBJECT {
    USHORT  Type;
    USHORT  DeviceType;
    USHORT  Size;
    ULONG   ReferenceCount;
    PDRIVER_OBJECT DriverObject;
    PDEVICE_OBJECT NextDevice;
    PDEVICE_OBJECT AttachedDevice;
    PIRP    CurrentIrp;
    ULONG   Flags;
    ULONG   Characteristics;
    PVPB    Vpb;
    ULONG   StackSize;
    ULONG   AlignmentRequirement;
    ULONG   SectorSize;
    PVOID   DeviceExtension;
};

struct _MDL {
    PVOID  MappedSystemVa;
    ULONG  ByteCount;
    ULONG  Magic;
    PIRP   OwnerIrp;
    PMDL   Next;
    int    freed;
};

#define MOCK_STACK_SLOTS 8

struct _IRP {
    IO_STATUS_BLOCK IoStatus;
    PMDL     MdlAddress;
    PVOID    UserBuffer;
    UCHAR    RequestorMode;
    UCHAR    PendingReturned;
    UCHAR    Cancel;
    UCHAR    reserved0;
    ULONG    Flags;
    union { PVOID SystemBuffer; } AssociatedIrp;
    struct { union { PETHREAD Thread; } Overlay; } Tail;
    IO_STACK_LOCATION stack[MOCK_STACK_SLOTS];
    int      current_index;
    PIO_COMPLETION_ROUTINE completion;
    PVOID    completion_ctx;
    PDEVICE_OBJECT target;
    int      auto_free;   /* ★件180：由 IoBuildSynchronousFsdRequest 建的 IRP，I/O 管理器完成后回收 */
    /* ★件180：IoBuildSynchronousFsdRequest 语义需要这两个字段（I/O 管理器把完成状态写回 iosb、
     *   并 signal 调用方的 UserEvent）。mock 里必须真的这么做，否则同步等待会永远超时。 */
    PVOID    UserEvent;
    PIO_STATUS_BLOCK UserIosb;
    ULONG    magic;
    int      freed;
    ULONG    seq;
};

/* ---------------- bookkeeping ---------------- */
#define MOCK_MAX_ALLOCS 512
#define MOCK_MAX_IRPS   256
#define MOCK_MAX_MDLS   256
#define MOCK_MAX_VIOL   16
#define MOCK_MAX_OBJS   16

typedef struct { void *base; size_t size; int freed; ULONG tag; } MOCK_ALLOC;
typedef struct { PIRP irp; PVOID buf; ULONG len; ULONG64 off; BOOLEAN write; int freed; int completed; } MOCK_IRP_REC;
typedef struct { void *obj; long refs; } MOCK_OBJ;

static MOCK_ALLOC    g_mock_allocs[MOCK_MAX_ALLOCS];
static int           g_mock_alloc_n;
static MOCK_IRP_REC  g_mock_irps[MOCK_MAX_IRPS];
static int           g_mock_irp_n;
static PMDL          g_mock_mdls[MOCK_MAX_MDLS];
static int           g_mock_mdl_n;
static char          g_mock_viol[MOCK_MAX_VIOL][192];
static int           g_mock_viol_n;
static MOCK_OBJ      g_mock_objs[MOCK_MAX_OBJS];
static int           g_mock_obj_n;
static unsigned long g_mock_irp_seq;
static PMDL          g_mock_last_mdl;
static int           g_mock_fail_alloc_after = -1;   /* -1 = never */
static int           g_mock_fail_mdl;
static int           g_mock_fail_irp;
static int           g_mock_mdl_used;
static int           g_mock_mdl_calls;
static MOCK_ETHREAD  g_mock_thread;
static UCHAR         g_mock_capture[16384];
static ULONG         g_mock_capture_len;
static UCHAR         g_mock_op_log[64];
static int           g_mock_op_n;

typedef struct {
    int      mode;       /* 0 inline, 1 grace, 2 never */
    NTSTATUS status;
    long     info_kind;  /* 0 = len, 1 = len/2, 2 = len+64, 3 = 0 */
    UCHAR    fill;
    int      fired;
    int      completed;
} MOCK_PLAN;

static MOCK_PLAN g_mock_plan;
static PIRP      g_mock_pending_irp;

static void mock_violation(const char *fmt, long a, long b)
{
    if (g_mock_viol_n < MOCK_MAX_VIOL) {
        snprintf(g_mock_viol[g_mock_viol_n], sizeof(g_mock_viol[0]), fmt, a, b);
        g_mock_viol_n++;
    }
}

static void mock_reset(void)
{
    memset(g_mock_allocs, 0, sizeof(g_mock_allocs));
    memset(g_mock_irps, 0, sizeof(g_mock_irps));
    memset(g_mock_mdls, 0, sizeof(g_mock_mdls));
    memset(g_mock_viol, 0, sizeof(g_mock_viol));
    memset(g_mock_objs, 0, sizeof(g_mock_objs));
    memset(&g_mock_thread, 0, sizeof(g_mock_thread));
    g_mock_alloc_n = 0;
    g_mock_irp_n = 0;
    g_mock_mdl_n = 0;
    g_mock_viol_n = 0;
    g_mock_obj_n = 0;
    g_mock_irp_seq = 0;
    g_mock_last_mdl = NULL;
    g_mock_fail_alloc_after = -1;
    g_mock_fail_mdl = 0;
    g_mock_fail_irp = 0;
    g_mock_mdl_used = 0;
    g_mock_mdl_calls = 0;
    g_mock_capture_len = 0;
    memset(g_mock_capture, 0, sizeof(g_mock_capture));
    g_mock_op_n = 0;
    memset(&g_mock_plan, 0, sizeof(g_mock_plan));
    g_mock_plan.status = STATUS_SUCCESS;
    g_mock_pending_irp = NULL;
}

static int mock_live_allocs(void)
{
    int i, n = 0;
    for (i = 0; i < g_mock_alloc_n; i++) { if (!g_mock_allocs[i].freed) { n++; } }
    return n;
}

static int mock_live_irps(void)
{
    int i, n = 0;
    for (i = 0; i < g_mock_irp_n; i++) { if (!g_mock_irps[i].freed) { n++; } }
    return n;
}

static int mock_live_mdls(void)
{
    int i, n = 0;
    for (i = 0; i < g_mock_mdl_n; i++) {
        if (g_mock_mdls[i] != NULL && !g_mock_mdls[i]->freed) { n++; }
    }
    return n;
}

static int mock_live_obj_refs(void)
{
    int i, n = 0;
    for (i = 0; i < g_mock_obj_n; i++) { if (g_mock_objs[i].refs > 0) { n += (int)g_mock_objs[i].refs; } }
    return n;
}

static MOCK_IRP_REC *mock_rec_of(PIRP irp)
{
    int i;
    for (i = g_mock_irp_n - 1; i >= 0; i--) {
        if (g_mock_irps[i].irp == irp && !g_mock_irps[i].freed) { return &g_mock_irps[i]; }
    }
    return NULL;
}

/* newest live record first: malloc may hand back an address that an earlier record
 * still lists as freed, so a forward scan would mis-read a fresh block as a double free. */
static MOCK_ALLOC *mock_alloc_of(const void *p)
{
    int i;
    uintptr_t x = (uintptr_t)p;
    for (i = g_mock_alloc_n - 1; i >= 0; i--) {
        uintptr_t b;
        if (g_mock_allocs[i].freed) { continue; }
        b = (uintptr_t)g_mock_allocs[i].base;
        if (x >= b && x < b + g_mock_allocs[i].size) { return &g_mock_allocs[i]; }
    }
    return NULL;
}

static int mock_was_freed_exactly(const void *p)
{
    int i;
    for (i = g_mock_alloc_n - 1; i >= 0; i--) {
        if (g_mock_allocs[i].freed && g_mock_allocs[i].base == p) { return 1; }
    }
    return 0;
}

static int mock_refs_alloc(const MOCK_ALLOC *a)
{
    int i;
    for (i = 0; i < g_mock_irp_n; i++) {
        MOCK_IRP_REC *r = &g_mock_irps[i];
        uintptr_t b, e, x;
        if (r->freed || r->buf == NULL) { continue; }
        b = (uintptr_t)a->base; e = b + a->size; x = (uintptr_t)r->buf;
        if (x >= b && x < e) { return 1; }
    }
    return 0;
}

/* ---------------- pool ---------------- */
static PVOID ExAllocatePoolWithTag(POOL_TYPE type, SIZE_T size, ULONG tag)
{
    void *p;
    (void)type;
    if (g_mock_fail_alloc_after == 0) { return NULL; }
    if (g_mock_fail_alloc_after > 0) { g_mock_fail_alloc_after--; }
    p = malloc(size == 0 ? 1 : size);
    if (p == NULL) { return NULL; }
    if (g_mock_alloc_n < MOCK_MAX_ALLOCS) {
        g_mock_allocs[g_mock_alloc_n].base = p;
        g_mock_allocs[g_mock_alloc_n].size = size;
        g_mock_allocs[g_mock_alloc_n].freed = 0;
        g_mock_allocs[g_mock_alloc_n].tag = tag;
        g_mock_alloc_n++;
    } else {
        mock_violation("alloc registry full (ptr=%lx)", (long)(uintptr_t)p, 0);
    }
    return p;
}

static void ExFreePoolWithTag(PVOID p, ULONG tag)
{
    MOCK_ALLOC *a;
    (void)tag;
    if (p == NULL) { return; }
    a = mock_alloc_of(p);
    if (a == NULL) {
        if (mock_was_freed_exactly(p)) {
            mock_violation("double free %lx", (long)(uintptr_t)p, 0);
        } else {
            mock_violation("free of unknown pointer %lx", (long)(uintptr_t)p, 0);
        }
        return;
    }
    if ((uintptr_t)p != (uintptr_t)a->base) {
        mock_violation("interior free %lx (base %lx)", (long)(uintptr_t)p, (long)(uintptr_t)a->base);
    }
    if (mock_refs_alloc(a)) {
        mock_violation("freed %lx while a live IRP still references it", (long)(uintptr_t)a->base, 0);
    }
    a->freed = 1;
    free(a->base);
}

static void mock_noop_free(PVOID p, ULONG tag) { (void)p; (void)tag; }  /* --self-test mutation target */

static void *RtlZeroMemory(void *dst, SIZE_T n) { return memset(dst, 0, n); }
static void *RtlCopyMemory(void *d, const void *s, SIZE_T n) { return memcpy(d, s, n); }

static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedDecrement(volatile LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c) { return __atomic_compare_exchange_n(p, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? c : __atomic_load_n(p, __ATOMIC_SEQ_CST); }

/* ---------------- object refs (target / thread) ---------------- */
static void mock_obj_ref(void *obj, long delta)
{
    int i;
    if (obj == NULL) { return; }
    for (i = 0; i < g_mock_obj_n; i++) {
        if (g_mock_objs[i].obj == obj) {
            g_mock_objs[i].refs += delta;
            if (g_mock_objs[i].refs < 0) {
                mock_violation("ObDereferenceObject unbalanced %lx", (long)(uintptr_t)obj, 0);
            }
            return;
        }
    }
    if (delta < 0) {
        mock_violation("ObDereferenceObject of never-referenced %lx", (long)(uintptr_t)obj, 0);
        return;
    }
    if (g_mock_obj_n < MOCK_MAX_OBJS) {
        g_mock_objs[g_mock_obj_n].obj = obj;
        g_mock_objs[g_mock_obj_n].refs = delta;
        g_mock_obj_n++;
    }
}
static void ObReferenceObject(PVOID obj) { mock_obj_ref(obj, 1); }
static void ObDereferenceObject(PVOID obj) { mock_obj_ref(obj, -1); }
static PETHREAD PsGetCurrentThread(void) { return &g_mock_thread; }

/* ---------------- events / IRQL ---------------- */
static KIRQL KeGetCurrentIrql(void) { return PASSIVE_LEVEL; }
static void KeInitializeEvent(PRKEVENT ev, EVENT_TYPE type, BOOLEAN state)
{
    (void)type;
    ev->signaled = state ? 1 : 0;
    ev->wait_n = 0;
}
static LONG KeSetEvent(PRKEVENT ev, LONG inc, BOOLEAN wait)
{
    (void)inc; (void)wait;
    ev->signaled = 1;
    return 1;
}

static void mock_complete(PIRP irp);

static NTSTATUS KeWaitForSingleObject(PVOID obj, KWAIT_REASON reason, MODE mode, BOOLEAN alertable,
                                      PLARGE_INTEGER timeout)
{
    KEVENT *ev = (KEVENT *)obj;
    (void)reason; (void)mode; (void)alertable; (void)timeout;
    if (ev != NULL && ev->signaled) { return STATUS_SUCCESS; }
    if (g_mock_pending_irp != NULL && !g_mock_pending_irp->freed) {
        ev->wait_n++;
        if (g_mock_plan.mode == 1 && ev->wait_n >= 2) {
            mock_complete(g_mock_pending_irp);   /* completion arrives inside the grace window */
            return STATUS_SUCCESS;
        }
        return STATUS_TIMEOUT;
    }
    return STATUS_TIMEOUT;
}

/* ---------------- MDL ---------------- */
static PMDL IoAllocateMdl(PVOID va, ULONG len, BOOLEAN secondary, BOOLEAN charge, PIRP irp)
{
    PMDL m;
    (void)secondary; (void)charge;
    g_mock_mdl_calls++;
    if (g_mock_fail_mdl) { return NULL; }
    g_mock_mdl_used = 1;
    m = (PMDL)calloc(1, sizeof(*m));
    if (m == NULL) { return NULL; }
    m->MappedSystemVa = va;
    m->ByteCount = len;
    m->Magic = 0x4D444C31u;
    m->OwnerIrp = irp;
    if (irp != NULL) { irp->MdlAddress = m; }
    if (g_mock_mdl_n < MOCK_MAX_MDLS) { g_mock_mdls[g_mock_mdl_n++] = m; }
    g_mock_last_mdl = m;
    return m;
}
static void MmBuildMdlForNonPagedPool(PMDL m) { (void)m; }
static void IoFreeMdl(PMDL m)
{
    if (m == NULL) { return; }
    if (m->freed) { mock_violation("double IoFreeMdl %lx", (long)(uintptr_t)m, 0); return; }
    if (m->OwnerIrp != NULL && m->OwnerIrp->freed) {
        mock_violation("IoFreeMdl after its IRP was freed %lx", (long)(uintptr_t)m, 0);
    }
    if (m->OwnerIrp != NULL && m->OwnerIrp->MdlAddress == m) { m->OwnerIrp->MdlAddress = NULL; }
    m->freed = 1;
    free(m);
}

/* ---------------- IRP ---------------- */
static PIRP mock_irp_new(void)
{
    PIRP irp;
    if (g_mock_fail_irp) { return NULL; }
    irp = (PIRP)calloc(1, sizeof(*irp));
    if (irp == NULL) { return NULL; }
    irp->magic = 0x49525031u;
    irp->current_index = 0;
    irp->seq = ++g_mock_irp_seq;
    if (g_mock_irp_n < MOCK_MAX_IRPS) {
        g_mock_irps[g_mock_irp_n].irp = irp;
        g_mock_irps[g_mock_irp_n].buf = NULL;
        g_mock_irps[g_mock_irp_n].len = 0;
        g_mock_irps[g_mock_irp_n].write = 0;
        g_mock_irp_n++;
    }
    return irp;
}

static PIO_STACK_LOCATION IoGetNextIrpStackLocation(PIRP irp) { return &irp->stack[0]; }
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP irp) { return &irp->stack[irp->current_index]; }

static PIRP IoAllocateIrp(ULONG stack_size, BOOLEAN charge)
{
    (void)stack_size; (void)charge;
    return mock_irp_new();
}

static void IoSetCompletionRoutine(PIRP irp, PIO_COMPLETION_ROUTINE fn, PVOID ctx,
                                   BOOLEAN ok, BOOLEAN err, BOOLEAN cancel)
{
    (void)ok; (void)err; (void)cancel;
    irp->completion = fn;
    irp->completion_ctx = ctx;
}

/* Fill the device with the plan's payload. Reads the IRP before the completion
 * routine may free it; never touches the IRP afterwards. */
static void mock_complete(PIRP irp)
{
    MOCK_IRP_REC *rec = NULL;
    ULONG len = 0;
    PVOID buf = NULL;
    int is_write = 0;
    UCHAR major = 0;

    if (irp == NULL || irp->freed) { return; }
    rec = mock_rec_of(irp);
    if (rec != NULL && rec->completed) { return; }   /* one completion per IRP */
    if (rec != NULL) { len = rec->len; buf = rec->buf; is_write = rec->write; }
    major = irp->stack[0].MajorFunction;
    irp->IoStatus.Status = g_mock_plan.status;
    switch (g_mock_plan.info_kind) {
    case 1: irp->IoStatus.Information = len / 2u; break;
    case 2: irp->IoStatus.Information = (ULONG_PTR)len + 64u; break;
    case 3: irp->IoStatus.Information = 0; break;
    default: irp->IoStatus.Information = (ULONG_PTR)len; break;
    }
    if (NT_SUCCESS(irp->IoStatus.Status) && buf != NULL && len != 0u) {
        if (is_write) {
            ULONG n = (len <= sizeof(g_mock_capture)) ? len : (ULONG)sizeof(g_mock_capture);
            memcpy(g_mock_capture, buf, n);
            g_mock_capture_len = n;
        } else {
            memset(buf, g_mock_plan.fill, len);
        }
    }
    if (g_mock_op_n < (int)sizeof(g_mock_op_log)) { g_mock_op_log[g_mock_op_n++] = major; }
    /* ★件180：同步请求的两条完成语义 —— 写回 iosb、signal 事件。 */
    if (irp->UserIosb != NULL) { irp->UserIosb->Status = irp->IoStatus.Status; irp->UserIosb->Information = irp->IoStatus.Information; }
    if (irp->UserEvent != NULL) { ((PKEVENT)irp->UserEvent)->signaled = 1; }
    if (rec != NULL) { rec->completed = 1; }
    g_mock_plan.fired = 1;
    if (irp->completion != NULL) {
        (void)irp->completion(irp->target, irp, irp->completion_ctx);
    }
    if (g_mock_pending_irp == irp) { g_mock_pending_irp = NULL; }
    /* ★件180：IoBuildSynchronousFsdRequest 建的 IRP 由 I/O 管理器在完成后回收（真实内核里
     *   生产代码**不应**调 IoFreeIrp）⇒ mock 的记账在完成时同步标成已回收，否则资源判据永远红。 */
    if (irp->auto_free) {
        MOCK_IRP_REC *ar = mock_rec_of(irp);

        if (ar != NULL) { ar->freed = 1; }
        irp->auto_free = 0;
    }
}

static NTSTATUS IoCallDriver(PDEVICE_OBJECT dev, PIRP irp)
{
    NTSTATUS ret;
    if (irp == NULL) { return STATUS_INVALID_PARAMETER; }
    MOCK_IRP_REC *rec = mock_rec_of(irp);
    irp->target = dev;
    if (rec != NULL) {
        if (irp->stack[0].MajorFunction == IRP_MJ_DEVICE_CONTROL) {
            rec->buf = irp->UserBuffer;
            rec->len = irp->stack[0].Parameters.DeviceIoControl.OutputBufferLength;
            rec->write = 0;
        } else {
            rec->buf = irp->UserBuffer;
            rec->len = irp->stack[0].Parameters.Read.Length;
            rec->off = (ULONG64)irp->stack[0].Parameters.Read.ByteOffset.QuadPart;
            rec->write = (irp->stack[0].MajorFunction == IRP_MJ_WRITE) ? 1 : 0;
        }
    }
    if (g_mock_plan.mode == 0) {
        ret = g_mock_plan.status;
        mock_complete(irp);       /* may free irp/ctx; do not touch them afterwards */
        return ret;
    }
    g_mock_pending_irp = irp;
    return STATUS_PENDING;
}

static void IoFreeIrp(PIRP irp)
{
    int i;
    if (irp == NULL) { return; }
    if (irp->freed) { mock_violation("double IoFreeIrp %lx", (long)(uintptr_t)irp, 0); return; }
    if (irp->MdlAddress != NULL) {
        mock_violation("IoFreeIrp with live MDL %lx", (long)(uintptr_t)irp, 0);
    }
    if (g_mock_pending_irp == irp) {
        MOCK_IRP_REC *rec = mock_rec_of(irp);
        if (rec == NULL || !rec->completed) {
            mock_violation("IoFreeIrp of a still-pending IRP %lx", (long)(uintptr_t)irp, 0);
        }
    }
    irp->freed = 1;
    {
        MOCK_IRP_REC *rec = mock_rec_of(irp);
        if (rec != NULL) { rec->freed = 1; }
    }
    if (g_mock_pending_irp == irp) { g_mock_pending_irp = NULL; }
    free(irp);
}

/* Test hook: deliver a completion that arrives after the waiter gave up. */
static void mock_fire_late(void)
{
    PIRP irp = g_mock_pending_irp;
    if (irp == NULL) { return; }
    mock_complete(irp);
}

/* diag stubs: production calls these on every I/O; they must not allocate. */
static unsigned long g_mock_diag_deep_n;
static unsigned long g_mock_diag_mount_n;
static unsigned long g_mock_diag_flush_n;
static void StfsWinDiag(const WCHAR *name, ULONG v) { (void)name; (void)v; }
static void StfsWinDiagDeep(const WCHAR *name, ULONG v) { (void)name; (void)v; g_mock_diag_deep_n++; }
static void StfsWinDiagMount(const WCHAR *name, ULONG v) { (void)name; (void)v; g_mock_diag_mount_n++; }
static void StfsWinDiagFlush(const WCHAR *name, ULONG v) { (void)name; (void)v; g_mock_diag_flush_n++; }

/* 切片依赖：这三个全局在生产代码里定义于 stfs_win.c:1950/1955/1957（散测计数器），
 * 而 selftest_driver_io.py 是"按函数文本抽取"，全局不在切片内 ⇒ 在 mock 里补定义。
 * 判据用途：g_rw2_n 记录并发挂起数、g_rw2_bd/g_rw2_rc 记录每次 I/O 的字节数与返回码。 */
static volatile LONG g_rw2_n = 0;
static volatile LONG g_rw2_bd[2];
static volatile LONG g_rw2_rc[2];
static volatile LONG g_rw2_head[2];
static volatile LONG g_rw2_lba[2];
static volatile LONG g_rw2_poff[2];
static volatile LONG g_rw2_plen[2];
static volatile LONG g_rw2_f4[2];
static volatile LONG g_io_got = 0;
static volatile LONG g_io_len = 0;
static volatile LONG g_io_bounce4 = 0;
static volatile LONG g_io_nodata_n = 0;
/* ★件180：WinFsdSync2 里用到的四个计数器（切片抽取该函数时必需）。 */
static volatile LONG g_io_to_n = 0;
static volatile LONG g_io_ok_n = 0;
static volatile LONG g_io_err_n = 0;
static volatile LONG g_io_done_set = 0;

/* ★件180：mock 里没有 FAST_MUTEX 类型（生产用 WDK 的定义）。补一个最小等价结构，
 *   只保留判据需要的东西：Owner（谁持有）。acquire/release stub 只读写这一个字段。 */
typedef struct _MOCK_FAST_MUTEX { PVOID Owner; LONG Count; } MOCK_FAST_MUTEX;
static MOCK_FAST_MUTEX g_fsd_mtx;
/* 之后的三处只用于“是否初始化过”的判据，与真实 FAST_MUTEX 字段无关。 */
static volatile LONG g_fsd_mtx_ready;
/* ★件180：切片用到但 mock 缺的三个内核 API。语义必须能支撑判据，不能是“假非 NULL”。 */
static volatile LONG g_fsd_build_n;      /* IoBuildSynchronousFsdRequest 调用次数 */
static volatile LONG g_fsd_build_null_n; /* 其中返回 NULL 的次数（= 生产代码走 NULL 分支） */
static void RtlFillMemory(PVOID dst, SIZE_T len, UCHAR fill) { memset(dst, fill, len); }
static void ExInitializeFastMutex(MOCK_FAST_MUTEX *m) {
    /* 置成“可用”：Owner 为空、Count=1，与既有 acquire/release stub 的判据配对。 */
    m->Owner = NULL; m->Count = 1; g_fsd_mtx_ready = 1;
}
static PIRP IoBuildSynchronousFsdRequest(ULONG major, PDEVICE_OBJECT dev, PVOID buf, ULONG len,
                                         PLARGE_INTEGER off, PRKEVENT ev, PIO_STATUS_BLOCK iosb) {
    PIRP irp = mock_irp_new();   /* 走 mock 的 IRP 记账（free/泄漏判据都能看到它） */

    (void)dev;
    InterlockedIncrement(&g_fsd_build_n);
    if (irp == NULL) { InterlockedIncrement(&g_fsd_build_null_n); return NULL; }
    /* 语义：I/O 管理器替调用方建 IRP，把缓冲/长度/偏移填进 stack，完成后写 iosb + signal ev。
     * mock 的 IoCallDriver → mock_complete 已经负责“填数据/记账/完成”，这里只把入参搬进去。 */
    irp->stack[0].MajorFunction = (UCHAR)major;
    irp->UserBuffer = buf;
    if (major == IRP_MJ_WRITE) {
        irp->stack[0].Parameters.Write.Length = len;
        irp->stack[0].Parameters.Write.ByteOffset = *off;
    } else {
        irp->stack[0].Parameters.Read.Length = len;
        irp->stack[0].Parameters.Read.ByteOffset = *off;
    }
    irp->UserEvent = ev;
    irp->UserIosb = iosb;
    irp->auto_free = 1;   /* 由 I/O 管理器回收：mock 在完成时记账释放 */
    return irp;
}
static volatile LONG g_io_aftercall4;
static volatile LONG g_io_fill4;
static volatile LONG g_rv_buf[4];
static volatile LONG g_rv_flg[4];
static volatile LONG g_rv_len[4];
static volatile LONG g_rv_n;
static volatile LONG g_rv_tgt[4];
static volatile LONG g_sz_cd[4];
static volatile LONG g_sz_n;
static volatile LONG g_tgt_flags;
static volatile LONG g_tgt_ptr;
static volatile LONG g_tgt_stack;

static volatile LONG g_fsd_leak_n;
static volatile LONG g_fsd_poison_n;
static volatile LONG g_io_bufva;
static volatile LONG g_rd_hang_n;
static volatile LONG g_sz_iosb[4];
static volatile LONG g_sz_wait[4];
static volatile LONG g_sz_wrc[4];

#endif /* MOCK_WIN_DRIVER_IO_H */