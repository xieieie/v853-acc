#include "stdafx.h"
#include "sysfs.h"
#include "sysarch.h"
#include "sysapi.h"
#include "board.h"
#include "sysdebug.h"
#include "Monitor.h"
#include "sysapi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#ifdef SYS_LINUX
#include <sys/un.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/types.h>
#include <linux/netlink.h>
#include <errno.h>
#include <comm_uart.h>
#include <DHCryptlib.h>
#endif
#include "MainThread.hpp"
#include "Timer.h"
#include "lvgl_main.h"
#include "app/log/log_sink.h"

#include "golbal_sys_para.hpp"

#include "bt_serial.h"
#include "tire/tire_manager.h"
#include <thread>

#ifdef ENABLE_CARPLAY
#include "zlink_client.h"
#include "link_touch_evdev.h"
#endif

void InitTarget(void) {
	InitDir();
	SysInit();
}



TThreadRet WdgThread(void* pvPara) {
	int iMonitorID;
	int i = 0;
	
	ClearWDG();
//	SyncTimer();

	if (i++ >= 10) {
		i = 0;

		iMonitorID = RunMonitor(); 
		if (iMonitorID < 0) {
			iMonitorID = -iMonitorID - 1;

			char name[128];
			GetMonitorName(iMonitorID, name);
			printf("monitor reset cpu: %s", name);
			Sleep(10000);
			ResetApp();
			while (1) {
				Sleep(1000);
			}
		}
	}
	Sleep(200);
	return THREAD_RET_OK;
}

int WdgThreadService(void) {

	NewThread(WdgThread, NULL, 2048*4, THREAD_PRIORITY_ABOVE_NORMAL);
	return 0;
}


#ifdef SYS_LINUX

int lil_is_file_exist(char *pth){
	if (!pth) {
		return -1;
	}
	if (access(pth, F_OK) == 0){
		return 0;
	}
	return -1;
}


void user_config_pwd_dir(void){
   	
	if (access("/opt/work/config", F_OK) != 0){
		system("mkdir /opt/work/config");  
	}
/*
	if (system("mount /dev/mmcblk0p1 /opt/work/config") != 0){
		system("mount /dev/mmcblk0p1 /opt/work/config"); 
	}
*/
	if (access("/opt/work/config/license", F_OK) != 0){
		system("mkdir /opt/work/config/license"); 
	}

}


#endif


extern int GuiAppService(int arg);
extern int MenuIfService(void);



#if defined(__cplusplus)||defined(c_plusplus)
extern "C"
{
#endif




#if defined(__cplusplus)||defined(c_plusplus)
}
#endif


void SysGpioInit(void){


}

void SysSetTp(int x, int y, int e, int ms) {

}

void MenuIfRefresh(void){

}



int g_ScreenWidth = 0;
int g_ScreenHeight = 0;

/* 2026-11-13 媒体库格式化 "## TF busy ... abort format" 修复。
 * 现象（恢复出厂后重启→进媒体库格式化）：umount /mnt/extsd 一直 EBUSY，日志 
 *   [TFCard] holder: pid=1165(gocsdk) /mnt/extsd/recorder/frontCamera/*.ts
 *   [TFCard] holder: pid=1186(z-link) / ...
 *   [TFCard] holder: pid=1250(udhcpc) ...
 * 根因：LvglService() 里录像已启动并 open 了 .ts，随后 MainThread 用 system()
 * fork+exec 启动 gocsdk / zlink.sh / wifi_funcs.sh（udhcpd/udhcpc/hostapd）等
 * 长驻子进程，这些 .ts fd 没打 FD_CLOEXEC 就被继承，子进程活着就一直持有，
 * 主进程 close_stale_mnt_fds() 也关不掉别人的 fd ⇒ 超级块引用永远不释放。
 * BSD 的 car_det.nb 也不能传给守护进程，否则 OTA unlink 后旧模型仍占用 APP 分区。
 * FD_CLOEXEC 仅作用于 exec，本进程的句柄不受影响。 */
static void mark_daemon_fds_cloexec(void)
{
    DIR *dir = opendir("/proc/self/fd");
    if (!dir)
        return;

    int self_fd = dirfd(dir);
    struct dirent *de;
    int n = 0, app = 0;
    const char app_dir[] = "/opt/work/app/carplay/";
    while ((de = readdir(dir))) {
        int fd = atoi(de->d_name);
        if (fd <= 2 || fd == self_fd)
            continue;
        char link_path[64];
        char target[256];
        snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", fd);
        ssize_t r = readlink(link_path, target, sizeof(target) - 1);
        if (r <= 0)
            continue;
        target[r] = '\0';
        bool is_app = strncmp(target, app_dir, sizeof(app_dir) - 1) == 0;
        if (is_app || strstr(target, "/mnt/extsd")) {
            int fl = fcntl(fd, F_GETFD);
            if (fl < 0 || (fl & FD_CLOEXEC))
                continue;
            if (fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0)
                perror("set daemon FD_CLOEXEC");
            else if (is_app) app++;
            else n++;
        }
    }
    closedir(dir);
    if (n)
        printf("[TFCard] mark CLOEXEC on %d extsd fd(s) before spawn\n", n);
    if (app)
        printf("[OTA] mark CLOEXEC on %d app fd(s) before spawn\n", app);
}

/* 长驻守护进程统一入口：先隔离 TF 和 APP 文件句柄，再启动子进程。 */
static void spawn_daemon(const char *cmd)
{
    mark_daemon_fds_cloexec();
    system(cmd);
}
/* ACC 恢复时沿用冷启动日志管道和 TF 句柄保护。 */
extern "C" int accStartWifi(void)
{
    mark_daemon_fds_cloexec();
    return system("sh /etc/init.d/wifi_funcs.sh start");
}

