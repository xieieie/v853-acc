#ifndef FUNCTIONKEY_H__
#define FUNCTIONKEY_H__

#include "lv_timer.h"
#include <sys/time.h>
#define GPADC0_EVENT "/dev/input/event2"

#define KEY_SHORT_PRESS_MS     300
#define KEY_LONG_PRESS_MS      1000
#define KEY_READ_TIMEOUT_MS    50

typedef enum{
    K_0 = 115,   
    K_1 = 114,
    K_2 = 139,
}key_code_t;

typedef enum {
    KEY_RELEASED = 0,
    KEY_PRESSED,
    KEY_LONG_PRESSED,
} key_state_t;

typedef struct {
    key_code_t code;
    key_state_t state;
    struct timeval press_time;
    bool long_reported;
} key_ctx_t;

// typedef enum{
//     K_ANSWER,   
//     K_HANGUP,
//     K_TAKEPIC,
//     K_RECURGENT,
//     K_SWITCHPAGE,
//     K_LOCKSCREEN,
// }KEY_EVENT;

void createGpadcKeyEventThread();
void destoryGpadcKeyEventThread();
// void func_key_monitor_timer_cb(lv_timer_t *timer);
#endif