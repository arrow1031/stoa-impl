# gate_all.md —— 把 verify/driver_write_e2e.py 接进批次门禁（B6 写路径 RW 正向）

> 交付物 ④/④。配套文件：`verify/driver_write_e2e.py`（宿主编排+判定）、
> `verify/driver_write_e2e_agent.ps1`（访客两阶段代理）、同目录 `design.md`（机制事实与判据清单）。
> 本文件只讲**接线**：怎么把写路径 E2E 接成 `verify/driver_e2e.py` 的**兄弟步**，而不动它的任何判据。

---

## 0. 落点

| 文件 | 入库位置 | 作用 |
| --- | --- | --- |
| driver_write_e2e.py | `verify/driver_write_e2e.py` | 宿主编排 + 判定（绿/红只在宿主） |
| driver_write_e2e_agent.ps1 | `verify/driver_write_e2e_agent.ps1`（UTF-8 **with BOM**） | 访客两阶段代理（RO 对照 → 重启 → RW 正向） |
| 本文件 | 随写版脚本一并入库（或并入 verify/README） | 一次性接线说明 |

**硬约束**：`driver_e2e.py`、`driver_e2e_agent.ps1`、`wired_consumer.py`、`wired-baseline.txt`、
`fs-api-design` 子模块**一字不改**（写版 E2E 是加法，不是替换）。

---

## 1. 接线原则：兄弟步（串行）

1. **必须串行**：端口 18080 由基座 `boot_e2e.cmd` 写死（`http://10.0.2.2:18080/drv-e2e/...`）⇒
   两步**绝不可并行**，在 gate_all 里是**顺序兄弟步**（先 RO 门禁，后 RW 正向）。
2. **报告目录分离**：RO 版 `vm/drv-e2e/last`；写版 `vm/drv-write-e2e/last`（互不覆盖，便于取证）。
3. **monitor 端口分离**：RO 版默认 45921；写版默认 45931。
4. **跳过语义不变**：`--skip-drv` 同时跳过两步（CI 侧仍是一只开关，必须写明原因）；
   `--only-drv` 同时跑两步。
5. **判定口径不变**：`run()` 以 returncode==0 为绿；写版 rc=2（前置不满足）**视为红**
   （不许静默跳过）——与 RO 版一致。

---

## 2. gate_all.py 改动（三处，全部是加法）

### 2.1 `--only-drv` 分支（现 L290-297）

```python
    if args.only_drv:
        print("（--only-drv：只跑 B6 驱动薄层端到端步）")
        results.append(run("driver_e2e.py", ["verify/driver_e2e.py"], tail=60))
        results.append(run("driver_write_e2e.py（RW 正向）", ["verify/driver_write_e2e.py"], tail=60))
        bad0 = [r for r in results if not r[1]]
        print("\n==== 汇总（--only-drv）====")
        ...
```

### 2.2 `[8/10]` 真固件冒烟段（现 L406-414）

```python
    print("       + B6 驱动薄层端到端（真内核加载签名 stfs.sys / 四条负对照必红）")
    if args.skip_drv:
        print("  --   已按 --skip-drv 跳过（**须在报告里写明原因**；不许默认跳过）")
    else:
        results.append(run("driver_e2e.py", ["verify/driver_e2e.py"], tail=40))
        results.append(run("driver_write_e2e.py（RW 正向）", ["verify/driver_write_e2e.py"], tail=40))
```

（RO 步之后；写版自带 `--check`/rc=2 语义，缺基座时如实变红而不是跳过。）

### 2.3 帮助文案

```python
    ap.add_argument("--skip-drv", action="store_true",
                    help="跳过 B6 驱动薄层端到端（RO 门禁 + RW 正向）（**须在报告里写明原因**；不许默认跳过）")
    ap.add_argument("--only-drv", action="store_true",
                    help="只跑 B6 驱动薄层端到端步（RO + RW；取证/调试用；正式门禁仍全跑）")
```

---

## 3. GATE-ROSTER.md 第 8 行增补（台账）

在第 8 行（B6 驱动薄层端到端）现有描述后追加：

```
+ 写路径 RW 正向（driver_write_e2e.py）：同基座/同端口串行兄弟步；
  判据 C0-C8 + H1-H3（创建/写/读回/改名/属性/截断/删除 + 见证落盘 + 宿主重挂核对）；
  证据目录 vm/drv-write-e2e/last（不覆盖 RO 版）；耗时约 30-45 min；
  缺底座 rc=2 ⇒ 如实变红（CI 侧 --skip-drv 一并跳过，须写明原因）。
```

