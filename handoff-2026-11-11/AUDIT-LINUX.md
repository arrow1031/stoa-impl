# AUDIT-LINUX —— Linux 侧设计符合性审计（只读）

> 审计对象：本仓"最接近薄适配"的现存物 (a) `tools/stfs_use.c`、(b) `20-兼容层与安全路径/safepath_platform_user.c`、
> 对照组 (c) `A0-Windows集成层/` + `05-API装配层/` + `windows-driver/stfs_win.c`。
> 全部结论带 file:line；未核实项一律进 §七，不推断填空。
> 本文件不修改任何代码。

---

## §一 结论：Linux 侧是不是「最薄适配」

### 1.0 全盘清点：Linux 相关的东西散在哪，它们各是什么（13 类，无一类是驱动）

（按 Lead 要求对 `F:/Workspace` 做了一次按名字的**全盘清点**：`find -maxdepth 4 -iname '*linux*'`（剪掉 .git/node_modules/zig-cache/__pycache__），再对候选逐个 `file`/`head` 核实性质。）

| # | 类别 | 位置（代表） | 性质 | 是驱动吗 |
|---|---|---|---|---|
| 1 | 核心的 Linux 静态库 | `30-存储抽象层/build/lib/30-linux-x86_64.a`（635,760 B）等，10 包各一份（`.tools/LINUX-USABILITY-REPORT.md:46-58` 表：`*-linux-x86_64.a` **10/10 产出**） | 构建产物 | 否 |
| 2 | 用户态工具的 Linux 可执行 | `vm/realdev/build/d0_mkfs_linux`（`ELF 64-bit LSB executable, x86-64, statically linked`）；构建脚本 `vm/realdev/05_build_linux.py:1-22`（`x86_64-linux-musl`，复用 worktree 自己的源闭包，`:8-11`） | 构建产物 | 否 |
| 3 | 每包 `cross_test_linux/` | `.rc-clean/*/build/cross_test_linux`、`wt-b3b7/*/build/cross_test_linux`、`wt-land-t8/*`、`nxfs-impl-wt-wiring/*` | 构建产物 | 否 |
| 4 | gcc 原生门禁 + 17 份日志 | `verify/linux_core_selftest.py`、`.tools/linux-core-check/logs/*.log` | 测试 | 否 |
| 5 | Linux 侧可用性实测报告 | `.tools/LINUX-USABILITY-REPORT.md`（177 行，2026-11-09，WSL2 Ubuntu 24.04 + zig 0.16.0，10 包 **2288 项 / 2 红**，且 2 红在 Windows 上同复现 ⇒ "既有红，不是移植缺陷"，`:3`） | 报告 | 否 |
| 6 | **Linux 薄驱动风险清单（不是驱动）** | `.tools/linux-thin-driver-risk-priority.md`（121 行，作者 b4-e2e；`:5-10` 明写"仓库里目前没有 Linux 驱动"，并给 P0-1…P0-6） | 设计前置 | 否 |
| 7 | Windows 语义 → Linux 对应物盘点 | `.tools/LINUX-FEATURE-ENHANCE.md`（67 行，A=Linux 已有内核设施 / B=生态空白该做 / C=Windows 专有不做） | 设计前置 | 否 |
| 8 | Linux 内核/规范取证 | `.tools/specs/Linux-*.md` 12 份（BLKDISCARD、block-ioctl、btrfs-superblock、ext4-layout、fsync-durability、libblkid-probe、mount-filesystem、O_DIRECT、SG_IO、HDIO、XFS-superblock、devdisk-byid）+ `.tools/spec-linux-gather.py`、`spec-linux2.py` | 设计输入 | 否 |
| 9 | 三载体提交留痕 | `_attic-2026-11-08/.build-b3b7/commit-linux20.txt`、`commit-linux40.txt` | 记录 | 否 |
| 10 | Linux 客机脚本/日志 | `_attic-2026-11-08/.tmp/wsl_linux_check.sh`、`wsl_linux_run_all.sh`；`vm/linux-qemu.err.log`、`vm/linux-arm-qemu.err.log` | 测试环境 | 否 |
| 11 | 汇编取证 | `.tools/b8-audit/file_linux.s`（`file.c` 的 linux 目标汇编，`.file` 行指向 40 包）；`.tools/d-scratch/cm-reorder/asm_{x86_64,aarch64}_linux_musl_O{2,3}.s` | 取证 | 否 |
| 12 | 三载体二进制证据 | `.tools/carrier-leftovers/carrier-build/carrier{05,40,wm,wmr}_{x86_64,aarch64}-linux-musl` | 证据 | 否 |
| 13 | **Linux 客机里对真块设备跑整盘格式化（8 种几何）** | `vm/realdev/06_fs_whole_disk_gptfix.txt:122` `RESULT: cells=8 failed=0`（另有 `06_fs_whole_disk.txt:106`、`09_regress.txt:54,105` 同结论）；二进制 `vm/realdev/build/d0_mkfs_linux`（Linux musl，6,861,584 B）；驱动脚本 `06_fs_whole_disk.py:201-213`（起 QEMU → 等 `login:` → 传输 → 逐 cell 执行）；8 格 = nvme-4kn/512n、scsi-512e-HDD/SSD、scsi-4kn-HDD/SSD、virtio-512e/4kn | 实测证据 | 否 |

**⇒ 13 类全部是"库 / 工具 / 测试 / 设计输入 / 证据"，没有一类是 Linux 驱动。**

**这解释了"Linux 十几分钟就用起来"的真实形态**：不是内核 VFS 驱动，而是**用户态工具直接打块设备**——`d0_mkfs_linux --image /dev/vdc` 在客机里对 8 种几何（4Kn/512e、HDD/SSD、TRIM/无 TRIM、nvme/scsi/virtio）建 MBR/GPT + 格式化 + 自验，`cells=8 failed=0`（`vm/realdev/06_fs_whole_disk_gptfix.txt:122`）。这条路**不需要任何内核代码**，所以"几分钟"成立；而"能被 mount 成目录"那条路仍需要 VFS 驱动，本仓没有。

**独立佐证（不是我一个人扫出来的）**：`.tools/linux-thin-driver-risk-priority.md:5-10` 用三种口径（worktree+branch 列表 / 无 Kbuild·无 `*.ko`·无 `MODULE_LICENSE` / 顶层只有 A0·B0 与 windows-driver）给出同一结论："**仓库里目前没有 Linux 驱动**……不能假装审过代码"。


