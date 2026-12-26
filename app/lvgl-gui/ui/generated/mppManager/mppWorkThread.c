#include "mppWorkThread.h"
#include "PcmStandby.h"
#include "../ui_async.h"
#include "tmessage.h"
#include "pthread.h"
#include "stdbool.h"
#include <stdatomic.h>
#include "mpp_comPara.h"
#include "mppFileManager.h"
#include "lvgl.h"
#include "gui_guider.h"
#include "lvgl_system.h"
#include "keyLed.h"
#include <unistd.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <string.h>
#include <time.h>
#include "media_work.h"
#include "tf_card.h"
#include "../../../../runcarplay/src/app/log/log_sink.h"
#include <errno.h>
#include "viidure_service.h"   /* viidure_app_connected_clear()：退出录风者时清连接标志 */
#ifdef ENABLE_CARPLAY
#include "carplay_display.h"   /* BSD 后视浮层：临时停显/恢复投屏通道 */
#endif

/* 2026-10-12 卡死排查：LVGL 堆一致性探针（每处只报一次），定位堆损坏发生点。
 * 与 MediaLibrary/media_ui_common.h 的 MEDIA_MEM_CHECK 同实现（该头依赖较多，此处就地定义）。
 * 2026-10-13 修正：先打印标签再检查——lv_mem_test 内部 lv_tlsf_check 断言会挂住
 * LVGL 线程，"检查后打印"永远执行不到（10-12/10-13 四次卡死因此丢失位置信息）。
 * 标签每次调用都打印（本宏调用点均为事件驱动，频率低）。
 * 本宏只在 LVGL 线程上下文调用（mpp_work_state_timer_cbk 是 lv_timer 回调）。 */
#define MPP_MEM_CHECK(tag) ((void)0)   /* 2026-10-14 诊断收敛：探针已关闭 */

static mpp_camera_para_conf vipp0_config;
static mpp_camera_para_conf vipp8_config;

/* 2026-11-09 BSD 后视浮层：互联投屏期间报警弹出后视界面用。
 * 1 = 后视已显示；0 = 未接管。
 * 2026-11-24 分屏：投屏运行时后视只占 VO 上半段（LVGL 逻辑右半），投屏缩到下半段；
 * 投屏未运行时沿用原全屏逻辑。g_bsd_rear_view_split 记录本次接管用的是哪种布局，
 * 复位时据此决定是否恢复投屏满屏矩形。
 * 只在 g_preview_ctl_lock 保护下读写，避免与预览启停并发。 */
static int g_bsd_rear_view_on = 0;
static int g_bsd_rear_view_split = 0;
/* 2026-11-27 布局：0=全屏后视, 1=后视左半(投屏右半), 2=后视右半(投屏左半)。
 * 由 BSD 报警方向决定（仅左/仅右分屏，正后或双侧及以上全屏）。 */
static int g_bsd_rear_view_layout = 0;

/* 2026-11-26 注：曾尝试用 SetVideoLayerPriority 提升后视层 zorder，
 * 实测后视层(1)本来就在投屏层(2)之上，提升反而把它换到下面导致后视消失，
 * 相关代码已全部删除（分屏靠窗口不重叠实现，不动 zorder）。 */

#define LOCK(lock)   pthread_mutex_lock(&lock)
#define UNLOCK(lock) pthread_mutex_unlock(&lock)

/* ============================================================================
 * MPP 操作看门狗（2026-10-16 新增，用于排查 SDK 无超时等待导致的卡死）
 * 背景：AI/VENC/MUX 等 SDK 内部存在无超时的 cdx_sem_down / pthread_join（详见
 *       LRN-20261016-037 与 MEMORY §5.3/§5.4）。一旦中招，MPP 工作线程永久阻塞——
 *       日志会停在最后一条探针上，但"停住了"本身没有显式提示，现场容易误判成
 *       "只是卡了一下"。本看门狗把这件事显式化。
 * 设计要点（为什么这样写）：
 *   1) 用**独立 pthread**，不用 lv_timer：lv_timer 跑在 LVGL 任务线程，而卡死时
 *      LVGL 线程可能正等 MPP 工作线程持有的锁 ⇒ 会一起哑掉。本线程只读几个
 *      volatile 标志，不依赖 LVGL、也不依赖工作线程。
 *   2) **常驻线程 + 标志位**（首次调用时懒创建），不做"每次创建/销毁"：销毁点容易漏
 *      （多路 / 异常 return / 重入），漏一次就永远误报。
 *   3) **重复报警**：日志会被 RTSP/HTTP 刷走，故首次 15s 报警、之后每 10s 复报。
 *   4) **只报警、不自动恢复**（有意）：卡在 SDK 无超时等待里的线程无法安全取消
 *      （强杀会留下持有的锁与半销毁的组件对象，比卡死更糟）⇒ 重启才是安全出路。
 * 开销：与项目现有线程同规格（musl 默认栈 128 KiB 虚拟、实际 RSS 约 8~16 KB），
 *       不报警时零日志、循环内零堆分配，CPU <0.01%。
 * 用法：可能长时间阻塞的 MPP 操作前后各调 mppWdBegin("名字") / mppWdEnd()。
 *       mppWdEnd 必须在**所有** return 路径上调用（否则会误报）。
 * ========================================================================== */
#define MPP_WD_ALARM_SEC      15      /* 首次报警阈值（正常停止 1~3s，留足大卡收尾余量）*/
#define MPP_WD_REPEAT_SEC     10      /* 之后每隔多少秒复报 */
#define MPP_WD_POLL_MS        500     /* 轮询间隔 */

static volatile int          g_mppWdActive   = 0;
static volatile int          g_mppWdAlarmed  = 0;
static volatile unsigned long g_mppWdStartMs = 0;
static volatile unsigned long g_mppWdNextAtS = 0;
static volatile const char  *g_mppWdName     = "mpp op";
static int                   g_mppWdStarted  = 0;

static unsigned long mppWdNowMs(void){
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)(ts.tv_nsec / 1000000);
}

static void *mppWdThread(void *arg){
    (void)arg;
    while(1){
        usleep(MPP_WD_POLL_MS * 1000);
        if(!g_mppWdActive){
            g_mppWdAlarmed = 0;
            continue;
        }
        unsigned long elapsedS = (mppWdNowMs() - g_mppWdStartMs) / 1000UL;
        if(elapsedS < MPP_WD_ALARM_SEC) continue;
        if(!g_mppWdAlarmed){
            g_mppWdAlarmed = 1;
            g_mppWdNextAtS = elapsedS + MPP_WD_REPEAT_SEC;
            printf("###WATCHDOG: [%s] 已阻塞 %lus —— 疑似卡在 SDK 无超时等待；"
                   "看上方最后一条 [stop]/[mppcmd] 日志即知卡在哪一步（LRN-20261016-037）\n",
                   (const char *)g_mppWdName, elapsedS);
        }else if(elapsedS >= g_mppWdNextAtS){
            g_mppWdNextAtS = elapsedS + MPP_WD_REPEAT_SEC;
            printf("###WATCHDOG: [%s] 已阻塞 %lus（未恢复）—— 建议重启设备\n",
                   (const char *)g_mppWdName, elapsedS);
        }
    }
    return NULL;
}

/* 开始监控一个 MPP 操作：首次调用时懒创建看门狗线程（此后常驻） */
static void mppWdBegin(const char *name){
    g_mppWdName    = (name != NULL) ? name : "mpp op";
    g_mppWdStartMs = mppWdNowMs();
    g_mppWdAlarmed = 0;
    g_mppWdNextAtS = 0;
    g_mppWdActive  = 1;                 /* 先置位，再（可能需要）建线程 */
    if(!g_mppWdStarted){
        pthread_t tid;
        if(pthread_create(&tid, NULL, mppWdThread, NULL) == 0){
            g_mppWdStarted = 1;
            printf("###WATCHDOG: thread started (alarm>=%ds, repeat %ds)\n",
                   MPP_WD_ALARM_SEC, MPP_WD_REPEAT_SEC);
        }else{
            printf("###WATCHDOG: thread create fail, watchdog disabled\n");
        }
    }
}

/* 结束监控（必须在所有 return 路径上调用） */
static void mppWdEnd(void){
    g_mppWdActive  = 0;
    g_mppWdAlarmed = 0;
}

typedef struct 
{
    preview_mode previewMode;
    recorder_mode recorderMode;
    int rec_status;
    recorder_time nor_rectime;
    recorder_time urgent_rectime;
    int recorderTime;
    int mic_switch;
    int time_mark_switch;
    int speed_unit;
    int speed_osd_switch;   /* 速度水印（视频水印显示速度数据，App 协议 speed_osd） */
    time_t g_rec_start_sec;
    pthread_mutex_t lock;
}dvr_t;

static dvr_t g_dvr_dev;

/* 预览线程、投屏同步隐藏、BSD 与 ACC 共用同一把 VO 操作锁。 */
static pthread_mutex_t g_preview_ctl_lock = PTHREAD_MUTEX_INITIALIZER;
/* UI 只更新目标，不等 VO 操作或录像写卡。嵌套时先取 ctl 再取 request。 */
static pthread_mutex_t preview_request_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t preview_ready = PTHREAD_COND_INITIALIZER;
static mpp_work_fun preview_pending = MPP_CMD_NONE;
static pthread_t preview_thread;

static atomic_int g_sys_ui_state = ATOMIC_VAR_INIT(SYS_STATE_NORMAL);

lv_timer_t *DVRstaTimer = NULL;
static message_queue_t mppWorkQueue;
static message_queue_t mppWorkStaQueue;


static pthread_t mppWorkThreadId;
static atomic_bool mppWorkThreadRunning = ATOMIC_VAR_INIT(false);

static pthread_mutex_t mpp_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mpp_queue_sta_mutex = PTHREAD_MUTEX_INITIALIZER;

extern void recorder_status_timer(lv_timer_t *timer);
extern void clearRecorderStatu(void);
extern void prviewModeLabelDash(preview_mode mode);




static void rec_start_notify(void)
{
    int n_time = g_sys_Data.dvr_dev_set.recorderTime;
    int u_time = g_sys_Data.dvr_dev_set.recorderUrgentTime;
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.g_rec_start_sec = time(NULL);   // ✅ 取系统单调秒
    switch(g_dvr_dev.recorderMode){
        case RECORDER_NORMAL:
            g_dvr_dev.recorderTime = n_time;
        break;
        case RECORDER_URGENT:
            g_dvr_dev.recorderTime = u_time;
        break;
    }
    UNLOCK(g_dvr_dev.lock);
}

