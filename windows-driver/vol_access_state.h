/*
 * vol_access_state.h — 每卷访问状态的**唯一判决真源**（2026-12-16）
 *
 * 为什么单独成头：驱动与**离线用例**共用同一份转换表。变异自证不再占用开机路径：
 *   把 PROBING→RW 从这里删掉 ⇒ `windows-driver/test/test_vol_access.c` 立刻红（host 编译，几毫秒）。
 * 纪律：RO_* → RW 永远禁止（可降不可自升）。
 */
#ifndef STFS_VOL_ACCESS_STATE_H
#define STFS_VOL_ACCESS_STATE_H

#define STFS_VOL_UNKNOWN     0
#define STFS_VOL_PROBING     1
#define STFS_VOL_RW          2
#define STFS_VOL_RO_DEGRADED 3
#define STFS_VOL_RO_REQUIRED 4

static inline int stfs_vol_transition_allowed(int from, int to)
{
    if (from == to) { return 1; }                     /* 同态幂等 */
    switch (from) {
    case STFS_VOL_UNKNOWN:     return (to == STFS_VOL_PROBING || to == STFS_VOL_RW) ? 1 : 0;
    case STFS_VOL_PROBING:     return (to == STFS_VOL_RW || to == STFS_VOL_RO_DEGRADED ||
                                       to == STFS_VOL_RO_REQUIRED || to == STFS_VOL_UNKNOWN) ? 1 : 0;
    case STFS_VOL_RW:          return (to == STFS_VOL_RO_DEGRADED || to == STFS_VOL_UNKNOWN) ? 1 : 0;
    case STFS_VOL_RO_DEGRADED:
    case STFS_VOL_RO_REQUIRED: return (to == STFS_VOL_UNKNOWN) ? 1 : 0;
    default:                   return 0;
    }
}

#endif /* STFS_VOL_ACCESS_STATE_H */
