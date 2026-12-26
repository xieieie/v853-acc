#include "bt_serial.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <termios.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include "../tire/tire_manager.h"
#include "zlink_client.h"

static int g_fd = -1;                     
static pthread_t g_thread;                 
static volatile int g_running = 0;         
static bt_data_callback g_callback = NULL; 
static void *g_user_arg = NULL;           
static pthread_mutex_t g_write_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static char *bt_name = NULL;
/* 模块当前上报的设备名（MM<name>），用于避免重复下发同名设置 */
static char bt_local_name[32] = {0};
/* 本机期望的蓝牙名，收到模块上报后由 reader_thread 比较并按需设置 */
static char bt_want_name[32] = {0};
static int hfp_connected = 0;
static char connected_addr[64] = {0};
static char connected_device_name[64] = {0};
static int call_status = 0;

typedef struct {
    int speed;
    speed_t code;
} baudrate_map_t;

static const baudrate_map_t baudrate_table[] = {
    {9600,   B9600},
    {19200,  B19200},
    {38400,  B38400},
    {57600,  B57600},
    {115200, B115200},
    {230400, B230400},
    {460800, B460800},
    {500000, B500000},
    {576000, B576000},
    {921600, B921600},
    {1000000,B1000000},
    {0,      0}
};

static speed_t int_to_baudrate(int baudrate) {
    for (const baudrate_map_t *p = baudrate_table; p->speed != 0; p++) {
        if (p->speed == baudrate)
            return p->code;
    }
    return B0;
}

static int configure_serial(int fd, int baudrate) {
    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) {
        perror("tcgetattr");
        return -1;
    }

    speed_t speed = int_to_baudrate(baudrate);
    if (speed == B0) {
        BT_LOG("Unsupported baudrate: %d\n", baudrate);
        return -1;
    }

    cfsetospeed(&tty, speed);
    cfsetispeed(&tty, speed);

    tty.c_cflag &= ~PARENB;    
    tty.c_cflag &= ~CSTOPB;    
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;       
    tty.c_cflag &= ~CRTSCTS;      
    tty.c_cflag |= CREAD | CLOCAL;

    tty.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
    tty.c_iflag &= ~(IXON | IXOFF | IXANY);        
    tty.c_iflag &= ~(INLCR | ICRNL | IGNCR);       
    tty.c_oflag &= ~OPOST;                         

    tty.c_cc[VTIME] = 0;
    tty.c_cc[VMIN] = 1;

    /* 2026-10-29：删掉 tcflush(TCIOFLUSH)。gocsdk/libGbtsTask 同时打开 /dev/goc_serial 收发，
     * TCIOFLUSH 会把对方未读走的 AT 应答、未发完的命令一起清掉（init 失败重试 5 次 = 清 5 次）。
     * 代价：open 时可能读到少量历史残留行，on_bt_data 只认已知前缀，影响可接受。 */
    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        perror("tcsetattr");
        return -1;
    }
    return 0;
}

static int set_serial_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        perror("fcntl F_GETFL");
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        perror("fcntl F_SETFL O_NONBLOCK");
        return -1;
    }
    return 0;
}

static ssize_t serial_write_retry(int fd, const char *data, size_t len) {
    size_t off = 0;
    int stall = 0;
    const int max_stall = 200;

    while (off < len && stall < max_stall) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                stall++;
                usleep(500);
                continue;
            }
            return -1;
        }
        if (w == 0) {
            stall++;
            usleep(500);
            continue;
        }
        off += (size_t)w;
        stall = 0;
    }
    return (off == len) ? (ssize_t)len : -1;
}

static long long bt_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* 在未以 NUL 结尾的原始缓冲里找子串（用于裸数据取证） */
static int buf_contains(const char *buf, int n, const char *needle)
{
    int nl = (int)strlen(needle);
    for (int i = 0; i + nl <= n; i++) {
        if (memcmp(buf + i, needle, nl) == 0)
            return 1;
    }
    return 0;
}

/* 2026-12-16：HFP 自动回连状态机，实现见 on_bt_data 之后的 bt_rc_* 函数。
 * reader_thread 每 500ms 调一次 bt_rc_tick()。 */
