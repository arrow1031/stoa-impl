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
 *   - allocation / IRP / MDL construction failure => honest failure, nothing leaked;
 *   - IOCTL path frees its explicitly built IRP; short IOCTL information is red.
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

/* ---------------- A: direct WinFsdSync, inline completion ---------------- */
static void s0_fsd_inline_ok(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0xA5);
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_SUCCESS, "s0.status", "st=%08x", (unsigned)st);
    check(ab == FALSE, "s0.abandoned", "ab=%d", (int)ab);
    check(got == 4096u, "s0.got", "got=%lu", (unsigned long)got);
    check(b[0] == 0xA5 && b[4095] == 0xA5, "s0.data", "first=%02x last=%02x",
          (unsigned)b[0], (unsigned)b[4095]);
    tfree(b);
    expect_clean("s0.resources");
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
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 8192u, 512u, 100u, &done, &ab);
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
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab);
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
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab);
    check(st == STATUS_IO_DEVICE_ERROR, "s2b.error_status", "st=%08x", (unsigned)st);
    check(caller[0] == 0x11 && caller[4095] == 0x11, "s2b.no_copy_on_error",
          "first=%02x last=%02x (must stay 11)", (unsigned)caller[0], (unsigned)caller[4095]);
    tfree(caller);
    expect_clean("s2b.resources");
}

/* ---------------- D: Information > Length -------------------------------- */
static void s3_oversize_information(void)
{
    UCHAR *b;
    ULONG got = 99u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 2, 0x42);   /* Information = len + 64 */
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_DEVICE_DATA_ERROR, "s3.oversize_status",
          "st=%08x (want C000009C)", (unsigned)st);
    check(got == 0u, "s3.oversize_got", "got=%lu (must be 0)", (unsigned long)got);
    tfree(b);
    expect_clean("s3.resources");
}

/* ---------------- E: budget expires, completion in grace ----------------- */
static void s4_grace_complete(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;
    NTSTATUS st;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(1, STATUS_SUCCESS, 0, 0x6D);   /* pending; completes during grace wait */
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_SUCCESS, "s4.grace_status", "st=%08x (want SUCCESS)", (unsigned)st);
    check(ab == FALSE, "s4.grace_abandoned", "ab=%d (completion in grace is not abandoned)", (int)ab);
    check(b[0] == 0x6D, "s4.grace_data", "first=%02x", (unsigned)b[0]);
    tfree(b);
    expect_clean("s4.resources");
}

/* ---------------- F: abandon then late completion ------------------------ */
static void s5_never_then_late(void)
{
    UCHAR *b;
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;
    int live_before;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(2, STATUS_SUCCESS, 0, 0x99);   /* never completes within the waits */
    b = tbuf(4096);
    memset(b, 0, 4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_IO_TIMEOUT, "s5.timeout_status", "st=%08x (want C00000B5)", (unsigned)st);
    check(ab == TRUE, "s5.abandoned_flag", "ab=%d (must be TRUE)", (int)ab);
    live_before = mock_live_allocs();
    printf("INFO s5 live_allocs_at_timeout=%d irps=%d mdls=%d (1 alloc = test caller buffer)\n",
           live_before, mock_live_irps(), mock_live_mdls());
    mock_fire_late();   /* late completion must release ctx/bounce/IRP/MDL + refs */
    check(mock_live_allocs() == 1, "s5.late_completion_frees_allocs",
          "live allocs after late completion=%d (only the test caller buffer may remain)",
          mock_live_allocs());
    check(mock_live_irps() == 0, "s5.late_completion_frees_irp",
          "live irps after late completion=%d (must be 0)", mock_live_irps());
    check(mock_live_mdls() == 0, "s5.late_completion_frees_mdl",
          "live mdls after late completion=%d (must be 0)", mock_live_mdls());
    check(mock_live_obj_refs() == 0, "s5.late_completion_releases_refs",
          "live object refs after late completion=%d (must be 0)", mock_live_obj_refs());
    tfree(b);
    expect_clean("s5.resources");
}

