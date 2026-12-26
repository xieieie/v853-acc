#include "stateBarMonitor.h"
#include "../ui_async.h"

#include "pthread.h"
#include "stdbool.h"
#include <stdint.h>
#include <time.h>
#include "cameraDetect.h"
#include "lvgl.h"
#include "gui_guider.h"
#include "mppWorkThread.h"
#include "tf_card.h"
#include "../../../../runcarplay/src/app/log/log_sink.h"
#include <unistd.h>


message_queue_t staMsgQueue;
static pthread_t staBarThreadId;
static bool staBarMonitorRuning; 
/* 2026-11-06 修复：staMsgQueue 由 createStateBarMonitor()（MPP_CMD_STATEBAR_CREATE 命令）
 * 里 message_create 初始化，而 state_bar_monitor_timer_cb 在 lvgl_main 里【先于该命令生效】
 * 被 lv_timer_create 注册（1000ms）。若 MPP 工作线程在 cmd=18(viidure) 里被阻塞超过 1s
 * （大容量刚格式化卡的 dev_init→GetDiskSpace→statvfs 触发内核全 FAT 扫描），cmd=19 迟迟
 * 不执行，定时器就会对【全零】的 message_queue_t 调用 get_message()：
 *   get_message 内部 list_empty 判断（head->next==head）对全零链表成立为“非空”，
 *   随后 list_first_entry(NULL) 得到 0xFFFFFFxx 的假指针并解引用 → SIGSEGV → 看门狗重启。
 * 用初始化标志把定时器挡在 message_create 之前，排队期间不再碰队列。 */
static volatile bool staMsgQueueInited = false;

static bool recorderFlag = false;

static bool er_format_TfCard = false;

/* 开机静默窗口：上电后 TP2804/VI 还没就绪，摄像头状态会先读成“未接入”、
 * 几秒后才变成“已接入”。窗口内只同步状态、不按沿弹窗，等窗口结束再按
 * “稳定后的真实状态”补一次上电提示：
 *   - 窗口结束时仍未接入 → 弹一次“XX断开”；
 *   - 窗口结束时已接入 → 不弹。
 * 这样“上电未接”与“运行中拔出”表现一致，而“上电已接”不会误弹。 */
#define CAM_BOOT_SETTLE_MS 6000

static uint64_t cam_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void create_format_popup(void);
static void destory_format_popup(void);

