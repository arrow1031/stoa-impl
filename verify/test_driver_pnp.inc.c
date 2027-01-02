/* test_driver_pnp.inc.c —— dispatch/PnP/VPB 切片的场景与断言。
 * 被测代码由 selftest_driver_pnp.py 从 windows-driver/stfs_win.c 机械抽取（按函数名+花括号配平），
 * 这里只有记账桩与场景；每条断言对应一条契约。
 */
#include <stdio.h>
#include <string.h>

#define STATUS_ACCESS_DENIED_LOCAL ((NTSTATUS)0xC0000022L)

int   g_seq;
int   g_seq_drain, g_seq_forward, g_seq_free_dev, g_seq_release_refs, g_seq_delete;
int   g_calls_forward, g_calls_drain, g_calls_free_dev, g_calls_delete;
int   g_calls_fcb_free, g_last_fcb_core_alive;
int   g_calls_dispatch_impl, g_calls_fscontrol;
int   g_calls_free_pool, g_calls_ob_ref, g_calls_ob_deref;
int   g_free_pool_under_vpb_lock;
int   g_enter_critical, g_leave_critical;
int   g_lib_lock_acq, g_lib_lock_rel, g_lifecycle_acq, g_lifecycle_rel;
int   g_vpb_lock_held;
LONG  g_state_seen_in_forward;
NTSTATUS g_forward_status;
ULONG_PTR g_forward_information = 0;   /* H-36 */
int   g_forward_calls_before_drain;
/* ★B5：电源面新分支 + QUERY_REMOVE 改走 API 表 flush_ex —— 两处都要能判 */
int   g_calls_power, g_calls_mount_live, g_mock_mount_live;
int   g_calls_flush_ex, g_flush_sync_seen, g_flush_struct_size_seen, g_seq_flush;
static stfs_status_t g_flush_status = STFS_OK;
PDEVICE_OBJECT g_stfs_control_device;

#define MAX_FREED 8
static PVOID g_freed[MAX_FREED];
static int g_fails, g_checks;

