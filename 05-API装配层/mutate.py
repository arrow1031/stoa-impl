#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mutate.py — 包 05 的**变异测试**（自查脚本，不属于交付面）
============================================================================
"用例通过"只说明没红，不说明能红。本脚本对装配层注入定向缺陷，逐条确认
由**05 的用例**抓到：经不起变异测试的装配面等于没有防线。

用法（在实现仓根目录）：
    python 05-API装配层/mutate.py             # 全部变异
    python 05-API装配层/mutate.py -k checkpoint # 只跑名字含该串的变异

每个变异：备份 → 改一处 → 编译 + 运行测试 → 断言"变红" → 还原。
还原用 try/finally 保证：即使中途异常也不会把缺陷留在源码里（机制照抄 40/mutate.py：
原子写 + 重试、脏交付面拒跑、恢复失败即 `SystemExit(3)` 让人看见）。

**变红要分档报**（2026-12-09）：`编译期红`（静态断言/编译器逮住，用例一条都没跑）
与 `测试红`（用例真跑了并打印 FAIL）是两件事。旧实现只认 `FAIL line N:` —— 别的包的
口径，05 从 CHECK 宏起就是 `FAIL 文件:行  条件`；错配不会报错，只会把 9 条变异**一律**
降级成"（非测试失败）"，于是"抓到了没抓到"退化回"退出码非零没非零"。

**每条变异登记"期望类型"并对账**（2026-12-09）：旧清单只写一句散文"应由 X 抓到"，脚本
从不核对**实际落在哪一档**。实测代价：3 条"编译红"里有 2 条（`装配表丢失 checkpoint 成员`、
`txn_begin 薄适配器吞掉错误码`）登记"应由用例抓到"，实际是被 `-Werror`（unused function /
unused parameter）挡下的 —— 用例一条都没跑，清单在**自欺**。现在每条带 `run`/`compile`
期望，实测对不上判 `DRIFT` 并让脚本非零退出（口径见 `MUTATIONS` 上方）。

**zig 缓存必须自己设**（2026-12-09）：本机 python 子进程是 Low IL，zig 默认缓存落
`%LOCALAPPDATA%\\zig\\tmp`（不可写）⇒ 基线直接报「编译失败 AccessDenied」，**环境问题伪装成
代码问题**（读起来像仓库编译不过）。口径照抄 `verify/stfs_pkg.py::build`：缓存与 TMP 都落包内
`build/`（`build.py` 全绿正是因为它设了这两组变量）。
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path

PKG = Path(__file__).resolve().parent
ROOT = PKG.parent
BUILD = PKG / "build"
API = ROOT / "fs-api-design"

# 源/测试/跨包闭包**从 SPEC 取**（同一事实只留一处定义：`build.py` 的 SPEC）。
# 05 的 `link_only` 有 25 份源（含包 50 的检查点引擎）——自拟清单必漏符号。
sys.path.insert(0, str(PKG))
import build as _pkg_build  # noqa: E402

SOURCES = list(_pkg_build.SPEC.sources)
TESTS = list(_pkg_build.SPEC.tests)
LINK_ONLY = [ROOT / s for s in _pkg_build.SPEC.link_only]
# 依赖头目录：**从 SPEC.includes 取**（一劳永逸——05 的闭包会随批次增长：
# 40/30/20/50 → +70 → +D0；硬编码清单必漏，vm_arm.py 已用同一口径）。
INC_DIRS = [PKG, API] + [ROOT / d for d in _pkg_build.SPEC.includes]   # E4：assembly.c 现在 include 70 的公开头

