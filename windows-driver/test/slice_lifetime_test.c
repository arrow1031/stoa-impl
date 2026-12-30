/* slice_lifetime_test.c —— FCB 生命周期切片的 mock 回归（跑生产代码原文）。
 *
 * 抽取：gen_slice.py lifetime <inc> —— 按函数名 + 花括号配平机械取出
 *       StfsWinFcbDropSlots / StfsWinFcbFree 的**原文**（不改一字）。
 *
 * 判定目标（对应 task-14 的 L 组）：
 *   L1 文件 FCB：独占槽 + 父槽 各恰好释放一次，计数 1→0
 *   L2 目录 FCB：只释放自己的槽（父借用不释放）
 *   L3 根/借用 FCB：一个槽都不释放，计数仍要 1→0
 *   L4 重复 FcbFree：第二次必须早退（不重复 free、不重复递减）
 *   L5 core_alive=FALSE（post-REMOVE）：**不碰**已退役的槽表（slot_of 调用 0 次）
 *   L6 Cleanup→Close 组合：DropSlots 后再 FcbFree，每个槽仍只释放一次
 *   L7 2000 轮 bind→FcbFree：计数归零、池与槽全回收（这是真 Close 语义的等价覆盖）
 *   L8 magic 不匹配：记录**当前行为**（不释放、不递减）—— 见报告 R2 风险，若实现改为
 *      「仍释放并递减」，本用例会红，属预期的 tripwire
 */
/* ★2026-12-14（gate-sweep）：WDK 标量 + 产品 STFS_WIN_FCB 统一来自
 * verify/mock_win_types.h。原来这里手抄了一份 9 字段的 FCB 抄本（magic/is_dir/
 * owns_slot / handle / pending_delete / dir_parent / open_token / open_linked）——
 * 产品一加字段（declared_size/declared_set/can_write_meta …）抄本就掉队。
 * 现在只有一份，按字段名使用，不依赖顺序。 */
#include "mock_win_types.h"

#define STFS_WIN_FCB_MAGIC  0x42434653u

typedef struct stfs_meta_handle_slot { int in_use; int tag; } stfs_meta_handle_slot_t;

/* task-204（S2）：FcbFree 现在读 fo->SectionObjectPointer->SharedCacheMap（判 SecLeak），
 * 且 StfsWinFcbOf 看 FsContext2（#ifdef STFS_WIN_USE_CC 分支，本切片未定义 ⇒ 走 FsContext 分支）。
 * FILE_OBJECT_MOCK 必须带上这个成员，否则切片编译失败——与真 FILE_OBJECT 同形。 */
typedef struct FILE_OBJECT_MOCK {
    STFS_WIN_FCB *FsContext;
    void *FsContext2;
    SECTION_OBJECT_POINTERS *SectionObjectPointer;
} FILE_OBJECT_MOCK;
typedef FILE_OBJECT_MOCK *PFILE_OBJECT;   /* 切片里 FcbFree 的签名要它 */
typedef struct MOCK_RESOURCE { int depth; } ERESOURCE;
static ERESOURCE g_lib_lock;
/* ---- 打开表替身：行为与生产的 StfsWinOpenLeave 一致 -------------------------
 * 判据（Lead 要求）：按 token 摘账、返回**该主体剩余打开数**、幂等（重复/未知 token
 * 返回 0 且不改状态）。生产实现见 stfs_win.c 的 open-core 切片；这里只保留 Lifetime
 * 切片真正调用的那一个入口，避免把整个表拖进来。 */
typedef struct MOCK_OPEN_ENT { uint64_t token; uint32_t subject; uint32_t in_use; } MOCK_OPEN_ENT;
#define MOCK_OPEN_CAP 8
typedef struct STFS_WIN_OPENS {
    MOCK_OPEN_ENT ent[MOCK_OPEN_CAP];
    int used;
} STFS_WIN_OPENS;
static int g_open_leave_calls;      /* 生产 FcbFree 真的走到了摘账点 */
static int g_open_leave_known;      /* 其中能定位到 token 的次数 */

static uint64_t mock_open_add(STFS_WIN_OPENS *o, uint32_t subject, uint64_t token)
{
    int i;
    if (o == NULL || token == 0ull) { return 0ull; }
    for (i = 0; i < MOCK_OPEN_CAP; i++) {
        if (o->ent[i].in_use == 0u) {
            o->ent[i].in_use = 1u;
            o->ent[i].subject = subject;
            o->ent[i].token = token;
            o->used++;
            return token;
        }
    }
    return 0ull;
}

