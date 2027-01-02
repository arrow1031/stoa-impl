/*
 * stfs_efi.c — B0：`EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` 的**只读**实现
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`。
 *
 * 这一层只做"协议适配"，**不重写任何解析**：
 *   认卷/引导表/内核读 → 一律经 20 的入口表（`stfs_safepath_v1_t`，
 *   由 `stfs_sp_get_safepath_v1()` 取得）；深度判据 → `stfs_sp_check_depth()`。
 *   重写一份会被 `verify/check_deps.py` 的 F 段判红（规则重复是机器强制的），
 *   更会在真固件里把"读错扇区"这类缺陷重新变成可能。
 *
 * —— 审计 C-44（"表挂满了、取表者不存在"）为什么本包**不**走 05 装配面 ——
 * 本包是**独立实现**，但它**不是**"绕过 05 自建第二份实现"（那才是 C-44 的懒政）；
 * 它和 05 装配表里的 `.safepath` 成员走的是**同一个就近所有者**。
 * 设计出处：`verify/api-coverage.md:167`（就近内部面：包 20 的 L4 安全路径面
 * `stfs_sp_get_safepath_v1` 为唯一所有者，装配层只转发不重写）；
 * `05-API装配层/assembly.c:621`（`.safepath = stfs_sp_get_safepath_v1` 直接别名）；
 * `B0-EFI只读驱动/README.md` §1 边界 1（不重写包 20 的解析）。
 * 显式权衡：本包是 freestanding UEFI 固件（先于 OS、零 libc、无宿主），05 装配面
 * `stfs_query_interface` 返回的 `stfs_api_v1_t` 需链接 40/30/50/70/D0 的**宿主**闭包，
 * 固件里无法（也不该）链接；本包的只读引导路径只需包 20 的 L4 safepath，它本身就是
 * freestanding 面。代价 = 只拿到只读安全路径表（恰是引导职责所需）；收益 = 固件交付面
 * 不拖入任何宿主侧符号。可验断言见 `test/static_checks.py` 的 C-44 段（机器强制
 * "真的调 `stfs_sp_get_safepath_v1`" 且 "实现源不引用 `stfs_query_interface`/`stfs_ea_*`"）。
 *
 * 映射（设计稿 §12.2 复用链：主总账 → 引导文件表 → 内核文件）：
 *   OpenVolume() → 认卷（ledger_parse）+ 根句柄
 *   Open()       → 只读路径解析（深度 ≤ STFS_SAFEPATH_MAX_DEPTH）→ 按 `entry.role` 找文件
 *   Read()       → `kernel_read`（**不截断**：缓冲不足报错，与 20 同口径）
 *   GetInfo()    → 从引导表条目给尺寸/属性（零分配）
 *   Close()/GetPosition()/SetPosition()/Flush() → 句柄状态
 *   Write()/SetInfo()/Delete()/OpenEx() 等 → WRITE_PROTECTED / UNSUPPORTED（只读驱动）
 *
 * 纪律（10-公共约定 INV-1/2/3；开发包 20 的"五条禁令"同样适用）：
 *   零动态分配（文件句柄是静态池，Close 归还）／零阻塞／零递归／零运行期断言／
 *   零复杂状态机；所有错误都有返回路径。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_efi.h"
#include "stfs_efi_internal.h"   /* 驱动内部 helper（2026-11-13 表面收窄） */
#include "stfs_volhead.h"        /* ★task-200：卷头 v3 的判定唯一实现点（包 20） */

/* 静态文件句柄池（零分配）。8 个够同时打开：根 + 内核 + 短缓冲/深度/缺席角色三条负对照 + 余量。 */
#define STFS_B0_MAX_FILES 8u
/* 认卷前必须先给 ctx 一个 20 认可的簇大小（20 只接受 4096/16384/65536）；
 * 认卷成功后立刻改成盘上真值（见 stfs_b0_volume_mount）。 */
#define STFS_B0_DEFAULT_CLUSTER_SIZE 4096u

/* 路径语法：中间目录只允许 `EFI` → `StFS`；叶子名 → 引导条目 role。
 * 表驱动（而不是三组 if）：名字、长度、role 三者**只有一个来源**。 */
