/*
 * safepath.h — StFS 开发包 20（兼容层与安全路径）包内公共头
 * ============================================================================
 *
 * 内容：
 *   1. stfs_sp_device_t —— 设备描述符。安全路径核心**不做设备发现**，
 *      宿主把分区设备包装成本结构，并将其地址作为
 *      stfs_safe_context_t::device 传入（stfs_handle_t = 设备描述符地址）。
 *      这是"状态在调用方"（INV-3）在设备维度的落法：核心不持有任何
 *      设备注册表或静态设备状态。
 *   2. 平台包装层入口（用户态 / UEFI 各一，均为宿主侧胶水）。
 *   3. 包内公共函数（vtable 构造、CRC32C、深度下探检查）。
 *
 * 纪律（INV-1/2/3，见 10-公共约定）：
 *   - 核心零动态分配：所有缓冲区由调用方或宿主提供；
 *   - 单线程无锁实现（10-公共约定 §10 的安全默认；并发模型待全局裁定）；
 *   - 五条禁令：零分配 / 零阻塞（硬性超时）/ 零递归 / 零断言 / 零复杂状态机。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_SAFEPATH_H
#define STFS_SAFEPATH_H

#include "stfs.h"
/* §3b 的事件视图直接暴露**盘上记录类型**（`stfs_disk_event_record_t`）：
 * 让调用方按字段读，而不是自己按字节解析（后者就是第二份布局实现）。
 * 本头因此依赖同包的 `stfs_disk_layout.h`（它自身只依赖 `stfs.h`，无循环）。 */
#include "stfs_disk_layout.h"

/*
 * 字节操作函数的依赖来源 —— **只有这一处分派点**（三档互斥，不要新开第二个判断）。
 *
 * `<string.h>` **不是编译器内建头**（`stddef.h` / `stdint.h` 才是），
 * 因此 freestanding 目标下它可能不存在——实测 zig 0.13 的
 * `-target x86_64-uefi -ffreestanding` 即报 'string.h' file not found。
 * 安全路径要求"零依赖"，只应依赖编译器保证的内建头。三档：
 *
 *   ① **内核档（`__KERNEL__`，Linux kbuild）**：用**内核自己的** `<linux/string.h>`。
 *      ⚠️ 这一档**绝不能自行声明** `memcpy`/`memset`：内核在 FORTIFY 打开时把它们
 *      定义成宏（`<linux/fortify-string.h>`），自声明会与之相撞 —— 2026-11-12 实测
 *      T20 的 kbuild 真编译报
 *        `/include/linux/fortify-string.h:594:63: error: expected identifier or '(' before '{' token`
 *      （驱动 Makefile 带 `-ffreestanding` ⇒ `__STDC_HOSTED__ == 0` ⇒ 旧版会落到第 ③ 档自声明，
 *      于是与内核宏冲突）。内核档还必须拿 `offsetof`（`stfs_disk_layout.h` 的静态断言要用），
 *      故一并引 `<linux/stddef.h>`。`size_t` 由 `<linux/string.h>` 经 `<linux/types.h>` 提供。
 *   ② **托管（hosted）环境**：照常用 `<string.h>`。
 *   ③ **自由（freestanding，如 UEFI）**：自行声明所需函数，由宿主（EDK2 的 BaseMemoryLib /
 *      编译器运行时）在链接期提供实现。
 *
 * 顺序不可调换：内核通常也带 `-ffreestanding`（`__STDC_HOSTED__ == 0`），
 * 若把 ① 放在 ②③ 之后，内核档会再次落进"自声明"分支。
 */
#if defined(__KERNEL__)
#  include <linux/string.h>
#  include <linux/stddef.h>
#elif defined(__STDC_HOSTED__) && __STDC_HOSTED__
#  include <string.h>
#else
#  include <stddef.h>
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 设备描述符（宿主提供内存与实现；核心只经函数指针访问介质）
 * ========================================================================== */

typedef struct stfs_sp_device stfs_sp_device_t;

