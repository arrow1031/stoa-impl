/*
 * test_host.c — 包 05（API 装配层）· E5 切片 1：**生产取表者 + 使用者**的取证
 * ============================================================================
 * 对应审计责任项 **C-44**。改前：`stfs_query_interface` 唯一的非声明调用者是
 * `test_assembly.c`（测试），生产侧"取表者不存在"。改后：生产源 `assembly_host.c`
 * 通过 `stfs_ea_host_open()` 取表、`stfs_ea_host_serve()` 真使用。
 *
 * ★ 2026-12-15（task-61 第二步 / O3 第一件）：信封的操作码已统一到契约的 `stfs_opcode_t`
 *   （74 值唯一码表），旧 3 值 `stfs_ea_op_t` 已删；`stfs_ea_host_serve()` 现在是
 *   `stfs_ea_dispatch()` 的第一个生产调用者。
 *
 * 本用例的牙在哪（不是橡皮图章）：
 *   ① 取表走的是**生产入口**（`stfs_ea_host_open`），拿到的是**同一张 const 装配表**；
 *   ② 库信息走函数表成员 `api->info`（契约 74 码里没有它），vendor/build 必须是**本包源码里的
 *      常量**（`STFS_EA_VENDOR` / `STFS_EA_BUILD`）—— 证明"真的落到了 05 的实现"；
 *   ③ `STFS_OP_VOLUME_FLUSH` / `STFS_OP_DIR_ENUM` 经信封 ⇒ 与直接调表成员**逐字同码**
 *      （无效句柄拿到包 40 的 `STFS_ERR_INVALID_HANDLE`）—— 证明"信封真的穿到核心实现"；
 *   ④ `STFS_OP_QUOTA_GET`（0x060C）经信封 ⇒ 40 的 `INVALID_HANDLE`，**不再是 -4**；
 *      未编组 WIRED 行 ⇒ -1、桩 ⇒ -4、哨兵 ⇒ -20、契约外码 ⇒ -20（三档不合并）；
 *   ⑤ 负对照：NULL / 信封尺寸造假 / 未知操作码 / 缺入参 / 缺出参 ⇒ 一律拒绝。
 *
 * 本文件**不带 `main`**（框架硬约定：一个测试二进制一个 main），
 * 由 `test/test_assembly.c` 的 main 调用并并入总汇总。
 */
#include "stfs_api_assembly.h"
#include "meta.h"   /* C5：直测装载入口需要 stfs_meta_context_t / host 回调面 */

#include <stdio.h>

static int h_checks = 0;
static int h_fails = 0;

#define H_CHECK(cond, what)                                              \
    do {                                                                 \
        h_checks++;                                                      \
        if (!(cond)) {                                                   \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));      \
            h_fails++;                                                   \
        }                                                                \
    } while (0)

/* 字符串逐字节比较：不引 `<string.h>`（本包测试既有纪律：只用 stdio）。 */
static int str_same(const char *a, const char *b)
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

static void test_host_open(void)
{
    const stfs_api_v1_t *api = NULL;
    const stfs_api_v1_t *sentinel = (const stfs_api_v1_t *)0x1;

    printf("---- E5：生产取表者（stfs_ea_host_open 走 stfs_query_interface）----\n");
    H_CHECK(stfs_ea_host_open(&api) == STFS_OK, "host_open 取表应成功");
    H_CHECK(api != NULL, "host_open 应写出表指针");
    /* 生产入口取到的必须是**同一张** const 装配表（不是副本、不是 NULL）。 */
    H_CHECK(api == stfs_ea_table(), "host_open 取到的表应与装配表同一（同一性）");
    H_CHECK(api->struct_size == (uint32_t)sizeof(stfs_api_v1_t), "表结构尺寸自洽");
    H_CHECK(api->info != NULL && api->volume_flush != NULL && api->dir_enum != NULL,
            "三支基线成员必须已装配（host_open 的最小门）");

    /* 负对照：出参缺失 ⇒ 拒绝，且不写哨兵。 */
    H_CHECK(stfs_ea_host_open(NULL) == STFS_ERR_INVALID_ARG, "host_open(NULL) ⇒ 拒绝");
    (void)sentinel;
}

