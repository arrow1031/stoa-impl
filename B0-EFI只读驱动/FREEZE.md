# 冻结记录 · B0 EFI 只读驱动

> 本文件是**本包的冻结公告**：记录冻结基准、验证证据、已知边界与冻结后变更策略。
> 规范层看 meta 仓 `StFS开发包/B0-EFI只读驱动/开发包.md`；代码层说明看同目录 [`README.md`](README.md)。
>
> **本批（第一批 · 引导阶段一）范围**：`AC-B0.1` ~ `AC-B0.7`；
> `AC-B0.13` 首批**未达标（如实登记，不标 `[x]`）** ⇒ **第二批已按协调裁定 1 改判为 `[x]`**（见 §8.2；首批事实保留于此）；
> `AC-B0.8` ~ `AC-B0.11`（依赖未开工的 `80`/`A0`）与 `AC-B0.12`（依赖未开工的 `70`）
> 为**未具备**。逐条见 §AC。

---

## 0. 冻结次序（先看这段）

> 这一节是**标记形式**，所有实现包的 FREEZE.md 都必须有，且**只追加、不覆盖**。

| 项 | 值 |
| :--- | :--- |
| 本次冻结 | **第 1 次冻结（一期 · 环节3 第一包 B0：引导阶段一 `AC-B0.1`~`AC-B0.7`）** |
| 基线提交 | **本记录所在提交**（由协调提交；本条线按任务单**不 commit/push/切分支**，工作留在工作区） |
| 其上的跟进提交 | 无（首次冻结） |
| 当前指针 | **以父仓 gitlink 为准**：meta 仓下 `git ls-tree HEAD stoa-impl`。本记录提交后指针即指向本记录所在提交 |
| 规范锚点 | tag `v1.1.0`（= ABI 1.2；`stfs.h` 已冻结，实现不得改）|
| 固件级证据 | 本地 **QEMU 11.1.0 + OVMF（edk2-x86_64）+ zig 0.16.0**：`test/qemu_ovmf.py` **31 项 / 0 失败**，串口日志落在 `build/vm/run/serial-{healthy,degraded,kernel-corrupt}.log`（**不入 CI**：CI runner 无 QEMU/OVMF） |
| 回归级证据 | 本包六阶段 **142 项 / 0 失败**；`test/static_checks.py` **11 项 / 0 失败**；`verify/check_deps.py`（**不加** `--link-smoke`）A~F PASS |

**两条形式要求**（踩过坑，务必遵守）：

1. **不要写死"当前指针"的哈希。** 冻结记录无法写自己的提交哈希——写下的那次指针在
   本记录提交瞬间就会过期。统一写成上面的命令式自述，以父仓 gitlink 为准。
2. **多次冻结只追加。** 后续冻结请新增一节（或在本文件末尾追加"第二次冻结"），
   **不要改写本节**；这样"首次 = `<基线>`"这个对比基准永远可用。

**本批的 AC 区间声明（重要）**：`build.py` 的 `SPEC.ac_last = 7`。
`verify_freeze.py` 的 AC 矩阵核验要求区间 `[ac_first, ac_last]` **逐条** `[x]`（防"挑着标"）；
`AC-B0.13` 编号在区间之外，首批**未达标**故**未标 `[x]`**（不是"挑着藏"，见 §AC 的说明）；
**第二批已按协调裁定 1 达标 ⇒ `[x]`（见 §8.2；首批那行文字保留不动）**。
**下一批落地时把 `ac_last` 往前推，不是把没做的标 `[x]`。**

> **收口批（第三批）注记（见 §9）**：上一句已照办 —— `ac_last` 由 `7` **推到 `11`**
> （`AC-B0.8`~`B0.11` 落地）。本节里首批的 `ac_last = 7` 与"未具备"字样**保留不动**，
> 作为"首次冻结"的对比基准；当前区间**只**以 `build.py` 的 `SPEC.ac_last` 为准。

### 0.1 本批已触发的**机制性留痕**（只追加）

| # | 事项 | 处置 |
| :--- | :--- | :--- |
| 1 | **meta 仓对本条线只读**，故无法在 `StFS开发包/B0-EFI只读驱动/开发包.md` 增加「实现状态」小节 ⇒ 共享核验 `verify_freeze.py` 的**第 4 节（验收矩阵）预期为红**（它读 meta 的 `[x]` 标记） | 本包**不伪造标记**、**不自改 meta**；请**协调按 `COORDINATION.md` §5.6 代改**（在该文档加「实现状态」小节 + 按 §AC 标 `[x]`）。落盘前的证据以 §2 的三条器具为准 |
| 2 | 固件 `ConnectController()` 路径的现象（见 §5 已知边界 #1） | 本批**只出证据**（串口 DIAG 原文 + 驱动侧 `--debug-driver` 轨迹），验收改走驱动模型公开调用面；是否深挖由协调定 |
| 3 | `FREEZE.md` 与 `README.md` 由本条线新增，未提交 | 按任务单：**协调统一提交**（dev/onsite-1 分支；main 只接收门禁全绿合并） |

---

## 1. 冻结基准

| 项 | 值 |
| :--- | :--- |
| 冻结范围 | `B0-EFI只读驱动/` 下的全部交付面：`stfs_efi.c` / `stfs_efi_driver.c` / `stfs_efi_boot.c` / `stfs_efi.h` / `build.py` / `verify_freeze.py` / `test/test_main.c` / `test/static_checks.py` / `test/uefi_app.c` / `test/uefi_link_stubs.c` / `test/qemu_ovmf.py` / `README.md` / `FREEZE.md` |
| 规范锚点 | tag `v1.1.0`（= ABI 1.2）；本包**只读消费** `stfs.h` 的 `stfs_safepath_v1_t` / `stfs_safe_*` / `stfs_boot_stage_t` / `stfs_boot_handover_*` |
| 磁盘格式 | 本包**不定义**磁盘格式（唯一来源是包 20 的 `stfs_disk_layout.h`）⇒ 无格式常量、无结构尺寸断言 |
| 依赖面（只读消费） | 包 20 的 `safepath.h` / `stfs_disk_layout.h` / `safepath_uefi_types.h`（经 `stfs_efi.h` 一次拉入）；`link_only` = 包 20 的 `safepath.c` / `safepath_crc32c.c` / `safepath_platform_uefi.c` |
| 不依赖 | 30 / 40 / 50 / 70 / 80 / A0（`test/static_checks.py` 的 `AC-B0.4` 段机器强制：源码去注释后不得出现其符号） |
| 验收标准 | meta 仓 `开发包.md` 的 **`AC-B0.1` ~ `AC-B0.7` 全部 `[x]`**；其余见 §AC |

**这不是"不再改动"的承诺**，而是"改动必须留下同等证据"的承诺：冻结后任何改动都要
重跑 §3 的全套验证，并在本文件**追加**变更记录。

---

## 2. 验证证据

| 验证项 | 环境 | 结果 |
| :--- | :--- | :--- |
| 本包六阶段（主机编译 / 测试链接 / **142 项宿主单测** / UEFI freestanding + 对侧平台交叉链接 / 无分配器符号 + 无断言扫描 / 头文件 C11+C++17 双编译） | Windows 宿主 / zig 0.16.0 | ✅ **142 项 / 0 失败**，六阶段全过 |
| `test/static_checks.py`（`AC-B0.4` / `AC-B0.6` / `AC-B0.13`，**每条都带自检**：坏样本必须红、注释提及不许误报） | 同上 | ✅ **11 项 / 0 失败** |
| **固件级验收** `test/qemu_ovmf.py`（QEMU 11.1.0 + OVMF + 真 128 MiB StFS 镜像） | Windows 宿主 | ✅ **31 项 / 0 失败**，含**两条有牙负对照** |
| `verify/check_deps.py`（**不加** `--link-smoke`：共享设施的链接冒烟按任务单由协调串行跑） | 工作区 | ✅ A~F PASS（自检 26/26） |
| `verify_freeze.py` | 工作区 | ⚠️ 第 4 节（验收矩阵）**预期红**，原因见 §0.1 #1；其余节通过/按声明跳过 |
| `verify/run_all.py`、`verify/check_deps.py --link-smoke`、`verify/vm_smoke.py` | — | **本条线未跑**（任务单明令：共享设施需串行，协调跑） |

### 2.1 固件验收的原始标记（`build/vm/run/serial-*.log`，**引用串口原文**）

**第 1 轮 · 健康卷**（`serial-healthy.log`，节选**未改一字**的关键行）：

```
StFS-B0: SFSP readonly driver selftest (OVMF + real StFS image)
DIAG sfsp_handles=1
DIAG driver_image_bytes=26624
DIAG load_image=0x0000000000000000
DIAG start_image=0x0000000000000000
DIAG block_devices=4
DIAG connect_controller_path=unavailable
DIAG connect_via=driver_binding
DIAG from_secondary=0
DIAG boot_stage=0
DIAG volume_bootable=1
DIAG boot_entry_count=1
DIAG kernel_lba=70000
DIAG kernel_size_bytes=1536
DIAG kernel_crc32c_table=0xd474345e
DIAG info_file_size=1536
DIAG info_attribute=1
DIAG kernel_read_bytes=1536
DIAG kernel_crc32c_computed=0xd474345e
DIAG kernel_crc_match=1
DIAG short_buffer_rc=0x8000000000000004
DIAG short_buffer_needed=1536
DIAG depth_rc=0x8000000000000002
DIAG depth_last_status=-132
DIAG absent_role_rc=0x800000000000000e
DIAG write_mode_rc=0x8000000000000008
StFS-B0 OK
```

