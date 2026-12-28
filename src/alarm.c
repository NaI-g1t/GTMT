/* alarm.c - 蜂鸣报警
 *
 * 对应原实现 geosample-terminal/src/monitor.c 中的蜂鸣器部分（ev_buzzer 分支与
 * hal_buzzer_set 调用）：
 *   鸣响条件 = 温度越界(temp_alarm) || 平台 0x8811 开门报警(remote_door_alarm)
 *              || 本机门开超时报警(local_door_alarm)
 *              || 平台 0x8818 作业状态非 0(work_status != 0)
 *   状态变化才下发驱动，并把结果写回 g_sys_status.buzzer_on 并写联动事件。
 *
 * 报警类型优先级（alarm_get_type）：温度越界 > 开门报警（平台/本机）> 无报警。
 * 本模块只负责蜂鸣器这一路执行器，输入全部来自 g_sys_status，不采集硬件。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "alarm.h"

#include "driver/drv_buzzer.h"
#include "store.h"
#include "util.h"

/* ------------------------------------------------------------------
 * 本模块的执行器记忆（只有报警线程读写，不需要加锁）
 * ------------------------------------------------------------------ */

/* 上一次下发的蜂鸣器输出：1 鸣响，0 停止，-1 表示本次上电还没输出过（首轮静默）。 */
static int s_last_out = -1;

/* ------------------------------------------------------------------
 * alarm_init —— 初始化报警业务
 * 功能：初始化蜂鸣器驱动并保持停止输出。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/beep 或创建脉冲线程失败。
 * 核心逻辑：调用 drv_buzzer_init()（内部强制 BEEP_OFF，轻音模式下同时启动
 *           脉冲线程），成功则把"上次输出"复位为 -1。
 * 注意：s_last_out 保持 -1 表示首轮 alarm_update() 只输出、不打日志，
 *       与原实现首轮 last_buzzer==-1 的静默行为一致。
 * ------------------------------------------------------------------ */
int alarm_init(void)
{
    if (drv_buzzer_init() != 0) {
        log_line("[报警] 蜂鸣器驱动初始化失败，声光报警不可用");
    }
    s_last_out = -1;
    return 0;
}

/* ------------------------------------------------------------------
 * alarm_get_type —— 查询当前生效的报警类型
 * 功能：按优先级给出报警类型，供指示灯/命令行展示使用。
 * 参数：无。
 * 返回值：AlarmType —— ALARM_TEMP_OUT_OF_RANGE 温度越界；
 *         ALARM_DOOR_TIMEOUT 开门报警（平台 0x8811 或本机超时）；ALARM_NONE 无报警。
 * 核心逻辑：加锁取快照后解锁，先判 temp_alarm，再判 remote_door_alarm / local_door_alarm。
 * 注意：作业状态（0x8818）在枚举里没有独立类型，只参与鸣响判定；
 *       锁内只做内存读取，不打日志。
 * ------------------------------------------------------------------ */
AlarmType alarm_get_type(void)
{
    SysStatus s;

    status_snapshot(&s);

    if (s.temp_alarm) {
        return ALARM_TEMP_OUT_OF_RANGE;
    }
    if (s.remote_door_alarm || s.local_door_alarm) {
        return ALARM_DOOR_TIMEOUT;
    }
    return ALARM_NONE;
}

/* ------------------------------------------------------------------
 * alarm_update —— 依据共享状态更新蜂鸣器输出
 * 功能：每个周期算一次鸣响期望值，变化时才真正操作硬件并写事件。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：
 *   1) 加锁取状态快照后立即解锁（后续日志/存储/驱动调用都在锁外）；
 *   2) want = temp_alarm || remote_door_alarm || local_door_alarm || (work_status != WORK_STATUS_NONE)；
 *   3) want 与 s_last_out 不同时：drv_buzzer_set(want) -> 加锁写 buzzer_on -> 解锁
 *      -> 输出 "[联动] 蜂鸣器..." 日志与 BUZZER_ON/BUZZER_OFF 事件；
 *   4) 记录本次输出到 s_last_out。
 * 注意：
 *   - 首轮（s_last_out == -1）只输出与写回状态，不打日志，与原实现一致；
 *   - 平台开门报警的自动解除（箱门关闭）由 sensor 在采集周期内完成，
 *     本模块只做"读状态 -> 输出"的联动，不重复改 remote_door_alarm；
 *   - 锁内不做 I/O、日志与 store 调用。
 * ------------------------------------------------------------------ */
