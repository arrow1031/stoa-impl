/*
 * wm_probe.c —— 弱内存序专项探针（`verify/carrier_matrix.py` 的 `wm` 套件）
 * ============================================================================
 * 为什么需要它
 * -----------
 * 包 80 的 ring 在头文件里公开声明了两条**内存序契约**（`stfs_translate.h` §8 注释 ① ②）：
 *   ① 只有 `COMMITTED` 的槽位可见；② 生产者 **release** 发布 `COMMITTED`，
 *      消费者 **acquire** 读取。
 * 而该包自己的 `ring.c` 顶部写着：**"在弱内存序架构上验证"是 AC-80.8 的要求，
 * 属人工/ARM 环境，x86_64 通过不构成证据。**
 * 本探针就是把这句话变成**可重复的门禁/矩阵证据**：同一个源码，分别编到
 * x86_64（强内存序宿主/客机）与 aarch64（弱内存序客机）上跑，比对结论。
 *
 * 三个探针（一个二进制，输出全 ASCII 的 `WM_*` 标记，便于跨载体逐字比对）
 * ---------------------------------------------------------------------------
 *   ① RING —— **正对照，用的是 StFS 的公开接口**：真跑 `stfs_tl_ring_produce_*` /
 *      `stfs_tl_ring_consume` 的 SPSC 生产消费。载荷是自校验模式
 *      `word[i] = mix(seq, i)`；消费者**只在 acquire 读到 COMMITTED 之后**才读载荷，
 *      逐字核对。任何"看到 COMMITTED 却读到不完整载荷"都计一次违例
 *      （`WM_RING_VIOL`）——这正是 release/acquire 缺失时该出现的症状。
 *      有牙判据：`WM_RING_DONE` 必须等于迭代数（证明**真的跑完**，不是空转骗绿）。
 *
 *   ② SB —— **平台内存序探针**（经典 store-buffering litmus）：
 *      `t0: X=1; r0=Y` / `t1: Y=1; r1=X`，两边都用 relaxed 原子。
 *      TSO（x86_64）下 `r0==0 && r1==0` 不可能；真弱内存序下可以。
 *      `WM_SB_VIOL` 就是**本载体到底有多弱**的量化读数——它决定负对照③能不能被动态打出来。
 *
 *   ③ NEG / POS —— **负对照与配对正对照，自建同构实现，不使用 StFS**：
 *      结构完全一样（普通内存载荷 + 一个发布位 + 一个确认位），唯一差别是
 *      POS 用 release/acquire，NEG 用 relaxed（等价于"故意把屏障删掉"）。
 *      两者跑同样压力：POS 应当 0 违例（"有屏障 ⇒ 一致"），NEG 若 >0 违例即为
 *      "去掉屏障 ⇒ 能观察到不一致"的**动态**证据。
 *
 * 编译口径（由 `carrier_matrix.py` 固定，三载体一致）
 * --------------------------------------------------
 *   `-std=c11 -Wall -Wextra -Werror -O2 -pthread`
 *   `-DWM_FORCE_RELAXED` 只用于**静态证据**那一趟：把 POS 也降级为 relaxed，
 *   用来在 aarch64 汇编里对照"屏障指令在 / 不在"。
 *
 * 用法：`cmwm [ring_iters] [sb_rounds] [neg_iters]`
 */

#if !defined(_WIN32)
#  define _GNU_SOURCE 1
#endif

#include "stfs_translate.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ==========================================================================
 * 内存序原语选择
 * ========================================================================== */

