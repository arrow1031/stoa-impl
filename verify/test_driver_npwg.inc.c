/* test_driver_npwg.inc.c -- task-101 NPWG 切片用例（被 verify/selftest_driver_npwg.py 拼进宿主程序）
 *
 * 宿主程序提供：生产函数（StfsWinCapProp / StfsWinNpmeNpwgOffset / FromIdentify / BatchBytes /
 *   Identify / IdentData / Probe 的逐字切片）、诊断闸门 mock（StfsWinDiag → g_diag_*）、
 *   设备夹具（WinIoctlSyncIn：按 PropertyId 回总线描述符或 Identify 数据）。
 * 这里只放断言：每条判据一个数。 */
static int g_checks;
static int g_fails;

static void tcheck(int cond, int line, const char *expr)
{
    g_checks++;
    if (!cond) { g_fails++; printf("  FAIL line %d: %s\n", line, expr); }
}
#define TCHECK(c) tcheck((c) ? 1 : 0, __LINE__, #c)

static void put16(UCHAR *p, unsigned off, unsigned v)
{
    p[off] = (UCHAR)(v & 0xFFu);
    p[off + 1u] = (UCHAR)((v >> 8) & 0xFFu);
}

/* 夹具出厂状态：两块 Identify 全 0、总线 NVMe、LBADS=12（4096 B LBA）、控制器 VER=1.4.0。 */
static void fixture_reset(void)
{
    memset(g_id_ctrl, 0, sizeof(g_id_ctrl));
    memset(g_id_ns, 0, sizeof(g_id_ns));
    g_bus = BusTypeNvme;
    g_bus_fail = 0;
    g_ident_fail = 0;
    g_ident_calls = 0;
    g_irql = PASSIVE_LEVEL;
    g_diag_n = 0;
    g_id_ns[128] = 12u;                                          /* LBADS = 12 ⇒ LBA 4096 B */
    g_id_ctrl[80] = 0u; g_id_ctrl[81] = 4u; g_id_ctrl[82] = 1u;  /* VER = 1.4.0 */
}

static void dev_reset(STFS_WIN_DEV *d)
{
    memset(d, 0, sizeof(*d));
    d->disk_dev = g_disk_dev;
    d->target = g_target;
}

