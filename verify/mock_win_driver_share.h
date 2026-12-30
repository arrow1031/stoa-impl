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

/* ★2026-12-14（gate-sweep）：WDK 标量/状态码/访问共享位/Interlocked 与产品公开面
 * （stfs.h：stfs_status_t / stfs_handle_t / STFS_OK / stfs_subject_t）统一来自
 * verify/mock_win_types.h。本文件只保留**本切片建模的**内核对象：真 ERESOURCE、
 * 池记账、诊断槽，以及 A0 共享位映射的**同语义替身**。 */
#include "mock_win_types.h"

/* A0 的共享位映射（open-core 切片在 :1010 调它）：值必须与 fs-api-design/stfs.h 的
 * stfs_share_t 一致（READ=1<<0 / WRITE=1<<1 / DELETE=1<<2）。真实实现在
 * A0-Windows集成层/semantics.c；这里给**同语义替身**，因为判据测的是"驱动怎么用映射结果"
 * （共享矩阵/删除中/最后清理者），不是映射函数本身——映射函数自己有 test_winmap.c。
 * ⚠️ 曾经这里缺这三个常量与这个函数 ⇒ 切片编译失败 ⇒ **R8-L1 的牙是哑的**（判据从未真正跑过）。 */
/* STFS_SHARE_* 是 fs-api-design/stfs.h 里 stfs_share_t 的枚举值（READ=1<<0 /
 * WRITE=1<<1 / DELETE=1<<2）；stfs.h 不提供宏，故在此按同值给宏，供切片断言用。 */
#define STFS_SHARE_READ    ((uint64_t)(1u << 0))
#define STFS_SHARE_WRITE   ((uint64_t)(1u << 1))
#define STFS_SHARE_DELETE  ((uint64_t)(1u << 2))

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

/* stfs_subject_t / stfs_handle_t 现在来自 fs-api-design/stfs.h（真定义，40 B）。 */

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

/* RtlZeroMemory / Interlocked* 现在在 mock_win_types.h。 */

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

/* b257：slice 包含 StfsWinFileAttrs；补 WDK FILE_ATTRIBUTE_* 常量 */
#ifndef FILE_ATTRIBUTE_READONLY
#define FILE_ATTRIBUTE_READONLY 0x00000001u
#endif
#ifndef FILE_ATTRIBUTE_HIDDEN
#define FILE_ATTRIBUTE_HIDDEN 0x00000002u
#endif
#ifndef FILE_ATTRIBUTE_SYSTEM
#define FILE_ATTRIBUTE_SYSTEM 0x00000004u
#endif
#ifndef FILE_ATTRIBUTE_DIRECTORY
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#endif
#ifndef FILE_ATTRIBUTE_ARCHIVE
#define FILE_ATTRIBUTE_ARCHIVE 0x00000020u
#endif
#ifndef FILE_ATTRIBUTE_TEMPORARY
#define FILE_ATTRIBUTE_TEMPORARY 0x00000100u
#endif
#ifndef FILE_ATTRIBUTE_SPARSE_FILE
#define FILE_ATTRIBUTE_SPARSE_FILE 0x00000200u
#endif
#ifndef FILE_ATTRIBUTE_OFFLINE
#define FILE_ATTRIBUTE_OFFLINE 0x00001000u
#endif
#ifndef FILE_ATTRIBUTE_NOT_CONTENT_INDEXED
#define FILE_ATTRIBUTE_NOT_CONTENT_INDEXED 0x00002000u
#endif