#if defined(WM_FORCE_RELAXED)
/* 静态对照趟：连"正对照"也降级为 relaxed ⇒ 汇编里应当**一条屏障都没有**。 */
#  define WM_PUB_STORE(p, v) __atomic_store_n(&(p)->flag, (uint32_t)(v), __ATOMIC_RELAXED)
#  define WM_PUB_LOAD(p)     __atomic_load_n(&(p)->flag, __ATOMIC_RELAXED)
#  define WM_ACK_STORE(p, v) __atomic_store_n(&(p)->ack, (uint32_t)(v), __ATOMIC_RELAXED)
#  define WM_ACK_LOAD(p)     __atomic_load_n(&(p)->ack, __ATOMIC_RELAXED)
#  define WM_MODE_NAME       "RELAXED-对照趟"
#else
/* 正对照：release 发布 / acquire 读取（与 ring.c 同一套语义）。 */
#  define WM_PUB_STORE(p, v) __atomic_store_n(&(p)->flag, (uint32_t)(v), __ATOMIC_RELEASE)
#  define WM_PUB_LOAD(p)     __atomic_load_n(&(p)->flag, __ATOMIC_ACQUIRE)
#  define WM_ACK_STORE(p, v) __atomic_store_n(&(p)->ack, (uint32_t)(v), __ATOMIC_RELEASE)
#  define WM_ACK_LOAD(p)     __atomic_load_n(&(p)->ack, __ATOMIC_ACQUIRE)
#  define WM_MODE_NAME       "release/acquire"
#endif

/* 负对照：**故意去掉屏障**（relaxed 位 + 普通内存载荷）。 */
#define NP_RAW_STORE(ptr, v) __atomic_store_n((ptr), (uint32_t)(v), __ATOMIC_RELAXED)
#define NP_RAW_LOAD(ptr)     __atomic_load_n((ptr), __ATOMIC_RELAXED)

#define WM_SPIN_LIMIT ((uint64_t)1000000000ull)

static uint64_t wm_spin_guard(uint64_t spins, uint64_t *overflow)
{
    if (spins > WM_SPIN_LIMIT) {
        (*overflow)++;
        return 0u;                     /* 0 = 放弃等待 */
    }
    return 1u;
}

/* ==========================================================================
 * ① RING：StFS 公开 ring 接口的 SPSC 正对照
 * ========================================================================== */

#define WM_CAP     ((uint32_t)64u)              /* 2 的幂；64*4096 = 256 KiB */
#define WM_PAYLEN  ((uint32_t)512u)             /* = 64 个 64 位字 */
#define WM_WORDS   (WM_PAYLEN / 8u)

static uint8_t        g_ring_mem[64u + (size_t)WM_CAP * (size_t)STFS_RING_SLOT_SIZE];
static stfs_tl_ring_t g_ring;

static uint64_t g_ring_iters = 100000u;
static uint64_t g_ring_done;            /* 消费者成功消费的轮数（有牙判据） */
static uint64_t g_ring_produced;
static uint64_t g_ring_viol;            /* 违例次数 */
static uint64_t g_ring_fail;            /* 接口调用意外失败 */
static uint64_t g_ring_mismatch_bytes;
static uint64_t g_ring_first_seq, g_ring_first_off, g_ring_first_got, g_ring_first_want;
static volatile int g_ring_abort;       /* 首次违例即收工：不再空转，避免"违例后被兜底等待"糊住结论 */

/** 载荷第 i 个 64 位字的期望值：只由 (seq, i) 决定 ⇒ 可自校验、无法被陈旧内容巧合命中。 */
static uint64_t wm_word(uint64_t seq, uint32_t i)
{
    uint64_t x = seq * 0x9E3779B97F4A7C15ull + ((uint64_t)i * 0xD6E8FEB86659FD93ull);
    x ^= x >> 29;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 32;
    return x;
}

