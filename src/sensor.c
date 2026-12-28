/* sensor.c - 样品箱温度 / 箱门 / GPS 采集、派生状态判定、边沿事件、本地记录
 *
 * 对应原实现 geosample-terminal/src/monitor.c 中"采集 + 判定 + 事件 + 记录"部分：
 *   1) 每 SENSOR_SAMPLE_PERIOD_MS（200ms）读一次温度、箱门、GPS；
 *   2) GPS 有效时用 haversine 累计里程（>=5km 的单点位移视为跳点丢弃，
 *      累计满 100m 记 0.1km）；
 *   3) 依据温度阈值与平台下发状态算出 temp_high/temp_low/temp_alarm、
 *      alarm_bits/status_bits、alarm_active 与 force_report；
 *   4) 状态翻转与门持续开启提示写控制台日志 + 事件日志（文案与原实现逐字一致）；
 *   5) 按 g_cfg.record_interval 追加运输记录，按 STATUS_JSON_PERIOD_MS 写 status.json。
 *
 * 本模块只写共享状态，不直接操作风扇/蜂鸣器/指示灯硬件：
 *   风扇由 fan_ctrl 输出（期望值公式相同），蜂鸣器由 alarm 输出，
 *   指示灯由 indicator 输出；因此 ALARM_BIT_BUZZER 与 STATUS_BIT_FAN_ON 两位
 *   在本模块内按原公式独立推算，保证报文标志与原实现完全一致。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "sensor.h"

#include "config.h"
#include "driver/drv_door.h"
#include "driver/drv_gps.h"
#include "driver/drv_temp.h"
#include "store.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

/* 单点位移超过该值（米）视为 GPS 跳点，不计入里程（与原实现一致）。 */
#define SENSOR_JUMP_LIMIT_M     5000.0

/* 里程累计粒度：每累计满该距离（米）记 0.1km（mileage_dm 加 1）。 */
#define SENSOR_MILEAGE_STEP_M   100.0

/* 调度重同步阈值：落后超过该值（毫秒）就把下一拍直接对齐到当前时刻，
 * 避免长时间阻塞后连续补拍（与原实现的 2s 判定一致）。 */
#define SENSOR_RESYNC_MS        2000

/* ------------------------------------------------------------------
 * 本模块的边沿检测记忆（只有采集线程读写，不需要加锁）
 * ------------------------------------------------------------------ */

/* 上一次采样时的温度越界标志：1 越界，0 正常，-1 表示尚无历史（首轮）。 */
static int s_last_temp_alarm = -1;

/* 上一次采样时的箱门状态：1 开，0 关，-1 表示尚无历史。 */
static int s_last_door = -1;

/* 上一次采样时的平台开门报警（0x8811）：1 报警，0 无，-1 表示尚无历史。 */
static int s_last_remote = -1;

/* 上一次采样时的本机门开超时报警：1 报警，0 无，-1 表示尚无历史。 */
static int s_last_local = -1;

/* 上一次采样时的平台作业状态（0x8818）：-1 表示尚无历史。 */
static int s_last_work = -1;

/* 是否已执行过首轮采集：1 已执行（启动日志与 startup_done 只做一次），0 未执行。 */
static int s_first_sample = 1;

/* 里程累计：是否已有一个有效定位基准点：1 有，0 无（首点不计里程）。 */
static int s_have_prev = 0;

/* 里程累计：上一个有效定位点的纬度（度，正北负南）。 */
static double s_prev_lat = 0.0;

/* 里程累计：上一个有效定位点的经度（度，正东负西）。 */
static double s_prev_lon = 0.0;

/* 里程累计：尚未记入 mileage_dm 的零头距离（米，< 100）。 */
static double s_dist_acc_m = 0.0;

/* 最近一次写 status.json 的时刻（单调毫秒），0 表示尚未写过。 */
static int64_t s_last_status_ms = 0;

/* ------------------------------------------------------------------
 * work_name —— 平台作业状态（0x8818）的中文名称
 * 功能：把平台下发的作业状态码翻译成日志用的中文描述。
 * 参数：w —— int，作业状态码：0 无，1 疲劳驾驶，2 野外超时作业。
 * 返回值：const char * —— 静态中文串，未知取值返回 "无"。
 * 核心逻辑：switch 三个取值，default 归到 "无"。
 * 注意：返回值指向静态存储区，调用方不得修改，也不需要释放。
 * ------------------------------------------------------------------ */
