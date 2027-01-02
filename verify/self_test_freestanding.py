#!/usr/bin/env python3
"""self_test_freestanding.py —— 证明"UEFI 源不得含系统头"这条检查**有牙**。

为什么单独写：一个从不报警的检查等于没有检查。CI #54 红过一次（`#include <string.h>` 在
Linux runner 上 `'string.h' file not found`，而**本地 Windows 能过**），所以这条判据必须
被证明"真能抓到违规"。做法：给检查函数喂**合成的坏样本**（必须红）与**好样本**（必须过）。

用法：python F:\\Workspace\\stoa-impl\\verify\\self_test_freestanding.py
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import stfs_pkg  # noqa: E402

BAD = """#include "journal.h"

#include <string.h>

static void f(void) { memset(p, 0, 1); }
"""
BAD2 = """  #  include   <stdio.h>
"""
BAD3 = """#include <stdlib.h>
"""
GOOD = """#include "journal.h"

static void ja_zero(void *ptr, size_t n)
{
    uint8_t *p = (uint8_t *)ptr;
    size_t i;

    for (i = 0u; i < n; i++) {
        p[i] = 0u;
    }
}
"""
GOOD2 = """/* 注意：不要在这里写 #include <string.h> —— 注释里提到不算系统头 */
"""
GOOD3 = """#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
"""
GOOD4 = """#if defined(_MSC_VER)
#  include <intrin.h>   /* 只在 MSVC 分支里；UEFI 目标编译不到这一支 */
#endif

#include "safepath.h"
"""
BAD4 = """#if defined(_MSC_VER)
#  include <intrin.h>
#endif
#include <string.h>
"""


def main() -> int:
    cases = [
        ("坏样本：#include <string.h> 必须被抓到", len(stfs_pkg.find_system_includes(BAD)) == 1),
        ("坏样本：缩进/多空格的 #  include  <stdio.h> 也要抓到",
         len(stfs_pkg.find_system_includes(BAD2)) == 1),
        ("坏样本：#include <stdlib.h> 要抓到", len(stfs_pkg.find_system_includes(BAD3)) == 1),
        ("好样本：只有本地头 + 显式循环 → 不报", stfs_pkg.find_system_includes(GOOD) == []),
        ("好样本：注释里提到 <string.h> → 不误报（判据只看行首 #include）",
         stfs_pkg.find_system_includes(GOOD2) == []),
        ("好样本：<stddef.h>/<stdint.h>/<stdbool.h> 是 freestanding 合法头 → 不报"
         "（判据过严会误伤包 20，本判据第一版就犯过这个错）",
         stfs_pkg.find_system_includes(GOOD3) == []),
        ("好样本：条件编译里的 <intrin.h>（MSVC-only）不算 → 不误伤包 20 的 crc32c",
         stfs_pkg.find_system_includes(GOOD4) == []),
        ("坏样本：#endif 之后深度归零 ⇒ 宿主头必须被抓（条件编译里的 <intrin.h> 仍不算）",
         len(stfs_pkg.find_system_includes(BAD4)) == 1),
    ]
    bad = 0
    print("==== freestanding 检查自检（这条判据有没有牙） ====")
    for name, ok in cases:
        print(f"  {'OK  ' if ok else 'FAIL'} {name}")
        bad += 0 if ok else 1
    print(f"\n{len(cases)} 例：通过 {len(cases) - bad}，失败 {bad}")
    if bad:
        print("==> 判据没有牙：先修判据，再用它判别人。")
        return 1
    print("==> 判据有牙（能抓到合成违规，也不误报好样本）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
