/* test_driver_share.inc.c -- share modes / delete-pending / open-table regression,
 * run against the mechanically sliced production code (no re-implementation).
 *
 * Judges (each one is a production requirement, not a mock artefact):
 *   A. share matrix is bidirectional -- table-driven against an independent oracle;
 *   B. delete-pending rejects every NEW open of the same subject, and nothing else;
 *   C. the墓碑 happens at the LAST cleanup, not the first;
 *   D. enumeration hides delete-pending objects (keyed by subject => survives rename);
 *   E. rename keeps the key (share/delete state follows the object);
 *   F. failures leave no trace (no half rows, no token) and the fixed table never grows;
 *   G. ERESOURCE is only taken at PASSIVE and the table is fully released on teardown.
 */
#include <stdarg.h>

static int g_fails;

static void check(int cond, const char *tag, const char *fmt, ...)
{
    va_list ap;
    char detail[256];
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    printf("CHECK %s %s | %s\n", cond ? "PASS" : "FAIL", tag, detail);
    if (!cond) { g_fails++; }
}

static STFS_WIN_OPENS g_tab;
static int g_tab_up;

static int tab_up(void)
{
    mock_reset();
    g_tab_up = NT_SUCCESS(StfsWinOpenTabInit(&g_tab)) ? 1 : 0;
    return g_tab_up;
}

static void tab_down(void)
{
    if (g_tab_up) { StfsWinOpenTabFree(&g_tab); g_tab_up = 0; }
}

static stfs_subject_t subj_of(uint32_t kind, uint64_t a, uint64_t b)
{
    stfs_subject_t s;
    memset(&s, 0, sizeof(s));
    s.kind = kind;
    s.a = a;
    s.b = b;
    return s;
}

#define SUBJ_FILE 1u
#define SUBJ_DIR  2u

/* Independent oracle of the Windows share matrix (written per-direction, on purpose). */
static int ref_conflict(int ear, int eaw, int ead, int esr, int esw, int esd,
                        int nar, int naw, int nad, int nsr, int nsw, int nsd)
{
    /* new access vs existing share */
    if (nar && !esr) { return 1; }
    if (naw && !esw) { return 1; }
    if (nad && !esd) { return 1; }
    /* existing access vs new share */
    if (ear && !nsr) { return 1; }
    if (eaw && !nsw) { return 1; }
    if (ead && !nsd) { return 1; }
    return 0;
}

static void req_fill(STFS_WIN_OPEN_REQ *r, int ar, int aw, int ad, int sr, int sw, int sd)
{
    memset(r, 0, sizeof(*r));
    r->acc_read = (uint32_t)ar;
    r->acc_write = (uint32_t)aw;
    r->acc_delete = (uint32_t)ad;
    r->sh_read = (uint32_t)sr;
    r->sh_write = (uint32_t)sw;
    r->sh_delete = (uint32_t)sd;
}

/* Enter one open; returns the NTSTATUS from production. */
static NTSTATUS enter(int ar, int aw, int ad, int sr, int sw, int sd,
                      const stfs_subject_t *s, uint64_t *tok)
{
    STFS_WIN_OPEN_REQ r;
    STFS_WIN_OPEN_KEY k;
    req_fill(&r, ar, aw, ad, sr, sw, sd);
    StfsWinOpenKeyOf(s, &k);
    return StfsWinOpenEnter(&g_tab, &k, &r, (stfs_handle_t)0, tok);
}

static int bits_of(int v) { return v ? 1 : 0; }