#define CHECK(cond, name) do { \
    g_checks++; \
    if (cond) { printf("CHECK PASS %s\n", name); } \
    else { g_fails++; printf("CHECK FAIL %s\n", name); } \
} while (0)
#define CHECK_MSG(cond, name, ...) do { \
    g_checks++; \
    if (cond) { printf("CHECK PASS %s | ", name); printf(__VA_ARGS__); printf("\n"); } \
    else { g_fails++; printf("CHECK FAIL %s | ", name); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ---- 夹具（先声明：下面的 ExAcquire 记账要按指针区分 lifecycle / lib_lock） ---- */
static STFS_WIN_DEV g_dev_d;
static MOCK_DEVICE g_vdo, g_target, g_real;
static MOCK_VPB g_vpb, g_other_vpb;
static MOCK_IRP g_irp;
static MOCK_IO_STACK_LOCATION g_sp;
static MOCK_FILE_OBJECT g_fo;

/* ---- 被调函数桩 ---- */
void StfsWinDiag(PCWSTR name, ULONG value) { (void)name; (void)value; }
void StfsWinDiagFlush(PCWSTR name, ULONG value) { (void)name; (void)value; }
void StfsWinUmDone(PIRP Irp, NTSTATUS st) { (void)Irp; (void)st; }
void StfsWinFreeDev(STFS_WIN_DEV *d) { (void)d; g_calls_free_dev++; g_seq_free_dev = ++g_seq; }
void StfsWinFcbFree(STFS_WIN_DEV *d, PFILE_OBJECT fo, BOOLEAN core_alive)
{ (void)d; (void)fo; g_calls_fcb_free++; g_last_fcb_core_alive = core_alive ? 1 : 0; }
NTSTATUS StfsWinDispatchImpl(PDEVICE_OBJECT Dev, PIRP Irp, UCHAR major)
{ (void)Dev; (void)Irp; (void)major; g_calls_dispatch_impl++; return STATUS_SUCCESS; }
NTSTATUS StfsWinFsControl(PDEVICE_OBJECT Dev, PIRP Irp)
{ (void)Dev; (void)Irp; g_calls_fscontrol++; return STATUS_SUCCESS; }
NTSTATUS StfsWinStatus(stfs_status_t rc) { return rc == STFS_OK ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL; }
NTSTATUS stfs_meta_volume_flush(stfs_handle_t vol, uint32_t sync, stfs_st_flush_result_t *out)
{ (void)vol; (void)sync; if (out != NULL) { out->struct_size = 0; } return STFS_OK; }

/* ★B5：切片调用、定义在切片区间之外的两个生产函数（语义由这里给，记账给判据用）。 */
NTSTATUS StfsWinPower(PDEVICE_OBJECT Dev, PIRP Irp)
{ (void)Dev; (void)Irp; g_calls_power++; return STATUS_SUCCESS; }
void StfsWinMountLiveSet(LONG live) { g_calls_mount_live++; g_mock_mount_live = (int)live; }

/* 公开 API 表的最小镜像：只放切片引用到的 flush_ex。返回值由 g_flush_status 控制，
 * 这样"flush 失败 ⇒ QUERY 失败且解冻"这条契约也能真跑。 */
static stfs_status_t mock_flush_ex(stfs_handle_t vol, uint32_t sync, stfs_flush_result_t *out)
{
    (void)vol;
    g_calls_flush_ex++;
    g_flush_sync_seen = (int)sync;
    g_flush_struct_size_seen = (out != NULL) ? (int)out->struct_size : -1;
    g_seq_flush = ++g_seq;
    if (out != NULL) { out->device_barrier = 1u; }
    return g_flush_status;
}
/* ★2026-12-14：stfs_api_v1_t 现在是 fs-api-design/stfs.h 的**真结构**（首成员是
 * struct_size，不是 flush_ex）⇒ 位置初始化失效，改指定初始化。本切片只测 flush_ex，
 * 其余成员保持 NULL（生产代码也只调这一个）。 */
static stfs_api_v1_t g_mock_api = { .flush_ex = mock_flush_ex };

NTSTATUS IoAcquireRemoveLock(PIO_REMOVE_LOCK Lock, PVOID Tag)
{ (void)Tag; if (Lock->delete_pending) { return STATUS_DELETE_PENDING; } Lock->depth++; return STATUS_SUCCESS; }
void IoReleaseRemoveLock(PIO_REMOVE_LOCK Lock, PVOID Tag)
{ (void)Tag; if (Lock->depth > 0) { Lock->depth--; } }
void IoReleaseRemoveLockAndWait(PIO_REMOVE_LOCK Lock, PVOID Tag)
{ (void)Tag; Lock->waited++; g_calls_drain++; g_seq_drain = ++g_seq; Lock->depth = 0; Lock->delete_pending = 1; }

ERESOURCE *ExAcquireResourceSharedLite(PERESOURCE r, BOOLEAN wait)
{ (void)wait; r->depth++; r->exclusive = 0;
  if (r == &g_dev_d.lifecycle_lock) { g_lifecycle_acq++; } else { g_lib_lock_acq++; } return r; }
ERESOURCE *ExAcquireResourceExclusiveLite(PERESOURCE r, BOOLEAN wait)
{ (void)wait; r->depth++; r->exclusive = 1;
  if (r == &g_dev_d.lifecycle_lock) { g_lifecycle_acq++; } else { g_lib_lock_acq++; } return r; }
void ExReleaseResourceLite(PERESOURCE r)
{ if (r->depth > 0) { r->depth--; }
  if (r == &g_dev_d.lifecycle_lock) { g_lifecycle_rel++; } else { g_lib_lock_rel++; } }
void ExDeleteResourceLite(PERESOURCE r) { r->deleted++; }

void ExFreePool(PVOID p)
{
    int i;
    g_calls_free_pool++;
    if (g_vpb_lock_held > 0) { g_free_pool_under_vpb_lock = 1; }
    for (i = 0; i < MAX_FREED; i++) { if (g_freed[i] == NULL) { g_freed[i] = p; break; } }
}
void ObReferenceObject(PVOID o) { (void)o; g_calls_ob_ref++; }
void ObDereferenceObject(PVOID o) { (void)o; g_calls_ob_deref++; }
void IoDeleteDevice(PDEVICE_OBJECT Dev) { Dev->deleted = 1; g_calls_delete++; g_seq_delete = ++g_seq; }

NTSTATUS IoCallDriver(PDEVICE_OBJECT Target, PIRP Irp)
{
    (void)Target;
    g_calls_forward++; g_seq_forward = ++g_seq;
    g_forward_calls_before_drain = g_calls_drain;
    g_state_seen_in_forward = g_dev_d.pnp_state;
    Irp->IoStatus.Status = g_forward_status;
    Irp->IoStatus.Information = g_forward_information;
    return g_forward_status;
}

static void mock_reset(void)
{
    int i;
    memset(&g_dev_d, 0, sizeof(g_dev_d));
    memset(&g_vdo, 0, sizeof(g_vdo));
    memset(&g_target, 0, sizeof(g_target));
    memset(&g_real, 0, sizeof(g_real));
    memset(&g_vpb, 0, sizeof(g_vpb));
    memset(&g_other_vpb, 0, sizeof(g_other_vpb));
    memset(&g_irp, 0, sizeof(g_irp));
    memset(&g_sp, 0, sizeof(g_sp));
    memset(&g_fo, 0, sizeof(g_fo));
    g_seq = 0;
    g_seq_drain = g_seq_forward = g_seq_free_dev = g_seq_release_refs = g_seq_delete = 0;
    g_calls_forward = g_calls_drain = g_calls_free_dev = g_calls_delete = 0;
    g_calls_fcb_free = g_last_fcb_core_alive = 0;
    g_calls_dispatch_impl = g_calls_fscontrol = 0;
    g_calls_free_pool = g_calls_ob_ref = g_calls_ob_deref = 0;
    g_free_pool_under_vpb_lock = 0;
    g_enter_critical = g_leave_critical = 0;
    g_lib_lock_acq = g_lib_lock_rel = g_lifecycle_acq = g_lifecycle_rel = 0;
    g_vpb_lock_held = 0;
    g_state_seen_in_forward = -1;
    g_forward_status = STATUS_SUCCESS;
    g_forward_information = 0;
    g_calls_complete = 0;
    g_forward_calls_before_drain = -1;
    g_calls_power = g_calls_mount_live = g_mock_mount_live = 0;
    g_calls_flush_ex = g_flush_sync_seen = g_flush_struct_size_seen = g_seq_flush = 0;
    g_flush_status = STFS_OK;
    for (i = 0; i < MAX_FREED; i++) { g_freed[i] = NULL; }

    g_vdo.DeviceExtension = &g_dev_d;
    g_dev_d.api = &g_mock_api;    /* B5：生产 d->api 取自挂载首步的取表，测试给最小表 */
    g_dev_d.target = &g_target;
    g_dev_d.real_device = &g_real;
    g_dev_d.vpb = &g_vpb;
    g_dev_d.target_referenced = TRUE;
    g_vpb.RealDevice = &g_real;
    g_vpb.DeviceObject = &g_vdo;
    g_vpb.Flags = VPB_MOUNTED;
    g_vpb.ReferenceCount = 1;      /* 本层持的那一份 lifetime 引用 */
    g_real.Vpb = &g_vpb;           /* 设备仍持有这块 VPB（未脱手） */
    IoInitializeRemoveLock(&g_dev_d.remove_lock, 0, 0, 0);
    ExInitializeResourceLite(&g_dev_d.lifecycle_lock);
    ExInitializeResourceLite(&g_dev_d.lib_lock);
    g_dev_d.lifecycle_ready = TRUE;

    g_irp.Tail.Overlay.CurrentStackLocation = &g_sp;
    g_sp.FileObject = &g_fo;
}

static NTSTATUS do_dispatch(UCHAR major, UCHAR minor, NTSTATUS *out_st)
{
    NTSTATUS st;
    g_irp.IoStatus.Status = 0x7fffffffL;
    g_irp.IoStatus.Information = 0;
    g_sp.MajorFunction = major;
    g_sp.MinorFunction = minor;
    st = StfsWinDispatch(&g_vdo, &g_irp);
    if (out_st != NULL) { *out_st = st; }
    return st;
}

int mock_pnp_run(void)
{
    NTSTATUS st;

    /* ===== S1：QUERY 遇到 live FCB 必须拒 ===== */
    mock_reset();
    g_dev_d.file_objects = 1;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_DEVICE_BUSY, "S1 query 拒 live FCB", "st=%lx", (unsigned long)st);
    CHECK(g_dev_d.pnp_state == 0, "S1 拒绝后 state 回到 0（不能留在冻结态）");
    CHECK(g_calls_forward == 0, "S1 拒绝时不得向 target 转发");
    CHECK(g_dev_d.remove_lock.depth == 0, "S1 remove lock 已配对释放");
    CHECK(g_calls_free_dev == 0 && g_calls_dispatch_impl == 0, "S1 拒绝路径不碰 core");

    /* ===== S1b（新契约）：QUERY_REMOVE **不写盘**，直接转发 ===== */
    /* 旧断言对应 0x3B 崩溃路径（件154 已废弃）：那时 QUERY 里调 d->api->flush_ex，
     * 一次 Set-Disk -IsOffline 就崩在 stfs!WinFsdSync2 → FLTMGR → fileinfo（4 次复现）。
     * 保留这些断言（而不是删掉）是为了挡住有人把 flush 加回来。 */
    mock_reset();
    g_dev_d.journal.bound = 4096u;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_SUCCESS, "S1b query 带 journal 时直接成功（不再 flush）", "st=%lx", (unsigned long)st);
    CHECK(g_calls_flush_ex == 0, "S1b 移除序列零写盘：不得调用 d->api->flush_ex");
    CHECK(g_calls_forward == 1, "S1b 新契约：不做 flush 也要转发");
    CHECK(g_dev_d.pnp_state == 1, "S1b 转发前冻结 state=1（与 S2 一致）");

    /* S1b2：即便 mock 把 flush 状态设成失败，也不该有任何 flush 发生 ⇒ 语义不变 */
    mock_reset();
    g_dev_d.journal.bound = 4096u;
    g_flush_status = -1;                     /* 若有人把 flush 加回来，这里会暴露 */
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_SUCCESS, "S1b2 无 flush ⇒ 不受 flush 状态影响", "st=%lx", (unsigned long)st);
    CHECK(g_calls_flush_ex == 0, "S1b2 仍然零 flush 调用");
    CHECK(g_calls_forward == 1, "S1b2 仍然转发");

    /* ===== S2：QUERY 成功 → CANCEL 无条件恢复（即使下层失败）===== */
    mock_reset();
    g_forward_status = STATUS_SUCCESS;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_SUCCESS, "S2 query 成功", "st=%lx", (unsigned long)st);
    CHECK(g_calls_forward == 1, "S2 query 成功必须转发");
    CHECK(g_state_seen_in_forward == 1, "S2 转发时 state==1（冻结生效后才转发）");
    CHECK(g_dev_d.pnp_state == 1, "S2 query 成功后保持冻结（等 cancel/remove）");
    CHECK(g_dev_d.remove_lock.depth == 0, "S2 query 路径 remove lock 已释放");

    g_forward_status = STATUS_ACCESS_DENIED_LOCAL;
    do_dispatch(IRP_MJ_PNP, IRP_MN_CANCEL_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_ACCESS_DENIED_LOCAL, "S2 cancel 如实上抛下层状态", "st=%lx", (unsigned long)st);
    CHECK(g_state_seen_in_forward == 0, "S2 cancel 在转发之前解冻（下层看到 state==0）");
    CHECK(g_dev_d.pnp_state == 0, "S2 cancel 即使下层失败也必须回 0（不许把卷冻死）");

    /* ===== S3：SURPRISE 拒 I/O；CLOSE 只走私有路径 ===== */
    mock_reset();
    do_dispatch(IRP_MJ_PNP, IRP_MN_SURPRISE_REMOVAL, &st);
    CHECK(g_dev_d.pnp_state == 2, "S3 surprise 置 state==2");
    CHECK(g_calls_forward == 1, "S3 surprise 必须转发给 target");

    do_dispatch(IRP_MJ_READ, 0, &st);
    CHECK_MSG(st == STATUS_VOLUME_DISMOUNTED, "S3 surprise 后普通 I/O 立即拒", "st=%lx", (unsigned long)st);
    CHECK(g_calls_dispatch_impl == 0, "S3 被拒的 I/O 不进 core dispatch");
    CHECK(g_calls_fcb_free == 0, "S3 非 CLOSE 不释放 FCB");

    do_dispatch(IRP_MJ_CLOSE, 0, &st);
    CHECK(st == STATUS_SUCCESS && g_calls_fcb_free == 1 && g_last_fcb_core_alive == 0,
          "S3 late CLOSE 走私有 FCB（core_alive=FALSE）");
    do_dispatch(IRP_MJ_CLEANUP, 0, &st);
    CHECK(st == STATUS_SUCCESS && g_calls_fcb_free == 1, "S3 late CLEANUP 成功且不再动 FCB");

    /* ===== S4：REMOVE 先排空再转发，然后 free → 放引用 → 删设备 ===== */
    mock_reset();
    do_dispatch(IRP_MJ_PNP, IRP_MN_REMOVE_DEVICE, &st);
    CHECK(st == STATUS_SUCCESS, "S4 remove 成功");
    CHECK(g_calls_drain == 1, "S4 必须 IoReleaseRemoveLockAndWait 排空一次");
    CHECK(g_seq_drain > 0 && g_seq_forward > 0 && g_seq_drain < g_seq_forward,
          "S4 顺序：排空先于转发");
    CHECK(g_calls_forward == 1, "S4 转发一次");
    CHECK(g_seq_free_dev > g_seq_forward, "S4 顺序：转发返回后才 FreeDev");
    CHECK(g_seq_delete > g_seq_free_dev, "S4 顺序：最后才 IoDeleteDevice");
    CHECK(g_dev_d.pnp_state == 3, "S4 state==3（已移除）");
    CHECK(g_dev_d.remove_lock.delete_pending == 1, "S4 remove lock 进入 delete_pending");
    CHECK(g_calls_fcb_free == 0 && g_calls_dispatch_impl == 0, "S4 remove 路径不碰普通 dispatch");

    /* ===== S5：VPB 引用协议 ===== */
    mock_reset();
    g_dev_d.target_referenced = FALSE;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_calls_free_pool == 0, "S5a real 仍引用 => 不 free（避免悬垂/双击）");
    CHECK((g_vpb.Flags & VPB_MOUNTED) == 0, "S5a VPB_MOUNTED 已清");
    CHECK(g_vpb.DeviceObject == NULL, "S5a DeviceObject 已清（自己那块）");
    CHECK(g_vpb.ReferenceCount == 0, "S5a 计数 1->0");
    CHECK(g_dev_d.vpb == NULL && g_dev_d.real_device == NULL, "S5a 本地指针已摘");
    CHECK(g_calls_ob_deref == 1, "S5a real 对象引用释放一次");

    mock_reset();
    g_dev_d.target_referenced = FALSE;
    g_real.Vpb = &g_other_vpb;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    /* ★2026-11-20（判据层改动，依据：件 23 裁决）：
     *   旧断言是「脱手且零引用 ⇒ 恰好 free 这一块」——它断言的行为**已被裁决否决**。
     *   裁决依据（件 23 根因；由崩溃转储与机器码两侧互相印证得出，不含任何外部实现来源）：
     *     · VPB 不是本层分配的（来自 sp->Parameters.MountVolume.Vpb / I/O 管理器的真实 VPB）；
     *     · 我们按与 nt 的 IopDereferenceVpbAndFree **一字不差**的判据抢先 ExFreePool(vpb)，
     *       nt 之后按同一判据再释放一次 ⇒ 同一块 VPB 二次释放
     *       （历史 !analyze：0x13A/Arg1=0x11、FREED_POOL_TAG=Vpb_、PROCESS_NAME=vds.exe）；
     *     · 开 verifier 时 Special Pool 当场抓 ⇒ 0xC4；不开时只损坏池 ⇒ 之后 0x7F/0x8。
     *   ⇒ 新契约：**零引用 ⇒ 只归还引用，绝不 free**（VPB 的释放归 I/O 管理器）。
     *   注意：这不是「为了变绿而放宽」——旧断言要求的 free 正是缺陷本身；新断言要求的是**不 free**，
     *   并且要证明「确实走到了这条分支」（见下一条 VpbNotFreed 证据路径）。 */
    CHECK(g_calls_free_pool == 0, "S5b 零引用 => 只归还引用、不 free（VPB 非本层分配，件 23 裁决）");
    CHECK(g_vpb.ReferenceCount == 0, "S5b 计数归零");

    mock_reset();
    g_dev_d.target_referenced = FALSE;
    g_real.Vpb = &g_other_vpb;
    g_vpb.Flags |= VPB_PERSISTENT;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_calls_free_pool == 0, "S5c PERSISTENT => 不 free");

    mock_reset();
    g_dev_d.target_referenced = FALSE;
    g_vpb.DeviceObject = &g_target;
    g_vpb.Flags = VPB_MOUNTED;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_vpb.DeviceObject == &g_target && (g_vpb.Flags & VPB_MOUNTED) != 0,
          "S5d 别人的 VPB 字段一个都不改");

    mock_reset();
    g_dev_d.target_referenced = FALSE;
    g_vpb.ReferenceCount = 0;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_vpb.ReferenceCount == 0, "S5e 计数 0 时不下溢");
    CHECK(g_calls_free_pool == 0, "S5e 计数 0 时也不释放");

    mock_reset();
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    {
        int deref_after_first = g_calls_ob_deref;
        int free_after_first = g_calls_free_pool;
        StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
        CHECK(g_calls_ob_deref == deref_after_first && g_calls_free_pool == free_after_first,
              "S5f 二次调用幂等（不重复 deref/free）");
    }

    /* ===== S6：REMOVE 之后（remove lock 已 delete_pending）的 late CLOSE ===== */
    mock_reset();
    do_dispatch(IRP_MJ_PNP, IRP_MN_REMOVE_DEVICE, &st);
    {
        int lib_acq = g_lib_lock_acq, free_dev = g_calls_free_dev;
        do_dispatch(IRP_MJ_CLOSE, 0, &st);
        CHECK(st == STATUS_SUCCESS && g_last_fcb_core_alive == 0, "S6 late CLOSE 仍成功且只碰私有 FCB");
        CHECK(g_lib_lock_acq == lib_acq && g_calls_free_dev == free_dev, "S6 late CLOSE 不取 lib_lock、不碰 core");
        do_dispatch(IRP_MJ_READ, 0, &st);
        CHECK_MSG(st == STATUS_VOLUME_DISMOUNTED, "S6 已移除后普通 I/O 仍被拒", "st=%lx", (unsigned long)st);
    }

    /* ===== S7：target 引用配对与失败回滚 ===== */
    mock_reset();
    g_dev_d.target_referenced = FALSE;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_calls_ob_deref == 1, "S7 未引用 target 时只释放 real 的引用");
    CHECK(g_dev_d.target == &g_target, "S7 未引用 target 时不得清 target（回滚路径安全）");

    mock_reset();
    g_dev_d.target_referenced = TRUE;
    StfsWinReleaseVolumeRefs(&g_dev_d, &g_vdo);
    CHECK(g_calls_ob_deref == 2, "S7 target+real 各释放一次（净 +1/-1）");
    CHECK(g_dev_d.target == NULL && g_dev_d.target_referenced == 0, "S7 target 指针/标志一并清");

    /* ===== S8：IRP_MJ_POWER 在取生命周期锁之前分派（D-34）===== */
    mock_reset();
    g_dev_d.pnp_state = 1;                   /* 冻结/拆除中：电源 IRP 也必须下转 */
    do_dispatch(IRP_MJ_POWER, 0, &st);
    CHECK_MSG(st == STATUS_SUCCESS, "S8 power 走 StfsWinPower", "st=%lx", (unsigned long)st);
    CHECK(g_calls_power == 1, "S8 电源 IRP 必须交给 StfsWinPower");
    CHECK(g_lifecycle_acq == 0, "S8 电源 IRP 不得取生命周期锁（DISPATCH_LEVEL 上会 bugcheck）");
    CHECK(g_dev_d.remove_lock.depth == 0 && g_calls_forward == 0,
          "S8 电源 IRP 不进 remove lock、不冒充 PnP 转发");

    /* ===== S9：H-36 PnP Information 保留 / null-target 单完成 / QDR fail-closed ===== */
    mock_reset();
    g_forward_information = (ULONG_PTR)0x12345000u;
    g_sp.Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_DEVICE_RELATIONS, &st);
    CHECK_MSG(st == STATUS_SUCCESS, "S9a QDR 转发成功", "st=%lx", (unsigned long)st);
    CHECK(g_calls_forward == 1, "S9a QDR 转发一次");
    CHECK_MSG(g_irp.IoStatus.Information == (ULONG_PTR)0x12345000u,
              "S9a lower 的 IoStatus.Information 必须保留（DEVICE_RELATIONS 指针）",
              "info=%llx", (unsigned long long)g_irp.IoStatus.Information);
    CHECK(g_calls_complete == 1, "S9a 完成恰好一次（无双完成）");
    CHECK(g_dev_d.remove_lock.depth == 0, "S9a remove lock 配对释放");

    mock_reset();
    g_dev_d.target = NULL;
    g_sp.Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
    g_irp.IoStatus.Information = (ULONG_PTR)0xCAFEu;   /* H-34 P2④：旧残余值必须被清 0 */
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_DEVICE_RELATIONS, &st);
    CHECK_MSG(st == STATUS_DEVICE_NOT_READY, "S9b target 为空时 QDR 如实失败（绝不 SUCCESS+0）",
              "st=%lx", (unsigned long)st);
    CHECK(g_calls_forward == 0, "S9b target 为空不转发");
    CHECK(g_calls_complete == 1, "S9b target 为空也只完成一次（旧代码会双完成）");
    CHECK(g_irp.IoStatus.Information == 0, "S9b target 为空时 Information=0（失败状态）");

    mock_reset();
    g_forward_status = STATUS_SUCCESS;
    g_forward_information = 0;
    g_sp.Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_DEVICE_RELATIONS, &st);
    CHECK_MSG(st == STATUS_INVALID_DEVICE_REQUEST,
              "S9c lower 对 TargetDeviceRelation 回 SUCCESS+0 ⇒ 本层 fail-closed（绝不交给 MountMgr）",
              "st=%lx", (unsigned long)st);
    CHECK(g_calls_complete == 1, "S9c fail-closed 路径完成恰好一次");

    mock_reset();
    g_forward_information = (ULONG_PTR)0x56780u;
    g_sp.Parameters.QueryDeviceRelations.Type = BusRelations;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_DEVICE_RELATIONS, &st);
    CHECK(st == STATUS_SUCCESS && g_irp.IoStatus.Information == (ULONG_PTR)0x56780u,
          "S9d 其它关系类型转发时同样保留 lower Information");

    mock_reset();
    g_dev_d.target = NULL;
    g_sp.Parameters.QueryDeviceRelations.Type = TargetDeviceRelation;
    g_irp.IoStatus.Information = (ULONG_PTR)0xBEEFu;   /* H-34 P2④：REMOVE 空 target 也清 Information */
    do_dispatch(IRP_MJ_PNP, IRP_MN_REMOVE_DEVICE, &st);
    CHECK_MSG(st == STATUS_DEVICE_NOT_READY, "S9e REMOVE 空 target 如实失败", "st=%lx", (unsigned long)st);
    CHECK(g_calls_complete == 1, "S9e REMOVE 空 target 只完成一次（旧代码 PnpForward+调用方双完成）");
    CHECK(g_irp.IoStatus.Information == 0, "S9e REMOVE 空 target Information=0");

    mock_reset();
    g_forward_status = STATUS_ACCESS_DENIED_LOCAL;
    g_forward_information = (ULONG_PTR)0xDEADBEEFu;    /* H-34 P2④：lower 失败携带的非零值必须清 0 */
    g_sp.Parameters.QueryDeviceRelations.Type = BusRelations;
    do_dispatch(IRP_MJ_PNP, IRP_MN_QUERY_DEVICE_RELATIONS, &st);
    CHECK_MSG(st == STATUS_ACCESS_DENIED_LOCAL, "S9f lower 失败状态如实上浮",
              "st=%lx", (unsigned long)st);
    CHECK(g_calls_complete == 1, "S9f lower 失败也完成一次");
    CHECK(g_irp.IoStatus.Information == 0, "S9f lower 失败时 Information 必须清 0");

    printf("SUMMARY fails=%d\n", g_fails);
    printf("RESULT: %s checks=%d failed=%d\n", g_fails == 0 ? "PASS" : "FAIL", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
