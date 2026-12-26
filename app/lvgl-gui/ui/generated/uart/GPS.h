#ifndef GPS_H_
#define GPS_H_

#include "uart.h"
#include "pthread.h"
#include "Rtc2C.h"
#include "lv_timer.h"

#define DEBUG_PRINT_ENABLED 0

#if DEBUG_PRINT_ENABLED
    #define DEBUG_PRINTF(fmt, ...) printf("[GPS DEBUG] " fmt, ##__VA_ARGS__)
#else
    #define DEBUG_PRINTF(fmt, ...) do {} while(0)
#endif

#define ID_GGA  "GGA"   //全球定位系统固定数据
//$GPGGA,012743.000,2320.287514,N,11214.799042,E,1,20,0.66,30.9,M,0.0,M,,*6F
#define ID_GSA  "GSA"   //GNSS 总体卫星数据
//$GPGSA,A,3,10,12,18,25,192,193,197,,,,,,1.26,0.66,1.07,1*2E $BDGSA,A,3,201,203,206,208,209,216,219,221,222,226,236,238,1.26,0.66,1.07,4*0B
#define ID_GSV  "GSV"   //GNSS 详细的卫星数据
//$GPGSV,3,1,11,10,55,338,45,12,35,087,44,15,00,000,31,18,28,191,36*70 $BDGSV,4,1,14,201,47,122,37,202,00,000,36,203,65,189,41,206,72,240,40*6C
#define ID_RMC  "RMC"   //推荐的 GNSS 最小数据
 //$GNRMC,012743.000,A,2320.287514,N,11214.799042,E,0.039,0.00,141125,,,A*43
#define ID_ZDA  "ZDA"   //Date and time
//$GNZDA,012743.000,14,11,2025,00,00*4B

#define NMEA_MAX_LENGTH 128
#define BUFFER_SIZE 128
#define MAX_PRN 9




typedef struct {
    /* 定位状态 */
    int fix_status;           // 定位状态: 0=未定位, 1=已定位, 2=差分定位
    // int satellites_used;      // 使用卫星数
    int satellites_in_view;   // 可见卫星数
    // float hdop;               // 水平精度因子
    
    /* 位置信息 */
    double latitude;          // 纬度 (十进制度)
    double longitude;         // 经度 (十进制度)
    float altitude;           // 海拔高度 (米)
    
    /* 运动信息 */
    float speed_knots;        // 速度 (节)
    float speed_kmh;          // 速度 (km/h)
    float course;             // 航向/方位 (度)
    
    TTime time;
    

    int satellite_prn[MAX_PRN];    // 卫星PRN号
    int satellite_elevation[MAX_PRN];  // 仰角
    int satellite_azimuth[MAX_PRN];    // 方位角
    int satellite_snr[MAX_PRN];     // 信噪比
} GPSData;

typedef enum{
    GPS_ONLINE,
    GPS_OFFLINE,
}GPS_STATUS;


void createGpsThread(void);
void destoryGpsThead(void);
int get_gps_fix_status(void);
int get_gps_satellites_in_view(void);
double get_gps_latitude(void);
double get_gps_longitude(void);
float get_gps_altitude(void);
float get_gps_speed_kmh(void);
float get_gps_course(void);
char *get_gps_course_unit(float val);
TTime get_gps_time(void);
int *get_gps_satellite_prn(void);
int *get_gps_satellite_snr(void);
void gps_monitor_timer_cb(lv_timer_t *timer);
#endif