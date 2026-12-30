/*
 * uStfs.c — StFS 的 Windows「格式化引擎」薄 provider（uStfs.dll）
 * ============================================================================
 * 角色：Windows 的格式化链路是
 *   format.com / Format-Volume → fmifs.dll!FormatEx → ulib.dll → 载入 u<FS>.dll
 *   → 调该引擎的 Format/FormatEx。
 * 接口契约（见 README §1）：系统自带的同类格式化提供程序
 * 的**平坦 C 导出**都含 Format / FormatEx / Chkdsk / ChkdskEx / Recover / Extend /
 * GetFilesystemInformation / GetFsFormatOptions；fmifs.dll 与 ifsutil.dll 都引用 ulib.dll。
 * 所以本 DLL 只提供同名导出，**不含任何格式化逻辑**。
 *
 * 铁律：
 *   ① 薄壳：真正的格式化 = 复用 tools/d0_mkfs.c 的既有实现（unity 包含，零复制）；
 *   ② 参数/失败如实：不认识的入参一律拒绝并给可读错误码；不假装成功；
 *   ③ 进度只报**真实事件**（开始 0% / 成功 100%），不编造中间百分比；
 *   ④ 协议不确定处集中在本文件顶部一处，并如实记录（README §2）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- 复用宿主 mkfs：unity 包含工具源 -------------------------------------
 * 为什么不复制一份格式化流程：d0_mkfs.c 里的 mk_open_base/mk_attach_offset/
 * mk_alloc_scratch/mk_bind_meta/mk_format 就是**唯一**的实现。这里只把它当库用，
 * 一行逻辑都不重写；工具侧若改签名，本文件编译即失败（宁可硬红，不要静默漂移）。
 * 只把 main 改名，避免 DLL 里出现第二个 main。 */
#define main d0_mkfs_tool_main_unused
#include "../tools/d0_mkfs.c"
#undef main

/* ---- 协议声明点（唯一不确定处；见 README §2 的不确定性清单） ------------- */
typedef unsigned char USTFS_BOOLEAN;
typedef USTFS_BOOLEAN (__stdcall *PFMIFSCALLBACK)(unsigned long PacketType, unsigned long PacketLength, void *PacketData);

/* 回调命令码：公开 fmifs 语义里 PROGRESS=0，ActionInfo 指向
 * { unsigned long PercentCompleted; ... }。**值未经本地确证**（本机 SDK 无 fmifs.h），
 * 故只在「开始/成功」两个真实时刻用 0/100，且可用 -DUSTFS_CB_PROGRESS=n 改。 */
#ifndef USTFS_CB_PROGRESS
#define USTFS_CB_PROGRESS 0ul
#endif
typedef struct uStfsPercent { unsigned long PercentCompleted; } uStfsPercent;
typedef struct uStfsFinished { USTFS_BOOLEAN Success; } uStfsFinished;
enum { USTFS_PACKET_PERCENT = 0ul, USTFS_PACKET_FINISHED = 11ul };

/* 返回值语义：BOOLEAN（非 0 = 成功）。格式化入口的契约是"成功/失败"，不是 NTSTATUS；
 * 不存在第二种返回语义的编译变体（历史变体已删除，避免“编出另一种语义”被误用）。 */
typedef USTFS_BOOLEAN USTFS_RET;
#define USTFS_RET_OK 1u
#define USTFS_RET_FAIL(r) ((USTFS_RET)0u)

/* 错误码（自带，便于单元测试与现场诊断；不复用 NTSTATUS，避免与真实值混淆） */
enum {
    USTFS_OK = 0,
    USTFS_E_ARG = 1,          /* 入参非法（根路径/FS 名/标签） */
    USTFS_E_FSNAME = 2,       /* FileSystemName 不是 StFS */
    USTFS_E_OPEN = 3,         /* 打不开卷/介质 */
    USTFS_E_CAPACITY = 4,     /* 容量探测失败 */
    USTFS_E_ATTACH = 5,       /* 偏移/几何判据不通过（簇大小等） */
    USTFS_E_SCRATCH = 6,      /* 工作区分配失败 */
    USTFS_E_FORMAT = 7,       /* 共享 mkfs 返回失败 */
    USTFS_E_UNSUPPORTED = 8   /* chkdsk 等本版不做 */
};

