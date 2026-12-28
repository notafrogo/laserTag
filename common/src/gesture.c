/* Tap and twist. Plain C, no Zephyr: see gesture.h. */

#include "gesture.h"

#include <stdlib.h>
#include <string.h>

const struct gesture_cfg gesture_default_cfg = {
    .rate_hz = 400,
    .grip_axis = 2, .grip_sign = 1,
    .side_axis = 0, .side_sign = 1,
    .tap_peak_mg = 3000,
    .tap_loud_mg = 1200,
    .tap_max_ms = 15,
    .tap_quiet_ms = 80,
    .tap_ratio = 2,
    .tap_kick_ms = 150,
    .freefall_mg = 350,
    .freefall_ms = 300,
    .twist_deg = 55,
    .level_deg = 25,
    .twist_hold_ms = 300,
    .twist_return_ms = 1000,
    .level_before_ms = 200,
};

enum { TW_LEVEL, TW_ROLLED, TW_HELD, TW_WAIT_LEVEL };

/* tan(deg) x 1000 for whole degrees 0-89, for angle tests without floats. */
static int32_t tan_x1000(uint8_t deg)
{
    static const uint16_t t[] = {
        0, 17, 35, 52, 70, 87, 105, 123, 141, 158, 176, 194, 213, 231, 249, 268,
        287, 306, 325, 344, 364, 384, 404, 424, 445, 466, 488, 510, 532, 554, 577,
        601, 625, 649, 675, 700, 727, 754, 781, 810, 839, 869, 900, 933, 966, 1000,
        1036, 1072, 1111, 1150, 1192, 1235, 1280, 1327, 1376, 1428, 1483, 1540,
        1600, 1664, 1732, 1804, 1881, 1963, 2050, 2145, 2246, 2356, 2475, 2605,
        2747, 2904, 3078, 3271, 3487, 3732, 4011, 4331, 4705, 5145, 5671, 6314,
        7115, 8144, 9514, 11430, 14301, 19081, 28636, 57290,
    };
    return t[deg > 89 ? 89 : deg];
}

static uint32_t ms_to_samples(const struct gesture *g, uint32_t ms)
{
    return (ms * g->cfg.rate_hz + 999) / 1000;
}

static int32_t isqrt(int64_t v)
{
    int64_t r = 0;

    if (v <= 0) {
        return 0;
    }
    for (int64_t bit = (int64_t)1 << 40; bit; bit >>= 2) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    }
    return (int32_t)r;
}

void gesture_init(struct gesture *g, const struct gesture_cfg *cfg)
{
    memset(g, 0, sizeof(*g));
    g->cfg = *cfg;
}

void gesture_note_kick(struct gesture *g, uint32_t now_ms)
{
    g->kicked = true;
    g->kick_at_ms = now_ms;
}

static enum gesture_event tap_step(struct gesture *g, uint32_t now_ms,
                                   const int32_t hp[3], int32_t mag_raw)
{
    const struct gesture_cfg *c = &g->cfg;
    uint8_t ga = c->grip_axis;
    int32_t grip = abs(hp[ga]);
    int32_t other = 0;
    int32_t loudest = 0;

    for (int i = 0; i < 3; i++) {
        int32_t v = abs(hp[i]);

        if (i != ga && v > other) {
            other = v;
        }
        if (v > loudest) {
            loudest = v;
        }
    }
    if (mag_raw < c->freefall_mg) {
        g->last_freefall = g->n;
    }

    bool loud = loudest > c->tap_loud_mg;

    if (g->in_spike) {
        if (loud) {
            if (grip > g->spike_peak) {
                g->spike_peak = grip;
            }
            if (grip < other * c->tap_ratio && loudest > c->tap_peak_mg) {
                g->spike_ok = false;    /* a big knock across the grip */
            }
            if (g->n - g->spike_start > ms_to_samples(g, c->tap_max_ms)) {
                g->spike_ok = false;    /* too long for a tap */
            }
            g->last_loud = g->n;
            return GESTURE_NONE;
        }
        g->in_spike = false;
        g->spike_end = g->n;
        g->tap_pending = g->spike_ok && g->spike_peak >= c->tap_peak_mg;
        return GESTURE_NONE;
    }

    if (loud) {
        if (g->tap_pending) {
            g->tap_pending = false;     /* not quiet afterwards */
        }
        /* Start of a spike: it only counts after a quiet spell, with no fall. */
        g->in_spike = true;
        g->spike_start = g->n;
        g->spike_peak = grip;
        g->spike_ok = (g->n - g->last_loud > ms_to_samples(g, c->tap_quiet_ms) ||
                       g->n < ms_to_samples(g, c->tap_quiet_ms)) &&
                      g->n - g->last_freefall > ms_to_samples(g, c->freefall_ms) &&
                      !(g->kicked && now_ms - g->kick_at_ms < c->tap_kick_ms);
        if (grip < other * c->tap_ratio && loudest > c->tap_peak_mg) {
            g->spike_ok = false;
        }
        g->last_loud = g->n;
        return GESTURE_NONE;
    }

    if (g->tap_pending && g->n - g->spike_end >= ms_to_samples(g, c->tap_quiet_ms)) {
        g->tap_pending = false;
        return GESTURE_TAP;
    }
    return GESTURE_NONE;
}

