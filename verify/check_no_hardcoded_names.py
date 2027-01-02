#!/usr/bin/env python3
# -*- coding: utf-8 -*-
'''门禁：代码/配置不得硬编码镜像名；.inf 例外——改为与 stfs_names.h 一致性比对。'''
import os, pathlib, re, sys
ROOT = pathlib.Path(__file__).resolve().parent.parent
HDR = pathlib.Path(os.environ.get('STFS_NAMES_HDR', str(ROOT/'windows-driver'/'stfs_names.h')))
ALLOW = {pathlib.Path('windows-driver/stfs_names.h'), pathlib.Path('verify/stfs_constants.py'), pathlib.Path('verify/check_no_hardcoded_names.py'), pathlib.Path('verify/selftest_no_hardcoded_names.py')}
#: **一致性比对**（不是豁免）：这些文件**允许出现镜像名**，但必须与 `stfs_names.h` 的常量**逐字相同**。
#:
#: 为什么不能一律禁止：它们是**客机侧 payload 脚本**（被推入 VM 里跑），运行时没有仓库树、
#: 也没有 Python 去读 `stfs_constants.py`；硬要"读单一源"就得把仓库带进客机。
#: 而真正的风险从来不是"字面量存在"，是**它和常量漂成两个名字** —— 所以这里跟 `.inf` 用同一条治法：
#: 不禁止字面量，**比对一致性**。改名而忘了同步 ⇒ 立刻红（这就是牙）。
EQUALITY_FILES = {pathlib.Path('verify/driver_write_e2e_agent.ps1')}
#: 一致性文件里允许的"前缀形态"：`stfs-fsd-` + 唯一后缀（唯一名由运行时拼，不钉全名）
_PREFIX_FORM = re.compile(r'^stfs-fsd[-.]$')
CODE_EXT = ('.py','.c','.h','.ps1','.sh','.json','.cmd','.bat')
PAT = re.compile(r'stfs-fsd[-.]')
def main():
    t = HDR.read_text(encoding='utf-8', errors='replace')
    m = re.search(r'^#define\s+STFS_IMAGE_NAME\s+"([^"]+)"', t, re.M)
    if not m: print('NO-HARDCODED-NAMES: FAIL (header unreadable)'); return 1
    want = m.group(1); bad = []
    for p in ROOT.rglob('*'):
        if not p.is_file(): continue
        rel = p.relative_to(ROOT); s = str(rel).replace('\\','/')
        if rel in ALLOW: continue
        if s.startswith('.tools/') or '/build/' in s or s.startswith('build/') or '.git/' in s: continue
        # **handoff/ 是交接与证据产物，不是源码**：它的 .json 里出现镜像名是"记录事实"，
        # 不是"代码硬编码"（2026-11-12 实测：本判据曾因扫 evidence/*.json 而假红）。
        # 语料里混进不该算证据的东西 —— 与 ruling_gates/orphan_criteria 同一个形状。
        if s.startswith('handoff-'): continue
        ext = p.suffix.lower()
        if ext not in CODE_EXT and ext != '.inf': continue
        try: tx = p.read_text(encoding='utf-8', errors='ignore')
        except Exception: continue
        if rel in EQUALITY_FILES and ext != '.inf':
            # 一致性比对：每个完整镜像名都必须等于常量；`stfs-fsd-` 这种前缀形态（运行时拼唯一名）放行。
            for tok in set(re.findall(r'stfs-fsd[-.][A-Za-z0-9_.-]*', tx)):
                if tok == want or _PREFIX_FORM.match(tok):
                    continue
                bad.append('%s: 名字 %r != 常量 %r（一致性文件必须与 stfs_names.h 同步）' % (s, tok, want))
            continue
        if ext == '.inf':
            for nm in set(re.findall(r'([A-Za-z0-9_.-]*stfs-fsd[-.](?:[A-Za-z0-9_-]*\.)?sys)', tx)):
                if nm != want: bad.append('%s: inf 名字 %r != 常量 %r' % (s, nm, want))
            continue
        for i, line in enumerate(tx.splitlines(), 1):
            st = line.strip()
            if st.startswith('#') or st.startswith('//') or st.startswith('*'): continue
            if PAT.search(line): bad.append('%s:%d %s' % (s, i, line.strip()[:100]))
    if bad:
        print('HITS=%d' % len(bad))
        print('NO-HARDCODED-NAMES: FAIL (%d)' % len(bad))
        for b in bad[:40]: print('  ' + b)
        return 1
    print('HITS=0')
    print('NO-HARDCODED-NAMES: PASS (inf 一致性: %s)' % want); return 0
if __name__ == '__main__': sys.exit(main())