static void rec_stop_notify(void)
{
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.g_rec_start_sec = 0;   // ✅ 取系统单调秒
    g_dvr_dev.recorderTime = 0;
    UNLOCK(g_dvr_dev.lock);
}

void enter_format_ui(void)
{
    atomic_store(&g_sys_ui_state, SYS_STATE_CANT_RECORDER);
}

void exit_format_ui(void)
{
    atomic_store(&g_sys_ui_state, SYS_STATE_NORMAL);
}

SysState get_ui_state(){
    SysState state = atomic_load(&g_sys_ui_state);
    return state;
}

static int enqueueMppCommand(mpp_work_fun cmd, int para, int round){
    if(!atomic_load(&mppWorkThreadRunning)) return -1;
    pthread_mutex_lock(&mpp_queue_mutex);
    message_t stCmdMsg;
    InitMessage(&stCmdMsg);
    stCmdMsg.command = cmd;
    stCmdMsg.para0 = para;
    stCmdMsg.para1 = round;
    int ret = putMessageWithData(&mppWorkQueue, &stCmdMsg);
    pthread_mutex_unlock(&mpp_queue_mutex);
    return ret;
}

void sendMppWorkCmd(mpp_work_fun cmd){
    if (cmd >= MPP_CMD_PREVIEW_ALL && cmd <= MPP_CMD_STOP_PREVIEW) {
        pthread_mutex_lock(&preview_request_lock);
        if (atomic_load(&mppWorkThreadRunning) &&
            (cmd == MPP_CMD_STOP_PREVIEW || !accPreparing())) {
            preview_pending = cmd;
            pthread_cond_signal(&preview_ready);
        }
        pthread_mutex_unlock(&preview_request_lock);
        return;
    }
    enqueueMppCommand(cmd, 0, 0);
}

int mppRequestAccStop(int ticket, int round){
    /* MPI 初始化失败时没有媒体工作线程，也没有需关闭的通道。 */
    if (!atomic_load(&mppWorkThreadRunning)) {
        accStopComplete(ticket, true);
        return 0;
    }
    return enqueueMppCommand(MPP_CMD_ACC_STOP, ticket, round);
}

int mppRequestAccRecord(int round){
    if (tf_mount_state() == TF_READ_ONLY) {
        printf("[acc] TF read-only, skip recording round=%d\n", round);
        return -EROFS;
    }
    return enqueueMppCommand(MPP_CMD_ACC_START_RECORDING, 0, round);
}

static atomic_int recording_session;
void mppReportWriteFailure(void) {
    enqueueMppCommand(MPP_CMD_WRITE_FAILED, atomic_load(&recording_session), 0);
}

void sendMppWorkCmdAndData(mpp_work_fun cmd, int para, hz_rect *det, int data_size){
    if(!atomic_load(&mppWorkThreadRunning)) return;
    pthread_mutex_lock(&mpp_queue_mutex);
    message_t stCmdMsg;
    InitMessage(&stCmdMsg);
    stCmdMsg.command = cmd;
    stCmdMsg.para0 = para;
    stCmdMsg.mpData = det;
    stCmdMsg.mDataSize = data_size;
    putMessageWithData(&mppWorkQueue, &stCmdMsg);
    pthread_mutex_unlock(&mpp_queue_mutex);
}

void sendMppWorkStaCmd(mpp_work_sta cmd){
    if(!atomic_load(&mppWorkThreadRunning)) return;
    pthread_mutex_lock(&mpp_queue_sta_mutex);
    message_t stCmdMsg;
    InitMessage(&stCmdMsg);
    stCmdMsg.command = cmd;
    putMessageWithData(&mppWorkStaQueue, &stCmdMsg);
    pthread_mutex_unlock(&mpp_queue_sta_mutex);
}

/* 以下预览处理函数由调用者持有 g_preview_ctl_lock。 */
static void handle_preview_all(void) {
    printf("%s:%d\n", __func__, __LINE__);

    /* 2026-12-21：投屏运行中禁止打开摄像头预览。
     * 现场问题：反复切摄像头后互联回连，投屏创建完成后仍有晚到的预览命令执行，
     * 把摄像头层重新打开，表现为“互联画面叠在摄像头画面上”。 */
    if(carplay_display_is_running()){
        printf("%s: projection running, ignore preview\n", __func__);
        return;
    }

    preview_mode prev;
    LOCK(g_dvr_dev.lock);
    prev = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);

    ERRORTYPE ret = SUCCESS;
    ret = showPreview(&vipp0_config, 720,720,0,720);
    if(ret != SUCCESS){
        LOCK(g_dvr_dev.lock);
        g_dvr_dev.previewMode = PREVIEW_NONE;
        UNLOCK(g_dvr_dev.lock);
        sendMppWorkStaCmd(STA_ER_PREVIRW);
        return;
    }
    ret = showPreview(&vipp8_config, 720,720,0,0);
    if(ret != SUCCESS){
        /* 2026-11-10：双路失败不能停在"只有一半有画面"的中间态。
         * 收掉已显示的一路，并回退到进入双路前的单路全屏（回退不了就置 NONE）。 */
        hidePreview(&vipp0_config);
        if (prev == PREVIEW_FRONT && SUCCESS == showPreview(&vipp0_config, 720,1440,0,0)) {
            /* 已回退到前路全屏 */
        } else if (prev == PREVIEW_REAR && SUCCESS == showPreview(&vipp8_config, 720,1440,0,0)) {
            prev = PREVIEW_REAR;
        } else {
            prev = PREVIEW_NONE;
        }
        LOCK(g_dvr_dev.lock);
        g_dvr_dev.previewMode = prev;
        UNLOCK(g_dvr_dev.lock);
        sendMppWorkStaCmd(STA_ER_PREVIRW);
        return;
    }    
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.previewMode = PREVIEW_FRONT_REAR;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(STA_NOR_PREVIRW);
}

static void handle_preview_front(void) {
    printf("%s:%d\n", __func__, __LINE__);

    /* 2026-12-21：投屏运行中禁止预览层重新上屏（同 handle_preview_all） */
    if(carplay_display_is_running()){
        printf("%s: projection running, ignore preview\n", __func__);
        return;
    }

    /* 2026-11-10：切换不再依赖 UI 先发 STOP_PREVIEW。
     * 先把上一模式占用屏幕的另一路收掉，再切本路，避免"STOP → SHOW"两条命令
     * 之间两路全隐藏造成的闪黑，以及快速连点时中间态打乱模式判定。 */
    preview_mode cur;
    LOCK(g_dvr_dev.lock);
    cur = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);
    if (cur == PREVIEW_REAR || cur == PREVIEW_FRONT_REAR) {
        hidePreview(&vipp8_config);
    }

    ERRORTYPE ret =showPreview(&vipp0_config, 720,1440,0,0);
    if(ret != SUCCESS){
        hidePreview(&vipp0_config);
        LOCK(g_dvr_dev.lock);
        g_dvr_dev.previewMode = PREVIEW_NONE;
        UNLOCK(g_dvr_dev.lock);
        sendMppWorkStaCmd(STA_ER_PREVIRW);
        return;
    }    

    LOCK(g_dvr_dev.lock);
    g_dvr_dev.previewMode = PREVIEW_FRONT;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(STA_NOR_PREVIRW);
}

static void handle_preview_rear(void) {
    printf("%s:%d\n", __func__, __LINE__);

    /* 2026-12-21：投屏运行中禁止预览层重新上屏（同 handle_preview_all） */
    if(carplay_display_is_running()){
        printf("%s: projection running, ignore preview\n", __func__);
        return;
    }

    /* 2026-11-10：同 handle_preview_front，先收掉另一路再切本路，避免中间闪黑 */
    preview_mode cur;
    LOCK(g_dvr_dev.lock);
    cur = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);
    if (cur == PREVIEW_FRONT || cur == PREVIEW_FRONT_REAR) {
        hidePreview(&vipp0_config);
    }

    ERRORTYPE ret = showPreview(&vipp8_config, 720,1440,0,0);
    if(ret != SUCCESS){
        hidePreview(&vipp8_config);
        LOCK(g_dvr_dev.lock);
        g_dvr_dev.previewMode = PREVIEW_NONE;
        UNLOCK(g_dvr_dev.lock);
        sendMppWorkStaCmd(STA_ER_PREVIRW);
        return;
    }  

    LOCK(g_dvr_dev.lock);
    g_dvr_dev.previewMode = PREVIEW_REAR;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(STA_NOR_PREVIRW);
}

static bool stop_previews(bool for_acc) {
    printf("%s:%d\n", __func__, __LINE__);
    preview_mode mode;
    LOCK(g_dvr_dev.lock);
    mode = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);

    ERRORTYPE ret;
    /* 隐藏失败仍复位模式，错误单独上报。 */
    int bStopOk = 1;
    if (for_acc) {
        /* BSD 或前一次 hide 失败时模式可能已是 NONE，仍须核对两路。 */
        if (hidePreview(&vipp0_config) != SUCCESS) bStopOk = 0;
        if (hidePreview(&vipp8_config) != SUCCESS) bStopOk = 0;
    } else switch (mode)
    {
    case PREVIEW_FRONT:
        ret = hidePreview(&vipp0_config);
        if(ret != SUCCESS){
            bStopOk = 0;
        }
        break;
    case PREVIEW_REAR:
        ret = hidePreview(&vipp8_config);
        if(ret != SUCCESS){
            bStopOk = 0;
        }
        break;
    case PREVIEW_FRONT_REAR:
        ret = hidePreview(&vipp0_config);
        if(ret != SUCCESS){
            bStopOk = 0;
        }
        else {
            ret = hidePreview(&vipp8_config);
            if(ret != SUCCESS){
                bStopOk = 0;
            }
        }
        break;
    default:
        break;
    }
    sendMppWorkStaCmd(bStopOk ? STA_NOR_STOP_PREVIRW : STA_ER_STOP_PREVIRW);

    LOCK(g_dvr_dev.lock);
    g_dvr_dev.previewMode = PREVIEW_NONE;
    UNLOCK(g_dvr_dev.lock);

    /* BSD 后视与投屏的恢复仍由 LVGL 线程处理。 */
    return bStopOk != 0;
}

