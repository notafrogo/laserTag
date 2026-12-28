#ifndef ZSTUB_H
#define ZSTUB_H
/* Stand-in declarations for syntax/type checking only. Not real Zephyr: a
 * passing check means the code is consistent with these, not that it builds
 * with the SDK. Used by tests/compile/check.sh. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#define ARG_UNUSED(x) (void)(x)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_ASSERT(c, ...) _Static_assert(c, "" __VA_ARGS__)
#define BIT(n) (1UL << (n))
#define CONFIG_BT_CTLR_ADV_DATA_LEN_MAX 191
typedef struct { int64_t t; } k_timeout_t;
#define K_MSEC(x) ((k_timeout_t){ (x) })
#define K_SECONDS(x) ((k_timeout_t){ (x) * 1000 })
#define K_NO_WAIT ((k_timeout_t){ 0 })
#define K_FOREVER ((k_timeout_t){ -1 })
struct k_work { int x; };
struct k_work_delayable { struct k_work work; };
struct k_work_q { int x; };
struct k_timer { int x; };
struct k_mutex { int x; };
#define K_MUTEX_DEFINE(n) struct k_mutex n
#define K_THREAD_STACK_DEFINE(n, sz) char n[sz]
#define K_THREAD_STACK_SIZEOF(n) sizeof(n)
typedef void (*k_work_handler_t)(struct k_work *work);
void k_work_init(struct k_work *w, k_work_handler_t h);
void k_work_init_delayable(struct k_work_delayable *w, k_work_handler_t h);
int k_work_submit(struct k_work *w);
int k_work_submit_to_queue(struct k_work_q *q, struct k_work *w);
int k_work_reschedule(struct k_work_delayable *w, k_timeout_t d);
int k_work_reschedule_for_queue(struct k_work_q *q, struct k_work_delayable *w, k_timeout_t d);
int k_work_cancel_delayable(struct k_work_delayable *w);
void k_work_queue_init(struct k_work_q *q);
void k_work_queue_start(struct k_work_q *q, char *stack, size_t sz, int prio, const void *cfg);
void k_timer_init(struct k_timer *t, void (*exp)(struct k_timer *), void (*stop)(struct k_timer *));
void k_timer_start(struct k_timer *t, k_timeout_t d, k_timeout_t p);
int k_mutex_lock(struct k_mutex *m, k_timeout_t t);
int k_mutex_unlock(struct k_mutex *m);
int64_t k_uptime_get(void);
uint32_t k_uptime_get_32(void);
int32_t k_msleep(int32_t ms);
typedef long atomic_t;
#define ATOMIC_INIT(v) (v)
long atomic_get(const atomic_t *a);
long atomic_set(atomic_t *a, long v);
uint32_t sys_rand32_get(void);
static inline uint16_t sys_get_le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t sys_get_le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline void sys_put_le16(uint16_t v, uint8_t *p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void sys_put_le32(uint32_t v, uint8_t *p) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
void zlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG_MODULE_REGISTER(...) _Static_assert(1, "")
#define LOG_LEVEL_INF 3
#define LOG_INF(...) zlog(__VA_ARGS__)
#define LOG_WRN(...) zlog(__VA_ARGS__)
#define LOG_ERR(...) zlog(__VA_ARGS__)
#define LOG_DBG(...) zlog(__VA_ARGS__)
/* device / gpio / pwm */
struct device { int x; };
#define DT_ALIAS(a) ZS_ALIAS
#define DEVICE_DT_GET(n) (&zstub_dev)
extern const struct device zstub_dev;
struct gpio_dt_spec { const struct device *port; uint8_t pin; };
#define GPIO_DT_SPEC_GET(n, p) { &zstub_dev, 0 }
struct gpio_callback { int x; };
#define GPIO_INPUT 1
#define GPIO_OUTPUT_INACTIVE 2
#define GPIO_INT_EDGE_BOTH 3
int gpio_pin_get_dt(const struct gpio_dt_spec *s);
int gpio_pin_set_dt(const struct gpio_dt_spec *s, int v);
int gpio_pin_configure_dt(const struct gpio_dt_spec *s, int f);
int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *s, int f);
void gpio_init_callback(struct gpio_callback *cb, void (*h)(const struct device *, struct gpio_callback *, uint32_t), uint32_t pins);
int gpio_add_callback(const struct device *d, struct gpio_callback *cb);
/* settings */
typedef ssize_t (*settings_read_cb)(void *cb_arg, void *data, size_t len);
struct settings_handler { const char *name; int (*h_set)(const char *, size_t, settings_read_cb, void *); };
int settings_save_one(const char *name, const void *v, size_t len);
int settings_subsys_init(void);
int settings_register(struct settings_handler *h);
int settings_load(void);
/* bluetooth */
typedef struct { uint8_t val[6]; } bt_addr_t;
typedef struct { uint8_t type; bt_addr_t a; } bt_addr_le_t;
#define BT_ADDR_LE_STR_LEN 30
int bt_addr_le_to_str(const bt_addr_le_t *a, char *s, size_t n);
struct net_buf_simple { uint8_t *data; uint16_t len; };
struct bt_data { uint8_t type; uint8_t data_len; const uint8_t *data; };
#define BT_DATA(_t, _d, _l) { .type = (_t), .data_len = (_l), .data = (const uint8_t *)(_d) }
#define BT_DATA_BYTES(_t, ...) BT_DATA(_t, ((uint8_t[]){ __VA_ARGS__ }), sizeof((uint8_t[]){ __VA_ARGS__ }))
#define BT_DATA_FLAGS 1
#define BT_DATA_NAME_COMPLETE 9
#define BT_DATA_MANUFACTURER_DATA 0xff
#define BT_LE_AD_GENERAL 2
#define BT_LE_AD_NO_BREDR 4
#define BT_GAP_LE_PHY_CODED 4
#define BT_GAP_ADV_FAST_INT_MIN_2 0xa0
#define BT_GAP_ADV_FAST_INT_MAX_2 0xf0
#define BT_ID_DEFAULT 0
#define BT_LE_ADV_OPT_CONN BIT(0)
#define BT_LE_ADV_OPT_SCANNABLE BIT(1)
#define BT_LE_ADV_OPT_EXT_ADV BIT(2)
#define BT_LE_ADV_OPT_CODED BIT(3)
#define BT_LE_ADV_OPT_USE_IDENTITY BIT(4)
#define BT_LE_SCAN_TYPE_PASSIVE 0
#define BT_LE_SCAN_OPT_CODED BIT(0)
struct bt_le_adv_param { uint8_t id; uint8_t sid; uint8_t secondary_max_skip; uint32_t options; uint32_t interval_min; uint32_t interval_max; const bt_addr_le_t *peer; };
#define BT_LE_ADV_PARAM_INIT(_o, _min, _max, _peer) { .options = (_o), .interval_min = (_min), .interval_max = (_max), .peer = (_peer) }
struct bt_le_scan_param { uint8_t type; uint32_t options; uint16_t interval; uint16_t window; uint16_t timeout; uint16_t interval_coded; uint16_t window_coded; };
#define BT_LE_SCAN_OPT_NO_1M BIT(3)