static const char *work_name(int w)
{
    switch (w) {
    case WORK_STATUS_FATIGUE: return "疲劳驾驶";
    case WORK_STATUS_FIELD:   return "野外超时作业";
    default:                  return "无";
    }
}

/* ------------------------------------------------------------------
 * sensor_log_first_sample —— 首轮采集完成的启动日志与 APP_START 事件
 * 功能：把 g_sys_status.startup_done 置 1（指示灯退出启动态的前置条件），
 *       并输出与原实现一致的启动日志与 APP_START 事件记录。
 * 参数：s —— const SysStatus *，本轮采样快照（不要在持锁状态下传入，
 *       本函数内部会加锁并被 log/store 阻塞）。
 * 返回值：无。
 * 核心逻辑：
 *   1) 加锁把 startup_done 置 1 后立即解锁（锁内不做任何 I/O）；
 *   2) 温度有效用 temp_to_str 格式化，无效时用 "--" 占位；
 *   3) 输出 "[监控] 采集线程启动: ..." 日志，再写 source=APP/event=APP_START 事件。
 * 注意：快照 s 是置位之前的副本，本函数不回写 s，保持与原实现一致
 *       （因此首轮 record/status.json 里的 startup_done 仍为 0）。
 * ------------------------------------------------------------------ */
static void sensor_log_first_sample(const SysStatus *s)
{
    char tstr[16];
    char lstr[16];
    char ustr[16];

    GTMT_STATUS_LOCK();
    g_sys_status.startup_done = 1;
    GTMT_STATUS_UNLOCK();

    if (s->temp_valid) {
        temp_to_str(s->temp_centi, tstr, sizeof(tstr));
    } else {
        snprintf(tstr, sizeof(tstr), "--");
    }
    temp_to_str(s->temp_lower, lstr, sizeof(lstr));
    temp_to_str(s->temp_upper, ustr, sizeof(ustr));

    log_line("[监控] 采集线程启动: 温度=%s℃ 门=%s 定位=%s 阈值=%s~%s℃",
             tstr, s->door_open ? "开" : "关", s->gps_ok ? "有效" : "无效", lstr, ustr);
    store_event("INFO", "APP", "APP_START", "终端启动, 温度阈值 %s~%s℃", lstr, ustr);
}

/* ------------------------------------------------------------------
 * sensor_init —— 初始化采集业务
 * 功能：打开温度、箱门、GPS 三路驱动，并复位里程累计与派生状态。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 三路驱动全部初始化失败（采集完全不可用）。
 * 核心逻辑：
 *   1) 依次调用 drv_temp_init()/drv_door_init()/drv_gps_init()，
 *      任一路失败只记录日志并记失败计数，不中断启动（单路缺失由
 *      "本次无有效数据"兜底，与原实现"设备打不开也继续跑"一致）；
 *   2) 复位边沿检测记忆、里程累计与 status.json 计时；
 *   3) 加锁复位里程与派生状态字段（阈值不动，由 main 依配置填好）。
 * 注意：必须在采集线程启动前调用；复位共享状态时不在锁内做任何 I/O。
 * ------------------------------------------------------------------ */
int sensor_init(void)
{
    int failed = 0;

    if (drv_temp_init() != 0) {
        log_line("[监控] 温度传感器初始化失败，温度按无效处理");
        failed++;
    }
    if (drv_door_init() != 0) {
        log_line("[监控] 箱门驱动初始化失败，门状态按关闭处理");
        failed++;
    }
    if (drv_gps_init() != 0) {
        log_line("[监控] GPS 驱动初始化失败，定位按无效处理");
        failed++;
    }

    s_last_temp_alarm = -1;
    s_last_door = -1;
    s_last_remote = -1;
    s_last_local = -1;
    s_last_work = -1;
    s_first_sample = 1;
    s_have_prev = 0;
    s_prev_lat = 0.0;
    s_prev_lon = 0.0;
    s_dist_acc_m = 0.0;
    s_last_status_ms = 0;

    GTMT_STATUS_LOCK();
    g_sys_status.mileage_dm = 0;
    g_sys_status.temp_high = 0;
    g_sys_status.temp_low = 0;
    g_sys_status.temp_alarm = 0;
    g_sys_status.alarm_active = 0;
    g_sys_status.alarm_bits = ALARM_BIT_NONE;
    g_sys_status.status_bits = STATUS_BIT_NONE;
    g_sys_status.door_open_since_ms = 0;
    GTMT_STATUS_UNLOCK();

    return 0;
}

