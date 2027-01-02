#!/usr/bin/env python3
"""lib_lock balance / hold gate for windows-driver/stfs_win.c (stab-audit 2026-12-30).

Why this file exists
--------------------
The pre-2026-12-30 checker only counted acquire/release per function that contained
StfsWinEaCall.  It passed even though StfsWinWriteCore() returned with lib_lock held
when StfsWinCcPurge() failed (UseCc=1) -- the whole volume would deadlock.  Textual
counting cannot see branch-local returns; this version walks a small brace/if state
machine over comment/string-stripped source and tracks the *possible* held states
({False, True}) along every branch:

  * acquire via StfsWinLibCallEnter(..) / ExAcquireResourceExclusive/SharedLite(&..lib_lock)
  * release via ExReleaseResourceLite(&..lib_lock)
  * "if (StfsWinLibCallEnter(..) == FALSE) { .. }" / "if (!StfsWinLibCallEnter(..)) { .. }"
    is the failure branch (no lock held inside); the continuation after it is the
    acquired path (held=True).
  * "if (.. StfsWinLibCallEnter(..)) { .. }" is the success branch (held=True inside).
  * any 'return' reached with held=True in every (or any) live state => FAIL.
  * unlocked sensitive ktbl/api calls (MUST_LOCK_MEMBERS) => FAIL unless function is in
    ALLOW_FUNCS (mount/open/replay/teardown/query helpers whose callers are checked by
    hand or which run before the volume is published).

--selftest embeds a broken and a clean function and checks the broken one is caught.
--file may point to another copy (used for negative controls).
Gate contract: prints a line containing 'lib-lock-balance'; exit 0 only when clean.
"""
import argparse
import re
import sys
from pathlib import Path

DEF_PATH = Path(__file__).resolve().parent.parent / "windows-driver" / "stfs_win.c"

# Sensitive ktbl/api members that touch 40/70 engine state and must be called with
# lib_lock held (stab-audit #7).  Extended together with the fix that wraps them.
MUST_LOCK_MEMBERS = [
    "volume_attr_mark", "volume_state", "usn_state", "usn_read",
    "blk_alloc_space", "lock_diag",
]

# Functions allowed to call MUST_LOCK_MEMBERS outside a local lock scope.
# Each entry reviewed; keep the reason next to it.
ALLOW_FUNCS = {
    # mount / open / replay / teardown helpers: single-threaded or before the volume
    # is published; they either hold the lock via a wrapper or run during setup.
    "StfsWinAllocRebuild", "StfsWinJournalWire", "StfsWinReplayOnce",
    "StfsWinOpenVolumeBody", "StfsWinFreeDev", "StfsWinMountDevClear",
    "StfsWinShutdownVolumes",
    # group helpers: every caller holds lib_lock (CloseNow/Observe/Join/Wait paths); they may
    # call ktbl.volume_attr_mark on rollback (P1-5) inside that locked scope.
    "StfsWinGroupFinishLocked",
    # host allocation callback (40 space_used): invoked by the engine inside locked
    # operations or during mount (before the volume is published); 70 allocator state.
    "WinAllocSpaceUsed",
}

ACQ_RE = re.compile(
    r"StfsWinLibCallEnter\s*\(|"
    r"StfsWinLibCallEnterWrite\s*\(|"
    r"StfsWinLibLockAcquire\s*\(|"
    r"ExAcquireResourceExclusiveLite\s*\(\s*&[^)]*lib_lock|"
    r"ExAcquireResourceSharedLite\s*\(\s*&[^)]*lib_lock")
REL_RE = re.compile(r"ExReleaseResourceLite\s*\(\s*&[^)]*lib_lock")
CTRL_RE = re.compile(r"\b(if|for|while|switch|else)\b")
HEADER_RE = re.compile(
    r"^(?:static\s+)?(?:const\s+)?(?:NTSTATUS|VOID|void|BOOLEAN|ULONG|LONG|ULONG64|LONG64|"
    r"int|uint32_t|uint64_t|stfs_status_t|PDEVICE_OBJECT|PIRP|PVOID|PUCHAR|PCHAR|char|"
    r"size_t|struct\s+\w+|[A-Za-z_]\w*)\s*\*?\s*([A-Za-z_]\w*)\s*\(")


