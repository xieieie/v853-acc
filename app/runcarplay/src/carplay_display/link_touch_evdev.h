#ifndef LINK_TOUCH_EVDEV_H
#define LINK_TOUCH_EVDEV_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ENABLE_CARPLAY

typedef void (*touch_callback_t)(void);

void carplay_link_touch_init(void);

void carplay_link_touch_configure(int hor_res, int ver_res, int disp_rot);

void carplay_link_touch_set_active(int active);

void touch_event_cb_register(touch_callback_t cb);
#endif /* ENABLE_CARPLAY */

#ifdef __cplusplus
}
#endif

#endif /* LINK_TOUCH_EVDEV_H */
