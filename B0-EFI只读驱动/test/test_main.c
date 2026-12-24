/*
 * test_main.c — B0 宿主单测（不碰设备、不碰固件）
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`。
 *
 * 这一层能验什么、不能验什么，写清楚（避免"把宿主单测当成固件验收"）：
 *
 *   能验（本文件）：
 *     · 路径解析与**深度判据**（经包 20 的 `stfs_sp_check_depth`，不是自己数到 16）；
 *     · `role` 语义（UNUSED/缺席条目不可读；不按索引取文件）；
 *     · **不截断**（缓冲不足 → BAD_BUFFER_SIZE，且回填所需容量）；
 *     · 只读拒绝面（Write/SetInfo/Delete → WRITE_PROTECTED）；
 *     · 阶段一状态机（总账 → 引导表 → 内核条目）与 INV-7 的 NOT_BOOT_VOLUME；
 *     · 降级字段 `from_secondary` 是否如实进入厂商协议的可观测字段；
 *     · UEFI 状态码/结构布局的字面量（取自规范，不是从本仓结构体推出来的）。
 *
 *   不能验（必须靠 `test/qemu_ovmf.py` 的真固件）：
 *     · `EFI_BLOCK_IO` 包装（`stfs_sp_uefi_attach`）与真设备扇区读；
 *     · 固件 `LoadImage`/`StartImage`/`ConnectController` 的装载与连接路径；
 *     · 真镜像上的"主总账 → 引导表 → 内核文件"全链与降级链。
 *
 * 假 vtable 是**测试侧替身**：这里注入的判据只替代"设备"，不替代包 20 的规则
 * （深度判据仍调 20 的真实函数）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_efi.h"
#include "stfs_efi_internal.h"   /* 驱动内部 helper：path_resolve / boot_stage_one / volume_* */

#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* AC-B0.12 的验收入口（实现在 `test/test_ac12.c`，道具 = 70 的真 defrag）。 */
int stfs_b0_ac12_run(void);

static int g_pass;
static int g_fail;

static void check(int cond, const char *label)
{
    if (cond) {
        g_pass++;
        printf("  [ OK ] %s\n", label);
    } else {
        g_fail++;
        printf("  [FAIL] %s\n", label);
    }
}

static void check_eq_i64(long long got, long long want, const char *label)
{
    if (got == want) {
        g_pass++;
        printf("  [ OK ] %s\n", label);
    } else {
        g_fail++;
        printf("  [FAIL] %s（得到 %lld，期望 %lld）\n", label, got, want);
    }
}

/* ------------------------------------------------------------------ 假 vtable */

static stfs_safe_ledger_result_t g_led;
static stfs_safe_boot_table_result_t g_bt;
static uint8_t g_kernel[2048];
static uint32_t g_kernel_len;
static stfs_status_t g_led_rc;
static stfs_status_t g_bt_rc;
static stfs_status_t g_kernel_rc;
static uint32_t g_kernel_calls;

