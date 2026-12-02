/* ============================================================================
 * 水泥 · 最小测试驱动（上真机用）
 * ----------------------------------------------------------------------------
 * 这是「用水泥的最小 FSD」：它不实现任何真实文件系统，只证明**水泥的机制**在真机上成立。
 *
 * 它做什么：
 *   DriverEntry  → 建控制设备 → IoRegisterFileSystem → mtn_win_start（点火+三问+验卷）
 *   DriverUnload → mtn_win_stop → 删设备
 *   7 个回调     → 全部基于内存里的一个假卷（不碰真介质）
 *
 * 判据（真机上要看的东西）：
 *   ① 能起机、不崩（点火线程 + 三个通知注册的运行时安全性）
 *   ② StFSDiag 类计数器：callbacks_n / ignites / mount_ok_n
 *   ③ MountMgr 来问三问（说明接口发布链通了）
 *   ④ sc stop 后残留为 0
 * ============================================================================ */
#include "mtn_fs_ops.h"

#include <ntddk.h>
#include <wdm.h>
#include <mountdev.h>

/* 水泥的平台层入口（mtn_win.c 提供） */
NTSTATUS mtn_win_start(PDRIVER_OBJECT drv);
VOID     mtn_win_stop(VOID);
VOID     mtn_win_counters(uint32_t *callbacks, uint32_t *ignites, uint32_t *links);
uint32_t mtn_win_stop_timeouts(void);
VOID     mtn_win_ignite_detail(uint32_t *ok_n, uint32_t *rc);
VOID     mtn_win_set_tick_hook(VOID (*fn)(VOID));
NTSTATUS mtn_win_dispatch_fsctrl(PDEVICE_OBJECT dev, PIRP Irp);
NTSTATUS mtn_win_create_fs_device(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                  ULONG devtype, PDEVICE_OBJECT *out);
NTSTATUS mtn_win_register_fs(PDEVICE_OBJECT dev);
VOID     mtn_win_unregister_fs(PDEVICE_OBJECT dev);
void     mtn_win_unmount_all(void);   /* 多卷：卸载驱动时把所有活卷卸干净 */
uint32_t mtn_win_volume_count(void);
NTSTATUS mtn_prov_init(PDRIVER_OBJECT drv, PUNICODE_STRING regpath);
VOID     mtn_prov_stop(VOID);
NTSTATUS mtn_prov_dispatch(PDEVICE_OBJECT dev, PIRP Irp);
NTSTATUS mtn_prov_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo);
VOID     mtn_prov_set_driver(PDRIVER_OBJECT drv);
BOOLEAN  mtn_prov_owns(PDEVICE_OBJECT dev);
VOID     mtn_prov_tick(VOID);
VOID     mtn_prov_diag_get(PVOID out, ULONG bytes);
VOID     mtn_prov_set_stage(ULONG stage);
VOID     mtn_prov_set_pnp_mask(ULONG mask);
NTSTATUS mtn_win_attach_volume_by_name(PCUNICODE_STRING name, void **out_ctx);
NTSTATUS mtn_win_detach_volume(void *ctx);
void     mtn_win_mount_stats(uint32_t *mount_vol, uint32_t *probe, uint32_t *probe_ok, uint32_t *mount_ok);

/* 控制设备 IOCTL（只读计数）—— 修掉「匿名控制设备」这个已知缺口 */
#define MTN_IOCTL_GET_COUNTERS CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* 主动接入（2026-11-13）：按设备名接一个卷 / 按 ctx 卸一个卷。
 * 入参都是「WCHAR 名（不含 NUL）+ 长度由 Information 推」，出参是 NTSTATUS 与 ctx。 */
#define MTN_IOCTL_ATTACH       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define MTN_IOCTL_DETACH       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Provider 观测面（第 ④ 块地基）：stage / 上报 rc / child 数 / 接口 rc / MountMgr 三问。
 * 单独一个 IOCTL 而不塞进 MTN_IOCTL_GET_COUNTERS：那个结构体的偏移已被外部脚本依赖，
 * 加字段会把老脚本读成垃圾。 */
#define MTN_IOCTL_GET_PROV     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* 运行期切档（入参 ULONG stage 1..4）：sc stop 在我们这套服务上回 1052（服务不可停），
 * 所以二分的每一级不能在"重载驱动"上做，只能在 g_stage 上做。 */
#define MTN_IOCTL_SET_STAGE    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* 入参 ULONG bitmask：PnP 查询链按位二分（BSOD 现场读不到 diag，只能靠它）。 */
#define MTN_IOCTL_SET_PNPMASK  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct mtn_counters_out {
    uint32_t magic;        /* 'MTNC' = 0x434E544D */
    uint32_t callbacks;    /* 三个通知的回调总次数（到达次数） */
    uint32_t ignites;      /* 点火次数（线程真的去 open 过几次） */
    uint32_t links;        /* MountMgr 回报「链接已建」次数 */
    uint32_t ignite_ok_n;  /* 点火成功次数 */
    uint32_t ignite_rc;    /* 最近一次点火的 NTSTATUS */
    uint32_t fsc_seen;     /* 收到的 IRP_MJ_FILE_SYSTEM_CONTROL 总数 */
    uint32_t mount_seen;   /* 其中 IRP_MN_MOUNT_VOLUME 的次数 */
    uint32_t last_minor;   /* 最近一次的 minor function */
    uint32_t mount_vol;    /* 水泥收到的 IRP_MN_MOUNT_VOLUME 次数 */
    uint32_t probe_n;      /* 水泥真的调用了 ops->probe 的次数 */
    uint32_t probe_ok_n;   /* probe 回 MTN_OK 的次数 */
    uint32_t mount_ok_n;   /* 水泥挂载成功次数（回 STATUS_SUCCESS） */
    uint32_t vol_live;     /* 当前活卷数（多卷槽表） */
} mtn_counters_out_t;

