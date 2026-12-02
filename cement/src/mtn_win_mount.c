/* ============================================================================
 * 水泥 · 挂载管线（MOUNT_VOLUME → probe → mount，VERIFY_VOLUME → verify）
 * ----------------------------------------------------------------------------
 * 为什么这一块必须归水泥（2026-11-12 多系统对照后定）：
 *   之前 mtn_testdrv.c 自己写了 IRP_MJ_FILE_SYSTEM_CONTROL 的分支，
 *   水泥只是「声明了 7 个回调」，mount 回调从头到尾一次都没被调用过。
 *   对照 fastfat / btrfs 之后确认：MOUNT_VOLUME 的分发是平台事务，
 *   每个 FSD 都要写一遍，写错就是「卷挂上了但不列」。所以收进水泥。
 *
 * 与 fastfat 对齐的要点（fsctrl.c:803-1141）：
 *   · VPB 由 I/O 管理器在挂载 IRP 里给出（fastfat 全量零次 IoCreateVpb）
 *     ⇒ FSD 只负责把卷设备填进 Vpb->DeviceObject，水泥把 Vpb 原样递过去
 *   · 不是我的卷要回 STATUS_UNRECOGNIZED_VOLUME（全行业一致）
 *   · 挂载成功 = 回 STATUS_SUCCESS 且 Vpb->DeviceObject 已就位
 * ============================================================================ */
#include "mtn_win_priv.h"

/* 多卷槽表的前置声明（定义在文件末尾的第三节；分派函数要先看到它） */
static NTSTATUS mtn_vol_add(PDEVICE_OBJECT dev, PFILE_OBJECT fo, void *vpb, void *ctx);

/* 挂载成功的收口（两条成功路径共用：mount_irp 与 mount）——
 * 之前两处各写一遍 mtn_vol_add + 计数，改一处忘另一处就会漏登记。 */
static void mtn_mount_ok(mtn_device_t *dev, void *vpb, void *ctx)
{
    mtn_vol_add((PDEVICE_OBJECT)dev->plat, NULL, vpb, ctx);
    InterlockedIncrement(&g_w.mount_ok_n);
}

/* ----------------------------------------------------------------------------
 * 一、设备读写：把 mtn_device_t 落到真实分区设备上
 *
 * 只实现读。写路径归 FSD —— 真实 FSD 的写是经 Cc（缓存管理器）走的，
 * 水泥这里只是给 probe/verify 用的元数据读通道，不该抢 FSD 的写。
 * -------------------------------------------------------------------------- */

static NTSTATUS mtn_dev_read_sync(PDEVICE_OBJECT pdo, uint64_t off, void *buf, uint32_t len)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;
    LARGE_INTEGER loff;
    ULONG ssz, rnd, delta;
    uint64_t aligned;
    PUCHAR raw = NULL, abuf;
    uintptr_t a;

    if (pdo == NULL || buf == NULL || len == 0) return STATUS_INVALID_PARAMETER;
    ssz = pdo->SectorSize ? pdo->SectorSize : 512;
    aligned = off - (off % ssz);
    delta   = (ULONG)(off - aligned);
    rnd     = (ULONG)(((delta + len + ssz - 1) / ssz) * ssz);

    /* 多分配一个扇区再手动上对齐：池分配不保证扇区对齐 */
    raw = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, rnd + ssz, 'MtnR');
    if (raw == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    a = ((uintptr_t)raw + (ssz - 1)) & ~(uintptr_t)(ssz - 1);
    abuf = (PUCHAR)a;

    KeInitializeEvent(&ev, SynchronizationEvent, FALSE);
    loff.QuadPart = (LONGLONG)aligned;
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, pdo, abuf, rnd, &loff, &ev, &iosb);
    if (irp == NULL) {
        ExFreePoolWithTag(raw, 'MtnR');
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st = IoCallDriver(pdo, irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st)) RtlCopyMemory(buf, abuf + delta, len);
    ExFreePoolWithTag(raw, 'MtnR');
    return st;
}

