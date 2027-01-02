/* slice_cleanup_test.c —— CLEANUP 切片（机械抽取生产 StfsWinCleanup 原文）的 mock 回归。
 *
 * 判据（task-26 / 库权威身份）：删除只按**主体**调 stfs_meta_dir_remove_subject，
 *   (a) 同名 replacement 不被删（删掉的是原 subject）
 *   (b) 同目录改名后删对（库按主体找当前位置）
 *   (c) 跨目录改名后仍删原 subject
 *   (d) 库回 NOT_FOUND ⇒ 不删、不报错、pending_delete 清零
 *   (e) 库回其它错误 ⇒ 照实上抛（CLEANUP 非成功）
 *   (f) 2026-12-14（放大器修复）：(e) 这种失败**不许静默回滚** —— 表项不摘（留作墓碑，
 *       下次打开仍 DELETE_PENDING）、DEL 位保留、open_linked 清零（CLOSE 不再替我们摘账）；
 *       删成功/NOT_FOUND/没试删除的路径与旧行为逐字一致（Leave + DropSlots）。
 * 另断言：库调用收到的 subject 就是 f->subject 原值；Leave/DropSlots 各一次；锁配对。
 */
/* ★2026-12-14（gate-sweep）：WDK 标量/状态码 + 产品公开面（stfs_subject_t /
 * stfs_handle_t / STFS_OK / STFS_ERR_* / STFS_HANDLE_INVALID）+ 产品 STFS_WIN_FCB
 * 统一来自 verify/mock_win_types.h。原来这里手抄了一份 12 字节的 stfs_subject_t
 * （真结构 40 B、字段更多）和一份 7 字段的 FCB 抄本 —— 产品给 FCB 加
 * declared_size / declared_set / can_write_meta 之后，本切片连同它的变异体
 * 一起编译失败（2026-12-14 的 run_slice_test 红门）。 */
#include "mock_win_types.h"

typedef struct MOCK_RESOURCE { int depth; } ERESOURCE;
static int g_lock_depth, g_lock_bad;
static void ExAcquireResourceExclusiveLite(ERESOURCE *r, int wait)
{ (void)r; (void)wait; g_lock_depth++; }
static void ExReleaseResourceLite(ERESOURCE *r)
{ (void)r; g_lock_depth--; if (g_lock_depth < 0) { g_lock_bad++; } }

typedef struct STFS_WIN_OPENS { int dummy; } STFS_WIN_OPENS;
/* ★ 2026-11-13（Lead 复核）：B5 之后真 STFS_WIN_DEV 多了 api / ktbl（以及 slots）。
 * 这里原来是**手写镜像**，结构体一改就漂 —— 今天这次（slice 红）就是它把 B5 的回归藏了一天。
 * 现在由 `gen_slice.py` 的 check_mock() 在**每次生成时**比对"切片实际用到的成员 vs mock 成员"，
 * 缺一个就红（见 windows-driver/README.md「切片 mock 必须与真结构体同源」）。
 * 空参数表 `()` = C 的"参数未指定"，调用点因此不必抄真签名（mock 只负责让切片编得过）。 */
/* stfs_kernel_slot_t 现在来自 fs-api-design/stfs_kernel_types.h（不透明，只当句柄用）。 */
/* 首参给真类型、其余用 `...`：既让调用点编得过（C11 下 `()` 会撞
 * -Werror,-Wdeprecated-non-prototype），又不必把真签名抄一遍（抄了就是第二份会漂的契约）。 */
typedef struct stfs_win_api_mock {
    stfs_status_t (*dir_create)(stfs_handle_t, ...);
    stfs_status_t (*dir_remove)(stfs_handle_t, ...);
    stfs_status_t (*file_open)(stfs_handle_t, ...);
    stfs_status_t (*file_truncate)(stfs_handle_t, ...);
    /* 2026-11-13：cleanup 切片走到 d->api->dir_remove_subject（删目录整棵子树）。
     * mock 成员少一个就编不过 —— 这正是 check_mock() 想抓的那类漂移，只是它按成员集合比，
     * 而这里缺的是**新出现的调用点**，所以由编译器抓。 */
    stfs_status_t (*dir_remove_subject)(stfs_handle_t, ...);
    /* 2026-12-18：CLEANUP 现在读 `d->api->flush_ex`（2026-12-17 4 处 commit_group_close 改走 api 主表）。 */
    stfs_status_t (*flush_ex)(stfs_handle_t, ...);
    /* H-43 P2：真实 ReclaimJournal 非空检查 checkpoint 成员。 */
    stfs_status_t (*checkpoint)(stfs_handle_t, ...);
} stfs_win_api_mock_t;
typedef struct stfs_win_ktbl_mock {
    stfs_kernel_slot_t *(*slot_of)(stfs_handle_t, ...);
    void (*slot_free)(stfs_kernel_slot_t *, ...);
} stfs_win_ktbl_mock_t;
typedef struct STFS_WIN_DEV {
    stfs_handle_t vol;
    ERESOURCE lib_lock;
    const stfs_win_api_mock_t *api;
    stfs_win_ktbl_mock_t ktbl;
    STFS_WIN_OPENS opens;
    BOOLEAN opened;
    /* 2026-12-18：CLEANUP 切片现在读 `d->journal.bound`（commit_group 收口点）。
     *   mock 只需要同名成员（check_mock 按名字比）；形状够用即可。 */
    struct { unsigned bound; void *jctx_mem; void *scratch; } journal;
    LONG io_dirty; /* 既有 CLEANUP 尾部显式收口点读它（沿主线 mock 同步） */
    LONG cg_gen;   /* H-43：CleanupBody 的 GROUP_OBSERVE 对齐需要 */
    LONG cg_draining; /* H-43 P2：救援守卫（worker 同款） */
    LONG cg_stop;
} STFS_WIN_DEV;
static int g_vol_can_write;
static ULONG StfsWinVolCanWrite(STFS_WIN_DEV *d) { (void)d; return (ULONG)g_vol_can_write; }

