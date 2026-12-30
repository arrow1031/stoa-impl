/*
 * test_ipc_client.c —— 包 A0（Windows 集成层）· 批 A0-D：IPC 客户端取证
 * ============================================================================
 * 审计责任项 **C-44** 的接线证据：A0 侧经 `stfs_query_interface`（05 装配面）取表、
 * 填进 `stfs_win_core_ops_t`，并让 A0 的**生产路径**真的走到核心实现。
 *
 * 本用例的牙在哪（不是橡皮图章）：
 *   ① **端到端**：`stfs_win_ipc_attach_default()` 取的是**包 05 的真实装配表**
 *      （测试链接里 05 的 `assembly.c` 是唯一实现点），握手取回的 `peer.vendor/build`
 *      必须是 05 的常量（`StFS` / `05-E1slice1`）—— 证明"表真的取到了"；
 *   ② **真使用**：绑定后调 `stfs_win_flush()`，必须拿到**包 40 的**
 *      `STFS_ERR_INVALID_HANDLE`（卷句柄校验分支），而不是 `STFS_ERR_NOT_READY`
 *      —— 证明"操作表真的接到了核心"，而不是"填了两个空指针"；
 *   ③ **有牙负对照**：注入一个"表成员为 NULL"的假解析器 ⇒ 必须 `ABI_MISMATCH` 且
 *      `binding` 一字不动；注入一个"直接报 ABI 不匹配"的解析器 ⇒ 原样返回错误码；
 *      未绑定（ops = NULL）的 core ⇒ `NOT_READY`。
 *
 * 本文件**不带 `main`**（框架硬约定：一个测试二进制一个 main），
 * 由 `test/test_winmap.c` 的 main 调用并并入总汇总。
 */
#include "stfs_winmap.h"
#include <stdio.h>

static int c_checks = 0;
static int c_fails = 0;

#define C_CHECK(cond, what)                                              \
    do {                                                                 \
        c_checks++;                                                      \
        if (!(cond)) {                                                   \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));      \
            c_fails++;                                                   \
        }                                                                \
    } while (0)

