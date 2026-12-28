/* Runs common/src/ir_hw.c on the laptop with stand-in nrfx functions.
 *
 * Send: the PWM buffer ir_hw builds is read back period by period, as the
 * hardware would play it, and checked against the pulses it was given.
 * Receive: those periods become sensor edges, captured the way GPIOTE + PPI +
 * TIMER would, and must decode back to the same messages.
 *
 * Built twice by the Makefile: four LED pins and two sensors at 57.6 kHz, and
 * one LED pin and one sensor at 38 kHz. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hwstub.h"
#include "ir_hw.h"

static int failures, checks;

#define CHECK(cond) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* ===== Stand-ins ===== */

nrfx_gpiote_t hw_gpiote;

static nrfx_pwm_config_t pwm_cfg;
static nrfx_pwm_event_handler_t pwm_handler;
static nrf_pwm_sequence_t seq;
static uint32_t seq_flags;
static int playbacks;
static void (*pwm_isr)(const void *);
static const void *pwm_isr_arg;

void hw_irq_connect(void (*isr)(const void *), const void *arg)
{
    pwm_isr = isr;
    pwm_isr_arg = arg;
}

int nrfx_pwm_init(nrfx_pwm_t *p, nrfx_pwm_config_t const *c, nrfx_pwm_event_handler_t h, void *ctx)
{
    (void)p; (void)ctx;
    pwm_cfg = *c;
    pwm_handler = h;
    return 0;
}

uint32_t nrfx_pwm_simple_playback(nrfx_pwm_t *p, nrf_pwm_sequence_t const *s, uint16_t n, uint32_t flags)
{
    (void)p;
    CHECK(n == 1);
    seq = *s;
    seq_flags = flags;
    playbacks++;
    return 0;
}

void nrfx_pwm_irq_handler(nrfx_pwm_t *p)
{
    (void)p;
    pwm_handler(NRFX_PWM_EVENT_FINISHED, NULL);
}

static nrfx_timer_config_t tim_cfg;
static uint32_t cc[8];
static uint32_t now_us;
static uint32_t capture_task[8];

int nrfx_timer_init(nrfx_timer_t *t, nrfx_timer_config_t const *c, nrfx_timer_event_handler_t h)
{
    (void)t;
    CHECK(h == NULL);
    tim_cfg = *c;
    return 0;
}
void nrfx_timer_enable(nrfx_timer_t *t) { (void)t; }
uint32_t nrfx_timer_capture(nrfx_timer_t *t, nrf_timer_cc_channel_t ch) { (void)t; cc[ch] = now_us; return now_us; }
uint32_t nrfx_timer_capture_get(nrfx_timer_t *t, nrf_timer_cc_channel_t ch) { (void)t; return cc[ch]; }
uint32_t nrfx_timer_capture_task_address_get(nrfx_timer_t *t, uint32_t ch) { (void)t; return 0x1000 + ch; }

#define MAXPINS 64
static struct {
    bool configured, enabled, irq;
    nrfx_gpiote_trigger_t trigger;
    nrf_gpio_pin_pull_t pull;
    nrfx_gpiote_interrupt_handler_t handler;
    void *ctx;
    uint8_t channel;
} pins[MAXPINS];
static uint8_t next_channel;

int nrfx_gpiote_channel_alloc(nrfx_gpiote_t *g, uint8_t *ch) { (void)g; *ch = next_channel++; return 0; }
int nrfx_gpiote_input_configure(nrfx_gpiote_t *g, nrfx_gpiote_pin_t pin, nrfx_gpiote_input_pin_config_t const *c)
{
    (void)g;
    if (pin >= MAXPINS) {
        return -EINVAL;
    }
    pins[pin].configured = true;
    pins[pin].pull = *c->p_pull_config;
    pins[pin].trigger = c->p_trigger_config->trigger;
    pins[pin].channel = *c->p_trigger_config->p_in_channel;
    pins[pin].handler = c->p_handler_config->handler;
    pins[pin].ctx = c->p_handler_config->p_context;
    return 0;
}
void nrfx_gpiote_trigger_enable(nrfx_gpiote_t const *g, nrfx_gpiote_pin_t pin, bool irq)
{
    (void)g;
    pins[pin].enabled = true;
    pins[pin].irq = irq;
}
uint32_t nrfx_gpiote_in_event_address_get(nrfx_gpiote_t const *g, nrfx_gpiote_pin_t pin) { (void)g; return 0x2000 + pin; }

