/* proto.c - 协议 V2.1 组帧/解帧、校验、转义及 0x0200/0x0001/0x0019 消息体
 *
 * 帧结构（与平台规范逐字节一致）：
 *   7E | 消息ID(2) | 消息体属性(2) | 终端手机号BCD(6) | 流水号(2)
 *      | 消息包封装项(4) | 消息体(N) | 校验码(1) | 7E
 * 其中"消息体属性"低 10 位为本帧消息体长度，其余位（加密/分包）本终端不支持。
 *
 * 本模块只做字节级编解码：不访问 g_sys_status、不做任何网络 I/O，
 * 唯一的全局依赖是 config.h 里的 g_cfg（手机号/终端 ID 的 BCD 文本）。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "proto.h"

#include "config.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------
 * proto_get_u16 —— 从字节流读大端 16 位无符号整数
 * 功能：把 p[0] 作高字节、p[1] 作低字节拼成 uint16_t。
 * 参数：p —— const uint8_t *，指向至少 2 字节的缓冲区。
 * 返回值：uint16_t —— 读出的数值。
 * 核心逻辑：((uint16_t)p[0] << 8) | p[1]。
 * 注意：不做长度检查，调用方必须保证可读 2 字节；协议全字段均为大端。
 * ------------------------------------------------------------------ */
uint16_t proto_get_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* ------------------------------------------------------------------
 * proto_get_u32 —— 从字节流读大端 32 位无符号整数
 * 功能：把 p[0..3] 从高到低拼成 uint32_t。
 * 参数：p —— const uint8_t *，指向至少 4 字节的缓冲区。
 * 返回值：uint32_t —— 读出的数值。
 * 核心逻辑：4 个字节各左移 24/16/8/0 位后按位或。
 * 注意：不做长度检查；大端序与协议规范一致，不能改成主机序直读。
 * ------------------------------------------------------------------ */
uint32_t proto_get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* ------------------------------------------------------------------
 * proto_put_u16 —— 按大端写 16 位无符号整数
 * 功能：把 v 拆成高/低字节写入 p[0]、p[1]。
 * 参数：p —— uint8_t *，至少 2 字节可写；v —— uint16_t，待写入值。
 * 返回值：无。
 * 核心逻辑：p[0] = v >> 8；p[1] = v & 0xFF。
 * 注意：不做长度检查；只写字面字节，不涉及主机字节序。
 * ------------------------------------------------------------------ */
void proto_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

/* ------------------------------------------------------------------
 * proto_put_u32 —— 按大端写 32 位无符号整数
 * 功能：把 v 拆成 4 个字节从高到低写入 p[0..3]。
 * 参数：p —— uint8_t *，至少 4 字节可写；v —— uint32_t，待写入值。
 * 返回值：无。
 * 核心逻辑：依次写 v>>24、(v>>16)&0xFF、(v>>8)&0xFF、v&0xFF。
 * 注意：不做长度检查；经纬度、报警/状态位、里程等字段都依赖本函数保证字节序。
 * ------------------------------------------------------------------ */
void proto_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xFF);
    p[2] = (uint8_t)((v >> 8) & 0xFF);
    p[3] = (uint8_t)(v & 0xFF);
}

/* ------------------------------------------------------------------
 * proto_xor —— 异或校验
 * 功能：对从 p 起的 n 个字节逐字节异或，得到协议校验码。
 * 参数：p —— const uint8_t *，参与校验的数据；n —— size_t，字节数。
 * 返回值：uint8_t —— 异或结果。
 * 核心逻辑：初值 0，遍历异或。
 * 注意：校验范围是"消息头 + 消息体"，不含首尾 7E 与转义字节（调用方负责界定范围）；
 *       n 为 0 时返回 0；p 为 NULL 且 n 为 0 时不发生解引用。
 * ------------------------------------------------------------------ */
uint8_t proto_xor(const uint8_t *p, size_t n)
{
    uint8_t x = 0;
    size_t i;

    for (i = 0; i < n; i++) x ^= p[i];
    return x;
}

/* ------------------------------------------------------------------
 * proto_escape —— 帧内容转义
 * 功能：把 0x7E 转成 0x7D 0x02、0x7D 转成 0x7D 0x01，其余字节原样输出。
 * 参数：in —— const uint8_t *，待转义数据；n —— size_t，输入字节数；
 *       out —— uint8_t *，输出缓冲；out_sz —— size_t，输出缓冲长度。
 * 返回值：size_t —— 实际写出的字节数；缓冲区不足时返回 0（不写半帧）。
 * 核心逻辑：逐字节判断；特殊字节需要 2 字节空间，普通字节 1 字节，
 *           空间不足立即返回 0，避免产生截断帧。
 * 注意：
 *   - 输入里本来就不应出现 7E（帧头/帧尾），但本函数对输入不做假设；
 *   - 最坏情况（全为特殊字节）输出长度是输入的 2 倍，调用方缓冲需按 2 倍准备；
 *   - 返回 0 与"空输入"的返回 0 无法区分，调用方只在 n>0 时依赖返回值。
 * ------------------------------------------------------------------ */