static volatile LONG g_fsc_seen = 0;
static volatile LONG g_mount_seen = 0;
static volatile LONG g_last_minor = 0;
static PDEVICE_OBJECT g_ctl = NULL;    /* 命名控制设备（FILE_DEVICE_UNKNOWN）*/
static BOOLEAN g_link_ok = FALSE;
/* ★ 控制设备名按「服务名」派生（2026-11-12）：
 *   固定名 \Device\MtnCtl 会在「两个测试驱动同时在场」时撞名
 *   （实测：第二个驱动 DriverEntry 直接回 STATUS_OBJECT_NAME_COLLISION=183）。
 *   对水泥来说这是必须的 —— 同一台机器上可能装多个 FSD。
 *   派生规则：\Device\<服务名>Ctl  +  \??\<服务名>Ctl（服务名取 RegistryPath 最后一段）。 */
static WCHAR          g_reg_path[512];
static USHORT         g_reg_len = 0;

static WCHAR g_ctl_dev[128];
static WCHAR g_ctl_link[128];
static UNICODE_STRING g_ctl_dev_us;
static UNICODE_STRING g_ctl_link_us;

static VOID mtn_build_ctl_names(VOID)
{
    static const WCHAR kDev[]  = L"\\Device\\";
    static const WCHAR kLink[] = L"\\??\\";
    static const WCHAR kSuf[]  = L"Ctl";
    USHORT total = (USHORT)(g_reg_len / sizeof(WCHAR));
    USHORT start = 0, i, n;

    for (i = 0; i < total; i++) {
        if (g_reg_path[i] == L'\\') start = (USHORT)(i + 1);
    }

    n = 0;
    for (i = 0; kDev[i] != 0; i++)  g_ctl_dev[n++] = kDev[i];
    for (i = start; i < total; i++) g_ctl_dev[n++] = g_reg_path[i];
    for (i = 0; kSuf[i] != 0; i++)  g_ctl_dev[n++] = kSuf[i];
    g_ctl_dev[n] = 0;
    g_ctl_dev_us.Buffer = g_ctl_dev;
    g_ctl_dev_us.Length = (USHORT)(n * sizeof(WCHAR));
    g_ctl_dev_us.MaximumLength = (USHORT)(g_ctl_dev_us.Length + sizeof(WCHAR));

    n = 0;
    for (i = 0; kLink[i] != 0; i++) g_ctl_link[n++] = kLink[i];
    for (i = start; i < total; i++) g_ctl_link[n++] = g_reg_path[i];
    for (i = 0; kSuf[i] != 0; i++)  g_ctl_link[n++] = kSuf[i];
    g_ctl_link[n] = 0;
    g_ctl_link_us.Buffer = g_ctl_link;
    g_ctl_link_us.Length = (USHORT)(n * sizeof(WCHAR));
    g_ctl_link_us.MaximumLength = (USHORT)(g_ctl_link_us.Length + sizeof(WCHAR));
}
static PDEVICE_OBJECT g_fsdev = NULL;
static PDRIVER_OBJECT g_drv = NULL;    /* 建卷设备要用（fs_mount 里） */
/* ★ DriverEntry 给的 RegistryPath 就是 \Registry\Machine\System\CurrentControlSet\Services\<name>
 *   —— 这是**唯一保证存在且 SYSTEM 必然可写**的路径。
 *   2026-11-12 实测：自建 \Control\MtnDiag 写不进去（ZwCreateKey 失败），
 *   而换成 RegistryPath\Parameters 是驱动里写诊断的标准做法。 */
/* ★ 最小风险诊断写法（2026-11-12 实测需求）
 *   不新建子键、不拼 \Registry\... 前缀，直接对 SCM 建好的 RegistryPath 写一个值：
 *     ZwOpenKey(RegistryPath, KEY_SET_VALUE) → ZwSetValueKey(L"Booted", DWORD 1)
 *   理由：键一定存在；不需要 ZwCreateKey；不需要拼路径（最容易写错的地方）。 */
