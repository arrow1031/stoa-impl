/* ============================================================================
 * 水泥 · 平台层私有头（只有 mtn_win*.c 能 include）
 * ----------------------------------------------------------------------------
 * 为什么单独拆：挂载分发（MOUNT_VOLUME → probe → mount）与点火线程是两个
 * 独立的关注点，放在同一个 700 行文件里已经看不清边界了。
 * 公开契约仍然只有 include/mtn_fs_ops.h。
 * ============================================================================ */
#ifndef MTN_WIN_PRIV_H
#define MTN_WIN_PRIV_H

#include "mtn_fs_ops.h"
#include <ntddk.h>
#include <wdm.h>
#include <mountdev.h>
#include <ntstrsafe.h>

typedef struct mtn_win_ctx {
    PDRIVER_OBJECT  drv;
    PDEVICE_OBJECT  ctl;              /* FSD 设备（注册给 I/O 管理器） */
    PDEVICE_OBJECT  pdo;              /* 分区 PDO（挂载时拿到） */
    PVOID           ppn_disk;
    PVOID           ppn_vol;
    PVOID           ppn_hid;
    PETHREAD        thread;
    KEVENT          thread_kick;
    BOOLEAN         thread_stop;
    volatile LONG   callbacks_n;
    /* 2026-11-17（StFS 侧 维护者）：回调里**分因**计数 —— 应答 26 号交接 §4.1 的 Q2。
     *   IgniteCb 在涨而 Ignites=0 ⇒ 线程每轮都因 "target 为空" 跳过；
     *   这四个计数分清是哪一种空：通知结构空 / 链接名空 / 名字超长 / 可用。 */
    volatile LONG   cb_n_notif;
    volatile LONG   cb_n_nolink;
    volatile LONG   cb_n_toolong;
    volatile LONG   cb_n_ok;
    volatile LONG   target_len_last;
    volatile LONG   dirty;
    UNICODE_STRING  target;
    WCHAR           target_buf[512];
    volatile LONG   stop_timeouts;
    BOOLEAN         init_done;
    mtn_device_t    dev;              /* 仅 MOUNTDEV 三问（默认关闭）用 */
    volatile LONG   mount_ok_n;
    volatile LONG   verify_n;
    volatile LONG   link_created_n;
    volatile LONG   ignites;
    volatile LONG   ignite_ok_n;
    volatile LONG   ignite_rc;
    BOOLEAN         link_created_seen;

    /* --- 挂载管线计数（2026-11-12 新增：证明 MOUNT_VOLUME 真的走到了 probe） --- */
    volatile LONG   mount_vol_n;      /* 收到 IRP_MN_MOUNT_VOLUME 的次数 */
    volatile LONG   probe_n;          /* 真的调用了 ops->probe 的次数 */
    volatile LONG   probe_ok_n;       /* probe 回 MTN_OK 的次数 */
    volatile LONG   verify_vol_n;     /* 收到 IRP_MN_VERIFY_VOLUME 的次数 */
} mtn_win_ctx_t;

extern mtn_win_ctx_t g_w;

/* 挂载分发（mtn_win_mount.c 实现；平台层与 demo 都从这里走） */
NTSTATUS mtn_win_dispatch_fsctrl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

/* MOUNTDEV 三问（IRP_MJ_DEVICE_CONTROL 里的 IOCTL_MOUNTDEV_*）。
 * ★ 2026-11-13 打磨时发现：这段实现一直存在，但**从来没被接到任何分派上**（死代码）。
 *   默认仍然不接（-DMTN_ENABLE_MOUNTDEV 打开），因为它会改变「谁来给卷起名」的外部表现：
 *   一旦回答 QUERY_DEVICE_NAME，MountMgr 就可能替我们建 \??\Volume{GUID} 链接。
 *   需要 MountMgr 命名（新 FS 自定义分区类型必须）时再打开。 */
#ifdef MTN_ENABLE_MOUNTDEV
NTSTATUS mtn_win_dispatch_devctl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
#endif

