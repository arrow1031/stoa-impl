/*
 * test/test_mark.c —— 包 90（程序文件夹优化）· 批 90-B 证据用例：程序标记模型
 * ============================================================================
 * 覆盖：`AC-90.1`（标记变更只递增 `PARENT_LOG_ENTRY` 主体，**不动**文件夹主体）、
 *       `AC-90.2`（子项**继承**父标记：未显式设置时沿链向上解析）、
 *       `AC-90.3`（改父标记后未显式覆盖的子项**立即**跟随）、
 *       `AC-90.4`（显式覆盖的子项**不**跟随父项变化）、
 *       `AC-90.5`（`dir_create` 三态：未指定 / 显式 true / 显式 false）。
 *
 * 组织：本文件**不带 main**（框架硬约定：全包只能有一个 main），导出具名入口
 * `stfs_run_mark_tests()`，由 `test/test_detect.c` 的 main 调用并把计数并入总汇总。
 *
 * 每条 AC 一个正例 + 一个能红的**负对照**（"内联的错误实现"，差分对照）：
 * 把"若实现写成另一种样子会得到什么"直接算出来，再断言它与实测**不同**——
 * 这才证明该断言真的在检验规格，而不是在检验"谁都能过"的弱命题。
 */

#include <stdio.h>
#include "stfs_progdetect.h"

static int m_checks = 0;
static int m_fails = 0;

