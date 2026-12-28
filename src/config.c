/* config.c - 运行配置：默认值、config.ini 装载、运行期设置覆盖、路径拼接
 *
 * 配置只在启动阶段读写一次：config_load() 建立 g_cfg，随后
 * config_apply_settings() 用平台下发的运行期设置（settings.txt）覆盖阈值与电话。
 * 运行期间需要变化的值一律写入 g_sys_status，不再回改 g_cfg。
 */
#include "config.h"

#include <stdio.h>
#include <string.h>

#include "store.h"
#include "util.h"

AppConfig g_cfg;

/* 未显式配置 phone_bcd 的标记：此时手机号 BCD 默认与终端 ID 相同。 */
static int s_phone_bcd_given = 0;

/* 首次启动时写出的默认配置文件内容。
 * 说明：注释行以 # 开头；temp_upper_c/temp_lower_c 使用摄氏度小数书写，
 *       装载时由 temp_parse 转成 1/100℃ 整数。 */
static const char k_default_ini[] =
    "# 地质样品运输监控终端 运行配置\n"
    "# 修改后重启终端生效; 温度上下限运行中以平台 0x8819 下发为准\n"
    "# 平台登记信息: phone_bcd=终端手机号BCD(12位, 11位手机号前补0); terminal_bcd=终端ID(12位)\n"
    "# 只写 terminal_bcd 时, 手机号默认与它相同\r\n"
    "server_ip=" CONFIG_DEFAULT_SERVER_IP "\n"
    "server_port=15343\n"
    "report_interval=10\n"
    "heartbeat_interval=30\n"
    "record_interval=5\n"
    "door_hint_sec=10\n"
    "ui_idle_sec=10\n"
    "ui_cycle_sec=3\n"
    "offline_max=2000\n"
    "temp_upper_c=32.00\n"
    "temp_lower_c=-6.00\n"
    "phone=15232258061\n"
    "terminal_bcd=000000000103\n";

/* 功能：恢复出厂默认配置。
 * 参数：无。
 * 返回值：无。
 * 逻辑：整体清零后逐项填写默认值，并清掉"手机号 BCD 显式配置"标记。
 * 注意：调用后 g_cfg.data_dir 固定为 "data"，平台地址取 config.h 的默认宏。 */
void config_set_defaults(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.data_dir, sizeof(g_cfg.data_dir), "%s", CONFIG_DEFAULT_DATA_DIR);
    snprintf(g_cfg.server_ip, sizeof(g_cfg.server_ip), "%s", CONFIG_DEFAULT_SERVER_IP);
    g_cfg.server_port        = CONFIG_DEFAULT_SERVER_PORT;
    g_cfg.report_interval    = 10;      /* 位置上报周期：10 秒 */
    g_cfg.heartbeat_interval = 30;      /* 心跳周期：30 秒 */
    g_cfg.record_interval    = 5;       /* 本地记录采样：5 秒 */
    g_cfg.door_hint_sec      = 10;      /* 箱门持续开启 10 秒触发本机开门超时报警 */
    g_cfg.ui_idle_sec        = 10;      /* 无按键 10 秒进入自动轮播 */
    g_cfg.ui_cycle_sec       = 3;       /* 轮播每页停留 3 秒 */
    g_cfg.offline_max        = 2000;    /* 离线缓存最多 2000 帧 */
    g_cfg.temp_upper         = 3200;    /* 32.00 ℃ */
    g_cfg.temp_lower         = -600;    /* -6.00 ℃ */
    snprintf(g_cfg.phone, sizeof(g_cfg.phone), "15232258061");
    snprintf(g_cfg.phone_bcd, sizeof(g_cfg.phone_bcd), "015232258061");
    snprintf(g_cfg.term_bcd, sizeof(g_cfg.term_bcd), "000000000103");
    s_phone_bcd_given = 0;
}

/* 功能：把一个 key=value 配置项应用到 g_cfg。
 * 参数：key —— 键名（已去空白）；val —— 值（已去空白）。
 * 返回值：无。
 * 逻辑：逐项比对键名，数值型先做严格整数/温度解析，再做范围校验，
 *       任何越界或格式错误的值都被忽略（保持默认值）。
 * 注意：terminal_bcd 与 phone_bcd 都要求 12 位；只配置 terminal_bcd 时
 *       手机号 BCD 跟随终端 ID，这是协议里两者默认一致的约定。 */