static mtn_status_t mtn_dev_read(mtn_device_t *d, uint64_t off, void *buf, uint32_t len)
{
    NTSTATUS st;
    if (d == NULL || d->plat == NULL) return MTN_FAIL;
    st = mtn_dev_read_sync((PDEVICE_OBJECT)d->plat, off, buf, len);
    if (NT_SUCCESS(st)) return MTN_OK;
    if (st == STATUS_END_OF_FILE || st == STATUS_IO_DEVICE_ERROR ||
        st == STATUS_DEVICE_NOT_READY) return MTN_NOT_NOW;
    return MTN_FAIL;
}

static mtn_status_t mtn_dev_write(mtn_device_t *d, uint64_t off, const void *buf, uint32_t len)
{
    UNREFERENCED_PARAMETER(d); UNREFERENCED_PARAMETER(off);
    UNREFERENCED_PARAMETER(buf); UNREFERENCED_PARAMETER(len);
    /* 未实现（写路径归 FSD，经 Cc）。如实回 FAIL，不假装成功。 */
    return MTN_FAIL;
}

static uint64_t mtn_dev_sectors(mtn_device_t *d) { return d ? d->sectors : 0; }
static uint32_t mtn_dev_sector_size(mtn_device_t *d) { return d ? d->sector_size : 0; }

static const mtn_device_ops_t g_mtn_dev_ops = {
    mtn_dev_read, mtn_dev_write, mtn_dev_sectors, mtn_dev_sector_size
};

/* 从真实分区设备构造 mtn_device_t。几何取真实值（SectorSize 由 PDO 给）。 */
static VOID mtn_build_device(mtn_device_t *d, PDEVICE_OBJECT real)
{
    RtlZeroMemory(d, sizeof(*d));
    d->ops         = &g_mtn_dev_ops;
    d->plat        = real;
    d->sector_size = real->SectorSize ? real->SectorSize : 512;
    d->sectors     = 0;   /* 未查询；FS 可读探测，后续补 IOCTL_DISK_GET_LENGTH_INFO */
}

/* 挂载管线计数（给上层做诊断用；不改语义，只读） */
void mtn_win_mount_stats(uint32_t *mount_vol, uint32_t *probe, uint32_t *probe_ok, uint32_t *mount_ok)
{
    if (mount_vol) *mount_vol = (uint32_t)g_w.mount_vol_n;
    if (probe)     *probe     = (uint32_t)g_w.probe_n;
    if (probe_ok)  *probe_ok  = (uint32_t)g_w.probe_ok_n;
    if (mount_ok)  *mount_ok  = (uint32_t)g_w.mount_ok_n;
}

/* ----------------------------------------------------------------------------
 * 二、IRP_MJ_FILE_SYSTEM_CONTROL 分发
 *
 * 三个 minor 的语义严格拆开（这是验卷那一夜的核心结论）：
 *   MOUNT_VOLUME     —— 是不是我的卷？是就挂上，不是就放行
 *   VERIFY_VOLUME    —— 介质可能被换了，重新确认
 *   LOAD_FILE_SYSTEM —— 我要加载 FSD，永远成功，且不受验卷影响
 * -------------------------------------------------------------------------- */
