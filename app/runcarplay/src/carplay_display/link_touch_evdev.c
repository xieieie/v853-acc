#ifdef ENABLE_CARPLAY

#include "link_touch_evdev.h"
#include <stdbool.h>
extern bool accBacklightOff(void);
#include "carplay_display.h"
#include "zlink_client.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "carplay_thread_prio.h"

#ifndef LINK_TOUCH_EVDEV_FALLBACK
#define LINK_TOUCH_EVDEV_FALLBACK "/dev/input/touchscreen"
#endif
#ifndef LINK_TOUCH_EVDEV_DEFAULT
#define LINK_TOUCH_EVDEV_DEFAULT "/dev/input/event0"
#endif

#define LINK_TOUCH_SWAP_AXES 0

#define LINK_TOUCH_LOGICAL_W 1440
#define LINK_TOUCH_LOGICAL_H 720

#define LINK_TOUCH_NOISE_FILTER_TIME_MS 100

static int g_disp_hor = 1440;
static int g_disp_ver = 720;
static int g_disp_rot; 

#define TOUCH_MOVE_THRESHOLD_DEFAULT 3

#define ST_REL 0
#define ST_PR  1

static pthread_mutex_t g_touch_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_touch_active;
static int g_tracking;
static int g_seq_x;
static int g_seq_y;
/* set_active(0) 时只置该标志，由触摸线程补发抬起事件：
 * LVGL 线程不在锁内/外调用 libzlink_touch_event，避免外部库阻塞拖死 UI。 */
static volatile int g_pending_release;

static int g_evdev_fd = -1;
static int g_evdev_root_x;
static int g_evdev_root_y;
static int g_evdev_button = ST_REL;
static long long g_last_event_time_ms;
static int g_last_valid_x;
static int g_last_valid_y;
static int g_touch_move_threshold = TOUCH_MOVE_THRESHOLD_DEFAULT;
static int g_touch_move_threshold_sq = TOUCH_MOVE_THRESHOLD_DEFAULT * TOUCH_MOVE_THRESHOLD_DEFAULT;

static pthread_t g_thread;
static int g_thread_started;
static unsigned long long g_touch_seq;
static unsigned long long g_noise_filter_release_cnt;
static unsigned long long g_move_suppress_cnt;
static long long g_batch_first_event_us;
static long long g_last_touch_emit_us;
static long long g_last_poll_wakeup_us;

#if CP_PERF_COMPILE
#define CPT_PERF_ENABLED() zlink_client_perf_is_enabled()
#define CPT_PERF_SAMPLE_N() zlink_client_perf_sample_n()
#define CPT_PERF_WARN_US() zlink_client_perf_warn_us()
#define CPT_PERF_SESSION_ID() zlink_client_perf_get_session_id()
#else
#define CPT_PERF_ENABLED() 0
#define CPT_PERF_SAMPLE_N() 1
#define CPT_PERF_WARN_US() 20000
#define CPT_PERF_SESSION_ID() 0U
#endif
static touch_callback_t g_touch_cb = NULL;

static void touch_event_handler(void);
static long long link_touch_now_us(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000000LL + (long long)tv.tv_usec;
}

static long long link_touch_now_ms(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
}

#if CP_PERF_COMPILE
static long long link_touch_tid(void)
{
	return (long long)syscall(SYS_gettid);
}
#endif

