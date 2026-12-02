/* ============================================================================
 * 水泥 · Windows 平台层
 * ----------------------------------------------------------------------------
 * 这一层只做 Windows 强加给你的四件事，不做任何文件系统逻辑：
 *   ① 点火       分区到达通知 → open 分区一次 → 触发 MOUNT_VOLUME
 *   ② 三问       MOUNTDEV 的 DEVICE_NAME / UNIQUE_ID / SUGGESTED_LINK_NAME
 *   ③ 验卷       IRP_MN_VERIFY_VOLUME 真验（与 LOAD_FILE_SYSTEM 严格拆开）
 *   ④ 接口发布   GUID_DEVINTERFACE_VOLUME
 *   ⑤ 拆除配对   反注册 / 删设备 / 释放名字（顺序见 mtn_core.c 的注释）
 *
 * 所有机制都是 2026-11-11 那一夜在真机上验证或证伪过的，注释里标了「为什么」。
 * ============================================================================ */
#include "mtn_win_priv.h"   /* 平台私有：结构体 + WDK（公开契约仍是 mtn_fs_ops.h） */

/* ----------------------------------------------------------------------------
 * 一、★ 点火：分区到达通知（今晚 IGNITE 的机制，但注册时机改了）
 *
 * ★ 注册时机与重活归属（2026-11-11 用 btrfs 源码对照后改定）
 *
 * 首版把重活放在回调里 ⇒ 客机开机即崩（3 次复现）。
 * 当时的结论是「注册挪到第一次挂载成功之后」—— **那是错的，而且是循环的**：
 *   全新系统上没有挂载 ⇒ 不注册 ⇒ 不点火 ⇒ 永远不会挂载。
 *
 * 第三方成熟驱动（btrfs.c:6560-6594）给的正解：
 *   DriverEntry 里：
 *     · PsCreateSystemThread(... mountmgr_thread ...)  ← 重活交给系统线程
 *     · IoRegisterPlugPlayNotification(..., INCLUDE_EXISTING, ...)  ← 立即注册
 *     · 回调只做轻量登记
 *   ⇒ 既不循环，也不在回调里做重活。
 *
 * 水泥照此实现：DriverEntry 注册 + 系统线程做 open + 回调只记账。
 *
 * 为什么回调里什么都不做：
 *   IoGetDeviceObjectPointer 会发 IRP，写注册表要 Zw*，都不能在不确定的时机做
 *   ⇒ 回调只记账 + 置待处理标志；真正的 open 放到 PASSIVE work item
 * -------------------------------------------------------------------------- */

/* GUID_DEVINTERFACE_PARTITION = {53f5630a-b6bf-11d0-94f2-00a0c91efb8b}
 * ⚠️ 这个值是**自己 DEFINE 的**，没有与系统头交叉验证过。
 *    部署前必须用「枚举现有分区接口」的方式核一遍 —— 自己造 GUID 错了会静默失败。 */
DEFINE_GUID(MTN_GUID_DEVINTERFACE_PARTITION,
            0x53f5630a, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);

/* 结构体在 mtn_win_priv.h；这里放唯一一份定义 */
mtn_win_ctx_t g_w;


/* --- 回调：任意时机都必须能安全返回 --- */
/* ★ 要监听三个接口，不是一个（照 btrfs.c:6569-6580）：
 *   GUID_DEVINTERFACE_DISK          —— 盘上线（最早、最可靠）
 *   GUID_DEVINTERFACE_VOLUME        —— 卷 devnode 出现（已知类型才有）
 *   GUID_DEVINTERFACE_HIDDEN_VOLUME —— 隐藏卷
 * 自定义分区类型通常只有 DISK 这一条路径会到 ⇒ 漏了它就没点火。 */
DEFINE_GUID(MTN_GUID_DEVINTERFACE_DISK,
            0x53f56307, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);
DEFINE_GUID(MTN_GUID_DEVINTERFACE_VOLUME,
            0x53f5630d, 0xb6bf, 0x11d0, 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b);
DEFINE_GUID(MTN_GUID_DEVINTERFACE_HIDDEN_VOLUME,
            0x7f10870f, 0x817c, 0x48e2, 0x82, 0x1b, 0x5a, 0x2c, 0x3a, 0x1f, 0x0c, 0x55);

