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

/* ★2026-12-14（gate-sweep）：WDK 标量（UCHAR/WCHAR/PCWSTR/ULONG/LONG/LONGLONG/
 * ULONG64/LONG64/LONG_PTR/SIZE_T/NTSTATUS/PVOID/VOID/HANDLE/KIRQL/KSPIN_LOCK/
 * POBJECT_TYPE）、状态码、IRQL 与 Interlocked 统一来自 verify/mock_win_types.h
 * —— 原来这里为"切片一扩就缺类型"反复手补（2026-11-11 / 2026-12-14 两次），
 * 现在缺什么就往共用层加，5 个 mock 一起受益。
 * 本文件只保留**本切片建模的**注册表面类型与线程/事件模型。 */
#include "mock_win_types.h"
/* b222 selftest：DrainOnce 的 Rd* 读这些 40 外部符号；mock 给一份定义。 */
unsigned long long stfs_meta_dbg_rd_win_hit = 0ull;
unsigned long long stfs_meta_dbg_rd_win_fill = 0ull;
unsigned long long stfs_meta_dbg_rd_cache_hit = 0ull;
/* ★R2（task-9）：与 40/file.c 同名的 4 个调试计数（切片 mock）。 */
unsigned long long stfs_meta_dbg_dbuf_patch = 0ull;
unsigned long long stfs_meta_dbg_dbuf_patch_hit = 0ull;
unsigned long long stfs_meta_dbg_pref_128 = 0ull;
unsigned long long stfs_meta_dbg_pref_256 = 0ull;
unsigned long long stfs_meta_dbg_rs_try = 0ull, stfs_meta_dbg_rs_ok = 0ull, stfs_meta_dbg_rs_pe_fail = 0ull;
unsigned long long stfs_meta_dbg_rs_emit_rc = 0ull, stfs_meta_dbg_rs_fill_skip = 0ull, stfs_meta_dbg_rs_fill_fail = 0ull;
unsigned long long stfs_meta_dbg_rs_fill_rc = 0ull, stfs_meta_dbg_rs_ob = 0ull, stfs_meta_dbg_rs_nb = 0ull, stfs_meta_dbg_rs_old_mod = 0ull;
unsigned long long stfs_meta_dbg_rs_fill_rd_rc = 0ull, stfs_meta_dbg_rs_fill_hdr_rc = 0ull, stfs_meta_dbg_rs_fill_wr_rc = 0ull;
typedef struct _DEVICE_OBJECT *PDEVICE_OBJECT;   /* 2026-11-15：区域里新增了 PDEVICE_OBJECT 变量
   （`g_stfs_reg_pdo_temp`）—— mock 只需给指针类型，区域不解引用它。 */
/* ★2026-12-14（gate-green）：`StfsWinBootMs` 直接读 KUSER_SHARED_DATA 的 InterruptTime
 *   （stfs_win.c:1374/1379，为了不引入 KeQueryInterruptTime 的导入符号）。切片里有这两行 ⇒
 *   至少要给出类型名，否则编译失败。这里只按 WDK 的**真实布局**声明到 InterruptTime 为止
 *   （TickCountLowDeprecated@0 / TickCountMultiplier@4 / InterruptTime@8），不臆造其它字段。
 *   注意：0xFFFFF78000000000 是内核固定映射，用户态不可映射；本回归的判据不执行该分支
 *   （worker 的周期块要 DiagAutoDump != 0 才进），所以只要类型对、不真去解引用即可。 */
typedef struct _MOCK_KSYSTEM_TIME {
    volatile ULONG LowPart;
    volatile LONG  High1Time;
    volatile LONG  High2Time;
} KSYSTEM_TIME;
typedef struct _MOCK_KUSER_SHARED_DATA {
    ULONG        TickCountLowDeprecated;
    ULONG        TickCountMultiplier;
    KSYSTEM_TIME InterruptTime;
} KUSER_SHARED_DATA;
/* ★task-81：t22 真的进入周期块 ⇒ StfsWinBootMs 会读时钟；内核固定映射在用户态不可访问。
 *   selftest 把该表达式同长替换成 &g_mock_kt（值 0 ⇒ BootMs=0），其余代码原样执行。 */