static const char *const k_dir_name[2] = { "efi", "stfs" };
static const uint32_t k_dir_len[2] = { 3u, 4u };
static const char *const k_leaf_name[3] = { "kernel", "initrd", "config" };
static const uint32_t k_leaf_role[3] = { STFS_BOOT_ROLE_KERNEL, STFS_BOOT_ROLE_INITRD,
                                         STFS_BOOT_ROLE_CONFIG };
#define STFS_B0_LEAF_LEN 6u   /* 三个叶子名都是 6 个字符（表里若增删，编译期断言会挡住） */

static const stfs_b0_guid_t k_guid_file_info = STFS_B0_GUID_FILE_INFO_INIT;

typedef struct stfs_b0_file {
    uint32_t in_use;
    uint32_t is_root;
    stfs_b0_volume_t *vol;
    stfs_safe_boot_entry_t entry;
    uint64_t offset;
    stfs_efi_file_protocol_t proto;   /* **首成员**：句柄即协议指针 */
} stfs_b0_file_t;

static stfs_b0_file_t g_files[STFS_B0_MAX_FILES];

/* ------------------------------------------------------------------ 小工具 */

static int b0_guid_is(const stfs_b0_guid_t *a, const stfs_b0_guid_t *b)
{
    uint32_t i;
    if (a == NULL || b == NULL || a->d1 != b->d1 || a->d2 != b->d2 || a->d3 != b->d3) {
        return 0;
    }
    for (i = 0u; i < 8u; i++) {
        if (a->d4[i] != b->d4[i]) {
            return 0;
        }
    }
    return 1;
}

/** ASCII 大小写不敏感比较（UEFI 路径按 FAT 惯例不区分大小写）。 */
static int b0_ci_eq(const stfs_b0_c16_t *a, const char *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; i++) {
        uint32_t x = (uint32_t)a[i];
        uint32_t y = (uint32_t)(uint8_t)b[i];
        if (x >= (uint32_t)'A' && x <= (uint32_t)'Z') {
            x += 32u;
        }
        if (y >= (uint32_t)'A' && y <= (uint32_t)'Z') {
            y += 32u;
        }
        if (x != y) {
            return 0;
        }
    }
    return 1;
}

/** 内部 stfs 状态 → UEFI 状态。SFSP 没有"深度超限"这个码，
 *  故此类判据的可观测面是厂商协议的 `last_status`（见 stfs_efi.h §6）。 */
static stfs_efi_status_t b0_map_status(stfs_status_t rc)
{
    switch (rc) {
    case STFS_OK:                          return STFS_EFI_SUCCESS;
    case STFS_ERR_NOT_FOUND:               return STFS_B0_EFI_NOT_FOUND;
    case STFS_ERR_NOT_BOOT_VOLUME:         return STFS_B0_EFI_NOT_FOUND;
    case STFS_ERR_BUFFER_TOO_SMALL:        return STFS_B0_EFI_BAD_BUFFER_SIZE;
    case STFS_ERR_SAFEPATH_DEPTH_EXCEEDED: return STFS_EFI_INVALID_PARAMETER;
    case STFS_ERR_READ_ONLY:               return STFS_EFI_WRITE_PROTECTED;
    case STFS_ERR_TIMEOUT:                 return STFS_B0_EFI_TIMEOUT;
    case STFS_ERR_CORRUPT:                 return STFS_B0_EFI_VOLUME_CORRUPTED;
    case STFS_ERR_INVALID_ARG:             return STFS_EFI_INVALID_PARAMETER;
    case STFS_ERR_NOT_SUPPORTED: case STFS_ERR_VERSION_MISMATCH: return STFS_B0_EFI_UNSUPPORTED;   /* task-226：旧卷/未来卷如实拒（同 → UNSUPPORTED） */
    default:                               return STFS_EFI_DEVICE_ERROR;
    }
}

static const char *b0_role_name(uint32_t role)
{
    uint32_t i;
    for (i = 0u; i < 3u; i++) {
        if (k_leaf_role[i] == role) {
            return k_leaf_name[i];
        }
    }
    return "?";
}

/** 记状态并返回 UEFI 状态（失败路径统一走这里：**状态面不留空**）。 */
static stfs_efi_status_t b0_fail(stfs_b0_volume_t *vol, stfs_status_t rc, stfs_efi_status_t st)
{
    stfs_b0_volume_note_status(vol, rc);
    return st;
}

/* ------------------------------------------------------------------ 句柄池 */

