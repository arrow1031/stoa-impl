/* test_driver_io.inc.c -- fault-injection scenarios for the driver's synchronous
 * I/O layer. Included into the generated TU *after* the mechanically extracted
 * production slices, so the production statics are exercised directly (there is
 * no second implementation of WinFsdSync, WinXferPriv/Caller or WinRawIo).
 *
 * Contract asserted (the design the production code now implements):
 *   - Information < Length  => STATUS_DEVICE_DATA_ERROR; a short *successful* read
 *                              may copy only its completed prefix (RawIo relies on it);
 *   - Information > Length  => STATUS_DEVICE_DATA_ERROR, out_got = 0, no copy;
 *   - error completion      => caller buffer untouched when Information == 0;
 *   - budget expiry + completion inside grace => success, everything freed;
 *   - budget+grace expiry   => STATUS_IO_TIMEOUT, out_abandoned = TRUE, caller's own
 *                              buffer not referenced by the pending IRP (safe to free),
 *                              late completion frees ctx/bounce/IRP/MDL and drops
 *                              target/thread references (no permanent leak);
 *                              ★2026-12-09 起，WinFsdSync2（栈对象的同步 IRP）改走
 *                              「取消 + 等它真的完成」：返回时 IRP 必然已完成、池块全清。
 *   - allocation / IRP / MDL construction failure => honest failure, nothing leaked;
 *   - IOCTL path frees its explicitly built IRP; short IOCTL information is red.
 *
 * 2026-12-14（cut-4 第一步）：s0/s3/s4/s5/s6/s7/s8 七个场景随 WinFsdSync 一起下机。
 *   依据：WinFsdSync 在生产代码里零调用（全文件唯一出现是它自己的定义），生产走 WinFsdSync2
 *   （栈对象 + 取消后无超时等待）。这 7 个场景测的是池上下文实现的路径（放弃 + 迟到完成、
 *   池上 IRP/MDL 构造失败），该路径随实现一起消失，留着也没有被测物。
 *   归档：删除前最后一份 = git show 658d2b1:verify/test_driver_io.inc.c（及同提交的 stfs_win.c）。
 *   覆盖变化：场景 18 -> 11（-39%），被删的全是死路径的测试，不是活路径的。
 */
#include <stdarg.h>

static int g_fails;
static int g_pends;

static void check(int cond, const char *tag, const char *fmt, ...)
{
    va_list ap;
    char detail[256];
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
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

static void expect_clean(const char *tag)
{
    int a = mock_live_allocs();
    int i = mock_live_irps();
    int m = mock_live_mdls();
    int o = mock_live_obj_refs();
    const char *v = (g_mock_viol_n > 0) ? g_mock_viol[0] : "";
    check(a == 0 && i == 0 && m == 0 && o == 0 && g_mock_viol_n == 0, tag,
          "live allocs=%d irps=%d mdls=%d objrefs=%d viol=%d first_viol='%s'",
          a, i, m, o, g_mock_viol_n, v);
}

/* ---------------- B: WinXferCaller read success ------------------------- */
static void s1_xfercaller_ok(void)
{
    UCHAR *caller;
    uint32_t done = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0x3C);
    caller = tbuf(8192);
    memset(caller, 0, 8192);
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 8192u, 512u, 100u, &done, &ab, NULL, FALSE);
    check(st == STATUS_SUCCESS, "s1.status", "st=%08x", (unsigned)st);
    check(ab == FALSE, "s1.abandoned", "ab=%d", (int)ab);
    check(done == 8192u, "s1.done", "done=%u", done);
    check(caller[0] == 0x3C && caller[8191] == 0x3C, "s1.data", "first=%02x last=%02x",
          (unsigned)caller[0], (unsigned)caller[8191]);
    tfree(caller);
    expect_clean("s1.resources");
}