**第 2 轮 · 篡改主总账**（`serial-degraded.log`，降级负对照；与第 1 轮**唯一**的实质差异是第一行）：

```
DIAG from_secondary=1
DIAG kernel_crc32c_computed=0xd474345e
DIAG kernel_crc_match=1
StFS-B0 OK
```

**第 3 轮 · 篡改内核载荷**（`serial-kernel-corrupt.log`，CRC 判据的牙齿）：

```
DIAG kernel_crc32c_table=0xd474345e
DIAG kernel_read=0x800000000000000a
StFS-B0 FAIL kernel_read
```

> 判定口径：**只要 `StFS-B0 OK` / `StFS-B0 FAIL <原因>` 标记**；**QEMU 退出码不参与判定**
> （固件自己会退出，码不可靠）。

---

## 3. 复现命令

```powershell
python B0-EFI只读驱动\build.py --clean        # 六阶段（142 项宿主单测）
python B0-EFI只读驱动\test\static_checks.py    # AC-B0.4/6/13 静态判据 + 自检（11 项）
python B0-EFI只读驱动\test\qemu_ovmf.py        # ★ 真固件 QEMU+OVMF（31 项，3 轮）
python B0-EFI只读驱动\test\qemu_ovmf.py --debug-driver   # 诊断模式（驱动打推进步骤）
python B0-EFI只读驱动\verify_freeze.py         # 冻结前机械核验（第 4 节待统一代改 meta）
python verify\check_deps.py                    # 依赖权属封口（A~F，不加 --link-smoke）
```

---

## 4. 本包"算通过"的口径（写清楚，免得后来人误读）

1. `AC-B0.1`/`AC-B0.2` 的判据是**固件里**读出来的字节与引导表 `crc32c` 一致
   （`DIAG kernel_crc_match=1` + 固件侧独立复算），**不是**宿主单测里的等价逻辑。
2. `AC-B0.3` 的判据是**差分**：健康轮 `from_secondary=0`、篡改轮 `from_secondary=1` 且
   降级后 `StFS-B0 OK` **仍在**。只看到 `1` 而链路断了，同样算红。
3. `AC-B0.5`（零动态分配）由 `build.py` 阶段 5 的**目标文件符号扫描**给出（`malloc/calloc/realloc/operator new`）；
   本包连 UEFI 的 `AllocatePool` 都没调用（静态卷槽 + 静态文件句柄池）。
4. `AC-B0.6`（无运行期断言 / 所有分支有错误返回）由 `build.py` 阶段 5 的**大小写敏感 `assert` 扫描**
   （注释里出现也算）+ `static_checks.py` 的终止函数扫描给出；"每个分支有返回路径"是人工复核项，
   本文与 README 只声明"已复核"而不做机器证明。
5. `AC-B0.7` 的证据是**两处**：宿主单测（含"把 `ctx.max_depth` 改成 3，4 段即超限"这条**有牙**用例，
   证明深度判据来自包 20 而不是我们写死 16）+ 固件里 `DIAG depth_last_status=-132`。

---

## 5. 已知边界（与 README §5 同源；此处只列**会影响验收结论**的）

| # | 边界 | 对验收的影响 |
| :-: | :--- | :--- |
| 1 | **固件 `ConnectController()` 路径未走通**：真 OVMF 下它调用本驱动 `Supported()` 时第一个参数不是我们传入的控制器句柄（各次调用中恒定），第二个参数恰好是传入的句柄 ⇒ 驱动拿到无效句柄，`HandleProtocol` 判 `EFI_INVALID_PARAMETER(2)`。验收改走**驱动模型的公开调用面**（应用自己调 `EFI_DRIVER_BINDING_PROTOCOL.Supported/Start`，即固件连接逻辑所调用的同一对函数），随后经 SFSP 读文件。两条路径的 `rc` 都打在串口（`DIAG connect_controller_path=unavailable` / `DIAG connect_via=driver_binding`）。**旁证**：同一次启动里 OVMF shell 把 StFS 卷映射成 `FS1:`，说明固件自己的文件系统层用上了我们发布的 SFSP | **不**影响 `AC-B0.1`/`B0.2`/`B0.3` 的判据（判据是"固件装载驱动 + 经协议读出正确字节 + 降级如实上报"），但**登记为待查**：固件自动连接路径的验收留待下一批或协调裁定 |
| 2 | 单卷单槽；不做目录枚举；`Read()` 为"整份剩余"语义；`GetInfo` 时间字段为 0 | 不影响本批 AC（均在 README §5 明列） |
| 3 | 数据盘（`NOT_BOOT_VOLUME`）**收口批前**只做到"显式状态"，固件级未验（原文保留） | **收口批已闭合**：`AC-B0.11` ⇒ **`[x]`**，宿主 + **真固件第 4 轮（数据盘镜像）**双证，见 §9 |

---

## AC 覆盖表（逐条，如实）

| AC | 状态 | 证据 / 说明 |
| :--- | :--- | :--- |
| `AC-B0.1` | `[x]` | 固件里 `sfsp_handles=1` → `LoadImage` + `StartImage` 成功 → `OpenVolume`/`Open`/`GetInfo`/`Read` 读出内核；`DIAG info_attribute=1`（只读）。器具：`test/qemu_ovmf.py` 第 1 轮（12 项断言）；宿主侧等价面 `test_main.c::case_sfsp()` |
| `AC-B0.2` | `[x]` | 固件里独立复算 `kernel_crc32c_computed=0xd474345e` 与引导表字段一致（`kernel_crc_match=1`），且**第 3 轮**篡改载荷后必须红（证明这条不是恒真）。器具：`test/qemu_ovmf.py` 第 1/3 轮；宿主侧 `test_main.c::case_mount_and_stage_one()` |
| `AC-B0.3` | `[x]` | 篡改主总账 1 字节 ⇒ `DIAG from_secondary=1` **且** `StFS-B0 OK` 仍在（降级链在真固件里仍通）。器具：`test/qemu_ovmf.py` 第 2 轮；宿主侧 `test_main.c::case_mount_and_stage_one()`（降级字段进厂商协议） |
| `AC-B0.4` | `[x]` | 调用图：`test/static_checks.py`（实现源**去注释后**无 30/40/50 符号；`link_only`/`includes` 只允许包 20；带自检"代码里出现→红 / 注释里提到→不红"）。阶段一硬约束 = 只经包 20 的固定偏移 + 固定结构 + CRC + 降级 |
| `AC-B0.5` | `[x]` | `build.py` 阶段 5：3 个实现目标文件均**无分配器符号**；实现里连 UEFI `AllocatePool` 也未调用 |
| `AC-B0.6` | `[x]` | `build.py` 阶段 5：实现源/头**无小写 `assert`**（注释里出现也算；编译期断言用 `STFS_STATIC_ASSERT`，大小写口径不误报）；`test/static_checks.py`：无 `abort/exit/_Exit/longjmp/panic`。**人工复核项**："每个分支有返回路径"见 §4 第 4 条 |
| `AC-B0.7` | `[x]` | 17 层结构 ⇒ `DIAG depth_rc=INVALID_PARAMETER` + `DIAG depth_last_status=-132`（内部判据 `STFS_ERR_SAFEPATH_DEPTH_EXCEEDED`）；宿主侧**有牙**用例：`ctx.max_depth=3` 时 4 段即超限（判据来自包 20，不是写死 16）。另：路径遍历全程迭代、无递归 |
| `AC-B0.8` | `[x]` | **收口批（第三批）落地**：判据在 `stfs_efi_boot.c::stfs_b0_boot_handover()`（单实现点，`test/static_checks.py` 机器核；协议入口只转调）。宿主 `test/test_main.c::case_handover`：`target=1` 越界/回退（`target=0`）／`255`（不是阶段）全部 ⇒ `STFS_ERR_INVALID_ARG` 且**阶段/世代一字不动**、`r.previous == r.current` 如实；正片推进 ⇒ `previous=0 → current=1`。固件 `test/qemu_ovmf.py`：`DIAG handover_badtarget_status=-20`、`handover_back_status=-20`、`handover_back_stage=1`、`handover_back_gen=1`。**依赖并未被高估之前的那部分**：真正缺对手方的是"消费侧按新权威方改写"，见 §9 |
| `AC-B0.9` | `[x]` | **落地形态（缺口①裁定）**："EFI 侧缓存"指 **B0 自己的**转发层缓存（开发包 §12.4「阶段二只允许无缓存直读」）—— 本包**根本没有缓存结构体**，且交接**必填** `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE`（缺位 ⇒ 拒收，不是可选位；静态判据 + 自检）。行为证据：宿主 `case_handover` 里 `kernel_reads` 与**假设备实收调用数**互校（1:1，两个独立观察面），且**改夹具背板字节后再读必须看到新值**（带缓存会返回旧字节 ⇒ `buf[0]` 与 CRC 判定两面都红）；固件 `DIAG handover_kernel_reads=2`、`handover_no_cache_read=1`（交接后再读真下设备） |
| `AC-B0.10` | `[x]` | 仅**成功推进**的那次 `volume_gen += 1`；**递增点全仓唯一**（`test/static_checks.py` 机器核 + 自检）。宿主：0 → 1（推进）→ 1（幂等重复）→ 1（回退被拒）→ 2（再推进）；拒收/幂等都不涨。固件：`DIAG handover_volume_gen=1`、`handover_repeat_gen=1`（幂等不涨）、`handover_back_gen=1`。发布面（厂商协议）是**活值**：交接后立刻读到 `boot_stage=1`。**消费侧接线仍未具备**（§9） |
| `AC-B0.11` | `[x]` | **收口批单列**（缺口②裁定：它的依赖只有 `20` + `B0`，原先被高估）。宿主 `test/test_main.c::case_readonly_volume_and_handover`：数据盘交接 ⇒ `STFS_ERR_NOT_BOOT_VOLUME(-62)`、阶段仍 `255`、世代仍 `0`、结果如实回报 `255`；**有牙负对照**：同一调用换到可引导卷上必须**成功**（证明拒收来自卷状态，不是橡皮图章）。固件（第 4 轮 · 数据盘镜像）：`DIAG app_mode=data_disk`、`boot_stage=255`、`handover_data_disk_status=-62`、`data_disk_kernel_open=0x…0e`、`data_disk_boot_api_absent=1`，且**没有** `kernel_crc_match=1` |
| `AC-B0.12` | **未具备** | **依赖 `70`** 的 `defrag` 与 `allow_kernel_file_move` 强制为 0。本批只把不变量写进接口约定（`STFS_B0_ALLOW_KERNEL_FILE_MOVE = 0`，`stfs_efi.h`）与 README §6。**不标 `[x]`** |
| `AC-B0.13` | **未达标（如实登记）** | 口径：自有实现源 + 自有头的**非空非注释行 = 1214**（`stfs_efi.c` 582 / `stfs_efi_driver.c` 239 / `stfs_efi_boot.c` 98 / `stfs_efi.h` 295）；**物理行 = 1591**（源 1165）。⇒ 按"显著小于 1300"的**本义未达标**（只低 7%，且计入头文件即超 1300）⇒ **不标 `[x]`**。下一批收敛方向：`stfs_efi.c` 的协议槽函数表化、把 UEFI 声明压成表驱动、把 `stfs_efi.h` 拆成"协议面/内部面"两个头只保留必要者。器具：`test/static_checks.py`（打印两类数字 + 上界判据） |

