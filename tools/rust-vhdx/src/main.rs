//! vhdx-io — 按字节偏移读写 VHDX 虚拟磁盘（基于 `rust-img-vhdx` / lib 名 `img_vhdx`）
//!
//! 用法：
//!   vhdx-io read  <image> <offset_dec> <length_dec> -o <file>
//!   vhdx-io write <image> <offset_dec> <input_file>
//!
//! offset / length 都是十进制字节，相对**虚拟磁盘**起点（不是 .vhdx 文件起点）。
//! 两条路径都经过 crate 的 BAT（块分配表）映射：读按 chunk 查到物理块，写按需分配块、
//! 经镜像自带日志提交 BAT 改动、再轮换 header——不需要把 128 GiB 转成 raw 中转。
//!
//! 退出码：0 成功，1 失败，2 命令行用法错误。

use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::process::ExitCode;

use img_vhdx::VhdxReader;

/// 每次读写的分片大小：够大以摊薄 BAT 查找，够小以不撑爆内存。
const CHUNK: usize = 4 * 1024 * 1024;

fn usage() -> ExitCode {
    eprintln!("usage:");
    eprintln!("  vhdx-io read  <image> <offset_dec> <length_dec> -o <file>");
    eprintln!("  vhdx-io write <image> <offset_dec> <input_file>");
    ExitCode::from(2)
}

fn fail(msg: impl std::fmt::Display) -> ExitCode {
    eprintln!("vhdx-io: {msg}");
    ExitCode::from(1)
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.len() < 4 {
        return usage();
    }
    let image = &args[1];
    let offset: u64 = match args[2].parse() {
        Ok(v) => v,
        Err(_) => return usage(),
    };

    match args[0].as_str() {
        // ---- read <image> <offset> <length> -o <file> ----
        "read" => {
            let length: u64 = match args[3].parse() {
                Ok(v) => v,
                Err(_) => return usage(),
            };
            if args.len() != 6 || args[4] != "-o" {
                return usage();
            }
            let reader = match VhdxReader::open(image) {
                Ok(r) => r,
                Err(e) => return fail(format!("open {image}: {e}")),
            };
            // 越界检查：crate 的 read_at 也会报，但先给出人能读懂的提示
            if offset.saturating_add(length) > reader.virtual_size() {
                return fail(format!(
                    "range {}..{} exceeds virtual size {} bytes",
                    offset,
                    offset.saturating_add(length),
                    reader.virtual_size()
                ));
            }
            let mut out = match File::create(&args[5]) {
                Ok(f) => f,
                Err(e) => return fail(format!("create {}: {e}", args[5])),
            };
            let mut buf = vec![0u8; CHUNK];
            let mut done: u64 = 0;
            while done < length {
                let n = std::cmp::min(CHUNK as u64, length - done) as usize;
                if let Err(e) = reader.read_at(offset + done, &mut buf[..n]) {
                    return fail(format!("read_at {}: {e}", offset + done));
                }
                if let Err(e) = out.write_all(&buf[..n]) {
                    return fail(format!("write {}: {e}", args[5]));
                }
                done += n as u64;
            }
            eprintln!(
                "vhdx-io: read {done} bytes from {} at vdisk offset {offset}",
                image
            );
            ExitCode::SUCCESS
        }
        // ---- write <image> <offset> <input_file> ----
        "write" => {
            if args.len() != 4 {
                return usage();
            }
            let mut inp = match File::open(&args[3]) {
                Ok(f) => f,
                Err(e) => return fail(format!("open {}: {e}", args[3])),
            };
            let size = match inp.metadata() {
                Ok(m) => m.len(),
                Err(e) => return fail(format!("stat {}: {e}", args[3])),
            };
            // 写必须用 open_rw：只读句柄上 crate 会拒绝写（ReadOnly）
            let reader = match VhdxReader::open_rw(image) {
                Ok(r) => r,
                Err(e) => return fail(format!("open_rw {image}: {e}")),
            };
            if offset.saturating_add(size) > reader.virtual_size() {
                return fail(format!(
                    "range {}..{} exceeds virtual size {} bytes",
                    offset,
                    offset.saturating_add(size),
                    reader.virtual_size()
                ));
            }
            let mut buf = vec![0u8; CHUNK];
            let mut done: u64 = 0;
            while done < size {
                let n = std::cmp::min(CHUNK as u64, size - done) as usize;
                if let Err(e) = inp.read_exact(&mut buf[..n]) {
                    return fail(format!("read {}: {e}", args[3]));
                }
                if let Err(e) = reader.write_at(offset + done, &buf[..n]) {
                    return fail(format!("write_at {}: {e}", offset + done));
                }
                done += n as u64;
            }
            // flush 把日志/缓存落盘：写完立刻用别的工具读才看得到
            if let Err(e) = reader.flush() {
                return fail(format!("flush: {e}"));
            }
            eprintln!(
                "vhdx-io: wrote {done} bytes to {} at vdisk offset {offset}",
                image
            );
            ExitCode::SUCCESS
        }
        _ => usage(),
    }
}
