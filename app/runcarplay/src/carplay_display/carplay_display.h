#ifndef CARPLAY_DISPLAY_H
#define CARPLAY_DISPLAY_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ENABLE_CARPLAY


#define SRC_WIDTH 960
#define SRC_HEIGHT 480

/* CarPlay 分屏 ViewArea、左上角裁剪、旋转缓冲和触摸共用此边长。
 * 这是手机内容尺寸，车机窗口仍为 720x720。 */
#define CP_SPLIT_SIZE 640
/* 两档从 (0,0) 开始，协商画布必须同时容纳全屏和分屏。 */
#define CP_CANVAS_WIDTH  ((SRC_WIDTH > CP_SPLIT_SIZE) ? SRC_WIDTH : CP_SPLIT_SIZE)
#define CP_CANVAS_HEIGHT ((SRC_HEIGHT > CP_SPLIT_SIZE) ? SRC_HEIGHT : CP_SPLIT_SIZE)

typedef struct {
	int x, y, w, h;
} aa_rect_t;

/* 视频像素，不含解码器补齐行。available 是会话全屏区域，crop 是 G2D 源窗口。 */
typedef struct aa_layout {
	int video_w, video_h;
	aa_rect_t available, crop;
} aa_layout_t;

/* 触摸原点在可用区左上角。分屏只改变窗口，保留全屏的像素间距。 */
static inline aa_rect_t aa_touch_rect(const aa_layout_t *layout)
{
	aa_rect_t rect = layout->crop;
	rect.x -= layout->available.x;
	rect.y -= layout->available.y;
	return rect;
}

int carplay_display_create(int disp_x, int disp_y, int disp_width, int disp_height,
                          int session_width, int session_height);

int carplay_display_feed_h264(const char *data, int len);
/* 带调用方序号、回调入口时间戳和手机显示时间戳的版本：用于把
 * “手机产帧→包到达→入队→解码→送显”串成同一条链路。arrival_us 填 0 时
 * 由本函数取当前时刻；phone_ticks 未知时填 0。 */
int carplay_display_feed_h264_stamped(const char *data, int len,
                                      unsigned long long src_seq, long long arrival_us,
                                      unsigned long long phone_ticks);

void carplay_display_set_rect(int x, int y, int width, int height);

/* enable=1 时投屏走专用层，line 为逻辑 x 分界，proj_on_right=1 投屏在观感右半
 * （后视左半），=0 投屏在观感左半（后视右半）。触摸映射同步跟随。 */
void carplay_display_set_split(int enable, int line, int proj_on_right);

void carplay_display_destroy(void);

/* 2026-11-09 BSD 后视浮层：临时停显/恢复投屏画面。
 * 只切 VO 通道可见性，不销毁通道、不停解码；停显期间 display 线程继续送帧
 * （双缓冲直接覆盖），恢复后立即显示最新帧，不需要等下一个 IDR。 */
int carplay_display_set_video_visible(int visible);

/* 投屏是否已就绪（running 且 VO 通道已创建） */
int carplay_display_is_running(void);

/* BSD 分屏专用层是否可用。
 * 为 0 时调用方应退回全屏后视（半屏布局在这种情况下无法铺满）。 */
int carplay_display_split_ready(void);

extern int carplay_split_screen_enable;

extern int carplay_split_line_x;
extern int carplay_touch_screen_x;
extern int carplay_touch_screen_y;
extern int carplay_touch_screen_down;

void carplay_touch_send(void);

void carplay_touch_send_xy(int screen_x, int screen_y, int is_touch_down);

#endif /* ENABLE_CARPLAY */

#ifdef __cplusplus
}
#endif

#endif /* CARPLAY_DISPLAY_H */