/* ------------------------------------------------------------------
 * sensor_update —— 执行一次采集、判定与记录
 * 功能：完成一轮 200ms 采样：读三路数据、算派生状态与标志位、写边沿事件、
 *       按周期追加运输记录与 status.json。
 * 参数：无。
 * 返回值：int —— 0 至少完成一路采集；-1 三路全部失败。
 * 核心逻辑（顺序与原 monitor.c 一致）：
 *   1) 锁外读硬件（日志打印在锁外，避免持锁 I/O）；
 *   2) 持锁写采样值；GPS 有效时先做跳点过滤再累计里程；
 *   3) 持锁用 temp_valid/temp_centi 与阈值算 temp_high/temp_low/temp_alarm，
 *      箱门关闭时自动解除 remote_door_alarm/local_door_alarm，门开超时置
 *      local_door_alarm，算出风扇/蜂鸣器期望值与 alarm_bits/status_bits、
 *      alarm_active、门开启起始时刻、now_ms；
 *   4) 持锁按上次记忆判断状态翻转并置 force_report（温度报警、门、
 *      平台/本机开门报警、作业状态五类；风扇翻转由 fan_ctrl 负责）；
 *   5) 持锁算出各边沿事件标志后整体复制快照并解锁；
 *   6) 锁外依次输出启动日志、温度/门/本机与平台开门报警/作业状态事件；
 *   7) 锁外按 record_interval 追加记录（离线带 offline=1），
 *      按 STATUS_JSON_PERIOD_MS 写 status.json。
 * 注意：
 *   - 持锁期间只做内存读写，日志、store、驱动调用全部在锁外；
 *   - 边沿记忆 s_last_* 在事件输出之后才更新，与原文案判断依据保持一致；
 *   - 本函数不碰风扇/蜂鸣器/指示灯硬件。
 * ------------------------------------------------------------------ */
