# GTMT 地质样品运输监控终端

GTMT 运行在 FS6818（ARM Cortex-A9，嵌入式 Linux）开发板上，用于地质样品转运过程中的温度与箱门监控。程序通过 LM75 采集样品箱温度，通过光电开关检测箱门开关，通过 EC20 模块获取 GPS 定位，并按协议 V2.1 与平台保持 TCP 长连接。

终端的主要业务行为：

- 温度越界时联动风扇并启动蜂鸣器报警，恢复后自动解除；
- 箱门开启后上报状态位，持续开启超过 `door_hint_sec` 秒触发本机开门报警；平台下发 `0x8811` 报警时同样启动蜂鸣器，箱门关闭后解除；
- 平台可通过 `0x8812` 遥控风扇、`0x8813` 下发报警电话、`0x8818` 下发作业状态、`0x8819` 下发温度阈值；
- 离线期间产生的 `0x0200` 位置报文写入本地离线队列，恢复连接后按先进先出补传；
- 支持通过 `uppath` 将历史轨迹文件逐点按 `0x0200` 格式补传到平台；
- 支持本地命令行查询、阈值设置、记录/事件查询、CSV 导出；
- 使用 8 位数码管和矩阵按键显示 10 页运行信息，使用三色 LED 指示运行/报警/链路状态。

工程使用纯 C 编写，依赖 POSIX 线程与 Linux 系统接口，没有第三方库。代码按应用编排、业务层、驱动层、板级配置分层，硬件差异集中在 `include/board_conf.h` 和 `driver/` 下。

## 目录结构

```text
GTMT/
├── main.c                    # 共享状态定义、模块生命周期、启动/退出流程、时间校准
├── Makefile                  # 主机/交叉编译、语法检查
├── include/                  # 业务层头文件与全局契约
│   ├── common.h              # SysStatus、周期常量、报警/状态位、状态锁、退出标志
│   ├── config.h              # 运行配置 g_cfg、config.ini 装载
│   ├── util.h                # 日志、时间、温度格式、CSV、hex、文件、地理距离
│   ├── proto.h               # 协议帧编解码及 0x0200/0x0001/0x0019 消息体
│   ├── store.h               # 本地记录、事件、离线队列、设置、status.json、导出
│   ├── sensor.h              # 采集与状态判定
│   ├── fan_ctrl.h            # 风扇温控联动
│   ├── alarm.h               # 蜂鸣器报警联动
│   ├── indicator.h           # 三色状态指示灯
│   ├── led_key.h             # 按键翻页与数码管显示
│   ├── upload.h              # 平台通信、离线补传、历史轨迹补传
│   ├── command.h             # 命令行交互
│   ├── board_conf.h          # 板级设备节点、I2C 地址、驱动参数
│   └── driver/               # 驱动层头文件 drv_*.h
├── src/                      # 业务层实现
│   ├── config.c  util.c  proto.c  store.c
│   ├── sensor.c  fan_ctrl.c  alarm.c  indicator.c
│   └── led_key.c  upload.c  command.c
├── driver/                   # 驱动层实现（8 类硬件驱动 + TCP 传输）
│   ├── drv_temp.c  drv_door.c  drv_gps.c  drv_net.c
│   ├── drv_fan.c   drv_buzzer.c  drv_led_rgb.c
│   └── drv_led_num.c  drv_key.c
├── tools/
│   ├── board_init.sh         # 板上加载内核驱动、建设备节点、检查路由
│   ├── install_vm_nat.sh     # 虚拟机安装开机 NAT 转发服务
│   └── vm_nat_up.sh          # 虚拟机 NAT 转发执行脚本
├── history_path/
│   ├── path01.txt            # 历史轨迹示例文件
│   └── path02.txt
├── docs/                     # 命令速查、上机操作、基础功能说明
├── Makefile
└── README.md
```