**先说不能说的那句：本工作区不存在 Linux 驱动源码。** 所以「Linux 驱动是最薄适配」这条命题**在本工作区无法成立**——不是被驳倒，是无对象。

### 1.1 「Linux 驱动未找到」的四条证据

| # | 判据 | 结果 |
|---|---|---|
| E1 | `grep -rl --include=*.c --include=*.h -e MODULE_LICENSE -e super_operations -e file_operations -e 'struct inode'`，扫 `nxfs-impl` / `nxfs-impl-wt-rename` / `nxfs-impl-drvbase` / `-wt-base` / `-wt-data` / `-wt-t15` / `wt-b6` / `wt-b3b7` / `wt-land-t8` / `_attic-2026-11-08` / `dist` / `release` / `boot-exp` / `StFS开发包` | **0 命中** |
| E2 | `nxfs-impl` 全分支（60+ 分支/worktree）路径含 linux/fuse/vfs 的文件 | 仅 `verify/linux_core_selftest.py`（在 Linux 上跑共享核心单测的脚本，不是驱动） |
| E3 | 全分支历史出现过的顶层目录 | verify / 40 / tools / windows-driver / 50 / 20 / 30 / 05 / 70 / D0 / B0 / handoff / 90 / 80 / 60 / A0 / windows-format / .github —— **无 Linux 驱动目录** |
| E4 | `.ko` / `Kconfig` / 内核模块 Makefile | 一份都没有；WSL `/home/arrow/stfs` 是同一仓的克隆，同样只有 `05/30/40/50/60/70/80/90/A0/B0/D0/tools/verify/windows-format` |

补充：项目文档里 "Linux" 一词的实际含义 = **CI runner / 客机 / 交叉编译目标**（`StFS开发包/交接报告/三载体一致性报告.md:31,35`：Linux x86_64 客机、Linux aarch64 客机都是**验证载体**）。

### 1.2 用「最接近的现存物」回答问题：适配面有多薄

| 层 | 行数 | 占核心比 |
|---|---|---|
| 共享核心 05/20/30/40/50/60/70/80/90（`*.c`+`*.h`，目录直下） | **42,172** | 1.00 |
| (b) POSIX 平台面（`safepath_platform_user.c` 的 POSIX 段 481–682） | **≈201** | 0.48% |
| (a) 工具里的宿主/载体面（见 §3.1 的区间清单） | **≈780** | 1.85% |
| (c) A0 适配层（78+110+301+103 = 592，含 264 行头） | **856** | 2.03% |
| (c) Windows 内核驱动 `windows-driver/stfs_win.c` | **10,657** | 25.3% |

**结论（有一说一）**：
1. **宿主面确实是薄的**：整个 POSIX 一条 OS 的块设备支撑只要 ~201 行（open/read/write/capacity/close/超时/错误映射各一个函数，`safepath_platform_user.c:481,488,505,573,581,590,598,660`）。这与「驱动只是把库调了一下」的量级一致。
2. 但**(a) 不是"几分钟的驱动"，它是一个 7,476 行的验收/运维工具**：真适配面只占 ~10%，其余是 CLI 子命令、独立对拍、诊断、注入设施。把它当"驱动参照物"必须先剥离这 90%。
3. **适配面里有 1 处已死的第二套解释者（~409 行）**，见 §2.2 —— 所以「(a) 是完美薄适配」这句要打折扣；准确说法是：**边界纪律在 (a) 主体上是守住的，但清理不彻底**。

### 1.3 Linux 侧的两类运行物证（都不等于"能挂载"）

**(i) 核心以 Linux 静态库形态落盘**：`30-存储抽象层/build/lib/30-linux-x86_64.a`（635,760 B，2026-11-11 10:17），同目录另有 `30-uefi-x86_64.a`、`30-windows-x86_64.lib`。
⇒ 三载体各自出库（对应提交"opt-in 多系统静态库（Windows+Linux+UEFI，仅动构建脚本）"）；取证脚本 `.tools/linux-libs/check-artifact.sh:5-7`（`file` + `ar t` + `readelf -h` 逐成员验 ELF Class/Machine）。

**(ii) 17 份 gcc 原生门禁日志**：`F:/Workspace/.tools/linux-core-check/logs/`（2026-10-26，Ubuntu `gcc/g++ 13.3.0`，`[host] Linux python=3.12.3`）。

- 最新一轮（`linux_core_20261026_022338.log:463-468`）：**20 PASS ok=13 / 30 PASS ok=14 / 40 PASS ok=32 / 50 PASS ok=19 / 70 PASS ok=25**，`checks=282 fails=0`（同文件 `:441`）。
- **平台面真的在 Linux 上被编译**：`linux_core_20261026_022338.log:14` = `OK safepath_platform_user.c (0.22s)`（该文件在包 20 的 SPEC 里：`20-兼容层与安全路径/build.py:50`）⇒ §1.2 的 "POSIX 段 ≈201 行" 不是纸面推演，是编过、且随 20 包 13 项验收跑过的。
- **门禁有牙，而且咬掉过两类假绿**（`--self-test` 反证）：
  * nm 执行失败曾被读成"无分配器符号"（假绿）⇒ `verify/linux_core_selftest.py:257`（如实 fail）、`:424-440`（`self_test_nm`，"不再假报无分配器符号"）；日志实证 `linux_core_20261026_013311.log:13`。
  * 本轮链接失败时仍执行上一轮遗留 exe（陈旧产物冒充本轮）⇒ `verify/linux_core_selftest.py:323`（"旧 exe 已删除，绝不冒充本轮"）、`:446-486`（`self_test_stale_exe`；`:481` 若误跑旧 exe 即打印 "stale-green 洞"）；日志实证 `linux_core_20261026_013311.log:36`。
- `--no-werror` **永不判绿**（`verify/linux_core_selftest.py:34`：记录但退出码 2、汇总标 DIAG）⇒ "诊断开关不能换通过"。
- **一次共享根因、四处同时红**：`linux_core_20261026_012158.log:13` 记 `20-兼容层与安全路径/safepath.c:644:78: error: alignment may not be specified for 'sec'`（GCC13 不接受指针形参上的 `STFS_ALIGN8`），同轮汇总 `:218-222` = 20/30/40/50 全 FAIL(1)、70 单绿 ⇒ 一个改法四处红，正是 `MINIMAL-UNITS.md` §八.8「先找共享的失败出口」的实证；`linux_core_20261026_013111.log` 起复绿。