> **纪律**：`AC-B0.8`~`B0.12` 的"未具备 + 依赖谁"逐条写明，`AC-B0.13` 的"未达标 + 数字"写明——
> **不假装验过、不静默跳过**（`10-公共约定` 真话三条）。
>
> **收口批（第三批）追加**：上表 `AC-B0.8`~`B0.11` 四行已由"未具备"改为"`[x]` 具备"（落地形态
> 与证据见行内与 §9）。首批写下那四行时的判断**不是错**——它们当时确实没有可验的对手方；
> 收口批的裁定（§9）把"真正缺对手方的部分"与"其实只在 B0 自己手里的判据"**拆开了**，
> 只对后者标 `[x]`。仍未具备的消费侧接线在 §9 逐条列明，**一个字都没混进这四行**。

---

## 6. 变更 / 门禁记录（只追加）

| # | 日期 | 事项 | 触及文件 | 门禁结果 |
| :-- | :--- | :--- | :--- | :--- |
| 1 | 本轮 | 首次冻结（第一批：引导阶段一） | 本包全部交付面（新增） | 六阶段 **142/0**；静态判据 **11/0**；固件 **31/0**（3 轮，含 2 条负对照）；`check_deps.py`（无 `--link-smoke`）A~F PASS |
| 2 | 本轮 | 三个真固件坑的修正（PE 子系统 = 11、SFSP GUID 抄错、`DriverBinding.Supported/Start` 参数个数） | `stfs_efi.h`、`test/qemu_ovmf.py`、`stfs_efi_driver.c` | 修正后固件验收由"`#GP` 0 项通过"变为 **31/0**；细节见 README §4 |
| 3 | 本轮 | 待协调：① meta 加「实现状态」小节（§0.1 #1）；② 提交本包（dev/onsite-1）；③ 跑共享设施 `check_deps.py --link-smoke` / `run_all.py` / `vm_smoke.py`；④ 裁定 §5 #1 是否深挖 | meta 仓文档 / 提交 / 共享设施 | 本条线**未做**（越权或需串行），如实登记 |
| 4 | 本轮（第二批 · 收口） | `AC-B0.12` 落地；`AC-B0.13` 按协调裁定 1 达标 | `test/test_ac12.c`（新增）、`stfs_efi_boot.c`、`stfs_efi.c`、`stfs_efi_driver.c`、`stfs_efi.h`、`build.py`、`test/static_checks.py` | 六阶段 **155/0**；静态 **22/0**；固件 **32/0**；见 §8 |
| 5 | 本轮（第三批 · **收口批**） | `AC-B0.8`~`B0.11` 落地 ⇒ `ac_last` 由 `7` 推到 `11`；**加性**扩展厂商协议面（交接入口 + 三字段）与卷实例三字段；`kernel_reads` 成为"真下设备"的唯一计数点 | `stfs_efi_boot.c`、`stfs_efi.c`、`stfs_efi.h`、`build.py`、`test/test_main.c`、`test/static_checks.py`、`test/uefi_app.c`、`test/qemu_ovmf.py`、`README.md`、`FREEZE.md` | 六阶段 **211/0**；静态 **32/0**；固件 **四轮**（见 §9.5）；`L_impl = 850 ≤ 866`、`L_total = 1180 ≤ 1200` |

---

## 7. 发现的**他包**缺陷（本条线只出证据，不改别包）

| # | 归属 | 缺陷 | 最小复现 | 影响 | 证据 |
| :-: | :--- | :--- | :--- | :--- | :--- |
| 1 | **包 20**（`safepath_uefi_types.h`） | 两个 UEFI 状态码数值与规范不符：`STFS_EFI_TIMEOUT` 低 16 位 = **15**（规范 `EFI_TIMEOUT` = **18**）、`STFS_EFI_MEDIA_CHANGED` = **11**（规范 = **13**）。`STFS_EFI_NO_MEDIA`(12)/`STFS_EFI_NOT_READY`(6) 正确 | 三行 C：`#include "safepath_uefi_types.h"` 后打印这四个宏（本条线实测：`0x800000000000000F` / `0x800000000000000B` / `0x800000000000000C` / `0x8000000000000006`） | `safepath_platform_uefi.c:72` 的 `if (s == STFS_EFI_TIMEOUT)` **永不命中真超时**（真 18 → 落到通用分支 → 报成 `DEVICE_ERROR`）；`:75` 的 `MEDIA_CHANGED` 同理，且真 `EFI_ACCESS_DENIED(15)`/`EFI_VOLUME_FULL(11)` 会被**误判**为超时/换介质。当前 B0 的读路径全成功，故**不在本批 AC 里现形**（与 media 偏移事故同类：字面量不取自规范 ⇒ 只在真固件特定分支才现形） | 本条线探针输出 + 上述两处判据行号；**本条线不改 20**（一包一主）⇒ 请协调裁定是否代改 |

---

## 8. 第二次冻结注记 · 第二批（收口批）：`AC-B0.12` 落地 + `AC-B0.13` 权责审计

> **只追加**：§0 的首次冻结事实（基线提交、`ac_last = 7`、首批证据）一字未改。
> 本节的"当前指针"同样按 §0 第 1 条**不写死哈希**——以父仓 gitlink 为准。
> 本条线按任务单**只提交到 `dev/onsite-18`**（不 push、不合 main、不轮询 CI）。
> **协调代推注记（2026-09-26）**：本条线按任务单不 push；**由协调**复核 `build.py` / `test/static_checks.py`
> 的实测打印后固化提交并推送 `dev/onsite-18`，并把本节整批数字改正为**冻结提交内实测值**（见 §8.2 的数字口径）。

| 项 | 值 |
| :--- | :--- |
| 本次 | **第 2 次冻结注记（第二批 · 收口）**：`AC-B0.12` 落地；`AC-B0.13` 权责审计 + 口径变更请求 |
| 分支 / 提交 | `dev/onsite-18`（本条线只 `git add` 本包自有文件，**不用 `git add -A`**） |
| 新增交付面 | `test/test_ac12.c`（`AC-B0.12` 验收器具）；`stfs_efi_boot.c` 的 `stfs_b0_kernel_lba_move_allowed()`（**加性**新符号） |
| 改动交付面 | `stfs_efi.c` / `stfs_efi_driver.c`（单点化收敛，见 §8.3）；`stfs_efi.h`（**加性**：9 条 UEFI 偏移断言）；`build.py` / `test/static_checks.py`（行数判据两类口径） |
| 验收面 | 六阶段 **155 项 / 0 失败**（含 `AC-B0.12` 正片 + 负对照）；`static_checks.py` **22 项 / 0 失败**；固件 **32 项 / 0 失败**（见 §8.4 的注）；`header_coexist.py` 全 OK；`check_batch_files.py` 全 OK；`check_deps.py` A~F PASS |
| `AC-B0.12` | **`[x]` 具备**（证据见 §8.1） |
| `AC-B0.13` | **`[x]` 达标**（协调裁定 1：双度量 + 上限，见 §8.2） |

### 8.1 `AC-B0.12`：可引导卷上内核文件 LBA 在**任何整理后都不变**（已落地）

