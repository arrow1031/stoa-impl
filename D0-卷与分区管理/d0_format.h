/*
 * d0_format.h — 格式化入口：**分区内 StFS 卷结构的摆位与产出**（归属：开发包 `D0-卷与分区管理`）
 * ============================================================================
 * 契约出处：开发包 §4.8（`AC-D0.24` / `AC-D0.25`）、`10-公共约定` §14.4 / §16.1 / §16.2、
 *           `stfs_disk_layout.h`（包 `20`，**盘上布局公式的唯一实现点**）。
 *
 * 本模块做两件事（都只有一件正确做法）：
 *
 *   ① `d0_format_layout()` —— **摆位计算**：调用包 `20` 的布局接口
 *      （`stfs_layout_secondary_ledger_lba()` / `stfs_layout_secondary_ledger_usable()` /
 *      `stfs_layout_boot_table_backup_lba()`）与布局常量产出"主/副总账、引导文件表主/副、
 *      事件区"的 LBA。**纯函数**：不碰设备、不做 IO、零动态分配。
 *      ⚠️ **本模块内不得出现任何推导公式的重写**（不得再写 `(cap / 2) & ~(align - 1)`
 *      或 `secondary + STFS_LAYOUT_LEDGER_SECTORS` 一类）——那是 `10-公共约定` §14.4
 *      的 F 段机器强制项（`verify/check_deps.py` + `verify/rule_registry.py`）。
 *      消费者只调用所有者的实现点。
 *
 *   ② `d0_format_volume()` —— **卷结构产出**：按 ① 算出的摆位，把 StFS 卷结构
 *      （v1 总账前缀 + 扩展记录 + 引导文件表主/副）写进分区。
 *      落盘实现**不是本包自建**：本包把它委托给元数据引擎（包 `40`）的公开入口
 *      `stfs_meta_ledger_format()`——"盘上结构怎么写"归包 40，"卷建在分区哪个位置、
 *      分几个 LBA 给谁"归本包（这正是 `AC-D0.24` 的边界）。故本模块**不出现**
 *      `stfs_disk_ledger_t` 的字段级填充，也不 include 任何别包的**内部**头。
 *
 * 设备面：本包**不打开设备**（`AC-D0.26` 的死线扫描覆盖本文件）。设备描述符与
 * 安全路径上下文一律由调用方提供（与包 20/30/40 的"状态在调用方"同一条纪律）；
 * 卷在设备内的起始偏移、以及"设备块大小 ↔ 512 B FS 扇区"的换算，唯一所有者是包 `20`。
 *
 * 错误码一律**复用** `stfs.h` 与两侧包已有的负值域，本包**不新增错误码**。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_FORMAT_H
#define STFS_D0_FORMAT_H

#include "stfs.h"
#include "stfs_disk_layout.h"   /* 包 20 的布局常量与唯一实现点（公开头，只读消费） */
#include "safepath.h"           /* 包 20：设备描述符与安全路径上下文 */
#include "meta.h"               /* 包 40：卷结构产出（公开 API） */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 摆位结果
 * ========================================================================== */

/**
 * 分区内 StFS 卷的固定摆位（LBA 一律以 **FS 扇区**为单位、相对**分区起始**）。
 *
 * 全部字段都是"从所有者处取来"的，本结构只做**搬运与汇报**：
 *   · `primary_ledger_lba` / `primary_boot_table_lba` / `primary_event_log_lba`
 *     —— 包 20 的布局常量；
 *   · `secondary_ledger_lba` / `boot_table_backup_lba` —— 包 20 的推导实现点；
 *   · `secondary_usable == 0` ⇒ 分区过小、**副总账无立足区**，此时
 *     `secondary_ledger_lba` / `boot_table_backup_lba` 恒为 0（**不假装知道**）。
 */
