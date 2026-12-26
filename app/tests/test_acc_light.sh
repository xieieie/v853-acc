#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
touch "$tmp/lvgl_system.h" "$tmp/zlink_client.h"
cc -std=gnu11 -pthread -I"$tmp" -x c -o "$tmp/light" - <<'EOF'
#include <assert.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
typedef enum { AA_NONE, AA_DAY, AA_NIGHT } AA_MAPMODE;
static int zlink_client_is_session_started(void) { return 0; }
static AA_MAPMODE zlink_get_aa_map_mode(void) { return AA_NONE; }
static void zlink_set_aa_map_mode(AA_MAPMODE mode) { assert(0); }
static const char *sample;
static int selections;
static int mock_open(const char *path, int flags, ...) { return 10; }
static int mock_close(int fd) { return 0; }
static ssize_t mock_read(int fd, void *buf, size_t n) {
    assert(strlen(sample) <= n);
    memcpy(buf, sample, strlen(sample));
    return strlen(sample);
}
static ssize_t mock_write(int fd, const void *buf, size_t n) {
    const char *expected = selections++ % 2 ? "2\n" : "gpadc2,1\n";
    assert(n == strlen(expected) && !memcmp(buf, expected, n));
    return n;
}
static int mock_delay(useconds_t delay);
#define open mock_open
#define close mock_close
#define read mock_read
#define write mock_write
#define usleep mock_delay
#include "lvgl-gui/ui/generated/gpadc_gpio/lightPerception.c"
static int mock_delay(useconds_t delay) {
    if (delay == 50000 && selections == 4) sample = "1130\n";
    if (delay == 300000) LightThreadFlag = false;
    return 0;
}
int main(void) {
    sample = "1800001\n";
    assert(sample_light() && getGpadcVol() < 0);
    sample = "1120\n";
    assert(!sample_light() && getGpadcVol() == 1120);
    const char *bad[] = {"1800001\n", "1801", "-1", "", "oops", "1700x"};
    for (int i = 0; i < 6; ++i) {
        sample = bad[i];
        assert(sample_light() && getGpadcVol() == 1120);
    }
    sample = "1800001\n";
    LightThreadFlag = true;
    GpadcVoltageValueThread(NULL);
    assert(selections == 4 && getGpadcVol() == 1130);
    sample = "1700\n";
    assert(!sample_light() && getGpadcVol() == 1700);
}
EOF
"$tmp/light"
