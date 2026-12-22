/*
 * test_clone_model.c — E0 原型判据模型：COW 克隆 + 快照 + extent 引用计数
 *
 * 这不是主链代码，而是把 docs/COW-REFCOUNT-PROPOSAL-2026-12-15.md 的语义
 * 放进一个**玩具对象图**里先钉住：
 *
 *   持有者(holder)：活动根 / 快照条目 / 子卷条目 —— 各持有一条指向根对象的引用
 *   对象节点：ROOT(2 簇) → SHARD(1) → FILE(1) → MAP(1) → DATA(8)
 *   每条指针 = refc 表里的一条入边：retain 加 1，release 减 1；
 *   减到 0 ⇒ 递归销毁该对象并归还它独占的簇（提交成功之后才释放）。
 *
 * 判据（对应 task-164 卡的 ①~⑤）：
 *   criterion1  建 COW 克隆 ⇒ 空间增量 == 0（不复制簇），根引用 +1
 *   criterion2  写源 ⇒ 克隆/快照读旧内容；写克隆 ⇒ 源不受影响
 *   criterion3  销毁克隆后源仍可读（双释放判据）；快照销毁后克隆仍可读
 *   criterion4  销毁全部引用后簇真的回到空闲池（读数可复跑）
 *   mutation    -DTOY_MUTANT_RELEASE_FREES：把"递减"改成"直接释放"⇒ criterion3 必红
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "../refcount.h"
#include <stdio.h>
#include <string.h>

#define TOY_MAX_NODES 96
#define TOY_MAX_HOLDERS 8
#define TOY_MAX_CHILDREN 4
#define TOY_ENTRY_MEM 128
#define TOY_CLUSTER_TOTAL 4096u
#define TOY_CONTENT_MAX 16u

#define TOY_ROOT  1
#define TOY_SHARD 2
#define TOY_FILE  3
#define TOY_MAP   4
#define TOY_DATA  5

typedef struct toy_node {
    int      alive;
    int      kind;
    uint64_t first;
    uint32_t clusters;
    uint32_t child[TOY_MAX_CHILDREN];
    uint32_t nchild;
    uint8_t  content[TOY_CONTENT_MAX];
    uint32_t content_len;
} toy_node_t;

typedef struct toy_holder {
    int      active;
    uint32_t root;
} toy_holder_t;

typedef struct toy_vol {
    refc_entry_t ent_mem[TOY_ENTRY_MEM];
    refc_table_t rc;
    toy_node_t   nodes[TOY_MAX_NODES + 1u];
    uint32_t     n_nodes;
    uint64_t     next_cluster;
    uint64_t     live_clusters;
    uint64_t     peak_live_clusters;
    uint64_t     cum_allocated;
    uint64_t     cum_freed;
    int          failed;
    char         failmsg[160];
} toy_vol_t;

static int g_checks;
static int g_fails;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_fails++;                                                         \
            printf("  [FAIL] %s:%d  %s\n", __FILE__, __LINE__, (msg));        \
        }                                                                      \
    } while (0)

static void toy_fail(toy_vol_t *v, const char *msg)
{
    if (v->failed == 0) {
        v->failed = 1;
        snprintf(v->failmsg, sizeof(v->failmsg), "%s", msg);
        printf("  [FAIL] toy invariant: %s\n", msg);
    }
}

static void toy_destroy_node(toy_vol_t *v, uint32_t id);

static void toy_drop_root_ref(toy_vol_t *v, uint32_t root_id)
{
    toy_node_t *r;
#ifndef TOY_MUTANT_RELEASE_FREES
    uint32_t refs = 0u;
    refc_status_t rc;
#endif

    if (v->failed != 0 || root_id == 0u || root_id > v->n_nodes) {
        toy_fail(v, "drop_root: bad id");
        return;
    }
    r = &v->nodes[root_id];
    if (r->alive == 0) {
        toy_fail(v, "drop_root: root already dead (double free)");
        return;
    }
#ifdef TOY_MUTANT_RELEASE_FREES
    /* 变异：把"refcount 递减"改成"直接释放"——不看剩余引用。 */
    toy_destroy_node(v, root_id);
#else
    rc = refc_release(&v->rc, r->first, r->clusters, &refs);
    if (rc != REFC_OK) {
        toy_fail(v, "drop_root: refcount release failed (underflow)");
        return;
    }
    if (refs == 0u) {
        toy_destroy_node(v, root_id);
    }
