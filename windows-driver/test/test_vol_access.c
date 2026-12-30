/* test_vol_access.c — 离线用例：访问状态转换表（纯 host 编译，不占开机路径）。 */
#include "vol_access_state.h"
#include <stdio.h>

static int fails = 0;
#define EXPECT(from, to, want) do { \
    if (stfs_vol_transition_allowed((from), (to)) != (want)) { \
        printf("FAIL %d->%d want %d\n", (int)(from), (int)(to), (int)(want)); fails++; } \
} while (0)

int main(void)
{
    /* 正路必须通 */
    EXPECT(STFS_VOL_UNKNOWN, STFS_VOL_PROBING, 1);
    EXPECT(STFS_VOL_UNKNOWN, STFS_VOL_RW, 1);
    EXPECT(STFS_VOL_PROBING, STFS_VOL_RW, 1);          /* ← 变异：删掉这条 ⇒ 本用例必红 */
    EXPECT(STFS_VOL_PROBING, STFS_VOL_RO_DEGRADED, 1);
    EXPECT(STFS_VOL_PROBING, STFS_VOL_RO_REQUIRED, 1);
    EXPECT(STFS_VOL_RW, STFS_VOL_RW, 1);               /* 幂等 */
    EXPECT(STFS_VOL_RW, STFS_VOL_RO_DEGRADED, 1);
    EXPECT(STFS_VOL_RO_DEGRADED, STFS_VOL_UNKNOWN, 1);
    /* 反路必须堵 */
    EXPECT(STFS_VOL_RO_DEGRADED, STFS_VOL_RW, 0);      /* 可降不可自升 */
    EXPECT(STFS_VOL_RO_REQUIRED, STFS_VOL_RW, 0);
    EXPECT(STFS_VOL_RO_REQUIRED, STFS_VOL_PROBING, 0);
    printf("vol-access: %s (%d fails)\n", fails == 0 ? "OK" : "FAIL", fails);
    return (fails == 0) ? 0 : 1;
}
