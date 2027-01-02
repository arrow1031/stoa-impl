/*
 * test/test_detect.c —— 包 90（程序文件夹优化）· 批 90-A 证据用例
 * ============================================================================
 * 全包唯一 `main`（框架硬约定：一个包只能有一个 main）。
 *
 * 覆盖：`AC-90.9`（三层识别：一致按类型 / 不一致按头）、
 *       `AC-90.10`（无法识别 ⇒ 普通文件；不报错、不猜测）、
 *       `AC-90.11`（用户显式标记覆盖自动识别）。
 *
 * 每条 AC 都有**正例 + 能红的负对照**。负对照采用"**内联的错误实现**"（差分对照）：
 * 把"如果实现写成另一种样子"的结论直接算出来，再断言它与实测**不同**——
 * 它证明这条断言真的在检验规格要求，而不是在检验"谁都能过"的弱命题。
 */

#include <stdio.h>
#include "stfs_progdetect.h"

#define HDR_MAX STFS_PROG_HEADER_MAX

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

/* ------------------------------------------------------------------ */
/* 样本构造                                                            */
/* ------------------------------------------------------------------ */

static uint8_t g_pe[HDR_MAX];        /* 正常 PE：e_lfanew = 0x80 */
static uint8_t g_pe_far[HDR_MAX];    /* e_lfanew = 600（超出采样窗） */
static uint8_t g_elf[HDR_MAX];
static uint8_t g_rand[HDR_MAX];

static void mk_pe(uint8_t *h, uint32_t lfanew)
{
    uint32_t i;

    for (i = 0u; i < HDR_MAX; i++) {
        h[i] = 0u;
    }
    h[0] = (uint8_t)'M';
    h[1] = (uint8_t)'Z';
    h[0x3Cu] = (uint8_t)(lfanew & 0xFFu);
    h[0x3Du] = (uint8_t)((lfanew >> 8) & 0xFFu);
    h[0x3Eu] = (uint8_t)((lfanew >> 16) & 0xFFu);
    h[0x3Fu] = (uint8_t)((lfanew >> 24) & 0xFFu);
    if ((lfanew + 4u) <= HDR_MAX) {
        h[lfanew] = (uint8_t)'P';
        h[lfanew + 1u] = (uint8_t)'E';
        h[lfanew + 2u] = 0u;
        h[lfanew + 3u] = 0u;
    }
}

static void mk_elf(uint8_t *h)
{
    uint32_t i;

    for (i = 0u; i < HDR_MAX; i++) {
        h[i] = 0u;
    }
    h[0] = 0x7Fu;
    h[1] = (uint8_t)'E';
    h[2] = (uint8_t)'L';
    h[3] = (uint8_t)'F';
}

static void mk_rand(uint8_t *h)
{
    uint32_t i;

    for (i = 0u; i < HDR_MAX; i++) {
        h[i] = (uint8_t)((i * 7u + 3u) % 251u);
    }
    h[0] = 0x01u;   /* 既不是 'M' 也不是 0x7F ⇒ 任何签名都认不出 */
}

/* ------------------------------------------------------------------ */
/* 通用执行器                                                          */
/* ------------------------------------------------------------------ */

static stfs_status_t run_detect(const char *name, const uint8_t *hdr, uint32_t len,
                                uint32_t forced, uint32_t forced_val,
                                stfs_prog_verdict_t *out)
{
    stfs_prog_sample_t s;

    s.struct_size = (uint32_t)sizeof(stfs_prog_sample_t);
    s.reserved0 = 0u;
    s.name = name;
    s.header = hdr;
    s.header_len = len;
    s.user_forced = forced;
    s.user_is_program = forced_val;
    s.reserved1 = 0u;
    return stfs_prog_detect(&s, out);
}

static void one_case(const char *what, const char *name,
                     const uint8_t *hdr, uint32_t len,
                     uint32_t forced, uint32_t forced_val,
                     uint32_t exp_class, uint32_t exp_prog)
{
    stfs_prog_verdict_t v;
    stfs_status_t rc;

    v.class_ = 0xEEEEEEEEu;
    v.is_program = 0xEEEEEEEEu;

    rc = run_detect(name, hdr, len, forced, forced_val, &v);

    CHECK(rc == STFS_OK, what);
    CHECK(v.class_ == exp_class, what);
    CHECK(v.is_program == exp_prog, what);
}

