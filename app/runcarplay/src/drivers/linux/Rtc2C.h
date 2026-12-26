#ifndef _RTC_H
#define _RTC_H




#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <ComStruct.h>
bool RtcGetTime2C(TTime* time);
bool RtcSetTime2C(TTime* time);

#ifdef __cplusplus
}
#endif


#endif //DRIVER_H