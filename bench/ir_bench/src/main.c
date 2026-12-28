/* IR bench test program, for pcb/ir-bench-test.md.
 *
 * The same image runs on both boards. The board with the LED sends; the board
 * with the sensor listens all the time and prints what it heard. Commands, in
 * the serial shell:
 *
 *   ir level <1-4>                 power level for send, shots and pulses
 *   ir send [batches]              20 numbered messages per batch, ~1 s each
 *   ir shots [n] [ms]              full shots (test 6), 250 ms apart
 *   ir pulses [n] [on] [period]    bare pulses for test 5 (1000, 8, 25 cycles)
 *   ir hold <1-3> [ms]             LED on steadily, to measure its current
 *   ir stats [reset [period]]      listener: time between pulse starts
 *   ir tally [reset]               listener: hits and near misses (test 6)
 *   ir info                        carrier, pins, counters
 *
 * Messages use game ID 0. A batch's messages all carry the batch number as the
 * shooter, and each has its own shot number and kind, so the listener can tell
 * which ones arrived. */

#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>

#include "ir_code.h"
#include "ir_hw.h"
#include "shot_judge.h"

LOG_MODULE_REGISTER(ir_bench, LOG_LEVEL_INF);

#define BATCH_SIZE      20
#define BATCH_GAP_MS    40      /* between messages in a batch */
#define BATCH_QUIET_MS  600     /* a batch is over after this much silence */
#define LISTENER_ID     31      /* the listener's own player ID, for the judge */

static uint8_t level = 1;
static struct ir_pulse pulses[64];

/* ===== Listener ===== */

struct heard {
    uint32_t word;
    uint8_t  nbits;
    uint8_t  sensor;
};
K_MSGQ_DEFINE(heard_q, sizeof(struct heard), 32, 4);

static struct k_work heard_work;
static struct k_work_delayable batch_work;
static struct k_work_delayable judge_work;

static uint8_t  batch_id;       /* 0 = none in progress */
static uint32_t batch_mask;
static uint32_t n_good, n_bad, n_pair;

static struct shot_judge judge;
static uint32_t n_hit, n_near, n_late;

/* Pulse spacing, from the sensor interrupt. */
static struct {
    uint32_t last[IR_HW_MAX_SENSORS];
    uint32_t expect_us, min, max, count, outside;
    uint64_t sum;
} st;

static void stats_reset(uint32_t period_cycles)
{
    unsigned int key = irq_lock();
    uint32_t hz = ir_hw_profile()->carrier_hz;

    memset(&st, 0, sizeof(st));
    st.expect_us = (uint32_t)((uint64_t)period_cycles * 1000000 / hz);
    st.min = UINT32_MAX;
    irq_unlock(key);
}

static void on_pulse(uint8_t sensor, uint32_t t_us)
{
    uint32_t d = t_us - st.last[sensor];

    st.last[sensor] = t_us;
    /* Only gaps near the expected one: the rest are between bursts. */
    if (d * 2 >= st.expect_us && d * 2 <= st.expect_us * 3) {
        st.min = MIN(st.min, d);
        st.max = MAX(st.max, d);
        st.sum += d;
        st.count++;
    } else {
        st.outside++;
    }
}

static void on_frame(const struct ir_frame *f, uint8_t sensor)
{
    struct heard h = { .word = f->word, .nbits = f->nbits, .sensor = sensor };

    if (k_msgq_put(&heard_q, &h, K_NO_WAIT) == 0) {
        k_work_submit(&heard_work);
    }
}

static void batch_report(void)
{
    if (batch_id) {
        uint32_t got = (uint32_t)__builtin_popcount(batch_mask);

        LOG_INF("batch %u: %u/%u", batch_id, got, BATCH_SIZE);
        batch_id = 0;
        batch_mask = 0;
    }
}

static void batch_work_handler(struct k_work *w)
{
    ARG_UNUSED(w);
    batch_report();
}

static void count_judge(const struct judge_result *r)
{
    switch (r->event) {
    case JUDGE_HIT:
        n_hit++;
        break;
    case JUDGE_NEAR_MISS:
        n_near++;
        break;
    case JUDGE_LATE_HIT:
        n_late++;       /* first counted as a near miss, then upgraded */
        n_near--;
        n_hit++;
        break;
    default:
        break;
    }
}

static void judge_work_handler(struct k_work *w)
{
    struct judge_result r;
    uint32_t now = k_uptime_get_32();

    ARG_UNUSED(w);
    while (judge_poll(&judge, now, &r) != JUDGE_NONE) {
        count_judge(&r);
    }
    uint32_t due = judge_next_due(&judge, now);

    if (due - now < 1000) {
        k_work_reschedule(&judge_work, K_MSEC(due - now));
    }
}

