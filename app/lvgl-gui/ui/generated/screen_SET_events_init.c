#include "events_init.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "pthread.h"
#if LV_USE_GUIDER_SIMULATOR && LV_USE_FREEMASTER
#include "freemaster_client.h"
#endif
#include "hwdisplay.h"
#include "lv_obj_draw.h"
#include "Rtc2C.h"
#include "media_main_interface.h"
#include "ota_main_interface.h"
#include "storageDataApi.h"
#include "myTimer.h"
#include <sys/reboot.h>
#include "bootlogoUp.h"
#include "bsd.h"
#include "WIFIConnect.h"

/* 2026-11-26：当前实际生效的主题，定义在 setup_scr_screen_SET.c。
 * 语言列表的勾选图标按它取图，避免与 AUTO 光感判定的两套阈值不一致。 */
extern THEME_MODE g_appliedThemeMode;

typedef enum {
	CONT_TONGYONG = 0x0,
	CONT_LANYA,
	CONT_SYS,
	CONT_LANGUAGE,
	CONT_SETTIME,
	CONT_ABOUT,
	CONT_BOOTLOGO,
	CONT_REBOOT,
	CONT_RESETFACTORY,
	CONT_AGINGMODE,
	CONT_BSD,
	CONT_MAX,
} SYS_PAGE_MANAGE;

typedef struct
{
	SYS_PAGE_MANAGE page;
	lv_obj_t **obj;
}SYS_PAGE_OBJ;

static SYS_PAGE_OBJ page_obj_t[CONT_MAX] = {
	{CONT_TONGYONG, &guider_ui.screen_SET_cont_tongyong},
	{CONT_LANYA, &guider_ui.screen_SET_cont_lanya},
	{CONT_SYS, &guider_ui.screen_SET_cont_sys},
	{CONT_LANGUAGE, &guider_ui.screen_SET_cont_setlanguage},
	{CONT_SETTIME, &guider_ui.screen_SET_cont_settime},
	{CONT_ABOUT, &guider_ui.screen_SET_cont_guanyu},
	{CONT_BOOTLOGO, &guider_ui.screen_SET_cont_bootlogo},
	{CONT_REBOOT, &guider_ui.screen_SET_cont_reboot},
	{CONT_RESETFACTORY, &guider_ui.screen_SET_cont_resetFactory},
	{CONT_AGINGMODE, &guider_ui.screen_SET_cont_agingMode},
	{CONT_BSD, &guider_ui.screen_SET_cont_bsd}
}; 

static SYS_PAGE_MANAGE sysPageManage = CONT_TONGYONG; 


void create_refactory_anima(){
	lv_obj_t *screen1 = lv_layer_top();
	lv_obj_set_size(screen1, 1440, 720);

	//Write style for screen_SET, Part: LV_PART_MAIN, State: LV_STATE_DEFAULT.
	lv_obj_set_style_bg_opa(screen1, 255, LV_PART_MAIN|LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(screen1, lv_color_hex(0x000000), LV_PART_MAIN|LV_STATE_DEFAULT);

	lv_obj_t * spinner = lv_spinner_create(screen1, 1000, 60);
	lv_obj_set_size(spinner, 100, 100);
	lv_obj_center(spinner);

	// 自定义样式
	lv_obj_set_style_arc_width(spinner, 8, 0);
	lv_obj_set_style_arc_width(spinner, 8, LV_PART_INDICATOR);
	lv_obj_set_style_arc_color(spinner, lv_color_hex(0xE0E0E0), 0);
	lv_obj_set_style_arc_color(spinner, lv_palette_main(LV_PALETTE_BLUE), LV_PART_INDICATOR);

	lv_obj_t *label = lv_label_create(screen1);
	lv_label_set_text(label, get_string_for_language(g_sys_Data.current_language,"sys_txt_reFactory_clear"));
	lv_obj_set_style_text_font(label, &lv_font_harmonyOS_42, 0);
	lv_obj_set_style_text_color(label, lv_color_hex(0xffffff), 0);
	lv_obj_align(label, LV_ALIGN_CENTER, 0, 200);
	lv_obj_update_layout(label);
}

static void sysPageManageFun(SYS_PAGE_MANAGE hide_page, SYS_PAGE_MANAGE show_page) {
	/* 2026-11-09：恢复出厂设置/重启是覆盖在“系统”页上的弹窗，打开时不会隐藏系统页。
	 * 从弹窗直接跳到其它页面时，hide_page 只是弹窗本身，只隐藏它会让底层的系统页
	 * 残留（现象：关于页显示、系统页还在下面）。这里在离开弹窗时把被覆盖的
	 * CONT_SYS 一并隐藏。
	 * 另外，从弹窗直接打开另一个弹窗时（恢复出厂设置 → 重启系统），原实现因
	 * show_page 是弹窗而跳过整个隐藏分支，导致两个弹窗叠在一起；现在切换弹窗
	 * 时会先把另一个弹窗收起。 */
	SYS_PAGE_MANAGE popup_base = CONT_MAX;
	if (hide_page == CONT_RESETFACTORY || hide_page == CONT_REBOOT)
		popup_base = CONT_SYS;

	int show_is_popup = (show_page == CONT_REBOOT || show_page == CONT_RESETFACTORY);

	for(int i = 0; i < CONT_MAX; i++){
		SYS_PAGE_MANAGE page = page_obj_t[i].page;

		if(show_is_popup){
			/* 打开弹窗：系统页保留作背景，但要收起另一个弹窗 */
			if((page == CONT_REBOOT || page == CONT_RESETFACTORY) && page != show_page)
				lv_obj_add_flag(*page_obj_t[i].obj, LV_OBJ_FLAG_HIDDEN);
		}else{
			/* 切到普通页：隐藏来源页；来源是弹窗时，连它覆盖的系统页一起隐藏 */
			if(hide_page == page) lv_obj_add_flag(*page_obj_t[i].obj, LV_OBJ_FLAG_HIDDEN);
			if(popup_base == page) lv_obj_add_flag(*page_obj_t[i].obj, LV_OBJ_FLAG_HIDDEN);
		}
	
		if(show_page == page) lv_obj_clear_flag(*page_obj_t[i].obj, LV_OBJ_FLAG_HIDDEN);
	}
	sysPageManage = show_page;

	switch (sysPageManage)
	{
	case CONT_TONGYONG:
	case CONT_SETTIME:
	case CONT_BSD:
	case CONT_LANGUAGE:
		lv_obj_add_state(guider_ui.screen_SET_list_set_item0,LV_STATE_PRESSED);
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item1,LV_STATE_PRESSED);
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item2,LV_STATE_PRESSED);
		break;
	case CONT_LANYA:
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item0,LV_STATE_PRESSED);
		lv_obj_add_state(guider_ui.screen_SET_list_set_item1,LV_STATE_PRESSED);
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item2,LV_STATE_PRESSED);
		break;
	case CONT_SYS:
	case CONT_ABOUT:
	case CONT_AGINGMODE:
	case CONT_RESETFACTORY:
	case CONT_REBOOT:
	case CONT_BOOTLOGO:
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item0,LV_STATE_PRESSED);
		lv_obj_clear_state(guider_ui.screen_SET_list_set_item1,LV_STATE_PRESSED);
		lv_obj_add_state(guider_ui.screen_SET_list_set_item2,LV_STATE_PRESSED);
		break;
	default:
		break;
	}
}

static void screen_SET_btn_return_event_handler (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
	case LV_EVENT_CLICKED:
	{
		stop_label_timer(guider_ui.screen_label_Popup);
		
		switch (sysPageManage)
		{
		case CONT_TONGYONG:
		case CONT_LANYA:
		case CONT_SYS:
			ui_load_scr_animation(&guider_ui, &guider_ui.screen, guider_ui.screen_del, &guider_ui.screen_SET_del, setup_scr_screen, LV_SCR_LOAD_ANIM_NONE, 0, 0, true, true);
			sysPageManage = CONT_TONGYONG;
			/* code */
			break;	
		case CONT_LANGUAGE:
		case CONT_SETTIME:
		case CONT_BSD:
			sysPageManageFun(sysPageManage, CONT_TONGYONG);
		break;
		case CONT_ABOUT:
		case CONT_BOOTLOGO:
		case CONT_REBOOT:
		case CONT_RESETFACTORY:
			sysPageManageFun(sysPageManage, CONT_SYS);
		break;	
		case CONT_AGINGMODE:
			sysPageManageFun(sysPageManage, CONT_ABOUT);	
		break;
		default:	
			break;
		}

		updataDayTime();
		break;

	}
    default:
        break;
    }
}

static void screen_SET_list_set_item0_event_handler (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
	case LV_EVENT_CLICKED:
	{
		//by jy:genaral click event
		
		sysPageManageFun(sysPageManage, CONT_TONGYONG);

		break;
	}
    default:
        break;
    }
}

static void screen_SET_list_set_item1_event_handler (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
	case LV_EVENT_CLICKED:
	{
		//by jy:bt click enevnt
		sysPageManageFun(sysPageManage, CONT_LANYA);
		sysPageManage = CONT_LANYA;

		break;
	}
    default:
        break;
    }
}

