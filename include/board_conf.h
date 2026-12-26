#ifndef GTMT_BOARD_CONF_H
#define GTMT_BOARD_CONF_H

/* 温度传感器 LM75：I2C-2，地址 0x4f。 */
#define BOARD_I2C_DEV           "/dev/i2c-2"
#define BOARD_LM75_ADDR         0x4f

/* 箱门光电开关：遮挡(1)=关门，未遮挡(0)=开门。 */
#define BOARD_DOOR_DEV          "/dev/light_E"
#define BOARD_DOOR_OPEN_RAW     0

/* 风扇：继电器通断控制。 */
#define BOARD_FAN_DEV           "/dev/relay"

/* 蜂鸣器与三色状态灯。 */
#define BOARD_BEEP_DEV          "/dev/beep"
#define BOARD_LED_DEV           "/dev/led"

/* 按键：ZLG72128 输入设备，按设备名 i2cKEY 自动查找，回退 event4。 */
#define BOARD_KEY_DEV           "/dev/input/event4"

/* 数码管：ZLG72128 挂在 I2C-2，7 位地址 0x30，8 位共阴。 */
#define BOARD_SEG_I2C_ADDR      0x30
#define BOARD_SEG_REVERSE       0

/* GPS：EC20 模块，NMEA 从 ttyUSB1 读，AT 口 ttyUSB2。 */
#define BOARD_GPS_DEV           "/dev/ttyUSB1"
#define BOARD_GPS_AT_DEV        "/dev/ttyUSB2"
#define BOARD_GPS_AT_CMD        "AT+QGPS=1\r\n"

/* 平台服务器地址与端口。 */
#define BOARD_SERVER_IP         "120.27.12.200"
#define BOARD_SERVER_PORT       15343

#endif /* GTMT_BOARD_CONF_H */
