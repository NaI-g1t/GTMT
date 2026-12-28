/* drv_led_num.c - 8 位数码管驱动（ZLG72128，I2C-2 / 0x30，共阴）
 *
 * 职责：把待显示字符串编码成段码，通过 i2c-dev 的 I2C_RDWR 直写 ZLG72128
 *       的显示缓冲 DpRam0~DpRam7（寄存器 0x10~0x17），一次完成整屏刷新。
 * 对应实现：geosample-terminal/src/hal_board.c 的 hal_seg_show()。
 * 环境依赖：Linux/ARM，/dev/i2c-2 与内核 i2c-dev；日志用 util.h 的 log_line()。
 *           只依赖自身头文件、board_conf.h、util.h 与系统头，不引用业务头。
 * 为什么直写 I2C：ZLG72128 的内核驱动只提供"滚动写入"接口，无法整屏刷新，
 *       所以这里绕过字符设备、直接操作芯片寄存器（与原实现一致）。
 * 说明：温度驱动 drv_temp.c 用同一条 I2C 总线，但各自 open 独立句柄、互不依赖。
 */

#include "driver/drv_led_num.h"

#include "board_conf.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- I2C 用户态接口定义（本文件私有） ----
 * 不 #include <linux/i2c-dev.h> / <linux/i2c.h>，原因同 drv_temp.c：老工具链
 * Sysroot 可能缺这些头。按 i2c-dev 的稳定 ABI 直接声明；若外层已引入同名
 * 定义（I2C_RDWR 宏已存在）则整块跳过，避免重复定义。
 * 该定义与 drv_temp.c 中的一份完全独立、互不共享。 */
#ifndef I2C_RDWR
#define I2C_RETRIES  0x0701     /* ioctl：设置失败重试次数，arg 为 int */
#define I2C_TIMEOUT  0x0702     /* ioctl：设置传输超时（单位 10ms），arg 为 int */
#define I2C_RDWR     0x0707     /* ioctl：一次提交多条 msg 的复合传输 */
#define I2C_M_RD     0x0001     /* msg.flags 位：本次传输方向为读（本文件未用） */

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

/* 数码管位数：ZLG72128 为 8 位共阴管。 */
#define SEG_DIGITS  8

/* 本模块持有的 I2C 总线句柄，-1 表示未初始化或已释放。 */
static int s_fd = -1;

/* 共阴数码管段码表：bit0=a ... bit5=f、bit6=g、bit7=dp。
 * 下标即数字 0~9，顺序为 0x3f 0x06 0x5b 0x4f 0x66 0x6d 0x7d 0x07 0x7f 0x6f。 */
static const unsigned char s_seg_digit[10] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f
};

/* 功能：初始化数码管驱动：打开 I2C 总线、设置总线参数并清屏。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 打开 /dev/i2c-2 失败（程序仍可运行，显示函数空转）。
 * 核心逻辑：已打开过则跳过 open；否则 open(O_RDWR)，设置 I2C_TIMEOUT=1、
 *           I2C_RETRIES=2，与原实现的总线参数一致；最后调用清屏，
 *           避免上电残留上一次的显示内容。
 * 注意事项：打开失败只记录日志、不 abort；清屏失败无副作用。
 */
int drv_led_num_init(void)
{
    int fd;

    if (s_fd < 0) {
        fd = open(BOARD_I2C_DEV, O_RDWR);
        if (fd < 0) {
            log_line("[LEDNUM] 打开 %s 失败: %s", BOARD_I2C_DEV, strerror(errno));
            return -1;
        }
        ioctl(fd, I2C_TIMEOUT, 1);
        ioctl(fd, I2C_RETRIES, 2);
        s_fd = fd;
    }
    drv_led_num_clear();
    return 0;
}

/* 功能：在 8 位数码管上显示字符串。
 * 参数：const char *text8 —— 待显示字符串，最多取前 8 个有效字符；
 *       传 NULL 或空串等价于清屏。
 * 返回值：无。
 * 核心逻辑：先构造 8 个段码单元（全部初始化为 0x00 即全灭）：
 *           '0'~'9' 查段码表；'.' 不占位，把前一位的 bit7(dp) 置 1；
 *           '-' 写 0x40（g 段）；其它字符写 0x00（空白）。
 *           BOARD_SEG_REVERSE=1 时把 0~3 与 7~3 对称交换做整屏镜像。
 *           最后拼一条 9 字节写消息：首字节 0x10（DpRam0 起始寄存器），
 *           后 8 字节为段码，用 I2C_RDWR 一次写下去。
 * 注意事项：'.' 出现在首位时无处归属，被直接丢弃；'.' 本身不消耗位数，
 *           所以 "12.34" 这类字符串能完整显示在 4 位上；超过 8 位被截断；
 *           I2C 写入失败不回报，与原实现一致（显示属于非关键输出）。
 */
void drv_led_num_show(const char *text8)
{
    unsigned char cells[SEG_DIGITS];
    unsigned char buf[SEG_DIGITS + 1];
    struct i2c_msg msg;
    struct i2c_rdwr_ioctl_data data;
    int i;
    int c;

    memset(cells, 0, sizeof(cells));
    c = 0;
    if (text8) {
        for (i = 0; text8[i] != '\0' && c < SEG_DIGITS; i++) {
            char ch = text8[i];
            if (ch == '.') {
                if (c > 0) {
                    cells[c - 1] |= 0x80;
                }
            } else if (ch >= '0' && ch <= '9') {
                cells[c++] = s_seg_digit[ch - '0'];
            } else if (ch == '-') {
                cells[c++] = 0x40;
            } else {
                cells[c++] = 0x00;
            }
        }
    }
#if BOARD_SEG_REVERSE
    for (i = 0; i < SEG_DIGITS / 2; i++) {
        unsigned char t = cells[i];
        cells[i] = cells[SEG_DIGITS - 1 - i];
        cells[SEG_DIGITS - 1 - i] = t;
    }
#endif
    if (s_fd < 0) {
        return;
    }
    buf[0] = 0x10;
    memcpy(buf + 1, cells, SEG_DIGITS);
    msg.addr  = BOARD_SEG_I2C_ADDR;
    msg.flags = 0;
    msg.len   = (unsigned short)(SEG_DIGITS + 1);
    msg.buf   = buf;
    data.msgs  = &msg;
    data.nmsgs = 1;
    ioctl(s_fd, I2C_RDWR, &data);
}

/* 功能：清屏，8 位全部熄灭。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：用空串调用 drv_led_num_show()，8 个段码单元全为 0x00，
 *           等价于向 DpRam0~7 写入"不亮"。
 * 注意事项：I2C 不可用时静默返回。
 */
void drv_led_num_clear(void)
{
    drv_led_num_show("");
}

/* 功能：清屏并释放数码管资源。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：先清屏（熄灭段码留下残影），再关闭本模块的 I2C 句柄并复位 s_fd。
 * 注意事项：原实现中 I2C 句柄与温度驱动共用，故退出时不能关闭；本移植中
 *           两驱动各自持有独立句柄，关闭自己的不会影响温度读取。
 */
void drv_led_num_deinit(void)
{
    drv_led_num_clear();
    if (s_fd >= 0) {
        close(s_fd);
        s_fd = -1;
    }
}