/* ---------------- C: short success is an honest error -------------------- */
static void s2_short_success(void)
{
    UCHAR *caller;
    uint32_t done = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 1, 0x77);   /* Information = len/2 */
    caller = tbuf(4096);
    memset(caller, 0x11, 4096);
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab, NULL, FALSE);
    check(st == STATUS_DEVICE_DATA_ERROR, "s2.short_success_status",
          "st=%08x (want C000009C)", (unsigned)st);
    /* A short successful read carries a valid completed prefix; copying that prefix
     * before mapping to an error is intentional (RawIo copies completed bytes on
     * failure too). What must never happen is reporting success for a short transfer. */
    check(done == 2048u, "s2.short_success_bytes_done", "bytes_done=%u (want 2048)", done);
    {
        SIZE_T i;
        int prefix_ok = 1, tail_ok = 1;
        for (i = 0; i < 2048u; ++i) { if (caller[i] != 0x77) { prefix_ok = 0; } }
        for (i = 2048u; i < 4096u; ++i) { if (caller[i] != 0x11) { tail_ok = 0; } }
        check(prefix_ok, "s2.completed_prefix", "completed prefix copied truthfully");
        check(tail_ok, "s2.untouched_tail", "incomplete tail retains caller sentinel");
    }
    tfree(caller);
    expect_clean("s2.resources");
}

static void s2b_hard_error_no_copy(void)
{
    UCHAR *caller;
    uint32_t done = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_IO_DEVICE_ERROR, 3, 0x66);   /* error, Information = 0 */
    caller = tbuf(4096);
    memset(caller, 0x11, 4096);
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab, NULL, FALSE);
    check(st == STATUS_IO_DEVICE_ERROR, "s2b.error_status", "st=%08x", (unsigned)st);
    check(caller[0] == 0x11 && caller[4095] == 0x11, "s2b.no_copy_on_error",
          "first=%02x last=%02x (must stay 11)", (unsigned)caller[0], (unsigned)caller[4095]);
    tfree(caller);
    expect_clean("s2b.resources");
}

/* ---------------- J: caller buffer is never referenced by the IRP ------- */
static void s9_caller_buffer_not_referenced(void)
{
    UCHAR *caller;
    uint32_t done = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;
    int i;
    uintptr_t lb, ub;
    int ref_hit = 0;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(2, STATUS_SUCCESS, 0, 0x5E);
    caller = tbuf(4096);
    lb = (uintptr_t)caller;
    ub = lb + 4096u;
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab, NULL, FALSE);
    check(st == STATUS_IO_TIMEOUT, "s9.timeout_status", "st=%08x", (unsigned)st);
    check(ab == TRUE, "s9.abandoned_flag", "ab=%d", (int)ab);
    for (i = 0; i < g_mock_irp_n; i++) {
        uintptr_t x;
        if (g_mock_irps[i].freed || g_mock_irps[i].buf == NULL) { continue; }
        x = (uintptr_t)g_mock_irps[i].buf;
        if (x >= lb && x < ub) { ref_hit = 1; }
    }
    check(ref_hit == 0, "s9.no_caller_buffer_ref",
          "pending IRP must not reference the caller buffer (hit=%d)", ref_hit);
    /* contract: caller can free its own buffer immediately after ab=TRUE */
    ExFreePoolWithTag(caller, 0x54455354u);
    check(g_mock_viol_n == 0, "s9.free_caller_buffer_safe",
          "freeing the caller buffer right after timeout must be legal (viol=%d %s)",
          g_mock_viol_n, (g_mock_viol_n > 0) ? g_mock_viol[0] : "");
    mock_fire_late();
    /* ★2026-12-09（IRP 等待纪律）：WinFsdSync2 的超时路径改成「取消 + 等它真的完成」，
     *   所以这里**不再**允许“毒化一块 bounce” —— 完成之后缓冲可以释放。
     *   判据比旧版**更严**：IRP/MDL/对象引用/池块全部归零，且确实下发过取消、没有留在飞的 IRP。
     *   （旧 WinFsdSync 的池上下文路径与它的 s5 场景已于 2026-12-14 随实现一起下机 —— 见文件头。） */
    check(mock_live_irps() == 0, "s9.resources_irp", "irps=%d", mock_live_irps());
    check(mock_live_mdls() == 0, "s9.resources_mdl", "mdls=%d", mock_live_mdls());
    check(mock_live_obj_refs() == 0, "s9.resources_obj", "objrefs=%d", mock_live_obj_refs());
    check(mock_live_allocs() == 0, "s9.resources_all_freed",
          "allocs=%d（超时路径已完成 ⇒ 不留毒化块）", mock_live_allocs());
    check(mock_cancels() >= 1, "s9.cancel_requested", "cancels=%d", mock_cancels());
    check(mock_pending_irp() == NULL, "s9.no_pending_irp",
          "pending=%lx", (unsigned long)(uintptr_t)mock_pending_irp());
    check(g_mock_viol_n == 0, "s9.resources_no_violation", "viol=%d", g_mock_viol_n);
}

