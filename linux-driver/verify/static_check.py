#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""StFS Linux 薄层 —— 静态判据（无编译器也能跑）

设计口径（CEMENT-FLOW.md:77 / AUDIT-LINUX.md:271 L8）：
  * 判据只认外部事实：文件内容、行号、符号出现/缺失，不认组件自报计数器。
  * 门禁必须有牙：--self-test 对每条检查注入一个已知违规，若检查仍绿 => 报"无牙"并失败。

用法：
  python3 verify/static_check.py
  python3 verify/static_check.py --self-test
"""
import copy
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]      # 仓库根
DRV = ROOT / "linux-driver"
LIB_DIRS = ["05-API装配层", "20-兼容层与安全路径", "30-存储抽象层", "40-元数据引擎",
            "50-日志体系与恢复", "60-跨文件区", "70-文件块与分配", "80-翻译层与热缓存",
            "90-程序文件夹优化"]

DRIVER_FILES = [
    "stfs_linux.h", "stfs_linux_platform.h", "stfs_linux_main.c",
    "stfs_linux_dev.c", "stfs_linux_sb.c", "stfs_linux_inode.c",
    "Makefile", "Kconfig", "README.md",
    "usermode/stfs_errno_map.c", "usermode/stfs_errno_map.h",
    "usermode/test_errno_map.c",
    "usermode/stfs_attr_translate.c", "usermode/stfs_attr_translate.h",
    "usermode/test_attr_translate.c",
]

# VFS 回调 -> API 成员（drv-linux.md §1.4 的转译表，逐行可核对）
TRANSLATION = [
    ("fill_super",       "volume_open"),
    ("put_super",        "volume_close"),
    ("statfs",           "volume_query"),
    ("sync_fs",          "volume_flush"),
    ("lookup",           "file_open"),
    ("create",           "file_open"),
    ("mkdir",            "dir_create"),
    ("unlink",           "dir_remove"),
    ("rmdir",            "dir_remove"),
    ("rename",           "dir_rename"),
    ("setattr",          "file_truncate"),
    ("setattr",          "file_set_attr"),
    ("read_iter",        "file_read"),
    ("write_iter",       "file_write"),
    ("llseek",           "file_seek"),
    ("iterate_shared",   "dir_enum"),
    ("fsync",            "volume_flush"),
    ("getattr",          "file_get_attr"),
    # v1.11.0（B2a）落地的三入口：把本块三处「绕法」换掉（报告 §8 的 G1/G3/G4）
    ("fill_super",       "volume_identify"),   # 三态身份，替代「靠 volume_open 失败码猜」
    ("iget",             "file_query"),        # 按 file_id 取属性，替代「靠 lookup 顺手带」
    ("evict_inode",      "dir_close"),         # 目录槽归还，替代「借了不还」
]

# 红线（风险#6 原 P0-6）：驱动里出现即越界（库已有该能力）
REDLINE = [
    "stfs_blk_alloc_",          # 分配器：必须回转进 70
    "bitmap_",                  # 位图：30 的权威
    "journal_head",             # 日志：50 的权威
    "stfs_meta_alloc_walk_used",  # 40 的唯一枚举面，驱动只许消费结果
    "log_clusters",             # 布局常量：D0/mkfs 的权威
    "entry_area_clusters",
]

PAIRING = [
    ("volume_open", "volume_close"),
    ("file_open", "file_close"),
    ("alloc_inode", "free_inode"),
    # v1.11.0：目录句柄必须有对应的关（否则长驻挂载慢性槽泄漏，报告 §11.2）
    ("dir_create", "dir_close"),
]

C_LIKE = (".c", ".h")


def read_text(p: Path):
    try:
        return p.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None


def load_corpus():
    corpus = {}
    for rel in DRIVER_FILES:
        t = read_text(DRV / rel)
        if t is not None:
            corpus["linux-driver/" + rel] = t
    for d in LIB_DIRS:
        base = ROOT / d
        if not base.is_dir():
            continue
        for f in base.iterdir():
            if f.is_file() and f.suffix in C_LIKE:
                t = read_text(f)
                if t is not None:
                    corpus[d + "/" + f.name] = t
    return corpus


def driver_only(corpus):
    return {k: v for k, v in corpus.items() if k.startswith("linux-driver/")}


# ---------------------------------------------------------------- checks

#: 铁律 3 的**唯一**豁免块（Lead 2026-11-13 批准，必须窄）：
#: 40 的「把 -6 钉到具体返回点」能力用 `#ifdef STFS_META_TRACE_CORRUPT` 包住 `#include <stdio.h>`
#: （默认关；freestanding 构建看不到它）。那个块内的 include 不算越界 —— 它们是**显式 opt-in**，
#: 而误报会训练人「看见红就绕过」。
#: ⚠️ **只认这一个宏**：不做通用 `#ifdef` 白名单（任何 include 都能被一个空 #ifdef 藏起来 ⇒ 判据变瞎子）。
#: 豁免了几处**必须打印**（0 也打），让它始终可见、可审计。
TRACE_MACRO = "STFS_META_TRACE_CORRUPT"


def _trace_block_lines(text):
    """返回落在 `#ifdef STFS_META_TRACE_CORRUPT` 块内的行号集合（处理嵌套 #if）。"""
    inside = set()
    depth = 0
    for ln, line in enumerate(text.splitlines(), 1):
        s = line.strip()
        if s.startswith("#if"):
            if depth:
                depth += 1
            elif TRACE_MACRO in s:
                depth = 1
        elif s.startswith("#endif") and depth:
            depth -= 1
        if depth:
            inside.add(ln)
    return inside


