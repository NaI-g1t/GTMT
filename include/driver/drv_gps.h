#ifndef GTMT_DRV_GPS_H
#define GTMT_DRV_GPS_H

/* 初始化 GPS 模块，返回 0 表示成功。 */
int drv_gps_init(void);

/* 读取一次定位，成功写入经纬度与速度并返回 0，无有效定位返回非 0。 */
int drv_gps_read(double *latitude, double *longitude, float *speed_kph);

#endif /* GTMT_DRV_GPS_H */