static stfs_status_t fake_ledger_parse(const stfs_safe_context_t *ctx,
                                       stfs_safe_ledger_result_t *out)
{
    (void)ctx;
    if (g_led_rc != STFS_OK) {
        return g_led_rc;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out = g_led;
    return STFS_OK;
}

static stfs_status_t fake_boot_table_parse(const stfs_safe_context_t *ctx,
                                           stfs_safe_boot_table_result_t *out)
{
    (void)ctx;
    if (g_bt_rc != STFS_OK) {
        return g_bt_rc;
    }
    if (out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    *out = g_bt;
    return STFS_OK;
}

static stfs_status_t fake_kernel_read(const stfs_safe_context_t *ctx,
                                      const stfs_safe_boot_entry_t *entry, uint8_t *buf,
                                      size_t buf_len, stfs_safe_io_result_t *out)
{
    (void)ctx;
    g_kernel_calls++;
    if (g_kernel_rc != STFS_OK) {
        return g_kernel_rc;
    }
    if (entry == NULL || buf == NULL || out == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (buf_len < (size_t)entry->size_bytes) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(buf, g_kernel, (size_t)entry->size_bytes);
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->sectors_done = (uint32_t)((entry->size_bytes + 511u) / 512u);
    return STFS_OK;
}

/* ------------------------------------------------------------------ 装配 */

static stfs_b0_volume_t g_vol;

/* 假设备**自述**面：物理块大小（UEFI 的 `EFI_BLOCK_IO_MEDIA.BlockSize`，20 的公开类型）。
 * 它存在的意义是让"PhysicalSize 取自设备自述"这件事**可被证明**：
 * 改这个值，GetInfo 的 PhysicalSize 必须跟着变 —— 驱动若写死 512，那条断言立刻红。 */
static stfs_efi_block_io_media_t g_fake_media;
static stfs_efi_block_io_t g_fake_bio;
#define FAKE_DEV_BLOCK 512u

/**
 * 装配一个"假设备 + 真规则"的卷。
 * @param entry_count     引导表条目数（0 ⇒ 数据盘场景，INV-7）
 * @param from_secondary  总账上报的降级标志
 * @param crc_wrong       1 ⇒ 引导表记的 CRC 与载荷不符（负对照）
 */
static void setup(uint32_t entry_count, uint32_t from_secondary, uint32_t crc_wrong)
{
    uint32_t i;

    memset(&g_vol, 0, sizeof(g_vol));
    memset(&g_led, 0, sizeof(g_led));
    memset(&g_bt, 0, sizeof(g_bt));
    g_led_rc = STFS_OK;
    g_bt_rc = STFS_OK;
    g_kernel_rc = STFS_OK;
    g_kernel_calls = 0u;

    g_kernel_len = 1536u;
    for (i = 0u; i < g_kernel_len; i++) {
        g_kernel[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);
    }

    g_led.struct_size = (uint32_t)sizeof(g_led);
    g_led.version = 1u;
    g_led.cluster_size = 4096u;
    g_led.boot_entry_count = entry_count;
    g_led.root_log_cluster = 5u;
    g_led.from_secondary = from_secondary;
    g_led.secondary_lba = 131072u;
    g_led.boot_table_lba = 66048u;
    g_led.boot_table_backup_lba = 132608u;

    g_bt.struct_size = (uint32_t)sizeof(g_bt);
    g_bt.entry_count = entry_count;
    g_bt.from_secondary = from_secondary;
    for (i = 0u; i < 4u; i++) {
        if (i < entry_count) {
            g_bt.entries[i].lba = 70000u + (uint64_t)i * 4096u;
            g_bt.entries[i].size_bytes = (uint64_t)g_kernel_len;
            g_bt.entries[i].crc32c = stfs_sp_crc32c(g_kernel, (size_t)g_kernel_len);
            g_bt.entries[i].role = (i == 0u) ? STFS_BOOT_ROLE_KERNEL : STFS_BOOT_ROLE_UNUSED;
        } else {
            g_bt.entries[i].role = STFS_BOOT_ROLE_UNUSED;
        }
    }
    if (entry_count > 0u && crc_wrong != 0u) {
        g_bt.entries[0].crc32c ^= 0xFFFFFFFFu;
    }

    memset(&g_vol, 0, sizeof(g_vol));
    g_vol.sp.struct_size = (uint32_t)sizeof(g_vol.sp);
    g_vol.sp.ledger_parse = fake_ledger_parse;
    g_vol.sp.boot_table_parse = fake_boot_table_parse;
    g_vol.sp.kernel_read = fake_kernel_read;
    g_vol.safe.struct_size = (uint32_t)sizeof(g_vol.safe);
    g_vol.safe.cluster_size = 4096u;
    g_vol.safe.io_timeout_ms = STFS_SAFEPATH_IO_TIMEOUT_MS;
    g_vol.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;
    g_vol.safe.device = 1u;
    g_vol.sfsp.revision = STFS_B0_SFSP_REVISION;
    g_vol.sfsp.open_volume = stfs_b0_sfsp_open_volume;
    g_vol.stage = (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;
    /* 设备自述块大小：默认 512（与真机裸盘一致）；用例可改它来验"取自自述值"。 */
    memset(&g_fake_media, 0, sizeof(g_fake_media));
    g_fake_media.block_size = FAKE_DEV_BLOCK;
    memset(&g_fake_bio, 0, sizeof(g_fake_bio));
    g_fake_bio.media = &g_fake_media;
    g_vol.bio = &g_fake_bio;
    g_vol.in_use = 1u;
}

static stfs_efi_status_t open_root(stfs_efi_file_protocol_t **root)
{
    return g_vol.sfsp.open_volume(&g_vol.sfsp, root);
}

/* ------------------------------------------------------------------ 用例 */

static void case_status_literals(void)
{
    printf("== UEFI 状态码与结构布局（字面量取自 UEFI 规范 2.9，独立于本仓定义）==\n");
    check_eq_i64((long long)STFS_B0_EFI_LOAD_ERROR, (long long)STFS_EFIERR(1), "EFI_LOAD_ERROR = 1");
    check_eq_i64((long long)STFS_B0_EFI_UNSUPPORTED, (long long)STFS_EFIERR(3), "EFI_UNSUPPORTED = 3");
    check_eq_i64((long long)STFS_B0_EFI_BAD_BUFFER_SIZE, (long long)STFS_EFIERR(4), "EFI_BAD_BUFFER_SIZE = 4");
    check_eq_i64((long long)STFS_B0_EFI_BUFFER_TOO_SMALL, (long long)STFS_EFIERR(5), "EFI_BUFFER_TOO_SMALL = 5");
    check_eq_i64((long long)STFS_B0_EFI_OUT_OF_RESOURCES, (long long)STFS_EFIERR(9), "EFI_OUT_OF_RESOURCES = 9");
    check_eq_i64((long long)STFS_B0_EFI_VOLUME_CORRUPTED, (long long)STFS_EFIERR(10), "EFI_VOLUME_CORRUPTED = 10");
    check_eq_i64((long long)STFS_B0_EFI_NOT_FOUND, (long long)STFS_EFIERR(14), "EFI_NOT_FOUND = 14");
    check_eq_i64((long long)STFS_B0_EFI_TIMEOUT, (long long)STFS_EFIERR(18), "EFI_TIMEOUT = 18");
    check_eq_i64((long long)STFS_B0_EFI_ALREADY_STARTED, (long long)STFS_EFIERR(20), "EFI_ALREADY_STARTED = 20");
    check_eq_i64((long long)STFS_B0_EFI_ABORTED, (long long)STFS_EFIERR(21), "EFI_ABORTED = 21");
    /* 规范里的 SIZE_OF_EFI_FILE_INFO = 80：用字面量与 offsetof 独立对照
     * （这正是包 20 media 那次事故的反面：断言必须取自外部规范，不能与本结构体同源）。 */
    check_eq_i64((long long)offsetof(stfs_b0_file_info_t, file_name), 80, "offsetof(EFI_FILE_INFO, FileName) = 80");
    check_eq_i64((long long)STFS_B0_FILE_INFO_NAME_OFFSET, 80, "STFS_B0_FILE_INFO_NAME_OFFSET = 80");
    check_eq_i64((long long)sizeof(stfs_b0_efi_time_t), 16, "sizeof(EFI_TIME) = 16");
    check_eq_i64((long long)STFS_B0_SFSP_REVISION, 0x00010000LL, "SFSP revision = 0x00010000");
}

static void case_path(void)
{
    stfs_safe_context_t ctx;
    uint32_t role = 0u, depth = 0u, is_dir = 0u;

    printf("== 路径解析与深度判据（判据来自包 20 的 stfs_sp_check_depth）==\n");
    memset(&ctx, 0, sizeof(ctx));
    ctx.struct_size = (uint32_t)sizeof(ctx);
    ctx.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\", &role, &depth, &is_dir), STFS_OK, "根路径 \"\\\" 可解析");
    check_eq_i64((long long)is_dir, 1, "根路径是目录");
    check_eq_i64((long long)depth, 0, "根路径层数 0");

    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\kernel", &role, &depth, &is_dir), STFS_OK, "\"\\kernel\" 可解析");
    check_eq_i64((long long)role, STFS_BOOT_ROLE_KERNEL, "\"\\kernel\" → role KERNEL");
    check_eq_i64((long long)depth, 1, "\"\\kernel\" 层数 1");
    check_eq_i64((long long)is_dir, 0, "\"\\kernel\" 是文件");

    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\KERNEL", &role, &depth, &is_dir), STFS_OK, "大小写不敏感");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"kernel", &role, &depth, &is_dir), STFS_OK, "相对路径");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\EFI\\StFS\\kernel", &role, &depth, &is_dir), STFS_OK, "\\EFI\\StFS\\kernel");
    check_eq_i64((long long)depth, 3, "\\EFI\\StFS\\kernel 层数 3");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\EFI\\kernel", &role, &depth, &is_dir), STFS_OK, "\\EFI\\kernel");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\kernel\\", &role, &depth, &is_dir), STFS_OK, "结尾分隔符可接受");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\initrd", &role, &depth, &is_dir), STFS_OK, "\"\\initrd\" 可解析");
    check_eq_i64((long long)role, STFS_BOOT_ROLE_INITRD, "\"\\initrd\" → role INITRD");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\config", &role, &depth, &is_dir), STFS_OK, "\"\\config\" 可解析");
    check_eq_i64((long long)role, STFS_BOOT_ROLE_CONFIG, "\"\\config\" → role CONFIG");

    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\EFI", &role, &depth, &is_dir), STFS_OK, "\"\\EFI\" 可解析为目录");
    check_eq_i64((long long)is_dir, 1, "\"\\EFI\" 是目录（批次一不提供枚举）");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\foo\\kernel", &role, &depth, &is_dir), STFS_ERR_NOT_FOUND, "未知中间目录 → NOT_FOUND");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\nope", &role, &depth, &is_dir), STFS_ERR_NOT_FOUND, "未知文件名 → NOT_FOUND");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"", &role, &depth, &is_dir), STFS_ERR_INVALID_ARG, "空路径 → INVALID_ARG");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\a\\\\b", &role, &depth, &is_dir), STFS_ERR_INVALID_ARG, "中间空段 → INVALID_ARG");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\..\\kernel", &role, &depth, &is_dir), STFS_ERR_INVALID_ARG, "\"..\" → INVALID_ARG");
    check_eq_i64(stfs_b0_path_resolve(&ctx, NULL, &role, &depth, &is_dir), STFS_ERR_INVALID_ARG, "空指针路径 → INVALID_ARG");

    /* 17 层目录 + 文件名 = 18 段 > 16 ⇒ 深度超限（AC-B0.7 的结构）。
     * 注意长度：必须是**超限**才判深度，而不是"名字不认识"。 */
    check_eq_i64(stfs_b0_path_resolve(&ctx,
                   u"\\d1\\d2\\d3\\d4\\d5\\d6\\d7\\d8\\d9\\d10\\d11\\d12\\d13\\d14\\d15\\d16\\d17\\kernel",
                   &role, &depth, &is_dir),
                 STFS_ERR_SAFEPATH_DEPTH_EXCEEDED, "17 层结构 → DEPTH_EXCEEDED");
    check_eq_i64((long long)depth, 18, "17 层结构数出 18 段");
    /* **牙齿**：判据取自 ctx.max_depth（20 的规则），不是我们自己写死 16。
     * 若把 16 硬编码进本包，这一条立刻红。 */
    ctx.max_depth = 3u;
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\a\\b\\c\\kernel", &role, &depth, &is_dir),
                 STFS_ERR_SAFEPATH_DEPTH_EXCEEDED, "max_depth=3 时 4 段即超限（判据来自 20）");
    check_eq_i64(stfs_b0_path_resolve(&ctx, u"\\a\\b\\kernel", &role, &depth, &is_dir),
                 STFS_ERR_NOT_FOUND, "max_depth=3 时 3 段不触发深度错误");
    ctx.max_depth = STFS_SAFEPATH_MAX_DEPTH;
}

