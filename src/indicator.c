#include "indicator.h"

#include "driver/drv_led_rgb.h"

int indicator_init(void)
{
    /* TODO: 初始化指示灯状态并点亮启动模式。 */
    return 0;
}

void indicator_deinit(void)
{
    /* TODO: 关闭三色指示灯并释放业务资源。 */
}

int indicator_set_mode(IndicatorMode mode)
{
    (void)mode;

    /* TODO: 保存模式并调用 indicator_refresh()。 */
    return 0;
}

IndicatorMode indicator_get_mode(void)
{
    /* TODO: 返回当前指示灯模式。 */
    return INDICATOR_MODE_STARTUP;
}

void indicator_refresh(void)
{
    /* TODO: 根据当前模式设置三色指示灯输出。 */
}