板载内核驱动模块（`fs6818_led.ko`、`beep_driver.ko`、`relay_driver.ko`、`light_electric_driver.ko`、`key-zlg72128.ko`）不随本仓库提供，需按开发板环境放在 `/root/drv` 下，由 `tools/board_init.sh` 加载。

## 分层与依赖规则

| 层 | 位置 | 职责 | 允许依赖 |
|---|---|---|---|
| 应用编排 | `main.c` | 参数解析、配置/存储装载、模块初始化与线程回收、时间校准 | 全部业务头 |
| 业务层 | `src/*.c` + `include/*.h` | 采集判定、执行器联动、协议、存储、网络、显示、命令行 | `common.h`、`util.h`、`config.h`、`store.h`、`proto.h`、`driver/drv_*.h` |
| 驱动层 | `driver/*.c` + `include/driver/*.h` | 设备节点/串口/套接字访问、板级适配、数据缓存 | 自身头、`board_conf.h`、`util.h`、系统头 |
| 板级配置 | `include/board_conf.h` | 设备节点、I2C 地址、按键/蜂鸣器/数码管参数 | 无（纯宏） |

约束说明：

- 业务层不直接打开 `/dev` 节点，也不直接使用 `ioctl`/`socket`，硬件访问统一走 `drv_*.h`。
- 例外：`main.c` 在启动阶段做 HTTP 对时，会临时建立一次到平台 `80` 端口的 TCP 连接读取响应头 `Date`，仅用于校准系统时间，不参与业务通信。
- 驱动层不包含任何业务头，不访问 `g_sys_status`，也不反向调用业务函数。
- 依赖方向单向：`main → 业务 → 驱动 → 板级配置`。

## 返回值约定

| 类别 | 约定 |
|---|---|
| 初始化/读取类（`drv_temp_read`、`drv_gps_read`、`store_init` 等） | `0` 成功，`-1` 失败；`store_settings_load` 返回位掩码，`0` 表示文件中没有有效项 |
| 布尔查询（`file_exists`、`drv_net_is_connected` 等） | `1` 真 / `0` 假 |
| 设置/释放类（`drv_fan_set`、`drv_led_rgb_set`、`*_deinit` 等） | `void` |

单个硬件节点打不开不会导致程序退出：驱动打印一次告警，业务侧按“本次无有效数据/输出不可用”降级运行，其它模块继续工作。

## 线程模型

`main()` 按模块表顺序初始化：`indicator → sensor → fan_ctrl → alarm → led_key → upload → command`。其中 `indicator` 先初始化是为了尽早压低内核 `printk`，减少后续驱动初始化时的串口输出；`command` 只做初始化占位，无独立线程。初始化完成后依次为有 `worker` 的模块创建线程，主线程进入 `command_loop()`。

| 线程 | 运行节拍 | 主要职责 |
|---|---|---|
| `sensor` | 200ms（绝对节拍，阻塞后自动重同步） | 读温度/箱门/GPS，更新采样值、里程、派生报警与状态位，写边沿事件、运输记录、`status.json` |
| `fan_ctrl` | 200ms | 按温度越界与平台遥控状态驱动继电器，写 `fan_on` |
| `alarm` | 200ms | 按温度越界、平台/本机开门报警、作业状态驱动蜂鸣器，写 `buzzer_on` |
| `indicator` | 10ms | 按启动/报警/无网或无 GPS/正常四套节拍驱动三色灯 |
| `led_key` | 20ms | 扫描按键、处理翻页与 10 页显示；当前页每 100ms 静默刷新 |
| `upload` | 30ms 主循环（接收等待 40ms） | TCP 连接/重连、收包分发、心跳、实时上报、离线补传、历史轨迹补传 |

驱动内部线程：`drv_door.c` 为光电开关维护一个常驻读取线程（非阻塞读取并缓存状态），`drv_buzzer.c` 在轻音模式下维护一个脉冲线程（默认 60ms 响、440ms 停）。两者都在各自 `*_deinit()` 中先 `pthread_join` 再 `close(fd)`。

