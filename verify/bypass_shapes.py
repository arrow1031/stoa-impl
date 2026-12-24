#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""verify/bypass_shapes.py —— 旁路形状的静态判据（task-113 旁路退场第 3/4 步的机械面）

为什么需要它（而不是靠一份台账文档记着）：
  旁路不是一次写坏的，是一次一次「先这样凑通、回头再归库」攒出来的。台账写在 docs 里，
  下一个人改代码时不会读它；于是同一个旁路换个写法又长回来，而台账还绿着。
  判据必须跟着代码走：**形状命中 ⇒ 必须有一张写明归属与理由的白名单条**，否则红。

形状定义（判据就是这一节；改形状 = 改判据，必须同步改台账与基数）
============================================================
  S1 设备/卷直通   自己拼卷/设备符号名或 Win32 设备路径去开设备或卷
                   （\??\ / \.\ / \Device\Harddisk* / \Device\MountPointManager / PhysicalDrive）。
                   ⇒ 库外直接摸存储层。归属只能是「产品入口（有护栏的一次性面）」或「互译」。
  S2 注册表直读    ZwOpenKey / ZwCreateKey / ZwSetValueKey / ZwQueryValueKey / ZwDeleteKey /
                   RtlQueryRegistryValues / IoOpenDeviceRegistryKey。
                   ⇒ 库外直接摸注册表。盘上事实不许走注册表；诊断键面允许，但要写理由。
  S3 盘上裸魔数    把契约头里的魔数值当字面量再抄一遍（STFS_*_MAGIC 的数值形态）。
                   ⇒ 第二实现点：契约改了这一处不会跟着改，而且它会「看起来能跑」。
  S4 几何换算      裸 *512 / /512 / *4096 / >>9。
                   ⇒ 偏移/长度/对齐/单位换算属于「干活」，按配方应归库；留在壳里即旁路。
  S5 包内头        壳/工具 #include 包内头（meta_internal.h 之类），绕过公开面。
  S6 环境变量开关  getenv("STFS_*"/"ADV_*"/"PW_*"/"D0_SIM_*") —— 一次环境变量就把库的
                   行为改掉，默认关、无记录、无输出。⇒ 最隐蔽的一类旁路（A8/A9 同族）。
  S7 驱动编译变体  STFS_WIN_TEST_* —— 编进 .sys 的负对照/测试键。
                   ⇒ 允许（负对照是判据的牙），但每一条都要有名字、有理由、有唯一出处。

  S8 os-nav 缺失   台账把某条目标成「互译」，却没在该文件里写 `/* os-nav: 理由 */`。（由规则 R4 实现，
                   不在 SHAPES 表里 —— 它不是「命中」，是「认领了却没交代」。）
                   ⇒ 互译是「允许留」的唯一理由；理由不落字，等于没理由。

归属词表（白名单第 4 列，只此五种）
============================================================
  库    该处本该在库里；已登记迁移，或迁移需动契约（配方 step ④，要人拍）。
  互译  理解/翻译操作系统：取字段、指针导航、把结果翻成 NTSTATUS。必须带 os-nav 注释。
  设计  确实需要多路：有闸门、有理由、有判据、默认关或不触发（人类 2026-12-14 口径：那不是旁路）。
  装置  造条件/造故障/造介质的器具，或产品的一次性入口（有护栏、有 runbook 消费者）。
  待定  两边理由都在，本步不下结论；必须写清「还缺什么证据才判」。

白名单 verify/bypass-whitelist.txt 格式（一行一条，| 分隔，# 开头为注释）
============================================================
  S<号>|<仓内相对路径>|<条数>|<归属>|<理由>
  条数必须与实测命中数逐字相等：多了=有未登记命中，少了=台账陈旧，两种都红。

