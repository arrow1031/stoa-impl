#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""O1-OPCODE-GROUPS —— 57 个 WIRED 行的**推进分组**机械复核（task-61）。

唯一执行点：05-API装配层/build.py（与 opcode_reconcile.py 并列）。

为什么需要它（人类 2026-12-14 的「动作式派发」原则 + 本轮的“先编组、零行为变化”）：
  “这一行归 O2 还是 O3”如果靠人一行行挑，就是 54 个小决策 —— 必然漂，而且下次谁也不知道
  当时为什么这么归。所以规则必须**从代码机械导出**，本脚本就是那条规则的可执行形式：
    O2          = 驱动侧（windows-driver/stfs_win.c）今天**经函数表**已在调同一个内部函数
                  （某个被驱动调用的 g_api 成员的值 == 本行落点）⇒ O2 对拍即可证“两入口同一实现”；
    O3_DIRECT   = 落点签名能由 stfs_ea_op_request_t 的 in/out 承载：指针参数 <= 2、无回调、
                  无二级指针、返回 stfs_status_t ⇒ 编组时不用扩 §6 信封；
    O3_ENVELOPE = 反例（>=3 个指针 / 回调 / 二级指针 / 返回码要翻译）；
    NONE        = 非 WIRED 行（桩/哨兵），不参与推进。

判据（每条都能红；--selftest 用变异证明不是恒绿）：
  ① 覆盖：74 行；WIRED 必非 NONE，STUB/SENTINEL 必为 NONE；
  ② 分组：每一行 == 由规则算出的分组；
  ③ 算术：15 / 36 / 8（59 = 54 + task-63 的 window 三行 + 2026-12-14 的字节范围锁两行；
     三串数字在断言里，改一个就红）。