/**
 * 扇区读/写后端。
 *
 * 契约（平台包装层与测试设备都必须遵守）：
 *   - 成功：返回 STFS_OK，*sectors_done == count，*timed_out == 0；
 *   - 超时：在 timeout_ms 内未完成 → 返回 STFS_ERR_TIMEOUT（或置 *timed_out = 1），
 *     *sectors_done = 已完成前缀扇区数（0..count）。**不得阻塞超过 timeout_ms
 *     太多**——硬性超时由后端执行（Windows 用 Overlapped+CancelIoEx；
 *     UEFI 同步 BlockIo 只能做事后检测，见平台文件内说明）；
 *   - 其他错误：返回对应 stfs_status_t；写路径上"可能已写入一半"的情况
 *     由核心统一映射为 STFS_ERR_INTEGRITY_UNCERTAIN；
 *   - buf 对读后端为输出缓冲（≥ count*512，容量由调用方按 count 声明保证），
 *     对写后端为输入缓冲；后端不得越界。
 */
typedef stfs_status_t (*stfs_sp_read_fn)(stfs_sp_device_t *dev,
                                         uint64_t lba, uint32_t count,
                                         uint8_t *buf, uint32_t timeout_ms,
                                         uint32_t *sectors_done, uint32_t *timed_out);
typedef stfs_status_t (*stfs_sp_write_fn)(stfs_sp_device_t *dev,
                                          uint64_t lba, uint32_t count,
                                          const uint8_t *buf, uint32_t timeout_ms,
                                          uint32_t *sectors_done, uint32_t *timed_out);
/** 设备容量（扇区）。可为 NULL：此时副总账定位不可用（见 safepath.c 说明）。 */
typedef stfs_status_t (*stfs_sp_capacity_fn)(stfs_sp_device_t *dev, uint64_t *out_sectors);

/* ==========================================================================
 * 1b. 可选设备能力：discard / TRIM / UNMAP（**加性扩展**，SSD 小优化 S2）
 *
 * 立场：discard 只是"告诉设备这一段块已经没用了"——它**不参与正确性、不改变
 * 任何盘上结构**，因此它是**可选能力**，缺省即"没有"。三条硬约束：
 *
 *   ① **不支持者降级为空操作**：能力位未置或回调为 NULL（老 HDD 的常见情形）⇒
 *      调用返回 STFS_OK、`supported == 0`、`sectors_discarded == 0`，
 *      **一次设备 I/O 都不发** ⇒ 行为与未接本能力时逐字相同。
 *   ② **只在事务提交之后调用**（调用方契约）：被 discard 的数据不可读回，若在
 *      提交之前丢，崩溃后重放/回滚会撞上"被擦成未定义内容"的簇 ⇒ 崩溃一致性
 *      语义会被破坏。本层**不替调用方判这个序**（它无从知道提交点在哪）；
 *      包 30 提供把顺序**结构上钉死**的入口 `stfs_st_batch_run_and_discard()`。
 *   ③ **不越过容量**：越界一律 `STFS_ERR_INVALID_ARG`，不静默夹取。
 *
 * 加性：`caps` / `discard_sectors` **追加**在 `stfs_sp_device` 尾部，前六个成员的
 * 偏移与语义一字未动。因 `safepath.c` 既有闸门要求
 * `struct_size >= sizeof(stfs_sp_device_t)`，通过校验的设备描述符本就有这两个字段；
 * 而"能力判定"还额外要求**能力位与回调同时具备** ⇒ 只 memset 过、尚未填能力位的
 * 描述符一律被判为"无能力"，绝不会去调一个未初始化的函数指针。
 * ========================================================================== */

/** 能力位：设备声明支持 discard（必须与 `discard_sectors != NULL` 同时成立才生效）。 */
#define STFS_SP_DEV_CAP_DISCARD (1u << 0)

/**
 * 可选 discard 回调：把 [lba, lba+count) 这一段的"未使用"状态告知设备。
 *
 * 契约：
 *   · `count` 恒 > 0，且已被本层校验在设备容量之内（回调无需再判越界，但可以判）；
 *   · **成功**（STFS_OK）⇒ 该段**整体**已被丢弃；
 *   · **设备不实现**（返回 `STFS_ERR_NOT_SUPPORTED`）⇒ 本层转为空操作
 *     （`supported = 0`）并返回 STFS_OK，**不向上报错中断**；
 *   · 其它错误（超时/介质错）原样上浮——discard 是优化，但它失败必须可见，不吞；
 *   · 回调不得把 discard 当成写（不得改变任何 StFS 结构），也不得越出 count 范围。
 */
typedef stfs_status_t (*stfs_sp_discard_fn)(stfs_sp_device_t *dev,
                                           uint64_t lba, uint32_t count,
                                           uint32_t timeout_ms);

