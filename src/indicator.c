/* indicator.c - 三色运行状态指示灯（严格按课程文档节拍）
 *
 * 对应原实现 geosample-terminal/src/led.c，节拍表与优先级逐条搬运：
 *   启动      ：绿200 / 灭300
 *   正常      ：绿200 / 灭1000
 *   报警      ：红100/灭50/红100/灭50/绿100/灭50/绿100/灭50/蓝100/灭50/蓝100/灭350
 *   无网/无GPS：红300/灭200/绿300/灭200/蓝300/灭200
 *   优先级    ：启动 > 报警 > 无网络或 GPS 无效 > 正常
 *
 * 模式选择（每 INDICATOR_TICK_MS 读一次状态快照）：
 *   上电 1.5s 内或 startup_done==0 -> 启动
 *   alarm_active                   -> 报警
 *   !net_ok || !gps_ok             -> 无网络或 GPS 无效
 *   否则                           -> 正常
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "indicator.h"

#include "driver/drv_led_rgb.h"
#include "util.h"

/* 上电后至少保持启动节拍的时间（毫秒）：与原则"启动 > 报警"的 1.5s 一致。 */
#define INDICATOR_STARTUP_MIN_MS    1500u

/* 一个节拍：三色通道（0 灭，1 亮）与该节拍持续时间（毫秒）。 */
typedef struct {
    uint8_t r;                  /* 红色通道 */
    uint8_t g;                  /* 绿色通道 */
    uint8_t b;                  /* 蓝色通道 */
    uint16_t ms;                /* 本拍持续毫秒数 */
} IndicatorStep;

/* 启动：绿 200ms / 灭 300ms。 */
static const IndicatorStep k_startup[] = {
    {0, 1, 0, 200}, {0, 0, 0, 300}
};

/* 正常：绿 200ms / 灭 1000ms。 */
static const IndicatorStep k_normal[] = {
    {0, 1, 0, 200}, {0, 0, 0, 1000}
};

/* 报警：红红绿绿蓝蓝各 100ms，间隔 50ms，末拍灭 350ms。 */
static const IndicatorStep k_alarm[] = {
    {1, 0, 0, 100}, {0, 0, 0, 50}, {1, 0, 0, 100}, {0, 0, 0, 50},
    {0, 1, 0, 100}, {0, 0, 0, 50}, {0, 1, 0, 100}, {0, 0, 0, 50},
    {0, 0, 1, 100}, {0, 0, 0, 50}, {0, 0, 1, 100}, {0, 0, 0, 350}
};

/* 无网络或 GPS 无效：红/绿/蓝各 300ms、间隔 200ms。 */
static const IndicatorStep k_alarm_net[] = {
    {1, 0, 0, 300}, {0, 0, 0, 200},
    {0, 1, 0, 300}, {0, 0, 0, 200},
    {0, 0, 1, 300}, {0, 0, 0, 200}
};

/* ------------------------------------------------------------------
 * 本模块的节拍状态（正常情况只有指示灯线程读写）
 * ------------------------------------------------------------------ */

/* 当前显示模式，初值启动模式（indicator_init 也会设置）。 */
static IndicatorMode s_mode = INDICATOR_MODE_STARTUP;

/* 当前节拍在节拍表里的下标。 */
static int s_idx = 0;

/* 当前节拍的开始时刻（单调毫秒）。 */
static uint64_t s_step_start_ms = 0;

/* 本模块初始化的时刻（单调毫秒），用于"上电 1.5s 内保持启动节拍"。 */
static uint64_t s_start_ms = 0;

/* ------------------------------------------------------------------
 * indicator_pattern —— 取某个模式对应的节拍表
 * 功能：按模式返回节拍表首地址，并输出节拍数，供推进节拍使用。
 * 参数：mode —— IndicatorMode，目标模式；
 *       n    —— int *，输出参数，写入该模式的节拍个数，调用方保证非 NULL。
 * 返回值：const IndicatorStep * —— 节拍表首地址（静态数组，不可修改）。
 * 核心逻辑：switch 四个模式分别返回 k_startup/k_normal/k_alarm/k_alarm_net；
 *           非法取值按正常模式兜底。
 * 注意：返回值指向静态常量数组，调用方不得写入或释放。
 * ------------------------------------------------------------------ */
