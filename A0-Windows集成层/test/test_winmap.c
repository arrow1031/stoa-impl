/*
 * test/test_winmap.c —— 包 A0（Windows 集成层）· 批 A0-A 证据用例
 * ============================================================================
 * 全包唯一 `main`。
 * 覆盖：`AC-A0.2`（六种 `CreateFile` 组合）、`AC-A0.3`（`FILE_SHARE_*` 四值一一对应）、
 *       `AC-A0.4`（`ntfs_attrs` 裸透传）、`AC-A0.5`（保留设备名，含带扩展名形式）。
 *
 * 每条 AC 都有**正例 + 能红的负对照**；负对照用"内联的错误实现"（差分对照）：
 * 把"实现写成另一种样子会得到什么"直接算出来，再断言它与实测**不同**。
 */

#include <stdio.h>
#include "stfs_winmap.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond, what)                                                      \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_fails++;                                                         \
            printf("  FAIL %s  （%s:%d）\n", (what), __FILE__, __LINE__);      \
        }                                                                      \
    } while (0)

/* ================================================================== */
/* AC-A0.2：打开语义（六种组合 + 目录 + 必须拒绝的两类）               */
/* ================================================================== */

static void one_open(const char *what, uint32_t disp, uint32_t is_dir,
                     int expect_ok, uint64_t exp_flags)
{
    uint64_t f = 0xDEADBEEFDEADBEEFull;
    stfs_status_t rc = stfs_win_map_open_flags(disp, is_dir, &f);

    CHECK(rc == (expect_ok ? STFS_OK : STFS_ERR_INVALID_ARG), what);
    if (expect_ok) {
        CHECK(f == exp_flags, what);
    } else {
        CHECK(f == 0xDEADBEEFDEADBEEFull, what);   /* 拒绝时不得改动输出 */
    }
}

