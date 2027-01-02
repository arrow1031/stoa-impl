/* test_driver_diag.inc.c -- regression for the driver diagnostic region, run against
 * the mechanically sliced production code (no re-implementation):
 *   table (DeepStore/Pump), the PASSIVE drain worker, and every Diag entry point.
 *
 * The two hard production judges that matter here:
 *   A. no caller thread ever enters the registry (per-thread tid accounting in the
 *      mock; stores + Flush + FnMark must produce ZERO Zw* calls while the worker
 *      is stopped, and only worker-tid calls once it runs);
 *   B. mount-time observations (Mounted/DevSeq) become visible in ONE snapshot.
 *
 * Generator macros:
 *   MOCK_HAS_INIT     -- StfsWinDeepDiagInit() exists in the sliced region
 *   MOCK_HAS_COUNTERS -- g_stfs_deep_overflow / _irql_drop counters exist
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

/* ---- stable name pool: production stores the *pointer*, so storage must outlive
 *      the table (string literals in the real driver; a static pool here).
 *
 * ★2026-11-11：这里原来是硬编码 600 —— 而 overflow 用例要写 SLOTS+40 个名字。
 *   驱动把 STFS_WIN_DEEP_SLOTS 从 512 提到 640 之后，680 > 600 ⇒ **测试自己越界 panic**
 *   （"index 601 out of bounds for type WCHAR[600][24]"），看上去却像被测代码崩了。
 *   ⇒ 池大小必须**从被测常量推导**，不能另写一个数：两个数各自维护，迟早不一致。 */
#define POOL_MAX ((int)STFS_WIN_DEEP_SLOTS + 64)
static WCHAR g_pool[POOL_MAX][24];
static int   g_pool_n;

/* ★2026-11-19（第二轮，Lead 裁决）：编号位数**从池大小推导**，不许写死。
 *   3 位（N%03d）在 SLOTS 提到 1280（池要装 1344）时就撞名：池里只剩 1000 个不同名字，
 *   t3 灌 1320 个里只有 1000 个是新的 ⇒ 一个槽都没溢出 ⇒ DeepOverflow=0 而断言要 40 ⇒ t3 假红。
 *   改成写死 4 位只是把天花板挪到 9936 —— 同一个坑换个高度，下次抬 SLOTS 又废。
 *   ⇒ 位数由 POOL_MAX 推导；位数放不下就**编译失败**，并在 t3 里加 pool_names_distinct 自证。 */
#define POOL_DIGITS \
    ((POOL_MAX) <= 10 ? 1 : (POOL_MAX) <= 100 ? 2 : (POOL_MAX) <= 1000 ? 3 : \
     (POOL_MAX) <= 10000 ? 4 : (POOL_MAX) <= 100000 ? 5 : 6)
/* 编译期断言（预处理器算不了 (int) 强转，用负数组宽度把它变成硬错误）。 */
typedef char pool_width_must_fit[(POOL_DIGITS + 2) <= 24 ? 1 : -1];

static int pow10i(int e)
{
    int v = 1;
    while (e-- > 0) { v *= 10; }
    return v;
}

static void pool_init(void)
{
    int i, d;
    if (g_pool_n != 0) { return; }
    for (i = 0; i < POOL_MAX; i++) {
        WCHAR *w = g_pool[i];
        w[0] = L'N';
        for (d = 0; d < POOL_DIGITS; d++) {
            w[1 + d] = (WCHAR)(L'0' + (i / pow10i(POOL_DIGITS - 1 - d)) % 10);
        }
        w[1 + POOL_DIGITS] = 0;
    }
    g_pool_n = POOL_MAX;
}

static ULONG enc(const WCHAR *name)
{
    ULONG h = 0x5A5A0000u;
    while (name != NULL && *name != 0) { h = h * 31u + (ULONG)*name; name++; }
    return h;
}

static void maybe_init(void)
{
#if MOCK_HAS_INIT
    StfsWinDeepDiagInit();
#endif
}

/* White-box isolation: production never resets the table; tests must start empty so
 * one scenario's names do not consume the slots needed by the next. */
static void table_reset(void)
{
    g_stfs_deep_n = 0;
    g_stfs_deep_pending = 0;
    /* ★2026-12-14（task-87）：脏位也是表状态 —— 不复位就等于把上一个用例的
     *   "待写槽"带进下一个用例（白盒隔离失效：会多写几个已退役的槽）。 */
    {
        ULONG w;

        for (w = 0u; w < STFS_WIN_DEEP_DIRTY_WORDS; w++) { g_stfs_deep_dirty[w] = 0ull; }
    }
}

static int name_eq(const WCHAR *a, const WCHAR *b)
{
    while (*a != 0 && *a == *b) { a++; b++; }
    return (*a == 0 && *b == 0) ? 1 : 0;
}

/* Worker/counter keys carry real counts, not the encoded canary. */
static int is_counter_name(const WCHAR *n)
{
    if (n[0] == L'D' && n[1] == L'e' && n[2] == L'e' && n[3] == L'p') { return 1; }
    if (n[0] == L'W' && n[1] == L'o' && n[2] == L'r' && n[3] == L'k') { return 1; }
    if (n[0] == L'I' && n[1] == L'o' && n[2] == L'I') { return 1; }   /* IoIrqlBad */
    /* ★2026-12-14（task-87）：Pump 的两个新读数由 Pump 自己直写（值 = 槽数，不是 enc(name)）。 */
    if (name_eq(n, L"DiagPumpSlots") || name_eq(n, L"DiagPumpSkipped")) { return 1; }
    return 0;
}

/* Every published value must belong to the name it was published under. */
static int published_all_match(int *count_out)
{
    int i, n = mock_pub_count(), bad = 0;
    *count_out = n;
    for (i = 0; i < n; i++) {
        MOCK_PUB p;
        mock_pub_get(i, &p);
        if (is_counter_name(p.name)) { continue; }
        if (p.value != enc(p.name)) {
            printf("INFO misname: name=%ls value=%08x expected=%08x\n",
                   p.name, (unsigned)p.value, (unsigned)enc(p.name));
            bad++;
        }
    }
    return bad;
}

static int published_has(const WCHAR *name, ULONG *value_out)
{
    int i, n = mock_pub_count();
    for (i = 0; i < n; i++) {
        MOCK_PUB p;
        mock_pub_get(i, &p);
        if (name_eq(p.name, name)) {
            if (value_out != NULL) { *value_out = p.value; }
            return 1;
        }
    }
    return 0;
}

static int published_count_named(const WCHAR *name)
{
    int i, n = mock_pub_count(), c = 0;
    for (i = 0; i < n; i++) {
        MOCK_PUB p;
        mock_pub_get(i, &p);
        if (name_eq(p.name, name)) { c++; }
    }
    return c;
}

/* Wait until predicate() is true; poll (the worker is a real thread, so this is
 * the only portable way to observe it). */
