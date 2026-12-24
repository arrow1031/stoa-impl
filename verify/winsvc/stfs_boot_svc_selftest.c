/* stfs_boot_svc_selftest.c —— 服务壳的**用户态**自检：不起服务、不装服务、不写系统日志。
 *
 * 能测的（本文件的全部价值）：
 *   · 命令决策：注册表有值就用；读不到/为空时**不猜**（除非 UseDefault=1 才落默认值）；
 *   · 配置值 ⇒ CreateProcess 命令行的拼接（.exe 直通 / 脚本过 cmd.exe / 超长拒绝）；
 *   · ImagePath 认自身（引号、\\??\\ 前缀、带参数、大小写）；
 *   · 端到端：用拼出来的命令行**真起一个子进程**，验退出码能拿到、STFS_SRC 真能传下去。
 *
 * 不能测的（别假装测过，README「未验」里也写着）：StartServiceCtrlDispatcher / SCM 握手 /
 *   STOP 控制下 TerminateProcess / 服务寿命与 7009。这些只有真装成服务才看得见。
 */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>
#include "stfs_boot_svc_core.h"

static int g_fail;
static int g_total;

static void chk(const char *name, int ok)
{
    printf("%-58s %s\n", name, ok ? "PASS" : "FAIL");
    g_total++;
    if (!ok) g_fail++;
}

static void chk_w(const char *name, const WCHAR *got, const WCHAR *want)
{
    int ok = (got == want) || (got && want && _wcsicmp(got, want) == 0);
    chk(name, ok);
    if (!ok) printf("       got =[%ls]\n       want=[%ls]\n", got ? got : L"(null)", want ? want : L"(null)");
}

/* 造一个临时 .cmd：先验 STFS_SRC 传递，再返回约定的退出码 7。 */
static BOOL write_script(WCHAR *path, size_t cap)
{
    static const char body[] =
        "@echo off\r\n"
        "if not \"%STFS_SRC%\"==\"selftest\" exit /b 1\r\n"
        "exit /b 7\r\n";
    WCHAR tmp[MAX_PATH];
    HANDLE h;
    DWORD wrote = 0;

    if (!GetTempPathW(MAX_PATH, tmp)) return FALSE;
    swprintf(path, cap, L"%lsstfs_boot_svc_selftest_%lu.cmd", tmp, (unsigned long)GetCurrentProcessId());
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    WriteFile(h, body, (DWORD)(sizeof body - 1), &wrote, NULL);
    CloseHandle(h);
    return wrote == sizeof body - 1;
}

