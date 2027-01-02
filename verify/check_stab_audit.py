#!/usr/bin/env python3
"""Static regression checks for stab-audit 2026-12-30 batch A fixes (#1/#4/#5/#6/#9).

Not a behavioural slice test (those need the slice harness); these textual invariants
guard the exact regressions that were fixed and are cheap enough for every commit:
  #1 failed RELEASE_VOLUME must restore prev (no hard-coded 1 on failure paths).
  #4 CreateBody must check volume_locked + count file_objects before stream/FCB alloc,
     and must decrement on unbound failure.
  #5/#9 DirControl must not return BUFFER_TOO_SMALL directly inside the alloc loop;
     overflow rollback must include dir_more (was_more snapshot/restore).
  #6 FormatVolIoctl must pass real opts (no probe shadow; label guarded by lab_len).
Usage: python verify/check_stab_audit.py [--file PATH]
"""
import argparse
import re
from pathlib import Path

DEF = Path(__file__).resolve().parent.parent / "windows-driver" / "stfs_win.c"


def func_body(text, name):
    m = re.search(r"^[A-Za-z_][^\n]*\b" + re.escape(name) + r"\s*\([^;]*\)\s*\n?\{", text, re.M)
    if not m:
        # try header with return type on same line containing '(' and later '{'
        m = re.search(r"^[^\n#]*\b" + re.escape(name) + r"\s*\([^\n]*\n?\{", text, re.M)
    if not m:
        return ""
    start = m.start()
    i = text.find("{", m.end() - 1)
    depth = 0
    j = i
    while j < len(text):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[start:j + 1]
        j += 1
    return text[start:]


def check(text):
    errs = []
    body = func_body(text, "StfsWinVolCloseForRelease")
    if not body:
        errs.append("missing StfsWinVolCloseForRelease")
    else:
        if body.count("StfsWinVolReleaseAbort(dd, prev)") < 4:
            errs.append("#1/#3: failure paths do not restore prev (expected >=4 ReleaseAbort calls)")
        if "InterlockedExchange(&dd->volume_locked, 1)" in body:
            errs.append("#1: hard-coded volume_locked=1 remains in VolCloseForRelease")
        # Prepare/Commit split: stream teardown & volume_close must precede VPB_MOUNTED clear
        pos_vpb = body.find("~VPB_MOUNTED")
        pos_str = body.find("StfsWinStreamTeardownVolume(")
        pos_cls = body.find("StfsWinEaCallEx((uint32_t)STFS_OP_VOLUME_CLOSE")
        _mcl = re.search(r"\b(?:d|dd|dev)->api->volume_close\s*\(", body)
        if pos_cls < 0 and _mcl is not None: pos_cls = _mcl.start()
        if min(pos_vpb, pos_str, pos_cls) < 0 or not (pos_str < pos_vpb and pos_cls < pos_vpb):
            errs.append("#3: Prepare steps (stream teardown/volume_close) must precede VPB_MOUNTED clear")
        helpers = text[text.find("static LONG StfsWinVolLockTry"):text.find("static NTSTATUS StfsWinVolCloseForRelease")]
        if ("InterlockedCompareExchange(&d->volume_locked, 2, 1)" not in helpers or
            "InterlockedExchange(&d->volume_locked, prev)" not in helpers):
            errs.append("#3/I3: volstate helpers missing expected transitions")

    # #1 复测（2026-12-30）：RELEASE 入口的 busy 检查必须是纯读；CAS(1,0)==2 会在 state=0 时
    # 把 0 改成 1（副作用），Begin 记 prev=1、失败回滚后卷被永久锁死。
    if "volume_locked, 1, 0) == 2" in text:
        errs.append("#1: busy check mutates volume_locked via CAS(1,0) == 2 (must be pure read)")
    if text.count("InterlockedCompareExchange(&rdd->volume_locked, 0, 0) == 2") != 2:
        errs.append("#1: expected two pure-read RELEASE busy checks")

    body = func_body(text, "StfsWinCreateBody")
    if not body:
        errs.append("missing StfsWinCreateBody")
    else:
        pos_chk = body.find("InterlockedCompareExchange(&d->volume_locked, 0, 0)")
        pos_inc = body.find("InterlockedIncrement(&d->file_objects)")
        pos_stream = body.find("StfsWinStreamAcquire(")
        pos_fcb = body.find("StfsWinFcbNew(")
        if min(pos_chk, pos_inc, pos_stream, pos_fcb) < 0:
            errs.append("#4: expected admission/stream/fcb markers not found")
        elif not (pos_chk < pos_stream and pos_inc < pos_stream and pos_chk < pos_fcb and pos_inc < pos_fcb):
            errs.append("#4: volume_locked check / file_objects increment must precede stream/FCB alloc")
        if body.count("InterlockedIncrement(&d->file_objects)") != 2:
            errs.append("#4: expected two file_objects increments (leaf-path admission + root/relative admission)")
        if body.find("StfsWinCreateLeafEx(") < 0 or body.find("InterlockedIncrement(&d->file_objects)") > body.find("StfsWinCreateLeafEx("):
            errs.append("#4: leaf-path admission/file_objects increment must precede StfsWinCreateLeafEx")
        if "InterlockedDecrement(&d->file_objects)" not in body or "life_counted != 0u && bound == 0u" not in body:
            errs.append("#4: unbound failure rollback of file_objects missing")
        if "bound = 1u;" not in body:
            errs.append("#4: bound sentinel not set on binding")

    body = func_body(text, "StfsWinDirControl")
    if not body:
        errs.append("missing StfsWinDirControl")
    else:
        if "return StfsWinComplete(Irp, STATUS_BUFFER_TOO_SMALL" in body:
            errs.append("#5: direct BUFFER_TOO_SMALL return inside DirControl (leaks u8/w16)")
        if "was_more = f->dir_more" not in body or "f->dir_more = was_more;" not in body:
            errs.append("#9: dir_more snapshot/restore missing on overflow")
        if "f->dir_dots--;" not in body:
            errs.append("#5/#9: dot overflow rollback missing")
        if body.count("ExFreePoolWithTag(u8, STFS_WIN_TAG)") < 2:
            errs.append("#5: out must free u8 (and success path too)")

    body = func_body(text, "StfsWinFormatVolIoctl")
    if not body:
        errs.append("missing StfsWinFormatVolIoctl")
    else:
        if re.search(r"\bstfs_volume_format_options_t\s+probe\b", body):
            errs.append("#6/I2: probe shadow struct still present")
        if "format_check(&opts, inlen" not in body:
            errs.append("#6: format_check must validate the real opts struct")
        if "opts.label            = (lab_len != 0u) ? lab : NULL;" not in body:
            errs.append("#6: opts.label must be non-NULL when label_len != 0")
        if "opts.ctx_storage      = (void *)memblk;" not in body:
            errs.append("#6/I2: opts.ctx_storage must be the real memblk before volume_format")
    return errs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--file")
    a = ap.parse_args()
    path = Path(a.file) if a.file else DEF
    errs = check(path.read_text(encoding="utf-8", errors="replace"))
    for e in errs:
        print("  FAIL " + e)
    print("stab-audit-checks: %s (%d failures)" % ("FAIL" if errs else "OK", len(errs)))
    return 1 if errs else 0


if __name__ == "__main__":
    raise SystemExit(main())