static NTSTATUS mtn_diag_probe(PUNICODE_STRING regpath)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING val;
    HANDLE key = NULL;
    NTSTATUS st;
    ULONG one = 1, rc2 = 0;

    if (regpath == NULL || regpath->Buffer == NULL) return STATUS_INVALID_PARAMETER;

    InitializeObjectAttributes(&oa, regpath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&key, KEY_SET_VALUE, &oa);
    if (!NT_SUCCESS(st)) return st;

    RtlInitUnicodeString(&val, L"Booted");
    rc2 = (ULONG)ZwSetValueKey(key, &val, 0, REG_DWORD, &one, sizeof(one));
    if (NT_SUCCESS((NTSTATUS)rc2)) {
        RtlInitUnicodeString(&val, L"OpenRc");
        { ULONG z = (ULONG)st; ZwSetValueKey(key, &val, 0, REG_DWORD, &z, sizeof(z)); }
        RtlInitUnicodeString(&val, L"SetRc");
        ZwSetValueKey(key, &val, 0, REG_DWORD, &rc2, sizeof(rc2));
    } else {
        /* 连 Booted 都没写成 —— 至少把失败码写进 OpenRc 位置（同一个键，写值不建键） */
        RtlInitUnicodeString(&val, L"SetRc");
        ZwSetValueKey(key, &val, 0, REG_DWORD, &rc2, sizeof(rc2));
    }
    ZwClose(key);
    return (NTSTATUS)rc2;
}

static UNICODE_STRING g_regpath_us;   /* 指向 g_reg_path 的 UNICODE_STRING（诊断写值用） */
static BOOLEAN        g_registered = FALSE;

/* ---- 假卷：内存里 16 字节身份 + 一个标签 ---- */
static const uint8_t g_fake_id[16] = {
    0x4d,0x54,0x4e,0x44,0x45,0x4d,0x4f,0x31,   /* "MTNDEMO1" */
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01
};

/* ★ 认卷（2026-11-12 改）：真读扇区 0 找魔数 "MTNTEST1"，不再「认所有设备」。
 *
 *   为什么必须改：认所有设备 ⇒ 水泥的挂载管线会对 C: 盘也回 SUCCESS，
 *   那是灾难。真实 FSD 在 probe 里做的就是这个：fastfat 读 BootSector 验 BPB，
 *   btrfs 读超级块验 magic。走的是水泥给的 dev->ops->read（真实 IRP 读），
 *   不是内存里编一个答案。
 *
 *   瞬态错误必须原样传（MTN_NOT_NOW），不能吞成 MTN_NO —— 否则一次忙等就被当成
 *   「不是我的卷」放行，卷永远挂不上。 */
static mtn_status_t fs_probe(mtn_device_t *dev)
{
    uint8_t buf[512];
    mtn_status_t st;

#ifdef MTN_DEMO_NO_MOUNT
    /* 二分用：主动拒绝挂载，让卷保持「原始卷」，用户态 \\.\D: 的读直接落到 provider 的卷设备。 */
    UNREFERENCED_PARAMETER(dev); UNREFERENCED_PARAMETER(buf); UNREFERENCED_PARAMETER(st);
    return MTN_NO;
#endif
    if (dev == NULL || dev->ops == NULL || dev->ops->read == NULL) return MTN_NO;
    st = dev->ops->read(dev, 0, buf, sizeof(buf));
    if (st != MTN_OK) return st;
    if (RtlCompareMemory(buf, "MTNTEST1", 8) == 8) return MTN_OK;
    return MTN_NO;
}
static mtn_status_t fs_unique_id(mtn_device_t *dev, uint8_t out16[16])
{
    UNREFERENCED_PARAMETER(dev);
    RtlCopyMemory(out16, g_fake_id, 16);      /* 跨挂载稳定（常量） */
    return MTN_OK;
}
static mtn_status_t fs_device_name(mtn_device_t *dev, uint16_t *buf, uint32_t cap)
{
    static const uint16_t nm[] = L"\\Device\\MtnDemoVol";
    uint32_t n = (uint32_t)(sizeof(nm) / sizeof(nm[0]));
    UNREFERENCED_PARAMETER(dev);
    if (cap < n) return MTN_FAIL;
    RtlCopyMemory(buf, nm, sizeof(nm));
    return MTN_OK;
}
static mtn_status_t fs_suggested_link(const uint8_t id16[16], uint16_t *buf, uint32_t cap)
{
    static const uint16_t pre[] = L"\\??\\Volume{4d544e44-454d-4f31-0000-000000000001}";
    uint32_t n = (uint32_t)(sizeof(pre) / sizeof(pre[0]));
    UNREFERENCED_PARAMETER(id16);
    if (cap < n) return MTN_FAIL;
    RtlCopyMemory(buf, pre, sizeof(pre));
    return MTN_OK;
}
static mtn_status_t fs_verify(mtn_device_t *dev) { return fs_probe(dev); }
/* ★ 挂载（2026-11-12 改）：照 fastfat 的做法 —— 建卷设备，填进 Vpb->DeviceObject。
 *   fastfat 全量源码里 IoCreateVpb 出现 0 次：VPB 是 I/O 管理器给的，
 *   FS 的义务只有「把我的卷设备挂进这个 VPB」（fsctrl.c:1141）。 */