static void *ring_producer(void *arg)
{
    uint64_t seq;
    (void)arg;
    for (seq = 1u; seq <= g_ring_iters; seq++) {
        uint32_t      idx = 0u;
        stfs_status_t rc;
        uint64_t      spins = 0u;
        uint64_t      ovf = 0u;
        stfs_ring_slot_t *slot;
        uint64_t     *words;
        uint32_t      i;

        if (g_ring_abort) {
            return NULL;
        }

        /* 背压：槽位仍是 COMMITTED（消费者没 ack）时必须等，不许覆盖。 */
        for (;;) {
            rc = stfs_tl_ring_produce_begin(&g_ring, 1u, seq, &idx);
            if (rc == STFS_OK) {
                break;
            }
            if (rc != STFS_ERR_BUFFER_TOO_SMALL) {
                g_ring_fail++;
                return NULL;
            }
            if (!wm_spin_guard(++spins, &ovf)) {
                g_ring_fail++;
                return NULL;
            }
        }
        if (stfs_tl_ring_slot_at(&g_ring, idx, &slot) != STFS_OK) {
            g_ring_fail++;
            return NULL;
        }
        /* 载荷 = 槽位头之后 512 字节；**普通内存写**（不 volatile）。
         * 这正是"release 发布"要保护的那批写。 */
        words = (uint64_t *)(void *)((uint8_t *)slot + STFS_RING_SLOT_HEADER_SIZE);
        for (i = 0u; i < WM_WORDS; i++) {
            words[i] = wm_word(seq, i);
        }
        rc = stfs_tl_ring_produce_commit(&g_ring, idx, WM_PAYLEN, 0u);
        if (rc != STFS_OK) {
            g_ring_fail++;
            return NULL;
        }
        g_ring_produced = seq;
    }
    return NULL;
}

static void ring_record(uint64_t seq, uint64_t off, uint64_t got, uint64_t want)
{
    if (g_ring_first_off == 0u && g_ring_first_want == 0u) {
        g_ring_first_seq = seq;
        g_ring_first_off = off;
        g_ring_first_got = got;
        g_ring_first_want = want;
    }
    g_ring_abort = 1;
}

static void *ring_consumer(void *arg)
{
    uint64_t k;
    (void)arg;
    for (k = 1u; k <= g_ring_iters; k++) {
        uint32_t       idx = (uint32_t)(((k - 1u) % (uint64_t)WM_CAP));
        const uint8_t *p = NULL;
        uint32_t       len = 0u;
        stfs_status_t  rc = STFS_OK;
        uint64_t       spins = 0u;
        uint64_t       ovf = 0u;
        int            bad = 0;

        if (g_ring_abort) {
            return NULL;
        }

        for (;;) {
            rc = stfs_tl_ring_consume(&g_ring, idx, &p, &len);
            if (rc == STFS_OK) {
                break;
            }
            if (rc == STFS_ERR_NOT_READY || rc == STFS_ERR_NOT_FOUND) {
                if (wm_spin_guard(++spins, &ovf)) {
                    continue;
                }
                g_ring_fail++;
                return NULL;
            }
            /* INVALID_ARG = 视图错位/自述下标不符：契约违例。 */
            g_ring_viol++;
            ring_record(k, 0u, (uint64_t)(uint32_t)rc, 0u);
            bad = 1;
            break;
        }
        if (!bad) {
            if (len != WM_PAYLEN) {
                g_ring_viol++;
                ring_record(k, 0u, (uint64_t)len, (uint64_t)WM_PAYLEN);
            } else {
                const uint64_t *words = (const uint64_t *)(const void *)p;
                uint32_t i;
                /* 序号自述：每个载荷字的第 0 字里没有序号，故直接核对全部字
                 * —— 错序会被 wm_word 的自校验抓成 mismatch。 */
                for (i = 0u; i < WM_WORDS; i++) {
                    uint64_t want = wm_word(k, i);
                    uint64_t got  = words[i];
                    if (got != want) {
                        g_ring_viol++;
                        g_ring_mismatch_bytes++;
                        ring_record(k, (uint64_t)i * 8u, got, want);
                        break;
                    }
                }
            }
            (void)stfs_tl_ring_ack(&g_ring, idx);
            g_ring_done = k;
        }
    }
    return NULL;
}