static void case_mount_and_stage_one(void)
{
    stfs_b0_volume_info_t *in;
    uint64_t bytes = 0u;
    uint32_t crc = 0u, matches = 0u;

    printf("== 认卷 + 阶段一（总账 → 引导表 → 内核条目）==\n");
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷成功（总账魔数/版本经 20）");
    check_eq_i64((long long)g_vol.safe.cluster_size, 4096, "认卷后按盘上簇大小（4096）");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一走通");
    check_eq_i64((long long)g_vol.bootable, 1, "可引导卷：volume_bootable = 1");
    check_eq_i64((long long)stfs_b0_boot_stage(&g_vol), STFS_BOOT_STAGE_FIRMWARE, "阶段 = FIRMWARE");
    check_eq_i64((long long)g_vol.kernel_entry.lba, 70000, "内核条目 LBA 70000（按 role 取，不按索引）");
    check_eq_i64(stfs_b0_boot_load_kernel(&g_vol, g_kernel, sizeof(g_kernel), &bytes, &crc, &matches),
                 STFS_OK, "内核载荷读出且 CRC 与引导表一致");
    check_eq_i64((long long)bytes, (long long)g_kernel_len, "读到 1536 字节");
    check_eq_i64((long long)matches, 1, "crc_matches = 1");
    check_eq_i64((long long)crc, (long long)g_bt.entries[0].crc32c, "复算 CRC32C == 引导表字段");
    check_eq_i64((long long)g_kernel_calls, 1, "只读一次设备（无重复读）");

    /* 降级：`from_secondary` 必须如实进入可观测面 */
    setup(1u, 1u, 0u);
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "降级卷阶段一仍走通（主表损坏 → 副表）");
    stfs_b0_volume_info_fill(&g_vol);
    in = &g_vol.info;
    check_eq_i64((long long)in->from_secondary, 1, "厂商协议 from_secondary = 1（如实上报）");
    check_eq_i64((long long)in->volume_bootable, 1, "降级后仍可引导");
    check_eq_i64((long long)in->kernel_lba, 70000, "厂商协议带内核 LBA");
    check_eq_i64((long long)in->boot_entry_count, 1, "厂商协议带引导表条目数");
    check_eq_i64((long long)in->ledger_version, 1, "厂商协议带总账版本");
    check_eq_i64((long long)in->cluster_size, 4096, "厂商协议带簇大小");
    check_eq_i64((long long)in->secondary_lba, 131072, "厂商协议带副总账 LBA（20 上报值）");
    check_eq_i64((long long)in->boot_stage, STFS_BOOT_STAGE_FIRMWARE, "厂商协议带阶段");

    /* 数据盘：显式 NOT_BOOT_VOLUME（INV-7），不是"引导调用失败"的隐式约定 */
    setup(0u, 0u, 0u);
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_ERR_NOT_BOOT_VOLUME, "无引导表 ⇒ NOT_BOOT_VOLUME");
    check_eq_i64((long long)g_vol.bootable, 0, "数据盘 volume_bootable = 0");
    check_eq_i64((long long)stfs_b0_boot_stage(&g_vol), 255, "数据盘阶段 = 255（显式状态）");
    check_eq_i64(stfs_b0_boot_load_kernel(&g_vol, g_kernel, sizeof(g_kernel), &bytes, &crc, &matches),
                 STFS_ERR_NOT_BOOT_VOLUME, "数据盘不提供内核载荷");

    /* 引导表损坏 ⇒ 也是"不承担引导"（数据盘），不是把 CORRUPT 往上抛 */
    setup(1u, 0u, 0u);
    g_bt_rc = STFS_ERR_CORRUPT;
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_ERR_NOT_BOOT_VOLUME, "引导表 CORRUPT ⇒ NOT_BOOT_VOLUME");
    /* 但设备/超时类错误必须**如实上浮**，不能被伪装成"数据盘" */
    setup(1u, 0u, 0u);
    g_bt_rc = STFS_ERR_TIMEOUT;
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_ERR_TIMEOUT, "引导表读超时 ⇒ TIMEOUT 如实上浮");
    setup(1u, 0u, 0u);
    g_led_rc = STFS_ERR_INVALID_ARG;
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_ERR_INVALID_ARG, "总账读失败如实上浮");
    setup(1u, 0u, 0u);
    g_led.version = 0u;
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_ERR_CORRUPT, "总账版本为 0 ⇒ 不认这个卷");

    /* 载荷与引导表 CRC 不符（负对照的宿主版） */
    setup(1u, 0u, 1u);
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一先走通（表本身可解析）");
    check_eq_i64(stfs_b0_boot_load_kernel(&g_vol, g_kernel, sizeof(g_kernel), &bytes, &crc, &matches),
                 STFS_ERR_CORRUPT, "载荷 CRC 与引导表不符 ⇒ CORRUPT");
    check_eq_i64((long long)matches, 0, "crc_matches = 0");
}

