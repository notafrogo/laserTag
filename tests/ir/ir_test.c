/* Laptop tests for the IR shot message (ir_code.c), the hit judge
 * (shot_judge.c) and tap/twist detection (gesture.c). Run with
 * `make -C tests/ir`. The sensor model is simple: every pulse start reaches
 * the decoder with a fixed delay plus random jitter. */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gesture.h"
#include "ir_code.h"
#include "shot_judge.h"
#include "weapons.h"

static int failures;
static int checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static uint32_t rng = 12345;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}
static double urand(void) { return (rnd() & 0xFFFFFF) / (double)0x1000000; }

/* ===== Sensor model ===== */

#define MAX_STARTS 4096

/* Pulse start times in µs for a pulse list beginning at t0_us. */
static int pulse_starts(const struct ir_profile *prof, const struct ir_pulse *p, size_t n,
                        double t0_us, double jitter_us, double drop, uint32_t *out)
{
    double period = 1e6 / prof->carrier_hz;
    double t = t0_us;
    int k = 0;

    for (size_t i = 0; i < n; i++) {
        /* The sensor reacts a few cycles in; that delay is the same for
         * every pulse, so only the jitter matters. */
        double at = t + 6 * period + (urand() * 2 - 1) * jitter_us;

        if (urand() >= drop) {
            out[k++] = (uint32_t)llround(at);
        }
        t += (p[i].on + p[i].off) * period;
    }
    return k;
}

static int decode_all(const struct ir_profile *prof, const uint32_t *starts, int n,
                      struct ir_frame *frames, int max)
{
    struct ir_decoder d;
    struct ir_frame f;
    int got = 0;

    ir_decoder_init(&d, prof);
    for (int i = 0; i < n; i++) {
        if (ir_decoder_idle(&d, starts[i], &f) && got < max) {
            frames[got++] = f;
        }
        if (ir_decoder_pulse(&d, starts[i], &f) && got < max) {
            frames[got++] = f;
        }
    }
    if (n > 0 && ir_decoder_idle(&d, starts[n - 1] + 100000, &f) && got < max) {
        frames[got++] = f;
    }
    return got;
}

/* ===== Message ===== */

static void test_crc(void)
{
    printf("message: packing and error check\n");
    struct ir_msg m, back;
    int bad = 0, missed = 0, foreign = 0;

    for (int shooter = 1; shooter <= 31; shooter++) {
        for (int shot = 0; shot < 8; shot++) {
            for (int kind = 0; kind < 3; kind++) {
                m = (struct ir_msg){ (uint8_t)shooter, (uint8_t)shot, (uint8_t)kind };
                uint16_t w = ir_msg_pack(&m, 1234);
                if (!ir_msg_unpack(w, 1234, &back) || back.shooter != m.shooter ||
                    back.shot != m.shot || back.kind != m.kind) {
                    bad++;
                }
                /* Every error of 1-3 bits is caught. */
                for (int a = 0; a < 16; a++) {
                    for (int b = a; b < 16; b++) {
                        for (int c = b; c < 16; c++) {
                            uint16_t e = (uint16_t)((1u << a) | (1u << b) | (1u << c));
                            if (ir_msg_unpack(w ^ e, 1234, &back)) {
                                missed++;
                            }
                        }
                    }
                }
                if (ir_msg_unpack(w, 4321, &back)) {
                    foreign++;
                }
            }
        }
    }
    printf("  shots from another game that pass the check: %d of %d (%.1f%%)\n",
           foreign, 31 * 8 * 3, 100.0 * foreign / (31 * 8 * 3));
    CHECK(bad == 0);
    CHECK(missed == 0);
    CHECK(foreign < 31 * 8 * 3 / 32);
    m = (struct ir_msg){ 0, 1, 0 };
    CHECK(!ir_msg_unpack(ir_msg_pack(&m, 7), 7, &back));     /* shooter 0 is never valid */
    m = (struct ir_msg){ 5, 1, 3 };
    CHECK(!ir_msg_unpack(ir_msg_pack(&m, 7), 7, &back));     /* spare kind */
    CHECK(ir_game_id(1234) == 1234);

    uint16_t addr = 0;
    CHECK(ir_pair_unpack(ir_pair_pack(0xBEEF), &addr) && addr == 0xBEEF);
    for (int bit = 0; bit < 24; bit++) {
        CHECK(!ir_pair_unpack(ir_pair_pack(0xBEEF) ^ (1u << bit), &addr));
    }
}

