# vhdx-io（Rust，基于 rust-img-vhdx）

按字节偏移读写 `.vhdx` 虚拟磁盘的小 CLI。虚拟磁盘偏移 → 物理块由 `rust-img-vhdx` 的 BAT 解析，
写入按需分配块、经镜像自带日志提交 BAT、再轮换 header。不需要把 128 GiB 转成 raw。

## 是否支持写（2026-12-12 核实）

- crates.io 包名 `rust-img-vhdx`，库名 `img_vhdx`，当前版本 **0.6.1**（2026-10-11 发布），MIT。
- 自述是 **reader/writer**：写入分配块在设备尾部、经日志提交 BAT，然后轮换 header；
  `differencing`/部分块按名字拒绝，不为未定义行为留空间。
- 公开 API（`src/reader.rs`）：`VhdxReader::open` / `open_rw`、`read_at(offset,&mut buf)`、
  `write_at(offset,&buf)`、`flush()`、`virtual_size()`、`block_size()`、`sector_size()`、`is_writable()`。
- 只读句柄上写会被拒绝（`ReadOnly`）——要用 `open_rw`。
- 上游自带的 CLI 用 `--features cli` 构建，接口就是我们这里要的形状：
  `img.vhdx <image> read --offset N --length M -o out` / `write --offset N < in`。

## 构建

```sh
cargo build --release        # 产物 target/release/vhdx-io
```

## 用法

```sh
vhdx-io read  <image> <offset_dec> <length_dec> -o <file>
vhdx-io write <image> <offset_dec> <input_file>
```

偏移相对**虚拟磁盘**起点，十进制字节。退出码 0 成功 / 1 失败 / 2 用法错误。

## 实测（2026-12-12，镜像副本 probe.vhdx）

| 动作 | 结果 |
| --- | --- |
| `read` LCN 1052558 处 703360 B | sha `a63b9c50…e449aa`，与本地 `stfs.sys` **逐字节相同**（`cmp` 通过） |
| `write` 703360 B 0xAA 内容 → `ntfscat` 读回 | sha `7babda04…56a0a`，与写入内容一致 |
| `write` 回真驱动 → `ntfscat` 读回 | sha `a63b9c50…e449aa`，一致 |
| 写完 `qemu-img check -f vhdx` | `No errors were found on the image.` |

## 注意

`write` 直接改磁盘字节，绕过 NTFS 元数据：用它覆盖**已存在文件的数据簇**不会更新文件大小/时间戳；
要创建新文件或改变大小，走 NTFS 层（见 `tools/vhdx-ntfs.sh` 的 `put`）。