/* ★task-87（S1b）：生产库调用入口统一走 StfsWinLibCallEnter（取 lib_lock + 清 qio.dedup）。
 * mock 没有 qio 去重表；这里只保留取锁语义（等价于直接 ExAcquireResourceExclusiveLite）⇒
 * 判据里的 g_lock_depth 配对断言仍看得到这一把锁。 */
static BOOLEAN StfsWinLibCallEnter(STFS_WIN_DEV *d, BOOLEAN wait)
{
    ExAcquireResourceExclusiveLite(&d->lib_lock, (int)wait);
    return TRUE;
}

/* STFS_WIN_FCB 现在来自 mock_win_types.h（逐字段镜像 stfs_win.c，含 declared_* /
 * can_write_meta / name[] 等）。本切片按**字段名**赋值，不依赖字段顺序。 */

typedef struct MOCK_FILE_OBJECT { struct STFS_WIN_FCB *fcb; } MOCK_FILE_OBJECT;
typedef MOCK_FILE_OBJECT *PFILE_OBJECT;
typedef struct MOCK_DEVICE_OBJECT { void *DeviceExtension; } MOCK_DEVICE_OBJECT;
typedef MOCK_DEVICE_OBJECT *PDEVICE_OBJECT;
typedef struct MOCK_IRP { NTSTATUS status; ULONG info; } MOCK_IRP;
typedef MOCK_IRP *PIRP;
typedef struct MOCK_STACK { PFILE_OBJECT FileObject; UCHAR MajorFunction; } MOCK_STACK;
typedef MOCK_STACK *PIO_STACK_LOCATION;
static MOCK_STACK g_stack;
static PIO_STACK_LOCATION IoGetCurrentIrpStackLocation(PIRP Irp) { (void)Irp; return &g_stack; }

/* ---- 打开表 mock：可脚本化 ShouldDelete / DeletePending / Leave ---- */
typedef struct STFS_WIN_OPEN_KEY { uint32_t kind, a, b; } STFS_WIN_OPEN_KEY;
static int g_should_delete, g_delete_pending, g_leave_calls, g_drop_calls, g_fnmark_calls;
static uint64_t g_leave_tok;
/* ★2026-12-14：生产侧新增的累计读数（g_cleanup_del_ok_n / g_cleanup_del_fail_n）。
 *   切片只抽函数体 ⇒ 这两个全局必须在这里给替身，否则编不过。 */
static volatile LONG g_cleanup_del_ok_n, g_cleanup_del_fail_n;
/* H-43：失败 rc / 日志满救援计数；切片给同名替身。 */
static volatile LONG g_cleanup_del_fail_rc, g_cleanup_del_retry_n, g_cleanup_del_retry_rc;
static ULONG g_stfs_jrn_autocp = 1u;
/* ★task-253：生产 CLEANUP 在有在途待压作业且未删时延后还槽（记 CjDeferSlotN）⇒ 切片给同名的替身。 */
static volatile LONG g_cpj_defer_slot_n;
static void StfsWinOpenKeyOf(const stfs_subject_t *s, STFS_WIN_OPEN_KEY *k)
{ k->kind = s->kind; k->a = s->a; k->b = s->b; }
static BOOLEAN StfsWinOpenShouldDelete(STFS_WIN_OPENS *o, const STFS_WIN_OPEN_KEY *k, uint64_t tok)
{ (void)o; (void)k; (void)tok; return g_should_delete ? TRUE : FALSE; }
static BOOLEAN StfsWinOpenDeletePending(STFS_WIN_OPENS *o, const STFS_WIN_OPEN_KEY *k)
{ (void)o; (void)k; return g_delete_pending ? TRUE : FALSE; }
static uint32_t StfsWinOpenLeave(STFS_WIN_OPENS *o, uint64_t tok)
{ (void)o; g_leave_calls++; g_leave_tok = tok; return 0u; }

static void StfsWinFnMark(ULONG id) { (void)id; g_fnmark_calls++; }
/* 2026-12-14（基数控制）：生产侧的 g_defer_eof_mat_n 计数器已随零读点键
 *   DeferEofMatN 一起删除（只增不读的死状态），故本切片不再需要它的替身。 */
static void StfsWinDiag(const void *n, ULONG v) { (void)n; (void)v; }
static STFS_WIN_FCB *StfsWinFcbOf(PFILE_OBJECT fo) { return fo != NULL ? fo->fcb : NULL; }
static void StfsWinFcbDropSlots(STFS_WIN_DEV *d, STFS_WIN_FCB *f)
{ (void)d; (void)f; g_drop_calls++; }
static stfs_status_t StfsWinStatus(stfs_status_t rc) { return rc; }
static NTSTATUS StfsWinComplete(PIRP Irp, NTSTATUS st, ULONG info)
{ if (Irp != NULL) { Irp->status = st; Irp->info = info; } return st; }

/* ★task-210（COMMIT-GROUP）：CLEANUP 尾部会调 stfs_meta_commit_group_close（40 层提交点组收口）。
 * 本切片不测提交组：真实现「组未启用 ⇒ 立刻 STFS_OK、零设备 I/O」 ⇒ 这里按该默认语义给
 * STFS_OK 的桩（调用只证明符号在，判据里的删除/摘账路径不受影响）。 */