### 1.4 「POSIX」才是当年的名字——它不是驱动，但它是设计里**被点名的外部消费者**

Lead 提示：当年对话用的词是 **POSIX**，不是 Linux。查证后成立，而且这是本案最重要的一条**语义澄清**：

| 证据 | 原话 |
|---|---|
| `StFS开发包/20-兼容层与安全路径/开发包.md:125` | 「`ReadFile`/`pread`（Windows）或 POSIX `pread`。**同一套安全路径逻辑，两层薄包装**」 |
| 同上 `:196` | 交付物表：`safepath_platform_user.c` = 「用户态平台包装（**Windows / POSIX**）」 |
| `StFS开发包/交接报告/API缺口审计与裁定.md:29` | 外部消费者 = 绑定层（N-API/WASM）、**OS 适配层（`A0` Windows / POSIX）**、卷与分区工具（`D0`）、引导层（`B0`） |
| `StFS开发包/交接报告/大虚拟环境-建设方案.md:119` | 「两个客户机里都跑一遍（**Windows 走 `A0`，Linux 走 POSIX 面**）」 |
| `StFS开发包/交接报告/大虚拟环境-建设方案.md:95` | Linux 客机用途：① **POSIX 面语义**（`A0` 的 POSIX 映射）② 弱内存序（aarch64 `AC-80.7/80.8`） |
| `StFS开发包/交接报告/20清单.txt:67` | 「`_POSIX_C_SOURCE` 类坑：严格 `-std=c11` 下 glibc 只暴露 ISO C 声明（`nanosleep/clock_gettime/pread/poll` 均需显式请求），必须写在任何 `#include` 之前」 ⇒ POSIX 面在 CI 上**真编过** |
| `.tools/specs/POSIX-file-io.md:1-6` | 设计期（2026-10-01）从 pubs.opengroup.org 取的 POSIX `read/pread` 规范原文 |

**⇒ 结论**：设计层面确实把 **POSIX 当作第一等的外部消费者**，并且把它实现成了「两层薄包装」里的一层（`safepath_platform_user.c` 的 POSIX 段，≈201 行，见 §1.2）。
**但它薄在没有 VFS**：POSIX 面的能力边界 = 「按块设备/镜像做 open/read/write/capacity/close」，**不提供 `mount`、不提供 `struct file_operations`**。所以「POSIX 侧几分钟就用起来」是真的，「POSIX 侧有驱动」是假的——两者差一个 VFS 层，而那一层全仓没有。

**三方独立判定同一件事**（都不是我这次扫出来的）：
1. `.tools/linux-thin-driver-risk-priority.md:5-10`（b4-e2e）：三种口径为空 ⇒ 「仓库里目前没有 Linux 驱动……不能假装审过代码」。
2. `.tools/B6-驱动薄层与库盘点.md:11`：**「Linux 薄层：找不到 ✗ —— 全仓无 `module_init`/`fuse_`/`Kbuild`/`.ko`/vfs；`*/build/cross_test_linux` 与 `carrier*-linux-musl` 都是测试可执行，不是 Linux 驱动」**；同文件 `:85` 把「**Linux 薄层（现不存在；跨系统同库 0）**」列为 B6 未完成项。
3. 本次审计（§1.0/§1.1）：全盘 13 类 + 全分支历史 + 内核符号 grep，均无驱动。

**⇒ 人类记忆里的「Linux 侧」，落到本仓是 `safepath_platform_user.c` 的 POSIX 段 + `tools/`；它值得当参照物（≈201 行撑起一条 OS 的块设备面），但它不能当驱动模板——驱动模板该看的是 `.tools/linux-thin-driver-risk-priority.md` 的 P0 清单。**

### 1.5 测试环境清点（QEMU Linux 镜像 / WSL）——"有环境、没驱动"

#### (A) QEMU 的 Linux 客机 = **官方原版 Alpine virt ISO**，不是自建镜像

| 事实 | 证据 |
|---|---|
| 镜像 | `vm/iso/alpine-virt-3.24.2-x86_64.iso`（69,206,016 B）、`alpine-virt-3.24.2-aarch64.iso`（93,304,832 B），均为 2026-09-28 下载（同目录 `latest-releases.yaml`） |
| 谁在用 | `vm/realdev/04_qemu_matrix.py:34` 直接写死该 ISO；`06_fs_whole_disk.py:12-18` 说明「Alpine initramfs shell 没有 DHCP、没有 vfat/ext4」⇒ 被测二进制经**零填充 payload 盘**传入，slirp+wget 只是兜底 |
| 里面有什么 | 官方 Alpine 用户态 + busybox；**没有自建 initramfs、没有内核模块、没有 StFS 任何组件** |
| 为什么不需要驱动 | 整盘格式化/自验走**用户态工具直接操作裸块设备**（`--image /dev/vdX`），`cells=8 failed=0`（`06_fs_whole_disk_gptfix.txt:122`） |
| 另一用途 | aarch64 客机用于弱内存序两门（`StFS开发包/交接报告/大虚拟环境-建设方案.md:95`） |

另有 9 个 `vm/iso/nxfs-unattend{1..9}.iso`（各 1,179,648 B，2026-10-01 22:00–22:19）＝ **Windows 无人值守安装盘**，与 Linux 无关。

⇒ **QEMU 环境里不存在、也不需要 Linux 驱动**；它是"库+工具"的验证台。

#### (B) WSL = **跑测试/取证**的环境，不是驱动开发环境（关键事实：头文件不全）

