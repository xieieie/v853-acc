#!/bin/sh
# Replay the physical key with the preview worker consuming the command immediately.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=${1:-lvgl-gui/ui/generated/gpadc_gpio/functionKey.c}
sed -n '/^static void leaveProjectionByKey(/,/^}/p
  /^static void switchPageEvent(/,/^    } else if(current_screen == guider_ui.screen &&/{
    /^    } else if(current_screen == guider_ui.screen &&/!p
  }' "$src" > "$tmp/key.inc"
echo '}}' >> "$tmp/key.inc"
cat > "$tmp/test.c" <<'EOF'
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
#define ENABLE_CARPLAY
typedef int lv_obj_t;
static struct {
    lv_obj_t *screen_link, *screen_carPlay, *screen_androidAuto, *screen_HiCar;
    lv_obj_t *screen_DVR, *screen;
    bool screen_carPlay_del, screen_androidAuto_del, screen_HiCar_del;
} guider_ui;
static lv_obj_t *active;
static int camera, running, requests, shown, popup, exits;
#define lv_scr_act() active
#define lv_obj_is_valid(obj) true
#define accBacklightOff() false
#define bsd_rear_view_dismiss_for_switch() ((void)0)
#define getFrontCameraState() false
#define getRearCameraState() camera
#define cameraDetectPopup() (++popup)
#define ui_load_scr_animation(ui, target, ...) (active = *(target))
#define zlink_client_video_focus_cb(on, data) (running = 0)
#define MPP_CMD_PREVIEW_REAR 1
static void link_ui_on_projection_exited(void) { running = 0; exits++; }
static void sendMppWorkCmd(int cmd) {
    assert(cmd == MPP_CMD_PREVIEW_REAR);
    requests++;
    if (!running) shown++;
}
#include "key.inc"
int main(void) {
    lv_obj_t pages[5];
    guider_ui.screen_carPlay = pages;
    guider_ui.screen_androidAuto = pages+1;
    guider_ui.screen_HiCar = pages+2;
    guider_ui.screen_DVR = pages+3;
    guider_ui.screen = pages+4;
    for (int i=0; i<3; ++i) for (camera=0; camera<=1; ++camera) {
        active = pages+i;
        running = 1;
        requests = shown = popup = exits = 0;
        switchPageEvent();
        assert(!running && exits == 1);
        assert(active == (camera ? guider_ui.screen_DVR : guider_ui.screen));
        assert(requests == camera && shown == camera);
        assert(popup == (!camera && i != 1));
    }
    puts("PASS: projection key exit and rear preview");
}
EOF
cc -std=c11 -Wall -Werror "$tmp/test.c" -o "$tmp/test"
"$tmp/test"