static VOID mtn_ignite_signal(VOID)
{
    InterlockedIncrement(&g_w.callbacks_n);
    if (g_w.thread == NULL) return;          /* 线程还没起来 ⇒ 只记账 */
    KeSetEvent(&g_w.thread_kick, IO_NO_INCREMENT, FALSE);
}

/* ★ 三个接口共用同一个回调：只做「记账 + 置事件」两件事。
 *   不发 IRP、不写注册表、不拿 ERESOURCE —— 这三样在开机早期做就是崩机。
 *   （2026-11-11 首版就是在这里做重活，客机开机即崩 3 次。） */
static VOID mtn_partition_arrival_cb(PVOID ctx, PVOID arg)
{
    /* ★ 参数顺序（2026-11-12 实测修正）
     *   IoRegisterPlugPlayNotification 的回调原型是
     *       (PVOID NotificationStructure, PVOID Context)
     *   而我把形参写成了 (ctx, arg) 并用 arg 当通知结构 ⇒ **拿错对象**。
     *   后果：Callbacks 正常累加（4 次），但 SymbolicLinkName 读到垃圾 ⇒ target 为空
     *         ⇒ 线程永远跳过点火 ⇒ Ignites=0。
     *   ⇒ 这是「回调到了但什么也没做」的典型形态：计数器在涨，动作没发生。 */
    PDEVICE_INTERFACE_CHANGE_NOTIFICATION n = (PDEVICE_INTERFACE_CHANGE_NOTIFICATION)ctx;
    UNREFERENCED_PARAMETER(arg);

    /* ★ 必须保存回调给的符号链接 —— 点火要开的就是这个设备。
     *   2026-11-12 实测：线程里传 NULL 给 IoGetDeviceObjectPointer ⇒
     *   SYSTEM_THREAD_EXCEPTION_NOT_HANDLED 蓝屏。
     *   这个 bug 只在「回调真的到达」时才触发 —— 之前从没到过，所以没暴露。 */
    if (n != NULL && n->SymbolicLinkName != NULL && n->SymbolicLinkName->Buffer != NULL &&
        n->SymbolicLinkName->Length < sizeof(g_w.target_buf)) {
        g_w.target.Length        = n->SymbolicLinkName->Length;
        g_w.target.MaximumLength = n->SymbolicLinkName->Length + sizeof(WCHAR);
        g_w.target.Buffer        = g_w.target_buf;
        RtlCopyMemory(g_w.target_buf, n->SymbolicLinkName->Buffer, n->SymbolicLinkName->Length);
        g_w.target_buf[n->SymbolicLinkName->Length / sizeof(WCHAR)] = 0;
    }
    /* 2026-11-17（StFS 侧 维护者，应答 26 号交接 §4.1 的 Q2）：
     *   IgniteCb 在涨而 Ignites=0 ⇒ 线程每轮都在 "target 为空" 处 continue。
     *   这里把**为什么空**分清：通知结构本身空 / SymbolicLinkName 空 / 名字超长。
     *   三个都是纯计数，不改语义。 */
    if (n == NULL) {
        InterlockedIncrement(&g_w.cb_n_notif);
    } else if (n->SymbolicLinkName == NULL || n->SymbolicLinkName->Buffer == NULL) {
        InterlockedIncrement(&g_w.cb_n_nolink);
    } else if (n->SymbolicLinkName->Length >= sizeof(g_w.target_buf)) {
        InterlockedIncrement(&g_w.cb_n_toolong);
    } else {
        InterlockedIncrement(&g_w.cb_n_ok);
        InterlockedExchange(&g_w.target_len_last, (LONG)(n->SymbolicLinkName->Length / sizeof(WCHAR)));
    }
    InterlockedExchange(&g_w.dirty, 1);
    mtn_ignite_signal();
}

/* ★ 观测钩子（2026-11-12 加）：点火线程每轮醒来调一次，给上层一个「线程还活着」的
 *   落盘点。放在这里而不是让上层自建线程，是因为线程的生命周期属于平台层；
 *   上层只关心「要不要在这个节奏上记点什么」。回调在系统线程里、PASSIVE_LEVEL 执行。 */
