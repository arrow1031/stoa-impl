/*
 * test/test_guid.c — `AC-D0.1`（GUID 双向往返）/ `AC-D0.2`（本 FS 标识盘上序逐字节）
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`。
 *
 * 本文件同时是全包测试的**唯一运行器**（`main`）：`verify/stfs_pkg.py` 把
 * `SPEC.tests` 的全部源链成**同一个**可执行文件 ⇒ 全包只能有一个 `main`，
 * 其余用例文件各导出 `d0_run_*()` 具名入口（教训见 `COORDINATION.md` §5.8 / §7 #62）。
 *
 * 纪律：用例必须有牙——每个正例都配一个**能红的负对照**；负对照打印
 * `[D0-AC-D0.<n>-NEG] PASS` 表示"如期报错/如期报差异"。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "d0_guid.h"
#include "stfs.h"
#include <stdio.h>

/* 各用例文件导出的具名入口（不引入共享测试头：见包 README 的说明） */
int d0_run_guid_independent(void);
int d0_run_mbr(void);
int d0_run_gpt(void);
int d0_run_gpt_independent(void);
/* 2026-11-27：外部权威生成器（Windows Initialize-Disk）造的 GPT 回归 —— test_gpt_extwin.c */
int d0_run_gpt_extwin(void);
int d0_run_align(void);
int d0_run_types(void);
int d0_run_blocksize(void);
int d0_run_volume(void);
int d0_run_format(void);
int d0_run_vformat(void);   /* AC-D0.32 / .33：格式化标志位（零化 / 回读校验） */
void d0_run_marker(void);   /* AC-D0.36（1a）：意图记录与补全动作的纯逻辑 */
int d0_run_static(void);

static int g_fail;
static int g_checks;

static void d0_expect(int cond, const char *what)
{
    g_checks++;
    if (cond == 0) {
        g_fail++;
        printf("    FAIL %s\n", what);
    }
}

static void d0_hex(const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        printf("%02x", (unsigned)b[i]);
    }
}