| 判据 | 器具（都是真件） | 结果 |
| :--- | :--- | :--- |
| 接口不变量强制为 0 | `STFS_B0_ALLOW_KERNEL_FILE_MOVE` + 只读查询 `stfs_b0_kernel_lba_move_allowed()` | 两处均 `== 0`（**两处都断言**，不只是宏） |
| 正片：整理后 LBA **逐项**相等 | `70` 的真 `stfs_defrag_block()`（**唯一实现点**，本包不自建第二份）+ 共享夹具 `verify/fixtures/stfs_fixture.h` 的 `STFS_FX_KERNEL_LBA` | 3 个内核块逐个整理，`migrated = 0`、`offset_points_to_new = 0`、逐项比对 `3/3` 相等。**最坏输入**：调用方 `allow_kernel_file_move = 1`（请求搬移）仍不迁移 |
| 负对照（**必须能红**） | 关掉 `70` 的闸门：`enforce_kernel_gate = 0` | `migrated = 3/3`、逐项比对**报 3 项不等** ⇒ 正片的"不迁移"不是恒真 |

证据行（`build.py` 输出里逐字出现）：

```
AC-B0.12 PASS (defrag 前后内核文件 LBA 逐项相等：3 项；allow_move=0；负对照 3/3 迁移)
```

**判据为什么有牙（不是自指）**：负对照的期望值不是"本用例自己算出来的量"，而是
**闸门开/关两种输入下 `70` 的真实行为差**——若 `70` 的 `defrag` 变成"永远不迁移"的橡皮图章，
负对照立刻红（它要求 3/3 迁移）。这与 §0 记录的"断言与假 media 同源 ⇒ 自洽却错误"是同一类教训。

### 8.2 `AC-B0.13`：权责审计 + **协调裁定 1（双度量 + 防作弊上限）** ⇒ `[x]`

**先做审计（按 `COORDINATION.md` §5.9 判据 2/5：先判归属，再判实现）**——本包是否重复了别包的职责？

| 规格 §7「代码量基线」的六项 | 唯一实现点 | B0 侧证据 |
| :--- | :--- | :--- |
| 主总账读取 + 校验 | **20** | B0 只调 `stfs_safepath_v1_t` 的入口（`stfs_sp_*`）；`test/static_checks.py` 的 `AC-B0.4` 段机器强制实现源**去注释后**不得出现 30/40/50 符号 |
| 引导文件表解析 | **20** | 同上（`stfs_safe_boot_table_result_t` 由 20 填充） |
| 扇区读写（带超时） | **20** | `link_only` 只列 20 的三个源（`safepath.c` / `safepath_crc32c.c` / `safepath_platform_uefi.c`） |
| 内核文件读取 | **20** | `Read()` 直调 `sp.kernel_read`，不自己算 LBA/长度 |
| 错误处理 | **20**（判据）+ B0（**协议映射**） | B0 只做 `stfs_status_t → EFI_STATUS` 映射（`b0_map_status`），不改判据 |
| 平台包装层 | **20** | `EFI_BLOCK_IO(_MEDIA)` 一个字节都不复制（头文件 §1；media `last_block` 偏移事故的教训） |

**审计结论**：B0 的新增代码里**没有**这六项的第二份实现 ⇒ 高行数**不来自"重复 20/30 的职责"**，
而来自 **B0 第一次引入的 UEFI 协议声明面**（`EFI_SYSTEM_TABLE` / `EFI_BOOT_SERVICES` 子集 /
`EFI_FILE_PROTOCOL` / `EFI_FILE_INFO` / `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` /
`EFI_DRIVER_BINDING_PROTOCOL` / 自己的厂商协议）与**协议适配样板**（14 个 File 成员）。

**实测数字（本批，`build.py` 与 `test/static_checks.py` 都打印）**：

| 口径 | 首批 | 本批 | 判定 |
| :--- | ---: | ---: | :--- |
| **② 主判据** = 实现逻辑行（自有实现源 `.c`） | 918 | **791** | ≤ 866（= 1300 × 2/3）⇒ **通过** |
| **③ 防作弊上限** = 实现源 + 自有头 | 1214 | **1105** | ≤ 1200（裁定 1）⇒ **通过**（余量 95） |
| **① 首批登记口径** = 实现源 + 自有头 < 1300 | 1214 | **1105** | **沿用首批判据，未改** ⇒ 通过 |
| 参考：验收器具（`test/`，**不计入**交付面） | — | 547 | — |

> **数字口径（必修）**：上表"本批"列 = **冻结提交内** `build.py` / `test/static_checks.py` 的**实测打印**：
> `L_impl = 791`（`stfs_efi.c` 542 + `stfs_efi_driver.c` 148 + `stfs_efi_boot.c` 101）、
> `L_total = 1105`（+ `stfs_efi.h` 314）、`L_test = 547`。
> 初稿曾写 783 / 1097 / 502 —— 那是**最后一轮改动之前**的中间数字（本批在写完后仍在补 `test/test_main.c`
> 的正负用例、`static_checks.py` 的第三口径），故按"证据必须与实物一致"**以实测为准改正**；
> 三条判据的**阈值与结论未变**（791 ≤ 866、1105 ≤ 1200、1105 < 1300 全过）。

**裁定 1（协调 · 2026-09-26）：接受"乙"（口径变更），并加一条防作弊上限。三条都判、都打印：**

1. **② 主判据（度量方式）**：`AC-B0.13` 的"新代码量" = **实现逻辑行** = `SPEC.sources`
   （自有 `.c`）的非空非注释行 `L_impl` **≤ 866**（= 1300 × 2/3；"显著小于" ⇒ 至少砍掉 1/3）。
   **依据**：① 规格 §7 原文——"这 1300 行**就是 `20` 包**。EFI 驱动本身是在此之上的一层协议适配，
   因此本包的实际新增代码量应**远小于** 1300 行——**如果明显超出，说明职责没划清**"：
   基线列举的六项**全是实现逻辑**，**不含**"按 UEFI 规范抄下来的声明面"；
   ② `COORDINATION.md` §5.9 判据 5——"代理指标（如行数）**不得取代设计目的**"，
   而本 AC 的设计目的是"**说明职责已划清**"，上面的审计已逐项证明**不重复**；
   ③ §5.9 的 `AC-B0.13` 行给出的框架——"若**不重复** ⇒ 代理指标不成立，改为功能性判据"。
2. **③ 防作弊上限（裁定 1 新增）**：`L_total`（实现源 + 本包自有头）**≤ 1200**。
   它封的正是本包自己点出的漏洞：主判据只数 `.c`，若不封顶就能"把函数体挪进头里"让
   `L_impl` 变小、而固件真正编进去的代码一行没少。它与 `static_checks.py` 的**定性**判据
   "头内无实现"（无 `static inline`、无函数体）成对；**两个阈值都只从 `build.py` 读**（防漂移）。
3. **① 首批登记口径继续保留并判定**（实现源 + 自有头 < 1300，沿用首批判据，**未改**）。
4. **功能性判据（口径的本体，均已机器强制）**：`AC-B0.4`（调用图：实现源去注释后零 30/40/50
   符号；`link_only`/`includes` 白名单 + 双向自检）、头内无实现（`static_checks.py`）、
   `AC-B0.5`（零分配符号扫描）、`AC-B0.3`（真固件降级如实）、`AC-B0.1/2`（真机可引导 + CRC 一致）。
5. **结论**：`AC-B0.13` ⇒ **`[x]`**（三条全过）。`build.py` 打印
   `OK    AC-B0.13 [x] 达标（协调裁定 1：①首批口径 + ②主判据 + ③防作弊上限 三条全过…）`，
   原先的 `PENDING …不标 [x]` 字样**已按裁定移除**。
6. **仍登记为路径（本批未做）**：把 UEFI 声明面**跨包收进包 20**（`safepath_uefi_types.h` 的
   同一所有者）。该动作**要动别包**，按"不要动任何别的包"**本批未做**；它**不再是达标前置条件**，
   仅作为"将来若要进一步压低 ③ 的数字"的可选方向。

### 8.3 本批的**收敛清单**（每删一处：搬去哪了 / 为什么不再需要）

