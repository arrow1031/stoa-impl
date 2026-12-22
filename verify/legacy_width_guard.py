#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""verify/legacy_width_guard.py —— B7-B1：旧宽度**禁止性**守卫（机械判据，**有牙**）。

裁定（人类，2026-10-25）：「旧卷？我们没发布就不存在旧格式，把那个格式当彻底不存在处理」。
⇒ 盘上**格式宽度字段**（总账 `struct_size`、头前缀 `entry_stride`、头前缀 `prefix_bytes`）
   不符时只能按「不是本格式的记录」判 **CORRUPT**；**不得**返回 `NOT_SUPPORTED` /
   `VERSION_MISMATCH`（那等于承认「存在一个我们认识的旧格式」，就是兼容层分支）。

本脚本守两件事（只对**宽度比较**生效，不误伤 API 层 `struct_size` 入参校验）：
  ① **形态**：`<x>.struct_size` / `->struct_size` / `entry_stride` / `prefix_bytes` 参与
     `!=` / `==` 比较，且**其后 4 行内** `return STFS_ERR_NOT_SUPPORTED|VERSION_MISMATCH;` ⇒ 红；
  ② **命名**：`old_width` / `legacy_width` / `compat_width` 这类旧宽度标识 ⇒ 红；
  ③ **口令注释**：三个格式宽度判定点（`20/safepath.c`、`40/ledger.c`、`50/journal_layout.c`）
     必须留着裁定痕迹（「单一格式」或「旧格式不存在」），否则后来者不知道这是有意取舍。

判据有牙：`--self-test` 用**内联夹具**（不写文件）注入多条真分叉形态（必须红）+ 合法形态
（必须不误判），并扫真树；任一不符 ⇒ 红。**只靠正则恒绿会被这里抓住**（负例就是真分支形态）。
API 入参 `struct_size` 与 `map_version` 一样只用**具名放行**（文件 + 判定点标记），不是全局白名单。

用法：
  python verify/legacy_width_guard.py               # 扫全仓（rc=0 绿 / 1 红）
  python verify/legacy_width_guard.py --self-test   # 变异自证（夹具 + 真树；rc=0 绿 / 1 红）
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PKG_GLOB = re.compile(r'^(?:[0-9A-Fa-f]{2}|[A-Fa-f]0)-')
SCAN_SUFFIXES = {'.c', '.h'}
EXCLUDE_DIRS = {'verify', 'fs-api-design', '.git', 'build'}

# 只有这三个盘上宽度判定点必须留下裁定痕迹（改名/搬走时应由人更新本表）
HINT_FILES = [
    ("20-兼容层与安全路径/safepath.c",),
    ("40-元数据引擎/ledger.c",),
    ("50-日志体系与恢复/journal_layout.c",),
]
HINTS = ("单一格式", "旧格式不存在")

#: **宽度/格式宽度**字段（严格轴）：只有它们才"只能判 CORRUPT"。
#: 2026-11-13 收窄（Lead 裁决 1）：原来把 `map_version` 也塞进这一条，于是
#: `40-元数据引擎/file.c` 里"`NONE`/`PACK` ⇒ NOT_SUPPORTED"被当成旧宽度分叉误报 ——
#: 那是**载荷映射布局版本**（R1 v2），`NONE`（映射在载荷内、没有簇级位置可报）与
#: `PACK`（成员在共享容器里、本层没有权威偏移）**本来就不存在"簇级段"这个事实**，
#: 返回 NOT_SUPPORTED 是**如实回答**。它和"旧宽度被静默接受"是**两个不同的轴**：
#: 前者是"我没有这个信息"，后者是"我按错的理解读了盘"。
WIDTH_FIELD = re.compile(
    r"(?:\.|->)\s*(struct_size|entry_stride|prefix_bytes|legacy_width|old_width)\b"
)
#: `map_version` **单独一条**：它仍是可疑点（未知档位 ⇒ 该判 CORRUPT 而不是 NOT_SUPPORTED），
#: 但允许**具名**放行（见 `MAP_VERSION_ALLOW`）。**不许**写成全局白名单。
MAP_VERSION_FIELD = re.compile(r"(?:\.|->)\s*map_version\b")