static void test_host_library_info(void)
{
    const stfs_api_v1_t *api = NULL;
    stfs_library_info_t li;
    stfs_status_t rc;

    printf("---- E5：使用者·库信息（函数表成员 info；不是操作码）----\n");
    /* 库信息在契约 74 个操作码里没有对应码（stfs.h 的 STFS_OP_* 无 LIBRARY_INFO）⇒
     * 它走函数表成员 `api->info`（本层取表后直接调），不再占第二套码表的一个值。
     * 旧 STFS_EA_OP_LIBRARY_INFO 的等价验证改用这条路径。 */
    rc = stfs_ea_host_open(&api);
    H_CHECK(rc == STFS_OK && api != NULL, "host_open 取表应成功");
    li.struct_size = (uint32_t)sizeof(li);
    rc = api->info(&li);
    H_CHECK(rc == STFS_OK, "api->info 应成功");
    H_CHECK(li.struct_size == (uint32_t)sizeof(stfs_library_info_t), "库信息结构尺寸自洽");
    H_CHECK(li.abi_major == (uint16_t)STFS_ABI_MAJOR, "库信息 abi_major 自洽");
    H_CHECK(str_same(li.vendor, STFS_EA_VENDOR),
            "vendor 必须是本包常量 STFS_EA_VENDOR（证明派发落到 05 实现）");
    H_CHECK(str_same(li.build, STFS_EA_BUILD),
            "build 必须是本包常量 STFS_EA_BUILD（证明派发落到 05 实现）");
    printf("     LIBRARY_INFO(api->info)：vendor=%s build=%s api_version=%s\n",
           li.vendor != NULL ? li.vendor : "(NULL)",
           li.build != NULL ? li.build : "(NULL)",
           li.api_version != NULL ? li.api_version : "(NULL)");

    /* 负对照：缺出参 ⇒ 拒绝（不偷偷写 NULL 指针）。 */
    rc = api->info(NULL);
    H_CHECK(rc == STFS_ERR_INVALID_ARG, "info(NULL) ⇒ 拒绝");
}

static void env_zero(stfs_ea_envelope_t *env, uint32_t opcode)
{
    env->struct_size = (uint32_t)sizeof(*env);
    env->opcode      = opcode;
    env->volume      = STFS_HANDLE_INVALID;
    env->object      = STFS_HANDLE_INVALID;
    env->in          = NULL;
    env->out         = NULL;
    env->in_bytes    = 0u;
    env->out_bytes   = 0u;
    env->flags       = 0u;
    env->status      = STFS_OK;   /* 先放 OK：服务端不回填的话下面的断言抓得到 */
}

static void test_host_flush_reaches_core(void)
{
    stfs_ea_envelope_t env;
    stfs_status_t rc;
    stfs_status_t direct;

    printf("---- E5：使用者·卷刷新（信封 → 操作码平面 → 40，不吞错误）----\n");
    env_zero(&env, (uint32_t)STFS_OP_VOLUME_FLUSH);
    /* 无效句柄：40 的卷句柄**就是上下文指针**，故按 05 既有纪律用 NULL
     * （`test_assembly.c` 同款：传未对齐假地址是 UB）。 */
    env.volume = (stfs_handle_t)0;
    env.flags  = 1u; /* FlushFileBuffers 语义：要求落盘（VOLUME_FLUSH 的 bit0 = sync） */
    env.status = (stfs_status_t)77; /* 故意先放错值 */

    rc = stfs_ea_host_serve(&env);
    H_CHECK(env.status == rc, "VOLUME_FLUSH：status 回填应与返回码一致");

    /* 直接调表成员作对照：信封路径必须**逐字**给出同一状态码
     * （谁在服务端把错误吞成 OK / 换成别的码，这条立刻红）。 */
    direct = stfs_ea_table()->volume_flush((stfs_handle_t)0, 1u);
    H_CHECK(rc == direct, "信封路径的状态码必须与直接调表成员逐字一致（不吞错误）");
    H_CHECK(rc == STFS_ERR_INVALID_HANDLE,
            "无效句柄必须得到包 40 的 STFS_ERR_INVALID_HANDLE（证明穿到核心实现）");
    H_CHECK(rc != STFS_ERR_NOT_READY, "已编组的行经信封必须真到达落点（不是 -1 未编组）");
    printf("     VOLUME_FLUSH(volume=INVALID, sync=1)：rc=%d（期望 %d = STFS_ERR_INVALID_HANDLE）\n",
           (int)rc, (int)STFS_ERR_INVALID_HANDLE);
}