static long g_ustfs_last_error = USTFS_OK;
static char g_ustfs_last_text[256];
/* ★真机自证（不是测试专用）：arg2 是 MESSAGE 对象还是野指针，必须留下可判读数。
 *   MsgVtOk=1 表示 vptr/vtable[+0x20] 校验通过；0 表示校验失败并已跳过回调。
 *   MsgDispN = 实际虚调用次数；MsgSkip = 因校验失败跳过次数。
 *   判据：真机“走对象路径”必须 MsgVtOk=1 且 MsgDispN≥1 —— 仅“格式化成功”不算数。 */
static volatile LONG g_ustfs_msg_vtok = 0;
static volatile LONG g_ustfs_msg_disp_n = 0;
static volatile LONG g_ustfs_msg_skip = 0;

static void ustfs_set_error(long code, const char *what)
{
    g_ustfs_last_error = code;
    snprintf(g_ustfs_last_text, sizeof(g_ustfs_last_text), "%s", what ? what : "");
}

/* ---- 现场追踪（默认关；USTFS_TRACE=1 打开）---------------------------------
 * 为什么需要：A4 现场 format.com 在"正在快速格式化"之后以 0xC0000005 结束，
 *   而本 DLL 自己没有任何可回读的落点 —— 没有日志时只能猜是"我们崩"还是
 *   "format.com/fmifs 在我们返回之后崩"。本函数在每个阶段追加一行到
 *   %TEMP%\uStfs-trace.log（每次调用 6~10 行，不轮转、不阻塞），
 *   下一轮 VM 跑完看最后一行就知道崩在哪一侧。
 * 纪律：**纯诊断**，不改变返回值/盘上字节；环境变量未设或文件打不开 ⇒ 静默跳过。 */