/* 拿到 VO 锁之后才取走请求。同步隐藏先拿到锁时可直接撤销旧请求。 */
static mpp_work_fun take_preview_request(void)
{
    pthread_mutex_lock(&preview_request_lock);
    mpp_work_fun cmd = preview_pending;
    preview_pending = MPP_CMD_NONE;
    pthread_mutex_unlock(&preview_request_lock);
    return cmd;
}

static void *preview_worker(void *arg)
{
    (void)arg;
    thread_map_log("preview_worker");
    while (atomic_load(&mppWorkThreadRunning)) {
        pthread_mutex_lock(&preview_request_lock);
        while (preview_pending == MPP_CMD_NONE && atomic_load(&mppWorkThreadRunning))
            pthread_cond_wait(&preview_ready, &preview_request_lock);
        pthread_mutex_unlock(&preview_request_lock);

        pthread_mutex_lock(&g_preview_ctl_lock);
        mpp_work_fun cmd = take_preview_request();
        if (cmd == MPP_CMD_STOP_PREVIEW) {
            stop_previews(false);
        } else if (!accPreparing() && !g_bsd_rear_view_on) {
            switch (cmd) {
            case MPP_CMD_PREVIEW_ALL:   handle_preview_all(); break;
            case MPP_CMD_PREVIEW_FRONT: handle_preview_front(); break;
            case MPP_CMD_PREVIEW_REAR:  handle_preview_rear(); break;
            default: break;
            }
        }
        pthread_mutex_unlock(&g_preview_ctl_lock);
    }
    return NULL;
}

static void stop_preview_worker(void)
{
    pthread_mutex_lock(&preview_request_lock);
    atomic_store(&mppWorkThreadRunning, false);
    preview_pending = MPP_CMD_NONE;
    pthread_cond_signal(&preview_ready);
    pthread_mutex_unlock(&preview_request_lock);
    pthread_join(preview_thread, NULL);
}

/* 投屏接管前同步收起预览，清空待执行请求并复位 previewMode，保留 VO 通道。 */
int mppHideAllPreviewsSync(void)
{
    int ret = 0;
    preview_mode mode;

    pthread_mutex_lock(&g_preview_ctl_lock);
    take_preview_request();
    LOCK(g_dvr_dev.lock);
    mode = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);

    if (mode == PREVIEW_FRONT_REAR || mode == PREVIEW_FRONT) {
        if (hidePreview(&vipp0_config) != SUCCESS)
            ret = -1;
    }
    /* BSD 独立使用后视层，接管时普通 DVR 模式仍为 PREVIEW_NONE。 */
    if (mode == PREVIEW_FRONT_REAR || mode == PREVIEW_REAR || g_bsd_rear_view_on) {
        if (hidePreview(&vipp8_config) != SUCCESS)
            ret = -1;
    }

    /* 预览被统一收起后，BSD 后视浮层的"已接管"状态必须复位，
     * 否则下一次 mppBsdRearViewHide 会误以为已经收好而跳过恢复投屏。 */
    if (g_bsd_rear_view_on) {
        g_bsd_rear_view_on = 0;
        if (g_bsd_rear_view_split) {
            g_bsd_rear_view_split = 0;
            g_bsd_rear_view_layout = 0;
            carplay_display_set_split(0, 720, 1);   /* 分屏未停显投屏，只需恢复满屏绘制 */
        } else {
            carplay_display_set_video_visible(1);
        }
    }

    /* 2026-11-27 修复"后视不拉起"：停掉预览层后必须把 previewMode 复位。
     * 原来这里只 hidePreview（只关 VO 层），previewMode 仍留着 REAR，
     * BSD 定时器的 get_preview_mode()!=NONE 拦截会让后视永远不拉起
     * （按键进过后视预览再离开必现）。 */
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.previewMode = PREVIEW_NONE;
    UNLOCK(g_dvr_dev.lock);

    pthread_mutex_unlock(&g_preview_ctl_lock);
    return ret;
}

/* 2026-11-09 BSD 报警后视浮层：在投屏画面上弹出后视，报警解除后收起重投屏画面。
 * 2026-11-24 分屏（split=1）：投屏矩形缩到 VO 下半段（LVGL 逻辑左半），后视占上半段，
 * 两块不重叠，因此不停显投屏通道。全屏模式（split=0）沿用原做法：
 * 后视预览固定在 layer 1，投屏层在 create 时挑选空闲层（通常是 layer 2），
 * z-order 更高；不停显投屏，后视层会被投屏画面整块盖住。
 * 停显只调 VO_HideChn，不销毁通道、不停解码，恢复 ShowChn 后立刻显示最新帧，
 * 不需要等下一个 IDR。幂等：已接管则直接返回，避免 100ms 定时器反复调 MPI。 */
/* 2026-11-27 按报警方向显示后视：
 *   layout 0 = 全屏后视（投屏停显，沿用原全屏逻辑）
 *   layout 1 = 后视左半 + 投屏右半（仅左侧来车）
 *   layout 2 = 后视右半 + 投屏左半（仅右侧来车）
 * 可重复调用：布局变化时原地重配，不闪回全屏。 */
int mppBsdRearViewShow(int layout)
{
    ERRORTYPE ret;

    if (layout < 0 || layout > 2)
        layout = 0;

    pthread_mutex_lock(&g_preview_ctl_lock);
    /* 定时器检查后，DVR 可能已经提交或完成了显示请求。 */
    pthread_mutex_lock(&preview_request_lock);
    bool pending = preview_pending != MPP_CMD_NONE;
    pthread_mutex_unlock(&preview_request_lock);
    if (pending || get_preview_mode() != PREVIEW_NONE || accPreparing()) {
        pthread_mutex_unlock(&g_preview_ctl_lock);
        return -1;
    }
    printf("[bsd_dbg] show req layout=%d on=%d cur=%d mvi=%d\n",
           layout, g_bsd_rear_view_on, g_bsd_rear_view_layout,
           (int)atomic_load(&vipp8_config.mVoFlag));
    /* 已显示且布局一致：幂等返回；布局不同则继续往下重配 */
    if (g_bsd_rear_view_on && g_bsd_rear_view_layout == layout) {
        pthread_mutex_unlock(&g_preview_ctl_lock);
        return 0;
    }
    if (!atomic_load(&vipp8_config.mVoFlag)) {
        /* 后路 VO 通道尚未就绪或已销毁。 */
        pthread_mutex_unlock(&g_preview_ctl_lock);
        return -1;
    }

    if (layout != 0) {
        /* 后视留在 CH0（VO 层号 1）：分屏时投屏层 A 已 HideChn，
         * CH0 只剩后视层（ovl 1280 / bld 720 → VSU 压 0.5625），完整铺满半屏。
         * 投屏层 B 在 CH1（独立 VSU），与本层互不影响。
         * layout=1（后视左半）→ 投屏右半；layout=2（后视右半）→ 投屏左半。 */
        int proj_right = (layout == 1) ? 1 : 0;
        int rear_y     = (layout == 1) ? 720 : 0;

        carplay_display_set_split(1, 720, proj_right);
        /* 2026-12-21：BSD 后视分屏需要在投屏期间显示后视层，临时放行预览互斥 */
        mppPreviewSetBypass(1);
        ret = showPreview(&vipp8_config, 720, 720, 0, rear_y);
        mppPreviewSetBypass(0);
        if (ret != SUCCESS) {
            carplay_display_set_split(0, 720, 1);
            pthread_mutex_unlock(&g_preview_ctl_lock);
            printf("%s: show rear preview (split) fail ret=0x%x\n", __func__, ret);
            return -1;
        }
    } else {
        /* 全屏后视：若之前处于分屏，先把层 B 收起恢复层 A，再停显投屏 */
        if (g_bsd_rear_view_on && g_bsd_rear_view_split)
            carplay_display_set_split(0, 720, 1);
        carplay_display_set_video_visible(0);
        /* 2026-12-21：全屏后视同样需要放行预览互斥 */
        mppPreviewSetBypass(1);
        ret = showPreview(&vipp8_config, 720, 1440, 0, 0);
        mppPreviewSetBypass(0);
        if (ret != SUCCESS) {
            carplay_display_set_video_visible(1);
            pthread_mutex_unlock(&g_preview_ctl_lock);
            printf("%s: show rear preview fail ret=0x%x\n", __func__, ret);
            return -1;
        }
    }

    g_bsd_rear_view_layout = layout;
    g_bsd_rear_view_split = (layout != 0);
    g_bsd_rear_view_on = 1;
    printf("[bsd_split] rear view show layout=%d (%s) rect=(0,%d,720,%d)\n",
           layout,
           layout == 0 ? "full" : (layout == 1 ? "rear-left" : "rear-right"),
           layout == 0 ? 0 : (layout == 1 ? 720 : 0),
           layout == 0 ? 1440 : 720);
    pthread_mutex_unlock(&g_preview_ctl_lock);
    return 0;
}

int mppBsdRearViewHide(void)
{
    pthread_mutex_lock(&g_preview_ctl_lock);
    printf("[bsd_dbg] hide req on=%d split=%d\n",
           g_bsd_rear_view_on, g_bsd_rear_view_split);
    if (!g_bsd_rear_view_on) {
        pthread_mutex_unlock(&g_preview_ctl_lock);
        return 0;
    }
    hidePreview(&vipp8_config);
    if (g_bsd_rear_view_split) {
        g_bsd_rear_view_split = 0;
        carplay_display_set_split(0, 720, 1);
        /* 2026-11-30：分屏退出也必须显式恢复投屏可见。
         * 否则"全屏后视 → 切分屏 → 退出"时 video_visible 仍为 0（全屏后视设的），
         * 恢复显示会被拦掉，表现为退出后投屏黑屏。 */
        carplay_display_set_video_visible(1);
        printf("[bsd_split] rear view hide, restore full projection\n");
    } else {
        carplay_display_set_video_visible(1);
    }
    g_bsd_rear_view_layout = 0;
    g_bsd_rear_view_on = 0;
    pthread_mutex_unlock(&g_preview_ctl_lock);
    return 0;
}

