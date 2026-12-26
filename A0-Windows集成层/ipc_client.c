/*
 * ipc_client.c —— 包 A0（Windows 集成层）· 批 A0-D：IPC 客户端（取表 + 填操作表）
 * ============================================================================
 * 审计责任项 **C-44** 的另一半：`A0-Windows集成层/adapter.c` 的核心操作表
 * "**由调用方注入**（真实实现 = IPC 客户端填充）"，但 **`ipc_client.c` 在改前不存在**
 * （开发包 §交付物 :252 把它列为交付物；`README.md §4` 把真实 IPC 客户端登记为未具备）。
 * 结果：`stfs_query_interface` 在本仓内**只有测试调用者** —— "表挂满了，没有人取"。
 *
 * 本文件把这一半接上，做两件事：
 *   ① **取表**：经注入的解析器调库入口（直连形态即 `stfs_query_interface`）；
 *   ② **填操作表**：把核心表的成员按**签名逐字一致**的别名填进 `stfs_win_core_ops_t`，
 *      使 A0 既有的生产路径（`stfs_win_enum_step` / `stfs_win_flush`）真的走到核心实现。
 *
 * 为什么成员可以直接别名（而不是写一层转译）：
 *   · `stfs.h` 的 `dir_enum(const stfs_dir_enum_options_t *, stfs_dir_enum_result_t *)`
 *     与 `stfs_winmap.h` 的 `stfs_win_core_ops_t::dir_enum` **逐字一致**；
 *   · `stfs.h` 的 `volume_flush(stfs_handle_t, uint32_t)` 与 `::volume_flush` 同样逐字一致。
 *   ⇒ 多写一层只会多一份语义漂移的机会（这正是 `05/assembly.c` 对"逐字一致"成员用直接别名的同一纪律）。
 *
 * 纪律（AC-A0.11）：本文件**零文件作用域对象、零缓存、零分配**；绑定结果由调用方持有。
 * 许可边界（AC-A0.1）：本层只经**解析器**接触核心 —— 唯一直接的库符号是
 * `stfs_query_interface`（直连形态）；跨进程形态换解析器即可，适配层代码不动。
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_winmap.h"

/* 直连解析器：**适配层侧的生产取表调用点**（05 装配面 = `stfs_query_interface`）。
 * 单独包一层而不是直接把函数指针传下去，是为了让"调用点"在源码里**可 grep、可定位**
 * （把函数名当值传递时，任何一次调用都看不到调用点）。 */
static stfs_status_t win_query_direct(uint16_t major, uint16_t minor,
                                      const stfs_api_v1_t **out)
{
    return stfs_query_interface(major, minor, out);
}

/* 取表后的**表核验**：本层要用的三个成员都必须在。
 * 为什么要在这里再核一遍（库入口已经验过 ABI）：解析器是**注入**的 ——
 * 跨进程形态下对端可能给出一张"结构对、成员空"的表；不验就会在调用时才崩，
 * 而那时错误已经离现场很远（装配层的同类纪律见 `05/assembly_host.c`）。 */
static int win_table_usable(const stfs_api_v1_t *api)
{
    return api->struct_size == (uint32_t)sizeof(stfs_api_v1_t) &&
           api->abi_major == (uint32_t)STFS_ABI_MAJOR &&
           api->abi_minor == (uint32_t)STFS_ABI_MINOR &&
           api->info != NULL && api->dir_enum != NULL && api->volume_flush != NULL;
}

stfs_status_t stfs_win_ipc_attach(stfs_win_api_query_fn query, stfs_handle_t volume,
                                  stfs_win_ipc_binding_t *binding)
{
    const stfs_api_v1_t *api = NULL;
    stfs_library_info_t  peer;
    stfs_status_t        rc;

    if (query == NULL || binding == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (binding->struct_size != (uint32_t)sizeof(stfs_win_ipc_binding_t)) {
        /* 出参结构尺寸必须由调用方按本头初始化（防"给了个旧版结构"的静默错位）。 */
        return STFS_ERR_INVALID_ARG;
    }

    /* ① 取表：解析器负责"怎么拿到表"（直连 = 同进程库入口；跨进程 = 信封）。 */
    rc = query((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    if (rc != STFS_OK) {
        return rc;
    }
    if (api == NULL) {
        return STFS_ERR_NOT_READY;
    }
    if (!win_table_usable(api)) {
        return STFS_ERR_ABI_MISMATCH;
    }

    /* ③ 握手：**真的调一次表成员**（`info`）取对端自报信息。
     * 这不是形式：取不到自报 ⇒ 对端没有可用的库入口，后面的派发必然失败；
     * 而且 `peer.impl_caps` 是适配层挂载前做能力协商（`stfs_win_require_case_caps`）
     * 的唯一来源 —— 没有它就只能"先挂上再说"，那正是降级挂载。 */
    {
        uint32_t i;
        uint8_t *raw = (uint8_t *)&peer;
        for (i = 0u; i < (uint32_t)sizeof(peer); i++) {
            raw[i] = 0u; /* 先清零：失败时不留下半截对端信息 */
        }
    }
    rc = api->info(&peer);
    if (rc != STFS_OK) {
        return rc;
    }
    if (peer.vendor == NULL || peer.build == NULL || peer.api_version == NULL) {
        return STFS_ERR_NOT_READY;
    }

    /* ④ 全部通过才写出参：失败路径上 `binding` 一字不动。 */
    binding->ops.struct_size  = (uint32_t)sizeof(stfs_win_core_ops_t);
    binding->ops.dir_enum     = api->dir_enum;    /* 逐字一致的别名（见文件头） */
    binding->ops.volume_flush = api->volume_flush;
    binding->core.struct_size = (uint32_t)sizeof(stfs_win_core_t);
    binding->core.volume      = volume;
    binding->core.ops         = &binding->ops;
    binding->peer             = peer;
    return STFS_OK;
}

stfs_status_t stfs_win_ipc_attach_default(stfs_handle_t volume,
                                          stfs_win_ipc_binding_t *binding)
{
    return stfs_win_ipc_attach(win_query_direct, volume, binding);
}
