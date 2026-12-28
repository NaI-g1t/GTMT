/* drv_led_rgb.c - 三色状态灯驱动（/dev/led，ioctl 'L'，arg 指向颜色字符）
 *
 * 职责：把"红/绿/蓝三通道亮灭"映射到 fs6818_led 驱动的颜色字符，按通道去重
 *       后下发 ioctl；并负责在初始化时压低内核 printk、退出时恢复。
 * 对应实现：geosample-terminal/src/hal_board.c 的 led_write()、hal_led_set()
 *           与 console_quiet()。
 * 环境依赖：Linux/ARM，/dev/led 由 fs6818_led 驱动提供；日志用 util.h 的
 *           log_line()。只依赖自身头文件、board_conf.h、util.h 与系统头，
 *           不引用任何业务头文件。
 * 颜色映射（驱动内颜色名与实物相反，必须在这里纠正）：
 *   物理红 = GPIOA28 -> 驱动字符 'r'
 *   物理绿 = GPIOE13 -> 驱动字符 'b'（驱动里叫 BLUE_LED）
 *   物理蓝 = GPB12  -> 驱动字符 'g'（驱动里叫 GREEN_LED）
 *
 * 关于 console_quiet()：LED 驱动每次 ioctl 都会 printk 一行（且颜色名还是
 * 反的），是本工程最严重的串口刷屏源，因此把"压低 /proc/sys/kernel/printk"
 * 的逻辑放在这里：灯被使用得最频繁，开启/恢复的时机与灯的生命周期自然对齐，
 * 不必让 main() 或业务层感知内核参数。dmesg 里仍可查到完整信息。
 */

#include "driver/drv_led_rgb.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* 三色灯 ioctl 请求号：'L' 魔数 + 命令号 0/1，arg 为 int* 指向颜色字符。 */
#define IOCTL_MAGIC_LED     'L'
#define LED_ON              _IOW(IOCTL_MAGIC_LED, 0, int)
#define LED_OFF             _IOW(IOCTL_MAGIC_LED, 1, int)

/* 驱动颜色字符（已按实物与驱动名相反的结论换算）。 */
#define RGB_CHAR_RED        'r'
#define RGB_CHAR_GREEN      'b'
#define RGB_CHAR_BLUE       'g'

/* 内核 printk 参数备份缓冲：原值形如 "7 4 1 7"，96 字节足够。 */
#define PRINTK_BAK_SZ       96

/* 三色灯设备句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 各通道最近一次下发的状态：0 熄灭，1 点亮。 */
static int s_red = 0;
static int s_green = 0;
static int s_blue = 0;

/* /proc/sys/kernel/printk 的原值备份与是否备份成功标志。 */
static char s_printk_bak[PRINTK_BAK_SZ];
static int  s_printk_ok = 0;

/* 功能：开启/恢复内核 printk 控制台级别，抑制驱动刷屏。
 * 参数：int on —— 1 表示压低输出（先备份原值再写入 "1 4 1 7"，
 *       只保留紧急级别打印）；0 表示恢复备份的原值。
 * 返回值：无。
 * 核心逻辑：on=1 时先以只读方式读出 /proc/sys/kernel/printk 的内容存入
 *           s_printk_bak 并置 s_printk_ok，再以只写方式写入 "1 4 1 7\n"；
 *           on=0 且备份成功时把备份内容写回并清除标志。
 * 注意事项：/proc 节点打不开或无权限时静默跳过（只影响刷屏多少，不影响功能）；
 *           重复调用 on=1 只会覆盖备份，恢复时仍写回最初的第一次备份值；
 *           on=0 在未备份成功时不写任何内容，避免把未知值写进内核参数。
 */
static void console_quiet(int on)
{
    int fd;

    if (on) {
        fd = open("/proc/sys/kernel/printk", O_RDONLY);
        if (fd >= 0) {
            int n = (int)read(fd, s_printk_bak, PRINTK_BAK_SZ - 1);
            close(fd);
            if (n > 0) {
                s_printk_bak[n] = '\0';
                s_printk_ok = 1;
            }
        }
        fd = open("/proc/sys/kernel/printk", O_WRONLY);
        if (fd >= 0) {
            (void)!write(fd, "1 4 1 7\n", 8);
            close(fd);
        }
    } else if (s_printk_ok) {
        fd = open("/proc/sys/kernel/printk", O_WRONLY);
        if (fd >= 0) {
            (void)!write(fd, s_printk_bak, strlen(s_printk_bak));
            close(fd);
        }
        s_printk_ok = 0;
    }
}

