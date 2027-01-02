#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""check_build_proof.py —— 「跑的是不是本轮构建」的判据（task-23）

为什么换判据（2026-12-16 收割轮 §1 task-23 现场）：
  驱动的自证键只有 HKLM\SYSTEM\CurrentControlSet\Control\StFSDiag\FsdBuild。
  本轮装了 b1002（行为已变：b969 只读 → 本轮可写），键却读到 0x3C9 = 969 ——
  因为该键**跨启动持久**，旧驱动关机时还会再刷一次自己的值。
  ⇒ 键不能当判据。改成：构建系统把 proof 编成 .sys 里的**只读常量**
    b<build_id>-<source_digest 前 16 位>（windows-driver/drvbuild.py 生成、
    stfs_win.c 的 g_stfs_build_proof），判据读 ① 映像文件里的这个串，
    ② 宿主按同一份源码重算的 digest。键（StFSDiag\BuildProof）只作旁证。

判据（全绿才算绿）：
  1) 映像文件里**能搜到** expected 串（UTF-16LE，两种对齐都试）；
  2) expected = b<build_id>-<按源码重算的 digest 前 16 位>，其中 build_id 与本轮
     build_id.txt（或 --expect-build-id）一致；
  3) 若给了 --report（客机/探针上报的 JSON）：上报的 build_proof 必须等于 expected，
     **且来源必须是 file-tag**；来源是 diag-key ⇒ 直接红（那正是这次要钉死的变异：
     把内嵌串改成读键，键一残留判据就该红）。

用法：
  python verify/check_build_proof.py --sys F:\Workspace\.tools\drv-out\stfs-x.sys
  python verify/check_build_proof.py --sys ... --report probe-driver.json
  python verify/check_build_proof.py --selftest        # 判据自测（含"读键"变异）