| # | 位置 | 删除/改写的重复 | 为什么不再需要 |
| :-: | :--- | :--- | :--- |
| 1 | `stfs_efi.c` | 14 个 File 成员函数指针在**每个句柄**上重复赋值 ⇒ 单份 `static const k_file_ops` 方法表 | 方法表是**每句柄同一份**的常量；"名字/长度/role 三者只有一个来源" |
| 2 | `stfs_efi.c` | `EFI`/`StFS`/`kernel`/`initrd`/`config` 的**三组 if 链**（名字与长度各写一遍）⇒ `k_dir_name`/`k_dir_len`/`k_leaf_name`/`k_leaf_role` 表 | 路径语法收敛为**一处**；叶子名长度用 `STFS_B0_LEAF_LEN` 单点 |
| 3 | `stfs_efi.c` | 每处失败都写两遍 `note_status(...)` + `return ...` ⇒ `b0_fail(vol, rc, st)` | 失败路径**状态面不留空**由单点保证 |
| 4 | `stfs_efi.c` | `stfs_b0_file_open` 里 `entry` 局部副本 + `found` 标志 ⇒ 直接用 `vol->bt.entries[i]` | 副本与标志是同一事实的第二个观察面 |
| 5 | `stfs_efi_driver.c` | `b0_driver_entry()` 一层**无内容中转** ⇒ 合并进 `EfiMain` | 入口符号只有一个；中转层不携带任何语义 |
| 6 | `stfs_efi_driver.c` | `g_image_handle`（**只赋值、从不读**） | 死状态：留着会让人误以为"镜像句柄被用到了" |
| 7 | `stfs_efi_driver.c` | 诊断脚手架 `-DSTFS_B0_DEBUG=1`（`b0_dbg`/`b0_dbg_hex`/`DBG`/`DBGX` + 调用点，约 55 行） | 默认被 `#if` 编译掉、零运行期成本；它的**全部结论已固化在 README §4**（PE 子系统 = 11、忽略 `RemainingDevicePath`）。**恢复点**：本表 + `git show <首批基线>:B0-EFI只读驱动/stfs_efi_driver.c`；若 §5 边界 #1 要深挖，直接恢复该块 |
| 8 | `stfs_efi.h` | 上一轮曾把 UEFI **占位成员改名**成 `void *r00[7]` 之类 | **本批已还原为具名占位**（`raise_tpl`…）：那是**冻结头的成员名**（且与 `tools/vm/uefi_probe.c` 同名对读），为省几行删掉它属"删既有接口"；**只保留加性的 9 条偏移断言** |
| 9 | `test/static_checks.py` | 上一轮把首批的行数判据**换成**新口径 | **本批恢复为首批判据 + 新增提议口径**：两条都判、都打印；"改口径"这件事**不靠改判据完成**，而走 §8.2 的裁定流程 |

> **加性新增（不是删除）**：`stfs_efi.h` 末尾 9 条 `STFS_STATIC_ASSERT(offsetof(...))`
> ——按 UEFI 2.9 的**规范字面量**锁定 `ConOut`/`BootServices`/`CreateEvent`/`HandleProtocol`/
> `LoadImage`/`StartImage`/`ConnectController`/`LocateHandleBuffer` 等偏移。
> 理由：偏移错只在真固件里现形（README §4 第 1 条、包 20 的 media 事故），
> 原先**没有任何偏移断言**；"声明看起来没问题"不能当核验。

### 8.4 本批的门禁结果（串行，逐条实录）

| 命令 | 结果 |
| :--- | :--- |
| `python B0-EFI只读驱动/build.py` | **全部通过**；宿主单测 **155 项 / 0 失败**（含 `AC-B0.12` 正片 + 负对照）；六阶段全过；打印 `L_impl = 791`、`L_total = 1105`、`L_test = 547` |
| `python B0-EFI只读驱动/test/static_checks.py` | **22 项 / 0 失败**（`AC-B0.4` / `AC-B0.6` / `AC-B0.13` 三类口径 + 自检） |
| `python B0-EFI只读驱动/test/qemu_ovmf.py` | **32 项 / 0 失败**（3 轮，含 2 条有牙负对照）——**一次只起一个 guest**。**注（数字口径）**：首批 §0/§2 记的是 **31 项**、首批 README 记的是 **30 项**，本次实测为 **32 项**；本批**没有改** `test/qemu_ovmf.py` 的断言集（只删了 `--debug-driver` 开关），故以本次实测为准；首批那两处数字**保留原样不动**（§0 只追加、不覆盖） |
| `python verify/header_coexist.py` | 共存矩阵全 `OK`、API 符号遮蔽 **0 处** |
| `python verify/check_batch_files.py --pkg B0-EFI只读驱动 --files <清单>` | 全 OK（清单见 §8.5） |
| `python verify/check_deps.py` | A~F **PASS**（自检 26/26） |
| `verify/run_all.py` / `gate_all.py` / `check_deps.py --link-smoke` / `vm_smoke.py` | **本条线未跑**（任务单明令：`gate_all` 现为 24 步且另一条流在并行；共享设施的链接冒烟由协调串行跑） |

### 8.5 本批 `check_batch_files.py` 的清单（= 本包自有文件全集）

```
--pkg B0-EFI只读驱动 --files stfs_efi.c,stfs_efi.h,stfs_efi_boot.c,stfs_efi_driver.c,build.py,verify_freeze.py,FREEZE.md,README.md,test/test_main.c,test/test_ac12.c,test/static_checks.py,test/qemu_ovmf.py,test/uefi_app.c,test/uefi_link_stubs.c
```

> ⚠️ **该门禁从 worktree 里跑会红，根因是"路径根写死"**：`verify/check_batch_files.py` 里
> `ROOT = Path(r"F:\Workspace\stoa-impl")`——那是**主检出**（其 `HEAD` = `main`），
> 而本批的产物在 worktree `F:\Workspace\stoa-impl-wtB`（`dev/onsite-18`）。
> 实测：`F:\Workspace\stoa-impl\B0-EFI只读驱动\test\test_ac12.c` **不存在**（`Test-Path` = `False`），
> 故门禁报 `FAIL 本批交付物未落盘：缺失 test/test_ac12.c`；其余 13 个文件在 `main` 上早已存在 ⇒ 全 OK。
> **这不等于"交付物没落盘"**：用同一段判据把根指向 worktree 复跑 ⇒ **14/14 全落盘、FAIL = 0**。
> 该门禁应在**批次落到 `main` 之后**复核（或把根参数化）；本条线**不往主检出写任何文件**（避免脏 main 工作树）。

### 8.6 遗留 / 风险（如实登记，不掩盖）

| # | 事项 | 现状 | 归属 |
| :-: | :--- | :--- | :--- |
| 1 | `AC-B0.13` 口径 | **待协调裁定**（§8.2）；裁定前**不标 `[x]`** | 协调 |
| 2 | 诊断脚手架已删（§8.3 #7） | 结论留在 README §4；深挖 §5 边界 #1 前需先恢复 | 本条线已登记；协调定是否深挖 |
| 3 | `GetInfo` 的 `physical_size` 按 **512 B 扇区**向上取整（`STFS_B0_SECTOR_BYTES`） | 与 §5.9 "换算一律按**设备自述**"（包 20 的 `media.block_size`，真机实测 vvfat 报 2048）**取向不一致**；当前只影响 `EFI_FILE_INFO.physical_size` 这个展示字段（无读路径依赖） | **发现项**：本条线**未改**（改动属行为面、需另批证据）；请协调裁定是否归 20 的自述值 |
| 4 | meta 仓 `开发包.md` 的「实现状态」 | 本条线**不自改 meta**（一包一主）；`AC-B0.12` 的 `[x]` 与 `AC-B0.13` 的"待裁定"请统一代改 | 协调 |

---

## 9. 第三次冻结注记 · 第三批（**收口批**）：`AC-B0.8`~`B0.11` 落地

> **只追加**：§0 的首次冻结事实、§8 的第二批事实**一字未改**（§0 只追加了一条指向本节的注记）。
> 本节的"当前指针"同样按 §0 第 1 条**不写死哈希**——以父仓 gitlink 为准。

| 项 | 值 |
| :--- | :--- |
| 本次 | **第 3 次冻结注记（第三批 · 收口批）**：`AC-B0.8`/`.9`/`.10`/`.11` 落地；`ac_last` 由 `7` **推到 `11`** |
| 新增交付面 | 厂商协议的**加性**扩展（`boot_handover` 函数指针 + `kernel_reads` / `authority` / `volume_gen` 三字段）；卷实例三字段；`stfs_b0_kernel_read_pass()`（"真下设备"唯一计数点）；`stfs_b0_info_boot_handover()`（协议入口，只转调）；`test/static_checks.py` 的交接静态面（5 条 + 6 条自检） |
| 改动交付面 | `stfs_efi_boot.c`（交接实现取代 `NOT_SUPPORTED` 占位；内核读改走唯一通道）、`stfs_efi.c`（信息填充/文件读）、`stfs_efi.h`、`build.py`、`test/test_main.c`、`test/uefi_app.c`、`test/qemu_ovmf.py`、`README.md` |
| 验收面 | 六阶段 **211 项 / 0 失败**；`test/static_checks.py` **32 项 / 0 失败**；固件 **57 项 / 0 失败（四轮）**；变异证据 **6 个变异全部打红 + 逐字节还原（SHA256）**；代码量 `L_impl = 850 ≤ 866`、`L_total = 1180 ≤ 1200` |
| `AC-B0.8` / `.9` / `.10` / `.11` | **全部 `[x]` 具备**（证据见 §AC 与 §9.3） |

### 9.1 三个"缺口"的裁定（协调 · 收口批）——为什么原来的"依赖"是**被高估**的

首批把这四条判为"未具备：依赖 `80`（内核侧）+ `A0`（用户态）"。收口批复核后的裁定是：
**这四条 AC 的判据本身全在 B0 自己手里**；真正需要对手方的是**消费侧接线**（§9.6），
两者必须**拆开**——把消费侧接线混进这四条，会让"B0 的状态机是否正确"永远无法验收。

