/* drv_temp.c - 样品箱温度驱动（LM75，I2C-2 / 0x4f，9 位模式 0.5℃/LSB）
 *
 * 职责：通过 Linux i2c-dev 的用户态接口 I2C_RDWR 一次性完成"写寄存器指针 +
 *       读 2 字节"的复合传输，把 LM75 的 9 位原始值换算成 1/100℃。
 * 对应实现：geosample-terminal/src/hal_board.c 的 hal_read_temp()。
 * 环境依赖：目标平台为 Linux/ARM，需要 /dev/i2c-2 与内核 i2c-dev 模块；
 *           日志用 util.h 的 log_line()。本文件只依赖自身头文件、board_conf.h、
 *           util.h 与系统头，不引用任何业务头文件。
 * 说明：数码管驱动 drv_led_num.c 需要同一条 I2C 总线，但两者各自 open 一条
 *       独立的 /dev/i2c-2 句柄、各自设置总线参数，互不依赖，也不会互相关闭。
 */

#include "driver/drv_temp.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- I2C 用户态接口定义（本文件私有） ----
 * 这里不 #include <linux/i2c-dev.h> / <linux/i2c.h>：目标机与交叉工具链的
 * 内核头版本并不统一，老 Sysroot 里可能缺少这两个头文件。因此按 i2c-dev 的
 * 稳定 ABI 直接声明所需宏与结构体。若外层已经引入过同名定义（表现为
 * I2C_RDWR 宏已存在），整块跳过，避免结构体重复定义。
 * 注意：该定义在 drv_led_num.c 中也有一份，两边各自独立、互不共享。 */
#ifndef I2C_RDWR
#define I2C_RETRIES  0x0701     /* ioctl：设置失败重试次数，arg 为 int */
#define I2C_TIMEOUT  0x0702     /* ioctl：设置传输超时（单位 10ms），arg 为 int */
#define I2C_RDWR     0x0707     /* ioctl：一次提交多条 msg 的复合传输 */
#define I2C_M_RD     0x0001     /* msg.flags 位：本次传输方向为读 */

/* 一条 I2C 消息：从设备地址、方向标志、数据长度与缓冲区。 */
struct i2c_msg {
    unsigned short addr;        /* 7 位从机地址 */
    unsigned short flags;       /* 0 表示写，I2C_M_RD 表示读 */
    unsigned short len;         /* 数据字节数 */
    unsigned char *buf;         /* 数据缓冲区 */
};

/* I2C_RDWR 的参数：消息数组与消息条数。 */
struct i2c_rdwr_ioctl_data {
    struct i2c_msg *msgs;       /* 消息数组首地址 */
    int nmsgs;                  /* 消息条数 */
};
#endif /* I2C_RDWR */

/* 本模块持有的 I2C 总线句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 功能：初始化温度传感器，打开 I2C 总线并设置总线级超时与重试。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/i2c-2 失败（此时后续读操作返回 -1，
 *         但程序继续运行，与原实现一致）。
 * 核心逻辑：已打开过则直接返回成功（幂等）；否则 open(O_RDWR)，
 *           再用 I2C_TIMEOUT=1、I2C_RETRIES=2 设置总线参数，与原实现相同。
 * 注意事项：打开失败只记录日志、不 abort；总线参数设置失败不影响后续读取。
 */
int drv_temp_init(void)
{
    int fd;

    if (s_fd >= 0) {
        return 0;
    }
    fd = open(BOARD_I2C_DEV, O_RDWR);
    if (fd < 0) {
        log_line("[TEMP] 打开 %s 失败: %s", BOARD_I2C_DEV, strerror(errno));
        return -1;
    }
    ioctl(fd, I2C_TIMEOUT, 1);
    ioctl(fd, I2C_RETRIES, 2);
    s_fd = fd;
    return 0;
}

/* 功能：读取一次 LM75 温度，输出单位 1/100℃。
 * 参数：int *centi —— 输出参数，写入换算后的温度（如 1250 表示 12.50℃），
 *       调用方保证非 NULL。
 * 返回值：int —— 0 成功；-1 未初始化或 I2C 复合传输失败。
 * 核心逻辑：msgs[0] 写 1 字节寄存器指针 0x00（温度寄存器），
 *           msgs[1] 从同一从机地址读 2 字节（高字节在前），
 *           raw = (高<<8)|低；v9 = (int)(int16_t)raw >> 7 用算术右移完成
 *           9 位有符号扩展；centi = v9 * 50（0.5℃ = 50 个 1/100℃）。
 * 注意事项：负温度依赖 int16_t 转 int 后的算术右移，实现必须保持有符号；
 *           读取失败时不会改写 *centi，调用方应沿用上一次的有效值。
 */
int drv_temp_read(int *centi)
{
    struct i2c_msg msgs[2];
    struct i2c_rdwr_ioctl_data data;
    unsigned char wbuf[1];
    unsigned char rbuf[2];
    unsigned short raw;
    int v9;

    if (s_fd < 0) {
        return -1;
    }
    wbuf[0] = 0x00;
    rbuf[0] = 0;
    rbuf[1] = 0;
    msgs[0].addr  = BOARD_LM75_ADDR;
    msgs[0].flags = 0;
    msgs[0].len   = 1;
    msgs[0].buf   = wbuf;
    msgs[1].addr  = BOARD_LM75_ADDR;
    msgs[1].flags = I2C_M_RD;
    msgs[1].len   = 2;
    msgs[1].buf   = rbuf;
    data.msgs  = msgs;
    data.nmsgs = 2;
    if (ioctl(s_fd, I2C_RDWR, &data) < 0) {
        return -1;
    }
    raw = (unsigned short)((rbuf[0] << 8) | rbuf[1]);
    v9 = (int)(int16_t)raw >> 7;
    *centi = v9 * 50;
    return 0;
}

/* 功能：释放温度驱动资源。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：关闭本模块自己打开的 I2C 句柄并把 s_fd 复位为 -1。
 * 注意事项：原实现中温度与数码管共用一个全局 I2C 句柄，所以退出时不能关闭；
 *           本移植中两驱动各自持有独立句柄，关闭自己的句柄不会影响数码管，
 *           语义等价且不会泄漏 fd。关闭后 drv_temp_read() 会返回 -1。
 */
void drv_temp_deinit(void)
{
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
}
