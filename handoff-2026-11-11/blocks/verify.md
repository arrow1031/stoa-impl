# verify 块 —— 门禁有牙性与覆盖网全量核验（2026-11-11 · 第一轮）

> 责任线：verify/ 与 tools/ 的验收器具。判据：① 门禁必须有牙（--self-test 变异可检）；
> ② 覆盖网必须罩住「操作码 + 函数表 + 各包公开头函数」三层。
> 铁律：CEMENT-FLOW.md；没跑过的写「未验证」。
>
> ⚠️ **引用口径（人类 2026-11-11 定，晚于本报告写作）**：协作/交接记录一律用**符号名 + 时刻**，
> 不写裸行号（一夜漂过 +196，已复发三次）。本报告写于 21:10–23:10，正文里的 `file:line`
> **只对那个时刻成立**；引用时请改用符号名（如 `WinRawIo` 的形参个数、`ea_dir_enum` 的定义处），
> 或按本报告标注的时刻回查。后续记录以 `F:/Workspace/STFS-COORD/03-交接记录-verify.md` 为准（四段式）。

---

## 0. 环境事实（两条前提需要纠正）

### 0.1 编译器：有。zig + MSVC 都在，只是不在 PATH

| 工具 | PATH | 回退位置（实测存在） | 证据 |
| :--- | :--- | :--- | :--- |
| zig | ✗ | ✓ `F:\Workspace\.tools\ziglang\zig.exe` | `find_zig()`（`verify/stfs_pkg.py`）查 `root/"../.tools/ziglang/zig.exe"`；实跑打印 `zig  = F:\Workspace\.tools\ziglang\zig.exe` |
| MSVC cl | ✗ | ✓ `F:\DSH\vs\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\cl.exe` | `vcvars64.bat` rc=0；`cl` 打印「19.44.35229 版」 |
| QEMU | ✗ | ✓ `F:\Workspace\.tools\qemu\qemu-system-x86_64.exe`（+aarch64） | `Test-Path`=True |
| Alpine ISO | — | ✓ `F:\Workspace\vm\iso\alpine-virt-3.24.2-{x86_64,aarch64}.iso` | `Test-Path`=True（`carrier_matrix.py:77-78` 的路径） |
| gcc / clang / cc / tcc | ✗ | ✗ | `Get-Command` 全 MISSING |

⇒ 「本机无 C 编译器」不成立。C 侧门禁**可以**跑（zig 走 `find_zig`；MSVC 走 vcvars64）。

### 0.2 真正的拦路石：**本会话的 shell 对 worktree 零写权限**

| 操作 | 结果 |
| :--- | :--- |
| `python 05-API装配层/build.py` | 全部编译失败：`failed to create output directory '05-API装配层\build\zig-cache\tmp\…': AccessDenied` |
| 写 `…\nxfs-impl-wt-rename\verify\_probe.txt` | Access denied |
| 写 `F:\Workspace\_probe_ws.txt`（workspace 根） | 成功 |
| `tempfile.mkdtemp()`（mode 0700）后建文件 | Access denied（`os.mkdir(p,0o700)` 写出受限 DACL，受限令牌连读都读不到） |

⇒ 取证方式：**同内容可写副本** `F:\Workspace\_vprobe\repo`（robocopy 排除
`build/ .git zig-cache zig-tmp __pycache__ .link-smoke .coexist`；625 文件 / 63.3 MB；
HEAD `d36e23b` + 工作树 10 个已修改文件，与队友看到的一致）。**worktree 内容一行未改**。
临时目录垫片（`mkdtemp` 用 0o777 自建）只用于让 tempfile 类器具能跑，**不改任何门禁判据**。

---

## ① 现有门禁清单与红/绿现状（全部实跑）

### 1.1 实跑结果（`verify/gate_all.py` 的 [1]/[2]/[9] 段逐条单跑）

