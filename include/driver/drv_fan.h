#ifndef GTMT_DRV_FAN_H
#define GTMT_DRV_FAN_H

/* 初始化风扇 GPIO，返回 0 表示成功。 */
int drv_fan_init(void);

/* 设置风扇开关：0 关闭，非 0 开启。 */
void drv_fan_set(int on);

#endif /* GTMT_DRV_FAN_H */
