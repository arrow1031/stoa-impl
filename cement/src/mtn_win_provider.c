/* ============================================================================
 * 水泥 · Provider（第 ④ 块地基 v3：给自定义分区类型造"卷"）
 * ----------------------------------------------------------------------------
 * 前提事实（本仓库已实测，不是推断）：
 *   · MBR 类型 0x7F 不在 Windows 的分区类型白名单里 ⇒ partmgr/volmgr 不建卷设备
 *     （.tools/b6-partition-type-decision.md：同一介质只改类型字节 0x7F→0x07 就建卷）
 *     ⇒ 没有卷 devnode ⇒ 没有 IRP_MN_MOUNT_VOLUME 广播 ⇒ FSD 的 probe 一次都不会被调用。
 *   · 因此卷设备只能由我们自己提供；而"提供卷设备"必须先把 **bus 的 devnode** 解决掉。
 *
 * v1（热插即挂）的两处结构性错误 —— 都是"没有 devnode"派生出来的：
 *   ① IoInvalidateDeviceRelations 传的是 **bus FDO**。stfs_win.c:6578-6583 现场记录：
 *      "第一个参数必须是 bus 的 PDO，不是 bus 的 FDO。传 FDO 会让 PnP 走到非法路径，
 *       现场表现就是 BUGCHECK PNP_DETECTED_FATAL_ERROR"。
 *   ② 更底层：bus FDO 是点火线程里 IoCreateDevice + attach 磁盘 PDO 出来的 filter DO，
 *      **没有 devnode**；没有 devnode 的设备既没有合法 PDO 可传，也没资格上报 BusRelations。
 *
 * v3 的结构（与 StFS 跑通的那条同构）：
 *   DriverEntry : IoReportRootDevice(drv)  → 自报 root 设备，HardwareID = ROOT\<服务名>，
 *                 由 demo 的 mtn_prov.inf 把该 ID 绑到本服务 ⇒ PnP 调我们的 AddDevice
 *                 并给一个**带 devnode 的根 PDO**。
 *   AddDevice   : 建 bus FDO（IoCreateDevice + IoAttachDeviceToDeviceStack(fdo, Pdo)），
 *                 把这个 **根 PDO** 存进 bus 扩展（Invalidate 要用它）。这里**不枚举 child**。
 *   磁盘到达    : 读分区表 → 挑 0x7F → 每个分区建 child PDO（FILE_DEVICE_DISK，持有磁盘 PDO
 *                 的引用与分区起始偏移）→ 挂到 bus 的 children 链表
 *                 → IoInvalidateDeviceRelations(根 PDO, BusRelations)。
 *   child       : PnP 为它建 devnode；IRP_MN_START_DEVICE 里在 **child PDO** 上
 *                 IoRegisterDeviceInterface(MOUNTDEV_MOUNTED_DEVICE_GUID) + 置 TRUE。
 *                 （没有 INF 绑到 child 时 PnP 可能不发 START ⇒ 心跳里也会重试，见 tick）
 *   I/O         : 卷（child PDO，或 AddDevice 为它建的卷 FDO）→ child PDO 加偏移 → 磁盘 PDO。
 *
 * 兜底（默认开，可关）：万一 INF 没装上 / pnputil 没把驱动绑到 root\mtnprov，
 *   AddDevice 一次都不会来。这时约 8 秒后自动改走 IoReportDetectedDevice 拿一个
 *   PnP 造的真 PDO（不需要 INF），bus 建在它上面；diag 的 bus_via 会如实记成 2。
 *   主路/兜底两套都写同一条 PnP 链，所以判据不受影响；只是为了不把一轮冷启动浪费在
 *   "INF 装机是否成功"上。
 *
 * 二分开关（运行期，不用重编）：服务键 Parameters\ProvStage
 *   1 = 只建 bus（并注册一个**私有 GUID** 接口：只验这个 devnode 能不能注册，不惊动 MountMgr）
 *   2 = + 枚举 0x7F 分区、建 child PDO、IoInvalidateDeviceRelations(根 PDO)
 *   3 = + 在 child PDO 上注册 MOUNTDEV_MOUNTED_DEVICE_GUID 并置 TRUE
 *   4 = + 应答 MountMgr 的 MOUNTDEV 三问（DEVICE_NAME / UNIQUE_ID / LINK_CREATED）
 * 编译期默认值：-DMTN_PROV_STAGE_DEFAULT=<n>（缺省 1，最保守）。
 * ============================================================================ */
#include "mtn_win_priv.h"
#include <ntdddisk.h>    /* PDRIVE_LAYOUT_INFORMATION_EX / PARTITION_STYLE_MBR */

/* MOUNTDEV_MOUNTED_DEVICE_GUID = {53f5630d-b6bf-11d0-94f2-00a0c91efb8b}
 * 与 GUID_DEVINTERFACE_VOLUME 同一个 GUID：MountMgr 监听的就是它。 */
DEFINE_GUID(MTN_GUID_MOUNTDEV_MOUNTED,
            0x53f5630d, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);

/* 私有探测 GUID（stage 1 专用）：验证「这个 devnode 能不能注册+使能接口」。
 * 刻意不用 MOUNTDEV 的 GUID —— 半成品设备不该提前出现在 MountMgr 的卷到达队列里。 */
DEFINE_GUID(MTN_GUID_PROV_PROBE,
            0x6d746e70, 0x0001, 0x4d4e, 0x9a, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77);

#ifndef MTN_PROV_PART_TYPE
#define MTN_PROV_PART_TYPE 0x7F    /* 我们的自定义分区类型 */
#endif
#ifndef MTN_PROV_STAGE_DEFAULT
#define MTN_PROV_STAGE_DEFAULT 1   /* 最保守：只验 devnode */
#endif
#ifndef MTN_PROV_FALLBACK_DEFAULT
#define MTN_PROV_FALLBACK_DEFAULT 1
#endif

#define MTN_PROV_TAG        'vNtM'
#define MTN_PROV_MAX_CHILD  16
#define MTN_PROV_IF_MAXTRY  30
#define MTN_PROV_FB_TICKS   3      /* 3 秒还没等到 AddDevice ⇒ 走兜底（主路） */

/* ---------------------------------------------------------------- 设备扩展 */
typedef struct mtn_prov_ext {
    PDEVICE_OBJECT  self;
    PDEVICE_OBJECT  lower;      /* attach 的下层：bus FDO → 根 PDO；卷 FDO → child PDO */
    PDEVICE_OBJECT  disk;       /* I/O 转发目标（栈顶设备；引用由 g_disk 持有） */
    PDEVICE_OBJECT  disk_pdo;   /* 物理磁盘 PDO（分区表/几何查询用它） */
    BOOLEAN         is_bus;
    BOOLEAN         is_child;   /* child PDO：加分区偏移的那一层 */
    BOOLEAN         is_vol;     /* 卷 FDO（AddDevice 为 child 建的）：纯透传到 child PDO */
    BOOLEAN         if_on;
    BOOLEAN         arrived;    /* 已向 MountMgr 发过到达通知 */
    BOOLEAN         is_vol_dev; /* A 形状：本设备自己就是卷设备（不做 bus/children） */
    ULONG           arrive_rc;
    ULONG           partition;
    ULONG           part_type;
    ULONG           diskno;      /* 目标磁盘号（extent / 设备号要它） */
    LARGE_INTEGER   start;
    LARGE_INTEGER   length;
    UNICODE_STRING  ifname;     /* IoRegisterDeviceInterface 分配的符号名 */
    ULONG           if_try_n;
    WCHAR           devname[64];/* 稳定设备名（MountMgr 的链接目标） */
    UNICODE_STRING  devname_us;
    LIST_ENTRY      link;
} mtn_prov_ext_t;

/* ------------------------------------------------------------------ 全局态 */
static PDRIVER_OBJECT     g_drv;
static PDEVICE_OBJECT     g_pdo;          /* bus 的 PDO（有 devnode）：root 根 PDO 或上报 PDO */
static PDEVICE_OBJECT     g_bus;          /* bus FDO（我们建在 g_pdo 上） */
static PDEVICE_OBJECT     g_disk;         /* 已采纳的磁盘 PDO（持引用） */
static LIST_ENTRY         g_children;
static KSPIN_LOCK         g_lock;
static BOOLEAN            g_lists_ready;
/* 「栈的形状」一次性探针结果（只在 tick 里做一次，结果给 dump 用） */
static BOOLEAN            g_gdo_done;
static ULONG              g_gdo_rc;
static ULONG              g_gdo_devlo;
static ULONG              g_gdo_devhi;
static ULONG              g_dos_rc;
static ULONG              g_dos_devlo;
static ULONG              g_last_read_n;
static ULONG              g_last_nomedia_n;
static ULONG              g_last_rearrive_n;
static ULONG              g_last_enum_n;
static ULONG              g_stage = MTN_PROV_STAGE_DEFAULT;
/* 运行期二分开关（服务键 Parameters 下，默认全 0 = 与 bc74fb3 基线逐字一致）：
 *   ProvDiskNo   1 = 枚举时向磁盘设备发 IOCTL_STORAGE_GET_DEVICE_NUMBER 取盘号
 *   ProvVolIoctl 1 = 应答四个"有介质"IOCTL（长度/几何/区段/设备号）
 *   ProvPdoMap   1 = 根 PDO 上收到的 IOCTL 映射到 bus 扩展再答 */
static ULONG              g_opt_diskno;
static ULONG              g_opt_volioctl;   /* 总开关：= 下面四个（+分区信息）都开 */
static ULONG              g_opt_vollen;     /* IOCTL_DISK_GET_LENGTH_INFO           0x7405C */
static ULONG              g_opt_volgeo;     /* IOCTL_DISK_GET_DRIVE_GEOMETRY(_EX)   0x70000/0x700A0 */
static ULONG              g_opt_volext;     /* IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS 0x560000 */
static ULONG              g_opt_volstor;    /* IOCTL_STORAGE_GET_DEVICE_NUMBER      0x2D1080 */
static ULONG              g_opt_volpart;    /* IOCTL_DISK_GET_PARTITION_INFO_EX     0x70048（★表里真的被问过） */
static ULONG              g_opt_pdomap;
/* PnP 应答位掩码：1=QUERY_ID(child) 2=QUERY_CAPABILITIES 4=TargetDeviceRelation 8=BusRelations
 * 为什么要这个：PnP 的查询链一旦哪一条答错就是 BSOD，而 BSOD 现场拿不到 diag。
 * 有了它就能在**不重启**的前提下按位二分，把崩点锁到某一条查询上。 */
static ULONG              g_pnp_mask = 0xF;
/* 形状选择：0 = bus + child PDO（B，多卷语义）；1 = 根设备自己当卷设备（A，单卷可发布）。
 * A 的目的只有一个：先把「MountMgr 真的认这个卷」这一环跑通（AccessPaths/盘符/mv 增长）。 */
static ULONG              g_mode = 1;
static ULONG              g_fallback = MTN_PROV_FALLBACK_DEFAULT;
static ULONG              g_tick;
static BOOLEAN            g_fb_tried;
static ULONG              g_name_gen;
static UNICODE_STRING     g_probe_if;     /* stage1 私有接口（卸载时反注册） */
static mtn_prov_diag_t    g_pd;
/* b) 我们答出去的 UNIQUE_ID（16 字节）与次数：MountMgr 靠它认卷，ID 一变它就一直重问 */
static ULONG              g_id_words[4];
/* d) 没答的 IOCTL 表（去重，最多 32 个）：code + 输入/输出长度 */
#define MTN_PROV_IOC_MAX 32
static ULONG              g_ioc_code[MTN_PROV_IOC_MAX];
static ULONG              g_ioc_in[MTN_PROV_IOC_MAX];
static ULONG              g_ioc_out[MTN_PROV_IOC_MAX];
static ULONG              g_ioc_role[MTN_PROV_IOC_MAX];
static ULONG              g_ioc_n;

static mtn_prov_ext_t *mtn_prov_ext(PDEVICE_OBJECT d)
{
    return d ? (mtn_prov_ext_t *)d->DeviceExtension : NULL;
}

/* ------------------------------------------------------------------ 观测面 */
VOID mtn_prov_diag_get(PVOID out, ULONG bytes)
{
    PLIST_ENTRY le;
    KIRQL irql;
    if (out == NULL) return;
    /* 把第一个 child 的设备名（UTF-16）摊平进结构尾部，用户态就能直接用它做
     * IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION 的对照实验。 */
    {
        mtn_prov_diag_t *o = (mtn_prov_diag_t *)out;
        if (bytes > sizeof(*o)) bytes = sizeof(*o);
        if (!g_lists_ready) return;
        RtlZeroMemory(o->child_name, sizeof(o->child_name));
        KeAcquireSpinLock(&g_lock, &irql);
        for (le = g_children.Flink; le != &g_children; le = le->Flink) {
            mtn_prov_ext_t *ce = CONTAINING_RECORD(le, mtn_prov_ext_t, link);
            RtlCopyMemory(o->child_name, ce->devname,
                          min((SIZE_T)sizeof(o->child_name) - sizeof(WCHAR), (SIZE_T)ce->devname_us.Length));
            break;
        }
        KeReleaseSpinLock(&g_lock, irql);
    }
    g_pd.magic = MTN_PROV_DIAG_MAGIC;
    g_pd.stage = g_stage;
    if (bytes > sizeof(g_pd)) bytes = sizeof(g_pd);
    RtlCopyMemory(out, &g_pd, bytes);
}

BOOLEAN mtn_prov_owns(PDEVICE_OBJECT dev)
{
    mtn_prov_ext_t *e;
    if (dev == NULL) return FALSE;
    if (dev == g_pdo) return TRUE;         /* 根 PDO：扩展归 PnP/I-O 管理器（为 NULL） */
    e = mtn_prov_ext(dev);
    if (e == NULL) return FALSE;
    return (e->self == dev) ? TRUE : FALSE;
}