static void test_host_dir_enum(void)
{
    stfs_ea_envelope_t env;
    stfs_dir_enum_options_t opts;
    stfs_dir_enum_result_t res;
    stfs_dir_entry_t entries[2];
    stfs_status_t rc;
    stfs_status_t direct;

    printf("---- E5：使用者·目录枚举（信封 → 操作码平面 → ea_dir_enum）----\n");
    opts.struct_size   = (uint32_t)sizeof(opts);
    opts.reserved0     = 0u;
    opts.handle        = (stfs_handle_t)0; /* 无效句柄 ⇒ 核心安全拒绝 */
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

    env_zero(&env, (uint32_t)STFS_OP_DIR_ENUM);
    env.volume = (stfs_handle_t)0;
    env.in     = &opts;
    env.out    = &res;
    env.in_bytes  = (uint32_t)sizeof(opts);
    env.out_bytes = (uint32_t)sizeof(res);

    rc = stfs_ea_host_serve(&env);
    H_CHECK(env.status == rc, "DIR_ENUM：status 回填应与返回码一致");
    H_CHECK(rc != STFS_OK, "无效句柄的目录枚举必须失败（核心安全拒绝）");
    direct = stfs_ea_table()->dir_enum(&opts, &res);
    H_CHECK(rc == direct, "信封路径必须与直接调表成员逐字同码（不吞错误、不改语义）");
    printf("     DIR_ENUM(handle=INVALID)：rc=%d\n", (int)rc);

    /* 负对照：缺入参 ⇒ 拒绝（ea_dir_enum 的 opts==NULL 分支：-20）。 */
    env.in = NULL;
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "DIR_ENUM 缺入参 ⇒ 拒绝");
    /* 缺出参：与直接调表成员同码（由落点判，不由信封另定一套）。 */
    env.in  = &opts;
    env.out = NULL;
    H_CHECK(stfs_ea_host_serve(&env) == stfs_ea_table()->dir_enum(&opts, NULL),
            "DIR_ENUM 缺出参 ⇒ 与落点同码（信封不另定口径）");
    H_CHECK(env.status == stfs_ea_table()->dir_enum(&opts, NULL),
            "DIR_ENUM 缺出参 ⇒ status 回填同一个码");
}

/* task-61 第二步 / O3：信封就是操作码平面的生产入口 —— 按码派发到 74 行注册表。
 * 这一段的牙：
 *   ① 已编组行（QUOTA_GET 0x060C 等）用合法信封必须到达真实落点：拿到 40 的
 *      STFS_ERR_INVALID_HANDLE(-23) 而不是 -1（未编组）/ -4（未知码）；
 *      —— 验收里 `probe_min --serve 0x060C` 不再是 rc=-4 就是这一条；
 *   ② 未编组的 WIRED 行（如 TXN_BEGIN 0x0401）拿到 -1（不是旧三值码表的 -4）⇒ 证明
 *      走的是操作码平面而不是老 switch；
 *   ③ 桩行（TXN_COMMIT 0x0402）拿 -4、哨兵（0x0000）拿 -20、契约外的码（0xDEADBEEF）
 *      拿 -20 —— 三档码不合并，且 envelope 不替平面改写任何码；
 *   ④ status 回填 = 返回码（每个分支都验）。 */
