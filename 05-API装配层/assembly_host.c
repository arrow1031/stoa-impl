/*
 * assembly_host.c —— 包 05（API 装配层）· 生产消费面（E5 切片 1）
 * ============================================================================
 * 对应审计责任项 **C-44**：`05/stfs_api_assembly.h:22` 要求"生产走
 * `stfs_query_interface`"，但改前**取表者代码不存在**（非声明调用者只有测试
 * `05/test/test_assembly.c`；A0/B0 只 include 各自头）。
 *
 * 本文件的职责就两件事，且两件都必须在**核心侧**（理由见头文件的生产消费面注释）：
 *   1. `stfs_ea_host_open()`  —— 调用 `stfs_query_interface`（**唯一的取表生产入口**）；
 *   2. `stfs_ea_host_serve()` —— 把信封派发到**取到的表成员**上真执行（**使用**）。
 *
 * 设计纪律（与 E0 同源）：
 *   - **零可变全局状态**：本文件没有文件作用域对象；每次 `serve` 都现取表
 *     （装配表本身是 `const`，在 `assembly.c`）。
 *   - **不吞错误**：`serve` 把成员返回的 `stfs_status_t` 原样回填给 `env->status`，
 *     并把同一个值返回给调用方 —— 适配层据此判断，不做二次解释。
 *   - **不发明能力**：要求了却没装配的成员 ⇒ `STFS_ERR_NOT_READY`，
 *     不静默降级成 `STFS_OK`（那正是 C-44 那一类"看起来接上了"的假绿）。
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_api_assembly.h"

/* 本服务端**要派发**的成员：取表时就核验它们非 NULL。
 * 为什么列在这里而不是逐个 switch 里查：取表即验表 —— 早失败、且错误码统一
 * （`STFS_ERR_NOT_READY` = "对端没装配这个能力"），避免"发出去才炸"。 */
static int host_members_ready(const stfs_api_v1_t *api)
{
    return api->info != NULL && api->volume_flush != NULL && api->dir_enum != NULL;
}

stfs_status_t stfs_ea_host_open(const stfs_api_v1_t **out_api)
{
    const stfs_api_v1_t *api = NULL;
    stfs_status_t rc;

    if (out_api == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    /* 生产取表：走库入口，不直接抓 `stfs_ea_table()`（后者按本头 :22 仅速注册试用）。 */
    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    if (rc != STFS_OK) {
        return rc;
    }
    if (api == NULL) {
        return STFS_ERR_NOT_READY;
    }
    if (api->struct_size != (uint32_t)sizeof(stfs_api_v1_t)) {
        /* 结构尺寸对不上 ⇒ 字段序号不可信，宁可拒绝也不按错位读。 */
        return STFS_ERR_ABI_MISMATCH;
    }
    if (api->abi_major != (uint32_t)STFS_ABI_MAJOR ||
        api->abi_minor != (uint32_t)STFS_ABI_MINOR) {
        return STFS_ERR_ABI_MISMATCH;
    }
    if (!host_members_ready(api)) {
        return STFS_ERR_NOT_READY;
    }
    *out_api = api;
    return STFS_OK;
}

stfs_status_t stfs_ea_host_serve(stfs_ea_envelope_t *env)
{
    const stfs_api_v1_t *api = NULL;
    stfs_status_t rc;

    if (env == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (env->struct_size != (uint32_t)sizeof(stfs_ea_envelope_t)) {
        return STFS_ERR_INVALID_ARG;
    }
    rc = stfs_ea_host_open(&api);
    if (rc != STFS_OK) {
        env->status = rc;
        return rc;
    }

    switch (env->op) {
    case STFS_EA_OP_LIBRARY_INFO:
        if (env->out_info == NULL) {
            rc = STFS_ERR_INVALID_ARG;
            break;
        }
        /* 表成员 `info` 就是 `stfs_library_info`（装配表里 `.info = stfs_library_info`）。 */
        rc = api->info(env->out_info);
        break;

    case STFS_EA_OP_VOLUME_FLUSH:
        /* `FlushFileBuffers` 语义 = 要求落盘 ⇒ 适配层恒传 sync = 1（AC-A0.12）；
         * 这里不替它改写成 0 —— 语义由调用方决定，服务端只转发。 */
        rc = api->volume_flush(env->handle, env->arg0);
        break;

    case STFS_EA_OP_DIR_ENUM:
        if (env->in_opts == NULL || env->out_enum == NULL) {
            rc = STFS_ERR_INVALID_ARG;
            break;
        }
        rc = api->dir_enum(env->in_opts, env->out_enum);
        break;

    default:
        /* 未知操作码：**拒绝**而不是猜（同本包"未知输入一律拒绝"的既有纪律）。 */
        rc = STFS_ERR_NOT_SUPPORTED;
        break;
    }

    env->status = rc;
    return rc;
}
