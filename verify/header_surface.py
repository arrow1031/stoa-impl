#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""header_surface.py —— **第三层覆盖网**：各包公开头函数 ↔ 实现 ↔ 消费者。

为什么必须有它（T19 结构性发现，2026-11-11）
--------------------------------------------
`verify/api_coverage.py` 的覆盖网只罩两层：`fs-api-design/stfs.h` 里的
**操作码** + **函数表成员**（`api_coverage.py:178-189` `read_api_faces()` 只读那一个文件）。
**各包公开头**（`05/stfs_api_assembly.h`、`20/safepath.h`、`70/stfs_block_alloc.h` …）
里声明的函数**完全不在网内** —— 判据②只做"登记表里的符号要能在归属包找到"（上→下），
不反向枚举"公开头里有什么"（下→上）。实测：457 个公开头函数，只有 51 个在
`verify/api-coverage.md` 有登记行 ⇒ 406 个（89%）在网外。

判据（三档，全部**只认外部事实**：源码文本，不认组件自报计数器）
------------------------------------------------------------------
  A **声明了但全仓找不到定义** ⇒ 红。这就是铁律「API 不能指空实现」的机器判据。
  B **有定义 + 库内零非测试消费者** ⇒ 必须已登记在 `verify/wired-baseline.txt`
    （复用现有登记簿，不另起第二份）。
    **本档不出判词（工单 #5，2026-12-09）**：权威是 `wired_consumer.authoritative()`
    （它有台账，且把任何 `.h` 里的声明都当定义位扣掉）。两套扫描面在「嵌套 `.h` 里的声明
    算定义位还是算消费者」上必然不同，各自判死会互相定罪（:341-349 真现场差点删掉有效证据）
    ⇒ 本文件只把权威结论与自家口径的差异**报告**出来；红的责任在 `wired_consumer.py` 那一步。
  C **有定义 + 只有**本包内**非测试引用**（"包内自调算已接"的盲区，T19 口径缺陷 (a)）
    ⇒ 必须登记在 `verify/header-surface-internal.txt` 且**写明理由**；缺行或缺理由 ⇒ 红。
  D 有跨包/工具侧非测试消费者 ⇒ 绿（真接线）。

计数纪律：**先剥注释**（`wired_consumer._strip_comments`）——注释不是消费者；
基线 `wired-baseline.txt:21-23` 记的两个实例正是被注释顶绿的。

用法
----
    python verify/header_surface.py                # 正式判定（门禁用）
    python verify/header_surface.py --self-test    # 判据自检（合成夹具，双向）
    python verify/header_surface.py --emit-internal # 生成/刷新 C 档登记表骨架（人填理由）
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wired_consumer as wc   # noqa: E402  同一目录：复用"公开头声明/定义/注释剥离"的唯一口径
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

REPO = Path(__file__).resolve().parent.parent
BASELINE = REPO / "verify" / "wired-baseline.txt"
INTERNAL = REPO / "verify" / "header-surface-internal.txt"

PASS = 0
FAIL = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  OK    {label}")
    else:
        FAIL += 1
        print(f"  FAIL  {label}" + (f"  —— {detail}" if detail else ""))