| 事实 | 证据 |
|---|---|
| 有内核头 | `/usr/src/linux-headers-6.18.54.1-microsoft-standard-WSL2`（2026-10-25 20:53）、`…-6.18.58.1-…`（2026-10-27 08:35） |
| 但只有 `include/` | 两目录内容仅 `include`；**无 `Makefile`、无 `Module.symvers`** ⇒ 用这套头**编不出模块** |
| 无任何模块产物 | `find /home /opt /srv /root -name '*.ko'` = 0；`grep -rl 'obj-m'` = 0（唯一命中是 playwright 的 `omni.ja`，无关） |
| 本项目实物 | `/home/arrow/stfs`（同仓克隆，Nov 9）、`/home/arrow/probe/nxfs/50-日志体系与恢复`（单包实验副本）、`/home/arrow/led/{led.img,mkfs.log,in.txt}`（`stfs_use` 测试镜像）、`/home/arrow/p50-after.log` |
| 工具链 | `gcc/g++ 13.3.0`、`zig-x86_64-linux-0.16.0`、`llvm`（含 `libclangTidyLinuxKernelModule.a`，属 LLVM 发行包自带，不是本项目产物） |

⇒ **WSL 里能且只做了：编译共享核心、跑单测（17 份日志）、跑 `stfs_use`/`d0_mkfs`、取证。**
⇒ 另注：`/lib/modules/6.18.58.1-…/build` 软链 mtime 为 **2026-11-11 20:37**（本次审计进行中），来源未能归因，已列 §七 U10。

### 1.6 旧流回忆录 + 路线图台账：这是**排序决策**，不是遗忘（但记录自相矛盾）

人类另给了一份「旧流回忆录」（另一条对话对 2026-10-09 盘点的回忆）。它与本文 §1.4/§1.5 的结论一致，并补上了**归因**。可核到原文的三层证据：

| 层 | 原文 | 位置 |
|---|---|---|
| 当时的盘点 | 「Linux 薄层：找不到（无 `module_init`/`fuse_`/`Kbuild`/`.ko`/vfs）」 | `.tools/StFS-10月交付路线图.md:93`；`.tools/stfs-放宽许可与进度台账.md:819`；`.tools/B6-驱动薄层与库盘点.md:11` |
| 当时的状态账 | 「B6：库化 5/12 · 跨系统同库 **0** · Windows 薄层 ~60%（写路径全空）· **Linux 薄层不存在** · 零 guest 验收」 | `.tools/StFS-10月交付路线图.md:140` |
| 它被登记为**待办**而非完成项 | 「后续 B6 步骤（待排）：写路径接线…；**Linux 薄层从零建**；驱动 guest 内验收…」 | `.tools/StFS-10月交付路线图.md:96`；`.tools/stfs-放宽许可与进度台账.md:822` |

⇒ 「先做 Windows 这个难的，再做 Linux 这个简单的」是**排序**，所以 Linux 侧从来没有"开建过又丢了"——它一直停在待办行里。**这条归因很重要**：本文 §1 的所有"找不到"，都不是"曾经有、现在没了"。

**但记录本身是自相矛盾的，需要人类裁定（我不裁）**：
- 一处把它列为"待排"（`:96`、台账 `:822`）；
- 另一处写「**因此：不接受把驱动或 Linux 薄层后置**；需要提高实现吞吐」（`:120`，台账 `:833`）。
两条同时存在，结果是**都没发生**。⇒ 这不是代码缺陷，是**裁定与排期未闭环**；若人类现在说"Linux 侧应该做起"，那么按 `:96` 的原话，起点就是「Linux 薄层从零建」，而不是"找回旧代码"。

**顺带校准一个数字（两个时点不同，都真）**：
- 2026-10-09（B6 第 3 小步）：只有 **7 个包**出 Linux 库（60/05/80/90/A0/B0/D0），见 `.tools/B6-驱动薄层与库盘点.md:31`（逐包字节数）；
- 2026-11-09（可用性实测）：`*-linux-x86_64.a` **10/10** 产出（05/20/30/40/50/60/70/80/90/A0），见 `.tools/LINUX-USABILITY-REPORT.md:46-58`。
两个数不冲突，是**扩容前后**；引用时不要拿一个去否另一个。

**另外**：回忆录里的三条架构规则（「驱动不做独立实现 ✓ / 功能块→库 ✓ / 驱动=薄层适配器 ✓」）与本文 §五 L1、§六 T1/T5 是同一件事 —— 说明我在代码里读出来的纪律，**本来就是人类定过的规则**，不是我新立的。

---

## §二 适配层越界点清单

判据：适配层只做 ① API 转译 ② 宿主回调 ③ 生命周期。出现文件系统本身逻辑（分配/CoW/日志/目录遍历算法/盘上布局解释）即越界。

### 2.1 越界（真越界，且有第二套解释的嫌疑）

| # | 位置 | 越界内容 | 判断 |
|---|---|---|---|
| O1 | `tools/stfs_use.c:4078-4085`（另一处 `:4555-4562`） | 适配层**自己**写死根日志区布局常量：`folder_id=1 / log_clusters=2 / entry_area_clusters=1 / generation=1`，再调 `stfs_journal_head_init` 首建根日志区 | 日志区布局的**第二处实现**（第一处是 D0/`d0_mkfs`）。代码自己承认该路径在 `d0_mkfs` 产出的卷上**已不可达**（`stfs_use.c:4066-4070` 注释），只为 `--no-journal` 与旧卷保留 ⇒ 属于"兼容旧格式"的越界，不是必需 |
| O2 | `tools/stfs_use.c:685-1093` | `use_note_used()` + `use_alloc_note_truth()`：**手工**枚举盘上已用集合（保留区、三张表根、主体分片、快照/子卷根、主体表行、FILE 行展开映射） | **越界且已死**：40 已提供唯一枚举面 `stfs_meta_alloc_walk_used`（`40-元数据引擎/meta.h:1644-1647` 明文"调用方（70/工具/驱动）**不得复刻**表根、主体行或文件映射的遍历"），重建路径 `use_alloc_rebuild()` 已改用它（`stfs_use.c:1200`）。全仓 `grep use_alloc_note_truth` **仅 1 处命中（定义本身）** ⇒ 无调用点，属残留死代码 ~409 行 |
| O3 | `tools/stfs_use.c:2838`（`use_rd32`）+ `:2940-2970` 载荷/块头字段解析 | 适配层直接按盘上结构偏移解 `used/block_count/first_blk/map_blk` 等字段 | 这是**故意独立的对拍面**（头注释 `:41-46`：两条独立路径互相印证）。形式上越界，目的上合法；但它使适配层依赖 40 的私有布局宏（`STFS_META_FILEHEAD_BYTES` 等） |
| O4 | `tools/stfs_use.c:3875`(`cmd_extents`)、`:6360`(`cmd_maplba`)、`:6422`(`cmd_badprobe`)、`:6286`(`cmd_undelete`)、`:6308`(`cmd_recycle`) | 在适配层实现"物理连续段统计 / LBA 反查 / 坏道勘察 / 反删 / 回收站动作"这些**文件系统语义** | 越界，但性质是"运维/验收子命令"，不是挂载路径上的逻辑 |

