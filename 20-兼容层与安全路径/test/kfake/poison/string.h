/* 假内核头（**负例毒丸**，测试夹具）：让"内核档改回 <string.h>"这件事**必然编不过**。
 *
 * 为什么需要它：判据的负例要证明"内核档取 <linux/string.h> 是**承重**的"。
 * 但在本机用 zig 编译时，即便给了 `-nostdinc -nostdlibinc`，编译器仍可能搜到自带的
 * C 库头 ⇒ 负例**编得过**、判据没牙（实测踩到）。真 kbuild 里没有 libc 头，
 * 所以这里用一个**会 #error 的 string.h** 把"没有 libc 头"这件事显式化。
 *
 * 它只在**负例**那次编译里通过 `-I` 排在最前面；正例不包含 <string.h>，不受影响。
 */
#error "内核档（__KERNEL__）不得包含 <string.h>：kbuild 用 -nostdinc，且 FORTIFY 把 memcpy/memset 定义成宏"