static int probe_ring(void)
{
    pthread_t tp, tc;
    stfs_status_t rc;

    rc = stfs_tl_ring_init(g_ring_mem, (uint64_t)sizeof(g_ring_mem), WM_CAP, &g_ring);
    if (rc != STFS_OK) {
        printf("WM_RING_INIT_FAIL=%d\n", (int)rc);
        return 1;
    }
    if (pthread_create(&tp, NULL, ring_producer, NULL) != 0) {
        printf("WM_RING_THREAD_FAIL=1\n");
        return 1;
    }
    if (pthread_create(&tc, NULL, ring_consumer, NULL) != 0) {
        printf("WM_RING_THREAD_FAIL=1\n");
        return 1;
    }
    pthread_join(tp, NULL);
    pthread_join(tc, NULL);

    printf("WM_RING_ITERS=%llu\n", (unsigned long long)g_ring_iters);
    printf("WM_RING_PRODUCED=%llu\n", (unsigned long long)g_ring_produced);
    printf("WM_RING_DONE=%llu\n", (unsigned long long)g_ring_done);
    printf("WM_RING_VIOL=%llu\n", (unsigned long long)g_ring_viol);
    printf("WM_RING_FAIL=%llu\n", (unsigned long long)g_ring_fail);
    printf("WM_RING_MISMATCH=%llu\n", (unsigned long long)g_ring_mismatch_bytes);
    printf("WM_RING_FIRST=seq%llu/off%llu/got%llu/want%llu\n",
           (unsigned long long)g_ring_first_seq, (unsigned long long)g_ring_first_off,
           (unsigned long long)g_ring_first_got, (unsigned long long)g_ring_first_want);
    return 0;
}

/* ==========================================================================
 * ② SB：store-buffering litmus（量本载体有多弱）
 * ========================================================================== */

static int              g_sb_x, g_sb_y;
static int              g_sb_r0, g_sb_r1;
static uint64_t         g_sb_rounds = 20000u;
static uint64_t         g_sb_viol;
static pthread_barrier_t g_sb_bar;

static void *sb_t0(void *arg)
{
    uint64_t r;
    (void)arg;
    for (r = 0u; r < g_sb_rounds; r++) {
        (void)pthread_barrier_wait(&g_sb_bar);
        __atomic_store_n(&g_sb_x, 1, __ATOMIC_RELAXED);
        g_sb_r0 = __atomic_load_n(&g_sb_y, __ATOMIC_RELAXED);
        (void)pthread_barrier_wait(&g_sb_bar);
        if (g_sb_r0 == 0 && g_sb_r1 == 0) {
            g_sb_viol++;
        }
        __atomic_store_n(&g_sb_x, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_sb_y, 0, __ATOMIC_RELAXED);
    }
    return NULL;
}

static void *sb_t1(void *arg)
{
    uint64_t r;
    (void)arg;
    for (r = 0u; r < g_sb_rounds; r++) {
        (void)pthread_barrier_wait(&g_sb_bar);
        __atomic_store_n(&g_sb_y, 1, __ATOMIC_RELAXED);
        g_sb_r1 = __atomic_load_n(&g_sb_x, __ATOMIC_RELAXED);
        (void)pthread_barrier_wait(&g_sb_bar);
    }
    return NULL;
}

static int probe_sb(void)
{
    pthread_t t0, t1;
    if (pthread_barrier_init(&g_sb_bar, NULL, 2u) != 0) {
        printf("WM_SB_INIT_FAIL=1\n");
        return 1;
    }
    if (pthread_create(&t0, NULL, sb_t0, NULL) != 0 ||
        pthread_create(&t1, NULL, sb_t1, NULL) != 0) {
        printf("WM_SB_THREAD_FAIL=1\n");
        return 1;
    }
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);
    pthread_barrier_destroy(&g_sb_bar);
    printf("WM_SB_ROUNDS=%llu\n", (unsigned long long)g_sb_rounds);
    printf("WM_SB_VIOL=%llu\n", (unsigned long long)g_sb_viol);
    return 0;
}

/* ==========================================================================
 * ③ NEG / POS：自建同构 SPSC（不使用 StFS）
 * ========================================================================== */

#define NP_WORDS 8u                       /* 载荷 64 字节（普通内存，非 volatile） */