static stfs_status_t stfs_meta_commit_group_close(stfs_handle_t vol)
{ (void)vol; return STFS_OK; }

/* ★task-204（S2）：StfsWinCleanup 先掉 StfsWinCcCleanupHandle（关闭 Cc map）再判延后。
 * 本切片测删除身份/摘账，不测 Cc 缓存：给空桩。 */
static void StfsWinCcCleanupHandle(PFILE_OBJECT fo) { (void)fo; }

/* ---- 库 mock：**身份权威**在这张表里（按 subject 删除，名字只是表项属性） ---- */
#define MOCK_LIB_MAX 8
typedef struct MOCK_LIB_ENT { stfs_subject_t subject; stfs_handle_t parent; char name[32]; int live; } MOCK_LIB_ENT;
static MOCK_LIB_ENT g_lib[MOCK_LIB_MAX];
static int g_lib_n;
static int g_remove_calls, g_remove_rc;
static stfs_subject_t g_remove_subj, g_remove_affected;
static uint32_t g_remove_rec, g_remove_mark;

static int lib_add(uint32_t kind, uint32_t id, stfs_handle_t parent, const char *name)
{
    MOCK_LIB_ENT *e = &g_lib[g_lib_n % MOCK_LIB_MAX];
    memset(e, 0, sizeof(*e));
    e->subject.kind = kind; e->subject.a = id; e->subject.b = 0u;
    e->parent = parent; snprintf(e->name, sizeof(e->name), "%s", name); e->live = 1; g_lib_n++;
    return 1;
}
static int lib_find(const stfs_subject_t *s)
{
    int i;
    for (i = 0; i < MOCK_LIB_MAX; i++) {
        if (g_lib[i].live && g_lib[i].subject.kind == s->kind &&
            g_lib[i].subject.a == s->a && g_lib[i].subject.b == s->b) { return i; }
    }
    return -1;
}
/* H-43 P2：救援路径顺序（F=flush_ex mock / C=checkpoint mock / O=GroupObserveLocked /
 *   D=dir_remove_subject）与持锁断言（F/C/O 都必须在 lib_lock 内被调用）。 */
static char g_seq[24];
static int g_seq_n, g_lock_bad_mocks;
static void seq_add(char c)
{ if (g_seq_n < (int)sizeof(g_seq) - 1) { g_seq[g_seq_n++] = c; g_seq[g_seq_n] = 0; } }
static int g_flush_calls, g_cp_calls, g_obs_calls;
static stfs_status_t g_flush_rc, g_cp_rc;
static int g_second_delete_ok, g_obs_ret;
static volatile LONG g_jrn_auto_cp_n, g_jrn_auto_obs_done_n, g_jrn_auto_obs_pend_n, g_jrn_auto_rc;

static stfs_status_t stfs_meta_dir_remove_subject(stfs_handle_t vol, const stfs_subject_t *subject,
                                                  uint32_t recursive, uint32_t mark_only,
                                                  stfs_subject_t *affected, uint32_t *count)
{
    int i;
    (void)vol;
    g_remove_calls++; seq_add('D'); g_remove_subj = *subject; g_remove_rec = recursive; g_remove_mark = mark_only;
    if (count != NULL) { *count = 0u; }
    /* i 场景：首次删返回 -90，重试（第 2 次调用）才成功；j/k 场景重试仍失败。 */
    if (g_remove_rc != STFS_OK && !(g_second_delete_ok != 0 && g_remove_calls >= 2)) {
        return (stfs_status_t)g_remove_rc;
    }
    i = lib_find(subject);
    if (i < 0) { return STFS_ERR_NOT_FOUND; }
    g_lib[i].live = 0;
    if (affected != NULL) { *affected = g_lib[i].subject; g_remove_affected = *affected; }
    if (count != NULL) { *count = 1u; }
    return STFS_OK;
}

/* H-43 P2：真实 StfsWinReclaimJournal 已随 cleanup 切片抽入；这里只 mock 它的两条
 *   API 路径（flush_ex / checkpoint）和组对齐（GroupObserveLocked 模拟 waiter 结果）。 */
static stfs_status_t slice_api_flush_ex(stfs_handle_t vol, ...)
{
    (void)vol;
    g_flush_calls++;
    seq_add('F');
    if (g_lock_depth <= 0) { g_lock_bad_mocks++; }
    return g_flush_rc;
}
static stfs_status_t slice_api_checkpoint(stfs_handle_t vol, ...)
{ (void)vol; return STFS_OK; }   /* ReclaimJournal 只查非空；实际调用走 StfsWinEaCallEx mock */
static stfs_status_t StfsWinEaCallEx(uint32_t opcode, stfs_handle_t volume, stfs_handle_t object,
                                     const void *in, void *out, uint64_t flags)
{
    (void)volume; (void)object; (void)in; (void)out; (void)flags;
    if (opcode == (uint32_t)STFS_OP_CHECKPOINT) {
        g_cp_calls++;
        seq_add('C');
        if (g_lock_depth <= 0) { g_lock_bad_mocks++; }
        return g_cp_rc;
    }
    return STFS_OK;
}
static ULONG StfsWinGroupObserveLocked(STFS_WIN_DEV *d, LONG gen, stfs_status_t frc, ULONG cause)
{
    (void)d; (void)gen; (void)frc; (void)cause;
    g_obs_calls++;
    seq_add('O');
    if (g_lock_depth <= 0) { g_lock_bad_mocks++; }
    return (ULONG)g_obs_ret;
}

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_generated.inc"
#endif
/* ★ 2026-11-13：m9 变异要用的"确定错误" subject。**必须声明在 include 之前** ——
 * 变异体被注入进被 include 的生产代码里。原变异用 &g_lib[0].subject，而 g_lib[0] 恰好等于
 * f->subject(kind=1,a=11,b=0) ⇒ 等价于没变异，判据抓不到（是变异写错，不是判据没牙）。 */