static void ustfs_trace(const char *stage)
{
    WCHAR tmp[MAX_PATH + 32];
    WCHAR *p;
    DWORD n;
    HANDLE h;
    DWORD wrote = 0;
    char line[320];
    int len;

    if (stage == NULL) { return; }
    n = GetEnvironmentVariableW(L"USTFS_TRACE", NULL, 0);
    if (n == 0u) { return; }                       /* 默认关 */
    n = GetTempPathW((DWORD)MAX_PATH, tmp);
    if (n == 0u || n >= (DWORD)MAX_PATH) { return; }
    p = tmp + n;
    if (p > tmp && p[-1] != L'\\') { *p++ = L'\\'; }
    /* 后缀固定，长度可证不越界（GetTempPathW 上限 MAX_PATH）。 */
    {
        static const WCHAR suffix[] = L"uStfs-trace.log";
        ULONG i;
        for (i = 0u; suffix[i] != L'\0' && (ULONG)(p - tmp) + i + 1u < (ULONG)(MAX_PATH + 32); i++) {
            p[i] = suffix[i];
        }
        p[i] = L'\0';
    }
    h = CreateFileW(tmp, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { return; }
    len = snprintf(line, sizeof(line), "tick=%llu stage=%s lasterr=%ld\r\n",
                   (unsigned long long)GetTickCount64(), stage, g_ustfs_last_error);
    if (len > 0) { (void)WriteFile(h, line, (DWORD)len, &wrote, NULL); }
    (void)CloseHandle(h);
}

/* 只读诊断：给单元测试/VM 现场用，不影响协议 */
__declspec(dllexport) long __stdcall UStfsLastError(void) { return g_ustfs_last_error; }
__declspec(dllexport) const char * __stdcall UStfsLastErrorText(void) { return g_ustfs_last_text; }
/* 真机可读的 ABI 自证串（不是测试专用）：除了 mkfs 口径，还带 MESSAGE 路径三计数。
 * 校验方式（尽力而为，标注清楚）：
 *   ① 指针可读：IsBadReadPtr(对象, 0x28) / IsBadReadPtr(vtable, 0x28)；
 *   ② 槽位可执行：VirtualQuery(vtable+0x20) 的 Protect 含 PAGE_EXECUTE*；
 *   ③ 误判后果：假阳性（垃圾恰好落在可执行页）⇒ 会按虚调用跳过去，可能 AV；
 *      假阴性 ⇒ 跳过回调（MsgVtOk=0/MsgSkip++），格式化继续，不崩。
 *   —— 所以 MsgVtOk=1 只证明“通过了上述两项检查并调用过”，不是密码学级证明。 */
__declspec(dllexport) const char * __stdcall UStfsAbiInfo(void)
{
    static char info[192];
    snprintf(info, sizeof(info),
             "ret=VOID cb=MESSAGE mkfs=d0_mkfs(unity) MsgVtOk=%ld MsgDispN=%ld MsgSkip=%ld",
             (long)InterlockedCompareExchange(&g_ustfs_msg_vtok, 0, 0),
             (long)InterlockedCompareExchange(&g_ustfs_msg_disp_n, 0, 0),
             (long)InterlockedCompareExchange(&g_ustfs_msg_skip, 0, 0));
    return info;
}

/* --- 小工具：UTF-16 → UTF-8（标签/路径用；失败即拒绝，不猜） --- */
static int ustfs_w2u8(const wchar_t *in, char *out, size_t cap)
{
    int n;
    if (in == NULL || out == NULL || cap == 0) { return 0; }
    n = WideCharToMultiByte(CP_UTF8, 0, in, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) { return 0; }
    out[cap - 1] = '\0';
    return 1;
}

/* --- 小工具：DriveRoot("X:\" / "\\?\Volume{...}\" / "\\.\X:") → 设备路径 --- */
static int ustfs_device_path(const wchar_t *root, char *out, size_t cap)
{
    char utf8[512];
    if (root == NULL || root[0] == L'\0') { return 0; }
    if (root[0] == L'\\' && root[1] == L'\\' && (root[2] == L'.' || root[2] == L'?')) {
        if (!ustfs_w2u8(root, utf8, sizeof(utf8))) { return 0; }
        snprintf(out, cap, "%s", utf8);
        return 1;
    }
    if (root[0] == L'\\' && root[1] == L'?' && root[2] == L'?' && root[3] == L'\\') {
        /* \??\Volume{...} → \\?\Volume{...}（剥 NT 前缀，用户态可打开） */
        if (root[4] == L'\0' || !ustfs_w2u8(root + 4, utf8, sizeof(utf8))) { return 0; }
        snprintf(out, cap, "\\\\?\\%s", utf8);
        return 1;
    }
    if (root[0] == L'\\' && root[1] == L'D') {   /* \Device\... → \\?\GLOBALROOT\Device\... */
        if (!ustfs_w2u8(root, utf8, sizeof(utf8))) { return 0; }
        snprintf(out, cap, "\\\\?\\GLOBALROOT%s", utf8);
        return 1;
    }
    if (root[1] == L':') {                     /* "X:\" → "\\.\X:" */
        snprintf(out, cap, "\\\\.\\%c:", (char)root[0]);
        return 1;
    }
    return 0;                                   /* 其它形状：拒绝，不猜 */
}

static int ustfs_cb_is_code(const void *p);   /* 防御层：原型在导出段，见后 */

static void ustfs_progress(PFMIFSCALLBACK cb, unsigned long pct)
{
    uStfsPercent p;
    if (!ustfs_cb_is_code((const void *)cb)) { return; }   /* Windows 上可能是 MESSAGE 对象 */
    memset(&p, 0, sizeof(p));
    p.PercentCompleted = pct;
    (void)cb(USTFS_PACKET_PERCENT, (unsigned long)sizeof(p), &p);
}

/* --- 真正的格式化：一律走共享 mkfs（不复制任何格式化逻辑） --- */
static USTFS_RET ustfs_format_common(const wchar_t *drive_root, const wchar_t *fs_name,
                                     const wchar_t *label, unsigned long cluster_size,
                                     PFMIFSCALLBACK cb)
{
    mk_medium_t m;
    mk_vol_t v;
    d0_format_result_t out;
    char devpath[512];
    char label_u8[64];
    char fs_u8[32];
    uint64_t secs = 0;
    uint32_t cluster;
    stfs_status_t rc;

    g_ustfs_last_error = USTFS_OK;
    ustfs_trace("format-common");

    /* ① 入参校验（不碰任何介质） */
    if (drive_root == NULL || fs_name == NULL) {
        ustfs_set_error(USTFS_E_ARG, "drive_root/file_system_name is NULL");
        return USTFS_RET_FAIL(USTFS_E_ARG);
    }
    if (!ustfs_w2u8(fs_name, fs_u8, sizeof(fs_u8))) {
        ustfs_set_error(USTFS_E_ARG, "file_system_name not convertible");
        return USTFS_RET_FAIL(USTFS_E_ARG);
    }
    if (_stricmp(fs_u8, "StFS") != 0) {   /* mingw/gcc 亦有 _stricmp */
        ustfs_set_error(USTFS_E_FSNAME, "file_system_name is not StFS");
        return USTFS_RET_FAIL(USTFS_E_FSNAME);
    }
    if (!ustfs_device_path(drive_root, devpath, sizeof(devpath))) {
        ustfs_set_error(USTFS_E_ARG, "drive_root shape not understood");
        ustfs_trace("root-shape-fail");
        return USTFS_RET_FAIL(USTFS_E_ARG);
    }
    ustfs_trace("root-shape-ok");
    if (label != NULL && label[0] != L'\0') {
        if (!ustfs_w2u8(label, label_u8, sizeof(label_u8))) {
            ustfs_set_error(USTFS_E_ARG, "label not convertible");
            return USTFS_RET_FAIL(USTFS_E_ARG);
        }
    } else {
        snprintf(label_u8, sizeof(label_u8), "%s", "StFS-VOL");
    }
    cluster = (cluster_size != 0ul) ? (uint32_t)cluster_size : (uint32_t)MK_DEFAULT_CLUSTER;

    memset(&m, 0, sizeof(m));
    m.tag = "fmifs-volume";
    m.path = devpath;
    m.disk_no = 0u;
    m.is_phys = 0;
    m.allow_device = 1;   /* provider 的合法入参就是卷（\\\\.\\X:），不是 D0 的 --image 场景 */
    memset(&v, 0, sizeof(v));
    /* d0_mkfs sets this before mk_open_base; the provider must do the same so
     * mk_attach_offset validates the requested geometry against the cluster. */
    v.cluster_size = cluster;

    ustfs_progress(cb, 0ul);          /* 真实事件①：开始（不编造中间进度） */

    /* ② 打开卷 + 几何（全部经共享实现的既有判据） */
    rc = mk_open_base(&v, &m);
    if (rc != STFS_OK) {
        ustfs_set_error(USTFS_E_OPEN, "open volume failed");
        ustfs_trace("open-fail");
        return USTFS_RET_FAIL(USTFS_E_OPEN);
    }
    ustfs_trace("open-ok");
    if (v.base.capacity_sectors == NULL || v.base.capacity_sectors(&v.base, &secs) != STFS_OK || secs == 0u) {
        mk_release(&v);
        ustfs_set_error(USTFS_E_CAPACITY, "capacity probe failed");
        ustfs_trace("capacity-fail");
        return USTFS_RET_FAIL(USTFS_E_CAPACITY);
    }
    ustfs_trace("capacity-ok");
    rc = mk_attach_offset(&v, 0u, secs);
    if (rc != STFS_OK) {
        mk_release(&v);
        ustfs_set_error(USTFS_E_ATTACH, "geometry/attach check failed");
        ustfs_trace("attach-fail");
        return USTFS_RET_FAIL(USTFS_E_ATTACH);
    }
    ustfs_trace("attach-ok");
    rc = mk_alloc_scratch(&v);
    if (rc != STFS_OK) {
        mk_release(&v);
        ustfs_set_error(USTFS_E_SCRATCH, "scratch alloc failed");
        ustfs_trace("scratch-fail");
        return USTFS_RET_FAIL(USTFS_E_SCRATCH);
    }
    ustfs_trace("scratch-ok");
    mk_bind_meta(&v);

    /* ③ 共享 mkfs（d0_format_volume + 根日志区首建，全在 mk_format 里） */
    memset(&out, 0, sizeof(out));
    ustfs_trace("mk_format-enter");
    rc = mk_format(&v, label_u8, cluster, &out);
    mk_release(&v);
    if (rc != STFS_OK) {
        ustfs_set_error(USTFS_E_FORMAT, "shared mkfs failed");
        ustfs_trace("mk_format-fail");
        return USTFS_RET_FAIL(USTFS_E_FORMAT);
    }
    ustfs_trace("mk_format-ok");

    ustfs_progress(cb, 100ul);        /* 真实事件②：成功 */
    g_ustfs_last_error = USTFS_OK;
    return USTFS_RET_OK;
}

/* ---- 导出：与系统自带同类提供程序的平坦 C 导出同名 ------------------------ */
/* 真实 fmifs/ulib ABI 防御层（SPEC §4/§5.1）：
 *   ① 传入的字符串机构可能是 UNICODE_STRING、Windows 私有 DSTRING，或本地自测用的裸 PWCHAR；
 *   ② 回调在真实 Windows 上是 MESSAGE 对象而不是函数指针。
 * 纪律：任何入口第一行都不解引用传入指针；先证明可读/可执行，再使用。 */
static int ustfs_mem_ok(const void *p, size_t n)
{
    if (p == NULL || n == 0u) { return 0; }
    return IsBadReadPtr(p, (UINT_PTR)n) ? 0 : 1;
}

static int ustfs_cb_is_code(const void *p)
{
    MEMORY_BASIC_INFORMATION mbi;
    DWORD prot;
    if (!ustfs_mem_ok(p, 1u)) { return 0; }
    if (VirtualQuery(p, &mbi, sizeof(mbi)) == 0u) { return 0; }
    prot = (DWORD)mbi.Protect;
    return (prot & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ? 1 : 0;
}

static int ustfs_path_like(const WCHAR *w)
{
    if (w == NULL) { return 0; }
    /* 真实调用方给的是设备/卷路径：??Volume{...}、DeviceHarddiskVolumeX、DosDevicesX:、X: 都合法。
     * 只认“以反斜杠开头”或“盘符冒号”，不猜内容（后续 open 失败会如实报错）。 */
    if (w[0] == L'\\') { return 1; }
    if (w[1] == L':') { return 1; }
    return 0;
}

/* 安全宽串拷贝：逐字符确认可读（IsBadReadPtr），最多 cch 个 WCHAR，返回 1=成功且有 NUL。 */
static int ustfs_safe_wcopy(const WCHAR *src, WCHAR *dst, size_t cch)
{
    size_t i;
    if (src == NULL || dst == NULL || cch == 0u) { return 0; }
    for (i = 0u; i + 1u < cch; i++) {
        if (IsBadReadPtr(src + i, sizeof(WCHAR))) { return 0; }
        dst[i] = src[i];
        if (dst[i] == L'\0') { return 1; }
    }
    dst[cch - 1u] = L'\0';
    return 1;
}

/* 四态解码：WSTRING(vtable) -> UNICODE_STRING -> DSTRING -> 裸 PWCHAR；只接受"像路径"的结果。
 * 接口契约：Format 入口的 arg1 是 WSTRING*（+0x00 对象头、+0x10 Buffer、+0x18 Length 字符数）。 */
static int ustfs_pick_wstr(const void *p, WCHAR *out, size_t cch)
{
    if (ustfs_mem_ok(p, 0x20u)) {
        const void *vt = *(const void * const *)p;
        if (ustfs_mem_ok(vt, 8u)) {
            /* 形状明确是契约结构：长度/缓冲非法时**直接拒绝**，不再落到兼容分支
             * （否则“超长/空串”会被 DSTRING 兼容路径误收，等于放宽契约）。 */
            const WCHAR *buf = *(const WCHAR * const *)((const char *)p + 0x10);
            ULONG len = *(const ULONG *)((const char *)p + 0x18);
            if (len == 0u || len >= (ULONG)cch ||
                !ustfs_mem_ok(buf, (size_t)len * sizeof(WCHAR))) {
                return 0;
            }
            memcpy(out, buf, (size_t)len * sizeof(WCHAR));
            out[len] = L'\0';
            return ustfs_path_like(out) ? 1 : 0;
        }
    }
    if (ustfs_mem_ok(p, 16u)) {
        USHORT len = *(const USHORT *)p;
        USHORT max = *(const USHORT *)((const char *)p + 2);
        const WCHAR *buf = *(const WCHAR * const *)((const char *)p + 8);
        if (len >= 2u && (len & 1u) == 0u && len <= max && (size_t)len < cch * sizeof(WCHAR) &&
            ustfs_mem_ok(buf, len)) {
            memcpy(out, buf, (size_t)len);
            out[len / sizeof(WCHAR)] = L'\0';
            if (ustfs_path_like(out)) { return 1; }
        }
    }
    if (ustfs_mem_ok(p, 24u)) {                           /* DSTRING 近似布局 */
        const WCHAR *s = *(const WCHAR * const *)((const char *)p + 16);
        if (ustfs_safe_wcopy(s, out, cch) && ustfs_path_like(out)) { return 1; }
    }
    if (ustfs_safe_wcopy((const WCHAR *)p, out, cch) && ustfs_path_like(out)) { return 1; }
    return 0;
}

/* OPTIONS 取证：指针值 + 前 0x20 字节十六进制 + 相邻两页保护属性（判断是否“结构体比 0x20 短/跨页”）。 */
static void ustfs_trace_opts(const void *opts)
{
    char line[300];
    int n = 0;
    unsigned i;
    MEMORY_BASIC_INFORMATION m0;
    MEMORY_BASIC_INFORMATION m1;
    unsigned long p0 = 0ul;
    unsigned long p1 = 0ul;
    const unsigned char *b = (const unsigned char *)opts;

    n += snprintf(line + n, sizeof(line) - (size_t)n, "opts=%p", opts);
    if (opts != NULL && ustfs_mem_ok(opts, 1u)) {
        n += snprintf(line + n, sizeof(line) - (size_t)n, " hex=");
        for (i = 0u; i < 0x20u && n < (int)sizeof(line) - 4; i++) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, "%02x", b[i]);
        }
    } else {
        n += snprintf(line + n, sizeof(line) - (size_t)n, " hex=unreadable");
    }
    if (opts != NULL) {
        if (VirtualQuery(opts, &m0, sizeof(m0)) != 0u) { p0 = (unsigned long)m0.Protect; }
        if (VirtualQuery((const char *)opts + 0x1000, &m1, sizeof(m1)) != 0u) { p1 = (unsigned long)m1.Protect; }
    }
    n += snprintf(line + n, sizeof(line) - (size_t)n, " prot0=%lx prot1=%lx", p0, p1);
    ustfs_trace(line);
}

