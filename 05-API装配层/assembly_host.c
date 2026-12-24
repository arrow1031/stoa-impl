/*
 * assembly_host.c —— 包 05（API 装配层）· 生产消费面（E5 切片 1 + task-61 第二步）
 * ============================================================================
 * 对应审计责任项 **C-44**：`05/stfs_api_assembly.h:22` 要求"生产走
 * `stfs_query_interface`"，但改前**取表者代码不存在**（非声明调用者只有测试
 * `05/test/test_assembly.c`；A0/B0 只 include 各自头）。
 *
 * 本文件的职责就两件事，且两件都必须在**核心侧**（理由见头文件的生产消费面注释）：
 *   1. `stfs_ea_host_open()`  —— 调用 `stfs_query_interface`（**唯一的取表生产入口**）；
 *   2. `stfs_ea_host_serve()` —— 把信封按 `env->opcode`（`stfs_opcode_t`，74 值唯一码表）
 *      投进操作码平面 `stfs_ea_dispatch()`（**操作码平面的第一个生产调用者**）。
 *
 * ★ 2026-12-15（task-61 第二步 / O3 第一件）：改前信封走本文件里**第二套 3 值码表**
 *   `stfs_ea_op_t` + 3 分支 switch（LIBRARY_INFO / VOLUME_FLUSH / DIR_ENUM），与契约的 74 个
 *   `stfs_opcode_t` 互不相认（`docs/OPCODE-PLANE-DECISION-2026-12-09.md` §0「两张码表 = 禁止态」）。
 *   改后：三值枚举已删，信封的 `opcode` 就是 `stfs_opcode_t`；本文件不再有 switch ——
 *   唯一分派处是 `assembly.c` 的 `g_op_entries`（登记、空位自检、fail-closed 都只有一份）。
 *   `req` 的字段由信封**逐字段原样投影**，不解释、不改语义、不吞错误。
 *
 * 设计纪律（与 E0 同源）：
 *   - **零可变全局状态**：本文件没有文件作用域对象；每次 `serve` 都现取表
 *     （装配表本身是 `const`，在 `assembly.c`）。
 *   - **不吞错误**：`serve` 把派发返回的 `stfs_status_t` 原样回填给 `env->status`，
 *     并把同一个值返回给调用方 —— 适配层据此判断，不做二次解释。
 *   - **不发明能力**：要求了却没装配的成员 ⇒ `STFS_ERR_NOT_READY`，
 *     不静默降级成 `STFS_OK`（那正是 C-44 那一类"看起来接上了"的假绿）。
 * SPDX-License-Identifier: Apache-2.0
 */

#include "stfs_api_assembly.h"
#include "opcode_internal.h"

/* 取表时核验的三支基线成员（E5 起就在的三支：info / volume_flush / dir_enum）。
 * 信封派发现在走操作码平面（`stfs_ea_dispatch`）——这里保留的是"表真的装上了"的最小门；
 * 操作码行自己的空位由 `stfs_ea_opcode_holes()` / `stfs_ea_dispatch()` 管（fail-closed）。 */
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
    stfs_ea_op_request_t req;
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
    (void)api;

    /* 信封 → 操作码平面请求：逐字段原样投影（不解释参数语义；编组规则在派发体里，
     * O3 逐族上）。`opcode` 与 `req.opcode` 同值 —— 唯一码表是 `stfs_opcode_t`。 */
    req.struct_size = (uint32_t)sizeof(req);
    req.opcode      = env->opcode;
    req.volume      = env->volume;
    req.object      = env->object;
    req.in          = env->in;
    req.out         = env->out;
    req.in_bytes    = env->in_bytes;
    req.out_bytes   = env->out_bytes;
    req.flags       = env->flags;

    rc = stfs_ea_dispatch(env->opcode, &req);
    env->status = rc;
    return rc;
}
