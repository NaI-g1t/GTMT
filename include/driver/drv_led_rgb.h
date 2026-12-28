#ifndef GTMT_DRV_LED_RGB_H
#define GTMT_DRV_LED_RGB_H

#include <stdint.h>

/* =====================================================================
 * 驱动：三色状态灯（/dev/led，ioctl 'L'，arg 指向颜色字符）
 * 颜色映射在驱动内部完成：物理红='r'、物理绿='b'、物理蓝='g'
 * （fs6818_led 驱动中 GREEN/BLUE 引脚注释与实物相反）。
 * ===================================================================== */

/* 初始化三色灯驱动：打开设备并全部熄灭。
 * 参数：无。
 * 返回值：0 成功；-1 打开设备失败。 */
int drv_led_rgb_init(void);

/* 设置三色灯输出。
 * 参数：red/green/blue —— 各通道，0 熄灭，非 0 点亮（内部按布尔处理）。
 * 返回值：无。说明：内部按通道去重，只对发生变化的通道下发 ioctl。 */
void drv_led_rgb_set(uint8_t red, uint8_t green, uint8_t blue);

/* 熄灭全部通道。 */
void drv_led_rgb_off(void);

/* 熄灭并释放设备。 */
void drv_led_rgb_deinit(void);

#endif /* GTMT_DRV_LED_RGB_H */
