#ifndef MPPWORKTHREAD_H__
#define MPPWORKTHREAD_H__

#include "stddef.h"
#include "lv_timer.h"
#include "bsd.h"
extern lv_timer_t *DVRstaTimer;

#define BSD_LV1_ALARM_AUDIO_FILE_PATH  "/opt/work/app/carplay/image_resources/bsd/alarm_level_1.wav"
#define BSD_LV2_ALARM_AUDIO_FILE_PATH  "/opt/work/app/carplay/image_resources/bsd/alarm_level_2.wav"
#define BSD_ALARM_AUDIO_VOLUME 100

/* 拍照快门音功能宏开关：1=开启，0=关闭（关闭时快门音相关代码不参与编译） */
#define DVR_SHUTTER_AUDIO_ENABLE       0

/* 拍照快门音：与 BSD 报警音共用 AO 通道，但走低优先级播放
 * （报警音在播时不抢占，避免截断安全提示音）。 */
#define DVR_SHUTTER_AUDIO_FILE_PATH    "/opt/work/app/carplay/image_resources/dvr/camera_shutter_sound.wav"
#define DVR_SHUTTER_AUDIO_VOLUME       100

typedef enum {
    SYS_STATE_NORMAL = 0,
    SYS_STATE_CANT_RECORDER,
} SysState;

typedef enum PREVIEW_MODE{
    PREVIEW_NONE = 0x0,
    PREVIEW_FRONT,
    PREVIEW_REAR,
    PREVIEW_FRONT_REAR,
}preview_mode;

typedef enum RECORDER_MODE{
    RECORDER_NONE = 0x0,
    RECORDER_NORMAL,
    RECORDER_URGENT,
}recorder_mode;//recorder mode

typedef enum{
    MPP_CMD_NONE,
    MPP_CMD_PREVIEW_ALL,          // PREVIRW -> PREVIEW_ALL
    MPP_CMD_PREVIEW_FRONT,        // F_PREVIRW -> PREVIEW_FRONT
    MPP_CMD_PREVIEW_REAR,         // R_PREVIRW -> PREVIEW_REAR
    MPP_CMD_STOP_PREVIEW,
    MPP_CMD_RECORDER_START,
    MPP_CMD_RECORDER_STOP,
    MPP_CMD_RECORDER_URGENT_START,
    MPP_CMD_RECORDER_SWITCH_TO_URGENT,
    MPP_CMD_RECORDER_SWITCH_TO_NORMAL,
    MPP_CMD_MUTE_TOGGLE,
    MPP_CMD_OVERLAY_TOGGLE,
    MPP_CMD_TAKE_PICTURE,         // TACKPIC -> TAKE_PICTURE
    MPP_CMD_EXIT_THREAD,          // 新增：用于退出工作线程
    MPP_CMD_TF_ER_FORMAT,
    MPP_CMD_BSD_ALARM_LV1,
    MPP_CMD_BSD_ALARM_LV2,
    MPP_CMD_BSD_ALARM_STOP,       /* 2026-11-09 报警解除：停止报警音 */
    MPP_CMD_CREATE_VICHN_RGN_ORL,
    MPP_CMD_VIIDURE_CREATE,
    MPP_CMD_STATEBAR_CREATE,
    MPP_CMD_ACC_STOP,
    MPP_CMD_ACC_START_RECORDING,
    MPP_CMD_WRITE_FAILED,
    MPP_CMD_COUNT, 
}mpp_work_fun;

typedef enum{
    STA_NOR_PREVIRW,
    STA_ER_PREVIRW,
    STA_NOR_STOP_PREVIRW,
    STA_ER_STOP_PREVIRW,
    STA_NOR_RECORDER,
    STA_ER_RECORDER,
    STA_NOR_STOP_RECORDER,
    STA_ER_STOP_RECORDER,
    STA_NOR_RECORDERURGENT,
    STA_ER_RECORDERURGENT,
    STA_NOR_STOP_RECORDERURGENT,
    STA_ER_STOP_RECORDERURGENT,
    STA_NOR_MUTE,
    STA_ER_MUTE,
    STA_NOR_OVERLAY,
    STA_ER_OVERLAY,
    STA_NOR_TACKPIC,
    STA_ER_TACKPIC,
    STA_ER_TFUMOUNT,
    STA_ER_NOTMEM,
    STA_NOR_FORMAT,
    STA_ER_FORMAT,
    STA_NOR_CREATE_VICHN_RGN_ORL,
    STA_ER_CREATE_VICHN_RGN_ORL,
    STA_ER_TF_WRITE,
}mpp_work_sta;
typedef void (*CommandHandler)(void);
extern CommandHandler g_commandHandlers[MPP_CMD_COUNT];


void enter_format_ui(void);
void exit_format_ui(void);
SysState get_ui_state();

void sendMppWorkCmd(mpp_work_fun cmd);
void mppReportWriteFailure(void);
int mppRequestAccStop(int ticket, int round);
int mppRequestAccRecord(int round);
bool mppSyncPending(void);
void sendMppWorkCmdAndData(mpp_work_fun cmd, int para, hz_rect *det, int data_size);
void sendMppWorkStaCmd(mpp_work_sta cmd);
/* 2026-11-09：同步隐藏前后路预览，返回时 hidePreview 已执行完成。 */
int mppHideAllPreviewsSync(void);

/* 2026-11-09 BSD 报警后视浮层（仅互联投屏期间使用）：
 * Show 会先停显投屏通道再全屏显示后视；Hide 收起后视并恢复投屏通道。
 * 2026-11-27 按报警方向决定布局（可重复调用，布局变化时原地重配）：
 *   layout=0 全屏后视（投屏停显）
 *   layout=1 后视左半 + 投屏右半（仅左侧来车）
 *   layout=2 后视右半 + 投屏左半（仅右侧来车）
 * 正后、任意双侧/三侧来车均用 0（全屏）。
 * 两者均幂等，可在 100ms 定时器里反复调用。 */
int mppBsdRearViewShow(int layout);
int mppBsdRearViewHide(void);
int createMppWorkThread(void);
void destoryMppWorkThread();
void recorder_status_timer(lv_timer_t *timer);
void clearRecorderStatu(void);
void *mpp_work_state_timer_cbk(lv_timer_t *timer);

preview_mode get_preview_mode();
recorder_mode get_recorder_mode();
int get_normal_recorder_time();
int get_urgent_recorder_time();
void set_normal_recorder_time(int data);
void set_urgent_recorder_time(int data);
int get_mic_switch(void);
void set_mic_switch(int data);
int get_time_mark_switch(void);
void set_time_mark_switch(int data);
int get_speed_unit(void);
void set_speed_unit(int data);
int get_speed_osd_switch(void);
void set_speed_osd_switch(int data);
int get_recorder_time(void);
int get_recorder_status(void);

void initConfig_StartCarema();
void initMppRtspService();
/* 2026-10-20 录风者按需启停：点击录风者启动 RTSP 推流，切到其它互联服务销毁 */
void destoryMppRtspService();

int setRearViChnRgn_OrlDisplayAttr(int OrlHandleIndex, int x, int y, unsigned int w, unsigned int h, bool show);
#endif