def collect(root: Path, pkgs: list[str]) -> dict:
    """返回 {pub: [(pkg, sym)], defs: {sym: [path]}, refs: {sym: {"same": n, "cross": n}}}。

    口径与 `wired_consumer.scan` 一致（同一套 DEF_RE / _is_test / _strip_comments），
    只多一档"引用落在本包还是跨包"。
    """
    texts = {}
    for p in wc._sources(root):
        try:
            texts[p] = p.read_text(encoding="utf-8", errors="replace")
        except OSError:
            pass
    texts_nc = {p: wc._strip_comments(t) for p, t in texts.items()}
    pkgs_set = set(pkgs)

    pub: list[tuple[str, str]] = []
    decl_files: dict[str, set[Path]] = {}
    hdr_def: set[str] = set()      # 头文件里的**定义**（static inline / 花括号体），不是声明
    for pk in pkgs:
        d = root / pk
        if not d.is_dir():
            continue
        for h in sorted(d.glob("*.h")):
            # **Option A（Lead 2026-11-13 裁定）**：`*_internal.h` **不算公开面**。
            # 起因：`glob("*.h")` 把包根下所有 .h 都当公开头 ⇒ 把声明从公开头挪进内部头，
            # "公开头声明数"反而 514 → 518 ⇒ "表面收窄"在工具层面不成立；而本工具自己的
            # 类别名早就写着 `包内SPI(_internal.h)` —— 它知道那是内部头，却还把它算进公开面。
            # **已知代价**（写进 GATE-ROSTER）：内部头 = **约定命名**；把真公开 API 放进
            # `*_internal.h` 是纪律问题，本判据不防。
            if h.name.endswith("_internal.h"):
                continue
            t = texts.get(h, "")
            lines = t.splitlines()
            for m in wc.DEF_RE.finditer(t):
                sym = m.group(1)
                # 行号 → 判断这一处是「声明」还是「定义」，以及是不是 typedef 的类型名
                ln = t.count(chr(10), 0, m.start())
                cur = lines[ln] if ln < len(lines) else ""
                if "typedef" in cur:
                    continue                      # 函数指针类型名，不是函数
                # 声明 vs 定义：从匹配处向后看 800 字符，**先出现 `{` 就是定义**（`static inline`），
                # 先出现 `;` 就是声明。不能只看同一行 —— 多行签名的 `{` 往往在 3~6 行之后。
                probe = t[m.end(1):m.end(1) + 800]
                i_brace, i_semi = probe.find("{"), probe.find(";")
                if i_brace != -1 and (i_semi == -1 or i_brace < i_semi):
                    hdr_def.add(sym)              # 头内联定义：算已实现
                pub.append((pk, sym))
                decl_files.setdefault(sym, set()).add(h)

    # 定义只认 **.c**：公开头里的声明是「声明」，不是「定义」（否则 A 档永远为空 = 假绿）。
    defs: dict[str, list[Path]] = {}
    for p, t in texts.items():
        pk = wc._pkg(p, root, pkgs_set)
        if not pk or wc._is_test(p, root) or p.suffix != ".c":
            continue
        for m in wc.DEF_RE.finditer(t):
            defs.setdefault(m.group(1), []).append(p)

    refs: dict[str, dict] = {}
    for _pk, sym in pub:
        pat = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(sym) + r"(?![A-Za-z0-9_])")
        own = set(decl_files.get(sym, set())) | set(defs.get(sym, []))
        same = cross = 0
        for p, t in texts_nc.items():
            n = len(pat.findall(t))
            if not n or wc._is_test(p, root):
                continue
            if p in own:
                # 声明/定义文件里每处只减一次（口径与 wired_consumer 一致）
                n -= 1
            if n <= 0:
                continue
            if wc._pkg(p, root, pkgs_set) == _pk:
                same += n
            else:
                cross += n
        refs[sym] = {"same": same, "cross": cross}
    return {"pub": pub, "defs": defs, "refs": refs, "hdr_def": hdr_def}


def load_reasons(path: Path) -> dict[str, str]:
    """`符号 # 理由` 或 `符号 理由`（`#` 后是理由；无理由行视为未写）。"""
    out: dict[str, str] = {}
    if not path.exists():
        return out
    for ln in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = ln.lstrip(chr(0xFEFF)).strip()
        if not s or s.startswith("#"):
            continue
        name, _, reason = s.partition("#")
        name = name.strip()
        if name:
            out[name] = reason.strip()
    return out


def reconcile_b(facts: dict, auth: dict) -> dict:
    """B 档（零消费者 + `wired-baseline.txt` 棘轮）的**对账**：权威口径说了算（工单 #5）。

    本文件**不再对这条事实出判词**。理由不是"让红变绿"，而是同一事实只能有一条判据：
      · 权威 = `wired_consumer.authoritative()`（有台账；它把任何 `.h` 里的声明当定义位扣掉）；
      · 本文件只把**包根公开头**算 own（`collect()` 的 `decl_files`），嵌套 `.h` 里的声明
        会被数成"包内引用" ⇒ 两套口径对**同一行**可以给出相反分类（`stfs_journal_inline_capacity` 真现场）。
    所以这里只产出 **REPORT 用的名单**，`judge()` 不拿它判红。

    返回：
      auth_new       —— 权威判红名单（基线外新增）；本文件照抄，不另判
      auth_gone      —— 权威提示可删（基线内已消失，不算红）
      only_auth_zero —— 权威判零消费者、本文件判"有消费者"（旧实现会把这行判成死行 ⇒ 误判）
      only_here_zero —— 本文件判零消费者、权威判"有消费者"（反向分歧，同样只报告）
      diverged       —— 落在基线行上的分歧：**保留基线行**，以权威为准
      unjudged       —— 基线里不在本文件扫描面内的行（判不了，不替权威定罪）
    """
    syms = {s for _p, s in facts["pub"]}
    defs, refs = facts["defs"], facts["refs"]
    zero_own = {s for s in syms
                if s in defs and refs[s]["same"] == 0 and refs[s]["cross"] == 0}
    flagged = set(auth["flagged"])
    base = set(auth["base"])
    return {
        "auth_new": sorted(auth["new"]),
        "auth_gone": sorted(auth["gone"]),
        "only_auth_zero": sorted(flagged - zero_own),
        "only_here_zero": sorted(zero_own - flagged),
        "diverged": sorted(base & (flagged - zero_own)),
        "unjudged": sorted(base - syms),
    }


