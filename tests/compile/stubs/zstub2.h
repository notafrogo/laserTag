/* More stand-ins: kernel bits, devicetree, nrfx 4, sensor. Type checks only. */
#ifndef ZSTUB2_H
#define ZSTUB2_H
#include <stdint.h>
#ifndef ZS_ALIAS
#define ZS_ALIAS 0
#endif
typedef long atomic_val_t;
bool atomic_cas(atomic_t *a, atomic_val_t o, atomic_val_t n);
atomic_val_t atomic_clear(atomic_t *a);
atomic_val_t atomic_or(atomic_t *a, atomic_val_t v);
#define K_USEC(x) ((k_timeout_t){ (x) / 1000 })
int32_t k_sleep(k_timeout_t t);
struct k_thread { int x; };
typedef void (*k_thread_entry_t)(void *, void *, void *);
void *k_thread_create(struct k_thread *t, char *stack, size_t sz, k_thread_entry_t e,
                      void *a, void *b, void *c, int prio, uint32_t opt, k_timeout_t d);
int k_thread_name_set(struct k_thread *t, const char *n);
bool k_work_delayable_is_pending(const struct k_work_delayable *w);
bool device_is_ready(const struct device *d);
#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define GPIO_ACTIVE_HIGH 0
#define GPIO_ACTIVE_LOW  (1 << 0)
#define GPIO_PULL_UP     (1 << 4)
#define GPIO_PULL_DOWN   (1 << 5)
unsigned int irq_lock(void);
void irq_unlock(unsigned int k);
void irq_enable(unsigned int irq);
#define IRQ_CONNECT(irq, prio, isr, arg, flags) do { void (*zs_isr)(const void *) = (isr); (void)zs_isr; (void)(arg); } while (0)
/* sensor */
struct sensor_value { int32_t val1, val2; };
enum sensor_channel { SENSOR_CHAN_ACCEL_XYZ = 3 };
int sensor_sample_fetch(const struct device *d);
int sensor_channel_get(const struct device *d, enum sensor_channel c, struct sensor_value *v);
/* devicetree: values picked per test build with -D */
#define ZS_DEPAREN(...) __VA_ARGS__
#define COND_CODE_1(f, a, b) ((f) ? ZS_DEPAREN a : ZS_DEPAREN b)
#define DT_PATH(...) 0
#define DT_NODE_HAS_PROP(n, p) ZS_HAS_##p
#define DT_PROP_OR(n, p, d) ZS_##p
#define DT_PHANDLE(n, p) 0
#define DT_PROP_LEN(n, p) ZS_LEN_##p
#define DT_PROP_HAS_IDX(n, p, i) ((i) < ZS_LEN_##p)
#define DT_NODE_HAS_STATUS(n, s) ZS_STATUS_##s
#define ZS_STATUS_disabled 1
#ifndef ZS_STATUS_okay
#define ZS_STATUS_okay 0
#endif
#define DT_REG_ADDR(n) 0x40000000u
#define DT_IRQN(n) 1
#define DT_IRQ(n, p) 1
#define DT_GPIO_FLAGS_BY_IDX(n, p, i) (GPIO_PULL_UP | GPIO_ACTIVE_LOW)
#define DT_GPIO_CTLR_BY_IDX(n, p, i) 0
#define NRF_DT_GPIOS_TO_PSEL_BY_IDX(n, p, i) (36u + (i))
#define ZS_L1(F, s) F(0, ~)
#define ZS_L2(F, s) ZS_L1(F, s) ZS_DEPAREN s F(1, ~)
#define ZS_L3(F, s) ZS_L2(F, s) ZS_DEPAREN s F(2, ~)
#define ZS_L4(F, s) ZS_L3(F, s) ZS_DEPAREN s F(3, ~)
#define ZS_LX(n, F, s) ZS_L##n(F, s)
#define LISTIFY(n, F, s) ZS_LX(n, F, s)
/* nrfx: gpio */
typedef enum { NRF_GPIO_PIN_NOPULL, NRF_GPIO_PIN_PULLDOWN, NRF_GPIO_PIN_PULLUP } nrf_gpio_pin_pull_t;
enum { NRF_GPIO_PIN_DIR_OUTPUT = 1, NRF_GPIO_PIN_INPUT_DISCONNECT = 1, NRF_GPIO_PIN_H0H1 = 3, NRF_GPIO_PIN_NOSENSE = 0 };
void nrf_gpio_cfg(uint32_t pin, int dir, int input, nrf_gpio_pin_pull_t pull, int drive, int sense);
/* nrfx: pwm */
typedef struct { void *p_reg; uint8_t drv_inst_idx; } nrfx_pwm_t;
#define NRFX_PWM_INSTANCE(addr) { (void *)(uintptr_t)(addr), 0 }
#define NRF_PWM_PIN_NOT_CONNECTED 0xFFFFFFFFu
typedef enum { NRF_PWM_CLK_16MHz } nrf_pwm_clk_t;
typedef enum { NRF_PWM_MODE_UP } nrf_pwm_mode_t;
typedef enum { NRF_PWM_LOAD_INDIVIDUAL = 2 } nrf_pwm_dec_load_t;
typedef enum { NRF_PWM_STEP_AUTO } nrf_pwm_dec_step_t;
typedef struct {
    uint32_t output_pins[4]; bool pin_inverted[4]; uint8_t irq_priority;
    nrf_pwm_clk_t base_clock; nrf_pwm_mode_t count_mode; uint16_t top_value;
    nrf_pwm_dec_load_t load_mode; nrf_pwm_dec_step_t step_mode; bool skip_gpio_cfg; bool skip_psel_cfg;
} nrfx_pwm_config_t;
#define NRFX_PWM_DEFAULT_CONFIG(a, b, c, d) { .output_pins = { a, b, c, d }, .top_value = 1000 }
typedef struct { uint16_t channel_0, channel_1, channel_2, channel_3; } nrf_pwm_values_individual_t;
typedef union { const uint16_t *p_raw; const nrf_pwm_values_individual_t *p_individual; } nrf_pwm_values_t;
typedef struct { nrf_pwm_values_t values; uint16_t length; uint32_t repeats; uint32_t end_delay; } nrf_pwm_sequence_t;
typedef enum { NRFX_PWM_EVENT_FINISHED, NRFX_PWM_EVENT_END_SEQ0, NRFX_PWM_EVENT_END_SEQ1, NRFX_PWM_EVENT_STOPPED } nrfx_pwm_event_type_t;
typedef void (*nrfx_pwm_event_handler_t)(nrfx_pwm_event_type_t e, void *ctx);
#define NRFX_PWM_FLAG_STOP 0x01u
int nrfx_pwm_init(nrfx_pwm_t *p, nrfx_pwm_config_t const *c, nrfx_pwm_event_handler_t h, void *ctx);
uint32_t nrfx_pwm_simple_playback(nrfx_pwm_t *p, nrf_pwm_sequence_t const *s, uint16_t n, uint32_t flags);
void nrfx_pwm_irq_handler(nrfx_pwm_t *p);
/* nrfx: timer */
typedef struct { void *p_reg; uint8_t instance_id; uint8_t cc_channel_count; } nrfx_timer_t;
#define NRFX_TIMER_INSTANCE(addr) { (void *)(uintptr_t)(addr), 0, 6 }
typedef enum { NRF_TIMER_BIT_WIDTH_32 = 3 } nrf_timer_bit_width_t;
typedef enum { NRF_TIMER_CC_CHANNEL0 } nrf_timer_cc_channel_t;
typedef struct { uint32_t frequency; int mode; nrf_timer_bit_width_t bit_width; uint8_t interrupt_priority; void *p_context; } nrfx_timer_config_t;
#define NRFX_TIMER_DEFAULT_CONFIG(f) { .frequency = (f) }
typedef void (*nrfx_timer_event_handler_t)(int ev, void *ctx);
int nrfx_timer_init(nrfx_timer_t *t, nrfx_timer_config_t const *c, nrfx_timer_event_handler_t h);
void nrfx_timer_enable(nrfx_timer_t *t);
uint32_t nrfx_timer_capture(nrfx_timer_t *t, nrf_timer_cc_channel_t ch);
uint32_t nrfx_timer_capture_get(nrfx_timer_t *t, nrf_timer_cc_channel_t ch);
uint32_t nrfx_timer_capture_task_address_get(nrfx_timer_t *t, uint32_t ch);
/* nrfx: gpiote */
typedef struct { void *p_reg; } nrfx_gpiote_t;
extern nrfx_gpiote_t zs_gpiote;
#define GPIOTE_NRFX_INST_BY_NODE(n) zs_gpiote
typedef uint32_t nrfx_gpiote_pin_t;
typedef enum { NRFX_GPIOTE_TRIGGER_NONE, NRFX_GPIOTE_TRIGGER_LOTOHI, NRFX_GPIOTE_TRIGGER_HITOLO } nrfx_gpiote_trigger_t;
typedef void (*nrfx_gpiote_interrupt_handler_t)(nrfx_gpiote_pin_t pin, nrfx_gpiote_trigger_t t, void *ctx);
typedef struct { nrfx_gpiote_trigger_t trigger; uint8_t const *p_in_channel; } nrfx_gpiote_trigger_config_t;
typedef struct { nrfx_gpiote_interrupt_handler_t handler; void *p_context; } nrfx_gpiote_handler_config_t;
typedef struct { nrf_gpio_pin_pull_t const *p_pull_config; nrfx_gpiote_trigger_config_t const *p_trigger_config; nrfx_gpiote_handler_config_t const *p_handler_config; } nrfx_gpiote_input_pin_config_t;
int nrfx_gpiote_channel_alloc(nrfx_gpiote_t *g, uint8_t *ch);
int nrfx_gpiote_input_configure(nrfx_gpiote_t *g, nrfx_gpiote_pin_t pin, nrfx_gpiote_input_pin_config_t const *c);
void nrfx_gpiote_trigger_enable(nrfx_gpiote_t const *g, nrfx_gpiote_pin_t pin, bool int_enable);
uint32_t nrfx_gpiote_in_event_address_get(nrfx_gpiote_t const *g, nrfx_gpiote_pin_t pin);
/* nrfx: gppi */
typedef uint32_t nrfx_gppi_handle_t;
int nrfx_gppi_conn_alloc(uint32_t eep, uint32_t tep, nrfx_gppi_handle_t *h);
void nrfx_gppi_conn_enable(nrfx_gppi_handle_t h);
#endif
#ifndef ZSTUB3_H
#define ZSTUB3_H
int gpio_pin_toggle_dt(const struct gpio_dt_spec *s);
int settings_delete(const char *name);
int bt_addr_le_cmp(const bt_addr_le_t *a, const bt_addr_le_t *b);
void bt_addr_le_copy(bt_addr_le_t *d, const bt_addr_le_t *s);
int bt_le_adv_stop(void);
#define BT_HCI_ERR_AUTH_FAIL 0x05
#endif
#ifndef ZSTUB4_H
#define ZSTUB4_H
struct shell { int x; };
void shell_print(const struct shell *s, const char *f, ...) __attribute__((format(printf, 2, 3)));
#define shell_error shell_print
#define shell_warn shell_print
typedef int (*shell_cmd_handler)(const struct shell *sh, size_t argc, char **argv);
struct shell_static_entry { const char *syntax; const void *sub; const char *help; shell_cmd_handler h; int m, o; };
#define SHELL_CMD_ARG(s, sub, help, h, m, o) { #s, sub, help, h, m, o }
#define SHELL_SUBCMD_SET_END { 0 }
#define SHELL_STATIC_SUBCMD_SET_CREATE(n, ...) static const struct shell_static_entry n[] = { __VA_ARGS__ }
#define SHELL_CMD_REGISTER(n, sub, help, h) static const void *n##_reg = sub
int32_t k_usleep(int32_t us);
#ifndef MAX
#define MAX(a,b) ((a)>(b)?(a):(b))
#endif
#endif
