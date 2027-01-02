#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""matrix_metrics.py — 只读复算 docs/FUNCTION-MATRIX-2026-12-14.md 的七个指标。

不进快档门禁。用途只有两个：
  ① 每轮收工跑一次，把机器行贴进提交信息/矩阵文首；
  ② 数字对不上时**点名**差在哪个成员/哪个键，而不是静默给个数。

口径（与矩阵 §11.1 / §14.1 一致）：
  members            fs-api-design/stfs.h 的 stfs_api_v1 结构体里的函数指针成员数
  impl               装配到真实符号（非 ea_stub_、非 NULL）
  stub               装配到 ea_stub_*（返回 -4 的桩）
  null               装配成 NULL 或根本没装配
  driver_consumed    windows-driver 非 test 源里出现 '->member' 的成员数（≥1 次即算）
  diag_keys          stfs_win.c 里 StfsWinDiag*(L"Key") 的唯一键名数
  undocumented      上述键名在 docs/**/*.{md,txt,log} 里从未出现的个数

用法：
  python verify/matrix_metrics.py                 # 机器行 + 与矩阵期望对账
  python verify/matrix_metrics.py --explain dir_rename   # 某成员：分类 + 驱动调用点
  python verify/matrix_metrics.py --explain-key WrWantU  # 某诊断键：在 docs 哪里出现过
  python verify/matrix_metrics.py --json          # 机器可读 JSON（含差异）
  python verify/matrix_metrics.py --repo D:\\other\\repo

退出码：0 = 与矩阵期望一致；2 = 有差异（差异会逐条点名）；1 = 输入缺失。
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