退出流程：

1. `quit`/`exit`、`SIGINT`/`SIGTERM` 或标准输入关闭（EOF）都会使命令行循环结束；`SIGHUP` 被忽略，串口终端断开不影响程序运行。
2. `command_loop()` 先调用 `app_request_exit()` 将 `g_app_running` 置 0，再写一条不执行 `fsync` 的 `APP_EXIT` 事件，避免共享挂载上刷盘阻塞退出。
3. `join_workers()` 逐个等待业务线程退出，单线程最长等待 `JOIN_WAIT_MS`（5000ms）。
4. 所有线程按时退出时，按模块表逆序执行 `deinit_modules()`，再调用 `store_deinit()`。
5. 若存在线程超时未退出，则打印超时模块名并直接 `_exit(0)`，不再关闭线程仍在使用的 fd，保证进程能返回 shell；下次启动时各驱动会强制把继电器、蜂鸣器等输出复位到关闭状态。

## 共享状态与加锁

运行状态集中在 `SysStatus g_sys_status`（定义在 `main.c`，声明在 `common.h`），通过 `GTMT_STATUS_LOCK()`/`GTMT_STATUS_UNLOCK()` 保护，需要一致视图时调用 `status_snapshot()` 整体复制快照。

- 状态锁内只做内存读写，不打印日志、不调用 `store_*`、不访问硬件。
- 写入职责：`sensor` 写采样值、定位、里程、派生报警标志/状态位与状态变化补报标志；`fan_ctrl` 写 `fan_on`；`alarm` 写 `buzzer_on`；`upload` 写 `net_ok`、收发统计和平台下发的 `fan_remote`/`remote_door_alarm`/`work_status`/阈值/电话；`command` 的 `th` 命令写阈值并置 `force_report`。
- `store.c` 内部维护自己的 `g_store_lock`，负责文件读写，写表时可能执行 `fsync`。该锁与状态锁相互独立，代码中不存在嵌套持有。

## 配置与启动参数

数据目录中的 `config.ini` 首次启动时自动生成，已存在则按 `key=value` 逐行解析，非法值静默忽略并保持默认值。`settings.txt` 由平台 `0x8813`/`0x8819` 或本地 `th` 命令写入，优先级高于 `config.ini`。

| 配置键 | 默认值 | 说明 |
|---|---|---|
| `server_ip` | `120.27.12.200` | 平台 IP，可被 `--host` 覆盖 |
| `server_port` | `15343` | 平台终端 TCP 端口，可被 `--port` 覆盖 |
| `report_interval` | `10` | 位置上报周期（秒），范围 1~3600 |
| `heartbeat_interval` | `30` | 心跳周期（秒），范围 5~3600 |
| `record_interval` | `5` | 本地运输记录采样周期（秒），范围 1~3600 |
| `door_hint_sec` | `10` | 箱门持续开启触发本机报警的秒数，0 表示关闭，范围 0~3600 |
| `ui_idle_sec` | `10` | 无按键退出翻页进入轮播的等待秒数，范围 3~600 |
| `ui_cycle_sec` | `3` | 自动轮播每页停留秒数，范围 1~60 |
| `offline_max` | `2000` | 离线队列最大帧数，范围 10~100000 |
| `temp_upper_c` | `32.00` | 默认温度上限（℃），运行时以 `settings.txt`/平台下发为准 |
| `temp_lower_c` | `-6.00` | 默认温度下限（℃），运行时可被覆盖 |
| `phone` | `15232258061` | 报警电话号码（用于状态展示与设置持久化） |
| `phone_bcd` | 跟随 `terminal_bcd` | 协议帧中的终端手机号 BCD 文本，必须 12 位数字 |
| `terminal_bcd` | `000000000103` | 协议帧中的终端 ID BCD 文本，必须 12 位数字 |