/* ------------------------------------------------------- 运行期参数（注册表）
 * 为什么要能从注册表改：同一镜像里一次只翻一个变量，才能在**一次开机**里把
 * 1→2→3→4 逐级试出来，而不是每级烧一次冷启动。 */
static ULONG mtn_prov_read_dword(PCUNICODE_STRING regpath, PCWSTR name, ULONG def)
{
    UNICODE_STRING key_name, val_name;
    OBJECT_ATTRIBUTES oa;
    HANDLE h = NULL;
    NTSTATUS st;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG len = 0, out = def;
    WCHAR kbuf[512];
    static const WCHAR suf[] = L"\\Parameters";

    if (regpath == NULL || regpath->Buffer == NULL || regpath->Length == 0) return def;
    if ((ULONG)regpath->Length + sizeof(suf) > sizeof(kbuf)) return def;
    RtlZeroMemory(kbuf, sizeof(kbuf));
    RtlCopyMemory(kbuf, regpath->Buffer, regpath->Length);
    RtlCopyMemory((PUCHAR)kbuf + regpath->Length, suf, sizeof(suf) - sizeof(WCHAR));
    key_name.Buffer = kbuf;
    key_name.Length = (USHORT)(regpath->Length + sizeof(suf) - sizeof(WCHAR));
    key_name.MaximumLength = (USHORT)sizeof(kbuf);

    InitializeObjectAttributes(&oa, &key_name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwOpenKey(&h, KEY_QUERY_VALUE, &oa);
    if (!NT_SUCCESS(st)) return def;

    RtlInitUnicodeString(&val_name, name);
    st = ZwQueryValueKey(h, &val_name, KeyValuePartialInformation, buf, sizeof(buf), &len);
    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (kv->Type == REG_DWORD && kv->DataLength >= sizeof(ULONG)) {
            out = *(ULONG *)kv->Data;
        }
    }
    ZwClose(h);
    return out;
}

/* --------------------------------------------------------------- 接口小工具 */
static VOID mtn_prov_if_disable(mtn_prov_ext_t *e)
{
    if (e == NULL) return;
    if (e->if_on) {
        (VOID)IoSetDeviceInterfaceState(&e->ifname, FALSE);
        e->if_on = FALSE;
    }
    if (e->ifname.Buffer != NULL) {
        RtlFreeUnicodeString(&e->ifname);
        RtlZeroMemory(&e->ifname, sizeof(e->ifname));
    }
}

/* 在 child PDO 上注册 MOUNTDEV 卷接口并置 TRUE。
 * 时机：PnP 处理完 BusRelations、给 child PDO 建了 devnode 之后。
 * 不能只依赖 IRP_MN_START_DEVICE（没有 INF 绑到 child ⇒ 可能没有 START），
 * 所以心跳里也在重试；两条路都走同一个函数，重复调用是幂等的。 */
static NTSTATUS mtn_prov_if_register(PDEVICE_OBJECT dev, mtn_prov_ext_t *e)
{
    NTSTATUS st;

    if (e == NULL || (!e->is_child && !e->is_vol)) return STATUS_INVALID_PARAMETER;
    if (g_stage < 3) return STATUS_NOT_SUPPORTED;
    if (e->if_on) return STATUS_SUCCESS;
    if (e->if_try_n >= MTN_PROV_IF_MAXTRY) return STATUS_UNSUCCESSFUL;

    e->if_try_n++;
    InterlockedIncrement((volatile LONG *)&g_pd.if_attempt_n);
    if (e->ifname.Buffer == NULL) {
        st = IoRegisterDeviceInterface(dev, &MTN_GUID_MOUNTDEV_MOUNTED, NULL, &e->ifname);
        g_pd.if_rc = (ULONG)st;
        if (!NT_SUCCESS(st)) { RtlZeroMemory(&e->ifname, sizeof(e->ifname)); return st; }
    }
    st = IoSetDeviceInterfaceState(&e->ifname, TRUE);
    g_pd.if_on_rc = (ULONG)st;
    if (NT_SUCCESS(st)) {
        e->if_on = TRUE;
        InterlockedIncrement((volatile LONG *)&g_pd.if_ok_n);
        return STATUS_SUCCESS;
    }
    return st;
}


/* ------------------------------------------------------------ 文件式诊断 dump
 * 为什么不用控制设备：\\.\\<svc>Ctl 依赖 DOS 符号链接 + 设备对象，在 PnP 重配窗口里
 * 实测时通时不通（同一分钟内开得开、也连续 15 次开不了）=> 整轮实验读不到数。
 * 为什么不用注册表：仓库里有「点火线程每 2s 写注册表 => 4~6 次后整机黑屏」的旧记录。
 * 所以：PASSIVE 下用 ZwCreateFile/ZwWriteFile 覆盖写一个文本文件，只在状态变化时写，
 * 失败即忽略、不重试。这样即使 PnP 在重配，现场也留得下来。 */
static ULONG mtn_prov_put_hex(char *b, ULONG cap, ULONG off, const char *k, ULONG v)
{
    static const char hx[] = "0123456789abcdef";
    ULONG i = 0;
    char t[12];
    ULONG tn = 0;
    while (k[i] != 0 && off + 1 < cap) b[off++] = k[i++];
    if (off + 1 < cap) b[off++] = (char)61;
    t[tn++] = (char)48; t[tn++] = (char)120;   /* 0x */
    {
        ULONG x = v; char d[8]; ULONG dn = 0;
        if (x == 0) d[dn++] = (char)48;
        while (x != 0 && dn < sizeof(d)) { d[dn++] = hx[x & 0xF]; x >>= 4; }
        while (dn != 0) t[tn++] = d[--dn];
    }
    for (i = 0; i < tn && off + 1 < cap; i++) b[off++] = t[i];
    if (off + 1 < cap) b[off++] = (char)10;
    return off;
}

/* 记录"我们没答的 IOCTL"（去重）。为什么重要：MountMgr/volmgr 判断"这是有介质的卷"
 * 远不止三问（LENGTH_INFO / GEOMETRY / VOLUME_DISK_EXTENTS / STORAGE_GET_DEVICE_NUMBER ...），
 * 一个都不答它就既不读盘也不给盘符 —— 现象正好对上 create_n 涨、read_ok=0。 */
/* 这个 IRP 到底落在哪个设备上：1=bus FDO 2=根 PDO 3=child PDO 4=卷 FDO 0=不认识 */
static ULONG mtn_prov_role(PDEVICE_OBJECT dev)
{
    mtn_prov_ext_t *e;
    if (dev == NULL) return 0;
    if (dev == g_pdo) return 2;
    e = mtn_prov_ext(dev);
    if (e == NULL || e->self != dev) return 0;
    if (e->is_bus) return 1;
    if (e->is_child) return 3;
    if (e->is_vol) return 4;
    return 0;
}

static VOID mtn_prov_note_ioctl(ULONG code, ULONG inlen, ULONG outlen, ULONG role)
{
    ULONG i;
    for (i = 0; i < g_ioc_n && i < MTN_PROV_IOC_MAX; i++) {
        if (g_ioc_code[i] == code) return;
    }
    if (g_ioc_n >= MTN_PROV_IOC_MAX) return;
    g_ioc_code[g_ioc_n] = code;
    g_ioc_in[g_ioc_n] = inlen;
    g_ioc_out[g_ioc_n] = outlen;
    g_ioc_role[g_ioc_n] = role;
    g_ioc_n++;
}
static ULONG mtn_prov_put(char *b, ULONG cap, ULONG off, const char *k, ULONG v)
{
    ULONG i = 0;
    while (k[i] != 0 && off + 1 < cap) b[off++] = k[i++];
    if (off + 1 < cap) b[off++] = (char)61;   /* = */
    {
        char t[12];
        ULONG tn = 0, x = v;
        if (x == 0) t[tn++] = (char)48;
        while (x != 0 && tn < sizeof(t)) { t[tn++] = (char)(48 + (x % 10)); x /= 10; }
        while (tn != 0 && off + 1 < cap) b[off++] = t[--tn];
    }
    if (off + 1 < cap) b[off++] = (char)10;
    return off;
}

static VOID mtn_prov_dump(const char *why)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = NULL;
    NTSTATUS st;
    char buf[768];
    ULONG off = 0, i = 0;
    mtn_prov_ext_t *be;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    while (why[i] != 0 && off + 1 < sizeof(buf)) buf[off++] = why[i++];
    if (off + 1 < sizeof(buf)) buf[off++] = (char)10;

    be = mtn_prov_ext(g_bus);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_role3", g_pd.dc_role[3]);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_role4", g_pd.dc_role[4]);
    /* ---- 栈的形状（判「FDO 到底挂没挂在 MountMgr 打开的那条栈上」） ---- */
    {
        PDEVICE_OBJECT top_pdo = (g_pdo != NULL) ? IoGetAttachedDevice(g_pdo) : NULL;
        PDEVICE_OBJECT top_fdo = (g_bus != NULL) ? IoGetAttachedDevice(g_bus) : NULL;
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_pdo", (ULONG)((ULONG_PTR)g_pdo & 0xFFFFFFFFu));
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_fdo", (ULONG)((ULONG_PTR)g_bus & 0xFFFFFFFFu));
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_pdo_att", (g_pdo != NULL) ? (ULONG)((ULONG_PTR)g_pdo->AttachedDevice & 0xFFFFFFFFu) : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_att_is_fdo", (g_pdo != NULL && g_pdo->AttachedDevice == g_bus) ? 1u : 0u);
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_top_pdo", (ULONG)((ULONG_PTR)top_pdo & 0xFFFFFFFFu));
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_top_fdo", (ULONG)((ULONG_PTR)top_fdo & 0xFFFFFFFFu));
        off = mtn_prov_put(buf, sizeof(buf), off, "s_top_is_fdo", (top_pdo != NULL && top_pdo == g_bus) ? 1u : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_pdo_stack", (g_pdo != NULL) ? (ULONG)g_pdo->StackSize : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_fdo_stack", (g_bus != NULL) ? (ULONG)g_bus->StackSize : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_pdo_type", (g_pdo != NULL) ? (ULONG)g_pdo->DeviceType : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_fdo_type", (g_bus != NULL) ? (ULONG)g_bus->DeviceType : 0u);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_fdo_init", (g_bus != NULL && (g_bus->Flags & DO_DEVICE_INITIALIZING)) ? 1u : 0u);
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_gdo_rc", g_gdo_rc);
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_gdo_dev", g_gdo_devlo);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_gdo_is_fdo", (g_gdo_rc == 0 && g_gdo_devlo == (ULONG)((ULONG_PTR)g_bus & 0xFFFFFFFFu)) ? 1u : 0u);
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_dos_rc", g_dos_rc);
        off = mtn_prov_put_hex(buf, sizeof(buf), off, "s_dos_dev", g_dos_devlo);
        off = mtn_prov_put(buf, sizeof(buf), off, "s_dos_is_fdo", (g_dos_rc == 0 && g_dos_devlo == (ULONG)((ULONG_PTR)g_bus & 0xFFFFFFFFu)) ? 1u : 0u);
    }
    off = mtn_prov_put(buf, sizeof(buf), off, "unhandled_n", g_ioc_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "stage", g_stage);
    off = mtn_prov_put(buf, sizeof(buf), off, "mode", g_mode);
    off = mtn_prov_put(buf, sizeof(buf), off, "bus_ok", g_pd.bus_ok);
    off = mtn_prov_put(buf, sizeof(buf), off, "bus_via", g_pd.bus_via);
    off = mtn_prov_put(buf, sizeof(buf), off, "adddev_n", g_pd.adddev_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "adddev_rc", g_pd.adddev_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "start_n", g_pd.start_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "is_vol_dev", (be != NULL) ? (ULONG)be->is_vol_dev : 0xFFFFFFFFu);
    off = mtn_prov_put(buf, sizeof(buf), off, "has_disk", (be != NULL && be->disk != NULL) ? 1u : 0u);
    off = mtn_prov_put(buf, sizeof(buf), off, "arrived", (be != NULL) ? (ULONG)be->arrived : 0xFFFFFFFFu);
    off = mtn_prov_put(buf, sizeof(buf), off, "if_on", (be != NULL) ? (ULONG)be->if_on : 0xFFFFFFFFu);
    off = mtn_prov_put(buf, sizeof(buf), off, "enum_n", g_pd.enum_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "enum_rc", g_pd.enum_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "enum_part", g_pd.enum_part_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "enum_target", g_pd.enum_target_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "child_n", g_pd.child_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "if_ok", g_pd.if_ok_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "create_n", g_pd.create_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "pdo_io_n", g_pd.pdo_io_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "nomedia_n", g_pd.nomedia_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "nomedia_bus", g_pd.nomedia_bus);
    off = mtn_prov_put(buf, sizeof(buf), off, "nomedia_pdo", g_pd.nomedia_pdo);
    off = mtn_prov_put(buf, sizeof(buf), off, "nomedia_oth", g_pd.nomedia_oth);
    off = mtn_prov_put(buf, sizeof(buf), off, "rearrive_n", g_pd.rearrive_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_unans_n", g_pd.dc_unans_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_n", g_pd.e_null_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_pdo", g_pd.e_null_pdo);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_bus", g_pd.e_null_bus);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_oth", g_pd.e_null_other);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_maj", g_pd.e_null_major);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "e_null_cod", g_pd.e_null_code);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "e_null_dev", g_pd.e_null_devlo);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_typ", g_pd.e_null_devtype);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_stk", g_pd.e_null_stack);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_vpb", g_pd.e_null_vpb);
    off = mtn_prov_put(buf, sizeof(buf), off, "e_null_att", g_pd.e_null_att);
    off = mtn_prov_put(buf, sizeof(buf), off, "read_ok", g_pd.read_ok_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "read_rc", g_pd.read_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "write_unsup", g_pd.write_unsupported_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "pdo_prop_rc", g_pd.pdo_prop_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "pdo_rc", g_pd.pdo_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "arrive_n", g_pd.arrive_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "arrive_rc", g_pd.arrive_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "md_dev", g_pd.md_devname_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "md_uniq", g_pd.md_uniqid_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "md_link", g_pd.md_linkcreated_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "devname_len", g_pd.devname_len);
    off = mtn_prov_put(buf, sizeof(buf), off, "diskno", (be != NULL) ? be->diskno : 0xFFFFFFFFu);
    off = mtn_prov_put(buf, sizeof(buf), off, "diskno_rc", g_pd.diskno_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "read_n", g_pd.read_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "write_n", g_pd.write_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "write_ok", g_pd.write_ok_n);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "write_rc", g_pd.write_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "read_n", g_pd.read_n);
    off = mtn_prov_put(buf, sizeof(buf), off, "read_ok", g_pd.read_ok_n);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "read_rc", g_pd.read_rc);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_n", g_pd.dc_n);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "id0", g_id_words[0]);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "id1", g_id_words[1]);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "id2", g_id_words[2]);
    off = mtn_prov_put_hex(buf, sizeof(buf), off, "id3", g_id_words[3]);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_role0", g_pd.dc_role[0]);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_role1", g_pd.dc_role[1]);
    off = mtn_prov_put(buf, sizeof(buf), off, "dc_role2", g_pd.dc_role[2]);

    {
        ULONG k;
        for (k = 0; k < g_ioc_n && k < MTN_PROV_IOC_MAX && off < sizeof(buf) - 40; k++) {
            off = mtn_prov_put_hex(buf, sizeof(buf), off, "ioc", g_ioc_code[k]);
            off = mtn_prov_put(buf, sizeof(buf), off, "  in", g_ioc_in[k]);
            off = mtn_prov_put(buf, sizeof(buf), off, "  out", g_ioc_out[k]);
            off = mtn_prov_put(buf, sizeof(buf), off, "  role", g_ioc_role[k]);
        }
    }

    RtlInitUnicodeString(&name, L"\\??\\C:\\mtnprov-diag.txt");
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &oa, &iosb, NULL,
                      FILE_ATTRIBUTE_NORMAL, 0, FILE_OVERWRITE_IF,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) return;
    (VOID)ZwWriteFile(h, NULL, NULL, NULL, &iosb, buf, off, NULL, NULL);
    ZwClose(h);
}

