# StFS Linux 薄层 —— 真机运行期 RUNBOOK（QEMU + 6.8.0-149-generic）

> 唯一目的：让别人从零重跑出裁定 R2（SMART 周期采集）的运行期证据。每一步都是实测事实，
> 踩过的坑集中在 §9。证据本体与校验命令见 §7，被判据接受的那次 PASS 原文见 §8。

---

## 0. 结论先行（本次实测，2026-11-14）

- 内核：`6.8.0-149-generic`（Ubuntu noble-updates，x86_64；仓库 T20 已验证过的那棵树）
- 方式：QEMU（Windows 版 11.1.0）+ `-kernel/-initrd` 直启 + 最小 initramfs（busybox-static，不用 Alpine 用户态）
- 结果：`mount -t stfs /dev/vda1 /mnt` 成功；SMART 周期任务按 **60000 ms**（当时的默认值；
  ★2026-12-16 起默认改为 300000 = 30 的口径，复现时须显式传 `smart_poll_ms=60000`）连跑 4 拍，
  间隔 61.4 s / 61.4 s / 61.4 s；`verify/smart_periodic_evidence.py` PASS（原文在 §8）
- 证据文件：`F:/Workspace/vm/r2/smart_evidence.log`（客机 dmesg 原文）、
  `F:/Workspace/vm/r2/smart_evidence.meta`（模块 sha256 / 内核 / 提交 / 复现命令）
- 已知仍坏一处（如实登记，未修）：挂载后 `ls /mnt` 报 `Bad file descriptor`（readdir 路径；
  与 R2 判据无关，但说明"能挂"不等于"目录枚举能用"）

---

## 1. 为什么不用 Alpine 虚机（省得下一个人再撞）

最初设计是：QEMU 起 Alpine virt ISO → 客机内 `apk add gcc make linux-virt-dev` → 编模块 → 挂载。
实测撞到两件事，所以改成"最小 initramfs + Ubuntu 6.8 内核"：

1. **ISO 的 6.18.52 与仓库代码有 API 漂移**（真编出来的错，不是猜的）：
   - `stfs_linux_sb.c` 的 `.drop_inode = generic_delete_inode`：6.15+ 已删 `generic_delete_inode`；
   - `stfs_linux_inode.c` 的 `.d_revalidate` 返回类型在 6.13+ 改成 `struct dentry *`。
   ⇒ 要么把驱动适配到 6.18（超出"补运行期证据"的范围），要么换回它本来就支持的 6.8 LTS。
2. **Alpine 3.24 仓库里只有 6.18.63 的 `linux-virt-dev`**，与 ISO 的 6.18.52 不匹配；
   `linux-virt-dev-6.18.52-r0.apk` 在 CDN 上 404，`archive.alpinelinux.org` 在 WSL 里 DNS 解析不了。
   另外 6.18 的 kbuild 用了 gcc-15 才有的 `-fmin-function-alignment=16` 和 latent_entropy 插件
   （Ubuntu 24.04 是 gcc 13.3）⇒ 还要垫 shim。

换 6.8 后，唯一要解决的是"用户态"：不需要整套 Alpine，一个 busybox 静态壳 + 内核自己的
virtio_blk（6.8 里是 `=y`，built-in）+ 我们的模块就够跑 `insmod/mount/dmesg`。

---

## 2. 环境清单（实测版本）

| 件 | 值 / 位置 |
|---|---|
| 宿主 | Windows（QEMU 11.1.0：`F:/Workspace/.tools/qemu/qemu-system-x86_64.exe`，支持 whpx/tcg） |
| WSL | Ubuntu 24.04.2 LTS，gcc 13.3.0，make 4.3，cpio/gzip/rsync/python3 齐全 |
| 内核头树 | `/usr/src/linux-headers-6.8.0-149-generic`（必须含 `Module.symvers` 与可执行的 `scripts/mod/modpost`） |
| 内核镜像 | `apt-get download linux-image-6.8.0-149-generic` → `dpkg-deb -x` → `boot/vmlinuz-6.8.0-149-generic` |
| 客机壳 | Alpine `busybox-static-1.37.0-r31.apk` 里的 `bin/busybox.static`（静态链接，任意内核可跑） |
| 磁盘镜像 | `F:/Workspace/vm/r2/stfs.img`（`tools/build/d0_mkfs.exe --whole-disk` 造，136 MiB） |
| 证据目录 | `F:/Workspace/vm/r2/`（不要放进 git） |

> WSL 的 `/tmp` 会随整机空闲 poweroff 一起没（实测约 60 s 空闲即停止）⇒ 下载物/证据放 `/mnt/f`，
> 编译树可以放 `/tmp` 但要能一条命令重建。

