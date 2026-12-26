
#include <stdio.h>
#include "../ui_async.h"
#include <stdbool.h>
#include <time.h>
#include "GPS.h"
#include "wchar.h"
#include "gui_guider.h"
#include "common.h"
#include "stdlib.h"
#include <math.h>
#include <stdatomic.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
static pthread_t GpsPthreadId;
static int gpsFd = -1;
static atomic_bool threadFlag = ATOMIC_VAR_INIT(false);

/* 定位状态定义 (根据规格书 Table 2 & Table 5) */
const char* fix_status_desc[] = {
    "Fix not available",  // 0
    "GNSS fix",           // 1 (2D/3D)
    "Differential GNSS fix" // 2
};

/* 模式定义 (根据规格书 Table 4) */
const char* mode1_desc[] = {
    "Manual",   // M
    "Automatic" // A
};

/* 系统ID定义 (根据规格书 5.1.2 GSA部分) */
const char* system_id_desc[] = {
    "",
    "GPS",  // 1
    "",
    "",
    "BeiDou" // 4
};

typedef enum{
    N,
    NE,
    E,
    SE,
    S,
    SW,
    W,
    NW,
}COURSE_UNIT;//(±22.5°)

static char *courseUnit[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};

static int verify_nmea_checksum(const char *nmea_str);
static void parse_gga(const char *gga_str);
static void parse_rmc(const char *rmc_str);
static void parse_gsa(const char *gsa_str);
static void parse_gsv(const char *gsv_str);
static void parse_general_nmea(const char *nmea_str);
static void process_nmea_sentence(const char *nmea_str);
static int process_serial_data(int fd);

/* 车速合法上限：公路车机不可能超过该值，超出即视为模组异常样本 */
#define GPS_SPEED_MAX_KMH   400.0f

/* 全局GPS数据实例 */
static GPSData g_current_gps_data;
static pthread_mutex_t g_gps_mutex;  // 用于线程同步

/* RMC 数据状态（A=有效）；未定位或语句无效时为 false */
static bool gps_rmc_valid = false;

static bool gps_get_rmc_valid(void)
{
    pthread_mutex_lock(&g_gps_mutex);
    bool valid = gps_rmc_valid;
    pthread_mutex_unlock(&g_gps_mutex);
    return valid;
}

extern void update_chart_prn(GPSData data);

static time_t last_gps_time = 0;
static GPS_STATUS gps_state;

/* 每次解析到合法 NMEA 调用 */
static void gps_nmea_parsed_ok(void)
{
    last_gps_time = time(NULL);
    gps_state = GPS_ONLINE;
}
static void clear_gps_info(void) {
    pthread_mutex_lock(&g_gps_mutex);
    memset(&g_current_gps_data, 0, sizeof(GPSData));
    gps_rmc_valid = false;
    pthread_mutex_unlock(&g_gps_mutex);
}
/* 定时（1s）检测 */
void gps_hotplug_check(void)
{
    if (time(NULL) - last_gps_time > 5) {
        if (gps_state != GPS_OFFLINE) {
            printf("GPS removed / lost\n");
            gps_state = GPS_OFFLINE;
            /* 清 GPS 时间 / UI / 状态 */
            clear_gps_info();
        }
    } else {
        gps_state = GPS_ONLINE;
    }
}

/* 验证NMEA语句的校验和 (规格书5.1.1节提到校验和) */
static int verify_nmea_checksum(const char *nmea_str) {
    int i = 1; /* 跳过开头的'$' */
    uint8_t checksum = 0;
    char checksum_str[3] = {0};
    int checksum_val = 0;
    
    if (nmea_str[0] != '$') {
        return 0; /* 无效的NMEA语句 */
    }
    
    /* 计算校验和 (从'$'后到'*'前的所有字符异或) */
    while (nmea_str[i] != '\0' && nmea_str[i] != '*') {
        checksum ^= nmea_str[i];
        i++;
    }
    
    if (nmea_str[i] != '*') {
        return 0; /* 没有找到校验和分隔符 */
    }
    
    /* 获取语句中的校验和值 (16进制) */
    if (nmea_str[i+1] != '\0' && nmea_str[i+2] != '\0') {
        checksum_str[0] = nmea_str[i+1];
        checksum_str[1] = nmea_str[i+2];
        sscanf(checksum_str, "%2x", &checksum_val);
    } else {
        return 0; /* 校验和字段不完整 */
    }
    
    return (checksum == checksum_val);
}

