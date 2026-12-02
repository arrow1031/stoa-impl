/* 假内核头（测试夹具）：`offsetof` / `NULL`。
 * 为什么内核档必须取 <linux/stddef.h>：kbuild 传 `-nostdinc`，而发行版的
 * `linux-headers-*` 树不补 `-isystem` ⇒ `<stddef.h>` 直接 fatal（T20 第一红点）。 */
#ifndef _FK_STDDEF_H
#define _FK_STDDEF_H
#ifndef NULL
#  define NULL ((void *)0)
#endif
#define offsetof(t, m) __builtin_offsetof(t, m)
#endif