void *stateBarMonitorThread(void *arg){
    thread_map_log("stateBarMonitorThread");
    message_queue_t *msgQueue = (message_queue_t *)arg;
    bool TFmounted = false;
    bool read_only = false;
    bool ro_stop_sent = false;
    state_bar_event cmd;
    bool frontCamera = false;
    bool rearCamera = false;
    /* 首轮只做状态初始化 */
    bool camStateInited = false;
    /* 上电提示是否已处理完：静默窗口结束前，插拔沿只同步状态、不弹窗 */
    bool camBootNotified = false;
    /* 已经提示过"XX断开"：避免同一状态重复弹窗 */
    bool fRemoveNotified = false;
    bool rRemoveNotified = false;
    uint64_t camStartMs = cam_now_ms();
    while (staBarMonitorRuning)
    {
        message_t stCmdMsg;
        InitMessage(&stCmdMsg);
        //----camrea detect------
        recorder_mode recorderMode = get_recorder_mode();
        frontCameraDetect();
        rearCameraDetect();
        bool fNew = getFrontCameraState();
        bool rNew = getRearCameraState();
        bool firstPoll = !camStateInited;
        bool settled = (cam_now_ms() - camStartMs) >= CAM_BOOT_SETTLE_MS;
        if((frontCamera != fNew) || (rearCamera != rNew) || firstPoll){
            /* 先把沿算出来，再同步状态 */
            bool fRemoveEdge = (camStateInited && frontCamera && !fNew);
            bool rRemoveEdge = (camStateInited && rearCamera && !rNew);
            bool fInsertEdge = (camStateInited && !frontCamera && fNew);
            bool rInsertEdge = (camStateInited && !rearCamera && rNew);
            frontCamera = fNew;
            rearCamera = rNew;

            /* 状态同步消息：只更新状态条/录像图标，不弹窗 */
            if(frontCamera && rearCamera){
                stCmdMsg.command = STA_ALL_CAMERA_CONNECT;
            }else if(frontCamera == true && rearCamera == false){
                stCmdMsg.command = STA_F_CAMERA_CONNECT;
            }else if(frontCamera == false && rearCamera == true){
                stCmdMsg.command = STA_R_CAMERA_CONNECT;
            }else{
                recorderFlag = true;
                if(recorderMode == RECORDER_NORMAL || recorderMode == RECORDER_URGENT){
                    sendMppWorkCmd(MPP_CMD_RECORDER_STOP);
                }
                stCmdMsg.command = STA_CAMERA_NOTCONNECT;
            }
            putMessageWithData(msgQueue, &stCmdMsg);

            if(camBootNotified){
                /* 运行期：按“哪一路电平消失/出现”的边沿提示 */
                if(fRemoveEdge && !fRemoveNotified){
                    InitMessage(&stCmdMsg);
                    stCmdMsg.command = STA_F_CAMERA_REMOVE;
                    putMessageWithData(msgQueue, &stCmdMsg);
                    fRemoveNotified = true;
                }
                if(rRemoveEdge && !rRemoveNotified){
                    InitMessage(&stCmdMsg);
                    stCmdMsg.command = STA_R_CAMERA_REMOVE;
                    putMessageWithData(msgQueue, &stCmdMsg);
                    rRemoveNotified = true;
                }
                /* 插入提示放在状态消息之后，保证最终弹窗显示"已启用"而不是"已断开" */
                if(fInsertEdge){
                    InitMessage(&stCmdMsg);
                    stCmdMsg.command = STA_F_CAMERA_INSERT;
                    putMessageWithData(msgQueue, &stCmdMsg);
                    fRemoveNotified = false;
                }
                if(rInsertEdge){
                    InitMessage(&stCmdMsg);
                    stCmdMsg.command = STA_R_CAMERA_INSERT;
                    putMessageWithData(msgQueue, &stCmdMsg);
                    rRemoveNotified = false;
                }
            }else{
                /* 静默窗口内：只同步状态。窗口内若出现过插入沿，说明摄像头已接入，
                 * 后续不再补“断开”提示 */
                if(fInsertEdge) fRemoveNotified = false;
                if(rInsertEdge) rRemoveNotified = false;
            }
            camStateInited = true;
        }

        /* 静默窗口结束：按稳定后的真实状态补一次上电提示（每路最多一次） */
        if(!camBootNotified && settled){
            if(!frontCamera && !fRemoveNotified){
                InitMessage(&stCmdMsg);
                stCmdMsg.command = STA_F_CAMERA_REMOVE;
                putMessageWithData(msgQueue, &stCmdMsg);
                fRemoveNotified = true;
            }
            if(!rearCamera && !rRemoveNotified){
                InitMessage(&stCmdMsg);
                stCmdMsg.command = STA_R_CAMERA_REMOVE;
                putMessageWithData(msgQueue, &stCmdMsg);
                rRemoveNotified = true;
            }
            camBootNotified = true;
        }

        enum tf_mount_state mount = tf_mount_state();
        bool mounted = mount != TF_ABSENT && access("/dev/mmcblk0", F_OK) == 0;
        if((access("/dev/mmcblk0", F_OK) == 0) && !mounted && !er_format_TfCard){
            if(detect_tf_fs() != FS_VFAT){
                create_format_popup();
            }
            
            er_format_TfCard = true;
        }else if(mounted){
            er_format_TfCard = false;
        }
        if((access("/dev/mmcblk0", F_OK) != 0) && er_format_TfCard){
            destory_format_popup();
            er_format_TfCard = false;
        }

        //-----TF-------------------   
        if(TFmounted != mounted){

            TFmounted = mounted;
            printf("TF mountd state:%d\n", (int)TFmounted);

            recorderFlag = true;
            if(TFmounted){
                stCmdMsg.command = STA_TF_MOUNT;
                createQueueGetMppFileThread();
                
            }else{
                tf_remove_notify();
                if(recorderMode == RECORDER_NORMAL || recorderMode == RECORDER_URGENT){
                    printf("get_ui_state():%d\n",get_ui_state());
                    if(get_ui_state() == SYS_STATE_NORMAL)
                        sendMppWorkCmd(MPP_CMD_RECORDER_STOP);
                }
                stCmdMsg.command = STA_TF_UMOUNT;
                destoryMppFileQueue();
            }
            putMessageWithData(msgQueue, &stCmdMsg);
        }
        //-------------------------------------------------

        bool ro = mounted && mount == TF_READ_ONLY;
        if (ro != read_only) {
            read_only = ro;
            printf("[storage] TF read-only=%d\n", ro);
            if (ro && recorderMode == RECORDER_NONE) sendMppWorkStaCmd(STA_ER_TF_WRITE);
        }
        /* 只读切换可能发生在双路启动过程中，等录像状态发布后再停。 */
        if (!ro || recorderMode == RECORDER_NONE) ro_stop_sent = false;
        else if (!ro_stop_sent) {
            mppReportWriteFailure();
            ro_stop_sent = true;
        }
        if(!ro && getUpdataFlag() == true){
            if((frontCamera || rearCamera) && TFmounted) {
                if(recorderFlag){
                    recorderFlag = false;
                    /* 格式化进行中禁止自动录像：录像持有卡上文件会导致
                     * umount EBUSY，并写入尚未刷新的旧文件系统 */
                    if(g_sys_Data.dvr_dev_set.powerOnRecorder && recorderMode == RECORDER_NONE && !tf_card_format_is_running()){
                        if(get_ui_state() == SYS_STATE_NORMAL){
                            sendMppWorkCmd(MPP_CMD_RECORDER_START);
                            sendMppWorkCmd(MPP_CMD_MUTE_TOGGLE);
                            sendMppWorkCmd(MPP_CMD_OVERLAY_TOGGLE);
                        }
                    }
                }
            }
        }

        //---------------------

        usleep(300000);
        /* 周期性 sync() 已移除：拔卡瞬间 sync 会阻塞在内核 writeback 上（TF 卡 dirty 页无法回写）
         * 导致本线程乃至其他做 IO 的线程全部卡死。刷盘时机改为录像停止时（handle_stop_recording）。 */
    }
    printf("state bar monitor ending!\n");
    return;
}

