/* slice_create_test.c —— create-core 切片的 mock 回归（跑生产代码原文）。
 *
 * 依赖：gen_slice.py 先把 stfs_win.c 里 @slice:begin/end create-core 之间的**原文**抽到
 *       <build>/slice_generated.inc；本文件提供同名 mock 与类型 shim，然后 #include 它。
 *
 * 覆盖（D1-D8，见 run_slice_test.py 的判据表）：
 *   D1 六种处置 × 存在/不存在：状态码 + Information + 是否截断 + 是否真建
 *   D2 非法处置 ⇒ plan.valid==0（上层据此 INVALID_PARAMETER）
 *   D3 FILE_DIRECTORY_FILE / FILE_NON_DIRECTORY_FILE 互斥
 *   D4 根路径处置表（6×2）
 *   D5 建目录 / 已存在目录打开
 *   D6 重复 CREATE（同一 FileObject）判定
 *   D7 slot 平衡：create+close 2000 次 ⇒ live 归零且每次只 open 一次（双 open 会立刻红）
 *   D8 失败注入：截断失败 ⇒ 槽必须回滚（live 归零）
 *   D9 提交后不得假失败：subject 用核心回填的 attrs.subject，不再按名重查（含目录）
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---------------- 基础类型 shim（只覆盖切片用到的字段） ---------------- */
typedef int32_t  stfs_status_t;
typedef uintptr_t stfs_handle_t;
typedef uint32_t stfs_file_id_t;
typedef uint32_t stfs_folder_id_t;
/* b261: slice references the O2 dispatch helper; stub for create-core */
#define STFS_OP_FILE_TRUNCATE 0x0203u
typedef struct { uint32_t struct_size; stfs_handle_t handle; uint64_t size; void *affected; void *affected_count; } stfs_ea_o2_truncate_args_t;
static int g_trunc_calls;
static int g_trunc_seq;
static int g_seq;
static int g_fail_truncate;
static stfs_status_t StfsWinEaCall(uint32_t opcode, const void *side) { (void)opcode; (void)side; g_trunc_calls++; g_trunc_seq = ++g_seq; if (g_fail_truncate) { return (stfs_status_t)-6; } return 0; }
typedef struct stfs_subject { uint32_t kind; uint32_t a; uint32_t b; } stfs_subject_t;
typedef struct stfs_file_attrs {
    uint32_t struct_size; uint32_t class_;
    stfs_subject_t subject; stfs_folder_id_t folder_id;
    stfs_file_id_t file_id;
    uint64_t size_bytes;
    int64_t modified_ns; uint32_t ntfs_attrs;
    int64_t created_ns; int64_t accessed_ns;   /* 2026-12-20：目录时间戳修 */
} stfs_file_attrs_t;
typedef struct stfs_file_open_options {
    uint32_t struct_size; uint32_t reserved0;
    const char *path; stfs_handle_t dir; const char *component;
    stfs_file_id_t file_id; uint64_t access; uint64_t share; uint64_t flags;
    uint32_t create_special_bits;   /* v1.33.0 ②：CREATE 特殊位（create-core 切片用） */
} stfs_file_open_options_t;
typedef struct stfs_meta_handle_slot { int kind; int in_use; char name[64]; } stfs_meta_handle_slot_t;

typedef struct STFS_WIN_ENTRY {
    stfs_handle_t parent; stfs_subject_t subject;
    stfs_file_id_t file_id; stfs_folder_id_t folder_id;
    uint64_t size_bytes; int64_t modified_ns; uint32_t ntfs_attrs; uint32_t is_dir;

    int64_t created_ns; int64_t accessed_ns;
} STFS_WIN_ENTRY;

typedef struct MOCK_RESOURCE { int depth; } ERESOURCE;
typedef struct STFS_WIN_OPENS { int used; } STFS_WIN_OPENS;
typedef struct STFS_WIN_JOURNAL_MOCK { uint32_t bound; } STFS_WIN_JOURNAL_MOCK;
/* ★ 2026-11-13（Lead 复核）：B5 之后真 STFS_WIN_DEV 多了 api / ktbl（以及 slots）。
 * 这里原来是**手写镜像**，结构体一改就漂 —— 今天这次（slice 红）就是它把 B5 的回归藏了一天。
 * 现在由 `gen_slice.py` 的 check_mock() 在**每次生成时**比对"切片实际用到的成员 vs mock 成员"，
 * 缺一个就红（见 windows-driver/README.md「切片 mock 必须与真结构体同源」）。
 * 空参数表 `()` = C 的"参数未指定"，调用点因此不必抄真签名（mock 只负责让切片编得过）。 */
typedef struct stfs_kernel_slot_mock { uint32_t opaque0; uint32_t opaque1; } stfs_kernel_slot_t;
/* F+（v1.34）新建 SD 分配选项（mock 镜像只供 create-core 编译；attr_sd_assign 为 NULL 跳过）。 */
typedef struct stfs_sd_assign_options {
    uint32_t struct_size; uint32_t is_dir;
    const uint8_t *explicit_sd; uint32_t explicit_sd_bytes;
    const uint8_t *owner_sid; uint32_t owner_sid_bytes;
    const uint8_t *group_sid; uint32_t group_sid_bytes;
    stfs_handle_t parent;
} stfs_sd_assign_options_t;
/* 首参给真类型、其余用 `...`：既让调用点编得过（C11 下 `()` 会撞
 * -Werror,-Wdeprecated-non-prototype），又不必把真签名抄一遍（抄了就是第二份会漂的契约）。 */
