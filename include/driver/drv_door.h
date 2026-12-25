#ifndef GTMT_DRV_DOOR_H
#define GTMT_DRV_DOOR_H

/* 初始化箱门光电开关 GPIO，返回 0 表示成功。 */
int drv_door_init(void);

/* 读取箱门状态：0 关闭、1 打开，返回 0 表示成功。 */
int drv_door_read(int *is_open);

#endif /* GTMT_DRV_DOOR_H */
