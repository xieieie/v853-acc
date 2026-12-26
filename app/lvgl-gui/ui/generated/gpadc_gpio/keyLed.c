#include "keyLed.h"
#include "gpioX.h"
#include "../PcmStandby/PcmStandby.h"
#include <pthread.h>
#include <stdio.h>

enum { LED_ON_LEVEL = 1 };
static pthread_mutex_t led_lock = PTHREAD_MUTEX_INITIALIZER;
static gpio_handle_t *ph12;
static bool lit;

/* ACC 监听线程和 LVGL 定时器必须在同一把锁内判断 ACC 并写灯。 */
static void set_led_locked(bool on)
{
    if (ph12 && gpio_write(ph12, on ? LED_ON_LEVEL : !LED_ON_LEVEL) == 0)
        lit = on;
}

void keyLedInit(void)
{
    pthread_mutex_lock(&led_lock);
    if (gpio_chip_open() == 0)
        ph12 = gpio_request(PH, 12, GPIO_DIR_OUT);
    if (!ph12)
        printf("[keyLed] PH12 unavailable\n");
    set_led_locked(!accBacklightOff());
    pthread_mutex_unlock(&led_lock);
}

void keyLedSyncAcc(void)
{
    pthread_mutex_lock(&led_lock);
    set_led_locked(!accBacklightOff());
    pthread_mutex_unlock(&led_lock);
}

void keyLedRecordTick(void)
{
    pthread_mutex_lock(&led_lock);
    set_led_locked(!accBacklightOff() && !lit);
    pthread_mutex_unlock(&led_lock);
}

void keyLedClose(void)
{
    pthread_mutex_lock(&led_lock);
    set_led_locked(false);
    gpio_release(ph12);
    ph12 = NULL;
    gpio_chip_close();
    pthread_mutex_unlock(&led_lock);
}