四条判据（fail-closed）
============================================================
  R1 命中不在白名单            ⇒ 红，点名 file:line + 形状（「塞一条白名单外的旁路必红」）
  R2 白名单条数 != 实测命中数  ⇒ 红（台账与代码脱钩）
  R3 白名单条目零命中          ⇒ 红（死条目 / 路径写错）
  R4 归属=互译 而文件里没有 `os-nav:` ⇒ 红（理由没落地）
  附加：理由 < 12 字 ⇒ 红（不许占位）；归属不在词表 ⇒ 红。

盲区（写清，不假装没有）
============================================================
  · 扫 windows-driver / A0-Windows集成层 / linux-driver / tools 与实现包根目录；
    verify/ 不扫：它是**装置**，变异自测与检测器本身就写着设备路径和魔数（扫它等于扫自己）。
    实现包只扫根目录，不进 test/ —— 包内白盒测试是合法构造面（见清点 D1）。
  · **可执行的要求**（Lead 2026-12-16 裁定：盲区可以留，但必须是可见的盲区）：
    `verify/` 里新增的**设备路径 / 盘上魔数**，必须由**评审时人工确认**。
    同一句话印在 `verify/run_all.py` 的判据输出旁 —— 让下一个人在看门禁日志时就撞见它。
  · 语义旁路（同一个数在两处各算一遍、两条路同时活着）扫不出来：那是
    docs/DOUBLE-PATH-AUDIT-2026-12-14.md 与 docs/LIB-UPSKILL-2026-12-15.md 的活。
  · 形状是白名单制，不会自己发现新形状；发现新形状 = 改本节 + 改台账 + 重算基数。