static void case_sfsp(void)
{
    stfs_efi_file_protocol_t *root = NULL;
    stfs_efi_file_protocol_t *f = NULL;
    uint8_t buf[4096];
    uint8_t small[256];
    stfs_b0_uintn_t len;
    uint64_t pos = 0u;
    uint32_t crc;
    uint32_t i;

    printf("== SFSP：OpenVolume / Open / Read / GetInfo / 只读拒绝面 ==\n");
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一");

    check_eq_i64(open_root(&root), STFS_EFI_SUCCESS, "OpenVolume 成功");
    check(root != NULL, "根句柄非空");
    check_eq_i64((long long)root->revision, (long long)STFS_B0_FILE_REVISION, "文件协议 revision");

    /* 写意图当场拒绝（只读驱动） */
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_WRITE, 0u),
                 STFS_EFI_WRITE_PROTECTED, "写模式 Open → WRITE_PROTECTED");

    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u),
                 STFS_EFI_SUCCESS, "Open \\kernel 成功");
    check(f != NULL, "文件句柄非空");

    /* GetInfo：先问大小，再填 */
    len = 0u;
    check_eq_i64(f->get_info(f, NULL, &len, NULL), STFS_B0_EFI_BUFFER_TOO_SMALL, "GetInfo 空缓冲 → BUFFER_TOO_SMALL");
    check_eq_i64((long long)len, 80 + 7 * 2, "所需缓冲 = 80 + (6+1)*2");
    len = (stfs_b0_uintn_t)sizeof(buf);
    memset(buf, 0, sizeof(buf));
    check_eq_i64(f->get_info(f, NULL, &len, buf), STFS_EFI_SUCCESS, "GetInfo 填成功");
    check_eq_i64((long long)((stfs_b0_file_info_t *)buf)->file_size, (long long)g_kernel_len, "FileSize = 1536");
    check_eq_i64((long long)((stfs_b0_file_info_t *)buf)->physical_size, 1536, "PhysicalSize = 1536");
    check_eq_i64((long long)((stfs_b0_file_info_t *)buf)->attribute, 1, "Attribute = READ_ONLY");
    check_eq_i64((long long)((stfs_b0_file_info_t *)buf)->file_name[0], (long long)'k', "FileName 以 k 开头");
    check_eq_i64((long long)((stfs_b0_file_info_t *)buf)->size, (long long)len, "Info->Size = 返回长度");

    /* **不截断**：小缓冲必须报错并回填所需容量 */
    len = (stfs_b0_uintn_t)sizeof(small);
    check_eq_i64(f->read(f, &len, small), STFS_B0_EFI_BAD_BUFFER_SIZE, "缓冲不足 → BAD_BUFFER_SIZE（不截断）");
    check_eq_i64((long long)len, (long long)g_kernel_len, "缓冲不足时回填所需容量 1536");

    /* 整份读 + 独立复算 CRC */
    len = (stfs_b0_uintn_t)sizeof(buf);
    memset(buf, 0, sizeof(buf));
    check_eq_i64(f->read(f, &len, buf), STFS_EFI_SUCCESS, "Read 成功");
    check_eq_i64((long long)len, (long long)g_kernel_len, "读到 1536 字节");
    crc = stfs_sp_crc32c(buf, (size_t)len);
    check(crc == g_bt.entries[0].crc32c, "读到的字节 CRC32C == 引导表字段（AC-B0.2 的宿主版）");
    check(memcmp(buf, g_kernel, (size_t)g_kernel_len) == 0, "字节内容与夹具一致");

    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->read(f, &len, buf), STFS_EFI_SUCCESS, "EOF 再读仍成功");
    check_eq_i64((long long)len, 0, "EOF 读到 0 字节");

    check_eq_i64(f->get_position(f, &pos), STFS_EFI_SUCCESS, "GetPosition 成功");
    check_eq_i64((long long)pos, (long long)g_kernel_len, "位置在 EOF");
    check_eq_i64(f->set_position(f, 0u), STFS_EFI_SUCCESS, "SetPosition(0) 成功");
    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->read(f, &len, buf), STFS_EFI_SUCCESS, "回到 0 后可重读");
    check_eq_i64(f->set_position(f, 3u), STFS_B0_EFI_UNSUPPORTED, "中途位置 → UNSUPPORTED（kernel_read 不支持分段）");

    check_eq_i64(f->write(f, &len, buf), STFS_EFI_WRITE_PROTECTED, "Write → WRITE_PROTECTED");
    check_eq_i64(f->set_info(f, NULL, 0u, NULL), STFS_EFI_WRITE_PROTECTED, "SetInfo → WRITE_PROTECTED");
    check_eq_i64(f->delete_file(f), STFS_EFI_WRITE_PROTECTED, "Delete → WRITE_PROTECTED");
    check_eq_i64(f->flush(f), STFS_EFI_SUCCESS, "Flush → SUCCESS（只读无脏数据）");
    check_eq_i64(f->read_ex(f, NULL), STFS_B0_EFI_UNSUPPORTED, "ReadEx(v2) → UNSUPPORTED（明确不支持）");
    check_eq_i64(f->flush_ex(f, NULL), STFS_B0_EFI_UNSUPPORTED, "FlushEx(v2) → UNSUPPORTED");

    /* 先取出函数指针：Close 之后句柄已归还，不许再经它调用（那会是空指针调用）。 */
    {
        stfs_efi_status_t (*close_fn)(stfs_efi_file_protocol_t *) = f->close;
        check_eq_i64(close_fn(f), STFS_EFI_SUCCESS, "Close 成功");
        check_eq_i64(close_fn(f), STFS_EFI_INVALID_PARAMETER, "重复 Close → INVALID_PARAMETER（句柄已归还）");
    }

    /* 目录与未知名字 */
    check_eq_i64(root->open(root, &f, u"\\", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND, "打开根目录本身 → NOT_FOUND");
    check_eq_i64(root->open(root, &f, u"\\EFI", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND, "目录 → NOT_FOUND（批次一无枚举）");
    check_eq_i64(root->open(root, &f, u"\\initrd", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND, "缺席角色 initrd → NOT_FOUND");
    check_eq_i64(root->open(root, &f, u"\\foo\\kernel", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND, "未知目录 → NOT_FOUND");
    check_eq_i64(root->open(root, &f, u"\\EFI\\StFS\\kernel", STFS_B0_FILE_MODE_READ, 0u), STFS_EFI_SUCCESS, "\\EFI\\StFS\\kernel 可打开");
    check_eq_i64(f->close(f), STFS_EFI_SUCCESS, "关闭之");

    /* 深度：从协议面看（AC-B0.7）—— UEFI 无对应码，故同时看厂商协议 last_status */
    g_vol.safe.max_depth = 4u;
    check_eq_i64(root->open(root, &f, u"\\a\\b\\c\\d\\kernel", STFS_B0_FILE_MODE_READ, 0u),
                 STFS_EFI_INVALID_PARAMETER, "深度超限的 Open → INVALID_PARAMETER");
    check_eq_i64((long long)g_vol.info.last_status, STFS_ERR_SAFEPATH_DEPTH_EXCEEDED,
                 "厂商协议 last_status = SAFEPATH_DEPTH_EXCEEDED(-132)");
    g_vol.safe.max_depth = STFS_SAFEPATH_MAX_DEPTH;

    /* 只读卷的 UNUSED 条目在上限之外时也不可读：把条目数改小再试 */
    g_vol.bt.entry_count = 0u;
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND,
                 "entry_count=0 时内核条目不可读");
    g_vol.bt.entry_count = 1u;

    /* 句柄池：零分配 ⇒ 用尽必须明确报错，而不是"悄悄复用" */
    for (i = 0u; i < 7u; i++) {
        check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u),
                     STFS_EFI_SUCCESS, "打开内核（句柄池占用中）");
    }
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u),
                 STFS_B0_EFI_OUT_OF_RESOURCES, "句柄池用尽 → OUT_OF_RESOURCES");
    /* 释放后**不再经旧句柄调用**（旧句柄的槽已被清零，经它调用就是空指针调用）；
     * 改为从协议入口重新取根，证明"归还"是可观测的。 */
    stfs_b0_volume_release_files(&g_vol);
    check_eq_i64(open_root(&root), STFS_EFI_SUCCESS, "释放后重新 OpenVolume 仍成功");
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u), STFS_EFI_SUCCESS,
                 "释放后仍可打开内核");
    check_eq_i64(f->close(f), STFS_EFI_SUCCESS, "关闭之");
}