int createStateBarMonitor(void){
    frontCameraDetectInit();
    rearCameraDetectInit();

    if(message_create(&staMsgQueue) < 0){
        printf("message_create staMsgQueue fail!\n");
        return -1;
    }
    /* 先置位再创建线程：原实现 pthread_create 之后才置 staBarMonitorRuning=true，
     * 新线程可能抢在赋值前进入 while(staBarMonitorRuning) 立即退出（竞态）。 */
    staBarMonitorRuning = true;
    if(pthread_create(&staBarThreadId, NULL, stateBarMonitorThread, &staMsgQueue) == 0){
        staMsgQueueInited = true;
        printf("pthread_create stateBarMonitorThread success!\n");
        pthread_detach(staBarThreadId);
        return 0;
    }else{
        staBarMonitorRuning = false;
        message_destroy(&staMsgQueue);
        printf("pthread_create stateBarMonitorThread fail!\n");
        return -1;
    }
}

void destoryStaBarMonitor(void){
    staBarMonitorRuning = false;
    if(staMsgQueueInited){
        staMsgQueueInited = false;
        message_destroy(&staMsgQueue);
    }
    frontCameraDetectDeinit();
    rearCameraDetectDeinit();
}

void state_bar_monitor_timer_cb(lv_timer_t *timer){
    lv_obj_t* current_screen = lv_scr_act();
    message_t stCmdMsg;
    /* 队列尚未由 createStateBarMonitor() 创建时直接跳过（见文件头部说明） */
    if(!staMsgQueueInited) return;
    if (0 == get_message(&staMsgQueue, &stCmdMsg)){
        switch (stCmdMsg.command)
        {
        case STA_TF_MOUNT:
            printf("STA_TF_MOUNT\n");
            if(current_screen == guider_ui.screen && lv_obj_is_valid(guider_ui.screen_img_TF)){
                lv_obj_clear_flag(guider_ui.screen_img_TF, LV_OBJ_FLAG_HIDDEN);
            }
            break;

        case STA_TF_UMOUNT:
            printf("STA_TF_UMOUNT\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"dvr_txt_moveTF"));
            if(current_screen == guider_ui.screen && lv_obj_is_valid(guider_ui.screen_img_TF)){
                lv_obj_add_flag(guider_ui.screen_img_TF, LV_OBJ_FLAG_HIDDEN);
            }
            break;

        case STA_F_CAMERA_CONNECT:
            /* 只剩前摄：这是“状态”不是“事件”，不再弹“后摄已移开”，
             * 拔除提示统一由 STA_F/R_CAMERA_REMOVE 的边沿事件负责 */
            printf("STA_F_CAMERA_CONNECT\n");
            break;

        case STA_R_CAMERA_CONNECT:
            printf("STA_R_CAMERA_CONNECT\n");
            break;    

        case STA_ALL_CAMERA_CONNECT:
            printf("STA_ALL_CAMERA_CONNECT\n");
            if(lv_obj_is_valid(guider_ui.screen_img_rec)){
                if(lv_obj_has_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
            }
            break;   

        case STA_CAMERA_NOTCONNECT:
            printf("STA_CAMERA_NOTCONNECT\n");
            if(lv_obj_is_valid(guider_ui.screen_img_rec)){
                lv_obj_add_flag(guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);           
            }
            if(current_screen == guider_ui.screen_DVR && lv_obj_is_valid(guider_ui.screen_DVR_btn_recorder)){
                ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, &guider_ui.screen_DVR_del, setup_scr_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
            } 
            break;                               

        case STA_F_CAMERA_REMOVE:
            printf("STA_F_CAMERA_REMOVE\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_FrontCameraMove"));
            break;

        case STA_R_CAMERA_REMOVE:
            printf("STA_R_CAMERA_REMOVE\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_RearCameraMove"));
            break;

        case STA_F_CAMERA_INSERT:
            printf("STA_F_CAMERA_INSERT\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_FrontCameraOn"));
            break;

        case STA_R_CAMERA_INSERT:
            printf("STA_R_CAMERA_INSERT\n");
            if(is_popup_visible_v8) close_popup_v8();
            show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_RearCameraOn"));
            break;
        default:
            break;
        }
    
    }else{
        
    }
}
#if 1
// 定义样式（为了美观，可根据你的UI调整颜色）
typedef struct {
    lv_obj_t *mask;      //  遮罩层
    lv_obj_t *popup;
    lv_obj_t *title;
    lv_obj_t *loading;
    lv_obj_t *success;
    lv_obj_t *btn;
    lv_obj_t *btn_label;
    lv_style_t label_style;
    lv_timer_t *timer;   /* 修正：lv_timer_create 返回 lv_timer_t*，原写 lv_obj_t* 类型不匹配 */
} format_ui_t;