不做什么：不判“实现对不对”（那是各包套件的事），也不改派发行为 —— 本字段派发体**不读**，
编组前后 74 行返回码逐字不变（test_opcode.c 的探针逐行钉住）。
"""
import argparse
import re
import sys
from pathlib import Path

# b254p review：StfsWinEaCall 识别是启发式（驱动源码字符串扫描），不是编译器级证明；
# 它只用于 O2 分组推进与守卫，真实等价性靠 A/B/e2e。
PKG = Path(__file__).resolve().parent.parent
ROOT = PKG.parent
ASM_C = PKG / "assembly.c"
WIN_C = ROOT / "windows-driver" / "stfs_win.c"
API_H = ROOT / "fs-api-design" / "stfs.h"

#: 判据③的算术：三组的行数（WIRED 61 行 = 15 + 38 + 8；含 task-63 的 window 三行、
#: 2026-12-14 的 `STFS_OP_FILE_LOCK/UNLOCK` 两行、2026-12-15 的 `STFS_OP_QUOTA_GET/SET` 两行，
#: 后四行都是 O3_DIRECT）。
#: 2026-12-15（task-51/I5）：驱动 FSCTL 调 `d->api->snapshot_clone` ⇒ SNAPSHOT_CLONE 由 O3_DIRECT 升 O2
#: （16+1 / 37-1 / 8）。
#: 2026-12-16（task-158）：FILE_LOCK/UNLOCK 接上 IRP_MJ_LOCK_CONTROL ⇒ 机械规则算出 O2（驱动经函数表调同一内部函数）
#: ⇒ O2 17→19、O3_DIRECT 36→34（总数仍是 61 行，只在两组之间挪两行）。
#: 2026-12-16（SELFHEAL 2 / task-212）：驱动深校验经 d->api->fs_check 调 40 的 stfs_meta_fs_check
#: ⇒ FS_CHECK 由 O3_DIRECT 升 O2（O2 19→20、O3_DIRECT 34→33；总数仍是 61 行）。
EXPECTED_COUNTS = {"O2": 20, "O3_DIRECT": 33, "O3_ENVELOPE": 8}


def parse_rows(code):
    """→ [{macro, opc, owner, target, group}]（只取 g_op_entries 的初始化器）。"""
    m = re.search(r"static const stfs_ea_op_entry_t g_op_entries\[\] = \{(.*?)\n\};", code, re.S)
    if not m:
        return None
    rows = []
    pat = re.compile(r"^\s*EA_OP_(SENTINEL|STUB|WIRED_VIA|WIRED)\(([^;]*?)\),?\s*$", re.M)
    for mm in pat.finditer(m.group(1)):
        macro = mm.group(1)
        args = [a.strip() for a in mm.group(2).split(",")]
        row = {"macro": macro, "opc": args[0], "owner": args[1].strip('"')}
        if macro == "WIRED":
            row.update(target=args[2], group=args[3])
        elif macro == "WIRED_VIA":
            row.update(target=args[2], via=args[3], group=args[4])
        else:
            row.update(target=args[2], group="STFS_EA_OP_GROUP_NONE")
        rows.append(row)
    return rows


def parse_api_members(code):
    """g_api 的「成员名 → 值」表。"""
    m = re.search(r"static const stfs_api_v1_t g_api = \{(.*?)\n\};", code, re.S)
    if not m:
        return {}
    return dict(re.findall(r"\.(\w+)\s*=\s*(\w+)\s*,", m.group(1)))


def driver_members(win_code):
    """驱动实际调用的表成员名（->member( 形态；与 05 的 g_api 取交集后才算）。"""
    return set(re.findall(r"->(\w+)\s*\(", win_code))


def collect_prototypes(asm_code, root):
    """函数名 → (返回类型, 参数串, 出处)。覆盖 assembly.c 的 static 适配器与各包公开头。"""
    proto = {}

    def add(name, ret, params, where):
        if name not in proto:
            proto[name] = (ret.strip(), " ".join(params.split()), where)

    for m in re.finditer(r"^static\s+([\w \t\*]+?)\s+(\w+)\s*\(([^;{]*?)\)\s*(?:\{|;)", asm_code, re.M | re.S):
        add(m.group(2), m.group(1), m.group(3), "assembly.c")
    for pkg in ["05-API装配层", "40-元数据引擎", "50-日志体系与恢复", "70-文件块与分配",
                "30-存储抽象层", "20-兼容层与安全路径", "80-翻译层与热缓存",
                "D0-卷与分区管理", "fs-api-design"]:
        for h in sorted((root / pkg).glob("*.h")):
            text = h.read_text(encoding="utf-8", errors="replace")
            for m in re.finditer(r"^[A-Za-z_][\w \t\*]*?\b(\w+)\s*\(([^;{}]*?)\)\s*;", text, re.M | re.S):
                add(m.group(1), "", m.group(2), str(h.relative_to(root)))
    return proto


def safepath_members(api_text):
    """stfs_safepath_v1_t 的成员签名（7 个 WIRED_VIA 行的真实目标）。"""
    i = api_text.find("typedef struct stfs_safepath_v1 {")
    j = api_text.find("} STFS_ALIGN8 stfs_safepath_v1_t;", i)
    body = api_text[i:j]
    out = {}
    for m in re.finditer(r"(\w+)\s+\(\*(\w+)\)\s*\(([^;{}]*?)\)\s*;", body, re.S):
        out[m.group(2)] = (m.group(1), " ".join(m.group(3).split()))
    return out


def via_member(target):
    """O0 表 C 的落点名 → stfs_safepath_v1_t 的成员名。"""
    for pre in ("stfs_sp_op_", "stfs_sp_"):
        if target.startswith(pre):
            return target[len(pre):]
    return target


def shape(ret, params):
    ps = [] if params.strip() in ("", "void") else [x.strip() for x in re.split(r",(?![^()]*\))", params)]
    return len(ps), sum(p.count("*") for p in ps), any("(*" in p for p in ps), any(p.count("*") >= 2 for p in ps)


def derive_group(row, driver_funcs, sp_members, proto):
    """机械推导一行的分组（O2 / O3_DIRECT / O3_ENVELOPE）。"""
    if row["macro"] == "WIRED_VIA":
        tgt = via_member(row["target"])
        if tgt not in sp_members:
            return ("O3_ENVELOPE", "子表成员 %r 找不到签名 ⇒ 按信封处理（保守方向：不低估工作量）" % tgt)
        ret, params = sp_members[tgt]
        where = "stfs_safepath_v1_t.%s" % tgt
    else:
        tgt = row["target"]
        if tgt in driver_funcs:
            return ("O2", "驱动经函数表已在调 %s（同一内部函数）" % tgt)
        if tgt not in proto:
            return ("O3_ENVELOPE", "落点 %r 找不到原型 ⇒ 按信封处理（保守方向：不低估工作量）" % tgt)
        ret, params, where = proto[tgt]
    n, nptr, hasfn, dbl = shape(ret, params)
    if hasfn or dbl:
        return ("O3_ENVELOPE", "回调/二级指针：%s | %s(%s)" % (where, tgt, params))
    if ret and ret != "stfs_status_t":
        return ("O3_ENVELOPE", "返回类型要翻译（%s）：%s | %s(%s)" % (ret, where, tgt, params))
    if nptr >= 3:
        return ("O3_ENVELOPE", "指针参数 %d 个：%s | %s(%s)" % (nptr, where, tgt, params))
    return ("O3_DIRECT", "in/out 可承载（%d 参数 / %d 指针）：%s | %s(%s)" % (n, nptr, where, tgt, params))


def judge(rows, driver_funcs, sp_members, proto, verbose=False):
    """→ [(opc, msg)]；空 = 绿。**只吃已解析/可替换的数据** ⇒ selftest 能在内存里造变异。"""
    bad = []
    if rows is None:
        return [(None, "assembly.c 里找不到 g_op_entries（表被改名/搬走了）")]
    if len(rows) != 74:
        bad.append((None, "派发表不是 74 行（实测 %d）" % len(rows)))
    counts = {"O2": 0, "O3_DIRECT": 0, "O3_ENVELOPE": 0}
    for row in rows:
        opc = row["opc"]
        wired = row["macro"] in ("WIRED", "WIRED_VIA")
        if not wired:
            if row["group"] != "STFS_EA_OP_GROUP_NONE":
                bad.append((opc, "非 WIRED 行（%s）带了推进分组 %s（它们不参与 O2/O3）"
                            % (row["macro"], row["group"])))
            continue
        if row["group"] == "STFS_EA_OP_GROUP_NONE":
            bad.append((opc, "WIRED 行没有推进分组（分组缺失 = 分类在骗人）"))
            continue
        want, why = derive_group(row, driver_funcs, sp_members, proto)
        got = row["group"].replace("STFS_EA_OP_GROUP_", "")
        if got != want:
            bad.append((opc, "分组不符合机械规则：表里写 %s，规则算出 %s（%s）" % (got, want, why)))
        else:
            counts[want] += 1
            if verbose:
                print("  %-12s %-30s %s" % (got, opc, why))
    for name, want in EXPECTED_COUNTS.items():
        if counts[name] != want:
            bad.append((None, "%s 组行数 %d != 判据 %d（改分组必须同时改本脚本与用例）"
                        % (name, counts[name], want)))
    return bad


def load():
    asm_code = ASM_C.read_text(encoding="utf-8")
    win_code = WIN_C.read_text(encoding="utf-8")
    api_text = API_H.read_text(encoding="utf-8")
    rows = parse_rows(asm_code)
    members = parse_api_members(asm_code)
    called = driver_members(win_code)
    driver_funcs = {members[m] for m in (called & set(members))}
    # D1-O2：驱动经 StfsWinEaCall 按 opcode 调 74 行表，等价于“驱动已调同一内部函数”。
    ea_ops = set(re.findall(r"StfsWinEaCall(?:Ex)?\(\s*\(uint32_t\)\s*(STFS_OP_\w+)", win_code))
    for r in (rows or []):
        if r.get("opc") in ea_ops and r.get("target"):
            driver_funcs.add(r["target"])
    proto = collect_prototypes(asm_code, ROOT)
    sp_members = safepath_members(api_text)
    return rows, driver_funcs, sp_members, proto


def selftest(rows, driver_funcs, sp_members, proto):
    """5 条变异：每条都必须红（判据不是恒绿的摆设）。"""
    import copy
    ok = True

    def expect(name, r, df, want_red=True):
        nonlocal ok
        bad = judge(r, df, sp_members, proto)
        red = len(bad) > 0
        good = (red == want_red)
        ok = ok and good
        print("  %s 自检：%s ⇒ %s（%d 条）" % ("OK  " if good else "FAIL", name, "红" if red else "绿", len(bad)))

    expect("干净表", copy.deepcopy(rows), driver_funcs, want_red=False)

    m = copy.deepcopy(rows)
    for r in m:
        if r["macro"] == "WIRED" and r["group"] == "STFS_EA_OP_GROUP_O3_DIRECT":
            r["group"] = "STFS_EA_OP_GROUP_O2"   # 把一条 direct 说成 O2
            break
    expect("把一条 O3_DIRECT 说成 O2", m, driver_funcs)

    m = copy.deepcopy(rows)
    for r in m:
        if r["macro"] == "WIRED":
            r["group"] = "STFS_EA_OP_GROUP_NONE"  # 丢掉一条 WIRED 的分组
            break
    expect("WIRED 行丢分组", m, driver_funcs)

    m = copy.deepcopy(rows)
    for r in m:
        if r["macro"] == "STUB":
            r["group"] = "STFS_EA_OP_GROUP_O2"    # 桩行冒充参与推进
            break
    expect("STUB 行冒充分组", m, driver_funcs)

    expect("把驱动调用点全抹掉（O2 判据失效）", copy.deepcopy(rows), set())

    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description="task-61：54 个 WIRED 行的推进分组机械复核")
    ap.add_argument("--selftest", action="store_true", help="5 条变异 + 一条正例")
    ap.add_argument("--verbose", action="store_true", help="逐行打印分组与依据")
    a = ap.parse_args()

    rows, driver_funcs, sp_members, proto = load()
    if a.selftest:
        if rows is None:
            print("FAIL  assembly.c 里找不到 g_op_entries，自检无从做起")
            return 1
        return selftest(rows, driver_funcs, sp_members, proto)

    bad = judge(rows, driver_funcs, sp_members, proto, verbose=a.verbose)
    if bad:
        for opc, msg in bad:
            print("  FAIL  %s%s" % ("[%s] " % opc if opc else "", msg))
        print("FAIL  O1-OPCODE-GROUPS（%d 条；规则：O2=驱动已调同一内部函数 / O3_DIRECT=in/out 可承载 / "
              "O3_ENVELOPE=要信封扩字段）" % len(bad))
        return 1
    # 计数**从判据算出来**，不写死：写死的数字会和表一起漂（2026-12-15 实测：
    # volume_identify 从 O3_DIRECT 升 O2 后，判定已对、这句文案还写着旧的 15/38）。
    _c = {"O2": 0, "O3_DIRECT": 0, "O3_ENVELOPE": 0}
    for _r in rows:
        _v = _r["group"].replace("STFS_EA_OP_GROUP_", "")
        if _v in _c:
            _c[_v] += 1
    print("PASS  O1-OPCODE-GROUPS（%d 行 = %d O2 + %d O3_DIRECT + %d O3_ENVELOPE，逐行与规则一致）"
          % (sum(_c.values()), _c["O2"], _c["O3_DIRECT"], _c["O3_ENVELOPE"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())