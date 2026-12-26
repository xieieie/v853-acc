#include "PcmStandby.h"
#include "../gpadc_gpio/keyLed.h"
#include "../ui_async.h"
#include "common.h"
#include "gui_guider.h"
#include "lvgl_main.h"
#include "zlink_client.h"
#include "wlanPrepare.h"
#include "lightPerception.h"
#include "GPS.h"
#include "tf_card.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void cleanup_playbackInterface(void);
extern void creatAutoModeTimerCbk(lv_timer_t *timer);

#define ACC_GRACE_MS 8000
#define ACC_RETRY_MS 3000
#define ACC_DEV "/dev/acc"

static pthread_t monitor_thread, worker_thread;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static atomic_bool running, resumed;
static atomic_int off_round, active_round, active_ticket, ui_done, mpp_done, record_done;
/* 仅休眠工作线程读写。超时后仍保留请求，直到 MPP 线程报告结果。 */
static int record_pending;
static long long deadline_ms;

static long long clock_ms(clockid_t clock_id)
{
    struct timespec ts;
    clock_gettime(clock_id, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static long long now_ms(void) { return clock_ms(CLOCK_MONOTONIC); }

bool accBacklightOff(void) { return atomic_load(&off_round) != 0; }
bool accPreparing(void)
{
    return accStopRequested(atomic_load(&active_ticket));
}
bool getPcmStandbyStatus(void) { return atomic_load(&resumed); }
void setPcmStandbyStatus(bool sta) { atomic_store(&resumed, sta); }

bool accStopRequested(int ticket)
{
    int round = atomic_load(&off_round);
    return ticket > 0 && round && atomic_load(&active_ticket) == ticket &&
           atomic_load(&active_round) == round;
}

void accStopComplete(int ticket, bool ok)
{
    atomic_store(&mpp_done, ok ? ticket : -ticket);
}

void accRecordComplete(int round, bool ok)
{
    atomic_store(&record_done, ok ? round : -round);
}

void accRestartZLink(int round, bool resuming)
{
    const char *phase = resuming ? "resume" : "suspend";
    long long start = now_ms();
    printf("[acc] %s ZLink begin round=%d t=%lld\n", phase, round, start);
    int ret = zlink_client_restart_session();
    long long end = now_ms();
    printf("[acc] %s ZLink ret=%d round=%d t=%lld elapsed_ms=%lld\n",
           phase, ret, round, end, end - start);
}

static void restore_brightness(void *arg)
{
    (void)arg;
    if (accBacklightOff()) return;
    if (g_sys_Data.themeMode == THEME_AUTO) creatAutoModeTimerCbk(NULL);
    SetBackLight(g_sys_Data.backlight);
}

/* UI 操作只在 LVGL 主线程执行。超时或已来电的旧任务不再切页。 */
static void home_task(void *arg)
{
    int ticket = (int)(intptr_t)arg;
    if (!accStopRequested(ticket)) return;
    bsd_rear_view_dismiss_for_switch();
    if (!accStopRequested(ticket)) return;
    lv_obj_t *screen = lv_scr_act();
    if (!lv_obj_is_valid(screen)) goto failed;
    if (screen != guider_ui.screen) {
        int i;
        for (i = 0; i < SCREEN_SIZE; ++i)
            if (screen == *screens[i].screen_ptr) break;
        if (i == SCREEN_SIZE) goto failed;
        if (screen == guider_ui.screen_MediaLibrary) {
            cleanup_playbackInterface();
            exit_format_ui();
        }
        if (screen == guider_ui.screen_carPlay || screen == guider_ui.screen_androidAuto ||
            screen == guider_ui.screen_HiCar)
            link_ui_on_projection_exited();
        ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del,
                              screens[i].screen_del_ptr, setup_scr_screen,
                              LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    }
    if (lv_scr_act() != guider_ui.screen) goto failed;
    atomic_store(&ui_done, ticket);
    return;
failed:
    atomic_store(&ui_done, -ticket);
}

/* 每次重新断开都生成新轮次，重新计满 8 秒再开始收尾。 */
static void update_level(bool on)
{
    static int serial;
    pthread_mutex_lock(&lock);
    if (on == !accBacklightOff()) {
        pthread_mutex_unlock(&lock);
        return;
    }
    long long now = now_ms();
    if (on) {
        atomic_store(&off_round, 0);
        keyLedSyncAcc();
        enableDispBackLight();
        ui_post_task(restore_brightness, NULL);
    } else {
        atomic_store(&off_round, ++serial);
        keyLedSyncAcc();
        deadline_ms = now + ACC_GRACE_MS;
        disableDispBackLight();
    }
    printf("[acc] %s round=%d t=%lld grace_ms=%d\n",
           on ? "ON" : "OFF", serial, now, ACC_GRACE_MS);
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
}

static void *AccPinMonitor(void *arg)
{
    (void)arg;
    thread_map_log("AccPinMonitor");
    int fd = -1;
    int failures = 0;
    while (atomic_load(&running)) {
        if (fd < 0) {
            fd = open(ACC_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
            if (fd < 0) {
                if (failures++ % 30 == 0)
                    printf("[acc] open failed: %s\n", strerror(errno));
                sleep(1);
                continue;
            }
            failures = 0;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int n = poll(&pfd, 1, 500);
        if (n == 0 || (n < 0 && errno == EINTR)) continue;
        char c;
        if (n > 0 && (pfd.revents & POLLIN)) {
            ssize_t len = read(fd, &c, 1);
            if (len < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (len == 1 && (c == '0' || c == '1')) {
                update_level(c == '1');
                continue;
            }
        }
        printf("[acc] invalid device event, reopening\n");
        close(fd);
        fd = -1;
        usleep(200000);
    }
    if (fd >= 0) close(fd);
    return NULL;
}

static bool still_off(int round)
{
    return atomic_load(&running) && atomic_load(&off_round) == round;
}

static int write_node(const char *path, const char *buf, size_t len)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = write(fd, buf, len);
    int error = errno;
    close(fd);
    errno = error;
    return n == (ssize_t)len ? 0 : -1;
}

/* 唤醒计数覆盖最后一次状态检查与内核冻结之间的边沿。
 * 驱动在 suspend 回调再次检查 PE5，在 resume 回调刷新缓存。 */
static int enter_mem(int round)
{
    const char *count_path = "/sys/power/wakeup_count";
    char count[32], level;
    int fd = open(count_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, count, sizeof(count));
    close(fd);
    if (n <= 0) return -1;
    fd = open(ACC_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    bool off = read(fd, &level, 1) == 1 && level == '0';
    close(fd);
    if (!off || !still_off(round) || tf_card_format_is_running()) {
        errno = EBUSY;
        return -1;
    }
    if (write_node(count_path, count, n)) return -1;
    if (!still_off(round)) {
        errno = EBUSY;
        return -1;
    }
    long long boot_start = clock_ms(CLOCK_BOOTTIME);
    printf("[acc] enter mem round=%d t=%lld\n", round, now_ms());
    int ret = write_node("/sys/power/state", "mem", 3);
    int error = ret ? errno : 0;
    printf("[acc] mem write end round=%d ret=%d errno=%d t=%lld elapsed_ms=%lld\n",
           round, ret, error, now_ms(), clock_ms(CLOCK_BOOTTIME) - boot_start);
    errno = error;
    return ret;
}

static int wait_done(atomic_int *result, int ticket, int timeout_ms)
{
    long long until = now_ms() + timeout_ms;
    while (atomic_load(&running) && now_ms() < until) {
        int done = atomic_load(result);
        if (done == ticket || done == -ticket) return done;
        if (result == &ui_done && !accStopRequested(ticket)) return 0;
        usleep(20000);
    }
    const char *stage = result == &ui_done ? "home" :
                        result == &mpp_done ? "MPP stop" : "record";
    printf("[acc] %s timeout id=%d t=%lld\n", stage, ticket, now_ms());
    return 0;
}

static bool request_record(int round)
{
    if (record_pending) {
        int result = atomic_load(&record_done);
        if (result != record_pending && result != -record_pending) return true;
        record_pending = 0;
    }
    if (tf_card_format_is_running() || !checkTFCardMountProc() ||
        !(getFrontCameraState() || getRearCameraState())) {
        printf("[acc] record prerequisites pending round=%d t=%lld\n", round, now_ms());
        return true;
    }
    atomic_store(&record_done, 0);
    int ret = mppRequestAccRecord(round);
    if (ret == -EROFS) return false;
    if (!ret) record_pending = round;
    printf("[acc] record queued round=%d ret=%d t=%lld\n", round, ret, now_ms());
    return true;
}

static void recover(int round, bool slept, bool wireless_stopped, bool restart_record)
{
    if (slept) {
        setPcmStandbyStatus(true);
        for (int i = 0; i < 3 && restoreLightPerception(); ++i) usleep(100000);
        ui_post_task(restore_brightness, NULL);
    }
    if (wireless_stopped) {
        long long start = now_ms();
        int ret = accRestoreSdc1();
        long long end = now_ms();
        printf("[acc] SDC1 rebind ret=%d round=%d t=%lld elapsed_ms=%lld\n",
               ret, round, end, end - start);
    }
    atomic_store(&active_ticket, 0);
    /* MPP 串行执行，恢复请求排在尚未返回的停止操作之后。 */
    if (restart_record) restart_record = request_record(round);
    if (wireless_stopped) accResumeWireless(round);
    if (slept) {
        destoryGpsThead();
        createGpsThread();
    }
    for (int attempt = 0; restart_record && attempt < 4 && atomic_load(&running); ++attempt) {
        if (attempt) {
            sleep(1);
            if (!request_record(round)) break;
        }
        if (!record_pending) continue;
        int result = wait_done(&record_done, record_pending, 3000);
        if (!result) break;
        int finished_round = record_pending;
        record_pending = 0;
        if (result > 0 && finished_round == round) break;
    }
    printf("[acc] recovery done slept=%d recorder=%d round=%d record_pending=%d t=%lld\n",
           slept, get_recorder_mode(), round, record_pending, now_ms());
}

static void run_cycle(int round)
{
    static int sequence;
    bool slept = false, stopped = false, prepared = false;
    bool was_recording = false;
    while (still_off(round)) {
        if (!prepared) {
            int ticket = ++sequence;
            if (tf_card_format_is_running()) goto retry;
            atomic_store(&active_round, round);
            atomic_store(&active_ticket, ticket);
            printf("[acc] prepare round=%d ticket=%d t=%lld\n", round, ticket, now_ms());
            int ret = ui_post_task(home_task, (void *)(intptr_t)ticket);
            if (!ret) ret = wait_done(&ui_done, ticket, 3000);
            printf("[acc] home result=%d round=%d ticket=%d t=%lld\n",
                   ret, round, ticket, now_ms());
            if (ret != ticket || !still_off(round)) goto retry;
            was_recording |= get_recorder_mode() != RECORDER_NONE;
            if (mppRequestAccStop(ticket, round)) goto retry;
            stopped = true;
            if (wait_done(&mpp_done, ticket, 15000) <= 0 || !still_off(round)) goto retry;
            /* MPP 已停录并提交异步刷盘，利用刷盘时间关闭无线服务。 */
            accRestartZLink(round, false);
            if (!still_off(round)) {
                printf("[acc] suspend cancelled round=%d during=ZLink t=%lld\n", round, now_ms());
                break;
            }
            /* 即使只停了部分服务，来电时也要恢复。失败不阻塞整机休眠。 */
            prepared = true;
            if (accSuspendWireless())
                printf("[acc] wireless shutdown incomplete round=%d\n", round);
        }
        /* 每次尝试挂起前都等刷盘完成，超时重试时不重复拆无线服务。 */
        long long sync_until = now_ms() + 15000;
        while (mppSyncPending() && still_off(round) && now_ms() < sync_until)
            usleep(50000);
        if (!still_off(round)) break;
        if (mppSyncPending()) {
            printf("[acc] sync pending, defer suspend round=%d t=%lld\n", round, now_ms());
            goto retry;
        }
        if (enter_mem(round) == 0) {
            slept = true;
            printf("[acc] mem returned round=%d t=%lld\n", round, now_ms());
            /* 非 ACC 唤醒时保持暗屏，等待监听线程处理恢复后的电平。 */
            pthread_mutex_lock(&lock);
            if (still_off(round)) disableDispBackLight();
            pthread_mutex_unlock(&lock);
        } else {
            printf("[acc] suspend skipped/failed round=%d errno=%d\n", round, errno);
        }
retry:
        if (!still_off(round)) break;
        for (int i = 0; i < ACC_RETRY_MS / 50 && still_off(round); ++i) usleep(50000);
    }
    if (atomic_load(&running) && (slept || stopped))
        recover(round, slept, prepared, slept || was_recording);
    else
        atomic_store(&active_ticket, 0);
}

static void *standby_worker(void *arg)
{
    (void)arg;
    thread_map_log("standby_worker");
    pthread_mutex_lock(&lock);
    while (atomic_load(&running)) {
        int round = atomic_load(&off_round);
        if (!round) {
            pthread_cond_wait(&changed, &lock);
        } else if (now_ms() < deadline_ms) {
            struct timespec end = { deadline_ms / 1000, (deadline_ms % 1000) * 1000000 };
            pthread_cond_timedwait(&changed, &lock, &end);
        } else {
            pthread_mutex_unlock(&lock);
            run_cycle(round);
            pthread_mutex_lock(&lock);
        }
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

void createAccPcmMonitor(void)
{
    if (atomic_exchange(&running, true)) return;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    int ret = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!ret) ret = pthread_cond_init(&changed, &attr);
    pthread_condattr_destroy(&attr);
    if (!ret) {
        ret = pthread_create(&worker_thread, NULL, standby_worker, NULL);
        if (!ret) {
            ret = pthread_create(&monitor_thread, NULL, AccPinMonitor, NULL);
            if (!ret) return;
            pthread_mutex_lock(&lock);
            atomic_store(&running, false);
            pthread_cond_signal(&changed);
            pthread_mutex_unlock(&lock);
            pthread_join(worker_thread, NULL);
        }
        pthread_cond_destroy(&changed);
    }
    atomic_store(&running, false);
    printf("[acc] monitor startup failed: %s\n", strerror(ret));
}

void destoryAccPcmMonitor(void)
{
    pthread_mutex_lock(&lock);
    if (!atomic_exchange(&running, false)) {
        pthread_mutex_unlock(&lock);
        return;
    }
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    pthread_join(monitor_thread, NULL);
    pthread_join(worker_thread, NULL);
    pthread_cond_destroy(&changed);
    atomic_store(&off_round, 0);
}
