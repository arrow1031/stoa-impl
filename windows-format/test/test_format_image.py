#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_format_image.py — uStfs.dll 格式化入口的 ABI 判据（按接口契约的真实形状）
====================================================================================

★★ 外部契约声明（改之前先读）★★
本文件的参数形状按本机系统格式化服务的 provider 接口契约书写（不是实现自述）：
    接口约定与本文件「契约结构体」注释一致。
关键事实（每条都有指令证据，见该文档 ②）：
  · arg1 = WSTRING*：+0x00 vptr、+0x10 WCHAR* Buffer、+0x18 ULONG Length（字符数）
    （ulib!WSTRING::QueryChCount = mov 0x18(%rcx),%eax; ret；operator== 读 +0x10）
  · arg2 = MESSAGE*（对象）：provider 通知对象在错误路径上调用其 vtable 槽位 +0x20 的显示方法
  · arg3/arg4 = 字节布尔；arg5 = ULONG MediaType；arg6 = WSTRING* Label；arg7 = ULONG ClusterSize
**禁止**从 uStfs.c / 任何实现头文件 import 声明；否则两边引用同一份错声明 = 自洽假绿。

判据（每例一个子进程；ctypes 的 access violation 会被归一成进程级 0xC0000005）：
  wstring-message    真实形状：WSTRING* + MESSAGE*(vtable+0x20 记录调用) ⇒ 必须格式化成功，
                     **且 MESSAGE 的虚方法必须被调用过**（arg2 当对象用，而不是当函数指针）
  quick-ptr          QuickFormat=0x7FFFDEAD0001（像指针的非 0 值）⇒ 该槽必须只被当布尔用，不得解引用
  message-not-fn     反向断言：arg2 传**裸函数指针** ⇒ 不得崩，且**不得被调用**（canary 必须为 0）
  compat-unistring   旧 UNICODE_STRING 形（兼容性）：只要求“不崩”，不作正确性判据
  compat-dstring     旧 DSTRING 形（兼容性）：只要求“不崩”
  exports            必需导出 Format/FormatEx/Recover；其它只记录
  legacy-rejected    旧 fs_name 形态 ⇒ 失败但不崩（防御式拒绝）

用法：
    python windows-format/test/test_format_image.py
    python windows-format/test/test_format_image.py --case wstring-message
