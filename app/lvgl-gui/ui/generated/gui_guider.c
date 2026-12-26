/*
* Copyright 2025 NXP
* NXP Confidential and Proprietary. This software is owned or controlled by NXP and may only be used strictly in
* accordance with the applicable license terms. By expressly accepting such terms or by downloading, installing,
* activating and/or otherwise using the software, you are agreeing that you have read, and that you agree to
* comply with and are bound by, such license terms.  If you do not agree to be bound by the applicable license
* terms, then you may not retain, install, activate or otherwise use the software.
*/

#include "lvgl.h"
#include <stdio.h>
#include "gui_guider.h"
#ifdef ENABLE_CARPLAY
#include "zlink_client.h"
#endif
#if LV_USE_GUIDER_SIMULATOR && LV_USE_FREEMASTER
#include "gg_external_data.h"
#endif

g_current_screen g_cur_screen;

// 全局屏幕配置
screen_config_t screens[] = {
    {&guider_ui.screen, &guider_ui.screen_del, setup_scr_screen},
    {&guider_ui.screen_link, &guider_ui.screen_link_del, setup_scr_screen_link},
    {&guider_ui.screen_DVR, &guider_ui.screen_DVR_del, setup_scr_screen_DVR},
    {&guider_ui.screen_androidAuto, &guider_ui.screen_androidAuto_del, setup_scr_screen_androidAuto},
    {&guider_ui.screen_carPlay, &guider_ui.screen_carPlay_del, setup_scr_screen_carPlay},
	{&guider_ui.screen_HiCar, &guider_ui.screen_HiCar_del, setup_scr_screen_HiCar},
    {&guider_ui.screen_Tire, &guider_ui.screen_Tire_del, setup_scr_screen_Tire},
    {&guider_ui.screen_SET, &guider_ui.screen_SET_del, setup_scr_screen_SET},
    {&guider_ui.screen_MediaLibrary, &guider_ui.screen_MediaLibrary_del, setup_scr_media_library},
    {&guider_ui.screen_DVR_SET, &guider_ui.screen_DVR_SET_del, setup_scr_screen_DVR_SET},
    {&guider_ui.screen_OTA, &guider_ui.screen_OTA_del, setup_scr_ota},
    {&guider_ui.screen_gps, &guider_ui.screen_gps_del, setup_scr_screen_GPS}
};

char *TheWeekDay[] = {"main_txt_Monday", "main_txt_Tuesday", "main_txt_Wednesday", "main_txt_Thursday", "main_txt_Friday", "main_txt_Saturday", "main_txt_Sunday"};

void ui_init_style(lv_style_t * style)
{
	if (style->prop_cnt > 1)
		lv_style_reset(style);
	else
		lv_style_init(style);
}

/* 2026-11-23：字库行高变化后，部分多行标签的内容高度超过标签自身高度，
 * LVGL 会把标签当成可滚动对象，触摸拖动时出现文字上下滚动。
 * 统一策略：标签只保留左右滚动方向（文本过长时可左右滚动），禁止上下滚动；
 * 列表、滚轮等容器不受影响。 */
static void ui_apply_label_scroll_policy(lv_obj_t * obj)
{
	uint32_t child_cnt = lv_obj_get_child_cnt(obj);

	for (uint32_t i = 0; i < child_cnt; i++) {
		lv_obj_t * child = lv_obj_get_child(obj, i);

		if (lv_obj_check_type(child, &lv_label_class)) {
			lv_obj_set_scroll_dir(child, LV_DIR_HOR);
			lv_obj_set_scrollbar_mode(child, LV_SCROLLBAR_MODE_OFF);
		}
		ui_apply_label_scroll_policy(child);
	}
}

static void ui_apply_scroll_policy(lv_obj_t * scr)
{
	if (scr) ui_apply_label_scroll_policy(scr);
}

/* 零时长切页时本版 LVGL 不释放旧屏。每个页面只保留最后一个实例，
 * 下次重建前再回收，避免切页回调尚未返回就删除当前事件的对象。
 * DVR、设置页的删除回调会清空全局控件指针，必须在 setup 前完成。 */
static void ui_screen_deleted(lv_event_t *e)
{
	lv_obj_t **slot = lv_event_get_user_data(e);
	if (*slot == lv_event_get_target(e)) *slot = NULL;
}

static void ui_setup_screen(lv_ui *ui, lv_obj_t **slot, ui_setup_scr_t setup)
{
	setup(ui);
	if (*slot)
		lv_obj_add_event_cb(*slot, ui_screen_deleted, LV_EVENT_DELETE, slot);
}

