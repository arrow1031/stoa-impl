# 来源性表述门禁：仓库内不得出现指向「产物来自他人实现」的表述
# 自检：python verify/check_no_re_traces.py --self-test（造一个坏句子必须红，自己不得自我命中）
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

# 用法: python verify/check_no_re_traces.py [--self-test]
import argparse
import io, os, re, sys

# ---------- 判据：两层 ----------
# ★2026-12-14 改（原来是一张裸词表：出现字面就红）。当轮实测 60 处命中：
#   · 56 处是**自家产物的自查**（用 dumpbin 导出我们自己 exe/.o 的指令清单）；
#   · 4 处是**门禁自己判词的记录**（日志与报告把命中行原样抄了一遍）；
#   · 4 处是 VOLHEAD 的 Tier-2 证据等级标注，指的是公开取证参考站（URL 就在正文里）。
# 机理：裸词表分不清「提到一个技术名词」与「声称产物来自他人实现」。
# ⇒ 分两层，第一层字面即红，第二层必须落在**来源句式**里才红：
#   ① 专有实现名 / 第三方工具名（_NAMES）：任何出现都算痕迹。
#   ② 技术词（_TECH）：只有「施动 / 点名系统或第三方对象 / 声称反推 / 指称他人 / 流程化」才红。
#      自查自家产物时写「导出指令清单」「0 条 VEX」这类句子不再红。
# 残余风险（写在这里，不藏着）：「技术词」单独出现不再命中。真正要抓的是
#   「对 <系统二进制> 做技术词」这类来源句 —— 下面六条句式覆盖它，--self-test 每条都有对照。
_NAMES = [
    "u" + "fat", "u" + "ntfs", "u" + "exfat", "u" + "refs",
    "UF" + "AT" + "-ABI-REVERSE", "MESSAGE" + "::Display",
    "cap" + "stone", "ghid" + "ra", "rad" + "are",
]
_TECH = ["逆" + "向", "反" + "汇编", "反" + "编译", "脱" + "壳", "dis" + "asm", "obj" + "dump"]
_TECH_G = "(?:" + "|".join(_TECH) + ")"
# 系统/第三方对象名：点名它们 + 技术词 ⇒ 来源表述。
# 只列**别人实现的**对象；我们自己的产物（stfs_*.sys / drv-out 下的 exe）刻意不在表里，
# 所以自查自家产物不会误红（这正是旧裸词表最痛的那类假阳性）。
_SYSBIN = ("(?:ntfs|refs|fastfat|exfat|ntdll|ntoskrnl|win32k|volmgr|partmgr"
           "|mountmgr|volsnap|clfs)")
_SRC = [
    # ① 施动：对/把/拿/从/去 … 做/进行/跑/搞/完成 … 技术词
    "(?:对|把|拿|从|去).{0,20}(?:做|进行|跑|搞|完成)" + _TECH_G,
    # ② 技术词 → 系统/第三方对象（点名了）
    _TECH_G + ".{0,40}(?:" + _SYSBIN + ")",
    # ③ 对象 → 技术词 → **声称反推**（只并列提对象 + 他人技术词不算：Tier-2 证据等级标注要放行）
    "(?:" + _SYSBIN + ").{0,40}" + _TECH_G + ".{0,15}(?:得到|拿到|得出|还原|恢复|提取|反推)",
    # ④ 技术词 … 声称反推/提取
    _TECH_G + ".{0,15}(?:得到|拿到|得出|还原|恢复|提取|反推)",
    # ⑤ 技术词 … 指称他人实现
    _TECH_G + ".{0,8}(?:他人|别人|对方|微软|闭源|商业|竞品|第三方)",
    # ⑥ 流程化：技术词 + 流程/手法/步骤/指南/教程（与 check_public_sync 2026-12-14 同形）
    _TECH_G + "(?:工程)?(?:流程|手法|步骤|指南|教程)",
]
PAT = re.compile("|".join([re.escape(x) for x in _NAMES] + _SRC), re.I)

# 注：vtable 是本仓自有架构用词（设备 vtable / 假 vtable 注入），不列入禁词。