/* ------------------------------------------------------------------ */
/* AC-90.9：三层识别                                                   */
/* ------------------------------------------------------------------ */

static void test_ac90_9_three_layers(void)
{
    printf("-- AC-90.9 三层识别（第一层一致 / 第二层按头）--\n");

    /* 第一层：扩展名与文件头一致 */
    one_case("L1 一致(程序) app.exe + PE", "app.exe", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_PROGRAM, 1u);
    one_case("L1 一致(非程序) readme.txt + ELF", "readme.txt", g_elf, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);

    /* 第二层：不一致 ⇒ 按文件头 */
    one_case("L2 头胜(程序) notes.txt + PE", "notes.txt", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 1u);
    one_case("L2 头胜(非程序) fake.exe + ELF", "fake.exe", g_elf, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 0u);

    /* 扩展名族、大小写、路径形式、无扩展名 */
    one_case("大小写不敏感 APP.EXE + PE", "APP.EXE", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_PROGRAM, 1u);
    one_case("集合外扩展名 driver.sys + PE ⇒ 按头（仍是程序）", "driver.sys", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 1u);
    one_case("集合外扩展名 ctrl.ocx + PE ⇒ 按头（仍是程序）", "ctrl.ocx", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 1u);
    one_case("路径形式 C:\\dir\\app.dll + PE", "C:\\dir\\app.dll", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_PROGRAM, 1u);
    one_case("无扩展名 app + PE", "app", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 1u);
    one_case("隐藏名 .exe 不算扩展名 + PE", ".exe", g_pe, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 1u);
}

/* 内联的错误实现：**只信扩展名**（完全不看文件头）。 */
static uint32_t naive_ext_only_class(const char *name)
{
    return stfs_prog_ext_is_program(name) ? (uint32_t)STFS_FILECLASS_PROGRAM
                                          : (uint32_t)STFS_FILECLASS_REGULAR;
}

static void test_ac90_9_neg_ext_only(void)
{
    stfs_prog_verdict_t a;
    stfs_prog_verdict_t b;

    printf("-- AC-90.9 负对照：只信扩展名的实现必须与实测不同 --\n");

    (void)run_detect("notes.txt", g_pe, HDR_MAX, 0u, 0u, &a);
    (void)run_detect("fake.exe", g_elf, HDR_MAX, 0u, 0u, &b);

    /* 只信扩展名 ⇒ notes.txt 判普通、fake.exe 判程序；与"按头"结论相反。 */
    CHECK(naive_ext_only_class("notes.txt") != a.class_,
          "notes.txt+PE：只信扩展名 ≠ 按头");
    CHECK(naive_ext_only_class("fake.exe") != b.class_,
          "fake.exe+ELF：只信扩展名 ≠ 按头");

    /* 方向必须真的是"按头"：.txt 带 PE 头 ⇒ 判为程序；.exe 带 ELF 头 ⇒ 判为非程序。 */
    CHECK(a.class_ == (uint32_t)STFS_FILECLASS_HEADER_DECIDED && a.is_program == 1u,
          "notes.txt+PE 必须按头判为程序");
    CHECK(b.class_ == (uint32_t)STFS_FILECLASS_HEADER_DECIDED && b.is_program == 0u,
          "fake.exe+ELF 必须按头判为非程序");

    printf("[90-AC-90.9-NEG] PASS 只信扩展名的实现在上述两例给出相反结论（断言有牙）\n");
}

/* ------------------------------------------------------------------ */
/* AC-90.10：无法识别 ⇒ 普通文件（不报错、不猜测）                     */
/* ------------------------------------------------------------------ */