温度上下限在装载后会校验“下限 < 上限”，不满足时回退为 `-6.00 ~ 32.00℃`。本地 `th` 与平台 `0x8819` 的阈值有效范围为 `-40.00 <= 下限 < 上限 <= 100.00℃`。

命令行选项：

```text
./gtmt [--data-dir DIR] [--host IP] [--port N] [--selftest] [--version] [--help]
  --data-dir DIR  数据目录，默认 data
  --host IP       覆盖平台 IP（优先于 config.ini）
  --port N        覆盖平台端口（优先于 config.ini）
  --selftest      只运行协议自检后退出，不初始化硬件、不创建数据目录
  --version       打印程序名称
```

启动时的时间校准：

- 开发板无电池 RTC，若系统时间早于 2024-01-01，先尝试用可执行文件 `/root/gtmt` 或数据目录中 `config.ini`、`records.csv`、`events.csv`、`settings.txt` 的最大修改时间校准系统时间；
- 此后若环境变量 `NO_NET_TIMESYNC` 未设置，会向 `server_ip:80` 发送一次 `HEAD / HTTP/1.0`，解析 `Date` 头校准系统时间，偏差小于 5 秒不改时间；平台不可达或 80 端口无响应时静默保留当前时间。

## 命令行

程序启动后主线程进入命令行，支持以下命令（部分命令提供别名）：

| 命令 | 说明 |
|---|---|
| `help` / `?` | 显示命令帮助 |
| `info` / `status` | 查看温度、阈值、箱门、风扇、蜂鸣器、报警位/状态位、定位、网络、收发统计、离线队列、历史轨迹进度、报警电话 |
| `th` / `threshold <上限> <下限>` | 本地设置温度上下限（℃），满足 `-40 <= 下限 < 上限 <= 100`，写入 `settings.txt` 并立即生效；只改本地阈值，不向平台回 `0x0019` |
| `uppath <路径文件>` | 提交历史轨迹补传任务；参数必须指定文件，含 `/` 或 `\` 按完整路径处理，否则到数据目录下查找 |
| `records` / `record [条数] [--from 时间] [--to 时间]` | 查询运输记录，默认显示最近 10 条 |
| `events` / `event [条数] [--from 时间] [--to 时间]` | 查询事件日志，默认显示最近 15 条 |
| `export <records\|events\|all> [输出路径] [--from 时间] [--to 时间]` | 导出 CSV；未给路径时输出到 `<数据目录>/exports/`，带 UTF-8 BOM，可直接用 Excel 打开 |
| `quit` / `exit` | 退出程序 |

时间参数支持 `YYYY-MM-DD`、`YYYY-MM-DD HH:MM`、`YYYY-MM-DD HH:MM:SS` 三种写法；只写日期时 `--from` 补 `00:00:00`、`--to` 补 `23:59:59`。

`export all` 的输出路径按**目录**处理：未指定路径时生成 `<数据目录>/exports/all_<时间戳>/`，目录下包含 `records.csv` 和 `events.csv`；指定路径时同样创建该目录。

`uppath` 文件格式为每行：

```text
日期(YYYYMMDD) 时间(HHMMSS，北京时间) 经度 纬度 [高程]
20261224 182530 114.482887941 38.009072309 68.984
```

解析时要求前 4 项齐全，经度在前、纬度在后；空行与 `#` 开头行跳过，表头或格式不符的行会打印跳过日志。当前实现不读取高程列，历史点报文海拔固定为 0，速度、方向也填 0，状态位以定位有效 `bit1` 为主（南纬/西经会自动追加 `bit2`/`bit3`），报警标志为 0，不携带温度附加项。上传期间实时位置上报暂停，每个点间隔约 120ms 发送；未连接平台时任务保持等待，重连后继续。同一时间只允许一个历史轨迹任务。

