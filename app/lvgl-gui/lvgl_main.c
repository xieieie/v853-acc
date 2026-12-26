#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"
#include "lv_drivers/display/sunxifb.h"
#include <stdatomic.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "lv_drv_conf.h"
#include "lvgl_main.h"
#include "WIFIConnect.h"
#include <pthread.h>
#include "ui/generated/gui_guider.h"
#include "ui/generated/ui_async.h"
#include "ui/generated/events_init.h"
#include "ui/generated/OTA/WIFIConnect.h"
#include "lvgl_system.h"
#include "common.h"
#include "storageDataApi.h"
#include "viidure_service.h"
#ifdef ENABLE_CARPLAY
#include "carplay_display.h"
#include "link_touch_evdev.h"
#include "mppWorkThread.h"
#include "zlink_client.h"
#endif
#include "myTimer.h"
#include "uart.h"
#include "bootlogoUp.h"
#include "stateBarMonitor.h"
#include "GPS.h"
#include "bt_serial.h"
#include "tire_manager.h"
#include "functionKey.h"
#include "touchLock.h"
#include "PcmStandby.h"
#include "lightPerception.h"
#include "bsd.h"

/* 2026-11-09：媒体库播放界面的清理函数。
 * 【源码】声明于 ui/generated/MediaLibrary/media_main_interface.h:107，
 * 实现在 media_main_interface.c:608；幂等（未初始化时内部直接 return）。
 * 这里用 extern 而不是 include 头文件，避免引入 media_main_interface.h 里
 * 那条 "../lvgl-gui/lvgl/lvgl.h" 的相对路径依赖。 */
extern void cleanup_playbackInterface(void);
#define hicar

// #define MPP_DEBUG

LV_IMG_DECLARE(ic_tp_icon_60)
LV_FONT_DECLARE(v853Font_TIRE_42)


/* 2026-11-27 崩溃排查探针：切页前打印目标页与当前页指针。
 * 用于确认 SIGSEGV 是否发生在"会话切页"与"BSD 后视切屏"交错时。 */
static void bsd_dbg_ui_switch(const char *name)
{
    printf("[ui_switch] -> %s act=%p car=%p auto=%p hicar=%p\n",
           name, (void *)lv_scr_act(),
           (void *)guider_ui.screen_carPlay,
           (void *)guider_ui.screen_androidAuto,
           (void *)guider_ui.screen_HiCar);
}

static pthread_t threadID;
lv_ui guider_ui;
static int screanWidth = 1440;
static int screanHeight = 720;

extern sys_data g_sys_Data;
extern lv_timer_t *autoModeTimer;
extern void creatAutoModeTimerCbk(lv_timer_t *timer);
extern void recorder_status_timer(lv_timer_t *timer);

/* 2026-12-03：胎压阈值存 /opt/work/data；/opt/private 只放激活文件(bsd.bin)，
 * 本程序对该分区下的业务文件不读、不写、不删（老版本遗留文件原样保留）。 */
#define TIRE_ALARM_DIR "/opt/work/data"
#define TIRE_ALARM_FILE "/opt/work/data/tire_alarm_para.txt"
#define TIRE_DEFAULT_PRESS_MIN_BAR 1.6f
#define TIRE_DEFAULT_PRESS_MAX_BAR 4.0f
#define TIRE_DEFAULT_TEMP_MAX_C 68
#define TIRE_MAX_PRESS_BAR 14.0f
#define TIRE_MIN_TEMP_C (-40)
#define TIRE_MAX_TEMP_C 154

static bool s_tire_alarm_inited = false;
static float s_tire_alarm_press_min_bar = TIRE_DEFAULT_PRESS_MIN_BAR;
static float s_tire_alarm_press_max_bar = TIRE_DEFAULT_PRESS_MAX_BAR;
static int s_tire_alarm_temp_max_c = TIRE_DEFAULT_TEMP_MAX_C;

typedef enum{
    A_LOW_ALARM,
    A_HIGH_ALARM,
    A_TEMP_ALARM,
    A_AIR_ALARM,
    A_NONE_ALARM,
}ALARM_STA;

static ALARM_STA last_front_alarm = A_NONE_ALARM;
static ALARM_STA last_rear_alarm = A_NONE_ALARM;

static bool s_front_low_alarm = false;
static bool s_front_high_alarm = false;
static bool s_front_temp_alarm = false;
static bool s_front_air_alarm = false;

static bool s_rear_low_alarm = false;
static bool s_rear_high_alarm = false;
static bool s_rear_temp_alarm = false;
static bool s_rear_air_alarm = false;


static lv_obj_t *s_tire_alarm_mask = NULL;
static lv_obj_t *s_tire_alarm_textF = NULL;
static lv_obj_t *s_tire_alarm_textR = NULL;
static lv_timer_t *s_tire_alarm_close_timer = NULL;
static lv_obj_t *s_tire_alarm_btn = NULL;

typedef struct {
    bool front_pressure_alarm;
    bool front_temp_alarm;
    bool rear_pressure_alarm;
    bool rear_temp_alarm;
} tire_alarm_view_state_t;

static float tire_alarm_bar_to_display(float bar_value)
{
    return g_sys_Data.pressureUnit ? (bar_value * 14.5f) : bar_value;
}

static int tire_alarm_temp_to_display(int temp_c)
{
    return g_sys_Data.tempUnit ? ((temp_c * 9) / 5 + 32) : temp_c;
}

static float tire_alarm_clamp_press_bar(float value)
{
    if (value < 0.0f) return 0.0f;
    if (value > TIRE_MAX_PRESS_BAR) return TIRE_MAX_PRESS_BAR;
    return value;
}

static int tire_alarm_clamp_temp_c(int value)
{
    if (value < TIRE_MIN_TEMP_C) return TIRE_MIN_TEMP_C;
    if (value > TIRE_MAX_TEMP_C) return TIRE_MAX_TEMP_C;
    return value;
}

static void tire_alarm_sync_sys_thresholds(void)
{
    g_sys_Data.pressureMin = tire_alarm_bar_to_display(s_tire_alarm_press_min_bar);
    g_sys_Data.pressureMax = tire_alarm_bar_to_display(s_tire_alarm_press_max_bar);
    g_sys_Data.tempMax = tire_alarm_temp_to_display(s_tire_alarm_temp_max_c);
}

static lv_color_t tire_alarm_get_normal_text_color(void)
{
    THEME_MODE mode = g_sys_Data.themeMode;
    if (mode == THEME_DARK || (mode == THEME_AUTO && getGpadcVol() >= 1300)) {
        return lv_color_hex(0xffffff);
    }
    return lv_color_hex(0x000000);
}

static lv_color_t tire_alarm_get_alert_text_color(void)
{
    // return lv_color_hex(0xff3b30);
    THEME_MODE mode = g_sys_Data.themeMode;
    if (mode == THEME_DARK || (mode == THEME_AUTO && getGpadcVol() >= 1300)) {
        return lv_color_hex(0xffffff);
    }
    return lv_color_hex(0x000000);
}

static void tire_alarm_apply_label_color(lv_obj_t *obj, lv_color_t color)
{
    if (!lv_obj_is_valid(obj)) return;
    lv_obj_set_style_text_color(obj, color, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_invalidate(obj);
}

static void tire_alarm_refresh_value_colors(const tire_alarm_view_state_t *state)
{
    const lv_color_t normal = tire_alarm_get_normal_text_color();
    const lv_color_t alert = tire_alarm_get_alert_text_color();

    tire_alarm_apply_label_color(guider_ui.screen_Tire_label_fPressure,
                                 state->front_pressure_alarm ? alert : normal);
    tire_alarm_apply_label_color(guider_ui.screen_Tire_label_fTemp,
                                 state->front_temp_alarm ? alert : normal);
    tire_alarm_apply_label_color(guider_ui.screen_Tire_label_bPressure,
                                 state->rear_pressure_alarm ? alert : normal);
    tire_alarm_apply_label_color(guider_ui.screen_Tire_label_bTemp,
                                 state->rear_temp_alarm ? alert : normal);
    // tire_alarm_apply_label_color(guider_ui.screen_btn_cartrip_label_fTyre_data,
                                //  (state->front_pressure_alarm || state->front_temp_alarm) ? alert : normal);
    // tire_alarm_apply_label_color(guider_ui.screen_btn_cartrip_label_bTyre_data,
                                //  (state->rear_pressure_alarm || state->rear_temp_alarm) ? alert : normal);
}

static void tire_alarm_close_popup(void)
{
    if (s_tire_alarm_close_timer) {
        lv_timer_del(s_tire_alarm_close_timer);
        s_tire_alarm_close_timer = NULL;
    }
    if (s_tire_alarm_mask) {
        lv_obj_del(s_tire_alarm_mask);
        s_tire_alarm_mask = NULL;
    }
    s_tire_alarm_textF = NULL;
    s_tire_alarm_textR = NULL;
    s_tire_alarm_btn = NULL;
}

static void tire_alarm_close_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    tire_alarm_close_popup();
}

static void tire_alarm_popup_event_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    tire_alarm_close_popup();
}

