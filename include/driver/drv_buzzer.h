#ifndef GTMT_DRV_BUZZER_H
#define GTMT_DRV_BUZZER_H

/* =====================================================================
 * 驱动：蜂鸣器（/dev/beep，ioctl 'B'）
 * 支持两种输出方式（由 board_conf.h 的 BOARD_BEEP_SOFT 选择）：
 *   常鸣：直接 ioctl ON/OFF；
 *   轻音：内部线程按 ON/OFF 毫秒脉冲驱动，平均响度显著降低（默认）。
 * ===================================================================== */

/* 初始化蜂鸣器驱动：打开设备、关闭输出；轻音模式下同时启动脉冲线程。
 * 参数：无。
 * 返回值：0 成功；-1 打开设备或创建线程失败。 */
int drv_buzzer_init(void);

/* 设置蜂鸣器鸣响/停止。
 * 参数：on —— 0 停止，非 0 鸣响。
 * 返回值：无。
 * 说明：内部去重，状态未变化时不重复下发。 */
void drv_buzzer_set(int on);

/* 停止鸣响、结束脉冲线程并关闭设备。 */
void drv_buzzer_deinit(void);

#endif /* GTMT_DRV_BUZZER_H */