## 数据文件

全部数据位于数据目录（默认 `./data`）：

| 文件/目录 | 说明 |
|---|---|
| `config.ini` | 运行配置；不存在时自动生成带注释的默认文件 |
| `settings.txt` | 运行期设置，包含 `temp_upper_centi`、`temp_lower_centi`、`phone`；由平台下发或本地 `th` 保存，启动时覆盖 `config.ini` |
| `records.csv` | 运输记录，18 列：`time,temp_c,temp_valid,temp_upper_c,temp_lower_c,temp_alarm,door_open,fan_on,buzzer_on,alarm_hex,status_hex,lat,lon,speed_kph,alt_m,gps_ok,net_ok,offline` |
| `events.csv` | 事件日志，5 列：`time,level,source,event,detail`；级别含 `INFO`/`WARN`/`ALARM` |
| `offline_frames.txt` | 离线帧队列，每行一帧的大写十六进制文本，先进先出，上限 `offline_max` |
| `status.json` | 运行态快照，约 1 秒刷新一次，供上位机轮询 |
| `exports/` | 默认导出目录，启动时自动创建 |

写入方式：

- `records.csv`、`events.csv`、`offline_frames.txt` 追加成功后执行 `fsync`；
- `config.ini`、`settings.txt`、`status.json` 以及离线队列出队使用“先写 `<文件>.tmp` 再 `rename` 原子替换”；
- 导出 CSV 以流式方式读取源表并写出，输出文件带一个 UTF-8 BOM，行尾为 CRLF；
- 控制台日志与 CSV 文本均为 UTF-8，`log_line()` 带 `[YYYY-MM-DD HH:MM:SS]` 时间戳并实时 `fflush(stdout)`。

`status.json` 字段包括：`app`、`time`、`temp_c`（温度无效时为 `null`）、`temp_valid`、`temp_upper_c`、`temp_lower_c`、`temp_alarm`、`temp_high`、`temp_low`、`door_open`、`fan_on`、`buzzer_on`、`alarm_active`、`remote_door_alarm`、`local_door_alarm`、`work_status`、`fan_remote`、`alarm_bits`、`status_bits`、`gps_ok`、`lat`、`lon`、`alt_m`、`speed_kph`、`sats`、`net_ok`、`mileage_dm`、`phone`、`uploads_ok`、`uploads_queued`、`frames_tx`、`frames_rx`、`rx_errors`。

## 硬件与设备节点

设备节点、地址和关键参数集中在 `include/board_conf.h`，换板时优先改该文件：

| 功能 | 节点/地址 | 访问方式与说明 |
|---|---|---|
| 温度（LM75） | `/dev/i2c-2`，地址 `0x4f` | `I2C_RDWR` 复合传输读 2 字节，取 9 位值，0.5℃/LSB；内部换算成 1/100℃ |
| 箱门光电开关 | `/dev/light_E` | `read()` 返回 int，等于 0 表示门开；`drv_door.c` 常驻线程以非阻塞方式读取并缓存，`drv_door_read()` 不阻塞 |
| 风扇（继电器） | `/dev/relay` | `ioctl(fd, _IO('R',0/1))`，0=吸合（开），1=释放（关） |
| 蜂鸣器 | `/dev/beep` | `ioctl(fd, _IO('B',0/1))`，0=响，1=停；默认轻音脉冲 60ms 响/440ms 停 |
| 三色灯 | `/dev/led` | `ioctl(fd, _IOW('L',0/1,int), &color)`；驱动内颜色名称与实物相反，已在 `drv_led_rgb.c` 修正：物理红=`'r'`、物理绿=`'b'`、物理蓝=`'g'` |
| 矩阵按键 | `/dev/input/eventN` | 按 sysfs 设备名匹配 `i2cKEY`/`zlg72128`/`ZLG72128`，找不到回退 `/dev/input/event4`；只取 `EV_KEY` 且 `value==1` |
| 数码管 | `/dev/i2c-2`，地址 `0x30` | ZLG72128 8 位共阴管，直写 DpRam0~7（寄存器 `0x10~0x17`），一次 9 字节 I2C 写；`BOARD_SEG_REVERSE=1` 可左右镜像 |
| GPS（EC20） | `/dev/ttyUSB1`（NMEA）、`/dev/ttyUSB2`（AT） | 两口均配置为 115200 原始模式；初始化向 AT 口发 `AT+QGPS=1`，只解析 `$GNGGA`/`$GPGGA` 且质量字段非 0 的定位；5 秒无新有效 GGA 视为失效，15 秒无定位重发 AT 指令 |
| 平台通信 | `server_ip:server_port` | TCP 客户端，非阻塞连接超时 800ms，`TCP_NODELAY`，发送使用 `MSG_NOSIGNAL`；断开后每 3000ms 重连 |