---

## 3. 一次性准备（WSL 内）

~~~sh
# 3.1 内核头（若还没有；有 apt 权限时最省事）
sudo apt-get install -y linux-headers-6.8.0-149-generic
ls /usr/src/linux-headers-6.8.0-149-generic/{Makefile,Module.symvers}

# 3.2 内核镜像（不需要 root）
mkdir -p /mnt/f/Workspace/vm/r2/wsl/ubuntu && cd /mnt/f/Workspace/vm/r2/wsl/ubuntu
apt-get download linux-image-6.8.0-149-generic
mkdir -p /tmp/u68 && dpkg-deb -x linux-image-6.8.0-149-generic_*.deb /tmp/u68

# 3.3 busybox-static（Alpine 包就是 tar.gz）
cd /mnt/f/Workspace/vm/r2/wsl
curl -LO https://dl-cdn.alpinelinux.org/alpine/v3.24/main/x86_64/busybox-static-1.37.0-r31.apk
mkdir -p bbx && tar -xzf busybox-static-1.37.0-r31.apk -C bbx 2>/dev/null || true
file bbx/bin/busybox.static     # 期望：ELF 64-bit ... statically linked
~~~

---

## 4. 模块源码树（kbuild 要求"源在模块目录"）

`linux-driver/Makefile` 的既有设计：库源被拷进模块目录并改名为 `lib_p<包号>_<文件>.c`，
包头平铺到 `linux-driver/libsrc/`。照 `libsrc.manifest` 生成即可（等价于
`linux-driver/verify/t20_build.sh` 的同步段）：

~~~sh
REPO=/mnt/f/Workspace/nxfs-impl-wt-rename
B=/tmp/r2build/src
rm -rf $B && mkdir -p $B
cp -a $REPO/linux-driver $B/linux-driver
mkdir -p $B/linux-driver/libsrc

# 包头平铺（-I libsrc 一条就够；Makefile 注释里写了为什么）
for d in 05-API装配层 20-兼容层与安全路径 30-存储抽象层 40-元数据引擎 \
         50-日志体系与恢复 60-跨文件区 70-文件块与分配 80-翻译层与热缓存 \
         90-程序文件夹优化 D0-卷与分区管理; do
  mkdir -p "$B/$d"
  rsync -a --include='*.h' --exclude='*' "$REPO/$d/" "$B/$d/"
  rsync -a --include='*.h' --exclude='*' "$REPO/$d/" "$B/linux-driver/libsrc/"
done
mkdir -p "$B/fs-api-design"
rsync -a --include='*.h' --exclude='*' "$REPO/fs-api-design/" "$B/fs-api-design/"
rsync -a --include='*.h' --exclude='*' "$REPO/fs-api-design/" "$B/linux-driver/libsrc/"

# 库源（清单里的每一行 → 模块目录里的 lib_pNN_xxx.c + libsrc.mk 一行）
cd "$B/linux-driver"
: > libsrc.mk
grep -v '^#' libsrc.manifest | grep -v '^$' | while read -r rel; do
  pkg=$(echo "$rel" | cut -d/ -f1 | cut -c1-2)
  obj="lib_p$pkg"_"$(basename "$rel" .c)"
  cp "$REPO/$rel" "$obj.c"
  echo "stfs_linux-y += $obj.o" >> libsrc.mk
done
ls lib_p*.c | wc -l   # 实测：36
~~~

---

## 5. 编译

~~~sh
cd /tmp/r2build/src/linux-driver
make -C /usr/src/linux-headers-6.8.0-149-generic M=$PWD modules -j$(nproc)
sha256sum stfs_linux.ko      # 本次证据记录的模块身份
modinfo ./stfs_linux.ko | grep vermagic
# 实测：4770800 B；vermagic = 6.8.0-149-generic SMP preempt mod_unload modversions
~~~

⚠️ `libsrc.manifest` 是闭包清单：少一个源，modpost 会直接报 `ERROR: modpost: "xxx" undefined!`。
本次为此补了两条（`50/recover_shard.c`、`50/journal_alloc.c`）—— 新加库调用后照报错把定义处
补进清单，别猜。

---

## 6. 最小 initramfs 与客机启动

### 6.1 客机 `/init`（完整脚本，直接抄）