size_t proto_escape(const uint8_t *in, size_t n, uint8_t *out, size_t out_sz)
{
    size_t i, o = 0;

    for (i = 0; i < n; i++) {
        if (in[i] == 0x7E) {
            if (o + 2 > out_sz) return 0;
            out[o++] = 0x7D;
            out[o++] = 0x02;
        } else if (in[i] == 0x7D) {
            if (o + 2 > out_sz) return 0;
            out[o++] = 0x7D;
            out[o++] = 0x01;
        } else {
            if (o + 1 > out_sz) return 0;
            out[o++] = in[i];
        }
    }
    return o;
}

/* ------------------------------------------------------------------
 * proto_unescape —— 帧内容反转义
 * 功能：把 0x7D 0x02 还原成 0x7E、0x7D 0x01 还原成 0x7D。
 * 参数：in —— const uint8_t *，待反转义数据（不含首尾 7E）；n —— size_t，输入字节数；
 *       out —— uint8_t *，输出缓冲；out_sz —— size_t，输出缓冲长度。
 * 返回值：size_t —— 实际写出的字节数；缓冲不足或遇到非法转义/裸 7E 时返回 0。
 * 核心逻辑：逐字节扫描；遇 0x7D 必须还有后续字节（i+1 < n），
 *           后续为 0x02/0x01 时还原对应字节，其它值视为非法转义返回 0；
 *           普通字节直接输出，但输入中出现裸 0x7E 同样视为非法返回 0。
 * 注意：
 *   - 末尾孤立的 0x7D（遭到截断的半包）会走普通字节分支并被当成非法 7E/普通字节，
 *     实际不会误还原，整帧判定交由 proto_parse；
 *   - 返回值 0 表示"解不出来"，与空输入的 0 重合，调用方只在 n>0 时依赖返回值。
 * ------------------------------------------------------------------ */
size_t proto_unescape(const uint8_t *in, size_t n, uint8_t *out, size_t out_sz)
{
    size_t i, o = 0;

    for (i = 0; i < n; i++) {
        if (in[i] == 0x7D && i + 1 < n) {
            uint8_t nx = in[++i];
            if (nx == 0x02) {
                if (o >= out_sz) return 0;
                out[o++] = 0x7E;
            } else if (nx == 0x01) {
                if (o >= out_sz) return 0;
                out[o++] = 0x7D;
            } else {
                return 0;
            }
        } else {
            if (o >= out_sz || in[i] == 0x7E) return 0;
            out[o++] = in[i];
        }
    }
    return o;
}

/* ------------------------------------------------------------------
 * bcd_digit —— 单个数字字符转数值
 * 功能：把 '0'..'9' 转成 0..9。
 * 参数：c —— char，待转换字符。
 * 返回值：int —— 0..9；非数字返回 -1。
 * 核心逻辑：区间判断后减去 '0'。
 * 注意：只接受半角数字，空格与符号一律返回 -1（由调用方判整体非法）。
 * ------------------------------------------------------------------ */
static int bcd_digit(char c)
{
    return (c >= '0' && c <= '9') ? c - '0' : -1;
}

/* ------------------------------------------------------------------
 * bcd6_from_text —— 12 位数字文本转 6 字节 BCD
 * 功能：把终端手机号/终端 ID 的 12 位数字文本压缩成 6 字节 BCD 原码。
 * 参数：txt —— const char *，指向 "0".."9" 组成的 12 字符文本；
 *       out —— uint8_t [6]，输出的 6 字节 BCD。
 * 返回值：int —— 1 成功；0 失败（NULL、长度不是 12、含非数字字符）。
 * 核心逻辑：每两个字符组成一个字节，前一位放高 4 位、后一位放低 4 位。
 * 注意：
 *   - 长度必须严格等于 12，短于/长于 12 位都判失败（手机号 BCD 字段固定 6 字节）；
 *   - 只在全部 6 组都合法后返回 1，中途失败不会写入剩余字节；
 *   - 文本为 0 结尾的 C 串，例如 "091111222201" -> 09 11 11 22 22 01。
 * ------------------------------------------------------------------ */
