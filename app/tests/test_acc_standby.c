/* Host test of the actual ACC worker, with pipe input and no device access.
 * Run from repository root with sh tests/test_acc_standby.sh.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../lvgl-gui/ui/generated/PcmStandby/PcmStandby.h"
#include "../lvgl-gui/ui/generated/gpadc_gpio/keyLed.c"

static gpio_handle_t led_pin;
static atomic_int led_level = -1;
int gpio_chip_open(void) { return 0; }
void gpio_chip_close(void) {}
gpio_handle_t *gpio_request(gpio_port port, unsigned int offset, gpio_dir_t dir)
{
    assert(port == PH && offset == 12 && dir == GPIO_DIR_OUT);
    return &led_pin;
}
int gpio_write(gpio_handle_t *pin, int value)
{
    assert(pin == &led_pin);
    led_level = value;
    return 0;
}
void gpio_release(gpio_handle_t *pin) { assert(pin == &led_pin); }

enum { THEME_AUTO, LV_SCR_LOAD_ANIM_NONE, RECORDER_NONE = 0 };
typedef int lv_obj_t;
typedef int lv_timer_t;
static struct { int backlight, themeMode; } g_sys_Data;
static lv_obj_t home, dvr;
static lv_obj_t *current = &dvr;
static struct {
    lv_obj_t *screen, *screen_MediaLibrary, *screen_carPlay, *screen_androidAuto, *screen_HiCar;
    bool screen_del;
} guider_ui = { .screen = &home };
#define SCREEN_SIZE 1
static struct { lv_obj_t **screen_ptr; bool *screen_del_ptr; } screens[] = {{ &current, NULL }};
#define lv_scr_act() current
#define lv_obj_is_valid(screen) ((screen) != NULL)
#define ui_load_scr_animation(...) (current = &home)
#define bsd_rear_view_dismiss_for_switch() ((void)0)
#define link_ui_on_projection_exited() ((void)0)
#define exit_format_ui() ((void)0)
#define SetBackLight(value) ((void)(value))
void cleanup_playbackInterface(void) {}
void creatAutoModeTimerCbk(lv_timer_t *timer) { (void)timer; }
int ui_post_task(void (*fn)(void *), void *arg) { fn(arg); return 0; }

static atomic_int dark, stops, rec = 1, starts, links, sleeps, wifi, sdc, adc, gps;
static atomic_int record_requests, delayed_record;
static atomic_bool fail_stop, busy, fail_count, fail_mem, mounted = true;
static atomic_bool hold_record, fail_record_once, hold_link;
static int events[2];
static atomic_int level = '1', opens;
static void ignition(char c)
{
    level = c;
    assert(write(events[1], &c, 1) == 1);
}
#define enableDispBackLight() (dark = 0)
#define disableDispBackLight() (dark = 1)
#define get_recorder_mode() atomic_load(&rec)
#define tf_card_format_is_running() false
#define checkTFCardMountProc() atomic_load(&mounted)
#define getFrontCameraState() true
#define getRearCameraState() false
#define mppSyncPending() atomic_load(&busy)
static int mppRequestAccStop(int t, int round)
{
    assert(round > 0);
    assert(accStopRequested(t));
    if (!fail_stop) rec = 0;
    accStopComplete(t, !fail_stop);
    ++stops;
    return 0;
}
static void finish_record(int round)
{
    if (!rec) { rec = 1; ++starts; }
    accRecordComplete(round, true);
}

static int mppRequestAccRecord(int round)
{
    ++record_requests;
    if (hold_record)
        delayed_record = round;
    else if (atomic_exchange(&fail_record_once, false))
        accRecordComplete(round, false);
    else
        finish_record(round);
    return 0;
}

static int zlink_client_restart_session(void)
{
    ++links;
    while (hold_link) usleep(5000);
    return 0;
}
static int restoreLightPerception(void) { ++adc; return 0; }
static atomic_bool wireless_off, hold_shutdown;
static atomic_int shutdowns;
int accSuspendWireless(void)
{
    assert(!rec && !wireless_off);
    ++shutdowns;
    wireless_off = true;
    while (hold_shutdown) usleep(5000);
    return fail_mem ? -1 : 0;
}
int accRestoreSdc1(void) { assert(wireless_off); wireless_off = false; ++sdc; return 0; }
static atomic_bool hold_resume;
void accResumeWireless(int round)
{
    assert(round > 0 && !wireless_off);
    ++wifi;
    while (hold_resume) usleep(2000);
}
static void destoryGpsThead(void) {}
static void createGpsThread(void) { ++gps; }

/* Only the monitor's first open gets a pollable stream. All other opens
 * supply the independent, first-read snapshot used at suspend time. */