static mtn_status_t fs_mount(mtn_device_t *dev, void *vpb, void **out_ctx)
{
    PDEVICE_OBJECT vol = NULL;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(dev);
    if (g_drv == NULL) return MTN_FAIL;

    st = IoCreateDevice(g_drv, 0, NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &vol);
    if (!NT_SUCCESS(st)) return MTN_FAIL;
    vol->Flags &= ~DO_DEVICE_INITIALIZING;

    if (vpb != NULL) ((PVPB)vpb)->DeviceObject = vol;
    if (out_ctx) *out_ctx = (void *)vol;
    return MTN_OK;
}
static void fs_unmount(void *ctx, void *vpb)
{
    if (vpb != NULL) ((PVPB)vpb)->DeviceObject = NULL;
    if (ctx != NULL) IoDeleteDevice((PDEVICE_OBJECT)ctx);
}

static const mtn_fs_ops_t g_fs = {
    fs_probe, fs_unique_id, fs_device_name, fs_suggested_link,
    fs_verify, fs_mount, fs_unmount, NULL /* mount_irp：非 IRP 驱动，走 mount */, sizeof(mtn_fs_ops_t)
};

/* ---- 控制设备：匿名（与水泥的已知缺口一致，本版只为让驱动能起） ---- */
/* ★ 纯桩（-DMTN_PURESTUB=1）：只做「回错误 + 完成 IRP」，不读任何 IrpSp 字段。
 *   用途：确认「IoRegisterFileSystem 本身」安全，把「注册后派进来的 IRP」这一层排除掉。
 *   2026-11-12 实测：full 版 sc start 蓝屏且 BSOD 点名 mtn16.sys
 *   ⇒ 崩点必然在注册之后才可能执行的代码里 ⇒ 先用纯桩把那一层隔开。 */