static void bt_rc_tick(void);
static void bt_rc_stop(const char *why);
static void bt_rc_hold_by_link(void);

static void *reader_thread(void *arg) {
    char buf[256];
    char line[512];   
    int pos = 0;
    int drop = 0;                 /* 1 = 当前超长行已丢弃，等换行复位 */
    long long last_ls1_ms = bt_now_ms();
    long long last_tick_ms = bt_now_ms();
    static int lp_raw_cnt = 0;

    (void)arg;
    while (1) {
        int running = 0;
        int fd = -1;
        bt_data_callback cb = NULL;
        void *user_arg = NULL;

        pthread_mutex_lock(&g_state_mutex);
        running = g_running;
        fd = g_fd;
        cb = g_callback;
        user_arg = g_user_arg;
        pthread_mutex_unlock(&g_state_mutex);

        if (!running || fd < 0) {
            break;
        }

        /* 2026-12-16 修复隐患：BLE 扫描只在 init 发一次 AT#LS1，模块复位/被切走后不会
         * 自己恢复，LP 广播就此消失。周期重发原先放在 read() 之后，而下面 EAGAIN/n==0
         * 都是 continue → 跳过它：恰恰在"扫描已停、没有 LP 数据进来"的时候，
         * 这段代码永远执行不到，扫描再也不会被拉起（死锁）。
         * 放到 read 之前，保证无数据时也能按时重发。 */
        long long nowms = bt_now_ms();
        if (nowms - last_ls1_ms >= 30000) {
            last_ls1_ms = nowms;
            if (bt_serial_send("LS1") < 0)
                BT_LOG("ble scan re-arm AT#LS1 failed\n");
        }
        /* 2026-12-16：回连状态机节拍 */
        if (nowms - last_tick_ms >= 500) {
            last_tick_ms = nowms;
            bt_rc_tick();
        }

        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(5000);
                continue;
            }
            perror("read");
            continue;
        }
        if (n == 0)
            continue;

        /* 2026-11-09 取证：确认 LP（BLE 扫描广播）是否真的到达本进程的读缓冲。
         * 前 5 次逐条打印，之后每 50 次一条，避免胎压广播刷屏。 */
        if (buf_contains(buf, (int)n, "LP")) {
            lp_raw_cnt++;
            // if (lp_raw_cnt <= 5 || (lp_raw_cnt % 50) == 0)
                // BT_LOG("raw rx cnt=%d: %.*s\n", lp_raw_cnt, (int)n, buf);
        }

        for (ssize_t i = 0; i < n; i++) {
            char ch = buf[i];
            if (ch == '\n') {
                if (drop) {
                    BT_LOG("bt_serial: line too long (>%d), dropped\n",
                           (int)sizeof(line) - 1);
                    drop = 0;
                } else if (pos > 0) {
                    line[pos] = '\0';
                    if (pos > 0 && line[pos-1] == '\r')
                        line[pos-1] = '\0';
                    if (cb) {
                        cb(line, user_arg);
                    }
                }
                pos = 0;
            } else if (drop) {
                /* 超长行的剩余字节直接丢弃，避免拼出半截行走错分支 */
            } else if (pos < (int)sizeof(line) - 1) {
                line[pos++] = ch;
            } else {
                drop = 1;
                pos = 0;
            }
        }

        /* 2026-12-16：30s AT#LS1 重发已移到 read() 之前，避免无数据时被 continue 跳过。 */
    }
    BT_LOG("###bt reader_thread is exit\n");
    return NULL;
}

