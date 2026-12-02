/*
 * test_host.c — 包 05（API 装配层）· E5 切片 1：**生产取表者 + 使用者**的取证
 * ============================================================================
 * 对应审计责任项 **C-44**。改前：`stfs_query_interface` 唯一的非声明调用者是
 * `test_assembly.c`（测试），生产侧"取表者不存在"。改后：生产源 `assembly_host.c`
 * 通过 `stfs_ea_host_open()` 取表、`stfs_ea_host_serve()` 真使用。
 *
 * 本用例的牙在哪（不是橡皮图章）：
 *   ① 取表走的是**生产入口**（`stfs_ea_host_open`），拿到的是**同一张 const 装配表**；
 *   ② `STFS_EA_OP_LIBRARY_INFO` 经信封取回的 vendor/build 必须是**本包源码里的常量**
 *      （`STFS_EA_VENDOR` / `STFS_EA_BUILD`）—— 证明"派发真的落到了 05 的实现"；
 *   ③ `STFS_EA_OP_VOLUME_FLUSH` 用无效句柄 ⇒ 必须拿到**包 40 的**
 *      `STFS_ERR_INVALID_HANDLE`（`40-元数据引擎/ledger.c` 的卷句柄校验分支）
 *      —— 证明"信封真的穿到核心实现"，而不是本层 stub / 吞错误；
 *   ④ 负对照：NULL 出参 / 信封尺寸造假 / 未知操作码 / 缺出参 ⇒ 一律拒绝。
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
            "本服务端要派发的三个成员必须已装配");

    /* 负对照：出参缺失 ⇒ 拒绝，且不写哨兵。 */
    H_CHECK(stfs_ea_host_open(NULL) == STFS_ERR_INVALID_ARG, "host_open(NULL) ⇒ 拒绝");
    (void)sentinel;
}

static void test_host_library_info(void)
{
    stfs_ea_envelope_t env;
    stfs_library_info_t li;
    stfs_status_t rc;

    printf("---- E5：使用者·库信息（派发到表成员 info）----\n");
    env.struct_size = (uint32_t)sizeof(env);
    env.op          = (uint32_t)STFS_EA_OP_LIBRARY_INFO;
    env.handle      = STFS_HANDLE_INVALID;
    env.arg0        = 0u;
    env.reserved0   = 0u;
    env.in_opts     = NULL;
    env.out_enum    = NULL;
    env.out_info    = &li;
    env.status      = STFS_OK; /* 先放 OK：若服务端不回填，下面的断言反而抓不到"没干活" */

    rc = stfs_ea_host_serve(&env);
    H_CHECK(rc == STFS_OK, "LIBRARY_INFO 派发应成功");
    H_CHECK(env.status == rc, "服务端应把 status 回填成同一个值");
    H_CHECK(li.struct_size == (uint32_t)sizeof(stfs_library_info_t), "库信息结构尺寸自洽");
    H_CHECK(li.abi_major == (uint16_t)STFS_ABI_MAJOR, "库信息 abi_major 自洽");
    H_CHECK(str_same(li.vendor, STFS_EA_VENDOR),
            "vendor 必须是本包常量 STFS_EA_VENDOR（证明派发落到 05 实现）");
    H_CHECK(str_same(li.build, STFS_EA_BUILD),
            "build 必须是本包常量 STFS_EA_BUILD（证明派发落到 05 实现）");
    printf("     LIBRARY_INFO：vendor=%s build=%s api_version=%s\n",
           li.vendor != NULL ? li.vendor : "(NULL)",
           li.build != NULL ? li.build : "(NULL)",
           li.api_version != NULL ? li.api_version : "(NULL)");

    /* 负对照：缺出参 ⇒ 拒绝（不偷偷写 NULL 指针）。 */
    env.out_info = NULL;
    env.status = STFS_OK;
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "LIBRARY_INFO 缺出参 ⇒ 拒绝");
}