| # | 门禁 | rc | 判词 | 红/绿 |
| :-: | :--- | :-: | :--- | :-: |
| 1 | `verify/check_deps.py --link-smoke` | 0 | 66 个对象 → 单可执行，无重复符号；负对照（多链 43 份重复）如期报重复 | **绿** |
| 2 | `verify/header_coexist.py` | 0 | 两两共存失败 0 对；API 符号遮蔽 0 处 | **绿** |
| 3 | `verify/quality_scan.py --self-test` | 0 | 11 例：通过 11，失败 0 ⇒ 检测器有牙 | **绿** |
| 4 | `verify/quality_scan.py` | 0 | 结论 PASS（1 条口径提示：50 的 README 声称 584 项 vs 测试里 138 处 `CHECK(`） | **绿** |
| 5 | `verify/self_test_freestanding.py` | 0 | 8 例：通过 8 | **绿** |
| 6 | `verify/api_coverage.py --self-test` | 0 | 自检通过 7，失败 0 —— **但自检不调用判据，见 B1** | 绿（**假牙**） |
| 7 | `verify/api_coverage.py` | 0 | 通过 7 项；登记行 133：已具备 106、缺口 0；跨包边 27；基线 0 | **绿** |
| 8 | `verify/wired_consumer.py --self-test` | 0 | 公开符号=2 被抓=`stfs_t_uncalled` ⇒ 双向成立 | **绿** |
| 9 | `verify/wired_consumer.py` | 0 | 公开符号 462；库内无消费者 **63**（基线 64）；1 条可删提示 | 绿（**棘轮冻结**，见 B5） |
| 10 | `verify/test_hmp_query.py` | 0 | `SUMMARY hmp_query verdict=PASS checks=22 failed=0` | **绿** |
| 11 | `verify/test_host_debug_evidence.py` | 0 | `SUMMARY host_debug_evidence verdict=PASS checks=63 failed=0` | **绿** |
| 12 | `verify/host_selftest.py` | 0 | `host_selftest：全部通过（239 项）`（台账写 167 ⇒ 文档漂移） | **绿** |
| 13 | `verify/selftest_driver_io.py --self-test` | **2** | 编译失败：`WinRawIo` 现有 10 参（`windows-driver/stfs_win.c:1663-1666` 加 `MaxSectors`），`verify/test_driver_io.inc.c:373,395` 仍传 9 参；另 `StfsWinRawOobMark`（`stfs_win.c:1682`）未声明 | **红（真红）** |
| 14 | `verify/selftest_driver_diag.py --self-test` | 0 | 三条变异全被抓；127.9 s | **绿** |
| 15 | `verify/selftest_driver_pnp.py --self-test` | **2** | 编译失败：`StfsWinMountLiveSet`（`stfs_win.c:10322`）在切片里未声明 | **红（真红）** |
| 16 | `verify/selftest_driver_rw_position.py --self-test` | **0** | `real: RW_POSITION checks=50 **failed=8**`；变异 6/6 被抓 | **红**（脚本 rc=0，靠 gate_all 的 `must_re` 才判红，见 B7） |
| 17 | `windows-driver/test/run_slice_test.py` | 0 | create 119/0 `selftest=9/9`、lifetime 31/0、cleanup 37/0 | **绿** |
| 18 | `verify/selftest_format_provider.py` | 0 | `SUMMARY format_provider verdict=PASS checks=16 failed=0 build=ok` | **绿** |
| 19 | `verify/legacy_width_guard.py --self-test` | 0 | 14 条内联夹具全中（N1-N8 必红 + P1-P6 不误伤）；真树扫 160 个源文件 | **绿** |
| 20 | `verify/lib_e2e.py --self-test` | 0 | 七条负对照有牙=True（未红 0 / 过度拒绝 0） | **绿** |
| 21 | `tools/use_e2e.py --selftest-checks` | 0 | 锚点判据自检：通过 3，失败 0 | **绿** |
| 22 | `verify/chain_e2e.py --self-test` | **1** | `FileNotFoundError`：缺 `stfs_use.exe`（本副本未构建工具） | **红（前置缺失）** |
| 23 | `verify/pack_e2e.py --self-test` | **1** | `FAIL 工具存在：stfs_use.exe / d0_mkfs.exe` | **红（前置缺失）** |
| 24 | `verify/carrier_matrix.py --suite wm --boot-sec 5` | 1 | 三个 `asm` 目标编译失败（`stfs_journal_layout.h` not found）；wm 只有 1 个载体可比 ⇒「不可比」 | **红**（但原因是构建缺陷，见 B3/③） |

**红门禁数：6**（#13 #15 #16 #22 #23 #24），其中 **真红 3 条**（#13 #15 #16：驱动切片与生产源漂移）、
**前置缺失 2 条**（#22 #23：本副本未构建 `tools/build/*.exe`）、**构建缺陷 1 条**（#24）。

未跑（如实登记，不假装跑过）：`use_e2e.py` 全量端到端、`adversarial_e2e.py`、`pack_e2e.py` 正例、
`lib_e2e.py` 正例、`d0_discard_probe`、`selftest_physdisk.ps1`、`selftest_driver_bootstrap.ps1`、
`driver_e2e.py`（需签名驱动 + Win11 基座）、`driver_write_e2e.py`、`vm_smoke.py`/`vm_arm.py`
（需 OVMF + 完整 QEMU 引导）、`run_all.py`、14 个包的 `build.py`（默认档 + `-O2`）、`mutate.py`、
`verify_freeze.py`。原因：本会话 shell 不能写 worktree ⇒ 逐包构建与落盘类器具只能在副本跑，
而副本未带 `tools/build` 产物；**这些不构成"已验证"**。

### 1.2 台账 vs 实测的漂移（GATE-ROSTER.md）

