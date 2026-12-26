#define _GNU_SOURCE
#ifdef ENABLE_CARPLAY

#include "carplay_display.h"
#ifndef CP_USE_FFMPEG_DECODER
#define CP_USE_FFMPEG_DECODER 1
#endif
#if CP_USE_FFMPEG_DECODER
#include "carplay_ffmpeg_decoder.h"
#endif
#include "mpp_compat.h"
#include "zlink_client.h"
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <g2d_driver.h>
#include <PIXEL_FORMAT_E_g2d_format_convert.h>

extern int libzlink_touch_event(int x, int y, int is_touch_down);

#include "carplay_thread_prio.h"

extern int g_g2dfd;

int carplay_touch_screen_x   = 0;
int carplay_touch_screen_y   = 0;
int carplay_touch_screen_down = 0;
int carplay_split_screen_enable = 0;
int carplay_split_line_x = 720;

/* 2026-11-24 BSD 报警分屏：enable=1 时投屏只占 LVGL 逻辑右半（对应 VO 显示矩形下半段），
 * 左半留给后视预览层；触摸只转发落在投屏区内的点。两个量在 LVGL 线程写、触摸线程读，
 * 用原子访问保证可见性。 */
static int g_split_enable = 0;
static int g_split_line   = 720;
/* 2026-11-27 分屏时投屏所在半区：1=观感右半（后视左半），0=观感左半（后视右半）。
 * 由 BSD 报警方向决定：仅左侧来车 -> 后视左半/投屏右半；仅右侧来车 -> 后视右半/投屏左半。 */
static volatile int g_split_proj_right = 1;
/* 切换过渡保护（客户要求：宁可黑一下，不显示旧图像）。
 * video_resize 后手机按新档位重排 view area：FAE 确认此时**不发 I 帧**，
 * 但会重发 SPS/PPS（z-link 日志 `<<<PARAM SET(SPS/PPS)>>>`）；
 * 解码输出时间不能代表源帧时刻，切档以源包 PTS 和最新关键包为界。 */
static volatile long long g_switch_us = 0;
static volatile long long g_last_key_us = 0;
#define CP_SWITCH_IDR_WAIT_MAX_MS 800   /* 只重请求当前档位，禁止超时开旧层 */
/* 层 A / 层 B 等"第一帧有效数据写入"后再 Show 的标志：
 * 缓冲刚分配（NV12 全 0）或刚重建时立刻 Show 会显示绿幕/黑边。 */
static volatile int g_proj_show_pending = 0;
static volatile int g_split_show_pending = 0;
/* 切档、后视停显与两层延迟 Show 互斥，避免退出后再打开旧层。 */
static pthread_mutex_t g_split_show_mutex = PTHREAD_MUTEX_INITIALIZER;
/* BSD 全屏后视可先于投屏启动，也能跨会话重连。显示许可由后视和分屏切换
 * 在 g_split_show_mutex 下更新，不随 g_ctx 的创建、销毁复位。 */
static int g_projection_visible = 1;
/* 切档与 Show 均持有 g_split_show_mutex，每次切档清空对应的送帧凭据。 */
static long long g_switch_sent_pts;
static int g_resize_retried;
/* 仅布局不变的 HiCar 可在两层间搬帧。 */
static volatile int g_last_a_idx = -1;
static volatile int g_last_b_idx = -1;
static int g_aa_logged_split = -1;
/* 两种重排方式互斥。AA 更新安全区不要求手机重发 SPS/PPS。 */
static int g_aa_mode;
static long long g_aa_layout_us;  /* g_split_show_mutex 保护 */
static int g_va_mode = 1;
static int g_split_canvas_w = CP_SPLIT_SIZE;
static int g_split_canvas_h = CP_SPLIT_SIZE;
/* create 时传入的满屏矩形，退出分屏时按原值恢复（不硬编码 720x1440）。 */
static int g_full_disp_x, g_full_disp_y, g_full_disp_w, g_full_disp_h;

/* 分屏专用 VO 层（层 B），生命周期与投屏会话一致（create 建、destroy 拆）。
 *
 * 为什么需要独立一层：投屏层 A 的画布是 480x960、窗口 720x1440（全屏），分屏时
 * 窗口要变成 720x720，比例变化会触发 VO 的层源尺寸锁定问题（组件的
 * hwd_layer_set_src 只在首帧设置一次），画面会错位。分屏单独用一层，
 * 画布与窗口从头到尾恒定。
 *
 * 为什么放在 CH1（VO 层号 4）：
 * VO 层号到 DE 通道的映射是 HD2CHN(hlay)=hlay/4（hwdisplay.h:47-58），
 * 0-3 是 CH0（前视/后视/投屏A），4-7 是 CH1。CH1 有**独立的 VSU/GSU**，
 * 因此本层可以独立将 CarPlay 640x640、AA 480x480 或 HiCar 480x960 缩放到 720x720，
 * 不占 CPU、也不影响 CH0 的后视缩放。
 * 前提：UI（/dev/fb0）必须绑 CH2。fb0 原先固定在 CH1/layer0
 * （dev_fb.c "fb0 bound to layer(1,0)"），会和本层撞层互相覆盖（闪屏花屏）；
 * 内核把 fb0 改到 CH2/layer0 后本层才可用。
 *
 * DE 的缩放是"通道级"的（disp/de/lowlevel_v2x/de_hal.c:188-203）：
 *   layer.y = 窗口y × (crop高/窗口高)，layer.h = crop高（overlay 按源尺寸展开）
 *   ovl = 各层展开并集，bld = 各层窗口并集
 *   ovl != bld 时 VSU 把整个 overlay 压到 bld；ovl == bld 时 in==out（step=1.0）等同直通
 *   （de_hal.c:189 的 scaler_en=0 只在 fmt==0/RGB 且 ovl==bld 时成立；
 *     YUV 通道的 en 恒为 1，靠 in==out 直通）
 * HiCar 单层：ovl = crop 高 960，bld = 窗口高 720 → ovl≠bld → VSU 压 0.75，
 * 水平方向由 GSU 放大 1.5 → 480x960 正好铺满 720x720。
 * 注意 G2D 的 BITBLT 缩放本板不生效（混合、两步单向都只做 1:1 拷贝），
 * 所以这里 G2D 只做旋转，缩放交给 VO。
 * 创建失败只影响分屏（调用方退回全屏后视），不影响主投屏链路。 */
#define CP_SPLIT_VO_W 720
#define CP_SPLIT_VO_H 720       /* 车机显示窗口，换边时仅移动窗口 */

static struct {
	int layer;
	int chn;
	int layer_owned;
	int chn_created;
	int ready;
	int cur;
	/* 2026-11-26 缓冲加到 3 块并加超时兜底：分屏时手机静止/刚开始投屏时
	 * VO 的回调不一定能及时回收（回调匹配失败的场景实测过：画面冻结，
	 * 退出分屏才刷新）。这里用"in_use 且未超时"才跳过，超时强制复用，
	 * 保证最坏情况只掉一帧、不冻结。 */
	volatile int in_use[3];
	long long last_us[3];
	VIDEO_FRAME_INFO_S dst[3];
	int dst_alloc;
} g_split_vo = { .layer = -1, .chn = -1 };

#define H264_QUEUE_CAP      64
#define H264_QUEUE_EVICT_BATCH 24
#define H264_PACKET_MAX     (256 * 1024)

typedef enum {
	H264_NAL_OTHER = 0,
	H264_NAL_NON_KEY,
	H264_NAL_IDR,
	H264_NAL_PPS,
	H264_NAL_SPS,
} h264_nal_kind_t;

typedef struct {
	char *data;
	int len;
	h264_nal_kind_t kind;
	unsigned long long src_seq;      /* libzlink 回调侧序号，用于跨线程对齐 */
	unsigned long long enq_seq;      /* 本地入队序号 */
	long long arrival_us;            /* video_data_cb 入口时刻 */
	long long enqueue_us;            /* 完成拷贝并进入队列的时刻 */
	unsigned long long phone_ticks;  /* 手机 inDisplayTicks，单位待现场确认 */
	unsigned char has_slice;         /* 是否包含 VCL slice，可用于一帧映射 */
} h264_packet_t;

static struct {
	h264_packet_t slot[H264_QUEUE_CAP];
	int head;
	int tail;
	int count;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	volatile int shutdown;
	volatile int inited;
} g_queue;

#define FRAME_QUEUE_CAP 32
#define FFMPEG_FRAME_POOL_CAP 10
#define DECODE_DROP_FQ_BACKLOG 6
#define DECODE_DROP_H264Q_BACKLOG 24
#define MAX_FRAME_AGE_US_NORMAL 220000LL
#define MAX_FRAME_AGE_US_TOUCH 120000LL
#define CPD_PERF_PERIOD_US (3 * 1000000LL)

#if CP_PERF_COMPILE
static unsigned int g_cp_perf_session_seq = 0;

static long long cp_perf_now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000000LL + (long long)tv.tv_usec;
}

#define CP_PERF_LOG_ENTER_BEGIN(ts_us, sid) \
    do { \
        if (zlink_client_perf_is_enabled()) { \
            (ts_us) = cp_perf_now_us(); \
            printf("[cp_perf] ts_us=%lld stage=enter_carplay_begin sid=%u  rec0_flag=%d rec8_flag=%d\n", \
                   (ts_us), (sid),  \
                   g_sys_Data.vipp0_config.mRecorderFlag, g_sys_Data.vipp8_config.mRecorderFlag); \
        } \
    } while (0)

#define CP_PERF_LOG_ENTER_STEP(ts_us, sid, step_name, prev_ts_us) \
    do { \
        if (zlink_client_perf_is_enabled()) { \
            (ts_us) = cp_perf_now_us(); \
            printf("[cp_perf] ts_us=%lld stage=enter_carplay_step sid=%u name=%s cost_us=%lld\n", \
                   (ts_us), (sid), (step_name), (ts_us) - (prev_ts_us)); \
        } \
    } while (0)

#define CP_PERF_LOG_ENTER_CREATE(ts_us, sid, ret, prev_ts_us) \
    do { \
        if (zlink_client_perf_is_enabled()) { \
            (ts_us) = cp_perf_now_us(); \
            printf("[cp_perf] ts_us=%lld stage=enter_carplay_step sid=%u name=carplay_display_create ret=%d cost_us=%lld\n", \
                   (ts_us), (sid), (ret), (ts_us) - (prev_ts_us)); \
        } \
    } while (0)

#define CP_PERF_LOG_ENTER_DONE(sid, t0_us) \
    do { \
        if (zlink_client_perf_is_enabled()) { \
            long long t6_us = cp_perf_now_us(); \
            printf("[cp_perf] ts_us=%lld stage=enter_carplay_done sid=%u total_us=%lld\n", \
                   t6_us, (sid), t6_us - (t0_us)); \
        } \
    } while (0)
#endif

#if CP_PERF_COMPILE
#define CPD_PERF_ENABLED() zlink_client_perf_is_enabled()
#define CPD_PERF_SAMPLE_N() zlink_client_perf_sample_n()
#define CPD_PERF_WARN_US() zlink_client_perf_warn_us()
#define CPD_PERF_SESSION_ID() zlink_client_perf_get_session_id()
#else
#define CPD_PERF_ENABLED() 0
#define CPD_PERF_SAMPLE_N() 1
#define CPD_PERF_WARN_US() 20000
#define CPD_PERF_SESSION_ID() 0U
#endif

static struct {
	unsigned int phy_addr[2];
	void *vir_addr[2];
	int in_use;
	VIDEO_FRAME_INFO_S frame;
} g_ffmpeg_pool[FFMPEG_FRAME_POOL_CAP];

static struct {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
} g_ffmpeg_pool_sync;
static volatile int g_ffmpeg_pool_running = 0;

typedef struct {
	VIDEO_FRAME_INFO_S frame;
	long long enqueue_us;
} fq_item_t;

static struct {
	fq_item_t slot[FRAME_QUEUE_CAP];
	int head;
	int tail;
	int count;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	volatile int shutdown;
} g_fq;

static void fq_init(void)
{
	memset(&g_fq, 0, sizeof(g_fq));
	pthread_mutex_init(&g_fq.mutex, NULL);
	pthread_cond_init(&g_fq.cond, NULL);
}

static void fq_shutdown(void)
{
	pthread_mutex_lock(&g_fq.mutex);
	g_fq.shutdown = 1;
	pthread_cond_broadcast(&g_fq.cond);
	pthread_mutex_unlock(&g_fq.mutex);
}

static void fq_destroy(void)
{
	pthread_mutex_destroy(&g_fq.mutex);
	pthread_cond_destroy(&g_fq.cond);
}

#if CP_USE_FFMPEG_DECODER
static int ffmpeg_pool_init(int width, int height)
{
	int aligned_w = AWALIGN(width, 16);
	int aligned_h = AWALIGN(height, 16);
	int y_size = aligned_w * aligned_h;
	int uv_size = aligned_w * aligned_h / 2;

	memset(g_ffmpeg_pool, 0, sizeof(g_ffmpeg_pool));
	pthread_mutex_init(&g_ffmpeg_pool_sync.mutex, NULL);
	pthread_cond_init(&g_ffmpeg_pool_sync.cond, NULL);

	for (int i = 0; i < FFMPEG_FRAME_POOL_CAP; i++) {
		VIDEO_FRAME_INFO_S *f = &g_ffmpeg_pool[i].frame;
		memset(f, 0, sizeof(*f));
		if (AW_MPI_SYS_MmzAlloc_Cached(&g_ffmpeg_pool[i].phy_addr[0], &g_ffmpeg_pool[i].vir_addr[0], y_size) != SUCCESS)
			goto fail;
		if (AW_MPI_SYS_MmzAlloc_Cached(&g_ffmpeg_pool[i].phy_addr[1], &g_ffmpeg_pool[i].vir_addr[1], uv_size) != SUCCESS)
			goto fail;

		f->VFrame.mWidth = aligned_w;
		f->VFrame.mHeight = aligned_h;
		f->VFrame.mPixelFormat = MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
		f->VFrame.mPhyAddr[0] = g_ffmpeg_pool[i].phy_addr[0];
		f->VFrame.mPhyAddr[1] = g_ffmpeg_pool[i].phy_addr[1];
		f->VFrame.mpVirAddr[0] = g_ffmpeg_pool[i].vir_addr[0];
		f->VFrame.mpVirAddr[1] = g_ffmpeg_pool[i].vir_addr[1];
		f->VFrame.mOffsetTop = 0;
		f->VFrame.mOffsetBottom = aligned_h;
		f->VFrame.mOffsetLeft = 0;
		f->VFrame.mOffsetRight = aligned_w;
	}
	return 0;
fail:
	for (int i = 0; i < FFMPEG_FRAME_POOL_CAP; i++) {
		if (g_ffmpeg_pool[i].phy_addr[0])
			AW_MPI_SYS_MmzFree(g_ffmpeg_pool[i].phy_addr[0], g_ffmpeg_pool[i].vir_addr[0]);
		if (g_ffmpeg_pool[i].phy_addr[1])
			AW_MPI_SYS_MmzFree(g_ffmpeg_pool[i].phy_addr[1], g_ffmpeg_pool[i].vir_addr[1]);
	}
	pthread_mutex_destroy(&g_ffmpeg_pool_sync.mutex);
	pthread_cond_destroy(&g_ffmpeg_pool_sync.cond);
	memset(g_ffmpeg_pool, 0, sizeof(g_ffmpeg_pool));
	return -1;
}

static void ffmpeg_pool_destroy(void)
{
	for (int i = 0; i < FFMPEG_FRAME_POOL_CAP; i++) {
		if (g_ffmpeg_pool[i].phy_addr[0])
			AW_MPI_SYS_MmzFree(g_ffmpeg_pool[i].phy_addr[0], g_ffmpeg_pool[i].vir_addr[0]);
		if (g_ffmpeg_pool[i].phy_addr[1])
			AW_MPI_SYS_MmzFree(g_ffmpeg_pool[i].phy_addr[1], g_ffmpeg_pool[i].vir_addr[1]);
		memset(&g_ffmpeg_pool[i], 0, sizeof(g_ffmpeg_pool[i]));
	}
	pthread_mutex_destroy(&g_ffmpeg_pool_sync.mutex);
	pthread_cond_destroy(&g_ffmpeg_pool_sync.cond);
}

static VIDEO_FRAME_INFO_S *ffmpeg_pool_acquire(void)
{
	VIDEO_FRAME_INFO_S *ret = NULL;

	pthread_mutex_lock(&g_ffmpeg_pool_sync.mutex);
	while (g_ffmpeg_pool_running && !ret) {
		for (int i = 0; i < FFMPEG_FRAME_POOL_CAP; i++) {
			if (!g_ffmpeg_pool[i].in_use) {
				g_ffmpeg_pool[i].in_use = 1;
				ret = &g_ffmpeg_pool[i].frame;
				break;
			}
		}
		if (!ret)
			pthread_cond_wait(&g_ffmpeg_pool_sync.cond, &g_ffmpeg_pool_sync.mutex);
	}
	pthread_mutex_unlock(&g_ffmpeg_pool_sync.mutex);
	return ret;
}

static void ffmpeg_pool_release(VIDEO_FRAME_INFO_S *frame)
{
	if (!frame)
		return;

	pthread_mutex_lock(&g_ffmpeg_pool_sync.mutex);
	for (int i = 0; i < FFMPEG_FRAME_POOL_CAP; i++) {
		if (g_ffmpeg_pool[i].frame.VFrame.mPhyAddr[0] == frame->VFrame.mPhyAddr[0] &&
		    g_ffmpeg_pool[i].frame.VFrame.mPhyAddr[1] == frame->VFrame.mPhyAddr[1]) {
			g_ffmpeg_pool[i].in_use = 0;
			pthread_cond_signal(&g_ffmpeg_pool_sync.cond);
			break;
		}
	}
	pthread_mutex_unlock(&g_ffmpeg_pool_sync.mutex);
}

static int ffmpeg_frame_to_vo_frame(const carplay_ffmpeg_frame_t *src, VIDEO_FRAME_INFO_S *dst)
{
	int h;
	int w;
	int uv_h;
	unsigned char *dst_y;
	unsigned char *dst_vu;
	const unsigned char *src_y;
	const unsigned char *src_vu;

	if (!src || !dst || !src->data[0] || !src->data[1] || src->width <= 0 || src->height <= 0)
		return -1;

	w = src->width;
	h = src->height;
	uv_h = h / 2;
	dst_y = (unsigned char *)dst->VFrame.mpVirAddr[0];
	dst_vu = (unsigned char *)dst->VFrame.mpVirAddr[1];
	src_y = (const unsigned char *)src->data[0];
	src_vu = (const unsigned char *)src->data[1];

	dst->VFrame.mWidth = w;
	dst->VFrame.mHeight = h;
	dst->VFrame.mOffsetTop = 0;
	dst->VFrame.mOffsetBottom = h;
	dst->VFrame.mOffsetLeft = 0;
	dst->VFrame.mOffsetRight = w;

	if (src->linesize[0] == w) {
		memcpy(dst_y, src_y, (size_t)w * h);
	} else {
		for (int r = 0; r < h; r++)
			memcpy(dst_y + (size_t)r * w, src_y + (size_t)r * src->linesize[0], (size_t)w);
	}
	if (src->linesize[1] == w) {
		memcpy(dst_vu, src_vu, (size_t)w * uv_h);
	} else {
		for (int r = 0; r < uv_h; r++)
			memcpy(dst_vu + (size_t)r * w, src_vu + (size_t)r * src->linesize[1], (size_t)w);
	}

	AW_MPI_SYS_MmzFlushCache(dst->VFrame.mPhyAddr[0], dst->VFrame.mpVirAddr[0], w * h);
	AW_MPI_SYS_MmzFlushCache(dst->VFrame.mPhyAddr[1], dst->VFrame.mpVirAddr[1], w * uv_h);
	return 0;
}
#endif

static struct {
	int disp_x, disp_y, disp_width, disp_height;
	int session_width, session_height;
	int vo_dev;
	int vo_layer;
	int vo_chn;
#if !CP_USE_FFMPEG_DECODER
	int vdec_chn;
	unsigned int stream_buf_phy;
	void *stream_buf_vir;
	size_t stream_buf_size;
#endif
	int clock_chn;
	/* 2026-11-09：VO 资源归属标记。只回收本模块自己成功申请的资源，
	 * 避免 destroy 误关预览（别的模块）仍在使用的 dev/layer。 */
	int vo_dev_owned;
	int vo_layer_owned;
	int vo_chn_created;
	int clock_created;
	pthread_t decode_tid;
	pthread_t display_tid;
	volatile int running;
#if CP_USE_FFMPEG_DECODER
	carplay_ffmpeg_decoder_t *ffmpeg_dec;
#endif
	pthread_mutex_t rect_mutex;
	VIDEO_FRAME_INFO_S g2d_dst[3];
	int g2d_dst_allocated;
	int g2d_buf_idx;
	pthread_mutex_t g2d_use_mutex;
	pthread_cond_t  g2d_use_cond;
	int g2d_dst_in_use[3];
	volatile int got_idr;
} g_ctx;
static unsigned long long g_h264_seq = 0;
static unsigned long long g_decode_seq = 0;
static unsigned long long g_frame_seq = 0;
static unsigned long long g_queue_drop = 0;
static unsigned long long g_queue_evict_total = 0;
static unsigned long long g_queue_evict_key = 0;
static unsigned long long g_queue_push_nomem = 0;
static unsigned long long g_fq_drop = 0;
static unsigned long long g_disp_fq_skip = 0;
static long long g_last_vo_release_us = 0;
static long long g_last_touch_send_us = 0;

/* 触摸坐标映射使用的会话尺寸：create 写入、destroy 清零。
 * 这里用原子访问而不是 g_ctx.rect_mutex —— 该互斥量会在 destroy 末尾被
 * pthread_mutex_destroy，触摸线程若在销毁窗口内加锁属于未定义行为，
 * 之后加锁可能永久卡住。 */
static int g_touch_session_w = 0;
static int g_touch_session_h = 0;

static struct {
	long long last_print_us;
	unsigned long long dec_in;
	unsigned long long dec_out;
	unsigned long long dec_drop_bp;
	unsigned long long dec_drop_nonkey;
	unsigned long long dec_drop_touch;
	unsigned long long disp;
	unsigned long long fq_drop;
	unsigned long long h264_evict;
	unsigned long long h264_drop;
	unsigned long long send_fail;
	unsigned long long g2d_total_us;
	unsigned long long vo_total_us;
	unsigned long long disp_fq_skip;
	unsigned long long send_total_us;
	unsigned long long pool_wait_max_us;
	unsigned long long dec_no_frame;
	unsigned long long pkt_seen;
	unsigned long long pkt_in;
	unsigned long long pkt_bytes;
	unsigned long long vo_ok;
	unsigned long long vo_fail;
	unsigned int h264_qmax;
} g_pstat;