static void screen_SET_list_set_item2_event_handler (lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    switch (code) {
	case LV_EVENT_CLICKED:
	{
		//by jy:sys click event
		sysPageManageFun(sysPageManage, CONT_SYS);

		break;
	}
    default:
        break;
    }
}
static const char* themeMode[] = {"sys_txt_day", "sys_txt_night", "sys_txt_auto"};
lv_timer_t *autoModeTimer = NULL;
static THEME_MODE theme_Mode = THEME_NONO;
void creatAutoModeTimerCbk(lv_timer_t *timer){
	lv_obj_t* cur_screen = lv_scr_act();
	THEME_MODE mode = THEME_NONO;
	int vol = getGpadcVol();
	if(!timer) printf("[acc] AUTO restore mv=%d previous_pct=%d\n", vol, g_sys_Data.backlight);
	if(vol < 0) return;
	if(vol > 1600){
		mode = THEME_DARK;

	}else if(vol < 1300){
		mode = THEME_DAY;
	}

	/* 2026-11-12：1300~1600 为回差死区。
	 * 原逻辑死区内 mode 保持 THEME_NONO，而 theme_Mode 初值也是 THEME_NONO，
	 * 首次选中 AUTO 时两者相等 → 主题和背光一次都不应用，
	 * 必须遮挡光感跨过阈值才会变化。
	 * 现在：从未应用过（theme_Mode 仍为 NONO）时死区按日间兜底并立即生效；
	 * 已经应用过则死区保持当前主题，保留回差防抖。 */
	if(mode == THEME_NONO){
		if(theme_Mode == THEME_NONO){
			mode = THEME_DAY;
		}else{
			return;
		}
	}
	if(theme_Mode != mode){
		theme_Mode = mode;
		if(theme_Mode == THEME_DAY){
			g_sys_Data.backlight = 100;
		}else if(theme_Mode == THEME_DARK){
			g_sys_Data.backlight = 20;
		}
		printf("[auto] mv=%d mode=%d pct=%d\n", vol, mode, g_sys_Data.backlight);
		SetBackLight(g_sys_Data.backlight);
		if(cur_screen == guider_ui.screen_SET && lv_obj_is_valid(guider_ui.screen_SET_slider_backlight)){
			char str[5] = {0};
			sprintf(str,"%d",g_sys_Data.backlight);
			lv_label_set_text(guider_ui.screen_SET_label_beiguang1, str);
			lv_slider_set_value(guider_ui.screen_SET_slider_backlight, g_sys_Data.backlight, 1);
		}
		
		if(!storageData_setInt("backlight", g_sys_Data.backlight)){
			printf("storage data backlight[%d] fail!\n", g_sys_Data.backlight);
		}
		if(cur_screen == guider_ui.screen_SET && lv_obj_is_valid(guider_ui.screen_SET_btn_about)){
			g_appliedThemeMode = theme_Mode;
			ScreenSetBlackNightMode(&guider_ui, theme_Mode);
			languageItemStatu(g_sys_Data.current_language);
		}else if(cur_screen == guider_ui.screen_Tire && lv_obj_is_valid(guider_ui.screen_Tire_btn_bPair)){
			ScreenTireBlackNightMode(&guider_ui, theme_Mode);
		}else if(cur_screen == guider_ui.screen_DVR_SET && lv_obj_is_valid(guider_ui.screen_DVR_SET_btn_carSpeedMark)){
			screenDvrSetBlackNightMode(&guider_ui, theme_Mode);
		}		
	}
}

void screen_SET_btn_zhuti_left_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.themeMode = g_sys_Data.themeMode==1?THEME_DAY:(g_sys_Data.themeMode > 1 ? THEME_DARK : THEME_AUTO);
		if(!storageData_setInt("themeMode", g_sys_Data.themeMode)){
			printf("storage data themeMode[%d] fail!\n", g_sys_Data.themeMode);
		}
		if(g_sys_Data.themeMode == THEME_DAY){
			g_sys_Data.backlight = 100;
		}else if(g_sys_Data.themeMode == THEME_DARK){
			g_sys_Data.backlight = 40;
		}
		SetBackLight(g_sys_Data.backlight);
		char str[5] = {0};
		sprintf(str,"%d",g_sys_Data.backlight);
		lv_label_set_text(guider_ui.screen_SET_label_beiguang1, str);
		lv_slider_set_value(guider_ui.screen_SET_slider_backlight, g_sys_Data.backlight, 1);
		if(!storageData_setInt("backlight", g_sys_Data.backlight)){
			printf("storage data backlight[%d] fail!\n", g_sys_Data.backlight);
		}

		lv_label_set_text(guider_ui.screen_SET_label_zhuti1,get_string_for_language(g_sys_Data.current_language,themeMode[g_sys_Data.themeMode]));
		if(g_sys_Data.themeMode == THEME_DAY || g_sys_Data.themeMode == THEME_DARK){
			g_appliedThemeMode = g_sys_Data.themeMode;
		}
		ScreenSetBlackNightMode(&guider_ui, g_sys_Data.themeMode);
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.themeMode == THEME_AUTO){
			/* 2026-11-12：每次进入 AUTO 都复位状态，确保下一次回调强制应用一次主题/亮度 */
			theme_Mode = THEME_NONO;
			createLightPerceptionThread();
			autoModeTimer = lv_timer_create(creatAutoModeTimerCbk, 1000, NULL);
		}else{
			destoryLightPerceptionThread();
			if(autoModeTimer){
				lv_timer_del(autoModeTimer);
				autoModeTimer = NULL;
			}
			
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_zhuti_right_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.themeMode = g_sys_Data.themeMode==1?THEME_AUTO:(g_sys_Data.themeMode > 1 ? THEME_DAY : THEME_DARK);
		if(!storageData_setInt("themeMode", g_sys_Data.themeMode)){
			printf("storage data themeMode[%d] fail!\n", g_sys_Data.themeMode);
		}
		if(g_sys_Data.themeMode == THEME_DAY){
			g_sys_Data.backlight = 100;
		}else if(g_sys_Data.themeMode == THEME_DARK){
			g_sys_Data.backlight = 40;
		}
		SetBackLight(g_sys_Data.backlight);
		char str[5] = {0};
		sprintf(str,"%d",g_sys_Data.backlight);
		lv_label_set_text(guider_ui.screen_SET_label_beiguang1, str);
		lv_slider_set_value(guider_ui.screen_SET_slider_backlight, g_sys_Data.backlight, 1);
		if(!storageData_setInt("backlight", g_sys_Data.backlight)){
			printf("storage data backlight[%d] fail!\n", g_sys_Data.backlight);
		}

		lv_label_set_text(guider_ui.screen_SET_label_zhuti1,get_string_for_language(g_sys_Data.current_language,themeMode[g_sys_Data.themeMode]));

		if(g_sys_Data.themeMode == THEME_DAY || g_sys_Data.themeMode == THEME_DARK){
			g_appliedThemeMode = g_sys_Data.themeMode;
		}
		ScreenSetBlackNightMode(&guider_ui, g_sys_Data.themeMode);
		languageItemStatu(g_sys_Data.current_language);

		if(g_sys_Data.themeMode == THEME_AUTO){
			/* 2026-11-12：每次进入 AUTO 都复位状态，确保下一次回调强制应用一次主题/亮度 */
			theme_Mode = THEME_NONO;
			createLightPerceptionThread();
			autoModeTimer = lv_timer_create(creatAutoModeTimerCbk, 1000, NULL);
		}else{
			destoryLightPerceptionThread();
			if(autoModeTimer){
				lv_timer_del(autoModeTimer);
				autoModeTimer = NULL;
			}
		}
		break;
	default:
		break;
	}
}

void screen_SET_btn_yuyan1_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		/* code */
		sysPageManageFun(sysPageManage, CONT_LANGUAGE);

		break;
	
	default:
		break;
	}
}

void screen_SET_btn_shijian_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		stop_label_timer(guider_ui.screen_SET_label_popup);
		if(g_sys_Data.linktype == LINK_TYPE_ANDROIDAUTO || g_sys_Data.linktype == LINK_TYPE_CARPLAY){
			show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_invalid", 1000);
			return;
		}
		sysPageManageFun(sysPageManage, CONT_SETTIME);

		break;
	
	default:
		break;
	}
}


void screen_SET_btn_bsd_item_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		sysPageManageFun(sysPageManage, CONT_BSD);
		break;
	
	default:
		break;
	}
}

void screen_SET_btn_about_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		/* code */
		sysPageManageFun(sysPageManage, CONT_ABOUT);

		break;
	
	default:
		break;
	}
}

void screen_SET_btn_ZH_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_CHINESE;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_EN_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_ENGLISH;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_ZH_FT_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_CHINESE_FT;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_FR_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_FRANCE;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_GE_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_GERMANY;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_IT_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_ITALY;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_JP_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_JAPAN;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_POR_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_PORTUGUESE;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_RU_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_RUSSIAN;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_SP_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_SPANISH;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_POL_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_POLAND;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_TU_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_TURKISH;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_KO_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_KOREAN;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_DU_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_DUTCH;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}


void screen_SET_btn_VI_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_VIETNAMESE;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_ID_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_INDONESIAN;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_HI_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_HINDI;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_TH_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_THAI;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_FIL_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_FILIPINO;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_MS_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_MALAY;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_AR_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_ARABIC;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}
void screen_SET_btn_PTBR_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.current_language = LANG_PORTUGUESE_BR;
		languageItemStatu(g_sys_Data.current_language);
		if(g_sys_Data.current_language == LANG_CHINESE){
			g_sys_Data.pressureUnit = false;
			g_sys_Data.tempUnit = false;
		}else{
			g_sys_Data.pressureUnit = true;
			g_sys_Data.tempUnit = true;
		}
		if(!storageData_setInt("current_language", g_sys_Data.current_language)){
			printf("storage data language[%d] fail!\n", g_sys_Data.current_language);
		}
		break;
	default:
		break;
	}
}

