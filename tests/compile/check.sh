#!/bin/bash
# Compile check of the Zephyr code (gun, vest, IR layer, bench program)
# against stand-in headers in stubs/. Catches typos, wrong types and missing
# declarations without the nRF Connect SDK. It is not a build: the stubs only
# declare what this code uses, and nothing is linked.
#   tests/compile/check.sh
cd "$(dirname "$0")/../.." || exit 1
ST=tests/compile/stubs
C="cc -fsyntax-only -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers
   -Wno-unused-function -Wno-unused-const-variable -Wno-unused-variable -I$ST -Icommon/include"
fail=0
run() { echo "== $1"; shift; $C "$@" || fail=1; }

run "ir_hw: 1 LED, 3 sensors, nRF52" -DZS_HAS_ir_pwm=1 -DZS_HAS_ir_led_gpios=1 -DZS_LEN_ir_led_gpios=1 \
    -DZS_HAS_ir_timer=1 -DZS_HAS_ir_sensor_gpios=1 -DZS_LEN_ir_sensor_gpios=3 -DZS_ir_carrier_hz=57600 \
    -DCONFIG_SOC_SERIES_NRF52X common/src/ir_hw.c
run "ir_hw: 4 LEDs, no sensor" -DZS_HAS_ir_pwm=1 -DZS_HAS_ir_led_gpios=1 -DZS_LEN_ir_led_gpios=4 \
    -DZS_HAS_ir_timer=0 -DZS_HAS_ir_sensor_gpios=0 -DZS_ir_carrier_hz=38000 common/src/ir_hw.c
run "ir_hw: none" -DZS_HAS_ir_pwm=0 -DZS_HAS_ir_led_gpios=0 -DZS_HAS_ir_timer=0 -DZS_HAS_ir_sensor_gpios=0 \
    -DZS_ir_carrier_hz=38000 common/src/ir_hw.c
for accel in 0 1; do
    for f in main ble_vest mesh ble_phone game_state; do
        run "emitter/$f.c (accelerometer $accel)" -DZS_STATUS_okay=$accel -Iemitter/src emitter/src/$f.c
    done
done
for f in main vest_ble; do
    run "reciever/$f.c" -Ireciever/src reciever/src/$f.c
done
run "bench/ir_bench" bench/ir_bench/src/main.c
[ $fail = 0 ] && echo "all compiled" || echo "FAILED"
exit $fail
