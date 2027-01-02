/*
 * invalidate.c —— 动作 80（翻译层与热缓存）批 80-A：世代映射与失效通知
 *
 * 覆盖：AC-80.5（失效通知幂等、可丢失、可乱序、可重放）
 *       AC-80.4 的权威侧（`stfs_tl_gen_map_bump` 不经通知通道推进世代）
 *
 * 机制（对应开发包《关键设计点 2》"世代号式失效 vs 列表式失效"）：
 *   通知携带单调 `since_seq`；接收方只应用 `since_seq > last_seq` 的通知，
 *   并对每个主体取**世代最大值**。由此四性质都是构造性成立，而不是靠约定：
 *
 *   · 幂等：同一条通知再来一次，`since_seq <= last_seq` ⇒ 整条忽略，无副作用；
 *   · 可乱序：旧序号后到 ⇒ 整条忽略；即使某条通知里带着**较旧的世代**，
 *             按主体取最大值也不会把世代降回去；
 *   · 可重放：整段通知日志重放 ⇒ 所有序号都不大于 `last_seq` ⇒ 全部忽略；
 *   · 可丢失：漏收一条不影响正确性 —— 权威路径 `stfs_tl_gen_map_bump` 已就地
 *             推进世代，而缓存查询走**版本比较**，与"是否收到通知"无关。
 *
 * 本文件为纯逻辑层：无动态分配、无全局可变状态、无宿主头，可 freestanding 编译。
 */

#include "stfs_translate.h"

/* ---- 内部：槽位查找 / 取空槽（世代映射的单一实现点） ---- */

static stfs_tl_gen_slot_t *tl_gen_find(stfs_tl_gen_map_t *map,
                                       const stfs_subject_t *subject)
{
    uint32_t i;

    for (i = 0u; i < STFS_TL_GEN_MAP_SLOTS; ++i) {
        if ((map->slots[i].used != 0u) &&
            stfs_tl_subject_same_key(&map->slots[i].subject, subject)) {
            return &map->slots[i];
        }
    }
    return NULL;
}

static stfs_tl_gen_slot_t *tl_gen_free(stfs_tl_gen_map_t *map)
{
    uint32_t i;

    for (i = 0u; i < STFS_TL_GEN_MAP_SLOTS; ++i) {
        if (map->slots[i].used == 0u) {
            return &map->slots[i];
        }
    }
    return NULL;
}

static void tl_gen_clear_slot(stfs_tl_gen_slot_t *slot)
{
    slot->subject.kind = 0u;
    slot->subject.reserved0 = 0u;
    slot->subject.a = 0u;
    slot->subject.b = 0u;
    slot->subject.gen = 0u;
    slot->subject.reserved1 = 0u;
    slot->used = 0u;
    slot->reserved0 = 0u;
}

/* ---- 公开接口 ---- */

stfs_status_t stfs_tl_gen_map_init(stfs_tl_gen_map_t *map)
{
    uint32_t i;

    if (map == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < STFS_TL_GEN_MAP_SLOTS; ++i) {
        tl_gen_clear_slot(&map->slots[i]);
    }
    map->struct_size = (uint32_t)sizeof(stfs_tl_gen_map_t);
    map->count = 0u;
    map->last_seq = 0u;
    map->applied = 0u;
    map->ignored = 0u;
    return STFS_OK;
}

stfs_status_t stfs_tl_gen_map_register(stfs_tl_gen_map_t *map,
                                       const stfs_subject_t *subject)
{
    stfs_tl_gen_slot_t *slot;

    if (map == NULL || subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_tl_subject_kind_valid(subject) || subject->gen == 0u) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = tl_gen_find(map, subject);
    if (slot == NULL) {
        slot = tl_gen_free(map);
        if (slot == NULL) {
            return STFS_ERR_BUFFER_TOO_SMALL;
        }
        slot->used = 1u;
        map->count++;
    }
    slot->subject = *subject;
    return STFS_OK;
}

