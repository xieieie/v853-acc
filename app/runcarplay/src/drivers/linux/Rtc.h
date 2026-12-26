#ifndef _RTC_H
#define _RTC_H

#include <apptypedef.h>
#include <ComStruct.h>
#ifdef __cplusplus
extern "C" {
#endif


bool RtcGetTime(TTime& time);
bool RtcSetTime(const TTime& time);

/* 把系统时间对齐到 RTC（RTC 年份必须在 2024~2100，否则视为未校时不动作）。
 * 用途：手机/GPS 校时可能由别的进程（z-link）直接写 RTC，本进程收不到回调，
 * 系统时间就会一直停在开机默认值（日志/`date` 全错）。周期性调用即可跟上。 */
bool SysTimeSyncFromRtc(void);
#ifdef __cplusplus
}
#endif


#endif //DRIVER_H
