/* ============================================================================
 * 水泥（Cement）· Windows 文件系统适配契约
 * ----------------------------------------------------------------------------
 * 水泥不建房子，它让任何砖都能砌上墙。
 * 它不实现文件系统，它让任何自定义 FSD 能挂到 Windows 上。
 *
 * 定位（见 CEMENT-FLOW.md）：
 *   支线（各平台驱动）──依赖──▶ 水泥契约 ──依赖──▶ 公开 API ──依赖──▶ 核库
 *
 * 水泥负责五件事 —— **每条都标了真实状态，别把「实现了」当「接线了」**：
 *   ① 点火（按需）  卷**早于驱动到达**时，注册通知 + open 一次把它推进挂载判定。
 *                  驱动在开机早期装载、或只关心新插入的卷时**不需要**它
 *                  （微软官方 fastfat 全量 74k 行零次 IoRegisterPlugPlayNotification，照样是主力 FSD）。
 *                  用 mtn_win_start_ex(drv, FALSE) 关掉。
 *   ② 三问（默认关）MOUNTDEV 的 DEVICE_NAME / UNIQUE_ID / SUGGESTED_LINK_NAME 路由与打包。
 *                  实现是有的，但**默认没接到分派上** —— 回答 QUERY_DEVICE_NAME 会让 MountMgr
 *                  替我们建 \??\Volume{GUID} 链接，那是「谁给卷起名」的外部表现变化。
 *                  要用就加 -DMTN_ENABLE_MOUNTDEV。
 *   ③ 验卷          已接线：MOUNT_VOLUME 分派里 IRP_MN_VERIFY_VOLUME → ops->verify，
 *                  且与 LOAD_FILE_SYSTEM 严格拆开。
 *   ④ 接口发布      **未实现**（GUID_DEVINTERFACE_VOLUME）。自定义分区类型的卷要自己发布，
 *                  否则 Windows 不建卷设备 ⇒ 没有 MOUNT_VOLUME 广播（2026-11-13 实测）。
 *   ⑤ 拆除配对      已接线：反注册 / 删设备 / **逐卷 unmount** / 残留六项可读。
 *
 * 每一条都不是设计出来的，是实测出来的（不做会怎样见注释与 CONFORMANCE-multi-fs.md）。
 * ============================================================================ */
#ifndef MTN_FS_OPS_H
#define MTN_FS_OPS_H

#include <stdint.h>

#ifndef NULL
#define NULL ((void *)0)
#endif

/* 水泥不依赖 libc：内核态没有 memset/memcpy。
 * 平台层与核心共用这两个原语，语义与 C 标准库一致（不做任何额外事）。 */
void mtn_memzero(void *dst, uint32_t n);
void mtn_memcopy(void *dst, const void *src, uint32_t n);