static void config_apply_kv(const char *key, const char *val)
{
    int v;

    if (!strcmp(key, "server_ip")) {
        snprintf(g_cfg.server_ip, sizeof(g_cfg.server_ip), "%s", val);
    } else if (!strcmp(key, "server_port")) {
        if (parse_int_strict(val, &v) && v > 0 && v < 65536) g_cfg.server_port = v;
    } else if (!strcmp(key, "report_interval")) {
        if (parse_int_strict(val, &v) && v >= 1 && v <= 3600) g_cfg.report_interval = v;
    } else if (!strcmp(key, "heartbeat_interval")) {
        if (parse_int_strict(val, &v) && v >= 5 && v <= 3600) g_cfg.heartbeat_interval = v;
    } else if (!strcmp(key, "record_interval")) {
        if (parse_int_strict(val, &v) && v >= 1 && v <= 3600) g_cfg.record_interval = v;
    } else if (!strcmp(key, "door_hint_sec")) {
        if (parse_int_strict(val, &v) && v >= 0 && v <= 3600) g_cfg.door_hint_sec = v;
    } else if (!strcmp(key, "ui_idle_sec")) {
        if (parse_int_strict(val, &v) && v >= 3 && v <= 600) g_cfg.ui_idle_sec = v;
    } else if (!strcmp(key, "ui_cycle_sec")) {
        if (parse_int_strict(val, &v) && v >= 1 && v <= 60) g_cfg.ui_cycle_sec = v;
    } else if (!strcmp(key, "offline_max")) {
        if (parse_int_strict(val, &v) && v >= 10 && v <= 100000) g_cfg.offline_max = v;
    } else if (!strcmp(key, "temp_upper_c")) {
        if (temp_parse(val, &v)) g_cfg.temp_upper = v;
    } else if (!strcmp(key, "temp_lower_c")) {
        if (temp_parse(val, &v)) g_cfg.temp_lower = v;
    } else if (!strcmp(key, "phone")) {
        snprintf(g_cfg.phone, sizeof(g_cfg.phone), "%s", val);
    } else if (!strcmp(key, "phone_bcd")) {
        if (strlen(val) == 12) {
            snprintf(g_cfg.phone_bcd, sizeof(g_cfg.phone_bcd), "%s", val);
            s_phone_bcd_given = 1;
        }
    } else if (!strcmp(key, "terminal_bcd")) {
        if (strlen(val) == 12) {
            snprintf(g_cfg.term_bcd, sizeof(g_cfg.term_bcd), "%s", val);
            if (!s_phone_bcd_given) {
                snprintf(g_cfg.phone_bcd, sizeof(g_cfg.phone_bcd), "%s", val);
            }
        }
    }
}

/* 功能：在数据目录内拼出完整路径。
 * 参数：name —— 相对文件名；out/sz —— 输出缓冲区与长度。
 * 返回值：无。
 * 逻辑：数据目录末尾已有 '/' 或 '\\' 时直接拼接，否则补一个 '/'。
 * 注意：不做任何文件系统访问，纯粹字符串操作；out 为 NULL 时直接返回。 */
void config_path(const char *name, char *out, size_t sz)
{
    size_t n;

    if (!out || sz == 0) {
        return;
    }
    n = strlen(g_cfg.data_dir);
    if (n > 0 && (g_cfg.data_dir[n - 1] == '/' || g_cfg.data_dir[n - 1] == '\\')) {
        snprintf(out, sz, "%s%s", g_cfg.data_dir, name);
    } else {
        snprintf(out, sz, "%s/%s", g_cfg.data_dir, name);
    }
}