void screen_SET_slider_backlight_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
	
     if(code == LV_EVENT_REFR_EXT_DRAW_SIZE) {
         lv_coord_t * s = lv_event_get_param(e);
         *s = LV_MAX(*s, 60);
     }
    else if(code == LV_EVENT_VALUE_CHANGED)
    {	
		g_sys_Data.backlight = lv_slider_get_value(obj);
		SetBackLight(g_sys_Data.backlight);
		char str[5] = {0};
		sprintf(str,"%d",g_sys_Data.backlight);
		lv_label_set_text(guider_ui.screen_SET_label_beiguang1, str);

    }
     else if(code == LV_EVENT_DRAW_PART_END) {
         lv_obj_draw_part_dsc_t * dsc = lv_event_get_param(e);
         if(dsc->part == LV_PART_KNOB && lv_obj_has_state(obj, LV_STATE_PRESSED)) {
             char buf[8];
		}
	} else if(code == LV_EVENT_RELEASED) {
         if(!storageData_setInt("backlight", g_sys_Data.backlight)){
			printf("storage data backlight[%d] fail!\n", g_sys_Data.backlight);
		}
	}
}

//--------------------data set ----------------------
static void screen_SET_roller_year_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
        char buf[32];
        lv_roller_get_selected_str(obj, buf, sizeof(buf));
        printf("Selected years: %s\n", buf);
		TTime time;
		memset(&time, 0 ,sizeof(TTime));
		RtcGetTime2C(&time);
		time.nYear = atoi(buf);
		RtcSetTime2C(&time);
		printf("Selected years: %d\n", time.nYear);
    }
}
extern char* CreateDayOptions(void);
static void screen_SET_roller_month_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
        char buf[32];
        lv_roller_get_selected_str(obj, buf, sizeof(buf));
        printf("Selected month: %s\n", buf);
		TTime time;
		memset(&time, 0 ,sizeof(TTime));
		RtcGetTime2C(&time);
		time.nMonth = atoi(buf);
		time.nDay = 1;
		RtcSetTime2C(&time);
		lv_roller_set_options(guider_ui.screen_SET_roller_day, CreateDayOptions(), LV_ROLLER_MODE_INFINITE);
		lv_roller_set_selected(guider_ui.screen_SET_roller_day,0,LV_ANIM_OFF);

		printf("Selected nMonth: %d\n", time.nMonth);
    }
}

static void screen_SET_roller_day_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
        char buf[32];
        lv_roller_get_selected_str(obj, buf, sizeof(buf));
        printf("Selected day: %s\n", buf);
		TTime time;
		memset(&time, 0 ,sizeof(TTime));
		RtcGetTime2C(&time);
		time.nDay = atoi(buf);
		RtcSetTime2C(&time);
		printf("Selected day: %d\n", time.nDay);
    }
}

static void screen_SET_roller_hour_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
        char buf[32];
        lv_roller_get_selected_str(obj, buf, sizeof(buf));
        printf("Selected hour: %s\n", buf);
		TTime time;
		memset(&time, 0 ,sizeof(TTime));
		RtcGetTime2C(&time);
		time.nHour = atoi(buf);
		RtcSetTime2C(&time);
		printf("Selected hour: %d\n", time.nHour);
    }
}

static void screen_SET_roller_minute_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
        char buf[32];
        lv_roller_get_selected_str(obj, buf, sizeof(buf));
        printf("Selected minute: %s\n", buf);
		TTime time;
		memset(&time, 0 ,sizeof(TTime));
		RtcGetTime2C(&time);
		time.nMinute = atoi(buf);
		RtcSetTime2C(&time);
		printf("Selected minute: %d\n", time.nMinute);
    }
}



static void screen_SET_roller_timeZone_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * obj = lv_event_get_target(e);
    if(code == LV_EVENT_VALUE_CHANGED) {
		int sel = lv_roller_get_selected(obj);
		/* 2026-11-20：时区改为半小时制，选项索引换算成分钟偏移（-720 ~ +720） */
		int offset_min = TIME_ZONE_MIN_OFFSET + sel * TIME_ZONE_STEP_MIN;
		g_sys_Data.timeZoneMin = offset_min;
		if(!storageData_setInt("timeZoneMin", g_sys_Data.timeZoneMin)){
			printf("storage data g_sys_Data.timeZoneMin[%d] fail!\n", g_sys_Data.timeZoneMin);
		}
    }
}

//----
static void screen_SET_screen_SET_btn_taiya_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_PRESSED:
		lv_img_set_src(guider_ui.screen_SET_btn_taiya_img, "S:/opt/work/app/carplay/image_resources/set/right_but_down.png");
		break;
	case LV_EVENT_RELEASED:
		lv_img_set_src(guider_ui.screen_SET_btn_taiya_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
		if(g_sys_Data.carTripSwitch){
			g_sys_Data.carTripSwitch = false;
			lv_label_set_text(guider_ui.screen_SET_btn_taiya_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}else{
			g_sys_Data.carTripSwitch = true;
			lv_label_set_text(guider_ui.screen_SET_btn_taiya_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}
		if(!storageData_setBool("carTripSwitch", g_sys_Data.carTripSwitch)){
			printf("storage data carTripSwitch[%d] fail!\n", g_sys_Data.carTripSwitch);
		}
		break;
	default:
		break;
	}
}

static void screen_SET_screen_SET_btn_BSD_sw_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_PRESSED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_img, "S:/opt/work/app/carplay/image_resources/set/right_but_down.png");
		break;
	case LV_EVENT_RELEASED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
		if(g_sys_Data.bsd_set.BSD_switch){
			g_sys_Data.bsd_set.BSD_switch = false;
			set_bsd_sw_status(false);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}else{
			/* BSD 未激活（无 /opt/private/bsd.bin 授权文件）时不允许开启，弹提示 */
			if(!bsd_is_activated()){
				show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_bsd_not_active", 1500);
				break;
			}
			g_sys_Data.bsd_set.BSD_switch = true;
			set_bsd_sw_status(true);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}
		if(!storageData_setBool("BSD_switch", g_sys_Data.bsd_set.BSD_switch)){
			printf("storage data BSD_switch[%d] fail!\n", g_sys_Data.bsd_set.BSD_switch);
		}
		break;
	default:
		break;
	}
}

static void screen_SET_screen_SET_btn_BSD_draw_sw_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_PRESSED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_draw_img, "S:/opt/work/app/carplay/image_resources/set/right_but_down.png");
		break;
	case LV_EVENT_RELEASED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_draw_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
		if(g_sys_Data.bsd_set.BSD_draw_switch){
			g_sys_Data.bsd_set.BSD_draw_switch = false;
			set_bsd_rect_sw_status(false);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_draw_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}else{
			/* BSD 未激活时不允许开启，弹提示 */
			if(!bsd_is_activated()){
				show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_bsd_not_active", 1500);
				break;
			}
			g_sys_Data.bsd_set.BSD_draw_switch = true;
			set_bsd_rect_sw_status(true);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_draw_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}
		if(!storageData_setBool("BSD_draw_switch", g_sys_Data.bsd_set.BSD_draw_switch)){
			printf("storage data BSD_draw_switch[%d] fail!\n", g_sys_Data.bsd_set.BSD_draw_switch);
		}
		break;
	default:
		break;
	}
}

static void screen_SET_screen_SET_btn_BSD_alarm_sw_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_PRESSED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_alarm_img, "S:/opt/work/app/carplay/image_resources/set/right_but_down.png");
		break;
	case LV_EVENT_RELEASED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_alarm_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
		if(g_sys_Data.bsd_set.BSD_alarm_switch){
			g_sys_Data.bsd_set.BSD_alarm_switch = false;
			set_bsd_alarm_sw_status(false);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_alarm_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}else{
			/* BSD 未激活时不允许开启，弹提示 */
			if(!bsd_is_activated()){
				show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_bsd_not_active", 1500);
				break;
			}
			g_sys_Data.bsd_set.BSD_alarm_switch = true;
			set_bsd_alarm_sw_status(true);
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_alarm_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}
		if(!storageData_setBool("BSD_alarm_switch", g_sys_Data.bsd_set.BSD_alarm_switch)){
			printf("storage data BSD_alarm_switch[%d] fail!\n", g_sys_Data.bsd_set.BSD_alarm_switch);
		}
		break;
	default:
		break;
	}
}

static void screen_SET_screen_SET_btn_BSD_rear_sw_event_handler(lv_event_t * e)
{
    lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_PRESSED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_rear_img, "S:/opt/work/app/carplay/image_resources/set/right_but_down.png");
		break;
	case LV_EVENT_RELEASED:
		lv_img_set_src(guider_ui.screen_SET_btn_bsd_rear_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
		if(g_sys_Data.bsd_set.BSD_rear_view_switch){
			g_sys_Data.bsd_set.BSD_rear_view_switch = false;
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_rear_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}else{
			/* BSD 未激活时不允许开启，弹提示 */
			if(!bsd_is_activated()){
				show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_bsd_not_active", 1500);
				break;
			}
			g_sys_Data.bsd_set.BSD_rear_view_switch = true;
			lv_label_set_text(guider_ui.screen_SET_btn_bsd_rear_sw_label, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}
		if(!storageData_setBool("BSD_rear_view_switch", g_sys_Data.bsd_set.BSD_rear_view_switch)){
			printf("storage data BSD_rear_view_switch[%d] fail!\n", g_sys_Data.bsd_set.BSD_rear_view_switch);
		}
		break;
	default:
		break;
	}
}

void screen_SET_btn_logo_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		sysPageManageFun(sysPageManage, CONT_BOOTLOGO);

		break;
	default:
		break;
	}
}