void alarm_update(void)
{
    SysStatus s;
    int want;
    int first;

    status_snapshot(&s);

    want = (s.temp_alarm || s.remote_door_alarm || s.local_door_alarm ||
            (s.work_status != WORK_STATUS_NONE)) ? 1 : 0;
    if (want == s_last_out) {
        return;
    }

    first = (s_last_out == -1) ? 1 : 0;

    drv_buzzer_set(want);

    GTMT_STATUS_LOCK();
    g_sys_status.buzzer_on = want;
    GTMT_STATUS_UNLOCK();

    if (!first) {
        log_line("[联动] 蜂鸣器%s", want ? "开启" : "关闭");
        store_event("INFO", "BUZZER", want ? "BUZZER_ON" : "BUZZER_OFF", "%s",
                    want ? "蜂鸣器开启" : "蜂鸣器关闭");
    }

    s_last_out = want;
}

/* ------------------------------------------------------------------
 * alarm_clear —— 清除报警
 * 功能：关闭蜂鸣器并清除平台开门报警标志（作业状态由平台下发 0x8818=0 解除）。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：drv_buzzer_set(0) 停止鸣响；加锁把 buzzer_on、remote_door_alarm、
 *           local_door_alarm 清零；把 s_last_out 置 0，保证下一轮更新按"当前已停止"比较。
 * 注意：温度越界与作业状态不属于"可清除"的报警源，若它们仍成立，
 *       下一次 alarm_update() 会重新鸣响，符合原实现的联动语义。
 * ------------------------------------------------------------------ */
void alarm_clear(void)
{
    drv_buzzer_set(0);

    GTMT_STATUS_LOCK();
    g_sys_status.buzzer_on = 0;
    g_sys_status.remote_door_alarm = 0;
    g_sys_status.local_door_alarm = 0;
    GTMT_STATUS_UNLOCK();

    s_last_out = 0;
}

/* ------------------------------------------------------------------
 * alarm_thread —— 报警业务线程入口
 * 功能：每 ALARM_PERIOD_MS 调用一次 alarm_update()。
 * 参数：arg —— void *，未使用（pthread 传参占位）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：while (app_is_running()) 先更新一次再休眠一个周期。
 * 注意：周期节拍用 util_sleep_ms 做相对等待，退出命令最多延迟一个周期（200ms）。
 * ------------------------------------------------------------------ */
void *alarm_thread(void *arg)
{
    (void)arg;

    while (app_is_running()) {
        alarm_update();
        util_sleep_ms((int)ALARM_PERIOD_MS);
    }

    return NULL;
}

/* ------------------------------------------------------------------
 * alarm_deinit —— 关闭蜂鸣器并释放驱动资源
 * 功能：停止鸣响并关闭蜂鸣器设备（轻音模式下同时结束脉冲线程）。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：drv_buzzer_set(0) 停响，drv_buzzer_deinit() 释放设备，
 *           最后把 s_last_out 与共享状态里的 buzzer_on 复位。
 * 注意：必须在报警线程 join 之后调用；退出路径上要求蜂鸣器确实停止，
 *       因此先无条件下发一次 OFF，再交给驱动释放设备。
 * ------------------------------------------------------------------ */
void alarm_deinit(void)
{
    drv_buzzer_set(0);
    drv_buzzer_deinit();
    s_last_out = 0;
    GTMT_STATUS_LOCK();
    g_sys_status.buzzer_on = 0;
    GTMT_STATUS_UNLOCK();
}