### 2.2 已自我修正的两处（示范)

| 位置 | 事实 |
|---|---|
| `tools/stfs_use.c:219-221` | 位图替身（`use_bit_get/set`、`use_find_run*`、`use_alloc_clusters`、`use_free_clusters`、`use_alloc_seed_watermark`、`use_query_states`）"已在批 70-F **同批移除**：空闲空间权威归包 70" |
| `tools/stfs_use.c:2968` | "**不再保留**「自己顺着 `next_blk` 走一遍链」的第二份实现（§H.2：**删除优先，不留两套解释**）" |

⇒ 同一类病（库给了 A，适配层又写一份 A）在 (a) 历史上有两例，**都已被删除**；只有 O2 那一例清理没跟上（40 的 `walk_used` 是后加的，新路径接上了，旧手工枚举没删）。

### 2.3 未越界（对照判据）

- 挂载/卸载上下文是"装配"，不含布局算法：`stfs_use.c:1934`(`vol_bind`)、`:2108`(`vol_mount`)、`:1878`(`vol_release`)、`:2299`(`use_exit`)。
- 分配**不自己实现**：见 §3.1。
- 目录遍历**不自己实现**：`ls` 走 `stfs_meta_dir_enum`（`:3186` `cmd_ls`）。

---

## §三 与共享库的连接质量

### 3.1 (a) 调了库的哪些入口（"最薄适配最小集"）

宿主回调接线（一次性装配，`stfs_use.c:2069-2073`）：

| 40 要求的宿主回调（`meta.h:196-257`） | (a) 的实现 | 回转目标（库内） |
|---|---|---|
| `alloc_clusters(count,purpose)` | `stfs_use.c:346` | `stfs_blk_alloc_reserve` @`:370`（**不自己找空间**） |
| `free_clusters(cluster,count)` | `:388` | `stfs_blk_alloc_release` @`:397`；被拒(`NOT_HELD`)时走授权通道 `hold`@`:406` → `unhold`@`:411` |
| `query_states` | `:424` | `stfs_blk_alloc_states` |
| `space_used` | `:458` | `stfs_blk_alloc_space` |
| `now_ns` | `:224` | **无**（自造，见 §4.2） |
| 已用簇枚举（非回调，重建期） | `:734` `use_walk_note` ← `:1200` | `stfs_meta_alloc_walk_used`（40 唯一解释面） |
| 坏簇判据 | `:311` `use_bad_query` | `stfs_st_cluster_is_bad` @`:340` |

载体/生命周期（③）：`carrier_open_image` @`:1544`、`carrier_open_phys` @`:1587`（→ `stfs_phys_identify`/`stfs_phys_open`）、`vol_bind` @`:1934`、`vol_mount` @`:2108`、`vol_release` @`:1878`、`use_exit` @`:2299`。

接线（"把库的两个子系统接起来"）：`wire_attach` @`:4044`（`stfs_meta_journal_bind` + `stfs_meta_journal_set_commit_hook`）、`wire_detach` @`:4119`（**任何**退出路径都经此，注释 `:4118`）。

### 3.2 有没有"绕过公开接口直连内部"？—— **有，而且是全量绕过**

| 证据 | 说明 |
|---|---|
| `stfs_use.c:72-80` | 直接 include 包内头：`safepath.h`/`storage.h`/`meta.h`/`journal.h`/`stfs_block_alloc.h`/`stfs_physdisk.h` |
| 全仓 `grep stfs_query_interface` | 调用者只有 `05-API装配层/assembly.c:814`（定义）、`assembly_host.c:41`、`05/test/` —— **`tools/` 零调用** |
| 对照 (c) | `A0-Windows集成层/ipc_client.c:49` 取表函数**由调用方注入**（`stfs_win_api_query_fn`），生产入口是 `assembly_host.c:41` `stfs_ea_host_open()` → 走 `stfs_query_interface`，并在 `:48-60` 逐项验 `struct_size`/ABI major/minor/成员非空 |

⇒ **设计意图**在 `05-API装配层/stfs_api_assembly.h:54`：'若把 `stfs_query_interface` 直接塞进适配层，就是把核心静态链进 GPL 侧'，所以生产取表必须走 `stfs_ea_host_open()`。
⇒ **(a) 走的是"静态链接 + 包内头直调"，与这条纪律相反**。它不是"薄适配"，而是"同仓联编的验收工具"——这也是它敢直连内部的原因（它要构造独立对拍）。**若把 (a) 当 Windows 侧的迁移模板，第一件要改的就是这一条。**

### 3.3 重复实现清单（"库提供 A，适配层又写一份 A"）

| # | A | 库里的 A | 适配层里的 A | 现状 |
|---|---|---|---|---|
| D1 | 空闲空间权威 | 70 `stfs_blk_alloc_*`（`stfs_block_alloc.h:1010-1014`） | 位图替身（原 `use_alloc_clusters` 等） | **已删** @`stfs_use.c:219-221` |
| D2 | 簇块链遍历 | 40 文件映射/块链 | 工具自己顺 `next_blk` 走一遍 | **已删** @`stfs_use.c:2968` |
| D3 | 盘上已用集合枚举 | 40 `stfs_meta_alloc_walk_used`（`meta.h:1644-1672`） | `use_alloc_note_truth` 手工枚举 | **残留死代码** @`stfs_use.c:685-1093`（无调用点） |
| D4 | 根日志区布局 | D0/`d0_mkfs` | `wire_attach` 写死 `log_clusters=2` 等 | **仍在，但路径不可达** @`stfs_use.c:4078-4085` |

### 3.4 边界稳定性：库改动了，适配层跟不跟？

**跟，而且是"同批"。** 两例：
- 70 从"宿主自己管"改成"有状态分配器（批 70-F）"⇒ (a) 的位图替身**同批删除**（`stfs_use.c:219-221` 原话"同批移除"）。
- 40 退役 v1 内嵌链（批 R1-v1）⇒ (a) 自走链**同批删除**（`:2968` 原话"不再保留…删除优先，不留两套解释"）。