void screen_SET_btn_bootlogo_path_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		/* 2026-11-13 修复内外 Logo 按键逻辑：
		 * 实际对应关系是：
		 *   cont_externalBootlogo = 内置图 /opt/work/app/carplay/image_resources/bootlogo，
		 *                           对应“内部Logo”（建屏时的初始标签就是这个）；
		 *   cont_internalBootlogo = 存储卡目录 /mnt/extsd/logo，对应“外部Logo”。
		 * 原代码两个分支的标签写反了：切到存储卡后仍显示“内部Logo”，再切回内置图
		 * 反而显示“外部Logo”，标签与画面始终对不上。这里统一为“标签=当前显示来源”。
		 * 2026-11-18：标签改为由 screen_SET_update_bootlogo_source_label() 按实际
		 * 显示的容器推导，避免 languageItemStatu() 等全量刷新把它重置成内部Logo。 */
		if(lv_obj_has_flag(guider_ui.screen_SET_cont_externalBootlogo, LV_OBJ_FLAG_HIDDEN)){
			lv_obj_clear_flag(guider_ui.screen_SET_cont_externalBootlogo, LV_OBJ_FLAG_HIDDEN);
			lv_obj_add_flag(guider_ui.screen_SET_cont_internalBootlogo, LV_OBJ_FLAG_HIDDEN);
		}else{
			lv_obj_add_flag(guider_ui.screen_SET_cont_externalBootlogo, LV_OBJ_FLAG_HIDDEN);
			lv_obj_clear_flag(guider_ui.screen_SET_cont_internalBootlogo, LV_OBJ_FLAG_HIDDEN);
			/* 存储卡里的图片可能在开机后才插入/替换，切换时重扫一次 */
			screen_SET_refresh_internal_logo();
		}
		screen_SET_update_bootlogo_source_label();
		break;
	default:
		break;
	}
}

void screen_SET_btn_externalBootlogo_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		createBootUpThread(EXTERN_LOGO_PATH);
		break;
	default:
		break;
	}
}

void screen_SET_btn_reboot_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		sysPageManageFun(sysPageManage, CONT_REBOOT);

		break;
	default:
		break;
	}
}

void screen_SET_btn_refactory_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		sysPageManageFun(sysPageManage, CONT_RESETFACTORY);

		break;
	default:
		break;
	}
}

void screen_SET_btn_reboot_confirm_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		lv_obj_add_flag(guider_ui.screen_SET_cont_reboot, LV_OBJ_FLAG_HIDDEN);
		sysPageManage = CONT_SYS;
		sync();
		reboot(RB_AUTOBOOT);
		break;
	default:
		break;
	}
}

void screen_SET_btn_reboot_cancel_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		lv_obj_add_flag(guider_ui.screen_SET_cont_reboot, LV_OBJ_FLAG_HIDDEN);
		sysPageManage = CONT_SYS;
		break;
	default:
		break;
	}
}


static void resetFactory_cb(lv_timer_t *timer){
	int rb = reboot(RB_AUTOBOOT);
	if (rb != 0) {
		/* reboot 失败（无权限/参数错）：立刻恢复自动保存，否则本次运行剩余时间里
		 * 所有设置只改内存，下次重启全部丢失（RestorefactorySettings 里已关掉 auto_save）。 */
		printf("[factory] reboot failed(%d), restore storage auto_save\n", rb);
		fflush(stdout);
		var_storage_set_auto_save(storageData, true);
	}
}


void screen_SET_btn_resetFactory_confirm_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		lv_obj_add_flag(guider_ui.screen_SET_cont_resetFactory, LV_OBJ_FLAG_HIDDEN);
		sysPageManage = CONT_SYS;
		
		create_refactory_anima();
		RestorefactorySettings();
		lv_timer_create(resetFactory_cb, 3000, NULL);
		break;
	default:
		break;
	}
}

void screen_SET_btn_resetFactory_cancel_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		lv_obj_add_flag(guider_ui.screen_SET_cont_resetFactory, LV_OBJ_FLAG_HIDDEN);
		sysPageManage = CONT_SYS;
		break;
	default:
		break;
	}
}

void screen_SET_btn_otaUpdata_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		stop_label_timer(guider_ui.screen_SET_label_popup);
		if(g_sys_Data.linktype == LINK_TYPE_ANDROIDAUTO || g_sys_Data.linktype == LINK_TYPE_CARPLAY){
			show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_invalid", 1000);
			return;
		}

		ui_load_scr_animation(&guider_ui, &guider_ui.screen_OTA,
					guider_ui.screen_OTA_del, &guider_ui.screen_SET_del,
					setup_scr_ota, LV_SCR_LOAD_ANIM_NONE,
					0, 0, true, true);
		break;
	default:
		break;
	}
}

void screen_SET_btn_appVersion_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_LONG_PRESSED:
		sysPageManageFun(sysPageManage, CONT_AGINGMODE);
	
		break;
	default:
		break;
	}
}

void screen_SET_btn_agingMode_memInfo_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.agingMode.memInfoSW = (g_sys_Data.agingMode.memInfoSW ? false : true);
		break;
	default:
		break;
	}
}


/* ===================== 2026-12-08 WLAN 信道 / 国家码设置页 =====================
 * 入口：设置 → 通用 → 网络带宽（该项已改为 WLAN 信道）。
 * 2026-12-10 改为“先国家码、再信道”：
 *   1) 国家码用输入框 + 键盘，点“设置国家码”（或键盘确定）下发，
 *      白名单来自 /proc/net/rtl8733bs/country_chplan_map；
 *   2) 信道不可输入，点信道框旁的下拉按钮弹出信道列表，
 *      列表只显示 /proc/net/rtl8733bs/wlan0/chan_plan 中的非 DFS 信道；
 *   3) 国家码输入与已生效值不一致时，点信道只提示“确定设置国家码，再选择信道”。
 * 下发在后台线程执行（失败后端自动回滚），结果提示显示在本页覆盖层内部。 */
static lv_obj_t *wlan_page  = NULL;
static lv_obj_t *wlan_ta_cc = NULL;
static lv_obj_t *wlan_btn_ch = NULL;      /* 信道显示框（按钮，只读） */
static lv_obj_t *wlan_btn_ch_list = NULL; /* 信道下拉按钮 */
static lv_obj_t *wlan_ch_list = NULL;     /* 信道下拉列表覆盖层 */
static lv_obj_t *wlan_label_ch = NULL;    /* 信道显示文本 */
static lv_obj_t *wlan_kb    = NULL;
/* 校验提示必须放在覆盖层内部：screen_SET 上的 popup 会被本层整屏遮住，
 * 用户点了确认却什么都看不到（2026-12-09 现场：JP 80 无任何提示）。 */
static lv_obj_t *wlan_label_tip = NULL;
/* 应用信道期间的全屏遮罩：拦截触摸并显示等待动画，结果也显示在本页 */
static lv_obj_t *wlan_mask = NULL;
static lv_obj_t *wlan_spinner = NULL;

/* 已生效的国家码/信道（读 /etc/hostapd.conf，下发成功后刷新）。
 * 国家码输入框与它不一致时，信道暂不可选。 */
static char wlan_applied_cc[4] = "";
static int  wlan_applied_ch = 0;

#ifdef ENABLE_CARPLAY
extern int zlink_apply_wifi_country(const char *cc);
extern int zlink_apply_wifi_channel(int ch);
extern int zlink_wifi_get_channels(int *out, int max);
#endif

static const lv_font_t *wlan_ui_font(void)
{
	if (lv_obj_is_valid(guider_ui.screen_SET_label_zhuti))
		return lv_obj_get_style_text_font(guider_ui.screen_SET_label_zhuti, LV_PART_MAIN);
	return LV_FONT_DEFAULT;
}

static void wlan_read_conf(char *cc, size_t cc_len, int *ch)
{
	FILE *fp = fopen("/etc/hostapd.conf", "r");
	char line[256];
	char *p;

	snprintf(cc, cc_len, "CN");
	*ch = 0;
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, "country_code=", 13) == 0) {
			char *v = line + 13;
			size_t n = strlen(v);
			while (n > 0 && (v[n - 1] == '\n' || v[n - 1] == '\r'))
				v[--n] = '\0';
			snprintf(cc, cc_len, "%s", v);
		} else if (strncmp(line, "channel=", 8) == 0) {
			*ch = atoi(line + 8);
		}
	}
	fclose(fp);

	/* 统一大写，避免配置里是小写时与输入/驱动比较不相等 */
	for (p = cc; *p; p++) {
		if (*p >= 'a' && *p <= 'z')
			*p = (char)(*p - 32);
	}
}

/* 取输入框内容并归一化为大写两字母国家码；不合法返回 -1 */
static int wlan_input_cc(char *out, size_t out_len)
{
	const char *t;

	if (!wlan_ta_cc || !lv_obj_is_valid(wlan_ta_cc) || out_len < 3)
		return -1;
	t = lv_textarea_get_text(wlan_ta_cc);
	if (!t || strlen(t) != 2)
		return -1;
	if (!((t[0] >= 'A' && t[0] <= 'Z') || (t[0] >= 'a' && t[0] <= 'z')) ||
	    !((t[1] >= 'A' && t[1] <= 'Z') || (t[1] >= 'a' && t[1] <= 'z')))
		return -1;
	out[0] = (t[0] >= 'a' && t[0] <= 'z') ? (char)(t[0] - 32) : t[0];
	out[1] = (t[1] >= 'a' && t[1] <= 'z') ? (char)(t[1] - 32) : t[1];
	out[2] = '\0';
	return 0;
}

static void wlan_ch_set_text(int ch)
{
	char buf[8];

	if (!wlan_label_ch || !lv_obj_is_valid(wlan_label_ch))
		return;
	snprintf(buf, sizeof(buf), "%d", ch > 0 ? ch : 0);
	lv_label_set_text(wlan_label_ch, buf);
}