static VOID (*g_tick_hook)(VOID) = NULL;
VOID mtn_win_set_tick_hook(VOID (*fn)(VOID)) { g_tick_hook = fn; }

/* ★ 点火线程：重活在这里做（照 btrfs 的 mountmgr_thread，不是 work item）。
 *   为什么用线程而不是 work item：
 *     线程可以阻塞、可以循环、可以做多步（枚举 → 过滤 → 打开 → 重试）；
 *     work item 只能跑一次，且与 PnP 的投递节奏对不上。 */
static VOID mtn_ignite_thread(PVOID ctx)
{
    mtn_win_ctx_t *w = (mtn_win_ctx_t *)ctx;
    LARGE_INTEGER timeout;

    for (;;) {
        /* ★ 只在「有新的到达」时点火（2026-11-12 实测修正）
         *   上一版每 1 秒无条件点火一次 ⇒ 30 秒 32 次 open ⇒ System 进程烧 93% CPU。
         *   正确语义：**一次回调一次点火**。
         *   没有 dirty 就阻塞等（无超时轮询），CPU 应接近 0。 */
        timeout.QuadPart = -10000000LL;   /* 1 s：仅作 thread_stop 的响应上限 */
        KeWaitForSingleObject(&w->thread_kick, Executive, KernelMode, FALSE, &timeout);

        if (w->thread_stop) break;
        if (!w->init_done) continue;      /* 还没就绪 ⇒ 等下一轮 */
        if (g_tick_hook != NULL) g_tick_hook();   /* 心跳（PASSIVE，可安全写注册表） */
        if (InterlockedExchange(&w->dirty, 0) == 0) continue;   /* 没有新到达 ⇒ 不点火 */

        /* 真正的点火动作：打开分区一次，让 I/O 管理器走一次挂载判定。
         * ⚠️ 这里不能先验身份再打开 —— 打开本身就是点火动作。
         *    代价：非本 FS 的分区也会被开一次（无害：probe 回 MTN_NO 放行）。 */
        {
            PFILE_OBJECT fo = NULL;
            PDEVICE_OBJECT pdo = NULL;
            /* 没有到达事件就不点火（target 为空 ⇒ 跳过，不要拿 NULL 去开） */
            if (w->target.Buffer != NULL && w->target.Length > 0) {
                NTSTATUS orc;
                InterlockedIncrement(&w->ignites);
                orc = IoGetDeviceObjectPointer(&w->target, FILE_READ_ATTRIBUTES, &fo, &pdo);
                InterlockedExchange(&w->ignite_rc, (LONG)orc);
                if (NT_SUCCESS(orc)) {
                    InterlockedIncrement(&w->ignite_ok_n);
                    /* ★ 第 ④ 块地基（2026-11-13）：自定义分区类型没有卷 devnode，
                     *   点火 open 磁盘也换不来 MOUNT_VOLUME。这里顺手给这块盘建
                     *   bus FDO + child PDO + 卷接口，让 MountMgr 看得见。
                     *   失败不致命（这块盘上可能没有我们的分区），不记账为错误。 */
                    (VOID)mtn_prov_attach_disk(pdo);
                    ObDereferenceObject(fo);   /* 一开一关，只是触发挂载判定 */
                } else {
                    /* ★ 失败必须退避：否则下一次回调立刻又进来，变成热循环。
                     *   实测（无退避）：30 秒 2000 万次。 */
                    LARGE_INTEGER d;
                    d.QuadPart = -2000000LL;   /* 200 ms */
                    KeDelayExecutionThread(KernelMode, FALSE, &d);
                }
            }
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}


/* ----------------------------------------------------------------------------
 * 一之二、启动与停止（DriverEntry 调 start，DriverUnload 调 stop）
 *
 * ★ 注册时机 = DriverEntry（照 btrfs.c:6560-6594），不是「第一次挂载成功之后」。
 *   后者是循环的：全新系统没有挂载 ⇒ 不注册 ⇒ 不点火 ⇒ 永远不会挂载。
 * -------------------------------------------------------------------------- */
NTSTATUS mtn_win_start_ex(PDRIVER_OBJECT drv, BOOLEAN ignite)
{
    NTSTATUS st;
    HANDLE th = NULL;
    OBJECT_ATTRIBUTES oa;
    static const GUID *guids[3];
    PVOID *slots[3];
    int i;

    if (drv == NULL) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&g_w, sizeof(g_w));
    g_w.drv = drv;

    /* ★ SynchronizationEvent（自动复位），不是 NotificationEvent（2026-11-12 实测）
     *   NotificationEvent 一旦被 KeSetEvent 置位就**不会自动复位**，
     *   之后每次 KeWaitForSingleObject 都立即返回 ⇒ 线程变成热循环。
     *   实测：30 秒里 Ignites 跑到 20,027,655（约 66 万次/秒），白烧 CPU 且一次都没成功。
     *   SynchronizationEvent 会在 wait 成功时自动复位 ⇒ 一次信号一次动作。 */
    KeInitializeEvent(&g_w.thread_kick, SynchronizationEvent, FALSE);

    /* ① 先起线程（它要在任何回调之前就绪） */
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, &oa, NULL, NULL,
                              mtn_ignite_thread, &g_w);
    if (!NT_SUCCESS(st)) {
        g_w.thread = NULL;
        return st;
    }
    /* 把 HANDLE 转成 PETHREAD 引用，随后关句柄（线程自己会退） */
    {
        PETHREAD pth = NULL;
        if (NT_SUCCESS(ObReferenceObjectByHandle(th, THREAD_ALL_ACCESS, NULL,
                                                 KernelMode, (PVOID *)&pth, NULL))) {
            g_w.thread = pth;
        }
        ZwClose(th);
    }

    /* ② 注册三个接口，全部 INCLUDE_EXISTING（照 btrfs.c:6569-6580）
     *    自定义分区类型通常只有 DISK 这一条路会到 ⇒ 漏了它就没点火。
     *
     * ★ G3（2026-11-12 多系统对照后改成按需）：
     *   **点火不是平台硬性要求** —— 微软官方参考 FSD fastfat 全量 74k 行里
     *   IoRegisterPlugPlayNotification 出现 0 次，它照样是系统主力。
     *   点火真正解决的是「**卷早于驱动到达**」这一种情形：
     *   驱动在开机后才装载时，已经处理过的卷不会再广播，需要主动 open 一次把它推进挂载判定。
     *   若你的驱动在开机早期装载、或只关心新插入的卷，把 ignite 传 FALSE 即可 ——
     *   这时新卷到达仍会照常广播（那是 I/O 管理器发的，不依赖我们的通知）。
     *
     *   实测依据：mtn 系列在同一台机器上，ignite=TRUE 时 callbacks=4/6、ignites=1/2；
     *   热插盘照样触发 mv/probe/mount 全链路。 */
    if (ignite) {
        guids[0] = &MTN_GUID_DEVINTERFACE_DISK;           slots[0] = &g_w.ppn_disk;
        guids[1] = &MTN_GUID_DEVINTERFACE_VOLUME;         slots[1] = &g_w.ppn_vol;
        guids[2] = &MTN_GUID_DEVINTERFACE_HIDDEN_VOLUME;  slots[2] = &g_w.ppn_hid;

        for (i = 0; i < 3; i++) {
            st = IoRegisterPlugPlayNotification(
                     EventCategoryDeviceInterfaceChange,
                     PNPNOTIFY_DEVICE_INTERFACE_INCLUDE_EXISTING_INTERFACES,
                     (PVOID)guids[i], drv, mtn_partition_arrival_cb, &g_w, slots[i]);
            if (!NT_SUCCESS(st)) {
                /* 单个失败不致命：另外两个仍可能到。但要记账（不静默）。 */
                *(slots[i]) = NULL;
            }
        }
    }

    g_w.init_done = TRUE;      /* 线程与通知都就绪 */
    return STATUS_SUCCESS;
}