开发板使用前需要加载内核模块 `fs6818_led.ko`、`beep_driver.ko`、`relay_driver.ko`、`light_electric_driver.ko`、`key-zlg72128.ko`，并确保 `/dev/led`（主 500、次 0）及 `/dev/beep`、`/dev/relay`、`/dev/light_E` 可访问。具体步骤见 `docs/上机操作.txt`。

注意：程序运行时会备份并压低 `/proc/sys/kernel/printk`，用于抑制 LED/蜂鸣器驱动的串口刷屏，正常退出时在 `drv_led_rgb_deinit()` 中恢复；如果进程被 `kill -9`，需要重启或手工恢复该参数。

## 协议实现要点

终端实现的消息范围如下：

| 方向 | 消息 ID | 说明 |
|---|---|---|
| 上行 | `0x0002` | 终端心跳，无消息体，按 `heartbeat_interval` 周期发送 |
| 上行 | `0x0200` | 位置汇报：28 字节定位块 + `0x01` 里程附加项（4 字节）+ 温度有效时追加 `0xE1` 温度附加项（2 字节，有符号 1/100℃） |
| 上行 | `0x0001` | 终端通用应答，5 字节应答体，用于平台下行指令 |
| 上行 | `0x0019` | 温度阈值设置应答，9 字节应答体，回送当前生效上下限 |
| 下行 | `0x8001` | 平台通用应答；终端只打印前 3 次会话内的确认结果，不再回包 |
| 下行 | `0x8811` | 样品箱门开报警/解除；同时支持标准帧和实测平台的短帧兼容解析 |
| 下行 | `0x8812` | 风扇开关遥控；1=开，0=关 |
| 下行 | `0x8813` | 报警电话号码，提取数字字符写入状态并保存到 `settings.txt` |
| 下行 | `0x8818` | 作业状态：0=解除，1=疲劳驾驶，2=野外超时作业，大于 2 回失败 |
| 下行 | `0x8819` | 温度阈值设置：上限/下限为 int16 补码，单位 1/100℃；只回 `0x0019`，不再发 `0x0001` |

补充说明：

- 终端实际生成的报警标志位只有 `bit15`（蜂鸣器报警中）和 `bit2`（疲劳驾驶，仅 `work_status==1`）；状态位只有 `bit1`（定位有效）、`bit2`（南纬）、`bit3`（西经）、`bit22`（门开）、`bit23`（风扇开）。数据指令集中列出的火焰、可燃气体、光照异常、舱门等其他位属于平台协议定义的其他终端场景，本终端不主动产生。
- 平台门开报警 `0x8811` 与本机门开超时报警都通过蜂鸣器体现；箱门关闭后，`sensor` 在下一轮采集（200ms 内）自动清除这两种开门报警。
- 风扇输出逻辑为 `温度越界 || fan_remote==开`；平台下发 `0x8812=0` 关闭时，若温度仍越界，风扇仍会按温控联动开启。
- 未识别的下行消息 ID 会记录 `UNKNOWN_DOWNLINK` 事件并回 `0x0001` 失败应答；`0x0066`、`0x8816`、`0x8817` 在当前终端代码中没有实现处理。
- 协议帧不支持加密与分包，消息体长度上限 300 字节；手机号 BCD 与终端 ID BCD 来自 `config.ini` 的 12 位文本。
- `0x8819` 阈值为有符号 1/100℃：`-6.00℃` 应编码为 `-600 = 0xFDA8`。数据指令集中示例写的 `0xFDC8` 实际是 `-5.68℃`，终端按补码定义解析。
- 历史轨迹文件的日期时间按北京时间（UTC+8）解析后换算为 UTC 写入 `0x0200` 时间字段。