static void test_timing(void)
{
    printf("message: time on air\n");
    const struct ir_profile *profs[2] = { &ir_profile_57k6, &ir_profile_38k };

    for (int pi = 0; pi < 2; pi++) {
        const struct ir_profile *prof = profs[pi];
        struct ir_pulse p[IR_PULSES_PER_SHOT];
        double sum = 0, worst = 0, shot_sum = 0, shot_worst = 0;
        int n = 0;

        for (uint32_t w = 0; w < 65536; w += 7) {
            size_t k = ir_encode(prof, w, 16, 1, p, IR_PULSES_PER_MSG);
            double ms = ir_pulses_cycles(p, k) * 1000.0 / prof->carrier_hz;
            sum += ms;
            if (ms > worst) worst = ms;
            n++;
        }
        for (int s = 1; s <= 31; s++) {
            size_t k = ir_encode_shot(prof, (uint8_t)s, (uint8_t)(s & 7), 99, 1, p, IR_PULSES_PER_SHOT);
            double ms = ir_pulses_cycles(p, k) * 1000.0 / prof->carrier_hz;
            CHECK(k == IR_PULSES_PER_SHOT);
            shot_sum += ms;
            if (ms > shot_worst) shot_worst = ms;
        }
        printf("  %5.1f kHz: message %.2f ms average, %.2f ms worst; shot %.1f ms average, %.1f ms worst\n",
               prof->carrier_hz / 1000.0, sum / n, worst, shot_sum / 31, shot_worst);
        if (prof == &ir_profile_57k6) {
            CHECK(sum / n < 5.0 && worst < 6.0);
            CHECK(shot_worst <= 20.0);
        } else {
            CHECK(worst < 10.0);
        }
    }
    /* Levels: hit, hit, then the near miss one higher. */
    struct ir_pulse p[IR_PULSES_PER_SHOT];
    size_t k = ir_encode_shot(&ir_profile_57k6, 3, 2, 99, 2, p, IR_PULSES_PER_SHOT);
    CHECK(k == IR_PULSES_PER_SHOT && p[0].level == 2 && p[IR_PULSES_PER_MSG].level == 2 &&
          p[2 * IR_PULSES_PER_MSG].level == 3 && p[k - 1].off == 0);
    CHECK(ir_encode_shot(&ir_profile_57k6, 3, 2, 99, 2, p, IR_PULSES_PER_SHOT - 1) == 0);
}

/* Share of messages decoded right, with this much jitter on each pulse start. */
static double decode_rate(const struct ir_profile *prof, double jitter, int trials, int *wrong)
{
    struct ir_pulse p[IR_PULSES_PER_SHOT];
    uint32_t starts[MAX_STARTS];
    struct ir_frame f[8];
    int ok = 0;

    *wrong = 0;
    for (int t = 0; t < trials; t++) {
        struct ir_msg m = { (uint8_t)(1 + rnd() % 31), (uint8_t)(rnd() & 7), (uint8_t)(rnd() % 3) };
        uint16_t w = ir_msg_pack(&m, 555);
        size_t k = ir_encode(prof, w, 16, 1, p, IR_PULSES_PER_MSG);
        int n = pulse_starts(prof, p, k, 1000.0 + t * 37.0, jitter, 0, starts);
        int got = decode_all(prof, starts, n, f, 8);
        struct ir_msg back;

        if (got == 1 && f[0].nbits == 16 && f[0].word == w) {
            ok++;
        } else if (got >= 1 && ir_msg_unpack((uint16_t)f[0].word, 555, &back)) {
            (*wrong)++;     /* decoded to a different, valid message */
        }
    }
    return (double)ok / trials;
}

