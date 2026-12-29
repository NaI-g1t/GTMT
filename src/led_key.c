/* led_key.c - 按键翻页 + 8 位数码管显示（原 ui 模块）
 *
 * 对应原实现 geosample-terminal/src/ui.c，行为逐条搬运：
 *  1) 数码管只支持数字/小数点/负号，显示格式统一为
 *     "页号(2 位) + 右对齐 6 位数值"，共 8 位；
 *     页号对照（控制台回显时给出中文标签）：
 *       01 样品箱温度  02 温度上限  03 温度下限  04 样品箱门  05 风扇
 *       06 蜂鸣器      07 报警状态  08 GPS 定位  09 4G 网络    10 累计里程
 *  2) 按前翻/后翻键：数码管立即刷新，同时在控制台回显"第几页/数据类型/
 *     数据值/原始显示串"；
 *  3) 连续 g_cfg.ui_idle_sec 秒（默认 10s）无按键 -> 退出手动模式回到第 1 页，
 *     之后按 g_cfg.ui_cycle_sec 秒（默认 3s）自动轮播，轮播期间不打印控制台；
 *  4) 当前页每 LED_KEY_LIVE_MS（100ms）静默刷新数值（不打印），
 *     保证采集线程新采到的温度能及时反映在显示上。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "led_key.h"

#include "config.h"
#include "driver/drv_key.h"
#include "driver/drv_led_num.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

/* 一页显示内容：数码管串 + 控制台回显用的中文标签与数据值。 */
typedef struct {
    char seg[16];               /* 8 位：2 位页号 + 6 位数值 */
    char label[32];             /* 控制台：数据类型（中文） */
    char value[64];             /* 控制台：数据值（带单位/含义） */
} LedKeyPage;

/* ------------------------------------------------------------------
 * 本模块的显示状态（正常情况只有按键线程读写）
 * ------------------------------------------------------------------ */

/* 当前页下标 0..LED_KEY_PAGE_COUNT-1。 */
static int s_cur = 0;

/* 显示模式：0 缺省轮播，1 手动翻页（有按键操作）。 */
static int s_manual = 0;

/* 是否还没显示过首屏：1 未显示（首轮 tick 显示第 1 页且不打印），0 已显示。 */
static int s_first = 1;

/* 最近一次按键时刻（单调毫秒），手动模式下用于 10s 静默超时判定。 */
static uint64_t s_last_key_ms = 0;

/* 轮播中本页开始的时刻（单调毫秒）。 */
static uint64_t s_last_cycle_ms = 0;

/* 最近一次刷新数码管的时刻（单调毫秒），用于 100ms 静默刷新。 */
static uint64_t s_last_render_ms = 0;

/* ------------------------------------------------------------------
 * set_page —— 组装一页显示内容
 * 功能：把页号、数值串与中文标签/数据值填进一页结构。
 * 参数：p          —— LedKeyPage *，输出页，调用方保证非 NULL；
 *       no         —— int，页号（1 开始）；
 *       label      —— const char *，中文数据类型，例如 "样品箱温度"；
 *       seg_val    —— const char *，数值显示串，例如 "12.50"；
 *       console_val—— const char *，控制台数据值，例如 "12.50 ℃ [正常]"。
 * 返回值：无。
 * 核心逻辑：先整体清零，按"小数点不占数码管位"计算数值区字符宽度
 *           （6 + 数值串中小数点个数），再拼出"2 位页号 + 右对齐 6 位数值"
 *           共 8 位数码管位的显示串；标签与数据值各自按缓冲区截断复制。
 * 注意：驱动层 '.' 只点亮前一位 dp、不占位，因此这里多留出小数点本身的
 *       字符宽度，避免含小数点的页（01/02/03/10）末尾空出一位数码管。
 * ------------------------------------------------------------------ */
static void set_page(LedKeyPage *p, int no, const char *label,
                     const char *seg_val, const char *console_val)
{
    int dots = 0;
    int width;
    const char *s;

    for (s = seg_val; *s != '\0'; s++) {
        if (*s == '.') {
            dots++;
        }
    }
    width = 6 + dots;
    memset(p, 0, sizeof(*p));
    snprintf(p->seg, sizeof(p->seg), "%02d%*.*s", no, width, width, seg_val);
    snprintf(p->label, sizeof(p->label), "%s", label);
    snprintf(p->value, sizeof(p->value), "%s", console_val);
}

