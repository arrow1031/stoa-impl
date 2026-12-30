/* 假内核头（测试夹具）—— **刻意模拟内核 FORTIFY**：`memcpy`/`memset` 是**宏**。
 * 这正是内核档的立论：自声明 `void *memcpy(...)` 会与宏相撞
 * （T20 实测：`fortify-string.h:594:63: error: expected identifier or '(' before '{' token`）。
 * ⇒ 把 `safepath.h` 的内核档改回 `<string.h>` 时，本夹具让那条路径**编不过**（负例）。 */
#ifndef _FK_STRING_H
#define _FK_STRING_H
#include <linux/types.h>
#define memcpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define memset(d, c, n) __builtin_memset((d), (c), (n))
#endif