/* ==========================================================================
 * 1c. 绑定闸门：设备描述符必须**自述布局 + 带魔数**（B9 隐患④）
 *
 * 隐患：`stfs_safe_context_t::device` 只是一个 `stfs_handle_t`（值 = 描述符地址）。
 * 宿主若忘了填、填错，或把一份已被复用的栈/堆内存当句柄交上来，本层过去只能判定
 * "指针为 0"与"read/write 为 NULL"两类 —— **任意非零垃圾指针**会被当成真描述符，
 * 随后 `read_sectors()` 直接跳到非法地址（崩溃，且看不出原因）。
 *
 * 修法（**加性尾部追加**）：描述符尾部追加 `magic`，并在**任何 I/O 之前**统一过闸：
 *   · `struct_size` 声明当前布局（`>= sizeof(stfs_sp_device_t)`）⇒ 必须同时满足
 *     `magic == STFS_SP_DEVICE_MAGIC` 且 `reserved2 == 0`，否则**如实拒绝**
 *     `STFS_ERR_INVALID_ARG`（不认识的东西就说不认识，绝不代填、不静默降级）；
 *   · `struct_size == 0` = "未声明尺寸"（旧调用方 / 半成品描述符）：语义**一字未改**，
 *     仍按既有闸门（read/write 非 NULL）判定 —— 本批不把这一取值重新解释；
 *   · 旧尺寸描述符（例如 56 字节版）⇒ `struct_size` 闸门报
 *     `STFS_ERR_STRUCT_SIZE_INVALID`：**能判出的错就给准确的错**，不混进 INVALID_ARG。
 *
 * 边界（如实说明）：魔数只能证明"这块内存被本层初始化过"，**无法**证明一个真正
 * 未映射的地址 —— 那在第一次解引用时就会崩。故平台打开函数在失败时**必须清零出参**
 * （`stfs_sp_user_open` / `stfs_sp_uefi_attach`，负对照见 20/test/test_main.c）。
 *
 * ABI：本结构是宿主接口（`fs-api-design/stfs.h:995` 的 `device_desc_size =
 * sizeof(stfs_sp_device_t)`），追加字段使 `sizeof` 56 → **64** ⇒ 旧宿主按旧尺寸自述
 * 会被**如实拒绝**（`STFS_ERR_STRUCT_SIZE_INVALID`）；版本号本体在冻结的设计仓，
 * 由 B9 交接裁定项统一处理（见 COORDINATION）。
 * ========================================================================== */

/** 设备描述符魔数：小端字节序为 `S` `P` `D` `1`（"StFS Platform Device, v1"）。 */
#define STFS_SP_DEVICE_MAGIC 0x31445053u

struct stfs_sp_device {
    uint32_t            struct_size;      /* = sizeof(stfs_sp_device_t) */
    uint32_t            flags;            /* 保留，必须为 0 */
    void               *cookie;           /* 宿主私有状态 */
    stfs_sp_read_fn     read_sectors;
    stfs_sp_write_fn    write_sectors;
    stfs_sp_capacity_fn capacity_sectors;
    /* —— S2 加性尾部（追加；0/NULL 恒等于"没有这个能力"）—— */
    uint32_t            caps;             /* STFS_SP_DEV_CAP_*；0 = 无任何可选能力 */
    uint32_t            reserved1;        /* 保留，必须为 0 */
    stfs_sp_discard_fn  discard_sectors;  /* NULL = 不支持 ⇒ 上层降级为空操作 */
    /* —— B9 加性尾部（绑定闸门；见上 §1c）—— */
    uint32_t            magic;            /* 必须 == STFS_SP_DEVICE_MAGIC */
    uint32_t            reserved2;        /* 保留，必须为 0 */
};

/**
 * discard 调用结果（**任何返回值下都有效**，与 sector_write 同一例外：
 * 错误路径同样要能看清"丢了多少、发了几段、设备到底支不支持"）。
 */
typedef struct stfs_sp_discard_result {
    uint32_t struct_size;
    uint32_t supported;          /* 1 = 设备支持且确实下发过；0 = 不支持 ⇒ 空操作 */
    uint32_t ranges;             /* 实际下发的 discard 次数（>1 = 按单次上限分块） */
    uint32_t reserved0;
    uint64_t sectors_discarded;  /* 已下达 discard 的扇区数（空操作时恒 0） */
    uint64_t reserved1;
} STFS_ALIGN8 stfs_sp_discard_result_t;

/** 设备是否具备 discard 能力（能力位 + 回调**同时**成立）。绝不发 I/O。 */
int stfs_sp_device_can_discard(const stfs_sp_device_t *dev);