- `GATE-ROSTER.md:40` 记 `host_selftest` = 167 项；实测 **239 项**。
- `GATE-ROSTER.md:35` 记 `run_slice_test` 变异 9/9（:35 又写 6 条）；实测 `selftest=9/9` ✓ 与"9/9"一致，与"6 条"矛盾。
- `GATE-ROSTER.md:85` 记 wired 基线 62 条；实测基线文件 64 行符号、实抓 63（`wired-baseline.txt:6` 自陈）。

---

## ② 无牙门禁清单（每条：文件:行号 + 真实变异实验）

### B1 `api_coverage.py`：自检**从不调用判据**，且有一条恒真断言

- `verify/api_coverage.py:483`：`check(3 > 2, "自检④：缺口数超过基线会被判红（棘轮）")` ——
  断言体是字面量 `3 > 2`，**永远通过**，与棘轮实现零连接。
- `verify/api_coverage.py:464-499`（`self_test`）**没有一处调用** `judge()`（:380-461）：
  自检①(:469-470)、②(:475-477)、③(:479-481)、②c(:486-495) 各自手抄一遍判据逻辑作用在合成 dict 上。
- **后果**：把 `judge()` 的任一判据删掉/反转，`--self-test` 仍打印「自检通过 7，失败 0」。
- **变异实验**：见 §3.1（第二轮，注入变异 + 恢复）。

### B2 `carrier_matrix.py`：三载体**全「未跑成」= 判「一致」= exit 0**（永久绿）

- `verify/carrier_matrix.py:789` `same_v = len(set(verdicts.values())) == 1`
  ⇒ `{"未跑成"×3}` 长度为 1 ⇒ `same_v=True`；:792 只在"全通过"时比对内容；
  :797 `"same": (same_v and not diff)` ⇒ `same=True`；:808 打印 `一致 ✓`；
  :852 `if all_same: return 0` ⇒ **退出码 0**；:898 落盘写「总判定：**三载体结论一致**」。
- **与自身设计相反**：`:639-640` `--allow-partial` 的帮助文本写「默认：未跑成即非 0，免得假绿」，
  但默认路径在 :852 就 return 0，永远走不到 :854 的 `allow_partial` 判断。**设计语言与实现相反。**
- **实测证据**（`verify/carrier-evidence/matrix.txt`，2026-10-16 08:20:05 由本脚本自己生成）：
  `wm` 行 A/B/C 全「未跑成」、`wmr` 行 B/C 全「未跑成」，一致性结论仍写
  「`wm`：**一致**（A=未跑成、B=未跑成、C=未跑成）」「总判定：**三载体结论一致**」。
  ⇒ AC-80.7（并发半）/ AC-80.8（弱内存序）的唯一真机证据链 = **零证据，门禁报绿**。

### B3 `carrier_matrix.py`：编译失败只记日志，不判红 —— 而它**现在就在失败**

- `verify/carrier_matrix.py:689-692`：`if p is None: log("!! … 编译失败 ⇒ 该格记为「未跑成」"); continue`
- `verify/carrier_matrix.py:203-212`（`build_suite` 的 wm/wmr 分支）与 `:237`（`static_barrier_evidence`）
  只给 `-I 80-翻译层与热缓存` + `-I API_DIR`，**缺 `-I 50-日志体系与恢复`**；
  而 `80-翻译层与热缓存/stfs_translate.h:43` `#include "stfs_journal_layout.h"` ⇒
- **实测**（`--suite wm --boot-sec 5`）：`asm/ring`、`asm/wm_probe`、`asm/wm_probe_relaxed` 三个目标
  全部 `fatal error: 'stfs_journal_layout.h' file not found`，脚本只打 `!! 编译失败（asm/ring）` 继续跑。
  ⇒ wm/wmr **永远**「未跑成」⇒ 落到 B2 的假绿。这条是"永久绿"的**根因**，不是偶发。

### B4 `wired_consumer.py`：**注释算消费者**、同文件多次出现只减 1

- `verify/wired_consumer.py:91-101`：词边界计数**不剥注释**；:97-98 只在"该文件是定义文件"时减 1
  （**每文件只减一次**）⇒ 定义文件里被注释提到一次，残余计数 ≥1 ⇒ 判"有生产消费者"。
- 基线自陈：`verify/wired-baseline.txt:24`「声明/定义抵消只按'定义文件'减 1（wired_consumer.py:97-98）」；
  `:21-23` 举例 `stfs_st_batch_run_and_discard`（唯一非测试出现是 `20-兼容层与安全路径/safepath.h:93` 的注释）、
  `stfs_defrag_trace_order_ok`（`tools/stfs_use.c:5817` 注释）。
- **实测**：`stfs_free_footprinted`（公开头 `70-文件块与分配/stfs_block_alloc.h:835` 声明，
  定义 `70-文件块与分配/defrag.c:624`，非测试"消费者"只有 `:195` 的一句注释）**不在** 63 条清单里
  ⇒ 棘轮对它永久绿。基线 `:103-105` 已把它当已知失效点写下。
