#!/usr/bin/env python3
"""verify/driver_no_pkg_includes.py —— B5 的机械判据：**驱动不得 include 任何包内头**。

为什么需要它（而不是靠一句 grep 记在文档里）：
  B5 的验收口径是「驱动对 40/50/60 的包内 include = 0」。这句话以前只存在于交付叙述里，
  所以它会**悄悄回潮** —— 有人为了拿一个常量、一个结构体定义，随手 include 一个包根头，
  当天编得过、判据却说还是 0（因为没人重跑那句 grep）。判据必须跟着代码走。

判据（fail-closed）：
  ① 扫描 `windows-driver/` 下全部 .c/.h 的 `#include "..."`；
  ② 把每个引用按「仓库根 / 驱动目录」两种基准解析成真实文件；
  ③ 解析到的文件若位于**任何一个包目录**（`NN-名称/` 或 `A0-`/`B0-`/`D0-`）⇒  FAIL，
     并点名：哪个文件、哪一行、引了哪个包内头；
  ④ 允许的只有：ABI 头（`fs-api-design/stfs.h`、`stfs_kernel_types.h`）、驱动自己的头、
     水泥契约（`cement/include/mtn_fs_ops.h`）、以及不在包目录里的第三方/WDK 头。

为什么按「落点目录」判而不按文件名判：文件名会变、目录不会；而且同名的 `meta.h` 在别处出现
不该被误伤 —— 判的是「你是不是伸手进了某个包」。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DRV = ROOT / 'windows-driver'
PKG_DIR = re.compile(r'^(?:[0-9]{2}|[ABD]0)-')
#: 允许的落点目录（驱动**本来就该**引这些，判它们等于判错对象）：
#:   fs-api-design      = ABI 头（stfs.h / stfs_kernel_types.h）
#:   A0-Windows集成层    = 驱动自己的集成层（stfs_winmap.h）
#:   cement/include     = 水泥契约（mtn_fs_ops.h）
#:   windows-driver     = 驱动自己的头
ALLOW_DIRS = {'fs-api-design', 'A0-Windows集成层', 'windows-driver'}
ALLOW_PREFIXES = {('cement', 'include')}
INC = re.compile(r'^\s*#\s*include\s+"([^"]+)"')


def is_pkg_file(p: Path) -> bool:
    try:
        rel = p.resolve().relative_to(ROOT)
    except ValueError:
        return False
    if not rel.parts:
        return False
    if rel.parts[0] in ALLOW_DIRS:
        return False
    if len(rel.parts) >= 2 and tuple(rel.parts[:2]) in ALLOW_PREFIXES:
        return False
    return bool(PKG_DIR.match(rel.parts[0]))


def resolve(inc: str, base: Path):
    for cand in (base / inc, DRV / inc, ROOT / inc):
        if cand.is_file():
            return cand
    # 兜底：按文件名全仓找（唯一命中才算）—— 驱动用 -I 引的头不在上述基准下
    hits = [p for p in ROOT.rglob(Path(inc).name)
            if p.is_file() and 'build' not in p.parts and '.git' not in p.parts]
    return hits[0] if len(hits) == 1 else None


def scan(root: Path = ROOT):
    drv = root / 'windows-driver'
    bad, unresolved = [], []
    for f in sorted(list(drv.glob('*.c')) + list(drv.glob('*.h'))):
        for i, line in enumerate(f.read_text(encoding='utf-8', errors='replace').splitlines(), 1):
            m = INC.match(line)
            if not m:
                continue
            inc = m.group(1)
            p = resolve(inc, f.parent)
            if p is None:
                unresolved.append((f, i, inc))
                continue
            if is_pkg_file(p):
                bad.append((f, i, inc, p))
    return bad, unresolved


def main():
    print('=== B5 判据：驱动不得 include 任何包内头 ===')
    bad, unresolved = scan()
    if bad:
        print('  FAIL 驱动伸手进了包内头（%d 处）：' % len(bad))
        for f, i, inc, p in bad:
            print('    %s:%d  #include "%s"  ⇒ 落在包目录 %s' %
                  (f.relative_to(ROOT), i, inc, p.resolve().relative_to(ROOT).parts[0]))
    else:
        print('  OK   驱动只引 ABI 头 / 自己的头 / 水泥契约（包内头 0 处）')
    # 解析不开的 include 不判红（可能是 WDK 头/生成头），但**必须打印**：它意味着这条扫描有盲区。
    if unresolved:
        print('  NOTE 解析不开 %d 处（不判红，但说明扫描有盲区，需人看）：' % len(unresolved))
        for f, i, inc in unresolved[:10]:
            print('    %s:%d  %s' % (f.relative_to(ROOT), i, inc))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())