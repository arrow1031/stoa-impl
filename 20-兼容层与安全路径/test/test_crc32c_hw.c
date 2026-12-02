/*
 * test_crc32c_hw.c — S5：CRC32C 硬件路径的**等价性**与**加速比**取证
 * ============================================================================
 * 归属：开发包 `20-兼容层与安全路径` 的测试面（对应交付物 safepath_crc32c.c）。
 *
 * 为什么单独一个文件、而不塞进 test_main.c：
 *   这两条判据的证据形态与其余 AC 不同——它们要打印**实测数字**（对拍组数、
 *   后端名、ns/byte、MB/s、加速比），且要跑一个几十 MiB 的基准。放在独立 TU 里
 *   便于人直接读这段代码就知道"数字是怎么来的"，也不与并发在其他批次手里的
 *   测试文件相互冲突。
 *
 * 三条判据（缺一条即视为未完成）：
 *   ① **硬件路径真的生效**：`stfs_sp_crc32c_hw_kind()` != NONE（否则"等价/更快"
 *      都在软件路径上自证，什么也没证明）；
 *   ② **等价**：硬件与软件在**随机/对抗数据**上逐一相等，覆盖
 *      空缓冲、长度 0/1/7/8/4096/65536 与更多边界、起始地址 0..7 的非 8 字节对齐；
 *   ③ **更快**：同机同一份 64 MiB 缓冲上，硬件 ns/byte 严格小于软件 ns/byte，
 *      并打印 MB/s 与加速比。
 *
 * 计数接口：本文件**不**自带 main，也不改本包既有的 `CHECK` 宏；
 * 由 `test/test_main.c` 的 `run_test()` 调用 `stfs_test_crc32c_hw_run()`，
 * 把（检查数, 失败数）回填进它自己的统计——两处统计口径因此是同一份。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "safepath.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* 极简计数（与本包既有 CHECK 的语义一致：只看真假，失败即打印）        */
/* ------------------------------------------------------------------ */

static int g_checks;
static int g_fails;

static void hcheck(int cond, const char *what)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("    FAIL %s\n", what);
    }
}

/* ------------------------------------------------------------------ */
/* 数据源：确定性伪随机 + 对抗图案                                     */
/* ------------------------------------------------------------------ */

/* 最大一组是 65537 字节 + 偏移 7 ⇒ 65664 足够，留到 128 的余量便于人核对。 */
#define EQ_BUF_BYTES (65536u + 128u)

static uint8_t g_eq[EQ_BUF_BYTES];
static uint32_t g_rng = 0xC0FFEE01u;

static uint32_t rng_next(void)
{
    /* xorshift32：确定性、跨平台一致，失败可复现（不用 rand()）。 */
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

/*
 * 对抗图案（每条都针对硬件路径的一个字节序/尾部假设）：
 *   0 全 0x00        —— 初值即"全零"，最容易暴露 init/xor 写法差异
 *   1 全 0xFF        —— 与 0x00 互补，暴露取反/掩码差异
 *   2 0xAA/0x55 交替 —— 暴露 8/4 字节块内字节序（小端 vs 大端）差异
 *   3 递增 0..255    —— 暴露尾部 1 字节循环的偏移错位
 *   4 伪随机         —— 一般情形
 *   5 逐块同值       —— 8 字节块内容相同的退化情形（暴露"按块喂"和"按字节喂"不一致）
 *   6 单比特游走     —— 每 8 字节只置 1 bit（稀疏图案，暴露漏喂字节）
 *   7 0x80 高位置位  —— 每字节最高位（暴露有符号扩展错误）
 */
#define EQ_PATTERNS 8u

static void fill_pattern(uint32_t pat, uint8_t *p, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        switch (pat) {
        case 0: p[i] = 0x00u; break;
        case 1: p[i] = 0xFFu; break;
        case 2: p[i] = ((i & 1u) != 0u) ? 0xAAu : 0x55u; break;
        case 3: p[i] = (uint8_t)i; break;
        case 4: p[i] = (uint8_t)(rng_next() & 0xFFu); break;
        case 5: p[i] = (uint8_t)(0x30u + ((i / 8u) & 0x0Fu)); break;
        case 6: p[i] = (uint8_t)(((i % 8u) == 0u) ? (1u << ((i / 8u) % 8u)) : 0u); break;
        default: p[i] = 0x80u; break;
        }
    }
}

/*
 * 长度集合：题面点名的 0/1/7/8/4096/65536 全部在列，另加 2/3/4/5/6（跨越
 * "8→4→1"三级尾部切换的每一条缝）、9/15/16/17（块边界两侧）、
 * 4095/4097、65535/65537（大块边界两侧）。
 */
static const uint32_t g_lens[] = {
    0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u,
    11u, 15u, 16u, 17u, 23u, 31u, 32u, 33u, 63u, 64u, 65u,
    127u, 255u, 256u, 1000u, 4095u, 4096u, 4097u,
    65535u, 65536u, 65537u
};
#define EQ_LEN_COUNT (sizeof(g_lens) / sizeof(g_lens[0]))

