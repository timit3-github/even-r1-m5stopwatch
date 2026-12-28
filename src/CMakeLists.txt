# SPDX-License-Identifier: BSL-1.0
# Copyright (c) 2026 even-r1-esp32s3 contributors.
idf_component_register(SRCS "main.c" "r1_wire.c" "r1_legacy.c" "r1_inputs.c" "r1_input_queue.c" "r1_haptic.c" "r1_idle.c" "r1_battery.c" "r1_battery_math.c" "r1_usb_power.c" "r1_i2c.c" "r1_touch.c" "r1_touch_gesture.c" INCLUDE_DIRS "." "../include" REQUIRES bt nvs_flash driver esp_timer esp_driver_i2c esp_pm esp_driver_usb_serial_jtag)
if(R1_G2_DIAG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE R1_G2_DIAG=1)
endif()