/* 接口契约：格式化服务的进度/错误通知通过**对象**传递（不是函数指针）。
 * 判据（接口契约）：对象首 qword 为对象头，其 +0x20 槽位应为可调用的显示方法。
 * 纪律：裸函数指针若恰好形似对象，也必须拒绝调用（用例锁死「不得 call arg2」）。 */
static int ustfs_is_message_obj(const void *p)
{
    const void *vt;
    const void *fn;
    if (!ustfs_mem_ok(p, 0x28u)) { return 0; }
    vt = *(const void * const *)p;
    if (!ustfs_mem_ok(vt, 0x28u)) { return 0; }
    fn = *(const void * const *)((const char *)vt + 0x20);
    return ustfs_cb_is_code(fn);
}

typedef USTFS_BOOLEAN (__stdcall *USTFS_MSG_DISPLAY)(void *self, unsigned long a, unsigned long b, unsigned long c);

static void ustfs_message_display(void *obj)
{
    const void *vt;
    const void *fn;
    if (!ustfs_is_message_obj(obj)) {
        /* 校验失败 = 不是对象（如 0x1 / 裸函数指针）：**跳过回调**，不影响格式化结果。
         * 这里绝不试调、也绝不伪造对象；只留下 MsgVtOk=0 + MsgSkip 供真机判读。 */
        (void)InterlockedExchange(&g_ustfs_msg_vtok, 0);
        (void)InterlockedIncrement(&g_ustfs_msg_skip);
        ustfs_trace("message-skip");
        return;
    }
    vt = *(const void * const *)obj;
    fn = *(const void * const *)((const char *)vt + 0x20);
    (void)InterlockedExchange(&g_ustfs_msg_vtok, 1);
    ustfs_trace("before-message-display");
    (void)((USTFS_MSG_DISPLAY)fn)(obj, 0ul, 0ul, 0ul);
    (void)InterlockedIncrement(&g_ustfs_msg_disp_n);
    ustfs_trace("after-message-display");
}

