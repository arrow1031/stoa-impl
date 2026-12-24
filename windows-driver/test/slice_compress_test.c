/* slice_compress_test.c —— 压缩移交（map3）FSCTL 搬运本体的 mock 回归（跑生产代码原文）。
 *
 * 依赖：gen_slice.py 先把 stfs_win.c 里 `@slice:begin compress-core` … `@slice:end compress-core`
 *       之间的**原文**抽到 <build>/slice_compress.inc；本文件提供同名 mock 与类型 shim，
 *       然后 #include 它（`-DSLICE_INC_FILE=`）。
 *
 * 为什么这条切片值得存在：压缩移交的产品面 = 文件句柄 FSCTL → 驱动搬运 → 05 适配 → 40
 *   `stfs_meta_file_compress_handoff`。语义（批准闸门 / 工作区方案 / 省簇门槛）全在 40；
 *   驱动**只允许**做搬运：缓冲长度 → 整份拷走入参 → 首调 work=NULL 问尺寸 → 按上限分配
 *   （8 对齐、清零）→ 带工作区复调一次 → 释放 → 回填输出。会出错的只有这几类，全部在这条缝上判：
 *   ① 两段调用有没有真跑（首调是不是 work=NULL、复调是不是同一个分配到的指针与 need_bytes）；
 *   ② 上限闸门（need_bytes > cap ⇒ 不分配、不复调，但 out.need_bytes 仍回填可见）；
 *   ③ 池分配失败 / 错位 / need_bytes==0 时是否如实拒、是否照样释放（不泄漏）；
 *   ④ METHOD_BUFFERED 的 in/out 共用缓冲有没有先拷走入参再写输出；
 *   ⑤ 长度/struct_size/op 闸门是否**先拒**（不调库、不回填半份结果；op=1「提交待压作业」不进核心）；
 *   ⑥ ABI 出参字段是否逐项回填（结果抄本不丢字段）、diag 计数是否与结果一致。
 */
#include "mock_win_types.h"

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_compress.inc"
#endif

#ifndef RtlCopyMemory
#define RtlCopyMemory(dst, src, n) memcpy((dst), (src), (n))
#endif

/* ---------------- 假库：记录调用、收到的句柄/入参/工作区，返回值可注入 ---------------- */
typedef struct FAKE_LIB {
    int    calls;
    int    n_work_null;              /* 首调（work=NULL）次数 */
    int    n_work;                   /* 带工作区调用次数 */
    stfs_handle_t last_file;         /* 库收到的 40 句柄 */
    stfs_kernel_compress_req_t last_req;   /* 库收到的 ABI 入参（逐字节） */
    uint8_t *last_work;
    uint32_t last_work_bytes;
    int    work_all_zero;            /* 带工作区那次：工作区在复调前全 0？ */
    stfs_status_t probe_rc;          /* 首调返回值 */
    uint32_t probe_need;             /* 首调回填的 out.need_bytes */
    stfs_status_t final_rc;          /* 复调返回值 */
    uint32_t status;
    uint32_t saved_permille;
    uint32_t data_clusters;
    uint32_t table_clusters;
    uint32_t verify_pages;
    uint32_t file_size;
    uint32_t chunk_pages;
    uint32_t source_crc32c;
    uint32_t ordered_clusters;
    uint64_t data_first;
    uint64_t table_first;
} FAKE_LIB;

static FAKE_LIB g_lib;