static int wait_true(int ms, int (*pred)(void))
{
    int waited = 0;
    while (waited < ms) {
        if (pred()) { return 1; }
        Sleep((unsigned long)10);
        waited += 10;
    }
    return pred() ? 1 : 0;
}

/* ---------------- t0: 量具本身必须是开着的 ----------------
 * 2026-12-16：驱动把 StFSDiag 的写入改成**默认关**（`g_diag_reg_on = 0`，只有产品宏
 *   `STFS_WIN_TEST_DIAG_ON` 才置 1）。切片若按产品默认档编译，下面每一条 worker/落盘判据
 *   都会「什么都没发生」：实测 69 条里 43 条同时报红、措辞各异，看起来像产品全坏了，
 *   实际是**量具关着**（同一个 37e7327 提交带进来的）。
 *   ⇒ 这一条必须**最先**判：它红，就说明后面那一大片红没有诊断价值。
 */
static void t0_diag_switch_on(void)
{
    LONG on = InterlockedCompareExchange(&g_diag_reg_on, 0, 0);

    check(on != 0, "t0.diag_switch_on",
          "g_diag_reg_on=%ld（必须非 0：生成物要按产品的测试口径 #define STFS_WIN_TEST_DIAG_ON；"
          "开关关着时本文件其余判据全是「什么都没发生」的假红，别去查产品）", (long)on);
}

/* ================= phase 1: table semantics, worker NOT started ============ */

/* ---------------- t1: more names than the OLD 24-slot table could hold ------ */
static void t1_no_misname(void)
{
    int i, pub = 0, bad, missing = 0;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    for (i = 0; i < 40; i++) {
        StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i]));
    }
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    bad = published_all_match(&pub);
    for (i = 0; i < 40; i++) {
        if (!published_has(g_pool[i], NULL)) { missing++; }
    }
    check(bad == 0, "t1.no_misnamed_value",
          "published pairs with a foreign value=%d (must be 0; full-table overwrite bug)", bad);
    check(missing == 0, "t1.all_names_published",
          "names missing from the registry=%d (must be 0)", missing);
    check(mock_violations() == 0, "t1.no_violations", "mock violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t2: concurrent store + concurrent pump ----------------- */
#define T2_THREADS 6
#define T2_NAMES   48
#define T2_WRITES  400

static volatile long g_t2_stop;

static unsigned long __stdcall t2_writer(void *arg)
{
    int base = (int)(intptr_t)arg;
    int k, i;
    for (k = 0; k < T2_WRITES; k++) {
        i = (base * 7 + k) % T2_NAMES;
        StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i]));
    }
    return 0;
}

static unsigned long __stdcall t2_pumper(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&g_t2_stop, __ATOMIC_SEQ_CST) == 0) {
        StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    }
    return 0;
}

static void t2_concurrent(void)
{
    MOCK_THREAD th[T2_THREADS], pump;
    unsigned long id;
    int i, pub = 0, bad, missing = 0;
    int created = 0;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    __atomic_store_n(&g_t2_stop, 0, __ATOMIC_SEQ_CST);
    pump = CreateThread(NULL, 0, t2_pumper, NULL, 0, &id);
    for (i = 0; i < T2_THREADS; i++) {
        th[i] = CreateThread(NULL, 0, t2_writer, (void *)(intptr_t)i, 0, &id);
        if (th[i] != NULL) { created++; }
    }
    check(created == T2_THREADS && pump != NULL, "t2.threads_created",
          "writer threads=%d pump=%d (need %d)", created, pump != NULL, T2_THREADS);
    for (i = 0; i < T2_THREADS; i++) {
        if (th[i] != NULL) { WaitForSingleObject(th[i], 60000); CloseHandle(th[i]); }
    }
    __atomic_store_n(&g_t2_stop, 1, __ATOMIC_SEQ_CST);
    if (pump != NULL) { WaitForSingleObject(pump, 60000); CloseHandle(pump); }
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);   /* final drain */

    bad = published_all_match(&pub);
    for (i = 0; i < T2_NAMES; i++) {
        if (!published_has(g_pool[i], NULL)) { missing++; }
    }
    check(mock_violations() == 0, "t2.no_null_or_lock_violation",
          "mock violations=%d first=%s", mock_violations(),
          mock_violations() ? g_mock_viol[0] : "");
    check(bad == 0, "t2.no_torn_or_misnamed_pair",
          "published pairs with a foreign value=%d (must be 0)", bad);
    check(missing == 0, "t2.all_concurrent_names_published",
          "names missing after %d concurrent writers=%d (must be 0)", T2_THREADS, missing);
    printf("INFO t2 lock_wait_spins=%lu publications=%d zw_calls=%lu\n",
           g_mock_lock_waits, mock_pub_count(), g_mock_zw_calls);
}

/* ---------------- t3: table overflow must count, never misname ----------- */
static void t3_overflow(void)
{
    int i, n = (int)STFS_WIN_DEEP_SLOTS + 40;
    int pub = 0, bad, stored;
    ULONG ovf = 0;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    /* ★2026-11-19（Lead）：**用例数按 SLOTS 动态生成**（n = SLOTS + 40，见上），
     *   而且名字池自己必须真的互不相同 —— 否则"灌 n 个新名字"根本没发生，
     *   溢出断言就是在测空气（3 位数宽度那次正是如此：DeepOverflow=0 却看着像产品不计数）。
     *   这条是量具自证：名字空间一退化，它先红，而不是让 t3.overflow_counted 红。 */
    {
        int dup = 0;
        for (i = 0; i < n && dup == 0; i++) {
            int k;
            for (k = i + 1; k < n; k++) {
                if (name_eq(g_pool[i], g_pool[k]) != 0) {
                    dup++;
                    printf("INFO t3 duplicate pool name: %d == %d\n", i, k);
                    break;
                }
            }
        }
        check(dup == 0, "t3.pool_names_distinct",
              "name pool must hold %d distinct names (POOL_MAX=%d POOL_DIGITS=%d), duplicates=%d",
              n, POOL_MAX, POOL_DIGITS, dup);
    }
    for (i = 0; i < n; i++) { StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i])); }
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    bad = published_all_match(&pub);
    stored = (int)g_stfs_deep_n;
    check(bad == 0, "t3.no_misname_on_overflow",
          "overflowing %d names produced %d misnamed pairs (must be 0)", n, bad);
    check(stored <= (int)STFS_WIN_DEEP_SLOTS, "t3.slot_count_bounded",
          "g_stfs_deep_n=%d must be <= SLOTS=%lu", stored, (unsigned long)STFS_WIN_DEEP_SLOTS);
#if MOCK_HAS_COUNTERS
    ovf = (ULONG)InterlockedCompareExchange(&g_stfs_deep_overflow, 0, 0);
    check(ovf == (ULONG)(n - (int)STFS_WIN_DEEP_SLOTS), "t3.overflow_counted",
          "DeepOverflow=%lu must equal dropped names=%d", (unsigned long)ovf,
          n - (int)STFS_WIN_DEEP_SLOTS);