def c01_iron_law_3(corpus):
    """铁律 3：05..90 唯一允许含 OS 系统头的文件是 20/safepath_platform_user.c（stdio）。

    2026-11-13：`#ifdef STFS_META_TRACE_CORRUPT` 块内的 include 豁免（唯一豁免，必须窄）。
    """
    bad = []
    allow = {"20-兼容层与安全路径/safepath_platform_user.c"}
    os_headers = ("stdio.h", "windows.h", "unistd.h", "fcntl.h", "io.h", "linux/")
    exempt = 0
    exempt_files = 0
    for path, text in corpus.items():
        if path.startswith("linux-driver/") or path in allow:
            continue
        inside = _trace_block_lines(text)
        hit = 0
        for ln, line in enumerate(text.splitlines(), 1):
            s = line.strip()
            if not s.startswith("#"):
                continue
            if s.startswith("#include") and any(h in s for h in os_headers):
                if ln in inside:
                    hit += 1
                    continue
                bad.append("%s:%d 库内出现 OS 头: %s" % (path, ln, s))
        if hit:
            exempt += hit
            exempt_files += 1
    # **必须打印豁免数**（0 也打）：让"豁免"始终可见，不会悄悄长大。
    print("        (C01 豁免 %d 处 / %d 个文件，全部在 #ifdef %s 块内；越界 %d 处)"
          % (exempt, exempt_files, TRACE_MACRO, len(bad)))
    return bad


def c02_no_submit_bio_wait(corpus):
    """风险#1：submit_bio_wait 是无限等 => 必须 wait_for_completion_timeout。"""
    bad = []
    for path, text in driver_only(corpus).items():
        if not path.endswith(C_LIKE):
            continue
        for ln, line in enumerate(text.splitlines(), 1):
            if "submit_bio_wait" in line and not line.strip().startswith("*"):
                bad.append("%s:%d 出现 submit_bio_wait（无限等，必须 wait_for_completion_timeout）" % (path, ln))
    return bad


