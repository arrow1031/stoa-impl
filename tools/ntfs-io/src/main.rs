//! ntfs-io — 直接在 VHDX 镜像里按路径读写 NTFS 文件（不挂载、不用 nbd、不出现盘符）。
//!
//! 三个轮子，各管一段：
//!   * `rust-img-vhdx`（库名 `img_vhdx`）—— VHDX 的 header/region/metadata/BAT：读按块查表，
//!     写按需在文件尾部追加块、经镜像自带日志提交 BAT、再轮换 header。
//!   * `rust-fs-core` —— 两者共用的 `BlockDevice` 抽象；`OwnedRwSlice` 把整盘里的一个分区切出来。
//!   * `rust-fs-ntfs`（库名 `fs_ntfs`）—— NTFS 语义：$MFT / 目录索引 / $DATA 的 data run，
//!     写路径的簇分配（$Bitmap）、记录重建、属性扩容。
//!
//! 桥接点是 `fs_ntfs::fs_core_bridge::CoreDevice`：它把 `fs_core::BlockDevice` 包成
//! `fs_ntfs::block_io::BlockIo`，于是 NTFS 层完全不知道自己下面是个 VHDX 而不是块设备。
//!
//! 全程没有任何东西出现在宿主存储栈里：没有 Windows 盘符、没有卷、没有块设备、没有 nbd。
//!
//! 用法：
//!   ntfs-io <image.vhdx> info
//!   ntfs-io <image.vhdx> ls   <dir>
//!   ntfs-io <image.vhdx> stat <path>
//!   ntfs-io <image.vhdx> cat  <path> -o <outfile>
//!   ntfs-io <image.vhdx> put  <path> <localfile> [--replay-log]
//!   ntfs-io <image.vhdx> mkdir <path> [--replay-log]
//!   ntfs-io <image.vhdx> rm   <path> [--replay-log]
//!   ntfs-io <image.vhdx> check
//!   ntfs-io <image.vhdx> clear-dirty
//!   ntfs-io <image.vhdx> record <path> -o <outfile>   # dump the fixed-up MFT record (debug)
//!
//! 退出码：0 成功 / 1 失败 / 2 用法错误。

use std::fs::File;
use std::io::Write;
use std::process::ExitCode;
use std::sync::Arc;

use fs_core::{BlockDevice, BlockRead, OwnedRwSlice};
use fs_ntfs::attr_io::AttrType;
use fs_ntfs::block_io::BlockIo;
use fs_ntfs::fs_core_bridge::CoreDevice;
use fs_ntfs::{fsck, read, write};
use img_vhdx::VhdxReader;

type Dev = CoreDevice<OwnedRwSlice>;

fn usage() -> ExitCode {
    eprintln!("usage:");
    eprintln!("  ntfs-io <image.vhdx> info");
    eprintln!("  ntfs-io <image.vhdx> ls   <dir>");
    eprintln!("  ntfs-io <image.vhdx> stat <path>");
    eprintln!("  ntfs-io <image.vhdx> cat  <path> -o <outfile>");
    eprintln!("  ntfs-io <image.vhdx> put  <path> <localfile> [--replay-log]");
    eprintln!("  ntfs-io <image.vhdx> mkdir <path> [--replay-log]");
    eprintln!("  ntfs-io <image.vhdx> rm   <path> [--replay-log]");
    eprintln!("  ntfs-io <image.vhdx> check");
    eprintln!("  ntfs-io <image.vhdx> clear-dirty");
    eprintln!("  ntfs-io <image.vhdx> record <path> -o <outfile>");
    ExitCode::from(2)
}

fn fail(msg: impl std::fmt::Display) -> ExitCode {
    eprintln!("ntfs-io: {msg}");
    ExitCode::from(1)
}

/// 在 GPT 里找出 NTFS 分区：不看 GUID 的字节序，直接看每个分区首扇区的 OEM id 是不是 NTFS。
fn find_ntfs_partition(disk: &VhdxReader) -> Result<(u64, u64), String> {
    let mut hdr = [0u8; 512];
    BlockRead::read_at(disk, 512, &mut hdr).map_err(|e| format!("read GPT header: {e}"))?;
    if &hdr[0..8] != b"EFI PART" {
        return Err(format!("no GPT header at LBA1 (got {:02x?})", &hdr[0..8]));
    }
    let ent_lba = u64::from_le_bytes(hdr[72..80].try_into().unwrap());
    let num = u32::from_le_bytes(hdr[80..84].try_into().unwrap()) as usize;
    let esz = u32::from_le_bytes(hdr[84..88].try_into().unwrap()) as usize;
    if esz < 128 || num == 0 || num > 1024 {
        return Err(format!("suspicious GPT: {num} entries of {esz} bytes"));
    }
    let mut tbl = vec![0u8; num * esz];
    BlockRead::read_at(disk, ent_lba * 512, &mut tbl).map_err(|e| format!("read GPT entries: {e}"))?;
    for i in 0..num {
        let e = &tbl[i * esz..(i + 1) * esz];
        if e[0..16].iter().all(|b| *b == 0) {
            continue;
        }
        let first = u64::from_le_bytes(e[32..40].try_into().unwrap());
        let last = u64::from_le_bytes(e[40..48].try_into().unwrap());
        let start = first * 512;
        let len = (last + 1 - first) * 512;
        let mut bs = [0u8; 512];
        if BlockRead::read_at(disk, start, &mut bs).is_err() {
            continue;
        }
        if &bs[3..11] == b"NTFS    " {
            return Ok((start, len));
        }
    }
    Err("no partition with an NTFS boot sector".into())
}