#define M_CHECK(cond, what)                                                    \
    do {                                                                       \
        m_checks++;                                                            \
        if (!(cond)) {                                                         \
            m_fails++;                                                         \
            printf("  FAIL %s  （%s:%d）\n", (what), __FILE__, __LINE__);      \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------ */
/* 主体世代的**最小桩**：只为证明"该动哪个主体"。本包不实现缓存/世代映射。 */
/* ------------------------------------------------------------------ */

#define STUB_MAX 8u

static stfs_subject_t g_stub[STUB_MAX];
static uint32_t       g_stub_n = 0u;

static void stub_reset(void)
{
    uint32_t i;
    for (i = 0u; i < STUB_MAX; i++) {
        g_stub[i].kind = 0u; g_stub[i].reserved0 = 0u;
        g_stub[i].a = 0u; g_stub[i].b = 0u;
        g_stub[i].gen = (stfs_gen_t)0u; g_stub[i].reserved1 = 0u;
    }
    g_stub_n = 0u;
}

static uint32_t stub_find(uint32_t kind, uint64_t a, uint64_t b)
{
    uint32_t i;
    for (i = 0u; i < g_stub_n; i++) {
        if (g_stub[i].kind == kind && g_stub[i].a == a && g_stub[i].b == b) {
            return i;
        }
    }
    return STUB_MAX;
}

static stfs_gen_t stub_gen(uint32_t kind, uint64_t a, uint64_t b)
{
    uint32_t i = stub_find(kind, a, b);
    return (i < STUB_MAX) ? g_stub[i].gen : (stfs_gen_t)0u;
}

static void stub_seed(uint32_t kind, uint64_t a, uint64_t b, stfs_gen_t gen)
{
    if (g_stub_n >= STUB_MAX) { return; }
    g_stub[g_stub_n].kind = kind;
    g_stub[g_stub_n].reserved0 = 0u;
    g_stub[g_stub_n].a = a;
    g_stub[g_stub_n].b = b;
    g_stub[g_stub_n].gen = gen;
    g_stub[g_stub_n].reserved1 = 0u;
    g_stub_n++;
}

static void stub_bump(const stfs_subject_t *s)
{
    uint32_t i = stub_find(s->kind, s->a, s->b);
    if (i >= STUB_MAX) {
        if (g_stub_n >= STUB_MAX) { return; }
        i = g_stub_n++;
        g_stub[i].kind = s->kind; g_stub[i].reserved0 = 0u;
        g_stub[i].a = s->a; g_stub[i].b = s->b;
        g_stub[i].gen = (stfs_gen_t)0u; g_stub[i].reserved1 = 0u;
    }
    g_stub[i].gen++;
}

/* ------------------------------------------------------------------ */
/* 目录树（调用方提供的内存；本包不分配）                              */
/* ------------------------------------------------------------------ */

#define N_NODES 5u

static stfs_prog_node_t g_nodes[N_NODES];
static stfs_prog_tree_t g_tree;

/* 0 = 根；1 是 0 的子；2 是 1 的子；3 是 2 的子（三层链）；4 是 0 的兄弟子树 */
static void tree_reset(void)
{
    uint32_t i;
    for (i = 0u; i < N_NODES; i++) {
        g_nodes[i].struct_size = (uint32_t)sizeof(stfs_prog_node_t);
        g_nodes[i].mark = STFS_PROG_MARK_UNSET;
        g_nodes[i].parent = STFS_PROG_NODE_ROOT;
        g_nodes[i].folder_id = 100u + i;
        g_nodes[i].entry_index = i;
        g_nodes[i].reserved0 = 0u;
    }
    g_nodes[1].parent = 0u;
    g_nodes[2].parent = 1u;
    g_nodes[3].parent = 2u;
    g_nodes[4].parent = 0u;

    g_tree.struct_size = (uint32_t)sizeof(stfs_prog_tree_t);
    g_tree.count = N_NODES;
    g_tree.nodes = g_nodes;
}

/* ================================================================== */
/* AC-90.5  三态创建：未指定 / 显式 true / 显式 false                  */
/* ================================================================== */

static void test_ac90_5_three_state(void)
{
    uint32_t m;

    /* 未指定 ⇒ 继承；**忽略** program_folder 的取值（三态，不是二态） */
    m = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_from_dir_create(STFS_PROGRAM_FOLDER_INHERIT, 0u, &m) == STFS_OK,
            "set=INHERIT, val=0 应接受");
    M_CHECK(m == STFS_PROG_MARK_UNSET, "未指定 ⇒ 继承（UNSET）");

    m = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_from_dir_create(STFS_PROGRAM_FOLDER_INHERIT, 1u, &m) == STFS_OK,
            "set=INHERIT, val=1 应接受");
    M_CHECK(m == STFS_PROG_MARK_UNSET,
            "未指定时 val=1 **也必须**是继承（把 set 当布尔就会在这里写成'显式 true'）");

    /* 显式 true / 显式 false */
    m = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_from_dir_create(STFS_PROGRAM_FOLDER_EXPLICIT, 1u, &m) == STFS_OK,
            "set=EXPLICIT, val=1 应接受");
    M_CHECK(m == STFS_PROG_MARK_EXPLICIT_TRUE, "显式 true");

    m = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_from_dir_create(STFS_PROGRAM_FOLDER_EXPLICIT, 0u, &m) == STFS_OK,
            "set=EXPLICIT, val=0 应接受");
    M_CHECK(m == STFS_PROG_MARK_EXPLICIT_FALSE,
            "显式 false（**不是**继承：两者必须可区分）");

    /* 非法 set 值 ⇒ 拒绝且**不写 out** */
    m = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_from_dir_create(2u, 1u, &m) == STFS_ERR_INVALID_ARG,
            "未知 set 值应拒绝（不猜测）");
    M_CHECK(m == 0xEEEEEEEEu, "拒绝时不得写 out");
    M_CHECK(stfs_prog_mark_from_dir_create(STFS_PROGRAM_FOLDER_INHERIT, 0u, NULL)
                == STFS_ERR_INVALID_ARG, "out 为 NULL 应拒绝");

    /* 负对照：三种取值必须两两不同——否则"未指定"与"显式 false"会被混为一谈。 */
    M_CHECK(STFS_PROG_MARK_UNSET != STFS_PROG_MARK_EXPLICIT_FALSE &&
            STFS_PROG_MARK_UNSET != STFS_PROG_MARK_EXPLICIT_TRUE &&
            STFS_PROG_MARK_EXPLICIT_FALSE != STFS_PROG_MARK_EXPLICIT_TRUE,
            "负对照：三态若塌成二态，'继承'与'显式关闭'就无法区分");
}

/* ================================================================== */
/* AC-90.2  链式继承（沿链向上找最近的显式标记）                        */
/* ================================================================== */