static uint32_t StfsWinOpenLeave(STFS_WIN_OPENS *o, uint64_t token)
{
    int i, n = 0;
    uint32_t subject;
    g_open_leave_calls++;
    if (o == NULL || token == 0ull) { return 0u; }
    for (i = 0; i < MOCK_OPEN_CAP; i++) {
        if (o->ent[i].in_use != 0u && o->ent[i].token == token) { break; }
    }
    if (i == MOCK_OPEN_CAP) { return 0u; }     /* 未知/已摘：幂等 no-op */
    g_open_leave_known++;
    subject = o->ent[i].subject;
    o->ent[i].in_use = 0u;
    o->ent[i].token = 0ull;
    if (o->used > 0) { o->used--; }
    for (i = 0; i < MOCK_OPEN_CAP; i++) {
        if (o->ent[i].in_use != 0u && o->ent[i].subject == subject) { n++; }
    }
    return (uint32_t)n;
}

/* ★ 2026-11-13（Lead 复核）：B5 之后真 STFS_WIN_DEV 多了 api / ktbl（以及 slots）。
 * 这里原来是**手写镜像**，结构体一改就漂 —— 今天这次（slice 红）就是它把 B5 的回归藏了一天。
 * 现在由 `gen_slice.py` 的 check_mock() 在**每次生成时**比对"切片实际用到的成员 vs mock 成员"，
 * 缺一个就红（见 windows-driver/README.md「切片 mock 必须与真结构体同源」）。
 * 空参数表 `()` = C 的"参数未指定"，调用点因此不必抄真签名（mock 只负责让切片编得过）。 */
/* stfs_kernel_slot_t 现在是 fs-api-design/stfs_kernel_types.h 的**不透明类型**
 * （经 mock_win_types.h 引入）。本文件只把它当句柄（指针 + 强制转换），不需要布局。 */
/* 首参给真类型、其余用 `...`：既让调用点编得过（C11 下 `()` 会撞
 * -Werror,-Wdeprecated-non-prototype），又不必把真签名抄一遍（抄了就是第二份会漂的契约）。 */
typedef struct stfs_win_api_mock {
    stfs_status_t (*dir_create)(stfs_handle_t, ...);
    stfs_status_t (*dir_remove)(stfs_handle_t, ...);
    stfs_status_t (*file_open)(stfs_handle_t, ...);
    stfs_status_t (*file_truncate)(stfs_handle_t, ...);
} stfs_win_api_mock_t;
typedef struct stfs_win_ktbl_mock {
    /* 2026-11-13：这里改成**精确签名**（不是 `...`）。`...` 只让调用点不必对签名，
     * 但表初始化时必须把真函数塞进来 ⇒ 变参指针与非变参函数**类型不兼容**（-`Wincompatible-function-pointer-types`）。
     * 生产调用点固定是 (h, vol) 两个参数，精确签名足够，且能真正检查类型。 */
    stfs_kernel_slot_t *(*slot_of)(stfs_handle_t, stfs_handle_t);
    void (*slot_free)(stfs_kernel_slot_t *);
} stfs_win_ktbl_mock_t;
typedef struct STFS_WIN_DEV {
    stfs_handle_t vol;
    ERESOURCE lib_lock;
    const stfs_win_api_mock_t *api;
    stfs_win_ktbl_mock_t ktbl;
    volatile LONG file_objects;
    STFS_WIN_OPENS opens;      /* ★ D40：生产 FcbFree 引用 &d->opens */
} STFS_WIN_DEV;

/* RtlZeroMemory / NonPagedPool / STFS_WIN_TAG 在 mock_win_types.h（同一份）。 */

/* ---- mock 槽表：能发现重复释放与越界 ---- */
#define MOCK_SLOTS 8192
static stfs_meta_handle_slot_t g_slots[MOCK_SLOTS];
static int g_slot_of_calls, g_slot_frees, g_slot_double_free, g_slot_bad_ptr;
static int g_table_live = 1;          /* 0 = 已退役（post-REMOVE） */
static int g_pool_allocs, g_pool_frees, g_dec_calls;

