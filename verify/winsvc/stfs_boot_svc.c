/* stfs_boot_svc.c —— 「开机跑一次脚本」的最小 Windows 服务壳。
 *
 * 为什么需要它（因果，全是实测）：镜像里「开机自动跑脚本」的三条机制，两条死、一条残：
 *   · 计划任务：2026-10-18 记录「本基座盘根本不出进程」，两种建法都零产出；
 *   · GPO 启动脚本：第一件事就写 C:\stfs\gp.log，而该文件从未生成过；
 *   · 注册成服务但 ImagePath=cmd.exe /c 脚本：能点火（chain1 的 boot.log 是六天来第一条新行），
 *     可 cmd.exe 不做 SCM 握手 ⇒ 每轮 7009；「下一轮没被拉起」的机制**未查证**。
 * ⇒ 还站得住的事实只有一条：SCM 会拉起一个真实的 exe。于是把服务本体换成我们自己的 exe：
 *   先报 RUNNING（握手不等子进程），再 CreateProcess 跑配置的命令，等它结束、退出码落到 SCM。
 *
 * ImagePath 只放 exe 路径本身：实测 ImagePath=`cmd.exe /c set X=1 && script` 里的 && 会被 SCM 吃掉，
 *   服务根本不起。所以命令与环境变量全部走服务键的 Parameters 子键，本壳不吃 ImagePath 参数。
 *
 * 为什么不用 CRT（/NODEFAULTLIB + 自带入口）：客机 2026-12-09 在 0x3fc6 执行 VEX 前缀指令
 *   ⇒ 0xc000001d。除了「编译目标按宿主 CPU 选指令」之外，MSVC 静态 CRT 自己就带 AVX 分发代码
 *   （裸 main 实测 105 条 VEX），所以只把导入表弄干净不够，得连 CRT 一起不要：
 *   指令集只剩 x64 基线 SSE2，导入表只剩 kernel32/advapi32。代价是字符串/格式化自己写（见 core.h）。
 *
 * 本壳的边界：跑完一次就停在 STOPPED —— 不驻留、不重试、没有看门狗。要不要再来一轮是
 *   装置侧（SCM failure actions / 下一次烘焙）的事，不该由这个壳猜。
 */
#include <windows.h>
#include <winsvc.h>
#include <stdarg.h>
#include "stfs_boot_svc_core.h"

#define SVC_LOG_DIR   L"C:\\stfs"
#define SVC_LOG_PATH  L"C:\\stfs\\svc.log"
#define SVC_SERVICES  L"SYSTEM\\CurrentControlSet\\Services"

static SERVICE_STATUS_HANDLE g_hss;
static SERVICE_STATUS        g_stat;
static volatile PVOID        g_child;      /* 子进程句柄：STOP 时用它 TerminateProcess */
static volatile LONG         g_stopping;   /* STOP 已到：子进程若在 CreateProcess 之后才登记，也要立刻掉头 */
static WCHAR                 g_name[128];  /* 自身服务名：由 ImagePath 反查，不编译期写死 */

/* 逐字节清零。用 volatile 写，免得编译器把它认成 memset 又去引 CRT（本壳没有 CRT）。 */
static void w_zero(void *dst, size_t n)
{
    volatile BYTE *p = (volatile BYTE *)dst;
    while (n--) *p++ = 0;
}


/* 把一行拼好的宽字符落盘：加 CRLF → UTF-8 → 以 FILE_APPEND_DATA 追加 → 立刻关句柄。
 * 每行独立 WriteFile/CloseHandle：被 SCM 杀掉时已经写下的行不丢。 */
__declspec(noinline) static void svc_emit_to(const WCHAR *path, WCHAR *line, size_t cap)
{
    char utf8[2048];
    HANDLE h;
    DWORD wrote = 0;
    int n;

    w_cat(line, cap, L"\r\n");
    h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, (int)sizeof(utf8), NULL, NULL);
    if (n > 1) WriteFile(h, utf8, (DWORD)(n - 1), &wrote, NULL);
    CloseHandle(h);
}

