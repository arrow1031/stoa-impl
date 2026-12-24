#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""机械判据：区分「名字像释放」与「真的释放」。

背景（2026-11-12 审计，07-80-90-D0-审计-2026-11-12.md 第 0 节）：
本仓大量函数名叫 free / drop / evict，但做的是「找空槽」「谓词」「只读报告」。
把它们当归还路径读，会把「没有归还路径」读成「归还路径有 N 条」；反过来，
一个名字看不出释放的函数若真的调了归还面，才是要按 B10 留痕 + 完整段审的对象。

两条判据（都对 80 / 90 / D0 的 *.c 全量扫，含 test）：
  A. 名字含 free|release|evict|reclaim|recycle|discard|drop，函数体里没有任何
     归还面调用  =>  疑似命名陷阱，列入 baseline 供人复核（每条必须带结论）。
  B. 函数体里有归还面调用（不管名字）=> 真归还路径，必须过 B10 留痕 + 完整段判据。

归还面符号（与审计 2.1 同一张清单）：
  free_clusters / release_clusters / object_release / object_free /
  stfs_meta_object_free / blk_alloc_release / stfs_alloc_*free / stfs_defrag_block

闸门口径：A 与 B 都进 baseline（B 也要复核——40 那两次泄漏正是 B 的形态）。
新增未复核项 => 红；baseline 里消失的项 => 也红（防止 baseline 腐烂成「许可清单」）。
baseline 行格式：  A <路径>:<函数名>   # <结论>
                  B <路径>:<函数名>   # <结论：交还什么、走哪条留痕通道>
  --selftest  变异自测：植入一条陷阱 A 与一条真归还 B，必须都被抓到。
