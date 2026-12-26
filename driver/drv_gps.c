#include "driver/drv_gps.h"

#include "board_conf.h"

int drv_gps_init(void)
{
    /* TODO: 打开 GPS 串口并发送 BOARD_GPS_AT_CMD。 */
    return 0;
}

int drv_gps_read(double *latitude, double *longitude, float *speed_kph)
{
    (void)latitude;
    (void)longitude;
    (void)speed_kph;

    /* TODO: 解析 NMEA 并写入经纬度与速度。 */
    return 0;
}