typedef struct stfs_win_api_mock {
    stfs_status_t (*dir_create)(stfs_handle_t, const char *, uint32_t, uint32_t,
                                stfs_handle_t *, stfs_file_attrs_t *);
    stfs_status_t (*dir_remove)(stfs_handle_t, const char *, uint32_t, uint32_t,
                                stfs_subject_t *, uint32_t *);
    stfs_status_t (*file_open)(stfs_handle_t, const stfs_file_open_options_t *,
                               stfs_handle_t *, stfs_file_attrs_t *, uint32_t *);
    stfs_status_t (*file_truncate)(stfs_handle_t, uint64_t, stfs_subject_t *, uint32_t *);
    stfs_status_t (*dir_create_ex)(stfs_handle_t, const char *, uint32_t, uint32_t, uint32_t,
                                   stfs_handle_t *, stfs_file_attrs_t *);
    stfs_status_t (*attr_sd_assign)(stfs_handle_t, const stfs_sd_assign_options_t *);
} stfs_win_api_mock_t;
typedef struct stfs_win_ktbl_mock {
    stfs_kernel_slot_t *(*slot_of)(stfs_handle_t, stfs_handle_t);
    void (*slot_free)(stfs_kernel_slot_t *);
} stfs_win_ktbl_mock_t;
typedef struct STFS_WIN_DEV {
    stfs_handle_t vol;
    ERESOURCE lib_lock;
    STFS_WIN_JOURNAL_MOCK journal;
    STFS_WIN_OPENS opens;
    const stfs_win_api_mock_t *api;
    stfs_win_ktbl_mock_t ktbl;
    volatile long file_objects;
} STFS_WIN_DEV;

typedef long LONG; typedef int32_t NTSTATUS; typedef uint32_t ULONG;
#define TRUE 1
#define FALSE 0
#define NO_ERROR 0

/* NTSTATUS 值 */
#define STATUS_SUCCESS                   ((NTSTATUS)0x00000000)
#define STATUS_INVALID_PARAMETER         ((NTSTATUS)0xC000000DL)
#define STATUS_OBJECT_NAME_COLLISION     ((NTSTATUS)0xC0000035L)
#define STATUS_OBJECT_NAME_NOT_FOUND     ((NTSTATUS)0xC0000034L)
#define STATUS_FILE_IS_A_DIRECTORY       ((NTSTATUS)0xC0000103L)
#define STATUS_NOT_A_DIRECTORY           ((NTSTATUS)0xC0000102L)
#define STATUS_ACCESS_DENIED             ((NTSTATUS)0xC0000022L)
#define NT_SUCCESS(st) (((NTSTATUS)(st)) >= 0)

/* CreateDisposition（高 8 位） */
#define FILE_SUPERSEDE     0u
#define FILE_OPEN          1u
#define FILE_CREATE        2u
#define FILE_OPEN_IF       3u
#define FILE_OVERWRITE     4u
#define FILE_OVERWRITE_IF  5u
/* IoStatus.Information */
#define FILE_SUPERSEDED    0u
#define FILE_OPENED        1u
#define FILE_CREATED       2u
#define FILE_OVERWRITTEN   3u
/* CreateOptions 位 */
#define FILE_DIRECTORY_FILE     0x00000001u
#define FILE_NON_DIRECTORY_FILE 0x00000040u

/* 库常量 */
#define STFS_OK                    0
#define STFS_ERR_NOT_FOUND        (-3)
#define STFS_ERR_ALREADY_EXISTS   (-9)
#define STFS_ERR_NAME_CONFLICT    (-45)
#define STFS_ERR_IS_DIR           (-11)
#define STFS_ERR_NO_SPACE         (-70)
#define STFS_ERR_CORRUPT          (-6)
#define STFS_ERR_INVALID_ARG      (-20)
#define STFS_ACCESS_READ          1ull
#define STFS_ACCESS_WRITE         2ull
#define STFS_SHARE_ALL            0x7ull
#define STFS_FILE_FLAG_NONE       0ull
#define STFS_FILE_FLAG_CREATE     (1ull << 0)
#define STFS_FILE_FLAG_EXCLUSIVE  (1ull << 1)
#define STFS_PROGRAM_FOLDER_INHERIT 0u
#define STFS_META_SLOT_DIR        2
#define STFS_HANDLE_INVALID       ((stfs_handle_t)0)

#define RtlZeroMemory(p, n) memset((p), 0, (n))

/* ---------------- 锁 mock：记录嵌套深度，检查每对都配对 ---------------- */
static int g_lock_depth, g_lock_max, g_lock_bad;
static void ExAcquireResourceExclusiveLite(ERESOURCE *r, int wait)
{
    (void)wait; (void)r;
    g_lock_depth++; if (g_lock_depth > g_lock_max) { g_lock_max = g_lock_depth; }
}
static void ExReleaseResourceLite(ERESOURCE *r)
{
    (void)r;
    g_lock_depth--;
    if (g_lock_depth < 0) { g_lock_bad++; }
}

/* ---------------- mock 卷模型 ---------------- */
#define MOCK_MAX_FILES 4
typedef struct MOCK_FILE { char name[64]; int exists; int is_dir; uint64_t size; } MOCK_FILE;
static MOCK_FILE g_files[MOCK_MAX_FILES];

static int g_slot_allocs, g_slot_frees, g_live_slots, g_peak_live;
static int g_open_calls, g_create_calls, g_dir_create_calls, g_trunc_calls, g_lookup_calls;
static int g_fail_relookup_at, g_fail_truncate;
static int g_seq, g_enter_seq, g_trunc_seq, g_open_seq, g_create_seq;   /* task-26：操作顺序 */
static int g_lookup_fail_all;      /* 1 = 目录枚举预算耗尽：按名查找永远查不到 */
static int g_attrs_no_subject;     /* 1 = 核心没回填 attrs.subject（走查名字的兜底） */
static stfs_meta_handle_slot_t g_slots[8192];
static int g_slot_next;

