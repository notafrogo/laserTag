/* IR send and receive with nrfx (PWM, GPIOTE, GPPI, TIMER). See ir_hw.h.
 *
 * Written against nrfx 4 as shipped in nRF Connect SDK v3.2-v3.4. Not yet
 * built with the SDK or run on hardware. */

#include "ir_hw.h"

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <soc.h>

LOG_MODULE_REGISTER(ir_hw, LOG_LEVEL_INF);

#define IR_USER DT_PATH(zephyr_user)

#define HAS_TX (DT_NODE_HAS_PROP(IR_USER, ir_pwm) && DT_NODE_HAS_PROP(IR_USER, ir_led_gpios))
#define HAS_RX (DT_NODE_HAS_PROP(IR_USER, ir_timer) && DT_NODE_HAS_PROP(IR_USER, ir_sensor_gpios))

#define CARRIER_HZ DT_PROP_OR(IR_USER, ir_carrier_hz, 57600)

const struct ir_profile *ir_hw_profile(void)
{
    return CARRIER_HZ == 38000 ? &ir_profile_38k : &ir_profile_57k6;
}

/* ===== Send ===== */

#if HAS_TX
#include <nrfx_pwm.h>

#define PWM_NODE    DT_PHANDLE(IR_USER, ir_pwm)
#define N_LED       DT_PROP_LEN(IR_USER, ir_led_gpios)
#define PWM_TOP     ((16000000 + CARRIER_HZ / 2) / CARRIER_HZ)
/* Bit 15 set: high from the start of the period until the compare value. */
#define V_OFF       (0x8000 | 0)
#define V_ON        (0x8000 | (PWM_TOP / 2))
#define V_STEADY    (0x8000 | PWM_TOP)

#define LED_PIN(i) COND_CODE_1(DT_PROP_HAS_IDX(IR_USER, ir_led_gpios, i), \
                               (NRF_DT_GPIOS_TO_PSEL_BY_IDX(IR_USER, ir_led_gpios, i)), \
                               (NRF_PWM_PIN_NOT_CONNECTED))

BUILD_ASSERT(N_LED >= 1 && N_LED <= 4, "ir-led-gpios needs 1 to 4 entries");
BUILD_ASSERT(DT_NODE_HAS_STATUS(PWM_NODE, disabled),
             "the IR PWM must be disabled in devicetree so Zephyr's driver leaves it alone");

static nrfx_pwm_t pwm = NRFX_PWM_INSTANCE(DT_REG_ADDR(PWM_NODE));
static const uint32_t led_pins[4] = { LED_PIN(0), LED_PIN(1), LED_PIN(2), LED_PIN(3) };
/* EasyDMA reads this while sending: RAM, not the stack. */
static nrf_pwm_values_individual_t seq_vals[IR_HW_MAX_PERIODS + 1];
static atomic_t tx_busy;
static bool tx_ready;

static void pwm_isr(const void *arg)
{
    nrfx_pwm_irq_handler((nrfx_pwm_t *)arg);
}

static void pwm_handler(nrfx_pwm_event_type_t event, void *ctx)
{
    ARG_UNUSED(ctx);
    if (event == NRFX_PWM_EVENT_FINISHED || event == NRFX_PWM_EVENT_STOPPED) {
        atomic_set(&tx_busy, 0);
    }
}

bool ir_hw_has_tx(void)
{
    return true;
}

