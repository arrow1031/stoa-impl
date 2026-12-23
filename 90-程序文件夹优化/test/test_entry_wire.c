/*
 * test/test_entry_wire.c —— 包 90（程序文件夹优化）批 W3 证据用例：
 *   程序标记与长期稳定区的**落盘侧**（父日志条目布局接线）
 * ============================================================================
 * 覆盖（三条 AC 的**落盘侧**；AC 的**模型侧**分别由批 90-B / 90-C 的用例负责）：
 *   `AC-90.1`~`.5`  程序标记的 1 字节字段真正落进**父日志条目**（包 50 的 `type` @+13），
 *                  冷启动复读仍可区分"未设置 / 显式非程序 / 显式程序"
 *                  ⇒ 继承 / 改父即跟随 / 显式覆盖不跟随 在盘上成立；
 *   `AC-90.12`      长期稳定区（起始簇 + 簇数）落进父日志条目，冷启动复读后 **LBA 稳定**。
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_entry_wire_tests(int *out_checks, int *out_fails)`，
 * 由 `test/test_detect.c` 的唯一 main 调用。
 *
 * 口径（重要 —— 免得把"测试侧复算"读成"实现"）：
 *   · 父日志条目的**字节布局**归包 50（`stfs_journal_layout.h`）。本用例**只引用**它的
 *     常量与字段偏移（`offsetof` / `sizeof`），并按 §14.4 允许的"测试侧独立复算"
 *     自己打包/解包 —— 本包**不链接** 50 的实现（不把别包的源塞进本包测试）。
 *   · 本包在落盘侧**实现**的是两处（生产代码，各只有一处实现点）：
 *       `stfs_prog_mark_entry_type()`   —— 三态标记 → `type` 字节（`mark.c`）
 *       `stfs_prog_region_entry_fits()` —— "这段区记得下吗"（32 位长度上限，`layout.c`）
 *   · 校验字节（+12，CRC32C 低 8 位）**本用例不重算**：那是包 50 的 `AC-50.3` 的证据面，
 *     在这里重算就是"第二个实现点"（§14.4 禁止）。故本用例只钉住**本包拥有的字段**
 *     （起始簇 / 簇数 / 状态 / 类型标记）。
 */

#include <stdio.h>
#include <stddef.h>
#include "stfs_proglayout.h"
#include "stfs_progdetect.h"
#include "stfs_progdetect_internal.h"   /* 包内 SPI：stfs_prog_mark_entry_type()（2026-11-13 表面收窄） */

#define W_ENTRY_BYTES ((uint32_t)STFS_JOURNAL_PARENT_ENTRY_BYTES)

static int w_checks = 0;
static int w_fails = 0;

#define W_EXPECT(cond) \
    do { w_checks++; if (!(cond)) { w_fails++; } } while (0)

static void w_mark(const char *ac, int fails_before, const char *detail)
{
    printf("[90-%s] %s %s\n", ac, (w_fails == fails_before) ? "PASS" : "FAIL", detail);
}

/* ================================================================== */
/* 测试侧独立打包 / 解包（偏移取自 offsetof、宽度取自 sizeof；不调 50 的实现） */
/* ================================================================== */

