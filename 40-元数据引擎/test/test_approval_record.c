/*
 * test_approval_record.c — 40 · ★task-241：批准记录**盘上 64 B 格式**（编解码 + 读回校验）
 * （独立可执行，由 build.py 附加阶段跑；纯函数，不碰设备）
 *
 * 钉住：
 *   ① 封口记录 → encode 64 B → decode 回逐字段相等；decode 结果喂 stfs_ch_approval_gate 通过；
 *   ② 换 job_id 的 job 喂 gate ⇒ APPROVAL_STALE；
 *   ③ 结构字段各改一处（魔数 / 版本 / record_bytes / flags / reserved / reserved_tail）⇒ RECORD_CORRUPT；
 *   ④ 字段区任改一字节（job_id / src_size / src_crc32c / src_fnv1a / approver_id / approved_at_ms /
 *      approved / record_crc32c）⇒ APPROVAL_STALE（同一份内存记录 CRC，不另算第二份）；
 *   ⑤ 长度 != 64 ⇒ RECORD_CORRUPT；encode 容量 63 ⇒ BAD_ARG；encode 未封口记录 ⇒ APPROVAL_STALE；
 *   ⑥ 空指针 ⇒ BAD_ARG；decode 不写 out（失败路径零副作用）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "chunk_handoff_internal.h"

#include <stdio.h>
#include <string.h>

static int g_checks;
static int g_fails;

static void chk(int cond, const char *msg)
{
    g_checks++;
    if (!cond) {
        g_fails++;
        printf("  FAIL %s\n", msg);
    }
}

static void mk_record(stfs_ch_approval_t *a)
{
    memset(a, 0, sizeof(*a));
    a->job_id = 0x0123456789abcdefull;
    a->src_size = 65536u;
    a->src_crc32c = 0xdeadbeefu;
    a->src_fnv1a = 0x12345678u;
    a->approver_id = 7u;
    a->approved_at_ms = 1700000000123ull;
    a->approved = 1u;
    stfs_ch_approval_seal(a);
}

int main(void)
{
    stfs_ch_approval_t a;
    stfs_ch_approval_t d;
    stfs_ch_approval_t sentinel;
    stfs_ch_job_t job;
    uint8_t rec[STFS_CH_APPROVAL_RECORD_BYTES];
    uint8_t bad[STFS_CH_APPROVAL_RECORD_BYTES];
    uint8_t small[STFS_CH_APPROVAL_RECORD_BYTES - 1u];
    int32_t rc;
    static const unsigned field_offsets[] = { 16u, 20u, 24u, 28u, 32u, 36u, 40u, 44u, 48u, 52u };
    unsigned i;

    memset(&job, 0, sizeof(job));
    mk_record(&a);

    /* ① 往返 + 闸门 */
    memset(rec, 0xCC, sizeof(rec));
    rc = stfs_ch_approval_encode(&a, rec, (uint32_t)sizeof(rec));
    chk(rc == STFS_CH_OK, "encode sealed record -> OK");
    chk(rec[0] == (uint8_t)'S' && rec[1] == (uint8_t)'T' && rec[2] == (uint8_t)'F' && rec[3] == (uint8_t)'A',
        "magic = STFA at 0..4");
    chk(rec[4] == 1u && rec[5] == 0u && rec[6] == 64u && rec[7] == 0u, "u16 version/record_bytes at 4..8");
    memset(&d, 0xAA, sizeof(d));
    rc = stfs_ch_approval_decode(rec, (uint32_t)sizeof(rec), &d);
    chk(rc == STFS_CH_OK, "decode -> OK");
    chk(d.job_id == a.job_id && d.src_size == a.src_size && d.src_crc32c == a.src_crc32c &&
        d.src_fnv1a == a.src_fnv1a && d.approver_id == a.approver_id &&
        d.approved_at_ms == a.approved_at_ms && d.approved == a.approved &&
        d.record_crc32c == a.record_crc32c, "decode 逐字段 == 原记录");
    job.job_id = a.job_id; job.file_size = a.src_size;
    chk(stfs_ch_approval_gate(&job, &d) == STFS_CH_OK, "decoded 记录喂 gate -> 通过");
    job.job_id = a.job_id + 1ull;
    chk(stfs_ch_approval_gate(&job, &d) == STFS_CH_ERR_APPROVAL_STALE, "另一个 job 喂 gate -> STALE");

    /* ③ 结构字段各改一处 ⇒ RECORD_CORRUPT */
    {
        static const unsigned struct_offsets[] = { 0u, 2u, 4u, 6u, 8u, 12u, 56u, 60u };
        unsigned k;
        for (k = 0; k < (unsigned)(sizeof(struct_offsets) / sizeof(struct_offsets[0])); k++) {
            memcpy(bad, rec, sizeof(rec));
            bad[struct_offsets[k]] ^= 0x01u;
            memset(&d, 0x5A, sizeof(d));
            sentinel = d;
            rc = stfs_ch_approval_decode(bad, (uint32_t)sizeof(bad), &d);
            chk(rc == STFS_CH_ERR_RECORD_CORRUPT, "结构字节被改 -> RECORD_CORRUPT");
            chk(memcmp(&d, &sentinel, sizeof(d)) == 0, "失败路径不写 out");
        }
    }

    /* ④ 字段区各改一字节 ⇒ APPROVAL_STALE */
    for (i = 0; i < (unsigned)(sizeof(field_offsets) / sizeof(field_offsets[0])); i++) {
        memcpy(bad, rec, sizeof(rec));
        bad[field_offsets[i]] ^= 0x80u;
        rc = stfs_ch_approval_decode(bad, (uint32_t)sizeof(bad), &d);
        chk(rc == STFS_CH_ERR_APPROVAL_STALE, "字段字节被改 -> APPROVAL_STALE");
    }

    /* ⑤ 长度 / 容量 / 未封口 */
    rc = stfs_ch_approval_decode(rec, 63u, &d);
    chk(rc == STFS_CH_ERR_RECORD_CORRUPT, "长度 63 -> RECORD_CORRUPT");
    rc = stfs_ch_approval_decode(rec, 65u, &d);
    chk(rc == STFS_CH_ERR_RECORD_CORRUPT, "长度 65 -> RECORD_CORRUPT");
    rc = stfs_ch_approval_encode(&a, small, (uint32_t)sizeof(small));
    chk(rc == STFS_CH_ERR_BAD_ARG, "encode 容量 63 -> BAD_ARG");
    rc = stfs_ch_approval_encode(&a, rec, 65u);
    chk(rc == STFS_CH_OK, "encode 容量 65（>= 64）-> OK，只写 64 B");
    a.record_crc32c ^= 1u;
    rc = stfs_ch_approval_encode(&a, rec, (uint32_t)sizeof(rec));
    chk(rc == STFS_CH_ERR_APPROVAL_STALE, "encode 未封口记录 -> APPROVAL_STALE");

    /* ⑥ 空指针 */
    chk(stfs_ch_approval_encode(0, rec, 64u) == STFS_CH_ERR_BAD_ARG, "encode NULL a -> BAD_ARG");
    chk(stfs_ch_approval_encode(&a, 0, 64u) == STFS_CH_ERR_BAD_ARG, "encode NULL out -> BAD_ARG");
    chk(stfs_ch_approval_decode(rec, 64u, 0) == STFS_CH_ERR_BAD_ARG, "decode NULL out -> BAD_ARG");
    chk(stfs_ch_approval_decode(0, 64u, &d) == STFS_CH_ERR_BAD_ARG, "decode NULL in -> BAD_ARG");

    printf("approval-record: %d 检查 / %d 失败\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