/* 追加一行日志到指定路径（入口心跳用 shell_boot.log，其余用 svc.log）。 */
static void svc_log_at(const WCHAR *path, const WCHAR *fmt, ...)
{
    SYSTEMTIME t;
    WCHAR line[1024];
    va_list ap;

    GetLocalTime(&t);
    line[0] = 0;
    w_putu(line, 1024, (unsigned long)t.wYear, 4, 0);
    w_cat(line, 1024, L"-");
    w_putu(line, 1024, (unsigned long)t.wMonth, 2, 0);
    w_cat(line, 1024, L"-");
    w_putu(line, 1024, (unsigned long)t.wDay, 2, 0);
    w_cat(line, 1024, L" ");
    w_putu(line, 1024, (unsigned long)t.wHour, 2, 0);
    w_cat(line, 1024, L":");
    w_putu(line, 1024, (unsigned long)t.wMinute, 2, 0);
    w_cat(line, 1024, L":");
    w_putu(line, 1024, (unsigned long)t.wSecond, 2, 0);
    w_cat(line, 1024, L".");
    w_putu(line, 1024, (unsigned long)t.wMilliseconds, 3, 0);
    w_cat(line, 1024, L" pid=");
    w_putu(line, 1024, (unsigned long)GetCurrentProcessId(), 0, 0);
    w_cat(line, 1024, L" ");

    va_start(ap, fmt);
    w_vfmt(line, 1024, fmt, ap);
    va_end(ap);
    svc_emit_to(path, line, 1024);
}

static void svc_log(const WCHAR *fmt, ...)
{
    SYSTEMTIME t;
    WCHAR line[1024];
    va_list ap;

    GetLocalTime(&t);
    line[0] = 0;
    w_putu(line, 1024, (unsigned long)t.wYear, 4, 0);
    w_cat(line, 1024, L"-");
    w_putu(line, 1024, (unsigned long)t.wMonth, 2, 0);
    w_cat(line, 1024, L"-");
    w_putu(line, 1024, (unsigned long)t.wDay, 2, 0);
    w_cat(line, 1024, L" ");
    w_putu(line, 1024, (unsigned long)t.wHour, 2, 0);
    w_cat(line, 1024, L":");
    w_putu(line, 1024, (unsigned long)t.wMinute, 2, 0);
    w_cat(line, 1024, L":");
    w_putu(line, 1024, (unsigned long)t.wSecond, 2, 0);
    w_cat(line, 1024, L".");
    w_putu(line, 1024, (unsigned long)t.wMilliseconds, 3, 0);
    w_cat(line, 1024, L" pid=");
    w_putu(line, 1024, (unsigned long)GetCurrentProcessId(), 0, 0);
    w_cat(line, 1024, L" ");

    va_start(ap, fmt);
    w_vfmt(line, 1024, fmt, ap);
    va_end(ap);
    svc_emit_to(SVC_LOG_PATH, line, 1024);
}

/* 报状态。STOPPED 时参数是 (ERROR_SERVICE_SPECIFIC_ERROR, 具体码)：sc query 会显示
 *   WIN32_EXIT_CODE=1066(0x42A) + SERVICE_EXIT_CODE=<具体码>；子进程退出码不能直塞 dwWin32ExitCode，
 *   那是 Win32 错误码空间。 */
static void svc_report(DWORD state, DWORD exit_code, DWORD specific, DWORD hint)
{
    g_stat.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_stat.dwCurrentState = state;
    g_stat.dwControlsAccepted = (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_stat.dwWin32ExitCode = exit_code;
    g_stat.dwServiceSpecificExitCode = specific;
    g_stat.dwCheckPoint = (state == SERVICE_STOP_PENDING) ? ++g_stat.dwCheckPoint : 0;
    g_stat.dwWaitHint = hint;
    SetServiceStatus(g_hss, &g_stat);
}

static void WINAPI svc_ctrl(DWORD op)
{
    HANDLE child;

    if (op == SERVICE_CONTROL_STOP || op == SERVICE_CONTROL_SHUTDOWN) {
        /* 先把 STOP_PENDING 报回去：SCM 只等 45 s，子进程不讲理就不等了 */
        svc_log(L"stop requested");
        InterlockedExchange(&g_stopping, 1);
        svc_report(SERVICE_STOP_PENDING, NO_ERROR, 0, 20000);
        child = (HANDLE)InterlockedExchangePointer(&g_child, NULL);
        if (child) TerminateProcess(child, 0x53544F50);   /* 'STOP' */
        return;
    }
    if (g_stat.dwCurrentState != 0) SetServiceStatus(g_hss, &g_stat);   /* INTERROGATE：报当前状态 */
}

static DWORD WINAPI svc_work(void *param)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl;
    WCHAR line[1024];
    HANDLE job;
    DWORD rc = 0, err;

    if (!svc_build_command_line((const WCHAR *)param, line, 1024)) {
        svc_log(L"error: command line empty or too long");
        return 2;
    }
    svc_log(L"exec: %ls", line);

    w_zero(&si, sizeof si);
    si.cb = sizeof si;
    w_zero(&pi, sizeof pi);
    if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        err = GetLastError();
        svc_log(L"error: spawn failed err=%lu", (unsigned long)err);
        return err;
    }
    /* 作业对象：SCM 若越过 45 s 直接杀我们这个服务进程，子进程树也一起死。
     * 「进程寿命不由我们决定」正是 chain1 那轮的坑，这里用一个 job 把它钉死。 */
    job = CreateJobObjectW(NULL, NULL);
    if (job) {
        w_zero(&jl, sizeof jl);
        jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof jl);
        AssignProcessToJobObject(job, pi.hProcess);
    }
    InterlockedExchangePointer(&g_child, pi.hProcess);
    svc_log(L"child started pid=%lu job=%ls", (unsigned long)pi.dwProcessId, job ? L"yes" : L"no");
    if (InterlockedCompareExchange(&g_stopping, 0, 0) != 0) {   /* STOP 早于登记：别让它多跑一毫秒 */
        svc_log(L"child killed (stop was pending)");
        TerminateProcess(pi.hProcess, 0x53544F50);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &rc);
    InterlockedExchangePointer(&g_child, NULL);
    svc_log(L"child exit=%lu (0x%lx)", (unsigned long)rc, (unsigned long)rc);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);
    return rc;
}

