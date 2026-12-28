#ifndef IR_HW_H
#define IR_HW_H

/* IR send and receive on Nordic hardware. The message itself is in ir_code.h.
 *
 * Send: PWM with EasyDMA plays a whole shot from a RAM buffer, one value per
 * carrier period, so nothing waits and no interrupt can stretch a pulse. The
 * four PWM channels drive the four LED current levels; with fewer LED pins,
 * higher levels share the last pin.
 *
 * Receive: each sensor's output edge is timestamped by hardware (GPIOTE event
 * -> (D)PPI -> TIMER capture, 1 µs). The interrupt only reads the captured
 * time, so its own delay doesn't matter.
 *
 * Pins come from the board overlay, in the zephyr,user node:
 *   ir-pwm = <&pwm1>;                  PWM instance, status "disabled"
 *   ir-led-gpios = <&gpio1 4 0>, ...;  level 1, 2, 3, 4 gates (1-4 entries)
 *   ir-timer = <&timer3>;              TIMER instance, needs sensors + 1 CC
 *   ir-sensor-gpios = <&gpio0 29 (GPIO_PULL_UP | GPIO_ACTIVE_LOW)>, ...;
 *   ir-carrier-hz = <57600>;           or 38000 for the TSOP38238
 * Either half may be left out: the gun of the prototype has no sensor, the
 * vest has no LED.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ir_code.h"

#define IR_HW_MAX_SENSORS   4
/* Longest transmission, in carrier periods: one shot at 38 kHz is ~1070. */
#define IR_HW_MAX_PERIODS   1300

/* The profile that matches ir-carrier-hz. */
const struct ir_profile *ir_hw_profile(void);

bool ir_hw_has_tx(void);
int  ir_hw_tx_init(void);
/* Starts sending and returns at once. -EBUSY while the last one plays. */
int  ir_hw_tx_play(const struct ir_pulse *p, size_t n);
bool ir_hw_tx_busy(void);
/* Bench: the LED on steadily at `level` for `ms`, to measure its current. */
int  ir_hw_tx_hold(uint8_t level, uint32_t ms);

/* Runs in interrupt context: copy the frame and return. `sensor` is the
 * index in ir-sensor-gpios. */
typedef void (*ir_hw_frame_cb_t)(const struct ir_frame *f, uint8_t sensor);
/* Bench: every pulse start, in interrupt context. */
typedef void (*ir_hw_pulse_cb_t)(uint8_t sensor, uint32_t t_us);

uint8_t ir_hw_sensor_count(void);
int  ir_hw_rx_init(ir_hw_frame_cb_t cb);
void ir_hw_rx_set_pulse_hook(ir_hw_pulse_cb_t cb);
/* Decoder errors (pulses that broke a message) per sensor, for diagnostics. */
uint32_t ir_hw_rx_errors(uint8_t sensor);

#endif /* IR_HW_H */