# (名称, 期望类型, 应抓到它的用例面/闸门, [(文件, 原文, 替换), ...])
# 期望类型只有两种：`run` = 应跑到用例（测试红或崩溃都算跑到）；`compile` = **只**验证编译期
# 闸门（用例一条都不会跑 —— 登记成 `run` 就是自欺）。脚本按它逐条对账，对不上判 DRIFT。
MUTATIONS = [
    # 2026-12-15（口径漂移修复）：原登记 `compile`（当时 `ea_checkpoint` 只被表初始化器引用 ⇒
    # 表位置 NULL 就变死函数，`-Werror -Wunused-function` 先红）。O1 操作码派发表加了
    # `EA_OP_WIRED(STFS_OP_CHECKPOINT, …, ea_checkpoint, …)` 之后 `ea_checkpoint` 有第二个引用
    # ⇒ 编译通过、用例真跑到表自检（`test_assembly.c:144 t != NULL` /「装配表不可用（表内有
    # NULL 成员）」）。如实登记为 `run`：这个变异现在由用例抓，编译期闸门不再替它挡。
    ("装配表丢失 checkpoint 成员", "run",
     "表内 NULL 自检（stfs_ea_table_gaps；ea_checkpoint 仍被 O1 操作码表引用 ⇒ 不再是死函数）", [
        ("assembly.c", "    .checkpoint        = ea_checkpoint,",
         "    .checkpoint        = NULL,"),
    ]),
    ("未绑定日志上下文也报成功（诚实边界被破坏）", "run", "checkpoint 未绑定 ⇒ NOT_SUPPORTED", [
        ("assembly.c", 'return STFS_ERR_NOT_SUPPORTED;   /* 未绑定日志上下文（诚实：不是"已检查点"） */',
         "return STFS_OK;"),
    ]),
    ("scope 校验被移除（枚举外取值被放过）", "run", "checkpoint scope 非枚举值 ⇒ INVALID_ARG", [
        ("assembly.c", "    if (opts->scope != (uint32_t)STFS_CHECKPOINT_TREE_TOP_DOWN &&",
         "    if (0 &&"),
    ]),
    # 2026-12-15：锚点原先是裸的 `if (opts == NULL || out == NULL) {` —— assembly.c 里有 5 处、
    # `replace(..., 1)` 只改**第一处**（ea_alloc_walk 的），实测崩在 ea_alloc_walk 而不是
    # checkpoint：判据没打在自己声明的靶上。补上 ea_checkpoint 独有的两行声明使锚点唯一，
    # 现在真由 test_assembly.c:462/463（checkpoint 空参数 ⇒ INVALID_ARG）抓红。
    ("空参数检查被移除", "run", "checkpoint 空参数 ⇒ INVALID_ARG", [
        ("assembly.c",
         "    stfs_status_t             rc;\n    uint32_t                  guard;\n\n    if (opts == NULL || out == NULL) {",
         "    stfs_status_t             rc;\n    uint32_t                  guard;\n\n    if (0) {"),
    ]),
    # 原写法 `return STFS_OK;` **删掉了调用** ⇒ 四个入参全变"未使用" ⇒ `-Werror
    # -Wunused-parameter` 先红、用例跑不到（登记"应由用例抓到"就是自欺）。改成**保留调用、
    # 丢弃返回码**：这才是"薄适配器吞掉错误码"在生产里的真实形态，而参数仍全部被使用 ⇒
    # 编译通过 ⇒ 真跑到 `test_assembly.c:275` 的坏句柄判据（`!= STFS_OK` 当场红）。
    ("txn_begin 薄适配器吞掉错误码", "run", "txn_begin 坏句柄必须非 OK", [
        ("assembly.c", "    return stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, NULL);",
         "    (void)stfs_meta_txn_begin(volume, scope, max_bytes, out_txn, NULL);\n"
         "    return STFS_OK;"),
    ]),
    ("出参 struct_size 校验被移除", "run", "checkpoint 出参尺寸必须校验", [
        ("assembly.c", "        out->struct_size != (uint32_t)sizeof(*out)) {", "        0) {"),
    ]),

    # issue #15（2026-12-09）：**表内 NULL = 0** 与"桩只回 NOT_SUPPORTED"这两条本身要能红。
    # 三条分别咬三处：① 自检（有 NULL 就不给表）② 桩的语义（不许退化成"参数错"）
    # ③ 名单漂移闸门（漏登记一个成员 ⇒ 编译期就红，不会等到运行时崩）。
    ('装配表把已装配成员置空（NULL 表位回来了）', 'run', '表内 NULL 自检（stfs_ea_table_gaps）', [
        ('assembly.c', '    .dir_close         = stfs_meta_dir_close,',
         '    .dir_close         = NULL,'),
    ]),
    ('桩先判参（把"未实现"说成"参数错"）', 'run', '20 行 rc 必须全是 -4', [
        ('assembly.c',
         'static stfs_status_t ea_stub_stream_enum(stfs_handle_t volume,\n'
         '                                         const stfs_stream_enum_options_t *opts,\n'
         '                                         stfs_stream_enum_result_t *out)\n'
         '{\n'
         '    (void)volume; (void)opts; (void)out;\n'
         '    return STFS_ERR_NOT_SUPPORTED;\n'
         '}',
         'static stfs_status_t ea_stub_stream_enum(stfs_handle_t volume,\n'
         '                                         const stfs_stream_enum_options_t *opts,\n'
         '                                         stfs_stream_enum_result_t *out)\n'
         '{\n'
         '    (void)volume; (void)opts; (void)out;\n'
         '    return STFS_ERR_INVALID_ARG;\n'
         '}'),
    ]),
    ('成员名单漏一个（漂移闸门）', 'compile', 'EA_API_MEMBER_COUNT == 76 编译期闸门', [
        ('assembly.c', 'X(extent_query) X(quota_get) X(quota_set)',
         'X(extent_query) X(quota_set)'),
    ]),

    # O1（工单 #16，2026-12-09）：这两条咬的是**新判据**自己 —— 桩的语义、与 O0 表的对账。
    # 都登记 `run`：缺陷形态分别是“错误码说错话”与“表与文档漂了”，编译器对这两种都无话可说，
    # 所以它们必须由用例/对账跑出来（登记成 compile 就是自欺）。
    ('O1 的桩退化成“成功”（未实现被伪装成能用）', 'run', 'O1 探针：桩必须回 -4（test/test_opcode.c）', [
        ('assembly.c',
         'static stfs_status_t ea_op_stub_place_hint(const stfs_ea_op_request_t *req)\n'
         '{\n'
         '    (void)req;\n'
         '    return STFS_ERR_NOT_SUPPORTED;\n'
         '}',
         'static stfs_status_t ea_op_stub_place_hint(const stfs_ea_op_request_t *req)\n'
         '{\n'
         '    (void)req;\n'
         '    return STFS_OK;\n'
         '}'),
    ]),

]