/// 打开镜像 -> 切出 NTFS 分区 -> 包成 fs_ntfs 的 BlockIo。
fn open_dev(image: &str, rw: bool) -> Result<Dev, String> {
    let reader = if rw {
        VhdxReader::open_rw(image).map_err(|e| format!("open_rw {image}: {e}"))?
    } else {
        VhdxReader::open(image).map_err(|e| format!("open {image}: {e}"))?
    };
    let vdisk = reader.virtual_size();
    let (start, len) = find_ntfs_partition(&reader)?;
    let arc: Arc<dyn BlockDevice> = Arc::new(reader);
    let slice = OwnedRwSlice::new(arc, start, len);
    let dev = CoreDevice::new(slice);
    eprintln!("ntfs-io: vdisk={vdisk} B, ntfs partition at {start} (len {len} B), rw={rw}");
    Ok(dev)
}

fn read_all(dev: &mut Dev, path: &str) -> Result<Vec<u8>, String> {
    let rec = read::resolve_path(dev, path).map_err(|e| format!("resolve {path}: {e}"))?;
    let st = read::read_stat(dev, rec).map_err(|e| format!("stat {path}: {e}"))?;
    if st.size == 0 {
        return Ok(Vec::new());
    }
    read::read_attribute_range(dev, rec, AttrType::Data, None, 0, st.size as usize)
        .map_err(|e| format!("read {path}: {e}"))
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.len() < 2 {
        return usage();
    }
    let image = args[0].clone();
    let cmd = args[1].clone();
    let replay = args.iter().any(|a| a == "--replay-log");
    let rest: Vec<String> = args[2..].iter().filter(|a| *a != "--replay-log").cloned().collect();

    match cmd.as_str() {
        "info" => {
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            match read::read_volume_info(&mut dev) {
                Ok(vi) => {
                    println!("label          = {}", vi.label);
                    println!("cluster_size   = {}", vi.cluster_size);
                    println!("total_clusters = {}", vi.total_clusters);
                    println!("total_bytes    = {}", vi.total_size);
                    println!("ntfs_version   = {}.{}", vi.version_major, vi.version_minor);
                    ExitCode::SUCCESS
                }
                Err(e) => fail(format!("volume info: {e}")),
            }
        }
        "ls" => {
            if rest.len() != 1 {
                return usage();
            }
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            let rec = match read::resolve_path(&mut dev, &rest[0]) {
                Ok(r) => r,
                Err(e) => return fail(format!("resolve {}: {e}", rest[0])),
            };
            match read::read_dir_entries(&mut dev, rec) {
                Ok(ents) => {
                    for e in ents.iter().filter(|e| read::listed_to_hosts(e)) {
                        let kind = if e.is_dir { "<DIR>" } else { "file" };
                        println!("{:>5}  rec={:<8} {}", kind, e.record_number, e.name);
                    }
                    ExitCode::SUCCESS
                }
                Err(e) => fail(format!("read_dir {}: {e}", rest[0])),
            }
        }
        "stat" => {
            if rest.len() != 1 {
                return usage();
            }
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            match read::resolve_path(&mut dev, &rest[0]) {
                Ok(rec) => match read::read_stat(&mut dev, rec) {
                    Ok(st) => {
                        println!("path       = {}", rest[0]);
                        println!("record     = {rec}");
                        println!("size       = {}", st.size);
                        println!("is_dir     = {}", st.is_dir);
                        println!("attributes = {:#x}", st.file_attributes);
                        ExitCode::SUCCESS
                    }
                    Err(e) => fail(format!("stat: {e}")),
                },
                Err(e) => fail(format!("resolve {}: {e}", rest[0])),
            }
        }
        "cat" => {
            if rest.len() != 3 || rest[1] != "-o" {
                return usage();
            }
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            match read_all(&mut dev, &rest[0]) {
                Ok(data) => match File::create(&rest[2]) {
                    Ok(mut f) => {
                        if let Err(e) = f.write_all(&data) {
                            return fail(format!("write {}: {e}", rest[2]));
                        }
                        println!("wrote {} bytes from {} to {}", data.len(), rest[0], rest[2]);
                        ExitCode::SUCCESS
                    }
                    Err(e) => fail(format!("create {}: {e}", rest[2])),
                },
                Err(e) => fail(e),
            }
        }
        "put" => {
            if rest.len() != 2 {
                return usage();
            }
            let data = match std::fs::read(&rest[1]) {
                Ok(d) => d,
                Err(e) => return fail(format!("read {}: {e}", rest[1])),
            };
            let mut dev = match open_dev(&image, true) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            // 写前准备：脏标志 / $LogFile 是否还有未提交事务。--replay-log 表示先按崩溃恢复重放日志。
            let prep = if replay {
                fsck::prepare_rw_mount_replaying_io(&mut dev)
            } else {
                fsck::prepare_rw_mount_io(&mut dev)
            };
            if let Err(e) = prep {
                return fail(format!("prepare rw mount: {e}"));
            }
            let n = match write::write_file_contents_io(&mut dev, &rest[0], &data) {
                Ok(n) => n,
                Err(e) => return fail(format!("write {}: {e}", rest[0])),
            };
            if let Err(e) = dev.sync() {
                return fail(format!("sync: {e}"));
            }
            println!("wrote {n} bytes to {}", rest[0]);
            ExitCode::SUCCESS
        }
        // 调试用：把某文件的 MFT 记录（已按 update sequence 修复）原样导出，用来对比写前/写后。
        "record" => {
            if rest.len() != 3 || rest[1] != "-o" {
                return usage();
            }
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            let rec = match read::resolve_path(&mut dev, &rest[0]) {
                Ok(r) => r,
                Err(e) => return fail(format!("resolve {}: {e}", rest[0])),
            };
            match fs_ntfs::mft_io::read_mft_record_io(&mut dev, rec) {
                Ok((_, record)) => match File::create(&rest[2]) {
                    Ok(mut fh) => {
                        if let Err(e) = fh.write_all(&record) {
                            return fail(format!("write {}: {e}", rest[2]));
                        }
                        println!("record {rec}: {} bytes -> {}", record.len(), rest[2]);
                        ExitCode::SUCCESS
                    }
                    Err(e) => fail(format!("create {}: {e}", rest[2])),
                },
                Err(e) => fail(format!("read record {rec}: {e}")),
            }
        }
        "check" => {
            let mut dev = match open_dev(&image, false) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            match fsck::check_io(&mut dev) {
                Ok(r) => {
                    println!("dirty            = {}", r.dirty);
                    println!("logfile_empty    = {}", r.logfile_empty);
                    println!("logfile          = {:?}", r.logfile);
                    println!("records_scanned  = {}", r.records_scanned);
                    println!("clusters_scanned = {}", r.clusters_scanned);
                    println!("findings         = {} {:?}", r.findings.len(), r.findings);
                    if r.findings.is_empty() { ExitCode::SUCCESS } else { ExitCode::from(1) }
                }
                Err(e) => fail(format!("check: {e}")),
            }
        }
        // 清 dirty 标志：等价于 Windows 挂载时 / ntfsfix 做的那一步。只在 $LogFile 没有待重放事务时允许，
        // 否则拒绝（宁可不写，也不把未提交的事务丢掉）。写之前必须清，因为库里 RW 挂载检查会拒绝脏卷。
        "clear-dirty" => {
            let mut dev = match open_dev(&image, true) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            match fsck::repair_dirty_io(&mut dev) {
                Ok(changed) => {
                    if let Err(e) = dev.sync() {
                        return fail(format!("sync: {e}"));
                    }
                    println!("dirty flag cleared: {changed}");
                    ExitCode::SUCCESS
                }
                Err(e) => fail(format!("repair_dirty: {e}")),
            }
        }
        "mkdir" => {
            if rest.len() != 1 {
                return usage();
            }
            let mut dev = match open_dev(&image, true) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            let prep = if replay {
                fsck::prepare_rw_mount_replaying_io(&mut dev)
            } else {
                fsck::prepare_rw_mount_io(&mut dev)
            };
            if let Err(e) = prep {
                return fail(format!("prepare rw mount: {e}"));
            }
            let p = rest[0].trim_end_matches('/');
            let (parent, base) = match p.rfind('/') {
                Some(0) => ("/".to_string(), p[1..].to_string()),
                Some(i) => (p[..i].to_string(), p[i + 1..].to_string()),
                None => ("/".to_string(), p.to_string()),
            };
            match write::mkdir_io(&mut dev, &parent, &base) {
                Ok(rec) => {
                    if let Err(e) = dev.sync() {
                        return fail(format!("sync: {e}"));
                    }
                    println!("mkdir {parent} / {base} -> record {rec}");
                    ExitCode::SUCCESS
                }
                Err(e) => fail(format!("mkdir {}: {e}", rest[0])),
            }
        }
        "rm" => {
            if rest.len() != 1 {
                return usage();
            }
            let mut dev = match open_dev(&image, true) {
                Ok(v) => v,
                Err(e) => return fail(e),
            };
            let prep = if replay {
                fsck::prepare_rw_mount_replaying_io(&mut dev)
            } else {
                fsck::prepare_rw_mount_io(&mut dev)
            };
            if let Err(e) = prep {
                return fail(format!("prepare rw mount: {e}"));
            }
            match write::remove_io(&mut dev, &rest[0]) {
                Ok(()) => {
                    if let Err(e) = dev.sync() {
                        return fail(format!("sync: {e}"));
                    }
                    println!("removed {}", rest[0]);
                    ExitCode::SUCCESS
                }
                Err(e) => fail(format!("remove {}: {e}", rest[0])),
            }
        }
        _ => usage(),
    }
}