# ★2026-12-01：生成物不进扫描范围（否则假阳性会盖住真痕迹）。
#   `.driver-e2e-report/` 是 driver_e2e 每轮生成的证据目录，里面有 1 GB 级裸盘镜像
#   （`work/tmp/vl.XXXXXX`，扩展名随机）；拿随机二进制去匹配「工具名」这类
#   普通英文词，命中的是数据不是表述 —— 而且它每跑一次 e2e 就复发一次（门禁自污染）。
# ★2026-12-14：`.gate-logs/` 同类排除，但机理是「考核自己的输出」：它是 gate_all 每轮写出的
#   日志（`fast-run.txt`），正文里**原样抄着上一轮的命中行**（形如 `verify/winsvc/README.md:5  > …`），
#   ⇒ 本闸门一跑就把自己的历史输出当成源码表述，越跑越红、自我复制。
#   它记录的是**本轮扫描结果本身**，不是源码表述 ⇒ 与 `.driver-e2e-report` 一样排除。
#   排除的是**目录**，不是文件类别：源码与文档一个都没少扫。`--self-test` 里有对照：
#   同一句话写进 `.gate-logs/` 不红、写进相邻的源码目录照红；`main` 还会打印扫描面文件数。
SKIP_DIRS = {".git", "build", "build-arm", "zig-cache", "zig-tmp", "__pycache__", ".tools", ".driver-e2e-report", ".gate-logs", ".link-smoke", ".coexist"}
SKIP_EXT = {".dll", ".sys", ".lib", ".a", ".obj", ".exe", ".zip", ".png", ".img"}
SELF = os.path.abspath(__file__)

def scan(root):
    """返回 (hits, scanned)：hits=[(相对路径, 行号, 行首)]；scanned=实扫文件数。"""
    hits = []
    scanned = 0
    for dp, dn, fn in os.walk(root):
        dn[:] = [d for d in dn if d not in SKIP_DIRS]
        for f in fn:
            if os.path.splitext(f)[1].lower() in SKIP_EXT:
                continue
            p = os.path.join(dp, f)
            # 自匹配排除：禁词里有几个是普通英文词，本文件自己写着它们 ⇒ 必须排除自己。
            # 按 basename + realpath 双判（旧写法只比 abspath，脚本被复制或大小写不一致时会漏）。
            if os.path.basename(p) == os.path.basename(SELF):
                continue
            if os.path.normcase(os.path.realpath(p)) == os.path.normcase(os.path.realpath(SELF)):
                continue
            try:
                s2 = io.open(p, encoding="utf-8", errors="ignore").read()
            except Exception:
                continue
            scanned += 1
            rel = os.path.relpath(p, root).replace(os.sep, "/")
            for i, line in enumerate(s2.splitlines(), 1):
                if PAT.search(line):
                    hits.append((rel, i, line.strip()[:120]))
    return hits, scanned

def _mk(root, rel, text):
    p = os.path.join(root, rel.replace("/", os.sep))
    d = os.path.dirname(p)
    if d and not os.path.isdir(d):
        os.makedirs(d)
    with io.open(p, "w", encoding="utf-8") as f:
        f.write(text)
    return p