/* ---------------- K/L: WinRawIo unaligned read / RMW write -------------- */
static void s10_rawio_unaligned_read(void)
{
    UCHAR *caller;
    uint32_t sd = 0u, to = 9u;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0xC3);
    caller = tbuf(2560);
    memset(caller, 0, 2560);
    /* B5 之后 WinRawIo 多一个 MaxSectors（容量安全闸，位置在 BudgetMs 之前）。
     * 1024 扇区的设备上，1+5 扇区在界内，走正常路径。 */
    st = WinRawIo(FALSE, &g_dev, caller, 1ull, 5u, 4096u, 1024ull, 100u, &sd, &to, NULL, FALSE);
    check(st == STATUS_SUCCESS, "s10.status", "st=%08x", (unsigned)st);
    check(sd == 5u, "s10.sectors_done", "sd=%u", sd);
    check(to == 0u, "s10.timed_out", "to=%u", to);
    check(caller[0] == 0xC3 && caller[2559] == 0xC3, "s10.data", "first=%02x last=%02x",
          (unsigned)caller[0], (unsigned)caller[2559]);
    tfree(caller);
    expect_clean("s10.resources");
}

static void s11_rawio_unaligned_write(void)
{
    UCHAR *caller;
    uint32_t sd = 0u, to = 9u;
    NTSTATUS st;
    int saw_read = 0, saw_write = 0, i;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0xE1);
    caller = tbuf(2560);
    memset(caller, 0xE1, 2560);
    st = WinRawIo(TRUE, &g_dev, caller, 1ull, 5u, 4096u, 1024ull, 100u, &sd, &to, NULL, FALSE);
    check(st == STATUS_SUCCESS, "s11.status", "st=%08x", (unsigned)st);
    for (i = 0; i < g_mock_op_n; i++) {
        if (g_mock_op_log[i] == IRP_MJ_READ) { saw_read = 1; }
        if (g_mock_op_log[i] == IRP_MJ_WRITE) { saw_write = 1; }
    }
    check(saw_read == 1 && saw_write == 1, "s11.read_modify_write",
          "partial-sector write must read-modify-write (read=%d write=%d)", saw_read, saw_write);
    check(g_mock_capture_len >= 512u + 2560u, "s11.capture_len",
          "captured device write len=%lu (must cover head 512 + 2560)",
          (unsigned long)g_mock_capture_len);
    if (g_mock_capture_len >= 512u + 2560u) {
        check(g_mock_capture[512] == 0xE1 && g_mock_capture[512 + 2559] == 0xE1,
              "s11.capture_payload", "payload head=%02x tail=%02x",
              (unsigned)g_mock_capture[512], (unsigned)g_mock_capture[512 + 2559]);
    }
    tfree(caller);
    expect_clean("s11.resources");
}

/* s11b: 容量安全闸（B5 新增）—— 越界 LBA 必须在**发出任何 I/O 之前**被拒，
 * 且拒绝可判：StfsWinRawOobMark 打 RawOobN/Lba/Cnt/Max 四个点。旧 mock 没有这个面。 */
