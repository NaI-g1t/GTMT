/* drv_net.c - TCP 客户端驱动（平台长连接）
 *
 * 职责：只做传输层封装，不含任何协议解析：
 *         - 非阻塞 connect + select 超时，避免链路不通时卡死采集线程；
 *         - 连接成功后设置 TCP_NODELAY，保证下发应答低延迟；
 *         - 循环发送直到发完，用 MSG_NOSIGNAL 避免对端关闭时进程被 SIGPIPE 杀掉；
 *         - poll 带超时接收，区分"超时（连接保留）"与"对端关闭/链路错误（自动断开）"；
 *         - 幂等关闭，任何失败路径都不会留下半连接。
 * 环境依赖：Linux/ARM 与 BSD socket、poll、select；日志用 util.h 的 log_line()。
 *           只依赖自身头文件、board_conf.h、util.h 与系统头，不引用业务头。
 */

#include "driver/drv_net.h"

#include "board_conf.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* 发送缓冲区满时的单次等待上限（毫秒）：对端读得慢时轮流等待，不忙等。 */
#define NET_SEND_WAIT_MS    1000

/* 当前连接套接字，-1 表示未连接。 */
static int s_sock = -1;

/* 连续连接失败时最多输出的日志条数：前 3 次打印失败原因，之后静默重试。 */
#define NET_CONN_FAIL_LOG_MAX  3

/* 本轮断网连续连接失败已输出的日志次数（连接成功后清零）。 */
static int s_conn_fail_logs;

/* 功能：输出连接失败日志，超过上限后静默。
 * 参数：fmt/... —— printf 风格格式串与可变参数。
 * 返回值：无。
 * 逻辑：s_conn_fail_logs 未达 NET_CONN_FAIL_LOG_MAX 时递增并打印一条，
 *       达到后直接返回，不再输出任何连接失败信息。 */
static void conn_fail_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    if (s_conn_fail_logs >= NET_CONN_FAIL_LOG_MAX) return;
    s_conn_fail_logs++;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_line("%s", buf);
}

/* 功能：初始化网络驱动：清理可能残留的连接状态。
 * 参数：无。
 * 返回值：int —— 固定返回 0（本模块无需要预分配的资源）。
 * 核心逻辑：先调用 drv_net_close() 幂等关闭旧连接，再返回成功。
 * 注意事项：重复初始化安全；不清空任何上层协议状态（本层不保存数据）。
 */
int drv_net_init(void)
{
    s_conn_fail_logs = 0;
    drv_net_close();
    return 0;
}

/* 功能：带超时地建立到平台的 TCP 连接。
 * 参数：const char *ip —— 目标 IPv4 地址点分字符串，不能为 NULL；
 *       int port —— 目标端口，合法范围 1~65535；
 *       int timeout_ms —— 连接超时毫秒数。
 * 返回值：int —— 0 成功；-1 参数非法或连接失败（失败后不保留半连接）。
 * 核心逻辑：先关闭旧连接；socket(AF_INET, SOCK_STREAM) 后 inet_pton 解析地址，
 *           把套接字设为非阻塞再 connect()：返回 0 表示立即成功，
 *           返回 -1 且 errno==EINPROGRESS 表示正在建立；随后用 select 同时
 *           监听可写与异常集合，超时或异常即失败；select 成功后用
 *           getsockopt(SO_ERROR) 取真实错误码，非 0 视为失败；
 *           最后设置 TCP_NODELAY 并保存套接字。
 * 注意事项：任何失败路径都会 close() 刚创建的套接字，保证不泄漏 fd、
 *           不留下半连接；套接字保持非阻塞，后续收发依赖这一点实现超时语义；
 *           连续连接失败只在 NET_CONN_FAIL_LOG_MAX(3) 次内输出失败日志，
 *           之后静默重试，连接成功后计数清零。
 */
int drv_net_connect(const char *ip, int port, int timeout_ms)
{
    int s;
    int flags;
    int rc;
    int err;
    struct sockaddr_in addr;
    fd_set wfds;
    fd_set efds;
    struct timeval tv;
    socklen_t elen;

    if (!ip || port <= 0 || port > 65535) {
        conn_fail_log("[NET] 连接参数非法: ip=%s port=%d", ip ? ip : "(null)", port);
        return -1;
    }
    drv_net_close();

    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        conn_fail_log("[NET] 创建套接字失败: %s", strerror(errno));
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        conn_fail_log("[NET] 地址非法: %s", ip);
        close(s);
        return -1;
    }
    flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
    rc = connect(s, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        conn_fail_log("[NET] 连接 %s:%d 失败: %s", ip, port, strerror(errno));
        close(s);
        return -1;
    }
    FD_ZERO(&wfds);
    FD_ZERO(&efds);
    FD_SET(s, &wfds);
    FD_SET(s, &efds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(s + 1, NULL, &wfds, &efds, &tv);
    if (rc <= 0 || FD_ISSET(s, &efds)) {
        conn_fail_log("[NET] 连接 %s:%d 超时或异常", ip, port);
        close(s);
        return -1;
    }
    err = 0;
    elen = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
        conn_fail_log("[NET] 连接 %s:%d 失败(SO_ERROR=%d)", ip, port, err);
        close(s);
        return -1;
    }
    {
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    s_sock = s;
    s_conn_fail_logs = 0;
    return 0;
}

