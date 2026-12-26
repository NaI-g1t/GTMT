#include "driver/drv_key.h"

#include "board_conf.h"

int drv_key_init(void)
{
    /* TODO: 初始化按键 GPIO。 */
    return 0;
}

int drv_key_scan(void)
{
    /* TODO: 扫描 GPIO 并返回按键编号。 */
    return DRV_KEY_NONE;
}