#: `REDLINE` 里 `bitmap_` 的**唯一**豁免（2026-11-20 Lead 批准，同 C01 的形态）：
#: 30 通过 `kernel.consts` 给的**权威常量字段名**本身含 `bitmap_`
#: （`st_bitmap_cache_slots` 槽数 / `storage_bitmap_shard_record_bytes` 分片记录字节）。
#: 读常量 ≠ 复刻实现，而子串匹配把两者判成同一件事 ⇒ 先把这两个**精确字段路径**从行里剥掉
#: 再套 REDLINE：于是「读常量」放行，「同一行再出现任何别的 bitmap_ 符号」照样红。
#: **不做 `bitmap_` 通配放行**（那会让真正的复刻藏进来）。豁免处数必须打印（0 也打）。
REDLINE_BITMAP_CONST_OK = ("kc.st_bitmap_cache_slots",
                           "kc.storage_bitmap_shard_record_bytes")


def c03_no_redline(corpus):
    """铁律 1/2 + 风险#6：驱动不许出现库已有的实现面。

    2026-11-20：`bitmap_` 的窄豁免 —— 只认上面两个 consts 字段路径（剥掉后再判）。
    """
    bad = []
    allowed = 0
    for path, text in driver_only(corpus).items():
        if not path.endswith(C_LIKE):
            continue
        for ln, line in enumerate(text.splitlines(), 1):
            if line.strip().startswith("*") or line.strip().startswith("/*"):
                continue
            probe = line
            for ok in REDLINE_BITMAP_CONST_OK:
                if ok in probe:
                    allowed += 1
                    probe = probe.replace(ok, "")
            for pat in REDLINE:
                if pat in probe:
                    bad.append("%s:%d 红线符号 %s（库已有，驱动不许复刻）" % (path, ln, pat))
    # 豁免必须可见（同 C01 口径）：0 也打，免得它悄悄长大。
    print("        (C03 豁免 %d 处 kernel.consts 常量字段；其余红线符号照判)" % allowed)
    return bad


def c04_teardown_order(corpus):
    """§1.3 步②③：put_super 里 volume_close 必须在任何 blkdev_put/kill_block_super 之前。"""
    key = "linux-driver/stfs_linux_sb.c"
    text = corpus.get(key)
    if text is None:
        return ["%s 缺失" % key]
    lines = text.splitlines()
    start = None
    for i, line in enumerate(lines):
        if line.startswith("void stfs_linux_put_super"):
            start = i
            break
    if start is None:
        return ["%s 找不到 stfs_linux_put_super" % key]
    end = len(lines)
    for j in range(start + 1, len(lines)):
        if lines[j].startswith("}"):
            end = j
            break
    body = lines[start:end]
    close_at = None
    for i, line in enumerate(body):
        if "volume_close" in line and not line.strip().startswith("*"):
            close_at = i
            break
    if close_at is None:
        return ["%s put_super 里没有 volume_close（§1.3 步② 缺失）" % key]
    for i, line in enumerate(body):
        s = line.strip()
        if s.startswith("*") or s.startswith("/*"):
            continue
        if ("blkdev_put" in s) or ("kill_block_super" in s):
            if i < close_at:
                return ["%s put_super 内 blkdev_put/kill_block_super 早于 volume_close（行 %d < %d）"
                        % (key, start + i + 1, start + close_at + 1)]
    return []


def c05_targets():
    """D1 的「库内部头」清单 —— **单一真源**：判据与自证都从这里取。

    ★ 新增 D1 债务时，只把名字加到这里**不算完**：`c05_debt_boundary()` 每次运行都会
      拿每个 target 造一份合成语料，验证「它在 .c 里被 include 时会红」。没牙的 target
      会让 C05 当场报「判据无牙」—— 这是 2026-11-13 漏过 journal.h 之后的补丁：
      **判据看不见的债务 = 不存在**（README §6.3）。
    """
    quoted = ('"safepath.h"', '"storage.h"', '"meta.h"',
              '"journal.h"', '"journal_internal.h"', '"footprint_internal.h"')
    return quoted + tuple(t.strip('"') for t in quoted)


def _c05_scan(corpus, allow, targets):
    """纯扫描：哪些驱动文件直接 include 了库内部头（platform.h 除外）。"""
    bad = []
    for path, text in driver_only(corpus).items():
        if path in allow or not path.endswith(C_LIKE):
            continue
        for ln, line in enumerate(text.splitlines(), 1):
            s = line.strip()
            if not s.startswith("#include"):
                continue
            for t in targets:
                if t in s:
                    bad.append("%s:%d 债务越界：只有 platform.h 可 include 库内部头（%s）" % (path, ln, s))
    return bad