#: 发布形态（**"确实被发布"必须另外成立**，否则"表元素"会变成免死金牌）。
#: 只认 drv-linux 提的三条（Lead 2026-11-13 采纳）：
#:   ① 交给 `install_protocol_interface`；② 作为函数 `*out` 参数（`*out = &tbl`）；
#:   ③ 被 `.field = &tbl` 再传出去（嵌进另一个结构体）。
#: 从发布点**直接捕获被发布的标识符**（不做"对每个标识符试三种模板"——那样是 O(标识符×文件)，
#: 又慢又容易误判）。三条对应 Lead 列的三形态：
#:   ① `install_protocol_interface(..., &X)`；② `*out = &X`（或 `= X`）；③ `.field = &X`（嵌进别的结构体）。
PUB_CAPTURE = (
    r"install_protocol_interface\s*\([^;]*?&\s*([A-Za-z_]\w*)",
    r"\*\s*[A-Za-z_]\w*\s*=\s*&?\s*([A-Za-z_]\w*)",
    r"\.\s*[A-Za-z_]\w*\s*=\s*&\s*([A-Za-z_]\w*)",
)


def external_abi(root: Path, pkgs: list[str], inner: list[str], facts: dict) -> dict[str, str]:
    """**D 档（外部 ABI）**：出现在"表元素/字段赋值"里、**且**承载它的结构确实被发布出去。

    为什么需要（Lead 2026-11-13）：B0 有 19 条被判"仅包内引用"，实际是 **EFI 协议表的表元素**
    （`k_file_ops` 的 14 个 + `vol->sfsp.open_volume` / `in->boot_handover` / `g_binding`），
    经 `fh->proto = k_file_ops` / `*out = &fh->proto` / `install_protocol_interface(..., &k_guid_*)`
    发布给**固件**。固件在二进制里调它们 ⇒ **源码里永远没有调用点** ⇒ 旧口径把"外部 ABI"数成"包内自调"。

    **防假绿的关键**：只按"是表元素"判绿会漏掉"表本身是死的" ⇒ 必须**另外**证明它被发布；
    死表 = 真债务，仍红。**发布是传递的**：`fh->proto = k_ops` 且 `fh` 被 `*out = &fh->proto` 交出去
    ⇒ `k_ops` 也算被发布（这就是 B0 的真实形态，2026-11-13 实测：只看一层只能认 5 条，认不出 19 条）。
    """
    if not inner:
        return {}
    texts = {}
    for p in wc._sources(root):
        try:
            texts[p] = wc._strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        except OSError:
            pass
    inner_set = set(inner)
    # ---- ① 载体 → {符号}：载体是"装着这些符号的结构/指针变量名" ----
    carrier: dict[str, set[str]] = {}
    #    (a) 结构体初始化器元素：`xxx_t tbl = { .f = sym, ... }`（花括号配对取块）
    for _p, t in texts.items():
        for m in re.finditer(r"([A-Za-z_]\w*)\s*=\s*\{", t):
            i = t.index("{", m.start())
            depth = 0
            j = i
            while j < len(t):
                if t[j] == "{":
                    depth += 1
                elif t[j] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            body = t[i:j + 1]
            # **两种初始化器都要认**（2026-11-13 实测踩到）：
            #   · 指定初始化器 `.field = sym`；
            #   · **位置初始化器**（B0 的 EFI 协议表正是这种）：`{ REV, stfs_b0_file_open, ... }`。
            # 只认前者时 `k_file_ops` 的 14 个元素一个都提取不到 ⇒ D 档只认 5 条（应 19 条）。
            syms = {s for s in re.findall(r"[A-Za-z_]\w*", body) if s in inner_set}
            if syms:
                carrier.setdefault(m.group(1), set()).update(syms)
        #    (b) 字段赋值：`obj->f = sym` / `vol->sfsp.open = sym`（含多级成员）
        for m in re.finditer(r"([A-Za-z_]\w*)\s*(?:->|\.)[\w\.\s>-]*?=\s*&?\s*([A-Za-z_]\w*)\s*;", t):
            obj, rhs = m.group(1), m.group(2)
            if rhs in inner_set:
                carrier.setdefault(obj, set()).add(rhs)
    # ---- ② 发布证明：先把**所有被交出去的标识符**收成 published_any（不只是载体！）----
    #   `fh` 这种**句柄**不是"表"，但它被 `*out = &fh->proto` 交出去 ⇒ 必须进集合，
    #   否则"表 → 句柄字段 → install"这条**两跳链**断在第一跳（2026-11-13 实测：D 档只认 5 条）。
    published: set[str] = set()
    for _p, t in texts.items():
        # ① `install_protocol_interface(...)` 里**所有** `&ident` 都算被发布。
        #    ⚠️ 不能只取第一个 `&`：`install_protocol_interface(NULL, &g_guid, &k_ops)` 里
        #    第一个是 GUID，真正的表在**第三个**实参（2026-11-13 自检 G 当场抓到 got=[]）。
        for m in re.finditer(r"install_protocol_interface\s*\(", t):
            seg = t[m.end():]
            cut = seg.find(";")
            if cut != -1:
                seg = seg[:cut]
            published.update(re.findall(r"&\s*([A-Za-z_]\w*)", seg))
        # ② `*out = &X` / `.field = &X`
        published.update(re.findall(PUB_CAPTURE[1], t))
        published.update(re.findall(PUB_CAPTURE[2], t))
    # ---- ③ 传递到不动点：`X->f = V`（V 是载体）且 X 已发布 ⇒ V 也算发布 ----
    changed = True
    while changed:
        changed = False
        for var in carrier:
            if var in published:
                changed = changed or False
                continue
            for _p, t in texts.items():
                for m in re.finditer(r"([A-Za-z_]\w*)\s*(?:->|\.)[\w\.\s>-]*?=\s*&?\s*"
                                     + re.escape(var) + r"\b", t):
                    if m.group(1) in published:
                        published.add(var)
                        changed = True
                        break
                if var in published:
                    break
    out: dict[str, str] = {}
    for var in published:
        for s in carrier.get(var, ()):
            out.setdefault(s, f"载体 {var} 已发布（含传递发布）")
    return out