#: **具名放行**：只有"这个文件里的这个判定点"才放行，且必须写清"为什么它不是宽度轴"。
#: 新增判定点要自己来登记（写不出理由 ⇒ 说明它可能真是旧格式分叉，那就该红）。
MAP_VERSION_ALLOW = {
    ("40-元数据引擎/file.c", "STFS_META_FILE_MAP_VERSION_NONE"):
        "映射在载荷内 ⇒ 不存在簇级段这个事实，NOT_SUPPORTED 是如实回答（不是旧宽度）",
    ("40-元数据引擎/file.c", "STFS_META_FILE_MAP_VERSION_PACK"):
        "成员在共享容器里 ⇒ 本层没有权威偏移，NOT_SUPPORTED 是如实回答（不是旧宽度）",
}

#: **具名放行（API 层入参 struct_size）**：与 `MAP_VERSION_ALLOW` 同一纪律 —— 只认
#: 「这个文件里的这个判定点」（文件 + 判定点标记全部对上），不是全局白名单。
#: 为什么不是宽度轴：`opts->struct_size` 是**调用方入参**自述结构大小（加性 ABI 的尾部
#: 声明：`!=0 && >= sizeof(*opts)` 才读尾部 `stream_name`），不是盘上格式宽度字段；
#: 块内的 NOT_SUPPORTED 是「给了流名但本版没有流存储」的能力拒绝（file.c task-155）。
#: 2026-12-15 快照真树扫描在 file.c:2993 误报的就是它。
STRUCT_SIZE_ALLOW = {
    ("40-元数据引擎/file.c", "opts->struct_size", "stream_name"):
        "file_open 的 opts->struct_size 是 API 入参尾部声明闸门；块内 NOT_SUPPORTED 是流存储能力拒绝",
}

CMP = re.compile(r'(!=|==)')
BAD_CODE = re.compile(r"return\s+STFS_ERR_(NOT_SUPPORTED|VERSION_MISMATCH)\s*;")
BAD_NAME = re.compile(r'\b(old_width|oldwidth|legacy_width|compat_width)\b', re.I)


def map_version_allowed(rel: str, window: str) -> bool:
    """这条 `map_version` 分叉是否落在**具名放行**里（文件 + 判定点标记都要对上）。"""
    rel = rel.replace(chr(92), "/")
    for (f, marker), _why in MAP_VERSION_ALLOW.items():
        if rel.endswith(f) and marker in window:
            return True
    return False


def struct_size_allowed(rel: str, window: str) -> bool:
    """API 入参 `struct_size` 判定点是否落在**具名放行**里（文件 + 全部标记都要对上）。"""
    rel = rel.replace(chr(92), "/")
    for (f, *markers), _why in STRUCT_SIZE_ALLOW.items():
        if rel.endswith(f) and all(m in window for m in markers):
            return True
    return False


def scan_text(text: str, rel: str = "") -> list[int]:
    """返回命中行号（1 起）。只认「宽度比较 + 紧邻的错误返回码」这一形态。

    `rel` 是仓根相对路径：`map_version` 与 API 入参 `struct_size` 两条具名放行需要它
    （按"文件 + 判定点标记"匹配，不是全局白名单）。
    """
    lines = text.splitlines()
    hits: list[int] = []
    for i, line in enumerate(lines):
        window = lines[i:min(len(lines), i + 5)]
        bad_jj = next((jj for jj, w in enumerate(window) if BAD_CODE.search(w)), None)
        # ⚠️ 2026-11-13 实测假红：05 的 sink 是**连着两个检查** ——
        #     `if (ctx->struct_size != sizeof(*ctx)) { return BADARG; }` 紧跟
        #     `if (ctx->journal == NULL) { return NOT_SUPPORTED; }`
        #   旧逻辑只看"5 行内有没有 NOT_SUPPORTED"，于是把**下一个检查**的回码算到
        #   宽度字段头上 ⇒ 3 处假红（而 struct_size 那条其实如实返回了 BADARG）。
        #   ⇒ 要求两者在**同一个 if 块**内：中间出现收尾的 `}` 就不算。
        if bad_jj is not None:
            closed = any(w.strip().startswith("}") for w in window[1:bad_jj])
            if closed:
                bad_jj = None
        if WIDTH_FIELD.search(line) and CMP.search(line):
            if bad_jj is not None:
                if struct_size_allowed(rel, chr(10).join(window)):
                    continue
                hits.append(i + bad_jj + 1)
            continue
        if MAP_VERSION_FIELD.search(line) and CMP.search(line):
            if bad_jj is None:
                continue
            if map_version_allowed(rel, chr(10).join(window)):
                continue
            hits.append(i + bad_jj + 1)
            continue
        if BAD_NAME.search(line):
            hits.append(i + 1)
    return sorted(set(hits))