/* 2026-10-30：跟手性 / 出帧节奏统计。
 * 起因：现场日志里 vo_release_slow 212 条、touch_to_display 只能靠抽样，
 * 既刷屏又看不出分布。改为 20ms 一桶的直方图，每帧累计，只进 3 秒汇总行。
 * 桶 0..15 对应 0-19ms / 20-39ms / ... / >=300ms。
 * 2026-10-30：定位结束，整块仅在 CP_PERF_COMPILE=1 时编译。 */
#if CP_PERF_COMPILE
#define CPD_HIST_BUCKETS 16
#define CPD_HIST_STEP_MS 20
static unsigned int g_vo_gap_hist[CPD_HIST_BUCKETS];
static unsigned int g_vo_gap_n, g_vo_gap_max_ms, g_vo_gap_sum_ms;
static unsigned int g_touch_delta_hist[CPD_HIST_BUCKETS];
static unsigned int g_touch_delta_n, g_touch_delta_max_ms, g_touch_delta_sum_ms;
/* 2026-10-31 H4 诊断：解码输出（VDEC GetImage 成功入帧队列）的相邻间隔。
 * 与 vo_gap（屏幕出帧间隔）对照即可定位"60ms 底座"落在哪一段：
 *   · dec_gap 本身就成批（p50=0/p90=140）→ 瓶颈在解码器出帧（VE 侧）
 *   · dec_gap 均匀（≈40~60ms）而 vo_gap 成批 → 瓶颈在我们的帧队列/G2D/VO 送显
 * 采样点就是 fq_item_t.enqueue_us，不新增任何行为。 */
static unsigned int g_dec_gap_hist[CPD_HIST_BUCKETS];
static unsigned int g_dec_gap_n, g_dec_gap_max_ms, g_dec_gap_sum_ms;
static long long g_last_dec_out_us = 0;

static void cpd_hist_add(unsigned int *hist, unsigned int *n, unsigned int *max_ms,
                         unsigned int *sum_ms, long long us)
{
	int ms = (int)(us / 1000);
	int idx;
	if (ms < 0)
		ms = 0;
	idx = ms / CPD_HIST_STEP_MS;
	if (idx >= CPD_HIST_BUCKETS)
		idx = CPD_HIST_BUCKETS - 1;
	hist[idx]++;
	(*n)++;
	(*sum_ms) += (unsigned int)ms;
	if ((unsigned int)ms > *max_ms)
		*max_ms = (unsigned int)ms;
}

/* 返回第 pct 分位的桶下界(ms)；无样本返回 -1 */
static int cpd_hist_pct(const unsigned int *hist, int pct)
{
	int total = 0, acc = 0, i, target;
	for (i = 0; i < CPD_HIST_BUCKETS; i++)
		total += (int)hist[i];
	if (total == 0)
		return -1;
	target = total * pct / 100;
	if (target < 1)
		target = 1;
	acc = 0;
	for (i = 0; i < CPD_HIST_BUCKETS; i++) {
		acc += (int)hist[i];
		if (acc >= target)
			return i * CPD_HIST_STEP_MS;
	}
	return (CPD_HIST_BUCKETS - 1) * CPD_HIST_STEP_MS;
}

/* 1ms 分辨率直方图（2026-10-31 P0 取证）。
 * 原有 20ms 桶只能说明“落在哪个 20ms 区间”，无法区分 0-19ms 内的真实排队；
 * 这里对关键链路单独建桶，最大值仍记录实际 ms，不丢长尾。 */
#define CPD_FINE_BUCKETS 2048
static unsigned int g_pkt_gap_hist[CPD_FINE_BUCKETS];
static unsigned int g_pkt_gap_n, g_pkt_gap_max_ms;
static unsigned long long g_pkt_gap_sum_ms;
static unsigned int g_qage_hist[CPD_FINE_BUCKETS];
static unsigned int g_qage_n, g_qage_max_ms;
static unsigned long long g_qage_sum_ms;
static unsigned int g_out_lat_hist[CPD_FINE_BUCKETS];
static unsigned int g_out_lat_n, g_out_lat_max_ms;
static unsigned long long g_out_lat_sum_ms;
static unsigned int g_push_cost_hist[CPD_FINE_BUCKETS];
static unsigned int g_push_cost_n, g_push_cost_max_ms;
static unsigned long long g_push_cost_sum_ms;
static unsigned int g_send_cost_hist[CPD_FINE_BUCKETS];
static unsigned int g_send_cost_n, g_send_cost_max_ms;
static unsigned long long g_send_cost_sum_ms;
static unsigned int g_get_loop_hist[CPD_FINE_BUCKETS];
static unsigned int g_get_loop_n, g_get_loop_max_ms;
static unsigned long long g_get_loop_sum_ms;
static unsigned int g_final_lat_hist[CPD_FINE_BUCKETS];
static unsigned int g_final_lat_n, g_final_lat_max_ms;
static unsigned long long g_final_lat_sum_ms;
static long long g_last_pkt_arrival_us;

#define CPD_PHONE_TICK_CAP 1024
static unsigned long long g_phone_tick_samples[CPD_PHONE_TICK_CAP];
static unsigned int g_phone_tick_n;
static unsigned long long g_phone_tick_first, g_phone_tick_last;
static unsigned long long g_last_phone_tick;

#define CPD_PENDING_CAP 32
#define CPD_PENDING_MAX_AGE_US 1000000LL
typedef struct {
	unsigned long long src_seq;
	unsigned long long enq_seq;
	long long arrival_us;
	long long send_us;
} cpd_pending_pkt_t;
static struct {
	cpd_pending_pkt_t slot[CPD_PENDING_CAP];
	int head;
	int count;
} g_pending_q;
static unsigned int g_pending_extra;
static unsigned int g_pending_expired;
static unsigned int g_pending_overflow;

static int cpd_u64_cmp(const void *a, const void *b)
{
	unsigned long long va = *(const unsigned long long *)a;
	unsigned long long vb = *(const unsigned long long *)b;
	return (va > vb) - (va < vb);
}

static void cpd_phone_tick_add(unsigned long long tick)
{
	unsigned long long delta;
	if (tick == 0)
		return;
	if (g_phone_tick_first == 0)
		g_phone_tick_first = tick;
	g_phone_tick_last = tick;
	if (g_last_phone_tick > 0 && tick > g_last_phone_tick) {
		delta = tick - g_last_phone_tick;
		if (g_phone_tick_n < CPD_PHONE_TICK_CAP)
			g_phone_tick_samples[g_phone_tick_n++] = delta;
	}
	g_last_phone_tick = tick;
}

static void cpd_phone_tick_print(void)
{
	unsigned int n = g_phone_tick_n;
	unsigned long long p50 = 0, p90 = 0, p99 = 0;
	if (n > 0) {
		qsort(g_phone_tick_samples, n, sizeof(g_phone_tick_samples[0]), cpd_u64_cmp);
		p50 = g_phone_tick_samples[(n - 1) * 50 / 100];
		p90 = g_phone_tick_samples[(n - 1) * 90 / 100];
		p99 = g_phone_tick_samples[(n - 1) * 99 / 100];
	}
	printf("[carplay_phone] n=%u first_ticks=%llu last_ticks=%llu span_ticks=%llu "
	       "p50_delta_ticks=%llu p90_delta_ticks=%llu p99_delta_ticks=%llu\n",
	       n, g_phone_tick_first, g_phone_tick_last,
	       (g_phone_tick_last >= g_phone_tick_first)
	           ? (g_phone_tick_last - g_phone_tick_first) : 0ULL,
	       p50, p90, p99);
}

static void cpd_pending_prune(long long now_us)
{
	while (g_pending_q.count > 0) {
		cpd_pending_pkt_t *p = &g_pending_q.slot[g_pending_q.head];
		if (now_us - p->send_us <= CPD_PENDING_MAX_AGE_US)
			break;
		g_pending_q.head = (g_pending_q.head + 1) % CPD_PENDING_CAP;
		g_pending_q.count--;
		g_pending_expired++;
	}
}

static void cpd_pending_add(const h264_packet_t *pkt, long long send_us)
{
	cpd_pending_pkt_t *p;
	int idx;
	if (!pkt->has_slice)
		return;
	cpd_pending_prune(send_us);
	if (g_pending_q.count >= CPD_PENDING_CAP) {
		g_pending_q.head = (g_pending_q.head + 1) % CPD_PENDING_CAP;
		g_pending_q.count--;
		g_pending_overflow++;
	}
	idx = (g_pending_q.head + g_pending_q.count) % CPD_PENDING_CAP;
	p = &g_pending_q.slot[idx];
	p->src_seq = pkt->src_seq;
	p->enq_seq = pkt->enq_seq;
	p->arrival_us = pkt->arrival_us;
	p->send_us = send_us;
	g_pending_q.count++;
}

static int cpd_pending_take(long long now_us, long long *age_us,
                            unsigned long long *src_seq, unsigned long long *enq_seq)
{
	cpd_pending_pkt_t *p;
	cpd_pending_prune(now_us);
	if (g_pending_q.count == 0)
		return 0;
	p = &g_pending_q.slot[g_pending_q.head];
	*age_us = (p->arrival_us > 0) ? (now_us - p->arrival_us) : 0;
	*src_seq = p->src_seq;
	*enq_seq = p->enq_seq;
	g_pending_q.head = (g_pending_q.head + 1) % CPD_PENDING_CAP;
	g_pending_q.count--;
	return 1;
}

static void cpd_pending_reset_all(void)
{
	memset(&g_pending_q, 0, sizeof(g_pending_q));
	g_pending_extra = 0;
	g_pending_expired = 0;
	g_pending_overflow = 0;
}

static void cpd_fine_add(unsigned int *hist, unsigned int *n, unsigned int *max_ms,
                         unsigned long long *sum_ms, long long us)
{
	unsigned int ms;
	unsigned int idx;
	if (us < 0)
		us = 0;
	ms = (unsigned int)(us / 1000);
	idx = ms;
	if (idx >= CPD_FINE_BUCKETS)
		idx = CPD_FINE_BUCKETS - 1;
	hist[idx]++;
	(*n)++;
	*sum_ms += ms;
	if (ms > *max_ms)
		*max_ms = ms;
}

/* 返回 1ms 桶下界（ms）；无样本返回 -1 */
static int cpd_fine_pct(const unsigned int *hist, unsigned int n, int pct)
{
	unsigned int target, acc = 0;
	int i;
	if (n == 0)
		return -1;
	target = (n * (unsigned int)pct + 99U) / 100U;
	if (target == 0)
		target = 1;
	for (i = 0; i < CPD_FINE_BUCKETS; i++) {
		acc += hist[i];
		if (acc >= target)
			return i;
	}
	return CPD_FINE_BUCKETS - 1;
}

static void cpd_fine_reset_all(void)
{
	memset(g_pkt_gap_hist, 0, sizeof(g_pkt_gap_hist));
	memset(g_qage_hist, 0, sizeof(g_qage_hist));
	memset(g_out_lat_hist, 0, sizeof(g_out_lat_hist));
	memset(g_push_cost_hist, 0, sizeof(g_push_cost_hist));
	memset(g_send_cost_hist, 0, sizeof(g_send_cost_hist));
	memset(g_get_loop_hist, 0, sizeof(g_get_loop_hist));
	memset(g_final_lat_hist, 0, sizeof(g_final_lat_hist));
	memset(g_phone_tick_samples, 0, sizeof(g_phone_tick_samples));
	g_pkt_gap_n = g_pkt_gap_max_ms = 0;
	g_qage_n = g_qage_max_ms = 0;
	g_out_lat_n = g_out_lat_max_ms = 0;
	g_push_cost_n = g_push_cost_max_ms = 0;
	g_send_cost_n = g_send_cost_max_ms = 0;
	g_get_loop_n = g_get_loop_max_ms = 0;
	g_final_lat_n = g_final_lat_max_ms = 0;
	g_phone_tick_n = 0;
	g_phone_tick_first = g_phone_tick_last = g_last_phone_tick = 0;
	g_pending_extra = 0;
	g_pending_expired = 0;
	g_pending_overflow = 0;
	g_pkt_gap_sum_ms = 0;
	g_qage_sum_ms = 0;
	g_out_lat_sum_ms = 0;
	g_push_cost_sum_ms = 0;
	g_send_cost_sum_ms = 0;
	g_get_loop_sum_ms = 0;
	g_final_lat_sum_ms = 0;
	g_last_pkt_arrival_us = 0;
}

static void cpd_fine_print_metric(const char *name, const unsigned int *hist,
                                  unsigned int n, unsigned int max_ms,
                                  unsigned long long sum_ms)
{
	unsigned long long avg_ms = n > 0 ? sum_ms / n : 0;
	printf("[carplay_perf_flow] metric=%s n=%u avg_ms=%llu p50_ms=%d p90_ms=%d p99_ms=%d max_ms=%u\n",
	       name, n, avg_ms, cpd_fine_pct(hist, n, 50), cpd_fine_pct(hist, n, 90),
	       cpd_fine_pct(hist, n, 99), max_ms);
}
#endif /* CP_PERF_COMPILE */

static long long cp_now_us(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000000LL + (long long)tv.tv_usec;
}

#if CP_PERF_COMPILE
static long long cp_tid(void)
{
	return (long long)syscall(SYS_gettid);
}
#endif

static int cpd_touch_recently_active(void)
{
	long long now = cp_now_us();
	long long dt = now - g_last_touch_send_us;
	return (dt >= 0 && dt <= 180000) ? 1 : 0;
}

static long long cpd_max_frame_age_us(void)
{
	return cpd_touch_recently_active() ? MAX_FRAME_AGE_US_TOUCH : MAX_FRAME_AGE_US_NORMAL;
}

static void cpd_perf_maybe_print(void)
{
#if CP_PERF_COMPILE
	long long now = cp_now_us();
	if (g_pstat.last_print_us == 0) {
		g_pstat.last_print_us = now;
		return;
	}
	long long elapsed = now - g_pstat.last_print_us;
	if (elapsed < CPD_PERF_PERIOD_US)
		return;
	unsigned long long g2d_avg = g_pstat.disp > 0 ? g_pstat.g2d_total_us / g_pstat.disp : 0;
	unsigned long long vo_avg = g_pstat.disp > 0 ? g_pstat.vo_total_us / g_pstat.disp : 0;
	unsigned long long send_avg = g_pstat.dec_in > 0 ? g_pstat.send_total_us / g_pstat.dec_in : 0;
	unsigned long long vo_gap_avg = g_vo_gap_n > 0 ? g_vo_gap_sum_ms / g_vo_gap_n : 0;
	unsigned long long td_avg = g_touch_delta_n > 0 ? g_touch_delta_sum_ms / g_touch_delta_n : 0;
	int vo_p50 = cpd_hist_pct(g_vo_gap_hist, 50);
	int vo_p90 = cpd_hist_pct(g_vo_gap_hist, 90);
	int td_p50 = cpd_hist_pct(g_touch_delta_hist, 50);
	int td_p90 = cpd_hist_pct(g_touch_delta_hist, 90);
	unsigned long long dec_avg = g_dec_gap_n > 0 ? g_dec_gap_sum_ms / g_dec_gap_n : 0;
	int dec_p50 = cpd_hist_pct(g_dec_gap_hist, 50);
	int dec_p90 = cpd_hist_pct(g_dec_gap_hist, 90);
	printf("[carplay_perf] period=%lldms dec_in=%llu dec_out=%llu dec_no_frame=%llu dec_drop_bp=%llu dec_drop_nonkey=%llu dec_drop_touch=%llu disp=%llu fq_drop=%llu fq_skip=%llu h264_evict=%llu h264_drop=%llu send_fail=%llu send_avg_us=%llu g2d_avg_us=%llu vo_avg_us=%llu pool_wait_max_us=%llu "
	       "vo_gap_n=%u vo_gap_avg_ms=%llu vo_gap_p50_ms=%d vo_gap_p90_ms=%d vo_gap_max_ms=%u "
	       "touch_n=%u touch_avg_ms=%llu touch_p50_ms=%d touch_p90_ms=%d touch_max_ms=%u "
	       "dec_gap_n=%u dec_gap_avg_ms=%llu dec_gap_p50_ms=%d dec_gap_p90_ms=%d dec_gap_max_ms=%u\n",
	       elapsed / 1000LL,
	       g_pstat.dec_in, g_pstat.dec_out, g_pstat.dec_no_frame, g_pstat.dec_drop_bp, g_pstat.dec_drop_nonkey, g_pstat.dec_drop_touch, g_pstat.disp,
	       g_pstat.fq_drop, g_pstat.disp_fq_skip,
	       g_pstat.h264_evict, g_pstat.h264_drop, g_pstat.send_fail,
	       send_avg, g2d_avg, vo_avg, g_pstat.pool_wait_max_us,
	       g_vo_gap_n, vo_gap_avg, vo_p50, vo_p90, g_vo_gap_max_ms,
	       g_touch_delta_n, td_avg, td_p50, td_p90, g_touch_delta_max_ms,
	       g_dec_gap_n, dec_avg, dec_p50, dec_p90, g_dec_gap_max_ms);
	unsigned long long pkt_pps = elapsed > 0
		? g_pstat.pkt_in * 1000000ULL / (unsigned long long)elapsed : 0;
	unsigned long long disp_fps = elapsed > 0
		? g_pstat.disp * 1000000ULL / (unsigned long long)elapsed : 0;
	cpd_pending_prune(now);
	printf("[carplay_perf2] period=%lldms pkt_seen=%llu pkt_in=%llu pkt_pps=%llu pkt_bytes=%llu h264_qmax=%u "
	       "vo_ok=%llu vo_fail=%llu disp_attempts=%llu disp_fps=%llu "
	       "final_extra=%u pending_expired=%u pending_overflow=%u pending_depth=%d\n",
	       elapsed / 1000LL, g_pstat.pkt_seen, g_pstat.pkt_in, pkt_pps, g_pstat.pkt_bytes,
	       g_pstat.h264_qmax, g_pstat.vo_ok, g_pstat.vo_fail, g_pstat.disp, disp_fps,
	       g_pending_extra, g_pending_expired, g_pending_overflow, g_pending_q.count);
	cpd_fine_print_metric("pkt_gap", g_pkt_gap_hist, g_pkt_gap_n,
	                      g_pkt_gap_max_ms, g_pkt_gap_sum_ms);
	cpd_fine_print_metric("queue_age", g_qage_hist, g_qage_n,
	                      g_qage_max_ms, g_qage_sum_ms);
	cpd_fine_print_metric("arrival_to_same_call_output", g_out_lat_hist, g_out_lat_n,
	                      g_out_lat_max_ms, g_out_lat_sum_ms);
	cpd_fine_print_metric("arrival_to_final_output", g_final_lat_hist, g_final_lat_n,
	                      g_final_lat_max_ms, g_final_lat_sum_ms);
	cpd_fine_print_metric("push_cost", g_push_cost_hist, g_push_cost_n,
	                      g_push_cost_max_ms, g_push_cost_sum_ms);
	cpd_fine_print_metric("send_cost", g_send_cost_hist, g_send_cost_n,
	                      g_send_cost_max_ms, g_send_cost_sum_ms);
	cpd_fine_print_metric("get_loop", g_get_loop_hist, g_get_loop_n,
	                      g_get_loop_max_ms, g_get_loop_sum_ms);
	cpd_phone_tick_print();
	memset(&g_pstat, 0, sizeof(g_pstat));
	memset(g_vo_gap_hist, 0, sizeof(g_vo_gap_hist));
	memset(g_touch_delta_hist, 0, sizeof(g_touch_delta_hist));
	memset(g_dec_gap_hist, 0, sizeof(g_dec_gap_hist));
	g_vo_gap_n = g_vo_gap_max_ms = g_vo_gap_sum_ms = 0;
	g_touch_delta_n = g_touch_delta_max_ms = g_touch_delta_sum_ms = 0;
	g_dec_gap_n = g_dec_gap_max_ms = g_dec_gap_sum_ms = 0;
	cpd_fine_reset_all();
	g_pstat.last_print_us = now;
#endif
}

static int cpd_env_int(const char *key, int def)
{
	const char *s = getenv(key);
	if (!s || s[0] == '\0')
		return def;
	return atoi(s);
}

static int cpd_env_opt_int(const char *key, int *out)
{
	const char *s = getenv(key);
	if (!s || s[0] == '\0')
		return 0;
	*out = atoi(s);
	return 1;
}

/* 2026-10-31 固化：VDEC 有界等待不再依赖 CP_PERF_COMPILE。
 * 关闭性能探针的正式包也必须保留该策略，否则会静默退回 0ms 非阻塞轮询。
 * 0 仍可由环境变量显式覆盖，便于回退和再 A/B。 */
#define CPD_VDEC_GET_TIMEOUT_DEFAULT_MS 50
static int g_vdec_get_timeout_ms = -1;

static int cpd_vdec_get_timeout_ms(void)
{
	if (g_vdec_get_timeout_ms < 0) {
		int v = cpd_env_int("ZLINK_VDEC_GET_TIMEOUT_MS",
		                    CPD_VDEC_GET_TIMEOUT_DEFAULT_MS);
		if (v < 0)
			v = 0;
		if (v > 100)
			v = 100;
		g_vdec_get_timeout_ms = v;
		printf("[carplay_display] cfg vdec_get_timeout_ms=%d (default=%d)\n",
		       v, CPD_VDEC_GET_TIMEOUT_DEFAULT_MS);
	}
	return g_vdec_get_timeout_ms;
}
#define CPD_VDEC_GET_TIMEOUT_MS() cpd_vdec_get_timeout_ms()

static int cpd_guess_session_fps(void)
{
	int fps = cpd_env_int("ZLINK_SESSION_FPS", 20);
	if (fps < 15 || fps > 30)
		fps = 20;
	return fps;
}

static const char *h264_nal_kind_str(h264_nal_kind_t kind)
{
	switch (kind) {
	case H264_NAL_SPS:
		return "sps";
	case H264_NAL_PPS:
		return "pps";
	case H264_NAL_IDR:
		return "idr";
	case H264_NAL_NON_KEY:
		return "non_key";
	default:
		return "other";
	}
}

static int h264_nal_is_key_related(h264_nal_kind_t kind)
{
	return kind == H264_NAL_SPS || kind == H264_NAL_PPS || kind == H264_NAL_IDR;
}