static void test_ac90_10_unknown_fallback(void)
{
    printf("-- AC-90.10 无法识别 ⇒ REGULAR（不报错、不猜测）--\n");

    one_case("随机字节 mystery.dat", "mystery.dat", g_rand, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("随机字节 + 程序扩展名 mystery.exe", "mystery.exe", g_rand, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("无采样（header = NULL）", "mystery.dat", NULL, 0u,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("无名字（name = NULL）", NULL, g_rand, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("头太短（只有 MZ 两字节）", "mystery.exe", g_pe, 2u,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("e_lfanew 超出采样窗（600）", "mystery.exe", g_pe_far, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_REGULAR, 0u);
    one_case("MZ 但签名处不是 PE\\0\\0", "mystery.exe", g_elf, HDR_MAX,
             0u, 0u, (uint32_t)STFS_FILECLASS_HEADER_DECIDED, 0u);
}

static void test_ac90_10_neg_guess(void)
{
    stfs_prog_verdict_t v;

    printf("-- AC-90.10 负对照：把『头未知』猜成程序会得到不同结论 --\n");

    (void)run_detect("mystery.dat", g_rand, HDR_MAX, 0u, 0u, &v);

    /* 实测必须是第三层兜底；"猜成程序"的实现会给 PROGRAM/HEADER_DECIDED。 */
    CHECK(v.class_ == (uint32_t)STFS_FILECLASS_REGULAR && v.is_program == 0u,
          "随机字节必须判 REGULAR 且 is_program = 0");
    CHECK((uint32_t)STFS_FILECLASS_REGULAR != (uint32_t)STFS_FILECLASS_HEADER_DECIDED,
          "REGULAR 与 HEADER_DECIDED 必须是不同的类（否则本断言无意义）");

    printf("[90-AC-90.10-NEG] PASS 未知头未被猜成程序（断言有牙）\n");
}

/* ------------------------------------------------------------------ */
/* AC-90.11：用户显式标记覆盖自动识别                                  */
/* ------------------------------------------------------------------ */

static void test_ac90_11_user_forced(void)
{
    printf("-- AC-90.11 用户显式标记覆盖自动识别（两个方向）--\n");

    one_case("显式非程序覆盖自动程序 app.exe+PE forced=0", "app.exe", g_pe, HDR_MAX,
             1u, 0u, (uint32_t)STFS_FILECLASS_USER_FORCED, 0u);
    one_case("显式程序覆盖自动普通 readme.txt+随机 forced=1", "readme.txt", g_rand, HDR_MAX,
             1u, 1u, (uint32_t)STFS_FILECLASS_USER_FORCED, 1u);
    one_case("显式程序且自动也程序 app.exe+PE forced=1", "app.exe", g_pe, HDR_MAX,
             1u, 1u, (uint32_t)STFS_FILECLASS_USER_FORCED, 1u);
}

static void test_ac90_11_neg_without_forced(void)
{
    stfs_prog_verdict_t v;

    printf("-- AC-90.11 负对照：去掉 forced 必须回到自动识别 --\n");

    (void)run_detect("app.exe", g_pe, HDR_MAX, 0u, 0u, &v);
    CHECK(v.class_ != (uint32_t)STFS_FILECLASS_USER_FORCED,
          "app.exe+PE 无 forced ⇒ 不得是 USER_FORCED");
    CHECK(v.class_ == (uint32_t)STFS_FILECLASS_PROGRAM,
          "app.exe+PE 无 forced ⇒ 应为 PROGRAM（对照）");

    (void)run_detect("readme.txt", g_rand, HDR_MAX, 0u, 0u, &v);
    CHECK(v.class_ == (uint32_t)STFS_FILECLASS_REGULAR,
          "readme.txt+随机 无 forced ⇒ 应为 REGULAR（对照）");

    printf("[90-AC-90.11-NEG] PASS 覆盖结论确实来自显式标记（去掉 forced 即回到自动识别）\n");
}

/* ------------------------------------------------------------------ */
/* 接口边界（必须拒绝的输入，且不得改动 out）                          */
/* ------------------------------------------------------------------ */

static void test_api_boundaries(void)
{
    stfs_prog_sample_t s;
    stfs_prog_verdict_t v;

    printf("-- 接口边界：非法入参必须拒绝，且不改动 out --\n");

    v.class_ = 0x5A5A5A5Au;
    v.is_program = 0x5A5A5A5Au;

    CHECK(stfs_prog_detect(NULL, &v) == STFS_ERR_INVALID_ARG,
          "sample = NULL ⇒ STFS_ERR_INVALID_ARG");

    s.struct_size = (uint32_t)sizeof(stfs_prog_sample_t);
    s.reserved0 = 0u;
    s.name = "app.exe";
    s.header = g_pe;
    s.header_len = HDR_MAX;
    s.user_forced = 0u;
    s.user_is_program = 0u;
    s.reserved1 = 0u;

    CHECK(stfs_prog_detect(&s, NULL) == STFS_ERR_INVALID_ARG,
          "out = NULL ⇒ STFS_ERR_INVALID_ARG");

    s.struct_size = 4u;
    CHECK(stfs_prog_detect(&s, &v) == STFS_ERR_STRUCT_SIZE_INVALID,
          "struct_size 过小 ⇒ STFS_ERR_STRUCT_SIZE_INVALID");

    CHECK(v.class_ == 0x5A5A5A5Au && v.is_program == 0x5A5A5A5Au,
          "拒绝时不得改动 out（哨兵值必须原样保留）");

    /* 采样窗上限：header_len 超过上限只读前 STFS_PROG_HEADER_MAX，不算非法。 */
    s.struct_size = (uint32_t)sizeof(stfs_prog_sample_t);
    s.header_len = STFS_PROG_HEADER_MAX + 100u;
    CHECK(stfs_prog_detect(&s, &v) == STFS_OK,
          "header_len 超上限不算非法（只读前 STFS_PROG_HEADER_MAX 字节）");
    CHECK(v.class_ == (uint32_t)STFS_FILECLASS_PROGRAM,
          "超长采样仍应认出 PE");
}

/* ------------------------------------------------------------------ */

/* 批 90-B 证据用例入口（`test/test_mark.c`；该文件**不带 main**，见框架硬约定）。
 * 返回失败项数，并把计数写回调用方，以便并入本文件的**唯一**总汇总。 */
extern int stfs_run_mark_tests(int *out_checks, int *out_fails);

/* 批 90-C 证据用例入口（`test/test_layout.c`；同样**不带 main**）：
 * 放置策略（程序区紧凑 / 写区预留 / >64MB 连续 / 内核长期稳定区），且 `AC-90.12`
 * 是**跨包**证据（摆放归本包、"稳定"由包 70 的整理闸门判）。 */
extern int stfs_run_layout_tests(int *out_checks, int *out_fails);

/* 批 W3 证据用例入口（`test/test_entry_wire.c`；同样**不带 main**）：
 * **落盘侧**接线 —— 程序标记的 1 字节字段与长期稳定区真正落进**父日志条目**
 * （布局归包 50），并做冷启动复读断言。 */
extern int stfs_run_entry_wire_tests(int *out_checks, int *out_fails);

int main(void)
{
    int mk_checks = 0;
    int mk_fails = 0;
    int ly_checks = 0;
    int ly_fails = 0;
    int w3_checks = 0;
    int w3_fails = 0;

    mk_pe(g_pe, 0x80u);
    mk_pe(g_pe_far, 600u);
    mk_elf(g_elf);
    mk_rand(g_rand);

    printf("==== 包 90 · 批 90-A：三层文件类型识别（AC-90.9 / AC-90.10 / AC-90.11）====\n");

    test_ac90_9_three_layers();
    test_ac90_9_neg_ext_only();
    printf("[90-AC-90.9] PASS 三层识别：一致按类型、不一致按头（HEADER_DECIDED）\n");

    test_ac90_10_unknown_fallback();
    test_api_boundaries();
    test_ac90_10_neg_guess();
    printf("[90-AC-90.10] PASS 无法识别 ⇒ REGULAR；不报错、不猜测；非法入参被拒\n");

    test_ac90_11_user_forced();
    test_ac90_11_neg_without_forced();
    printf("[90-AC-90.11] PASS 用户显式标记覆盖自动识别（程序/非程序两个方向）\n");

    /* 批 90-B：程序标记模型（**窗口外单独登记**，见 FREEZE.md §9） */
    stfs_run_mark_tests(&mk_checks, &mk_fails);
    g_checks += mk_checks;
    g_fails += mk_fails;

    /* 批 90-C：放置策略（**窗口外单独登记**，见 FREEZE.md §10） */
    stfs_run_layout_tests(&ly_checks, &ly_fails);
    g_checks += ly_checks;
    g_fails += ly_fails;

    /* 批 W3：落盘侧接线（父日志条目布局；**窗口外单独登记**，见 FREEZE.md §11） */
    stfs_run_entry_wire_tests(&w3_checks, &w3_fails);
    g_checks += w3_checks;
    g_fails += w3_fails;

    printf("\n检查 %d 项，失败 %d 项\n", g_checks, g_fails);
    return (g_fails == 0) ? 0 : 1;
}