def iter_sources() -> list[Path]:
    out: list[Path] = []
    for p in ROOT.iterdir():
        if not p.is_dir() or p.name in EXCLUDE_DIRS:
            continue
        if not (PKG_GLOB.match(p.name) or p.name == "tools"):
            continue
        for f in p.rglob("*"):
            if f.is_file() and f.suffix in SCAN_SUFFIXES and "build" not in f.parts:
                out.append(f)
    return sorted(out)


def check_hints() -> int:
    bad = 0
    for (rel,) in HINT_FILES:
        f = ROOT / rel
        if not f.is_file():
            print("[红] 缺少宽度判定点文件：%s（搬走/改名须同步本守卫）" % rel)
            bad += 1
            continue
        text = f.read_text(encoding="utf-8", errors="replace")
        if not any(h in text for h in HINTS):
            print("[红] %s：找不到裁定痕迹（%s）——它必须留着" % (rel, " / ".join(HINTS)))
            bad += 1
    return bad


def scan_tree(verbose: bool = True) -> int:
    bad = 0
    files = iter_sources()
    for f in files:
        try:
            text = f.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:
            print("[红] 读不了 %s：%s" % (f.relative_to(ROOT), exc))
            bad += 1
            continue
        for ln in scan_text(text, f.relative_to(ROOT).as_posix()):
            print("[红] %s:%d 宽度字段按 NOT_SUPPORTED/VERSION_MISMATCH 分叉（或旧宽度命名）"
                  % (f.relative_to(ROOT), ln))
            bad += 1
    bad += check_hints()
    if verbose:
        print("  扫描 %d 个源文件（包目录 + tools/，不含 verify/ 与设计子模块）" % len(files))
    return bad


# ---------------------------------------------------------------- 自检夹具

GOOD = "if (led.struct_size != (uint32_t)sizeof(stfs_disk_ledger_t)) {\n    return STFS_ERR_CORRUPT;\n}"
BAD1 = "if (led.struct_size != (uint32_t)sizeof(stfs_disk_ledger_t)) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
BAD2 = "if (p->entry_stride != STFS_JOURNAL_PARENT_ENTRY_BYTES) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
BAD3 = "if (hdr.struct_size != (uint32_t)sizeof(hdr)) {\n    return STFS_ERR_VERSION_MISMATCH;\n}"
BAD4 = "/* old_width gate */\nif (x) { return STFS_ERR_CORRUPT; }"
BAD5 = "if (led.struct_size == 88u) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
BAD6 = "if (p->prefix_bytes != STFS_JOURNAL_HEAD_PREFIX_BYTES) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
BAD7 = "if (h.map_version == STFS_META_FILE_MAP_VERSION_NONE && h.first_blk != 0u) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
BAD8 = "if (h.map_version != STFS_META_FILE_MAP_VERSION_BLOCK) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
OK_API = "if (opts->struct_size != (uint32_t)sizeof(*opts) ||\n    out->struct_size != (uint32_t)sizeof(*out)) {\n    return STFS_ERR_STRUCT_SIZE_INVALID;\n}"
OK_VER = "if (p->format_version != STFS_JOURNAL_FORMAT_VERSION) {\n    return STFS_ERR_VERSION_MISMATCH;\n}"
OK_CODE_NOMSG = "if (ctx == NULL) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
OK_MAP_CR = "if (fh->map_version == STFS_META_FILE_MAP_VERSION_PACK) {\n    return STFS_ERR_CORRUPT;\n}"
OK_MAP_NONE = "if (h.map_version == STFS_META_FILE_MAP_VERSION_NONE && h.first_blk != 0u) {\n    return STFS_ERR_CORRUPT;\n}"
# Lead 2026-11-13 要求的**新正例**：收窄之后必须仍能咬住"按宽度分叉"这个真模式。
BAD9 = "if (x->struct_size == 88u) {\n    return STFS_ERR_NOT_SUPPORTED;\n}"
# API 层入参 struct_size 闸门（file.c task-155 的真实形状：尾部声明后才读 stream_name，
# 块内 NOT_SUPPORTED 是流存储能力拒绝，不是盘上宽度分叉）。
API_TAIL = (
    "if (opts->struct_size != 0u && opts->struct_size >= (uint32_t)sizeof(*opts)) {\n"
    "    if (opts->stream_name != NULL && opts->stream_name_bytes != 0u) {\n"
    "        return STFS_ERR_NOT_SUPPORTED;\n"
    "    }\n"
    "}"
)

