#include "driver/drv_led_num.h"

#include "board_conf.h"

int drv_led_num_init(void)
{
    /* TODO: 初始化数码管段选与位选 GPIO。 */
    return 0;
}

void drv_led_num_set_segment(uint8_t segment)
{
    (void)segment;

    /* TODO: 输出段码。 */
}

void drv_led_num_select_digit(uint8_t digit)
{
    (void)digit;

    /* TODO: 输出位选信号。 */
}

void drv_led_num_clear(void)
{
    /* TODO: 关闭全部段选输出。 */
}