/* ------------------------------------------------------------------
 * build_pages —— 依据当前快照生成 10 页显示内容
 * 功能：把共享状态映射成固定 10 页的数码管串与控制台文案。
 * 参数：s  —— const SysStatus *，状态快照（由 show_page 取好后传入）；
 *       pg —— LedKeyPage *，输出数组，至少 LED_KEY_PAGE_COUNT 个元素。
 * 返回值：int —— 生成的页数，恒为 LED_KEY_PAGE_COUNT（10）。
 * 核心逻辑：按页号顺序逐页填值：
 *   01 温度（无效显示 "--.--"）02 上限 03 下限 04 门 05 风扇 06 蜂鸣器
 *   07 报警状态 08 GPS 09 4G 网络 10 累计里程（mileage_dm/10.0，保留 1 位小数）。
 * 注意：
 *   - 温度用 temp_to_str 格式化（1/100℃ -> "12.50"），里程用 "%.1f"；
 *   - 风扇页在温度越界时附加"[温度越界联动]"说明，与原文案一致；
 *   - 所有缓冲都是固定大小，不使用变长数组。
 * ------------------------------------------------------------------ */
static int build_pages(const SysStatus *s, LedKeyPage *pg)
{
    char v[32];
    char vt[40];
    char t[16];
    char up[16];
    char lo[16];
    int n = 0;

    /* 01 样品箱温度 */
    if (s->temp_valid) {
        char valtext[64];

        temp_to_str(s->temp_centi, t, sizeof(t));
        snprintf(v, sizeof(v), "%s", t);
        snprintf(valtext, sizeof(valtext), "%s ℃ [%s]", t,
                 s->temp_alarm ? (s->temp_high ? "超上限报警" : "超下限报警") : "正常");
        set_page(&pg[n], n + 1, "样品箱温度", v, valtext);
    } else {
        set_page(&pg[n], n + 1, "样品箱温度", "--.--", "无效(未采集到温度)");
    }
    n++;

    /* 02 温度上限 */
    temp_to_str(s->temp_upper, up, sizeof(up));
    snprintf(vt, sizeof(vt), "%s ℃", up);
    set_page(&pg[n], n + 1, "温度上限", up, vt);
    n++;

    /* 03 温度下限 */
    temp_to_str(s->temp_lower, lo, sizeof(lo));
    snprintf(vt, sizeof(vt), "%s ℃", lo);
    set_page(&pg[n], n + 1, "温度下限", lo, vt);
    n++;

    /* 04 样品箱门（光电开关） */
    set_page(&pg[n], n + 1, "样品箱门", s->door_open ? "1" : "0",
             s->door_open ? "开 (1)" : "关 (0)");
    n++;

    /* 05 风扇 */
    set_page(&pg[n], n + 1, "风扇", s->fan_on ? "1" : "0",
             s->fan_on ? (s->temp_alarm ? "开 (1) [温度越界联动]" : "开 (1)") : "关 (0)");
    n++;

    /* 06 蜂鸣器 */
    set_page(&pg[n], n + 1, "蜂鸣器", s->buzzer_on ? "1" : "0",
             s->buzzer_on ? "报警 (1)" : "停止 (0)");
    n++;

    /* 07 报警状态 */
    set_page(&pg[n], n + 1, "报警状态", s->alarm_active ? "1" : "0",
             s->alarm_active ? "报警中 (1)" : "正常 (0)");
    n++;

    /* 08 GPS 定位 */
    set_page(&pg[n], n + 1, "GPS定位", s->gps_ok ? "1" : "0",
             s->gps_ok ? "有效 (1)" : "无效 (0)");
    n++;

    /* 09 4G 网络 */
    set_page(&pg[n], n + 1, "4G网络", s->net_ok ? "1" : "0",
             s->net_ok ? "在线 (1)" : "离线 (0)");
    n++;

    /* 10 累计里程（mileage_dm 为 0.1km，换成 km 保留 1 位小数） */
    snprintf(v, sizeof(v), "%.1f", (double)s->mileage_dm / 10.0);
    {
        char vv[48];

        snprintf(vv, sizeof(vv), "%s km", v);
        set_page(&pg[n], n + 1, "累计里程", v, vv);
    }
    n++;

    return n;
}