static stfs_subject_t g_wrong_subject;

/* b265: cleanup slice now references lib debug/log + truncate helper + journal kick */
#define STFS_OP_FILE_TRUNCATE 0x0203u
#define STFS_OP_FILE_GET_ATTR 0x0201u
static volatile LONG g_jr_cp_n;
static void StfsWinDiagFlushKey(const wchar_t *k, ULONG v) { (void)k; (void)v; }
typedef struct { uint32_t struct_size; stfs_handle_t handle; uint64_t size; void *affected; void *affected_count; } stfs_ea_o2_truncate_args_t;
typedef struct { uint32_t struct_size; stfs_handle_t handle; uint32_t flags; stfs_file_attrs_t *out; } stfs_ea_o2_fgetattr_args_t;
static stfs_status_t StfsWinEaCall(uint32_t opcode, const void *side)
{ (void)opcode; (void)side; return STFS_OK; }
static void StfsWinMetaSessionBegin(STFS_WIN_DEV *d, PVOID Irp) { (void)d; (void)Irp; }
static void StfsWinMetaSessionJoinLocked(STFS_WIN_DEV *d) { (void)d; }
static void StfsWinMarkIoDirty(STFS_WIN_DEV *d) { (void)d; }
static uint32_t StfsWinDeclaredValid(STFS_WIN_DEV *d, STFS_WIN_FCB *f) { (void)d; (void)f; return 0u; }
static void StfsWinCcSetSizeLocked(STFS_WIN_FCB *f, uint64_t sz) { (void)f; (void)sz; }
static void StfsWinBumpTruncEpoch(STFS_WIN_DEV *d) { (void)d; }
static NTSTATUS StfsWinCleanupBody(STFS_WIN_DEV *d, STFS_WIN_FCB *f);
static stfs_status_t StfsWinReclaimJournal(STFS_WIN_DEV *d);
static NTSTATUS StfsWinCleanupDeep(STFS_WIN_DEV *d, STFS_WIN_FCB *f) { return StfsWinCleanupBody(d, f); }
static void StfsWinFileLog(const char *tag, BOOLEAN has_rc, NTSTATUS rc)
{ (void)tag; (void)has_rc; (void)rc; }
static uint32_t StfsWinOpenCountDiag(STFS_WIN_OPENS *o, const STFS_WIN_OPEN_KEY *k)
{ (void)o; (void)k; return 0u; }
static void StfsWinJrnAutoCpKick(void *d) { (void)d; }
#include SLICE_INC_FILE

static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { g_fail++; printf("  [FAIL] %s\n", label); } \
} while (0)

/* ★ 2026-11-13：m9 变异需要一个**确定与 f->subject 不同**的 subject。
 * 原变异用 &g_lib[0].subject —— 而 g_lib[0] 恰好就是 (kind=1,a=11,b=0)，与 f->subject 一模一样
 * ⇒ 变异等价于没变异，判据当然抓不到。这条是"变异本身写错了"，不是判据没牙。
 * 声明必须**在 include 之前**：变异体是注入到被 include 的生产代码里的。 */

/* ★ 2026-11-13：把 mock 接进 api 表（B5 之后切片走 d->api->dir_remove_subject）。
 * 不接 = 那个 mock 没人引用 ⇒ -Werror unused-function；接了但传 NULL = 运行期空指针。
 * 为什么适配器是**变参**：表里成员的签名是 `(stfs_handle_t, ...)`（只钉首参，其余不抄真签名，
 * 避免第二份会漂的契约）；真函数是非变参 ⇒ 类型不兼容，所以用 va_arg 取回四个参数。
 * 参数类型必须与下方 stfs_meta_dir_remove_subject 的声明一致。 */
static stfs_status_t slice_api_dir_remove_subject(stfs_handle_t vol, ...)
{
    va_list ap;
    const stfs_subject_t *subject;
    uint32_t recursive;

    /* 真调用点只有三个实参：`dir_remove_subject(d->vol, &f->subject, 0u)`（stfs_win.c:9970）。
     * **不能**照 mock 的完整签名取六个 va_arg —— 取超出实参的变参是未定义行为，
     * 会读出垃圾指针然后在别人机器上偶发崩溃。剩下的两个参数由这里显式补默认值。 */
    va_start(ap, vol);
    subject   = va_arg(ap, const stfs_subject_t *);
    recursive = va_arg(ap, uint32_t);
    va_end(ap);
    return stfs_meta_dir_remove_subject(vol, subject, recursive, 0u, NULL, NULL);
}
/* 用指定初始化器：api 表还有 dir_create/dir_remove/file_open/file_truncate 四个成员，
 * cleanup 一个都不走。位置初始化器会触发 -Wmissing-field-initializers（-Werror）。 */
static const stfs_win_api_mock_t g_slice_api = {
    .dir_remove_subject = slice_api_dir_remove_subject,
    .flush_ex = slice_api_flush_ex,
    .checkpoint = slice_api_checkpoint
};

#define SLICE_DEV_INIT(pp) do { \
    memset((pp), 0, sizeof(*(pp))); \
    (pp)->api = &g_slice_api; \
} while (0)

