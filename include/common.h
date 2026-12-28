#ifndef GTMT_COMMON_H
#define GTMT_COMMON_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* =====================================================================
 * 公共定义：程序标识、周期常量、报警/状态位、共享运行状态、加锁与退出控制
 * 本文件是业务层与驱动层唯一共享的"全局契约"，只允许放类型、宏与极薄的
 * 内联访问函数，不允许放任何业务逻辑实现。
 * ===================================================================== */

/* 程序名称与版本（--version 输出、日志抬头使用）。 */
#define APP_NAME                "地质样品运输监控终端"
#define APP_VERSION             "1.0.0"

/* ---------------------------------------------------------------
 * 周期常量（单位：毫秒）
 * --------------------------------------------------------------- */

/* 传感器采集与联动周期：200ms。门状态、温度、平台下发报警需尽快体现
 * 在数码管与执行器上，因此采集周期短于上报周期。 */
#define SENSOR_SAMPLE_PERIOD_MS 200U

/* 风扇温控判定周期。 */
#define FAN_CTRL_PERIOD_MS      200U

/* 报警判定周期。 */
#define ALARM_PERIOD_MS         200U

/* 指示灯节拍刷新周期：节拍最小单元为 50ms，10ms 轮询可保证不丢拍。 */
#define INDICATOR_TICK_MS       10U

/* 按键扫描与数码管静默刷新周期。 */
#define LED_KEY_TICK_MS         20U

/* 数码管当前页数值静默刷新周期（不打印控制台）。 */
#define LED_KEY_LIVE_MS         100U

/* 无按键操作后退出设置状态（转入自动轮播）的超时时间。 */
#define LED_KEY_TIMEOUT_MS      10000U

/* 自动轮播时每页停留时间。 */
#define LED_KEY_ROTATE_MS       3000U

/* 网络线程主循环最小间隔。 */
#define UPLOAD_LOOP_MS          30U

/* status.json 写入周期：1 秒一次，避免频繁写 Flash/NFS。 */
#define STATUS_JSON_PERIOD_MS   1000U

/* 温度报警标志位（SysStatus.alarm_bits / 上行报文报警标志）。 */
#define ALARM_BIT_NONE          0u
#define ALARM_BIT_FATIGUE       (1u << 2)   /* 疲劳驾驶（平台 0x8818=1） */
#define ALARM_BIT_BUZZER        (1u << 15)  /* 本终端蜂鸣器报警中 */

/* 定位状态位（SysStatus.status_bits / 上行报文状态位）。 */
#define STATUS_BIT_NONE         0u
#define STATUS_BIT_GPS_VALID    (1u << 1)   /* 定位有效 */
#define STATUS_BIT_LAT_SOUTH    (1u << 2)   /* 纬度为南纬（负值） */
#define STATUS_BIT_LON_WEST     (1u << 3)   /* 经度为西经（负值） */
#define STATUS_BIT_DOOR_OPEN    (1u << 22)  /* 样品箱门开启 */
#define STATUS_BIT_FAN_ON       (1u << 23)  /* 风扇运转中 */

/* 平台下发的作业状态（0x8818）取值。 */
#define WORK_STATUS_NONE        0   /* 无 */
#define WORK_STATUS_FATIGUE     1   /* 疲劳驾驶 */
#define WORK_STATUS_FIELD       2   /* 野外超时作业 */

/* 平台下发的风扇遥控状态（SysStatus.fan_remote）取值。 */
#define FAN_REMOTE_AUTO         (-1)    /* 跟随温度自动联动 */
#define FAN_REMOTE_OFF          0       /* 平台强制关闭 */
#define FAN_REMOTE_ON           1       /* 平台强制开启 */

/* 温度单位说明：全程使用 1/100℃ 的整数（centi-degree），
 * 与平台协议 0x8819 的 int16 阈值、数码管两位小数显示保持一致，
 * 避免浮点在阈值比较时产生误差。 */

/* ---------------------------------------------------------------
 * 共享运行状态
 * 全部业务线程通过 GTMT_STATUS_LOCK()/GTMT_STATUS_UNLOCK() 保护访问，
 * 需要整体一致的场景请使用 status_snapshot() 取快照。
 * --------------------------------------------------------------- */