static int h264_nal_is_evict_preferred(h264_nal_kind_t kind)
{
	return kind == H264_NAL_NON_KEY || kind == H264_NAL_OTHER;
}

static h264_nal_kind_t h264_classify_packet(const char *data, int len)
{
	const unsigned char *d = (const unsigned char *)data;
	h264_nal_kind_t best = H264_NAL_OTHER;

	for (int i = 0; i + 4 < len; i++) {
		if (d[i] != 0 || d[i + 1] != 0)
			continue;
		if (d[i + 2] != 1 && !(d[i + 2] == 0 && d[i + 3] == 1))
			continue;

		int nal_off = (d[i + 2] == 1) ? i + 3 : i + 4;
		if (nal_off >= len)
			continue;

		switch (d[nal_off] & 0x1F) {
		case 7:
			return H264_NAL_SPS;
		case 8:
			if (best < H264_NAL_PPS)
				best = H264_NAL_PPS;
			break;
		case 5:
			if (best < H264_NAL_IDR)
				best = H264_NAL_IDR;
			break;
		case 1:
		case 2:
		case 3:
		case 4:
			if (best < H264_NAL_NON_KEY)
				best = H264_NAL_NON_KEY;
			break;
		default:
			break;
		}
	}

	return best;
}

#if CP_PERF_COMPILE
/* 与 h264_classify_packet 分开：一个包可能同时含 SPS/PPS 和 IDR，
 * classify 会优先返回 SPS，但这样的包仍会产生一帧，最终输出映射必须识别 VCL。 */
static int h264_packet_has_slice(const char *data, int len)
{
	const unsigned char *d = (const unsigned char *)data;
	for (int i = 0; i + 4 < len; i++) {
		if (d[i] != 0 || d[i + 1] != 0)
			continue;
		if (d[i + 2] != 1 && !(d[i + 2] == 0 && d[i + 3] == 1))
			continue;
		int nal_off = (d[i + 2] == 1) ? i + 3 : i + 4;
		if (nal_off >= len)
			continue;
		unsigned int nal_type = d[nal_off] & 0x1FU;
		if (nal_type >= 1U && nal_type <= 5U)
			return 1;
	}
	return 0;
}
#endif

/* ViewArea 切档后手机重发 SPS/PPS。普通 IDR 也可以来自上一档，
 * 不能单独确认布局变化。未等到参数集时只重请求，禁止超时显示旧缓存。 */
static int h264_packet_has_key_param(const char *data, int len)
{
	const unsigned char *d = (const unsigned char *)data;
	for (int i = 0; i + 4 < len; i++) {
		if (d[i] != 0 || d[i + 1] != 0)
			continue;
		if (d[i + 2] != 1 && !(d[i + 2] == 0 && d[i + 3] == 1))
			continue;
		int nal_off = (d[i + 2] == 1) ? i + 3 : i + 4;
		if (nal_off >= len)
			continue;
		unsigned int nal_type = d[nal_off] & 0x1FU;
		if (nal_type == 7U || nal_type == 8U)
			return 1;
	}
	return 0;
}

/* 连续出帧保留四帧过渡窗口，停帧时允许显示已渲染的新帧。 */
#define CP_SWITCH_AFTER_KEY_FRAMES 4
#define CP_SWITCH_AFTER_KEY_TIMEOUT_MS 500
static long long g_switch_key_us;
static int g_frames_after_key;