enum { COUNT_FD = 600, MEM_FD, SNAPSHOT_FD };
static int mock_open(const char *path, int flags)
{
    (void)flags;
    if (!strcmp(path, "/dev/acc")) return ++opens == 1 ? dup(events[0]) : SNAPSHOT_FD;
    if (!strcmp(path, "/sys/power/wakeup_count")) return COUNT_FD;
    assert(!strcmp(path, "/sys/power/state"));
    return MEM_FD;
}
static int mock_close(int fd) { return fd >= COUNT_FD ? 0 : close(fd); }
static ssize_t mock_read(int fd, char *buf, size_t n)
{
    if (fd == COUNT_FD) { *buf = '9'; return 1; }
    if (fd == SNAPSHOT_FD) { *buf = (char)level; return 1; }
    return read(fd, buf, n);
}
static ssize_t mock_write(int fd, const char *buf, size_t n)
{
    if (fd == COUNT_FD) {
        if (fail_count) { errno = EBUSY; return -1; }
        return n;
    }
    assert(fd == MEM_FD && n == 3 && !memcmp(buf, "mem", 3));
    assert(dark && !rec && !busy && current == &home && wireless_off);
    if (fail_mem) { errno = EBUSY; return -1; }
    ++sleeps;
    return n;
}
#define open mock_open
#define close mock_close
#define read mock_read
#define write mock_write
#include "../lvgl-gui/ui/generated/PcmStandby/PcmStandby.c"

#define EXPECT(cond) do { long long end = now_ms() + 2000; \
    while (!(cond) && now_ms() < end) usleep(5000); assert(cond); } while (0)
static void expire(void)
{
    ignition('0');
    EXPECT(dark);
    pthread_mutex_lock(&lock);
    deadline_ms = now_ms();
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
}