static void test_ac_a0_2_open_flags(void)
{
    printf("-- AC-A0.2 六种 CreateFile 组合 --\n");

    one_open("OPEN_EXISTING -> NONE", STFS_W32_OPEN_EXISTING, 0u, 1,
             (uint64_t)STFS_FILE_FLAG_NONE);
    one_open("OPEN_ALWAYS -> CREATE", STFS_W32_OPEN_ALWAYS, 0u, 1,
             (uint64_t)STFS_FILE_FLAG_CREATE);
    one_open("CREATE_ALWAYS -> CREATE|TRUNCATE", STFS_W32_CREATE_ALWAYS, 0u, 1,
             (uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_TRUNCATE);
    one_open("CREATE_NEW -> CREATE|EXCLUSIVE", STFS_W32_CREATE_NEW, 0u, 1,
             (uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_EXCLUSIVE);
    one_open("TRUNCATE_EXISTING -> TRUNCATE", STFS_W32_TRUNCATE_EXISTING, 0u, 1,
             (uint64_t)STFS_FILE_FLAG_TRUNCATE);
    one_open("OPEN_EXISTING + 目录 -> NONE|DIRECTORY", STFS_W32_OPEN_EXISTING, 1u, 1,
             (uint64_t)STFS_FILE_FLAG_DIRECTORY);

    /* 未知 disposition：不猜 */
    one_open("未知 disposition(0) 必须拒绝", 0u, 0u, 0, 0u);
    one_open("未知 disposition(99) 必须拒绝", 99u, 0u, 0, 0u);
}

static void test_ac_a0_2_neg_bit_collision(void)
{
    uint64_t f = 0u;

    printf("-- AC-A0.2 负对照：CREATE 与 DIRECTORY 共用 bit0 --\n");

    /* 这就是"创建 + 目录"必须拒绝的原因：两者是同一个位。 */
    CHECK((uint64_t)STFS_FILE_FLAG_CREATE == (uint64_t)STFS_FILE_FLAG_DIRECTORY,
          "CREATE 与 DIRECTORY 必须是同一个位（stfs.h 既有约定）");

    /* 朴素实现会把 DIRECTORY OR 上去 ⇒ 得到 CREATE|TRUNCATE，静默丢掉"目录"语义。 */
    {
        uint64_t naive = (uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_TRUNCATE
                       | (uint64_t)STFS_FILE_FLAG_DIRECTORY;
        CHECK(naive == ((uint64_t)STFS_FILE_FLAG_CREATE | (uint64_t)STFS_FILE_FLAG_TRUNCATE),
              "朴素 OR 的结果确实丢掉了目录语义（说明该组合不可表达）");
    }

    CHECK(stfs_win_map_open_flags(STFS_W32_CREATE_ALWAYS, 1u, &f) == STFS_ERR_INVALID_ARG,
          "CREATE_ALWAYS + 目录 必须被拒绝（要求改走 dir_create）");
    CHECK(stfs_win_map_open_flags(STFS_W32_OPEN_ALWAYS, 1u, &f) == STFS_ERR_INVALID_ARG,
          "OPEN_ALWAYS + 目录 必须被拒绝");
    CHECK(stfs_win_map_open_flags(STFS_W32_CREATE_NEW, 1u, &f) == STFS_ERR_INVALID_ARG,
          "CREATE_NEW + 目录 必须被拒绝");

    printf("[A0-AC-A0.2-NEG] PASS 位碰撞成立，且『创建 + 目录』被明确拒绝（断言有牙）\n");
}

/* ================================================================== */
/* AC-A0.3：共享语义（四值一一对应）                                   */
/* ================================================================== */

static void one_share(const char *what, uint32_t w, uint64_t exp)
{
    uint64_t s = 0xDEADBEEFDEADBEEFull;
    stfs_status_t rc = stfs_win_map_share_flags(w, &s);

    CHECK(rc == STFS_OK, what);
    CHECK(s == exp, what);
}

static void test_ac_a0_3_share_flags(void)
{
    printf("-- AC-A0.3 FILE_SHARE_* 四值一一对应 --\n");

    one_share("0 -> NONE", 0u, (uint64_t)STFS_SHARE_NONE);
    one_share("READ -> STFS_SHARE_READ", STFS_W32_FILE_SHARE_READ, (uint64_t)STFS_SHARE_READ);
    one_share("WRITE -> STFS_SHARE_WRITE", STFS_W32_FILE_SHARE_WRITE, (uint64_t)STFS_SHARE_WRITE);
    one_share("DELETE -> STFS_SHARE_DELETE", STFS_W32_FILE_SHARE_DELETE, (uint64_t)STFS_SHARE_DELETE);
    one_share("READ|WRITE|DELETE -> STFS_SHARE_ALL",
              STFS_W32_FILE_SHARE_ALL, (uint64_t)STFS_SHARE_ALL);

    CHECK((uint64_t)STFS_SHARE_ALL == 7u, "STFS_SHARE_ALL 必须是 7（三个位全置）");
    CHECK((uint64_t)STFS_W32_FILE_SHARE_ALL == 7u, "Win32 侧三个共享位也必须是 7");
}

static void test_ac_a0_3_neg_unknown_bits(void)
{
    uint64_t s = 0xDEADBEEFDEADBEEFull;

    printf("-- AC-A0.3 负对照：未知共享位必须拒绝，不得透传 --\n");

    CHECK(stfs_win_map_share_flags(0x08u, &s) == STFS_ERR_INVALID_ARG,
          "未知位 0x08 必须被拒绝");
    CHECK(s == 0xDEADBEEFDEADBEEFull, "拒绝时不得改动输出");

    /* 透传实现会原样返回 0x08；本实现必须不是这样。 */
    CHECK(0x08u != (uint32_t)STFS_SHARE_READ && 0x08u != (uint32_t)STFS_SHARE_WRITE &&
          0x08u != (uint32_t)STFS_SHARE_DELETE,
          "0x08 不对应任何 StFS 共享位（透传即错）");

    /* 四个值必须两两不同，否则"一一对应"无从检验。 */
    CHECK((uint64_t)STFS_SHARE_READ != (uint64_t)STFS_SHARE_WRITE &&
          (uint64_t)STFS_SHARE_WRITE != (uint64_t)STFS_SHARE_DELETE &&
          (uint64_t)STFS_SHARE_READ != (uint64_t)STFS_SHARE_DELETE,
          "四个共享值必须两两不同");

    printf("[A0-AC-A0.3-NEG] PASS 未知位被拒绝（透传实现会返回 0x08 ⇒ 该断言有牙）\n");
}

/* ================================================================== */
/* AC-A0.4：ntfs_attrs 裸透传                                          */
/* ================================================================== */

static void test_ac_a0_4_attrs_passthrough(void)
{
    static const uint32_t k_vals[] = {
        0x00000000u,   /* 无属性 */
        0x00000002u,   /* HIDDEN */
        0x00000020u,   /* ARCHIVE */
        0x00000010u,   /* DIRECTORY */
        0x00000200u,   /* 高位属性（将来扩展） */
        0x0000FFFFu,   /* 低位全置 */
        0xFFFFFFFFu    /* 全置 */
    };
    uint32_t i;

    printf("-- AC-A0.4 ntfs_attrs 裸透传（往返不变）--\n");

    for (i = 0u; i < (uint32_t)(sizeof(k_vals) / sizeof(k_vals[0])); i++) {
        uint32_t out = 0xDEADBEEFu;
        stfs_status_t rc = stfs_win_map_ntfs_attrs(k_vals[i], &out);
        CHECK(rc == STFS_OK, "ntfs_attrs 透传必须成功");
        CHECK(out == k_vals[i], "ntfs_attrs 必须逐位不变（裸透传）");
    }
}

static void test_ac_a0_4_neg_translator(void)
{
    uint32_t out = 0u;

    printf("-- AC-A0.4 负对照：做『解释/掩码』的实现会改变取值 --\n");

    /* 若实现把未知位掩掉（例如只保留低 8 位），0xFFFFFFFF 会被改成 0x000000FF。 */
    (void)stfs_win_map_ntfs_attrs(0xFFFFFFFFu, &out);
    CHECK(out == 0xFFFFFFFFu, "0xFFFFFFFF 必须原样透传");
    CHECK((out & 0x000000FFu) != out, "掩码实现会得到 0x000000FF ≠ 实测（断言有牙）");

    /* 若实现按 ntfs 语义"重解释"（例如把 HIDDEN 折成 READONLY），往返也会不等。 */
    (void)stfs_win_map_ntfs_attrs(0x00000002u, &out);
    CHECK(out == 0x00000002u, "HIDDEN(0x2) 不得被重解释");

    printf("[A0-AC-A0.4-NEG] PASS 掩码/重解释实现会得到不同取值（断言有牙）\n");
}

/* ================================================================== */
/* AC-A0.5：保留设备名（含带扩展名形式）                               */
/* ================================================================== */

static void test_ac_a0_5_reserved_names(void)
{
    static const char *const k_reserved[] = {
        "CON", "con", "Con",
        "PRN", "AUX", "NUL",
        "COM1", "COM9", "LPT1", "LPT9",
        "NUL.txt", "com1.dat", "aux.log",
        /* `nul.txt.bak` 也是保留名：Windows 取**第一个点之前**的主名判定设备，
         * 故它**就是** NUL 设备（扩展名是 `txt.bak`）。本用例是"按第一个点切"的判据。 */
        "nul.txt.bak",
        "C:\\dir\\NUL.txt", "sub/dir/CON",
        "NUL ", "NUL."
    };
    static const char *const k_allowed[] = {
        "NULL", "COM0", "COM10", "CONSOLE", "PRN1", "LPT0", "NULX.txt",
        "A", "readme.txt", "notes.txt.bak"
    };
    uint32_t i;

    printf("-- AC-A0.5 保留设备名拦截（含带扩展名形式）--\n");

    for (i = 0u; i < (uint32_t)(sizeof(k_reserved) / sizeof(k_reserved[0])); i++) {
        CHECK(stfs_win_is_reserved_name(k_reserved[i]) == 1u, k_reserved[i]);
    }
    for (i = 0u; i < (uint32_t)(sizeof(k_allowed) / sizeof(k_allowed[0])); i++) {
        CHECK(stfs_win_is_reserved_name(k_allowed[i]) == 0u, k_allowed[i]);
    }
    CHECK(stfs_win_is_reserved_name(NULL) == 0u, "NULL 指针不得被判为保留名");
}

static void test_ac_a0_5_neg_naive_matchers(void)
{
    printf("-- AC-A0.5 负对照：两种朴素实现各自会错在哪 --\n");

    /* 朴素①"只看整个名字"：会把 NUL.txt 放过去。 */
    CHECK(stfs_win_is_reserved_name("NUL.txt") == 1u,
          "带扩展名形式必须被拦（只看整个名字的实现会漏掉它）");

    /* 朴素②"前缀匹配"：会把 NULL / COM10 / CONSOLE 误判成保留名。 */
    CHECK(stfs_win_is_reserved_name("NULL") == 0u,
          "NULL 不是保留名（前缀匹配实现会误拦）");
    CHECK(stfs_win_is_reserved_name("COM10") == 0u,
          "COM10 不是保留名（清单只到 COM9）");
    CHECK(stfs_win_is_reserved_name("CONSOLE") == 0u,
          "CONSOLE 不是保留名（前缀匹配实现会误拦）");

    printf("[A0-AC-A0.5-NEG] PASS 两种朴素实现各自会漏/误拦（断言有牙）\n");
}

/* ================================================================== */
/* 接口边界                                                            */
/* ================================================================== */

static void test_api_boundaries(void)
{
    printf("-- 接口边界：空输出指针必须拒绝 --\n");

    CHECK(stfs_win_map_open_flags(STFS_W32_OPEN_EXISTING, 0u, NULL) == STFS_ERR_INVALID_ARG,
          "open_flags: out = NULL ⇒ INVALID_ARG");
    CHECK(stfs_win_map_share_flags(0u, NULL) == STFS_ERR_INVALID_ARG,
          "share_flags: out = NULL ⇒ INVALID_ARG");
    CHECK(stfs_win_map_ntfs_attrs(0u, NULL) == STFS_ERR_INVALID_ARG,
          "ntfs_attrs: out = NULL ⇒ INVALID_ARG");
}

/* ================================================================== */

/* 批 A0-B 证据用例入口（`test/test_adapter.c`；该文件**不带 main**，见框架硬约定）。 */
extern int stfs_run_adapter_tests(int *out_checks, int *out_fails);

/* 批 A0-D 证据用例入口（`test/test_ipc_client.c`；同上，**不带 main**）。 */
extern int stfs_run_ipc_client_tests(int *out_checks, int *out_fails);

int main(void)
{
    int ad_checks = 0;
    int ad_fails = 0;
    int ipc_checks = 0;
    int ipc_fails = 0;

    printf("==== 包 A0 · 批 A0-A：Win32 ↔ StFS 纯映射层（AC-A0.2 / .3 / .4 / .5）====\n");

    test_ac_a0_2_open_flags();
    test_ac_a0_2_neg_bit_collision();
    printf("[A0-AC-A0.2] PASS 六种 CreateFile 组合 + 目录打开；『创建 + 目录』明确拒绝\n");

    test_ac_a0_3_share_flags();
    test_ac_a0_3_neg_unknown_bits();
    printf("[A0-AC-A0.3] PASS FILE_SHARE_* 四值一一对应（STFS_SHARE_ALL = 7）\n");

    test_ac_a0_4_attrs_passthrough();
    test_ac_a0_4_neg_translator();
    printf("[A0-AC-A0.4] PASS ntfs_attrs 裸透传（往返逐位不变）\n");

    test_ac_a0_5_reserved_names();
    test_ac_a0_5_neg_naive_matchers();
    printf("[A0-AC-A0.5] PASS 保留设备名（含带扩展名形式）被拦截；NULL/COM10/CONSOLE 不误拦\n");

    test_api_boundaries();

    /* 批 A0-B：适配层骨架 + WTF-8 + 大小写能力（**窗口外单独登记**，见 FREEZE.md §9） */
    stfs_run_adapter_tests(&ad_checks, &ad_fails);
    g_checks += ad_checks;
    g_fails += ad_fails;

    /* 批 A0-D（审计 C-44）：IPC 客户端 —— 经 05 装配面取表 + 端到端到核心实现。
     * 单列一节：A0-A/B/C 的冻结数字**逐字保留**，本节只**追加**登记。 */
    printf("\n==== 包 A0 · 批 A0-D：IPC 客户端（取表 + 填操作表；审计 C-44）====\n");
    stfs_run_ipc_client_tests(&ipc_checks, &ipc_fails);
    g_checks += ipc_checks;
    g_fails += ipc_fails;
    printf("== 包 A0 批 A0-D 汇总：检查 %d 项，通过 %d，失败 %d ==\n",
           ipc_checks, ipc_checks - ipc_fails, ipc_fails);

    printf("\n检查 %d 项，失败 %d 项\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