#endif
}

static void toy_release_child(toy_vol_t *v, uint32_t child_id)
{
    toy_node_t *c;
#ifndef TOY_MUTANT_RELEASE_FREES
    uint32_t refs = 0u;
    refc_status_t rc;
#endif

    if (v->failed != 0 || child_id == 0u || child_id > v->n_nodes) {
        toy_fail(v, "release_child: bad id");
        return;
    }
    c = &v->nodes[child_id];
    if (c->alive == 0) {
        toy_fail(v, "release_child: child already dead (double free)");
        return;
    }
#ifdef TOY_MUTANT_RELEASE_FREES
    toy_destroy_node(v, child_id);
#else
    rc = refc_release(&v->rc, c->first, c->clusters, &refs);
    if (rc != REFC_OK) {
        toy_fail(v, "release_child: refcount release failed (underflow)");
        return;
    }
    if (refs == 0u) {
        toy_destroy_node(v, child_id);
    }
#endif
}

static void toy_destroy_node(toy_vol_t *v, uint32_t id)
{
    toy_node_t *n;

    if (v->failed != 0) {
        return;
    }
    if (id == 0u || id > v->n_nodes || v->nodes[id].alive == 0) {
        toy_fail(v, "destroy_node: node not alive");
        return;
    }
    n = &v->nodes[id];
    while (n->nchild > 0u) {
        uint32_t c = n->child[--n->nchild];
        toy_release_child(v, c);
        if (v->failed != 0) {
            return;
        }
    }
#ifndef TOY_MUTANT_RELEASE_FREES
    {
        refc_status_t rc = refc_reap(&v->rc, n->first, n->clusters);
        if (rc != REFC_OK) {
            toy_fail(v, "destroy_node: extent reap failed (still referenced)");
            return;
        }
    }
#endif
    if (v->live_clusters < (uint64_t)n->clusters) {
        toy_fail(v, "destroy_node: live_clusters underflow");
        return;
    }
    v->live_clusters -= (uint64_t)n->clusters;
    v->cum_freed += (uint64_t)n->clusters;
    n->alive = 0;
}

static uint32_t toy_alloc_node(toy_vol_t *v, int kind, uint32_t clusters,
                               const uint8_t *content, uint32_t clen)
{
    uint32_t id;
    toy_node_t *n;

    if (v->failed != 0) {
        return 0u;
    }
    if (clusters == 0u || v->n_nodes >= TOY_MAX_NODES ||
        v->next_cluster + (uint64_t)clusters > (uint64_t)TOY_CLUSTER_TOTAL) {
        toy_fail(v, "alloc_node: out of nodes/clusters");
        return 0u;
    }
    id = v->n_nodes + 1u;
    v->n_nodes = id;
    n = &v->nodes[id];
    memset(n, 0, sizeof(*n));
    n->alive = 1;
    n->kind = kind;
    n->first = v->next_cluster;
    n->clusters = clusters;
    v->next_cluster += (uint64_t)clusters;
    v->live_clusters += (uint64_t)clusters;
    v->cum_allocated += (uint64_t)clusters;
    if (v->live_clusters > v->peak_live_clusters) {
        v->peak_live_clusters = v->live_clusters;
    }
    if (content != NULL && clen > 0u) {
        if (clen > TOY_CONTENT_MAX) {
            clen = TOY_CONTENT_MAX;
        }
        memcpy(n->content, content, clen);
        n->content_len = clen;
    }
    return id;
}

static void toy_link(toy_vol_t *v, uint32_t parent_id, uint32_t child_id)
{
    toy_node_t *p;
    toy_node_t *c;
    refc_status_t rc;

    if (v->failed != 0) {
        return;
    }
    if (parent_id == 0u || child_id == 0u || parent_id > v->n_nodes || child_id > v->n_nodes) {
        toy_fail(v, "link: bad id");
        return;
    }
    p = &v->nodes[parent_id];
    c = &v->nodes[child_id];
    if (p->alive == 0 || c->alive == 0) {
        toy_fail(v, "link: dead endpoint");
        return;
    }
    if (p->nchild >= TOY_MAX_CHILDREN) {
        toy_fail(v, "link: too many children");
        return;
    }
    rc = refc_retain(&v->rc, c->first, c->clusters);
    if (rc != REFC_OK) {
        toy_fail(v, "link: refcount retain failed");
        return;
    }
    p->child[p->nchild] = child_id;
    p->nchild += 1u;
}