static void tire_alarm_show_popup(const char *message, const char *messageR)
{
    if ((!message || !message[0]) && (!messageR || !messageR[0]) ) return;

    if (!s_tire_alarm_mask || !lv_obj_is_valid(s_tire_alarm_mask)) {
        s_tire_alarm_mask = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_tire_alarm_mask, LV_PCT(100), LV_PCT(100));
        lv_obj_clear_flag(s_tire_alarm_mask, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_border_width(s_tire_alarm_mask, 0, 0);
        lv_obj_set_style_pad_all(s_tire_alarm_mask, 0, 0);
        lv_obj_set_style_radius(s_tire_alarm_mask, 0, 0);
        lv_obj_set_style_bg_color(s_tire_alarm_mask, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_tire_alarm_mask, LV_OPA_40, 0);
        lv_obj_add_flag(s_tire_alarm_mask, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_move_foreground(s_tire_alarm_mask);

        lv_obj_t *popup = lv_obj_create(s_tire_alarm_mask);
        lv_obj_set_size(popup, 760, 380);
        // lv_obj_center(popup);
        lv_obj_align(popup, LV_ALIGN_CENTER, 0, 0);
        lv_obj_clear_flag(popup, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(popup, 28, 0);
        lv_obj_set_style_border_width(popup, 0, 0);
        lv_obj_set_style_pad_left(popup, 0, 0);
        lv_obj_set_style_pad_right(popup, 0, 0);
        lv_obj_set_style_pad_top(popup, 0, 0);
        lv_obj_set_style_pad_bottom(popup, 0, 0);
        lv_obj_set_style_bg_color(popup, lv_color_hex(0x24334d), 0);
        lv_obj_set_style_bg_grad_color(popup, lv_color_hex(0x3c537f), 0);
        lv_obj_set_style_bg_grad_dir(popup, LV_GRAD_DIR_VER, 0);

        lv_obj_t *icon = lv_img_create(popup);
        lv_img_set_src(icon, "S:/opt/work/app/carplay/image_resources/stabar/tirp_sta.png");
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 5);

        s_tire_alarm_textF = lv_label_create(popup);
        lv_obj_set_size(s_tire_alarm_textF, 760, 90);
        lv_obj_set_pos(s_tire_alarm_textF, 0, 85);
        lv_obj_set_style_text_align(s_tire_alarm_textF, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_tire_alarm_textF, &lv_font_harmonyOS_42, 0);
        lv_obj_set_style_text_color(s_tire_alarm_textF, lv_color_hex(0xff0000), 0);
        lv_label_set_long_mode(s_tire_alarm_textF, LV_LABEL_LONG_WRAP);
        // lv_obj_align(s_tire_alarm_textF, LV_ALIGN_TOP_MID, 0, 40);

        s_tire_alarm_textR = lv_label_create(popup);
        lv_obj_set_size(s_tire_alarm_textR, 760, 90);
        lv_obj_set_pos(s_tire_alarm_textR, 0, 185);
        lv_obj_set_style_text_align(s_tire_alarm_textR, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(s_tire_alarm_textR, &lv_font_harmonyOS_42, 0);
        lv_obj_set_style_text_color(s_tire_alarm_textR, lv_color_hex(0xff0000), 0);
        lv_label_set_long_mode(s_tire_alarm_textR, LV_LABEL_LONG_WRAP);
        // lv_obj_align(s_tire_alarm_textR, LV_ALIGN_TOP_MID, 0, 40);

        s_tire_alarm_btn = lv_btn_create(popup);
        lv_obj_set_size(s_tire_alarm_btn, 300, 60);
        lv_obj_align(s_tire_alarm_btn, LV_ALIGN_BOTTOM_MID, 0, -10);
        lv_obj_set_style_radius(s_tire_alarm_btn, 16, 0);
        lv_obj_set_style_border_width(s_tire_alarm_btn, 0, 0);
        lv_obj_set_style_bg_color(s_tire_alarm_btn, lv_color_hex(0x2d2d2d), 0);
        lv_obj_add_event_cb(s_tire_alarm_btn, tire_alarm_popup_event_cb, LV_EVENT_CLICKED, NULL);

        lv_obj_t *btn_label = lv_label_create(s_tire_alarm_btn);
        lv_label_set_text(btn_label, get_string_for_language(g_sys_Data.current_language, "sys_txt_confirm"));
        lv_obj_set_style_text_font(btn_label, &lv_font_harmonyOS_42, 0);
        lv_obj_set_style_text_color(btn_label, lv_color_hex(0xffffff), 0);
        lv_obj_center(btn_label);
    }

    if (s_tire_alarm_textF && lv_obj_is_valid(s_tire_alarm_textF)) {
        lv_label_set_text(s_tire_alarm_textF, message);
        lv_obj_invalidate(s_tire_alarm_textF);
    }

    if (s_tire_alarm_textR && lv_obj_is_valid(s_tire_alarm_textR)) {
        lv_label_set_text(s_tire_alarm_textR, messageR);
        lv_obj_invalidate(s_tire_alarm_textR);
    }


    if (s_tire_alarm_close_timer) {
        lv_timer_del(s_tire_alarm_close_timer);
    }
    s_tire_alarm_close_timer = lv_timer_create(tire_alarm_close_timer_cb, 15000, NULL);
    lv_timer_set_repeat_count(s_tire_alarm_close_timer, 1);
}

static void tire_alarm_config_reset_default_values(void)
{
    s_tire_alarm_press_min_bar = TIRE_DEFAULT_PRESS_MIN_BAR;
    s_tire_alarm_press_max_bar = TIRE_DEFAULT_PRESS_MAX_BAR;
    s_tire_alarm_temp_max_c = TIRE_DEFAULT_TEMP_MAX_C;
}

static void tire_alarm_config_save(void)
{
    struct stat st;
    if (stat(TIRE_ALARM_DIR, &st) != 0) {
        mkdir(TIRE_ALARM_DIR, 0755);
    }

    FILE *fp = fopen(TIRE_ALARM_FILE, "w");
    if (!fp) return;

    fprintf(fp,
            "{\n"
            "    \"pressMin\": %.1f,\n"
            "    \"pressMax\": %.1f,\n"
            "    \"tempMax\": %d\n"
            "}\n",
            s_tire_alarm_press_min_bar,
            s_tire_alarm_press_max_bar,
            s_tire_alarm_temp_max_c);
    fclose(fp);
}

static bool tire_alarm_config_load_file(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return false;

    char buf[256] = {0};
    size_t len = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (len == 0) return false;

    float press_min = 0.0f;
    float press_max = 0.0f;
    int temp_max = 0;
    int matched = sscanf(buf,
                         " { \"%*[^\"]\" : %f , \"%*[^\"]\" : %f , \"%*[^\"]\" : %d } ",
                         &press_min, &press_max, &temp_max);
    if (matched != 3) {
        const char *p_press_min = strstr(buf, "\"pressMin\"");
        const char *p_press_max = strstr(buf, "\"pressMax\"");
        const char *p_temp_max = strstr(buf, "\"tempMax\"");
        if (!p_press_min || !p_press_max || !p_temp_max) {
            return false;
        }
        if (sscanf(p_press_min, "\"pressMin\"%*[^0-9.-]%f", &press_min) != 1) return false;
        if (sscanf(p_press_max, "\"pressMax\"%*[^0-9.-]%f", &press_max) != 1) return false;
        if (sscanf(p_temp_max, "\"tempMax\"%*[^0-9-]%d", &temp_max) != 1) return false;
    }

    press_min = tire_alarm_clamp_press_bar(press_min);
    press_max = tire_alarm_clamp_press_bar(press_max);
    temp_max = tire_alarm_clamp_temp_c(temp_max);

    if (press_min >= press_max) {
        tire_alarm_config_reset_default_values();
        return false;
    }

    s_tire_alarm_press_min_bar = press_min;
    s_tire_alarm_press_max_bar = press_max;
    s_tire_alarm_temp_max_c = temp_max;
    return true;
}

static bool tire_alarm_config_load(void)
{
    return tire_alarm_config_load_file(TIRE_ALARM_FILE);
}

void tire_alarm_init_if_needed(void)
{
    if (s_tire_alarm_inited) return;
    tire_alarm_config_reset_default_values();
    tire_alarm_config_load();
    tire_alarm_sync_sys_thresholds();
    s_tire_alarm_inited = true;
}

void tire_alarm_refresh_threshold_ui(void)
{
    tire_alarm_init_if_needed();
    tire_alarm_sync_sys_thresholds();

    if (lv_obj_is_valid(guider_ui.screen_Tire_label_pressMin1)) {
        char str[20];
        if (g_sys_Data.pressureUnit) {
            snprintf(str, sizeof(str), "%.0f", g_sys_Data.pressureMin);
        } else {
            snprintf(str, sizeof(str), "%.1f", g_sys_Data.pressureMin);
        }
        lv_label_set_text(guider_ui.screen_Tire_label_pressMin1, str);
        lv_obj_invalidate(guider_ui.screen_Tire_label_pressMin1);
    }

    if (lv_obj_is_valid(guider_ui.screen_Tire_label_pressMax1)) {
        char str[20];
        if (g_sys_Data.pressureUnit) {
            snprintf(str, sizeof(str), "%.0f", g_sys_Data.pressureMax);
        } else {
            snprintf(str, sizeof(str), "%.1f", g_sys_Data.pressureMax);
        }
        lv_label_set_text(guider_ui.screen_Tire_label_pressMax1, str);
        lv_obj_invalidate(guider_ui.screen_Tire_label_pressMax1);
    }

    if (lv_obj_is_valid(guider_ui.screen_Tire_label_tempMax1)) {
        char str[20];
        snprintf(str, sizeof(str), "%d", g_sys_Data.tempMax);
        lv_label_set_text(guider_ui.screen_Tire_label_tempMax1, str);
        lv_obj_invalidate(guider_ui.screen_Tire_label_tempMax1);
    }
}

void tire_alarm_adjust_pressure_min(int direction)
{
    tire_alarm_init_if_needed();
    s_tire_alarm_press_min_bar += (direction > 0 ? 0.1f : -0.1f);
    s_tire_alarm_press_min_bar = tire_alarm_clamp_press_bar(s_tire_alarm_press_min_bar);
    if (s_tire_alarm_press_min_bar >= s_tire_alarm_press_max_bar) {
        s_tire_alarm_press_min_bar = tire_alarm_clamp_press_bar(s_tire_alarm_press_max_bar - 0.1f);
    }
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
    tire_alarm_config_save();
    tire_ui_refresh_now();
}

void tire_alarm_adjust_pressure_max(int direction)
{
    tire_alarm_init_if_needed();
    s_tire_alarm_press_max_bar += (direction > 0 ? 0.1f : -0.1f);
    s_tire_alarm_press_max_bar = tire_alarm_clamp_press_bar(s_tire_alarm_press_max_bar);
    if (s_tire_alarm_press_max_bar <= s_tire_alarm_press_min_bar) {
        s_tire_alarm_press_max_bar = tire_alarm_clamp_press_bar(s_tire_alarm_press_min_bar + 0.1f);
    }
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
    tire_alarm_config_save();
    tire_ui_refresh_now();
}

void tire_alarm_adjust_temp_max(int direction)
{
    tire_alarm_init_if_needed();
    s_tire_alarm_temp_max_c += (direction > 0 ? 1 : -1);
    s_tire_alarm_temp_max_c = tire_alarm_clamp_temp_c(s_tire_alarm_temp_max_c);
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
    tire_alarm_config_save();
    tire_ui_refresh_now();
}

void tire_alarm_reset_defaults(void)
{
    tire_alarm_init_if_needed();
    tire_alarm_config_reset_default_values();
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
    tire_alarm_config_save();
    tire_ui_refresh_now();
}

void tire_alarm_set_pressure_unit(bool use_psi)
{
    tire_alarm_init_if_needed();
    if (g_sys_Data.pressureUnit == use_psi) return;
    g_sys_Data.pressureUnit = use_psi;
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
}

void tire_alarm_set_temp_unit(bool use_fahrenheit)
{
    tire_alarm_init_if_needed();
    if (g_sys_Data.tempUnit == use_fahrenheit) return;
    g_sys_Data.tempUnit = use_fahrenheit;
    tire_alarm_sync_sys_thresholds();
    tire_alarm_refresh_threshold_ui();
}

void PrintTime() {
    time_t t;
    struct tm* tm;
    char buf[64];
    
    time(&t);
    tm = localtime(&t);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", tm);
    printf("%s\n", buf);
}

#if 1

static void bt_status_check_timer(lv_timer_t *timer) { 
    lv_obj_t* current_screen = lv_scr_act();
    static bool recorderFlag = false;
    static int last_bt_connected = -1;
    static char last_bt_label[64] = {0};
    g_sys_Data.linktype = zlink_get_linktype();

    if (lv_obj_is_valid(guider_ui.screen_img_wifi)) {
        bool want_show = WIFIConnect_is_connected_cached();
        bool is_hidden = lv_obj_has_flag(guider_ui.screen_img_wifi, LV_OBJ_FLAG_HIDDEN);
        if (want_show && is_hidden) {
            lv_obj_clear_flag(guider_ui.screen_img_wifi, LV_OBJ_FLAG_HIDDEN);
        } else if (!want_show && !is_hidden) {
            lv_obj_add_flag(guider_ui.screen_img_wifi, LV_OBJ_FLAG_HIDDEN);
        }
    }

    int bt_connected = get_BT_connect_state();
    if (lv_obj_is_valid(guider_ui.screen_img_bt)) {
        bool want_show = (bt_connected != 0);
        bool is_hidden = lv_obj_has_flag(guider_ui.screen_img_bt, LV_OBJ_FLAG_HIDDEN);
        if (want_show && is_hidden) {
            lv_obj_clear_flag(guider_ui.screen_img_bt, LV_OBJ_FLAG_HIDDEN);
        } else if (!want_show && !is_hidden) {
            lv_obj_add_flag(guider_ui.screen_img_bt, LV_OBJ_FLAG_HIDDEN);
        }
    }

    tire_ui_refresh_now();

    if (lv_obj_is_valid(guider_ui.screen_SET_label_BTconnect)) {

        const char *target_text = NULL;
        if (bt_connected) {
            char name[64];
		    get_BT_connected_name(name, sizeof(name));
            if (name && name[0] != '\0') {
                target_text = name;
            } else {
                target_text = get_string_for_language(g_sys_Data.current_language,
                                                      "main_txt_nConnect");
            }
        } else {
            target_text = get_string_for_language(g_sys_Data.current_language,
                                                  "main_txt_nConnect");
            if(g_sys_Data.linktype == LINK_TYPE_CARPLAY){
                lv_label_set_text(guider_ui.screen_SET_label_BTconnect, get_string_for_language(g_sys_Data.current_language,"sys_txt_btCarplay"));
            }
        }

        if (!target_text) {
            target_text = "";
        }

        if (bt_connected != last_bt_connected ||
            strncmp(last_bt_label, target_text, sizeof(last_bt_label) - 1) != 0) {
            lv_label_set_text(guider_ui.screen_SET_label_BTconnect, target_text);
            strncpy(last_bt_label, target_text, sizeof(last_bt_label) - 1);
            last_bt_label[sizeof(last_bt_label) - 1] = '\0';
            last_bt_connected = bt_connected;
        }
    }


}

void tire_ui_refresh_now(void) {
    tire_alarm_view_state_t view_state = {0};
    char alarm_message[256] = {0};
    char alarm_messageR[256] = {0};
    size_t alarm_len = 0;
    size_t alarm_lenR = 0;
    int f_kpa = 0, f_c = 0;
    int b_kpa = 0, b_c = 0;
    bool f_ok = tire_front_get_kpa_temp(&f_kpa, &f_c);
    bool b_ok = tire_rear_get_kpa_temp(&b_kpa, &b_c);

    ALARM_STA front_alarm = A_NONE_ALARM;
    ALARM_STA rear_alarm = A_NONE_ALARM;

    if(tire_rear_updata_flag() || tire_front_updata_flag()){
        s_rear_low_alarm = false;
        s_rear_high_alarm = false;
        s_rear_temp_alarm = false;
        s_rear_air_alarm = false;
        tire_rear_set_updata_flag(false);
        s_front_low_alarm = false;
        s_front_high_alarm = false;
        s_front_temp_alarm = false;
        s_front_air_alarm = false;
        tire_front_set_updata_flag(false);
        if(!storageData_setInt("f_kpa", f_kpa)){
			printf("storage data f_kpa[%d] fail!\n", f_kpa);
		}
        if(!storageData_setInt("f_c", f_c)){
			printf("storage data f_c[%d] fail!\n", f_c);
		}
        if(!storageData_setInt("b_kpa", b_kpa)){
			printf("storage data b_kpa[%d] fail!\n", b_kpa);
		}
        if(!storageData_setInt("b_c", b_c)){
			printf("storage data b_c[%d] fail!\n", b_c);
		}
        if(!storageData_setBool("f_enable", f_ok)){
			printf("storage data b_kpa[%d] fail!\n", f_ok);
		}
        if(!storageData_setBool("r_enable", b_ok)){
			printf("storage data b_c[%d] fail!\n", b_ok);
		}
    }

    if(getPcmStandbyStatus()){
        s_front_low_alarm = false;
        s_front_high_alarm = false;
        s_front_temp_alarm = false;
        s_front_air_alarm = true;
        tire_front_set_updata_flag(false);
        s_rear_low_alarm = false;
        s_rear_high_alarm = false;
        s_rear_temp_alarm = false;
        s_rear_air_alarm = false;
        tire_rear_set_updata_flag(false);
        last_front_alarm = A_NONE_ALARM;
        last_rear_alarm = A_NONE_ALARM;
        setPcmStandbyStatus(false);
    }


    bool f_sta = false;
    bool r_sta = false;

    tire_alarm_init_if_needed();
    tire_alarm_sync_sys_thresholds();

    const bool pressure_unit = g_sys_Data.pressureUnit;
    const bool temp_unit = g_sys_Data.tempUnit;
    const language_t tire_lang = g_sys_Data.current_language;

    if (lv_obj_is_valid(guider_ui.screen_Tire_btn_bPair_label)) {
        char suffix6[7] = {0};
        char suffix6_h6[6] = {0};
        if (tire_rear_get_suffix6(suffix6)) {
            tire_rear_get_suffix6_h6(suffix6_h6);

            // memcpy(suffix6_l6, suffix6, 6);
            char str[16] = {0};
            memcpy(str, "ID:", 3);
            memcpy(&str[3], suffix6, 6);
            memcpy(&str[9], suffix6_h6, 6);
            // sprintf(str, "ID:%s%s", suffix6_h6, suffix6);
            lv_label_set_text(guider_ui.screen_Tire_btn_bPair_label, str);
            lv_obj_set_style_bg_color(guider_ui.screen_Tire_btn_bPair, lv_color_hex(0x00ff00), LV_PART_MAIN|LV_STATE_DEFAULT);
        } else {
            lv_label_set_text(guider_ui.screen_Tire_btn_bPair_label,
                               get_string_for_language(tire_lang, "tire_txt_nPair"));
            lv_obj_set_style_bg_color(guider_ui.screen_Tire_btn_bPair, lv_color_hex(0xcfcfcf), LV_PART_MAIN|LV_STATE_DEFAULT);
        }
        lv_obj_invalidate(guider_ui.screen_Tire_btn_bPair_label);
    }

    if (lv_obj_is_valid(guider_ui.screen_Tire_btn_fPair_label)) {
        char suffix6[7] = {0};
        char suffix6_h6[6] = {0};

        if (tire_front_get_suffix6(suffix6)) {
            tire_front_get_suffix6_h6(suffix6_h6);
            char str[16] = {0};
            memcpy(str, "ID:", 3);
            memcpy(&str[3], suffix6, 6);
            memcpy(&str[9], suffix6_h6, 6);
            lv_label_set_text(guider_ui.screen_Tire_btn_fPair_label, str);
            lv_obj_set_style_bg_color(guider_ui.screen_Tire_btn_fPair, lv_color_hex(0x00ff00), LV_PART_MAIN|LV_STATE_DEFAULT);
        } else {
            lv_label_set_text(guider_ui.screen_Tire_btn_fPair_label,
                               get_string_for_language(tire_lang, "tire_txt_nPair"));

            lv_obj_set_style_bg_color(guider_ui.screen_Tire_btn_fPair, lv_color_hex(0xcfcfcf), LV_PART_MAIN|LV_STATE_DEFAULT); 
        }
        lv_obj_invalidate(guider_ui.screen_Tire_btn_fPair_label);
    }

    tire_alarm_refresh_threshold_ui();

    if (f_ok) {

        const float f_bar = ((float)f_kpa - 100.0f) / 100.0f;
        g_sys_Data.fPressure = pressure_unit ? tire_alarm_bar_to_display(f_bar) : f_bar;
        g_sys_Data.fTemp = temp_unit ? tire_alarm_temp_to_display(f_c) : f_c;

        view_state.front_pressure_alarm = (f_bar < s_tire_alarm_press_min_bar) || (f_bar > s_tire_alarm_press_max_bar);
        view_state.front_temp_alarm = (f_c > s_tire_alarm_temp_max_c);

        if ( f_bar < s_tire_alarm_press_min_bar && (!tire_front_get_air_status())) {
            
            alarm_len = snprintf(alarm_message, sizeof(alarm_message), "%s",  get_string_for_language(g_sys_Data.current_language,"tire_txt_fPressMin"));front_alarm = A_LOW_ALARM;
                      
        }
        if (f_bar > s_tire_alarm_press_max_bar && (!tire_front_get_air_status())) {
            alarm_len = snprintf(alarm_message, sizeof(alarm_message),
                                  "%s",
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_fPressMax"));
            front_alarm = A_HIGH_ALARM;
        }
        if (f_c > s_tire_alarm_temp_max_c && (!tire_front_get_air_status())) {
            alarm_len = snprintf(alarm_message, sizeof(alarm_message),
                                  "%s",
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_fTempMax"));
            front_alarm = A_TEMP_ALARM;
        }
        if (tire_front_get_air_status()) {
            alarm_len = snprintf(alarm_message, sizeof(alarm_message),
                                  "%s",
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_FleakingAir"));
            front_alarm = A_AIR_ALARM;
        }

        s_front_low_alarm = (f_bar < s_tire_alarm_press_min_bar);
        s_front_high_alarm = (f_bar > s_tire_alarm_press_max_bar);
        s_front_temp_alarm = (f_c > s_tire_alarm_temp_max_c);
        s_front_air_alarm = tire_front_get_air_status();
        

        if(tire_front_get_air_status()){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_fLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_fLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_leakingAir"));
                lv_obj_invalidate(guider_ui.screen_Tire_label_fLabel_statu);
            }
            f_sta = true;
        }else if(s_front_low_alarm){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_fLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_fLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_lowTire"));
                lv_obj_invalidate(guider_ui.screen_Tire_label_fLabel_statu);
            }
            f_sta = true;
        }else if(s_front_high_alarm){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_fLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_fLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_highTire"));
                lv_obj_invalidate(guider_ui.screen_Tire_label_fLabel_statu);
            }
            f_sta = true;
        }else{
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_fLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_fLabel_statu, "");
                lv_obj_invalidate(guider_ui.screen_Tire_label_fLabel_statu);
            }
            f_sta = false;
        }

        char buf[32] = {0};
        if (!pressure_unit) {
            snprintf(buf, sizeof(buf), "%.1f Bar", g_sys_Data.fPressure);
        } else {
            snprintf(buf, sizeof(buf), "%.0f Psi", g_sys_Data.fPressure);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_fPressure)) {
            lv_label_set_text(guider_ui.screen_Tire_label_fPressure, buf);
            lv_obj_invalidate(guider_ui.screen_Tire_label_fPressure);
        }
        if (!pressure_unit) {
            snprintf(buf, sizeof(buf), "%.1f", g_sys_Data.fPressure);
        } else {
            snprintf(buf, sizeof(buf), "%.0f", g_sys_Data.fPressure);
        }
        if(lv_obj_is_valid(guider_ui.screen_btn_cartrip_label_fTyre_data)){
            lv_label_set_text(guider_ui.screen_btn_cartrip_label_fTyre_data, buf);
            lv_obj_invalidate(guider_ui.screen_btn_cartrip_label_fTyre_data);
        }
 
        if (!temp_unit) {
            snprintf(buf, sizeof(buf), "%d ℃", g_sys_Data.fTemp);
        } else {
            snprintf(buf, sizeof(buf), "%d ℉", g_sys_Data.fTemp);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_fTemp)) {
            lv_label_set_text(guider_ui.screen_Tire_label_fTemp, buf);
            lv_obj_invalidate(guider_ui.screen_Tire_label_fTemp);
        }
    } else {
        s_front_low_alarm = false;
        s_front_high_alarm = false;
        s_front_temp_alarm = false;
        s_front_air_alarm = false;
        f_sta = false;
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_fPressure)) {
            lv_label_set_text(guider_ui.screen_Tire_label_fPressure, !pressure_unit ? "--Bar" : "--Psi");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_fPressure);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_fTemp)) {
            lv_label_set_text(guider_ui.screen_Tire_label_fTemp, !temp_unit ? "--℃" : "--℉");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_fTemp);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_fLabel_statu)) {
            lv_label_set_text(guider_ui.screen_Tire_label_fLabel_statu, "");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_fLabel_statu);
        }
    }

    if (b_ok) {
        const float b_bar = ((float)b_kpa - 100.0f) / 100.0f;
        g_sys_Data.bPressure = pressure_unit ? tire_alarm_bar_to_display(b_bar) : b_bar;
        g_sys_Data.bTemp = temp_unit ? tire_alarm_temp_to_display(b_c) : b_c;

        view_state.rear_pressure_alarm = (b_bar < s_tire_alarm_press_min_bar) || (b_bar > s_tire_alarm_press_max_bar);
        view_state.rear_temp_alarm = (b_c > s_tire_alarm_temp_max_c);

        if (b_bar < s_tire_alarm_press_min_bar && (!tire_rear_get_air_status())) {
            alarm_lenR = snprintf(alarm_messageR, sizeof(alarm_messageR),
                                  "%s",
                                  get_string_for_language(g_sys_Data.current_language,"tire_txt_rPressMin"));
            rear_alarm = A_LOW_ALARM;

        }
        if (b_bar > s_tire_alarm_press_max_bar && (!tire_rear_get_air_status())) {
            alarm_lenR = snprintf(alarm_messageR, sizeof(alarm_messageR),
                                  "%s",
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_rPressMax"));
            rear_alarm = A_HIGH_ALARM;
        }
        if (b_c > s_tire_alarm_temp_max_c && (!tire_rear_get_air_status())) {
            alarm_lenR = snprintf(alarm_messageR, sizeof(alarm_messageR),
                                  "%s", 
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_rTempMax"));
            rear_alarm = A_TEMP_ALARM;
        }

        if (tire_rear_get_air_status()) {
            alarm_lenR = snprintf(alarm_messageR, sizeof(alarm_messageR),
                                  "%s", 
                                   get_string_for_language(g_sys_Data.current_language,"tire_txt_rleakingAir"));
            rear_alarm = A_AIR_ALARM;
        }

        s_rear_low_alarm = (b_bar < s_tire_alarm_press_min_bar);
        s_rear_high_alarm = (b_bar > s_tire_alarm_press_max_bar);
        s_rear_temp_alarm = (b_c > s_tire_alarm_temp_max_c);
        s_rear_air_alarm = tire_rear_get_air_status();

        if(tire_rear_get_air_status()){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_bLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_bLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_leakingAir"));
                // lv_obj_invalidate(guider_ui.screen_Tire_label_bLabel_statu);
            }
            r_sta = true;
        }else if(s_rear_low_alarm){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_bLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_bLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_lowTire"));
                // lv_obj_invalidate(guider_ui.screen_Tire_label_bLabel_statu);
            }
            r_sta = true;
        }else if(s_rear_high_alarm){
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_bLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_bLabel_statu, get_string_for_language(g_sys_Data.current_language,"tire_txt_highTire"));
                // lv_obj_invalidate(guider_ui.screen_Tire_label_bLabel_statu);
            }
            r_sta = true;
        }else{
            if (lv_obj_is_valid(guider_ui.screen_Tire_label_bLabel_statu)) {
                lv_label_set_text(guider_ui.screen_Tire_label_bLabel_statu, "");
                // lv_obj_invalidate(guider_ui.screen_Tire_label_bLabel_statu);
            }
            r_sta = false;
        }

        char buf[32] = {0};
        if (!pressure_unit) {
            snprintf(buf, sizeof(buf), "%.1f Bar", g_sys_Data.bPressure);
        } else {
            snprintf(buf, sizeof(buf), "%.0f Psi", g_sys_Data.bPressure);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_bPressure)) {
            lv_label_set_text(guider_ui.screen_Tire_label_bPressure, buf);
            // lv_obj_invalidate(guider_ui.screen_Tire_label_bPressure);
        }
        if (!pressure_unit) {
            snprintf(buf, sizeof(buf), "%.1f", g_sys_Data.bPressure);
        } else {
            snprintf(buf, sizeof(buf), "%.0f", g_sys_Data.bPressure);
        }
        if(lv_obj_is_valid(guider_ui.screen_btn_cartrip_label_bTyre_data)){
            lv_label_set_text(guider_ui.screen_btn_cartrip_label_bTyre_data, buf);
            // lv_obj_invalidate(guider_ui.screen_btn_cartrip_label_bTyre_data);
        }

        if (!temp_unit) {
            snprintf(buf, sizeof(buf), "%d ℃", g_sys_Data.bTemp);
        } else {
            snprintf(buf, sizeof(buf), "%d ℉", g_sys_Data.bTemp);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_bTemp)) {
            lv_label_set_text(guider_ui.screen_Tire_label_bTemp, buf);
            // lv_obj_invalidate(guider_ui.screen_Tire_label_bTemp);
        }
    } else {
        s_rear_low_alarm = false;
        s_rear_high_alarm = false;
        s_rear_temp_alarm = false;
        s_rear_air_alarm = false;
        r_sta = false;
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_bPressure)) {
            lv_label_set_text(guider_ui.screen_Tire_label_bPressure, !pressure_unit ? "--Bar" : "--Psi");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_bPressure);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_bTemp)) {
            lv_label_set_text(guider_ui.screen_Tire_label_bTemp, !temp_unit ? "--℃" : "--℉");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_bTemp);
        }
        if (lv_obj_is_valid(guider_ui.screen_Tire_label_bLabel_statu)) {
            lv_label_set_text(guider_ui.screen_Tire_label_bLabel_statu, "");
            // lv_obj_invalidate(guider_ui.screen_Tire_label_bLabel_statu);
        }
    }

    if(lv_obj_is_valid(guider_ui.screen_img_tirp)){
        if(r_sta || f_sta){
            lv_obj_clear_flag (guider_ui.screen_img_tirp, LV_OBJ_FLAG_HIDDEN);
        }else{
            lv_obj_add_flag (guider_ui.screen_img_tirp, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // tire_alarm_refresh_value_colors(&view_state);
    if(last_front_alarm != front_alarm || last_rear_alarm != rear_alarm){
        last_front_alarm = front_alarm;
        last_rear_alarm = rear_alarm;
        tire_alarm_show_popup(alarm_message, alarm_messageR);
    }

}


static void tire_ui_refresh_timer_cb(lv_timer_t *timer) {
    (void)timer;
    tire_ui_refresh_now();
}
#endif

#ifdef ENABLE_CARPLAY
extern void createDashAnalogTimer(int delay_ms);
extern void destoryDashAnalogTimer(void);

/* 2026-11-28 修复重启：session 回调跑在 zlink 线程（不是 LVGL 线程），
 * 直接调 ui_load_scr_animation 会跨线程写 LVGL 堆（无锁 tlsf），与主线程并发时
 * 野指针崩溃——日志表现为 "[ui_switch] -> carPlay" 后 SIGSEGV
 * （pc=ui_load_scr_animation+0x80、fault_addr=0x3f2xxx）。
 * 与 touch_event_cb 同类问题（ERR-20261013-009），改走 ui_post_task 主线程队列。 */
/* 2026-12-01 修复"退出投屏再进媒体库全黑"：
 * 原来固定写 &guider_ui.screen_del，只标记了主界面。退出媒体库、DVR 等页面
 * 时若未标记实际旧页，下次进入可能跳过 setup，复用已经清理过内容的页面。
 * 这里按 lv_scr_act() 反查 screens[]，将实际旧页标记为下次需要重建。
 * 2026-12-18 板端验证：本版 lv_disp.c 的 time、delay 同为 0 的分支
 * 在 scr_load_internal 后直接返回，即使 auto_del=true 也未删除刚切出的旧页。
 * *_del 表示重建需求，无法据此判断旧页及其子对象是否已释放。 */
static bool *act_scr_del_flag(void)
{
    lv_obj_t *act = lv_scr_act();
    int i;

    for (i = 0; i < SCREEN_SIZE; i++) {
        if (screens[i].screen_ptr && *screens[i].screen_ptr == act) {
            printf("[ui_switch] old scr marked for rebuild, idx=%d\n", i);
            return screens[i].screen_del_ptr;
        }
    }
    printf("[ui_switch] old scr not in screens[], fallback to main scr flag\n");
    return &guider_ui.screen_del;
}

static void link_switch_page_task(void *arg)
{
    int target = (int)(long)arg;
    /* 先取旧屏标志：调用参数里直接写 act_scr_del_flag() 会与 *_del 的求值顺序
     * 未定义（当前屏正好是目标屏时会自改目标屏的 del 标志）。 */
    bool *old_del = act_scr_del_flag();

    if (target == 0) {
        bsd_dbg_ui_switch("carPlay");
        if (guider_ui.screen_carPlay == NULL)
            guider_ui.screen_carPlay_del = true;
        ui_load_scr_animation(&guider_ui, &guider_ui.screen_carPlay,
            guider_ui.screen_carPlay_del, old_del,
            setup_scr_screen_carPlay, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    } else if (target == 1) {
        bsd_dbg_ui_switch("androidAuto");
        if (guider_ui.screen_androidAuto == NULL)
            guider_ui.screen_androidAuto_del = true;
        ui_load_scr_animation(&guider_ui, &guider_ui.screen_androidAuto,
            guider_ui.screen_androidAuto_del, old_del,
            setup_scr_screen_androidAuto, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    }
#ifdef hicar
    else if (target == 2) {
        bsd_dbg_ui_switch("HiCar");
        if (guider_ui.screen_HiCar == NULL)
            guider_ui.screen_HiCar_del = true;
        ui_load_scr_animation(&guider_ui, &guider_ui.screen_HiCar,
            guider_ui.screen_HiCar_del, old_del,
            setup_scr_screen_HiCar, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
    }
#endif
}

void link_ui_on_projection_entered(void)
{
    printf("%s:%d\n", __func__, __LINE__);
	/* 2026-10-20：无论从连接页按钮还是首页 carTrip 进入投屏，都关闭录风者 RTSP 推流，
	 * 避免投屏期间 RTSP 两路编码器继续占用 CPU/内存带宽（幂等，未启动时为空操作）。 */
	destoryMppRtspService();
	destoryDashAnalogTimer();
	carplay_link_touch_set_active(1);
}

void link_ui_on_projection_exited(void)
{
    printf("%s:%d\n", __func__, __LINE__);
	carplay_link_touch_set_active(0);
	/* 2026-11-03：屏幕上"退出投屏"按钮此前只关触摸，既不停视频也不销毁显示，
	 * carplay_display 仍处于 running。再次从首页进入时 carplay_display_create()
	 * 直接返回 -1，调用方据此跳过 link_ui_on_projection_entered()，g_touch_active
	 * 一直是 0 ⇒ 画面还在但触摸全部无效，进程却正常运行。
	 * 按键和界面按钮共用此退出路径，focus 回调在投屏运行时同步销毁显示。 */
	zlink_client_video_focus_cb(1, NULL);
	if (g_sys_Data.agingMode.screenSaveSw)
		createDashAnalogTimer(g_sys_Data.agingMode.screenSaveTime * 1000);
}
#endif

#ifdef ENABLE_CARPLAY
int request_link_touchevent(LinkType type, bool isPressed, int x, int y)
{
	if (type == LINK_TYPE_CARPLAY || type == LINK_TYPE_ANDROIDAUTO)
		carplay_touch_send_xy(x, y, isPressed ? 1 : 0);
	return 0;
}
#endif

#ifdef ENABLE_CARPLAY
static void lvgl_refresh_main_link_labels(void)
{
    lv_obj_t *cur = lv_scr_act();
    static int last_session = -1;
    static int last_linktype = -1;
    static language_t last_language = (language_t)-1;
    static int last_app_conn = -1;
    int session_started = zlink_client_is_session_started();
    int linktype = (int)g_sys_Data.linktype;
    int app_conn = viidure_app_connected();

    language_t lang = g_sys_Data.current_language;
    
    if (last_session == session_started && last_linktype == linktype && last_language == lang
        && last_app_conn == app_conn){
        return;
    }
        
    last_session = session_started;
    last_linktype = linktype;
    last_language = lang;
    last_app_conn = app_conn;
    
    if (session_started && linktype == LINK_TYPE_CARPLAY) {

        if(lv_obj_is_valid(guider_ui.screen_link_btn_carplay_label_state))
        lv_label_set_text(guider_ui.screen_link_btn_carplay_label_state,
            get_string_for_language(lang, "main_txt_Connect"));
        if(lv_obj_is_valid(guider_ui.screen_img_carPLay)) lv_obj_clear_flag(guider_ui.screen_img_carPLay, LV_OBJ_FLAG_HIDDEN);
        if(lv_obj_is_valid(guider_ui.screen_SET_label_BTconnect)) lv_label_set_text(guider_ui.screen_SET_label_BTconnect,
            get_string_for_language(lang, "sys_txt_btCarplay"));
    } else {
        if(lv_obj_is_valid(guider_ui.screen_link_btn_carplay_label_state))
        lv_label_set_text(guider_ui.screen_link_btn_carplay_label_state,
            get_string_for_language(lang, "main_txt_nConnect"));
        if(lv_obj_is_valid(guider_ui.screen_img_carPLay)) lv_obj_add_flag(guider_ui.screen_img_carPLay, LV_OBJ_FLAG_HIDDEN);
    }
    
    if (session_started && linktype == LINK_TYPE_ANDROIDAUTO) {
        if(lv_obj_is_valid(guider_ui.screen_link_btn_androidauto_label_state))
        lv_label_set_text(guider_ui.screen_link_btn_androidauto_label_state,
            get_string_for_language(lang, "main_txt_Connect"));
        if(lv_obj_is_valid(guider_ui.screen_img_androiAuto)) lv_obj_clear_flag(guider_ui.screen_img_androiAuto, LV_OBJ_FLAG_HIDDEN);
    } else {
        if(lv_obj_is_valid(guider_ui.screen_link_btn_androidauto_label_state))
        lv_label_set_text(guider_ui.screen_link_btn_androidauto_label_state,
            get_string_for_language(lang, "main_txt_nConnect"));
        if(lv_obj_is_valid(guider_ui.screen_img_androiAuto)) lv_obj_add_flag(guider_ui.screen_img_androiAuto, LV_OBJ_FLAG_HIDDEN);
    }
#ifdef hicar    
    if (session_started && linktype == LINK_TYPE_HICAR) {
        if(lv_obj_is_valid(guider_ui.screen_link_btn_hicar_label_state))
            lv_label_set_text(guider_ui.screen_link_btn_hicar_label_state,
            get_string_for_language(lang, "main_txt_Connect"));
        if(lv_obj_is_valid(guider_ui.screen_img_hicar)) lv_obj_clear_flag(guider_ui.screen_img_hicar, LV_OBJ_FLAG_HIDDEN);
    } else {
        if(lv_obj_is_valid(guider_ui.screen_link_btn_hicar_label_state))
            lv_label_set_text(guider_ui.screen_link_btn_hicar_label_state,
            get_string_for_language(lang, "main_txt_nConnect"));
        if(lv_obj_is_valid(guider_ui.screen_img_hicar)) lv_obj_add_flag(guider_ui.screen_img_hicar, LV_OBJ_FLAG_HIDDEN);
    }
#endif

    /* 录风者（viidure）：手机 App 连接过即显示已连接（独立于车机互联状态） */
    if (lv_obj_is_valid(guider_ui.screen_link_btn_viidure_label_state))
        lv_label_set_text(guider_ui.screen_link_btn_viidure_label_state,
            get_string_for_language(lang, app_conn ? "main_txt_Connect" : "main_txt_nConnect"));
}
static int last_session_phoneState = -1;
static int bt_cant_connet = 0;
/* 2026-11-12 修复 HiCar 通话卡死：
 * 来电时若不在投屏，会主动 create 并跳到 screen_HiCar；
 * 这里记录跳转前的界面索引，挂断后切回去。-1 表示"通话前已在投屏，无需回退"。
 * 依据：HICAR_CALL_STATE 0=IDLE 1=RINGING 2=OFFHOOK（libzlink.h:239-243），
 * 与 CP_PHONECALL_STATE/AA_PHONECALL_STATE 的数值语义完全不同。 */
static int g_hicar_pre_call_screen = -1;
static void lvgl_handle_zlink_ui_requests(void)
{
    if (accPreparing()) return;
    lv_obj_t *cur = lv_scr_act();
    int screen_index = 0;
    int session_started = zlink_client_is_session_started();
    int linktype = zlink_get_linktype();
    // bool on_target_screen = (cur == guider_ui.screen || cur == guider_ui.screen_carPlay || cur == guider_ui.screen_androidAuto);
    for(screen_index = 0; screen_index < SCREEN_SIZE; screen_index++){
        if(cur == *screens[screen_index].screen_ptr){
            break;
        }  
    }

    static int last_session_started = -1;
    bool session_rising = (session_started == 1 && last_session_started != 1);
    last_session_started = session_started;

    if((linktype != LINK_TYPE_CARPLAY && linktype != LINK_TYPE_HICAR) && bt_cant_connet){
        // int ca11_ret = bt_serial_send("CA11");
        // printf("bt_ca11_sent ret=%d linktype=%d\n", ca11_ret, linktype);
        // if(ca11_ret == -1){
        //         printf("bt_serial_send CA11 fail\n");
        // }
        bt_cant_connet = 0;
    }


#if 1
    
    int session_phoneState = zlink_get_phone_state();
    
    if(last_session_phoneState != session_phoneState){
        printf("last_session_phoneState:%d, session_phoneState:%d\n ", last_session_phoneState, session_phoneState);
        last_session_phoneState = session_phoneState;
        if((session_phoneState == 4 || session_phoneState == 1 || session_phoneState == 2)){
            if (linktype == LINK_TYPE_CARPLAY) {
                /* 2026-11-09 修复黑屏：媒体库是 screens[8]（gui_guider.c:29），
                 * 原判断写成 7 实际匹配到 SET，导致 cleanup_playbackInterface()
                 * 从未执行 → pb.is_initialized 残留（media_main_interface.c:582 置 true，
                 * 只有 :681 的 cleanup 才置回 false）→ 再进媒体库时 init 在 :446
                 * 直接 return（打印 "Already initialized, skipping"）→ 播放界面不重建 → 黑屏。
                 * 这里只清播放界面，不调 cleanup_media_library_ui()，后者会重启录像。
                 * 2026-11-10 合并：停预览用同步的 mppHideAllPreviewsSync()，
                 * 不再用异步 sendMppWorkCmd(MPP_CMD_STOP_PREVIEW)，避免命令尚未执行完
                 * 就 create 投屏层，预览层与投屏层抢同一 VO 层。 */
                if(screen_index == 2){
                    mppHideAllPreviewsSync();
                }else if(screen_index == 8){
                    cleanup_playbackInterface();
                    mppHideAllPreviewsSync();
                } 

                zlink_client_reset_video_prebuffer();
                zlink_client_set_video_active(1);
                zlink_client_request_video_focus(1);
                
                
                int disp_w = 720;
                int disp_h = 1440;
                int cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);
                
                zlink_client_request_video_focus(0);

                ui_post_task(link_switch_page_task, (void *)(long)0);

                if (cr == 0)
                    link_ui_on_projection_entered();
            } else if (linktype == LINK_TYPE_ANDROIDAUTO) {
                /* 2026-11-09 修复黑屏：媒体库是 screens[8]（gui_guider.c:29），
                 * 原判断写成 7 实际匹配到 SET，导致 cleanup_playbackInterface()
                 * 从未执行 → pb.is_initialized 残留（media_main_interface.c:582 置 true，
                 * 只有 :681 的 cleanup 才置回 false）→ 再进媒体库时 init 在 :446
                 * 直接 return（打印 "Already initialized, skipping"）→ 播放界面不重建 → 黑屏。
                 * 这里只清播放界面，不调 cleanup_media_library_ui()，后者会重启录像。
                 * 2026-11-10 合并：停预览用同步的 mppHideAllPreviewsSync()，
                 * 不再用异步 sendMppWorkCmd(MPP_CMD_STOP_PREVIEW)，避免命令尚未执行完
                 * 就 create 投屏层，预览层与投屏层抢同一 VO 层。 */
                if(screen_index == 2){
                    mppHideAllPreviewsSync();
                }else if(screen_index == 8){
                    cleanup_playbackInterface();
                    mppHideAllPreviewsSync();
                } 


                zlink_client_reset_video_prebuffer();
                zlink_client_set_video_active(1);
                zlink_client_request_video_focus(1);
                
                
                int disp_w = 720;
                int disp_h = 1440;
                int cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);
                
                zlink_client_request_video_focus(0);

                ui_post_task(link_switch_page_task, (void *)(long)1);

                if (cr == 0)
                    link_ui_on_projection_entered();
            }
#ifdef hicar
            else if (linktype == LINK_TYPE_HICAR) {
                /* 2026-11-09 修复黑屏：媒体库是 screens[8]（gui_guider.c:29），
                 * 原判断写成 7 实际匹配到 SET，导致 cleanup_playbackInterface()
                 * 从未执行 → pb.is_initialized 残留（media_main_interface.c:582 置 true，
                 * 只有 :681 的 cleanup 才置回 false）→ 再进媒体库时 init 在 :446
                 * 直接 return（打印 "Already initialized, skipping"）→ 播放界面不重建 → 黑屏。
                 * 这里只清播放界面，不调 cleanup_media_library_ui()，后者会重启录像。
                 * 2026-11-10 合并：停预览用同步的 mppHideAllPreviewsSync()，
                 * 不再用异步 sendMppWorkCmd(MPP_CMD_STOP_PREVIEW)，避免命令尚未执行完
                 * 就 create 投屏层，预览层与投屏层抢同一 VO 层。
                 *
                 * 2026-11-12 修复 HiCar 通话卡死：本分支由外层 (state==4||1||2) 触发，
                 * 那组数值是按 CP_PHONECALL_STATE 语义写的（4=通话中），而 HiCar 的
                 * 1=RINGING、2=OFFHOOK 同样命中（libzlink.h:239-243），于是每通电话都会
                 * 走一遍"要焦点 → create → 让焦点"。后果：① create 时 cedarc 重复注册；
                 * ② 让出焦点后手机不再回送 focus=1，destroy 永不执行，g_ctx.running 恒 true，
                 * 画面停在通话帧、点不动、与底图重影。
                 * 现在：通话界面由手机侧经视频流推送，已在投屏时不再重建；只有原本不在投屏
                 * 时才 create（满足"主界面来电自动跳投屏"），并记下原界面供挂断切回。 */
                if(screen_index == 2){
                    mppHideAllPreviewsSync();
                }else if(screen_index == 8){
                    cleanup_playbackInterface();
                    mppHideAllPreviewsSync();
                } 

                int cr = 0;
                if (!carplay_display_is_running()) {
                    g_hicar_pre_call_screen = screen_index;   /* 记下跳转前的界面 */
                    zlink_client_reset_video_prebuffer();
                    zlink_client_set_video_active(1);
                    zlink_client_request_video_focus(1);

                    int disp_w = 720;
                    int disp_h = 1440;
                    cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);

                    zlink_client_request_video_focus(0);
                } else {
                    printf("[hicar-call] display already running, keep it (pre=%d)\n",
                           g_hicar_pre_call_screen);
                }

                ui_post_task(link_switch_page_task, (void *)(long)2);

                if (cr == 0)
                    link_ui_on_projection_entered();
            }
#endif
        } else if (session_phoneState == 0 && linktype == LINK_TYPE_HICAR) {
            /* 2026-11-12 修复 HiCar 挂断卡死：原来只有手机主动发 focus=1 时才会
             * carplay_display_destroy()，但通话结束手机只发 HICAR_CALL_STATE:0、
             * 不发 focus，导致 g_ctx.running 恒 true：画面停在最后一帧通话画面、
             * 点击无响应、与底图重影，且下一通电话 create 被 "already running" 跳过。
             * 这里在挂断时兜底退出投屏，并切回通话前的界面（-1 表示通话前已在投屏，不动）。 */
            printf("[hicar-call] idle: pre_call_screen=%d running=%d\n",
                   g_hicar_pre_call_screen, carplay_display_is_running());
            if (g_hicar_pre_call_screen >= 0) {
                if (carplay_display_is_running()) {
                    carplay_display_destroy();
                    carplay_link_touch_set_active(0);
                }
                int back = g_hicar_pre_call_screen;
                g_hicar_pre_call_screen = -1;
                if (back >= 0 && back < SCREEN_SIZE && back != 5) {
                    bsd_dbg_ui_switch("back");
                    ui_load_scr_animation(&guider_ui, screens[back].screen_ptr,
                        *screens[back].screen_del_ptr,
                        screens[screen_index].screen_del_ptr,
                        screens[back].setup_func,
                        LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
                }
            }
        }
    }

    if (session_rising) {
        printf("#### session_rising\n");
        if (linktype == LINK_TYPE_CARPLAY || linktype == LINK_TYPE_HICAR){
            /* 2026-10-28 实测回退：CarPlay 分支改用 "DA"（只断 A2DP、保留 HFP）会让无线 CarPlay
             * 周期性 END(6)→WAIT_INIT→重连（3.txt:361→384 起共 6 轮，每轮 DA 后二十行内结束），
             * 不可用。恢复 "CD"（HFP && A2DP 全断）。头盔音频与自动回连的取舍见 LRN-20261028-002。 */
            printf("bt_link_disconnect_cmd=CD (revert-DA build)\n");
            if(bt_serial_send("CD") == -1){
                printf("bt_serial_send CD fail\n");
            }

            // if(bt_serial_send("CA00") == -1){
            //     printf("bt_serial_send CA00 fail\n");
            // }
            // printf("bt_link_disconnect_cmd=CA00\n");
            bt_cant_connet = 1;
        }
        else if(linktype == LINK_TYPE_ANDROIDAUTO){
            if(bt_serial_send("DA") == -1){
                printf("bt_serial_send DA fail\n");
            }
        }
    }
    
#endif
    if (session_rising) {
        if (linktype == LINK_TYPE_CARPLAY) {
            /* 2026-11-09 修复黑屏：同上，媒体库是 screens[8]（gui_guider.c:29），
             * 原写 7 匹配到 SET，cleanup_playbackInterface() 从未执行。
             * 2026-11-10 合并：停预览改用同步的 mppHideAllPreviewsSync()。 */
            if(screen_index == 2){
                mppHideAllPreviewsSync();
            }else if(screen_index == 8){
                cleanup_playbackInterface();
                mppHideAllPreviewsSync();
            }  
            ui_post_task(link_switch_page_task, (void *)(long)0);

            zlink_client_reset_video_prebuffer();
            /* 先请求手机推流，create 期间的数据由队列缓存，避免首帧 IDR 被丢弃 */
            zlink_client_set_video_active(1);
            zlink_client_request_video_focus(1);
            int disp_w = 720;
            int disp_h = 1440;
            int cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);
            zlink_client_request_video_focus(0);


            if (cr == 0)
                link_ui_on_projection_entered();
        } else if (linktype == LINK_TYPE_ANDROIDAUTO) {
            /* 2026-11-09 修复黑屏：同上，媒体库是 screens[8]（gui_guider.c:29），
             * 原写 7 匹配到 SET，cleanup_playbackInterface() 从未执行。
             * 2026-11-10 合并：停预览改用同步的 mppHideAllPreviewsSync()。 */
            if(screen_index == 2){
                mppHideAllPreviewsSync();
            }else if(screen_index == 8){
                cleanup_playbackInterface();
                mppHideAllPreviewsSync();
            } 
            ui_post_task(link_switch_page_task, (void *)(long)1);

            zlink_client_reset_video_prebuffer();
            /* 先请求手机推流，create 期间的数据由队列缓存，避免首帧 IDR 被丢弃 */
            zlink_client_set_video_active(1);
            zlink_client_request_video_focus(1);
            int disp_w = 720;
            int disp_h = 1440;
            int cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);
            zlink_client_request_video_focus(0);

            if (cr == 0)
                link_ui_on_projection_entered();
        } 
#ifdef hicar
        else if (linktype == LINK_TYPE_HICAR) {
            /* 2026-11-09 修复黑屏：同上，媒体库是 screens[8]（gui_guider.c:29），
             * 原写 7 匹配到 SET，cleanup_playbackInterface() 从未执行。
             * 2026-11-10 合并：停预览改用同步的 mppHideAllPreviewsSync()。 */
            if(screen_index == 2){
                mppHideAllPreviewsSync();
            }else if(screen_index == 8){
                cleanup_playbackInterface();
                mppHideAllPreviewsSync();
            } 
            ui_post_task(link_switch_page_task, (void *)(long)2);

            zlink_client_reset_video_prebuffer();
            /* 先请求手机推流，create 期间的数据由队列缓存，避免首帧 IDR 被丢弃 */
            zlink_client_set_video_active(1);
            zlink_client_request_video_focus(1);
            int disp_w = 720;
            int disp_h = 1440;
            int cr = carplay_display_create(0, 0, disp_w, disp_h, SRC_WIDTH, SRC_HEIGHT);
            zlink_client_request_video_focus(0);

            if (cr == 0)
                link_ui_on_projection_entered();
        }
#endif
    }

    int link_type = zlink_client_take_pending_home_request();
    if (link_type != 0) {
        /* 2026-12-18：pending 只由手机的 focus(1)（CarPlay 的 Exit 图标）产生。
         * 原来要求当前界面精确等于某个投屏界面才切回主页，请求在“界面还在
         * screen_link / 正在切页”时被取走就丢弃；现在放宽到所有互联相关页面。
         * 注意：不能放宽到任意页面——按键从投屏切到后视预览时也会走退出流程，
         * 若把 DVR/预览也当目标，会表现为“切后视马上退回主界面”。 */
        lv_obj_t *cur_now = lv_scr_act();
        int on_link_page = (cur_now == guider_ui.screen_carPlay)
                        || (cur_now == guider_ui.screen_androidAuto)
                        || (cur_now == guider_ui.screen_link);
#ifdef hicar
        on_link_page = on_link_page || (cur_now == guider_ui.screen_HiCar);
#endif
        if (on_link_page && screen_index >= 0 && screen_index < SCREEN_SIZE) {
            bsd_dbg_ui_switch("home");
            ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del,
                                  screens[screen_index].screen_del_ptr, setup_scr_screen,
                                  LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
            link_ui_on_projection_exited();
        }
    }
    /* 2026-10-28：CarPlay 断开后由车机主动回连手机（内部 10s 节流、5 分钟超时） */
    // zlink_client_try_auto_reconnect();
    lvgl_refresh_main_link_labels();
}
#endif

extern void resetDashAnalogTimer(int delay_ms);
/* Only coalesce lock reminders and screen saver resets, never pointer reports. */
static atomic_bool touch_work_pending;
static void touch_event_work(void *arg){
    (void)arg;
    atomic_store(&touch_work_pending, false);
    if(accBacklightOff()) return;
    if(!get_touch_statu()){
        if(is_popup_visible_v8()) close_popup_v8();
        show_popup_simple_v8(get_string_for_language(g_sys_Data.current_language,"main_txt_Locked"));
    }
    if(g_sys_Data.agingMode.screenSaveSw){
        resetDashAnalogTimer(g_sys_Data.agingMode.screenSaveTime*1000);
    }
}

static void touch_event_cb(){
    if (accBacklightOff()) return;
    /* 2026-10-13 根因修复：本回调在 link_touch 触摸线程(tid=1145)执行，
     * lv_async_call 内部 lv_mem_alloc + timer 链操作 = 跨线程写 LVGL 堆（无锁 tlsf），
     * 即"媒体库来回切换卡死"的根因（ERR-20261013-009 实锤）。
     * 改走 ui_post_task 主线程任务队列。touch_event_work 签名与 ui_task_fn 一致。 */
    if(atomic_exchange(&touch_work_pending, true)) return;
    if(ui_post_task(touch_event_work, NULL) != 0)
        atomic_store(&touch_work_pending, false);
}

static void createOverlayRecImg(void){
	//Write codes screen_img_rec
	lv_obj_t* layer_top = lv_layer_top();
	guider_ui.screen_img_rec = lv_img_create(layer_top);
	lv_img_set_src(guider_ui.screen_img_rec, "S:/opt/work/app/carplay/image_resources/stabar/rec_sta.png");
	lv_img_set_pivot(guider_ui.screen_img_rec, 50,50);
	lv_img_set_angle(guider_ui.screen_img_rec, 0);
	lv_obj_set_pos(guider_ui.screen_img_rec, 1390, 5);
	lv_obj_set_size(guider_ui.screen_img_rec, 50, 50);
	lv_obj_add_flag (guider_ui.screen_img_rec, LV_OBJ_FLAG_HIDDEN);
}


/* 2026-10-13 卡死定位：全局 LVGL 堆心跳探针。
 * 必须先打印标签再检查——lv_mem_test() 内部 lv_tlsf_check() 发现不一致会直接断言，
 * LV_ASSERT_HANDLER 会挂住 LVGL 线程，"检查后打印"的分支永远执行不到。 */
/* 2026-10-13 根因修复：主线程 UI 任务队列（见 ui_async.h 注释） */
#define UI_ASYNC_Q_MAX 256   /* 触摸洪流下 64 槽会拥塞丢弃（P1 实测 queue full）*/
typedef struct { ui_task_fn fn; void *arg; } ui_task_t;
static ui_task_t s_ui_tasks[UI_ASYNC_Q_MAX];
static int s_ui_task_head = 0, s_ui_task_tail = 0;
static pthread_mutex_t s_ui_task_mutex = PTHREAD_MUTEX_INITIALIZER;
static int s_ui_async_started = 0;

static void ui_async_worker_cb(lv_timer_t *t)
{
    (void)t;
    for(;;) {
        pthread_mutex_lock(&s_ui_task_mutex);
        if(s_ui_task_head == s_ui_task_tail) {
            pthread_mutex_unlock(&s_ui_task_mutex);
            break;
        }
        ui_task_t task = s_ui_tasks[s_ui_task_head];
        s_ui_task_head = (s_ui_task_head + 1) % UI_ASYNC_Q_MAX;
        pthread_mutex_unlock(&s_ui_task_mutex);
        if(task.fn) task.fn(task.arg);
    }
}

int ui_post_task(ui_task_fn fn, void *arg)
{
    if(!fn) return -1;
    pthread_mutex_lock(&s_ui_task_mutex);
    int next = (s_ui_task_tail + 1) % UI_ASYNC_Q_MAX;
    if(next == s_ui_task_head) {
        pthread_mutex_unlock(&s_ui_task_mutex);
        printf("[UI-ASYNC] queue full, task dropped!\n");
        return -1;
    }
    s_ui_tasks[s_ui_task_tail].fn = fn;
    s_ui_tasks[s_ui_task_tail].arg = arg;
    s_ui_task_tail = next;
    pthread_mutex_unlock(&s_ui_task_mutex);
    return 0;
}

void ui_async_init(void)
{
    if(s_ui_async_started) return;
    s_ui_async_started = 1;
    lv_timer_create(ui_async_worker_cb, 100, NULL);
}


#ifdef ENABLE_CARPLAY
/* 2026-11-12：BSD 报警后视弹窗。
 * 规则：
 *   1) 设置项「BSD后视弹窗开关」关闭时不弹；
 *   2) 任意界面都弹；但 DVR 预览占用后视层、以及回放（视频播放）界面不弹；
 *   3) 报警期间持续显示后视，不再周期性收起/重拉；
 *   4) 报警结束后继续显示 BSD_REAR_VIEW_HOLD_MS（2s）再收起；
 *      保持期间再次报警则清除该计时，待下次报警结束重新计满 2s。
 *
 * 2026-11-24 分屏：投屏页（carPlay/androidAuto/HiCar）且投屏在运行时，
 * 改为左半投屏 / 右半后视（等分拉伸，同 DVR 双路）；其它界面仍是全屏后视。
 *
 * 任意界面可见的实现：后视走 VO 层（vipp8）送显，LVGL 只画 UI 层。
 * DVR / CarPlay / HiCar / AndroidAuto 界面背景 bg_opa=0（透传），VO 后视层能透出；
 * 主界面 / 设置 / 胎压 / GPS 等界面不透明，会把 VO 后视层整块盖住，
 * 这就是"只有互联界面能弹出后视"的原因。所以拉起后视时切到一个全透明、
 * 无控件的临时屏让后视完整透出，收起时再切回原界面。
 * BSD 报警图标在 layer_top 上，不受影响。 */
#define BSD_REAR_VIEW_RETRY_MS 10000  /* 后视通道不可用时的重试间隔 */
#define BSD_REAR_VIEW_HOLD_MS  2000   /* 报警结束后继续显示时长 */

/* 2026-11-12：回放（视频播放）界面是否正在显示，定义在 MediaLibrary/videoLibrary.c */
extern bool video_library_is_playing(void);

static int     g_bsd_rear_view_ui_on = 0;
static int     g_bsd_rear_view_split_on = 0;  /* 本次接管是否为分屏（投屏运行时） */
static int     g_bsd_rear_view_layout_on = -1; /* 当前布局：0=全屏, 1=后视左半, 2=后视右半 */
static int64_t g_bsd_rear_view_next_at = 0;   /* 允许下一次拉起的时刻（失败重试用） */
static int64_t g_bsd_rear_view_hold_at = 0;   /* 报警结束后保持显示的截止时刻，0=未启动 */
static lv_obj_t *g_bsd_rear_scr      = NULL;  /* 全透明临时屏 */
static lv_obj_t *g_bsd_rear_prev_scr = NULL;  /* 拉起前的界面，用于恢复 */

static int64_t bsd_rear_view_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 2026-11-24：当前是否停在互联投屏页。BSD 分屏只在这个页面生效，
 * 其它界面（主页/设置/DVR 等）沿用原来的全屏后视 + 透明临时屏逻辑。 */
static int bsd_link_screen_active(void)
{
    lv_obj_t *act = lv_scr_act();
    if (act == NULL) return 0;
    return act == guider_ui.screen_carPlay ||
           act == guider_ui.screen_androidAuto ||
           act == guider_ui.screen_HiCar;
}

static void bsd_rear_view_ui_enter(void)
{
    /* 分屏：投屏页本身 bg_opa=0，后视从右半透出，不需要切透明屏；
     * 切屏会把投屏页（含返回按钮）换掉，收起时还得恢复。 */
    if (carplay_display_is_running() && bsd_link_screen_active()) {
        printf("[bsd_dbg] ui_enter keep (link page, act=%p)\n", (void *)lv_scr_act());
        g_bsd_rear_prev_scr = NULL;
        return;
    }
    printf("[bsd_dbg] ui_enter transparent (proj_running=%d link_active=%d act=%p)\n",
           carplay_display_is_running(), bsd_link_screen_active(), (void *)lv_scr_act());
    /* 透明屏可能被其它界面切换流程连带销毁，失效则重建 */
    if (g_bsd_rear_scr != NULL && !lv_obj_is_valid(g_bsd_rear_scr)) {
        g_bsd_rear_scr = NULL;
    }
    if (g_bsd_rear_scr == NULL) {
        g_bsd_rear_scr = lv_obj_create(NULL);
        lv_obj_set_size(g_bsd_rear_scr, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_opa(g_bsd_rear_scr, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(g_bsd_rear_scr, 0, 0);
        lv_obj_set_style_pad_all(g_bsd_rear_scr, 0, 0);
        lv_obj_clear_flag(g_bsd_rear_scr, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(g_bsd_rear_scr, LV_OBJ_FLAG_CLICKABLE);
    }

    if (lv_scr_act() == g_bsd_rear_scr) {
        g_bsd_rear_prev_scr = NULL;
        return;
    }
    g_bsd_rear_prev_scr = lv_scr_act();
    lv_scr_load(g_bsd_rear_scr);
}

static void bsd_rear_view_ui_exit(void)
{
    /* 仅当仍停在透明屏上才恢复，避免覆盖用户/物理按键主动切换的界面 */
    if (g_bsd_rear_prev_scr != NULL &&
        lv_obj_is_valid(g_bsd_rear_prev_scr) &&
        lv_scr_act() == g_bsd_rear_scr) {
        printf("[bsd_dbg] ui_exit restore prev=%p act=%p\n",
               (void *)g_bsd_rear_prev_scr, (void *)lv_scr_act());
        lv_scr_load(g_bsd_rear_prev_scr);
    } else {
        printf("[bsd_dbg] ui_exit no-restore (prev=%p act=%p bsd_scr=%p)\n",
               (void *)g_bsd_rear_prev_scr, (void *)lv_scr_act(), (void *)g_bsd_rear_scr);
    }
    g_bsd_rear_prev_scr = NULL;
}

static void bsd_rear_view_hide_now(void)
{
    if (g_bsd_rear_view_ui_on) {
        g_bsd_rear_view_ui_on = 0;
        g_bsd_rear_view_split_on = 0;
        g_bsd_rear_view_layout_on = -1;
        bsd_rear_view_ui_exit();
        mppBsdRearViewHide();
    }
    g_bsd_rear_view_next_at = 0;
    g_bsd_rear_view_hold_at = 0;
}

/* 2026-11-28：按键切页前收起 BSD 后视。
 * 原因：BSD 后视会切到"透明临时屏"（g_bsd_rear_scr），它不属于 screens[]，
 * 按键切页会把当前屏整体换掉，后视层被新页面盖住；而 ui_on 仍是 1，
 * 下一拍定时器认为"已显示"不会重拉 → 报警期间后视消失。
 * 先收起（复位状态 + 恢复原屏），下一拍定时器按当前报警状态重新拉起，行为一致。
 * 调用方 functionKey.c 的 switchPageEvent 已在 LVGL 主线程，无跨线程问题。 */
void bsd_rear_view_dismiss_for_switch(void)
{
    if (g_bsd_rear_view_ui_on)
        bsd_rear_view_hide_now();
}

/* 2026-11-27 按报警方向决定后视布局（需求规则）：
 *   仅左侧来车        -> 1（后视左半 + 投屏右半）
 *   仅右侧来车        -> 2（后视右半 + 投屏左半）
 *   仅正后            -> 0（全屏后视）
 *   任意双侧/三侧     -> 0（全屏后视）
 * 返回 -1 表示无报警。 */
static int bsd_rear_view_pick_layout(void)
{
	/* 工位验证开关：/tmp/bsd_split_test 存在时强制“仅左侧”布局（后视左半 + 投屏右半），
	 * 不依赖 BSD 算法与车速，用于在没有报警源的情况下复现/验证分屏显示链路。
	 * /tmp 是 tmpfs，重启即失效；量产不受影响。 */
	if (access("/tmp/bsd_split_test", F_OK) == 0)
		return 1;

	int l = (get_bsd_alarm_left_status()  != ALARM_NONE);
	int m = (get_bsd_alarm_mid_status()   != ALARM_NONE);
	int r = (get_bsd_alarm_right_status() != ALARM_NONE);
	int n = l + m + r;

	if (n == 0)
		return -1;
	if (n >= 2 || m)
		return 0;   /* 含正后，或多侧同时报警：全屏后视 */
	if (r)
		return 2;   /* 仅右侧 */
	return 1;       /* 仅左侧 */
}

static void bsd_rear_view_timer_cb(lv_timer_t *timer)
{
	(void)timer;
	int layout;
	int64_t now;

	if (accPreparing() || !g_sys_Data.bsd_set.BSD_rear_view_switch) {
		bsd_rear_view_hide_now();
		return;
	}

	layout = bsd_rear_view_pick_layout();

	/* 2026-11-27 探针：状态变化时打印一次（不刷屏），用于排查"后视不拉起" */
	{
		static int dbg_last_layout = -2, dbg_last_ui = -1;
		if (layout != dbg_last_layout || g_bsd_rear_view_ui_on != dbg_last_ui) {
			dbg_last_layout = layout;
			dbg_last_ui = g_bsd_rear_view_ui_on;
			printf("[bsd_dbg] tick layout=%d ui_on=%d layout_on=%d act=%p link=%d proj=%d ready=%d mode=%d\n",
			       layout, g_bsd_rear_view_ui_on, g_bsd_rear_view_layout_on,
			       (void *)lv_scr_act(), bsd_link_screen_active(),
			       carplay_display_is_running(), carplay_display_split_ready(),
			       get_preview_mode());
		}
	}

	/* DVR 预览占用后视层、或正在回放视频：立即收起并复位节奏 */
	if (get_preview_mode() != PREVIEW_NONE || video_library_is_playing()) {
		bsd_rear_view_hide_now();
		return;
	}

	/* 分屏接管期间投屏被销毁或已离开投屏页：立即收起，
	 * 否则半屏后视会一直留在屏幕上（全屏模式不受影响）。 */
	if (g_bsd_rear_view_ui_on && g_bsd_rear_view_split_on &&
	    (!carplay_display_is_running() || !bsd_link_screen_active())) {
		bsd_rear_view_hide_now();
		return;
	}

	now = bsd_rear_view_now_ms();

	if (layout >= 0) {
		int split_ok;

		/* 报警期间持续显示；期间再次报警会清掉“结束保持”的隐藏计时 */
		g_bsd_rear_view_hold_at = 0;

		/* 分屏布局需要投屏在运行且分屏层可用，否则降级为全屏后视 */
		split_ok = carplay_display_is_running() &&
		           carplay_display_split_ready() &&
		           bsd_link_screen_active();
		if (layout != 0 && !split_ok)
			layout = 0;

		if (!g_bsd_rear_view_ui_on) {
			if (now >= g_bsd_rear_view_next_at) {
				if (mppBsdRearViewShow(layout) == 0) {
					bsd_rear_view_ui_enter();
					g_bsd_rear_view_ui_on = 1;
					g_bsd_rear_view_split_on = (layout != 0);
					g_bsd_rear_view_layout_on = layout;
				} else {
					/* 后视通道不可用：拉长重试间隔，避免反复失败刷日志 */
					g_bsd_rear_view_next_at = now + BSD_REAR_VIEW_RETRY_MS;
				}
			}
		} else if (layout != g_bsd_rear_view_layout_on) {
			/* 报警方向组合变化（如 左 → 左+右）：原地切换布局 */
			if (mppBsdRearViewShow(layout) == 0) {
				g_bsd_rear_view_split_on = (layout != 0);
				g_bsd_rear_view_layout_on = layout;
				printf("[bsd_split] layout switch -> %d\n", layout);
			}
		}
		return;
	}

	/* 报警结束：继续显示 BSD_REAR_VIEW_HOLD_MS 后收起 */
	if (g_bsd_rear_view_ui_on) {
		if (g_bsd_rear_view_hold_at == 0) {
			g_bsd_rear_view_hold_at = now + BSD_REAR_VIEW_HOLD_MS;
		} else if (now >= g_bsd_rear_view_hold_at) {
			bsd_rear_view_hide_now();
		}
	}
}
#endif

/* 2026-11-26：每 60 秒打印一次运行状态，用于定位“跑几小时后 CPU 持续升高”。
 * 关注趋势：
 *   threads 单调上涨 -> 线程泄漏；
 *   rss 单调上涨     -> 内存/对象泄漏（界面、图片未释放）；
 *   anim 单调上涨    -> 定时器/滚动动画累积；
 *   lvmem_used/frag 上涨 -> LVGL 堆泄漏或碎片化；
 * 以上都平稳而 CPU 仍上涨，则是重绘面积或 printf 等固定开销变大。 */
static void ui_runtime_diag_cb(lv_timer_t *t)
{
    (void)t;
    long rss_kb = -1;
    int threads = -1;
    FILE *fp = fopen("/proc/self/status", "r");
    if(fp){
        char line[160];
        while(fgets(line, sizeof(line), fp)){
            if(strncmp(line, "VmRSS:", 6) == 0) rss_kb = atol(line + 6);
            else if(strncmp(line, "Threads:", 8) == 0) threads = atoi(line + 8);
        }
        fclose(fp);
    }

    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);

    /* LVGL 定时器总数：界面反复创建/退出时最容易泄漏，且非动画类定时器不会体现在 anim 计数里 */
    int timer_cnt = 0;
    lv_timer_t *tm = lv_timer_get_next(NULL);
    while(tm){
        timer_cnt++;
        tm = lv_timer_get_next(tm);
    }

    lv_disp_t *disp = lv_disp_get_default();
    printf("[diag] threads=%d rss=%ldKB anim=%d timer=%d lvmem_used=%uKB lvmem_free=%uKB used_pct=%u%% frag=%u%% screens=%u\n",
           threads, rss_kb, (int)lv_anim_count_running(), timer_cnt,
           (unsigned)((mon.total_size - mon.free_size) / 1024),
           (unsigned)(mon.free_size / 1024),
           (unsigned)mon.used_pct, (unsigned)mon.frag_pct, disp ? (unsigned)disp->screen_cnt : 0U);
    fflush(stdout);
}

int lvgl_main(int w, int h)
{
    printf("-------%s:%d-----------------\n",__func__,__LINE__);
    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    // uint32_t rotated = LV_DISP_ROT_NONE;
    uint32_t rotated = LV_DISP_ROT_90;


    /*LittlevGL init*/
    lv_init();

    /*Linux frame buffer device init*/
    sunxifb_init(rotated);

    /*A buffer for LittlevGL to draw the screen's content*/
    static uint32_t width, height;
    sunxifb_get_sizes(&width, &height);

    static lv_color_t *buf;
    buf = (lv_color_t*) sunxifb_alloc(width * height * sizeof(lv_color_t),
            "lv_examples");

    if (buf == NULL) {
        sunxifb_exit();
        printf("malloc draw buffer fail\n");
        return 0;
    }

    static lv_color_t *buf1;
    buf1 = (lv_color_t*) sunxifb_alloc(width * height * sizeof(lv_color_t),
            "lv_examples1");

    if (buf1 == NULL) {
        sunxifb_exit();
        printf("malloc draw buffer fail\n");
        return 0;
    }

    /*Initialize a descriptor for the buffer*/
    static lv_disp_draw_buf_t disp_buf;
    lv_disp_draw_buf_init(&disp_buf, buf, buf1, width * height);

    /*Initialize and register a display driver*/
    disp_drv.draw_buf   = &disp_buf;
    disp_drv.flush_cb   = sunxifb_flush;
    disp_drv.hor_res    = width;
    disp_drv.ver_res    = height;
    disp_drv.rotated    = rotated;
    disp_drv.antialiasing =1;
    disp_drv.screen_transp = 1;
#ifndef USE_SUNXIFB_G2D_ROTATE
    if (rotated != LV_DISP_ROT_NONE)
        disp_drv.sw_rotate = 1;
#endif
    lv_disp_drv_register(&disp_drv);

#ifdef ENABLE_CARPLAY
    /* Same hor/ver/rot as disp_drv: matches lv_indev pointer rotation for zlink coords */
    carplay_link_touch_configure((int)width, (int)height, (int)rotated);
#endif
    
    touch_init();

//------------------------------------------------

    lv_timer_create(bt_status_check_timer, 500, NULL);
    /* 2026-12-10：启动 WiFi 状态轮询线程。WIFIConnect_is_connected_cached()
     * 依赖它刷新缓存；WLAN 信道页入口要用这个状态拦截“连着 WiFi 时改信道”。 */
    WIFIConnect_start_status_poll();

    setup_ui(&guider_ui);
	lv_task_handler();
    custom_init(&guider_ui);
    
    createOverlayRecImg();
#if 1
    // bsd_draw_zones_line();

    /* 2026-11-12：200ms → 50ms。录像启停状态每 tick 只取一条，200ms 会让
     * "停止完成 → REC 图标熄灭/提示"最多再多等一个周期；缩短周期可明显改善
     * 停止录像的感知延迟（回调本身只做 get_message 非阻塞取消息，开销很小）。 */
    lv_timer_create(mpp_work_state_timer_cbk, 50, NULL);
    /* 2026-10-13 根因修复：启动主线程 UI 任务队列消费定时器（必须在 lv_init 之后！） */
    ui_async_init();

    /* 2026-10-13 卡死定位：全局 LVGL 堆心跳探针（1s 一次，LVGL 线程）。
     * 目的：任何界面/路径造成的堆损坏最迟 1s 内被发现，且断言前最后一条 probe
     * 标签即定位到邻域（此前只有媒体库/DVR 局部探针，拍照等路径无探针，
     * 10-13 那次"点击拍照卡死"就因为窗口内无探针而无法判定损坏点）。 */


    /* 2026-11-06 顺序调整：先把 STATEBAR 命令入队，再发 VIIDURE。
     * MPP 工作线程是单线程串行执行命令；cmd=18(VIIDURE_CREATE→dev_init→GetDiskSpace→statvfs)
     * 在大容量刚格式化 TF 卡上可能在内核里做全 FAT 扫描、阻塞 1s+，导致 cmd=19(STATEBAR)
     * 迟迟不执行，而 state_bar_monitor_timer_cb 已按 1000ms 周期运行 → 访问未初始化的
     * staMsgQueue 段错误（stateBarMonitor.c 内已加就绪守卫，这里再做时序上的规避）。 */
    sendMppWorkCmd(MPP_CMD_STATEBAR_CREATE);
    sendMppWorkCmd(MPP_CMD_VIIDURE_CREATE);
    create_viidure_service_cbk();

    lv_timer_create(state_bar_monitor_timer_cb, 1000, NULL);

    lv_timer_create(gps_monitor_timer_cb, 1000, NULL);

    touch_event_cb_register(touch_event_cb);

    createAccPcmMonitor();
    if(g_sys_Data.agingMode.screenSaveSw){
        createDashAnalogTimer(g_sys_Data.agingMode.screenSaveTime*1000);
    }

    if(g_sys_Data.agingMode.scrennShotSW){
        screenshot_thread_start();
    }

    if(g_sys_Data.themeMode == THEME_AUTO){
        createLightPerceptionThread();
        autoModeTimer = lv_timer_create(creatAutoModeTimerCbk, 1000, NULL);
    }
 
	tire_ui_refresh_now();

    /* 每 60 秒输出一次运行状态（线程数/RSS/动画数/LVGL 堆），用于排查长时间运行 CPU 升高 */
    lv_timer_create(ui_runtime_diag_cb, 60000, NULL);
#endif
//--------------------------------------------------------------
    /*Handle LitlevGL tasks (tickless mode)*/
    while(1) {
        lv_task_handler();
#ifdef ENABLE_CARPLAY
        lvgl_handle_zlink_ui_requests();
#endif
    if(access(BSD_AUTH_KEY_PATH, F_OK) == 0){
        if(get_bsd_handle() == NULL){
            if(bsd_init() != EXIT_SUCCESS){
                printf("[lvgl] bsd init fail!\n");
            }else{
                bsd_alarm_init();
                lv_timer_create(bsd_alarm_ui_flush_cb, 340, NULL);
#ifdef ENABLE_CARPLAY
                /* BSD 报警期间拉起后视：停留 3s 后回到原界面，报警持续则循环 */
                lv_timer_create(bsd_rear_view_timer_cb, 100, NULL);
#endif
            }
        }
    }
	if(zlink_get_hicar_pin_code_status()){
        char pincode[7];
        zlink_get_hicar_pincode(pincode, sizeof(pincode));

        hicar_pop_create(pincode);

        zlink_set_hicar_pin_code_status(false);
    }

    if(zlink_get_linktype() == LINK_TYPE_HICAR){
        hicar_pop_destory();
    }

        usleep(5000);
    }
    destoryStaBarMonitor();
    
    sunxifb_free((void**) &buf, "lv_examples");
    sunxifb_free((void**) &buf1, "lv_examples1");
    sunxifb_exit();
    return 0;
}

/*Set in lv_conf.h as `LV_TICK_CUSTOM_SYS_TIME_EXPR`*/
uint32_t custom_tick_get(void)
{
    static uint64_t start_ms = 0;
    if(start_ms == 0) {
        struct timeval tv_start;
        gettimeofday(&tv_start, NULL);
        start_ms = (tv_start.tv_sec * 1000000 + tv_start.tv_usec) / 1000;
    }

    struct timeval tv_now;
    gettimeofday(&tv_now, NULL);
    uint64_t now_ms;
    now_ms = (tv_now.tv_sec * 1000000 + tv_now.tv_usec) / 1000;

    uint32_t time_ms = now_ms - start_ms;
    return time_ms;
}
int the_tick_to_extern(void){
    return custom_tick_get();
}

void* LvglMain(void *arg) {
    thread_map_log("LvglMain(UI)");
    lvgl_main(screanWidth, screanHeight);  //while(1)

    return NULL;
}
#ifdef MPP_DEBUG
#include "mpp_new_fun.h"
static mpp_camera_para_conf_new vipp0_config;
static mpp_camera_para_conf_new vipp8_config;
#endif
int LvglService(int w, int h) {
	screanWidth = w;
	screanHeight = h;
//---------------------------上电获取储存数据------------------
    storageData_init(STORAGE_DATA_PATH, true);
    g_sys_Data.backlight = storageData_getInt("backlight", 80);
    g_sys_Data.themeMode = storageData_getInt("themeMode", THEME_AUTO);
    g_sys_Data.dvr_dev_set.splitScreenDisp = storageData_getInt("splitScreenDisp", DISPLAY_NORMAL);
    g_sys_Data.current_language = storageData_getInt("current_language", LANG_ENGLISH);
    g_sys_Data.carTripSwitch = storageData_getBool("carTripSwitch", true);
    g_sys_Data.resetFactory = storageData_getBool("resetFactory", true);
    g_sys_Data.carTripSwitch = storageData_getBool("carTripSwitch", true);
    g_sys_Data.dvr_dev_set.recorderTime = storageData_getInt("recorderTime", RECORDER_3);
    g_sys_Data.dvr_dev_set.recorderUrgentTime = storageData_getInt("recorderUrgentTime", RECORDER_1);
    set_normal_recorder_time((int)g_sys_Data.dvr_dev_set.recorderTime);
    set_urgent_recorder_time((int)g_sys_Data.dvr_dev_set.recorderUrgentTime);

    g_sys_Data.dvr_dev_set.rearCameraImage = storageData_getBool("rearCameraImage", true);
    g_sys_Data.dvr_dev_set.powerOnRecorder = storageData_getBool("powerOnRecorder", true);
    g_sys_Data.dvr_dev_set.SoundRecorder = storageData_getBool("SoundRecorder", true);
    g_sys_Data.dvr_dev_set.TimeMark = storageData_getBool("TimeMark", true);
    set_mic_switch((int)g_sys_Data.dvr_dev_set.SoundRecorder);
    set_time_mark_switch((int)g_sys_Data.dvr_dev_set.TimeMark);

    g_sys_Data.dvr_dev_set.SpeedMark = storageData_getBool("SpeedMark", true);
    g_sys_Data.dvr_dev_set.SpeedUnit = storageData_getBool("SpeedUnit", true);
    set_speed_unit((int)g_sys_Data.dvr_dev_set.SpeedUnit);

    /* 速度水印（App 协议项 speed_osd：视频水印是否显示速度数据）：默认关闭，持久化读回。
     * 2026-10-22：同时写入 UI 状态，DVR 设置页的开关按它初始化（与时间水印一致）。 */
    g_sys_Data.dvr_dev_set.SpeedOsd = storageData_getBool("SpeedOsd", false);
    set_speed_osd_switch((int)g_sys_Data.dvr_dev_set.SpeedOsd);

    g_sys_Data.agingMode.screenSaveTime = storageData_getInt("screenSaveTime", T_10S);
    g_sys_Data.sys_volume = storageData_getInt("sys_volume", 10);

    g_sys_Data.agingMode.scrennShotSW = storageData_getBool("scrennShotSW", false);
    g_sys_Data.agingMode.screenSaveSw = storageData_getBool("screenSaveSw", false);
    g_sys_Data.agingMode.screenSaveTime = storageData_getInt("screenSaveTime", T_10S);

    /* 2026-11-20：时区改为分钟精度（半小时制）。
     * 新键 "timeZoneMin" 不存在时，按老键 "timeZone"（整小时）迁移一次，保证升级后用户原设置不丢。 */
    {
        int tz_min = storageData_getInt("timeZoneMin", -32768);
        if (tz_min == -32768) {
            tz_min = storageData_getInt("timeZone", 0) * 60;
            storageData_setInt("timeZoneMin", tz_min);
        }
        if (tz_min < TIME_ZONE_MIN_OFFSET) tz_min = TIME_ZONE_MIN_OFFSET;
        if (tz_min > TIME_ZONE_MAX_OFFSET) tz_min = TIME_ZONE_MAX_OFFSET;
        g_sys_Data.timeZoneMin = tz_min;
    }

    g_sys_Data.bsd_set.BSD_switch = storageData_getBool("BSD_switch", false);
    g_sys_Data.bsd_set.BSD_draw_switch = storageData_getBool("BSD_draw_switch", false);
    g_sys_Data.bsd_set.BSD_alarm_switch = storageData_getBool("BSD_alarm_switch", false);
    g_sys_Data.bsd_set.BSD_rear_view_switch = storageData_getBool("BSD_rear_view_switch", false);
    set_bsd_sw_status(g_sys_Data.bsd_set.BSD_switch);
    set_bsd_rect_sw_status(g_sys_Data.bsd_set.BSD_draw_switch);
    set_bsd_alarm_sw_status(g_sys_Data.bsd_set.BSD_alarm_switch);

    int f_kpa = storageData_getInt("f_kpa", 0);
    int f_c = storageData_getInt("f_c", 0);
    int b_kpa = storageData_getInt("b_kpa", 0);
    int b_c = storageData_getInt("b_c", 0);
    bool f_enable = storageData_getBool("f_enable", false);
    bool r_enable = storageData_getBool("r_enable", false);
    front_rear_temp_pressure_init(f_kpa, f_c, b_kpa, b_c, f_enable, r_enable);

    if(g_sys_Data.current_language == LANG_CHINESE){
        g_sys_Data.pressureUnit = false;
        g_sys_Data.tempUnit = false;
    }else{
        g_sys_Data.pressureUnit = true;
        g_sys_Data.tempUnit = true;
    }

    printf("storage data: \
    backlight:%d,\n \
    splitScreenDisp:%d,\n,\
    language:%d,\n\
    recorderTime:%d\n,\
    recorderUrgentTime:%d\n,\
    carTripSwitch:%d\n,\
    sys_volume:%d\n, \
    timeZoneMin:%d\n"
    ,
    g_sys_Data.backlight,
    g_sys_Data.dvr_dev_set.splitScreenDisp,
    g_sys_Data.current_language,
    g_sys_Data.dvr_dev_set.recorderTime, 
    g_sys_Data.dvr_dev_set.recorderUrgentTime, 
    g_sys_Data.carTripSwitch,
    g_sys_Data.sys_volume, 
    g_sys_Data.timeZoneMin);
    
    SetBackLight(g_sys_Data.backlight);
    createGpsThread();
    createGpadcKeyEventThread();

    /* plat_log 体系日志级别（部分 mpp 预编译库用 aloge/alogw，受本变量过滤）：
     *   0=OPTION_LOG_LEVEL_CLOSE 全关；1=仅 ERROR；2=WARN；3=DEBUG。
     * 注意：isp/cedarc 等库走 Google glog，不受本变量控制——其日志开关
     * 已改在 runcarplay main.cpp（setenv GLOG_minloglevel=3 + InitGoogleLogging）。 */
    extern int MPP_GLOBAL_LOG_LEVEL;
    MPP_GLOBAL_LOG_LEVEL = 0; /* OPTION_LOG_LEVEL_CLOSE */

    /* 2026-12-09：MPI_init 内部已阻塞等待 /dev/ion 并重试 SYS_Init。
     * 仍失败说明 ion/驱动不可用，继续调 MPP 接口会空指针崩溃 → 降级跳过。 */
    int mpi_ok = (MPI_init() == 0);
    MPP_GLOBAL_LOG_LEVEL = 0; /* MPI_init 可能重置，再设一次 */

    if (mpi_ok)
        AW_MPI_VDEC_SetVEFreq(MM_INVALID_CHN, 0);
    else
        printf("[MPI] init failed, skip VDEC/camera/mpp work thread (degraded)\n");


#ifdef MPP_DEBUG
	CreateMsgQueueThread_new();
    InitMppCameraData_new(&vipp0_config);
    InitMppCameraData_new(&vipp8_config);
    setCameraConfigPara_new(&vipp0_config, 0, 0, 60);
    setCameraConfigPara_new(&vipp8_config, 8, 1, 60);
    createViDev_new(&vipp0_config);
    createViDev_new(&vipp8_config);
    // createViChnRgn_Orl(&vipp8_config);
    // createGetCsiFrameThread(&vipp0_config);
    // createGetCsiFrameThread(&vipp8_config);
    startPreview_new(&vipp0_config, 720, 720, 0, 720);
    startPreview_new(&vipp8_config, 720, 720, 0, 0);
	startRecording_new(&vipp0_config, "/mnt/extsd/recorder/frontCamera");
	startRecording_new(&vipp8_config, "/mnt/extsd/recorder/rearCamera");
#endif

#if 1
    if (mpi_ok) {
        initConfig_StartCarema();
        createMppWorkThread();
    }
    /* 2026-10-20 录风者改为按需启停：RTSP 推流不再开机常驻，
     * 由 screen_link 的“录风者”按钮点击时 initMppRtspService() 启动，
     * 切到 CarPlay/AndroidAuto/HiCar 时 destoryMppRtspService() 销毁。 */
#endif


//------------------------------------------------------------
#if 1
	int err = pthread_create(&threadID, NULL, LvglMain, NULL);
	if(err != 0)
	{
	    printf("LvglService error!\n");
	    return 0;
	}
#endif
	return 0;
}

