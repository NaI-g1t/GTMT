#ifndef GTMT_COMMON_H
#define GTMT_COMMON_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* 温度阈值与风扇启停阈值（示例值，按实际需求调整）。 */
#define TEMP_ALARM_LOW_C        2.0f
#define TEMP_ALARM_HIGH_C       8.0f
#define FAN_START_TEMP_C        6.0f
#define FAN_STOP_TEMP_C         4.0f

/* 箱门打开持续超过该时间后触发开门超时报警（示例值）。 */
#define DOOR_ALARM_TIMEOUT_MS   10000U

/* SysStatus.alarm_flag 的报警源位定义。 */
#define ALARM_FLAG_NONE         0
#define ALARM_FLAG_DOOR         (1 << 0)
#define ALARM_FLAG_TEMP_HIGH    (1 << 1)
#define ALARM_FLAG_TEMP_LOW     (1 << 2)
#define ALARM_FLAG_NET          (1 << 3)

/* 各业务线程共享的运行状态。 */
typedef struct {
    float temp;             /* 当前温度，单位：摄氏度 */
    int box_door_stat;      /* 箱门状态：0 关闭，1 打开 */
    int alarm_flag;         /* 报警源位掩码：ALARM_FLAG_* */
    int net_err_flag;       /* 网络/GPS 异常标记：0 正常，1 异常 */
} SysStatus;

extern SysStatus g_sys_status;
extern pthread_mutex_t g_status_mutex;

/* 访问 g_sys_status 前需要使用以下互斥锁。 */
#define GTMT_STATUS_LOCK()      pthread_mutex_lock(&g_status_mutex)
#define GTMT_STATUS_UNLOCK()    pthread_mutex_unlock(&g_status_mutex)

#endif /* GTMT_COMMON_H */
