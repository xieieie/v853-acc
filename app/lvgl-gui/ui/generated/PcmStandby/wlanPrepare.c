#include "wlanPrepare.h"
#include "PcmStandby.h"
#include "bt_serial.h"
#include "zlink_client.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* MainThread.cpp 与冷启动共用的进程启动入口。 */
extern int accStartWifi(void);
extern int accStartGocSdk(void);

#define MMC_DRIVER "/sys/bus/platform/drivers/sunxi-mmc/"
#define WLAN_POWER "/sys/class/misc/sunxi-wlan/rf-ctrl/power_state"
#define BT_ENABLE "/sys/class/gpio_sw/PE8/data"

/* sunxi-wlan 的 store 即便驱动报错也可能返回写入长度，必须回读。 */
static int set_power(const char *path, char value)
{
    char actual = '?';
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) goto failed;
    ssize_t n = write(fd, &value, 1);
    close(fd);
    if (n != 1) goto failed;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) goto failed;
    n = read(fd, &actual, 1);
    close(fd);
    if (n == 1 && actual == value) return 0;
failed:
    printf("[acc] power failed %s target=%c read=%c\n", path, value, actual);
    return -1;
}

static int sdc1_write(const char *path)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        printf("[acc] open %s: %s\n", path, strerror(errno));
        return -1;
    }
    ssize_t n = write(fd, "sdc1", 4);
    if (n != 4) printf("[acc] %s sdc1 ret=%zd errno=%d\n", path, n, errno);
    close(fd);
    return n == 4 ? 0 : -1;
}

static int goc_running(void)
{
    return system("pidof gocsdk >/dev/null 2>&1") == 0;
}

int accSuspendWireless(void)
{
    bt_serial_cleanup();
    if (system("sh /etc/init.d/wifi_funcs.sh stop"))
        printf("[acc] stop WiFi failed\n");
    if (goc_running()) {
        system("killall gocsdk 2>/dev/null");
        for (int i = 0; i < 10 && goc_running(); ++i) usleep(100000);
        if (goc_running()) {
            printf("[acc] gocsdk still active, skip SDIO detach\n");
            return -1;
        }
    }

    /* 先退出蓝牙进程、卸载 SDIO，再撤使能。sdc0 是 TF，保持不动。 */
    int bt = set_power(BT_ENABLE, '0');
    if (access(MMC_DRIVER "sdc1", F_OK) == 0) {
        if (sdc1_write(MMC_DRIVER "unbind") != 0) return -1;
    } else if (errno != ENOENT) {
        printf("[acc] cannot check sdc1 binding errno=%d\n", errno);
        return -1;
    }
    int wlan = set_power(WLAN_POWER, '0');
    printf("[acc] wireless off BT ret=%d WLAN ret=%d\n", bt, wlan);
    return bt || wlan ? -1 : 0;
}

int accRestoreSdc1(void)
{
    /* 解绑失败时不重复 bind。蓝牙由 gocsdk 在启动时重新使能。 */
    if (access(MMC_DRIVER "sdc1", F_OK) == 0) return 0;
    for (int i = 0; i < 3; ++i) {
        int ret = set_power(WLAN_POWER, '1');
        if (ret && i < 2) {
            usleep(200000);
            continue;
        }
        usleep(100000);
        if (sdc1_write(MMC_DRIVER "bind") == 0) return ret;
        usleep(200000);
    }
    return -1;
}

static int ap_running(void)
{
    return system("pidof hostapd >/dev/null 2>&1") == 0;
}

static int sta_running(void)
{
    return system("pidof wpa_supplicant >/dev/null 2>&1") == 0;
}

static void start_wifi(int round)
{
    zlink_prepare_wifi_name();
    zlink_prepare_wifi_radio();
    printf("[acc] AP/STA launch ret=%d round=%d\n", accStartWifi(), round);
}

void accResumeWireless(int round)
{
    /* Only retry an unbound controller, before gocsdk starts. Never detach
     * a live SDIO device during recovery. */
    if (access(MMC_DRIVER "sdc1", F_OK) && errno == ENOENT && !goc_running())
        printf("[acc] SDC1 retry ret=%d round=%d\n", accRestoreSdc1(), round);

    /* Reuse the old AP wait window for late enumeration. Leave one second
     * for hostapd when wlan0 appears after the original five-second limit. */
    int wlan0, wlan1, ticks = 0;
    for (;;) {
        wlan0 = !access("/sys/class/net/wlan0", F_OK);
        wlan1 = !access("/sys/class/net/wlan1", F_OK);
        if ((wlan0 && (wlan1 || ticks >= 50)) || ticks >= 70) break;
        usleep(100000);
        ++ticks;
    }
    printf("[acc] wlan0=%d wlan1=%d round=%d wait_ms=%d\n", wlan0, wlan1, round, ticks * 100);
    if (wlan0) start_wifi(round);
    if (!goc_running() && accStartGocSdk() != 0)
        printf("[acc] gocsdk launch failed round=%d\n", round);

    /* wifi_funcs.sh starts services asynchronously. Never restart a working
     * AP or STA to repair its peer. Clean up orphan DHCP clients on failure. */
    int budget = ticks > 50 ? 80 - ticks : 30;
    for (int i = 0; wlan0 && i < budget && !ap_running(); ++i)
        usleep(100000);
    if (wlan0 && !ap_running() && !sta_running() && !accBacklightOff()) {
        printf("[acc] AP/STA retry round=%d\n", round);
        if (!system("sh /etc/init.d/wifi_funcs.sh stop")) {
            start_wifi(round);
            for (int i = 0; i < 10 && !ap_running(); ++i) usleep(100000);
        }
    }
    if (!goc_running() && !accBacklightOff()) {
        usleep(200000);
        if (!goc_running()) {
            printf("[acc] gocsdk retry ret=%d round=%d\n", accStartGocSdk(), round);
            for (int i = 0; i < 5 && !goc_running(); ++i) usleep(100000);
        }
    }
    printf("[acc] AP=%d STA=%d gocsdk=%d round=%d\n",
           ap_running(), sta_running(), goc_running(), round);
    accRestartZLink(round, true);
    for (int i = 0; i < 5; ++i) {
        if (!bt_serial_init("/dev/goc_serial", 460800, on_bt_data, NULL)) {
            printf("[acc] BT serial ready round=%d\n", round);
            return;
        }
        usleep(300000);
    }
    printf("[acc] BT serial unavailable round=%d\n", round);
}