/* 每次 Format 结束把三计数写进 trace 尾行：真机报告靠 ustfs_trace_last8 就能自证
 * “走了 MESSAGE 对象路径”（MsgVtOk=1 且 MsgDispN>=1），不必只信“格式化成功”。 */
static void ustfs_msg_trace_summary(void)
{
    char line[96];
    snprintf(line, sizeof(line), "MsgVtOk=%ld MsgDispN=%ld MsgSkip=%ld",
             (long)InterlockedCompareExchange(&g_ustfs_msg_vtok, 0, 0),
             (long)InterlockedCompareExchange(&g_ustfs_msg_disp_n, 0, 0),
             (long)InterlockedCompareExchange(&g_ustfs_msg_skip, 0, 0));
    ustfs_trace(line);
}

/* 完成包：成功/失败都发 FINISHED（值在 Success），并且只在回调**可执行**时调用。 */
static void ustfs_finish_bool(int ok, PFMIFSCALLBACK cb)
{
    uStfsFinished fin;

    if (!ustfs_cb_is_code((const void *)cb)) { return; }
    fin.Success = ok ? (USTFS_BOOLEAN)1u : (USTFS_BOOLEAN)0u;
    ustfs_trace(ok ? "before-finished-cb" : "before-finished-false");
    (void)cb(USTFS_PACKET_FINISHED, (unsigned long)sizeof(fin), &fin);
    ustfs_trace("after-finished-cb");
}

