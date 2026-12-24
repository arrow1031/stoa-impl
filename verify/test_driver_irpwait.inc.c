/* test_driver_irpwait.inc.c -- negative control：同步 IRP 到点未完成时，函数不许把
 * **栈上**的 KEVENT/IO_STATUS_BLOCK 留在仍然 pending 的 IRP 里就走人。
 *
 * 事故形状（2026-12-09，带符号的真崩溃）：
 *   stfs!StfsWinFsdControl+0xdfb  ← 挂载路径「等 ready」50ms×10 轮询
 *   KeDelayExecutionThread → KiDeliverApc → IopCompleteRequest+0x890 → KeSetEvent+0xa5
 *   页错误 0xfffffffffff00008 @ IRQL 2，BUGCHECK a (IRQL_NOT_LESS_OR_EQUAL)
 * 机制：WinFsdSync2 把**栈上**的 KEVENT 交给 IoBuildSynchronousFsdRequest（IRP->UserEvent），
 *   120ms 预算到点就 return STATUS_IO_TIMEOUT —— 帧消失后 IRP 仍 pending，迟到的完成
 *   在别人（复用同一段栈的 StfsWinFsdControl）的帧里 KeSetEvent ⇒ 解引用垃圾。
 *
 * 本文件跑的是**生产切片**（selftest_driver_irpwait.py 机械抽出 WinFsdSync2），不是第二实现。
 * 断言（修前必须红、修后必须绿）：
 *   i1/i2/i3 到点返回时 IRP **必然已完成**（pending == NULL），且不再有「放弃缓冲」记账
 *            （SynPoison/SynLeak 恒 0 —— lead 给的现场读数口径）；
 *   i1/i2    迟到完成**不许**落到已经离开作用域的 KEVENT 上（mock 的 dead-stack 记账）；
 *   i4/i5/i6 正常路径（预算内完成 / 立刻失败 / 超时后恢复）行为不变。
 */
#include <stdarg.h>

static int g_fails;
static int g_pends;
static int g_checks;

static void check(int cond, const char *tag, const char *fmt, ...)
{
    va_list ap;
    char detail[256];

    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    g_checks++;
    if (cond) {
        printf("CHECK PASS %s | %s\n", tag, detail);
    } else {
        printf("CHECK FAIL %s | %s\n", tag, detail);
        g_fails++;
    }
}

static void pending(const char *tag, const char *why)
{
    printf("CHECK PEND %s | %s\n", tag, why);
    g_pends++;
}

static DEVICE_OBJECT g_dev;

static void dev_setup(ULONG flags)
{
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.Type = FILE_DEVICE_DISK;
    g_dev.Flags = flags;
    g_dev.StackSize = 4;
    g_dev.AlignmentRequirement = 0;
    g_dev.SectorSize = 512;
}

static void plan_set(int mode, NTSTATUS st, long info_kind, UCHAR fill)
{
    memset(&g_mock_plan, 0, sizeof(g_mock_plan));
    g_mock_plan.mode = mode;
    g_mock_plan.status = st;
    g_mock_plan.info_kind = info_kind;
    g_mock_plan.fill = fill;
}

static UCHAR *tbuf(SIZE_T n)
{
    return (UCHAR *)ExAllocatePoolWithTag(NonPagedPool, n, 0x54455354u);
}

static void tfree(UCHAR *p)
{
    if (p != NULL) { ExFreePoolWithTag(p, 0x54455354u); }
}

/* 一笔「低层故意拖过预算」的读（mode 3：任何**有界**等待都超时 —— 现场那笔读被诊断拖到 ~350ms，
 * 而挂载预算是 120ms ⇒ 只有真正等到完成（无超时等待）才可能绿）。 */