/* AC-B0.8 / AC-B0.9 / AC-B0.10：阶段交接的三条判据（实现在 `stfs_efi_boot.c` 一处）。 */
static void case_handover(void)
{
    stfs_boot_handover_options_t o;
    stfs_boot_handover_result_t r;
    uint8_t buf[2048];
    uint64_t bytes = 0u;
    uint32_t crc = 0u, matches = 0u;

    printf("== 阶段交接：只推进 / 无缓存直读 / 世代只涨一次（AC-B0.8 / .9 / .10）==\n");
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一");
    check_eq_i64((long long)g_vol.volume_gen, 0, "交接前卷级世代 = 0（尚未交接）");
    check_eq_i64((long long)g_vol.authority, (long long)STFS_AUTHORITY_LOCAL,
                 "交接前权威方 = LOCAL（阶段一源侧即权威）");

    /* —— 入参：结构尺寸（调用形态的 ABI）—— */
    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.struct_size = (uint32_t)sizeof(o) - 1u;
    o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
    o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_STRUCT_SIZE_INVALID,
                 "struct_size 不符 ⇒ STRUCT_SIZE_INVALID");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_FIRMWARE, "拒收不改阶段");

    /* —— AC-B0.9 的落地形态（缺口③裁定）：作废位**必填**，缺了就是拒收 —— */
    o.struct_size = (uint32_t)sizeof(o);
    o.flags = 0u;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_INVALID_ARG,
                 "缺 INVALIDATE_EFI_CACHE ⇒ 拒收（它不是可选位）");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_FIRMWARE, "拒收不改阶段（2）");
    check_eq_i64((long long)g_vol.volume_gen, 0, "拒收不涨世代");
    check_eq_i64((long long)r.previous, (long long)STFS_BOOT_STAGE_FIRMWARE, "拒收时 previous 如实");
    check_eq_i64((long long)r.current, (long long)STFS_BOOT_STAGE_FIRMWARE,
                 "拒收时 current 如实（没动过）");

    /* —— AC-B0.8：值域（255 不是阶段，是"本卷不承担引导"的显式状态）—— */
    o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
    o.target = (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_INVALID_ARG,
                 "target = 255（不是阶段）⇒ 拒收");
    o.target = 3u;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_INVALID_ARG,
                 "target = 3（越界）⇒ 拒收");

    /* —— 正片：推进到阶段二（KERNEL_INIT）—— */
    o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK, "推进到 KERNEL_INIT 成功");
    check_eq_i64((long long)r.previous, (long long)STFS_BOOT_STAGE_FIRMWARE, "previous = 0");
    check_eq_i64((long long)r.current, (long long)STFS_BOOT_STAGE_KERNEL_INIT, "current = 1");
    check_eq_i64((long long)r.volume_gen, 1, "交接结果发布卷级世代 = 1（0 为非法值）");
    check_eq_i64((long long)r.authority, (long long)STFS_AUTHORITY_HANDOVER_PENDING,
                 "权威方 = HANDOVER_PENDING(3)（窗口内仍为源侧）");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_KERNEL_INIT, "卷状态已推进");
    check_eq_i64((long long)g_vol.volume_gen, 1, "卷级世代 = 1");
    check_eq_i64((long long)g_vol.info.boot_stage, (long long)STFS_BOOT_STAGE_KERNEL_INIT,
                 "发布面 boot_stage 同步为 1（活值，不是安装时快照）");
    check_eq_i64((long long)g_vol.info.volume_gen, 1, "发布面 volume_gen 同步为 1");
    check_eq_i64((long long)g_vol.info.authority, (long long)STFS_AUTHORITY_HANDOVER_PENDING,
                 "发布面 authority 同步为 3");
    check(g_vol.info.boot_handover == stfs_b0_info_boot_handover,
          "发布面带交接入口（固件只能经协议调用；见 uefi_app.c）");

    /* —— AC-B0.10：幂等（重复同目标）**不涨**世代 —— */
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK, "重复同目标 ⇒ 幂等成功");
    check_eq_i64((long long)g_vol.volume_gen, 1, "幂等不涨世代（世代只涨一次）");
    check_eq_i64((long long)r.previous, (long long)STFS_BOOT_STAGE_KERNEL_INIT, "幂等 previous = 1");
    check_eq_i64((long long)r.current, (long long)STFS_BOOT_STAGE_KERNEL_INIT, "幂等 current = 1");
    check_eq_i64((long long)r.volume_gen, 1, "幂等结果里的世代仍是 1");

    /* —— AC-B0.8：回退请求被拒，且状态一字不动 —— */
    o.target = (uint32_t)STFS_BOOT_STAGE_FIRMWARE;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_INVALID_ARG,
                 "回退到 FIRMWARE 被拒绝（只允许推进）");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_KERNEL_INIT, "回退不动阶段");
    check_eq_i64((long long)g_vol.volume_gen, 1, "回退不涨世代");
    check_eq_i64((long long)r.previous, (long long)STFS_BOOT_STAGE_KERNEL_INIT,
                 "回退被拒时 previous 如实 = 1");
    check_eq_i64((long long)r.current, (long long)STFS_BOOT_STAGE_KERNEL_INIT,
                 "回退被拒时 current 如实 = 1（没退回去）");

    /* —— 再推进一次：世代 +1，权威方交还给 LOCAL —— */
    o.target = (uint32_t)STFS_BOOT_STAGE_ADVANCED_DRIVER;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK, "推进到 ADVANCED_DRIVER 成功");
    check_eq_i64((long long)g_vol.volume_gen, 2, "第二次成功推进 ⇒ 世代 = 2（每次推进 +1）");
    check_eq_i64((long long)r.authority, (long long)STFS_AUTHORITY_LOCAL,
                 "阶段三：权威方交给用户态高级驱动（LOCAL）");

    /* —— AC-B0.9：交接后**无缓存直读**（行为面 + 与设备侧计数互校）—— */
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷（重装）");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一（重装）");
    check_eq_i64((long long)g_vol.kernel_reads, 0, "未读之前「真下设备」计数 = 0");
    check_eq_i64(stfs_b0_boot_load_kernel(&g_vol, buf, sizeof(buf), &bytes, &crc, &matches),
                 STFS_OK, "第一次读内核");
    check_eq_i64((long long)g_vol.kernel_reads, 1, "读一次 ⇒ 计数 1（读次数与设备调用 1:1）");
    check_eq_i64((long long)g_kernel_calls, 1, "假设备侧收到的调用次数也是 1（计数不是自指）");
    o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK, "交接进入阶段二");
    check_eq_i64((long long)g_vol.kernel_reads, 1, "交接本身**不下设备读**（不改计数）");
    /* **有牙**：改夹具**背板**的字节，再读必须看到新值。带缓存的实现会返回旧字节
     * ⇒ 两个面都会红：`buf[0]` 的值，以及 CRC 判定（旧字节才过得了校验）。 */
    g_kernel[0] = (uint8_t)(g_kernel[0] ^ 0xFFu);
    memset(buf, 0, sizeof(buf));
    check_eq_i64(stfs_b0_boot_load_kernel(&g_vol, buf, sizeof(buf), &bytes, &crc, &matches),
                 STFS_ERR_CORRUPT, "改背板后 CRC 不再匹配（读到的是**当前**盘上字节）");
    check_eq_i64((long long)buf[0], (long long)g_kernel[0],
                 "交接后读到的首字节 == 背板当前值（无缓存直读）");
    check_eq_i64((long long)g_vol.kernel_reads, 2, "第二次读 ⇒ 计数 2（每次读都真下设备）");
    check_eq_i64((long long)g_kernel_calls, (long long)g_vol.kernel_reads,
                 "驱动计数 == 假设备实收调用数（两个独立观察面一致）");
}