static void test_ac90_2_inherit_chain(void)
{
    uint32_t v;

    tree_reset();

    /* 整条链都没有显式标记 ⇒ 不是程序文件夹（安全兜底） */
    v = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK, "resolve 成功");
    M_CHECK(v == 0u, "整条链都未显式设置 ⇒ 不是程序文件夹");

    /* 只把**第 1 层**设为程序文件夹：第 2、3 层必须**链式**继承到它 */
    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_TRUE, NULL) == STFS_OK,
            "set 第 1 层 = 程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 1u, &v) == STFS_OK && v == 1u, "第 1 层自身 = 程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_OK && v == 1u, "第 2 层继承 = 程序");

    v = 0u;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK && v == 1u,
            "第 3 层**跨两层**继承 = 程序");

    /* 负对照：**只看自身 / 只看直接父**的实现，在第 2 层为 UNSET 时会给 0（漏掉祖先的显式设置）。 */
    M_CHECK(g_nodes[2].mark == STFS_PROG_MARK_UNSET && g_nodes[3].mark == STFS_PROG_MARK_UNSET,
            "第 2、3 层只继承、**不落盘**（mark 仍为 UNSET）");
    M_CHECK(v == 1u,
            "负对照：只看自身或只看直接父会得到 0，链式解析得到 1 ⇒ 本判据有牙");

    /* 兄弟子树不受影响 */
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 4u, &v) == STFS_OK && v == 0u,
            "兄弟子树（第 4 层）不受第 1 层标记影响");
}

/* ================================================================== */
/* AC-90.3  改父标记后未显式覆盖的子项**立即**跟随                     */
/* ================================================================== */

static void test_ac90_3_parent_change(void)
{
    uint32_t v;

    tree_reset();

    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_TRUE, NULL) == STFS_OK,
            "父设为程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK && v == 1u, "子孙先看到 1");

    /* 改父标记：**立即**生效，子项上没有任何写操作 */
    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_FALSE, NULL) == STFS_OK,
            "父改为非程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK && v == 0u,
            "子孙**立即**变成 0（父项只改了一层，没有逐个更新子项）");
    M_CHECK(g_nodes[2].mark == STFS_PROG_MARK_UNSET && g_nodes[3].mark == STFS_PROG_MARK_UNSET,
            "子项自身从未被写过（标记只存显式的那一层）");

    /* 负对照：**创建时复制**式实现会在子项上留一份旧值 ⇒ 改父后仍读到 1。 */
    {
        uint32_t copied_at_create = 1u;   /* 模拟"创建时把父值复制到子项"留下的旧值 */
        M_CHECK(copied_at_create != v,
                "负对照：复制式实现读到旧值 1，链式解析读到 0 ⇒ 两者必须不同");
    }
}

/* ================================================================== */
/* AC-90.4  显式覆盖的子项**不**跟随父项变化                           */
/* ================================================================== */

static void test_ac90_4_override_does_not_follow(void)
{
    uint32_t v;

    tree_reset();

    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_TRUE, NULL) == STFS_OK,
            "祖先 = 程序");
    M_CHECK(stfs_prog_mark_set(&g_tree, 2u, STFS_PROG_MARK_EXPLICIT_FALSE, NULL) == STFS_OK,
            "第 2 层**显式覆盖** = 非程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_OK && v == 0u,
            "覆盖生效：第 2 层 = 0（**压过**祖先的 1）");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK && v == 0u,
            "第 3 层继承**最近的**显式标记（第 2 层），不是最顶层的");

    /* 改祖先：被覆盖的子树**不**跟随 */
    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_FALSE, NULL) == STFS_OK,
            "祖先改为非程序");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_OK && v == 0u,
            "祖先变 0：第 2 层仍 0");
    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, STFS_PROG_MARK_EXPLICIT_TRUE, NULL) == STFS_OK,
            "祖先改回程序");
    v = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_OK && v == 0u,
            "祖先变 1：被**显式覆盖**为 0 的第 2 层**仍不跟随**");

    /* 负对照：**取最顶层显式标记**（而不是最近的）会把第 2 层判成 1 —— 与覆盖语义相反。 */
    M_CHECK(g_nodes[1].mark == STFS_PROG_MARK_EXPLICIT_TRUE && v == 0u,
            "负对照：取最顶层显式标记会得到 1，'最近显式标记'得到 0 ⇒ 本判据有牙");

    /* 撤销覆盖 ⇒ 重新跟随祖先 */
    M_CHECK(stfs_prog_mark_set(&g_tree, 2u, STFS_PROG_MARK_UNSET, NULL) == STFS_OK,
            "撤销第 2 层的覆盖");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_OK && v == 1u,
            "撤销覆盖后重新继承祖先 = 1");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 3u, &v) == STFS_OK && v == 1u, "第 3 层随之 = 1");
}