static stfs_meta_handle_slot_t *mock_slot_alloc(const char *name, int kind)
{
    stfs_meta_handle_slot_t *s = &g_slots[g_slot_next++ % 8192];
    memset(s, 0, sizeof(*s)); s->kind = kind; s->in_use = 1;
    if (name != NULL) { snprintf(s->name, sizeof(s->name), "%s", name); }
    g_slot_allocs++; g_live_slots++;
    if (g_live_slots > g_peak_live) { g_peak_live = g_live_slots; }
    return s;
}
static stfs_meta_handle_slot_t *stfs_meta_slot_of(stfs_handle_t h, stfs_handle_t vol)
{
    (void)vol;
    return (h == (stfs_handle_t)0u) ? NULL : (stfs_meta_handle_slot_t *)h;
}
static void stfs_meta_slot_free(stfs_meta_handle_slot_t *s)
{
    if (s == NULL) { return; }
    if (s->in_use == 0) { printf("  !! 重复释放同一个槽\n"); g_lock_bad++; }
    s->in_use = 0; g_slot_frees++; g_live_slots--;
}
static stfs_handle_t StfsWinDirOpen(STFS_WIN_DEV *d, const stfs_subject_t *subj)
{
    (void)d; (void)subj;
    return (stfs_handle_t)(uintptr_t)mock_slot_alloc("<dir>", STFS_META_SLOT_DIR);
}

static MOCK_FILE *mock_find(const char *name)
{
    int i;
    for (i = 0; i < MOCK_MAX_FILES; i++) {
        if (g_files[i].exists != 0 && strcmp(g_files[i].name, name) == 0) { return &g_files[i]; }
    }
    return NULL;
}
static void mock_reset(void)
{
    memset(g_files, 0, sizeof(g_files));
}
static int mock_add(const char *name, int is_dir, uint64_t size)
{
    int i;
    for (i = 0; i < MOCK_MAX_FILES; i++) {
        if (g_files[i].exists == 0) {
            snprintf(g_files[i].name, sizeof(g_files[i].name), "%s", name);
            g_files[i].exists = 1; g_files[i].is_dir = is_dir; g_files[i].size = size;
            return 1;
        }
    }
    return 0;
}

/* LookupRaw：mock 版本（切片把它当外部依赖） */
static stfs_status_t StfsWinLookupRaw(STFS_WIN_DEV *d, stfs_handle_t parent, const char *name,
                                      STFS_WIN_ENTRY *out)
{
    MOCK_FILE *f;
    (void)d; (void)parent;
    g_lookup_calls++;
    if (g_lookup_fail_all != 0) { return STFS_ERR_NOT_FOUND; }
    if (g_fail_relookup_at != 0 && g_lookup_calls == g_fail_relookup_at) { return STFS_ERR_CORRUPT; }
    f = mock_find(name);
    if (f == NULL) { return STFS_ERR_NOT_FOUND; }
    memset(out, 0, sizeof(*out));
    out->subject.kind = 1u; out->subject.a = 7u;
    out->is_dir = (uint32_t)f->is_dir;
    out->size_bytes = f->size;
    return STFS_OK;
}

/* 库调用 mock */
static stfs_status_t stfs_meta_file_open(stfs_handle_t vol, const stfs_file_open_options_t *o,
                                        stfs_handle_t *out_h, stfs_file_attrs_t *out_at,
                                        uint32_t *out_created)
{
    MOCK_FILE *f;
    int want_create = ((o->flags & STFS_FILE_FLAG_CREATE) != 0u);
    int want_excl   = ((o->flags & STFS_FILE_FLAG_EXCLUSIVE) != 0u);
    (void)vol;
    g_open_calls++; g_open_seq = ++g_seq;
    f = mock_find(o->component);
    if (f != NULL) {
        if (want_create != 0 && want_excl != 0) { return STFS_ERR_ALREADY_EXISTS; }
        if (out_created != NULL) { *out_created = 0u; }
    } else {
        if (want_create == 0) { return STFS_ERR_NOT_FOUND; }
        if (mock_add(o->component, 0, 0u) == 0) { return STFS_ERR_NO_SPACE; }
        g_create_calls++; g_create_seq = ++g_seq;
        f = mock_find(o->component);
        if (out_created != NULL) { *out_created = 1u; }
    }
    if (out_at != NULL) {
        memset(out_at, 0, sizeof(*out_at));
        out_at->struct_size = (uint32_t)sizeof(*out_at);
        out_at->class_ = 0u;
        out_at->subject.kind = g_attrs_no_subject != 0 ? 0u : 1u;
        out_at->subject.a = 7u;
        out_at->file_id = 7u;
        out_at->size_bytes = f->size;
    }
    *out_h = (stfs_handle_t)(uintptr_t)mock_slot_alloc(o->component, 1);
    return STFS_OK;
}
static stfs_status_t stfs_meta_dir_create(stfs_handle_t vol, stfs_handle_t parent, const char *name,
                                          uint32_t pf_set, uint32_t pf, stfs_handle_t *out_h,
                                          stfs_file_attrs_t *out_at)
{
    (void)vol; (void)parent; (void)pf_set; (void)pf;
    g_dir_create_calls++; g_create_seq = ++g_seq;
    if (mock_find(name) != NULL) { return STFS_ERR_NAME_CONFLICT; }
    if (mock_add(name, 1, 0u) == 0) { return STFS_ERR_NO_SPACE; }
    if (out_at != NULL) {
        memset(out_at, 0, sizeof(*out_at));
        out_at->struct_size = (uint32_t)sizeof(*out_at);
        out_at->class_ = 1u;
        out_at->subject.kind = g_attrs_no_subject != 0 ? 0u : 1u;
        out_at->subject.a = 7u;
    }
    *out_h = (stfs_handle_t)(uintptr_t)mock_slot_alloc(name, STFS_META_SLOT_DIR);
    return STFS_OK;
}
static stfs_status_t stfs_meta_file_truncate(stfs_handle_t vol, stfs_handle_t h, uint64_t size,
                                             stfs_subject_t *aff, uint32_t *aff_n)
{
    stfs_meta_handle_slot_t *s = stfs_meta_slot_of(h, vol);
    MOCK_FILE *f;
    (void)aff; (void)aff_n;
    g_trunc_calls++; g_trunc_seq = ++g_seq;
    if (g_fail_truncate != 0) { return STFS_ERR_CORRUPT; }
    if (s == NULL) { return STFS_ERR_INVALID_ARG; }
    f = mock_find(s->name);
    if (f == NULL) { return STFS_ERR_NOT_FOUND; }
    f->size = size;
    return STFS_OK;
}