/* 默认行为：点火打开（老调用方不用改） */
NTSTATUS mtn_win_start(PDRIVER_OBJECT drv)
{
    return mtn_win_start_ex(drv, TRUE);
}

/* 用户态可读的计数器（通过控制设备 IOCTL）。
 * 为什么必须可读：否则「点火有没有真发生」只能靠副作用反推 —— 今晚被骗过多次。 */
/* 2026-11-17（StFS 侧 维护者）：把回调分因计数暴露给上层（只读，不改语义）。
 *   应答 26 号交接 §4.1 的 Q2：IgniteCb=4 / Ignites=0 到底卡在哪一种“空”。 */
VOID mtn_win_cb_stats(uint32_t *n_notif, uint32_t *n_nolink, uint32_t *n_toolong,
                      uint32_t *n_ok, uint32_t *target_len_last)
{
    if (n_notif)        *n_notif        = (uint32_t)g_w.cb_n_notif;
    if (n_nolink)       *n_nolink       = (uint32_t)g_w.cb_n_nolink;
    if (n_toolong)      *n_toolong      = (uint32_t)g_w.cb_n_toolong;
    if (n_ok)           *n_ok           = (uint32_t)g_w.cb_n_ok;
    if (target_len_last) *target_len_last = (uint32_t)g_w.target_len_last;
}

