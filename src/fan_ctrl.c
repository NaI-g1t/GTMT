/* fan_ctrl.c - 风扇温控联动
 *
 * 对应原实现 geosample-terminal/src/monitor.c 中的风扇部分（ev_fan 分支与
 * hal_fan_set 调用）：
 *   期望值 = 温度越界(temp_alarm) || 平台 0x8812 遥控开启(fan_remote==ON)
 *   与上次输出不同才下发驱动，并把结果写回 g_sys_status.fan_on，
 *   同时置 force_report（状态改变需立即上报）并输出联动日志与事件记录。
 *
 * 本模块只负责风扇这一路执行器：输入全部来自 g_sys_status（由 sensor 判定、
 * upload 写入平台下发），不直接采集硬件、不碰蜂鸣器与指示灯。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "fan_ctrl.h"

#include "driver/drv_fan.h"
#include "store.h"
#include "util.h"

/* ------------------------------------------------------------------
 * 本模块的执行器记忆（只有风扇线程读写，不需要加锁）
 * ------------------------------------------------------------------ */

/* 上一次下发的风扇输出：1 开，0 关，-1 表示本次上电还没输出过（首轮静默）。 */
static int s_last_out = -1;

/* ------------------------------------------------------------------
 * fan_ctrl_init —— 初始化风扇业务
 * 功能：初始化继电器驱动并把风扇置为关闭。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/relay 失败。
 * 核心逻辑：调用 drv_fan_init()（内部会强制下发一次断开，防止上次异常退出
 *           把继电器停在吸合状态），成功则把"上次输出"复位为 -1。
 * 注意：s_last_out 保持 -1 表示首轮 fan_ctrl_update() 只输出、不打印事件
 *       也不置 force_report，与原实现首轮 last_fan==-1 的行为一致。
 * ------------------------------------------------------------------ */
int fan_ctrl_init(void)
{
    if (drv_fan_init() != 0) {
        log_line("[风扇] 继电器驱动初始化失败，风扇输出不可用");
    }
    s_last_out = -1;
    return 0;
}

/* ------------------------------------------------------------------
 * fan_ctrl_update —— 依据共享状态计算并输出风扇通断
 * 功能：每个周期算一次风扇期望值，变化时才真正操作硬件并写事件。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：
 *   1) 加锁取状态快照后立即解锁（后续日志/存储/驱动调用都在锁外）；
 *   2) want = temp_alarm || (fan_remote == FAN_REMOTE_ON)；
 *   3) want 与 s_last_out 不同时：drv_fan_set(want) -> 加锁写 fan_on
 *      （首轮之外再置 force_report）-> 解锁 -> 输出联动日志 + 事件记录；
 *   4) 记录本次输出到 s_last_out。
 * 注意：
 *   - 首轮（s_last_out == -1）只输出与写回状态，不打日志、不置补报标志，
 *     与原实现首轮 last_fan==-1 的静默行为一致；
 *   - 风扇开启原因分两种：温度越界自动联动、平台 0x8812 遥控开启，
 *     关闭原因沿用原文案；
 *   - 锁内不做 I/O、日志与 store 调用。
 * ------------------------------------------------------------------ */
void fan_ctrl_update(void)
{
    SysStatus s;
    int want;
    int reason;
    int first;

    status_snapshot(&s);

    want = (s.temp_alarm || (s.fan_remote == FAN_REMOTE_ON)) ? 1 : 0;
    if (want == s_last_out) {
        return;
    }

    first = (s_last_out == -1) ? 1 : 0;
    reason = s.temp_alarm ? 1 : ((s.fan_remote == FAN_REMOTE_ON) ? 2 : 0);

    drv_fan_set(want);

    GTMT_STATUS_LOCK();
    g_sys_status.fan_on = want;
    if (!first) {
        g_sys_status.force_report = 1;
    }
    GTMT_STATUS_UNLOCK();

    if (!first) {
        log_line("[联动] 风扇%s (%s)", want ? "开启" : "关闭",
                 want ? (reason == 1 ? "温度越界自动联动" : "平台 0x8812 遥控开启")
                      : (s.temp_alarm ? "平台遥控关闭" : "温度恢复正常/平台遥控关闭"));
        store_event("INFO", "FAN", want ? "FAN_ON" : "FAN_OFF", "%s%s",
                    want ? "开启: " : "关闭: ",
                    want ? (reason == 1 ? "温度越界自动联动" : "平台 0x8812 遥控")
                         : "温度恢复或平台遥控");
    }

    s_last_out = want;
}

/* ------------------------------------------------------------------
 * fan_ctrl_thread —— 风扇业务线程入口
 * 功能：每 FAN_CTRL_PERIOD_MS 调用一次 fan_ctrl_update()。
 * 参数：arg —— void *，未使用（pthread 传参占位）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：while (app_is_running()) 先更新一次再休眠一个周期。
 * 注意：周期节拍用 util_sleep_ms 做相对等待，退出命令最多延迟一个周期
 *       （200ms），与采集周期一致，不会拖慢整体退出。
 * ------------------------------------------------------------------ */
void *fan_ctrl_thread(void *arg)
{
    (void)arg;

    while (app_is_running()) {
        fan_ctrl_update();
        util_sleep_ms((int)FAN_CTRL_PERIOD_MS);
    }

    return NULL;
}

/* ------------------------------------------------------------------
 * fan_ctrl_deinit —— 关闭风扇并释放继电器资源
 * 功能：把风扇输出置为关闭并关闭设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：drv_fan_set(0) 先确保继电器断开并把期望值归零，
 *           再由 drv_fan_deinit() 强制下发断开并关闭句柄。
 * 注意：必须在风扇线程 join 之后调用；调用后 s_last_out 复位为 0。
 * ------------------------------------------------------------------ */
void fan_ctrl_deinit(void)
{
    drv_fan_set(0);
    drv_fan_deinit();
    s_last_out = 0;
    GTMT_STATUS_LOCK();
    g_sys_status.fan_on = 0;
    GTMT_STATUS_UNLOCK();
}