static stfs_meta_handle_slot_t *mock_slot_take(void)
{
    int i;
    for (i = 1; i < MOCK_SLOTS; i++) { if (g_slots[i].in_use == 0) { memset(&g_slots[i], 0, sizeof(g_slots[i])); g_slots[i].in_use = 1; return &g_slots[i]; } }
    return NULL;
}
static stfs_meta_handle_slot_t *stfs_meta_slot_of(stfs_handle_t h, stfs_handle_t vol)
{
    (void)vol;
    g_slot_of_calls++;
    if (g_table_live == 0) { g_slot_bad_ptr++; return NULL; }   /* 已退役还来碰 ⇒ 记账 */
    if (h == STFS_HANDLE_INVALID || h >= (stfs_handle_t)MOCK_SLOTS) { return NULL; }
    return &g_slots[h];
}
static void stfs_meta_slot_free(stfs_meta_handle_slot_t *s)
{
    if (s == NULL) { return; }
    if (s->in_use == 0) { g_slot_double_free++; return; }
    s->in_use = 0; g_slot_frees++;
}
static void StfsWinDiag(const void *name, ULONG v) { (void)name; (void)v; }
/* ★task-204（S2）：FcbFree 现在先 StfsWinFcbOf(fo)（产品里 FsContext2 优先、否则 FsContext，
 * 带 magic 校验）；本切片没有 Cc/stream（FsContext2 == NULL），FO 与 cleanup 切片同形
 * （fcb 挂在 FsContext）。桩只保留切片要的那条取指路。 */
static STFS_WIN_FCB *StfsWinFcbOf(PFILE_OBJECT fo) { return fo != NULL ? fo->FsContext : NULL; }
/* ★task-204（S2）：FcbFree 尾段判 SecLeak（SharedCacheMap 还在就记一笔）。本切片不测节，
 * 给空桩（判据断言的是槽/池/打开表/计数，不看 SecLeak）。 */
static void StfsWinCcNoteLeak(void) { }
/* ★task-204（S2）：CC 模式（STFS_WIN_USE_CC）下 FcbFree 才走这个函数；本切片未定义
 * 该宏 ⇒ 走非 CC 分支原样（#ifdef 会把它剥掉），所以不给桩。 */
static void ExAcquireResourceExclusiveLite(ERESOURCE *r, int wait) { (void)wait; r->depth++; }
static void ExReleaseResourceLite(ERESOURCE *r) { r->depth--; }
/* ★task-87（S1b）：生产库调用入口统一走 StfsWinLibCallEnter（取 lib_lock + 清 qio.dedup）。
 * mock 没有 qio 去重表；这里只保留取锁语义（等价于直接 ExAcquireResourceExclusiveLite）⇒
 * 锁计数（d->lib_lock.depth）的配对断言仍看得到这一把锁。 */
static BOOLEAN StfsWinLibCallEnter(STFS_WIN_DEV *d, BOOLEAN wait)
{
    ExAcquireResourceExclusiveLite(&d->lib_lock, (int)wait);
    return TRUE;
}

/* ★2026-12-14：按**产品 FCB 的真实大小**分配。原来写死 256 B —— 那时 FCB 是 9 字段的
 * 抄本（~48 B），恰好够；换成产品同构的 FCB（1064 B）后写越界 ⇒ 0xC0000374 堆破坏。
 * 这正是"抄本与产品不同构"藏起来的隐患：夹具的分配大小也跟着抄本的尺寸漂。 */
static void *mock_alloc(void) { g_pool_allocs++; return calloc(1, sizeof(STFS_WIN_FCB) + 64u); }
static void ExFreePoolWithTag(void *p, ULONG tag) { (void)tag; if (p != NULL) { g_pool_frees++; free(p); } }
/* L1/L4 要断言"只递减一次" ⇒ 这里保留**计数版**递减：函数换名 + 宏覆盖，
 * 其余 Interlocked 族仍用 mock_win_types.h 的同 WDK 语义实现。 */
static LONG mock_dec_counted(volatile LONG *p)
{
    g_dec_calls++;
    return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST);
}
#define InterlockedDecrement(p) mock_dec_counted(p)

/* ---------------- 生产代码原文（机械抽取） ---------------- */
#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_lifetime.inc"
#endif
#include SLICE_INC_FILE

static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", (label)); } \
    else { printf("  [FAIL] %s\n", (label)); g_fail++; } \
} while (0)

static void reset_all(void)
{
    (void)InterlockedDecrement;   /* 显式引用：变异自证会临时删掉唯一调用点，别让它变成未用函数 */
    memset(g_slots, 0, sizeof(g_slots));
    g_slot_of_calls = g_slot_frees = g_slot_double_free = g_slot_bad_ptr = 0;
    g_table_live = 1; g_pool_allocs = g_pool_frees = g_dec_calls = 0;
    g_open_leave_calls = g_open_leave_known = 0;
    g_lib_lock.depth = 0;
}

