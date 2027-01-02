# StFS — Stoic File System

> [中文](README.md) | **English**

**A copy-on-write, log-structured file system designed for modern hard drives — implemented end to end, from a UEFI read-only driver to a native Windows kernel driver, with its own acceptance criteria and real-machine measurements.**

![license](https://img.shields.io/badge/license-Apache--2.0-blue.svg)
![status](https://img.shields.io/badge/status-beta-orange.svg)
![checks](https://img.shields.io/badge/verify-15%2C200%20checks%20%2F%200%20fail-brightgreen.svg)
![driver](https://img.shields.io/badge/Windows%20driver-b1378%20VM--verified-success.svg)

---

> [!WARNING]
> **Under aggressive development — cross-version compatibility is not guaranteed.** Disk formats and internal structures are still evolving: packages without `FREEZE` may change at any time, and even frozen packages may gain fields to fix defects. Apart from the v1 ABI in `stfs.h`, no forward or backward compatibility is promised. **Do not store your only copy of any data on a StFS volume.**
>
> Writes produce the **v2** format only; retired v1 volumes are rejected as `NOT_SUPPORTED`, not `CORRUPT`.

## What is StFS?

StFS is a from-scratch file system project that asks a simple question: **what would a file system look like if it were designed, from day one, for modern high-capacity hard drives?**

- **CoW + transactions + logs**: metadata is copy-on-write, every mutation goes through explicit commit points; logs are layered by folder tree, and cross-folder operations land in a cross-file area before being distributed.
- **HDD-first**: sequential writes are kept contiguous and batched; the write path is coordinated across the core and the driver. SSD FTL behaviour is not a design assumption.
- **Minimal translation layer**: the driver only translates OS requests into file system calls and never touches the on-disk format. Core services are exposed through a versioned kernel ABI table that is validated at mount time — fail-closed.
- **Verifiable caching and prediction**: the L1 (block/stream/directory/prefetch) and L2 (application image/file role) predictor writes only to its own in-memory cache, checks a tag on every hit, bounds every failure, and is **byte-for-byte neutral when disabled**.
- **Evidence first**: every package has `AC-*` acceptance items, build gates, negative controls and mutation checks; critical paths are re-tested on real firmware (QEMU + OVMF) and in a Windows VM with the real kernel driver.

## Where it stands (January 2027)

**Latest delivered Windows kernel driver: b1378** (`crash77.sys`, 1,253,760 B). Defaults: `WritePrep=1` and the predictor enabled (`STFS_PRED_ENABLE=1`, flags `0x1FF`). Before delivery it passed:

- Local gates for 14 implementation packages plus the driver: package 40 full run **15,200 checks / 0 failures**; API assembly, native ABI, hot-stack frames, embedded diagnostics, PNP, mmap, lock balance and kernel ABI handshake (616 B / 46 required + 29 optional) all green; a **300-seed × 70-op randomized model test** (21,000 ops, 191,663 checks, 340 MB verified reads, 1,050 remounts) finished with zero anomalies and caught/fixed two real correctness bugs (duplicate names after chained-directory rename; `CORRUPT` on read after EOF append to an all-hole file).
- **Windows VM tests** (real Windows 11 guest, real volumes, real `.sys`): mount/read/write/overwrite/random/concurrent copy/delete/recreate/reboot consistency across three volumes; the diagnostic build ran 9-image LRU and system-process (`powershell.exe`, `cmd.exe`) behaviour, `rolefillnew`/`predp1h`, data integrity, and `pred_load3` (0 bad blocks verified, 8.4 MB/pass budgeted hits, zero waste/backoff/throttle); both H-279 bug shapes passed 5/5 on the real volume.
- **Public driver install/uninstall with zero new crashes**: final VM state has three healthy volumes, clean parameters and no new crash dumps.

### Package status

| Pkg | Responsibility | State (as enforced by repo gates) |
| :--: | :--- | :--- |
| [05](05-API装配层/) | API assembly: `stfs_query_interface` / kernel ABI table | Frozen; 42 public members; 616 B kernel subtable |
| [20](20-兼容层与安全路径/) | Compatibility & safe paths (layout v2, CRC32C, offset open) | Frozen; 498 checks |
| [30](30-存储抽象层/) | Storage abstraction (cluster I/O, bad-sector map, SMART, zone plan) | Frozen; 2,091 checks |
| [40](40-元数据引擎/) | Metadata engine (CoW, transactions, ledger, snapshots, subvolumes, directories, map, allocator, predictor, compression API) | Full suite **15,200 checks / 0 failures** |
| [50](50-日志体系与恢复/) | Logging & recovery (three-tier logs, checkpoints, replay) | Main 567 + third batch 877 checks / 0 failures |
| [60](60-跨文件区/) | Cross-file area (pending distribution queue, transfer arbitration) | AC-60.1..12 all pass |
| [70](70-文件块与分配/) | File blocks & allocation (reservation, growth, reclaim) | AC all pass; 114 checks |
| [80](80-翻译层与热缓存/) | Translation layer & hot cache | Frozen; 80-A/B/C + W3/E5 pass |
| [90](90-程序文件夹优化/) | Program-folder optimisation (marking, type identification) | 348 checks / 0 failures |
| [A0](A0-Windows集成层/) | Windows integration (user-mode platform boundary; **not** the kernel `.sys`) | 203 checks / 0 failures |
| [B0](B0-EFI只读驱动/) | UEFI read-only driver | Host 220/0; QEMU+OVMF real firmware 57/0 |
| [C0](C0-压缩引擎/) | Compression engine & pending-job queue (experimental) | Standalone prototype & measurements, outside core correctness gates |
| [D0](D0-卷与分区管理/) | Volume & partition management (MBR/GPT, create/delete/resize, format entry) | AC-D0 31/31; S1 159 checks |
| [E0](E0-引用计数/) | Reference counting helper | Implemented, covered with the core |
| [windows-driver](windows-driver/) | Windows kernel driver (FSD/IRP ⇄ StFS ABI) | **b1378**: 229 source files, 2,124 diagnostic names, VM-verified |
| [linux-driver](linux-driver/) | Linux shell (experimental) | Not validated on real hardware |
| [windows-format](windows-format/) | Windows formatting/tool surface | Implemented with D0/40 |

> Counts come from each package’s current `build.py` / the core full-suite entry point. See [BENCHMARKS.md](BENCHMARKS.md) for detailed readings (in Chinese, with English summaries).

## Why it is worth a look

1. **The design is tested, not just written down**: from formatting a minimum-size volume and read-only mount, to logging-tree discovery, full read/write, delete/recycle, concurrent copy and post-reboot consistency — every layer has re-runnable acceptance scripts and real image / real firmware / VM evidence.
2. **The driver is a thin translator, not a second file system**: `.sys` calls the core through the public `stfs_api_v1_t` ABI table; mount validates version/size first and fails closed. The on-disk format has exactly one implementation, in the library.
3. **The write path does real batching and preparation**: `WritePrep=1` is the default, commits in 128 KiB batches with bounded asynchronous preparation. In a VM A/B, aggregate concurrent-copy throughput rose from 41/43/44 to 51/47/49 MB/s (N=2/4/8), while `WritePrep=0` remains a byte-identical fallback.
4. **Metadata I/O coalescing**: a commit window merges same-cluster metadata writes into one device request — 28 → 15 device writes for a 1 MiB payload, 19 → 5 for 4 KiB, with identical bytes written.
5. **A falsifiable predictor**: invariant A1 requires that disabling all predictor switches leaves return values and on-disk bytes unchanged; every hit carries `(mount_seq, cache_epoch, txn, gen, subject, offset)` tags, and failures consume bounded budget only.
6. **Public engineering discipline**: mechanical checks (same-literal ternaries, swallowed `close` results, single exit points, `memcpy` bounds, bypass shapes, comment hazards), no-dynamic-allocation / no-assert scans, cross-package dependency direction and header coexistence matrices all live in `verify/` and fail red.

## Benchmarks at a glance

| Item | Reading | Environment |
| :--- | :--- | :--- |
| Windows driver concurrent copy (default `WritePrep=1`) | N=2/4/8 aggregate **40–45 MB/s** (rounds 2/3: 45.0/44.2/40.3, 44.2/44.6/44.1); per-file hash 64/64, errs=0 | Win11 VM, real `.sys` + real volumes, b1378 |
| 1 GiB sequential write + Flush (vs NTFS, same host disk) | StFS **41–85 MB/s**; NTFS 240–519 MB/s (page cache) | Win11 VM, b1349; host HDD raw write 170 MB/s |
| Concurrent multi-file copy N=2/4/8 (8×64 MiB) | StFS aggregate **88–98 MB/s** (~53–58% of host HDD raw write); NTFS readings are page-cached | Win11 VM, b1349 |
| Commit-window write coalescing (`WcWin` on) | 1 MiB payload device writes **28 → 15**; 4 KiB **19 → 5** | Host file image |
| Predictor `pred_load3` | **0 bad blocks** verified; Grant = HitBytes **34,471,936 B** (8.4 MB/pass); Waste/Backoff/Throttle = 0; Fill=Hit=526 | Win11 VM diag, b1378 |
| 4 KiB random write (no flush, 500/1000 ops) | **8.9 / 10.1 ms/op** | Win11 VM, b1378 |

Caveats, environment and run-to-run variance are in [BENCHMARKS.md](BENCHMARKS.md) (Chinese). **We do not present predictor hit counts as speed-up**: today the predictor reduces read amplification and makes hits verifiable; end-to-end wall-clock gains still need tuning. The b1378 VM run still sat in a slower round (`verify` 7.0–8.0 s, writes 10–12 ms); see BENCHMARKS for same-direction comparisons and repeated rounds.

## Quick start

Requires Python 3.8+ and zig (for C/C++ compilation). Host tools only read/write image files and do not install a driver:

```bash
git clone --recurse-submodules https://github.com/arrow1031/stoa-impl.git
cd stoa-impl

# 1) Build host tools
python tools/build_d0_mkfs.py
python tools/build_stfs_use.py

# 2) Create a 70 MiB image file first (d0_mkfs formats an existing image path)
python -c "open('demo.img','wb').truncate(70*1024*1024)"
tools/build/d0_mkfs.exe --whole-disk --image demo.img --start-lba 2048 --count-sectors 140000 --label DEMO

# 3) Real read/write: write a 1 MiB deterministic pattern (default seed=1), then verify byte-for-byte
#    A partitioned whole-disk image requires --start-lba 2048; otherwise LBA 0 is treated as the volume start
tools/build/stfs_use.exe --image demo.img --start-lba 2048 putpat /big.bin 1048576
tools/build/stfs_use.exe --image demo.img --start-lba 2048 get /big.bin --seed 1
tools/build/stfs_use.exe --image demo.img --start-lba 2048 ls /
```

> Command flags follow each tool’s `--help`. On Windows use `.exe`; on other platforms use the artifact names produced by `tools/*.py`.

To try the Windows kernel driver, read the build and diagnostics sections of [windows-driver/README.md](windows-driver/README.md) first. Load it in a test VM only; there is currently no signed installer, so loading an unsigned test driver requires your own test-signing environment.

## How to verify

```bash
python verify/run_all.py        # all packages: build + AC acceptance + joint tests + L1 real-image E2E (recommended entry)
python verify/gate_all.py       # 36-step master gate (deps / headers / mechanical checks / mutations / quality / aarch64 step)
python verify/vm_smoke.py       # QEMU + OVMF real-firmware smoke (currently 290 checks / 0 failures)
python verify/check_public_sync.py   # public-surface scan; must return rc=0 before syncing the public repo
```

- Single package: `python 40-元数据引擎/build.py` (six stages: C11 `-Werror` build, link, AC tests, UEFI/cross link, no-allocation/no-assert scans, C/C++ header dual compile).
- Driver builds and gates use their own toolchain, documented in [windows-driver/README.md](windows-driver/README.md); artifacts can be checked with `verify/check_build_proof.py`.
- `vm_smoke.py` contains timing assertions: do not run heavy builds concurrently, and never start two guests at once.

## Architecture at a glance

![StFS architecture](assets/architecture.svg)

```
       Windows apps / Win32 file APIs                  UEFI firmware
                    │                                      │
           windows-driver (.sys)                    B0 EFI read-only driver
        FSD / IRP ⇄ ABI translation, no disk format           │
                    │                                      │
                    └──────────────┬───────────────────────┘
                                   ▼
                    05 API assembly (stfs.h / kernel table)
                                   │
     ┌──────────────┬──────────────┼──────────────┬───────────────┐
     ▼              ▼              ▼              ▼               ▼
 40 metadata    50 logging &    60 cross-file  70 file blocks  80 translation
 engine (CoW,   recovery       area (pending  & allocation    & hot cache
 txn, ledger,   (3-tier logs,  queue, handoff) (reserve,       (request
 snapshots,     checkpoints,                  growth,         translation,
 predictor)     replay)                       reclaim)        cache)
     └──────────────┴──────────────┼──────────────┴───────────────┘
                                   ▼
         30 storage abstraction (cluster I/O / bad sectors / SMART / zones)
                                   ▼
         20 compatibility & safe paths (layout v2 / CRC32C / offsets)
                                   ▼
            device: real volume / image file / UEFI Block IO
                                   ▲
         D0 volumes & partitions (MBR/GPT)   C0 compression   E0 refcount
```

Layering, the full write/read call chains and key invariants (transactions, logs, prediction, driver ABI) are in [ARCHITECTURE.md](ARCHITECTURE.md) (Chinese with an English abstract).

## Repository map

| Path | Contents |
| :--- | :--- |
| `05-API装配层/` … `E0-引用计数/` | Implementations matching the design packages; each has `README.md`, `FREEZE.md` (where applicable), `build.py` and tests |
| `windows-driver/` | Windows kernel driver (Python build script + C implementation + diagnostics and tests) |
| `linux-driver/`, `windows-format/` | Other platform shells and formatting tool surface (experimental) |
| `tools/` | Host tools: `stfs_image`, `d0_mkfs`, `stfs_use`, etc. |
| `verify/` | Shared build/acceptance infrastructure, master gate, real-firmware smoke, public-surface scanner |
| `fs-api-design/` | Submodule `stoa-api-design`: public C ABI `stfs.h` (single source of truth) |
| `.github/` | CI workflow and issue / PR templates |

## Known boundaries (not hidden)

- **No cross-version compatibility**; see the warning above.
- The Windows driver is currently intended for test VMs only; there is no signed distribution package.
- **Deletion is slow**: deleting a 4 KiB file from a 1 GiB-class volume measured ~0.9–1.1 s/file (NTFS is near zero but page-cached). Root cause is deletion read amplification plus multiple barriers/commits per delete. Create-side O(N) has been removed; delete-side work is still open.
- Aggregate concurrent-copy throughput is about half of host HDD raw write; there is room left. The predictor has not yet produced a significant end-to-end wall-clock speed-up.
- `05-API装配层/assembly.c` still includes two internal headers from package 40 (`chunk_sched_internal.h`, `meta_internal.h`) for kernel-subtable adapters. This is recorded as registered debt in the bypass whitelist; the right fix is a public contract from package 40.
- Snapshot / subvolume / recycle bin / compression surfaces are implemented and covered by core-package checks, but user-facing docs and E2E scenario coverage are still being filled in.
- Host/VM background load can shift overall throughput by 10–20%; compare runs using same-direction indicators and repeated rounds.

## Roadmap

Near-term, medium-term and research directions are in [ROADMAP.md](ROADMAP.md). Three things we most want to push:

1. **Bring write/delete/concurrent throughput closer to the HDD physical wall** (delete read amplification and barrier merging, write-preparation and commit-group tuning, real-world predictor gains).
2. **Move the predictor from “verifiable” to “perceptible”** (online tuning, cross-image attribution, collision and conflict boundaries).
3. **Make it easier for outsiders to start** (an installable test-VM image, a broader hardware/build matrix, end-to-end examples and documentation).

## Get involved

Issues, design challenges, failure reports and real-hardware data are welcome — especially counterexamples. See [CONTRIBUTING.md](CONTRIBUTING.md).

- Packages follow no-dynamic-allocation, no-assert, single-implementation and dual-compile discipline; see `COMMENT-STANDARD.md` and `STFS-RULINGS.md` at the repo root.
- The public repo carries a cleaned current snapshot only, no development history; API design lives at [arrow1031/stoa-api-design](https://github.com/arrow1031/stoa-api-design).
- Design discussion and issue tracking: [arrow1031/stoa-impl issues](https://github.com/arrow1031/stoa-impl/issues).

## License

[Apache License 2.0](LICENSE). Source files declare their license via SPDX; files without SPDX follow the root `LICENSE`. See [LICENSING.md](LICENSING.md).

---

Author: [arrow1031](https://github.com/arrow1031). If this project is useful or interesting to you, a star, a reproduced experiment or a counterexample is worth more than polite words.
