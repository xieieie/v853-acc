#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# Only board/GUI headers are mocked. Use the production ACC code, including its timers.
for header in common gui_guider lvgl_main zlink_client lightPerception GPS tf_card; do
    ln -s /dev/null "$tmp/$header.h"
done
cc -std=gnu11 -pthread -I"$tmp" -Wall -Wextra -Werror tests/test_acc_standby.c -o "$tmp/test-acc"
"$tmp/test-acc"