/* ==========================================================================
 * 2026-12-14：`stfs_boot_handover_options_t` 的 `struct_size` 闸门改**加性**
 *   （>= 下限；下限 = flags 末端 = 16 == sizeof）—— B0 侧 1 处。
 * 三段：① = 下限仍能过（真的推进）；② 下限−4 仍拒且阶段不动；
 *       ③ sizeof+8 + 尾部毒饵照收；改回 != sizeof ⇒ ③ 红。
 * ========================================================================== */
static void case_handover_opts_min(void)
{
    stfs_boot_handover_options_t o;
    union {
        stfs_boot_handover_options_t o;
        uint8_t raw[sizeof(stfs_boot_handover_options_t) + 8u];
    } uo;
    stfs_boot_handover_result_t r;
    const uint32_t min_b =
        (uint32_t)(offsetof(stfs_boot_handover_options_t, flags) +
                   sizeof(((stfs_boot_handover_options_t *)0)->flags));
    long long stage0;

    printf("== 2026-12-14 公共入参的加性尺寸下限（boot handover options）==\n");
    check_eq_i64((long long)min_b, (long long)sizeof(stfs_boot_handover_options_t),
                 "交接选项下限 == sizeof（16）");
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一");

    memset(&o, 0, sizeof(o));
    memset(&r, 0, sizeof(r));
    o.struct_size = (uint32_t)sizeof(o);
    o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
    o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK, "基线：本版 sizeof ⇒ 推进成功");
    stage0 = (long long)g_vol.stage;

    /* ① 旧写法（= 下限）⇒ 仍能过，且真的推进 */
    o.struct_size = min_b;
    o.target = (uint32_t)STFS_BOOT_STAGE_ADVANCED_DRIVER;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_OK,
                 "① = 下限 ⇒ 仍能过（推进到阶段三）");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_ADVANCED_DRIVER,
                 "① 真的推进了（不是被判死）");

    /* ② 截断（下限-4 = 12）+ 边界毒饵 ⇒ 仍拒，且阶段一个字节都不动。
     *    判别力：此时 target == 当前阶段（幂等档）⇒ 闸门被绕过会返回 OK。 */
    o.struct_size = min_b - 4u;
    *(uint32_t *)(void *)((uint8_t *)&o + (min_b - 4u)) = 0xDEADBEEFu;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &o, &r), STFS_ERR_STRUCT_SIZE_INVALID,
                 "② 截断（下限-4）⇒ 仍拒（STRUCT_SIZE_INVALID）");
    check_eq_i64((long long)g_vol.stage, stage0 + 1,
                 "② 阶段没动（闸门在被解释之前）");
    o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;

    /* ③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红） */
    memset(&uo, 0, sizeof(uo));
    uo.o.struct_size = (uint32_t)sizeof(stfs_boot_handover_options_t) + 8u;
    uo.o.target = (uint32_t)STFS_BOOT_STAGE_ADVANCED_DRIVER;   /* 幂等档：不推进也 OK */
    uo.o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
    *(uint32_t *)(void *)(uo.raw + sizeof(stfs_boot_handover_options_t)) = 0xDEADBEEFu;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &uo.o, &r), STFS_OK,
                 "③ 更长（sizeof+8）+ 尾部毒饵 ⇒ 照收（旧 != 口径会红）");
}

