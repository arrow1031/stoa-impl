/* 2026-11-15：`STFS_TR_RAW`（数值型 obj）与 `ULONGLONG` —— 切片编译时这两个符号
 *   在 stfs_win.c 更早的位置定义/引入，不在切片里；给空实现与最小 typedef，
 *   判据只关心切片逻辑，不关心 trace。 */
typedef unsigned long long ULONGLONG;
#ifndef STFS_TR_RAW
#define STFS_TR_RAW(call, obj, verdict) ((void)(call), (void)(obj), (void)(verdict))
#endif
/* mock_win_driver_diag.h -- kernel API mock for verify/selftest_driver_diag.py.
 *
 * Scope: the diagnostic region of windows-driver/stfs_win.c, sliced mechanically:
 *   STFS_WIN_DEEP table + StfsWinDiagDeepStore / StfsWinDiagPump / StfsWinStackOk
 *   + the PASSIVE drain worker (Signal / DrainOnce / WorkerRoutine / WorkerStart /
 *     WorkerStop / DrainWait) + Diag / Deep / Mount / Flush / FnMark.
 *
 * What is REAL here:
 *   - the spin lock (busy-wait, per-thread depth) and a real registry model;
 *   - kernel threads: PsCreateSystemThread spawns a real Win32 thread, KEVENT is a
 *     real manual-reset event, KeWaitForSingleObject/KeDelayExecutionThread really
 *     block. So "worker publishes asynchronously" is tested asynchronously.
 *   - per-call thread ids for every Zw*, so the tests can prove that no caller
 *     thread ever enters the registry.
 * Not modelled: registry persistence, IRQL side effects, pageability, IO manager.
 */
#ifndef MOCK_WIN_DRIVER_DIAG_H
#define MOCK_WIN_DRIVER_DIAG_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

typedef uint8_t  UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t WCHAR, *PWCHAR;
/* ★2026-11-11：切片是**机械抽取**的（从 STFS_WIN_STACK_MIN 到 StfsWinFnMark 结尾），
 *   因此会把区间内**与本模块无关的前向声明**也抽进来 —— 例如
 *   `StfsWinReadParamDword(PUNICODE_STRING, PCWSTR, ULONG)`（stfs_win.c:320）。
 *   mock 少一个类型名，[build/run] 就**永远是红的**；而永久红与永久绿一样没有区分力
 *   （真回归来了也看不见）。所以这里补齐切片实际用到的 WDK 标量类型。
 *   纪律：切片一扩就可能再缺类型 —— 缺了就在这里补，**不要**去改 stfs_win.c 迁就测试。 */
typedef const WCHAR *PCWSTR;
typedef uint32_t ULONG, *PULONG;
typedef uint32_t ACCESS_MASK;
typedef int32_t  LONG, *PLONG;
typedef int64_t  LONGLONG;
typedef uint64_t ULONG_PTR;
typedef int64_t  LONG_PTR;
typedef size_t   SIZE_T;
typedef int32_t  NTSTATUS;
typedef void    *PVOID;
typedef struct _DEVICE_OBJECT *PDEVICE_OBJECT;   /* 2026-11-15：区域里新增了 PDEVICE_OBJECT 变量
   （`g_stfs_reg_pdo_temp`）—— mock 只需给指针类型，区域不解引用它。 */

typedef void     VOID;
typedef void    *HANDLE, **PHANDLE;
typedef uint8_t  KIRQL, *PKIRQL;
typedef ULONG_PTR KSPIN_LOCK, *PKSPIN_LOCK;
typedef void    *POBJECT_TYPE;

#define TRUE  1
#define FALSE 0
#ifndef NULL
#define NULL ((void *)0)
#endif
#define UNREFERENCED_PARAMETER(p) ((void)(p))

/* x86_64 has a single calling convention; mingw still spells it __stdcall. */
#ifndef __stdcall
#define __stdcall
#endif

#define PASSIVE_LEVEL  0
#define DISPATCH_LEVEL 2
#define KernelMode     0
#define Executive      0
#define NotificationEvent 0
#define IO_NO_INCREMENT   0

