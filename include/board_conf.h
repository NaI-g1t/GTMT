#ifndef GTMT_BOARD_CONF_H
#define GTMT_BOARD_CONF_H

/* =====================================================================
 * 板级配置：设备节点、I2C 地址、驱动特性开关
 * 只允许驱动层引用本文件；业务层不得直接使用这里的设备节点。
 * 换板子时只需修改本文件，业务代码不动。
 * ===================================================================== */

/* 温度传感器 LM75：挂在 I2C-2，7 位地址 0x4f，9 位模式（0.5℃/LSB）。 */
#define BOARD_I2C_DEV           "/dev/i2c-2"
#define BOARD_LM75_ADDR         0x4f

/* 箱门光电开关：read 返回 int，取值等于 BOARD_DOOR_OPEN_RAW 表示"门开"。
 * 该驱动以中断模式实现，read 会阻塞，必须用独立线程常驻读取。 */
#define BOARD_DOOR_DEV          "/dev/light_E"
#define BOARD_DOOR_OPEN_RAW     0

/* 风扇：继电器通断控制，ioctl 'R' 0=吸合(ON) 1=释放(OFF)。 */
#define BOARD_FAN_DEV           "/dev/relay"

/* 蜂鸣器：ioctl 'B' 0=ON 1=OFF。 */
#define BOARD_BEEP_DEV          "/dev/beep"

/* 蜂鸣器轻音模式：1 表示用 ON/OFF 脉冲代替常鸣，降低平均响度。 */
#define BOARD_BEEP_SOFT         1
#define BOARD_BEEP_ON_MS        60
#define BOARD_BEEP_OFF_MS       440

/* 三色状态灯：ioctl 'L'，arg 指向颜色字符 'r'/'g'/'b'。
 * 注意：fs6818_led 驱动里 GREEN/BLUE 的引脚定义与实物相反，
 *       驱动字符 'b' 对应物理绿灯，'g' 对应物理蓝灯，映射在驱动层完成。 */
#define BOARD_LED_DEV           "/dev/led"

/* 按键：ZLG72128 输入子系统设备，驱动注册名为 "i2cKEY"。
 * eventN 编号随 ko 加载顺序变化，驱动层按名字自动识别，找不到才用默认节点。 */
#define BOARD_KEY_DEV           "/dev/input/event4"
#define BOARD_KEY_NAME          "i2cKEY"

/* 数码管：ZLG72128 挂 I2C-2，7 位地址 0x30，8 位共阴。
 * 驱动只实现滚动写入，整屏刷新走 I2C 直写 DpRam（0x10~0x17）。
 * BOARD_SEG_REVERSE=1 时左右镜像（板子排线方向相反时使用）。 */
#define BOARD_SEG_I2C_ADDR      0x30
#define BOARD_SEG_REVERSE       0
#define BOARD_SEG_DEV           "/dev/zlg72128-0"

/* GPS：EC20 模块，NMEA 从 ttyUSB1 读，AT 口 ttyUSB2。
 * 上电后需先发 AT+QGPS=1 开启定位，否则 NMEA 不输出。 */
#define BOARD_GPS_DEV           "/dev/ttyUSB1"
#define BOARD_GPS_AT_DEV        "/dev/ttyUSB2"
#define BOARD_GPS_AT_CMD        "AT+QGPS=1\r\n"

/* 定位有效期：超过该时间没有新的 GGA 语句即视为本次定位无效（毫秒）。 */
#define BOARD_GPS_FIX_TIMEOUT_MS 5000U

/* AT 口重发间隔：超时未取得定位时重发 AT+QGPS=1（毫秒）。 */
#define BOARD_GPS_AT_RETRY_MS   15000U

#endif /* GTMT_BOARD_CONF_H */