typedef struct d0_format_layout {
    uint64_t primary_ledger_lba;
    uint64_t primary_boot_table_lba;
    uint64_t primary_event_log_lba;
    uint64_t secondary_ledger_lba;     /* 0 = 无立足区 */
    uint64_t boot_table_backup_lba;    /* 0 = 无立足区 */
    uint64_t min_partition_sectors;    /* 包 20 的"副总账立足"下限（原样汇报） */
    uint64_t total_sectors;            /* 参与推导的卷容量（调用方原样汇报） */
    uint32_t secondary_usable;         /* 1 = 副总账有立足区 */
    uint32_t reserved0;
} STFS_ALIGN8 d0_format_layout_t;

/* ==========================================================================
 * 2. 产出请求与结果
 * ========================================================================== */

/**
 * 产出请求。
 *
 * `uuid` / `fs_type_guid` 是**显示序**（GUID 字符串的书写顺序）——与包 `40` 的
 * `stfs_meta_format_request_t` 同一口径。做字节序转换的唯一实现点在 `D0`（`AC-D0.5`）
 * 与共享夹具；本结构只**收**已转换好的字节，故本模块不出现任何端序置换。
 *
 * `journal_total_bytes == 0` ⇒ 取包 `40` 的默认值（不在这里发明一个数）。
 */
typedef struct d0_format_request {
    uint32_t struct_size;
    uint32_t cluster_size;             /* 4096 / 16384 / 65536 */
    stfs_cluster_t root_log_cluster;        /* B7：地址域 u64 */
    stfs_cluster_t checkpoint_cluster;      /* B7：地址域 u64 */
    stfs_cluster_t crossfile_start_cluster; /* B7：地址域 u64 */
    uint32_t crossfile_clusters;            /* 计数域：保持 u32 */
    uint64_t journal_total_bytes;      /* 0 = 由包 40 的默认策略决定 */
    uint64_t vol_attrs;                /* STFS_VOLATTR_* */
    uint8_t  uuid[16];
    uint8_t  fs_type_guid[16];         /* 显示序 */
    char     label[STFS_META_LABEL_BYTES];
} STFS_ALIGN8 d0_format_request_t;

/** 产出结果：摆位 + 两层各自的返回码（哪一层失败必须能分辨）。 */
typedef struct d0_format_result {
    uint32_t struct_size;
    uint32_t reserved0;
    d0_format_layout_t layout;
    uint64_t volume_sectors;           /* 交给包 40 的卷容量 */
    int32_t  format_rc;                /* 包 40 的产出返回码 */
    int32_t  reserved1;
} STFS_ALIGN8 d0_format_result_t;

/* ==========================================================================
 * 3. 入口
 * ========================================================================== */

/**
 * 摆位计算（`AC-D0.24` 的"调用既有布局常量、不自己发明盘上布局"那一半）。
 *
 * 参数：`total_sectors` = 分区容量（FS 扇区数，> 0）。
 *
 * 错误：
 *   · `out == NULL` / `total_sectors == 0` ⇒ `STFS_ERR_INVALID_ARG`；
 *   · 分区放不下"兼容区 + 主总账 + 引导表 + 事件区"（主总账区末 LBA ≥ 容量）
 *     ⇒ `STFS_ERR_NO_SPACE`（**不静默截断**）；
 *   · 放得下但副总账无立足区 ⇒ **成功**返回，`secondary_usable = 0`、副地址为 0
 *     （"卷小"是如实汇报，不是错误——是否允许由调用方裁定）。
 */
stfs_status_t d0_format_layout(uint64_t total_sectors, d0_format_layout_t *out);

