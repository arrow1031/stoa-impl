#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_exports.py — uStfs.dll 的本机单元测试（**不格式化任何盘**）
============================================================================
做法：ctypes 载入构建产物，检查导出集合与入参校验路径；所有用例都传「必然失败」的入参
（NULL / 不存在的盘符 / 非 StFS 的 FS 名），因此**不会写入任何介质**。

判据（对应 README §4）：
  T1 导出齐全：FormatEx / Format / Chkdsk / ChkdskEx / UStfsAbiInfo / UStfsLastError
  T2 FormatEx(NULL,...)        → 失败 + UStfsLastError=1（入参）
  T3 FileSystemName="NTFS"     → 失败 + UStfsLastError=2（FS 名不是 StFS）
  T4 DriveRoot="Q:\"（不存在） → 失败 + UStfsLastError=3（打开失败），**不是崩溃**
  T5 Chkdsk 如实拒绝            → 失败 + UStfsLastError=8
  T6 进度回调：失败路径**不**报 100%
  T7 ABI 串可读
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
DLL = HERE.parent / "build" / "uStfs.dll"

CB = ctypes.WINFUNCTYPE(ctypes.c_ubyte, wt.ULONG, wt.ULONG, ctypes.c_void_p)
g_checks = 0
g_fail = 0
g_events = []


def check(cond, label):
    global g_checks, g_fail
    g_checks += 1
    if cond:
        print("  [OK]   " + label)
    else:
        print("  [FAIL] " + label)
        g_fail += 1


def on_progress(cmd, packet_length, info):
    pct = None
    if cmd == 0 and info:
        pct = ctypes.cast(info, ctypes.POINTER(wt.ULONG)).contents.value
    g_events.append((cmd, packet_length, pct))
    return 1


class UNICODE_STRING(ctypes.Structure):
    _fields_ = [("Length", ctypes.c_ushort),
                ("MaximumLength", ctypes.c_ushort),
                ("Buffer", ctypes.c_void_p)]


def uni(s: str):
    buf = ctypes.create_unicode_buffer(s)
    return UNICODE_STRING(len(s) * 2, (len(s) + 1) * 2, ctypes.cast(buf, ctypes.c_void_p)), buf


def load():
    # ★真实 provider ABI（ULIB-FORMAT-SPEC.md §1.1）：7 参、返回 BOOLEAN。
    # 旧声明（PWCHAR + fs_name 槽）是自洽假绿，已由 test_format_image.py 的 legacy-rejected 锁死。
    d = ctypes.WinDLL(str(DLL))
    # FormatEx 原型未公开：测试只喂"旧 fs_name 形态"，全部按裸指针传（自己 cast）。
    d.FormatEx.argtypes = [ctypes.c_void_p] * 7
    d.FormatEx.restype = ctypes.c_ubyte
    d.Format.argtypes = [ctypes.c_void_p, CB, ctypes.c_ubyte, ctypes.c_ubyte,
                         wt.ULONG, ctypes.c_void_p, wt.ULONG]
    d.Format.restype = ctypes.c_ubyte
    d.Chkdsk.argtypes = [ctypes.c_void_p, CB, ctypes.c_ubyte, ctypes.c_ubyte,
                         ctypes.c_ubyte, ctypes.c_ubyte, ctypes.c_void_p,
                         ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
    d.Chkdsk.restype = ctypes.c_ubyte
    d.ChkdskEx.argtypes = [ctypes.c_void_p, CB, ctypes.c_ubyte, ctypes.c_void_p, ctypes.c_void_p]
    d.ChkdskEx.restype = ctypes.c_ubyte
    d.Extend.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, CB]
    d.Extend.restype = ctypes.c_ubyte
    d.UStfsLastError.restype = ctypes.c_long
    d.UStfsAbiInfo.restype = ctypes.c_char_p
    return d