/* 字符串逐字节比较（不引 <string.h>：本包测试既有纪律是只用 stdio）。 */
static int c_str_same(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* --- 假解析器：本层"注入"契约的负对照用（表成员为 NULL）---------------------- */
static const stfs_api_v1_t *g_fake_api; /* 负对照夹具（测试文件内，不属适配层实现面） */

static stfs_status_t fake_query_empty_members(uint16_t major, uint16_t minor,
                                              const stfs_api_v1_t **out)
{
    if (major != (uint16_t)STFS_ABI_MAJOR || minor > (uint16_t)STFS_ABI_MINOR) {
        return STFS_ERR_ABI_MISMATCH;
    }
    *out = g_fake_api;
    return STFS_OK;
}

static stfs_status_t fake_query_abi_mismatch(uint16_t major, uint16_t minor,
                                             const stfs_api_v1_t **out)
{
    (void)major;
    (void)minor;
    (void)out;
    return STFS_ERR_ABI_MISMATCH;
}

static void test_attach_end_to_end(void)
{
    stfs_win_ipc_binding_t b;
    stfs_status_t rc;

    printf("---- A0-D：取表（生产入口 stfs_win_ipc_attach_default → stfs_query_interface）----\n");
    b.struct_size = (uint32_t)sizeof(b);
    b.reserved0   = 0u;
    rc = stfs_win_ipc_attach_default((stfs_handle_t)0, &b);
    C_CHECK(rc == STFS_OK, "取表 + 绑定应成功（05 装配表可用）");
    C_CHECK(b.ops.struct_size == (uint32_t)sizeof(stfs_win_core_ops_t), "ops 结构尺寸自洽");
    C_CHECK(b.core.struct_size == (uint32_t)sizeof(stfs_win_core_t), "core 结构尺寸自洽");
    C_CHECK(b.core.ops == &b.ops, "core.ops 必须指向本绑定内的操作表");
    C_CHECK(b.ops.dir_enum != NULL && b.ops.volume_flush != NULL, "两个成员都必须被填上");
    /* 别名同一性：填进去的必须是**核心表的成员本体**（不是又一层 stub）。
     * 取表用的是**库入口**（不是 05 的包内快捷符号）⇒ 本用例不依赖 05 的包内头。 */
    {
        const stfs_api_v1_t *api = NULL;
        C_CHECK(stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api)
                == STFS_OK, "库入口取表应成功");
        C_CHECK(api != NULL && b.ops.dir_enum == api->dir_enum,
                "dir_enum 必须是核心表成员本体（同一性）");
        C_CHECK(api != NULL && b.ops.volume_flush == api->volume_flush,
                "volume_flush 必须是核心表成员本体（同一性）");
    }
    /* 握手取回的对端自报必须是包 05 的常量。 */
    C_CHECK(c_str_same(b.peer.vendor, "STFS"), "握手取回的 vendor 必须是包 05 的常量 StFS");
    C_CHECK(c_str_same(b.peer.build, "05-E1slice1"),
            "握手取回的 build 必须是包 05 的常量 05-E1slice1");
    printf("     握手：vendor=%s build=%s impl_caps=0x%llx\n",
           b.peer.vendor != NULL ? b.peer.vendor : "(NULL)",
           b.peer.build != NULL ? b.peer.build : "(NULL)",
           (unsigned long long)b.peer.impl_caps);

    /* 能力协商入口真的可用（AC-A0.7 的适配层半；证明 peer.impl_caps 不是零填充摆设）。
     * 判据本体要求"不区分大小写 + 保留原始大小写"两者兼备（`STFS_WIN_CASE_CAPS_REQUIRED`）；
     * **2026-12-09 更新（工单 #17）**：核心现在**已宣称** `STFS_CAP_CASE_PRESERVING`（名字按原始字节
     * 存取，40 有用例 `test_cap_case_preserving`），但仍**不宣称** `STFS_CAP_CASE_INSENSITIVE`
     * （名字层只折叠 ASCII A–Z，非 ASCII 会两套并存 ⇒ 部分实现，宣称完整属高报）。
     * ⇒ `require_case_caps(peer.impl_caps)` 仍必须**拒绝**（这正是 AC-A0.7 的"缺一即拒绝、
     * 不得降级挂载"），而"两者齐备"必须放行 —— 两条互为有牙对照。逐位表见 `verify/capability-bits.md`。 */
    C_CHECK(b.peer.impl_caps != 0u, "握手取回的 impl_caps 必须非零（真自报，非零填充）");
    C_CHECK(stfs_win_require_case_caps(b.peer.impl_caps) == STFS_ERR_NOT_SUPPORTED,
            "核心只报了保留位、未报大小写不敏感 ⇒ 必须拒绝挂载（缺一即拒绝，不得降级）");
    C_CHECK(stfs_win_require_case_caps(STFS_CAP_CASE_INSENSITIVE | STFS_CAP_CASE_PRESERVING)
            == STFS_OK, "两者齐备 ⇒ 判据放行（有牙对照）");
    C_CHECK(stfs_win_require_case_caps(0u) == STFS_ERR_NOT_SUPPORTED,
            "能力位全缺 ⇒ 不得降级挂载（拒绝）");
}

static void test_bound_ops_reach_core(void)
{
    stfs_win_ipc_binding_t b;
    stfs_dir_enum_options_t opts;
    stfs_dir_enum_result_t res;
    stfs_dir_entry_t entries[2];
    stfs_status_t rc;

    printf("---- A0-D：真使用（A0 生产路径 → 核心实现）----\n");
    b.struct_size = (uint32_t)sizeof(b);
    b.reserved0   = 0u;
    C_CHECK(stfs_win_ipc_attach_default((stfs_handle_t)0, &b) == STFS_OK, "绑定应成功");

    /* ④ `FlushFileBuffers` → volume_flush(sync = 1)：经绑定后的操作表到核心 40。 */
    rc = stfs_win_flush(&b.core);
    C_CHECK(rc == (stfs_status_t)(-23),
            "flush 必须得到包 40 的 STFS_ERR_INVALID_HANDLE（-23）⇒ 证明接到核心实现");
    C_CHECK(rc != STFS_ERR_NOT_READY, "flush 不得停在 NOT_READY（那就等于没接上）");
    printf("     stfs_win_flush(core)：rc=%d（期望 -23 = STFS_ERR_INVALID_HANDLE，来自包 40）\n",
           (int)rc);

    /* 目录遍历一步：同样必须穿到核心（无效句柄 ⇒ 核心安全拒绝，而不是 NOT_READY）。 */
    opts.struct_size   = (uint32_t)sizeof(opts);
    opts.reserved0     = 0u;
    opts.handle        = (stfs_handle_t)0;
    opts.filter        = 0u;
    opts.max_entries   = 2u;
    opts.want_subjects = 0u;
    opts.cursor        = NULL;
    res.struct_size    = (uint32_t)sizeof(res);
    res.entry_count    = 0u;
    res.affected_count = 0u;
    res.reserved0      = 0u;
    res.entries        = entries;
    res.affected       = NULL;

    rc = stfs_win_enum_step(&b.core, 0u, NULL, 2u, entries, &res);
    C_CHECK(rc == (stfs_status_t)(-23),
            "dir_enum 一步必须得到包 40 的 INVALID_HANDLE（-23）⇒ 证明接到核心实现");
    C_CHECK(rc != STFS_ERR_NOT_READY, "dir_enum 不得停在 NOT_READY（那就等于没接上）");
    printf("     stfs_win_enum_step(core)：rc=%d（期望 -23）\n", (int)rc);
}

