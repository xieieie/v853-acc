#include <stdio.h>
#include "../ui_async.h"
#include "lightPerception.h"
#include "pthread.h"
#include "stdbool.h"
#include "fcntl.h"
#include "errno.h"
#include "unistd.h"
#include <stdlib.h>
#include <string.h>
#include "lvgl_system.h"
#include "zlink_client.h"

static pthread_t LightThreadId = -1;
static pthread_mutex_t gpadc_vol_mutex = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool LightThreadFlag = false;
#define GPADC2_PATH "/sys/class/gpadc/data"
/* data 文件全通道共用，写入的序号决定下一次转换的通道，与宏名无关 */
#define GPADC_STATUS_PATH "/sys/class/gpadc/status"
static int gpadcVol = -1; /* 首次有效采样前保持已保存的亮度 */

/* 2026-11-25：GPADC3 硬件版本判断参数。
 * 新版硬件（原理图 BOM增加 20261109）：AVCC -> R29(10K) -> R30(1K) -> GPADC3，
 * R34 不贴、C11 1nF 对地，对地无直流通路，所以 GPADC3 被拉到 AVCC 高电平且稳定；
 * 旧版没有这段电路，引脚悬空，读数是浮空噪声（非 0）。
 * 原实现 vol>0 就判为新硬件，悬空时必然误判成 MOTO_V853_V1.0。
 * 现在多次采样取中位数，并要求落在高电平区间、波动不大。
 * 实机若与分压值不符，只需调这两个宏。 */
#define GPADC3_SAMPLE_CNT           8
#define GPADC3_SAMPLE_INTERVAL_US   20000
#define GPADC3_HW_NEW_MIN_MV        1500  /* 新版被上拉到 AVCC(3.3V)，中位数需高于此值；悬空噪声远低于它 */
#define GPADC3_HW_NEW_MAX_SPREAD_MV 400   /* 采样最大-最小超过此值视为不稳定（悬空噪声） */