static stfs_status_t fake_fn(stfs_handle_t file, const stfs_kernel_compress_req_t *req,
                             uint8_t *work, uint32_t work_bytes,
                             stfs_kernel_compress_out_t *out)
{
    g_lib.calls++;
    g_lib.last_file = file;
    g_lib.last_req = *req;
    if (work == NULL) {
        g_lib.n_work_null++;
        if (g_lib.probe_rc == STFS_ERR_BUFFER_TOO_SMALL) {
            out->need_bytes = g_lib.probe_need;
        }
        return g_lib.probe_rc;
    }
    g_lib.n_work++;
    g_lib.last_work = work;
    g_lib.last_work_bytes = work_bytes;
    {
        uint32_t i;
        g_lib.work_all_zero = 1;
        for (i = 0u; i < work_bytes; i++) {
            if (work[i] != 0u) { g_lib.work_all_zero = 0; break; }
        }
    }
    if (g_lib.final_rc == STFS_OK) {
        out->status = g_lib.status;
        out->saved_permille = g_lib.saved_permille;
        out->data_clusters = g_lib.data_clusters;
        out->table_clusters = g_lib.table_clusters;
        out->verify_pages = g_lib.verify_pages;
        out->file_size = g_lib.file_size;
        out->chunk_pages = g_lib.chunk_pages;
        out->source_crc32c = g_lib.source_crc32c;
        out->ordered_clusters = g_lib.ordered_clusters;
        out->data_first_cluster = g_lib.data_first;
        out->table_first_cluster = g_lib.table_first;
        out->need_bytes = g_lib.probe_need;   /* 05：need_bytes 在 plan 算出后一直留着 */
    }
    return g_lib.final_rc;
}

/* ---------------- 假分配器：记账 + 脏底（核心必须先清零）+ 可注入失败/错位 ---------------- */
typedef struct FAKE_ALLOC {
    int       calls;
    uint32_t  last_bytes;
    uint8_t  *last_ptr;
    int       free_calls;
    uint8_t  *last_freed;
    int       fail;
    int       misalign;
} FAKE_ALLOC;

static FAKE_ALLOC g_al;
static uint64_t g_arena[640];   /* 8 对齐；4800 B 足够夹具尺寸 */
static uint8_t *g_arena_b = (uint8_t *)(void *)g_arena;

static void *fake_alloc(uint32_t bytes)
{
    g_al.calls++;
    g_al.last_bytes = bytes;
    if (g_al.fail) { return NULL; }
    if (bytes > (uint32_t)(sizeof(g_arena) - 16u)) { return NULL; }
    memset(g_arena_b, 0xA5, sizeof(g_arena));
    g_al.last_ptr = g_arena_b + ((g_al.misalign != 0) ? 1u : 0u);
    return (void *)g_al.last_ptr;
}

static void fake_free(void *p)
{
    g_al.free_calls++;
    g_al.last_freed = (uint8_t *)p;
}

/* ---------------- 生产 slice 的依赖：诊断记账（按名计数，值留样） ---------------- */
static WCHAR g_diag_last_name[40];
static int   g_diag_n;
static int   g_n_enter, g_n_proberc, g_n_need, g_n_allocn, g_n_call, g_n_ok, g_n_skip;
static int   g_n_toobig, g_n_allocfail, g_n_needzero, g_n_misalign, g_n_nomember;
static ULONG g_v_proberc, g_v_need, g_v_workbytes;

static int wname_is(const WCHAR *a, const WCHAR *b)
{
    int i = 0;

    for (;;) {
        if (a[i] != b[i]) { return 0; }
        if (a[i] == (WCHAR)0) { return 1; }
        i++;
    }
}

static void StfsWinDiag(const WCHAR *name, ULONG value);

/* ===== 生产原文（gen_slice.py 机械抽取；勿手改本文件里的这一段来源） ===== */
#include SLICE_INC_FILE

static void StfsWinDiag(const WCHAR *name, ULONG value)
{
    int i = 0;

    g_diag_n++;
    if (name != NULL) {
        while (name[i] != (WCHAR)0 && i < 39) { g_diag_last_name[i] = name[i]; i++; }
    }
    g_diag_last_name[i] = (WCHAR)0;
    if (wname_is(g_diag_last_name, L"CphEnterN"))        { g_n_enter++; }
    else if (wname_is(g_diag_last_name, L"CphProbeRc"))  { g_n_proberc++; g_v_proberc = value; }
    else if (wname_is(g_diag_last_name, L"CphNeedBytes")){ g_n_need++; g_v_need = value; }
    else if (wname_is(g_diag_last_name, L"CphWorkBytes")){ g_v_workbytes = value; }
    else if (wname_is(g_diag_last_name, L"CphAllocN"))   { g_n_allocn++; }
    else if (wname_is(g_diag_last_name, L"CphCallN"))    { g_n_call++; }
    else if (wname_is(g_diag_last_name, L"CphOkN"))      { g_n_ok++; }
    else if (wname_is(g_diag_last_name, L"CphSkipN"))    { g_n_skip++; }
    else if (wname_is(g_diag_last_name, L"CphTooBigN"))  { g_n_toobig++; }
    else if (wname_is(g_diag_last_name, L"CphAllocFailN")) { g_n_allocfail++; }
    else if (wname_is(g_diag_last_name, L"CphNeedZeroN"))  { g_n_needzero++; }
    else if (wname_is(g_diag_last_name, L"CphMisalignN"))  { g_n_misalign++; }
    else if (wname_is(g_diag_last_name, L"CphNoMemberN"))  { g_n_nomember++; }
}