#define CPD_LOG(stage, fmt, ...) \
	do { \
		if (CPD_PERF_ENABLED()) { \
			printf("[cp_perf] ts_us=%lld tid=%lld stage=%s sid=%u " fmt "\n", \
			       cp_now_us(), cp_tid(), stage, CPD_PERF_SESSION_ID(), ##__VA_ARGS__); \
		} \
	} while (0)

#define VO_LAYER_DEFAULT  0
#define VO_CHN_DEFAULT     0
#define VDEC_CHN_DEFAULT   0
#define CLOCK_CHN_DEFAULT  0

#ifndef AWALIGN
#define AWALIGN(x, a)  ((a) * (((x) + (a) - 1) / (a)))
#endif

/* ============ H264 包缓冲池（2026-10-30） ============
 * 背景（8.txt 实测，录像中 vs 停录像）：
 *   queue_push 的 malloc+memcpy 中位 669us vs 360us、P90 8363us vs 977us。
 *   而 pps 两边完全相同（16.7），说明不是收包问题，是 push 里的 malloc 在录像时
 *   被拖慢 —— malloc 位于 g_queue.mutex 持锁区内（:707-727），musl 的 malloc 又有
 *   全局锁，与 MUX/AI/日志线程的分配互相竞争。
 * 做法：首次使用时分配一块连续内存切成 H264_BUF_POOL_NUM 个 128KB 块，push 时从
 *   空闲块取（无 malloc），消费完归还。超过块大小或池耗尽时回退 malloc，行为与原来一致。
 * 释放判定用地址范围：落在池区间内 → 归还位图；否则 → free()。因此调用方不需要
 *   记录来源，h264_packet_t 结构也不用改。
 * 生命周期：池只在首次 queue_init 分配，进程内常驻、不释放。
 *   原因：carplay_display_destroy() 里 queue_fini() 在 pthread_join 之前执行，
 *   若在 fini 里 free 池，join 中的 decode 线程仍在用块 ⇒ UAF。
 * 锁顺序：g_queue.mutex → g_buf_mutex（只有 push 一处嵌套，无反向获取）。 */
#define H264_BUF_BLOCK_SIZE (128 * 1024)
#define H264_BUF_POOL_NUM   32
static char *g_buf_pool = NULL;
static unsigned char g_buf_in_use[H264_BUF_POOL_NUM];
static pthread_mutex_t g_buf_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_buf_pool_exhaust = 0;      /* 池满回退 malloc 次数 */
static unsigned long long g_buf_malloc_fallback = 0;   /* 包过大/池未建回退次数 */

static int buf_pool_init(void)
{
	if (g_buf_pool)
		return 0;
	g_buf_pool = (char *)malloc((size_t)H264_BUF_POOL_NUM * H264_BUF_BLOCK_SIZE);
	if (!g_buf_pool) {
		printf("[carplay_display] buf pool alloc failed, fallback to malloc\n");
		return -1;
	}
	memset(g_buf_in_use, 0, sizeof(g_buf_in_use));
	return 0;
}

static char *buf_alloc(int len)
{
	if (len > 0 && len <= H264_BUF_BLOCK_SIZE && g_buf_pool) {
		pthread_mutex_lock(&g_buf_mutex);
		for (int i = 0; i < H264_BUF_POOL_NUM; i++) {
			if (!g_buf_in_use[i]) {
				g_buf_in_use[i] = 1;
				pthread_mutex_unlock(&g_buf_mutex);
				return g_buf_pool + (size_t)i * H264_BUF_BLOCK_SIZE;
			}
		}
		g_buf_pool_exhaust++;
		pthread_mutex_unlock(&g_buf_mutex);
	}
	g_buf_malloc_fallback++;
	return (char *)malloc((size_t)len);
}

static void buf_free(char *p)
{
	if (!p)
		return;
	if (g_buf_pool) {
		unsigned long a = (unsigned long)p;
		unsigned long base = (unsigned long)g_buf_pool;
		unsigned long total = (unsigned long)H264_BUF_POOL_NUM * H264_BUF_BLOCK_SIZE;
		if (a >= base && a < base + total) {
			unsigned long idx = (a - base) / H264_BUF_BLOCK_SIZE;
			pthread_mutex_lock(&g_buf_mutex);
			g_buf_in_use[idx] = 0;
			pthread_mutex_unlock(&g_buf_mutex);
			return;
		}
	}
	free(p);
}

static void queue_init(void)
{
	buf_pool_init();
	pthread_mutex_init(&g_queue.mutex, NULL);
	pthread_cond_init(&g_queue.cond, NULL);
	g_queue.head = g_queue.tail = g_queue.count = 0;
	g_queue.shutdown = 0;
#if CP_PERF_COMPILE
	/* 每次投屏重建都清空全部统计：上一会话的最后一帧/最后一次 VO 释放不能
	 * 混入新会话第一个间隔，否则首样本会出现几百 ms ~ 几秒的假长尾。 */
	g_last_dec_out_us = 0;
	g_last_vo_release_us = 0;
	g_last_touch_send_us = 0;
	cpd_fine_reset_all();
	cpd_pending_reset_all();
#endif
	/* 队列就绪即可接收：create 期间手机可能已开始推流，
	 * 此处放开入队可避免首帧 IDR 落在 create 窗口内被丢弃 */
	__atomic_store_n(&g_queue.inited, 1, __ATOMIC_RELEASE);
}

static void queue_fini(void)
{
	/* 先停止接收，此后 carplay_display_feed_h264() 直接丢弃 */
	__atomic_store_n(&g_queue.inited, 0, __ATOMIC_RELEASE);
	pthread_mutex_lock(&g_queue.mutex);
	for (int i = 0; i < H264_QUEUE_CAP; i++) {
		if (g_queue.slot[i].data) {
			buf_free(g_queue.slot[i].data);
			g_queue.slot[i].data = NULL;
		}
	}
	g_queue.count = 0;
	g_queue.shutdown = 1;
	pthread_cond_broadcast(&g_queue.cond);
	pthread_mutex_unlock(&g_queue.mutex);
}

static void queue_destroy(void)
{
	pthread_mutex_destroy(&g_queue.mutex);
	pthread_cond_destroy(&g_queue.cond);
}

static int queue_evict_old_packets_locked(int target_free, h264_nal_kind_t incoming_kind, int incoming_len)
{
	h264_packet_t kept[H264_QUEUE_CAP];
	unsigned char evict[H264_QUEUE_CAP];
	int logical_count = g_queue.count;
	int evicted = 0;
	int evicted_key = 0;
	int kept_count = 0;

	if (logical_count <= 0 || target_free <= 0)
		return 0;

	memset(evict, 0, sizeof(evict));

	for (int i = 0; i < logical_count && evicted < target_free; i++) {
		int idx = (g_queue.head + i) % H264_QUEUE_CAP;
		if (h264_nal_is_evict_preferred(g_queue.slot[idx].kind)) {
			evict[i] = 1;
			evicted++;
		}
	}

	for (int i = 0; i < logical_count && evicted < target_free; i++) {
		if (evict[i])
			continue;
		evict[i] = 1;
		evicted++;
	}

	for (int i = 0; i < logical_count; i++) {
		int idx = (g_queue.head + i) % H264_QUEUE_CAP;
		h264_packet_t pkt = g_queue.slot[idx];

		if (evict[i]) {
			if (h264_nal_is_key_related(pkt.kind))
				evicted_key++;
			buf_free(pkt.data);
		} else {
			kept[kept_count++] = pkt;
		}
	}

	memset(g_queue.slot, 0, sizeof(g_queue.slot));
	for (int i = 0; i < kept_count; i++)
		g_queue.slot[i] = kept[i];

	g_queue.head = 0;
	g_queue.count = kept_count;
	g_queue.tail = kept_count % H264_QUEUE_CAP;
	g_queue_evict_total += (unsigned long long)evicted;
	g_queue_evict_key += (unsigned long long)evicted_key;
	g_pstat.h264_evict += (unsigned long long)evicted;

	if (evicted_key > 0) {
		g_ctx.got_idr = 0;
		printf("[carplay_display] h264_evict_key_warn evicted=%d key=%d depth=%d incoming=%s total_key=%llu\n",
		       evicted, evicted_key, g_queue.count, h264_nal_kind_str(incoming_kind), g_queue_evict_key);
	}
	CPD_LOG("h264_queue_evict", "evicted=%d key=%d depth=%d incoming_kind=%s total_evicted=%llu total_key=%llu",
	        evicted, evicted_key, g_queue.count, h264_nal_kind_str(incoming_kind),
	        g_queue_evict_total, g_queue_evict_key);
	return evicted;
}

static int queue_push_stamped(const char *data, int len,
                              unsigned long long src_seq, long long arrival_us,
                              unsigned long long phone_ticks)
{
	long long t0 = cp_now_us();
	h264_nal_kind_t kind;
	unsigned long long enq_seq;
	long long enqueue_us;
	unsigned char has_slice;

	if (len <= 0 || len > H264_PACKET_MAX)
		return -1;
	if (arrival_us <= 0)
		arrival_us = t0;

#if CP_PERF_COMPILE
	/* 收包间隔在回调线程按“回调入口时刻”统计，不把队列锁和拷贝算进来。 */
	g_pstat.pkt_seen++;
	cpd_phone_tick_add(phone_ticks);
	if (g_last_pkt_arrival_us > 0)
		cpd_fine_add(g_pkt_gap_hist, &g_pkt_gap_n, &g_pkt_gap_max_ms,
		             &g_pkt_gap_sum_ms, arrival_us - g_last_pkt_arrival_us);
	g_last_pkt_arrival_us = arrival_us;
#endif

	kind = h264_classify_packet(data, len);
#if CP_PERF_COMPILE
	has_slice = (unsigned char)h264_packet_has_slice(data, len);
#else
	has_slice = 0;
#endif
	int has_key = h264_packet_has_key_param(data, len);
	pthread_mutex_lock(&g_queue.mutex);
	if (g_queue.shutdown) {
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	if (g_queue.count >= H264_QUEUE_CAP) {
		queue_evict_old_packets_locked(H264_QUEUE_EVICT_BATCH, kind, len);
		if (g_queue.count >= H264_QUEUE_CAP) {
			g_queue_drop++;
			g_pstat.h264_drop++;
			CPD_LOG("h264_queue_drop", "src_seq=%llu q_count=%d len=%d kind=%s total_drop=%llu",
			        src_seq, g_queue.count, len, h264_nal_kind_str(kind), g_queue_drop);
			pthread_mutex_unlock(&g_queue.mutex);
			return -1;
		}
	}
	/* 优先从预分配池取块（无 malloc），超过块大小或池耗尽时回退 malloc。
	 * 见文件上方 buf_pool_init() 的说明。 */
	char *copy = buf_alloc(len);
	if (!copy) {
		g_queue_push_nomem++;
		g_queue_drop++;
		g_pstat.h264_drop++;
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	memcpy(copy, data, (size_t)len);
	enqueue_us = cp_now_us();
	enq_seq = g_h264_seq + 1;
	g_queue.slot[g_queue.tail].data = copy;
	g_queue.slot[g_queue.tail].len  = len;
	g_queue.slot[g_queue.tail].kind = kind;
	g_queue.slot[g_queue.tail].src_seq = src_seq;
	g_queue.slot[g_queue.tail].enq_seq = enq_seq;
	g_queue.slot[g_queue.tail].arrival_us = arrival_us;
	g_queue.slot[g_queue.tail].enqueue_us = enqueue_us;
	g_queue.slot[g_queue.tail].phone_ticks = phone_ticks;
	g_queue.slot[g_queue.tail].has_slice = has_slice;
	/* 切档显示判据：记住最近一次“SPS/PPS”包的入队时刻
	 * （与 g_switch_us 同为 cp_now_us 时基）。切档后手机不发 I 帧但会重发 SPS/PPS。 */
	if (has_key)
		__atomic_store_n(&g_last_key_us, enqueue_us, __ATOMIC_RELEASE);
	g_queue.tail = (g_queue.tail + 1) % H264_QUEUE_CAP;
	g_queue.count++;
	g_h264_seq++;
	g_pstat.pkt_in++;
	g_pstat.pkt_bytes += (unsigned long long)len;
	if ((unsigned int)g_queue.count > g_pstat.h264_qmax)
		g_pstat.h264_qmax = (unsigned int)g_queue.count;
#if CP_PERF_COMPILE
	cpd_fine_add(g_push_cost_hist, &g_push_cost_n, &g_push_cost_max_ms,
	             &g_push_cost_sum_ms, cp_now_us() - t0);
#endif
	if ((g_h264_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
		CPD_LOG("h264_queue_push",
		        "src_seq=%llu enq_seq=%llu q_count=%d len=%d kind=%s has_slice=%d "
		        "arrival_us=%lld enqueue_us=%lld phone_ticks=%llu cost_us=%lld",
		        src_seq, enq_seq, g_queue.count, len, h264_nal_kind_str(kind), has_slice,
		        arrival_us, enqueue_us, phone_ticks, cp_now_us() - t0);
	}
	pthread_cond_signal(&g_queue.cond);
	pthread_mutex_unlock(&g_queue.mutex);
	/* 2026-12-03 探针（锁外打印，SPS/PPS 低频）：
	 * 确认“切档后手机重发参数集的时刻”。since_switch>=0 表示该包晚于最近一次切档；
	 * -1 表示最近还没切过档（或切档前收到）。
	 * 注：FAE 确认切档后不发 I 帧，实际能等到的就是 SPS/PPS。 */
	if (has_key) {
		long long sw_us = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
		printf("[bsd_split] key packet (kind=%s, since_switch=%lldms)\n",
		       h264_nal_kind_str(kind),
		       sw_us > 0 ? (enqueue_us - sw_us) / 1000 : -1LL);
	}
	return 0;
}

static int queue_pop(h264_packet_t *out)
{
	long long wait_start = cp_now_us();
	pthread_mutex_lock(&g_queue.mutex);
	while (g_queue.count == 0 && !g_queue.shutdown)
		pthread_cond_wait(&g_queue.cond, &g_queue.mutex);
	if (g_queue.shutdown && g_queue.count == 0) {
		pthread_mutex_unlock(&g_queue.mutex);
		return -1;
	}
	*out = g_queue.slot[g_queue.head];
	g_queue.slot[g_queue.head].data = NULL;
	g_queue.head = (g_queue.head + 1) % H264_QUEUE_CAP;
	g_queue.count--;
	long long pop_us = cp_now_us();
	long long qage_us = (out->enqueue_us > 0) ? (pop_us - out->enqueue_us) : 0;
#if CP_PERF_COMPILE
	if (out->enqueue_us > 0)
		cpd_fine_add(g_qage_hist, &g_qage_n, &g_qage_max_ms, &g_qage_sum_ms, qage_us);
	if (qage_us > 500000LL) {
		CPD_LOG("h264_queue_age_stall",
		        "src_seq=%llu enq_seq=%llu qage_us=%lld q_count=%d wait_us=%lld",
		        out->src_seq, out->enq_seq, qage_us, g_queue.count, pop_us - wait_start);
	}
#endif
	if ((g_decode_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
		CPD_LOG("h264_queue_pop",
		        "src_seq=%llu enq_seq=%llu q_count=%d wait_us=%lld qage_us=%lld arrival_us=%lld enqueue_us=%lld",
		        out->src_seq, out->enq_seq, g_queue.count, pop_us - wait_start,
		        qage_us, out->arrival_us, out->enqueue_us);
	}
	pthread_mutex_unlock(&g_queue.mutex);
	return 0;
}

static int queue_count_get(void)
{
	int count;
	pthread_mutex_lock(&g_queue.mutex);
	count = g_queue.count;
	pthread_mutex_unlock(&g_queue.mutex);
	return count;
}

static void decoder_release_frame(VIDEO_FRAME_INFO_S *frame)
{
#if CP_USE_FFMPEG_DECODER
	ffmpeg_pool_release(frame);
#else
	AW_MPI_VDEC_ReleaseImage(g_ctx.vdec_chn, frame);
#endif
}

static int g2d_alloc_one(VIDEO_FRAME_INFO_S *dst, int aligned_w, int aligned_h, PIXEL_FORMAT_E pix_fmt)
{
	int y_size = aligned_w * aligned_h;
	int uv_size = aligned_w * aligned_h / 2;
	ERRORTYPE ret;

	memset(dst, 0, sizeof(*dst));
	dst->VFrame.mWidth = aligned_w;
	dst->VFrame.mHeight = aligned_h;
	dst->VFrame.mPixelFormat = pix_fmt;

	ret = AW_MPI_SYS_MmzAlloc_Cached(&dst->VFrame.mPhyAddr[0], &dst->VFrame.mpVirAddr[0], y_size);
	if (ret != SUCCESS)
		return -1;
	ret = AW_MPI_SYS_MmzAlloc_Cached(&dst->VFrame.mPhyAddr[1], &dst->VFrame.mpVirAddr[1], uv_size);
	if (ret != SUCCESS) {
		AW_MPI_SYS_MmzFree(dst->VFrame.mPhyAddr[0], dst->VFrame.mpVirAddr[0]);
		return -1;
	}
	dst->VFrame.mOffsetTop = 0;
	dst->VFrame.mOffsetBottom = aligned_h;
	dst->VFrame.mOffsetLeft = 0;
	dst->VFrame.mOffsetRight = aligned_w;
	return 0;
}

static void g2d_free_one(VIDEO_FRAME_INFO_S *dst);

static int g2d_alloc_dst(int dst_w, int dst_h, PIXEL_FORMAT_E pix_fmt)
{
	if (g_ctx.g2d_dst_allocated)
		return 0;

	int aligned_w = AWALIGN(dst_w, 16);
	int aligned_h = AWALIGN(dst_h, 16);

	for (int i = 0; i < 3; i++) {
		if (g2d_alloc_one(&g_ctx.g2d_dst[i], aligned_w, aligned_h, pix_fmt) != 0) {
			printf("[carplay_display] G2D dst buf%d alloc failed\n", i);
			for (int j = 0; j < i; j++)
				g2d_free_one(&g_ctx.g2d_dst[j]);
			return -1;
		}
	}

	g_ctx.g2d_buf_idx = 0;
	g_ctx.g2d_dst_allocated = 1;
	printf("[carplay_display] G2D triple-buffer allocated %dx%d\n", aligned_w, aligned_h);
	return 0;
}

static void g2d_free_one(VIDEO_FRAME_INFO_S *dst)
{
	if (dst->VFrame.mPhyAddr[0])
		AW_MPI_SYS_MmzFree(dst->VFrame.mPhyAddr[0], dst->VFrame.mpVirAddr[0]);
	if (dst->VFrame.mPhyAddr[1])
		AW_MPI_SYS_MmzFree(dst->VFrame.mPhyAddr[1], dst->VFrame.mpVirAddr[1]);
	memset(dst, 0, sizeof(*dst));
}

static void g2d_free_dst(void)
{
	if (!g_ctx.g2d_dst_allocated)
		return;
	for (int i = 0; i < 3; i++)
		g2d_free_one(&g_ctx.g2d_dst[i]);
	g_ctx.g2d_dst_allocated = 0;
}


/* G2D 直通搬帧：rot 传 G2D_ROT_270（投屏旋转）或 G2D_ROT_0（1:1 拷贝）。 */
static int g2d_blt_frame(VIDEO_FRAME_INFO_S *src, VIDEO_FRAME_INFO_S *dst, unsigned int rot)
{
	if (g_g2dfd <= 0)
		return -1;

	int src_w = src->VFrame.mWidth;
	int src_h = src->VFrame.mHeight;
	int src_left = src->VFrame.mOffsetLeft;
	int src_top = src->VFrame.mOffsetTop;
	int src_right = src->VFrame.mOffsetRight;
	int src_bottom = src->VFrame.mOffsetBottom;
	if (src_left < 0 || src_left >= src_w) src_left = 0;
	if (src_top < 0 || src_top >= src_h) src_top = 0;
	if (src_right <= src_left || src_right > src_w) src_right = src_w;
	if (src_bottom <= src_top || src_bottom > src_h) src_bottom = src_h;
	int vis_w = src_right - src_left;
	int vis_h = src_bottom - src_top;
	if (vis_w <= 0 || vis_h <= 0) {
		src_left = 0;
		src_top = 0;
		vis_w = src_w;
		vis_h = src_h;
	}

	g2d_fmt_enh src_fmt, dst_fmt;
	if (convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(src->VFrame.mPixelFormat, &src_fmt) != SUCCESS)
		return -1;
	if (convert_PIXEL_FORMAT_E_to_g2d_fmt_enh(dst->VFrame.mPixelFormat, &dst_fmt) != SUCCESS)
		return -1;

	g2d_blt_h blit;
	memset(&blit, 0, sizeof(g2d_blt_h));
	blit.flag_h = rot;

	blit.src_image_h.format = src_fmt;
	blit.src_image_h.laddr[0] = src->VFrame.mPhyAddr[0];
	blit.src_image_h.laddr[1] = src->VFrame.mPhyAddr[1];
	blit.src_image_h.laddr[2] = src->VFrame.mPhyAddr[2];
	blit.src_image_h.width = src_w;
	blit.src_image_h.height = src_h;
	blit.src_image_h.align[0] = 0;
	blit.src_image_h.align[1] = 0;
	blit.src_image_h.align[2] = 0;
	blit.src_image_h.clip_rect.x = src_left;
	blit.src_image_h.clip_rect.y = src_top;
	blit.src_image_h.clip_rect.w = vis_w;
	blit.src_image_h.clip_rect.h = vis_h;
	blit.src_image_h.gamut = G2D_BT709;
	blit.src_image_h.bpremul = 0;
	blit.src_image_h.mode = G2D_PIXEL_ALPHA;
	blit.src_image_h.alpha = 255;
	blit.src_image_h.fd = -1;
	blit.src_image_h.use_phy_addr = 1;

	blit.dst_image_h.format = dst_fmt;
	blit.dst_image_h.laddr[0] = dst->VFrame.mPhyAddr[0];
	blit.dst_image_h.laddr[1] = dst->VFrame.mPhyAddr[1];
	blit.dst_image_h.laddr[2] = dst->VFrame.mPhyAddr[2];
	blit.dst_image_h.width = dst->VFrame.mWidth;
	blit.dst_image_h.height = dst->VFrame.mHeight;
	blit.dst_image_h.align[0] = 0;
	blit.dst_image_h.align[1] = 0;
	blit.dst_image_h.align[2] = 0;
	blit.dst_image_h.clip_rect.x = 0;
	blit.dst_image_h.clip_rect.y = 0;
	blit.dst_image_h.clip_rect.w = dst->VFrame.mWidth;
	blit.dst_image_h.clip_rect.h = dst->VFrame.mHeight;
	blit.dst_image_h.gamut = G2D_BT709;
	blit.dst_image_h.bpremul = 0;
	blit.dst_image_h.mode = G2D_PIXEL_ALPHA;
	blit.dst_image_h.alpha = 255;
	blit.dst_image_h.fd = -1;
	blit.dst_image_h.use_phy_addr = 1;

	int ret = ioctl(g_g2dfd, G2D_CMD_BITBLT_H, (unsigned long)&blit);
	if (ret < 0) {
		printf("[carplay_display] G2D ioctl failed ret=%d\n", ret);
		return -1;
	}

	dst->VFrame.mOffsetTop = 0;
	dst->VFrame.mOffsetBottom = dst->VFrame.mHeight;
	dst->VFrame.mOffsetLeft = 0;
	dst->VFrame.mOffsetRight = dst->VFrame.mWidth;
	return 0;
}

static int g2d_rotate_frame(VIDEO_FRAME_INFO_S *src, VIDEO_FRAME_INFO_S *dst)
{
	return g2d_blt_frame(src, dst, G2D_ROT_270);
}

/* 同尺寸同格式的 1:1 拷贝（分屏切换时把当前画面搬到另一层用）。 */
static int g2d_copy_frame(VIDEO_FRAME_INFO_S *src, VIDEO_FRAME_INFO_S *dst)
{
	if (!src || !dst)
		return -1;
	if (src->VFrame.mWidth != dst->VFrame.mWidth ||
	    src->VFrame.mHeight != dst->VFrame.mHeight ||
	    src->VFrame.mPixelFormat != dst->VFrame.mPixelFormat)
		return -1;
	src->VFrame.mOffsetLeft = 0;
	src->VFrame.mOffsetTop = 0;
	src->VFrame.mOffsetRight = src->VFrame.mWidth;
	src->VFrame.mOffsetBottom = src->VFrame.mHeight;
	return g2d_blt_frame(src, dst, G2D_ROT_0);
}

/* CPU NV12 最近邻缩放（当前分屏方案未使用，保留作备胎）。
 * 历史背景：分屏层 B 在 CH1 拿不到独立缩放时，曾用 CPU 缩放生成 720x1280 画布，
 * 双线性实测 19~21ms/帧，改最近邻后约 6~8ms。现在层 B 在 CH1 由 VO 缩放，
 * 此函数不再调用；若将来 CH1 方案回退，可改回用它（层 B 画布需同步改 720x1280）。 */
static void __attribute__((unused)) nv12_scale_nearest(const VIDEO_FRAME_INFO_S *src, VIDEO_FRAME_INFO_S *dst)
{
	const uint8_t *sy = src->VFrame.mpVirAddr[0];
	const uint8_t *suv = src->VFrame.mpVirAddr[1];
	uint8_t *dy = dst->VFrame.mpVirAddr[0];
	uint8_t *duv = dst->VFrame.mpVirAddr[1];
	int sw = (int)src->VFrame.mWidth;
	int sh = (int)src->VFrame.mHeight;
	int dw = (int)dst->VFrame.mWidth;
	int dh = (int)dst->VFrame.mHeight;
	long long t0 = cp_now_us();
	uint32_t xstep, ystep;

	if (!sy || !suv || !dy || !duv || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
		return;

	xstep = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)dw);
	ystep = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)dh);

	for (int y = 0; y < dh; y++) {
		const uint8_t *r = sy + (size_t)(((uint32_t)y * ystep) >> 16) * sw;
		uint8_t *drow = dy + (size_t)y * dw;
		uint32_t xf = 0;
		for (int x = 0; x < dw; x++, xf += xstep)
			drow[x] = r[xf >> 16];
	}

	{
		int suw = sw / 2, suh = sh / 2;
		int duw = dw / 2, duh = dh / 2;
		uint32_t uxs = (uint32_t)(((uint64_t)suw << 16) / (uint32_t)duw);
		uint32_t uys = (uint32_t)(((uint64_t)suh << 16) / (uint32_t)duh);

		for (int y = 0; y < duh; y++) {
			const uint8_t *r = suv + (size_t)(((uint32_t)y * uys) >> 16) * suw * 2;
			uint8_t *drow = duv + (size_t)y * duw * 2;
			uint32_t xf = 0;
			for (int x = 0; x < duw; x++, xf += uxs) {
				const uint8_t *p = r + (size_t)(xf >> 16) * 2;
				drow[x * 2]     = p[0];
				drow[x * 2 + 1] = p[1];
			}
		}
	}

	{
		static int probe_n;
		if (probe_n < 6) {
			probe_n++;
			printf("[bsd_split] cpu scale %dx%d -> %dx%d cost_us=%lld\n",
			       sw, sh, dw, dh, cp_now_us() - t0);
		}
	}
}

static void *decode_thread_fn(void *arg)
{
    printf("[THREAD-MAP] carplay_decode tid=%d\n", (int)syscall(SYS_gettid));
	(void)arg;
	carplay_set_self_sched_fifo_max("carplay_decode");
#if CP_USE_FFMPEG_DECODER
	carplay_ffmpeg_frame_t ff_frame;

	while (g_ctx.running) {
		h264_packet_t pkt;
		int pkt_len;
		int h264_q_backlog;
		if (queue_pop(&pkt) != 0)
			break;
		pkt_len = pkt.len;
		g_decode_seq++;
		h264_q_backlog = queue_count_get();
		if (h264_q_backlog >= DECODE_DROP_H264Q_BACKLOG &&
		    (pkt.kind == H264_NAL_NON_KEY || pkt.kind == H264_NAL_OTHER)) {
			g_pstat.dec_drop_nonkey++;
			buf_free(pkt.data);
			continue;
		}

		if (!g_ctx.got_idr) {
			int found_sps = 0;
			unsigned char *d = (unsigned char *)pkt.data;
			int dlen = pkt.len;
			for (int i = 0; i + 4 < dlen; i++) {
				if (d[i] == 0 && d[i+1] == 0 && (d[i+2] == 1 || (d[i+2] == 0 && d[i+3] == 1))) {
					int nal_off = (d[i+2] == 1) ? i + 3 : i + 4;
					if (nal_off < dlen && (d[nal_off] & 0x1F) == 7) {
						found_sps = 1;
						break;
					}
				}
			}
			if (!found_sps) {
				buf_free(pkt.data);
				continue;
			}
			g_ctx.got_idr = 1;
		}

		g_pstat.dec_in++;
		long long send_t0 = cp_now_us();
		int send_ret = carplay_ffmpeg_decoder_send_packet(g_ctx.ffmpeg_dec, (const uint8_t *)pkt.data, pkt_len);
		long long send_cost = cp_now_us() - send_t0;
		g_pstat.send_total_us += (unsigned long long)(send_cost > 0 ? send_cost : 0);
		buf_free(pkt.data);
		if (send_ret != SUCCESS) {
			g_pstat.send_fail++;
			CPD_LOG("decode_send_fail", "seq=%llu len=%d ret=%d cost_us=%lld",
			        g_decode_seq, pkt_len, send_ret, send_cost);
			continue;
		}
		if ((g_decode_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
			CPD_LOG("decode_send", "seq=%llu len=%d cost_us=%lld",
			        g_decode_seq, pkt_len, send_cost);
		}

		int frame_cnt = 0;
		for (;;) {
			VIDEO_FRAME_INFO_S *vo_frame;
			int ret = carplay_ffmpeg_decoder_receive_frame(g_ctx.ffmpeg_dec, &ff_frame);
			if (ret == 1)
				break;
			if (ret != 0)
				break;
			frame_cnt++;

			pthread_mutex_lock(&g_fq.mutex);
			int fq_backlog = g_fq.count;
			pthread_mutex_unlock(&g_fq.mutex);
			if ((carplay_touch_screen_down || cpd_touch_recently_active()) && fq_backlog >= DECODE_DROP_FQ_BACKLOG) {
				/* Touch interaction: favor latest frame for better perceived follow. */
				g_pstat.dec_drop_touch++;
				continue;
			}
			if (fq_backlog >= DECODE_DROP_FQ_BACKLOG) {
				/* Keep real-time smoothness under CPU pressure. */
				g_pstat.dec_drop_bp++;
				if ((g_pstat.dec_drop_bp % 60ULL) == 0ULL) {
					CPD_LOG("decode_drop_bp", "fq_backlog=%d drop_bp=%llu",
					        fq_backlog, g_pstat.dec_drop_bp);
				}
				continue;
			}
			long long pool_wait_t0 = cp_now_us();
			vo_frame = ffmpeg_pool_acquire();
			if (!vo_frame)
				break;
			long long pool_wait_us = cp_now_us() - pool_wait_t0;
			if ((unsigned long long)pool_wait_us > g_pstat.pool_wait_max_us)
				g_pstat.pool_wait_max_us = (unsigned long long)pool_wait_us;
			if (pool_wait_us > (long long)CPD_PERF_WARN_US()) {
				CPD_LOG("decode_pool_wait_slow", "wait_us=%lld", pool_wait_us);
			}
			if (ffmpeg_frame_to_vo_frame(&ff_frame, vo_frame) != 0) {
				decoder_release_frame(vo_frame);
				continue;
			}

			pthread_mutex_lock(&g_fq.mutex);
			if (g_fq.count >= FRAME_QUEUE_CAP) {
				fq_item_t old = g_fq.slot[g_fq.head];
				g_fq.head = (g_fq.head + 1) % FRAME_QUEUE_CAP;
				g_fq.count--;
				decoder_release_frame(&old.frame);
				g_fq_drop++;
				g_pstat.fq_drop++;
			}
			g_fq.slot[g_fq.tail].frame = *vo_frame;
			long long _enq_us = cp_now_us();
			g_fq.slot[g_fq.tail].enqueue_us = _enq_us;
			g_fq.tail = (g_fq.tail + 1) % FRAME_QUEUE_CAP;
			g_fq.count++;
			g_frame_seq++;
#if CP_PERF_COMPILE
			/* H4 诊断：解码输出间隔（不含 G2D/VO，纯"解码器多久出一帧"） */
			if (g_last_dec_out_us > 0)
				cpd_hist_add(g_dec_gap_hist, &g_dec_gap_n, &g_dec_gap_max_ms,
				             &g_dec_gap_sum_ms, _enq_us - g_last_dec_out_us);
			g_last_dec_out_us = _enq_us;
#endif
			pthread_cond_signal(&g_fq.cond);
			pthread_mutex_unlock(&g_fq.mutex);
		}

		g_pstat.dec_out += (unsigned long long)frame_cnt;
		if ((g_decode_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
			CPD_LOG("decode_get_image", "seq=%llu frames=%d fq_drop=%llu",
			        g_decode_seq, frame_cnt, g_fq_drop);
		}
	}

	fq_shutdown();
	return NULL;
#else
	VDEC_STREAM_S stream;
	VIDEO_FRAME_INFO_S frame;
	memset(&stream, 0, sizeof(stream));
	stream.pAddr = (unsigned char *)g_ctx.stream_buf_vir;

	while (g_ctx.running) {
		h264_packet_t pkt;
		if (queue_pop(&pkt) != 0)
			break;
		g_decode_seq++;
		if (pkt.len > (int)g_ctx.stream_buf_size) {
			buf_free(pkt.data);
			continue;
		}
		memcpy(g_ctx.stream_buf_vir, pkt.data, (size_t)pkt.len);
		AW_MPI_SYS_MmzFlushCache(g_ctx.stream_buf_phy, g_ctx.stream_buf_vir, (int)pkt.len);
		buf_free(pkt.data);

		stream.mLen = (unsigned int)pkt.len;
		/* VDEC 输出的 mpts 可区分关键包前送入、关键包后才出队的旧帧。 */
		stream.mPTS = (g_va_mode || g_aa_mode) ? pkt.enqueue_us : 0;
		stream.mbEndOfFrame = TRUE;
		g_pstat.dec_in++;

		long long send_t0 = cp_now_us();
		ERRORTYPE send_ret = AW_MPI_VDEC_SendStream(g_ctx.vdec_chn, &stream, 20);
		long long send_cost = cp_now_us() - send_t0;
		g_pstat.send_total_us += (unsigned long long)(send_cost > 0 ? send_cost : 0);
#if CP_PERF_COMPILE
		cpd_fine_add(g_send_cost_hist, &g_send_cost_n, &g_send_cost_max_ms,
		             &g_send_cost_sum_ms, send_cost);
#endif
		if (send_ret != SUCCESS) {
			g_pstat.send_fail++;
			CPD_LOG("aw_send_stream_fail", "seq=%llu len=%u ret=0x%x send_us=%lld",
			        g_decode_seq, stream.mLen, (unsigned int)send_ret, send_cost);
			continue;
		}
		if (send_cost > (long long)CPD_PERF_WARN_US()) {
			CPD_LOG("aw_send_stream_slow", "seq=%llu len=%u send_us=%lld",
			        g_decode_seq, stream.mLen, send_cost);
		}

#if CP_PERF_COMPILE
		/* 送流成功后登记“可能产生一帧”的包；输出帧按 FIFO 匹配到最早未匹配包，
		 * 这样即使帧晚到下一次 SendStream 才取出，也能得到真实最终延迟。 */
		cpd_pending_add(&pkt, cp_now_us());
#endif

		int frame_cnt = 0;
		int get_timeout_ms = CPD_VDEC_GET_TIMEOUT_MS();
		int tail_waits = 0;
		int tail_poll = 0;
		long long get_loop_t0 = cp_now_us();
		for (;;) {
			/* 首包等待沿用原配置。切档时输入暂时断流，继续取异步完成的尾帧。
			 * 每 10ms 让出给新输入，最多补等 300ms，始终只有本线程取帧。 */
			int this_timeout_ms = tail_poll ? 10 : (frame_cnt == 0 ? get_timeout_ms : 0);
			ERRORTYPE ret = AW_MPI_VDEC_GetImage(g_ctx.vdec_chn, &frame, this_timeout_ms);
			if (ret != SUCCESS) {
				if (ret == ERR_VDEC_NOBUF && g_ctx.running && (g_va_mode || g_aa_mode) &&
				    tail_waits < 30 &&
				    (__atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE) ||
				     __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE)) &&
				    queue_count_get() == 0) {
					tail_poll = 1;
					tail_waits++;
					continue;
				}
				if (tail_waits == 30) {
					VDEC_CHN_STAT_S stat = {0};
					ERRORTYPE qr = AW_MPI_VDEC_Query(g_ctx.vdec_chn, &stat);
					printf("[bsd_split] drain end ret=0x%x bytes=%u pics=%u input_pts=%lld\n",
					       qr, stat.mLeftStreamBytes, stat.mLeftPics, pkt.enqueue_us);
				}
				break;
			}
			if (tail_poll) {
				printf("[bsd_split] drain frame pts=%lld polls=%d\n",
				       (long long)frame.VFrame.mpts, tail_waits);
				tail_poll = 0;
			}
#if CP_PERF_COMPILE
			/* 同一包可能吐出多帧，只统计第一帧，衡量“包到达→本次立即取到帧”的延迟。 */
			if (frame_cnt == 0 && pkt.arrival_us > 0)
				cpd_fine_add(g_out_lat_hist, &g_out_lat_n, &g_out_lat_max_ms,
				             &g_out_lat_sum_ms, cp_now_us() - pkt.arrival_us);
			{
				long long final_age_us = 0;
				unsigned long long final_src_seq = 0, final_enq_seq = 0;
				if (cpd_pending_take(cp_now_us(), &final_age_us,
				                     &final_src_seq, &final_enq_seq)) {
					cpd_fine_add(g_final_lat_hist, &g_final_lat_n, &g_final_lat_max_ms,
					             &g_final_lat_sum_ms, final_age_us);
					if (final_age_us > 500000LL) {
						CPD_LOG("arrival_to_final_output_stall",
						        "src_seq=%llu enq_seq=%llu age_us=%lld",
						        final_src_seq, final_enq_seq, final_age_us);
					}
				} else {
					g_pending_extra++;
				}
			}
#endif
			frame_cnt++;
			pthread_mutex_lock(&g_fq.mutex);
			if (g_fq.count >= FRAME_QUEUE_CAP) {
				fq_item_t old = g_fq.slot[g_fq.head];
				g_fq.head = (g_fq.head + 1) % FRAME_QUEUE_CAP;
				g_fq.count--;
				decoder_release_frame(&old.frame);
				g_fq_drop++;
				g_pstat.fq_drop++;
			}
			g_fq.slot[g_fq.tail].frame = frame;
			long long _enq_us_aw = cp_now_us();
			g_fq.slot[g_fq.tail].enqueue_us = _enq_us_aw;
			g_fq.tail = (g_fq.tail + 1) % FRAME_QUEUE_CAP;
			g_fq.count++;
			g_frame_seq++;
#if CP_PERF_COMPILE
			/* 2026-10-31 H4 诊断（**aw 解码分支，本项目实际走这条**）：
			 * 上一版误加在 #if CP_USE_FFMPEG_DECODER 分支里（该项目该宏为 0），
			 * 导致 dec_gap_n 恒为 0、现场打出来全是 -1。这里补到 aw 分支。 */
			if (g_last_dec_out_us > 0)
				cpd_hist_add(g_dec_gap_hist, &g_dec_gap_n, &g_dec_gap_max_ms,
				             &g_dec_gap_sum_ms, _enq_us_aw - g_last_dec_out_us);
			g_last_dec_out_us = _enq_us_aw;
#endif
			pthread_cond_signal(&g_fq.cond);
			pthread_mutex_unlock(&g_fq.mutex);
		}
		long long get_loop_us = cp_now_us() - get_loop_t0;
		g_pstat.dec_out += (unsigned long long)frame_cnt;
#if CP_PERF_COMPILE
		cpd_fine_add(g_get_loop_hist, &g_get_loop_n, &g_get_loop_max_ms,
		             &g_get_loop_sum_ms, get_loop_us);
#endif
		if (frame_cnt == 0) {
			/* 2026-10-30：原来每包打一条（20fps 下 235 条/20 秒），改为只计数，
			 * 汇总进 [carplay_perf] 的 dec_no_frame，日志不再刷屏。 */
#if CP_PERF_COMPILE
			g_pstat.dec_no_frame++;
#endif
		} else if (get_loop_us > (long long)CPD_PERF_WARN_US()) {
			CPD_LOG("aw_get_image_slow",
			        "seq=%llu src_seq=%llu enq_seq=%llu frames=%d get_us=%lld age_us=%lld",
			        g_decode_seq, pkt.src_seq, pkt.enq_seq, frame_cnt, get_loop_us,
			        (pkt.arrival_us > 0) ? (cp_now_us() - pkt.arrival_us) : -1LL);
		}
	}
	fq_shutdown();
	return NULL;
#endif
}


#if 0
/* 2026-12-01 已废弃：缓存整帧（g_last_src，~1MB/帧 memcpy）与画面指纹判据均已删除。
 * 切换时宁可黑一下，显示时机由 cp_maybe_show_projection 与层 B 的 pending
 * 判据（切换时刻 + 丢帧窗口）控制，不需要缓存帧补绘。保留代码仅作历史参考。 */
static void redraw_with_last_src(void)
{
	VIDEO_FRAME_INFO_S *dst;
	int dst_w, dst_h, cur_buf, ret;
	int split = __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE);

	pthread_mutex_lock(&g_last_src_mutex);
	if (!g_last_src_alloc) {
		pthread_mutex_unlock(&g_last_src_mutex);
		return;
	}

	/* 重绘用的目标缓冲：与主循环一致（480x960 全屏投屏画布） */
	/* 2026-11-30：dst 尺寸优先沿用已分配的缓冲。
	 * 之前直接按 g_last_src 旋转后尺寸算，若缓存帧还是旧档位（960x720），
	 * 会把 dst 重建为 736x960 → 写入后尺寸不匹配不显示 → 手机静止时长时间黑屏。 */
	if (g_ctx.g2d_dst_allocated) {
		dst_w = g_ctx.g2d_dst[0].VFrame.mWidth;
		dst_h = g_ctx.g2d_dst[0].VFrame.mHeight;
	} else {
		dst_w = g_last_src.VFrame.mHeight;
		dst_h = g_last_src.VFrame.mWidth;
	}
	if (dst_w <= 0 || dst_h <= 0) {
		pthread_mutex_unlock(&g_last_src_mutex);
		return;
	}

	/* 2026-11-30 缓存帧必须与当前档位匹配：
	 *   分屏档 = 960x720（内容在左上 720x720）、全屏档 = 960x480。
	 * 用错档位的帧裁剪，内容位置/比例都会错（现场照片：分屏时画面挤在角落、
	 * 全屏时 720x720 内容 + 底部黑边）。不匹配时跳过本次 redraw，等新档位帧。 */
	if (split) {
		if (g_va_mode &&
		    (g_last_src.VFrame.mWidth != 960 || g_last_src.VFrame.mHeight < 720)) {
			pthread_mutex_unlock(&g_last_src_mutex);
			return;
		}
		if (!g_va_mode &&
		    (g_last_src.VFrame.mWidth != 960 || g_last_src.VFrame.mHeight < 480)) {
			pthread_mutex_unlock(&g_last_src_mutex);
			return;
		}
	} else {
		/* 全屏：va 模式推流恒为画布 960x720（736 对齐），老方案是 960x480。
		 * 帧尺寸不在当前模式范围时跳过本次 redraw（等匹配帧，避免错位画面）。 */
		int hmin = 480;
		int hmax = g_va_mode ? 736 : 512;
		if (g_last_src.VFrame.mWidth != 960 ||
		    g_last_src.VFrame.mHeight < hmin || g_last_src.VFrame.mHeight > hmax) {
			pthread_mutex_unlock(&g_last_src_mutex);
			return;
		}
	}

	/* 分屏：源 960x720（内容左侧 720x720 + 右侧黑边），裁出来 1:1 送层 B */
	if (split && g_split_vo.ready) {
		int sbuf = g_split_vo.cur;
		/* 切档未完成（源还是全屏档 960x480）：本帧跳过，等新流 */
		if (g_last_src.VFrame.mWidth < 720 || g_last_src.VFrame.mHeight < 720) {
			pthread_mutex_unlock(&g_last_src_mutex);
			return;
		}
		/* 未占用或已超 100ms（回调没回收时兜底，避免画面冻结） */
		if (!g_split_vo.in_use[sbuf] ||
		    cp_now_us() - g_split_vo.last_us[sbuf] > 100000) {
			VIDEO_FRAME_INFO_S *sdst = &g_split_vo.dst[sbuf];
			/* va 模式：裁左上 720x720 内容区；老方案：整帧（960x480）旋转后由 VO 拉伸 */
			g_last_src.VFrame.mOffsetLeft = 0;
			g_last_src.VFrame.mOffsetTop = 0;
			g_last_src.VFrame.mOffsetRight = (g_va_mode ? 720 : g_last_src.VFrame.mWidth);
			g_last_src.VFrame.mOffsetBottom = (g_va_mode ? 720 : g_last_src.VFrame.mHeight);
			ret = g2d_rotate_frame(&g_last_src, sdst);
			if (ret == 0) {
				g_split_vo.in_use[sbuf] = 1;
				g_split_vo.last_us[sbuf] = cp_now_us();
				g_split_vo.cur = (sbuf + 1) % 3;
				if (AW_MPI_VO_SendFrame(g_split_vo.layer, g_split_vo.chn, sdst, 0) == SUCCESS) {
					g_pstat.vo_ok++;
					/* redraw 用的是切换前缓存帧，不满足"内容已变化"，不会误显示 */
					if (__atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE) &&
					    cp_frame_fp(&g_last_src) !=
					        __atomic_load_n(&g_switch_fp, __ATOMIC_ACQUIRE) &&
					    __atomic_load_n(&g_switch_skip, __ATOMIC_ACQUIRE) == 0) {
						AW_MPI_VO_ShowChn(g_split_vo.layer, g_split_vo.chn);
						__atomic_store_n(&g_split_show_pending, 0, __ATOMIC_RELEASE);
						printf("[bsd_split] split layer visible (redraw %dx%d)\n",
						       (int)sdst->VFrame.mWidth, (int)sdst->VFrame.mHeight);
					}
				} else
					g_pstat.vo_fail++;
			}
		}
		pthread_mutex_unlock(&g_last_src_mutex);
		printf("[carplay_display] split redraw B 480x960 (split=%d)\n", split);
		return;
	}

	/* 等 VO 归还全部目标缓冲（最多 100ms），避免释放正在显示的缓冲 */
	pthread_mutex_lock(&g_ctx.g2d_use_mutex);
	for (int i = 0; i < 20; i++) {
		if (!(g_ctx.g2d_dst_in_use[0] | g_ctx.g2d_dst_in_use[1] | g_ctx.g2d_dst_in_use[2]))
			break;
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		usleep(5000);
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
	}
	if (g_ctx.g2d_dst_in_use[0] | g_ctx.g2d_dst_in_use[1] | g_ctx.g2d_dst_in_use[2]) {
		/* 2026-11-30：等满 100ms 仍被占用，说明回调不会再来（层停显/切换瞬间），
		 * 直接清掉占用继续补帧——否则手机静止时会一直等不到画面（黑屏很久）。 */
		for (int i = 0; i < 3; i++)
			g_ctx.g2d_dst_in_use[i] = 0;
		pthread_cond_broadcast(&g_ctx.g2d_use_cond);
		printf("[carplay_display] split redraw: dst busy, force reuse\n");
	}
	if (0) {
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		pthread_mutex_unlock(&g_last_src_mutex);
		printf("[carplay_display] split redraw skip: dst busy\n");
		return;
	}
	if (g_ctx.g2d_dst_allocated &&
	    (g_ctx.g2d_dst[0].VFrame.mWidth != dst_w ||
	     g_ctx.g2d_dst[0].VFrame.mHeight != dst_h)) {
		g2d_free_dst();
	}
	if (!g_ctx.g2d_dst_allocated &&
	    g2d_alloc_dst(dst_w, dst_h, g_last_src.VFrame.mPixelFormat) != 0) {
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		pthread_mutex_unlock(&g_last_src_mutex);
		return;
	}
	cur_buf = g_ctx.g2d_buf_idx;
	g_ctx.g2d_dst_in_use[cur_buf] = 1;
	pthread_mutex_unlock(&g_ctx.g2d_use_mutex);

	dst = &g_ctx.g2d_dst[cur_buf];
	/* 2026-11-30 同上：全屏档裁掉 viewarea 下方的黑边 */
	if (g_last_src.VFrame.mWidth >= 960 && g_last_src.VFrame.mHeight > 480) {
		g_last_src.VFrame.mOffsetLeft = 0;
		g_last_src.VFrame.mOffsetTop = 0;
		g_last_src.VFrame.mOffsetRight = 960;
		g_last_src.VFrame.mOffsetBottom = 480;
	}
	ret = g2d_rotate_frame(&g_last_src, dst);
	pthread_mutex_unlock(&g_last_src_mutex);

	if (ret != 0) {
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		g_ctx.g2d_dst_in_use[cur_buf] = 0;
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		printf("[carplay_display] split redraw g2d fail ret=%d\n", ret);
		return;
	}
	if (AW_MPI_VO_SendFrame(g_ctx.vo_layer, g_ctx.vo_chn, dst, 0) == SUCCESS)
		g_pstat.vo_ok++;
	else
		g_pstat.vo_fail++;
	/* 同主循环：恢复显示不依赖 SendFrame 返回值 */
	/* redraw 用的是切换前的缓存帧：enq 传 0、指纹传切换时的指纹 →
	 * 两条都不满足，绝不会把旧画面显示出来（客户要求：宁可黑一下）。 */
	cp_maybe_show_projection(dst, 0,
	                         __atomic_load_n(&g_switch_fp, __ATOMIC_ACQUIRE));
	g_ctx.g2d_buf_idx = (cur_buf + 1) % 3;
	printf("[carplay_display] split redraw %dx%d (split=%d)\n", dst_w, dst_h, split);
}

