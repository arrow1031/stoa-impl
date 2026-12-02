/* mock_win_driver_share.h -- kernel API mock for verify/selftest_driver_share.py.
 *
 * Scope: the open-table slice of windows-driver/stfs_win.c (share modes + delete
 * pending), mechanically extracted between the @slice markers. The mock models:
 *   - a real ERESOURCE (owner-tracking, PASSIVE-only, blocking: concurrent opens
 *     really contend) -- acquiring it at IRQL>PASSIVE records a violation;
 *   - NonPagedPool accounting (allocations are counted; leaks are visible);
 *   - the diagnostic sink (StfsWinDiag) so health counters can be asserted.
 * Not modelled: real IRPs, file objects, the core metadata engine.
 */
#ifndef MOCK_WIN_DRIVER_SHARE_H
#define MOCK_WIN_DRIVER_SHARE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

typedef uint8_t  UCHAR, *PUCHAR, BOOLEAN;
typedef uint16_t WCHAR, *PWCHAR;
typedef uint32_t ULONG, *PULONG;
typedef uint32_t ACCESS_MASK;
typedef int32_t  LONG, *PLONG;
typedef int64_t  LONGLONG;
typedef uint64_t ULONG_PTR;
typedef size_t   SIZE_T;
typedef int32_t  NTSTATUS;
typedef void    *PVOID;
typedef void     VOID;
typedef void    *HANDLE;
typedef uint8_t  KIRQL, *PKIRQL;

#define TRUE  1
#define FALSE 0
#ifndef NULL
#define NULL ((void *)0)
#endif
#define UNREFERENCED_PARAMETER(p) ((void)(p))

#define PASSIVE_LEVEL  0
#define DISPATCH_LEVEL 2

#define STATUS_SUCCESS          ((NTSTATUS)0x00000000L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)
#define STATUS_SHARING_VIOLATION ((NTSTATUS)0xC0000043L)
#define STATUS_DELETE_PENDING    ((NTSTATUS)0xC0000056L)
#define STATUS_NAME_TOO_LONG     ((NTSTATUS)0xC0000106L)
#define NT_SUCCESS(s)            (((NTSTATUS)(s)) >= 0)

#define NonPagedPool 1u
/* Pool tag is a 4-char kernel constant; its value is irrelevant to the tests. */
#ifndef STFS_WIN_TAG
#define STFS_WIN_TAG 'StFS'
#endif

/* Access / share bits used by the slice (values match the WDK). */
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

/* A0 的共享位映射（open-core 切片在 :1010 调它）：值必须与 fs-api-design/stfs.h 的
 * stfs_share_t 一致（READ=1<<0 / WRITE=1<<1 / DELETE=1<<2）。真实实现在
 * A0-Windows集成层/semantics.c；这里给**同语义替身**，因为判据测的是"驱动怎么用映射结果"
 * （共享矩阵/删除中/最后清理者），不是映射函数本身——映射函数自己有 test_winmap.c。
 * ⚠️ 曾经这里缺这三个常量与这个函数 ⇒ 切片编译失败 ⇒ **R8-L1 的牙是哑的**（判据从未真正跑过）。 */
typedef int stfs_status_t;
#define STFS_OK            0
#define STFS_SHARE_READ    (1u << 0)
#define STFS_SHARE_WRITE   (1u << 1)
#define STFS_SHARE_DELETE  (1u << 2)

static inline stfs_status_t stfs_win_map_share_flags(uint32_t win_share, uint64_t *out_share)
{
    uint64_t s = 0ull;

    if (out_share == NULL) { return 1; }   /* != STFS_OK */
    if ((win_share & FILE_SHARE_READ)   != 0u) { s |= (uint64_t)STFS_SHARE_READ; }
    if ((win_share & FILE_SHARE_WRITE)  != 0u) { s |= (uint64_t)STFS_SHARE_WRITE; }
    if ((win_share & FILE_SHARE_DELETE) != 0u) { s |= (uint64_t)STFS_SHARE_DELETE; }
    *out_share = s;
    return STFS_OK;
}

/* Subject / handle: same field names the slice uses (kind/a/b + gen). */
typedef struct {
    uint32_t kind;
    uint32_t reserved0;
    uint64_t a;
    uint64_t b;
    int64_t  gen;
    uint64_t reserved1;
} stfs_subject_t;

typedef uint64_t stfs_handle_t;

/* ---------------- bookkeeping ---------------- */
#define MOCK_MAX_DIAG 512
#define MOCK_MAX_VIOL 32

typedef struct { WCHAR name[32]; ULONG value; } MOCK_DIAG;

static MOCK_DIAG     g_mock_diag[MOCK_MAX_DIAG];
static int           g_mock_diag_n;
static unsigned      g_mock_diag_lock;
static char          g_mock_viol[MOCK_MAX_VIOL][192];
static int           g_mock_viol_n;
static unsigned long g_mock_alloc_n;
static unsigned long g_mock_alloc_bytes;
static unsigned long g_mock_alloc_live;
static unsigned long g_mock_lock_waits;
static _Thread_local KIRQL g_mock_irql = PASSIVE_LEVEL;

static void mock_lock(void)   { while (__atomic_exchange_n(&g_mock_diag_lock, 1u, __ATOMIC_ACQUIRE)) { } }
static void mock_unlock(void) { __atomic_store_n(&g_mock_diag_lock, 0u, __ATOMIC_RELEASE); }

static void mock_violation(const char *fmt, long a)
{
    int i = __atomic_fetch_add(&g_mock_viol_n, 1, __ATOMIC_SEQ_CST);
    if (i < MOCK_MAX_VIOL) { snprintf(g_mock_viol[i], sizeof(g_mock_viol[0]), fmt, a); }
}