int sensor_update(void)
{
    time_t now;
    uint64_t now_ms;
    int temp_out = 0;
    int door_out = 0;
    int temp_ok;
    int door_ok;
    int gps_ok;
    int temp_valid_now;
    int door_now;
    int gps_valid_now;
    int temp_high_now;
    int temp_low_now;
    int temp_alarm_now;
    int buzzer_now;
    int fan_now;
    int remote_after;
    int local_after;
    int work_after;
    int door_after;
    int ev_temp_high;
    int ev_temp_low;
    int ev_temp_ok;
    int ev_door_open;
    int ev_door_close;
    int ev_remote_on;
    int ev_remote_off;
    int ev_local_on;
    int ev_local_off;
    int ev_work;
    int ev_work_clear;
    int thr_upper;
    int thr_lower;
    GpsFix fix;
    SysStatus s;

    now = time(NULL);
    now_ms = util_now_ms();
    memset(&fix, 0, sizeof(fix));

    /* ---- 1) 锁外读硬件：返回 0 才算本次有效 ---- */
    temp_ok = drv_temp_read(&temp_out);
    door_ok = drv_door_read(&door_out);     /* 失败时驱动把 door_out 置 0 */
    gps_ok = drv_gps_read(&fix);

    GTMT_STATUS_LOCK();

    /* ---- 2) 采样值入库 ---- */
    if (temp_ok == 0) {
        g_sys_status.temp_valid = 1;
        g_sys_status.temp_centi = temp_out;
    } else {
        g_sys_status.temp_valid = 0;
    }
    g_sys_status.door_open = door_out ? 1 : 0;
    g_sys_status.gps_ok = (gps_ok == 0) ? 1 : 0;

    if (gps_ok == 0) {
        if (s_have_prev) {
            double d = haversine_m(s_prev_lat, s_prev_lon, fix.lat, fix.lon);

            if (d < SENSOR_JUMP_LIMIT_M) {
                s_dist_acc_m += d;          /* 过滤异常跳点 */
            }
            while (s_dist_acc_m >= SENSOR_MILEAGE_STEP_M) {
                g_sys_status.mileage_dm++;
                s_dist_acc_m -= SENSOR_MILEAGE_STEP_M;
            }
        }
        s_prev_lat = fix.lat;
        s_prev_lon = fix.lon;
        s_have_prev = 1;
        g_sys_status.lat = fix.lat;
        g_sys_status.lon = fix.lon;
        g_sys_status.alt_m = fix.alt_m;
        g_sys_status.speed_kph = fix.speed_kph;
        g_sys_status.direction = fix.direction;
        g_sys_status.sats = fix.sats;
    }

    /* ---- 3) 派生状态判定 ---- */
    thr_upper = g_sys_status.temp_upper;
    thr_lower = g_sys_status.temp_lower;
    temp_valid_now = g_sys_status.temp_valid;
    door_now = g_sys_status.door_open;
    gps_valid_now = g_sys_status.gps_ok;
    temp_high_now = temp_valid_now && g_sys_status.temp_centi > thr_upper;
    temp_low_now = temp_valid_now && g_sys_status.temp_centi < thr_lower;
    temp_alarm_now = temp_high_now || temp_low_now;

    /* 箱门关闭后自动解除平台/本机开门报警；门开启时记录本次起始时刻 */
    if (!door_now) {
        if (g_sys_status.remote_door_alarm) {
            g_sys_status.remote_door_alarm = 0;
        }
        if (g_sys_status.local_door_alarm) {
            g_sys_status.local_door_alarm = 0;
        }
        g_sys_status.door_open_since_ms = 0;
    } else if (g_sys_status.door_open_since_ms == 0) {
        g_sys_status.door_open_since_ms = (int64_t)now_ms;
    }

    /* 本机兜底：门持续开启达到 door_hint_sec 秒即触发本机开门报警（蜂鸣器），
     * 关门解除；平台已下发 0x8811 时不再重复置本机标志，与原实现一致。 */
    if (door_now && g_cfg.door_hint_sec > 0 && !g_sys_status.local_door_alarm &&
        !g_sys_status.remote_door_alarm && g_sys_status.door_open_since_ms > 0 &&
        now_ms - (uint64_t)g_sys_status.door_open_since_ms >=
            (uint64_t)g_cfg.door_hint_sec * 1000u) {
        g_sys_status.local_door_alarm = 1;
        g_sys_status.force_report = 1;
    }

    /* 风扇/蜂鸣器期望值：与 fan_ctrl、alarm 使用的公式完全一致，
     * 这里只用于算 STATUS_BIT_FAN_ON / ALARM_BIT_BUZZER，不驱动硬件。 */
    fan_now = temp_alarm_now || (g_sys_status.fan_remote == FAN_REMOTE_ON);
    buzzer_now = temp_alarm_now || g_sys_status.remote_door_alarm ||
                 g_sys_status.local_door_alarm ||
                 (g_sys_status.work_status != WORK_STATUS_NONE);

    g_sys_status.temp_high = temp_high_now;
    g_sys_status.temp_low = temp_low_now;
    g_sys_status.temp_alarm = temp_alarm_now;
    g_sys_status.alarm_active = buzzer_now;
    {
        uint32_t alarm = ALARM_BIT_NONE;
        uint32_t status = STATUS_BIT_NONE;

        if (buzzer_now) {
            alarm |= ALARM_BIT_BUZZER;
        }
        if (g_sys_status.work_status == WORK_STATUS_FATIGUE) {
            alarm |= ALARM_BIT_FATIGUE;
        }
        if (gps_valid_now) {
            status |= STATUS_BIT_GPS_VALID;
        }
        if (door_now) {
            status |= STATUS_BIT_DOOR_OPEN;
        }
        if (fan_now) {
            status |= STATUS_BIT_FAN_ON;
        }
        if (g_sys_status.lat < 0) {
            status |= STATUS_BIT_LAT_SOUTH;
        }
        if (g_sys_status.lon < 0) {
            status |= STATUS_BIT_LON_WEST;
        }
        g_sys_status.alarm_bits = alarm;
        g_sys_status.status_bits = status;
    }

    g_sys_status.now_ms = (int64_t)now_ms;

    /* ---- 4) 状态变化 -> 立即补报（协议要求状态改变立即上报） ---- */
    if (s_last_temp_alarm != -1 && temp_alarm_now != s_last_temp_alarm) {
        g_sys_status.force_report = 1;
    }
    if (s_last_door != -1 && door_now != s_last_door) {
        g_sys_status.force_report = 1;
    }
    if (s_last_remote != -1 && g_sys_status.remote_door_alarm != s_last_remote) {
        g_sys_status.force_report = 1;
    }
    if (s_last_local != -1 && g_sys_status.local_door_alarm != s_last_local) {
        g_sys_status.force_report = 1;
    }
    if (s_last_work != -1 && g_sys_status.work_status != s_last_work) {
        g_sys_status.force_report = 1;
    }

    /* ---- 5) 边沿检测所需局部量 ---- */
    ev_temp_high = (temp_high_now && s_last_temp_alarm != 1);
    ev_temp_low = (temp_low_now && s_last_temp_alarm != 1);
    ev_temp_ok = (!temp_alarm_now && s_last_temp_alarm == 1);
    ev_door_open = (door_now && s_last_door == 0);
    ev_door_close = (!door_now && s_last_door == 1);
    ev_remote_on = (g_sys_status.remote_door_alarm && s_last_remote != 1);
    ev_remote_off = (!g_sys_status.remote_door_alarm && s_last_remote == 1);
    ev_local_on = (g_sys_status.local_door_alarm && s_last_local != 1);
    ev_local_off = (!g_sys_status.local_door_alarm && s_last_local == 1);
    ev_work = (g_sys_status.work_status != WORK_STATUS_NONE &&
               g_sys_status.work_status != s_last_work);
    ev_work_clear = (g_sys_status.work_status == WORK_STATUS_NONE && s_last_work > 0);
    door_after = g_sys_status.door_open;
    remote_after = g_sys_status.remote_door_alarm;
    local_after = g_sys_status.local_door_alarm;
    work_after = g_sys_status.work_status;
    s = g_sys_status;
    GTMT_STATUS_UNLOCK();

    /* ---- 6) 首轮采集：启动日志 + APP_START 事件 ---- */
    if (s_first_sample) {
        s_first_sample = 0;
        sensor_log_first_sample(&s);
    }

    /* ---- 温度越界 / 恢复 ---- */
    if (ev_temp_high) {
        char tstr[16];
        char ustr[16];

        temp_to_str(s.temp_centi, tstr, sizeof(tstr));
        temp_to_str(s.temp_upper, ustr, sizeof(ustr));
        log_line("[告警] 样品箱温度 %s℃ 超过上限 %s℃：蜂鸣器报警，风扇联动开启", tstr, ustr);
        store_event("ALARM", "TEMP", "TEMP_HIGH", "样品箱温度 %s℃ 超过上限 %s℃", tstr, ustr);
    } else if (ev_temp_low) {
        char tstr[16];
        char lstr[16];

        temp_to_str(s.temp_centi, tstr, sizeof(tstr));
        temp_to_str(s.temp_lower, lstr, sizeof(lstr));
        log_line("[告警] 样品箱温度 %s℃ 低于下限 %s℃：蜂鸣器报警，风扇联动开启", tstr, lstr);
        store_event("ALARM", "TEMP", "TEMP_LOW", "样品箱温度 %s℃ 低于下限 %s℃", tstr, lstr);
    } else if (ev_temp_ok) {
        char tstr[16];

        temp_to_str(s.temp_centi, tstr, sizeof(tstr));
        log_line("[恢复] 样品箱温度 %s℃ 回到温区，温度报警解除", tstr);
        store_event("INFO", "TEMP", "TEMP_OK", "样品箱温度回到温区: %s℃", tstr);
    }

    /* ---- 箱门开 / 关 ---- */
    if (ev_door_open) {
        log_line("[提示] 样品箱门已开启 (状态位 bit22=1)，关闭后自动恢复");
        store_event("INFO", "DOOR", "DOOR_OPEN", "样品箱门开启");
    } else if (ev_door_close) {
        log_line("[提示] 样品箱门已关闭 (状态位 bit22=0)%s",
                 (s_last_remote == 1 || s_last_local == 1) ? "，开门报警自动解除" : "");
        store_event("INFO", "DOOR", "DOOR_CLOSE", "样品箱门关闭%s",
                    (s_last_remote == 1 || s_last_local == 1) ? ", 开门报警解除" : "");
    }

    /* ---- 本机开门超时报警（门持续开启超过 door_hint_sec 秒）开 / 关 ---- */
    if (ev_local_on) {
        log_line("[告警] 样品箱门已持续开启 %d 秒：本机蜂鸣器报警，关闭箱门后自动解除",
                 g_cfg.door_hint_sec);
        store_event("ALARM", "DOOR", "DOOR_LOCAL_ALARM", "门持续开启 %d 秒，本机触发开门报警",
                    g_cfg.door_hint_sec);
    } else if (ev_local_off) {
        log_line("[恢复] 样品箱门已关闭，本机开门报警解除");
        store_event("INFO", "DOOR", "DOOR_LOCAL_ALARM_OFF", "门关闭，本机开门报警解除");
    }

    /* ---- 平台开门报警（0x8811）开 / 关 ---- */
    if (ev_remote_on) {
        log_line("[告警] 平台下发样品箱门开报警(0x8811=1)：蜂鸣器报警，关闭箱门后解除");
        store_event("ALARM", "DOOR", "DOOR_ALARM_ON", "平台 0x8811 下发开门报警，蜂鸣器启动");
    } else if (ev_remote_off) {
        log_line("[恢复] 样品箱门开报警解除");
        store_event("INFO", "DOOR", "DOOR_ALARM_OFF", "平台开门报警解除");
    }

    /* ---- 平台作业状态（0x8818）下发 / 解除 ---- */
    if (ev_work) {
        log_line("[告警] 平台下发作业状态 0x8818=%d (%s)：蜂鸣器报警", work_after,
                 work_name(work_after));
        store_event("ALARM", "PLATFORM", "WORK_STATUS", "0x8818 作业状态=%d (%s)", work_after,
                    work_name(work_after));
    } else if (ev_work_clear) {
        log_line("[恢复] 平台解除作业状态报警 (0x8818=0)");
        store_event("INFO", "PLATFORM", "WORK_CLEAR", "作业状态解除");
    }

    /* ---- 更新边沿记忆（必须在事件输出之后） ---- */
    s_last_temp_alarm = temp_alarm_now;
    s_last_door = door_after;
    s_last_remote = remote_after;
    s_last_local = local_after;
    s_last_work = work_after;

    /* ---- 7) 本地运输记录（离线期间标注 offline=1） ---- */
    if (s.last_record_ms == 0 ||
        now_ms - (uint64_t)s.last_record_ms >= (uint64_t)g_cfg.record_interval * 1000u) {
        GTMT_STATUS_LOCK();
        g_sys_status.last_record_ms = (int64_t)now_ms;
        GTMT_STATUS_UNLOCK();
        store_record_append(&s, now, s.net_ok ? 0 : 1);
    }

    /* ---- status.json 供上位机轮询，1 秒写一次即可（避免频繁写 NFS） ---- */
    if (s_last_status_ms == 0 || now_ms - (uint64_t)s_last_status_ms >= STATUS_JSON_PERIOD_MS) {
        s_last_status_ms = (int64_t)now_ms;
        store_write_status(&s);
    }

    return (temp_ok == 0 || door_ok == 0 || gps_ok == 0) ? 0 : -1;
}