int nrfx_gppi_conn_alloc(uint32_t eep, uint32_t tep, nrfx_gppi_handle_t *h)
{
    /* Remember which pin's event feeds which capture task. */
    capture_task[(eep - 0x2000) % 8] = tep;
    *h = eep;
    return 0;
}
void nrfx_gppi_conn_enable(nrfx_gppi_handle_t h) { (void)h; }

static struct k_timer *idle_timer;
void k_timer_init(struct k_timer *t, void (*fn)(struct k_timer *), void (*stop)(struct k_timer *))
{
    (void)stop;
    t->fn = fn;
    t->due_us = -1;
    idle_timer = t;
}
void k_timer_start(struct k_timer *t, k_timeout_t d, k_timeout_t p)
{
    (void)p;
    t->due_us = (int64_t)now_us + d.us;
}

/* ===== Helpers ===== */

#define TOP     ((16000000 + HW_ir_carrier_hz / 2) / HW_ir_carrier_hz)
#define V_OFF   0x8000
#define V_ON    (0x8000 | (TOP / 2))

/* The sequence as the PWM plays it: one entry per carrier period, the channel
 * that is lit (-1 for none), and its compare value. */
static int lit_ch[20000];
static uint16_t lit_val[20000];

static int expand(void)
{
    int n = 0;
    const nrf_pwm_values_individual_t *v = seq.values.p_individual;

    CHECK(seq.length % 4 == 0);
    for (int i = 0; i < seq.length / 4; i++) {
        uint16_t c[4] = { v[i].channel_0, v[i].channel_1, v[i].channel_2, v[i].channel_3 };
        int ch = -1, on = 0;

        for (int k = 0; k < 4; k++) {
            CHECK(c[k] & 0x8000);       /* polarity: high first, then low */
            if ((c[k] & 0x7FFF) != 0) {
                ch = k;
                on++;
            }
        }
        CHECK(on <= 1);                 /* never two branches at once */
        for (uint32_t r = 0; r <= seq.repeats && n < (int)(sizeof(lit_ch) / sizeof(lit_ch[0])); r++) {
            lit_ch[n] = ch;
            lit_val[n] = ch >= 0 ? (c[ch] & 0x7FFF) : 0;
            n++;
        }
    }
    return n;
}

static int expected_channel(uint8_t level)
{
    int ch = level == 0 ? 0 : level - 1;

    return ch >= HW_LEN_ir_led_gpios ? HW_LEN_ir_led_gpios - 1 : ch;
}

struct got { uint32_t word; uint8_t nbits, sensor; };
static struct got frames[64];
static int nframes;

static void on_frame(const struct ir_frame *f, uint8_t sensor)
{
    if (nframes < 64) {
        frames[nframes++] = (struct got){ f->word, f->nbits, sensor };
    }
}

/* Plays the expanded periods into every sensor: an edge at each IR-on start,
 * delayed by the sensor (a fixed 110 µs plus up to ±`jit` µs). */
