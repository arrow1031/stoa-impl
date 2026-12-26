#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""verify/ktbl_members.py —— 内核子表成员分档 ↔ `stfs.h` 成员表对不对得上。

为什么需要这道闸（不是风格检查，是 BSOD 检查）：
  驱动挂载时对 `stfs_kernel_v1_t` 做 fail-closed 校验；哪几个成员是**必需**（缺一个就拒挂）、
  哪几个是**可选**（缺了降级），如果和契约的成员表对不上，就是「用到了但没验」或「验了不存在的」。

★2026-12-16（ktbl 握手重构后）：判据的**比对对象**变了 ——
  · 改前：驱动里手抄的 NULL 校验单（`StfsWinKernelNullCount`）+ `STFS_WIN_KTBL_MEMBERS_EXPECTED`；
  · 改后：`windows-driver/ktbl_handshake.h` 的**两张宏单**（唯一来源）：
      `STFS_WIN_KTBL_REQUIRED_MEMBERS(X)` / `STFS_WIN_KTBL_OPTIONAL_MEMBERS(X)`
    （`StfsWinKernelNullCount` 已删；必需前缀 `STFS_WIN_KTBL_REQUIRED_BYTES` 与逐成员边界断言在头里编译期钉住）。

判据（四向，缺一不可）：
  ① `REQUIRED ∪ OPTIONAL == stfs.h` 的 `stfs_kernel_v1_t` 成员全集（不多不少）
  ② 两张单不相交
  ③ `len(REQUIRED) == STFS_WIN_KTBL_MEMBERS_EXPECTED`
  ④ 契约明写「可空」的成员**不得**出现在 REQUIRED 里（可空 ⇒ 只能是可选）

负对照（`--self-test`）：五处人造错，必须各自红 —— 闸自己不会红 = 闸没牙。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HDR = ROOT / "fs-api-design" / "stfs.h"
DRV = ROOT / "windows-driver" / "stfs_win.c"
KTBL_H = ROOT / "windows-driver" / "ktbl_handshake.h"

#: 可空记号（契约里表达「NULL = 不提供/不认识 ⇒ 调用方跳过」的说法）。
NULLABLE_MARKERS = ("可空", "可为 NULL", "可为NULL", "NULL 表示", "NULL = 该实现")


def members_with_docs(text: str):
    """解析 `stfs_kernel_v1_t` 的成员，并带出每个成员**紧邻的上方注释**。

    返回 [(成员名, 注释文本), ...]，顺序与表内一致。
    """
    i = text.index("} STFS_ALIGN8 stfs_kernel_v1_t;")
    j = text.rindex("typedef struct", 0, i)
    out = []
    doc: list[str] = []
    for line in text[j:i].splitlines():
        s = line.strip()
        if not s:
            continue
        m = re.search(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)", s)
        if m:
            out.append((m.group(1), "\n".join(doc)))
            doc = []
            continue
        doc.append(s)
    return out


def is_nullable(doc: str) -> bool:
    return any(marker in doc for marker in NULLABLE_MARKERS)


def _macro_members(text: str, name: str):
    """读 `#define <name>(X) ...` 里 X(...) 的成员清单（跨行 \\ 续行也认）。"""
    m = re.search(r"#define\s+" + re.escape(name) + r"\(X\)(.*?)(?=\n\s*\n|\n/\*\s*─)", text, re.S)
    if not m:
        return []
    return re.findall(r"X\((\w+)\)", m.group(1))


def required_names(ktbl_text: str):
    return _macro_members(ktbl_text, "STFS_WIN_KTBL_REQUIRED_MEMBERS")


def optional_names(ktbl_text: str):
    return _macro_members(ktbl_text, "STFS_WIN_KTBL_OPTIONAL_MEMBERS")


def expected_macro(text: str):
    m = re.search(r"#define\s+STFS_WIN_KTBL_MEMBERS_EXPECTED\s+(\d+)u", text)
    return int(m.group(1)) if m else None


def audit(hdr_text, ktbl_text, verbose=True):
    pairs = members_with_docs(hdr_text)
    members = [n for n, _d in pairs]
    nullable = [n for n, d in pairs if is_nullable(d)]
    req = required_names(ktbl_text)
    opt = optional_names(ktbl_text)
    exp = expected_macro(ktbl_text)
    problems = []
    if not req:
        problems.append("读不到 STFS_WIN_KTBL_REQUIRED_MEMBERS(X)（ktbl_handshake.h 结构变了？）")
    if not opt:
        problems.append("读不到 STFS_WIN_KTBL_OPTIONAL_MEMBERS(X)")
    both = set(req) | set(opt)
    miss = [m for m in members if m not in both]
    extra = [x for x in req + opt if x not in members]
    overlap = sorted(set(req) & set(opt))
    if miss:
        problems.append("两张单漏了 %d 个 stfs.h 成员：%s" % (len(miss), ", ".join(miss)))
    if extra:
        problems.append("两张单多出 %d 项（不是 stfs.h 的成员）：%s" % (len(extra), ", ".join(extra)))
    if overlap:
        problems.append("两张单相交（既是必需又是可选）：%s" % ", ".join(overlap))
    if exp is None:
        problems.append("找不到 STFS_WIN_KTBL_MEMBERS_EXPECTED")
    elif exp != len(req):
        problems.append("EXPECTED=%s ≠ 必需单条数 %d（可空成员 %d 个不计入）"
                        % (exp, len(req), len(nullable)))
    bad_nullable = [n for n in nullable if n in set(req)]
    if bad_nullable:
        problems.append("契约明写可空却在必需单里（缺了会拒挂，违背可空纪律）：%s"
                        % ", ".join(bad_nullable))
    if verbose:
        print("  stfs.h 函数指针成员：%d（契约可空 %d）" % (len(members), len(nullable)))
        print("  必需单 REQUIRED    ：%d（EXPECTED %s）" % (len(req), exp))
        print("  可选单 OPTIONAL    ：%d" % len(opt))
        print("  可空（契约明写 NULL=不提供）：%s" % (", ".join(nullable) or "（无）"))
    return problems