/**
 * 对设备的一段扇区发 discard。**不支持的设备 ⇒ 空操作 + `supported = 0`**。
 *
 * @return STFS_OK / STFS_ERR_INVALID_ARG（越界、count==0、容量不可知）/
 *         STFS_ERR_STRUCT_SIZE_INVALID / 回调上浮的其它错误
 */
stfs_status_t stfs_sp_device_discard(stfs_sp_device_t *dev, uint64_t lba, uint32_t count,
                                     uint32_t timeout_ms, stfs_sp_discard_result_t *out);

/**
 * 整卷 discard（等价 `blkdiscard`）：把 [0, 容量) 全部下发，按单次上限自动分块。
 *
 * ⚠️ **适用场景只有一个**：**整卷废弃 / 重新格式化之前**（把整块介质一次性告知设备
 * "这些块都不用了"）。**不得**在卷仍挂载、元数据仍需要时调用 —— 它会把
 * 兼容区 / 主总账 / 引导表 / 事件区 / 借用区 / 副总账**一起**丢弃，
 * 而本层**无状态**（它不知道这个卷是否已挂载、是否还有引用），
 * 因此这条闸门**只能由调用方纪律守住**（典型调用点：`D0` 的 format 前置）。
 * 换句话说：本函数不做"安全判断"，它只是把"整卷丢弃"这个动作做完整。
 *
 * 格式化路径用它——**只在设备支持且上层未给 --no-discard 时才调**。
 *
 * 容量探测不到（`capacity_sectors == NULL` 或探测失败）⇒ `STFS_ERR_NOT_SUPPORTED`：
 * 在裸设备上"猜一个范围"是不可接受的，宁可如实拒绝。
 */
stfs_status_t stfs_sp_device_discard_whole(stfs_sp_device_t *dev, uint32_t timeout_ms,
                                           stfs_sp_discard_result_t *out);

/* ==========================================================================
 * 2. 用户态平台包装（safepath_platform_user.c）
 * ========================================================================== */

/** 用户态设备上下文（宿主提供内存；平台私有，调用方不得解引用内部字段）。 */
typedef struct stfs_sp_user_ctx {
    void    *os_handle;        /* Windows: HANDLE；POSIX 未用 */
    int      fd;               /* POSIX: 文件描述符；Windows 未用 */
    uint64_t capacity_sectors; /* 打开时探测；0 = 未知 */
    uint32_t read_only;        /* 以只读方式打开时为 1（写入将返回 READ_ONLY） */
    uint32_t reserved0;        /* 平台层内部：1 = 句柄带写穿（调用方不解释，布局不变） */
    /*
     * ★ OVERLAPPED 存储（Windows）：**不能放栈上** —— 内核在 I/O 完成时才写回它，
     *   栈帧早已作废 ⇒ 随机栈破坏（真盘 64 MB putfile 的 0xC0000005 即此）。
     *   放设备上下文里，生命周期覆盖整个设备打开期；8 字节对齐的 32 B 足够 Win64 的 OVERLAPPED
     *   （编不过会由 safepath_platform_user.c 里的编译期断言拦住）。
     */
    uint64_t ov_storage[4];
    void    *ov_event;         /* Windows：每次 I/O 的完成事件（open 建、close 销毁） */
    uint32_t io_busy;          /* 1 = 有 I/O 正在使用 ov_storage（禁止重入共用） */
    uint32_t io_stuck;         /* 1 = 取消后等不到完成 ⇒ 该 OVERLAPPED 永不复用（设备降级） */
} stfs_sp_user_ctx_t;

/**
 * 打开 UTF-8 路径（普通文件 / 卷设备）并填充调用方提供的上下文与设备描述符。
 * *handle_out 即 device_out 的地址，可直接填入 stfs_safe_context_t::device。
 *
 * Windows 侧以 FILE_FLAG_OVERLAPPED 打开，硬性超时经
 * GetOverlappedResultEx + CancelIoEx 实现；POSIX 侧为尽力而为超时
 * （常规文件无法抢占，见实现文件内说明）。路径上限 1023 个 UTF-8 字节。
 */
/** 句柄级事实判据：**已打开的**句柄若是设备/卷/目录 ⇒ 1（常规文件 ⇒ 0；查询失败 ⇒ 1，fail closed）。 */
int stfs_sp_user_handle_is_device(void *os_handle);

stfs_status_t stfs_sp_user_open(const char *path_utf8,
                                stfs_sp_user_ctx_t *ctx_out,
                                stfs_sp_device_t *device_out,
                                stfs_handle_t *handle_out);
