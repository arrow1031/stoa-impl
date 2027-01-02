# ntfs-io —— 不挂载、不用 nbd，直接按路径读写 VHDX 里的 NTFS

> 2026-12-14 实测。人类点名的两个轮子：`rust-img-vhdx` + `rust-fs-ntfs`。

## 结论（三句话）

1. **读可行**：`ntfs-io <img> cat /Windows/System32/config/SYSTEM -o SYSTEM` 取出 11,010,048 B，
   sha256 `e970b3e6c8bd6a8305a2484a7ab7a636d04cf0b731d8cc5be2282bbcfacb2dea`（2026-12-14 03:44 的快照）。
   独立复核：`qemu-img convert` 出 raw + `ntfs-3g` 读同一路径，**逐字节相同**。
2. **写可行**，而且**不需要**“新文件 ≤ 原 $DATA 大小”这个限制：
   `put /stfs/stfs.sys` 把 700,288 B 的旧文件换成 705,408 B 的新文件（$DATA 从 171 簇扩到 173 簇，
   Allocated 700,416 → 708,608），读回 sha256 `e74780bd6e0d18c2ef2d17573d8414a4d9601c110c8527aa4f32227f76e45614`，
   与源文件 `cmp` 通过。库自己改 `$Bitmap`、重写 `$DATA` 的 data run、重建 MFT 记录、刷新父目录 `$I30` 里的大小。
3. **全程没有挂载、没有 nbd、没有盘符、没有卷、没有块设备**。只有三个用户态进程读一个普通文件：
   `ntfs-io`（本工具）、`qemu-img`（复核）、`ntfs-3g`（复核，走 FUSE）。

## 方案：三个 crate，各管一段

| 层 | 轮子 | 干什么 |
| --- | --- | --- |
| 镜像 | `rust-img-vhdx`（库名 `img_vhdx`） | 解析 VHDX 的 header / region / metadata / BAT。读按块查表；写在文件尾部追加块、经镜像自带日志提交 BAT、再轮换 header |
| 抽象 | `rust-fs-core` | 两者共用的 `BlockRead` / `BlockDevice`；`OwnedRwSlice` 把 NTFS 分区从整盘里切出来 |
| 文件系统 | `rust-fs-ntfs`（库名 `fs_ntfs`） | NTFS 语义：`$MFT`、目录索引 `$I30`、`$DATA` 的 data run、`$Bitmap` 分配、记录重建、属性扩容 |

桥接点是 `fs_ntfs::fs_core_bridge::CoreDevice` —— 它的注释写得很清楚：
“wrap any `fs_core::BlockDevice` … **This is the path that lets ntfs mount a partition that lives inside a virtual disk image**”。
于是 NTFS 层完全不知道自己下面是个 VHDX 而不是块设备。

数据流：

```
NTFS 路径  /stfs/stfs.sys
   │  fs_ntfs::read::resolve_path  → MFT 记录号
   │  fs_ntfs::read::read_stat     → $DATA 逻辑大小
   ▼
fs_ntfs::BlockIo  (read_exact_at / write_all_at / sync)
   │  fs_core_bridge::CoreDevice
   ▼
fs_core::BlockDevice  ← OwnedRwSlice(整盘设备, 分区起点 122,683,392, 长 136,443,854,848)
   │
   ▼
img_vhdx::VhdxReader  (read_at / write_at / flush)
   │  BAT: 虚拟块号 → .vhdx 文件内偏移；写时按需分配块
   ▼
F:\Workspace\vm\win11\win11-baked.vhdx   ← 一个普通文件，pread/pwrite
```

## 为什么它不碰宿主存储栈

* 打开镜像是 `File::open` / `OpenOptions::read(true).write(true)`，之后全是 `seek + read_exact / write_all`。
* VHDX 的块映射由 `img_vhdx` 在用户态算：BAT 每项 8 字节，低 3 位是块状态，高位是文件内偏移（单位 MiB）。
* NTFS 的元数据由 `fs_ntfs` 在用户态解析和改写：`$MFT` 记录、`$I30` 索引、`$Bitmap` 位图、`$DATA` 的 mapping pairs。
* 没有 `Mount-DiskImage`、没有 `diskpart`、没有 `qemu-nbd`、没有 `losetup`、没有 `/dev/sdX`。
  宿主侧看不到盘符、看不到卷、看不到块设备 —— 只有一个被读写的 `.vhdx` 文件。