~~~sh
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
i=0; while [ ! -b /dev/vda ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
insmod /stfs_linux.ko smart_poll_ms=60000   # 取证固定参数；默认已改为 300000（30 的口径）
mount -t stfs /dev/vda1 /mnt
cat /proc/mounts | grep stfs
sleep 260            # 上面传了 smart_poll_ms=60000 ⇒ 4 拍；校验器标称走 --nominal-ms（默认 60000）
dmesg -n 1           # 先把 console loglevel 压低，避免 dump 时被内核消息插队
echo "===DMESG_BEGIN==="
dmesg
echo "===DMESG_END==="
poweroff -f
~~~

### 6.2 打包（在 WSL）

~~~sh
D=/tmp/initrd68; rm -rf $D; mkdir -p $D/bin $D/dev $D/proc $D/sys $D/mnt
cp /mnt/f/Workspace/vm/r2/wsl/bbx/bin/busybox.static $D/bin/busybox
cp /tmp/r2build/src/linux-driver/stfs_linux.ko $D/stfs_linux.ko
cp <上面的 init> $D/init && chmod +x $D/init
cd $D && find . | cpio -o -H newc | gzip -9 > /mnt/f/Workspace/vm/r2/boot/initramfs-stfs.cpio.gz
cp /tmp/u68/boot/vmlinuz-6.8.0-149-generic /mnt/f/Workspace/vm/r2/boot/vmlinuz
~~~

### 6.3 启动（Windows 宿主，cmd 用 ^ 续行）

~~~bat
F:/Workspace/.tools/qemu/qemu-system-x86_64.exe ^
  -m 1536 -smp 2 -no-reboot -display none -accel whpx ^
  -kernel F:/Workspace/vm/r2/boot/vmlinuz ^
  -initrd F:/Workspace/vm/r2/boot/initramfs-stfs.cpio.gz ^
  -append "console=ttyS0 panic=-1 quiet" ^
  -drive file=F:/Workspace/vm/r2/stfs.img,format=raw,if=virtio ^
  -serial file:F:/Workspace/vm/r2/serial.log
~~~

- `-accel whpx` 不可用时换 `-accel tcg`（只慢，不影响判据）。
- `-serial file:` 只收输出；本方案客机自己跑完并 poweroff，不需要交互。
- 整轮约 4 分 40 秒（boot ~1 s + sleep 260 s + dump）。QEMU 退出即完成。

---

## 7. 从串口日志到判据

~~~sh
# 7.1 截取 dmesg 原文（只取两个 marker 之间，别的都是串口噪声）
python - <<'PY'
import re, pathlib
src = pathlib.Path(r"F:/Workspace/vm/r2/serial.log").read_text(encoding="utf-8", errors="replace")
m = re.search(r"===DMESG_BEGIN===\n(.*?)\n===DMESG_END===", src, re.S)
assert m
pathlib.Path(r"F:/Workspace/vm/r2/smart_evidence.log").write_text(m.group(1).rstrip()+"\n", encoding="utf-8")
PY

# 7.2 meta（四要素；module_sha256 用 §5 的 sha256sum，commit 用本仓提交）
cat > F:/Workspace/vm/r2/smart_evidence.meta <<'EOF'
module_sha256=<64 位小写 hex>
kernel=6.8.0-149-generic
commit=<本仓 >=7 位提交>
steps=make -C /usr/src/linux-headers-6.8.0-149-generic M=<src>/linux-driver modules; 打包最小 initramfs; QEMU -kernel vmlinuz-6.8.0-149-generic -initrd initramfs-stfs.cpio.gz -append "console=ttyS0 panic=-1 quiet" -drive file=stfs.img,format=raw,if=virtio -serial file:serial.log; 客机 insmod stfs_linux.ko; mount -t stfs /dev/vda1 /mnt; sleep 260; dmesg
EOF

# 7.3 判据（仓库里那一条，一行都没改）
cd F:/Workspace/nxfs-impl-wt-rename
python verify/smart_periodic_evidence.py F:/Workspace/vm/r2/smart_evidence.log \
       --meta F:/Workspace/vm/r2/smart_evidence.meta
~~~

判据要点（照抄校验器注释）：
- ≥3 条带 `[秒]` 时间戳、含 `smart_poll` 的行；
- 相邻间隔落在 [0.5, 2.0] × **标称周期**（`--nominal-ms`，默认 60000 ms ⇒ [30 s, 120 s]）；
  驱动默认自 2026-12-16 起是 300000 ms（30 的口径）⇒ 按默认周期取证时加 `--nominal-ms 300000`，
  否则本项按 60 s 判会误红；用 60000 取证时则别再把周期调小（间隔会对不上标称）；
- meta 的 module_sha256 / kernel / commit / steps 四项齐全。

---

## 8. 被判据接受的那次 PASS 原文

> 这段输出里带代码提交号，所以它只能在代码提交落地之后贴；本文件首次提交时先留占位，
> 由紧随其后的 `docs(driver-linux)` 证据记录提交补上（原样粘贴，未改一字）。

~~~
  OK    OK：4 次 poll（dmesg），间隔 [61.4s, 61.4s, 61.4s] 均在 [30s,120s]；模块 sha256=b348c84b7f84…；commit=f8de130；kernel=6.8.0-149-generic
~~~

- 证据文件：`F:/Workspace/vm/r2/smart_evidence.log`、`.../smart_evidence.meta`（本机保留，不入 git）
- 校验器：`verify/smart_periodic_evidence.py`（本次运行**未改一行**）

---

## 9. 踩过的坑（症状 → 根因 → 修法）

| # | 症状 | 根因 | 修法 |
|---|---|---|---|
| 1 | `mount` 报 `Invalid argument`，内核零日志 | 驱动把 `uint8_t sec[512]` 栈缓冲交给 `bio_add_page(virt_to_page(p))`；`CONFIG_VMAP_STACK=y` 下栈在 vmalloc 区，`virt_to_page` 落到别的页，读回全 0 魔数 ⇒ identify 判"不是我的卷" ⇒ -EINVAL | `stfs_linux_buf_page()`：`is_vmalloc_addr(p) ? vmalloc_to_page(p) : virt_to_page(p)`；库的 kvmalloc 缓冲同因 |
| 2 | identify 回 OK 但 `is_stfs=0`，设备直读 magic 正确 | 05 的 `ea_volume_identify` 把 `safe.cluster_size` 填 0，而 `safepath.c` 的校验只认 4096/16384/65536 ⇒ sector_read 一次都没发生 | 填 `STFS_STORAGE_DEFAULT_CLUSTER_SIZE`（引导值，真值由总账回填） |
| 3 | `mount` 报 `No buffer space available` (-ENOBUFS) | 30/40 是"零分配"库：缺 `cluster_scratch` / `stage_memory` / `obj_scratch` 时如实返回 `BUFFER_TOO_SMALL` | 用内核表的 `volume_attach_storage/meta_mem_plan/consts` 由调用方给内存 |
| 4 | `stfs_linux_iget+0x78` 空指针 Oops（CR2=0x18） | `fill_super` 从未写 `sb->s_fs_info = sbi` | 分配后立刻挂，失败路径摘掉 |
| 5 | `stfs_linux_iget+0xee` 跳到地址 0 | 主表 `file_query` 成员从来没被赋值（05 没写适配器）⇒ NULL 调用 | 05 增加 `ea_file_query`（40 的 `stfs_meta_file_query_by_id` + 根 id=0 的约定式最小属性）并接线 |
| 6 | 编译停在 `stdint-gcc.h:43: conflicting types for int64_t` | 内核 `<linux/types.h>` 与 libc `<stdint.h>` 的 int64_t 模型不同 | 库源/包头加 `__KERNEL__` 分支（`stfs_api_assembly_internal.h`、`recover_shard.c`） |
| 7 | modpost `stfs_journal_region_set_from_geometry` undefined | 闭包新增的库源不在 `libsrc.manifest` | 把定义处 `recover_shard.c` / `journal_alloc.c` 加进清单 |
| 8 | 整盘挂载报 `Invalid argument` | 镜像是 MBR 整盘镜像（类型 0x7F，LBA 2048 起）⇒ 要挂 `/dev/vda1`，不是 `/dev/vda` | `mount -t stfs /dev/vda1 /mnt` |
| 9 | 挂载后只有 1 条 `SMART 不可用`，数不出第二拍 | 成功路径原本没有逐拍日志（降级只报一次） | 每拍一条 `smart_poll #N` trace；第一拍的降级提示并进同一条（避免同时间戳两行把间隔算成 0） |
| 10 | WSL 里 `/tmp/r2build` 忽然没了 | WSL2 空闲会整机 poweroff | 产物落 `/mnt/f`；编译树一条脚本重建 |

---

## 10. 复现时长与清理

- 全流程：准备 1 次约 10 分钟；每跑一轮证据约 5 分钟。
- 镜像（`stfs.img`）每轮会被内核写（挂载会拿 owner 租约、记日志）⇒ 要干净基线就重新 `d0_mkfs`。
  本次证据只读不写业务数据，但租约/重放确实落过盘，如实说明。
- 清理：`taskkill /F /IM qemu-system-x86_64.exe`（挂住时）、`rm -rf /tmp/r2build /tmp/initrd68`。
