#ifndef STATEBARMONITOR_H__
#define STATEBARMONITOR_H__
#include "tmessage.h"
#include "lv_timer.h"
typedef enum{
    STA_NONE,
    STA_BT_CONNECT,
    STA_BT_NOTCONNECT,
    STA_WIFI_CONNECT,
    STA_WIFI_NOTCONNECT,
    STA_TF_MOUNT,
    STA_TF_UMOUNT,
    STA_CARPLAY_CONNECT,
    STA_CARPLAY_NOTCONNECT,
    STA_ANDROIDAUTO_CONNECT,
    STA_ANDROIDAUTO_NOTCONNECT,
    STA_GPS_ENABLE,
    STA_GPS_DISENABLE,
    STA_F_CAMERA_CONNECT,
    STA_R_CAMERA_CONNECT,
    STA_ALL_CAMERA_CONNECT,
    STA_CAMERA_NOTCONNECT,
    STA_F_CAMERA_INSERT,    /* 前摄插入（上升沿） */
    STA_R_CAMERA_INSERT,    /* 后摄插入（上升沿） */
    STA_F_CAMERA_REMOVE,    /* 前摄拔出（下降沿） */
    STA_R_CAMERA_REMOVE,    /* 后摄拔出（下降沿） */
    STA_EXIT,
}state_bar_event;

/* 文件系统类型 */
typedef enum {
    FS_UNKNOWN = 0,
    FS_VFAT,
    FS_EXFAT,
    FS_EXT4,
    FS_RAW,          // 有分区表但无已知 FS
    FS_ERR_OPEN,     // 设备打不开
} fs_type_t;

extern message_queue_t staMsgQueue;
int createStateBarMonitor(void);
void destoryStaBarMonitor(void);
void state_bar_monitor_timer_cb(lv_timer_t *timer);

void formatSuccessWindow();
void formatFailWindow();
fs_type_t detect_tf_fs(void);
#endif