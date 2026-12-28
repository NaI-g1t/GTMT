/* drv_gps.c - GPS 定位驱动（EC20 模块，NMEA GGA）
 *
 * 职责：把 EC20 的定位能力封装成"最近一次有效定位"缓存：
 *         - 数据口 /dev/ttyUSB1 配成 115200 原始模式，逐字节读 NMEA；
 *         - AT 口 /dev/ttyUSB2 发 AT+QGPS=1 开启定位（否则没有 NMEA 输出）；
 *         - 解析 $GNGGA/$GPGGA，质量字段为 0 视为无效；
 *         - 缓存最近一次有效定位，超过 BOARD_GPS_FIX_TIMEOUT_MS 视为过期；
 *         - 超过 BOARD_GPS_AT_RETRY_MS 仍无定位时重发 AT+QGPS=1。
 * 对应实现：geosample-terminal/src/hal_board.c 的 nmea_parse_gga()、
 *           hal_gps_at_send() 与 hal_gps_read()。
 * 环境依赖：Linux/ARM，两个串口字符设备与 termios；日志用 util.h 的
 *           log_line()。只依赖自身头文件、board_conf.h、util.h 与系统头，
 *           不引用任何业务头文件。
 */

#include "driver/drv_gps.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* 单条 NMEA 语句缓冲长度：GGA 语句一般不超过 82 字节，256 足够余量。 */
#define GPS_LINE_SZ         256

/* GGA 语句最多拆分的字段数：标准 GGA 有 14 个字段，留一点余量。 */
#define GPS_MAX_FIELDS      16

/* 数据口（NMEA）句柄，-1 表示未初始化或已释放。 */
static int s_fd_data = -1;

/* AT 口句柄，-1 表示未初始化或已释放。 */
static int s_fd_at = -1;

/* 最近一次有效定位缓存。 */
static GpsFix s_fix;

/* 最近一次有效定位的时间戳（util_now_ms），配合 s_fix_valid 使用。 */
static uint64_t s_fix_ms = 0;

/* 缓存是否已有有效定位：1 有，0 无。 */
static int s_fix_valid = 0;

/* 最近一次发送 AT+QGPS=1 的时间戳（util_now_ms）。 */
static uint64_t s_at_ms = 0;

/* 正在拼接的 NMEA 语句缓冲与已用长度。 */
static char s_line[GPS_LINE_SZ];
static int  s_line_len = 0;

/* 功能：解析一条 NMEA GGA 语句，输出定位结果。
 * 参数：const char *line —— 已去掉换行的整条语句（含 '$' 与校验和）；
 *       GpsFix *out —— 输出参数，解析成功时写入纬度/经度/海拔/卫星数。
 * 返回值：int —— 1 解析成功且定位有效；0 不是 GGA 语句、字段不足或质量字段为 0。
 * 核心逻辑：先用 strstr 确认是 $GNGGA/$GPGGA，再就地按逗号切分成最多 16 个字段；
 *           字段数不足 12 直接判无效；f[6] 为定位质量，0 表示无效；
 *           f[7] 为卫星数；f[2]/f[4] 为 ddmm.mmmm/dddmm.mmmm 形式，
 *           按 "度 = 整数部分，分 = 小数部分/60" 换算成十进制度，
 *           纬度为 'S'、经度为 'W' 时取负；f[9] 为海拔米数，四舍五入成整数。
 *           速度与方向 GGA 里没有，固定写 0（与原实现一致）。
 * 注意事项：切分依赖把语句复制到本地 buf，不修改调用方的缓冲；
 *           空字符串字段（如 f[2][0]=='\0'）视为无定位；字段数组容量上限
 *           16，超出部分被丢弃且不影响使用（GGA 有效字段都在前 14 个内）。
 */