/* ---------------- 生产代码原文（机械抽取；文件名可由 -DSLICE_INC_FILE 覆盖，供变异自证） ----- */
#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_generated.inc"
#endif

/* ---------------- 打开表 mock（task-26：CREATE 准入先于 mutation） ----------------
 * 生产 create-core 现在在 lib_lock 作用域内调用 HasRoom/Enter/Leave/KeyOf。
 * 这里给出可控返回（g_enter_rc）与**调用顺序记账**（g_enter_seq/g_trunc_seq），
 * 用来证明「拒绝覆盖时一次截断都没有」「Enter 早于截断」——不是永远成功的假绿。 */
typedef struct STFS_WIN_OPEN_KEY { uint32_t kind, a, b; } STFS_WIN_OPEN_KEY;
typedef struct STFS_WIN_OPEN_REQ {
    uint32_t acc_read, acc_write, acc_delete, sh_read, sh_write, sh_delete;
    uint32_t create_special;       /* v1.33.0 ② */
    const uint8_t *explicit_sd;    /* F+ v1.34 */
    uint32_t explicit_sd_bytes;
    const uint8_t *owner_sid;      /* 2026-12-21 owner/group 补全 */
    uint32_t owner_sid_bytes;
    const uint8_t *group_sid;
    uint32_t group_sid_bytes;
} STFS_WIN_OPEN_REQ;
typedef uint32_t ACCESS_MASK;

#define STATUS_SHARING_VIOLATION   ((NTSTATUS)0xC0000043L)
#define STATUS_DELETE_PENDING      ((NTSTATUS)0xC0000056L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)

static uint64_t g_tok;
static STFS_WIN_OPEN_REQ g_areq;          /* 默认准入请求（读+写、全共享、非 delete-on-close） */
static int g_enter_rc, g_enter_calls, g_leave_calls, g_hasroom_rc = 1;
static uint64_t g_enter_token, g_last_leave_tok;

static void StfsWinOpenKeyOf(const stfs_subject_t *s, STFS_WIN_OPEN_KEY *k)
{ k->kind = s->kind; k->a = s->a; k->b = s->b; }
static int StfsWinOpenHasRoom(STFS_WIN_OPENS *o) { (void)o; return g_hasroom_rc; }
static NTSTATUS StfsWinOpenEnter(STFS_WIN_OPENS *o, const STFS_WIN_OPEN_KEY *k,
                                 const STFS_WIN_OPEN_REQ *r, stfs_handle_t parent,
                                 uint64_t *out_tok)
{
    (void)o; (void)k; (void)parent;
    g_enter_calls++; g_enter_seq = ++g_seq;
    if (g_enter_rc != 0) { return (NTSTATUS)g_enter_rc; }
    if (out_tok != NULL) { *out_tok = ++g_enter_token; }
    if (r == NULL) { return (NTSTATUS)STATUS_INVALID_PARAMETER; }
    return STATUS_SUCCESS;
}
static uint32_t StfsWinOpenLeave(STFS_WIN_OPENS *o, uint64_t tok)
{ (void)o; g_leave_calls++; g_last_leave_tok = tok; return 0u; }
/* 生产 create-core 在准入失败回滚时会删掉自己刚建的对象、并写诊断点。 */
#define StfsWinDiag(nm, val) ((void)(nm), (void)(val))
/* 生产 create-core 经 StfsWinVolMark(stfs_win.c:11335) 写 StfsWinDiagFlush(stfs_win.c:953)。
 * 用**函数桩**不用宏：宏会吞掉参数个数/类型错误，少一层守护。
 * 类型用标准 wchar_t：shim 里没有 WCHAR typedef，而 wchar_t 在任何目标上都与 L"..." 同型。 */
static void StfsWinDiagFlush(const wchar_t *name, ULONG value) { (void)name; (void)value; }
/* 切片会带上 StfsWinMntNowMs / StfsWinVolMark 两个生产辅助函数，它们用 WDK 类型与时刻 API。
 * 这里补最小集（只服务于能编过，不模拟任何行为）。 */
typedef void VOID;
typedef unsigned char BOOLEAN;
/* create-core 失败路径只写 FileLog（仅诊断开关开时落盘）。 */
static void StfsWinFileLog(const char *tag, BOOLEAN has_rc, long rc)
{ (void)tag; (void)has_rc; (void)rc; }
typedef unsigned long long ULONGLONG;
typedef union _LARGE_INTEGER { long long QuadPart; } LARGE_INTEGER;
static void KeQuerySystemTimePrecise(LARGE_INTEGER *li) { if (li != NULL) { li->QuadPart = 0ll; } }
/* ★task-87（S1b）：生产库调用入口统一走 StfsWinLibCallEnter（取 lib_lock + 清 qio.dedup）。
 * mock 没有 qio 去重表；这里只保留取锁语义（等价于直接 ExAcquireResourceExclusiveLite）⇒
 * 判据里的 g_lock_depth 配对断言仍看得到这一把锁。 */
static BOOLEAN StfsWinLibCallEnter(STFS_WIN_DEV *d, BOOLEAN wait)
{
    ExAcquireResourceExclusiveLite(&d->lib_lock, (int)wait);
    return TRUE;
}
static stfs_status_t stfs_meta_dir_remove(stfs_handle_t vol, stfs_handle_t parent,
                                          const char *name, uint32_t rec, uint32_t mark,
                                          stfs_subject_t *aff, uint32_t *cnt)
{
    MOCK_FILE *f;
    (void)vol; (void)parent; (void)rec; (void)mark; (void)aff;
    if (cnt != NULL) { *cnt = 0u; }
    f = mock_find(name);
    if (f == NULL) { return STFS_ERR_NOT_FOUND; }
    f->exists = 0;
    if (cnt != NULL) { *cnt = 1u; }
    return STFS_OK;
}
/* 生产代码把 NTSTATUS 翻成 stfs_status_t；mock 用可区分的值，避免"恰好等于某个库码"的偶然绿。 */
#define STFS_ERR_SHARE_MOCK (-101)
#define STFS_ERR_ROOM_MOCK  (-102)
static stfs_status_t StfsWinStatus(NTSTATUS st)
{
    if (NT_SUCCESS(st)) { return STFS_OK; }
    if (st == (NTSTATUS)STATUS_SHARING_VIOLATION) { return STFS_ERR_SHARE_MOCK; }
    if (st == (NTSTATUS)STATUS_INSUFFICIENT_RESOURCES) { return STFS_ERR_ROOM_MOCK; }
    return STFS_ERR_NO_SPACE;
}
#include SLICE_INC_FILE

