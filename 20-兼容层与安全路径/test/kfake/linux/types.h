/* 假内核头（**测试夹具**，不是 Linux 源码）：给 `-D__KERNEL__ -nostdinc` 编译
 * 提供最小类型面，用来把 `safepath.h` 的**内核档**（第 ① 档）真正编一遍。
 * 判据见 `20-兼容层与安全路径/build.py` 的阶段 K。 */
#ifndef _FK_TYPES_H
#define _FK_TYPES_H
#include <linux/stddef.h>
#include <linux/limits.h>
typedef __SIZE_TYPE__    size_t;
typedef __INTPTR_TYPE__  intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;
typedef __INT64_TYPE__   int64_t;  typedef __UINT64_TYPE__  uint64_t;
typedef __INT32_TYPE__   int32_t;  typedef __UINT32_TYPE__  uint32_t;
typedef __INT16_TYPE__   int16_t;  typedef __UINT16_TYPE__  uint16_t;
typedef __INT8_TYPE__    int8_t;   typedef __UINT8_TYPE__   uint8_t;
#endif
