#ifndef GTMT_DRV_GPS_H
#define GTMT_DRV_GPS_H

/* =====================================================================
 * 驱动：GPS 定位（EC20 模块）
 * 数据口 /dev/ttyUSB1 读 NMEA GGA 语句，AT 口 /dev/ttyUSB2 发 AT+QGPS=1
 * 开启定位功能。驱动内部缓存最近一次有效定位，超过有效期即视为无效。
 * ===================================================================== */

/* 一次有效定位的结果。 */
typedef struct {
    double lat;                 /* 纬度，度，正北负南 */
    double lon;                 /* 经度，度，正东负西 */
    int    alt_m;               /* 海拔，米 */
    double speed_kph;           /* 速度，km/h（GGA 不含速度，固定为 0） */
    int    direction;           /* 方向角，0~359 度（GGA 不含方向，固定为 0） */
    int    sats;                /* 参与定位的卫星数 */
} GpsFix;

/* 初始化 GPS 驱动：配置两个串口为 115200 原始模式并发送开启定位指令。
 * 参数：无。
 * 返回值：0 至少数据口可用；-1 数据口打开失败。 */
int drv_gps_init(void);

/* 读取一次定位。
 * 参数：fix —— 输出定位结果，不能为 NULL。
 * 返回值：0 有有效定位；-1 本次无有效定位（数据口不可用或定位已超时）。
 * 说明：每次调用都会把串口缓冲区中的 NMEA 语句读完并更新缓存，
 *       结果取自缓存，因此不受单次语句边界影响。 */
int drv_gps_read(GpsFix *fix);

/* 关闭串口并复位内部缓存。 */
void drv_gps_deinit(void);

#endif /* GTMT_DRV_GPS_H */