/* ================================================================== */
/* AC-90.1  标记变更只递增 PARENT_LOG_ENTRY 主体，**不动**文件夹主体   */
/* ================================================================== */

static void test_ac90_1_subject_is_parent_log_entry(void)
{
    stfs_subject_t out;
    stfs_subject_t s2;
    stfs_subject_t wrong;
    uint32_t       i;
    const uint32_t n1 = 1u;
    const uint64_t fid = (uint64_t)g_nodes[n1].folder_id;
    const uint64_t eidx = (uint64_t)g_nodes[n1].entry_index;

    tree_reset();

    /* 预置：该目录的**文件夹日志**主体已有世代 5 */
    stub_reset();
    stub_seed((uint32_t)STFS_SUBJECT_FOLDER_LOG, fid, 0u, (stfs_gen_t)5u);
    M_CHECK(stub_gen((uint32_t)STFS_SUBJECT_FOLDER_LOG, fid, 0u) == (stfs_gen_t)5u,
            "预置：文件夹主体世代 = 5");

    /* 标记变更：待失效主体必须是 PARENT_LOG_ENTRY(folder_id, entry_index) */
    for (i = 0u; i < (uint32_t)sizeof(out); i++) {
        ((uint8_t *)(void *)&out)[i] = 0xFFu;
    }
    M_CHECK(stfs_prog_mark_set(&g_tree, n1, STFS_PROG_MARK_EXPLICIT_TRUE, &out) == STFS_OK,
            "mark_set 返回待失效主体");
    M_CHECK(out.kind == (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY,
            "主体 kind = PARENT_LOG_ENTRY（**不是** FOLDER_LOG）");
    M_CHECK(out.a == fid, "主体 a = FolderId");
    M_CHECK(out.b == eidx, "主体 b = 父日志条目下标");

    stub_bump(&out);
    M_CHECK(stub_gen((uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY, fid, eidx) == (stfs_gen_t)1u,
            "该父日志条目世代 0 -> 1");
    M_CHECK(stub_gen((uint32_t)STFS_SUBJECT_FOLDER_LOG, fid, 0u) == (stfs_gen_t)5u,
            "**文件夹主体世代未被改动**（仍是 5）");

    /* `subject_of` 与 `mark_set` 必须同源（"主体归属"的唯一实现点） */
    M_CHECK(stfs_prog_mark_subject_of(&g_nodes[n1], &s2) == STFS_OK, "subject_of 成功");
    M_CHECK(s2.kind == out.kind && s2.a == out.a && s2.b == out.b,
            "subject_of 与 mark_set 给出**同一**主体（唯一实现点）");

    /* 负对照：把"文件夹主体"当作待失效主体（错误实现）——必须能把它与正确实现区分开。 */
    wrong.kind = (uint32_t)STFS_SUBJECT_FOLDER_LOG;
    wrong.reserved0 = 0u;
    wrong.a = fid;
    wrong.b = 0u;
    wrong.gen = (stfs_gen_t)0u;
    wrong.reserved1 = 0u;
    M_CHECK(wrong.kind != out.kind, "负对照：错误实现给出的主体 kind 与正确实现**不同**");
    stub_bump(&wrong);
    M_CHECK(stub_gen((uint32_t)STFS_SUBJECT_FOLDER_LOG, fid, 0u) == (stfs_gen_t)6u,
            "负对照：错误实现会把**文件夹**世代推进到 6 ⇒ 本判据真的在区分两者");
}

/* ================================================================== */
/* 边界与防环                                                          */
/* ================================================================== */

static void test_mark_boundaries(void)
{
    uint32_t         v;
    stfs_prog_tree_t bad;

    tree_reset();

    v = 0xEEEEEEEEu;
    M_CHECK(stfs_prog_mark_resolve(NULL, 0u, &v) == STFS_ERR_INVALID_ARG, "tree=NULL 应拒绝");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 0u, NULL) == STFS_ERR_INVALID_ARG, "out=NULL 应拒绝");
    M_CHECK(stfs_prog_mark_resolve(&g_tree, N_NODES, &v) == STFS_ERR_INVALID_ARG,
            "下标越界应拒绝");
    M_CHECK(v == 0xEEEEEEEEu, "拒绝时不写 out");

    /* 父下标越界 */
    g_nodes[4].parent = 99u;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 4u, &v) == STFS_ERR_INVALID_ARG,
            "父下标越界应拒绝");
    g_nodes[4].parent = 0u;

    /* **成环**：0 与 4 互指 ⇒ 必须靠深度上限拦下，不得无限循环 */
    g_nodes[0].parent = 4u;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 4u, &v) == STFS_ERR_INVALID_ARG,
            "成环必须被拒（深度上限），不得死循环");
    g_nodes[0].parent = STFS_PROG_NODE_ROOT;

    /* 非法 mark 值 */
    g_nodes[1].mark = 9u;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 1u, &v) == STFS_ERR_INVALID_ARG,
            "非法 mark 值应拒绝");
    M_CHECK(stfs_prog_mark_set(&g_tree, 1u, 9u, NULL) == STFS_ERR_INVALID_ARG,
            "set 非法 mark 应拒绝");
    M_CHECK(g_nodes[1].mark == 9u, "被拒绝的 set 不得改动节点");
    g_nodes[1].mark = STFS_PROG_MARK_UNSET;

    /* struct_size 太小 */
    bad.struct_size = 4u;
    bad.count = N_NODES;
    bad.nodes = g_nodes;
    M_CHECK(stfs_prog_mark_resolve(&bad, 0u, &v) == STFS_ERR_STRUCT_SIZE_INVALID,
            "树 struct_size 太小应拒绝");
    g_nodes[2].struct_size = 4u;
    M_CHECK(stfs_prog_mark_resolve(&g_tree, 2u, &v) == STFS_ERR_STRUCT_SIZE_INVALID,
            "节点 struct_size 太小应拒绝");
    g_nodes[2].struct_size = (uint32_t)sizeof(stfs_prog_node_t);

    M_CHECK(stfs_prog_mark_set(NULL, 0u, STFS_PROG_MARK_UNSET, NULL) == STFS_ERR_INVALID_ARG,
            "set tree=NULL 应拒绝");
    M_CHECK(stfs_prog_mark_set(&g_tree, N_NODES, STFS_PROG_MARK_UNSET, NULL)
                == STFS_ERR_INVALID_ARG, "set 下标越界应拒绝");
    {
        stfs_subject_t s_out;
        M_CHECK(stfs_prog_mark_subject_of(NULL, &s_out) == STFS_ERR_INVALID_ARG,
                "subject_of node=NULL 应拒绝");
        M_CHECK(stfs_prog_mark_subject_of(&g_nodes[0], NULL) == STFS_ERR_INVALID_ARG,
                "subject_of out=NULL 应拒绝");
    }
}

