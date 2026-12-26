#ifndef GTMT_SENSOR_H
#define GTMT_SENSOR_H

#include "common.h"

/* 温度与箱门状态采样周期（毫秒）。 */
#define SENSOR_SAMPLE_PERIOD_MS 500U

/* 初始化温度传感器与箱门检测硬件，返回 0 表示成功。 */
int sensor_init(void);

/* 采样一次温度与箱门状态，并更新 g_sys_status，返回 0 表示成功。 */
int sensor_update(void);

/* 业务线程入口：周期采样温度与箱门状态。 */
void *sensor_thread(void *arg);

/* 释放温度传感器与箱门检测硬件资源。 */
void sensor_deinit(void);

#endif /* GTMT_SENSOR_H */