#endif   /* redraw_with_last_src 已废弃 */

/* CarPlay 兼容整张画布和按档位输出的方帧。补齐行只影响缓冲区，
 * 退出分屏后绝不能把仍在队列中的方帧当作全屏源。 */
static int cp_viewarea_crop(int fw, int fh, int split, aa_rect_t *crop)
{
	int w = split ? CP_SPLIT_SIZE : SRC_WIDTH;
	int h = split ? CP_SPLIT_SIZE : SRC_HEIGHT;
	/* 解码缓冲允许补齐行。切档时不能从 960x480 的旧全屏帧裁 640x640。 */
	int canvas = fw == CP_CANVAS_WIDTH && fh >= CP_CANVAS_HEIGHT && fh <= CP_CANVAS_HEIGHT + 32;
	int view = fw == w && fh >= h && fh <= h + 32;
	if (!canvas && !view)
		return 0;
	*crop = (aa_rect_t){0, 0, w, h};
	return 1;
}

/* 切换后一直没有新帧（手机静止）时，把“另一层当前正在显示的画面”搬到目标层
 * 立刻出画。返回 1 表示已接管显示。
 *
 * 仅 HiCar 切换前后画布尺寸和内容布局不变。CarPlay 和 AA 要等重排后的新帧。
 * 只由 display 线程调用（与自身送帧串行，避免和 UI 线程同时写同一块缓冲）。 */
static int cp_carry_frame(int to_split)
{
	long long now = cp_now_us();

	if (g_va_mode || g_aa_mode)
		return 0;

	if (to_split) {
		int idx = g_last_a_idx;
		int sbuf;
		VIDEO_FRAME_INFO_S *sdst;
		if (!g_split_vo.ready || !g_ctx.g2d_dst_allocated || idx < 0 || idx >= 3)
			return 0;
		sbuf = g_split_vo.cur;
		sdst = &g_split_vo.dst[sbuf];
		if (g_split_vo.in_use[sbuf] && now - g_split_vo.last_us[sbuf] <= 100000)
			return 0;      /* 该缓冲刚被送出去、VO 还在用 */
		if (g2d_copy_frame(&g_ctx.g2d_dst[idx], sdst) != 0)
			return 0;
		g_split_vo.in_use[sbuf] = 1;
		g_split_vo.last_us[sbuf] = now;
		g_split_vo.cur = (sbuf + 1) % 3;
		g_last_b_idx = sbuf;
		if (AW_MPI_VO_SendFrame(g_split_vo.layer, g_split_vo.chn, sdst, 0) != SUCCESS)
			return 0;
		AW_MPI_VO_ShowChn(g_split_vo.layer, g_split_vo.chn);
		printf("[bsd_split] split show carried frame (no new frame from phone)\n");
		return 1;
	}

	{
		int idx = g_last_b_idx;
		int abuf;
		VIDEO_FRAME_INFO_S *adst;
		if (!g_ctx.g2d_dst_allocated || idx < 0 || idx >= 3)
			return 0;
		abuf = g_ctx.g2d_buf_idx;
		adst = &g_ctx.g2d_dst[abuf];
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		if (g_ctx.g2d_dst_in_use[abuf]) {
			pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
			return 0;
		}
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		if (g2d_copy_frame(&g_split_vo.dst[idx], adst) != 0)
			return 0;
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		g_ctx.g2d_dst_in_use[abuf] = 1;
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		g_ctx.g2d_buf_idx = (abuf + 1) % 3;
		g_last_a_idx = abuf;
		if (AW_MPI_VO_SendFrame(g_ctx.vo_layer, g_ctx.vo_chn, adst, 0) != SUCCESS)
			return 0;
		AW_MPI_VO_ShowChn(g_ctx.vo_layer, g_ctx.vo_chn);
		printf("[bsd_split] projection show carried frame (split->full, no new frame)\n");
		return 1;
	}
}

/* 调用者持有 g_split_show_mutex。只在等待显示时跟进新参数集，
 * 开层后保留源 PTS 下界，防止延迟输出的旧帧覆盖当前画面。 */
static long long cp_switch_key_locked(long long sw, int pending)
{
	if (sw > 0 && pending) {
		long long key = __atomic_load_n(&g_last_key_us, __ATOMIC_ACQUIRE);
		if (key > sw && key > g_switch_key_us) {
			g_switch_key_us = key;
			g_frames_after_key = 0;
			g_switch_sent_pts = 0;
		}
	}
	return g_switch_key_us;
}

/* UI 可立即切换后视位置，手机端的反向请求要等上一档响应。
 * 否则连续发 0、1 可能没有任何 SPS，重发同档 1 也不会恢复。 */
static int g_deferred_split;

static void cp_request_layout_locked(int use_va, int split, int full_pending)
{
	long long sw = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
	if (use_va && g_deferred_split && !split) {
		/* 分屏还没发出就又退出。沿用在途的全屏请求和它的时间边界。 */
		g_deferred_split = 0;
		printf("[bsd_split] cancel queued split, keep full request\n");
		return;
	}
	g_deferred_split = use_va && split && full_pending && sw > 0 && !g_switch_sent_pts;
	if (g_deferred_split) {
		printf("[bsd_split] queue split behind full, age=%lldms\n", (cp_now_us() - sw) / 1000);
		return;
	}
	g_switch_sent_pts = 0;
	g_resize_retried = 0;
	g_switch_key_us = 0;
	g_frames_after_key = 0;
	__atomic_store_n(&g_switch_us, use_va ? cp_now_us() : 0, __ATOMIC_RELEASE);
	if (use_va)
		zlink_client_set_video_resize(split);
}

/* 由显示线程推进，既不阻塞报警 UI，也不允许把全屏响应当成分屏首帧。
 * 正常等到参数集后的第一帧。停流时沿用原有的参数等待和单帧保护窗口。 */
static void cp_progress_split_locked(long long sw, long long pts)
{
	long long key = __atomic_load_n(&g_last_key_us, __ATOMIC_ACQUIRE);
	long long now = cp_now_us();
	int full_frame = key > sw && pts >= key && pts <= now;
	if (!full_frame && now - sw <
	    (CP_SWITCH_IDR_WAIT_MAX_MS + CP_SWITCH_AFTER_KEY_TIMEOUT_MS) * 1000LL)
		return;
	if (!zlink_client_is_session_started() || !zlink_client_viewarea_enabled())
		return;
	printf("[bsd_split] issue queued split full_frame=%d wait=%lldms\n",
	       full_frame, (now - sw) / 1000);
	cp_request_layout_locked(1, 1, 0);
}

static int cp_frame_valid_locked(long long sw, int pending, long long enq_us, long long pts)
{
	/* AA 不等参数集。过滤请求前已入队的包，无 PTS 时用解码帧入队时间。 */
	if (g_aa_mode)
		return (pts > 0 ? pts : enq_us) >= g_aa_layout_us;
	if (g_deferred_split) {
		cp_progress_split_locked(sw, pts);
		return 0;
	}
	long long key = cp_switch_key_locked(sw, pending);
	if (!sw || (key > sw && pts >= key && pts <= enq_us))
		return 1;
	/* 每轮、每组参数只记录首个拒绝样本，区分没收到帧和 PTS 异常。 */
	static long long logged_sw, logged_key;
	if (logged_sw != sw || logged_key != key) {
		logged_sw = sw;
		logged_key = key;
		printf("[bsd_split] reject source sw=%lld key=%lld pts=%lld decoded=%lld\n",
		       sw, key, pts, enq_us);
	}
	return 0;
}

/* VideoRender 在 render 之后更新 last_pts。沿用原先近零的 VO 时基，
 * 每轮前四个有效帧分别打标，之后沿用第四帧的标记，避免追赶移动目标。
 * 标记跨切档递增，不能复用上轮隐藏层的 last_pts。 */
static uint32_t g_vo_mark;

static void cp_maybe_show_layer(int split)
{
	volatile int *pending = split ? &g_split_show_pending : &g_proj_show_pending;
	pthread_mutex_lock(&g_split_show_mutex);
	if (!g_ctx.running || (split && !g_split_vo.ready) ||
	    split != __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&g_projection_visible, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(pending, __ATOMIC_ACQUIRE))
		goto out;

	long long sw = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
	if (g_deferred_split) {
		cp_progress_split_locked(sw, 0);
		goto out;
	}
	long long key = cp_switch_key_locked(sw, 1);
	long long now = cp_now_us();
	int layer = split ? g_split_vo.layer : g_ctx.vo_layer;
	int chn = split ? g_split_vo.chn : g_ctx.vo_chn;
	uint64_t rendered = 0;
	if (sw > 0) {
		int ready = g_frames_after_key > 0 &&
		            AW_MPI_VO_GetChnPts(layer, chn, &rendered) == SUCCESS &&
		            rendered == g_vo_mark;
		if (!ready) {
			if (!g_resize_retried && now - sw >= CP_SWITCH_IDR_WAIT_MAX_MS * 1000LL &&
			    (!key || now - key >= CP_SWITCH_AFTER_KEY_TIMEOUT_MS * 1000LL) &&
			    zlink_client_is_session_started() && zlink_client_viewarea_enabled()) {
				g_resize_retried = 1;
				int rc = zlink_client_set_video_resize(split);
				printf("[bsd_split] resize retry idx=%d ret=%d key=%lld sent_pts=%lld mark=%u rendered=%llu\n",
				       split, rc, key, g_switch_sent_pts, g_vo_mark, (unsigned long long)rendered);
			}
			goto out;
		}
		if (g_frames_after_key < CP_SWITCH_AFTER_KEY_FRAMES &&
		    now - key < CP_SWITCH_AFTER_KEY_TIMEOUT_MS * 1000LL)
			goto out;
	} else if (!g_switch_sent_pts) {
		goto out;
	}

	/* 查询 VO 时码流线程可能又收到了下一组参数。 */
	if (sw && cp_switch_key_locked(sw, 1) != key)
		goto out;
	ERRORTYPE ret = AW_MPI_VO_ShowChn(layer, chn);
	if (ret != SUCCESS) {
		printf("[bsd_split] show failed split=%d ret=0x%x\n", split, ret);
		goto out;
	}
	__atomic_store_n(pending, 0, __ATOMIC_RELEASE);
	printf("[bsd_split] %s visible (%dx%d, wait=%lldms, key_dt=%lldms, after_key=%d sent_pts=%lld rendered=%llu)\n",
	       split ? "split layer" : "projection",
	       split ? g_split_canvas_w : 480, split ? g_split_canvas_h : 960,
	       sw > 0 ? (now - sw) / 1000 : -1LL, key ? (key - sw) / 1000 : -1LL,
	       g_frames_after_key, g_switch_sent_pts, (unsigned long long)rendered);
out:
	pthread_mutex_unlock(&g_split_show_mutex);
}

/* G2D 期间仍可能切档或收到第二个 SPS。送 VO 前在切档锁内做最终检查。 */
static ERRORTYPE cp_send_layer(int split, VIDEO_FRAME_INFO_S *dst, long long enq_us, long long pts)
{
	ERRORTYPE ret = ERR_VO_NOT_PERMIT;
	pthread_mutex_lock(&g_split_show_mutex);
	int pending = split ? __atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE) :
	                      __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE);
	long long sw = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
	if (!g_ctx.running || split != __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE))
		goto out;
	if (!cp_frame_valid_locked(sw, pending, enq_us, pts))
		goto out;
	int advance = sw && pending && g_frames_after_key < CP_SWITCH_AFTER_KEY_FRAMES;
	dst->VFrame.mpts = sw ? g_vo_mark + advance : 0;
	ret = AW_MPI_VO_SendFrame(split ? g_split_vo.layer : g_ctx.vo_layer,
	                          split ? g_split_vo.chn : g_ctx.vo_chn, dst, 0);
	if (ret == SUCCESS && pending) {
		if (advance) {
			g_vo_mark++;
			g_frames_after_key++;
		}
		g_switch_sent_pts = sw ? pts : enq_us;
	}
out:
	pthread_mutex_unlock(&g_split_show_mutex);
	if (pending)
		cp_maybe_show_layer(split);
	return ret;
}