这是本次审计里**最值得抄到 Windows 侧的一条**：边界不是靠"代码少"稳定，是靠**库每次改语义时，把适配层里那份旧解释一起删掉**。

---

## §四 五件事对照（点火 / MOUNTDEV 三问 / 验卷 / 卷接口发布 / 拆除配对）

| # | Windows 侧做了什么 | (a) 的对应物 | 判断 |
|---|---|---|---|
| 1 点火 | `DriverEntry` @`windows-driver/stfs_win.c:10476`；`IoRegisterFileSystem` 见 `:59,7197,3881` | **无**（`main` @`stfs_use.c:6946`，进程内 CLI，没有"装载驱动"这件事） | **平台税**（用户态无点火） |
| 2 MOUNTDEV 三问 | `IOCTL_MOUNTDEV_QUERY_DEVICE_NAME` @`:4688,7079`；`QUERY_UNIQUE_ID` @`:4714,7098`；`LINK_CREATED` @`:4763,7119`；MountMgr 语义 `@:6021` | **无** | **平台税**（Linux 由 VFS/udev 侧给，本仓不涉及） |
| 3 验卷 | `IRP_MN_VERIFY_VOLUME` @`:7191,7665`；**当前是无条件成功**（`:7665-7671` 原话"真验…留给下一轮，**行为仍是无条件成功**"） | **有真验的等价物**：`probe` @`stfs_use.c:2582`、`ledger` @`:2612` —— 只读挂载 + 走 `stfs_meta_ledger_verify` 真核总账，且**零写**（`:2584` 标题即"零写"，物理盘路径明确"不再打开写句柄" @`:2588-2591`） | **不完全是平台税**：验卷的"要不要真验"是设计选择，Linux 侧选了真验，Windows 侧选了空实现 |
| 4 卷接口发布 | `IoRegisterDeviceInterface` @`:5108,5609,5921`；发布 worker（`PubQueueN/PubWorkerN` @`:195`） | **无** | **平台税** |
| 5 拆除配对 | **`DriverUnload` 为 NULL**（`:657,727,2666,10415`；`:2666` 原话"驱动一旦装载，本次启动内就无法卸载/重装"） | **有严格配对**：`wire_attach` @`:4044` ↔ `wire_detach` @`:4119`（"**任何**退出路径都经此" `:4118`）+ `vol_release` @`:1878` + `use_exit` @`:2299` | **不是平台税**：这是 Windows 侧自己缺的 |

**§四 结论**：五件事里 4 件是 Windows 独有的平台税（点火 / MOUNTDEV 三问 / 接口发布 / 大部分验卷），第 5 件**不是**——拆除配对在任何平台上都得自己做，Linux 侧的工具做了，Windows 的驱动没做。

**同日独立佐证（不是我推的，是已有盘点）**：`.tools/LINUX-FEATURE-ENHANCE.md:54`（表第 12 行）把 MOUNTDEV 三问归为 **C 类（Windows 专有协议）**、"无等价物……不做"；同文件 `:56`（第 14 行）把挂载点发布归为 **A 类**（`mount(2)` + `/proc/self/mountinfo`，"Linux 上挂载是内核/用户态协作，不需要文件系统自己发布"）。⇒ 平台税的判断与既有盘点一致；而"拆除配对"在该表里**没有任何一行**（它是两侧都得做的，不是平台差异）。

---

## §五 ★ Linux 做到了、Windows 没做到的设计纪律清单

### 5.1 已核实成立的（每条带两侧 file:line）

| # | 纪律 | Linux 侧证据 | Windows 侧证据/缺口 |
|---|---|---|---|
| L1 | **失败即拒绝（fail-closed），不许"看起来接上了"** | 分配器重建：walker 失败或记账有失败 ⇒ "不静默、不猜，**拒绝读写挂载**" `stfs_use.c:1201-1204`；`seal` 自查不过 ⇒ "分配器不可用，**拒绝写入**" `:1225-1229` | 验卷无条件成功 `stfs_win.c:7665-7671`（fail-open） |
| L2 | **拆除必须成对，且拆除动作本身要留痕** | `wire_attach:4044` ↔ `wire_detach:4119`；detach 读回盘上头并打印 `entries_before/after/appended` `:4126-4131`，读不回就"**如实报，不猜条目数**" `:4133` | `DriverUnload = NULL`（`:657,727,2666,10415`）：根本没有拆除生命周期 |
| L3 | **不留两套解释（删除优先）** | 位图替身同批删除 `:219-221`；自走链同批删除 `:2968`（"§H.2：删除优先，不留两套解释"） | 未找到同类"同批删除旧解释"的记录（10,657 行未逐行通读，见 §七） |
| L4 | **降级必须可见、必须留痕** | 坏道判据查不到 ⇒ 显式 `ALLOW_UNKNOWN_BAD` 并打印授权与原因 `:1158-1167`；`free` 被拒计数 `free_reject` `:407-419`；授权通道用量 `free_via_hold` `:413` | 对照 `MINIMAL-UNITS.md` §八.7「不许静默降级」——该条正是为 Windows 侧写的 |
| L5 | **探针零写，且自己声明零写** | `probe` 标题即"**零写**" `:2584`；物理盘路径声明"本子命令不调用 `stfs_phys_open`、不打魔数" `:2588-2591` | 观测者效应实例见 `MINIMAL-UNITS.md` §八.11（会 open 设备的探针自己点着一次挂载） |
| L6 | **诊断量必须可解码成可核对的事实** | `alloc-truth: extents/clusters/note 调用/覆盖/新置/已记/重叠` `:1207-1211`；`alloc(70-F): epoch/total/used/free/marked_bad/degraded/flags` `:1226-1234` | 对照 `MINIMAL-UNITS.md` §八.6 的死键两例（`MountPtQLinkRc=0xC000000D`、`replayed=4`） |
| L7 | **状态不落盘、每轮按盘上真相重建**（免疫"跨启动陈旧键"） | 分配器状态每次进程按盘上重建 `stfs_use.c:194-199`；代次取总账 `txn_id` 而不是自造 `:1176-1178`（"不自己造代次来源"） | 对照 `MINIMAL-UNITS.md` §八.10：注册表持久键，`MountOkN=1` 与 `MountTry=0` 同帧不可能为真 |
| L8 | **判据必须带反向自检；上一轮产物不许冒充本轮** | Linux 原生门禁自证两类假绿已封：nm 失败不许读成"无符号" `verify/linux_core_selftest.py:257,424-440`；链接失败必须不跑旧 exe（marker 反证）`:323,446-486`（`:481` 命中即打印 "stale-green 洞"）；`--no-werror` 永不判绿 `:34`。日志实证 `linux_core_20261026_013311.log:13,36` | 对照 `MINIMAL-UNITS.md` §八.3「判据必须含反向自检」——该条正是为 Windows 侧诊断面写的；且 Windows 侧门禁走 zig/wine，**抓不到 GCC/libc 这一类**（`safepath.c:644:78` 就是被 Linux gcc 抓到的） |
| L9 | **"同一实现被链两份"在链接期就红，且负对照不过时门禁自认无牙** | `verify/check_deps.py:442-530` `link_smoke()`：正片=去重集合必须链成单一可执行（`:501-507`）；负对照=把重复源多链一份独立副本**必须**报重复符号（`:509-528`）；若负对照竟然链过 ⇒ 直接报"本次冒烟抓不到重复定义"并判 False（`:522-525`） | 注意口径：它抓的是**同一份源码被两个消费方各建一份**（`graph.duplicates`），**不是**"同名不同实现的第二套算法"（那种重复符号检查抓不到）。可迁移的是**机制**：水泥 adapter 与库的边界加一条"同一实现只许链一次"的合并链接门禁 |