def c05_debt_boundary(corpus):
    """路 A 债务边界：只有 stfs_linux_platform.h 可以 include 库内部头（D1/D2）。

    除扫描仓内文件外，还**逐个 target 自证有牙**（合成语料，不依赖仓内文件）：
    判据列了哪些头，就必须证明那些头被 include 时会红 —— 否则「加了个 target」只是
    让清单变长，没人证明它咬得住。
    """
    allow = {"linux-driver/stfs_linux_platform.h"}
    targets = c05_targets()
    bad = []
    for t in targets:
        if not t.startswith('"'):
            continue            # 只验带引号形态一次，避免同一目标报两遍
        name = t.strip('"')
        probe = {"linux-driver/stfs_linux_inode.c": '#include "%s"\n' % name}
        if not _c05_scan(probe, allow, targets):
            bad.append("判据无牙：target %s 被 include 却没报越界（新增 D1 头必须证明它会红）" % t)
    bad += _c05_scan(corpus, allow, targets)
    return bad


def c06_translation_coverage(corpus):
    """§1.4：转译表每一行都必须真的落到代码里（VFS 回调 + API 成员两侧都要有）。"""
    bad = []
    src = {}
    for path, text in driver_only(corpus).items():
        if path.endswith(C_LIKE):
            src[path] = text
    joined = "\n".join(src.values())
    for vfs, api in TRANSLATION:
        if (api + "(") not in joined:
            bad.append("API 成员 %s( 未出现在驱动源码（转译表 %s 行未落地）" % (api, vfs))
        if (vfs + " =") not in joined and ("." + vfs) not in joined and ("->" + vfs) not in joined:
            if vfs not in joined:
                bad.append("VFS 回调 %s 未出现在驱动源码" % vfs)
    return bad


def _switch_codes(text):
    import re
    return set(re.findall(r"case\s+(STFS_ERR_[A-Z_0-9]+)\s*:", text))


def _row_codes(text):
    import re
    return set(re.findall(r"\{\s*(STFS_ERR_[A-Z_0-9]+)\s*,", text))


def c07_errno_table_consistency(corpus):
    """两张表必须一致：内核内联表（stfs_linux.h）vs 用户态表（usermode/stfs_errno_map.c）。"""
    k = corpus.get("linux-driver/stfs_linux.h")
    u = corpus.get("linux-driver/usermode/stfs_errno_map.c")
    if k is None or u is None:
        return ["stfs_linux.h 或 usermode/stfs_errno_map.c 缺失"]
    ks, us = _switch_codes(k), _row_codes(u)
    bad = []
    for code in sorted(ks - us):
        bad.append("内核表有 %s，用户态表没有（用户态判据会漏测）" % code)
    for code in sorted(us - ks):
        bad.append("用户态表有 %s，内核表没有（驱动会静默 -EIO）" % code)
    return bad


def c08_module_decl(corpus):
    """模块必须声明 license/description（否则 modpost 报警、模块 tainted）。"""
    text = corpus.get("linux-driver/stfs_linux_main.c")
    if text is None:
        return ["stfs_linux_main.c 缺失"]
    bad = []
    if "MODULE_LICENSE(" not in text:
        bad.append("stfs_linux_main.c 缺 MODULE_LICENSE")
    if "MODULE_DESCRIPTION(" not in text:
        bad.append("stfs_linux_main.c 缺 MODULE_DESCRIPTION")
    return bad


