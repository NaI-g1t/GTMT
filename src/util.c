/* util.c - 通用工具实现：时钟、日志、时间/温度格式、字符串、文件、CSV、十六进制、地理距离
 *
 * 本文件只依赖 C 标准库与 POSIX（Linux/ARM）接口，不引用任何业务头文件，
 * 因此可被 src 目录下的业务模块与 driver 目录下的驱动模块共同使用。
 * 目标平台只有 Linux/ARM，故不保留任何平台条件编译分支。
 */
#include "util.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* 日志整行输出互斥锁：静态初始化，避免运行期惰性初始化带来的竞态。 */
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------
 * util_now_ms —— 读取单调时钟毫秒数
 * 功能：返回 CLOCK_MONOTONIC 的毫秒值，供全部超时、周期与节拍计算使用。
 * 参数：无。
 * 返回值：uint64_t —— 自单调时钟原点起的毫秒数；取时钟失败时返回 0。
 * 核心逻辑：clock_gettime(CLOCK_MONOTONIC) 取秒/纳秒，折算为 毫秒 = 秒*1000 + 纳秒/1e6。
 * 注意：该值不受系统改时（NTP 校时、手工改表）影响，只能用于计算时间差，
 *       不能当作墙钟时间使用；老工具链的 clock_gettime 在 librt 中，链接需 -lrt。
 * ------------------------------------------------------------------ */
uint64_t util_now_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------
 * util_sleep_ms —— 相对休眠指定毫秒
 * 功能：让当前线程休眠 ms 毫秒，用于各业务线程的周期节拍。
 * 参数：ms —— int，休眠毫秒数；<= 0 时立即返回。
 * 返回值：无。
 * 核心逻辑：把毫秒拆成 timespec 的 tv_sec/tv_nsec，调用 nanosleep 一次。
 * 注意：与旧实现保持一致，只调用一次 nanosleep，被信号中断时提前返回（不重试），
 *       上层周期循环按"至少间隔"方式运行，提前返回不会累积误差。
 * ------------------------------------------------------------------ */
void util_sleep_ms(int ms)
{
    struct timespec ts;

    if (ms <= 0) return;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ------------------------------------------------------------------
 * log_line —— 带时间戳的整行日志输出
 * 功能：按 "[YYYY-MM-DD HH:MM:SS] 正文\n" 的格式输出一行日志到 stdout。
 * 参数：fmt —— const char *，printf 风格格式串；其后为可变参数列表。
 * 返回值：无。
 * 核心逻辑：
 *   1) 先取当前墙钟时间并格式化为本地时间串（格式化在锁外完成，缩短临界区）；
 *   2) 用 vsnprintf 把正文写入 1024 字节的栈缓冲（自动截断并保证 '\0' 结尾）；
 *   3) 加 g_log_lock 后一次 printf 输出整行并 fflush，解锁。
 * 注意：
 *   - 互斥锁保证多线程下不会出现两条日志字符交错；静态初始化，无初始化竞态。
 *   - 正文超过 1023 字节会被截断，但行结构与换行始终完整。
 *   - 内部只用一把日志锁，禁止在锁内再次调用 log_line（会死锁）。
 * ------------------------------------------------------------------ */
void log_line(const char *fmt, ...)
{
    char buf[1024];
    char ts[32];
    va_list ap;

    if (!fmt) return;
    fmt_local_time(time(NULL), ts, sizeof(ts));
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_log_lock);
    printf("[%s] %s\n", ts, buf);
    fflush(stdout);
    pthread_mutex_unlock(&g_log_lock);
}

/* ------------------------------------------------------------------
 * fmt_local_time —— 把时间戳格式化为本地时间串
 * 功能：输出 "YYYY-MM-DD HH:MM:SS"（19 字符）形式的本地时间。
 * 参数：t —— time_t，待格式化的时间戳；
 *       out —— char *，输出缓冲；sz —— size_t，缓冲长度。
 * 返回值：无。缓冲不足时 strftime 会返回 0，此时输出被置为空串。
 * 核心逻辑：localtime_r 把时间戳拆成"本机时区"的 struct tm，再交给 strftime 格式化。
 * 注意：
 *   - 结果随进程 TZ 环境变量/系统时区变化，仅用于控制台日志等人读场景，
 *     报文内的时间编码一律走 UTC，不受本函数影响。
 *   - out 为 NULL 或 sz 为 0 时直接返回，不解引用。
 * ------------------------------------------------------------------ */