static int nmea_parse_gga(const char *line, GpsFix *out)
{
    char buf[GPS_LINE_SZ];
    char *f[GPS_MAX_FIELDS];
    int nf = 0;
    double lat;
    double lon;
    double alt;
    char ns;
    char ew;
    int sat;

    if (!strstr(line, "$GNGGA") && !strstr(line, "$GPGGA")) {
        return 0;
    }
    snprintf(buf, sizeof(buf), "%s", line);
    {
        char *p = buf;
        f[nf++] = p;
        while (*p && nf < GPS_MAX_FIELDS) {
            if (*p == ',') {
                *p = '\0';
                f[nf++] = p + 1;
            }
            p++;
        }
    }
    if (nf < 12) {
        return 0;
    }
    if (atoi(f[6]) == 0) {
        return 0;
    }
    sat = atoi(f[7]);
    if (!f[2][0] || !f[4][0]) {
        return 0;
    }
    {
        double v = atof(f[2]);
        int d = (int)(v / 100.0);
        lat = d + (v - d * 100.0) / 60.0;
        if (f[3][0] == 'S') {
            lat = -lat;
        }
        ns = f[3][0];
    }
    {
        double v = atof(f[4]);
        int d = (int)(v / 100.0);
        lon = d + (v - d * 100.0) / 60.0;
        if (f[5][0] == 'W') {
            lon = -lon;
        }
        ew = f[5][0];
    }
    alt = atof(f[9]);
    (void)ns;
    (void)ew;
    out->lat = lat;
    out->lon = lon;
    out->alt_m = (int)(alt + 0.5);
    out->speed_kph = 0.0;
    out->direction = 0;
    out->sats = sat;
    return 1;
}

/* 功能：把串口配置成 115200 原始模式（8N1、无流控、无回显）。
 * 参数：int fd —— 已打开的串口文件描述符。
 * 返回值：int —— 0 配置成功；-1 参数非法或 tcgetattr/tcsetattr 失败。
 * 核心逻辑：tcgetattr() 取当前属性，cfmakeraw() 关掉行规程的所有加工，
 *           再用 cfsetispeed/cfsetospeed 设为 B115200，最后 tcsetattr(TCSANOW)
 *           立即生效。
 * 注意事项：老工具链的 termios 可能不支持 cfmakeraw（部分 uClibc 版本），
 *           但目标镜像的 glibc 提供该函数，与原实现保持一致；失败时串口仍能
 *           打开，只是数据格式可能不对，由调用方按"设备可用"继续。
 */
static int gps_setup_raw(int fd)
{
    struct termios tio;

    if (fd < 0) {
        return -1;
    }
    if (tcgetattr(fd, &tio) != 0) {
        return -1;
    }
    cfmakeraw(&tio);
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        return -1;
    }
    return 0;
}

/* 功能：向 AT 口发送开启定位指令 AT+QGPS=1 并记录发送时刻。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：AT 口未打开则直接返回；否则用 write() 写出 BOARD_GPS_AT_CMD
 *           （含 \r\n），随后把 s_at_ms 更新为当前单调时间，作为下一次重发的
 *           计时基准。
 * 注意事项：写失败不重试、不记录日志（模块可能刚上电，重发机制会再兜底）；
 *           写出的字节数不检查，与原实现一致。
 */
static void gps_at_send(void)
{
    if (s_fd_at < 0) {
        return;
    }
    (void)!write(s_fd_at, BOARD_GPS_AT_CMD, strlen(BOARD_GPS_AT_CMD));
    s_at_ms = util_now_ms();
}

/* 功能：初始化 GPS 驱动：打开并配置两个串口，发送开启定位指令。
 * 参数：无。
 * 返回值：int —— 0 至少数据口可用（AT 口失败不影响返回，只是无法主动开启
 *         定位且没有重发能力）；-1 数据口 /dev/ttyUSB1 打开失败。
 * 核心逻辑：数据口按 O_RDONLY | O_NOCTTY | O_NONBLOCK 打开并配成 115200 原始
 *           模式；AT 口按 O_RDWR | O_NOCTTY | O_NONBLOCK 打开、同样配置后立即
 *           发送一次 AT+QGPS=1；最后复位解析缓冲与定位缓存。
 * 注意事项：打开失败只记录日志、不 abort；两个串口都非阻塞，drv_gps_read()
 *           不会因为串口无数据而挂住。
 */
