/* stfs_boot_svc_core.h —— 服务壳里「能在用户态验」的那部分纯逻辑：不碰 SCM、不起子进程、不写日志。
 *
 * 为什么单独抽一个头：真服务行为（SCM 握手、STOP 控制、服务寿命）在用户态测不了，
 *   但「命令从哪来」「脚本怎么交给 CreateProcess」「怎么认自己那条服务键」全是纯字符串判定。
 *   自检程序 include 的就是这一份实现（不是副本），所以测的是装上去跑的那段代码。
 *
 * 为什么连字符串/格式化都自己写（不用 CRT）：
 *   2026-12-09 客机实测 0xc000001d STATUS_ILLEGAL_INSTRUCTION，故障偏移 0x3fc6 落在一台
 *   「不支持 AVX」的 CPU 上执行 `vmovups xmm0,[rdx]`（VEX 前缀即可法指令）。根因是编译目标
 *   CPU 按宿主选了 AVX2；但 MSVC 的静态 CRT 里本身也带 AVX 分发代码（实测裸 main 都有 105 条
 *   VEX 指令），所以「导入表干净」不等于「反汇编干净」。结论：不引 CRT，指令集就只剩 x64 基线 SSE2。
 *
 * 纪律：这里只做决定，不做动作；任何 RegOpen/RegQuery 的失败都收敛成 FALSE，由调用方决定下一步。
 */
#ifndef STFS_BOOT_SVC_CORE_H
#define STFS_BOOT_SVC_CORE_H

#include <windows.h>
#include <stdarg.h>

/* 什么也不配置时的兜底命令（镜像里 boot_e2e.cmd 就在这）。只有在 Parameters\UseDefault=1 时才用。 */
#define SVC_DEFAULT_COMMAND L"C:\\stfs\\boot_e2e.cmd"
/* ImagePath 反查不到自身服务时用的默认服务名（sc create 默认用这个名字）。 */
#define SVC_DEFAULT_NAME    L"stfsboot"

/* ---------------- 极小的宽字符工具（不依赖 CRT，因此不会带进 AVX 分发代码） ---------------- */

static size_t w_len(const WCHAR *s)
{
    size_t n = 0;
    if (s) while (s[n]) n++;
    return n;
}

static void w_catc(WCHAR *d, size_t cap, WCHAR c)
{
    size_t n;
    if (!d || !cap) return;
    n = w_len(d);
    if (n + 1 >= cap) return;
    d[n] = c;
    d[n + 1] = 0;
}

static void w_cat(WCHAR *d, size_t cap, const WCHAR *s)
{
    if (!s) return;
    for (; *s; s++) w_catc(d, cap, *s);
}

/* 追加十进制/十六进制数；width>0 表示零填充到该宽度。 */
static void w_putu(WCHAR *d, size_t cap, unsigned long v, int width, int hex)
{
    static const WCHAR digits[] = L"0123456789abcdef";
    WCHAR tmp[24];
    int n = 0;
    unsigned long base = hex ? 16 : 10;
    do {
        tmp[n++] = digits[v % base];
        v /= base;
    } while (v && n < 24);
    while (n < width && n < 24) tmp[n++] = L'0';
    while (n > 0) w_catc(d, cap, tmp[--n]);
}

/* 只支持本文件用到的格式：%ls %lu %lx %u %d %02u..%04u %%。追加到 d 末尾。 */
static void w_vfmt(WCHAR *d, size_t cap, const WCHAR *fmt, va_list ap)
{
    if (!d || !cap || !fmt) return;
    while (*fmt) {
        int width = 0;
        if (*fmt != L'%') { w_catc(d, cap, *fmt++); continue; }
        fmt++;
        while (*fmt >= L'0' && *fmt <= L'9') { width = width * 10 + (int)(*fmt - L'0'); fmt++; }
        if (*fmt == L'l') fmt++;
        switch (*fmt) {
        case L's': w_cat(d, cap, va_arg(ap, const WCHAR *)); break;
        case L'u': w_putu(d, cap, va_arg(ap, unsigned long), width, 0); break;
        case L'x': w_putu(d, cap, va_arg(ap, unsigned long), width, 1); break;
        case L'd': w_putu(d, cap, (unsigned long)(long)va_arg(ap, int), width, 0); break;
        case L'%': w_catc(d, cap, L'%'); break;
        default:  w_catc(d, cap, L'%'); if (*fmt) w_catc(d, cap, *fmt); break;
        }
        if (*fmt) fmt++;
    }
}

