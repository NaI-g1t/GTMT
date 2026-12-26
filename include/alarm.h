#ifndef GTMT_ALARM_H
#define GTMT_ALARM_H

#include "common.h"

/* 当前生效的报警类型。 */
typedef enum {
    ALARM_NONE = 0,
    ALARM_DOOR_TIMEOUT,         /* 箱门打开超时 */
    ALARM_TEMP_OUT_OF_RANGE     /* 温度超出上下限 */
} AlarmType;

/* 初始化蜂鸣报警业务。 */
int alarm_init(void);

/* 获取当前生效的报警类型。 */
AlarmType alarm_get_type(void);

/* 检查开门超时与温度越界条件，更新报警状态和蜂鸣器输出。 */
void alarm_update(void);

/* 清除当前报警状态。 */
void alarm_clear(void);

/* 业务线程入口：周期执行报警检测。 */
void *alarm_thread(void *arg);

/* 关闭蜂鸣器并释放报警业务资源。 */
void alarm_deinit(void);

#endif /* GTMT_ALARM_H */