def judge(root: Path = REPO, quiet: bool = False) -> int:
    facts = collect(root, wc.PKGS)
    pub = facts["pub"]
    defs, refs = facts["defs"], facts["refs"]
    syms = sorted({s for _p, s in pub})
    # A 档：既没有 .c 定义、也没有头内联定义 ⇒ 真的"指空实现"
    undeclared_def = [s for s in syms if s not in defs and s not in facts["hdr_def"]]
    zero = [s for s in syms if s in defs and refs[s]["same"] == 0 and refs[s]["cross"] == 0]
    inner_all = [s for s in syms if s in defs and refs[s]["same"] > 0 and refs[s]["cross"] == 0]
    wired = [s for s in syms if s in defs and refs[s]["cross"] > 0]
    # **D 档（外部 ABI）**：表元素 + 载体确实被发布 ⇒ 从 C 里剔除（不是免死金牌：死表仍留在 C）。
    dabi = external_abi(root, wc.PKGS, inner_all, facts)
    inner = [s for s in inner_all if s not in dabi]

    # B 档的**唯一权威**（工单 #5）：`wired_consumer.authoritative()`（它有台账）。
    # 本文件只转述 + 报告口径差异，不在这条事实上判死。
    auth = wc.authoritative(root, BASELINE)
    rec = reconcile_b(facts, auth)
    reasons = load_reasons(INTERNAL)

    if not quiet:
        print("=== 第三层覆盖网：各包公开头函数 ↔ 实现 ↔ 消费者 ===")
        print(f"  公开头声明 {len(syms)} 个（{len(pub)} 条声明行）："
              f"A 无定义 {len(undeclared_def)}、B 零消费者 {len(auth['flagged'])}（权威口径）、"
              f"C 仅包内引用 {len(inner)}、D 外部 ABI {len(dabi)}、W 跨包接线 {len(wired)}")
        if dabi:
            _ex = ", ".join(sorted(dabi)[:3])
            _ev = sorted(dabi.items())[0][1]
            # **不用 f-string 拼这一段**：内层引号 + 全角括号混排时 Python 3.12 的 f-string 解析器会咬
            # （2026-11-13 真实踩到：这一行把整个文件变成 SyntaxError，五条判据之一当场跑不了）。
            print("        └ D 档（外部 ABI，不计 C 债务）：固件/外部调用方在二进制里调，源码无调用点；"
                  "例：" + _ex + "（" + _ev + "）")

    check(not undeclared_def, "A 公开头声明的函数全仓都有定义（API 不指空实现）",
          f"{len(undeclared_def)} 个无定义：{', '.join(undeclared_def[:6])}")
    # ── B 档：**只有一条判据**（工单 #5）。权威 = wired_consumer（它有 wired-baseline.txt 台账）。
    #    本文件不再对「公开符号零消费者」出判词：两套扫描面在"嵌套 .h 里的声明算定义位还是算
    #    消费者"上必然不同，各自判死会互相定罪（`:341-349` 真现场差点删掉有效证据）。
    #    这里只 REPORT；红的责任在 gate_all 里的 `wired_consumer.py` 那一步。
    print("  B 档（零消费者 + 基线棘轮）：权威 = wired_consumer —— 本文件只报告、不判死")
    print(f"        REPORT 权威：零消费者 {len(auth['flagged'])} 个 / 基线 {len(auth['base'])} 行；"
          f"本文件口径 {len(zero)} 个")
    if rec["auth_new"]:
        print(f"        REPORT 基线外新增 {len(rec['auth_new'])} 个（由 wired_consumer 判红）："
              + ", ".join(rec["auth_new"][:6]))
    else:
        print("        REPORT 基线外新增 0 个（权威口径：棘轮成立）")
    if rec["auth_gone"]:
        print(f"        REPORT 基线内已消失 {len(rec['auth_gone'])} 个（权威只提示可删，不算红）："
              + ", ".join(rec["auth_gone"][:6]))
    if rec["diverged"]:
        print(f"        REPORT 口径分歧 {len(rec['diverged'])} 条基线行：本文件判「有消费者」、"
              "权威判「仍零消费者」 ⇒ **保留基线行，以权威为准**（旧实现会把它们判成死行）："
              + ", ".join(rec["diverged"][:6]))
    if rec["only_here_zero"]:
        print(f"        REPORT 反向分歧 {len(rec['only_here_zero'])} 个：本文件判「零消费者」、"
              "权威判「有消费者」（只报告）：" + ", ".join(rec["only_here_zero"][:6]))
    if rec["unjudged"]:
        print(f"        REPORT 基线里 {len(rec['unjudged'])} 行不在本文件扫描面内，判不了（不替权威定罪）："
              + ", ".join(rec["unjudged"][:6]))
    no_reason = [s for s in inner if s not in reasons]
    blank_reason = [s for s in inner if s in reasons and not reasons[s]]
    check(not no_reason, "C 仅包内引用的公开函数已登记为内部面（header-surface-internal.txt）",
          f"{len(no_reason)} 个未登记：{', '.join(no_reason[:6])}")
    check(not blank_reason, "C 每条内部面登记都写明了理由（不是免死金牌）",
          f"{len(blank_reason)} 条无理由：{', '.join(blank_reason[:6])}")
    # **登记 ≠ 已接上**（Lead 2026-11-12 硬约束：只"登记一行"不许变绿）。
    # 但**判成「长期内部面」并写明实质理由**是第二清账路 ⇒ 会从债务里剔除（2026-11-12 更正：
    # 原文把"登记一行"与"判性质"混成一件，会让人以为写理由没意义）。
    # header-surface-internal.txt 是**债务台账**：一行还在 = 一笔债没清 ⇒ 判据 C 仍红。
    # 清账只有两条路：① 补真实跨包消费者 ⇒ 删行；② owner 判「长期内部面」并在行内写明理由。
    cleared = [s for s in inner
               if s in reasons and ("长期内部面" in reasons[s] or "已接线" in reasons[s])]
    debt = [s for s in inner if s not in cleared]
    check(not debt,
          "C 内部面债务已清（接线并删行 / 或判为「长期内部面」并写明理由）",
          f"仍欠 {len(debt)} 笔：{', '.join(debt[:6])}（台账 verify/header-surface-internal.txt）")
    if debt:
        print(f"        └ 债务台账：{len(debt)} 条待 owner 清账；"
              "**登记/填理由本身不减少债务**，但**判成「长期内部面」并写明实质理由**会从债务里剔除"
              "（非实质理由如「暂时没人用」不算）")

    # ── 清单自证②：台账/登记簿里的**每一行都要有人用得着**（死行 = 假账）─────────
    # 为什么必须加（Lead 2026-11-13：「清单里每一项都要有人证明它真会被咬到」）：
    # 上面几条只证明了「该登记的没登记 ⇒ 红」，证明不了「登记了却已经不该登记」。
    # 行只增不减时台账会攒死行：符号已经变成 D 档（真接线了），或已经不在公开头里
    # （挪进 `*_internal.h` / 删了），而那一行还躺着 —— 它不制造红，只制造**假账**：
    # 后来人以为那是一笔还没清的债，去"清"一个不存在的债。
    # 实测形态（2026-11-13 drv-linux 收窄 B0）：12 条 helper 挪进 `stfs_efi_internal.h` 后，
    # 台账里那 12 行立刻是死行，而判据当时全绿 —— 本条就是抓这个的。
    stale_c = sorted(s for s in reasons if s not in set(inner_all))
    check(not stale_c,
          "C 台账无死行（每行都对应一个仍在公开头、仍只被包内引用的符号）",
          f"{len(stale_c)} 条死行：{', '.join(stale_c[:6])}（台账 verify/header-surface-internal.txt）")
    # B 档的「登记簿死行」自证已并入上面的 REPORT（工单 #5）：本文件**不再**判「基线某行是死行」。
    # 真现场（2026-11-13）：本文件判 `stfs_journal_inline_capacity` 为死行，而 wired_consumer
    # 说它"仍是零消费者" —— 两个工具各有扫描面，一方替另一方定罪会**删掉有效证据**。
    # 现在由 `rec['diverged']` 如实列出分歧并保留基线行；`rec['unjudged']` 列出判不了的行。
    return 0 if FAIL == 0 else 1