| 缺口 | 首批的说法 | 裁定 | 依据 |
| :--- | :--- | :--- | :--- |
| ① `AC-B0.9` 的"EFI 侧缓存"指谁 | "交接后 EFI 侧缓存整体作废"没有对手方就验不了 | 它指 **B0 自己的转发层缓存**（开发包 §12.4 原文：「阶段二只允许**无缓存直读**」「若 EFI 转发层带自己的元数据缓存…」）。落地形态：本包**没有缓存结构体** + 交接**必填**作废位（缺位拒收）+ **行为证据**（`kernel_reads` 与设备调用 1:1；夹具背板改字节后必须读到新值） | 开发包 §12.4 逐字；`stfs.h` §12 的 `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE` 存在本身说明它属**EFI 侧** |
| ② `AC-B0.11` 的依赖 | 依赖同 `B0.8`~`B0.10`（⇒ 也要 `80`/`A0`） | **高估**。它只要 `20` + `B0`：数据盘 ⇒ `boot_stage == 255`；**引导 API 不参与** ⇒ 交接被显式拒收 `-62`。**单列**，本批落地 | `AC-B0.11` 全文只谈"数据盘场景"与"引导 API 不参与"，没有一个字涉及内核侧/用户态 |
| ③ 作废位是不是可选 | （未讨论） | **不是可选位**：缺 `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE` ⇒ **拒收**（`STFS_ERR_INVALID_ARG`），阶段不动。与 `stfs.h` 里"保留位必须为 1"同一类：把必填语义做成默认通过，等于把不变量交给调用方的自觉 | 若允许默认通过，"缓存整体作废"就无法成为**机器可验的**前提 |

`.8` / `.10` 的落地口径（同属 B0 本地状态机）：`.8` = 只推进 + 值域（`255` 不是阶段）+ 拒收时
`out->previous == out->current` 如实；`.10` = **仅成功推进**的那次 `volume_gen += 1`，
幂等与拒收都不涨，且**递增点全仓唯一**（静态判据）。

### 9.2 规范缺口 / 张力（本批裁定，**登记待追认**）

| # | 事项 | 本批裁定 | 依据 / 为什么要有人拍板 |
| :-: | :--- | :--- | :--- |
| 1 | `out->authority` 在交接后取哪个枚举 | 交给**阶段二** ⇒ `STFS_AUTHORITY_HANDOVER_PENDING (3)`（"移交进行中（窗口内），仍为源侧"）；交给**阶段三** ⇒ `STFS_AUTHORITY_LOCAL (0)`（源侧退出，高级驱动即权威） | `stfs.h` 只给了 4 个枚举值与"仍为源侧"的注释，**没有**给出"交接后取哪个"的映射；`AC-B0.8`~`.11` 都没有要求 `authority`，这是本批**顺手补上的可观测量**，须由规范侧确认或改判 |
| 2 | `volume_gen` 的语义：**卷级一次清空** vs **按主体判定** | 取**按主体判定**：`volume_gen` = **VOLUME 主体**在交接时发布的世代；消费方按**该主体的世代**作废缓存 | `stfs.h` 内部张力：`stfs.h:1412` 写「使**所有**缓存整体失效一次」，而 `stfs.h:447` 写缓存有效性按**主体** `(kind, a, b) + gen` 判定、"**不是**按卷/全局事务号"。本批按后者（它才是判据本体），并把前者读作"VOLUME 这一主体的世代变了 ⇒ 以它为键的缓存全部失效" |
| 3 | 阶段二"移交窗口"没有**超时/回滚**口径 | 本批**只发布** `HANDOVER_PENDING`，不定义窗口如何关闭 | 需要 `80`/`A0` 的对手方才谈得上"窗口卡住怎么办"；登记为未具备（§9.6 #4），不假装已定 |

### 9.3 `AC-B0.8`~`B0.11` 的**有牙**证据（逐条：为什么不是自指）

| AC | 正片 | 负对照（**必须能红**） |
| :--- | :--- | :--- |
| `AC-B0.8` | 推进 `0 → 1` 成功，`previous=0 / current=1`；`target == 当前` 幂等成功 | ① 回退 `1 → 0` ⇒ `-20` 且阶段/世代不动；② `target = 255`（不是阶段）⇒ `-20`；③ 越界 `3` ⇒ `-20`。**固件里同样打这两条** |
| `AC-B0.9` | `kernel_reads` 与**假设备实收调用数**一致（两个**独立**观察面：一个是驱动计数、一个是替身 vtable 的计数）；固件里交接后再读 ⇒ `handover_kernel_reads=2` | 改夹具**背板**字节后再读：必须**看到新字节**（`buf[0] == 背板当前值`）且 CRC 不再匹配。带缓存的实现会返回旧字节 ⇒ 值面与 CRC 面**双双**红。另：缺作废位 ⇒ 拒收（`-20`，宿主 + 固件都打） |
| `AC-B0.10` | `0 → 1`（推进）→ `1`（幂等）→ `1`（回退被拒）→ `2`（再推进）；固件 `handover_volume_gen=1`、`handover_repeat_gen=1`、`handover_back_gen=1` | 幂等重复调用**不涨**（若涨 ⇒ 红）；拒收调用**不涨**（若涨 ⇒ 红）。静态面：全仓只有**一处** `volume_gen +=`（第二个递增点 ⇒ 静态判据红） |
| `AC-B0.11` | 数据盘：`boot_stage=255`、交接 ⇒ `-62`、主机/固件 `Open` 一律 `NOT_FOUND` | **换到可引导卷上，同一段调用必须成功**（宿主）／健康轮 `handover_status=0`（固件）⇒ 证明 `-62` 来自**卷状态**，不是接口恒返回。固件第 4 轮用**真数据盘镜像**（`stfs_image format` 不给 `--kernel`）复验 |

**变异证据（`F:\Workspace\.tools\mutate-b0c.py`，本批新增）**：6 个变异各打红一条判据，
且每个变异还原后**逐字节**一致（SHA256）：

| # | 变异（只改一处） | 被打红的判据 |
| :-: | :--- | :--- |
| M1 | 抽掉 `target < prev` 的推进闸门 | `[FAIL] 回退到 FIRMWARE 被拒绝` |
| M2 | `volume_gen += 1u` → `+= 2u` | `[FAIL] 交接结果发布卷级世代 = 1` |
| M3 | 去掉幂等短路（不再提前返回） | `[FAIL] 幂等不涨世代` |
| M4 | 数据盘判据写反（`0u→1u`、`\|\|→&&`） | `[FAIL] 数据盘交接 ⇒ NOT_BOOT_VOLUME(-62)` |
| M5 | 必填作废位判成可忽略（`&` → `\|`） | `[FAIL] 缺 INVALIDATE_EFI_CACHE ⇒ 拒收` |
| M6 | 在**另一个源**里再加一个 `volume_gen += 1u` | 静态 `FAIL 卷级世代的递增点全仓只有一处` |

### 9.4 实测数字（**冻结提交内**实测，逐字对上）

| 口径 | 第一批 | 第二批 | **第三批（本批）** | 判定 |
| :--- | ---: | ---: | ---: | :--- |
| ② 主判据 `L_impl`（自有实现源 `.c`） | 918 | 791 | **850** | ≤ 866（= 1300 × 2/3）⇒ **通过** |
| ③ 防作弊上限 `L_total`（实现源 + 自有头） | 1214 | 1105 | **1180** | ≤ 1200 ⇒ **通过**（余量 20） |
| ① 首批登记口径（含自有头 < 1300） | 1214 | 1105 | **1180** | 沿用首批判据，未改 ⇒ 通过 |
| 参考：验收器具 `L_test`（**不计入**交付面） | — | 547 | **654** | — |
| 宿主单测 | 142 | 155 | **211** | 0 失败 |
| 静态判据 | 11 | 22 | **32** | 0 失败 |
| 固件（QEMU + OVMF） | 31 | 32 | **57** | 0 失败（**四轮**） |

分文件：`stfs_efi.c` 570 / `stfs_efi_driver.c` 148 / `stfs_efi_boot.c` 132 / `stfs_efi.h` 330。

> **阈值一个字都没改**（`CODE_BUDGET = 866` / `TOTAL_CAP = 1200` / `BASELINE = 1300` 仍是协调裁定 1
> 那一组）。本批新增 59 行实现逻辑后 `L_impl = 850`（余量 16 行）、`L_total = 1180`（余量 20 行），
> **在阈值内**通过——没有因为"装不下"就回头改判据。若下一批还要加，应当先收敛
> （`FREEZE.md` §8.2 第 6 条那条路：把 UEFI 声明面跨包收进 20）。

### 9.5 本批门禁结果（逐条实录）

| 命令 | 结果 |
| :--- | :--- |
| `python B0-EFI只读驱动/build.py` | **全部通过**；宿主单测 **211 项 / 0 失败**；六阶段全过；打印 `L_impl = 850`、`L_total = 1180`、`L_test = 654` |
| `python B0-EFI只读驱动/test/static_checks.py` | **32 项 / 0 失败**（新增交接静态面 5 条 + 6 条自检） |
| `python B0-EFI只读驱动/test/qemu_ovmf.py` | **57 项 / 0 失败**，**四轮**（健康含交接 / 篡改总账 / 篡改载荷 / **数据盘**）；串口日志 `build/vm/run/serial-{healthy,degraded,kernel-corrupt,data-disk}.log`。**一次只起一个 guest** |
| `python .tools/mutate-b0c.py`（协调侧） | **6 个变异全部打红 + 逐字节还原（SHA256）+ 还原后复跑全绿** |
| `verify/gate_all.py`（工作树 + 主检出各一次） | 协调串行跑，见 `COORDINATION.md` §7 |

### 9.6 仍未具备（**消费侧接线**，如实登记，不混进这四条 AC）