### 5.2 只能算"结构上不适用"，不能算 Linux 做到的

| 病 | 为什么不能算 |
|---|---|
| 注册表/全局持久值当本轮值 | 用户态工具，**没有**跨进程持久面 ⇒ 病类结构性不存在。这是"没机会犯"，不是"守住了" |
| 布尔冒充计数 | 抽查 `busy_fail/free_reject/free_via_hold/note.*` 都是真 +=，但**未做全量实证**（见 §七） |
| 空实现 | 未发现 `return STFS_OK;` 空壳（抽查 `probe/ledger/recover` 都有实活），但**未全量扫**（见 §七） |

---

## §六 可迁移到 Windows / 水泥 adapter 的具体做法

| # | 做法 | 参照 | 迁移到 Windows 的动作 |
|---|---|---|---|
| T1 | **宿主回调一律回转进库，不自建权威** | `stfs_use.c:346-373`（alloc→70 reserve）、`:388-419`（free→70 release，被拒走 hold/unhold 授权通道，并计数） | 水泥 adapter 的 `alloc_clusters`/`free_clusters` 不许自查空闲位图，必须回转 `stfs_blk_alloc_*`；拒绝要计数不能吞 |
| T2 | **重建期只用库的唯一枚举面，失败即拒绝挂载** | `:1200`（`stfs_meta_alloc_walk_used`），失败出口 `:1201-1204` | Windows 侧开机重建同理：walk_used 失败 ⇒ 不发布卷，而不是"先挂上再说" |
| T3 | **接线成对 + 拆除读盘留痕** | `:4044` ↔ `:4119`，`:4126-4133` | 补 `DriverUnload`（或等价收尾路径）：解绑 journal hook → 读回 entries 计数打印；读不回就如实报 |
| T4 | **验卷要真验，不许无条件成功** | `probe:2582` / `ledger:2612`（只读挂载 + 总账核验，零写） | `IRP_MN_VERIFY_VOLUME` 改成"只读打开 + `stfs_meta_ledger_verify`"；失败回 `STATUS_UNRECOGNIZED_VOLUME` |
| T5 | **库语义变更时，同批删掉适配层那份旧解释** | `:219-221`、`:2968` | 给 adapter 立一条：库里新增/替换某能力后，adapter 里被取代的实现**同一个提交内删除**，不保留"以防万一" |
| T6 | **生产取表走 vtable，不静态直调包内函数** | `assembly_host.c:41,48-60`（`stfs_ea_host_open` 取表 + 逐项验 struct_size/ABI/成员非空）；纪律原文 `stfs_api_assembly.h:54` | **(a) 反例**：`tools/` 零调用 `stfs_query_interface`，直 include 包内头（`stfs_use.c:72-80`）。水泥 adapter 必须走 A0 IPC + `stfs_ea_host_open`，否则库一改内部签名就整片断 |
| T7 | **纯映射层不引宿主头、不带状态** | `A0/semantics.c:1-18`（纯函数、无 `<windows.h>`、未知输入拒绝不猜）、`A0/adapter.c:1-16`（零文件作用域可变对象、游标在调用方） | 这两条**Windows 侧已经做到了**，可直接作为水泥 adapter 的骨架规范 |
| T8 | **把"写之前必须先定的 P0"当验收面，而不是当经验之谈** | `.tools/linux-thin-driver-risk-priority.md:22-71`：P0-1 超时（`submit_bio_wait` 无 timeout ⇒ 必须 `wait_for_completion_timeout`）、P0-4 卸载顺序（**先** `stfs_meta_volume_close` 再 `kill_block_super`/`blkdev_put`）、P0-5 每次库调用进出各一次 per-sb mutex、P0-2/3 u64 与短传输、P0-6 红线（不发簇/不自建目录解析与日志/不自造格式值）；优先级见 `:119` | 直接抄成 Windows 侧的回归项：其中 P0-4/P0-6 在 Windows 上**已经各踩过一次**（`:117`） |
| T9 | **跨载体红的归因纪律**：Linux 上红了，先证明是"既有红"还是"移植红" | `.tools/LINUX-USABILITY-REPORT.md:3,46-58`：2288 项里 2 红，逐条确认"在 Windows 上**一模一样复现**"⇒ 判为既有红，不当移植缺陷 | 水泥 adapter 上线后同理：Windows 侧新红必须先做一次"同姿势在库/工具侧复现"的归因，再决定改哪一层 |

### 6.1 顺带更正一条流行说法（供 Lead 引用时别踩）

"核心逻辑从第一天起就是按 Linux 接口约定写的，所以编译即用"——**证据不支持这个解释方式，支持的是一个更强的说法**：

