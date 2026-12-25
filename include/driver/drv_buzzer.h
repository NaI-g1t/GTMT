#ifndef GTMT_DRV_BUZZER_H
#define GTMT_DRV_BUZZER_H

/* 初始化蜂鸣器 GPIO/PWM，返回 0 表示成功。 */
int drv_buzzer_init(void);

/* 设置蜂鸣器开关：0 关闭，非 0 鸣响。 */
void drv_buzzer_set(int on);

#endif /* GTMT_DRV_BUZZER_H */
