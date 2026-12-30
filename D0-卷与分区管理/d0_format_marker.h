/*
 * d0_format_marker.h — 半格式化**意图记录**（marker）与补全动作的**输入/计算**
 * ============================================================================
 * 归属：开发包 `D0-卷与分区管理`（格式化路径旁）。加性新增，不改任何既有结构/ABI。
 * 设计依据：`docs/SELFHEAL-DESIGN-2026-12-14.md`（§三 枚举表 / §四 位置 / §五 三态）；
 *           本阶段（1a）的验收、边界与路径差异见 `docs/SELFHEAL-1A-2026-12-14.md`。
 *
 * ★ 读写按「动作」管理（2026-12-14 人类定；本模块的结构就是这一条的落地）：
 *   每个动作 = 「读这个 → 算这个 → 写这个」。读不到 / 形状不对 ⇒ **算不出来** ⇒ 走不到写
 *   那一步（零写入是结构性的，不靠一道额外的「能不能写」闸门）。
 *   所以本模块**没有**「身份判定」这一层：marker 的 magic+CRC+版本+字段域自洽是**动作的
 *   输入检查**（`d0_marker_parse()`），能算出目标字节这件事本身就是「这是我们自己的
 *   半格式化」的证明 —— 外来字节给不出可解析的意图记录，也就算不出任何要写的字节。
 *
 * 本模块是**纯函数层**：零 IO、零分配、零打印、无宿主头（freestanding）。
 *   ① `d0_marker_*`   —— 一个 512 B 意图记录的构造 / 自校验 / 重放；
 *   ② `d0_resume_plan()` —— 「把这次格式化做完」这个动作的**输入检查 + 计算**：
 *      它只回答「下一个要写的字节是什么、还差哪一步」，不写盘。落盘由调用方
 *      （`tools/d0_mkfs.c --resume`）执行；每步写什么由 marker 唯一决定（幂等）。
 *
 * ★ 为什么 marker 放在 LBA 3 / LBA 7（两条硬约束 + 一条如实登记的边界）：
 *   · 在分配器**永不发放**的保留前缀内（`40/ledger.c` 的 `STFS_META_USED_RESERVED`：
 *     `[0, end)`，工具路径 end=12 簇 / API 路径 end=80 簇）⇒ 文件数据不会写到它上面；
 *   · 在 `STFS_FORMAT_ZERO_METADATA` 覆盖区之外（`d0_format.c` 的 `d0_vf_zero_metadata()`：
 *     只清总账/引导表/事件区/借用区/副区）⇒ 格式化第一步不会把自己写下的意图清掉；
 *   · **已知边界（如实登记，不许说成双副本免疫一切）**：两份副本同在常见盘的**同一 4 KiB
 *     物理扇区**内（LBA 0..7）⇒ 只防 **512 B 撕裂**，**不防 4 KiB 撕裂**。4 KiB 撕裂会同时
 *     毁掉首扇区卷头与 LBA 2 副本，那种盘本来就认不出（落 ③ 态），不会被误判成可补。
 *
 * ★ 向后兼容（老卷不许被拒）：LBA 3/7 读到合法魔数 + CRC 才当回事；全 0 / 垃圾 / 老卷的
 *   旧内容一律视为「没有 marker」⇒ 逐字走今天的行为。因此**不动** `STFS_DISK_FORMAT_VERSION`，
 *   也不需要任何老卷迁移。
 *
 * ★ 拒绝分类（`docs/SELFHEAL-1A-2026-12-14.md` §拒绝分类）—— 每个 `D0_ACT_WHY_*` 的注释
 *   都标了性质：🟦 客观不允许（输入不存在/形状不对）/ 🟥 有意拒绝（必须写清差什么）/
 *   ❌ 静默（本模块没有：每个 CANNOT 都带 `why` + 具体字段）。
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef STFS_D0_FORMAT_MARKER_H
#define STFS_D0_FORMAT_MARKER_H

#include "stfs.h"
#include "stfs_disk_layout.h"   /* STFS_LAYOUT_*（布局常量单一事实源） */
#include "stfs_storage_layout.h"/* STFS_ST_SECTOR_BYTES（包 30 单一事实源） */
#include "meta.h"               /* stfs_meta_ledger_view_t / stfs_meta_format_request_t */

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. 位置与格式版本
 * ========================================================================== */

