#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
touch "$tmp/bt_serial.h" "$tmp/zlink_client.h"
cc -std=gnu11 -Wall -Wextra -Werror -I"$tmp" -x c -o "$tmp/wireless" - <<'EOF'
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
enum { BT = 10, WLAN, BIND, UNBIND };
static int attached = 1, bluetooth = 1, wlan = 1, goc = 1;
static int stuck_bt, stuck_wlan, fail_unbind, bind_retries;
static int partial, off, serial_fail;
static int mock_ticks, appeared, ap, sta, wifi_calls, goc_calls, fail_wifi, fail_goc, serial_calls;
static int node(const char *path, int flags);
static int exists(const char *path, int mode);
static ssize_t get_value(int fd, void *buf, size_t n);
static ssize_t set_value(int fd, const void *buf, size_t n);
static int command(const char *cmd)
{
    if (strstr(cmd, "wifi_funcs.sh stop")) ap = sta = 0;
    if (strstr(cmd, "pidof hostapd")) return !ap;
    if (strstr(cmd, "pidof wpa_supplicant")) return !sta;
    if (strstr(cmd, "pidof gocsdk")) return !goc;
    if (strstr(cmd, "killall gocsdk") && !stuck_bt) goc = 0;
    return 0;
}
#define open node
#define close(fd) ((void)(fd))
#define read get_value
#define write set_value
#define access exists
#define usleep(us) ((void)(mock_ticks += (us)/100000))
#define system command
#define bt_serial_cleanup() ((void)0)
#define bt_serial_init(...) (++serial_calls, !goc || serial_calls <= serial_fail)
#define zlink_prepare_wifi_name() ((void)0)
#define zlink_prepare_wifi_radio() ((void)0)
#include "lvgl-gui/ui/generated/PcmStandby/wlanPrepare.c"
int accStartWifi(void) {
    assert(attached && wlan && !ap && !sta && mock_ticks >= appeared);
    ++wifi_calls;
    if (fail_wifi) { --fail_wifi; return 0; } /* script succeeds but both services exit */
    ap = partial != 1;
    sta = partial != 2;
    return 0;
}
int accStartGocSdk(void) {
    assert(!goc);
    ++goc_calls;
    if (fail_goc) { --fail_goc; return -1; }
    goc = bluetooth = 1;
    return 0;
}
bool accBacklightOff(void) { return off; }
void accRestartZLink(int round, bool resume) { assert(round && resume); }
static int exists(const char *path, int mode)
{
    assert(mode == F_OK);
    if (!strcmp(path, MMC_DRIVER "sdc1")) return attached ? 0 : (errno = ENOENT, -1);
    assert(!strncmp(path, "/sys/class/net/wlan", 19));
    return attached && wlan && mock_ticks >= appeared ? 0 : -1;
}
static int node(const char *path, int flags)
{
    assert(flags & O_CLOEXEC);
    if (!strcmp(path, BT_ENABLE)) return BT;
    if (!strcmp(path, WLAN_POWER)) return WLAN;
    if (!strcmp(path, MMC_DRIVER "bind")) return BIND;
    assert(!strcmp(path, MMC_DRIVER "unbind"));
    return UNBIND;
}
static ssize_t get_value(int fd, void *buf, size_t n)
{
    assert(n == 1 && (fd == WLAN || fd == BT));
    *(char *)buf = '0' + (fd == WLAN ? wlan : bluetooth);
    return 1;
}
static ssize_t set_value(int fd, const void *buf, size_t n)
{
    assert(!goc);
    if (fd == BT || fd == WLAN) {
        assert(n == 1);
        int on = *(const char *)buf == '1';
        if (fd == BT) bluetooth = on;
        else {
            assert(!attached);
            if (!stuck_wlan) wlan = on;
        }
    } else {
        assert(n == 4 && !memcmp(buf, "sdc1", 4));
        if (fd == UNBIND) {
            assert(attached && !bluetooth);
            if (fail_unbind) return -1;
            attached = 0;
        } else {
            assert(!attached && wlan);
            if (bind_retries > 0) { --bind_retries; return -1; }
            attached = 1;
        }
    }
    return n;
}
int main(void)
{
    stuck_bt = 1;
    assert(accSuspendWireless() && attached && wlan && bluetooth);
    stuck_bt = 0;
    fail_unbind = 1;
    assert(accSuspendWireless() && attached && wlan);
    assert(!accRestoreSdc1());
    accResumeWireless(1);
    fail_unbind = 0;
    stuck_wlan = 1;
    assert(accSuspendWireless() && !attached && wlan);
    stuck_wlan = 0;
    assert(!accRestoreSdc1());
    accResumeWireless(2);
    bind_retries = 2;
    assert(!accSuspendWireless() && !attached && !wlan && !bluetooth);
    assert(!accRestoreSdc1() && !bind_retries && attached && wlan);
    accResumeWireless(3);
    assert(bluetooth && goc);
    for (int i = 0; i < 1000; ++i) {
        assert(!accSuspendWireless());
        bind_retries = i % 5 == 2 ? 3 : 0;
        int ret = accRestoreSdc1();
        assert((ret != 0) == (i % 5 == 2));
        mock_ticks = wifi_calls = goc_calls = serial_calls = 0;
        appeared = i % 5 == 0 ? 55 : 0;
        fail_wifi = i % 5 == 1;
        fail_goc = i % 5 == 3;
        accResumeWireless(i + 4);
        assert(ap && sta && goc && serial_calls == 1);
        assert(wifi_calls == 1 + (i % 5 == 1));
        assert(goc_calls == 1 + (i % 5 == 3));
        assert(mock_ticks < 100);
    }
    assert(!accSuspendWireless() && !accRestoreSdc1());
    mock_ticks = wifi_calls = 0;
    appeared = 999;
    accResumeWireless(1004);
    assert(!wifi_calls && !ap && !sta && goc && mock_ticks < 100);
    appeared = 0;
    for (partial = 1; partial <= 2; ++partial) {
        assert(!accSuspendWireless() && !accRestoreSdc1());
        wifi_calls = serial_calls = 0;
        serial_fail = 4;
        accResumeWireless(1004 + partial);
        assert(wifi_calls == 1 && ap != sta && serial_calls == 5);
    }
    assert(!accSuspendWireless() && !accRestoreSdc1());
    off = fail_wifi = fail_goc = 1;
    wifi_calls = goc_calls = 0;
    accResumeWireless(1007);
    assert(wifi_calls == 1 && goc_calls == 1);
    puts("PASS ACC wireless shutdown, 1000 cycles, absent netdev, partial services, serial retry, ACC off");
}
EOF
"$tmp/wireless"