#define CPT_LOG(stage, fmt, ...) \
	do { \
		if (CPT_PERF_ENABLED()) { \
			printf("[cp_perf] ts_us=%lld tid=%lld stage=%s sid=%u " fmt "\n", \
			       link_touch_now_us(), link_touch_tid(), stage, CPT_PERF_SESSION_ID(), ##__VA_ARGS__); \
		} \
	} while (0)

static void link_touch_load_tuning(void)
{
	const char *mv = getenv("LINK_TOUCH_MOVE_THRESHOLD");
	const char *nf = getenv("LINK_TOUCH_NOISE_FILTER_MS");

	if (mv && mv[0] != '\0') {
		int v = atoi(mv);
		if (v >= 1 && v <= 20) {
			g_touch_move_threshold = v;
			g_touch_move_threshold_sq = v * v;
		}
	}
	if (nf && nf[0] != '\0') {
		int v = atoi(nf);
		if (v >= 0 && v <= 200) {
		}
	}
	printf("link_touch tuning: move_threshold=%dpx noise_filter=%dms\n",
	       g_touch_move_threshold, LINK_TOUCH_NOISE_FILTER_TIME_MS);
}

static int open_link_evdev_fd(void)
{
	int fd;

	if (access(LINK_TOUCH_EVDEV_FALLBACK, F_OK) == 0)
		fd = open(LINK_TOUCH_EVDEV_FALLBACK, O_RDWR | O_NOCTTY | O_NONBLOCK);
	else
		fd = open(LINK_TOUCH_EVDEV_DEFAULT, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0) {
		perror("link_touch: open evdev");
		return -1;
	}
	return fd;
}

/* Same bounds as evdev_read() before LVGL rotation: drv->disp->driver->hor/ver_res */
static void clamp_physical(int *x, int *y)
{
	if (g_disp_hor <= 0 || g_disp_ver <= 0)
		return;
	if (*x < 0)
		*x = 0;
	if (*y < 0)
		*y = 0;
	if (*x >= g_disp_hor)
		*x = g_disp_hor - 1;
	if (*y >= g_disp_ver)
		*y = g_disp_ver - 1;
}

/* lvgl/src/core/lv_indev.c indev_pointer_proc — must stay in sync */
static void apply_lvgl_pointer_rotation(int *x, int *y)
{
	int rot = g_disp_rot;

	if (rot == 2 || rot == 3) {
		*x = g_disp_hor - *x - 1;
		*y = g_disp_ver - *y - 1;
	}
	if (rot == 1 || rot == 3) {
		int tmp = *y;
		*y = *x;
		*x = g_disp_ver - tmp - 1;
	}
}

static void clamp_logical_xy(int *x, int *y)
{
	if (*x < 0)
		*x = 0;
	if (*y < 0)
		*y = 0;
	if (*x >= LINK_TOUCH_LOGICAL_W)
		*x = LINK_TOUCH_LOGICAL_W - 1;
	if (*y >= LINK_TOUCH_LOGICAL_H)
		*y = LINK_TOUCH_LOGICAL_H - 1;
}

/* 待发送的触摸事件计划：锁内只算状态，锁外统一外调 */
typedef struct {
	int count;   /* 0 = 不发，2 = 成对发送（与原实现一致） */
	int x;
	int y;
	int down;
} touch_plan_t;

/* 锁内执行：只更新 g_tracking / g_seq_* 并算出待发事件，
 * 绝不在锁内调用外部库（libzlink_touch_event 可能长期阻塞）。 */
static void touch_plan_locked(int x, int y, int cur_pr, touch_plan_t *plan)
{
    if (accBacklightOff()) cur_pr = 0;
	plan->count = 0;
	plan->x = x;
	plan->y = y;
	plan->down = cur_pr ? 1 : 0;

	if (!g_touch_active)
		return;
	if (cur_pr) {
		if (!g_tracking) {
			clamp_logical_xy(&x, &y);
			g_seq_x = x;
			g_seq_y = y;
			g_tracking = 1;
			plan->count = 2;
			plan->x = x;
			plan->y = y;
		} else {
			int dx = x - g_seq_x;
			int dy = y - g_seq_y;
			int dist_sq = dx * dx + dy * dy;

			if (dist_sq > g_touch_move_threshold_sq) {
				clamp_logical_xy(&x, &y);
				g_seq_x = x;
				g_seq_y = y;
				plan->count = 2;
				plan->x = x;
				plan->y = y;
			} else {
				g_move_suppress_cnt++;
			}
		}
	} else {
		if (g_tracking) {
			clamp_logical_xy(&x, &y);
			g_tracking = 0;
			g_seq_x = x;
			g_seq_y = y;
			plan->count = 2;
			plan->x = x;
			plan->y = y;
			plan->down = 0;
		}
	}
}

/* 锁外执行：carplay_touch_send_xy → libzlink_touch_event，可能阻塞。
 * 抬起事件保留原实现的 2ms 间隔。 */
static void touch_out_send(const touch_plan_t *plan)
{
	if (plan->count <= 0)
		return;
	carplay_touch_send_xy(plan->x, plan->y, plan->down);
	if (!plan->down)
		usleep(2000);
	if (plan->count > 1)
		carplay_touch_send_xy(plan->x, plan->y, plan->down);
}

static void process_input_event(const struct input_event *in)
{
	if (in->type == EV_REL) {
		if (in->code == REL_X) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_y += in->value;
#else
			g_evdev_root_x += in->value;
#endif
		} else if (in->code == REL_Y) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_x += in->value;
#else
			g_evdev_root_y += in->value;
#endif
		}
		if (in->value != 0)
			g_evdev_button = ST_PR;
	} else if (in->type == EV_ABS) {
		if (in->code == ABS_X) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_y = in->value;
#else
			g_evdev_root_x = in->value;
#endif
		} else if (in->code == ABS_Y) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_x = in->value;