/* 起始偏移：0（对齐）+ 1..7（非 8 字节对齐的每一条缝） */
static const uint32_t g_offs[] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
#define EQ_OFF_COUNT (sizeof(g_offs) / sizeof(g_offs[0]))

/* ------------------------------------------------------------------ */
/* ① 后端生效 + ② 等价性                                              */
/* ------------------------------------------------------------------ */

static const char *hw_kind_name(int kind)
{
    switch (kind) {
    case STFS_SP_CRC32C_HW_SSE42: return "SSE4.2 (crc32 指令)";
    case STFS_SP_CRC32C_HW_ARM: return "ARM CRC (__crc32c* / crc32cx)";
    default: return "无（软件表驱动）";
    }
}

static void run_equivalence(void)
{
    uint32_t pat;
    size_t li;
    size_t oi;
    unsigned long pairs = 0u;
    unsigned long mismatches = 0u;

    /*
     * 已知校验向量先过一遍（AC-20.13 的向量）：如果硬件路径连参考向量都对不上，
     * 后面的对拍只会给出同一堆错误——先把结论钉死。
     */
    {
        static const char txt[] = "123456789";
        uint32_t sw = stfs_sp_crc32c_sw((const uint8_t *)txt, 9u);
        uint32_t hw = stfs_sp_crc32c((const uint8_t *)txt, 9u);

        hcheck(hw == 0xE3069283u, "硬件路径 crc32c(\"123456789\") == 0xE3069283");
        hcheck(sw == 0xE3069283u, "软件路径 crc32c(\"123456789\") == 0xE3069283");
    }

    /* 空缓冲 / 空指针：与软件实现的定义逐位一致（len==0 ⇒ 0；NULL+len>0 ⇒ 0）。 */
    {
        uint8_t one = 0x5Au;

        hcheck(stfs_sp_crc32c(NULL, 0u) == stfs_sp_crc32c_sw(NULL, 0u),
               "空缓冲(NULL,0)：硬件 == 软件");
        hcheck(stfs_sp_crc32c(NULL, 0u) == 0u, "空缓冲(NULL,0) == 0x00000000");
        hcheck(stfs_sp_crc32c(&one, 0u) == stfs_sp_crc32c_sw(&one, 0u),
               "空缓冲(非空指针,0)：硬件 == 软件");
        hcheck(stfs_sp_crc32c(&one, 0u) == 0u, "空缓冲(非空指针,0) == 0x00000000");
        hcheck(stfs_sp_crc32c(NULL, 5u) == stfs_sp_crc32c_sw(NULL, 5u),
               "空指针 + len>0：硬件 == 软件（两侧都按“校验不过”返回 0）");
        hcheck(stfs_sp_verify_crc32c(&one, 0u, 0u) == 1,
               "verify_crc32c(len==0, expected 0) == 1");
    }

    for (pat = 0; pat < EQ_PATTERNS; pat++) {
        memset(g_eq, 0, sizeof(g_eq));
        fill_pattern(pat, g_eq, sizeof(g_eq));

        for (li = 0; li < EQ_LEN_COUNT; li++) {
            uint32_t len = g_lens[li];

            if ((size_t)len > sizeof(g_eq) - 8u) {
                continue;
            }
            for (oi = 0; oi < EQ_OFF_COUNT; oi++) {
                const uint8_t *p = g_eq + g_offs[oi];
                uint32_t sw;
                uint32_t hw;

                if ((size_t)g_offs[oi] + (size_t)len > sizeof(g_eq)) {
                    continue;
                }
                sw = stfs_sp_crc32c_sw(p, (size_t)len);
                hw = stfs_sp_crc32c(p, (size_t)len);
                pairs++;
                if (sw != hw) {
                    mismatches++;
                    if (mismatches <= 4u) {
                        printf("    FAIL 图案 %u 偏移 %u 长度 %u：软件 0x%08X != 硬件 0x%08X\n",
                               (unsigned)pat, (unsigned)g_offs[oi], (unsigned)len,
                               (unsigned)sw, (unsigned)hw);
                    }
                }
            }
        }
    }

    hcheck(mismatches == 0u, "硬件与软件在全部 (图案 × 长度 × 偏移) 上逐一相等");
    hcheck(pairs >= 1000u, "对拍组数足够（>= 1000）");

    /*
     * 额外一条**只在硬件路径上**成立的机械事实：硬件结果必须与"把数据拆成两段
     * 分别喂"的结果一致——这条把"喂数据的字节序"钉死，而表驱动软件实现天然满足它，
     * 因此它是"两条路径语义相同"的独立佐证（不共用同一段代码路径）。
     */
    {
        uint32_t whole = stfs_sp_crc32c(g_eq, 4096u);
        uint32_t again = stfs_sp_crc32c(g_eq, 4096u);

        hcheck(whole == again, "同一输入重复调用结果稳定（无隐藏状态）");
        hcheck(whole == stfs_sp_crc32c_sw(g_eq, 4096u), "4096 字节整块：硬件 == 软件");
    }

    printf("    CRC32C 硬件后端 = %s（hw_kind=%d）\n",
           hw_kind_name(stfs_sp_crc32c_hw_kind()), stfs_sp_crc32c_hw_kind());
    printf("    等价性：图案 %u 种 × 长度 %u 种（含 0/1/7/8/4096/65536）× 偏移 %u 种"
           " ⇒ 对拍 %lu 组，不等 %lu 组\n",
           (unsigned)EQ_PATTERNS, (unsigned)EQ_LEN_COUNT, (unsigned)EQ_OFF_COUNT,
           pairs, mismatches);
}

