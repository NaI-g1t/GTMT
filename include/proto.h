#ifndef GTMT_PROTO_H
#define GTMT_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "common.h"

/* =====================================================================
 * 地质勘探版车载定位数据协议 V2.1 的编解码实现
 * 帧结构：7E | 消息ID(2) | 消息体属性(2) | 终端手机号BCD(6) | 流水号(2)
 *              | 消息包封装项(4, 仅分包时) | 消息体(N) | 校验码(1) | 7E
 * 本模块只做字节级编解码，不访问全局状态、不发起网络 I/O。
 * ===================================================================== */

#define PROTO_MAX_BODY          300     /* 消息体最大字节数 */
#define PROTO_MAX_FRAME         1100    /* 转义后整帧最大字节数 */

/* 解析结果：一帧的头部字段与消息体。 */
typedef struct {
    uint16_t msg_id;                    /* 消息 ID，见 MSG_* 宏 */
    uint16_t attr;                      /* 消息体属性原始值 */
    uint16_t body_len;                  /* 消息体长度 */
    uint8_t  phone[6];                  /* 终端手机号 BCD 原码 */
    uint8_t  term[6];                   /* 终端 ID BCD 原码 */
    uint16_t seq;                       /* 消息流水号 */
    uint32_t pack;                      /* 消息包封装项 */
    uint8_t  body[PROTO_MAX_BODY];      /* 消息体副本 */
} ProtoFrame;

/* 消息 ID 定义。 */
#define MSG_TERM_ACK        0x0001      /* 终端通用应答 */
#define MSG_HEARTBEAT       0x0002      /* 终端心跳 */
#define MSG_MEMBER_AUTH     0x0066      /* 终端鉴权（本工程未使用） */
#define MSG_POS_REPORT      0x0200      /* 位置信息汇报 */
#define MSG_TEMP_ACK        0x0019      /* 温度阈值设置应答 */
#define MSG_PLAT_ACK        0x8001      /* 平台通用应答 */
#define MSG_DOOR_ALARM      0x8811      /* 平台下发：样品箱门开报警 */
#define MSG_FAN_SWITCH      0x8812      /* 平台下发：风扇开关 */
#define MSG_PHONE_SET       0x8813      /* 平台下发：报警电话号码 */
#define MSG_ACCESS_ACK      0x8816      /* 平台下发：门禁应答（仅通用应答） */
#define MSG_LOCK_CTRL       0x8817      /* 平台下发：电子锁控制（仅通用应答） */
#define MSG_WORK_STATUS     0x8818      /* 平台下发：作业状态 */
#define MSG_TEMP_SET        0x8819      /* 平台下发：温度阈值 */

/* 大端读写辅助。
 * proto_get_u16/u32：从字节流读取大端整数（调用者保证长度足够）。
 * proto_put_u16/u32：把整数按大端写入字节流。 */
uint16_t proto_get_u16(const uint8_t *p);
uint32_t proto_get_u32(const uint8_t *p);
void     proto_put_u16(uint8_t *p, uint16_t v);
void     proto_put_u32(uint8_t *p, uint32_t v);

/* 异或校验：对 p 起 n 个字节逐字节异或。
 * 返回值：uint8_t —— 校验码。 */
uint8_t proto_xor(const uint8_t *p, size_t n);

/* 转义与反转义（0x7E -> 0x7D 0x02，0x7D -> 0x7D 0x01）。
 * 参数：in/n —— 输入；out/out_sz —— 输出缓冲与长度。
 * 返回值：实际写出的字节数；缓冲区不足时返回 0。 */
size_t proto_escape(const uint8_t *in, size_t n, uint8_t *out, size_t out_sz);
size_t proto_unescape(const uint8_t *in, size_t n, uint8_t *out, size_t out_sz);

/* 按当前配置的手机号/终端 ID 封装一帧（含首尾 7E 与转义）。
 * 参数：out/out_sz —— 输出缓冲；msg_id —— 消息 ID；seq —— 流水号；
 *       body/body_len —— 消息体，body 为 NULL 时表示无消息体。
 * 返回值：size_t —— 帧总长度；0 表示缓冲区不足或参数非法。 */
size_t proto_build(uint8_t *out, size_t out_sz, uint16_t msg_id, uint16_t seq,
                   const uint8_t *body, uint16_t body_len);

/* 从缓冲区解析一帧（要求 buf[0] 为 0x7E）。
 * 返回值：>0 消耗的字节数；0 数据不完整需要等待后续字节；-1 非法帧。 */
int proto_parse(const uint8_t *buf, size_t len, ProtoFrame *f);

/* 构造 0x0200 位置汇报消息体。
 * 参数：body/sz —— 输出缓冲；s —— 当前运行状态快照；now_utc —— 当前 UTC 时间。
 * 返回值：消息体长度（字节）。 */
uint16_t proto_build_0200(uint8_t *body, size_t sz, const SysStatus *s, time_t now_utc);

/* 构造单点 0x0200 消息体（历史轨迹补传使用）。
 * 参数：alarm/status —— 报警标志与状态位；lat/lon/alt_m/speed_kph/direction —— 定位；
 *       utc_t —— 该点 UTC 时间；include_extras —— 1 附加里程等扩展项，0 只发基础项。
 * 返回值：消息体长度（字节）。 */
uint16_t proto_build_0200_point(uint8_t *body, size_t sz, int alarm, uint32_t status,
                                double lat, double lon, int alt_m, double speed_kph,
                                int direction, time_t utc_t, int include_extras);

/* 构造 0x0001 终端通用应答消息体（5 字节）。
 * 参数：ack_seq —— 应答的流水号；ack_id —— 应答的消息 ID；result —— 0 成功，1 失败。 */
void proto_build_0001(uint8_t *body, uint16_t ack_seq, uint16_t ack_id, uint8_t result);

/* 构造 0x0019 温度阈值设置应答消息体（9 字节）。
 * 参数：ack_seq —— 应答的流水号；result —— 0 成功，1 失败；
 *       upper/lower —— 当前生效的温度上下限，1/100℃。 */
void proto_build_0019(uint8_t *body, uint16_t ack_seq, uint8_t result, int upper, int lower);

/* 协议自检：校验校验码、转义、经纬度编码、阈值应答等关键路径。
 * 返回值：1 全部通过，0 存在失败（--selftest 使用）。 */
int proto_selftest(void);

#endif /* GTMT_PROTO_H */
