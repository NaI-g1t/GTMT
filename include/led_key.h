#ifndef GTMT_LED_KEY_H
#define GTMT_LED_KEY_H

#include "common.h"

/* 无按键操作 10 秒后退出设置状态。 */
#define LED_KEY_TIMEOUT_MS      10000U

/* 正常状态下每 3 秒轮换一次数码管显示内容。 */
#define LED_KEY_ROTATE_MS       3000U

/* 初始化按键与数码管业务。 */
int led_key_init(void);

/* 处理一次按键事件，key 为 drv_key_scan() 返回的按键编号。 */
void led_key_handle_key(uint8_t key);

/* 推进显示轮换与按键超时计时。 */
void led_key_tick(void);

/* 业务线程入口：扫描按键、刷新数码管并处理计时。 */
void *led_key_thread(void *arg);

/* 释放按键与数码管业务资源。 */
void led_key_deinit(void);

#endif /* GTMT_LED_KEY_H */