static format_ui_t g_fmt_ui;

/* ACC 或投屏切走后再次重建父屏时，旧弹窗的定时器也要退出。 */
static void format_mask_deleted(lv_event_t *e)
{
    format_ui_t *ui = lv_event_get_user_data(e);
    if (ui->mask != lv_event_get_target(e)) return;
    if (ui->timer) lv_timer_del(ui->timer);
    ui->timer = NULL;
    ui->mask = ui->popup = ui->title = ui->loading = NULL;
    ui->success = ui->btn = ui->btn_label = NULL;
}

static void btn_ok_event_cb(lv_event_t *e)
{
    format_ui_t *ui = lv_event_get_user_data(e);
    /* 删除后必须置 NULL：否则拔卡时 destory 会对悬垂指针二次删除 */
    if(ui->mask){
        lv_obj_del(ui->mask);
        ui->mask = NULL;
    }
    if(ui->timer){
        lv_timer_del(ui->timer);
        ui->timer = NULL;
    }
}


static void format_finish_cb(lv_timer_t *timer){
    (void)timer;
    format_ui_t *ui = &g_fmt_ui;
    if(ui->timer){
        lv_timer_del(ui->timer);
        ui->timer = NULL;
    }
    if(ui->mask){
        lv_obj_del(ui->mask);
        ui->mask = NULL;
    }
}

static void btn_format_event_cb(lv_event_t *e)
{
    format_ui_t *ui = lv_event_get_user_data(e);

    /* 隐藏标题和按钮 */
    lv_obj_add_flag(ui->title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui->btn, LV_OBJ_FLAG_HIDDEN);

    /* 显示加载提示 */
    lv_obj_clear_flag(ui->loading, LV_OBJ_FLAG_HIDDEN);

    sendMppWorkCmd(MPP_CMD_TF_ER_FORMAT);

}

