/* slice_bridge_test.c —— task-206（驱动双向桥 P0）六条收口的 mock 回归。
 *
 * 判据来源：windows-driver/stfs_win.c 里六个 @slice:begin/end bridge-* 之间的**生产原文**，
 * 由 gen_slice.py 机械抽取后与本 mock 一起编译执行 —— 不做静态正则判定。
 *
 * 为什么是纯函数：这六条在执行体里各自是一个「决定必须怎么答」的判定（闸门 / 延后 /
 * 如实拒绝 / 派生 / 探针结论 / 收场状态）。判定不碰状态（不读盘、不取锁、不看 IRP），
 * 所以能脱离 WDK 编进用户态；生产侧调用点只负责把事实喂进来、按返回值执行。
 * 装配本身（哪个 handler 调它）由 run_bridge_p0_test.py 的静态段钉住，两段缺一不可。
 *
 * 每条判据都带「改前读数」：那一条是**旧行为的形状**，改回去（变异）就会红，
 * 见 run_bridge_p0_test.py 的 MUTANTS（--self-test 默认跑）。
 */
#include "mock_win_types.h"   /* NTSTATUS / STATUS_* / UCHAR / BOOLEAN / PASSIVE_LEVEL */
#include "../vol_access_state.h"   /* STFS_VOL_UNKNOWN/RW/...：唯一真源（驱动与离线用例共用） */

/* 切片里只用到这两个 WDK 原语（mock_win_types.h 不提供 GUID / Rtl* —— 各切片自备，
 * 与 slice_quota_test.c 同一约定）。 */
typedef struct _GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} GUID;
#define RtlCopyMemory(d, s, n)  memcpy((d), (s), (size_t)(n))
#define RtlEqualMemory(a, b, n) (memcmp((a), (b), (size_t)(n)) == 0)
#ifndef STATUS_BUFFER_OVERFLOW
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005L)
#endif
#ifndef STATUS_NO_MORE_FILES
#define STATUS_NO_MORE_FILES   ((NTSTATUS)0x80000006L)
#endif
#ifndef APC_LEVEL
#define APC_LEVEL 1
#endif

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_bridge.inc"
#endif
#include SLICE_INC_FILE

static int g_checks, g_fail;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

/* 卷 uuid 取一组**有位差**的字节：任何「少读 8 字节 / 读错偏移」都会立刻体现在读数上。 */
static const UCHAR kUuid[16] = {
    0x9au, 0x8bu, 0x7cu, 0x6du, 0x5eu, 0x4fu, 0x30u, 0x21u,
    0x12u, 0x03u, 0xf4u, 0xe5u, 0xd6u, 0xc7u, 0xb8u, 0xa9u
};

/* 十六进制打印：交付档要的是「两次读数」，不是「assert 相等」。 */
static void dump_hex(const char *tag, const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    printf("  %s=", tag);
    for (i = 0u; i < n; i++) { printf("%02x%s", b[i], (i + 1u == n) ? "" : "-"); }
    printf("\n");
}