def strip_c(src):
    """Replace comments, string and char literals with spaces; keep line structure."""
    out = []
    ins = inc = False
    i = 0
    n = len(src)
    while i < n:
        c = src[i]
        if ins:
            if c == "\\" and i + 1 < n:
                out.append("  "); i += 2; continue
            if c == '"':
                ins = False
            out.append("\n" if c == "\n" else " "); i += 1; continue
        if inc:
            if c == "*" and i + 1 < n and src[i + 1] == "/":
                inc = False; out.append("  "); i += 2; continue
            out.append("\n" if c == "\n" else " "); i += 1; continue
        if c == "/" and i + 1 < n and src[i + 1] == "/":
            while i < n and src[i] != "\n":
                out.append(" "); i += 1
            continue
        if c == "/" and i + 1 < n and src[i + 1] == "*":
            inc = True; out.append("  "); i += 2; continue
        if c == '"':
            ins = True; out.append(" "); i += 1; continue
        if c == "'":
            out.append(" "); i += 1
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    out.append("  "); i += 2; continue
                if src[i] == "'":
                    out.append(" "); i += 1; break
                out.append("\n" if src[i] == "\n" else " "); i += 1
            continue
        out.append(c); i += 1
    return "".join(out)


def find_functions(s):
    funcs = []
    i = 0
    n = len(s)
    while i < n:
        l = s[i]
        if l.lstrip().startswith("#") or not l.strip() or "{" in l or "}" in l:
            i += 1; continue
        if "(" not in l or ";" in l:
            i += 1; continue
        m = HEADER_RE.match(l.strip())
        if not m or m.group(1) in ("if", "for", "while", "switch", "return", "sizeof"):
            i += 1; continue
        j = i; found = False; bad = False
        while j < min(n, i + 30):
            if "{" in s[j]:
                found = True; break
            if ";" in s[j]:
                bad = True; break
            j += 1
        if not found or bad:
            i += 1; continue
        depth = 0; en = None
        for k in range(j, n):
            depth += s[k].count("{") - s[k].count("}")
            if depth <= 0:
                en = k; break
        if en is None:
            i += 1; continue
        funcs.append((m.group(1), i, en))
        i = en + 1
    return funcs