#else
    check(g_mock_zw_calls > 0, "t3.pump_wrote_something", "zw_calls=%lu", g_mock_zw_calls);
#endif
    check(mock_violations() == 0, "t3.no_violations", "mock violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t4: IRQL contract (> DISPATCH drops, counted) ---------- */
static void t4_irql_contract(void)
{
    ULONG v = 0;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    mock_set_irql((KIRQL)(DISPATCH_LEVEL + 1));   /* DIRQL: the spin lock is illegal here */
    StfsWinDiagDeepStore(g_pool[POOL_MAX - 1], enc(g_pool[POOL_MAX - 1]));
    mock_set_irql(PASSIVE_LEVEL);
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    check(!published_has(g_pool[POOL_MAX - 1], &v), "t4.dirql_dropped",
          "a store above DISPATCH_LEVEL must not be published (value=%08x)", (unsigned)v);
#if MOCK_HAS_COUNTERS
    check((ULONG)InterlockedCompareExchange(&g_stfs_deep_irql_drop, 0, 0) > 0,
          "t4.drop_counted", "DeepIrqlDrop=%lu must be > 0",
          (unsigned long)InterlockedCompareExchange(&g_stfs_deep_irql_drop, 0, 0));
#else
    check(0, "t4.drop_counted", "no DeepIrqlDrop counter in the sliced region (fix not landed)");
#endif
    check(mock_violations() == 0, "t4.no_violations", "mock violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t5: no lost wakeup when a store lands during Pump ----- */
static int g_t5_done;

static void t5_store_during_pump(void)
{
    if (g_t5_done == 0) {
        g_t5_done = 1;
        StfsWinDiagDeepStore(g_pool[POOL_MAX - 2], enc(g_pool[POOL_MAX - 2]));
    }
}

static void t5_no_lost_wakeup(void)
{
    ULONG v = 0;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    g_t5_done = 0;
    StfsWinDiagDeepStore(g_pool[0], enc(g_pool[0]));
    g_mock_zw_hook = t5_store_during_pump;   /* stores a new name while Pump writes */
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    check(g_t5_done == 1, "t5.hook_fired", "the injected store during Pump did not run");
    /* The store happened while Pump was between chunks. pending must still be set,
     * so the very next Pump publishes it: clearing pending at the END of Pump loses
     * exactly this write. */
    /* The white-box invariant behind "no lost wakeup": a store that lands during
     * Pump leaves pending set (Pump only clears it at the START, under the lock).
     * The NEXT Pump must then do real work -- not the counter-difference shortcut. */
    check(g_stfs_deep_pending != 0, "t5.pending_kept_after_pump",
          "pending=%ld after a store landed during Pump (must be non-zero)",
          (long)g_stfs_deep_pending);
    printf("INFO t5 after pump1: n=%ld pending=%ld pub=%d\n",
           (long)g_stfs_deep_n, (long)g_stfs_deep_pending, mock_pub_count());
    mock_pub_clear();
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    printf("INFO t5 after pump2: n=%ld pending=%ld pub=%d\n",
           (long)g_stfs_deep_n, (long)g_stfs_deep_pending, mock_pub_count());
    check(published_has(g_pool[POOL_MAX - 2], &v), "t5.no_lost_wakeup",
          "a store that landed during Pump must be flushed by the next Pump (value=%08x)",
          (unsigned)v);
    check(mock_violations() == 0, "t5.no_violations", "mock violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t12: 脏标记 —— 一轮只写"变过的"槽 -------------------
 * 病因（2026-12-14 评估）：Pump 每轮从 cursor=0 把整表重写一遍；selftest 实测 distinct
 * names 1359（slots 1408）⇒ 一笔新账就是 1359 次 ZwSetValueKey，而实际每轮变化的槽
 * 通常只有几个到几十个。下面三条是"加脏标记"必须保住的语义，可执行版：
 *   ① 首轮全表（新槽登记即置脏）—— 否则新键永远不出现；
 *   ② 第二轮只写变过的槽 —— 没变的槽一个都不重写；
 *   ③ 同一个 key 反复写，最后进键的是**最后一次**的值。 */
static void t12_dirty_only(void)
{
    ULONG v = 0;
    ULONG slots = 0, skipped = 0;
    int i;
    int n_names = 200;

    mock_reset();
    pool_init();
    maybe_init();
    table_reset();
    for (i = 0; i < n_names; i++) { StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i])); }
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    check(published_count_named(g_pool[0]) >= 1 &&
          published_count_named(g_pool[n_names - 1]) >= 1, "t12.first_round_writes_all",
          "首次落盘必须把每个槽都写一次（首/末槽 published=%d/%d）",
          published_count_named(g_pool[0]), published_count_named(g_pool[n_names - 1]));
    /* 只动一个槽（连写两次，值不同） */
    mock_pub_clear();
    StfsWinDiagDeepStore(g_pool[3], 0xABCDEF01u);
    StfsWinDiagDeepStore(g_pool[3], 0x11112222u);   /* 反复写：最后一次必须赢 */
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    check(published_has(g_pool[3], &v) && v == 0x11112222u, "t12.last_write_wins",
          "同一 key 反复写，进键的必须是最后一次的值（value=%08x）", (unsigned)v);
    check(published_count_named(g_pool[0]) == 0, "t12.untouched_not_rewritten",
          "没变过的槽被重写了 %d 次（必须 0：这就是 1359 -> 实际槽数 的收益）",
          published_count_named(g_pool[0]));
    check(published_has(L"DiagPumpSlots", &slots) && slots == 1u, "t12.pump_slots_reading",
          "DiagPumpSlots=%lu（本轮只该写 1 个槽）", (unsigned long)slots);
    check(published_has(L"DiagPumpSkipped", &skipped) && skipped == (ULONG)(n_names - 1),
          "t12.pump_skipped_reading",
          "DiagPumpSkipped=%lu（必须等于表内名字数-本轮写的=%d）",
          (unsigned long)skipped, n_names - 1);
    /* 键被(重)建 ⇒ 整表重发（件175 自愈语义；DrainOnce 每次重开键都调 StfsWinDeepDirtyAll）。
     * 脏标记上线后"只置 pending"已经不等于"全表重发"——这条就是那个差异的守门人。 */
    mock_pub_clear();
    StfsWinDeepDirtyAll();
    StfsWinDiagPump((HANDLE)MOCK_DIAG_KEY_TOKEN);
    check(published_count_named(g_pool[0]) >= 1 &&
          published_count_named(g_pool[n_names - 1]) >= 1, "t12.reopen_republishes_all",
          "键重建后必须整表重发（首/末槽 published=%d/%d）",
          published_count_named(g_pool[0]), published_count_named(g_pool[n_names - 1]));
    check(mock_violations() == 0, "t12.no_violations", "mock violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ================= phase 2: the PASSIVE drain worker ===================== */

static void worker_stop(void)
{
    if (g_stfs_diag_thread != NULL) { StfsWinDiagWorkerStop(); }
}

/* Fresh worker over a clean mock/table. Caller must have stopped the old one. */
static int worker_start_clean(void)
{
    NTSTATUS st;
    worker_stop();          /* never reset the mock under a live worker */
    Sleep(20);
    mock_reset();
    maybe_init();
    table_reset();
    st = StfsWinDiagWorkerStart();
    return NT_SUCCESS(st) && g_stfs_diag_thread != NULL;
}

/* async helper: did any of these names get published? */
static int g_probe_hit;
static const WCHAR *g_probe_names[4];
static int g_probe_n;

static int probe_pred(void)
{
    int i;
    for (i = 0; i < g_probe_n; i++) {
        if (!published_has(g_probe_names[i], NULL)) { return 0; }
    }
    return 1;
}

static int wait_pub(const WCHAR *name, int ms)
{
    g_probe_names[0] = name;
    g_probe_n = 1;
    return wait_true(ms, probe_pred);
}

/* ---------------- t6a: caller threads do ZERO registry work --------------- */
static void t6a_no_sync_zw(void)
{
    int i;

    worker_stop();
    mock_reset();
    maybe_init();
    table_reset();
    for (i = 0; i < 24; i++) { StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i])); }
    for (i = 0; i < 3; i++) { StfsWinDiag(g_pool[100 + i], enc(g_pool[100 + i])); }
    StfsWinDiagFlush(g_pool[120], enc(g_pool[120]));
    StfsWinDiagDeep(g_pool[121], enc(g_pool[121]));
    StfsWinDiagMount(g_pool[122], enc(g_pool[122]));   /* mount==0: not collected */
    StfsWinFnMark(1);                              /* Flush twice inside */
    check(g_mock_zw_calls == 0, "t6a.no_sync_zw_any_entrypoint",
          "Zw* calls made by caller-thread entry points=%lu (must be 0: Diag/Deep/Flush/FnMark)",
          g_mock_zw_calls);
    check(mock_pub_count() == 0, "t6a.nothing_published_yet",
          "publications without a running worker=%d (must be 0)", mock_pub_count());
    check(mock_violations() == 0, "t6a.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    printf("INFO t6a deferred=%ld pending=%ld\n",
           (long)g_stfs_diag_deferred, (long)g_stfs_deep_pending);
}

/* ---------------- t6b: the worker publishes, and only from its thread ----- */
static void t6b_worker_publishes(void)
{
    ULONG v = 0;
    unsigned long foreign = 0;
    int bad = 0;

    int i;
    check(worker_start_clean(), "t6b.worker_started", "WorkerStart failed");
    for (i = 0; i < 8; i++) { StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i])); }
    StfsWinDiagDrainWait(2000);
    (void)wait_pub(g_pool[0], 3000);
    bad = published_all_match(&(int){0});
    check(published_has(g_pool[0], &v) && v == enc(g_pool[0]), "t6b.value_published",
          "worker did not publish the first stored name (value=%08x want %08x)",
          (unsigned)v, (unsigned)enc(g_pool[0]));
    check(mock_zw_count(MOCK_ZW_CREATE_KEY) == 1, "t6b.one_private_key",
          "ZwCreateKey calls=%d (must be exactly 1: a single private key for the worker)",
          mock_zw_count(MOCK_ZW_CREATE_KEY));
    check(mock_zw_count(MOCK_ZW_SET_VALUE) > 0, "t6b.worker_wrote",
          "ZwSetValueKey calls=%d (must be > 0)", mock_zw_count(MOCK_ZW_SET_VALUE));
    check(mock_zw_foreign_calls(g_mock_worker_tid, &foreign) == 0, "t6b.only_worker_tid",
          "Zw* calls from a non-worker thread=%d (first foreign tid=%lu, worker tid=%lu)",
          mock_zw_foreign_calls(g_mock_worker_tid, NULL), foreign, g_mock_worker_tid);
    check(bad == 0, "t6b.no_misname", "misnamed pairs=%d", bad);
    check(mock_violations() == 0, "t6b.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    printf("INFO t6b runs=%ld deferred=%ld flush=%lu\n",
           (long)g_stfs_diag_worker_runs, (long)g_stfs_diag_deferred, g_mock_flush_calls);
}