/* ----------------------------------------------------------------------------
 * 多卷槽表（2026-11-13，StFS 侧要求：两条验收判据结构上需要两卷同时挂载）
 *
 * 为什么按「卷设备」做键而不是 uuid：挂载成功的瞬间设备一定是唯一的，
 * 而 uuid 要额外读一次介质（mount_irp 路径下 FS 已经挂好了，不该再读）。
 * uuid 留给需要跨挂载稳定的地方（MountMgr 三问），不在这里。
 * -------------------------------------------------------------------------- */
#define MTN_MAX_VOLUMES 16

typedef struct mtn_vol_slot {
    volatile LONG   state;      /* 0=空闲 1=填充中 2=就绪（CAS 认领，避免并发抢槽） */
    PDEVICE_OBJECT  device;     /* 键：被挂载的卷设备 */
    PFILE_OBJECT    fileobj;    /* 按名字接入时持有（保证设备对象不被拆掉），否则 NULL */
    void           *vpb;
    void           *ctx;        /* ops->mount / mount_irp 返回的上下文 */
} mtn_vol_slot_t;

extern mtn_vol_slot_t g_vols[MTN_MAX_VOLUMES];

/* ----------------------------------------------------------------------------
 * Provider（第 ④ 块地基 v2：接口发布）
 *
 * v1 的形状是「filter DO 伪装成 bus」：在点火线程里 IoCreateDevice +
 * IoAttachDeviceToDeviceStack 到磁盘 PDO，再自报 BusRelations。这条形状有两个
 * 结构性错误（真机热插一次就挂死）：
 *   ① bus FDO 没有 devnode ⇒ IoInvalidateDeviceRelations 没有合法对象可传；
 *   ② 传 FDO 正是 stfs_win.c:6578 记录的 BUGCHECK PNP_DETECTED_FATAL_ERROR 现场。
 * v2 换成 IoReportDetectedDevice：I/O 管理器替我们造一个**有 devnode 的 PDO**
 * （不需要 INF、不需要 devcon），bus FDO 建在它上面，BusRelations 就有了合法主语。
 * -------------------------------------------------------------------------- */
NTSTATUS mtn_prov_init(PDRIVER_OBJECT drv, PCUNICODE_STRING regpath);
VOID     mtn_prov_stop(VOID);
NTSTATUS mtn_prov_dispatch(PDEVICE_OBJECT DeviceObject, PIRP Irp);
NTSTATUS mtn_prov_add_device(PDRIVER_OBJECT drv, PDEVICE_OBJECT PhysicalDeviceObject);
NTSTATUS mtn_prov_attach_disk(PDEVICE_OBJECT disk);
VOID     mtn_prov_set_driver(PDRIVER_OBJECT drv);
/* 分派归属判定：只有 provider 自己的设备才允许进 mtn_prov_dispatch。
 * 不加这层，FSD 设备收到的 IRP_MJ_PNP 会掉进 provider 的转发分支（e==NULL ⇒ 回
 * DEVICE_NOT_READY），把本来好用的挂载链路弄坏。 */
BOOLEAN  mtn_prov_owns(PDEVICE_OBJECT dev);
VOID     mtn_prov_tick(VOID);          /* 每秒心跳：接口重试 + 状态推进 */
VOID     mtn_prov_diag_get(PVOID out, ULONG bytes);