def c09_pairing(corpus):
    """§1.3 配对表：每个"开"都必须有对应的"关"。"""
    joined = "\n".join(v for k, v in driver_only(corpus).items() if k.endswith(C_LIKE))
    bad = []
    for open_sym, close_sym in PAIRING:
        # 必须看**调用点**（带括号），不能看裸字符串：日志文案里出现符号名不算接线
        # （--self-test 曾因此判该检查无牙，见 2026-11-11 自证记录）。
        if (open_sym + "(") not in joined:
            bad.append("配对缺开：%s(（没有调用点）" % open_sym)
        if (close_sym + "(") not in joined:
            bad.append("配对缺关：%s(（有开无关 = 残留）" % close_sym)
    return bad


def c10_lock_discipline(corpus):
    """风险#3：每次库调用进出各一次锁 => .c 里不得出现裸 sbi->api->（只许在 STFS_LIB 宏里）。"""
    bad = []
    for path, text in driver_only(corpus).items():
        if not path.endswith(".c"):
            continue
        for ln, line in enumerate(text.splitlines(), 1):
            # 只看**调用**（成员名后跟左括号）；成员存在性检查（!sbi->api->info）不算库调用。
            if re.search(r"sbi->api->\w+\s*\(", line):
                bad.append("%s:%d 裸库调用（必须经 STFS_LIB 宏，否则漏锁）" % (path, ln))
    return bad


def c11_disclaimer(corpus):
    """README 必须**如实**声明内核态的验证程度：编译状态 + 运行期状态，两层都要写。

    历史（2026-11-12 之前）：本条只认「未编译验证」。T20 真编译打通后那句话变成**假话**
    （`make` 退出码 0 / `.ko` 已产出），而假话比没话更坏 —— 判据盯着一个过期的免责声明，
    等于给「文案在骗人」发了通行证。

    ⇒ 改成两条硬要求：
      ① 编译状态必须二选一写清（「未编译验证」/「真编译通过」），不许两个都写（自相矛盾）；
      ② 运行期状态必须写「未加载」或「未挂载」——`.ko` 产出 ≠ 能挂载，这一层不能靠读者推断。
    """
    text = corpus.get("linux-driver/README.md")
    if text is None:
        return ["README.md 缺失"]
    bad = []
    compiled = "真编译通过" in text
    not_compiled = "未编译验证" in text
    if not compiled and not not_compiled:
        bad.append("README.md 未声明编译状态（须含「未编译验证」或「真编译通过」之一）")
    if compiled and not_compiled:
        bad.append("README.md 同时声明「真编译通过」与「未编译验证」⇒ 自相矛盾")
    if "未加载" not in text and "未挂载" not in text:
        bad.append("README.md 未声明运行期状态（`.ko` 产出 ≠ 能挂载，须写「未加载」或「未挂载」）")
    return bad


CHECKS = [
    ("C01", "铁律3 库内无 OS 头", c01_iron_law_3),
    ("C02", "无 submit_bio_wait", c02_no_submit_bio_wait),
    ("C03", "无红线复刻", c03_no_redline),
    ("C04", "put_super 顺序", c04_teardown_order),
    ("C05", "债务边界 D1/D2", c05_debt_boundary),
    ("C06", "转译覆盖", c06_translation_coverage),
    ("C07", "两张 errno 表一致", c07_errno_table_consistency),
    ("C08", "模块声明", c08_module_decl),
    ("C09", "拆除配对", c09_pairing),
    ("C10", "锁纪律", c10_lock_discipline),
    ("C11", "免责声明", c11_disclaimer),
]


# ---------------------------------------------------------------- mutations

def m01(c):
    for k in c:
        if k.endswith(".c") and not k.startswith("linux-driver/"):
            c[k] = c[k] + "\n#include <stdio.h>\n"
            return


def m02(c):
    c["linux-driver/stfs_linux_dev.c"] += "\nstatic void x(void){ submit_bio_wait(NULL); }\n"


def m03(c):
    c["linux-driver/stfs_linux_sb.c"] += "\nstatic int y(void){ return stfs_blk_alloc_reserve(0,0,0); }\n"


def m04(c):
    k = "linux-driver/stfs_linux_sb.c"
    c[k] = c[k].replace("void stfs_linux_put_super(struct super_block *sb)\n{",
                        "void stfs_linux_put_super(struct super_block *sb)\n{\n    blkdev_put(sb->s_bdev, NULL);")