def self_test() -> int:
    """判据自检：合成夹具，**负例必红、正例不误伤**（零仓库依赖）。"""
    import tempfile
    with _tmpdir.tmpdir() as td:
        root = Path(td)
        pk = "99-测试包"
        (root / pk / "test").mkdir(parents=True)
        # A 无定义 / B 有定义零消费者 / C 只有包内引用 / D 跨包接线
        (root / pk / "h.h").write_text(
            "int stfs_a_undeclared(void);\n"
            "int stfs_b_zero(void);\n"
            "int stfs_c_inner(void);\n"
            "int stfs_d_wired(void);\n", encoding="utf-8")
        (root / pk / "a.c").write_text(
            "int stfs_b_zero(void) { return 0; }\n"
            "int stfs_c_inner(void) { return 0; }\n"
            "int stfs_d_wired(void) { return 0; }\n"
            "/* 注释提到 stfs_b_zero 不算消费者 */\n"
            "int user(void) { return stfs_c_inner(); }\n", encoding="utf-8")
        other = "98-别的包"
        (root / other).mkdir()
        (root / other / "o.c").write_text("int call(void) { return stfs_d_wired(); }\n",
                                          encoding="utf-8")
        facts = collect(root, [pk, other])
        syms = {s for _p, s in facts["pub"]}
        undecl = [s for s in syms if s not in facts["defs"]]
        zero = [s for s in syms if s in facts["defs"]
                and facts["refs"][s]["same"] == 0 and facts["refs"][s]["cross"] == 0]
        inner = [s for s in syms if s in facts["defs"]
                 and facts["refs"][s]["same"] > 0 and facts["refs"][s]["cross"] == 0]
        wired = [s for s in syms if s in facts["defs"] and facts["refs"][s]["cross"] > 0]
        check(undecl == ["stfs_a_undeclared"], "自检A：声明无定义 ⇒ 归入 A 档（必红）",
              f"got={undecl}")
        check(zero == ["stfs_b_zero"], "自检B：注释提到自己**不算**消费者 ⇒ 归入 B 档",
              f"got={zero}")
        check(inner == ["stfs_c_inner"], "自检C：只有包内引用 ⇒ 归入 C 档（不是已接线）",
              f"got={inner}")
        check(wired == ["stfs_d_wired"], "自检D：跨包引用 ⇒ 归入 D 档（正例，不误伤）",
              f"got={wired}")
        # 理由登记表：无理由行必须判"未写"
        reg = root / "reg.txt"
        reg.write_text("# 注释行\n"
                       "stfs_c_inner  # 理由：仅包内 SPI，库外无消费者\n"
                       "stfs_x_naked\n", encoding="utf-8")
        rr = load_reasons(reg)
        check(bool(rr.get("stfs_c_inner")), "自检E：写了理由的登记行能读出理由", f"got={rr}")

        # ---- D 档（外部 ABI）三条控制（Lead 2026-11-13）----
        #   正例：表元素 + 载体经 install_protocol_interface 发布 ⇒ D（不计 C 债务）
        #   负例①：同样的表**没有任何发布** ⇒ 仍红（死表 = 债务）
        #   负例②：`obj->field = sym` 但 obj 从未交给外部 ⇒ 仍红
        (root / pk / "efi.c").write_text(
            "static const stfs_efi_file_ops_t k_ops = {\n"
            "    .open = stfs_abi_published,\n"
            "    .close = stfs_abi_dead_table,\n"
            "};\n"
            "static const stfs_efi_file_ops_t k_ops_dead = {\n"
            "    .open = stfs_abi_dead_never_published,\n"
            "};\n"
            "void publish(void) {\n"
            "    install_protocol_interface(NULL, &g_guid, &k_ops);\n"
            "    handler->open = stfs_abi_field_dead;\n"
            "}\n", encoding="utf-8")
        (root / pk / "h.h").write_text(
            (root / pk / "h.h").read_text(encoding="utf-8")
            + "int stfs_abi_published(void);\n"
            + "int stfs_abi_dead_table(void);\n"
            + "int stfs_abi_dead_never_published(void);\n"
            + "int stfs_abi_field_dead(void);\n", encoding="utf-8")
        (root / pk / "abi.c").write_text(
            "int stfs_abi_published(void) { return 0; }\n"
            "int stfs_abi_dead_table(void) { return 0; }\n"
            "int stfs_abi_dead_never_published(void) { return 0; }\n"
            "int stfs_abi_field_dead(void) { return 0; }\n", encoding="utf-8")
        f2 = collect(root, [pk, other])
        syms2 = {s for _p, s in f2["pub"]}
        inner2 = [s for s in syms2 if s in f2["defs"]
                  and f2["refs"][s]["same"] > 0 and f2["refs"][s]["cross"] == 0]
        d2 = external_abi(root, [pk, other], inner2, f2)
        # 注意：k_ops 里还有 `.close = stfs_abi_dead_table` —— 它和正例**同一个已发布的表**，
        # 所以它也是 D（这是正确口径：发布单位是"表"，不是"元素"）。
        check("stfs_abi_published" in d2,
              "自检G（正例）：表元素 + 载体经 install_protocol_interface 发布 ⇒ D 档",
              f"got={sorted(d2)}")
        check("stfs_abi_dead_never_published" not in d2,
              "自检H（负例①）：同样的表但**没有任何发布** ⇒ 仍在 C（死表 = 债务）",
              f"got={sorted(d2)}")
        check("stfs_abi_field_dead" not in d2,
              "自检I（负例②）：`obj->field = sym` 但 obj 从未交给外部 ⇒ 仍在 C",
              f"got={sorted(d2)}")
        check("stfs_x_naked" in rr and not rr["stfs_x_naked"],
              "自检F：只写符号不写理由 ⇒ 读成空理由（会被判红）", f"got={rr}")

        # ---- Option A（Lead 2026-11-13）：`*_internal.h` 不算公开面，且两处口径必须一致 ----
        (root / pk / "storage.h").write_text("int stfs_pub_api(void);\n", encoding="utf-8")
        (root / pk / "storage_internal.h").write_text("int stfs_internal_api(void);\n",
                                                      encoding="utf-8")
        (root / pk / "spi.c").write_text(
            "int stfs_pub_api(void) { return 0; }\n"
            "int stfs_internal_api(void) { return 0; }\n"
            "int user2(void) { return stfs_internal_api(); }\n", encoding="utf-8")
        f3 = collect(root, [pk, other])
        pub3 = {s for _p, s in f3["pub"]}
        check("stfs_internal_api" not in pub3,
              "自检J（Option A 正例）：声明在 `*_internal.h` ⇒ **不计入**公开面", f"got={sorted(pub3)}")
        check("stfs_pub_api" in pub3,
              "自检K（Option A 负例）：声明在 `storage.h`（公开头）⇒ **仍计入**公开面",
              f"got={sorted(pub3)}")
        # 两脚本同一口径：wired_consumer 不得把"只在内部头声明"的符号报成"公开但零消费者"。
        flagged3, _total3, _where3 = wc.scan(root, [pk, other])
        check("stfs_internal_api" not in flagged3,
              "自检L（两处口径一致）：`wired_consumer` 也不把内部头符号当公开面",
              f"got={sorted(flagged3)}")

    # ---- 交叉断言（工单 #5）：**只被一方认作死行**的符号，两方结论必须一致 ------------
    # 夹具（独立临时根，避免与上面夹具的符号混在一起）：
    #   符号在「包根公开头 + 嵌套头」各声明一次、只在 .c 定义、无消费者。
    #   本文件只把包根公开头算 own ⇒ 嵌套头那处被数成"包内引用" ⇒ 本文件判"有消费者"；
    #   权威（wired_consumer，有台账）把任何 .h 里的声明当定义位扣掉 ⇒ 判"仍零消费者"。
    #   旧实现：本文件把这行判成"基线死行" ⇒ 与权威相反。降级后：只报告分歧、保留基线行。
    with _tmpdir.tmpdir() as td2:
        root2 = Path(td2)
        pk2, other2 = "99-测试包", "98-别的包"
        (root2 / pk2 / "sub").mkdir(parents=True)
        (root2 / other2).mkdir()
        (root2 / pk2 / "pub.h").write_text("int stfs_cross_b(void);\n", encoding="utf-8")
        (root2 / pk2 / "sub" / "inner.h").write_text("int stfs_cross_b(void);\n",
                                                      encoding="utf-8")
        (root2 / pk2 / "def.c").write_text("int stfs_cross_b(void) { return 0; }\n",
                                             encoding="utf-8")
        bl2 = root2 / "baseline.txt"
        bl2.write_text("stfs_cross_b\n", encoding="utf-8")
        auth2 = wc.authoritative(root2, bl2, pkgs=[pk2, other2])
        rec2 = reconcile_b(collect(root2, [pk2, other2]), auth2)
        check(auth2["flagged"] == {"stfs_cross_b"} and "stfs_cross_b" in rec2["only_auth_zero"],
              "自检M（#5 交叉断言）：同一符号被本文件判「有消费者」、被权威判「零消费者」",
              f"auth={sorted(auth2['flagged'])} only_auth_zero={rec2['only_auth_zero']}")
        check("stfs_cross_b" in rec2["diverged"]
              and not rec2["auth_new"] and not rec2["auth_gone"],
              "自检N（#5 交叉断言）：降级后只报告分歧、保留基线行（与权威一致：不判死）",
              f"diverged={rec2['diverged']} new={rec2['auth_new']} gone={rec2['auth_gone']}")
    print(f"  —— header_surface 判据自检：通过 {PASS}，失败 {FAIL}")
    return 0 if FAIL == 0 else 1