## 构建

需要 GCC、GNU Make、pthread 与数学库；旧工具链上 `clock_gettime` 位于 `librt`，Linux 主机构建时 Makefile 已自动追加 `-lrt`。

```sh
make                                      # 本机编译，产物 ./gtmt
make clean                                # 清理 build/ 与 gtmt
make CROSS_COMPILE=arm-none-linux-gnueabi-  # 交叉编译到 ARM 开发板
make syntax                               # 只做 -fsyntax-only 语法检查，不链接
```

源文件由 `$(wildcard src/*.c)`、`$(wildcard driver/*.c)` 自动收集，新增业务模块或驱动文件不需要改 Makefile。

无板环境可以先运行协议自检，自检不初始化硬件、不创建数据目录：

```sh
./gtmt --selftest
```

自检共 18 个检查项，覆盖心跳帧解析与重建、转义/反转义、0x0200 定位样例解析、0x8819 阈值解析、0x0019 应答体、0x0001 通用应答体以及按 `SysStatus` 组装 0x0200 报文。自检期间临时使用示例 BCD `091111222201`，返回前恢复原配置。

## 运行与联调

主机本地运行：

```sh
./gtmt                                  # 使用 ./data 作为数据目录
./gtmt --data-dir /tmp/gtmt-data        # 指定数据目录
./gtmt --host 127.0.0.1 --port 9000     # 覆盖平台地址
```

开发板上运行（详见 `docs/上机操作.txt`、`docs/命令速查.txt`）：

```sh
sh /root/boot_init.sh
cd /root
./gtmt --data-dir /root/data --host 120.27.12.200 --port 15343  # 指定平台地址
```

平台连接状态、温度、报警、消息统计可以通过 `info` 命令查看；`docs/命令速查.txt` 列出了数码管 10 页含义、全部命令和常用验证流程。

## 上板检查项与已知限制

主机侧可以完成编译、语法检查和 `--selftest`；涉及硬件的回路需要在 FS6818 开发板上确认：

1. `tools/board_init.sh` 输出中 `/dev/led`、`/dev/beep`、`/dev/relay`、`/dev/light_E`、`/dev/i2c-2`、`/dev/ttyUSB1`、`/dev/ttyUSB2` 均正常；
2. 温度读取、数码管显示、按键 A/B 翻页、三色灯节拍；
3. 箱门开关变化、平台 `0x8811` 与本机开门超时报警的蜂鸣器联动；
4. 平台连接、心跳、`0x0200` 上报、离线队列补传和 `uppath` 历史轨迹上传；
5. 平台下发 `0x8812`/`0x8813`/`0x8818`/`0x8819` 的应答与状态变化。

当前实现有以下边界：

- 只支持 IPv4，平台为单个 TCP 长连接；协议不加密、不分包；
- GPS 只解析 GGA 语句，速度与方向固定为 0；
- 历史轨迹上传不读取高程列，也不携带温度附加项；
- `0x8811` 之外的接收帧仍按严格长度和异或校验解析；
- 若进程被 `kill -9`，内核 `printk` 参数不会自动恢复，执行器状态依赖下次启动复位。
