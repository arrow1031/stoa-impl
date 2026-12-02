#!/usr/bin/env python3
"""verify/ktbl_members.py —— 内核子表的「NULL 校验单」与 `stfs.h` 成员表对不对得上。

为什么需要这道闸（不是风格检查，是 BSOD 检查）：
  驱动挂载时对 `stfs_kernel_v1_t` 做 **fail-closed** 校验：38 个成员只要有一个 NULL 就拒挂
  （`StfsWinKernelNullCount`）。那份单子是**手抄的**：`stfs.h` 加一个成员、驱动忘了加一行，
  就变成「用到了但没验」—— 空指针 BSOD，现场最难查的一类。
  `STFS_STATIC_ASSERT(sizeof == 320)` 只能挡「尺寸变了却没改数」，挡不住「尺寸对了但单子漏了」。

判据（双向，缺一不可）：
  ① `stfs.h` 里每个函数指针成员都在单子里（漏一个 ⇒ 用到了但没验）
  ② 单子里每一项都真的是 `stfs.h` 的成员（多一项 ⇒ 改名/删成员后留下的死项，编译能过但校验失真）
  ③ `STFS_WIN_KTBL_MEMBERS_EXPECTED` 与实际成员数、与单子长度三者相等

负对照（`--self-test`）：内存里改副本，两处各造一个错，**必须都红**。闸自己不会红 = 闸没牙。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HDR = ROOT / 'fs-api-design' / 'stfs.h'
DRV = ROOT / 'windows-driver' / 'stfs_win.c'


def fn_members(text: str):
    i = text.index('} STFS_ALIGN8 stfs_kernel_v1_t;')
    j = text.rindex('typedef struct', 0, i)
    out = []
    for line in text[j:i].splitlines():
        s = line.strip()
        if not s or s.startswith('*') or s.startswith('/*') or s.startswith('//'):
            continue
        m = re.search(r'\(\s*\*\s*([A-Za-z_]\w*)\s*\)', s)
        if m:
            out.append(m.group(1))
    return out


def checked_names(text: str):
    k = text.index('static uint32_t StfsWinKernelNullCount(')
    e = text.index('\n}', k)
    return re.findall(r'k->([A-Za-z_]\w*)\s*==\s*NULL', text[k:e])


def expected_macro(text: str):
    m = re.search(r'#define STFS_WIN_KTBL_MEMBERS_EXPECTED\s+(\d+)u', text)
    return int(m.group(1)) if m else None


def audit(hdr_text, drv_text, verbose=True):
    members = fn_members(hdr_text)
    checked = checked_names(drv_text)
    exp = expected_macro(drv_text)
    problems = []
    miss = [m for m in members if m not in checked]
    extra = [m for m in checked if m not in members]
    if miss:
        problems.append('单子漏了 %d 个成员（用到了但没验）：%s' % (len(miss), ', '.join(miss)))
    if extra:
        problems.append('单子多出 %d 项（不是 stfs.h 的成员）：%s' % (len(extra), ', '.join(extra)))
    if exp is None:
        problems.append('找不到 STFS_WIN_KTBL_MEMBERS_EXPECTED')
    elif not (exp == len(members) == len(checked)):
        problems.append('三处数量不等：EXPECTED=%s / stfs.h=%d / 单子=%d' % (exp, len(members), len(checked)))
    if verbose:
        print('  stfs.h 函数指针成员：%d' % len(members))
        print('  驱动 NULL 校验单   ：%d' % len(checked))
        print('  EXPECTED 常量      ：%s' % exp)
    return problems


def self_test(hdr_text, drv_text):
    ok = True
    # 负对照 1：从单子里删掉一行 ⇒ 必须报「漏了」
    victim = fn_members(hdr_text)[0]
    cut = re.sub(r'\n\s*if \(k->%s == NULL\) \{ n\+\+; \}' % victim, '', drv_text)
    p1 = audit(hdr_text, cut, verbose=False)
    hit1 = any('漏了' in x for x in p1)
    print('  负对照① 删掉单子里的一行（%s）⇒ %s' % (victim, '红（对）' if hit1 else '没红（错）'))
    ok = ok and hit1
    # 负对照 2：把 EXPECTED 改小 1 ⇒ 必须报数量不等
    p2 = audit(hdr_text, re.sub(r'(MEMBERS_EXPECTED\s+)\d+u', r'\g<1>37u', drv_text), verbose=False)
    hit2 = any('三处数量不等' in x for x in p2)
    print('  负对照② EXPECTED 改成 37 ⇒ %s' % ('红（对）' if hit2 else '没红（错）'))
    ok = ok and hit2
    return ok


def main():
    print('=== 内核子表 NULL 校验单 vs stfs.h ===')
    if not HDR.exists() or not DRV.exists():
        print('  FAIL 找不到输入文件：%s / %s' % (HDR, DRV))
        return 1
    hdr_text = HDR.read_text(encoding='utf-8', errors='replace')
    drv_text = DRV.read_text(encoding='utf-8', errors='replace')
    problems = audit(hdr_text, drv_text)
    if problems:
        for p in problems:
            print('  FAIL ' + p)
    else:
        print('  OK   单子与成员表一一对应，EXPECTED 三处相等')
    print('\n=== 负对照（闸自己会不会红）===')
    st_ok = self_test(hdr_text, drv_text)
    print('\n结论：%s' % ('FAIL' if (problems or not st_ok) else 'OK'))
    return 1 if (problems or not st_ok) else 0


if __name__ == '__main__':
    sys.exit(main())