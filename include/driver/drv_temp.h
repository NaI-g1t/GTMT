#ifndef GTMT_DRV_TEMP_H
#define GTMT_DRV_TEMP_H

/* 初始化温度传感器硬件，返回 0 表示成功。 */
int drv_temp_init(void);

/* 读取一次温度并写入 *temperature，返回 0 表示成功。 */
int drv_temp_read(float *temperature);

#endif /* GTMT_DRV_TEMP_H */