/** 关闭 stfs_sp_user_open 打开的 OS 句柄。两块内存仍归调用方所有。 */
stfs_status_t stfs_sp_user_close(stfs_handle_t handle);

/* ==========================================================================
 * 3. UEFI 平台包装（safepath_platform_uefi.c，仅 UEFI 目标可链接）
 * ========================================================================== */

/** EFI_STATUS（UINTN，x64 UEFI 下 8 字节；高位为 1 表示错误）。 */
typedef uint64_t stfs_efi_status_t;
/** EFI_EVENT（不透明指针）。 */
typedef void *stfs_efi_event_t;

/**
 * UEFI 定时服务函数表（宿主从 gBS 取出填入；仅 UEFI 宿主使用）。
 * EFI Block IO 为同步调用，固件无法抢占——本包装用"定时事件 + 事后检测"
 * 实现超时可见性（详见 safepath_platform_uefi.c 头注释）。
 */
typedef struct stfs_sp_uefi_timer_fns {
    uint32_t struct_size; /* = sizeof(stfs_sp_uefi_timer_fns_t) */
    uint32_t reserved0;
    stfs_efi_status_t (*create_event)(uint32_t type, uint64_t notify_tpl,
                                      void *notify_fn, void *notify_ctx,
                                      stfs_efi_event_t *out_event);
    stfs_efi_status_t (*set_timer)(stfs_efi_event_t event, uint32_t type,
                                   uint64_t trigger_time);
    stfs_efi_status_t (*check_event)(stfs_efi_event_t event);
    stfs_efi_status_t (*close_event)(stfs_efi_event_t event);
} stfs_sp_uefi_timer_fns_t;

/** UEFI 设备上下文（宿主提供内存；平台私有，调用方不得解引用内部字段）。 */
typedef struct stfs_sp_uefi_ctx {
    void    *bio;              /* EFI_BLOCK_IO_PROTOCOL* */
    uint32_t media_id;
    uint32_t sectors_per_block;/* BlockSize/512，1..8 */
    uint32_t media_read_only;
    uint32_t have_timer;       /* 超时事后检测可用 */
    stfs_efi_event_t timer_event;
    stfs_sp_uefi_timer_fns_t timer_fns;
    uint64_t capacity_sectors;
} stfs_sp_uefi_ctx_t;

/**
 * 把 EFI_BLOCK_IO_PROTOCOL 包装成设备描述符（调用方提供 ctx 与 device 内存）。
 *
 * @param block_io   EFI_BLOCK_IO_PROTOCOL*（宿主已定位的分区句柄）
 * @param timer_fns  可为 NULL（则超时事后检测不可用，timed_out 恒 0）。
 *                   提供了但不可用时报错返回，不静默降级。
 */
stfs_status_t stfs_sp_uefi_attach(void *block_io,
                                  const stfs_sp_uefi_timer_fns_t *timer_fns,
                                  stfs_sp_uefi_ctx_t *ctx_out,
                                  stfs_sp_device_t *device_out,
                                  stfs_handle_t *handle_out);
/** 关闭 attach 创建的定时事件（若有）。ctx 与 device 内存仍归调用方。 */
stfs_status_t stfs_sp_uefi_detach(stfs_handle_t handle);

/* ==========================================================================
 * 3b. 盘上事件日志的「读 / 消费 / 容量」（**加性**，2026-11-11；Lead 裁定 O1）
 *
 * 背景：L4 的高优先事件是**盘上事实**（主区 256 + 借用区 64，一条记录独占一个 512 B
 * 扇区），掉电后仍在——这正是它存在的理由。但此前本层**只写不读**：全仓没有任何包读该区
 * （只有 30 的几何避让与 D0 的格式化初始化），于是"写进去没人读"。
 *
 * 归属（不引入新语义，只把已有盘上事实变成可读/可消费）：
 *   · **写**（append）由本层在写路径里做（`stfs_sp_op_sector_write` 的快速重试成功分支）；
 *   · **读/扫描**由本层提供原语、**排空器（50/60）调用**——事件区的盘上布局归本层，
 *     别包自行解析就是第二份布局实现（`10-公共约定` §14.4 单一实现点）；
 *   · **排空/轮转**归 50/60；**ack = 调本层的 consume**。
 *
 * 掉电语义 = **O1 清槽（至少一次）**（人类 2026-11-11 裁定）：
 *   ack 就是把该槽 `kind` 清 0（空槽定义已有，**零格式变更**），单扇区写、撕裂只影响本条。
 *   代价：处置完成但没来得及清 ⇒ 下次重放 ⇒ **消费者必须幂等**（幂等义务归**排空器**，
 *   不归各自下游——排空器是唯一重放者，把义务推给下游等于每个下游各实现一次去重）。
 *   边界：清槽后该槽可被后续 append 复用 ⇒ **槽号不是稳定身份**，去重只能靠记录内容
 *   （kind + subject + offset + length）或下游自己的幂等键。
 *
 * 槽号空间：主区 `[0, STFS_LAYOUT_EVENT_LOG_SECTORS)`，
 *           借用区 `[LOG, LOG + STFS_LAYOUT_EVENT_BORROW_SECTORS)`。
 * ========================================================================== */

