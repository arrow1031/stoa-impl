/*
 * test/test_adapter.c —— 包 A0（Windows 集成层）· 批 A0-B 证据用例
 * ============================================================================
 * 覆盖：`AC-A0.6`（WTF-8 编解码半：未配对代理对往返恒等）、
 *       `AC-A0.7`（大小写能力协商：两者缺一即拒绝挂载）、
 *       `AC-A0.9`（遍历游标在调用方；中断续作与不中断逐步一致）、
 *       `AC-A0.12`（`FlushFileBuffers` → `volume_flush(sync = 1)`），
 *       外加路径分隔符转换（开发包 §关键设计点 6，**无对应 AC**，只作纪律断言）。
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_adapter_tests()`，由 `test/test_winmap.c` 的 main 调用并并入总汇总。
 *
 * 每条 AC 一个正例 + 一个能红的**负对照**（"内联的错误实现"，差分对照）。
 * 核心侧一律用**记录桩**（`stub_dir_enum` / `stub_volume_flush`）——适配层只通过注入的
 * 操作表访问核心，这正是"进程边界"（AC-A0.1）在测试里的形态。
 */

#include <stdio.h>
#include "stfs_winmap.h"

static int a_checks = 0;
static int a_fails = 0;

#define A_CHECK(cond, what)                                                    \
    do {                                                                       \
        a_checks++;                                                            \
        if (!(cond)) {                                                         \
            a_fails++;                                                         \
            printf("  FAIL %s  （%s:%d）\n", (what), __FILE__, __LINE__);      \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ */
/* 核心侧**记录桩**：适配层只通过注入的操作表访问它                     */
/* ------------------------------------------------------------------ */

typedef struct rec {
    uint32_t             enum_calls;
    uint32_t             flush_calls;
    uint32_t             last_sync;
    stfs_handle_t        last_volume;
    const stfs_cursor_t *last_cursor;
    uint32_t             last_max;
    uint64_t             last_filter;
    stfs_handle_t        last_handle;
    const stfs_dir_entry_t *last_entries;
    uint32_t             total;          /* 桩里"目录"的条目总数 */
} rec_t;

static rec_t g_rec;

static void rec_init(void)
{
    uint8_t *p = (uint8_t *)(void *)&g_rec;
    uint32_t i;
    for (i = 0u; i < (uint32_t)sizeof(g_rec); i++) {
        p[i] = 0u;
    }
}

static void cursor_zero(stfs_cursor_t *c)
{
    uint32_t i;
    for (i = 0u; i < (uint32_t)sizeof(c->token); i++) {
        c->token[i] = 0u;
    }
    c->progress = 0u;
    c->more = 0u;
    c->reserved0 = 0u;
}

/** 桩：把"游标里的 progress"当已读条数，每次吐一条。**游标完全由调用方携带**。 */
static stfs_status_t stub_dir_enum(const stfs_dir_enum_options_t *opts,
                                   stfs_dir_enum_result_t *out)
{
    uint64_t start = (opts->cursor != NULL) ? opts->cursor->progress : 0u;

    g_rec.enum_calls++;
    g_rec.last_cursor = opts->cursor;
    g_rec.last_max = opts->max_entries;
    g_rec.last_filter = opts->filter;
    g_rec.last_handle = opts->handle;
    g_rec.last_entries = out->entries;

    if (start >= (uint64_t)g_rec.total) {
        out->entry_count = 0u;
        out->cursor.progress = start;
        out->cursor.more = 0u;
        return STFS_OK;
    }
    out->entry_count = 1u;
    out->cursor.progress = start + 1u;
    out->cursor.more = 1u;
    return STFS_OK;
}

static stfs_status_t stub_volume_flush(stfs_handle_t volume, uint32_t sync)
{
    g_rec.flush_calls++;
    g_rec.last_volume = volume;
    g_rec.last_sync = sync;
    return STFS_OK;
}

static const stfs_win_core_ops_t g_ops = {
    (uint32_t)sizeof(stfs_win_core_ops_t),
    0u,
    stub_dir_enum,
    stub_volume_flush
};

static void core_init(stfs_win_core_t *core, stfs_handle_t vol)
{
    core->struct_size = (uint32_t)sizeof(stfs_win_core_t);
    core->reserved0 = 0u;
    core->ops = &g_ops;
    core->volume = vol;
}

/* ================================================================== */
/* AC-A0.6（编解码半）  WTF-8 往返恒等，含**未配对代理对**              */
/* ================================================================== */

static void test_ac_a0_6_wtf8_roundtrip(void)
{
    /* 样本：ASCII / 2 字节码位 / **未配对高代理** / ASCII 隔断 / **未配对低代理** /
     *       合法代理对（U+1F600 😀）/ ASCII。
     * 两个未配对代理之间用 'b' 隔开，确保它们**不会**被当成一对。 */
    static const uint16_t src[] = {
        (uint16_t)'a', (uint16_t)0x00E9u, (uint16_t)0xD83Du, (uint16_t)'b',
        (uint16_t)0xDE00u, (uint16_t)0xD83Du, (uint16_t)0xDE00u, (uint16_t)'z'
    };
    const uint32_t n_units = (uint32_t)(sizeof(src) / sizeof(src[0]));
    char     enc[64];
    uint16_t dec[64];
    uint32_t enc_len = 0u;
    uint32_t dec_n = 0u;
    uint32_t i;

    A_CHECK(stfs_win_utf16_to_wtf8(src, n_units, enc, (uint32_t)sizeof(enc), &enc_len) == STFS_OK,
            "编码成功");
    /* 1('a') + 2(é) + 3(孤立高代理) + 1('b') + 3(孤立低代理) + 4(合法对) + 1('z') = 15 */
    A_CHECK(enc_len == 15u, "WTF-8 总长 15 字节");

    /* 孤立高代理 0xD83D **必须**按 3 字节原样编码 = ED A0 BD
     * （严格 UTF-8 会拒绝它，或替换成 EF BF BD）。 */
    A_CHECK((uint8_t)enc[3] == 0xEDu && (uint8_t)enc[4] == 0xA0u && (uint8_t)enc[5] == 0xBDu,
            "孤立高代理原样编成 ED A0 BD");
    /* 孤立低代理 0xDE00 = ED B8 80 */
    A_CHECK((uint8_t)enc[7] == 0xEDu && (uint8_t)enc[8] == 0xB8u && (uint8_t)enc[9] == 0x80u,
            "孤立低代理原样编成 ED B8 80");
    /* 合法代理对 ⇒ U+1F600 ⇒ F0 9F 98 80 */
    A_CHECK((uint8_t)enc[10] == 0xF0u && (uint8_t)enc[11] == 0x9Fu &&
            (uint8_t)enc[12] == 0x98u && (uint8_t)enc[13] == 0x80u,
            "合法代理对编成 4 字节 F0 9F 98 80");

    /* **往返恒等**：解回来必须与原文**逐单元相同**（不是"近似"）。 */
    A_CHECK(stfs_win_wtf8_to_utf16(enc, enc_len, dec, (uint32_t)(sizeof(dec) / sizeof(dec[0])),
                                   &dec_n) == STFS_OK, "解码成功");
    A_CHECK(dec_n == n_units, "单元数一致（8）");
    for (i = 0u; i < n_units; i++) {
        A_CHECK(dec[i] == src[i], "逐单元一致（含未配对代理对）");
    }

    /* 负对照：**严格 UTF-8 编码器**会把它替换成 U+FFFD（EF BF BD）——名字就变了。
     * 断言我们的字节**不是**替换字符。 */
    A_CHECK(!((uint8_t)enc[3] == 0xEFu && (uint8_t)enc[4] == 0xBFu && (uint8_t)enc[5] == 0xBDu),
            "负对照：替换式实现会写成 U+FFFD，WTF-8 必须保留代理码位");

    /* 非法输入必须拒绝（且**不写 out**） */
    {
        char     guard[8];
        uint16_t guard16[8];
        uint32_t n = 0u;
        uint32_t k;
        for (k = 0u; k < 8u; k++) { guard[k] = (char)0x5A; guard16[k] = (uint16_t)0x5A5Au; }

        /* 过长编码：C0 80（U+0000 的非法两字节形式） */
        A_CHECK(stfs_win_wtf8_to_utf16("\xC0\x80", 2u, guard16, 8u, &n) == STFS_ERR_INVALID_ARG,
                "过长编码 C0 80 应拒绝");
        /* 截断：E0 80 */
        A_CHECK(stfs_win_wtf8_to_utf16("\xE0\x80", 2u, guard16, 8u, &n) == STFS_ERR_INVALID_ARG,
                "截断序列应拒绝");
        /* 0xF5 起步超出 U+10FFFF */
        A_CHECK(stfs_win_wtf8_to_utf16("\xF5\x80\x80\x80", 4u, guard16, 8u, &n) == STFS_ERR_INVALID_ARG,
                "0xF5+ 应拒绝");
        /* F4 90 80 80 = U+110000，越界 */
        A_CHECK(stfs_win_wtf8_to_utf16("\xF4\x90\x80\x80", 4u, guard16, 8u, &n) == STFS_ERR_INVALID_ARG,
                "超过 U+10FFFF 应拒绝");
        /* 孤立续字节 */
        A_CHECK(stfs_win_wtf8_to_utf16("\x80", 1u, guard16, 8u, &n) == STFS_ERR_INVALID_ARG,
                "孤立续字节应拒绝");
        A_CHECK(guard16[0] == (uint16_t)0x5A5Au, "拒绝时不得写 out");

        /* 缓冲不足：编码需 15 字节，只给 14 ⇒ 拒绝且**不留半截输出** */
        A_CHECK(stfs_win_utf16_to_wtf8(src, n_units, guard, 14u, &n) == STFS_ERR_BUFFER_TOO_SMALL,
                "编码缓冲不足应拒绝");
        A_CHECK((uint8_t)guard[0] == 0x5Au, "缓冲不足时不得写 out（先算长度、后编码）");
        A_CHECK(stfs_win_wtf8_to_utf16(enc, enc_len, guard16, 7u, &n) == STFS_ERR_BUFFER_TOO_SMALL,
                "解码单元缓冲不足应拒绝");

        A_CHECK(stfs_win_utf16_to_wtf8(NULL, 1u, guard, 8u, &n) == STFS_ERR_INVALID_ARG,
                "units=NULL 且 count!=0 应拒绝");
        A_CHECK(stfs_win_utf16_to_wtf8(src, n_units, enc, 64u, NULL) == STFS_ERR_INVALID_ARG,
                "out_len=NULL 应拒绝");
    }
}

/* ================================================================== */
/* AC-A0.7（适配层半）  大小写能力协商：两者缺一即**拒绝挂载**         */
/* ================================================================== */

static void test_ac_a0_7_case_caps(void)
{
    const uint64_t both = STFS_CAP_CASE_INSENSITIVE | STFS_CAP_CASE_PRESERVING;

    A_CHECK(stfs_win_case_caps_missing(both) == 0u, "两者齐备 ⇒ 无缺位");
    A_CHECK(stfs_win_require_case_caps(both) == STFS_OK, "两者齐备 ⇒ 允许挂载");

    A_CHECK(stfs_win_case_caps_missing(STFS_CAP_CASE_INSENSITIVE) == STFS_CAP_CASE_PRESERVING,
            "只有『不区分大小写』⇒ 缺『保留原名』");
    A_CHECK(stfs_win_require_case_caps(STFS_CAP_CASE_INSENSITIVE) == STFS_ERR_NOT_SUPPORTED,
            "只有『不区分大小写』⇒ **拒绝挂载**（不降级）");
    A_CHECK(stfs_win_require_case_caps(STFS_CAP_CASE_PRESERVING) == STFS_ERR_NOT_SUPPORTED,
            "只有『保留原名』⇒ 拒绝挂载");
    A_CHECK(stfs_win_case_caps_missing(0u) == both, "两位都没有 ⇒ 两位都缺");

    /* 无关能力位不参与判定 */
    A_CHECK(stfs_win_case_caps_missing(both | STFS_CAP_PROGRAM_FOLDERS) == 0u,
            "无关能力位不影响判定");

    /* 负对照：**只做不区分大小写**的实现（开发包 §4 明说会丢掉原始名）会放行挂载
     * ⇒ 规格要求它必须被拒。 */
    A_CHECK(stfs_win_case_caps_missing(STFS_CAP_CASE_INSENSITIVE) != 0u,
            "负对照：『只做不区分大小写』的实现会放行，而规格要求拒绝它");
    A_CHECK(stfs_win_case_caps_missing(STFS_CAP_CASE_PRESERVING) != 0u,
            "负对照：『只保留原名、查找区分大小写』同样必须被拒");
}

/* ================================================================== */
/* AC-A0.9  遍历游标在调用方：中断续作与不中断**逐步一致**             */
/* ================================================================== */

static void test_ac_a0_9_cursor_in_caller(void)
{
    stfs_win_core_t        core;
    stfs_dir_entry_t       entries[1];
    stfs_dir_enum_result_t res;
    stfs_cursor_t          cur;
    uint64_t               seq_a[16];   /* 留足余量：**错误实现**也不得把测试自己撑爆 */
    uint64_t               seq_b[16];
    uint32_t               n_a = 0u;
    uint32_t               n_b = 0u;
    uint32_t               i;

    core_init(&core, 7u);

    /* (1) 不中断：游标由调用方一路持有（第一次传 NULL = 从头）。 */
    rec_init();
    g_rec.total = 4u;
    cursor_zero(&cur);
    for (i = 0u; i < 16u; i++) {
        A_CHECK(stfs_win_enum_step(&core, 0u, (i == 0u) ? NULL : &cur, 1u, entries, &res) == STFS_OK,
                "step 成功");
        if (res.entry_count == 0u) { break; }
        if (n_a >= 16u) { break; }        /* 防"实现永不结束"把本测试拖进越界 */
        seq_a[n_a++] = res.cursor.progress;
        cur = res.cursor;                 /* **调用方自己保存**新游标 */
    }
    A_CHECK(n_a == 4u, "共枚举到 4 条");

    /* (2) 中断后续作：第 1 步后把游标存进"调用方状态"，再从中断点继续。
     *     适配层没有可"重启"的状态 ⇒ 续作序列必须与不中断**逐步一致**。 */
    rec_init();
    g_rec.total = 4u;
    cursor_zero(&cur);
    A_CHECK(stfs_win_enum_step(&core, 0u, NULL, 1u, entries, &res) == STFS_OK, "第 1 步");
    seq_b[n_b++] = res.cursor.progress;
    cur = res.cursor;                     /* 中断点 */
    for (i = 0u; i < 16u; i++) {
        A_CHECK(stfs_win_enum_step(&core, 0u, &cur, 1u, entries, &res) == STFS_OK, "续作成功");
        if (res.entry_count == 0u) { break; }
        if (n_b >= 16u) { break; }
        seq_b[n_b++] = res.cursor.progress;
        cur = res.cursor;
    }
    A_CHECK(n_b == n_a, "中断续作的步数与不中断相同");
    for (i = 0u; i < n_a && i < n_b; i++) {
        A_CHECK(seq_a[i] == seq_b[i], "逐步一致（游标携带了全部遍历状态）");
    }

    /* (3) 选项转译 + 缓冲转发：桩必须看到调用方给的游标与缓冲。 */
    rec_init();
    g_rec.total = 4u;
    cursor_zero(&cur);
    A_CHECK(stfs_win_enum_step(&core, 0x10u, &cur, 3u, entries, &res) == STFS_OK, "带参 step");
    A_CHECK(g_rec.last_cursor == &cur, "游标**原样透传**（同一地址，没有被复制/替换）");
    /* 先判非空再解引用：这样"传了 NULL"的实现会让本断言**干净地红**，而不是把测试打崩。 */
    A_CHECK(g_rec.last_cursor != NULL && g_rec.last_cursor->progress == 0u,
            "适配层没有替调用方推进游标");
    A_CHECK(g_rec.last_handle == 7u, "卷句柄来自 core->volume");
    A_CHECK(g_rec.last_filter == 0x10u, "filter 透传");
    A_CHECK(g_rec.last_max == 3u, "max_entries 透传");
    A_CHECK(g_rec.last_entries == entries, "调用方的条目缓冲被原样转发");

    /* 负对照：**有隐式状态的适配层**（把已走到的位置记在自己身上）在收到一个**陈旧**游标时
     * 会从内部计数继续（给 3），而无状态实现严格按传入游标走（给 1）。 */
    {
        uint32_t stateful_would_give = 3u;
        A_CHECK(stateful_would_give != res.cursor.progress,
                "负对照：有隐式状态的实现给 3，无状态实现给 1 ⇒ 本判据有牙");
    }

    /* 非法入参与未注入操作表 */
    A_CHECK(stfs_win_enum_step(NULL, 0u, NULL, 1u, entries, &res) == STFS_ERR_INVALID_ARG,
            "core=NULL 应拒绝");
    A_CHECK(stfs_win_enum_step(&core, 0u, NULL, 0u, entries, &res) == STFS_ERR_INVALID_ARG,
            "max_entries=0 应拒绝");
    A_CHECK(stfs_win_enum_step(&core, 0u, NULL, 1u, NULL, &res) == STFS_ERR_INVALID_ARG,
            "entries=NULL 应拒绝");
    A_CHECK(stfs_win_enum_step(&core, 0u, NULL, 1u, entries, NULL) == STFS_ERR_INVALID_ARG,
            "out=NULL 应拒绝");
    {
        stfs_win_core_t bad = core;
        uint32_t before = g_rec.enum_calls;
        bad.ops = NULL;
        A_CHECK(stfs_win_enum_step(&bad, 0u, NULL, 1u, entries, &res) == STFS_ERR_NOT_READY,
                "ops=NULL ⇒ NOT_READY");
        A_CHECK(g_rec.enum_calls == before, "未注入操作表时不得调用核心");
    }
}

/* ================================================================== */
/* AC-A0.12  FlushFileBuffers → volume_flush(sync = 1)                */
/* ================================================================== */

static void test_ac_a0_12_flush(void)
{
    stfs_win_core_t core;

    core_init(&core, 0x1234u);

    rec_init();
    A_CHECK(stfs_win_flush(&core) == STFS_OK, "flush 成功");
    A_CHECK(g_rec.flush_calls == 1u, "恰好调用核心一次");
    A_CHECK(g_rec.last_sync == 1u, "**sync 必须是 1**（要求落盘，不是只刷缓存）");
    A_CHECK(g_rec.last_volume == 0x1234u, "卷句柄透传");

    /* 负对照：`FlushFileBuffers` 本身没有 sync 参数 ⇒ 想当然传 0 的实现会退化成弱语义。 */
    {
        uint32_t naive_sync = 0u;
        A_CHECK(naive_sync != g_rec.last_sync,
                "负对照：传 0 的弱语义实现与实测的 1 不同 ⇒ 本判据有牙");
    }

    A_CHECK(stfs_win_flush(NULL) == STFS_ERR_INVALID_ARG, "core=NULL 应拒绝");
    {
        stfs_win_core_t bad = core;
        uint32_t before = g_rec.flush_calls;
        bad.ops = NULL;
        A_CHECK(stfs_win_flush(&bad) == STFS_ERR_NOT_READY, "ops=NULL ⇒ NOT_READY");
        A_CHECK(g_rec.flush_calls == before, "未注入操作表时不得调用核心");
    }
}

/* ================================================================== */
/* 路径分隔符转换（开发包 §关键设计点 6，**无对应 AC**）                */
/* ================================================================== */

static void test_path_separators(void)
{
    char     buf[64];
    uint32_t len = 0u;

    A_CHECK(stfs_win_path_to_stfs("C:\\Games\\foo.txt", buf, (uint32_t)sizeof(buf), &len) == STFS_OK,
            "转换成功");
    A_CHECK(len == 16u, "长度 16（不含 NUL）");
    A_CHECK(buf[0] == 'C' && buf[1] == ':' && buf[2] == '/' && buf[3] == 'G',
            "分隔符 \\ → /");
    A_CHECK(buf[16] == '\0', "结尾 NUL");

    /* `..` **原样保留**：适配层不做路径规范化（§6）。 */
    A_CHECK(stfs_win_path_to_stfs("C:\\Games\\..\\foo.txt", buf, (uint32_t)sizeof(buf), &len) == STFS_OK,
            "含 .. 也能转换");
    A_CHECK(len == 19u, "长度 19（**没有**被折叠）");
    A_CHECK(buf[9] == '.' && buf[10] == '.', "`..` 原样保留");
    /* 负对照：做了 `..` 解析的实现会折叠成 C:/foo.txt（11 字符）⇒ 与实测 19 不同。 */
    A_CHECK(11u != len, "负对照：解析 `..` 的实现会得到 11，本实现保留 19 ⇒ 判据有牙");

    A_CHECK(stfs_win_path_to_stfs("C:\\a", buf, 4u, &len) == STFS_ERR_BUFFER_TOO_SMALL,
            "缓冲不足（含 NUL 需 5）⇒ 拒绝");
    A_CHECK(stfs_win_path_to_stfs(NULL, buf, (uint32_t)sizeof(buf), &len) == STFS_ERR_INVALID_ARG,
            "win_path=NULL 应拒绝");
    A_CHECK(stfs_win_path_to_stfs("C:\\a", NULL, (uint32_t)sizeof(buf), &len) == STFS_ERR_INVALID_ARG,
            "out=NULL 应拒绝");
}

/* ================================================================== */

int stfs_run_adapter_tests(int *out_checks, int *out_fails)
{
    int before;

    a_checks = 0;
    a_fails = 0;

    printf("==== 包 A0 批 A0-B：适配层骨架 + WTF-8 + 大小写能力（AC-A0.6/.7/.9/.12） ====\n");

    before = a_fails;
    test_ac_a0_6_wtf8_roundtrip();
    printf("[A0-AC-A0.6] %s WTF-8 编解码半：未配对代理对往返恒等（**真机半未具备**）\n",
           (a_fails == before) ? "PASS" : "FAIL");

    before = a_fails;
    test_ac_a0_7_case_caps();
    printf("[A0-AC-A0.7] %s 大小写能力协商（**适配层半**）：两者缺一即拒绝挂载\n",
           (a_fails == before) ? "PASS" : "FAIL");

    before = a_fails;
    test_ac_a0_9_cursor_in_caller();
    printf("[A0-AC-A0.9] %s 遍历游标在调用方：中断续作与不中断逐步一致（适配层零自有状态）\n",
           (a_fails == before) ? "PASS" : "FAIL");

    before = a_fails;
    test_ac_a0_12_flush();
    printf("[A0-AC-A0.12] %s FlushFileBuffers → volume_flush(sync=1)\n",
           (a_fails == before) ? "PASS" : "FAIL");

    before = a_fails;
    test_path_separators();
    printf("[A0-路径转换] %s 只换分隔符（\\ → /），`..` 原样保留\n",
           (a_fails == before) ? "PASS" : "FAIL");

    printf("== 包 A0 批 A0-B 汇总：检查 %d 项，通过 %d，失败 %d ==\n",
           a_checks, a_checks - a_fails, a_fails);

    if (out_checks != NULL) { *out_checks = a_checks; }
    if (out_fails != NULL)  { *out_fails = a_fails; }
    return a_fails;
}
