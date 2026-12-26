#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include "Rtc.h"
#include <sys/time.h>
#include <linux/rtc.h>
#include <time.h>
#include "sysapi.h"
#include "sysarch.h"
#include <errno.h>
#include <pthread.h>

/* 2026-10-14 修复 "open /dev/rtc0 fail: Resource busy" 刷屏：
 * RTC 字符设备(/dev/rtc0)同一时刻只允许一个打开者（全工程唯一打开点就在本文件），
 * 但调用它的线程很多（录像时间水印、mux 文件名、GUI 时钟、时间同步…）。原先只有
 * RtcGetTime2C 的 pthread_rwlock_rdlock（共享读锁，**不互斥**），而 sysapi/MainThread
 * 还有直接调用完全绕过锁 -> 并发 open 必然撞 EBUSY。
 * 这里加一把互斥锁，把 RtcGetTime/RtcSetTime（含所有老调用点）统一串行化，
 * 具体加锁/重试见文件末尾的 RtcGetTime/RtcSetTime 包装函数。 */
static pthread_mutex_t g_rtc_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 真正的实现（调用方必须已持有 g_rtc_mutex） */
static bool RtcGetTimeInner(TTime& time) {
	int rtc_handle;
	int ret = 0;
	struct rtc_time rtc_tm;

	rtc_handle = open("/dev/rtc0",O_RDONLY | O_CLOEXEC);
	if (rtc_handle < 0) 
	{  

    	printf("open /dev/rtc0 fail: %s\n", strerror(errno));

		printf("[get]open /dev/rtc0 fail\n"); 
		return  false;
	}
	memset(&rtc_tm,0,sizeof(rtc_tm));
	ret = ioctl(rtc_handle, RTC_RD_TIME, &rtc_tm); 
	if(ret < 0){
		printf("rtcGetTime fail\n");
		close(rtc_handle);
	  return false;
	}

	close(rtc_handle);

	time.nSecond = rtc_tm.tm_sec;  
	time.nMinute = rtc_tm.tm_min; 
	time.nHour = rtc_tm.tm_hour; 
	time.nDay = rtc_tm.tm_mday;  
	time.nMonth = rtc_tm.tm_mon + 1;  //lil 20201203
	time.nYear = rtc_tm.tm_year + 1900;  
	time.nWeek = rtc_tm.tm_wday; 
	// 	time->nSecond = rtc_tm.tm_sec;  
	// time->nMinute = rtc_tm.tm_min; 
	// time->nHour = rtc_tm.tm_hour; 
	// time->nDay = rtc_tm.tm_mday;  
	// time->nMonth = rtc_tm.tm_mon + 1;  //lil 20201203
	// time->nYear = rtc_tm.tm_year + 1900;  
	// time->nWeek = rtc_tm.tm_wday; 

	return true;
}

/* 真正的实现（调用方必须已持有 g_rtc_mutex） */
static bool RtcSetTimeInner(const TTime& time) {
	int rtc_handle = -1;
	int ret = 0;
	struct rtc_time rtc_tm;

	// for (WORD i = 0; i < 3; i++) {
		rtc_handle = open("/dev/rtc0",O_RDWR | O_CLOEXEC);
		if (rtc_handle < 0) 
		{  
			printf("open /dev/rtc0 fail\n"); 
			return false;
		}
		
		memset(&rtc_tm,0,sizeof(rtc_tm));
		rtc_tm.tm_sec   = time.nSecond;
		rtc_tm.tm_min   = time.nMinute;
		rtc_tm.tm_hour  = time.nHour;
		rtc_tm.tm_mday  = time.nDay;
		rtc_tm.tm_mon   = time.nMonth - 1;//lil 20201203
		rtc_tm.tm_year  = time.nYear - 1900;
		rtc_tm.tm_wday  = time.nWeek;

		// rtc_tm.tm_sec   = time->nSecond;
		// rtc_tm.tm_min   = time->nMinute;
		// rtc_tm.tm_hour  = time->nHour;
		// rtc_tm.tm_mday  = time->nDay;
		// rtc_tm.tm_mon   = time->nMonth - 1;//lil 20201203
		// rtc_tm.tm_year  = time->nYear - 1900;
		// rtc_tm.tm_wday  = time->nWeek;

//		rtc_tm.tm_yday  = time.tm_yday;
//		rtc_tm.tm_isdst = time.tm_isdst;	
		ret = ioctl(rtc_handle, RTC_SET_TIME, &rtc_tm);  
		if (ret < 0){  
		    printf("rtcSetTime fail\n");      
		}
		close(rtc_handle);
	
		Sleep(3);

		// TTime tmRead;
		// RtcGetTime(tmRead);
		// DWORD dwWrSec = TimeToSeconds(time);
		// DWORD dwRdSec = TimeToSeconds(tmRead);
		// if (dwRdSec >= dwWrSec && dwRdSec - dwWrSec < 10) {
		// 	return true;
		// }

		// Sleep(10);
	// }

	/* 2026-10-14 顺带修正返回值语义：原实现 `return ret;`（ioctl 成功时 ret==0，
	 * 转成 bool 是 false）——即"设置成功却返回失败"。改为 ret >= 0 才算成功。 */
	return (ret >= 0);
}