/** 事件槽总数（主区 + 借用区）。 */
#define STFS_SP_EVENT_SLOT_TOTAL \
    ((uint32_t)STFS_LAYOUT_EVENT_LOG_SECTORS + (uint32_t)STFS_LAYOUT_EVENT_BORROW_SECTORS)

/** 扫描到的一条盘上记录（**记录原样**：含 crc32c，调用方不得改）。 */
typedef struct stfs_sp_event_view {
    uint32_t                 struct_size;  /* = sizeof(stfs_sp_event_view_t) */
    uint32_t                 slot;         /* 槽号（0..STFS_SP_EVENT_SLOT_TOTAL-1） */
    uint32_t                 borrowed;     /* 1 = 落在紧急借用区 */
    uint32_t                 reserved0;    /* 必须为 0 */
    stfs_disk_event_record_t record;       /* 盘上 64 B 记录原样 */
} STFS_ALIGN8 stfs_sp_event_view_t;

/**
 * 只读扫描：从 `from_slot` 起，把**占用且 CRC 有效**的记录填进 `out`，最多 `max` 条。
 *
 * · **零分配**（用栈上 512 B 扇区缓冲）、**有界**（最多 `STFS_SP_EVENT_SLOT_TOTAL` 次单扇区读）；
 * · `kind == 0`（空槽）与 **CRC 不符**（撕裂/损坏）的槽**都不返回**（后者可被 append 覆盖）；
 * · 返回顺序 = 槽号升序；`*out_count` 实际条数。
 *
 * @return STFS_OK / INVALID_ARG（out 或 out_count 为 NULL、max==0、from_slot 越界）/
 *         TIMEOUT / 后端其它错误（**不吞**）
 */
stfs_status_t stfs_sp_event_scan(const stfs_safe_context_t *ctx, uint32_t from_slot,
                                 uint32_t max, stfs_sp_event_view_t *out,
                                 uint32_t *out_count);

/**
 * 消费（ack）：把该槽 `kind` 清 0 ⇒ 变空槽，可被后续 append 复用。
 *
 * · 已是空槽 ⇒ **STFS_OK**（幂等：重复 consume 安全，这正是 O1 至少一次语义的前提）；
 * · 占用但 CRC 不符 ⇒ 也按"可覆盖"清掉（与 append 的槽位判定同一口径）；
 * · **单扇区写**（撕裂只影响本条：要么旧记录、要么空槽，两者对排空器都安全）；
 * · 写失败 ⇒ `STFS_ERR_SAFEPATH_APPEND_UNCERTAIN`（**不清除就不算 ack**，调用方须重扫确认）；
 *   与数据写不同，consume **允许重试**（清槽是幂等的）。
 *
 * ⚠️ 本入口是**写**操作：只读/写保护卷上必须由调用方先行拦截（`stfs_safe_context_t`
 * 不含只读标志，本层如实把后端错误上浮）。
 */
stfs_status_t stfs_sp_event_consume(const stfs_safe_context_t *ctx, uint32_t slot);

/** 事件区容量快照（只读；用于"逼近满时提前排空"，而不是撞上 EXHAUSTED 才知道）。 */
typedef struct stfs_sp_event_capacity {
    uint32_t struct_size;     /* = sizeof(stfs_sp_event_capacity_t) */
    uint32_t total;           /* = STFS_SP_EVENT_SLOT_TOTAL */
    uint32_t used;            /* 占用且 CRC 有效 */
    uint32_t corrupted;       /* kind != 0 但 CRC 不符（撕裂；可被覆盖，**不算已用**） */
    uint32_t borrowed_used;   /* 借用区里已用的条数 */
    uint32_t reserved0;       /* 必须为 0 */
} STFS_ALIGN8 stfs_sp_event_capacity_t;

