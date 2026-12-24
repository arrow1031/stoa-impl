
from __future__ import annotations

import argparse
import re
import shutil
import sys
import sys as _sys
import tempfile
from pathlib import Path

import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir  # noqa: E402
import _rewrite  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / "verify" / "api-consumer-baseline.txt"
CONTRACT = ROOT / "fs-api-design" / "stfs.h"
CONSUMER_DIRS = ("windows-driver", "05-API装配层", "tools")
CATEGORIES = ("a", "b", "c")


def _strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def table_members(contract: Path = CONTRACT) -> list[str]:
    text = contract.read_text(encoding="utf-8", errors="replace")
    m = re.search(r"typedef struct stfs_api_v1\s*\{(.*?)\n\}\s*STFS_ALIGN8\s+stfs_api_v1_t\s*;",
                  text, re.S)
    if m is None:
        raise RuntimeError("missing typedef struct stfs_api_v1_t { ... } stfs_api_v1_t;")
    body = _strip_comments(m.group(1))
    names = re.findall(r"\(\s*\*\s*([a-z_][a-z0-9_]*)\s*\)", body)
    out: list[str] = []
    for n in names:
        if n not in out:
            out.append(n)
    return out


def _sources(root: Path):
    for d in CONSUMER_DIRS:
        base = root / d
        if not base.is_dir():
            continue
        for p in base.rglob("*.c"):
            parts = p.parts
            if ".git" in parts or "build" in parts:
                continue
            if "test" in parts or p.name.startswith("test_"):
                continue
            yield p


def scan(root: Path = ROOT):
    names = table_members(root / "fs-api-design" / "stfs.h")
    counts = {n: {"driver": 0, "assy": 0, "tools": 0} for n in names}
    pats = {n: re.compile(r"\bapi\s*->\s*" + re.escape(n) + r"\b") for n in names}
    for p in _sources(root):
        zone = p.relative_to(root).parts[0]
        key = {"windows-driver": "driver", "05-API装配层": "assy", "tools": "tools"}[zone]
        text = _strip_comments(p.read_text(encoding="utf-8", errors="replace"))
        for n, pat in pats.items():
            counts[n][key] += len(pat.findall(text))
    return counts, names


def load_baseline(path: Path):
    out = {}
    if not path.is_file():
        return out
    for ln, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 2)
        if len(parts) < 3:
            raise ValueError(f"{path.name}:{ln}: need '<a|b|c> <member> <reason>', got {raw!r}")
        cat, name, why = parts[0], parts[1], parts[2].strip()
        if cat not in CATEGORIES:
            raise ValueError(f"{path.name}:{ln}: category must be a/b/c, got {cat!r}")
        if name in out:
            raise ValueError(f"{path.name}:{ln}: duplicate member {name}")
        if len(why) < 12:
            raise ValueError(f"{path.name}:{ln}: reason too short (<12 chars)")
        if cat == "a" and not why.startswith("blocked:"):
            raise ValueError(f"{path.name}:{ln}: category a requires reason prefix 'blocked:'")
        out[name] = (cat, why)
    return out


def authoritative(root: Path = ROOT):
    counts, names = scan(root)
    base = load_baseline(root / "verify" / "api-consumer-baseline.txt")
    red = []
    hints = []
    known = set(names)
    for name in base:
        if name not in known:
            red.append(f"baseline has member not in contract: {name}")
    zero = [n for n in names if counts[n]["driver"] == 0]
    for n in zero:
        if n not in base:
            red.append(f"{n}: driver-consumer==0 and not registered in baseline")
    for n in names:
        if counts[n]["driver"] > 0 and n in base:
            if base[n][0] == "a":
                hints.append(f"{n}: category a now has a driver consumer -> rejudge (wiring done)")
            else:
                hints.append(f"{n}: has driver consumer -> baseline line can be removed")
    summary = [f"api members {len(names)}; driver-zero {len(zero)}; baseline {len(base)}"]
    return red, hints, summary, counts


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    red, hints, summary, counts = authoritative()
    for line in summary:
        print(line)
    for line in hints:
        print("HINT:", line)
    for line in red:
        print("RED:", line)
    if red:
        print(f"FAIL: {len(red)}")
        return 1
    print("OK: api-consumer ledger matches contract")
    return 0


def _copy_tree(dst: Path) -> Path:
    for rel in ("fs-api-design", "verify", *CONSUMER_DIRS):
        src = ROOT / rel
        if src.is_dir():
            shutil.copytree(src, dst / rel, dirs_exist_ok=True)
    return dst


def self_test() -> int:
    ok = 0
    fails = []

    def run(root: Path, expect: int, label: str):
        nonlocal ok
        red, hints, summary, _ = authoritative(root)
        got = 1 if red else 0
        if got == expect:
            ok += 1
            print(f"PASS {label}: rc={got}" + (f" ({red[0]})" if red else ""))
        else:
            fails.append(f"{label}: expected {'RED' if expect else 'GREEN'}, got {'RED' if got else 'GREEN'}; {red[:2]}")

    with _tmpdir.tmpdir() as td:
        root = _copy_tree(Path(td) / "m0")
        run(root, 0, "baseline-green")
        base = root / "verify" / "api-consumer-baseline.txt"
        lines = base.read_text(encoding="utf-8").splitlines()
        victim = None
        for i, ln in enumerate(lines):
            s = ln.strip()
            if s and not s.startswith("#") and s.split()[0] in ("b", "c"):
                victim = i
                break
        if victim is None:
            fails.append("mutation1: no b/c line to delete")
        else:
            del lines[victim]
            base.write_text("\n".join(lines) + "\n", encoding="utf-8")
            run(root, 1, "mutation1 delete baseline line")
        root2 = _copy_tree(Path(td) / "m2")
        contract = root2 / "fs-api-design" / "stfs.h"
        text = contract.read_text(encoding="utf-8")
        anchor = text.find("typedef struct stfs_api_v1 {")
        if anchor < 0:
            fails.append("mutation2: stfs_api_v1_t not found")
        else:
            end = text.find("\n}", anchor)
            text = text[:end] + "\n    stfs_status_t (*zzz_unwired_probe)(void);" + text[end:]
            _rewrite.rewrite_all(contract, lambda _t: text,
                                 expect_lines=len(text.splitlines()))
            run(root2, 1, "mutation2 inject unregistered member")
        root3 = _copy_tree(Path(td) / "m3")
        b3 = root3 / "verify" / "api-consumer-baseline.txt"
        _rewrite.rewrite_all(
            b3,
            lambda t: re.sub(r"(?m)^a (\S+) blocked:", r"a \1 just-not-wired:", t, count=1))
        try:
            authoritative(root3)
            fails.append("mutation3: category a without blocked: prefix not rejected")
        except ValueError as e:
            ok += 1
            print(f"PASS mutation3 rejected ({e})")
        root4 = _copy_tree(Path(td) / "m4")
        b4 = root4 / "verify" / "api-consumer-baseline.txt"
        t4 = b4.read_text(encoding="utf-8") + "\nb zzz_not_in_contract fake member for mutation\n"
        _rewrite.rewrite_all(b4, lambda _t: t4, expect_lines=len(t4.splitlines()))
        run(root4, 1, "mutation4 baseline extra member")
    print(f"self-test: {ok} passed / {len(fails)} failed")
    for f in fails:
        print("FAIL:", f)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