int bt_serial_init(const char *dev, int baudrate, bt_data_callback cb, void *user_arg) {
    if (!dev || !cb) return -1;

    pthread_mutex_lock(&g_state_mutex);
    if (g_running || g_fd >= 0) {
        pthread_mutex_unlock(&g_state_mutex);
        BT_LOG("bt_serial already initialized\n");
        return -1;
    }
    pthread_mutex_unlock(&g_state_mutex);

    int fd = open(dev, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        /* 2026-10-28：5.txt 里所有 AT 命令返回 -1、无 JH 地址，先确认是不是 gocsdk 抢串口导致 open 失败 */
        BT_LOG("bt_serial: open(%s) failed, errno=%d\n", dev, errno);
        perror("open");
        return -1;
    }

    if (configure_serial(fd, baudrate) < 0) {
        BT_LOG("bt_serial: configure_serial(%d) failed, errno=%d\n", baudrate, errno);
        close(fd);
        return -1;
    }
    if (set_serial_nonblocking(fd) < 0) {
        BT_LOG("bt_serial: set_serial_nonblocking failed, errno=%d\n", errno);
        close(fd);
        return -1;
    }

    pthread_mutex_lock(&g_state_mutex);
    g_fd = fd;
    g_callback = cb;
    g_user_arg = user_arg;
    g_running = 1;
    pthread_mutex_unlock(&g_state_mutex);

    if (pthread_create(&g_thread, NULL, reader_thread, NULL) != 0) {
        perror("pthread_create");
        close(fd);
        pthread_mutex_lock(&g_state_mutex);
        g_fd = -1;
        g_running = 0;
        g_callback = NULL;
        g_user_arg = NULL;
        pthread_mutex_unlock(&g_state_mutex);
        return -1;
    }
    unsigned char mac[6] = {0};
    char want[32];
    if (get_mac("wlan0", mac) == 0) {
        BT_LOG("MAC: %02x:%02x:%02x:%02x:%02x:%02x\n",
            mac[0], mac[1], mac[2],
            mac[3], mac[4], mac[5]);
    } else {
        BT_LOG("get mac failed\n");
    }
    snprintf(want, sizeof(want), "MOTO_%02x%02x%02x", mac[3], mac[4], mac[5]);

    /* 只记录期望名字并发查询，不阻塞：
     * 模块回 MM<name> 后，在 reader_thread 里比较，同名则跳过、不同名才下发设置。 */
    pthread_mutex_lock(&g_state_mutex);
    memset(bt_want_name, 0, sizeof(bt_want_name));
    strncpy(bt_want_name, want, sizeof(bt_want_name) - 1);
    free(bt_name);
    bt_name = strdup(want);
    pthread_mutex_unlock(&g_state_mutex);

    bt_serial_send("MM");
    bt_serial_send("LS1");
    /* 2026-12-16：开启模块上电自动重连（AT#MG → auto_reconnect=1，顾凯 AT 文档 #MG）；
     * 运行中掉链的回连由 on_bt_data() 的 IA 分支与 bt_rc_tick() 状态机处理。 */
    bt_serial_send("MG");
    BT_LOG("ble start\n\n\n");

    return 0;
}

/* 2026-10-28：串口写失败时（5.txt 里 CD/CA00/CA11 全返回 -1）打印 errno；每 20 次一条，避免刷屏 */
static void bt_serial_log_send_fail(const char *what, const char *cmd, int err)
{
    static int fail_count = 0;
    fail_count++;
    if (fail_count % 20 != 1)
        return;
    BT_LOG("bt_serial_send failed (%s) cmd=%s errno=%d count=%d\n", what, cmd, err, fail_count);
}

int bt_serial_send(const char *cmd) {
    if (!cmd) return -1;

    char buf[512];
    int len = snprintf(buf, sizeof(buf), "AT#%s\r\n", cmd);
    if (len >= (int)sizeof(buf)) {
        BT_LOG("Command too long\n");
        return -1;
    }

    /* 2026-12-16：互联主动断开蓝牙（CD/DA）后要压住回连；清配对（CV）后没有可连设备，停窗口 */
    if (strcmp(cmd, "CD") == 0 || strcmp(cmd, "DA") == 0)
        bt_rc_hold_by_link();
    else if (strcmp(cmd, "CV") == 0)
        bt_rc_stop("pair info cleared");

    int ret = bt_serial_send_raw(buf, len);
    if (ret < 0)
        bt_serial_log_send_fail("write", cmd, errno);
    return (int)ret;
}