/* ---------------- 判据框架 ---------------- */
static int g_fail, g_checks;
#define CHECK(cond, label) do { \
    g_checks++; \
    if (cond) { printf("  [OK]   %s\n", label); } \
    else { printf("  [FAIL] %s\n", (label)); g_fail++; } \
} while (0)

static void reset_metrics(void)
{
    g_slot_allocs = g_slot_frees = g_live_slots = g_peak_live = 0;
    g_open_calls = g_create_calls = g_dir_create_calls = g_trunc_calls = g_lookup_calls = 0;
    g_fail_relookup_at = 0; g_fail_truncate = 0;
    g_lookup_fail_all = 0; g_attrs_no_subject = 0;
    g_enter_rc = 0; g_enter_calls = g_leave_calls = 0; g_hasroom_rc = 1;
    g_enter_token = g_last_leave_tok = 0u;
    g_seq = g_enter_seq = g_trunc_seq = g_open_seq = g_create_seq = 0;
}
static void reset_counters(void)
{
    reset_metrics();
    mock_reset();
}
static ULONG mkopts(ULONG disp, ULONG co)
{
    return ((disp & 0xFFu) << 24) | (co & 0x00FFFFFFu);
}

/* ★ 2026-11-13：B5 收口后切片改走 `d->api->*` / `d->ktbl.*`（直连调用点消失），
 *   但 mock 仍是"直连形态"的函数 ⇒ 这里把它们**装进表**（适配器只是去掉 ABI 里没有的首参）。
 *   **不**用 __attribute__((unused))：那会把"没人调用"说成"没事"。 */
static stfs_status_t slice_api_dir_create(stfs_handle_t parent, const char *name,
                                          uint32_t pf_set, uint32_t pf,
                                          stfs_handle_t *out_h, stfs_file_attrs_t *out_at)
{
    return stfs_meta_dir_create(1u, parent, name, pf_set, pf, out_h, out_at);   /* ABI 无 vol 首参 */
}
static stfs_status_t slice_api_dir_remove(stfs_handle_t parent, const char *name,
                                          uint32_t rec, uint32_t mark,
                                          stfs_subject_t *aff, uint32_t *cnt)
{
    return stfs_meta_dir_remove(1u, parent, name, rec, mark, aff, cnt);
}
static stfs_status_t slice_api_file_open(stfs_handle_t vol, const stfs_file_open_options_t *o,
                                         stfs_handle_t *out_h, stfs_file_attrs_t *out_at,
                                         uint32_t *out_created)
{
    return stfs_meta_file_open(vol, o, out_h, out_at, out_created);
}
static stfs_status_t slice_api_file_truncate(stfs_handle_t h, uint64_t size,
                                             stfs_subject_t *aff, uint32_t *aff_n)
{
    return stfs_meta_file_truncate(1u, h, size, aff, aff_n);
}
/* 槽路径：切片的"创建后失败回滚要还槽"判据（D8/D10d）**正是走这一对**，
 * 所以它们必须接到本文件的 mock 槽实现（g_slot_allocs/frees 计数就在那里），
 * 不能回 NULL —— 回 NULL 会让那两条判据假红。
 * `stfs_meta_handle_slot_t` 与 `stfs_kernel_slot_t` 在切片里都是"不透明块"，
 * 语义（in_use/越界）由 mock 覆盖，转换只是类型对位。 */
static stfs_kernel_slot_t *slice_ktbl_slot_of(stfs_handle_t h, stfs_handle_t vol)
{
    return (stfs_kernel_slot_t *)(void *)stfs_meta_slot_of(h, vol);
}
static void slice_ktbl_slot_free(stfs_kernel_slot_t *s)
{
    stfs_meta_slot_free((stfs_meta_handle_slot_t *)(void *)s);
}

static const stfs_win_api_mock_t g_slice_api = {
    slice_api_dir_create, slice_api_dir_remove, slice_api_file_open, slice_api_file_truncate,
    NULL,  /* v1.33.0 dir_create_ex：切片走旧 dir_create 回退（与旧库同口径） */
    NULL   /* F+：切片 mock 不提供 SD 分配；生产调用点判 NULL 跳过 */
};
static const stfs_win_ktbl_mock_t g_slice_ktbl = { slice_ktbl_slot_of, slice_ktbl_slot_free };

#define SLICE_DEV_INIT(pp) do { \
    memset((pp), 0, sizeof(*(pp))); \
    (pp)->api  = &g_slice_api; \
    (pp)->ktbl = g_slice_ktbl; \
} while (0)

typedef struct EXPECT { stfs_status_t rc; ULONG info; int trunc; int created; } EXPECT;