/**
 * 产出卷结构（`AC-D0.24` 的"格式化入口调用既有布局接口产出 StFS 卷结构"）。
 *
 * 语义（顺序即契约）：
 *   ① 先算摆位（`d0_format_layout`）——放不下即报错，**不触碰设备**；
 *   ② 副总账无立足区 ⇒ `STFS_ERR_NO_SPACE`（包 `40` 的总账格式**要求双份**，
 *      故不带着不确定继续写，避免"写了一半的卷"）；
 *   ③ 委托包 `40` 的 `stfs_meta_ledger_format()` 产出卷结构：
 *      v1 总账前缀 + 扩展记录 + 引导文件表（主/副）——**落盘实现只有一个所有者**。
 *
 * 设备面的前置条件（由调用方保证，与包 40 的格式化入口一致）：
 *   · `ctx->storage.safe.device` 已绑定到**该分区**的设备描述符；
 *     若卷建在分区里（起始偏移 ≠ 0），调用方须先经包 `20` 的
 *     `stfs_sp_offset_attach()` 把偏移包装成设备——**换算归包 20**；
 *   · `ctx->storage.partition_sectors` 已填为该分区容量（否则包 40 向设备探询）。
 *
 * 本函数**不分配内存、不打开设备、不打印**（`AC-D0.30` / `AC-D0.26` 的机器扫描面）。
 * `ctx` 的内存与后续释放一律归调用方；本函数不持有任何指针到返回之后。
 */
stfs_status_t d0_format_volume(stfs_meta_context_t *ctx,
                               const d0_format_request_t *req,
                               uint64_t volume_sectors,
                               d0_format_result_t *out);

/*
 * 半格式化补全（1a）：把**意图记录**（`d0_marker_t`，见 `d0_format_marker.h`）重放成
 * 本包的产出请求。唯一用途 = `--resume` 那条离线补全路径：它只调**同一批所有者**
 * （`d0_format_volume` → 包 40 的 `stfs_meta_ledger_format`），不新造第二份构造。
 *
 * 为什么映射放在本文件而不是 marker 文件：`d0_format_marker.h` 若引 `d0_format.h` 会成环
 *（后者引 meta.h / safepath.h）。故本包只在这里做**一次**字段映射（不写第二份）。
 */
struct d0_marker;   /* 前向声明：类型定义在 d0_format_marker.h（调用方须自行包含） */
stfs_status_t d0_marker_to_format_request(const struct d0_marker *m,
                                          d0_format_request_t *out);

/* ==========================================================================
 * 4. 编译期锁定（`AC-D0.28` 的同一纪律：尺寸漂移必须编译期失败）
 * ========================================================================== */

STFS_STATIC_ASSERT(sizeof(d0_format_layout_t) == 64u,
                   "d0_format_layout_t 的 sizeof 必须为 64（8 字节对齐下无隐式填充）");
STFS_STATIC_ASSERT(sizeof(d0_format_request_t) == 152u,
                   "d0_format_request_t 的 sizeof 必须为 152（B7：三个簇号 u32→u64 ⇒ 136→152，"
                   "含 crossfile_clusters 与 journal_total_bytes 之间 4 B 显式对齐空位）");
STFS_STATIC_ASSERT(sizeof(d0_format_result_t) == 88u,
                   "d0_format_result_t 的 sizeof 必须为 88");

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_FORMAT_H */

/* --------------------------------------------------------------------------
 * E4：**卷格式化（API 面）** —— 设备与上下文双通道（API v1.4.0）
 *   `opts->device_desc`  : 调用方构造的 `stfs_sp_device_t`（包 20 的 vtable 设备）
 *   `opts->ctx_storage`  : **40 上下文 + cluster_scratch + cache 的整块内存**（调用方提供）
 *   `opts->device`       : **设备路径**（`stfs.h:978`）——**必需**，见下条 ③
 * 本函数**不打开设备、不分配内存**（freestanding 纪律）。缺口通道 ⇒ `STFS_ERR_NOT_SUPPORTED`；
 * `ctx_size` 不足 ⇒ `STFS_ERR_NO_SPACE`（不越界、不猜）。
 *
 * **E4-补（2026-11-11）：三条此前"声明了但没实现"的语义，现在都实现且都有用例**
 *  ① `opts->flags`：`STFS_FORMAT_ZERO_METADATA`（元数据区整段清零**后**再产出结构）
 *     与 `STFS_FORMAT_VERIFY`（格式化后**从设备回读**校验：总账两份 + 引导表 + 自述）；
 *     **未定义的位 ⇒ `STFS_ERR_INVALID_ARG`**（fail-closed，且一次设备写都不发）。
 *     证据：`test/test_vformat.c` 的 `AC-D0.32` / `.33`。
 *  ② **卷头在 API 路径落盘**（v3 卷头：LBA0 主本 + LBA2 副本，经包 40 的格式化入口写；原 v2 自述落盘已撤，
 *     **最后写** = 格式化成功的标志）。人类 2026-10-01 判据（`verify/T18-缺口上报.md:76-90`）
 *     的"清残留 + 自述 / 脏盘=净盘"因此对**经 API 格式化**的卷也成立。
 *     证据：`AC-D0.34`。
 *  ③ `opts->device` **必需**：卷 uuid 的唯一性来源是设备身份（`stfs.h:978` 的接口路径）。
 *     不给 ⇒ `STFS_ERR_NOT_SUPPORTED`（**不**回落成"只按 label+容量派生"——那会让两台
 *     不同设备 + 同 label + 同容量撞同一个 uuid）。uuid 是**确定性派生**且**不再伪装
 *     RFC 4122 v4**（版本位与变体位固定 0）。证据：`AC-D0.35`。
 * -------------------------------------------------------------------------- */
