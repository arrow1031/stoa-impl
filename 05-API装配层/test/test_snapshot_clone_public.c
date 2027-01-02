/*
 * test_snapshot_clone_public.c — 包 05 · task-51（I5）快照克隆的公开面消费者判据
 * ============================================================================
 * 判据（ai/驱动侧消费者走的是同一条公开表路：`api->snapshot_clone` =
 *   `assembly.c` 的 `ea_snapshot_clone` 薄适配器 → 40 的 `stfs_meta_snapshot_clone`）：
 *   ① 经 `stfs_query_interface` 取表；`snapshot_clone` 非 NULL（表内无 NULL 桩口径）。
 *   ② 真卷：`snapshot_create` 建快照 → `snapshot_clone(FULL)` 成功（basis_points=10000，
 *      done_items==total_items>0，且子卷数 +1）。
 *   ③ COW 如实拒绝：`snapshot_clone(COW)` == STFS_ERR_NOT_SUPPORTED(-4)，子卷数不变
 *      （本版无引用计数，不许静默共享）。
 *   ④ 负对照：未知快照 id ⇒ NOT_FOUND；非法 mode ⇒ INVALID_ARG；空目标名 ⇒ NAME_INVALID。
 *
 * 为什么不在这里读回：视图挂载（`opts.subvol`）是 40 的挂载路由，工具侧端到端
 *   （`verify/clone_consumer_e2e.py`：FULL 克隆子卷 `--subvol N getfile` 逐字节一致）
 *   与 40 套件 `test_main.c:7930` 已覆盖；本文件只钉住 05 适配器这条消费者路。
 *
 * 不带 main：由 `test/test_assembly.c` 的 main 调用（框架硬约定）。
 * ========================================================================== */
#include "stfs_api_assembly.h"
#include "stfs_mountable.h"
#include <stdio.h>
#include <string.h>

static int sc_checks;
static int sc_fails;

#define SC_CHECK(cond, what)                                               \
    do {                                                                   \
        sc_checks++;                                                       \
        if (!(cond)) {                                                     \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));       \
            sc_fails++;                                                    \
        }                                                                  \
    } while (0)

static union {
    stfs_meta_context_t align8;
    uint8_t             raw[4u << 20];
} sc_ctx;