static void test_host_opcode_plane(void)
{
    stfs_ea_envelope_t env;
    stfs_quota_t quota;
    stfs_status_t rc;
    uint32_t i;
    static const struct { uint32_t op; stfs_status_t want; const char *why; } cases[] = {
        { (uint32_t)STFS_OP_QUOTA_GET, STFS_ERR_INVALID_HANDLE,
          "已编组 O3_DIRECT 行 → 落点（无效卷 ⇒ 40 的 INVALID_HANDLE）" },
        { (uint32_t)STFS_OP_TXN_BEGIN, STFS_ERR_NOT_READY,
          "未编组的 WIRED 行 → -1（不是旧三值码表的 -4）" },
        { (uint32_t)STFS_OP_TXN_COMMIT, STFS_ERR_NOT_SUPPORTED, "STUB 行 → -4" },
        { (uint32_t)STFS_OP_NONE, STFS_ERR_INVALID_ARG, "哨兵 0x0000 → -20" },
        { 0xDEADBEEFu, STFS_ERR_INVALID_ARG, "契约外的码 → -20（不是 -4）" }
    };

    printf("---- task-61：信封 = 操作码平面的生产入口（按 stfs_opcode_t 派发）----\n");
    for (i = 0u; i < (uint32_t)(sizeof(cases) / sizeof(cases[0])); i++) {
        env_zero(&env, cases[i].op);
        env.volume = (stfs_handle_t)0;
        if (cases[i].op == (uint32_t)STFS_OP_QUOTA_GET) {
            quota.struct_size = (uint32_t)sizeof(quota);
            env.in  = NULL;         /* subject = NULL：quota_get 先判 ctx，回 INVALID_HANDLE */
            env.out = &quota;
            env.out_bytes = (uint32_t)sizeof(quota);
        }
        rc = stfs_ea_host_serve(&env);
        H_CHECK(rc == cases[i].want, cases[i].why);
        H_CHECK(env.status == rc, "信封 status 必须回填为同一个返回码");
        printf("     serve(0x%04X) = %d（期望 %d） %s\n", (unsigned)cases[i].op,
               (int)rc, (int)cases[i].want, cases[i].why);
    }
    /* 旧三值码表的值（1/2/3）不是 stfs_opcode_t 的任何一个登记码（0x0101 起）⇒
     * 按操作码平面口径一律 -20（"契约里没有这个码"），不再有第二套解释。 */
    env_zero(&env, 2u);
    rc = stfs_ea_host_serve(&env);
    H_CHECK(rc == STFS_ERR_INVALID_ARG, "旧 stfs_ea_op_t 的值 2 已退役：按未登记码 ⇒ -20");
    printf("     serve(0x0002 旧 VOLUME_FLUSH 值) = %d（期望 -20）\n", (int)rc);
}

static void test_host_negatives(void)
{
    stfs_ea_envelope_t env;

    printf("---- E5：负对照（信封自身的拒绝路径）----\n");
    H_CHECK(stfs_ea_host_serve(NULL) == STFS_ERR_INVALID_ARG, "env = NULL ⇒ 拒绝");

    env_zero(&env, (uint32_t)STFS_OP_VOLUME_FLUSH);
    env.struct_size = (uint32_t)sizeof(env) - 1u; /* 尺寸造假 */
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "信封尺寸造假 ⇒ 拒绝");
    H_CHECK(env.status == STFS_OK, "尺寸造假时服务端不写出参（status 不动）");

    env_zero(&env, 0xDEADBEEFu); /* 未知操作码（契约 74 码之外） */
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "未知操作码 ⇒ INVALID_ARG（操作码平面口径）");
    H_CHECK(env.status == STFS_ERR_INVALID_ARG, "未知操作码 ⇒ status 回填 -20");
}