stfs_status_t d0_volume_format(const stfs_volume_format_options_t *opts,
                               stfs_volume_format_result_t *out);

/* ==========================================================================
 * 入参检查（**纯函数**，不 IO / 不分配 / 不写盘）—— 契约参数的唯一判据点
 * ==========================================================================
 * 为什么要有它（2026-12-16，驱动薄层化 ②）：格式化 IOCTL 里原来有三类判断在驱动侧
 *   自己拼：`struct_size` 精确等于本版（比库更严，反而会拒掉更新的调用方）、
 *   `label_len` 的本地上限 64（`STFS_META_LABEL_BYTES` 的**第二份复制**）、
 *   以及「簇大小 0 就用卷当前簇大小」这个**库并不知道的缺省策略**。
 *   布局/常量一改，D0 编译期红、驱动不会红 ⇒ 现象是「格式化静默变了语义」。
 *
 * 契约：`avail_bytes` = 调用方**实际能读到**的入参字节数（驱动给 IOCTL 的 InputBufferLength，
 *   用户态给 sizeof）。**0 = 不检查**（实现只按结构体本身判）。
 *   `out_cluster` = 通过时**实际会采用**的簇大小（`cluster_size == 0` 已按库缺省折算）。
 *   驱动拿它去算上下文块大小 —— 这就是「缺省值归库」的落地方式：驱动不需要知道 4096。
 */
#define D0_FMT_WHY_NONE        0u  /* 通过 */
#define D0_FMT_WHY_STRUCT_SIZE 1u  /* struct_size < 本版（更新的调用方**允许**更大：加性） */
#define D0_FMT_WHY_INPUT_BYTES 2u  /* 调用方给的字节数装不下 struct_size + label_len */
#define D0_FMT_WHY_LABEL_PTR   3u  /* label_len != 0 但 label == NULL */
#define D0_FMT_WHY_LABEL_LEN   4u  /* label_len >= STFS_META_LABEL_BYTES */
#define D0_FMT_WHY_FLAGS       5u  /* STFS_FORMAT_* 出现未定义的位（fail-closed） */
#define D0_FMT_WHY_SECTORS     6u  /* volume_sectors == 0 */
#define D0_FMT_WHY_NO_CHANNEL  7u  /* device_desc / ctx_storage 缺（NOT_SUPPORTED） */
#define D0_FMT_WHY_NO_DEVICE_ID 8u /* device 路径空（uuid 唯一性来源） */

/**
 * 检查一遍格式化入参。返回与 `d0_volume_format()` **同口径**的状态码
 * （`STRUCT_SIZE_INVALID` / `INVALID_ARG` / `NOT_SUPPORTED`），并在 `out_why` 里给出
 * **可区分的原因码** `D0_FMT_WHY_*`（0 = 通过）。出参任一可为 NULL。
 */
stfs_status_t d0_format_check_options(const stfs_volume_format_options_t *opts,
                                     uint32_t avail_bytes,
                                     uint32_t *out_why,
                                     uint32_t *out_cluster);