/* Provider 观测面（IOCTL 0x803 原样拷出；给判据用，不改任何行为） */
#define MTN_PROV_DIAG_MAGIC 0x4D4E7650u   /* 'PvNM' */
typedef struct mtn_prov_diag {
    ULONG magic;
    ULONG stage;            /* 注册表 Parameters\ProvStage（默认 1） */
    ULONG report_rc;        /* IoReportDetectedDevice 的 NTSTATUS */
    ULONG report_pdo_type;  /* 它给的 PDO 的 DeviceType */
    ULONG report_pdo_stack;
    ULONG root_rpt_rc;      /* IoReportRootDevice 的 NTSTATUS（主路：靠 INF 绑驱动） */
    ULONG bus_ok;           /* bus FDO 建好并 attach 成功 */
    ULONG bus_via;          /* 0=没有 1=IoReportRootDevice+AddDevice 2=IoReportDetectedDevice 兜底 */
    ULONG fallback_n;       /* 兜底路径被触发次数 */
    ULONG tick_n;
    ULONG bus_if_rc;        /* stage1：私有 GUID 接口注册 rc（判 devnode 是否可用） */
    ULONG bus_if_on_rc;
    ULONG adddev_n;         /* PnP 调 AddDevice 的次数（0 = child 没绑驱动） */
    ULONG adddev_rc;
    ULONG adddev_path;      /* 1=ROOT\MTNPROV（自报）2=ROOT\MTNBUS（装机 devnode）0=未知 */
    ULONG adddev_dup_n;     /* 落败的 AddDevice（同一时刻已有 bus） */
    ULONG start_n;          /* 收到 IRP_MN_START_DEVICE 次数 */
    ULONG start_child_n;
    ULONG qrel_n;           /* QUERY_DEVICE_RELATIONS 次数 */
    ULONG qrel_bus_n;       /* 其中 BusRelations（我们答的那条） */
    ULONG qid_n;
    ULONG enum_n;           /* 枚举过几次磁盘 */
    ULONG enum_skip_n;      /* 因 stage<2/已采纳/freed 跳过 */
    ULONG enum_rc;          /* IoReadPartitionTableEx 最近 rc */
    ULONG enum_part_n;      /* 布局里的分区总数 */
    ULONG enum_target_n;    /* 其中目标类型（0x7F）的分区数 */
    ULONG child_n;          /* 已建 child PDO 数 */
    ULONG child_fail_n;
    ULONG invalidate_n;     /* IoInvalidateDeviceRelations(PDO, BusRelations) 次数 */
    ULONG if_attempt_n;     /* 子卷接口注册尝试次数 */
    ULONG if_rc;            /* 最近一次注册 rc */
    ULONG if_on_rc;
    ULONG if_ok_n;          /* 注册并置 TRUE 成功数 */
    ULONG create_n;
    ULONG read_n;
    ULONG write_n;
    ULONG dc_n;
    ULONG devname_len;      /* 我们答给 MountMgr 的卷名字节数（0 = 没名字，必失败） */
    ULONG pdo_prop_rc;      /* IoGetDeviceProperty(PhysicalDeviceObjectName) 的 rc */
    ULONG pdo_rc;           /* 按 PDO 名字 IoGetDeviceObjectPointer 的 rc */
    ULONG diskno_rc;        /* IOCTL_STORAGE_GET_DEVICE_NUMBER 的 rc */
    ULONG pdo_io_n;         /* 根 PDO 上收到数据面 I/O 的次数（②改完应保持 0） */
    ULONG nomedia_n;        /* 无介质时被我们拦下的数据面 I/O 次数 */
    ULONG nomedia_bus;      /* 其中 dev == g_bus */
    ULONG nomedia_pdo;      /* 其中 dev == g_pdo */
    ULONG nomedia_oth;      /* 其它设备（说明读打在别的实例上） */
    ULONG rearrive_n;       /* 采纳分区后重新宣告到达的次数 */
    ULONG dc_unans_n;       /* 卷设备上没答的 DEVICE_CONTROL（不再转给 PDO，如实回 INVALID） */
    ULONG e_null_n;         /* 落到「认不出设备」兜底的请求次数（用户态读很可能就在这里） */
    ULONG e_null_pdo;       /* 其中 dev == g_pdo */
    ULONG e_null_bus;       /* 其中 dev == g_bus */
    ULONG e_null_other;     /* 其它设备 */
    ULONG e_null_major;     /* 最近一次的 MajorFunction */
    ULONG e_null_code;      /* 最近一次的 ioctl code / minor / 读长度 */
    ULONG e_null_devlo;     /* 认不出的那个设备对象指针（低 32 位） */
    ULONG e_null_devtype;   /* 它的 DeviceType */
    ULONG e_null_stack;     /* 它的 StackSize */
    ULONG e_null_vpb;       /* 它有没有 VPB */
    ULONG e_null_att;       /* 它有没有 AttachedDevice */
    ULONG read_ok_n;        /* 读骨架：同步读成功次数 */
    ULONG read_rc;          /* 读骨架：最近一次读的 NTSTATUS */
    ULONG write_unsupported_n; /* 写没实现（读骨架阶段的显式边界） */
    ULONG write_ok_n;          /* ★2026-11-13 写完半边：写成功次数 */
    ULONG write_rc;            /* 最近一次写失败的状态码 */
    ULONG arrive_n;         /* 向 MountMgr 发到达通知次数 */
    ULONG arrive_rc;        /* 到达通知（\Device\MountPointManager 打开）的 NTSTATUS */
    ULONG arrive_rc2;       /* 第二路（\??\MountPointManager）的 NTSTATUS */
    ULONG qid_child_n;      /* QUERY_ID 落在 child PDO 上的次数 */
    ULONG qid_bus_n;        /* QUERY_ID 落在 bus FDO 上的次数 */
    ULONG qid_idtype;       /* 最近一次 QueryId.IdType */
    ULONG start_vol_n;      /* 卷 FDO 收到 START 的次数 */
    ULONG md_devname_n;     /* MountMgr 问 DEVICE_NAME */
    ULONG md_uniqid_n;
    ULONG md_linkcreated_n; /* ★ 卷链接真的落地了（最硬的证据） */
    ULONG remove_n;
    ULONG surprise_n;
    ULONG last_nt;
    ULONG last_minor;
    ULONG dc_role[5];       /* 按设备角色统计的 DEVICE_CONTROL 次数：0=不认识 1=busFDO 2=根PDO 3=child 4=卷FDO */
    WCHAR child_name[64];   /* 第一个 child 的 \Device\... 名（给用户态对照实验用） */
} mtn_prov_diag_t;