def analyse(raw):
    orig_lines = raw.splitlines()
    s = strip_c(raw).splitlines()
    if len(s) < len(orig_lines):
        s += [""] * (len(orig_lines) - len(s))
    funcs = find_functions(s)
    viol = []
    sens = []

    for name, st, en in funcs:
        # lock-acquire helpers return holding the acquired lock by contract
        # W1B D1c: PrepWriteLocked is called with lib_lock held and returns with it held by contract
        # (caller WriteCore releases after FCB/pos update; mirrors GroupWaitLocked).
        if name in ("StfsWinLibCallEnter", "StfsWinLibCallEnterWrite", "StfsWinLibLockAcquire",
                    "StfsWinGroupWaitLocked", "StfsWinPrepWriteLocked"):
            continue
        # WaitLocked drops lib_lock while waiting and re-acquires before returning (caller expects held)
        if name == "StfsWinGroupWaitLocked":
            continue
        root = {"open": st, "close": en, "children": []}
        stack = [root]
        for k in range(st, en + 1):
            for ch in s[k]:
                if ch == "{":
                    node = {"open": k, "close": None, "children": []}
                    stack[-1]["children"].append(node); stack.append(node)
                elif ch == "}":
                    if len(stack) > 1:
                        node = stack.pop()
                        if node["close"] is None:
                            node["close"] = k

        def check_sens(line_idx, held_states):
            for mm in re.finditer(r"(?:ktbl|api)(?:->|\.)([A-Za-z_]\w*)\s*\(", s[line_idx]):
                if mm.group(1) in MUST_LOCK_MEMBERS and not any(held_states):
                    if name not in ALLOW_FUNCS:
                        sens.append((name, line_idx + 1, mm.group(1),
                                     orig_lines[line_idx].strip()[:96]))

        def eval_lines(a, b, children, held, fnname):
            states = {held}
            i = a
            while i <= b:
                child = None
                for c in children:
                    if c["open"] == i:
                        child = c; break
                if child is None:
                    l = s[i]
                    ns = set()
                    for h in states:
                        if REL_RE.search(l):
                            h = False
                        if ACQ_RE.search(l) and not re.search(r"if\s*\(", l):
                            h = True
                        if re.search(r"\breturn\b", l):
                            if h:
                                viol.append(("return-while-holding", fnname, i + 1,
                                             orig_lines[i].strip()[:100]))
                            continue
                        ns.add(h)
                    if states:
                        check_sens(i, states)
                    if not ns and re.search(r"\breturn\b", l):
                        ns = {held}   # e.g. switch-case branch returned; keep checking other cases
                    states = ns
                    i += 1
                    continue
                header = s[child["open"]]
                inner_s = child["open"] + 1
                inner_e = (child["close"] - 1) if child["close"] is not None else b
                is_fail = bool(re.search(r"if\s*\(", header) and re.search(
                    r"(?:(?:" + ACQ_RE.pattern + r").*==\s*FALSE|!\s*(?:" + ACQ_RE.pattern + r"))",
                    header))
                is_succif = bool(re.search(r"if\s*\(", header) and ACQ_RE.search(header)
                                 and not is_fail)
                after = set()
                if is_fail:
                    for h in states:
                        eval_lines(inner_s, inner_e, child["children"], h, fnname)
                    after = {True} if states else set()
                elif is_succif:
                    for h in states:
                        after |= eval_lines(inner_s, inner_e, child["children"], True, fnname)
                    after |= states
                else:
                    for h in states:
                        after |= eval_lines(inner_s, inner_e, child["children"], h, fnname)
                    if CTRL_RE.search(header):
                        after |= states
                states = after
                i = (child["close"] if child["close"] is not None else b) + 1
            return states

        eval_lines(st, en, root["children"], False, name)
    return funcs, viol, sens


def selftest():
    bad_src = (
        "static NTSTATUS T1(PIRP Irp)\n{\n    StfsWinLibCallEnter(d, TRUE);\n"
        "    if (x == 1) {\n        return StfsWinComplete(Irp, STATUS_ACCESS_DENIED, 0);\n    }\n"
        "    ExReleaseResourceLite(&d->lib_lock);\n    return STATUS_SUCCESS;\n}\n")
    good_src = (
        "static NTSTATUS T2(PIRP Irp)\n{\n    StfsWinLibCallEnter(d, TRUE);\n"
        "    if (x == 1) {\n        ExReleaseResourceLite(&d->lib_lock);\n"
        "        return StfsWinComplete(Irp, STATUS_ACCESS_DENIED, 0);\n    }\n"
        "    ExReleaseResourceLite(&d->lib_lock);\n    return STATUS_SUCCESS;\n}\n")
    fail_src = (
        "static VOID T3(void)\n{\n    if (StfsWinLibCallEnter(d, TRUE) == FALSE) {\n"
        "        return;\n    }\n    ExReleaseResourceLite(&d->lib_lock);\n}\n")
    _, v1, _ = analyse(bad_src)
    _, v2, _ = analyse(good_src)
    _, v3, _ = analyse(fail_src)
    ok = len(v1) == 1 and len(v2) == 0 and len(v3) == 0
    print("selftest: broken=%d clean=%d fail-guard=%d => %s" %
          (len(v1), len(v2), len(v3), "PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--file")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    path = Path(a.file) if a.file else DEF_PATH
    raw = path.read_text(encoding="utf-8", errors="replace")
    funcs, viol, sens = analyse(raw)
    for v in viol[:40]:
        print("  FAIL %s: %s:%d  %s" % (v[0], v[1], v[2], v[3]))
    for t in sens[:40]:
        print("  FAIL unlocked-%s: %s:%d  %s" % (t[2], t[0], t[1], t[3]))
    print("lib-lock-balance: funcs=%d violations=%d unlocked_sensitive=%d bad=%d" %
          (len(funcs), len(viol), len(sens), len(viol) + len(sens)))
    return 0 if not viol and not sens else 1


if __name__ == "__main__":
    sys.exit(main())