/* --------------------------------------------------------- 运行期 stage 设置 */
/* 只改 g_stage：stage 的行为都在 tick/枚举/START 里按 g_stage 现读，
 * 所以运行期切档不需要重载驱动（sc stop 在我们这套服务上不可靠，见现场记录）。 */
VOID mtn_prov_set_stage(ULONG stage)
{
    if (stage < 1 || stage > 4) return;
    g_stage = stage;
    g_pd.stage = stage;
}

VOID mtn_prov_set_pnp_mask(ULONG mask) { g_pnp_mask = mask & 0xF; }
ULONG mtn_prov_get_pnp_mask(VOID) { return g_pnp_mask; }

/* AddDevice 走的是哪条路：靠 PDO 的 HardwareID 判（ROOT\MTNPROV = 自报，
 * ROOT\MTNBUS = INF 安装时建的 devnode）。两种都会到 AddDevice，但判据要能分开。 */
static BOOLEAN mtn_prov_wcsistr(const WCHAR *hay, const WCHAR *needle)
{
    ULONG i, j;
    if (hay == NULL || needle == NULL) return FALSE;
    for (i = 0; hay[i] != 0; i++) {
        for (j = 0; needle[j] != 0; j++) {
            WCHAR a = hay[i + j], b = needle[j];
            if (a >= L'a' && a <= L'z') a = (WCHAR)(a - 32);
            if (b >= L'a' && b <= L'z') b = (WCHAR)(b - 32);
            if (a != b) break;
        }
        if (needle[j] == 0) return TRUE;
    }
    return FALSE;
}

static ULONG mtn_prov_add_path(PDEVICE_OBJECT pdo)
{
    WCHAR buf[256];
    ULONG len = 0;
    NTSTATUS st;

    RtlZeroMemory(buf, sizeof(buf));
    st = IoGetDeviceProperty(pdo, DevicePropertyHardwareID, sizeof(buf) - sizeof(WCHAR),
                             buf, &len);
    if (!NT_SUCCESS(st)) return 0;
    buf[RTL_NUMBER_OF(buf) - 1] = 0;
    if (mtn_prov_wcsistr(buf, L"MTNPROV")) return 1;
    if (mtn_prov_wcsistr(buf, L"MTNBUS")) return 2;
    return 0;
}


/* --------------------------------------------------------------- MountMgr 宣告
 * 为什么要走"到达通知"而不是只靠接口：
 *   接口（GUID_DEVINTERFACE_VOLUME）那条路要求 devnode **已启动**。我们的 child devnode
 *   没有 INF 绑驱动 ⇒ CM_PROB_FAILED_INSTALL ⇒ 设备打不开 ⇒ MountMgr 连 CREATE 都发不进来
 *   （本轮实测：if_ok_n=1 但 create_n=0 / dc_n=0）。
 *   IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION 是**按设备名**打开目标的（不查 devnode 状态），
 *   MountMgr 收到后自己发 MOUNTDEV 的 DEVICE_NAME / UNIQUE_ID / SUGGESTED_LINK_NAME 三问，
 *   然后建 \??\Volume{GUID} 并分配盘符 —— 这正是虚拟卷驱动的标准发布口。
 * 输入是 MOUNTMGR_TARGET_NAME { USHORT DeviceNameLength; WCHAR DeviceName[1]; }，
 * DeviceName **不带** \??\ 前缀（就是 \Device\... 本体名）。 */
#ifndef MOUNTMGRCONTROLTYPE
#define MOUNTMGRCONTROLTYPE ((ULONG)'m')
#endif
#ifndef IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION
#define IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION \
    CTL_CODE(MOUNTMGRCONTROLTYPE, 3, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
typedef struct mtn_mountmgr_target {
    USHORT DeviceNameLength;
    WCHAR  DeviceName[1];
} mtn_mountmgr_target_t;

static NTSTATUS mtn_prov_arrive(mtn_prov_ext_t *e)
{
    UNICODE_STRING mgr;
    PFILE_OBJECT fo = NULL;
    PDEVICE_OBJECT mdev = NULL;
    mtn_mountmgr_target_t *tn;
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    ULONG len;
    NTSTATUS st;

    if (e == NULL || e->devname_us.Length == 0) return STATUS_INVALID_PARAMETER;
    /* 两路都试：\Device\MountPointManager 是设备本体名，\??\MountPointManager 是 DOS 链接。
     * 本轮实测第一路回 0xC000000E（STATUS_NO_SUCH_DEVICE），所以把第二路也记下来当证据。 */
    RtlInitUnicodeString(&mgr, L"\\Device\\MountPointManager");
    st = IoGetDeviceObjectPointer(&mgr, FILE_READ_ATTRIBUTES, &fo, &mdev);
    if (!NT_SUCCESS(st) || mdev == NULL) {
        g_pd.arrive_rc2 = (ULONG)st;
        RtlInitUnicodeString(&mgr, L"\\??\\MountPointManager");
        fo = NULL; mdev = NULL;
        st = IoGetDeviceObjectPointer(&mgr, FILE_READ_ATTRIBUTES, &fo, &mdev);
        if (!NT_SUCCESS(st) || mdev == NULL) return st;
    }

    len = (ULONG)FIELD_OFFSET(mtn_mountmgr_target_t, DeviceName) + e->devname_us.Length;
    tn = (mtn_mountmgr_target_t *)ExAllocatePoolWithTag(PagedPool, len, MTN_PROV_TAG);
    if (tn == NULL) { ObDereferenceObject(fo); return STATUS_INSUFFICIENT_RESOURCES; }
    RtlZeroMemory(tn, len);
    tn->DeviceNameLength = e->devname_us.Length;
    RtlCopyMemory(tn->DeviceName, e->devname_us.Buffer, e->devname_us.Length);

    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION,
                                        mdev, tn, len, NULL, 0, FALSE, &ev, &iosb);
    if (irp == NULL) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        st = IoCallDriver(mdev, irp);
        if (st == STATUS_PENDING) {
            (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            st = iosb.Status;
        }
    }
    ExFreePool(tn);
    ObDereferenceObject(fo);
    return st;
}