/**
 * 查询事件区容量。**只读、零分配**；代价是**逐槽读一遍**（最多 `STFS_SP_EVENT_SLOT_TOTAL`
 * 次单扇区读）——刻意不引入任何内存计数器：事件区的真相只在盘上，内存计数与盘上事实
 * 一旦分叉就又是一处假绿。
 */
stfs_status_t stfs_sp_event_capacity(const stfs_safe_context_t *ctx,
                                     stfs_sp_event_capacity_t *out);

/* ==========================================================================
 * 4. 包内公共函数（亦供测试直接调用）
 * ========================================================================== */

/** 填充安全路径入口表（stfs_safepath_v1_t）。out->struct_size 若预填则不得小于本实现。 */
stfs_status_t stfs_sp_get_safepath_v1(stfs_safepath_v1_t *out);

/**
 * 设备描述符绑定闸门（B9 隐患④；判据与理由见 §1c）。**只读、零 I/O、无副作用。**
 *
 * 单一直源：`stfs_sp_validate_ctx()`（本层每个入口）、`stfs_sp_offset_attach()`、
 * `stfs_sp_device_can_discard()`、40 层挂载开卷处与 D0 格式化前都调本函数，
 * 不各自复制判据。
 *
 * @return STFS_OK；
 *         STFS_ERR_INVALID_ARG（dev 为 NULL、read/write 缺失、flags 非 0、
 *         魔数不符或 reserved2 非 0）；
 *         STFS_ERR_STRUCT_SIZE_INVALID（自述尺寸非 0 且小于当前布局）。
 */
stfs_status_t stfs_sp_device_validate(const stfs_sp_device_t *dev);

/** CRC32C（Castagnoli，反射 0x82F63B78，init/xor 0xFFFFFFFF）。有 SSE4.2 则走硬件指令。 */
uint32_t stfs_sp_crc32c(const uint8_t *buf, size_t len);
/** 纯软件 CRC32C（表驱动）。测试用它与硬件路径交叉验证（AC-20.13）。 */
uint32_t stfs_sp_crc32c_sw(const uint8_t *buf, size_t len);
/*
 * CRC32C 当前实际生效的硬件后端（S5 证据面）。
 *
 * 为什么要有它：`stfs_sp_crc32c()` 在探测不中时**静默**走软件回退——那是对的运行时
 * 行为，但会让"硬件路径到底有没有生效"变成不可判读的事实。测试与运维用本函数
 * 把这件事**变成可断言的值**（本机实测：x86_64 上为
 * `STFS_SP_CRC32C_HW_SSE42`；aarch64 上为 `STFS_SP_CRC32C_HW_ARM`）。
 * 只读、无副作用；不改变 `stfs_sp_crc32c()` 的任何结果。
 */
#define STFS_SP_CRC32C_HW_NONE  0 /* 无可用的硬件后端 ⇒ 软件表驱动 */
#define STFS_SP_CRC32C_HW_SSE42 1 /* x86_64 SSE4.2 `crc32` 指令 */
#define STFS_SP_CRC32C_HW_ARM   2 /* aarch64 CRC 扩展（__crc32c* 系列） */
int stfs_sp_crc32c_hw_kind(void);
/** vtable 的 verify_crc32c：一致返回 1，不一致返回 0；len==0 视为 CRC 0x00000000。 */
int stfs_sp_verify_crc32c(const uint8_t *buf, size_t len, uint32_t expected);

/**
 * 深度下探检查（AC-20.6）：depth > ctx->max_depth 时返回
 * STFS_ERR_SAFEPATH_DEPTH_EXCEEDED。所有下探一律**迭代**实现，
 * 每层下探前调用本检查。depth 从 1 计。
 */
stfs_status_t stfs_sp_check_depth(const stfs_safe_context_t *ctx, uint32_t depth);