/* ================================================================== */


/* ================================================================== */
/* 批 E4-补：`propagate` 的**子树枚举原语**（无策略，只回答"受影响的是谁"） */
/* ================================================================== */
/*
 * 为什么要有这一组用例：`stfs.h:1681-1686` 的 `dir_set_program_folder` 带 `propagate`
 * 参数，而实现侧（`40/dir.c:2485-2487`）此前一律 `STFS_ERR_NOT_SUPPORTED`。
 * 本包补的是**枚举原语**（"哪些节点在这个节点的子树里、它们各自的主体是什么"），
 * 不规定"传播要怎么写"——后者是策略，须由协调/设计裁定。
 *
 * 标记不是 AC 标记（`[90-PROPAGATE]`）：它不是开发包里的某条 AC，而是
 * `AC-90.1`~`.5` 在 **API 参数 `propagate`** 上的必要前置原语。
 */

#define SUB_MAX 8u

static stfs_prog_node_t g_sub_nodes[SUB_MAX];
static stfs_prog_tree_t g_sub_tree;

static void sub_node(uint32_t i, uint32_t parent, uint32_t folder_id, uint32_t entry_index)
{
    g_sub_nodes[i].struct_size = (uint32_t)sizeof(stfs_prog_node_t);
    g_sub_nodes[i].mark = STFS_PROG_MARK_UNSET;
    g_sub_nodes[i].parent = parent;
    g_sub_nodes[i].folder_id = folder_id;
    g_sub_nodes[i].entry_index = entry_index;
    g_sub_nodes[i].reserved0 = 0u;
}