static void reset_all(MOCK_IRP *irp, MOCK_FILE_OBJECT *fo, STFS_WIN_FCB *f, STFS_WIN_DEV *d)
{
    memset(&g_lib, 0, sizeof(g_lib)); g_lib_n = 0;
    memset(f, 0, sizeof(*f)); f->subject.kind = 1u; f->subject.a = 11u; f->name_len = 1u;
    f->open_token = 0x55ull; f->handle = (stfs_handle_t)123u; f->owns_slot = 1u; f->open_linked = 1u;
    f->pending_delete = 1u;
    SLICE_DEV_INIT(d);   /* ★ 必须重建表：memset 会把 api 抹成 NULL ⇒ 运行期空指针 */
    d->vol = (stfs_handle_t)1u;
    memset(fo, 0, sizeof(*fo)); fo->fcb = f;
    memset(irp, 0, sizeof(*irp)); irp->status = (NTSTATUS)0x1234;
    g_stack.FileObject = fo; g_stack.MajorFunction = 0x12;
    g_lock_depth = 0; g_lock_bad = 0;
    g_should_delete = 1; g_delete_pending = 0;
    g_leave_calls = g_drop_calls = g_fnmark_calls = 0; g_leave_tok = 0u;
    g_cleanup_del_ok_n = 0; g_cleanup_del_fail_n = 0;
    g_cleanup_del_fail_rc = 0; g_cleanup_del_retry_n = 0; g_cleanup_del_retry_rc = 0;
    g_stfs_jrn_autocp = 1u;
    g_flush_calls = 0; g_cp_calls = 0; g_obs_calls = 0;
    g_flush_rc = STFS_OK; g_cp_rc = STFS_OK; g_second_delete_ok = 0; g_obs_ret = 1;
    g_jrn_auto_cp_n = 0; g_jrn_auto_obs_done_n = 0; g_jrn_auto_obs_pend_n = 0;
    g_jrn_auto_rc = 0; g_jr_cp_n = 0;
    d->cg_gen = 0;
    d->opened = TRUE; d->journal.bound = 1u;
    d->journal.jctx_mem = (void *)1; d->journal.scratch = (void *)1;
    d->cg_draining = 0; d->cg_stop = 0; g_vol_can_write = 1;
    g_seq_n = 0; g_seq[0] = 0;
    g_lock_bad_mocks = 0;
    g_cpj_defer_slot_n = 0;
    g_remove_calls = 0; g_remove_rc = STFS_OK;
    memset(&g_remove_subj, 0, sizeof(g_remove_subj));
    memset(&g_remove_affected, 0, sizeof(g_remove_affected));
    g_remove_rec = 99u; g_remove_mark = 99u;
    memset(&g_wrong_subject, 0, sizeof(g_wrong_subject));
    g_wrong_subject.kind = 1u; g_wrong_subject.a = 77u;   /* 与 f->subject(11) 必不相同 */
}

static void case_abc(MOCK_DEVICE_OBJECT *dev, MOCK_IRP *irp, MOCK_FILE_OBJECT *fo,
                     STFS_WIN_FCB *f, STFS_WIN_DEV *d, int scenario)
{
    NTSTATUS st;

    reset_all(irp, fo, f, d);
    if (scenario == 0) {
        /* (a) 原对象已改名成 y，x 已被 replacement 占用 */
        lib_add(1u, 11u, (stfs_handle_t)7u, "y");      /* 原 subject 当前名 */
        lib_add(1u, 22u, (stfs_handle_t)7u, "x");      /* 同名 replacement */
        st = StfsWinCleanup((PDEVICE_OBJECT)dev, (PIRP)irp);
        CHECK(NT_SUCCESS(st), "a 同名 replacement 存在时 CLEANUP 成功");
        CHECK(lib_find(&f->subject) < 0, "a 删的是**原 subject**（它已消失）");
        CHECK(g_lib[1].live != 0, "a 同名 replacement（subject 22）一个字节没动");
        CHECK(g_remove_subj.kind == 1u && g_remove_subj.a == 11u && g_remove_subj.b == 0u,
              "a 库收到的 subject = f->subject 原值");
    } else if (scenario == 1) {
        /* (b) 同目录改名：主体 11 现在叫 y */
        lib_add(1u, 11u, (stfs_handle_t)7u, "y");
        st = StfsWinCleanup((PDEVICE_OBJECT)dev, (PIRP)irp);
        CHECK(NT_SUCCESS(st) && lib_find(&f->subject) < 0, "b 同目录改名后删对（按主体）");
        CHECK(g_remove_subj.a == 11u, "b 库收到原 subject");
    } else {
        /* (c) 跨目录改名：主体 11 现在挂在别的父目录下 */
        lib_add(1u, 11u, (stfs_handle_t)99u, "z");
        lib_add(1u, 22u, (stfs_handle_t)7u, "z");     /* 旧父目录下的同名新对象 */
        st = StfsWinCleanup((PDEVICE_OBJECT)dev, (PIRP)irp);
        CHECK(NT_SUCCESS(st), "c 跨目录改名 CLEANUP 成功");
        CHECK(lib_find(&f->subject) < 0, "c 跨目录改名后仍删原 subject（不作废）");
        CHECK(g_lib[1].live != 0, "c 旧父目录下的同名对象没被误删");
        CHECK(g_remove_subj.a == 11u, "c 库收到原 subject");
    }
    CHECK(g_remove_calls == 1, "每例恰好一次库删除调用");
    CHECK(g_remove_rec == 0u && g_remove_mark == 0u, "recursive/mark_only 传 0");
    CHECK(g_leave_calls == 1 && g_leave_tok == f->open_token, "摘账一次且令牌正确");
    CHECK(g_drop_calls == 1, "槽归还一次");
    CHECK(f->pending_delete == 0u && f->open_linked == 0u, "删除标记/表项状态已清");
    CHECK(g_cleanup_del_ok_n == 1 && g_cleanup_del_fail_n == 0, "Ok 计数 +1（删成一次）");
    CHECK(g_lock_depth == 0 && g_lock_bad == 0, "锁配对");
}