#else
			g_evdev_root_y = in->value;
#endif
		} else if (in->code == ABS_MT_POSITION_X) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_y = in->value;
#else
			g_evdev_root_x = in->value;
#endif
		} else if (in->code == ABS_MT_POSITION_Y) {
#if LINK_TOUCH_SWAP_AXES
			g_evdev_root_x = in->value;
#else
			g_evdev_root_y = in->value;
#endif
		} else if (in->code == ABS_MT_TRACKING_ID) {
			if (in->value == -1)
				g_evdev_button = ST_REL;
			else if (in->value >= 0)
				g_evdev_button = ST_PR;
		} else if (in->code == ABS_MT_TOUCH_MAJOR) {
			if (in->value == 0)
				g_evdev_button = ST_REL;
			else
				g_evdev_button = ST_PR;
		} else if (in->code == ABS_PRESSURE) {
			if (in->value == 0)
				g_evdev_button = ST_REL;
			else if (in->value > 0)
				g_evdev_button = ST_PR;
		}
	} else if (in->type == EV_KEY) {
		if (in->code == BTN_MOUSE || in->code == BTN_TOUCH || in->code == BTN_TOOL_FINGER) {
			if (in->value == 0)
				g_evdev_button = ST_REL;
			else if (in->value == 1)
				g_evdev_button = ST_PR;
		}
	}
}

static void check_and_force_release(long long now_ms)
{
	touch_plan_t plan;
	int force = 0;

	/* 参考 evdev.c 的超时释放逻辑 */
	if (g_evdev_button == ST_PR && (now_ms - g_last_event_time_ms) > LINK_TOUCH_NOISE_FILTER_TIME_MS) {
		plan.count = 0;
		pthread_mutex_lock(&g_touch_mutex);
		if (g_tracking) {
			/* g_last_valid_* 是旋转前的物理坐标。沿用最后发送的逻辑点，
			 * 否则右半投屏的抬起会落入左半后视区，整次点击无法结束。 */
			plan.count = 2;
			plan.x = g_seq_x;
			plan.y = g_seq_y;
			plan.down = 0;
			g_tracking = 0;
			g_noise_filter_release_cnt++;
			force = 1;
		}
		g_evdev_button = ST_REL;
		pthread_mutex_unlock(&g_touch_mutex);
		if (force) {
			CPT_LOG("force_release", "noise_timeout_ms=%lld seq=%llu",
			        now_ms - g_last_event_time_ms, g_touch_seq);
			touch_out_send(&plan);
		}
	}
}