static STFS_WIN_FCB *mk_fcb(STFS_WIN_DEV *d, stfs_handle_t handle, ULONG owns,
                            stfs_handle_t parent, ULONG parent_own)
{
    STFS_WIN_FCB *f = (STFS_WIN_FCB *)mock_alloc();
    f->magic = STFS_WIN_FCB_MAGIC;
    f->handle = handle; f->owns_slot = owns;
    f->dir_parent = parent; f->dir_parent_own = parent_own;
    d->file_objects++;    /* 与生产 Create 的绑定点等价 */
    return f;
}

/* ★ 2026-11-13：把 mock 表接上（B5 之后切片走 d->ktbl.slot_of / slot_free）。
 * 不接 = 那两个 mock 没人引用 ⇒ -Werror unused-function；接了但传 NULL = 运行期空指针。
 * api 表这里留空成员：本切片不走 d->api->*（真走了会立刻空指针崩，切片本身就是证明），
 * **不**为了"看起来完整"编一个假实现。 */
static stfs_kernel_slot_t *slice_ktbl_slot_of(stfs_handle_t h, stfs_handle_t vol)
{
    return (stfs_kernel_slot_t *)(void *)stfs_meta_slot_of(h, vol);
}
static void slice_ktbl_slot_free(stfs_kernel_slot_t *s)
{
    stfs_meta_slot_free((stfs_meta_handle_slot_t *)(void *)s);
}
static const stfs_win_api_mock_t g_slice_api;
static const stfs_win_ktbl_mock_t g_slice_ktbl = { slice_ktbl_slot_of, slice_ktbl_slot_free };

#define SLICE_DEV_INIT(pp) do { \
    memset((pp), 0, sizeof(*(pp))); \
    (pp)->api  = &g_slice_api; \
    (pp)->ktbl = g_slice_ktbl; \
} while (0)