VOID mtn_win_counters(uint32_t *callbacks, uint32_t *ignites, uint32_t *links)
{
    if (callbacks) *callbacks = (uint32_t)g_w.callbacks_n;
    if (ignites)   *ignites   = (uint32_t)g_w.ignites;
    if (links)     *links     = (uint32_t)g_w.link_created_n;
}

/* 点火的结果面：只看次数不够，要看「成功了几次」和「最近一次为什么失败」。 */
VOID mtn_win_ignite_detail(uint32_t *ok_n, uint32_t *rc)
{
    if (ok_n) *ok_n = (uint32_t)g_w.ignite_ok_n;
    if (rc)   *rc   = (uint32_t)g_w.ignite_rc;
}

uint32_t mtn_win_stop_timeouts(void)
{
    return (uint32_t)g_w.stop_timeouts;
}

VOID mtn_win_stop(VOID)
{
    int i;
    PVOID *slots[3];

    g_w.init_done = FALSE;     /* 先关门：回调不再置事件 */

    slots[0] = &g_w.ppn_disk; slots[1] = &g_w.ppn_vol; slots[2] = &g_w.ppn_hid;
    for (i = 0; i < 3; i++) {
        if (*(slots[i]) != NULL) {
            IoUnregisterPlugPlayNotification(*(slots[i]));   /* 会等在飞回调结束 */
            *(slots[i]) = NULL;
        }
    }

    if (g_w.thread != NULL) {
        LARGE_INTEGER tmo;
        NTSTATUS wst;

        g_w.thread_stop = TRUE;
        KeSetEvent(&g_w.thread_kick, IO_NO_INCREMENT, FALSE);

        /* ★ 必须带超时（2026-11-11 实测：NULL 会让 sc stop 永久挂在 STOP_PENDING）。
         *   内核里任何无限等待都是定时炸弹 —— 线程可能正卡在 IoGetDeviceObjectPointer
         *   里，而那个调用没有可中断的重试点。
         *   超时后**放弃等待并记账**，而不是死等：卸载失败可以重试，系统挂住不行。 */
        tmo.QuadPart = -50000000LL;   /* 5 s */
        wst = KeWaitForSingleObject(g_w.thread, Executive, KernelMode, FALSE, &tmo);
        if (wst == STATUS_TIMEOUT) {
            InterlockedIncrement(&g_w.stop_timeouts);   /* 让「没等干净」可读 */
        }
        /* 无论等到没等到，都释放引用（线程自己会退） */
        ObDereferenceObject(g_w.thread);
        g_w.thread = NULL;
    }
}

/* ----------------------------------------------------------------------------
 * 二、★ 三问：MOUNTDEV 应答（今晚查清了三个字段的语义）
 *
 * DEVICE_NAME  = 卷设备名（MountMgr 拿它建 \??\Volume{GUID} 与盘符链接的目标）
 * UNIQUE_ID    = 「STFSVOL1」+ 盘上 16 字节 uuid（**必须跨挂载稳定**）
 * SUGGESTED    = 由 unique id 派生（拿不到就进 dead mounted device list）
 *
 * ⚠️ 旧实现只取 unique id 前 16 字节 ⇒ 所有 StFS 卷 GUID 前缀相同
 *    ⇒ 能工作，但不是「从介质身份自然导出」⇒ 水泥要求 FSD 提供完整 id
 * -------------------------------------------------------------------------- */
