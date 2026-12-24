/* slice_quota_test.c —— 配额 FSCTL 搬运本体的 mock 回归（跑生产代码原文）。
 *
 * 依赖：gen_slice.py 先把 stfs_win.c 里 `@slice:begin[r] quota-core` … `@slice:end quota-core`
 *       之间的**原文**抽到 <build>/slice_quota.inc；本文件提供同名 mock 与类型 shim，
 *       然后 #include 它（`-DSLICE_INC_FILE=`）。
 *
 * 为什么这条切片值得存在：配额的产品面里，驱动**只允许**做搬运（缓冲长度 → 整份结构体 →
 *   调库 → 写回）。真正会出错的只有四件事，全部可以在这条缝上判：
 *   ① 入参有没有被驱动**改写**（尤其 flags bit0 被顺手升级成硬限制 ⇒「只记账」变成「会拒」）；
 *   ② 失败有没有被驱动**吞掉**（失败还记账 = 假装设上了）；
 *   ③ METHOD_BUFFERED 的 in/out 共用缓冲有没有**先拷走**（先写输出就会拿被覆盖的输入去调库）；
 *   ④ 长度/指针不对时有没有**先拒**（拿半份结果回填 = 骗调用方）。
 * 语义判断（主体合法性 / flags 未知位 / struct_size）**不在这里判** —— 它们归 40（quota.c）。
 */
#include "mock_win_types.h"

#ifndef SLICE_INC_FILE
#define SLICE_INC_FILE "slice_quota.inc"
#endif

#define RtlCopyMemory(dst, src, n) memcpy((dst), (src), (n))

/* ---------------- 假库：只记账（谁被调 / 收到了什么），返回值可注入 ---------------- */
typedef struct FAKE_LIB {
    int             calls_get;
    int             calls_set;
    stfs_quota_t    last_set;        /* 库收到的 SET 入参（**逐字节**） */
    stfs_subject_t  last_get_subj;   /* 库收到的 GET 主体 */
    stfs_status_t   set_rc;
    stfs_status_t   get_rc;
    uint64_t        used_bytes;
    uint64_t        limit_bytes;
    uint64_t        used_inodes;
    uint32_t        flags;
} FAKE_LIB;

static FAKE_LIB g_lib;

static stfs_status_t fake_get(stfs_handle_t vol, const stfs_subject_t *s, stfs_quota_t *out)
{
    (void)vol;
    g_lib.calls_get++;
    g_lib.last_get_subj = *s;
    if (g_lib.get_rc != STFS_OK) { return g_lib.get_rc; }
    memset(out, 0, sizeof(*out));
    out->struct_size = (uint32_t)sizeof(*out);
    out->subject     = *s;
    out->used_bytes  = g_lib.used_bytes;
    out->limit_bytes = g_lib.limit_bytes;
    out->used_inodes = g_lib.used_inodes;
    out->flags       = g_lib.flags;
    return STFS_OK;
}

static stfs_status_t fake_set(stfs_handle_t vol, const stfs_quota_t *q)
{
    (void)vol;
    g_lib.calls_set++;
    g_lib.last_set = *q;
    return g_lib.set_rc;
}

/* ---------------- 生产 slice 的两个依赖：诊断记账 ---------------- */
static WCHAR g_diag_last_name[32];
static ULONG g_diag_last_val;
static int   g_diag_n;
static int   g_n_set, g_n_get, g_n_hard, g_n_soft;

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
    g_diag_last_val = value;
    if (name != NULL) {
        while (name[i] != (WCHAR)0 && i < 31) { g_diag_last_name[i] = name[i]; i++; }
    }
    g_diag_last_name[i] = (WCHAR)0;
    if (wname_is(g_diag_last_name, L"QuotaSetN"))  { g_n_set++; }
    else if (wname_is(g_diag_last_name, L"QuotaGetN"))  { g_n_get++; }
    else if (wname_is(g_diag_last_name, L"QuotaHardN")) { g_n_hard++; }
    else if (wname_is(g_diag_last_name, L"QuotaSoftN")) { g_n_soft++; }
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
    g_lib.set_rc = STFS_OK;
    g_lib.get_rc = STFS_OK;
    g_diag_n = 0;
    g_n_set = g_n_get = g_n_hard = g_n_soft = 0;
    g_quota_get_n = 0;
    g_quota_set_n = 0;
    g_quota_hard_n = 0;
    g_quota_soft_n = 0;
    g_quota_set_ro_n = 0;
    g_quota_sid_native_n = 0;
}

static void fill_set(unsigned char *buf, uint32_t kind, uint32_t a, uint32_t b,
                     uint32_t flags, uint64_t limit_bytes, uint64_t limit_inodes)
{
    stfs_quota_t q;

    memset(&q, 0xA5, sizeof(q));          /* 脏底：任何字段没被填都能看出来 */
    memset(&q, 0, sizeof(q));
    q.struct_size  = (uint32_t)sizeof(q);
    q.flags        = flags;
    q.subject.kind = kind;
    q.subject.a    = a;
    q.subject.b    = b;
    q.subject.gen  = 0u;
    q.limit_bytes  = limit_bytes;
    q.limit_inodes = limit_inodes;
    q.used_bytes   = 0u;                  /* SET 的用量字段不可写（40 忽略） */
    q.used_inodes  = 0u;
    memcpy(buf, &q, sizeof(q));
}

