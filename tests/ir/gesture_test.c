/* Tap and twist on synthetic motion at 400 Hz. Gravity is +1000 mg on the
 * grip axis (z) when the gun is held level; x is the gun's right. Every
 * pattern here is made up: tune the thresholds on recorded data. */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gesture.h"

int ir_test_check(int ok, const char *what, int line);
#define GCHECK(c) ir_test_check((c) ? 1 : 0, #c, __LINE__)

#define RATE 400
#define PI 3.14159265358979

static uint32_t seed = 99;
static double noise(double mg)
{
    seed = seed * 1103515245u + 12345u;
    return ((seed >> 8) & 0xFFFF) / 65535.0 * 2 * mg - mg;
}

struct motion {
    double roll_deg;            /* about the barrel */
    double pitch_deg;           /* nose up */
    double add[3];              /* extra acceleration, mg */
    double scale_g;             /* 1 normally, 0 in free fall */
};

struct run {
    struct gesture g;
    int taps, left, right;
    uint32_t first_tap_ms;
    uint32_t t_ms4;             /* time in quarter ms */
};

static void run_init(struct run *r)
{
    memset(r, 0, sizeof(*r));
    gesture_init(&r->g, &gesture_default_cfg);
}

static void step(struct run *r, const struct motion *m, bool trigger)
{
    double ro = m->roll_deg * PI / 180, pi = m->pitch_deg * PI / 180;
    double s = m->scale_g;
    int16_t a[3];

    a[0] = (int16_t)lround(1000 * s * sin(ro) * cos(pi) + m->add[0] + noise(30));
    a[1] = (int16_t)lround(1000 * s * sin(pi) + m->add[1] + noise(30));
    a[2] = (int16_t)lround(1000 * s * cos(ro) * cos(pi) + m->add[2] + noise(30));
    uint32_t now = r->t_ms4 / 4;
    enum gesture_event e = gesture_sample(&r->g, now, a, trigger);

    if (e == GESTURE_TAP) {
        if (!r->taps) r->first_tap_ms = now;
        r->taps++;
    }
    r->left += e == GESTURE_TWIST_LEFT;
    r->right += e == GESTURE_TWIST_RIGHT;
    r->t_ms4 += 4 * 1000 / RATE;        /* 2.5 ms = 10 quarter ms */
}

static void hold(struct run *r, double ms, double roll, bool trigger)
{
    struct motion m = { roll, 0, { 0, 0, 0 }, 1 };
    for (int i = 0; i < ms * RATE / 1000; i++) step(r, &m, trigger);
}

/* A half-sine bump of `peak` mg lasting `ms`, on `axis`. */
static void bump(struct run *r, int axis, double peak, double ms, double roll)
{
    int n = (int)(ms * RATE / 1000);
    if (n < 1) n = 1;
    for (int i = 0; i < n; i++) {
        struct motion m = { roll, 0, { 0, 0, 0 }, 1 };
        m.add[axis] = peak * sin(PI * (i + 0.5) / n);
        step(r, &m, false);
    }
}

static void roll_to(struct run *r, double from, double to, double ms, bool trigger)
{
    int n = (int)(ms * RATE / 1000);
    for (int i = 0; i < n; i++) {
        struct motion m = { from + (to - from) * (i + 1) / n, 0, { 0, 0, 0 }, 1 };
        step(r, &m, trigger);
    }
}