* 复核用的 `ntfs-3g` 是 FUSE（`mount` 里显示 `type fuse (ro,...)`），设备参数也是一个**普通文件** `part.raw`，
  不是块设备；`qemu-img` 同样是纯用户态。

## 写入的安全性前提（重要）

**“新文件必须 ≤ 原 $DATA 大小”这个前提不需要。** `fs_ntfs::write::write_file_contents_io` 对非驻留 `$DATA`
会走 `replace_file_contents_io`：先 `grow_nonresident_io` 扩容（改 `$Bitmap`、改 mapping pairs、必要时重建记录），
再从偏移 0 覆盖写。本次就是这样把 700,288 B 换成 705,408 B 的。

真正的安全性前提是这几条（工具里逐条落实，违反就拒绝写而不是硬写）：

1. **卷不能是 dirty**。`fsck::prepare_rw_mount_io` 见 `$Volume` 的 dirty 位就拒绝 RW 挂载 ——
   实测原卷就是 dirty，第一次 `put` 直接被拒：
   `prepare rw mount: dirty NTFS volume: read-write mount refused; the dirty flag asks for the whole volume to be checked`。
   工具因此提供 `clear-dirty`（= Windows 挂载时 / `ntfsfix` 那一步），它只在 `$LogFile` **没有待重放事务**时才允许；
   有事务就拒绝，宁可不写也不丢未提交事务。
2. **`$LogFile` 不能有待重放事务**。默认拒绝；确知镜像不会从休眠/Fast Startup 恢复时，才可显式 `--replay-log`
   按 Windows 崩溃恢复那样先重放。
3. **卷上必须有足够空闲簇**。本次总 33,311,487 簇、`$DATA` 从 171 簇扩到 173 簇，绰绰有余。
   分配失败时库会报错；只有一种情况会“先清空再重写为一段连续 run”（属性里放不下新 mapping pairs），
   那一步若再失败会留下空文件 —— 错误信息会明说。
4. **VHDX 必须是 dynamic/fixed，且不是 differencing**。`img_vhdx` 对 differencing / 部分存在的块按名字拒绝。
   写要经镜像自带日志提交 BAT，所以镜像的日志区必须可重放。
5. **目标是普通文件**，不能是元文件（`$MFT` 之类库会 `refuse_metafile`），也不能是压缩/加密的 `$DATA`。
6. **先副本后原图**。本次全部写操作都在 `/root/work/img/test.vhdx`（原图 16,852,713,472 B 的完整拷贝）上做，
   原图没有被本工具以可写方式打开过。

## 复现命令（全部实测过）

```sh
# 0) 编译（target 放 ext4，别放 drvfs）
cd /mnt/f/Workspace/nxfs-impl-wt-rename/tools/ntfs-io
CARGO_TARGET_DIR=/root/work/target cargo build --release
BIN=/root/work/target/release/ntfs-io
IMG=/mnt/f/Workspace/vm/win11/win11-baked.vhdx

# 1) 读：取 SYSTEM hive
$BIN $IMG info                       # 分区起点/长度、簇大小、卷版本
$BIN $IMG cat /Windows/System32/config/SYSTEM -o /root/work/out/SYSTEM
sha256sum /root/work/out/SYSTEM

# 2) 写：先复制，再在副本上写
cp --sparse=always $IMG /root/work/img/test.vhdx
$BIN /root/work/img/test.vhdx check          # 基线：0 findings，但 dirty=true
$BIN /root/work/img/test.vhdx put /stfs/stfs.sys payload.sys   # 被拒：dirty
$BIN /root/work/img/test.vhdx clear-dirty    # 清 dirty 位（$LogFile 干净才允许）
$BIN /root/work/img/test.vhdx put /stfs/stfs.sys payload.sys   # 成功
$BIN /root/work/img/test.vhdx stat /stfs/stfs.sys              # size = 705408
$BIN /root/work/img/test.vhdx cat /stfs/stfs.sys -o readback.sys
sha256sum payload.sys readback.sys && cmp payload.sys readback.sys

# 3) 独立复核（两个跟本工具毫无关系的实现）
qemu-img check -f vhdx /root/work/img/test.vhdx
qemu-img convert -f vhdx -O raw /root/work/img/test.vhdx /root/work/img/test.raw
dd if=/root/work/img/test.raw of=/root/work/img/part.raw bs=1M skip=117 count=130121 conv=sparse
ntfs-3g -o ro /root/work/img/part.raw /mnt/vfy
sha256sum /mnt/vfy/stfs/stfs.sys /mnt/vfy/Windows/System32/config/SYSTEM
umount /mnt/vfy
```