static void case_readonly_volume_and_handover(void)
{
    stfs_boot_handover_options_t opts;
    stfs_boot_handover_result_t res;
    stfs_efi_file_protocol_t *root = NULL;
    stfs_efi_file_protocol_t *f = NULL;

    printf("== 数据盘的协议面 + 阶段交接（AC-B0.11）==\n");
    setup(0u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_ERR_NOT_BOOT_VOLUME, "数据盘：NOT_BOOT_VOLUME");
    check_eq_i64(open_root(&root), STFS_EFI_SUCCESS, "数据盘也发布 SFSP（状态显式，见 INV-7）");
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u), STFS_B0_EFI_NOT_FOUND,
                 "数据盘 Open 一律 NOT_FOUND");
    check_eq_i64((long long)g_vol.info.last_status, STFS_ERR_NOT_BOOT_VOLUME, "last_status = NOT_BOOT_VOLUME(-62)");

    /* AC-B0.11：数据盘**不参与**引导 API —— 交接必须被**显式**拒收（NOT_BOOT_VOLUME），
     * 而不是"静默不动"（静默不动会让调用方以为阶段二已经接管）。 */
    memset(&opts, 0, sizeof(opts));
    memset(&res, 0, sizeof(res));
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
    opts.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &opts, &res), STFS_ERR_NOT_BOOT_VOLUME,
                 "数据盘交接 ⇒ NOT_BOOT_VOLUME(-62)（引导 API 不参与）");
    check_eq_i64((long long)g_vol.stage, (long long)STFS_BOOT_STAGE_NOT_BOOT_VOLUME,
                 "数据盘阶段仍为 255（不假装推进）");
    check_eq_i64((long long)g_vol.volume_gen, 0, "数据盘不涨世代");
    check_eq_i64((long long)res.current, (long long)STFS_BOOT_STAGE_NOT_BOOT_VOLUME,
                 "结果如实回报 current = 255");
    check_eq_i64((long long)res.previous, (long long)STFS_BOOT_STAGE_NOT_BOOT_VOLUME,
                 "结果如实回报 previous = 255");
    /* **有牙负对照**：同一段调用换到**可引导**卷上必须成功 —— 证明"数据盘被拒"
     * 来自卷状态，而不是交接接口恒返回 NOT_BOOT_VOLUME（那才是橡皮图章）。 */
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "负对照：可引导卷认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "负对照：可引导卷阶段一");
    check_eq_i64(stfs_b0_boot_handover(&g_vol, &opts, &res), STFS_OK,
                 "负对照：可引导卷上同一调用成功（证明拒收来自卷状态）");
    check_eq_i64((long long)res.current, (long long)STFS_BOOT_STAGE_KERNEL_INIT,
                 "负对照：换卷后确实推进到阶段二");

    check_eq_i64((long long)STFS_B0_ALLOW_KERNEL_FILE_MOVE, 0, "INV-6：内核文件不迁移（约定 = 0）");

    /* 生命周期：附着参数校验 + detach 清空 */
    check_eq_i64(stfs_b0_volume_attach(NULL, NULL, &g_vol), STFS_ERR_INVALID_ARG, "attach 空 bio → INVALID_ARG");
    check_eq_i64(stfs_b0_volume_detach(&g_vol), STFS_OK, "detach 成功");
    check_eq_i64((long long)g_vol.in_use, 0, "detach 后卷槽已清空");
}