/* gpadc/data 的通道选择在所有读者之间共享。持锁覆盖选择、采样和恢复。 */
static int select_light_channel(void)
{
    int fd = open(GPADC_STATUS_PATH, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int ok = write(fd, "gpadc2,1\n", 9) == 9;
    close(fd);
    fd = open(GPADC2_PATH, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int selected = write(fd, "2\n", 2) == 2;
    close(fd);
    return ok && selected ? 0 : -1;
}

static int sample_light(void)
{
    char data[24] = {0};
    int fd = open(GPADC2_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int n = read(fd, data, sizeof(data) - 1);
    close(fd);
    if (n <= 0) return -1;
    /* sunxi_gpadc_read_channel_data 在未使能时返回 1800001，不能参与日夜判断。 */
    char *end;
    long mv = strtol(data, &end, 10);
    if (end == data || (end != data + n && !(end == data + n - 1 && *end == '\n')) ||
        mv < 0 || mv > 1800)
        return -1;
    gpadcVol = (int)mv;
    return 0;
}

int restoreLightPerception(void)
{
    pthread_mutex_lock(&gpadc_vol_mutex);
    int ret = select_light_channel();
    if (!ret) {
        usleep(50000);
        ret = sample_light();
    }
    printf("[acc] GPADC2 ret=%d mv=%d\n", ret, gpadcVol);
    pthread_mutex_unlock(&gpadc_vol_mutex);
    return ret;
}

static void *GpadcVoltageValueThread(void *arg){
    thread_map_log("GpadcVoltageValueThread");
    printf("%s:%d\n",__func__,__LINE__);
    restoreLightPerception();

    unsigned failures = 0;
    while (LightThreadFlag)
    {
        pthread_mutex_lock(&gpadc_vol_mutex);
        int ret = sample_light();
        pthread_mutex_unlock(&gpadc_vol_mutex);
        if (ret) {
            /* 取消休眠也可能丢失通道。首次立即重选，持续故障时约每 3 秒重试。 */
            if (failures++ % 10 == 0) {
                printf("[acc] GPADC2 invalid, reselect last_mv=%d\n", getGpadcVol());
                if (!restoreLightPerception()) failures = 0;
            }
            usleep(300000);
            continue;
        }
        failures = 0;

        int session_started = zlink_client_is_session_started();

        AA_MAPMODE mode = zlink_get_aa_map_mode();
        if(session_started){
            if(getGpadcVol() > 1600 && mode != AA_NIGHT)
                zlink_set_aa_map_mode(AA_NIGHT);
            else if(getGpadcVol() < 1300 && mode != AA_DAY){
                zlink_set_aa_map_mode(AA_DAY);
            }
        }else{
            if(mode != AA_NONE)
                zlink_set_aa_map_mode(AA_NONE);
        }

        usleep(300000);
    }
    
    
    return NULL;
}

int createLightPerceptionThread(void){
    printf("%s:%d\n",__func__,__LINE__);
    if(LightThreadFlag) return 0;
    LightThreadFlag = true;
    int ret = pthread_create(&LightThreadId, NULL, GpadcVoltageValueThread, NULL);
    if(ret != 0){
        LightThreadFlag = false;
        printf("creat GpadcVoltageValueThread failed\n");
        return -1;
    }else{
        pthread_detach(LightThreadId);
        printf("creat GpadcVoltageValueThread success\n");
        return 0;
    }
}

void destoryLightPerceptionThread(void){
    printf("%s:%d\n",__func__,__LINE__);
    LightThreadFlag = false;
}

int getGpadcVol(void){
    int data = 0;
    pthread_mutex_lock(&gpadc_vol_mutex);
    data = gpadcVol;
    pthread_mutex_unlock(&gpadc_vol_mutex);
    return data;
}

/* 2026-11-13 新增：一次性读取 GPADC3 电压，用于判断硬件版本。
 * /sys/class/gpadc/data 是全局通道选择，光感线程启动和唤醒时选择 gpadc2，
 * 所以读完 gpadc3 必须把通道切回 gpadc2，否则后续光感读到的都是通道 3 的值，
 * 自动主题/亮度会失效。 */
int getGpadc3Vol(int *mv){
    FILE *fp = NULL;
    int fd = -1;
    int ret = -1;
    int i = 0;
    int valid = 0;
    int samples[GPADC3_SAMPLE_CNT] = {0};
    char data[24] = {0};

    if (mv == NULL) return -1;
    pthread_mutex_lock(&gpadc_vol_mutex);

    /* 使能并选择 gpadc3 */
    fp = fopen(GPADC_STATUS_PATH, "w");
    if (fp == NULL) {
        printf("[gpadc3] open %s failed: %s\n", GPADC_STATUS_PATH, strerror(errno));
    } else {
        fputs("gpadc3,1\n", fp);
        fclose(fp);
    }
    fp = fopen(GPADC2_PATH, "w");
    if (fp != NULL) {
        fputs("3\n", fp);
        fclose(fp);
    } else {
        printf("[gpadc3] select channel failed: %s\n", strerror(errno));
    }

    usleep(50000);   /* 等一次 ADC 转换完成 */

    /* 2026-11-25：悬空引脚读到的是浮空噪声而不是 0，单次读数会误判成"有分压"。
     * 这里连续采样多次，取中位数并看波动范围。 */
    for (i = 0; i < GPADC3_SAMPLE_CNT; i++) {
        fd = open(GPADC2_PATH, O_RDONLY);
        if (fd < 0) break;
        data[0] = '\0';
        ret = read(fd, data, sizeof(data) - 1);
        close(fd);
        if (ret <= 0) break;
        data[ret] = '\0';
        samples[valid++] = atoi(data);
        usleep(GPADC3_SAMPLE_INTERVAL_US);
    }

    /* 恢复光感通道 gpadc2 */
    if (select_light_channel()) printf("[gpadc3] restore channel 2 failed\n");
    pthread_mutex_unlock(&gpadc_vol_mutex);

    if (valid == 0) {
        printf("[gpadc3] no valid voltage (ret=%d)\n", ret);
        return -1;
    }

    /* 插入排序（样本很少，够用） */
    for (i = 1; i < valid; i++) {
        int key = samples[i];
        int j = i - 1;
        while (j >= 0 && samples[j] > key) {
            samples[j + 1] = samples[j];
            j--;
        }
        samples[j + 1] = key;
    }

    int median = samples[valid / 2];
    int spread = samples[valid - 1] - samples[0];
    printf("[gpadc3] n=%d min=%d median=%d max=%d spread=%d ambient(gpadc2)=%dmV\n",
           valid, samples[0], median, samples[valid - 1], spread, getGpadcVol());

    /* 有正常分压：电压够高且读数稳定；悬空：电压低或抖动大 */
    if (median < GPADC3_HW_NEW_MIN_MV || spread > GPADC3_HW_NEW_MAX_SPREAD_MV) {
        printf("[gpadc3] no divider detected (median=%d < %d or spread=%d > %d)\n",
               median, GPADC3_HW_NEW_MIN_MV, spread, GPADC3_HW_NEW_MAX_SPREAD_MV);
        return -1;
    }

    *mv = median;
    printf("[gpadc3] %dmV\n", median);
    return 0;
}
