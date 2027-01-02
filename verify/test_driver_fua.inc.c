/* test_driver_fua.inc.c -- task-203 FUA channel (route A) regression.
 * Production code under test is sliced mechanically from stfs_win.c:
 *   StfsWinFuaBusOk / StfsWinIsCommitLba / StfsWinFuaGate / WinFsdSync2
 * plus the mock_win_driver_io.h IRP recorder (MOCK_IRP_REC.flag_write_through). */
#include <stdarg.h>
static int g_checks;
static int g_fails;
static void tcheck(int c, const char *tag, const char *fmt, ...)
{
    va_list ap; char detail[256];
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    printf("CHECK %s %s | %s\n", c ? "PASS" : "FAIL", tag, detail);
    g_checks++;
    if (!c) { g_fails++; }
}
static DEVICE_OBJECT g_dev;
static void dev_setup(void)
{
    memset(&g_dev, 0, sizeof(g_dev));
    g_dev.Type = FILE_DEVICE_DISK;
    g_dev.Flags = 0;
    g_dev.StackSize = 4;
    g_dev.AlignmentRequirement = 0;
    g_dev.SectorSize = 512;
}
static void plan_set(void)
{
    memset(&g_mock_plan, 0, sizeof(g_mock_plan));
    g_mock_plan.mode = 0;
    g_mock_plan.status = STATUS_SUCCESS;
    g_mock_plan.info_kind = 0;
    g_mock_plan.fill = 0x3C;
}
static int last_wt(void)
{
    if (g_mock_irp_n <= 0) { return -1; }
    return g_mock_irps[g_mock_irp_n - 1].flag_write_through;
}
int main(void)
{
    STFS_WIN_DEV d;
    UCHAR buf[512];
    ULONG got = 0u;
    BOOLEAN ab = FALSE;
    NTSTATUS st;

    memset(&d, 0, sizeof(d));
    d.ledger_sec_lba = 131072ull;
    d.fua_commit = 1; d.fua_cap_ok = 1; d.fua_bus_type = 17;
    tcheck(StfsWinIsCommitLba(&d, 65536ull, 1u) == TRUE, "iscommit.primary", "65536/1");
    tcheck(StfsWinIsCommitLba(&d, 131072ull, 1u) == TRUE, "iscommit.secondary", "ledger_sec_lba");
    tcheck(StfsWinIsCommitLba(&d, 70000ull, 1u) == FALSE, "iscommit.other", "70000");
    tcheck(StfsWinIsCommitLba(&d, 65536ull, 2u) == FALSE, "iscommit.count2", "count!=1");
    tcheck(StfsWinIsCommitLba(&d, 32768ull, 256u) == FALSE, "iscommit.databatch", "count=256");
    d.ledger_sec_lba = 0ull;
    tcheck(StfsWinIsCommitLba(&d, 131072ull, 1u) == FALSE, "iscommit.nodefaultsec", "no secondary");
    d.ledger_sec_lba = 131072ull;

    tcheck(StfsWinFuaGate(&d) == TRUE, "gate.nvme", "commit=1 cap=1 bus=17");
    d.fua_commit = 0; tcheck(StfsWinFuaGate(&d) == FALSE, "gate.off", "FuaCommit=0"); d.fua_commit = 1;
    d.fua_cap_ok = 0; tcheck(StfsWinFuaGate(&d) == FALSE, "gate.nocap", "cap=0"); d.fua_cap_ok = 1;
    d.fua_bus_type = 14; tcheck(StfsWinFuaGate(&d) == FALSE, "gate.virtio", "bus=14");
    d.fua_bus_type = 15; tcheck(StfsWinFuaGate(&d) == FALSE, "gate.filebacked", "bus=15");
    d.fua_bus_type = 0; tcheck(StfsWinFuaGate(&d) == FALSE, "gate.unknown", "bus=0");
    d.fua_bus_type = 3; tcheck(StfsWinFuaGate(&d) == TRUE, "gate.ata", "bus=3");
    d.fua_bus_type = 11; tcheck(StfsWinFuaGate(&d) == TRUE, "gate.sata", "bus=11");
    d.fua_bus_type = 17;

    memset(buf, 0x11, sizeof(buf));
    mock_reset(); dev_setup(); plan_set();
    g_fua_wr_n = 0; g_fua_skip_n = 0; g_fua_wr_lba = 0;
    st = WinFsdSync2(TRUE, &g_dev, buf, 512u, 65536ull * 512ull, 100u, &got, &ab, TRUE);
    tcheck(st == STATUS_SUCCESS, "irp.commit.st", "st=%08x", (unsigned)st);
    tcheck(last_wt() == 1, "irp.commit.fua", "SL_WRITE_THROUGH=%d raw=%d", last_wt(), g_mock_irps[g_mock_irp_n-1].flag_raw);
    tcheck(g_fua_wr_n == 1, "counter.wrn", "FuaWrN=%d", (int)g_fua_wr_n);
    tcheck((uint64_t)g_fua_wr_lba == 65536ull, "counter.lba", "FuaWrLba=%llu", (unsigned long long)g_fua_wr_lba);

    mock_reset(); dev_setup(); plan_set();
    st = WinFsdSync2(TRUE, &g_dev, buf, 512u, 65536ull * 512ull, 100u, &got, &ab, FALSE);
    tcheck(st == STATUS_SUCCESS && last_wt() == 0, "irp.default.off", "durable=0 ⇒ Flags bit clear (raw=%d)", g_mock_irps[g_mock_irp_n-1].flag_raw);
    tcheck(g_fua_wr_n == 1, "counter.nochange", "FuaWrN=%d", (int)g_fua_wr_n);

    mock_reset(); dev_setup(); plan_set();
    st = WinFsdSync2(FALSE, &g_dev, buf, 512u, 65536ull * 512ull, 100u, &got, &ab, TRUE);
    tcheck(st == STATUS_SUCCESS && last_wt() == 0, "irp.read.never", "read durable=1 ⇒ Flags clear");

    mock_reset(); dev_setup(); plan_set();
    st = WinFsdSync2(TRUE, &g_dev, buf, 512u, 131072ull * 512ull, 100u, &got, &ab, TRUE);
    tcheck(st == STATUS_SUCCESS && last_wt() == 1, "irp.secondary.fua", "secondary 131072 durable");
    tcheck((uint64_t)g_fua_wr_lba == 131072ull, "counter.lba2", "FuaWrLba=%llu", (unsigned long long)g_fua_wr_lba);

    mock_reset(); dev_setup(); plan_set();
    st = WinFsdSync2(TRUE, &g_dev, buf, 512u, 70000ull * 512ull, 100u, &got, &ab, FALSE);
    tcheck(st == STATUS_SUCCESS && last_wt() == 0, "irp.data.never", "data lba durable=0 ⇒ Flags clear");

    printf("FUA RESULT checks=%d fails=%d\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
