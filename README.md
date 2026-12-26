# GTMT

GTMT 嵌入式 Linux 应用的基础工程框架。目录结构、模块接口、线程骨架和 Makefile 已就绪；业务函数与硬件驱动函数目前均为空桩，后续按模块填充实现。

## 目录结构

```text
GTMT/
├── main.c              # 主程序：初始化模块、创建子线程、主线程命令行
├── include/
│   ├── sensor.h        # 业务层：温度、箱门业务逻辑
│   ├── led_key.h       # 业务层：按键数码管业务逻辑（10s 超时，3s 轮显）
│   ├── indicator.h     # 业务层：设置指示灯模式（启动/正常/两种报警模式）
│   ├── alarm.h         # 业务层：蜂鸣报警业务逻辑（开门超时，温度越界）
│   ├── fan_ctrl.h      # 业务层：风扇温控业务逻辑
│   ├── upload.h        # 业务层：数据上传业务逻辑
│   ├── command.h       # 业务层：命令行命令处理
│   ├── common.h        # 结构体、宏、互斥锁
│   ├── board_conf.h    # 板级设备节点、I2C 地址与服务器配置
│   └── driver/         # 驱动层头文件
│       ├── drv_temp.h
│       ├── drv_door.h
│       ├── drv_led_num.h
│       ├── drv_key.h
│       ├── drv_led_rgb.h
│       ├── drv_buzzer.h
│       ├── drv_fan.h
│       ├── drv_net.h
│       └── drv_gps.h
├── src/                # 业务层实现
│   ├── sensor.c
│   ├── led_key.c
│   ├── indicator.c
│   ├── alarm.c
│   ├── fan_ctrl.c
│   ├── upload.c
│   └── command.c
├── driver/             # 驱动层实现
│   ├── drv_temp.c
│   ├── drv_door.c
│   ├── drv_led_num.c
│   ├── drv_key.c
│   ├── drv_led_rgb.c
│   ├── drv_buzzer.c
│   ├── drv_fan.c
│   ├── drv_net.c
│   └── drv_gps.c
├── history_path/
│   └── path01.txt      # 历史轨迹示例数据
├── Makefile
└── README.md
```

## 分层

- 业务层头文件集中在 `include/`，实现集中在 `src/`。
- 驱动层头文件集中在 `include/driver/`，实现集中在 `driver/`。
- 业务层通过 `#include "driver/drv_*.h"` 访问硬件；温度、箱门、数码管、按键、三色灯、蜂鸣器、风扇、网络和 GPS 都由独立驱动模块封装。
- 板级设备节点、I2C 地址与服务器地址集中在 `include/board_conf.h`，驱动层按需引用。
- 共享状态 `g_sys_status` 与互斥锁 `g_status_mutex` 定义在 `main.c`，声明在 `include/common.h`。
- 驱动接口约定：初始化与读取类函数返回 0 表示成功、非 0 表示失败；纯设置类函数返回 `void`；驱动层不包含业务头文件。
- 退出时 `main()` 按初始化逆序调用各业务模块的 `*_deinit()`，关闭蜂鸣器、熄灭指示灯、停止风扇并释放资源。

## 构建

环境需要 GCC、GNU Make 和 pthread。

```sh
make
./gtmt
make clean
```

交叉编译时通过 `CROSS_COMPILE` 指定工具链前缀：

```sh
make clean
make CROSS_COMPILE=arm-linux-
```

## 运行框架

`main()` 依次初始化各业务模块，为 `sensor`、`led_key`、`alarm`、`fan_ctrl`、`upload` 创建线程，然后在主线程调用 `command_loop()`。`command_loop()` 返回后回收子线程并退出。

当前所有线程函数和命令行循环都是空桩，因此程序会立即结束；这是空模板的预期行为。后续实现时：

1. 在各业务 `*_init()` 中调用对应驱动初始化函数。
2. 在各业务线程中补充周期任务与超时处理。
3. 在 `command.c` 中实现命令解析和命令行读写。
4. 在蜂鸣器、指示灯和风扇业务中补齐报警与温控联动。
