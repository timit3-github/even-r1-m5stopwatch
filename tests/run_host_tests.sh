#!/bin/sh
# SPDX-License-Identifier: BSL-1.0
# Copyright (c) 2026 even-r1-esp32s3 contributors.
set -eu
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d)
trap 'rm -rf "$test_dir"' EXIT HUP INT TERM
# Keep test binaries outside the deliverable project.
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_wire.c tests/test_wire.c -o "$test_dir/wire"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_legacy.c tests/test_legacy.c -o "$test_dir/legacy"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_legacy.c tests/test_ch1.c -o "$test_dir/ch1"
cc -std=c11 -Wall -Wextra -Werror -I include -DR1_G2_DIAG=1 src/r1_legacy.c tests/test_ch1.c -o "$test_dir/ch1_diag"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_inputs.c tests/test_inputs.c -o "$test_dir/inputs"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_inputs.c src/r1_input_queue.c tests/test_chord.c -o "$test_dir/chord"
cc -std=c11 -Wall -Wextra -Werror -I tests/haptic_stubs -I include tests/test_haptic.c -o "$test_dir/haptic"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_battery_math.c tests/test_battery.c -o "$test_dir/battery"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_inputs.c src/r1_touch_gesture.c tests/test_touch.c -o "$test_dir/touch"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_idle.c src/r1_inputs.c tests/test_idle.c -o "$test_dir/idle"
cc -std=c11 -Wall -Wextra -Werror -I include src/r1_usb_power.c tests/test_usb_power.c -o "$test_dir/usb_power"
"$test_dir/wire"
"$test_dir/legacy"
"$test_dir/ch1"
"$test_dir/ch1_diag"
"$test_dir/inputs"
"$test_dir/chord"
"$test_dir/haptic"
"$test_dir/battery"
"$test_dir/touch"
"$test_dir/idle"
"$test_dir/usb_power"
