/* upload.c - 业务层：平台通信（TCP 长连接 + 协议收发 + 历史轨迹补传）
 *
 * 对应实现：geosample-terminal/src/net.c 的单线程网络循环。为便于阅读与复用，
 * 把原来的一个巨型循环与巨型 switch 拆成下列 static 小函数：
 *   - 链路：link_down()、link_state_sync()、try_connect()
 *   - 上行：raw_send()、send_heartbeat()、send_position_report()、
 *           send_generic_ack()、send_temp_ack()
 *   - 下行：handle_plat_ack()/handle_door_alarm()/handle_fan_switch()/
 *           handle_phone_set()/handle_work_status()/handle_temp_set()、
 *           handle_pass_through()、handle_unknown_downlink()、dispatch_downlink()
 *   - 接收：recv_pump()、process_rx()
 *   - 调度：send_heartbeat_if_due()、realtime_report()、upload_once()
 *   - 历史轨迹：all_digits()、parse_path_line()、path_job_is_active()、
 *               path_finish()、step_path()
 *
 * 协议字节（帧结构、消息 ID、流水号规则、应答结果值、打印文案、事件码）与
 * 调度周期（重连 2000ms、接收超时 40ms、补传/轨迹 120ms、主循环 30ms）均与
 * net.c 保持一致，未做任何"改进"。
 *
 * 传输层只经 driver/drv_net.h：drv_net_send() 返回 -1 时驱动已自动关闭连接，
 * drv_net_recv() 返回 0 表示对端关闭或链路错误（驱动同样已关闭）。因此本模块
 * 用 g_link_up 镜像链路状态，并在每轮循环开头用 link_state_sync() 把"驱动侧
 * 已断开"统一同步为一次 NET_DOWN 记录，避免重复记录或状态不一致。
 *
 * 目标平台只有 Linux/ARM，不含任何平台条件编译分支。
 */

#include "upload.h"

#include "common.h"
#include "config.h"
#include "proto.h"
#include "store.h"
#include "util.h"

#include "driver/drv_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* 接收缓冲长度：容纳多帧粘包，同时也是"异常数据残留清零"的判定阈值。 */
#define UPLOAD_RX_BUF          2048

/* 离线补传时单帧缓冲长度（与 store_offline_push 的单帧上限一致）。 */
#define UPLOAD_FLUSH_FRAME     1200

/* 历史轨迹文件路径缓冲长度与单行长度。 */
#define UPLOAD_JOB_PATH        600
#define UPLOAD_PATH_LINE       256

/* 历史轨迹待发帧缓冲长度（单点 0x0200 帧转义后远小于该值）。 */
#define UPLOAD_PATH_FRAME      256

/* 单个链路会话内最多处理并打印的 0x8001 平台通用应答次数，超出后静默忽略。 */
#define UPLOAD_PLAT_ACK_MAX    3

/* 当前接收缓冲及其已收字节数（按 0x7E 找帧头，允许半包残留）。 */
static uint8_t  g_rx[UPLOAD_RX_BUF];
static int      g_rx_len;

/* 上行消息流水号（自增且跳过 0）。 */
static uint16_t g_tx_seq;

/* 链路状态镜像：1 本模块认为已连接；0 未连接或驱动已断开。 */
static int      g_link_up;

/* 当前链路会话已处理/打印的 0x8001 平台通用应答次数（连接/断开时复位）。 */
static int      g_plat_ack_cnt;

/* 调度时刻（单调毫秒）：下次重连、上次位置上报、上次心跳、下次离线补传。 */
static uint64_t g_next_conn_ms;
static uint64_t g_last_rep_ms;
static uint64_t g_last_hb_ms;
static uint64_t g_next_flush_ms;

/* 历史轨迹补传任务状态，由 g_path_lock 保护。 */
static struct {
    int  active;                    /* 1 上传中；0 空闲 */
    int  done;                      /* 1 上一次任务已结束 */
    int  sent;                      /* 已成功发送的点数 */
    char path[UPLOAD_JOB_PATH];     /* 轨迹文件路径 */
} g_path_job;

/* 历史轨迹任务互斥锁：静态初始化，避免依赖 init 调用顺序。 */
static pthread_mutex_t g_path_lock = PTHREAD_MUTEX_INITIALIZER;

/* 轨迹文件句柄与"待发送帧"（先组帧挂起，下一轮再发，保证逐点限速）。 */
static FILE    *g_path_fp;
static uint8_t  g_path_pending[UPLOAD_PATH_FRAME];
static size_t   g_path_pending_len;
static uint64_t g_last_path_ms;
static int      g_path_open_failed;     /* 1 已尝试打开并失败，避免反复重试 */

/* ------------------------------------------------------------------
 * set_net_ok —— 更新共享状态里的平台在线标志
 * 功能：把 g_sys_status.net_ok 同步为本次链路状态，供命令行与指示灯使用。
 * 参数：int ok —— 1 在线；0 离线。
 * 返回值：无（void）。
 * 核心逻辑：GTMT_STATUS_LOCK() 内单字段赋值，GTMT_STATUS_UNLOCK() 解锁。
 * 注意：必须成对加解锁；只改 net_ok 一个字段，不做任何 I/O 与日志。
 * ------------------------------------------------------------------ */
static void set_net_ok(int ok)
{
    GTMT_STATUS_LOCK();
    g_sys_status.net_ok = ok;
    GTMT_STATUS_UNLOCK();
}

/* ------------------------------------------------------------------
 * next_seq —— 取下一个上行消息流水号
 * 功能：生成 0x0001~0xFFFF 的流水号，供心跳/位置/应答共用。
 * 参数：无。
 * 返回值：uint16_t —— 自增后的流水号，永远不会是 0。
 * 核心逻辑：g_tx_seq++ 后若回绕成 0 则改成 1。
 * 注意：不保证线程安全（只在网络线程内被调用，与原实现一致）；
 *       流水号回绕后无需与平台同步，平台按"流水号+消息 ID"对应应答。
 * ------------------------------------------------------------------ */
static uint16_t next_seq(void)
{
    g_tx_seq++;
    if (g_tx_seq == 0) g_tx_seq = 1;
    return g_tx_seq;
}

/* ------------------------------------------------------------------
 * link_down —— 记录并进入离线状态
 * 功能：关闭连接、清接收缓冲、置离线标志，并写日志与 NET_DOWN 事件。
 * 参数：const char *why —— 断开原因文案，NULL 时按"未知"输出。
 * 返回值：无（void）。
 * 核心逻辑：已离线时直接返回（幂等，避免重复记录）；否则关连接 ->
 *           清 g_rx_len -> net_ok=0 -> 打印"[网络] 连接已断开(...)" ->
 *           记录 WARN/NET/NET_DOWN 事件。
 * 注意：drv_net_close() 是幂等的，驱动可能已因发送失败自行关闭；
 *       断开后本模块进入"重连 + 离线缓存"模式，位置报文由 raw_send()
 *       的 allow_queue 分支落盘；历史轨迹任务保持 active，等待重连后续传。
 * ------------------------------------------------------------------ */
static void link_down(const char *why)
{
    if (!g_link_up) return;

    drv_net_close();
    g_link_up = 0;
    g_rx_len = 0;
    g_plat_ack_cnt = 0;
    set_net_ok(0);
    log_line("[网络] 连接已断开(%s)，进入重连与离线缓存模式", why ? why : "未知");
    store_event("WARN", "NET", "NET_DOWN", "平台连接断开: %s", why ? why : "未知");
}

