#!/usr/bin/env python3
"""Execute mechanically extracted production Read/Write with Windows-offset mocks.
Not a VM or core filesystem substitute. --self-test must kill every mutation.
"""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile
from selftest_driver_io import find_zig, slice_function
# 临时目录统一走 verify/_tmpdir.py（0700 在受限令牌下不可用；见 verify/check_selftest_tmp.py）
# **自举**（统一写法，2026-11-13 Lead 派单）：`import _tmpdir` 只在"脚本目录恰好在 sys.path[0]"
# 时成立；被 `runpy`/别的包装器从别处调用就会 `ModuleNotFoundError`（drv-win 已经被咬过一次）。
# 这类"只在某种跑法下才炸"的缺陷靠人记不住 ⇒ 由 `check_selftest_tmp.py` 扫全仓强制。
import sys as _sys
import pathlib as _pl
_sys.path.insert(0, str(_pl.Path(__file__).resolve().parent))
import _tmpdir

ROOT = Path(__file__).resolve().parent.parent

# ★#25 同族（2026-12-09）：StfsWinRead/StfsWinWrite 自 #14 起用「诊断批写窗口」
#   （STFS_WIN_DIAG_BATCH + StfsWinDiagBatchInit/Value/End，stfs_win.c:18519 起）。
#   本回归测的是**读写偏移与文件指针**语义，诊断批写要的是注册表面，这个 mock 没有。
#   不把真实实现拉进来（它要 ZwCreateKey/ZwSetValueKey 一整套），也不假装它不存在 ——
#   用零代价替换把这些调用钉成 no-op，并写清"这里不测诊断键"：判据仍然只看偏移。
# ★2026-12-14（gate-sweep）：切片引用的**产品文件级计数器**原样从源码取，不在 mock 里
#   重写一份。d63faa0 / fabc15b 之后 WRITE 路径新增了 g_wr_irp_n / g_wr_total_bytes /
#   g_coal_last_* 四个 static —— mock 里没有、清单里也没有 ⇒ 切片编译不过（假红：
#   夹具没跟上产品）。纪律同 io 门：宏/变量照抄源码那一行，取不到就硬红。
GLOBALS = [
    re.compile(r"(?m)^static volatile LONG64 g_wr_total_bytes\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG\s+g_wr_irp_n\s*=\s*0;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_wr_b\[6\];[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_wr_n;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_coal_cand_n;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG64 g_coal_cand_b;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG64 g_coal_last_end;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG64 g_coal_last_fh;[^\n]*$"),
    re.compile(r"(?m)^static volatile LONG g_coal_emit;[^\n]*$"),
]


def product_globals(source: str) -> list[str]:
    out: list[str] = []
    missing: list[str] = []
    for rgx in GLOBALS:
        m = rgx.search(source)
        if m is None:
            missing.append(rgx.pattern)
        else:
            out.append(m.group(0))
    if missing:
        raise RuntimeError("切片所需的文件级计数器在源码里找不到（判据不许静默缩水）：%s"
                           % ", ".join(missing))
    return out


_DIAG_BATCH_SHIM = """
/* #25：诊断批写窗口在本次回归里是 no-op（本 mock 没有注册表面；断言只看读写偏移）。 */
typedef int STFS_WIN_DIAG_BATCH;
#define StfsWinDiagBatchInit(p)         ((void)(p))
#define StfsWinDiagBatchValue(p, n, v)  ((void)(p), (void)(n), (void)(v))
#define StfsWinDiagBatchEnd(p)          ((void)(p))
/* task-87: the production lib_lock entry now goes through StfsWinLibCallEnter; the mock has no qio. */
#define StfsWinLibCallEnter(d, w)       ((void)ExAcquireResourceExclusiveLite(&(d)->lib_lock, (w)))
"""

def run(source, tmp, name, zig):
    parts = [(ROOT / 'verify/mock_win_driver_rw_position.h').read_text(encoding='utf-8')]
    parts += [_DIAG_BATCH_SHIM]
    parts += product_globals(source)
    for fn in ('StfsWinSetIoPosition', 'StfsWinRead', 'StfsWinWriteCore', 'StfsWinWrite'):
        part = slice_function(source, fn)
        if part is None:
            raise RuntimeError('missing production function ' + fn)
        parts += ['\n#line %d "production-stfs_win.c"\n' % part.line, part.text]
    parts += [(ROOT / 'verify/test_driver_rw_position.inc.c').read_text(encoding='utf-8')]
    src, exe = tmp / (name + '.c'), tmp / (name + '.exe')
    src.write_text('\n'.join(parts), encoding='utf-8')
    # -I verify：mock 头现在是 #include "mock_win_types.h"（共用类型层），而 mock 的**内容**
    # 是拼进生成 TU 的（不是 #include 进来的）⇒ 引号查找基准是 TU 所在目录，必须显式给 -I。
    c = subprocess.run([str(zig), 'cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                        '-I', str(ROOT), '-I', str(ROOT / 'verify'), str(src), '-o', str(exe)],
                       capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError('compile failure: ' + c.stderr)
    p = subprocess.run([str(exe)], capture_output=True, text=True)
    print(name + ': ' + p.stdout.strip())
    return p.returncode

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--self-test', action='store_true')
    ns = ap.parse_args()
    zig = find_zig()
    if not zig:
        raise RuntimeError('Zig required')
    source = (ROOT / 'windows-driver/stfs_win.c').read_text(encoding='utf-8-sig')
    with _tmpdir.tmpdir(prefix='stfs_rw_position_') as d:
        tmp = Path(d)
        if run(source, tmp, 'real', zig):
            return 1
        if ns.self_test:
            mutations = (
                ('lost_pointer', 'fo->CurrentByteOffset.QuadPart = (LONGLONG)next;', '(void)next;'),
                ('read_ignores_irp', 'ro.offset        = off;', 'ro.offset        = f->position;'),
                ('append_stale_size', 'off = at.size_bytes;', 'off = f->size;'),
                ('async_moves_pointer', '(fo->Flags & FO_SYNCHRONOUS_IO) != 0u', '1'),
                ('paging_moves_pointer', '(flags & IRP_PAGING_IO) == 0u', '(flags & 0u) == 0u'),
                # ★件218：WRITE 的 -1 哨兵已并入 StfsWinResolveOffset（READ/WRITE 一处实现），
                #   但“追加写”的 EOF 解析仍在 lib_lock 内按原始 ByteOffset 判定 ——
                #   锚点取那一处（改它才是真的把“追加”变成按 0 偏移写）。
                ('unsigned_append', 'if (sp->Parameters.Write.ByteOffset.QuadPart == -1ll) {',
                 'if (sp->Parameters.Write.ByteOffset.QuadPart == 0xFFFFFFFFll) {'),
            )
            for name, old, new in mutations:
                if source.count(old) != 1:
                    raise RuntimeError('mutation anchor changed: ' + name)
                if run(source.replace(old, new, 1), tmp, name, zig) == 0:
                    raise RuntimeError('surviving mutation: ' + name)
            print('RW_POSITION mutations=6 caught=6')
    return 0

if __name__ == '__main__':
    raise SystemExit(main())