static void play_into_sensors(int periods, uint32_t t0, int jit)
{
    const uint32_t hz = HW_ir_carrier_hz;

    for (int i = 0; i < periods; i++) {
        bool start = lit_ch[i] >= 0 && (i == 0 || lit_ch[i - 1] < 0);

        if (!start) {
            continue;
        }
        for (int s = 0; s < HW_LEN_ir_sensor_gpios; s++) {
            uint32_t pin = 36u + s;
            uint32_t t = t0 + (uint32_t)((uint64_t)i * 1000000 / hz) + 110 +
                         (jit ? (uint32_t)(rand() % (2 * jit + 1)) - jit : 0);

            /* PPI: the pin's event captures the timer into its channel. */
            uint32_t ch = capture_task[pin % 8] - 0x1000;

            now_us = t;
            cc[ch] = t;
            pins[pin].handler(pin, pins[pin].trigger, pins[pin].ctx);
        }
    }
    /* Then silence: the idle timer fires. */
    if (idle_timer->due_us >= 0) {
        now_us = (uint32_t)idle_timer->due_us;
        idle_timer->due_us = -1;
        idle_timer->fn(idle_timer);
    }
}

/* ===== Tests ===== */

static void test_init(void)
{
    printf("init (%d Hz, %d LED pin(s), %d sensor(s))\n", HW_ir_carrier_hz,
           HW_LEN_ir_led_gpios, HW_LEN_ir_sensor_gpios);
    CHECK(ir_hw_has_tx());
    CHECK(ir_hw_tx_init() == 0);
    CHECK(pwm_isr != NULL);
    CHECK(pwm_cfg.top_value == TOP);
    CHECK(pwm_cfg.base_clock == NRF_PWM_CLK_16MHz);
    CHECK(pwm_cfg.load_mode == NRF_PWM_LOAD_INDIVIDUAL);
    for (int k = 0; k < 4; k++) {
        CHECK(pwm_cfg.output_pins[k] == (k < HW_LEN_ir_led_gpios ? 36u + k : NRF_PWM_PIN_NOT_CONNECTED));
    }
    CHECK(ir_hw_profile()->carrier_hz == HW_ir_carrier_hz);

    CHECK(ir_hw_sensor_count() == HW_LEN_ir_sensor_gpios);
    CHECK(ir_hw_rx_init(on_frame) == 0);
    CHECK(tim_cfg.frequency == 1000000);
    CHECK(tim_cfg.bit_width == NRF_TIMER_BIT_WIDTH_32);
    for (int s = 0; s < HW_LEN_ir_sensor_gpios; s++) {
        uint32_t pin = 36u + s;

        CHECK(pins[pin].configured && pins[pin].enabled && pins[pin].irq);
        CHECK(pins[pin].trigger == NRFX_GPIOTE_TRIGGER_HITOLO);    /* active low */
        CHECK(pins[pin].pull == NRF_GPIO_PIN_PULLUP);
        CHECK(capture_task[pin % 8] == 0x1000u + s);               /* CC[s] */
    }
}

static void test_shot(uint8_t level, int jit)
{
    struct ir_pulse p[IR_PULSES_PER_SHOT];
    const uint16_t game = ir_game_id(0x00C0FFEE);
    size_t n = ir_encode_shot(ir_hw_profile(), 7, 5, game, level, p, IR_PULSES_PER_SHOT);

    printf("shot at level %u, sensor jitter ±%d us\n", level, jit);
    CHECK(n == IR_PULSES_PER_SHOT);
    CHECK(ir_hw_tx_play(p, n) == 0);
    CHECK(seq_flags & NRFX_PWM_FLAG_STOP);
    CHECK(seq.repeats == 0);
    CHECK(ir_hw_tx_busy());
    CHECK(ir_hw_tx_play(p, n) == -EBUSY);

    /* Period by period, the buffer matches the pulses. */
    int periods = expand();
    int at = 0;
    bool same = true;

    for (size_t i = 0; i < n; i++) {
        int want_ch = expected_channel(p[i].level);

        for (int c = 0; c < p[i].on; c++, at++) {
            same &= lit_ch[at] == want_ch && lit_val[at] == (V_ON & 0x7FFF);
        }
        for (int c = 0; c < p[i].off; c++, at++) {
            same &= lit_ch[at] == -1;
        }
    }
    CHECK(same);
    CHECK(periods == at + 1);           /* plus the dark value at the end */
    CHECK(lit_ch[periods - 1] == -1);
    CHECK(periods == (int)ir_pulses_cycles(p, n) + 1);
    /* The near miss (the last pulse) goes out one level up, at most L4. */
    CHECK(lit_ch[periods - 2] == expected_channel(level < 4 ? level + 1 : 4));

    /* The PWM finishes: ready for the next one. */
    pwm_isr(pwm_isr_arg);
    CHECK(!ir_hw_tx_busy());

    /* What the sensors make of it. */
    nframes = 0;
    play_into_sensors(periods, 5000000, jit);
    int want = 3 * HW_LEN_ir_sensor_gpios;
    int ok = 0;

    for (int i = 0; i < nframes; i++) {
        struct ir_msg m;

        if (frames[i].nbits == IR_MSG_BITS && ir_msg_unpack((uint16_t)frames[i].word, game, &m) &&
            m.shooter == 7 && m.shot == 5) {
            ok++;
        }
    }
    CHECK(nframes == want);
    CHECK(ok == want);
    printf("  %d of %d messages decoded on %d sensor(s), %d carrier periods (%.1f ms)\n",
           ok, want, HW_LEN_ir_sensor_gpios, periods, periods * 1000.0 / HW_ir_carrier_hz);
}