static void w_put_u64le(uint8_t *p, uint64_t v)
{
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

static void w_put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint64_t w_get_u64le(const uint8_t *p)
{
    uint64_t v = 0u;
    uint32_t i;

    for (i = 0u; i < 8u; i++) {
        v |= ((uint64_t)p[i]) << (8u * i);
    }
    return v;
}

static uint32_t w_get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/** 把一条"父日志条目"写成字节（= 落盘）。校验字节留 0（归包 50 的 AC-50.3）。 */
static void w_entry_pack(uint8_t out[W_ENTRY_BYTES], uint64_t child_cluster,
                         uint32_t length_clusters, uint8_t state, uint8_t type)
{
    uint32_t i;

    for (i = 0u; i < W_ENTRY_BYTES; i++) {
        out[i] = 0u;
    }
    w_put_u64le(out + offsetof(stfs_journal_parent_entry_t, child_cluster), child_cluster);
    w_put_u32le(out + offsetof(stfs_journal_parent_entry_t, length_clusters), length_clusters);
    out[offsetof(stfs_journal_parent_entry_t, state)] = state;
    out[offsetof(stfs_journal_parent_entry_t, type)] = type;
}

/** 冷启动复读：**只**从字节里把四个字段读回来（不看任何内存态）。 */
static void w_entry_unpack(const uint8_t in[W_ENTRY_BYTES], uint64_t *child_cluster,
                           uint32_t *length_clusters, uint8_t *state, uint8_t *type)
{
    *child_cluster = w_get_u64le(in + offsetof(stfs_journal_parent_entry_t, child_cluster));
    *length_clusters = w_get_u32le(in + offsetof(stfs_journal_parent_entry_t, length_clusters));
    *state = in[offsetof(stfs_journal_parent_entry_t, state)];
    *type = in[offsetof(stfs_journal_parent_entry_t, type)];
}

/* ================================================================== */
/* AC-90.5 落盘侧：三态标记在盘上**可区分**（继承语义的盘上前提）        */
/* ================================================================== */

static void w_ac90_5_three_state_on_disk(void)
{
    static const uint32_t marks[3] = {STFS_PROG_MARK_UNSET, STFS_PROG_MARK_EXPLICIT_FALSE,
                                      STFS_PROG_MARK_EXPLICIT_TRUE};
    static const uint8_t want[3] = {(uint8_t)STFS_JOURNAL_ENTRY_TYPE_UNSET,
                                    (uint8_t)STFS_JOURNAL_ENTRY_TYPE_NORMAL,
                                    (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PROGRAM};
    uint8_t types[3];
    uint8_t buf[W_ENTRY_BYTES];
    uint64_t child = 0u;
    uint32_t len = 0u;
    uint8_t st = 0u;
    uint8_t ty = 0u;
    uint32_t i;
    uint32_t j;
    int before = w_fails;

    printf("-- AC-90.5 落盘侧：三态标记 → 父日志条目 type 字节（冷启动可区分）--\n");

    /* ① 映射：三态 → 包 50 的 `type` 字节，且逐个与 50 的常量同值 */
    for (i = 0u; i < 3u; i++) {
        types[i] = 0xEEu;
        W_EXPECT(stfs_prog_mark_entry_type(marks[i], &types[i]) == STFS_OK);
        W_EXPECT(types[i] == want[i]);
    }
    /* 三值**两两不同** ⇒ 冷启动后"未设置"与"显式非程序"可区分（这就是第三值的全部理由） */
    for (i = 0u; i < 3u; i++) {
        for (j = i + 1u; j < 3u; j++) {
            W_EXPECT(types[i] != types[j]);
        }
    }

    /* ② 落盘 + 冷启动复读：逐标记写进父日志条目、再从字节读回，必须逐项相等 */
    for (i = 0u; i < 3u; i++) {
        w_entry_pack(buf, 4096u + i, (uint32_t)(3u + i),
                     (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, types[i]);
        w_entry_unpack(buf, &child, &len, &st, &ty);
        W_EXPECT(ty == types[i]);
        W_EXPECT(ty == want[i]);
        W_EXPECT(child == 4096u + i);
        W_EXPECT(len == (uint32_t)(3u + i));
        W_EXPECT(st == (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL);
    }

    /* ③ 标记必须**就在父日志条目里**（不是另存一处）：偏移锚在包 50 的结构上 */
    W_EXPECT(offsetof(stfs_journal_parent_entry_t, child_cluster) == 0u);
    W_EXPECT(offsetof(stfs_journal_parent_entry_t, type) < W_ENTRY_BYTES);
    W_EXPECT(sizeof(((stfs_journal_parent_entry_t *)0)->type) == 1u);
    W_EXPECT(sizeof(((stfs_journal_parent_entry_t *)0)->length_clusters) == 4u);

    /* ④ 负对照：非法标记必须被拒且**不写 out**（不猜测、不夹取） */
    ty = 0x5Au;
    W_EXPECT(stfs_prog_mark_entry_type(7u, &ty) == STFS_ERR_INVALID_ARG);
    W_EXPECT(ty == 0x5Au);
    W_EXPECT(stfs_prog_mark_entry_type(STFS_PROG_MARK_UNSET, NULL) == STFS_ERR_INVALID_ARG);

    /* ⑤ 负对照（有牙）：把"未设置"当成"显式非程序"写（= 旧二值域的做法）⇒ 三值两两不同这条立刻红 */
    W_EXPECT(want[0] != want[1]);

    w_mark("AC-90.5-落盘", before,
           "三态标记 → 父日志条目 type 字节（与包 50 常量同值、三值两两不同）并冷启动复读一致；"
           "负对照：非法标记被拒且不写 out");
}

/* ================================================================== */
/* AC-90.1~.4 落盘侧：从父日志条目字节**冷启动重建**再解析               */
/* ================================================================== */

/** 冷启动：只从"盘上字节"重建三层链的节点（节点的显式标记 = 父条目 type 字节）。 */
static void w_rebuild_from_disk(uint8_t disk[3][W_ENTRY_BYTES], stfs_prog_node_t *nodes,
                                stfs_prog_tree_t *tree)
{
    uint32_t i;

    for (i = 0u; i < 3u; i++) {
        nodes[i].struct_size = (uint32_t)sizeof(stfs_prog_node_t);
        /* ← 冷启动：**标记取自盘上字节**（同值域断言保证它可直接当 `STFS_PROG_MARK_*` 用） */
        nodes[i].mark = (uint32_t)disk[i][offsetof(stfs_journal_parent_entry_t, type)];
        nodes[i].parent = (i == 0u) ? STFS_PROG_NODE_ROOT : (i - 1u);
        nodes[i].folder_id = 100u + i;
        nodes[i].entry_index = i;
        nodes[i].reserved0 = 0u;
    }
    tree->struct_size = (uint32_t)sizeof(stfs_prog_tree_t);
    tree->count = 3u;
    tree->nodes = nodes;
}

/** 把第 `i` 层的显式标记写进它对应的父日志条目（落盘动作）。 */
static void w_write_mark(uint8_t disk[3][W_ENTRY_BYTES], uint32_t i, uint32_t mark)
{
    uint8_t t = 0u;

    W_EXPECT(stfs_prog_mark_entry_type(mark, &t) == STFS_OK);
    w_entry_pack(disk[i], 1000u + i, 4u, (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, t);
}

static void w_ac90_1_to_4_cold_start(void)
{
    static uint8_t disk[3][W_ENTRY_BYTES];
    static stfs_prog_node_t nodes[3];
    stfs_prog_tree_t tree;
    stfs_subject_t subj;
    uint32_t eff = 0xEEu;
    int before;
    int before2;

    printf("-- AC-90.1~.4 落盘侧：从父日志条目字节冷启动重建并解析 --\n");

    /* ---- AC-90.1 落盘侧：标记的**主体归属**仍恒为 PARENT_LOG_ENTRY ---- */
    before = w_fails;
    w_write_mark(disk, 0u, STFS_PROG_MARK_EXPLICIT_TRUE);
    w_write_mark(disk, 1u, STFS_PROG_MARK_UNSET);
    w_write_mark(disk, 2u, STFS_PROG_MARK_UNSET);
    w_rebuild_from_disk(disk, nodes, &tree);
    W_EXPECT(stfs_prog_mark_subject_of(&nodes[2], &subj) == STFS_OK);
    W_EXPECT(subj.kind == (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY); /* ← 不是文件夹主体 */
    W_EXPECT(subj.a == (uint64_t)nodes[2].folder_id);
    W_EXPECT(subj.b == (uint64_t)nodes[2].entry_index);
    w_mark("AC-90.1-落盘", before,
           "冷启动后标记仍属 PARENT_LOG_ENTRY（a=FolderId、b=条目下标），不动文件夹主体");

    /* ---- AC-90.2 落盘侧：第 0 层显式程序、第 1/2 层未设置 ⇒ 冷启动后解析出 1（继承）---- */
    before2 = w_fails;
    eff = 0xEEu;
    W_EXPECT(stfs_prog_mark_resolve(&tree, 2u, &eff) == STFS_OK);
    W_EXPECT(eff == 1u); /* ← 继承 */
    W_EXPECT(nodes[1].mark == STFS_PROG_MARK_UNSET); /* 未设置**没有**被复制成显式值 */
    W_EXPECT(nodes[2].mark == STFS_PROG_MARK_UNSET);
    w_mark("AC-90.2-落盘", before2,
           "冷启动后未显式设置的子项解析出父的标记（继承；子项 mark 仍是 UNSET，非复制）");

    /* ---- AC-90.3 落盘侧：改父条目的 type 字节 ⇒ 冷启动后子项**立即**跟随 ---- */
    before2 = w_fails;
    w_write_mark(disk, 0u, STFS_PROG_MARK_EXPLICIT_FALSE); /* 父：程序 → 非程序 */
    w_rebuild_from_disk(disk, nodes, &tree);
    eff = 0xEEu;
    W_EXPECT(stfs_prog_mark_resolve(&tree, 2u, &eff) == STFS_OK);
    W_EXPECT(eff == 0u); /* ← 立即跟随 */
    W_EXPECT(nodes[2].mark == STFS_PROG_MARK_UNSET);
    w_mark("AC-90.3-落盘", before2,
           "改父条目的 type 字节后冷启动，未显式覆盖的子项立即跟随（子项仍 UNSET）");

    /* ---- AC-90.4 落盘侧：第 1 层显式覆盖 ⇒ 祖先来回改也不跟随 ---- */
    before2 = w_fails;
    w_write_mark(disk, 1u, STFS_PROG_MARK_EXPLICIT_FALSE); /* 第 1 层显式覆盖为"非程序" */
    w_write_mark(disk, 0u, STFS_PROG_MARK_EXPLICIT_TRUE);  /* 祖先：非程序 → 程序 */
    w_rebuild_from_disk(disk, nodes, &tree);
    eff = 0xEEu;
    W_EXPECT(stfs_prog_mark_resolve(&tree, 2u, &eff) == STFS_OK);
    W_EXPECT(eff == 0u); /* ← 显式覆盖**不**跟随祖先 */
    /* 撤销覆盖 ⇒ 重新继承祖先 */
    w_write_mark(disk, 1u, STFS_PROG_MARK_UNSET);
    w_rebuild_from_disk(disk, nodes, &tree);
    eff = 0xEEu;
    W_EXPECT(stfs_prog_mark_resolve(&tree, 2u, &eff) == STFS_OK);
    W_EXPECT(eff == 1u);
    w_mark("AC-90.4-落盘", before2,
           "第 1 层显式覆盖后不跟随祖先（撤销覆盖后重新继承）—— 冷启动后成立");

    /* ---- 负对照（有牙）：把"未设置"落盘成"显式非程序"（旧二值域）⇒ 继承立刻失效 ---- */
    before2 = w_fails;
    w_write_mark(disk, 0u, STFS_PROG_MARK_EXPLICIT_TRUE);
    w_write_mark(disk, 1u, STFS_PROG_MARK_EXPLICIT_FALSE); /* ← 错：UNSET 被写成显式值 */
    w_write_mark(disk, 2u, STFS_PROG_MARK_EXPLICIT_FALSE);
    w_rebuild_from_disk(disk, nodes, &tree);
    eff = 0xEEu;
    W_EXPECT(stfs_prog_mark_resolve(&tree, 2u, &eff) == STFS_OK);
    W_EXPECT(eff == 0u); /* 二值域下"继承"读成"显式非程序" ⇒ 与 AC-90.2 的期望 1 相反 */
    w_mark("AC-90.2-落盘-负对照", before2,
           "把 UNSET 落盘成『显式非程序』（旧二值域）⇒ 继承语义失效（解析出 0 而非 1）");
}

/* ================================================================== */
/* AC-90.12 落盘接线：长期稳定区落进父日志条目 + 冷启动 LBA 稳定         */
/* ================================================================== */

static void w_ac90_12_region_on_disk(void)
{
    stfs_prog_region_pick_t pick;
    uint8_t buf[W_ENTRY_BYTES];
    uint8_t t = 0u;
    uint64_t child = 0u;
    uint32_t len = 0u;
    uint8_t st = 0u;
    uint8_t ty = 0u;
    int before = w_fails;

    printf("-- AC-90.12 落盘接线：长期稳定区 → 父日志条目（冷启动 LBA 稳定）--\n");

    pick.start_cluster = 2u;
    pick.clusters = 6u;
    pick.reserved_clusters = 0u;
    pick.scanned = 8u;
    pick.contiguous = 1u;

    /* ① 可记录性判据（落盘前置） */
    W_EXPECT(stfs_prog_region_entry_fits(&pick) == STFS_OK);

    /* ② 落盘 + 冷启动复读：起始簇与簇数逐项相等 ⇒ **LBA 稳定**（下次冷启动按它直读） */
    W_EXPECT(stfs_prog_mark_entry_type(STFS_PROG_MARK_EXPLICIT_TRUE, &t) == STFS_OK);
    w_entry_pack(buf, pick.start_cluster, (uint32_t)pick.clusters,
                 (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, t);
    w_entry_unpack(buf, &child, &len, &st, &ty);
    W_EXPECT(child == pick.start_cluster); /* ← LBA 稳定（起始簇不变） */
    W_EXPECT((uint64_t)len == pick.clusters);
    W_EXPECT(ty == (uint8_t)STFS_JOURNAL_ENTRY_TYPE_PROGRAM);
    W_EXPECT(st == (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL);

    /* ③ 边界：**恰好** `STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS` 簇记得下；
     *    起始簇 0（无对象哨兵）记不下 */
    pick.clusters = (uint64_t)STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS;
    W_EXPECT(stfs_prog_region_entry_fits(&pick) == STFS_OK);
    pick.start_cluster = 0u;
    W_EXPECT(stfs_prog_region_entry_fits(&pick) == STFS_ERR_INVALID_ARG);
    W_EXPECT(stfs_prog_region_entry_fits(NULL) == STFS_ERR_INVALID_ARG);

    /* ③b 加宽后的**正面实证**（批 B9 ③：`length_clusters` u16 → u32）：
     *    65536 簇在旧布局下"硬塞"会被截断成 0 簇（见 ④ 的截断实证），现在**原样
     *    记得下**，冷启动复读得到的就是那段大区 —— 这正是加宽要买到的东西。 */
    pick.start_cluster = 2u;
    pick.clusters = 65536u;
    W_EXPECT(stfs_prog_region_entry_fits(&pick) == STFS_OK);
    w_entry_pack(buf, pick.start_cluster, (uint32_t)pick.clusters,
                 (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, t);
    w_entry_unpack(buf, &child, &len, &st, &ty);
    W_EXPECT((uint64_t)len == 65536u); /* ← 不再截断成 0 */
    W_EXPECT((uint64_t)len == pick.clusters);

    /* ④ 负对照（有牙）：超 32 位上限 ⇒ 判据拒绝；而"硬塞"会**静默截断**成 0 簇
     *    —— 这正是"记得下"必须判、且必须在写盘前判的理由。 */
    pick.start_cluster = 2u;
    pick.clusters = (uint64_t)STFS_JOURNAL_ENTRY_MAX_LENGTH_CLUSTERS + 1u;
    W_EXPECT(stfs_prog_region_entry_fits(&pick) == STFS_ERR_INVALID_ARG);
    w_entry_pack(buf, pick.start_cluster, (uint32_t)pick.clusters,
                 (uint8_t)STFS_JOURNAL_ENTRY_STATE_NORMAL, t);
    w_entry_unpack(buf, &child, &len, &st, &ty);
    W_EXPECT(len == 0u); /* ← 静默截断的实证（(uint32_t)0x100000000 == 0） */

    /* ⑤ 落盘前置真的接进了"稳定性判据"入口：装不下的区必须被拒（fail-closed） */
    {
        static stfs_cluster_state_t probe[8];
        stfs_defrag_result_t res;
        uint64_t i;

        for (i = 0u; i < 8u; i++) {
            probe[i] = STFS_CLUSTER_USED;
        }
        /* `block_clusters` 与 `pick.clusters` 相等 ⇒ 通过入口的既有长度校验，
         * 于是必然走到**落盘前置**那一条（本探针不读 `probe[]`，因为它在读之前就被拒）。 */
        W_EXPECT(stfs_prog_kernel_placement_stable(&pick, 42u, STFS_VOLUME_BOOTABLE, probe,
                                                   pick.clusters, &res) == STFS_ERR_INVALID_ARG);
    }

    w_mark("AC-90.12-落盘", before,
           "长期稳定区（起始簇+簇数）落进父日志条目、冷启动复读一致（LBA 稳定）；"
           "加宽正面实证：65536 簇记得下且复读不截断；"
           "负对照：超 32 位上限记不下 ⇒ fail-closed（硬塞会截断成 0 簇）");
}

int stfs_run_entry_wire_tests(int *out_checks, int *out_fails)
{
    printf("==== 包 90 批 W3：落盘侧接线（父日志条目布局；AC-90.1~.5 / .12）====\n");

    w_ac90_5_three_state_on_disk();
    w_ac90_1_to_4_cold_start();
    w_ac90_12_region_on_disk();

    printf("== 包 90 批 W3 汇总：检查 %d 项，通过 %d，失败 %d ==\n", w_checks,
           w_checks - w_fails, w_fails);

    if (out_checks != NULL) {
        *out_checks = w_checks;
    }
    if (out_fails != NULL) {
        *out_fails = w_fails;
    }
    return w_fails;
}