/* 信道是否可选：国家码输入必须与已生效值一致，否则置灰（点击给提示） */
static void wlan_ch_refresh(void)
{
	char cc[4];

	if (!wlan_label_ch || !lv_obj_is_valid(wlan_label_ch))
		return;
	if (wlan_input_cc(cc, sizeof(cc)) != 0 || strcmp(cc, wlan_applied_cc) != 0)
		lv_obj_set_style_text_color(wlan_label_ch, lv_color_hex(0x777777), LV_PART_MAIN);
	else
		lv_obj_set_style_text_color(wlan_label_ch, lv_color_hex(0xffffff), LV_PART_MAIN);
}

/* 读驱动当前生效的国家码（该 proc 输出裸两字母，如 "CN"；未指定时为 "00"）。
 * 返回 0 且 out 可能为空串（表示驱动还没有有效国家码）；-1 读不到。 */
static int wlan_read_driver_cc(char *out, size_t out_len)
{
	FILE *fp;
	char buf[32];
	char *p;

	if (!out || out_len < 3)
		return -1;
	out[0] = '\0';

	fp = fopen("/proc/net/rtl8733bs/wlan0/country_code", "r");
	if (!fp)
		return -1;
	if (!fgets(buf, sizeof(buf), fp)) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	buf[strcspn(buf, "\r\n")] = '\0';

	/* 兼容两种输出：裸码 "CN" 与整行 "\"CN\", 0x51" */
	p = strchr(buf, '"');
	if (p)
		p++;
	else
		p = buf;
	if (!((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) ||
	    !((p[1] >= 'A' && p[1] <= 'Z') || (p[1] >= 'a' && p[1] <= 'z')))
		return 0;   /* "00"/未指定：视为没有已生效国家 */

	out[0] = (p[0] >= 'a' && p[0] <= 'z') ? (char)(p[0] - 32) : p[0];
	out[1] = (p[1] >= 'a' && p[1] <= 'z') ? (char)(p[1] - 32) : p[1];
	out[2] = '\0';
	return 0;
}

/* 刷新“已生效国家码/信道”。
 * 国家码以驱动 proc 为准（hostapd.conf 可能滞后，例如开机写驱动失败）；
 * 驱动没有有效国家码时置空，此时信道不可选，必须先设置国家码。 */
static void wlan_applied_refresh(void)
{
	char conf_cc[8] = {0};
	char drv_cc[4] = {0};
	int ch = 0;

	wlan_read_conf(conf_cc, sizeof(conf_cc), &ch);
	wlan_applied_ch = ch;
	if (wlan_read_driver_cc(drv_cc, sizeof(drv_cc)) == 0)
		snprintf(wlan_applied_cc, sizeof(wlan_applied_cc), "%s", drv_cc);
	else
		snprintf(wlan_applied_cc, sizeof(wlan_applied_cc), "%s", conf_cc);
}

/* 输入框清空后显示的灰色提示：用“最近一次设置成功的国家码”，不再固定 CN。
 * fallback 用于驱动还没有有效国家码时（例如首次开机，用配置值）。 */
static void wlan_cc_placeholder_refresh(const char *fallback)
{
	const char *ph;

	if (wlan_applied_cc[0])
		ph = wlan_applied_cc;
	else if (fallback && fallback[0])
		ph = fallback;
	else
		ph = "CN";

	if (wlan_ta_cc && lv_obj_is_valid(wlan_ta_cc))
		lv_textarea_set_placeholder_text(wlan_ta_cc, ph);
}

static void wlan_ch_list_close(void)
{
	if (wlan_ch_list && lv_obj_is_valid(wlan_ch_list))
		lv_obj_del(wlan_ch_list);
	wlan_ch_list = NULL;
}

static void wlan_page_close(void)
{
	if (wlan_page) {
		lv_obj_del(wlan_page);
	}
	wlan_page = NULL;
	wlan_ta_cc = NULL;
	wlan_btn_ch = NULL;
	wlan_btn_ch_list = NULL;
	wlan_ch_list = NULL;
	wlan_label_ch = NULL;
	wlan_kb = NULL;
	wlan_label_tip = NULL;
	wlan_mask = NULL;
	wlan_spinner = NULL;
}

#ifdef ENABLE_CARPLAY
/* 应用信道会 stop/start hostapd，耗时约 6 秒，绝不能在 LVGL 线程里同步做
 * （否则整屏冻住、触摸无响应）。这里放后台线程执行，页面保持打开并显示遮罩，
 * 结果由后台线程写 g_wlan_apply_state，LVGL 定时器轮询后在当前页提示：
 * 成功/失败必须让用户看到——失败时配置已回滚，但用户需要知道没生效。 */
static volatile int g_wlan_apply_state = 0;   /* 0 空闲 1 进行中 2 成功 3 失败 */
static volatile int g_wlan_apply_ret = 0;     /* 后端返回值，用于区分失败原因 */
static volatile int g_wlan_apply_is_country = 0; /* 1：本次是设置国家码，0：设置信道 */
static lv_timer_t *g_wlan_apply_timer = NULL;

static void wlan_mask_hide(void)
{
	if (wlan_mask && lv_obj_is_valid(wlan_mask))
		lv_obj_del(wlan_mask);
	wlan_mask = NULL;
	wlan_spinner = NULL;
}

/* 全屏遮罩：应用期间挡住返回/输入框/键盘，并显示转圈 + “设置中...” */
static void wlan_mask_show(void)
{
	lv_obj_t *txt;

	if (!wlan_page || !lv_obj_is_valid(wlan_page))
		return;
	if (wlan_mask && lv_obj_is_valid(wlan_mask)) {
		lv_obj_move_foreground(wlan_mask);
		return;
	}

	wlan_mask = lv_obj_create(wlan_page);
	lv_obj_remove_style_all(wlan_mask);
	lv_obj_set_size(wlan_mask, 1440, 720);
	lv_obj_set_pos(wlan_mask, 0, 0);
	lv_obj_set_style_bg_color(wlan_mask, lv_color_hex(0x000000), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(wlan_mask, 160, LV_PART_MAIN);
	lv_obj_clear_flag(wlan_mask, LV_OBJ_FLAG_SCROLLABLE);
	/* 可点击才能吃掉触摸事件，等待期间用户点不到下层控件 */
	lv_obj_add_flag(wlan_mask, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_move_foreground(wlan_mask);

	wlan_spinner = lv_spinner_create(wlan_mask, 1000, 60);
	lv_obj_set_size(wlan_spinner, 120, 120);
	lv_obj_align(wlan_spinner, LV_ALIGN_CENTER, 0, -50);
	lv_obj_set_style_arc_color(wlan_spinner, lv_color_hex(0x1f6feb), LV_PART_MAIN);
	lv_obj_set_style_arc_color(wlan_spinner, lv_color_hex(0x3d3d3d), LV_PART_INDICATOR);

	txt = lv_label_create(wlan_mask);
	lv_obj_set_style_text_font(txt, wlan_ui_font(), LV_PART_MAIN);
	lv_obj_set_style_text_color(txt, lv_color_hex(0xffffff), LV_PART_MAIN);
	lv_label_set_text(txt, get_string_for_language(g_sys_Data.current_language,
	                                               "set_txt_wlanApplying"));
	lv_obj_align(txt, LV_ALIGN_CENTER, 0, 70);
}

static void wlan_apply_poll_cb(lv_timer_t *t)
{
	int st = g_wlan_apply_state;
	int ret = g_wlan_apply_ret;
	int is_country = g_wlan_apply_is_country;
	const char *key;

	if (st != 2 && st != 3)
		return;

	lv_timer_del(t);
	g_wlan_apply_timer = NULL;
	g_wlan_apply_state = 0;

	if (st == 2) {
		/* 按实际生效的配置刷新界面：切国家可能顺带把信道换成了新 chplan 的第一个 */
		wlan_applied_refresh();
		/* 旧的（隐藏的）列表按旧国家生成，作废，下次点击时按新 chan_plan 重建 */
		wlan_ch_list_close();
		if (wlan_ta_cc && lv_obj_is_valid(wlan_ta_cc) && wlan_applied_cc[0])
			lv_textarea_set_text(wlan_ta_cc, wlan_applied_cc);
		/* 清空输入框后的灰色提示同步成这次设置成功的国家码 */
		wlan_cc_placeholder_refresh(NULL);
		wlan_ch_set_text(wlan_applied_ch);
		wlan_ch_refresh();
		key = is_country ? "set_txt_wlanCountryApplied" : "set_txt_wlanApplied";
	} else if (ret == -5) {
		key = "sys_txt_invalid";         /* 国家码不在驱动 country_chplan_map 白名单 */
	} else if (ret == -3) {
		key = "set_txt_wlanWriteFail";   /* 写驱动 proc / hostapd.conf 失败 */
	} else if (ret == -4) {
		key = "set_txt_wlanNotApplied";  /* AP 未切到目标信道，已回滚 */
	} else if (ret == -1 || ret == -2) {
		key = "sys_txt_invalid";         /* 信道不在 chan_plan 白名单（后端复检） */
	} else {
		key = "set_txt_wlanFailed";      /* 线程创建失败等未分类原因 */
	}

	wlan_mask_hide();

	if (wlan_label_tip && lv_obj_is_valid(wlan_label_tip)) {
		lv_obj_set_style_text_color(wlan_label_tip,
			lv_color_hex((st == 2) ? 0x3ddc84 : 0xff5555), LV_PART_MAIN);
		show_label_with_timer(wlan_label_tip, key, 2500);
	}
}

struct wlan_apply_arg {
	char cc[4];   /* 空串：只设置信道 */
	int  ch;      /* 0：只设置国家码 */
};

static void *wlan_apply_thread(void *p)
{
	struct wlan_apply_arg *a = (struct wlan_apply_arg *)p;
	int ret;

	if (a->cc[0])
		ret = zlink_apply_wifi_country(a->cc);
	else
		ret = zlink_apply_wifi_channel(a->ch);

	printf("[WLAN] apply done cc=%s ch=%d ret=%d\n", a->cc[0] ? a->cc : "-", a->ch, ret);
	g_wlan_apply_ret = ret;
	g_wlan_apply_state = (ret == 0) ? 2 : 3;
	free(a);
	return NULL;
}

static void wlan_apply_async(const char *cc, int ch)
{
	pthread_t tid;
	pthread_attr_t attr;
	struct wlan_apply_arg *a = (struct wlan_apply_arg *)malloc(sizeof(*a));

	if (!a) {
		g_wlan_apply_ret = -100;
		g_wlan_apply_state = 3;
		return;
	}
	snprintf(a->cc, sizeof(a->cc), "%s", cc ? cc : "");
	a->ch = ch;

	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tid, &attr, wlan_apply_thread, a) != 0) {
		printf("[WLAN] create apply thread fail\n");
		free(a);
		g_wlan_apply_ret = -100;
		g_wlan_apply_state = 3;
	}
	pthread_attr_destroy(&attr);
}
#endif

/* 发起一次后台下发：显示遮罩并启动轮询定时器 */
static int wlan_apply_begin(int is_country, const char *cc, int ch)
{
#ifdef ENABLE_CARPLAY
	if (g_wlan_apply_state == 1)
		return -1;   /* 正在应用：忽略重复点击 */

	g_wlan_apply_is_country = is_country;
	g_wlan_apply_state = 1;
	if (!g_wlan_apply_timer)
		g_wlan_apply_timer = lv_timer_create(wlan_apply_poll_cb, 300, NULL);
	if (!g_wlan_apply_timer) {
		g_wlan_apply_state = 0;
		printf("[WLAN] create poll timer fail\n");
		show_label_with_timer(wlan_label_tip, "set_txt_wlanFailed", 2500);
		return -1;
	}
	wlan_mask_show();
	wlan_apply_async(cc, ch);
	return 0;
#else
	(void)is_country;
	(void)cc;
	(void)ch;
	wlan_page_close();
	return 0;
#endif
}

/* 设置国家码（先设置国家码，白名单由后端 country_chplan_map 校验） */
static void wlan_apply_country(void)
{
	char cc[4];

	if (wlan_input_cc(cc, sizeof(cc)) != 0) {
		printf("[WLAN] invalid country input\n");
		show_label_with_timer(wlan_label_tip, "sys_txt_invalid", 1500);
		return;
	}
	printf("[WLAN] apply country %s\n", cc);
	wlan_apply_begin(1, cc, 0);
}

/* 设置信道（列表里选出来的信道，后端会再按 chan_plan 复检） */
static void wlan_apply_channel(int ch)
{
	if (ch <= 0)
		return;
	printf("[WLAN] apply channel %d\n", ch);
	wlan_apply_begin(0, NULL, ch);
}

/* 点列表外区域收起信道列表。
 * 列表项/遮罩点击都只做隐藏，不在事件回调里删除祖先对象（LVGL 不允许）。 */
static void wlan_ch_dim_event_cb(lv_event_t *e)
{
	if (lv_event_get_code(e) != LV_EVENT_CLICKED)
		return;
	if (wlan_ch_list && lv_obj_is_valid(wlan_ch_list))
		lv_obj_add_flag(wlan_ch_list, LV_OBJ_FLAG_HIDDEN);
}

static void wlan_ch_item_event_cb(lv_event_t *e)
{
	int ch = (int)(long)lv_event_get_user_data(e);

	if (lv_event_get_code(e) != LV_EVENT_CLICKED)
		return;
	if (wlan_ch_list && lv_obj_is_valid(wlan_ch_list))
		lv_obj_add_flag(wlan_ch_list, LV_OBJ_FLAG_HIDDEN);
	wlan_apply_channel(ch);
}

/* 信道下拉列表：只显示 chan_plan 里的非 DFS 信道，点选后立即下发 */
static void wlan_ch_list_create(void)
{
	int chans[64];
	int n = 0;
	int i;
	lv_obj_t *panel;
	char buf[8];

#ifdef ENABLE_CARPLAY
	n = zlink_wifi_get_channels(chans, 64);
#endif
	if (n <= 0) {
		printf("[WLAN] read channel plan failed\n");
		show_label_with_timer(wlan_label_tip, "sys_txt_invalid", 1500);
		return;
	}

	if (!wlan_page || !lv_obj_is_valid(wlan_page))
		return;
	wlan_ch_list_close();

	wlan_ch_list = lv_obj_create(wlan_page);
	lv_obj_remove_style_all(wlan_ch_list);
	lv_obj_set_size(wlan_ch_list, 1440, 720);
	lv_obj_set_pos(wlan_ch_list, 0, 0);
	lv_obj_set_style_bg_color(wlan_ch_list, lv_color_hex(0x000000), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(wlan_ch_list, 120, LV_PART_MAIN);
	lv_obj_clear_flag(wlan_ch_list, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_add_flag(wlan_ch_list, LV_OBJ_FLAG_CLICKABLE);
	lv_obj_add_event_cb(wlan_ch_list, wlan_ch_dim_event_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_move_foreground(wlan_ch_list);

	/* 列表贴着信道框下方展开 */
	panel = lv_obj_create(wlan_ch_list);
	lv_obj_remove_style_all(panel);
	lv_obj_set_size(panel, 360, 320);
	lv_obj_set_pos(panel, 760, 336);
	lv_obj_set_style_bg_color(panel, lv_color_hex(0x1e1e1e), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(panel, 255, LV_PART_MAIN);
	lv_obj_set_style_radius(panel, 12, LV_PART_MAIN);
	lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
	lv_obj_set_style_border_color(panel, lv_color_hex(0x3d3d3d), LV_PART_MAIN);
	lv_obj_set_style_pad_all(panel, 10, LV_PART_MAIN);
	lv_obj_set_style_pad_row(panel, 6, LV_PART_MAIN);
	lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_scroll_dir(panel, LV_DIR_VER);

	for (i = 0; i < n; i++) {
		lv_obj_t *item = lv_btn_create(panel);
		lv_obj_t *lb;

		lv_obj_set_size(item, 320, 60);
		lv_obj_set_style_radius(item, 8, LV_PART_MAIN);
		lv_obj_set_style_bg_color(item,
			lv_color_hex(chans[i] == wlan_applied_ch ? 0x1f6feb : 0x2d2d2d), LV_PART_MAIN);
		lv_obj_set_style_bg_opa(item, 255, LV_PART_MAIN);
		lv_obj_add_event_cb(item, wlan_ch_item_event_cb, LV_EVENT_CLICKED,
		                    (void *)(long)chans[i]);

		snprintf(buf, sizeof(buf), "%d", chans[i]);
		lb = lv_label_create(item);
		lv_obj_set_style_text_font(lb, wlan_ui_font(), LV_PART_MAIN);
		lv_obj_set_style_text_color(lb, lv_color_hex(0xffffff), LV_PART_MAIN);
		lv_label_set_text(lb, buf);
		lv_obj_center(lb);
	}
}

/* 点信道框/下拉按钮：国家码还没确定时只给提示，不弹列表 */
static void wlan_ch_btn_event_cb(lv_event_t *e)
{
	char cc[4];

	if (lv_event_get_code(e) != LV_EVENT_CLICKED)
		return;
#ifdef ENABLE_CARPLAY
	if (g_wlan_apply_state == 1)
		return;   /* 正在下发：不响应 */
#endif
	if (wlan_input_cc(cc, sizeof(cc)) != 0 || strcmp(cc, wlan_applied_cc) != 0) {
		show_label_with_timer(wlan_label_tip, "set_txt_wlanSelectChannelFirst", 2000);
		return;
	}
	wlan_ch_list_create();
}

static void wlan_kb_event_cb(lv_event_t *e)
{
	lv_event_code_t code = lv_event_get_code(e);

	/* 键盘只服务国家码输入：确定 = 设置国家码 */
	if (code == LV_EVENT_READY)
		wlan_apply_country();
}

static void wlan_ta_event_cb(lv_event_t *e)
{
	lv_obj_t *ta = lv_event_get_target(e);
	lv_event_code_t code = lv_event_get_code(e);

	if (code == LV_EVENT_VALUE_CHANGED) {
		/* 国家码一改，信道就暂时不可选（置灰），直到重新下发成功 */
		wlan_ch_refresh();
		return;
	}
	if (code != LV_EVENT_FOCUSED && code != LV_EVENT_CLICKED)
		return;
	if (!wlan_kb)
		return;

	lv_keyboard_set_textarea(wlan_kb, ta);
	/* 只剩国家码输入：固定大写字母键盘 */
	lv_keyboard_set_mode(wlan_kb, LV_KEYBOARD_MODE_TEXT_UPPER);
}

static void wlan_back_event_cb(lv_event_t *e)
{
	if (lv_event_get_code(e) == LV_EVENT_CLICKED)
		wlan_page_close();
}

/* 覆盖层实际收到删除事件时清理指针与轮询定时器，
 * 避免定时器在页面销毁后继续访问悬垂对象。 */
static void wlan_page_deleted_cb(lv_event_t *e)
{
	(void)e;
	wlan_page = NULL;
	wlan_ta_cc = NULL;
	wlan_btn_ch = NULL;
	wlan_btn_ch_list = NULL;
	wlan_ch_list = NULL;
	wlan_label_ch = NULL;
	wlan_kb = NULL;
	wlan_label_tip = NULL;
	wlan_mask = NULL;
	wlan_spinner = NULL;
#ifdef ENABLE_CARPLAY
	if (g_wlan_apply_timer) {
		lv_timer_del(g_wlan_apply_timer);
		g_wlan_apply_timer = NULL;
	}
#endif
}

static void wlan_page_create(void)
{
	const lv_font_t *font = wlan_ui_font();
	char cc[8] = {0};
	int ch = 0;

	/* 零时长切互联时，旧 screen_SET 和覆盖层可能仍存在。旧页对象或地址
	 * 被复用的其他对象都可能通过 lv_obj_is_valid() 校验，误用静态指针后
	 * 点击“WLAN信道”就会走“已存在→置顶”分支，页面打不开（2026-12-09 现场）。
	 * 这里同时校验父对象与所在屏幕，任一不符即按失效处理并重建。 */
	if (wlan_page) {
		int ok = lv_obj_is_valid(wlan_page);
		if (ok && (lv_obj_get_parent(wlan_page) != guider_ui.screen_SET ||
		           lv_obj_get_screen(wlan_page) != lv_scr_act()))
			ok = 0;
		if (!ok) {
			wlan_page = NULL;
			wlan_ta_cc = NULL;
			wlan_btn_ch = NULL;
			wlan_btn_ch_list = NULL;
			wlan_ch_list = NULL;
			wlan_label_ch = NULL;
			wlan_kb = NULL;
			wlan_label_tip = NULL;
			wlan_mask = NULL;
			wlan_spinner = NULL;
		}
	}
	if (wlan_page) {
		lv_obj_move_foreground(wlan_page);
		return;
	}

	wlan_read_conf(cc, sizeof(cc), &ch);
	wlan_applied_refresh();
	/* 输入框优先显示驱动当前生效的国家；驱动未指定时显示配置里的值，
	 * 用户可直接点“设置国家码”把它下发下去 */
	if (wlan_applied_cc[0])
		snprintf(cc, sizeof(cc), "%s", wlan_applied_cc);

	wlan_page = lv_obj_create(guider_ui.screen_SET);
	lv_obj_add_event_cb(wlan_page, wlan_page_deleted_cb, LV_EVENT_DELETE, NULL);
	lv_obj_remove_style_all(wlan_page);
	lv_obj_set_size(wlan_page, 1440, 720);
	lv_obj_set_pos(wlan_page, 0, 0);
	lv_obj_set_style_bg_color(wlan_page, lv_color_hex(0x0b0b0b), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(wlan_page, 255, LV_PART_MAIN);
	lv_obj_clear_flag(wlan_page, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_move_foreground(wlan_page);

	/* 标题 */
	lv_obj_t *title = lv_label_create(wlan_page);
	lv_obj_set_style_text_font(title, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), LV_PART_MAIN);
	lv_label_set_text(title, get_string_for_language(g_sys_Data.current_language, "sys_txt_netBandWidth_label"));
	lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 40);

	/* 校验/错误提示（覆盖层内部，保证可见） */
	wlan_label_tip = lv_label_create(wlan_page);
	lv_obj_set_style_text_font(wlan_label_tip, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(wlan_label_tip, lv_color_hex(0xff5555), LV_PART_MAIN);
	lv_obj_set_style_text_align(wlan_label_tip, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
	lv_obj_set_width(wlan_label_tip, 1300);
	lv_label_set_text(wlan_label_tip, "");
	lv_obj_align(wlan_label_tip, LV_ALIGN_TOP_MID, 0, 108);

	/* 返回按钮：复用右箭头图片，旋转 180° 变左箭头 */
	lv_obj_t *back = lv_btn_create(wlan_page);
	lv_obj_set_size(back, 110, 80);
	lv_obj_set_pos(back, 30, 30);
	lv_obj_set_style_bg_opa(back, 0, LV_PART_MAIN);
	lv_obj_t *back_img = lv_img_create(back);
	lv_img_set_src(back_img, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
	lv_img_set_pivot(back_img, 30, 37);
	lv_img_set_angle(back_img, 1800);
	lv_obj_center(back_img);
	lv_obj_add_event_cb(back, wlan_back_event_cb, LV_EVENT_CLICKED, NULL);

	/* 国家码标签 + 输入框（2026-12-10 去掉“设置国家码”按钮：
	 * 键盘右下角确定即下发，不再单独放按钮） */
	lv_obj_t *lb_cc = lv_label_create(wlan_page);
	lv_obj_set_style_text_font(lb_cc, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(lb_cc, lv_color_hex(0xcccccc), LV_PART_MAIN);
	lv_label_set_text(lb_cc, get_string_for_language(g_sys_Data.current_language, "set_txt_countryCode"));
	lv_obj_set_pos(lb_cc, 150, 170);

	wlan_ta_cc = lv_textarea_create(wlan_page);
	lv_obj_set_size(wlan_ta_cc, 240, 96);
	lv_obj_set_pos(wlan_ta_cc, 150, 230);
	lv_textarea_set_one_line(wlan_ta_cc, true);
	lv_textarea_set_max_length(wlan_ta_cc, 2);
	lv_textarea_set_text(wlan_ta_cc, cc);
	wlan_cc_placeholder_refresh(cc);
	lv_obj_set_style_text_font(wlan_ta_cc, font, LV_PART_MAIN);
	lv_obj_set_style_text_font(wlan_ta_cc, font, LV_PART_TEXTAREA_PLACEHOLDER);
	lv_obj_add_event_cb(wlan_ta_cc, wlan_ta_event_cb, LV_EVENT_ALL, NULL);

	/* 信道标签 + 只读显示框 + 下拉按钮（只能从列表里选，不支持输入） */
	lv_obj_t *lb_ch = lv_label_create(wlan_page);
	lv_obj_set_style_text_font(lb_ch, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(lb_ch, lv_color_hex(0xcccccc), LV_PART_MAIN);
	lv_label_set_text(lb_ch, get_string_for_language(g_sys_Data.current_language, "set_txt_channel"));
	lv_obj_set_pos(lb_ch, 760, 170);

	wlan_btn_ch = lv_btn_create(wlan_page);
	lv_obj_set_size(wlan_btn_ch, 280, 96);
	lv_obj_set_pos(wlan_btn_ch, 760, 230);
	lv_obj_set_style_radius(wlan_btn_ch, 10, LV_PART_MAIN);
	lv_obj_set_style_bg_color(wlan_btn_ch, lv_color_hex(0x2d2d2d), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(wlan_btn_ch, 255, LV_PART_MAIN);
	wlan_label_ch = lv_label_create(wlan_btn_ch);
	lv_obj_set_style_text_font(wlan_label_ch, font, LV_PART_MAIN);
	lv_obj_set_style_text_color(wlan_label_ch, lv_color_hex(0xffffff), LV_PART_MAIN);
	lv_obj_center(wlan_label_ch);
	wlan_ch_set_text(ch);
	lv_obj_add_event_cb(wlan_btn_ch, wlan_ch_btn_event_cb, LV_EVENT_CLICKED, NULL);

	wlan_btn_ch_list = lv_btn_create(wlan_page);
	lv_obj_set_size(wlan_btn_ch_list, 96, 96);
	lv_obj_set_pos(wlan_btn_ch_list, 1050, 230);
	lv_obj_set_style_radius(wlan_btn_ch_list, 10, LV_PART_MAIN);
	lv_obj_set_style_bg_color(wlan_btn_ch_list, lv_color_hex(0x2d2d2d), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(wlan_btn_ch_list, 255, LV_PART_MAIN);
	lv_obj_t *ch_arrow = lv_img_create(wlan_btn_ch_list);
	lv_img_set_src(ch_arrow, "S:/opt/work/app/carplay/image_resources/set/right_but_normal_day.png");
	lv_img_set_pivot(ch_arrow, 30, 37);
	lv_img_set_angle(ch_arrow, 900);   /* 右箭头旋转 90° 变下拉箭头 */
	lv_obj_center(ch_arrow);
	lv_obj_add_event_cb(wlan_btn_ch_list, wlan_ch_btn_event_cb, LV_EVENT_CLICKED, NULL);

	/* 国家码输入与已生效值一致时信道才可选，否则先置灰 */
	wlan_ch_refresh();

	/* 底部键盘 */
	wlan_kb = lv_keyboard_create(wlan_page);
	lv_obj_set_size(wlan_kb, 1400, 300);
	lv_obj_align(wlan_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_keyboard_set_textarea(wlan_kb, wlan_ta_cc);
	lv_keyboard_set_mode(wlan_kb, LV_KEYBOARD_MODE_TEXT_UPPER);
	lv_obj_add_event_cb(wlan_kb, wlan_kb_event_cb, LV_EVENT_ALL, NULL);

#ifdef ENABLE_CARPLAY
	/* 屏幕重建会销毁轮询定时器：后台仍在应用时恢复遮罩与轮询；
	 * 已完成的结果已无处展示，清状态避免页面一直忽略点击。 */
	if (g_wlan_apply_state == 1) {
		wlan_mask_show();
		if (!g_wlan_apply_timer)
			g_wlan_apply_timer = lv_timer_create(wlan_apply_poll_cb, 300, NULL);
	} else if (g_wlan_apply_state == 2 || g_wlan_apply_state == 3) {
		g_wlan_apply_state = 0;
	}
#endif

	printf("[WLAN] page open, cur cc=%s ch=%d\n", cc, ch);
}

void screen_SET_btn_agingMode_netBandWidth_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		stop_label_timer(guider_ui.screen_SET_label_popup);
		/* 2026-12-10：互联会话进行中、或本机连着外部 WiFi 时，改国家码/信道
		 * 会重启 AP/切换 chplan，直接把当前连接打断（实测互联会掉线）。
		 * 这里直接拦住，不给进页面，只提示“无效”。 */
		if (g_sys_Data.linktype == LINK_TYPE_CARPLAY ||
		    g_sys_Data.linktype == LINK_TYPE_ANDROIDAUTO ||
		    g_sys_Data.linktype == LINK_TYPE_HICAR ||
		    WIFIConnect_is_connected_cached()) {
			printf("[WLAN] busy: linktype=%d wifi=%d, reject open\n",
			       (int)g_sys_Data.linktype,
			       WIFIConnect_is_connected_cached() ? 1 : 0);
			show_label_with_timer(guider_ui.screen_SET_label_popup, "sys_txt_invalid", 1000);
			return;
		}
		wlan_page_create();
		break;
	default:
		break;
	}
}


void screen_SET_btn_agingMode_touchPoint_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.agingMode.touchPointSW = (g_sys_Data.agingMode.touchPointSW ? false : true);	
		break;
	default:
		break;
	}
}

void screen_SET_btn_agingMode_screenSave_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.agingMode.screenSaveSw = (g_sys_Data.agingMode.screenSaveSw ? false : true);	
		if(!storageData_setBool("screenSaveSw", g_sys_Data.agingMode.screenSaveSw)){
			printf("storage data screenSaveSw[%d] fail!\n", g_sys_Data.agingMode.screenSaveSw);
		}
		if(g_sys_Data.agingMode.screenSaveSw){
			createDashAnalogTimer(g_sys_Data.agingMode.screenSaveTime*1000);
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSave_labelSwitch,get_string_for_language(g_sys_Data.current_language,"sys_txt_open") );
		}else{
			destoryDashAnalogTimer();
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSave_labelSwitch,get_string_for_language(g_sys_Data.current_language,"sys_txt_close") );
		}
		break;
	default:
		break;
	}
}

void screen_SET_btn_agingMode_screenSaveTime_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		switch (g_sys_Data.agingMode.screenSaveTime)
		{
		case T_10S:
			g_sys_Data.agingMode.screenSaveTime = T_30S;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "30s");
			break;
		case T_30S:
			g_sys_Data.agingMode.screenSaveTime = T_1MIN;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "1min");
			break;	
		case T_1MIN:
			g_sys_Data.agingMode.screenSaveTime = T_5MIN;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "5min");
			break;	
		case T_5MIN:
			g_sys_Data.agingMode.screenSaveTime = T_10MIN;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "10min");
			break;	
		case T_10MIN:
			g_sys_Data.agingMode.screenSaveTime = T_30MIN;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "30min");
			break;		
		default:
			g_sys_Data.agingMode.screenSaveTime = T_10S;
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_screenSaveTime_labelTime, "10s");
			break;
		}
		if(!storageData_setInt("screenSaveTime", g_sys_Data.agingMode.screenSaveTime)){
			printf("storage data screenSaveTime[%d] fail!\n", g_sys_Data.agingMode.screenSaveTime);
		}
		if(!storageData_setInt("screenSaveTime", g_sys_Data.agingMode.screenSaveTime)){
			printf("storage data screenSaveTime[%d] fail!\n", g_sys_Data.agingMode.screenSaveTime);
		}
		if(g_sys_Data.agingMode.screenSaveSw){
			destoryDashAnalogTimer();
			createDashAnalogTimer(g_sys_Data.agingMode.screenSaveTime*1000);
		}	
		break;
	default:
		break;
	}
}

