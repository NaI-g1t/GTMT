/* drv_key.c - 矩阵按键驱动（ZLG72128 输入子系统设备，驱动名 "i2cKEY"）
 *
 * 职责：打开按键输入设备并做非阻塞扫描，只上报"按下"事件（EV_KEY 且
 *       value==1），一次扫描取完内核缓冲中的全部事件、返回第一个按下键码。
 * 对应实现：geosample-terminal/src/hal_board.c 的 open_key_dev() 与
 *           hal_key_read()。
 * 环境依赖：Linux/ARM，输入子系统 /dev/input/eventN 与
 *           /sys/class/input/eventN/device/name；日志用 util.h 的 log_line()。
 *           只依赖自身头文件、board_conf.h、util.h 与系统头，不引用业务头。
 * 设备定位：ZLG72128 注册的 input 设备名为 "i2cKEY"，但 eventN 编号随 ko 加载
 *           顺序漂移，因此先遍历 /sys/class/input/event0~31 按名字匹配
 *           "i2cKEY"/"zlg72128"/"ZLG72128"，全部找不到才回退 BOARD_KEY_DEV。
 * 键码语义：普通键每次按下先报 value=0 再报 value=1，功能键按下 value=1、
 *           松开 value=0；两种情况下"只认 value==1"都能保证每按一次触发一次。
 */

#include "driver/drv_key.h"

#include "board_conf.h"
#include "util.h"

#include <linux/input.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* 扫描 eventN 的上限：板载输入设备远少于 32 个，够用且不会无限循环。 */
#define KEY_SCAN_MAX        32

/* sysfs 设备名路径与缓冲区长度。 */
#define KEY_PATH_SZ         80

/* 读出的设备名缓冲：够放 "zlg72128" 之类的名字加换行。 */
#define KEY_NAME_SZ         96

/* 按键输入设备句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 功能：按设备名在 sysfs 中定位按键输入设备并打开。
 * 参数：无。
 * 返回值：int —— 成功返回设备文件描述符（>=0）；全部失败返回 -1。
 * 核心逻辑：从 event0 到 event31 逐个读 /sys/class/input/eventN/device/name，
 *           去掉行尾 \r\n 后与 "i2cKEY"（即 BOARD_KEY_NAME）、"zlg72128"、
 *           "ZLG72128" 做子串匹配；命中则打开 /dev/input/eventN（O_RDONLY |
 *           O_NONBLOCK），打开成功即返回并记录日志。
 * 注意事项：匹配失败或打开失败都继续尝试下一个编号；循环结束仍未找到时
 *           回退 BOARD_KEY_DEV，回退也失败则返回 -1，由调用方决定后续行为。
 */
static int key_open_dev(void)
{
    int i;

    for (i = 0; i < KEY_SCAN_MAX; i++) {
        char sp[KEY_PATH_SZ];
        char name[KEY_NAME_SZ];
        char dp[KEY_PATH_SZ];
        FILE *f;
        size_t n;

        snprintf(sp, sizeof(sp), "/sys/class/input/event%d/device/name", i);
        f = fopen(sp, "r");
        if (!f) {
            continue;
        }
        if (!fgets(name, sizeof(name), f)) {
            fclose(f);
            continue;
        }
        fclose(f);
        n = strlen(name);
        while (n > 0 && (name[n - 1] == '\n' || name[n - 1] == '\r')) {
            name[--n] = '\0';
        }
        if (strstr(name, BOARD_KEY_NAME) || strstr(name, "zlg72128")
            || strstr(name, "ZLG72128")) {
            int fd;

            snprintf(dp, sizeof(dp), "/dev/input/event%d", i);
            fd = open(dp, O_RDONLY | O_NONBLOCK);
            if (fd >= 0) {
                log_line("[KEY] 按键设备自动识别: %s (name=%s)", dp, name);
                return fd;
            }
        }
    }
    {
        int fd = open(BOARD_KEY_DEV, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            log_line("[KEY] 打开 %s 失败: %s", BOARD_KEY_DEV, strerror(errno));
        }
        return fd;
    }
}

/* 功能：初始化按键驱动。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开设备失败（此时 drv_key_scan() 恒返回
 *         DRV_KEY_NONE，程序继续运行）。
 * 核心逻辑：先释放可能残留的句柄，再调用 key_open_dev() 自动定位并打开设备。
 * 注意事项：打开失败只记录日志、不 abort。
 */
int drv_key_init(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_fd = key_open_dev();
    if (s_fd < 0) {
        return -1;
    }
    return 0;
}

/* 功能：扫描一次按键。
 * 参数：无。
 * 返回值：int —— 键码（>0）；DRV_KEY_NONE(0) 表示本次没有新的按下事件。
 * 核心逻辑：以非阻塞方式循环 read() 完整的 struct input_event，把内核缓冲中
 *           的事件全部取完；遇到第一条 type==EV_KEY 且 value==1 的事件立即
 *           返回其 code（其余事件随之被丢弃），读到不足一条记录即视为缓冲取空。
 * 注意事项：未初始化时直接返回 DRV_KEY_NONE；O_NONBLOCK 保证 read() 不会挂住
 *           采集线程；按键节奏远低于扫描周期，丢弃同批次的重复事件不会丢键。
 */
int drv_key_scan(void)
{
    struct input_event ev;

    if (s_fd < 0) {
        return DRV_KEY_NONE;
    }
    while (read(s_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
        if (ev.type == EV_KEY && ev.value == 1) {
            return (int)ev.code;
        }
    }
    return DRV_KEY_NONE;
}

/* 功能：关闭按键设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：句柄有效则 close() 并复位为 -1。
 * 注意事项：幂等，重复调用无副作用。
 */
void drv_key_deinit(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
}