extern "C" int accStartGocSdk(void)
{
    mark_daemon_fds_cloexec();
    return log_sink_spawn("/opt/work/app/carplay/gocsdk", "bt");
}

TThreadRet MainThread(void* pvPara) {

	
// 	SysGpioInit();
// 	SysInitDebug();
// 	InitTarget();
		
// 	InitMonitor(); 
// 	int iMonitorID = ReqMonitor((char *) "main-thrd", 20);
// 	gsp.init();
	
// 	WdgThreadService();

// #ifdef SYS_LINUX
	// mpi_sys_init();
// 	user_config_pwd_dir();
// #endif

	// TimerService();
// #ifdef SYS_LINUX
	
// 	g_ScreenWidth = gsp.fb_width;
// 	g_ScreenHeight = gsp.fb_height;
// #else
// 	g_ScreenWidth = gsp.fb_width;
// 	g_ScreenHeight = gsp.fb_height;
// #endif	

// 	Sleep(3*1000);

	TTime time;
	memset(&time, 0, sizeof(time));
	/* 2026-10-14 修复：原来不检查 RtcGetTime 的返回值——一旦读取失败（如 /dev/rtc0 被瞬时占用
	 * 返回 EBUSY），time 全 0 会被判为"非法"，进而把 RTC 写成 2026-01-01，覆盖真实时间。
	 * 现在：读取失败就不碰 RTC（交给手机同步时间），只有"读成功但值越界"才写默认值。 */
	if (RtcGetTime(time) == false) {
		printf("MainThread: RtcGetTime fail, skip RTC default write\n");
	} else if (time.nYear < 2024 || time.nYear > 2100 || time.nMonth < 1 || time.nMonth > 12 || time.nDay < 1 || time.nDay > 31
			|| time.nHour > 23 || time.nMinute >= 60 || time.nSecond >= 60) {
		time.nYear = 2026;
		time.nMonth = 1;
		time.nDay = 1;
		time.nHour = 0;
		time.nMinute = 0;
		time.nSecond = 0;
		RtcSetTime(time);
	}
	LvglService(gsp.fb_width, gsp.fb_height);

	sleep(1);


    /* 2026-11-13：这两个是长驻进程，启动前给本进程已打开的 TF 句柄打 CLOEXEC，
     * 否则它们继承录像 .ts 句柄 → 媒体库格式化 umount 永远 EBUSY（见函数注释）。
     * 后台输出由 log_sink 分流到 /tmp/log/bt 和 /tmp/log/link。 */
#ifdef ENABLE_CARPLAY
	/* 2026-12-05：热点名必须在 hostapd 启动前写好，否则要先起 AP 再改名重启，
	 * 造成约 1 秒热点中断。这里只改 /etc/hostapd.conf（不启停 AP），
	 * 随后 wifi_funcs.sh 直接用新名字拉起 hostapd。 */
	zlink_prepare_wifi_name();
	/* 2026-12-09：信道/国家码同理必须在 wifi_funcs.sh 拉起 hostapd 前写好，
	 * 否则 /etc 被 OTA 重置后会退回默认信道。 */
	zlink_prepare_wifi_radio();
#endif
	spawn_daemon("sh /etc/init.d/wifi_funcs.sh start &");
		

    accStartGocSdk();
    mark_daemon_fds_cloexec();
    log_sink_spawn("sh /opt/work/app/carplay/carplaylib/zlink.sh", "link");

#ifdef ENABLE_CARPLAY
	carplay_link_touch_init();
#endif	



	sleep(3);

	tire_manager_init();
	/* 2026-10-28：gocsdk 与本进程共用 /dev/goc_serial，开机时 bt_serial 偶尔抢不到，
	 * 表现为之后所有 AT#CD/CA00/CA11 全部返回 -1（5.txt:342/343/373），CarPlay 因此周期性断开。
	 * 失败重试 5 次（每次间隔 1s）。 */
	{
		int serial_try;
		for (serial_try = 0; serial_try < 5; serial_try++) {
			if (bt_serial_init("/dev/goc_serial", 460800, on_bt_data, NULL) == 0)
				break;
			fprintf(stderr, "Failed to init serial (try %d/5)\n", serial_try + 1);
			sleep(1);
		}
	}


#ifdef ENABLE_CARPLAY
	{
		NewThread([](void*) -> TThreadRet {
			zlink_client_run();
			return (TThreadRet)0;
		}, NULL, 4096, THREAD_PRIORITY_NORMAL);
	}
#endif

	/* 2026-12-04：每 30 秒把系统时间对齐一次 RTC。
	 * 完全断电后 RTC 丢时间、GUI 读 RTC 显示正确，但系统时间（`date`、我们的
	 * 日志时间戳）需要有人显式 settimeofday 才会变；而手机校时可能由 z-link
	 * 独立进程直接写 RTC，本进程的 phone_time_cb 收不到。这里兜底跟随。
	 * （时间真的跳变时 log_sink 会落一行 WARN system time jumped，便于判读） */
	while (1) {
		static time_t last_sync;
		time_t now = ::time(NULL);	/* 本函数内有个 TTime time 变量，必须限定全局 */

		if (now - last_sync >= 30 || now < last_sync) {
			last_sync = now;
			SysTimeSyncFromRtc();
		}
		Sleep(5000);
	}
	Sleep(5000);
#ifdef SYS_LINUX
	system("umount -f /opt/usb/usb1");
	system("umount -l /opt/usb/usb1");
#endif


	// FreeMonitor(iMonitorID);
	return THREAD_RET_OK;
}