int bt_serial_send_raw(const char *data, int len) {
    int fd = -1;
    if (!data || len <= 0) return -1;
    pthread_mutex_lock(&g_write_mutex);
    pthread_mutex_lock(&g_state_mutex);
    fd = g_fd;
    pthread_mutex_unlock(&g_state_mutex);
    if (fd < 0) {
        pthread_mutex_unlock(&g_write_mutex);
        errno = ENODEV;
        return -1;
    }
    ssize_t ret = serial_write_retry(fd, data, (size_t)len);
    pthread_mutex_unlock(&g_write_mutex);
    return (int)ret;
}

void bt_serial_cleanup(void) {
    int was_running = 0;
    int fd = -1;
    pthread_t thread = 0;

    pthread_mutex_lock(&g_state_mutex);
    was_running = g_running;
    fd = g_fd;
    thread = g_thread;
    g_running = 0;
    g_fd = -1;
    g_callback = NULL;
    g_user_arg = NULL;
    pthread_mutex_unlock(&g_state_mutex);

    if (was_running) {
        pthread_join(thread, NULL);
    }
    /* 热启动后系统会复用 fd，等读写双方退出再关闭。保留上一次手机地址供回连。 */
    pthread_mutex_lock(&g_write_mutex);
    if (fd >= 0) close(fd);
    pthread_mutex_unlock(&g_write_mutex);
    pthread_mutex_lock(&g_state_mutex);
    hfp_connected = 0;
    call_status = 0;
    connected_device_name[0] = '\0';
    pthread_mutex_unlock(&g_state_mutex);
}

/* ===== 2026-12-16：HFP 自动回连（AT#CC）状态机 =====
 *  1) 互联（CarPlay/HiCar/AA）主动发 CD/DA 断蓝牙 → 会话期间及压制期内不回连；
 *  2) 互联断开后蓝牙未连接 → 立即开始回连；
 *  3) 手机远离导致断链 → 周期重试，回到附近能连回；
 *  4) 手机端“忽略此设备”无法从协议识别，只能靠不再无节制加压（见 BT_RC_INTERVAL_MS）。
 * 事件（IB/IA/CD/DA/CV）只改状态，节拍由 reader_thread 每 500ms 调 bt_rc_tick() 驱动。 */
#define BT_RC_INTERVAL_MS      20000LL   /* 两次 AT#CC 的间隔：模块内部 hfp_established_delay 约 6s，
                                          * 加寻呼 5~10s；间隔太短会反复取消上一次建链（10s 时实测永远连不上） */
#define BT_RC_RESULT_WAIT_MS    25000LL   /* 一次 CC 之后等结果的时间 */
#define BT_RC_LINK_HOLD_MS   (90 * 1000LL) /* CD/DA 之后至少压住这么久，等互联会话起来 */

static int g_rc_enabled = 0;              /* 回连窗口是否开启 */
static int g_rc_tries = 0;                /* 本次窗口已发 CC 次数（仅用于日志） */
static int g_rc_link_was_busy = 0;        /* 上一拍互联是否活跃（检测“互联刚断开”） */
static long long g_rc_next_ms = 0;        /* 下次允许发 CC 的时刻 */
static long long g_rc_wait_ms = 0;        /* 上次 CC 的观察截止时刻，0=没有待判定 */
static long long g_rc_hold_until_ms = 0;  /* 主动断开（CD/DA）后的压制截止时刻 */

/* 互联是否正在占用蓝牙通道：linktype 在 z-link SESSION_STARTED 置位、会话结束/失败清 0 */
static int bt_rc_link_busy(void)
{
    return (zlink_get_linktype() != 0);
}

static void bt_rc_stop(const char *why)
{
    if (g_rc_enabled || g_rc_wait_ms)
        BT_LOG("reconnect stop: %s (tries=%d)\n", why, g_rc_tries);
    g_rc_enabled = 0;
    g_rc_tries = 0;
    g_rc_next_ms = 0;
    g_rc_wait_ms = 0;
}

static void bt_rc_start(const char *why)
{
    long long now = bt_now_ms();
    if (!g_rc_enabled)
        BT_LOG("reconnect start: %s\n", why);
    g_rc_enabled = 1;
    g_rc_tries = 0;
    g_rc_wait_ms = 0;
    g_rc_next_ms = now + 500;
}