static void *display_thread_fn(void *arg)
{
    printf("[THREAD-MAP] carplay_display tid=%d\n", (int)syscall(SYS_gettid));
	(void)arg;
	carplay_set_self_sched_fifo_max("carplay_display");
	int logged_va_split = -1;

	while (g_ctx.running) {
		VIDEO_FRAME_INFO_S frame;
		int got = 0;
		/* 解码输出入队时刻只用于校验源包 PTS 的上界。 */
		long long frame_enq_us = 0;


		pthread_mutex_lock(&g_fq.mutex);
		long long fq_wait_start = cp_now_us();
		{
			/* 50ms 超时：手机静止时没有新帧，靠超时去处理分屏重绘请求。
			 * 有帧时与原来一样立刻返回（不影响正常投屏时延）。 */
			struct timespec wts;
			clock_gettime(CLOCK_REALTIME, &wts);
			wts.tv_nsec += 50 * 1000000L;
			if (wts.tv_nsec >= 1000000000L) {
				wts.tv_sec += 1;
				wts.tv_nsec -= 1000000000L;
			}
			while (g_fq.count == 0 && !g_fq.shutdown) {
				if (pthread_cond_timedwait(&g_fq.cond, &g_fq.mutex, &wts) != 0)
					break;
			}
		}

		if (g_fq.shutdown && g_fq.count == 0) {
			pthread_mutex_unlock(&g_fq.mutex);
			break;
		}

		/* 没有下一帧也要检查本次分屏已送帧的显示期限。 */
		if (g_fq.count == 0) {
			pthread_mutex_unlock(&g_fq.mutex);
			/* 仅 HiCar 可搬帧，AA 和 CarPlay 检查当前层是否已有新帧。 */
			if (__atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE)) {
				if (__atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE)) {
					if (g_va_mode || g_aa_mode)
						cp_maybe_show_layer(1);
					else if (cp_carry_frame(1))
						__atomic_store_n(&g_split_show_pending, 0, __ATOMIC_RELEASE);
				}
			} else if (__atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE) &&
			           __atomic_load_n(&g_projection_visible, __ATOMIC_ACQUIRE)) {
				if (g_va_mode || g_aa_mode)
					cp_maybe_show_layer(0);
				else if (cp_carry_frame(0))
					__atomic_store_n(&g_proj_show_pending, 0, __ATOMIC_RELEASE);
			}
			/* 2026-12-02 现场探针：还有层在等"切换后的第一帧"却一直收不到帧时，
			 * 每秒提示一次。用于区分"手机没推帧"与"帧到了但被判据丢掉"
			 * （前者再怎么改判据也不会出画面）。 */
			{
				static long long nf_since_us, nf_print_us, nf_switch;
				long long sw = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
				if (nf_switch != sw) {
					nf_switch = sw;
					nf_since_us = 0;
				}
				int pend = __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE) ||
				           __atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE);
				long long nf_now = cp_now_us();
				if (!pend) {
					nf_since_us = 0;
				} else {
					if (nf_since_us == 0)
						nf_since_us = nf_now;
					if (nf_now - nf_since_us >= 1000000 &&
					    nf_now - nf_print_us >= 1000000) {
						nf_print_us = nf_now;
						pthread_mutex_lock(&g_split_show_mutex);
						long long key = g_switch_key_us;
						printf("[bsd_split] frame wait %lldms (split=%d pend A=%d B=%d "
						       "key=%lld sent_pts=%lld after_key=%d)\n",
						       (nf_now - nf_since_us) / 1000,
						       __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE),
						       __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE),
						       __atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE),
						       key, g_switch_sent_pts, g_frames_after_key);
						pthread_mutex_unlock(&g_split_show_mutex);
					}
				}
			}
			continue;
		}

		long long max_age_us = cpd_max_frame_age_us();
		if (max_age_us < 0)
			max_age_us = 0;
		while (g_fq.count > 1) {
			fq_item_t *head_item = &g_fq.slot[g_fq.head];
			long long age_us = cp_now_us() - head_item->enqueue_us;
			if (age_us <= max_age_us)
				break;
			VIDEO_FRAME_INFO_S old = head_item->frame;
			g_fq.head = (g_fq.head + 1) % FRAME_QUEUE_CAP;
			g_fq.count--;
			decoder_release_frame(&old);
			g_disp_fq_skip++;
			g_pstat.disp_fq_skip++;
		}
		frame = g_fq.slot[g_fq.head].frame;
		frame_enq_us = g_fq.slot[g_fq.head].enqueue_us;
		g_fq.head = (g_fq.head + 1) % FRAME_QUEUE_CAP;
		g_fq.count--;
		got = 1;
		long long fq_wait_us = cp_now_us() - fq_wait_start;
		pthread_mutex_unlock(&g_fq.mutex);

		if (!got)
			continue;


		/* AA 和 HiCar 沿用原有尺寸检查。CarPlay 在确定本帧档位后再检查。 */
		int fw = (int)frame.VFrame.mWidth, fh = (int)frame.VFrame.mHeight;
		if (!g_va_mode && !((fw == 960 && fh >= 480 && fh <= 736) ||
		                   (fw == 1280 && fh >= 720 && fh <= 736))) {
			decoder_release_frame(&frame);
			g_pstat.disp++;
			continue;
		}

		int split_now = __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE);
		/* 先于 G2D 写缓冲排除旧源帧，确保持续来旧帧时也检查重请求和开层。 */
		if (__atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE)) {
			pthread_mutex_lock(&g_split_show_mutex);
			long long sw = __atomic_load_n(&g_switch_us, __ATOMIC_ACQUIRE);
			split_now = __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE);
			int pending = split_now ? __atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE) :
			                          __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE);
			int valid = cp_frame_valid_locked(sw, pending, frame_enq_us, (long long)frame.VFrame.mpts);
			pthread_mutex_unlock(&g_split_show_mutex);
			if (pending)
				cp_maybe_show_layer(split_now);
			if (!valid) {
				decoder_release_frame(&frame);
				g_pstat.disp++;
				continue;
			}
		}

		/* 全屏层 A 的目标缓冲始终按全屏分配，分屏层 B 另有固定缓冲。 */
		int src_w = SRC_WIDTH;
		int src_h = SRC_HEIGHT;
		aa_rect_t crop = {0, 0, src_w, src_h};
		if (g_va_mode) {
			if (!cp_viewarea_crop(fw, fh, split_now, &crop)) {
				decoder_release_frame(&frame);
				g_pstat.disp++;
				continue;
			}
			if (logged_va_split != split_now) {
				logged_va_split = split_now;
				printf("[cp_viewarea] split=%d decoded=%dx%d crop=(0,0,%d,%d) rot=270\n",
				       split_now, fw, fh, crop.w, crop.h);
			}
		} else if (g_aa_mode) {
			aa_layout_t layout;
			if (!zlink_client_aa_layout(split_now, &layout) ||
			    layout.video_w > (int)frame.VFrame.mWidth ||
			    layout.video_h > (int)frame.VFrame.mHeight) {
				decoder_release_frame(&frame);
				g_pstat.disp++;
				continue;
			}
			crop = layout.crop;
			if (g_aa_logged_split != split_now) {
				g_aa_logged_split = split_now;
				printf("[carplay_display] AA buffer=%dx%d crop=(%d,%d,%d,%d) split=%d\n",
				       (int)frame.VFrame.mWidth, (int)frame.VFrame.mHeight,
				       crop.x, crop.y, crop.w, crop.h, split_now);
			}
		}
		frame.VFrame.mOffsetLeft   = crop.x;
		frame.VFrame.mOffsetTop    = crop.y;
		frame.VFrame.mOffsetRight  = crop.x + crop.w;
		frame.VFrame.mOffsetBottom = crop.y + crop.h;
		
		{
			/* Rotate 270 后几何变为 src_h x src_w（480x960）。
			 * 投屏层 A（全屏）的画布尺寸恒定 480x960，运行期不改——
			 * VO 的层源尺寸只在首帧 init 时固定，换帧尺寸必然错位。 */
			int dst_w = src_h;
			int dst_h = src_w;
			int did_alloc = 0;
			if (dst_w <= 0 || dst_h <= 0) {
				dst_w = g_ctx.disp_width;
				dst_h = g_ctx.disp_height;
			}
			if (g_ctx.g2d_dst_allocated &&
			    (g_ctx.g2d_dst[0].VFrame.mWidth != dst_w ||
			     g_ctx.g2d_dst[0].VFrame.mHeight != dst_h ||
			     g_ctx.g2d_dst[0].VFrame.mPixelFormat != frame.VFrame.mPixelFormat)) {
				/* Resolution changed (e.g. fallback mode), rebuild G2D destination buffers.
				 * 2026-11-30 花屏修复：释放缓冲前必须先停显层 A。
				 * VO 回调/显示仍引用旧物理地址，直接 free 后 VO 读到已释放内存，
				 * 表现为分屏↔全屏切换时闪一块花屏。分屏时 A 本来就隐藏，无副作用。 */
				printf("[carplay_display] dst rebuild %dx%d -> %dx%d (split=%d)\n",
				       g_ctx.g2d_dst[0].VFrame.mWidth, g_ctx.g2d_dst[0].VFrame.mHeight,
				       dst_w, dst_h, split_now);
				/* 只有层 A 当前应显示时才需要停显保护；
				 * 分屏（A 隐藏）或全屏后视（set_video_visible(0)）时不能盲目 ShowChn，
				 * 否则会把投屏层重新显示出来盖住后视。 */
				if (!split_now && __atomic_load_n(&g_projection_visible, __ATOMIC_ACQUIRE)) {
					AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
					g2d_free_dst();
					/* 重建后不能沿用已释放缓冲的渲染凭据。 */
					pthread_mutex_lock(&g_split_show_mutex);
					if (!__atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE)) {
						g_switch_sent_pts = 0;
						g_frames_after_key = 0;
						__atomic_store_n(&g_proj_show_pending, 1, __ATOMIC_RELEASE);
					}
					pthread_mutex_unlock(&g_split_show_mutex);
				} else {
					g2d_free_dst();
				}
			}
			if (!g_ctx.g2d_dst_allocated) {
				if (g2d_alloc_dst(dst_w, dst_h, frame.VFrame.mPixelFormat) != 0) {
					ERRORTYPE vo_fallback_ret = (g_va_mode || g_aa_mode) ? ERR_VO_NOT_PERMIT :
						AW_MPI_VO_SendFrame(g_ctx.vo_layer, g_ctx.vo_chn, &frame, 0);
					if (vo_fallback_ret == SUCCESS)
						g_pstat.vo_ok++;
					else
						g_pstat.vo_fail++;
					decoder_release_frame(&frame);
					continue;
				}
				did_alloc = 1;
			}
			if (did_alloc) {
				pthread_mutex_lock(&g_ctx.g2d_use_mutex);
				for (int i = 0; i < 3; i++)
					g_ctx.g2d_dst_in_use[i] = 0;
				pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
			}
		}

		/* 分屏层 B。CarPlay 和 AA 均已裁出正方形，G2D 只旋转，VO 等比放大。 */
		if (split_now && g_split_vo.ready) {
			int sbuf = g_split_vo.cur;
			int sret = 0;

			/* 未占用或已超 100ms（回调没回收时兜底，避免画面冻结） */
			if (!g_split_vo.in_use[sbuf] ||
			    cp_now_us() - g_split_vo.last_us[sbuf] > 100000) {
				VIDEO_FRAME_INFO_S *sdst = &g_split_vo.dst[sbuf];
				sret = g2d_rotate_frame(&frame, sdst);
				if (sret == 0) {
					g_split_vo.in_use[sbuf] = 1;
					g_split_vo.last_us[sbuf] = cp_now_us();
					g_split_vo.cur = (sbuf + 1) % 3;
					g_last_b_idx = sbuf;   /* 该缓冲内容最新（供切换时搬帧） */
					if (cp_send_layer(1, sdst, frame_enq_us, (long long)frame.VFrame.mpts) == SUCCESS) {
						g_pstat.vo_ok++;
					} else {
						g_split_vo.in_use[sbuf] = 0;
						g_pstat.vo_fail++;
					}
				}
			}
			decoder_release_frame(&frame);
			g_pstat.disp++;
			continue;
		}

		int cur_buf = g_ctx.g2d_buf_idx;

		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		long long g2d_wait_start = cp_now_us();
		while (g_ctx.running && g_ctx.g2d_dst_in_use[cur_buf]) {
			pthread_cond_wait(&g_ctx.g2d_use_cond, &g_ctx.g2d_use_mutex);
		}
		if (!g_ctx.running) {
			/* 已从帧队列取走一帧，必须先归还 VDEC，否则 destroy 里的
			 * AW_MPI_VDEC_DestroyChn 会一直等这块输出 buffer，永久阻塞。 */
			decoder_release_frame(&frame);
			pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
			break;
		}
		g_ctx.g2d_dst_in_use[cur_buf] = 1;
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		long long g2d_wait_us = cp_now_us() - g2d_wait_start;

		VIDEO_FRAME_INFO_S *dst = &g_ctx.g2d_dst[cur_buf];
		long long g2d_t0 = cp_now_us();
		/* 全屏裁剪 960x480，旋转后用 480x960 缓冲送层 A。 */
		int g2d_ret = g2d_rotate_frame(&frame, dst);
		long long g2d_cost = cp_now_us() - g2d_t0;
		long long vo_t0 = cp_now_us();
		ERRORTYPE vo_ret = ERR_VO_NOT_PERMIT;
		if (g2d_ret == 0) {
			vo_ret = cp_send_layer(0, dst, frame_enq_us, (long long)frame.VFrame.mpts);
			if (vo_ret == SUCCESS) {
				g_pstat.vo_ok++;
				g_last_a_idx = cur_buf;
			} else {
				g_pstat.vo_fail++;
				/* 送帧失败没有归还回调，不能让下一轮一直等这块缓冲。 */
				pthread_mutex_lock(&g_ctx.g2d_use_mutex);
				g_ctx.g2d_dst_in_use[cur_buf] = 0;
				pthread_cond_signal(&g_ctx.g2d_use_cond);
				pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
			}
			g_ctx.g2d_buf_idx = (cur_buf + 1) % 3;
		} else {

			pthread_mutex_lock(&g_ctx.g2d_use_mutex);
			g_ctx.g2d_dst_in_use[cur_buf] = 0;
			pthread_cond_signal(&g_ctx.g2d_use_cond);
			pthread_mutex_unlock(&g_ctx.g2d_use_mutex);

			/* 未旋转的源帧不能绕过 CarPlay 或 AA 的切档检查。 */
			if (!g_va_mode && !g_aa_mode)
				vo_ret = AW_MPI_VO_SendFrame(g_ctx.vo_layer, g_ctx.vo_chn, &frame, 0);
			if (vo_ret == SUCCESS)
				g_pstat.vo_ok++;
			else
				g_pstat.vo_fail++;
		}
		long long vo_cost = cp_now_us() - vo_t0;
		long long touch_to_display_us = 0;
		if (g_last_touch_send_us > 0) {
			long long now_us = cp_now_us();
			if (now_us >= g_last_touch_send_us)
				touch_to_display_us = now_us - g_last_touch_send_us;
		}
#if CP_PERF_COMPILE
		/* 2026-10-30：触摸活跃期内每帧都进直方图（原来每 50 帧才打一条，
		 * 滑 3 秒只有 1 个样本，无法算分位）。统计值只进 3 秒汇总行。 */
		if (touch_to_display_us > 0 && cpd_touch_recently_active()) {
			cpd_hist_add(g_touch_delta_hist, &g_touch_delta_n, &g_touch_delta_max_ms,
			             &g_touch_delta_sum_ms, touch_to_display_us);
		}
#endif
		if (vo_cost > (long long)CPD_PERF_WARN_US() || vo_ret != SUCCESS) {
			CPD_LOG("display_vo_send_slow", "vo_cost_us=%lld vo_ret=0x%x",
			        vo_cost, (unsigned int)vo_ret);
		}
		g_pstat.disp++;
		g_pstat.g2d_total_us += (unsigned long long)(g2d_cost > 0 ? g2d_cost : 0);
		g_pstat.vo_total_us += (unsigned long long)(vo_cost > 0 ? vo_cost : 0);
		cpd_perf_maybe_print();
		if ((g_frame_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
			CPD_LOG("display_frame", "fq_wait_us=%lld g2d_wait_us=%lld g2d_cost_us=%lld vo_cost_us=%lld g2d_ret=%d vo_ret=0x%x",
			        fq_wait_us, g2d_wait_us, g2d_cost, vo_cost, g2d_ret, (unsigned int)vo_ret);
			if (touch_to_display_us > 0 && cpd_touch_recently_active()) {
				CPD_LOG("touch_to_display", "delta_us=%lld", touch_to_display_us);
			}
		}
		decoder_release_frame(&frame);
	}
	return NULL;
}

#define LVGL_LOGICAL_W  1440
#define LVGL_LOGICAL_H  720

static unsigned int g_aa_touch_session;
static int g_aa_trace_left;

/* 触摸线程独占手势状态。AA 库将连续的按下当作移动，必须配对一次抬起。
 * 手势从后视区开始时整段忽略；投屏内按下后即使跨界或换边，也在最后
 * 一次有效的 AA 坐标抬起。外调期间不持有切档锁或触摸锁。 */
static void aa_touch_send(int sx, int sy, int down, int split)
{
	static unsigned int session;
	static int tracking, pane, last_x, last_y, trace;
	static aa_rect_t touch;
	unsigned int current = __atomic_load_n(&g_aa_touch_session, __ATOMIC_ACQUIRE);
	if (session != current) {
		session = current;
		tracking = 0;
	}
	int right = __atomic_load_n(&g_split_proj_right, __ATOMIC_ACQUIRE);
	/* VO 旋转 270° 后，高度对应逻辑屏的宽度。与 cp_position_split_layer 一致。 */
	int width = split ? CP_SPLIT_VO_H : LVGL_LOGICAL_W;
	int height = split ? CP_SPLIT_VO_W : LVGL_LOGICAL_H;
	int x0 = split && right ? LVGL_LOGICAL_W - width : 0;
	int layout = split ? (right ? 1 : 2) : 0;
	int visible = __atomic_load_n(&g_projection_visible, __ATOMIC_ACQUIRE);
	int inside = visible && sx >= x0 && sx < x0 + width && sy < height;
	int first = !tracking;
	if (first) {
		if (!down)
			return;
		pane = layout;
		tracking = inside ? 1 : -1;
		/* 每次切换只记录前 12 次手势的起止，滑动不逐点打印。 */
		trace = __atomic_load_n(&g_aa_trace_left, __ATOMIC_RELAXED) > 0;
		if (trace)
			__atomic_sub_fetch(&g_aa_trace_left, 1, __ATOMIC_RELAXED);
		if (trace && !inside)
			printf("[aa_touch] skip layout=%d screen=%d,%d visible=%d\n",
			       layout, sx, sy, visible);
		if (inside) {
			/* 按下时固定 G2D 窗口相对全屏可用区的位置，手势中不再换基准。 */
			aa_layout_t geometry;
			if (!zlink_client_aa_layout(split, &geometry)) {
				tracking = -1;
				return;
			}
			touch = aa_touch_rect(&geometry);
			if (trace)
				printf("[aa_touch] pane=%d,0,%d,%d crop=%d,%d touch=%d,%d,%d,%d\n",
				       x0, width, height, geometry.crop.x, geometry.crop.y,
				       touch.x, touch.y, touch.w, touch.h);
		}
	}
	if (tracking < 0) {
		if (!down)
			tracking = 0;
		return;
	}
	if (down) {
		if (!inside || layout != pane)
			return;
		int x = touch.x + (sx - x0) * touch.w / width;
		int y = touch.y + sy * touch.h / height;
		if (!first && x == last_x && y == last_y)
			return;
		last_x = x;
		last_y = y;
	} else {
		tracking = 0;
	}
	int ret = libzlink_touch_event(last_x, last_y, down);
	g_last_touch_send_us = cp_now_us();
	if (trace && (first || !down))
		printf("[aa_touch] layout=%d start=%d screen=%d,%d aa=%d,%d down=%d ret=%d\n",
		       layout, pane, sx, sy, last_x, last_y, down, ret);
}

static void touch_apply_and_send(int screen_x, int screen_y, int is_touch_down)
{
	// printf("%s:%d\n", __func__, __LINE__);
	int session_width, session_height;
	long long t0 = cp_now_us();

	int split = __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE);
	if (split && g_va_mode) {
		/* 下方先扣除车机半屏位置，再逆向换算 VO 的等比放大。
		 * CarPlay 两档的原点均为 (0,0)，触摸使用旋转前的 ViewArea 坐标。 */
		session_width  = CP_SPLIT_SIZE;
		session_height = CP_SPLIT_SIZE;
	} else {
		session_width  = __atomic_load_n(&g_touch_session_w, __ATOMIC_ACQUIRE);
		session_height = __atomic_load_n(&g_touch_session_h, __ATOMIC_ACQUIRE);
	}

	if (session_width <= 0 || session_height <= 0)
		return;
	if (screen_x < 0 || screen_x >= LVGL_LOGICAL_W ||
	    screen_y < 0 || screen_y >= LVGL_LOGICAL_H)
		return;
	if (g_aa_mode) {
		aa_touch_send(screen_x, screen_y, is_touch_down, split);
		return;
	}

	int session_x;
	int session_y;
	if (split) {
		/* 分屏：投屏可能在左半或右半（由报警方向决定），落在后视半区的触摸丢弃 */
		int line = __atomic_load_n(&g_split_line, __ATOMIC_RELAXED);
		int proj_right = __atomic_load_n(&g_split_proj_right, __ATOMIC_ACQUIRE);
		if (line <= 0 || line >= LVGL_LOGICAL_W)
			line = LVGL_LOGICAL_W / 2;
		if (proj_right) {
			if (screen_x < line)
				return;
			session_x = (int)((long)(screen_x - line) * session_width / (LVGL_LOGICAL_W - line));
		} else {
			if (screen_x >= line)
				return;
			session_x = (int)((long)screen_x * session_width / line);
		}
		session_y = (int)((long)screen_y * session_height / LVGL_LOGICAL_H);
	} else {
		session_x = (int)((long)screen_x * session_width  / LVGL_LOGICAL_W);
		session_y = (int)((long)screen_y * session_height / LVGL_LOGICAL_H);
	}
	if (session_x < 0) session_x = 0;
	if (session_x >= session_width)  session_x = session_width - 1;
	if (session_y < 0) session_y = 0;
	if (session_y >= session_height) session_y = session_height - 1;

	libzlink_touch_event(session_x, session_y, is_touch_down);
	g_last_touch_send_us = cp_now_us();
	if ((g_frame_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
		CPD_LOG("touch_map_send", "sx=%d sy=%d tx=%d ty=%d down=%d cost_us=%lld",
		        screen_x, screen_y, session_x, session_y, is_touch_down, cp_now_us() - t0);
	}
}

static ERRORTYPE carplay_vo_callback(void *cookie, MPP_CHN_S *pChn, MPP_EVENT_TYPE event, void *pEventData)
{
	(void)cookie; (void)pChn;

	if (event == MPP_EVENT_RELEASE_VIDEO_BUFFER) {
		long long now_us = cp_now_us();
		if (g_last_vo_release_us > 0) {
			long long delta = now_us - g_last_vo_release_us;
			(void)delta;   /* 探针关闭时仅用于保持原计时语义，避免 unused 警告 */
			/* 2026-10-30：每次出帧都进直方图（这是"出帧节奏"最可靠的指标），
			 * 只把 >500ms 的真异常打成一行，其余汇总进 [carplay_perf]。 */
#if CP_PERF_COMPILE
			cpd_hist_add(g_vo_gap_hist, &g_vo_gap_n, &g_vo_gap_max_ms, &g_vo_gap_sum_ms, delta);
			if (delta > 500000LL) {
				CPD_LOG("vo_release_stall", "interval_us=%lld", delta);
			}
#endif
		}
		g_last_vo_release_us = now_us;
		VIDEO_FRAME_INFO_S *released = (VIDEO_FRAME_INFO_S *)pEventData;
		if (released) {
			pthread_mutex_lock(&g_ctx.g2d_use_mutex);
			for (int i = 0; i < 3; i++) {
				VIDEO_FRAME_INFO_S *dst = &g_ctx.g2d_dst[i];
				if (released == dst ||
				    (released->VFrame.mPhyAddr[0] == dst->VFrame.mPhyAddr[0] &&
				     released->VFrame.mPhyAddr[1] == dst->VFrame.mPhyAddr[1])) {
					g_ctx.g2d_dst_in_use[i] = 0;
					pthread_cond_signal(&g_ctx.g2d_use_cond);
					break;
				}
			}
			pthread_mutex_unlock(&g_ctx.g2d_use_mutex);

			/* 2026-11-25：分屏层的两块缓冲（独立数组） */
			if (g_split_vo.dst_alloc) {
				for (int i = 0; i < 3; i++) {
					VIDEO_FRAME_INFO_S *sdst = &g_split_vo.dst[i];
					if (released->VFrame.mPhyAddr[0] == sdst->VFrame.mPhyAddr[0] &&
					    released->VFrame.mPhyAddr[1] == sdst->VFrame.mPhyAddr[1]) {
						g_split_vo.in_use[i] = 0;
						break;
					}
				}
			}
		}
	}

	return SUCCESS;
}