# ── 矩阵里的期望值（改动矩阵的计数行时，必须同步改这里；脚本会互相核对）────────
EXPECTED = {
    "members": 77,
    "impl": 68,          # 2026-12-20（task-251 现取，HEAD 80b44fe）：67 → 68，stub 10 → 9 —— place_hint 由桩变实现
                         #   （05 assembly.c:4041 .place_hint = ea_place_hint；task-152 574b9d0，分类接受者）。
                         # 2026-12-15 00:45 更新：65 → 67。67 的来源（2026-12-14 21:22 基线 59）：
                         #   + dc1c51a 的 window_begin/commit/status（+3）
                         #   + 8ed3574 的 boot_table_read（+1）
                         #   + c4f279a 的 file_lock/file_unlock（+2，桩 → 40 的直接别名）
                         #   + W3-7 的 quota_get/quota_set（+2，桩 → 40 的 quota.c 直接别名）
    "stub": 9,           # 2026-12-20：10 → 9（place_hint 转实现，见 impl 行）
                         # 同步：12 → 10（W3-7 把 quota_get/quota_set 由 ea_stub_* 改成直接别名）
    "null": 0,
    "driver_consumed": 29,  # 2026-12-20（task-251 现取，HEAD 80b44fe）：25 → 29；+fs_check / +boot_table_read
                             #   （stfs_win.c:6977/6993/6996，task-212 79d2ef8 自愈②态只读）；+file_lock / +file_unlock
                             #   （stfs_win.c:26633-26634，1309d63 IRP_MJ_LOCK_CONTROL 分发）
                             # 2026-12-16 05:50（task-193 配额）：23 → 25；新增 quota_get / quota_set
                             #   （驱动 FSCTL 0x9228C/0x92290 → d->api->quota_get/quota_set → 05 别名 → 40 quota.c）
                             # 2026-12-15 09:05（task-51/I5）：22 → 23；新增 snapshot_clone（驱动 FSCTL 0x92288
                             #   经 d->api->snapshot_clone 调 05 ea_snapshot_clone → 40，stfs_win.c:18479）
    "diag_keys": 1402,   # 2026-12-20（task-251 现取，HEAD 80b44fe）：1259 → 1402（+143）—— 12-16 05:50 之后
                         #   多流提交累计（自愈/lock/压缩空闲/位图快照等）；本轮未逐条追，按 12-16 前例如实登记。
                         # 2026-12-16 05:50（task-193 配额）：1186 → 1259 = 本轮配额 +12 +
                         #   2ac866a 上**已存在**的 +61 漂移（同一提交实测；本轮未逐条追，先如实登记）
                         # 21:22 快照是 1139；+5 = 940d3b9 的 Format* 路标键；+1 = f8a7836 的 IsVolDirtyV；
                         #   +5 = S1c 读队列键（RdQueueBatchN/RdQueueDepthMax/RdDepthCfg/WrDepthCfg/RdDepthClampN，957eb20）
                         #   +2 = UsnReadOk（USN 驱动 945ec5d）+ RdDedupHitN（S1b 9c30f2a）；undocumented 同步 +1
                         #   +4 = N-1 的分配器上下文键（AllocCtxFail/AllocCtxNeed/AllocCtxBytes/RwRebuildFail；
                         #        写在 stfs_win.c 注释，未进 docs/ ⇒ undocumented 同步 +3）
                         #   +11 = task-100 TRIM 的 diag 键（TrimReqN/TrimReqSectors/TrimSkipCap/
                         #         TrimDsmN/TrimDsmSectors/TrimCancelN/TrimCancelSectors/TrimDropN/
                         #         TrimFailN/TrimFailRc/TrimOff；写在 windows-driver/README.md，
                         #         不在 docs/ 的覆盖口径里 ⇒ undocumented 同步 +11）
                         #   +10 = S1 mmap 的 10 个 Sec* 键（6 个计数/闸 + SecLeakN/SecLeakWhy/
                         #         SecTeardownRc/SecLeftN；全部写进 docs/S1-MMAP-2026-12-15.md）
                         #   +9 = 0c5db89 的卷身份（+10 新键 −1 删键 ClaimSelfVer）
                         #   （IS_VOLUME_DIRTY 从「读两个 vol_attrs 位」改成「一次库调用 + 转发三态」，
                         #    旧键 IsVolDirtyBits 保留、新键记 verdict）
    # 口径：**排除矩阵自身**（否则写一行证据就少一个「未文档化」——判据被自己的记录动作污染）。
    # 21:22 的 509 是「包含矩阵」的口径且来自未提交工作树，任何提交上都复现不出；见 docs §14.5。
    "undocumented": 498, # 2026-12-20（task-251 现取，HEAD 80b44fe）：485 → 498（+13；不区分大小写 497）；
                         #   同一次测量，口径同下（排除矩阵自身）。
                         # 2026-12-16 05:50（task-193）：525 → 485（现取；本轮 12 个配额键全部写进
                         #   docs/QUOTA-CONSUMER-2026-12-16.md ⇒ 不进这一格）
                         # 1186 键里 525 个在 docs/ 从未出现（08:53 起：docs/SPARSE-CONSUMERS 新文档提到 2 个原未文档化键；0c5db89 的 10 个新键全写进 docs/LIB-UPSKILL，
                         #   同时该文档把旧键 IsVolDirtyBits 写进覆盖 ⇒ 键 +9、未文档 −1；ci 514）
}

# 21:22 快照的旧值（只用于打印漂移解释，不参与判定）
BASELINE_2122 = {
    "members": 77, "impl": 59, "stub": 18, "null": 0,
    "driver_consumed": 21, "diag_keys": 1139, "undocumented": 509,
}

# 矩阵 §11.1 点名的 18 个桩（旧口径）。用来在“桩数变了”时点名是谁变了。
BASELINE_STUBS = [
    "window_begin", "window_commit", "window_status",
    "boot_table_read", "boot_handover", "boot_stage", "batch_open",
    "stream_enum", "stream_remove", "quota_get", "quota_set",
    "send_begin", "send_read", "send_end", "recv_stream",
    "file_lock", "file_unlock", "place_hint",
]