int main(void)
{
    MOCK_DEVICE_OBJECT dev; MOCK_IRP irp; MOCK_FILE_OBJECT fo; STFS_WIN_FCB f; STFS_WIN_DEV d;
    NTSTATUS st;

    memset(&dev, 0, sizeof(dev)); dev.DeviceExtension = &d;
    SLICE_DEV_INIT(&d);
    case_abc(&dev, &irp, &fo, &f, &d, 0);
    case_abc(&dev, &irp, &fo, &f, &d, 1);
    case_abc(&dev, &irp, &fo, &f, &d, 2);

    /* (d) 库回 NOT_FOUND：不删、不报错 */
    reset_all(&irp, &fo, &f, &d); g_remove_rc = STFS_ERR_NOT_FOUND;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st), "d NOT_FOUND ⇒ CLEANUP 仍成功（不报错）");
    CHECK(g_remove_calls == 1 && g_remove_subj.a == 11u, "d 仍按原 subject 调了一次库");
    CHECK(f.pending_delete == 0u, "d 删除标记已清（不留悬挂标记）");
    CHECK(g_leave_calls == 1 && g_drop_calls == 1, "d 账照常摘、槽照常还");
    CHECK(f.owns_slot == 1u && f.handle == (stfs_handle_t)123u, "d 未确认删除 ⇒ 槽所有权不改");
    CHECK(g_cleanup_del_ok_n == 0 && g_cleanup_del_fail_n == 0,
          "d NOT_FOUND 不计入 Ok/Fail（目标本就不在，不是我们删成的，也不是失败）");

    /* (e)(f) 库回其它错误：照实上抛，且**失败不许静默回滚**（表项留作墓碑） */
    reset_all(&irp, &fo, &f, &d); g_remove_rc = STFS_ERR_CORRUPT;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(!NT_SUCCESS(st) && st == (NTSTATUS)STFS_ERR_CORRUPT, "e 库错误照实上抛");
    CHECK(g_leave_calls == 0, "f 失败 ⇒ 不摘表项（墓碑保留；旧实现无条件摘账）");
    CHECK(f.pending_delete == 1u, "f 失败 ⇒ DEL 位保留（下次打开仍拿到 DELETE_PENDING）");
    CHECK(f.open_linked == 0u, "f open_linked 清零（CLOSE 不再替我们摘掉墓碑）");
    CHECK(g_drop_calls == 1, "f 核心槽照还（CLEANUP 的契约不变）");
    CHECK(g_cleanup_del_fail_n == 1 && g_cleanup_del_ok_n == 0, "f FailN 计数 +1");
    CHECK(g_lock_depth == 0 && g_lock_bad == 0, "f 锁配对（失败路径同样不泄漏 lib_lock）");

    /* 未标记删除：一次库删除都不能有 */
    reset_all(&irp, &fo, &f, &d); g_should_delete = 0; g_delete_pending = 1;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st) && g_remove_calls == 0, "未标记删除 ⇒ 不调库删除");
    CHECK(g_leave_calls == 1, "未标记删除也照常摘账");

    /* (g) ★task-253：有在途待压作业（f.job_refs=2）且未试图删除（doit==0）⇒ 槽先不还（留给作业释放） */
    reset_all(&irp, &fo, &f, &d); g_should_delete = 0; g_delete_pending = 0;
    f.job_refs = 2; f.job_dead = 0u;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st) && g_drop_calls == 0 && g_cpj_defer_slot_n == 1,
          "g 有在途作业且未删 ⇒ 不还槽（CjDeferSlotN=1；槽留给最后一个作业释放）");
    CHECK(f.owns_slot == 1u && f.handle == (stfs_handle_t)123u && f.job_refs == 2,
          "g 槽所有权与句柄保留（句柄值不致被槽复用）");
    /* (h) 有在途作业但本次真的删除（doit!=0）⇒ 照旧立刻还槽（job_dead 由生产 DropSlots 置位，作业届时跳过） */
    reset_all(&irp, &fo, &f, &d); g_should_delete = 1; g_delete_pending = 0;
    lib_add(1u, 11u, (stfs_handle_t)7u, "y");
    f.job_refs = 2;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st) && g_drop_calls == 1 && g_cpj_defer_slot_n == 0,
          "h 有在途作业且删除路径 ⇒ 照旧立刻还槽（不延后）");

    /* H-43(i)：JOURNAL_FULL → 回收成功 → 重试删除一次成功（正常成功路径，不留墓碑） */
    reset_all(&irp, &fo, &f, &d);
    g_remove_rc = STFS_ERR_JOURNAL_FULL; g_second_delete_ok = 1;
    g_flush_rc = STFS_OK; g_cp_rc = STFS_OK;
    lib_add(1u, 11u, (stfs_handle_t)7u, "y");
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st), "i JOURNAL_FULL ⇒ 回收+重试后 CLEANUP 成功");
    CHECK(g_remove_calls == 2 && g_flush_calls == 1 && g_cp_calls == 1 && g_obs_calls == 1,
          "i 真实 ReclaimJournal（flush 1+checkpoint 1）+ Observe 1 + 重试删除 1（共 2 次库删）");
    CHECK(g_jr_cp_n == 1 && g_jrn_auto_cp_n == 1 && g_jrn_auto_obs_done_n == 1 &&
          g_jrn_auto_obs_pend_n == 0 && g_jrn_auto_rc == 0,
          "i 成功回收：JrCpN+1、JrnAutoCpN/ObsDoneN 同步、Rc=0");
    CHECK(lib_find(&f.subject) < 0, "i 重试后对象确实被删");
    CHECK(g_cleanup_del_ok_n == 1 && g_cleanup_del_fail_n == 0,
          "i 重试成功走正常成功计数（Ok+1 / Fail 不变）");
    CHECK(g_cleanup_del_retry_n == 1 && g_cleanup_del_retry_rc == 0,
          "i RetryN=1 / RetryRc=0（救援成功）");
    CHECK(strcmp(g_seq, "DFCOD") == 0 && g_lock_bad_mocks == 0,
          "i 顺序=失败删→flush→checkpoint→Observe→重试删（均持 lib_lock）");
    CHECK(g_leave_calls == 1 && g_drop_calls == 1 && f.pending_delete == 0u && f.open_linked == 0u,
          "i 重试成功：照常摘账/还槽，不留 DEL 墓碑");

    /* H-43(j)：回收成功但重试仍回 -90 → 走墓碑分支，RetryN/RetryRc 可见 */
    reset_all(&irp, &fo, &f, &d);
    g_remove_rc = STFS_ERR_JOURNAL_FULL; g_flush_rc = STFS_OK; g_cp_rc = STFS_OK;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(!NT_SUCCESS(st), "j 重试仍 -90 ⇒ CLEANUP 仍失败");
    CHECK(g_remove_calls == 2 && g_flush_calls == 1 && g_cp_calls == 1 && g_obs_calls == 1,
          "j 回收一次 + 重试一次（不循环重试）");
    CHECK(g_jr_cp_n == 1 && g_jrn_auto_cp_n == 1 && g_jrn_auto_obs_done_n == 1,
          "j 回收成功已计 JrCpN/JrnAutoCpN（重试删除失败不回滚回收账）");
    CHECK(g_cleanup_del_retry_n == 1 && g_cleanup_del_retry_rc == (LONG)STFS_ERR_JOURNAL_FULL,
          "j RetryN=1 / RetryRc=-90");
    CHECK(g_cleanup_del_fail_n == 1 && g_cleanup_del_fail_rc == (LONG)STFS_ERR_JOURNAL_FULL,
          "j FailN=1 / FailRc=-90");
    CHECK(g_leave_calls == 0 && f.pending_delete == 1u && f.open_linked == 0u,
          "j 仍失败 ⇒ 保留墓碑（不摘账/DEL 位保留/open_linked=0）");

    /* H-43(k)：回收自身失败 ⇒ 不重试；RetryRc 记回收失败码，原 -90 走墓碑 */
    reset_all(&irp, &fo, &f, &d);
    g_remove_rc = STFS_ERR_JOURNAL_FULL; g_flush_rc = STFS_OK; g_cp_rc = STFS_ERR_CORRUPT;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(!NT_SUCCESS(st), "k 回收失败 ⇒ CLEANUP 失败");
    CHECK(g_remove_calls == 1 && g_flush_calls == 1 && g_cp_calls == 1 && g_obs_calls == 1,
          "k 只回收、不重试删除");
    CHECK(g_jr_cp_n == 0 && g_jrn_auto_cp_n == 0 && g_jrn_auto_obs_done_n == 1 &&
          g_jrn_auto_rc == (LONG)STFS_ERR_CORRUPT,
          "k checkpoint 失败：JrCpN 不增（H-43 P2）、JrnAutoCpN 不增、Rc=CORRUPT");
    CHECK(g_cleanup_del_retry_n == 1 && g_cleanup_del_retry_rc == (LONG)STFS_ERR_CORRUPT,
          "k RetryN=1（进入救援路径即计；回收失败不重试删）/ RetryRc=回收失败码");
    CHECK(strcmp(g_seq, "DFCO") == 0 && g_lock_bad_mocks == 0,
          "k 顺序=失败删→flush→checkpoint(fail)→Observe（无第二次删除；持锁）");
    CHECK(g_cleanup_del_fail_n == 1 && g_cleanup_del_fail_rc == (LONG)STFS_ERR_JOURNAL_FULL,
          "k FailN=1 / FailRc=原 -90");
    CHECK(g_leave_calls == 0 && f.pending_delete == 1u && f.open_linked == 0u,
          "k 回收失败也走墓碑分支");

    /* H-43(l)：JrnAutoCp=0 ⇒ 不救援、不重试（逐字旧行为） */
    reset_all(&irp, &fo, &f, &d);
    g_stfs_jrn_autocp = 0u; g_remove_rc = STFS_ERR_JOURNAL_FULL;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(!NT_SUCCESS(st) && g_remove_calls == 1 && g_flush_calls == 0 && g_cp_calls == 0 &&
          g_obs_calls == 0, "l JrnAutoCp=0 ⇒ 不回收不重试（旧行为）");
    CHECK(g_cleanup_del_retry_n == 0 && g_cleanup_del_fail_n == 1,
          "l RetryN=0 / FailN=1");

    /* H-43 P2（lib-fix2 复审）：救援判定与 worker 同款守卫 —— 任一不满足都不得调
     *   ReclaimJournal/GroupObserve、不计 RetryN、保持原 -90 走墓碑分支。 */