int ir_hw_tx_init(void)
{
    nrfx_pwm_config_t cfg = NRFX_PWM_DEFAULT_CONFIG(led_pins[0], led_pins[1],
                                                    led_pins[2], led_pins[3]);

    cfg.base_clock = NRF_PWM_CLK_16MHz;
    cfg.count_mode = NRF_PWM_MODE_UP;
    cfg.top_value = PWM_TOP;
    cfg.load_mode = NRF_PWM_LOAD_INDIVIDUAL;
    cfg.step_mode = NRF_PWM_STEP_AUTO;

    IRQ_CONNECT(DT_IRQN(PWM_NODE), DT_IRQ(PWM_NODE, priority), pwm_isr, &pwm, 0);
    irq_enable(DT_IRQN(PWM_NODE));

    int err = nrfx_pwm_init(&pwm, &cfg, pwm_handler, NULL);

    if (err && err != -EALREADY) {
        LOG_ERR("IR PWM init failed (%d)", err);
        return err;
    }
#if defined(CONFIG_SOC_SERIES_NRF52X)
    /* High drive, as before: the pin may feed the LED driver's gate directly. */
    for (int i = 0; i < N_LED; i++) {
        nrf_gpio_cfg(led_pins[i], NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_DISCONNECT,
                     NRF_GPIO_PIN_PULLDOWN, NRF_GPIO_PIN_H0H1, NRF_GPIO_PIN_NOSENSE);
    }
#endif
    tx_ready = true;
    LOG_INF("IR TX: %u Hz carrier (top %u), %d LED level pin(s)", CARRIER_HZ, PWM_TOP, N_LED);
    return 0;
}

static void set_level(nrf_pwm_values_individual_t *v, uint8_t level, uint16_t value)
{
    uint8_t ch = level == 0 ? 0 : level - 1;

    if (ch >= N_LED) {
        ch = N_LED - 1;     /* fewer pins than levels: the last pin takes the rest */
    }
    v->channel_0 = ch == 0 ? value : V_OFF;
    v->channel_1 = ch == 1 ? value : V_OFF;
    v->channel_2 = ch == 2 ? value : V_OFF;
    v->channel_3 = ch == 3 ? value : V_OFF;
}

static const nrf_pwm_values_individual_t all_off = { V_OFF, V_OFF, V_OFF, V_OFF };

static int start(size_t steps, uint32_t repeats)
{
    nrf_pwm_sequence_t seq = {
        .values.p_individual = seq_vals,
        .length = (uint16_t)(steps * 4),
        .repeats = repeats,
        .end_delay = 0,
    };

    nrfx_pwm_simple_playback(&pwm, &seq, 1, NRFX_PWM_FLAG_STOP);
    return 0;
}

int ir_hw_tx_play(const struct ir_pulse *p, size_t n)
{
    size_t k = 0;

    if (!tx_ready) {
        return -ENODEV;
    }
    if (!atomic_cas(&tx_busy, 0, 1)) {
        return -EBUSY;
    }
    for (size_t i = 0; i < n; i++) {
        if (k + p[i].on + p[i].off > IR_HW_MAX_PERIODS) {
            atomic_set(&tx_busy, 0);
            return -ENOMEM;
        }
        for (uint16_t c = 0; c < p[i].on; c++) {
            set_level(&seq_vals[k++], p[i].level, V_ON);
        }
        for (uint16_t c = 0; c < p[i].off; c++) {
            seq_vals[k++] = all_off;
        }
    }
    /* End dark: the pins keep the last value once the sequence stops. */
    seq_vals[k++] = all_off;
    return start(k, 0);
}

bool ir_hw_tx_busy(void)
{
    return atomic_get(&tx_busy) != 0;
}

int ir_hw_tx_hold(uint8_t level, uint32_t ms)
{
    if (!tx_ready) {
        return -ENODEV;
    }
    if (level < 1 || level > 3) {
        return -EINVAL;     /* L4 (200 mA) is only allowed in short pulses */
    }
    if (!atomic_cas(&tx_busy, 0, 1)) {
        return -EBUSY;
    }
    uint32_t periods = (uint32_t)((uint64_t)ms * CARRIER_HZ / 1000);

    set_level(&seq_vals[0], level, V_STEADY);
    seq_vals[1] = all_off;
    /* Each value plays repeats + 1 periods, so the LED is on for `ms`, then
     * dark for as long: ir_hw_tx_busy() stays true for twice `ms`. */
    return start(2, periods > 0 ? periods - 1 : 0);
}

#else /* !HAS_TX */