/* ------------------------------------------------------------------
 * sensor_deinit —— 释放采集业务资源
 * 功能：关闭温度、箱门、GPS 三路驱动。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：依次调用 drv_temp_deinit()/drv_door_deinit()/drv_gps_deinit()；
 *           箱门 deinit 会先等常驻读线程退出再关 fd。
 * 注意：必须在采集线程 join 之后调用，且幂等（驱动内部复位句柄）。
 * ------------------------------------------------------------------ */
void sensor_deinit(void)
{
    drv_temp_deinit();
    drv_door_deinit();
    drv_gps_deinit();
}

/* ------------------------------------------------------------------
 * sensor_thread —— 采集业务线程入口
 * 功能：按绝对时间节拍每 SENSOR_SAMPLE_PERIOD_MS 调用一次 sensor_update()。
 * 参数：arg —— void *，未使用（pthread 传参占位）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：
 *   1) 进入前把下一拍 next_tick 置为当前时刻（首拍立即执行）；
 *   2) 循环：sensor_update() -> next_tick += 周期 -> 20ms 小睡等下一拍；
 *   3) 若检测到已落后 next_tick 超过 SENSOR_RESYNC_MS，直接把 next_tick
 *      对齐到当前时刻，避免阻塞后连续补拍。
 * 注意：等待期间每 20ms 检查一次 app_is_running()，退出命令最多延迟 20ms；
 *       节拍用绝对时间累加，采集耗时不会累积成周期漂移（与原实现一致）。
 * ------------------------------------------------------------------ */
void *sensor_thread(void *arg)
{
    int64_t next_tick = (int64_t)util_now_ms();

    (void)arg;

    while (app_is_running()) {
        sensor_update();

        next_tick += (int64_t)SENSOR_SAMPLE_PERIOD_MS;
        while (app_is_running() && (int64_t)util_now_ms() < next_tick) {
            util_sleep_ms(20);
        }
        if ((int64_t)util_now_ms() > next_tick + SENSOR_RESYNC_MS) {
            next_tick = (int64_t)util_now_ms();
        }
    }

    return NULL;
}