static void heard_work_handler(struct k_work *w)
{
    struct heard h;

    ARG_UNUSED(w);
    while (k_msgq_get(&heard_q, &h, K_NO_WAIT) == 0) {
        struct ir_msg m;
        struct judge_result r;

        if (h.nbits == IR_PAIR_BITS) {
            n_pair++;
            continue;
        }
        if (!ir_msg_unpack((uint16_t)h.word, 0, &m)) {
            n_bad++;
            continue;
        }
        n_good++;

        /* Batch counting. */
        if (m.shooter != batch_id) {
            batch_report();
            batch_id = m.shooter;
        }
        unsigned int idx = m.kind * 8u + m.shot;

        if (idx < BATCH_SIZE) {
            batch_mask |= BIT(idx);
        }
        k_work_reschedule(&batch_work, K_MSEC(BATCH_QUIET_MS));

        /* Shot judging, for `ir tally`. */
        if (judge_msg(&judge, k_uptime_get_32(), &m, (uint8_t)BIT(h.sensor), &r) != JUDGE_NONE) {
            count_judge(&r);
        }
        judge_work_handler(NULL);
    }
}

/* ===== Sender ===== */

static void wait_tx(void)
{
    while (ir_hw_tx_busy()) {
        k_usleep(200);
    }
}

static int play(const struct shell *sh, size_t n)
{
    wait_tx();
    int err = ir_hw_tx_play(pulses, n);

    if (err) {
        shell_error(sh, "send failed (%d)", err);
    }
    return err;
}

static uint32_t arg_or(size_t argc, char **argv, size_t i, uint32_t def)
{
    return argc > i ? (uint32_t)strtoul(argv[i], NULL, 0) : def;
}

static bool need_tx(const struct shell *sh)
{
    if (!ir_hw_has_tx()) {
        shell_error(sh, "this board has no IR LED in its devicetree");
        return false;
    }
    return true;
}

static int cmd_level(const struct shell *sh, size_t argc, char **argv)
{
    uint32_t l = arg_or(argc, argv, 1, 0);

    if (l < 1 || l > 4) {
        shell_error(sh, "level is 1-4");
        return -EINVAL;
    }
    level = (uint8_t)l;
    shell_print(sh, "level %u%s", level, level == 4 ? " (200 mA: short bursts only)" : "");
    return 0;
}

static int cmd_send(const struct shell *sh, size_t argc, char **argv)
{
    static uint8_t next_batch;
    uint32_t batches = arg_or(argc, argv, 1, 1);

    if (!need_tx(sh)) {
        return -ENODEV;
    }
    for (uint32_t b = 0; b < batches; b++) {
        next_batch = next_batch % IR_MAX_SHOOTER + 1;
        for (unsigned int i = 0; i < BATCH_SIZE; i++) {
            struct ir_msg m = { .shooter = next_batch, .shot = i % 8, .kind = i / 8 };
            size_t n = ir_encode(ir_hw_profile(), ir_msg_pack(&m, 0), IR_MSG_BITS, level,
                                 pulses, ARRAY_SIZE(pulses));

            if (play(sh, n)) {
                return -EIO;
            }
            k_msleep(BATCH_GAP_MS);
        }
        shell_print(sh, "batch %u sent at level %u", next_batch, level);
        k_msleep(BATCH_QUIET_MS + 400);
    }
    return 0;
}

static int cmd_shots(const struct shell *sh, size_t argc, char **argv)
{
    static uint8_t shot;
    uint32_t n = arg_or(argc, argv, 1, 10);
    uint32_t ms = arg_or(argc, argv, 2, 250);

    if (!need_tx(sh)) {
        return -ENODEV;
    }
    if (ms < 200) {
        /* The listener plays at most 5 near misses a second, like the game. */
        shell_warn(sh, "under 200 ms apart, near misses will be undercounted");
    }
    int64_t t0 = k_uptime_get();

    for (uint32_t i = 0; i < n; i++) {
        shot = (shot + 1) & 7;
        size_t np = ir_encode_shot(ir_hw_profile(), 1, shot, 0, level, pulses, ARRAY_SIZE(pulses));

        if (play(sh, np)) {
            return -EIO;
        }
        k_msleep(ms);
    }
    shell_print(sh, "%u shots at level %u in %lld ms; one shot is %u carrier cycles",
                n, level, k_uptime_get() - t0, (unsigned int)ir_pulses_cycles(pulses,
                ir_encode_shot(ir_hw_profile(), 1, 0, 0, level, pulses, ARRAY_SIZE(pulses))));
    return 0;
}

static int cmd_pulses(const struct shell *sh, size_t argc, char **argv)
{
    uint32_t n = arg_or(argc, argv, 1, 1000);
    uint32_t on = arg_or(argc, argv, 2, 8);
    uint32_t period = arg_or(argc, argv, 3, 25);

    if (!need_tx(sh)) {
        return -ENODEV;
    }
    if (on < 1 || period <= on) {
        shell_error(sh, "need 1 <= on < period");
        return -EINVAL;
    }
    /* In chunks the PWM buffer can hold. The gap between chunks is a little
     * longer, and the listener's stats leave it out. */
    uint32_t per_chunk = MIN(ARRAY_SIZE(pulses), IR_HW_MAX_PERIODS / period);

    for (uint32_t k = 0; k < per_chunk; k++) {
        pulses[k] = (struct ir_pulse){ .on = (uint16_t)on, .off = (uint16_t)(period - on),
                                       .level = level };
    }
    for (uint32_t sent = 0; sent < n; sent += per_chunk) {
        if (play(sh, MIN(per_chunk, n - sent))) {
            return -EIO;
        }
    }
    wait_tx();
    shell_print(sh, "%u pulses of %u cycles every %u (%u us) at level %u", n, on, period,
                (unsigned int)((uint64_t)period * 1000000 / ir_hw_profile()->carrier_hz), level);
    return 0;
}