void gesture_tests(void);
void gesture_tests(void)
{
    struct run r;

    printf("tap and twist (synthetic motion)\n");

    /* A clean tap: 6 g for 6 ms along the grip. */
    run_init(&r);
    hold(&r, 500, 0, false);
    uint32_t tap_at = r.t_ms4 / 4;
    bump(&r, 2, 6000, 6, 0);
    hold(&r, 500, 0, false);
    printf("  tap: %d event(s), %u ms after the spike\n", r.taps, r.first_tap_ms - tap_at);
    GCHECK(r.taps == 1 && r.first_tap_ms - tap_at < 150);

    /* Two taps 400 ms apart give two reloads. */
    run_init(&r);
    hold(&r, 500, 0, false);
    bump(&r, 2, -5000, 5, 0);
    hold(&r, 400, 0, false);
    bump(&r, 2, 5000, 5, 0);
    hold(&r, 400, 0, false);
    GCHECK(r.taps == 2);

    /* A knock from the side, even a sharp one. */
    run_init(&r);
    hold(&r, 500, 0, false);
    bump(&r, 0, 6000, 6, 0);
    hold(&r, 500, 0, false);
    GCHECK(r.taps == 0);

    /* Running: a 3.5 g, 40 ms bump along the grip every 360 ms for 30 s, plus
     * some arm sway. */
    run_init(&r);
    hold(&r, 500, 0, false);
    for (int i = 0; i < 83; i++) {
        bump(&r, 2, 3500, 40, 5 * sin(i));
        hold(&r, 320, 5 * sin(i), false);
    }
    printf("  30 s of running: %d taps\n", r.taps);
    GCHECK(r.taps == 0);

    /* A soft bump: setting the gun down on a table, 2 g for 20 ms. */
    run_init(&r);
    hold(&r, 500, 0, false);
    bump(&r, 2, 2000, 20, 0);
    hold(&r, 500, 0, false);
    GCHECK(r.taps == 0);

    /* Dropped: 250 ms of free fall, then a hard short impact. */
    run_init(&r);
    hold(&r, 500, 0, false);
    {
        struct motion m = { 0, 0, { 0, 0, 0 }, 0 };
        for (int i = 0; i < 100; i++) step(&r, &m, false);
    }
    bump(&r, 2, 15000, 5, 0);
    hold(&r, 500, 0, false);
    GCHECK(r.taps == 0);

    /* Right after a shot the solenoid kicks: ignored for 150 ms. */
    run_init(&r);
    hold(&r, 500, 0, false);
    gesture_note_kick(&r.g, r.t_ms4 / 4);
    bump(&r, 2, 6000, 6, 0);
    hold(&r, 300, 0, false);
    GCHECK(r.taps == 0);
    gesture_note_kick(&r.g, r.t_ms4 / 4);
    hold(&r, 200, 0, false);
    bump(&r, 2, 6000, 6, 0);
    hold(&r, 300, 0, false);
    GCHECK(r.taps == 1);

    /* Twist right and left: roll 60° in 150 ms, hold 400 ms, back. */
    run_init(&r);
    hold(&r, 500, 0, false);
    roll_to(&r, 0, 60, 150, false);
    hold(&r, 400, 60, false);
    roll_to(&r, 60, 0, 150, false);
    hold(&r, 300, 0, false);
    roll_to(&r, 0, -65, 150, false);
    hold(&r, 400, -65, false);
    roll_to(&r, -65, 0, 150, false);
    hold(&r, 300, 0, false);
    printf("  twists: %d right, %d left, %d taps\n", r.right, r.left, r.taps);
    GCHECK(r.right == 1 && r.left == 1 && r.taps == 0);

    /* Held too briefly, not far enough, with the trigger held, or held
     * sideways for a long time: no twist. */
    run_init(&r);
    hold(&r, 500, 0, false);
    roll_to(&r, 0, 60, 100, false);
    hold(&r, 120, 60, false);
    roll_to(&r, 60, 0, 100, false);
    hold(&r, 400, 0, false);
    roll_to(&r, 0, 40, 150, false);
    hold(&r, 500, 40, false);
    roll_to(&r, 40, 0, 150, false);
    hold(&r, 400, 0, false);
    roll_to(&r, 0, 60, 150, false);
    hold(&r, 400, 60, true);
    roll_to(&r, 60, 0, 150, false);
    hold(&r, 400, 0, false);
    roll_to(&r, 0, 70, 150, false);
    hold(&r, 3000, 70, false);
    roll_to(&r, 70, 0, 150, false);
    hold(&r, 400, 0, false);
    GCHECK(r.right == 0 && r.left == 0);

    /* Aiming up and down moves gravity onto the barrel axis, not the side. */
    run_init(&r);
    hold(&r, 500, 0, false);
    for (int i = 0; i < 200; i++) {
        struct motion m = { 0, 60 * sin(i * PI / 200), { 0, 0, 0 }, 1 };
        step(&r, &m, false);
    }
    hold(&r, 500, 0, false);
    GCHECK(r.right == 0 && r.left == 0);

    /* A fast sideways swing: 2 g across for 150 ms looks like a roll for a
     * moment, but not for 0.3 s and not at 1 g. */
    run_init(&r);
    hold(&r, 500, 0, false);
    for (int i = 0; i < 60; i++) {
        struct motion m = { 0, 0, { 2000 * sin(PI * i / 60), 0, 0 }, 1 };
        step(&r, &m, false);
    }
    hold(&r, 500, 0, false);
    GCHECK(r.right == 0 && r.left == 0 && r.taps == 0);
}