void ui_load_scr_animation(lv_ui *ui, lv_obj_t ** new_scr, bool new_scr_del, bool * old_scr_del, ui_setup_scr_t setup_scr,
                           lv_scr_load_anim_t anim_type, uint32_t time, uint32_t delay, bool is_clean, bool auto_del)
{
	lv_obj_t * act_scr = lv_scr_act();
	if (!new_scr) return;
	if (*new_scr && *new_scr == act_scr) {
#ifdef ENABLE_CARPLAY
		/* 帮助和投屏共用同一屏。连接后只收起引导，保留当前屏及其事件对象。 */
		lv_obj_t *prompt, *back;
		if (new_scr == &ui->screen_carPlay && zlink_get_linktype() == LINK_TYPE_CARPLAY) {
			prompt = ui->screen_carPlay_cont_prompt;
			back = ui->screen_carPlay_btn_return;
		} else if (new_scr == &ui->screen_androidAuto && zlink_get_linktype() == LINK_TYPE_ANDROIDAUTO) {
			prompt = ui->screen_androidAuto_cont_prompt;
			back = ui->screen_androidAuto_btn_return;
		} else if (new_scr == &ui->screen_HiCar && zlink_get_linktype() == LINK_TYPE_HICAR) {
			prompt = ui->screen_HiCar_cont_prompt;
			back = ui->screen_HiCar_btn_return;
		} else {
			return;
		}
		lv_obj_add_flag(back, LV_OBJ_FLAG_HIDDEN);
		lv_obj_add_flag(prompt, LV_OBJ_FLAG_HIDDEN);
		printf("[ui_switch] hide link help on active screen\n");
#endif
		return;
	}

#if LV_USE_GUIDER_SIMULATOR && LV_USE_FREEMASTER
	if(auto_del) {
		gg_edata_task_clear(act_scr);
	}
#endif
	if (!auto_del && is_clean) {
		lv_obj_clean(act_scr);
	}
	if (new_scr_del || !*new_scr) {
		if (!setup_scr) return;
		lv_obj_t *old = *new_scr;
		if (old && lv_obj_is_valid(old) &&
		    lv_obj_get_event_user_data(old, ui_screen_deleted) == new_scr) {
			lv_disp_t *disp = lv_obj_get_disp(old);
			/* 动画中的页面由 LVGL 持有，不能在这里删除。 */
			if (!disp || old == disp->act_scr || old == disp->prev_scr ||
			    old == disp->scr_to_load) return;
			lv_obj_del(old);
		}
		ui_setup_screen(ui, new_scr, setup_scr);
		if (*new_scr == NULL) {
			printf("[ui] load scr fail: target null after setup, skip\n");
			return;
		}
	}
	/* 2026-12-04 合并 origin/master：master 新增滚动策略应用，保留在其后调用 */
	ui_apply_scroll_policy(*new_scr);
	lv_scr_load_anim(*new_scr, anim_type, time, delay, auto_del);
	/* 2026-11-28：old_scr_del 也可能来自越界/野指针（如按键切页时
	 * 当前屏不在 screens[] 里），写入即崩溃，这里兜底判空。 */
	if (old_scr_del != NULL)
		*old_scr_del = auto_del;
}

void ui_animation(void * var, int32_t duration, int32_t delay, int32_t start_value, int32_t end_value, lv_anim_path_cb_t path_cb,
                       uint16_t repeat_cnt, uint32_t repeat_delay, uint32_t playback_time, uint32_t playback_delay,
                       lv_anim_exec_xcb_t exec_cb, lv_anim_start_cb_t start_cb, lv_anim_ready_cb_t ready_cb, lv_anim_deleted_cb_t deleted_cb)
{
	lv_anim_t anim;
	lv_anim_init(&anim);
	lv_anim_set_var(&anim, var);
	lv_anim_set_exec_cb(&anim, exec_cb);
	lv_anim_set_values(&anim, start_value, end_value);
	lv_anim_set_time(&anim, duration);
	lv_anim_set_delay(&anim, delay);
	lv_anim_set_path_cb(&anim, path_cb);
	lv_anim_set_repeat_count(&anim, repeat_cnt);
	lv_anim_set_repeat_delay(&anim, repeat_delay);
	lv_anim_set_playback_time(&anim, playback_time);
	lv_anim_set_playback_delay(&anim, playback_delay);
	lv_anim_start(&anim);
}

void init_scr_del_flag(lv_ui *ui)
{
  
	ui->screen_del = true;
	ui->screen_link_del = true;
	ui->screen_gps_del = true;
	ui->screen_DVR_del = true;
	ui->screen_SET_del = true;
	ui->screen_Tire_del = true;
	ui->screen_carPlay_del = true;
	ui->screen_androidAuto_del = true;
	ui->screen_HiCar_del = true;
	ui->screen_DVR_SET_del = true;
	ui->screen_MediaLibrary_del = true;
	ui->screen_OTA_del = true;
	ui->screen_messageBox_del = true;
}

void setup_ui(lv_ui *ui)
{
	init_scr_del_flag(ui);
	ui_setup_screen(ui, &ui->screen, setup_scr_screen);
	ui_apply_scroll_policy(ui->screen);
	lv_scr_load(ui->screen);
}