static void test_pairing(void)
{
    struct ir_pulse p[IR_PULSES_PER_PAIR];
    size_t n = ir_encode(ir_hw_profile(), ir_pair_pack(0xBEEF), IR_PAIR_BITS, 1, p, IR_PULSES_PER_PAIR);
    uint16_t addr = 0;

    printf("pairing message\n");
    CHECK(ir_hw_tx_play(p, n) == 0);
    int periods = expand();

    pwm_isr(pwm_isr_arg);
    nframes = 0;
    play_into_sensors(periods, 9000000, 5);
    CHECK(nframes == HW_LEN_ir_sensor_gpios);
    CHECK(nframes > 0 && frames[0].nbits == IR_PAIR_BITS);
    CHECK(nframes > 0 && ir_pair_unpack(frames[0].word, &addr) && addr == 0xBEEF);
}

static void test_limits(void)
{
    static struct ir_pulse big[60];

    printf("hold and limits\n");
    for (int i = 0; i < 60; i++) {
        big[i] = (struct ir_pulse){ .on = 8, .off = 17, .level = 1 };
    }
    CHECK(ir_hw_tx_play(big, 60) == -ENOMEM);   /* 1500 periods: too long */
    CHECK(!ir_hw_tx_busy());
    CHECK(ir_hw_tx_play(big, 52) == 0);          /* 1300 fits */
    pwm_isr(pwm_isr_arg);

    CHECK(ir_hw_tx_hold(4, 100) == -EINVAL);    /* L4 only in short pulses */
    CHECK(ir_hw_tx_hold(0, 100) == -EINVAL);
    CHECK(ir_hw_tx_hold(3, 100) == 0);
    CHECK(seq.length == 8);
    CHECK(seq.repeats == (uint32_t)(HW_ir_carrier_hz / 10 - 1));
    {
        const nrf_pwm_values_individual_t *v = seq.values.p_individual;
        uint16_t c[4] = { v[0].channel_0, v[0].channel_1, v[0].channel_2, v[0].channel_3 };

        CHECK(c[expected_channel(3)] == (0x8000 | TOP));   /* on for the whole period */
        CHECK(v[1].channel_0 == V_OFF && v[1].channel_1 == V_OFF &&
              v[1].channel_2 == V_OFF && v[1].channel_3 == V_OFF);
    }
    CHECK(ir_hw_tx_busy());
    pwm_isr(pwm_isr_arg);
    CHECK(!ir_hw_tx_busy());
}

int main(void)
{
    srand(1);
    test_init();
    for (uint8_t level = 1; level <= 4; level++) {
        test_shot(level, 0);
    }
    test_shot(2, 15);     /* 30 µs pulse to pulse, under the 43 µs limit */
    test_pairing();
    test_limits();
    printf("\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