static int mock_violations(void) { return __atomic_load_n(&g_mock_viol_n, __ATOMIC_SEQ_CST); }

static void mock_reset(void)
{
    memset(g_mock_diag, 0, sizeof(g_mock_diag));
    memset(g_mock_viol, 0, sizeof(g_mock_viol));
    g_mock_diag_n = 0;
    g_mock_viol_n = 0;
    g_mock_alloc_n = 0;
    g_mock_alloc_bytes = 0;
    g_mock_alloc_live = 0;
    g_mock_lock_waits = 0;
    g_mock_irql = PASSIVE_LEVEL;
}

static int mock_diag_find(const WCHAR *name, ULONG *out)
{
    int i, kindex = -1;
    mock_lock();
    for (i = g_mock_diag_n - 1; i >= 0; i--) {
        const WCHAR *a = g_mock_diag[i].name, *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == 0 && *b == 0) { kindex = i; break; }
    }
    if (kindex >= 0 && out != NULL) { *out = g_mock_diag[kindex].value; }
    mock_unlock();
    return kindex >= 0 ? 1 : 0;
}

/* ---------------- IRQL ---------------- */
static KIRQL KeGetCurrentIrql(void) { return g_mock_irql; }
static void mock_set_irql(KIRQL k) { g_mock_irql = k; }

/* ---------------- pool (counted) ---------------- */
static void *ExAllocatePoolWithTag(ULONG type, SIZE_T bytes, ULONG tag)
{
    void *p = malloc(bytes == 0 ? 1 : bytes);
    (void)type; (void)tag;
    if (p != NULL) {
        g_mock_alloc_n++;
        g_mock_alloc_bytes += (unsigned long)bytes;
        g_mock_alloc_live++;
    }
    return p;
}

static void ExFreePoolWithTag(void *p, ULONG tag)
{
    (void)tag;
    if (p == NULL) { return; }
    if (g_mock_alloc_live > 0) { g_mock_alloc_live--; }
    free(p);
}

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

/* ---------------- ERESOURCE (real, PASSIVE-only, owner-recursive) ----------------
 * A blocking lock: concurrent opens really contend. Acquiring at IRQL>PASSIVE is a
 * violation (the slice is supposed to guard before calling us; if it does not, the
 * violation is recorded AND the acquisition fails, exactly like the kernel would bugcheck). */
typedef struct {
    volatile long owner;      /* thread id, 0 = free */
    volatile long depth;
    volatile long inited;
} ERESOURCE;

extern unsigned long __stdcall GetCurrentThreadId(void);
extern void __stdcall Sleep(unsigned long ms);

static NTSTATUS ExInitializeResourceLite(ERESOURCE *r)
{
    if (r == NULL) { mock_violation("ExInitializeResourceLite(NULL) %ld", 0); return STATUS_INVALID_PARAMETER; }
    r->owner = 0;
    r->depth = 0;
    r->inited = 1;
    return STATUS_SUCCESS;
}

static VOID ExDeleteResourceLite(ERESOURCE *r)
{
    if (r == NULL) { mock_violation("ExDeleteResourceLite(NULL) %ld", 0); return; }
    if (r->depth != 0) { mock_violation("ExDeleteResourceLite while held depth=%ld", (long)r->depth); }
    r->inited = 0;
}

static BOOLEAN ExAcquireResourceExclusiveLite(ERESOURCE *r, BOOLEAN wait)
{
    long me = (long)GetCurrentThreadId();
    (void)wait;
    if (r == NULL || r->inited == 0) {
        mock_violation("ExAcquireResourceExclusiveLite on a dead resource %ld", 0);
        return FALSE;
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        mock_violation("ERESOURCE acquired at IRQL=%ld (must be PASSIVE)", (long)KeGetCurrentIrql());
        return FALSE;
    }
    for (;;) {
        long o = __atomic_load_n(&r->owner, __ATOMIC_SEQ_CST);
        if (o == 0) {
            if (__atomic_compare_exchange_n(&r->owner, &o, me, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { break; }
        } else if (o == me) {
            break;   /* recursive (ERESOURCE allows it by the owner) */
        } else {
            g_mock_lock_waits++;
            Sleep(0);
        }
    }
    r->depth++;
    return TRUE;
}

static void ExReleaseResourceLite(ERESOURCE *r)
{
    if (r == NULL || r->inited == 0) { mock_violation("ExReleaseResourceLite on a dead resource %ld", 0); return; }
    if (r->owner != (long)GetCurrentThreadId()) {
        mock_violation("ExReleaseResourceLite by a non-owner %ld", 0);
        return;
    }
    if (r->depth > 0) { r->depth--; }
    if (r->depth == 0) { __atomic_store_n(&r->owner, 0, __ATOMIC_SEQ_CST); }
}

/* ---------------- diagnostic sink ---------------- */
static void StfsWinDiag(const WCHAR *name, ULONG value)
{
    int i;
    if (name == NULL) { mock_violation("StfsWinDiag(NULL) %ld", 0); return; }
    mock_lock();
    if (g_mock_diag_n < MOCK_MAX_DIAG) {
        i = 0;
        while (i < (int)(sizeof(g_mock_diag[0].name) / sizeof(WCHAR)) - 1 && name[i] != 0) {
            g_mock_diag[g_mock_diag_n].name[i] = name[i];
            i++;
        }
        g_mock_diag[g_mock_diag_n].name[i] = 0;
        g_mock_diag[g_mock_diag_n].value = value;
        g_mock_diag_n++;
    }
    mock_unlock();
}

#endif /* MOCK_WIN_DRIVER_SHARE_H */