/* ---------------- t1: basic allow / deny cases ---------------- */
static void t1_basic(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 10u, 0u);
    uint64_t a = 0u, b = 0u;
    NTSTATUS rc;

    check(tab_up() != 0, "t1.table_init", "StfsWinOpenTabInit failed");
    rc = enter(1, 0, 0, 1, 1, 1, &s, &a);
    check(NT_SUCCESS(rc) && a != 0u, "t1.first_open_ok", "rc=%08x tok=%llu",
          (unsigned)rc, (unsigned long long)a);
    rc = enter(1, 1, 0, 1, 1, 1, &s, &b);
    check(NT_SUCCESS(rc), "t1.second_compatible_ok", "rc=%08x (share=all)", (unsigned)rc);
    check(g_tab.used == 2u && g_tab.live == 2, "t1.two_rows", "used=%u live=%ld",
          g_tab.used, (long)g_tab.live);
    tab_down();

    /* exclusive (share=0, write) then a read open => violation */
    check(tab_up() != 0, "t1.table_init2", "init failed");
    rc = enter(0, 1, 0, 0, 0, 0, &s, &a);
    check(NT_SUCCESS(rc), "t1.exclusive_open", "rc=%08x", (unsigned)rc);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &b);
    check(rc == STATUS_SHARING_VIOLATION, "t1.exclusive_blocks_read", "rc=%08x", (unsigned)rc);
    check(g_tab.used == 1u && g_tab.share_viol == 1, "t1.violation_counted",
          "used=%u share_viol=%ld", g_tab.used, (long)g_tab.share_viol);
    check(b == 0u, "t1.no_token_on_failure", "tok=%llu (must stay 0)",
          (unsigned long long)b);
    tab_down();
}

/* ---------------- t2: full 4096-case matrix against the oracle ---------------- */
static void t2_matrix(void)
{
    int ea, es, na, ns;
    int cases = 0, bad = 0;

    for (ea = 0; ea < 8; ea++) {          /* existing access bits */
        for (es = 0; es < 8; es++) {      /* existing share bits */
            for (na = 0; na < 8; na++) {  /* new access bits */
                for (ns = 0; ns < 8; ns++) {
                    stfs_subject_t s = subj_of(SUBJ_FILE, 77u, 0u);
                    STFS_WIN_OPEN_REQ r;
                    STFS_WIN_OPEN_KEY k;
                    uint64_t tok = 0u;
                    NTSTATUS rc1, rc2;
                    int want, got;

                    if (tab_up() == 0) { check(0, "t2.init", "init failed"); return; }
                    rc1 = enter(bits_of(ea & 1), bits_of(ea & 2), bits_of(ea & 4),
                                bits_of(es & 1), bits_of(es & 2), bits_of(es & 4),
                                &s, &tok);
                    if (!NT_SUCCESS(rc1)) { tab_down(); bad++; continue; }
                    req_fill(&r, bits_of(na & 1), bits_of(na & 2), bits_of(na & 4),
                             bits_of(ns & 1), bits_of(ns & 2), bits_of(ns & 4));
                    StfsWinOpenKeyOf(&s, &k);
                    rc2 = StfsWinOpenEnter(&g_tab, &k, &r, (stfs_handle_t)0, NULL);
                    want = ref_conflict(bits_of(ea & 1), bits_of(ea & 2), bits_of(ea & 4),
                                        bits_of(es & 1), bits_of(es & 2), bits_of(es & 4),
                                        bits_of(na & 1), bits_of(na & 2), bits_of(na & 4),
                                        bits_of(ns & 1), bits_of(ns & 2), bits_of(ns & 4));
                    got = (rc2 == STATUS_SHARING_VIOLATION) ? 1 : 0;
                    if (want != got) {
                        if (bad < 5) {
                            printf("INFO t2 mismatch: e(acc=%x sh=%x) n(acc=%x sh=%x) want=%d rc=%08x\n",
                                   (unsigned)ea, (unsigned)es, (unsigned)na, (unsigned)ns,
                                   want, (unsigned)rc2);
                        }
                        bad++;
                    }
                    if (NT_SUCCESS(rc2) && !want) { (void)StfsWinOpenLeave(&g_tab, 0u); }
                    cases++;
                    tab_down();
                }
            }
        }
    }
    check(cases == 4096, "t2.matrix_cases", "cases=%d (need 4096)", cases);
    check(bad == 0, "t2.share_matrix", "mismatches vs oracle=%d (bidirectional share matrix)", bad);
}