/* ---- 真实 provider 入口（SPEC §1.1/§2）--------------------------------------
 * u<FS>.dll!Format = PULIB_FORMAT：7 参、返回 BOOLEAN；调用方是 fmifs/ulib，不是 format.com。
 * 旧实现把第 3 参当 fs_name 读，真实是 QuickFormat(=1) ⇒ 解引用 0x1 ⇒ 0xC0000005（A4 现场）。
 * 纪律：任何指针先证可读/可执行再解引用；完成必须发 FINISHED（否则调用方挂等）。 */
/* ---- 入口：FormatEx 是主入口；Format 是兼容薄封装（同一实现）。 ----------------
 * 接口契约：FormatEx(WSTRING* root, MESSAGE* msg, OPTIONS* opts, ULONG flags) -> BOOLEAN。
 *   OPTIONS：+0x00 BYTE 种类(0/1/2)、+0x04 BYTE 标志、+0x10 DWORD 簇大小(0=默认)、
 *            +0x18 DWORD 媒体/容量类。未公开区域的偏移一律不猜、不读。
 * 纪律：任何指针先证可读再解引用；msg 只按对象用（虚表 +0x20），绝不当函数指针 call。 */
__declspec(dllexport) BOOLEAN __stdcall FormatEx(void *drive_root, void *msg, void *opts,
                                                 unsigned long flags)
{
    WCHAR rootbuf[520];
    unsigned long cluster;
    unsigned char kind;
    unsigned char oflags;
    USTFS_RET result;

    (void)flags;
    ustfs_trace("FormatEx-enter");
    if (!ustfs_pick_wstr(drive_root, rootbuf, 520u)) {
        ustfs_set_error(USTFS_E_ARG, "DriveRoot not decodable (WSTRING/UNICODE/DSTRING/raw)");
        ustfs_trace("root-undecodable");
        ustfs_message_display(msg);
        return (BOOLEAN)0;
    }
    /* 分段读取：我们真正需要的只有 cluster；其它字段记录即可。
     * 任一字段不可读 ⇒ 该字段用默认值，**绝不因此拒绝**（曾因“要求整块 0x20 可读”误拒合法入参）。 */
    kind = 1u;
    oflags = 0u;
    cluster = 0u;
    ustfs_trace_opts(opts);
    if (opts != NULL) {
        if (ustfs_mem_ok(opts, 1u)) { kind = *(const unsigned char *)opts; }
        if (ustfs_mem_ok((const char *)opts + 4, 1u)) { oflags = *(const unsigned char *)((const char *)opts + 4); }
        if (ustfs_mem_ok((const char *)opts + 0x10, sizeof(unsigned long))) {
            cluster = *(const unsigned long *)((const char *)opts + 0x10);
        } else {
            ustfs_trace("opts-cluster-missing");
        }
    }
    /* 四种 kind（0/1/2/未知）本身都应能格式化：真实调用方只传 MESSAGE 对象，
     * 我们按对象形状判真伪。旧 fs_name 形态没有对象、且把 "StFS" 首字节(0x53)落在种类槽位
     * —— 只有"既非对象又 kind 越界"才拒；其余一律放行（不因未知 class 失败）。 */
    if (!ustfs_is_message_obj(msg) && kind > 2u) {
        ustfs_set_error(USTFS_E_ARG, "OPTIONS/msg shape not recognized (legacy shape rejected)");
        ustfs_trace("opts-legacy-shape");
        return (BOOLEAN)0;
    }
    (void)oflags;
    if (cluster == 0u) { cluster = (unsigned long)MK_DEFAULT_CLUSTER; }
    /* 主入口不带 Label（在 OPTIONS 未公开区域）：用默认卷标，不读未知偏移。 */
    result = ustfs_format_common(rootbuf, L"StFS", NULL, cluster, NULL);
    ustfs_message_display(msg);
    ustfs_msg_trace_summary();
    ustfs_trace("FormatEx-return");
    return (result == USTFS_RET_OK) ? (BOOLEAN)1u : (BOOLEAN)0u;
}