struct bt_le_scan_recv_info { const bt_addr_le_t *addr; int8_t rssi; uint8_t primary_phy; };
struct bt_le_scan_cb { void (*recv)(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf); };
struct bt_le_ext_adv;
struct bt_le_ext_adv_sent_info { uint8_t num_sent; };
struct bt_le_ext_adv_cb { void (*sent)(struct bt_le_ext_adv *adv, struct bt_le_ext_adv_sent_info *info); };
struct bt_le_ext_adv_start_param { uint16_t timeout; uint8_t num_events; };
int bt_le_ext_adv_create(const struct bt_le_adv_param *p, const struct bt_le_ext_adv_cb *cb, struct bt_le_ext_adv **adv);
int bt_le_ext_adv_set_data(struct bt_le_ext_adv *adv, const struct bt_data *ad, size_t ad_len, const struct bt_data *sd, size_t sd_len);
int bt_le_ext_adv_start(struct bt_le_ext_adv *adv, const struct bt_le_ext_adv_start_param *p);
int bt_le_ext_adv_stop(struct bt_le_ext_adv *adv);
int bt_le_adv_start(const struct bt_le_adv_param *p, const struct bt_data *ad, size_t ad_len, const struct bt_data *sd, size_t sd_len);
int bt_le_scan_start(const struct bt_le_scan_param *p, void *cb);
int bt_le_scan_stop(void);
void bt_le_scan_cb_register(struct bt_le_scan_cb *cb);
int bt_enable(void (*cb)(int err));
void bt_id_get(bt_addr_le_t *addrs, size_t *count);
int bt_set_name(const char *name);
struct bt_conn;
struct bt_conn_info { uint8_t role; };
#define BT_CONN_ROLE_PERIPHERAL 1
int bt_conn_get_info(const struct bt_conn *c, struct bt_conn_info *i);
const bt_addr_le_t *bt_conn_get_dst(const struct bt_conn *c);
struct bt_conn *bt_conn_ref(struct bt_conn *c);
void bt_conn_unref(struct bt_conn *c);
struct bt_conn_cb { void (*connected)(struct bt_conn *c, uint8_t err); void (*disconnected)(struct bt_conn *c, uint8_t reason); };
#define BT_CONN_CB_DEFINE(n) static const struct bt_conn_cb n

#define ROUND_UP(x,a) ((((x)+(a)-1)/(a))*(a))
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
int k_work_schedule(struct k_work_delayable *w, k_timeout_t d);
struct k_spinlock { int x; }; typedef struct { int k; } k_spinlock_key_t;
k_spinlock_key_t k_spin_lock(struct k_spinlock *l); void k_spin_unlock(struct k_spinlock *l, k_spinlock_key_t k);
struct k_fifo { void *head, *tail; };
#define K_FIFO_DEFINE(n) struct k_fifo n
void k_fifo_put(struct k_fifo *f, void *d); void *k_fifo_get(struct k_fifo *f, k_timeout_t t);
struct k_mem_slab { char *buf; size_t sz; uint32_t n; uint32_t used; void *freel; uint32_t init; };
#define K_MEM_SLAB_DEFINE_STATIC(name, bs, nb, al) static char name##_b[(bs)*(nb)] __attribute__((aligned(8))); static struct k_mem_slab name = { name##_b, bs, nb, 0, 0, 0 }
int k_mem_slab_alloc(struct k_mem_slab *s, void **m, k_timeout_t t); void k_mem_slab_free(struct k_mem_slab *s, void *m); uint32_t k_mem_slab_num_free_get(struct k_mem_slab *s);
struct k_msgq { size_t sz; uint32_t max; uint32_t r, n; char *buf; };
#define K_MSGQ_DEFINE(name, s, m, al) static char name##_b[(s)*(m)]; struct k_msgq name = { s, m, 0, 0, name##_b }
int k_msgq_put(struct k_msgq *q, const void *d, k_timeout_t t); int k_msgq_get(struct k_msgq *q, void *d, k_timeout_t t);
#include "gatt.h"
#include "zstub2.h"
#endif
