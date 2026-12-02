# B0 · EFI 只读驱动（实现说明）

> **规范**：meta 仓 `StFS开发包/B0-EFI只读驱动/开发包.md`（+ `10-公共约定` §12/§13/§14/**§15**）。
> **冻结记录**：同目录 [`FREEZE.md`](FREEZE.md)（`§0 冻结次序` 是第一节）。
> **本批范围（第三批 · 收口批）**：`AC-B0.8` / `.9` / `.10` / `.11` **落地**——阶段交接的
> 三条判据（只允许推进 / 交接后无缓存直读 / 卷级世代只涨一次）＋"数据盘不参与引导 API"；
> `build.py` 的 `ac_last` 由 `7` 推到 `11`（**下一批落地就把区间往前推**，不是把没做的标 `[x]`）。
> 三条"依赖被高估"的缺口裁定、以及**仍未具备**的**消费侧接线**见 `FREEZE.md` §9。
> 前两批：`AC-B0.1`~`AC-B0.7`（第一批 · 引导阶段一）、`AC-B0.12` + `AC-B0.13`（第二批 · 收口）。

---

## 1. 这个包是什么

在 **UEFI 固件**里发布 `EFI_SIMPLE_FILE_SYSTEM_PROTOCOL`（**只读**），把设计稿 §12.2 的
复用链「**主总账 → 引导文件表 → 内核文件**」暴露成普通文件读取：

| 协议函数 | 映射 | 实现位置 |
| :--- | :--- | :--- |
| `OpenVolume()` | 认卷（`ledger_parse`）+ 根句柄 | `stfs_efi.c` |
| `Open()` | 只读路径解析（深度 ≤ `STFS_SAFEPATH_MAX_DEPTH`）→ 按 `entry.role` 找文件 | `stfs_efi.c` |
| `Read()` | `kernel_read`（**不截断**：缓冲不足报错） | `stfs_efi.c` |
| `GetInfo()` | 从引导表条目给尺寸/属性（零分配） | `stfs_efi.c` |
| `Close()` / `GetPosition()` / `SetPosition()` / `Flush()` | 句柄状态 | `stfs_efi.c` |
| `Write()` / `SetInfo()` / `Delete()` / `OpenEx`~`FlushEx` | `WRITE_PROTECTED` / `UNSUPPORTED`（只读驱动） | `stfs_efi.c` |
| 驱动入口 + `EFI_DRIVER_BINDING_PROTOCOL` + 协议安装 | `Supported` / `Start` / `Stop` | `stfs_efi_driver.c` |
| 阶段机（**阶段一 + 阶段二/三交接**） | 总账 → 引导表 → 内核条目；交接 = 只推进 + 必填作废位 + 世代只涨一次 + 数据盘不参与 | `stfs_efi_boot.c` |

**两条边界（机器强制的，不是建议）**：

1. **不重写包 20 的解析**。认卷/引导表/内核读全部经 `stfs_sp_get_safepath_v1()` 拿到的
   入口表；深度判据调 `stfs_sp_check_depth()`。`link_only` 也只列包 20 的源
   （`verify/check_deps.py` 的 A/B/F 段机器强制；规则重复会被判红）。
2. **不自抄 UEFI 结构体**。`EFI_BLOCK_IO_PROTOCOL` / `EFI_BLOCK_IO_MEDIA` 一律取自包 20 的
   `safepath_uefi_types.h`；本包的头只声明 **20 未提供**的 UEFI 面（SFSP / File / FileInfo /
   DriverBinding / BootServices 子集）与自己的厂商协议。理由见该头文件开头（`last_block`
   偏移 20 vs 24 那次事故：**自抄一份 = 重犯一次**）。

---

## 2. 厂商协议：`from_secondary` 的可观测面

SFSP 里没有地方放总账字段，而"固件侧如实上报降级"必须**在固件里可观测**（`AC-B0.3`），
所以驱动在**同一个控制器句柄**上额外发布一个协议：

| 项 | 值 |
| :--- | :--- |
| GUID 宏 | `STFS_B0_GUID_VOLUME_INFO_INIT`（`stfs_efi.h`，唯一文本定义点） |
| 接口 | `stfs_b0_volume_info_t`（`struct_size` / `info_version` / `from_secondary` / `boot_stage` / `volume_bootable` / 引导表条目数 / 总账三地址 / 内核 LBA+size+CRC / **`last_status`** / **`boot_handover` 函数指针** / **`kernel_reads`** / **`authority`** / **`volume_gen`**） |
| 取值方式 | `HandleProtocol(controller, &guid_volume_info, &p)`；`p` 指向驱动内的**活结构**，故 `last_status` / `kernel_reads` / `boot_stage` / `authority` / `volume_gen` 都随每次操作更新 |
| 加性扩展（第三批） | 四个新成员**一律追加在末尾**：既有字段的偏移与语义一字未改，`info_version` 保持 1。`boot_handover` 的存在是**必需的**——固件验收应用经 `LoadImage`/`StartImage` 装载驱动镜像，**没有**驱动内部函数的链接面；交接若只留一个 C 符号，真固件里就永远不实例化（"阶段二"只剩一句注释） |

`last_status` 是**唯一**能观测"SFSP 没有对应状态码"的内部判据的窗口——
例如深度超限：SFSP 只能回 `EFI_INVALID_PARAMETER`，而 `last_status == -132`
（`STFS_ERR_SAFEPATH_DEPTH_EXCEEDED`）才是判据本体（`AC-B0.7`）。

---

## 3. 验收器具（三条，各带牙齿）

```powershell
python B0-EFI只读驱动\build.py --clean          # 六阶段：211 项宿主单测 + AC-B0.12 / 0 失败 + UEFI + 交叉 + 扫描 + 双编译
python B0-EFI只读驱动\test\static_checks.py     # AC-B0.4/6/13 + 交接静态面（32 项 / 0 失败，含自检）
python B0-EFI只读驱动\test\qemu_ovmf.py         # ★ 真固件：QEMU+OVMF，标记式（57 项 / 0 失败，4 轮）
```

**固件验收怎么跑**（产物全部在 `build/vm/` 下，**不写共享目录**）：

1. `zig cc -target x86_64-uefi` 出两个 PE：`BOOTX64.EFI`（验收应用）+ `stfs_efi_driver.efi`（驱动）；
2. 用共享工具 `tools/stfs_image format` 造真 128 MiB StFS 镜像（含引导表 + 1536 B 内核文件）；
3. QEMU（q35 + TCG）+ OVMF：VVFAT 盘放两个 `.efi`，StFS 镜像作第二块裸盘；
4. 应用经 SFSP 读出驱动镜像 → **`LoadImage` + `StartImage`**（与固件装载任何驱动同路径）
   → 连接（见 §5 已知边界）→ 经 `OpenVolume`/`Open`/`GetInfo`/`Read` 读内核 →
   固件里**独立复算 CRC32C** 与引导表字段比对 → 打标记。

**四轮判据**（`StFS-B0 OK` / `StFS-B0 FAIL <原因>`；**QEMU 退出码不参与判定**）：

| 轮 | 手段 | 必须观测到 | 这就是"为什么会红" |
| :--- | :--- | :--- | :--- |
| 1 健康卷 | 直接跑 | `StFS-B0 OK`、`from_secondary=0`、`kernel_crc_match=1`、短缓冲被拒、17 层被拒、缺席角色不可读、写模式被拒；**并实例化阶段交接**：缺标志位/目标越界/回退全被拒（`handover_noflag_status=-20`、`handover_badtarget_status=-20`、`handover_back_status=-20`）、推进后 `handover_volume_gen=1`、幂等 `handover_repeat_gen=1`、交接后再读 `handover_kernel_reads=2` | 任一环节停住 ⇒ 没有 `OK` 标记 ⇒ 红 |
| 2 降级 | 篡改**主总账** 1 字节 | `from_secondary=1` **且** 仍有 `StFS-B0 OK`（降级链在真固件里仍通） | 若驱动没如实上报 ⇒ `from_secondary=0` ⇒ 红；若降级链断了 ⇒ 没有 `OK` ⇒ 红 |
| 3 载荷篡改 | 重造镜像后改**内核载荷** 1 字节 | `StFS-B0 FAIL` + `kernel_read=0x...0a`（`VOLUME_CORRUPTED`，来自 20 的 CRC 校验）+ **不出现** `OK` | 若 CRC 判据是橡皮图章 ⇒ 仍 `OK` ⇒ 红 |
| 4 数据盘 | 用 `stfs_image format`（**不给** `--kernel`）造无内核条目的卷 | `app_mode=data_disk`、`boot_stage=255`、`handover_data_disk_status=-62`、`data_disk_kernel_open=0x…0e`、`data_disk_boot_api_absent=1`，且**没有** `kernel_crc_match=1` | 若数据盘被当成可引导卷 ⇒ 交接成功（不是 `-62`）或内核可读 ⇒ 红 |

> 第 3 轮是**第 1 轮**的对照（证明 `kernel_crc_match=1` 不是恒真）；
> 第 4 轮是**第 1 轮交接面**的对照（证明 `handover_status=0` 不是恒真：换数据盘就必须是 `-62`）。

---

## 4. 踩过的三个坑（都只在真固件里现形，全部已修）

1. **PE 子系统必须显式声明为 `EFI boot service driver`（11）**
   `zig cc -target x86_64-uefi` 默认产出 subsystem = **10（EFI_APPLICATION）**。
   固件据此把镜像当"应用"⇒ `StartImage` 一返回就**卸载它**，而它安装的
   `EFI_DRIVER_BINDING_PROTOCOL` 还留在句柄库里 ⇒ 之后 `ConnectController` 读到**已释放内存**
   （OVMF 用 `0xAF` 填充释放池）⇒ `#GP`，`RIP = 0xAFAFAFAFAFAFAFAF`。
   **现场特征**：我们驱动的 `Supported()` 一次都没被调用（串口无任何驱动侧输出）。
   修法：链接时加 `-Wl,--subsystem,efi_boot_service_driver`（`test/qemu_ovmf.py` 已固化）。
2. **`EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID` 抄错一位**
   误写成 `0x0964e5b2`（正确值 **`0x964e5b22`**，与 BlockIo `0x964e5b21` 同尾、Data1 恰为 +1）。
   后果：固件里 `locate_handle_buffer` 找不到任何 SFSP 卷 ⇒ 应用直接
   `FAIL locate_sfsp_handles`。**GUID 不许凭记忆写**——与包 20 的 media 偏移事故同一类。
3. **`EFI_DRIVER_BINDING_PROTOCOL.Supported/Start` 只有两个参数**
   （`ControllerHandle`, `RemainingDevicePath`）。本包第一版多写了一个"remaining interface"，
   固件只传两个 ⇒ 第三个寄存器是垃圾值。已按规范改正，并在头文件里写明形状。
   另外：**`RemainingDevicePath` 必须忽略**——真固件即使 `ConnectController(...NULL)`，
   也会把控制器设备路径末节点传进来；若据此拒绝，驱动永远连不上。

> **诊断脚手架的现状（第二批收口）**：批 1 曾有一个编译期开关 `-DSTFS_B0_DEBUG=1`
> （配 `test/qemu_ovmf.py --debug-driver`），把 `Supported()`/`Start()` 的推进步骤打到串口
> ——上面第 1、3 条就是靠它定位的。收口批按 `AC-B0.13` 的代码量收敛把它从驱动里删掉
> （约 55 行；它默认被 `#if` 编译掉、零运行期成本，**结论已全部固化在本节**）。
> 若 `§5 已知边界 #1`（固件自动连接路径）要深挖，恢复点与理由见 `FREEZE.md` §8。

---

## 5. 已知边界（如实登记，不掩盖）

| # | 边界 | 现状 / 影响 | 归属 |
| :-: | :--- | :--- | :--- |
| 1 | **固件 `ConnectController()` 路径未走通** | 真 OVMF 下该调用进入本驱动 `Supported()` 时，第一个参数不是我们传入的控制器句柄（多次调用中恒定），第二个参数恰好是传入的句柄 ⇒ 我们拿到无效句柄，`HandleProtocol` 判 `EFI_INVALID_PARAMETER(2)`。**验收因此走驱动模型的公开调用面**：应用自己遍历 `EFI_DRIVER_BINDING_PROTOCOL` 调 `Supported()`/`Start()`（固件连接逻辑调用的就是这两个函数），随后经 SFSP 读文件；两条路径的 `rc` 都打在串口（`DIAG connect_controller_path=unavailable` / `DIAG connect_via=driver_binding`）。**旁证**：同一次启动里 OVMF 的 shell 把 StFS 卷映射成了 `FS1:`，说明固件自己的文件系统层确实用上了我们发布的 SFSP | 待查（本批只出证据） |
| 2 | **单卷单槽** | 第二个 StFS 卷的 `Start` 返回 `EFI_OUT_OF_RESOURCES`（静态卷槽，零分配） | 第二批（多卷） |
| 3 | **`Read()` 是"整份剩余"语义** | `kernel_read` 只支持整份读 ⇒ 缓冲必须容下剩余全部字节，否则 `EFI_BAD_BUFFER_SIZE`（**不截断**，与 20 同口径）；这与 UEFI"流式短读"惯例不同，是**显式取舍** | 第二批（若需分段，得在 20 侧加分段读入口） |
| 4 | **不做目录枚举** | 只有根目录句柄；`\EFI` / `\EFI\StFS` 可出现在路径里但不可单独打开；文件名按 `role` 映射（`kernel`/`initrd`/`config`，大小写不敏感） | 需要时再扩（要 40 的目录对象） |
| 5 | **`GetInfo` 时间字段为 0** | 引导文件表没有时间语义 ⇒ 不伪造时间戳 | 保持 |
| 6 | **数据盘场景：显式状态 + 引导 API 不参与** | 无引导表的卷 ⇒ `boot_stage = 255 (NOT_BOOT_VOLUME)`、`volume_bootable = 0`、`Open` 一律 `NOT_FOUND`；**收口批已闭合**：交接被**显式**拒收（`STFS_ERR_NOT_BOOT_VOLUME(-62)`），宿主 + **真固件第 4 轮**双证（`AC-B0.11`） | 已闭合 |
| 7 | **阶段二/三交接：本包侧已落地** | 交接实现为"只推进 + 必填作废位 + 世代只涨一次 + 数据盘不参与"；`AC-B0.8`~`B0.11` ⇒ `[x]`。**仍未具备的是消费侧接线**（谁拿发布的世代去作废缓存、谁按 `authority` 改写、谁把长期稳定区写进引导表/父日志）—— 逐条见 `FREEZE.md` §9.6 | 本包侧已闭合；消费侧待 `80`/`A0`/`90`+`50` |

---

## 6. 不变量（接口约定，验收待后续包）

- **INV-6（内核文件豁免物理迁移）**：可引导卷上，引导文件表所指文件**不得**被物理迁移；
  `70` 的 `defrag` 必须把 `allow_kernel_file_move` 在可引导卷上**强制为 0**。
  接口约定 = `STFS_B0_ALLOW_KERNEL_FILE_MOVE = 0` + 只读查询 `stfs_b0_kernel_lba_move_allowed()`
  （`stfs_efi.h` / `stfs_efi_boot.c`，恒 0）。`70` 已完成 ⇒ **`AC-B0.12` 已落地**：
  `test/test_ac12.c` 用 `70` 的真 `stfs_defrag_block()` 在**可引导卷**上整理内核文件的每个块
  （**即使**调用方 `allow_kernel_file_move = 1` 也请求搬移），**逐项比对**整理前后的 LBA 集合，
  并以"关掉 `70` 的闸门（`enforce_kernel_gate = 0`）⇒ 就会迁移"作**有牙负对照**。
  证据行：`AC-B0.12 PASS (defrag 前后内核文件 LBA 逐项相等：N 项；allow_move=0；负对照 N/N 迁移)`。
- **INV-7（可引导能力 ≠ 卷可引导）**：`STFS_CAP_BOOT` 是**实现**属性（驱动二进制在不在），
  `STFS_VOLATTR_BOOTABLE` 是**卷**属性（挂载时探测引导表是否有效）。
  本驱动把"数据盘"做成**显式状态** `NOT_BOOT_VOLUME (255)`，而不是"引导调用会失败"的隐式约定。
- **阶段一零恢复依赖**：只允许"固定偏移 + 固定结构体 + CRC32C + 副总账降级"，
  且**只经包 20**；机器判据见 `test/static_checks.py`（`AC-B0.4`：源码去注释后不得出现
  30/40/50 的符号，`link_only`/`includes` 只允许包 20）。
- **交接三不变量（第三批 · 收口批 ⇒ `AC-B0.8`/`.9`/`.10`）**：① 阶段**只允许推进**
  （回退与越界一律拒收，且 `out->previous == out->current` 如实）；② 交接**必须**带
  `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE`（缺位即拒收），且本包**根本没有缓存结构体**
  （"无缓存直读"不靠"记得去 invalidate"）；③ 卷级世代**只涨一次**（仅成功推进的那次 `+= 1`，
  幂等与拒收都不涨）。判据三者都在 `stfs_b0_boot_handover()` **一处**实现，
  `test/static_checks.py` 机器强制"单实现点 / 阶段号不写字面量 / 世代递增点唯一"。详见 §9。

---

## 7. 交付面清单

| 文件 | 角色 |
| :--- | :--- |
| [`stfs_efi.c`](stfs_efi.c) | SFSP 实现 + 路径解析 + 卷附着/认卷（零分配、静态句柄池） |
| [`stfs_efi_driver.c`](stfs_efi_driver.c) | 驱动入口 + `EFI_DRIVER_BINDING_PROTOCOL` + 两个协议的安装/卸载 |
| [`stfs_efi_boot.c`](stfs_efi_boot.c) | 阶段机（阶段一 + 阶段二/三交接，**交接判据的唯一实现点**） |
| [`stfs_efi.h`](stfs_efi.h) | 自有类型头（UEFI 面 + 厂商协议 + 内部结构） |
| [`build.py`](build.py) | 六阶段适配器（`PackageSpec`） |
| [`verify_freeze.py`](verify_freeze.py) | 冻结前机械核验（第 4 节待协调补 meta「实现状态」） |
| [`test/test_main.c`](test/test_main.c) | 宿主单测（假设备 + 20 的真规则），211 项 |
| [`test/test_ac12.c`](test/test_ac12.c) | `AC-B0.12`：真 `70` `defrag` 下的内核文件 LBA 稳定性（逐项比对 + 有牙负对照） |
| [`test/static_checks.py`](test/static_checks.py) | `AC-B0.4/6/13` + 交接静态面（单实现点 / 阶段号枚举 / 世代唯一递增点），32 项 |
| [`test/uefi_app.c`](test/uefi_app.c) | 固件验收应用（`BOOTX64.EFI`）：可引导卷分支（含交接）+ 数据盘分支 |
| [`test/uefi_link_stubs.c`](test/uefi_link_stubs.c) | 仅供 UEFI 链接的 `__chkstk` / `_fltused`（**不进** `PackageSpec`） |
| [`test/qemu_ovmf.py`](test/qemu_ovmf.py) | QEMU+OVMF 运行器（四轮：正片含交接 + 三条有牙负对照），57 项 |
| [`FREEZE.md`](FREEZE.md) | 冻结记录（`§0 冻结次序` 首节；未具备 AC 如实登记） |

> `test/uefi_app.c` 与 `test/uefi_link_stubs.c` **刻意不写进** `SPEC.tests`：
> 前者有 `EfiMain`（UEFI 入口）而无 `main`，后者只在 UEFI 链接时需要两个符号；
> 塞进宿主链接会引入无谓的符号面。两者由 `test/qemu_ovmf.py` 显式编译。

---

## 8. 安全边界（`10-公共约定` §15 死线）

本包**绝不碰实机**：所有写入面只有 `F:\Workspace\**` 下的**镜像文件**、内存对象与
**QEMU 客户机内部**。验收脚本只做三件事：编译两个 `.efi`、用共享工具格式化一个
**镜像文件**、启动 **QEMU 客户机**；不打开任何物理盘/真实卷，不装驱动/过滤层，
不让 QEMU 指向物理盘。固件级验收**到"固件里读出来"为止**；
"真实挂载"（`A0`/`80`）与"实机引导"必须由人在隔离环境执行。

---

## 9. 阶段交接（第三批 · 收口批）：落地形态 / 有牙证据 / 仍未具备

`AC-B0.8` / `.9` / `.10` / `.11` 的**规范判决**（含三条"依赖被高估"的缺口裁定）在
`FREEZE.md` §9；本节只说实现侧怎么读。

### 9.1 落地形态（`stfs_efi_boot.c::stfs_b0_boot_handover()`，唯一实现点）

```
入参校验（NULL / struct_size） → out 预填"没动过"
  → 数据盘？(bootable == 0 || stage == 255) ⇒ NOT_BOOT_VOLUME(-62)
  → 缺 INVALIDATE_EFI_CACHE？或 target 越界？或 target < 当前？⇒ INVALID_ARG(-20)
  → target == 当前 ⇒ 幂等成功（不推进、不涨世代）
  → 推进：stage = target；volume_gen += 1；authority = (阶段二 ? HANDOVER_PENDING : LOCAL)
```
- **权威方映射**（规范缺口，本批裁定并登记**待追认**）：交给阶段二 ⇒ `HANDOVER_PENDING(3)`
  （"移交进行中（窗口内）仍为源侧"）；交给阶段三 ⇒ `LOCAL(0)`（源侧退出）。
- **`volume_gen` 的语义**（规范张力，登记**待追认**）：`stfs.h` 说它"使所有缓存整体失效一次"，
  而同一份头文件又规定缓存有效性按**主体** `(kind, a, b) + gen` 判定。本批取后者为
  **权威判据**：`volume_gen` = **VOLUME 这一主体**在交接时发布的世代，消费方按**该主体的
  世代**作废，而不是"全局一次清空"。

### 9.2 为什么"无缓存"不需要一个 invalidate 调用

本包**没有任何缓存结构体**（阶段一/二都是一次遍历、直下设备）。所以"阶段二只允许无缓存直读"
（开发包 §12.4）不是靠"记得在交接时清缓存"，而是**没有可缓存的东西**；可观测证据是
`kernel_reads`：每次读 +1，且与**实际设备调用次数**互校（宿主）+ 交接后再读确实 +1（固件）。
交接**仍然必须**带 `STFS_BOOT_HANDOVER_INVALIDATE_EFI_CACHE`——它是**调用方的声明义务**
（声明"你的那一侧缓存已作废"），缺位即拒收（缺口③裁定），而不是一个可以默认通过的位。

### 9.3 仍未具备（**消费侧接线**，如实登记，不混进这四条 AC）

| # | 缺什么 | 归属 |
| :-: | :--- | :--- |
| 1 | 谁拿 `out->volume_gen` 去作废 `80` 的热缓存（`stfs_tl_cache_stage/commit` 与 VOLUME 主体的世代如何合并） | `80` |
| 2 | 谁按 `out->authority` 决定"窗口期内禁止改写元数据"、窗口何时关闭 | `A0` + `80` |
| 3 | 保护性关机时把长期稳定区写进引导表/父日志（`AC-70.12` 的 90→70 方向） | `90` + `50` |
| 4 | 阶段二的"移交进行中"要有**超时/回滚**口径（窗口卡住怎么办） | 待设计（登记） |
