#!/usr/bin/env python3
"""静态判据：挂载失败路径不得触碰任何 40 遍历（2026-12-16）。

为什么需要：`StfsWinOpenVolumeBody` 曾在 `volume_open` 失败后仍调用 `ktbl.path_resolve(d->vol, …)`
（d->vol 此时无效），等于「失败后还去摸表」；b970 起把该调用整块移到成功分支（`d->opened = TRUE` 之后）。

用法：python check_mount_failure_order.py [stfs_win.c 路径]
退出码 0 = 通过；1 = 违反（失败路径里出现 40 遍历）。
"""
import re
import sys
from pathlib import Path

DEFAULT = Path(__file__).resolve().parents[1] / "stfs_win.c"


def check(text: str) -> list[str]:
    start = text.find("static NTSTATUS StfsWinOpenVolumeBody")
    if start < 0:
        return ["找不到 StfsWinOpenVolumeBody"]
    end = text.find("/* ============================ 5. 对象层", start)
    body = text[start:end if end > 0 else len(text)]
    open_idx = body.find("d->opened = TRUE;")
    if open_idx < 0:
        return ["StfsWinOpenVolumeBody 里找不到 d->opened = TRUE;"]
    bad = []
    for m in re.finditer(r"ktbl\.path_resolve\(", body):
        if m.start() < open_idx:
            bad.append("失败路径里出现 ktbl.path_resolve（位于 d->opened = TRUE 之前）")
    # 失败分支：MetaOpenRc 之后到 d->opened = TRUE 之间不得有 volume_state / path_resolve
    meta = body.find("StfsWinDiag(L\"MetaOpenRc\"")
    if meta >= 0:
        fail = body[meta:open_idx]
        if "ktbl.volume_state(" in fail or "ktbl.path_resolve(" in fail:
            bad.append("失败分支（MetaOpenRc..opened）里出现 40 遍历（volume_state/path_resolve）")
    return bad


def main() -> int:
    p = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT
    problems = check(p.read_text(encoding="utf-8", errors="replace"))
    if problems:
        for x in problems:
            print("FAIL " + x)
        return 1
    print("OK 挂载失败路径不触碰 40 遍历（path_resolve 只在 d->opened=TRUE 之后）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
