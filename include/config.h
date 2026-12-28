#ifndef GTMT_CONFIG_H
#define GTMT_CONFIG_H

#include <stddef.h>

/* =====================================================================
 * 运行配置：默认值、config.ini 装载、数据目录路径拼接
 * 配置只在启动阶段读写一次，运行期需要修改的值请写入 g_sys_status。
 * ===================================================================== */

/* 配置文件名（位于数据目录内）。 */
#define CONFIG_FILE_NAME        "config.ini"

/* 默认数据目录（相对当前工作目录）。 */
#define CONFIG_DEFAULT_DATA_DIR "data"

/* 平台默认地址，可被 config.ini 与命令行 --host/--port 覆盖。 */
#define CONFIG_DEFAULT_SERVER_IP   "120.27.12.200"
#define CONFIG_DEFAULT_SERVER_PORT 15343

/* 运行配置，字段含义与默认值见 config_set_defaults()。 */
typedef struct {
    char data_dir[256];         /* 数据目录，例如 "data" */
    char server_ip[64];         /* 平台 IP 或域名 */
    int  server_port;           /* 平台端口 */
    int  report_interval;       /* 位置上报周期（秒） */
    int  heartbeat_interval;    /* 心跳周期（秒） */
    int  record_interval;       /* 本地运输记录采样周期（秒） */
    int  door_hint_sec;         /* 箱门持续开启超时报警阈值（秒），0 表示不触发本机报警 */
    int  ui_idle_sec;           /* 无按键自动进入轮播的等待时间（秒） */
    int  ui_cycle_sec;          /* 轮播每页停留时间（秒） */
    int  offline_max;           /* 离线缓存最大帧数 */
    int  temp_upper;            /* 默认温度上限，1/100℃ */
    int  temp_lower;            /* 默认温度下限，1/100℃ */
    char phone[13];             /* 报警电话号码（11 位数字） */
    char phone_bcd[13];         /* 终端手机号 BCD 文本（12 位） */
    char term_bcd[13];          /* 终端 ID BCD 文本（12 位） */
} AppConfig;

extern AppConfig g_cfg;

/* 恢复全部配置为出厂默认值，并清空"手机号 BCD 是否显式配置"标记。
 * 参数：无。
 * 返回值：无。
 * 说明：调用后 g_cfg.data_dir 为 "data"，平台地址取自 include/board_conf.h。 */
void config_set_defaults(void);

/* 装载运行配置。
 * 参数：data_dir      —— 数据目录；NULL 或空串表示使用默认 "data"。
 *       host_override —— 命令行 --host 覆盖平台 IP；NULL 表示不覆盖。
 *       port_override —— 命令行 --port 覆盖平台端口；<=0 表示不覆盖。
 * 返回值：int —— 1 成功；0 失败（数据目录无法创建）。
 * 核心逻辑：
 *   1) 先置默认值，再拼装并创建数据目录（去掉末尾多余分隔符）。
 *   2) 数据目录内不存在 config.ini 时写出带注释的默认配置文件。
 *   3) 逐行解析 key=value，忽略空行与 # 注释，非法值保持默认。
 *   4) 最后应用命令行覆盖，并校验温度上下限的合法性。
 * 注意：温度下限必须严格小于上限，否则恢复为默认 -6.00~32.00℃。 */
int  config_load(const char *data_dir, const char *host_override, int port_override);

/* 在数据目录内拼出完整路径。
 * 参数：name —— 相对文件名，例如 "config.ini"；
 *       out  —— 输出缓冲区；sz —— 缓冲区长度。
 * 返回值：无。结果形如 "data/config.ini"，数据目录自带分隔符时不重复添加。 */
void config_path(const char *name, char *out, size_t sz);

/* 读取 settings.txt 中的运行期阈值/电话并覆盖配置。
 * 该文件由平台下发（0x8813/0x8819）后写入，优先级高于 config.ini。
 * 参数：无（直接修改 g_cfg）。
 * 返回值：无。文件不存在时保持 config.ini 的值。 */
void config_apply_settings(void);

#endif /* GTMT_CONFIG_H */