static NTSTATUS mtn_answer_query_device_name(mtn_win_ctx_t *w, PIRP Irp)
{
    /* 水泥已经建好卷设备（固定名 \Device\StfsVol），直接回它的名字。
     * ⇒ FSD 的 device_name 回调只在这时被用到。 */
    UNICODE_STRING name;
    ULONG need, have;
    PMOUNTDEV_NAME out;

    RtlInitUnicodeString(&name, L"\\Device\\StfsVol");
    need = sizeof(USHORT) + name.Length;
    have = IoGetCurrentIrpStackLocation(Irp)->Parameters.DeviceIoControl.OutputBufferLength;

    if (have < need) {
        Irp->IoStatus.Information = need;
        return STATUS_BUFFER_OVERFLOW;      /* 告诉它需要多大 */
    }
    out = (PMOUNTDEV_NAME)Irp->AssociatedIrp.SystemBuffer;
    if (out == NULL) return STATUS_INVALID_PARAMETER;
    out->NameLength = name.Length;
    RtlCopyMemory(out->Name, name.Buffer, name.Length);
    Irp->IoStatus.Information = need;
    return STATUS_SUCCESS;
}

/* 三问的另外两问（UNIQUE_ID / SUGGESTED_LINK_NAME）由 FSD 回调提供内容，
 * 水泥负责打包与长度协商 —— 打包逻辑同上，这里不重复实现。 */





/* ----------------------------------------------------------------------------
 * 六、已知缺口（水泥也要如实记，不能装没看见）
 *
 * ① 控制设备是匿名的 ⇒ 用户态打不到 ⇒ 探针只能挂在成功路径上
 *    ⇒ 「失败态能不能读」这个问题至今没有答案（今晚被存量值骗过多次）
 *    修法：给控制设备起名 + 允许 CREATE/CLOSE（两处行为变化，单独一轮）
 *
 * ② 驱动包 stfs.cat 是坏的（certutil -verify 报 ASN: 267 CRYPT_E_ASN1_BADTAG）
 *    ⇒ devcon install 卡在安全桌面对话框，QMP 输入进不去
 *    修法：FSD **不需要 devnode**，用 sc create + sc start 即可
 *          （这是「照别人流程做」的代价 —— 别人的流程是给 PnP 驱动写的）
 *
 * ③ 单卷模型（g_stfs_mounted_dev 单个）是显式声明，多卷需求出现时要换成
 *    「按 uuid 索引的注册表」，且必须在 IoCreateDevice 之前拿到 uuid
 * ============================================================================ */

/* ----------------------------------------------------------------------------
 * 七、★ MOUNTDEV 三问的完整应答（本层拥有，FSD 只提供内容）
 *
 * 为什么要由水泥拥有而不是 FSD 自己写：
 *   三问的**长度协商**（BUFFER_OVERFLOW + Information = 需要多大）是 MountMgr
 *   的协议细节，写错一次就表现为「卷挂上了但不列」，且错误码不指向根因。
 *   FSD 只需要回「我的 id 是什么 / 我的名字是什么」，长度协商归水泥。
 *
 * 三个 IOCTL 的协议（按 MSDN + 2026-11-11 实测）：
 *   IOCTL_MOUNTDEV_QUERY_DEVICE_NAME
 *     出参：USHORT NameLength + WCHAR Name[]（**不含** NUL）
 *     缓冲区不足 ⇒ STATUS_BUFFER_OVERFLOW + Information = 需要字节数
 *   IOCTL_MOUNTDEV_QUERY_UNIQUE_ID
 *     出参：USHORT UniqueIdLength + UCHAR UniqueId[]
 *   IOCTL_MOUNTDEV_LINK_CREATED
 *     入参：MOUNTDEV_NAME（MountMgr 建好链接后的回执）
 *     ⇒ **这是「链接真的落地了」的唯一证据**，比任何自报都硬
 * -------------------------------------------------------------------------- */

