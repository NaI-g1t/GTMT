#ifndef GTMT_FAN_CTRL_H
#define GTMT_FAN_CTRL_H

#include "common.h"

/* 风扇温控检测周期（毫秒）。 */
#define FAN_CTRL_PERIOD_MS      500U

/* 初始化风扇温控业务。 */
int fan_ctrl_init(void);

/* 根据当前温度更新风扇启停状态。 */
void fan_ctrl_update(void);

/* 业务线程入口：周期执行风扇温控。 */
void *fan_ctrl_thread(void *arg);

/* 关闭风扇并释放温控业务资源。 */
void fan_ctrl_deinit(void);

#endif /* GTMT_FAN_CTRL_H */