static bool tf_can_write(void) {
    enum tf_mount_state state = tf_mount_state();
    if (state == TF_WRITABLE && access("/dev/mmcblk0", F_OK) == 0) return true;
    printf("[storage] TF write blocked, mount=%d\n", state);
    sendMppWorkStaCmd(state == TF_READ_ONLY ? STA_ER_TF_WRITE : STA_ER_TFUMOUNT);
    return false;
}

static void handle_start_recording(void) {
    printf("%s:%d\n", __func__, __LINE__);

    /* 已在录像时忽略重复的启动命令：媒体库返回路径会"先停后启"连续入队，
     * 若停止恰好失败（REC 仍亮），重复启动会造成 AI/AENC/VENC 通道冲突 */
    if(get_recorder_mode() != RECORDER_NONE){
        printf("%s: already recording, skip\n", __func__);
        return;
    }

    /* 格式化进行中禁止启动录像：录像写卡会与格式化流程（卸载/写表/mkfs）
     * 冲突，导致设备忙、格式化失败或文件系统损坏 */
    if(tf_card_format_is_running()){
        printf("%s: formatting in progress, skip\n", __func__);
        return;
    }

    /* 2026-12-18：无摄像头时不启动录像（同紧急录像：VENC 无输入也能创建成功，
     * 会误报 STA_NOR_RECORDER 并生成空文件） */
    if(!getFrontCameraState() && !getRearCameraState()){
        printf("%s: no camera connected, skip\n", __func__);
        sendMppWorkStaCmd(STA_ER_RECORDER);
        return;
    }

    if (!tf_can_write()) return;
    atomic_fetch_add(&recording_session, 1);
    creatVideoPathAndPicPath();
    if(access(FRONT_VIDEO_PATH, F_OK) != 0 || access(REAR_VIDEO_PATH, F_OK) != 0){
        printf("video path does not exist!\n");
    }
    
    // if(!TFFreeMemDetection() && (getFrontQueueFileSize() == -1) && (getRearQueueFileSize() == -1)){
    if(!normalFreeMemDetection() && (getNormalFileSize() < REC_FREE_SPACE)){
        sendMppWorkStaCmd(STA_ER_NOTMEM);
        return;
    }else if(!normalFreeMemDetection() && (getNormalFileSize() > REC_FREE_SPACE)){
        deletFileInRecorderPath(REC_PATH);
    }

    int rectime = 0;
    LOCK(g_dvr_dev.lock);
    rectime = g_dvr_dev.nor_rectime;
    UNLOCK(g_dvr_dev.lock);
    
    vipp0_config.m_mux.mMaxFileDuration = rectime;
    vipp8_config.m_mux.mMaxFileDuration = rectime;

    /* 2026-10-12 兜底修复：参数异常（全 0）时主动重放一遍初始化序列再放行。
     * InitMppCameraData/setCameraConfigPara 均为纯内存赋值（无设备副作用），
     * 现场重放安全；若补放后仍全 0，则继续被下面的保险丝拦下（防止 Cedar assert）。 */
    if(vipp0_config.m_ai.mBitWidth == 0 || vipp0_config.m_ai.mSampleRate == 0 ||
       vipp0_config.m_aenc.mCodecType == 0){
        printf("cfgfix: camera config is zero, re-init front/rear...\n");
        pthread_mutex_lock(&g_preview_ctl_lock);
        InitMppCameraData(&vipp0_config);
        InitMppCameraData(&vipp8_config);
        setCameraConfigPara(&vipp0_config, 0, 0, 0);
        setCameraConfigPara(&vipp8_config, 8, (int)g_sys_Data.dvr_dev_set.rearCameraImage, 0);
        pthread_mutex_unlock(&g_preview_ctl_lock);
        printf("cfgfix(done): ai.bw=%d ai.sr=%d aenc=0x%x\n",
               vipp0_config.m_ai.mBitWidth, vipp0_config.m_ai.mSampleRate,
               vipp0_config.m_aenc.mCodecType);
    }

    /* 保险丝：参数未初始化（全 0）时绝不进入 startRecording，防止 Cedar assert abort */
    if(vipp0_config.m_ai.mBitWidth == 0 || vipp0_config.m_ai.mSampleRate == 0 ||
       vipp0_config.m_aenc.mCodecType == 0){
        printf("%s: camera config not initialized, skip recording!\n", __func__);
        sendMppWorkStaCmd(STA_ER_RECORDER);
        return;
    }

    /* ★ 看门狗：从这里开始监控（startRecording 会进 SDK，存在无超时等待风险）。
     * 只覆盖真正会阻塞的段，前面的 TF/内存等快检查不监控，减少误报。 */
    mppWdBegin("startRecording");
    ERRORTYPE ret = startRecording(&vipp0_config, FRONT_VIDEO_PATH);
    if(ret != SUCCESS){
        mppWdEnd();
        sendMppWorkStaCmd(STA_ER_RECORDER);
        return;
    }
    ret = startRecording(&vipp8_config, REAR_VIDEO_PATH);
    if(ret != SUCCESS){
        mppWdEnd();
        stopRecording(&vipp0_config);
        sendMppWorkStaCmd(STA_ER_RECORDER);
        return;
    }

    LOCK(g_dvr_dev.lock);
    g_dvr_dev.recorderMode = RECORDER_NORMAL;
    g_dvr_dev.rec_status = 1;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(STA_NOR_RECORDER);
    mppWdEnd();

}

/* 2026-11-18：停止录像后的刷盘 sync() 改为异步执行。
 * 现场日志（26.11.16-卡屏-中后日志.log）：打印 "[stop] enter sync" 之后再也
 * 没有 "exit sync"，看门狗报 15s/25s 未恢复。本机单文件 98~113MB 连续写，
 * 内核脏页多，sync() 在慢速 TF 卡上可阻塞数十秒，期间：
 *   1) MPP 工作线程被占住 → 录像停止状态无法回传；
 *   2) TF 卡 IO 被写满 → 进回放点播时解析 TS 极慢，起播要等很久；
 *   3) UI-ASYNC 队列打满 → 界面点按无响应，表现为"卡在列表界面一段时间"。
 * 数据安全性不变：两个录像文件在 stopRecording 内已由 muxer close+flush，
 * 这里只是把内核脏页落盘。互斥串行，避免连续停止时多次并发 sync。 */
static pthread_mutex_t g_sync_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_int pending_syncs;

bool mppSyncPending(void)
{
    return atomic_load(&pending_syncs) > 0;
}

static void *mppSyncThread(void *arg) {
    int round = (int)(intptr_t)arg;
    bool logs_only = round < 0;
    if (logs_only) round = -round;
    struct timespec a, b;
    pthread_mutex_lock(&g_sync_mutex);
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (round) printf("[acc] sync begin round=%d t=%lu scope=%s\n",
                      round, mppWdNowMs(), logs_only ? "logs" : "all");
    if (logs_only) log_sink_sync();
    else sync();
    clock_gettime(CLOCK_MONOTONIC, &b);
    pthread_mutex_unlock(&g_sync_mutex);
    atomic_fetch_sub(&pending_syncs, 1);
    printf("[stop-async] sync done in %ldms round=%d t=%lu\n",
           (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000),
           round, (unsigned long)b.tv_sec * 1000 + b.tv_nsec / 1000000);
    return NULL;
}

static void mppSyncAsync(int round) {
    pthread_t tid;
    pthread_attr_t attr;

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    atomic_fetch_add(&pending_syncs, 1);
    if (pthread_create(&tid, &attr, mppSyncThread, (void *)(intptr_t)round) != 0) {
        printf("[stop-async] create sync thread fail, sync inline\n");
        mppSyncThread((void *)(intptr_t)round);
    }
    pthread_attr_destroy(&attr);
}

static void stop_recording(int round) {
    printf("handle_stop_recording:%d\n", __LINE__);
    /* ★ 看门狗：整个停止流程纳入监控（这是历史上真正卡死的那条路径）。 */
    mppWdBegin("stopRecording");

    /* 给 muxer 消息线程留出处理积压的时间（切文件/删老文件/刷盘），
     * 降低 AW_MPI_MUX_StopChn 与切文件流程的竞态——该竞态会让停止失败
     * （表现：REC 图标不灭、格式化被入口拦截）。
     * 2026-11-12：原为固定 usleep(300000)，改为轮询 mux 消息线程忙标志：
     * 空闲时几乎零等待，只有确实在处理消息时才等，上限仍保持 300ms。 */
    int wait_ms = 0;
    while (isMuxMsgThreadBusy() && wait_ms < 300) {
        usleep(5000);
        wait_ms += 5;
    }
    if (wait_ms > 0) {
        printf("[stop] wait mux msg thread %dms\n", wait_ms);
    }

    struct timespec ts0, ts2;
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    ERRORTYPE ret = stopRecording(&vipp0_config);
    /* 2026-10-16 卡死定位探针：这条能区分"前路正常返回"与"卡死在前路内部"——
     * 现场日志（5.txt，15435 行）的卡死正是"后路 stopRecording 从未打印"，
     * 但当时无法判断前路到底返回了没有，导致卡点只能靠推断。 */
    printf("[stop] front stopRecording ret=0x%x round=%d t=%lu\n",
           ret, round, mppWdNowMs());
    if(ret != SUCCESS){
        mppWdEnd();
        sendMppWorkStaCmd(STA_ER_STOP_RECORDER);
        return;
    }
    ret = stopRecording(&vipp8_config);
    printf("[stop] rear  stopRecording ret=0x%x round=%d t=%lu\n",
           ret, round, mppWdNowMs());
    if(ret != SUCCESS){
        mppWdEnd();
        sendMppWorkStaCmd(STA_ER_STOP_RECORDER);
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &ts2);

    /* 2026-11-12：先置状态、通知 UI，再统一刷盘。
     * 2026-11-18：刷盘已改异步（见 mppSyncAsync），本函数不再阻塞在 sync() 上。 */
    printf("[stop] enter LOCK(g_dvr_dev.lock)\n");
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.recorderMode = RECORDER_NONE;
    g_dvr_dev.rec_status = 0;
    UNLOCK(g_dvr_dev.lock);

    printf("[stop] send STA_NOR_STOP_RECORDER, then async sync\n");
    sendMppWorkStaCmd(STA_NOR_STOP_RECORDER);

    /* 刷盘移到独立线程：停止流程立即返回，不再占用 MPP 工作线程与调用线程 */
    mppSyncAsync(round);

    clock_gettime(CLOCK_MONOTONIC, &ts2);
    long stop_ms = (ts2.tv_sec - ts0.tv_sec) * 1000 + (ts2.tv_nsec - ts0.tv_nsec) / 1000000;
    printf("[stop] handle_stop_recording done (sync async) total=%ldms\n", stop_ms);
    mppWdEnd();
}