/* 互联要独占蓝牙通道（CD/DA 已下发）：压住回连 */
static void bt_rc_hold_by_link(void)
{
    g_rc_hold_until_ms = bt_now_ms() + BT_RC_LINK_HOLD_MS;
    bt_rc_stop("link takes bt");
}

/* 取手机蓝牙地址（12 位十六进制）用于 AT#CC<addr>。
 * 裸 AT#CC 会被模块当成 AT#CC[bt_addr] 解析并打出 str_to_addr:str: invalid，
 * 再退回 lastaddr 兜底；显式带地址少一层兜底，也避免 lastaddr 过期。
 * 地址来源是 JH/AD 上报，可能是 5CADCF6C03D2 或 5C:AD:CF:6C:03:D2，这里统一抽十六进制。 */
static int bt_rc_get_addr(char *out, int out_len)
{
    char raw[64];
    int n = 0;

    if (!out || out_len < 13)
        return -1;

    pthread_mutex_lock(&g_state_mutex);
    snprintf(raw, sizeof(raw), "%s", connected_addr);
    pthread_mutex_unlock(&g_state_mutex);

    for (int i = 0; raw[i] != '\0' && n < 12; i++) {
        char c = raw[i];
        if (c >= '0' && c <= '9')
            out[n++] = c;
        else if (c >= 'A' && c <= 'F')
            out[n++] = c;
        else if (c >= 'a' && c <= 'f')
            out[n++] = (char)(c - 'a' + 'A');
    }
    if (n != 12)
        return -1;

    out[12] = '\0';
    return 0;
}

static void bt_rc_tick(void)
{
    long long now = bt_now_ms();
    int connected;
    int busy;

    pthread_mutex_lock(&g_state_mutex);
    connected = hfp_connected;
    pthread_mutex_unlock(&g_state_mutex);

    busy = bt_rc_link_busy();

    if (busy) {
        /* 需求1：互联会话进行中一律不回连；压制期随时钟续期，
         * 覆盖“发了 CD、SESSION_STARTED 还没来”的空档 */
        g_rc_hold_until_ms = now + BT_RC_LINK_HOLD_MS;
        g_rc_link_was_busy = 1;
        bt_rc_stop("link busy");
        return;
    }

    /* 需求2：互联刚结束且蓝牙未连接 → 立即开始回连 */
    if (g_rc_link_was_busy) {
        g_rc_link_was_busy = 0;
        g_rc_hold_until_ms = 0;
        if (!connected)
            bt_rc_start("link ended");
    }

    if (connected) {
        bt_rc_stop("hfp connected");
        return;
    }

    if (!g_rc_enabled) {
        /* 发了 CD/DA 但互联最终没起来：压制期过后恢复普通回连 */
        if (g_rc_hold_until_ms != 0 && now >= g_rc_hold_until_ms) {
            g_rc_hold_until_ms = 0;
            bt_rc_start("link hold expired");
        }
        return;
    }

    /* 上一次 CC 的结果判定：等待期满仍未连上只记日志，继续按间隔重试 */
    if (g_rc_wait_ms != 0 && now >= g_rc_wait_ms) {
        g_rc_wait_ms = 0;
        BT_LOG("reconnect try timeout, keep retrying\n");
    }

    if (now < g_rc_next_ms || now < g_rc_hold_until_ms)
        return;

    char cmd[32];
    char addr[16];
    if (bt_rc_get_addr(addr, sizeof(addr)) == 0)
        snprintf(cmd, sizeof(cmd), "CC%s", addr);
    else
        snprintf(cmd, sizeof(cmd), "CC");

    BT_LOG("reconnect send AT#%s (try=%d)\n", cmd, g_rc_tries + 1);
    g_rc_tries++;
    g_rc_next_ms = now + BT_RC_INTERVAL_MS;
    g_rc_wait_ms = now + BT_RC_RESULT_WAIT_MS;
    (void)bt_serial_send(cmd);
}