static NTSTATUS mtn_pure_stub(PDEVICE_OBJECT dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(dev);
    Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ★ 安全桩（-DMTN_SAFESTUB=1）—— 2026-11-12 用二分法隔离「FS 注册本身」是否安全
 *
 * 为什么需要它（而不是纯桩）：
 *   纯桩对所有 major 都回 STATUS_INVALID_DEVICE_REQUEST，**包括 MOUNT_VOLUME**。
 *   而 MOUNT_VOLUME 回错码是已知致命项 ⇒ 纯桩把两个变量混在一起，结论不可用。
 *   安全桩只保留 MOUNT_VOLUME 的正确处理，其余一律 INVALID_DEVICE_REQUEST：
 *     ⇒ 若仍崩，崩点就不在 MOUNT_VOLUME，而在「注册本身」或别的 major。
 *   （今晚第 N 次：一次只改一个变量。） */
static NTSTATUS mtn_safe_stub(PDEVICE_OBJECT dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    UNREFERENCED_PARAMETER(dev);

    /* 只读 MinorFunction，不碰其它 IrpSp 字段 */
    if (sp->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL &&
        (sp->MinorFunction == IRP_MN_MOUNT_VOLUME ||
         sp->MinorFunction == IRP_MN_LOAD_FILE_SYSTEM)) {
        st = STATUS_UNRECOGNIZED_VOLUME;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS mtn_ctl_dispatch(PDEVICE_OBJECT dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;

    /* ★ Provider 的设备（bus FDO / 根 PDO / child 卷 PDO / 卷 FDO）全部归 provider 分派。
     * 用 mtn_prov_owns 判定而不是"按 major 猜"：FSD 设备与控制设备也会收到 PNP/CREATE，
     * 把它们误送进 provider 的转发分支会得到 DEVICE_NOT_READY 而破坏挂载链路。 */
    if (mtn_prov_owns(dev)) return mtn_prov_dispatch(dev, Irp);

    UNREFERENCED_PARAMETER(dev);

    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        st = STATUS_SUCCESS;   /* 允许用户态打开（这是修缺口的关键一步） */
        break;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        InterlockedIncrement(&g_fsc_seen);
        InterlockedExchange(&g_last_minor, (LONG)sp->MinorFunction);
        if (sp->MinorFunction == IRP_MN_MOUNT_VOLUME) InterlockedIncrement(&g_mount_seen);
        /* ★ 挂载管线归水泥（2026-11-12 改）
         *   之前这里自己写 MOUNT_VOLUME 分支、一律回 UNRECOGNIZED_VOLUME，
         *   结果是「水泥声明了 mount 回调，却一次都没被调用过」。
         *   现在整个 IRP_MJ_FILE_SYSTEM_CONTROL 交给 mtn_win_dispatch_fsctrl：
         *   MOUNT_VOLUME → probe → mount(vpb) / VERIFY_VOLUME → verify / LOAD_FS → SUCCESS。
         *   ⚠️ 水泥那个函数会自己 IoCompleteRequest，所以这里直接 return。 */
        return mtn_win_dispatch_fsctrl(dev, Irp);
    case IRP_MJ_PNP:
        /* Provider 的设备（bus FDO / child PDO / 卷 FDO）走 PnP 分派 */
        return mtn_prov_dispatch(dev, Irp);
    case IRP_MJ_READ:
    case IRP_MJ_WRITE:
    case IRP_MJ_FLUSH_BUFFERS:
        /* 卷 FDO 的读写要转发到 child PDO → 磁盘（provider 负责加分区偏移） */
        return mtn_prov_dispatch(dev, Irp);
    case IRP_MJ_SHUTDOWN:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    case IRP_MJ_DEVICE_CONTROL:
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_ATTACH) {
            /* 入参：UTF-16 设备名（如 \??\Volume{...}），长度 = InputBufferLength */
            UNICODE_STRING nm;
            void *ctx = NULL;
            nm.Buffer = (PWCH)Irp->AssociatedIrp.SystemBuffer;
            nm.Length = (USHORT)sp->Parameters.DeviceIoControl.InputBufferLength;
            nm.MaximumLength = nm.Length;
            if (nm.Buffer == NULL || nm.Length == 0) { st = STATUS_INVALID_PARAMETER; break; }
            st = mtn_win_attach_volume_by_name(&nm, &ctx);
            if (NT_SUCCESS(st) && Irp->AssociatedIrp.SystemBuffer != NULL &&
                sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(void *)) {
                *(void **)Irp->AssociatedIrp.SystemBuffer = ctx;
                info = sizeof(void *);
            }
            break;
        }
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_DETACH) {
            void *ctx = NULL;
            if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(void *))
                ctx = *(void **)Irp->AssociatedIrp.SystemBuffer;
            st = mtn_win_detach_volume(ctx);
            break;
        }
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_GET_PROV) {
            /* 出参：mtn_prov_diag_t（priv.h 里定义，字段顺序即 ABI）。 */
            ULONG have = sp->Parameters.DeviceIoControl.OutputBufferLength;
            if (Irp->AssociatedIrp.SystemBuffer != NULL && have >= 8) {
                mtn_prov_diag_get(Irp->AssociatedIrp.SystemBuffer, have);
                info = have;
                st = STATUS_SUCCESS;
            } else {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_SET_STAGE) {
            if (Irp->AssociatedIrp.SystemBuffer != NULL &&
                sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(uint32_t)) {
                mtn_prov_set_stage(*(uint32_t *)Irp->AssociatedIrp.SystemBuffer);
                st = STATUS_SUCCESS;
            } else {
                st = STATUS_INVALID_PARAMETER;
            }
            break;
        }
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_SET_PNPMASK) {
            if (Irp->AssociatedIrp.SystemBuffer != NULL &&
                sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(uint32_t)) {
                mtn_prov_set_pnp_mask(*(uint32_t *)Irp->AssociatedIrp.SystemBuffer);
                st = STATUS_SUCCESS;
            } else {
                st = STATUS_INVALID_PARAMETER;
            }
            break;
        }
        if (sp->Parameters.DeviceIoControl.IoControlCode == MTN_IOCTL_GET_COUNTERS) {
            mtn_counters_out_t *out = (mtn_counters_out_t *)Irp->AssociatedIrp.SystemBuffer;
            if (out != NULL &&
                sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(*out)) {
                out->magic = 0x434E544Du;
                mtn_win_counters(&out->callbacks, &out->ignites, &out->links);
                mtn_win_ignite_detail(&out->ignite_ok_n, &out->ignite_rc);
                out->fsc_seen   = (uint32_t)g_fsc_seen;
                out->mount_seen = (uint32_t)g_mount_seen;
                out->last_minor = (uint32_t)g_last_minor;
                mtn_win_mount_stats(&out->mount_vol, &out->probe_n,
                                    &out->probe_ok_n, &out->mount_ok_n);
                out->vol_live = mtn_win_volume_count();
                info = sizeof(*out);
                st = STATUS_SUCCESS;
            } else {
                st = STATUS_BUFFER_TOO_SMALL;
            }
        }
        break;
    default:
        break;
    }
    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* ----------------------------------------------------------------------------
 * 把计数器写进注册表（照 StFS 的 StFSDiag 做法）
 *
 * 为什么不用控制设备 IOCTL：命名设备 + 符号链接在 FSD 里不稳定
 * （实测 CreateFile("\\.\MtnCtl") 返回 err=2，IoCreateSymbolicLink 的返回值也没判）。
 * 注册表这条路已被 StFS 驱动验证过，且用户态一条 reg query 就能读。
 *
 * 写时机：卸载时（sc stop）。**不在运行期写** —— 内核里随时写注册表有死锁风险。
 * -------------------------------------------------------------------------- */
/* 写一个 DWORD 到服务键本身（v4 已验证的写法：ZwOpenKey + ZwSetValueKey，不建键）。 */
static NTSTATUS mtn_diag_set(const WCHAR *name, ULONG v)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING val;
    HANDLE key = NULL;
    NTSTATUS st;

    if (g_regpath_us.Buffer == NULL || g_regpath_us.Length == 0)
        return STATUS_INVALID_PARAMETER;

    InitializeObjectAttributes(&oa, &g_regpath_us,
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&key, KEY_SET_VALUE, &oa);
    if (!NT_SUCCESS(st)) return st;
    RtlInitUnicodeString(&val, name);
    st = ZwSetValueKey(key, &val, 0, REG_DWORD, &v, sizeof(v));
    ZwClose(key);
    return st;
}