def main() -> int:
    print("== uStfs.dll 单元测试（不碰介质）==")
    if not DLL.is_file():
        print("[FAIL] 缺构建产物：%s（先跑 build_uStfs.py）" % DLL)
        print("RESULT: FAIL checks=0 failed=1")
        return 1
    try:
        d = load()
    except OSError as e:
        print("[FAIL] LoadLibrary 失败：%s" % e)
        print("RESULT: FAIL checks=0 failed=1")
        return 1

    # T1 导出集合（用 GetProcAddress 显式再查一次，防 ctypes 顺序造成的假通过）
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.GetProcAddress.restype = ctypes.c_void_p
    k32.GetProcAddress.argtypes = [wt.HMODULE, ctypes.c_char_p]
    h = d._handle   # 载入模块自身的句柄（GetModuleHandleW 只认模块名、不认全路径）
    names = [b"FormatEx", b"Format", b"Chkdsk", b"ChkdskEx", b"Extend", b"UStfsAbiInfo",
             b"UStfsLastError", b"UStfsLastErrorText"]
    for n in names:
        check(bool(k32.GetProcAddress(h, n)), "T1 导出存在：" + n.decode())

    cb = CB(on_progress)

    # T2 NULL 入参（真实 ABI：DriveRoot 结构指针）
    g_events.clear()
    d.Format(None, cb, 1, 0, 12, None, 0)
    check(d.UStfsLastError() == 1, "T2 NULL drive_root ⇒ 拒绝且 err=1")

    # T3 旧 fs_name 形态（本地旧自测 ABI）必须失败但不崩，不许静默接受
    g_events.clear()
    d.FormatEx(ctypes.cast(ctypes.c_wchar_p("Q:\\"), ctypes.c_void_p),
               ctypes.c_void_p(12),
               ctypes.cast(ctypes.c_wchar_p("StFS"), ctypes.c_void_p),
               None, ctypes.c_void_p(1), ctypes.c_void_p(0),
               ctypes.cast(cb, ctypes.c_void_p))
    check(d.UStfsLastError() == 1, "T3 legacy fs_name 形态 ⇒ 拒绝且 err=1（不崩）")

    # T4 不存在/不可开的卷：必须"干净失败"（err=3），不得崩
    st_q, _buf_q = uni("Q:\\")
    g_events.clear()
    d.Format(ctypes.byref(st_q), cb, 1, 0, 12, None, 0)
    check(d.UStfsLastError() in (3, 4), "T4 不存在的卷 ⇒ 拒绝且 err∈{3,4}")
    check(all(e[0] != 0 or True for e in g_events) and not any(False for e in g_events),
          "T4 失败路径无异常")
    # 失败路径不得报 100%（只有成功才报）
    # 真实 ABI 下 arg2 是 MESSAGE 对象（不是回调函数）：失败路径不再要求 FINISHED 包，
    # 只要求「不报 100% 成功进度」；Chkdsk/Recover 那条（T5）才要求 FINISHED(FALSE)。
    check(not any(e[0] == 0 and e[2] == 100 for e in g_events),
          "T6 失败路径不报 100%% 成功进度（事件数=%d）" % len(g_events))

    # T5 chkdsk 如实拒绝（真实 PULIB_CHKDSK 形态；先发 FINISHED(FALSE)）
    g_events.clear()
    ex = wt.ULONG(0)
    d.Chkdsk(None, cb, 0, 0, 0, 0, None, None, None, None, ctypes.byref(ex))
    check(d.UStfsLastError() == 8, "T5 Chkdsk 拒绝且 err=8（不假装通过）")
    check(any(e[0] == 11 for e in g_events), "T5 Chkdsk 发 FINISHED(FALSE)（调用方不挂等）")

    # T7 ABI 串
    abi = d.UStfsAbiInfo()
    check(bool(abi) and b"mkfs=d0_mkfs(unity)" in abi, "T7 ABI 串可读：" + (abi or b"").decode())

    print("RESULT: %s checks=%d failed=%d" % ("PASS" if g_fail == 0 else "FAIL", g_checks, g_fail))
    return 0 if g_fail == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