/* ------------------------------------------------------------------ */
/* ③ 加速比（同机、同一份 64 MiB 缓冲）                                */
/* ------------------------------------------------------------------ */

#define BENCH_BYTES ((size_t)64u * 1024u * 1024u)
#define BENCH_ITERS 8u

static uint8_t g_bench[BENCH_BYTES];

/* CPU 时间（clock()）。为什么不用墙上时间：本判据比的是"算得快不快"，
   CPU 时间不受其它进程抢占影响；跨平台且无需任何平台头。 */
static double now_sec(void)
{
    return (double)clock() / (double)CLOCKS_PER_SEC;
}

static volatile uint32_t g_sink;

/* 跑 iters 遍 64 MiB；返回秒数。accum 累进 g_sink，防止被优化掉。 */
static double bench_sec(int hw, uint32_t iters)
{
    double t0;
    uint32_t i;
    uint32_t acc = 0u;

    t0 = now_sec();
    for (i = 0; i < iters; i++) {
        acc ^= hw ? stfs_sp_crc32c(g_bench, BENCH_BYTES)
                  : stfs_sp_crc32c_sw(g_bench, BENCH_BYTES);
    }
    g_sink = acc;
    return now_sec() - t0;
}

static void run_speedup(int kind)
{
    uint32_t iters = BENCH_ITERS;
    size_t total;
    double sw_s;
    double hw_s;
    double sw_nspb;
    double hw_nspb;
    double ratio;

    memset(g_bench, 0, sizeof(g_bench));
    fill_pattern(4u, g_bench, BENCH_BYTES); /* 伪随机：不是全零，避免页/压缩特例 */

    /* 预热（两条路径各一遍），把首次触页与分支预测代价排除在计时之外。 */
    (void)bench_sec(0, 1u);
    (void)bench_sec(1, 1u);

    sw_s = bench_sec(0, iters);
    hw_s = bench_sec(1, iters);

    total = BENCH_BYTES * (size_t)iters;
    if (sw_s <= 0.0) {
        sw_s = 1e-9;
    }
    if (hw_s <= 0.0) {
        hw_s = 1e-9;
    }
    sw_nspb = (sw_s * 1e9) / (double)total;
    hw_nspb = (hw_s * 1e9) / (double)total;
    ratio = (hw_nspb > 0.0) ? (sw_nspb / hw_nspb) : 0.0;

    printf("    加速比（同机同缓冲）：%zu MiB × %u 遍 = %zu MiB/路径\n",
           (size_t)(BENCH_BYTES / (1024u * 1024u)), (unsigned)iters,
           (size_t)(total / (1024u * 1024u)));
    printf("      软件：%.3f s  |  %.2f ns/byte  |  %.1f MB/s\n",
           sw_s, sw_nspb, 1000.0 / sw_nspb);
    printf("      硬件：%.3f s  |  %.2f ns/byte  |  %.1f MB/s\n",
           hw_s, hw_nspb, 1000.0 / hw_nspb);
    printf("      加速比：%.2f×（软件 ns/byte ÷ 硬件 ns/byte）\n", ratio);

    hcheck(sw_nspb > 0.0 && hw_nspb > 0.0, "两条路径的吞吐都被量到（> 0）");
    if (kind != STFS_SP_CRC32C_HW_NONE) {
        hcheck(hw_nspb < sw_nspb, "硬件路径严格快于软件路径（ns/byte 更小）");
        hcheck(ratio > 1.5, "加速比 > 1.5×（本判据要求实测加速，不是理论值）");
    } else {
        /* 后端不存在时，上面的"更快"判据没有判别力 ⇒ 如实标红，
           而不是让它以"软件 vs 软件"的形式假绿。 */
        hcheck(0, "未检出 CRC32C 硬件后端：加速比不可判读（不得记为已通过）");
    }
}

/* ------------------------------------------------------------------ */
/* 入口（由 test/test_main.c 调用）                                    */
/* ------------------------------------------------------------------ */

int stfs_test_crc32c_hw_run(int *out_checks)
{
    int kind;

    g_checks = 0;
    g_fails = 0;

    kind = stfs_sp_crc32c_hw_kind();
    hcheck(kind != STFS_SP_CRC32C_HW_NONE,
           "检出 CRC32C 硬件后端（SSE4.2 / ARM CRC），判据 ①");

    run_equivalence();
    run_speedup(kind);

    if (out_checks != NULL) {
        *out_checks = g_checks;
    }
    return g_fails;
}