/* ASCII 大小写不敏感比较 / 前 n 个字符比较（不区分 locale，路径比较够用）。 */
static int w_icmp(const WCHAR *a, const WCHAR *b)
{
    if (!a || !b) return (a == b) ? 0 : 1;
    for (;; a++, b++) {
        WCHAR x = *a, y = *b;
        if (x >= L'A' && x <= L'Z') x = (WCHAR)(x + 32);
        if (y >= L'A' && y <= L'Z') y = (WCHAR)(y + 32);
        if (x != y) return (int)x - (int)y;
        if (!x) return 0;
    }
}

static int w_nicmp(const WCHAR *a, const WCHAR *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        WCHAR x = a[i], y = b[i];
        if (x >= L'A' && x <= L'Z') x = (WCHAR)(x + 32);
        if (y >= L'A' && y <= L'Z') y = (WCHAR)(y + 32);
        if (x != y) return (int)x - (int)y;
        if (!x) return 0;
    }
    return 0;
}

/* ---------------- 命令来源与命令行的决策（本文件的核心，全部可在用户态测） ---------------- */

/* 命令从哪来：Parameters\Command 有值就用它。
 * 读不到/为空时**不猜**：只有 UseDefault=1 才落默认值。
 * 理由（实测代价）：镜像里「冻的旧配置」已经咬过三次；静默跑默认值等于把配置错误藏起来，
 *   所以默认行为是「报错 + 非 0 退出码」，要用兜底必须显式登记。 */
static const WCHAR *svc_pick_command(const WCHAR *reg_cmd, BOOL allow_default)
{
    if (reg_cmd && reg_cmd[0]) return reg_cmd;
    return allow_default ? SVC_DEFAULT_COMMAND : NULL;
}

/* 带长度上限的复制；超长时截断并返回 FALSE（调用方据此记一行日志，不静默丢配置）。 */
static BOOL svc_copy(WCHAR *dst, size_t cap, const WCHAR *src)
{
    size_t i = 0;
    BOOL ok = TRUE;
    if (!dst || cap < 2) return FALSE;
    dst[0] = 0;
    if (!src) return TRUE;
    for (; src[i]; i++) {
        if (i + 1 >= cap) { ok = FALSE; break; }
        dst[i] = src[i];
    }
    dst[i] = 0;
    return ok;
}

/* 第一个 token 是不是 .exe：允许被引号包住（引号内允许空格）、允许后面跟参数、不分大小写。 */
static BOOL svc_is_exe_command(const WCHAR *cmd)
{
    size_t n = 0;
    BOOL quoted = FALSE;
    if (!cmd) return FALSE;
    if (*cmd == L'"') { quoted = TRUE; cmd++; }
    while (cmd[n] && cmd[n] != L'"' && (quoted || cmd[n] != L' ')) n++;
    return n > 4 && w_nicmp(cmd + n - 4, L".exe", 4) == 0;
}

/* 配置值 ⇒ CreateProcess 的 lpCommandLine。
 * .exe 原样交出去；其余（.cmd/.bat/无扩展名）必须经 cmd.exe —— CreateProcess 不认脚本本体。
 * 这正是 chain1 那轮「ImagePath=cmd.exe /c 脚本」能点火的原因；本壳只是把 cmd.exe 降级成子进程，
 * 握手与寿命留在我们自己手里。返回 FALSE = 空命令或装不进缓冲（不写半个命令行）。 */