static enum gesture_event twist_step(struct gesture *g, bool trigger_held)
{
    const struct gesture_cfg *c = &g->cfg;
    int32_t up = c->grip_sign * g->lp[c->grip_axis] / 16;
    int32_t side = c->side_sign * g->lp[c->side_axis] / 16;
    int64_t m2 = 0;
    enum gesture_event ev = GESTURE_NONE;

    for (int i = 0; i < 3; i++) {
        int32_t v = g->lp[i] / 16;
        m2 += (int64_t)v * v;
    }
    int32_t mag = isqrt(m2);

    /* Only trust the angle while the gun moves slowly: gravity alone. */
    bool steady = mag > 700 && mag < 1300;
    bool rolled = steady && (up <= 0 ||
                  (int64_t)abs(side) * 1000 >= (int64_t)tan_x1000(c->twist_deg) * up);
    bool level = steady && up > 0 &&
                 (int64_t)abs(side) * 1000 <= (int64_t)tan_x1000(c->level_deg) * up;
    int8_t dir = side >= 0 ? 1 : -1;

    if (trigger_held) {
        g->trigger_seen = true;
    }

    switch (g->twist_state) {
    case TW_LEVEL:
        if (level) {
            if (!g->level_spell) {
                g->level_spell = true;
                g->level_since = g->n;
            }
        } else if (rolled) {
            bool settled = g->level_spell &&
                           g->n - g->level_since >= ms_to_samples(g, c->level_before_ms);

            g->level_spell = false;
            if (settled) {
                g->twist_state = TW_ROLLED;
                g->twist_dir = dir;
                g->twist_since = g->n;
                g->trigger_seen = trigger_held;
            } else {
                g->twist_state = TW_WAIT_LEVEL;
            }
        }
        /* In between level and rolled: on the way, keep waiting. */
        break;
    case TW_ROLLED:
        if (!rolled || dir != g->twist_dir) {
            g->twist_state = TW_WAIT_LEVEL;     /* not held long enough */
        } else if (g->n - g->twist_since >= ms_to_samples(g, c->twist_hold_ms)) {
            g->twist_state = TW_HELD;
            g->twist_since = g->n;
        }
        break;
    case TW_HELD:
        if (level) {
            if (!g->trigger_seen) {
                ev = g->twist_dir > 0 ? GESTURE_TWIST_RIGHT : GESTURE_TWIST_LEFT;
            }
            g->twist_state = TW_LEVEL;
            g->level_spell = true;
            g->level_since = g->n;
        } else if (g->n - g->twist_since > ms_to_samples(g, c->twist_return_ms)) {
            g->twist_state = TW_WAIT_LEVEL;     /* held sideways: not a twist */
        }
        break;
    case TW_WAIT_LEVEL:
        if (level) {
            g->twist_state = TW_LEVEL;
            g->level_spell = true;
            g->level_since = g->n;
        }
        break;
    }
    return ev;
}

enum gesture_event gesture_sample(struct gesture *g, uint32_t now_ms,
                                  const int16_t accel_mg[3], bool trigger_held)
{
    int32_t hp[3];
    int64_t m2 = 0;

    if (!g->primed) {
        for (int i = 0; i < 3; i++) {
            g->lp[i] = accel_mg[i] * 16;
        }
        g->primed = true;
    }
    for (int i = 0; i < 3; i++) {
        /* Gravity: about 80 ms to settle at 400 Hz. Short spikes pass by it. */
        g->lp[i] += (accel_mg[i] * 16 - g->lp[i]) / 32;
        hp[i] = accel_mg[i] - g->lp[i] / 16;
        m2 += (int64_t)accel_mg[i] * accel_mg[i];
    }
    g->n++;

    enum gesture_event tap = tap_step(g, now_ms, hp, isqrt(m2));
    enum gesture_event twist = twist_step(g, trigger_held);

    return tap != GESTURE_NONE ? tap : twist;
}