uint32_t mtn_win_volume_count(void);
void     mtn_win_unmount_all(void);

/* ----------------------------------------------------------------------------
 * 主动接入（2026-11-13，维护者要求「会做总比以后需要强」）
 *
 * 与「等 Windows 推卷」互补：调用方自己给一个卷设备（或设备名），
 * 水泥立刻跑 probe → mount，并把它登记进多卷槽表（这样 unmount / 残留量都算得到）。
 *
 * ⚠️ 两条硬限制，写在这里免得以后误用：
 *   ① **只对实现了 mount 的 FSD 有效**（mount_irp 必须有 IRP，脱离 IRP 用不了）——
 *      对 mount_irp-only 的 FSD 返回 STATUS_NOT_SUPPORTED，不假装成功。
 *   ② 没有 VPB：mount 拿到的 vpb 是 NULL。FS 必须能容忍（契约允许 NULL）。
 * -------------------------------------------------------------------------- */
NTSTATUS mtn_win_attach_volume(PDEVICE_OBJECT volume_device, void **out_ctx);
NTSTATUS mtn_win_attach_volume_by_name(PCUNICODE_STRING device_name, void **out_ctx);
NTSTATUS mtn_win_detach_volume(void *ctx);

/* 启动/停止（G3：ignite=FALSE 时不注册 PnP 通知，照 fastfat 的做法） */
NTSTATUS mtn_win_start_ex(PDRIVER_OBJECT drv, BOOLEAN ignite);
NTSTATUS mtn_win_start(PDRIVER_OBJECT drv);
VOID     mtn_win_stop(VOID);

/* FSD 设备与注册（G1 命名可选 / G5 引用配对） */
NTSTATUS mtn_win_create_fs_device(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                  ULONG devtype, PDEVICE_OBJECT *out);
/* G8：带设备扩展与 characteristics（真实 FSD 需要，见 btrfs.c:6488） */
NTSTATUS mtn_win_create_fs_device_ex(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                     ULONG devtype, ULONG ext_size, ULONG characteristics,
                                     PDEVICE_OBJECT *out);
NTSTATUS mtn_win_register_fs(PDEVICE_OBJECT dev);
VOID     mtn_win_unregister_fs(PDEVICE_OBJECT dev);

#endif /* MTN_WIN_PRIV_H */