static void toy_init(toy_vol_t *v)
{
    memset(v, 0, sizeof(*v));
    if (refc_init(&v->rc, v->ent_mem, TOY_ENTRY_MEM, (uint64_t)TOY_CLUSTER_TOTAL) != REFC_OK) {
        toy_fail(v, "refc_init failed");
    }
    v->next_cluster = 1u;
}

static void toy_make_version(const char *ver, uint8_t out[TOY_CONTENT_MAX], uint32_t *out_len)
{
    uint32_t n = (uint32_t)strlen(ver);

    if (n > TOY_CONTENT_MAX) {
        n = TOY_CONTENT_MAX;
    }
    memset(out, 0, TOY_CONTENT_MAX);
    memcpy(out, ver, n);
    *out_len = n;
}

/* 建一条整链：ROOT(2)→SHARD(1)→FILE(1)→MAP(1)→DATA(data_clusters)，返回根 id。 */
static uint32_t toy_make_chain(toy_vol_t *v, const char *ver, uint32_t data_clusters)
{
    uint8_t content[TOY_CONTENT_MAX];
    uint32_t clen = 0u;
    uint32_t id_data, id_map, id_file, id_shard, id_root;

    toy_make_version(ver, content, &clen);
    id_data = toy_alloc_node(v, TOY_DATA, data_clusters, content, clen);
    id_map = toy_alloc_node(v, TOY_MAP, 1u, NULL, 0u);
    toy_link(v, id_map, id_data);
    id_file = toy_alloc_node(v, TOY_FILE, 1u, NULL, 0u);
    toy_link(v, id_file, id_map);
    id_shard = toy_alloc_node(v, TOY_SHARD, 1u, NULL, 0u);
    toy_link(v, id_shard, id_file);
    id_root = toy_alloc_node(v, TOY_ROOT, 2u, NULL, 0u);
    toy_link(v, id_root, id_shard);
    return id_root;
}

static void toy_holder_acquire(toy_vol_t *v, toy_holder_t *h, uint32_t root_id)
{
    toy_node_t *r;

    memset(h, 0, sizeof(*h));
    if (v->failed != 0 || root_id == 0u || root_id > v->n_nodes) {
        toy_fail(v, "holder_acquire: bad root id");
        return;
    }
    r = &v->nodes[root_id];
    if (r->alive == 0) {
        toy_fail(v, "holder_acquire: root dead");
        return;
    }
    if (refc_retain(&v->rc, r->first, r->clusters) != REFC_OK) {
        toy_fail(v, "holder_acquire: retain failed");
        return;
    }
    h->active = 1;
    h->root = root_id;
}

static void toy_holder_release(toy_vol_t *v, toy_holder_t *h)
{
    uint32_t root;

    if (h->active == 0) {
        return;
    }
    root = h->root;
    h->active = 0;
    h->root = 0u;
    toy_drop_root_ref(v, root);
}

/* 写：整条路径 CoW 成新链；提交成功后持有者换根、释放旧根引用。 */
static void toy_write(toy_vol_t *v, toy_holder_t *h, const char *ver)
{
    uint32_t old_root;
    uint32_t new_root;
    uint8_t tmp[TOY_CONTENT_MAX];
    uint32_t tmplen = 0u;
    toy_node_t *nr;

    if (v->failed != 0 || h->active == 0) {
        toy_fail(v, "write: holder inactive");
        return;
    }
    old_root = h->root;
    /* 提交前旧树必须可读（否则已悬空，写没有意义） */
    {
        const toy_node_t *r0 = &v->nodes[old_root];
        if (r0->alive == 0) {
            toy_fail(v, "write: old root already dead");
            return;
        }
        if (r0->kind != TOY_ROOT || r0->nchild == 0u) {
            toy_fail(v, "write: bad old root");
            return;
        }
    }
    new_root = toy_make_chain(v, ver, 8u);
    if (v->failed != 0) {
        return;
    }
    nr = &v->nodes[new_root];
    /* 提交点：持有者先 retain 新根，再切根，再释放旧根（与 40 的"指针先于释放"同形） */
    if (refc_retain(&v->rc, nr->first, nr->clusters) != REFC_OK) {
        toy_fail(v, "write: retain new root failed");
        return;
    }
    h->root = new_root;
    toy_drop_root_ref(v, old_root);
    (void)tmp;
    (void)tmplen;
}

