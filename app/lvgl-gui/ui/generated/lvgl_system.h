#ifndef SYSTEM_H
#define SYSTEM_H
#ifdef __cplusplus
extern "C" {
#endif  

#include "i18n.h"
#include "mppCreateFun.h"
#include "mpp_comPara.h"
#include "ComStruct.h"

#define DEVICE_MODEL    "L310"
#define DEVICE_SERIAL_NUMBER    "V853-20260821_DVR"  
#define APP_VERSION "V853DVR-20261225-V50"
#define HARDWARE_VERSION    "MOTO_V853_V0.4"  
#define HARDWARE_VERSION_NWE    "MOTO_V853_V1.0"
#define DVR_SET_SOFTWARE_VERSION    "v1.1.1"

/* 2026-11-20：时区改为分钟精度（半小时制），范围 -12:00 ~ +12:00，步进 30 分钟。
 * 设置页 roller、GPS 写 RTC 的换算统一使用这组宏，避免两处各自算错。 */
#define TIME_ZONE_MIN_OFFSET    (-12 * 60)
#define TIME_ZONE_MAX_OFFSET    ( 12 * 60)
#define TIME_ZONE_STEP_MIN      (30)
#define TIME_ZONE_OPTION_CNT    ((TIME_ZONE_MAX_OFFSET - TIME_ZONE_MIN_OFFSET) / TIME_ZONE_STEP_MIN + 1)

extern const char* app_language[];

typedef enum THEME_MODE{
    THEME_DAY = 0x0,
    THEME_DARK,
    THEME_AUTO,
    THEME_NONO,
}THEME_MODE;

typedef enum SPLITSCREEN_DISP{
    DISPLAY_NORMAL,
    DISPLAY_FRONT,
    DISPLAY_REAR,
    DISPLAY_FRONT_REAR,
}SPLITSCREEN_DISP;

typedef enum RECORDER_TIME{
    RECORDER_1 = 1*60,
    RECORDER_3 = 3*60,
    RECORDER_5 = 5*60,
}recorder_time;//recording time

//不支持  缩放 和 编码前图像处理   同时启用
typedef enum RECORDER_RESOLUTION{
    RECORDER_480P = 0x0,
    RECORDER_720P,
    RECORDER_1080P,
}recorder_resolution;//recorder resolution

typedef enum SCREENSAVETIME{
    T_10S = 10,
    T_30S = 30,
    T_1MIN = 60,
    T_5MIN = 5*60,
    T_10MIN = 10*60,
    T_30MIN = 30*60,
}SCREENSAVETIME;

typedef struct SET_AGINGMODE{
    bool memInfoSW;
    bool netBandWidth;
    bool touchPointSW;
    bool screenSaveSw;
    SCREENSAVETIME screenSaveTime;
    bool scrennShotSW;
}SET_AGINGMODE;

typedef struct
{
    bool powerOnRecorder;
    recorder_time recorderTime;
    recorder_time recorderUrgentTime;
    bool SoundRecorder;
    bool rearCameraImage;
    bool SpeedMark;
    bool TimeMark;
    bool SpeedUnit;
    bool SpeedOsd;      /* 速度水印（视频水印里叠加车速行），与 App 协议 speed_osd 同源 */
    SPLITSCREEN_DISP splitScreenDisp;
}DVR_SET_T;

typedef struct 
{
    bool BSD_switch;
    bool BSD_draw_switch;
    bool BSD_alarm_switch;
    bool BSD_rear_view_switch;
}BSD_SET_T;

typedef enum {
    LINK_TYPE_UNKOW = 0x0,
    LINK_TYPE_AIRPLAY = 0x1,
    LINK_TYPE_CARPLAY = 0x2,
    LINK_TYPE_ANDROIDAUTO = 0x3,
    LINK_TYPE_ANDROIDLINK = 0x4,
    LINK_TYPE_CARLIFE = 0x5,
    LINK_TYPE_DLNA = 0x6,
    LINK_TYPE_HICAR = 0x7,
    LINK_TYPE_CARLINK = 0x8,
    LINK_TYPE_END
}LinkType;

typedef struct{
    LinkType linktype;  //car link type
    int eventtype;//
    bool carTripSwitch; //false: close; true:open;
    bool pressureUnit; //false:bar ture:psi
    bool tempUnit;  //false:°C ture：°F
    int tempMax;
    int fTemp;
    int bTemp;
    float pressureMax;
    float pressureMin;
    float fPressure;
    float bPressure;
    int backlight;
    int sys_volume;
    THEME_MODE themeMode;
    language_t current_language;
    bool resetFactory; 
    bool lockScreenFlag;

    /* 2026-11-20：时区以“分钟”为单位，支持半小时制（-720 ~ +720）。
     * 旧版本按整小时存于键 "timeZone"，启动时迁移到 "timeZoneMin"。 */
    int timeZoneMin;

    DVR_SET_T dvr_dev_set;
    SET_AGINGMODE agingMode;

    BSD_SET_T bsd_set;

}sys_data;

sys_data g_sys_Data;


#ifdef __cplusplus
}
#endif
#endif