- **归因更正**：基线 `:103-105` 说"公开头里的声明也算一次引用"——实测**头文件在 defs 里会被抵消**
  （`:67-73` 把 .h 也收进 `defs`）；真正漏的是"同文件多次出现只减 1"。见 §3.2 实测。

### B5 棘轮只冻结、不逼降：63 条「公开但库内无生产者」永久绿

- `verify/wired_consumer.py:157-164`：基线内符号消失只打印"提示"，不算红（方向正确）；
  但**没有期限/所有者/递减判据** ⇒ 63 条可以永远留着。`GATE-ROSTER.md:85` 记成"棘轮只减不增"，
  实际只做到"不增"。

### B6 `api_coverage` 的「缺口 0」≠ 交付完成（口径风险，非无牙）

- 实跑 `缺口 0 ≤ 基线 0`；但 `verify/api-coverage.md` 另有 **26 行**是「明确排除」(6) / 「延后」(20)，
  **不计缺口**（`:448-449`）；②c 只要求理由非空（`:426-435`），**不要求期限**。
- 逐条读过：理由都实质（如 `STFS_OP_TXN_COMMIT`「API 只给 txn 未给 volume ⇒ 走 API MINOR」），
  不是占位 ⇒ 记为口径风险。但"缺口 0"会被读成"全交付"。

### B7 `selftest_driver_rw_position.py`：脚本自身 rc=0 而 failed=8（计数器当次数）

- 实测：`real: RW_POSITION checks=50 failed=8`，**退出码 0**。
- 拦住它的是 `verify/gate_all.py:288` 的 `must_re=(r"(?m)^real: RW_POSITION checks=[1-9][0-9]* failed=0\r?$", …)`
  ⇒ 门禁层面有牙（缺证据=红）；**但脚本单跑是假绿**，任何直接跑脚本的人会被骗。

### B8 `chain_e2e` / `pack_e2e` 自检依赖未构建的工具（前置缺失 ⇒ 假红）

- `verify/pack_e2e.py --self-test` 输出 `FAIL 工具存在：stfs_use.exe / d0_mkfs.exe`；
  `verify/chain_e2e.py --self-test` `FileNotFoundError`。二者在 `gate_all` 的 [9/10] 里排在
  逐包构建之后（前置应已就绪），但**脚本自身不构建、也不给出"前置未就绪"与"判据失败"的区分**
  ⇒ 单独跑/在干净副本跑会被读成"判据红"。

---

## ③ 全量交付缺口：覆盖网只罩到第一、二层

### 3.1 覆盖网结构（`api_coverage.py` 只认 `stfs.h`）

`verify/api_coverage.py:178-189` `read_api_faces()` 只读 **`fs-api-design/stfs.h`**，抽四类：
`STFS_OP_*`（操作码）、`(*name)`（函数表成员）、`STFS_FORMAT_VERSION_*`、四个位族占位。
**各包公开头（`05/stfs_assembly.h`、`20/safepath.h`、`70/stfs_block_alloc.h` …）里的函数声明
完全不在网内** —— 判据②只是"登记表里的符号要能在归属包找到"，方向是上→下，不反向枚举。

### 3.2 第三层实测（本次新测，脚本 `F:\Workspace\_vprobe\measure_layer3.py`）

| 指标 | 实测 |
| :--- | :--- |
| 各包**顶层公开头**声明的 `stfs_*` 函数 | **457** |
| 其中在 `verify/api-coverage.md` 里被点名（登记）的 | **51** |
| **不在登记表里的** | **406（89%）** |
| 声明了但**全仓找不到定义**（"API 指空实现"） | **0** |
| `wired_consumer` 判定的公开符号 | 462 |
| 库内**无生产消费者**（棘轮冻结） | **63**（基线 64，可删 1） |

结论：
1. **铁律「API 不能指空实现」在字面意义上未被违反**：457 个公开头函数**全部有定义**（0 空实现）。
2. 但**「公开 + 有定义 + 库内零消费者」= 63 条**，被 `wired-baseline.txt` 冻结成绿（B5），
   而其中至少 1 条（`stfs_free_footprinted`）**连棘轮都看不见**（B4）。
3. 覆盖网的第三层**根本不存在**：406 个公开头函数没有登记行，所以"缺登记即红"对它们不生效。
   T19 的 64 条（现 63）只是"公开 + 零消费者"的子集，**不是**公开头的全集。

### 3.3 T19 数字对齐

- `verify/T19-生产消费者普查.md:15` 记 64 个；`verify/wired-baseline.txt:6` 记「84 行 = 64 符号行 + 20 注释，
  实抓 63」；本次实测 **63 抓 / 64 基线**，与 :6 一致。