def emit_internal(root: Path = REPO) -> int:
    """生成 C 档登记表骨架（只写候选符号，理由留空 ⇒ 人不填就判红）。"""
    facts = collect(root, wc.PKGS)
    inner_all = sorted(s for s in {x for _p, x in facts["pub"]}
                       if s in facts["defs"] and facts["refs"][s]["same"] > 0
                       and facts["refs"][s]["cross"] == 0)
    # D 档（外部 ABI）不进台账：它们是**发布给外部调用方**的，不是"仅包内引用"的债务。
    dabi = external_abi(root, wc.PKGS, inner_all, facts)
    inner = [s for s in inner_all if s not in dabi]
    lines = ["# ============================================================================",
             "# 「公开头函数 · 仅包内引用」内部面登记表（header_surface.py 判据 C）",
             "# 纪律：每一行都必须写明理由 —— 为什么它**不需要**库外消费者（SPI/内部原语/",
             "#       本批只交付半…）。没有理由 = 判红，不是免死金牌。",
             "# 生成：python verify/header_surface.py --emit-internal",
             "# ============================================================================"]
    lines += [f"{s}  #" for s in inner]
    INTERNAL.write_text(chr(10).join(lines) + chr(10), encoding="utf-8")
    print(f"已写出 {INTERNAL.relative_to(REPO)}：{len(inner)} 个候选（理由待填）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--emit-internal", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if a.emit_internal:
        return emit_internal()
    rc = judge()
    print(f"\n==== header_surface：通过 {PASS} 项，失败 {FAIL} 项 ====")
    return rc


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
