#ifndef GTMT_ALARM_H
#define GTMT_ALARM_H

#include "common.h"

/* =====================================================================
 * 业务层：蜂鸣报警
 * 报警源（与原实现一致）：
 *   1) 温度越界（temp_alarm）；
 *   2) 平台下发开门报警 0x8811（remote_door_alarm，箱门关闭后自动解除）；
 *   3) 平台下发作作业状态 0x8818 非 0（疲劳驾驶/野外超时）。
 * 只要任一条件成立即鸣响，全部解除后停止。
 * ===================================================================== */

/* 当前生效的报警类型（用于指示灯与命令行展示）。 */
typedef enum {
    ALARM_NONE = 0,                 /* 无报警 */
    ALARM_DOOR_TIMEOUT,             /* 平台开门报警（0x8811） */
    ALARM_TEMP_OUT_OF_RANGE         /* 温度越界 */
} AlarmType;

/* 初始化报警业务：初始化蜂鸣器驱动并关闭输出。
 * 参数：无。
 * 返回值：0 成功（蜂鸣器不可用时降级运行，仅打印告警）。 */
int alarm_init(void);

/* 查询当前报警类型。
 * 参数：无。
 * 返回值：AlarmType —— 优先级为 温度越界 > 开门报警 > 无。 */
AlarmType alarm_get_type(void);

/* 依据共享状态更新蜂鸣器输出。
 * 参数：无。返回值：无。
 * 核心逻辑：任一路报警成立即鸣响；箱门关闭时自动解除平台开门报警；
 *           状态翻转时写事件日志。 */
void alarm_update(void);

/* 清除报警：关闭蜂鸣器并清除平台开门报警标志（作业状态由平台解除）。 */
void alarm_clear(void);

/* 业务线程入口：按 ALARM_PERIOD_MS 周期调用 alarm_update()。
 * 参数：arg —— 未使用。返回值：NULL。 */
void *alarm_thread(void *arg);

/* 关闭蜂鸣器并释放蜂鸣器驱动资源。 */
void alarm_deinit(void);

#endif /* GTMT_ALARM_H */