static void test_snapshot_clone_public(void)
{
    SC_CHECK(stfs_ea_main_bytes() <= (uint32_t)sizeof(sc_ctx.raw), "H-16: sc_ctx.raw >= stfs_ea_main_bytes()");
    const stfs_api_v1_t *api = NULL;
    stfs_mnt_t m;
    stfs_handle_t vol = STFS_HANDLE_INVALID;
    stfs_snapshot_id_t sid = 0u;
    stfs_snapshot_id_t ids[8];
    stfs_subvol_id_t svids[8];
    uint32_t n, n_after;
    stfs_progress_t prog;
    stfs_status_t rc;

    printf("-- task-51/I5：snapshot_clone 经公开表调用（FULL 成功 / COW 如实拒） --\n");
    memset(&m, 0, sizeof(m));
    memset(ids, 0, sizeof(ids));
    memset(svids, 0, sizeof(svids));

    rc = stfs_query_interface((uint16_t)STFS_ABI_MAJOR, (uint16_t)STFS_ABI_MINOR, &api);
    SC_CHECK(rc == STFS_OK && api != NULL, "公开面取表（stfs_query_interface）成功");
    if (api == NULL) { return; }
    SC_CHECK(api->snapshot_clone != NULL, "公开表 snapshot_clone 非 NULL");
    SC_CHECK(api->snapshot_create != NULL && api->subvol_list != NULL,
             "公开表 snapshot_create / subvol_list 非 NULL");
    if (api->snapshot_clone == NULL || api->snapshot_create == NULL || api->subvol_list == NULL) {
        return;
    }

    rc = stfs_mnt_init(&m, 262144u, 4096u, (void *)sc_ctx.raw, (uint32_t)sizeof(sc_ctx.raw));
    SC_CHECK(rc == STFS_OK, "夹具建卷");
    if (rc == STFS_OK) {
        SC_CHECK(stfs_mnt_format(&m, "scl", 40u, 41u) == STFS_OK, "夹具写总账");
        SC_CHECK(stfs_mnt_mount(&m, STFS_META_OPEN_INIT_TABLES) == STFS_OK, "夹具挂载");
        vol = stfs_mnt_volume(&m);
        SC_CHECK(vol != STFS_HANDLE_INVALID, "挂载后拿到卷句柄");
    }
    if (vol == STFS_HANDLE_INVALID) { return; }

    n = 8u;
    SC_CHECK(api->subvol_list(vol, svids, &n) == STFS_OK && n == 0u,
             "克隆前子卷数 = 0");

    rc = api->snapshot_create(vol, "snap1", 0u, 0u, 0u, &sid);
    SC_CHECK(rc == STFS_OK && sid != 0u, "公开表：snapshot_create 成功且 id 非 0");
    n = 8u;
    SC_CHECK(api->snapshot_list(vol, ids, &n) == STFS_OK && n == 1u && ids[0] == sid,
             "公开表：snapshot_list 列出刚建的快照");

    memset(&prog, 0, sizeof(prog));
    prog.struct_size = (uint32_t)sizeof(prog);
    rc = api->snapshot_clone(vol, sid, "clone1", (uint32_t)STFS_CLONE_FULL, &prog);
    SC_CHECK(rc == STFS_OK, "公开表：snapshot_clone(FULL) rc=OK（05 适配器 → 40）");
    SC_CHECK(prog.basis_points == 10000u && prog.total_items > 0u &&
             prog.done_items == prog.total_items,
             "FULL 克隆进度：basis_points=10000 且 done_items==total_items>0");
    n = 8u;
    SC_CHECK(api->subvol_list(vol, svids, &n) == STFS_OK && n == 1u,
             "FULL 克隆后子卷数 = 1");

    /* COW：40 在任何状态改动前拒 -4；子卷数必须仍为 1（不留半个子卷）。 */
    n_after = 8u;
    rc = api->snapshot_clone(vol, sid, "cow1", (uint32_t)STFS_CLONE_COW, &prog);
    SC_CHECK(rc == STFS_ERR_NOT_SUPPORTED,
             "公开表：snapshot_clone(COW) == STFS_ERR_NOT_SUPPORTED(-4)（如实拒）");
    SC_CHECK(api->subvol_list(vol, svids, &n_after) == STFS_OK && n_after == 1u,
             "COW 被拒后子卷数仍 = 1（不留半个子卷）");

    /* 负对照：坏入参不静默落成功。 */
    rc = api->snapshot_clone(vol, 0xDEADBEEFull, "x", (uint32_t)STFS_CLONE_FULL, &prog);
    SC_CHECK(rc == STFS_ERR_NOT_FOUND, "未知快照 id ⇒ NOT_FOUND");
    rc = api->snapshot_clone(vol, sid, "x", 7u, &prog);
    SC_CHECK(rc == STFS_ERR_INVALID_ARG, "非法 mode ⇒ INVALID_ARG");
    rc = api->snapshot_clone(vol, sid, "", (uint32_t)STFS_CLONE_FULL, &prog);
    SC_CHECK(rc == STFS_ERR_NAME_INVALID, "空目标子卷名 ⇒ NAME_INVALID");

    stfs_mnt_release(&m);
}

int stfs_run_snapshot_clone_public_tests(int *out_checks, int *out_fails)
{
    sc_checks = 0;
    sc_fails = 0;
    test_snapshot_clone_public();
    printf("[05-CLONE51] %s snapshot_clone 公开面（FULL 成功 / COW 如实拒），检查 %d 项，失败 %d 项\n",
           sc_fails == 0 ? "PASS" : "FAIL", sc_checks, sc_fails);
    if (out_checks != NULL) { *out_checks = sc_checks; }
    if (out_fails != NULL) { *out_fails = sc_fails; }
    return sc_fails == 0 ? 0 : 1;
}