"""
import sys
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
PKGS = ["80-翻译层与热缓存", "90-程序文件夹优化", "D0-卷与分区管理"]
BASELINE = ROOT / "verify" / "release-paths-baseline.txt"

NAME_TOKENS = ["free", "release", "evict", "reclaim", "recycle", "discard", "drop"]
RELEASE_TOKENS = ["free_clusters", "release_clusters", "object_release", "object_free",
                  "stfs_meta_object_free", "blk_alloc_release", "stfs_defrag_block"]
KW = set(["if", "while", "for", "switch", "return", "sizeof", "else", "do",
          "defined", "case", "typedef"])


def strip_comments_and_strings(s):
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == "/" and i + 1 < n and s[i + 1] == "*":
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif c == "/" and i + 1 < n and s[i + 1] == "/":
            j = s.find(chr(10), i + 2)
            i = n if j < 0 else j
            out.append(" ")
        elif c == chr(34) or c == chr(39):
            q = c
            i += 1
            while i < n:
                if s[i] == chr(92):
                    i += 2
                    continue
                if s[i] == q:
                    i += 1
                    break
                i += 1
            out.append(" ")
        else:
            out.append(c)
            i += 1
    return "".join(out)


def match_brace(text, start):
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    return -1


def find_defs(clean):
    funcs = []
    pos = 0
    for line in clean.split(chr(10)):
        start = pos
        pos += len(line) + 1
        if not line or (not line[0].isalpha() and line[0] != "_"):
            continue
        p = line.find("(")
        if p <= 0:
            continue
        k = p - 1
        while k >= 0 and line[k].isspace():
            k -= 1
        e = k + 1
        while k >= 0 and (line[k].isalnum() or line[k] == "_"):
            k -= 1
        name = line[k + 1:e]
        if not name or name in KW:
            continue
        i = start + p
        depth = 0
        while i < len(clean):
            if clean[i] == "(":
                depth += 1
            elif clean[i] == ")":
                depth -= 1
                if depth == 0:
                    i += 1
                    break
            elif clean[i] == ";" and depth == 0:
                break
            i += 1
        while i < len(clean) and clean[i].isspace():
            i += 1
        if i >= len(clean) or clean[i] != "{":
            continue
        end = match_brace(clean, i)
        if end < 0:
            continue
        funcs.append((name, clean[i:end + 1]))
    return funcs


def idents(body):
    toks, cur = [], []
    for ch in body:
        if ch.isalnum() or ch == "_":
            cur.append(ch)
        else:
            if cur:
                toks.append("".join(cur))
                cur = []
    if cur:
        toks.append("".join(cur))
    return toks


def release_hits(body):
    hits = set()
    for t in idents(body):
        if t in RELEASE_TOKENS:
            hits.add(t)
        elif t.startswith("stfs_alloc_") and t.endswith("free"):
            hits.add(t)
    return sorted(hits)


def scan_text(text, label):
    clean = strip_comments_and_strings(text)
    funcs = find_defs(clean)
    traps, releases = [], []
    for name, body in funcs:
        low = name.lower()
        syms = release_hits(body)
        if any(t in low for t in NAME_TOKENS) and not syms:
            traps.append((label, name))
        if syms:
            releases.append((label, name, syms))
    return funcs, traps, releases


def scan_tree(root, pkgs):
    funcs, traps, releases = [], [], []
    for pkg in pkgs:
        d = root / pkg
        if not d.is_dir():
            continue
        for f in sorted(d.rglob("*.c")):
            rel = f.relative_to(root).as_posix()
            try:
                text = f.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            fs_, ts, rs = scan_text(text, rel)
            funcs += [(rel, n) for n, _ in fs_]
            traps += ts
            releases += rs
    return funcs, traps, releases


def load_baseline(path):
    out = set()
    if not path.is_file():
        return out
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        key = line.split("#", 1)[0].strip()
        if key:
            out.add(key)
    return out


def selftest():
    trap_src = "static stfs_tl_gen_slot_t *tl_gen_free(stfs_tl_gen_map_t *m)" + chr(10)
    trap_src += "{" + chr(10) + "    return m->slots;" + chr(10) + "}" + chr(10)
    real_src = "static void tl_obj_dispose(host_t *h, obj_t *o)" + chr(10)
    real_src += "{" + chr(10) + "    h->free_clusters(o->start, o->count);" + chr(10) + "}" + chr(10)
    plain_src = "static void tl_noop(void)" + chr(10) + "{" + chr(10) + "}" + chr(10)
    _, t1, r1 = scan_text(trap_src, "selftest")
    _, t2, r2 = scan_text(real_src, "selftest")
    _, t3, r3 = scan_text(plain_src, "selftest")
    ok_trap = [x[1] for x in t1] == ["tl_gen_free"]
    ok_real = len(r2) == 1 and r2[0][1] == "tl_obj_dispose"
    ok_plain = (not t3) and (not r3)
    ok = ok_trap and ok_real and ok_plain
    print("--selftest：A 陷阱 " + str([x[1] for x in t1]) + " / B 真归还 "
          + str([x[1] for x in r2]) + " / C 无关函数 " + str(len(t3) + len(r3))
          + " => " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


def main():
    if "--selftest" in sys.argv:
        return selftest()
    root = ROOT
    if "--root" in sys.argv:
        root = pathlib.Path(sys.argv[sys.argv.index("--root") + 1])
    funcs, traps, releases = scan_tree(root, PKGS)
    base = load_baseline(BASELINE)
    curA = set("A %s:%s" % (lbl, nm) for lbl, nm in traps)
    curB = set("B %s:%s" % (lbl, nm) for lbl, nm, _ in releases)
    cur = curA | curB
    new = sorted(cur - base)
    gone = sorted(base - cur)
    print("扫描函数定义 %d 个（80/90/D0 的 *.c，含 test）" % len(funcs))
    print("")
    print("[A] 疑似命名陷阱（名字像释放，体内无归还面调用）%d 处：" % len(traps))
    for lbl, nm in sorted(traps):
        key = "A %s:%s" % (lbl, nm)
        mark = "  " if key in base else "!!"
        print("  %s %s:%s" % (mark, lbl, nm))
    print("")
    print("[B] 真归还路径（体内有归还面调用，不管名字）%d 处：" % len(releases))
    for lbl, nm, syms in sorted(releases):
        key = "B %s:%s" % (lbl, nm)
        mark = "  " if key in base else "!!"
        print("  %s %s:%s  ->  %s" % (mark, lbl, nm, ", ".join(syms)))
    if not releases:
        print("  （无：本三包没有任何函数调用归还面）")
    rc = 0
    if new:
        print("")
        print("新增未复核项 %d 条（复核后写进 baseline 并附结论）：" % len(new))
        for k in new:
            print("  + " + k)
        rc = 1
    if gone:
        print("")
        print("baseline 里已消失的项 %d 条（改名/删除 => 同步 baseline，别让它腐烂）：" % len(gone))
        for k in gone:
            print("  - " + k)
        rc = 1
    if rc == 0:
        print("")
        print("与 baseline 一致（A %d + B %d 条已复核）" % (len(curA), len(curB)))
    return rc


if __name__ == "__main__":
    sys.exit(main())