"""

import pathlib as _pl
import argparse
import re
import subprocess
import sys
sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402 临时目录唯一实现
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WHITELIST = Path(__file__).resolve().parent / "bypass-whitelist.txt"

#: 扫描面（相对仓根）。换扫描面 = 换判据范围，必须同步改本文档「盲区」一节。
SCAN_DIRS = ['windows-driver', 'A0-Windows集成层', 'linux-driver', 'tools']
#: 实现包：只扫包**根**。
PKG_GLOB = re.compile(r'^(?:[0-9]{2}|[A-E]0)-')
EXTS = ('.c', '.h', '.py', '.ps1', '.cmd')

#: 形状表。literal = 子串命中（不走正则，省得反斜杠互相咬）；regex = 正则命中。
SHAPES = {
    'S1': [('literal', '\\\\??\\\\'),   # \\??\\Volume{GUID} 之类的卷符号名
           ('literal', '\\\\\\\\.\\\\'),   # \\\\.\\PhysicalDriveN 之类的 Win32 设备路径
           ('literal', '\\\\Device\\\\Harddisk'),
           ('literal', '\\\\Device\\\\MountPointManager'),
           ('literal', 'PhysicalDrive')],
    'S2': [('regex', r'Zw(?:OpenKey|CreateKey|SetValueKey|QueryValueKey|DeleteKey)'
                      r'|RtlQueryRegistryValues|IoOpenDeviceRegistryKey')],
    'S3': [('regex', r'0x31445053|0x31564E45|0x31465542|0x31425442|0x3147444C|0x3143544D|0x314C4946|0x31524944|0x4B434150|0x53544653534C4F54|0x4E55524E')],
    'S4': [('regex', r'(?<!\w)(?:/|\*)\s*(?:512|4096)(?!\w)|>>\s*9(?!\w)')],
    'S5': [('regex', r'#\s*include\s+"[^"]*(?:meta_internal|_internal)\.h"')],
    'S6': [('regex', r'getenv\s*\(\s*"(?:STFS|ADV|PW|D0_SIM)_[A-Z0-9_]+"')],
    'S7': [('regex', r'STFS_WIN_TEST_[A-Z0-9_]+')],
}

OWNERS = ('库', '互译', '设计', '装置', '待定')
MIN_REASON = 12


def _scan_files(root: Path):
    """枚扫描面里的源文件（相对 root）。"""
    out = []
    for d in SCAN_DIRS:
        base = root / d
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if p.is_file() and p.suffix in EXTS and "build" not in p.parts and ".git" not in p.parts:
                out.append(p)
    for p in sorted(x for x in root.iterdir() if x.is_dir() and PKG_GLOB.match(x.name)):
        for f in p.iterdir():
            if f.is_file() and f.suffix in EXTS:
                out.append(f)
    return out


#: 「注释里提到」不算旁路：旁路是**能执行的代码**。判据只数代码行。
#: 注意不能简单用 startswith("*")：`*out = x;` 是代码，doc 注释的 `* 中文` 才是注释。
_COMMENT_BULLET = re.compile(r"^\s*(?:/\*|//|\*(?:\s|/|$))")


def _strip_comments(line: str, in_block: bool):
    """把一行里的注释削掉，返回 (可执行代码, 是否仍在块注释里)。

    为什么要削而不是判「以 // 开头」：`/* 说明 */ u = L"\\??\\X";` 是**有代码**的行，
    把它当注释跳过，就是给旁路留一个后门（本判据自己的变异自证为此专门留了一条用例）。
    反过来，块注释的续行**不是**代码，不能算旁路 —— 台账里点名的行号必须是能执行的那一行。
    """
    out = []
    i = 0
    n = len(line)
    while i < n:
        if in_block:
            j = line.find("*/", i)
            if j < 0:
                return "".join(out), True
            i = j + 2
            in_block = False
            continue
        j = line.find("/*", i)
        k = line.find("//", i)
        if k >= 0 and (j < 0 or k < j):
            out.append(line[i:k])
            return "".join(out), False
        if j < 0:
            out.append(line[i:])
            return "".join(out), False
        out.append(line[i:j])
        i = j + 2
        in_block = True
    return "".join(out), in_block


def _is_define_line(line: str) -> bool:
    return bool(re.match(r"^\s*#\s*define\b", line))


def _s5_same_package(rel: str, line: str, root: Path) -> bool:
    """S5 只判「跨包伸手」：包 include 自己包内的内部头是合法白盒，不是旁路。"""
    m = re.search(r'#\s*include\s+"([^"]+)"', line)
    if not m:
        return False
    inc = m.group(1)
    who = rel.split("/")[0]
    cand = [root / Path(rel).parent / inc, root / inc, root / "windows-driver" / inc]
    for c in cand:
        try:
            if c.is_file():
                tgt = c.resolve().relative_to(root.resolve()).as_posix()
                return tgt.split("/")[0] == who
        except (OSError, ValueError):
            continue
    return False


def shape_hits(line: str, shape: str):
    """这一行命中该形状几次（literal 一次算 1；regex 每个匹配算 1）。"""
    n = 0
    for kind, pat in SHAPES[shape]:
        if kind == "literal":
            if pat in line:
                n += 1
        else:
            n += len(re.findall(pat, line))
    return n


def scan(root: Path):
    """{(shape, relpath): [lineno, ...]}，按文件聚合。同一行命中多形状分别计。"""
    hits = {}
    texts = {}
    for f in _scan_files(root):
        rel = f.relative_to(root).as_posix()
        try:
            txt = f.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        texts[rel] = txt
        in_block = False
        for i, line in enumerate(txt.splitlines(), 1):
            code, in_block = _strip_comments(line, in_block)
            if not code.strip():
                continue
            line = code
            define = _is_define_line(line)
            for shape in SHAPES:
                # 注释已在上面的 _strip_comments 里削掉：这里只看**能执行的代码**。
                # S3/S4：魔数与单位换算是契约权威写在 #define 里 —— 定义处不是第二实现点。
                if define and shape in ("S3", "S4"):
                    continue
                # S3/S4 只在**壳**里算旁路：实现包里自己算自己的偏移/抄自己的魔数，
                # 那是「家在哪儿」不是旁路（库里不许出现第二实现点才叫旁路）。
                # 反过来的跨包自算（40 内联 30 的布局）是另一条判据，本脚本不做，见头部「盲区」。
                if shape in ("S3", "S4") and PKG_GLOB.match(rel.split("/")[0]):
                    continue
                if shape == "S5" and _s5_same_package(rel, line, root):
                    continue
                n = shape_hits(line, shape)
                if n:
                    hits.setdefault((shape, rel), []).extend([i] * n)
    return hits, texts


def load_whitelist(path: Path):
    """读白名单。返回 [(shape, file, count, owner, reason, lineno)]。"""
    rows, bad = [], []
    if not path.is_file():
        return rows, ["白名单不存在：%s" % path]
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        s = raw.split("#", 1)[0].strip()
        if not s:
            continue
        parts = [x.strip() for x in s.split("|")]
        if len(parts) != 5:
            bad.append("%s:%d 字段数 %d != 5（S号|文件|条数|归属|理由）" % (path.name, lineno, len(parts)))
            continue
        shape, f, cnt, owner, reason = parts
        if shape not in SHAPES:
            bad.append("%s:%d 未知形状 %s" % (path.name, lineno, shape))
            continue
        if owner not in OWNERS:
            bad.append("%s:%d 归属 %s 不在词表 %s" % (path.name, lineno, owner, "/".join(OWNERS)))
            continue
        try:
            cnt = int(cnt)
        except ValueError:
            bad.append("%s:%d 条数不是整数：%s" % (path.name, lineno, cnt))
            continue
        if len(reason) < MIN_REASON:
            bad.append("%s:%d 理由太短（< %d 字，不许占位）：%s" % (path.name, lineno, MIN_REASON, reason))
            continue
        rows.append((shape, f, cnt, owner, reason, lineno))
    return rows, bad


def check(root: Path, wl_path: Path, quiet=False):
    """跑四条判据。返回 (violations, summary)。"""
    hits, texts = scan(root)
    rows, violations = load_whitelist(wl_path)
    wl = {}
    for shape, f, cnt, owner, reason, lineno in rows:
        if (shape, f) in wl:
            violations.append("%s:%d 重复条目 %s %s" % (wl_path.name, lineno, shape, f))
        wl[(shape, f)] = (cnt, owner, reason)
    # R1 / R2：逐条比对
    for key in sorted(hits):
        shape, rel = key
        got = len(hits[key])
        if key not in wl:
            lines = ",".join(str(x) for x in sorted(set(hits[key]))[:6])
            violations.append("R1 %s 在 %s 命中 %d 处（行 %s…）却没有白名单条"
                              % (shape, rel, got, lines))
            continue
        want, owner, _ = wl[key]
        if got != want:
            violations.append("R2 %s %s 白名单写 %d 处，实测 %d 处（台账陈旧或漏登记）"
                              % (shape, rel, want, got))
    # R3：死条目
    for key in sorted(wl):
        if key not in hits:
            violations.append("R3 %s %s 白名单有条目，代码里零命中（死条目/路径写错）" % key)
    # R4：互译必须落 os-nav 注释
    for key in sorted(wl):
        shape, rel = key
        want, owner, _ = wl[key]
        if owner != "互译":
            continue
        txt = texts.get(rel, "")
        if "os-nav:" not in txt:
            violations.append("R4 %s %s 归「互译」但文件里没有 `os-nav:` 注释（理由没落地）" % key)
    summary = {"hits": sum(len(v) for v in hits.values()), "files": len(hits),
               "entries": len(wl), "by_shape": {}}
    for (shape, rel), v in hits.items():
        summary["by_shape"][shape] = summary["by_shape"].get(shape, 0) + len(v)
    return hits, violations, summary


def _print_hits(hits):
    by_shape = {}
    for (shape, rel), ls in hits.items():
        by_shape.setdefault(shape, []).append((rel, len(ls), sorted(set(ls))));
    for shape in sorted(by_shape):
        tot = sum(n for _, n, _ in by_shape[shape])
        print("== %s  文件 %d 命中 %d" % (shape, len(by_shape[shape]), tot))
        for rel, n, ls in sorted(by_shape[shape], key=lambda r: (-r[1], r[0])):
            head = ",".join(str(x) for x in ls[:8]) + ("…" if len(ls) > 8 else "")
            print("   %-58s %3d  [%s]" % (rel, n, head))


def selftest():
    """变异自证：判据自己也要被判据验。

    六条变异，全部在临时目录里做（不碰工作树）：
      ① 基线（一条白名单内的旁路 + os-nav 注释）          ⇒ 绿
      ② 往驱动里塞一条白名单外的旁路（已有文件，多一条）    ⇒ 红（R2）
      ③ 在一个新文件里塞白名单外的旁路                     ⇒ 红（R1，点名文件）
      ④ 删掉 os-nav 注释                                   ⇒ 红（R4）
      ⑤ 白名单条数写得比实测少                             ⇒ 红（R2 台账陈旧）
      ⑥ 白名单指向一个不存在的文件                         ⇒ 红（R3 死条目）
    另外验证：形状词表里不许出现「空分支」正则（`a|`），那会让判据恒绿。
    """
    ok = True

    def emit(tag, cond, detail=""):
        nonlocal ok
        print("  %-6s %s %s" % ("PASS" if cond else "FAIL", tag, detail))
        if not cond:
            ok = False

    # 形状词表的自检：空分支正则会让判据恒绿。
    for shape, items in SHAPES.items():
        for kind, pat in items:
            if kind == "regex" and re.search(r"\|\s*(?:\||$)|^\s*\|", pat):
                emit("形状 %s 有空分支正则" % shape, False, pat)
    emit("形状词表无空分支", True)

    def make_tree(tmp, driver_lines, wl_lines, extra=None):
        d = Path(tmp) / "windows-driver"
        d.mkdir(parents=True, exist_ok=True)
        (d / "stfs_win.c").write_text("\n".join(driver_lines) + "\n", encoding="utf-8")
        if extra:
            for rel, lines in extra.items():
                f = Path(tmp) / rel
                f.parent.mkdir(parents=True, exist_ok=True)
                f.write_text("\n".join(lines) + "\n", encoding="utf-8")
        wl = Path(tmp) / "wl.txt"
        wl.write_text("\n".join(wl_lines) + "\n", encoding="utf-8")
        return wl

    BASE_C = [
        "/* 基线：一条白名单内的互译旁路 */",
        "/* os-nav: 打开 MountMgr 只为读挂载点表，不参与盘上事实 */",
        'static NTSTATUS F(VOID) { RtlInitUnicodeString(&nm, L"\\\\Device\\\\MountPointManager"); return 0; }',
    ]
    BASE_WL = ["S1|windows-driver/stfs_win.c|1|互译|量挂载点表的官方入口，只读，不改任何状态",
               "S2|windows-driver/stfs_win.c|0|互译|占位说明为 0 的条目不该存在，见下"]

    def run(tmp, wl):
        p = subprocess.run([sys.executable, str(Path(__file__).resolve()),
                            "--root", str(tmp), "--whitelist", str(wl)],
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        return p.returncode, (p.stdout or "") + (p.stderr or "")

    with _tmpdir.tmpdir("bypass-selftest-") as tmp:
        # ① 基线：白名单 2 行（第二行故意 0 条 ⇒ 应当因 R3 红），先只放第一行跑绿
        wl = make_tree(tmp, BASE_C, BASE_WL[:1])
        rc, out = run(tmp, wl)
        emit("① 基线绿", rc == 0, "(rc=%d)" % rc)
        if rc != 0:
            print(out)

        # ② 同一文件里再塞一条白名单外的旁路（计数 2 != 1 ⇒ R2）
        leak = '        /* 变异：多一条设备路径 */ u = L"\\\\??\\\\Volume{X}";'
        wl = make_tree(tmp, BASE_C + [leak], BASE_WL[:1])
        rc, out = run(tmp, wl)
        emit("② 已有文件里塞白名单外旁路 ⇒ 红", rc != 0 and "R2" in out, "(rc=%d)" % rc)

    with _tmpdir.tmpdir("bypass-selftest-") as tmp:
        # ③ 新文件里塞旁路 ⇒ R1
        wl = make_tree(tmp, BASE_C, BASE_WL[:1],
                       {"tools/newprobe.c": ["/* 变异：新文件里自己开物理盘 */",
                                             '        h = Create(L"\\\\\\\\\\.\\\\PhysicalDrive2");']})
        rc, out = run(tmp, wl)
        emit("③ 新文件里塞白名单外旁路 ⇒ 红", rc != 0 and "R1" in out and "tools/newprobe.c" in out,
             "(rc=%d)" % rc)

    with _tmpdir.tmpdir("bypass-selftest-") as tmp:
        # ④ 删掉 os-nav 注释 ⇒ R4
        no_nav = [BASE_C[0], BASE_C[2]]
        wl = make_tree(tmp, no_nav, BASE_WL[:1])
        rc, out = run(tmp, wl)
        emit("④ 互译缺 os-nav ⇒ 红", rc != 0 and "R4" in out, "(rc=%d)" % rc)

    with _tmpdir.tmpdir("bypass-selftest-") as tmp:
        # ⑤ 白名单条数写多 ⇒ R2（台账陈旧）
        wl = make_tree(tmp, BASE_C, ["S1|windows-driver/stfs_win.c|2|互译|量挂载点表的官方入口，只读，不改任何状态"])
        rc, out = run(tmp, wl)
        emit("⑤ 台账比代码多 ⇒ 红", rc != 0 and "R2" in out, "(rc=%d)" % rc)

    with _tmpdir.tmpdir("bypass-selftest-") as tmp:
        # ⑥ 白名单指向不存在的文件 ⇒ R3
        wl = make_tree(tmp, BASE_C, BASE_WL[:1] +
                       ["S1|tools/ghost.c|1|装置|这个文件不存在，用来验证死条目会红"])
        rc, out = run(tmp, wl)
        emit("⑥ 死条目 ⇒ 红", rc != 0 and "R3" in out, "(rc=%d)" % rc)

    print("  自检 %s" % ("全过" if ok else "有红"))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--selftest", action="store_true", help="变异自证：六条变异必须红/绿如预期")
    ap.add_argument("--list", action="store_true", help="列出全部命中（file:line）")
    ap.add_argument("--stats", action="store_true", help="只打印各形状基数（写台账用）")
    ap.add_argument("--root", default=str(ROOT), help="扫描根（自检时指向临时树）")
    ap.add_argument("--whitelist", default=str(WHITELIST), help="白名单路径")
    args = ap.parse_args()

    if args.selftest:
        print("=== 旁路形状判据 · 变异自证 ===")
        return selftest()

    root = Path(args.root)
    hits, violations, summary = check(root, Path(args.whitelist))

    if args.stats:
        for shape in sorted(summary["by_shape"]):
            print("%s %d" % (shape, summary["by_shape"][shape]))
        print("TOTAL %d  条目 %d" % (summary["hits"], summary["entries"]))
        return 0

    if args.list:
        _print_hits(hits)
        print("TOTAL %d 处 / %d 个(形状,文件)" % (summary["hits"], summary["files"]))
        return 0 if not violations else 1

    print("=== 旁路形状判据（形状定义见本脚本头） ===")
    print("  扫描根 %s" % root)
    print("  白名单 %s（%d 条）" % (Path(args.whitelist).name, summary["entries"]))
    for shape in sorted(summary["by_shape"]):
        print("  %s %-4d 处" % (shape, summary["by_shape"][shape]))
    if violations:
        print("  FAIL %d 条：" % len(violations))
        for v in violations:
            print("    " + v)
        return 1
    print("  OK   命中 %d 处全部有归属与理由（S1..S7），互译条目都有 os-nav 注释" % summary["hits"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
