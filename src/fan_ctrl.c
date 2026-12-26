#include "fan_ctrl.h"

#include "driver/drv_fan.h"

int fan_ctrl_init(void)
{
    /* TODO: 初始化风扇温控状态。 */
    return 0;
}

void fan_ctrl_deinit(void)
{
    /* TODO: 关闭风扇并释放温控业务资源。 */
}

void fan_ctrl_update(void)
{
    /* TODO: 根据当前温度和回差阈值控制风扇启停。 */
}

void *fan_ctrl_thread(void *arg)
{
    (void)arg;

    /* TODO: 周期调用 fan_ctrl_update()。 */
    return NULL;
}