/* ---------------------------------------------------------------- bus 建设 */
/* 把 bus FDO 建在**有 devnode 的 PDO** 上。via: 1=root 根 PDO, 2=上报 PDO（兜底） */
static NTSTATUS mtn_prov_bus_build(PDEVICE_OBJECT pdo, ULONG via)
{
    NTSTATUS st;
    PDEVICE_OBJECT fdo = NULL;
    mtn_prov_ext_t *be;

    if (g_drv == NULL || pdo == NULL) return STATUS_INVALID_PARAMETER;
    if (g_pdo != NULL) return STATUS_DEVICE_BUSY;

    /* ★A 形状（ProvMode=1）：FDO 起一个**稳定可解析**的名字。
     *   为什么必须：MountMgr 拿我们答的 QUERY_DEVICE_NAME 去 IoGetDeviceObjectPointer；
     *   原来答的是 PDO 的 PnP 自动名（\Device\NTPNP_* / \Device\0000xx），MountMgr 打不开
     *   ⇒ 到达通知回 0xC0000034（STATUS_OBJECT_NAME_NOT_FOUND）。换成我们自己的名字后，
     *   打开会落在栈顶（本 FDO），CREATE / 三问 / READ 都能到我们这里。
     *   名字要唯一（重载会撞名）：先试固定名，冲突再带装载序号。 */
    WCHAR usedname[48];      /* ★创建时用的那个名字，原样保留（不再事后重算） */
    ULONG usedcch = 0;

    if (g_mode == 1) {
        UNICODE_STRING vname;
        WCHAR vbuf[48];
        NTSTATUS cst;
        RtlZeroMemory(vbuf, sizeof(vbuf));
        RtlInitUnicodeString(&vname, L"\\Device\\MtnVol0");
        cst = IoCreateDevice(g_drv, sizeof(mtn_prov_ext_t), &vname, FILE_DEVICE_DISK,
                             FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
        if (cst == STATUS_OBJECT_NAME_COLLISION) {
            RtlZeroMemory(vbuf, sizeof(vbuf));
            (VOID)RtlStringCchPrintfW(vbuf, RTL_NUMBER_OF(vbuf), L"\\Device\\MtnVol0_%u", g_name_gen);
            vname.Buffer = vbuf;
            vname.Length = (USHORT)(wcslen(vbuf) * sizeof(WCHAR));
            vname.MaximumLength = (USHORT)sizeof(vbuf);
            cst = IoCreateDevice(g_drv, sizeof(mtn_prov_ext_t), &vname, FILE_DEVICE_DISK,
                                 FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
        }
        st = cst;
        if (NT_SUCCESS(cst)) {
            /* ★名字只在这里定一次：后面所有"答给 MountMgr 的名字"都用它。
             *   原来在发布阶段用 IoGetDeviceObjectPointer 重新验一遍、验不过就上报
             *   "\Device\MtnVol0_<gen>" —— 那个名字从来没被创建过 ⇒ MountMgr
             *   打开必回 C0000034（devname_len=42 就是这条分支）。 */
            usedcch = (ULONG)(vname.Length / sizeof(WCHAR));
            RtlZeroMemory(usedname, sizeof(usedname));
            RtlCopyMemory(usedname, vname.Buffer, vname.Length);
            usedname[usedcch] = 0;
        }
    } else {
        /* B 形状：DeviceType 跟 PDO 一致（IoReportDetectedDevice 给的是 CONTROLLER=4；
         * 用 BUS_EXTENDER 属于自造类型，PnP 不认识）。 */
        st = IoCreateDevice(g_drv, sizeof(mtn_prov_ext_t), NULL, pdo->DeviceType,
                            FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    }
    if (!NT_SUCCESS(st)) { g_pd.last_nt = (ULONG)st; return st; }

    be = mtn_prov_ext(fdo);
    RtlZeroMemory(be, sizeof(*be));
    be->self = fdo;
    be->is_bus = TRUE;
    be->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (be->lower == NULL) {
        IoDeleteDevice(fdo);
        return STATUS_DEVICE_NOT_READY;
    }
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    g_pdo = pdo;
    g_bus = fdo;
    g_pd.bus_ok = 1;
    g_pd.bus_via = via;
    mtn_prov_dump("bus_built");

    if (g_mode == 1) {
        /* ★A 形状的关键：IO 管理器只对**卷类设备**（FILE_DEVICE_DISK 等）建 VPB、走挂载判定。
         *   IoReportDetectedDevice 给的是 CONTROLLER(4)，不改成 DISK 就永远不会有 MOUNT_VOLUME。 */
        /* 答给 MountMgr 的卷名 = 刚才 IoCreateDevice 用的那个名字（不是 PDO 自动名）。
         * 与上面的取名规则逐字一致：固定名优先，撞名才带装载序号。 */
        ULONG cch;
        fdo->DeviceType = FILE_DEVICE_DISK;
        pdo->DeviceType = FILE_DEVICE_DISK;
        be->is_vol_dev = TRUE;
        {
            /* ★直接用创建时那个名字。**不再**在发布路径里调 IoGetDeviceObjectPointer /
             *   ObQueryNameString —— 实测：在 PnP 正在处理我们自己的 START/重配时做对象
             *   管理器操作，热插那一下会把整机挂死（two 次复现）。 */
            cch = usedcch;
            RtlZeroMemory(be->devname, sizeof(be->devname));
            if (cch > 0 && cch * sizeof(WCHAR) < sizeof(be->devname)) {
                RtlCopyMemory(be->devname, usedname, cch * sizeof(WCHAR));
            }
            be->devname[cch] = 0;
            be->devname_us.Buffer = be->devname;
            be->devname_us.Length = (USHORT)(cch * sizeof(WCHAR));
            be->devname_us.MaximumLength = (USHORT)sizeof(be->devname);
            g_pd.devname_len = (ULONG)be->devname_us.Length;
        }
    }

    /* stage 1：只验「这个 devnode 能不能注册接口」——私有 GUID，不惊动 MountMgr。 */
    if (g_stage == 1) {
        st = IoRegisterDeviceInterface(pdo, &MTN_GUID_PROV_PROBE, NULL, &g_probe_if);
        g_pd.bus_if_rc = (ULONG)st;
        if (NT_SUCCESS(st)) {
            st = IoSetDeviceInterfaceState(&g_probe_if, TRUE);
            g_pd.bus_if_on_rc = (ULONG)st;
        }
    }
    return STATUS_SUCCESS;
}


/* A 形状的发布：接口注册在**根 PDO**（有 devnode，且它是 started 的），
 * 三问由我们在这台设备的 FDO 上答（MountMgr 打开接口符号名时解析到栈顶 = 我们的 FDO）。 */
static NTSTATUS mtn_prov_vol_publish(mtn_prov_ext_t *be)
{
    NTSTATUS st;

    if (be == NULL || g_pdo == NULL || be->devname_us.Length == 0) return STATUS_INVALID_PARAMETER;
    if (!be->if_on) {
        if (be->ifname.Buffer == NULL) {
            st = IoRegisterDeviceInterface(g_pdo, &MTN_GUID_MOUNTDEV_MOUNTED, NULL, &be->ifname);
            g_pd.if_rc = (ULONG)st;
            if (!NT_SUCCESS(st)) { RtlZeroMemory(&be->ifname, sizeof(be->ifname)); return st; }
        }
        st = IoSetDeviceInterfaceState(&be->ifname, TRUE);
        g_pd.if_on_rc = (ULONG)st;
        if (NT_SUCCESS(st)) { be->if_on = TRUE; InterlockedIncrement((volatile LONG *)&g_pd.if_ok_n); }
    }
    if (!be->arrived) {
        be->arrive_rc = (ULONG)mtn_prov_arrive(be);
        be->arrived = TRUE;
        InterlockedIncrement((volatile LONG *)&g_pd.arrive_n);
        g_pd.arrive_rc = be->arrive_rc;
    }
    return STATUS_SUCCESS;
}


typedef struct mtn_length_info { LARGE_INTEGER Length; } mtn_length_info_t;
typedef struct mtn_disk_extent { ULONG DiskNumber; LARGE_INTEGER StartingOffset; LARGE_INTEGER ExtentLength; } mtn_disk_extent_t;
typedef struct mtn_vol_extents { ULONG NumberOfDiskExtents; mtn_disk_extent_t Extents[1]; } mtn_vol_extents_t;
typedef struct mtn_storage_devnum { ULONG DeviceType; ULONG DeviceNumber; ULONG PartitionNumber; } mtn_storage_devnum_t;
#ifndef IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS
#define IOCTL_VOLUME_BASE 0x00000056
#define IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS CTL_CODE(IOCTL_VOLUME_BASE, 0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef IOCTL_STORAGE_GET_DEVICE_NUMBER
#define IOCTL_STORAGE_BASE 0x0000002D
#define IOCTL_STORAGE_GET_DEVICE_NUMBER CTL_CODE(IOCTL_STORAGE_BASE, 0x0420, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef IOCTL_DISK_GET_LENGTH_INFO
#define IOCTL_DISK_GET_LENGTH_INFO CTL_CODE(IOCTL_DISK_BASE, 0x0017, METHOD_BUFFERED, FILE_READ_ACCESS)
#endif
#ifndef IOCTL_DISK_GET_DRIVE_GEOMETRY
#define IOCTL_DISK_GET_DRIVE_GEOMETRY CTL_CODE(IOCTL_DISK_BASE, 0x0000, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef IOCTL_DISK_GET_PARTITION_INFO_EX
#define IOCTL_DISK_GET_PARTITION_INFO_EX CTL_CODE(IOCTL_DISK_BASE, 0x0012, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
#ifndef IOCTL_DISK_GET_DRIVE_GEOMETRY_EX
#define IOCTL_DISK_GET_DRIVE_GEOMETRY_EX CTL_CODE(IOCTL_DISK_BASE, 0x0028, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

/* 取目标磁盘号（extent/设备号 IOCTL 要它）。失败返回 0xFFFFFFFF 并记 rc。 */
static ULONG mtn_prov_query_diskno(PDEVICE_OBJECT dev)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;
    mtn_storage_devnum_t dn;

    if (dev == NULL) return 0xFFFFFFFFu;
    RtlZeroMemory(&dn, sizeof(dn));
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(IOCTL_STORAGE_GET_DEVICE_NUMBER, dev, NULL, 0,
                                        &dn, sizeof(dn), FALSE, &ev, &iosb);
    if (irp == NULL) return 0xFFFFFFFFu;
    st = IoCallDriver(dev, irp);
    if (st == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    g_pd.diskno_rc = (ULONG)st;
    if (!NT_SUCCESS(st)) return 0xFFFFFFFFu;
    return dn.DeviceNumber;
}

/* ------------------------------------------------------------ 分区枚举/建卷 */
static VOID mtn_prov_devname(WCHAR *buf, ULONG cch, ULONG idx)
{
    (VOID)RtlStringCchPrintfW(buf, cch, L"\\Device\\MtnVol%u_%u", g_name_gen, idx);
}

/* child PDO = 卷设备本体：FILE_DEVICE_DISK、带稳定名字、持有磁盘 PDO 借用指针。 */
static NTSTATUS mtn_prov_mk_child(PDEVICE_OBJECT disk, PPARTITION_INFORMATION_EX pe,
                                  ULONG ptype, PDEVICE_OBJECT *out)
{
    PDEVICE_OBJECT pdo = NULL;
    mtn_prov_ext_t *ce;
    UNICODE_STRING nm;
    WCHAR nbuf[64];
    NTSTATUS st;
    KIRQL irql;
    ULONG cch;

    *out = NULL;
    mtn_prov_devname(nbuf, RTL_NUMBER_OF(nbuf), pe->PartitionNumber);
    cch = (ULONG)wcslen(nbuf);
    nm.Buffer = nbuf;
    nm.Length = (USHORT)(cch * sizeof(WCHAR));
    nm.MaximumLength = (USHORT)sizeof(nbuf);

    /* 显式名字：MountMgr 建的 \??\Volume{GUID} 要以它为目标，打开时由 I/O 管理器
     * 解析到栈顶；自动生成名不能作为持久链接目标（StFS 现场结论）。 */
    st = IoCreateDevice(g_drv, sizeof(mtn_prov_ext_t), &nm, FILE_DEVICE_DISK,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &pdo);
    if (!NT_SUCCESS(st)) return st;

    ce = mtn_prov_ext(pdo);
    RtlZeroMemory(ce, sizeof(*ce));
    ce->self = pdo;
    ce->is_child = TRUE;
    ce->disk = disk;
    ce->partition = pe->PartitionNumber;
    ce->part_type = ptype;
    ce->start = pe->StartingOffset;
    ce->length = pe->PartitionLength;
    RtlCopyMemory(ce->devname, nbuf, (cch + 1) * sizeof(WCHAR));
    ce->devname_us.Buffer = ce->devname;
    ce->devname_us.Length = (USHORT)(cch * sizeof(WCHAR));
    ce->devname_us.MaximumLength = (USHORT)sizeof(ce->devname);

    pdo->Flags |= DO_BUS_ENUMERATED_DEVICE;   /* 这是 bus 枚举出来的 PDO */
    pdo->Flags |= DO_DIRECT_IO;               /* 与磁盘一致：probe/FSD 走 MDL */
    pdo->DeviceType = FILE_DEVICE_DISK;
    pdo->SectorSize = disk->SectorSize;
    pdo->AlignmentRequirement = disk->AlignmentRequirement;
    pdo->StackSize = (UCHAR)(disk->StackSize + 1);
    /* bus 枚举的 PDO 在交给 PnP 之前必须清 DO_DEVICE_INITIALIZING */
    pdo->Flags &= ~DO_DEVICE_INITIALIZING;

    KeAcquireSpinLock(&g_lock, &irql);
    InsertTailList(&g_children, &ce->link);
    KeReleaseSpinLock(&g_lock, irql);
    InterlockedIncrement((volatile LONG *)&g_pd.child_n);
    *out = pdo;
    return STATUS_SUCCESS;
}

/* 卷 FDO：只有 PnP 真的为 child 调了 AddDevice 时才建（有 INF 绑到 child 的情形）。
 * 没有它也能工作 —— child PDO 自己就是卷设备；有它时它只是在栈顶多一层透传。 */
static NTSTATUS mtn_prov_mk_vol_fdo(PDEVICE_OBJECT child)
{
    PDEVICE_OBJECT fdo = NULL;
    mtn_prov_ext_t *ce = mtn_prov_ext(child), *ve;
    NTSTATUS st;

    if (ce == NULL || !ce->is_child) return STATUS_INVALID_PARAMETER;
    st = IoCreateDevice(g_drv, sizeof(mtn_prov_ext_t), NULL, FILE_DEVICE_DISK,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    ve = mtn_prov_ext(fdo);
    RtlZeroMemory(ve, sizeof(*ve));
    ve->self = fdo;
    ve->is_vol = TRUE;
    ve->disk = ce->disk;
    ve->partition = ce->partition;
    ve->start = ce->start;
    ve->length = ce->length;
    RtlCopyMemory(ve->devname, ce->devname, sizeof(ve->devname));
    ve->devname_us.Buffer = ve->devname;
    ve->devname_us.Length = ce->devname_us.Length;
    ve->devname_us.MaximumLength = (USHORT)sizeof(ve->devname);

    ve->lower = IoAttachDeviceToDeviceStack(fdo, child);
    if (ve->lower == NULL) { IoDeleteDevice(fdo); return STATUS_DEVICE_NOT_READY; }
    fdo->Flags |= (child->Flags & (DO_DIRECT_IO | DO_BUFFERED_IO));
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}


/* --------------------------------------------------- 拿"物理磁盘 PDO"
 * 为什么必须：点火线程给的 IoGetDeviceObjectPointer 结果是**栈顶设备**（disk FDO），
 * 而 IoReadPartitionTableEx 要求传**物理磁盘 PDO**。把栈顶设备喂给存储栈的布局查询，
 * 现场就是 SYSTEM_SERVICE_EXCEPTION / CLASSNP.SYS（stage4 + 热插必现）。
 * 做法：IoGetDeviceProperty(DevicePropertyPhysicalDeviceObjectName) 取 PDO 名字，
 * 再 IoGetDeviceObjectPointer 打开它，自己拿一份引用（file object 的引用随即放掉）。 */
static PDEVICE_OBJECT mtn_prov_resolve_pdo(PDEVICE_OBJECT dev)
{
    WCHAR buf[256];
    UNICODE_STRING nm;
    ULONG len = 0;
    PFILE_OBJECT fo = NULL;
    PDEVICE_OBJECT pdo = NULL;
    NTSTATUS st;

    if (dev == NULL) return NULL;
    RtlZeroMemory(buf, sizeof(buf));
    st = IoGetDeviceProperty(dev, DevicePropertyPhysicalDeviceObjectName,
                             sizeof(buf) - sizeof(WCHAR), buf, &len);
    g_pd.pdo_prop_rc = (ULONG)st;
    if (!NT_SUCCESS(st) || len < sizeof(WCHAR)) return NULL;
    buf[RTL_NUMBER_OF(buf) - 1] = 0;
    nm.Buffer = buf;
    nm.Length = (USHORT)min((SIZE_T)len, (SIZE_T)sizeof(buf) - sizeof(WCHAR));
    nm.MaximumLength = (USHORT)sizeof(buf);
    st = IoGetDeviceObjectPointer(&nm, FILE_READ_ATTRIBUTES, &fo, &pdo);
    g_pd.pdo_rc = (ULONG)st;
    if (!NT_SUCCESS(st) || pdo == NULL) {
        if (fo != NULL) ObDereferenceObject(fo);
        return NULL;
    }
    ObReferenceObject(pdo);       /* 我们自己持一份，file object 的还掉 */
    ObDereferenceObject(fo);
    return pdo;
}

static NTSTATUS mtn_prov_enum_disk(PDEVICE_OBJECT disk, PDEVICE_OBJECT pdo)
{
    PDRIVE_LAYOUT_INFORMATION_EX dl = NULL;
    NTSTATUS st;
    ULONG i, targets = 0, made = 0;

    InterlockedIncrement((volatile LONG *)&g_pd.enum_n);
    /* ★ 用 PDO 读分区表（栈顶设备会让 CLASSNP 崩，见 mtn_prov_resolve_pdo 的注释）。 */
    st = IoReadPartitionTableEx(pdo != NULL ? pdo : disk, &dl);
    g_pd.enum_rc = (ULONG)st;
    if (!NT_SUCCESS(st) || dl == NULL) return st;

    g_pd.enum_part_n = dl->PartitionCount;
    for (i = 0; i < dl->PartitionCount; i++) {
        PPARTITION_INFORMATION_EX pe = &dl->PartitionEntry[i];
        ULONG ptype = (dl->PartitionStyle == PARTITION_STYLE_MBR) ? pe->Mbr.PartitionType : 0x07;
        if (pe->PartitionLength.QuadPart == 0) continue;
        if (ptype == MTN_PROV_PART_TYPE) targets++;
    }
    g_pd.enum_target_n = targets;
    if (targets == 0) { ExFreePool(dl); return STATUS_NOT_FOUND; }

    if (g_mode == 1) {
        /* A 形状：不做 children，直接把第一个目标分区挂到 bus FDO 上当卷内容。 */
        mtn_prov_ext_t *be = mtn_prov_ext(g_bus);
        BOOLEAN adopted = FALSE;
        ObReferenceObject(disk);
        g_disk = disk;
        for (i = 0; i < dl->PartitionCount; i++) {
            PPARTITION_INFORMATION_EX pe = &dl->PartitionEntry[i];
            ULONG ptype = (dl->PartitionStyle == PARTITION_STYLE_MBR) ? pe->Mbr.PartitionType : 0x07;
            if (pe->PartitionLength.QuadPart == 0 || ptype != MTN_PROV_PART_TYPE) continue;
            if (be != NULL) {
                be->disk = disk;          /* I/O 走向仍用栈顶（classpnp 的正常读路径） */
                be->disk_pdo = pdo;       /* 布局/几何类查询用它 */
                be->diskno = g_opt_diskno ? mtn_prov_query_diskno(pdo != NULL ? pdo : disk)
                                          : 0xFFFFFFFFu;
                be->start = pe->StartingOffset;
                be->length = pe->PartitionLength;
                be->partition = pe->PartitionNumber;
                be->part_type = ptype;
            }
            InterlockedIncrement((volatile LONG *)&g_pd.child_n);   /* 计数口径：已采纳的卷内容 */
            adopted = TRUE;
            break;
        }
        ExFreePool(dl);
        if (be != NULL) {
            NTSTATUS pst = mtn_prov_vol_publish(be);
            g_pd.invalidate_n = 0;   /* A 形状不做 BusRelations */
            mtn_prov_dump(NT_SUCCESS(pst) ? "publish_ok" : "publish_fail");
            /* ★③ 采纳分区之后**重新宣告一次**：让 MountMgr 在 disk 已就位时重新打开/三问/读盘。
             *   为什么要这一步：卷在装驱动时就发布过一次（那时 has_disk=0），Windows 试探读被我们
             *   按「无介质」拦下之后就不再来了（实测插盘后 read_n 仍是 0）。
             *   纪律：只重发到达通知，**不碰 IoSetDeviceInterfaceState**（接口已是 TRUE），
             *   **不加任何新的 dump 触发点**。 */
            /* 判据用「本次是否真的采纳了分区」（adopted），**不要**用 start/length != 0：
             * 现场出现过 start/length 读出 0（id2/id3 都是 0x0）但 child_n 已经涨的情况，
             * 那时按数值判断就把 rearrive 跳过了，MountMgr 因此从不重读（read_n 恒 0）。 */
            if (adopted) {
                be->arrived = 0;
                (VOID)mtn_prov_vol_publish(be);
                InterlockedIncrement((volatile LONG *)&g_pd.rearrive_n);
                /* 让「自开探针」重跑一次：rearrive 之后 MountMgr 会重建 D:/Volume{GUID}，
                 * 这时再开 \??\D: 与 \Device\MtnVol0 才有意义（首次 tick 时 D: 还不存在）。 */
                g_gdo_done = FALSE;
                /* rearrive 之后立刻落一次盘：否则 dump 文件永远停在 rearrive 之前的快照
                 * （这里在点火线程、PASSIVE、不在 I/O 路径上，写文件是安全的）。 */
                mtn_prov_dump("rearrive_done");
            }
        } else {
            mtn_prov_dump("publish_nobus");
        }
        return STATUS_SUCCESS;
    }

    /* 采纳这块盘：持一个引用，child PDO 转发要用（借用指针）。 */
    ObReferenceObject(disk);
    g_disk = disk;

    for (i = 0; i < dl->PartitionCount && made < MTN_PROV_MAX_CHILD; i++) {
        PPARTITION_INFORMATION_EX pe = &dl->PartitionEntry[i];
        ULONG ptype = (dl->PartitionStyle == PARTITION_STYLE_MBR) ? pe->Mbr.PartitionType : 0x07;
        PDEVICE_OBJECT child = NULL;
        if (pe->PartitionLength.QuadPart == 0) continue;
        if (ptype != MTN_PROV_PART_TYPE) continue;
        st = mtn_prov_mk_child(disk, pe, ptype, &child);
        if (NT_SUCCESS(st)) made++;
        else {
            InterlockedIncrement((volatile LONG *)&g_pd.child_fail_n);
            g_pd.last_nt = (ULONG)st;
        }
    }
    ExFreePool(dl);

    /* ★ 关键：第一个参数是**有 devnode 的 bus PDO**（根 PDO），不是 FDO、也不是磁盘 PDO。 */
    if (made > 0 && g_pdo != NULL) {
        IoInvalidateDeviceRelations(g_pdo, BusRelations);
        InterlockedIncrement((volatile LONG *)&g_pd.invalidate_n);
    }
    mtn_prov_dump("enum_done");
    return made > 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

/* --------------------------------------------------------------- BusRelations */
static NTSTATUS mtn_prov_answer_bus_rel(PDEVICE_OBJECT dev, PIRP Irp)
{
    PDEVICE_RELATIONS rel;
    PLIST_ENTRY le;
    ULONG n = 0, bytes;
    KIRQL irql;

    UNREFERENCED_PARAMETER(dev);
    KeAcquireSpinLock(&g_lock, &irql);
    for (le = g_children.Flink; le != &g_children; le = le->Flink) n++;
    KeReleaseSpinLock(&g_lock, irql);

    bytes = (ULONG)FIELD_OFFSET(DEVICE_RELATIONS, Objects) + n * (ULONG)sizeof(PDEVICE_OBJECT);
    rel = (PDEVICE_RELATIONS)ExAllocatePoolWithTag(PagedPool, bytes, MTN_PROV_TAG);
    if (rel == NULL) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(rel, bytes);
    KeAcquireSpinLock(&g_lock, &irql);
    for (le = g_children.Flink; le != &g_children && rel->Count < n; le = le->Flink) {
        mtn_prov_ext_t *ce = CONTAINING_RECORD(le, mtn_prov_ext_t, link);
        ObReferenceObject(ce->self);
        rel->Objects[rel->Count++] = ce->self;
    }
    KeReleaseSpinLock(&g_lock, irql);

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = (ULONG_PTR)rel;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}


/* ---------------------------------------------------- 卷的"有介质"最小集 IOCTL
 * 这不是锦上添花：MountMgr/volmgr 判断"这是个有介质的卷"要问长度/几何/区段/设备号，
 * 一个都不答它就既不读盘也不给盘符（现场：md_dev=195 而 read_n=0）。
 * 结构体在本文件内定义，避免依赖 ntddvol.h 的可见性；布局与 DDK 完全一致。 */

/* 返回 TRUE = 已应答（Irp 已由调用方完成） */
static BOOLEAN mtn_prov_vol_ioctl(mtn_prov_ext_t *e, PIRP Irp, ULONG code)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG have = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID out = Irp->AssociatedIrp.SystemBuffer;
    LONGLONG len = (e != NULL) ? e->length.QuadPart : 0;
    LARGE_INTEGER start;
    NTSTATUS st = STATUS_SUCCESS;

    if (e == NULL || out == NULL) return FALSE;
    start.QuadPart = (e != NULL) ? e->start.QuadPart : 0;

    switch (code) {
    case IOCTL_DISK_GET_LENGTH_INFO:
        if (!g_opt_volioctl && !g_opt_vollen) return FALSE;
        if (have < sizeof(mtn_length_info_t)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        ((mtn_length_info_t *)out)->Length.QuadPart = len;
        Irp->IoStatus.Information = sizeof(mtn_length_info_t);
        break;
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
        if (!g_opt_volioctl && !g_opt_volgeo) return FALSE;
        if (have < sizeof(DISK_GEOMETRY)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        {
            DISK_GEOMETRY *g = (DISK_GEOMETRY *)out;
            LONGLONG sec = len / 512;
            RtlZeroMemory(g, sizeof(*g));
            g->BytesPerSector = 512;
            g->SectorsPerTrack = 63;
            g->TracksPerCylinder = 255;
            g->MediaType = FixedMedia;
            g->Cylinders.QuadPart = (sec > 0) ? (sec / (63 * 255)) : 0;
        }
        Irp->IoStatus.Information = sizeof(DISK_GEOMETRY);
        break;
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
        if (!g_opt_volioctl && !g_opt_volgeo) return FALSE;
        if (have < sizeof(DISK_GEOMETRY_EX)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        {
            DISK_GEOMETRY_EX *gx = (DISK_GEOMETRY_EX *)out;
            LONGLONG sec = len / 512;
            RtlZeroMemory(gx, sizeof(*gx));
            gx->Geometry.BytesPerSector = 512;
            gx->Geometry.SectorsPerTrack = 63;
            gx->Geometry.TracksPerCylinder = 255;
            gx->Geometry.MediaType = FixedMedia;
            gx->Geometry.Cylinders.QuadPart = (sec > 0) ? (sec / (63 * 255)) : 0;
            gx->DiskSize.QuadPart = len;
        }
        Irp->IoStatus.Information = sizeof(DISK_GEOMETRY_EX);
        break;
    case IOCTL_DISK_GET_PARTITION_INFO_EX:
        if (!g_opt_volioctl && !g_opt_volpart) return FALSE;
        if (have < sizeof(PARTITION_INFORMATION_EX)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        {
            PARTITION_INFORMATION_EX *pi = (PARTITION_INFORMATION_EX *)out;
            RtlZeroMemory(pi, sizeof(*pi));
            pi->PartitionStyle = PARTITION_STYLE_MBR;
            pi->StartingOffset = start;
            pi->PartitionLength = e->length;
            pi->PartitionNumber = e->partition;
            pi->RewritePartition = FALSE;
            pi->Mbr.PartitionType = (UCHAR)e->part_type;
            pi->Mbr.RecognizedPartition = FALSE;
            pi->Mbr.HiddenSectors = 0;
        }
        Irp->IoStatus.Information = sizeof(PARTITION_INFORMATION_EX);
        break;
    case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
        if (!g_opt_volioctl && !g_opt_volext) return FALSE;
        if (have < sizeof(mtn_vol_extents_t)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        {
            mtn_vol_extents_t *ve = (mtn_vol_extents_t *)out;
            RtlZeroMemory(ve, sizeof(*ve));
            ve->NumberOfDiskExtents = 1;
            ve->Extents[0].DiskNumber = e->diskno;
            ve->Extents[0].StartingOffset = start;
            ve->Extents[0].ExtentLength.QuadPart = len;
        }
        Irp->IoStatus.Information = sizeof(mtn_vol_extents_t);
        break;
    case IOCTL_STORAGE_GET_DEVICE_NUMBER:
        if (!g_opt_volioctl && !g_opt_volstor) return FALSE;
        if (have < sizeof(mtn_storage_devnum_t)) { st = STATUS_BUFFER_TOO_SMALL; break; }
        {
            mtn_storage_devnum_t *dn = (mtn_storage_devnum_t *)out;
            dn->DeviceType = FILE_DEVICE_DISK;
            dn->DeviceNumber = e->diskno;
            dn->PartitionNumber = e->partition;
        }
        Irp->IoStatus.Information = sizeof(mtn_storage_devnum_t);
        break;
    default:
        return FALSE;
    }

    Irp->IoStatus.Status = st;
    if (!NT_SUCCESS(st)) Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return TRUE;
}

/* ------------------------------------------------------------- MOUNTDEV 三问 */
/* e 显式传入：根 PDO 上收到的 MOUNTDEV 查询要把应答面映射到 bus 扩展（见分派处注释）。 */
static NTSTATUS mtn_prov_mountdev(PDEVICE_OBJECT dev, PIRP Irp, ULONG code, mtn_prov_ext_t *e)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);

    switch (code) {
    case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME: {
        ULONG need = sizeof(USHORT) + (e != NULL ? e->devname_us.Length : 0);
        ULONG have = sp->Parameters.DeviceIoControl.OutputBufferLength;
        PMOUNTDEV_NAME out;

        if (e == NULL || e->devname_us.Length == 0) return STATUS_INVALID_DEVICE_REQUEST;
        if (have < need) {
            Irp->IoStatus.Information = need;
            return STATUS_BUFFER_OVERFLOW;    /* 告诉它需要多大，不能只回错码 */
        }
        out = (PMOUNTDEV_NAME)Irp->AssociatedIrp.SystemBuffer;
        if (out == NULL) return STATUS_INVALID_PARAMETER;
        out->NameLength = e->devname_us.Length;
        RtlCopyMemory(out->Name, e->devname_us.Buffer, e->devname_us.Length);
        Irp->IoStatus.Information = need;
        InterlockedIncrement((volatile LONG *)&g_pd.md_devname_n);
        return STATUS_SUCCESS;
    }
    case IOCTL_MOUNTDEV_QUERY_UNIQUE_ID: {
        /* 必须跨挂载稳定：固定前缀 + 分区起始/长度派生，不依赖内存地址。 */
        UCHAR id[16];
        ULONG need = sizeof(USHORT) + sizeof(id);
        ULONG have = sp->Parameters.DeviceIoControl.OutputBufferLength;
        PUCHAR out;

        if (have < need) { Irp->IoStatus.Information = need; return STATUS_BUFFER_OVERFLOW; }
        out = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;
        if (out == NULL) return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(id, "MTNVOL1", 8);
        if (e != NULL) {
            ULONG lo = (ULONG)(e->start.QuadPart / 4096);
            ULONG ln = (ULONG)(e->length.QuadPart / 4096);
            RtlCopyMemory(id + 8, &lo, 4);
            RtlCopyMemory(id + 12, &ln, 4);
        } else {
            RtlZeroMemory(id + 8, 8);
        }
        *(USHORT *)out = (USHORT)sizeof(id);
        RtlCopyMemory(out + sizeof(USHORT), id, sizeof(id));
        RtlCopyMemory(g_id_words, id, sizeof(g_id_words));   /* b) 记下答出去的 ID */
        Irp->IoStatus.Information = need;
        InterlockedIncrement((volatile LONG *)&g_pd.md_uniqid_n);
        return STATUS_SUCCESS;
    }
    case IOCTL_MOUNTDEV_LINK_CREATED:
        /* ★ 外部事实：MountMgr 真的替我们建好了 \??\Volume{GUID}。 */
        InterlockedIncrement((volatile LONG *)&g_pd.md_linkcreated_n);
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}


/* ------------------------------------------------- 同步读（A 形状的读骨架）
 * ⚠️ 这是**读骨架**，不是最终转发层。
 *    最终转发层要用 IoAllocateIrp(disk->StackSize, FALSE) + 抄 stack 参数 + 完成例程回填原 IRP，
 *    WRITE 也走那条（本函数只读）。现在用同步读是为了绕开"IRP 栈层数不够"那个崩点：
 *    直接把 READ 变成"从 PDO 读进 bounce buffer，再拷给调用方"。
 * 为什么要 bounce：目标设备要求扇区对齐（IoBuildSynchronousFsdRequest 的长度/偏移必须整扇区）。 */
static NTSTATUS mtn_prov_read_sync(PDEVICE_OBJECT tgt, ULONGLONG off, PVOID buf, ULONG len)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;
    LARGE_INTEGER lo;
    ULONG ssz, rnd, delta;
    ULONGLONG aligned;
    PUCHAR raw, abuf;
    uintptr_t a;

    if (tgt == NULL || buf == NULL || len == 0) return STATUS_INVALID_PARAMETER;
    ssz = tgt->SectorSize ? tgt->SectorSize : 512;
    aligned = off - (off % ssz);
    delta = (ULONG)(off - aligned);
    rnd = (ULONG)(((delta + len + ssz - 1) / ssz) * ssz);

    raw = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, rnd + ssz, MTN_PROV_TAG);
    if (raw == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    a = ((uintptr_t)raw + (ssz - 1)) & ~(uintptr_t)(ssz - 1);
    abuf = (PUCHAR)a;

    KeInitializeEvent(&ev, SynchronizationEvent, FALSE);
    lo.QuadPart = (LONGLONG)aligned;
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, tgt, abuf, rnd, &lo, &ev, &iosb);
    if (irp == NULL) {
        ExFreePoolWithTag(raw, MTN_PROV_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    st = IoCallDriver(tgt, irp);
    if (st == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    if (NT_SUCCESS(st)) RtlCopyMemory(buf, abuf + delta, len);
    ExFreePoolWithTag(raw, MTN_PROV_TAG);
    return st;
}

/* 同步写（读骨架的写半边）：整扇区对齐 + 首尾部分扇区先读后写（read-modify-write），
 * 避免把相邻数据写坏。语义与 mtn_prov_read_sync 对称。 */
static NTSTATUS mtn_prov_write_sync(PDEVICE_OBJECT tgt, ULONGLONG off, PVOID buf, ULONG len)
{
    KEVENT ev;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS st;
    LARGE_INTEGER lo;
    ULONG ssz, rnd, delta;
    ULONGLONG aligned;
    PUCHAR raw, abuf;
    uintptr_t a;

    if (tgt == NULL || buf == NULL || len == 0) return STATUS_INVALID_PARAMETER;
    ssz = tgt->SectorSize ? tgt->SectorSize : 512;
    aligned = off - (off % ssz);
    delta = (ULONG)(off - aligned);
    rnd = (ULONG)(((delta + len + ssz - 1) / ssz) * ssz);

    raw = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, rnd + ssz, MTN_PROV_TAG);
    if (raw == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    a = ((uintptr_t)raw + (ssz - 1)) & ~(uintptr_t)(ssz - 1);
    abuf = (PUCHAR)a;

    /* 首尾不对齐时先读回来，保住部分扇区里的原有内容 */
    if (delta != 0 || rnd != len) {
        KeInitializeEvent(&ev, SynchronizationEvent, FALSE);
        lo.QuadPart = (LONGLONG)aligned;
        irp = IoBuildSynchronousFsdRequest(IRP_MJ_READ, tgt, abuf, rnd, &lo, &ev, &iosb);
        if (irp == NULL) { ExFreePoolWithTag(raw, MTN_PROV_TAG); return STATUS_INSUFFICIENT_RESOURCES; }
        st = IoCallDriver(tgt, irp);
        if (st == STATUS_PENDING) {
            (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
            st = iosb.Status;
        }
        if (!NT_SUCCESS(st)) { ExFreePoolWithTag(raw, MTN_PROV_TAG); return st; }
    }

    RtlCopyMemory(abuf + delta, buf, len);

    KeInitializeEvent(&ev, SynchronizationEvent, FALSE);
    lo.QuadPart = (LONGLONG)aligned;
    irp = IoBuildSynchronousFsdRequest(IRP_MJ_WRITE, tgt, abuf, rnd, &lo, &ev, &iosb);
    if (irp == NULL) { ExFreePoolWithTag(raw, MTN_PROV_TAG); return STATUS_INSUFFICIENT_RESOURCES; }
    st = IoCallDriver(tgt, irp);
    if (st == STATUS_PENDING) {
        (VOID)KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = iosb.Status;
    }
    ExFreePoolWithTag(raw, MTN_PROV_TAG);
    return st;
}

/* -------------------------------------------------------------- I/O 转发面 */
static NTSTATUS mtn_prov_forward(PDEVICE_OBJECT dev, PIRP Irp)
{
    mtn_prov_ext_t *e = mtn_prov_ext(dev);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);

    if (e == NULL) {
        /* ★ 认不出这个设备：以前这里静默回错、一点痕迹都没有（用户态读 \.\D: 恒 err=1，
         *   而 read_n 不涨，很可能就落在这一支）。现在分类计数 + 记最近一次的 major/code，
         *   由点火线程写进 dump。仍然**只计数，不写盘**。 */
        ULONG mj = sp->MajorFunction;
        ULONG cd = 0;
        if (mj == IRP_MJ_DEVICE_CONTROL) {
            cd = sp->Parameters.DeviceIoControl.IoControlCode;
        } else if (mj == IRP_MJ_PNP) {
            cd = sp->MinorFunction;
        } else if (mj == IRP_MJ_READ || mj == IRP_MJ_WRITE) {
            cd = sp->Parameters.Read.Length;
        }
        InterlockedIncrement((volatile LONG *)&g_pd.e_null_n);
        if (dev == g_pdo) InterlockedIncrement((volatile LONG *)&g_pd.e_null_pdo);
        else if (dev == g_bus) InterlockedIncrement((volatile LONG *)&g_pd.e_null_bus);
        else InterlockedIncrement((volatile LONG *)&g_pd.e_null_other);
        g_pd.e_null_major = mj;
        g_pd.e_null_code = cd;
        g_pd.e_null_devlo = (ULONG)((ULONG_PTR)dev & 0xFFFFFFFFu);
        g_pd.e_null_devtype = (ULONG)dev->DeviceType;
        g_pd.e_null_stack = (ULONG)dev->StackSize;
        g_pd.e_null_vpb = (dev->Vpb != NULL) ? 1u : 0u;
        g_pd.e_null_att = (dev->AttachedDevice != NULL) ? 1u : 0u;
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    /* ★ 读骨架（见 mtn_prov_read_sync 的注释）：READ 同步读到 PDO 再拷回调用方；
     *   WRITE 如实回 INVALID_DEVICE_REQUEST 并计数 —— 这是**临时边界**，
     *   最终实现是 IoAllocateIrp(disk->StackSize) 的标准转发（READ/WRITE 都走）。
     *   为什么不能继续用 IoSkip+IoCallDriver：目标设备（点火给的栈顶）不在我们的栈里，
     *   IRP 栈层数不够 ⇒ classpnp 越界 ⇒ SYSTEM_SERVICE_EXCEPTION / CLASSNP（现场两轮）。 */
    if ((e->is_child || e->is_vol_dev) && e->disk != NULL) {
        if (sp->MajorFunction == IRP_MJ_READ) {
            PIO_STACK_LOCATION s2 = IoGetCurrentIrpStackLocation(Irp);
            ULONG len = s2->Parameters.Read.Length;
            LARGE_INTEGER off = s2->Parameters.Read.ByteOffset;
            PVOID dst = NULL;
            NTSTATUS rst;

            off.QuadPart += e->start.QuadPart;
            InterlockedIncrement((volatile LONG *)&g_pd.read_n);
            if (Irp->MdlAddress != NULL) {
                dst = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
            } else if (Irp->AssociatedIrp.SystemBuffer != NULL) {
                dst = Irp->AssociatedIrp.SystemBuffer;
            } else {
                dst = Irp->UserBuffer;
            }
            if (dst == NULL) {
                rst = STATUS_INVALID_PARAMETER;
            } else {
                rst = mtn_prov_read_sync(e->disk_pdo != NULL ? e->disk_pdo : e->disk,
                                         (ULONGLONG)off.QuadPart, dst, len);
            }
            if (NT_SUCCESS(rst)) InterlockedIncrement((volatile LONG *)&g_pd.read_ok_n);
            else g_pd.read_rc = (ULONG)rst;
            Irp->IoStatus.Status = rst;
            Irp->IoStatus.Information = NT_SUCCESS(rst) ? len : 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return rst;
        }
        if (sp->MajorFunction == IRP_MJ_WRITE) {
            /* ★ 2026-11-13：写半边补齐（与读同样走同步 + 对齐 + read-modify-write）。
             *   仍然不是最终形态（最终是 IoAllocateIrp(disk->StackSize) 的异步转发），
             *   但语义已正确：写到分区偏移处、部分扇区不破坏邻居。 */
            PIO_STACK_LOCATION s2 = IoGetCurrentIrpStackLocation(Irp);
            ULONG len = s2->Parameters.Write.Length;
            LARGE_INTEGER off = s2->Parameters.Write.ByteOffset;
            PVOID src = NULL;
            NTSTATUS wst;

            off.QuadPart += e->start.QuadPart;
            InterlockedIncrement((volatile LONG *)&g_pd.write_n);
            if (Irp->MdlAddress != NULL) {
                src = MmGetSystemAddressForMdlSafe(Irp->MdlAddress, NormalPagePriority);
            } else if (Irp->AssociatedIrp.SystemBuffer != NULL) {
                src = Irp->AssociatedIrp.SystemBuffer;
            } else {
                src = Irp->UserBuffer;
            }
            if (src == NULL) {
                wst = STATUS_INVALID_PARAMETER;
            } else {
                wst = mtn_prov_write_sync(e->disk_pdo != NULL ? e->disk_pdo : e->disk,
                                          (ULONGLONG)off.QuadPart, src, len);
            }
            if (NT_SUCCESS(wst)) InterlockedIncrement((volatile LONG *)&g_pd.write_ok_n);
            else g_pd.write_rc = (ULONG)wst;
            Irp->IoStatus.Status = wst;
            Irp->IoStatus.Information = NT_SUCCESS(wst) ? len : 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return wst;
        }
    }

    /* 卷设备要能被 MountMgr / 存储栈打开：CREATE 必须成功。 */
    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        InterlockedIncrement((volatile LONG *)&g_pd.create_n);
        /* a) CREATE 也 dump（节流：前 3 次 + 每 100 次），看得到打开序列 */
        /* *不再*在 IRP 分派路径里写 dump：往 C: 写文件会再进文件系统/存储栈，
         * 而我们正站在同一条存储栈的 I/O 上下文里 ⇒ 递归死锁（已多次实测）。
         * CREATE 只做内存计数，dump 一律由点火线程写。 */
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    default:
        break;
    }

    /* IOCTL：MountMgr 的三问在这儿；其余转给下层（保持透传语义）。 */
    if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
        NTSTATUS st;
        InterlockedIncrement((volatile LONG *)&g_pd.dc_n);
        /* 同上：DC 路径也不写 dump（历史上这里也是高风险的写盘点）。 */
        ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
        mtn_prov_ext_t *ee = e;
        /* ★ 根 PDO 也要答：接口注册在根 PDO 上，MountMgr 有一部分查询直接打到它
         *   （dump 里 LINK_CREATED / SUGGESTED_LINK_NAME 明明有分支却进了"未答"表就是证据）。
         *   只映射 IOCTL 族；PnP（QUERY_ID/RELATIONS/START）绝不映射。 */
        if (g_opt_pdomap && dev == g_pdo) {
            ee = mtn_prov_ext(g_bus);
            if (ee != NULL && !ee->is_vol_dev) ee = NULL;
        }
        {   /* 按角色计数（0..4；越界一律记 0） */
            ULONG role = mtn_prov_role(dev);
            if (role > 4) role = 0;
            InterlockedIncrement((volatile LONG *)&g_pd.dc_role[role]);
        }
        if (ee != NULL && ee != e) {
            /* 映射：把应答面挪到 bus 扩展（devname/分区信息都在那里） */
            if (g_opt_volioctl && mtn_prov_vol_ioctl(ee, Irp, code)) return Irp->IoStatus.Status;
            st = mtn_prov_mountdev(dev, Irp, code, ee);
        } else {
            if (g_opt_volioctl && ee != NULL && mtn_prov_vol_ioctl(ee, Irp, code)) return Irp->IoStatus.Status;
            st = mtn_prov_mountdev(dev, Irp, code, e);
        }
        if (st != STATUS_INVALID_DEVICE_REQUEST) {
            Irp->IoStatus.Status = st;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return st;
        }
        mtn_prov_note_ioctl(code,
                            sp->Parameters.DeviceIoControl.InputBufferLength,
                            sp->Parameters.DeviceIoControl.OutputBufferLength,
                            mtn_prov_role(dev));
        /* ★ 卷设备/child 上没答的 IOCTL **不再往下转发**：
         *   转给 e->lower 就是转给根 PDO（e==NULL）⇒ 恒回 INVALID_DEVICE_REQUEST，
         *   而且把 PDO 拖进 I/O（那条路已三次证伪）。如实回错、计数即可。 */
        if (e->is_vol_dev || e->is_child) {
            InterlockedIncrement((volatile LONG *)&g_pd.dc_unans_n);
            Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }

    /* ★② 卷没有介质（还没采纳分区）时**绝不把数据面往下转发**：
     *   那条 e->lower 是根 PDO，转发过去就等于把 PDO 拖进 I/O —— 后来在 PDO 上接管三次崩，
     *   根子就在这里。没有介质就如实回错，并计数（pdo_io_n 应当因此保持 0）。 */
    if (e->disk == NULL && (e->is_vol_dev || e->is_child)) {
        InterlockedIncrement((volatile LONG *)&g_pd.nomedia_n);
        if (dev == g_bus) InterlockedIncrement((volatile LONG *)&g_pd.nomedia_bus);
        else if (dev == g_pdo) InterlockedIncrement((volatile LONG *)&g_pd.nomedia_pdo);
        else InterlockedIncrement((volatile LONG *)&g_pd.nomedia_oth);
        Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (e->lower != NULL && !(e->is_vol_dev || e->is_child)) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(e->lower, Irp);
    }
    if (e->is_child && e->disk != NULL) {
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(e->disk, Irp);
    }
    Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

/* ------------------------------------------------------------------ PnP 面 */
static NTSTATUS mtn_prov_answer_target_rel(PDEVICE_OBJECT dev, PIRP Irp)
{
    mtn_prov_ext_t *e = mtn_prov_ext(dev);
    PDEVICE_RELATIONS rel;
    PDEVICE_OBJECT tgt = dev;

    if (e != NULL && e->is_bus && g_pdo != NULL) tgt = g_pdo;
    rel = (PDEVICE_RELATIONS)ExAllocatePoolWithTag(
        PagedPool, (ULONG)FIELD_OFFSET(DEVICE_RELATIONS, Objects) + (ULONG)sizeof(PDEVICE_OBJECT),
        MTN_PROV_TAG);
    if (rel == NULL) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    rel->Count = 1;
    rel->Objects[0] = tgt;
    ObReferenceObject(tgt);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = (ULONG_PTR)rel;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS mtn_prov_answer_qid(PDEVICE_OBJECT dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    /* child 的 ID 必须**独立**（不能借用 root 的 ID）：实测借 ROOT\MTNBUS 会让 PnP
     * 把孩子当成又一台 root 设备，实例号变成 4294967295 并落到 CM_PROB_INVALID_DATA。 */
    static const WCHAR devid[] = L"MTNVOL\\MtnVolume";
    const WCHAR *src = NULL;
    ULONG cch = 0;
    WCHAR inst[24];
    PWCHAR dst;

    InterlockedIncrement((volatile LONG *)&g_pd.qid_n);
    g_pd.qid_idtype = (ULONG)sp->Parameters.QueryId.IdType;
    {
        mtn_prov_ext_t *qe = mtn_prov_ext(dev);
        if (qe != NULL && qe->is_child) InterlockedIncrement((volatile LONG *)&g_pd.qid_child_n);
        else InterlockedIncrement((volatile LONG *)&g_pd.qid_bus_n);
    }
    switch (sp->Parameters.QueryId.IdType) {
    case BusQueryDeviceID:
    case BusQueryHardwareIDs:
    case BusQueryCompatibleIDs:
        /* ★ 必须与 INF 的 model 条目一致（root\MtnBus），否则 PnP 给不了 child devnode 驱动：
         *   没有函数驱动的 devnode 是 CM_PROB_FAILED_INSTALL ⇒ 设备**打不开**
         *   ⇒ MountMgr 连 IRP_MJ_CREATE 都发不进来（本轮实测 dc_n=0 / create_n=0）。
         *   现场证据：child devnode 出现（MTNVOL\MTNVOLUME\...）但 Problem=CM_PROB_FAILED_INSTALL，
         *   接口已注册（if_ok_n=1）而 MountMgr 毫无反应。
         *   与 StFS 同构：他们的 INF 也把同一 ID 覆盖到 child，AddDevice 靠"是不是我枚举的 child"
         *   分流到"建卷 FDO"分支（stfs_win.c:6385-6391）。 */
        src = devid; cch = RTL_NUMBER_OF(devid);        /* 含结尾 NUL */
        break;
    case BusQueryInstanceID: {
        /* 手写十进制：不依赖 printf 变体（%u 在 ntstrsafe 上的行为不值得赌）。 */
        mtn_prov_ext_t *e = mtn_prov_ext(dev);
        ULONG n = (e != NULL) ? e->partition : 0;
        ULONG k = 0, q = n, i2;
        WCHAR tmp[12];
        RtlZeroMemory(inst, sizeof(inst));
        if (q == 0) tmp[k++] = L'0';
        while (q != 0 && k < RTL_NUMBER_OF(tmp)) { tmp[k++] = (WCHAR)(L'0' + (q % 10)); q /= 10; }
        for (i2 = 0; i2 < k; i2++) inst[i2] = tmp[k - 1 - i2];
        inst[k] = 0;
        src = inst;
        cch = k + 1;
        break;
    }
    default:
        Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_NOT_SUPPORTED;
    }
    dst = (PWCHAR)ExAllocatePoolWithTag(PagedPool, cch * sizeof(WCHAR), MTN_PROV_TAG);
    if (dst == NULL) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlCopyMemory(dst, src, cch * sizeof(WCHAR));
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = (ULONG_PTR)dst;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS mtn_prov_pnp(PDEVICE_OBJECT dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    mtn_prov_ext_t *e = mtn_prov_ext(dev);
    NTSTATUS st = STATUS_SUCCESS;

    g_pd.last_minor = (ULONG)sp->MinorFunction;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        InterlockedIncrement((volatile LONG *)&g_pd.start_n);
        if (e != NULL && e->is_vol) {
            /* 卷 FDO 没有 devnode（接口只能注册在 child PDO 上）⇒ START 必须往下交给它。 */
            if (e->lower != NULL) {
                IoSkipCurrentIrpStackLocation(Irp);
                return IoCallDriver(e->lower, Irp);
            }
        }
        if (e != NULL && e->is_child) {
            InterlockedIncrement((volatile LONG *)&g_pd.start_child_n);
            if (e->if_on) {
                /* devnode 是"先 FAILED_INSTALL、后来才绑上驱动"的：接口在失败态下注册过一次，
                 * MountMgr 那次不会打开它（设备打不开）⇒ 这里**重新发一次到达通知**（FALSE→TRUE），
                 * 让 MountMgr 在 devnode 已经 started 之后再来看一次。 */
                (VOID)IoSetDeviceInterfaceState(&e->ifname, FALSE);
                e->if_on = FALSE;
                e->if_try_n = 0;
            }
            (VOID)mtn_prov_if_register(dev, e);
        }
        if (e != NULL && e->lower != NULL) {
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(e->lower, Irp);
        }
        break;

    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (sp->Parameters.QueryDeviceRelations.Type == BusRelations) {
            InterlockedIncrement((volatile LONG *)&g_pd.qrel_n);
            if (e != NULL && e->is_bus && (g_pnp_mask & 8) != 0) {
                InterlockedIncrement((volatile LONG *)&g_pd.qrel_bus_n);
                return mtn_prov_answer_bus_rel(dev, Irp);
            }
        } else if (sp->Parameters.QueryDeviceRelations.Type == TargetDeviceRelation &&
                   (g_pnp_mask & 4) != 0) {
            return mtn_prov_answer_target_rel(dev, Irp);
        }
        if (e != NULL && e->lower != NULL) {
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(e->lower, Irp);
        }
        st = STATUS_NOT_SUPPORTED;
        break;

    case IRP_MN_QUERY_ID:
        /* ★ 只答**我们自己枚举出来的 child PDO**。
         * bus FDO 是根设备的功能驱动，替它答 QUERY_ID 会把根设备的身份改写成
         * MTNVOL\MtnVolume（PnP 会按这个 ID 重新匹配 INF ⇒ 根设备反而失去驱动）。
         * 根/上报 PDO 的身份由 PnP 自己知道，这里如实回"不支持"。 */
        if (e != NULL && e->is_child && (g_pnp_mask & 1) != 0) return mtn_prov_answer_qid(dev, Irp);
        if (e != NULL && e->lower != NULL) {
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(e->lower, Irp);
        }
        st = STATUS_NOT_SUPPORTED;
        break;

    case IRP_MN_QUERY_CAPABILITIES: {
        PDEVICE_CAPABILITIES caps = sp->Parameters.DeviceCapabilities.Capabilities;
        if ((g_pnp_mask & 2) == 0) { st = STATUS_NOT_SUPPORTED; break; }
        if (caps != NULL && caps->Size >= sizeof(DEVICE_CAPABILITIES)) {
            caps->LockSupported = FALSE;
            caps->EjectSupported = FALSE;
            caps->Removable = TRUE;
            caps->DockDevice = FALSE;
            caps->UniqueID = TRUE;
            caps->SilentInstall = TRUE;
            caps->SurpriseRemovalOK = TRUE;
            caps->NoDisplayInUI = FALSE;
            caps->Address = 0;
        }
        break;
    }

    case IRP_MN_SURPRISE_REMOVAL:
        InterlockedIncrement((volatile LONG *)&g_pd.surprise_n);
        break;

    case IRP_MN_REMOVE_DEVICE:
        InterlockedIncrement((volatile LONG *)&g_pd.remove_n);
        if (e != NULL && e->is_bus) {
            PDEVICE_OBJECT lower = e->lower;
            st = STATUS_SUCCESS;
            if (lower != NULL) {
                IoSkipCurrentIrpStackLocation(Irp);
                st = IoCallDriver(lower, Irp);
                IoDetachDevice(lower);
                e->lower = NULL;
            }
            /* ★ 必须把 g_pdo / g_bus 一起清掉（现场踩到）：
             *   PnP 因"驱动包更新"发一次 REMOVE 之后会重新调 AddDevice 建新实例；
             *   若这里只清 g_bus 不清 g_pdo，新实例的 AddDevice 会走到
             *   "已有 bus ⇒ STATUS_DEVICE_BUSY" 分支（实测 adddev_rc=0x80000011），
             *   于是新实例既没有 FDO 也不会发布卷 —— 卷通路静默失效。
             *   pdo 归 PnP，这里只是放掉我们记的那个指针，不删对象。 */
            if (g_pdo == lower) g_pdo = NULL;
            if (g_bus == dev) g_bus = NULL;
            IoDeleteDevice(dev);
            return st;
        }
        if (e != NULL && (e->is_child || e->is_vol)) {
            KIRQL irql;
            mtn_prov_if_disable(e);
            if (e->is_child) {
                KeAcquireSpinLock(&g_lock, &irql);
                RemoveEntryList(&e->link);
                KeReleaseSpinLock(&g_lock, irql);
            }
            /* 先完成 IRP，再删设备对象（反序 = 用后释放） */
            Irp->IoStatus.Status = STATUS_SUCCESS;
            Irp->IoStatus.Information = 0;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            IoDeleteDevice(dev);
            return STATUS_SUCCESS;
        }
        break;

    default:
        /* ★ 未实现的 PnP minor 必须回 **STATUS_NOT_SUPPORTED**，不能回 SUCCESS + Information=0。
         *   现场证据（本轮 BSOD）：started 的 bus 一上报 BusRelations，PnP 立刻开始枚举 child，
         *   随后 SYSTEM_THREAD_EXCEPTION_NOT_HANDLED。PnP 对 QUERY_DEVICE_TEXT /
         *   QUERY_BUS_INFORMATION / QUERY_RESOURCES 这类查询是把
         *   Irp->IoStatus.Information 当**指针**解的：我们回 SUCCESS 却给 0 ⇒ PnP 解空指针。
         *   协议上"我不知道"就是 NOT_SUPPORTED，PnP 会用默认值。 */
        if (e != NULL && e->lower != NULL) {
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(e->lower, Irp);
        }
        st = STATUS_NOT_SUPPORTED;
        break;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* --------------------------------------------------------------- 总入口 */
NTSTATUS mtn_prov_dispatch(PDEVICE_OBJECT dev, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    if (sp->MajorFunction == IRP_MJ_PNP) return mtn_prov_pnp(dev, Irp);
    if (sp->MajorFunction == IRP_MJ_POWER) {
        mtn_prov_ext_t *e = mtn_prov_ext(dev);
        if (e != NULL && e->lower != NULL) {
            IoSkipCurrentIrpStackLocation(Irp);
            return IoCallDriver(e->lower, Irp);
        }
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    return mtn_prov_forward(dev, Irp);
}

/* AddDevice（PnP 调）：
 *   · 第一个 Pdo 是 root 枚举给我们的**根 PDO**（有 devnode）⇒ 在这里建 bus FDO。
 *     ★ 绝不在 AddDevice 里枚举 child / 同步 IoInvalidateDeviceRelations
 *       —— PnP 回调内同步失效是典型死锁点（stfs_win.c:5180 现场记录）。
 *   · 之后若 PnP 还为 child PDO 调进来（有 INF 绑到 child 时才会）⇒ 建卷 FDO。 */
NTSTATUS mtn_prov_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT pdo)
{
    mtn_prov_ext_t *e;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(drv);

    InterlockedIncrement((volatile LONG *)&g_pd.adddev_n);
#ifdef MTN_PROV_ADDDEV_STUB
    /* 二分用：AddDevice 什么都不做（建不建 bus 是唯一的变量）。
     * 机器能起来 ⇒ 崩点在本函数体内（bus_build）；还是一样挂 ⇒ 崩点在 DriverEntry。 */
    g_pd.adddev_rc = 99;
    return STATUS_SUCCESS;
#endif
    if (pdo == NULL) { g_pd.adddev_rc = (ULONG)STATUS_INVALID_PARAMETER; return STATUS_SUCCESS; }
    if (pdo == g_pdo) { g_pd.adddev_rc = 1; return STATUS_SUCCESS; }   /* 重复：栈已在 */

    e = mtn_prov_ext(pdo);
    if (e != NULL && e->is_child) {
        st = mtn_prov_mk_vol_fdo(pdo);
        g_pd.adddev_rc = NT_SUCCESS(st) ? 2 : (ULONG)st;               /* 2 = child 卷 FDO */
        return STATUS_SUCCESS;
    }
    if (g_pdo == NULL) {
        /* 第一个到达的赢。路径按 HardwareID 分辨（自报 root\mtnprov / 装机 root\mtnbus）。 */
        ULONG via = 1;
        g_pd.adddev_path = mtn_prov_add_path(pdo);
        if (g_pd.adddev_path == 2) via = 1;   /* 两条都算"根设备"路（bus_via=1） */
        st = mtn_prov_bus_build(pdo, via);
        g_pd.adddev_rc = NT_SUCCESS(st) ? 3 : (ULONG)st;
        return STATUS_SUCCESS;
    }
    /* 已有 bus ⇒ 落败者。照 stfs 的做法回 DEVICE_BUSY 并留痕（不静默）。 */
    InterlockedIncrement((volatile LONG *)&g_pd.adddev_dup_n);
    g_pd.adddev_rc = (ULONG)STATUS_DEVICE_BUSY;
    return STATUS_DEVICE_BUSY;
}

/* -------------------------------------------------------------- 心跳（1s） */
VOID mtn_prov_tick(VOID)
{
    PLIST_ENTRY le;

    g_tick++;
    g_pd.tick_n = g_tick;
    /* 任何关键计数变化都在 1 秒内落盘（点火线程、PASSIVE、不在 I/O 路径）：
     * 之前 dump 只在固定几个点写，导致插盘后的读数全是旧快照。 */
    if (g_pd.read_n != g_last_read_n || g_pd.nomedia_n != g_last_nomedia_n ||
        g_pd.rearrive_n != g_last_rearrive_n || g_pd.e_null_n != g_last_enum_n) {
        g_last_read_n = g_pd.read_n;
        g_last_nomedia_n = g_pd.nomedia_n;
        g_last_rearrive_n = g_pd.rearrive_n;
        g_last_enum_n = g_pd.e_null_n;
        mtn_prov_dump("tick_progress");
    }

    /* 一次性探针：从 tick（PASSIVE、不在 I/O 路径）用**自己的名字**开一次我们的卷设备，
     * 看 IoGetDeviceObjectPointer 拿到的是 FDO 还是别的 —— 判「FDO 在不在 MountMgr 打开的那条栈上」
     * 的直接证据。只做一次，结果由 dump 打印（**不在 dispatch 里做**，避免自递归）。 */
    if (!g_gdo_done && g_bus != NULL) {
        mtn_prov_ext_t *be = mtn_prov_ext(g_bus);
        g_gdo_done = TRUE;
        if (be != NULL && be->devname_us.Length != 0) {
            PFILE_OBJECT fo = NULL;
            PDEVICE_OBJECT dobj = NULL;
            UNICODE_STRING nm;
            NTSTATUS gst;

            /* (1) 我们自己答的卷名 */
            nm = be->devname_us;
            gst = IoGetDeviceObjectPointer(&nm, FILE_READ_ATTRIBUTES, &fo, &dobj);
            g_gdo_rc = (ULONG)gst;
            if (NT_SUCCESS(gst) && dobj != NULL) {
                ULONG_PTR d = (ULONG_PTR)dobj;
                g_gdo_devlo = (ULONG)(d & 0xFFFFFFFFu);
                g_gdo_devhi = (ULONG)((d >> 32) & 0xFFFFFFFFu);
            }
            if (fo != NULL) { ObDereferenceObject(fo); fo = NULL; }

            /* (2) \??\D: —— 正面看盘符到底指向谁 */
            RtlInitUnicodeString(&nm, L"\\??\\D:");
            dobj = NULL;
            gst = IoGetDeviceObjectPointer(&nm, FILE_READ_ATTRIBUTES, &fo, &dobj);
            g_dos_rc = (ULONG)gst;
            if (NT_SUCCESS(gst) && dobj != NULL) g_dos_devlo = (ULONG)((ULONG_PTR)dobj & 0xFFFFFFFFu);
            if (fo != NULL) { ObDereferenceObject(fo); fo = NULL; }

        }
        mtn_prov_dump("stack_probe");
    }

    /* 兜底：INF 没装上 ⇒ AddDevice 不会来 ⇒ 约 8 秒后改走上报 PDO（不需要 INF）。
     * 只试一次；bus_via 会记成 2，判据据此区分主路/兜底。 */
    if (g_pdo == NULL && !g_fb_tried && g_fallback != 0 && g_tick >= MTN_PROV_FB_TICKS) {
        PDEVICE_OBJECT pdo = NULL;
        NTSTATUS st;
        g_fb_tried = TRUE;
        InterlockedIncrement((volatile LONG *)&g_pd.fallback_n);
        st = IoReportDetectedDevice(g_drv, InterfaceTypeUndefined, 0, 0, NULL, NULL, FALSE, &pdo);
        g_pd.report_rc = (ULONG)st;
        if (NT_SUCCESS(st) && pdo != NULL) {
            g_pd.report_pdo_type = (ULONG)pdo->DeviceType;
            g_pd.report_pdo_stack = (ULONG)pdo->StackSize;
            (VOID)mtn_prov_bus_build(pdo, 2);
        }
        return;
    }

    if (g_mode == 1) {
        mtn_prov_ext_t *be = mtn_prov_ext(g_bus);
        if (g_stage >= 4 && be != NULL && be->is_vol_dev && !be->arrived) {
            NTSTATUS pst = mtn_prov_vol_publish(be);
            mtn_prov_dump(NT_SUCCESS(pst) ? "tick_publish_ok" : "tick_publish_fail");
        }
        return;
    }
    if (g_stage < 3 || g_pdo == NULL) return;
    /* 必须在锁内遍历：child 是由点火线程 InsertTailList 进来的，而这里是另一个线程。
     * 只取"待办设备对象"（加引用）出锁，注册动作在锁外做（IoRegisterDeviceInterface 不能进自旋锁）。 */
    {
        PDEVICE_OBJECT pending[8];
        ULONG np = 0, i;
        KIRQL irql;
        KeAcquireSpinLock(&g_lock, &irql);
        for (le = g_children.Flink; le != &g_children && np < RTL_NUMBER_OF(pending); le = le->Flink) {
            mtn_prov_ext_t *ce = CONTAINING_RECORD(le, mtn_prov_ext_t, link);
            if (ce->if_on) continue;
            ObReferenceObject(ce->self);
            pending[np++] = ce->self;
        }
        KeReleaseSpinLock(&g_lock, irql);
        for (i = 0; i < np; i++) {
            mtn_prov_ext_t *ce = mtn_prov_ext(pending[i]);
            if (ce != NULL) {
                NTSTATUS st = mtn_prov_if_register(pending[i], ce);
                /* stage>=4：接口就绪（或注册不了）之后，再用到达通知把卷交给 MountMgr。
                 * 这条不依赖 devnode 是否 started。 */
                if (g_stage >= 4 && !ce->arrived) {
                    UNREFERENCED_PARAMETER(st);
                    ce->arrive_rc = (ULONG)mtn_prov_arrive(ce);
                    ce->arrived = TRUE;
                    InterlockedIncrement((volatile LONG *)&g_pd.arrive_n);
                    g_pd.arrive_rc = ce->arrive_rc;
                }
            }
            ObDereferenceObject(pending[i]);
        }
        UNREFERENCED_PARAMETER(le);
    }
}

/* --------------------------------------------------------------- 启动/卸载 */
VOID mtn_prov_set_driver(PDRIVER_OBJECT drv) { g_drv = drv; }

NTSTATUS mtn_prov_init(PDRIVER_OBJECT drv, PCUNICODE_STRING regpath)
{
    NTSTATUS st;
    LARGE_INTEGER now;

    if (drv == NULL) return STATUS_INVALID_PARAMETER;
    g_drv = drv;
    RtlZeroMemory(&g_pd, sizeof(g_pd));
    RtlZeroMemory(&g_probe_if, sizeof(g_probe_if));
    g_pd.magic = MTN_PROV_DIAG_MAGIC;
    if (!g_lists_ready) {
        InitializeListHead(&g_children);
        KeInitializeSpinLock(&g_lock);
        g_lists_ready = TRUE;
    }
    g_stage = mtn_prov_read_dword(regpath, L"ProvStage", MTN_PROV_STAGE_DEFAULT);
    if (g_stage < 1 || g_stage > 4) g_stage = MTN_PROV_STAGE_DEFAULT;
    g_fallback = mtn_prov_read_dword(regpath, L"ProvFallback", MTN_PROV_FALLBACK_DEFAULT);
    g_pnp_mask = mtn_prov_read_dword(regpath, L"ProvPnpMask", 0xFu) & 0xF;
    g_mode = mtn_prov_read_dword(regpath, L"ProvMode", 1u) & 1u;
    g_opt_diskno = mtn_prov_read_dword(regpath, L"ProvDiskNo", 0u) & 1u;
    g_opt_volioctl = mtn_prov_read_dword(regpath, L"ProvVolIoctl", 0u) & 1u;
    g_opt_vollen = mtn_prov_read_dword(regpath, L"ProvVolLen", 0u) & 1u;
    g_opt_volgeo = mtn_prov_read_dword(regpath, L"ProvVolGeo", 0u) & 1u;
    g_opt_volext = mtn_prov_read_dword(regpath, L"ProvVolExt", 0u) & 1u;
    g_opt_volstor = mtn_prov_read_dword(regpath, L"ProvVolStor", 0u) & 1u;
    g_opt_volpart = mtn_prov_read_dword(regpath, L"ProvVolPart", 0u) & 1u;
    g_opt_pdomap = mtn_prov_read_dword(regpath, L"ProvPdoMap", 0u) & 1u;
    g_pd.stage = g_stage;
    KeQuerySystemTimePrecise(&now);   /* 导入库只导出 *Precise 变体 */
    g_name_gen = (ULONG)(now.QuadPart / 10000) % 100000;   /* 每次装载唯一，避免重载撞名 */

    /* ★★ P0（2026-11-13 实测，必须默认关）：IoReportRootDevice 只能在"非 PnP 装载"时调。
     *   现场：devcon install root\MtnBus 后驱动是 PnP 函数驱动（开机 PnP 会把 root\MtnBus 起来
     *   ⇒ 再走一次 DriverEntry）。此时 DriverEntry 里再 IoReportRootDevice，等于在开机路径上
     *   给同一个 DriverObject 再造一个 root 设备（ROOT\MTNPROV），PnP 会在枚举/绑定里绕不出来：
     *   实测 **只装驱动、不热插**，然后 Restart-Computer，客机直接起不来
     *   （屏幕 "Guest has not initialized the display"，连 UEFI 后也进不去系统）。
     *   ⇒ 默认 0（不调）。只有"没有 INF、靠自报"的机器才把 Parameters\ProvRootReport 置 1。
     *   现在 devnode 由 INF（root\MtnBus）提供，这条路不需要了。 */
    if (mtn_prov_read_dword(regpath, L"ProvRootReport", 0u) != 0u) {
        st = IoReportRootDevice(drv);
        g_pd.root_rpt_rc = (ULONG)st;
    }
    return STATUS_SUCCESS;
}

VOID mtn_prov_stop(VOID)
{
    if (g_probe_if.Buffer != NULL) {
        (VOID)IoSetDeviceInterfaceState(&g_probe_if, FALSE);
        RtlFreeUnicodeString(&g_probe_if);
        RtlZeroMemory(&g_probe_if, sizeof(g_probe_if));
    }
    /* ★ 卸载时**不拆** bus FDO / child PDO —— 现场证据（本轮）：
     *   驱动装载状态下 Restart-Computer，再开机客机死在 "Guest has not initialized the display"
     *   （= 内核早期就没了）。原因就是卸载窗口里 IoDetachDevice + IoDeleteDevice 那些
     *   **由 PnP 持有 devnode 的对象**：删完 devnode 里留下悬垂 PDEVICE_OBJECT，
     *   下一次 PnP 走设备树就踩已释放内存。
     *   正确做法只有一个：等 PnP 发 IRP_MN_REMOVE_DEVICE 再删（那条路径在 pnp 分支里）。
     *   这里只关接口、放引用；设备对象留给 PnP。
     *   （StFS 的现场结论同向："child 设备在驱动装载期间不删"，stfs_win.c:6470） */
    if (g_bus != NULL) {
        mtn_prov_ext_t *be = mtn_prov_ext(g_bus);
        if (be != NULL) be->is_bus = FALSE;   /* 停用，但不删 */
        g_bus = NULL;
    }
    if (g_disk != NULL) { ObDereferenceObject(g_disk); g_disk = NULL; }
}

/* 点火线程在磁盘到达时调这个（mtn_win.c 里已有的调用点）。
 * stage<2 时什么都不做 —— 二分第一步必须"热插完全无动作"。 */
NTSTATUS mtn_prov_attach_disk(PDEVICE_OBJECT disk)
{
    if (g_drv == NULL || disk == NULL) return STATUS_INVALID_PARAMETER;
    if (g_stage < 2) {
        InterlockedIncrement((volatile LONG *)&g_pd.enum_skip_n);
        return STATUS_NOT_SUPPORTED;
    }
    if (g_pdo == NULL) {
        InterlockedIncrement((volatile LONG *)&g_pd.enum_skip_n);
        return STATUS_DEVICE_NOT_READY;
    }
    if (g_disk != NULL) {
        InterlockedIncrement((volatile LONG *)&g_pd.enum_skip_n);
        return (g_disk == disk) ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    }
    {
        /* 点火给的是栈顶设备；分区表查询必须用物理磁盘 PDO。 */
        PDEVICE_OBJECT pdo = mtn_prov_resolve_pdo(disk);
        NTSTATUS st = mtn_prov_enum_disk(disk, pdo);
        if (!NT_SUCCESS(st) && pdo != NULL) ObDereferenceObject(pdo);
        return st;
    }
}
