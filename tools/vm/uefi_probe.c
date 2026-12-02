/*
 * uefi_probe.c — L2 前置冒烟：在 OVMF 下经 EFI_BLOCK_IO 读**真实 StFS 镜像**
 * ============================================================================
 * 归属：`tools/vm/`（共享工程工具，归底层/协调）。
 *
 * **它不是 B0 驱动**。它只做一件事，并把这件事做到能在固件里跑：
 *     枚举块设备 → 用包 20 的 UEFI 平台包装挂上（`stfs_sp_uefi_attach`）
 *     → `ledger_parse` / `boot_table_parse` / `kernel_read` → 打印可判读的标记。
 *
 * 为什么值得单独做：设计稿 §12.2 的复用链"主总账 → 引导文件表 → 内核文件"
 * **只用到包 20**；把这条链在真固件 + 真块设备下跑通，L2（QEMU+OVMF 跑只读驱动）
 * 的风险面就只剩 `B0` 自己（协议实现 + 三阶段状态机）。
 *
 * 自含、零 EDK2 依赖：只用到 ConOut 与"枚举块设备"这几项 BootServices，
 * 结构布局按 UEFI 规范 2.x（x64：指针 8 字节）。BlockIo 的布局取自包 20 的
 * `safepath_uefi_types.h`（那是包装方的既有定义，不自抄一份）。
 *
 * 注意：**所有打印只用 ASCII**。本文件的宽字符转换是"逐字节拓宽"，
 *       非 ASCII（含中文）会变乱码，宿主脚本就无法按标记判定。
 *
 * 编译（zig；入口符号必须**字面叫 `EfiMain`**，实测见 tools/vm/README.md）：
 *   zig cc -target x86_64-uefi -fno-sanitize=undefined -O2 -o BOOTX64.EFI uefi_probe.c \
 *       20-兼容层与安全路径/safepath.c safepath_crc32c.c safepath_platform_uefi.c
 *
 * 标记（宿主脚本据此判定，QEMU 的退出码不参与判定）：
 *   StFS-VM-PROBE OK            全链通过
 *   StFS-VM-PROBE FAIL <原因>   任一环节失败（过程中已获得的字段仍会打印）
 */

#include "safepath.h"
#include "stfs_disk_layout.h"
#include "safepath_uefi_types.h"   /* stfs_efi_block_io_t / 状态码 */

/* ---------------------------------------------------------------- UEFI 目标的两个链接符号
 *
 * 这两个是**首次把包 20 链成 UEFI 应用**才暴露的问题（包 20 的阶段 4 只**编译**不链接，
 * 所以它自己的验收看不见）——`B0` 一定会撞上，这里先钉住：
 *
 *   1. `__chkstk`：x64 Windows ABI 下，**栈帧 > 4 KB** 的函数会先调它做栈探测。
 *      `safepath_platform_uefi.c` 的 `stfs_sp_uefi_io()` 有 `uint8_t blk[4096]` 栈上中转
 *      缓冲 ⇒ 帧超过 4 KB ⇒ 引用 `__chkstk`。**UEFI 下栈是固件一次性分配的**
 *      （没有 Windows 用户态那种守卫页机制），故空实现即可；`B0` 的正式做法应是
 *      链接 EDK II 的 BaseLib（它自带实现），或由包 20 评估把该缓冲改为静态。
 *   2. `_fltused`：MSVC ABI 的"本模块用过浮点"标记；UEFI 目标链接时同样需要。
 */
__asm__(".global __chkstk\n"
        "__chkstk:\n"
        "\tret\n");
int _fltused = 0;

/* ---------------------------------------------------------------- 规范布局的"量尺"
 *
 * 为什么需要一把独立的量尺：包 20 的 `stfs_efi_block_io_media_t` 把 `last_block`
 * 写成 `uint32_t`（落在偏移 20）；而 UEFI 规范里 `EFI_BLOCK_IO_MEDIA.LastBlock`
 * 是 `EFI_LBA`＝**UINT64**，因 8 字节对齐应落在偏移 **24**。
 *
 * 这类分歧**不能靠读规范文本断定**（文本与实现可能各有版本），但可以**在真固件里量**：
 * 把同一个 `media` 指针按规范布局再解释一遍，两个读数一比即出结论。
 * 量尺与包 20 的定义互相独立、各自成文，所以能互相证伪——这正是本探针的价值。
 */
typedef struct {
    uint32_t media_id;
    uint8_t  removable_media;
    uint8_t  present_media;
    uint8_t  logical_partition;
    uint8_t  read_only;
    uint8_t  write_caching;
    uint32_t block_size;
    uint32_t io_align;
    uint64_t last_block;    /* EFI_LBA：规范为 64 位 */
} probe_spec_media_t;