struct np_chan {
    volatile uint32_t flag;               /* 发布位：flag == 轮次 ⇒ 载荷可读 */
    volatile uint32_t ack;                /* 确认位：ack  == 轮次 ⇒ 可复用 */
    uint64_t          data[NP_WORDS];      /* **普通内存**：屏障要保护的就是它 */
};

static struct np_chan    g_np_neg;        /* 负对照：无屏障 */
static struct np_chan    g_np_pos;        /* 配对正对照：release/acquire */
static uint64_t          g_np_iters = 2000000u;
static uint64_t          g_np_neg_viol, g_np_pos_viol;
static uint64_t          g_np_neg_first_round, g_np_neg_first_idx;
static uint64_t          g_np_pos_first_round, g_np_pos_first_idx;
static uint64_t          g_np_neg_spin_out, g_np_pos_spin_out;

static uint64_t np_word(uint64_t round, uint32_t i)
{
    return (round * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)i * 0xA24BAED4963EE407ull);
}

/** 负对照生产者：**普通内存写载荷 + relaxed 发布位**（等价于把屏障删掉）。 */
static void np_producer_neg(struct np_chan *c, uint64_t iters)
{
    uint64_t r;
    for (r = 1u; r <= iters; r++) {
        uint32_t i;
        uint64_t spins = 0u;
        for (i = 0u; i < NP_WORDS; i++) {
            c->data[i] = np_word(r, i);
        }
        NP_RAW_STORE(&c->flag, (uint64_t)r);
        while (NP_RAW_LOAD(&c->ack) != (uint32_t)r) {
            if (++spins > WM_SPIN_LIMIT) {
                g_np_neg_spin_out++;
                return;
            }
        }
    }
}

static void np_consumer_neg(struct np_chan *c, uint64_t iters)
{
    uint64_t r;
    for (r = 1u; r <= iters; r++) {
        uint32_t i;
        uint64_t spins = 0u;
        while (NP_RAW_LOAD(&c->flag) != (uint32_t)r) {
            if (++spins > WM_SPIN_LIMIT) {
                g_np_neg_spin_out++;
                return;
            }
        }
        for (i = 0u; i < NP_WORDS; i++) {
            if (c->data[i] != np_word(r, i)) {
                g_np_neg_viol++;
                if (g_np_neg_first_round == 0u) {
                    g_np_neg_first_round = r;
                    g_np_neg_first_idx = i;
                }
                break;
            }
        }
        NP_RAW_STORE(&c->ack, (uint64_t)r);
    }
}

/** 配对正对照生产者：与负对照**逐行同构**，只把发布/确认换成 release/acquire。 */
static void np_producer_pos(struct np_chan *c, uint64_t iters)
{
    uint64_t r;
    for (r = 1u; r <= iters; r++) {
        uint32_t i;
        uint64_t spins = 0u;
        for (i = 0u; i < NP_WORDS; i++) {
            c->data[i] = np_word(r, i);
        }
        WM_PUB_STORE(c, r);
        while (WM_ACK_LOAD(c) != (uint32_t)r) {
            if (++spins > WM_SPIN_LIMIT) {
                g_np_pos_spin_out++;
                return;
            }
        }
    }
}

static void np_consumer_pos(struct np_chan *c, uint64_t iters)
{
    uint64_t r;
    for (r = 1u; r <= iters; r++) {
        uint32_t i;
        uint64_t spins = 0u;
        while (WM_PUB_LOAD(c) != (uint32_t)r) {
            if (++spins > WM_SPIN_LIMIT) {
                g_np_pos_spin_out++;
                return;
            }
        }
        for (i = 0u; i < NP_WORDS; i++) {
            if (c->data[i] != np_word(r, i)) {
                g_np_pos_viol++;
                if (g_np_pos_first_round == 0u) {
                    g_np_pos_first_round = r;
                    g_np_pos_first_idx = i;
                }
                break;
            }
        }
        WM_ACK_STORE(c, r);
    }
}