static void handle_stop_recording(void) {
    if (get_recorder_mode() != RECORDER_NONE) stop_recording(0);
}

static void handle_start_urgent_recording(void) {
    if (get_recorder_mode() != RECORDER_NONE || tf_card_format_is_running()) return;
    printf("%s:%d\n", __func__, __LINE__);

    /* 2026-12-18：无摄像头时不启动紧急录像。
     * 现场问题：未插摄像头长按按键仍提示“开始紧急录制”。原因是 VENC 通道在没有
     * 有效输入时也能创建成功（只有 h264 ... indexType 告警），于是照常上报
     * STA_NOR_RECORDERURGENT，实际录不到内容。 */
    if(!getFrontCameraState() && !getRearCameraState()){
        printf("%s: no camera connected, skip\n", __func__);
        sendMppWorkStaCmd(STA_ER_RECORDERURGENT);
        return;
    }

    if (!tf_can_write()) return;
    atomic_fetch_add(&recording_session, 1);
    creatVideoPathAndPicPath();

    if(!urgentFreeMemDetection() && (getUrgentFileSize() < REC_FREE_SPACE)){
        sendMppWorkStaCmd(STA_ER_NOTMEM);
        return;
    }else if(!urgentFreeMemDetection() && (getUrgentFileSize() > REC_FREE_SPACE)){
        deletFileInRecorderPath(U_REC_PATH);
    }

    int rectime = 0;
    LOCK(g_dvr_dev.lock);
    rectime = g_dvr_dev.urgent_rectime;
    UNLOCK(g_dvr_dev.lock); 
    vipp0_config.m_mux.mMaxFileDuration = rectime;
    vipp8_config.m_mux.mMaxFileDuration = rectime;

    ERRORTYPE ret = startRecording(&vipp0_config, FRONT_VIDEO_URGENT_PATH);
    if(ret != SUCCESS){
        sendMppWorkStaCmd(STA_ER_RECORDERURGENT);
        return;
    }
    ret = startRecording(&vipp8_config, REAR_VIDEO_URGENT_PATH);
    if(ret != SUCCESS){
        stopRecording(&vipp0_config);
        sendMppWorkStaCmd(STA_ER_RECORDERURGENT);
        return;
    }
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.recorderMode = RECORDER_URGENT;
    g_dvr_dev.rec_status = 1;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(STA_NOR_RECORDERURGENT);
}

static void switch_recording_mode(recorder_mode target)
{
    bool urgent = target == RECORDER_URGENT;
    recorder_mode source = urgent ? RECORDER_NORMAL : RECORDER_URGENT;
    /* 命令排队期间可能已经停录或完成了相同切换。 */
    if (get_recorder_mode() != source || tf_card_format_is_running() || !tf_can_write())
        return;

    if (!(urgent ? urgentFreeMemDetection() : normalFreeMemDetection())) {
        uint64_t used = urgent ? getUrgentFileSize() : getNormalFileSize();
        if (used < REC_FREE_SPACE) {
            sendMppWorkStaCmd(STA_ER_NOTMEM);
            return;
        }
        deletFileInRecorderPath(urgent ? U_REC_PATH : REC_PATH);
    }

    mpp_work_sta failure = urgent ? STA_ER_RECORDERURGENT : STA_ER_RECORDER;
    if (changeVideoRecordingMode(&vipp0_config,
            urgent ? FRONT_VIDEO_URGENT_PATH : FRONT_VIDEO_PATH) != SUCCESS) {
        sendMppWorkStaCmd(failure);
        return;
    }
    if (changeVideoRecordingMode(&vipp8_config,
            urgent ? REAR_VIDEO_URGENT_PATH : REAR_VIDEO_PATH) != SUCCESS) {
        /* 前路已经切换，不能再以原模式继续双录。 */
        handle_stop_recording();
        sendMppWorkStaCmd(failure);
        return;
    }

    LOCK(g_dvr_dev.lock);
    g_dvr_dev.recorderMode = target;
    g_dvr_dev.rec_status = 1;
    UNLOCK(g_dvr_dev.lock);
    sendMppWorkStaCmd(urgent ? STA_NOR_RECORDERURGENT : STA_NOR_STOP_RECORDERURGENT);
}

static void handle_switch_to_urgent(void) {
    switch_recording_mode(RECORDER_URGENT);
}

static void handle_switch_to_normal(void) {
    switch_recording_mode(RECORDER_NORMAL);
}

static void handle_toggle_mute(void) {
    printf("%s:%d\n", __func__, __LINE__);

    recorder_mode mode;
    int mic_sw;
    LOCK(g_dvr_dev.lock);
    mode = g_dvr_dev.recorderMode;
    mic_sw = g_dvr_dev.mic_switch;
    UNLOCK(g_dvr_dev.lock); 
    if(mode != RECORDER_NORMAL && mode != RECORDER_URGENT){
        return;
    }

    ERRORTYPE ret = soundRecording(&vipp0_config, mic_sw);
    if(ret != SUCCESS){
        sendMppWorkStaCmd(STA_ER_MUTE);
        return;
    }
    ret = soundRecording(&vipp8_config, mic_sw);
    if(ret != SUCCESS){
        sendMppWorkStaCmd(STA_ER_MUTE);
        return;
    }
    sendMppWorkStaCmd(STA_NOR_MUTE);

}

static void handle_toggle_overlay(void) {
    printf("%s:%d\n", __func__, __LINE__);
    int sw;
    LOCK(g_dvr_dev.lock);
    sw = g_dvr_dev.time_mark_switch;
    UNLOCK(g_dvr_dev.lock); 

    timeMarkOverlay(&vipp0_config, sw);
    timeMarkOverlay(&vipp8_config, sw);
}

#if DVR_SHUTTER_AUDIO_ENABLE
/* 快门音播放：与 BSD 报警音共用 AO 通道，低优先级播放（不抢占报警音）。
 * 在本线程（非 LVGL 线程）调用，避免建 AO 通道的耗时造成界面卡顿。 */
static void shutter_sound_play(void) {
    MppVoPlayWacFileNoPreempt(DVR_SHUTTER_AUDIO_FILE_PATH, DVR_SHUTTER_AUDIO_VOLUME);
}
#endif

static void handle_take_picture(void) {
    printf("%s:%d\n", __func__, __LINE__);

    /* 2026-12-18：先校验摄像头在位。
     * 现场问题：未插摄像头时按键拍照仍提示“拍照成功”。原因有两层——
     * ① 本函数原先不校验摄像头，直接对两路 JPEG 通道 startTakePic；
     * ② 无输入时 VENC/JPEG 仍返回 SUCCESS（只打 F0 jpeg ... indexType 告警），
     *    于是照常上报 STA_NOR_TACKPIC 并弹出“拍照成功”，实际得到 0 字节文件。 */
    bool fCam = getFrontCameraState();
    bool rCam = getRearCameraState();
    if(!fCam && !rCam){
        printf("take_picture: no camera connected, ignored\n");
        return;     /* 不产生空 JPEG，也不提示成功 */
    }

    if( getTackPicProgess(&vipp0_config) == true) {
        return;
    }
    if( getTackPicProgess(&vipp8_config) == true) {
        return;
    }
    if (!tf_can_write()) return;
    creatVideoPathAndPicPath();
    // if(!TFFreeMemDetection() && (getFrontPicQueueFileSize() == -1) && (getRearPicQueueFileSize() == -1)){
    if(!picFreeMemDetection() && (getPicFileSize() < PIC_FREE_SPACE)){
        sendMppWorkStaCmd(STA_ER_NOTMEM);
        return;
    }else if(!picFreeMemDetection() && (getPicFileSize() > PIC_FREE_SPACE)){
        deletFileInRecorderPath(PIC_PATH);
    }

    
    /* 只对在位的那一路拍照：未接入的通道即使 startTakePic 成功，
     * 编码出来的是 0 字节/无效 JPEG（日志里的 "pic = 0 bytes"）。
     * 瞬时失败（通道忙）重试一次（startTakePic 幂等），尽量保证一次点击前后各得一张。 */
    ERRORTYPE ret = SUCCESS;
    if(fCam){
        ret = startTakePic(&vipp0_config);
        if(ret != SUCCESS){
            usleep(30000);
            ret = startTakePic(&vipp0_config);
            if(ret != SUCCESS){
                sendMppWorkStaCmd(STA_ER_TACKPIC);
                return;
            }
        }
    }
    if(rCam){
        ret = startTakePic(&vipp8_config);
        if(ret != SUCCESS){
            usleep(30000);
            ret = startTakePic(&vipp8_config);
            if(ret != SUCCESS){
                sendMppWorkStaCmd(STA_ER_TACKPIC);
                return;
            }
        }
    }
#if DVR_SHUTTER_AUDIO_ENABLE
    /* 2026-12-16 快门音：两路都启动成功后才播（拍照失败不响）；
     * 低优先级播放，BSD 报警音在播时自动跳过。 */
    shutter_sound_play();
#endif
    sendMppWorkStaCmd(STA_NOR_TACKPIC);
}

