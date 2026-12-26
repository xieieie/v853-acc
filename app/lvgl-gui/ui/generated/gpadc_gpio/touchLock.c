// touch_lock.c
#include "touchLock.h"
#include "PcmStandby.h"
#include <stdlib.h>
#include <stdio.h>
#include "lv_drivers/indev/evdev.h"

static bool touch_enable= false;
static lv_indev_drv_t indev_drv;
static lv_indev_t * evdev_indev = NULL;
static bool suppress_until_up;
static void read_touch(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    evdev_read(drv, data);
    if (accBacklightOff() || suppress_until_up) {
        suppress_until_up = data->state == LV_INDEV_STATE_PR;
        if (evdev_indev->proc.state == LV_INDEV_STATE_PR) lv_indev_wait_release(evdev_indev);
        data->state = LV_INDEV_STATE_REL;
    }
}

void touch_init(void)
{
    printf("%s:%d\n", __func__, __LINE__);
    if(touch_enable ) return;
    /* A new evdev client discards reports accumulated while locked. */
    evdev_init();
    suppress_until_up = false;
    lv_indev_drv_init(&indev_drv);                /*Basic initialization*/
    indev_drv.type =LV_INDEV_TYPE_POINTER;        /*See below.*/
    indev_drv.read_cb = read_touch;
    /*Register the driver in LVGL and save the created input device object*/
    evdev_indev = lv_indev_drv_register(&indev_drv);
    if (!evdev_indev) {
        evdev_close();
        return;
    }
    touch_enable = true;
    printf("Touch unlocked");
}

void touch_delete(void)
{
    printf("%s:%d\n", __func__, __LINE__);
    if (!touch_enable || !evdev_indev) return;
    lv_indev_delete(evdev_indev);
    evdev_close();
    touch_enable = false;
    evdev_indev = NULL;
    printf("Touch locked");
}

bool get_touch_statu(void){
    return touch_enable;
}

void touch_lock_toggle(void)
{
    printf("%s:%d\n", __func__, __LINE__);
    if (!touch_enable) {
        touch_init();
    } else {
        touch_delete();
    }
}