# 矩阵 §11.1 点名的 21 个“驱动调用 ≥1”的成员。用来在驱动消费数变了时点名。
BASELINE_DRIVER_CONSUMED = [
    "info", "volume_open", "volume_close", "file_open", "file_read",
    "file_write", "file_truncate", "file_get_attr", "file_set_attr",
    "dir_enum", "dir_create", "dir_remove", "dir_rename",
    "dir_remove_subject", "flush_ex", "checkpoint", "alloc_walk",
    "volume_format", "kernel", "safepath", "recycle_sweep",
]

DIAG_RE = re.compile(r'StfsWinDiag(?:Flush|FlushKey|BatchValue|BatchKey)?\(\s*L"([A-Za-z0-9_]+)"')


def read_text(p: Path) -> str:
    return p.read_text(encoding="utf-8", errors="replace")


def head_sha(root: Path) -> str:
    """当前 HEAD 的短 sha：只用来把「这一组读数是哪个提交的」打进漂移说明，不参与判定。

    拿不到 git / 不是仓库就写 unknown。为什么要有它：锚点是**按 HEAD 记**的，写死的 sha 一过夜就
    变成下一句谎话（矩阵 §14.5 的教训）。
    """
    try:
        r = subprocess.run(["git", "-C", str(root), "rev-parse", "--short", "HEAD"],
                           capture_output=True, text=True, timeout=10)
        return r.stdout.strip() or "unknown"
    except Exception:
        return "unknown"


def parse_members(root: Path) -> list[str]:
    h = read_text(root / "fs-api-design" / "stfs.h")
    i = h.find("typedef struct stfs_api_v1 {")
    if i < 0:
        i = h.find("typedef struct stfs_api_v1")
    if i < 0:
        raise SystemExit("stfs.h: 找不到 typedef struct stfs_api_v1")
    # 收尾行可能是 `} stfs_api_v1_t;` 或 `} STFS_ALIGN8 stfs_api_v1_t;`（对齐宏），
    # 所以按「行内出现 stfs_api_v1_t;」定位，不假定精确文本。
    m = re.search(r"^\}\s*(?:[A-Z0-9_]+\s+)*stfs_api_v1_t\s*;", h[i:], re.M)
    if not m:
        raise SystemExit("stfs.h: 找不到 stfs_api_v1 结构体的收尾行")
    return re.findall(r"\(\*\s*([a-z0-9_]+)\s*\)", h[i:i + m.start()])


def parse_init(root: Path) -> dict[str, str]:
    asm = read_text(root / "05-API装配层" / "assembly.c")
    k = asm.find("static const stfs_api_v1_t g_api = {")
    if k < 0:
        raise SystemExit("assembly.c: 找不到 g_api 初始化器")
    end = asm.find("\n};", k)
    block = asm[k:end]
    out: dict[str, str] = {}
    for m in re.finditer(r"^\s*\.\s*([a-z0-9_]+)\s*=\s*([^,\n]+)", block, re.M):
        out[m.group(1)] = m.group(2).strip()
    return out


def driver_sources(root: Path) -> list[Path]:
    out = []
    for p in (root / "windows-driver").rglob("*"):
        if p.suffix not in (".c", ".h"):
            continue
        if "test" in p.parts or "build" in p.parts:
            continue
        out.append(p)
    return out


def count_consumers(root: Path, members: list[str]) -> dict[str, list[str]]:
    """member -> ["file:line", ...]（按 '->member' 计，驱动侧）"""
    sites: dict[str, list[str]] = {m: [] for m in members}
    rx = {m: re.compile(r"->\s*" + re.escape(m) + r"\b") for m in members}
    for p in driver_sources(root):
        for ln, line in enumerate(read_text(p).splitlines(), 1):
            for m, r in rx.items():
                if r.search(line):
                    sites[m].append(f"{p.relative_to(root).as_posix()}:{ln}")
    return sites


def diag_keys(root: Path) -> set[str]:
    return set(DIAG_RE.findall(read_text(root / "windows-driver" / "stfs_win.c")))