void formatSuccessWindow(){
    format_ui_t *ui = &g_fmt_ui;

    /* 拔卡/关窗后异步格式化结果才到达：窗口已销毁，直接忽略（防操作已删对象） */
    if(ui->mask == NULL) return;

    /* 隐藏加载提示 */
    lv_obj_add_flag(ui->loading, LV_OBJ_FLAG_HIDDEN);

    /* 显示成功提示 */
    lv_label_set_text(ui->success, get_string_for_language(g_sys_Data.current_language, "Format_success"));
    lv_obj_clear_flag(ui->success, LV_OBJ_FLAG_HIDDEN);

    /* 修改按钮为“确定” */
    lv_label_set_text(ui->btn_label, get_string_for_language(g_sys_Data.current_language, "sys_txt_confirm"));
    lv_obj_clear_flag(ui->btn, LV_OBJ_FLAG_HIDDEN);

    /* 重新绑定事件：点击销毁窗口 */
    lv_obj_remove_event_cb(ui->btn, btn_format_event_cb);
    lv_obj_add_event_cb(ui->btn, btn_ok_event_cb, LV_EVENT_CLICKED, ui);

    if(ui->timer){
        lv_timer_del(ui->timer);
        ui->timer = NULL;
    }
    ui->timer = lv_timer_create(format_finish_cb, 5000, NULL);
}

void formatFailWindow(){
    format_ui_t *ui = &g_fmt_ui;

    /* 拔卡/关窗后异步格式化结果才到达：窗口已销毁，直接忽略（防操作已删对象） */
    if(ui->mask == NULL) return;

    /* 隐藏加载提示 */
    lv_obj_add_flag(ui->loading, LV_OBJ_FLAG_HIDDEN);

    /* 显示fail提示 */
    lv_label_set_text(ui->success, get_string_for_language(g_sys_Data.current_language, "Format_failed"));
    lv_obj_clear_flag(ui->success, LV_OBJ_FLAG_HIDDEN);

    /* 修改按钮为“确定” */

    lv_label_set_text(ui->btn_label, get_string_for_language(g_sys_Data.current_language, "sys_txt_confirm"));
    lv_obj_clear_flag(ui->btn, LV_OBJ_FLAG_HIDDEN);

    /* 重新绑定事件：点击销毁窗口 */
    lv_obj_remove_event_cb(ui->btn, btn_format_event_cb);
    lv_obj_add_event_cb(ui->btn, btn_ok_event_cb, LV_EVENT_CLICKED, ui);

    if(ui->timer){
        lv_timer_del(ui->timer);
        ui->timer = NULL;
    }
    ui->timer = lv_timer_create(format_finish_cb, 5000, NULL);
}


/* LVGL 非线程安全：popup 的创建/销毁原来在 stateBarMonitor 线程直接调 LVGL
 * （含 lv_refr_now 强制渲染），与主线程渲染并发会偶发崩溃/死机。
 * 仿照 standby_gohome，用 lv_async_call 投递到 LVGL 主线程执行。 */