int main(void)
{
    UCHAR tagged_a[STFS_WIN_IDENT_BYTES];
    UCHAR tagged_b[STFS_WIN_IDENT_BYTES];
    UCHAR raw16[STFS_WIN_IDENT_BYTES];
    GUID  guid_a, guid_b;
    ULONG info;

    printf("== ① 卷身份：一个派生点、两个面（task-206 ①）==\n");
    StfsWinIdentFromUuid(kUuid, tagged_a);
    StfsWinIdentFromUuid(kUuid, tagged_b);
    StfsWinIdentStableGuid(tagged_a, &guid_a);   /* provider 面（MountMgr 三问）的读数 */
    StfsWinIdentStableGuid(tagged_b, &guid_b);   /* 卷设备面（我们自己的卷 FDO）的读数 */
    dump_hex("① 读数A(provider StableGuid)", &guid_a, sizeof(guid_a));
    dump_hex("① 读数B(voldev   StableGuid)", &guid_b, sizeof(guid_b));
    CHECK(memcmp(&guid_a, &guid_b, sizeof(GUID)) == 0,
          "① 同一个卷两种问法给出**同一个** GUID");
    CHECK(memcmp(&guid_a, kUuid, 16u) == 0,
          "① StableGuid 就是盘上 uuid 那 16 B（不是 tag 那 8 B、不是后半段）");
    CHECK(memcmp(tagged_a, "STFSVOL1", 8u) == 0 && memcmp(tagged_a + 8, kUuid, 16u) == 0,
          "① UniqueId 线上形态 = STFSVOL1 + uuid（24 B）");
    CHECK(StfsWinIdentTagOk(tagged_a) == TRUE, "① 合法 24 B 带 tag ⇒ 形状通过");
    memset(raw16, 0, sizeof(raw16));
    memcpy(raw16, kUuid, 16u);
    CHECK(StfsWinIdentTagOk(raw16) == FALSE, "① 裸 16 B（无 tag）⇒ 形状不对（改前照抄进系统）");
    CHECK(memcmp(StfsWinIdentUuid(tagged_a), StfsWinIdentUuid(tagged_b), 16u) == 0,
          "① 子卷去重：同一卷命中（两次传的 24 B 各自独立构造）");
    CHECK(memcmp(tagged_a + 8, tagged_b, 16u) != 0,
          "① 改前读数：拿 +8 偏移比「传入的 24 B 前 16 B」⇒ 同一卷永不命中（旧缺陷）");

    printf("== ② 卸载后 I/O 闸门（task-206 ②）==\n");
    CHECK(StfsWinIoGateOpen(0, STFS_VOL_RW) == FALSE, "② 库没打开 ⇒ 闸门关");
    CHECK(StfsWinIoGateOpen(1, STFS_VOL_UNKNOWN) == FALSE,
          "② 已卸载（UNKNOWN）⇒ 闸门关（改前只看 opened ⇒ TRUE = 卸载后还能读写）");
    CHECK(StfsWinIoGateOpen(1, STFS_VOL_PROBING) == TRUE, "② 挂载中（PROBING）⇒ 闸门开");
    CHECK(StfsWinIoGateOpen(1, STFS_VOL_RW) == TRUE, "② RW 挂载 ⇒ 闸门开");
    CHECK(StfsWinIoGateOpen(1, STFS_VOL_RO_DEGRADED) == TRUE, "② 只读降级仍可读 ⇒ 闸门开");
    CHECK(StfsWinIoGateOpen(1, STFS_VOL_RO_REQUIRED) == TRUE, "② RO_REQUIRED 仍可读 ⇒ 闸门开");

    printf("== ③ paging 写与读同一条规则（task-206 ③）==\n");
    CHECK(StfsWinPagingNeedsDefer(1u, (ULONG)APC_LEVEL) != 0u,
          "③ paging 在 APC_LEVEL ⇒ 必须延后到 PASSIVE（读与写同一张表）");
    CHECK(StfsWinPagingNeedsDefer(1u, (ULONG)DISPATCH_LEVEL) != 0u,
          "③ paging 在 DISPATCH_LEVEL ⇒ 必须延后");
    CHECK(StfsWinPagingNeedsDefer(1u, (ULONG)PASSIVE_LEVEL) == 0u,
          "③ paging 已在 PASSIVE ⇒ 原地走（worker 回来不会二次转交）");
    CHECK(StfsWinPagingNeedsDefer(0u, (ULONG)APC_LEVEL) == 0u,
          "③ 非 paging ⇒ 不延后（普通 I/O 路径逐字不变）");

    printf("== ④ 节互斥：拿不到就如实回答（task-206 ④）==\n");
    CHECK(StfsWinSectionLockPlan(0u, 0u, 0u) == TRUE,
          "④ 没有 stream ⇒ 无需串行化（TRUE 是诚实的）");
    CHECK(StfsWinSectionLockPlan(1u, 0u, 0u) == TRUE, "④ 锁未初始化 ⇒ TRUE");
    CHECK(StfsWinSectionLockPlan(1u, 1u, 1u) == TRUE, "④ 低 IRQL ⇒ 拿锁并宣称已获得");
    CHECK(StfsWinSectionLockPlan(1u, 1u, 0u) == FALSE,
          "④ 高 IRQL 拿不到锁 ⇒ 如实拒绝（改前 return TRUE = 谎报已获得）");

    printf("== ⑤ 出参缓冲：探不通就不认（task-206 ⑤）==\n");
    CHECK(StfsWinOutBufPlan(1u, 1u, 1u) == STFS_WIN_OUTBUF_MDL, "⑤ 三态齐 ⇒ 用 MDL");
    CHECK(StfsWinOutBufPlan(0u, 1u, 1u) == STFS_WIN_OUTBUF_SYSBUF, "⑤ 无 MDL ⇒ 用 SystemBuffer");
    CHECK(StfsWinOutBufPlan(0u, 0u, 1u) == STFS_WIN_OUTBUF_USER,
          "⑤ 只剩 UserBuffer ⇒ 必须走 ProbeForWrite");
    CHECK(StfsWinOutBufPlan(0u, 0u, 0u) == STFS_WIN_OUTBUF_NONE, "⑤ 三种都空 ⇒ 没有可用缓冲");
    CHECK(StfsWinOutBufUse(STFS_WIN_OUTBUF_USER, 0u) == STFS_WIN_OUTBUF_NONE,
          "⑤ 探针失败 ⇒ 不认（改前把用户态 VA 直接当内核缓冲写）");
    CHECK(StfsWinOutBufUse(STFS_WIN_OUTBUF_USER, 1u) == STFS_WIN_OUTBUF_USER,
          "⑤ 探针成功 ⇒ 认");
    CHECK(StfsWinOutBufUse(STFS_WIN_OUTBUF_SYSBUF, 0u) == STFS_WIN_OUTBUF_SYSBUF,
          "⑤ 非 User 来源不受探针结论影响");

    printf("== ⑥ 目录预算用尽：不是「没有更多」（task-206 ⑥ / task-230 收口）==\n");
    info = 123u;
    CHECK(StfsWinDirBudgetStop(&info) == STATUS_BUFFER_OVERFLOW && info == 0u,
          "⑥ 预算用尽 ⇒ BUFFER_OVERFLOW + Information=0（还有更多，重试续扫；改前回 NO_MORE_FILES = 静默截断）");
    CHECK(StfsWinDirBudgetStop(NULL) == STATUS_BUFFER_OVERFLOW,
          "⑥ info_out 为 NULL 也不崩（仍如实回 BUFFER_OVERFLOW）");

    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