退出码：0 绿（或自测全对）/ 1 红 / 2 用法错
"""
import pathlib as _pl
import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402 临时目录唯一实现（只许 verify/_tmpdir.py 造目录）

PROOF_RE = re.compile(r"b\d+-[0-9a-f]{16}")


def _load_drvbuild(repo: Path):
    """按仓库路径导入 drvbuild（用它**同一套**源码清单与 digest 算法，避免两套口径）。"""
    sys.path.insert(0, str(repo / "windows-driver"))
    import drvbuild  # noqa: E402
    return drvbuild


def scan_proofs(data: bytes) -> list:
    """在映像里找所有 proof 形状的串（UTF-16LE，偶/奇两种对齐都试）。

    为什么要两种对齐：串一定按 2 字节对齐落在 .rdata 里，但 .rdata 在文件里的起点
    不保证是偶数偏移；少试一种对齐就会把"有串"误判成"没串"。
    """
    found = []
    for off in (0, 1):
        try:
            txt = data[off:].decode("utf-16-le", errors="ignore")
        except Exception:
            continue
        found.extend(PROOF_RE.findall(txt))
    out = []
    for f in found:
        if f not in out:
            out.append(f)
    return out


def expected_proof(repo: Path, build_id=None) -> dict:
    db = _load_drvbuild(repo)
    bid = int(build_id) if build_id else db.compute_build_id()
    digest = db.source_digest(repo)
    return {"build_id": bid, "source_digest": digest,
            "build_proof": "b%d-%s" % (bid, digest[:16]),
            "files": len(db.proof_files(repo))}


def judge(sys_path: Path, repo: Path, build_id=None, report: dict = None) -> dict:
    res = {"verdict": "RED", "reasons": [], "expected": None, "in_sys": [], "match": False}
    if not sys_path.exists():
        res["reasons"].append("映像不存在：%s" % sys_path)
        return res
    exp = expected_proof(repo, build_id)
    res["expected"] = exp
    data = sys_path.read_bytes()
    res["in_sys"] = scan_proofs(data)
    res["match"] = exp["build_proof"] in res["in_sys"]
    if not res["match"]:
        if res["in_sys"]:
            res["reasons"].append(
                "映像里的凭据是 %s，不是本轮 %s ⇒ 这不是按当前源码构建的产物"
                % (", ".join(res["in_sys"]), exp["build_proof"]))
        else:
            res["reasons"].append(
                "映像里搜不到任何 b<id>-<16hex> 凭据 ⇒ 这份 .sys 早于 task-23（构建没内嵌 proof）")
    others = [p for p in res["in_sys"] if p != exp["build_proof"]]
    if others:
        res["stale_proofs"] = others
    if report is not None:
        got = str(report.get("build_proof") or "")
        src = str(report.get("build_proof_src") or "")
        res["report"] = {"build_proof": got, "build_proof_src": src}
        if src == "diag-key":
            res["reasons"].append(
                "上报来源是**注册表键**（%s）：键跨启动持久、旧驱动关机还会再刷一次 ⇒ "
                "这正是本轮要钉死的变异（读键 ⇒ 必须红）。凭据必须来自映像里的内嵌串。" % got)
            res["match"] = False
        elif not got:
            res["reasons"].append("上报里没有 build_proof（探针没读到凭据）")
        elif got != exp["build_proof"]:
            res["reasons"].append("上报凭据 %s ≠ 本轮 %s" % (got, exp["build_proof"]))
    if not res["reasons"]:
        res["verdict"] = "GREEN"
        res["reasons"].append("凭据 %s 在映像里，且与按源码重算的 digest 一致"
                              % exp["build_proof"])
    return res


# ------------------------------------------------------------------ selftest
def selftest() -> int:
    repo = Path(__file__).resolve().parents[1]
    exp = expected_proof(repo)
    stale = "b969-0123456789abcdef"
    bad = 0
    with _tmpdir.tmpdir("stfs-proof-") as td:
        tdp = Path(td)
        good_sys = tdp / "good.sys"
        good_sys.write_bytes(b"MZ\x00\x00" + exp["build_proof"].encode("utf-16-le") + b"\x00" * 40)
        old_sys = tdp / "old.sys"
        old_sys.write_bytes(b"MZ\x00\x00" + stale.encode("utf-16-le") + b"\x00" * 40)
        noext_sys = tdp / "noext.sys"
        noext_sys.write_bytes(b"MZ\x00\x00" + b"FsdBuild" + b"\x00" * 40)

        cases = [
            ("映像里有本轮凭据、无上报", good_sys, None, "GREEN"),
            ("旧件残留的凭据（b969）", old_sys, None, "RED"),
            ("没有内嵌凭据的老 .sys", noext_sys, None, "RED"),
            ("上报走映像文件（正确）", good_sys,
             {"build_proof": exp["build_proof"], "build_proof_src": "file-tag"}, "GREEN"),
            ("**变异：内嵌串改成读键**（键残留 b969）", good_sys,
             {"build_proof": stale, "build_proof_src": "diag-key"}, "RED"),
            ("上报读键但值恰好对（来源仍不可信）", good_sys,
             {"build_proof": exp["build_proof"], "build_proof_src": "diag-key"}, "RED"),
            ("上报文件来源但值不对", good_sys,
             {"build_proof": stale, "build_proof_src": "file-tag"}, "RED"),
        ]
        for why, sp, rep, want in cases:
            got = judge(sp, repo, report=rep)
            ok = got["verdict"] == want
            if not ok:
                bad += 1
            print("  [%s] %-38s want=%-5s got=%-5s %s"
                  % ("OK " if ok else "BAD", why, want, got["verdict"],
                     "；".join(got["reasons"])[:100]))
        got = judge(good_sys, repo, build_id=exp["build_id"] + 1)
        ok = got["verdict"] == "RED"
        if not ok:
            bad += 1
        print("  [%s] %-38s want=RED   got=%-5s %s"
              % ("OK " if ok else "BAD", "build_id 改一号（同源码）", got["verdict"],
                 "；".join(got["reasons"])[:100]))
    print("SELFTEST %s (%d 项不如预期)" % ("OK" if bad == 0 else "FAIL", bad))
    print("  expected = %s（覆盖 %d 个源文件）" % (exp["build_proof"], exp["files"]))
    return 0 if bad == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--sys", default="", help="被检的 .sys 路径")
    ap.add_argument("--repo", default="", help="源码仓库/工作树（默认按本文件位置）")
    ap.add_argument("--expect-build-id", default="", help="本轮 build_id（不给就按 git 重算）")
    ap.add_argument("--report", default="", help="探针上报 JSON（含 build_proof / build_proof_src）")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.sys:
        ap.print_help()
        return 2
    repo = Path(a.repo) if a.repo else Path(__file__).resolve().parents[1]
    rep = None
    if a.report:
        rep = json.loads(Path(a.report).read_text(encoding="utf-8-sig"))
        for key in ("installed_drv",):
            if isinstance(rep.get("pos"), dict) and isinstance(rep["pos"].get(key), dict):
                rep = rep["pos"][key]
        if isinstance(rep.get("reports"), list) and rep["reports"]:
            rep = rep["reports"][0]
    got = judge(Path(a.sys), repo, a.expect_build_id or None, rep)
    print("verdict = %s" % got["verdict"])
    if got["expected"]:
        print("  expected   = %s（build_id=%d，源文件 %d 个）"
              % (got["expected"]["build_proof"], got["expected"]["build_id"],
                 got["expected"]["files"]))
    print("  in_sys     = %s" % (got["in_sys"] or "（没搜到）"))
    for r in got["reasons"]:
        print("  · " + r)
    return 0 if got["verdict"] == "GREEN" else 1


if __name__ == "__main__":
    sys.exit(main())