/* ------------------------------------------------------------------
 * link_state_sync —— 把驱动侧链路状态同步到本模块
 * 功能：驱动因发送失败等原因自行关闭连接后，补一次 NET_DOWN 记录。
 * 参数：无。
 * 返回值：无（void）。
 * 核心逻辑：g_link_up 为 1 但 drv_net_is_connected() 为 0 时调用
 *           link_down("对端关闭或链路错误")。
 * 注意：drv_net.h 约定 send 失败会自动关闭连接，而历史轨迹补传的发送失败
 *       在原实现里是"静默重试"（不立即断开）；为了既保持原实现的日志文案，
 *       又避免 g_link_up 与驱动长期失配导致永不重连，这里统一在下一轮循环
 *       开头按"对端关闭或链路错误"补记一次断开——与原实现由下一次 recv
 *       返回 0 触发 net_close() 的时序一致。
 * ------------------------------------------------------------------ */
static void link_state_sync(void)
{
    if (g_link_up && !drv_net_is_connected()) {
        link_down("对端关闭或链路错误");
    }
}

/* ------------------------------------------------------------------
 * raw_send —— 发送一帧（可选离线入队）
 * 功能：统一的上行发送出口，负责统计与离线缓存，不负责组帧。
 * 参数：const uint8_t *frame —— 已转义的整帧；size_t len —— 帧字节数；
 *       int is_report —— 1 表示位置报文（额外统计 uploads_ok/last_upload_ms）；
 *       int allow_queue —— 1 允许离线入队；0 丢弃（心跳/应答不缓存）。
 * 返回值：int —— 1 已在线发出；-1 已进入离线队列；0 未发出且未入队（丢弃）。
 * 核心逻辑：在线时 drv_net_send()：成功则统计 frames_tx（位置报文再加
 *           uploads_ok 与 last_upload_ms）并返回 1；失败则 link_down("发送失败")；
 *           随后若 allow_queue 且 store_offline_push() 成功，统计 frames_tx
 *           （位置报文计入 uploads_queued）并返回 -1；入队失败打印丢弃日志。
 * 注意：
 *   - 所有 g_sys_status 统计字段都在 GTMT_STATUS_LOCK() 内成对更新；
 *   - 是否"在线"只看 g_link_up，避免每次发送都探测驱动；
 *   - 离线队列满（g_cfg.offline_max）时本帧丢弃，只打印一行日志，不重试。
 * ------------------------------------------------------------------ */
static int raw_send(const uint8_t *frame, size_t len, int is_report, int allow_queue)
{
    if (g_link_up) {
        if (drv_net_send(frame, len) == 0) {
            GTMT_STATUS_LOCK();
            g_sys_status.frames_tx++;
            if (is_report) {
                g_sys_status.uploads_ok++;
                g_sys_status.last_upload_ms = (int64_t)util_now_ms();
            }
            GTMT_STATUS_UNLOCK();
            return 1;
        }
        link_down("发送失败");
    }
    if (allow_queue) {
        if (store_offline_push(frame, len)) {
            GTMT_STATUS_LOCK();
            g_sys_status.frames_tx++;
            if (is_report) g_sys_status.uploads_queued++;
            GTMT_STATUS_UNLOCK();
            return -1;                  /* 已入离线队列 */
        }
        log_line("[网络] 离线缓存已满或写入失败，本帧丢弃");
    }
    return 0;
}

/* ------------------------------------------------------------------
 * send_heartbeat —— 发送 0x0002 终端心跳
 * 功能：组一帧无消息体的心跳并发往平台。
 * 参数：无。
 * 返回值：无（void）。
 * 核心逻辑：proto_build(..., MSG_HEARTBEAT, next_seq(), NULL, 0)，组帧成功后
 *           raw_send(frame, n, 0, 0)（心跳不缓存）。
 * 注意：组帧失败（手机号/终端 ID BCD 非法）时静默放弃，不影响主循环；
 *       心跳只用于保活，不携带任何业务字段。
 * ------------------------------------------------------------------ */
static void send_heartbeat(void)
{
    uint8_t frame[64];
    size_t n;

    n = proto_build(frame, sizeof(frame), MSG_HEARTBEAT, next_seq(), NULL, 0);
    if (n) raw_send(frame, n, 0, 0);
}

/* ------------------------------------------------------------------
 * send_position_report —— 发送 0x0200 位置汇报
 * 功能：按当前状态快照组 0x0200 报文并上行（离线时自动入队）。
 * 参数：无。
 * 返回值：无（void）。
 * 核心逻辑：status_snapshot() 取一致快照 -> proto_build_0200()（时间为
 *           time(NULL) 的 UTC）-> proto_build(MSG_POS_REPORT) ->
 *           raw_send(frame, n, 1, 1)（is_report=1、允许离线入队）。
 * 注意：快照在加锁内整体复制，报文内各字段来自同一时刻；
 *       组帧失败时静默放弃；温度无效时 proto_build_0200 自动省略 0xE1 项。
 * ------------------------------------------------------------------ */
static void send_position_report(void)
{
    SysStatus s;
    uint8_t body[64], frame[256];
    uint16_t bl, seq;
    size_t n;

    status_snapshot(&s);
    bl = proto_build_0200(body, sizeof(body), &s, time(NULL));
    seq = next_seq();
    n = proto_build(frame, sizeof(frame), MSG_POS_REPORT, seq, body, bl);
    if (n) raw_send(frame, n, 1, 1);
}

/* ------------------------------------------------------------------
 * send_generic_ack —— 发送 0x0001 终端通用应答
 * 功能：对平台下行指令回送"已处理"或"处理失败"。
 * 参数：uint16_t ack_id —— 被应答指令的消息 ID；
 *       uint16_t ack_seq —— 被应答指令的流水号（原样回填）；
 *       uint8_t result —— 0 成功；1 失败。
 * 返回值：无（void）。
 * 核心逻辑：proto_build_0001() 生成 5 字节应答体，再按 MSG_TERM_ACK
 *           组帧，raw_send(..., 0, 0) 直接发送（应答不缓存）。
 * 注意：应答体长度固定写 5；result 语义与平台一致，非 0 即失败。
 * ------------------------------------------------------------------ */
static void send_generic_ack(uint16_t ack_id, uint16_t ack_seq, uint8_t result)
{
    uint8_t body[8], frame[96];
    size_t n;

    proto_build_0001(body, ack_seq, ack_id, result);
    n = proto_build(frame, sizeof(frame), MSG_TERM_ACK, next_seq(), body, 5);
    if (n) raw_send(frame, n, 0, 0);
}

/* ------------------------------------------------------------------
 * send_temp_ack —— 发送 0x0019 温度阈值设置应答
 * 功能：回送 0x8819 的处理结果与"当前生效"的温度上下限。
 * 参数：uint16_t ack_seq —— 被应答指令的流水号；
 *       uint8_t result —— 0 成功；1 失败；
 *       int upper/lower —— 当前生效阈值，1/100℃（失败时为旧值）。
 * 返回值：无（void）。
 * 核心逻辑：proto_build_0019() 生成 9 字节应答体，按 MSG_TEMP_ACK 组帧后
 *           raw_send(..., 0, 0) 直接发送。
 * 注意：0x8819 只回 0x0019，不再重复发 0x0001（与原实现一致）；
 *       失败时回送的必须是仍然生效的旧阈值，由调用方保证。
 * ------------------------------------------------------------------ */
static void send_temp_ack(uint16_t ack_seq, uint8_t result, int upper, int lower)
{
    uint8_t body[9], frame[96];
    size_t n;

    proto_build_0019(body, ack_seq, result, upper, lower);
    n = proto_build(frame, sizeof(frame), MSG_TEMP_ACK, next_seq(), body, 9);
    if (n) raw_send(frame, n, 0, 0);
}

/* ------------------------------------------------------------------
 * handle_plat_ack —— 处理 0x8001 平台通用应答
 * 功能：打印平台对终端上行报文的确认结果，失败时记录事件。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：同一链路会话内最多处理 UPLOAD_PLAT_ACK_MAX(3) 次，超出后直接
 *           返回（静默忽略）；消息体长度小于 5 时打印长度异常并返回；否则取
 *           应答流水号、应答 ID 与结果：结果 0 打印"成功"，非 0 打印
 *           "失败(n)"并记录 WARN/PLATFORM/ACK_FAIL 事件。
 * 注意：本指令是平台对本终端报文的应答，终端不再回任何应答（避免应答风暴）；
 *       长度不足属非法帧，只记录日志、不影响链路；
 *       计数在链路断开/重连与 upload_init()/upload_deinit() 中复位。
 * ------------------------------------------------------------------ */