- `T19-生产消费者普查.md:22` 的 A0 六条（`stfs_win_map_share_flags`/`path_to_stfs`/`utf16_to_wtf8`/
  `wtf8_to_utf16`/`is_reserved_name`/`map_ntfs_attrs`）**仍在** 63 条里（`wired-baseline.txt:75-80`）⇒ 未修。

---

## ④ 需要的 API 侧配合（只报不改）

1. **第三层覆盖网要有归属**：457 个公开头函数只有 51 个在 `api-coverage.md` 有行。
   需要 API 侧裁定"包公开头函数算不算对外面"——若算，登记表要扩到三层；若不算，
   需要一条**独立的第三层判据**（公开头 ↔ 消费者），不能靠现在的 wired 棘轮（它只看"有无调用者"）。
2. **63 条「公开但无生产者」需要裁定归类**（T19-CORRECTION 已给 50 必须修 / 9 收窄 / 4 设计允许 / 1 已接线）：
   其中 A0 六条（`wired-baseline.txt:75-80`）是"编解码半"还是缺陷，需 API 侧给口径。
3. **26 行「明确排除/延后」需要期限或批次锚**（`api-coverage.md`）：现在只有理由、无到期条件，
   棘轮读数是 0，看不出还有 26 个对外面没落地。
4. **AC-80.7 / AC-80.8 的证据链是零**（B2/B3）：这两条 AC 的真机证据依赖 `carrier_matrix` 的
   wm/wmr 套件，而该套件**当前编译就失败**（缺 `-I 50-日志体系与恢复`）。属 verify 侧可修，
   但"AC 是否算达成"要 API/验收侧重新裁定。
5. `stfs_free_footprinted`（`70/stfs_block_alloc.h:835`）：公开 + 无生产者 + 棘轮看不见 ⇒
   要么补生产调用点，要么登记进基线并写明理由（现状是**两头都没有**）。

---

## 附：复现命令

```bash
# worktree 本会话只读 ⇒ 在可写副本里跑（内容同 HEAD d36e23b + 10 个未提交改动）
robocopy "F:\Workspace\nxfs-impl-wt-rename" "F:\Workspace\_vprobe\repo" /E \
  /XD build .git zig-cache zig-tmp __pycache__ .link-smoke .coexist
cd F:/Workspace/_vprobe/repo
set ZIG=F:\Workspace\.tools\ziglang\zig.exe
set PYTHONPATH=F:\Workspace\_vprobe\shim   # 仅本机沙箱：mkdtemp 用 0o777
python verify/api_coverage.py --self-test
python verify/wired_consumer.py
python verify/selftest_driver_io.py --self-test      # 预期红：fixture 与 stfs_win.c 漂移
python verify/selftest_driver_pnp.py --self-test     # 预期红：StfsWinMountLiveSet 未声明
python verify/selftest_driver_rw_position.py --self-test   # rc=0 但 failed=8
python verify/carrier_matrix.py --suite wm --boot-sec 5    # 三个 asm 目标编译失败
```

---

# 第二轮（补牙）· 2026-11-11 夜

> 纪律：每条改动 = 注入变异 → 变红 → 恢复 → 变绿；一次只动一个变量；结论带 文件:行号。
> 实跑环境：本会话 shell 对 worktree **仍然只读**（`WriteAllText('…\nxfs-impl-wt-rename\verify\_wprobe.txt')`
> ⇒ Access denied，2026-11-11 21:4x 复测），所以**改动用 `write/edit` 落 worktree，执行在
> 同内容副本 `F:\Workspace\_vprobe\repo`**。lead 说的 danger-full-access 在**我的会话**里没生效。

## 3.1 carrier_matrix：先修构建，再让「未跑成」判红（含负对照）

### (a) 根因修复：wm/wmr 的 include 闭包（B3）

- `verify/carrier_matrix.py` 新增模块常量 `CLOSURE_INC`（20/30/40/50/70 五个 `-I`），
  `build_suite` 的 wm/wmr 分支与 `static_barrier_evidence` 都用它（原来只给 80 + API_DIR）。
  依赖链：`80/stfs_translate.h:43` → `50/stfs_journal_layout.h:64` → `20/safepath.h`。
- **实测（修前 → 修后）**：
  ```
  修前: !! 编译失败（asm/ring）: fatal error: 'stfs_journal_layout.h' file not found
        !! 编译失败（asm/wm_probe）… 三个 asm 目标全失败 ⇒ wm/wmr 永久「未跑成」
  修后: [build] wm target=host-native → carrierwm_host.exe     （编译成功）
        ring             · stfs_tl_ring_produce_begin  屏障指令 2 条
        ring             · stfs_tl_ring_consume        屏障指令 1 条
        wm_probe         · np_producer_pos             屏障指令 2 条
        wm_probe_relaxed · np_producer_pos             屏障指令 0 条   ← 去屏障负对照成立
        carrierwm exit=0 md5=36f1610582fc bytes=433
  ```
  ⇒ **AC-80.8 的静态证据链从"全 ok:false（零证据）"变成真数据**。

