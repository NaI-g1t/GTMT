#ifndef GTMT_DRV_KEY_H
#define GTMT_DRV_KEY_H

/* 无按键按下。 */
#define DRV_KEY_NONE            0

/* 初始化按键 GPIO，返回 0 表示成功。 */
int drv_key_init(void);

/* 扫描一次按键，返回按键编号；无按键时返回 DRV_KEY_NONE。 */
int drv_key_scan(void);

#endif /* GTMT_DRV_KEY_H */