static stfs_status_t ha_alloc(void *cookie, uint32_t count, uint32_t purpose, stfs_cluster_t *o)
{
    (void)cookie; (void)count; (void)purpose;
    if (o != NULL) { *o = 0ull; }
    return STFS_ERR_NOT_SUPPORTED;
}
static stfs_status_t ha_free(void *cookie, stfs_cluster_t c, uint32_t count)
{
    (void)cookie; (void)c; (void)count;
    return STFS_ERR_NOT_SUPPORTED;
}
/** v1.23.0：两个可选回报的夹具（返回**固定哨兵**，用来证明"转发真的到达调用方"）。 */

/* task-152 L4：近放置通道的宿主替身（记录收到的参数，回填 adopted/簇号）。 */
static uint64_t g_ha_near_calls;
static uint64_t g_ha_near_seen_near;
static uint64_t g_ha_near_seen_maxd;
static uint8_t  g_ha_near_adopted;
static stfs_status_t ha_alloc_near(void *cookie, uint32_t count, uint32_t purpose,
                                   stfs_cluster_t near_cluster, uint64_t max_distance,
                                   stfs_cluster_t *out_cluster, uint8_t *out_adopted)
{
    (void)cookie; (void)count; (void)purpose;
    g_ha_near_calls += 1u;
    g_ha_near_seen_near = (uint64_t)near_cluster;
    g_ha_near_seen_maxd = max_distance;
    if (out_cluster != NULL) { *out_cluster = (stfs_cluster_t)4242u; }
    if (out_adopted != NULL) { *out_adopted = g_ha_near_adopted; }
    return STFS_OK;
}
static stfs_status_t ha_space_used(void *cookie, uint64_t *out_used, uint64_t *out_emg)
{
    (void)cookie;
    if (out_used != NULL) { *out_used = 0x1111u; }
    if (out_emg != NULL) { *out_emg = 0x2222u; }
    return STFS_OK;
}
static stfs_status_t ha_query_states(void *cookie, uint64_t first, uint32_t count, uint8_t *out)
{
    (void)cookie; (void)first;
    if (out != NULL && count >= 2u) { out[0] = 0u; out[1] = 2u; }
    return STFS_OK;
}

static int ha_untouched(const unsigned char *p, uint32_t n2)
{
    uint32_t i;
    for (i = 0u; i < n2; i++) { if (p[i] != 0xA5u) { return 0; } }
    return 1;
}

/* ---- C5：写路径宿主分配回调通道（API v1.6.0 / MINOR）------------------------
 * 直测 `stfs_ea_host_alloc_install`（与 `ea_volume_open` 共用同一份判据；**完全不碰设备**）。
 * 牙：① 完整通道 ⇒ 真装载（适配器已写入 + 40 的 host 三回调已接 + cookie 指向调用方存储尾部）
 *     ② fns==NULL ⇒ OK；40 的 host 面清成「未接通道」（struct_size 保留）、适配器 fns 置 NULL
 *     ③ 缺 alloc / 缺 free / struct_size 不足 / ctx_size 装不下适配器 / 边界差一字节
 *        ⇒ INVALID_ARG 且一个字节都不写（0xA5 哨兵逐字节验） */
typedef union ha_store_u {
    stfs_meta_context_t m;
    unsigned char raw[sizeof(stfs_meta_context_t) + 64u];
} ha_store_t;