/* ------------------------------------------------------------------
 * show_page —— 刷新数码管（可选控制台回显）
 * 功能：取一次状态快照，生成 10 页内容并把第 idx 页输出到数码管。
 * 参数：idx  —— int，页下标 0..LED_KEY_PAGE_COUNT-1，越界时按第 1 页处理；
 *       echo —— int，1 表示同时在控制台回显（手动翻页），0 表示静默刷新。
 * 返回值：无。
 * 核心逻辑：status_snapshot() 取快照 -> build_pages() 组装 ->
 *           下标纠偏 -> drv_led_num_show(seg) 输出 ->
 *           echo 为真时输出 "[数码管] 第 xx/yy 页 ..." 日志。
 * 注意：回显格式与原实现逐字一致；日志在快照之后、锁外输出。
 * ------------------------------------------------------------------ */
static void show_page(int idx, int echo)
{
    SysStatus s;
    LedKeyPage pg[LED_KEY_PAGE_COUNT];
    int n;

    status_snapshot(&s);
    n = build_pages(&s, pg);
    if (idx < 0 || idx >= n) {
        idx = 0;
    }
    drv_led_num_show(pg[idx].seg);
    if (echo) {
        log_line("[数码管] 第 %02d/%02d 页  %s: %s  | 显示 \"%s\"",
                 idx + 1, n, pg[idx].label, pg[idx].value, pg[idx].seg);
    }
}

/* ------------------------------------------------------------------
 * led_key_init —— 初始化按键与数码管业务
 * 功能：初始化数码管（并清屏）与按键驱动，把显示状态复位到第 1 页轮播态。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 数码管驱动不可用（显示这一必要输出失效）。
 * 核心逻辑：
 *   1) drv_led_num_init() 复用 I2C 总线并清屏，失败直接返回 -1；
 *   2) drv_key_init() 失败只告警并继续：按键缺失时 drv_key_scan() 恒返回
 *      DRV_KEY_NONE，显示仍可自动轮播，不因此阻塞整体启动；
 *   3) s_cur=0、s_manual=0、s_first=1，三个计时基准取当前单调时刻。
 * 注意：首屏由第一次 led_key_tick() 输出（与原则"上电先进入缺省轮播、
 *       显示第 1 页且不打印"一致）。
 * ------------------------------------------------------------------ */
int led_key_init(void)
{
    uint64_t now;

    if (drv_led_num_init() != 0) {
        log_line("[数码管] 数码管驱动初始化失败，显示输出不可用");
    }
    drv_led_num_clear();

    if (drv_key_init() != 0) {
        log_line("[数码管] 按键驱动初始化失败，仅保留自动轮播显示");
    }

    now = util_now_ms();
    s_cur = 0;
    s_manual = 0;
    s_first = 1;
    s_last_key_ms = now;
    s_last_cycle_ms = now;
    s_last_render_ms = 0;
    return 0;
}

/* ------------------------------------------------------------------
 * led_key_handle_key —— 处理一次按键事件
 * 功能：前翻/后翻切换页面，进入手动模式并立即刷新 + 控制台回显。
 * 参数：key —— uint8_t，drv_key_scan() 返回的键码，0 表示无按键。
 * 返回值：无。
 * 核心逻辑：
 *   1) NEXT_CODE -> 页号后翻（+1，环形）；
 *      PREV_CODE -> 页号前翻（-1，环形）；其它键码直接忽略；
 *   2) 置手动模式、刷新按键/轮播/渲染三个计时基准、清首屏标志；
 *   3) show_page(cur, 1) 输出数码管并回显控制台。
 * 注意：翻页后计时全部重置，因此"10 秒静默"从本次按键重新开始；
 *       忽略其它键码时不做任何状态改动，也不会打断正在进行的轮播计时。
 * ------------------------------------------------------------------ */
void led_key_handle_key(uint8_t key)
{
    uint64_t now;

    if (key == DRV_KEY_NEXT_CODE) {
        s_cur = (s_cur + 1) % LED_KEY_PAGE_COUNT;              /* 后翻（B 键） */
    } else if (key == DRV_KEY_PREV_CODE) {
        s_cur = (s_cur + LED_KEY_PAGE_COUNT - 1) % LED_KEY_PAGE_COUNT; /* 前翻 */
    } else {
        return;                                                /* 其它键不处理 */
    }

    now = util_now_ms();
    s_manual = 1;
    s_last_key_ms = now;
    s_last_cycle_ms = now;
    s_last_render_ms = now;
    s_first = 0;
    show_page(s_cur, 1);
}