/* 从持有者的根沿唯一路径读到 DATA 的内容。成功返回 1。 */
static int toy_read(const toy_vol_t *v, const toy_holder_t *h, uint8_t *out, uint32_t *out_len)
{
    static const int path_kinds[4] = { TOY_SHARD, TOY_FILE, TOY_MAP, TOY_DATA };
    uint32_t id;
    int i;

    if (v->failed != 0 || h->active == 0 || h->root == 0u) {
        return 0;
    }
    id = h->root;
    for (i = 0; i < 4; i++) {
        const toy_node_t *n;

        if (id == 0u || id > v->n_nodes) {
            return 0;
        }
        n = &v->nodes[id];
        if (n->alive == 0 || n->nchild == 0u) {
            return 0;
        }
        id = n->child[0];
        if (id == 0u || id > v->n_nodes) {
            return 0;
        }
        if (v->nodes[id].alive == 0 || v->nodes[id].kind != path_kinds[i]) {
            return 0;
        }
    }
    if (v->nodes[id].content_len > TOY_CONTENT_MAX) {
        return 0;
    }
    memcpy(out, v->nodes[id].content, v->nodes[id].content_len);
    *out_len = v->nodes[id].content_len;
    return 1;
}

static int toy_reads(const toy_vol_t *v, const toy_holder_t *h, const char *want)
{
    uint8_t buf[TOY_CONTENT_MAX];
    uint32_t len = 0u;

    if (toy_read(v, h, buf, &len) == 0) {
        return 0;
    }
    return (len == (uint32_t)strlen(want) && memcmp(buf, want, len) == 0) ? 1 : 0;
}

static uint32_t toy_root_refs(const toy_vol_t *v, uint32_t root_id)
{
    uint32_t refs = 0u;
    const toy_node_t *r = &v->nodes[root_id];

    if (refc_query(&v->rc, r->first, r->clusters, &refs) != REFC_OK) {
        return 0u;
    }
    return refs;
}

/* ==========================================================================
 * 判据 ①：建 COW 克隆 ⇒ 空间增量 == 0（共享根对象，不复制簇）
 * ========================================================================== */
static void scenario_criterion1(void)
{
    toy_vol_t v;
    toy_holder_t active, snapshot, clone;
    uint32_t root1;
    uint64_t live_before, alloc_before;

    printf("-- criterion1: COW clone space delta == 0 --\n");
    toy_init(&v);
    root1 = toy_make_chain(&v, "V1", 8u);
    toy_holder_acquire(&v, &active, root1);
    toy_holder_acquire(&v, &snapshot, root1);

    live_before = v.live_clusters;
    alloc_before = v.cum_allocated;
    toy_holder_acquire(&v, &clone, root1); /* COW 克隆：共享根，+1 引用 */

    CHECK(v.failed == 0, "① no invariant failure");
    CHECK(v.live_clusters == live_before, "① clone live cluster delta == 0");
    CHECK(v.cum_allocated == alloc_before, "① clone allocated clusters == 0");
    CHECK(toy_root_refs(&v, root1) == 3u, "① root extent refs == 3 (active+snapshot+clone)");
    CHECK(toy_reads(&v, &active, "V1"), "① active reads V1");
    CHECK(toy_reads(&v, &snapshot, "V1"), "① snapshot reads V1");
    CHECK(toy_reads(&v, &clone, "V1"), "① clone reads V1");
    CHECK(refc_check(&v.rc) == REFC_OK, "① refcount table invariant holds");

    /* 清理：销毁全部持有者后表应清空 */
    toy_holder_release(&v, &clone);
    toy_holder_release(&v, &snapshot);
    toy_holder_release(&v, &active);
    CHECK(v.failed == 0, "① cleanup no invariant failure");
    CHECK(v.live_clusters == 0u, "① all clusters returned after releasing all holders");
    CHECK(v.rc.count == 0u, "① refcount table empty after cleanup");
}

/* ==========================================================================
 * 判据 ②：写源 ⇒ 克隆/快照读旧；写克隆 ⇒ 源不受影响
 * ========================================================================== */
