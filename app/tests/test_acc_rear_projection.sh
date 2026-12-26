#!/bin/sh
# ACC round 54: full rear view is active before wireless projection reconnects.
set -eu
cd "$(dirname "$0")/.."
src=${1:-runcarplay/src/carplay_display/carplay_display.c}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sed -n '/^static int g_projection_visible =/p;
  /^void carplay_display_set_split(/,/^}/p;
  /^static int cp_set_video_visible_locked(/,/^}/p;
  /^int carplay_display_set_video_visible(/,/^}/p' "$src" > "$tmp/impl.inc"
sed -n '/if (carplay_split_vo_create() != 0)/,/if (pthread_create(&g_ctx.decode_tid/{
  /if (pthread_create/d; p
}' "$src" > "$tmp/create.inc"
cat > "$tmp/test.c" <<'EOF'
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#define SUCCESS 0
#define LVGL_LOGICAL_W 1440
typedef int ERRORTYPE;
static pthread_mutex_t g_split_show_mutex=PTHREAD_MUTEX_INITIALIZER;
static struct {
    int running, vo_chn_created, vo_layer, vo_chn, g2d_dst_allocated;
    struct {struct {int mWidth,mHeight;} VFrame;} g2d_dst[1];
    int g2d_dst_in_use[3];
    pthread_mutex_t g2d_use_mutex;
    pthread_cond_t g2d_use_cond;
} g_ctx={.vo_layer=2,.g2d_use_mutex=PTHREAD_MUTEX_INITIALIZER,
         .g2d_use_cond=PTHREAD_COND_INITIALIZER};
static struct {pthread_mutex_t mutex; pthread_cond_t cond;}
    g_fq={PTHREAD_MUTEX_INITIALIZER,PTHREAD_COND_INITIALIZER};
static struct {int ready,layer,chn,in_use[3];} g_split_vo={.ready=1,.layer=4};
static int g_split_enable,g_split_line,g_split_proj_right,g_proj_show_pending,g_split_show_pending;
static int g_aa_mode,g_va_mode,g_aa_trace_left,g_aa_layout_us;
static int g_split_canvas_w=640,g_split_canvas_h=640,g_full_disp_w=720,g_full_disp_h=1440;
static int hidden,fail,shows;
static int AW_MPI_VO_HideChn(int l,int c){
    assert(g_ctx.vo_chn_created && !c);
    if (l==2 && !fail) hidden=1;
    return fail;
}
static int AW_MPI_VO_ShowChn(int l,int c){
    assert(g_ctx.running && l==2 && !c);
    shows++;
    hidden=0;
    return SUCCESS;
}
#define carplay_split_vo_create() 0
#define zlink_client_viewarea_enabled() 1
#define cp_position_split_layer(...) ((void)0)
#define cp_request_layout_locked(a,b,c) ((void)(a),(void)(b),(void)(c))
#define carplay_display_set_rect(...) ((void)0)
#define cp_now_us() 1
#define zlink_client_set_aa_split(...) ((void)0)
#include "impl.inc"

static int reconnect(void){
    int ret=0;
    g_ctx.running=hidden=g_split_enable=g_split_show_pending=g_proj_show_pending=0;
    g_ctx.vo_chn_created=1;
    g_ctx.g2d_dst_allocated=0;
#include "create.inc"
    return ret;
err_cleanup:
    g_ctx.vo_chn_created=0;
    return -1;
}
int main(void){
    assert(g_projection_visible && !reconnect() && !hidden);
    g_ctx.running=g_ctx.vo_chn_created=0;
    carplay_display_set_video_visible(0);
    assert(!reconnect() && hidden && !g_projection_visible);
    assert(!reconnect() && hidden && !shows);
    g_ctx.g2d_dst_allocated=1;
    g_ctx.g2d_dst[0].VFrame.mWidth=480;
    g_ctx.g2d_dst[0].VFrame.mHeight=960;
    assert(!carplay_display_set_video_visible(1) && !hidden && shows==1);

    g_ctx.running=g_ctx.vo_chn_created=0;
    carplay_display_set_video_visible(0);
    carplay_display_set_video_visible(1);
    assert(!reconnect() && !hidden);
    assert(!carplay_display_set_video_visible(0) && hidden);
    assert(!carplay_display_set_video_visible(1) && hidden && g_proj_show_pending);
    assert(!carplay_display_set_video_visible(0));
    fail=1;
    assert(reconnect()==-1 && !g_ctx.running);
    fail=0;
    assert(!reconnect() && hidden);
    carplay_display_set_split(1,720,1);
    assert(g_projection_visible && hidden && g_split_show_pending);
    assert(!reconnect() && !hidden && shows==1);
    puts("PASS ACC rear before projection, reconnect, cached/early release, hide failure, split");
}
EOF
cc -std=c11 -pthread -Wall -Wextra -Werror "$tmp/test.c" -o "$tmp/test"
"$tmp/test"