static void i1_stall_past_budget_read(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(3, STATUS_SUCCESS, 0, 0xC7);
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);

    /* ① 语义不变：预算内没等到 ⇒ 如实报超时（上层仍按 timed_out 重试）。 */
    check(st == STATUS_IO_TIMEOUT, "i1.timeout_status",
          "st=%08x (want C00000B5)", (unsigned)st);
    check(ab == TRUE, "i1.timed_out_flag",
          "ab=%d (upper layer reads this as timed_out)", (int)ab);
    /* ② 判据核心：返回时 IRP 必须已经完成 —— 它的 UserEvent/UserIosb 指向本帧栈。 */
    check(mock_pending_irp() == NULL, "i1.no_irp_in_flight_after_return",
          "pending IRP after return=%lx", (unsigned long)(uintptr_t)mock_pending_irp());
    check(mock_cancels() >= 1, "i1.cancel_requested",
          "IoCancelIrp calls=%d", mock_cancels());
    /* ③ 放弃型记账必须不再发生：现场 SynPoison=3 / SynLeak=3 要变成 0。 */
    check(g_fsd_poison_n == 0, "i1.no_poison",
          "g_fsd_poison_n=%ld (SynPoison must stay 0)", (long)g_fsd_poison_n);
    check(g_fsd_leak_n == 0, "i1.no_leak",
          "g_fsd_leak_n=%ld (SynLeak must stay 0)", (long)g_fsd_leak_n);
    /* ⑤ 迟到完成不许落到已经离开作用域的事件上。
     * ⚠ 必须先于 tfree(b)：返回时 IRP 仍 pending 的变异体还攥着 b（irp->UserBuffer），
     *   先释放再 fire_late 是往已释放堆写 ⇒ 0xC0000005 崩在 CHECK FAIL 打印前
     *   （2026-12-15 快照：mutated fails=0 rc=0xC0000005 caught_tag=no）。 */
    mock_scope_exit();
    mock_fire_late();
    check(mock_dead_setevents() == 0, "i1.no_setevent_on_dead_stack_event",
          "dead-stack KeSetEvent=%d (dump: IopCompleteRequest->KeSetEvent)",
          mock_dead_setevents());
    check(mock_bad_event_sets() == 0, "i1.no_setevent_on_garbage",
          "never-initialized KeSetEvent=%d", mock_bad_event_sets());
    check(g_mock_viol_n == 0, "i1.no_mock_violation", "viol=%d first=%s",
          g_mock_viol_n, (g_mock_viol_n > 0) ? g_mock_viol[0] : "");
    /* ④ IRP 已完成 ⇒ bounce 可立刻释放（调用方缓冲同理）。 */
    tfree(b);
    check(mock_live_allocs() == 0, "i1.no_orphan_bounce",
          "live allocs=%d", mock_live_allocs());
}

/* 写方向同一类洞（同一函数、同一栈对象）。 */
static void i2_stall_past_budget_write(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(3, STATUS_SUCCESS, 0, 0);
    b = tbuf(4096);
    memset(b, 0x3C, 4096);
    st = WinFsdSync2(TRUE, &g_dev, b, 4096u, 4096ull, 120u, &got, &ab, FALSE);
    check(st == STATUS_IO_TIMEOUT, "i2.timeout_status", "st=%08x", (unsigned)st);
    check(mock_pending_irp() == NULL, "i2.no_irp_in_flight_after_return",
          "pending IRP after return=%lx", (unsigned long)(uintptr_t)mock_pending_irp());
    check(g_fsd_poison_n == 0, "i2.no_poison", "g_fsd_poison_n=%ld", (long)g_fsd_poison_n);
    /* 同 i1：fire_late 必须在 tfree(b) 之前（pending 变异体还攥着 b）。 */
    mock_scope_exit();
    mock_fire_late();
    check(mock_dead_setevents() == 0, "i2.no_setevent_on_dead_stack_event",
          "dead-stack KeSetEvent=%d", mock_dead_setevents());
    tfree(b);
    check(mock_live_allocs() == 0, "i2.no_orphan_bounce", "live allocs=%d", mock_live_allocs());
}