static int d0_same(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static void d0_zero(uint8_t *p, uint32_t n)
{
    uint32_t i;
    for (i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

/*
 * 把 `STFS_GPT_TYPE_GUID`（形如 "13073c46-c0da-4696-817f-6d12902515e3"）解析成
 * 16 字节**显示序**。这是**测试侧的独立复算**（`10-公共约定` §14.4 表内永久允许）：
 * 它让"用例里的字面量"与"单一事实源 stfs.h"之间有一条机器可核对的链。
 */
static int d0_hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int d0_parse_guid_string(const char *s, uint8_t out[D0_GUID_BYTES])
{
    uint32_t n = 0u;
    int hi = -1;
    while (*s != '\0') {
        int v;
        if (*s == '-') {
            s++;
            continue;
        }
        v = d0_hexval(*s);
        if (v < 0) {
            return 0;
        }
        if (hi < 0) {
            hi = v;
        } else {
            if (n >= D0_GUID_BYTES) {
                return 0;
            }
            out[n] = (uint8_t)(((uint32_t)hi << 4) | (uint32_t)v);
            n++;
            hi = -1;
        }
        s++;
    }
    return (n == D0_GUID_BYTES) ? 1 : 0;
}

/*
 * 两串字节**逐字节**取自 `10-公共约定.md` §3（分区标识表）与 §16.5（GUID 字节序契约）：
 *   显示序 13 07 3c 46 c0 da 46 96 81 7f 6d 12 90 25 15 e3
 *   盘上序 46 3c 07 13 da c0 96 46 81 7f 6d 12 90 25 15 e3
 * 夹具里出现受限字面量属 `AC-D0.16` 明文允许的例外（已按 §3 标注来源）。
 */
static const uint8_t D0_GUID_DISPLAY_LITERAL[D0_GUID_BYTES] = {
    0x13u, 0x07u, 0x3cu, 0x46u, 0xc0u, 0xdau, 0x46u, 0x96u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};
static const uint8_t D0_GUID_ONDISK_LITERAL[D0_GUID_BYTES] = {
    0x46u, 0x3cu, 0x07u, 0x13u, 0xdau, 0xc0u, 0x96u, 0x46u,
    0x81u, 0x7fu, 0x6du, 0x12u, 0x90u, 0x25u, 0x15u, 0xe3u
};

/* ---------------------------------------------------------------- AC-D0.1 */

static void d0_case_roundtrip(void)
{
    uint8_t d[D0_GUID_BYTES];
    uint8_t disk[D0_GUID_BYTES];
    uint8_t back[D0_GUID_BYTES];
    uint32_t s = 0x12345678u;
    uint32_t k, j;
    uint32_t n = 0u;
    int f0 = g_fail;

    /* ① 规范样例：双向恒等（to_disk(from_disk(b)) == b 且 from_disk(to_disk(b)) == b） */
    d0_guid_display_to_disk(D0_GUID_DISPLAY_LITERAL, disk);
    d0_guid_disk_to_display(disk, back);
    d0_expect(d0_same(back, D0_GUID_DISPLAY_LITERAL, D0_GUID_BYTES) == 1,
              "样例：盘上序 → 显示序 回转一致");
    d0_guid_disk_to_display(D0_GUID_DISPLAY_LITERAL, back);
    d0_guid_display_to_disk(back, disk);
    d0_expect(d0_same(disk, D0_GUID_DISPLAY_LITERAL, D0_GUID_BYTES) == 1,
              "样例：显示序 → 盘上序 回转一致");
    n += 2u;

    /* ② ≥ 32 组**确定性**伪随机样本（自备 LCG：不依赖宿主随机数） */
    for (k = 0u; k < 32u; ++k) {
        for (j = 0u; j < D0_GUID_BYTES; ++j) {
            s = (s * 1664525u) + 1013904223u;
            d[j] = (uint8_t)(s >> 24);
        }
        d0_guid_display_to_disk(d, disk);
        d0_guid_disk_to_display(disk, back);
        d0_expect(d0_same(back, d, D0_GUID_BYTES) == 1, "伪随机：盘上序回转一致");
        d0_guid_disk_to_display(d, back);
        d0_guid_display_to_disk(back, disk);
        d0_expect(d0_same(disk, d, D0_GUID_BYTES) == 1, "伪随机：显示序回转一致");
        n += 2u;
    }

    printf("[D0-AC-D0.1] %s roundtrip=%u\n", (g_fail == f0) ? "PASS" : "FAIL", (unsigned)n);
}

static void d0_case_roundtrip_neg(void)
{
    uint8_t d[D0_GUID_BYTES];
    uint8_t disk[D0_GUID_BYTES];
    uint8_t back[D0_GUID_BYTES];
    uint32_t k, j;
    int f0 = g_fail;

    /* ① 零 GUID（全 0x00）与全 0xFF */
    d0_zero(d, D0_GUID_BYTES);
    d0_guid_display_to_disk(d, disk);
    d0_guid_disk_to_display(disk, back);
    d0_expect(d0_same(back, d, D0_GUID_BYTES) == 1, "零 GUID 往返");
    for (j = 0u; j < D0_GUID_BYTES; ++j) {
        d[j] = 0xFFu;
    }
    d0_guid_display_to_disk(d, disk);
    d0_guid_disk_to_display(disk, back);
    d0_expect(d0_same(back, d, D0_GUID_BYTES) == 1, "全 0xFF GUID 往返");

    /*
     * ② 前 3 个字段首字节**互不相等**的样本：逐个字段核对置换。
     * 若实现漏了某个字段的端序翻转（或"原样直传"），下面任一条断言必红。
     */
    for (k = 0u; k < 8u; ++k) {
        d0_zero(d, D0_GUID_BYTES);
        d[0] = (uint8_t)(0x11u + k);        /* Data1 首字节 */
        d[3] = (uint8_t)(0x22u + k);        /* Data1 末字节 */
        d[4] = (uint8_t)(0x44u + k);        /* Data2 首字节 */
        d[5] = (uint8_t)(0x55u + k);        /* Data2 末字节 */
        d[6] = (uint8_t)(0x77u + k);        /* Data3 首字节 */
        d[7] = (uint8_t)(0x88u + k);        /* Data3 末字节 */
        d[8] = 0xA1u;
        d[15] = 0xB2u;
        d0_expect(d[0] != d[4] && d[4] != d[6] && d[0] != d[6],
                  "样本构造：三个字段首字节互不相等");
        d0_guid_display_to_disk(d, disk);
        d0_expect(disk[0] == d[3] && disk[1] == d[2] && disk[2] == d[1] && disk[3] == d[0],
                  "Data1（4 B）必须整体反转");
        d0_expect(disk[4] == d[5] && disk[5] == d[4], "Data2（2 B）必须反转");
        d0_expect(disk[6] == d[7] && disk[7] == d[6], "Data3（2 B）必须反转");
        d0_expect(disk[8] == d[8] && disk[15] == d[15], "Data4（8 B）必须原序");
    }
    printf("[D0-AC-D0.1-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- AC-D0.2 */

static void d0_case_ondisk(void)
{
    uint8_t disk[D0_GUID_BYTES];
    uint8_t back[D0_GUID_BYTES];
    uint8_t from_string[D0_GUID_BYTES];
    uint32_t j;
    int f0 = g_fail;

    d0_guid_display_to_disk(D0_GUID_DISPLAY_LITERAL, disk);
    for (j = 0u; j < D0_GUID_BYTES; ++j) {
        d0_expect(disk[j] == D0_GUID_ONDISK_LITERAL[j], "盘上序逐字节必须与 §16.5 一致");
    }
    d0_guid_disk_to_display(D0_GUID_ONDISK_LITERAL, back);
    for (j = 0u; j < D0_GUID_BYTES; ++j) {
        d0_expect(back[j] == D0_GUID_DISPLAY_LITERAL[j], "显示序逐字节必须与 §16.5 一致");
    }
    /* 与单一事实源钉住：stfs.h 的 STFS_GPT_TYPE_GUID 字符串 == 用例里的显示序字面量 */
    d0_expect(d0_parse_guid_string(STFS_GPT_TYPE_GUID, from_string) == 1,
              "STFS_GPT_TYPE_GUID 可解析为 16 字节");
    for (j = 0u; j < D0_GUID_BYTES; ++j) {
        d0_expect(from_string[j] == D0_GUID_DISPLAY_LITERAL[j],
                  "用例字面量 == stfs.h 单一事实源（显示序）");
    }
    printf("[D0-AC-D0.2] %s display=", (g_fail == f0) ? "PASS" : "FAIL");
    d0_hex(D0_GUID_DISPLAY_LITERAL, D0_GUID_BYTES);
    printf(" ondisk=");
    d0_hex(D0_GUID_ONDISK_LITERAL, D0_GUID_BYTES);
    printf("\n");
}

static void d0_case_ondisk_neg(void)
{
    uint8_t disk[D0_GUID_BYTES];
    int f0 = g_fail;

    d0_guid_display_to_disk(D0_GUID_DISPLAY_LITERAL, disk);
    /* 若实现"原样直传"（不做任何端序处理），首 4 字节会与显示序相同 ⇒ 本条必红 */
    d0_expect(!(disk[0] == D0_GUID_DISPLAY_LITERAL[0] &&
                disk[1] == D0_GUID_DISPLAY_LITERAL[1] &&
                disk[2] == D0_GUID_DISPLAY_LITERAL[2] &&
                disk[3] == D0_GUID_DISPLAY_LITERAL[3]),
              "盘上序首 4 字节必须**不同于**显示序首 4 字节（原样直传必红）");
    d0_expect(disk[8] == D0_GUID_DISPLAY_LITERAL[8], "Data4 段不得被改动");
    printf("[D0-AC-D0.2-NEG] %s\n", (g_fail == f0) ? "PASS" : "FAIL");
}

/* ---------------------------------------------------------------- 运行器 */

int main(void)
{
    int fails = 0;
    int file_fail;

    /* 哨兵：**只有测试二进制**会打印这一行。`build.py` 的 AC 齐备性判据用它区分
     * "用例跑过了但某条标记没打印" 与 "这次根本没跑到用例"（--skip-tests / 链接失败 / 无输出）。
     * 为什么不用 "[D0-AC-" 这种前缀判断：`build.py` 自己的判据也会打印 AC 标记，
     * 前缀在"没跑用例"时照样存在 ⇒ 会把"没跑到"误判成"没打印"。 */
    printf("[D0-TEST-BINARY] ran\n");
    printf("==== D0-卷与分区管理 · 验收用例（纯逻辑层：不开设备 / 不做 IO / 零动态分配）====\n");

    d0_case_roundtrip();          /* AC-D0.1 正例 + AC-D0.1-NEG 见下 */
    d0_case_roundtrip_neg();
    d0_case_ondisk();             /* AC-D0.2 */
    d0_case_ondisk_neg();

    fails += d0_run_guid_independent();
    fails += d0_run_mbr();
    fails += d0_run_gpt();
    fails += d0_run_gpt_independent();
    /* 2026-11-27：**外部权威生成器**造的 GPT（Windows）回归 —— 见 test_gpt_extwin.c */
    fails += d0_run_gpt_extwin();
    fails += d0_run_align();
    fails += d0_run_types();
    fails += d0_run_blocksize();
    fails += d0_run_volume();
    fails += d0_run_format();
    fails += d0_run_vformat();    /* AC-D0.32 / .33：格式化标志位的实现与有牙 */
    d0_run_marker();              /* AC-D0.36（1a）：意图记录与补全动作的纯逻辑 */
    fails += d0_run_static();

    file_fail = g_fail;
    fails += file_fail;
    printf("==== 检查项 %d；失败项 %d（本文件 %d，其它用例文件 %d）====\n",
           g_checks, fails, file_fail, fails - file_fail);
    return (fails == 0) ? 0 : 1;
}