static void handle_tf_format(void){
    /* 格式化前必须先停录像：
     * ① 录像持续写卡时 wait_device_idle 等不到在途 IO 归零 → 格式化必失败（## device still busy）；
     * ② umount -l 无法真正卸载，write_mbr 会破坏在用文件系统
     *    （vfat errors=remount-ro → 后续写入全部 EROFS，录像/拍照全废）。
     * 本函数与 handle_stop_recording 同属 MppWorKMonitorThread，同步调用安全。 */
    recorder_mode mode = get_recorder_mode();
    if(mode == RECORDER_NORMAL || mode == RECORDER_URGENT){
        printf("tf_format: stop recording before format\n");
        handle_stop_recording();
        /* 等录像状态真正落到 NONE（停止失败则不继续，防止带伤格式化） */
        int wait_ms = 5000;
        while(wait_ms > 0 && get_recorder_mode() != RECORDER_NONE){
            usleep(100000);
            wait_ms -= 100;
        }
        if(get_recorder_mode() != RECORDER_NONE){
            printf("tf_format: recorder still running, abort format\n");
            sendMppWorkStaCmd(STA_ER_FORMAT);
            return;
        }
        usleep(500000); /* 留时间给文件关闭与回写，让在途 IO 归零 */
    }

    /* 通知文件扫描线程退出（释放卡上目录句柄），否则普通 umount 会 EBUSY。
     * 注意：不调 destoryMppFileQueue()（会清零容量统计 → 失败时误报无内存）。 */
    tf_remove_notify();
    usleep(300000);

    if (tf_card_format(MEDIA_TF_DEVICE, "SD_CARD", 1) == 0)
    {
        sendMppWorkStaCmd(STA_NOR_FORMAT);
    }else
    {
        sendMppWorkStaCmd(STA_ER_FORMAT);
    }
    
}

static void handle_create_vichn_rgn_orl(void){
    if (createViChnRgn_Orl(&vipp0_config) == 0)
    {
        sendMppWorkStaCmd(STA_NOR_CREATE_VICHN_RGN_ORL);
    }else
    {
        sendMppWorkStaCmd(STA_ER_CREATE_VICHN_RGN_ORL);
    }
    
}

static void handle_bsd_alarm_lv1_play(void){
    MppVoPlayWacFile(BSD_LV1_ALARM_AUDIO_FILE_PATH, BSD_ALARM_AUDIO_VOLUME);
}

static void handle_bsd_alarm_lv2_play(void){
    MppVoPlayWacFile(BSD_LV2_ALARM_AUDIO_FILE_PATH, BSD_ALARM_AUDIO_VOLUME);   
}

static void handle_bsd_alarm_stop(void){
    MppVoStopWacFile();
}

static void handle_viidure_create(void){
    viidure_service();  
}

static void handle_statebar_create(void){
    createStateBarMonitor();  
}


CommandHandler g_commandHandlers[MPP_CMD_COUNT] = {
    [MPP_CMD_NONE]                  = NULL,  // 无操作
    [MPP_CMD_RECORDER_START]       = handle_start_recording,
    [MPP_CMD_RECORDER_STOP]        = handle_stop_recording,
    [MPP_CMD_RECORDER_URGENT_START] = handle_start_urgent_recording,
    [MPP_CMD_RECORDER_SWITCH_TO_URGENT]      = handle_switch_to_urgent,
    [MPP_CMD_RECORDER_SWITCH_TO_NORMAL]      = handle_switch_to_normal,
    [MPP_CMD_MUTE_TOGGLE]           = handle_toggle_mute,
    [MPP_CMD_OVERLAY_TOGGLE]        = handle_toggle_overlay,
    [MPP_CMD_TAKE_PICTURE]          = handle_take_picture,
    [MPP_CMD_TF_ER_FORMAT]          = handle_tf_format,
    [MPP_CMD_BSD_ALARM_LV1]          = handle_bsd_alarm_lv1_play,
    [MPP_CMD_BSD_ALARM_LV2]          = handle_bsd_alarm_lv2_play,
    [MPP_CMD_BSD_ALARM_STOP]         = handle_bsd_alarm_stop,
    [MPP_CMD_VIIDURE_CREATE]          = handle_viidure_create,
    [MPP_CMD_STATEBAR_CREATE]          = handle_statebar_create,
    // [MPP_CMD_CREATE_VICHN_RGN_ORL]          = handle_create_vichn_rgn_orl,
};

static void *MppWorKMonitorThread(void *arg)
{
    thread_map_log("MppWorKMonitorThread");
    message_queue_t *mq = arg;

    while (atomic_load(&mppWorkThreadRunning)) {

        message_t msg;
        if (get_message(mq, &msg) == 0) {

            if (msg.command == MPP_CMD_EXIT_THREAD) {
                printf("MppWorkThread exit\n");
                break;
            }

            if (msg.command == MPP_CMD_CREATE_VICHN_RGN_ORL) {
            
                int index = msg.para0;
                hz_rect *box = msg.mpData;

                if(box == NULL){
                    setRearViChnRgn_OrlDisplayAttr(index, 0, 0, 0, 0, false);
                }else{
                    setRearViChnRgn_OrlDisplayAttr(index, box->X, box->Y, box->Width, box->Height, true);
                    free(box);
                }

                continue;
            }

            if (msg.command == MPP_CMD_WRITE_FAILED) {
                if (msg.para0 == atomic_load(&recording_session) &&
                    get_recorder_mode() != RECORDER_NONE) {
                    printf("[storage] write failed, stop both recorders\n");
                    handle_stop_recording();
                    sendMppWorkStaCmd(STA_ER_TF_WRITE);
                }
                continue;
            }
            if (msg.command == MPP_CMD_ACC_STOP) {
                if (!accStopRequested(msg.para0)) {
                    accStopComplete(msg.para0, false);
                    continue;
                }
                printf("[acc] MPP stop begin round=%d ticket=%d t=%lu\n",
                       msg.para1, msg.para0, mppWdNowMs());
                pthread_mutex_lock(&g_preview_ctl_lock);
                take_preview_request();
                bool ok = !tf_card_format_is_running() && stop_previews(true);
                pthread_mutex_unlock(&g_preview_ctl_lock);
                if (ok && accStopRequested(msg.para0)) {
                    if (get_recorder_mode() != RECORDER_NONE)
                        stop_recording(msg.para1);
                    else
                        mppSyncAsync(-msg.para1); /* 未在录像时只刷日志，仍由 ACC 等待 */
                }
                ok = ok && get_recorder_mode() == RECORDER_NONE;
                printf("[acc] MPP stop ticket=%d ok=%d round=%d t=%lu\n",
                       msg.para0, ok, msg.para1, mppWdNowMs());
                accStopComplete(msg.para0, ok);
                continue;
            }
            if (msg.command == MPP_CMD_ACC_START_RECORDING) {
                int round = msg.para1;
                bool ok = false;
                printf("[acc] record begin round=%d t=%lu\n", round, mppWdNowMs());
                if (!accPreparing()) {
                    bool was_recording = get_recorder_mode() != RECORDER_NONE;
                    if (!was_recording) handle_start_recording();
                    ok = get_recorder_mode() != RECORDER_NONE;
                    if (ok && !was_recording) {
                        handle_toggle_mute();
                        handle_toggle_overlay();
                    }
                }
                printf("[acc] record done round=%d ok=%d t=%lu\n", round, ok, mppWdNowMs());
                accRecordComplete(round, ok);
                continue;
            }
            if (accPreparing() && msg.command == MPP_CMD_TF_ER_FORMAT) {
                sendMppWorkStaCmd(STA_ER_FORMAT);
                continue;
            }
            if (accPreparing() &&
                (msg.command == MPP_CMD_RECORDER_START ||
                 msg.command == MPP_CMD_RECORDER_URGENT_START ||
                 msg.command == MPP_CMD_RECORDER_SWITCH_TO_URGENT ||
                 msg.command == MPP_CMD_RECORDER_SWITCH_TO_NORMAL))
                continue;
            if (msg.command > 0 && msg.command < MPP_CMD_COUNT) {
                CommandHandler handler = g_commandHandlers[msg.command];
                if (handler) {
                    /* 2026-10-16 卡死定位探针：原实现只调用 handler、不打印命令号，导致
                     * "首行不打印的 handler"一旦卡住，日志上完全无线索（工作线程卡死后无法
                     * 定位是哪条命令）。加这两行后，卡死时最后一条 exec 即指认凶手。
                     * 注：RGN_ORL 命令在循环内联处理（本文件 :660-671，BSD 障碍物更新可能
                     * 高频），故不在该路径打印，避免刷屏。 */
                    printf("[mppcmd] exec cmd=%d\n", msg.command);
                    handler();
                    printf("[mppcmd] done cmd=%d\n", msg.command);
                } else {
                    printf("NULL handler for cmd=%d\n", msg.command);
                }
            }
        } else {
            TMessage_WaitQueueNotEmpty(mq, 0);
        }
    }
    return NULL;
}

int createMppWorkThread(void){
    if(message_create(&mppWorkQueue) < 0){
        printf("message create mppWorkQueue fail\n");
        return -1;
    }
    if(message_create(&mppWorkStaQueue) < 0){
        printf("message create mppWorkStaQueue fail\n");
        message_destroy(&mppWorkQueue);
        return -1;
    }
    atomic_store(&mppWorkThreadRunning, true);
    if (pthread_create(&preview_thread, NULL, preview_worker, NULL) != 0) {
        atomic_store(&mppWorkThreadRunning, false);
        printf("preview_worker create failed\n");
        message_destroy(&mppWorkQueue);
        message_destroy(&mppWorkStaQueue);
        return -1;
    }
    if(pthread_create(&mppWorkThreadId, NULL, MppWorKMonitorThread, (void *)&mppWorkQueue) != 0){
        stop_preview_worker();
        printf("MppWorKMonitorThread fail\n");
        message_destroy(&mppWorkQueue);
        message_destroy(&mppWorkStaQueue);
        return -1;
    }else{
        printf("MppWordMonitorThread success!\n");
        return 0;
    }
}

void destoryMppWorkThread(void)
{
    if (!atomic_load(&mppWorkThreadRunning)) {
        return;
    }

    /* 1. 先通知线程退出 */
    sendMppWorkCmd(MPP_CMD_EXIT_THREAD);
    stop_preview_worker();

    /* 2. 等待线程真正退出（避免 detach + 立即 free） */
    pthread_join(mppWorkThreadId, NULL);

    /* 3. 再销毁资源 */
    message_destroy(&mppWorkQueue);
    message_destroy(&mppWorkStaQueue);

    if (DVRstaTimer) {
        lv_timer_del(DVRstaTimer);
        DVRstaTimer = NULL;
    }
}