static void s11b_rawio_oob_rejected(void)
{
    UCHAR *caller;
    uint32_t sd = 9u, to = 9u;
    NTSTATUS st;
    unsigned long d0;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0x5A);
    caller = tbuf(2560);
    memset(caller, 0, 2560);
    d0 = g_mock_diag_mount_n;
    /* 1024 扇区设备：StartSector=1024 已在界外（减法判据 5 > 1024-1024）。 */
    st = WinRawIo(FALSE, &g_dev, caller, 1024ull, 5u, 4096u, 1024ull, 100u, &sd, &to, NULL, FALSE);
    check(st == STATUS_INVALID_PARAMETER, "s11b.status", "st=%08x (want C000000D)", (unsigned)st);
    check(g_mock_op_n == 0, "s11b.no_io_before_reject",
          "ops dispatched=%d (reject must precede any I/O)", g_mock_op_n);
    check(sd == 0u && to == 0u, "s11b.outs_zeroed", "sd=%u to=%u", sd, to);
    check(g_mock_diag_mount_n - d0 >= 4u, "s11b.diag_marks",
          "diag mount marks=%lu (want RawOobN/Lba/Cnt/Max)", g_mock_diag_mount_n - d0);
    check(caller[0] == 0u && caller[2559] == 0u, "s11b.no_copy", "first=%02x last=%02x",
          (unsigned)caller[0], (unsigned)caller[2559]);
    tfree(caller);
    expect_clean("s11b.resources");
}

/* ---------------- M: IOCTL path (IRP ownership) -------------------------- */
static void s12_ioctl_success(void)
{
    unsigned char out[32];
    ULONG info = 0u;
    BOOLEAN ab = TRUE;
    NTSTATUS st;
    int live_after;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0x7F);
    memset(out, 0, sizeof(out));
    st = WinIoctlSync(&g_dev, IOCTL_DISK_GET_LENGTH_INFO, out, (ULONG)sizeof(out), 100u, &info, &ab);
    check(st == STATUS_SUCCESS, "s12.status", "st=%08x", (unsigned)st);
    check(info == sizeof(out), "s12.info", "info=%lu (want %lu)",
          (unsigned long)info, (unsigned long)sizeof(out));
    check(out[31] == 0x7F, "s12.output_copied", "out[31]=%02x (buffered output must be copied)",
          (unsigned)out[31]);
    live_after = mock_live_irps();
    check(live_after == 0, "s12.irp_freed",
          "explicitly built IRP must be freed by the driver; live=%d", live_after);
    expect_clean("s12.resources");
}

static void s12b_ioctl_short_info(void)
{
    unsigned char out[32];
    ULONG info = 123u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 1, 0x7F);   /* Information = OutLen/2 */
    memset(out, 0x22, sizeof(out));
    st = WinIoctlSync(&g_dev, IOCTL_DISK_GET_LENGTH_INFO, out, (ULONG)sizeof(out), 100u, &info, &ab);
    check(st == STATUS_DEVICE_DATA_ERROR, "s12b.ioctl_short_status",
          "st=%08x (want C000009C)", (unsigned)st);
    check(info == 0u, "s12b.ioctl_short_info", "info=%lu (must be 0)", (unsigned long)info);
    check(out[0] == 0x22 && out[31] == 0x22, "s12b.ioctl_short_no_copy",
          "caller buffer must not receive a short answer (first=%02x)", (unsigned)out[0]);
    expect_clean("s12b.resources");
}

/* ---------------- N: staging allocation failure -------------------------- */
static void s13_staging_alloc_fail(void)
{
    UCHAR *caller;
    uint32_t done = 0u;
    BOOLEAN ab = TRUE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0);
    caller = tbuf(4096);            /* allocate before injecting failure */
    g_mock_fail_alloc_after = 0;    /* every following pool allocation fails */
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab, NULL, FALSE);
    check(st == STATUS_INSUFFICIENT_RESOURCES, "s13.alloc_fail_status",
          "st=%08x (want C000009A)", (unsigned)st);
    tfree(caller);
    expect_clean("s13.resources");
}

static int run_all(void)
{
    s1_xfercaller_ok();
    s2_short_success();
    s2b_hard_error_no_copy();
    s9_caller_buffer_not_referenced();
    s10_rawio_unaligned_read();
    s11_rawio_unaligned_write();
    s11b_rawio_oob_rejected();
    s12_ioctl_success();
    s12b_ioctl_short_info();
    s13_staging_alloc_fail();
    printf("SUMMARY fails=%d pends=%d\n", g_fails, g_pends);
    return (g_fails == 0) ? 0 : 1;
}

int main(void)
{
    return run_all();
}
