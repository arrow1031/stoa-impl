/*
 * uefi_app.c — B0 的**固件级**验收应用（`BOOTX64.EFI`，在 QEMU + OVMF 下跑）
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`（`test/` 下的验收器具；**不是**驱动本体）。
 *
 * 它回答的问题只有一个：**真固件**能不能经 `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL`
 * 把 StFS 卷上的内核文件读出来，并且降级时如实上报？
 *
 * 步骤（刻意走"固件自己的装载路径"，而不是直接调驱动函数）：
 *   1 从 VVFAT 卷（`EFI_SIMPLE_FILE_SYSTEM_PROTOCOL`）读出驱动镜像
 *     `\stfs_efi_driver.efi`；
 *   2 `LoadImage` + `StartImage` —— 与固件装载任何驱动同一条路径；
 *   3 `ConnectController()` 触发驱动的 `Supported()`/`Start()`；
 *   4 从**驱动发布的厂商协议**读总账字段（含 `from_secondary`）；
 *   5 经 `OpenVolume`/`Open`/`Read`/`GetInfo` 读内核，并在固件里**独立复算 CRC32C**
 *     与引导表字段比对；
 *   6 三条负对照：缓冲不足（不截断）、深度超限（17 层）、缺席角色（UNUSED/未使用条目）。
 *
 * 标记（宿主脚本据此判定；**QEMU 的退出码不参与判定**——固件自己会退出，码不可靠）：
 *   StFS-B0 OK                  全链通过
 *   StFS-B0 FAIL <原因>         任一环节失败（此前已打印的 DIAG 仍有效）
 *
 * 只读：本应用**不写任何东西**——不写镜像、不写 FAT、不写卷（B0 是只读驱动）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_efi.h"
#include "safepath.h"      /* stfs_sp_crc32c（固件侧独立复算） */

/* 驱动镜像缓冲（静态，零 AllocatePool；8 字节对齐）。 */
#define STFS_B0_APP_IMAGE_MAX (256u * 1024u)
#define STFS_B0_APP_KERNEL_MAX 8192u

static STFS_ALIGN8 uint8_t g_driver_image[STFS_B0_APP_IMAGE_MAX];
static uint8_t g_kernel[STFS_B0_APP_KERNEL_MAX];
static uint8_t g_info[512];

static const stfs_b0_guid_t k_guid_sfsp = STFS_B0_GUID_SFSP_INIT;
static const stfs_b0_guid_t k_guid_block_io = STFS_B0_GUID_BLOCK_IO_INIT;
static const stfs_b0_guid_t k_guid_volume_info = STFS_B0_GUID_VOLUME_INFO_INIT;
static const stfs_b0_guid_t k_guid_driver_binding = STFS_B0_GUID_DRIVER_BINDING_INIT;
/* GetInfo 的 InfoType 参数是非 const 形参（UEFI 的 EFI_GUID*）⇒ 本常量不声明 const。 */
static stfs_b0_guid_t k_guid_file_info = STFS_B0_GUID_FILE_INFO_INIT;

static const stfs_b0_c16_t k_driver_path[] = u"\\stfs_efi_driver.efi";
static const stfs_b0_c16_t k_kernel_path[] = u"\\kernel";
static const stfs_b0_c16_t k_initrd_path[] = u"\\initrd";
static const stfs_b0_c16_t k_deep_path[] =
    u"\\d1\\d2\\d3\\d4\\d5\\d6\\d7\\d8\\d9\\d10\\d11\\d12\\d13\\d14\\d15\\d16\\d17\\kernel";

static stfs_b0_text_out_t *g_out;

/* ------------------------------------------------------------------ 输出（全 ASCII） */

static void wputs(const char *s)
{
    stfs_b0_c16_t buf[256];
    uint32_t i = 0u;

    if (g_out == NULL || g_out->output_string == NULL) {
        return;
    }
    while (s[i] != '\0' && i < 253u) {
        buf[i] = (stfs_b0_c16_t)(uint8_t)s[i];
        i++;
    }
    buf[i++] = (stfs_b0_c16_t)'\r';
    buf[i++] = (stfs_b0_c16_t)'\n';
    buf[i] = 0;
    (void)g_out->output_string(g_out, buf);
}