/* 功能：查询当前是否已建立连接。
 * 参数：无。
 * 返回值：int —— 1 已连接；0 未连接。
 * 核心逻辑：仅判断套接字句柄是否有效（本层不做链路保活探测，
 *           链路错误由收发函数的返回值上报）。
 * 注意事项：返回 1 不代表对端一定在线，只有收发失败才能发现断链。
 */
int drv_net_is_connected(void)
{
    return (s_sock >= 0) ? 1 : 0;
}

/* 功能：发送指定长度的数据，内部循环直到发完或出错。
 * 参数：const void *data —— 待发送数据首地址，len>0 时不能为 NULL；
 *       size_t len —— 待发送字节数。
 * 返回值：int —— 0 成功（全部字节已交给内核）；-1 未连接或发送失败
 *         （失败时驱动已自动关闭连接）。
 * 核心逻辑：循环 send(MSG_NOSIGNAL)：n>0 累加已发字节；EAGAIN/EWOULDBLOCK
 *           说明内核缓冲满，用 poll(POLLOUT) 最多等 NET_SEND_WAIT_MS 毫秒后
 *           继续；EINTR 直接重试；其它错误（EPIPE、ECONNRESET 等）关闭连接
 *           并返回 -1。
 * 注意事项：MSG_NOSIGNAL 防止对端异常断开时 SIGPIPE 直接终止进程；
 *           发送失败意味着链路已不可用，故立刻断开，由上层重连。
 */
int drv_net_send(const void *data, size_t len)
{
    const char *p = (const char *)data;
    size_t sent = 0;

    if (s_sock < 0) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    while (sent < len) {
        ssize_t n = send(s_sock, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd;

            pfd.fd = s_sock;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, NET_SEND_WAIT_MS) <= 0) {
                log_line("[NET] 发送等待可写超时，关闭连接");
                drv_net_close();
                return -1;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        log_line("[NET] 发送失败: %s，关闭连接", strerror(errno));
        drv_net_close();
        return -1;
    }
    return 0;
}

/* 功能：带超时接收数据。
 * 参数：void *buf —— 接收缓冲，调用方保证非 NULL；
 *       size_t len —— 缓冲长度（本层只做一次 recv，不保证读满）；
 *       int timeout_ms —— 等待可读的超时毫秒数。
 * 返回值：int —— >0 实际接收字节数；0 对端关闭或链路错误（驱动已关闭连接）；
 *         -1 超时无数据（连接保持）。
 * 核心逻辑：先 poll(POLLIN, timeout_ms)：返回 0 表示超时，保持连接并返回 -1；
 *           返回 <0 时若是 EINTR 也按超时处理（连接保留），其它错误关闭连接
 *           返回 0；可读后 recv()：n>0 返回字节数；n==0 表示对端关闭，关闭
 *           连接返回 0；n<0 时 EAGAIN/EWOULDBLOCK 视为本轮无数据返回 -1，
 *           其余错误关闭连接返回 0。
 * 注意事项：套接字是非阻塞的，所以 poll 报可读后 recv 仍可能返回 EAGAIN；
 *           一次调用最多读 len 字节，上层若需整帧需自行循环拼接。
 */
int drv_net_recv(void *buf, size_t len, int timeout_ms)
{
    struct pollfd pfd;
    int rc;
    ssize_t n;

    if (s_sock < 0) {
        return -1;
    }
    pfd.fd = s_sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    rc = poll(&pfd, 1, timeout_ms);
    if (rc == 0) {
        return -1;
    }
    if (rc < 0) {
        if (errno == EINTR) {
            return -1;
        }
        log_line("[NET] poll 失败: %s，关闭连接", strerror(errno));
        drv_net_close();
        return 0;
    }
    n = recv(s_sock, buf, len, 0);
    if (n > 0) {
        return (int)n;
    }
    if (n == 0) {
        log_line("[NET] 对端关闭连接");
        drv_net_close();
        return 0;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return -1;
    }
    log_line("[NET] 接收失败: %s，关闭连接", strerror(errno));
    drv_net_close();
    return 0;
}

/* 功能：关闭当前连接（幂等）。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：套接字有效则 close() 并复位为 -1；无论调用多少次结果一致。
 * 注意事项：不发送 FIN 显式挥手以外的额外动作，也不阻塞等待对端；
 *           close 后 drv_net_send/recv 一律返回"未连接"类错误。
 */
void drv_net_close(void)
{
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
}

/* 功能：释放网络驱动资源。
 * 参数：无。
 * 返回值：无。
 * 核心逻辑：调用 drv_net_close() 关闭连接；本层没有其它需要释放的资源。
 * 注意事项：幂等，未连接时调用安全。
 */
void drv_net_deinit(void)
{
    drv_net_close();
}
