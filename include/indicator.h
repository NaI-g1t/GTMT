#ifndef GTMT_INDICATOR_H
#define GTMT_INDICATOR_H

#include "common.h"

/* =====================================================================
 * 业务层：三色运行状态指示灯（严格按课程文档节拍）
 *   启动      ：绿 200ms / 灭 300ms
 *   正常      ：绿 200ms / 灭 1000ms
 *   报警      ：红100/灭50/红100/灭50/绿100/灭50/绿100/灭50/蓝100/灭50/蓝100/灭350
 *   无网/无GPS：红300/灭200/绿300/灭200/蓝300/灭200
 *   优先级    ：启动 > 报警 > 无网络或 GPS 无效 > 正常
 * ===================================================================== */

/* 指示灯显示模式。 */
typedef enum {
    INDICATOR_MODE_STARTUP = 0,     /* 启动：上电后 1.5s 内或首轮采集未完成 */
    INDICATOR_MODE_NORMAL,          /* 正常：联网且 GPS 有效 */
    INDICATOR_MODE_ALARM,           /* 报警：温度越界 / 0x8811 / 0x8818 */
    INDICATOR_MODE_ALARM_NET        /* 无网络或 GPS 无效：三色慢闪 */
} IndicatorMode;

/* 初始化指示灯业务：初始化三色灯驱动，进入启动模式并把节拍指针归零。
 * 参数：无。
 * 返回值：0 成功（三色灯不可用时降级运行，仅打印告警）。
 * 注意：模式初值为启动模式，首拍在 indicator_thread 的第一轮输出。 */
int indicator_init(void);

/* 设置指示灯模式。
 * 参数：mode —— 目标模式。
 * 返回值：0 成功，-1 参数非法。
 * 说明：模式变化时自动重置节拍游标，保证换模式的第一个节拍完整输出。 */
int indicator_set_mode(IndicatorMode mode);

/* 查询当前模式。返回值：IndicatorMode。 */
IndicatorMode indicator_get_mode(void);

/* 推进一个节拍并输出一次颜色。
 * 参数：无。返回值：无。
 * 说明：由 indicator_thread 每 INDICATOR_TICK_MS 调用一次；节拍时长到期才切换。 */
void indicator_refresh(void);

/* 业务线程入口：按优先级选择模式并周期推进节拍。
 * 参数：arg —— 未使用。返回值：NULL。 */
void *indicator_thread(void *arg);

/* 熄灭三色灯并释放驱动资源。 */
void indicator_deinit(void);

#endif /* GTMT_INDICATOR_H */