static void WINAPI svc_main(DWORD argc, LPWSTR *argv)
{
    WCHAR key[256], cmd[1024];
    const WCHAR *why;
    DWORD use_default, rc = 0;
    HANDLE th;

    (void)argc;
    (void)argv;

    key[0] = 0;
    cmd[0] = 0;

    g_hss = RegisterServiceCtrlHandlerW(g_name, svc_ctrl);
    if (!g_hss) {
        /* ★不再静默：名字对不上/权限不足在这里就是 1063 之类，必须留证据 */
        svc_log_at(L"C:\\stfs\\shell_boot.log",
                   L"handler failed err=%lu name=%ls", (unsigned long)GetLastError(), g_name);
        return;
    }

    /* ★ 第一件事就报 RUNNING：SCM 的握手只在开机后几十秒内算数，子进程跑多久都与它无关。
     *   chain1 的 7009 正是「握手被推迟到子进程」——这里把这两件事拆开。 */
    svc_report(SERVICE_RUNNING, NO_ERROR, 0, 0);
    CreateDirectoryW(SVC_LOG_DIR, NULL);

    w_cat(key, 256, SVC_SERVICES);
    w_cat(key, 256, L"\\");
    w_cat(key, 256, g_name);
    w_cat(key, 256, L"\\Parameters");
    svc_log(L"start name=%ls key=HKLM\\%ls", g_name, key);

    if (!svc_read_reg_string(HKEY_LOCAL_MACHINE, key, L"Command", cmd, 1024)) cmd[0] = 0;
    use_default = svc_read_reg_dword(HKEY_LOCAL_MACHINE, key, L"UseDefault", 0);
    svc_log(L"command: %ls (source=%ls, use_default=%lu)",
            cmd[0] ? cmd : L"(missing or empty)", cmd[0] ? L"registry" : L"none",
            (unsigned long)use_default);

    if (!svc_pick_command(cmd[0] ? cmd : NULL, use_default != 0)) {
        /* 不猜：静默跑默认值会把「镜像里冻的旧配置」藏起来（这个坑已经踩过三次） */
        svc_log(L"error: Parameters\\Command missing or empty and UseDefault!=1 -> refuse to guess");
        svc_log(L"scm: STOPPED win32=1066 specific=%lu (ERROR_FILE_NOT_FOUND)",
                (unsigned long)ERROR_FILE_NOT_FOUND);
        svc_report(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, ERROR_FILE_NOT_FOUND, 0);
        return;
    }
    why = cmd[0] ? L"registry" : L"default";
    if (!cmd[0]) svc_copy(cmd, 1024, SVC_DEFAULT_COMMAND);   /* 只有 UseDefault=1 才走到这里 */
    svc_log(L"will run: %ls (source=%ls)", cmd, why);

    SetEnvironmentVariableW(L"STFS_SRC", g_name);   /* 子脚本用这个标签记日志来源 */
    th = CreateThread(NULL, 0, svc_work, cmd, 0, NULL);
    if (!th) {
        rc = GetLastError();
        svc_log(L"error: worker thread failed err=%lu", (unsigned long)rc);
        svc_report(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, rc, 0);
        return;
    }
    WaitForSingleObject(th, INFINITE);   /* ServiceMain 不返回：返回等于进程退出 */
    GetExitCodeThread(th, &rc);
    CloseHandle(th);
    svc_log(L"stopped child_rc=%lu", (unsigned long)rc);
    svc_log(L"scm: STOPPED win32=1066 specific=%lu", (unsigned long)rc);
    svc_report(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR, rc, 0);
}

/* 从注册表反查「ImagePath 指向本 exe」的服务名 —— 于是 sc create 用任意名字都能用，
 * 沿用现有服务名（如 stfse2e）时不必改名。找不到就退到默认名。 */
