#ifndef GTMT_DRV_LED_NUM_H
#define GTMT_DRV_LED_NUM_H

#include <stdint.h>

/* 初始化数码管 GPIO，返回 0 表示成功。 */
int drv_led_num_init(void);

/* 设置当前段码。 */
void drv_led_num_set_segment(uint8_t segment);

/* 选择当前点亮的数码管位。 */
void drv_led_num_select_digit(uint8_t digit);

/* 关闭数码管显示。 */
void drv_led_num_clear(void);

#endif /* GTMT_DRV_LED_NUM_H */