/* ---------------- 判据脚手架 ---------------- */
static int g_checks, g_failed;

static void note(int ok, const char *label)
{
    g_checks++;
    if (ok) {
        printf("  [OK] %s\n", label);
    } else {
        g_failed++;
        printf("  [FAIL] %s\n", label);
    }
}

static void reset_all(void)
{
    memset(&g_lib, 0, sizeof(g_lib));
    g_lib.probe_rc = STFS_ERR_BUFFER_TOO_SMALL;
    g_lib.probe_need = 1234u;
    g_lib.final_rc = STFS_OK;
    g_lib.status = 0u;
    g_lib.saved_permille = 438u;
    g_lib.data_clusters = 9u;
    g_lib.table_clusters = 2u;
    g_lib.verify_pages = 16u;
    g_lib.file_size = 65536u;
    g_lib.chunk_pages = 4u;
    g_lib.source_crc32c = 0x12345678u;
    g_lib.ordered_clusters = 11u;
    g_lib.data_first = 1000ull;
    g_lib.table_first = 1010ull;
    memset(&g_al, 0, sizeof(g_al));
    g_diag_n = 0;
    g_diag_last_name[0] = (WCHAR)0;
    g_n_enter = g_n_proberc = g_n_need = g_n_allocn = g_n_call = g_n_ok = g_n_skip = 0;
    g_n_toobig = g_n_allocfail = g_n_needzero = g_n_misalign = g_n_nomember = 0;
    g_v_proberc = g_v_need = g_v_workbytes = 0u;
    g_cph_enter_n = 0;
    g_cph_reject_n = 0;
    g_cph_nomember_n = 0;
    g_cph_needzero_n = 0;
    g_cph_too_big_n = 0;
    g_cph_alloc_n = 0;
    g_cph_alloc_fail_n = 0;
    g_cph_misalign_n = 0;
    g_cph_call_n = 0;
    g_cph_ok_n = 0;
    g_cph_skip_n = 0;
}

static void fill_in(unsigned char *buf, uint32_t size, uint32_t op)
{
    STFS_WIN_COMPRESS_IN in;

    memset(&in, 0, sizeof(in));
    in.struct_size = size;
    in.op = op;
    in.req.job_id = 0x1122334455667788ull;
    in.req.approved_at_ms = 1700000000000ull;
    in.req.struct_size = (uint32_t)sizeof(in.req);
    in.req.chunk_pages = 4u;
    in.req.min_saving_permille = 250u;
    in.req.approved = 1u;
    in.req.approver_id = 7u;
    in.req.record_crc32c = 0xAABBCCDDu;
    in.req.flags = 0u;
    in.req.reserved = 0u;
    memcpy(buf, &in, sizeof(in));
}