/* 兼容薄封装：Format(root, msg, quick, backward, media, label, cluster) -> 组 OPTIONS 转主入口。 */
__declspec(dllexport) BOOLEAN __stdcall Format(void *drive_root, void *msg,
                                               USTFS_BOOLEAN quick_format,
                                               USTFS_BOOLEAN backward_compatible,
                                               unsigned long media_type, void *label,
                                               unsigned long cluster_size)
{
    unsigned char opts[0x20];

    (void)quick_format;
    (void)label;                 /* label 槽位不进入主入口（OPTIONS 未公开区不猜） */
    memset(opts, 0, sizeof(opts));
    opts[0] = 1u;                /* 种类：整卷 */
    opts[4] = backward_compatible ? 2u : 0u;
    memcpy(opts + 0x10, &cluster_size, sizeof(cluster_size));
    memcpy(opts + 0x18, &media_type, sizeof(media_type));
    return FormatEx(drive_root, msg, opts, 0ul);
}

/* chkdsk 本版不做：如实拒绝；先发 FINISHED(FALSE) 再返回（否则调用方挂等）。 */
__declspec(dllexport) BOOLEAN __stdcall Chkdsk(void *drive_root, PFMIFSCALLBACK cb,
                                               USTFS_BOOLEAN fix_errors, USTFS_BOOLEAN verbose,
                                               USTFS_BOOLEAN only_if_dirty, USTFS_BOOLEAN scan_drive,
                                               void *p1, void *p2, void *p3, void *p4,
                                               unsigned long *exit_status)
{
    (void)drive_root; (void)fix_errors; (void)verbose; (void)only_if_dirty; (void)scan_drive;
    (void)p1; (void)p2; (void)p3; (void)p4; (void)exit_status;
    /* 不写 exit_status：旧调用方可能把任意指针放在这个槽位（老 ABI 测试就是），
     * 写它等于替调用方解引用未知指针 —— 只发 FINISHED(FALSE)，让调用方自己判失败。 */
    ustfs_set_error(USTFS_E_UNSUPPORTED, "chkdsk not implemented in this provider");
    ustfs_finish_bool(0, cb);
    return (BOOLEAN)0;
}