int drv_gps_init(void)
{
    if (s_fd_data >= 0) {
        close(s_fd_data);
        s_fd_data = -1;
    }
    if (s_fd_at >= 0) {
        close(s_fd_at);
        s_fd_at = -1;
    }
    s_line_len = 0;
    s_line[0] = '\0';
    s_fix_valid = 0;
    s_fix_ms = 0;
    s_at_ms = 0;

    s_fd_data = open(BOARD_GPS_DEV, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    if (s_fd_data < 0) {
        log_line("[GPS] 打开 %s 失败: %s", BOARD_GPS_DEV, strerror(errno));
        return -1;
    }
    if (gps_setup_raw(s_fd_data) != 0) {
        log_line("[GPS] 配置 %s 为 115200 原始模式失败", BOARD_GPS_DEV);
    }

    s_fd_at = open(BOARD_GPS_AT_DEV, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (s_fd_at < 0) {
        log_line("[GPS] 打开 %s 失败: %s", BOARD_GPS_AT_DEV, strerror(errno));
    } else {
        if (gps_setup_raw(s_fd_at) != 0) {
            log_line("[GPS] 配置 %s 为 115200 原始模式失败", BOARD_GPS_AT_DEV);
        }
        gps_at_send();
    }
    return 0;
}

/* 功能：读取一次定位（结果取自内部缓存）。
 * 参数：GpsFix *fix —— 输出定位结果，调用方保证非 NULL。
 * 返回值：int —— 0 有有效定位并写入 *fix；-1 无有效定位（数据口不可用、
 *         尚未定位成功或缓存已超时）。
 * 核心逻辑：1) 若 AT 口可用且距上次发送已超过 BOARD_GPS_AT_RETRY_MS：
 *             缓存仍新鲜（未超过 BOARD_GPS_FIX_TIMEOUT_MS）就只把发送时刻
 *             往后顺延，避免无谓重发；否则重发一次 AT+QGPS=1。
 *           2) 数据口可用时把可用字节一次读完：'\r' 丢弃；'\n' 结束一条语句，
 *             补 '\0' 后交给 nmea_parse_gga()，成功则刷新缓存与时间戳；
 *             其它字符累积进语句缓冲（满 255 字节后丢弃多余字符）。
 *           3) 最后按 BOARD_GPS_FIX_TIMEOUT_MS 判定缓存是否过期，未过期返回 0。
 * 注意事项：非阻塞口无数据时 read() 立即返回 0/-1 并结束循环，不会阻塞；
 *           超时判定用单调时钟，不受系统改时影响；缓存过期不会清除旧值，
 *           只是不再上报，避免定位抖动时业务层拿到过期坐标。
 */
int drv_gps_read(GpsFix *fix)
{
    char ch;
    uint64_t now;

    now = util_now_ms();
    if (s_fd_at >= 0 && (now - s_at_ms) > (uint64_t)BOARD_GPS_AT_RETRY_MS) {
        int have_fix = s_fix_valid
                       && (now - s_fix_ms) <= (uint64_t)BOARD_GPS_FIX_TIMEOUT_MS;
        if (have_fix) {
            s_at_ms = now;
        } else {
            gps_at_send();
        }
    }
    if (s_fd_data >= 0) {
        while (read(s_fd_data, &ch, 1) == 1) {
            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                GpsFix parsed;

                s_line[s_line_len] = '\0';
                s_line_len = 0;
                if (nmea_parse_gga(s_line, &parsed)) {
                    s_fix = parsed;
                    s_fix_ms = util_now_ms();
                    s_fix_valid = 1;
                }
            } else if (s_line_len < GPS_LINE_SZ - 1) {
                s_line[s_line_len++] = ch;
            }
        }
    }
    if (s_fix_valid
        && (util_now_ms() - s_fix_ms) <= (uint64_t)BOARD_GPS_FIX_TIMEOUT_MS) {
        *fix = s_fix;
        return 0;
    }
    return -1;
}

/* 功能：关闭两个串口并复位内部缓存。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：关闭数据口与 AT 口并复位句柄；清空语句缓冲、定位缓存标志与
 *           两个时间戳，保证再次 init 后从干净状态开始。
 * 注意事项：幂等，重复调用无副作用。
 */
void drv_gps_deinit(void)
{
    if (s_fd_data >= 0) {
        close(s_fd_data);
        s_fd_data = -1;
    }
    if (s_fd_at >= 0) {
        close(s_fd_at);
        s_fd_at = -1;
    }
    s_line_len = 0;
    s_line[0] = '\0';
    s_fix_valid = 0;
    s_fix_ms = 0;
    s_at_ms = 0;
}