int main(void)
{
    unsigned char buf[160];
    STFS_WIN_COMPRESS_IN want_in;
    STFS_WIN_COMPRESS_OUT got;
    ULONG info = 0u;
    stfs_status_t rc = STFS_OK;
    NTSTATUS nt;
    const uint32_t INB = (uint32_t)sizeof(STFS_WIN_COMPRESS_IN);
    const uint32_t OUTB = (uint32_t)sizeof(STFS_WIN_COMPRESS_OUT);

    /* 线格式尺寸钉住（stfs_kernel_compress_req_t 48 B / out 72 B 的字段级镜像）：改 ABI 字段要让这里先说。 */
    note(INB == 56u && OUTB == 88u, "S0 线格式尺寸：IN = 56 B、OUT = 88 B");

    /* ---- S1：两段调用成功 —— 首调 work=NULL → 分配 → 复调 → 输出回填 ---- */
    reset_all();
    g_lib.probe_need = 2048u;
    fill_in(buf, INB, 0u);
    memcpy(&want_in, buf, sizeof(want_in));
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, (stfs_handle_t)0x4321u,
                             buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_OK, "S1 两段调用成功：本地无错、库回 OK");
    note(g_lib.calls == 2 && g_lib.n_work_null == 1 && g_lib.n_work == 1,
         "S1 调用两次：一次 work=NULL 问尺寸、一次带工作区");
    note(g_lib.last_file == (stfs_handle_t)0x4321u, "S1 40 句柄原样传给库（FCB 的 f->handle）");
    note(memcmp(&g_lib.last_req, &want_in.req, sizeof(want_in.req)) == 0,
         "S1 ABI req 逐字节等于调用方给的（驱动不改写批准字段）");
    note(g_al.calls == 1 && g_al.last_bytes == 2048u, "S1 按 out.need_bytes 分配一次（尺寸 = need_bytes）");
    note(g_lib.last_work == g_al.last_ptr && g_lib.last_work == g_al.last_freed && g_al.free_calls == 1,
         "S1 复调的是分配到的指针、用完释放一次（无泄漏）");
    note(g_lib.last_work_bytes == 2048u, "S1 复调 work_bytes = need_bytes");
    note(g_lib.work_all_zero == 1, "S1 工作区在复调前被清零（不把池里旧内容带进库）");
    memcpy(&got, buf, sizeof(got));
    note(got.struct_size == OUTB && got.api_status == 0 && got.work_bytes == 2048u,
         "S1 输出：struct_size / api_status=0 / work_bytes=2048");
    note(got.out.status == 0u && got.out.data_first_cluster == 1000ull &&
         got.out.table_first_cluster == 1010ull, "S1 ABI out：status=0 + map3 首簇回填");
    note(got.out.saved_permille == 438u && got.out.data_clusters == 9u && got.out.table_clusters == 2u &&
         got.out.verify_pages == 16u && got.out.file_size == 65536u && got.out.chunk_pages == 4u &&
         got.out.source_crc32c == 0x12345678u && got.out.ordered_clusters == 11u &&
         got.out.need_bytes == 2048u,
         "S1 ABI out 其余字段逐项回填（结果抄本不丢字段）");
    note(info == OUTB, "S1 Information = sizeof(OUT)");
    note(g_cph_enter_n == 1 && g_n_enter == 1, "S1 CphEnterN = 1");
    note(g_v_proberc == (ULONG)(uint32_t)STFS_ERR_BUFFER_TOO_SMALL && g_n_proberc == 1,
         "S1 CphProbeRc = -24（首调原码记账）");
    note(g_v_need == 2048u && g_n_need == 1 && g_v_workbytes == 2048u, "S1 CphNeedBytes / CphWorkBytes = 2048");
    note(g_cph_alloc_n == 1 && g_n_allocn == 1, "S1 CphAllocN = 1");
    note(g_cph_call_n == 1 && g_n_call == 1, "S1 CphCallN = 1");
    note(g_cph_ok_n == 1 && g_n_ok == 1, "S1 CphOkN = 1（status=0 已提交 map3）");
    note(g_cph_skip_n == 0 && g_n_skip == 0, "S1 CphSkipN = 0");

    /* ---- S2：复调成功但 status=1（SKIP：省簇不达标） ---- */
    reset_all();
    g_lib.status = 1u;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_OK && got.out.status == 1u && got.api_status == 0,
         "S2 status=1（SKIP）原样回填、库原码 OK");
    note(g_cph_skip_n == 1 && g_n_skip == 1 && g_cph_ok_n == 0 && g_n_ok == 0,
         "S2 CphSkipN = 1、CphOkN = 0（SKIP 与已提交分开计数）");
    note(g_al.free_calls == 1, "S2 SKIP 路径也释放工作区");

    /* ---- S3：need_bytes > 上限 ⇒ 不分配、不复调、输出仍回填 need_bytes ---- */
    reset_all();
    g_lib.probe_need = 4097u;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_BUFFER_TOO_SMALL,
         "S3 超上限：库原码 -24 交调用方映射（本地非线格式错）");
    note(g_al.calls == 0 && g_lib.calls == 1 && g_lib.n_work == 0,
         "S3 超上限：一次分配都没做、也没复调");
    note(got.api_status == (int32_t)STFS_ERR_BUFFER_TOO_SMALL && got.work_bytes == 0u,
         "S3 输出 api_status = -24、work_bytes = 0");
    note(got.out.need_bytes == 4097u, "S3 输出 out.need_bytes = 4097（超上限也看得见所需量）");
    note(info == OUTB, "S3 失败仍回填输出：Information = sizeof(OUT)");
    note(g_cph_too_big_n == 1 && g_n_toobig == 1, "S3 CphTooBigN = 1");

    /* ---- S4：边界 —— need_bytes == 上限（恰好到顶）仍分配复调 ---- */
    reset_all();
    g_lib.probe_need = 4096u;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_OK && g_al.calls == 1 && g_al.last_bytes == 4096u &&
         g_lib.n_work == 1 && g_cph_too_big_n == 0,
         "S4 need == 上限（恰好到顶）仍分配复调（闸门是 > 不是 >=）");

    /* ---- S5：池分配失败 ⇒ 不复调、不泄漏、原码仍 -24、need_bytes 可见 ---- */
    reset_all();
    g_al.fail = 1;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_BUFFER_TOO_SMALL && g_al.calls == 1 &&
         g_lib.calls == 1 && g_lib.n_work == 0,
         "S5 池分配失败：不复调、原码仍 -24");
    note(got.work_bytes == 0u && got.out.need_bytes == 1234u && info == OUTB,
         "S5 分配失败：work_bytes=0、need_bytes 仍回填可见");
    note(g_cph_alloc_fail_n == 1 && g_n_allocfail == 1 && g_cph_alloc_n == 0 &&
         g_cph_call_n == 0, "S5 CphAllocFailN = 1、CphAllocN/CphCallN = 0");
    note(g_al.free_calls == 0, "S5 分配失败：不白调 free");

    /* ---- S6：分配器给的不是 8 对齐 ⇒ 不把错位缓冲递进库，且仍释放 ---- */
    reset_all();
    g_al.misalign = 1;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_INVALID_ARG && g_lib.n_work == 0 && g_lib.calls == 1,
         "S6 分配未 8 对齐：如实 INVALID_ARG、不把错位缓冲递进库");
    note(g_cph_misalign_n == 1 && g_n_misalign == 1, "S6 CphMisalignN = 1");
    note(g_al.free_calls == 1 && g_al.last_freed == g_al.last_ptr,
         "S6 错位路径也释放工作区（不泄漏）");
    note(got.api_status == (int32_t)STFS_ERR_INVALID_ARG && got.work_bytes == 1234u,
         "S6 输出 api_status = INVALID_ARG、work_bytes = 分配量");

    /* ---- S7：首调返回非 -24（如 NOT_SUPPORTED：未批准/不支持的布局）⇒ 不分配、只调一次 ---- */
    reset_all();
    g_lib.probe_rc = STFS_ERR_NOT_SUPPORTED;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_NOT_SUPPORTED && g_lib.calls == 1 && g_al.calls == 0,
         "S7 首调非 -24：不分配、只调一次、原码上浮");
    note(got.api_status == (int32_t)STFS_ERR_NOT_SUPPORTED && got.out.need_bytes == 0u,
         "S7 失败原码进 api_status；need_bytes=0");
    note(g_cph_alloc_n == 0 && g_cph_call_n == 0 && g_cph_ok_n == 0 && g_cph_skip_n == 0,
         "S7 没分配/没复调/成功键不涨");

    /* ---- S8：首调报 -24 但 need_bytes=0（坏契约）⇒ 不当尺寸用、不分配 ---- */
    reset_all();
    g_lib.probe_need = 0u;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_BUFFER_TOO_SMALL && g_al.calls == 0 && g_lib.n_work == 0,
         "S8 -24 但 need_bytes=0：不分配、不复调");
    note(g_cph_needzero_n == 1 && g_n_needzero == 1, "S8 CphNeedZeroN = 1");

    /* ---- S9：复调被库拒（批准闸门等）⇒ 原码上浮、工作区仍释放、成功键不涨 ---- */
    reset_all();
    g_lib.final_rc = STFS_ERR_NOT_SUPPORTED;
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_NOT_SUPPORTED && g_lib.n_work == 1,
         "S9 复调被库拒：原码上浮（映射在 StfsWinStatus）");
    note(g_al.free_calls == 1 && g_al.last_freed == g_al.last_ptr, "S9 复调被拒后工作区仍释放");
    note(got.api_status == (int32_t)STFS_ERR_NOT_SUPPORTED && got.work_bytes == 1234u,
         "S9 被拒仍回填 api_status / work_bytes");
    note(g_cph_ok_n == 0 && g_n_ok == 0 && g_cph_call_n == 1, "S9 CphOkN 不涨（失败不记账成功）");

    /* ---- S10：入参闸门 —— 先拒、不调库、不回填 ---- */
    reset_all();
    fill_in(buf, INB, 0u);
    info = 0xDEADBEEFu; rc = STFS_OK;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, NULL, INB, OUTB, &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER && g_lib.calls == 0 && info == 0u && rc == STFS_OK,
         "S10 sbuf=NULL ⇒ INVALID_PARAMETER，不调库、Information=0");
    reset_all();
    fill_in(buf, INB, 0u);
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB - 1u, OUTB, &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER && g_lib.calls == 0, "S10 输入长度不足（INB-1）⇒ INVALID_PARAMETER、不调库");
    reset_all();
    fill_in(buf, INB, 0u);
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB - 1u, &info, &rc);
    note(nt == STATUS_BUFFER_TOO_SMALL && g_lib.calls == 0 && info == 0u,
         "S10 输出长度不足（OUTB-1）⇒ BUFFER_TOO_SMALL、不调库不写缓冲");
    reset_all();
    fill_in(buf, INB - 4u, 0u);
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER && g_lib.calls == 0 && info == 0u,
         "S10 入参 struct_size 不符 ⇒ INVALID_PARAMETER、不调库");
    reset_all();
    fill_in(buf, INB, 1u);
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER && g_lib.calls == 0 && info == 0u,
         "S10 入参 op=1（提交待压作业不在核心的 op=0 口径里）⇒ INVALID_PARAMETER、不调库");

    /* ---- S11：成员 NULL（老库缺 ㉔）⇒ NOT_SUPPORTED、不调库、不回填 ---- */
    reset_all();
    fill_in(buf, INB, 0u);
    info = 0xDEADBEEFu;
    nt = StfsWinCompressCore(NULL, fake_alloc, fake_free, 4096u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_NOT_SUPPORTED && info == 0u && g_lib.calls == 0 && rc == STFS_OK,
         "S11 成员 NULL（老库）：NOT_SUPPORTED、不调库、Information=0");
    note(g_cph_nomember_n == 1 && g_n_nomember == 1, "S11 CphNoMemberN = 1");

    /* ---- S12：work_cap == 0（policy 不分配）⇒ 一律超上限 ---- */
    reset_all();
    fill_in(buf, INB, 0u);
    nt = StfsWinCompressCore(fake_fn, fake_alloc, fake_free, 0u, 0x55u, buf, INB, OUTB, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_BUFFER_TOO_SMALL && g_al.calls == 0 && g_lib.n_work == 0 &&
         g_cph_too_big_n == 1, "S12 cap=0：一律不分配（超上限键涨）");

    printf("RESULT: %s checks=%d failed=%d\n", (g_failed == 0) ? "PASS" : "FAIL", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
