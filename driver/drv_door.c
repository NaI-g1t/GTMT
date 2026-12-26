#include "driver/drv_door.h"

#include "board_conf.h"

int drv_door_init(void)
{
    /* TODO: 初始化箱门光电开关 GPIO。 */
    return 0;
}

int drv_door_read(int *is_open)
{
    (void)is_open;

    /* TODO: 读取光电开关并写入箱门状态。 */
    return 0;
}