- 核心是**无宿主（host-free）**的：`05/20/30/40/50/60/70/80/90` 全部源码里，**唯一**包含 OS 系统头的文件是 `20-兼容层与安全路径/safepath_platform_user.c:39`（`<stdio.h>`，且注释 `:38` 说明是"为可观测性"）；其余只含 `<stddef.h>`/`<stdint.h>`/`<string.h>`。核心自带负值错误码、明确"不与 errno 正数混用"（`fs-api-design/stfs.h:243-246`），也**没有** `/dev/sdX`、io_uring、AIO 之类 Linux 原生设施的任何使用。
- 所以"编译即用"的原因是：**核心对宿主零要求**，宿主只要给 ① 块设备 pread/pwrite（~201 行 POSIX 面）② 5 个回调 ③ 生命周期。"在 Linux 上天然贴合"这个说法站不住；真正的结论是"**它没有反 Linux 的地方**"，而不是"它天生是 Linux 的"。
- 并且：**"库能在 Linux 编译通过" ≠ "Linux 上能挂载"**。挂载所需的 VFS 面（super_block/file_operations/inode）在本工作区**一行都没有**（§一 E1）。这条必须写清楚，否则会被读成"Linux 已经能用了"。

---

## §七 未核实项

| # | 未核实 | 原因 | 怎么才能核 |
|---|---|---|---|
| U1 | **Linux 驱动是否存在（盘外）** | 本工作区 4 条证据（§1.1）+ 全盘 13 类清点（§1.0）+ **两份独立文档**（`.tools/linux-thin-driver-risk-priority.md:5-10`、`.tools/B6-驱动薄层与库盘点.md:11,85`）一致指向「没有源码」；§1.4 另证「当年的 POSIX 面」= 平台层 POSIX 段（薄在无 VFS），不是驱动 | 需要给出仓库名/路径/机器；或确认「只是对话里的描述」 |
| U2 | `use_alloc_note_truth` 是否真死码 | 静态证据：全仓 `grep` 仅定义处 1 命中。**没有**编译也没看 `-Wunused-function` 输出（只读审计，未构建） | `zig cc -Wall -Wextra -Werror` 编 `tools/stfs_use.c`，看是否报 unused |
| U3 | Windows 侧是否也有"单一解释者/删除优先"的做法 | `stfs_win.c` 10,657 行未逐行通读；只确认它**也调用**了一次 `stfs_meta_alloc_walk_used`（`grep` 命中 1 次） | 逐函数分类：FS 逻辑 in driver vs 纯翻译 |
| U4 | 七类病在 (a)(b) 的**全量**存在性 | 只抽样：布尔冒充计数、条件写导致失败态无值、无区分力探针、空实现**均未做全量扫描** | 按函数逐条对照七判据；或跑 `verify/quality_scan.py` 同类门禁（未运行） |
| U5 | (a) 适配面 ≈780 行的口径 | 是我按区间人工累加的（224-232、311-500、1544-1620、1878-2100、2108-2300、4044-4145），**非工具统计** | 用 `cflow`/函数切片精确统计 |
| U6 | §4.2 关于 `now_ns` 自造的定性 | 已确认实现（`stfs_use.c:224-231`：`time(NULL)*1e9`，且 `t<=last` 时 **+1 ms 常量推进**），也确认它喂给冷却闸门（`:373` 写 `last_alloc_ns`、`:515` `use_idle_ms` 读）。**未核实**该闸门在真实调用里是否被实际依赖（其在 (a) 内属可选诊断路径） | 跑一次带 `--cool-idle-ms` 的 `reclaim`，比对闸门判定与实际空置时长 |
| U7 | `linux_core_selftest.py` 的**退出码语义**未运行验证 | 只读源码（`main` 多处 `return 2`：`:548,567,577,584,637`）与历史日志，**没有**在 WSL 里跑一次确认"包 FAIL ⇒ 进程非 0" | `cd /mnt/f/Workspace/nxfs-impl-wt-rename && python3 verify/linux_core_selftest.py --run; echo $?` |
| U8 | 17 份日志只覆盖 20/30/40/50/70，**未覆盖 05/60/80/90** | 脚本 `DEFAULT_PKGS` 只列这五包（`verify/linux_core_selftest.py:71`），我未改脚本、未在 Linux 跑其余四包 | 对 05/60/80/90 各跑一次（需授权改动 `DEFAULT_PKGS` 或加参数） |
| U9 | `30-linux-x86_64.a` 是否**真能链进一个 Linux 驱动** | 只确认工件存在与 `check-artifact.sh` 的验收方法（`file`/`ar t`/`readelf`），**没有**实际写一个最小链接程序去链它 | 写一个 `int main(){return 0;}` + `-lstfs` 的最小链接冒烟（属新建文件，未做） |
| U10 | `/lib/modules/6.18.58.1-…/build` 软链的 mtime 是 `2026-11-11 20:37`（审计进行中），无法归因是我这次 `ls`/`dpkg -l` 触发、还是 WSL 自身机制 | 只读操作不应改写该软链；但我在 20:34–20:37 确实执行过 `ls /usr/src`、`dpkg -l` | 另起一次只读会话复核该软链 mtime 是否稳定；或查 `dmesg`/`/var/log` |


---

## 附：本次审计用过的主要证据命令（可复现）

```
# 无 Linux 驱动（E1/E4）
grep -rl --include='*.c' --include='*.h' -e MODULE_LICENSE -e super_operations \
     -e file_operations -e 'struct inode' <14 个候选目录>
# 无 Linux 路径（E2/E3）
for b in $(git for-each-ref --format='%(refname)' refs/heads refs/remotes); do
  git ls-tree -r --name-only $b | grep -iE 'linux|fuse|\.ko$'; done | sort -u
# 最薄适配最小集（§3.1）
grep -n 'host_alloc\|alloc_clusters\|free_clusters\|query_states\|space_used\|now_ns' tools/stfs_use.c
# 单一解释者（§5 L1）
sed -n '1644,1676p' 40-元数据引擎/meta.h ; grep -n 'alloc_walk_used' tools/stfs_use.c
# Windows 五件事（§四）
grep -n 'DriverEntry\|MOUNTDEV\|VERIFY_VOLUME\|IoRegisterDeviceInterface\|DriverUnload' windows-driver/stfs_win.c
```