### (b) 判据修复：「未跑成不是一种结论」

- `verify/carrier_matrix.py` 新增纯函数 `consistency_of(rows, suites)`（原逻辑内联在 `main` 里，
  不可测），核心一行：
  `same_v = (not not_run) and len(set(verdicts.values())) == 1` —— **唯一决定性判据**。
  `not_run` 单独存在结果里（不塞进 `diff`），这样"拔掉这条牙"会**直接**让 `same` 变 True ⇒ 变异可检。
- 编译失败不再只记日志：`build_failed` 列表 + 结尾 `!! 编译失败 N 格 ⇒ 判红`（`carrier_matrix.py` 的
  `[1/4]` 与 `==> 三载体结论` 之后各一处）。
- 新增 `--self-test`（7 条）：全未跑成 / 通过+未跑成 / 通过+失败 / 全通过且字段一致（正例）/
  全通过但 md5 不同 / 单载体不可比 / 未跑成要点名。
- **变异实验（真实输出）**：
  ```
  1) 恢复后（正例）   —— carrier_matrix 判据自检：通过 7，失败 0          GREEN_RC=0
  2) 注入变异 M1（same_v 去掉 (not not_run)）
       FAIL  ① 三载体全「未跑成」⇒ 判不一致（零证据不许算一致）
       —— carrier_matrix 判据自检：通过 6，失败 1  ==> 判据没有牙…      RED_RC=1
  3) 恢复             —— carrier_matrix 判据自检：通过 7，失败 0          RESTORED_RC=0
  ```
- 门禁接线：`verify/gate_all.py` [9/10] 段新增
  `runpy("carrier_matrix --self-test（判据有牙）", ["verify/carrier_matrix.py", "--self-test"])`
  —— **无条件跑**（零 QEMU/零磁盘），三载体整跑仍按环境显式跳过。

## 3.2 wired_consumer：剥注释再计数（B4）

- `verify/wired_consumer.py` 新增 `_strip_comments()`，`scan()` 在**剥注释后的文本**上做词边界计数。
- **实测（修前 → 修后）**：
  ```
  修前: 公开符号 462；库内无生产消费者 63（基线 64）⇒ OK 无新增
  修后: 公开符号 462；库内无生产消费者 92（基线 64）
        RED: 新增 29 个 —— stfs_alloc_pick / stfs_defrag_block_cooled /
        stfs_defrag_block_footprinted / stfs_defrag_trace_order_ok /
        stfs_delayed_release_cooled / stfs_delete_mark / stfs_ea_host_serve /
        stfs_ea_table / stfs_free_footprinted / stfs_journal_plan_alloc /
        stfs_journal_replay_wired / stfs_meta_dir_load / stfs_meta_pack_create /
        stfs_meta_pack_release / stfs_prog_detect / stfs_prog_mark_resolve …
  ```
  ⇒ **29 条「公开但没接上」原先被注释顶成绿**。这是"注释算消费者"的量化结果。
- **处置：保持红，不擅自往基线加 29 行**（"增"必须由所有者给理由）。抽检 3 条确认真实：
  `stfs_free_footprinted`（`70/defrag.c:195` 注释）、`stfs_ea_table`（`05/assembly_host.c:40` 注释）、
  `stfs_prog_detect`（`90/detect.c:9` 注释 + `stfs_proglayout.h:71` 注释）。
- 自检仍绿（`--self-test` 双向成立）。

## 3.3 第三层覆盖网：新判据 `verify/header_surface.py`（Lead 第 4 条）

- 判据三档 A/B/C/D（见 `GATE-ROSTER.md` 新增节），**只认源码文本**：
  A 声明无定义（含头内 `static inline`，用"先遇 `{` 还是先遇 `;`"区分，`header_surface.py` 的 `collect()`）
  B 零消费者 ⇒ 必须已在 `wired-baseline.txt`；C 仅包内引用 ⇒ 必须登记且写理由；D 跨包接线。
- 实测：454 个公开头函数 / **A 0** / B 90 / C 167 / D 179；
  `api-coverage.md` 只点名 51 个 ⇒ **403（89%）在网外**。
- `--self-test` 6 条（合成夹具，双向），变异可检：
  ```
  OK 自检A 声明无定义 ⇒ A 档 / OK 自检B 注释不算消费者 ⇒ B 档 /
  OK 自检C 仅包内引用 ⇒ C 档 / OK 自检D 跨包 ⇒ D 档（正例）/
  OK 自检E 有理由能读出 / OK 自检F 只写符号不写理由 ⇒ 空理由
  —— header_surface 判据自检：通过 6，失败 0
  ```