NTSTATUS mtn_win_dispatch_fsctrl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    const mtn_fs_ops_t *ops = mtn_core_ops();
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;

    UNREFERENCED_PARAMETER(DeviceObject);

    switch (sp->MinorFunction) {

    case IRP_MN_MOUNT_VOLUME: {
        PVPB vpb = sp->Parameters.MountVolume.Vpb;
        mtn_device_t dev;
        void *ctx = NULL;

        InterlockedIncrement(&g_w.mount_vol_n);

        if (ops == NULL || ops->probe == NULL || vpb == NULL || vpb->RealDevice == NULL) {
            st = STATUS_UNRECOGNIZED_VOLUME;
            break;
        }

        /* ★ 2026-11-13 修正：probe 要读的是**被挂载的卷设备**，不是 RealDevice。
         *   btrfs 的 mount_vol 用的是 IrpSp->Parameters.MountVolume.DeviceObject（btrfs.c:4434），
         *   fastfat 也是从 MountVolume.Vpb 拿卷、再读该卷的 BootSector。
         *   用 RealDevice 去读文件系统超级块，偏移整个错位 ⇒ probe 必回「不是我的」。
         *   实测症状：卷拿到盘符但 FileSystem 为空、Size=0。 */
        mtn_build_device(&dev, sp->Parameters.MountVolume.DeviceObject != NULL
                                  ? sp->Parameters.MountVolume.DeviceObject
                                  : vpb->RealDevice);

        /* ★ IRP 驱动的挂载（2026-11-13，接 WinBtrfs 后改）：
         *   实现 mount_irp 的 FSD，其挂载函数**内部自带认卷**（btrfs 的 mount_vol 里第一件事就是
         *   is_btrfs_volume；fastfat 的 FatMountVolume 里第一件事是验 BootSector）。
         *   所以水泥**不再单独调 probe** —— 对同一个卷连做两次探测，第二次会踩到第一次留下的
         *   设备/缓冲状态，实测症状：卷拿到盘符但 FileSystem 为空、Size=0。
         *   ⇒ 直接交 IRP，由 FSD 自己判「是不是我的」。
         *
         *   ★★ IRP 完成权归**水泥**（2026-11-13 实测纠正）：
         *     btrfs 的 mount_vol 无论成功失败都**不**完成 IRP —— 它靠外层
         *     drv_file_system_control 在尾部统一 IoCompleteRequest。
         *     我第一版按「FSD 负责完成」写，结果非 btrfs 卷 early-return 时
         *     IRP 永远没人完成 ⇒ I/O 管理器干等 ⇒ 整机挂死（不是蓝屏，是挂死）。
         *     ⇒ mount_irp 只返回状态，IRP 一律由水泥在尾部完成。 */
        if (ops->mount_irp != NULL) {
            mtn_status_t r = ops->mount_irp(&dev, (void *)vpb, (void *)Irp, &ctx);
            if (r == MTN_OK) {
                mtn_mount_ok(&dev, (void *)vpb, ctx);
                st = STATUS_SUCCESS;
            } else {
                /* 不是我的卷 ⇒ 回 UNRECOGNIZED 放行给链上下一个 FSD */
                st = STATUS_UNRECOGNIZED_VOLUME;
            }
            break;
        }

        InterlockedIncrement(&g_w.probe_n);
        {
            /* ★ 瞬态重试（2026-11-13 实测）：热插两个盘时，第二个（在 USB hub 后面）
             *   探测那一下读失败，probe 如实回 MTN_NOT_NOW；水泥却把它当成「不是我的」
             *   直接放行 ⇒ 第二个卷永远挂不上。实测症状：mv=4 probe=4 mok=1 vol_live=1。
             *   契约本来就区分 MTN_NO（放行）与 MTN_NOT_NOW（该重试），这里必须落实：
             *   对 NOT_NOW 在 PASSIVE 级别短重试，其余立即返回。 */
            mtn_status_t pr = MTN_NOT_NOW;
            int attempt;
            for (attempt = 0; attempt < 3; attempt++) {
                pr = ops->probe(&dev);
                if (pr != MTN_NOT_NOW) break;
                {
                    LARGE_INTEGER d;
                    d.QuadPart = -1000000LL;   /* 100 ms */
                    KeDelayExecutionThread(KernelMode, FALSE, &d);
                }
            }
            if (pr != MTN_OK) {
                /* 不是我的卷（或重试后仍不可用）⇒ 放行给链上的下一个 FSD */
                st = STATUS_UNRECOGNIZED_VOLUME;
                break;
            }
        }
        InterlockedIncrement(&g_w.probe_ok_n);

        if (ops->mount == NULL) { st = STATUS_UNRECOGNIZED_VOLUME; break; }
        if (ops->mount(&dev, (void *)vpb, &ctx) != MTN_OK) {
            st = STATUS_UNRECOGNIZED_VOLUME;
            break;
        }
        mtn_mount_ok(&dev, (void *)vpb, ctx);
        st = STATUS_SUCCESS;
        break;
    }

    case IRP_MN_VERIFY_VOLUME: {
        PVPB vpb = sp->Parameters.VerifyVolume.Vpb;
        mtn_device_t dev;

        InterlockedIncrement(&g_w.verify_vol_n);
        InterlockedIncrement(&g_w.verify_n);

        if (ops == NULL || ops->verify == NULL || vpb == NULL || vpb->RealDevice == NULL) {
            st = STATUS_SUCCESS;   /* 没有验卷义务 ⇒ 放行，不要因此卸卷 */
            break;
        }
        mtn_build_device(&dev, vpb->RealDevice);
        switch (ops->verify(&dev)) {
        case MTN_OK:      st = STATUS_SUCCESS; break;
        case MTN_NOT_NOW: st = STATUS_DEVICE_NOT_READY; break;   /* 瞬态：不卸 */
        default:          st = STATUS_UNRECOGNIZED_VOLUME; break; /* 介质变了 */
        }
        break;
    }

    case IRP_MN_LOAD_FILE_SYSTEM:
        st = STATUS_SUCCESS;
        break;

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* ============================================================================
 * 三、多卷槽表 + 主动接入（2026-11-13）
 *
 * 为什么要有：单卷模型是显式声明，但 StFS 侧有两条验收判据**结构上**需要两卷同时挂载
 * （租约互斥、多进程 L2），单卷下根本无法验证。早改比晚改便宜 —— 现在只有一个消费方。
 *
 * 键用「卷设备」而不是 uuid：挂载成功那一刻设备一定唯一，而 uuid 要再读一次介质；
 * mount_irp 路径下 FS 已经把卷挂好了，不该再读。
 * ============================================================================ */
mtn_vol_slot_t g_vols[MTN_MAX_VOLUMES];

uint32_t mtn_win_volume_count(void)
{
    uint32_t i, n = 0;
    for (i = 0; i < MTN_MAX_VOLUMES; i++) {
        if (g_vols[i].state == 2) n++;
    }
    return n;
}

/* 登记一个已挂载的卷。同一设备重复挂载 ⇒ 覆盖旧槽（不泄漏 ctx，由调用方保证旧 ctx 已卸）。 */
static NTSTATUS mtn_vol_add(PDEVICE_OBJECT dev, PFILE_OBJECT fo, void *vpb, void *ctx)
{
    uint32_t i;
    if (dev == NULL) return STATUS_INVALID_PARAMETER;

    for (i = 0; i < MTN_MAX_VOLUMES; i++) {
        if (g_vols[i].state == 2 && g_vols[i].device == dev) {
            g_vols[i].ctx  = ctx;
            g_vols[i].vpb  = vpb;
            g_vols[i].fileobj = fo;
            mtn_core_note_volume(mtn_win_volume_count());
            return STATUS_SUCCESS;
        }
    }
    for (i = 0; i < MTN_MAX_VOLUMES; i++) {
        if (InterlockedCompareExchange(&g_vols[i].state, 1, 0) == 0) {
            g_vols[i].device  = dev;
            g_vols[i].fileobj = fo;
            g_vols[i].vpb     = vpb;
            g_vols[i].ctx     = ctx;
            InterlockedExchange(&g_vols[i].state, 2);
            mtn_core_note_volume(mtn_win_volume_count());
            return STATUS_SUCCESS;
        }
    }
    return STATUS_INSUFFICIENT_RESOURCES;   /* 槽满：如实回错，不静默丢卷 */
}

static void mtn_vol_clear(uint32_t i)
{
    PFILE_OBJECT fo = g_vols[i].fileobj;
    InterlockedExchange(&g_vols[i].state, 0);
    g_vols[i].device  = NULL;
    g_vols[i].fileobj = NULL;
    g_vols[i].vpb     = NULL;
    g_vols[i].ctx     = NULL;
    if (fo != NULL) ObDereferenceObject(fo);   /* 按名字接入时拿的引用，成对释放 */
}

/* 卸一个卷：先摘槽再调 FSD 的 unmount（顺序反了会读到已释放的 ctx）。 */
NTSTATUS mtn_win_detach_volume(void *ctx)
{
    const mtn_fs_ops_t *ops = mtn_core_ops();
    uint32_t i;
    if (ctx == NULL) return STATUS_INVALID_PARAMETER;
    for (i = 0; i < MTN_MAX_VOLUMES; i++) {
        if (g_vols[i].state == 2 && g_vols[i].ctx == ctx) {
            void *vpb = g_vols[i].vpb;
            mtn_vol_clear(i);
            if (ops != NULL && ops->unmount != NULL) ops->unmount(ctx, vpb);
            mtn_core_note_volume(mtn_win_volume_count());
            return STATUS_SUCCESS;
        }
    }
    return STATUS_NOT_FOUND;
}

/* 卸载驱动时把所有活卷卸干净（这是 mtn_residual 六项能回 0 的前提）。 */
void mtn_win_unmount_all(void)
{
    const mtn_fs_ops_t *ops = mtn_core_ops();
    uint32_t i;
    for (i = 0; i < MTN_MAX_VOLUMES; i++) {
        if (g_vols[i].state == 2) {
            void *ctx = g_vols[i].ctx;
            void *vpb = g_vols[i].vpb;
            mtn_vol_clear(i);
            if (ops != NULL && ops->unmount != NULL) ops->unmount(ctx, vpb);
        }
    }
    mtn_core_note_volume(0);
}

/* 主动接入的公共部分：probe → mount（vpb=NULL）→ 登记。 */
static NTSTATUS mtn_attach_common(PDEVICE_OBJECT vol_dev, PFILE_OBJECT fo, void **out_ctx)
{
    const mtn_fs_ops_t *ops = mtn_core_ops();
    mtn_device_t dev;
    void *ctx = NULL;
    NTSTATUS st;

    if (ops == NULL) return STATUS_DEVICE_NOT_READY;      /* 还没 mtn_register */
    if (vol_dev == NULL || out_ctx == NULL) return STATUS_INVALID_PARAMETER;
    if (ops->mount == NULL) return STATUS_NOT_SUPPORTED;  /* mount_irp-only：没有 IRP 用不了 */

    mtn_build_device(&dev, vol_dev);
    if (ops->probe != NULL && ops->probe(&dev) != MTN_OK) return STATUS_UNRECOGNIZED_VOLUME;
    if (ops->mount(&dev, NULL, &ctx) != MTN_OK) return STATUS_UNSUCCESSFUL;

    st = mtn_vol_add(vol_dev, fo, NULL, ctx);
    if (!NT_SUCCESS(st)) {
        if (ops->unmount != NULL) ops->unmount(ctx, NULL);   /* 槽满：把刚挂的卷卸回去 */
        return st;
    }
    InterlockedIncrement(&g_w.mount_ok_n);
    *out_ctx = ctx;
    return STATUS_SUCCESS;
}

NTSTATUS mtn_win_attach_volume(PDEVICE_OBJECT volume_device, void **out_ctx)
{
    return mtn_attach_common(volume_device, NULL, out_ctx);
}

/* 按设备名接入（如 \??\C: 或 \Device\HarddiskVolume3）。
 * 用 IoGetDeviceObjectPointer 打开：它给的 FILE_OBJECT 引用保证设备对象不被拆掉，
 * 我们把它存在槽里，detach / unmount_all 时成对 ObDereferenceObject。 */
NTSTATUS mtn_win_attach_volume_by_name(PCUNICODE_STRING device_name, void **out_ctx)
{
    PFILE_OBJECT fo = NULL;
    PDEVICE_OBJECT pdo = NULL;
    NTSTATUS st;

    if (device_name == NULL || out_ctx == NULL) return STATUS_INVALID_PARAMETER;
    st = IoGetDeviceObjectPointer((PUNICODE_STRING)device_name, FILE_READ_ATTRIBUTES, &fo, &pdo);
    if (!NT_SUCCESS(st)) return st;

    st = mtn_attach_common(pdo, fo, out_ctx);
    if (!NT_SUCCESS(st)) ObDereferenceObject(fo);   /* 失败：引用自己放掉 */
    return st;
}
