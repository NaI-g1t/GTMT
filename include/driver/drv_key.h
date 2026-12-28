#ifndef GTMT_DRV_KEY_H
#define GTMT_DRV_KEY_H

/* =====================================================================
 * 驱动：4x4 矩阵按键（ZLG72128 输入子系统设备，名 "i2cKEY"）
 * 键码为输入子系统上报的 EV_KEY code，只取按下事件（value==1）：
 *   第 1 排功能键 0xf7 0xfb 0xfd 0xfe
 *   第 2 排普通键 0x14 0x13 0x12 0x11
 * 本工程使用：前翻、后翻，并同时兼容第 1 排与第 2 排的左起两键。
 * ===================================================================== */

/* 无按键。 */
#define DRV_KEY_NONE            0

/* 前翻键（第 1 排左 1）。 */
#ifndef DRV_KEY_PREV_CODE
#define DRV_KEY_PREV_CODE       0xf7
#endif

/* 后翻键（第 1 排左 2）。 */
#ifndef DRV_KEY_NEXT_CODE
#define DRV_KEY_NEXT_CODE       0xfb
#endif

/* 前翻备用键（第 2 排左 1）。 */
#ifndef DRV_KEY_PREV_ALT
#define DRV_KEY_PREV_ALT        0x14
#endif

/* 后翻备用键（第 2 排左 2）。 */
#ifndef DRV_KEY_NEXT_ALT
#define DRV_KEY_NEXT_ALT        0x13
#endif

/* 初始化按键驱动：按设备名自动定位 eventN，失败时回退默认节点。
 * 参数：无。
 * 返回值：0 成功；-1 打开设备失败（此时扫描一律返回 DRV_KEY_NONE）。 */
int drv_key_init(void);

/* 扫描一次按键。
 * 参数：无。
 * 返回值：键码（>0）；DRV_KEY_NONE 表示本次没有新的按下事件。
 * 说明：非阻塞读取，一次调用会把内核缓冲中的事件全部取完，只返回第一个
 *       按下事件，其余事件丢弃（按键节奏远低于扫描周期，不会丢有效按键）。 */
int drv_key_scan(void);

/* 关闭按键设备。 */
void drv_key_deinit(void);

#endif /* GTMT_DRV_KEY_H */
