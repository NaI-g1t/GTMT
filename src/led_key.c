#include "led_key.h"

#include "driver/drv_key.h"
#include "driver/drv_led_num.h"

int led_key_init(void)
{
    /* TODO: 初始化按键扫描、数码管显示与计时状态。 */
    return 0;
}

void led_key_deinit(void)
{
    /* TODO: 释放按键与数码管业务资源。 */
}

void led_key_handle_key(uint8_t key)
{
    (void)key;

    /* TODO: 处理按键事件并刷新设置状态。 */
}

void led_key_tick(void)
{
    /* TODO: 处理 3 秒轮显与 10 秒无操作超时。 */
}

void *led_key_thread(void *arg)
{
    (void)arg;

    /* TODO: 扫描按键并周期调用 led_key_tick()。 */
    return NULL;
}