- 已生成 `verify/header-surface-internal.txt`（167 条候选，理由留空）并接进 `gate_all.py` [2/10]。
- **当前判词（真红，非环境红）**：
  ```
  OK    A 公开头声明的函数全仓都有定义（API 不指空实现）
  FAIL  B 零消费者的公开函数已登记在 wired-baseline.txt —— 29 个未登记
  OK    C 仅包内引用的公开函数已登记为内部面
  FAIL  C 每条内部面登记都写明了理由 —— 167 条无理由
  ==== header_surface：通过 2 项，失败 2 项 ====
  ```

## 3.4 文档更正（lib-40 报，已落）

- `verify/api-coverage.md:97`（`file_read` 取证）：把"尺寸 > 0 ⇒ 如实 NOT_SUPPORTED"改为
  "尺寸 > 0 ⇒ **真读**"（`40-元数据引擎/file.c:4492-4540`），唯一 NOT_SUPPORTED 是
  `opts->verify != STFS_VERIFY_NONE`（`file.c:4451-4454`）；取证补 `test/test_main.c:2704/2707/2709`。
- `verify/T19-生产消费者普查.md:43`（`stfs_meta_snapshot_info`）：改为"已接线，移出清单"
  （生产引用 `tools/stfs_use.c:6196/6227`）。

## 3.5 未做完（如实登记）

1. `api_coverage.py --self-test` 改成**真调 `judge()`**（B1）：方案已定——把 `API_H/REGISTRY/BASELINE`
   指到 temp 夹具后直接调 `judge()` 断言 rc==1，替掉 :469-497 的手抄逻辑；**未落**。
2. `verify/api-coverage.md` 里 40 的 7 组 `assembly.c:NNN` 锚点漂移（lib-40 给了逐组映射表）：**未落**。
3. `tools/stfs_use.c:548` 的 `use_release_cooled` 只认 `DEAD_PACK`、`:572` 未用
   `stfs_free_footprinted()`（lib-40 请求）：**未落**（需构建 + 真镜像跑，时间不够）。
4. 63→92 与 167 条的**逐条裁定**（接线 / 内部面 / 设计允许）：需各包所有者，verify 线不代判。

---

# 第三轮（2026-11-11 21:5x）

## 4.1 api_coverage self_test 改成**真调 judge()**（B1 已补牙）

- `verify/api_coverage.py` 的 `self_test()` 整体重写：把模块级 `API_H` / `REGISTRY` / `BASELINE`
  指到临时夹具，**直接跑正式判据 `judge()`** 并断言它的结论（旧实现是手抄一遍逻辑 +
  一条 `check(3 > 2, …)` 字面量断言，改坏 `judge()` 照样绿）。
- 5 条：① 未登记对外面⇒红；② 归属包无实现符号⇒红；④ 缺口超基线⇒红；②c 排除无理由⇒红；
  正例（真登记表 + 已登记对外面）⇒绿。
- **变异实验**：
  ```
  1) 正例                       —— 自检通过 5，失败 0                    GREEN_RC=0
  2) M1: judge() 判据① 改 check(True, …)
       FAIL 自检①：未登记的对外面 ⇒ judge() 判红        —— 自检通过 4，失败 1   RED_RC=1
  3) 恢复                       —— 自检通过 5，失败 0                    RESTORED_RC=0
  ```
- 过程中**自己踩了两个假绿**，都已修（写进注释防复发）：
  ① `run_judge` 少写 `global API_H, REGISTRY, BASELINE` ⇒ judge() 照旧扫真仓 ⇒ 4 条负例全绿；
  ② `want()` 形参写成 `(label, cond)` 而调用按 `(cond, label)` ⇒ 字符串当条件 ⇒ 恒真。

## 4.2 逐包归属表（Lead A 裁定）

- `verify/HEADER-SURFACE-OWNERS.md`（285 行，机械生成）：按**包**分 11 段，每段一张表
  （档 B/C、符号、声明位置 `file:line`、测试引用、建议处置、**理由留空待所有者填**）。
- 生成时刻实测：wired 公开符号 481、零消费者 **94**（基线 64；基线外新增 **42**、基线内已消失 12）；
  C 档（仅包内引用）**180** 条。
- **数字会随树动**（队友在改包）：同一天 21:20 的副本快照是 462 / 92 / B90·C167·D179，
  21:51 的 worktree 是 481 / 94 / B·C 见上 —— 引用时必须带时刻与树。

## 4.3 仍未做（如实）

1. `verify/api-coverage.md` 里 40 的 7 组 `assembly.c:NNN` 锚点漂移（lib-40 给了逐组映射表）。
2. `tools/stfs_use.c:548/572` 的 `release_cooled` kind 与 `stfs_free_footprinted` 接线（需构建+真镜像）。
3. `header_surface` 的 C 档 180 条理由、B 档 42 条处置 —— 等各包所有者。

---