static void test_decode(void)
{
    printf("decoder: share of messages read right, by timing error\n");
    printf("  Each pulse start is off by up to half the figure, so the time between\n");
    printf("  two pulse starts is off by up to the figure (what the bench test measures).\n");
    printf("  error    57.6 kHz   38 kHz\n");
    double err[] = { 0, 20, 30, 40, 43, 50, 60, 80, 100 };

    for (unsigned i = 0; i < sizeof(err) / sizeof(err[0]); i++) {
        int w1, w2;
        double a = decode_rate(&ir_profile_57k6, err[i] / 2, 2000, &w1);
        double b = decode_rate(&ir_profile_38k, err[i] / 2, 2000, &w2);

        printf("  ±%3.0f µs  %6.1f%%    %6.1f%%   (read as another valid message: %d, %d)\n",
               err[i], 100 * a, 100 * b, w1, w2);
        if (err[i] <= 43) {
            CHECK(a == 1.0);        /* the design tolerance at 57.6 kHz */
        }
        if (err[i] <= 60) {
            CHECK(w1 == 0);
        }
        if (err[i] <= 60) {
            CHECK(b == 1.0);        /* 38 kHz steps are 158 µs apart */
        }
        if (err[i] <= 100) {
            CHECK(w2 == 0);
        }
    }

    /* A whole shot reads as three messages; pairing as one 24-bit frame. */
    struct ir_pulse p[IR_PULSES_PER_SHOT];
    uint32_t starts[MAX_STARTS];
    struct ir_frame f[8];
    size_t k = ir_encode_shot(&ir_profile_57k6, 9, 4, 555, 1, p, IR_PULSES_PER_SHOT);
    int n = pulse_starts(&ir_profile_57k6, p, k, 500, 15, 0, starts);
    int got = decode_all(&ir_profile_57k6, starts, n, f, 8);
    CHECK(got == 3);
    for (int i = 0; i < got; i++) {
        struct ir_msg m;
        CHECK(f[i].nbits == 16 && ir_msg_unpack((uint16_t)f[i].word, 555, &m) &&
              m.shooter == 9 && m.shot == 4 && m.kind == i);
    }
    k = ir_encode(&ir_profile_57k6, ir_pair_pack(0x1A2B), 24, 1, p, IR_PULSES_PER_PAIR);
    n = pulse_starts(&ir_profile_57k6, p, k, 500, 20, 0, starts);
    got = decode_all(&ir_profile_57k6, starts, n, f, 8);
    uint16_t addr = 0;
    CHECK(got == 1 && f[0].nbits == 24 && ir_pair_unpack(f[0].word, &addr) && addr == 0x1A2B);

    /* A missed pulse never produces a valid message. */
    int bad = 0;
    for (int t = 0; t < 3000; t++) {
        struct ir_msg m = { (uint8_t)(1 + rnd() % 31), (uint8_t)(rnd() & 7), 0 };
        uint16_t w = ir_msg_pack(&m, 555);
        k = ir_encode(&ir_profile_57k6, w, 16, 1, p, IR_PULSES_PER_MSG);
        n = pulse_starts(&ir_profile_57k6, p, k, 500, 20, 0, starts);
        int skip = (int)(rnd() % (uint32_t)n);
        memmove(&starts[skip], &starts[skip + 1], (size_t)(n - skip - 1) * sizeof(starts[0]));
        got = decode_all(&ir_profile_57k6, starts, n - 1, f, 8);
        for (int i = 0; i < got; i++) {
            struct ir_msg back;
            if (f[i].nbits == 16 && ir_msg_unpack((uint16_t)f[i].word, 555, &back)) bad++;
        }
    }
    printf("  messages with one pulse missing that still passed: %d of 3000\n", bad);
    CHECK(bad == 0);
}

static void test_noise(void)
{
    printf("decoder: 10 minutes of random light pulses\n");
    struct ir_decoder d;
    struct ir_frame f;
    int frames = 0, valid = 0;
    double t = 0;
    const double rate[] = { 200, 2000 };     /* pulses a second */

    for (int r = 0; r < 2; r++) {
        frames = valid = 0;
        t = 0;
        ir_decoder_init(&d, &ir_profile_57k6);
        while (t < 600e6) {
            t += -log(1 - urand()) * 1e6 / rate[r];
            if (ir_decoder_idle(&d, (uint32_t)t, &f) || ir_decoder_pulse(&d, (uint32_t)t, &f)) {
                struct ir_msg m;
                frames++;
                if (f.nbits == 16 && ir_msg_unpack((uint16_t)f.word, 555, &m)) valid++;
            }
        }
        printf("  %4.0f pulses/s: %d complete frames, %d passed the check\n", rate[r], frames, valid);
        CHECK(valid <= 2);
    }
}

/* ===== Hit judge ===== */

static uint8_t team_of[32];
static bool is_teammate(void *ctx, uint8_t pid)
{
    (void)ctx;
    return pid < 32 && team_of[pid] == team_of[1];  /* player 1 is "me" */
}

static enum judge_event feed(struct shot_judge *j, uint32_t now, uint8_t shooter,
                             uint8_t shot, uint8_t kind, uint8_t sensors,
                             struct judge_result *r)
{
    struct ir_msg m = { shooter, shot, kind };
    return judge_msg(j, now, &m, sensors, r);
}

static int poll_all(struct shot_judge *j, uint32_t now, struct judge_result *r)
{
    int n = 0;
    while (judge_poll(j, now, r) != JUDGE_NONE) n++;
    return n;
}