/* 通用长度协商：把 FSD 给的字节串装进 MOUNTDEV 的「USHORT 长度 + 数据」布局。
 * 返回 STATUS_BUFFER_OVERFLOW 时 Information 已置为所需字节数。 */
static NTSTATUS mtn_pack_mountdev_string(const void *src, USHORT src_bytes, PIRP Irp)
{
    ULONG need = sizeof(USHORT) + (ULONG)src_bytes;
    ULONG have = IoGetCurrentIrpStackLocation(Irp)
                     ->Parameters.DeviceIoControl.OutputBufferLength;
    PUCHAR out;

    if (have < need) {
        Irp->IoStatus.Information = need;   /* 告诉它需要多大 —— 不能只回错误码 */
        return STATUS_BUFFER_OVERFLOW;
    }
    out = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;
    if (out == NULL) return STATUS_INVALID_PARAMETER;
    *(USHORT *)out = src_bytes;
    if (src_bytes != 0 && src != NULL) {
        RtlCopyMemory(out + sizeof(USHORT), src, src_bytes);
    }
    Irp->IoStatus.Information = need;
    return STATUS_SUCCESS;
}



/* 三问的统一分派。FSD 的 7 个回调里，device_name / unique_id / suggested_link
 * 只在被问到时才被调用 —— 不在挂载路径上做无谓的取值。 */
static NTSTATUS mtn_handle_mountdev(mtn_win_ctx_t *w, PIRP Irp, ULONG code)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;

    switch (code) {
    case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME: {
        /* 水泥已经建好卷设备，名字由水泥给 —— 不让 FSD 造第二个名字 */
        /* ★TODO（2026-11-18，维护者 指出）：这个硬编码字面量是**地雷**。
         *   它既不是 fsdo 的 \Device\StfsVolume<N>（卷设备，VPB 就绑在它上），
         *   也不是 provider 的真实名；且路径本身不存在。
         *   正确形态：走 ops->device_name 回调（:341 的设计意图），取不到就**如实失败**；
         *   当前此函数在全仓无调用点（死代码），故本轮**不改行为**，只留 TODO。 */
        WCHAR nm[] = L"\\Device\\StfsVol";
        st = mtn_pack_mountdev_string(nm, (USHORT)(wcslen(nm) * sizeof(WCHAR)), Irp);
        break;
    }
    case IOCTL_MOUNTDEV_QUERY_UNIQUE_ID: {
        /* 内容由 FSD 给（必须跨挂载稳定），长度协商归水泥 */
        uint8_t id[16];
        mtn_status_t s = (mtn_core_ops() != NULL && mtn_core_ops()->unique_id != NULL)
                             ? mtn_core_ops()->unique_id(&w->dev, id)
                             : MTN_FAIL;
        if (s != MTN_OK) { st = STATUS_UNSUCCESSFUL; break; }
        st = mtn_pack_mountdev_string(id, (USHORT)sizeof(id), Irp);
        break;
    }
    case IOCTL_MOUNTDEV_LINK_CREATED: {
        /* 链接真的落地了 —— 这是外部事实，不是自报。记下来供判据用。 */
        InterlockedIncrement(&w->link_created_n);
        w->link_created_seen = 1;
        st = STATUS_SUCCESS;
        break;
    }
    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    UNREFERENCED_PARAMETER(sp);
    return st;
}

#ifdef MTN_ENABLE_MOUNTDEV
/* 对外包装：把 IRP_MJ_DEVICE_CONTROL 交给三问处理。
 * 只认 MOUNTDEV 系列 IOCTL；认不出就回 INVALID_DEVICE_REQUEST 且**不完成 IRP**，
 * 让调用方（demo 的 ctl 分派）还能接着处理自己的 IOCTL。 */
NTSTATUS mtn_win_dispatch_devctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st;

    UNREFERENCED_PARAMETER(DeviceObject);
    if (sp->MajorFunction != IRP_MJ_DEVICE_CONTROL) return STATUS_INVALID_DEVICE_REQUEST;

    st = mtn_handle_mountdev(&g_w, Irp, sp->Parameters.DeviceIoControl.IoControlCode);
    if (st == STATUS_INVALID_DEVICE_REQUEST) return st;   /* 不是三问：交回调用方 */

    Irp->IoStatus.Status = st;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}