typedef struct {
    /* ---- 传感器采样值 ---- */
    int      temp_centi;        /* 样品箱温度，单位 1/100℃ */
    int      temp_valid;        /* 温度是否有效：1 有效，0 本次未采到 */
    int      door_open;         /* 样品箱门：1 开启，0 关闭 */
    int      gps_ok;            /* GPS 定位：1 有效，0 无效 */

    /* ---- 定位信息 ---- */
    double   lat;               /* 纬度，度，正北负南 */
    double   lon;               /* 经度，度，正东负西 */
    int      alt_m;             /* 海拔，米 */
    double   speed_kph;         /* 速度，km/h */
    int      direction;         /* 方向角，0~359 度 */
    int      sats;              /* 参与定位的卫星数 */

    /* ---- 网络与里程 ---- */
    int      net_ok;            /* 平台连接：1 在线，0 离线 */
    uint32_t mileage_dm;        /* 累计里程，单位 1/10 km */

    /* ---- 报警阈值（运行中可被平台 0x8819 改写） ---- */
    int      temp_upper;        /* 温度上限，1/100℃ */
    int      temp_lower;        /* 温度下限，1/100℃ */

    /* ---- 执行器与平台下发状态 ---- */
    int      fan_on;            /* 风扇实际输出：1 开，0 关 */
    int      fan_remote;        /* 平台遥控：FAN_REMOTE_AUTO/OFF/ON */
    int      remote_door_alarm; /* 平台 0x8811 开门报警：1 报警中，0 无 */
    int      local_door_alarm;  /* 本机兜底：箱门持续开启超过 door_hint_sec 秒自动报警 */
    int      work_status;       /* 平台 0x8818 作业状态：WORK_STATUS_* */
    int      buzzer_on;         /* 蜂鸣器实际输出：1 鸣响，0 停止 */

    /* ---- 派生判定量（由 sensor 模块统一计算） ---- */
    int      temp_high;         /* 超上限：1 是，0 否 */
    int      temp_low;          /* 超下限：1 是，0 否 */
    int      temp_alarm;        /* 温度越界：1 是，0 否 */
    int      alarm_active;      /* 综合报警：温度越界 / 平台或本机开门报警 / 作业状态 */
    uint32_t alarm_bits;        /* 报警标志字，ALARM_BIT_* */
    uint32_t status_bits;       /* 状态位字，STATUS_BIT_* */
    int      force_report;      /* 状态变化立即补报标志：1 需补报 */

    /* ---- 业务信息 ---- */
    char     active_batch[32];  /* 进行中批次号，"-" 表示无 */
    char     batch_route[96];   /* 进行中批次路线/目的地，"-" 表示无 */
    char     phone[13];         /* 报警电话号码，11 位数字字符串 */

    /* ---- 运行统计 ---- */
    int      startup_done;      /* 首轮采集完成：1 完成（指示灯退出启动态的前置条件） */
    uint32_t uploads_ok;        /* 位置报文成功上行帧数 */
    uint32_t uploads_queued;    /* 位置报文进入离线队列帧数 */
    uint32_t frames_tx;         /* 累计发送帧数（含心跳/应答） */
    uint32_t frames_rx;         /* 累计接收合法帧数 */
    uint32_t rx_errors;         /* 接收解析错误次数 */
    int64_t  last_upload_ms;    /* 最近一次位置上报时刻（单调毫秒） */
    int64_t  last_heartbeat_ms; /* 最近一次心跳时刻（单调毫秒） */
    int64_t  last_record_ms;    /* 最近一次本地记录时刻（单调毫秒） */
    int64_t  door_open_since_ms;/* 箱门本次开启的起始时刻，0 表示门已关闭 */
    int64_t  now_ms;            /* 最近一次采样时刻（单调毫秒） */
} SysStatus;

extern SysStatus g_sys_status;
extern pthread_mutex_t g_status_mutex;

/* 访问 g_sys_status 前必须成对使用以下宏加锁。 */
#define GTMT_STATUS_LOCK()      pthread_mutex_lock(&g_status_mutex)
#define GTMT_STATUS_UNLOCK()    pthread_mutex_unlock(&g_status_mutex)

/* 初始化共享状态与互斥锁（main 在起线程前调用一次）。 */
void status_init(void);

/* 取共享状态的完整快照，out 为调用者提供的缓冲区。
 * 参数：out —— 输出快照指针，不能为 NULL。
 * 说明：内部加锁后整体复制，保证调用者看到同一时刻的一致数据。 */
void status_snapshot(SysStatus *out);

/* ---------------------------------------------------------------
 * 运行控制
 * g_app_running 为 1 表示各业务线程继续工作，置 0 后所有线程在下一轮
 * 循环退出。command_loop() 返回时由 main 置 0，避免依赖信号处理。
 * --------------------------------------------------------------- */
extern volatile int g_app_running;

/* 查询运行标志：1 继续运行，0 应退出。
 * 返回值：int —— 当前运行标志。 */
int  app_is_running(void);

/* 请求所有业务线程停止（置 g_app_running=0，线程安全，可重复调用）。 */
void app_request_exit(void);

#endif /* GTMT_COMMON_H */