/* GetInfo 的 PhysicalSize 必须**跟着设备自述块大小走**（§5.9「换算一律按设备自述」）。
 * 有牙判据：把自述值改成 2048，PhysicalSize 必须变成 2048 —— 驱动若写死 512 就会红；
 * 自述值缺失（0 / 设备面为空）时**不许猜**、也不许除零。 */
static void case_physical_size_follows_device(void)
{
    stfs_efi_file_protocol_t *root = NULL, *f = NULL;
    uint8_t buf[512];
    stfs_b0_uintn_t len;
    uint64_t phys;

    printf("== GetInfo 的 PhysicalSize 取自**设备自述**块大小（§5.9；不是写死的 512）==\n");
    setup(1u, 0u, 0u);
    check_eq_i64(stfs_b0_volume_mount(&g_vol), STFS_OK, "认卷");
    check_eq_i64(stfs_b0_boot_stage_one(&g_vol), STFS_OK, "阶段一");
    check_eq_i64(open_root(&root), STFS_EFI_SUCCESS, "OpenVolume 成功");
    check_eq_i64(root->open(root, &f, u"\\kernel", STFS_B0_FILE_MODE_READ, 0u),
                 STFS_EFI_SUCCESS, "Open \\kernel 成功");

    g_fake_media.block_size = 512u;
    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->get_info(f, NULL, &len, buf), STFS_EFI_SUCCESS, "自述 512 时 GetInfo 成功");
    phys = ((stfs_b0_file_info_t *)(void *)buf)->physical_size;
    check_eq_i64((long long)phys, 1536, "自述块 512 ⇒ PhysicalSize = 1536");

    g_fake_media.block_size = 2048u;
    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->get_info(f, NULL, &len, buf), STFS_EFI_SUCCESS, "自述 2048 时 GetInfo 成功");
    phys = ((stfs_b0_file_info_t *)(void *)buf)->physical_size;
    check_eq_i64((long long)phys, 2048, "自述块 2048 ⇒ PhysicalSize 跟着变 2048（写死 512 就会红）");

    g_fake_media.block_size = 0u;              /* 自述值缺失：不猜、不除零 */
    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->get_info(f, NULL, &len, buf), STFS_EFI_SUCCESS, "自述 0 时 GetInfo 成功");
    phys = ((stfs_b0_file_info_t *)(void *)buf)->physical_size;
    check_eq_i64((long long)phys, 1536, "自述值缺失 ⇒ 原样上报文件大小（不猜）");

    g_vol.bio = NULL;                          /* 设备面整个缺失：不许崩、不许猜 */
    len = (stfs_b0_uintn_t)sizeof(buf);
    check_eq_i64(f->get_info(f, NULL, &len, buf), STFS_EFI_SUCCESS, "bio 缺失时 GetInfo 成功");
    phys = ((stfs_b0_file_info_t *)(void *)buf)->physical_size;
    check_eq_i64((long long)phys, 1536, "bio 缺失 ⇒ 原样上报（零解引用风险）");

    check_eq_i64(f->close(f), STFS_EFI_SUCCESS, "关闭文件");
    g_fake_media.block_size = FAKE_DEV_BLOCK;  /* 复位，免得影响后续用例 */
}

int main(void)
{
    printf("=== B0 宿主单测（假设备 + 20 的真规则）===\n");
    case_status_literals();
    case_path();
    case_mount_and_stage_one();
    case_sfsp();
    case_physical_size_follows_device();
    case_handover();
    case_handover_opts_min();   /* 2026-12-14：公共入参的加性尺寸下限 */
    case_readonly_volume_and_handover();
    /* AC-B0.12 的验收器具在 `test/test_ac12.c`（用具 = 70 的真 defrag + 共享夹具卷参数）：
     * 单独成文件是为了让"整理前后 LBA 逐项比对"这件事一眼可查，且不与 SFSP 用例纠缠。 */
    if (stfs_b0_ac12_run() != 0) {
        g_fail++;
    }
    printf("\n==== B0 宿主单测：通过 %d 项，失败 %d 项 ====\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