/* create/destroy 串行化：两者都会操作同一组 VO/VDEC 通道与 g_ctx。
 * destroy 开始就把 running 置 0，但随后的 pthread_join 与 VO/VDEC 拆除仍在进行，
 * 此时 UI 线程再次进入投屏，两个线程会同改一套通道，存在驱动互锁/状态错乱风险。
 * 等锁上限 2s：即使某次 MPI 调用卡住，也不会把 LVGL 主线程拖死。 */
static pthread_mutex_t g_transition_mutex = PTHREAD_MUTEX_INITIALIZER;

static int cp_transition_lock(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += 2;
	int ret = pthread_mutex_timedlock(&g_transition_mutex, &ts);
	if (ret != 0) {
		printf("[carplay_display] transition lock busy >2000ms, give up\n");
		return -1;
	}
	return 0;
}

static void cp_transition_unlock(void)
{
	pthread_mutex_unlock(&g_transition_mutex);
}

/* 2026-11-09：选择投屏使用的 VO 视频层。
 * 预览固定占用 0（前路）和 1（后路），且不再释放；投屏若继续用 0，destroy 时
 * DisableVideoLayer(0) 会把预览层一起关掉 —— 这就是"退出投屏后预览黑屏"的根因。
 * EnableVideoLayer 对已启用的层会失败，因此从 0 开始探测，第一个成功的就是空闲层。
 * 只在 chn0 的 0~3 层里挑，避开 MiniGUI UI 层 HLAY(2,0)=8。 */
static int carplay_pick_projection_layer(void)
{
	int l;

	for (l = 0; l < 4; l++) {
		if (AW_MPI_VO_EnableVideoLayer(l) == SUCCESS) {
			g_ctx.vo_layer = l;
			g_ctx.vo_layer_owned = 1;
			printf("[carplay_display] projection uses vo layer %d\n", l);
			return 0;
		}
	}
	printf("[carplay_display] no free vo layer, preview keeps 0/1\n");
	return -1;
}

/* 2026-11-25 分屏专用层（层 B）的销毁。err_cleanup / destroy 共用，幂等。 */
static void carplay_split_vo_destroy(void)
{
	int i;

	if (g_split_vo.chn_created) {
		AW_MPI_VO_HideChn(g_split_vo.layer, g_split_vo.chn);
		AW_MPI_VO_StopChn(g_split_vo.layer, g_split_vo.chn);
		AW_MPI_VO_DestroyChn(g_split_vo.layer, g_split_vo.chn);
		g_split_vo.chn_created = 0;
	}
	if (g_split_vo.layer_owned) {
		AW_MPI_VO_DisableVideoLayer(g_split_vo.layer);
		g_split_vo.layer_owned = 0;
	}
	if (g_split_vo.dst_alloc) {
		for (i = 0; i < 3; i++)
			g2d_free_one(&g_split_vo.dst[i]);
		g_split_vo.dst_alloc = 0;
	}
	if (g_split_vo.ready)
		printf("[bsd_split] split vo destroyed\n");
	g_split_vo.ready = 0;
	g_split_vo.cur = 0;
	memset(g_split_vo.in_use, 0, sizeof(g_split_vo.in_use));
	g_split_vo.layer = -1;
	g_split_vo.chn = -1;
}

/* 2026-11-25 分屏专用层（层 B）的创建：
 * 画布 480x960、stImageSize 480x960、窗口 (0,0,720,720)（观感右半），缩放由 CH1 的 VO 完成。
 * 三者一致 => VO 不需要任何缩放，送进去什么就显示什么。
 * 创建失败只影响分屏（返回 -1），主投屏链路不受影响。 */
static int carplay_split_vo_create(void)
{
	VO_VIDEO_LAYER_ATTR_S attr;
	MPPCallbackInfo cb;
	ERRORTYPE ret;
	int l, i;

	g_split_vo.layer = -1;
	g_split_vo.chn = -1;
	g_split_vo.ready = 0;
	g_split_vo.dst_alloc = 0;
	g_split_vo.cur = 0;
	memset(g_split_vo.in_use, 0, sizeof(g_split_vo.in_use));

	/* CH1 版：从层号 4 起挑（HD2CHN=hlay/4 -> CH1）。
	 * fb0 已改绑 CH2/layer0，CH1 不再被占；该通道有独立 VSU/GSU，
	 * 480x960 帧可以直接由 VO 拉伸到 720x720，省掉 CPU 缩放。 */
	for (l = 4; l < 8; l++) {
		if (AW_MPI_VO_EnableVideoLayer(l) == SUCCESS) {
			g_split_vo.layer = l;
			g_split_vo.layer_owned = 1;
			break;
		}
	}
	if (g_split_vo.layer < 0) {
		printf("[bsd_split] no free vo layer on chn1, split disabled\n");
		return -1;
	}

	/* 旋转后的画布随本次会话固定，AA 与 CarPlay 的画布均为正方形。 */
	g_split_canvas_w = g_va_mode ? CP_SPLIT_SIZE : SRC_HEIGHT;
	g_split_canvas_h = g_va_mode ? CP_SPLIT_SIZE : (g_aa_mode ? SRC_HEIGHT : SRC_WIDTH);
	printf("[bsd_split] va_mode=%d canvas=%dx%d aa=%d\n",
	       g_va_mode, g_split_canvas_w, g_split_canvas_h, g_aa_mode);

	memset(&attr, 0, sizeof(attr));
	AW_MPI_VO_GetVideoLayerAttr(g_split_vo.layer, &attr);
	printf("[bsd_split] layer%d before: disp=(%d,%d,%dx%d) img=%dx%d fmt=%d\n",
	       g_split_vo.layer,
	       attr.stDispRect.X, attr.stDispRect.Y,
	       attr.stDispRect.Width, attr.stDispRect.Height,
	       attr.stImageSize.Width, attr.stImageSize.Height, (int)attr.enPixFormat);
	attr.stDispRect.X = 0;
	attr.stDispRect.Y = 0;
	attr.stDispRect.Width  = CP_SPLIT_VO_W;
	attr.stDispRect.Height = CP_SPLIT_VO_H;
	attr.stImageSize.Width  = g_split_canvas_w;
	attr.stImageSize.Height = g_split_canvas_h;
	attr.enPixFormat = MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
	attr.bDoubleFrame = TRUE;
	ret = AW_MPI_VO_SetVideoLayerAttr(g_split_vo.layer, &attr);
	if (ret != SUCCESS) {
		printf("[bsd_split] split layer attr fail ret=0x%x\n", ret);
		goto err;
	}
	memset(&attr, 0, sizeof(attr));
	AW_MPI_VO_GetVideoLayerAttr(g_split_vo.layer, &attr);
	printf("[bsd_split] layer%d after: disp=(%d,%d,%dx%d) img=%dx%d fmt=%d\n",
	       g_split_vo.layer,
	       attr.stDispRect.X, attr.stDispRect.Y,
	       attr.stDispRect.Width, attr.stDispRect.Height,
	       attr.stImageSize.Width, attr.stImageSize.Height, (int)attr.enPixFormat);

	g_split_vo.chn = 0;
	while (g_split_vo.chn < VO_MAX_CHN_NUM) {
		ret = AW_MPI_VO_CreateChn(g_split_vo.layer, g_split_vo.chn);
		if (ret == SUCCESS) {
			g_split_vo.chn_created = 1;
			break;
		}
		if (ret == ERR_VO_CHN_NOT_DISABLE) {
			g_split_vo.chn++;
			continue;
		}
		break;
	}
	if (!g_split_vo.chn_created) {
		printf("[bsd_split] split chn create fail ret=0x%x\n", ret);
		goto err;
	}

	cb.cookie = NULL;
	cb.callback = (MPPCallbackFuncType)&carplay_vo_callback;
	AW_MPI_VO_RegisterCallback(g_split_vo.layer, g_split_vo.chn, &cb);
	AW_MPI_VO_SetChnDispBufNum(g_split_vo.layer, g_split_vo.chn, 2);

	for (i = 0; i < 3; i++) {
		if (g2d_alloc_one(&g_split_vo.dst[i], g_split_canvas_w, g_split_canvas_h,
		                  MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420) != 0) {
			printf("[bsd_split] split dst buf%d alloc fail\n", i);
			goto err;
		}
	}
	g_split_vo.dst_alloc = 1;

	/* 先启动通道并隐藏，真正进入分屏（set_split=1）时才 Show，避免建层后抢显示 */
	AW_MPI_VO_StartChn(g_split_vo.layer, g_split_vo.chn);
	AW_MPI_VO_HideChn(g_split_vo.layer, g_split_vo.chn);
	g_split_vo.ready = 1;
	printf("[bsd_split] split vo ready layer=%d chn=%d (window %dx%d, canvas %dx%d, va_mode=%d)\n",
	       g_split_vo.layer, g_split_vo.chn,
	       CP_SPLIT_VO_W, CP_SPLIT_VO_H, g_split_canvas_w, g_split_canvas_h, g_va_mode);
	return 0;

err:
	carplay_split_vo_destroy();
	return -1;
}

/* 投屏送帧的实际画布尺寸与像素格式。
 * 2026-11-16 起投屏链路（ffmpeg/VDEC → G2D → VO）统一为 NV12（YUV420SP，U 在前），
 * 与本工程其它正常显示的链路（VI 预览、VDEC 播放器）以及 VO 图层默认格式一致。
 * 此前输出 NV21（V 在前），U/V 颠倒导致橙/黄色偏蓝；同时 stImageSize 必须与实际
 * 送帧画布一致，否则缩放会按错误源尺寸计算（画面只占窗口一部分、其余是越界数据）。 */
static int carplay_vo_img_w(void)
{
	if (g_ctx.g2d_dst_allocated)
		return g_ctx.g2d_dst[0].VFrame.mWidth;
	return g_ctx.session_height;
}

static int carplay_vo_img_h(void)
{
	if (g_ctx.g2d_dst_allocated)
		return g_ctx.g2d_dst[0].VFrame.mHeight;
	return g_ctx.session_width;
}

static PIXEL_FORMAT_E carplay_vo_img_fmt(void)
{
	if (g_ctx.g2d_dst_allocated)
		return g_ctx.g2d_dst[0].VFrame.mPixelFormat;
	return MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
}

/* 只回收本模块成功申请的资源；err_cleanup 与 destroy 共用。 */
static void carplay_vo_cleanup(void)
{
	/* 2026-11-25：分屏层先拆（它依赖同一个 VO dev 与 G2D/MMZ 缓冲），幂等 */
	carplay_split_vo_destroy();

	if (g_ctx.vo_chn_created)
		AW_MPI_VO_StopChn(g_ctx.vo_layer, g_ctx.vo_chn);
	if (g_ctx.clock_created) {
		g_ctx.clock_created = 0;
		AW_MPI_CLOCK_Stop(g_ctx.clock_chn);
		AW_MPI_CLOCK_DestroyChn(g_ctx.clock_chn);
	}
	if (g_ctx.vo_chn_created) {
		g_ctx.vo_chn_created = 0;
		AW_MPI_VO_DestroyChn(g_ctx.vo_layer, g_ctx.vo_chn);
	}
	if (g_ctx.vo_layer_owned) {
		g_ctx.vo_layer_owned = 0;
		AW_MPI_VO_DisableVideoLayer(g_ctx.vo_layer);
	}
	if (g_ctx.vo_dev_owned) {
		g_ctx.vo_dev_owned = 0;
		AW_MPI_VO_Disable(g_ctx.vo_dev);
	}
}

int carplay_display_create(int disp_x, int disp_y, int disp_width, int disp_height,
                           int session_width, int session_height)
{
	printf("##%s:%d\n", __func__, __LINE__);
	long long create_t0 = cp_now_us();
	VO_PUB_ATTR_S vo_pub;
	VO_VIDEO_LAYER_ATTR_S layer_attr;
	ERRORTYPE ret;
	CLOCK_CHN_ATTR_S clock_attr;
	MPP_CHN_S clock_chn, vo_chn;
	int queue_inited = 0;
	int fq_inited = 0;
	int ffmpeg_pool_inited = 0;
	int decode_thread_started = 0;
	int display_thread_started = 0;

	if (cp_transition_lock() != 0)
		return -1;

	if (g_ctx.running) {
		/* 已处于投屏态（例如屏幕上退出后又立即进入）：返回成功，
		 * 让调用方继续执行 link_ui_on_projection_entered()，触摸转发恢复为 1。 */
		printf("[carplay_display] create skipped: already running\n");
		cp_transition_unlock();
		return 0;
	}
	if (session_width <= 0 || session_height <= 0) {
		cp_transition_unlock();
		return -1;
	}

#if CP_USE_FFMPEG_DECODER
	printf("[carplay_display] decoder_backend=ffmpeg\n");
#else
	printf("[carplay_display] decoder_backend=aw_vdec\n");
#endif

	memset(&g_ctx, 0, sizeof(g_ctx));
	g_ctx.disp_x = disp_x;
	g_ctx.disp_y = disp_y;
	g_ctx.disp_width  = disp_width  > 0 ? disp_width  : session_width;
	g_ctx.disp_height = disp_height > 0 ? disp_height : session_height;
	g_ctx.session_width  = session_width;
	g_ctx.session_height = session_height;
	/* 2026-11-24 BSD 分屏：记录满屏矩形（退出分屏时按原值恢复），
	 * 每次 create 都从未分屏状态开始，避免上一次报警残留的半屏矩形。 */
	g_full_disp_x = g_ctx.disp_x;
	g_full_disp_y = g_ctx.disp_y;
	g_full_disp_w = g_ctx.disp_width;
	g_full_disp_h = g_ctx.disp_height;
	__atomic_store_n(&g_split_line, LVGL_LOGICAL_W / 2, __ATOMIC_RELAXED);
	__atomic_store_n(&g_split_enable, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_proj_show_pending, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_split_show_pending, 0, __ATOMIC_RELEASE);
	g_switch_sent_pts = 0;
	g_resize_retried = 0;
	g_deferred_split = 0;
	__atomic_store_n(&g_switch_us, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_switch_key_us, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_frames_after_key, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_last_key_us, 0, __ATOMIC_RELEASE);
	/* 触摸映射同步使用会话尺寸（原子变量，destroy 时清零） */
	__atomic_store_n(&g_touch_session_w, session_width, __ATOMIC_RELEASE);
	__atomic_store_n(&g_touch_session_h, session_height, __ATOMIC_RELEASE);
	g_ctx.vo_dev   = 0;
	g_ctx.vo_layer = VO_LAYER_DEFAULT;
	g_ctx.vo_chn   = VO_CHN_DEFAULT;
#if !CP_USE_FFMPEG_DECODER
	g_ctx.vdec_chn = VDEC_CHN_DEFAULT;
	g_ctx.stream_buf_size = 4 * 1024 * 1024;
#endif
	g_ctx.clock_chn = CLOCK_CHN_DEFAULT;
	g_ctx.vo_dev_owned   = 0;
	g_ctx.vo_layer_owned = 0;
	g_ctx.vo_chn_created = 0;
	g_ctx.clock_created  = 0;

	pthread_mutex_init(&g_ctx.rect_mutex, NULL);
	pthread_mutex_init(&g_ctx.g2d_use_mutex, NULL);
	pthread_cond_init(&g_ctx.g2d_use_cond, NULL);
	for (int i = 0; i < 3; i++)
		g_ctx.g2d_dst_in_use[i] = 0;

	queue_init();
	queue_inited = 1;
	fq_init();
	fq_inited = 1;
#if CP_USE_FFMPEG_DECODER
	if (ffmpeg_pool_init(session_width, session_height) != 0)
		goto err_cleanup;
	ffmpeg_pool_inited = 1;
	g_ffmpeg_pool_running = 1;
	if (carplay_ffmpeg_decoder_create(&g_ctx.ffmpeg_dec, session_width, session_height) != 0)
		goto err_cleanup;
#else
	if (AW_MPI_SYS_MmzAlloc_Cached(&g_ctx.stream_buf_phy, &g_ctx.stream_buf_vir,
	                               (int)g_ctx.stream_buf_size) != SUCCESS)
		goto err_cleanup;
	VDEC_CHN_ATTR_S vdec_attr;
	memset(&vdec_attr, 0, sizeof(vdec_attr));
	vdec_attr.mType = PT_H264;
	vdec_attr.mOutputPixelFormat = MM_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
	vdec_attr.mBufSize = (unsigned int)(4 * 1024 * 1024);
	vdec_attr.mPicWidth  = (unsigned int)session_width;
	vdec_attr.mPicHeight = (unsigned int)session_height;
	vdec_attr.mVdecVideoAttr.mMode = VIDEO_MODE_STREAM;
	vdec_attr.bEnableExtraFrameNum = TRUE;
	vdec_attr.mExtraFrameNum = 4;
	ERRORTYPE vret = AW_MPI_VDEC_CreateChn(g_ctx.vdec_chn, &vdec_attr);
	if (vret != SUCCESS && vret != ERR_VDEC_EXIST)
		goto err_cleanup;

	/* 2026-10-31：VE 频率显式设 480。
	 * 实证与机理：
	 *   ① 上机读 /sys/kernel/debug/clk/clk_summary 得 ve = 400000000（400MHz）；
	 *   ② 原代码设 500，实测仍为 400 —— dts 里 VE 的父时钟是
	 *      clk_pll_periph0400m（400MHz PLL，sun8iw21p1.dtsi:625），
	 * 		clk_pll_periph0480m	(400 480都存在，但 dts 里没选 480)；
	 *      clk_set_rate(500M) 达不到目标会被 clamp 回 400；
	 *   ③ 而 VideoEncSetVEFreq() 不检查返回值，无论成功失败都 return SUCCESS
	 *      （VideoEnc_Component.c:4154-4163），所以 500 是**静默失败**。
	 * 结论：写 480 与实际一致，避免后人误以为"已超频到 500、还能再提"。
	 * 若将来换板子/换 PLL 配置需要提频，先读 clk_summary 确认父时钟能力再改。 */
	AW_MPI_VDEC_SetVEFreq(g_ctx.vdec_chn, 480);
	AW_MPI_VDEC_StartRecvStream(g_ctx.vdec_chn);
#endif

	MPPCallbackInfo cb_empty = { 0 };

	ERRORTYPE vo_en = AW_MPI_VO_Enable(g_ctx.vo_dev);
	if (vo_en != SUCCESS && vo_en != ERR_VO_DEV_HAS_ENABLED)
		goto err_cleanup;
	g_ctx.vo_dev_owned = (vo_en == SUCCESS);

	/* 只有本模块启用了 dev 时才需要重设公共属性；dev 已由预览启用时属性已就绪，
	 * 重复 SetPubAttr 会打断预览当前显示。 */
	if (g_ctx.vo_dev_owned) {
		memset(&vo_pub, 0, sizeof(vo_pub));
		AW_MPI_VO_GetPubAttr(g_ctx.vo_dev, &vo_pub);
		AW_MPI_VO_SetPubAttr(g_ctx.vo_dev, &vo_pub);
	}

	/* 预览层（0/1）不会被释放，投屏必须另选一个空闲层，否则 destroy 时会
	 * 把预览层一起 Disable（现象：退出投屏后预览黑屏、再进预览无画面）。 */
	if (carplay_pick_projection_layer() != 0)
		goto err_cleanup;

	memset(&layer_attr, 0, sizeof(layer_attr));
	AW_MPI_VO_GetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	layer_attr.stDispRect.X = g_ctx.disp_x;
	layer_attr.stDispRect.Y = g_ctx.disp_y;
	layer_attr.stDispRect.Width  = g_ctx.disp_width;
	layer_attr.stDispRect.Height = g_ctx.disp_height;
	/* 显式对齐画布尺寸与像素格式（NV12），与送帧保持一致。 */
	layer_attr.stImageSize.Width  = carplay_vo_img_w();
	layer_attr.stImageSize.Height = carplay_vo_img_h();
	layer_attr.enPixFormat = carplay_vo_img_fmt();
	layer_attr.bDoubleFrame = TRUE;
	ret = AW_MPI_VO_SetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	printf("[carplay_display] layer%d set ret=0x%x disp=(%d,%d,%d,%d) img=(%d,%d) fmt=%d\n",
	       g_ctx.vo_layer, ret, g_ctx.disp_x, g_ctx.disp_y, g_ctx.disp_width, g_ctx.disp_height,
	       layer_attr.stImageSize.Width, layer_attr.stImageSize.Height,
	       layer_attr.enPixFormat);

	{
		BOOL vo_chn_created = FALSE;
		while (g_ctx.vo_chn < VO_MAX_CHN_NUM) {
			ERRORTYPE vo_ret = AW_MPI_VO_CreateChn(g_ctx.vo_layer, g_ctx.vo_chn);
			if (vo_ret == SUCCESS) {
				vo_chn_created = TRUE;
				break;
			}
			if (vo_ret == ERR_VO_CHN_NOT_DISABLE) {
				g_ctx.vo_chn++;
				continue;
			}
			goto err_cleanup;
		}
		if (!vo_chn_created)
			goto err_cleanup;
		g_ctx.vo_chn_created = 1;
	}

	// AW_MPI_VO_SetChnFrameRate(g_ctx.vo_layer, g_ctx.vo_chn, 20);

	{
		MPPCallbackInfo vo_cb;
		vo_cb.cookie = NULL;
		vo_cb.callback = (MPPCallbackFuncType)&carplay_vo_callback;
		AW_MPI_VO_RegisterCallback(g_ctx.vo_layer, g_ctx.vo_chn, &vo_cb);
	}
	AW_MPI_VO_SetChnDispBufNum(g_ctx.vo_layer, g_ctx.vo_chn, 2);

	memset(&clock_attr, 0, sizeof(clock_attr));
	clock_attr.nWaitMask = 1 << CLOCK_PORT_INDEX_VIDEO;
	if (AW_MPI_CLOCK_CreateChn(g_ctx.clock_chn, &clock_attr) == SUCCESS)
		g_ctx.clock_created = 1;
	AW_MPI_CLOCK_RegisterCallback(g_ctx.clock_chn, &cb_empty);
	clock_chn.mModId = MOD_ID_CLOCK;
	clock_chn.mDevId = 0;
	clock_chn.mChnId = g_ctx.clock_chn;
	vo_chn.mModId   = MOD_ID_VOU;
	vo_chn.mDevId   = g_ctx.vo_layer;
	vo_chn.mChnId   = g_ctx.vo_chn;
	AW_MPI_SYS_Bind(&clock_chn, &vo_chn);
	AW_MPI_CLOCK_Start(g_ctx.clock_chn);
	AW_MPI_VO_StartChn(g_ctx.vo_layer, g_ctx.vo_chn);

	/* 以实际接入的协议选择布局。层 B 创建失败时主投屏仍使用本次会话模式。 */
	g_aa_mode = zlink_client_is_aa();
	g_va_mode = !g_aa_mode && zlink_client_viewarea_enabled();
	__atomic_add_fetch(&g_aa_touch_session, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&g_aa_trace_left, 0, __ATOMIC_RELAXED);
	g_aa_layout_us = 0;
	g_aa_logged_split = -1;
	if (carplay_split_vo_create() != 0)
		printf("[bsd_split] split vo unavailable, fallback to full-screen\n");

	/* VO 默认可见。若后视先接管，必须在首帧送出前隐藏新通道。
	 * 与后视收起串行，避免刚恢复显示又被创建路径隐藏。 */
	pthread_mutex_lock(&g_split_show_mutex);
	if (!__atomic_load_n(&g_projection_visible, __ATOMIC_ACQUIRE)) {
		ret = AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
		printf("[bsd_split] create under full rear layer=%d hide=0x%x\n",
		       g_ctx.vo_layer, ret);
		if (ret != SUCCESS) {
			pthread_mutex_unlock(&g_split_show_mutex);
			goto err_cleanup;
		}
	}
	g_ctx.running = 1;
	pthread_mutex_unlock(&g_split_show_mutex);
	if (pthread_create(&g_ctx.decode_tid, NULL, decode_thread_fn, NULL) != 0) {
		g_ctx.running = 0;
		queue_fini();
		fq_shutdown();
		goto err_cleanup;
	}
	decode_thread_started = 1;
	if (pthread_create(&g_ctx.display_tid, NULL, display_thread_fn, NULL) != 0) {
		g_ctx.running = 0;
		queue_fini();
		fq_shutdown();
		goto err_cleanup;
	}
	display_thread_started = 1;
	memset(&g_pstat, 0, sizeof(g_pstat));
	g_pstat.last_print_us = cp_now_us();
	CPD_LOG("display_create_done", "disp=%dx%d session=%dx%d cost_us=%lld",
	        g_ctx.disp_width, g_ctx.disp_height, g_ctx.session_width, g_ctx.session_height,
	        cp_now_us() - create_t0);
	cp_transition_unlock();
	return 0;

err_cleanup:
	if (decode_thread_started)
		pthread_join(g_ctx.decode_tid, NULL);
	if (display_thread_started)
		pthread_join(g_ctx.display_tid, NULL);
	if (fq_inited)
		fq_destroy();
	if (queue_inited) {
		queue_fini();
		queue_destroy();
	}

	carplay_vo_cleanup();
#if CP_USE_FFMPEG_DECODER
	g_ffmpeg_pool_running = 0;
	pthread_mutex_lock(&g_ffmpeg_pool_sync.mutex);
	pthread_cond_broadcast(&g_ffmpeg_pool_sync.cond);
	pthread_mutex_unlock(&g_ffmpeg_pool_sync.mutex);
	carplay_ffmpeg_decoder_destroy(g_ctx.ffmpeg_dec);
	g_ctx.ffmpeg_dec = NULL;
	if (ffmpeg_pool_inited)
		ffmpeg_pool_destroy();
#else
	AW_MPI_VDEC_StopRecvStream(g_ctx.vdec_chn);
	AW_MPI_VDEC_DestroyChn(g_ctx.vdec_chn);
	if (g_ctx.stream_buf_phy)
		AW_MPI_SYS_MmzFree(g_ctx.stream_buf_phy, g_ctx.stream_buf_vir);
#endif
	cp_transition_unlock();
	return -1;
}