/* 卸载时把全部计数落盘（照 StFS 的 StFSDiag 做法）。 */
static VOID mtn_dump_counters(VOID)
{
    uint32_t cb = 0, ig = 0, lk = 0, st = 0;
    mtn_win_counters(&cb, &ig, &lk);
    st = mtn_win_stop_timeouts();
    mtn_diag_set(L"Callbacks", cb);
    mtn_diag_set(L"Ignites", ig);
    mtn_diag_set(L"Links", lk);
    mtn_diag_set(L"StopTimeouts", st);
    { uint32_t okn = 0, irc = 0;
      mtn_win_ignite_detail(&okn, &irc);
      mtn_diag_set(L"IgniteOkN", okn);
      mtn_diag_set(L"IgniteRc", irc); }
    mtn_diag_set(L"Unloaded", 1);
}

/* ★ 运行期心跳（2026-11-12 加）：
 *   上一版只在卸载时落计数器 ⇒ 一旦卸载卡住就**一点证据都没有**（本次实测正是如此：
 *   sc stop 永久 STOP_PENDING，注册表里只有 Booted，连 Ignites 都读不到）。
 *   这里在点火线程的 1 s 节奏上、PASSIVE_LEVEL 写注册表 —— 线程活着、回调来了、
 *   点火成没成，全都能在不卸载的情况下读到。
 *   风险已知：内核里随时写注册表可能死锁；但这是专用系统线程、固定节奏、
 *   失败即忽略（返回值不看），不是 DPC/自旋锁上下文，属常规做法。 */