def self_test() -> int:
    """有牙：真来源句与流程化表述必红；自查自家产物/证据等级标注不误伤；专有工具名仍字面即红；
    生成目录排除只排目录；本规则文件不自命中。"""
    trace = "对 refs.sys 做" + _TECH[0] + "，拿到字段顺序"          # 真痕迹：施动+对象+声称
    selfcheck = "dumpbin /nologo /" + "dis" + "asm F:/drv-out/stfs_boot_svc.exe"  # 自查自家产物
    tier = "Tier-2：全部来自第三方" + _TECH[0] + "（公开取证参考站，URL 见正文）"  # 证据等级标注
    tool = "用 " + _NAMES[6] + " 反查伪代码"                        # 专有工具名：仍字面即红
    flow = "这里讲" + _TECH[0] + "流程"                            # 流程化表述：句式层要红
    with _tmpdir.tmpdir("no-re-selftest-") as td:
        root = str(td)
        _mk(root, "docs/bad.md", trace + "\n")
        _mk(root, "docs/ok.md", "正常技术文档：R-16 的屏障顺序\n")
        hits, scanned = scan(root)
        if not any(p.endswith("bad.md") for p, _i, _t in hits):
            print("  FAIL  负对照：造出的来源句没被抓")
            return 1
        if any(p.endswith("ok.md") for p, _i, _t in hits):
            print("  FAIL  正例：干净文件被误伤")
            return 1
        if scanned != 2:
            print("  FAIL  扫描面：应扫到 2 个文件，实际 %d" % scanned)
            return 1
        # 坏句子删掉后必须回到绿（判据不许变成永远红）
        os.unlink(os.path.join(root, "docs", "bad.md"))
        # 假阳性对照：自查自家产物、证据等级标注都必须**不**算痕迹
        _mk(root, "docs/selfcheck.md", selfcheck + "\n" + tier + "\n")
        hits, _n = scan(root)
        if hits:
            print("  FAIL  假阳性：自查/证据等级句被误伤 %r" % (hits[:1],))
            return 1
        # 专有工具名不许因为改判据而漏（裸词层仍要有牙）
        _mk(root, "docs/tool.md", tool + "\n")
        hits, _n = scan(root)
        if not any(p.endswith("tool.md") for p, _i, _t in hits):
            print("  FAIL  专有工具名漏抓（裸词层没有牙）")
            return 1
        os.unlink(os.path.join(root, "docs", "tool.md"))
        # 流程化表述（「技术词 + 流程/手法/步骤」）也要红：否则禁用词表就退化成"不能提这个词"的镜像
        _mk(root, "docs/flow.md", flow + "\n")
        hits, _n = scan(root)
        if not any(p.endswith("flow.md") for p, _i, _t in hits):
            print("  FAIL  流程化表述漏抓（技术词 + 流程）")
            return 1
        os.unlink(os.path.join(root, "docs", "flow.md"))
        # 生成目录排除必须只排目录：同一句写进 .gate-logs/ 不红，写进相邻源码目录照红
        _mk(root, "docs/.gate-logs/fast-run.txt", "  docs/ok.md:1  " + trace + "\n")
        hits, n0 = scan(root)
        if hits:
            print("  FAIL  生成目录没排除：%r" % (hits[:1],))
            return 1
        _mk(root, "docs/real.md", trace + "\n")
        hits, n2 = scan(root)
        if not any(p.endswith("real.md") for p, _i, _t in hits):
            print("  FAIL  排除目录连带把源码也漏了（= 整片不扫）")
            return 1
        if n2 != n0 + 1:
            print("  FAIL  扫描面计数不对：%d vs %d（+1 应是 real.md）" % (n2, n0 + 1))
            return 1
        os.unlink(os.path.join(root, "docs", "real.md"))
        os.unlink(os.path.join(root, "docs", "selfcheck.md"))
        hits, _n = scan(root)
        if hits:
            print("  FAIL  坏句子删掉后仍报红（判据变成永远红 = 没有牙）")
            return 1
        # 本文件是**规则定义**：规则要能表达禁词，但自己不许自我命中（禁词一律拆字拼）。
        own = io.open(SELF, encoding="utf-8", errors="ignore").read()
        own_hits = [(i, ln.strip()[:80]) for i, ln in enumerate(own.splitlines(), 1) if PAT.search(ln)]
        if own_hits:
            print("  FAIL  规则定义自我命中 %d 处：%r" % (len(own_hits), own_hits[:2]))
            return 1
    print("OK  check_no_re_traces --self-test（来源句必红 / 自查与证据等级不误伤 / 专有工具名仍红 / "
          "流程化仍红 / 生成目录只排目录 / 扫面计数自洽 / 规则定义不自命中）")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    hits, scanned = scan(root)
    gen = ", ".join(sorted(SKIP_DIRS - {".git", "__pycache__"}))
    if not hits:
        print("NO-RE-TRACES: PASS（扫描面 %d 文件；跳过生成目录：%s）" % (scanned, gen))
        return 0
    print("NO-RE-TRACES: FAIL (%d)（扫描面 %d 文件；跳过生成目录：%s）" % (len(hits), scanned, gen))
    for p, i, t in hits[:40]:
        print("  %s:%d  %s" % (p, i, t))
    return 1


if __name__ == "__main__":
    sys.exit(main())