/* ---------------------------------------------------------------- 最小 UEFI 宿主类型 */

typedef uint16_t c16_t;

typedef struct {
    void *reset;
    stfs_efi_status_t (*output_string)(void *self, const c16_t *s);
} efi_text_out_t;

struct efi_boot_services;

typedef struct {
    uint64_t sig;
    uint32_t rev;
    uint32_t hdr_size;
    uint32_t crc;
    uint32_t reserved;
    c16_t   *fw_vendor;
    uint32_t fw_rev;
    uint32_t pad0;
    void    *con_in_handle;
    void    *con_in;
    void    *con_out_handle;
    efi_text_out_t *con_out;
    void    *std_err_handle;
    void    *std_err;
    void    *runtime_services;
    struct efi_boot_services *boot_services;
} efi_system_table_t;

typedef struct {
    uint8_t b[16];
} efi_guid_t;

/* 计时相关的两个 BootServices（`40/50` 真机取证要用真墙钟）：
 *   `GetNextMonotonicCount`：单调计数（频率由固件的 TimerLib 决定 ⇒ 不假定）；
 *   `Stall`：按微秒阻塞（本探针把它当**量尺**去标定上面的计数器的频率）。
 * 两者的槽位顺序即 UEFI 规范顺序（紧随 `ExitBootServices` 之后）。 */
typedef stfs_efi_status_t (*stfs_vm_monotonic_fn)(uint64_t *out_count);
typedef stfs_efi_status_t (*stfs_vm_stall_fn)(uint64_t microseconds);

/* EFI_BOOT_SERVICES：**必须按 UEFI 规范顺序**声明到 `LocateHandleBuffer`。
 * 用不到的成员一律 `void *`；只有 create/set/check/close_event、handle_protocol、
 * locate_handle_buffer 会被调用。 */
struct efi_boot_services {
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
    stfs_efi_status_t (*set_timer)(stfs_efi_event_t ev, uint32_t type, uint64_t trigger);
    void *wait_for_event;
    void *signal_event;
    stfs_efi_status_t (*close_event)(stfs_efi_event_t ev);
    stfs_efi_status_t (*check_event)(stfs_efi_event_t ev);
    void *install_protocol_interface;
    void *reinstall_protocol_interface;
    void *uninstall_protocol_interface;
    stfs_efi_status_t (*handle_protocol)(void *handle, const efi_guid_t *proto, void **out);
    void *reserved2;
    void *register_protocol_notify;
    void *locate_handle;
    void *locate_device_path;
    void *install_configuration_table;
    void *load_image;
    void *start_image;
    void *exit;
    void *unload_image;
    void *exit_boot_services;
    stfs_vm_monotonic_fn get_next_monotonic_count;
    stfs_vm_stall_fn stall;
    void *set_watchdog_timer;
    void *connect_controller;
    void *disconnect_controller;
    void *open_protocol;
    void *close_protocol;
    void *open_protocol_information;
    void *protocols_per_handle;
    stfs_efi_status_t (*locate_handle_buffer)(uint32_t search_type, const efi_guid_t *proto,
                                              void *search_key, uint64_t *out_count,
                                              void **out_buffer);
    void *locate_protocol;
};

#define EFI_BY_PROTOCOL 2u

/* EFI_BLOCK_IO_PROTOCOL 的 GUID（UEFI 规范固定值） */
static const efi_guid_t k_block_io_guid = {
    { 0x21, 0x5b, 0x4e, 0x96, 0x59, 0x64, 0xd2, 0x11,
      0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b }
};

/* ---------------------------------------------------------------- 输出（ConOut + ASCII→UTF-16） */

static efi_text_out_t *g_con_out;

static void wprint(const char *s)
{
    c16_t buf[192];
    uint32_t i = 0u;

    if (g_con_out == NULL || g_con_out->output_string == NULL) {
        return;
    }
    while (s[i] != '\0' && i < (uint32_t)(sizeof(buf) / sizeof(buf[0])) - 2u) {
        buf[i] = (c16_t)(unsigned char)s[i];
        i++;
    }
    buf[i++] = (c16_t)'\r';
    buf[i++] = (c16_t)'\n';
    buf[i] = 0;
    (void)g_con_out->output_string(g_con_out, buf);
}

static void wprint_hex64(const char *tag, uint64_t v)
{
    static const char hex[] = "0123456789abcdef";
    char out[96];
    uint32_t i = 0u;
    int shift;

    while (tag[i] != '\0' && i < 70u) {
        out[i] = tag[i];
        i++;
    }
    out[i++] = '0';
    out[i++] = 'x';
    for (shift = 60; shift >= 0; shift -= 4) {
        out[i++] = hex[(v >> shift) & 0xFu];
    }
    out[i] = '\0';
    wprint(out);
}