/* ---------------- t3: delete-pending rejects new opens ---------------- */
static void t3_delete_pending(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 11u, 0u);
    stfs_subject_t other = subj_of(SUBJ_FILE, 12u, 0u);
    STFS_WIN_OPEN_KEY k;
    uint64_t a = 0u, b = 0u;
    NTSTATUS rc;
    int marked;

    check(tab_up() != 0, "t3.table_init", "init failed");
    rc = enter(1, 0, 0, 1, 1, 1, &s, &a);
    check(NT_SUCCESS(rc), "t3.open_marker", "rc=%08x", (unsigned)rc);
    StfsWinOpenKeyOf(&s, &k);
    marked = (int)StfsWinOpenMarkDelete(&g_tab, &k, TRUE);
    check(marked == 1, "t3.mark_one_row", "marked=%d", marked);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &b);
    check(rc == STATUS_DELETE_PENDING, "t3.new_open_delete_pending",
          "rc=%08x (must be DELETE_PENDING)", (unsigned)rc);
    check(g_tab.delpend_hit == 1, "t3.delpend_counted", "delpend_hit=%ld", (long)g_tab.delpend_hit);
    check(StfsWinOpenHidden(&g_tab, &s) != FALSE, "t3.hidden", "delete-pending must be hidden");
    /* another file is unaffected */
    rc = enter(1, 0, 0, 1, 1, 1, &other, &b);
    check(NT_SUCCESS(rc), "t3.other_subject_ok", "rc=%08x (must not be blocked)", (unsigned)rc);
    check(StfsWinOpenIsLast(&g_tab, a) != FALSE, "t3.marking_is_last", "token=%llu",
          (unsigned long long)a);
    /* clearing the mark restores opens */
    (void)StfsWinOpenMarkDelete(&g_tab, &k, FALSE);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &b);
    check(NT_SUCCESS(rc), "t3.mark_cleared", "rc=%08x (DeleteFile=FALSE must unmark)", (unsigned)rc);
    tab_down();
}

/* ---------------- t4:墓碑 only at the LAST cleanup ---------------- */
static void t4_last_cleanup(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 21u, 0u);
    STFS_WIN_OPEN_KEY k;
    uint64_t a = 0u, b = 0u;
    uint32_t remain;

    check(tab_up() != 0, "t4.table_init", "init failed");
    (void)enter(1, 0, 0, 1, 1, 1, &s, &a);
    (void)enter(1, 0, 0, 1, 1, 1, &s, &b);
    StfsWinOpenKeyOf(&s, &k);
    (void)StfsWinOpenMarkDelete(&g_tab, &k, TRUE);
    check(StfsWinOpenIsLast(&g_tab, a) == FALSE, "t4.not_last_both", "two rows => neither is last");
    check(StfsWinOpenIsLast(&g_tab, b) == FALSE, "t4.not_last_both2", "two rows => neither is last");
    remain = StfsWinOpenLeave(&g_tab, a);
    check(remain == 1u, "t4.first_leave_remains", "remain=%u (must be 1)", remain);
    check(StfsWinOpenDeletePending(&g_tab, &k) != FALSE, "t4.still_pending_after_first_leave",
          "delete-pending must survive until the last handle");
    check(StfsWinOpenIsLast(&g_tab, b) != FALSE, "t4.second_is_last", "remain should be 1");
    remain = StfsWinOpenLeave(&g_tab, b);
    check(remain == 0u, "t4.last_leave_zero", "remain=%u (must be 0 => caller removes)", remain);
    check(StfsWinOpenDeletePending(&g_tab, &k) == FALSE, "t4.pending_cleared_when_empty",
          "no rows => nothing left to hide");
    check(g_tab.used == 0u && g_tab.live == 0, "t4.table_empty", "used=%u live=%ld",
          g_tab.used, (long)g_tab.live);
    tab_down();
}