| # | 缺什么 | 归属 | 为什么本包做不了 |
| :-: | :--- | :--- | :--- |
| 1 | 谁拿 `out->volume_gen` 去作废 `80` 的热缓存（VOLUME 主体世代与 `stfs_hotpath` 的键如何合并） | `80` | 缓存在 `80`；B0 只**发布**世代 |
| 2 | 谁按 `out->authority == HANDOVER_PENDING` 禁止窗口期内改写元数据、窗口何时关闭 | `A0` + `80` | 改写方是用户态高级驱动 |
| 3 | 保护性关机时把长期稳定区写进引导表/父日志（`AC-70.12` 的 90→70 方向） | `90` + `50` | B0 只读，不写盘 |
| 4 | 阶段二"移交窗口"的**超时/回滚**口径 | 待设计（本批登记） | 需要对手方才能定义"窗口卡住" |

> 这四条**一条都没有**被算进 `AC-B0.8`~`B0.11` 的 `[x]`：`[x]` 只覆盖 §9.3 里逐条列出的判据。

---

## 10. 第四次注记 · **据实回写（W1 批次 · 纯文档）**：`AC-B0.12` 与 `AC-B0.8`~`.11` 的状态对齐

> **只追加**：§0 的首次冻结事实、§8 的第二批事实、§9 的第三批事实**一字未改**。
> 本节的"当前指针"同样按 §0 第 1 条**不写死哈希**——以父仓 gitlink 为准。
> **本批性质**：**纯文档面**（零代码、零构建、零闸门、零提交）；只把"同一事实两处相反"的记录
> **据实对齐**，**不新增断言、不改判标准、不动任何阈值**。
> **纪律**：本节只**追加**；被指出的旧行（§0、§AC、§8.6）**原文保留**，继续作为各批次的对比基准。

### 10.1 §I 两条"未证实"的只读核实结论（I1、I4）

| # | 位置（旧行，**原文保留**） | 旧行要点 | **据实读法（现行）** | 证据（可指认） |
| :-- | :--- | :--- | :--- | :--- |
| **I1** | `FREEZE.md:191`（§AC 覆盖表） | `AC-B0.12` \| **未具备** \| 依赖 `70` 的 `defrag`…**不标 `[x]`** | **首批快照**。`AC-B0.12` **已具备 ⇒ `[x]`** | 本文件 §8 表行 `:239`（`AC-B0.12` = **`[x]` 具备**）；§8.1 `:242-258`（真 `70` `defrag` 逐项比对 + 有牙负对照）；meta `StFS开发包/B0-EFI只读驱动/开发包.md:234`（`[x]`） |
| **I4** | `FREEZE.md:8-9`（§0 本批范围） | `AC-B0.8`~`.11`（依赖未开工的 `80`/`A0`）与 `AC-B0.12`（依赖未开工的 `70`）为**未具备** | **首批快照**（§0 已有一条追加注记 `:40-42` 指向 §9） | 本文件 §9 表行 `:387`（`AC-B0.8` / `.9` / `.10` / `.11` = **全部 `[x]` 具备**）；§9.3 `:413-420`（逐条有牙证据 + 变异 M1~M6）；meta `B0-开发包.md:313-316`（四条全 `[x]`） |
| **I4** | `FREEZE.md:194`（§AC 表纪律行） | "`AC-B0.8`~`B0.12` 的'未具备 + 依赖谁'逐条写明" | 该行的**登记义务**仍成立；但"未具备"的**事实**已被 §9 / §8 取代（§AC 表内已有 `:197-200` 的收口批追加注记覆盖 `.8`~`.11`；`.12` 由本节覆盖） | 同上；`FREEZE.md:197-200` |

> **一句话**：`AC-B0.8`~`B0.11` 与 `AC-B0.12` 的 `[x]` **不是本节新判的**——它们分别由 §9（第三批）
> 与 §8（第二批）落地并留有有牙证据；本节只把 §0 / §AC 的**首批快照行**指认清楚。

### 10.2 E1：B0 的"待追认 / 请统一代改"表述 —— 逐条对齐（**据实，不自行改判**）

| # | 位置（旧行，**原文保留**） | 旧行要点 | **现状（据实）** | 证据（可指认） |
| :-- | :--- | :--- | :--- | :--- |
| 1 | `FREEZE.md:372`（§8.6 #4） | "本条线**不自改 meta**（一包一主）；`AC-B0.12` 的 `[x]` 与 `AC-B0.13` 的'待裁定'**请统一代改**" | **该请求已闭环**：meta 已由**统一代改落笔** —— `AC-B0.12` = `[x]`、`AC-B0.13` = `[x]`（并写明裁定 1 的三条口径） | meta `StFS开发包/B0-EFI只读驱动/开发包.md:223-235`（"第二批 · 收口批 · **统一代改**"节；`:234` = `.12`、`:235` = `.13`） |
| 2 | `FREEZE.md:369`（§8.6 #1） | "`AC-B0.13` 口径 \| **待协调裁定**（§8.2）；裁定前**不标 `[x]`**" | **已裁定**：§8.2 **裁定 1**（协调 · 2026-09-26）⇒ `AC-B0.13` = **`[x]` 达标**（三条判据全过）。该行是**裁定之前**的快照 | 本文件 §8.2 `:294-314`（裁定 1 三条 + `:312` 结论）；`:240`（表行 `[x]` 达标）；`:280-292`（本批实测 `L_impl=791` / `L_total=1105`）；meta `:235` |
| 3 | `FREEZE.md:192`（§AC 覆盖表） | `AC-B0.13` \| **未达标（如实登记）** \| …非空非注释行 = **1214**…**不标 `[x]`** | **首批快照**：裁定 1 之后 = `[x]`（首批数字与理由**保留为对比基准**，阈值**一个字未改**） | 本文件 §8.2 `:282-284`（首批 1214 → 本批 1105 的对照表）；`:294-314`；meta `:235` |
| 4 | `FREEZE.md:405-411`（§9.2 三条规范缺口/张力） | 三条"**登记待追认**"：#1 `authority` 映射、#2 `volume_gen` 语义、#3 阶段二移交窗口超时/回滚 | **#1 / #2 仍为"待追认"**（规范侧**未拍板**，不得当成已确认）；**#3 仍为"未具备"**（需 `80`/`A0` 对手方） | meta `B0-开发包.md:322`（"**待追认**：`authority` 的交接后映射；`volume_gen` 的语义张力"）；`:321`（"仍未具备：…阶段二'移交窗口'的超时/回滚口径"）；本文件 §9.6 #4 `:470` |

> **`AC-B0.13` 的措辞（按实测写清，**不自行改判**）**：现行事实是"**§8.2 裁定 1 ⇒ `[x]` 达标**"，
> 而 §8.6 #1 / #4 仍留着"待协调裁定 / 请统一代改"的**裁定前措辞**。
> 本节只据实记录这一差异，**判据阈值（866 / 1200 / 1300）与结论一个字未动**；
> §8.6 #1 / #4 的措辞是否统一改写 —— **措辞待协调确认**。

### 10.3 跨包引用的核对（**本包文档不承载 I2 / I3**）

| # | 事项 | 实测 | 处置 |
| :-- | :--- | :--- | :--- |
| **I2** | `AC-D0.24` / `.25` 的落地状态（D0 层） | 本包 `FREEZE.md` / `README.md` 的**既有内容**不引用 `AC-D0.*`（本节 §10.3 是本包唯一提到它的地方）；代码里 `D0` 只出现在"**宿主链接闭包**"语境（`stfs_efi.c:20`、`test/static_checks.py:242`），**不是** D0 的 AC 状态声明 | **不在本包写面内**，由 `D0-卷与分区管理/**`（W4）回写。核实结论供协调参考：`.24` **已落地**（`D0-卷与分区管理/d0_format.{h,c}` 存在；`D0-卷与分区管理/build.py:166` 的 `AC_REGISTRY` 含 `AC-D0.24`），**`.25` 只剩真机**（其机器判据在 `verify/vm_smoke.py`，`D0-卷与分区管理/build.py:24-25` / `:118-119` / `:512` 自述**不进** `AC_REGISTRY`）⇒ 属**外部条件** |
| **I3** | `AC-50.8` / `.10` / `.11` 的落地状态（50 层） | 本包文档**不引用**上述三条 AC（§9.6 #3 `:469` 提到 `90` + `50`，那是**依赖声明**、不是 50 的 AC 状态声明） | **不在本包写面内**，由 `50-日志体系与恢复/**`（W3）回写。核实结论供协调参考：三条**均已落地**（`50-日志体系与恢复/build.py:112` `ac_last=11`；`checkpoint.c` / `recover_shard.c` 均存在） |

### 10.4 本节**没做**的事（边界，逐条声明）

1. **未改 §0~§6 任何既有行**、未删任何断言、未改任何阈值与判据；被指出的旧行**原文保留**。
2. **未碰 meta 仓**（`StFS开发包/**`）：§8.6 #4 请求的 meta 代改**已由协调落笔**（见 §10.2 第 1 行），本条线无需再动。
3. **未碰** `B0-EFI只读驱动/**` 之外的任何文件；**未碰**在飞面（`70-文件块与分配/**`、`30-存储抽象层/**`、`tools/**`、`verify/wired-baseline.txt`）。
4. **未构建、未跑闸门、未提交、未推送**。

### 10.5 仍留给他人的（**不私了**）