#define H43_GUARD_CASE(lbl, setup) do { \
        reset_all(&irp, &fo, &f, &d); \
        g_remove_rc = STFS_ERR_JOURNAL_FULL; \
        setup; \
        st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp); \
        CHECK(!NT_SUCCESS(st) && g_remove_calls == 1 && g_flush_calls == 0 && \
              g_cp_calls == 0 && g_obs_calls == 0, \
              lbl "：守卫不满足 ⇒ 不回收不 Observe 不重试（仅原删除 1 次）"); \
        CHECK(g_cleanup_del_retry_n == 0 && g_cleanup_del_fail_n == 1 && \
              f.pending_delete == 1u && g_leave_calls == 0 && f.open_linked == 0u, \
              lbl "：RetryN=0 / FailN=1 / 留墓碑"); \
    } while (0)
    H43_GUARD_CASE("m cg_draining=1", d.cg_draining = 1);
    H43_GUARD_CASE("n cg_stop=1", d.cg_stop = 1);
    H43_GUARD_CASE("o opened=0", d.opened = FALSE);
    H43_GUARD_CASE("p journal.bound=0", d.journal.bound = 0u);
    H43_GUARD_CASE("q VolCanWrite=0", g_vol_can_write = 0);
    H43_GUARD_CASE("r jctx_mem=NULL", d.journal.jctx_mem = NULL);
    H43_GUARD_CASE("s scratch=NULL", d.journal.scratch = NULL);