int main(void)
{
    WCHAR out[1024], sub[256], script[MAX_PATH], line[1024];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD rc = 0;
    HKEY k = NULL;
    LONG r;

    puts("== 1. 命令决策：有值就用，读不到不猜 ==");
    chk_w("pick: 注册表有值 -> 用它", svc_pick_command(L"C:\\reg.cmd", FALSE), L"C:\\reg.cmd");
    chk("pick: 空 + UseDefault=0 -> NULL（报错停机）", svc_pick_command(L"", FALSE) == NULL);
    chk("pick: NULL + UseDefault=0 -> NULL", svc_pick_command(NULL, FALSE) == NULL);
    chk_w("pick: 空 + UseDefault=1 -> 默认 C:\\stfs\\boot_e2e.cmd",
          svc_pick_command(L"", TRUE), SVC_DEFAULT_COMMAND);
    chk_w("pick: NULL + UseDefault=1 -> 默认", svc_pick_command(NULL, TRUE), SVC_DEFAULT_COMMAND);

    puts("== 2. 命令行拼接 ==");
    chk("exe: 裸路径", svc_is_exe_command(L"C:\\x\\a.exe"));
    chk("exe: 大写 + 带参数", svc_is_exe_command(L"C:\\x\\A.EXE -q"));
    chk("exe: 引号包住 + 带参数", svc_is_exe_command(L"\"C:\\Program Files\\a.exe\" -q"));
    chk("exe: cmd.exe 开头也算（别套两层 cmd）", svc_is_exe_command(L"cmd.exe /c foo"));
    chk("exe: .cmd 不算", !svc_is_exe_command(L"C:\\stfs\\boot_e2e.cmd"));
    chk("exe: 无扩展名不算", !svc_is_exe_command(L"C:\\stfs\\boot_e2e"));
    chk("build: .exe 原样直通", svc_build_command_line(L"C:\\x\\a.exe", out, 1024) &&
        _wcsicmp(out, L"C:\\x\\a.exe") == 0);
    chk("build: 脚本过 cmd.exe /d /s /c \"...\"", svc_build_command_line(SVC_DEFAULT_COMMAND, out, 1024) &&
        _wcsicmp(out, L"cmd.exe /d /s /c \"C:\\stfs\\boot_e2e.cmd\"") == 0);
    chk("build: 空命令 -> FALSE", !svc_build_command_line(L"", out, 1024));
    chk("build: 缓冲不够 -> FALSE（不写半个命令行）", !svc_build_command_line(SVC_DEFAULT_COMMAND, out, 8));
    chk("copy: 超长截断并报 FALSE", !svc_copy(out, 8, L"0123456789"));

    puts("== 3. ImagePath 认自身 ==");
    chk("image: 带引号 vs 裸路径", svc_image_matches(L"\"C:\\stfs\\svc.exe\"", L"C:\\stfs\\svc.exe"));
    chk("image: \\??\\ 前缀", svc_image_matches(L"\\??\\C:\\stfs\\svc.exe", L"C:\\stfs\\svc.exe"));
    chk("image: ImagePath 带参数 + 大小写", svc_image_matches(L"C:\\stfs\\svc.exe --x", L"c:\\STFS\\SVC.EXE"));
    chk("image: 不同路径 -> 不认", !svc_image_matches(L"C:\\stfs\\other.exe", L"C:\\stfs\\svc.exe"));

    puts("== 4. 注册表：有值 / 空值 / 缺值 / 缺键 / UseDefault ==");
    swprintf(sub, 256, L"Software\\STFS\\selftest-%lu", (unsigned long)GetCurrentProcessId());
    r = RegCreateKeyExW(HKEY_CURRENT_USER, sub, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
    if (r == ERROR_SUCCESS) {
        static const WCHAR val[] = L"C:\\from\\registry.cmd";
        static const DWORD one = 1;
        RegSetValueExW(k, L"Command", 0, REG_SZ, (const BYTE *)val, (DWORD)sizeof val);
        RegSetValueExW(k, L"Empty", 0, REG_SZ, (const BYTE *)L"", (DWORD)sizeof(WCHAR));
        RegSetValueExW(k, L"UseDefault", 0, REG_DWORD, (const BYTE *)&one, (DWORD)sizeof one);
        RegCloseKey(k);
        chk("reg: 值读得出来", svc_read_reg_string(HKEY_CURRENT_USER, sub, L"Command", out, 1024) &&
            _wcsicmp(out, val) == 0);
        chk("reg: 空串算没给 -> FALSE", !svc_read_reg_string(HKEY_CURRENT_USER, sub, L"Empty", out, 1024));
        chk("reg: 缺值 -> FALSE", !svc_read_reg_string(HKEY_CURRENT_USER, sub, L"NoSuchValue", out, 1024));
        chk("reg: UseDefault 读到 1", svc_read_reg_dword(HKEY_CURRENT_USER, sub, L"UseDefault", 0) == 1);
        chk("reg: 缺 DWORD -> 取默认 0", svc_read_reg_dword(HKEY_CURRENT_USER, sub, L"NoSuchDword", 0) == 0);
        chk("reg: 非 DWORD 类型 -> 取默认 0", svc_read_reg_dword(HKEY_CURRENT_USER, sub, L"Command", 0) == 0);
        RegDeleteKeyW(HKEY_CURRENT_USER, sub);
        chk("reg: 缺键 -> FALSE，于是决策为 NULL（不猜）",
            !svc_read_reg_string(HKEY_CURRENT_USER, sub, L"Command", out, 1024) &&
            svc_pick_command(NULL, FALSE) == NULL);
    } else {
        chk("reg: 建测试键失败（本项无法验证）", 0);
    }

    puts("== 5. 端到端：用拼出来的命令行真起一个子进程 ==");
    if (!write_script(script, MAX_PATH)) {
        chk("e2e: 写临时脚本失败（本项无法验证）", 0);
    } else {
        SetEnvironmentVariableW(L"STFS_SRC", L"selftest");   /* 与服务壳同一机制：子进程继承 */
        chk("e2e: 命令行拼得出来", svc_build_command_line(script, line, 1024));
        ZeroMemory(&si, sizeof si);
        si.cb = sizeof si;
        if (CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            chk("e2e: 退出码 7 拿得到（且 STFS_SRC 传到了子进程）", rc == 7);
            if (rc != 7) printf("       rc=%lu（1 = STFS_SRC 没传到；其他 = 命令行拼错）\n", (unsigned long)rc);
        } else {
            chk("e2e: 子进程起不来", 0);
        }
        DeleteFileW(script);
    }

    puts("-- 未验（用户态测不了）：StartServiceCtrlDispatcher / SCM 握手 / STOP 下 TerminateProcess /");
    puts("   服务寿命与 7009 —— 这些要真装成服务才看得见，本文件不假装测过。");
    printf("== %s：checks=%d fails=%d ==\n", g_fail ? "FAIL" : "OK", g_total, g_fail);
    return g_fail ? 1 : 0;
}