def self_test(hdr_text, ktbl_text):
    ok = True
    pairs = members_with_docs(hdr_text)
    required = [n for n, d in pairs if not is_nullable(d)]
    nullable = [n for n, d in pairs if is_nullable(d)]

    def drop_from(name, member, txt):
        return re.sub(r"X\(" + member + r"\)\s*", "", txt, count=1) if member in required_names(txt) else txt

    # ① 从必需单删一个必需成员 ⇒ 必须红（漏了）
    victim = required[0]
    t1 = drop_from('REQUIRED', victim, ktbl_text)
    hit1 = any("漏了" in x for x in audit(hdr_text, t1, verbose=False))
    print("  负对照① 必需单删掉 %s ⇒ %s" % (victim, "红（对）" if hit1 else "没红（错）"))
    ok = ok and hit1

    # ② EXPECTED 改小 ⇒ 必须红（数量判据）
    t2 = re.sub(r"(MEMBERS_EXPECTED\s+)\d+u", r"\g<1>37u", ktbl_text)
    hit2 = any("EXPECTED" in x for x in audit(hdr_text, t2, verbose=False))
    print("  负对照② EXPECTED 改成 37 ⇒ %s" % ("红（对）" if hit2 else "没红（错）"))
    ok = ok and hit2

    # ③ 把可空成员塞进必需单 ⇒ 必须红（可空纪律）
    if nullable:
        nb = nullable[0]
        t3 = ktbl_text.replace("STFS_WIN_KTBL_REQUIRED_MEMBERS(X) \\", "STFS_WIN_KTBL_REQUIRED_MEMBERS(X) \\" + "\n    X(%s) \\" % nb, 1)
        hit3 = any("可空却在必需单里" in x for x in audit(hdr_text, t3, verbose=False))
        print("  负对照③ 可空成员 %s 塞进必需单 ⇒ %s" % (nb, "红（对）" if hit3 else "没红（错）"))
        ok = ok and hit3

    # ④ 两张单相交（把某必需成员同时放进可选）⇒ 必须红
    t4 = ktbl_text.replace("STFS_WIN_KTBL_OPTIONAL_MEMBERS(X) \\", "STFS_WIN_KTBL_OPTIONAL_MEMBERS(X) \\" + "\n    X(%s) \\" % victim, 1)
    hit4 = any("相交" in x for x in audit(hdr_text, t4, verbose=False))
    print("  负对照④ 必需成员 %s 同时进可选单 ⇒ %s" % (victim, "红（对）" if hit4 else "没红（错）"))
    ok = ok and hit4

    # ⑤ 两张单都删一个成员 ⇒ 必须红（stfs.h 有但单子没有）
    t5 = drop_from('REQUIRED', victim, ktbl_text)
    hit5 = any("漏了" in x for x in audit(hdr_text, t5, verbose=False))
    print("  负对照⑤ 两张单都漏掉 %s ⇒ %s" % (victim, "红（对）" if hit5 else "没红（错）"))
    ok = ok and hit5
    return ok


def main():
    print("=== 内核子表成员分档（ktbl_handshake.h 两张单）vs stfs.h ===")
    if not HDR.exists() or not KTBL_H.exists():
        print("  FAIL 找不到输入文件：%s / %s" % (HDR, KTBL_H))
        return 1
    hdr_text = HDR.read_text(encoding="utf-8", errors="replace")
    ktbl_text = KTBL_H.read_text(encoding="utf-8", errors="replace")
    problems = audit(hdr_text, ktbl_text)
    if problems:
        for p in problems:
            print("  FAIL " + p)
    else:
        print("  OK   必需+可选 == stfs.h 成员全集；不相交；EXPECTED == 必需条数；可空成员不在必需单")
    print("\n=== 负对照（闸自己会不会红）===")
    st_ok = self_test(hdr_text, ktbl_text)
    print("\n结论：%s" % ("FAIL" if (problems or not st_ok) else "OK"))
    return 1 if (problems or not st_ok) else 0


if __name__ == "__main__":
    sys.exit(main())
