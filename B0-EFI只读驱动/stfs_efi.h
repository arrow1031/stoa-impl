/*
 * stfs_efi.h — B0-EFI只读驱动：自有类型头（UEFI 协议面 + 驱动内部结构）
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`（实现仓 `stoa-impl/B0-EFI只读驱动/`）。
 *
 * 一、本文件**只**声明包 20 未提供的东西
 * ----------------------------------------------------------------------------
 * `EFI_BLOCK_IO_PROTOCOL` / `EFI_BLOCK_IO_MEDIA` 一律取自 `20` 的
 * `safepath_uefi_types.h`（`stfs_efi_block_io_t` / `stfs_efi_block_io_media_t`）。
 * 那条血的教训（`tools/vm/README.md` §4、包 20 `FREEZE.md` §0.1）：
 * 该 media 的 `last_block` 曾被写成 `uint32_t`（偏移 20），规范是 `EFI_LBA`＝
 * `uint64_t`（偏移 **24**）⇒ 真固件里容量恒读成 1 块 ⇒ 读不到内核文件；
 * 而当时的偏移断言与假 media **同源**，所以自洽却错误（"断言没有牙"）。
 * **自己再抄一份 = 重犯一次**。本文件一个字节都不复制那两个结构。
 *
 * 本文件声明的是 20 未提供、且不与任何实现包重复的 UEFI 面：
 *   EFI_SIMPLE_FILE_SYSTEM_PROTOCOL / EFI_FILE_PROTOCOL / EFI_FILE_INFO /
 *   EFI_DRIVER_BINDING_PROTOCOL / EFI_BOOT_SERVICES 与 EFI_SYSTEM_TABLE 的**子集**
 *   （字段顺序按 UEFI 规范 2.9；未用到的成员一律 `void *` 占位，只保序不保型）。
 *   ⇒ 这些是"B0 第一次引入"的声明，不是别包的第二份实现。
 *
 * 二、对外可观测面（AC-B0.3 的抓手）
 * ----------------------------------------------------------------------------
 * SFSP 里没有放 `from_secondary` 的地方，故本驱动**额外发布一个厂商协议**
 *   GUID = `stfs_b0_guid_volume_info`（见下）
 *   接口 = `stfs_b0_volume_info_t`
 * 承载总账字段（含 `from_secondary` / `boot_stage` / 最近一次内部 stfs 状态）。
 * 固件测试应用从它读 `from_secondary`，于是"固件侧如实上报降级"可被断言。
 *
 * 三、GUID 的唯一文本定义点在本头文件
 * ----------------------------------------------------------------------------
 * 各 TU 用 `STFS_B0_GUID_*_INIT` 宏实例化自己的 `static const` 常量
 * （于是既没有跨 TU 重复定义，也没有"两处各写一遍 GUID 字面量"的漂移面）。
 *
 * 许可证：BSD 兼容（设计稿 §17.5：引导层必须开源）。
 */

#ifndef STFS_B0_EFI_H
#define STFS_B0_EFI_H

/* 20 包：EFI 状态码宏 + EFI_BLOCK_IO(_MEDIA) + stfs_efi_status_t/event_t。
 * 它自己 include safepath.h → stfs.h，故 stfs_* 公开类型在本行之后均可用。 */
#include "safepath_uefi_types.h"
/* 20 包：磁盘布局常量与 `STFS_BOOT_ROLE_*`（引导条目 role 的唯一来源）。
 * 引导文件表的 role 语义只在这里定义，本驱动**不复制**这些数字。 */
#include "stfs_disk_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 基础 UEFI 类型（20 未提供的部分）
 * ========================================================================== */

typedef uint16_t stfs_b0_c16_t;      /* CHAR16 */
typedef uint64_t stfs_b0_uintn_t;    /* UINTN（x64 UEFI） */
typedef uint8_t  stfs_b0_boolean_t;  /* BOOLEAN */

typedef struct stfs_b0_guid {
    uint32_t d1;
    uint16_t d2;
    uint16_t d3;
    uint8_t  d4[8];
} stfs_b0_guid_t;