static void handle_plat_ack(const ProtoFrame *f)
{
    const uint8_t *b = f->body;
    uint16_t bl = f->body_len;
    uint16_t as, aid;
    uint8_t res;

    if (g_plat_ack_cnt >= UPLOAD_PLAT_ACK_MAX) return;
    g_plat_ack_cnt++;

    if (bl < 5) {
        log_line("[平台] 0x8001 通用应答长度异常(%u)", bl);
        return;
    }
    as = proto_get_u16(b);
    aid = proto_get_u16(b + 2);
    res = b[4];
    if (res == 0) {
        log_line("[平台] 通用应答 0x8001: 流水号=%u 应答ID=0x%04X 结果=成功", as, aid);
    } else {
        log_line("[平台] 通用应答 0x8001: 流水号=%u 应答ID=0x%04X 结果=失败(%u)", as, aid, res);
        store_event("WARN", "PLATFORM", "ACK_FAIL", "应答ID=0x%04X 结果=%u", aid, res);
    }
}

/* ------------------------------------------------------------------
 * handle_door_alarm —— 处理 0x8811 平台下发样品箱门开报警
 * 功能：把平台的"开门报警/解除报警"落到共享状态，供报警与蜂鸣器联动。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：消息体不足 1 字节时回失败应答；否则取 b[0] 转 0/1 写入
 *           remote_door_alarm 并置 force_report=1，打印日志、记录
 *           INFO/PLATFORM/DOWN_DOOR_ALARM 事件，最后回成功应答。
 * 注意：只改状态标志，蜂鸣器由 alarm 模块依据状态驱动（本模块不下发硬件）；
 *       force_report 让位置报文下一轮立即带上新的报警标志。
 * ------------------------------------------------------------------ */
