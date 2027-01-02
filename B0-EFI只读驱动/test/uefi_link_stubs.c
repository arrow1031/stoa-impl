/*
 * uefi_link_stubs.c — 仅供 **UEFI 目标链接** 的两个符号
 * ============================================================================
 * 归属：开发包 `B0-EFI只读驱动`（`test/` 下的验收器具）。
 *
 * 为什么单列一个文件、而且**刻意不进** `build.py` 的 `sources`/`tests`：
 *   · `__chkstk`：x64 ABI 下**栈帧 > 4 KB** 的函数会先调它做栈探测。包 20 的
 *     `stfs_sp_uefi_io()` 里有 `uint8_t blk[4096]` 的栈上中转缓冲 ⇒ 帧超过 4 KB
 *     ⇒ 引用 `__chkstk`。UEFI 下栈由固件一次性分配（没有 Windows 用户态那种守卫页），
 *     故空实现即可；正式产品应链接 EDK II 的 `BaseLib`（它自带实现）。
 *   · `_fltused`：MSVC ABI 的"本模块用过浮点"标记，UEFI 目标链接时需要。
 *   两个符号**只在 UEFI 链接时**需要；把它们塞进宿主（Windows/Linux）链接会引入
 *   无谓的符号面，甚至与编译器运行时撞名 ⇒ 由 `test/qemu_ovmf.py` 显式加进链接行。
 *
 * 来源：包 20 的阶段 4 只**编译**不链接，所以它自己的验收看不见这两条；
 * `tools/vm/uefi_probe.c` 是首个暴露者，本文件的写法与它一致（实测可跑）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

__asm__(".global __chkstk\n"
        "__chkstk:\n"
        "\tret\n");

int _fltused = 0;
