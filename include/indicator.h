#ifndef GTMT_INDICATOR_H
#define GTMT_INDICATOR_H

#include "common.h"

/* 指示灯显示模式。 */
typedef enum {
    INDICATOR_MODE_STARTUP = 0,     /* 启动 */
    INDICATOR_MODE_NORMAL,          /* 正常 */
    INDICATOR_MODE_ALARM_DOOR,      /* 开门超时报警 */
    INDICATOR_MODE_ALARM_TEMP       /* 温度越界报警 */
} IndicatorMode;

/* 初始化三色指示灯业务。 */
int indicator_init(void);

/* 设置指示灯模式，返回 0 表示成功。 */
int indicator_set_mode(IndicatorMode mode);

/* 获取当前指示灯模式。 */
IndicatorMode indicator_get_mode(void);

/* 根据当前模式刷新三色指示灯硬件输出。 */
void indicator_refresh(void);

/* 关闭三色指示灯并释放业务资源。 */
void indicator_deinit(void);

#endif /* GTMT_INDICATOR_H */