bool ir_hw_has_tx(void) { return false; }
int  ir_hw_tx_init(void) { return -ENODEV; }
int  ir_hw_tx_play(const struct ir_pulse *p, size_t n) { ARG_UNUSED(p); ARG_UNUSED(n); return -ENODEV; }
bool ir_hw_tx_busy(void) { return false; }
int  ir_hw_tx_hold(uint8_t level, uint32_t ms) { ARG_UNUSED(level); ARG_UNUSED(ms); return -ENODEV; }

#endif /* HAS_TX */

/* ===== Receive ===== */

#if HAS_RX
#include <nrfx_gpiote.h>
#include <nrfx_timer.h>
#include <helpers/nrfx_gppi.h>
#include <gpiote_nrfx.h>

#define TIMER_NODE  DT_PHANDLE(IR_USER, ir_timer)
#define N_SENS      DT_PROP_LEN(IR_USER, ir_sensor_gpios)

BUILD_ASSERT(N_SENS >= 1 && N_SENS <= IR_HW_MAX_SENSORS, "1 to 4 IR sensors");
BUILD_ASSERT(DT_NODE_HAS_STATUS(TIMER_NODE, disabled),
             "the IR timer must be disabled in devicetree so nothing else claims it");

#define SENS_PIN(i)     NRF_DT_GPIOS_TO_PSEL_BY_IDX(IR_USER, ir_sensor_gpios, i)
#define SENS_FLAGS(i)   DT_GPIO_FLAGS_BY_IDX(IR_USER, ir_sensor_gpios, i)
/* The GPIOTE instance that serves this pin's port. */
#define SENS_GPIOTE(i)  (&GPIOTE_NRFX_INST_BY_NODE(DT_PHANDLE( \
                             DT_GPIO_CTLR_BY_IDX(IR_USER, ir_sensor_gpios, i), gpiote_instance)))

#define SENS_ENTRY(i, ...) { .pin = SENS_PIN(i), .flags = SENS_FLAGS(i), .gpiote = SENS_GPIOTE(i) }

struct sensor {
    uint32_t         pin;
    uint32_t         flags;
    nrfx_gpiote_t   *gpiote;
    uint8_t          channel;
    nrfx_gppi_handle_t ppi;
    struct ir_decoder dec;
};

static struct sensor sensors[N_SENS] = { LISTIFY(N_SENS, SENS_ENTRY, (,)) };
static nrfx_timer_t timer = NRFX_TIMER_INSTANCE(DT_REG_ADDR(TIMER_NODE));
static ir_hw_frame_cb_t frame_cb;
static ir_hw_pulse_cb_t pulse_hook;
static struct k_timer idle_timer;

uint8_t ir_hw_sensor_count(void)
{
    return N_SENS;
}

void ir_hw_rx_set_pulse_hook(ir_hw_pulse_cb_t cb)
{
    pulse_hook = cb;
}

uint32_t ir_hw_rx_errors(uint8_t sensor)
{
    return sensor < N_SENS ? sensors[sensor].dec.errors : 0;
}

/* GPIOTE interrupt: the edge time is already in CC[i]. */
static void edge_handler(nrfx_gpiote_pin_t pin, nrfx_gpiote_trigger_t trigger, void *ctx)
{
    uint8_t i = (uint8_t)(uintptr_t)ctx;
    struct ir_frame f;

    ARG_UNUSED(pin);
    ARG_UNUSED(trigger);
    if (i >= N_SENS) {
        return;
    }
    uint32_t t = nrfx_timer_capture_get(&timer, (nrf_timer_cc_channel_t)i);
    /* The idle timer runs in another interrupt that may preempt this one. */
    unsigned int key = irq_lock();
    bool done = ir_decoder_pulse(&sensors[i].dec, t, &f);

    irq_unlock(key);
    if (pulse_hook) {
        pulse_hook(i, t);
    }
    if (done && frame_cb) {
        frame_cb(&f, i);
    }
    /* A message ends with silence: look again once it has gone on long enough. */
    k_timer_start(&idle_timer, K_USEC(sensors[i].dec.idle_us + 200), K_NO_WAIT);
}

