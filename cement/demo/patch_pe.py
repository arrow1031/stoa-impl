#!/usr/bin/env python3
"""给手工链接的 .sys 补 PE 头（复用 drvbuild 的判据，不复制实现）。"""
import sys, importlib.util
from pathlib import Path
REPO = Path(__file__).resolve().parent.parent.parent
spec = importlib.util.spec_from_file_location("db", REPO / "windows-driver" / "drvbuild.py")
db = importlib.util.module_from_spec(spec); spec.loader.exec_module(db)
p = Path(sys.argv[1])
if not db.patch_pe(p) or not db.verify_pe(p):
    raise SystemExit("PE patch/verify failed")
