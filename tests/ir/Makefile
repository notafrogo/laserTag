# Laptop tests for the IR message, the hit judge, tap/twist (no Zephyr), and
# the nrfx hardware layer ir_hw.c against stand-in nrfx functions (hwstub/).
#   make -C tests/ir
CC      ?= cc
CFLAGS  := -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
           -I../../common/include
OUT     := build
SRC     := ../../common/src/ir_code.c ../../common/src/shot_judge.c ../../common/src/gesture.c
HDR     := $(wildcard ../../common/include/*.h)

.PHONY: test clean
HWDEF   := -DHW_HAS_ir_pwm=1 -DHW_HAS_ir_led_gpios=1 -DHW_HAS_ir_timer=1 -DHW_HAS_ir_sensor_gpios=1
HWSRC   := hw_test.c ../../common/src/ir_hw.c ../../common/src/ir_code.c

test: $(OUT)/ir_test $(OUT)/hw_test_57k6 $(OUT)/hw_test_38k
	./$(OUT)/ir_test
	./$(OUT)/hw_test_57k6
	./$(OUT)/hw_test_38k

# Rev A layout: four LED level pins, two sensors, 57.6 kHz.
$(OUT)/hw_test_57k6: $(HWSRC) hwstub/hwstub.h $(HDR)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Ihwstub $(HWDEF) -DHW_LEN_ir_led_gpios=4 -DHW_LEN_ir_sensor_gpios=2 \
	    -DHW_ir_carrier_hz=57600 $(HWSRC) -o $@

# Prototype layout: one LED pin, one sensor, 38 kHz.
$(OUT)/hw_test_38k: $(HWSRC) hwstub/hwstub.h $(HDR)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -Ihwstub $(HWDEF) -DHW_LEN_ir_led_gpios=1 -DHW_LEN_ir_sensor_gpios=1 \
	    -DHW_ir_carrier_hz=38000 $(HWSRC) -o $@

$(OUT)/ir_test: ir_test.c gesture_test.c $(SRC) $(HDR)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) ir_test.c gesture_test.c $(SRC) -lm -o $@

clean:
	rm -rf $(OUT)