stfs_status_t stfs_tl_gen_map_current(const stfs_tl_gen_map_t *map,
                                      const stfs_subject_t *subject,
                                      stfs_gen_t *out_gen)
{
    uint32_t i;

    if (map == NULL || subject == NULL || out_gen == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    for (i = 0u; i < STFS_TL_GEN_MAP_SLOTS; ++i) {
        if ((map->slots[i].used != 0u) &&
            stfs_tl_subject_same_key(&map->slots[i].subject, subject)) {
            *out_gen = map->slots[i].subject.gen;
            return STFS_OK;
        }
    }
    return STFS_ERR_SUBJECT_UNKNOWN;
}

stfs_status_t stfs_tl_gen_map_bump(stfs_tl_gen_map_t *map,
                                   const stfs_subject_t *subject,
                                   stfs_gen_t new_gen)
{
    stfs_tl_gen_slot_t *slot;

    if (map == NULL || subject == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (!stfs_tl_subject_kind_valid(subject)) {
        return STFS_ERR_INVALID_ARG;
    }
    slot = tl_gen_find(map, subject);
    if (slot == NULL) {
        return STFS_ERR_SUBJECT_UNKNOWN;
    }
    if (new_gen <= slot->subject.gen) {
        return STFS_ERR_VERSION_MISMATCH;
    }
    slot->subject.gen = new_gen;
    return STFS_OK;
}

/* 失效通知选项的**加性尺寸下限** = 本层真的读的最后一个字段末端（2026-12-14）。
 *
 * 本层读 `subject_count` / `since_seq` / `subjects`（并按其逐条读 `subjects[i]`）
 * ⇒ 最远读到 `subjects` 末端 = 32；`reserved0` 夹在中间、本层不解释但同样被下限覆盖
 * ⇒ 今天下限 **等于** sizeof。加性只体现"更长照收"这一半（尾部再追加字段时下限不变）。
 * **不许**改回 `!= sizeof`：那会把"调用方头比库新"直接判死。 */
#define STFS_TL_INVALIDATE_OPTS_MIN_BYTES                                       \
    ((uint32_t)(offsetof(stfs_subject_invalidate_options_t, subjects) +         \
                sizeof(((stfs_subject_invalidate_options_t *)0)->subjects)))

stfs_status_t stfs_tl_subject_invalidate(stfs_tl_gen_map_t *map,
                                         const stfs_subject_invalidate_options_t *opts)
{
    uint32_t i;
    uint32_t absent = 0u;

    if (map == NULL || opts == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->struct_size < STFS_TL_INVALIDATE_OPTS_MIN_BYTES) {
        return STFS_ERR_STRUCT_SIZE_INVALID;
    }
    if (opts->subject_count > STFS_TL_GEN_MAP_SLOTS) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }
    if (opts->subject_count > 0u && opts->subjects == NULL) {
        return STFS_ERR_INVALID_ARG;
    }
    if (opts->since_seq == 0u) {
        return STFS_ERR_INVALID_ARG;
    }

    /* 第一遍：整批校验（任一条非法 ⇒ 整条通知拒绝，不留半截效果）。 */
    for (i = 0u; i < opts->subject_count; ++i) {
        if (!stfs_tl_subject_kind_valid(&opts->subjects[i]) ||
            opts->subjects[i].gen == 0u) {
            return STFS_ERR_INVALID_ARG;
        }
        if (tl_gen_find(map, &opts->subjects[i]) == NULL) {
            /* 同一批里重复出现的未知主体只在表里占**一个**槽：容量预检必须按去重后的
             * 新增槽数算，否则 2 条重复通知会把"还差 1 槽"误判成"差 2 槽" ⇒ 假
             * BUFFER_TOO_SMALL（第二遍本来只会新增 1 个槽）。 */
            uint32_t dup = 0u;
            uint32_t j;

            for (j = 0u; j < i; j++) {
                if (stfs_tl_subject_same_key(&opts->subjects[j], &opts->subjects[i])) {
                    dup = 1u;
                    break;
                }
            }
            if (dup == 0u) {
                absent++;
            }
        }
    }

    /* 陈旧 / 重复 / 乱序 / 重放：序号不前进 ⇒ 整条通知忽略（幂等，无副作用）。 */
    if (opts->since_seq <= map->last_seq) {
        map->ignored++;
        return STFS_OK;
    }

    /* 容量预检：不足则整条拒绝（与"完整或整批拒绝"口径一致）。 */
    if (absent > (STFS_TL_GEN_MAP_SLOTS - map->count)) {
        return STFS_ERR_BUFFER_TOO_SMALL;
    }

    /* 第二遍：整批应用。按主体取世代最大值 —— 较旧的世代绝不覆盖较新的。 */
    for (i = 0u; i < opts->subject_count; ++i) {
        stfs_tl_gen_slot_t *slot = tl_gen_find(map, &opts->subjects[i]);

        if (slot == NULL) {
            slot = tl_gen_free(map);
            slot->used = 1u;
            slot->subject = opts->subjects[i];
            map->count++;
        } else if (opts->subjects[i].gen > slot->subject.gen) {
            slot->subject.gen = opts->subjects[i].gen;
        }
    }
    map->last_seq = opts->since_seq;
    map->applied++;
    return STFS_OK;
}