static int bcd6_from_text(const char *txt, uint8_t out[6])
{
    int i;

    if (!txt || strlen(txt) != 12) return 0;
    for (i = 0; i < 6; i++) {
        int hi = bcd_digit(txt[i * 2]);
        int lo = bcd_digit(txt[i * 2 + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

/* ------------------------------------------------------------------
 * proto_build —— 按当前配置封装一整帧
 * 功能：组装 7E | 消息头 | 消息体 | 校验码 | 7E 并完成转义。
 * 参数：out/out_sz —— 输出缓冲与长度（需容纳转义后整帧）；
 *       msg_id —— 消息 ID；seq —— 流水号；
 *       body/body_len —— 消息体与长度，body 为 NULL 且 body_len 为 0 表示无消息体。
 * 返回值：size_t —— 整帧字节数（含首尾 7E）；0 表示参数非法或缓冲不足。
 * 核心逻辑：
 *   1) 消息体属性 = body_len & 0x03FF（分包/加密位保持 0）；
 *   2) 先把未转义的 23+N 字节写入 raw：ID(0..1)、属性(2..3)、
 *      手机号 BCD(4..9)、终端 ID BCD(10..15)、流水号(16..17)、
 *      消息包封装项(18..21，不分包固定 0x00000000)、消息体(22..21+N)、校验码(22+N)；
 *   3) 校验码 = proto_xor(raw, 22+N)（不含校验码自身）；
 *   4) 转义后前后各加一个 7E。
 * 注意：
 *   - 手机号/终端 ID 取自 g_cfg.phone_bcd、g_cfg.term_bcd，任一非 12 位数字即整帧返回 0；
 *   - body_len 上限 PROTO_MAX_BODY(300)，超出返回 0；
 *   - body_len > 0 但 body 为 NULL 属参数非法，返回 0（不生成含未定义字节的帧）；
 *   - 转义后长度最多翻倍，out_sz 至少需要 2*(23+body_len)+2 字节；
 *   - 中间 raw/esc 为栈上固定数组（PROTO_MAX_FRAME、PROTO_MAX_FRAME*2），不使用 VLA。
 * ------------------------------------------------------------------ */
size_t proto_build(uint8_t *out, size_t out_sz, uint16_t msg_id, uint16_t seq,
                   const uint8_t *body, uint16_t body_len)
{
    uint8_t raw[PROTO_MAX_FRAME];
    uint8_t esc[PROTO_MAX_FRAME * 2];
    size_t esc_len;
    uint16_t attr = (uint16_t)(body_len & 0x03FF);

    if (!out || out_sz == 0) return 0;
    if (body_len > PROTO_MAX_BODY || (body_len && !body)) return 0;
    if (!bcd6_from_text(g_cfg.phone_bcd, raw + 4)) return 0;
    if (!bcd6_from_text(g_cfg.term_bcd, raw + 10)) return 0;
    if (23 + (size_t)body_len > sizeof(raw)) return 0;

    proto_put_u16(raw + 0, msg_id);
    proto_put_u16(raw + 2, attr);
    /* raw[4..9] 手机号, raw[10..15] 终端ID 已填 */
    proto_put_u16(raw + 16, seq);
    proto_put_u32(raw + 18, 0x00000000u); /* 不分包, 封装项固定 0 */
    if (body_len) memcpy(raw + 22, body, body_len);
    raw[22 + body_len] = proto_xor(raw, 22 + (size_t)body_len);

    esc_len = proto_escape(raw, 23 + (size_t)body_len, esc, sizeof(esc));
    if (esc_len == 0 || esc_len + 2 > out_sz) return 0;
    out[0] = 0x7E;
    memcpy(out + 1, esc, esc_len);
    out[1 + esc_len] = 0x7E;
    return esc_len + 2;
}

/* ------------------------------------------------------------------
 * proto_parse —— 从接收缓冲解析一帧
 * 功能：边反转义边定位帧尾 7E，校验长度与异或校验码后拆出头部字段与消息体。
 * 参数：buf/len —— 接收缓冲与可用字节数；f —— ProtoFrame 输出结构（成功时整体清零后填充）。
 * 返回值：int —— >0 本帧消耗的字节数（含首尾 7E）；0 数据不完整需等待后续字节；
 *                -1 非法帧（非 7E 开头、非法转义、长度不符、校验错误等）。
 * 核心逻辑：
 *   1) len==0 返回 0；buf[0] 不是 0x7E 返回 -1；len<2 返回 0；
 *   2) 从下标 1 扫描：遇 0x7E 即帧尾，记 i++ 后跳出；遇 0x7D 置转义标志，
 *      下一个字节按 0x02->0x7E / 0x01->0x7D 还原，其它转义值返回 -1；
 *      普通字节直接入临时缓冲（超过缓冲容量返回 -1）；
 *   3) 未找到帧尾返回 0；转义标志悬挂或反解长度 < 23（最短帧头）返回 -1；
 *   4) 取消息体属性，低 10 位为消息体长度，attr & 0x1C00 非 0（加密/分包）返回 -1；
 *   5) 长度必须满足 tn == 23 + body_len，且 proto_xor(tmp, tn-1) == tmp[tn-1]；
 *   6) 填 ProtoFrame：msg_id(0)、attr(2)、手机号 BCD(4..9)、终端 ID(10..15)、
 *      流水号(16)、封装项(18)、消息体副本(22 起)。
 * 注意：
 *   - 半包（没有帧尾 7E）一律返回 0，调用方保留缓冲继续收；帧尾之后的多余字节不消费；
 *   - 临时缓冲为 PROTO_MAX_FRAME/2+8 字节，足够容纳 23+300 的反解结果；
 *   - 本帧只支持"不加密、不分包"，与终端能力一致；
 *   - f 为 NULL 时无法回填，按 -1 处理；填充前会 memset 整个结构，body 区未用部分为 0。
 * ------------------------------------------------------------------ */
int proto_parse(const uint8_t *buf, size_t len, ProtoFrame *f)
{
    uint8_t tmp[PROTO_MAX_FRAME / 2 + 8];
    size_t i, tn = 0;
    int escaped = 0, end = 0;
    uint16_t attr, body_len;

    if (len == 0) return 0;
    if (!buf || !f) return -1;
    if (buf[0] != 0x7E) return -1;
    if (len < 2) return 0;

    for (i = 1; i < len; i++) {
        uint8_t b = buf[i];
        if (b == 0x7E) {
            end = 1;
            i++;
            break;
        }
        if (escaped) {
            if (b == 0x02) {
                if (tn >= sizeof(tmp)) return -1;
                tmp[tn++] = 0x7E;
            } else if (b == 0x01) {
                if (tn >= sizeof(tmp)) return -1;
                tmp[tn++] = 0x7D;
            } else {
                return -1;
            }
            escaped = 0;
        } else if (b == 0x7D) {
            escaped = 1;
        } else {
            if (tn >= sizeof(tmp)) return -1;
            tmp[tn++] = b;
        }
    }
    if (!end) return 0; /* 帧未收全 */
    if (escaped || tn < 23) return -1;

    attr = proto_get_u16(tmp + 2);
    body_len = (uint16_t)(attr & 0x03FF);
    if (attr & 0x1C00) return -1;              /* 本终端不支持加密/分包 */
    if (body_len > PROTO_MAX_BODY) return -1;
    if (tn != 23u + body_len) return -1;
    if (proto_xor(tmp, tn - 1) != tmp[tn - 1]) return -1;

    memset(f, 0, sizeof(*f));
    f->msg_id   = proto_get_u16(tmp + 0);
    f->attr     = attr;
    f->body_len = body_len;
    memcpy(f->phone, tmp + 4, 6);
    memcpy(f->term, tmp + 10, 6);
    f->seq      = proto_get_u16(tmp + 16);
    f->pack     = proto_get_u32(tmp + 18);
    if (body_len) memcpy(f->body, tmp + 22, body_len);
    return (int)i;
}

/* ------------------------------------------------------------------
 * bcd8 —— 8 位十进制数值转 1 字节 BCD
 * 功能：把 0..99 的整数压成一个字节的 BCD（时间字段专用）。
 * 参数：v —— int，待压缩数值。
 * 返回值：uint8_t —— BCD 字节，十位在高 4 位、个位在低 4 位。
 * 核心逻辑：先取绝对值，再对 100 取模，最后 (v/10)<<4 | (v%10)。
 * 注意：超出 2 位的部分按模 100 截断（例如年份 2025 会取 25，正是协议要求）；
 *       负数取绝对值，不会产生 0xF? 之类的非 BCD 码。
 * ------------------------------------------------------------------ */
static uint8_t bcd8(int v)
{
    if (v < 0) v = -v;
    v %= 100;
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

/* ------------------------------------------------------------------
 * put_common_position —— 写 0x0200 的公共 28 字节定位块
 * 功能：把报警/状态/经纬度/海拔/速度/方向/UTC 时间按协议顺序写入消息体前 28 字节。
 * 参数：body —— uint8_t *，输出缓冲（至少 28 字节）；
 *       alarm —— int，报警标志位；
 *       status —— uint32_t，状态位（本函数可能追加南纬/西经位）；
 *       lat/lon —— double，纬度/经度（度，正北正东）；
 *       alt_m —— int，海拔（米）；speed_kph —— double，速度（km/h）；
 *       direction —— int，方向角（度）；utc_t —— time_t，该定位点的 UTC 时间。
 * 返回值：无。
 * 核心逻辑（字节偏移固定，不可调整顺序）：
 *   0..3   报警标志（BIG32）
 *   4..7   状态位（BIG32）：lat<0 置 bit2（南纬）、lon<0 置 bit3（西经）
 *   8..11  纬度 1e-6 度定点（绝对值四舍五入，符号靠状态位表达）
 *   12..15 经度 1e-6 度定点
 *   16..17 海拔，钳位到 [0,65535]
 *   18..19 速度 0.1km/h，钳位到 [0,65535]
 *   20..21 方向，取模到 [0,359]
 *   22..27 UTC 年月日时分秒各 1 字节 BCD
 * 注意：
 *   - 方向先 %360，负数再补 360，保证落在 0..359；
 *   - 经纬度用 llround(fabs(x)*1e6)，不要改成截断，否则与原实现差 1 个单位；
 *   - UTC 分量用 gmtime_r 取得，与本地时区无关；
 *   - 已超出 65535 的海拔/速度按钳位值上报，不报错。
 * ------------------------------------------------------------------ */
static void put_common_position(uint8_t *body, int alarm, uint32_t status,
                                double lat, double lon, int alt_m, double speed_kph,
                                int direction, time_t utc_t)
{
    struct tm g;
    uint32_t lat_raw, lon_raw;
    int spd10;
    int dir = direction % 360;

    if (dir < 0) dir += 360;
    memset(&g, 0, sizeof(g));
    gmtime_r(&utc_t, &g);
    lat_raw = (uint32_t)llround(fabs(lat) * 1000000.0);
    lon_raw = (uint32_t)llround(fabs(lon) * 1000000.0);
    if (lat < 0) status |= (1u << 2);  /* 南纬 */
    if (lon < 0) status |= (1u << 3);  /* 西经 */

    proto_put_u32(body + 0, (uint32_t)alarm);
    proto_put_u32(body + 4, status);
    proto_put_u32(body + 8, lat_raw);
    proto_put_u32(body + 12, lon_raw);
    proto_put_u16(body + 16, (uint16_t)clamp_int(alt_m, 0, 65535));
    spd10 = (int)llround(speed_kph * 10.0);
    proto_put_u16(body + 18, (uint16_t)clamp_int(spd10, 0, 65535));
    proto_put_u16(body + 20, (uint16_t)dir);
    body[22] = bcd8(g.tm_year + 1900);
    body[23] = bcd8(g.tm_mon + 1);
    body[24] = bcd8(g.tm_mday);
    body[25] = bcd8(g.tm_hour);
    body[26] = bcd8(g.tm_min);
    body[27] = bcd8(g.tm_sec);
}

/* ------------------------------------------------------------------
 * proto_build_0200 —— 由运行状态快照构造 0x0200 位置汇报消息体
 * 功能：把 SysStatus 快照里的定位/报警/执行器/温度信息编码成 0x0200 消息体。
 * 参数：body/sz —— 输出缓冲与长度（要求 sz >= 60，否则返回 0）；
 *       s —— const SysStatus *，当前运行状态快照；
 *       now_utc —— time_t，本次上报的 UTC 时间。
 * 返回值：uint16_t —— 消息体长度：常态 28+6=34，温度有效时 28+6+4=38；参数非法返回 0。
 * 核心逻辑：
 *   1) 报警标志：buzzer_on -> bit15（本终端蜂鸣器报警中），
 *      work_status==1 -> bit2（疲劳驾驶）；
 *   2) 状态位：gps_ok -> bit1（定位有效），door_open -> bit22，
 *      fan_on -> bit23；南纬/西经由 put_common_position 追加；
 *   3) 前 28 字节公共定位块；
 *   4) 附加项 0x01 长度 0x04：累计里程 DWORD，单位 1/10 km；
 *   5) 若 temp_valid 为真，追加附加项 0xE1 长度 0x02：样品箱温度 int16，单位 1/100℃。
 * 注意：
 *   - 附加项顺序与取值不可调整：先里程后温度，温度无效时整项省略（体长 34）；
 *   - 温度按 int16 有符号补码写，-600 编码为 0xFDA8；
 *   - s 为 NULL 时返回 0；本函数只读快照，不访问全局状态、不加锁。
 * ------------------------------------------------------------------ */
uint16_t proto_build_0200(uint8_t *body, size_t sz, const SysStatus *s, time_t now_utc)
{
    int alarm = 0;
    uint32_t status = 0;
    uint16_t n = 28;

    if (!body || !s || sz < 60) return 0;
    if (s->buzzer_on) alarm |= (1 << 15);
    if (s->work_status == 1) alarm |= (1 << 2);
    if (s->gps_ok) status |= (1 << 1);
    if (s->door_open) status |= (1u << 22);
    if (s->fan_on) status |= (1u << 23);

    put_common_position(body, alarm, status, s->lat, s->lon, s->alt_m,
                        s->speed_kph, s->direction, now_utc);

    /* 附加项 0x01 里程 DWORD, 1/10 km */
    body[n++] = 0x01;
    body[n++] = 0x04;
    proto_put_u32(body + n, s->mileage_dm);
    n += 4;
    /* 附加项 0xE1 样品箱温度 WORD 有符号 1/100℃ */
    if (s->temp_valid) {
        body[n++] = 0xE1;
        body[n++] = 0x02;
        proto_put_u16(body + n, (uint16_t)(int16_t)s->temp_centi);
        n += 2;
    }
    return n;
}

/* ------------------------------------------------------------------
 * proto_build_0200_point —— 构造单点 0x0200 消息体（历史轨迹补传）
 * 功能：只为单个历史定位点生成 0x0200 消息体，报警/状态位由调用方给定。
 * 参数：body/sz —— 输出缓冲与长度（要求 sz >= 60，否则返回 0）；
 *       alarm —— int，报警标志；status —— uint32_t，状态位（南纬/西经位会自动追加）；
 *       lat/lon —— double，纬度/经度；alt_m —— int，海拔（米）；
 *       speed_kph —— double，速度（km/h）；direction —— int，方向角；
 *       utc_t —— time_t，该点的 UTC 时间；
 *       include_extras —— int，1 时追加"里程 DWORD"扩展项（值固定 0），0 时只发基础 28 字节。
 * 返回值：uint16_t —— 消息体长度（28，或 34 含里程项）；参数非法返回 0。
 * 核心逻辑：公共定位块 + 可选附加项 0x01/0x04/0。
 * 注意：
 *   - 历史点位不携带温度，因此不生成 0xE1 附加项；
 *   - 扩展项里程固定写 0（历史点无当时里程），与旧实现一致，不要改成当前里程；
 *   - alarm/status 直接按调用方传入写出，不会被清零。
 * ------------------------------------------------------------------ */
uint16_t proto_build_0200_point(uint8_t *body, size_t sz, int alarm, uint32_t status,
                                double lat, double lon, int alt_m, double speed_kph,
                                int direction, time_t utc_t, int include_extras)
{
    uint16_t n = 28;

    if (!body || sz < 60) return 0;
    put_common_position(body, alarm, status, lat, lon, alt_m, speed_kph, direction, utc_t);
    if (include_extras) {
        body[n++] = 0x01;
        body[n++] = 0x04;
        proto_put_u32(body + n, 0);
        n += 4;
    }
    return n;
}

/* ------------------------------------------------------------------
 * proto_build_0001 —— 构造 0x0001 终端通用应答消息体
 * 功能：生成 5 字节应答体，告知平台某条下行指令已被处理。
 * 参数：body —— uint8_t *，输出缓冲（至少 5 字节）；
 *       ack_seq —— uint16_t，被应答指令的流水号；
 *       ack_id —— uint16_t，被应答指令的消息 ID；
 *       result —— uint8_t，结果：0 成功，1 失败。
 * 返回值：无。
 * 核心逻辑：0..1 应答流水号，2..3 应答消息 ID，4 结果（均为大端）。
 * 注意：不做长度检查与参数校验；result 只写 1 字节，非 0 即"失败"语义。
 * ------------------------------------------------------------------ */
void proto_build_0001(uint8_t *body, uint16_t ack_seq, uint16_t ack_id, uint8_t result)
{
    if (!body) return;
    proto_put_u16(body + 0, ack_seq);
    proto_put_u16(body + 2, ack_id);
    body[4] = result;
}

/* ------------------------------------------------------------------
 * proto_build_0019 —— 构造 0x0019 温度阈值设置应答消息体
 * 功能：生成 9 字节应答体，回送 0x8819 阈值下发指令的处理结果与当前生效阈值。
 * 参数：body —— uint8_t *，输出缓冲（至少 9 字节）；
 *       ack_seq —— uint16_t，被应答指令的流水号；
 *       result —— uint8_t，结果：0 成功，1 失败；
 *       upper/lower —— int，当前生效的温度上下限，单位 1/100℃。
 * 返回值：无。
 * 核心逻辑：0..1 应答流水号；2..3 固定为 MSG_TEMP_SET(0x8819)；4 结果；
 *           5..6 上限 int16；7..8 下限 int16（均为大端补码）。
 * 注意：
 *   - 失败时也要回送阈值，且必须是"当前仍生效的旧值"，由调用方保证传入；
 *   - 阈值按 int16 有符号补码编码：12.50℃ -> 0x04E2，-6.00℃ -> 0xFDA8；
 *   - 协议示例把 -6.00℃ 写作 0xFDC8（实为 -5.68℃），终端按补码定义编码，保持规范优先。
 * ------------------------------------------------------------------ */
void proto_build_0019(uint8_t *body, uint16_t ack_seq, uint8_t result, int upper, int lower)
{
    if (!body) return;
    proto_put_u16(body + 0, ack_seq);
    proto_put_u16(body + 2, MSG_TEMP_SET);
    body[4] = result;
    /* 回送当前生效阈值: 失败时为旧值 (调用方传入即当前生效值) */
    proto_put_u16(body + 5, (uint16_t)(int16_t)upper);
    proto_put_u16(body + 7, (uint16_t)(int16_t)lower);
}

/* ------------------------- 自检 ------------------------- */

/* 自检失败计数：每个用例由 ST_CHECK 累加，%s 为用例说明。 */
static int st_fail;

/* 自检断言宏：条件成立打印 [PASS]，否则打印 [FAIL] 并累加失败计数。 */
#define ST_CHECK(cond, msg) do { \
        if (!(cond)) { printf("  [FAIL] %s\n", msg); st_fail++; } \
        else { printf("  [PASS] %s\n", msg); } \
    } while (0)

/* ------------------------------------------------------------------
 * proto_selftest —— 协议关键路径自检
 * 功能：用固定样例帧覆盖校验码、转义往返、经纬度编码、时间 BCD、阈值应答等关键路径，
 *       供命令行 --selftest 使用（不依赖硬件、线程与网络）。
 * 参数：无（依赖 g_cfg 中已装载的手机号/终端 ID）。
 * 返回值：int —— 1 全部用例通过；0 存在失败用例。
 * 核心逻辑（用例顺序固定）：
 *   1) 解析 0x0002 心跳样例帧，并用相同参数重建，逐字节比对；
 *   2) 消息体内含 0x7E/0x7D 的转义往返，并检查转义后帧长 32 与转义字节位置；
 *   3) 解析 0x0200 定位样例帧，逐字段核对报警/状态/经纬度/时间 BCD/里程项；
 *   4) 解析 0x8819 阈值样例帧，核对 0x04E2=12.50℃、0xFDC8=-5.68℃；
 *   5) 0x0019 应答体回送样例阈值与 -6.00℃ 补码 0xFDA8；
 *   6) 0x0001 通用应答体 5 字节；
 *   7) 用 SysStatus 组装 0x0200（门开+风扇开+蜂鸣器+温度越界），核对体长 38、
 *      附加项位置、报警/状态位与 UTC 时间 BCD。
 * 注意：
 *   - 样例帧固定使用示例 BCD 091111222201，自检期间临时覆盖 g_cfg 的
 *     phone_bcd/term_bcd 并在返回前恢复，避免现场配置导致自检误报；
 *   - 只写 stdout，除上述临时覆盖外不改变任何全局状态；
 *   - 依赖 printf 与 memcmp，不依赖浮点打印，便于在交叉环境比对输出。
 * ------------------------------------------------------------------ */
int proto_selftest(void)
{
    static const uint8_t hb[] = {
        0x7E,0x00,0x02,0x00,0x00,0x09,0x11,0x11,0x22,0x22,0x01,0x09,0x11,0x11,0x22,0x22,0x01,
        0x00,0x01,0x00,0x00,0x00,0x00,0x03,0x7E
    };
    static const uint8_t p0200[] = {
        0x7E,0x02,0x00,0x00,0x22,0x09,0x11,0x11,0x22,0x22,0x01,0x09,0x11,0x11,0x22,0x22,0x01,
        0x00,0x03,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x02,0x02,0x45,0xB7,
        0xD6,0x06,0xDA,0xC1,0xD2,0x00,0x00,0x00,0x00,0x00,0x00,0x25,0x10,0x28,0x11,0x29,0x20,
        0x01,0x04,0x00,0x00,0x00,0x00,0xC8,0x7E
    };
    static const uint8_t set8819[] = {
        0x7E,0x88,0x19,0x00,0x04,0x09,0x11,0x11,0x22,0x22,0x01,0x09,0x11,0x11,0x22,0x22,0x01,
        0x00,0x0E,0x00,0x00,0x00,0x00,0x04,0xE2,0xFD,0xC8,0x48,0x7E
    };
    ProtoFrame f;
    uint8_t body[64], frame[256];
    size_t n;
    int r;
    char saved_phone[13];
    char saved_term[13];

    st_fail = 0;
    snprintf(saved_phone, sizeof(saved_phone), "%s", g_cfg.phone_bcd);
    snprintf(saved_term, sizeof(saved_term), "%s", g_cfg.term_bcd);
    /* 样例帧固定使用示例 BCD，避免现场配置的手机号/终端 ID 导致重建用例失败 */
    snprintf(g_cfg.phone_bcd, sizeof(g_cfg.phone_bcd), "091111222201");
    snprintf(g_cfg.term_bcd, sizeof(g_cfg.term_bcd), "091111222201");
    printf("== 协议自检 ==\n");
    printf("  cfg phone=%s term=%s\n", g_cfg.phone_bcd, g_cfg.term_bcd);

    /* 1. 心跳帧解析 + 校验 */
    r = proto_parse(hb, sizeof(hb), &f);
    ST_CHECK(r == (int)sizeof(hb) && f.msg_id == MSG_HEARTBEAT && f.seq == 1 && f.body_len == 0,
             "解析 0x0002 心跳示例帧");
    ST_CHECK(proto_build(frame, sizeof(frame), MSG_HEARTBEAT, 1, NULL, 0) == sizeof(hb) &&
             memcmp(frame, hb, sizeof(hb)) == 0,
             "按示例参数重建 0x0002 心跳帧逐字节一致");

    /* 2. 转义往返: 消息体内含 7E / 7D */
    {
        uint8_t special[5] = {0x30, 0x7E, 0x08, 0x7D, 0x55};
        n = proto_build(frame, sizeof(frame), 0x0900, 2, special, 5);
        r = (n > 0) ? proto_parse(frame, n, &f) : -1;
        ST_CHECK(r == (int)n && f.msg_id == 0x0900 && f.body_len == 5 &&
                 memcmp(f.body, special, 5) == 0,
                 "转义往返 (7E->7D02, 7D->7D01)");
        ST_CHECK(n == 32 && frame[1] == 0x09 &&
                 frame[23] == 0x30 && frame[24] == 0x7D && frame[25] == 0x02 &&
                 frame[27] == 0x7D && frame[28] == 0x01,
                 "转义后帧长度32与转义字节(7D02/7D01)正确");
    }

    /* 3. 0x0200 常规定位示例逐字段解析 */
    r = proto_parse(p0200, sizeof(p0200), &f);
    ST_CHECK(r == (int)sizeof(p0200) && f.msg_id == MSG_POS_REPORT && f.body_len == 34,
             "解析 0x0200 定位示例帧 (体长34)");
    if (f.msg_id == MSG_POS_REPORT && f.body_len == 34) {
        uint32_t alarm = proto_get_u32(f.body + 0);
        uint32_t status = proto_get_u32(f.body + 4);
        ST_CHECK(alarm == 0 && status == 0x00000002u, "报警标志=0, 状态=0x00000002(定位)");
        ST_CHECK(proto_get_u32(f.body + 8) == 38123478u && proto_get_u32(f.body + 12) == 114999762u,
                 "纬度 38.123478 / 经度 114.999762");
        ST_CHECK(f.body[28] == 0x01 && f.body[29] == 0x04 && proto_get_u32(f.body + 30) == 0,
                 "附加项 0x01 里程 = 0");
        ST_CHECK(f.body[22] == 0x25 && f.body[23] == 0x10 && f.body[24] == 0x28,
                 "时间 BCD 25-10-28 11:29:20");
    }

    /* 4. 0x8819 阈值下发解析
     * 注意: 规范/示例把 -6.00℃ 标注为 0xFDC8, 但按“有符号 WORD, 1/100℃, 补码”
     *       计算, 0xFDC8 = -568 = -5.68℃; -6.00℃ 应为 -600 = 0xFDA8.
     *       终端按规范定义(补码)解析, 因此示例值解析为 -5.68℃. */
    r = proto_parse(set8819, sizeof(set8819), &f);
    ST_CHECK(r == (int)sizeof(set8819) && f.msg_id == MSG_TEMP_SET && f.body_len == 4 &&
             (int16_t)proto_get_u16(f.body) == 1250 && (int16_t)proto_get_u16(f.body + 2) == -568,
             "解析 0x8819 阈值 (上限 0x04E2=12.50℃, 0xFDC8=-5.68℃)");
    ST_CHECK((uint16_t)(int16_t)(-600) == 0xFDA8, "-6.00℃ 的补码应为 0xFDA8 (规范示例 0xFDC8 系笔误)");

    /* 5. 0x0019 应答体: 原样回送示例阈值 -> 与数据指令帧体一致; 另校验 -6.00℃ 编码 */
    proto_build_0019(body, 0x000E, 0, 1250, -568);
    {
        uint8_t exp[9] = {0x00,0x0E,0x88,0x19,0x00,0x04,0xE2,0xFD,0xC8};
        ST_CHECK(memcmp(body, exp, 9) == 0, "0x0019 应答体 9 字节(回送 04E2/FDC8 与示例一致)");
    }
    proto_build_0019(body, 0x000E, 0, 1250, -600);
    {
        uint8_t exp[9] = {0x00,0x0E,0x88,0x19,0x00,0x04,0xE2,0xFD,0xA8};
        ST_CHECK(memcmp(body, exp, 9) == 0, "0x0019 应答体 -6.00℃ 编码为 FD A8");
    }

    /* 6. 0x0001 通用应答体 */
    proto_build_0001(body, 0x0001, 0x8811, 0x00);
    {
        uint8_t exp[5] = {0x00,0x01,0x88,0x11,0x00};
        ST_CHECK(memcmp(body, exp, 5) == 0, "0x0001 通用应答体 5 字节");
    }

    /* 7. 组装 0x0200 报文: 温度越界示例 -> 体长 38, 3 个附加项状态 */
    {
        SysStatus s;
        uint16_t bl;
        memset(&s, 0, sizeof(s));
        s.gps_ok = 1; s.lat = 38.042331; s.lon = 114.520388;
        s.temp_valid = 1; s.temp_centi = 1315;
        s.temp_upper = 1250; s.temp_lower = -600;
        s.fan_on = 1; s.buzzer_on = 1; s.door_open = 1; s.mileage_dm = 17;
        bl = proto_build_0200(body, sizeof(body), &s, (time_t)1761895506); /* 2025-10-31 07:25:06 UTC */
        ST_CHECK(bl == 38, "0x0200 体长 = 28+6+4 = 38");
        ST_CHECK(body[28] == 0x01 && body[34] == 0xE1 && body[35] == 0x02 &&
                 (int16_t)proto_get_u16(body + 36) == 1315,
                 "附加项: 里程 + 0xE1 温度 13.15℃");
        {
            uint32_t alarm = proto_get_u32(body);
            uint32_t status = proto_get_u32(body + 4);
            ST_CHECK((alarm & (1u << 15)) && (status & (1u << 22)) && (status & (1u << 23)),
                     "报警 bit15=蜂鸣器, 状态 bit22=门开 bit23=风扇开");
        }
        ST_CHECK(body[25] == 0x07 && body[26] == 0x25 && body[27] == 0x06,
                 "时间按 UTC BCD 编码");
    }

    snprintf(g_cfg.phone_bcd, sizeof(g_cfg.phone_bcd), "%s", saved_phone);
    snprintf(g_cfg.term_bcd, sizeof(g_cfg.term_bcd), "%s", saved_term);
    printf("== 自检结果: %s (%d 失败) ==\n", st_fail == 0 ? "全部通过" : "存在失败", st_fail);
    return st_fail == 0;
}