static void wprint_dec(const char *tag, uint64_t v)
{
    char digits[24];
    char out[96];
    uint32_t n = 0u, i = 0u, j;

    if (v == 0u) {
        digits[n++] = '0';
    }
    while (v > 0u && n < sizeof(digits)) {
        digits[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (tag[i] != '\0' && i < 70u) {
        out[i] = tag[i];
        i++;
    }
    for (j = 0u; j < n; j++) {
        out[i++] = digits[n - 1u - j];
    }
    out[i] = '\0';
    wprint(out);
}

/* ---------------------------------------------------------------- 输出外供
 *
 * `uefi_wiring.c`（60/70 真机接线）复用本文件的 ConOut 包装。只暴露这两个
 * 极薄的转发函数，**不把 g_con_out / 宽字符转换外扩**：接线单元不需要知道
 * 固件长什么样，它只要"能打印 ASCII 标记"。
 */
void stfs_vm_wprint(const char *s);
void stfs_vm_wprint_dec(const char *tag, uint64_t v);
void stfs_vm_wprint_hex(const char *tag, uint64_t v);

void stfs_vm_wprint(const char *s)
{
    wprint(s);
}

void stfs_vm_wprint_dec(const char *tag, uint64_t v)
{
    wprint_dec(tag, v);
}

void stfs_vm_wprint_hex(const char *tag, uint64_t v)
{
    wprint_hex64(tag, v);
}

/* 时钟外供（`uefi_journal.c` 的 40/50 真机取证要用真墙钟量重放耗时）：
 * 只暴露"读一次单调计数"与"阻塞若干微秒"两件事，不把 BootServices 表外扩。 */
static stfs_vm_monotonic_fn g_monotonic;
static stfs_vm_stall_fn     g_stall;

/** 读一次单调计数；返回 1 = 成功。 */
int stfs_vm_monotonic(uint64_t *out)
{
    if (g_monotonic == NULL || out == NULL) {
        return 0;
    }
    if (g_monotonic(out) != STFS_EFI_SUCCESS) {
        return 0;
    }
    return 1;
}

/** 按微秒阻塞；返回 1 = 成功。 */
int stfs_vm_stall_us(uint64_t microseconds)
{
    if (g_stall == NULL) {
        return 0;
    }
    if (g_stall(microseconds) != STFS_EFI_SUCCESS) {
        return 0;
    }
    return 1;
}

/* 60/70 真机接线入口（实现见 tools/vm/uefi_wiring.c）。返回 1 = 两个场景全通过。 */
int stfs_vm_wiring(stfs_safe_context_t *safe, uint64_t partition_sectors, uint32_t cluster_size);

/* 40/50 真机取证入口（实现见 tools/vm/uefi_journal.c）。返回 1 = 全链通过。 */
int stfs_vm_journal(stfs_safe_context_t *safe, uint64_t partition_sectors, uint32_t cluster_size);

/* 分区/按偏移打开真机取证入口（实现见 tools/vm/uefi_partition.c）。
 * 返回 1 = 通过。它需要"枚举到的块设备句柄"与一个不透明的 BootServices 句柄，
 * 而 UEFI 的取协议/挂设备细节都留在本文件（见下面三个薄转发）。 */
int stfs_vm_partition(void *bs, void **handles, uint64_t count);

/* ---------------------------------------------------------------- 块设备包装层：计数 + 故障注入
 *
 * 为什么注入面在**这里**（测试器具）而不是包 20（协调令 C 单元）：
 * 被测对象是**包 50 的恢复语义**，故障由器具制造；包 20 拿到的仍然是一个
 * `EFI_BLOCK_IO_PROTOCOL`，只是这个指针指向本器具的**转发壳** —— **包 20 一字未动**。
 *
 * 语义（详见交付说明「注入面设计」）：
 *   · `stfs_vm_io_fault_arm(lo, hi)`：**块号**半开区间 `[lo, hi)`；与该区间**有交叠**的
 *     **读**返回 `EFI_DEVICE_ERROR`（20 会把它映射成 `STFS_ERR_CORRUPT`，与真实设备
 *     错误走同一条上升路径）。判据是"交叠"而不是"起点落在区间内"，否则跨区读会漏网。
 *   · **写路径不受影响**：本轮只造"整片读不出来"；`fail_writes` 开关留位但恒 0
 *     （打印出来，避免"其实也拒了写"这类含糊）。
 *   · 顺带统计读/写调用次数与扇区数 ⇒ "耗时 vs **簇读数**"的实测锚点由它给出。
 */
typedef struct {
    stfs_efi_block_io_t  proto;      /* 必须是首成员：20 会把 this_ 当协议指针回传 */
    stfs_efi_block_io_t *real;
    uint64_t             reads;
    uint64_t             writes;
    uint64_t             sectors;
    uint64_t             fault_lo;
    uint64_t             fault_hi;
    uint64_t             fault_hits;
    uint32_t             armed;
    uint32_t             fail_writes;
} stfs_vm_io_shim_t;

static stfs_vm_io_shim_t g_io_shim;

/*
 * 偏移包装的**底层设备存储**：必须由本器具长期持有，**不能用被调函数的栈局部**。
 * 依据：包 20 `safepath.h` 的契约——`stfs_sp_offset_ctx_t.inner` 的字段注释写着
 * “底层设备（调用方持有）”，且 `stfs_sp_offset_attach` 把该指针存进 `octx`，
 * 之后每次 I/O 都走 `oc->inner->read_sectors(...)`。
 * 事故（2026-09-26，只在真固件现形）：原先用 `stfs_vm_attach_offset()` 的**栈局部**
 * ⇒ 函数一返回即悬空；前面几步只打印没压栈所以"看着正常"，直到 `stfs_st_open`
 * （30 打开位图 → 真读扇区）把旧栈槽冲成垃圾 ⇒ **#UD 跳到 0x00000000000B0000**，
 * `serial.log` 停在 `PART 512 30 geometry rc=0`。宿主侧没有这条路径，故本地零复现。
 * 同刻最多 2 个包装存活（主设备 + 固件分区子句柄），池取 4 足够且不必回收。
 */
#define STFS_VM_ATTACH_POOL 4u
static stfs_sp_device_t g_vm_inner_pool[STFS_VM_ATTACH_POOL];
static uint32_t         g_vm_inner_next;

static uint64_t shim_block_sectors(const stfs_vm_io_shim_t *s)
{
    uint64_t bs = 512u;

    if (s->real != NULL && s->real->media != NULL && s->real->media->block_size != 0u) {
        bs = (uint64_t)s->real->media->block_size;
    }
    return bs / 512u;
}

static int shim_overlaps(const stfs_vm_io_shim_t *s, uint64_t lba, uint64_t buffer_size)
{
    uint64_t bs = shim_block_sectors(s) * 512u;
    uint64_t lo = lba;
    uint64_t hi;

    if (s->armed == 0u || buffer_size == 0u || bs == 0u) {
        return 0;
    }
    hi = lba + (buffer_size / bs);
    return (lo < s->fault_hi && hi > s->fault_lo) ? 1 : 0;
}

static stfs_efi_status_t shim_reset(void *this_, uint8_t extended_verification)
{
    stfs_vm_io_shim_t *s = (stfs_vm_io_shim_t *)this_;

    if (s == NULL || s->real == NULL || s->real->reset == NULL) {
        return STFS_EFI_SUCCESS;
    }
    return s->real->reset(s->real, extended_verification);
}

static stfs_efi_status_t shim_read(void *this_, uint32_t media_id, uint64_t lba,
                                   uint64_t buffer_size, void *buffer)
{
    stfs_vm_io_shim_t *s = (stfs_vm_io_shim_t *)this_;

    if (s == NULL || s->real == NULL || s->real->read_blocks == NULL) {
        return STFS_EFI_DEVICE_ERROR;
    }
    s->reads += 1u;
    s->sectors += buffer_size / 512u;
    if (shim_overlaps(s, lba, buffer_size) != 0) {
        s->fault_hits += 1u;   /* 器具造的"这一片读不出来" */
        return STFS_EFI_DEVICE_ERROR;
    }
    return s->real->read_blocks(s->real, media_id, lba, buffer_size, buffer);
}

static stfs_efi_status_t shim_write(void *this_, uint32_t media_id, uint64_t lba,
                                    uint64_t buffer_size, void *buffer)
{
    stfs_vm_io_shim_t *s = (stfs_vm_io_shim_t *)this_;

    if (s == NULL || s->real == NULL || s->real->write_blocks == NULL) {
        return STFS_EFI_DEVICE_ERROR;
    }
    s->writes += 1u;
    if (s->fail_writes != 0u && shim_overlaps(s, lba, buffer_size) != 0) {
        s->fault_hits += 1u;
        return STFS_EFI_DEVICE_ERROR;
    }
    return s->real->write_blocks(s->real, media_id, lba, buffer_size, buffer);
}

static stfs_efi_status_t shim_flush(void *this_)
{
    stfs_vm_io_shim_t *s = (stfs_vm_io_shim_t *)this_;

    if (s == NULL || s->real == NULL || s->real->flush_blocks == NULL) {
        return STFS_EFI_SUCCESS;
    }
    return s->real->flush_blocks(s->real);
}

/** 用转发壳包住真 BlockIo；返回可交给 `stfs_sp_uefi_attach` 的句柄。 */
void *stfs_vm_io_shim(void *real_block_io)
{
    stfs_efi_block_io_t *real = (stfs_efi_block_io_t *)real_block_io;

    g_io_shim.real = real;
    g_io_shim.reads = 0u;
    g_io_shim.writes = 0u;
    g_io_shim.sectors = 0u;
    g_io_shim.fault_lo = 0u;
    g_io_shim.fault_hi = 0u;
    g_io_shim.fault_hits = 0u;
    g_io_shim.armed = 0u;
    g_io_shim.fail_writes = 0u;
    g_io_shim.proto.revision = (real != NULL) ? real->revision : 0u;
    g_io_shim.proto.media = (real != NULL) ? real->media : NULL;
    g_io_shim.proto.reset = shim_reset;
    g_io_shim.proto.read_blocks = shim_read;
    g_io_shim.proto.write_blocks = shim_write;
    g_io_shim.proto.flush_blocks = shim_flush;
    return (void *)&g_io_shim;
}

/** 武装读故障：`[lba_lo, lba_hi)` 是**块号**区间。 */
void stfs_vm_io_fault_arm(uint64_t lba_lo, uint64_t lba_hi)
{
    g_io_shim.fault_lo = lba_lo;
    g_io_shim.fault_hi = lba_hi;
    g_io_shim.armed = (lba_hi > lba_lo) ? 1u : 0u;
}

void stfs_vm_io_fault_disarm(void)
{
    g_io_shim.armed = 0u;
    g_io_shim.fault_lo = 0u;
    g_io_shim.fault_hi = 0u;
}

uint64_t stfs_vm_io_fault_hits(void)
{
    return g_io_shim.fault_hits;
}

uint64_t stfs_vm_io_reads(void)
{
    return g_io_shim.reads;
}

uint64_t stfs_vm_io_sectors(void)
{
    return g_io_shim.sectors;
}

uint64_t stfs_vm_io_block_sectors(void)
{
    return shim_block_sectors(&g_io_shim);
}

/** 计数归零（不动武装状态）。 */
void stfs_vm_io_reset(void)
{
    g_io_shim.reads = 0u;
    g_io_shim.writes = 0u;
    g_io_shim.sectors = 0u;
    g_io_shim.fault_hits = 0u;
}

/* ---------------------------------------------------------------- 按偏移打开的三个薄转发
 *
 * 分区取证（`tools/vm/uefi_partition.c`）要用到三件只有**本文件**才知道的事：
 *   ① 从块设备句柄取 `EFI_BLOCK_IO_PROTOCOL*`（要 BootServices::HandleProtocol）；
 *   ② 读"512 B 逻辑扇区"（4Kn 设备上要按**设备块**读再拷出 512 B）；
 *   ③ 把设备按"卷起始偏移"挂成包 20 的设备（要 BootServices 的定时服务表）。
 * 全部收在这里，分区取证文件因此不依赖任何 UEFI 类型（与 60/70、40/50 两段的写法一致）。
 */

/** 取某句柄的 `EFI_BLOCK_IO_PROTOCOL*`；NULL = 该句柄不是块设备。 */
void *stfs_vm_bio_of(void *bs_ptr, void *handle)
{
    struct efi_boot_services *bs = (struct efi_boot_services *)bs_ptr;
    stfs_efi_block_io_t *bio = NULL;

    if (bs == NULL || handle == NULL) {
        return NULL;
    }
    if (bs->handle_protocol(handle, &k_block_io_guid, (void **)&bio) != STFS_EFI_SUCCESS) {
        return NULL;
    }
    return (void *)bio;
}

/** 读一个 **512 B 逻辑扇区**（`lba512`）：按设备块读整块再拷出所需 512 B。
 *  返回 1 = 成功。4Kn 设备上 lba512 = 0..7 都落在块 0 里，故"不跨块"是硬条件。 */
int stfs_vm_bio_read_sector(void *bio_ptr, uint64_t lba512, uint8_t *out512)
{
    stfs_efi_block_io_t *bio = (stfs_efi_block_io_t *)bio_ptr;
    STFS_ALIGN8 uint8_t blk[4096];
    uint64_t bs, byte_off, blk_index, off_in_blk;
    stfs_efi_status_t st;

    if (bio == NULL || bio->media == NULL || bio->read_blocks == NULL || out512 == NULL) {
        return 0;
    }
    bs = (uint64_t)bio->media->block_size;
    if (bs == 0u || bs > (uint64_t)sizeof(blk)) {
        return 0;
    }
    byte_off = lba512 * 512u;
    blk_index = byte_off / bs;
    off_in_blk = byte_off % bs;
    if (off_in_blk + 512u > bs) {
        return 0; /* 本器具只读落在同一个设备块内的扇区（MBR/LBA1 都满足） */
    }
    st = bio->read_blocks(bio, bio->media->media_id, blk_index, bs, blk);
    if (STFS_EFI_IS_ERROR(st)) {
        return 0;
    }
    memcpy(out512, blk + (size_t)off_in_blk, 512u);
    return 1;
}

/**
 * 把某个 `EFI_BLOCK_IO_PROTOCOL` 按"卷起始偏移"挂成包 20 的设备：
 *   ① `stfs_sp_uefi_attach` —— 设备块大小取自**设备自述**（`media->block_size`）；
 *   ② `stfs_sp_offset_attach` —— 卷起点叠加在它之上（本批新增的加性入口）。
 * 返回 `STFS_OK` 或错误码；`*out_dev_block_size` 给出**20 自己换算出来**的块大小
 * （`sectors_per_block × 512`，不是器具猜的），`*out_cap_sectors` 给出卷容量（512 B 扇区）。
 */
stfs_status_t stfs_vm_attach_offset(void *bs_ptr, void *bio_ptr,
                                    uint64_t start_byte_offset, uint32_t cluster_size,
                                    stfs_sp_uefi_ctx_t *uctx, stfs_sp_offset_ctx_t *octx,
                                    stfs_sp_device_t *odev, stfs_handle_t *oh,
                                    uint32_t *out_dev_block_size, uint64_t *out_cap_sectors)
{
    struct efi_boot_services *bs = (struct efi_boot_services *)bs_ptr;
    stfs_sp_uefi_timer_fns_t timers;
    stfs_sp_device_t *inner;   /* 指向器具静态池，绝不指向本函数栈（见池声明处的事故注） */
    stfs_handle_t inner_h = 0;
    stfs_sp_placement_t pl;
    stfs_status_t rc;

    if (bs == NULL || bio_ptr == NULL || uctx == NULL || octx == NULL ||
        odev == NULL || oh == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    timers.struct_size = (uint32_t)sizeof(timers);
    timers.reserved0 = 0u;
    timers.create_event = bs->create_event;
    timers.set_timer = bs->set_timer;
    timers.check_event = bs->check_event;
    timers.close_event = bs->close_event;

    inner = &g_vm_inner_pool[g_vm_inner_next % STFS_VM_ATTACH_POOL];
    g_vm_inner_next++;
    stfs_vm_io_fault_disarm();   /* 器具安全：确保没有遗留的读故障武装 */
    rc = stfs_sp_uefi_attach(stfs_vm_io_shim(bio_ptr), &timers, uctx, inner, &inner_h);
    if (rc != STFS_OK) {
        return rc;
    }
    memset(&pl, 0, sizeof(pl));
    pl.struct_size = (uint32_t)sizeof(pl);
    pl.device_block_size = uctx->sectors_per_block * 512u; /* 设备自述 ⇒ 20 的换算结果 */
    pl.start_byte_offset = start_byte_offset;
    pl.cluster_size = cluster_size;
    if (out_dev_block_size != NULL) {
        *out_dev_block_size = pl.device_block_size;
    }
    rc = stfs_sp_offset_attach(inner, &pl, octx, odev, oh);
    if (rc != STFS_OK) {
        (void)stfs_sp_uefi_detach(inner_h);   /* 不留下定时事件（零分配纪律） */
        return rc;
    }
    if (out_cap_sectors != NULL) {
        *out_cap_sectors = octx->capacity_sectors;
    }
    return STFS_OK;
}

/* ---------------------------------------------------------------- 探针 */

static uint8_t g_kernel_buf[4096];   /* 内核载荷缓冲（本探针的镜像用 1536 B） */

/** 试挂一个块设备；是 StFS 卷就打印全链结果。返回 1 = 认出来了。 */
static int probe_device(struct efi_boot_services *bs, void *handle, uint32_t index)
{
    stfs_efi_block_io_t *bio = NULL;
    stfs_sp_uefi_ctx_t uctx;
    stfs_sp_uefi_timer_fns_t timers;
    stfs_sp_device_t dev;
    stfs_handle_t devh = 0;
    stfs_safepath_v1_t sp;
    stfs_safe_context_t safe;
    stfs_safe_ledger_result_t lr;
    stfs_safe_boot_table_result_t bt;
    stfs_safe_io_result_t io;
    stfs_status_t rc;
    uint32_t crc;

    if (bs->handle_protocol(handle, &k_block_io_guid, (void **)&bio) != STFS_EFI_SUCCESS ||
        bio == NULL || bio->media == NULL) {
        return 0;
    }
    wprint_dec("probe: device ", index);
    wprint_dec("        media blocks=", (uint64_t)bio->media->last_block + 1u);
    wprint_dec("        block_size=", (uint64_t)bio->media->block_size);
    wprint_dec("        logical_partition=", (uint64_t)bio->media->logical_partition);
    {
        /* 量尺对照：block_size 应一致（说明前缀偏移无误），last_block 若不一致即为布局分歧 */
        const probe_spec_media_t *sm = (const probe_spec_media_t *)(const void *)bio->media;
        wprint_dec("        DIAG spec block_size=", (uint64_t)sm->block_size);
        wprint_dec("        DIAG spec last_block+1=", sm->last_block + 1u);
    }

    /* 定时服务表由宿主（这里＝我们）从 BootServices 取；提供但不可用会明确报错 */
    timers.struct_size = (uint32_t)sizeof(timers);
    timers.reserved0 = 0u;
    timers.create_event = bs->create_event;
    timers.set_timer = bs->set_timer;
    timers.check_event = bs->check_event;
    timers.close_event = bs->close_event;

    rc = stfs_sp_uefi_attach(stfs_vm_io_shim((void *)bio), &timers, &uctx, &dev, &devh);
    if (rc != STFS_OK) {
        wprint_dec("        attach rc=", (uint64_t)(uint32_t)(-rc));
        return 0;
    }
    if (stfs_sp_get_safepath_v1(&sp) != STFS_OK) {
        wprint("        vtable FAILED");
        (void)stfs_sp_uefi_detach(devh);
        return 0;
    }

    safe.struct_size = (uint32_t)sizeof(safe);
    safe.cluster_size = 4096u;
    safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    safe.device = devh;

    /* —— 主总账（这一步就是"这是不是 StFS 卷"的判据）—— */
    lr.struct_size = (uint32_t)sizeof(lr);
    rc = sp.ledger_parse(&safe, &lr);
    if (rc != STFS_OK || lr.version == 0u) {
        wprint_dec("        ledger_parse rc=", (uint64_t)(uint32_t)(-rc));
        (void)stfs_sp_uefi_detach(devh);
        return 0;
    }
    wprint("        >>> StFS volume recognised <<<");
    wprint_dec("        ledger version=", (uint64_t)lr.version);
    wprint_dec("        cluster_size=", (uint64_t)lr.cluster_size);
    wprint_dec("        boot_entry_count=", (uint64_t)lr.boot_entry_count);
    wprint_hex64("        txn_id=", (uint64_t)lr.txn_id);
    wprint_dec("        root_log_cluster=", (uint64_t)lr.root_log_cluster);
    wprint_dec("        from_secondary=", (uint64_t)lr.from_secondary);
    /* v1.1.0 追加的副本地址（ABI 1.2）：固件侧也能拿到"另一份副本在哪" */
    wprint_dec("        secondary_lba=", lr.secondary_lba);
    wprint_dec("        boot_table_lba=", lr.boot_table_lba);
    wprint_dec("        boot_table_backup_lba=", lr.boot_table_backup_lba);

    /* —— 分区句柄（logical_partition=1）：只读卷级事实，**不跑写链** ——
     * 写链（60/70 接线 + 50 检查点/重放）在 4Kn 媒体上要求块对齐，而 v1 布局的事件记录
     * 按 512 B 扇区粒度落盘（见 20 的平台文件头说明）⇒ 分区句柄上跑写链会得到
     * INVALID_ARG。分区路的判据是"**按偏移打开**与**分区句柄**给出同一份事实"，
     * 那由 `tools/vm/uefi_partition.c` 用只读路径比对，不在这里跑写链。 */
    if (bio->media->logical_partition != 0u) {
        wprint("        (logical partition: read-only facts only)");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }

    /* —— 引导文件表 —— */
    bt.struct_size = (uint32_t)sizeof(bt);
    rc = sp.boot_table_parse(&safe, &bt);
    if (rc != STFS_OK || bt.entry_count == 0u) {
        wprint_dec("        boot_table_parse rc=", (uint64_t)(uint32_t)(-rc));
        wprint("StFS-VM-PROBE FAIL boot_table");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    wprint_dec("        boot entries=", (uint64_t)bt.entry_count);
    wprint_dec("        entry0.lba=", bt.entries[0].lba);
    wprint_dec("        entry0.size_bytes=", bt.entries[0].size_bytes);
    wprint_hex64("        entry0.crc32c=", (uint64_t)bt.entries[0].crc32c);

    /* —— 内核文件：读到固定缓冲并**独立复算 CRC32C** 与引导表比对 —— */
    if (bt.entries[0].size_bytes == 0u || bt.entries[0].size_bytes > sizeof(g_kernel_buf)) {
        wprint("StFS-VM-PROBE FAIL kernel_size");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    io.struct_size = (uint32_t)sizeof(io);
    rc = sp.kernel_read(&safe, &bt.entries[0], g_kernel_buf, sizeof(g_kernel_buf), &io);
    if (rc != STFS_OK) {
        wprint_dec("        kernel_read rc=", (uint64_t)(uint32_t)(-rc));
        wprint("StFS-VM-PROBE FAIL kernel_read");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    crc = stfs_sp_crc32c(g_kernel_buf, (size_t)bt.entries[0].size_bytes);
    wprint_hex64("        kernel crc32c(computed)=", (uint64_t)crc);
    if (crc != bt.entries[0].crc32c) {
        wprint("StFS-VM-PROBE FAIL kernel_crc_mismatch");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    wprint("        kernel CRC matches boot table");
    wprint("        >>> wiring: 60/70 onto the real volume <<<");
    if (stfs_vm_wiring(&safe, (uint64_t)bio->media->last_block + 1u, safe.cluster_size) == 0) {
        wprint("StFS-VM-PROBE FAIL wiring");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    wprint("        >>> journal: 40 ledger + 50 checkpoint/replay on the real volume <<<");
    if (stfs_vm_journal(&safe, (uint64_t)bio->media->last_block + 1u, safe.cluster_size) == 0) {
        wprint("StFS-VM-PROBE FAIL journal");
        (void)stfs_sp_uefi_detach(devh);
        return 1;
    }
    wprint("StFS-VM-JOURNAL OK");
    (void)stfs_sp_uefi_detach(devh);
    wprint("StFS-VM-PROBE OK");
    return 1;
}

stfs_efi_status_t EfiMain(void *image_handle, efi_system_table_t *st)
{
    struct efi_boot_services *bs;
    void *buffer = NULL;
    uint64_t count = 0u;
    uint64_t i;
    int found = 0;

    (void)image_handle;
    if (st == NULL) {
        return STFS_EFIERR(1);
    }
    g_con_out = st->con_out;
    bs = st->boot_services;
    if (bs == NULL) {
        wprint("StFS-VM-PROBE FAIL no_boot_services");
        return STFS_EFIERR(1);
    }
    g_monotonic = bs->get_next_monotonic_count;
    g_stall = bs->stall;
    if (g_monotonic == NULL || g_stall == NULL) {
        /* 计时服务不可用 ⇒ 40/50 的"实测耗时"无据 ⇒ 明确失败，不静默跳过 */
        wprint("StFS-VM-PROBE FAIL no_timer_services");
        return STFS_EFIERR(1);
    }
    wprint("StFS-VM-PROBE: 20 UEFI wrapper x OVMF x real image");

    if (bs->locate_handle_buffer(EFI_BY_PROTOCOL, &k_block_io_guid, NULL, &count,
                                 &buffer) != STFS_EFI_SUCCESS) {
        wprint("StFS-VM-PROBE FAIL locate_handle_buffer");
        return STFS_EFIERR(1);
    }
    wprint_dec("block devices=", count);
    for (i = 0u; i < count; i++) {
        if (probe_device(bs, ((void **)buffer)[i], (uint32_t)i) != 0) {
            found = 1;
        }
    }
    if (found == 0) {
        wprint("StFS-VM-PROBE FAIL no_stfs_volume");
        return STFS_EFIERR(1);
    }
    /* ---------- 分区 / 按偏移打开（S2 加性扩展的真机取证）----------
     * 排在主链之后：它要读的是**带分区表的整盘**，且要经 30/40 复核卷级事实。
     * 它自己打印 `StFS-VM-PART OK` / `StFS-VM-PART FAIL <原因>`。 */
    wprint("        >>> partition: 20 offset open onto a real partition table <<<");
    if (stfs_vm_partition((void *)bs, (void **)buffer, count) == 0) {
        wprint("StFS-VM-PART FAIL partition");
        return STFS_EFIERR(1);
    }
    wprint("StFS-VM-PART OK");
    return STFS_EFI_SUCCESS;
}
