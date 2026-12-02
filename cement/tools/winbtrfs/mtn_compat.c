/* 兼容垫片：让 WinBtrfs 能在 WDK 26100 + zig/clang 下链接
 *
 * 这些符号原本由 MSVC 的 CRT 内建 / MASM 汇编 / 更新的 ntoskrnl 导入库提供。
 * 全部是「环境差异」，不是 WinBtrfs 的逻辑问题。
 */
#include <ntddk.h>

/* 1) KeQuerySystemTime —— 我们的 10.0.22621 导入库里没有这个符号（grep 有、lld 说未定义），
 *    用 Precise 转接，语义等价（后者精度更高）。 */
void KeQuerySystemTime(PLARGE_INTEGER CurrentTime)
{
    KeQuerySystemTimePrecise(CurrentTime);   /* WDK 26100 的原型是 void(PLARGE_INTEGER) */
}

/* 2) __readcr4 —— clang 的 msvc 目标不给这个内建，且 x64 不支持内联汇编写法。
 *    btrfs 只用它判断 AVX 是否开启（btrfs.c:6017 读 CR4.OSXSAVE）；
 *    回 0 = 不走 AVX 路径，自动退到 SSE2，安全。 */
unsigned __int64 __readcr4(void)
{
    return 0;
}

/* 3) _byteswap_* —— MSVC CRT 内建，freestanding 下没有 */
unsigned long _byteswap_ulong(unsigned long v)
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

unsigned __int64 _byteswap_uint64(unsigned __int64 v)
{
    return ((unsigned __int64)_byteswap_ulong((unsigned long)v) << 32) |
           (unsigned __int64)_byteswap_ulong((unsigned long)(v >> 32));
}

/* 4) do_xor_sse2 / do_xor_avx2 —— 原本在 crc32c-masm.asm（MASM）里。
 *    GAS 版（crc32c-gas.S）没有这两个符号，用普通 C 循环补上：
 *    语义是 buf1 ^= buf2 共 len 字节，向量化与否只影响性能。 */
void __stdcall do_xor_sse2(unsigned char *buf1, unsigned char *buf2, unsigned long len)
{
    unsigned long i;
    for (i = 0; i < len; i++) buf1[i] ^= buf2[i];
}

void __stdcall do_xor_avx2(unsigned char *buf1, unsigned char *buf2, unsigned long len)
{
    unsigned long i;
    for (i = 0; i < len; i++) buf1[i] ^= buf2[i];
}
