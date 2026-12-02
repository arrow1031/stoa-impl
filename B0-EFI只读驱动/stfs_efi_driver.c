/*
 * stfs_efi_driver.c — B0：驱动入口（`EFI_DRIVER_BINDING_PROTOCOL`）与协议安装
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`。
 *
 * 职责（只做这三件事，不做别的）：
 *   1 `Supported()`  —— 用**总账**（经包 20 的 `ledger_parse`）判断"这是不是 StFS 卷"；
 *   2 `Start()`      —— 附着设备（`stfs_sp_uefi_attach`）→ 认卷 → 跑**阶段一**状态机
 *                       → 在控制器句柄上装 SFSP + 厂商协议；
 *   3 `Stop()`       —— 卸载两个协议、拆掉设备附着、清空卷状态。
 *
 * 为什么额外发布厂商协议：SFSP 里没有放 `from_secondary` 的地方，
 * 而"固件侧如实上报降级"必须在固件里可观测（AC-B0.3）。
 *
 * 装载路径（真固件实测）：固件 `LoadImage` + `StartImage` 执行本文件的 `EfiMain`
 * （PE 入口符号字面叫 `EfiMain`）；随后由连接逻辑调用 `Supported()`/`Start()`。
 * ⚠️ 驱动镜像**必须**链成 PE 子系统 = `EFI boot service driver`（11），否则固件按
 * "应用"处理、`StartImage` 一返回就卸载它，留下的驱动绑定协议变成悬垂指针 ⇒ 真固件里
 * `#GP`（实测现场：`RIP = 0xAFAFAFAFAFAFAFAF`）。链接参数见 `test/qemu_ovmf.py`。
 *
 * 零动态分配：`g_vol` / `g_probe_vol` / `g_binding` 全是静态对象；一个字节的
 * `AllocatePool` 都没有（AC-B0.5；机器判据 = 目标文件符号扫描）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_efi.h"
#include "stfs_efi_internal.h"   /* 驱动内部 helper（2026-11-13 表面收窄） */

static const stfs_b0_guid_t k_guid_sfsp = STFS_B0_GUID_SFSP_INIT;
static const stfs_b0_guid_t k_guid_block_io = STFS_B0_GUID_BLOCK_IO_INIT;
static const stfs_b0_guid_t k_guid_driver_binding = STFS_B0_GUID_DRIVER_BINDING_INIT;
static const stfs_b0_guid_t k_guid_volume_info = STFS_B0_GUID_VOLUME_INFO_INIT;

static stfs_b0_boot_services_t *g_bs;

/* 单卷单槽：第二个 StFS 卷的 Start 返回 OUT_OF_RESOURCES（README「已知边界」）。 */
static stfs_b0_volume_t g_vol;
/* `Supported()` 用的**探针**卷槽：不占用 g_vol，也不留下任何状态。 */
static stfs_b0_volume_t g_probe_vol;
static stfs_b0_driver_binding_t g_binding;

/* ------------------------------------------------------------------ 内部工具 */

