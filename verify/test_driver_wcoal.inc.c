/* test_driver_wcoal.inc.c -- task-101b 跨 IRP 写合并的判据本体（被 selftest_driver_wcoal.py 拼进生成 TU）。
 *
 * 全部断言都对着**生产代码**（从 windows-driver/stfs_win.c 机械切出的 11 个函数 + 3 个类型），
 * 夹具只提供内核面（自旋锁/定时器/DPC/work item/池/remove lock）与库面（file_write）。
 *
 * 判据（每条都是数）：
 *   1. 窗口 clamp：读不到 NPWG ⇒ 128 KiB；给 4 KiB / 1 MiB ⇒ 夹到区间端点。
 *   2. 默认关（WrCoalesce=0）：零分配、零布防、每次写一次 file_write —— 逐字今天。
 *   3. 窗口 = 4 KiB：**不启用**（= 判据"逐字回到今天"），读数与关逐字相同。
 *   4. 256 x 4 KiB 顺序写 ⇒ file_write **8** 次 x 128 KiB（今天 256 次）；数据逐字节一致。
 *   5. 不满一批 ⇒ 必须靠计时器（DPC -> work item）落盘，不许永远挂着。
 *   6. 随机 4 KiB 写：一次都不挂起（延迟与今天逐字相同），且不污染顺序批。
 *   7. 批内取消：只有那一条回 STATUS_CANCELLED，其余照常、每条恰好完成一次。
 *   8. 批失败（错误 / 部分写）：整批一律失败、信息量为 0，绝不部分成功。
 *   9. 拆除/FlushBuffers/重叠读：挂起的批必须被冲掉（不丢完成、remove lock 配平）。
 *  10. 入口闸门：超窗口 / 高 IRQL / 分页写 / 已取消 / remove lock 拿不到 ⇒ 直通。
 */

static int wc_checks;
static int wc_fails;