static void emit_touch_state(void)
{
	long long now_ms = link_touch_now_ms();
	int current_state = g_evdev_button;
	int out_x, out_y;
	touch_plan_t plan;

	/* 先检查是否需要强制释放（参考 evdev.c） */
	check_and_force_release(now_ms);
	
	/* 重新获取状态，因为 check_and_force_release 可能改变了 g_evdev_button */
	current_state = g_evdev_button;

	if (current_state == ST_PR) {
		out_x = g_evdev_root_x;
		out_y = g_evdev_root_y;
	} else {
		out_x = g_last_valid_x;
		out_y = g_last_valid_y;
	}

	clamp_physical(&out_x, &out_y);
	apply_lvgl_pointer_rotation(&out_x, &out_y);
	clamp_logical_xy(&out_x, &out_y);

	pthread_mutex_lock(&g_touch_mutex);
	g_touch_seq++;
	touch_plan_locked(out_x, out_y, current_state, &plan);
	pthread_mutex_unlock(&g_touch_mutex);
	/* 外部库调用全部在锁外执行，libzlink_touch_event 阻塞时不占锁 */
	touch_out_send(&plan);
	
	long long now_us = link_touch_now_us();
	if ((g_touch_seq % (unsigned long long)CPT_PERF_SAMPLE_N()) == 0ULL) {
		long long pipeline_us = (g_batch_first_event_us > 0) ? (now_us - g_batch_first_event_us) : 0;
		long long emit_interval_us = (g_last_touch_emit_us > 0) ? (now_us - g_last_touch_emit_us) : 0;
		CPT_LOG("touch_emit", "seq=%llu state=%d x=%d y=%d pipeline_us=%lld noise_rel=%llu move_suppress=%llu",
		        g_touch_seq, current_state, out_x, out_y, pipeline_us,
		        g_noise_filter_release_cnt, g_move_suppress_cnt);
		if (emit_interval_us > 0) {
			CPT_LOG("touch_emit_interval", "seq=%llu interval_us=%lld", g_touch_seq, emit_interval_us);
		}
	}
	g_last_touch_emit_us = now_us;
	g_batch_first_event_us = 0;
}

/* 设备节点异常（热插拔/驱动复位）后自愈：close + reopen，线程不退出 */
static int link_touch_reopen_evdev(void)
{
	if (g_evdev_fd >= 0) {
		close(g_evdev_fd);
		g_evdev_fd = -1;
	}
	g_evdev_fd = open_link_evdev_fd();
	if (g_evdev_fd < 0)
		return -1;

	g_evdev_root_x = 0;
	g_evdev_root_y = 0;
	g_evdev_button = ST_REL;
	g_last_event_time_ms = link_touch_now_ms();
	printf("[link_touch] evdev reopened fd=%d\n", g_evdev_fd);
	return 0;
}

/* set_active(0) 置位的抬起事件由触摸线程补发（LVGL 线程零外调） */
static void flush_pending_release(void)
{
	touch_plan_t plan;

	if (!g_pending_release)
		return;

	plan.count = 0;
	pthread_mutex_lock(&g_touch_mutex);
	if (g_tracking) {
		plan.count = 2;
		plan.x = g_seq_x;
		plan.y = g_seq_y;
		plan.down = 0;
		g_tracking = 0;
	}
	g_pending_release = 0;
	pthread_mutex_unlock(&g_touch_mutex);
	touch_out_send(&plan);
}