static const IndicatorStep *indicator_pattern(IndicatorMode mode, int *n)
{
    switch (mode) {
    case INDICATOR_MODE_STARTUP:
        *n = (int)(sizeof(k_startup) / sizeof(k_startup[0]));
        return k_startup;
    case INDICATOR_MODE_ALARM:
        *n = (int)(sizeof(k_alarm) / sizeof(k_alarm[0]));
        return k_alarm;
    case INDICATOR_MODE_ALARM_NET:
        *n = (int)(sizeof(k_alarm_net) / sizeof(k_alarm_net[0]));
        return k_alarm_net;
    default:
        *n = (int)(sizeof(k_normal) / sizeof(k_normal[0]));
        return k_normal;
    }
}

/* ------------------------------------------------------------------
 * indicator_init —— 初始化指示灯业务
 * 功能：打开三色灯驱动，进入启动模式并把节拍游标与计时归零。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/led 失败。
 * 核心逻辑：drv_led_rgb_init()（内部三路全灭）；随后 s_mode=启动模式、
 *           s_idx=0、s_step_start_ms 与 s_start_ms 都取当前单调时刻。
 * 注意：s_start_ms 在这里取，等价于原实现在线程入口取的 start，
 *       保证"上电 1.5s 内保持启动节拍"的时间基准一致。
 * ------------------------------------------------------------------ */
int indicator_init(void)
{
    if (drv_led_rgb_init() != 0) {
        log_line("[指示灯] 三色灯驱动初始化失败，指示灯输出不可用");
    }

    s_mode = INDICATOR_MODE_STARTUP;
    s_idx = 0;
    s_start_ms = util_now_ms();
    s_step_start_ms = s_start_ms;
    return 0;
}

/* ------------------------------------------------------------------
 * indicator_set_mode —— 设置指示灯模式
 * 功能：切换模式，模式变化时把节拍游标归零并立即输出新模式的第一个节拍。
 * 参数：mode —— IndicatorMode，目标模式（四个枚举值之一）。
 * 返回值：int —— 0 成功；-1 参数非法（不在枚举范围内，模式不变）。
 * 核心逻辑：校验取值 -> 取值变化时 s_mode=mode、s_idx=0、s_step_start_ms=当前时刻
 *           -> 调用 indicator_refresh() 立即输出第一拍。
 * 注意：模式未变化时只返回 0，不重置节拍，避免打断正在输出的节拍；
 *       换模式后第一拍必定完整输出（与原则"模式变化时序归零"一致）。
 * ------------------------------------------------------------------ */
int indicator_set_mode(IndicatorMode mode)
{
    if (mode != INDICATOR_MODE_STARTUP && mode != INDICATOR_MODE_NORMAL &&
        mode != INDICATOR_MODE_ALARM && mode != INDICATOR_MODE_ALARM_NET) {
        return -1;
    }
    if (mode == s_mode) {
        return 0;
    }

    s_mode = mode;
    s_idx = 0;
    s_step_start_ms = util_now_ms();

    indicator_refresh();
    return 0;
}

/* ------------------------------------------------------------------
 * indicator_get_mode —— 查询当前模式
 * 功能：返回指示灯当前显示模式。
 * 参数：无。
 * 返回值：IndicatorMode —— 上一次 indicator_set_mode/indicator_init 设置的模式。
 * 核心逻辑：直接返回静态变量 s_mode。
 * 注意：只是读一个 int，调用方（如命令行查询）不需要额外加锁。
 * ------------------------------------------------------------------ */
IndicatorMode indicator_get_mode(void)
{
    return s_mode;
}