static void scenario_criterion2(void)
{
    toy_vol_t v;
    toy_holder_t active, snapshot, clone;
    uint32_t root1;

    printf("-- criterion2: CoW fork isolation (write source / write clone) --\n");
    toy_init(&v);
    root1 = toy_make_chain(&v, "V1", 8u);
    toy_holder_acquire(&v, &active, root1);
    toy_holder_acquire(&v, &snapshot, root1);
    toy_holder_acquire(&v, &clone, root1);

    toy_write(&v, &active, "V2");
    CHECK(v.failed == 0, "② write source no invariant failure");
    CHECK(toy_reads(&v, &active, "V2"), "② source reads V2 after write");
    CHECK(toy_reads(&v, &clone, "V1"), "② clone still reads V1 after source write");
    CHECK(toy_reads(&v, &snapshot, "V1"), "② snapshot still reads V1 after source write");
    CHECK(toy_root_refs(&v, root1) == 2u, "② old root refs == 2 (snapshot+clone)");

    toy_write(&v, &clone, "V3");
    CHECK(v.failed == 0, "② write clone no invariant failure");
    CHECK(toy_reads(&v, &clone, "V3"), "② clone reads V3 after its own write");
    CHECK(toy_reads(&v, &active, "V2"), "② source unaffected by clone write (still V2)");
    CHECK(toy_reads(&v, &snapshot, "V1"), "② snapshot still reads V1 after clone write");
    CHECK(toy_root_refs(&v, root1) == 1u, "② old root refs == 1 (snapshot only)");
    CHECK(refc_check(&v.rc) == REFC_OK, "② refcount table invariant holds");
}

/* ==========================================================================
 * 判据 ③：销毁克隆后源仍可读（双释放判据）
 * ========================================================================== */
static void scenario_criterion3(void)
{
    toy_vol_t v;
    toy_holder_t active, snapshot, clone;
    uint32_t root1;

    printf("-- criterion3: destroy clone, source still readable --\n");
    toy_init(&v);
    root1 = toy_make_chain(&v, "V1", 8u);
    toy_holder_acquire(&v, &active, root1);
    toy_holder_acquire(&v, &snapshot, root1);
    toy_holder_acquire(&v, &clone, root1);

    toy_holder_release(&v, &clone);
    CHECK(v.failed == 0, "③ destroy clone no invariant failure");
    CHECK(toy_root_refs(&v, root1) == 2u, "③ root refs == 2 after clone destroyed");
    CHECK(toy_reads(&v, &active, "V1"), "③ source still readable after clone destroyed");
    CHECK(toy_reads(&v, &snapshot, "V1"), "③ snapshot still readable after clone destroyed");

    /* 写源分叉后再销毁快照：源的新版本不受影响 */
    toy_write(&v, &active, "V2");
    CHECK(v.failed == 0, "③ source write no invariant failure");
    CHECK(toy_reads(&v, &snapshot, "V1"), "③ snapshot still reads V1");
    toy_holder_release(&v, &snapshot);
    CHECK(v.failed == 0, "③ destroy snapshot no invariant failure");
    CHECK(toy_reads(&v, &active, "V2"), "③ source still readable after snapshot destroyed");
    CHECK(refc_check(&v.rc) == REFC_OK, "③ refcount table invariant holds");
}

/* 反向同理：销毁快照后克隆/源仍可读 */
static void scenario_snapshot_destroy(void)
{
    toy_vol_t v;
    toy_holder_t active, snapshot, clone;
    uint32_t root1;

    printf("-- criterion3b: destroy snapshot, clone/source still readable --\n");
    toy_init(&v);
    root1 = toy_make_chain(&v, "V1", 8u);
    toy_holder_acquire(&v, &active, root1);
    toy_holder_acquire(&v, &snapshot, root1);
    toy_holder_acquire(&v, &clone, root1);

    toy_holder_release(&v, &snapshot);
    CHECK(v.failed == 0, "③b destroy snapshot no invariant failure");
    CHECK(toy_root_refs(&v, root1) == 2u, "③b root refs == 2 after snapshot destroyed");
    CHECK(toy_reads(&v, &clone, "V1"), "③b clone still readable after snapshot destroyed");
    CHECK(toy_reads(&v, &active, "V1"), "③b source still readable after snapshot destroyed");

    toy_write(&v, &active, "V2");
    CHECK(toy_reads(&v, &clone, "V1"), "③b clone still reads V1 after source write");
    CHECK(toy_reads(&v, &active, "V2"), "③b source reads V2");
    toy_holder_release(&v, &clone);
    CHECK(v.failed == 0, "③b destroy clone no invariant failure");
    CHECK(toy_reads(&v, &active, "V2"), "③b source still readable after clone destroyed");
}

/* ==========================================================================
 * 判据 ④：销毁全部引用后簇真的回到空闲池（读数可复跑）
 * ========================================================================== */