/* ---------------- t5: rename keeps the key (delete/share follow the object) ---- */
static void t5_rename_keeps_key(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 31u, 0u);
    stfs_subject_t other = subj_of(SUBJ_FILE, 32u, 0u);
    STFS_WIN_OPEN_KEY k;
    uint64_t a = 0u, tok = 0u;
    NTSTATUS rc;
    int touched;

    check(tab_up() != 0, "t5.table_init", "init failed");
    (void)enter(0, 1, 0, 0, 0, 0, &s, &a);
    StfsWinOpenKeyOf(&s, &k);
    /* rename: only the parent record changes; the key (subject) is rename-invariant */
    touched = (int)StfsWinOpenRename(&g_tab, &k, (stfs_handle_t)0x1234u);
    check(touched == 1, "t5.rename_updates_row", "rows updated=%d", touched);
    check(g_tab.renames == 1, "t5.rename_counted", "renames=%ld", (long)g_tab.renames);
    check(g_tab.ent[0].parent == (stfs_handle_t)0x1234u, "t5.rename_parent_recorded",
          "parent=%llu", (unsigned long long)g_tab.ent[0].parent);
    /* the exclusive open still blocks (share state follows the object) */
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
    check(rc == STATUS_SHARING_VIOLATION, "t5.share_survives_rename",
          "rc=%08x (must still be blocked after rename)", (unsigned)rc);
    /* and marking delete after the rename still hides that object */
    (void)StfsWinOpenMarkDelete(&g_tab, &k, TRUE);
    check(StfsWinOpenHidden(&g_tab, &s) != FALSE, "t5.hidden_survives_rename",
          "delete-pending must follow the renamed object");
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
    check(rc == STATUS_DELETE_PENDING, "t5.delete_pending_survives_rename",
          "rc=%08x", (unsigned)rc);
    /* a different object is neither blocked nor hidden */
    {
        STFS_WIN_OPEN_KEY ko;
        StfsWinOpenKeyOf(&other, &ko);
        check(StfsWinOpenHidden(&g_tab, &other) == FALSE, "t5.other_not_hidden",
              "another subject must not be hidden");
        check(StfsWinOpenRename(&g_tab, &ko, (stfs_handle_t)9u) == 0u,
              "t5.rename_unknown_subject", "renaming an unopened subject touches nothing");
    }
    tab_down();
}

/* ---------------- t6: overflow is honest and leaves no trace ---------------- */
static void t6_overflow(void)
{
    uint32_t i;
    uint64_t tok = 0u, tok2 = 0u;
    stfs_subject_t s;
    NTSTATUS rc;
    unsigned long bytes;

    check(tab_up() != 0, "t6.table_init", "init failed");
    bytes = g_mock_alloc_bytes;
    check(g_mock_alloc_n == 1, "t6.single_allocation", "alloc calls=%lu (one table, fixed size)",
          g_mock_alloc_n);
    check(g_tab.cap == (uint32_t)STFS_WIN_OPEN_MAX, "t6.fixed_cap", "cap=%u", g_tab.cap);
    check(bytes == (unsigned long)((SIZE_T)g_tab.cap * sizeof(STFS_WIN_OPEN_ENT)),
          "t6.alloc_size_matches", "bytes=%lu (must equal cap*sizeof(entry))", bytes);
    /* the diagnostic sink sees the capacity (agent can verify it on a live box) */
    {
        ULONG v = 0;
        check(mock_diag_find(L"OpenCap", &v) && v == (ULONG)STFS_WIN_OPEN_MAX,
              "t6.cap_visible", "OpenCap=%lu", (unsigned long)v);
    }
    for (i = 0u; i < g_tab.cap; i++) {
        s = subj_of(SUBJ_FILE, 1000u + i, 0u);
        rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
        if (!NT_SUCCESS(rc)) { break; }
    }
    check(i == g_tab.cap, "t6.filled", "filled=%u cap=%u", i, g_tab.cap);
    s = subj_of(SUBJ_FILE, 9999u, 0u);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok2);
    check(rc == STATUS_INSUFFICIENT_RESOURCES, "t6.overflow_rejected",
          "rc=%08x (must fail honestly, never silently skip sharing)", (unsigned)rc);
    check(g_tab.overflow == 1, "t6.overflow_counted", "overflow=%ld", (long)g_tab.overflow);
    check(tok2 == 0u, "t6.no_token_on_overflow", "tok=%llu", (unsigned long long)tok2);
    check(g_tab.used == g_tab.cap, "t6.no_half_row", "used=%u cap=%u", g_tab.used, g_tab.cap);
    /* freeing one slot makes room again */
    (void)StfsWinOpenLeave(&g_tab, tok);
    check(g_tab.used == g_tab.cap - 1u, "t6.leave_frees", "used=%u", g_tab.used);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok2);
    check(NT_SUCCESS(rc), "t6.refill_ok", "rc=%08x", (unsigned)rc);
    check(g_mock_alloc_n == 1, "t6.no_growth", "alloc calls=%lu (table must never grow)",
          g_mock_alloc_n);
    tab_down();
    check(g_mock_alloc_live == 0, "t6.no_leak", "live allocations=%lu", g_mock_alloc_live);
}