void recorder_status_timer(lv_timer_t *timer){
    
    keyLedRecordTick();

    int rec_start_sec = 0;
    int rectime = 0;
    LOCK(g_dvr_dev.lock);
    rec_start_sec = g_dvr_dev.g_rec_start_sec;
    rectime = g_dvr_dev.recorderTime;
    UNLOCK(g_dvr_dev.lock);
    time_t now = time(NULL);
    int sec = (int)(now - rec_start_sec);
    if(sec < 0) sec = 0;

    if(sec >= rectime){
        rec_start_notify();
    }
 
    int m = sec / 60;
    int s = sec % 60;


    if(lv_obj_is_valid(guider_ui.screen_img_rec)){
        /* 2026-12-18：录像中闪烁，但双路摄像头都拔出时必须常隐。
         * 原实现无条件取反可见性，STA_CAMERA_NOTCONNECT 隐藏后下一秒又被
         * 本定时器翻回来，表现为“两路都拔了图标还常显/还在闪”。 */
        if(!getFrontCameraState() && !getRearCameraState()){
            if(!lv_obj_has_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN))
                lv_obj_add_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
        }else if(lv_obj_has_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN)){
            lv_obj_clear_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
        }else{
            lv_obj_add_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
        }
    }

	/* 2026-10-12 堆损坏根因修复：原先只校验 screen_DVR_label_Front 一个对象，
	 * 却连带写 Front1/Rear/Rear1。DVR 屏幕销毁后这几个指针全部悬垂，而本定时器
	 * 录像期间每秒执行一次，等于每秒向已释放内存写一次（改坏 LVGL 堆块头 ->
	 * lv_tlsf_check #873 / block_trim_free #717 断言、媒体库切 tab 卡死）。
	 * 现在每个对象单独校验，任一无效就跳过对应写入。 */
	TTime time;
	memset(&time, 0, sizeof(time));
	RtcGetTime2C(&time);
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Front1)) {
		char secondstr[10];
		snprintf(secondstr, sizeof(secondstr), "%02d:%02d", m, s);
		lv_label_set_text(guider_ui.screen_DVR_label_Front1, secondstr);
	}
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Rear1)) {
		char secondstr[10];
		snprintf(secondstr, sizeof(secondstr), "%02d:%02d", m, s);
		lv_label_set_text(guider_ui.screen_DVR_label_Rear1, secondstr);
	}
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Front)) {
		char Timestr[64];
		/* 2026-10-13：一律用 snprintf。原文 sprintf 无长度上限，翻译文本变长即栈溢出。 */
		snprintf(Timestr, sizeof(Timestr), "%d/%d/%d %02d:%02d:%02d\n%s",time.nYear,time.nMonth,time.nDay, time.nHour, time.nMinute, time.nSecond, get_string_for_language(g_sys_Data.current_language, "dvr_txt_front"));
		lv_label_set_text(guider_ui.screen_DVR_label_Front, Timestr);
	}
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Rear)) {
		char Timestr[64];
		snprintf(Timestr, sizeof(Timestr), "%d/%d/%d %02d:%02d:%02d\n%s",time.nYear,time.nMonth,time.nDay, time.nHour, time.nMinute, time.nSecond, get_string_for_language(g_sys_Data.current_language, "dvr_txt_rear"));
		lv_label_set_text(guider_ui.screen_DVR_label_Rear, Timestr);
	}
	/* 2026-10-13 卡死定位：录像状态定时器（1s）内所有 label 写完后探一次 */
	MPP_MEM_CHECK("recorder_status_labels");

}

void clearRecorderStatu(void){
	/* 2026-10-12 堆损坏根因修复：同 recorder_status_timer，原先只校验
	 * screen_DVR_label_Front 一个对象却写另外三个。停止录像（进媒体库会触发）
	 * 时 DVR 屏幕可能已销毁，写悬垂指针会改坏 LVGL 堆。逐对象校验。 */
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Front))
		lv_label_set_text(guider_ui.screen_DVR_label_Front, get_string_for_language(g_sys_Data.current_language,"dvr_txt_front"));
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Front1))
		lv_label_set_text(guider_ui.screen_DVR_label_Front1, "");
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Rear))
		lv_label_set_text(guider_ui.screen_DVR_label_Rear, get_string_for_language(g_sys_Data.current_language,"dvr_txt_rear"));
	if(lv_obj_is_valid(guider_ui.screen_DVR_label_Rear1))
		lv_label_set_text(guider_ui.screen_DVR_label_Rear1, "");
    if(lv_obj_is_valid(guider_ui.screen_img_rec)){
        if(getFrontCameraState() || getRearCameraState()){
            if(lv_obj_has_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
        }
    }

    lv_obj_t *cur = lv_scr_act();
    /* 2026-10-12 卡死排查：screen_img_rec 可能已随录像界面销毁（悬垂指针），
     * 直接 has_flag/add_flag 会读写已释放内存（LVGL 堆损坏源之一），必须做有效性检查 */
    if(cur == guider_ui.screen_MediaLibrary && lv_obj_is_valid(guider_ui.screen_img_rec)){
        if(!lv_obj_has_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN)){
            lv_obj_add_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
        }
    }

    MPP_MEM_CHECK("clearRecorderStatu");
}

void *mpp_work_state_timer_cbk(lv_timer_t *timer){
    lv_obj_t* current_screen = lv_scr_act();
    message_t stCmdMsg;

    if(0 == get_message(&mppWorkStaQueue, &stCmdMsg)){
        switch(stCmdMsg.command){
            case STA_NOR_PREVIRW:
            printf("STA_NOR_PREVIRW\n");
            prviewModeLabelDash(get_preview_mode());
            break;
            case STA_ER_PREVIRW:
            printf("STA_ER_PREVIRW\n");
            break;
            case STA_NOR_RECORDER:
            printf("STA_NOR_RECORDER\n");
            rec_start_notify();
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)){
                lv_obj_add_state(guider_ui.screen_DVR_btn_recorder, LV_STATE_CHECKED);
                show_label_with_timer(guider_ui.screen_DVR_label_Popup, "dvr_txt_startRecorder", 1000);
            }
            if(DVRstaTimer != NULL){
                lv_timer_del(DVRstaTimer);
                DVRstaTimer = NULL;	
            }		
			clearRecorderStatu();
            if(DVRstaTimer == NULL) DVRstaTimer = lv_timer_create(recorder_status_timer, 1000, NULL); 
            break;
            case STA_ER_RECORDER:
            printf("STA_ER_RECORDER\n");
            break;
            case STA_ER_TF_WRITE:
            if (is_popup_visible_v8()) close_popup_v8();
            show_popup_simple_v8(g_sys_Data.current_language == LANG_CHINESE ? "存储卡写入失败" :
                                 g_sys_Data.current_language == LANG_CHINESE_FT ? "記憶卡寫入失敗" :
                                 "SD card write failed");
            break;
            case STA_NOR_STOP_RECORDER:
            keyLedSyncAcc();
            printf("STA_NOR_STOP_RECORDER\n");
            rec_stop_notify();
            if(current_screen == guider_ui.screen_DVR && lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)){
                lv_obj_clear_state(guider_ui.screen_DVR_btn_recorder, LV_STATE_CHECKED);
                show_label_with_timer(guider_ui.screen_DVR_label_Popup, "dvr_txt_stopRecorder", 1000);
            }

            if(DVRstaTimer != NULL){
                lv_timer_del(DVRstaTimer);
                DVRstaTimer = NULL;	
            }
            clearRecorderStatu();
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_lock)) lv_obj_clear_state(guider_ui.screen_DVR_btn_lock, LV_STATE_CHECKED);
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)) lv_obj_clear_state(guider_ui.screen_DVR_btn_recorder, LV_STATE_CHECKED);
            MPP_MEM_CHECK("STA_NOR_STOP_RECORDER");
            break;
            case STA_ER_STOP_RECORDER:
            printf("STA_ER_STOP_RECORDER\n");
            break;
            case STA_NOR_RECORDERURGENT:
            printf("STA_NOR_RECORDERURGENT\n");
            rec_start_notify();
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"dvr_txt_startUrgentRecorder"));
            
            if(DVRstaTimer != NULL){
                lv_timer_del(DVRstaTimer);
                DVRstaTimer = NULL;	
            }		
			clearRecorderStatu();
            if(DVRstaTimer == NULL) DVRstaTimer = lv_timer_create(recorder_status_timer, 1000, NULL); 

			if(lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)) lv_obj_add_state(guider_ui.screen_DVR_btn_recorder, LV_STATE_CHECKED);
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_lock)) lv_obj_add_state(guider_ui.screen_DVR_btn_lock, LV_STATE_CHECKED);
            break;
            case STA_ER_RECORDERURGENT:
            printf("STA_ER_RECORDERURGENT\n");
            break;
            case STA_NOR_STOP_RECORDERURGENT:
            printf("STA_NOR_STOP_RECORDERURGENT\n");
            /* 只是切回普通录像，保留录像计时及按键灯闪烁。 */
            rec_start_notify();
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"dvr_txt_stopUrgentRecorder"));
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_lock)) lv_obj_clear_state(guider_ui.screen_DVR_btn_lock, LV_STATE_CHECKED);
            break;
            case STA_NOR_MUTE:
            printf("STA_NOR_MUTE\n");
            break;
            case STA_ER_MUTE:
            printf("STA_ER_MUTE\n");
            break;
            case STA_NOR_OVERLAY:
            printf("STA_NOR_OVERLAY\n");
            break;
            case STA_ER_OVERLAY:
            printf("STA_ER_OVERLAY\n");
            break;
            case STA_NOR_TACKPIC:
            printf("STA_NOR_TACKPIC\n");
            /* 2026-10-13 卡死定位：拍照完成弹窗前后各探一次。
             * 10-13"点击拍照卡死"就发生在这一路径（remove_free_block 断言前 1.4s
             * 窗口内原本没有任何探针，无法判定损坏点）。 */
            MPP_MEM_CHECK("STA_NOR_TACKPIC_pre");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"dvr_txt_tackpic"));
            MPP_MEM_CHECK("STA_NOR_TACKPIC_post");
            break;
            case STA_ER_TACKPIC:
            printf("STA_ER_TACKPIC\n");
            break;
            case STA_ER_TFUMOUNT:
            printf("STA_ER_TFUMOUNT\n");
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_lock)) lv_obj_clear_state(guider_ui.screen_DVR_btn_lock, LV_STATE_CHECKED);
            if(lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)) lv_obj_clear_state(guider_ui.screen_DVR_btn_recorder, LV_STATE_CHECKED);
			show_label_with_timer(guider_ui.screen_DVR_label_Popup, "dvr_set_txt_tfDetected", 1000);
            break;
            case STA_ER_NOTMEM:
            printf("STA_ER_NOTMEM\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_TFNotFreeMem"));
            break;
            case STA_NOR_FORMAT:
                formatSuccessWindow();
            break;
            case STA_ER_FORMAT:
                formatFailWindow();
            break;
            default:
            break;
        }
    }else{
        
    }
}