static void test_host_alloc_channel(void)
{
    static ha_store_t store;
    stfs_host_alloc_fns_t fns;
    stfs_host_alloc_fns_t bad;
    unsigned char *adapter = store.raw + sizeof(stfs_meta_context_t);
    /* 尺寸走 05 的**单一推导点**（别自己 sizeof 相加：布局是 05 的实现细节，
     * 各自硬编码一次就会漂 —— 今晚已有四次「按尺寸猜」的假红假绿）。 */
    const uint32_t full = stfs_ea_main_bytes();
    uint32_t i;

    printf("---- C5：写路径宿主分配回调通道（API v1.6.0）----\n");
    for (i = 0u; i < (uint32_t)sizeof(store.raw); i++) { store.raw[i] = 0xA5u; }
    /* 结构每加一个字段，逐字段赋值的夹具就会留一个**栈垃圾**指针（05 会照着装转发）⇒
     * task-152 L4 起改成先整体清零再填要用到的字段：这条纪律比逐字段更抗漂。 */
    memset(&fns, 0, sizeof(fns));
    fns.struct_size = (uint32_t)sizeof(stfs_host_alloc_fns_t);
    fns.cookie = NULL;
    fns.alloc_clusters = ha_alloc;
    fns.free_clusters = ha_free;
    /* v1.23.0 尾部两个**可选**回报：必须显式置 NULL —— 不置就是栈垃圾，
     * 而 05 会把它们装成转发（转发里再判 NULL，但那是判"调用方给没给"，
     * 不是判"这个指针是不是垃圾"）。结构长字段时，所有夹具都要跟着清零。 */
    fns.space_used = NULL;
    fns.query_states = NULL;

    /* ② 不给通道 ⇒ OK；host 面必须清成「未接通道」（struct_size 保留），适配器 fns 置 NULL。
     *   旧口径是「一个字节都不写」，2026-12-15 改：同一块存储上二次 open（可写首开失败 ⇒
     *   降级重开）时，上一次 install 的 now_ns/cookie 必须被擦掉 —— 否则 40 租约段调
     *   host.now_ns(cookie) → ea_ha_now_ns → hac->fns==NULL → 读 [NULL+0x20] ⇒ 0xC0000005
     *   （958 驱动蓝屏实测）。见 footprint_sink.c stfs_ea_host_alloc_install 注释。 */
    H_CHECK(stfs_ea_host_alloc_install(store.raw, NULL, full) == STFS_OK, "fns=NULL ⇒ OK（只读挂载合法）");
    H_CHECK(store.m.host.struct_size == (uint32_t)sizeof(stfs_meta_host_fns_t),
            "fns=NULL ⇒ host.struct_size 保留");
    H_CHECK(store.m.host.cookie == NULL && store.m.host.alloc_clusters == NULL &&
            store.m.host.free_clusters == NULL && store.m.host.now_ns == NULL &&
            store.m.host.space_used == NULL && store.m.host.query_states == NULL &&
            store.m.host.release_cooled == NULL,
            "fns=NULL ⇒ host 面清空（不残留上一次的指针）");
    H_CHECK(adapter[0] == 0u && adapter[1] == 0u && adapter[2] == 0u && adapter[3] == 0u &&
            adapter[4] == 0u && adapter[5] == 0u && adapter[6] == 0u && adapter[7] == 0u,
            "fns=NULL ⇒ 适配器 fns 置 NULL");
    /* 「被拒 ⇒ 一个字节都不写」的契约仍然要验 ⇒ 重新铺 0xA5 哨兵再做 ③ */
    for (i = 0u; i < (uint32_t)sizeof(store.raw); i++) { store.raw[i] = 0xA5u; }

    /* ③ 四条 fail-closed + 边界 */
    bad = fns; bad.alloc_clusters = NULL;
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &bad, full) == STFS_ERR_INVALID_ARG, "缺 alloc ⇒ INVALID_ARG");
    bad = fns; bad.free_clusters = NULL;
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &bad, full) == STFS_ERR_INVALID_ARG, "缺 free ⇒ INVALID_ARG");
    bad = fns; bad.struct_size = 0u;
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &bad, full) == STFS_ERR_INVALID_ARG, "struct_size 不足 ⇒ INVALID_ARG");
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, (uint32_t)sizeof(stfs_meta_context_t)) == STFS_ERR_INVALID_ARG, "ctx_size 装不下适配器 ⇒ INVALID_ARG");
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, full - 1u) == STFS_ERR_INVALID_ARG, "ctx_size 差一字节 ⇒ INVALID_ARG（边界）");
    H_CHECK(ha_untouched(store.raw, (uint32_t)sizeof(store.raw)), "四条被拒 ⇒ 一个字节都没写");

    /* ① 完整通道 ⇒ 真装载 */
    H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, full) == STFS_OK, "完整通道 ⇒ OK");
    H_CHECK(!ha_untouched(adapter, 8u), "完整通道 ⇒ 适配器已写入调用方存储尾部");
    H_CHECK(store.m.host.alloc_clusters != NULL && store.m.host.free_clusters != NULL, "40 的 host 回调面已装载");

    /* task-152 L4：**近放置**通道的装载与转发（place_hint 的最后一跳）。
     * 判据三条：
     *   ① 给了 `alloc_clusters_near` ⇒ 40 的 host 面被装成**转发**（不是直接把宿主指针塞进去：
     *      契约侧的 cookie 是宿主自己的，40 侧的 cookie 是适配器块 —— 塞错就是把
     *      `ea_host_alloc_ctx_t *` 递给期望 `STFS_WIN_DEV *` 的回调，蓝屏级错误）；
     *   ② 调用转发 ⇒ 宿主拿到**原样**的 near/max_distance，`*out_adopted` 由宿主回填；
     *   ③ 不给（NULL）⇒ 40 的 host 面保持 NULL（40 据此记「未采纳」并退回 alloc_clusters）。 */
    {
        stfs_cluster_t c = 0u;
        uint8_t        adopted = 9u;

        memset(&fns, 0, sizeof(fns));
        fns.struct_size        = (uint32_t)sizeof(stfs_host_alloc_fns_t);
        fns.alloc_clusters     = ha_alloc;
        fns.free_clusters      = ha_free;
        fns.alloc_clusters_near = ha_alloc_near;
        H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, full) == STFS_OK,
                "近放置：完整通道 ⇒ OK");
        H_CHECK(store.m.host.alloc_clusters_near != NULL,
                "近放置：40 的 host 面装上了转发");
        g_ha_near_seen_near = 0u;
        g_ha_near_seen_maxd = 0u;
        g_ha_near_adopted   = 1u;
        H_CHECK(store.m.host.alloc_clusters_near(store.m.host.cookie, 3u, 0u,
                                                 (stfs_cluster_t)777u, 64ull, &c, &adopted) == STFS_OK,
                "近放置：转发调用成功");
        H_CHECK(g_ha_near_calls == 1u, "近放置：宿主回调被调一次（cookie 拆包对）");
        H_CHECK(g_ha_near_seen_near == 777u && g_ha_near_seen_maxd == 64u,
                "近放置：near / max_distance 原样到达宿主");
        H_CHECK(adopted == 1u && c == 4242u, "近放置：adopted 与簇号由宿主回填、原样上浮");

        memset(&fns, 0, sizeof(fns));
        fns.struct_size    = (uint32_t)sizeof(stfs_host_alloc_fns_t);
        fns.alloc_clusters = ha_alloc;
        fns.free_clusters  = ha_free;
        H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, full) == STFS_OK,
                "近放置：不给近通道 ⇒ OK");
        H_CHECK(store.m.host.alloc_clusters_near == NULL,
                "近放置：NULL ⇒ 40 的 host 面保持 NULL（40 记未采纳、退回旧通道）");
    }
    H_CHECK(store.m.host.cookie == (void *)adapter, "host.cookie 指向调用方存储尾部");
    /* ④ 同一块存储「先装后不装」：host 面必须清空 —— 958 蓝屏的形状（防回归）。
     *   驱动：可写首开(host_alloc) 失败 ⇒ 降级重开(host_alloc=NULL) ⇒ 40 租约段调
     *   host.now_ns(cookie) → ea_ha_now_ns → hac->fns==NULL ⇒ 0xC0000005。 */
    H_CHECK(stfs_ea_host_alloc_install(store.raw, NULL, full) == STFS_OK, "二次调用给 NULL ⇒ OK");
    H_CHECK(store.m.host.now_ns == NULL && store.m.host.cookie == NULL &&
            store.m.host.alloc_clusters == NULL && store.m.host.free_clusters == NULL,
            "二次调用给 NULL ⇒ 上一次 install 的 now_ns/cookie/alloc 不残留（否则解引用 NULL fns）");

    /* ---- v1.23.0：尾部两个可选回报的**兼容口径** + 转发真的到达调用方 ----------
     * 为什么要单独测：这两个回调是"加性字段"，最容易犯的错是**要求调用方必须给到最新尺寸**
     * （那会把加字段变成破坏性变更），或者装了转发但转发没判 NULL（垃圾指针）。
     * 四条：① 旧尺寸（只到 now_ns）⇒ 接受，且**不装**转发（40 看到 NULL = 不知道）；
     *      ② 比下限少 1 字节 ⇒ 拒；③ 给全 ⇒ 装；④ 真调一次 ⇒ 到达调用方的回调。 */
    {
        stfs_host_alloc_fns_t old_fns = fns;
        uint64_t used = 0u, emg = 0u;
        uint8_t states[2] = { 0xEEu, 0xEEu };

        old_fns.struct_size = STFS_HOST_ALLOC_FNS_MIN_BYTES;   /* 旧调用方的自述 */
        old_fns.space_used = NULL;
        old_fns.query_states = NULL;
        H_CHECK(stfs_ea_host_alloc_install(store.raw, &old_fns, full) == STFS_OK,
                "旧 struct_size（只到 now_ns）⇒ 接受（加性字段不许变成破坏性变更）");
        H_CHECK(store.m.host.space_used == NULL && store.m.host.query_states == NULL,
                "旧 struct_size ⇒ 不装尾部转发（40 看到 NULL = 如实不知道）");

        old_fns.struct_size = STFS_HOST_ALLOC_FNS_MIN_BYTES - 1u;
        H_CHECK(stfs_ea_host_alloc_install(store.raw, &old_fns, full) == STFS_ERR_INVALID_ARG,
                "比下限少 1 字节 ⇒ INVALID_ARG（边界）");

        /* ③④ 给全 + 装上 + 转发真的到达调用方 */
        fns.space_used = ha_space_used;
        fns.query_states = ha_query_states;
        H_CHECK(stfs_ea_host_alloc_install(store.raw, &fns, full) == STFS_OK, "给全 ⇒ OK");
        H_CHECK(store.m.host.space_used != NULL && store.m.host.query_states != NULL,
                "给全 ⇒ 两个转发都装上");
        H_CHECK(store.m.host.space_used(store.m.host.cookie, &used, &emg) == STFS_OK,
                "转发真的到达调用方的 space_used");
        H_CHECK(used == 0x1111u && emg == 0x2222u, "转发透传调用方填的值（不是 0、不是猜的）");
        H_CHECK(store.m.host.query_states(store.m.host.cookie, 7u, 2u, states) == STFS_OK,
                "转发真的到达调用方的 query_states");
        H_CHECK(states[0] == 0u && states[1] == 2u, "逐簇状态原样透传（FREE/USED）");
    }
}

int stfs_run_host_tests(int *out_checks, int *out_fails)
{
    h_checks = 0;
    h_fails = 0;

    test_host_open();
    test_host_library_info();
    test_host_flush_reaches_core();
    test_host_dir_enum();
    test_host_opcode_plane();
    test_host_negatives();
    test_host_alloc_channel();
    /* C5：直测装载入口（不碰设备；正面端到端见 tools 探针） */

    printf("[05-E5] %s 生产取表者 + 使用者（信封派发到真实表成员）\n",
           h_fails == 0 ? "PASS" : "FAIL");
    if (out_checks != NULL) {
        *out_checks = h_checks;
    }
    if (out_fails != NULL) {
        *out_fails = h_fails;
    }
    return h_fails == 0 ? 0 : 1;
}