static KSYSTEM_TIME g_mock_kt = {0, 0, 0};

/* x86_64 has a single calling convention; mingw still spells it __stdcall. */
#ifndef __stdcall
#define __stdcall
#endif

/* ---- 本切片专属：注册表面常量 ---- */
#define REG_DWORD 4
#define REG_SZ 1   /* ★task-81：切片现在包含真实 StfsWinDiagFlushStr（REG_SZ 落盘） */
#define REG_OPTION_NON_VOLATILE 0
#define KEY_WRITE 0x20006
#define THREAD_ALL_ACCESS 0x1FFFFF
#define OBJ_CASE_INSENSITIVE 0x00000040
#define OBJ_KERNEL_HANDLE    0x00000200
#define OBJ_OPENIF           0x00000002
#define KEY_READ             0x20019

/* UNICODE_STRING 在 mock_win_types.h（同 WDK 形状）。 */

typedef struct _OBJECT_ATTRIBUTES {
    ULONG Length;
    HANDLE RootDirectory;
    PUNICODE_STRING ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

/* LARGE_INTEGER 在 mock_win_types.h（union，同 WDK 形状）。 */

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
/* ★task-81：REG_SZ 写入次数（真实 FlushStr 旧路径的指纹：每调一次 = 1 次 SetValue(REG_SZ)）。
 *   不混进 g_mock_pub（那是有 DWORD 值可校验的发布列表）。 */
static unsigned long g_mock_setsz_calls;
/* ★task-81：StfsWinReadValueAtKey 对 DiagAutoDump 的返回值（0=关=默认，不影响既有用例）；
 *   设正数（如 1）即可让 DrainOnce 的周期块在下一轮进入（tick_n % (asec*10) == 0）。 */
static ULONG g_mock_diag_autodump;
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
    g_mock_setsz_calls = 0;
    g_mock_diag_autodump = 0;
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

/* ---------------- port I/O（COM1 / port9） ---------------- */
/* ★2026-12-14（gate-green）：`StfsWinSerialPutc` 直接写 COM1（stfs_win.c:768-774），`STFS_WIN_P9_PUT`
 *   在 STFS_WIN_PORT9 下写 0xE9。用户态没有 in/out 权限，所以按**硬件等价**语义打桩，而不是把
 *   驱动里的等待改成空转：
 *     · READ_PORT_UCHAR 在驱动里只被用来读 LSR（基址+5）的 bit5「发送保持寄存器空」——
 *       真实串口能收下一个字节时它就是 1 ⇒ 返回 0x20，有界等待（guard=100000）第一轮即退出。
 *     · WRITE_PORT_UCHAR 丢弃字节并计数，留作「本轮到底发没发过串口」的证据。
 *   纪律：stfs_win.c 的等待上限与调用点一个字都不改。 */
static unsigned long g_mock_port_writes;
static UCHAR READ_PORT_UCHAR(PUCHAR port) { (void)port; return 0x20u; }
static void WRITE_PORT_UCHAR(PUCHAR port, UCHAR v)
{
    (void)port;
    (void)v;
    (void)__atomic_add_fetch(&g_mock_port_writes, 1ul, __ATOMIC_SEQ_CST);
}

/* interlocked 全族（32 位 + 64 位，含 CompareExchange64 的"相等则换、返回旧值"语义）
 * 现在在 mock_win_types.h —— 这里不再各写一份。 */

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
    (void)idx;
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
    /* ★task-81：真实 FlushStr 走 REG_SZ（字符串载荷）。接受它、单独计数；DWORD 路径一字不动。 */
    if (type == REG_SZ) {
        /* len==0 是合法的空 REG_SZ（调用方传 chars==0 时生产同样会调用）。 */
        if (data == NULL || len > 256u || (len & 1u) != 0u) {
            mock_violation("bad REG_SZ payload len=%ld", (long)len);
            return STATUS_SUCCESS;
        }
        __atomic_add_fetch(&g_mock_setsz_calls, 1ul, __ATOMIC_SEQ_CST);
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
/* ★task-81：真实 StfsWinReadValueAtKey 会被闭包打桩成 return 0 ⇒ tick 周期块永远进不去。
 *   这里给可配置实现（代替自动桩）：只回答 DiagAutoDump 读取（0=关，默认；非 0 驱动周期块）。 */
static ULONG StfsWinReadValueAtKey(UNICODE_STRING *keyPath, PCWSTR name, ULONG def)
{
    (void)keyPath; (void)name;
    return (g_mock_diag_autodump != 0u) ? g_mock_diag_autodump : def;
}
static ULONG StfsWinDiagReadDword(const WCHAR *name, ULONG def) { (void)name; return def; }
static void StfsWinCreRingDump(void) { }

/* ★2026-12-14（gate-green）：worker 的周期块把**元数据引擎**的取证计数搬进深表
 *   （stfs_win.c:1518-1522，task-84/86：MapShardRdN/BlockIoN/BatchRdN/RdGateN/RdGateOkN）。
 *   这五个符号在 stfs_win.c 里只有 `extern` 声明（:736-740），真定义在**另一个 TU**
 *   ——40-元数据引擎/file.c:29/38/50/…；本切片只取 stfs_win.c ⇒ 链接期 undefined symbol。
 *   这里按真定义给零值全局：它们就是纯计数器，判据只关心「这一轮读到的是不是内存态的数」，
 *   不关心具体数值（真值要跑真实负载才有）。
 *   注意必须**外部链接**：源码里写的是 `extern`，改成 static 会报 static/non-static 冲突。 */
int                stfs_meta_dbg_blockio_n   = 0;
unsigned long long stfs_meta_dbg_mapshard_rd = 0ull;
unsigned long long stfs_meta_dbg_mapshard_hit = 0ull;
unsigned long long stfs_meta_dbg_subject_rows = 0ull;
unsigned long long stfs_meta_dbg_subject_rows_cap = 0ull;
unsigned long long stfs_meta_dbg_subject_rows_dead = 0ull;
unsigned long long stfs_meta_dbg_subject_row_full = 0ull;   /* R1 map-shard LRU hit */
unsigned long long stfs_meta_dbg_batch_rd_n  = 0ull;
/* ★task-129/130：40 事务提交数 / 30 设备写次数（真定义在 txn.c / storage.c）。
 *   切片只读它们（StfsWinFlushDiagPublish / 周期块），这里给零值定义供链接。 */
unsigned long long stfs_meta_dbg_txn_commit_n = 0ull;
unsigned long long stfs_st_dbg_dev_wr_calls   = 0ull;
/* ★task-10 P8：预测机 diag 计数（driver 通过独立 extern 读取；slice 只需链接桩）。 */
unsigned long long stfs_meta_dbg_pred_on = 0ull, stfs_meta_dbg_pred_str_n = 0ull;
unsigned long long stfs_meta_dbg_pred_req_n = 0ull, stfs_meta_dbg_pred_hit_n = 0ull, stfs_meta_dbg_pred_miss_n = 0ull;
unsigned long long stfs_meta_dbg_pred_bytes_n = 0ull, stfs_meta_dbg_pred_used_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_budget_skip_n = 0ull, stfs_meta_dbg_pred_quiet_skip_n = 0ull;
unsigned long long stfs_meta_dbg_pred_throttle_n = 0ull;
unsigned long long stfs_meta_dbg_nextwin_hit_n = 0ull, stfs_meta_dbg_nextwin_fill_n = 0ull, stfs_meta_dbg_nextwin_drop_n = 0ull;
unsigned long long stfs_meta_dbg_dirblk_hit_n = 0ull, stfs_meta_dbg_dirblk_miss_n = 0ull;
unsigned long long stfs_meta_dbg_name_hit_n = 0ull, stfs_meta_dbg_name_miss_n = 0ull, stfs_meta_dbg_name_bad_n = 0ull;
unsigned long long stfs_meta_dbg_pred_epoch_bump_n = 0ull, stfs_meta_dbg_pred_alias_n = 0ull;
unsigned long long stfs_meta_dbg_wrpred_loc_n = 0ull, stfs_meta_dbg_wrpred_win_n = 0ull;
/* task-263 P0（2027-01-01）：L2 + 在线自学习观测全局（driver diag 只读；slice 链接桩）。 */
unsigned long long stfs_meta_dbg_app_pred_hit_n = 0ull, stfs_meta_dbg_app_pred_miss_n = 0ull;
unsigned long long stfs_meta_dbg_app_files_pref_n = 0ull, stfs_meta_dbg_app_pref_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_app_pref_wasted_n = 0ull;
unsigned long long stfs_meta_dbg_role_append_n = 0ull, stfs_meta_dbg_role_rewrite_n = 0ull;
unsigned long long stfs_meta_dbg_role_cache_n = 0ull, stfs_meta_dbg_role_asset_n = 0ull;
unsigned long long stfs_meta_dbg_role_config_n = 0ull, stfs_meta_dbg_role_class_n = 0ull;
unsigned long long stfs_meta_dbg_app_img_n = 0ull;
unsigned long long stfs_meta_dbg_zero_hit_n = 0ull, stfs_meta_dbg_zero_ins_n = 0ull;
unsigned long long stfs_meta_dbg_alias_hit_n = 0ull, stfs_meta_dbg_alias_ins_n = 0ull;
unsigned long long stfs_meta_dbg_pred_attempt_n = 0ull, stfs_meta_dbg_pred_abstain_n = 0ull;
unsigned long long stfs_meta_dbg_pred_upd_n = 0ull, stfs_meta_dbg_pred_weak_upd_n = 0ull;
unsigned long long stfs_meta_dbg_pred_grant_bytes_n = 0ull, stfs_meta_dbg_pred_hit_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_waste_bytes_n = 0ull;
unsigned long long stfs_meta_dbg_pred_conf_low_n = 0ull, stfs_meta_dbg_pred_conf_mid_n = 0ull;
unsigned long long stfs_meta_dbg_pred_conf_high_n = 0ull;
unsigned long long stfs_meta_dbg_pred_explore_n = 0ull, stfs_meta_dbg_pred_backoff_n = 0ull;
unsigned long long g_file_rd_gate_n          = 0ull;
unsigned long long g_file_rd_gate_ok_n       = 0ull;

/* ★task-127（判据② 第二半）：30 层**提交窗口写合并**的自证计数（storage.c:228-265）。
 *   驱动侧只在深表发布里读它们（StfsWinDiagDrainOnce / StfsWinDiagFlushKey 的 Wc* 键），
 *   切片只取 stfs_win.c ⇒ 真定义在 30-存储抽象层/storage.c 不在本 TU 里 ⇒ 链接缺符号。
 *   这里按真定义给零值全局 + stfs_st_write_window_on 的零值实现：它们都是只读计数
 *   （窗口开关默认 0），判据只关心「读到的是内存态的数」，不关心数值（真值要跑真实负载才有）。
 *   必须**外部链接**（源码写的是 extern，改 static 会报 static/non-static 冲突）。 */
int                stfs_st_write_window_on(void) { return 0; }
unsigned long long g_stfs_st_wcwin_buffered    = 0ull;
unsigned long long g_stfs_st_wcwin_flushed     = 0ull;
unsigned long long g_stfs_st_wcwin_runs        = 0ull;
unsigned long long g_stfs_st_wcwin_begin_calls = 0ull;
unsigned long long g_stfs_st_wcwin_begin_ok    = 0ull;
unsigned long long g_stfs_st_wcwin_rej[6]      = { 0ull };

#endif /* MOCK_WIN_DRIVER_DIAG_H */

/* b254/b253p：diag worker 切片引用的 sink；测试不跑真实 dump。 */
static void StfsWinSynWaitDump(void) {}
static void StfsWinErrBeaconDrain(void) {}
static void StfsWinCoolingTick(void) {}
static void StfsWinRecycleTick(void) {}
static void StfsWinCompressTick(void) {}
static void StfsWinVerifyDeepTick(void) {}
static BOOLEAN StfsWinDiagBuildProofRetry(void) { return FALSE; }