/* 功能：向单个颜色通道下发亮/灭。
 * 参数：int color —— 驱动颜色字符（'r'/'b'/'g'）；int on —— 1 点亮，0 熄灭。
 * 返回值：无。
 * 核心逻辑：设备未打开时直接返回；否则以 arg=&color 的形式下发
 *           LED_ON / LED_OFF（驱动按 int* 解引用取字符）。
 * 注意事项：arg 必须是指向单个 int 的地址且值等于颜色字符，不能直接传字符值。
 */
static void led_rgb_write(int color, int on)
{
    if (s_fd < 0) {
        return;
    }
    ioctl(s_fd, on ? LED_ON : LED_OFF, &color);
}

/* 功能：初始化三色灯驱动：打开设备、三路全部熄灭，并压低内核 printk。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/led 失败（此时设置函数变空操作，
 *         程序继续运行，与原实现一致）。
 * 核心逻辑：先释放可能残留的句柄；open(O_RDWR) 成功后对三个通道各下发一次
 *           LED_OFF 并把内部状态清零（强制熄灭，避免上次异常退出的残留），
 *           然后开启 console_quiet(1) 抑制驱动 printk。
 * 注意事项：打开失败时不去动 printk 参数，避免"没用到灯却改了内核参数"；
 *           打开失败只记录日志、不 abort。
 */
int drv_led_rgb_init(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_fd = open(BOARD_LED_DEV, O_RDWR);
    if (s_fd < 0) {
        log_line("[LED] 打开 %s 失败: %s", BOARD_LED_DEV, strerror(errno));
        return -1;
    }
    led_rgb_write(RGB_CHAR_RED, 0);
    led_rgb_write(RGB_CHAR_GREEN, 0);
    led_rgb_write(RGB_CHAR_BLUE, 0);
    s_red = 0;
    s_green = 0;
    s_blue = 0;
    console_quiet(1);
    return 0;
}

/* 功能：设置三色灯输出。
 * 参数：uint8_t red / uint8_t green / uint8_t blue —— 物理红/绿/蓝各通道，
 *       0 熄灭，非 0 点亮（内部一律归一化为 0/1）。
 * 返回值：无。
 * 核心逻辑：三通道分别与缓存状态比较，只有变化的通道才下发 ioctl 并更新缓存。
 * 注意事项：按通道去重可以把"只改一个颜色"的调用压缩成一次 ioctl，显著减少
 *           驱动 printk 与闪烁；未初始化时只更新缓存、不发 ioctl。
 */
void drv_led_rgb_set(uint8_t red, uint8_t green, uint8_t blue)
{
    int r = red ? 1 : 0;
    int g = green ? 1 : 0;
    int b = blue ? 1 : 0;

    if (r != s_red) {
        led_rgb_write(RGB_CHAR_RED, r);
        s_red = r;
    }
    if (g != s_green) {
        led_rgb_write(RGB_CHAR_GREEN, g);
        s_green = g;
    }
    if (b != s_blue) {
        led_rgb_write(RGB_CHAR_BLUE, b);
        s_blue = b;
    }
}

/* 功能：三路全部熄灭。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：等价于 drv_led_rgb_set(0, 0, 0)，只对仍亮着的通道下发 OFF。
 * 注意事项：去重后若本来就全灭则不发任何 ioctl。
 */
void drv_led_rgb_off(void)
{
    drv_led_rgb_set(0, 0, 0);
}

/* 功能：熄灭三路并释放设备，同时恢复内核 printk 原值。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：先 drv_led_rgb_off() 让实物灯全灭，再关闭句柄并复位缓存，
 *           最后 console_quiet(0) 把 /proc/sys/kernel/printk 恢复为初始化时
 *           记录的原值。
 * 注意事项：恢复 printk 必须在关灯之后，否则关灯动作本身又会打印到串口。
 */
void drv_led_rgb_deinit(void)
{
    drv_led_rgb_off();
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
    s_red = 0;
    s_green = 0;
    s_blue = 0;
    console_quiet(0);
}
