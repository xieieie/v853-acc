#include "functionKey.h"
#include "PcmStandby.h"
#include "../ui_async.h"
/* 2026-11-13：媒体库离开清理。用 extern 而非 include media_main_interface.h，
 * 避免引入该头里 "../lvgl-gui/lvgl/lvgl.h" 的相对路径依赖（与 lvgl_main.c:47 一致）。
 * 声明依据：media_main_interface.h:107，实现 media_main_interface.c:608，幂等。 */
extern void cleanup_playbackInterface(void);
#include <stdio.h>
#include <linux/input.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/time.h>
#include <limits.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <sys/reboot.h>   /* k0_long() 里的 reboot(RB_AUTOBOOT) 需要 */
#include "tmessage.h"
#include "touchLock.h"
#include "mppWorkThread.h"
#include "lvgl_system.h"
#include "bt_serial.h"
#include "gui_guider.h"
#include "keyLed.h"
#include "common.h"
#include "carplay_display.h"
#include "lvgl_main.h"

static pthread_t gpadcThreadId;
static int running = 0;

#define KEY_NUM 3

static key_ctx_t keys[KEY_NUM] = {
    {.code = K_0},
    {.code = K_1},
    {.code = K_2},
};

static void touchLockPopup(){
    if(is_popup_visible_v8()) close_popup_v8();
    show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_Locked"));
}

static void touchUnlockPopup(){
    if(is_popup_visible_v8()) close_popup_v8();
    show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_Unlocked"));
}

static void cameraDetectPopup(){
    if(is_popup_visible_v8) close_popup_v8();
    show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_NoCamera"));
}

