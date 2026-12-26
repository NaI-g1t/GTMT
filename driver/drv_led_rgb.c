#include "driver/drv_led_rgb.h"

#include "board_conf.h"

int drv_led_rgb_init(void)
{
    /* TODO: 初始化红、绿、蓝三路指示灯 GPIO。 */
    return 0;
}

void drv_led_rgb_set(uint8_t red, uint8_t green, uint8_t blue)
{
    (void)red;
    (void)green;
    (void)blue;

    /* TODO: 设置三路 GPIO 输出。 */
}

void drv_led_rgb_off(void)
{
    /* TODO: 关闭三色指示灯。 */
}