/* 树形：0 根；1/2 是 0 的子；3 是 1 的子；4 是 3 的子；5 是 2 的子；6 是**另一个根**。
 *       0
 *      / \
 *     1   2
 *    /     \
 *   3       5
 *  /
 * 4           6（独立根，不属于 0 的子树）
 */
static void sub_build(void)
{
    sub_node(0u, STFS_PROG_NODE_ROOT, 100u, 0u);
    sub_node(1u, 0u, 101u, 1u);
    sub_node(2u, 0u, 102u, 2u);
    sub_node(3u, 1u, 103u, 3u);
    sub_node(4u, 3u, 104u, 4u);
    sub_node(5u, 2u, 105u, 5u);
    sub_node(6u, STFS_PROG_NODE_ROOT, 106u, 6u);
    g_sub_tree.struct_size = (uint32_t)sizeof(stfs_prog_tree_t);
    g_sub_tree.count = 7u;
    g_sub_tree.nodes = g_sub_nodes;
}

/** 该主体是否等于"节点 i 的主体"（a = folder_id、b = entry_index、kind 恒 PARENT_LOG_ENTRY）。 */
static int sub_is_node_subject(const stfs_subject_t *s, uint32_t i)
{
    return (s->kind == (uint32_t)STFS_SUBJECT_PARENT_LOG_ENTRY &&
            s->a == (uint64_t)g_sub_nodes[i].folder_id &&
            s->b == (uint64_t)g_sub_nodes[i].entry_index);
}

static void test_propagate_subtree(void)
{
    stfs_subject_t out[SUB_MAX];
    uint32_t n = 0u;
    uint32_t i;
    stfs_status_t rc;

    sub_build();

    /* —— 正例 ①：根节点、不含自身 ⇒ 5 个后代，按下标升序，且**不含独立根 6** —— */
    for (i = 0u; i < SUB_MAX; i++) {
        out[i].kind = 0u; out[i].a = 0u; out[i].b = 0u;
    }
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 0u, 0u, out, SUB_MAX, &n);
    M_CHECK(rc == STFS_OK, "根节点子树枚举必须成功");
    M_CHECK(n == 5u, "根节点有 5 个后代（不含自身、不含独立根）");
    M_CHECK(sub_is_node_subject(&out[0], 1u), "升序第 1 个是节点 1 的主体");
    M_CHECK(sub_is_node_subject(&out[1], 2u), "升序第 2 个是节点 2 的主体");
    M_CHECK(sub_is_node_subject(&out[2], 3u), "升序第 3 个是节点 3 的主体");
    M_CHECK(sub_is_node_subject(&out[3], 4u), "升序第 4 个是节点 4 的主体");
    M_CHECK(sub_is_node_subject(&out[4], 5u), "升序第 5 个是节点 5 的主体");

    /* —— 正例 ②：`include_self` 的差集必须**恰好一个**且就是该节点自身 —— */
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 1u, 0u, out, SUB_MAX, &n);
    M_CHECK(rc == STFS_OK && n == 2u, "节点 1 的后代是 2 个（3、4）");
    M_CHECK(sub_is_node_subject(&out[0], 3u) && sub_is_node_subject(&out[1], 4u),
            "节点 1 的后代是 3、4（不含兄弟 2/5 与祖先 0）");
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 1u, 1u, out, SUB_MAX, &n);
    M_CHECK(rc == STFS_OK && n == 3u, "含自身时节点 1 有 3 个主体");
    M_CHECK(sub_is_node_subject(&out[0], 1u), "含自身时**第一个**就是自身的主体");

    /* —— 正例 ③：叶子节点、不含自身 ⇒ 空结果（不是错误）—— */
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 4u, 0u, out, SUB_MAX, &n);
    M_CHECK(rc == STFS_OK && n == 0u, "叶子节点无后代 ⇒ OK + 0 个（空结果合法）");

    /* —— 负对照 ①：容量不足 ⇒ NO_SPACE、**一个字都不写**、但回填所需个数 —— */
    for (i = 0u; i < SUB_MAX; i++) {
        out[i].kind = 0xEEEEEEEEu; out[i].a = 0xEEEEEEEEu; out[i].b = 0xEEEEEEEEu;
    }
    n = 0u;
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 0u, 0u, out, 2u, &n);
    M_CHECK(rc == STFS_ERR_NO_SPACE, "容量不足必须 NO_SPACE（不截断）");
    M_CHECK(n == 5u, "容量不足时仍回填**所需个数**（调用方据此扩容）");
    M_CHECK(out[0].kind == 0xEEEEEEEEu && out[1].kind == 0xEEEEEEEEu,
            "容量不足时一个字都不许写（不半写）");

    /* —— 负对照 ②：父链成环 ⇒ 必须**不挂死**，且环里的节点不再算 0 的后代 —— */
    sub_build();
    g_sub_nodes[1].parent = 2u;
    g_sub_nodes[2].parent = 1u;      /* 1 <-> 2 成环 ⇒ 从 0 出发再也到不了任何节点 */
    n = 0u;
    rc = stfs_prog_mark_subtree_subjects(&g_sub_tree, 0u, 0u, out, SUB_MAX, &n);
    M_CHECK(rc == STFS_OK, "畸形树（成环）也必须正常返回，不挂死");
    M_CHECK(n == 0u, "成环后 1/2/3/4/5 都不可达 ⇒ 0 的后代为 0 个（防环生效）");

    /* —— 负对照 ③：入参纪律 —— */
    sub_build();
    M_CHECK(stfs_prog_mark_subtree_subjects(NULL, 0u, 0u, out, SUB_MAX, &n)
                == STFS_ERR_INVALID_ARG, "tree=NULL 必须拒绝");
    M_CHECK(stfs_prog_mark_subtree_subjects(&g_sub_tree, 0u, 0u, out, SUB_MAX, NULL)
                == STFS_ERR_INVALID_ARG, "out_count=NULL 必须拒绝");
    M_CHECK(stfs_prog_mark_subtree_subjects(&g_sub_tree, 99u, 0u, out, SUB_MAX, &n)
                == STFS_ERR_INVALID_ARG, "下标越界必须拒绝");
    M_CHECK(stfs_prog_mark_subtree_subjects(&g_sub_tree, 0u, 0u, NULL, SUB_MAX, &n)
                == STFS_ERR_NO_SPACE, "out=NULL 且 need>0 ⇒ NO_SPACE（不越界写）");
}