/* UEFI 状态码：**只用 20 没有定义的**，数值取自 UEFI 规范 2.9 Appendix D。
 * 【已闭环】首批曾上报"20 的 EFI_TIMEOUT / EFI_MEDIA_CHANGED 与规范不符"（FREEZE §7 #1）；
 * 包 20 已按其报告修正（`safepath_uefi_types.h` 现为规范值：TIMEOUT=18、MEDIA_CHANGED=13）。
 * ⇒ 本包与 20 的取值**现已一致**；本文件仍只保留"20 未定义的那几个"，
 *    免得同一个词汇在两处各声明一遍。 */
#define STFS_B0_EFI_LOAD_ERROR       STFS_EFIERR(1)
#define STFS_B0_EFI_UNSUPPORTED      STFS_EFIERR(3)
#define STFS_B0_EFI_BAD_BUFFER_SIZE  STFS_EFIERR(4)
#define STFS_B0_EFI_BUFFER_TOO_SMALL STFS_EFIERR(5)
#define STFS_B0_EFI_OUT_OF_RESOURCES STFS_EFIERR(9)
#define STFS_B0_EFI_VOLUME_CORRUPTED STFS_EFIERR(10)
#define STFS_B0_EFI_NOT_FOUND        STFS_EFIERR(14)
#define STFS_B0_EFI_TIMEOUT          STFS_EFIERR(18)  /* 规范 18；20 的宏写成 15 */
#define STFS_B0_EFI_ALREADY_STARTED  STFS_EFIERR(20)
#define STFS_B0_EFI_ABORTED          STFS_EFIERR(21)

/* EFI_FILE_PROTOCOL 的 Open 模式 / 属性（规范取值）。 */
#define STFS_B0_FILE_MODE_READ   0x0000000000000001ULL
#define STFS_B0_FILE_MODE_WRITE  0x0000000000000002ULL
#define STFS_B0_FILE_MODE_CREATE 0x8000000000000000ULL
#define STFS_B0_FILE_READ_ONLY   0x0000000000000001ULL
#define STFS_B0_FILE_DIRECTORY   0x0000000000000010ULL

#define STFS_B0_SFSP_REVISION   0x00010000ULL  /* EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION */
#define STFS_B0_FILE_REVISION   0x00010000ULL  /* EFI_FILE_PROTOCOL_REVISION */
#define STFS_B0_BY_PROTOCOL     2u             /* EFI_LOCATE_SEARCH_TYPE::ByProtocol */

/* 规范里的 `SIZE_OF_EFI_FILE_INFO`：EFI_FILE_INFO 固定部分（File Name 之前的字节数）。
 * 字面量 80 取自 UEFI 规范 2.9 §13.5.1，**不是**从本仓结构体推出来的
 * （宿主单测里用同一个字面量独立核验 offsetof —— 见 test/test_main.c）。 */
#define STFS_B0_FILE_INFO_NAME_OFFSET 80u

/* ==========================================================================
 * 2. GUID（唯一文本定义点）
 * ========================================================================== */

/* EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID（UEFI 规范固定值：与 BlockIo 同尾、
 * Data1 恰为其 +1 —— 0x964E5B22）。**这个字面量曾被本包写错过一次**：
 * 误抄成 `0x0964e5b2` ⇒ 固件里 `locate_handle_buffer` 找不到任何 SFSP 卷，
 * 应用直接 `FAIL locate_sfsp_handles`。固件侧一跑就现形（不许凭记忆写 GUID）。 */
