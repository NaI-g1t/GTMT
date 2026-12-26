#include "alarm.h"

#include "driver/drv_buzzer.h"
#include "indicator.h"

int alarm_init(void)
{
    /* TODO: 初始化报警类型、开门计时与蜂鸣器状态。 */
    return 0;
}

void alarm_deinit(void)
{
    /* TODO: 关闭蜂鸣器并释放报警业务资源。 */
}

AlarmType alarm_get_type(void)
{
    /* TODO: 返回当前生效的报警类型。 */
    return ALARM_NONE;
}

void alarm_update(void)
{
    /* TODO: 检查开门超时与温度越界，控制蜂鸣器和指示灯。 */
}

void alarm_clear(void)
{
    /* TODO: 清除报警状态并关闭蜂鸣器。 */
}

void *alarm_thread(void *arg)
{
    (void)arg;

    /* TODO: 周期调用 alarm_update()。 */
    return NULL;
}