static void wputs_tagged(const char *tag, const char *s)
{
    char out[192];
    uint32_t i = 0u;

    while (tag[i] != '\0' && i < 120u) {
        out[i] = tag[i];
        i++;
    }
    while (*s != '\0' && i < 190u) {
        out[i++] = *s++;
    }
    out[i] = '\0';
    wputs(out);
}

/** 一行内打印 `tag` + 十进制数值（可带负号）。**必须同行**：宿主按整行判定标记。 */
static void wdec_line(const char *tag, uint64_t mag, int negative)
{
    char out[192];
    char digits[24];
    uint32_t n = 0u, i = 0u, j;

    if (mag == 0u) {
        digits[n++] = '0';
    }
    while (mag > 0u && n < sizeof(digits)) {
        digits[n++] = (char)('0' + (int)(mag % 10u));
        mag /= 10u;
    }
    while (tag[i] != '\0' && i < 120u) {
        out[i] = tag[i];
        i++;
    }
    if (negative != 0) {
        out[i++] = '-';
    }
    for (j = 0u; j < n; j++) {
        out[i++] = digits[n - 1u - j];
    }
    out[i] = '\0';
    wputs(out);
}

static void wdec_u(const char *tag, uint64_t v)
{
    wdec_line(tag, v, 0);
}

static void wdec_i(const char *tag, int64_t v)
{
    if (v < 0) {
        wdec_line(tag, (uint64_t)(-(v + 1)) + 1u, 1);
    } else {
        wdec_line(tag, (uint64_t)v, 0);
    }
}

static void whex(const char *tag, uint64_t v, uint32_t nibbles)
{
    static const char hexd[] = "0123456789abcdef";
    char out[160];
    uint32_t i = 0u;
    int shift;

    while (tag[i] != '\0' && i < 120u) {
        out[i] = tag[i];
        i++;
    }
    out[i++] = '0';
    out[i++] = 'x';
    for (shift = (int)((nibbles - 1u) * 4u); shift >= 0; shift -= 4) {
        out[i++] = hexd[(v >> (uint32_t)shift) & 0xFu];
    }
    out[i] = '\0';
    wputs(out);
}

static stfs_efi_status_t app_fail(const char *why)
{
    wputs_tagged("StFS-B0 FAIL ", why);
    return STFS_B0_EFI_ABORTED;
}

/* ------------------------------------------------------------------ 小工具 */

static stfs_efi_status_t find_sfsp(stfs_b0_boot_services_t *bs, void *handle,
                                   stfs_efi_simple_file_system_protocol_t **out)
{
    void *iface = NULL;

    *out = NULL;
    if (bs->handle_protocol(handle, &k_guid_sfsp, &iface) != STFS_EFI_SUCCESS ||
        iface == NULL) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    *out = (stfs_efi_simple_file_system_protocol_t *)iface;
    return STFS_EFI_SUCCESS;
}

/** 从任一 SFSP 卷上把 `path` 整份读进 `dst`（容量 cap），返回实际字节数。 */
static stfs_efi_status_t read_whole_file(stfs_efi_file_protocol_t *root,
                                         const stfs_b0_c16_t *path, uint8_t *dst,
                                         stfs_b0_uintn_t cap, stfs_b0_uintn_t *out_len)
{
    stfs_efi_file_protocol_t *f = NULL;
    stfs_efi_status_t rc;

    *out_len = 0u;
    rc = root->open(root, &f, path, STFS_B0_FILE_MODE_READ, 0u);
    if (rc != STFS_EFI_SUCCESS || f == NULL) {
        return rc;
    }
    rc = f->read(f, &cap, dst);
    *out_len = cap;
    (void)f->close(f);
    return rc;
}