static void idle_handler(struct k_timer *t)
{
    ARG_UNUSED(t);
    unsigned int key = irq_lock();
    uint32_t now = nrfx_timer_capture(&timer, (nrf_timer_cc_channel_t)N_SENS);
    struct ir_frame f;

    for (uint8_t i = 0; i < N_SENS; i++) {
        if (ir_decoder_idle(&sensors[i].dec, now, &f) && frame_cb) {
            frame_cb(&f, i);
        }
    }
    irq_unlock(key);
}

int ir_hw_rx_init(ir_hw_frame_cb_t cb)
{
    nrfx_timer_config_t tcfg = NRFX_TIMER_DEFAULT_CONFIG(1000000);
    int err;

    frame_cb = cb;
    tcfg.bit_width = NRF_TIMER_BIT_WIDTH_32;
    err = nrfx_timer_init(&timer, &tcfg, NULL);
    if (err && err != -EALREADY) {
        LOG_ERR("IR timer init failed (%d)", err);
        return err;
    }
    nrfx_timer_enable(&timer);
    k_timer_init(&idle_timer, idle_handler, NULL);

    for (uint8_t i = 0; i < N_SENS; i++) {
        struct sensor *s = &sensors[i];
        bool active_low = (s->flags & GPIO_ACTIVE_LOW) != 0;
        nrf_gpio_pin_pull_t pull = (s->flags & GPIO_PULL_UP) ? NRF_GPIO_PIN_PULLUP :
                                   (s->flags & GPIO_PULL_DOWN) ? NRF_GPIO_PIN_PULLDOWN :
                                   NRF_GPIO_PIN_NOPULL;

        ir_decoder_init(&s->dec, ir_hw_profile());
        err = nrfx_gpiote_channel_alloc(s->gpiote, &s->channel);
        if (err) {
            LOG_ERR("IR sensor %u: no GPIOTE channel (%d)", i, err);
            return err;
        }
        /* A pulse starts when the output turns active. */
        nrfx_gpiote_trigger_config_t trig = {
            .trigger = active_low ? NRFX_GPIOTE_TRIGGER_HITOLO : NRFX_GPIOTE_TRIGGER_LOTOHI,
            .p_in_channel = &s->channel,
        };
        nrfx_gpiote_handler_config_t handler = {
            .handler = edge_handler,
            .p_context = (void *)(uintptr_t)i,
        };
        nrfx_gpiote_input_pin_config_t pcfg = {
            .p_pull_config = &pull,
            .p_trigger_config = &trig,
            .p_handler_config = &handler,
        };

        err = nrfx_gpiote_input_configure(s->gpiote, s->pin, &pcfg);
        if (err) {
            LOG_ERR("IR sensor %u: input config failed (%d)", i, err);
            return err;
        }
        err = nrfx_gppi_conn_alloc(nrfx_gpiote_in_event_address_get(s->gpiote, s->pin),
                                   nrfx_timer_capture_task_address_get(&timer, i),
                                   &s->ppi);
        if (err) {
            LOG_ERR("IR sensor %u: no PPI channel (%d)", i, err);
            return err;
        }
        nrfx_gppi_conn_enable(s->ppi);
        nrfx_gpiote_trigger_enable(s->gpiote, s->pin, true);
    }
    LOG_INF("IR RX: %d sensor(s), %u Hz carrier", N_SENS, CARRIER_HZ);
    return 0;
}

#else /* !HAS_RX */

uint8_t ir_hw_sensor_count(void) { return 0; }
int  ir_hw_rx_init(ir_hw_frame_cb_t cb) { ARG_UNUSED(cb); return -ENODEV; }
void ir_hw_rx_set_pulse_hook(ir_hw_pulse_cb_t cb) { ARG_UNUSED(cb); }
uint32_t ir_hw_rx_errors(uint8_t sensor) { ARG_UNUSED(sensor); return 0; }

#endif /* HAS_RX */