def m05(c):
    c["linux-driver/stfs_linux_inode.c"] += '\n#include "meta.h"\n'


def m06(c):
    k = "linux-driver/stfs_linux_sb.c"
    c[k] = c[k].replace("volume_query(", "volume_query_XXX(")


def m07(c):
    k = "linux-driver/usermode/stfs_errno_map.c"
    c[k] = c[k].replace("    { STFS_ERR_TIMEOUT,               -ETIMEDOUT },\n", "")


def m08(c):
    k = "linux-driver/stfs_linux_main.c"
    c[k] = c[k].replace('MODULE_LICENSE("GPL");', "")


def m09(c):
    k = "linux-driver/stfs_linux_inode.c"
    c[k] = c[k].replace("file_close(", "file_close_XXX(")


def m10(c):
    c["linux-driver/stfs_linux_sb.c"] += "\nstatic int z(void){ return sbi->api->volume_query(0,0); }\n"


def m11(c):
    k = "linux-driver/README.md"
    # 三种违规各来一发：删掉编译状态声明、把「真编译通过」改成含糊的「已编译」、
    # 把运行期状态改成「可用」（最坏的那种：读起来像已上线）。
    c[k] = (c[k].replace("未编译验证", "已编译")
                .replace("真编译通过", "已编译")
                .replace("未加载", "可用")
                .replace("未挂载", "可用"))


MUTATIONS = {"C01": m01, "C02": m02, "C03": m03, "C04": m04, "C05": m05, "C06": m06,
             "C07": m07, "C08": m08, "C09": m09, "C10": m10, "C11": m11}


# ---------------------------------------------------------------- runner

def main(argv):
    self_test = "--self-test" in argv
    corpus = load_corpus()
    if not corpus:
        print("FATAL: 语料为空（路径不对？）")
        return 2

    fails = 0
    print("语料：%d 个文件（其中驱动 %d 个）" % (len(corpus), len(driver_only(corpus))))
    print("")
    for cid, desc, fn in CHECKS:
        bad = fn(corpus)
        if bad:
            fails += 1
            print("[%s] FAIL %s" % (cid, desc))
            for b in bad:
                print("        " + b)
        else:
            print("[%s] ok   %s" % (cid, desc))

    if self_test:
        print("")
        print("---- --self-test：逐条变异（门禁有没有牙）----")
        toothless = 0
        for cid, desc, fn in CHECKS:
            if cid == "C06":
                # C06 是「18 行转译表」的覆盖检查：只变异一行证明不了整张表有牙，
                # 所以逐行变异、逐行要求红（这也是 v1.11.0 三行新条目真正被覆盖的证据）。
                teeth = 0
                for vfs, api in TRANSLATION:
                    c2 = copy.deepcopy(corpus)
                    for k in list(c2):
                        c2[k] = c2[k].replace(api + "(", api + "_NEGCTRL(")
                    if fn(c2):
                        teeth += 1
                    else:
                        print("[C06] 无牙：行 %s -> %s 变异后仍绿" % (vfs, api))
                print("[C06] 逐行变异：%d/%d 行有牙" % (teeth, len(TRANSLATION)))
                if teeth != len(TRANSLATION):
                    toothless += 1
                continue
            mut = MUTATIONS.get(cid)
            if mut is None:
                print("[%s] SKIP 没有变异用例 => 视为无牙" % cid)
                toothless += 1
                continue
            c2 = copy.deepcopy(corpus)
            mut(c2)
            bad = fn(c2)
            if bad:
                print("[%s] 有牙：变异后被抓住（%s）" % (cid, bad[0][:90]))
            else:
                print("[%s] 无牙：注入违规后仍然绿 —— 该检查没有区分力" % cid)
                toothless += 1
        if toothless:
            fails += 1
            print("")
            print("门禁自证失败：%d 条检查无牙" % toothless)

    print("")
    print("结果：%s（fails=%d）" % ("FAILED" if fails else "PASS", fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
