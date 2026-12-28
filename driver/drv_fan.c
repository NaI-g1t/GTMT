/* drv_fan.c - 风扇驱动（继电器 /dev/relay，ioctl 'R'）
 *
 * 职责：把风扇通断抽象成一个布尔量，通过继电器设备节点的 ioctl 控制，
 *       并在模块内部做状态去重，避免重复下发导致驱动反复 printk。
 * 对应实现：geosample-terminal/src/hal_board.c 的 hal_fan_set()。
 * 环境依赖：Linux/ARM，/dev/relay 由 fs6818 继电器驱动提供；
 *           日志用 util.h 的 log_line()。只依赖自身头文件、board_conf.h、
 *           util.h 与系统头，不引用任何业务头文件。
 * 驱动约定：ioctl 'R'，arg 0 = 吸合(风扇 ON)，arg 1 = 释放(风扇 OFF)。
 */

#include "driver/drv_fan.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* 继电器 ioctl 请求号：'R' 魔数 + 命令号 0/1。 */
#define IOCTL_MAGIC_RELAY   'R'
#define RELAY_ON            _IO(IOCTL_MAGIC_RELAY, 0)
#define RELAY_OFF           _IO(IOCTL_MAGIC_RELAY, 1)

/* 继电器设备句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 最近一次成功下发的状态：0 关闭，1 开启。初值 0 与上电继电器释放一致。 */
static int s_on = 0;

/* 功能：初始化风扇驱动，打开继电器并保证处于关闭状态。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/relay 失败（此时 drv_fan_set() 变空操作，
 *         程序继续运行，与原实现一致）。
 * 核心逻辑：open(O_RDWR) 成功后立即下发一次 RELAY_OFF 并复位内部状态，
 *           防止上次异常退出把继电器停在吸合状态。
 * 注意事项：打开失败只记录日志、不 abort；重复调用会先释放旧句柄。
 */
int drv_fan_init(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_fd = open(BOARD_FAN_DEV, O_RDWR);
    if (s_fd < 0) {
        log_line("[FAN] 打开 %s 失败: %s", BOARD_FAN_DEV, strerror(errno));
        return -1;
    }
    ioctl(s_fd, RELAY_OFF);
    s_on = 0;
    return 0;
}

/* 功能：设置风扇通断。
 * 参数：int on —— 0 关闭，非 0 开启（内部归一化为 0/1）。
 * 返回值：无。
 * 核心逻辑：与 s_on 比较做去重，状态未变化直接返回；变化时按需下发
 *           RELAY_ON 或 RELAY_OFF，并更新 s_on。
 * 注意事项：设备未打开时只更新内部状态、不发 ioctl，这样设备后补打开后
 *           下一次设置仍能正确下发；去重可减少驱动 printk 与继电器机械动作。
 */
void drv_fan_set(int on)
{
    on = on ? 1 : 0;
    if (on == s_on) {
        return;
    }
    if (s_fd >= 0) {
        ioctl(s_fd, on ? RELAY_ON : RELAY_OFF);
    }
    s_on = on;
}

/* 功能：关闭风扇并释放继电器设备。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：设备已打开时下发 RELAY_OFF，然后关闭句柄、复位句柄与状态。
 * 注意事项：即使 s_on 已经是 0 也强制下发一次 OFF：退出路径上要求执行器
 *           确实回到断开状态，比去重更重要。
 */
void drv_fan_deinit(void)
{
    if (s_fd >= 0) {
        ioctl(s_fd, RELAY_OFF);
        close(s_fd);
        s_fd = -1;
    }
    s_on = 0;
}