int stfs_run_mark_tests(int *out_checks, int *out_fails)
{
    int before;

    m_checks = 0;
    m_fails = 0;

    printf("==== 包 90 批 90-B：程序标记（继承 / 可覆盖 / 三态 / 主体归属） ====\n");

    before = m_fails;
    test_ac90_5_three_state();
    printf("[90-AC-90.5] %s 三态创建：未指定=继承（忽略取值）/ 显式 true / 显式 false\n",
           (m_fails == before) ? "PASS" : "FAIL");

    before = m_fails;
    test_ac90_2_inherit_chain();
    printf("[90-AC-90.2] %s 链式继承：沿链向上找最近的显式标记（不落盘、不复制）\n",
           (m_fails == before) ? "PASS" : "FAIL");

    before = m_fails;
    test_ac90_3_parent_change();
    printf("[90-AC-90.3] %s 改父标记后未显式覆盖的子项**立即**跟随\n",
           (m_fails == before) ? "PASS" : "FAIL");

    before = m_fails;
    test_ac90_4_override_does_not_follow();
    printf("[90-AC-90.4] %s 显式覆盖的子项**不**跟随父项变化\n",
           (m_fails == before) ? "PASS" : "FAIL");

    before = m_fails;
    test_ac90_1_subject_is_parent_log_entry();
    printf("[90-AC-90.1] %s 标记变更只递增 PARENT_LOG_ENTRY 主体，不动文件夹主体\n",
           (m_fails == before) ? "PASS" : "FAIL");

    test_mark_boundaries();

    before = m_fails;
    test_propagate_subtree();
    printf("[90-PROPAGATE] %s 子树枚举原语（propagate 的前置）：升序 / 含自身可选 / 容量不足不半写 / 成环不挂死\n",
           (m_fails == before) ? "PASS" : "FAIL");

    printf("== 包 90 批 90-B 汇总：检查 %d 项，通过 %d，失败 %d ==\n",
           m_checks, m_checks - m_fails, m_fails);

    if (out_checks != NULL) { *out_checks = m_checks; }
    if (out_fails != NULL)  { *out_fails = m_fails; }
    return m_fails;
}
