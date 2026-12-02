import pathlib
p = pathlib.Path("cement/demo/mtn_testdrv.c")
s = p.read_text(encoding="utf-8")

old = '''    /* 1. 建控制设备（匿名） */
    RtlInitUnicodeString(&name, L"\\Device\\MtnCtl");
    st = IoCreateDevice(drv, 0, NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &g_ctl);
    if (!NT_SUCCESS(st)) return st;'''
new = '''    /* 1. 建两个设备 —— **必须分开**（2026-11-12 根因）
     *
     *   ① g_fsdev：注册成文件系统的设备，**必须匿名**（IoCreateDevice 的 DeviceName 传 NULL）
     *      类型 FILE_DEVICE_DISK_FILE_SYSTEM。
     *      命名会把它放进对象命名空间，MountMgr/枚举可能按名字打开它 ⇒ 路径不一致 ⇒ 崩。
     *   ② g_ctl  ：命名 + 符号链接，给用户态 IOCTL 用，类型 FILE_DEVICE_UNKNOWN。
     *
     *   ★ 之前的真 bug：IoCreateDevice 只建了一个设备（写进 g_ctl），
     *     而后面 g_fsdev->Flags &= ~DO_DEVICE_INITIALIZING 直接解引用 NULL ⇒
     *     **SYSTEM_THREAD_EXCEPTION_NOT_HANDLED（BSOD 点名我们的驱动）**。
     *     而 nofs 版跳过这一整段 ⇒ 所以 nofs 全绿、full 必崩。
     */
    st = IoCreateDevice(drv, 0, NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &g_fsdev);
    if (!NT_SUCCESS(st)) return st;

    st = IoCreateDevice(drv, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &g_ctl);
    if (!NT_SUCCESS(st)) return st;'''
assert old in s
s = s.replace(old, new)

# g_ctl 的符号链接：之前是在 g_ctl 命名设备上建的，现在 g_ctl 匿名了 —— 补回命名版本
# 用第三个设备做命名控制面，避免影响 g_ctl
s = s.replace('''    st = IoCreateDevice(drv, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &g_ctl);
    if (!NT_SUCCESS(st)) return st;''',
'''    st = IoCreateDevice(drv, 0, NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &g_ctl);
    if (!NT_SUCCESS(st)) return st;

    /* 命名控制设备（给用户态 IOCTL 用；失败不致命） */
    RtlInitUnicodeString(&name, L"\\Device\\MtnCtl");
    {
        PDEVICE_OBJECT ctl_named = NULL;
        if (NT_SUCCESS(IoCreateDevice(drv, 0, &name, FILE_DEVICE_UNKNOWN, 0, FALSE, &ctl_named))) {
            UNICODE_STRING link;
            ctl_named->Flags &= ~DO_DEVICE_INITIALIZING;
            RtlInitUnicodeString(&link, L"\\??\\MtnCtl");
            IoCreateSymbolicLink(&link, &name);
            g_named_ctl = ctl_named;
        }
    }''')

s = s.replace("static PDEVICE_OBJECT g_fsdev = NULL;",
"static PDEVICE_OBJECT g_fsdev = NULL;
static PDEVICE_OBJECT g_named_ctl = NULL;")

# 卸载时删命名设备
s = s.replace("        if (g_fsdev != NULL) { IoDeleteDevice(g_fsdev); g_fsdev = NULL; }",
"""        if (g_named_ctl != NULL) {
            UNICODE_STRING link;
            RtlInitUnicodeString(&link, L"\\??\\MtnCtl");
            IoDeleteSymbolicLink(&link);
            IoDeleteDevice(g_named_ctl);
            g_named_ctl = NULL;
        }
        if (g_fsdev != NULL) { IoDeleteDevice(g_fsdev); g_fsdev = NULL; }""")
p.write_text(s, encoding="utf-8")
print("ok")
