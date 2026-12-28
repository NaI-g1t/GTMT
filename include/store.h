#ifndef GTMT_STORE_H
#define GTMT_STORE_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "common.h"

/* =====================================================================
 * 本地持久化：样品、运输批次、运输记录、事件日志、离线帧队列、运行期设置、
 * 导出与运行态快照（status.json）。
 * 全部文件位于数据目录下，均为带 UTF-8 BOM 的 CSV（除 status.json 与
 * settings.txt），写入采用 "先写 .tmp 再原子改名" 策略防止断电损坏。
 * 模块内部持有一把互斥锁 g_store_lock，调用者不需要额外加锁。
 * ===================================================================== */

#define SAMPLE_ID_LEN   24          /* 样品编号最大长度（含结尾 0） */
#define SAMPLE_TYPE_LEN 24          /* 样品类型最大长度 */
#define BATCH_ID_LEN    32          /* 批次号最大长度 */
#define NAME_LEN        24          /* 人名/车牌最大长度 */

/* 未显式指定数据目录时使用的默认目录名。 */
#define DEFAULT_STORE_DIR "data"

/* 样品记录。 */
typedef struct {
    char id[SAMPLE_ID_LEN];         /* 样品编号 */
    char type[SAMPLE_TYPE_LEN];     /* 类型：岩芯 / 冻土 / 油气藏流体 */
    char site[64];                  /* 采样地点 */
    char collected_at[20];          /* 采样时间 "YYYY-MM-DD HH:MM:SS" */
    char batch[BATCH_ID_LEN];       /* 所属运输批次，"-" 表示未分配 */
    int  temp_min;                  /* 要求温区下限，1/100℃ */
    int  temp_max;                  /* 要求温区上限，1/100℃ */
    char status[12];                /* REGISTERED / IN_TRANSIT / DELIVERED */
    char oper[NAME_LEN];            /* 登记人 */
    char remark[96];                /* 备注 */
} Sample;

/* 运输批次记录。 */
typedef struct {
    char id[BATCH_ID_LEN];          /* 批次号 */
    char route[96];                 /* 运输路线/目的地 */
    char vehicle[NAME_LEN];         /* 运输车辆 */
    char oper[NAME_LEN];            /* 押运员 */
    int  temp_min;                  /* 计划温区下限，1/100℃ */
    int  temp_max;                  /* 计划温区上限，1/100℃ */
    char start_time[20];            /* 开始时间 */
    char end_time[20];              /* 结束时间，未结束为空串 */
    char status[10];                /* ACTIVE / CLOSED */
    int  sample_count;              /* 该批次样品数（统计列） */
} Batch;

/* 初始化存储模块并创建数据目录下的固定文件。
 * 参数：dir —— 数据目录，NULL 或空串时退回 DEFAULT_STORE_DIR。
 * 返回值：0 成功，-1 失败。
 * 说明：重复调用会重新指定数据目录并重新建表。 */
int  store_init(const char *dir);

/* 释放存储模块资源（基址复位）。
 * 参数：无。返回值：无。 */
void store_deinit(void);

/* 在数据目录内拼出完整路径（只做字符串拼接，不访问文件系统）。
 * 参数：name —— 相对文件名；out/sz —— 输出缓冲。
 * 返回值：无。 */
void store_path_of(const char *name, char *out, size_t sz);

/* 读取运行期设置（settings.txt）。
 * 参数：upper/lower —— 输出温度阈值（可传 NULL）；phone/phone_sz —— 输出电话号码（可传 NULL）。
 * 返回值：1 读到有效设置，0 文件不存在或内容无效。 */
int  store_settings_load(int *upper, int *lower, char *phone, size_t phone_sz);

/* 保存运行期设置（settings.txt，原子写入）。
 * 参数：upper/lower —— 温度阈值，1/100℃；phone —— 电话号码字符串，可为 NULL。
 * 返回值：1 成功，0 失败。 */
int  store_settings_save(int upper, int lower, const char *phone);

/* 写出运行态快照 status.json（供上位机管理台轮询）。
 * 参数：s —— 当前状态快照指针。
 * 返回值：无。说明：写失败只记录日志，不影响主流程。 */
