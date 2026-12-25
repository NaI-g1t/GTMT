#ifndef GTMT_DRV_LED_RGB_H
#define GTMT_DRV_LED_RGB_H

#include <stdint.h>

/* 初始化三色指示灯 GPIO，返回 0 表示成功。 */
int drv_led_rgb_init(void);

/* 设置红、绿、蓝三路输出：0 熄灭，非 0 点亮。 */
void drv_led_rgb_set(uint8_t red, uint8_t green, uint8_t blue);

/* 关闭三色指示灯。 */
void drv_led_rgb_off(void);

#endif /* GTMT_DRV_LED_RGB_H */