# **已评估但不可用作牙**的变异（写在案，免得后人重复踩）：
#   · O1 的“落点指向另一个真实函数”（把 `EA_OP_WIRED(STFS_OP_FILE_READ, …)` 的地址换成 `ea_dir_enum`）：
#     抓它的判据是 `test/opcode_reconcile.py`（与 O0 表逐行对账），而它住在 **python 侧**、
#     唯一执行点是 `build.py` 的 `main()`；本脚本的 `build_and_run()` 自己拼 `zig cc` + 跑可执行
#     文件（不经过 `build.py`）⇒ 注入后用例照样全绿，登记成变异会**永远 MISS**。
#     它的牙由自身 `--selftest` 的七条负对照证明（删行/改归属/改落点/桩冒充/理由错/乱用 VIA/哨兵当桩），
#     实测七条全红。要让它进本清单，得先给 harness 加“python 门禁”这一档 —— 那是另一件事。
#   · `wait==0 也照做`（把 `if (opts->wait == 0u)` 改成 `if (0)`）—— 在本面**不可观测**：
#     未绑定日志上下文时两条路径都返回 `STFS_ERR_NOT_SUPPORTED`，用例无法区分。
#     要让它可观测，需要"已绑定日志的卷"或为 `wait=0` 单列错误码（已记入审计 §5.15.1 的观察项）。



# 用例失败行的**实际格式**（`test/test_assembly.c` 的 CHECK 宏）：
#     printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);
# ⇒ `FAIL <文件>:<行>  <条件原文>`；另有两条**无定位**的 FAIL 文案（表不可用的早退、
# 表内 NULL 计数），同样以 `FAIL ` 起头。旧实现等的是 `FAIL line N: …`（别的包的口径）：
# 05 的行一条也匹配不上，于是 9 条变异一律报"（非测试失败）"——判别力归零（实测：
# 把 `.dir_close` 置 NULL 后用例打了 `FAIL …test_assembly.c:69  t != NULL`，脚本照样说"非测试失败"）。
FAIL_LINE = re.compile(r"^FAIL\b[^\n]*", re.M)
# 编译期红（zig/clang 口径）：`<文件>:<行>:<列>: error: <原文>`
COMPILE_ERROR = re.compile(r"^.*?: error: [^\n]*", re.M)


