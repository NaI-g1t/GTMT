#ifndef GTMT_UTIL_H
#define GTMT_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* =====================================================================
 * 通用工具：日志、时间、温度格式、字符串、文件、CSV、十六进制、地理距离
 * 本模块不依赖任何业务头文件，可被业务层与驱动层共同使用。
 * ===================================================================== */

/* 单调时钟，单位毫秒。用于所有超时、周期与节拍计算（不受系统改时影响）。 */
uint64_t util_now_ms(void);

/* 相对休眠（毫秒），ms<=0 时立即返回。 */
void util_sleep_ms(int ms);

/* 带时间戳的控制台日志，行尾自动换行，内部加锁保证多线程整行输出。
 * 参数：fmt —— printf 风格格式串，后接可变参数。
 * 返回值：无。 */
void log_line(const char *fmt, ...);

/* 格式化本地时间。
 * 参数：t —— 时间戳；out/sz —— 输出缓冲与长度。
 * fmt_local_time   输出 "YYYY-MM-DD HH:MM:SS"（19 字符）
 * fmt_compact_time 输出 "YYYYMMDDhhmmss"（14 字符，用于文件名）
 * 返回值：无。 */
void fmt_local_time(time_t t, char *out, size_t sz);
void fmt_compact_time(time_t t, char *out, size_t sz);

/* 温度整数（1/100℃）与字符串互转。
 * temp_to_str：把 1250 转成 "12.50"、-600 转成 "-6.00"。
 * temp_parse ：把 "12.5" 解析为 1250。
 * 返回值：temp_parse 返回 1 表示解析成功，0 表示格式非法。 */
void temp_to_str(int centi, char *out, size_t sz);
int  temp_parse(const char *s, int *centi);

/* 时间参数归一化："YYYY-MM-DD" 补全为完整时间串。
 * 参数：s —— 输入；out/sz —— 输出；is_end —— 1 时补 "23:59:59"，0 时补 "00:00:00"。
 * 返回值：1 成功，0 格式非法。 */
int  time_arg_normalize(const char *s, char *out, size_t sz, int is_end);

/* 去掉首尾空白字符（就地修改）。 */
void str_trim(char *s);

/* CSV 字段净化：逗号替换为中文逗号，去掉换行与回车（就地修改）。 */
void sanitize_csv(char *s);

/* 严格整数解析：整串必须是可选符号加数字。
 * 返回值：1 成功并写入 *v，0 失败。 */
int  parse_int_strict(const char *s, int *v);

/* 文件与目录。
 * file_exists    ：1 存在，0 不存在。
 * ensure_dir     ：逐级创建目录，1 成功，0 失败。
 * write_file_atomic：先写 <path>.tmp 再原子改名，1 成功，0 失败。 */
int  file_exists(const char *path);
int  ensure_dir(const char *path);
int  write_file_atomic(const char *path, const char *content);

/* 简单 CSV 行拆分：按逗号切分，最多 max_fields 个字段。
 * 参数：line —— 待拆分行（会被就地修改）；fields —— 字段指针数组。
 * 返回值：字段个数。说明：不支持带逗号的引号字段，写库前需先 sanitize_csv。 */
int  csv_split(char *line, char **fields, int max_fields);

/* 读取一行并去掉行尾 \r\n。
 * 参数：fp —— 文件；buf/sz —— 缓冲区；first_line —— 首次调用置 1，用于跳过 UTF-8 BOM。
 * 返回值：1 读到一行，0 到达文件末尾。 */
int  read_line_strip(FILE *fp, char *buf, size_t sz, int *first_line);

/* 十六进制文本与字节数组互转。
 * bytes_to_hex：返回写入的字符数（不含结尾 '\0'）。
 * hex_to_bytes：返回解出的字节数；格式错误返回 -1。 */
size_t bytes_to_hex(const uint8_t *in, size_t n, char *out, size_t out_sz);
int    hex_to_bytes(const char *hex, uint8_t *out, size_t out_sz);

/* 两点间球面距离（Haversine），单位米。 */
double haversine_m(double lat1, double lon1, double lat2, double lon2);

/* 把 v 限制在 [lo, hi] 区间内并返回。 */
int    clamp_int(int v, int lo, int hi);

/* 由日期时间字段构造时间戳（不依赖本机时区）。
 * time_from_utc_fields     ：字段按 UTC 解释
 * time_from_beijing_fields ：字段按北京时间（UTC+8）解释
 * 返回值：time_t 时间戳；字段非法时返回 0。 */
time_t time_from_utc_fields(int y, int mo, int d, int h, int mi, int se);
time_t time_from_beijing_fields(int y, int mo, int d, int h, int mi, int se);

#endif /* GTMT_UTIL_H */