#define STFS_B0_GUID_SFSP_INIT \
    { 0x964e5b22u, 0x6459u, 0x11d2u, \
      { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }

/* EFI_BLOCK_IO_PROTOCOL_GUID（B0 只用来**定位**设备；布局取自 20 的头）。 */
#define STFS_B0_GUID_BLOCK_IO_INIT \
    { 0x964e5b21u, 0x6459u, 0x11d2u, \
      { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }

/* EFI_DRIVER_BINDING_PROTOCOL_GUID（UEFI 规范固定值）。 */
#define STFS_B0_GUID_DRIVER_BINDING_INIT \
    { 0x18a031abu, 0xb443u, 0x4d1au, \
      { 0xa5, 0xc0, 0x0c, 0x09, 0x26, 0x1e, 0x9f, 0x71 } }

/* 本驱动自己的厂商协议 GUID（RFC 4122 v4 形态；StFS B0 专用，非 UEFI 规范值）。 */
#define STFS_B0_GUID_VOLUME_INFO_INIT \
    { 0x3f2a9c14u, 0x7d5bu, 0x4e21u, \
      { 0x9a, 0x36, 0x2b, 0x74, 0xc1, 0x08, 0x5e, 0xd3 } }

/* EFI_FILE_INFO_GUID（UEFI 规范固定值；GetInfo 用来认信息类别）。 */
#define STFS_B0_GUID_FILE_INFO_INIT \
    { 0x09576e92u, 0x6d3fu, 0x11d2u, \
      { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }

/* ==========================================================================
 * 3. EFI_BOOT_SERVICES 子集（字段顺序按 UEFI 规范 2.9；未用成员 void* 占位）
 * ========================================================================== */

struct stfs_b0_boot_services;

/* 未用到的成员一律 `void *` 占位（**只保序不保型**，见文件头 §1），
 * 与 `tools/vm/uefi_probe.c` 的同名声明保持一致，两边可对读。
 * 关键成员的**偏移**由文件末尾的编译期断言按 UEFI 2.9 的字面量锁定：
 * 偏移错只在真固件里现形（README §4），故"对不对"必须有机器核验。 */
typedef struct stfs_b0_boot_services {
    uint64_t sig;
    uint32_t rev;
    uint32_t hdr_size;
    uint32_t crc;
    uint32_t reserved;
    void *raise_tpl;
    void *restore_tpl;
    void *allocate_pages;
    void *free_pages;
    void *get_memory_map;
    void *allocate_pool;
    void *free_pool;
    stfs_efi_status_t (*create_event)(uint32_t type, uint64_t notify_tpl, void *notify_fn,
                                      void *notify_ctx, stfs_efi_event_t *out_event);
    stfs_efi_status_t (*set_timer)(stfs_efi_event_t event, uint32_t type, uint64_t trigger_time);
    void *wait_for_event;
    void *signal_event;
    stfs_efi_status_t (*close_event)(stfs_efi_event_t event);
    stfs_efi_status_t (*check_event)(stfs_efi_event_t event);
    stfs_efi_status_t (*install_protocol_interface)(void **handle, const stfs_b0_guid_t *proto,
                                                    stfs_b0_uintn_t interface_type,
                                                    void *interface);
    void *reinstall_protocol_interface;
    stfs_efi_status_t (*uninstall_protocol_interface)(void *handle, const stfs_b0_guid_t *proto,
                                                      void *interface);
    stfs_efi_status_t (*handle_protocol)(void *handle, const stfs_b0_guid_t *proto,
                                         void **out_interface);
    void *reserved2;
    void *register_protocol_notify;
    void *locate_handle;
    void *locate_device_path;
    void *install_configuration_table;
    stfs_efi_status_t (*load_image)(stfs_b0_boolean_t boot_policy, void *parent_image_handle,
                                    void *device_path, void *source_buffer,
                                    stfs_b0_uintn_t source_size, void **out_image_handle);
    stfs_efi_status_t (*start_image)(void *image_handle, stfs_b0_uintn_t *out_exit_data_size,
                                     stfs_b0_c16_t **out_exit_data);
    void *exit;
    void *unload_image;
    void *exit_boot_services;
    void *get_next_monotonic_count;
    void *stall;
    void *set_watchdog_timer;
    stfs_efi_status_t (*connect_controller)(void *controller_handle, void **driver_image_handle,
                                            void *remaining_device_path,
                                            stfs_b0_boolean_t recursive);
    void *disconnect_controller;
    void *open_protocol;
    void *close_protocol;
    void *open_protocol_information;
    void *protocols_per_handle;
    stfs_efi_status_t (*locate_handle_buffer)(uint32_t search_type, const stfs_b0_guid_t *proto,
                                              void *search_key, stfs_b0_uintn_t *out_count,
                                              void **out_buffer);
    void *locate_protocol;
} stfs_b0_boot_services_t;

/* EFI_TEXT_OUTPUT_PROTOCOL 的用到的前缀（ConOut）。 */
typedef struct stfs_b0_text_out {
    void *reset;
    stfs_efi_status_t (*output_string)(void *self, const stfs_b0_c16_t *s);
} stfs_b0_text_out_t;

/* EFI_SYSTEM_TABLE 的用到的前缀（顺序同规范；未用到的成员 `void *` 占位，
 * 与 `tools/vm/uefi_probe.c` 一致；偏移由文件末尾的编译期断言锁定）。 */
typedef struct stfs_b0_system_table {
    uint64_t sig;
    uint32_t rev;
    uint32_t hdr_size;
    uint32_t crc;
    uint32_t reserved;
    stfs_b0_c16_t *fw_vendor;
    uint32_t fw_rev;
    uint32_t pad0;
    void *con_in_handle;
    void *con_in;
    void *con_out_handle;
    stfs_b0_text_out_t *con_out;
    void *std_err_handle;
    void *std_err;
    void *runtime_services;
    stfs_b0_boot_services_t *boot_services;
} stfs_b0_system_table_t;

/* ==========================================================================
 * 4. EFI_SIMPLE_FILE_SYSTEM_PROTOCOL / EFI_FILE_PROTOCOL / EFI_FILE_INFO
 *    （只读驱动：只实现规范要求的前 11 个 File 成员，v2 扩展返回 UNSUPPORTED）
 * ========================================================================== */

typedef struct stfs_efi_file_protocol stfs_efi_file_protocol_t;

typedef struct stfs_efi_simple_file_system_protocol {
    uint64_t revision;
    stfs_efi_status_t (*open_volume)(struct stfs_efi_simple_file_system_protocol *self,
                                     stfs_efi_file_protocol_t **out_root);
} stfs_efi_simple_file_system_protocol_t;

struct stfs_efi_file_protocol {
    uint64_t revision;
    stfs_efi_status_t (*open)(stfs_efi_file_protocol_t *self, stfs_efi_file_protocol_t **out,
                              const stfs_b0_c16_t *file_name, uint64_t open_mode,
                              uint64_t attributes);
    stfs_efi_status_t (*close)(stfs_efi_file_protocol_t *self);
    stfs_efi_status_t (*delete_file)(stfs_efi_file_protocol_t *self);
    stfs_efi_status_t (*read)(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                              void *buffer);
    stfs_efi_status_t (*write)(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                               void *buffer);
    stfs_efi_status_t (*get_position)(stfs_efi_file_protocol_t *self, uint64_t *out_position);
    stfs_efi_status_t (*set_position)(stfs_efi_file_protocol_t *self, uint64_t position);
    stfs_efi_status_t (*get_info)(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                  stfs_b0_uintn_t *inout_size, void *info);
    stfs_efi_status_t (*set_info)(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                  stfs_b0_uintn_t info_size, void *info);
    stfs_efi_status_t (*flush)(stfs_efi_file_protocol_t *self);
    stfs_efi_status_t (*open_ex)(stfs_efi_file_protocol_t *self, stfs_efi_file_protocol_t **out,
                                 const stfs_b0_c16_t *file_name, uint64_t open_mode,
                                 uint64_t attributes, void *token);
    stfs_efi_status_t (*read_ex)(stfs_efi_file_protocol_t *self, void *token);
    stfs_efi_status_t (*write_ex)(stfs_efi_file_protocol_t *self, void *token);
    stfs_efi_status_t (*flush_ex)(stfs_efi_file_protocol_t *self, void *token);
};

/* EFI_TIME（规范 2.9 §8.3）：2+1+1+1+1+1+1+1+4+2+1+1 = 16 字节。 */
typedef struct stfs_b0_efi_time {
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;
    uint8_t  pad1;
    uint32_t nanosecond;
    int16_t  timezone;
    uint8_t  daylight;
    uint8_t  pad2;
} stfs_b0_efi_time_t;

/* EFI_FILE_INFO（规范 2.9 §13.5.1）。固定部分 80 字节 =
 * 8(Size)+8(FileSize)+8(PhysicalSize)+3×16(EFI_TIME)+8(Attribute)。
 * `offsetof(file_name)` 就是规范里的 `SIZE_OF_EFI_FILE_INFO`；紧随其后是文件名的
 * UTF-16 串（含结尾 0）。**本包不动 ABI**：这是 UEFI 协议布局，不是 stfs.h 的结构。 */
typedef struct stfs_b0_file_info {
    uint64_t           size;
    uint64_t           file_size;
    uint64_t           physical_size;
    stfs_b0_efi_time_t create_time;
    stfs_b0_efi_time_t last_access_time;
    stfs_b0_efi_time_t modify_time;
    uint64_t           attribute;
    stfs_b0_c16_t      file_name[1];
} stfs_b0_file_info_t;

/* ==========================================================================
 * 5. EFI_DRIVER_BINDING_PROTOCOL
 *
 * ⚠️ `Supported` / `Start` **只有两个参数**（ControllerHandle, RemainingDevicePath）——
 * UEFI 规范 2.9 §11.1/§11.2。`Stop` 是三个（ControllerHandle, NumberOfChildren,
 * ChildHandleBuffer）。本包第一版曾把前两个写成三个参数（多一个"remaining interface"），
 * 那是把别的协议的 Supported 形状套上来了：固件只传两个，第三个寄存器是**垃圾值**。
 * 只声明少见的第三参数不会立刻崩，但会让"按参数校验"变成随机行为。
 * ========================================================================== */

typedef struct stfs_b0_driver_binding {
    stfs_efi_status_t (*supported)(void *controller_handle, const void *remaining_device_path);
    stfs_efi_status_t (*start)(void *controller_handle, const void *remaining_device_path);
    stfs_efi_status_t (*stop)(void *controller_handle, stfs_b0_uintn_t num_children,
                              void **children);
    uint32_t version;
    void    *image_handle;
    void    *driver_binding_handle;
} stfs_b0_driver_binding_t;

/* ==========================================================================
 * 6. 本驱动的厂商协议：卷信息（AC-B0.3 的可观测面）
 * ========================================================================== */

#define STFS_B0_VOLUME_INFO_VERSION 1u

typedef struct stfs_b0_volume_info {
    uint32_t struct_size;
    uint32_t info_version;
    uint32_t from_secondary;    /* 主总账损坏 → 已降级到副总账（1 = 已降级） */
    uint32_t boot_stage;        /* stfs_boot_stage_t（含 NOT_BOOT_VOLUME = 255） */
    uint32_t volume_bootable;   /* INV-7：探测得出的"此卷可引导" */
    uint32_t boot_entry_count;
    uint64_t ledger_version;
    uint32_t cluster_size;
    stfs_cluster_t root_log_cluster;   /* B7：地址域 u64（只读驱动按总账自述取根日志区） */
    uint64_t secondary_lba;         /* 取自总账（20 上报的盘上自描述值） */
    uint64_t boot_table_lba;
    uint64_t boot_table_backup_lba;
    uint64_t kernel_lba;            /* 0 = 无内核条目 */
    uint64_t kernel_size_bytes;
    uint32_t kernel_crc32c;
    int32_t  last_status;           /* 最近一次内部 stfs 状态（负值 = 错误） */
    uint32_t reserved0;

    /* —— 加性扩展（第二批 · 收口批）：阶段交接的**可调用面**与可观测面 ——
     * 为什么交接必须挂在已发布的协议上，而不能只留一个 C 符号：固件验收应用
     * （`test/uefi_app.c`）是经 `LoadImage` + `StartImage` **装载驱动镜像**的，
     * 它没有、也不该有驱动内部函数的链接面。只留 C 符号 ⇒ 交接只有宿主单测能碰，
     * 真固件里永远不实例化（"阶段二"就成了一句注释）。
     * 三个新成员一律**追加在末尾**：既有字段的偏移与语义一字未改，调用方按
     * `struct_size` 判定可用长度即可。`info_version` 保持 1（追加不改变既有语义）。 */
    stfs_status_t (*boot_handover)(void *self,
                                   const stfs_boot_handover_options_t *opts,
                                   stfs_boot_handover_result_t *out);
    uint32_t kernel_reads;          /* 内核载荷**真下设备**的累计次数（AC-B0.9 的行为面） */
    uint32_t authority;             /* stfs_authority_t（与交接结果同源，AC-B0.8） */
    stfs_gen_t volume_gen;          /* 已发布的卷级世代（0 = 尚未交接；AC-B0.10） */
} stfs_b0_volume_info_t;

/* ==========================================================================
 * 7. 驱动内部结构（本文件可见，便于宿主单测直接装配）
 * ========================================================================== */

/**
 * 卷实例。
 *
 * 为什么把内部结构放在头文件里：宿主单测要能**注入假 vtable**（不碰设备、
 * 不碰固件）来验路径/深度/不截断/阶段机；若把它藏在 .c 里，就只能靠固件跑，
 * 失败时无法二分。字段本身不含任何"外部不可见的状态"。
 *
 * 单卷单槽：第一批只服务一个 StFS 卷；第二个 StFS 卷的 Start 返回
 * OUT_OF_RESOURCES（多卷留到第二批，见 README「已知边界」）。
 */
typedef struct stfs_b0_volume {
    uint32_t in_use;
    uint32_t bootable;                 /* INV-7：引导表有效 ⇒ 1 */
    uint32_t stage;                    /* stfs_boot_stage_t */
    uint32_t have_kernel_entry;
    stfs_efi_block_io_t *bio;          /* 20 的类型，不自抄 */
    stfs_sp_uefi_ctx_t   uctx;
    stfs_sp_device_t     dev;
    stfs_handle_t        devh;
    stfs_safepath_v1_t   sp;           /* 经 stfs_sp_get_safepath_v1() 取得 */
    stfs_safe_context_t  safe;
    stfs_safe_ledger_result_t     led;
    stfs_safe_boot_table_result_t bt;
    stfs_safe_boot_entry_t        kernel_entry;
    stfs_status_t        last_status;  /* 厂商协议可观测面 */
    stfs_efi_simple_file_system_protocol_t sfsp;
    stfs_b0_volume_info_t info;
    /* —— 加性扩展（第二批 · 收口批）——
     * 为什么这些状态在**卷实例**里而不是塞进 `info`：`info` 是发布给固件的
     * 快照面（会被整体重填，见 `stfs_efi_internal.h`），而这三个是驱动自己的
     * 权威状态；发布面只是它们的**活值投影**（与 `last_status` 同一条纪律：
     * "厂商协议字段必须是活值，不是安装时的快照"）。 */
    stfs_gen_t volume_gen;             /* 每次**成功推进**的交接 +1（AC-B0.10） */
    uint32_t   authority;              /* stfs_authority_t；初始 0 = LOCAL */
    uint32_t   kernel_reads;           /* 内核载荷真下设备的累计次数（AC-B0.9） */
} stfs_b0_volume_t;

/* —— SFSP 进入面（协议函数指针指向它们）—— */
stfs_efi_status_t stfs_b0_sfsp_open_volume(stfs_efi_simple_file_system_protocol_t *self,
                                           stfs_efi_file_protocol_t **out_root);
stfs_efi_status_t stfs_b0_file_open(stfs_efi_file_protocol_t *self, stfs_efi_file_protocol_t **out,
                                    const stfs_b0_c16_t *file_name, uint64_t open_mode,
                                    uint64_t attributes);
stfs_efi_status_t stfs_b0_file_close(stfs_efi_file_protocol_t *self);
stfs_efi_status_t stfs_b0_file_delete(stfs_efi_file_protocol_t *self);
stfs_efi_status_t stfs_b0_file_read(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                                    void *buffer);
stfs_efi_status_t stfs_b0_file_write(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                                     void *buffer);
stfs_efi_status_t stfs_b0_file_get_position(stfs_efi_file_protocol_t *self,
                                            uint64_t *out_position);
stfs_efi_status_t stfs_b0_file_set_position(stfs_efi_file_protocol_t *self, uint64_t position);
stfs_efi_status_t stfs_b0_file_get_info(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                        stfs_b0_uintn_t *inout_size, void *info);
stfs_efi_status_t stfs_b0_file_set_info(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                        stfs_b0_uintn_t info_size, void *info);
stfs_efi_status_t stfs_b0_file_flush(stfs_efi_file_protocol_t *self);
stfs_efi_status_t stfs_b0_file_open_ex(stfs_efi_file_protocol_t *self,
                                       stfs_efi_file_protocol_t **out,
                                       const stfs_b0_c16_t *file_name, uint64_t open_mode,
                                       uint64_t attributes, void *token);
stfs_efi_status_t stfs_b0_file_read_ex(stfs_efi_file_protocol_t *self, void *token);
stfs_efi_status_t stfs_b0_file_write_ex(stfs_efi_file_protocol_t *self, void *token);
stfs_efi_status_t stfs_b0_file_flush_ex(stfs_efi_file_protocol_t *self, void *token);

/* —— 卷生命周期：见 `stfs_efi_internal.h`（驱动内部 helper，不进固件协议面）。 */

/**
 * 厂商协议上的交接入口（`stfs_b0_volume_info_t.boot_handover` 指向它）。
 * 形态与 SFSP 的 `open_volume` 同源：把发布面的指针还原成卷实例（`offsetof`）后
 * 转调内部头里的交接实现（见 `stfs_efi_internal.h`）。它**不重复**任何判据（阶段只能推进、世代只涨一次、
 * 数据盘拒收都只在一处）；不属于本驱动发布的协议实例则拒收。
 */
stfs_status_t stfs_b0_info_boot_handover(void *self,
                                         const stfs_boot_handover_options_t *opts,
                                         stfs_boot_handover_result_t *out);

/* —— 路径解析 —— 见 `stfs_efi_internal.h`（纯函数，可宿主单测）。 */


/* —— 阶段机（stfs_efi_boot.c）——
 *  阶段一与阶段交接见 `stfs_efi_internal.h`（驱动内部 helper）；
 *  下面两条仍在本头，已登记 `verify/wired-baseline.txt`。 */
stfs_status_t stfs_b0_boot_load_kernel(stfs_b0_volume_t *vol, uint8_t *buf, size_t buf_len,
                                       uint64_t *out_bytes, uint32_t *out_crc32c,
                                       uint32_t *out_crc_matches);
uint32_t stfs_b0_boot_stage(const stfs_b0_volume_t *vol);

/**
 * 内核载荷读通道（包内唯一计数点，AC-B0.9）的声明见 `stfs_efi_internal.h`：
 * 它不进固件协议面。
 */

/**
 * INV-6（设计稿 §6.2/§8.2）：可引导卷上，引导文件表所指文件**豁免物理迁移**。
 * `70` 的 `defrag` 必须把 `allow_kernel_file_move` 在可引导卷上**强制为 0**；
 * 否则下次冷启动按总账记载的 LBA 直读会读到已蒸发/已复用的块 ⇒ 引导失败。
 *
 * `70` 已完成 ⇒ 本不变量的验收**已落地**（第二批）：`test/test_ac12.c` 用 `70` 的
 * 真 `stfs_defrag_block()` 在可引导卷上整理内核文件的每个块，逐项比对 LBA 集合，
 * 并把"关掉闸门 ⇒ 就会迁移"作为**有牙负对照**。
 */
#define STFS_B0_ALLOW_KERNEL_FILE_MOVE 0u

/** 只读查询：本实现是否允许在可引导卷上迁移内核文件（恒 0；把不变量做成可调用的接口）。 */
uint8_t stfs_b0_kernel_lba_move_allowed(void);

/* —— 驱动绑定协议面（stfs_efi_driver.c）：Supported/Start/Stop 由固件经
 *    `EFI_DRIVER_BINDING_PROTOCOL` 的函数指针调用；协议安装/卸载是包内实现，
 *    声明见 `stfs_efi_internal.h`。 */
stfs_efi_status_t stfs_b0_driver_supported(void *controller_handle,
                                           const void *remaining_device_path);
stfs_efi_status_t stfs_b0_driver_start(void *controller_handle,
                                       const void *remaining_device_path);
stfs_efi_status_t stfs_b0_driver_stop(void *controller_handle, stfs_b0_uintn_t num_children,
                                      void **children);

/* ==========================================================================
 * 8. 编译期断言（字面量取自外部规范，不是"与本结构体自洽"——见文件头教训）
 * ========================================================================== */

STFS_STATIC_ASSERT(sizeof(stfs_b0_efi_time_t) == 16,
                   "EFI_TIME 尺寸须为 16 字节（UEFI 2.9 §8.3）");
STFS_STATIC_ASSERT(STFS_B0_SFSP_REVISION == 0x00010000ULL,
                   "EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION（UEFI 2.9 §13.4）");
STFS_STATIC_ASSERT(STFS_B0_FILE_REVISION == 0x00010000ULL,
                   "EFI_FILE_PROTOCOL_REVISION（UEFI 2.9 §13.5）");
/* ★task-24：引导表条目数的上界必须来自包 20 的布局定义，不许在 B0 里再写一个 4。
 *   20 那边已经有编译期静态断言把"宏 == 实际数组长度"钉住；这里再绑一次，
 *   保证 B0 遍历/判界用的是同一个数（换条目数时 B0 会**编译失败**而不是静默截断）。 */
STFS_STATIC_ASSERT(STFS_SAFE_BOOT_ENTRIES == 4u,
                   "B0 依赖引导表 4 条目（与 20 的 entries[STFS_SAFE_BOOT_ENTRIES] 同源）");
/* —— UEFI 结构偏移锁：字面量取自 UEFI 2.9 的表，**不是**从本结构体推出 ——
 * 声明"看起来没问题"不等于偏移对：包 20 的 media `last_block` 事故（偏移 20 vs 24）
 * 就是"自洽却错误、只在真固件里现形"。故这些偏移必须有机器核验。 */
STFS_STATIC_ASSERT(offsetof(stfs_b0_system_table_t, con_out) == 0x40,
                   "SystemTable.ConOut 偏移 0x40（UEFI 2.9 §4.3）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_system_table_t, boot_services) == 0x60,
                   "SystemTable.BootServices 偏移 0x60（UEFI 2.9 §4.3）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, create_event) == 0x50,
                   "BootServices.CreateEvent 偏移 0x50（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, install_protocol_interface) == 0x80,
                   "BootServices.InstallProtocolInterface 偏移 0x80（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, handle_protocol) == 0x98,
                   "BootServices.HandleProtocol 偏移 0x98（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, load_image) == 0xc8,
                   "BootServices.LoadImage 偏移 0xC8（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, start_image) == 0xd0,
                   "BootServices.StartImage 偏移 0xD0（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, connect_controller) == 0x108,
                   "BootServices.ConnectController 偏移 0x108（UEFI 2.9 §4.2）");
STFS_STATIC_ASSERT(offsetof(stfs_b0_boot_services_t, locate_handle_buffer) == 0x138,
                   "BootServices.LocateHandleBuffer 偏移 0x138（UEFI 2.9 §4.2）");

#ifdef __cplusplus
}
#endif

#endif /* STFS_B0_EFI_H */