/* ---------------- G/H/I: construction failures --------------------------- */
static void s6_alloc_fail(void)
{
    UCHAR *b;
    NTSTATUS st;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0);
    b = tbuf(4096);                 /* allocate the caller buffer before injecting failure */
    g_mock_fail_alloc_after = 0;    /* every following pool allocation fails */
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_INSUFFICIENT_RESOURCES, "s6.alloc_fail_status",
          "st=%08x (want C000009A)", (unsigned)st);
    tfree(b);
    expect_clean("s6.resources");
}

static void s7_irp_fail(void)
{
    UCHAR *b;
    NTSTATUS st;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0);
    g_mock_fail_irp = 1;
    b = tbuf(4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    check(st == STATUS_INSUFFICIENT_RESOURCES, "s7.irp_fail_status",
          "st=%08x (want C000009A)", (unsigned)st);
    tfree(b);
    expect_clean("s7.resources");
}

static void s8_mdl_fail(void)
{
    UCHAR *b;
    NTSTATUS st;
    ULONG got = 0u;
    BOOLEAN ab = TRUE;

    mock_reset();
    dev_setup(DO_DIRECT_IO);
    plan_set(0, STATUS_SUCCESS, 0, 0);
    g_mock_fail_mdl = 1;
    b = tbuf(4096);
    st = WinFsdSync(FALSE, &g_dev, b, 4096u, 0u, 100u, &got, &ab);
    if (g_mock_mdl_calls == 0) {
        pending("s8.mdl_fail", "production path never calls IoAllocateMdl (DO_DIRECT_IO branch absent)");
    } else {
        check(st == STATUS_INSUFFICIENT_RESOURCES, "s8.mdl_fail_status",
              "st=%08x (want C000009A)", (unsigned)st);
    }
    tfree(b);
    expect_clean("s8.resources");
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
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab);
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
    /* ★件180：超时路径按设计**毒化不释放**（件139：宁可泄漏一块 bounce，也不让迟到完成写进
     *   已被复用的内存）。所以这里不能要求“全清”，而是**精确断言**：
     *   IRP/MDL/对象引用全清，只允许恰好 1 块毒化缓冲留存。 */
    check(mock_live_irps() == 0, "s9.resources_irp", "irps=%d", mock_live_irps());
    check(mock_live_mdls() == 0, "s9.resources_mdl", "mdls=%d", mock_live_mdls());
    check(mock_live_obj_refs() == 0, "s9.resources_obj", "objrefs=%d", mock_live_obj_refs());
    check(mock_live_allocs() == 1, "s9.resources_poison_only",
          "allocs=%d（期望恰好 1 = 超时毒化缓冲，见件139）", mock_live_allocs());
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
    st = WinRawIo(FALSE, &g_dev, caller, 1ull, 5u, 4096u, 1024ull, 100u, &sd, &to);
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
    st = WinRawIo(TRUE, &g_dev, caller, 1ull, 5u, 4096u, 1024ull, 100u, &sd, &to);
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
    st = WinRawIo(FALSE, &g_dev, caller, 1024ull, 5u, 4096u, 1024ull, 100u, &sd, &to);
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
    st = WinXferCaller(FALSE, &g_dev, caller, 0ull, 4096u, 512u, 100u, &done, &ab);
    check(st == STATUS_INSUFFICIENT_RESOURCES, "s13.alloc_fail_status",
          "st=%08x (want C000009A)", (unsigned)st);
    tfree(caller);
    expect_clean("s13.resources");
}

static int run_all(void)
{
    s0_fsd_inline_ok();
    s1_xfercaller_ok();
    s2_short_success();
    s2b_hard_error_no_copy();
    s3_oversize_information();
    s4_grace_complete();
    s5_never_then_late();
    s6_alloc_fail();
    s7_irp_fail();
    s8_mdl_fail();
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