# 第四轮（2026-11-11 22:0x）· Lead 优先级：先锚点、再 API 验收

## 5.1 api-coverage.md 的 11 组锚点漂移已修（22 处）

判据：**先读 `05-API装配层/assembly.c:696-770` 的 `g_api` 表拿到权威行号**，再逐个核对适配器函数定义行，
不照抄转述。修复前后对照（`verify/api-coverage.md`，每组出现 2 次 ⇒ 22 处）：

| 面 | 旧锚点 | 新锚点（已核对） |
| :--- | :--- | :--- |
| `dir_enum` | 适配器 `:139-158` + 表 `:649` | 适配器 `ea_dir_enum` `assembly.c:212` + 表 `assembly.c:736` |
| `dir_link` | 表 `:652-653` | 表 `assembly.c:740`（直接别名） |
| `dir_remove` | 适配器 `:161-179` + 表 `:650` | 适配器 `ea_dir_remove` `assembly.c:231` + 表 `assembly.c:737` |
| `dir_rename` | 适配器 `:183-206` + 表 `:651` | 适配器 `ea_dir_rename` `assembly.c:253` + 表 `assembly.c:738` |
| `event_ack` | 表 `:679` | 表 `assembly.c:766` |
| `event_drain` | 表 `:678` | 表 `assembly.c:765` |
| `file_get_attr` | 适配器 `:209-219` + 表 `:657` | 适配器 `ea_file_get_attr` `assembly.c:281` + 表 `assembly.c:744` |
| `file_ioctl` | 适配器 `:265-273` + 表 `:660` | 适配器 `ea_file_ioctl` `assembly.c:335` + 表 `assembly.c:747` |
| `file_seek` | 适配器 `:233-240` + 表 `:659` | 适配器 `ea_file_seek` `assembly.c:303` + 表 `assembly.c:746` |
| `file_set_attr` | 适配器 `:222-230` + 表 `:658` | 适配器 `ea_file_set_attr` `assembly.c:291` + 表 `assembly.c:745` |
| `file_truncate` | 适配器 `:290-298` + 表 `:662` | 适配器 `ea_file_truncate` `assembly.c:360` + 表 `assembly.c:749` |

**核验方式**：`Get-Content assembly.c` 逐行打印 `L187/212/231/253/281/291/303/335/360`，确认都是
`static ... ea_xxx(...)` **定义行**；表绑定行取自 `g_api` 初始化器（`assembly.c:735-766`）逐条对照。
修完复查：文件内 `assembly.c:NNN-MMM` 形式的旧区间锚点 **0 处**。

**顺带发现（未修，属判据面）**：现有 `judge()` 的判据②b 只验"实现符号 token 出现在归属包 test/ 里"，
**不验 `取证` 列的 `file:line` 锚点是否解析得开**。我按"路径存在 + 行号不超文件行数"粗测了 14 个
带目录的锚点，2 个是包内相对路径（`test/test_host.c`、`test/test_main.c`）需要按归属包前缀解析
⇒ 要把它做成门禁，得先定"锚点相对谁解析"的规则。**未验证部分，先不接线。**

## 5.2 API 仓验收（v1.8.0 / v1.9.0，在副本上跑，不碰 Lead 的 fs-api-design）

| 项 | 命令 | 结果 |
| :--- | :--- | :--- |
| MSVC C11 严格编译 | `cl /nologo /W4 /WX /std:c11 /c` `verify_layout.c` | **rc=0，零告警** |
| 同上 `verify_align.c` | 同上 | **rc=0，零告警** |
| 三方一致性 | `python verify/consistency_check.py` | **219 项全通过，rc=0**（9 组：常量/魔数/错误码/操作码/位族/事件优先级/结构体/ABI/版本三元+README 计数+CHANGELOG 顶部） |
| TypeScript 严格 | `node_modules/.bin/tsc.cmd --noEmit -p verify/ts/tsconfig.json` | **rc=0** |
| WSL gcc 13.3 | `wsl -l -v` | **不可用**：`Wsl/E_ACCESS_DENIED`（我的会话沙箱限制）⇒ **未验证** |
| g++ -std=c++17 | — | 本机无 `g++`；API 仓内无 `.cpp` 用例 ⇒ **未验证** |

副本：`F:\Workspace\_vprobe\api`（robocopy 自 `fs-api-design`，排除 `.git/.build`，156 文件），
**Lead 的 fs-api-design 一个字节未动**。

## 5.3 仍未做

1. `tools/stfs_use.c:548/572` 的 `release_cooled` kind（DEAD_PACK/DELETED_FILE）+ 换用
   `stfs_free_footprinted()` —— 需构建 + 真镜像跑（Lead 已定为第二优先，未开始）。
2. 锚点判据化（见 5.1 末）需要先定解析规则。
3. C 档 180 条理由 / B 档 42 条处置 —— 等各包所有者。
