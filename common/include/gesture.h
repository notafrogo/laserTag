#ifndef GESTURE_H
#define GESTURE_H

/* Tap to reload and twist for the second action, from the accelerometer.
 * Plain C, no Zephyr; tested in tests/ir. pcb/gun-spec.md §7 is the design.
 *
 * - Tap: one short, sharp spike along the grip, with quiet before and after.
 *   Running gives longer, softer bumps; a dropped gun falls freely first; a
 *   knock from the side is mostly across the grip. All three are rejected.
 *   Taps within 150 ms of a shot or solenoid pulse are ignored.
 * - Twist: roll the gun about 60° to one side, hold 0.3 s, roll back. Only
 *   gravity is used (there is no gyro), so the hold rejects a fast swing.
 *   A twist with the trigger held at any point doesn't count.
 *
 * The game rules (full magazine, already reloading, dead) are the caller's.
 * Every threshold is a starting guess, to be tuned on recorded data.
 */

#include <stdbool.h>
#include <stdint.h>

enum gesture_event {
    GESTURE_NONE,
    GESTURE_TAP,
    GESTURE_TWIST_LEFT,
    GESTURE_TWIST_RIGHT,
};

struct gesture_cfg {
    uint16_t rate_hz;           /* samples a second, 400 or more for taps */
    uint8_t  grip_axis;         /* 0-2: the axis along the grip, up = + */
    int8_t   grip_sign;         /* +1 or -1 */
    uint8_t  side_axis;         /* 0-2: the axis to the gun's right */
    int8_t   side_sign;
    /* Tap */
    uint16_t tap_peak_mg;       /* the spike must reach this, above gravity */
    uint16_t tap_loud_mg;       /* above this counts as movement */
    uint8_t  tap_max_ms;        /* longest a spike may stay loud */
    uint8_t  tap_quiet_ms;      /* quiet before and after the spike */
    uint8_t  tap_ratio;         /* grip spike at least this many times the others */
    uint16_t tap_kick_ms;       /* ignore taps this soon after a shot or solenoid pulse */
    uint16_t freefall_mg;       /* below this the gun is falling */
    uint16_t freefall_ms;       /* a fall this recent rules out a tap */
    /* Twist */
    uint8_t  twist_deg;         /* roll at least this far */
    uint8_t  level_deg;         /* back to within this of level */
    uint16_t twist_hold_ms;
    uint16_t twist_return_ms;   /* must come back within this after the hold */
    uint16_t level_before_ms;   /* level for this long before the roll */
};

extern const struct gesture_cfg gesture_default_cfg;

struct gesture {
    struct gesture_cfg cfg;
    uint32_t n;                 /* samples seen */
    bool     primed;
    int32_t  lp[3];             /* gravity estimate, mg x 16 */
    /* Tap */
    uint32_t last_loud;         /* sample index of the last loud sample */
    uint32_t last_freefall;
    uint32_t kick_at_ms;
    bool     kicked;
    bool     in_spike;
    bool     spike_ok;
    uint32_t spike_start;
    uint32_t spike_end;
    int32_t  spike_peak;
    bool     tap_pending;
    /* Twist */
    int      twist_state;
    int8_t   twist_dir;
    uint32_t twist_since;
    bool     level_spell;
    uint32_t level_since;
    bool     trigger_seen;
};

void gesture_init(struct gesture *g, const struct gesture_cfg *cfg);
/* A shot or solenoid pulse just happened. */
void gesture_note_kick(struct gesture *g, uint32_t now_ms);
/* One accelerometer sample, in mg. */
enum gesture_event gesture_sample(struct gesture *g, uint32_t now_ms,
                                  const int16_t accel_mg[3], bool trigger_held);

#endif /* GESTURE_H */