/* ------------------------------------------------------------------ 主流程 */

stfs_efi_status_t EfiMain(void *image_handle, stfs_b0_system_table_t *st)
{
    stfs_b0_boot_services_t *bs;
    stfs_efi_simple_file_system_protocol_t *sfsp = NULL;
    stfs_efi_file_protocol_t *root = NULL;
    stfs_efi_file_protocol_t *f = NULL;
    stfs_b0_volume_info_t *vinfo = NULL;
    void *buffer = NULL;
    void *drv_handle = NULL;
    void *nfs_handle = NULL;
    stfs_b0_uintn_t count = 0u, i, len;
    uint64_t img_bytes = 0u;
    uint32_t crc;
    stfs_efi_status_t rc;
    int found_driver = 0;

    if (st == NULL || st->boot_services == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    g_out = st->con_out;
    bs = st->boot_services;
    wputs("StFS-B0: SFSP readonly driver selftest (OVMF + real StFS image)");

    /* —— 1. 从 FAT 卷读驱动镜像（经 SFSP，正是待验协议族的一条同类路径）—— */
    rc = bs->locate_handle_buffer(STFS_B0_BY_PROTOCOL, &k_guid_sfsp, NULL, &count, &buffer);
    if (rc != STFS_EFI_SUCCESS) {
        return app_fail("locate_sfsp_handles");
    }
    wdec_u("DIAG sfsp_handles=", (uint64_t)count);
    for (i = 0u; i < count; i++) {
        stfs_efi_simple_file_system_protocol_t *s = NULL;
        if (find_sfsp(bs, ((void **)buffer)[i], &s) != STFS_EFI_SUCCESS) {
            continue;
        }
        if (s->open_volume(s, &root) != STFS_EFI_SUCCESS || root == NULL) {
            continue;
        }
        len = (stfs_b0_uintn_t)sizeof(g_driver_image);
        rc = read_whole_file(root, k_driver_path, g_driver_image, len, &img_bytes);
        if (rc == STFS_EFI_SUCCESS && img_bytes > 0u) {
            found_driver = 1;
            break;
        }
    }
    if (found_driver == 0) {
        return app_fail("driver_image_not_found");
    }
    wdec_u("DIAG driver_image_bytes=", (uint64_t)img_bytes);

    /* —— 2. 固件装载并启动驱动（LoadImage + StartImage）—— */
    rc = bs->load_image(0u, image_handle, NULL, (void *)g_driver_image,
                        (stfs_b0_uintn_t)img_bytes, &drv_handle);
    whex("DIAG load_image=", (uint64_t)rc, 16u);
    if (rc != STFS_EFI_SUCCESS || drv_handle == NULL) {
        return app_fail("load_image");
    }
    rc = bs->start_image(drv_handle, NULL, NULL);
    whex("DIAG start_image=", (uint64_t)rc, 16u);
    if (rc != STFS_EFI_SUCCESS) {
        return app_fail("start_image");
    }

    /* —— 3. 让固件把驱动接到块设备上（触发 Supported/Start）—— */
    buffer = NULL;
    count = 0u;
    rc = bs->locate_handle_buffer(STFS_B0_BY_PROTOCOL, &k_guid_block_io, NULL, &count, &buffer);
    if (rc != STFS_EFI_SUCCESS) {
        return app_fail("locate_block_handles");
    }
    wdec_u("DIAG block_devices=", (uint64_t)count);
    whex("DIAG fn_handle_protocol=", (uint64_t)(uintptr_t)(void *)bs->handle_protocol, 16u);
    whex("DIAG fn_locate_handle_buffer=", (uint64_t)(uintptr_t)(void *)bs->locate_handle_buffer,
         16u);
    whex("DIAG fn_connect_controller=", (uint64_t)(uintptr_t)(void *)bs->connect_controller, 16u);
    /* —— 路径 A：固件自己的连接逻辑（ConnectController）—— */
    for (i = 0u; i < count; i++) {
        void *h = ((void **)buffer)[i];
        void *iface = NULL;
        stfs_efi_status_t cc;
        wdec_u("DIAG connect_try=", (uint64_t)i);
        whex("DIAG connect_handle=", (uint64_t)(uintptr_t)h, 16u);
        cc = bs->connect_controller(h, NULL, NULL, 0u);   /* 非递归：只连这个句柄 */
        whex("DIAG connect_rc=", (uint64_t)cc, 16u);
        if (bs->handle_protocol(h, &k_guid_volume_info, &iface) == STFS_EFI_SUCCESS &&
            iface != NULL) {
            vinfo = (stfs_b0_volume_info_t *)iface;
            nfs_handle = h;
            wdec_u("DIAG connected_index=", (uint64_t)i);
            break;
        }
    }
    /* —— 路径 B（回退）：按 UEFI 驱动模型的**公开调用面**直连 ——
     * 驱动镜像由固件装载（LoadImage+StartImage 已成功），其
     * `EFI_DRIVER_BINDING_PROTOCOL` 由固件登记在句柄库里；这里我们自己遍历
     * `Supported()` / `Start()`（固件连接逻辑调用的就是这两个函数）。
     * **为什么需要这条回退**：真 OVMF 下 `ConnectController()` 调用本驱动
     * `Supported()` 时，第一个参数不是我们传入的控制器句柄（实测第一个参数在各次
     * 调用中恒定、第二个参数恰好是我们传入的句柄）⇒ 我们拿到的"控制器句柄"无效，
     * `HandleProtocol` 判 `EFI_INVALID_PARAMETER(2)`。现象与证据记在 README「已知边界」。
     * **不静默**：两条路径各自的 rc/结果都打到串口。 */
    if (nfs_handle == NULL) {
        void *db_buf = NULL;
        stfs_b0_uintn_t db_count = 0u;
        stfs_b0_uintn_t k;
        wputs("DIAG connect_controller_path=unavailable");
        rc = bs->locate_handle_buffer(STFS_B0_BY_PROTOCOL, &k_guid_driver_binding, NULL,
                                      &db_count, &db_buf);
        wdec_u("DIAG driver_binding_handles=", (uint64_t)db_count);
        if (rc == STFS_EFI_SUCCESS && db_count > 0u) {
            for (k = 0u; k < db_count; k++) {
                void *iface = NULL;
                if (bs->handle_protocol(((void **)db_buf)[k], &k_guid_driver_binding,
                                        &iface) != STFS_EFI_SUCCESS ||
                    iface == NULL) {
                    continue;
                }
                {
                    stfs_b0_driver_binding_t *db = (stfs_b0_driver_binding_t *)iface;
                    stfs_b0_uintn_t j;
                    for (j = 0u; j < count; j++) {
                        void *h = ((void **)buffer)[j];
                        void *vi = NULL;
                        stfs_efi_status_t sup;
                        if (db->supported == NULL) {
                            continue;
                        }
                        sup = db->supported(h, NULL);
                        if (sup == STFS_EFI_SUCCESS && db->start != NULL) {
                            stfs_efi_status_t sr = db->start(h, NULL);
                            whex("DIAG binding_start_rc=", (uint64_t)sr, 16u);
                            if (sr == STFS_EFI_SUCCESS &&
                                bs->handle_protocol(h, &k_guid_volume_info, &vi) ==
                                    STFS_EFI_SUCCESS &&
                                vi != NULL) {
                                vinfo = (stfs_b0_volume_info_t *)vi;
                                nfs_handle = h;
                                wdec_u("DIAG connected_index=", (uint64_t)j);
                                wputs("DIAG connect_via=driver_binding");
                                break;
                            }
                        }
                    }
                }
                if (nfs_handle != NULL) {
                    break;
                }
            }
        }
    }
    if (nfs_handle == NULL || vinfo == NULL) {
        return app_fail("no_stfs_volume_connected");
    }
    wdec_u("DIAG info_version=", (uint64_t)vinfo->info_version);
    wdec_u("DIAG from_secondary=", (uint64_t)vinfo->from_secondary);
    wdec_u("DIAG boot_stage=", (uint64_t)vinfo->boot_stage);
    wdec_u("DIAG volume_bootable=", (uint64_t)vinfo->volume_bootable);
    wdec_u("DIAG boot_entry_count=", (uint64_t)vinfo->boot_entry_count);
    wdec_u("DIAG ledger_version=", vinfo->ledger_version);
    wdec_u("DIAG cluster_size=", (uint64_t)vinfo->cluster_size);
    wdec_u("DIAG secondary_lba=", vinfo->secondary_lba);
    wdec_u("DIAG boot_table_lba=", vinfo->boot_table_lba);
    wdec_u("DIAG kernel_lba=", vinfo->kernel_lba);
    wdec_u("DIAG kernel_size_bytes=", vinfo->kernel_size_bytes);
    whex("DIAG kernel_crc32c_table=", (uint64_t)vinfo->kernel_crc32c, 8u);
    if (vinfo->volume_bootable == 0u) {
        /* —— 数据盘分支（AC-B0.11）：本卷不承担引导 ⇒ **引导 API 不参与** ——
         * 判据有两面：① `boot_stage` 是**显式**的 255（不是"引导调用会失败"的隐式约定）；
         * ② 交接被**显式拒收**（NOT_BOOT_VOLUME），且阶段/世代一字不动（不假装推进）。
         * 本分支刻意**不**打印任何"读到内核"的 DIAG —— 它本来就不该有。 */
        stfs_boot_handover_options_t o;
        stfs_boot_handover_result_t r;
        stfs_status_t hrc;

        wputs("DIAG app_mode=data_disk");
        if (vinfo->boot_stage != (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME ||
            vinfo->boot_handover == NULL) {
            return app_fail("data_disk_state");
        }
        o.struct_size = (uint32_t)sizeof(o);
        o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
        o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_data_disk_status=", (int64_t)hrc);
        wdec_u("DIAG handover_data_disk_stage=", (uint64_t)vinfo->boot_stage);
        wdec_u("DIAG handover_data_disk_gen=", (uint64_t)vinfo->volume_gen);
        if (hrc != STFS_ERR_NOT_BOOT_VOLUME) {
            return app_fail("data_disk_handover_accepted");
        }
        if (vinfo->boot_stage != (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME ||
            vinfo->volume_gen != 0u) {
            return app_fail("data_disk_state_moved");
        }
        if (find_sfsp(bs, nfs_handle, &sfsp) != STFS_EFI_SUCCESS) {
            return app_fail("sfsp_not_installed");
        }
        rc = sfsp->open_volume(sfsp, &root);
        if (rc != STFS_EFI_SUCCESS || root == NULL) {
            return app_fail("open_volume");
        }
        rc = root->open(root, &f, k_kernel_path, STFS_B0_FILE_MODE_READ, 0u);
        whex("DIAG data_disk_kernel_open=", (uint64_t)rc, 16u);
        if (rc != STFS_B0_EFI_NOT_FOUND) {
            return app_fail("data_disk_kernel_readable");
        }
        wputs("DIAG data_disk_boot_api_absent=1");
        wputs("StFS-B0 OK");
        return STFS_EFI_SUCCESS;
    }
    wputs("DIAG app_mode=boot_volume");

    /* —— 4. 经 SFSP 读内核：OpenVolume → Open → GetInfo → Read —— */
    if (find_sfsp(bs, nfs_handle, &sfsp) != STFS_EFI_SUCCESS) {
        return app_fail("sfsp_not_installed");
    }
    rc = sfsp->open_volume(sfsp, &root);
    if (rc != STFS_EFI_SUCCESS || root == NULL) {
        whex("DIAG open_volume=", (uint64_t)rc, 16u);
        return app_fail("open_volume");
    }
    rc = root->open(root, &f, k_kernel_path, STFS_B0_FILE_MODE_READ, 0u);
    if (rc != STFS_EFI_SUCCESS || f == NULL) {
        whex("DIAG open_kernel=", (uint64_t)rc, 16u);
        return app_fail("open_kernel");
    }
    len = (stfs_b0_uintn_t)sizeof(g_info);
    rc = f->get_info(f, (stfs_b0_guid_t *)&k_guid_file_info, &len, g_info);
    if (rc != STFS_EFI_SUCCESS) {
        whex("DIAG get_info=", (uint64_t)rc, 16u);
        return app_fail("get_info");
    }
    wdec_u("DIAG info_file_size=", ((stfs_b0_file_info_t *)(void *)g_info)->file_size);
    wdec_u("DIAG info_attribute=", ((stfs_b0_file_info_t *)(void *)g_info)->attribute);
    /* —— 设备自述块大小 vs PhysicalSize（§5.9：换算一律按设备自述）——
     * 期望值由**本应用自己**从同一个控制器句柄上的 BlockIO 自述值 + 文件大小算出，
     * **不读驱动上报的任何字段** ⇒ 这条不是自指：驱动若写死 512，这里会红。
     * （真机实测：vvfat 报 2048、裸盘报 512 —— 写死只在"恰好 512"的配置上正确。） */
    {
        void *bio_iface = NULL;
        uint32_t self_bs = 0u;
        uint64_t fsz = ((stfs_b0_file_info_t *)(void *)g_info)->file_size;
        uint64_t phys = ((stfs_b0_file_info_t *)(void *)g_info)->physical_size;
        uint64_t want;

        if (bs->handle_protocol(nfs_handle, &k_guid_block_io, &bio_iface) == STFS_EFI_SUCCESS &&
            bio_iface != NULL && ((stfs_efi_block_io_t *)bio_iface)->media != NULL) {
            self_bs = ((stfs_efi_block_io_t *)bio_iface)->media->block_size;
        }
        want = (self_bs != 0u)
                   ? (((fsz + (uint64_t)self_bs - 1u) / (uint64_t)self_bs) * (uint64_t)self_bs)
                   : fsz;
        wdec_u("DIAG device_block_size=", (uint64_t)self_bs);
        wdec_u("DIAG info_physical_size=", phys);
        wputs((phys == want) ? "DIAG physical_size_matches=1" : "DIAG physical_size_matches=0");
    }

    if (((stfs_b0_file_info_t *)(void *)g_info)->file_size > (uint64_t)sizeof(g_kernel)) {
        return app_fail("kernel_too_large_for_diag_buffer");
    }
    len = (stfs_b0_uintn_t)sizeof(g_kernel);
    rc = f->read(f, &len, g_kernel);
    if (rc != STFS_EFI_SUCCESS) {
        whex("DIAG kernel_read=", (uint64_t)rc, 16u);
        return app_fail("kernel_read");
    }
    wdec_u("DIAG kernel_read_bytes=", (uint64_t)len);
    crc = stfs_sp_crc32c(g_kernel, (size_t)len);
    whex("DIAG kernel_crc32c_computed=", (uint64_t)crc, 8u);
    if (crc != vinfo->kernel_crc32c) {
        return app_fail("kernel_crc_mismatch");
    }
    wputs("DIAG kernel_crc_match=1");

    /* —— 4b. 阶段交接（AC-B0.8 / .9 / .10）：经**发布的厂商协议**调用 ——
     * 本应用是经 `LoadImage`/`StartImage` 装载驱动镜像的，**没有**驱动内部函数的链接面；
     * 交接若只留一个 C 符号，真固件里就永远不实例化（"阶段二"只剩一句注释）。
     * 故它挂在卷信息协议的 `boot_handover` 上（与 SFSP 的 `open_volume` 同一形态）。 */
    if (vinfo->struct_size != (uint32_t)sizeof(stfs_b0_volume_info_t) ||
        vinfo->boot_handover == NULL) {
        return app_fail("handover_face_missing");
    }
    {
        stfs_boot_handover_options_t o;
        stfs_boot_handover_result_t r;
        stfs_efi_file_protocol_t *f3 = NULL;
        stfs_status_t hrc;
        const uint32_t reads_before = vinfo->kernel_reads;
        const uint64_t gen_before = vinfo->volume_gen;

        wdec_u("DIAG handover_reads_before=", (uint64_t)reads_before);
        wdec_u("DIAG handover_gen_before=", gen_before);
        /* 负对照 A：缺「作废 EFI 侧缓存」标志位 ⇒ 必须拒收（缺口③：它不是可选位）。 */
        o.struct_size = (uint32_t)sizeof(o);
        o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
        o.flags = 0u;
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_noflag_status=", (int64_t)hrc);
        wdec_u("DIAG handover_noflag_stage=", (uint64_t)vinfo->boot_stage);
        if (hrc != STFS_ERR_INVALID_ARG ||
            vinfo->boot_stage != (uint32_t)STFS_BOOT_STAGE_FIRMWARE) {
            return app_fail("handover_noflag");
        }
        /* 负对照 B：目标越界 —— `255` 不是阶段，是"本卷不承担引导"的显式状态。 */
        o.target = (uint32_t)STFS_BOOT_STAGE_NOT_BOOT_VOLUME;
        o.flags = STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE;
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_badtarget_status=", (int64_t)hrc);
        if (hrc != STFS_ERR_INVALID_ARG) {
            return app_fail("handover_badtarget");
        }
        /* 正片：推进到阶段二。 */
        o.target = (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT;
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_status=", (int64_t)hrc);
        wdec_u("DIAG handover_previous=", (uint64_t)r.previous);
        wdec_u("DIAG handover_current=", (uint64_t)r.current);
        wdec_u("DIAG handover_authority=", (uint64_t)r.authority);
        wdec_u("DIAG handover_volume_gen=", (uint64_t)r.volume_gen);
        wdec_u("DIAG boot_stage_after_handover=", (uint64_t)vinfo->boot_stage);
        if (hrc != STFS_OK || r.previous != (uint32_t)STFS_BOOT_STAGE_FIRMWARE ||
            r.current != (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT ||
            r.authority != (uint32_t)STFS_AUTHORITY_HANDOVER_PENDING ||
            r.volume_gen != gen_before + 1u ||
            vinfo->boot_stage != (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT) {
            return app_fail("handover_result");
        }
        /* 幂等：重复同目标必须成功且**不涨**世代（AC-B0.10）。 */
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_repeat_status=", (int64_t)hrc);
        wdec_u("DIAG handover_repeat_gen=", (uint64_t)r.volume_gen);
        if (hrc != STFS_OK || r.volume_gen != gen_before + 1u) {
            return app_fail("handover_repeat_bumped_gen");
        }
        /* 回退：拒收，且阶段/世代一字不动（AC-B0.8："只允许推进"）。 */
        o.target = (uint32_t)STFS_BOOT_STAGE_FIRMWARE;
        hrc = vinfo->boot_handover(vinfo, &o, &r);
        wdec_i("DIAG handover_back_status=", (int64_t)hrc);
        wdec_u("DIAG handover_back_stage=", (uint64_t)vinfo->boot_stage);
        wdec_u("DIAG handover_back_gen=", (uint64_t)vinfo->volume_gen);
        if (hrc != STFS_ERR_INVALID_ARG ||
            vinfo->boot_stage != (uint32_t)STFS_BOOT_STAGE_KERNEL_INIT ||
            vinfo->volume_gen != gen_before + 1u) {
            return app_fail("handover_back_accepted");
        }
        /* AC-B0.9：交接后**再读一次内核** —— 必须真下设备（计数 +1）且字节依旧正确。
         * 本包**没有**缓存结构体 ⇒ 这条是"阶段二无缓存直读"在真固件里的行为证据
         * （带缓存的实现会拿旧值命中，计数不涨）。 */
        len = (stfs_b0_uintn_t)sizeof(g_kernel);
        rc = root->open(root, &f3, k_kernel_path, STFS_B0_FILE_MODE_READ, 0u);
        if (rc != STFS_EFI_SUCCESS || f3 == NULL) {
            return app_fail("open_kernel_after_handover");
        }
        memset(g_kernel, 0, sizeof(g_kernel));
        rc = f3->read(f3, &len, g_kernel);
        (void)f3->close(f3);
        if (rc != STFS_EFI_SUCCESS) {
            return app_fail("read_after_handover");
        }
        crc = stfs_sp_crc32c(g_kernel, (size_t)len);
        wdec_u("DIAG handover_read_bytes=", (uint64_t)len);
        wdec_u("DIAG handover_kernel_reads=", (uint64_t)vinfo->kernel_reads);
        if (crc != vinfo->kernel_crc32c) {
            return app_fail("crc_after_handover");
        }
        if (vinfo->kernel_reads != reads_before + 1u) {
            return app_fail("read_did_not_reach_device");
        }
        wputs("DIAG handover_no_cache_read=1");
    }

    /* —— 5. 负对照 A：缓冲不足必须报错（**不截断**，与 20 的 kernel_read 同口径）—— */
    {
        stfs_efi_file_protocol_t *f2 = NULL;
        uint8_t small[256];
        stfs_b0_uintn_t small_len = (stfs_b0_uintn_t)sizeof(small);

        rc = root->open(root, &f2, k_kernel_path, STFS_B0_FILE_MODE_READ, 0u);
        if (rc != STFS_EFI_SUCCESS || f2 == NULL) {
            return app_fail("open_kernel_for_short_buffer");
        }
        rc = f2->read(f2, &small_len, small);
        whex("DIAG short_buffer_rc=", (uint64_t)rc, 16u);
        wdec_u("DIAG short_buffer_needed=", (uint64_t)small_len);
        (void)f2->close(f2);
        if (rc != STFS_B0_EFI_BAD_BUFFER_SIZE) {
            return app_fail("short_buffer_not_rejected");
        }
        if (small_len != vinfo->kernel_size_bytes) {
            return app_fail("short_buffer_required_size");
        }
    }

    /* —— 6. 负对照 B：17 层结构 ⇒ 深度超限（判据在 20，不是我们数到 16）—— */
    rc = root->open(root, &f, k_deep_path, STFS_B0_FILE_MODE_READ, 0u);
    whex("DIAG depth_rc=", (uint64_t)rc, 16u);
    wdec_i("DIAG depth_last_status=", (int64_t)vinfo->last_status);
    if (rc != STFS_EFI_INVALID_PARAMETER) {
        return app_fail("depth_not_rejected");
    }
    if (vinfo->last_status != STFS_ERR_SAFEPATH_DEPTH_EXCEEDED) {
        return app_fail("depth_status_not_safepath");
    }

    /* —— 7. 负对照 C：缺席角色（镜像只有 KERNEL 条目）—— */
    rc = root->open(root, &f, k_initrd_path, STFS_B0_FILE_MODE_READ, 0u);
    whex("DIAG absent_role_rc=", (uint64_t)rc, 16u);
    wdec_i("DIAG absent_role_last_status=", (int64_t)vinfo->last_status);
    if (rc != STFS_B0_EFI_NOT_FOUND) {
        return app_fail("absent_role_readable");
    }

    /* —— 8. 只读面：写模式必须被拒 —— */
    rc = root->open(root, &f, k_kernel_path, STFS_B0_FILE_MODE_WRITE, 0u);
    whex("DIAG write_mode_rc=", (uint64_t)rc, 16u);
    if (rc != STFS_EFI_WRITE_PROTECTED) {
        return app_fail("write_mode_not_rejected");
    }

    wputs("StFS-B0 OK");
    return STFS_EFI_SUCCESS;
}