#define A_CHECK(cond, msg) do { \
    wc_checks++; \
    if (!(cond)) { wc_fails++; printf("  FAIL %-58s (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

/* ---------------- 夹具操作 ---------------- */
static void wc_setup(int on, uint32_t npwg_batch, ULONG ms, ULONG win_override)
{
    wc_mock_reset();
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.self = (PDEVICE_OBJECT)&g_obj;
    g_dev.opened = TRUE;
    g_dev.api = &g_api;
    g_dev.npwg_batch = npwg_batch;
    g_dev.npwg_trust = (npwg_batch != 0u) ? 1u : 0u;
    memset(&g_fcb, 0, sizeof(g_fcb));
    g_fcb.handle = (stfs_handle_t)7;
    g_fcb.size = 0ull;
    memset(&g_fo, 0, sizeof(g_fo));
    g_fo.Flags = FO_SYNCHRONOUS_IO;
    wc_cfg_set(L"WrCoalesce", (ULONG)((on != 0) ? 1u : 0u));
    wc_cfg_set(L"WrCoalesceMs", ms);
    wc_cfg_set(L"WrCoalesceWin", win_override);
    StfsWinWcoalInit(&g_dev);
}

/* 一条写：返回 IRP；已挂起时由 flush 完成，直通时当场完成（= 今天那条路）。 */
static PIRP wc_write(uint64_t off, uint32_t len, int cancel)
{
    PIRP irp = wc_irp_new(off, len);

    irp->Cancel = (cancel != 0) ? TRUE : FALSE;
    if (StfsWinWcoalOffer(&g_dev, irp, &g_fcb, off, len, g_src + off) != 0u) { return irp; }
    wc_direct(irp, off, len);
    return irp;
}

static void wc_seq256(void)
{
    ULONG i;
    int bad = 0;
    int waited = 0, immediate = 0;
    PIRP irps[256];

    wc_setup(1, 131072u, 2u, 0u);
    A_CHECK(diag_get(L"WcOn") == 1u, "判据4：开关开 + NPWG=128KiB ⇒ WcOn=1");
    A_CHECK(diag_get(L"WcWin") == 131072u, "判据4：窗口 = clamp(NPWG) = 131072");
    for (i = 0u; i < 256u; i++) {
        irps[i] = wc_write((uint64_t)i * 4096ull, 4096u, 0);
        /* 返回时**还没完成** ⇒ 这条写付了"等批"的时间（判据③ 的分母） */
        if (irps[i]->completed_n == 0) { waited++; } else { immediate++; }
    }
    printf("[wcoal] latency: seq256 返回时仍挂起=%d 立即完成=%d（挂起的那部分等待上界 = 计时上限 %u ms / 攒满）\n",
           waited, immediate, (unsigned)diag_get(L"WcMs"));
    for (i = 0u; i < 256u; i++) {
        if (irps[i]->completed_n != 1) { bad++; }
        else if (irps[i]->done_status != STATUS_SUCCESS || irps[i]->done_info != 4096u) { bad++; }
    }
    printf("[wcoal] seq256: file_write calls=%d batch=%u full=%u irpmax=%u bytesmax=%u skip=%u\n",
           g_fw.n, (unsigned)diag_get(L"WcBatchN"), (unsigned)diag_get(L"WcFullN"),
           (unsigned)diag_get(L"WcIrpMax"), (unsigned)diag_get(L"WcBytesMax"),
           (unsigned)diag_get(L"WcSkipN"));
    A_CHECK(bad == 0, "判据4：256 条 IRP 每条恰好完成一次");
    A_CHECK(g_fw.n == 8, "判据4：256 x 4 KiB 顺序写 ⇒ file_write 只有 8 次（今天 256 次）");
    A_CHECK(g_fw.len[0] == 131072u && g_fw.len[7] == 131072u, "判据4：每批 128 KiB");
    A_CHECK(g_fw.off[0] == 0ull && g_fw.off[1] == 131072ull, "判据4：批偏移连续（0,128K,...）");
    A_CHECK(diag_get(L"WcBatchN") == 8u, "判据4：WcBatchN=8（一个键就看得见「并了几次」）");
    A_CHECK(diag_get(L"WcIrpN") == 256u, "判据4：WcIrpN=256（全部进批，没有漏网直通）");
    A_CHECK(diag_get(L"WcFullN") == 8u, "判据4：WcFullN=8（全部由「攒满」触发）");
    A_CHECK(diag_get(L"WcSkipN") == 0xDEADBEEFu,
            "判据4：WcSkipN **缺键**（顺序流一次都没直通；缺键 ≠ 0）");
    A_CHECK(diag_get(L"WcIrpMax") == 32u, "判据4：单批最多 32 条 IRP");
    A_CHECK(diag_get(L"WcBytesMax") == 131072u, "判据4：单批最大 128 KiB");
    A_CHECK(memcmp(g_img, g_src, 1048576u) == 0, "判据4：落盘内容与写入内容逐字节一致");
    A_CHECK(g_dev.io_writes == 256u, "判据4：io_writes 计数与逐 IRP 路径同口径（256）");
    A_CHECK(g_fcb.size == 1048576ull, "判据4：文件尺寸更新到 1 MiB");
    A_CHECK(g_fo.CurrentByteOffset.QuadPart == 1048576ll, "判据4：同步文件指针推进到末尾");
    A_CHECK(g_rml.acq == g_rml.rel, "判据4：remove lock 全配平");
}

static void wc_timer(void)
{
    PIRP p0, p1;

    wc_setup(1, 131072u, 2u, 0u);
    p0 = wc_write(0ull, 4096u, 0);
    p1 = wc_write(4096ull, 4096u, 0);
    A_CHECK(p0->pending != 0 && p1->pending != 0, "判据5：不满一批 ⇒ 两条都挂起（不提前完成）");
    A_CHECK(g_fw.n == 0, "判据5：挂起期间一次 file_write 都不发（C1：ack 之前不落半截）");
    A_CHECK(g_timer.set_n == 1, "判据5：挂起即布防计时器");
    A_CHECK(g_timer.due == -20000ll, "判据5：计时 = 2 ms（WrCoalesceMs 默认，负 = 相对）");
    wc_fire_timer();
    A_CHECK(g_fw.n == 1 && g_fw.len[0] == 8192u, "判据5：计时到 ⇒ 一次 file_write 下发 8 KiB");
    A_CHECK(p0->completed_n == 1 && p0->done_status == STATUS_SUCCESS && p0->done_info == 4096u,
            "判据5：第 1 条按时完成（信息量 = 4096）");
    A_CHECK(p1->completed_n == 1 && p1->done_status == STATUS_SUCCESS && p1->done_info == 4096u,
            "判据5：第 2 条按时完成");
    A_CHECK(diag_get(L"WcTmoN") == 1u, "判据5：WcTmoN=1（计时到触发，可分档判读）");
    A_CHECK(g_work.runs == 1, "判据5：DPC 只排队一次、work item 真跑了一次");
    A_CHECK(g_rml.acq == g_rml.rel, "判据5：remove lock 全配平");
}

static void wc_random(void)
{
    ULONG i;
    PIRP p;
    int held = 0;

    wc_setup(1, 131072u, 2u, 0u);
    g_fcb.size = 100000ull;          /* 已存在的文件：随机写不接在末尾 */
    p = wc_write(50000ull, 4096u, 0);
    A_CHECK(p->pending == 0, "判据6：随机写**不挂起**（延迟与今天逐字相同）");
    A_CHECK(g_fw.n == 1 && g_fw.len[0] == 4096u, "判据6：随机写立即下发一次 4 KiB");
    A_CHECK(diag_get(L"WcSkipN") == 1u, "判据6：WcSkipN 记下这条直通");
    for (i = 0u; i < 16u; i++) {
        p = wc_write(1000ull + (uint64_t)i * 20000ull, 4096u, 0);
        if (p->pending != 0) { held++; }
    }
    A_CHECK(held == 0, "判据6：16 条随机写没有一条被挂起（无附加等待）");
    A_CHECK(g_fw.n == 17, "判据6：17 次随机写 = 17 次 file_write（与今天同数）");
    A_CHECK(g_dev.wc.cur.n == 0u, "判据6：随机流不会在队列里留下半批");
}

static void wc_cancel(void)
{
    PIRP p0, p1, p2;

    wc_setup(1, 131072u, 2u, 0u);
    p0 = wc_write(0ull, 4096u, 0);
    p1 = wc_write(4096ull, 4096u, 0);
    p2 = wc_write(8192ull, 4096u, 0);
    p1->Cancel = TRUE;               /* 排队之后被取消（完成之前的任意时刻） */
    wc_fire_timer();
    A_CHECK(p0->done_status == STATUS_SUCCESS && p0->done_info == 4096u, "判据7：取消不影响第 1 条");
    A_CHECK(p1->done_status == STATUS_CANCELLED && p1->done_info == 0u, "判据7：被取消那条如实回 STATUS_CANCELLED");
    A_CHECK(p2->done_status == STATUS_SUCCESS && p2->done_info == 4096u, "判据7：取消不影响第 3 条");
    A_CHECK(p0->completed_n == 1 && p1->completed_n == 1 && p2->completed_n == 1,
            "判据7：三条都恰好完成一次（不丢完成/不双完成）");
    A_CHECK(g_fw.n == 1 && g_fw.len[0] == 12288u, "判据7：取消不改变批次内容（写下去的是已收到的字节）");
    A_CHECK(diag_get(L"WcCancelN") == 1u, "判据7：WcCancelN=1（批内取消可观测）");
    A_CHECK(g_rml.acq == g_rml.rel, "判据7：remove lock 全配平");
}

static void wc_fail(void)
{
    PIRP p[3];
    ULONG i;
    NTSTATUS st0;

    wc_setup(1, 131072u, 2u, 0u);
    g_fw.rc = STFS_ERR_IO;
    for (i = 0u; i < 3u; i++) { p[i] = wc_write((uint64_t)i * 4096ull, 4096u, 0); }
    wc_fire_timer();
    st0 = p[0]->done_status;
    A_CHECK(NT_SUCCESS(st0) == 0, "判据8：批失败 ⇒ 第 1 条如实失败");
    A_CHECK(p[1]->done_status == st0 && p[2]->done_status == st0, "判据8：整批同一个失败码（不混着成功）");
    A_CHECK(p[0]->done_info == 0u && p[1]->done_info == 0u && p[2]->done_info == 0u,
            "判据8：失败时信息量为 0（不冒充写了一半）");
    A_CHECK(p[0]->completed_n == 1 && p[1]->completed_n == 1 && p[2]->completed_n == 1,
            "判据8：三条都恰好完成一次");
    A_CHECK(diag_get(L"WcFailN") == 1u, "判据8：WcFailN=1");
    A_CHECK(g_fcb.size == 0ull, "判据8：失败不推进文件尺寸");

    /* 部分写（rc=OK 但字节数不足）也必须整批失败 */
    wc_setup(1, 131072u, 2u, 0u);
    g_fw.rc = STFS_OK;
    g_fw.partial = 1;                /* 只写一半字节 */
    for (i = 0u; i < 3u; i++) { p[i] = wc_write((uint64_t)i * 4096ull, 4096u, 0); }
    wc_fire_timer();
    A_CHECK(NT_SUCCESS(p[0]->done_status) == 0 && NT_SUCCESS(p[1]->done_status) == 0 &&
            NT_SUCCESS(p[2]->done_status) == 0, "判据8：部分写不许冒充成功（整批失败）");
    A_CHECK(p[0]->done_info == 0u && p[1]->done_info == 0u && p[2]->done_info == 0u,
            "判据8：部分写失败时信息量为 0");
}

static void wc_off_is_today(void)
{
    ULONG i;
    int calls_off, calls_4k;
    uint32_t len_off[256], len_4k[256];
    int n_off, n_4k;

    /* ① 开关关（默认） */
    wc_setup(0, 131072u, 2u, 0u);
    A_CHECK(diag_get(L"WcOn") == 0u, "判据2：默认关 ⇒ WcOn=0");
    A_CHECK(g_dev.wc.window == 0u && g_dev.wc.buf == NULL, "判据2：默认关 ⇒ 窗口 0 / 不分配缓冲");
    A_CHECK(g_alloc.n == 0, "判据2：默认关 ⇒ **零分配**");
    for (i = 0u; i < 8u; i++) { (void)wc_write((uint64_t)i * 4096ull, 4096u, 0); }
    calls_off = g_fw.n;
    n_off = (g_fw.n < 256) ? g_fw.n : 256;
    for (i = 0u; i < (ULONG)n_off; i++) { len_off[i] = g_fw.len[i]; }
    A_CHECK(calls_off == 8, "判据2：开关关 ⇒ 每次写一次 file_write（8 次）");
    A_CHECK(g_timer.set_n == 0, "判据2：开关关 ⇒ 计时器一次都不布防");
    A_CHECK(g_fw.len[0] == 4096u, "判据2：开关关 ⇒ 每次 4 KiB（逐字今天）");

    /* ② 窗口 = 4 KiB（配置给 4096）：**不启用**，读数必须与开关关逐字相同 */
    wc_setup(1, 131072u, 2u, 4096u);
    A_CHECK(diag_get(L"WcWin") == 4096u, "判据3：窗口=4 KiB ⇒ WcWin 如实记 4096");
    A_CHECK(diag_get(L"WcOn") == 0u, "判据3：窗口=4 KiB ⇒ 不启用（等价于关）");
    A_CHECK(diag_get(L"WcWhy") == 3u, "判据3：WcWhy=3（窗口太小：装不下两条 4 KiB）");
    A_CHECK(g_alloc.n == 0, "判据3：窗口=4 KiB ⇒ 零分配");
    for (i = 0u; i < 8u; i++) { (void)wc_write((uint64_t)i * 4096ull, 4096u, 0); }
    calls_4k = g_fw.n;
    n_4k = (g_fw.n < 256) ? g_fw.n : 256;
    for (i = 0u; i < (ULONG)n_4k; i++) { len_4k[i] = g_fw.len[i]; }
    A_CHECK(calls_4k == calls_off, "判据3：窗口=4 KiB 的下发次数与关逐字相同");
    A_CHECK(n_4k == n_off && memcmp(len_off, len_4k, (size_t)n_off * sizeof(uint32_t)) == 0,
            "判据3：窗口=4 KiB 的下发尺寸序列与关逐字相同");
    A_CHECK(g_timer.set_n == 0, "判据3：窗口=4 KiB ⇒ 计时器一次都不布防");
}

static void wc_window(void)
{
    A_CHECK(StfsWinWcoalWindow(0u, 0u) == 131072u, "判据1：NPWG 读不到 ⇒ 今天的 128 KiB（不退到 4 KiB）");
    A_CHECK(StfsWinWcoalWindow(65536u, 0u) == 65536u, "判据1：NPWG=64 KiB ⇒ 窗口 64 KiB");
    A_CHECK(StfsWinWcoalWindow(4096u, 0u) == 4096u, "判据1：NPWG=4 KiB ⇒ 窗口 4 KiB");
    A_CHECK(StfsWinWcoalWindow(131072u, 0u) == 131072u, "判据1：NPWG=128 KiB ⇒ 128 KiB");
    A_CHECK(StfsWinWcoalWindow(0u, 4096u) == 4096u, "判据1：配置 4 KiB ⇒ 夹到 4 KiB");
    A_CHECK(StfsWinWcoalWindow(0u, 1048576u) == 131072u, "判据1：配置 1 MiB ⇒ 夹到 128 KiB");
    A_CHECK(StfsWinWcoalWindow(0u, 1u) == 4096u, "判据1：配置 1 B ⇒ 夹到 4 KiB");
    A_CHECK(StfsWinWcoalWindow(1048576u, 0u) == 131072u, "判据1：NPWG 超区间 ⇒ 夹到 128 KiB");
}

static void wc_guards(void)
{
    PIRP p;
    int base;

    wc_setup(1, 131072u, 2u, 0u);
    base = g_fw.n;
    /* 超窗口的单条写：直通 */
    p = wc_irp_new(0ull, 262144u);
    A_CHECK(StfsWinWcoalOffer(&g_dev, p, &g_fcb, 0ull, 262144u, g_src) == 0u,
            "判据10：单条超窗口 ⇒ 不攒（直通）");
    /* 已取消的 IRP 进不来 */
    p->Cancel = TRUE;
    A_CHECK(StfsWinWcoalOffer(&g_dev, p, &g_fcb, 0ull, 4096u, g_src) == 0u,
            "判据10：已取消的写 ⇒ 不攒");
    p->Cancel = FALSE;
    /* 分页写不攒 */
    p->Flags = IRP_PAGING_IO;
    A_CHECK(StfsWinWcoalOffer(&g_dev, p, &g_fcb, 0ull, 4096u, g_src) == 0u,
            "判据10：分页写 ⇒ 不攒");
    p->Flags = 0u;
    /* 高 IRQL 不攒 */
    wc_set_irql(DISPATCH_LEVEL);
    A_CHECK(StfsWinWcoalOffer(&g_dev, p, &g_fcb, 0ull, 4096u, g_src) == 0u,
            "判据10：非 PASSIVE ⇒ 不攒");
    wc_set_irql(PASSIVE_LEVEL);
    /* remove lock 拿不到（正在拆除）不攒 */
    g_rml.fail = 1;
    A_CHECK(StfsWinWcoalOffer(&g_dev, p, &g_fcb, 0ull, 4096u, g_src) == 0u,
            "判据10：拿不到 remove lock（拆除中）⇒ 不攒、交给今天的路");
    g_rml.fail = 0;
    A_CHECK(g_fw.n == base && g_dev.wc.cur.n == 0u, "判据10：以上全都没有下发、也没有留下半批");
    A_CHECK(g_rml.acq == g_rml.rel, "判据10：被拒的那次也把 remove lock 还回去了");
}

static void wc_overlap_and_teardown(void)
{
    PIRP p;

    /* 重叠读必须先冲批（否则读到旧字节） */
    wc_setup(1, 131072u, 2u, 0u);
    (void)wc_write(0ull, 4096u, 0);
    (void)wc_write(4096ull, 4096u, 0);
    A_CHECK(g_fw.n == 0, "判据9：两条还挂着（没有下发）");
    A_CHECK(StfsWinWcoalDrainOverlap(&g_dev, (stfs_handle_t)7, 4096ull, 4096u) == 1u,
            "判据9：重叠读 ⇒ 先冲批");
    A_CHECK(g_fw.n == 1 && g_fw.len[0] == 8192u, "判据9：冲批是一次 8 KiB 的下发");
    A_CHECK(g_fcb.size == 8192ull, "判据9：冲完尺寸前进（此后 8192 起算顺序证据）");
    (void)wc_write(8192ull, 4096u, 0);
    (void)wc_write(12288ull, 4096u, 0);
    A_CHECK(StfsWinWcoalDrainOverlap(&g_dev, (stfs_handle_t)99, 0ull, 4096u) == 0u,
            "判据9：别的句柄的读 ⇒ 不冲批");
    A_CHECK(StfsWinWcoalDrainOverlap(&g_dev, (stfs_handle_t)7, 500000ull, 4096u) == 0u,
            "判据9：不重叠的读 ⇒ 不冲批");
    A_CHECK(g_fw.n == 1, "判据9：以上两次读都没有触发下发");

    /* 拆除：挂起的批必须冲干净（每个挂起 IRP 都持 remove lock，不冲就 Wait 不动） */
    StfsWinWcoalTeardown(&g_dev);
    A_CHECK(g_fw.n == 2 && g_fw.len[1] == 8192u, "判据9：拆除把挂起的批冲下去了");
    p = NULL;
    A_CHECK(g_dev.wc.cur.n == 0u, "判据9：拆除后队列为空");
    A_CHECK(g_dev.wc.stop == 1, "判据9：拆除后 stop 旗已落（worker 不再开新一轮）");
    A_CHECK(g_timer.cancel_n == 1, "判据9：拆除取消了计时器");
    A_CHECK(g_rml.acq == g_rml.rel, "判据9：拆除后 remove lock 全配平");
    StfsWinWcoalFree(&g_dev);
    A_CHECK(g_dev.wc.buf == NULL && g_dev.wc.window == 0u, "判据9：Free 之后缓冲/窗口都清空");
    A_CHECK(g_alloc.n == g_alloc.free_n, "判据9：分配与释放配平（无泄漏）");
}

static void wc_init_alloc_fail(void)
{
    wc_mock_reset();
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.self = (PDEVICE_OBJECT)&g_obj;
    g_dev.opened = TRUE;
    g_dev.api = &g_api;
    g_dev.npwg_batch = 131072u;
    g_dev.npwg_trust = 1u;
    wc_cfg_set(L"WrCoalesce", 1u);
    wc_cfg_set(L"WrCoalesceMs", 2u);
    wc_cfg_set(L"WrCoalesceWin", 0u);
    g_alloc.fail = 1;
    StfsWinWcoalInit(&g_dev);
    A_CHECK(diag_get(L"WcOn") == 0u, "判据2：窗口缓冲分配失败 ⇒ 不启用（不假装攒批）");
    A_CHECK(diag_get(L"WcWhy") == 1u, "判据2：WcWhy=1（分配失败）");
    A_CHECK(g_dev.wc.buf == NULL && g_dev.wc.window == 0u, "判据2：分配失败后状态干净");
}

static int wc_main(void)
{
    wc_window();
    wc_off_is_today();
    wc_seq256();
    wc_timer();
    wc_random();
    wc_cancel();
    wc_fail();
    wc_guards();
    wc_overlap_and_teardown();
    wc_init_alloc_fail();
    printf("[result] checks=%d fails=%d\n", wc_checks, wc_fails);
    printf("SUMMARY slice_wcoal verdict=%s checks=%d failed=%d\n",
           (wc_fails == 0) ? "PASS" : "FAIL", wc_checks, wc_fails);
    return (wc_fails == 0) ? 0 : 1;
}

int main(void) { return wc_main(); }