static stfs_efi_status_t b0_open_block_io(void *handle, stfs_efi_block_io_t **out)
{
    void *iface = NULL;

    if (g_bs == NULL || handle == NULL || out == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    *out = NULL;
    if (g_bs->handle_protocol(handle, &k_guid_block_io, &iface) != STFS_EFI_SUCCESS ||
        iface == NULL) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    *out = (stfs_efi_block_io_t *)iface;
    return STFS_EFI_SUCCESS;
}

static void b0_timers(stfs_sp_uefi_timer_fns_t *out)
{
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    if (g_bs != NULL) {
        out->create_event = g_bs->create_event;
        out->set_timer = g_bs->set_timer;
        out->check_event = g_bs->check_event;
        out->close_event = g_bs->close_event;
    }
}

/* ------------------------------------------------------------------ 协议安装 */

stfs_efi_status_t stfs_b0_driver_install(stfs_b0_volume_t *vol, void *controller_handle)
{
    stfs_efi_status_t rc;
    void *h;

    if (vol == NULL || controller_handle == NULL || g_bs == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    stfs_b0_volume_info_fill(vol);
    h = controller_handle;
    rc = g_bs->install_protocol_interface(&h, &k_guid_sfsp, 0u, (void *)&vol->sfsp);
    if (rc != STFS_EFI_SUCCESS) {
        return rc;
    }
    /* 厂商协议：接口就是 `vol->info`（活指针）⇒ `last_status` 的变化立即可观测。 */
    rc = g_bs->install_protocol_interface(&h, &k_guid_volume_info, 0u, (void *)&vol->info);
    if (rc != STFS_EFI_SUCCESS) {
        (void)g_bs->uninstall_protocol_interface(h, &k_guid_sfsp, (void *)&vol->sfsp);
    }
    return rc;
}

stfs_efi_status_t stfs_b0_driver_uninstall(stfs_b0_volume_t *vol, void *controller_handle)
{
    if (vol == NULL || controller_handle == NULL || g_bs == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    (void)g_bs->uninstall_protocol_interface(controller_handle, &k_guid_volume_info,
                                             (void *)&vol->info);
    (void)g_bs->uninstall_protocol_interface(controller_handle, &k_guid_sfsp, (void *)&vol->sfsp);
    return STFS_EFI_SUCCESS;
}

/* ------------------------------------------------------------------ DriverBinding */

stfs_efi_status_t stfs_b0_driver_supported(void *controller_handle,
                                           const void *remaining_device_path)
{
    stfs_efi_block_io_t *bio = NULL;
    stfs_sp_uefi_timer_fns_t timers;
    stfs_status_t rc;

    /* ⚠️ **忽略 `RemainingDevicePath`**（不据此拒绝）：本驱动不产生子句柄、不吃子设备路径。
     * 实测（真 OVMF）：即使 `ConnectController(..., RemainingDevicePath = NULL)`，固件仍会把
     * **控制器设备路径的末节点**传进来——若对非 NULL 直接返回 UNSUPPORTED，驱动永远连不上
     * （现象：`ConnectController` 返回 EFI_NOT_FOUND，驱动侧一次都没真正进过 Supported）。
     * 与包 20 的 media 布局事故同类：**只在真固件里才现形**。 */
    (void)remaining_device_path;
    if (b0_open_block_io(controller_handle, &bio) != STFS_EFI_SUCCESS || bio->media == NULL) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    b0_timers(&timers);
    if (stfs_b0_volume_attach(bio, &timers, &g_probe_vol) != STFS_OK) {
        return STFS_B0_EFI_UNSUPPORTED;
    }
    rc = stfs_b0_volume_mount(&g_probe_vol);
    (void)stfs_b0_volume_detach(&g_probe_vol);
    /* 认卷判据 = 总账（魔数/版本），**不**看分区类型字节（设计稿 §12.1 的边界）。 */
    return (rc == STFS_OK) ? STFS_EFI_SUCCESS : STFS_B0_EFI_UNSUPPORTED;
}

stfs_efi_status_t stfs_b0_driver_start(void *controller_handle,
                                       const void *remaining_device_path)
{
    stfs_efi_block_io_t *bio = NULL;
    stfs_sp_uefi_timer_fns_t timers;
    stfs_efi_status_t st;
    stfs_status_t rc;

    (void)remaining_device_path;                  /* 同 Supported()：一律忽略 */
    if (g_vol.in_use != 0u) {
        return (g_vol.bio == (stfs_efi_block_io_t *)controller_handle)
                   ? STFS_B0_EFI_ALREADY_STARTED
                   : STFS_B0_EFI_OUT_OF_RESOURCES;   /* 单卷槽：多卷留后续批次 */
    }
    st = b0_open_block_io(controller_handle, &bio);
    if (st != STFS_EFI_SUCCESS) {
        return st;
    }
    b0_timers(&timers);
    if (stfs_b0_volume_attach(bio, &timers, &g_vol) != STFS_OK ||
        stfs_b0_volume_mount(&g_vol) != STFS_OK) {
        (void)stfs_b0_volume_detach(&g_vol);
        return STFS_B0_EFI_UNSUPPORTED;
    }
    /* 阶段一：主总账 → 引导文件表 → 内核条目。非引导卷（数据盘）在这里**不是错误**：
     * 按 INV-7 记为显式状态 NOT_BOOT_VOLUME，并把 SFSP 装上去（Open 一律 NOT_FOUND），
     * 使"此卷不承担系统引导"在固件里可观测。 */
    rc = stfs_b0_boot_stage_one(&g_vol);
    if (rc != STFS_OK && rc != STFS_ERR_NOT_BOOT_VOLUME) {
        (void)stfs_b0_volume_detach(&g_vol);
        return STFS_EFI_DEVICE_ERROR;
    }
    st = stfs_b0_driver_install(&g_vol, controller_handle);
    if (st != STFS_EFI_SUCCESS) {
        (void)stfs_b0_volume_detach(&g_vol);
        return st;
    }
    return STFS_EFI_SUCCESS;
}

stfs_efi_status_t stfs_b0_driver_stop(void *controller_handle, stfs_b0_uintn_t num_children,
                                      void **children)
{
    (void)num_children;
    (void)children;
    if (controller_handle == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    if (g_vol.in_use == 0u) {
        return STFS_EFI_SUCCESS;                  /* 未曾 Start：Stop 幂等 */
    }
    (void)stfs_b0_driver_uninstall(&g_vol, controller_handle);
    (void)stfs_b0_volume_detach(&g_vol);
    return STFS_EFI_SUCCESS;
}

/* ------------------------------------------------------------------ 驱动入口 */

/**
 * UEFI 镜像入口。符号名必须**字面叫 `EfiMain`**：`zig cc -target x86_64-uefi`
 * 用它作 PE 入口（实测记录见 `tools/vm/README.md`）。
 */
stfs_efi_status_t EfiMain(void *image_handle, stfs_b0_system_table_t *system_table)
{
    void *h;
    stfs_efi_status_t rc;

    if (system_table == NULL || system_table->boot_services == NULL) {
        return STFS_EFI_INVALID_PARAMETER;
    }
    g_bs = system_table->boot_services;
    memset(&g_binding, 0, sizeof(g_binding));
    g_binding.supported = stfs_b0_driver_supported;
    g_binding.start = stfs_b0_driver_start;
    g_binding.stop = stfs_b0_driver_stop;
    g_binding.version = STFS_B0_VOLUME_INFO_VERSION;
    g_binding.image_handle = image_handle;
    g_binding.driver_binding_handle = image_handle;
    h = image_handle;
    rc = g_bs->install_protocol_interface(&h, &k_guid_driver_binding, 0u, (void *)&g_binding);
    return rc;
}