/* ---------------- t7: teardown / late-close safety ---------------- */
static void t7_teardown(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 41u, 0u);
    STFS_WIN_OPEN_KEY k;
    uint64_t a = 0u, tok = 0u;

    check(tab_up() != 0, "t7.table_init", "init failed");
    (void)enter(1, 0, 0, 1, 1, 1, &s, &a);
    StfsWinOpenKeyOf(&s, &k);
    StfsWinOpenTabFree(&g_tab);
    g_tab_up = 0;
    check(g_tab.ent == NULL && g_tab.cap == 0u, "t7.freed", "ent=%p cap=%u",
          (void *)g_tab.ent, g_tab.cap);
    check(g_mock_alloc_live == 0, "t7.pool_released", "live allocations=%lu", g_mock_alloc_live);
    /* late close after teardown must be a no-op, not a crash / double free */
    check(StfsWinOpenLeave(&g_tab, a) == 0u, "t7.late_leave_safe", "leave after free");
    check(StfsWinOpenDeletePending(&g_tab, &k) == FALSE, "t7.late_pending_safe",
          "delete-pending after free");
    check(StfsWinOpenIsLast(&g_tab, a) == FALSE, "t7.late_islost_safe", "is-last after free");
    tok = 0u;
    check(!NT_SUCCESS(StfsWinOpenEnter(&g_tab, &k, &(STFS_WIN_OPEN_REQ){0}, (stfs_handle_t)0, &tok)),
          "t7.enter_after_free", "enter after free must fail cleanly");
    check(mock_violations() == 0, "t7.no_violation", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t8: ERESOURCE only at PASSIVE ---------------- */
static void t8_irql_guard(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 51u, 0u);
    uint64_t tok = 0u;
    NTSTATUS rc;

    check(tab_up() != 0, "t8.table_init", "init failed");
    mock_set_irql(DISPATCH_LEVEL);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
    mock_set_irql(PASSIVE_LEVEL);
    check(!NT_SUCCESS(rc), "t8.irql_rejected", "rc=%08x at DISPATCH (must fail)", (unsigned)rc);
    check(g_tab.lock_bad_irql == 1, "t8.irql_counted", "OpenIrqlBad=%ld", (long)g_tab.lock_bad_irql);
    check(g_tab.used == 0u, "t8.no_row_at_irql", "used=%u", g_tab.used);
    check(mock_violations() == 0, "t8.lock_never_taken",
          "violations=%d first=%s (ERESOURCE must never be taken above PASSIVE)",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
    check(NT_SUCCESS(rc), "t8.passive_ok", "rc=%08x", (unsigned)rc);
    tab_down();
}

/* ---------------- t9: token discipline ---------------- */
static void t9_tokens(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 61u, 0u);
    uint64_t a = 0u, b = 0u;

    check(tab_up() != 0, "t9.table_init", "init failed");
    (void)enter(1, 0, 0, 1, 1, 1, &s, &a);
    (void)enter(1, 0, 0, 1, 1, 1, &s, &b);
    check(a != 0u && b != 0u && a != b, "t9.unique_tokens", "a=%llu b=%llu",
          (unsigned long long)a, (unsigned long long)b);
    check(StfsWinOpenLeave(&g_tab, 0u) == 0u, "t9.zero_token_noop", "leave(0)");
    check(StfsWinOpenLeave(&g_tab, 987654321ull) == 0u, "t9.unknown_token_noop",
          "leave(unknown)");
    check(g_tab.live == 2, "t9.live_unchanged_by_noop", "live=%ld", (long)g_tab.live);
    (void)StfsWinOpenLeave(&g_tab, a);
    check(StfsWinOpenLeave(&g_tab, a) == 0u, "t9.double_leave_noop", "second leave");
    check(g_tab.live == 1, "t9.live_after_double_leave", "live=%ld (must be 1)", (long)g_tab.live);
    tab_down();
}

/* ---------------- t10: subject identity (gen is NOT part of the key) ------- */
static void t10_subject_identity(void)
{
    stfs_subject_t s1 = subj_of(SUBJ_FILE, 71u, 0u);
    stfs_subject_t s2 = subj_of(SUBJ_FILE, 71u, 0u);
    stfs_subject_t s3 = subj_of(SUBJ_FILE, 72u, 0u);
    uint64_t a = 0u, b = 0u;
    NTSTATUS rc;

    s2.gen = 5;   /* same object, newer cache generation */
    check(tab_up() != 0, "t10.table_init", "init failed");
    (void)enter(0, 1, 0, 0, 0, 0, &s1, &a);
    rc = enter(1, 0, 0, 1, 1, 1, &s2, &b);
    check(rc == STATUS_SHARING_VIOLATION, "t10.gen_ignored",
          "rc=%08x (generation must not create a new key)", (unsigned)rc);
    rc = enter(1, 0, 0, 1, 1, 1, &s3, &b);
    check(NT_SUCCESS(rc), "t10.other_file_ok", "rc=%08x", (unsigned)rc);
    check(g_tab.live == 2, "t10.live", "live=%ld", (long)g_tab.live);
    tab_down();
}