static void test_judge(void)
{
    printf("judge: hit and near-miss rules\n");
    struct shot_judge j;
    struct judge_result r;

    memset(team_of, 0, sizeof(team_of));
    team_of[1] = 0; team_of[2] = 0; team_of[5] = 1; team_of[6] = 1;
    judge_init(&j, is_teammate, NULL);
    judge_reset(&j, 1, false, false);

    /* Hit at the second message, and only once. */
    CHECK(feed(&j, 1000, 5, 0, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 1006, 5, 0, IR_HIT_2, 2, &r) == JUDGE_HIT && r.shooter == 5 && r.sensors == 3);
    CHECK(feed(&j, 1011, 5, 0, IR_NEAR_MISS, 1, &r) == JUDGE_NONE);
    CHECK(poll_all(&j, 1100, &r) == 0);

    /* Hit message + near miss is a hit too. */
    CHECK(feed(&j, 2000, 5, 1, IR_HIT_2, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 2006, 5, 1, IR_NEAR_MISS, 1, &r) == JUDGE_HIT);

    /* The same message on two sensors is still one message. */
    CHECK(feed(&j, 3000, 5, 2, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 3000, 5, 2, IR_HIT_1, 2, &r) == JUDGE_NONE);
    CHECK(judge_next_due(&j, 3000) == 3000 + JUDGE_WAIT_MS);
    CHECK(poll_all(&j, 3024, &r) == 0);
    CHECK(judge_poll(&j, 3025, &r) == JUDGE_NEAR_MISS && r.shooter == 5 && r.sensors == 3);
    /* ...and a late second message still turns it into a hit. */
    CHECK(feed(&j, 3090, 5, 2, IR_HIT_2, 1, &r) == JUDGE_LATE_HIT);
    CHECK(feed(&j, 3095, 5, 2, IR_NEAR_MISS, 1, &r) == JUDGE_NONE);

    /* Only the near miss: a near miss. With a tag, the wait is longer. */
    judge_set_tag(&j, true);
    CHECK(feed(&j, 4000, 6, 3, IR_NEAR_MISS, 4, &r) == JUDGE_NONE);
    CHECK(poll_all(&j, 4099, &r) == 0);
    CHECK(judge_poll(&j, 4100, &r) == JUDGE_NEAR_MISS);
    judge_set_tag(&j, false);

    /* After 300 ms the same shot number is a new shot. */
    CHECK(feed(&j, 5000, 5, 4, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 5000 + JUDGE_MEMORY_MS, 5, 4, IR_HIT_2, 1, &r) == JUDGE_NONE);
    poll_all(&j, 6000, &r);

    /* Own shots and teammates. */
    CHECK(feed(&j, 7000, 1, 0, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 7005, 1, 0, IR_HIT_2, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 7010, 2, 0, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 7015, 2, 0, IR_HIT_2, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 7020, 2, 1, IR_NEAR_MISS, 1, &r) == JUDGE_NONE);
    CHECK(poll_all(&j, 7200, &r) == 0);
    judge_reset(&j, 1, false, true);            /* friendly fire on */
    CHECK(feed(&j, 8000, 2, 0, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 8005, 2, 0, IR_HIT_2, 1, &r) == JUDGE_HIT);
    CHECK(feed(&j, 8020, 2, 1, IR_NEAR_MISS, 1, &r) == JUDGE_NONE);
    CHECK(poll_all(&j, 8200, &r) == 0);         /* still no whizz from a teammate */
    judge_reset(&j, 1, true, false);            /* training: your own shots count */
    CHECK(feed(&j, 9000, 1, 0, IR_HIT_1, 1, &r) == JUDGE_NONE);
    CHECK(feed(&j, 9005, 1, 0, IR_HIT_2, 1, &r) == JUDGE_HIT);

    /* At most 5 near misses a second. */
    judge_reset(&j, 1, false, false);
    int whizz = 0;
    for (int i = 0; i < 12; i++) {
        feed(&j, 10000 + i * 80, 5 + (i & 1), (uint8_t)(i / 2), IR_NEAR_MISS, 1, &r);
        whizz += poll_all(&j, 10000 + i * 80 + 30, &r);
    }
    printf("  12 near misses in 1 s gave %d whizzes\n", whizz);
    CHECK(whizz == 5);

    /* Eight shooters at once. */
    judge_reset(&j, 1, false, false);
    int hits = 0;
    for (int s = 0; s < 8; s++) team_of[10 + s] = 2;
    for (int s = 0; s < 8; s++) hits += feed(&j, 20000, (uint8_t)(10 + s), 0, IR_HIT_1, 1, &r) == JUDGE_HIT;
    for (int s = 0; s < 8; s++) hits += feed(&j, 20005, (uint8_t)(10 + s), 0, IR_HIT_2, 1, &r) == JUDGE_HIT;
    CHECK(hits == 8);
}