static void test_host_flush_reaches_core(void)
{
    stfs_ea_envelope_t env;
    stfs_status_t rc;
    stfs_status_t direct;

    printf("---- E5：使用者·卷刷新（信封必须穿到核心实现）----\n");
    env.struct_size = (uint32_t)sizeof(env);
    env.op          = (uint32_t)STFS_EA_OP_VOLUME_FLUSH;
    /* 无效句柄：40 的卷句柄**就是上下文指针**，故按 05 既有纪律用 NULL
     * （`test_assembly.c` 同款：传未对齐假地址是 UB）。 */
    env.handle      = (stfs_handle_t)0;
    env.arg0        = 1u; /* FlushFileBuffers 语义：要求落盘 */
    env.reserved0   = 0u;
    env.in_opts     = NULL;
    env.out_enum    = NULL;
    env.out_info    = NULL;
    env.status      = STFS_OK;

    rc = stfs_ea_host_serve(&env);
    H_CHECK(env.status == rc, "VOLUME_FLUSH：status 回填应与返回码一致");

    /* 直接调表成员作对照：信封路径必须**逐字**给出同一状态码
     * （谁在服务端把错误吞成 OK / 换成别的码，这条立刻红）。 */
    direct = stfs_ea_table()->volume_flush((stfs_handle_t)0, 1u);
    H_CHECK(rc == direct, "信封路径的状态码必须与直接调表成员逐字一致（不吞错误）");
    H_CHECK(rc == STFS_ERR_INVALID_HANDLE,
            "无效句柄必须得到包 40 的 STFS_ERR_INVALID_HANDLE（证明穿到核心实现）");
    printf("     VOLUME_FLUSH(handle=INVALID, sync=1)：rc=%d（期望 %d = STFS_ERR_INVALID_HANDLE）\n",
           (int)rc, (int)STFS_ERR_INVALID_HANDLE);
}

static void test_host_dir_enum(void)
{
    stfs_ea_envelope_t env;
    stfs_dir_enum_options_t opts;
    stfs_dir_enum_result_t res;
    stfs_dir_entry_t entries[2];
    stfs_status_t rc;

    printf("---- E5：使用者·目录枚举（派发到表成员 dir_enum）----\n");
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

    env.struct_size = (uint32_t)sizeof(env);
    env.op          = (uint32_t)STFS_EA_OP_DIR_ENUM;
    env.handle      = (stfs_handle_t)0;
    env.arg0        = 0u;
    env.reserved0   = 0u;
    env.in_opts     = &opts;
    env.out_enum    = &res;
    env.out_info    = NULL;
    env.status      = STFS_OK;

    rc = stfs_ea_host_serve(&env);
    H_CHECK(env.status == rc, "DIR_ENUM：status 回填应与返回码一致");
    H_CHECK(rc != STFS_OK, "无效句柄的目录枚举必须失败（核心安全拒绝）");
    printf("     DIR_ENUM(handle=INVALID)：rc=%d\n", (int)rc);

    /* 负对照：缺入参或出参 ⇒ 拒绝。 */
    env.in_opts = NULL;
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "DIR_ENUM 缺入参 ⇒ 拒绝");
    env.in_opts  = &opts;
    env.out_enum = NULL;
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "DIR_ENUM 缺出参 ⇒ 拒绝");
}

static void test_host_negatives(void)
{
    stfs_ea_envelope_t env;
    stfs_library_info_t li;

    printf("---- E5：负对照（信封自身的拒绝路径）----\n");
    H_CHECK(stfs_ea_host_serve(NULL) == STFS_ERR_INVALID_ARG, "env = NULL ⇒ 拒绝");

    env.struct_size = (uint32_t)sizeof(env) - 1u; /* 尺寸造假 */
    env.op          = (uint32_t)STFS_EA_OP_LIBRARY_INFO;
    env.handle      = STFS_HANDLE_INVALID;
    env.arg0        = 0u;
    env.reserved0   = 0u;
    env.in_opts     = NULL;
    env.out_enum    = NULL;
    env.out_info    = &li;
    env.status      = STFS_OK;
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_INVALID_ARG, "信封尺寸造假 ⇒ 拒绝");

    env.struct_size = (uint32_t)sizeof(env);
    env.op          = 0xDEADBEEFu; /* 未知操作码 */
    H_CHECK(stfs_ea_host_serve(&env) == STFS_ERR_NOT_SUPPORTED, "未知操作码 ⇒ NOT_SUPPORTED");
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
 *     ② fns==NULL ⇒ OK 且一个字节都不写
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
    fns.struct_size = (uint32_t)sizeof(stfs_host_alloc_fns_t);
    fns.reserved0 = 0u;
    fns.cookie = NULL;
    fns.alloc_clusters = ha_alloc;
    fns.free_clusters = ha_free;
    fns.now_ns = NULL;
    /* v1.23.0 尾部两个**可选**回报：必须显式置 NULL —— 不置就是栈垃圾，
     * 而 05 会把它们装成转发（转发里再判 NULL，但那是判"调用方给没给"，
     * 不是判"这个指针是不是垃圾"）。结构长字段时，所有夹具都要跟着清零。 */
    fns.space_used = NULL;
    fns.query_states = NULL;

    /* ② 不给通道 ⇒ OK 且不改存储 */
    H_CHECK(stfs_ea_host_alloc_install(store.raw, NULL, full) == STFS_OK, "fns=NULL ⇒ OK（只读挂载合法）");
    H_CHECK(ha_untouched(store.raw, (uint32_t)sizeof(store.raw)), "fns=NULL ⇒ 不写存储");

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
    H_CHECK(store.m.host.cookie == (void *)adapter, "host.cookie 指向调用方存储尾部");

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