void on_bt_data(const char *line, void *arg) {

    // if(strncmp(line, "LP", 2) == 0){
    //     return;
    // }
    // BT_LOG("#####%s\n", line);


    if (strncmp(line, "IB", 2) == 0) {

        BT_LOG("\n\n\n\n\n\n\nHFP connected = 1\n\n\n\n\n\n\n");
        // strncpy(connected_addr, line+2, 12);
        // connected_addr[12] = '\0';
        pthread_mutex_lock(&g_state_mutex);
        hfp_connected = 1;
        pthread_mutex_unlock(&g_state_mutex);
        
        // BT_LOG("HFP connected to %s\n", connected_addr);
        /* 2026-12-07：HFP 每次重连后重新查询本机名称。
         * z-link 在 CarPlay 会话结束时会下发 MESSAGE_ZBT_DISCONNECT_CMD(is_bt_enable=0)
         * 把蓝牙关掉，模块重新起来后名称会回到默认；而名称原本只在 bt_serial_init()
         * 里设过一次 → 手机上看到蓝牙名称变了。这里复用"MM 查询→比对→需要时 AT#MM<名字>"
         * 的既有流程（见本函数 MM 分支），自动把名称纠正回 MOTO_xxx。 */
        bt_serial_send("MM");
        /* 2026-12-16：连上了，关回连窗口 */
        bt_rc_stop("hfp connected");
    }
    else if (strncmp(line, "IA", 2) == 0) {

        pthread_mutex_lock(&g_state_mutex);
        hfp_connected = 0;
        connected_device_name[0] = '\0';
        pthread_mutex_unlock(&g_state_mutex);
        // connected_addr[0] = '\0';
        BT_LOG("HFP disconnected\n");
        /* 2026-11-09：断开/重连后立刻重开 BLE 扫描，不等 30s 周期 */
        (void)bt_serial_send("LS1");

        /* 2026-12-16：区分“互联主动断的”与“链路上真掉了”：
         * CD/DA 已下发或互联会话进行中 → 不回连（需求1，等会话结束后由 tick 起窗口）；
         * 其余（会话结束、手机远离、手机侧主动断开）→ 开窗周期回连（需求3）。 */
        if (bt_rc_link_busy() || bt_now_ms() < g_rc_hold_until_ms)
            bt_rc_stop("ia while link holds bt");
        else
            bt_rc_start("hfp disconnected");
    }
    else if (strncmp(line, "JH", 2) == 0 || strncmp(line, "AD", 2) == 0) {
        /* 2026-10-28 取证：CarPlay 断开后要主动 AT#CC<手机地址> 回连，先确认 JH/AD 的上报
         * 格式与时机（顾凯 AT 文档：JH = 当前已连接蓝牙设备地址，部分版本用 AD）。 */
        pthread_mutex_lock(&g_state_mutex);
        strncpy(connected_addr, line + 2, sizeof(connected_addr) - 1);
        connected_addr[sizeof(connected_addr) - 1] = '\0';
        BT_LOG("BT phone addr report: %s\n", connected_addr);
        pthread_mutex_unlock(&g_state_mutex);
    }
    else if (strncmp(line, "SA", 2) == 0 ) {

        size_t max_len = sizeof(connected_device_name) - 1;
        size_t src_len = strlen(line + 2);
        size_t copy_len = (src_len < max_len) ? src_len : max_len;

        pthread_mutex_lock(&g_state_mutex);
        memset(connected_device_name, 0, sizeof(connected_device_name));
        memcpy(connected_device_name, line + 2, copy_len);
        connected_device_name[copy_len] = '\0';
        pthread_mutex_unlock(&g_state_mutex);
        BT_LOG("\n\n\nCurrent connected device: %s\n\n\n\n", connected_device_name);
    }
    // else if (strncmp(line, "LP", 2) == 0 && strncmp(line, "00EEBC", 6) == 0) {
    else if (strncmp(line, "LP", 2) == 0) {
 
        tire_on_ble_line(line);
    }
    else if (strncmp(line, "MC", 2) == 0) {

        bt_serial_send("CN");
    }
    else if (strncmp(line, "MG", 2) == 0) {
        int sta = 0;
        if (sscanf(line, "MG%d", &sta) == 1){
            BT_LOG("bt status:%d\n", sta);
        }else{
            BT_LOG("bt status cmd:MG parse err\n");
        }
        pthread_mutex_lock(&g_state_mutex);
        call_status = sta;
        pthread_mutex_unlock(&g_state_mutex);
    }else if(strncmp(line, "MY", 2) == 0){
        BT_LOG("--------A2DP disconnect-----\n");
    }else if(strncmp(line, "MU", 2) == 0){
        int sta = 0;
        if (sscanf(line, "MU%d", &sta) == 1){
            BT_LOG("A2DP status:%d\n", sta);
        }else{
            BT_LOG("A2DP status cmd:MU parse err\n");
        }
    }else if(strncmp(line, "MW", 2) == 0){
 
        BT_LOG("bt version :%s\n", line);

    }else if(strncmp(line, "MM", 2) == 0 && line[2] != '\0'){
        /* 模块设备名上报：MM<name>（查询应答或名称变更指示）。
         * 在这里比较并按需改名，避免在初始化流程里阻塞等待。 */
        char newname[32];
        char want[32];
        int need_set = 0;

        snprintf(newname, sizeof(newname), "%s", line + 2);

        pthread_mutex_lock(&g_state_mutex);
        memset(bt_local_name, 0, sizeof(bt_local_name));
        strncpy(bt_local_name, newname, sizeof(bt_local_name) - 1);
        if (bt_want_name[0] != '\0' && strcmp(newname, bt_want_name) != 0) {
            snprintf(want, sizeof(want), "%s", bt_want_name);
            need_set = 1;
        }
        pthread_mutex_unlock(&g_state_mutex);

        BT_LOG("bt local name: %s\n", newname);

        if (need_set) {
            char cmd[40];
            snprintf(cmd, sizeof(cmd), "MM%s", want);
            bt_serial_send(cmd);
            BT_LOG("bt name set: %s\n", want);
        }
    }

}