void screen_SET_btn_agingMode_scrennShot_event_handler(lv_event_t *e){
	lv_event_code_t code = lv_event_get_code(e);
	switch (code)
	{
	case LV_EVENT_CLICKED:
		g_sys_Data.agingMode.scrennShotSW = (g_sys_Data.agingMode.scrennShotSW ? false : true);
		if(!storageData_setBool("scrennShotSW", g_sys_Data.agingMode.scrennShotSW)){
			printf("storage data scrennShotSW[%d] fail!\n", g_sys_Data.agingMode.scrennShotSW);
		}
		if(g_sys_Data.agingMode.scrennShotSW){
			screenshot_thread_start();
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_scrennShot_labelSW, get_string_for_language(g_sys_Data.current_language,"sys_txt_open"));
		}else{
			screenshot_thread_stop();
			lv_label_set_text(guider_ui.screen_SET_btn_agingMode_scrennShot_labelSW, get_string_for_language(g_sys_Data.current_language,"sys_txt_close"));
		}				
		break;
	default:
		break;
	}
}


extern bool homeEnter;
void events_init_screen_SET (lv_ui *ui)
{
	/* 2026-12-09：切互联后再进设置时可能重建 screen_SET。
	 * 无论旧覆盖层是否已释放，重建时都要清空指针，避免复用旧页对象
	 * 或命中被复用的内存，导致“WLAN信道”页面无法打开。 */
	wlan_page = NULL;
	wlan_ta_cc = NULL;
	wlan_btn_ch = NULL;
	wlan_btn_ch_list = NULL;
	wlan_ch_list = NULL;
	wlan_label_ch = NULL;
	wlan_kb = NULL;
	wlan_label_tip = NULL;
	wlan_mask = NULL;
	wlan_spinner = NULL;
#ifdef ENABLE_CARPLAY
	if (g_wlan_apply_timer) {
		lv_timer_del(g_wlan_apply_timer);
		g_wlan_apply_timer = NULL;
	}
	if (g_wlan_apply_state == 2 || g_wlan_apply_state == 3)
		g_wlan_apply_state = 0;
#endif

	if(homeEnter){
		sysPageManage = CONT_TONGYONG;
		homeEnter = false;
	}
	lv_obj_add_event_cb(ui->screen_SET_btn_return, screen_SET_btn_return_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_list_set_item0, screen_SET_list_set_item0_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_list_set_item1, screen_SET_list_set_item1_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_list_set_item2, screen_SET_list_set_item2_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_taiya, screen_SET_screen_SET_btn_taiya_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bsd, screen_SET_screen_SET_btn_BSD_sw_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bsd_draw, screen_SET_screen_SET_btn_BSD_draw_sw_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bsd_alarm, screen_SET_screen_SET_btn_BSD_alarm_sw_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bsd_rear, screen_SET_screen_SET_btn_BSD_rear_sw_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_zhuti_left, screen_SET_btn_zhuti_left_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_zhuti_right, screen_SET_btn_zhuti_right_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_yuyan, screen_SET_btn_yuyan1_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_shijian, screen_SET_btn_shijian_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bsd_item, screen_SET_btn_bsd_item_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_about, screen_SET_btn_about_event_handler, LV_EVENT_ALL, ui);
	
	lv_obj_add_event_cb(ui->screen_SET_btn_ZH, screen_SET_btn_ZH_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_EN, screen_SET_btn_EN_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_ZH_FT, screen_SET_btn_ZH_FT_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_FR, screen_SET_btn_FR_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_GE, screen_SET_btn_GE_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_IT, screen_SET_btn_IT_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_JP, screen_SET_btn_JP_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_POR, screen_SET_btn_POR_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_RU, screen_SET_btn_RU_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_SP, screen_SET_btn_SP_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_POL, screen_SET_btn_POL_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_TU, screen_SET_btn_TU_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_KO, screen_SET_btn_KO_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_DU, screen_SET_btn_DU_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_VI, screen_SET_btn_VI_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_ID, screen_SET_btn_ID_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_HI, screen_SET_btn_HI_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_TH, screen_SET_btn_TH_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_FIL, screen_SET_btn_FIL_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_MS, screen_SET_btn_MS_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_AR, screen_SET_btn_AR_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_PTBR, screen_SET_btn_PTBR_event_handler, LV_EVENT_ALL, ui);


	lv_obj_add_event_cb(ui->screen_SET_slider_backlight, screen_SET_slider_backlight_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_year, screen_SET_roller_year_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_month, screen_SET_roller_month_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_day, screen_SET_roller_day_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_hour, screen_SET_roller_hour_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_minute, screen_SET_roller_minute_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_roller_timeZone, screen_SET_roller_timeZone_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_logo, screen_SET_btn_logo_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_externalBootlogo, screen_SET_btn_externalBootlogo_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_bootlogo_path, screen_SET_btn_bootlogo_path_event_handler, LV_EVENT_ALL, ui);

	lv_obj_add_event_cb(ui->screen_SET_btn_reboot, screen_SET_btn_reboot_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_refactory, screen_SET_btn_refactory_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_reboot_confirm, screen_SET_btn_reboot_confirm_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_reboot_cancel, screen_SET_btn_reboot_cancel_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_resetFactory_confirm, screen_SET_btn_resetFactory_confirm_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_resetFactory_cancel, screen_SET_btn_resetFactory_cancel_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_otaUpdata, screen_SET_btn_otaUpdata_event_handler, LV_EVENT_ALL, ui);	
	lv_obj_add_event_cb(ui->screen_SET_btn_appVersion, screen_SET_btn_appVersion_event_handler, LV_EVENT_LONG_PRESSED, ui);

	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_memInfo, screen_SET_btn_agingMode_memInfo_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_netBandWidth,screen_SET_btn_agingMode_netBandWidth_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_touchPoint, screen_SET_btn_agingMode_touchPoint_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_screenSave, screen_SET_btn_agingMode_screenSave_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_screenSaveTime, screen_SET_btn_agingMode_screenSaveTime_event_handler, LV_EVENT_ALL, ui);
	lv_obj_add_event_cb(ui->screen_SET_btn_agingMode_scrennShot, screen_SET_btn_agingMode_scrennShot_event_handler, LV_EVENT_ALL, ui);

}