/* ------------------------------------------------------------------
 * led_key_tick —— 推进显示逻辑
 * 功能：处理首屏显示、手动模式静默超时、自动轮播换页与当前页静默刷新。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑（三个互斥分支，顺序与原实现一致）：
 *   1) 首屏未显示：显示当前页（不打印），重置轮播/渲染计时，清首屏标志；
 *   2) 手动模式：距上次按键 >= g_cfg.ui_idle_sec 秒则退出手动、回到第 1 页并
 *      显示（不打印）；否则每 LED_KEY_LIVE_MS 静默刷新一次当前页；
 *   3) 轮播模式：每 g_cfg.ui_cycle_sec 秒换下一页并显示（不打印），
 *      同一页内每 LED_KEY_LIVE_MS 静默刷新一次。
 * 注意：g_cfg 只在启动阶段装载，运行期不变，因此每拍直接读取配置即可；
 *       所有输出都是 echo=0（轮播与静默刷新都不打扰控制台）。
 * ------------------------------------------------------------------ */
void led_key_tick(void)
{
    uint64_t now = util_now_ms();
    uint64_t idle_ms = (uint64_t)g_cfg.ui_idle_sec * 1000u;   /* 默认 10000 ms */
    uint64_t cycle_ms = (uint64_t)g_cfg.ui_cycle_sec * 1000u; /* 默认 3000 ms */

    if (s_first) {
        /* 上电后先进入缺省轮播，显示第 1 页（不输出到控制台） */
        show_page(s_cur, 0);
        s_last_cycle_ms = now;
        s_last_render_ms = now;
        s_first = 0;
    } else if (s_manual) {
        /* 手动模式下无按键超时 -> 退出手动，回到第 1 页进入缺省轮播 */
        if (now - s_last_key_ms >= idle_ms) {
            s_manual = 0;
            s_cur = 0;
            s_last_cycle_ms = now;
            s_last_render_ms = now;
            show_page(s_cur, 0);
        } else if (now - s_last_render_ms >= (uint64_t)LED_KEY_LIVE_MS) {
            /* 停留某页时静默刷新数值（采集线程可能刚采到温度），不打印 */
            show_page(s_cur, 0);
            s_last_render_ms = now;
        }
    } else {
        /* 缺省轮播：每页 g_cfg.ui_cycle_sec 秒，不向控制台输出 */
        if (now - s_last_cycle_ms >= cycle_ms) {
            s_cur = (s_cur + 1) % LED_KEY_PAGE_COUNT;
            s_last_cycle_ms = now;
            show_page(s_cur, 0);
            s_last_render_ms = now;
        } else if (now - s_last_render_ms >= (uint64_t)LED_KEY_LIVE_MS) {
            /* 同一页内静默刷新，保证上电首屏/温度变化能及时反映 */
            show_page(s_cur, 0);
            s_last_render_ms = now;
        }
    }
}

/* ------------------------------------------------------------------
 * led_key_thread —— 按键与显示业务线程入口
 * 功能：每 LED_KEY_TICK_MS 扫描一次按键，处理翻页并推进显示逻辑。
 * 参数：arg —— void *，未使用（pthread 传参占位）。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：while (app_is_running())：drv_key_scan() 取键码；非 0 则交给
 *           led_key_handle_key()；随后 led_key_tick() 推进计时/轮播/静默刷新；
 *           最后休眠 LED_KEY_TICK_MS（20ms）。
 * 注意：按下翻页键的那一拍先把三个计时基准置为"现在"，因此紧随其后的
 *       led_key_tick() 不会立刻换页或重复刷新，等价于原实现"按键当拍只处理
 *       按键、不进入轮播分支"的写法。
 * ------------------------------------------------------------------ */
void *led_key_thread(void *arg)
{
    (void)arg;

    while (app_is_running()) {
        int key = drv_key_scan();

        if (key != DRV_KEY_NONE) {
            led_key_handle_key((uint8_t)key);
        }
        led_key_tick();

        util_sleep_ms((int)LED_KEY_TICK_MS);
    }

    return NULL;
}

/* ------------------------------------------------------------------
 * led_key_deinit —— 清屏并释放按键/数码管资源
 * 功能：数码管清屏后关闭数码管与按键设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：drv_led_num_clear() -> drv_led_num_deinit() -> drv_key_deinit()。
 * 注意：必须在按键线程 join 之后调用，避免线程在设备关闭后继续访问；
 *       清屏放在释放之前，保证退出后数码管不残留最后一页数值。
 * ------------------------------------------------------------------ */
void led_key_deinit(void)
{
    drv_led_num_clear();
    drv_led_num_deinit();
    drv_key_deinit();

    s_first = 1;
    s_manual = 0;
    s_cur = 0;
}