int main(void)
{
    printf("== L1 文件 FCB：独占槽 + 父槽各释放一次 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f;
        stfs_handle_t h, p;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        p = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, p, 1u); fo.FsContext = f;
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_slot_frees == 2 && g_slot_double_free == 0, "L1 两个槽各释放一次且无重复释放");
        CHECK(g_pool_frees == 1, "L1 FCB 池块已释放");
        CHECK(d.file_objects == 0 && g_dec_calls == 1, "L1 file_objects 1→0 恰好递减一次");
        CHECK(fo.FsContext == NULL, "L1 FsContext 已清空");
        CHECK(g_lib_lock.depth == 0, "L1 锁已配对");
    }

    printf("== L2 目录 FCB：父借用不释放 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h, p;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        p = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, p, 0u); fo.FsContext = f;
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_slot_frees == 1, "L2 只释放自己的槽");
        CHECK(g_slots[p].in_use == 1, "L2 借用的父槽仍在使用（未被误释放）");
        CHECK(d.file_objects == 0, "L2 计数归零");
    }

    printf("== L3 根/借用 FCB：一个槽都不释放，计数仍归零 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        f = mk_fcb(&d, STFS_HANDLE_INVALID, 0u, STFS_HANDLE_INVALID, 0u); fo.FsContext = f;
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_slot_frees == 0, "L3 没有槽被释放");
        CHECK(d.file_objects == 0 && g_dec_calls == 1, "L3 计数 1→0（FCB 仍被释放）");
        CHECK(g_pool_frees == 1, "L3 FCB 池块已释放");
    }

    printf("== L4 重复 FcbFree：第二次必须早退 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, STFS_HANDLE_INVALID, 0u); fo.FsContext = f;
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_slot_frees == 1 && g_slot_double_free == 0, "L4 只释放一次，无重复释放");
        CHECK(g_dec_calls == 1 && d.file_objects == 0, "L4 只递减一次（重复 Free 早退）");
        CHECK(g_pool_frees == 1, "L4 池块只释放一次");
    }

    printf("== L5 core_alive=FALSE：不碰已退役槽表 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h, p;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        p = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, p, 1u); fo.FsContext = f;
        g_table_live = 0;            /* 模拟 REMOVE 已释放槽表 */
        StfsWinFcbFree(&d, (void *)&fo, FALSE);
        CHECK(g_slot_of_calls == 0 && g_slot_bad_ptr == 0, "L5 退役后一次都没解引用槽表");
        CHECK(g_slot_frees == 0, "L5 不释放任何槽");
        CHECK(g_pool_frees == 1 && d.file_objects == 0, "L5 私有 FCB 仍释放、计数仍归零（不泄漏）");
    }

    printf("== L6 Cleanup→Close 组合：每个槽仍只释放一次 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h, p;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        p = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, p, 1u); fo.FsContext = f;
        StfsWinFcbDropSlots(&d, f);              /* CLEANUP 干的活 */
        StfsWinFcbFree(&d, (void *)&fo, TRUE);   /* CLOSE 干的活 */
        CHECK(g_slot_frees == 2 && g_slot_double_free == 0, "L6 两个槽各一次、无重复");
        CHECK(d.file_objects == 0 && g_dec_calls == 1, "L6 计数只递减一次");
    }

    printf("== L7 2000 轮 bind→FcbFree：计数/池/槽全回收 ==\n");
    {
        STFS_WIN_DEV d; int i; FILE_OBJECT_MOCK fo;
        SLICE_DEV_INIT(&d); reset_all();
        for (i = 0; i < 2000; i++) {
            stfs_handle_t h, p; STFS_WIN_FCB *f;
            memset(&fo, 0, sizeof(fo));
            h = (stfs_handle_t)(mock_slot_take() - g_slots);
            p = (stfs_handle_t)(mock_slot_take() - g_slots);
            f = mk_fcb(&d, h, 1u, p, 1u); fo.FsContext = f;
            StfsWinFcbFree(&d, (void *)&fo, TRUE);
        }
        CHECK(g_slot_frees == 4000 && g_slot_double_free == 0, "L7 4000 个槽各释放一次");
        CHECK(d.file_objects == 0 && g_dec_calls == 2000, "L7 计数 2000 次增减后归零");
        CHECK(g_pool_allocs == 2000 && g_pool_frees == 2000, "L7 池分配/释放平衡");
    }

    printf("== L8 magic 不匹配：记录当前行为（R2 tripwire）==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        f = mk_fcb(&d, h, 1u, STFS_HANDLE_INVALID, 0u); fo.FsContext = f;
        f->magic = 0u;                  /* 伪造损坏 */
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_pool_frees == 0 && d.file_objects == 1 && fo.FsContext == f,
              "L8 当前实现：magic 不匹配 ⇒ 不释放/不递减（R2 风险，改实现时本项应变红）");
    }


    printf("== L9 CLOSE 兜底摘打开表账：按 token 摘、返回剩余数、幂等 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h;
        uint64_t tok;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        tok = mock_open_add(&d.opens, 7u, 101ull);
        (void)mock_open_add(&d.opens, 7u, 102ull);      /* 同一主体的第二个打开 */
        CHECK(tok == 101ull && d.opens.used == 2, "L9 两个打开登记在同一主体");
        f = mk_fcb(&d, h, 1u, STFS_HANDLE_INVALID, 0u);
        f->open_token = tok; f->open_linked = 1u;
        fo.FsContext = f;
        StfsWinFcbFree(&d, (void *)&fo, TRUE);
        CHECK(g_open_leave_calls == 1 && g_open_leave_known == 1, "L9 CLOSE 正好摘一次账");
        CHECK(d.opens.used == 1, "L9 还剩另一个打开（同主体剩 1）");
        StfsWinFcbFree(&d, (void *)&fo, TRUE);          /* 重复 CLOSE 必须早退 */
        CHECK(g_open_leave_calls == 1 && d.opens.used == 1, "L9 重复 CLOSE 不再摘账（幂等）");
        CHECK(d.file_objects == 0 && g_pool_frees == 1, "L9 计数与池仍正确");
    }

    printf("== L10 post-REMOVE（core_alive=FALSE）：不碰已拆除的打开表 ==\n");
    {
        STFS_WIN_DEV d; FILE_OBJECT_MOCK fo; STFS_WIN_FCB *f; stfs_handle_t h;
        uint64_t tok;
        SLICE_DEV_INIT(&d); memset(&fo, 0, sizeof(fo)); reset_all();
        h = (stfs_handle_t)(mock_slot_take() - g_slots);
        tok = mock_open_add(&d.opens, 9u, 201ull);
        f = mk_fcb(&d, h, 1u, STFS_HANDLE_INVALID, 0u);
        f->open_token = tok; f->open_linked = 1u;
        fo.FsContext = f;
        g_table_live = 0;                                /* REMOVE 已释放槽表/打开表 */
        StfsWinFcbFree(&d, (void *)&fo, FALSE);
        CHECK(g_open_leave_calls == 0, "L10 late-close 不去动已拆除的打开表");
        CHECK(d.opens.used == 1 && g_slot_of_calls == 0 && g_slot_bad_ptr == 0,
              "L10 打开表与槽表都没被解引用");
        CHECK(d.file_objects == 0 && g_pool_frees == 1, "L10 私有 FCB 仍释放、计数归零");
    }

    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}