static void scenario_criterion4_once(uint64_t *out_live_base, uint64_t *out_freed,
                                    uint64_t *out_allocated)
{
    toy_vol_t v;
    toy_holder_t active, snapshot, clone;
    uint32_t root1;
    uint64_t base_live;

    toy_init(&v);
    root1 = toy_make_chain(&v, "V1", 8u);
    toy_holder_acquire(&v, &active, root1);
    base_live = v.live_clusters;
    CHECK(base_live == 13u, "④ baseline chain occupies 13 clusters (2+1+1+1+8)");

    toy_holder_acquire(&v, &snapshot, root1);
    toy_holder_acquire(&v, &clone, root1);
    CHECK(v.live_clusters == base_live, "④ snapshot+COW clone allocate 0 clusters");

    toy_write(&v, &active, "V2");
    CHECK(v.live_clusters == base_live * 2u, "④ source write adds one 13-cluster chain");
    toy_write(&v, &clone, "V3");
    CHECK(v.live_clusters == base_live * 3u, "④ clone write adds one 13-cluster chain");

    toy_holder_release(&v, &clone);
    CHECK(v.failed == 0, "④ destroy clone no invariant failure");
    CHECK(v.live_clusters == base_live * 2u,
          "④ clone destroy returns its exclusive chain to free pool (-13)");
    CHECK(toy_reads(&v, &active, "V2"), "④ source intact after clone destroy");
    CHECK(toy_reads(&v, &snapshot, "V1"), "④ snapshot intact after clone destroy");

    toy_holder_release(&v, &snapshot);
    CHECK(v.failed == 0, "④ destroy snapshot no invariant failure");
    CHECK(v.live_clusters == base_live,
          "④ snapshot destroy returns its frozen chain to free pool (-13)");
    CHECK(toy_reads(&v, &active, "V2"), "④ source intact after snapshot destroy");

    toy_holder_release(&v, &active);
    CHECK(v.failed == 0, "④ destroy source holder no invariant failure");
    CHECK(v.live_clusters == 0u, "④ all clusters back in free pool (live == 0)");
    CHECK(v.cum_freed == v.cum_allocated, "④ freed clusters == allocated clusters");
    CHECK(v.rc.count == 0u, "④ refcount table has no leftover entries");
    CHECK(v.rc.n_underflow == 0u, "④ zero underflow events (no double free)");
    CHECK(refc_check(&v.rc) == REFC_OK, "④ table invariant holds at end");

    *out_live_base = base_live;
    *out_freed = v.cum_freed;
    *out_allocated = v.cum_allocated;
}

static void scenario_criterion4(void)
{
    uint64_t b1 = 0u, f1 = 0u, a1 = 0u;
    uint64_t b2 = 0u, f2 = 0u, a2 = 0u;

    printf("-- criterion4: all references dropped => clusters return to free pool --\n");
    scenario_criterion4_once(&b1, &f1, &a1);
    scenario_criterion4_once(&b2, &f2, &a2);
    CHECK(b1 == b2 && f1 == f2 && a1 == a2,
          "④ rerun produces identical readings (live base / freed / allocated)");
    printf("    [读数] base=%llu freed=%llu allocated=%llu (run1==run2)\n",
           (unsigned long long)b1, (unsigned long long)f1, (unsigned long long)a1);
}

int main(int argc, char **argv)
{
    const char *only = (argc > 1) ? argv[1] : NULL;

    if (only == NULL || strcmp(only, "criterion1") == 0) {
        scenario_criterion1();
    }
    if (only == NULL || strcmp(only, "criterion2") == 0) {
        scenario_criterion2();
    }
    if (only == NULL || strcmp(only, "criterion3") == 0) {
        scenario_criterion3();
    }
    if (only == NULL || strcmp(only, "criterion3b") == 0) {
        scenario_snapshot_destroy();
    }
    if (only == NULL || strcmp(only, "criterion4") == 0) {
        scenario_criterion4();
    }
    if (only != NULL) {
        printf("[E0] test_clone_model (%s): %d checks, %d failed\n", only, g_checks, g_fails);
    } else {
        printf("[E0] test_clone_model: %d checks, %d failed\n", g_checks, g_fails);
    }
    if (only != NULL) {
        printf("%s\n", (g_fails == 0) ? "PASS" : "FAIL");
    }
    return (g_fails == 0) ? 0 : 1;
}