void store_write_status(const SysStatus *s);

/* 追加一条运输记录。
 * 参数：s —— 当次采样快照；now —— 记录时间；offline —— 1 表示离线期间产生。
 * 返回值：1 成功，0 失败。 */
int  store_record_append(const SysStatus *s, time_t now, int offline);

/* 追加一条事件日志（printf 风格可变参数）。
 * 参数：level —— INFO/WARN/ALARM；source —— 事件源；event —— 事件码；fmt —— 描述格式串。
 * 返回值：1 成功，0 失败。 */
int  store_event(const char *level, const char *source, const char *event,
                 const char *fmt, ...);

/* 追加一条事件日志但不调用 fsync。
 * 参数：level/source/event/fmt —— 与 store_event() 相同。
 * 返回值：1 成功，0 失败。
 * 说明：仅用于退出阶段写 APP_EXIT，避免共享挂载上 fsync 长时间阻塞导致程序无法返回。 */
int  store_event_nosync(const char *level, const char *source, const char *event,
                        const char *fmt, ...);

/* 离线帧队列（十六进制文本行，先进先出）。
 * store_offline_push ：1 入队成功，0 队列已满或写失败。
 * store_offline_pop  ：1 弹出一帧（frame/n 为输出，n 传入缓冲长度），0 队列空。
 * store_offline_count：当前缓存帧数。 */
int  store_offline_push(const uint8_t *frame, size_t n);
int  store_offline_pop(uint8_t *frame, size_t *n);
int  store_offline_count(void);

/* 样品增删查。
 * store_sample_add   ：1 成功；0 失败并在 err 写入原因（编号重复、字段为空等）。
 * store_sample_get   ：1 找到并写入 out，0 不存在。
 * store_sample_list  ：返回条数；batch_filter 非 NULL 时只列该批次。
 * store_sample_remove：1 成功；0 失败（不存在或状态不是 REGISTERED）。 */
int  store_sample_add(const Sample *s, char *err, size_t errsz);
int  store_sample_get(const char *id, Sample *out);
int  store_sample_list(Sample *out, int max, const char *batch_filter);
int  store_sample_remove(const char *id, char *err, size_t errsz);

/* 批次管理。
 * store_batch_start        ：1 成功；0 失败并写 err（批次号重复、已有进行中批次等）。
 * store_batch_end          ：1 成功并把该批次样品置为 DELIVERED；0 失败。
 * store_batch_get/list     ：1/条数。
 * store_batch_active       ：1 存在进行中批次并写入 out，0 无。
 * store_batch_refresh_counts：重算各批次样品数，返回更新的批次数。 */
int  store_batch_start(const Batch *b, char *err, size_t errsz);
int  store_batch_end(const char *id, Batch *ended, char *err, size_t errsz);
int  store_batch_get(const char *id, Batch *out);
int  store_batch_list(Batch *out, int max);
int  store_batch_active(Batch *out);
int  store_batch_refresh_counts(void);

/* 导出 CSV。
 * 参数：kind —— "records"/"events"/"samples"/"batches"；
 *       out_path —— 输出文件；from/to —— 时间过滤（空串表示不限）；
 *       batch —— 记录类型按批次过滤（其他类型忽略）；err/errsz —— 失败原因。
 * 返回值：导出的数据行数；-1 失败。 */
int  store_export(const char *kind, const char *out_path, const char *from, const char *to,
                  const char *batch, char *err, size_t errsz);

/* 查询回调：每命中一行调用一次，返回非 0 可中止遍历。 */
typedef int (*store_row_cb)(const char *line, void *ud);

/* 查询 CSV 行（不做格式化，交给调用者解析）。
 * 参数：kind —— "records"/"events"/"samples"/"batches"；from/to —— 时间过滤；
 *       batch —— 批次过滤（仅 records 使用）；cb/ud —— 回调与用户数据。
 * 返回值：命中行数；-1 读取失败。
 * 说明：按时间正序回调，调用者需要"最近 N 条"时自行取尾部。 */
int  store_query(const char *kind, const char *from, const char *to,
                 const char *batch, store_row_cb cb, void *ud);

#endif /* GTMT_STORE_H */