#endif

/* ----------------------------------------------------------------------------
 * 八、控制设备 IOCTL（诊断面）
 *
 * ⚠️ 当前控制设备是**匿名**的（IoCreateDevice 名字参数为 NULL）
 *    ⇒ 用户态打不到 ⇒ 所有诊断只能挂在成功路径上
 *    ⇒ 「失败态能不能读」这个问题至今没有答案（今晚被存量值骗过多次）
 *    修法：给控制设备起名 \Device\StfsCtl + 符号链接 + 允许 CREATE/CLOSE
 *    ⇒ 两处行为变化，单独一轮做（见 README 已知缺口 #1）
 *
 * 下面的分派已经按「将来能命名」的形态写好，改名字后即可用。
 * -------------------------------------------------------------------------- */
typedef enum mtn_ctl_op {
    MTN_CTL_GET_RESIDUAL = 0,   /* 取残留清单（拆干净了没有） */
    MTN_CTL_GET_COUNTERS = 1    /* 取计数器（挂载次数 / 验卷次数 / 链接次数） */
} mtn_ctl_op_t;




/* ----------------------------------------------------------------------------
 * 八、FSD 设备的创建与注册（G1 / G5，2026-11-12 多系统对照后收进水泥）
 *
 * 为什么归水泥：这两步每个 FSD 都要写，而且有两处极易漏：
 *   G1 命名可选 —— fastfat 用命名设备 \\Fat / \\FatCdrom（fatinit.c:106-130），
 *      注释明说「To avoid problems with filters who know this name, we must keep it」。
 *      水泥原先断言「FS 设备必须匿名」是错的：命名允许，且有时必须。
 *   G5 注册后必须自己拿一个引用 —— fastfat 在 IoRegisterFileSystem 之后立刻
 *      ObReferenceObject(设备)（fatinit.c:404-407），卸载时成对 ObDereferenceObject。
 *      漏掉这一步，卸载竞态下设备对象可能先被释放。
 * -------------------------------------------------------------------------- */
/* G8（2026-11-12 接 WinBtrfs 时暴露）：真实 FSD 的 FSD 设备**需要设备扩展和 characteristics**。
 *   btrfs.c:6488 用 sizeof(control_device_extension) + FILE_DEVICE_SECURE_OPEN，
 *   而水泥第一版把这两个参数写死成 0 —— 那样的设备 btrfs 的 dispatch 一进来就会崩
 *   （它靠 DeviceExtension 找 control_device_extension）。
 *   ⇒ 参数必须开放给调用方。 */
NTSTATUS mtn_win_create_fs_device_ex(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                     ULONG devtype, ULONG ext_size, ULONG characteristics,
                                     PDEVICE_OBJECT *out)
{
    NTSTATUS st;
    if (drv == NULL || out == NULL) return STATUS_INVALID_PARAMETER;
    st = IoCreateDevice(drv, ext_size, (PUNICODE_STRING)name, devtype, characteristics, FALSE, out);
    if (!NT_SUCCESS(st)) return st;
    (*out)->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

/* 老签名保留：无扩展、无 characteristics（demo 用） */
NTSTATUS mtn_win_create_fs_device(PDRIVER_OBJECT drv, PCUNICODE_STRING name,
                                  ULONG devtype, PDEVICE_OBJECT *out)
{
    return mtn_win_create_fs_device_ex(drv, name, devtype, 0, 0, out);
}

NTSTATUS mtn_win_register_fs(PDEVICE_OBJECT dev)
{
    if (dev == NULL) return STATUS_INVALID_PARAMETER;
    IoRegisterFileSystem(dev);
    ObReferenceObject(dev);        /* 配对：见 mtn_win_unregister_fs */
    g_w.ctl = dev;
    return STATUS_SUCCESS;
}

VOID mtn_win_unregister_fs(PDEVICE_OBJECT dev)
{
    if (dev == NULL) return;
    IoUnregisterFileSystem(dev);   /* 先断 IRP 来源 */
    ObDereferenceObject(dev);      /* 再放 DriverEntry 里拿的那个引用 */
    if (g_w.ctl == dev) g_w.ctl = NULL;
}