## 实测输出

```
$ ntfs-io $IMG info
label          = 
cluster_size   = 4096
total_clusters = 33311487
total_bytes    = 136443854336
ntfs_version   = 3.1
（stderr）ntfs-io: vdisk=137438953472 B, ntfs partition at 122683392 (len 136443854848 B), rw=false

$ ntfs-io $IMG cat /Windows/System32/config/SYSTEM -o SYSTEM
wrote 11010048 bytes from /Windows/System32/config/SYSTEM to /root/work/out/SYSTEM
real 0m0.553s
$ sha256sum SYSTEM
e970b3e6c8bd6a8305a2484a7ab7a636d04cf0b731d8cc5be2282bbcfacb2dea  SYSTEM
$ head -c 16 SYSTEM | od -An -tx1
 72 65 67 66 50 1e 00 00 50 1e 00 00 00 00 00 00     <- "regf"，合法注册表 hive

# ---- 写 ----
$ ntfs-io test.vhdx put /stfs/stfs.sys payload.sys
ntfs-io: prepare rw mount: dirty NTFS volume: read-write mount refused; ...   (exit=1)
$ ntfs-io test.vhdx clear-dirty
dirty flag cleared: true
$ ntfs-io test.vhdx put /stfs/stfs.sys payload.sys
wrote 705408 bytes to /stfs/stfs.sys
$ ntfs-io test.vhdx stat /stfs/stfs.sys
path       = /stfs/stfs.sys
record     = 115637
size       = 705408
is_dir     = false
attributes = 0x20

$ sha256sum payload.sys readback.sys
e74780bd6e0d18c2ef2d17573d8414a4d9601c110c8527aa4f32227f76e45614  payload.sys      (705408 B)
e74780bd6e0d18c2ef2d17573d8414a4d9601c110c8527aa4f32227f76e45614  readback.sys     (705408 B)
CMP: IDENTICAL

# ---- 一致性 ----
$ ntfs-io test.vhdx check
dirty            = false
logfile_empty    = false
logfile          = Clean(MarkedClean)
records_scanned  = 123732
clusters_scanned = 33311487
findings         = 0 []          <- 位图账、交叉链接、run list、MFT 镜像全过
$ qemu-img check -f vhdx test.vhdx
No errors were found on the image.

# ---- 独立实现复核（ntfs-3g，读的是 qemu-img 转出来的 raw）----
$ mount | grep vfy
/root/work/img/part.raw on /mnt/vfy type fuse (ro,relatime,user_id=0,group_id=0,allow_other)
$ ls -l /mnt/vfy/stfs/stfs.sys /mnt/vfy/Windows/System32/config/SYSTEM
-rwxrwxrwx 1 root root   705408 Dec 14 03:49 /mnt/vfy/stfs/stfs.sys
-rwxrwxrwx 1 root root 11010048 Dec 10 11:39 /mnt/vfy/Windows/System32/config/SYSTEM
$ sha256sum /mnt/vfy/stfs/stfs.sys /mnt/vfy/Windows/System32/config/SYSTEM
e74780bd6e0d18c2ef2d17573d8414a4d9601c110c8527aa4f32227f76e45614  stfs.sys      <- 与源文件一致
e970b3e6c8bd6a8305a2484a7ab7a636d04cf0b731d8cc5be2282bbcfacb2dea  SYSTEM        <- 与 ntfs-io 取出的字节一致

# ---- 写后的 $DATA 布局（ntfsinfo，第三方实现）----
$ ntfsinfo -F /stfs/stfs.sys part.raw
Dumping attribute $DATA (0x80) from mft record 115637
        Resident:                No
        Data size:               705408 (0xac380)
        Allocated size:          708608 (0xad000)      <- 173 簇 × 4096
        Initialized size:        705408 (0xac380)
```

写前 / 写后 MFT 记录对比（`record` 子命令导出，`dump_filename.py` 解析）：