/* ============ 对外接口：带互斥锁 + 失败重试（2026-10-14） ============
 * 所有 RTC 访问（RtcGetTime2C/RtcSetTime2C，以及 sysapi.cpp / MainThread.cpp 里的直接调用）
 * 都收敛到这里，因此共用同一把锁，无需在各调用点分别加锁。
 * 锁保证 /dev/rtc0 的串行访问；重试用于吸收其它进程（如 rootfs 里的 hwclock/ntpd）瞬时
 * 占用造成的 EBUSY，避免把瞬时冲突暴露成失败和日志洪水。 */
bool RtcGetTime(TTime& time) {
	int i;
	bool ok;
	for (i = 0; i < 3; i++) {
		pthread_mutex_lock(&g_rtc_mutex);
		ok = RtcGetTimeInner(time);
		pthread_mutex_unlock(&g_rtc_mutex);
		if (ok)
			return true;
		usleep(5 * 1000);   /* 可能只是被瞬时占用，稍等再试 */
	}
	return false;
}

/* 2026-12-04：写 RTC 的同时把系统时间也设过去。
 * 背景：手机/GPS 校时原来只调 RtcSetTime2C() 写硬件，从未 settimeofday()，
 * 结果 GUI 读 RTC 显示正确、但 `date` 与我们日志里的时间戳仍是开机时的旧值
 * （完全断电后 RTC 丢时间 → 系统时间停在默认值，日志日期全错）。
 * 本工程约定 RTC 存的就是"本地时间数值"，且系统未设置 TZ（localtime == gmtime），
 * 所以这里把同一组数值按 UTC 拆解后直接 settimeofday，date/日志才会与 RTC 一致。
 * 差 1 秒以内不动（GPS 每秒校时会造成无意义的时间抖动）。 */
static void sys_time_from_ttime(const TTime& t) {
	struct tm tm_buf;
	struct timeval tv, cur;
	time_t sec;

	memset(&tm_buf, 0, sizeof(tm_buf));
	tm_buf.tm_year = (int)t.nYear - 1900;
	tm_buf.tm_mon  = (int)t.nMonth - 1;
	tm_buf.tm_mday = (int)t.nDay;
	tm_buf.tm_hour = (int)t.nHour;
	tm_buf.tm_min  = (int)t.nMinute;
	tm_buf.tm_sec  = (int)t.nSecond;

	sec = timegm(&tm_buf);
	if (sec <= 0)
		return;

	gettimeofday(&cur, NULL);
	if (cur.tv_sec + 2 > sec && sec + 2 > cur.tv_sec)
		return;		/* 已经一致（或只差 1 秒），不必折腾 */

	tv.tv_sec = sec;
	tv.tv_usec = 0;
	if (settimeofday(&tv, NULL) != 0) {
		printf("settimeofday fail: %s\n", strerror(errno));
		return;
	}
	printf("[TIME] system clock %ld -> %ld (%+lds), from RTC set\n",
	       (long)cur.tv_sec, (long)sec, (long)(sec - cur.tv_sec));
}

bool RtcSetTime(const TTime& time) {
	bool ok;
	pthread_mutex_lock(&g_rtc_mutex);
	ok = RtcSetTimeInner(time);
	pthread_mutex_unlock(&g_rtc_mutex);
	if (ok)
		sys_time_from_ttime(time);	/* 硬件写成功才同步系统时间 */
	return ok;
}

/* 读 RTC 并对齐系统时间。
 * 为什么要周期调用：手机校时可能由 z-link 独立进程直接写 RTC（它的日志里有
 * `libzlink: phone_time_cb`），本进程的 phone_time_cb 未必被调用；只改 RtcSetTime
 * 覆盖不到这种路径，系统时间会一直停在开机默认值（现场 date 为 1970-01-01，
 * 而 GUI 读 RTC 显示正确）。调用方每 30 秒左右调一次即可。 */
bool SysTimeSyncFromRtc(void) {
	TTime t;
	memset(&t, 0, sizeof(t));
	if (!RtcGetTime(t))
		return false;
	/* RTC 未校时（断电丢时间/垃圾值）不同步，避免把系统时间拉更荒唐 */
	if (t.nYear < 2024 || t.nYear > 2100 || t.nMonth < 1 || t.nMonth > 12 ||
	    t.nDay < 1 || t.nDay > 31 || t.nHour > 23 || t.nMinute > 59 || t.nSecond > 59)
		return false;
	sys_time_from_ttime(t);
	return true;
}