int main(void)
{
    setbuf(stdout, NULL);
    keyLedInit();
    assert(led_level == 1);
    for (int ticks = 1; ticks <= 2; ++ticks) {
        for (int i = 0; i < ticks; ++i) {
            keyLedRecordTick();
            assert(led_level == i);
        }
        keyLedSyncAcc();
        assert(led_level == 1);
    }
    assert(!pipe(events));
    ignition('0');
    createAccPcmMonitor();
    EXPECT(dark);
    assert(led_level == 0);
    keyLedRecordTick();
    assert(led_level == 0);
    keyLedSyncAcc();
    assert(led_level == 0);
    usleep(7900000);
    ignition('1');
    EXPECT(!dark);
    assert(led_level == 1);
    keyLedRecordTick();
    assert(led_level == 0);
    assert(!stops && !links && !sleeps && !shutdowns && current == &dvr && rec);

    long long start = now_ms();
    ignition('0');
    EXPECT(dark);
    sleep(8);
    EXPECT(sleeps == 1);
    long long elapsed = now_ms() - start;
    assert(elapsed >= 8000 && elapsed < 8500);
    assert(!wifi && !gps && !adc && !sdc && !starts && dark);
    /* A spurious resume while OFF must not restore services. */
    usleep(150000);
    assert(dark && !starts && !wifi);
    ignition('1');
    EXPECT(gps == 1);
    assert(led_level == 1);
    assert(!dark && rec && starts == 1 && links == 1 && adc == 1 && wifi == 1 && sdc == 1);

    fail_stop = true;
    expire();
    EXPECT(stops == 2);
    ignition('1');
    EXPECT(!dark && !accPreparing());
    assert(rec && starts == 1 && sleeps == 1 && links == 1);
    fail_stop = false;

    busy = true;
    expire();
    EXPECT(stops == 3 && wireless_off);
    usleep(100000);
    assert(!rec && sleeps == 1 && links == 2);
    int requests = record_requests;
    hold_record = true;
    ignition('1');
    EXPECT(!dark && !accPreparing() && delayed_record > 0);
    ignition('0');
    EXPECT(dark && !accPreparing());
    ignition('1');
    EXPECT(!dark && !accPreparing());
    /* The first start can still be executing after the result wait expires. */
    usleep(3200000);
    assert(record_requests == requests + 1 && starts == 1 && busy);
    hold_record = false;
    finish_record(delayed_record);
    EXPECT(!dark && starts == 2);
    busy = false;
    assert(gps == 1 && sdc == 2 && wifi == 2 && !wireless_off);

    fail_count = true;
    expire();
    EXPECT(links == 3);
    usleep(100000);
    requests = record_requests;
    fail_record_once = true;
    ignition('1');
    EXPECT(starts == 3);
    EXPECT(wifi == 3);
    assert(sleeps == 1 && !wireless_off && record_requests == requests + 2);
    fail_count = false;

    fail_mem = true;
    expire();
    EXPECT(links == 4);
    usleep(100000);
    ignition('1');
    EXPECT(starts == 4);
    EXPECT(wifi == 4);
    assert(sleeps == 1 && !wireless_off);
    fail_mem = false;

    mounted = false;
    busy = true;
    expire();
    EXPECT(wireless_off);
    usleep(100000);
    assert(sleeps == 1 && shutdowns == 5);
    busy = false;
    EXPECT(sleeps == 2);
    ignition('1');
    EXPECT(gps == 2);
    assert(!rec && sdc == 5 && wifi == 5);
    mounted = true;
    EXPECT(starts == 5);
    /* Only accelerate the grace interval here. Exercise the same two threads
     * and ensure that each OFF/ON pair produces exactly one recovery. */
    for (int i = 1; i <= 50; ++i) {
        expire();
        EXPECT(sleeps == 2 + i);
        ignition('1');
        EXPECT(gps == 2 + i);
        assert(!dark && rec && starts == 5 + i && sdc == 5 + i && wifi == 5 + i);
    }
    int previous_links = links;
    hold_link = true;
    expire();
    EXPECT(links == previous_links + 1);
    assert(accPreparing() && !rec);
    ignition('1');
    EXPECT(!dark && !accPreparing());
    assert(sleeps == 52);
    hold_link = false;
    EXPECT(starts == 56);
    assert(sleeps == 52 && wifi == 55 && shutdowns == 55);
    hold_shutdown = true;
    expire();
    EXPECT(wireless_off);
    ignition('1');
    EXPECT(!dark);
    hold_shutdown = false;
    EXPECT(wifi == 56);
    assert(!wireless_off && sleeps == 52 && gps == 52 && rec && sdc == shutdowns);
    /* A new OFF may expire before the previous wireless recovery returns.
     * Alternate a short interruption with a second complete suspend. */
    for (int i = 0; i < 100; ++i) {
        int before = sleeps, restored = wifi, recordings = starts;
        hold_resume = true;
        expire();
        EXPECT(sleeps == before + 1);
        ignition('1');
        EXPECT(!dark && wifi == restored + 1);
        assert(rec && !wireless_off && !accPreparing());
        if (i % 2) {
            expire();
            hold_resume = false;
            EXPECT(sleeps == before + 2);
            assert(dark && !rec && wireless_off);
            ignition('1');
        } else {
            ignition('0');
            EXPECT(dark);
            ignition('1');
            EXPECT(!dark);
            hold_resume = false;
        }
        int cycles = 1 + i % 2;
        EXPECT(gps == before + cycles);
        assert(!dark && rec && starts == recordings + cycles);
        assert(sdc == shutdowns && wifi == restored + cycles && !wireless_off);
    }
    destoryAccPcmMonitor();
    keyLedClose();
    keyLedRecordTick();
    assert(led_level == 0);
    assert(!accPreparing() && !accBacklightOff());
    puts("PASS: grace, cancel, resume, delayed record result, record retry, wakeup_count, mem failure, late TF, ZLink race, 50 cycles + 100 rapid ignition sequences");
    return 0;
}