struct np_pair { void (*prod)(struct np_chan *, uint64_t); void (*cons)(struct np_chan *, uint64_t);
                 struct np_chan *ch; };

static void *np_prod_thread(void *arg)
{
    struct np_pair *p = (struct np_pair *)arg;
    p->prod(p->ch, g_np_iters);
    return NULL;
}

static void *np_cons_thread(void *arg)
{
    struct np_pair *p = (struct np_pair *)arg;
    p->cons(p->ch, g_np_iters);
    return NULL;
}

static int np_run(void (*prod)(struct np_chan *, uint64_t),
                  void (*cons)(struct np_chan *, uint64_t),
                  struct np_chan *ch)
{
    pthread_t tp, tc;
    struct np_pair pair;
    pair.prod = prod;
    pair.cons = cons;
    pair.ch = ch;
    if (pthread_create(&tp, NULL, np_prod_thread, &pair) != 0) {
        return 1;
    }
    if (pthread_create(&tc, NULL, np_cons_thread, &pair) != 0) {
        return 1;
    }
    pthread_join(tp, NULL);
    pthread_join(tc, NULL);
    return 0;
}

static int probe_neg_pos(void)
{
    memset(&g_np_neg, 0, sizeof(g_np_neg));
    memset(&g_np_pos, 0, sizeof(g_np_pos));
    if (np_run(np_producer_neg, np_consumer_neg, &g_np_neg) != 0 ||
        np_run(np_producer_pos, np_consumer_pos, &g_np_pos) != 0) {
        printf("WM_NP_THREAD_FAIL=1\n");
        return 1;
    }
    printf("WM_NEG_ITERS=%llu\n", (unsigned long long)g_np_iters);
    printf("WM_NEG_VIOL=%llu\n", (unsigned long long)g_np_neg_viol);
    printf("WM_NEG_FIRST=round%llu/word%llu\n",
           (unsigned long long)g_np_neg_first_round, (unsigned long long)g_np_neg_first_idx);
    printf("WM_NEG_SPINOUT=%llu\n", (unsigned long long)g_np_neg_spin_out);
    printf("WM_POS_ITERS=%llu\n", (unsigned long long)g_np_iters);
    printf("WM_POS_VIOL=%llu\n", (unsigned long long)g_np_pos_viol);
    printf("WM_POS_FIRST=round%llu/word%llu\n",
           (unsigned long long)g_np_pos_first_round, (unsigned long long)g_np_pos_first_idx);
    printf("WM_POS_SPINOUT=%llu\n", (unsigned long long)g_np_pos_spin_out);
    return 0;
}

/* ==========================================================================
 * main
 * ========================================================================== */

static uint64_t arg_num(const char *s, uint64_t dflt)
{
    uint64_t v = 0u;
    if (s == NULL || *s == '\0') {
        return dflt;
    }
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint64_t)(*s - '0');
        s++;
    }
    return v == 0u ? dflt : v;
}

int main(int argc, char **argv)
{
    int rc = 0;

    g_ring_iters = arg_num(argc > 1 ? argv[1] : NULL, 100000u);
    g_sb_rounds  = arg_num(argc > 2 ? argv[2] : NULL, 20000u);
    g_np_iters   = arg_num(argc > 3 ? argv[3] : NULL, 2000000u);

    printf("WM_PROBE=1\n");
    printf("WM_MODE=%s\n", WM_MODE_NAME);
    printf("WM_SLOT_SIZE=%u\n", (unsigned)STFS_RING_SLOT_SIZE);
    printf("WM_SLOT_HEADER=%u\n", (unsigned)STFS_RING_SLOT_HEADER_SIZE);
    printf("WM_PAYLOAD_MAX=%u\n", (unsigned)STFS_RING_PAYLOAD_MAX);

    rc |= probe_ring();
    rc |= probe_sb();
    rc |= probe_neg_pos();

    printf("WM_DONE=1\n");
    return rc;
}