/* 功能：装载运行配置。
 * 参数：data_dir      —— 数据目录，NULL 或空串表示用默认值；
 *       host_override —— 命令行 --host 覆盖值，NULL 表示不覆盖；
 *       port_override —— 命令行 --port 覆盖值，<=0 表示不覆盖。
 * 返回值：int —— 1 成功；0 失败（数据目录无法创建）。
 * 逻辑：
 *   1) 先置默认值，再套用 data_dir 并去掉末尾多余分隔符；
 *   2) ensure_dir 创建数据目录（失败即返回 0）；
 *   3) config.ini 不存在时写出默认文件，然后逐行解析 key=value；
 *   4) 应用命令行覆盖；
 *   5) 校验温度上下限，非法则回退到 -6.00~32.00℃。
 * 注意：解析时忽略空行与 # 注释行，没有 '=' 的行直接跳过；
 *       所有非法值都被静默忽略而不报错，保证坏配置不会导致终端无法启动。 */
int config_load(const char *data_dir, const char *host_override, int port_override)
{
    char path[600];
    char line[512];
    FILE *fp;

    config_set_defaults();

    if (data_dir && *data_dir) {
        snprintf(g_cfg.data_dir, sizeof(g_cfg.data_dir), "%s", data_dir);
    }
    str_trim(g_cfg.data_dir);

    /* 去掉末尾多余分隔符，但保留根目录 "/" 这种情况 */
    {
        size_t n = strlen(g_cfg.data_dir);
        while (n > 1 && (g_cfg.data_dir[n - 1] == '/' || g_cfg.data_dir[n - 1] == '\\')) {
            g_cfg.data_dir[--n] = '\0';
        }
    }

    if (!ensure_dir(g_cfg.data_dir)) {
        fprintf(stderr, "无法创建数据目录: %s\n", g_cfg.data_dir);
        return 0;
    }

    config_path(CONFIG_FILE_NAME, path, sizeof(path));
    if (!file_exists(path)) {
        write_file_atomic(path, k_default_ini);
        log_line("[配置] 未找到 %s，已生成默认配置", path);
    }

    fp = fopen(path, "rb");
    if (fp) {
        int first = 1;

        while (read_line_strip(fp, line, sizeof(line), &first)) {
            char *eq;
            char *key;
            char *val;

            str_trim(line);
            if (line[0] == '#' || line[0] == '\0') {
                continue;
            }
            eq = strchr(line, '=');
            if (!eq) {
                continue;
            }
            *eq = '\0';
            key = line;
            val = eq + 1;
            str_trim(key);
            str_trim(val);
            config_apply_kv(key, val);
        }
        fclose(fp);
    }

    /* 命令行优先级最高 */
    if (host_override && *host_override) {
        snprintf(g_cfg.server_ip, sizeof(g_cfg.server_ip), "%s", host_override);
    }
    if (port_override > 0 && port_override < 65536) {
        g_cfg.server_port = port_override;
    }

    if (g_cfg.temp_lower >= g_cfg.temp_upper) {
        log_line("[配置] 温度上下限非法(下限>=上限)，已恢复默认 -6.00~32.00℃");
        g_cfg.temp_lower = -600;
        g_cfg.temp_upper = 3200;
    }

    return 1;
}

/* 功能：用运行期设置（settings.txt）覆盖阈值与报警电话。
 * 参数：无（直接修改 g_cfg）。
 * 返回值：无。
 * 逻辑：store_settings_load 返回位掩码（bit0 上限、bit1 下限、bit2 电话），
 *       按位把存在的项覆盖到 g_cfg。
 * 注意：平台 0x8813/0x8819 下发后写入 settings.txt，优先级高于 config.ini，
 *       因此必须在 config_load 之后调用；文件不存在时保持原配置。 */
void config_apply_settings(void)
{
    int upper = 0;
    int lower = 0;
    char phone[13];
    int mask;

    phone[0] = '\0';
    mask = store_settings_load(&upper, &lower, phone, sizeof(phone));
    if (mask == 0) {
        return;
    }

    if ((mask & 1) && upper != 0) {
        g_cfg.temp_upper = upper;
    }
    if ((mask & 2) && lower != 0) {
        g_cfg.temp_lower = lower;
    }
    if ((mask & 4) && phone[0]) {
        snprintf(g_cfg.phone, sizeof(g_cfg.phone), "%s", phone);
    }
    if (g_cfg.temp_lower >= g_cfg.temp_upper) {
        log_line("[配置] settings.txt 中的温度上下限非法，已恢复默认 -6.00~32.00℃");
        g_cfg.temp_lower = -600;
        g_cfg.temp_upper = 3200;
    }
}