/* ==========================================================================
 * 5. 卷定位：按分区起始偏移打开 + 按设备自述块大小换算（**加性扩展**，S2）
 *
 * 背景（`10-公共约定` §16）：`D0-卷与分区管理` 把卷建在**分区**里，而本包原来
 * 只能从**偏移 0** 打开整个设备。本节的入口让调用方把"卷在设备内的起始偏移
 * （字节）+ 设备块大小（字节）"交给包 20，由包 20 从该偏移起打开 StFS 卷。
 *
 * 归属（§16.1 / §16.2）：**设备块大小 ↔ 512 B FS 扇区的换算，唯一所有者是包 20**；
 * 别包不得自行换算，也不得假设"逻辑块 = 512"。设备块大小一律取自**设备自述**
 * （UEFI `BlockIo.Media.BlockSize`；宿主平台的对应报告），本结构体只是把它与
 * 偏移一并交给包 20 做对齐判定。
 *
 * 加性：既有声明一字未动，偏移 0 + 块大小 512 的既有行为逐字节不变
 * （`stfs_sp_user_open` / `stfs_sp_uefi_attach` 的调用方**零改动**）。
 * ========================================================================== */

/**
 * 卷在设备内的起始位置。
 *
 * 对齐契约（**两条必须同时成立**）：
 *   ① `start_byte_offset % device_block_size == 0`（设备块大小对齐）
 *   ② `start_byte_offset % cluster_size == 0`（StFS 簇大小对齐）
 * 不满足 ⇒ **明确报错，绝不自动取整**——自动取整会让上层读到错误位置，
 * 而全链路**不报任何错**（最坏的失败形态）。
 */
typedef struct stfs_sp_placement {
    uint32_t struct_size;        /* = sizeof(stfs_sp_placement_t)；0 = 不检查 */
    uint32_t device_block_size;  /* 设备自述块大小（字节）：512 / 2048 / 4096 … */
    uint64_t start_byte_offset;  /* 卷在设备内的起始偏移（字节） */
    uint32_t cluster_size;       /* StFS 簇大小（字节）：对齐判据之一 */
    uint32_t reserved0;          /* 保留，必须为 0 */
} stfs_sp_placement_t;

/**
 * 校验卷定位。除上述两条对齐外还要求：
 *   · `device_block_size` 非 0 且是 512 的整数倍（FS 扇区单位恒 512，§16.1）；
 *   · `cluster_size` 非 0 且是 512 的整数倍。
 *
 * 错误：`STFS_ERR_INVALID_ARG`（越界/不对齐/保留位非 0）；
 *       `STFS_ERR_STRUCT_SIZE_INVALID`（struct_size 声明得比本实现小）。
 * **不新增错误码**：一律复用 `stfs.h` 既有负值域。
 */
stfs_status_t stfs_sp_placement_check(const stfs_sp_placement_t *p);

/** 卷起始扇区（512 B 单位）。未过 `stfs_sp_placement_check` 时结果不可用。 */
uint64_t stfs_sp_placement_start_lba(const stfs_sp_placement_t *p);

/** 偏移包装上下文（宿主提供内存；本层不持有、不释放 `inner`）。 */
typedef struct stfs_sp_offset_ctx {
    stfs_sp_device_t *inner;            /* 底层设备（调用方持有） */
    uint64_t          start_lba;        /* 卷起始扇区（相对底层，512 B 单位） */
    uint64_t          capacity_sectors; /* 卷容量 = 底层容量 − 起始扇区；0 = 未知 */
    uint32_t          device_block_size;/* 设备自述块大小（字节），原样保留供上层判读 */
    uint32_t          reserved0;
} stfs_sp_offset_ctx_t;

/**
 * 在底层设备之上叠加"卷起始偏移"：本设备上的 LBA 0 = **卷起点**，
 * 全部扇区读写相对该偏移下发，容量同步收缩为 `底层容量 − 起始扇区`。
 *
 * 契约：
 *   · **零动态分配**：ctx/device 内存由调用方提供；
 *   · **所有权**：底层设备仍归调用方，`stfs_sp_offset_detach` 不关闭它；
 *   · **对齐**：定位不合法 ⇒ 返回 `STFS_ERR_INVALID_ARG`，且**不触碰底层设备**
 *     （连容量探测都不做）——保证"读不到任何卷数据"；
 *   · 底层无容量探测能力时，本层如实**不提供**容量（范围交由后端与上层把关），
 *     不假装知道。
 */
stfs_status_t stfs_sp_offset_attach(stfs_sp_device_t *inner,
                                    const stfs_sp_placement_t *placement,
                                    stfs_sp_offset_ctx_t *ctx_out,
                                    stfs_sp_device_t *device_out,
                                    stfs_handle_t *handle_out);

/** 卸载偏移包装：**不动底层设备**（所有权不在本层）。 */
stfs_status_t stfs_sp_offset_detach(stfs_handle_t handle);

#ifdef __cplusplus
}
#endif

#endif /* STFS_SAFEPATH_H */