static void *link_touch_thread_fn(void *arg)
{
    printf("[THREAD-MAP] link_touch_thread tid=%d\n", (int)syscall(SYS_gettid));
	(void)arg;
	carplay_set_self_sched_fifo_max("carplay_touch");
	struct pollfd pfd;
	struct input_event in;
	ssize_t n;
	int read_result;

	pfd.fd = g_evdev_fd;
	pfd.events = POLLIN;

	for (;;) {
		flush_pending_release();

		/* 节点不存在/打开失败：周期重试，主循环永不返回 */
		if (g_evdev_fd < 0) {
			if (link_touch_reopen_evdev() != 0) {
				usleep(200000);
				continue;
			}
			pfd.fd = g_evdev_fd;
		}

		long long poll_start_us = link_touch_now_us();
		int pr = poll(&pfd, 1, LINK_TOUCH_NOISE_FILTER_TIME_MS);
		long long now_ms = link_touch_now_ms();
		long long poll_wakeup_us = link_touch_now_us();
		
		if (g_last_poll_wakeup_us > 0 && CPT_PERF_ENABLED()) {
			long long interval = poll_wakeup_us - g_last_poll_wakeup_us;
			/* 2026-10-30：poll 超时本身就是 LINK_TOUCH_NOISE_FILTER_TIME_MS(100ms)，
			 * 用 CPT_PERF_WARN_US(20ms) 做阈值会把"手指没碰屏幕"的正常静默也刷出来
			 * （现场 443 条/20s，占日志 17%）。只在明显超过 poll 超时时才报。 */
			if (interval > 200000LL) {
				CPT_LOG("touch_poll_gap_warn", "interval_us=%lld", interval);
			}
		}
		g_last_poll_wakeup_us = poll_wakeup_us;
		check_and_force_release(now_ms);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			printf("[link_touch] poll error: %s, reopen evdev\n", strerror(errno));
			if (link_touch_reopen_evdev() == 0)
				pfd.fd = g_evdev_fd;
			continue;
		}
		
		if (pr == 0) {
			continue;
		}
		
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			printf("[link_touch] evdev error revents=0x%x, reopen evdev\n", pfd.revents);
			if (link_touch_reopen_evdev() == 0)
				pfd.fd = g_evdev_fd;
			continue;
		}

		if (!(pfd.revents & POLLIN))
			continue;

		while (1) {
			read_result = read(g_evdev_fd, &in, sizeof(struct input_event));
			
			if (read_result == (ssize_t)sizeof(in)) {
				g_last_event_time_ms = now_ms;
				
				if (in.type == EV_SYN && in.code == SYN_REPORT) {
					touch_event_handler();
					emit_touch_state();
				} else {
					process_input_event(&in);
					if (g_evdev_button == ST_PR) {
						g_last_valid_x = g_evdev_root_x;
						g_last_valid_y = g_evdev_root_y;
					}
				}
				continue;
			}
			
			if (read_result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
				
			if (read_result < 0) {
				printf("[link_touch] read error: %s, reopen evdev\n", strerror(errno));
				if (link_touch_reopen_evdev() == 0)
					pfd.fd = g_evdev_fd;
				break;
			}
			break;
		}
		
		if (CPT_PERF_ENABLED()) {
			long long loop_cost = link_touch_now_us() - poll_start_us;
			/* 2026-10-30：原来每批都打，滑动时 1546 条/20s（占日志 60%）。
			 * 只保留 >50ms 的异常批次，正常批次由 [carplay_perf] 的
			 * touch_*_ms 汇总体现。 */
			if (loop_cost > 50000LL) {
				CPT_LOG("touch_batch_slow", "cost_us=%lld", loop_cost);
			}
		}
	}

	/* 主循环永不返回，保留 return 消除编译器告警 */
	return NULL;
}

void carplay_link_touch_set_active(int active)
{
	if (active) {
		pthread_mutex_lock(&g_touch_mutex);
		g_touch_active = 1;
		pthread_mutex_unlock(&g_touch_mutex);
		/* 确保线程在跑：设备异常后线程可自愈，这里同时兜底重建 */
		carplay_link_touch_init();
		return;
	}

	pthread_mutex_lock(&g_touch_mutex);
	g_touch_active = 0;
	if (g_tracking)
		g_pending_release = 1;   /* 抬起事件交给触摸线程补发，LVGL 线程零外调 */
	pthread_mutex_unlock(&g_touch_mutex);
}

void carplay_link_touch_configure(int hor_res, int ver_res, int disp_rot)
{
	g_disp_hor = hor_res;
	g_disp_ver = ver_res;
	g_disp_rot = disp_rot;
}

void carplay_link_touch_init(void)
{
	if (g_thread_started)
		return;

	g_evdev_fd = open_link_evdev_fd();
	if (g_evdev_fd < 0)
		return;

	g_evdev_root_x = 0;
	g_evdev_root_y = 0;
	g_evdev_button = ST_REL;
	link_touch_load_tuning();
	g_last_event_time_ms = link_touch_now_ms();
	g_last_valid_x = 0;
	g_last_valid_y = 0;
	
	if (pthread_create(&g_thread, NULL, link_touch_thread_fn, NULL) != 0) {
		perror("link_touch: pthread_create");
		close(g_evdev_fd);
		g_evdev_fd = -1;
		return;
	}
	pthread_detach(g_thread);
	g_thread_started = 1;
}

void touch_event_cb_register(touch_callback_t cb){
	g_touch_cb = cb;
}



static void touch_event_handler(void)
{
    if (g_touch_cb) {
        g_touch_cb();
    }
}



#endif /* ENABLE_CARPLAY */