| # | 事项 | 归属 | 为什么不在本包 |
| :-- | :--- | :--- | :--- |
| 1 | 根 `README.md:35` 的 B0 行仍写 `AC-B0.8`~`.11` **未具备**（首批快照） | 根仓文档所有者 / 协调 | 该文件**不在** `B0-EFI只读驱动/**` 写面内 ⇒ 本条线**未改**，仅登记 |
| 2 | `AC-B0.13` 的措辞统一（§8.6 #1 / #4 的"待裁定 / 请统一代改"字样） | 协调（措辞） | 涉及判据措辞的对外口径，按 §10.2 注记**待协调确认** |
| 3 | §9.2 #1 `authority` 映射、#2 `volume_gen` 语义 —— **仍为待追认** | 规范侧（维护者 / 协调） | 需规范侧拍板，本条线**不得**自行确认 |
| 4 | §9.2 #3 阶段二移交窗口的超时 / 回滚口径 —— **仍为未具备** | 待设计（需 `80` / `A0` 对手方） | 对手方未具备，无法定义"窗口卡住" |
| 5 | `AC-B0.12` 的 `[x]` 在 meta 已落笔（`:234`），而 §AC 表 `:191` 的首批快照行仍写"未具备" | 协调（是否就地加注） | 按"`FREEZE.md` 只追加新节、不改既有节"纪律，本条线**未就地改写** `:191`；口径见 §10.1 |

---

## 附：批 B7 收口——卷信息里的根日志区宽化（只追加，2026-10-24）

| 面 | 旧 → 新 | 位置 |
| :--- | :--- | :--- |
| 卷信息 `root_log_cluster` | `uint32_t` → `stfs_cluster_t`（u64） | `stfs_efi.h` `stfs_b0_volume_info_t` |

- **为什么是"最小必要面"**：只读驱动经总账自述取根日志区；盘上该字段已随包 20/40 宽到 u64，
  若驱动侧仍用 u32，**高簇号会静默截断 ⇒ 读错对象**（B3 方案点名的"误读而非拒读"）。
- `cluster_size` 保持 `uint32_t`（尺寸域，设计裁定「地址 u64 / 计数 u32」）；其余字段未动。
- **ABI/尺寸**：`stfs_b0_volume_info_t` 的 `struct_size` 随宽度变化 ⇒ 消费方（固件验收应用）
  按 `struct_size` 判定可用长度，本批未改 `info_version`（仍 1）。`uefi_app.c` 的
  `vinfo->struct_size != sizeof(...)` 判据**自动跟随**，无需人肉填数。
- **旧卷不再保证可读**：盘上总账由 B7 宽化 ⇒ 旧宽度卷在只读驱动侧同样按"宽度不符"如实拒绝
  （读为不支持的卷，不退化成空目录）。

**实测**：`B0/build.py` 全部通过；`B0/verify_freeze.py` 全部通过。

---

## 11. 第五次注记 · **表面收窄**：12 条驱动内部 helper 挪出公开头（2026-11-13）

**为什么做**：`verify/header_surface.py` 的 C 判据（公开头函数 · 仅包内引用）在 B0 名下挂了 31 条。
逐条裁定后的结论是：**B0 的对外面不是函数库，是 EFI 协议表** —— 其中 19 条是固件经协议表调用的 ABI，
另 12 条是真 helper，声明留在公开头里属于**可见性错了**（不是「暂时没人用」）。本批只收窄后者。

### 11.1 搬了什么（符号 / 原位置 / 新位置 / 理由）

| 符号 | 原位置 | 新位置 | 理由（为什么不该在公开头） |
| :--- | :--- | :--- | :--- |
| `stfs_b0_volume_attach` / `_detach` / `_mount` / `_info_fill` / `_note_status` / `_release_files` | `stfs_efi.h` | `stfs_efi_internal.h` | 卷生命周期 helper：只被 `stfs_b0_driver_supported` / `_start` / `_stop` 与包内文件路径调用，固件看不到 |
| `stfs_b0_path_resolve` | `stfs_efi.h` | `stfs_efi_internal.h` | 纯函数，唯一非测试调用点是 `stfs_b0_file_open`；宿主单测也用它 ⇒ 需跨 TU 但不需要对外 |
| `stfs_b0_boot_stage_one` | `stfs_efi.h` | `stfs_efi_internal.h` | 唯一调用点是 `stfs_b0_driver_start` |
| `stfs_b0_boot_handover` | `stfs_efi.h` | `stfs_efi_internal.h` | 消费者是同包的厂商协议入口（`stfs_b0_info_boot_handover`）；固件经协议看到的是**那个入口**，不是它 |
| `stfs_b0_kernel_read_pass` | `stfs_efi.h` | `stfs_efi_internal.h` | 包内唯一计数点（AC-B0.9），调用点在 `stfs_efi.c` / `stfs_efi_boot.c` |
| `stfs_b0_driver_install` / `_uninstall` | `stfs_efi.h` | `stfs_efi_internal.h` | 协议安装/卸载是包内实现；固件经 DriverBinding 协议看到的是 `supported` / `start` / `stop` |

**留在公开头的 19 条协议面一条没动**：`EFI_FILE_PROTOCOL` 14 + `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL` 1 + 厂商协议 1 + `EFI_DRIVER_BINDING_PROTOCOL` 3。

### 11.2 一处**自纠**（原裁定说错了一条）

`15-C债务裁定-drv-linux.md` 里我把 `stfs_b0_volume_release_files` 判成「唯一调用点在同文件 ⇒ 可收成 `static`」。
**实测推翻**：宿主单测 `test/test_main.c` 直接调它做清理（定义在 `stfs_efi.c`、调用在另一个 TU）⇒ 收 `static` 会链接失败。
故它**留在内部头**（不是 `static`）。⇒ 12 条**全部**在 `stfs_efi_internal.h` 里，一条没少。

### 11.3 举证命令（照抄可复现）

```sh
cd B0-EFI只读驱动
# ① 12 条 helper 已不在公开头（应无输出）
for s in stfs_b0_boot_handover stfs_b0_boot_stage_one stfs_b0_driver_install stfs_b0_driver_uninstall \
         stfs_b0_kernel_read_pass stfs_b0_path_resolve stfs_b0_volume_attach stfs_b0_volume_detach \
         stfs_b0_volume_info_fill stfs_b0_volume_mount stfs_b0_volume_note_status stfs_b0_volume_release_files; do
  grep -n "$s" stfs_efi.h; done
# ② 12 条逐条在内部头（各 1 处声明）
grep -cE '^(stfs_status_t|stfs_efi_status_t|void) stfs_b0_' stfs_efi_internal.h   # 期望 12（本机实测 12）
# ③ 协议面没被误伤：这几个数挪前挪后必须相等
for pat in k_file_ops k_guid_ install_protocol_interface uninstall_protocol_interface g_binding; do
  echo "$pat=$(cat *.c *.h test/*.c | grep -o "$pat" | wc -l)"; done
```

### 11.4 实测（本机 zig，2026-11-13）

| 判据 | 实测 |
| :--- | :--- |
| 公开头里的 12 条 helper 名 | **0 处**（`grep` 逐条核过） |
| 内部头里的 12 条声明 | **12/12**（各 1 处） |
| 公开头剩余函数声明 | **22 条** = 19 条协议面 + 3 条已登记 `verify/wired-baseline.txt`（`boot_load_kernel` / `boot_stage` / `kernel_lba_move_allowed`） |
| 协议面引用数（before → after） | `k_file_ops` 2→2、`k_guid_` 27→27、`install_protocol_interface` 10→10、`uninstall_protocol_interface` 4→4、`g_binding` 11→11 |
| 主机目标编译（C11 -Wall -Wextra -Werror） | 3/3 源 rc=0 |
| UEFI freestanding 编译（`-target x86_64-uefi -ffreestanding`） | 3/3 源 rc=0 |
| 宿主单测 | **211 项通过 / 0 失败**（与改动前逐项相同） |
| `test/static_checks.py` | **37 项通过 / 0 失败** |
| AC-B0.13 代码量 | `L_impl` **850 → 853**（≤866）、`L_total` **1182 → 1195**（≤1200） |

**代码量账（用 `build.py` 自己的 `_code_lines` 量的，不是手算）**：

| 项 | before | after | 差 |
| :--- | ---: | ---: | :--- |
| `L_impl`（3 个实现源） | 850 | 853 | **+3**（每个源多一行 `#include "stfs_efi_internal.h"`） |
| 自有头 | 332（`stfs_efi.h`） | 342（`stfs_efi.h` 311 + `stfs_efi_internal.h` 31） | **+10** = −21（移出）+31（新头） |
| `L_total` | 1182 | **1195** | **+13**（上限 1200 ⇒ 余量 18 → **5**） |

⚠️ **留给协调的一条**：`L_total` 只剩 **5 行**余量 ⇒ **下一批再加任何 helper 都会顶破 AC-B0.13**。
本批的 +13 里，10 行是新头自身的成本（守卫 3 + `#include` 1 + `extern "C"` 3 + 12 条声明之间的必要换行差），3 行是三个源各加一条 include。
要腾地方有两条（都属协调裁定，本批不自行决定）：① 放宽 `TOTAL_CAP`；② 先把内部头的 `extern "C"` 守卫去掉（本包无 C++ 消费者，可省 3 行）并压掉多余空行。