int main(void)
{
    unsigned char buf[sizeof(stfs_quota_t)];
    stfs_quota_t  want;
    stfs_quota_t  got;
    stfs_subject_t vol_subj;
    stfs_subject_t file_subj;
    ULONG info = 0u;
    stfs_status_t rc = STFS_OK;
    NTSTATUS nt;

    memset(&vol_subj, 0, sizeof(vol_subj));
    vol_subj.kind = (uint32_t)STFS_SUBJECT_VOLUME;
    memset(&file_subj, 0, sizeof(file_subj));
    file_subj.kind = (uint32_t)STFS_SUBJECT_FILE;
    file_subj.a = 42u;
    file_subj.b = 7u;

    /* ---- S1：SET 4 KiB 硬限制 → 入参逐字节送到库，计数分类为「硬」 ---- */
    reset_all();
    fill_set(buf, (uint32_t)STFS_SUBJECT_VOLUME, 0u, 0u, 1u, 4096u, 0u);
    memcpy(&want, buf, sizeof(want));
    info = 0xDEADBEEFu;
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 1u,
                          buf, (ULONG)sizeof(buf), 0u, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_OK, "S1 SET 4 KiB 硬限制：本地无错、库回 OK");
    note(g_lib.calls_set == 1, "S1 SET 真的调了库一次（消费者不是空转）");
    note(memcmp(&g_lib.last_set, &want, sizeof(want)) == 0,
         "S1 库收到的入参**逐字节**等于调用方给的（驱动不改写 flags/subject/limit）");
    note(info == 0u, "S1 SET 的 Information = 0（SET 不产出结构体）");
    note(g_quota_set_n == 1 && g_n_set == 1, "S1 QuotaSetN = 1");
    note(g_quota_hard_n == 1 && g_n_hard == 1, "S1 QuotaHardN = 1（bit0=1 记为硬限制）");
    note(g_quota_soft_n == 0 && g_n_soft == 0, "S1 QuotaSoftN = 0");

    /* ---- S2：SET 软限制（bit0=0）→ 只记账，**不被升级成硬限制** ---- */
    reset_all();
    fill_set(buf, (uint32_t)STFS_SUBJECT_VOLUME, 0u, 0u, 0u, 4096u, 0u);
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 1u,
                          buf, (ULONG)sizeof(buf), 0u, &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_OK, "S2 SET 软限制：成功");
    note((g_lib.last_set.flags & 1u) == 0u, "S2 库收到的 flags bit0 = 0（驱动没有顺手置硬位）");
    note(g_quota_soft_n == 1 && g_n_soft == 1, "S2 QuotaSoftN = 1（只记账这一支被走到）");
    note(g_quota_hard_n == 0 && g_n_hard == 0, "S2 QuotaHardN = 0（软限制不进硬限制计数）");

    /* ---- S3：SET 被库拒（-20）→ 原码上浮、计数不涨 ---- */
    reset_all();
    g_lib.set_rc = STFS_ERR_INVALID_ARG;
    fill_set(buf, (uint32_t)STFS_SUBJECT_VOLUME, 0u, 0u, 2u, 0u, 0u);
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 1u,
                          buf, (ULONG)sizeof(buf), 0u, &info, &rc);
    note(nt == STATUS_SUCCESS, "S3 库拒不是本地线格式错（nt = SUCCESS，交 StfsWinStatus 映射）");
    note(rc == STFS_ERR_INVALID_ARG, "S3 库原码经 *out_rc 原样上浮（-20）");
    note(g_quota_set_n == 0 && g_quota_hard_n == 0 && g_quota_soft_n == 0,
         "S3 失败不记账（不假装设上了）");
    note(info == 0u, "S3 失败时 Information = 0");

    /* ---- S4：GET 出参整份写回 + subject 逐字透传 ---- */
    reset_all();
    g_lib.used_bytes = 8192u;
    g_lib.limit_bytes = 4096u;
    g_lib.used_inodes = 3u;
    g_lib.flags = 1u;
    memset(buf, 0x5A, sizeof(buf));
    memset(&want, 0, sizeof(want));
    want.struct_size = (uint32_t)sizeof(want);
    want.subject = file_subj;
    memcpy(buf, &want, sizeof(want));
    info = 0u;
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 0u,
                          buf, (ULONG)sizeof(buf), (ULONG)sizeof(buf), &info, &rc);
    memset(&got, 0, sizeof(got));
    memcpy(&got, buf, sizeof(got));
    note(nt == STATUS_SUCCESS && rc == STFS_OK, "S4 GET 成功");
    note(info == (ULONG)sizeof(stfs_quota_t), "S4 Information = 80（整份结构体）");
    note(memcmp(&g_lib.last_get_subj, &file_subj, sizeof(file_subj)) == 0,
         "S4 库收到的 subject 与入参逐字相同（file 42/7；驱动不重写 subject）");
    note(got.struct_size == (uint32_t)sizeof(got) && got.used_bytes == 8192u &&
         got.limit_bytes == 4096u && got.used_inodes == 3u && got.flags == 1u,
         "S4 出参 = 库回填的整份结构体（struct_size/used/limit/used_inodes/flags）");
    note(g_quota_get_n == 1 && g_n_get == 1, "S4 QuotaGetN = 1");

    /* ---- S5：GET 输出缓冲不足 → 先拒，库一次都不调 ---- */
    reset_all();
    memset(buf, 0x11, sizeof(buf));
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 0u,
                          buf, (ULONG)sizeof(buf), (ULONG)sizeof(buf) - 1u, &info, &rc);
    note(nt == STATUS_BUFFER_TOO_SMALL, "S5 输出缓冲 79 B ⇒ STATUS_BUFFER_TOO_SMALL");
    note(g_lib.calls_get == 0, "S5 缓冲不足时**不调库**（不拿半份结果骗调用方）");
    note(g_quota_get_n == 0, "S5 缓冲不足不计 QuotaGetN");

    /* ---- S6：入参长度不足 ---- */
    reset_all();
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 1u,
                          buf, (ULONG)sizeof(buf) - 1u, 0u, &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER, "S6 入参 79 B ⇒ STATUS_INVALID_PARAMETER");
    note(g_lib.calls_set == 0 && g_lib.calls_get == 0, "S6 入参不足两路都不调库");

    /* ---- S7：sbuf = NULL ---- */
    reset_all();
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 0u,
                          NULL, (ULONG)sizeof(buf), (ULONG)sizeof(buf), &info, &rc);
    note(nt == STATUS_INVALID_PARAMETER, "S7 sbuf = NULL ⇒ STATUS_INVALID_PARAMETER");

    /* ---- S8：库没接（函数指针 NULL）---- */
    reset_all();
    nt = StfsWinQuotaCore(NULL, NULL, (stfs_handle_t)0x1234u, 0u,
                          buf, (ULONG)sizeof(buf), (ULONG)sizeof(buf), &info, &rc);
    note(nt == STATUS_NOT_SUPPORTED, "S8 GET 槽位为空 ⇒ STATUS_NOT_SUPPORTED（不假装成功）");
    nt = StfsWinQuotaCore(NULL, NULL, (stfs_handle_t)0x1234u, 1u,
                          buf, (ULONG)sizeof(buf), 0u, &info, &rc);
    note(nt == STATUS_NOT_SUPPORTED, "S8 SET 槽位为空 ⇒ STATUS_NOT_SUPPORTED");

    /* ---- S9：METHOD_BUFFERED 的 in/out 同一块缓冲：先拷走再写输出 ---- */
    reset_all();
    g_lib.used_bytes = 4096u;
    g_lib.limit_bytes = 4096u;
    g_lib.flags = 1u;
    memset(buf, 0, sizeof(buf));
    {
        stfs_quota_t inq;

        memset(&inq, 0, sizeof(inq));
        inq.struct_size = (uint32_t)sizeof(inq);
        inq.subject.kind = (uint32_t)STFS_SUBJECT_FILE;
        inq.subject.a = 42u;
        inq.subject.b = 7u;
        inq.subject.gen = 0u;
        memcpy(buf, &inq, sizeof(inq));
    }
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 0u,
                          buf, (ULONG)sizeof(buf), (ULONG)sizeof(buf), &info, &rc);
    note(nt == STATUS_SUCCESS && g_lib.calls_get == 1,
         "S9 别名缓冲下 GET 成功调用一次（说明输入在写输出之前已被整份拷走）");
    note(g_lib.last_get_subj.kind == (uint32_t)STFS_SUBJECT_FILE &&
         g_lib.last_get_subj.a == 42u && g_lib.last_get_subj.b == 7u,
         "S9 库收到的 subject = 调用方给的文件主体 42/7（没被输出缓冲覆盖后读坏）");

    /* ---- S10：GET 被库拒（-3）→ 原码上浮、计数不涨 ---- */
    reset_all();
    g_lib.get_rc = STFS_ERR_NOT_FOUND;
    memset(buf, 0, sizeof(buf));
    nt = StfsWinQuotaCore(fake_get, fake_set, (stfs_handle_t)0x1234u, 0u,
                          buf, (ULONG)sizeof(buf), (ULONG)sizeof(buf), &info, &rc);
    note(nt == STATUS_SUCCESS && rc == STFS_ERR_NOT_FOUND,
         "S10 库回 -3 时原码上浮（NT 状态由 StfsWinStatus 统一映射）");
    note(g_quota_get_n == 0 && info == 0u,
         "S10 被拒的 GET 不计 QuotaGetN、Information = 0");

    printf("RESULT: %s checks=%d failed=%d\n",
           (g_failed == 0) ? "PASS" : "FAIL", g_checks, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