#undef H43_GUARD_CASE

    /* H-43(t)：flush_ex 失败 ⇒ 不调 checkpoint、JrCpN 不增；仍 Observe，原 -90 留墓碑 */
    reset_all(&irp, &fo, &f, &d);
    g_remove_rc = STFS_ERR_JOURNAL_FULL; g_flush_rc = STFS_ERR_TIMEOUT; g_cp_rc = STFS_OK;
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(!NT_SUCCESS(st) && g_remove_calls == 1 && g_flush_calls == 1 && g_cp_calls == 0 &&
          g_obs_calls == 1, "t flush 失败 ⇒ 不调 checkpoint、不重试删（Observe 仍执行）");
    CHECK(strcmp(g_seq, "DFO") == 0 && g_lock_bad_mocks == 0,
          "t 顺序=失败删→flush(fail)→Observe（持锁）");
    CHECK(g_jr_cp_n == 0 && g_jrn_auto_cp_n == 0 && g_jrn_auto_obs_done_n == 1 &&
          g_jrn_auto_rc == (LONG)STFS_ERR_TIMEOUT && g_cleanup_del_retry_n == 1 &&
          g_cleanup_del_retry_rc == (LONG)STFS_ERR_TIMEOUT,
          "t RetryN=1/RetryRc=flush 失败码；JrCpN/JrnAutoCpN 不增；JrnAutoRc=TIMEOUT");
    CHECK(g_cleanup_del_fail_n == 1 && g_cleanup_del_fail_rc == (LONG)STFS_ERR_JOURNAL_FULL &&
          f.pending_delete == 1u && g_leave_calls == 0 && f.open_linked == 0u,
          "t FailN=1/FailRc=-90 留墓碑");

    /* H-43(u)：组对齐回 0（pending 仍在/组保持活跃）⇒ ObsPendN 计数，删除仍按回收结果重试 */
    reset_all(&irp, &fo, &f, &d);
    g_remove_rc = STFS_ERR_JOURNAL_FULL; g_second_delete_ok = 1; g_obs_ret = 0;
    lib_add(1u, 11u, (stfs_handle_t)7u, "y");
    st = StfsWinCleanup((PDEVICE_OBJECT)&dev, (PIRP)&irp);
    CHECK(NT_SUCCESS(st) && g_remove_calls == 2 && g_obs_calls == 1,
          "u Observe 回 0 不影响回收成功的重试删除（仍删成）");
    CHECK(g_jrn_auto_cp_n == 1 && g_jrn_auto_obs_done_n == 0 &&
          g_jrn_auto_obs_pend_n == 1 && g_jrn_auto_rc == 0 && g_jr_cp_n == 1,
          "u JrnAutoCpN+1 / ObsPendN+1 / Rc=0 / JrCpN+1");

    /* H-43(v)：ReclaimJournal 自身守卫（opened=0 / vol 无效）⇒ INVALID_HANDLE，不 I/O */
    reset_all(&irp, &fo, &f, &d);
    d.opened = FALSE;
    {
        stfs_status_t cj = StfsWinReclaimJournal(&d);
        CHECK(cj == STFS_ERR_INVALID_HANDLE && g_flush_calls == 0 && g_cp_calls == 0 &&
              g_jr_cp_n == 0, "v ReclaimJournal opened=0 ⇒ INVALID_HANDLE，零 flush/checkpoint");
    }
    reset_all(&irp, &fo, &f, &d);
    d.vol = STFS_HANDLE_INVALID;
    {
        stfs_status_t cj = StfsWinReclaimJournal(&d);
        CHECK(cj == STFS_ERR_INVALID_HANDLE && g_flush_calls == 0 && g_cp_calls == 0 &&
              g_jr_cp_n == 0, "v ReclaimJournal vol 无效 ⇒ INVALID_HANDLE，零 I/O");
    }

    /* H-43(w)：ReclaimJournal 直接调用：checkpoint 失败 JrCpN 不增；成功才 +1 */
    reset_all(&irp, &fo, &f, &d);
    g_cp_rc = STFS_ERR_TIMEOUT;
    {
        stfs_status_t cj = StfsWinReclaimJournal(&d);
        CHECK(cj == STFS_ERR_TIMEOUT && g_flush_calls == 1 && g_cp_calls == 1 && g_jr_cp_n == 0,
              "w checkpoint 失败 ⇒ 返回失败、JrCpN 不增（H-43 P2）");
    }
    reset_all(&irp, &fo, &f, &d);
    g_cp_rc = STFS_OK;
    {
        stfs_status_t cj = StfsWinReclaimJournal(&d);
        CHECK(cj == STFS_OK && g_flush_calls == 1 && g_cp_calls == 1 && g_jr_cp_n == 1,
              "w checkpoint 成功 ⇒ OK、JrCpN +1");
    }

    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