static BOOL svc_find_self_service(WCHAR *out, size_t cap)
{
    WCHAR me[MAX_PATH], name[128], key[256], img[512];
    DWORD i, len;
    HKEY k;

    key[0] = 0;

    if (!GetModuleFileNameW(NULL, me, MAX_PATH)) return FALSE;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, SVC_SERVICES, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
        return FALSE;
    for (i = 0;; i++) {
        len = (DWORD)(sizeof name / sizeof name[0]);
        if (RegEnumKeyExW(k, i, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        w_cat(key, 256, SVC_SERVICES);
        w_cat(key, 256, L"\\");
        w_cat(key, 256, name);
        if (svc_read_reg_string(HKEY_LOCAL_MACHINE, key, L"ImagePath", img, 512) &&
            svc_image_matches(img, me)) {
            svc_copy(out, cap, name);
            RegCloseKey(k);
            return TRUE;
        }
        key[0] = 0;
    }
    RegCloseKey(k);
    return FALSE;
}

/* 入口：/NODEFAULTLIB /ENTRY:svc_entry —— 没有 CRT 启动代码，也没有 CRT 指令。
 * SCM 只是 CreateProcess 这个 exe，不需要 main/argv。 */
void __cdecl svc_entry(void)
{
    SERVICE_TABLE_ENTRYW table[2];
    WCHAR rev[128];
    DWORD derr;

    /* ★2026-12-09（Lead 批）：**进程入口第一行就落盘**，比反查/注册表/dispatcher 都早。
     *   判读分两格，彻底分开「没被启动」与「启动了但 ServiceMain 没进」：
     *     无 shell_boot.log 的 main 行 ⇒ exe 根本没被 SCM 启动（系统侧）
     *     有 main 行、无 svc.log start 行 ⇒ 启动了，dispatcher/handler 那步失败（我们代码侧） */
    CreateDirectoryW(SVC_LOG_DIR, NULL);
    svc_log_at(L"C:\\stfs\\shell_boot.log",
               L"main entered tick=%lu", (unsigned long)GetTickCount());

    /* ★默认名优先：反查「ImagePath 指向本 exe 的服务名」在开机早期枚举注册表可能拿不完整
     *   ⇒ 用它当主路径会让启动时成时不成。改为：默认名先上，反查只做后备（并记下结果）。 */
    svc_copy(g_name, sizeof g_name / sizeof g_name[0], SVC_DEFAULT_NAME);
    rev[0] = 0;
    if (svc_find_self_service(rev, sizeof rev / sizeof rev[0])) {
        svc_log_at(L"C:\\stfs\\shell_boot.log",
                   L"reverse-lookup name=%ls default=%ls", rev, g_name);
        /* ★2026-12-10（crash-line 实测）：反查到的名字**必须真的用上**。
         *   以前这里只把 rev 写进日志、g_name 仍是默认的 stfsboot，于是同一个 exe 被装成第二个服务
         *   时（stfshb），壳会去读 `...\stfsboot\Parameters`，跑的还是第一条 Command —— 实测两个壳
         *   都在跑 write_boot.cmd、hb3.cmd 从来没起过。名字不同就以反查结果为准。 */
        if (rev[0] != 0 && w_icmp(rev, g_name) != 0) {
            svc_copy(g_name, sizeof g_name / sizeof g_name[0], rev);
            svc_log_at(L"C:\\stfs\\shell_boot.log", L"using reverse-lookup name=%ls", g_name);
        }
    } else {
        svc_log_at(L"C:\\stfs\\shell_boot.log", L"reverse-lookup failed default=%ls", g_name);
    }

    table[0].lpServiceName = g_name;
    table[0].lpServiceProc = svc_main;
    table[1].lpServiceName = NULL;
    table[1].lpServiceProc = NULL;

    if (!StartServiceCtrlDispatcherW(table)) {
        derr = GetLastError();
        svc_log_at(L"C:\\stfs\\shell_boot.log",
                   L"dispatcher failed err=%lu name=%ls", (unsigned long)derr, g_name);
        /* 后备 1：若反查出来的名字与默认名不同，用它再试一次（名字不对是 1063 的典型原因） */
        if (rev[0] != 0 && w_icmp(rev, g_name) != 0) {
            table[0].lpServiceName = rev;
            svc_log_at(L"C:\\stfs\\shell_boot.log", L"retry with reverse name=%ls", rev);
            if (StartServiceCtrlDispatcherW(table)) ExitProcess(0);
            svc_log_at(L"C:\\stfs\\shell_boot.log",
                       L"retry failed err=%lu", (unsigned long)GetLastError());
        }
        svc_log(L"not dispatched by SCM err=%lu name=%ls", (unsigned long)derr, g_name);
        ExitProcess(1);
    }
    ExitProcess(0);
}
