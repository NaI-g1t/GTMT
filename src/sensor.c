#include "sensor.h"

#include "drv_door.h"
#include "drv_temp.h"

int sensor_init(void)
{
    /* TODO: 初始化温度传感器与箱门检测硬件。 */
    return 0;
}

int sensor_update(void)
{
    /* TODO: 读取温度与箱门状态并更新 g_sys_status。 */
    return 0;
}

void *sensor_thread(void *arg)
{
    (void)arg;

    /* TODO: 周期调用 sensor_update()。 */
    return NULL;
}