static void handle_door_alarm(const ProtoFrame *f)
{
    int on;

    if (f->body_len < 1) {
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    on = f->body[0] ? 1 : 0;
    GTMT_STATUS_LOCK();
    g_sys_status.remote_door_alarm = on;
    g_sys_status.force_report = 1;
    GTMT_STATUS_UNLOCK();
    log_line("[平台] 下发样品箱门开报警(0x8811=%d): %s", on, on ? "启动蜂鸣器报警" : "解除报警");
    store_event("INFO", "PLATFORM", "DOWN_DOOR_ALARM", "0x8811=%d %s", on,
                on ? "下发开门报警" : "解除开门报警");
    send_generic_ack(f->msg_id, f->seq, 0);
}

/* ------------------------------------------------------------------
 * handle_fan_switch —— 处理 0x8812 平台下发风扇开关
 * 功能：把平台遥控指令写入 fan_remote（FAN_REMOTE_OFF/ON）。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：消息体不足 1 字节回失败应答；否则 b[0] 转 0/1 写入
 *           fan_remote 并置 force_report，打印日志（关闭时追加"温度越界
 *           仍自动联动"提示）、记录 DOWN_FAN 事件，回成功应答。
 * 注意：本模块只写遥控意图，实际风扇输出由 fan_ctrl 模块按温度与遥控
 *       共同决定；FAN_REMOTE_OFF(0)/FAN_REMOTE_ON(1) 与协议取值一致。
 * ------------------------------------------------------------------ */
static void handle_fan_switch(const ProtoFrame *f)
{
    int on;

    if (f->body_len < 1) {
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    on = f->body[0] ? 1 : 0;
    GTMT_STATUS_LOCK();
    g_sys_status.fan_remote = on;
    g_sys_status.force_report = 1;
    GTMT_STATUS_UNLOCK();
    log_line("[平台] 下发风扇开关(0x8812=%d): %s%s", on, on ? "风扇开启" : "风扇关闭",
             on ? "" : "（温度越界时仍自动联动）");
    store_event("INFO", "PLATFORM", "DOWN_FAN", "0x8812=%d %s", on, on ? "风扇开" : "风扇关");
    send_generic_ack(f->msg_id, f->seq, 0);
}

/* ------------------------------------------------------------------
 * handle_phone_set —— 处理 0x8813 平台下发报警电话号码
 * 功能：从消息体提取数字字符组成电话号码，写入状态并持久化。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：消息体不足 1 字节回失败应答；逐字节收集 '0'..'9'（最多 11 位，
 *           遇 0x00 提前结束），非数字字符直接跳过；一个数字都没取到则回
 *           失败应答；否则写入 g_sys_status.phone，读出当前阈值后在锁外
 *           store_settings_save()，打印日志、记录 DOWN_PHONE 事件并回成功应答。
 * 注意：phone 缓冲 13 字节（11 位数字 + 结尾 0 + 余量），n<12 保证不越界；
 *       持久化放到锁外，避免持锁做文件 I/O。
 * ------------------------------------------------------------------ */
static void handle_phone_set(const ProtoFrame *f)
{
    const uint8_t *b = f->body;
    uint16_t bl = f->body_len;
    char phone[13];
    int i, n = 0;

    if (bl < 1) {
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    for (i = 0; i < (int)bl && n < 12; i++) {
        if (b[i] >= '0' && b[i] <= '9') phone[n++] = (char)b[i];
        else if (b[i] == 0) break;
    }
    phone[n] = '\0';
    if (n == 0) {
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    GTMT_STATUS_LOCK();
    snprintf(g_sys_status.phone, sizeof(g_sys_status.phone), "%s", phone);
    {
        int up = g_sys_status.temp_upper;
        int lo = g_sys_status.temp_lower;

        GTMT_STATUS_UNLOCK();
        store_settings_save(up, lo, phone);
    }
    log_line("[平台] 下发报警电话号码(0x8813): %s", phone);
    store_event("INFO", "PLATFORM", "DOWN_PHONE", "电话号码=%s", phone);
    send_generic_ack(f->msg_id, f->seq, 0);
}

/* ------------------------------------------------------------------
 * handle_work_status —— 处理 0x8818 平台下发作业状态
 * 功能：写入 WORK_STATUS_*（0 无 / 1 疲劳驾驶 / 2 野外超时作业）。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：消息体不足 1 字节回失败应答；取值大于 2 时打印"参数非法"并回
 *           失败应答；合法则写入 work_status、置 force_report，打印状态文案、
 *           记录 DOWN_WORK 事件并回成功应答。
 * 注意：越界值被拒绝而不是截断，避免平台语义被误改；
 *       疲劳驾驶会通过 proto_build_0200 转成报警标志 bit2 上报。
 * ------------------------------------------------------------------ */
static void handle_work_status(const ProtoFrame *f)
{
    int v;

    if (f->body_len < 1) {
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    v = f->body[0];
    if (v > 2) {
        log_line("[平台] 0x8818 参数非法(%d)，应答失败", v);
        send_generic_ack(f->msg_id, f->seq, 1);
        return;
    }
    GTMT_STATUS_LOCK();
    g_sys_status.work_status = v;
    g_sys_status.force_report = 1;
    GTMT_STATUS_UNLOCK();
    log_line("[平台] 下发作业状态(0x8818=%d): %s", v,
             v == 0 ? "解除" : (v == 1 ? "疲劳驾驶" : "野外超时作业"));
    store_event("INFO", "PLATFORM", "DOWN_WORK", "0x8818=%d", v);
    send_generic_ack(f->msg_id, f->seq, 0);
}

/* ------------------------------------------------------------------
 * handle_temp_set —— 处理 0x8819 平台下发温度阈值
 * 功能：校验并生效新的温度上下限，回 0x0019 应答（不回 0x0001）。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 消息体不足 4 字节：取当前阈值 -> 打印"长度异常"-> 回 0x0019(result=1)；
 *   2) 按有符号 WORD 解析上限(upper)、下限(lower)；
 *   3) 合法性判定 upper > lower && upper <= 10000 && lower >= -4000：
 *      合法则在锁内改 temp_upper/temp_lower 并置 force_report，锁外打印
 *      "已生效"日志、记录 TEMP_SET 事件、按快照里的报警电话号码
 *      store_settings_save() 持久化；
 *      非法则保持原阈值，打印"[告警] ...设置失败，保持原阈值"并记录
 *      WARN/PLATFORM/TEMP_SET_REJECT 事件；
 *   4) 无论成功失败，都用"当前生效阈值"回 0x0019（成功 result=0，失败 result=1）。
 * 注意：阈值单位 1/100℃，按 int16 补码解析（0xFDC8 = -5.68℃，不是 -6.00℃）；
 *       持久化放在锁外，避免持锁写文件；失败时回送的必须是旧阈值，
 *       平台据此判断指令未生效。
 * ------------------------------------------------------------------ */
static void handle_temp_set(const ProtoFrame *f)
{
    const uint8_t *b = f->body;
    uint16_t bl = f->body_len;
    int upper, lower, cur_up, cur_lo, ok = 0;

    if (bl < 4) {
        GTMT_STATUS_LOCK();
        cur_up = g_sys_status.temp_upper;
        cur_lo = g_sys_status.temp_lower;
        GTMT_STATUS_UNLOCK();
        log_line("[平台] 0x8819 长度异常，0x0019 应答失败");
        send_temp_ack(f->seq, 1, cur_up, cur_lo);
        return;
    }
    upper = (int)(int16_t)proto_get_u16(b);
    lower = (int)(int16_t)proto_get_u16(b + 2);
    GTMT_STATUS_LOCK();
    if (upper > lower && upper <= 10000 && lower >= -4000) {
        int old_up = g_sys_status.temp_upper;
        int old_lo = g_sys_status.temp_lower;

        g_sys_status.temp_upper = upper;
        g_sys_status.temp_lower = lower;
        g_sys_status.force_report = 1;
        ok = 1;
        cur_up = upper;
        cur_lo = lower;
        GTMT_STATUS_UNLOCK();
        {
            char us[16], ls[16], ous[16], ols[16];
            SysStatus s;

            temp_to_str(upper, us, sizeof(us));
            temp_to_str(lower, ls, sizeof(ls));
            temp_to_str(old_up, ous, sizeof(ous));
            temp_to_str(old_lo, ols, sizeof(ols));
            log_line("[平台] 下发温度阈值(0x8819): 上限 %s℃ 下限 %s℃ (原 %s~%s℃)，已生效",
                     us, ls, ous, ols);
            store_event("INFO", "PLATFORM", "TEMP_SET", "阈值 %s~%s℃ -> %s~%s℃",
                        ols, ous, ls, us);
            status_snapshot(&s);
            store_settings_save(upper, lower, s.phone);
        }
    } else {
        cur_up = g_sys_status.temp_upper;
        cur_lo = g_sys_status.temp_lower;
        GTMT_STATUS_UNLOCK();
        log_line("[告警] 平台下发温度阈值非法(上限 %d 下限 %d, 单位0.01℃)，设置失败，保持原阈值",
                 upper, lower);
        store_event("WARN", "PLATFORM", "TEMP_SET_REJECT", "非法阈值 upper=%d lower=%d",
                    upper, lower);
    }
    /* 0x0019: 成功/失败均回送当前生效阈值; 不再重复发 0x0001 */
    send_temp_ack(f->seq, ok ? 0 : 1, cur_up, cur_lo);
}

/* ------------------------------------------------------------------
 * handle_pass_through —— 处理 0x8816/0x8817（仅做通用应答）
 * 功能：门禁应答与电子锁控制本课题不实现具体动作，只回成功应答。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：打印"收到 0x???? 指令，本课题仅做通用应答"后回 result=0。
 * 注意：不做长度校验（原实现同样忽略消息体），应答的 ack_id 用的是
 *       原指令的消息 ID，便于平台侧对应。
 * ------------------------------------------------------------------ */
static void handle_pass_through(const ProtoFrame *f)
{
    log_line("[平台] 收到 0x%04X 指令，本课题仅做通用应答", f->msg_id);
    send_generic_ack(f->msg_id, f->seq, 0);
}

/* ------------------------------------------------------------------
 * handle_unknown_downlink —— 处理未支持的下行消息 ID
 * 功能：打印并记录未知下行指令，回失败应答。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：打印消息 ID 与消息体长度，记录 WARN/PROTO/UNKNOWN_DOWNLINK
 *           事件，再回 result=1 的通用应答。
 * 注意：未知消息按协议要求也必须应答，否则平台侧会重发；
 *       应答失败不影响链路，也不缓存。
 * ------------------------------------------------------------------ */
static void handle_unknown_downlink(const ProtoFrame *f)
{
    log_line("[平台] 收到未支持的下行消息 ID=0x%04X (%u 字节)，应答失败",
             f->msg_id, f->body_len);
    store_event("WARN", "PROTO", "UNKNOWN_DOWNLINK", "msg_id=0x%04X len=%u",
                f->msg_id, f->body_len);
    send_generic_ack(f->msg_id, f->seq, 1);
}

/* ------------------------------------------------------------------
 * dispatch_downlink —— 下行指令分发
 * 功能：按消息 ID 把已解析帧分派到具体的处理函数。
 * 参数：const ProtoFrame *f —— 已解析完成的帧。
 * 返回值：无（void）。
 * 核心逻辑：switch (f->msg_id) 覆盖 0x8001/0x8811/0x8812/0x8813/0x8818/
 *           0x8819/0x8816/0x8817，其余走 handle_unknown_downlink()。
 * 注意：0x8816 与 0x8817 共用 handle_pass_through()；
 *       每个分支的处理函数内部自行负责应答（成功/失败取值见各函数注释），
 *       分发层不再补发任何应答，避免重复应答。
 * ------------------------------------------------------------------ */
static void dispatch_downlink(const ProtoFrame *f)
{
    switch (f->msg_id) {
    case MSG_PLAT_ACK:
        handle_plat_ack(f);
        break;
    case MSG_DOOR_ALARM:
        handle_door_alarm(f);
        break;
    case MSG_FAN_SWITCH:
        handle_fan_switch(f);
        break;
    case MSG_PHONE_SET:
        handle_phone_set(f);
        break;
    case MSG_WORK_STATUS:
        handle_work_status(f);
        break;
    case MSG_TEMP_SET:
        handle_temp_set(f);
        break;
    case MSG_ACCESS_ACK:
    case MSG_LOCK_CTRL:
        handle_pass_through(f);
        break;
    default:
        handle_unknown_downlink(f);
        break;
    }
}

/* ------------------------------------------------------------------
 * lenient_parse_8811 —— 0x8811 门开报警帧的兼容解析
 * 功能：真实平台下发的 0x8811 帧在实测中与 V2.1 帧长/校验略有差异
 *       （7E 间约 23 字节），标准 proto_parse 会因长度/校验不过而整帧丢弃，
 *       导致门开报警永远收不到。本函数仅针对 0x8811 做窄范围兼容解析。
 * 参数：const uint8_t *buf —— 指向以 0x7E 开头的接收缓冲；
 *       size_t len —— 缓冲中可用字节数；
 *       int *on —— 输出报警开关：1 报警，0 解除；
 *       size_t *used —— 输出本次消费的字节数（含帧尾 7E）。
 * 返回值：int —— 1 解析成功并已消费该帧；0 不是可兼容的 0x8811 帧。
 * 核心逻辑：
 *   1) 检查帧头 0x7E，逐字节反转义到临时缓冲 tmp[128]，遇下一个 0x7E 结束；
 *   2) 反转义结果不足 23 字节或消息 ID 不是 0x8811 时返回 0；
 *   3) 取消息头后的首字节 tmp[22]（无独立消息体时取帧内最后一个字节）作为开关。
 * 注意：
 *   - 只对 0x8811 放宽，其它消息仍严格按 proto_parse 校验；
 *   - 临时缓冲上限 128 字节，超长直接失败，避免越界；
 *   - 反转义遇到非法转义字节立即返回 0，不做猜测。
 * ------------------------------------------------------------------ */
static int lenient_parse_8811(const uint8_t *buf, size_t len, int *on, size_t *used)
{
    uint8_t tmp[128];
    size_t i;
    size_t tn = 0;
    int escaped = 0;
    int end = 0;
    int payload;

    if (len < 4 || buf[0] != 0x7E) return 0;
    for (i = 1; i < len && i < 160; i++) {
        uint8_t b = buf[i];

        if (b == 0x7E) {
            end = 1;
            i++;
            break;
        }
        if (tn >= sizeof(tmp)) break;
        if (escaped) {
            if (b == 0x02) tmp[tn++] = 0x7E;
            else if (b == 0x01) tmp[tn++] = 0x7D;
            else return 0;
            escaped = 0;
        } else if (b == 0x7D) {
            escaped = 1;
        } else {
            tmp[tn++] = b;
        }
    }
    if (!end || tn < 23 || tmp[0] != 0x88 || tmp[1] != 0x11) return 0;
    payload = (tn >= 24) ? tmp[22] : tmp[tn - 1];
    *on = payload ? 1 : 0;
    *used = i;
    return 1;
}

/* ------------------------------------------------------------------
 * process_rx —— 解析接收缓冲中的全部完整帧
 * 功能：在 g_rx[0..g_rx_len) 内按 0x7E 找帧头，逐帧解析并分发，最后压缩残留。
 * 参数：无（数据在 g_rx/g_rx_len）。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 跳过非 0x7E 的前导字节，定位帧头；
 *   2) proto_parse()：>0 记为一次合法帧（frames_rx++）、idx 前移并分发；
 *      0 为半包，跳出等待后续字节；-1 为非法帧时先尝试 lenient_parse_8811()
 *      兼容解析，成功则按 0x8811 处理并消费该帧，否则 rx_errors++ 后只丢弃
 *      当前这一个字节（继续找下一个 7E）；
 *   3) 把 idx 之后的残留字节 memmove 到缓冲头部并更新 g_rx_len；
 *   4) 残留达到 sizeof(g_rx)-1 时整体清零，防止垃圾数据把缓冲塞满。
 * 注意：
 *   - 半包（缺帧尾 7E）留在缓冲，下一轮 recv 追加后继续解析，不丢数据；
 *   - 粘包（一次读到多帧）由外层 while 循环逐帧消费；
 *   - 非法帧只丢 1 字节，保证帧内出现的假 7E 不会导致后续真帧被跳过；
 *   - frames_rx/rx_errors 的更新必须成对加锁。
 * ------------------------------------------------------------------ */
static void process_rx(void)
{
    int idx = 0;

    while (idx < g_rx_len) {
        ProtoFrame f;
        int r;

        while (idx < g_rx_len && g_rx[idx] != 0x7E) idx++;
        if (idx >= g_rx_len) break;
        r = proto_parse(g_rx + idx, (size_t)(g_rx_len - idx), &f);
        if (r > 0) {
            GTMT_STATUS_LOCK();
            g_sys_status.frames_rx++;
            GTMT_STATUS_UNLOCK();
            idx += r;
            dispatch_downlink(&f);
        } else if (r == 0) {
            break;                      /* 半包, 等后续字节 */
        } else {
            int l_on = 0;
            size_t l_used = 0;

            if (lenient_parse_8811(g_rx + idx, (size_t)(g_rx_len - idx), &l_on, &l_used)) {
                GTMT_STATUS_LOCK();
                g_sys_status.frames_rx++;
                g_sys_status.remote_door_alarm = l_on;
                g_sys_status.force_report = 1;
                GTMT_STATUS_UNLOCK();
                log_line("[平台] 下发样品箱门开报警(0x8811=%d, 兼容模式解析): %s",
                         l_on, l_on ? "启动蜂鸣器报警" : "解除报警");
                store_event("INFO", "PLATFORM", "DOWN_DOOR_ALARM", "0x8811=%d %s(兼容解析)",
                            l_on, l_on ? "下发开门报警" : "解除开门报警");
                idx += (int)l_used;
                continue;
            }
            GTMT_STATUS_LOCK();
            g_sys_status.rx_errors++;
            GTMT_STATUS_UNLOCK();
            idx++;                      /* 丢弃当前 7E, 继续找下一帧头 */
        }
    }
    if (idx > 0) {
        memmove(g_rx, g_rx + idx, (size_t)(g_rx_len - idx));
        g_rx_len -= idx;
    }
    if (g_rx_len >= (int)sizeof(g_rx) - 1) g_rx_len = 0; /* 异常数据残留保护 */
}

/* ------------------------------------------------------------------
 * all_digits —— 判断前 n 个字符是否全为数字
 * 功能：轨迹文件格式判定辅助，避免把表头/非法行当成时间戳。
 * 参数：const char *s —— 待检查字符串；int n —— 检查长度。
 * 返回值：int —— 1 全为 '0'..'9'；0 含非数字字符。
 * 核心逻辑：逐字符区间判断，遇非数字立即返回 0。
 * 注意：调用方必须保证 s 至少有 n 个字符（格式 B 判定前已用 strlen 校验）。
 * ------------------------------------------------------------------ */
static int all_digits(const char *s, int n)
{
    int i;

    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------
 * parse_path_line —— 解析历史轨迹文件的一行
 * 功能：把"日期(8位) 时间(6位) 经度 纬度 [高程]"格式解析成经纬度与 UTC 时间。
 * 参数：char *line —— 已去首尾空白的行（会被就地切分成若干 token）；
 *       int lineno —— 行号（仅保留兼容，未参与判定）；
 *       double *lat, *lon —— 输出纬度与经度（度，正北正东）；
 *       double *speed —— 输出速度 km/h（轨迹点不携带速度，恒为 0）；
 *       int *dir —— 输出方向角（轨迹点不携带方向，恒为 0）；
 *       time_t *utc —— 输出该点 UTC 时间。
 * 返回值：int —— 1 解析成功；0 该行应被跳过（注释/表头/字段不足/格式错误/坐标越界）。
 * 核心逻辑：
 *   1) 以空格/制表符/逗号切分，最多 8 个 token，遇 '#' 视为注释停止；
 *   2) 必须满足 tok[0] 为 8 位数字日期、tok[1] 为 6 位数字时间、且至少还有
 *      tok[2]=经度、tok[3]=纬度（注意经度在前），时间按北京时间转 UTC；
 *   3) 经纬度越界返回 0；高程等多余字段直接忽略。
 * 注意：
 *   - 已移除格式 A（纬度 经度 ...）兼容，仅接受格式 B；
 *   - 时间统一按北京时间（UTC+8）解释，与终端时区设置无关；
 *   - 无法识别的字段被忽略，不报错。
 * ------------------------------------------------------------------ */
static int parse_path_line(char *line, int lineno, double *lat, double *lon,
                           double *speed, int *dir, time_t *utc)
{
    char *tok[8];
    int nt = 0;
    char *p = line;

    while (*p && nt < 8) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p || *p == '#') break;
        tok[nt++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ',') p++;
        if (*p) *p++ = '\0';
    }
    (void)lineno;
    *speed = 0;
    *dir = 0;
    *utc = time(NULL);

    /* 格式 B: 日期(8位) + 时间(6位) + 经度 + 纬度 [+ 高程] */
    if (nt >= 4 && strlen(tok[0]) == 8 && all_digits(tok[0], 8) &&
        strlen(tok[1]) == 6 && all_digits(tok[1], 6)) {
        int y, mo, d, h, mi, se;

        sscanf(tok[0], "%4d%2d%2d", &y, &mo, &d);
        sscanf(tok[1], "%2d%2d%2d", &h, &mi, &se);
        *utc = time_from_beijing_fields(y, mo, d, h, mi, se);
        *lon = atof(tok[2]);
        *lat = atof(tok[3]);
        if (*lat < -90 || *lat > 90 || *lon < -180 || *lon > 180) return 0;
        return 1;
    }

    return 0;
}

/* ------------------------------------------------------------------
 * path_job_is_active —— 查询历史轨迹任务是否在上传中
 * 功能：供调度层判断"是否暂停实时上报"。
 * 参数：无。
 * 返回值：int —— 1 上传中；0 空闲或已完成。
 * 核心逻辑：g_path_lock 保护下读 g_path_job.active。
 * 注意：状态可能在返回后立即变化（命令行线程可提交新任务），
 *       调用方只用于本轮调度决策，不需要更强的一致性。
 * ------------------------------------------------------------------ */
static int path_job_is_active(void)
{
    int active;

    pthread_mutex_lock(&g_path_lock);
    active = g_path_job.active;
    pthread_mutex_unlock(&g_path_lock);
    return active;
}

/* ------------------------------------------------------------------
 * path_finish —— 结束历史轨迹任务并记录结果
 * 功能：关闭轨迹文件、复位任务状态、打印日志并写 UPPATH_DONE/UPPATH_FAIL 事件。
 * 参数：int ok —— 1 成功完成；0 失败；
 *       const char *msg —— 失败原因文案（成功时可为 NULL）。
 * 返回值：无（void）。
 * 核心逻辑：先关文件；加锁把 active=0、done=1 并取已发送点数后解锁；
 *           成功打印"上传完成: 共 N 个坐标点"并记录 INFO/UPPATH/UPPATH_DONE，
 *           失败打印"上传失败: 原因"并记录 WARN/UPPATH/UPPATH_FAIL；
 *           最后清空待发帧并把 g_last_rep_ms 置 0，让实时上报立即恢复。
 * 注意：只允许在网络线程内调用（会改 g_path_pending_len/g_last_rep_ms）；
 *       done 是"上一次任务已完成"标志，新任务提交时由 upload_path_submit 清零。
 * ------------------------------------------------------------------ */
static void path_finish(int ok, const char *msg)
{
    int sent;

    if (g_path_fp) {
        fclose(g_path_fp);
        g_path_fp = NULL;
    }
    pthread_mutex_lock(&g_path_lock);
    g_path_job.active = 0;
    g_path_job.done = 1;
    sent = g_path_job.sent;
    pthread_mutex_unlock(&g_path_lock);
    if (ok) {
        log_line("[历史轨迹] 上传完成: 共 %d 个坐标点 -> 平台", sent);
        store_event("INFO", "UPPATH", "UPPATH_DONE", "%s: %d 点", g_path_job.path, sent);
    } else {
        log_line("[历史轨迹] 上传失败: %s", msg ? msg : "未知错误");
        store_event("WARN", "UPPATH", "UPPATH_FAIL", "%s: %s", g_path_job.path,
                    msg ? msg : "");
    }
    g_path_pending_len = 0;
    g_last_rep_ms = 0;                  /* 恢复实时上报 */
}

/* ------------------------------------------------------------------
 * step_path —— 历史轨迹补传的单步推进
 * 功能：按 UPLOAD_PATH_INTERVAL_MS 的节奏，逐点把轨迹文件的内容以 0x0200 发出。
 * 参数：uint64_t now —— 本轮循环的单调毫秒时刻。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 任务非 active 直接返回；
 *   2) 若有挂起帧：链路已断则等待重连（保留挂起帧）；否则发送，
 *      成功则 frames_tx++、sent++、记录本次时刻并清空挂起帧；
 *   3) 距上次发送不足 UPLOAD_PATH_INTERVAL_MS 则返回（限速）；
 *   4) 首次进入时打开轨迹文件，打开失败立即 path_finish(0, ...)；
 *   5) 逐行读取：空行/注释跳过，无法解析的行打印跳过日志后继续；
 *      解析成功后用 proto_build_0200_point(报警 0、状态 0x00000002 定位有效、
 *      海拔 0、无扩展项) 组帧，作为挂起帧等待下一轮发送；读尽文件则
 *      path_finish(1, NULL)。
 * 注意：
 *   - 每轮只发一帧（挂起帧机制），保证严格限速且不与实时上报抢链路；
 *   - 发送失败不立即判链路断开（与原实现一致），由下一轮 link_state_sync()
 *     统一补记 NET_DOWN，随后等待重连继续补传，挂起帧不会丢；
 *   - 行号在原实现里按点重置（日志恒为行 1），这里保持相同输出，未做"修正"；
 *   - 文件保持打开状态逐点读取，任务结束时由 path_finish() 关闭。
 * ------------------------------------------------------------------ */
static void step_path(uint64_t now)
{
    char line[UPLOAD_PATH_LINE];

    if (!path_job_is_active()) return;

    /* 先发送挂起的帧 */
    if (g_path_pending_len > 0) {
        if (!g_link_up) return;         /* 等重连 */
        if (drv_net_send(g_path_pending, g_path_pending_len) == 0) {
            GTMT_STATUS_LOCK();
            g_sys_status.frames_tx++;
            GTMT_STATUS_UNLOCK();
            g_path_pending_len = 0;
            pthread_mutex_lock(&g_path_lock);
            g_path_job.sent++;
            pthread_mutex_unlock(&g_path_lock);
            g_last_path_ms = now;
        }
        return;
    }
    if (now - g_last_path_ms < (uint64_t)UPLOAD_PATH_INTERVAL_MS) return;

    if (!g_path_fp) {
        if (g_path_open_failed) return;
        g_path_fp = fopen(g_path_job.path, "rb");
        if (!g_path_fp) {
            g_path_open_failed = 1;
            path_finish(0, "无法打开历史路径文件");
            return;
        }
    }
    for (;;) {
        double lat, lon, spd = 0;
        int dir = 0, lineno = 0;
        time_t utc;
        uint8_t body[64], frame[UPLOAD_PATH_FRAME];
        uint16_t bl;
        size_t n;

        if (!fgets(line, sizeof(line), g_path_fp)) {
            if (g_path_fp) {
                fclose(g_path_fp);
                g_path_fp = NULL;
            }
            path_finish(1, NULL);
            return;
        }
        lineno++;
        str_trim(line);
        if (line[0] == '\0' || line[0] == '#') continue;
        if (!parse_path_line(line, lineno, &lat, &lon, &spd, &dir, &utc)) {
            log_line("[历史轨迹] 跳过无法解析的行 %d: %s", lineno, line);
            continue;
        }
        bl = proto_build_0200_point(body, sizeof(body), 0x00000000u, 0x00000002u,
                                    lat, lon, 0, spd, dir, utc, 0);
        n = proto_build(frame, sizeof(frame), MSG_POS_REPORT, next_seq(), body, bl);
        if (!n) continue;
        if (n > sizeof(g_path_pending)) continue;
        memcpy(g_path_pending, frame, n);
        g_path_pending_len = n;
        g_last_path_ms = now;
        return;                         /* 下一轮循环发送 */
    }
}

/* ------------------------------------------------------------------
 * try_connect —— 尝试建立到平台的连接
 * 功能：按 UPLOAD_CONNECT_TIMEOUT_MS 超时连接平台，成功后复位收发状态。
 * 参数：uint64_t now —— 本轮循环的单调毫秒时刻。
 * 返回值：无（void）。
 * 核心逻辑：drv_net_connect(ip, port, UPLOAD_CONNECT_TIMEOUT_MS)：
 *           失败则把下次重连时刻推到 now + UPLOAD_RECONNECT_MS 并返回；
 *           成功则 g_link_up=1、清接收缓冲、心跳计时归零、离线队列为空时
 *           让实时上报立即到期（立即补报当前位置）、置 net_ok=1，
 *           打印"[网络] 已连接平台 ip:port"并记录 INFO/NET/NET_UP 事件。
 * 注意：
 *   - 离线队列非空时故意不触发即时实时上报，让补传先跑（顺序在
 *     realtime_report() 的补传分支里保证）；
 *   - 连接失败不打日志（驱动内部已打印失败原因），避免每 2 秒刷屏；
 *   - g_next_conn_ms 只在失败时更新，成功路径不复位（与原实现一致）。
 * ------------------------------------------------------------------ */
static void try_connect(uint64_t now)
{
    if (drv_net_connect(g_cfg.server_ip, g_cfg.server_port,
                        (int)UPLOAD_CONNECT_TIMEOUT_MS) != 0) {
        g_next_conn_ms = now + (uint64_t)UPLOAD_RECONNECT_MS;
        return;
    }
    g_link_up = 1;
    g_rx_len = 0;
    g_plat_ack_cnt = 0;
    g_last_hb_ms = 0;
    if (store_offline_count() == 0) g_last_rep_ms = 0;
    set_net_ok(1);
    log_line("[网络] 已连接平台 %s:%d", g_cfg.server_ip, g_cfg.server_port);
    store_event("INFO", "NET", "NET_UP", "连接平台 %s:%d", g_cfg.server_ip, g_cfg.server_port);
}

/* ------------------------------------------------------------------
 * recv_pump —— 收取一次数据并解析
 * 功能：把驱动收到的字节追加到 g_rx 后交给 process_rx() 解析。
 * 参数：无（链路状态看 g_link_up）。
 * 返回值：无（void）。
 * 核心逻辑：drv_net_recv 从 g_rx 尾部开始、长度留 1 字节余量、超时
 *           UPLOAD_RECV_TIMEOUT_MS：>0 累加并解析；0 表示对端关闭/链路错误，
 *           调 link_down("对端关闭或链路错误")；-1 为超时无数据，直接返回。
 * 注意：
 *   - 接收超时 40ms 保证网络线程能及时响应退出标志（配合主循环 30ms）；
 *   - 驱动失败时已自行关闭连接，link_down() 里的 close 是幂等的；
 *   - 缓冲只保留 sizeof(g_rx)-1 给接收，最后 1 字节用于残留判定，避免溢出。
 * ------------------------------------------------------------------ */
static void recv_pump(void)
{
    int n;

    n = drv_net_recv(g_rx + g_rx_len, sizeof(g_rx) - 1 - (size_t)g_rx_len,
                     (int)UPLOAD_RECV_TIMEOUT_MS);
    if (n > 0) {
        g_rx_len += n;
        process_rx();
    } else if (n == 0) {
        link_down("对端关闭或链路错误");
    }
}

/* ------------------------------------------------------------------
 * send_heartbeat_if_due —— 到点发送心跳
 * 功能：按 g_cfg.heartbeat_interval 周期发送 0x0002。
 * 参数：uint64_t now —— 本轮循环的单调毫秒时刻。
 * 返回值：无（void）。
 * 核心逻辑：离线直接返回；g_last_hb_ms 为 0（刚连上）或已超过周期时
 *           发送心跳并更新计时。
 * 注意：连接成功后 try_connect() 把计时器清零，保证重连后立刻发一次心跳，
 *       便于平台侧尽快确认链路可用；周期单位为秒，负值按无符号解释
 *       （与配置校验逻辑共同保证合法，不会出现）。
 * ------------------------------------------------------------------ */
static void send_heartbeat_if_due(uint64_t now)
{
    if (!g_link_up) return;
    if (!(g_last_hb_ms == 0 ||
          now - g_last_hb_ms >= (uint64_t)g_cfg.heartbeat_interval * 1000u)) {
        return;
    }
    send_heartbeat();
    g_last_hb_ms = now;
}

/* ------------------------------------------------------------------
 * realtime_report —— 实时位置上报与离线补传调度
 * 功能：把"离线入队""在线直发""在线补传"三种情形统一调度。
 * 参数：uint64_t now —— 本轮循环的单调毫秒时刻。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 取离线队列帧数、force_report 与 due（g_last_rep_ms 为 0 或超过
 *      g_cfg.report_interval）；
 *   2) 离线：due 或 force 时清 force_report、组帧上报（由 raw_send 入队）、
 *      更新 g_last_rep_ms；
 *   3) 在线且队列为空：同样按 due/force 直接上报；
 *   4) 在线且有积压：按 UPLOAD_FLUSH_INTERVAL_MS 节奏弹出一帧补传，
 *      成功则统计 frames_tx/uploads_ok；失败则把该帧放回队尾并
 *      link_down("补传发送失败")，等待重连后再补（实时报文稍后合并为最新一帧）。
 * 注意：
 *   - 清 force_report 必须在组帧前完成，避免本轮中间被其它线程再次置位后被吃掉；
 *   - 补传成功也计入 uploads_ok，但不更新 last_upload_ms（与原实现一致）；
 *   - 队列空前会连续补传（每 120ms 一帧），期间实时上报被推迟，
 *     队列清空后自然恢复按周期上报。
 * ------------------------------------------------------------------ */
static void realtime_report(uint64_t now)
{
    int force = 0, due = 0, qcnt;

    qcnt = store_offline_count();
    GTMT_STATUS_LOCK();
    force = g_sys_status.force_report;
    GTMT_STATUS_UNLOCK();
    due = (g_last_rep_ms == 0) ||
          (now - g_last_rep_ms >= (uint64_t)g_cfg.report_interval * 1000u);

    if (!g_link_up) {
        /* 离线: 到期/状态变化仍生成报文并进入离线队列 */
        if (due || force) {
            GTMT_STATUS_LOCK();
            g_sys_status.force_report = 0;
            GTMT_STATUS_UNLOCK();
            send_position_report();
            g_last_rep_ms = now;
        }
    } else if (qcnt == 0) {
        if (due || force) {
            GTMT_STATUS_LOCK();
            g_sys_status.force_report = 0;
            GTMT_STATUS_UNLOCK();
            send_position_report();
            g_last_rep_ms = now;
        }
    } else {
        /* 在线且有积压: 优先补传, 实时报文稍后合并为最新一帧 */
        if (now >= g_next_flush_ms) {
            uint8_t frame[UPLOAD_FLUSH_FRAME];
            size_t flen = sizeof(frame);

            if (store_offline_pop(frame, &flen)) {
                if (g_link_up && drv_net_send(frame, flen) == 0) {
                    GTMT_STATUS_LOCK();
                    g_sys_status.frames_tx++;
                    g_sys_status.uploads_ok++;
                    GTMT_STATUS_UNLOCK();
                } else {
                    /* 发送失败: 放回队尾, 等待重连后再补传 */
                    store_offline_push(frame, flen);
                    link_down("补传发送失败");
                }
            }
            g_next_flush_ms = now + (uint64_t)UPLOAD_FLUSH_INTERVAL_MS;
        }
    }
}

/* ------------------------------------------------------------------
 * upload_init —— 初始化平台通信模块
 * 功能：初始化网络驱动、复位链路与调度状态、清空历史轨迹任务。
 * 参数：无。
 * 返回值：int —— 0 成功；-1 网络驱动初始化失败。
 * 核心逻辑：drv_net_init() -> 复位 g_link_up/g_rx_len/g_tx_seq 与各调度时刻
 *           -> 加锁清空 g_path_job -> 复位轨迹待发帧与打开失败标记
 *           -> 若有残留文件句柄先关闭 -> net_ok=0。
 * 注意：重复调用安全（等幂），但必须保证调用前没有线程在使用本模块；
 *       网络连接由 upload_once() 在运行期按需建立，init 不阻塞、不连平台。
 * ------------------------------------------------------------------ */
int upload_init(void)
{
    if (drv_net_init() != 0) {
        log_line("[网络] 网络驱动初始化失败，上传通道不可用");
    }

    g_link_up = 0;
    g_rx_len = 0;
    g_tx_seq = 0;
    g_plat_ack_cnt = 0;
    g_next_conn_ms = 0;
    g_last_rep_ms = 0;
    g_last_hb_ms = 0;
    g_next_flush_ms = 0;

    pthread_mutex_lock(&g_path_lock);
    memset(&g_path_job, 0, sizeof(g_path_job));
    pthread_mutex_unlock(&g_path_lock);

    if (g_path_fp) {
        fclose(g_path_fp);
        g_path_fp = NULL;
    }
    g_path_pending_len = 0;
    g_last_path_ms = 0;
    g_path_open_failed = 0;
    set_net_ok(0);
    return 0;
}

/* ------------------------------------------------------------------
 * upload_once —— 执行一次上传周期
 * 功能：连接/重连、收包解析、心跳、历史轨迹补传、实时上报与离线补传。
 * 参数：无。
 * 返回值：int —— 0 本轮结束时链路可用；-1 链路不可用（未连接或本轮断开）。
 * 核心逻辑（顺序与 net.c 主循环一致）：
 *   1) link_state_sync() 同步驱动侧链路状态；
 *   2) 未连接且到达重连时刻则 try_connect()；
 *   3) 在线则 recv_pump() 收一包并解析（超时 40ms）；
 *   4) 心跳到点则发送；
 *   5) 历史轨迹任务 active 时优先 step_path()（此期间暂停实时上报）；
 *   6) 本轮不再 active 时执行 realtime_report()。
 * 注意：
 *   - 本函数可被 upload_thread 周期调用，也可由命令行手动触发一次；
 *   - 单次调用最多阻塞约 UPLOAD_RECV_TIMEOUT_MS，不做长等待；
 *   - 返回值只反映"本轮结束时是否有链路"，不表示上报成功与否。
 * ------------------------------------------------------------------ */
int upload_once(void)
{
    uint64_t now;
    int path_active;

    now = util_now_ms();

    /* 1. 链路状态同步 + 连接/重连 */
    link_state_sync();
    if (!g_link_up && now >= g_next_conn_ms) try_connect(now);

    /* 2. 接收 */
    if (g_link_up) recv_pump();

    now = util_now_ms();

    /* 3. 心跳 */
    send_heartbeat_if_due(now);

    /* 4. 历史轨迹任务优先 */
    path_active = path_job_is_active();
    if (path_active) step_path(now);

    /* 5. 实时上报 + 离线补传（轨迹任务在本轮刚结束时立即恢复实时上报） */
    if (!path_job_is_active()) realtime_report(now);

    return g_link_up ? 0 : -1;
}

/* ------------------------------------------------------------------
 * upload_thread —— 网络业务线程入口
 * 功能：循环执行 upload_once() 直到运行标志清零。
 * 参数：void *arg —— 未使用。
 * 返回值：void * —— 恒为 NULL。
 * 核心逻辑：while (app_is_running()) { upload_once(); util_sleep_ms(UPLOAD_LOOP_MS); }
 * 注意：每轮末尾固定休眠 UPLOAD_LOOP_MS(30ms)，与接收超时 40ms 共同决定
 *       循环节拍；退出不在这里关闭连接（由 upload_deinit 统一释放），
 *       保证 main 的"置标志 -> join -> deinit"顺序安全。
 * ------------------------------------------------------------------ */
void *upload_thread(void *arg)
{
    (void)arg;

    while (app_is_running()) {
        upload_once();
        util_sleep_ms((int)UPLOAD_LOOP_MS);
    }
    return NULL;
}

/* ------------------------------------------------------------------
 * upload_deinit —— 关闭连接并释放网络驱动
 * 功能：退出前把链路置为断开状态并释放驱动资源。
 * 参数：无。
 * 返回值：无（void）。
 * 核心逻辑：若仍在线则 drv_net_close() 并把 g_link_up/g_rx_len 复位、
 *           net_ok 置 0；随后 drv_net_deinit() 关闭驱动连接；若有打开的
 *           轨迹文件则关闭。
 * 注意：退出路径不打印 NET_DOWN、不写事件（与原实现"net_thread 结束时
 *       只关 socket"的行为一致，避免正常退出被记成故障）；
 *       重复调用安全，未连接时只做幂等关闭。
 * ------------------------------------------------------------------ */
void upload_deinit(void)
{
    if (g_link_up) {
        drv_net_close();
        g_link_up = 0;
        g_rx_len = 0;
        set_net_ok(0);
    }
    g_plat_ack_cnt = 0;
    drv_net_deinit();
    if (g_path_fp) {
        fclose(g_path_fp);
        g_path_fp = NULL;
    }
    g_path_pending_len = 0;
}

/* ------------------------------------------------------------------
 * upload_path_submit —— 提交历史轨迹补传任务
 * 功能：把轨迹文件交给网络线程逐点补传。
 * 参数：const char *path —— 轨迹文件路径（不能为 NULL 或空串）。
 * 返回值：int —— 0 已受理；-1 参数非法或已有任务在上传。
 * 核心逻辑：加锁检查 g_path_job.active，空闲且路径合法时复制路径并置
 *           active=1、done=0、sent=0，同时复位打开失败标记与待发帧。
 * 注意：
 *   - 只做"受理"，不打开文件也不发送，真正的 I/O 在网络线程里做，
 *     因此命令行调用不会阻塞；
 *   - 路径长度按 600 字节截断保护（snprintf）；
 *   - 已在跑时返回 -1，调用方据此提示"请稍后再试"。
 * ------------------------------------------------------------------ */
int upload_path_submit(const char *path)
{
    int ok = 0;

    pthread_mutex_lock(&g_path_lock);
    if (!g_path_job.active && path && *path) {
        snprintf(g_path_job.path, sizeof(g_path_job.path), "%s", path);
        g_path_job.active = 1;
        g_path_job.done = 0;
        g_path_job.sent = 0;
        g_path_open_failed = 0;
        g_path_pending_len = 0;
        ok = 1;
    }
    pthread_mutex_unlock(&g_path_lock);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------
 * upload_path_progress —— 查询历史轨迹任务进度
 * 功能：把任务状态输出给命令行 info 显示。
 * 参数：int *active —— 输出 1 上传中/0 空闲，可传 NULL；
 *       int *sent —— 输出已发送点数，可传 NULL；
 *       int *done —— 输出 1 上次已完成/0 其他，可传 NULL。
 * 返回值：无（void）。
 * 核心逻辑：g_path_lock 保护下逐个回填非 NULL 的输出参数。
 * 注意：三个输出量取自同一次加锁，保证彼此一致；全部为 NULL 时只加解锁。
 * ------------------------------------------------------------------ */
void upload_path_progress(int *active, int *sent, int *done)
{
    pthread_mutex_lock(&g_path_lock);
    if (active) *active = g_path_job.active;
    if (sent) *sent = g_path_job.sent;
    if (done) *done = g_path_job.done;
    pthread_mutex_unlock(&g_path_lock);
}

/* ------------------------------------------------------------------
 * upload_default_history_path —— 取默认历史轨迹文件路径
 * 功能：拼出数据目录下的默认轨迹文件路径（UPLOAD_HISTORY_PATH）。
 * 参数：char *out —— 输出缓冲；size_t sz —— 缓冲长度。
 * 返回值：无（void）。
 * 核心逻辑：参数非法直接返回；否则调用 store_path_of() 拼装
 *           "<g_cfg.data_dir>/history_path.txt"（只做字符串拼接）。
 * 注意：不检查文件是否存在，是否上传由调用方用 file_exists 判断；
 *       不访问网络与文件系统，可在命令行中安全调用。
 * ------------------------------------------------------------------ */
void upload_default_history_path(char *out, size_t sz)
{
    if (!out || sz == 0) return;
    store_path_of(UPLOAD_HISTORY_PATH, out, sz);
}