def _short(line: str) -> str:
    """把行内的仓库根绝对前缀截短（只动前缀，其余逐字保留）。"""
    return line.strip().replace(str(ROOT) + os.sep, "")


def _crash_evidence(stderr: str) -> str:
    """从 zig 运行时的 stderr 里摘崩溃要点（panic 文案 + 首帧）。

    为什么非抓 stderr 不可：进程崩掉时 stdout 走管道是**全缓冲**，缓冲区跟着进程一起没了，
    于是"没有 FAIL 行"读起来跟"用例没红"一模一样——实测「空参数检查被移除」那条：stdout 0 字节，
    真正的现场在 stderr（`panic: member access within null pointer …` + `assembly.c:367 in ea_alloc_walk`）。
    """
    lines = [ln.strip() for ln in (stderr or "").splitlines() if ln.strip()]
    if not lines:
        return "（stderr 也是空的 —— 现场没留下任何东西）"
    for i, ln in enumerate(lines):
        if "panic:" in ln:
            head = _short(re.sub(r"^thread \d+ ", "", ln))
            frame = lines[i + 1] if i + 1 < len(lines) else ""
            mm = re.match(r"^(.*?):(\d+): .* in (\w+) ", frame)
            if mm:
                head += f"（{mm.group(3)} @ {_short(mm.group(1))}:{mm.group(2)}）"
            return head
    return _short(lines[0])


def _zig_env() -> None:
    """把 zig 的缓存与临时目录指到**包内**可写目录（`build/zig-cache`、`build/zig-tmp`）。

    不设的后果（实测）：zig 默认用 `%LOCALAPPDATA%\\zig\\tmp`，而本机 python 子进程是 Low IL
    ⇒ `error: failed to create output directory …: AccessDenied` ⇒ 基线报「编译失败」，读起来
    像仓库坏了，实际是缓存目录不可写。口径照抄 `verify/stfs_pkg.py::build`（`build.py` 全绿
    正因为它在编译前设了这两组变量）。
    """
    tmp = BUILD / "zig-tmp"
    tmp.mkdir(parents=True, exist_ok=True)
    for k in ("TMP", "TEMP", "TMPDIR"):
        os.environ[k] = str(tmp)
    os.environ["ZIG_GLOBAL_CACHE_DIR"] = str(BUILD / "zig-cache")
    os.environ["ZIG_LOCAL_CACHE_DIR"] = os.environ["ZIG_GLOBAL_CACHE_DIR"]