---

## 4. 判定与返回码

| rc | 含义 | 门禁处理 |
| --- | --- | --- |
| 0 | 全绿 | 通过 |
| 1 | 有红（判据失败） | 失败 |
| 2 | 前置不满足（缺基座/证书/端口占用/缺脚本） | **失败**（不许静默跳过） |
| 3 | 编排异常 | 失败 |

报告：`vm/drv-write-e2e/last/report.json`（含 checks 全量、guest_report、host_verify、job 清单 sha）。

---

## 5. 运行纪律（跑闸门期间）

* **不改仓库**（闸门运行期间只读）；构建产物落仓库外（`TEMP/obj`、`vm/drv-write-e2e/last/work`）。
* 宿主**只碰基座盘快照**（`snapshot=on` + 独立 OVMF vars 副本）；**绝不碰物理盘**（只用 `--image`）。
* 基座内：写 `Parameters\RwMount=1` **只在快照层**；`shutdown` 重启在快照会话内。
* 与 RO 版**串行**（端口 18080 独占）；两步都跑 ≈ 22 + 30-45 min。

---

## 6. 反假绿自查清单（reviewer 用）

* [ ] `driver_e2e.py` 四负对照 + 正对照**一字未改**，仍由它跑、仍必绿。
* [ ] 写版 RO 探针 = **同一介质、两次装载**的模式对照（补足"opt-in 后写真的通"这一维度）。
* [ ] 探针 `hr` 由 `last` 经 `HRESULT_FROM_WIN32` 换算（路径错误不会被记成 0x80070013）。
* [ ] H1 用**归一化 sha**（签名位清零）判"写入真落盘"，防"签名差异当写入"。
* [ ] 访客只报观测（rc/last/hr/diag 键值），绿/红全在宿主。
* [ ] 证据镜像前后 sha 相同（H3：判据自身零写）。
* [ ] **失败原因必须分清**：mandatory 回归红时，「编译失败」与「缺证据」要一眼可辨 ——
      编译器第一条原文必须出现在判定文案里（#25）。实例（2026-12-09）：两条切片自检把
      「生成物编译不过」报成 `缺证据='[result] checks='（该模式没真执行到）`，
      于是另一条流（`fix-delreclaim`）据此给**真文件** `windows-driver/stfs_win.c`
      下了「自身编译不过」的判词；同树 `drvbuild.py --all` 实测 `EXIT=0`
      （`stfs_win.c obj = 1,428,755 B`）—— 真文件是好的，坏的只是**生成的切片**。
      现在 `[compile] FAIL` 会带出编译器原文，`mandatory_step` 照抄它，不再说「缺证据」。

---

## 7. 首轮可能调整（判据不放松，先如实红）

1. **令牌自举**：写版 agent 沿用 RO 版结论——secedit 授权 `SeManageVolumePrivilege` 到
   `S-1-5-18`/`S-1-5-32-544` 后重启**一次**刷新令牌（`priv.granted` 标记）。
2. **宿主只读入口**：若 `get` 在只读挂载下报写保护，退到 `ls/stat/ledger` 只读面并如实记录
   （H1 相应条目按实情偏红，待首轮跑通后再定口径）。
3. **交回介质**：`tar.exe -czf` 失败/缺失 ⇒ 退原样 VHD POST（`extract_medium` 已支持 raw）。
4. **耗时**：`--timeout 3600`（含换模式重启 + 可能一次令牌自举重启）。

---

## 8. 上线顺序（建议）

1. 落 `verify/` 两个脚本 + 本文件 → 单独 commit。
2. `python verify/driver_write_e2e.py --check`（前置：qemu/OVMF/基座盘/端口/证书/stfs_use 构建）。
3. 单跑全流程（`--report-dir F:\Workspace\vm\drv-write-e2e\first`，别覆盖 RO 版报告）。
4. 全绿后接 `gate_all.py`（§2）→ `python verify/gate_all.py --only-drv` 实跑 → 更新 GATE-ROSTER（§3）。
5. 把 `Ex` 变体（FileRenameInformationEx / FileDispositionInformationEx）作为**增补**判据（可选，后置）。