static void leaveProjectionByKey(bool *old_screen_del, bool show_missing_camera)
{
    bool preview = getFrontCameraState() || getRearCameraState();
    if (preview) {
        ui_load_scr_animation(&guider_ui, &guider_ui.screen_DVR, guider_ui.screen_DVR_del, old_screen_del, setup_scr_screen_DVR, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    } else {
        ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, old_screen_del, setup_scr_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
        if (show_missing_camera) cameraDetectPopup();
    }
#ifdef ENABLE_CARPLAY
    /* 预览线程会丢弃投屏运行期间的请求，先同步退出投屏再投递。 */
    link_ui_on_projection_exited();
#endif
    if (preview) {
        printf("[key] request rear preview after projection exit\n");
        sendMppWorkCmd(MPP_CMD_PREVIEW_REAR);
    }
}

static void switchPageEvent(void){
    if (accBacklightOff()) return;
    lv_obj_t* current_screen = lv_scr_act();
    /* 2026-11-28：BSD 后视显示期间先收起，避免透明临时屏被切走后
     * 后视"显示中但被新页面盖住"（详见 lvgl_main.c 同名函数注释）。 */
    bsd_rear_view_dismiss_for_switch();
    if(current_screen == guider_ui.screen_link && lv_obj_is_valid(guider_ui.screen_link_btn_androidauto)){
        if(getFrontCameraState() || getRearCameraState()){
            ui_load_scr_animation(&guider_ui, &guider_ui.screen_DVR, guider_ui.screen_DVR_del, &guider_ui.screen_link_del, setup_scr_screen_DVR, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
            sendMppWorkCmd(MPP_CMD_PREVIEW_REAR);
        }else{
            ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, &guider_ui.screen_link_del, setup_scr_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
            cameraDetectPopup();
        }
    }else if(current_screen == guider_ui.screen_carPlay && lv_obj_is_valid(guider_ui.screen_carPlay_cont_prompt)){
        leaveProjectionByKey(&guider_ui.screen_carPlay_del, true);
    }else if(current_screen == guider_ui.screen_androidAuto && lv_obj_is_valid(guider_ui.screen_androidAuto_cont_prompt)){
        leaveProjectionByKey(&guider_ui.screen_androidAuto_del, false);
    }else if(current_screen == guider_ui.screen_HiCar && lv_obj_is_valid(guider_ui.screen_HiCar_cont_prompt)){
        leaveProjectionByKey(&guider_ui.screen_HiCar_del, true);
    } else if(current_screen == guider_ui.screen && lv_obj_is_valid(guider_ui.screen_btn_cartrip)){
        /* 即使尚未出画，也必须取消排队中的 DVR 请求。 */
        mppHideAllPreviewsSync();
        int session_started = zlink_client_is_session_started();
        int linktype = zlink_get_linktype();
        if(session_started && linktype == LINK_TYPE_CARPLAY){
#ifdef ENABLE_CARPLAY
            int projection_ok = 0;
            /* 仅当 session 已启动且当前为 CarPlay 连接时才进入投屏界面，否则只进提示界面 */
            printf("zlink_client_is_session_started:%d, linktype:%d\n", zlink_client_is_session_started(), linktype);
            if (zlink_client_is_session_started() && linktype == LINK_TYPE_CARPLAY) {
                zlink_client_reset_video_prebuffer();
                zlink_client_set_video_active(1);
                zlink_client_request_video_focus(1);
                int disp_w = 720;
                int disp_h = 1440;
                projection_ok = (carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT) == 0);
            
                zlink_client_request_video_focus(0);
                // zlink_client_set_video_dump(1);
            }
            printf("projection_ok:%d\n", projection_ok);
#endif            
            ui_load_scr_animation(&guider_ui, &guider_ui.screen_carPlay, guider_ui.screen_carPlay_del, &guider_ui.screen_del, setup_scr_screen_carPlay, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
#ifdef ENABLE_CARPLAY
            if (projection_ok)
                link_ui_on_projection_entered();
#endif
        }else if(session_started && linktype == LINK_TYPE_ANDROIDAUTO){
#ifdef ENABLE_CARPLAY
            int projection_ok_aa = 0;
            /* 仅当 session 已启动且当前为 Android Auto 连接时才进入投屏界面，否则只进提示界面 */
            printf("zlink_client_is_session_started:%d, linktype:%d\n", zlink_client_is_session_started(), linktype);
            if (zlink_client_is_session_started() && linktype == LINK_TYPE_ANDROIDAUTO) {
                zlink_client_reset_video_prebuffer();
                zlink_client_set_video_active(1);
                zlink_client_request_video_focus(1);
                int disp_w = 720;
                int disp_h = 1440;
                projection_ok_aa = (carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT) == 0);
               
                zlink_client_request_video_focus(0);
                // zlink_client_set_video_dump(1);
            }
            printf("projection_ok_aa:%d\n", projection_ok_aa);
#endif
            ui_load_scr_animation(&guider_ui, &guider_ui.screen_androidAuto, guider_ui.screen_androidAuto_del, &guider_ui.screen_del, setup_scr_screen_androidAuto, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
#ifdef ENABLE_CARPLAY
            if (projection_ok_aa)
                link_ui_on_projection_entered();
#endif            
        }else if(session_started && linktype == LINK_TYPE_HICAR){
#ifdef ENABLE_CARPLAY
            int projection_ok_aa = 0;
            /* 仅当 session 已启动且当前为 LINK_TYPE_HICAR 连接时才进入投屏界面，否则只进提示界面 */
            printf("zlink_client_is_session_started:%d, linktype:%d\n", zlink_client_is_session_started(), linktype);
            if (zlink_client_is_session_started() && linktype == LINK_TYPE_HICAR) {
                zlink_client_reset_video_prebuffer();
                zlink_client_set_video_active(1);
                zlink_client_request_video_focus(1);        
                int disp_w = 720;
                int disp_h = 1440;
                projection_ok_aa = (carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT) == 0);
              
                zlink_client_request_video_focus(0);
                // zlink_client_set_video_dump(1);
            }
            printf("projection_ok_aa:%d\n", projection_ok_aa);
#endif
            ui_load_scr_animation(&guider_ui, &guider_ui.screen_HiCar, guider_ui.screen_HiCar_del,
                    &guider_ui.screen_del, setup_scr_screen_HiCar, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
#ifdef ENABLE_CARPLAY
            if (projection_ok_aa)
                link_ui_on_projection_entered();
#endif            
        }else{
            ui_load_scr_animation(&guider_ui, &guider_ui.screen_link, guider_ui.screen_link_del, &guider_ui.screen_del, setup_scr_screen_link, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
        }
    }else{
        if(current_screen == guider_ui.screen && lv_obj_is_valid(guider_ui.screen_btn_cartrip)) return;
        mppHideAllPreviewsSync();
        /* 2026-11-13：从媒体库按按键切走时必须清理播放界面，否则 pb.is_initialized
         * 残留（media_main_interface.c:582 置 true，只有 cleanup 末尾 :681 才置回 false），
         * 下次进入媒体库时 lv_sdcard_widgets 直接 return、UI 不重建 → 黑屏。
         * lv_sdcard_widgets 已加"先清理再重建"的自愈兜底，这里补上及时释放
         * （删 media_work 轮询定时器、清 LVGL img cache），避免离开后定时器空转。 */
        if(current_screen == guider_ui.screen_MediaLibrary){
            cleanup_playbackInterface();
        }
        int i = 0;
        for(i = 0; i < SCREEN_SIZE; i++){
            if(current_screen == *screens[i].screen_ptr){
                break;
            }
        }
        /* 2026-11-28 修复段错误：BSD 后视期间会切到"透明临时屏"，它不属于
         * screens[]，上面循环会以 i==SCREEN_SIZE 结束。原代码直接取
         * screens[i].screen_del_ptr（越界读到野指针），ui_load_scr_animation
         * 里 *old_scr_del=auto_del 写野地址 → SIGSEGV（pc=ui_load_scr_animation+0x80）。
         * 越界时退回主页（screens[0]）。 */
        if(i >= SCREEN_SIZE){
            i = 0;
        }
        ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, screens[i].screen_del_ptr, setup_scr_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    }
}

static long key_press_duration(struct timeval *start)
{
    struct timeval now;
    gettimeofday(&now, NULL);

    return (now.tv_sec - start->tv_sec) * 1000 +
           (now.tv_usec - start->tv_usec) / 1000;
}

static void k0_short(void)
{
    int linktype = zlink_get_linktype();
    printf("phone state:%d, linktype:%d\n",
           zlink_client_is_session_started(), linktype);

    if (!zlink_client_is_session_started())
        return;

    if (linktype == LINK_TYPE_ANDROIDAUTO) {
        if (zlink_get_phone_state() == 4){
            BT_phone_answer();
        }
        else if (zlink_get_phone_state() == 1)
            BT_phone_hangup();
    }
    else if (linktype == LINK_TYPE_CARPLAY) {
        if (zlink_get_phone_state() == 2)
            zlink_phone_answer_event();
        else if (zlink_get_phone_state() == 4 ||
                 zlink_get_phone_state() == 1)
            zlink_phone_hangup_event();
    }else if (linktype == LINK_TYPE_HICAR) {
        if (zlink_get_phone_state() == 2)
            zlink_phone_hangup_event();
        else if (zlink_get_phone_state() == 1)
            zlink_phone_answer_event();
    }
}

static void k0_long(void)
{
    reboot(RB_AUTOBOOT);
}

static void k1_short(void)
{
    sendMppWorkCmd(MPP_CMD_TAKE_PICTURE);
}

static void k1_long(void)
{
    switch (get_recorder_mode()) {
    case RECORDER_NONE:
        sendMppWorkCmd(MPP_CMD_RECORDER_URGENT_START);
        sendMppWorkCmd(MPP_CMD_MUTE_TOGGLE);
        sendMppWorkCmd(MPP_CMD_OVERLAY_TOGGLE);
        break;
    case RECORDER_NORMAL:
        sendMppWorkCmd(MPP_CMD_RECORDER_SWITCH_TO_URGENT);
        break;
    case RECORDER_URGENT:
        sendMppWorkCmd(MPP_CMD_RECORDER_SWITCH_TO_NORMAL);
        break;
    default:
        break;
    }
}

static void switchPageEvent_task(void *arg){ (void)arg; switchPageEvent(); }
static void toggle_touch_task(void *arg)
{
    (void)arg;
    /* Register/delete the input timer on the same thread that reads it. */
    touch_lock_toggle();
    if (get_touch_statu()) touchUnlockPopup();
    else touchLockPopup();
}

static void k2_short(void)
{
    ui_post_task(switchPageEvent_task, NULL);
}

static void k2_long(void)
{
    ui_post_task(toggle_touch_task, NULL);
}

static void *GpadcKeyEvent(void *arg)
{
    thread_map_log("GpadcKeyEvent");
    struct input_event ev;
    int fd = open(GPADC0_EVENT, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        printf("open GPADC0_EVENT fail!\n");
        return NULL;
    }

    keyLedInit();

    while (running) {
        ssize_t ret = read(fd, &ev, sizeof(ev));
        if (ret != sizeof(ev)) {
            usleep(20000);
            continue;
        }

        if (ev.type != EV_KEY) {
            continue;
        }

        key_ctx_t *key = NULL;
        for (int i = 0; i < KEY_NUM; i++) {
            if (keys[i].code == ev.code) {
                // printf("key:%d code:%d\n", keys[i].code, ev.code);
                key = &keys[i];
                break;
            }
        }
        if (!key) continue;

        /* ===== PRESS ===== */
        if (ev.value == 1) {
            gettimeofday(&key->press_time, NULL);
            key->state = KEY_PRESSED;
            key->long_reported = false;
            printf("key %d pressed\n", ev.code);
        }

        /* ===== RELEASE ===== */
        else if (ev.value == 0) {
            long dur = key_press_duration(&key->press_time);

            if (key->state == KEY_PRESSED && dur < 1000) {
                switch (key->code) {
                case K_0:
                    k0_short();
                    break;
                case K_1:
                    k1_short();   // ✅ 补上
                    break;
                case K_2:
                    k2_short();   // ✅ 补上
                    break;
                default:
                    break;
                }
            }

            /* ===== 长按释放 ===== */
            if (key->state == KEY_LONG_PRESSED) {
                switch (key->code) {
                case K_0:
                    k0_long();
                    break;
                case K_1:
                    k1_long();
                    break;
                case K_2:
                    k2_long();
                    break;
                default:
                    break;
                }
            }

            key->state = KEY_RELEASED;
            printf("key %d released\n", ev.code);
        }

        /* ===== POLL 长按检测 ===== */
        if (key->state == KEY_PRESSED) {
            long dur = key_press_duration(&key->press_time);
            if (!key->long_reported && dur >= 1000) {
                key->state = KEY_LONG_PRESSED;
                key->long_reported = true;

                // if (key->code == K_1)
                //     k1_long();
                // else if (key->code == K_2)
                //     k2_long();

                printf("key %d long pressed\n", ev.code);
            }
        }
    }

Exit:
    keyLedClose();
    close(fd);
    return NULL;
}



void createGpadcKeyEventThread(){

    running = 1;
    int ret = pthread_create(&gpadcThreadId, NULL, GpadcKeyEvent, NULL);
    if(ret != 0){
        running = 0;
        printf("pthread_create pthread_create fail!\n");
        return;
    }
}

void destoryGpadcKeyEventThread(){
    running = 0;
    pthread_join(gpadcThreadId, NULL);
 
}