/* Weapons: unknown means base; levels clamp; damage never rounds to 0. */
static void test_weapons(void)
{
    printf("weapons: lookup\n");
    CHECK(weapon_damage(WEAPON_BASE, 25, false) == 25);
    CHECK(weapon_damage(WEAPON_UNKNOWN, 25, false) == 25);
    CHECK(weapon_damage(WEAPON_RAPID, 25, false) == 15);
    CHECK(weapon_damage(WEAPON_RAPID, 1, false) == 1);
    CHECK(weapon_damage(WEAPON_BASE, 25, true) == 0);
    CHECK(weapon_hit_level(WEAPON_BASE, false) == 1 && weapon_hit_level(WEAPON_BASE, true) == 2);
    CHECK(weapon_hit_level(WEAPON_LONG_RANGE, true) == 3);
}

/* End to end: a target at the edge of the beam hears each hit message with
 * probability p and the stronger near miss with probability q. */
static void test_edge_of_beam(void)
{
    printf("whole shots, sensor model + judge (500 shots each)\n");
    printf("  hears hit msg  hears near miss   hits   near misses   nothing\n");
    double cases[][2] = { { 1.0, 1.0 }, { 0.9, 1.0 }, { 0.5, 1.0 }, { 0.2, 0.9 }, { 0.0, 0.8 }, { 0.0, 0.0 } };

    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        struct shot_judge j;
        struct judge_result r;
        int hits = 0, near = 0, none = 0;

        judge_init(&j, NULL, NULL);
        judge_reset(&j, 1, false, false);
        for (int s = 0; s < 500; s++) {
            uint32_t t0 = 100000u + (uint32_t)s * 400000u;  /* µs, 400 ms apart */
            struct ir_pulse p[IR_PULSES_PER_SHOT];
            uint32_t starts[MAX_STARTS];
            struct ir_frame f[8];
            size_t k = ir_encode_shot(&ir_profile_57k6, 7, (uint8_t)(s & 7), 555, 1, p, IR_PULSES_PER_SHOT);
            int n = 0;

            /* Drop whole messages by what this spot in the beam receives. */
            for (int msg = 0; msg < 3; msg++) {
                double pr = msg < 2 ? cases[c][0] : cases[c][1];
                double off = 0;
                for (int i = 0; i < msg * IR_PULSES_PER_MSG; i++) off += p[i].on + p[i].off;
                if (urand() < pr) {
                    n += pulse_starts(&ir_profile_57k6, &p[msg * IR_PULSES_PER_MSG], IR_PULSES_PER_MSG,
                                      t0 + off * 1e6 / 57600, 20, 0, &starts[n]);
                }
            }
            (void)k;
            int got = decode_all(&ir_profile_57k6, starts, n, f, 8);
            int before_h = hits, before_n = near;
            for (int i = 0; i < got; i++) {
                struct ir_msg m;
                if (f[i].nbits == 16 && ir_msg_unpack((uint16_t)f[i].word, 555, &m)) {
                    enum judge_event e = judge_msg(&j, f[i].end_us / 1000, &m, 1, &r);
                    hits += (e == JUDGE_HIT || e == JUDGE_LATE_HIT);
                }
            }
            uint32_t later = t0 / 1000 + 200;
            while (judge_poll(&j, later, &r) == JUDGE_NEAR_MISS) near++;
            if (hits == before_h && near == before_n) none++;
        }
        printf("  %8.0f%%      %8.0f%%        %4d   %6d       %4d\n",
               100 * cases[c][0], 100 * cases[c][1], hits, near, none);
        if (c == 0) CHECK(hits == 500);
        if (c == 4) CHECK(hits == 0 && near > 350);
        if (c == 5) CHECK(hits == 0 && near == 0);
    }
}

void gesture_tests(void);

int main(void)
{
    test_crc();
    test_timing();
    test_decode();
    test_noise();
    test_judge();
    test_weapons();
    test_edge_of_beam();
    gesture_tests();
    printf("\n%d checks, %d failed\n", checks, failures);
    printf(failures ? "FAILED\n" : "all checks passed\n");
    return failures != 0;
}

int ir_test_check(int ok, const char *what, int line);
int ir_test_check(int ok, const char *what, int line)
{
    checks++;
    if (!ok) {
        failures++;
        printf("  FAIL gesture line %d: %s\n", line, what);
    }
    return ok;
}