static BOOL svc_build_command_line(const WCHAR *cmd, WCHAR *out, size_t cap)
{
    static const WCHAR prefix[] = L"cmd.exe /d /s /c \"";
    size_t i, k;
    if (!cmd || !cmd[0] || !out || cap < 16) return FALSE;
    if (svc_is_exe_command(cmd)) return svc_copy(out, cap, cmd);
    for (k = 0; prefix[k]; k++) { if (k + 1 >= cap) return FALSE; out[k] = prefix[k]; }
    for (i = 0; cmd[i]; i++) { if (k + i + 2 >= cap) return FALSE; out[k + i] = cmd[i]; }
    out[k + i] = L'"';
    out[k + i + 1] = 0;
    return TRUE;
}

/* 路径规整：去 \??\ 前缀、去引号、截到第一个 ".exe" 末尾（ImagePath 允许带启动参数）。
 * 只归一「同一路径的不同写法」，不做短名 8.3 与环境变量展开。 */
static void svc_norm_path(const WCHAR *src, WCHAR *dst, size_t cap)
{
    const WCHAR *p;
    size_t i = 0;
    BOOL in_quote = FALSE;
    if (!dst || cap < 2) return;
    dst[0] = 0;
    if (!src) return;
    p = src;
    while (*p == L' ') p++;
    if (p[0] == L'\\' && p[1] == L'?' && p[2] == L'?' && p[3] == L'\\') p += 4;
    if (*p == L'"') { in_quote = TRUE; p++; }
    while (p[i] && i + 1 < cap) {
        if (p[i] == L'"') break;
        if (p[i] == L' ' && !in_quote) break;
        dst[i] = p[i];
        if (p[i] == L'.' && w_nicmp(p + i, L".exe", 4) == 0) {
            size_t j;
            for (j = 1; j < 4 && i + j + 1 < cap; j++) dst[i + j] = p[i + j];   /* 连 .exe 一起留下 */
            i += 4;
            break;
        }
        i++;
    }
    if (i >= cap) i = cap - 1;
    dst[i] = 0;
}

/* 某个 ImagePath 是否就指向 exe —— 用来从注册表反查「我是哪个服务」，服务名不必编译期写死。 */
/* noinline + 512 字符缓冲：单个栈帧压在 4 KB 以下，编译器就不会生成 __chkstk
 * （本壳没有 CRT，__chkstk 也得自己带——能不带就不带）。 */
__declspec(noinline) static BOOL svc_image_matches(const WCHAR *image, const WCHAR *exe)
{
    WCHAR a[512], b[512];
    svc_norm_path(image, a, 512);
    svc_norm_path(exe, b, 512);
    return a[0] && b[0] && w_icmp(a, b) == 0;
}

/* 读 REG_SZ/REG_EXPAND_SZ。键走不到、值不在、类型不对、值为空串，全都返回 FALSE
 * ⇒ 调用方落到 svc_pick_command 的决策（默认：报错停机）。 */
static BOOL svc_read_reg_string(HKEY root, const WCHAR *sub, const WCHAR *name, WCHAR *out, DWORD cc)
{
    HKEY k;
    DWORD type = 0, cb = cc * sizeof(WCHAR);
    LONG r;
    if (!out || cc < 2) return FALSE;
    out[0] = 0;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return FALSE;
    r = RegQueryValueExW(k, name, NULL, &type, (BYTE *)out, &cb);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return FALSE;
    out[cc - 1] = 0;
    return out[0] != 0;
}

/* 可选的 DWORD 开关（Parameters\UseDefault）：读不到/类型不对都按 def 处理。 */
static DWORD svc_read_reg_dword(HKEY root, const WCHAR *sub, const WCHAR *name, DWORD def)
{
    HKEY k;
    DWORD v = def, cb = sizeof v, type = 0;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) return def;
    if (RegQueryValueExW(k, name, NULL, &type, (BYTE *)&v, &cb) != ERROR_SUCCESS || type != REG_DWORD)
        v = def;
    RegCloseKey(k);
    return v;
}

#endif /* STFS_BOOT_SVC_CORE_H */
