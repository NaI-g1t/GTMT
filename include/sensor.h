#ifndef GTMT_SENSOR_H
#define GTMT_SENSOR_H

#include "common.h"

/* =====================================================================
 * 业务层：样品箱温度 / 箱门 / GPS 采集，派生状态判定，本地记录与快照
 * 采集周期 SENSOR_SAMPLE_PERIOD_MS（200ms）。
 * ===================================================================== */

/* 初始化采集业务：初始化温度、箱门、GPS 驱动，并复位里程与派生状态。
 * 参数：无。
 * 返回值：0 成功（允许单路甚至三路硬件缺失，降级继续运行并打印告警）；
 *         -1 内部初始化失败（当前实现不会返回 -1，保留给未来扩展）。
 * 注意：采集依赖三路硬件，但任一路失败都不阻断启动，失败的路由驱动返回
 *       错误码，业务侧按"本次无有效数据"处理。 */
int sensor_init(void);

/* 执行一次采集与判定。
 * 参数：无。
 * 返回值：0 表示至少完成一路采集，-1 表示全部失败。
 * 核心逻辑：
 *   1) 读温度/箱门/GPS，写入 g_sys_status；
 *   2) GPS 有效时累计里程（过滤 >=5km 的跳点，每 100m 记 0.1km）；
 *   3) 依据阈值计算 temp_high/temp_low/temp_alarm、fan_on、buzzer_on、
 *      alarm_bits/status_bits 与 force_report；
 *   4) 边沿事件写事件日志（温度越界/恢复、门开/关、平台报警、作业状态、风扇、蜂鸣器）；
 *   5) 按 record_interval 追加运输记录，按 1s 周期刷新 status.json。
 * 注意：本函数只写共享状态，不直接操作执行器（风扇/蜂鸣器由各自模块输出）。 */
int sensor_update(void);

/* 释放采集业务资源：关闭温度/箱门/GPS 驱动。 */
void sensor_deinit(void);

/* 业务线程入口：按 SENSOR_SAMPLE_PERIOD_MS 周期调用 sensor_update()。
 * 参数：arg —— 未使用（pthread 传参占位）。
 * 返回值：NULL。 */
void *sensor_thread(void *arg);

#endif /* GTMT_SENSOR_H */