/* ---------------- t11: concurrent contention on one subject --------------- */
#define T11_THREADS 8

static volatile long g_t11_attempts;
static volatile long g_t11_ok;
static volatile long g_t11_viol;
static uint64_t      g_t11_tokens[T11_THREADS];

static unsigned long __stdcall t11_open(void *arg)
{
    int idx = (int)(intptr_t)arg;
    stfs_subject_t s = subj_of(SUBJ_FILE, 81u, 0u);
    uint64_t tok = 0u;
    NTSTATUS rc = enter(0, 1, 0, 0, 0, 0, &s, &tok);   /* exclusive: only one may hold */
    if (NT_SUCCESS(rc)) {
        __atomic_add_fetch(&g_t11_ok, 1, __ATOMIC_SEQ_CST);
        g_t11_tokens[idx] = tok;
    } else if (rc == STATUS_SHARING_VIOLATION) {
        __atomic_add_fetch(&g_t11_viol, 1, __ATOMIC_SEQ_CST);
    }
    __atomic_add_fetch(&g_t11_attempts, 1, __ATOMIC_SEQ_CST);
    /* hold until every thread has attempted, then release */
    while (__atomic_load_n(&g_t11_attempts, __ATOMIC_SEQ_CST) < T11_THREADS) { Sleep(1); }
    if (NT_SUCCESS(rc)) { (void)StfsWinOpenLeave(&g_tab, tok); }
    return 0;
}