/* 解析GGA数据 (Global positioning system fixed data) - 规格书5.1.1节 */
static void parse_gga(const char *gga_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *saveptr = NULL;
    char *token;
    int field_count = 0;
    
    /* 复制字符串以免破坏原数据 */
    strncpy(nmea_copy, gga_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    DEBUG_PRINTF("\n=== GGA 定位数据 ===\n");
    
    /* 分割逗号分隔的字段 */
    token = strtok_r(nmea_copy, ",", &saveptr);
    
    while (token != NULL && field_count < 15) {
        field_count++;
        
        switch (field_count) {
            case 1: /* Message ID */
                DEBUG_PRINTF("消息类型: %s\n", token);
                break;
                
            case 2: /* UTC时间 (hhmmss.sss) */
                if (strlen(token) >= 6) {
                    char hour[3] = {0}, min[3] = {0}, sec[10] = {0};
                    strncpy(hour, token, 2);
                    strncpy(min, token+2, 2);
                    strncpy(sec, token+4, 6);
                    DEBUG_PRINTF("UTC时间: %s:%s:%s\n", hour, min, sec);
                }
                break;
                
            case 3: /* 纬度 (ddmm.mmmmm) */
                if (strlen(token) > 2 && token[0] != '\0') {
                    char deg[3] = {0};
                    char min[10] = {0};
                    strncpy(deg, token, 2);
                    strncpy(min, token+2, strlen(token)-2);
                    pthread_mutex_lock(&g_gps_mutex);
                    double deg1 = atof(deg);
                    double min1 = atof(min);
                    g_current_gps_data.latitude = deg1 + min1/60;
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("纬度: %s度 %s分", deg, min);
                }
                break;
                
            case 4: /* 北/南指示符 */
                if (token[0] == 'N') DEBUG_PRINTF(" 北纬\n");
                else if (token[0] == 'S') DEBUG_PRINTF(" 南纬\n");
                else DEBUG_PRINTF("\n");
                break;
                
            case 5: /* 经度 (dddmm.mmmmm) */
                if (strlen(token) > 3 && token[0] != '\0') {
                    char deg[4] = {0};
                    char min[10] = {0};
                    strncpy(deg, token, 3);
                    strncpy(min, token+3, strlen(token)-3);
                    pthread_mutex_lock(&g_gps_mutex);
                    double deg1 = atof(deg);
                    double min1 = atof(min);
                    g_current_gps_data.longitude = deg1 + min1/60;
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("经度: %s度 %s分", deg, min);
                }
                break;
                
            case 6: /* 东/西指示符 */
                if (token[0] == 'E') DEBUG_PRINTF(" 东经\n");
                else if (token[0] == 'W') DEBUG_PRINTF(" 西经\n");
                else DEBUG_PRINTF("\n");
                break;
                
            case 7: /* 定位状态 (规格书 Table 2) */
                {
                    int fix_quality = atoi(token);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.fix_status = (fix_quality > 0) ? 1 : 0;
                    pthread_mutex_unlock(&g_gps_mutex);
                    if (fix_quality >= 0 && fix_quality <= 2) {
                        DEBUG_PRINTF("定位状态: %d (%s)\n", fix_quality, fix_status_desc[fix_quality]);
                    } else if (fix_quality == 4 || fix_quality == 5) {
                        DEBUG_PRINTF("定位状态: %d (RTK Fixed/Float)\n", fix_quality);
                    } else {
                        DEBUG_PRINTF("定位状态: %d\n", fix_quality);
                    }
                }
                break;
                
            case 8: /* 使用的卫星数量 */
                DEBUG_PRINTF("使用卫星数: %s\n", token);
                break;
                
            case 9: /* HDOP (水平精度因子) */
                DEBUG_PRINTF("HDOP: %s 米\n", token);
                break;
                
            case 10: /* 海拔高度 (天线海拔) */
                pthread_mutex_lock(&g_gps_mutex);
                g_current_gps_data.altitude = atoi(token);
                pthread_mutex_unlock(&g_gps_mutex);
                DEBUG_PRINTF("海拔高度: %s 米\n", token);
                break;
                
            case 12: /* 大地水准面高 */
                if (token[0] != '\0')
                    DEBUG_PRINTF("大地水准面高: %s 米\n", token);
                break;
                
            case 14: /* 差分龄期 */
                if (token[0] != '\0')
                    DEBUG_PRINTF("差分数据龄期: %s 秒\n", token);
                break;
                
            case 15: /* 差分基站ID */
                if (token[0] != '\0' && strstr(token, "*") == NULL)
                    DEBUG_PRINTF("差分基站ID: %s\n", token);
                break;
        }
        
        token = strtok_r(NULL, ",", &saveptr);
    }
    DEBUG_PRINTF("===================\n");
}
/* 严格解析无符号浮点字段：整段必须是合法数字，且结果有限、在 [0, max] 内。
 * 返回 0 表示样本非法（解析失败 / 非数字 / 非有限 / 越界），调用方应丢弃该帧。 */
static int parse_speed_field(const char *token, float *out_kmh)
{
    char *endp = NULL;
    float knots, kmh;

    if (token == NULL || token[0] == '\0') return 0;

    knots = strtof(token, &endp);
    if (endp == token) return 0;   /* 完全不是数字 */
    if (*endp != '\0') return 0;   /* 尾部有非法字符 */

    kmh = knots * 1.852f;
    if (!isfinite(kmh)) return 0;
    if (kmh < 0.0f || kmh > GPS_SPEED_MAX_KMH) return 0;

    if (kmh < 5.0f) kmh = 0.0f;    /* 保留原有低速归零策略 */

    *out_kmh = kmh;
    return 1;
}

#if 0
/* 解析RMC数据 (Recommended Minimum Specific GNSS Data) - 规 格书5.1.4节 */
static void parse_rmc(const char *rmc_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *saveptr = NULL;
    char *token;
    int field_count = 0;
    
    strncpy(nmea_copy, rmc_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    DEBUG_PRINTF("\n=== RMC 推荐最小定位数据 ===\n");
    
    token = strtok_r(nmea_copy, ",", &saveptr);
    
    while (token != NULL && field_count < 12) {
        field_count++;
        
        switch (field_count) {
            case 1: /* Message ID */
                DEBUG_PRINTF("消息类型: %s\n", token);
                break;
                
            case 2: /* UTC时间 */
                if (strlen(token) >= 6) {
                    char hour[3] = {0}, min[3] = {0}, sec[3] = {0};
                    strncpy(hour, token, 2);
                    strncpy(min, token+2, 2);
                    strncpy(sec, token+4, 2);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.time.nHour = atoi(hour);             
                    g_current_gps_data.time.nMinute = atoi(min);
                    g_current_gps_data.time.nSecond = atoi(sec);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("UTC时间: %s:%s:%s\n", hour, min, sec);
                }
                break;
                
            case 3: /* 状态 A=有效, V=无效 */
                DEBUG_PRINTF("数据状态: %s\n", (token[0] == 'A') ? "有效" : "无效");
                break;
                
            case 4: /* 纬度 */
                if (strlen(token) > 0 && token[0] != '\0') {
                    DEBUG_PRINTF("纬度: %s", token);
                }
                break;
                
            case 5: /* 北/南指示符 */
                if (token[0] == 'N') DEBUG_PRINTF(" 北纬\n");
                else if (token[0] == 'S') DEBUG_PRINTF(" 南纬\n");
                else DEBUG_PRINTF("\n");
                break;
                
            case 6: /* 经度 */
                if (strlen(token) > 0 && token[0] != '\0') {
                    DEBUG_PRINTF("经度: %s", token);
                }
                break;
                
            case 7: /* 东/西指示符 */
                if (token[0] == 'E') DEBUG_PRINTF(" 东经\n");
                else if (token[0] == 'W') DEBUG_PRINTF(" 西经\n");
                else DEBUG_PRINTF("\n");
                break;
                
            case 8: /* 对地速度 (节) */
                if (token[0] != '\0') {
                    float speed_knots = atof(token);
                    float speed_kmh = speed_knots * 1.852;
                    if(speed_kmh < (float)5) speed_kmh = 0;
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.speed_kmh = speed_kmh;
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("对地速度: %.3f 节 (约 %.2f km/h)\n", speed_knots, speed_kmh);
                }
                break;
                
            case 9: /* 对地航向 (度) */
                if (token[0] != '\0'){
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.course = atof(token);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("对地航向: %s 度\n", token);
                }
                break;
                
            case 10: /* UTC日期 (DDMMYY) */
                if (strlen(token) == 6) {
                    char day[3] = {0}, month[3] = {0}, year[5] = {0};
                    strncpy(day, token, 2);
                    strncpy(month, token+2, 2);
                    strncpy(year, token+4, 2);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.time.nYear = atoi(year)+2000;
                    g_current_gps_data.time.nMonth = atoi(month);
                    g_current_gps_data.time.nDay = atoi(day);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("UTC日期: %s年%s月%s日\n", year, month, day);
                }
                break;
                
            case 12: /* 模式指示 */
                if (token[0] != '\0' && strstr(token, "*") == NULL) {
                    DEBUG_PRINTF("模式指示: %s\n", token);
                }
                break;
        }
        
        token = strtok_r(NULL, ",", &saveptr);
    }

    DEBUG_PRINTF("============================\n");
}
#else
static void parse_rmc(const char *rmc_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *token;
    char *saveptr;
    int field_count = 0;
    
    strncpy(nmea_copy, rmc_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    saveptr = nmea_copy;
    
    while ((token = strsep(&saveptr, ",")) != NULL && field_count < 13) {
        field_count++;
        
        switch (field_count) {
            case 1: /* $GNRMC */
                DEBUG_PRINTF("消息类型: %s\n", token);
                break;
            case 2: /* UTC时间 */
                if (strlen(token) >= 6) {
                    char hour[3] = {0}, min[3] = {0}, sec[3] = {0};
                    strncpy(hour, token, 2);
                    strncpy(min, token+2, 2);
                    strncpy(sec, token+4, 2);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.time.nHour = atoi(hour);             
                    g_current_gps_data.time.nMinute = atoi(min);
                    g_current_gps_data.time.nSecond = atoi(sec);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("UTC时间: %s:%s:%s\n", hour, min, sec);
                }
                break;
                
            case 3: /* 状态：A=有效, V=无效 */
                pthread_mutex_lock(&g_gps_mutex);
                gps_rmc_valid = (token[0] == 'A');
                pthread_mutex_unlock(&g_gps_mutex);
                DEBUG_PRINTF("数据状态: %s\n", (token[0] == 'A') ? "有效" : "无效");
                break;
                
            case 4: /* 纬度 */
                if (strlen(token) > 0 && token[0] != '\0') {
                    DEBUG_PRINTF("纬度: %s", token);
                }
                break;
                
            case 5: /* N/S */
                if (token[0] == 'N') DEBUG_PRINTF(" 北纬\n");
                else if (token[0] == 'S') DEBUG_PRINTF(" 南纬\n");
                else DEBUG_PRINTF("\n");
                break;
            case 6: /* 经度 */
                if (strlen(token) > 0 && token[0] != '\0') {
                    DEBUG_PRINTF("经度: %s", token);
                }
                break;
            case 7: /* E/W */
                if (token[0] == 'E') DEBUG_PRINTF(" 东经\n");
                else if (token[0] == 'W') DEBUG_PRINTF(" 西经\n");
                else DEBUG_PRINTF("\n");
                break;
            case 8: /* 速度（节） */
                if (token[0] != '\0') {
                    float speed_kmh = 0.0f;

                    /* RMC 状态为 V（无效）时，本帧速度不可信，保持上一次有效值 */
                    pthread_mutex_lock(&g_gps_mutex);
                    bool rmc_ok = gps_rmc_valid;
                    pthread_mutex_unlock(&g_gps_mutex);

                    if (!rmc_ok) {
                        DEBUG_PRINTF("[GPS] RMC 无效，忽略速度字段: %s\n", token);
                        break;
                    }

                    if (!parse_speed_field(token, &speed_kmh)) {
                        DEBUG_PRINTF("[GPS] 速度异常样本丢弃: %s 节\n", token);
                        break;
                    }

                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.speed_kmh = speed_kmh;
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("对地速度: %s 节 -> %.1f km/h\n", token, speed_kmh);
                }
                break;
            case 9: /* 航向 */
                if (token[0] != '\0'){
                    float course = atof(token);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.course = atof(token);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("对地航向: %s 度,%f\n", token, course);
                }
                break;
            case 10: /* 日期 */
                if (strlen(token) == 6) {
                    char day[3] = {0}, month[3] = {0}, year[5] = {0};
                    strncpy(day, token, 2);
                    strncpy(month, token+2, 2);
                    strncpy(year, token+4, 2);
                    pthread_mutex_lock(&g_gps_mutex);
                    g_current_gps_data.time.nYear = atoi(year)+2000;
                    g_current_gps_data.time.nMonth = atoi(month);
                    g_current_gps_data.time.nDay = atoi(day);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("UTC日期: %s年%s月%s日\n", year, month, day);
                    DEBUG_PRINTF("UTC日期: %d年%d月%d日\n", atoi(year)+2000, atoi(month), atoi(day));
                }
                break;
            case 11: 
            case 12: 
            case 13: /* 模式指示 */
                if (token[0] != '\0' && strstr(token, "*") == NULL) {
                    DEBUG_PRINTF("模式指示: %s\n", token);
                }
                break;
        }
    }
}
#endif
/* 解析GSA数据 (GNSS DOP and Active Satellites) - 规格书5.1.2节 */
static void parse_gsa(const char *gsa_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *saveptr = NULL;
    char *token;
    int field_count = 0;
    int satellite_count = 0;
    
    strncpy(nmea_copy, gsa_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    DEBUG_PRINTF("\n=== GSA 可用卫星与精度因子 ===\n");
    
    token = strtok_r(nmea_copy, ",", &saveptr);
    
    while (token != NULL && field_count < 18) {
        field_count++;
        
        switch (field_count) {
            case 1: /* Message ID */
                DEBUG_PRINTF("消息类型: %s", token);
                if (strstr(token, "GPGSA")) DEBUG_PRINTF(" (GPS)\n");
                else if (strstr(token, "BDGSA")) DEBUG_PRINTF(" (BeiDou)\n");
                else if (strstr(token, "GNGSA")) DEBUG_PRINTF(" (GNSS)\n");
                else DEBUG_PRINTF("\n");
                break;
                
            case 2: /* Mode 1 */
                if (token[0] == 'M') DEBUG_PRINTF("模式1: M (手动)\n");
                else if (token[0] == 'A') DEBUG_PRINTF("模式1: A (自动)\n");
                break;
                
            case 3: /* Mode 2 */
                {
                    int mode2 = atoi(token);
                    if (mode2 == 1) DEBUG_PRINTF("模式2: 1 (无定位)\n");
                    else if (mode2 == 2) DEBUG_PRINTF("模式2: 2 (2D定位)\n");
                    else if (mode2 == 3) DEBUG_PRINTF("模式2: 3 (3D定位)\n");
                    else DEBUG_PRINTF("模式2: %d\n", mode2);
                }
                break;
                
            // case 4: /* 卫星PRN号 (通道1) */
            //     if (token[0] != '\0') {
            //         DEBUG_PRINTF("使用卫星PRN: ");
            //     }
            //     /* 继续后续字段... */
            //     break;
                
            case 4: /* 卫星PRN号 (通道1-12) */
            case 5:
            case 6:
            case 7:
            case 8:
            case 9:
            case 10:
            case 11:
            case 12:
            case 13:
            case 14:
            case 15:
                if (token[0] != '\0' && strlen(token) > 0) {
                    satellite_count++;
                    DEBUG_PRINTF("%s ", token);
                    if (satellite_count == 12) DEBUG_PRINTF("\n");
                }
                break;
                
            case 16: /* PDOP (位置精度因子) */
                DEBUG_PRINTF("PDOP: %s\n", token);
                break;
                
            case 17: /* HDOP (水平精度因子) */
                DEBUG_PRINTF("HDOP: %s\n", token);
                break;
                
            case 18: /* VDOP (垂直精度因子) */
                if (token[0] != '\0') {
                    char *checksum_pos = strchr(token, '*');
                    if (checksum_pos) {
                        *checksum_pos = '\0';
                    }
                    DEBUG_PRINTF("VDOP: %s\n", token);
                }
                break;
        }
        
        token = strtok_r(NULL, ",", &saveptr);
    }
    DEBUG_PRINTF("使用卫星数: %d 颗\n", satellite_count);
    DEBUG_PRINTF("============================\n");
}

/* 解析GSV数据 (GNSS Satellites in View) - 规格书5.1.3节 */
/*
static void parse_gsv(const char *gsv_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *saveptr = NULL;
    char *token;
    int field_count = 0;
    int total_msgs = 0, msg_num = 0, sats_in_view = 0;
    int sat_num = 0;
    int index = 0;
    strncpy(nmea_copy, gsv_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    token = strtok_r(nmea_copy, ",", &saveptr);
    
    while (token != NULL && field_count < 20) {
        field_count++;
        
        switch (field_count) {
            case 1: // Message ID
                if (strstr(token, "GPGSV")) DEBUG_PRINTF("\n[GPS] ");
                else if (strstr(token, "BDGSV")) DEBUG_PRINTF("\n[BeiDou] ");
                else if (strstr(token, "GLGSV")) DEBUG_PRINTF("\n[GLONASS] ");
                else DEBUG_PRINTF("\n[GNSS] ");
                DEBUG_PRINTF("GSV 可见卫星信息\n");
                break;
                
            case 2: // 总消息数 
                total_msgs = atoi(token);
                DEBUG_PRINTF("总消息数: %d\n", total_msgs);
                break;
                
            case 3: // 当前消息序号
                msg_num = atoi(token);
                DEBUG_PRINTF("当前消息: %d/%d\n", msg_num, total_msgs);
                break;
                
            case 4: // 可见卫星总数 
                sats_in_view = atoi(token);
                pthread_mutex_lock(&g_gps_mutex);
                g_current_gps_data.satellites_in_view = sats_in_view;
                pthread_mutex_unlock(&g_gps_mutex);
                DEBUG_PRINTF("可见卫星总数: %d\n", sats_in_view);
                break;
                
            case 5: //卫星1 PRN号 
            case 9: // 卫星2 PRN号 
            case 13: // 卫星3 PRN号 
            case 17: // 卫星4 PRN号 
                if (token[0] != '\0' && strlen(token) > 0) {
                    if(strstr(token, '*') != NULL) break;
                    sat_num = (field_count - 1) / 4;
                    pthread_mutex_lock(&g_gps_mutex);
                    index = ((msg_num - 1)* 4) + sat_num - 1;
                    if(index < 9) g_current_gps_data.satellite_prn[index] = atoi(token);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("卫星%d - PRN: %s, ", sat_num, token);
                }
                break;
                
            case 6: // 卫星1 仰角 
            case 10: // 卫星2 仰角 
            case 14: // 卫星3 仰角 
            case 18: // 卫星4 仰角 
                if (token[0] != '\0' && strlen(token) > 0) {
                    pthread_mutex_lock(&g_gps_mutex);
                    if(index < 9) g_current_gps_data.satellite_elevation[index] = atoi(token);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("仰角: %s°, ", token);
                }
                break;
                
            case 7: // 卫星1 方位角 
            case 11: // 卫星2 方位角 
            case 15: // 卫星3 方位角 
            case 19: // 卫星4 方位角 
                if (token[0] != '\0' && strlen(token) > 0) {
                    pthread_mutex_lock(&g_gps_mutex);
                    if(index < 9) g_current_gps_data.satellite_azimuth[index] = atoi(token);
                    pthread_mutex_unlock(&g_gps_mutex);
                    DEBUG_PRINTF("方位角: %s°, ", token);
                }
                break;
                
            case 8: // 卫星1 信噪比 
            case 12: // 卫星2 信噪比 
            case 16: // 卫星3 信噪比 
            case 20: // 卫星4 信噪比 
                if (token[0] != '\0') {
                    char *checksum_pos = strchr(token, '*');
                    if (checksum_pos) {
                        *checksum_pos = '\0';
                    }
                    pthread_mutex_lock(&g_gps_mutex);
                    if(index < 9) g_current_gps_data.satellite_snr[index] = atoi(token);
                    printf("---%d--%d-----\n", index, g_current_gps_data.satellite_snr[index]);
                    pthread_mutex_unlock(&g_gps_mutex);
                    printf("SNR: %s dB-Hz\n", token);
                }
                break;
        }
        
        token = strtok_r(NULL, ",", &saveptr);
    }
}
*/
static void parse_gsv(const char *gsv_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    char *saveptr = NULL;
    char *token;
    int field_count = 0;
    int total_msgs = 0, msg_num = 0, sats_in_view = 0;
    
    strncpy(nmea_copy, gsv_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    token = strtok_r(nmea_copy, ",", &saveptr);
    
    while (token != NULL && field_count < 20) {
        field_count++;
        
        switch (field_count) {
            case 1: /* Message ID */
                if (strstr(token, "GPGSV")) DEBUG_PRINTF("\n[GPS] ");
                else if (strstr(token, "BDGSV")) DEBUG_PRINTF("\n[BeiDou] ");
                else if (strstr(token, "GLGSV")) DEBUG_PRINTF("\n[GLONASS] ");
                else DEBUG_PRINTF("\n[GNSS] ");
                DEBUG_PRINTF("GSV 可见卫星信息\n");
                break;
                
            case 2: /* 总消息数 */
                total_msgs = atoi(token);
                DEBUG_PRINTF("总消息数: %d\n", total_msgs);
                break;
                
            case 3: /* 当前消息序号 */
                msg_num = atoi(token);
                DEBUG_PRINTF("当前消息: %d/%d\n", msg_num, total_msgs);
                break;
                
            case 4: /* 可见卫星总数 */
                sats_in_view = atoi(token);
                pthread_mutex_lock(&g_gps_mutex);
                g_current_gps_data.satellites_in_view = sats_in_view;
                pthread_mutex_unlock(&g_gps_mutex);
                DEBUG_PRINTF("可见卫星总数: %d\n", sats_in_view);
                break;
                
            default:
                // 处理卫星数据字段 (5-20)
                if (field_count >= 5 && field_count <= 20) {
                    // 卫星在消息中的序号 (0,1,2,3)
                    int sat_in_msg = (field_count - 5) / 4;
                    // 数据类型 (0:PRN, 1:仰角, 2:方位角, 3:SNR)
                    int data_type = (field_count - 5) % 4;
                    // 全局索引
                    int index = ((msg_num - 1) * 4) + sat_in_msg;
                    
                    // 检查索引是否有效
                    if (index >= 0 && index < MAX_PRN) {
                        if (token[0] != '\0') {
                            // 处理校验和（只在SNR字段）
                            char *checksum_pos = NULL;
                            if (data_type == 3) {  // SNR字段
                                checksum_pos = strchr(token, '*');
                                if (checksum_pos) {
                                    *checksum_pos = '\0';
                                }
                            }
                            
                            int value = atoi(token);
                            
                            pthread_mutex_lock(&g_gps_mutex);
                            
                            switch (data_type) {
                                case 0:  // PRN
                                    g_current_gps_data.satellite_prn[index] = value;
                                    DEBUG_PRINTF("卫星[%d] PRN: %d, ", index, value);
                                    break;
                                case 1:  // 仰角
                                    g_current_gps_data.satellite_elevation[index] = value;
                                    DEBUG_PRINTF("仰角: %d°, ", value);
                                    break;
                                case 2:  // 方位角
                                    g_current_gps_data.satellite_azimuth[index] = value;
                                    DEBUG_PRINTF("方位角: %d°, ", value);
                                    break;
                                case 3:  // SNR
                                    g_current_gps_data.satellite_snr[index] = value;
                                    DEBUG_PRINTF("SNR: %d dB-Hz\n", value);
                                    break;
                            }
                            
                            pthread_mutex_unlock(&g_gps_mutex);
                        } else {
                            // 空字段，跳过
                            DEBUG_PRINTF("卫星[%d] 字段%d为空\n", index, data_type);
                        }
                    } else {
                        DEBUG_PRINTF("警告: 索引 %d 超出范围(0-%d)\n", index, MAX_PRN-1);
                    }
                }
                break;
        }
        
        token = strtok_r(NULL, ",", &saveptr);
    }
}
/* 解析其他NMEA语句 (通用解析) */
static void parse_general_nmea(const char *nmea_str) {
    char nmea_copy[NMEA_MAX_LENGTH];
    
    strncpy(nmea_copy, nmea_str, NMEA_MAX_LENGTH-1);
    nmea_copy[NMEA_MAX_LENGTH-1] = '\0';
    
    /* 移除可能的换行符 */
    char *newline = strchr(nmea_copy, '\n');
    if (newline) *newline = '\0';
    
    newline = strchr(nmea_copy, '\r');
    if (newline) *newline = '\0';
    
    DEBUG_PRINTF("收到NMEA: %s\n", nmea_copy);
}

/* 处理NMEA语句 (路由到相应的解析函数) */
static void process_nmea_sentence(const char *nmea_str) {
    /* 基本验证 */
    if (nmea_str == NULL || strlen(nmea_str) < 6) {
        return;
    }
    
    /* 验证校验和 */
    if (!verify_nmea_checksum(nmea_str)) {
        DEBUG_PRINTF("[警告] 校验和错误: %s\n", nmea_str);
        return;
    }
    
    /* 根据NMEA语句类型路由到相应的解析函数 */
    if (strstr(nmea_str, "GGA") != NULL) {
        parse_gga(nmea_str);
    } else if (strstr(nmea_str, "RMC") != NULL) {
        parse_rmc(nmea_str);
    } else if (strstr(nmea_str, "GSA") != NULL) {
        parse_gsa(nmea_str);
    } else if (strstr(nmea_str, "GSV") != NULL) {
        parse_gsv(nmea_str);
    } else if (strstr(nmea_str, "ZDA") != NULL) {
        parse_general_nmea(nmea_str);
    } else {
        /* 其他NMEA语句 */
        parse_general_nmea(nmea_str);
    }
}

/* 处理串口数据流 */
static int process_serial_data(int fd) {
    DEBUG_PRINTF("%s:%d_____%d\n",__func__,__LINE__, fd);
    char buffer[BUFFER_SIZE];
    char nmea_buffer[NMEA_MAX_LENGTH];
    int nmea_index = 0;
    int total_bytes = 0;
    int sentence_count = 0;
    time_t last_output_time = 0;
    
    
    while (threadFlag) {
        if(fd == -1) break;
        /* 串口 VTIME 为 15s。先等可读，避免热启动时 join 长时间阻塞。 */
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int ready = poll(&pfd, 1, 200);
        if (!threadFlag) break;
        if (ready <= 0) {
            gps_hotplug_check();
            continue;
        }
        int bytes_read = read(fd, buffer, sizeof(buffer) - 1);
        
        if(!threadFlag) break;

        if (bytes_read > 0) {
            buffer[bytes_read] = '\0';
            total_bytes += bytes_read;
            
            /* 处理每个字节，寻找完整的NMEA语句 */
            for (int i = 0; i < bytes_read; i++) {

                if(!threadFlag) break;

                char c = buffer[i];
                
                /* 开始新的NMEA语句 */
                if (c == '$') {
                    gps_nmea_parsed_ok();
                    if (nmea_index > 0) {
                        nmea_buffer[nmea_index] = '\0';
                        process_nmea_sentence(nmea_buffer);
                        sentence_count++;
                    }
                    nmea_index = 0;
                    nmea_buffer[nmea_index++] = c;
                }
                /* 继续收集字符 */
                else if (nmea_index > 0) {
                    /* 遇到换行符表示语句结束 */
                    if (c == '\n' || c == '\r') {
                        if (nmea_index > 6) { /* 最小有效长度: $GPGGA */
                            nmea_buffer[nmea_index] = '\0';
                            process_nmea_sentence(nmea_buffer);
                            sentence_count++;
                        }
                        nmea_index = 0;
                    }
                    /* 缓冲区保护 */
                    else if (nmea_index < NMEA_MAX_LENGTH - 1) {
                        nmea_buffer[nmea_index++] = c;
                    } else {
                        /* 缓冲区溢出，重新开始 */
                        nmea_index = 0;
                    }
                }
            }
            
            /* 定期显示统计信息 */
            time_t now = time(NULL);
            if (now - last_output_time >= 10) { /* 每10秒显示一次统计 */
                DEBUG_PRINTF("\n[统计] 总接收: %d 字节, 解析语句: %d 条\n", 
                       total_bytes, sentence_count);
                last_output_time = now;
            }
            usleep(5000);
        } else if (bytes_read < 0) {
            /* 读取错误 */
            DEBUG_PRINTF("\n读取串口错误\n");
            perror("读取串口错误");
            sleep(1); /* 等待1s后重试 */
        } else {
            /* 无数据 */
            gps_hotplug_check();
            DEBUG_PRINTF("\n gps not data\n");
            sleep(1); /* 等待1s避免CPU占用过高 */
        }
    }
    printf(" createGpsThread exit!!!\n");
    return 0;
}

static void *GpsThread(void *arg){
    thread_map_log("GpsThread");
    int fd = *((int *)arg);
    process_serial_data(fd);
    return NULL;
}

void createGpsThread(void){
    if (threadFlag) return;
    if(gpsFd < 0){
        gpsFd = OpenDev("/dev/ttyS3");
        if(gpsFd < 0) return;
    }

    fcntl(gpsFd, F_SETFD, FD_CLOEXEC);
    set_speed(gpsFd, 115200);
    set_Parity(gpsFd, 8, 1, 'S');
    threadFlag = true;
    int ret = pthread_create(&GpsPthreadId, NULL, GpsThread, &gpsFd);
    if(ret != 0){
        printf("fatal error! create createGpsThread Thread fail[%d]\n", ret);
        threadFlag = false;
        close(gpsFd);
        gpsFd = -1;
    }else{
        printf("create createGpsThread Thread success\n");
    }
}

void destoryGpsThead(void){
    if (atomic_exchange(&threadFlag, false))
        pthread_join(GpsPthreadId, NULL);
    if(gpsFd >= 0){
        close(gpsFd);
        gpsFd = -1;
    }

    clear_gps_info();
}

int get_gps_fix_status(void){
    pthread_mutex_lock(&g_gps_mutex);
    int data = g_current_gps_data.fix_status;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

int get_gps_satellites_in_view(void){
    pthread_mutex_lock(&g_gps_mutex);
    int data = g_current_gps_data.satellites_in_view;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

double get_gps_latitude(void){
    pthread_mutex_lock(&g_gps_mutex);
    double data = g_current_gps_data.latitude;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

double get_gps_longitude(void){
    pthread_mutex_lock(&g_gps_mutex);
    double data = g_current_gps_data.longitude;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

float get_gps_altitude(void){
    pthread_mutex_lock(&g_gps_mutex);
    float data = g_current_gps_data.altitude;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

float get_gps_speed_kmh(void){
    pthread_mutex_lock(&g_gps_mutex);
    float data = g_current_gps_data.speed_kmh;
    pthread_mutex_unlock(&g_gps_mutex);

    if (!isfinite(data) || data < 0.0f) return 0.0f;
    if (data > GPS_SPEED_MAX_KMH)     return GPS_SPEED_MAX_KMH;
    return data;
}

float get_gps_course(void){
    pthread_mutex_lock(&g_gps_mutex);
    float data = g_current_gps_data.course;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

TTime get_gps_time(void){
    pthread_mutex_lock(&g_gps_mutex);
    TTime data;
    memcpy(&data, &g_current_gps_data.time, sizeof(TTime));
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

int *get_gps_satellite_prn(void){
    pthread_mutex_lock(&g_gps_mutex);
    int *data = g_current_gps_data.satellite_prn;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
} 

int *get_gps_satellite_snr(void){
    pthread_mutex_lock(&g_gps_mutex);
    int *data = g_current_gps_data.satellite_snr;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
} 

GPSData get_gps_GPSData(){
    pthread_mutex_lock(&g_gps_mutex);
    GPSData data = g_current_gps_data;
    pthread_mutex_unlock(&g_gps_mutex);
    return data;
}

char *get_gps_course_unit(float val){
    if (val < 0) val += 360.0f;
    if (val >= 360.0f) val -= 360.0f;

    if (val < 22.5f || val >= 337.5f) return courseUnit[N];
    if (val < 67.5f)  return courseUnit[NE];
    if (val < 112.5f) return courseUnit[E];
    if (val < 157.5f) return courseUnit[SE];
    if (val < 202.5f) return courseUnit[S];
    if (val < 247.5f) return courseUnit[SW];
    if (val < 292.5f) return courseUnit[W];
    return courseUnit[NW];
}

/* TTime（已按本地时区换算）转 epoch 秒，仅用于比较两个时间的偏差 */
static time_t ttime_to_epoch(const TTime *t)
{
    struct tm tm_time;
    memset(&tm_time, 0, sizeof(tm_time));
    tm_time.tm_year  = t->nYear - 1900;
    tm_time.tm_mon   = t->nMonth - 1;
    tm_time.tm_mday  = t->nDay;
    tm_time.tm_hour  = t->nHour;
    tm_time.tm_min   = t->nMinute;
    tm_time.tm_sec   = t->nSecond;
    tm_time.tm_isdst = -1;
    return mktime(&tm_time);
}

/* 把 GPS 时间写入 RTC。触发条件（缺一不可）：
 * 1) 日期有效：UTC 00:00:00 与整分 0 秒都是合法值，原实现要求时/分/秒全部非 0，
 *    导致每天 UTC 00 点整小时（北京时间 08 点整小时）永远不会写 RTC；
 * 2) RMC 状态为 A 且已定位：避免未定位时把模块残旧时间写进 RTC；
 * 3) GPS 数据新鲜（5s 内收到过 NMEA）：防止断线后用冻结的时间反复回写 RTC；
 * 4) 与 RTC 当前值偏差超过 5s：替代原来"首次写成功后永不再写"的锁存，
 *    既不每秒写 RTC，又能在晶振漂移累积后重新校准。 */
static void gps_time_set_to_rtc(void)
{
    TTime gps_time = get_gps_time();

    if (gps_time.nYear < 2024 || gps_time.nYear > 2100 ||
        gps_time.nMonth < 1 || gps_time.nMonth > 12 ||
        gps_time.nDay < 1 || gps_time.nDay > 31) {
        return;
    }

    if (!gps_get_rmc_valid() || get_gps_fix_status() == 0) {
        return;
    }

    if (last_gps_time == 0 || time(NULL) - last_gps_time > 5) {
        return;
    }

    TTime dst = {0};
    /* 2026-11-20：时区已是分钟偏移（支持半小时制），直接传给换算函数 */
    TTime_ApplyUtcOffset(&gps_time, g_sys_Data.timeZoneMin, &dst);

    TTime rtc_now;
    memset(&rtc_now, 0, sizeof(rtc_now));
    if (RtcGetTime2C(&rtc_now)) {
        time_t diff = ttime_to_epoch(&dst) - ttime_to_epoch(&rtc_now);
        if (diff < 0) diff = -diff;
        if (diff <= 5) return;
    }

    static int fail_cnt = 0;
    if (RtcSetTime2C(&dst)) {
        fail_cnt = 0;
        printf("gps->rtc: %04d-%02d-%02d %02d:%02d:%02d (tz%+dmin)\n",
               dst.nYear, dst.nMonth, dst.nDay,
               dst.nHour, dst.nMinute, dst.nSecond, g_sys_Data.timeZoneMin);
    } else if (++fail_cnt % 10 == 1) {
        printf("gps->rtc set fail x%d\n", fail_cnt);
    }
}


void gps_monitor_timer_cb(lv_timer_t *timer){
    
    gps_time_set_to_rtc();
    
    char str[50] = {};
    if(lv_obj_is_valid(guider_ui.screen_gps_label_state)){
        int state = get_gps_fix_status();
        if(state)
            sprintf(str, "%s\n%s", get_string_for_language(g_sys_Data.current_language, "gps_txt_fix_status"), get_string_for_language(g_sys_Data.current_language, "gps_txt_Located"));
        else
            sprintf(str, "%s\n%s", get_string_for_language(g_sys_Data.current_language, "gps_txt_fix_status"), get_string_for_language(g_sys_Data.current_language, "gps_txt_Unlocated"));
        lv_label_set_text(guider_ui.screen_gps_label_state, str);

        sprintf(str, "%s\n%.1f", get_string_for_language(g_sys_Data.current_language, "gps_txt_altitude"), get_gps_altitude());
        lv_label_set_text(guider_ui.screen_gps_label_altitude, str);

        float course = get_gps_course();
        sprintf(str, "%s\n%.1f°%s", get_string_for_language(g_sys_Data.current_language, "gps_txt_course"), course, get_gps_course_unit(course));
        lv_label_set_text(guider_ui.screen_gps_label_position, str);

        sprintf(str, "%s\n%lf", get_string_for_language(g_sys_Data.current_language, "gps_txt_longitude"), get_gps_longitude());
        lv_label_set_text(guider_ui.screen_gps_label_latitude, str);

        sprintf(str, "%s\n%lf", get_string_for_language(g_sys_Data.current_language, "gps_txt_latitude"), get_gps_latitude());
        lv_label_set_text(guider_ui.screen_gps_label_longitude, str);

        sprintf(str, "%s", get_string_for_language(g_sys_Data.current_language, "gps_txt_speed_kmh"));
        lv_label_set_text(guider_ui.screen_gps_label_speed, str);

        sprintf(str, "%.0f", get_gps_speed_kmh());
        lv_label_set_text(guider_ui.screen_gps_label_speedVal, str);

        TTime time = get_gps_time();
        sprintf(str, "%s\n%04d-%02d-%02d %02d:%02d:%02d", "UTC", time.nYear, time.nMonth, time.nDay, time.nHour, time.nMinute, time.nSecond);
        lv_label_set_text(guider_ui.screen_gps_label_time, str);

        update_chart_prn(get_gps_GPSData());
    }


    if(lv_obj_is_valid(guider_ui.screen_btn_gps_label_data)){
        float course = get_gps_course();
        sprintf(str, "%.1f°\n%s", course, get_gps_course_unit(course));
        lv_label_set_text(guider_ui.screen_btn_gps_label_data, str);

        float speed = (g_sys_Data.dvr_dev_set.SpeedUnit ? KmToMile(get_gps_speed_kmh()) : get_gps_speed_kmh());
        lv_arc_set_value(guider_ui.screen_img_speedWatch_handle, (int)(speed * (180.0f/160.0f)));
        sprintf(str, "%.0f", speed);

        lv_label_set_text(guider_ui.screen_img_speedWatch_label, str);
        if(get_gps_fix_status()){
            lv_obj_clear_flag (guider_ui.screen_img_GPS, LV_OBJ_FLAG_HIDDEN);
        }else{
            lv_obj_add_flag (guider_ui.screen_img_GPS, LV_OBJ_FLAG_HIDDEN);
        }
    }
    
    if(lv_obj_is_valid(guider_ui.screen_DVR_label_carSpeedMark)){
        float speed = (g_sys_Data.dvr_dev_set.SpeedUnit ? KmToMile(get_gps_speed_kmh()) : get_gps_speed_kmh());
        sprintf(str, "%.0f", speed);
        lv_label_set_text(guider_ui.screen_DVR_label_carSpeedMark, str);
        lv_arc_set_value(guider_ui.screen_DVR_img_speedWatch_handle, (int)(speed * (180.0f/160.0f)));
    }
    
}


