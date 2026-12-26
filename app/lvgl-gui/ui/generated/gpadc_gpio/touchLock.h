// touch_lock.h
#ifndef TOUCHLOCK_H
#define TOUCHLOCK_H

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif


void touch_init(void);

void touch_delete(void);

bool get_touch_statu(void);

void touch_lock_toggle(void);

#ifdef __cplusplus
}
#endif

#endif // TOUCH_LOCK_H