# 扫描 docs/ 时必须**排除矩阵自己**：本文件会把诊断键（如 FormatNeedCtrlEntry）当证据写进
# 「证据」列，若把它算进覆盖，写一行证据就少一个「未文档化」——判据会被自己的记录动作污染。
SELF_DOC = "FUNCTION-MATRIX-2026-12-14.md"


def docs_text(root: Path) -> str:
    parts = []
    for p in (root / "docs").rglob("*"):
        if p.suffix not in (".md", ".txt", ".log"):
            continue
        if p.name == SELF_DOC:
            continue
        parts.append(read_text(p))
    return "\n".join(parts)


def undocumented_ci(root: Path, keys: set[str]) -> int:
    """不区分大小写的口径（= 矩阵 §14.1 的 PowerShell `Select-String` 默认行为）。"""
    low = docs_text(root).lower()
    return sum(1 for k in keys if k.lower() not in low)


def metrics(root: Path) -> dict:
    members = parse_members(root)
    init = parse_init(root)
    stub = [m for m in members if "ea_stub_" in init.get(m, "")]
    null = [m for m in members if init.get(m, "").strip() == "NULL"]
    impl = [m for m in members if m not in stub and m not in null]
    sites = count_consumers(root, members)
    consumed = [m for m in members if sites[m]]
    keys = diag_keys(root)
    dtext = docs_text(root)
    undocumented = sorted(k for k in keys if k not in dtext)
    return {
        "members": members, "init": init, "stub": stub, "null": null, "impl": impl,
        "sites": sites, "consumed": consumed, "keys": keys, "undocumented": undocumented,
        "undocumented_ci": undocumented_ci(root, keys),
    }


def machine_line(m: dict) -> str:
    return (f"members={len(m['members'])} impl={len(m['impl'])} stub={len(m['stub'])} "
            f"null={len(m['null'])} driver_consumed={len(m['consumed'])} "
            f"diag_keys={len(m['keys'])} undocumented={len(m['undocumented'])}")


def diff(m: dict) -> list[str]:
    got = {
        "members": len(m["members"]), "impl": len(m["impl"]), "stub": len(m["stub"]),
        "null": len(m["null"]), "driver_consumed": len(m["consumed"]),
        "diag_keys": len(m["keys"]), "undocumented": len(m["undocumented"]),
    }
    out = []
    for k, want in EXPECTED.items():
        if got[k] != want:
            out.append(f"{k}: matrix={want} actual={got[k]}")
    if got["impl"] != EXPECTED["impl"]:
        became_impl = [x for x in BASELINE_STUBS if x in m["impl"]]
        became_stub = [x for x in m["impl"] if x in BASELINE_STUBS and False]
        if became_impl:
            out.append("  变成实现的旧桩: " + ", ".join(became_impl))
        new_stub = [x for x in m["stub"] if x not in BASELINE_STUBS]
        if new_stub:
            out.append("  新增桩（旧清单里没有）: " + ", ".join(new_stub))
    if got["driver_consumed"] != EXPECTED["driver_consumed"]:
        lost = [x for x in BASELINE_DRIVER_CONSUMED if x not in m["consumed"]]
        gained = [x for x in m["consumed"] if x not in BASELINE_DRIVER_CONSUMED]
        if lost:
            out.append("  驱动调用点消失: " + ", ".join(lost))
        if gained:
            out.append("  新出现驱动调用: " + ", ".join(gained))
    if got["diag_keys"] != EXPECTED["diag_keys"]:
        out.append("  诊断键样本（前 8 个未文档化）: " + ", ".join(m["undocumented"][:8]))
    if got["undocumented"] != EXPECTED["undocumented"]:
        out.append("  未文档化键样本: " + ", ".join(m["undocumented"][:8]))
    return out


