#include "Rtc.h"
#include <stdio.h>
extern "C" {
/* 2026-10-14：RTC 访问的串行化已下沉到 Rtc.cpp 内部（RtcGetTime/RtcSetTime 自带互斥锁，
 * 已覆盖本文件以及 sysapi.cpp / MainThread.cpp 的全部直接调用点）。
 * 这里原来的 pthread_rwlock 用的是"共享读锁"——多个读者可以并发进入，根本没起到保护作用
 * （正是 /dev/rtc0 EBUSY 刷屏的成因之一），故删除，避免让人误以为 RTC 已经串行化。 */

    bool RtcGetTime2C(TTime* time) {
        if (time == nullptr) return false;
        return RtcGetTime(*time);
    }
    

    bool RtcSetTime2C(const TTime* time) {
        if (time == nullptr) return false;
        if(time->nYear > 3000 || time->nYear <= 1900) return false;
        if(time->nMonth > 12 || time->nMonth <= 0) return false;
        if(time->nDay > 31 || time->nDay <= 0) return false;
        if(time->nHour > 24 || time->nHour < 0) return false;
        if(time->nMinute > 60 || time->nMinute < 0) return false;
        if(time->nSecond > 60 || time->nSecond < 0) return false;
        return RtcSetTime(*time);
    }
}