static void d1_one(ULONG disp, int exists, EXPECT ex, const char *label)
{
    STFS_WIN_DEV d; stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 99u;
    uint64_t size = 77u; stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 1234u;
    STFS_WIN_CREATE_PLAN plan = StfsWinCreatePlanOf(mkopts(disp, 0u));
    stfs_status_t rc;
    char buf[160];

    SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;
    reset_counters();
    if (exists) { (void)mock_add("f", 0, 1000u); }
    memset(&subj, 0, sizeof(subj)); memset(&de, 0, sizeof(de));
    rc = StfsWinCreateLeaf(&d, plan, disp, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir, &size,
                           &subj, &de, &created, &info, &g_tok);
    snprintf(buf, sizeof(buf), "D1 %s", label);
    CHECK(rc == ex.rc, buf);
    if (rc == STFS_OK) {
        char b2[160];
        snprintf(b2, sizeof(b2), "D1 %s: Information=%u(期望 %u)", label, (unsigned)info, (unsigned)ex.info);
        CHECK(info == ex.info, b2);
        snprintf(b2, sizeof(b2), "D1 %s: created=%u(期望 %d)", label, (unsigned)created, ex.created);
        CHECK((int)created == ex.created, b2);
        snprintf(b2, sizeof(b2), "D1 %s: 截断次数=%d(期望 %d)", label, g_trunc_calls, ex.trunc);
        CHECK(g_trunc_calls == ex.trunc, b2);
        snprintf(b2, sizeof(b2), "D1 %s: 每次成功只 open 一次(实际 %d)", label, g_open_calls);
        CHECK(g_open_calls == 1, b2);
        snprintf(b2, sizeof(b2), "D1 %s: 槽净增=1(实际 %d)", label, g_live_slots);
        CHECK(g_live_slots == 1, b2);
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);
    } else {
        char b2[160];
        snprintf(b2, sizeof(b2), "D1 %s: 失败路径槽净增=0(实际 %d)", label, g_live_slots);
        CHECK(g_live_slots == 0, b2);
    }
}