/** 主副本 LBA（分区相对；在保留前缀内、兼容区内、格式化不写它）。 */
#define D0_MARKER_LBA_PRIMARY   3u
/** 备份 LBA（同为保留前缀内；与主份**不同扇区**，但同一 4 KiB 物理扇区可能重合）。 */
#define D0_MARKER_LBA_BACKUP    7u

/** 意图记录的身份魔数："STFSFMR1"（小端）。**不复用** `STFS_LEDGER_MAGIC`：
 *  marker 与总账是两种记录，同一魔数会让「读错位置」变成静默误认。 */
#define D0_MARKER_MAGIC         UINT64_C(0x31524D4653465453)
/** marker 自身格式版本（与盘上格式版本各自独立演进）。 */
#define D0_MARKER_VERSION       1u
/** 头记录定长（CRC 覆盖 [0, 252)，[256,512) 必须全 0 —— 与自述超级块同一纪律）。 */
#define D0_MARKER_STRUCT_SIZE   256u
/** CRC32C 的落点（记录最后 4 字节）。 */
#define D0_MARKER_CRC_OFFSET    252u
/** 记录之后到扇区尾的预埋区起点（**不在 CRC 覆盖内** ⇒ 必须显式禁零）。 */
#define D0_MARKER_RESERVED_BIG  256u

/** 状态：格式化已开始（S0 已落、S8 未落）。 */
#define D0_MARKER_STATE_BEGIN   1u
/** 状态：格式化已完成（S8 已落；下一次看到它 = 正常卷）。 */
#define D0_MARKER_STATE_CLEAR   2u

/** 产出者：工具面（`d0_mkfs`）—— 根日志区头由它写（S5），故补全也要写。 */
#define D0_MARKER_ORIGIN_TOOL   1u
/** 产出者：API 面（`d0_volume_format`）—— 目标态**没有** S5（见文档 §路径差异表）。 */
#define D0_MARKER_ORIGIN_API    2u

/* ==========================================================================
 * 2. 意图记录（内存形态；盘上是定长 256 B 的小端记录，逐字段显式落点）
 * ========================================================================== */

/**
 * 一份格式化意图。字段集 = 补全**唯一需要**的输入：所有产出都是它的纯函数
 * （总账/引导表/日志头/自述都由这些常量 + 容量决定）⇒ 同一份 marker 补 N 次逐字节相同。
 *
 * **不放时间戳**：放进去就不再幂等（C1 的判据是「补 N 次产出字节级相同」）。
 * 也不放设备路径：`uuid` 已经是派生产物，重放它即可，不需要原始输入。
 */
typedef struct d0_marker {   /* 具名 tag：`d0_format.h` 只用前向声明，避免头文件成环 */
    uint32_t struct_size;          /* = sizeof(d0_marker_t)；调用方门槛 */
    uint32_t state;                /* D0_MARKER_STATE_* */
    uint32_t seq;                  /* 写序号（主备不一致时取较大；必须 > 0） */
    uint32_t origin;               /* D0_MARKER_ORIGIN_* */
    uint32_t cluster_size;         /* 4096 / 16384 / 65536 */
    uint32_t label_len;            /* <= STFS_META_LABEL_BYTES */
    uint64_t total_sectors;        /* 卷容量（补全时的几何互证面之一） */
    uint64_t vol_attrs;            /* STFS_VOLATTR_* 的请求值 */
    uint64_t journal_total_bytes;  /* 0 = 由包 40 的默认策略决定（原样重放） */
    uint64_t root_log_cluster;
    uint64_t checkpoint_cluster;
    uint64_t crossfile_start_cluster;
    uint32_t crossfile_clusters;
    uint32_t format_flags;         /* 请求的 STFS_FORMAT_* 位（原样重放） */
    uint8_t  uuid[16];
    uint8_t  fs_type_guid[16];
    char     label[STFS_META_LABEL_BYTES];
} STFS_ALIGN8 d0_marker_t;

/* ==========================================================================
 * 3. 构造 / 自校验 / 重放（「读这个」与「算这个」两步）
 * ========================================================================== */

/**
 * 把一个 `d0_marker_t` 打成 512 B 扇区（`sec` 必须是 512 B 可写缓冲）。
 * 规则：整扇区先清零 → 落字段 → 算 CRC（覆盖 [0,252)）⇒ [256,512) 天然全 0。
 * 字段越域（state/origin/seq==0/cluster_size/label_len）⇒ `STFS_ERR_INVALID_ARG`：
 * 写一个自己都读不回来的意图记录比不写更糟（不静默截断）。
 */