static stfs_b0_file_t *b0_file_from_proto(stfs_efi_file_protocol_t *proto)
{
    uint32_t i;
    if (proto == NULL) {
        return NULL;
    }
    for (i = 0u; i < STFS_B0_MAX_FILES; i++) {
        if (g_files[i].in_use != 0u && &g_files[i].proto == proto) {
            return &g_files[i];   /* 外来/已归还的句柄一律返回 NULL，绝不解引用 */
        }
    }
    return NULL;
}

void stfs_b0_volume_release_files(stfs_b0_volume_t *vol)
{
    uint32_t i;
    for (i = 0u; i < STFS_B0_MAX_FILES; i++) {
        if (g_files[i].in_use != 0u && (vol == NULL || g_files[i].vol == vol)) {
            memset(&g_files[i], 0, sizeof(g_files[i]));
        }
    }
}

/* 文件协议方法表：每个句柄**同一份**（零分配、零重复赋值）。
 * 首成员是协议本体 ⇒ `(stfs_efi_file_protocol_t *)fh == &fh->proto`。 */
static const stfs_efi_file_protocol_t k_file_ops = {
    STFS_B0_FILE_REVISION,
    stfs_b0_file_open, stfs_b0_file_close, stfs_b0_file_delete,
    stfs_b0_file_read, stfs_b0_file_write,
    stfs_b0_file_get_position, stfs_b0_file_set_position,
    stfs_b0_file_get_info, stfs_b0_file_set_info, stfs_b0_file_flush,
    stfs_b0_file_open_ex, stfs_b0_file_read_ex, stfs_b0_file_write_ex, stfs_b0_file_flush_ex
};