static VOID mtn_test_unload(PDRIVER_OBJECT drv)
{
    UNREFERENCED_PARAMETER(drv);
    mtn_diag_set(L"UnloadEnter", 1);      /* ★ 第一行：卸载到底进没进来 */
    /* provider 先拆：bus FDO 挂在 PnP 的 PDO 上，驱动卸载后留着就是悬垂 DriverObject。 */
    mtn_prov_stop();
    mtn_win_unmount_all();                /* 多卷：先把活卷卸干净，再落残留量 */
    mtn_dump_counters();                  /* 先落计数器（停机前必须写完） */
    {   /* 多卷判据：挂上 → 卸载 → 残留量六项全 0（这里落盘，供外部读） */
        mtn_residual_t r;
        mtn_residual_get(&r);
        mtn_diag_set(L"ResVol",   (ULONG)r.vol_left);
        mtn_diag_set(L"ResProv",  (ULONG)r.prov_left);
        mtn_diag_set(L"ResRelkey",(ULONG)r.relkey_left);
        mtn_diag_set(L"ResRoot",  (ULONG)r.root_left);
        mtn_diag_set(L"ResPool",  (ULONG)r.pool_left);
        mtn_diag_set(L"ResChild", (ULONG)r.child_left);
    }
    mtn_win_stop();                       /* 反注册三个通知 + 停线程 */
    /* 拆除顺序：先反注册 FSD，再删设备；两个设备各自独立判断，
     * 不再用 g_ctl 是否为空去守 g_fsdev（旧写法一旦 g_ctl 建失败就漏删 g_fsdev）。 */
    if (g_registered) { mtn_win_unregister_fs(g_fsdev); g_registered = FALSE; }
    /* 无条件删（不看 g_link_ok）：哪怕这次建链接失败过，旧链接可能仍指向旧设备对象。 */
    (VOID)IoDeleteSymbolicLink(&g_ctl_link_us);
    g_link_ok = FALSE;
    if (g_ctl   != NULL) { IoDeleteDevice(g_ctl);   g_ctl   = NULL; }
    if (g_fsdev != NULL) { IoDeleteDevice(g_fsdev); g_fsdev = NULL; }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regpath)
{
    NTSTATUS st;
    UNICODE_STRING name;
    int i;

#ifdef MTN_DEMO_MINIMAL
    /* 二分用：DriverEntry 什么都不做（不建设备、不注册通知、不开点火线程）。
     * 机器能起来 ⇒ 崩点在本函数体内；还是一样挂 ⇒ 崩在 PnP 装载我们这件事本身。 */
    UNREFERENCED_PARAMETER(regpath);
    return STATUS_SUCCESS;
#endif
    g_drv = drv;   /* fs_mount 建卷设备要用 */
    mtn_prov_set_driver(drv);
    /* PnP 枚举 child PDO 时调我们（AddDevice 挂在 DriverExtension 上，不是 DRIVER_OBJECT 直接成员） */
    if (drv->DriverExtension != NULL)
        drv->DriverExtension->AddDevice = (PDRIVER_ADD_DEVICE)mtn_prov_add_device;

    /* ★★ 第一行就写诊断 —— 若连这个都不出现，说明这段代码压根没执行 */
    {
        NTSTATUS prc = mtn_diag_probe(regpath);
        DbgPrint("mtn_testdrv: diag probe rc=%08lx\n", prc);
    }

    /* ★ 保存 RegistryPath —— 后面所有诊断都写到它的 Parameters 子键下 */
    if (regpath != NULL && regpath->Buffer != NULL &&
        regpath->Length < sizeof(g_reg_path)) {
        RtlCopyMemory(g_reg_path, regpath->Buffer, regpath->Length);
        g_reg_path[regpath->Length / sizeof(WCHAR)] = 0;
        g_reg_len = regpath->Length;
        g_regpath_us.Length        = regpath->Length;
        g_regpath_us.MaximumLength = (USHORT)(regpath->Length + sizeof(WCHAR));
        g_regpath_us.Buffer        = g_reg_path;
    }
    DbgPrint("mtn_testdrv: DriverEntry, regpath len=%u\n", (unsigned)g_reg_len);

    /* 1. 建设备 —— **两个，必须分开**（2026-11-12 真根因）
     *
     *   ① g_fsdev：注册成 FSD 的那个设备，**必须匿名**（DeviceName = NULL），
     *      类型 FILE_DEVICE_DISK_FILE_SYSTEM。命名会把 FSD 设备塞进对象命名空间，
     *      与 I/O 管理器的枚举/打开路径不一致。
     *   ② g_ctl  ：给用户态 IOCTL 的控制设备，匿名，类型 FILE_DEVICE_UNKNOWN。
     *
     *   ★ 之前的真 bug：这里只建了**一个**设备（写进 g_ctl），而下面
     *     g_fsdev->Flags &= ~DO_DEVICE_INITIALIZING 直接解引用 g_fsdev ——
     *     它从未被赋值，一直是 NULL ⇒ **SYSTEM_THREAD_EXCEPTION_NOT_HANDLED**，
     *     BSOD 点名本驱动。nofs 版整段被 #ifndef 跳过 ⇒ nofs 全绿、full 必崩。
     */
    /* G1（2026-11-12 多系统对照后改）：FSD 设备**命名可选**。
     * 之前这里写死匿名，还断言「必须匿名」——那是错的：fastfat 用命名设备
     * \Fat / \FatCdrom（fatinit.c:106-130），注释明说为兼容认识这个名字的过滤器。
     * 这里刻意用**命名**这一支，把「命名也能正常注册并挂载」跑一遍。 */
    /* ★ FSD 设备名也按**服务名**派生（2026-11-13 实测踩到）：
     *   固定名 \Device\MtnDemo 在同一台机器上只要还有任何一份同源驱动/残留实例活着，
     *   IoCreateDevice 就回 STATUS_OBJECT_NAME_COLLISION(183) ⇒ sc start 直接 183，
     *   而 183 在事件里看不出跟"名字"有关（本轮就是这么被骗了一轮）。
     *   派生规则与 ctl 设备一致：\Device\<服务名>Fsd。 */
    mtn_build_ctl_names();
    {
        static WCHAR fsd_dev[128];
        static UNICODE_STRING fsd_us;
        USHORT n = (USHORT)(g_ctl_dev_us.Length / sizeof(WCHAR));
        if (n < 3 || n >= RTL_NUMBER_OF(fsd_dev)) {
            mtn_diag_set(L"FsdNameRc", (ULONG)STATUS_INVALID_PARAMETER);
            return STATUS_INVALID_PARAMETER;
        }
        RtlCopyMemory(fsd_dev, g_ctl_dev, g_ctl_dev_us.Length);
        fsd_dev[n - 3] = L'F'; fsd_dev[n - 2] = L's'; fsd_dev[n - 1] = L'd';
        fsd_dev[n] = 0;
        fsd_us.Buffer = fsd_dev;
        fsd_us.Length = g_ctl_dev_us.Length;
        fsd_us.MaximumLength = (USHORT)(g_ctl_dev_us.Length + sizeof(WCHAR));
        DbgPrint("mtn_testdrv: fsd device %wZ\n", &fsd_us);
        st = mtn_win_create_fs_device(drv, &fsd_us, FILE_DEVICE_DISK_FILE_SYSTEM, &g_fsdev);
    }
    if (!NT_SUCCESS(st)) {
        /* 没有这条，183 只能靠猜（本轮就是）。装上就能在注册表里读到真值。 */
        mtn_diag_set(L"FsDevRc", (ULONG)st);
        DbgPrint("mtn_testdrv: create_fs_device failed %08lx\n", st);
        return st;
    }

    /* 控制设备：**命名 + 符号链接**，给用户态读计数器用（内核热路径零注册表访问）。
     * 上一版说「命名设备不稳定、CreateFile 返回 err=2」，真正原因是
     * IoCreateSymbolicLink 的返回值没判、设备名/链接名不一致 —— 这里逐个判。 */
    mtn_build_ctl_names();
    st = IoCreateDevice(drv, 0, &g_ctl_dev_us, FILE_DEVICE_UNKNOWN, 0, FALSE, &g_ctl);
    if (!NT_SUCCESS(st)) {
        DbgPrint("mtn_testdrv: IoCreateDevice(ctl) failed %08lx\n", st);
        return st;
    }
    g_ctl->Flags &= ~DO_DEVICE_INITIALIZING;
    {
        /* ★ 先删再建（幂等）：PnP 重装/重载会在"旧设备已删、链接还在"的状态下再进 DriverEntry，
         *   此时 IoCreateSymbolicLink 恒回 STATUS_OBJECT_NAME_COLLISION，用户态就再也打不开
         *   诊断设备（现场：Booted=1/CtlLinkRc=0 但 \\.\<svc>Ctl 全部失败，整轮实验白跑）。 */
        (VOID)IoDeleteSymbolicLink(&g_ctl_link_us);
        st = IoCreateSymbolicLink(&g_ctl_link_us, &g_ctl_dev_us);
        DbgPrint("mtn_testdrv: IoCreateSymbolicLink rc=%08lx\n", st);
        if (NT_SUCCESS(st)) g_link_ok = TRUE;
        /* ★ 现场教训（2026-11-13）：某一轮 Booted=1/StartRc=0 但用户态 \\.\<svc>Ctl 全开不了，
         *   而这两步的 rc 只进了 DbgPrint（没调试器就等于没有）⇒ 整轮实验白跑。
         *   控制设备的创建/链接 rc 必须落盘，判"诊断通道本身通不通"要用它。 */
        mtn_diag_set(L"CtlLinkRc", (ULONG)st);
    }
    #ifdef MTN_PURESTUB
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drv->MajorFunction[i] = mtn_pure_stub;
    DbgPrint("mtn_testdrv: PURESTUB build\n");
#elif defined(MTN_SAFESTUB)
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drv->MajorFunction[i] = mtn_safe_stub;
    DbgPrint("mtn_testdrv: SAFESTUB build\n");
#else
    for (i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) drv->MajorFunction[i] = mtn_ctl_dispatch;
#endif

    /* 2. 注册成文件系统（这样才收得到 MOUNT_VOLUME 广播） */
#ifndef MTN_NOFS
    /* ★ 标准顺序（2026-11-12 实测需求）：
     *   IoCreateDevice → 初始化 → **清 DO_DEVICE_INITIALIZING** → IoRegisterFileSystem
     *   带着 DO_DEVICE_INITIALIZING 注册，I/O 管理器可能拒绝派发或状态不一致。 */
    if (g_fsdev == NULL) {
        DbgPrint("mtn_testdrv: FATAL g_fsdev is NULL before register\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* G5：注册后必须自己拿一个引用（照 fastfat fatinit.c:404-407）。
     * 水泥的 mtn_win_register_fs 里做了 IoRegisterFileSystem + ObReferenceObject 配对。 */
    mtn_win_register_fs(g_fsdev);
    g_registered = TRUE;
#else
    DbgPrint("mtn_testdrv: MTN_NOFS build, skip IoRegisterFileSystem\n");
#endif

    /* 3. 注册契约 */
    st = mtn_register(drv, &g_fs);
    if (!NT_SUCCESS(st) && st != STATUS_SUCCESS) {
        DbgPrint("mtn_testdrv: mtn_register failed %08lx\n", st);
        /* 继续：注册失败也要能卸载 */
    }

    /* 4. ★ 水泥启动：起线程 + 注册三个接口（照 btrfs 模式） */
    /* G3（2026-11-12）：-DMTN_NO_IGNITE=1 时不注册 PnP 通知，模拟 fastfat 的做法
     * （fastfat 全量零次 IoRegisterPlugPlayNotification，照样是系统主力 FSD）。
     * 用它验证「新卷到达照样广播、照样能挂上」——广播是 I/O 管理器发的，不依赖我们的通知。 */
#ifdef MTN_NO_IGNITE
    st = mtn_win_start_ex(drv, FALSE);
#else
    st = mtn_win_start_ex(drv, TRUE);
#endif
    if (!NT_SUCCESS(st)) {
        DbgPrint("mtn_testdrv: mtn_win_start failed %08lx\n", st);
    }
    /* ★ 心跳已撤（2026-11-12 实测）：点火线程里每 2 s 写一次注册表 ⇒ 4~6 次后整机黑屏。
     *   运行期读计数器改走控制设备 IOCTL（用户态，内核热路径零注册表访问）。
     *   mtn_win_set_tick_hook 这个钩子本身保留在平台层（不装就是空转），
     *   将来要接别的节奏（比如日志环形缓冲）还能用。 */

    /* ★ 无条件写 Booted 标记（2026-11-12 实测需求）：
     *   否则「MtnDiag 不存在」分不清是「键写不进去」还是「回调没来」。
     *   这条写成功 ⇒ 注册表路径与权限都没问题 ⇒ 之后 absent 就只能是「没跑到」。 */
    {
        NTSTATUS dst = mtn_diag_set(L"Booted", 1);
        mtn_diag_set(L"StartRc", (ULONG)st);
        mtn_diag_set(L"DiagRc", (ULONG)dst);
        DbgPrint("mtn_testdrv: diag write rc=%08lx\n", dst);
    }

    /* ★ 第 ④ 块地基 v3：provider 启动（必须放在 MajorFunction 全表 + AddDevice 之后）。
     * IoReportRootDevice 一返回，PnP 随时可能调 AddDevice 建 bus FDO 并发 IRP。 */
    st = mtn_prov_init(drv, regpath);
    if (!NT_SUCCESS(st)) DbgPrint("mtn_testdrv: prov_init rc=%08lx\n", st);
    /* 心跳：每秒一次（PASSIVE 系统线程里），provider 用它做 child 接口重试与兜底。 */
    mtn_win_set_tick_hook(mtn_prov_tick);

    drv->DriverUnload = mtn_test_unload;
    DbgPrint("mtn_testdrv: ready\n");
    return STATUS_SUCCESS;
}