int get_BT_connect_state(void) {
    int connected = 0;
    pthread_mutex_lock(&g_state_mutex);
    connected = hfp_connected;
    pthread_mutex_unlock(&g_state_mutex);
    return connected;
}

int get_BT_call_state(void) {
    int isCalling = 0;
    pthread_mutex_lock(&g_state_mutex);
    isCalling = call_status;
    pthread_mutex_unlock(&g_state_mutex);
    return isCalling;
}

int get_BT_connected_name(char *buf, int buf_len) {
    if (!buf || buf_len == 0) return -1;

    pthread_mutex_lock(&g_state_mutex);
    strncpy(buf, connected_device_name, buf_len - 1);
    buf[buf_len - 1] = '\0';
    pthread_mutex_unlock(&g_state_mutex);
    return 0;
}

/* 2026-10-28：CarPlay 断开后主动 AT#CC<地址> 回连手机用。
 * 地址来源是 goc 的 JH/AD 上报（手机连上 HFP 时上报），头盔连的是手机、不占车机，
 * 所以这里只会是手机地址。返回 -1 表示还没收到过地址。 */
int bt_serial_get_phone_addr(char *buf, int buf_len) {
    if (!buf || buf_len <= 0) return -1;

    pthread_mutex_lock(&g_state_mutex);
    if (connected_addr[0] == '\0') {
        pthread_mutex_unlock(&g_state_mutex);
        return -1;
    }
    strncpy(buf, connected_addr, buf_len - 1);
    buf[buf_len - 1] = '\0';
    pthread_mutex_unlock(&g_state_mutex);
    return 0;
}

void clear_BT_pair_info(void){
    bt_serial_send("CV");
}

void BT_phone_answer(void){
    BT_LOG("%s:%d\n", __func__, __LINE__);
    bt_serial_send("CE");
}

void BT_phone_hangup(void){
    BT_LOG("%s:%d\n", __func__, __LINE__);
    bt_serial_send("CG");
}

void get_bt_dev_name(char *str, int n){
    pthread_mutex_lock(&g_state_mutex);
    snprintf(str, n, "%s", bt_name);
    pthread_mutex_unlock(&g_state_mutex);
}