static void create_format_popup_work(void *arg)
{
    (void)arg; /* runs in LVGL main thread */
    format_ui_t *ui = &g_fmt_ui;

    /* 快速插拔时序下可能已有窗口在屏，防重复创建覆盖指针导致泄漏 */
    if(ui->mask) return;

	ui_init_style(&ui->label_style);

	lv_style_set_text_color(&ui->label_style, lv_color_hex(0xffffff));
	lv_style_set_text_font(&ui->label_style, &lv_font_harmonyOS_42);
	lv_style_set_text_opa(&ui->label_style, 255);
	lv_style_set_pad_all(&ui->label_style, 0);
	lv_style_set_bg_opa(&ui->label_style, 0);
	lv_style_set_border_opa(&ui->label_style, 0);
    lv_style_set_text_align(&ui->label_style, LV_TEXT_ALIGN_CENTER);

    ui->mask = lv_obj_create(lv_scr_act());
    lv_obj_add_event_cb(ui->mask, format_mask_deleted, LV_EVENT_DELETE, ui);
    lv_obj_set_size(ui->mask, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(ui->mask, LV_ALIGN_TOP_LEFT, 0, 0);

    /* 背景半透明黑 */
    lv_obj_set_style_bg_color(ui->mask, lv_color_make(0xaf, 0xaf, 0xaf), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(ui->mask, LV_OPA_50, LV_PART_MAIN);
    lv_obj_set_style_border_width(ui->mask, 0, LV_PART_MAIN);
    /* 不要滚动 */
    lv_obj_clear_flag(ui->mask, LV_OBJ_FLAG_SCROLLABLE);


    ui->popup = lv_obj_create(ui->mask);
    lv_obj_set_size(ui->popup, 500, 300);
    lv_obj_align(ui->popup, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(ui->popup, LV_OBJ_FLAG_SCROLLABLE);

    /* 标题 */
    ui->title = lv_label_create(ui->popup);
    lv_label_set_text(ui->title, get_string_for_language(g_sys_Data.current_language, "main_txt_format_label"));
    // lv_obj_set_size(ui->title, 600, 160);
    lv_obj_set_width(ui->title, LV_PCT(100));
    lv_obj_set_height(ui->title, LV_SIZE_CONTENT);

    lv_obj_align(ui->title, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_add_style(ui->title, &ui->label_style, LV_PART_MAIN);

    /* 加载提示（初始隐藏） */
    ui->loading = lv_label_create(ui->popup);
    lv_label_set_text(ui->loading, get_string_for_language(g_sys_Data.current_language, "main_txt_format_ing"));
    // lv_obj_set_size(ui->loading, 600, 160);
    lv_obj_set_width(ui->loading, LV_PCT(100));
    lv_obj_set_height(ui->loading, LV_SIZE_CONTENT);
    lv_obj_align(ui->loading, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(ui->loading, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_style(ui->loading, &ui->label_style, LV_PART_MAIN);

    /* 成功提示（初始隐藏） */
    ui->success = lv_label_create(ui->popup);
    // lv_obj_set_size(ui->success, 600, 160);
    lv_obj_set_width(ui->loading, LV_PCT(100));
    lv_obj_set_height(ui->loading, LV_SIZE_CONTENT);
    lv_obj_align(ui->success, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_add_flag(ui->success, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_style(ui->success, &ui->label_style, LV_PART_MAIN);

    /* 按钮 */
    ui->btn = lv_btn_create(ui->popup);
    lv_obj_set_size(ui->btn, 300, 80);
    lv_obj_align(ui->btn, LV_ALIGN_BOTTOM_MID, 0, -10);

    ui->btn_label = lv_label_create(ui->btn);
    lv_label_set_text(ui->btn_label, get_string_for_language(g_sys_Data.current_language, "main_txt_format_btn"));
    lv_obj_add_style(ui->btn_label, &ui->label_style, LV_PART_MAIN);
    lv_obj_center(ui->btn_label);

    /* 绑定事件，传递 ui 指针 */
    lv_obj_add_event_cb(ui->btn, btn_format_event_cb,
                        LV_EVENT_CLICKED, ui);
    

}

static void destory_format_popup_work(void *arg)
{
    (void)arg; /* runs in LVGL main thread */
    format_ui_t *ui = &g_fmt_ui;
    if(ui->timer){
        lv_timer_del(ui->timer);
        ui->timer = NULL;
    }
    /* 判空必须：窗口可能已被"确定"按钮或5秒定时器销毁，
     * 不判空会对已释放对象二次删除（野指针/double free）→ 卡死 */
    if(ui->mask){
        lv_obj_del(ui->mask);
        ui->mask = NULL;
        lv_refr_now(NULL);
    }
}

static void create_format_popup(void)
{
    ui_post_task(create_format_popup_work, NULL);
}

static void destory_format_popup(void)
{
    ui_post_task(destory_format_popup_work, NULL); /* 2026-10-13 线程内禁用 lv_async_call */
}

    // THEME_MODE mode = g_sys_Data.themeMode;
	// if(mode == THEME_DAY || (mode == THEME_AUTO && getGpadcVol() < 1300)){
	// 	lv_obj_set_style_bg_color(ui->popup, lv_color_make(0x00, 0x00, 0x00), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->title, lv_color_make(0xFF, 0xFF, 0xFF), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->loading, lv_color_make(0xFF, 0xFF, 0xFF), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->success, lv_color_make(0xFF, 0xFF, 0xFF), LV_PART_MAIN);
	// }else{
	// 	lv_obj_set_style_bg_color(ui->popup, lv_color_make(0xFF, 0xFF, 0xFF), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->title, lv_color_make(0x00, 0x00, 0x00), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->loading, lv_color_make(0x00, 0x00, 0x00), LV_PART_MAIN);
    //     lv_obj_set_style_text_color(ui->success, lv_color_make(0x00, 0x00, 0x00), LV_PART_MAIN);
	// }
#endif


#define SECTOR_SIZE      512
#define MBR_PARTITION0   0x1BE
#define FAT32_SIG_OFFSET 82
#define FAT32_STR        "FAT32   "
#define EXFAT_OEM_OFFSET 3
#define EXFAT_STR        "EXFAT   "
#define EXT4_SB_OFFSET   1024
#define EXT4_MAGIC       0xEF53



/* 从文件描述符 + 偏移判断 FS */
static fs_type_t detect_fs_at_fd(int fd, off_t offset)
{
    uint8_t buf[EXT4_SB_OFFSET + 128];

    /* 一次读够 EXT4 超级块位置 */
    if (pread(fd, buf, sizeof(buf), offset) != sizeof(buf))
        return FS_UNKNOWN;

    /* FAT32 */
    if (buf[510] == 0x55 && buf[511] == 0xAA &&
        memcmp(&buf[FAT32_SIG_OFFSET], FAT32_STR, 8) == 0)
        return FS_VFAT;

    /* exFAT */
    if (memcmp(&buf[EXFAT_OEM_OFFSET], EXFAT_STR, 8) == 0)
        return FS_EXFAT;

    /* EXT4 */
    if (buf[EXT4_SB_OFFSET + 56] == (EXT4_MAGIC & 0xFF) &&
        buf[EXT4_SB_OFFSET + 57] == (EXT4_MAGIC >> 8))
        return FS_EXT4;

    return FS_UNKNOWN;
}

/* 解析 MBR，获取第一个分区的起始扇区 */
static int parse_mbr_partition_start(int fd, uint32_t *start_lba)
{
    uint8_t mbr[SECTOR_SIZE];

    if (pread(fd, mbr, sizeof(mbr), 0) != sizeof(mbr))
        return -1;

    /* MBR 签名 */
    if (mbr[510] != 0x55 || mbr[511] != 0xAA)
        return -1;

    /* 第一个分区项，LBA 起始（小端） */
    *start_lba =
        mbr[MBR_PARTITION0 + 8] |
        (mbr[MBR_PARTITION0 + 9] << 8) |
        (mbr[MBR_PARTITION0 + 10] << 16) |
        (mbr[MBR_PARTITION0 + 11] << 24);

    return 0;
}

/*
 * 对外 API
 * 返回文件系统类型
 */
fs_type_t detect_tf_fs(void)
{
    int fd;
    fs_type_t ret;

    /* ---------- 1. 先试分区设备 ---------- */
    fd = open("/dev/mmcblk0p1", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ret = detect_fs_at_fd(fd, 0);
        close(fd);
        if (ret != FS_UNKNOWN)
            return ret;
        /* 有分区但未知 FS */
        return FS_RAW;
    }

    /* ---------- 2. 分区不存在，读整卡 ---------- */
    fd = open("/dev/mmcblk0", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return FS_ERR_OPEN;

    /*
     * 2.1 先假设整卡就是文件系统（很多车载 TF 卡如此）
     */
    ret = detect_fs_at_fd(fd, 0);
    if (ret != FS_UNKNOWN) {
        close(fd);
        return ret;
    }

    /*
     * 2.2 有 MBR，解析第一个分区
     */
    uint32_t start_lba = 0;
    if (parse_mbr_partition_start(fd, &start_lba) == 0 &&
        start_lba != 0) {

        off_t fs_offset = (off_t)start_lba * SECTOR_SIZE;
        ret = detect_fs_at_fd(fd, fs_offset);
        close(fd);

        if (ret != FS_UNKNOWN)
            return ret;
        return FS_RAW;
    }

    close(fd);
    return FS_UNKNOWN;
}

/* 调试用：转成字符串 */
const char *fs_type_str(fs_type_t t)
{
    switch (t) {
    case FS_VFAT:   return "vfat";
    case FS_EXFAT:  return "exfat";
    case FS_EXT4:   return "ext4";
    case FS_RAW:    return "raw/no-fs";
    case FS_ERR_OPEN: return "open-failed";
    default:        return "unknown";
    }
}

/* 示例用法 */
#if 0
int main(void)
{
    fs_type_t fs = detect_tf_fs();
    printf("TF FS: %s\n", fs_type_str(fs));
    return 0;
}
#endif