```
写前  FILE_NAME parent=115636 alloc=700416 real=0 ns=3 name='stfs.sys'
      DATA nonresident data_size=700288 alloc_size=700416
写后  FILE_NAME parent=115636 alloc=700416 real=0 ns=3 name='stfs.sys'
      DATA nonresident data_size=705408 alloc_size=708608
```

（文件自身 `$FILE_NAME` 里那份尺寸是 Windows 在最后一个句柄关闭时刷新的缓存，写前 `real` 就是 0；
`dir`/Explorer 枚举用的是父目录 `$I30` 里的那一份，库在 `refresh_directory_entry_sizes_io` 里已经按新尺寸刷新。）

### 附：用真实驱动字节再写一遍（同尺寸覆盖）

镜像里后来出现了真正的 705,408 B 新驱动（见文末“原图是活的”），把它原样再写一遍、再读回：

```
$ sha256sum stfs.orig.now.sys            # 从当前原图取出的真实驱动
d58fd411ea451f0e0b06bc8e4437f8fe267f26d4c269515ed96693619551ef4b  (705408 B)
$ ntfs-io test.vhdx put /stfs/stfs.sys stfs.orig.now.sys
wrote 705408 bytes to /stfs/stfs.sys
$ ntfs-io test.vhdx cat /stfs/stfs.sys -o readback2.sys && cmp ...
d58fd411ea451f0e0b06bc8e4437f8fe267f26d4c269515ed96693619551ef4b  readback2.sys
CMP: IDENTICAL
$ ntfs-io test.vhdx check | tail -3
records_scanned  = 123732
clusters_scanned = 33311487
findings         = 0 []
$ qemu-img check -f vhdx test.vhdx
No errors were found on the image.
```

这一笔是**同尺寸覆盖**（705,408 → 705,408，不触发扩容）；上面那笔 700,288 → 705,408 才是扩容路径。
## 没有采用的方案

* **B（FUSE 把 VHDX 暴露成文件式块设备 + ntfs-3g）**：技术上可行，但要多一层；本次只把它当**复核**用
  （`qemu-img convert` → raw → `ntfs-3g`）。它同样不碰宿主存储栈，但需要 15 GB 中转文件、`/dev/fuse`。
* **C（自己写最小 NTFS 解析）**：`tools/ntfs.py` 就是这条路，2026-12-11 的记录写明它在 7 个已知魔数文件里错了 5 个
  （`notepad.exe` 读到 PE 中间、SYSTEM hive 读到 0 B）。**不可行**，别再修它 —— 换成熟实现。
* **`tools/vhdx-ntfs.sh`（qemu-nbd + 内核块设备）**：人类明确禁用，本次一次没用。

## 已知边界

* 只处理 unnamed `$DATA` 主数据流；命名流有 `write_named_stream_io`，本 CLI 没接。
* 压缩 / 加密的 `$DATA` 不支持（库不写这两种）。
* differencing VHDX、部分存在的块：`img_vhdx` 拒绝。
* `ls` 不显示文件大小（`read::DirEntry` 只带名字/记录号/是否目录，尺寸在 `$DATA` 里，要 `stat` 逐个查）。
* 写会在 MFT 记录、`$Bitmap`、父目录 `$I30` 上留下正常的时间戳/序列号变化 —— 这是写文件的应有结果，不是损坏。

## 文件清单

* `Cargo.toml` —— 三个依赖，版本写死。
* `src/main.rs` —— 约 300 行的 CLI：`info` / `ls` / `stat` / `cat` / `put` / `mkdir` / `rm` / `check` / `clear-dirty` / `record`。
* `make_payload.py` —— 生成 705,408 B 的写入测试载荷（现网 stfs.sys 700,288 B + 5,120 B 尾标）。
* `dump_filename.py` —— 解析 MFT 记录里的 `$FILE_NAME`，用来对比写前/写后。

## 注意：原图是活的

本文件写下的 sha 都带时间戳。2026-12-14 03:44 之后原图 `win11-baked.vhdx` 被**别的进程**改过：
mtime 从 03:31 变成 03:54:53 / 03:55:31，`/stfs/stfs.sys` 变成 705,408 B（sha `d58fd411…`，是真正的 PE 驱动，不是本工具的测试载荷），
`/Windows/System32/config/SYSTEM` 的 sha 也从 `e970b3e6…` 变成 `2ef73627…`。
本工具从未以可写方式打开原图；这些变化来自别处，动原图前请先确认还有谁在写它。