/* ------------------------------------------------------------------
 * indicator_refresh —— 推进一个节拍并输出一次颜色
 * 功能：检查当前节拍是否到期，到期则切到下一拍，然后把当前拍的颜色输出到灯。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：
 *   1) 取当前模式的节拍表与节拍数；
 *   2) 若 now - 当前拍起始时刻 >= 本拍时长，则下标后移一拍（环形）并把
 *      拍起始时刻置为 now；
 *   3) 调用 drv_led_rgb_set() 输出该拍的 r/g/b（驱动内部按通道去重）。
 * 注意：节拍时长最小 50ms，INDICATOR_TICK_MS（10ms）轮询不会丢拍；
 *       所有节拍时长都大于 0，因此不会出现"原地死循环推进"。
 * ------------------------------------------------------------------ */
void indicator_refresh(void)
{
    const IndicatorStep *pat;
    uint64_t now;
    int n = 0;

    pat = indicator_pattern(s_mode, &n);
    now = util_now_ms();

    if (now - s_step_start_ms >= (uint64_t)pat[s_idx].ms) {
        s_idx = (s_idx + 1) % n;
        s_step_start_ms = now;
    }

    drv_led_rgb_set(pat[s_idx].r, pat[s_idx].g, pat[s_idx].b);
}

/* ------------------------------------------------------------------
 * indicator_thread —— 指示灯业务线程入口
 * 功能：每 INDICATOR_TICK_MS 读一次状态快照，按优先级选模式并推进节拍。
 * 参数：arg —— void *，未使用（pthread 传参占位）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：
 *   1) 取 g_sys_status 快照（加锁复制，锁内不做 I/O）；
 *   2) 上电不足 1.5s 或 !startup_done -> 启动；alarm_active -> 报警；
 *      !net_ok || !gps_ok -> 无网络或 GPS 无效；否则正常；
 *   3) 目标模式与当前不同则 indicator_set_mode()（内部归零游标并输出首拍），
 *      否则 indicator_refresh() 推进当前节拍；
 *   4) 休眠 INDICATOR_TICK_MS 后进入下一轮。
 * 注意：优先级判断顺序即优先级本身，不能调整；startup_done 由采集模块在首轮
 *       采样时置 1，因此上电后即使 1.5s 已过也会停在启动节拍直到采集完成。
 * ------------------------------------------------------------------ */
void *indicator_thread(void *arg)
{
    (void)arg;

    while (app_is_running()) {
        SysStatus s;
        IndicatorMode want;

        status_snapshot(&s);

        if (util_now_ms() - s_start_ms < (uint64_t)INDICATOR_STARTUP_MIN_MS ||
            !s.startup_done) {
            want = INDICATOR_MODE_STARTUP;
        } else if (s.alarm_active) {
            want = INDICATOR_MODE_ALARM;
        } else if (!s.net_ok || !s.gps_ok) {
            want = INDICATOR_MODE_ALARM_NET;
        } else {
            want = INDICATOR_MODE_NORMAL;
        }

        if (want != s_mode) {
            indicator_set_mode(want);
        } else {
            indicator_refresh();
        }

        util_sleep_ms((int)INDICATOR_TICK_MS);
    }

    return NULL;
}

/* ------------------------------------------------------------------
 * indicator_deinit —— 熄灭三色灯并释放驱动资源
 * 功能：把红/绿/蓝三路全部熄灭，然后关闭设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：drv_led_rgb_off() 强制三路熄灭，drv_led_rgb_deinit() 释放设备
 *           （驱动内部可能恢复内核 printk 参数）。
 * 注意：必须在指示灯线程 join 之后调用，避免线程在设备关闭后继续下发 ioctl。
 * ------------------------------------------------------------------ */
void indicator_deinit(void)
{
    drv_led_rgb_off();
    drv_led_rgb_deinit();

    s_mode = INDICATOR_MODE_STARTUP;
    s_idx = 0;
}