int main(void)
{
    printf("== D1 六种处置 × 存在/不存在 ==\n");
    { EXPECT e = { STFS_OK, FILE_CREATED, 0, 1 }; d1_one(FILE_SUPERSEDE, 0, e, "SUPERSEDE 新建"); }
    { EXPECT e = { STFS_OK, FILE_SUPERSEDED, 1, 0 }; d1_one(FILE_SUPERSEDE, 1, e, "SUPERSEDE 已存在"); }
    { EXPECT e = { STFS_OK, FILE_OPENED, 0, 0 }; d1_one(FILE_OPEN, 1, e, "OPEN 已存在"); }
    { EXPECT e = { STFS_ERR_NOT_FOUND, 0, 0, 0 }; d1_one(FILE_OPEN, 0, e, "OPEN 不存在"); }
    { EXPECT e = { STFS_OK, FILE_CREATED, 0, 1 }; d1_one(FILE_CREATE, 0, e, "CREATE 新建"); }
    { EXPECT e = { STFS_ERR_ALREADY_EXISTS, 0, 0, 0 }; d1_one(FILE_CREATE, 1, e, "CREATE 撞名"); }
    { EXPECT e = { STFS_OK, FILE_CREATED, 0, 1 }; d1_one(FILE_OPEN_IF, 0, e, "OPEN_IF 新建"); }
    { EXPECT e = { STFS_OK, FILE_OPENED, 0, 0 }; d1_one(FILE_OPEN_IF, 1, e, "OPEN_IF 已存在"); }
    { EXPECT e = { STFS_OK, FILE_OVERWRITTEN, 1, 0 }; d1_one(FILE_OVERWRITE, 1, e, "OVERWRITE 已存在"); }
    { EXPECT e = { STFS_ERR_NOT_FOUND, 0, 0, 0 }; d1_one(FILE_OVERWRITE, 0, e, "OVERWRITE 不存在"); }
    { EXPECT e = { STFS_OK, FILE_CREATED, 0, 1 }; d1_one(FILE_OVERWRITE_IF, 0, e, "OVERWRITE_IF 新建"); }
    { EXPECT e = { STFS_OK, FILE_OVERWRITTEN, 1, 0 }; d1_one(FILE_OVERWRITE_IF, 1, e, "OVERWRITE_IF 已存在"); }

    printf("== D2 非法处置（必须 plan.valid==0 ⇒ 上层 INVALID_PARAMETER）==\n");
    CHECK(StfsWinCreatePlanOf(mkopts(6u, 0u)).valid == 0u, "disp=6 非法");
    CHECK(StfsWinCreatePlanOf(mkopts(0xFFu, 0u)).valid == 0u, "disp=255 非法");
    CHECK(StfsWinCreatePlanOf(mkopts(FILE_OPEN_IF, 0u)).valid == 1u, "disp=OPEN_IF 合法");

    printf("== D3 目录/文件标志互斥 ==\n");
    CHECK(StfsWinCreateFlagsBad(mkopts(FILE_OPEN_IF, FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) == 1u,
          "两个标志同时置位 ⇒ 非法");
    CHECK(StfsWinCreateFlagsBad(mkopts(FILE_OPEN_IF, FILE_DIRECTORY_FILE)) == 0u, "只有 DIRECTORY ⇒ 合法");
    CHECK(StfsWinCreateFlagsBad(mkopts(FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE)) == 0u, "只有 NON_DIRECTORY ⇒ 合法");

    printf("== D4 根路径处置表 ==\n");
    {
        ULONG disps[6] = { FILE_SUPERSEDE, FILE_OPEN, FILE_CREATE, FILE_OPEN_IF, FILE_OVERWRITE, FILE_OVERWRITE_IF };
        int i;
        for (i = 0; i < 6; i++) {
            STFS_WIN_CREATE_PLAN pl = StfsWinCreatePlanOf(mkopts(disps[i], 0u));
            NTSTATUS want;
            if (pl.may_create != 0u || pl.truncate_existing != 0u) { want = STATUS_OBJECT_NAME_COLLISION; }
            else { want = STATUS_SUCCESS; }
            CHECK(StfsWinCreateRootDecide(pl, 0u) == want, "根 + 处置(建/覆盖) ⇒ 撞名，否则成功");
            CHECK(StfsWinCreateRootDecide(pl, 1u) == STATUS_FILE_IS_A_DIRECTORY, "根 + 要文件 ⇒ IS_A_DIRECTORY");
        }
    }

    printf("== D5 建目录 / 已存在目录 ==\n");
    {
        STFS_WIN_DEV d; stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 0u; uint64_t size = 9u;
        stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 0u;
        STFS_WIN_CREATE_PLAN pl = StfsWinCreatePlanOf(mkopts(FILE_CREATE, FILE_DIRECTORY_FILE));
        SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;
        reset_counters();
        CHECK(StfsWinCreateLeaf(&d, pl, FILE_CREATE, 1u, 0u, "dir1", 1u, &g_areq, &h, &is_dir, &size,
                                &subj, &de, &created, &info, &g_tok) == STFS_OK, "D5 建目录成功");
        CHECK(g_dir_create_calls == 1, "D5 走了库的 dir_create");
        CHECK(is_dir == 1u && created == 1u && info == FILE_CREATED, "D5 is_dir/created/Information");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);
        reset_metrics();      /* ★ 只清计数，**保留卷模型**（否则第二次是同名新建而不是撞名） */
        CHECK(StfsWinCreateLeaf(&d, pl, FILE_CREATE, 1u, 0u, "dir1", 1u, &g_areq, &h, &is_dir, &size,
                                &subj, &de, &created, &info, &g_tok) == STFS_ERR_ALREADY_EXISTS,
              "D5 同名建目录 ⇒ 冲突");
        CHECK(g_live_slots == 0, "D5 冲突路径槽净增 0");
    }

    printf("== D6 重复 CREATE（同一 FileObject）判定 ==\n");
    {
        STFS_WIN_CREATE_PLAN pl_if = StfsWinCreatePlanOf(mkopts(FILE_OPEN_IF, 0u));
        STFS_WIN_CREATE_PLAN pl_cr = StfsWinCreatePlanOf(mkopts(FILE_CREATE, 0u));
        STFS_WIN_CREATE_PLAN pl_ow = StfsWinCreatePlanOf(mkopts(FILE_OVERWRITE_IF, 0u));
        ULONG info = 0u; uint32_t tr = 0u;
        CHECK(StfsWinReCreateDecide(FILE_OPEN_IF, 1u, 1u, 0u, pl_if, &info, &tr) == STATUS_SUCCESS
              && tr == 0u && info == FILE_OPENED, "D6 OPEN_IF 重复 ⇒ OPENED 不截断");
        CHECK(StfsWinReCreateDecide(FILE_CREATE, 0u, 1u, 0u, pl_cr, &info, &tr) == STATUS_OBJECT_NAME_COLLISION,
              "D6 CREATE_NEW 重复 ⇒ 撞名");
        CHECK(StfsWinReCreateDecide(FILE_OPEN_IF, 1u, 0u, 0u, pl_if, &info, &tr) == STATUS_ACCESS_DENIED,
              "D6 要写但 FCB 只读 ⇒ ACCESS_DENIED");
        CHECK(StfsWinReCreateDecide(FILE_OVERWRITE_IF, 1u, 1u, 0u, pl_ow, &info, &tr) == STATUS_SUCCESS
              && tr == 1u && info == FILE_OVERWRITTEN, "D6 CREATE_ALWAYS 重复 ⇒ 截断 + OVERWRITTEN");
        CHECK(StfsWinReCreateDecide(FILE_OVERWRITE_IF, 0u, 1u, 1u, pl_ow, &info, &tr) == STATUS_SUCCESS
              && tr == 0u, "D6 目录不截断");
    }

    printf("== D7 slot 平衡：create+close 2000 次 ==\n");
    {
        STFS_WIN_DEV d; int i; int ok = 0;
        STFS_WIN_CREATE_PLAN pl = StfsWinCreatePlanOf(mkopts(FILE_CREATE, 0u));
        SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;
        reset_counters();
        for (i = 0; i < 2000; i++) {
            stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 0u; uint64_t size = 0u;
            stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 0u;
            stfs_status_t rc;
            mock_reset();
            rc = StfsWinCreateLeaf(&d, pl, FILE_CREATE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir, &size,
                                   &subj, &de, &created, &info, &g_tok);
            if (rc != STFS_OK || created != 1u || info != FILE_CREATED) { break; }
            /* 模拟 Close：把 helper 交出的槽还回去（真 Close/FcbFree 是 Lead 的实现，此处只验
             * helper 的对称释放；如实说明见 run_slice_test.py 的报告脚注）。 */
            stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);
            ok++;
        }
        CHECK(ok == 2000, "D7 2000 次 create 全成功");
        CHECK(g_live_slots == 0, "D7 结束时在用槽 == 0（无泄漏）");
        CHECK(g_peak_live <= 1, "D7 峰值在用槽 <= 1");
        CHECK(g_create_calls == 2000, "D7 2000 次都真走了建文件");
        printf("     D7 统计: allocs=%d frees=%d open_calls=%d lookups=%d\n",
               g_slot_allocs, g_slot_frees, g_open_calls, g_lookup_calls);
    }

    printf("== D8 失败注入：截断失败 ⇒ 槽必须回滚 ==\n");
    {
        STFS_WIN_DEV d; stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 0u; uint64_t size = 0u;
        stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 0u; stfs_status_t rc;
        STFS_WIN_CREATE_PLAN pl_ow = StfsWinCreatePlanOf(mkopts(FILE_OVERWRITE, 0u));
        SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;

        reset_counters();
        (void)mock_add("f", 0, 500u);
        g_fail_truncate = 1;
        rc = StfsWinCreateLeaf(&d, pl_ow, FILE_OVERWRITE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir, &size,
                               &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_ERR_CORRUPT && g_live_slots == 0, "D8 截断失败 ⇒ 槽已回滚");
    }

    printf("== D9 提交后不得假失败：attrs.subject 是权威，不按名重查 ==\n");
    {
        STFS_WIN_DEV d; stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 0u; uint64_t size = 0u;
        stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 0u; stfs_status_t rc;
        STFS_WIN_CREATE_PLAN pl_cr = StfsWinCreatePlanOf(mkopts(FILE_CREATE, 0u));
        STFS_WIN_CREATE_PLAN pl_dir = StfsWinCreatePlanOf(mkopts(FILE_CREATE, FILE_DIRECTORY_FILE));
        SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;

        /* (a) 目录枚举预算耗尽 ⇒ 按名查永远查不到；新建文件必须仍成功 */
        reset_counters();
        g_lookup_fail_all = 1;
        rc = StfsWinCreateLeaf(&d, pl_cr, FILE_CREATE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir, &size,
                               &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_OK, "D9a 建后查名不可用 ⇒ 仍成功（不吃提交后假失败）");
        CHECK(created == 1u && subj.kind != 0u && subj.a == 7u,
              "D9a created=1 且 subject 来自 attrs");
        CHECK(g_live_slots == 1, "D9a 槽保持（已提交的文件不能回滚）");
        CHECK(g_lookup_calls == 1, "D9a 只有建前那一次查名（不再建后重查）");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);

        /* (b) 核心没回填 subject ⇒ 退回按名查一次（兜底仍可用，不猜） */
        reset_counters();
        g_attrs_no_subject = 1;
        rc = StfsWinCreateLeaf(&d, pl_cr, FILE_CREATE, 0u, 1u, "g", 1u, &g_areq, &h, &is_dir, &size,
                               &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_OK && subj.kind != 0u, "D9b 无 attrs.subject ⇒ 兜底查名仍成功");
        CHECK(g_lookup_calls == 2, "D9b 兜底确实查了一次（共 2 次）");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);

        /* (c) 新建目录同样不重查 */
        reset_counters();
        g_lookup_fail_all = 1;
        rc = StfsWinCreateLeaf(&d, pl_dir, FILE_CREATE, 1u, 0u, "dd", 1u, &g_areq, &h, &is_dir, &size,
                               &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_OK && is_dir == 1u && created == 1u,
              "D9c 目录：建后查名不可用 ⇒ 仍成功");
        CHECK(de.folder_id == 7u && de.is_dir == 1u, "D9c 目录身份来自 attrs.subject");
        CHECK(g_lookup_calls == 1, "D9c 目录也不建后重查");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);
    }


    /* ---- D10（task-26）：共享准入必须先于 mutation，且失败不泄漏 ---- */
    {
        STFS_WIN_DEV d; stfs_handle_t h = 0; uint32_t is_dir = 0u, created = 99u;
        uint64_t size = 0u; stfs_subject_t subj; STFS_WIN_ENTRY de; ULONG info = 0u;
        STFS_WIN_CREATE_PLAN pl_ow = StfsWinCreatePlanOf(mkopts(FILE_OVERWRITE, 0u));
        STFS_WIN_CREATE_PLAN pl_oif = StfsWinCreatePlanOf(mkopts(FILE_OVERWRITE_IF, 0u));
        stfs_status_t rc;

        SLICE_DEV_INIT(&d); d.vol = 1u; d.journal.bound = 1u;
        /* (a) 共享冲突：拒绝之前一次截断都不许有 */
        reset_counters(); (void)mock_add("f", 0, 1000u);
        g_enter_rc = STATUS_SHARING_VIOLATION;
        rc = StfsWinCreateLeaf(&d, pl_ow, FILE_OVERWRITE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir,
                               &size, &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_ERR_SHARE_MOCK, "D10a 共享冲突 ⇒ 请求失败");
        CHECK(g_enter_calls == 1, "D10a 确实做了准入");
        CHECK(g_trunc_calls == 0, "D10a 被拒绝的 OVERWRITE 零截断（内容未被破坏）");
        CHECK(g_open_calls == 0, "D10a 准入先于取句柄");
        CHECK(g_live_slots == 0, "D10a 无槽泄漏");
        CHECK(g_leave_calls == 0, "D10a 准入未成功 ⇒ 不需要回滚登记");

        /* (b) 准入通过：Enter 必须在截断之前（顺序有牙） */
        reset_counters(); (void)mock_add("f", 0, 1000u);
        rc = StfsWinCreateLeaf(&d, pl_ow, FILE_OVERWRITE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir,
                               &size, &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_OK && g_trunc_calls == 1, "D10b 准入通过后照常截断");
        CHECK(g_enter_seq != 0 && g_enter_seq < g_trunc_seq, "D10b Enter 早于截断");
        CHECK(g_tok != 0u, "D10b 交回打开表令牌");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);

        /* (c) 新建但表满：不建对象（不产生需要回滚删除的路径） */
        reset_counters(); g_hasroom_rc = 0;
        rc = StfsWinCreateLeaf(&d, pl_oif, FILE_OVERWRITE_IF, 1u, 1u, "nn", 1u, &g_areq, &h, &is_dir,
                               &size, &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_ERR_NO_SPACE, "D10c 打开表满 ⇒ 如实拒绝");
        CHECK(g_create_calls == 0 && g_dir_create_calls == 0, "D10c 表满时没有建出任何对象");

        /* (d) 准入成功后截断失败：登记必须回滚（Leave 一次、槽归零） */
        reset_counters(); (void)mock_add("f", 0, 1000u); g_fail_truncate = 1;
        rc = StfsWinCreateLeaf(&d, pl_ow, FILE_OVERWRITE, 0u, 1u, "f", 1u, &g_areq, &h, &is_dir,
                               &size, &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_ERR_CORRUPT, "D10d 截断失败 ⇒ 报错");
        CHECK(g_leave_calls == 1 && g_live_slots == 0, "D10d 登记回滚、无槽泄漏");

        /* (e) 新建成功：准入在建成后、且交回令牌 */
        reset_counters();
        rc = StfsWinCreateLeaf(&d, pl_oif, FILE_OVERWRITE_IF, 1u, 1u, "nn", 1u, &g_areq, &h, &is_dir,
                               &size, &subj, &de, &created, &info, &g_tok);
        CHECK(rc == STFS_OK && created == 1u, "D10e 新建成功");
        CHECK(g_enter_calls == 1 && g_tok != 0u, "D10e 新对象也登记了打开");
        CHECK(g_create_seq != 0 && g_enter_seq > g_create_seq, "D10e 登记在建对象之后（主体才存在）");
        stfs_meta_slot_free((stfs_meta_handle_slot_t *)(uintptr_t)h);
    }
    CHECK(g_lock_bad == 0, "锁全部配对（无负深度/重复释放）");
    /* 稳定的机器可读结论（runner 的 SUMMARY 由它汇总；格式别改，闸门按这个解析） */
    printf("RESULT: %s checks=%d failed=%d\n", (g_fail == 0) ? "PASS" : "FAIL", g_checks, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