stfs_status_t d0_marker_build(uint8_t *sec, const d0_marker_t *m);

/** 把 BEGIN 记录转成 CLEAR 记录（S8 的「算这个」）：字段逐字保留，只换 state。 */
stfs_status_t d0_marker_build_clear(uint8_t *sec, const d0_marker_t *begin);

/*
 * 读回判据（全部成立才 `STFS_OK`）：
 *   magic → struct_size == 256 → version == 1 → 字段域自洽（state/origin/seq/簇大小/标签长）
 *   → CRC32C 覆盖 [0,252) → [256,512) 全 0。
 * 任何一项不符 ⇒ `STFS_ERR_CORRUPT`（**「意图不可读」**：动作算不出来，不许猜着补）。
 * 魔数不符 ⇒ `STFS_ERR_NOT_SUPPORTED`（**这里没有我们的记录**；调用方按「无 marker」处理，
 *   与老卷/外来内容向后兼容）。两种结论必须分开：CORRUPT 是「有残骸」，NOT_SUPPORTED 是「空」。
 */
stfs_status_t d0_marker_parse(const uint8_t *sec, d0_marker_t *out);

/** 该扇区是否**全 0**（空槽）：区分「空」与「有我们的魔数但读不回来」。 */
uint32_t d0_marker_sector_blank(const uint8_t *sec);

/**
 * 重放成包 40 的格式化请求（S1..S4 的「算这个」）。
 * `boot_entry_count` 恒 0：半格式化期间不可能登记条目（条目只能由挂载后的写产生）。
 * `features/features_ignored` 恒 0：1a 不改动特性位。
 */
stfs_status_t d0_marker_to_meta_request(const d0_marker_t *m,
                                        stfs_meta_format_request_t *out);

/* ==========================================================================
 * 4. 「把这次格式化做完」这个动作的输入与计算
 * ========================================================================== */

/* 观测状态（每个区域三值：空 / 可信 / 有内容但不可信）。 */
#define D0_OBS_ABSENT   0u   /* 全 0（从未写过） */
#define D0_OBS_VALID    1u   /* 过得了该区域自己的判据（magic+CRC…） */
#define D0_OBS_BROKEN   2u   /* 非空、但读不回来（撕裂/写失败） */

/**
 * 盘上观测 —— 这个动作的**输入**。由调用方用**各自区域的唯一所有者**读出来：
 *   引导表 → `stfs_meta_boot_probe()`；总账 → `stfs_meta_ledger_read_copy()`；
 *   卷头 → 包 20 的 `stfs_volhead_verify()`（D0 的 `d0_vf_check_selfdesc()` 用它回读两份卷头）；
 *   日志头 → 包 50 的 `stfs_journal_head_read()`。
 * 本模块**不读盘**，也不替它们解释字节（只消费它们的结论）。
 */
typedef struct d0_resume_obs {
    uint32_t struct_size;
    uint32_t boot_primary;      /* D0_OBS_* */
    uint32_t boot_secondary;    /* D0_OBS_* */
    uint32_t ledger_primary;    /* D0_OBS_*（VALID = v1 + 与之一致的 EXT 都读到了） */
    uint32_t ledger_secondary;  /* D0_OBS_* */
    uint32_t journal_head;      /* D0_OBS_*；**仅 origin==TOOL 时参与**（API 目标态没有 S5） */
    uint32_t selfdesc;          /* D0_OBS_*（VALID = VBR + 超级块双 CRC 全对） */
    uint32_t vbr_present;       /* 1 = 首扇区已是卷头魔数（v3 STFSHEAD；旧 v2 时是 BPB OEM）——仅用于汇报 observed_k */
    uint32_t cluster_size_probed; /* 0 = 没有独立来源；否则来自已可信的结构 */
    uint32_t reserved0;
    uint64_t capacity_sectors;  /* 卷容量（设备/分区探询值，**独立于 marker**） */
    /* 主总账可信时由调用方填入：k=3 起「marker 与主总账互证」的另一半（输入一致性检查）。 */
    stfs_meta_ledger_view_t primary_view;
} STFS_ALIGN8 d0_resume_obs_t;