__declspec(dllexport) BOOLEAN __stdcall ChkdskEx(void *drive_root, PFMIFSCALLBACK cb,
                                                 USTFS_BOOLEAN fix_errors, void *param,
                                                 unsigned long *exit_status)
{
    (void)drive_root; (void)fix_errors; (void)param; (void)exit_status;
    ustfs_set_error(USTFS_E_UNSUPPORTED, "chkdskex not implemented in this provider");
    ustfs_finish_bool(0, cb);
    return (BOOLEAN)0;
}

__declspec(dllexport) BOOLEAN __stdcall Extend(void *drive_root, USTFS_BOOLEAN verify,
                                               PFMIFSCALLBACK cb)
{
    (void)drive_root; (void)verify;
    ustfs_set_error(USTFS_E_UNSUPPORTED, "extend not implemented in this provider");
    ustfs_finish_bool(0, cb);
    return (BOOLEAN)0;
}

/* ---- 同类提供程序存在的其它导出：契约未公开者一律 FALSE 桩（不写假成功/半填结构）---- */
__declspec(dllexport) BOOLEAN __stdcall Recover(void *drive_root, PFMIFSCALLBACK cb,
                                                unsigned long flags)
{
    (void)drive_root; (void)flags;
    ustfs_set_error(USTFS_E_UNSUPPORTED, "recover not implemented in this provider");
    ustfs_finish_bool(0, cb);
    return (BOOLEAN)0;
}

__declspec(dllexport) BOOLEAN __stdcall GetFilesystemInformation(void *drive_root, void *out_name,
                                                                 void *out_major, void *out_minor)
{
    (void)drive_root; (void)out_name; (void)out_major; (void)out_minor;
    return (BOOLEAN)0;    /* FALSE = 不支持该查询；调用方降级 */
}

__declspec(dllexport) BOOLEAN __stdcall GetFsFormatOptions(void *drive_root, void *out_options)
{
    (void)drive_root; (void)out_options;
    return (BOOLEAN)0;    /* FALSE = 无额外选项；调用方用默认 */
}
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst; (void)reason; (void)reserved;
    return TRUE;
}