preview_mode get_preview_mode(){
    LOCK(g_dvr_dev.lock);
    preview_mode mode = g_dvr_dev.previewMode;
    UNLOCK(g_dvr_dev.lock);
    return mode;
}

recorder_mode get_recorder_mode(){
    LOCK(g_dvr_dev.lock);
    recorder_mode mode = g_dvr_dev.recorderMode;
    UNLOCK(g_dvr_dev.lock);
    return mode;
}

int get_normal_recorder_time(){
    LOCK(g_dvr_dev.lock);
    int time = g_dvr_dev.nor_rectime;
    UNLOCK(g_dvr_dev.lock);
    return time;
}

int get_urgent_recorder_time(){
    LOCK(g_dvr_dev.lock);
    int time = g_dvr_dev.urgent_rectime;
    UNLOCK(g_dvr_dev.lock);
    return time;
}

void set_normal_recorder_time(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.nor_rectime = data;
    UNLOCK(g_dvr_dev.lock);
}

void set_urgent_recorder_time(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.urgent_rectime = data;
    UNLOCK(g_dvr_dev.lock);
}

int get_mic_switch(void){
    int sw = 0;
    LOCK(g_dvr_dev.lock);
    sw = g_dvr_dev.mic_switch;
    UNLOCK(g_dvr_dev.lock);
    return sw;
}

void set_mic_switch(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.mic_switch = data;
    UNLOCK(g_dvr_dev.lock);
}

int get_time_mark_switch(void){
    int sw = 0;
    LOCK(g_dvr_dev.lock);
    sw = g_dvr_dev.time_mark_switch;
    UNLOCK(g_dvr_dev.lock);
    return sw;
}

void set_time_mark_switch(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.time_mark_switch = data;
    UNLOCK(g_dvr_dev.lock);
}

int get_speed_unit(void){
    int data = 0;
    LOCK(g_dvr_dev.lock);
    data = g_dvr_dev.speed_unit;
    UNLOCK(g_dvr_dev.lock);
    return data;
}

void set_speed_unit(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.speed_unit = data;
    UNLOCK(g_dvr_dev.lock);
}

int get_speed_osd_switch(void){
    int sw = 0;
    LOCK(g_dvr_dev.lock);
    sw = g_dvr_dev.speed_osd_switch;
    UNLOCK(g_dvr_dev.lock);
    return sw;
}

void set_speed_osd_switch(int data){
    LOCK(g_dvr_dev.lock);
    g_dvr_dev.speed_osd_switch = data;
    UNLOCK(g_dvr_dev.lock);
}

int get_recorder_time(void){
    int data = 0;
    LOCK(g_dvr_dev.lock);
    data = g_dvr_dev.recorderTime - g_dvr_dev.g_rec_start_sec;
    UNLOCK(g_dvr_dev.lock);
    return data;
}

int get_recorder_status(void){
    int data = 0;
    LOCK(g_dvr_dev.lock);
    data = g_dvr_dev.rec_status;
    UNLOCK(g_dvr_dev.lock);
    return data;
}

void initConfig_StartCarema(){
    CreateMsgQueueThread();
    InitMppCameraData(&vipp0_config);
    InitMppCameraData(&vipp8_config);
    setCameraConfigPara(&vipp0_config, 0, 0, 0);
    setCameraConfigPara(&vipp8_config, 8, (int)g_sys_Data.dvr_dev_set.rearCameraImage, 0);
    createViDev(&vipp0_config);
    createViDev(&vipp8_config);
    createViChnRgn_Orl(&vipp8_config);
    createGetCsiFrameThread(&vipp0_config);
    createGetCsiFrameThread(&vipp8_config);

    startPreview(&vipp0_config, 720,1440,0,0);
    startPreview(&vipp8_config, 720,1440,0,0);
}

/* ---------------- 录风者 RTSP 服务按需启停（2026-10-20） ----------------
 * 需求：点击“录风者”才启动 RTSP 推流；切换到 CarPlay/AndroidAuto/HiCar 即销毁
 *（与 HiCar “点击对应服务才 init/restart”一致）。
 * 为什么放独立线程：
 *   启动要等 wlan0 拿到 IP（最长 60s）并创建两路 960x544 VENC；
 *   停止要 pthread_join 取流线程（线程内 GetStream 超时 1s）、销毁 VENC、关 8554。
 *   两者都会阻塞 LVGL 线程，故采用“期望状态 + 常驻控制线程”：
 *   点击只改 g_rtspDesired 并唤醒，由控制线程串行执行，快速连点也不会起停打架
 *   （最后一次点击胜出）。 */
static pthread_mutex_t g_rtspCtlLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_rtspCtlCond = PTHREAD_COND_INITIALIZER;
static int g_rtspCtlStarted = 0;   /* 控制线程是否已创建 */
static int g_rtspDesired     = 0;  /* 1 = 应运行 */
static int g_rtspRunning     = 0;  /* 1 = 已创建（两路中至少一路成功） */

/* 等待 wlan0(AP) 拿到 IP：RTSP 服务绑定 wlan0 地址，
 * 若 AP(hostapd/ifconfig 192.168.1.1) 尚未就绪，rtsp_open 读不到 IP 会直接失败。 */
static int wlan0_ip_ready(void){
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "wlan0", IFNAMSIZ - 1);
    int ok = (ioctl(fd, SIOCGIFADDR, &ifr) == 0);
    close(fd);
    return ok;
}

static void *rtspServiceCtlThread(void *arg){
    thread_map_log("rtspServiceCtl");
    (void)arg;
    int chOn[2] = {0, 0};

    for (;;) {
        pthread_mutex_lock(&g_rtspCtlLock);
        while (g_rtspDesired == g_rtspRunning)
            pthread_cond_wait(&g_rtspCtlCond, &g_rtspCtlLock);
        int want = g_rtspDesired;
        pthread_mutex_unlock(&g_rtspCtlLock);

        if (want) {
            /* 等 AP 就绪；等待期间用户已切走（desired 变 0）则放弃启动 */
            int i;
            for (i = 0; i < 120; i++){          /* 最多等 60s */
                pthread_mutex_lock(&g_rtspCtlLock);
                int still = g_rtspDesired;
                pthread_mutex_unlock(&g_rtspCtlLock);
                if (!still || wlan0_ip_ready())
                    break;
                usleep(500000);
            }
            int ok = 0;
            if (wlan0_ip_ready()) {
                printf("[RTSP] start service on demand (8554 ch0/ch1)\n");
                chOn[0] = (createRtspService(&vipp0_config, 0) == SUCCESS);
                chOn[1] = (createRtspService(&vipp8_config, 1) == SUCCESS);
                ok = chOn[0] || chOn[1];
                /* 录风者 HTTP（80）与 RTSP 同生命周期：RTSP 没起来就不对外开 HTTP，
                 * 避免 App 连上却看不到画面；起来了才允许 App 轮询/拉缩略图/回放 */
                int http_ok = ok ? (viidure_service_start() == 0) : 0;
                printf("[RTSP] start done, ch0=%d ch1=%d http=%d\n", chOn[0], chOn[1], http_ok);
            } else {
                printf("[RTSP] wlan0 no ip or canceled, skip start\n");
            }
            pthread_mutex_lock(&g_rtspCtlLock);
            g_rtspRunning = ok;
            if (!ok)
                g_rtspDesired = 0;   /* 启动失败：复位期望，允许下次点击重试 */
            pthread_mutex_unlock(&g_rtspCtlLock);
        } else {
            printf("[RTSP] stop service on demand\n");
            if (chOn[0]) destoryRtspService(&vipp0_config);
            if (chOn[1]) destoryRtspService(&vipp8_config);
            chOn[0] = chOn[1] = 0;
            /* 同步释放 80 端口：切到 CarPlay/HiCar 后 App 无法再保持连接、轮询或拉图 */
            viidure_service_stop();
            printf("[RTSP] stop done\n");
            pthread_mutex_lock(&g_rtspCtlLock);
            g_rtspRunning = 0;
            pthread_mutex_unlock(&g_rtspCtlLock);
        }
    }
    return NULL;
}

/* 点击“录风者”：启动 RTSP 推流（幂等，非阻塞） */
void initMppRtspService(){
    pthread_mutex_lock(&g_rtspCtlLock);
    if (!g_rtspCtlStarted){
        pthread_t tid;
        if (pthread_create(&tid, NULL, rtspServiceCtlThread, NULL) == 0){
            pthread_detach(tid);
            g_rtspCtlStarted = 1;
        } else {
            pthread_mutex_unlock(&g_rtspCtlLock);
            printf("[RTSP] create control thread fail\n");
            return;
        }
    }
    g_rtspDesired = 1;
    pthread_cond_signal(&g_rtspCtlCond);
    pthread_mutex_unlock(&g_rtspCtlLock);
}

/* 切到其它互联服务（CarPlay/AndroidAuto/HiCar）：销毁 RTSP 推流（幂等，非阻塞） */
void destoryMppRtspService(){
    /* 2026-10-20：退出录风者时同步清掉“App 已连接”标志。
     * g_app_connected 原本只在创建引导页时清除，且收到任意 HTTP 请求就置 1，
     * 因此切到 CarPlay/HiCar 后连接页仍显示“已连接”。 */
    viidure_app_connected_clear();

    pthread_mutex_lock(&g_rtspCtlLock);
    if (!g_rtspCtlStarted){          /* 从未启动过，无需停止 */
        pthread_mutex_unlock(&g_rtspCtlLock);
        return;
    }
    g_rtspDesired = 0;
    pthread_cond_signal(&g_rtspCtlCond);
    pthread_mutex_unlock(&g_rtspCtlLock);
}

int setRearViChnRgn_OrlDisplayAttr(int OrlHandleIndex, int x, int y, unsigned int w, unsigned int h, bool show){
    return setViChnRgn_OrlDisplayAttr(&vipp8_config, OrlHandleIndex, x, y, w, h, show);
}