int main(void)
{
    STFS_WIN_DEV d;
    ULONG npwg = 0u, raw = 0u;

    /* ---- 判据 1：VER → 偏移（1.4+ 64；1.3 及更早 48） ---- */
    TCHECK(StfsWinNvmeNpwgOffset(0x00010400u) == 64u);
    TCHECK(StfsWinNvmeNpwgOffset(0x00010401u) == 64u);
    TCHECK(StfsWinNvmeNpwgOffset(0x00010300u) == 48u);
    TCHECK(StfsWinNvmeNpwgOffset(0x00010200u) == 48u);
    TCHECK(StfsWinNvmeNpwgOffset(0x00020000u) == 64u);

    /* ---- 判据 2：clamp(max(4 KiB, NPWG), 4 KiB, 128 KiB) ---- */
    TCHECK(StfsWinNpwgBatchBytes(0u) == 0u);          /* 没有可用值 ⇒ 0，**不是** 4096 */
    TCHECK(StfsWinNpwgBatchBytes(512u) == 4096u);
    TCHECK(StfsWinNpwgBatchBytes(4096u) == 4096u);
    TCHECK(StfsWinNpwgBatchBytes(16384u) == 16384u);
    TCHECK(StfsWinNpwgBatchBytes(65536u) == 65536u);
    TCHECK(StfsWinNpwgBatchBytes(131072u) == 131072u);
    TCHECK(StfsWinNpwgBatchBytes(1048576u) == 131072u);

    /* ---- 判据 3：解析层（NPWG 是 0 基块数） ---- */
    fixture_reset();
    put16(g_id_ns, 64u, 31u);                         /* 1.4：NPWG@64 = 31 ⇒ 32 块 × 4096 */
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0x00010400u, 0u, &npwg, &raw) == 0);
    TCHECK(npwg == 131072u);
    TCHECK(raw == 31u);
    put16(g_id_ns, 48u, 15u);                         /* 同一块缓冲，1.3 的字段在 48 */
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0x00010300u, 0u, &npwg, &raw) == 0);
    TCHECK(npwg == 65536u);
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0u, 0u, &npwg, &raw) == 2);  /* VER=0 不猜 */
    put16(g_id_ns, 64u, 0xFFFFu);                     /* 全 1 = 未初始化 */
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0x00010400u, 0u, &npwg, &raw) == 4);
    put16(g_id_ns, 64u, 31u);
    g_id_ns[128] = 0u;                                /* LBADS 非法且没有兜底 */
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0x00010400u, 0u, &npwg, &raw) == 3);
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 512u, 0x00010400u, 4096u, &npwg, &raw) == 0);
    TCHECK(npwg == 131072u);
    TCHECK(StfsWinNvmeNpwgFromIdentify(g_id_ns, 64u, 0x00010400u, 0u, &npwg, &raw) == 1);

    /* ---- 判据 4：「1.4 设备」夹具（NPWG=128 KiB） ---- */
    fixture_reset();
    dev_reset(&d);
    put16(g_id_ns, 64u, 31u);
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgRun") == 1u);
    TCHECK(diag_get(L"NpwgWhy") == 0u);
    TCHECK(diag_get(L"NpwgVer") == 0x00010400u);
    TCHECK(diag_get(L"NpwgOff") == 64u);
    TCHECK(diag_get(L"NpwgRaw") == 31u);
    TCHECK(diag_get(L"NpwgBytes") == 131072u);
    TCHECK(diag_get(L"NpwgBatch") == 131072u);
    TCHECK(d.npwg_trust == 1u && d.npwg_bytes == 131072u && d.npwg_batch == 131072u);
    TCHECK(g_ident_calls == 2);                       /* Controller + Namespace 各一次 */

    /* ---- 判据 5：「1.3 设备」夹具（偏移写死 64 必红） ---- */
    fixture_reset();
    dev_reset(&d);
    g_id_ctrl[80] = 0u; g_id_ctrl[81] = 3u; g_id_ctrl[82] = 1u;   /* VER = 1.3.0 */
    put16(g_id_ns, 48u, 15u);                         /* 16 块 × 4096 = 64 KiB */
    put16(g_id_ns, 64u, 0u);                          /* 1.3 上 64 处不是 NPWG */
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgVer") == 0x00010300u);
    TCHECK(diag_get(L"NpwgOff") == 48u);
    TCHECK(diag_get(L"NpwgRaw") == 15u);
    TCHECK(diag_get(L"NpwgBytes") == 65536u);
    TCHECK(d.npwg_trust == 1u && d.npwg_batch == 65536u);

    /* ---- 判据 6：读不到 / 不可信 ⇒ 全退回（调用方保持今天的 128 KiB） ---- */
    fixture_reset();
    dev_reset(&d);
    g_bus = BusTypeSata;
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 4u);
    TCHECK(g_ident_calls == 0);                       /* 非 NVMe：Identify 一次都不发 */
    TCHECK(d.npwg_trust == 0u && d.npwg_bytes == 0u && d.npwg_batch == 0u);
    TCHECK(diag_get(L"NpwgBatch") == 0xDEADBEEFu);    /* 缺键 ≠ 0：真的没发 */
    fixture_reset();
    dev_reset(&d);
    g_bus_fail = 1;
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 3u);
    TCHECK(d.npwg_trust == 0u);
    fixture_reset();
    dev_reset(&d);
    g_ident_fail = 1;
    put16(g_id_ns, 64u, 31u);
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 5u);
    TCHECK(d.npwg_trust == 0u && d.npwg_batch == 0u);
    fixture_reset();
    dev_reset(&d);
    g_id_ctrl[80] = 0u; g_id_ctrl[81] = 0u; g_id_ctrl[82] = 0u;   /* VER = 0 */
    put16(g_id_ns, 64u, 31u);
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 7u);
    TCHECK(d.npwg_trust == 0u && d.npwg_batch == 0u);
    fixture_reset();
    dev_reset(&d);
    put16(g_id_ns, 64u, 0xFFFFu);
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 7u);
    TCHECK(d.npwg_trust == 0u);
    fixture_reset();
    dev_reset(&d);
    g_irql = 2u;
    StfsWinNpwgProbe(&d);
    TCHECK(diag_get(L"NpwgWhy") == 1u);
    TCHECK(d.npwg_trust == 0u);

    printf("NPWG checks=%d fails=%d\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