#ifdef __cplusplus
extern "C" {
#endif

/* ----------------------------------------------------------------------------
 * 一、状态码
 * 水泥只认「成功 / 拒绝 / 暂时不能 / 致命」四档，不暴露 NTSTATUS。
 * 由水泥映射到平台错误码 —— 这样 FSD 不需要知道 Windows 的错误域。
 * -------------------------------------------------------------------------- */
typedef enum mtn_status {
    MTN_OK          = 0,   /* 成功 */
    MTN_NO          = 1,   /* 不是我的（身份不符）；调用方应放行给别人 */
    MTN_NOT_NOW     = 2,   /* 暂时不能（瞬态错）；**不要**因此卸载或拒绝 */
    MTN_FAIL        = 3    /* 致命（介质变了 / 不可恢复）；调用方应卸载 */
} mtn_status_t;

/* ----------------------------------------------------------------------------
 * 二、设备句柄（水泥给，FSD 只读用）
 *
 * 水泥保证：
 *   · sectors / sector_size 来自真实几何（WinQueryBytes），**不是估算**
 *   · read/write 的 buffer 由水泥分配对齐，FSD 不需要管对齐
 *   · timeout_ms 生效；超时返回 MTN_NOT_NOW（不是 MTN_FAIL）
 * -------------------------------------------------------------------------- */
typedef struct mtn_device mtn_device_t;

typedef struct mtn_device_ops {
    /* 读：offset 是字节偏移，len 是字节数。必须整段读满，否则 MTN_NOT_NOW。 */
    mtn_status_t (*read )(mtn_device_t *d, uint64_t off, void *buf, uint32_t len);
    mtn_status_t (*write)(mtn_device_t *d, uint64_t off, const void *buf, uint32_t len);
    /* 真实几何 */
    uint64_t     (*sectors)(mtn_device_t *d);        /* 总扇区数（512B 扇区） */
    uint32_t     (*sector_size)(mtn_device_t *d);    /* 设备块大小（通常 512/4096） */
} mtn_device_ops_t;

/* 设备对象（平台无关部分；平台层把它嵌在自己的扩展里）
 * 平台句柄放 plat 里，水泥核心不解释它。 */
struct mtn_device {
    const mtn_device_ops_t *ops;
    void                   *plat;      /* 平台私有（PDEVICE_OBJECT / 文件描述符 …） */
    uint64_t                sectors;   /* 缓存自真实几何 */
    uint32_t                sector_size;
};

/* ----------------------------------------------------------------------------
 * 三、★ 你必须实现的（FSD 的全部义务）
 *
 * 判据纪律（见 CEMENT-FLOW.md §九）：
 *   · 每个函数要么确定成功，要么确定失败；**不许**回「看起来接上了」
 *   · 失败要能区分「不是我的」（MTN_NO）与「暂时不能」（MTN_NOT_NOW）
 *     —— 因为前者该放行，后者该重试，混了就会误卸或死等
 * -------------------------------------------------------------------------- */
typedef struct mtn_fs_ops {
    /* ① 身份：这是不是我的卷？
     *    读介质、验签名。MTN_NO ⇒ 水泥放行给别人（链式挂载继续）。 */
    mtn_status_t (*probe)(mtn_device_t *dev);

    /* ② 卷身份：16 字节，**必须跨挂载稳定**（否则每次都是新卷，MountMgr 找不到持久名）。
     *    建议：磁盘 uuid（不是分区号、不是时间戳）。 */
    mtn_status_t (*unique_id)(mtn_device_t *dev, uint8_t out16[16]);

    /* ③ 设备名：MountMgr 用它建 \??\Volume{GUID} 与盘符链接的目标。
     *    水泥已经建好卷设备，直接回它的名字即可（不要自己再造一个）。 */
    mtn_status_t (*device_name)(mtn_device_t *dev, uint16_t *buf, uint32_t cap_chars);

    /* ④ 建议链接名：由 unique_id 派生，形如 \??\Volume{...}。
     *    水泥会校验它与 unique_id 的一致性；不一致就用地自己的。 */
    mtn_status_t (*suggested_link)(const uint8_t id16[16], uint16_t *buf, uint32_t cap_chars);

    /* ⑤ 验卷：介质还在吗？
     *    MTN_OK      ⇒ 卷还在，继续
     *    MTN_FAIL    ⇒ 介质变了 / 不在了 ⇒ 水泥卸载（由 I/O 管理器完成）
     *    MTN_NOT_NOW ⇒ 瞬态错 ⇒ 水泥**不卸**，等下一次
     *    ⚠️ 三层保护（水泥侧也做，但 FSD 侧先做更省）：默认不杀、重试一次、瞬态不卸 */
    mtn_status_t (*verify)(mtn_device_t *dev);

    /* ⑥ 挂载 / 卸载（水泥已处理好卷设备、provider、接口发布之后再调你）
     *
     *    vpb 是 I/O 管理器在**挂载 IRP 里给**的 VPB —— fastfat 全量源码里
     *    IoCreateVpb 出现 0 次，说明 VPB 从来不是 FS 建的（fsctrl.c:805 取
     *    IrpSp->Parameters.MountVolume.Vpb）。FS 的义务是把卷设备填进
     *    Vpb->DeviceObject（fsctrl.c:1141），否则「卷挂上了但不列」。
     *    类型是 void*，水泥不解释它；Windows 侧就是 PVPB。
     */
    mtn_status_t (*mount  )(mtn_device_t *dev, void *vpb, void **out_ctx);
    void          (*unmount)(void *ctx, void *vpb);

    /* ⑦ 可选：**IRP 驱动**的挂载（2026-11-13 接 WinBtrfs 时加的）
     *
     *    真实 FSD 的挂载函数多半是 IRP 驱动的：btrfs 的 mount_vol(DeviceObject, Irp)
     *    自己解析 IrpSp->Parameters.MountVolume、自己建卷设备、自己填 Vpb、**自己完成 IRP**。
     *    硬要它塞进 mount(dev, vpb, out_ctx) 就会变成「水泥完成一次、FS 再完成一次」⇒ 崩。
     *
     *    所以这里给一条明确的所有权规则：
     *      · 实现 mount_irp ⇒ 水泥在 MOUNT_VOLUME 上**优先调它**，且**不再单独调 probe**
     *        （真实 FSD 的 mount 内部自带认卷：btrfs 的 mount_vol 第一件事就是 is_btrfs_volume）
     *      · **FSD 不要自己 IoCompleteRequest** —— 只返回状态，IRP 由水泥在分派尾部完成。
     *        （btrfs 的 mount_vol 就是这样：靠外层 drv_file_system_control 统一完成。
     *          第一版写成「FSD 负责完成」，结果非本 FS 的卷 IRP 永远没人完成 ⇒ 整机挂死。）
     *      · 返回 MTN_OK ⇒ 水泥记一次挂载成功；MTN_NO ⇒ 视为「不是我的卷」
     *      · 不实现（NULL）⇒ 走 mount(dev, vpb, out_ctx)，IRP 由水泥完成
     */
    mtn_status_t (*mount_irp)(mtn_device_t *dev, void *vpb, void *irp, void **out_ctx);

    /* 预留：结构体扩展（只增不减）。水泥按这个值判版本。 */
    uint32_t struct_size;
} mtn_fs_ops_t;

/* ----------------------------------------------------------------------------
 * 四、★ 水泥提供给你的
 * -------------------------------------------------------------------------- */

/* 注册一个 FSD。driver_object 是 WDM 的 PDRIVER_OBJECT（void* 以免本头依赖 WDK）。
 * 返回 MTN_OK 表示水泥已接管全部平台事务。 */
mtn_status_t mtn_register(void *driver_object, const mtn_fs_ops_t *ops);

/* 卸载时反注册（水泥会等回调退完再返回）。 */
void mtn_unregister(void);

/* 诊断：把残留清单写进平台日志（拆干净了没有，第一次成为能读出来的数）。
 * 判据：每一项都应为 0；非 0 表示对应资源没释放。 */
typedef struct mtn_residual {
    /* ★ 2026-11-13 宽度修正（StFS 侧 width_audit 发现，属实）：
     *   这些字段里有**地址/句柄语义**的（relkey_left 是 worker 句柄，root_left 是 root 设备/接口），
     *   x64 上指针是 8 字节，用 uint32_t 会被截断；B7 把簇号/地址域放宽到 u64 之后，
     *   任何地址型残留量都不能再用 32 位 —— 16 TiB 以上的真盘（4 KiB 簇）就会撞哨兵。
     *   六个字段统一 u64：计数量级永远到不了 2^32，加宽不损失信息，只消除截断。
     *   ⚠️ 这是**契约宽度变更**：消费方必须用同一份头重新编译（结构体没有版本字段）。 */
    uint64_t vol_left;      /* 还有已挂载卷（计数） */
    uint64_t prov_left;     /* provider 栈还在（计数） */
    uint64_t relkey_left;   /* worker 句柄没关（**句柄/地址语义**） */
    uint64_t root_left;     /* 自报 root 设备/接口还在（**地址语义**） */
    uint64_t pool_left;     /* 设备扩展资源未释放（计数） */
    uint64_t child_left;    /* child 卷没拆（计数） */
} mtn_residual_t;

void mtn_residual_get(mtn_residual_t *out);

/* 平台层每次挂载/卸载后调用，把活卷数报给核心（残留量里的 vol_left 用它）。
 * 2026-11-13 多卷：之前 vol_left 恒为 0，那条判据等于没测。 */
void mtn_core_note_volume(uint32_t live);

/* 当前注册的 ops（只读；未注册时 NULL）。平台层用它回答 MOUNTDEV 三问。 */
const mtn_fs_ops_t *mtn_core_ops(void);

/* ----------------------------------------------------------------------------
 * 五、★ 水泥核心提供的平台无关构件（各平台适配层直接调，不要重写）
 * -------------------------------------------------------------------------- */

/* 身份校验：probe → unique_id → device_name，并拒绝全零 id。
 * 返回 MTN_NO ⇒ 不是我的卷，调用方应放行给别人（链式挂载继续）。 */
mtn_status_t mtn_check_identity(const mtn_fs_ops_t *ops, mtn_device_t *dev,
                                uint8_t out_id[16], uint16_t *out_name, uint32_t cap);

/* 验卷的原始读介质动作（平台层提供：只读打开 + 读 LBA0 验签名） */
typedef mtn_status_t (*mtn_verify_raw_fn)(void *ctx);

/* 验卷三层保护：重试一次 / 瞬态不卸 / 只有确定性失败才判 FAIL。
 * out_attempts 回本次实际尝试次数（1 或 2）。 */
mtn_status_t mtn_verify_guarded(mtn_verify_raw_fn raw, void *ctx,
                                uint32_t *out_attempts);

/* 拆除步骤（按创建的反序排；由平台层填） */
typedef struct mtn_teardown_step {
    const char   *name;
    mtn_status_t (*fn)(void *ctx);
    void         *ctx;
} mtn_teardown_step_t;

/* 按序拆除：某一步失败也继续往下拆（半拆比不拆更糟），返回第一个失败码。 */
mtn_status_t mtn_teardown(const mtn_teardown_step_t *steps, uint32_t n,
                          mtn_residual_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MTN_FS_OPS_H */