void fmt_local_time(time_t t, char *out, size_t sz)
{
    struct tm tmv;

    if (!out || sz == 0) return;
    out[0] = '\0';
    memset(&tmv, 0, sizeof(tmv));
    if (!localtime_r(&t, &tmv)) return;
    if (strftime(out, sz, "%Y-%m-%d %H:%M:%S", &tmv) == 0) out[0] = '\0';
}

/* ------------------------------------------------------------------
 * fmt_compact_time —— 把时间戳格式化为紧凑时间串
 * 功能：输出 "YYYYMMDDhhmmss"（14 字符）形式的本地时间，用于文件名/目录名。
 * 参数：t —— time_t，时间戳；out —— char *，输出缓冲；sz —— size_t，缓冲长度。
 * 返回值：无。缓冲不足时输出被置为空串（避免使用未定义的缓冲内容）。
 * 核心逻辑：localtime_r 拆本地时间后按 "%Y%m%d%H%M%S" 格式化。
 * 注意：同样是本地时区语义；做文件名时必须保证 sz >= 15 才能得到完整 14 字符。
 * ------------------------------------------------------------------ */
void fmt_compact_time(time_t t, char *out, size_t sz)
{
    struct tm tmv;

    if (!out || sz == 0) return;
    out[0] = '\0';
    memset(&tmv, 0, sizeof(tmv));
    if (!localtime_r(&t, &tmv)) return;
    if (strftime(out, sz, "%Y%m%d%H%M%S", &tmv) == 0) out[0] = '\0';
}

/* ------------------------------------------------------------------
 * temp_to_str —— 温度整数转字符串
 * 功能：把 1/100℃ 的整数转成两位小数的十进制文本。
 * 参数：centi —— int，温度值（1/100℃），例如 1250 / -600；
 *       out —— char *，输出缓冲；sz —— size_t，缓冲长度。
 * 返回值：无。
 * 核心逻辑：用 long 承接入参后按符号分两支，整数部分与小数部分分别取商和余数，
 *           负值先取绝对值再统一加 '-'，格式串 "%ld.%02ld" / "-%ld.%02ld"。
 * 注意：
 *   - 1250 → "12.50"，-600 → "-6.00"，0 → "0.00"，-5 → "-0.05"。
 *   - 用 long 承接是为了避免对 INT_MIN 取负造成的溢出（旧实现存在该未定义行为），
 *     对 int 范围内的正常输入输出与旧实现逐字符一致。
 *   - 缓冲不足时 snprintf 截断，调用方需保证 sz >= 8。
 * ------------------------------------------------------------------ */
void temp_to_str(int centi, char *out, size_t sz)
{
    long v;

    if (!out || sz == 0) return;
    v = (long)centi;
    if (v < 0) snprintf(out, sz, "-%ld.%02ld", (-v) / 100, (-v) % 100);
    else snprintf(out, sz, "%ld.%02ld", v / 100, v % 100);
}

/* ------------------------------------------------------------------
 * temp_parse —— 温度字符串转整数
 * 功能：把 "12.5"、"-6"、"13.15" 之类的十进制文本解析成 1/100℃ 整数。
 * 参数：s —— const char *，待解析文本；centi —— int *，解析结果输出（1/100℃）。
 * 返回值：int —— 1 解析成功；0 格式非法或越界（此时不修改 *centi）。
 * 核心逻辑：strtod 整串解析（必须整串都是数字，尾部禁止残留字符），
 *           先做 [-100.0, 200.0]℃ 范围校验，再四舍五入到 1/100℃：
 *           正值 x*100+0.5、负值 x*100-0.5 后取整，等价于"远离零方向四舍五入"。
 * 注意：
 *   - 空串、纯空白、带单位（"12.5C"）均判为非法。
 *   - 范围 [-100.0, 200.0]℃ 对应 [-10000, 20000]（1/100℃），超出即拒绝，
 *     防止平台下发/命令行输入把阈值写坏。
 * ------------------------------------------------------------------ */
