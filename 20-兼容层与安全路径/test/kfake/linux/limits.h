/* 假内核头（测试夹具）：整数上限（`safepath.h`/`stfs.h` 的内核档会用到）。 */
#ifndef _FK_LIMITS_H
#define _FK_LIMITS_H
#define UINT64_MAX  __UINT64_MAX__
#define INT64_MAX   __INT64_MAX__
#define UINT32_MAX  __UINT32_MAX__
#define INT32_MAX   __INT32_MAX__
#define UINT16_MAX  __UINT16_MAX__
#define UINT8_MAX   __UINT8_MAX__
#define UINT_MAX    __UINT_MAX__
#endif