/* 动作结果三态（人类要求的输出分类；❌ 静默不存在）。 */
#define D0_ACT_DONE          0u  /* 有计划可执行 / 已是目标态见 why=ALREADY_COMPLETE */
#define D0_ACT_NOOP          1u  /* 已是目标态：没有任何字节要写（正常卷） */
#define D0_ACT_CANNOT        2u  /* 算不出来：`why` + `why_field` 指明缺哪个输入/哪项不符 */
#define D0_ACT_NOT_SUPPORTED 3u  /* 看出是旧档/不认识的形态：**选择**不处理（🟥，见 why 注释） */
/*
 * ★ 执行点的保护（2026-12-14 人类修正：动作式 ≠ 无保护）：
 *   本层（纯函数）只回答「算不算得出来」；**写之前/写失败时的保护在执行点**
 *   （工具 CLI / 驱动挂载路径）。执行点必须在真正写之前给出 D0_ACT_BLOCKED + 明确原因，
 *   且原因要能让调用方分辨「换个时机可以再来」（暂时性）与前三类（永久性）。
 *
 *   为什么不在本层做：这些原因依赖**执行点的现场**（句柄是否可写 / 卷是否有在途 IO /
 *   租约是否被别人持有），本层没有设备，也没有锁；硬塞进来就会变成「凭猜测拒绝」——
 *   正是人类否掉的那道闸门。
 */
#define D0_ACT_BLOCKED       4u  /* **现在不能写**（暂时性）：换时机/换权限可以再来 */

/** 🟦 暂时性：介质/句柄只读（写保护）⇒ 拒绝执行，原因「写保护」。 */
#define D0_ACT_WHY_WRITE_PROTECTED 20u
/** 🟦 暂时性：卷/介质被别的实例占用（无法取得可写句柄）⇒ 原因「卷在使用中」。 */
#define D0_ACT_WHY_VOLUME_IN_USE   21u
/** 🟦 暂时性：设备/通道不支持写入（无写回调）⇒ 原因「设备不支持写入」。 */
#define D0_ACT_WHY_NO_WRITE_CHANNEL 22u

/* 结论原因。标记 = 拒绝分类（🟦 客观 / 🟥 有意）。 */
#define D0_ACT_WHY_NONE               0u
/** 🟦 输入「意图记录」不存在：没有我们的 marker（空/垃圾/老卷）⇒ 没有可算的东西。 */
#define D0_ACT_WHY_NO_MARKER          1u
/** 🟦 输入「意图记录」形状不对：魔数在但 CRC/版本/字段域不符（k=0′ 残骸）⇒ 算不出来。 */
#define D0_ACT_WHY_MARKER_RESIDUE     2u
/** 🟦 两份 marker 都有效、序号相同但字节不同 ⇒ 输入自相矛盾，取哪份都是猜。 */
#define D0_ACT_WHY_MARKER_AMBIGUOUS   3u
/** 🟦 输入「容量」与 marker 记的 total_sectors 不符 ⇒ 算不出与介质相符的摆位。 */
#define D0_ACT_WHY_GEOMETRY           4u
/** 🟦 输入「主总账」与 marker 的意图字段矛盾（`why_field` 指明哪项）⇒ 算不出唯一答案。 */
#define D0_ACT_WHY_LEDGER_CONTRADICT  5u
/** 🟦 观测不是任何 k 的前缀（如副总账在、主总账不在）⇒ 掉电产不出这形状。 */
#define D0_ACT_WHY_NOT_A_PREFIX       6u
/** 🟥 旧 format minor：**选择**不在补全里顺手升级（STFS-RULINGS：升级是另一个动作）。
 *     差什么：一次显式升级动作（读旧 EXT → 写新 minor → 重算 CRC）—— 独立议题，1a 不做。 */
#define D0_ACT_WHY_OLD_FORMAT_MINOR   7u
/** 🟦 输入「根日志区」有内容但既非空也非本工具刚写的头 ⇒ 无法证明「未初始化」⇒ 不覆盖。 */
#define D0_ACT_WHY_JOURNAL_UNKNOWN    8u
/** 🟦 marker 说已完成（CLEAR）但完成证明（自述）不在：输入自相矛盾。 */
#define D0_ACT_WHY_PROOF_MISSING      9u
/** 🟦 已是目标态（自述完整 + marker 已清）：零写入。 */
#define D0_ACT_WHY_ALREADY_COMPLETE  10u
/** 🟦 已是目标态（自述完整 + marker BEGIN）：只剩清 marker（S8）。 */
#define D0_ACT_WHY_CLEAR_ONLY        11u

