# StFS Linux 薄层（linux-driver/）

> 状态（2026-11-14 更新）：**已在真内核上挂载**。QEMU + `6.8.0-149-generic`（T20 同一棵树）里
> `insmod stfs_linux.ko` + `mount -t stfs /dev/vda1 /mnt` 成功，裁定 R2（SMART 周期采集）按**当时的默认**
> 60000 ms 连跑 4 拍、间隔 61.4 s，`verify/smart_periodic_evidence.py` **PASS**。
> ★2026-12-16 起默认周期改为 **300000 ms**（30 的 `STFS_ST_SMART_DEFAULT_POLL_INTERVAL_MS`，与 Windows 同值）
> —— 复现那次 PASS 需显式传 `smart_poll_ms=60000`，校验器加 `--nominal-ms 60000`。
> 复现步骤、QEMU 命令行与全部踩坑见 **`RUNBOOK-linux-runtime.md`**。
> **仍未做/仍坏的**：`ls /mnt` 报 `Bad file descriptor`（readdir 路径，如实登记）；负对照
> `verify/negctl_kernel_hdr.sh` 仍未真跑；P0-10 的 5.15/6.1/6.6 三树矩阵仍只跑了 6.8 这一棵。
> 用户态转译表**已用 MSVC /std:c11 编译并运行**（§2）。
> 设计文档：`../handoff-2026-11-11/blocks/drv-linux.md`（薄层设计 / 拆除配对 / 转译表 / P0-1…P0-10）。

## 0. 工具链事实（实测，不是推测）