static int cmd_hold(const struct shell *sh, size_t argc, char **argv)
{
    uint32_t l = arg_or(argc, argv, 1, 1);
    uint32_t ms = arg_or(argc, argv, 2, 2000);

    if (!need_tx(sh)) {
        return -ENODEV;
    }
    wait_tx();
    int err = ir_hw_tx_hold((uint8_t)l, ms);

    if (err) {
        shell_error(sh, "hold failed (%d); levels 1-3 only", err);
        return err;
    }
    shell_print(sh, "LED on at level %u for %u ms: read the current now", l, ms);
    return 0;
}

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "reset") == 0) {
        uint32_t period = arg_or(argc, argv, 2, 25);

        stats_reset(period);
        shell_print(sh, "stats reset, expecting a pulse every %u us", st.expect_us);
        return 0;
    }
    unsigned int key = irq_lock();
    uint32_t count = st.count, mn = st.min, mx = st.max, out = st.outside, exp = st.expect_us;
    uint64_t sum = st.sum;

    irq_unlock(key);
    if (count == 0) {
        shell_print(sh, "no pulses yet (%u outside the window)", out);
        return 0;
    }
    int32_t worst = MAX((int32_t)(mx - exp), (int32_t)(exp - mn));

    shell_print(sh, "%u gaps: shortest %u us, longest %u us, average %u us, expected %u us",
                count, mn, mx, (uint32_t)(sum / count), exp);
    shell_print(sh, "worst error %d us (limit for the 57.6 kHz message: 43 us). "
                "%u gaps outside the window", worst, out);
    return 0;
}

static int cmd_tally(const struct shell *sh, size_t argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "reset") == 0) {
        judge_reset(&judge, LISTENER_ID, false, false);
        n_hit = n_near = n_late = 0;
        shell_print(sh, "tally reset");
        return 0;
    }
    shell_print(sh, "hits %u (of them %u late), near misses %u", n_hit, n_late, n_near);
    return 0;
}

static int cmd_info(const struct shell *sh, size_t argc, char **argv)
{
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
    shell_print(sh, "carrier %u Hz, LED %s, %u sensor(s), level %u",
                ir_hw_profile()->carrier_hz, ir_hw_has_tx() ? "yes" : "no",
                ir_hw_sensor_count(), level);
    shell_print(sh, "heard: %u good, %u failed the check, %u pairing", n_good, n_bad, n_pair);
    for (uint8_t i = 0; i < ir_hw_sensor_count(); i++) {
        shell_print(sh, "sensor %u: %u broken messages", i, ir_hw_rx_errors(i));
    }
    return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_ir,
    SHELL_CMD_ARG(level, NULL, "<1-4> power level", cmd_level, 2, 0),
    SHELL_CMD_ARG(send, NULL, "[batches] 20 numbered messages per batch", cmd_send, 1, 1),
    SHELL_CMD_ARG(shots, NULL, "[n] [ms] full shots", cmd_shots, 1, 2),
    SHELL_CMD_ARG(pulses, NULL, "[n] [on] [period] bare pulses, in carrier cycles", cmd_pulses, 1, 3),
    SHELL_CMD_ARG(hold, NULL, "<1-3> [ms] LED on steadily", cmd_hold, 1, 2),
    SHELL_CMD_ARG(stats, NULL, "[reset [period]] time between pulse starts", cmd_stats, 1, 2),
    SHELL_CMD_ARG(tally, NULL, "[reset] hits and near misses", cmd_tally, 1, 1),
    SHELL_CMD_ARG(info, NULL, "carrier, pins, counters", cmd_info, 1, 0),
    SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(ir, &sub_ir, "IR bench test", NULL);

int main(void)
{
    k_work_init(&heard_work, heard_work_handler);
    k_work_init_delayable(&batch_work, batch_work_handler);
    k_work_init_delayable(&judge_work, judge_work_handler);
    judge_init(&judge, NULL, NULL);
    judge_reset(&judge, LISTENER_ID, false, false);
    stats_reset(25);

    if (ir_hw_has_tx() && ir_hw_tx_init() == 0) {
        LOG_INF("LED ready");
    }
    if (ir_hw_sensor_count() > 0 && ir_hw_rx_init(on_frame) == 0) {
        ir_hw_rx_set_pulse_hook(on_pulse);
        LOG_INF("listening");
    }
    LOG_INF("IR bench, %u Hz. Type 'ir' for commands.", ir_hw_profile()->carrier_hz);
    return 0;
}