static void test_attach_negatives(void)
{
    stfs_api_v1_t empty;   /* 表成员全 NULL 的假表（负对照夹具） */
    stfs_win_ipc_binding_t b;
    stfs_win_ipc_binding_t sentinel;
    uint32_t i;
    uint8_t *raw;

    printf("---- A0-D：负对照（注入契约的拒绝路径）----\n");

    /* 入参拒绝：解析器 / 出参 / 尺寸。 */
    C_CHECK(stfs_win_ipc_attach(NULL, (stfs_handle_t)0, &b) == STFS_ERR_INVALID_ARG,
            "query = NULL ⇒ 拒绝");
    b.struct_size = (uint32_t)sizeof(b);
    C_CHECK(stfs_win_ipc_attach(fake_query_abi_mismatch, (stfs_handle_t)0, NULL)
            == STFS_ERR_INVALID_ARG, "binding = NULL ⇒ 拒绝");
    b.struct_size = (uint32_t)sizeof(b) - 1u;
    C_CHECK(stfs_win_ipc_attach(fake_query_abi_mismatch, (stfs_handle_t)0, &b)
            == STFS_ERR_INVALID_ARG, "binding 尺寸不符 ⇒ 拒绝");

    /* 解析器报 ABI 不匹配 ⇒ **原样**返回，不翻译、不吞。 */
    b.struct_size = (uint32_t)sizeof(b);
    C_CHECK(stfs_win_ipc_attach(fake_query_abi_mismatch, (stfs_handle_t)0, &b)
            == STFS_ERR_ABI_MISMATCH, "解析器 ABI 不匹配 ⇒ 原样返回 ABI_MISMATCH");

    /* 表"结构对、成员空" ⇒ 拒绝，且 `binding` 一字不动（不留半张表）。 */
    raw = (uint8_t *)&empty;
    for (i = 0u; i < (uint32_t)sizeof(empty); i++) {
        raw[i] = 0u;
    }
    empty.struct_size = (uint32_t)sizeof(stfs_api_v1_t);
    empty.abi_major   = (uint32_t)STFS_ABI_MAJOR;
    empty.abi_minor   = (uint32_t)STFS_ABI_MINOR;
    g_fake_api = &empty;

    raw = (uint8_t *)&sentinel;
    for (i = 0u; i < (uint32_t)sizeof(sentinel); i++) {
        raw[i] = 0xABu;
    }
    b = sentinel;
    b.struct_size = (uint32_t)sizeof(b);
    C_CHECK(stfs_win_ipc_attach(fake_query_empty_members, (stfs_handle_t)0, &b)
            == STFS_ERR_ABI_MISMATCH, "表成员为空 ⇒ ABI_MISMATCH");
    C_CHECK(b.core.ops == sentinel.core.ops, "失败路径：core.ops 必须一字不动");
    C_CHECK(b.ops.dir_enum == sentinel.ops.dir_enum, "失败路径：ops.dir_enum 必须一字不动");
    C_CHECK(b.peer.vendor == sentinel.peer.vendor, "失败路径：peer 必须一字不动");

    /* 未绑定（ops = NULL）的 core ⇒ NOT_READY（与"接上了但核心拒绝"必须可区分）。 */
    {
        stfs_win_core_t unbound;
        unbound.struct_size = (uint32_t)sizeof(unbound);
        unbound.volume      = (stfs_handle_t)0;
        unbound.ops         = NULL;
        C_CHECK(stfs_win_flush(&unbound) == STFS_ERR_NOT_READY,
                "未注入操作表 ⇒ NOT_READY（负对照：与核心拒绝 -23 可区分）");
    }
}

int stfs_run_ipc_client_tests(int *out_checks, int *out_fails)
{
    c_checks = 0;
    c_fails = 0;

    test_attach_end_to_end();
    test_bound_ops_reach_core();
    test_attach_negatives();

    printf("[A0-AC-A0.1-E5] %s IPC 客户端：取表 + 填操作表 + 端到端到核心（生产接线）\n",
           c_fails == 0 ? "PASS" : "FAIL");
    if (out_checks != NULL) {
        *out_checks = c_checks;
    }
    if (out_fails != NULL) {
        *out_fails = c_fails;
    }
    return c_fails == 0 ? 0 : 1;
}