int temp_parse(const char *s, int *centi)
{
    double v;
    char *end = NULL;

    if (!s || !*s || !centi) return 0;
    errno = 0;
    v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0') return 0;
    if (v < -100.0 || v > 200.0) return 0;
    *centi = (int)(v >= 0 ? v * 100.0 + 0.5 : v * 100.0 - 0.5);
    return 1;
}

/* ------------------------------------------------------------------
 * valid_ymd_hms —— 校验 "YYYY-MM-DD HH:MM:SS" 格式串
 * 功能：判断字符串是否为合法的完整日期时间串，并做范围校验。
 * 参数：s —— const char *，待校验文本（长度由调用方保证为 19）。
 * 返回值：int —— 1 合法；0 格式不符或字段越界。
 * 核心逻辑：sscanf 按 6 个字段解析，必须恰好取到 6 个（否则格式不符）；
 *           年份限 2000~2100，月 1~12，日 1~31，时 <=23，分/秒 <=59。
 * 注意：
 *   - 只做粗粒度校验，不校验"2 月 30 日"这类日历非法日，与旧实现保持一致；
 *   - 不做时区换算，仅用于命令行/配置文件的时间参数归一化。
 * ------------------------------------------------------------------ */
static int valid_ymd_hms(const char *s)
{
    int y, mo, d, h = 0, mi = 0, se = 0;
    int n = sscanf(s, "%4d-%2d-%2d %2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se);

    if (n != 6) return 0;
    if (y < 2000 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    if (h > 23 || mi > 59 || se > 59) return 0;
    return 1;
}

/* ------------------------------------------------------------------
 * time_arg_normalize —— 时间参数归一化
 * 功能：把命令行/配置里的时间参数补齐成完整的 "YYYY-MM-DD HH:MM:SS"。
 * 参数：s —— const char *，输入文本，支持 10/16/19 字符三种形态；
 *       out —— char *，输出缓冲；sz —— size_t，缓冲长度；
 *       is_end —— int，1 表示补 "23:59:59"（区间结束），0 表示补 "00:00:00"。
 * 返回值：int —— 1 成功；0 输入为空或格式非法（此时 out 内容未定义）。
 * 核心逻辑：
 *   1) 长度 10 且第 5/8 个字符为 '-'：视为 "YYYY-MM-DD"，校验范围后拼接
 *      is_end ? "23:59:59" : "00:00:00"；
 *   2) 长度 19：交给 valid_ymd_hms 校验后原样复制；
 *   3) 长度 16：视为 "YYYY-MM-DD HH:MM"，补 ":00" 后再按完整格式校验。
 * 注意：
 *   - 其余长度一律判非法；
 *   - out 缓冲必须能容纳 19 字符加结尾 '\0'（sz >= 20），否则 snprintf 截断。
 * ------------------------------------------------------------------ */
int time_arg_normalize(const char *s, char *out, size_t sz, int is_end)
{
    size_t len;

    if (!s || !*s || !out || sz == 0) return 0;
    len = strlen(s);
    if (len == 10 && s[4] == '-' && s[7] == '-') {
        int y, mo, d;
        if (sscanf(s, "%4d-%2d-%2d", &y, &mo, &d) != 3) return 0;
        if (y < 2000 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
        snprintf(out, sz, "%s %s", s, is_end ? "23:59:59" : "00:00:00");
        return 1;
    }
    if (len == 19 && valid_ymd_hms(s)) {
        snprintf(out, sz, "%s", s);
        return 1;
    }
    if (len == 16) { /* YYYY-MM-DD HH:MM */
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%s:00", s);
        if (valid_ymd_hms(tmp)) {
            snprintf(out, sz, "%s", tmp);
            return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------
 * str_trim —— 就地去掉首尾空白
 * 功能：删除字符串首尾的空格、制表符、回车、换行（就地修改）。
 * 参数：s —— char *，待处理字符串（必须以 '\0' 结尾，可为 NULL）。
 * 返回值：无。
 * 核心逻辑：先跳过首部空白字符，若确有前导空白则用 memmove 把剩余内容（含结尾 '\0'）
 *           前移；再从尾部逐字符地把空白改成 '\0'。
 * 注意：只处理上述 4 种 ASCII 空白，不处理全角空格；NULL 直接返回；
 *       不改变非空白字符之间的内容。
 * ------------------------------------------------------------------ */
void str_trim(char *s)
{
    char *p;
    size_t n;

    if (!s) return;
    p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

/* ------------------------------------------------------------------
 * sanitize_csv —— CSV 字段净化
 * 功能：把会破坏 CSV 行结构的字符替换掉（就地修改）。
 * 参数：s —— char *，待净化字段文本（可为 NULL）。
 * 返回值：无。
 * 核心逻辑：逐字符扫描；半角逗号 ',' 替换为半角分号 ';'（避免被当成分隔符），
 *           回车 '\r' 与换行 '\n' 替换为单个空格（保证记录仍是单行）。
 * 注意：
 *   - 与旧实现完全一致：分隔符替换成 ';' 而不是中文逗号，换行替换成空格而不是删除，
 *     这样字段内的分隔感与空格感都保留，且不影响按 ',' 拆行的 csv_split；
 *   - 只处理 ASCII，不做 GBK/UTF-8 多字节字符判断，不会破坏中文；
 *   - 写库前必须先调用本函数，否则字段内的逗号会把 CSV 列错位。
 * ------------------------------------------------------------------ */
void sanitize_csv(char *s)
{
    char *p;

    if (!s) return;
    for (p = s; *p; p++) {
        if (*p == ',') *p = ';';              /* 避免破坏 CSV 列分隔 */
        else if (*p == '\n' || *p == '\r') *p = ' ';
    }
}

/* ------------------------------------------------------------------
 * parse_int_strict —— 严格整数解析
 * 功能：把整串十进制文本解析成 int，拒绝任何多余字符。
 * 参数：s —— const char *，待解析文本；v —— int *，结果输出。
 * 返回值：int —— 1 成功并写入 *v；0 失败（不修改 *v）。
 * 核心逻辑：strtol 以 10 为基解析；要求 errno 未置位、确有数字被消费、
 *           且整串已到 '\0'；再做 [-1000000, 1000000] 范围校验。
 * 注意：
 *   - 允许前导 '+'/'-' 与十进制数字，禁止前后空白、禁止 "12abc"、"0x10"（会被整串校验拒绝）；
 *   - 范围限制用于配置项（周期、端口、阈值等），防止明显越界的输入被接受；
 *   - 空串/NULL 直接判失败。
 * ------------------------------------------------------------------ */
int parse_int_strict(const char *s, int *v)
{
    char *end = NULL;
    long x;

    if (!s || !*s || !v) return 0;
    errno = 0;
    x = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return 0;
    if (x < -1000000 || x > 1000000) return 0;
    *v = (int)x;
    return 1;
}

/* ------------------------------------------------------------------
 * file_exists —— 判断路径是否存在
 * 功能：判断文件或目录是否存在。
 * 参数：path —— const char *，路径。
 * 返回值：int —— 1 存在；0 不存在或无法访问（stat 失败）。
 * 核心逻辑：调用 stat 判断，返回 0 即视为存在；仅判断存在性，不区分文件/目录类型。
 * 注意：无读权限的路径也会返回 0（stat 失败），调用方按"不存在"处理；
 *       path 为 NULL 时返回 0。
 * ------------------------------------------------------------------ */
int file_exists(const char *path)
{
    struct stat st;

    if (!path || !*path) return 0;
    return stat(path, &st) == 0;
}

/* ------------------------------------------------------------------
 * ensure_dir —— 逐级创建目录
 * 功能：确保目录存在，缺失的父目录会被逐级创建（类似 mkdir -p）。
 * 参数：path —— const char *，目录路径。
 * 返回值：int —— 1 已存在或创建成功；0 失败（路径为空、磁盘满、无权限等）。
 * 核心逻辑：
 *   1) 已存在则直接返回 1；
 *   2) 先尝试整体 mkdir（父目录都在时一次成功，避免无谓遍历）；
 *   3) 失败则复制路径到栈缓冲，从第 2 个字符起逐个遇到 '/' 或 '\\' 时临时截断，
 *      对每级前缀做"不存在就 mkdir"，最后再 mkdir 完整路径；
 *   4) mkdir 返回非 0 但 errno 为 EEXIST 时视为成功。
 * 注意：
 *   - 权限固定 0755（与旧实现一致）；
 *   - 路径缓冲 512 字节，超长路径会被截断，调用方需自行保证路径长度；
 *   - 从第 2 个字符开始扫描是为了跳过绝对路径的根 '/'；
 *   - 目标平台是 Linux，'\\' 分支不会命中，保留是为了与旧实现的入参习惯兼容。
 * ------------------------------------------------------------------ */
int ensure_dir(const char *path)
{
    char tmp[512];
    char *p;

    if (!path || !*path) return 0;
    if (file_exists(path)) return 1;
    if (mkdir(path, 0755) == 0) return 1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (*tmp && !file_exists(tmp)) mkdir(tmp, 0755);
            *p = saved;
        }
    }
    if (mkdir(tmp, 0755) == 0) return 1;
    if (errno == EEXIST) return 1;
    return 0;
}

/* ------------------------------------------------------------------
 * write_file_atomic —— 原子写文件
 * 功能：先写 <path>.tmp，落盘后改名覆盖 <path>，避免掉电/并发读到半个文件。
 * 参数：path —— const char *，目标文件路径；content —— const char *，文本内容
 *       （NULL 或空串时写一个空文件）。
 * 返回值：int —— 1 成功；0 失败（路径非法、打开/写入/改名失败）。
 * 核心逻辑：
 *   1) 拼出 "<path>.tmp"；2) fopen "wb" 覆盖写；3) fwrite 全文；
 *   4) fflush + fclose 落盘；5) rename 覆盖目标（POSIX 同名 rename 是原子的）。
 * 注意：
 *   - 任一步失败都会删除 .tmp，避免残留半成品；目标文件保持原内容不变；
 *   - rename 返回非 0 时返回 0（旧实现忽略改名结果恒返回 1，这里按契约返回真实结果）；
 *   - 临时文件路径缓冲 600 字节，超长会被截断；不携带任何文件权限/属主处理。
 * ------------------------------------------------------------------ */
int write_file_atomic(const char *path, const char *content)
{
    char tmp[600];
    FILE *fp;
    size_t len;
    int ok = 1;

    if (!path || !*path) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fp = fopen(tmp, "wb");
    if (!fp) return 0;
    if (content && *content) {
        len = strlen(content);
        if (fwrite(content, 1, len, fp) != len) ok = 0;
    }
    if (fflush(fp) != 0) ok = 0;
    if (fclose(fp) != 0) ok = 0;
    if (!ok) {
        remove(tmp);
        return 0;
    }
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------
 * csv_split —— 简单 CSV 行拆分
 * 功能：按半角逗号把一行拆成最多 max_fields 个字段（就地修改行内容）。
 * 参数：line —— char *，待拆分文本，会被写入 '\0' 作为字段结尾；
 *       fields —— char **，字段起始指针数组，由本函数填充；
 *       max_fields —— int，数组容量。
 * 返回值：int —— 实际字段个数（至少 1；参数非法返回 0）。
 * 核心逻辑：先把首字段指向行首，然后逐字符扫描，每遇到 ',' 就改成 '\0'
 *           并把下一个位置记为新的字段起始，直到行尾或字段数达到 max_fields。
 * 注意：
 *   - 不支持带引号的字段（字段内的逗号必须先经 sanitize_csv 处理掉）；
 *   - 达到 max_fields 后停止切分，最后一个字段会包含剩余全部内容（含未处理的逗号）；
 *   - 空行返回 1，字段为指向行尾 '\0' 的空串；fields 数组不会被清零。
 * ------------------------------------------------------------------ */
int csv_split(char *line, char **fields, int max_fields)
{
    int n = 0;
    char *p;

    if (!line || !fields || max_fields <= 0) return 0;
    p = line;
    fields[n++] = p;
    while (*p && n < max_fields) {
        if (*p == ',') {
            *p = '\0';
            fields[n++] = p + 1;
        }
        p++;
    }
    return n;
}

/* ------------------------------------------------------------------
 * read_line_strip —— 读一行并去掉行尾换行
 * 功能：从文件读一行，去掉行尾的 '\n'/'\r'（兼容 CRLF），首行可选跳过 UTF-8 BOM。
 * 参数：fp —— FILE *，已打开的文件；buf/sz —— 行缓冲与长度；
 *       first_line —— int *，首次调用前置 1（函数会把它清零并尝试去 BOM），
 *                     传 NULL 表示不做 BOM 处理。
 * 返回值：int —— 1 读到一行；0 已到文件末尾（EOF 或无数据，此时 *first_line 置 0）。
 * 核心逻辑：
 *   1) fgets 读入整行（超长行会被截断成多段，本函数不做跨段拼接）；
 *   2) 从尾部循环把 '\n'/'\r' 改成 '\0'，直到遇到普通字符；
 *   3) 若处于首行状态，清零标志，并检查前三字节是否为 EF BB BF，
 *      是则用 memmove 把 BOM 之后的内容（含结尾 '\0'）前移 3 字节。
 * 注意：
 *   - BOM 只可能在文件开头，因此仅在首行处理；行长度不足 3 字节时不会误判；
 *   - BOM 判断只看字节，不判断文件编码，GBK 文件不会命中这 3 字节序列；
 *   - sz 为 0 或 fp/buf 为 NULL 时返回 0，避免 fgets 越界。
 * ------------------------------------------------------------------ */
int read_line_strip(FILE *fp, char *buf, size_t sz, int *first_line)
{
    size_t n;

    if (!fp || !buf || sz == 0) return 0;
    if (!fgets(buf, (int)sz, fp)) {
        if (first_line) *first_line = 0;
        return 0;
    }
    n = strlen(buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    if (first_line && *first_line) {
        *first_line = 0;
        if (n >= 3 && (unsigned char)buf[0] == 0xEF &&
            (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF)
            memmove(buf, buf + 3, n - 3 + 1);
    }
    return 1;
}

/* ------------------------------------------------------------------
 * bytes_to_hex —— 字节数组转大写十六进制文本
 * 功能：把 n 个字节写成 2n 个十六进制字符（大写，无分隔符）并补 '\0'。
 * 参数：in —— const uint8_t *，输入字节；n —— size_t，字节数；
 *       out —— char *，输出缓冲；out_sz —— size_t，缓冲长度（含结尾 '\0'）。
 * 返回值：size_t —— 实际写入的字符数（不含结尾 '\0'）。
 * 核心逻辑：逐字节取高低 4 位查表输出；每次写 2 字符前要求 o+3 <= out_sz
 *           （即 2 个数据字符 + 1 个结尾位都能放下），空间不足即停止并结束字符串。
 * 注意：
 *   - out_sz 为 0 时返回 0 且不写任何内容；
 *   - 空间不足时输出被截断为偶数个字符，返回值为实际字符数，不会越界；
 *   - 输出恒为大写，与原实现一致（离线队列文件依赖该格式，hex_to_bytes 支持大小写）。
 * ------------------------------------------------------------------ */
size_t bytes_to_hex(const uint8_t *in, size_t n, char *out, size_t out_sz)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t i, o = 0;

    if (!in || !out || out_sz == 0) return 0;
    for (i = 0; i < n && o + 3 <= out_sz; i++) {
        out[o++] = hx[in[i] >> 4];
        out[o++] = hx[in[i] & 0x0F];
    }
    out[o] = '\0';
    return o;
}

/* ------------------------------------------------------------------
 * hex_val —— 单个十六进制字符取值
 * 功能：把 '0'-'9'、'a'-'f'、'A'-'F' 转成 0..15。
 * 参数：c —— char，待转换字符。
 * 返回值：int —— 0..15；非十六进制字符返回 -1。
 * 核心逻辑：按三段区间判断后做偏移，大小写都接受。
 * 注意：不处理全角字符、不处理 "\x" 前缀，前缀由调用方负责跳过。
 * ------------------------------------------------------------------ */
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ------------------------------------------------------------------
 * hex_to_bytes —— 十六进制文本转字节数组
 * 功能：把一串十六进制字符解成字节（bytes_to_hex 的逆过程）。
 * 参数：hex —— const char *，以 '\0' 结尾的十六进制文本；
 *       out —— uint8_t *，输出缓冲；out_sz —— size_t，缓冲容量（字节）。
 * 返回值：int —— 解出的字节数；格式错误或缓冲不足返回 -1；空串返回 0。
 * 核心逻辑：逐字符取值，高 4 位先缓存到 hi，取到低 4 位后合成一个字节写出；
 *           遇非法字符时，若已到串尾且没有待拼的高 4 位则视为正常结束；
 *           否则把后续字符当作"可跳过的空白"处理。
 * 注意：
 *   - 必须原样保留旧实现的上述判定顺序：跳过空白的判断看的是"已被消费字符的下一个
 *     字符"，因此只有连续两个空白才被跳过；这是离线队列文件的既有读取行为，
 *     改动会让历史缓存文件解析结果发生变化；
 *   - 奇数个十六进制字符时，末尾残留的高 4 位被忽略，返回已解出的字节数；
 *   - out 容量不足返回 -1（不写越界）。
 * ------------------------------------------------------------------ */
int hex_to_bytes(const char *hex, uint8_t *out, size_t out_sz)
{
    size_t n = 0;
    int hi = -1;

    if (!hex || !out) return -1;
    while (*hex) {
        int v = hex_val(*hex++);
        if (v < 0) {
            if (*hex == '\0' && hi < 0) break;
            if (*hex == ' ' || *hex == '\t') continue;
            return -1;
        }
        if (hi < 0) hi = v;
        else {
            if (n >= out_sz) return -1;
            out[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    return (int)n;
}

/* ------------------------------------------------------------------
 * haversine_m —— 两点球面距离
 * 功能：按 Haversine 公式计算两个经纬度点之间的大圆距离。
 * 参数：lat1/lon1 —— double，起点纬度/经度（度，正北正东）；
 *       lat2/lon2 —— double，终点纬度/经度（度）。
 * 返回值：double —— 距离，单位米（地球半径取 6371000 米）。
 * 核心逻辑：经纬度差转弧度，套用
 *           a = sin²(Δφ/2) + cosφ1·cosφ2·sin²(Δλ/2)，距离 = 2R·asin(√a)。
 * 注意：球面近似，未做椭球修正，几百公里内误差可忽略，用于里程累计足够；
 *       不校验经纬度范围，调用方需保证输入合法。
 * ------------------------------------------------------------------ */
double haversine_m(double lat1, double lon1, double lat2, double lon2)
{
    const double R = 6371000.0;
    const double D2R = 3.14159265358979323846 / 180.0;
    double dlat = (lat2 - lat1) * D2R;
    double dlon = (lon2 - lon1) * D2R;
    double a = sin(dlat / 2) * sin(dlat / 2) +
               cos(lat1 * D2R) * cos(lat2 * D2R) * sin(dlon / 2) * sin(dlon / 2);

    return 2.0 * R * asin(sqrt(a));
}

/* ------------------------------------------------------------------
 * clamp_int —— 整数区间钳位
 * 功能：把整数限制在 [lo, hi] 区间内。
 * 参数：v —— int，输入值；lo —— int，下限；hi —— int，上限。
 * 返回值：int —— 钳位后的值。
 * 核心逻辑：小于下限返回下限，大于上限返回上限，否则原样返回。
 * 注意：不校验 lo <= hi；若调用方传反（lo > hi），先判 <lo 会返回 lo。
 * ------------------------------------------------------------------ */
int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ------------------------------------------------------------------
 * util_days_from_civil —— 公历年月日转"1970-01-01 起的天数"
 * 功能：把日期（格里高利历）换算成相对 1970-01-01 的天数，供时间换算使用。
 * 参数：y —— int，年；mo —— int，月（1..12）；d —— int，日（1..31）。
 * 返回值：int64_t —— 天数，1970-01-01 为 0，之前为负。
 * 核心逻辑：采用 Howard Hinnant 的 civil_from_days 逆变换：
 *   1) 3 月为年首的纪元年换算（2 月及以前归入上一年）；
 *   2) 以 400 年为一个纪元（146097 天），求纪元号 era 与纪元年内序号 yoe；
 *   3) 以 3 月为基准的月内偏移换算成"年内第几天"doy；
 *   4) doe = yoe*365 + 闰年补偿 - 世纪补偿 + doy；
 *   5) 天数 = era*146097 + doe - 719468（719468 是 1970-01-01 的纪元内偏移）。
 * 注意：负数年份的除法需向下取整，故用 (y >= 0 ? y : y - 399) / 400 修正；
 *       不校验字段合法性，调用方（time_from_utc_fields）已做范围检查。
 * ------------------------------------------------------------------ */
static int64_t util_days_from_civil(int y, int mo, int d)
{
    int64_t era;
    int64_t yoe;
    int64_t doy;
    int64_t doe;
    int yy = y;
    int mm = mo;

    yy -= (mm <= 2) ? 1 : 0;
    era = (yy >= 0 ? yy : yy - 399) / 400;
    yoe = (int64_t)yy - era * 400;
    doy = (153 * (int64_t)(mm + (mm > 2 ? -3 : 9)) + 2) / 5 + (int64_t)d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* ------------------------------------------------------------------
 * time_from_utc_fields —— 由 UTC 日期时间字段构造时间戳
 * 功能：把"年月日时分秒（按 UTC 解释）"换算成 time_t，不依赖本机时区。
 * 参数：y/mo/d/h/mi/se —— int，年/月/日/时/分/秒。
 * 返回值：time_t —— 对应时间戳；字段非法时返回 0。
 * 核心逻辑：
 *   1) 范围校验：年 1970~2100、月 1~12、日 1~31、时 0~23、分/秒 0~59；
 *   2) 用自写的 util_days_from_civil 得到 1970 起的天数；
 *   3) 秒数 = 天数*86400 + 时*3600 + 分*60 + 秒，再转为 time_t。
 * 注意：
 *   - 不使用 mktime/timegm，避免老工具链缺少 timegm 以及本地时区干扰；
 *   - 不校验"2 月 30 日"这类日历非法日，与旧实现（timegm 归一化）在合法日内一致；
 *   - 1970-01-01 00:00:00 的合法结果恰好是 0，与"非法"的返回值重合，调用方需注意；
 *   - 32 位 time_t 平台（2038 问题）下 2038 年之后的取值会溢出，年上限 2100 仅为入参约束。
 * ------------------------------------------------------------------ */
time_t time_from_utc_fields(int y, int mo, int d, int h, int mi, int se)
{
    int64_t days;

    if (y < 1970 || y > 2100) return (time_t)0;
    if (mo < 1 || mo > 12 || d < 1 || d > 31) return (time_t)0;
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 59) return (time_t)0;
    days = util_days_from_civil(y, mo, d);
    return (time_t)(days * 86400 + (int64_t)h * 3600 + (int64_t)mi * 60 + (int64_t)se);
}

/* ------------------------------------------------------------------
 * time_from_beijing_fields —— 由北京时间字段构造时间戳
 * 功能：把"年月日时分秒（按北京时间 UTC+8 解释）"换算成 UTC 时间戳。
 * 参数：y/mo/d/h/mi/se —— int，北京时间的年/月/日/时/分/秒。
 * 返回值：time_t —— 对应 UTC 时间戳；字段非法时返回 0。
 * 核心逻辑：先按 UTC 语义算出同字段的时间戳，再整体减 8*3600 秒得到真实 UTC；
 *           若字段全为 1970-01-01 00:00:00（合法且结果为 0）则照常转换。
 * 注意：
 *   - 北京时间 = UTC + 8 小时，故 UTC = 北京时间 - 8 小时；
 *   - 固定偏移，不处理夏令时（中国无夏令时）；
 *   - 1970-01-01 00:00:00 北京时间换算结果为 -28800，不会与"非法 0"混淆。
 * ------------------------------------------------------------------ */
time_t time_from_beijing_fields(int y, int mo, int d, int h, int mi, int se)
{
    time_t t = time_from_utc_fields(y, mo, d, h, mi, se);

    if (t == 0 && !(y == 1970 && mo == 1 && d == 1 && h == 0 && mi == 0 && se == 0))
        return (time_t)0;
    return (time_t)(t - (time_t)(8 * 3600));
}