#: (名称, 源码, 是否必须红, 仓根相对路径)。**rel 只影响 `map_version` 的具名放行**。
FIXTURES = [
    ("N1 总账 struct_size ⇒ NOT_SUPPORTED", BAD1, True, ""),
    ("N2 entry_stride ⇒ NOT_SUPPORTED", BAD2, True, ""),
    ("N3 struct_size ⇒ VERSION_MISMATCH", BAD3, True, ""),
    ("N4 old_width 命名", BAD4, True, ""),
    ("N5 以 88 为由 ⇒ NOT_SUPPORTED", BAD5, True, ""),
    ("N6 prefix_bytes ⇒ NOT_SUPPORTED", BAD6, True, ""),
    ("N7 v1 链 map_version==0 ⇒ NOT_SUPPORTED（**未具名** ⇒ 仍红）", BAD7, True, ""),
    ("N8 未知 map_version ⇒ NOT_SUPPORTED（**未具名** ⇒ 仍红）", BAD8, True, ""),
    ("N9 收窄后仍咬真模式：struct_size==88 ⇒ NOT_SUPPORTED（Lead 2026-11-13 要求）",
     BAD9, True, ""),
    ("N10 具名放行只认文件：同一段 map_version 分叉放到别的包 ⇒ 仍红",
     BAD7, True, "70-文件块与分配/other.c"),
    ("N11 API struct_size 具名放行只认文件：同一形状放到别的包 ⇒ 仍红",
     API_TAIL, True, "70-文件块与分配/other.c"),
    ("N12 具名放行不吞 file.c 里的盘上宽度分叉：led.struct_size ⇒ NOT_SUPPORTED 仍红",
     "if (led.struct_size != (uint32_t)sizeof(led)) {\n    return STFS_ERR_NOT_SUPPORTED;\n}",
     True, "40-元数据引擎/file.c"),
    ("P1 API 层 struct_size ⇒ STRUCT_SIZE_INVALID", OK_API, False, ""),
    ("P2 format_version ⇒ VERSION_MISMATCH（版本字段，非宽度）", OK_VER, False, ""),
    ("P3 与宽度无关的 NOT_SUPPORTED", OK_CODE_NOMSG, False, ""),
    ("P4 宽度字段 ⇒ CORRUPT（本批正确形态）", GOOD, False, ""),
    ("P5 map_version==PACK ⇒ CORRUPT（合法档位判定）", OK_MAP_CR, False, ""),
    ("P6 map_version==0 且 first_blk!=0 ⇒ CORRUPT（本批正确形态）", OK_MAP_NONE, False, ""),
    ("P7 具名放行：file.c 的 NONE 判定点 ⇒ 不红（理由见 MAP_VERSION_ALLOW）",
     BAD7, False, "40-元数据引擎/file.c"),
    ("P8 具名放行：file.c 的 PACK 判定点 ⇒ 不红",
     "if (fh.map_version == (uint32_t)STFS_META_FILE_MAP_VERSION_PACK) {\n"
     "    return STFS_ERR_NOT_SUPPORTED;\n}", False, "40-元数据引擎/file.c"),
    ("P9 具名放行：file.c 的 API 入参 struct_size 尾部闸门（stream_name）⇒ 不红",
     API_TAIL, False, "40-元数据引擎/file.c"),
]


def self_test() -> int:
    fails = 0
    print("[自检] 注入夹具（负例必须红 / 正例必须不误判）：")
    for name, src, must_flag, rel in FIXTURES:
        hits = scan_text(src, rel)
        ok = bool(hits) == must_flag
        print("  [%s] %s%s" % ("OK" if ok else "FAIL", name,
                               "" if ok else "（命中 %r，期望 %s）" % (hits, "红" if must_flag else "不红")))
        if not ok:
            fails += 1
    print("[自检] 真树扫描：")
    fails += scan_tree(verbose=True)
    print("---- 旧宽度守卫自检：%s ----" % ("通过" if fails == 0 else "有红 %d 处" % fails))
    return 0 if fails == 0 else 1


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description="B7 旧宽度禁止性守卫：盘上宽度字段不得按 NOT_SUPPORTED/VERSION_MISMATCH 分叉",
    )
    ap.add_argument("--self-test", action="store_true",
                    help="变异自证：注入真分叉夹具（必须红）+ 合法夹具（不得误判）+ 扫真树")
    args = ap.parse_args(argv)
    if args.self_test:
        return self_test()
    bad = scan_tree(verbose=True)
    print("---- 旧宽度守卫：%s ----" % ("通过" if bad == 0 else "有红 %d 处" % bad))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