def build_and_run() -> tuple[str, int, str, str]:
    """编译 + 运行用例，返回 `(阶段, 退出码, 标准输出, 标准错误)`。

    阶段 `"compile"` = 编译期就红（注入的缺陷被编译器/静态断言逮住，**用例一条都没跑**）；
    阶段 `"run"`     = 编译通过、用例跑过了（退出码非零才是测试红）。
    两者必须分开：把"编不过"报成"测试红"，等于拿**从没执行过的用例**作证。
    """
    BUILD.mkdir(parents=True, exist_ok=True)
    _zig_env()
    exe = BUILD / "mutate_test.exe"
    inc = []
    for d in INC_DIRS:
        inc += ["-I", str(d)]
    zig = shutil.which("zig") or str(ROOT.parent / ".tools/ziglang/zig.exe")
    cmd = [zig, "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *inc, "-o", str(exe),
           *[str(PKG / t) for t in TESTS],
           *[str(PKG / s) for s in SOURCES], *[str(p) for p in LINK_ONLY]]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        return "compile", 2, (p.stdout or "") + (p.stderr or ""), ""
    r = subprocess.run([str(exe)], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    return "run", r.returncode, (r.stdout or ""), (r.stderr or "")


def _write_text_retry(path: Path, text: str, tries: int = 5) -> None:
    """原子写 + 重试（变异测试是在改冻结包的源码：恢复阶段失败会把缺陷留在工作区）。"""
    tmp = path.with_suffix(path.suffix + ".mutate-tmp")
    last: Exception | None = None
    for i in range(tries):
        try:
            # 必须 newline="" 保持原行尾：Windows 上 write_text 会把 LF 全转 CRLF，
            # 一次变异就会把整份文件的行尾改掉（实测：assembly.c 全文件 541/511 行"变化"）。
            with open(tmp, "w", encoding="utf-8", newline="") as fh:
                fh.write(text)
            os.replace(tmp, path)
            return
        except OSError as e:  # noqa: PERF203
            last = e
            time.sleep(0.2 * (i + 1))
    if tmp.exists():
        try:
            tmp.unlink()
        except OSError:
            pass
    raise RuntimeError(f"写入失败（已重试 {tries} 次）：{path}: {last}")


def delivery_face_dirty() -> list[str]:
    """交付面相对 HEAD 已改动的文件（脏交付面上拒绝运行：中途异常就没法用 git 恢复）。"""
    if shutil.which("git") is None:
        return []
    r = subprocess.run(["git", "status", "--porcelain", "--", str(PKG.name)],
                       cwd=ROOT, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if r.returncode != 0:
        return []
    return [line[3:].strip() for line in (r.stdout or "").splitlines()]


def run_mutation(patches: list) -> tuple[bool, str, str, str]:
    """返回 `(是否变红, 红在哪一档, 实测阶段, 说明)`。

    档位 = 测试红 / 编译红 / 崩溃 / 未抓到；阶段 = `compile`（编不过，用例一条没跑）/ `run`
    （编译通过、用例跑过）。阶段**单独回传**是为了与清单登记的期望类型对账 —— 旧版把阶段埋在
    说明文字里，于是"期望 run、实际 compile"没人看得出（模块头「每条变异登记期望类型」
    记的就是这个代价）。
    """
    backups = {}
    # Lead 2026-11-13: 恢复时连 mtime/atime 一起还原（变异测试原地改源码，否则恢复后 mtime 变now，工具新鲜度判据会假红）。
    mtimes = {}
    try:
        for rel, old, new in patches:
            path = PKG / rel
            # 读也要保行尾：read_text 走 universal newlines，会把 CRLF 归一成 LF，
            # 于是"恢复"反而改了行尾，而自检用同一种归一化读法 ⇒ **看不见**这个差异。
            with open(path, "r", encoding="utf-8", newline="") as fh:
                text = fh.read()
            # 补丁锚点按 **LF** 书写，而本仓部分文件是 CRLF（不同工具产出）⇒ 必须按该文件的行尾
            # 风格适配锚点；否则锚点失配 ⇒ 变异**根本没注入** ⇒ 被误报成"用例抓不到"
            # （实测踩到：40 包 14 条里 7 条因 CRLF 文件失配而"未被抓到"）。
            crlf = "\r\n" in text
            o = old.replace("\n", "\r\n") if crlf else old
            n = new.replace("\n", "\r\n") if crlf else new
            if o not in text:
                return False, "未抓到", "", f"锚点未命中：{rel}（变异**没注入**，不是用例抓不到）"
            backups.setdefault(rel, text)
            if rel not in mtimes:
                st = path.stat()
                mtimes[rel] = (st.st_atime_ns, st.st_mtime_ns)
            _write_text_retry(path, text.replace(o, n, 1))
        stage, rc, out, err = build_and_run()
        if rc == 0:
            return False, "未抓到", stage, "注入缺陷后测试**仍然通过**（用例抓不到这类缺陷）"
        if stage == "compile":
            # 编译期就红：**用例一条都没跑**。对漂移闸门类变异这是**预期**结果
            # （名单漏登记 = 编译期报错），但它不能记成「用例抓到」。
            errs = [_short(m.group(0)) for m in COMPILE_ERROR.finditer(out)]
            tail = out.strip().splitlines()[-1] if out.strip() else "（无输出）"
            first = errs[0] if errs else _short(tail)
            return True, "编译红", stage, (f"**编译期**就红（用例一条都没跑）：{len(errs)} 处 error，"
                                          f"首条 = {first}")
        fails = [_short(m.group(0)) for m in FAIL_LINE.finditer(out)][:3]
        if not fails:
            return True, "崩溃", stage, (f"跑起来了但**没有 FAIL 行**（进程崩了，退出码 {rc}）："
                                        f"{_crash_evidence(err)}")
        return True, "测试红", stage, "测试红；FAIL 原文：" + "; ".join(fails)
    finally:
        restore_errors = []
        for rel, text in backups.items():
            try:
                _write_text_retry(PKG / rel, text)
                with open(PKG / rel, "r", encoding="utf-8", newline="") as fh:
                    restored = fh.read()
                if restored != text:
                    restore_errors.append(f"{rel}（内容不一致）")
                if rel in mtimes:
                    os.utime(PKG / rel, ns=mtimes[rel])
            except Exception as e:  # noqa: BLE001
                restore_errors.append(f"{rel}（{e}）")
        if restore_errors:
            print("  !!! 恢复失败，工作区可能残留注入缺陷：" + "；".join(restore_errors))
            print("  !!! 请执行：git -C %s checkout -- \"%s\"" % (ROOT, PKG.name))
            raise SystemExit(3)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", default="", help="只跑名字或期望里含该串的变异")
    a = ap.parse_args()

    dirty = delivery_face_dirty()
    if dirty:
        print("!! 交付面有未提交改动，拒绝在脏面上跑变异（否则异常时无法用 git 恢复）：")
        for d in dirty:
            print("   " + d)
        return 4

    print(f"包 = {PKG.name}；变异 {len(MUTATIONS)} 条；源 {len(SOURCES)} 份；"
          f"跨包闭包 {len(LINK_ONLY)} 份")
    stage, rc, out, _err = build_and_run()
    if rc != 0:
        what = "编译失败" if stage == "compile" else "用例失败"
        print("!! 基线（未变异）应当通过，实测%s（退出码 %d）：" % (what, rc))
        print(out[-2000:])
        return 2
    print("基线：未变异时用例通过 ✅")

    ran = 0
    kinds: Counter[str] = Counter()
    rows: list[tuple[str, str, str, str, str]] = []   # (判词, 名称, 期望, 实际, 档位)
    drifts = 0
    for name, expect, case, patches in MUTATIONS:
        if a.k and a.k not in name and a.k not in case:
            continue
        ran += 1
        caught, kind, observed, why = run_mutation(patches)
        kinds[kind] += 1
        # 「变红」不足以证明清单说得对：还得**红在登记的那一档**（run 还是 compile）。
        drift = caught and observed != expect
        if not caught:
            rows.append(("漏网", name, expect, "—", kind))
        elif drift:
            drifts += 1
            rows.append(("**漂移**", name, expect, observed, kind))
        else:
            rows.append(("一致", name, expect, observed, kind))
        tag = ("DRIFT" if drift else "OK  ") if caught else "MISS"
        print(f"  {tag} {name}（期望 {expect}／实际 {observed or '—'}；"
              f"应由「{case}」抓到）— {why}")
        if drift:
            print(f"         ^^ 口径漂移：清单登记「{expect}」，实测落在「{observed}」——"
                  f"要么改变异点让它真走到该档，要么把期望改成「{observed}」并写明本变异只验证哪档。")
    missed = kinds["未抓到"]
    # 分母用**实际跑的条数**：`-k` 过滤时旧的 `len(MUTATIONS)` 会把 1 条报成 9 条。
    print(f"\n变异：{ran - missed}/{ran} 条变红"
          f"（测试红 {kinds['测试红']}；编译红 {kinds['编译红']}；"
          f"无 FAIL 的非零退出 {kinds['崩溃']}）"
          + ("" if missed == 0 else f"；**{missed} 条漏网**"))
    if rows:
        print("\n期望类型 vs 实际类型（逐条对账）：")
        print("  判词    期望     实际     档位     变异")
        for verdict, name, expect, observed, kind in rows:
            print(f"  {verdict:<6} {expect:<9} {observed:<9} {kind:<6} {name}")
    if drifts:
        print(f"\n!! {drifts} 条**口径漂移**：清单登记的期望类型与实测不符（见上）。")
        print("   登记说是用例抓到、实际连用例都没跑，就是自欺 —— 不许留着。")
    return 0 if not (missed or drifts) else 1


if __name__ == "__main__":
    sys.exit(main())