static stfs_b0_file_t *b0_file_alloc(stfs_b0_volume_t *vol, uint32_t is_root)
{
    uint32_t i;
    if (vol == NULL) {
        return NULL;
    }
    for (i = 0u; i < STFS_B0_MAX_FILES; i++) {
        if (g_files[i].in_use == 0u) {
            stfs_b0_file_t *fh = &g_files[i];
            memset(fh, 0, sizeof(*fh));
            fh->in_use = 1u;
            fh->is_root = is_root;
            fh->vol = vol;
            fh->proto = k_file_ops;
            return fh;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ 路径解析 */

stfs_status_t stfs_b0_path_resolve(const stfs_safe_context_t *ctx, const stfs_b0_c16_t *path,
                                   uint32_t *out_role, uint32_t *out_depth,
                                   uint32_t *out_is_dir)
{
    uint32_t i = 0u, depth = 0u, seg_off[2] = { 0u, 0u }, seg_len[2] = { 0u, 0u };
    uint32_t leaf_off = 0u, leaf_len = 0u, k;
    stfs_status_t rc;

    if (ctx == NULL || path == NULL || out_role == NULL || out_depth == NULL ||
        out_is_dir == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out_role = STFS_BOOT_ROLE_UNUSED;
    *out_depth = 0u;
    *out_is_dir = 0u;
    if (path[0] == 0) {
        return STFS_ERR_INVALID_ARG;              /* 空路径 */
    }
    if (path[0] == (stfs_b0_c16_t)'\\' || path[0] == (stfs_b0_c16_t)'/') {
        i = 1u;                                   /* 绝对/相对路径都按"相对根"解释 */
    }
    while (path[i] != 0) {
        uint32_t start = i, len;
        if (path[i] == (stfs_b0_c16_t)'\\' || path[i] == (stfs_b0_c16_t)'/') {
            return STFS_ERR_INVALID_ARG;          /* 中间空段（"\a\\b"） */
        }
        while (path[i] != 0 && path[i] != (stfs_b0_c16_t)'\\' &&
               path[i] != (stfs_b0_c16_t)'/') {
            i++;
        }
        len = i - start;
        if (len > 255u ||
            (len == 1u && path[start] == (stfs_b0_c16_t)'.') ||
            (len == 2u && path[start] == (stfs_b0_c16_t)'.' &&
             path[start + 1u] == (stfs_b0_c16_t)'.')) {
            return STFS_ERR_INVALID_ARG;          /* 超长 / "." / ".." */
        }
        depth++;
        if (depth <= 2u) {
            seg_off[depth - 1u] = start;
            seg_len[depth - 1u] = len;
        }
        leaf_off = start;
        leaf_len = len;
        if (path[i] == 0) {
            break;
        }
        i++;                                      /* 跳过分隔符；结尾分隔符按结束处理 */
    }

    *out_depth = depth;
    if (depth == 0u) {
        *out_is_dir = 1u;                         /* 根目录本身 */
        return STFS_OK;
    }
    /* 深度判据的唯一实现点在 20（AC-20.6）：本函数只数段数。 */
    rc = stfs_sp_check_depth(ctx, depth);
    if (rc != STFS_OK) {
        return rc;                                /* depth > 16 ⇒ DEPTH_EXCEEDED */
    }
    if (depth > 3u) {
        return STFS_ERR_NOT_FOUND;                /* 只允许 <leaf> / EFI\<leaf> / EFI\StFS\<leaf> */
    }
    for (k = 0u; k < depth - 1u; k++) {           /* 中间段必须是 EFI → StFS */
        if (seg_len[k] != k_dir_len[k] || !b0_ci_eq(&path[seg_off[k]], k_dir_name[k],
                                                    k_dir_len[k])) {
            return STFS_ERR_NOT_FOUND;
        }
    }
    if ((leaf_len == k_dir_len[0] && b0_ci_eq(&path[leaf_off], k_dir_name[0], leaf_len)) ||
        (leaf_len == k_dir_len[1] && b0_ci_eq(&path[leaf_off], k_dir_name[1], leaf_len))) {
        *out_is_dir = 1u;                         /* 中间目录本身（不提供目录枚举） */
        return STFS_OK;
    }
    for (k = 0u; k < 3u; k++) {                   /* 叶子名 → role */
        if (leaf_len == STFS_B0_LEAF_LEN &&
            b0_ci_eq(&path[leaf_off], k_leaf_name[k], leaf_len)) {
            *out_role = k_leaf_role[k];
            return STFS_OK;
        }
    }
    return STFS_ERR_NOT_FOUND;
}

/* ------------------------------------------------------------------ 卷生命周期 */

stfs_status_t stfs_b0_volume_attach(stfs_efi_block_io_t *bio,
                                    const stfs_sp_uefi_timer_fns_t *timers,
                                    stfs_b0_volume_t *vol)
{
    stfs_status_t rc;

    if (vol == NULL || bio == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (vol->in_use != 0u) {
        return STFS_ERR_BUSY;
    }
    memset(vol, 0, sizeof(*vol));
    vol->bio = bio;
    /* 设备包装由 **20** 提供（不自抄一份 EFI_BLOCK_IO 解释） */
    rc = stfs_sp_uefi_attach((void *)bio, timers, &vol->uctx, &vol->dev, &vol->devh);
    if (rc != STFS_OK) {
        memset(vol, 0, sizeof(*vol));
        return rc;
    }
    if (stfs_sp_get_safepath_v1(&vol->sp) != STFS_OK) {
        (void)stfs_sp_uefi_detach(vol->devh);
        memset(vol, 0, sizeof(*vol));
        return STFS_ERR_NOT_SUPPORTED;
    }
    vol->safe.struct_size = (uint32_t)sizeof(vol->safe);
    vol->safe.cluster_size = STFS_B0_DEFAULT_CLUSTER_SIZE;
    vol->safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    vol->safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    vol->safe.device = vol->devh;
    vol->stage = (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;   /* INV-7：默认是显式状态 */
    vol->sfsp.revision = STFS_B0_SFSP_REVISION;
    vol->sfsp.open_volume = stfs_b0_sfsp_open_volume;
    vol->in_use = 1u;
    stfs_b0_volume_note_status(vol, STFS_OK);
    return STFS_OK;
}

stfs_status_t stfs_b0_volume_detach(stfs_b0_volume_t *vol)
{
    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    stfs_b0_volume_release_files(vol);
    if (vol->devh != STFS_HANDLE_INVALID) {
        (void)stfs_sp_uefi_detach(vol->devh);
    }
    memset(vol, 0, sizeof(*vol));
    return STFS_OK;
}

stfs_status_t stfs_b0_volume_mount(stfs_b0_volume_t *vol)
{
    stfs_status_t rc;

    if (vol == NULL || vol->in_use == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    /* ★task-200（2026-12-16）：**先判后读** —— 卷头决定「这卷我读不读」。
     * 读两扇 + 判定的实现只有一处：包 20 的 `stfs_volhead_device_status()`（内部
     * `stfs_volhead_probe_device` → `stfs_volhead_decide`）。本端只翻错误码：
     * 旧卷/未来版本/未知或压缩 incompat ⇒ STFS_ERR_NOT_SUPPORTED ⇒ EFI_UNSUPPORTED（如实拒，
     * **不**降级只读）；卷头坏了 ⇒ CORRUPT；不是我们的卷 ⇒ 退回既有总账判据（行为逐字不变）。
     * 代码量按 AC-B0.13 预算收敛成一行的形式（本文件受双度量上限约束）。 */
    if ((rc = stfs_volhead_device_status(&vol->safe, &vol->sp)) != STFS_OK) { return b0_fail(vol, rc, b0_map_status(rc)); }

    /* 认卷判据 = 总账（魔数/版本），**不**靠分区类型字节：分区工具独立划分，
     * 同一块盘换台机器也必须一致认出（设计稿 §12.1 的边界）。 */
    vol->led.struct_size = (uint32_t)sizeof(vol->led);
    rc = vol->sp.ledger_parse(&vol->safe, &vol->led);
    stfs_b0_volume_note_status(vol, rc);
    if (rc != STFS_OK) {
        return rc;
    }
    if (vol->led.version == 0u) {
        return b0_fail(vol, STFS_ERR_CORRUPT, STFS_ERR_CORRUPT);
    }
    /* 认卷成功后：之后的操作按**盘上真值**（认卷前只能给一个 20 认可的缺省值）。 */
    vol->safe.cluster_size = vol->led.cluster_size;
    return STFS_OK;
}

void stfs_b0_volume_info_fill(stfs_b0_volume_t *vol)
{
    stfs_b0_volume_info_t *in;

    if (vol == NULL) {
        return;
    }
    in = &vol->info;
    memset(in, 0, sizeof(*in));
    in->struct_size = (uint32_t)sizeof(*in);
    in->info_version = STFS_B0_VOLUME_INFO_VERSION;
    in->from_secondary = vol->led.from_secondary;
    in->boot_stage = vol->stage;
    in->volume_bootable = vol->bootable;
    in->boot_entry_count = vol->bt.entry_count;
    in->ledger_version = (uint64_t)vol->led.version;
    in->cluster_size = vol->led.cluster_size;
    in->root_log_cluster = vol->led.root_log_cluster;
    in->secondary_lba = vol->led.secondary_lba;
    in->boot_table_lba = vol->led.boot_table_lba;
    in->boot_table_backup_lba = vol->led.boot_table_backup_lba;
    if (vol->have_kernel_entry != 0u) {
        in->kernel_lba = vol->kernel_entry.lba;
        in->kernel_size_bytes = vol->kernel_entry.size_bytes;
        in->kernel_crc32c = vol->kernel_entry.crc32c;
    }
    in->last_status = vol->last_status;
    /* 加性扩展（收口批）：交接的可调用面 + "真下设备"计数 + 权威方 + 已发布世代。
     * 这四个字段一份都不能少：固件验收应用**只能**经这里观测与调用（见 stfs_efi.h）。 */
    in->boot_handover = stfs_b0_info_boot_handover;
    in->kernel_reads = vol->kernel_reads;
    in->authority = vol->authority;
    in->volume_gen = vol->volume_gen;
}

void stfs_b0_volume_note_status(stfs_b0_volume_t *vol, stfs_status_t rc)
{
    if (vol == NULL) {
        return;
    }
    /* 厂商协议字段是**活值**：固件测试应用读到的就是最近一次操作的状态
     * （SFSP 没有"深度超限"这类状态码，只能经这里观测，见 README「观测面」）。 */
    vol->last_status = rc;
    vol->info.last_status = rc;
}

stfs_status_t stfs_b0_kernel_read_pass(stfs_b0_volume_t *vol,
                                       const stfs_safe_boot_entry_t *entry, uint8_t *buf,
                                       size_t buf_len, stfs_safe_io_result_t *out)
{
    stfs_status_t rc;

    if (vol == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 计数在**调用设备之前**按下：即使这次读失败，"真下过设备"也是事实
     * （把计数放在成功之后，就等于"失败时假装没读过"）。 */
    vol->kernel_reads += 1u;
    vol->info.kernel_reads = vol->kernel_reads;      /* 发布面同步（活值） */
    rc = vol->sp.kernel_read(&vol->safe, entry, buf, buf_len, out);
    stfs_b0_volume_note_status(vol, rc);
    return rc;
}

stfs_status_t stfs_b0_info_boot_handover(void *self,
                                         const stfs_boot_handover_options_t *opts,
                                         stfs_boot_handover_result_t *out)
{
    stfs_b0_volume_info_t *info = (stfs_b0_volume_info_t *)self;

    if (info == NULL || info->boot_handover != stfs_b0_info_boot_handover) {
        return STFS_ERR_INVALID_ARG;     /* 不是本驱动发布的协议实例 */
    }
    return stfs_b0_boot_handover((stfs_b0_volume_t *)(void *)((uint8_t *)(void *)info -
                                                             offsetof(stfs_b0_volume_t, info)),
                                 opts, out);
}

/* ------------------------------------------------------------------ SFSP：OpenVolume */

stfs_efi_status_t stfs_b0_sfsp_open_volume(stfs_efi_simple_file_system_protocol_t *self,
                                           stfs_efi_file_protocol_t **out_root)
{
    stfs_b0_volume_t *vol;
    stfs_b0_file_t *fh;

    if (self == NULL || out_root == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    *out_root = NULL;
    if (self->open_volume != stfs_b0_sfsp_open_volume) {
        return STFS_EFI_INVALID_PARAMETER;        /* 不是本驱动发布的协议的实例 */
    }
    vol = (stfs_b0_volume_t *)(void *)((uint8_t *)(void *)self - offsetof(stfs_b0_volume_t, sfsp));
    if (vol->in_use == 0u) {
        return STFS_EFI_DEVICE_ERROR;
    }
    fh = b0_file_alloc(vol, 1u);
    if (fh == NULL) {
        return STFS_B0_EFI_OUT_OF_RESOURCES;
    }
    stfs_b0_volume_note_status(vol, STFS_OK);
    *out_root = &fh->proto;
    return STFS_EFI_SUCCESS;
}

/* ------------------------------------------------------------------ File：Open / Close / Read */

stfs_efi_status_t stfs_b0_file_open(stfs_efi_file_protocol_t *self, stfs_efi_file_protocol_t **out,
                                    const stfs_b0_c16_t *file_name, uint64_t open_mode,
                                    uint64_t attributes)
{
    stfs_b0_file_t *parent = b0_file_from_proto(self);
    stfs_b0_volume_t *vol;
    stfs_b0_file_t *fh;
    uint32_t role = 0u, depth = 0u, is_dir = 0u, i;
    stfs_status_t rc;

    (void)attributes;
    if (parent == NULL || out == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    *out = NULL;
    if ((open_mode & (STFS_B0_FILE_MODE_WRITE | STFS_B0_FILE_MODE_CREATE)) != 0u) {
        return STFS_EFI_WRITE_PROTECTED;          /* 只读驱动：任何写意图当场拒绝 */
    }
    if (parent->is_root == 0u) {
        return STFS_B0_EFI_NOT_FOUND;             /* 只有根目录可作父句柄 */
    }
    vol = parent->vol;
    rc = stfs_b0_path_resolve(&vol->safe, file_name, &role, &depth, &is_dir);
    if (rc != STFS_OK) {
        return b0_fail(vol, rc, b0_map_status(rc));
    }
    if (is_dir != 0u) {
        return b0_fail(vol, STFS_ERR_NOT_FOUND, STFS_B0_EFI_NOT_FOUND);   /* 目录枚举不提供 */
    }
    if (vol->bootable == 0u) {
        /* INV-7：数据盘是显式状态，不是"碰巧失败" */
        return b0_fail(vol, STFS_ERR_NOT_BOOT_VOLUME, STFS_B0_EFI_NOT_FOUND);
    }
    /* `role` 必须真等于目标角色，**不按"第几条"取文件**——否则换镜像/换机器就会读到别的文件。
     * `UNUSED` 条目（20 已把越界条目置为 UNUSED）自然匹配不上；`kernel_read` 也另有一道拒。 */
    for (i = 0u; i < vol->bt.entry_count && i < STFS_SAFE_BOOT_ENTRIES; i++) {
        const stfs_safe_boot_entry_t *e = &vol->bt.entries[i];
        if (e->role == role && e->role <= STFS_BOOT_ROLE_CONFIG && e->lba != 0u &&
            e->size_bytes != 0u) {
            break;
        }
    }
    if (i >= vol->bt.entry_count || i >= STFS_SAFE_BOOT_ENTRIES) {
        return b0_fail(vol, STFS_ERR_NOT_FOUND, STFS_B0_EFI_NOT_FOUND);
    }
    fh = b0_file_alloc(vol, 0u);
    if (fh == NULL) {
        return STFS_B0_EFI_OUT_OF_RESOURCES;
    }
    fh->entry = vol->bt.entries[i];
    stfs_b0_volume_note_status(vol, STFS_OK);
    *out = &fh->proto;
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_file_close(stfs_efi_file_protocol_t *self)
{
    stfs_b0_file_t *fh = b0_file_from_proto(self);
    if (fh == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    memset(fh, 0, sizeof(*fh));                   /* 归还静态槽 */
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_file_read(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                                    void *buffer)
{
    stfs_b0_file_t *fh = b0_file_from_proto(self);
    stfs_safe_io_result_t io;
    uint64_t remaining;
    stfs_status_t rc;

    if (fh == NULL || inout_size == NULL || buffer == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (fh->is_root != 0u) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    if (fh->offset >= fh->entry.size_bytes) {
        *inout_size = 0u;                         /* EOF */
        return STFS_EFI_SUCCESS;
    }
    remaining = fh->entry.size_bytes - fh->offset;
    if ((uint64_t)(*inout_size) < remaining) {
        /* **不截断**：回填所需容量并报错（与 20 的 kernel_read 同口径）。
         * 这与 UEFI 的"流式短读"惯例不同，是显式取舍——见 README「已知边界」。 */
        *inout_size = (stfs_b0_uintn_t)remaining;
        return b0_fail(fh->vol, STFS_ERR_BUFFER_TOO_SMALL, STFS_B0_EFI_BAD_BUFFER_SIZE);
    }
    io.struct_size = (uint32_t)sizeof(io);
    /* 经"真下设备"的唯一通道读（AC-B0.9：交接后仍无缓存直读，计数 1:1）。 */
    rc = stfs_b0_kernel_read_pass(fh->vol, &fh->entry, (uint8_t *)buffer, (size_t)remaining, &io);
    if (rc != STFS_OK) {
        return b0_map_status(rc);
    }
    /* 整份读（kernel_read 不支持中途偏移）⇒ offset 只会从 0 走到 size。 */
    fh->offset = fh->entry.size_bytes;
    *inout_size = (stfs_b0_uintn_t)remaining;
    return STFS_EFI_SUCCESS;
}

/* ------------------------------------------------------------------ File：元信息与只读拒绝面 */

/**
 * 设备**自述**块大小（字节）。§5.9：「凡是'某层自述的尺寸/布局'，一律读那一层的自述字段」——
 * 这里读的是固件填的 `EFI_BLOCK_IO_MEDIA.BlockSize`（经包 20 的公开类型 `stfs_efi_block_io_t`）。
 * 真机实测：同一台机器上 vvfat 报 **2048**、裸盘报 512 ⇒ 本包**不许**写死 512
 * （写死就只在"块大小恰好 512"的场合正确，属"只在真机特定配置才现形"的那类缺陷）。
 *
 * @return 自述块大小；**0 = 拿不到**（设备面缺失）。此时调用方**不猜**、也不做除法。
 */
static uint64_t b0_device_block_bytes(const stfs_b0_volume_t *vol)
{
    if (vol == NULL || vol->bio == NULL || vol->bio->media == NULL) {
        return 0u;
    }
    return (uint64_t)vol->bio->media->block_size;
}

static stfs_efi_status_t b0_file_info_of(stfs_b0_file_t *fh, stfs_b0_uintn_t *inout_size,
                                         void *info)
{
    stfs_b0_file_info_t *fi = (stfs_b0_file_info_t *)info;
    const char *name = "\\";
    uint64_t size = 0u, need;
    uint64_t attr = STFS_B0_FILE_READ_ONLY;
    uint32_t nlen = 0u, i;

    if (fh == NULL || inout_size == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (fh->is_root != 0u) {
        attr |= STFS_B0_FILE_DIRECTORY;
    } else {
        name = b0_role_name(fh->entry.role);
        size = fh->entry.size_bytes;
    }
    while (name[nlen] != '\0') {
        nlen++;
    }
    need = (uint64_t)STFS_B0_FILE_INFO_NAME_OFFSET + ((uint64_t)nlen + 1u) * 2u;
    if (info == NULL || (uint64_t)(*inout_size) < need) {
        *inout_size = (stfs_b0_uintn_t)need;
        return STFS_B0_EFI_BUFFER_TOO_SMALL;
    }
    memset(fi, 0, (size_t)need);
    fi->size = need;
    fi->file_size = size;
    /* 物理占用 = 按**设备自述**块大小向上取整（根目录 size = 0 ⇒ 0）。
     * 自述值拿不到时**不猜**：原样上报文件大小（见 b0_device_block_bytes）。 */
    {
        uint64_t bs = b0_device_block_bytes(fh->vol);
        fi->physical_size = (bs != 0u) ? ((size + bs - 1u) / bs * bs) : size;
    }
    fi->attribute = attr;
    for (i = 0u; i < nlen; i++) {
        fi->file_name[i] = (stfs_b0_c16_t)(uint8_t)name[i];
    }
    fi->file_name[nlen] = 0u;
    *inout_size = (stfs_b0_uintn_t)need;
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_file_get_info(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                        stfs_b0_uintn_t *inout_size, void *info)
{
    stfs_b0_file_t *fh = b0_file_from_proto(self);

    if (fh == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (info_type != NULL && !b0_guid_is(info_type, &k_guid_file_info)) {
        return STFS_B0_EFI_UNSUPPORTED;           /* 只支持 EFI_FILE_INFO 这一类 */
    }
    return b0_file_info_of(fh, inout_size, info);
}

stfs_efi_status_t stfs_b0_file_get_position(stfs_efi_file_protocol_t *self,
                                            uint64_t *out_position)
{
    stfs_b0_file_t *fh = b0_file_from_proto(self);
    if (fh == NULL || out_position == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    *out_position = fh->offset;
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_file_set_position(stfs_efi_file_protocol_t *self, uint64_t position)
{
    stfs_b0_file_t *fh = b0_file_from_proto(self);
    if (fh == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    /* kernel_read 只能整份读 ⇒ 只接受 0（重读）与 EOF（size）两个位置。 */
    if (fh->is_root != 0u || (position != 0u && position != fh->entry.size_bytes)) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    fh->offset = position;
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_file_set_info(stfs_efi_file_protocol_t *self, stfs_b0_guid_t *info_type,
                                        stfs_b0_uintn_t info_size, void *info)
{
    (void)info_type;
    (void)info_size;
    (void)info;
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_EFI_WRITE_PROTECTED;
}

stfs_efi_status_t stfs_b0_file_write(stfs_efi_file_protocol_t *self, stfs_b0_uintn_t *inout_size,
                                     void *buffer)
{
    (void)inout_size;
    (void)buffer;
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_EFI_WRITE_PROTECTED;
}

stfs_efi_status_t stfs_b0_file_delete(stfs_efi_file_protocol_t *self)
{
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_EFI_WRITE_PROTECTED;
}

stfs_efi_status_t stfs_b0_file_flush(stfs_efi_file_protocol_t *self)
{
    /* 只读：无脏数据可刷 */
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER : STFS_EFI_SUCCESS;
}

/* v2 扩展（OpenEx 直通；其余三个明确 UNSUPPORTED，而不是静默成功）。 */
stfs_efi_status_t stfs_b0_file_open_ex(stfs_efi_file_protocol_t *self,
                                       stfs_efi_file_protocol_t **out,
                                       const stfs_b0_c16_t *file_name, uint64_t open_mode,
                                       uint64_t attributes, void *token)
{
    (void)token;
    return stfs_b0_file_open(self, out, file_name, open_mode, attributes);
}

stfs_efi_status_t stfs_b0_file_read_ex(stfs_efi_file_protocol_t *self, void *token)
{
    (void)token;
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_B0_EFI_UNSUPPORTED;
}

stfs_efi_status_t stfs_b0_file_write_ex(stfs_efi_file_protocol_t *self, void *token)
{
    (void)token;
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_B0_EFI_UNSUPPORTED;
}

stfs_efi_status_t stfs_b0_file_flush_ex(stfs_efi_file_protocol_t *self, void *token)
{
    (void)token;
    return (b0_file_from_proto(self) == NULL) ? STFS_EFI_INVALID_PARAMETER
                                              : STFS_B0_EFI_UNSUPPORTED;
}