#define STATUS_SUCCESS          ((NTSTATUS)0x00000000L)
#define STATUS_TIMEOUT          ((NTSTATUS)0x00000102L)
#define STATUS_UNSUCCESSFUL     ((NTSTATUS)0xC0000001L)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023L)
#define NT_SUCCESS(s)           (((NTSTATUS)(s)) >= 0)

#define REG_DWORD 4
#define REG_OPTION_NON_VOLATILE 0
#define KEY_WRITE 0x20006
#define THREAD_ALL_ACCESS 0x1FFFFF
#define OBJ_CASE_INSENSITIVE 0x00000040
#define OBJ_KERNEL_HANDLE    0x00000200
#define OBJ_OPENIF           0x00000002
#define KEY_READ             0x20019

typedef struct _UNICODE_STRING {
    uint16_t Length;
    uint16_t MaximumLength;
    WCHAR   *Buffer;
} UNICODE_STRING, *PUNICODE_STRING;

typedef struct _OBJECT_ATTRIBUTES {
    ULONG Length;
    HANDLE RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

typedef struct { LONGLONG QuadPart; } LARGE_INTEGER, *PLARGE_INTEGER;

/* Win32 thread id is needed by the bookkeeping below (the full import block with
 * the other win32 entry points comes after the kernel types are in place). */
extern unsigned long __stdcall GetCurrentThreadId(void);

/* ---------------- diagnostics bookkeeping ---------------- */
#define MOCK_MAX_PUB 4096
#define MOCK_MAX_VIOL 32
#define MOCK_MAX_ZW  8192

typedef struct { WCHAR name[40]; ULONG value; } MOCK_PUB;

enum { MOCK_ZW_CREATE_KEY = 1, MOCK_ZW_SET_VALUE = 2, MOCK_ZW_FLUSH = 3,
       MOCK_ZW_CLOSE = 4 };

typedef struct { unsigned long tid; int kind; } MOCK_ZW_REC;

static MOCK_PUB     g_mock_pub[MOCK_MAX_PUB];
static int          g_mock_pub_n;
static unsigned     g_mock_pub_lock;
static char         g_mock_viol[MOCK_MAX_VIOL][192];
static int          g_mock_viol_n;
static unsigned long g_mock_worker_tid;      /* tid of the thread the worker runs on */
static _Thread_local KIRQL g_mock_irql = PASSIVE_LEVEL;
static _Thread_local long  g_mock_lock_held;
static unsigned long g_mock_lock_waits;
static unsigned long g_mock_zw_calls;
static MOCK_ZW_REC   g_mock_zw_rec[MOCK_MAX_ZW];
static int           g_mock_zw_n;
static unsigned long g_mock_flush_calls;
static int g_mock_stack_low;   /* 1 = 模拟"系统线程剩余栈不足"（DrainOnce 会早退） */
static void (*g_mock_zw_hook)(void);
/* Deterministic lost-wakeup drill: fires when the worker signals its done event,
 * i.e. exactly between "drain finished" and "wait for the next signal". */
static void (*g_mock_done_hook)(void);
static void *g_mock_hook_event;

/* injection knobs */
static NTSTATUS g_mock_pscreate_rc = STATUS_SUCCESS;
static NTSTATUS g_mock_obref_rc    = STATUS_SUCCESS;
static NTSTATUS g_mock_createkey_rc = STATUS_SUCCESS;
/* ★ 发布/落盘失败注入（本次修复的回归用）：以前这些返回值全被 (VOID) 丢掉，
 *   失败轮照样把 seen 前移并发布 complete ⇒ 证据静默丢。 */
static NTSTATUS g_mock_setvalue_rc = STATUS_SUCCESS;
static NTSTATUS g_mock_flushkey_rc = STATUS_SUCCESS;
/* flush 期间"并发置 urgent"（模拟另一个写点在 flush 进行时要求尽快落盘）。 */
static void (*g_mock_flush_hook)(void);
static unsigned long g_mock_flush_hook_hits;
/* 线程等待注入：只影响"等待线程对象"的那次 KeWaitForSingleObject。 */
static unsigned long g_mock_thread_wait_calls;
static int g_mock_thread_wait_timeout_once;
static unsigned long g_mock_terminate_delay_ms;   /* 线程退出前的人为延迟 */

static void mock_lock(void)   { while (__atomic_exchange_n(&g_mock_pub_lock, 1u, __ATOMIC_ACQUIRE)) { } }
static void mock_unlock(void) { __atomic_store_n(&g_mock_pub_lock, 0u, __ATOMIC_RELEASE); }

static void mock_violation(const char *fmt, long a)
{
    int i = __atomic_fetch_add(&g_mock_viol_n, 1, __ATOMIC_SEQ_CST);
    if (i < MOCK_MAX_VIOL) {
        snprintf(g_mock_viol[i], sizeof(g_mock_viol[0]), fmt, a);
    }
}

static void mock_reset(void)
{
    memset(g_mock_pub, 0, sizeof(g_mock_pub));
    memset(g_mock_viol, 0, sizeof(g_mock_viol));
    memset(g_mock_zw_rec, 0, sizeof(g_mock_zw_rec));
    g_mock_pub_n = 0;
    g_mock_viol_n = 0;
    g_mock_zw_n = 0;
    g_mock_irql = PASSIVE_LEVEL;
    __atomic_store_n(&g_mock_lock_held, 0, __ATOMIC_SEQ_CST);
    g_mock_lock_waits = 0;
    g_mock_zw_calls = 0;
    g_mock_flush_calls = 0;
    g_mock_zw_hook = NULL;
    g_mock_done_hook = NULL;
    g_mock_setvalue_rc = STATUS_SUCCESS;
    g_mock_flushkey_rc = STATUS_SUCCESS;
    g_mock_flush_hook = NULL;
    g_mock_flush_hook_hits = 0;
    g_mock_thread_wait_calls = 0;
    g_mock_thread_wait_timeout_once = 0;
    __atomic_store_n(&g_mock_terminate_delay_ms, 0, __ATOMIC_SEQ_CST);
    g_mock_stack_low = 0;
    g_mock_hook_event = NULL;
    g_mock_pscreate_rc = STATUS_SUCCESS;
    g_mock_obref_rc = STATUS_SUCCESS;
    g_mock_createkey_rc = STATUS_SUCCESS;
}

static int  mock_violations(void) { return __atomic_load_n(&g_mock_viol_n, __ATOMIC_SEQ_CST); }
static int  mock_pub_count(void)  { int n; mock_lock(); n = g_mock_pub_n; mock_unlock(); return n; }
static void mock_pub_get(int i, MOCK_PUB *out)
{
    mock_lock();
    if (i >= 0 && i < g_mock_pub_n) { *out = g_mock_pub[i]; }
    else { memset(out, 0, sizeof(*out)); }
    mock_unlock();
}
static void mock_pub_clear(void) { mock_lock(); g_mock_pub_n = 0; mock_unlock(); }

static int mock_zw_count(int kind)
{
    int i, n = 0;
    mock_lock();
    for (i = 0; i < g_mock_zw_n; i++) { if (kind == 0 || g_mock_zw_rec[i].kind == kind) { n++; } }
    mock_unlock();
    return n;
}

/* How many *registry* Zw* calls were NOT made on tid (0 == every registry call came
 * from that thread). ZwClose is excluded on purpose: DriverEntry closes the thread
 * handle it just created, which is not a registry access. */
static int mock_zw_foreign_calls(unsigned long tid, unsigned long *first_foreign_tid)
{
    int i, bad = 0;
    mock_lock();
    for (i = 0; i < g_mock_zw_n; i++) {
        if (g_mock_zw_rec[i].kind != MOCK_ZW_CLOSE && g_mock_zw_rec[i].tid != tid) {
            if (bad == 0 && first_foreign_tid != NULL) { *first_foreign_tid = g_mock_zw_rec[i].tid; }
            bad++;
        }
    }
    mock_unlock();
    return bad;
}

static void mock_zw_record(int kind)
{
    unsigned long tid = GetCurrentThreadId();
    mock_lock();
    if (g_mock_zw_n < MOCK_MAX_ZW) {
        g_mock_zw_rec[g_mock_zw_n].tid = tid;
        g_mock_zw_rec[g_mock_zw_n].kind = kind;
        g_mock_zw_n++;
    }
    g_mock_zw_calls++;
    mock_unlock();
}

/* ---------------- IRQL ---------------- */
static KIRQL KeGetCurrentIrql(void) { return g_mock_irql; }
static void mock_set_irql(KIRQL k) { g_mock_irql = k; }

/* ---------------- clib helpers ---------------- */
static void *RtlZeroMemory(void *d, SIZE_T n) { return memset(d, 0, n); }

/* ---------------- interlocked ---------------- */
static LONG InterlockedIncrement(volatile LONG *p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedDecrement(volatile LONG *p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static LONG InterlockedCompareExchange(volatile LONG *p, LONG v, LONG c)
{
    return __atomic_compare_exchange_n(p, &c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? c : __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

/* ---------------- spin lock ---------------- */
static KIRQL KeAcquireSpinLock(PKSPIN_LOCK lock, PKIRQL old_irql)
{
    while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE) != 0) {
        g_mock_lock_waits++;
    }
    (void)__atomic_add_fetch(&g_mock_lock_held, 1, __ATOMIC_SEQ_CST);
    if (old_irql != NULL) { *old_irql = g_mock_irql; }
    g_mock_irql = DISPATCH_LEVEL;
    return DISPATCH_LEVEL;
}

static void KeReleaseSpinLock(PKSPIN_LOCK lock, KIRQL old_irql)
{
    g_mock_irql = old_irql;
    (void)__atomic_sub_fetch(&g_mock_lock_held, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(lock, 0, __ATOMIC_RELEASE);
}

static void KeInitializeSpinLock(PKSPIN_LOCK lock) { *lock = 0; }

/* ---------------- stack limits ---------------- */
static void IoGetStackLimits(ULONG_PTR *low, ULONG_PTR *high)
{
    char probe;
    *low = (ULONG_PTR)&probe - (g_mock_stack_low != 0 ? 1024u : (256u * 1024u));
    *high = (ULONG_PTR)&probe + 4096u;
}

/* ---------------- Win32 imports (no <windows.h>: it clashes with kernel types) */
typedef void *MOCK_THREAD;
extern MOCK_THREAD __stdcall CreateThread(void *sa, size_t stack,
        unsigned long (__stdcall *fn)(void *), void *arg, unsigned long flags, unsigned long *id);
extern unsigned long __stdcall WaitForSingleObject(MOCK_THREAD h, unsigned long ms);
extern int __stdcall CloseHandle(MOCK_THREAD h);
extern unsigned long __stdcall GetCurrentThreadId(void);
extern void __stdcall ExitThread(unsigned long code);
extern void __stdcall Sleep(unsigned long ms);
extern void __stdcall GetSystemTimeAsFileTime(void *ft);
extern HANDLE __stdcall CreateEventW(void *sa, int manual_reset, int initial, const WCHAR *name);
extern int __stdcall SetEvent(HANDLE h);
extern int __stdcall ResetEvent(HANDLE h);

/* ---------------- KEVENT / PETHREAD models ---------------- */
#define MOCK_EVENT_MAGIC   0x45564E54u   /* EVNT */
#define MOCK_THREAD_MAGIC  0x50455448u   /* PETH */

typedef struct { ULONG magic; HANDLE h; } KEVENT, *PKEVENT;
typedef struct { ULONG magic; HANDLE h; unsigned long tid; } MOCK_ETHREAD, *PETHREAD;

static void KeInitializeEvent(PKEVENT e, ULONG type, BOOLEAN state)
{
    (void)type;
    if (e == NULL) { mock_violation("KeInitializeEvent(NULL) %ld", 0); return; }
    e->magic = MOCK_EVENT_MAGIC;
    e->h = CreateEventW(NULL, 1, state ? 1 : 0, NULL);
}

static LONG KeSetEvent(PKEVENT e, LONG inc, BOOLEAN wait)
{
    (void)inc; (void)wait;
    if (e == NULL || e->magic != MOCK_EVENT_MAGIC) { mock_violation("KeSetEvent(bad event) %ld", 0); return 0; }
    if (g_mock_hook_event == (void *)e && g_mock_done_hook != NULL) {
        void (*hook)(void) = g_mock_done_hook;
        g_mock_done_hook = NULL;
        hook();   /* store lands between the drain and the event wait */
    }
    return SetEvent(e->h) ? 1 : 0;
}

static void KeClearEvent(PKEVENT e)
{
    if (e == NULL || e->magic != MOCK_EVENT_MAGIC) { mock_violation("KeClearEvent(bad event) %ld", 0); return; }
    ResetEvent(e->h);
}

/* KEVENT wait: manual-reset semantics, bounded by the relative timeout. */
static NTSTATUS KeWaitForSingleObject(PVOID obj, ULONG reason, KIRQL mode,
                                      BOOLEAN alertable, PLARGE_INTEGER timeout)
{
    unsigned long ms = 0xFFFFFFFFu;   /* INFINITE */
    (void)reason; (void)mode; (void)alertable;
    if (obj == NULL) { mock_violation("KeWaitForSingleObject(NULL) %ld", 0); return STATUS_UNSUCCESSFUL; }
    if (timeout != NULL) {
        LONGLONG q = -timeout->QuadPart;
        ms = (q <= 0) ? 0u : (unsigned long)((q + 9999) / 10000);
    }
    if (*(ULONG *)obj == MOCK_EVENT_MAGIC) {
        KEVENT *e = (KEVENT *)obj;
        return (WaitForSingleObject(e->h, ms) == 0u) ? STATUS_SUCCESS : STATUS_TIMEOUT;
    }
    if (*(ULONG *)obj == MOCK_THREAD_MAGIC) {
        MOCK_ETHREAD *t = (MOCK_ETHREAD *)obj;
        __atomic_add_fetch(&g_mock_thread_wait_calls, 1, __ATOMIC_SEQ_CST);
        if (__atomic_exchange_n(&g_mock_thread_wait_timeout_once, 0, __ATOMIC_SEQ_CST) != 0) {
            return STATUS_TIMEOUT;   /* 模拟"一次等待没等到"：调用方必须继续等，不能当已退出 */
        }
        return (WaitForSingleObject(t->h, ms) == 0u) ? STATUS_SUCCESS : STATUS_TIMEOUT;
    }
    mock_violation("KeWaitForSingleObject(unknown object) %ld", 0);
    return STATUS_UNSUCCESSFUL;
}

static void KeDelayExecutionThread(KIRQL mode, BOOLEAN alertable, PLARGE_INTEGER interval)
{
    (void)mode; (void)alertable;
    if (interval == NULL) { return; }
    {
        LONGLONG q = -interval->QuadPart;
        if (q > 0) { Sleep((unsigned long)((q + 9999) / 10000)); }
    }
}

static void KeQuerySystemTime(PLARGE_INTEGER now)
{
    if (now == NULL) { return; }
    now->QuadPart = 0;
    GetSystemTimeAsFileTime(&now->QuadPart);
}

/* ---------------- registry model ---------------- */
static void RtlInitUnicodeString(PUNICODE_STRING dst, const WCHAR *src)
{
    size_t n = 0;
    if (dst == NULL) { mock_violation("RtlInitUnicodeString(NULL dst) %ld", 0); return; }
    dst->Buffer = (WCHAR *)src;
    if (src == NULL) {
        mock_violation("RtlInitUnicodeString(NULL name) %ld", 0);
        dst->Length = 0;
        dst->MaximumLength = 0;
        return;
    }
    while (src[n] != 0) { n++; }
    dst->Length = (uint16_t)(n * sizeof(WCHAR));
    dst->MaximumLength = dst->Length;
}

static void InitializeObjectAttributes(POBJECT_ATTRIBUTES oa, PUNICODE_STRING name,
                                       ULONG attrs, HANDLE root, PVOID sd)
{
    if (oa == NULL) { mock_violation("InitializeObjectAttributes(NULL) %ld", 0); return; }
    oa->Length = (ULONG)sizeof(*oa);
    oa->RootDirectory = root;
    oa->ObjectName = name;
    oa->Attributes = attrs;
    oa->SecurityDescriptor = sd;
    oa->SecurityQualityOfService = NULL;
}

/* The fake key handle is a non-NULL token: the tests only care that the worker
 * created ONE private key and that no caller thread ever touched it. */
#define MOCK_DIAG_KEY ((HANDLE)(ULONG_PTR)0x4B45595F)
#define MOCK_DIAG_KEY_TOKEN ((HANDLE)(ULONG_PTR)1)   /* non-NULL handle for direct Pump calls */

static NTSTATUS ZwCreateKey(PHANDLE out, ULONG access, POBJECT_ATTRIBUTES oa, ULONG idx,
                            PUNICODE_STRING cls, ULONG options, PULONG disp)
{
    (void)access; (void)cls; (void)options; (void)idx;
    if (disp != NULL) { *disp = 1u; }
    mock_zw_record(MOCK_ZW_CREATE_KEY);
    if (!NT_SUCCESS(g_mock_createkey_rc)) {
        if (out != NULL) { *out = NULL; }
        return g_mock_createkey_rc;
    }
    if (oa == NULL || oa->ObjectName == NULL || oa->ObjectName->Buffer == NULL) {
        mock_violation("ZwCreateKey without a key name %ld", 0);
    }
    if (out != NULL) { *out = MOCK_DIAG_KEY; }
    return STATUS_SUCCESS;
}

static NTSTATUS ZwSetValueKey(HANDLE h, PUNICODE_STRING name, ULONG idx, ULONG type,
                              PVOID data, ULONG len)
{
    (void)idx; (void)type;
    mock_zw_record(MOCK_ZW_SET_VALUE);
    if (h == NULL) { mock_violation("ZwSetValueKey on a NULL key %ld", 0); }
    if (g_mock_zw_hook != NULL) {
        void (*hook)(void) = g_mock_zw_hook;
        g_mock_zw_hook = NULL;
        hook();   /* may re-enter StfsWinDiagDeepStore, like a real concurrent store */
    }
    if (__atomic_load_n(&g_mock_lock_held, __ATOMIC_SEQ_CST) != 0) {
        mock_violation("ZwSetValueKey called while the deep lock is held %ld", 0);
    }
    if (!NT_SUCCESS(g_mock_setvalue_rc)) {
        return g_mock_setvalue_rc;   /* 注入失败：调用方必须看出"没写进去" */
    }
    if (name == NULL || name->Buffer == NULL) {
        mock_violation("publishing a NULL name %ld", 0);
        return STATUS_SUCCESS;
    }
    if (data == NULL || len != sizeof(ULONG)) {
        mock_violation("bad value payload len=%ld", (long)len);
        return STATUS_SUCCESS;
    }
    mock_lock();
    if (g_mock_pub_n < MOCK_MAX_PUB) {
        size_t i = 0, cap = sizeof(g_mock_pub[0].name) / sizeof(WCHAR) - 1;
        while (i < cap && name->Buffer[i] != 0) { g_mock_pub[g_mock_pub_n].name[i] = name->Buffer[i]; i++; }
        g_mock_pub[g_mock_pub_n].name[i] = 0;
        g_mock_pub[g_mock_pub_n].value = *(ULONG *)data;
        g_mock_pub_n++;
    }
    mock_unlock();
    return STATUS_SUCCESS;
}

static NTSTATUS ZwFlushKey(HANDLE h)
{
    mock_zw_record(MOCK_ZW_FLUSH);
    if (h == NULL) { mock_violation("ZwFlushKey on a NULL key %ld", 0); return STATUS_UNSUCCESSFUL; }
    __atomic_add_fetch(&g_mock_flush_calls, 1, __ATOMIC_SEQ_CST);
    if (g_mock_flush_hook != NULL) {
        void (*hook)(void) = g_mock_flush_hook;
        g_mock_flush_hook = NULL;
        __atomic_add_fetch(&g_mock_flush_hook_hits, 1, __ATOMIC_SEQ_CST);
        hook();   /* 模拟 flush 进行期间另一个写点置 urgent */
    }
    if (!NT_SUCCESS(g_mock_flushkey_rc)) { return g_mock_flushkey_rc; }
    return STATUS_SUCCESS;
}


static NTSTATUS ZwClose(HANDLE h)
{
    mock_zw_record(MOCK_ZW_CLOSE);
    if (h == NULL) { mock_violation("ZwClose(NULL) %ld", 0); }
    return STATUS_SUCCESS;
}

/* ---------------- system threads ---------------- */
#define MOCK_MAX_THREADS 16

typedef struct {
    void (*routine)(PVOID);
    PVOID context;
    MOCK_ETHREAD obj;
} MOCK_SYS_THREAD;

static MOCK_SYS_THREAD g_mock_threads[MOCK_MAX_THREADS];
static int g_mock_thread_n;
static POBJECT_TYPE g_mock_thread_type;
static POBJECT_TYPE *PsThreadType = &g_mock_thread_type;

typedef unsigned long (__stdcall *MOCK_THUNK)(void *);

static unsigned long __stdcall mock_thread_thunk(void *arg)
{
    MOCK_SYS_THREAD *t = (MOCK_SYS_THREAD *)arg;
    g_mock_worker_tid = GetCurrentThreadId();
    t->routine(t->context);
    return 0;
}

/* 句柄式等待（WorkerStart 在"拿不到线程对象"时唯一还能用的等待手段）。 */
static NTSTATUS ZwWaitForSingleObject(HANDLE h, BOOLEAN alertable, PLARGE_INTEGER timeout)
{
    unsigned long ms = 0xFFFFFFFFu;
    MOCK_SYS_THREAD *t;
    (void)alertable;
    if (h == NULL) { mock_violation("ZwWaitForSingleObject(NULL) %ld", 0); return STATUS_UNSUCCESSFUL; }
    if (timeout != NULL) {
        LONGLONG q = -timeout->QuadPart;
        ms = (q <= 0) ? 0u : (unsigned long)((q + 9999) / 10000);
    }
    t = (MOCK_SYS_THREAD *)h;
    if (t->obj.magic != MOCK_THREAD_MAGIC) {
        mock_violation("ZwWaitForSingleObject(unknown handle) %ld", 0);
        return STATUS_UNSUCCESSFUL;
    }
    __atomic_add_fetch(&g_mock_thread_wait_calls, 1, __ATOMIC_SEQ_CST);
    if (__atomic_exchange_n(&g_mock_thread_wait_timeout_once, 0, __ATOMIC_SEQ_CST) != 0) {
        return STATUS_TIMEOUT;   /* 一次性注入"这一等没等到" */
    }
    return (WaitForSingleObject(t->obj.h, ms) == 0u) ? STATUS_SUCCESS : STATUS_TIMEOUT;
}

static NTSTATUS PsCreateSystemThread(PHANDLE out, ULONG access, PVOID oa, HANDLE process,
                                     PVOID client_id, void (*routine)(PVOID), PVOID context)
{
    MOCK_SYS_THREAD *t;
    unsigned long id = 0;
    (void)access; (void)oa; (void)process; (void)client_id;
    if (!NT_SUCCESS(g_mock_pscreate_rc)) {
        if (out != NULL) { *out = NULL; }
        return g_mock_pscreate_rc;
    }
    if (routine == NULL || out == NULL) {
        mock_violation("PsCreateSystemThread(bad args) %ld", 0);
        return STATUS_UNSUCCESSFUL;
    }
    if (g_mock_thread_n >= MOCK_MAX_THREADS) { return STATUS_UNSUCCESSFUL; }
    t = &g_mock_threads[g_mock_thread_n++];
    t->routine = routine;
    t->context = context;
    t->obj.magic = MOCK_THREAD_MAGIC;
    t->obj.h = CreateThread(NULL, 0, (MOCK_THUNK)mock_thread_thunk, t, 0, &id);
    t->obj.tid = id;
    if (t->obj.h == NULL) { return STATUS_UNSUCCESSFUL; }
    *out = (HANDLE)t;   /* handle == slot pointer; ObReferenceObjectByHandle maps it */
    return STATUS_SUCCESS;
}

static void PsTerminateSystemThread(NTSTATUS st)
{
    unsigned long d = __atomic_load_n(&g_mock_terminate_delay_ms, __ATOMIC_SEQ_CST);
    (void)st;
    if (d != 0u) { Sleep(d); }   /* 模拟"线程还没退干净"：调用方必须等，不能当已退出 */
    ExitThread(0);               /* never returns; production calls it at the end of the routine */
}

/* 最近一次创建的系统线程是否已经退出（0 ms 轮询）。 */
static int mock_last_thread_exited(void)
{
    if (g_mock_thread_n <= 0) { return 1; }
    return (WaitForSingleObject(g_mock_threads[g_mock_thread_n - 1].obj.h, 0) == 0u) ? 1 : 0;
}

static NTSTATUS ObReferenceObjectByHandle(HANDLE h, ACCESS_MASK access, POBJECT_TYPE type,
                                          KIRQL mode, PVOID *out, PVOID handle_info)
{
    (void)access; (void)mode; (void)handle_info;
    if (!NT_SUCCESS(g_mock_obref_rc)) { if (out != NULL) { *out = NULL; } return g_mock_obref_rc; }
    if (out == NULL || h == NULL) {
        mock_violation("ObReferenceObjectByHandle(bad args) %ld", 0);
        return STATUS_UNSUCCESSFUL;
    }
    if (type != *PsThreadType) {
        mock_violation("ObReferenceObjectByHandle(wrong type) %ld", 0);
        return STATUS_UNSUCCESSFUL;
    }
    {
        /* ★ 句柄 == 槽指针；返回的必须是槽里那个 MOCK_ETHREAD（KeWaitForSingleObject 按
         *   magic 分派对象类型）。旧实现直接把槽指针当对象返回 ⇒ 落回"unknown object"，
         *   WorkerStop 的等待等于没等（被判据掩盖：每次 stop 后面都跟一次 mock_reset）。 */
        MOCK_SYS_THREAD *t = (MOCK_SYS_THREAD *)h;
        if (t->obj.magic != MOCK_THREAD_MAGIC) {
            mock_violation("ObReferenceObjectByHandle(stale slot) %ld", 0);
            *out = NULL;
            return STATUS_UNSUCCESSFUL;
        }
        *out = (PVOID)&t->obj;   /* the slot lives as long as the mock */
    }
    return STATUS_SUCCESS;
}

static void ObDereferenceObject(PVOID obj) { (void)obj; }

/* Pump 引用的 worker 钩子不在切片清单里：测试给空实现（签名与生产一致）。 */
static void StfsWinWorkerReleaseCheck(HANDLE hUnused) { (void)hUnused; }

/* ★B5 之后 drain worker 每轮在 DrainOnce 之后多调一次 StfsWinSmartTick()（健康面
 *   周期采集，定义在 stfs_win.c:2481，远超切片区间；它要用 STFS_WIN_DEV 与
 *   g_stfs_mounted_dev）。切片里带进了 706 行的前向声明，链接期就缺这个符号 ——
 *   lld-link: undefined symbol: StfsWinSmartTick。这里给空实现，并留计数器：
 *   "worker 真的转到过这一轮"是可判的，不用靠线程时序猜。
 *   mock 必须与真 STFS_WIN_DEV 同源；B5 加了 api/ktbl/slots */
static LONG g_mock_smart_tick_n;
static void StfsWinSmartTick(void) { (void)__atomic_add_fetch(&g_mock_smart_tick_n, 1, __ATOMIC_SEQ_CST); }

/* 2026-12-01：worker 每 16 轮多调一次 StfsWinFlushLiveInstr()（运行期仪器发布；
 *   定义在 DriverEntry 之前，远超切片区间）⇒ 切片里带进前向声明、链接期缺符号。
 *   与 SmartTick 同理：给空实现 + 计数器，判据只关心"这一轮转到了"。
 *   为什么不把真实现搬进切片：它要写注册表，而那正是本切片要证明"调用线程从不进注册表"的东西。 */
static LONG g_mock_flush_live_n;
static void StfsWinFlushLiveInstr(void) { (void)__atomic_add_fetch(&g_mock_flush_live_n, 1, __ATOMIC_SEQ_CST); }

/* 2026-12-01：切片区间内只带进了这三个函数的**前向声明**（源码 588-590），
 *   定义在区间之外（2044+）⇒ 链接期缺符号。给与生产语义等价的极简实现：
 *   · FlushKey —— 记录"有人请求立即落键"（切片判据只关心调用面，不关心真写）；
 *   · ReadDword —— 参数读取：一律返回默认值（切片不测参数面）；
 *   · CreRingDump —— 环转储：空实现。 */
static unsigned long g_mock_flushkey_n;
static const WCHAR  *g_mock_flushkey_last;
static ULONG         g_mock_flushkey_val;
static void StfsWinDiagFlushKey(const WCHAR *name, ULONG val)
{ g_mock_flushkey_n++; g_mock_flushkey_last = name; g_mock_flushkey_val = val; }
static ULONG StfsWinDiagReadDword(const WCHAR *name, ULONG def) { (void)name; return def; }
static void StfsWinCreRingDump(void) { }

#endif /* MOCK_WIN_DRIVER_DIAG_H */