def drift_note(m: dict, sha: str) -> list[str]:
    got = {
        "members": len(m["members"]), "impl": len(m["impl"]), "stub": len(m["stub"]),
        "null": len(m["null"]), "driver_consumed": len(m["consumed"]),
        "diag_keys": len(m["keys"]), "undocumented": len(m["undocumented"]),
    }
    notes = []
    for k in ("impl", "stub", "diag_keys", "undocumented"):
        d = got[k] - BASELINE_2122[k]
        if d:
            notes.append(f"{k} {BASELINE_2122[k]}→{got[k]} ({d:+d})")
    if got["undocumented"] != BASELINE_2122["undocumented"]:
        notes.append(f"undocumented 锚点（均排除矩阵自身）：2002de9=513（ci 512）/ 940d3b9=517 / "
                     f"{sha}={got['undocumented']}（ci {m['undocumented_ci']}）⇒ 21:22 的 509 在任何提交上都复现不出，"
                     f"且它把矩阵自己算进了覆盖（矩阵 §14.5 锚点表记账）")
    return notes


def main() -> int:
    ap = argparse.ArgumentParser(description="只读复算功能矩阵指标")
    ap.add_argument("--repo", default=str(Path(__file__).resolve().parent.parent))
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--explain", metavar="MEMBER")
    ap.add_argument("--explain-key", metavar="KEY")
    args = ap.parse_args()

    root = Path(args.repo).resolve()
    if not (root / "fs-api-design" / "stfs.h").is_file():
        print(f"missing: {root / 'fs-api-design' / 'stfs.h'}（先 submodule update --init fs-api-design）",
              file=sys.stderr)
        return 1

    m = metrics(root)
    diffs = diff(m)

    if args.explain:
        name = args.explain
        if name not in m["members"]:
            print(f"成员 {name} 不在 stfs_api_v1 里（共 {len(m['members'])} 个）", file=sys.stderr)
            return 1
        if name in m["stub"]:
            cls = "stub"
        elif name in m["null"]:
            cls = "null"
        else:
            cls = "impl"
        print(f"member={name} class={cls} init={m['init'].get(name, '<未装配>')}")
        sites = m["sites"].get(name, [])
        print(f"driver_call_sites={len(sites)}")
        for s in sites:
            print("  " + s)
        return 0

    if args.explain_key:
        key = args.explain_key
        if key not in m["keys"]:
            print(f"诊断键 {key} 不在 stfs_win.c 的键集里", file=sys.stderr)
            return 1
        hits = []
        for p in (root / "docs").rglob("*"):
            if p.suffix not in (".md", ".txt", ".log"):
                continue
            for ln, line in enumerate(read_text(p).splitlines(), 1):
                if key in line:
                    hits.append(f"{p.relative_to(root).as_posix()}:{ln}")
        print(f"key={key} documented={bool(hits)} hits={len(hits)}")
        for h in hits[:20]:
            print("  " + h)
        return 0

    if args.json:
        print(json.dumps({
            "metrics": {k: v for k, v in {
                "members": len(m["members"]), "impl": len(m["impl"]), "stub": len(m["stub"]),
                "null": len(m["null"]), "driver_consumed": len(m["consumed"]),
                "diag_keys": len(m["keys"]), "undocumented": len(m["undocumented"]),
                "undocumented_ci": m["undocumented_ci"],
            }.items()},
            "expected": EXPECTED, "diff": diffs,
            "stubs": m["stub"], "driver_consumed_members": m["consumed"],
        }, ensure_ascii=False, indent=2))
        return 0 if not diffs else 2

    print(machine_line(m))
    print(f"口径: undocumented={len(m['undocumented'])}（键名原样大小写）"
          f"；不区分大小写={m['undocumented_ci']}（= §14.1 的 Select-String 口径）")
    note = drift_note(m, head_sha(root))
    if note:
        print("drift_vs_2026-12-14_2122: " + "; ".join(note))
    if diffs:
        print("DIFF（矩阵期望 vs 实际）：")
        for d in diffs:
            print("  " + d)
        print("结论：对不上。先看上面的点名，再决定是改代码、改矩阵，还是改本脚本的期望值。")
        return 2
    print("OK：与矩阵 §11.1/§14.2 的计数一致。")
    return 0


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8")
    except Exception:
        pass
    raise SystemExit(main())