static void t11_concurrent(void)
{
    typedef void *(_stdcall *THUNK)(void *);
    extern void *_stdcall CreateThread(void *, size_t, unsigned long (_stdcall *)(void *),
                                       void *, unsigned long, unsigned long *);
    extern unsigned long _stdcall WaitForSingleObject(void *, unsigned long);
    extern int _stdcall CloseHandle(void *);
    void *th[T11_THREADS];
    unsigned long id;
    int i, made = 0;

    check(tab_up() != 0, "t11.table_init", "init failed");
    __atomic_store_n(&g_t11_attempts, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_t11_ok, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_t11_viol, 0, __ATOMIC_SEQ_CST);
    for (i = 0; i < T11_THREADS; i++) {
        g_t11_tokens[i] = 0u;
        th[i] = CreateThread(NULL, 0, t11_open, (void *)(intptr_t)i, 0, &id);
        if (th[i] != NULL) { made++; }
    }
    check(made == T11_THREADS, "t11.threads", "threads=%d", made);
    for (i = 0; i < T11_THREADS; i++) {
        if (th[i] != NULL) { WaitForSingleObject(th[i], 60000); CloseHandle(th[i]); }
    }
    check(g_t11_ok == 1, "t11.exactly_one_exclusive", "successful opens=%ld (must be 1)",
          (long)g_t11_ok);
    check(g_t11_viol == T11_THREADS - 1, "t11.others_blocked", "violations=%ld (must be %d)",
          (long)g_t11_viol, T11_THREADS - 1);
    check(g_tab.used == 0u && g_tab.live == 0, "t11.table_empty_after",
          "used=%u live=%ld", g_tab.used, (long)g_tab.live);
    check(mock_violations() == 0, "t11.no_violation", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    printf("INFO t11 lock_wait_spins=%lu share_viol=%ld\n", g_mock_lock_waits,
           (long)g_tab.share_viol);
    tab_down();
}


/* ---------------- t12: name limits -- 255 CJK units (765 B) is legal ---------- */
static void t12_name_limits(void)
{
    /* 255 CJK chars = 255 * 3 = 765 bytes, 255 UTF-16 units: exactly the core limit */
    check(StfsWinNameLimitCheck(765u, 255u) == STATUS_SUCCESS, "t12.legal_255_cjk",
          "765 B / 255 units must be accepted (core's new limit)");
    check(StfsWinNameLimitCheck(765u, 256u) == STATUS_NAME_TOO_LONG, "t12.unit_limit",
          "256 UTF-16 units must be NAME_TOO_LONG");
    check(StfsWinNameLimitCheck(766u, 255u) == STATUS_NAME_TOO_LONG, "t12.byte_limit",
          "766 UTF-8 bytes must be NAME_TOO_LONG (buffer is 766 incl NUL)");
    check(StfsWinNameLimitCheck(255u, 255u) == STATUS_SUCCESS, "t12.legal_255_ascii",
          "255 ASCII bytes / 255 units must be accepted");
    check(StfsWinNameLimitCheck(256u, 256u) == STATUS_NAME_TOO_LONG, "t12.both_over",
          "over both limits must be NAME_TOO_LONG");
    check(StfsWinNameLimitCheck(0u, 0u) == STATUS_SUCCESS, "t12.empty_ok",
          "degenerate empty name is the caller's business, not a limit violation");
}

/* ---------------- t13: UTF-16 unit counting (4-byte sequences = 2 units) ----- */
static void t13_units(void)
{
    char cjk[766];
    char ascii[766];
    char emoji[512];
    uint32_t i, n;

    memset(cjk, 0, sizeof(cjk));
    memset(ascii, 0, sizeof(ascii));
    memset(emoji, 0, sizeof(emoji));
    for (i = 0u; i < 255u; i++) {
        /* e4 b8 ad = U+4E2D (one BMP char, 3 UTF-8 bytes, 1 UTF-16 unit) */
        cjk[i * 3u + 0u] = (char)0xE4;
        cjk[i * 3u + 1u] = (char)0xB8;
        cjk[i * 3u + 2u] = (char)0xAD;
        ascii[i] = 'a';
    }
    n = StfsWinNameUtf16Units(cjk, 765u);
    check(n == 255u, "t13.cjk_units", "255 CJK chars => units=%u (must be 255)", n);
    check(StfsWinNameUtf16Units(ascii, 255u) == 255u, "t13.ascii_units",
          "255 ASCII => 255 units");
    /* 4-byte sequences (U+1F600) are surrogate pairs => 2 units each */
    for (i = 0u; i < 128u; i++) {
        emoji[i * 4u + 0u] = (char)0xF0;
        emoji[i * 4u + 1u] = (char)0x9F;
        emoji[i * 4u + 2u] = (char)0x98;
        emoji[i * 4u + 3u] = (char)0x80;
    }
    check(StfsWinNameUtf16Units(emoji, 508u) == 254u, "t13.surrogate_units",
          "127 emoji (508 B) => units=%u (must be 254)", StfsWinNameUtf16Units(emoji, 508u));
    check(StfsWinNameLimitCheck(508u, StfsWinNameUtf16Units(emoji, 508u)) == STATUS_SUCCESS,
          "t13.emoji_legal", "127 emoji must be accepted");
    check(StfsWinNameLimitCheck(512u, StfsWinNameUtf16Units(emoji, 512u)) == STATUS_NAME_TOO_LONG,
          "t13.emoji_illegal", "128 emoji = 256 units must be NAME_TOO_LONG");
}

/* ---------------- t14: buffers actually hold the legal maximum --------------- */
static void t14_buffers(void)
{
    /* the FCB-style UTF-8 buffer must hold 765 bytes + NUL, with no overflow */
    char buf[STFS_WIN_NAME_UTF8_MAX + 4];
    WCHAR wbuf[STFS_WIN_NAME_WCHARS + 4];
    uint32_t i, n;

    memset(buf, 0x7F, sizeof(buf));       /* canary */
    memset(wbuf, 0x7F, sizeof(wbuf));
    for (i = 0u; i < 255u; i++) {
        buf[i * 3u + 0u] = (char)0xE4;
        buf[i * 3u + 1u] = (char)0xB8;
        buf[i * 3u + 2u] = (char)0xAD;
    }
    buf[765] = '\0';
    check(buf[STFS_WIN_NAME_UTF8_MAX] == (char)0x7F, "t14.canary_utf8",
          "the UTF-8 buffer must end before the canary (size=%u)", (unsigned)STFS_WIN_NAME_UTF8_MAX);
    check(StfsWinNameLimitCheck(765u, StfsWinNameUtf16Units(buf, 765u)) == STATUS_SUCCESS,
          "t14.fits", "a 765-byte CJK name must fit and pass");
    for (i = 0u; i < STFS_WIN_NAME_WCHARS; i++) { wbuf[i] = (WCHAR)L'x'; }
    wbuf[STFS_WIN_NAME_WCHARS - 1u] = 0;
    n = 0u;
    while (wbuf[n] != 0) { n++; }
    check(n == 255u, "t14.wchars", "the WCHAR buffer holds 255 units + NUL (got %u)", n);
    check(wbuf[STFS_WIN_NAME_WCHARS] == (WCHAR)0x7F7F, "t14.canary_wchar",
          "the WCHAR buffer must end before the canary");
    /* the path cap must hold MAX_DEPTH full-length components */
    check((uint64_t)STFS_WIN_PATH_MAX >= (uint64_t)STFS_WIN_MAX_DEPTH * (uint64_t)STFS_WIN_NAME_UTF8_MAX,
          "t14.path_cap", "PATH_MAX=%u < depth*buffer=%llu", (unsigned)STFS_WIN_PATH_MAX,
          (unsigned long long)((uint64_t)STFS_WIN_MAX_DEPTH * (uint64_t)STFS_WIN_NAME_UTF8_MAX));
}


/* ---------------- t15: 取消删除是全局的（DEL 是唯一权威）----------------
 * 判据（D42）：A 标记删除 → B 取消（SET_INFO(DO_NOT_DELETE)）→ B 先关 → A 后关，
 * 必须**不删**。旧实现把 FCB 的 pending_delete 也当依据 ⇒ A 是 last 时会照删。 */
static void t15_cancel_wins(void)
{
    stfs_subject_t s = subj_of(SUBJ_FILE, 91u, 0u);
    STFS_WIN_OPEN_KEY k;
    uint64_t a = 0u, b = 0u, tok = 0u;
    NTSTATUS rc;

    check(tab_up() != 0, "t15.table_init", "init failed");
    (void)enter(1, 0, 0, 1, 1, 1, &s, &a);
    (void)enter(1, 0, 0, 1, 1, 1, &s, &b);
    StfsWinOpenKeyOf(&s, &k);

    (void)StfsWinOpenMarkDelete(&g_tab, &k, TRUE);
    check(StfsWinOpenShouldDelete(&g_tab, &k, a) == FALSE, "t15.not_last_no_delete",
          "two opens => the first cleanup must not delete");
    check(StfsWinOpenShouldDelete(&g_tab, &k, b) == FALSE, "t15.not_last_no_delete2",
          "two opens => neither token may delete");

    /* B 取消删除：表的 DEL 被清（Windows 语义：取消对整个文件有效） */
    (void)StfsWinOpenMarkDelete(&g_tab, &k, FALSE);
    (void)StfsWinOpenLeave(&g_tab, b);          /* B 先关 */
    check(StfsWinOpenShouldDelete(&g_tab, &k, a) == FALSE, "t15.cancel_wins",
          "after DO_NOT_DELETE the last cleanup must NOT delete (stale FCB flag must be ignored)");

    /* 再标记 ⇒ 最后一个清理者才删 */
    (void)StfsWinOpenMarkDelete(&g_tab, &k, TRUE);
    check(StfsWinOpenShouldDelete(&g_tab, &k, a) != FALSE, "t15.remark_deletes",
          "re-marked + last open => delete");
    (void)StfsWinOpenLeave(&g_tab, a);
    rc = enter(1, 0, 0, 1, 1, 1, &s, &tok);
    check(NT_SUCCESS(rc), "t15.open_after_cancel_ok", "rc=%08x", (unsigned)rc);
    check(mock_violations() == 0, "t15.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    tab_down();
}

int main(void)
{
    t1_basic();
    t2_matrix();
    t3_delete_pending();
    t4_last_cleanup();
    t5_rename_keeps_key();
    t6_overflow();
    t7_teardown();
    t8_irql_guard();
    t9_tokens();
    t10_subject_identity();
    t11_concurrent();
    t12_name_limits();
    t13_units();
    t14_buffers();
    t15_cancel_wins();
    printf("SUMMARY fails=%d\n", g_fails);
    return g_fails == 0 ? 0 : 1;
}