/* ---------------- t7: mount-time observations land in ONE snapshot -------- */
static void t7_mount_visible(void)
{
    int before;
    ULONG mv = 0, dv = 0;

    /* emulate the mount tail: mount counter held while the结论 keys are stored */
    (VOID)InterlockedIncrement(&g_stfs_diag_mount);
    StfsWinDiag(L"DevSeq", 7u);
    StfsWinDiag(L"Mounted", 1u);
    (VOID)InterlockedDecrement(&g_stfs_diag_mount);
    before = mock_pub_count();
    StfsWinDiagDrainWait(2000);
    (void)wait_pub(L"Mounted", 3000);
    check(published_has(L"Mounted", &mv) && mv == 1u, "t7.mounted_visible",
          "Mounted not published as 1 (value=%lu)", (unsigned long)mv);
    check(published_has(L"DevSeq", &dv) && dv == 7u, "t7.devseq_visible",
          "DevSeq not published as 7 (value=%lu)", (unsigned long)dv);
    /* one drain must carry both: do not accept "eventually, after many rounds" */
    check(published_count_named(L"Mounted") >= 1 && published_count_named(L"DevSeq") >= 1,
          "t7.same_round_publication",
          "Mounted count=%d DevSeq count=%d before=%d",
          published_count_named(L"Mounted"), published_count_named(L"DevSeq"), before);
    check(mock_violations() == 0, "t7.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t8: worker start failure must fail DriverEntry --------- */
static void t8_start_failure(void)
{
    NTSTATUS st;

    worker_stop();
    mock_reset();
    maybe_init();
    table_reset();
    g_mock_pscreate_rc = STATUS_UNSUCCESSFUL;
    st = StfsWinDiagWorkerStart();
    check(!NT_SUCCESS(st), "t8.pscreate_failure_fails_start",
          "WorkerStart returned %08x (must be an error)", (unsigned)st);
    check(g_stfs_diag_thread == NULL, "t8.no_thread_on_failure",
          "g_stfs_diag_thread=%p must be NULL", (void *)g_stfs_diag_thread);
    check(g_stfs_diag_signal_ready == 0, "t8.signal_disabled",
          "g_stfs_diag_signal_ready=%ld must be 0", (long)g_stfs_diag_signal_ready);
    StfsWinDiagDeepStore(g_pool[0], enc(g_pool[0]));
    check(g_mock_zw_calls == 0, "t8.no_zw_after_failed_start",
          "stores after a failed start made %lu Zw* calls (must be 0)", g_mock_zw_calls);

    mock_reset();
    maybe_init();
    g_mock_obref_rc = STATUS_UNSUCCESSFUL;
    st = StfsWinDiagWorkerStart();
    check(!NT_SUCCESS(st), "t8.obref_failure_fails_start",
          "WorkerStart returned %08x when ObReferenceObjectByHandle failed", (unsigned)st);
    check(g_stfs_diag_signal_ready == 0, "t8.signal_disabled_obref",
          "signal_ready=%ld after obref failure", (long)g_stfs_diag_signal_ready);
    check(g_stfs_diag_stop != 0, "t8.stop_requested_obref",
          "the orphan thread must be told to stop (stop=%ld)", (long)g_stfs_diag_stop);
    Sleep(300);   /* let the orphaned thread leave */
    mock_reset();
    maybe_init();
}

/* ---------------- t9: worker health counters + idle rate limit ----------- */
static void t9_health_and_rate(void)
{
    unsigned long c0, c1;
    ULONG runs = 0, wf = 0, wl = 0, def = 0;
    int i;

    check(worker_start_clean(), "t9.worker_started", "WorkerStart failed");
    for (i = 0; i < 30; i++) { StfsWinDiagDeepStore(g_pool[200 + i], enc(g_pool[200 + i])); }
    StfsWinDiagDrainWait(2000);
    (void)wait_pub(L"WorkerRuns", 3000);
    check(published_has(L"WorkerRuns", &runs) && runs > 0, "t9.worker_runs_visible",
          "WorkerRuns=%lu (must be > 0: the worker publishes its own health)",
          (unsigned long)runs);
    check(published_has(L"WorkerFail", &wf) && wf == 0, "t9.no_worker_fail",
          "WorkerFail=%lu (must be 0)", (unsigned long)wf);
    check(published_has(L"WorkerLowStack", &wl) && wl == 0, "t9.no_lowstack_defer",
          "WorkerLowStack=%lu (must be 0)", (unsigned long)wl);
    check(published_has(L"DeepDeferred", &def) && def >= 30, "t9.deferred_evidence",
          "DeepDeferred=%lu must count the 30 stores", (unsigned long)def);
    /* idle: no new account => no registry churn even though the worker wakes up */
    StfsWinDiagDrainWait(2000);
    c0 = g_mock_zw_calls;
    Sleep(350);
    c1 = g_mock_zw_calls;
    check(c1 == c0, "t9.idle_no_registry_churn",
          "Zw* calls while idle: %lu -> %lu (must be unchanged)", c0, c1);
    /* ★B5：worker 每轮在 DrainOnce 之后还调 StfsWinSmartTick()（健康面周期采集，只排队不做 I/O）。
     *   只看"链接期不缺符号"证明不了这行真执行；上面已经 Sleep(350)，worker 至少转了 3 轮。 */
    check(g_mock_smart_tick_n > 0, "t9.smart_tick_ran",
          "SmartTick calls=%ld (worker must invoke the health sampler each round)",
          (long)g_mock_smart_tick_n);
}

/* ---------------- t10: no lost wakeup with the real worker --------------- */
static int g_t10_hits;

/* Fires inside the *worker* thread, at the exact instant the drain finished and the
 * event wait has not started yet: the classic lost-wakeup window. */
static void t10_store_between_drain_and_wait(void)
{
    g_t10_hits++;
    StfsWinDiagDeepStore(g_pool[POOL_MAX - 3], enc(g_pool[POOL_MAX - 3]));
}

static void t10_no_lost_wakeup_worker(void)
{
    int seen = 0;
    ULONG v = 0;

    check(worker_start_clean(), "t10.worker_started", "WorkerStart failed");
    g_t10_hits = 0;
    StfsWinDiagDeepStore(g_pool[1], enc(g_pool[1]));
    g_mock_hook_event = (void *)&g_stfs_diag_done_evt;
    g_mock_done_hook = t10_store_between_drain_and_wait;
    /* deliberately NO DrainWait: the next drain must pick the store up on its own */
    seen = wait_pub(g_pool[POOL_MAX - 3], 3000);
    check(g_t10_hits == 1, "t10.between_window_hit",
          "the injected store did not run in the drain->wait window (hits=%d)", g_t10_hits);
    check(seen && published_has(g_pool[POOL_MAX - 3], &v), "t10.no_lost_wakeup_worker",
          "a store landing between the drain and the event wait was never published (value=%08x)",
          (unsigned)v);
    g_mock_hook_event = NULL;
    g_mock_done_hook = NULL;
    check(mock_violations() == 0, "t10.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t11: concurrent stores vs the live worker -------------- */
#define T11_THREADS 4
#define T11_NAMES   40
#define T11_WRITES  300

static unsigned long __stdcall t11_writer(void *arg)
{
    int base = (int)(intptr_t)arg;
    int k, i;
    for (k = 0; k < T11_WRITES; k++) {
        i = 300 + (base * 11 + k) % T11_NAMES;
        StfsWinDiagDeepStore(g_pool[i], enc(g_pool[i]));
    }
    return 0;
}

static void t11_concurrent_with_worker(void)
{
    MOCK_THREAD th[T11_THREADS];
    unsigned long id;
    int i, missing = 0, pubn = 0, bad = 0, created = 0;

    check(worker_start_clean(), "t11.worker_started", "WorkerStart failed");
    for (i = 0; i < T11_THREADS; i++) {
        th[i] = CreateThread(NULL, 0, t11_writer, (void *)(intptr_t)i, 0, &id);
        if (th[i] != NULL) { created++; }
    }
    check(created == T11_THREADS, "t11.threads_created", "created=%d", created);
    for (i = 0; i < T11_THREADS; i++) {
        if (th[i] != NULL) { WaitForSingleObject(th[i], 60000); CloseHandle(th[i]); }
    }
    StfsWinDiagDrainWait(2000);
    {
        int spin;
        for (spin = 0; spin < 300; spin++) {
            missing = 0;
            for (i = 300; i < 300 + T11_NAMES; i++) {
                if (!published_has(g_pool[i], NULL)) { missing++; }
            }
            if (missing == 0) { break; }
            Sleep(10);
        }
    }
    bad = published_all_match(&pubn);
    check(missing == 0, "t11.all_names_published",
          "names missing after concurrent stores + live worker=%d (must be 0)", missing);
    check(bad == 0, "t11.no_misname", "misnamed pairs=%d (publications=%d)", bad, pubn);
    check(mock_violations() == 0, "t11.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    printf("INFO t11 publications=%d zw=%lu flush=%lu lock_spins=%lu\n",
           pubn, g_mock_zw_calls, g_mock_flush_calls, g_mock_lock_waits);
}


/* ---------------- t16: DrainWait 必须等"请求之后才开始"的那一轮 ---------
 * 判据（D39-序列）：worker 每一轮都会置 done，但**因栈不足早退的那一轮**没有落盘，
 * 不能算完成。旧实现只等 done ⇒ 会立刻返回 TRUE 并把"没落盘"当成功。 */
static void t16_drain_after_request(void)
{
    LONG c0;
    ULONG v = 0;
    int ok;

    check(worker_start_clean(), "t16.worker_started", "WorkerStart failed");
    check(StfsWinDiagDrainWait(2000) != FALSE, "t16.baseline_drain_ok", "baseline drain failed");
    g_mock_stack_low = 1;                       /* 之后每一轮 drain 都在栈闸门早退 */
    (void)StfsWinDiagDrainWait(2000);           /* 让 worker 稳定进入早退循环 */
    c0 = (LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0);
    StfsWinDiagDeepStore(g_pool[400], enc(g_pool[400]));
    ok = StfsWinDiagDrainWait(300);
    check(ok == 0, "t16.bailed_round_is_not_a_completion",
          "DrainWait 返回 %d：栈不足早退的轮次不能当作完成（必须等真正落盘的那轮）", ok);
    check((LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0) == c0,
          "t16.completion_seq_unchanged",
          "complete=%ld (must stay %ld while every round bails)",
          (long)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0), (long)c0);
    g_mock_stack_low = 0;
    check(StfsWinDiagDrainWait(2000) != FALSE, "t16.recovers_after_stack_ok",
          "after the stack gate clears, a post-request drain must complete");
    check(published_has(g_pool[400], &v) != 0, "t16.store_published",
          "the store made while the worker was bailing must be published (value=%08x)",
          (unsigned)v);
    check(mock_violations() == 0, "t16.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t17: 发布失败不得吞账、不得发布完成号 ----------------
 * 旧实现：ZwSetValueKey 返回值全 (VOID)，且 seen 在写之前就前移 ⇒ 写失败那一轮
 * 直接把"没写出去"记成"已发布"，DrainOnce 还发布 complete ⇒ 证据静默丢、等待方误绿。 */
/* ★2026-12-14（gate-green）：pending 必须**轮询**观测，不能单次采样。
 *   为什么：t17 跑的是**活 worker**，而失败重试的每一轮都在锁内先清 pending
 *   （stfs_win.c:1210 `if (must_write) { g_stfs_deep_pending = 0; }`），写失败后再复位
 *   （:1339）。所以采样点落在"清掉之后、复位之前"时读到 0 是**一轮的正常中间态**，
 *   不是"没复位"。实测（2026-12-14，同一 HEAD）3 次跑 2 次红在 pending=0。
 *   断言本身不动（失败后 pending 必须复位）：只要驱动真复位，两轮之间 pending 就是 1，
 *   300 ms 内必被看到；若驱动**不**复位，pending 永远 0（重试靠脏位而非 pending，照样会重试），
 *   轮询照样红 ⇒ 区分力不减。t17 此后不再 Store，所以"看到 1"只可能来自复位路径。 */
static int t17_pending_restored_pred(void) { return g_stfs_deep_pending != 0; }
static void t17_publish_failure_not_lost(void)
{
    ULONG v = 0;
    LONG seen0;
    int ok;

    check(worker_start_clean(), "t17.worker_started", "WorkerStart failed");
    check(StfsWinDiagDrainWait(2000) != FALSE, "t17.baseline_drain", "baseline drain failed");
    seen0 = (LONG)InterlockedCompareExchange(&g_stfs_diag_deferred_seen, 0, 0);
    g_mock_setvalue_rc = STATUS_UNSUCCESSFUL;      /* 之后每一次写都失败 */
    StfsWinDiagDeepStore(g_pool[420], enc(g_pool[420]));
    ok = StfsWinDiagDrainWait(600);
    check(ok == 0, "t17.failed_round_is_not_complete",
          "DrainWait=%d：写失败的一轮不能发布完成号（等待方不得把它当已发布）", ok);
    check(wait_true(300, t17_pending_restored_pred), "t17.pending_restored",
          "pending=%ld（失败后必须复位，否则新账没人叫醒）", (long)g_stfs_deep_pending);
    check((LONG)InterlockedCompareExchange(&g_stfs_diag_deferred_seen, 0, 0) == seen0,
          "t17.seen_not_advanced",
          "deferred_seen=%ld 必须停在 %ld（失败轮不许前移已发布水位）",
          (long)InterlockedCompareExchange(&g_stfs_diag_deferred_seen, 0, 0), (long)seen0);
    check(published_has(g_pool[420], NULL) == 0, "t17.not_published_while_failing",
          "写失败期间不得声称已发布");
    check((ULONG)InterlockedCompareExchange(&g_stfs_diag_worker_fail, 0, 0) > 0,
          "t17.fail_count_visible",
          "WorkerFail=%ld 必须可见 +1（失败不静默）",
          (long)InterlockedCompareExchange(&g_stfs_diag_worker_fail, 0, 0));
    g_mock_setvalue_rc = STATUS_SUCCESS;           /* 放开 */
    check(StfsWinDiagDrainWait(3000) != FALSE, "t17.recovers_after_publish_ok",
          "写恢复后必须补发并发布完成号");
    check(published_has(g_pool[420], &v) != 0, "t17.retry_publishes",
          "失败轮的那条账必须在恢复后补上（value=%08x）", (unsigned)v);
    check(mock_violations() == 0, "t17.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t18: 失败轮不发布 complete（直接调 DrainOnce） ---------- */
static void t18_pump_failure_no_complete(void)
{
    LONG c0, c1;
    ULONG v = 0;

    worker_stop();
    Sleep(50);
    mock_reset();
    maybe_init();
    table_reset();
    InterlockedExchange(&g_stfs_diag_drain_req, 0);
    InterlockedExchange(&g_stfs_diag_drain_complete, 0);
    c0 = (LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0);
    StfsWinDiagDeepStore(g_pool[421], enc(g_pool[421]));
    g_mock_setvalue_rc = STATUS_UNSUCCESSFUL;
    (VOID)InterlockedIncrement(&g_stfs_diag_drain_req);   /* 模拟 DrainWait 领号 */
    StfsWinDiagDrainOnce();
    c1 = (LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0);
    check(c1 == c0, "t18.failed_drain_no_complete",
          "complete=%ld 必须仍是 %ld（写失败的轮次不得发布完成号）", (long)c1, (long)c0);
    check(g_stfs_deep_pending != 0, "t18.pending_after_failed_drain",
          "pending=%ld 必须在失败后复位", (long)g_stfs_deep_pending);
    check(published_has(g_pool[421], NULL) == 0, "t18.failed_not_published",
          "写失败的账不得出现在已发布集合里");
    g_mock_setvalue_rc = STATUS_SUCCESS;
    StfsWinDiagDrainOnce();
    check((LONG)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0) >= 1,
          "t18.retry_publishes_complete",
          "恢复后的成功轮必须发布完成号（complete=%ld）",
          (long)InterlockedCompareExchange(&g_stfs_diag_drain_complete, 0, 0));
    check(published_has(g_pool[421], &v) != 0, "t18.retry_publishes_value",
          "失败轮那条账必须在恢复后补上（value=%08x）", (unsigned)v);
    if (g_stfs_diag_key != NULL) { ZwClose(g_stfs_diag_key); g_stfs_diag_key = NULL; }
    (void)InterlockedExchange(&g_stfs_diag_urgent, 0);
    check(mock_violations() == 0, "t18.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t19: flush 期间并发置上的 urgent 不得被吃掉 -------------
 * 旧实现：flush **成功之后**才 Exchange(urgent, 0) ⇒ 把 flush 进行中另一个写点刚置上
 * 的 urgent 一起清掉（"要求尽快落盘"丢一次，最坏是崩机前最后一条观测留在内存里）。 */
static void t19_set_urgent_during_flush(void)
{
    (VOID)InterlockedExchange(&g_stfs_diag_urgent, 1);
}

static void t19_urgent_set_during_flush(void)
{
    unsigned long f0;

    worker_stop();
    Sleep(50);
    mock_reset();
    maybe_init();
    table_reset();
    (VOID)InterlockedExchange(&g_stfs_diag_urgent, 0);
    StfsWinDiagDeepStore(g_pool[422], enc(g_pool[422]));
    StfsWinDiagDrainOnce();                        /* 建键 + 一轮基线发布 */
    check(published_has(g_pool[422], NULL) != 0, "t19.baseline_published",
          "基线发布失败，后面的 urgent 判据无从谈起");
    StfsWinDiagDeepStore(g_pool[423], enc(g_pool[423]));
    f0 = g_mock_flush_calls;
    (VOID)InterlockedExchange(&g_stfs_diag_urgent, 1);
    g_mock_flush_hook = t19_set_urgent_during_flush;   /* flush 进行中再置一次 urgent */
    StfsWinDiagDrainOnce();
    check(g_mock_flush_hook_hits == 1, "t19.flush_hook_ran",
          "flush 钩子命中 %lu 次（必须 1 次）", g_mock_flush_hook_hits);
    check(g_mock_flush_calls == f0 + 1, "t19.one_flush",
          "flush 次数 %lu -> %lu（必须 +1）", f0, g_mock_flush_calls);
    check((LONG)InterlockedCompareExchange(&g_stfs_diag_urgent, 0, 0) == 1,
          "t19.urgent_not_dropped",
          "urgent=%ld 必须在 flush 后仍为 1（flush 期间置上的不许被吃掉）",
          (long)InterlockedCompareExchange(&g_stfs_diag_urgent, 0, 0));
    g_mock_flush_hook = NULL;
    StfsWinDiagDrainOnce();                        /* 下一轮把它消费掉 */
    check((LONG)InterlockedCompareExchange(&g_stfs_diag_urgent, 0, 0) == 0,
          "t19.next_round_consumes",
          "下一轮应消费掉 urgent（=0）");
    if (g_stfs_diag_key != NULL) { ZwClose(g_stfs_diag_key); g_stfs_diag_key = NULL; }
    check(mock_violations() == 0, "t19.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t20: WorkerStop 必须等到线程真的退出 ----------------
 * 旧实现忽略 KeWaitForSingleObject 的结果就 ObDereferenceObject + 清指针：
 * 线程若还在 DrainOnce 里，等于把"还在跑"的线程当已退出 ⇒ DriverEntry 失败返回后
 * 映象被卸载，线程继续执行已释放代码。这里注入"第一次等线程超时"，并要求 Stop
 * 返回时线程**确实已经退出**。 */
static void t20_stop_waits_for_thread(void)
{
    check(worker_start_clean(), "t20.worker_started", "WorkerStart failed");
    __atomic_store_n(&g_mock_terminate_delay_ms, 400ul, __ATOMIC_SEQ_CST);
    g_mock_thread_wait_timeout_once = 1;      /* 第一次等线程直接报超时 */
    g_mock_thread_wait_calls = 0;
    StfsWinDiagWorkerStop();
    check(g_mock_thread_wait_calls >= 2, "t20.waits_again_after_timeout",
          "KeWaitForSingleObject(thread) 次数=%lu（必须 >1：一次超时后要继续等）",
          g_mock_thread_wait_calls);
    check(mock_last_thread_exited() == 1, "t20.thread_exited_before_return",
          "WorkerStop 返回时线程必须已退出（否则映象卸载后还会执行已释放代码）");
    check(g_stfs_diag_thread == NULL, "t20.thread_cleared",
          "g_stfs_diag_thread=%p 必须为 NULL", (void *)g_stfs_diag_thread);
    check(g_stfs_diag_signal_ready == 0, "t20.signal_disabled",
          "signal_ready=%ld 必须为 0", (long)g_stfs_diag_signal_ready);
    __atomic_store_n(&g_mock_terminate_delay_ms, 0ul, __ATOMIC_SEQ_CST);
    g_mock_thread_wait_timeout_once = 0;
    g_mock_thread_wait_calls = 0;
}

/* ---------------- t21: WorkerStart 引用失败分支必须等孤儿线程退出 ----------
 * 旧实现：置 stop + 唤醒就 return（还提前 ZwClose 了句柄）⇒ DriverEntry 带着失败返回，
 * 线程仍在跑我们的代码。现在必须用**句柄**等到它真退出。 */
static void t21_start_failure_waits_for_orphan(void)
{
    NTSTATUS st;

    worker_stop();
    Sleep(50);
    mock_reset();
    maybe_init();
    table_reset();
    __atomic_store_n(&g_mock_terminate_delay_ms, 400ul, __ATOMIC_SEQ_CST);
    g_mock_thread_wait_timeout_once = 1;   /* ★ 句柄等待也要能吃到"一次超时" */
    g_mock_obref_rc = STATUS_UNSUCCESSFUL;
    st = StfsWinDiagWorkerStart();
    check(!NT_SUCCESS(st), "t21.obref_failure_fails_start",
          "WorkerStart 返回 %08x（引用失败必须让 DriverEntry 失败）", (unsigned)st);
    check(mock_last_thread_exited() == 1, "t21.orphan_exited_before_return",
          "WorkerStart 返回时它拉起的线程必须已退出（旧实现置 stop 就返回）");
    check(g_stfs_diag_thread == NULL, "t21.thread_null",
          "g_stfs_diag_thread=%p 必须为 NULL", (void *)g_stfs_diag_thread);
    check(g_stfs_diag_signal_ready == 0, "t21.signal_disabled",
          "signal_ready=%ld 必须为 0", (long)g_stfs_diag_signal_ready);
    g_mock_obref_rc = STATUS_SUCCESS;
    g_mock_thread_wait_timeout_once = 0;
    g_mock_thread_wait_calls = 0;
    __atomic_store_n(&g_mock_terminate_delay_ms, 0ul, __ATOMIC_SEQ_CST);
    check(mock_violations() == 0, "t21.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
}

/* ---------------- t22: task-81 —— FlushStr 必须尊重 defer 窗口（tick 的 CM 次数） ----------
 * 病因：StfsWinDiagFlushStr = ZwCreateKey+ZwSetValueKey+ZwFlushKey+ZwClose，恒 4 次同步 CM 操作；
 *   worker tick 的周期块里有 4 个 FlushStr（CreateLastPath/OursVolName/OursVolDev/OursVolDosName），
 *   且都在 defer 窗口内 ⇒ 一个 tick 多出 4 次 create+flush；一旦阻塞，同 tick 的 Pump 永不执行。
 * 判据：窗口内真实 FlushStr 0 次 Zw；defer 窗口内的整 tick（DrainOnce 周期块）CREATE/FLUSH=0/0
 *   （修前 4/4）；C3 开关关掉（g_diag_str_defer=0）⇒ 窗口内回到逐字旧行为（4 次）。 */
static void t22_flushstr_respects_defer(void)
{
    static const WCHAR t22str[] = L"C:\\tmp\\t22";
    LONG saved_tick = InterlockedCompareExchange(&g_diag_tick_n, 0, 0);
    int creates, flushes, sets;

    worker_stop();
    mock_reset();
    maybe_init();
    table_reset();
    (VOID)InterlockedExchange(&g_diag_memonly, 0);
    (VOID)InterlockedExchange(&g_diag_defer, 0);
    (VOID)InterlockedExchange(&g_diag_str_defer, 1);

    /* ① 窗口内（defer=1，开关=1）：真实 FlushStr 一次 Zw 都不做 */
    (VOID)InterlockedExchange(&g_diag_defer, 1);
    mock_reset();
    StfsWinDiagFlushStr(L"T22Str", t22str, 8u);
    check(g_mock_zw_calls == 0, "t22.defer_window_no_zw",
          "defer 窗口内 FlushStr 的 Zw* 次数=%lu（必须 0）", g_mock_zw_calls);
    check(g_mock_setsz_calls == 0, "t22.defer_window_no_setsz",
          "defer 窗口内 REG_SZ 写入=%lu（必须 0）", g_mock_setsz_calls);

    /* ② 窗口外（defer=0）：逐字旧路径 = 4 次（create+set+flush+close） */
    (VOID)InterlockedExchange(&g_diag_defer, 0);
    mock_reset();
    StfsWinDiagFlushStr(L"T22Str", t22str, 8u);
    check(g_mock_zw_calls == 4, "t22.outside_window_old_path",
          "窗口外 FlushStr 的 Zw* 次数=%lu（必须 4）", g_mock_zw_calls);
    check(g_mock_setsz_calls == 1, "t22.outside_window_setsz",
          "窗口外 REG_SZ 写入=%lu（必须 1）", g_mock_setsz_calls);

    /* ③ C3 开关关掉：窗口内也回到逐字旧行为（4 次） */
    (VOID)InterlockedExchange(&g_diag_str_defer, 0);
    (VOID)InterlockedExchange(&g_diag_defer, 1);
    mock_reset();
    StfsWinDiagFlushStr(L"T22Str", t22str, 8u);
    check(g_mock_zw_calls == 4, "t22.switch_off_old_behavior",
          "DiagStrDefer=0 时窗口内 FlushStr Zw*=%lu（必须 4=逐字旧行为）", g_mock_zw_calls);
    (VOID)InterlockedExchange(&g_diag_str_defer, 1);

    /* ④ 整 tick：走 DrainOnce 的周期块（DiagAutoDump=1，tick_n→10 触发） */
    mock_reset();
    maybe_init();
    table_reset();
    g_stfs_diag_key = NULL;          /* warmup 自己建键（不借别的用例的句柄） */
    g_mock_diag_autodump = 0u;
    (VOID)InterlockedExchange(&g_diag_defer, 0);
    StfsWinDiagDrainOnce();          /* warmup：建键 + 基线（不进周期块） */

    mock_reset();                    /* 清 Zw 计数（不动深表/键句柄） */
    (VOID)InterlockedExchange(&g_diag_defer, 0);
    (VOID)InterlockedExchange(&g_diag_str_defer, 1);
    (VOID)InterlockedExchange(&g_stfs_diag_urgent, 0);
    StfsWinDiag(L"T22Tick", 7u);      /* 一笔新账：Pump 在这一轮仍应落 DWORD */
    mock_pub_clear();
    (VOID)InterlockedExchange(&g_diag_tick_n, 9);   /* DrainOnce 先 +1 ⇒ 10 % (1*10)==0 */
    g_mock_diag_autodump = 1u;       /* mock_reset 已把它清 0，这里重新置 1 */
    StfsWinDiagDrainOnce();
    creates = mock_zw_count(MOCK_ZW_CREATE_KEY);
    flushes = mock_zw_count(MOCK_ZW_FLUSH);
    sets = mock_zw_count(MOCK_ZW_SET_VALUE);
    check(creates == 0 && flushes == 0, "t22.tick_no_str_cm_ops",
          "周期块 tick 的 ZwCreateKey=%d ZwFlushKey=%d（必须 0/0；修前 4/4）",
          creates, flushes);
    check(g_mock_setsz_calls == 0, "t22.tick_no_setsz",
          "周期块 tick 的 REG_SZ 写入=%lu（必须 0）", g_mock_setsz_calls);
    check(sets > 0, "t22.tick_pump_still_writes",
          "周期块 tick 的 Pump ZwSetValueKey=%d（必须 >0）", sets);
    check(InterlockedCompareExchange(&g_diag_defer, 0, 0) == 0, "t22.defer_balanced",
          "tick 后 defer=%ld（必须回到 0）",
          (long)InterlockedCompareExchange(&g_diag_defer, 0, 0));
    check(mock_violations() == 0, "t22.no_violations", "violations=%d first=%s",
          mock_violations(), mock_violations() ? g_mock_viol[0] : "");
    (VOID)InterlockedExchange(&g_diag_tick_n, saved_tick);
    g_mock_diag_autodump = 0u;
    if (g_stfs_diag_key != NULL) { ZwClose(g_stfs_diag_key); g_stfs_diag_key = NULL; }
}

int main(void)
{
    pool_init();
    /* phase 0: 量具开关（关着时后面的红没有诊断价值，必须先判） */
    t0_diag_switch_on();
    /* phase 1: table semantics, no worker */
    t1_no_misname();
    t2_concurrent();
    t3_overflow();
    t4_irql_contract();
    t5_no_lost_wakeup();
    t12_dirty_only();
    /* phase 2: PASSIVE worker */
    t6a_no_sync_zw();
    t6b_worker_publishes();
    t7_mount_visible();
    t8_start_failure();
    t9_health_and_rate();
    t10_no_lost_wakeup_worker();
    t11_concurrent_with_worker();
    t16_drain_after_request();
    t17_publish_failure_not_lost();
    t18_pump_failure_no_complete();
    t19_urgent_set_during_flush();
    t20_stop_waits_for_thread();
    t21_start_failure_waits_for_orphan();
    t22_flushstr_respects_defer();
    worker_stop();
    printf("SUMMARY fails=%d\n", g_fails);
    return g_fails == 0 ? 0 : 1;
}