/* 连续三笔超时（对标现场 SynPoison=3）：每一笔都必须完成，不得累积挂起。 */
static void i3_three_consecutive_timeouts(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        UCHAR *b;
        ULONG got = 0u;
        BOOLEAN ab = FALSE;
        NTSTATUS st;

        mock_reset();
        dev_setup(DO_DIRECT_IO);
        plan_set(3, STATUS_SUCCESS, 0, 0xC7);
        b = tbuf(4096);
        st = WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);
        tfree(b);
        if (st != STATUS_IO_TIMEOUT || mock_pending_irp() != NULL || g_fsd_poison_n != 0) {
            check(0, "i3.repeat_timeouts",
                  "round %d: st=%08x pending=%lx poison=%ld", i, (unsigned)st,
                  (unsigned long)(uintptr_t)mock_pending_irp(), (long)g_fsd_poison_n);
            return;
        }
    }
    check(1, "i3.repeat_timeouts", "3 rounds: timed-out but completed, nothing in flight");
}

/* 正常路径（预算内完成）：状态/数据不变，且绝不取消。 */
static void i4_inline_ok_unchanged(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0xC7);
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);
    check(st == STATUS_SUCCESS, "i4.status", "st=%08x", (unsigned)st);
    check(got == 4096u, "i4.got", "got=%lu", (unsigned long)got);
    check(b[0] == 0xC7 && b[4095] == 0xC7, "i4.data",
          "first=%02x last=%02x", (unsigned)b[0], (unsigned)b[4095]);
    check(ab == FALSE, "i4.not_timed_out", "ab=%d", (int)ab);
    check(mock_cancels() == 0, "i4.no_cancel", "cancels=%d", mock_cancels());
    tfree(b);
    check(mock_live_allocs() == 0, "i4.no_leak", "live allocs=%d", mock_live_allocs());
}

/* 低层立刻失败（非 PENDING）：如实透传，不取消、不等待。 */
static void i5_inline_error_unchanged(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_IO_DEVICE_ERROR, 3, 0);
    b = tbuf(4096);
    st = WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);
    check(st == STATUS_IO_DEVICE_ERROR, "i5.status", "st=%08x", (unsigned)st);
    check(ab == FALSE, "i5.not_timed_out", "ab=%d", (int)ab);
    check(mock_cancels() == 0, "i5.no_cancel", "cancels=%d", mock_cancels());
    tfree(b);
    check(mock_live_allocs() == 0, "i5.no_leak", "live allocs=%d", mock_live_allocs());
}

/* 超时之后紧接着一笔正常读：状态机没有被上一笔污染。 */
static void i6_recover_after_timeout(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(3, STATUS_SUCCESS, 0, 0xC7);
    b = tbuf(4096);
    (void)WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);
    tfree(b);

    mock_reset();
    plan_set(0, STATUS_SUCCESS, 0, 0x5C);
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync2(FALSE, &g_dev, b, 4096u, 0ull, 120u, &got, &ab, FALSE);
    check(st == STATUS_SUCCESS, "i6.recovered", "st=%08x after a timeout", (unsigned)st);
    check(got == 4096u && b[0] == 0x5C, "i6.recovered_data", "got=%lu first=%02x",
          (unsigned long)got, (unsigned)b[0]);
    tfree(b);
    check(mock_live_allocs() == 0, "i6.no_leak", "live allocs=%d", mock_live_allocs());
}

int main(void)
{
    /* 行缓冲在管道里失效 ⇒ 变异体若崩在打印中途，CHECK FAIL 丢光被当成 fails=0；
     * 关缓冲，每行立刻落到父进程的管道里。 */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("slice_irpwait: production WinFsdSync2 + scripted lower device\n");
    i1_stall_past_budget_read();
    i2_stall_past_budget_write();
    i3_three_consecutive_timeouts();
    i4_inline_ok_unchanged();
    i5_inline_error_unchanged();
    i6_recover_after_timeout();
    printf("SUMMARY slice_irpwait verdict=%s checks=%d failed=%d pends=%d dead_setevents=%d bad_event_sets=%d cancels=%d\n",
           (g_fails == 0) ? "PASS" : "FAIL", g_checks, g_fails, g_pends,
           mock_dead_setevents(), mock_bad_event_sets(), mock_cancels());
    return (g_fails == 0) ? 0 : 1;
}