| 工具 | 本机 | 用途 |
|---|---|---|
| gcc / clang / zig / make / cc | **ABSENT**（Get-Command 全空） | 内核模块构建需要它们 |
| 内核树 / /lib/modules/*/build | **没有**（Windows 宿主） | `make M=` 必须有 |
| MSVC cl 14.44（`F:/DSH/vs/VC/Auxiliary/Build/vcvars64.bat`） | **有**，`/std:c11` 可用 | 只编用户态部分 |
| python 3.12 | 有 | `verify/static_check.py` |

⇒ **结论**：上表是**本机（Windows 宿主）**的事实 —— 所以内核态的真编译不在本机跑，而在 WSL 上由 Lead 代跑。
现在内核态（`stfs_linux_*.c`）**已真编译通过**（`.ko` 已产出），但**未加载、未挂载** ⇒ 任何人不得把它当「能用了」。
「编过了」与「能用了」是两件事，中间隔一次挂载 + 一次拆除配对（§1 的 `put_super` 顺序只有运行期能验）。
用户态（`usermode/`）真编真跑，见 §2。

## 1. 目录与职责

| 文件 | 职责 | 对应计划步 |
|---|---|---|
| `stfs_linux_main.c` | `module_init/exit`、`register_filesystem`、inode cache 生命周期 | P0-1 |
| `stfs_linux_dev.c` | bio 设备后端：超时、u64 地址域、短传输前缀、discard/TRIM | P0-2 |
| `stfs_linux_sb.c` | `fill_super` / `put_super` / `statfs` / `sync_fs`、卷识别 | P0-3 / P0-8 |
| `stfs_linux_inode.c` | `inode_operations` / `file_operations` / `address_space_operations` | P0-4…P0-7 |
| `stfs_linux.h` | 共享定义、`STFS_LIB()` 锁宏、状态码→errno 表 | — |
| `stfs_linux_platform.h` | **债务 D1/D2 的唯一落点**：路 A 的三个库内部头 | — |
| `usermode/` | 纯 C11 转译表 + 可运行判据 | §2 |
| `verify/static_check.py` | 静态判据（带 `--self-test` 变异） | P0-10 |
| `verify/build_check.py` | **可编判据**（正向编译 + 两段式负对照 + 用户态 + 静态判据） | P0-10 |
| `verify/selftest.sh` | 真机挂载/拆除判据（需要 Linux 客机 + 模块） | P0-1/3/4/8/10 |

## 2. 已编译并运行的部分（可复现）

```bat
call F:/DSH/vs/VC/Auxiliary/Build/vcvars64.bat
cl /nologo /std:c11 /W4 /Fe:build\test_errno_map.exe /Fo:build\ /I fs-api-design /I linux-driver/usermode linux-driver/usermode/stfs_errno_map.c linux-driver/usermode/test_errno_map.c
build\test_errno_map.exe
```

实测结果（2026-11-11）：**零 warning，退出码 0，PASS（fails=0）**，19 条断言全绿，含负对照
（未映射码 ⇒ `-EIO` + 记一次日志；若改成静默返回 0，本判据必红）。

**这条判据证明的是**：状态码→errno 转译表正确、且未映射码不静默。
**它不证明**：驱动能挂载。差一个 VFS 层（同 `AUDIT-LINUX.md:304` 的口径）。

### 2b. 属性/ACL/xattr 转译核心（2026-12-21，属性并集 v2 · Linux 侧；宿主机可编译可跑）

- 文件：`usermode/stfs_attr_translate.h` / `usermode/stfs_attr_translate.c`（纯 C11，无内核头；
  只依赖 `stfs.h` 的常量/状态码）；判据 `usermode/test_attr_translate.c`（独立 `main`）。
- 范围（对应 `docs/ATTR-UNION-DESIGN-2026-12-21.md` §3）：
  ① xattr blob 链编解码（`ATTR_BLOB_XATTR` 载荷：magic `XAT1` + count + 条目 `{name_len,val_len,name,val,pad4}`，
     上限 32 KiB；读/写/删/校验；容量不足 `BUFFER_TOO_SMALL` 不半写；损坏 `CORRUPT`）；
  ② `user.stfs.*`（hidden/system/archive/temporary/offline/not_indexed）↔ `special_bits` 双向同步
     （值 `"1"/"0"`；无关 xattr 原样保留；非法值 `INVALID_ARG` 且 special 不变）；
  ③ POSIX ACL xattr（`system.posix_acl_access` v2）↔ mode 权限位（group 位有 MASK 取 MASK；
     setuid/setgid/sticky 由 mode 保留；非法 tag/缺项/长度不符拒）；
  ④ Windows self-relative SD 的 DACL **只读归一** → owner/group/other 允许位
     （owner/group SID 匹配 + Everyone=S-1-1-0；allow ACE 掩码归一 rwx；deny/未知 SID 留在 SD 不丢；
     无 DACL `NOT_FOUND`、损坏 `CORRUPT`）。
- **未做（如实）**：内核 VFS 回调尚未接线（`stfs_linux_inode.c` 的 getattr/setattr 的 mode/uid/gid
  持久化与 xattr handler 未改；需在 Linux 内核构建环境验证）；`mode → SD` 写回（需 SID 生成/idmap）；
  DACL deny/对象 ACE 优先级；SACL/EFS/压缩（设计 §6 不支持）。
- 复现（本机无 gcc/cl，用 zig cc 真编译真跑，2026-12-21 实测 61 项 0 失败）：

```bat
F:\Workspace\.tools\ziglang\zig.exe cc -std=c11 -Wall -Wextra -I fs-api-design -I linux-driver/usermode ^
    linux-driver/usermode/stfs_attr_translate.c linux-driver/usermode/test_attr_translate.c -o test_attr_translate.exe
test_attr_translate.exe   => test_attr_translate: checks=61 fails=0 / PASS
```

## 3. 内核模块怎么编（本机做不到）

> **更正（2026-11-12 真编译）**：本节原写「`-ffreestanding` 是必红点的对策」，**这句已不成立**。
> `lib-20-30` 给 `20/safepath.h` 加了 `__KERNEL__` 档（用 `<linux/string.h>`），该档排在 hosted 档之前
> ⇒ 内核构建走不到 `<string.h>`。实测把 `Makefile` 那行注释掉**照样出 `.ko`**（4066616 B / 0 error）
> ⇒ `-ffreestanding` **保留但必要性未被证明**，也不再是 T20 的验收依据。
>
> T20 真正的两个红点都在别处：① kbuild 的 `-nostdinc` 没补回编译器自带 freestanding 头
> ⇒ 修在 `Makefile` 的 `-isystem $(shell $(CC) -print-file-name=include)`；② 内核 `<linux/types.h>`
> 与 gcc `<stdint.h>` 的 `int64_t` 类型模型冲突 ⇒ 修在 `fs-api-design/stfs.h` 的 `__KERNEL__` 档。
> 现行负对照打承重环：`verify/negctl_kernel_hdr.sh`（把 `safepath.h` 的 `__KERNEL__` 档改回 `<string.h>` ⇒ 必须红）。

```sh
make -C /lib/modules/$(uname -r)/build M=$PWD modules
```

需要 5.15 / 6.1 / 6.6 三棵 LTS 树（P0-10）。`Makefile` 已给 `obj-m` 与 `verify` 目标。

> **矩阵覆盖如实说**：到目前为止只在 WSL 上 apt 装的 `linux-headers-generic` **那一棵树**上跑过（多轮，见 `03-交接记录-drv-linux.md` 阶段十三/十四）；
> P0-10 要的 5.15 / 6.1 / 6.6 **另外两棵没跑过**。一棵树绿 ≠ 矩阵绿 —— 内核 API 在这几版之间有过删除（第 8 轮就撞过一次「符号在这个内核版本里被删了」，改用 `copy_to_iter` / `copy_from_iter`）。

## 4. 已知债务（Lead 裁定：可接受，但必须登记）

| 债 | 内容 | 收口 |
|---|---|---|
| D1 | **五包**：`stfs_linux_platform.h` 直接 include `20/safepath.h`+`30/storage.h`+`40/meta.h`+`50/journal.h`+「05 的 `footprint_internal.h`（空闲渗透桥，A3 接入）」，自己构造 `stfs_sp_device_t`；`Makefile` 里三条 `-I` 是它的机器可读形态，`50` 经 `stfs_linux_health.c`（裁定 2/4 默认开）进来 | 将来水泥的 Linux 对等物（收口后 `-I` 整段删除） |
| D2 | 静态链接 GPL 核心进模块（许可口径见仓库根 `LICENSING.md`，**待确认**） | 同上 |
| D3 | `volume_ctx_bytes`（API v1.8.0）落地前，ctx 尺寸取 40 私有类型 | Lead |

**禁止**的绕法：在驱动里发明第二套设备通道（Lead 2026-11-11 明确禁止）。

## 5. 本骨架里明确没做的（不许当已实现）

- `stfs_linux_inode.c` 的 `read_folio`：**真实现**（越过 EOF 补零、`kvmalloc` bounce 到线性缓冲、`memcpy_to_folio` + `folio_mark_uptodate`；库回多于页长 ⇒ `-EIO` 不静默截断）。
  `writepages`：**仍是空实现，直接 `return 0`**（TODO P0-7）—— 写走 `write_iter` 直通库、页从不置脏，所以回写路径实际不走；
  但「返回成功却不写」这个形状本身是债，不许读成已实现。
- ~~`iget` 里按 `file_id` 取属性~~ **已接**：v1.11.0 的 `file_query(volume, file_id, out)`（见 §7）。
- `dir_enum` 的 `stfs_cursor_t` 字段名（`pos`）未核（TODO P0-4）。
- `dir_rename` 的 `on_conflict` 具体策略码未核（TODO P0-7）。
- 超时后 bio 放生用的是栈上 ctx，正式实现需改堆上 + 引用计数（TODO P0-2）。
- `discard` 的错误细分只到 `STFS_ERR_CORRUPT`（TODO P0-2）。

## 6. 判据

```sh
python3 verify/static_check.py             # 跑检查
python3 verify/static_check.py --self-test # 跑检查 + 逐条变异（证明门禁有牙）
```

**`--self-test` 的语义**（照 `AUDIT-LINUX.md:271` 的 L8）：对每条检查注入一个已知违规，
若该检查仍然绿 ⇒ 直接报「无牙」并失败。**永远不许用开关把红换成绿。**

### 6.1 可编判据（在 Linux 上一键跑）

```sh
python3 verify/build_check.py                       # 默认用 /lib/modules/$(uname -r)/build
KDIR=/usr/src/linux-headers-6.1.0 python3 verify/build_check.py
```

退出码语义：**0=全绿 / 1=有红 / 2=环境不具备**（2 既不是绿也不是红，不许当 PASS）。
它做四件事：正向 `make modules` → **两段式负对照**（副本未注入必须编过 = 2a；注入语法错误必须编不过 = 2b；2a 不成立就不给 PASS，避免"因为找不到头文件"造成的假有牙）→ 用户态 gcc `-Werror` 编译并运行 → `static_check.py --self-test`。

> 本机实测：**只跑到了第 0 步**（Windows 宿主 + WSL 被拒），输出 `环境不具备，exit 2`。
> 即：脚本的探测与退出码语义是**验证过的**，编译段**未验证**。

> **两种负对照不要混**：上面 2a/2b 是**工装罐** —— 它证明「这个构建真的会失败」，不证明任何具体一环承重。
> 打**承重环**的是 `verify/negctl_kernel_hdr.sh`：把 `safepath.h` 的 `__KERNEL__` 档改回 `<string.h>` ⇒ 必须红。
> 原「注释 `-ffreestanding` ⇒ 必须红」已实测失效（见 §3 的更正），不许再拿它当验收的另一半。

> **`build_check.py` 的定位（2026-11-12 起）**：T20 之后模块**必须带库对象**（`libsrc.mk` 由 `t20_build.sh` 生成、库 `.c` 拷进模块目录），
> 而本脚本不拷库源 ⇒ 它的 `make modules` 段按构造只会停在 undefined 符号上。
> ⇒ 可编判据以 `verify/t20_build.sh`（正向）+ `verify/negctl_kernel_hdr.sh`（负对照）为准；本脚本保留的是 2a/2b 工装罐与用户态段。

### 6.2 B5「驱动零包内头」的现状（2026-11-12 判据改严后实测）

**判据口径**（Lead 改严后）：驱动只许 include ① 公开 API `stfs.h`、② 集成层头、③ 自己的头；
`linux-driver/stfs_linux_platform.h` 是**契约级唯一例外**。
（改严的原因：原白名单把 `meta.h` / `journal.h` 当公开头 ⇒ 会放过真实债务，是 design-audit 抓到的。）

**实测**（`grep '#include "'` 全量核过 `stfs_linux*.c` 与 `stfs_linux*.h`）：

| 文件 | 包内头 |
| :--- | :--- |
| `stfs_linux_main.c` / `_dev.c` / `_sb.c` / `_inode.c` / `_health.c` | **0**（都只 include 自己的 `stfs_linux.h`） |
| `stfs_linux.h` | **0**（`stfs.h` + 自己的 `stfs_linux_platform.h`） |
| `stfs_linux_platform.h` | **4**（`safepath.h` / `storage.h` / `meta.h` / `journal.h`）—— 这就是 D1 |

⇒ **Linux 侧零库内部头债务（实测）**：B5 台账（仓库根 `verify/driver-internal-debt.txt`）里 **Linux 驱动 0 行**；
Windows 侧 **5 行**（`safepath.h` / `storage.h` / `meta.h` / `stfs_block_alloc.h` / `journal.h`，均 `owner=drv-win`）。
**除 `platform.h` 这一个契约级例外，Linux 驱动零包内头** —— 对比 Windows 侧仍是逐文件穿透。
这是 Linux 相对 Windows 的**结构性优势**，值得写下来。

⚠️ **两本账不许混**（混了就出假绿）：

| 账 | 管什么 | Linux 现状 |
| :--- | :--- | :--- |
| B5 台账 `verify/driver-internal-debt.txt`（仓库根） | 驱动**文件**直接 include 库内部头 | **0 行** —— `platform.h` 是契约级唯一例外，故不入账 |
| D1 债务（本文件 §4） | `platform.h` 这个例外**本身**（它 include 4 个内部头） | **仍欠**，收口 = 水泥的 Linux 对等物 |

白名单不是豁免权，是**标注** —— 收口后 `platform.h` 必须回到 0，`Makefile` 的三条 `-I` 整段删除。

### 6.3 判据纪律：**判据看不见的债务 = 不存在**

D1 债务的「机器可读形态」不是 `platform.h` 里那句注释，而是 `verify/static_check.py` 的 C05。
2026-11-13 实测漏过一次：D1 早从 3 包涨到 4 包（`journal.h`），而 C05 的 targets 只列了
`safepath/storage/meta` 三个 —— **那条债务判据看不见**，gate 一直是绿的。

⇒ 以后新增 D1 债务（任何「薄层 include 库内部头」）按这四步走：

1. **先问一句：它在 C05 的 `c05_targets()` 里吗？** 不在就先补 targets，再加 include。
   顺序反过来（先加 include 再补 targets）就会出现「已经越界、判据却绿」的窗口。
2. **targets 加了名字不算完**：C05 现在每次运行都拿每个 target 造一份合成语料（在 `.c` 里
   include 它），**必须报红**；不红就直接报「判据无牙」。加名字而不自证，只是让清单变长。
3. **反面也要咬**：`platform.h` 是唯一例外 —— 合成语料里把同一个头写进 `platform.h` 不许报红，
   否则判据会逼着人把债务藏到别处。
4. **债务行与判据同一次提交里改**。只改注释不改 targets，等于让下一个人相信一个瞎的判据。

> 这条的适用范围不止 D1：任何「清单式判据」（`wired-baseline.txt`、`header-surface-internal.txt`、
> `libsrc.manifest`）都一样 —— **清单里的每一项，都要有人证明它真的会被判据咬到**。

## 7. 已接的 v1.11.0 三入口（B2a）

| 入口 | 换掉了哪处绕法 | 位置 |
|---|---|---|
| `volume_identify` | 不再「靠 `volume_open` 失败码猜卷识别」；三态可分辨：不是我的卷 ⇒ `-EINVAL`，我的卷但坏 ⇒ `-EUCLEAN` | `stfs_linux_sb.c` 的 `stfs_linux_identify`（**先识别、后开卷**） |
| `file_query` | 不再「靠 lookup 顺手带 attrs」；`iget` 与无句柄的 `getattr` 都能按 `file_id` 取真属性 | `stfs_linux_inode.c` 的 `stfs_linux_iget` / `stfs_linux_getattr` |
| `dir_close` | 不再「目录句柄借了不还」；`evict_inode` 按句柄种类归还（根句柄 = 卷句柄，**不还**） | `stfs_linux_inode.c` 的 `stfs_linux_evict_inode` |

判据：`static_check.py` 的 C06 转译表从 18 行涨到 **21 行**，并改成**逐行变异**（每行单独注入违规，必须单独红）—— 实测 `21/21 行有牙`。

## 8. T20 构建脚本（库源编进模块）

第 9 轮 modpost 报 `stfs_query_interface` undefined ⇒ **库必须编进模块**（内核模块不能调用户态库）。
kbuild 的复合对象只认模块目录下的源，所以库 `.c` 要拷进来。这一步由脚本串起来：

```sh
./verify/t20_build.sh                 # 同步仓库 → 拷库源 → 生成 libsrc.mk → make → 报告
./verify/t20_build.sh --add <符号>     # 找到定义该符号的库源，追加进清单（下一轮）
./verify/t20_build.sh --list          # 看当前清单
```

- 内核树：脚本按「**有 Makefile** 才算完整树」自动挑（`/lib/modules/$(uname -r)/build` 在 WSL 下常只有 `include/`）；也可 `KDIR=... ` 覆盖。找不到就 `exit 2`（环境不具备）。
- 清单：`libsrc.manifest`（每行 `<包目录>/<文件>.c`，相对仓库根）；初始只有 `05-API装配层/assembly.c`。
- 生成的 `libsrc.mk` 被 `Makefile` 用 `-include` 引入；**不在清单里的库源不会编**。
- 推进方式：每轮看报告里的 `undefined 符号 <- 定义所在文件`，`--add` 后重跑 —— 按符号闭包走，比一次全加好定位。

> **本机（Windows 宿主）跑不了**：无 `sh`、无内核树、WSL 被拒（`Wsl/E_ACCESSDENIED`）⇒ 本脚本由 Lead 在 WSL 上代跑。
> 截至 2026-11-12 已实跑多轮（每轮的错因与修法见 `F:/Workspace/STFS-COORD/03-交接记录-drv-linux.md` 的阶段十三/十四），
> 最近一轮判据：`make` 退出码 0 / `error` 数 0 / `.ko` 4374136 B / 29 个库对象 / `清单有效行 = 29 ；实际 lib_p*.c = 29`。
> **跑得通 ≠ 符号闭包已到零**：下一批仍按 `--add` 一条一条推进，每加一个都要重跑这三条判据。