/* `why_field`：矛盾/不符落在哪个输入字段（机器可判；工具据此打印人话）。 */
#define D0_ACT_FIELD_NONE          0u
#define D0_ACT_FIELD_CLUSTER_SIZE  1u
#define D0_ACT_FIELD_TOTAL_SECTORS 2u
#define D0_ACT_FIELD_ROOT_LOG      3u
#define D0_ACT_FIELD_CHECKPOINT    4u
#define D0_ACT_FIELD_CROSSFILE     5u
#define D0_ACT_FIELD_JOURNAL_BYTES 6u
#define D0_ACT_FIELD_VOL_ATTRS     7u
#define D0_ACT_FIELD_UUID          8u
#define D0_ACT_FIELD_FS_TYPE_GUID  9u
#define D0_ACT_FIELD_LABEL        10u
#define D0_ACT_FIELD_FORMAT_MINOR 11u

/**
 * 计划：「把这次格式化做完」要写哪几步（全部由 marker 唯一决定 → 幂等）。
 * `need_*` 只表示**还差哪一步**；调用方按顺序执行，每一步写完再读回校验。
 */
typedef struct d0_resume_plan {
    uint32_t struct_size;
    uint32_t action;        /* D0_ACT_* */
    uint32_t why;           /* D0_ACT_WHY_* */
    uint32_t why_field;     /* D0_ACT_FIELD_*（why 指向具体字段时有意义） */
    uint32_t observed_k;    /* 观测到的前缀（0..8；只用于汇报，不参与写入决策） */
    uint32_t need_ledger;   /* S1..S4（调用点：D0 `d0_format_volume` → 包 40） */
    uint32_t need_journal;  /* S5（仅 TOOL 路径；调用点：包 50 头记录首建） */
    uint32_t need_selfdesc; /* S6/S7（调用点：两份 v3 卷头的构造与落盘 stfs_volhead_build；v2 构造器 task-228 已删） */
    uint32_t clear_marker;  /* S8 */
    uint32_t origin;
    uint32_t reserved0;
    uint64_t total_sectors;
    uint64_t expect_value;  /* why 指向数值不符时：marker/期望值 */
    uint64_t got_value;     /* why 指向数值不符时：盘上实测值 */
    d0_marker_t marker;     /* 选中的意图（BEGIN） */
    stfs_meta_format_request_t meta_req;   /* 直接交给包 40 的格式化入口（S1..S4） */
} STFS_ALIGN8 d0_resume_plan_t;

/**
 * 「读完 → 算完」：**零写**。输入：两份 marker 扇区（可为全 0）+ 盘上观测。
 *
 * 顺序即依赖（不是闸门）：
 *   ① 选意图（主/备取 seq 较大；都有效且同 seq 不同字节 ⇒ CANNOT）；
 *   ② 容量互证（`obs->capacity_sectors` vs marker.total_sectors ⇒ 不符 CANNOT）；
 *   ③ 若主总账可信：与 marker 的意图字段逐项互证（矛盾 ⇒ CANNOT，`why_field` 指哪项；
 *      旧 minor ⇒ NOT_SUPPORTED）；
 *   ④ 若观测不是任何 k 的前缀（副总账在而主总账不可信）⇒ CANNOT；
 *   ⑤ 若 TOOL 路径且日志区有未知内容 ⇒ CANNOT（不许覆盖无法证明为空的区域）；
 *   ⑥ 定目标态（TOOL 含 S5 / API 不含 S5）⇒ 填 `need_*`。
 */
/* 选中两份记录之一（都有效取 seq 较大；同 seq 不同内容 ⇒ AMBIGUOUS）。
 * 单独暴露给执行点：它要先知道 marker 才能算出「根日志区在哪」去观测（顺序依赖）。 */
stfs_status_t d0_marker_select(const uint8_t *sec_primary, const uint8_t *sec_backup,
                               d0_marker_t *out, uint32_t *out_why);

stfs_status_t d0_resume_plan(const uint8_t *sec_primary, const uint8_t *sec_backup,
                             const d0_resume_obs_t *obs, d0_resume_plan_t *plan);

#ifdef __cplusplus
}
#endif

#endif /* STFS_D0_FORMAT_MARKER_H */