"""

from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
DLL = HERE.parent / "build" / "uStfs.dll"

IMG_BYTES = 256 * 1024 * 1024
LABEL = "StFS-IMGFMT"
MEDIA_FIXED = 12

CB = ctypes.WINFUNCTYPE(ctypes.c_ubyte, wt.ULONG, wt.ULONG, ctypes.c_void_p)
AV_EXIT = 0xC0000005
AV_EXIT_SIGNED = AV_EXIT - (1 << 32)

g_events = []
g_state = {"msg_calls": 0, "raw_cb_calls": 0}


# ---- 契约结构体（按接口约定，不是实现自述） -------------------------------------
class WSTRING(ctypes.Structure):
    # 布局按接口约定：+0x00 对象头、+0x10 缓冲、+0x18 长度
    _fields_ = [("vptr", ctypes.c_void_p),      # +0x00
                ("unk8", ctypes.c_void_p),      # +0x08
                ("buffer", ctypes.c_void_p),    # +0x10
                ("length", ctypes.c_uint32),    # +0x18（字符数）
                ("maxlen", ctypes.c_uint32),    # +0x1c
                ("unk20", ctypes.c_void_p),     # +0x20
                ("unk28", ctypes.c_uint32)]


class UNICODE_STRING(ctypes.Structure):         # 旧猜测形，仅兼容性用例
    _fields_ = [("Length", ctypes.c_ushort),
                ("MaximumLength", ctypes.c_ushort),
                ("Buffer", ctypes.c_void_p)]


class DSTRING(ctypes.Structure):                # ReactOS 近似形，仅兼容性用例
    _fields_ = [("table", ctypes.c_void_p),
                ("unk1", ctypes.c_void_p),
                ("string", ctypes.c_void_p)]


MSG_SLOT = ctypes.CFUNCTYPE(ctypes.c_ubyte, ctypes.c_void_p,
                            ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32)
_keep = {}


def _msg_slot(this, a, b, c):
    g_state["msg_calls"] += 1
    return 1


def make_message():
    """MESSAGE 桩：vtable[4]（偏移 0x20）记录调用次数。"""
    fn = MSG_SLOT(_msg_slot)
    slots = (ctypes.c_void_p * 10)()
    for i in range(10):
        slots[i] = None
    slots[4] = ctypes.cast(fn, ctypes.c_void_p).value
    _keep["msg_fn"] = fn
    _keep["msg_vt"] = slots
    msg = ctypes.create_string_buffer(0x40)     # 对象本体，首 qword = vptr
    ctypes.memmove(msg, ctypes.byref(ctypes.c_void_p(ctypes.cast(slots, ctypes.c_void_p).value)), 8)
    return msg


def make_wstring(s, with_vtable=True):
    buf = ctypes.create_unicode_buffer(s)
    ws = WSTRING()
    ctypes.memset(ctypes.byref(ws), 0, ctypes.sizeof(ws))
    if with_vtable:
        vt = (ctypes.c_void_p * 10)()
        _keep["wstr_vt_" + s] = vt
        ws.vptr = ctypes.cast(vt, ctypes.c_void_p).value
    ws.buffer = ctypes.cast(buf, ctypes.c_void_p).value
    ws.length = len(s)
    ws.maxlen = len(s) + 1
    _keep["wbuf_" + s] = buf
    return ws


def make_unistring(s):
    buf = ctypes.create_unicode_buffer(s)
    us = UNICODE_STRING(len(s) * 2, (len(s) + 1) * 2, ctypes.cast(buf, ctypes.c_void_p))
    _keep["ubuf_" + s] = buf
    return us


def make_dstring(s):
    buf = ctypes.create_unicode_buffer(s)
    ds = DSTRING(None, None, ctypes.cast(buf, ctypes.c_void_p))
    _keep["dbuf_" + s] = buf
    return ds


def _raw_cb(cmd, ln, info):
    g_state["raw_cb_calls"] += 1
    return 1


def on_packet(cmd, packet_length, info):
    pct = None
    if cmd == 0 and info:
        pct = ctypes.cast(info, ctypes.POINTER(wt.ULONG)).contents.value
    g_events.append((cmd, packet_length, pct))
    return 1


def call_guarded(fn, *args):
    try:
        return fn(*args)
    except OSError as e:
        msg = str(e)
        if ("access violation" in msg) or (getattr(e, "winerror", None) == AV_EXIT):
            print("ABI-AV: %s" % msg, flush=True)
            raise SystemExit(AV_EXIT_SIGNED)
        raise


def open_dll():
    d = ctypes.WinDLL(str(DLL))
    # 真实 7 参（逐字形状见文件头）；QuickFormat 用 64 位传以便投毒
    d.Format.argtypes = [ctypes.c_void_p, ctypes.c_void_p,
                         ctypes.c_ulonglong, ctypes.c_ubyte,
                         wt.ULONG, ctypes.c_void_p, wt.ULONG]
    d.Format.restype = ctypes.c_ubyte
    d.UStfsAbiInfo.restype = ctypes.c_char_p
    d.UStfsLastErrorText.restype = ctypes.c_char_p
    d.UStfsLastError.restype = ctypes.c_long
    return d


def open_dll_legacy():
    d = ctypes.WinDLL(str(DLL))
    d.FormatEx.argtypes = [wt.LPWSTR, wt.ULONG, wt.LPWSTR, wt.LPWSTR,
                           ctypes.c_ubyte, wt.ULONG, CB]
    d.FormatEx.restype = None
    return d


def make_img():
    fd, path = tempfile.mkstemp(prefix="ustfs-imgfmt-", suffix=".img")
    os.close(fd)
    with open(path, "wb") as f:
        f.write(b"\0" * IMG_BYTES)
    return path


def ext_root(path):
    return "\\\\?\\" + os.path.abspath(path)


def verify_image(path, checks):
    with open(path, "rb") as f:
        sec0 = f.read(512)
        f.seek(1024)
        sup = f.read(512)
    checks.append((len(sec0) == 512 and sec0[510:512] == b"\x55\xAA", "first sector 0x55AA"))
    checks.append((sec0[3:11] == b"STFS    ", "OEM STFS (got %r)" % (sec0[3:11],)))
    checks.append((sup[:8] == b"STFSLDG1", "superblock STFSLDG1 (got %r)" % (sup[:8],)))


def run_case(root_kind, quick, msg_kind):
    """msg_kind: object | rawfn"""
    checks = []
    path = make_img()
    try:
        d = open_dll()
        root_s = ext_root(path)
        if root_kind == "wstring":
            root_ptr = ctypes.byref(make_wstring(root_s))
        elif root_kind == "unistring":
            root_ptr = ctypes.byref(make_unistring(root_s))
        else:
            root_ptr = ctypes.byref(make_dstring(root_s))

        if msg_kind == "object":
            msg = make_message()
            msg_ptr = ctypes.cast(msg, ctypes.c_void_p)
        else:
            fn = CB(_raw_cb)
            _keep["raw_cb"] = fn
            msg_ptr = ctypes.cast(fn, ctypes.c_void_p)

        lab = make_wstring(LABEL)
        lab_ptr = ctypes.byref(lab)

        g_events.clear()
        g_state["msg_calls"] = 0
        g_state["raw_cb_calls"] = 0
        rv = call_guarded(d.Format, root_ptr, msg_ptr, quick, 0, MEDIA_FIXED, lab_ptr, 0)
        err = d.UStfsLastError()
        checks.append((rv == 1, "Format -> TRUE (got %r)" % (rv,)))
        checks.append((err == 0, "UStfsLastError==0 (got %d)" % err))
        if err == 0:
            verify_image(path, checks)
        return checks, err
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


# ---- 用例 -------------------------------------------------------------------
REQUIRED = ["Format", "FormatEx", "Recover"]
OPTIONAL = ["Chkdisk", "Chkdsk", "ChkdskEx", "Extend",
            "GetFilesystemInformation", "GetFsFormatOptions"]


def case_exports():
    checks = []
    d = open_dll()
    for n in REQUIRED:
        try:
            getattr(d, n)
            checks.append((True, "required %s" % n))
        except AttributeError:
            checks.append((False, "required %s MISSING" % n))
    present = [n for n in OPTIONAL if hasattr(d, n)]
    print("OPTIONAL-EXPORTS %r" % (present,))
    return checks


def case_wstring_message():
    checks, err = run_case("wstring", 1, "object")
    checks.append((g_state["msg_calls"] >= 1,
                   "MESSAGE vtable+0x20 called (got %d) -> arg2 must be used as OBJECT"
                   % g_state["msg_calls"]))
    return checks


def case_quick_ptr():
    checks, err = run_case("wstring", 0x00007FFFDEAD0001, "object")
    return checks


def case_message_not_fn():
    checks, err = run_case("wstring", 1, "rawfn")
    checks.append((g_state["raw_cb_calls"] == 0,
                   "raw function ptr in arg2 must NOT be called (got %d)"
                   % g_state["raw_cb_calls"]))
    return checks


def case_compat_unistring():
    checks, err = run_case("unistring", 1, "object")
    return checks[:1] + checks[1:2]      # 只要求“不崩 + 有明确返回”，不作正确性判据


def case_compat_dstring():
    checks, err = run_case("dstring", 1, "object")
    return checks[:2]


def case_legacy_rejected():
    checks = []
    path = make_img()
    try:
        d = open_dll_legacy()
        cb = CB(on_packet)
        g_events.clear()
        call_guarded(d.FormatEx, ctypes.c_wchar_p(ext_root(path)), 12,
                     ctypes.c_wchar_p("StFS"), ctypes.c_wchar_p(LABEL), 1, 0, cb)
        err = d.UStfsLastError()
        checks.append((err != 0, "legacy fs_name shape rejected cleanly (err=%d)" % err))
        return checks
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def case_wild_object():
    """① 野指针当对象：arg2 = 0x1（明确不可读）。要求：不崩、无调用、校验位报 0。"""
    checks = []
    d = open_dll()
    path = make_img()
    try:
        root = make_wstring(ext_root(path))
        lab = make_wstring(LABEL)
        g_state["msg_calls"] = 0
        rv = call_guarded(d.Format, ctypes.byref(root), ctypes.c_void_p(0x1),
                          1, 0, MEDIA_FIXED, ctypes.byref(lab), 0)
        err = d.UStfsLastError()
        txt = (d.UStfsLastErrorText() or b"").decode("utf-8", "replace")
        info = (d.UStfsAbiInfo() or b"").decode("utf-8", "replace")
        # INFO（不计红）：按裁定，MESSAGE 只是进度/错误显示，伪造它不得让格式化失败；
        #   正确语义是“校验失败 -> 跳过回调 -> 继续格式化 -> 留可见记录(MsgVtOk=0)”。
        print("  INFO   format continued with wild arg2: rv=%r err=%d" % (rv, err))
        checks.append((g_state["msg_calls"] == 0, "no MESSAGE call happened (got %d)"
                       % g_state["msg_calls"]))
        tok = None
        for s in (txt, info):
            for part in s.replace(";", " ").replace(",", " ").split():
                if part.startswith("MsgVtOk="):
                    tok = part
        checks.append((tok == "MsgVtOk=0",
                       "impl reports MsgVtOk=0 (got %r; fail-closed: missing signal counts as red)"
                       % (tok,)))
        return checks
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def case_dangling_wstring():
    """② 有对象没指针：调用方缓冲在返回后被毁/被释放，实现必须用自己复制的副本。"""
    checks = []
    k32 = ctypes.windll.kernel32
    k32.VirtualAlloc.restype = ctypes.c_void_p
    k32.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wt.DWORD, wt.DWORD]
    k32.VirtualFree.argtypes = [ctypes.c_void_p, ctypes.c_size_t, wt.DWORD]
    size = 4096
    page = k32.VirtualAlloc(None, size, 0x1000, 0x04)
    path = make_img()
    path2 = make_img()
    try:
        root_s = ext_root(path)
        need = (len(root_s) + 1) * 2
        ws = WSTRING()
        ctypes.memset(ctypes.byref(ws), 0, ctypes.sizeof(ws))
        vt = (ctypes.c_void_p * 10)()
        _keep["wvt_dangling"] = vt
        ws.vptr = ctypes.cast(vt, ctypes.c_void_p).value
        ws.buffer = ctypes.cast(page, ctypes.c_void_p).value
        ws.length = len(root_s)
        ws.maxlen = len(root_s) + 1
        src = ctypes.create_unicode_buffer(root_s)
        _keep["dangling_src"] = src
        ctypes.memmove(page, src, need)
        d = open_dll()
        msg = make_message()
        lab = make_wstring(LABEL)
        rv1 = call_guarded(d.Format, ctypes.byref(ws), ctypes.cast(msg, ctypes.c_void_p),
                           1, 0, MEDIA_FIXED, ctypes.byref(lab), 0)
        err1 = d.UStfsLastError()
        checks.append((rv1 == 1 and err1 == 0, "first Format ok (rv=%r err=%d)" % (rv1, err1)))
        if err1 == 0:
            verify_image(path, checks)
        # —— 立刻毁掉调用方缓冲，再触发实现“再次使用” ——
        ctypes.memset(page, 0xAA, size)
        k32.VirtualFree(ctypes.c_void_p(page), 0, 0x8000)   # MEM_RELEASE
        info = (d.UStfsAbiInfo() or b"").decode("utf-8", "replace")
        txt = (d.UStfsLastErrorText() or b"").decode("utf-8", "replace")
        checks.append(("\ufffd" not in info and "\ufffd" not in txt,
                       "no garbage in post-free text (info=%r txt=%r)" % (info[:40], txt[:40])))
        # 旧指针已释放；用全新参数再格式化一次，若实现存了原指针这里会崩/用错路径
        root2 = make_wstring(ext_root(path2))
        rv2 = call_guarded(d.Format, ctypes.byref(root2), ctypes.cast(msg, ctypes.c_void_p),
                           1, 0, MEDIA_FIXED, ctypes.byref(lab), 0)
        err2 = d.UStfsLastError()
        checks.append((rv2 == 1 and err2 == 0, "second Format with fresh args ok (rv=%r err=%d)"
                       % (rv2, err2)))
        if err2 == 0:
            verify_image(path2, checks)
        return checks
    finally:
        for p in (path, path2):
            try:
                os.remove(p)
            except OSError:
                pass


class OPTIONS(ctypes.Structure):
    # provider 接口的 opts：+0x00 种类 / +0x04 标志 / +0x10 簇 / +0x18 媒体
    _fields_ = [("kind", ctypes.c_ubyte), ("pad0", ctypes.c_ubyte * 3),
                ("flags", ctypes.c_ubyte), ("pad1", ctypes.c_ubyte * 11),
                ("cluster", ctypes.c_uint32), ("pad2", ctypes.c_uint32),
                ("media", ctypes.c_uint32), ("pad3", ctypes.c_uint32)]


def open_dll_ex():
    d = ctypes.WinDLL(str(DLL))
    d.FormatEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, wt.ULONG]
    d.FormatEx.restype = ctypes.c_ubyte
    d.UStfsAbiInfo.restype = ctypes.c_char_p
    d.UStfsLastErrorText.restype = ctypes.c_char_p
    d.UStfsLastError.restype = ctypes.c_long
    return d


def _et(kind, cluster, media=MEDIA_FIXED):
    o = OPTIONS()
    ctypes.memset(ctypes.byref(o), 0, ctypes.sizeof(o))
    o.kind = kind & 0xFF
    o.flags = 0
    o.cluster = cluster
    o.media = media
    return o


def _run_ex(kind, cluster):
    checks = []
    path = make_img()
    try:
        d = open_dll_ex()
        root = make_wstring(ext_root(path))
        msg = make_message()
        o = _et(kind, cluster)
        rv = call_guarded(d.FormatEx, ctypes.byref(root), ctypes.cast(msg, ctypes.c_void_p),
                          ctypes.byref(o), 0)
        err = d.UStfsLastError()
        checks.append((rv == 1, "FormatEx -> TRUE (got %r)" % (rv,)))
        checks.append((err == 0, "err==0 (got %d)" % err))
        if err == 0:
            verify_image(path, checks)
        return checks
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


def case_formatex_primary():
    c = _run_ex(2, 4096)
    return c


def case_formatex_cluster_zero():
    c = _run_ex(2, 0)
    return c


def case_formatex_kind_tristate():
    out = []
    for k in (0, 1, 2, 0x7F):
        c = _run_ex(k, 0)
        out.append((c[-1][0] and c[0][0], "kind=%d survives (rv/err=%r)" % (k, c[0][0])))
    return out


def case_format_compat():
    c, err = run_case("wstring", 1, "object")
    return c[:2]


ROOTS_ACCEPT = ["\\\\??\\Volume{440288f5-0000-0000-0000-100000000000}\\",
                "\\\\Device\\HarddiskVolume7\\",
                "X:\\",
                "\\\\?\\Volume{440288f5-0000-0000-0000-100000000000}\\"]
ROOTS_REJECT = ["", "\\\\", "abc", "a" * 40000]


def _ex_root(root_s, kind=2, cluster=0):
    d = open_dll_ex()
    o = _et(kind, cluster)
    ws = make_wstring(root_s)
    msg = make_message()
    g_state["msg_calls"] = 0
    rv = call_guarded(d.FormatEx, ctypes.byref(ws), ctypes.cast(msg, ctypes.c_void_p),
                      ctypes.byref(o), 0)
    err = d.UStfsLastError()
    txt = (d.UStfsLastErrorText() or b"").decode("utf-8", "replace")
    info = (d.UStfsAbiInfo() or b"").decode("utf-8", "replace")
    return rv, err, txt, info


def case_accept_roots():
    checks = []
    for r in ROOTS_ACCEPT:
        rv, err, txt, info = _ex_root(r)
        blob = (txt + " " + info).lower()
        bad = ("undecodable" in blob) or ("root-shape" in blob)
        checks.append((not bad, "accepted %r (rv=%r err=%d text=%r)" % (r[:28], rv, err, txt[:40])))
    return checks


def case_reject_roots():
    checks = []
    for r in ROOTS_REJECT:
        rv, err, txt, info = _ex_root(r)
        checks.append((err != 0, "rejected cleanly %r (err=%d)" % (r[:20], err)))
    return checks


def case_msg_proc():
    checks = []
    path = make_img()
    try:
        rv, err, txt, info = _ex_root(ext_root(path))
        checks.append((g_state["msg_calls"] >= 1,
                       "notification object method called (got %d)" % g_state["msg_calls"]))
        blob = txt + " " + info
        import re as _re
        m = _re.search(r"MsgDispN=(\d+)", blob)
        if m:
            checks.append((int(m.group(1)) >= 1, "MsgDispN>=1 (got %s)" % m.group(1)))
        else:
            checks.append((False, "MsgDispN not reported (fail-closed)"))
        return checks
    finally:
        try:
            os.remove(path)
        except OSError:
            pass


EXTRA_CASES = {
    "formatex-primary": case_formatex_primary,
    "formatex-cluster-zero": case_formatex_cluster_zero,
    "formatex-kind-tristate": case_formatex_kind_tristate,
    "format-compat": case_format_compat,
    "accept-roots": case_accept_roots,
    "reject-roots": case_reject_roots,
    "msg-proc": case_msg_proc,
}

CASES = {
    "exports": case_exports,
    "wstring-message": case_wstring_message,
    "quick-ptr": case_quick_ptr,
    "message-not-fn": case_message_not_fn,
    "compat-unistring": case_compat_unistring,
    "compat-dstring": case_compat_dstring,
    "legacy-rejected": case_legacy_rejected,
    "wild-object": case_wild_object,
    "dangling-wstring": case_dangling_wstring,
}
ORDER = ["exports", "wstring-message", "quick-ptr", "message-not-fn",
         "compat-unistring", "compat-dstring", "legacy-rejected",
         "wild-object", "dangling-wstring",
         "formatex-primary", "formatex-cluster-zero", "formatex-kind-tristate", "format-compat",
         "accept-roots", "reject-roots", "msg-proc"]
CASES.update(EXTRA_CASES)


def run_child(name):
    if not DLL.is_file():
        print("MISSING-DLL %s" % DLL)
        print("RESULT: FAIL checks=0 failed=1")
        return 1
    checks = CASES[name]()
    bad = sum(1 for c in checks if not c[0])
    for ok, label in checks:
        print("  %s %s" % ("OK  " if ok else "FAIL", label))
    print("RESULT: %s checks=%d failed=%d" % ("PASS" if bad == 0 else "FAIL", len(checks), bad))
    return 0 if bad == 0 else 1


def main():
    if "--case" in sys.argv:
        return run_child(sys.argv[sys.argv.index("--case") + 1])
    print("== uStfs.dll 格式化入口 ABI（真实形状按接口契约）==")
    print("   DLL = %s" % DLL)
    env = dict(os.environ)
    env["PYTHONIOENCODING"] = "utf-8"
    failed = 0
    results = []
    for name in ORDER:
        p = subprocess.run([sys.executable, str(pathlib.Path(__file__).resolve()),
                            "--case", name],
                           capture_output=True, text=True, encoding="utf-8",
                           errors="replace", env=env)
        rc = (p.returncode or 0) & 0xFFFFFFFF
        ok = rc == 0 and ("RESULT: PASS" in (p.stdout or ""))
        note = ""
        if rc == AV_EXIT:
            note = "  <-- ABI 错位导致的 AV（0xC0000005）"
        results.append((name, ok, rc))
        if ok:
            print("  [OK]   %-18s rc=0x%08X" % (name, rc))
        else:
            failed += 1
            print("  [FAIL] %-18s rc=0x%08X%s" % (name, rc, note))
            for line in (p.stdout or "").strip().splitlines()[-10:]:
                print("         | " + line)
            for line in (p.stderr or "").strip().splitlines()[-3:]:
                print("         ! " + line)
    print()
    print("RESULT: %s cases=%d failed=%d"
          % ("PASS" if failed == 0 else "FAIL", len(ORDER), failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