int carplay_display_feed_h264_stamped(const char *data, int len,
                                      unsigned long long src_seq, long long arrival_us,
                                      unsigned long long phone_ticks)
{
	if (!data || len <= 0)
		return -1;
	/* create 期间队列已就绪，先缓存数据，避免首帧 IDR 被丢弃 */
	if (!__atomic_load_n(&g_queue.inited, __ATOMIC_ACQUIRE))
		return -1;
	return queue_push_stamped(data, len, src_seq, arrival_us, phone_ticks);
}

int carplay_display_feed_h264(const char *data, int len)
{
	return carplay_display_feed_h264_stamped(data, len, 0ULL, cp_now_us(), 0ULL);
}

void carplay_display_set_rect(int x, int y, int width, int height)
{
	VO_VIDEO_LAYER_ATTR_S layer_attr;
	if (!g_ctx.running)
		return;
	
	pthread_mutex_lock(&g_ctx.rect_mutex);
	g_ctx.disp_x = x;
	g_ctx.disp_y = y;
	if (width > 0)  g_ctx.disp_width  = width;
	if (height > 0) g_ctx.disp_height = height;
	pthread_mutex_unlock(&g_ctx.rect_mutex);

	memset(&layer_attr, 0, sizeof(layer_attr));
	AW_MPI_VO_GetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	layer_attr.stDispRect.X = x;
	layer_attr.stDispRect.Y = y;
	layer_attr.stDispRect.Width  = width  > 0 ? width  : g_ctx.disp_width;
	layer_attr.stDispRect.Height = height > 0 ? height : g_ctx.disp_height;
	ERRORTYPE ret = AW_MPI_VO_SetVideoLayerAttr(g_ctx.vo_layer, &layer_attr);
	printf("[carplay_display] set_rect layer=%d (%d,%d,%dx%d) ret=0x%x\n",
	       g_ctx.vo_layer, x, y, layer_attr.stDispRect.Width, layer_attr.stDispRect.Height, ret);
}

/* 报警换边只移动分屏层。手机内容区仍是同一档，保留当前显示或待显示状态。 */
static void cp_position_split_layer(int proj_on_right)
{
	VO_VIDEO_LAYER_ATTR_S la;
	ERRORTYPE ret = AW_MPI_VO_GetVideoLayerAttr(g_split_vo.layer, &la);
	if (ret == SUCCESS) {
		la.stDispRect.X = 0;
		la.stDispRect.Y = proj_on_right ? 0 : CP_SPLIT_VO_H;
		la.stDispRect.Width  = CP_SPLIT_VO_W;
		la.stDispRect.Height = CP_SPLIT_VO_H;
		ret = AW_MPI_VO_SetVideoLayerAttr(g_split_vo.layer, &la);
	}
	if (ret != SUCCESS)
		printf("[bsd_split] position failed right=%d ret=0x%x\n", proj_on_right, ret);
}

void carplay_display_set_split(int enable, int line, int proj_on_right)
{
	int use_va = g_va_mode && zlink_client_viewarea_enabled();
	enable = enable ? 1 : 0;
	if (line <= 0 || line >= LVGL_LOGICAL_W)
		line = LVGL_LOGICAL_W / 2;
	pthread_mutex_lock(&g_split_show_mutex);
	__atomic_store_n(&g_split_line, line, __ATOMIC_RELAXED);
	__atomic_store_n(&g_split_proj_right, proj_on_right ? 1 : 0, __ATOMIC_RELEASE);
	if (!g_ctx.running) {
		pthread_mutex_unlock(&g_split_show_mutex);
		printf("[bsd_split] projection split=%d ignored (not running)\n", enable);
		return;
	}
	enable = enable && g_split_vo.ready;
	int was_split = __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE);
	if (g_aa_mode && !enable && !was_split) {
		pthread_mutex_unlock(&g_split_show_mutex);
		return;
	}
	if (enable && was_split) {
		cp_position_split_layer(proj_on_right);
		printf("[bsd_split] move only right=%d pending=%d\n", proj_on_right,
		       __atomic_load_n(&g_split_show_pending, __ATOMIC_ACQUIRE));
		pthread_mutex_unlock(&g_split_show_mutex);
		return;
	}
	int full_pending = __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE);

	/* 首次进入先隐藏两层，等层 B 收到本轮有效帧后再 Show。 */
	if (enable) {
		cp_position_split_layer(proj_on_right);
		AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
		AW_MPI_VO_HideChn(g_split_vo.layer, g_split_vo.chn);
		/* 2026-11-30：进入分屏时把"投屏应可见"置 1。
		 * 否则"全屏后视(video_visible=0) → 切分屏 → 退出"这条路径里
		 * video_visible 一直是 0，退出时 cp_maybe_show_layer 会拒绝恢复显示 → 黑屏。
		 * 层 A 在这里已被 Hide，置 1 不会让 A 提前显示。 */
		__atomic_store_n(&g_projection_visible, 1, __ATOMIC_RELEASE);
		__atomic_store_n(&g_proj_show_pending, 0, __ATOMIC_RELEASE);
		/* 2026-12-02 修正：不要先显示层 B 的缓存帧。
		 * 层 B 缓冲里是“上一次分屏”的旧画面（可能是几秒前），先 Show 会让用户
		 * 看到旧画面一闪（现场日志 `split show cached frame` 后紧跟新帧）。
		 * 客户要求“宁可黑一下，不显示旧图像”，所以一律等切换后的新帧再 Show
		 * （判据见 cp_maybe_show_layer）。 */
		__atomic_store_n(&g_split_show_pending, 1, __ATOMIC_RELEASE);
		/* A 停显后不再回调，清掉残留占用标记，否则切回来会卡在等缓冲 */
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		for (int i = 0; i < 3; i++)
			g_ctx.g2d_dst_in_use[i] = 0;
		pthread_cond_broadcast(&g_ctx.g2d_use_cond);
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		printf("[bsd_split] projection -> split layer %d (canvas %dx%d, %s half)\n",
		       g_split_vo.layer, g_split_canvas_w, g_split_canvas_h,
		       proj_on_right ? "right" : "left");
	} else {
		/* 退出分屏必须显式恢复 A 层满屏矩形（否则会沿用半屏窗口）。 */
		carplay_display_set_rect(g_full_disp_x, g_full_disp_y,
		                         g_full_disp_w, g_full_disp_h);
		if (g_split_vo.ready)
			AW_MPI_VO_HideChn(g_split_vo.layer, g_split_vo.chn);
		/* 2026-12-02 修正：退出分屏也不直接显示层 A 的缓存帧。
		 * 分屏期间层 A 不更新，缓存内容是“进入分屏前”的画面，直接 Show 会
		 * 让用户看到旧画面一闪。等 display 线程写入切换后的新帧再恢复显示
		 * （与分屏共用 cp_maybe_show_layer 的关键包和停帧判据）。 */
		AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
		__atomic_store_n(&g_split_show_pending, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&g_proj_show_pending, 1, __ATOMIC_RELEASE);
		g_split_vo.in_use[0] = 0;
		g_split_vo.in_use[1] = 0;
		g_split_vo.in_use[2] = 0;
		/* 2026-11-30 黑屏修复：分屏期间层 A 停显，VO 回调不再回收它的缓冲，
		 * g2d_dst_in_use 会残留 1 → redraw 判定"dst busy"直接跳过补帧，
		 * 手机静止时就会一直黑。这里与进入分屏分支一致，清掉残留占用。 */
		pthread_mutex_lock(&g_ctx.g2d_use_mutex);
		for (int i = 0; i < 3; i++)
			g_ctx.g2d_dst_in_use[i] = 0;
		pthread_cond_broadcast(&g_ctx.g2d_use_cond);
		pthread_mutex_unlock(&g_ctx.g2d_use_mutex);
		printf("[bsd_split] projection -> full layer %d (%dx%d) split_req=%d ready=%d\n",
		       g_ctx.vo_layer, g_full_disp_w, g_full_disp_h, enable, g_split_vo.ready);
	}

	/* display 线程读到新布局时，对应的 pending 必须已经就绪。 */
	__atomic_store_n(&g_split_enable, enable, __ATOMIC_RELEASE);
	/* 在同一把锁内发布目标和请求，防止退出后补发过期的分屏请求。 */
	cp_request_layout_locked(use_va, enable, full_pending);
	if (g_aa_mode) {
		g_aa_layout_us = cp_now_us();
		__atomic_store_n(&g_aa_trace_left, 12, __ATOMIC_RELAXED);
		zlink_client_set_aa_split(enable);
	}
	pthread_mutex_unlock(&g_split_show_mutex);

	/* 唤醒 display 线程立即处理（不做缓存补帧：宁可黑一下，也不显示旧画面）。
	 * 显示时机由 cp_maybe_show_layer 的 pending 判据控制。 */
	pthread_mutex_lock(&g_fq.mutex);
	pthread_cond_signal(&g_fq.cond);
	pthread_mutex_unlock(&g_fq.mutex);
}

int carplay_display_is_running(void)
{
	return (g_ctx.running && g_ctx.vo_chn_created) ? 1 : 0;
}

/* 2026-11-25 分屏专用层是否可用（创建成功且未被销毁）。
 * 不可用时调用方应退回全屏后视，而不是半屏布局。 */
int carplay_display_split_ready(void)
{
	return g_split_vo.ready;
}

/* 后视期间停显投屏，解码与送帧继续。调用方持有 g_split_show_mutex。 */
static int cp_set_video_visible_locked(int visible)
{
	ERRORTYPE ret;

	/* 无通道时也要记录接管和解除，两者都可能发生在重连之前。 */
	__atomic_store_n(&g_projection_visible, !!visible, __ATOMIC_RELEASE);
	if (!g_ctx.running || !g_ctx.vo_chn_created) {
		printf("[bsd_split] remember projection visible=%d before create\n", !!visible);
		return 0;
	}

	if (!visible) {
		/* 全屏后视只禁止 Show。保留未完成的切档，避免收起时直显旧缓存。 */
		ret = AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
		if (ret != SUCCESS) {
			printf("[carplay_display] set video visible=0 fail layer=%d chn=%d ret=0x%x\n",
			       g_ctx.vo_layer, g_ctx.vo_chn, ret);
			return -1;
		}
		return 0;
	}

	/* visible=1（后视收起 / 恢复全屏投屏）：
	 * 2026-11-30 不再"缓冲尺寸对就直接 Show"——分屏退出时 g2d_dst 可能刚被 rebuild，
	 * 或内容还是旧档位的帧，直接显示会闪绿幕/黑边。
	 * 这里**不更新** g_switch_us：全屏后视期间没有切档，层 A 缓冲一直是当前全屏内容，
	 * 沿用上一次切换时刻即可立即显示；若刚从分屏退出，set_split(0) 已经设过切换时刻，
	 * 保护窗口仍然生效（旧帧被丢弃）。
	 * 之前在这里重设 switch_us → 后视收起后整段窗口内的帧都被丢弃，
	 * 手机静止时没有新帧，表现为"退出后长时间不显示投屏"。 */
	printf("[carplay_display] set_video_visible(1) alloc=%d dst=%dx%d pending=%d\n",
	       g_ctx.g2d_dst_allocated,
	       (int)g_ctx.g2d_dst[0].VFrame.mWidth, (int)g_ctx.g2d_dst[0].VFrame.mHeight,
	       __atomic_load_n(&g_proj_show_pending, __ATOMIC_RELAXED));
	/* 2026-11-30 后视收起：层 A 缓冲里就是"当前应显示的全屏画面"——
	 * 停显期间 display 线程一直在写它（video_visible=0 只是不显示，不是不写），
	 * 所以尺寸是 480x960 时可以直接显示，不必等"切换后的新帧"。
	 * 之前一律等新帧 → 手机静止时没有新帧 → 退出后长时间黑屏（现场问题）。 */
	{
		/* 只在"没有待处理的切换"时才允许直显缓存：
		 *   - 纯全屏后视退出：进入前没有 pending → 直显当前全屏画面
		 *   - 分屏退出后收起后视：set_split(0) 刚设过 pending → 不能直显，
		 *     否则显示的是分屏前的旧全屏帧（现场"分屏回全屏闪一下"就是这个） */
		int ok = g_ctx.g2d_dst_allocated &&
		         __atomic_load_n(&g_proj_show_pending, __ATOMIC_ACQUIRE) == 0 &&
		         (int)g_ctx.g2d_dst[0].VFrame.mWidth == 480 &&
		         (int)g_ctx.g2d_dst[0].VFrame.mHeight == 960;
		if (ok) {
			__atomic_store_n(&g_proj_show_pending, 0, __ATOMIC_RELEASE);
			ret = AW_MPI_VO_ShowChn(g_ctx.vo_layer, g_ctx.vo_chn);
			printf("[carplay_display] projection restore visible (cached 480x960)\n");
			if (ret != SUCCESS) {
				printf("[carplay_display] set video visible=1 fail layer=%d chn=%d ret=0x%x\n",
				       g_ctx.vo_layer, g_ctx.vo_chn, ret);
				return -1;
			}
			return 0;
		}
	}

	/* 尺寸还没对齐（切档未完成）：停显等有效帧 */
	ret = AW_MPI_VO_HideChn(g_ctx.vo_layer, g_ctx.vo_chn);
	__atomic_store_n(&g_proj_show_pending, 1, __ATOMIC_RELEASE);
	pthread_mutex_lock(&g_fq.mutex);
	pthread_cond_signal(&g_fq.cond);
	pthread_mutex_unlock(&g_fq.mutex);
	if (ret != SUCCESS) {
		printf("[carplay_display] set video visible=%d fail layer=%d chn=%d ret=0x%x\n",
		       visible, g_ctx.vo_layer, g_ctx.vo_chn, ret);
		return -1;
	}
	return 0;
}

int carplay_display_set_video_visible(int visible)
{
	pthread_mutex_lock(&g_split_show_mutex);
	int ret = cp_set_video_visible_locked(visible);
	pthread_mutex_unlock(&g_split_show_mutex);
	return ret;
}

void carplay_display_destroy(void)
{
	printf("##%s:%d\n", __func__, __LINE__);
	if (cp_transition_lock() != 0)
		return;   /* 等锁超时：放弃本次拆除，保证 LVGL 主线程不被拖死 */
	if (!g_ctx.running) {
		cp_transition_unlock();
		return;
	}
	pthread_mutex_lock(&g_split_show_mutex);
	g_ctx.running = 0;
	/* 退回主页可能只销毁显示而保留 AA 会话，再次进入应为全屏。 */
	if (g_aa_mode && __atomic_load_n(&g_split_enable, __ATOMIC_ACQUIRE))
		zlink_client_set_aa_split(0);
	pthread_mutex_unlock(&g_split_show_mutex);
	/* destroy 后触摸事件直接丢弃，不再进入外部库（libzlink_touch_event） */
	__atomic_store_n(&g_touch_session_w, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_touch_session_h, 0, __ATOMIC_RELEASE);
#if CP_USE_FFMPEG_DECODER
	g_ffmpeg_pool_running = 0;
	pthread_mutex_lock(&g_ffmpeg_pool_sync.mutex);
	pthread_cond_broadcast(&g_ffmpeg_pool_sync.cond);
	pthread_mutex_unlock(&g_ffmpeg_pool_sync.mutex);
#endif

	/* Wake display thread if it's waiting for VO buffer release. */
	pthread_mutex_lock(&g_ctx.g2d_use_mutex);
	for (int i = 0; i < 3; i++)
		g_ctx.g2d_dst_in_use[i] = 0;
	pthread_cond_broadcast(&g_ctx.g2d_use_cond);
	pthread_mutex_unlock(&g_ctx.g2d_use_mutex);

	queue_fini();
	fq_shutdown();
	pthread_join(g_ctx.decode_tid, NULL);
	pthread_join(g_ctx.display_tid, NULL);
	queue_destroy();

	/* Drain any remaining frames in frame_queue */
	pthread_mutex_lock(&g_fq.mutex);
	while (g_fq.count > 0) {
		fq_item_t old = g_fq.slot[g_fq.head];
		g_fq.head = (g_fq.head + 1) % FRAME_QUEUE_CAP;
		g_fq.count--;
		decoder_release_frame(&old.frame);
	}
	pthread_mutex_unlock(&g_fq.mutex);
	fq_destroy();

	carplay_vo_cleanup();
#if CP_USE_FFMPEG_DECODER
	carplay_ffmpeg_decoder_flush(g_ctx.ffmpeg_dec);
	carplay_ffmpeg_decoder_destroy(g_ctx.ffmpeg_dec);
	g_ctx.ffmpeg_dec = NULL;
#else
	AW_MPI_VDEC_StopRecvStream(g_ctx.vdec_chn);
	AW_MPI_VDEC_DestroyChn(g_ctx.vdec_chn);
	if (g_ctx.stream_buf_phy)
		AW_MPI_SYS_MmzFree(g_ctx.stream_buf_phy, g_ctx.stream_buf_vir);
#endif

	g2d_free_dst();
#if CP_USE_FFMPEG_DECODER
	ffmpeg_pool_destroy();
#endif

	g_ctx.session_width = g_ctx.session_height = 0;
	pthread_mutex_destroy(&g_ctx.rect_mutex);
	pthread_mutex_destroy(&g_ctx.g2d_use_mutex);
	pthread_cond_destroy(&g_ctx.g2d_use_cond);
	cp_transition_unlock();
}


void carplay_touch_send(void)

{
	touch_apply_and_send(carplay_touch_screen_x, carplay_touch_screen_y, carplay_touch_screen_down);
}

void carplay_touch_send_xy(int screen_x, int screen_y, int is_touch_down)
{
	// printf("%s:%d\n", __func__, __LINE__);
	// printf("%s:%d  x:%d,y:%d,touch:%d\n", __func__, __LINE__, screen_x, screen_y, is_touch_down);
	long long t0 = cp_now_us();
	touch_apply_and_send(screen_x, screen_y, is_touch_down);
	// if (is_touch_down || cpd_touch_recently_active()) {
	// 	pthread_mutex_lock(&g_fq.mutex);
	// 	pthread_cond_signal(&g_fq.cond);
	// 	pthread_mutex_unlock(&g_fq.mutex);
	// }
	if ((g_frame_seq % (unsigned long long)CPD_PERF_SAMPLE_N()) == 0ULL) {
		CPD_LOG("touch_send_xy", "x=%d y=%d down=%d cost_us=%lld",
		        screen_x, screen_y, is_touch_down, cp_now_us() - t0);
	}
}

#endif /* ENABLE_CARPLAY */
