#include "ble_phone.h"
#include "protocol.h"
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(ble_phone, LOG_LEVEL_INF);

/* Emitter Service: e4b50001-c812-4d2b-b6d0-456789abcdef */
#define BT_UUID_EMITTER_SVC_VAL BT_UUID_128_ENCODE(0xe4b50001, 0xc812, 0x4d2b, 0xb6d0, 0x456789abcdef)
#define BT_UUID_EMITTER_RX_VAL  BT_UUID_128_ENCODE(0xe4b50002, 0xc812, 0x4d2b, 0xb6d0, 0x456789abcdef)
#define BT_UUID_EMITTER_TX_VAL  BT_UUID_128_ENCODE(0xe4b50003, 0xc812, 0x4d2b, 0xb6d0, 0x456789abcdef)

#define BT_UUID_EMITTER_SVC BT_UUID_DECLARE_128(BT_UUID_EMITTER_SVC_VAL)
#define BT_UUID_EMITTER_RX  BT_UUID_DECLARE_128(BT_UUID_EMITTER_RX_VAL)
#define BT_UUID_EMITTER_TX  BT_UUID_DECLARE_128(BT_UUID_EMITTER_TX_VAL)

static ble_phone_rx_cb_t app_rx_cb;
static ble_phone_subscribed_cb_t app_subscribed_cb;

static struct bt_conn *phone_conn;
static struct k_spinlock conn_lock;

static ssize_t on_rx_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                           const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
    if (len > 0 && app_rx_cb) {
        app_rx_cb((const uint8_t *)buf, len);
    }
    return len;
}

static void on_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
    if (value == BT_GATT_CCC_NOTIFY && app_subscribed_cb) {
        app_subscribed_cb();
    }
}

BT_GATT_SERVICE_DEFINE(emitter_phone_svc,
    BT_GATT_PRIMARY_SERVICE(BT_UUID_EMITTER_SVC),
    BT_GATT_CHARACTERISTIC(BT_UUID_EMITTER_TX,
                           BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_NONE,
                           NULL, NULL, NULL),
    BT_GATT_CCC(on_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
    BT_GATT_CHARACTERISTIC(BT_UUID_EMITTER_RX,
                           BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_WRITE,
                           NULL, on_rx_write, NULL),
);

/* ===== Sending =====
 *
 * Every message to the phone goes through one queue, and only the system
 * workqueue sends from it. bt_gatt_notify() waits for a free Bluetooth buffer
 * when called from most threads. Doing that on the Bluetooth receive thread
 * while holding the mesh lock could freeze the gun: the system workqueue frees
 * those buffers, and it may be waiting for the same lock. On the system
 * workqueue bt_gatt_notify() returns -ENOMEM instead of waiting, and the
 * message is tried again a little later.
 */

/* Largest notification at ATT MTU 247. */
#define PHONE_MSG_MAX       244
#define PHONE_QUEUE_LEN     24
/* Log lines may not use the last few places, so they can't push out game news. */
#define PHONE_LOG_RESERVE   8
#define PHONE_RETRY_MS      10
#define PHONE_RETRY_MAX     200     /* 2 s, then the message is dropped */

struct phone_msg {
    void    *fifo_reserved;         /* used by k_fifo */
    uint16_t len;
    uint8_t  data[PHONE_MSG_MAX];
};

K_MEM_SLAB_DEFINE_STATIC(msg_slab, ROUND_UP(sizeof(struct phone_msg), 4),
                         PHONE_QUEUE_LEN, 4);
K_FIFO_DEFINE(msg_fifo);
static struct k_work_delayable send_work;

static void enqueue(struct phone_msg *msg)
{
    k_fifo_put(&msg_fifo, msg);
    /* Leaves a pending retry alone, so a full radio queue isn't hammered. */
    k_work_schedule(&send_work, K_NO_WAIT);
}

/* The connection can go away at any time on another thread: hold a reference
 * while using it. */
static struct bt_conn *conn_get(void)
{
    k_spinlock_key_t key = k_spin_lock(&conn_lock);
    struct bt_conn *conn = phone_conn ? bt_conn_ref(phone_conn) : NULL;

    k_spin_unlock(&conn_lock, key);
    return conn;
}

static int send_one(struct bt_conn *conn, struct phone_msg *msg)
{
    /* The phone and the gun agree on a maximum size (MTU) shortly after
     * connecting. 3 bytes of it are the notification's own header. */
    uint16_t mtu = bt_gatt_get_mtu(conn);
    uint16_t max = mtu > 3 ? mtu - 3 : 0;

    if (msg->len > max) {
        if (msg->data[0] != RSP_LOG || max < 3) {
            LOG_ERR("Message 0x%02x too long for the phone: %u bytes, max %u",
                    msg->data[0], msg->len, max);
            return 0;   /* it will never fit */
        }
        msg->len = max;
    }
    return bt_gatt_notify(conn, &emitter_phone_svc.attrs[2], msg->data, msg->len);
}

static void send_handler(struct k_work *work)
{
    static struct phone_msg *head;      /* taken from the queue, not sent yet */
    static uint16_t tries;
    struct bt_conn *conn = conn_get();

    ARG_UNUSED(work);
    while (head || (head = k_fifo_get(&msg_fifo, K_NO_WAIT)) != NULL) {
        /* No phone: throw the queue away, so a phone that connects later
         * doesn't get old news. It asks for the current state itself. */
        int err = conn ? send_one(conn, head) : 0;

        if (err == -ENOMEM && ++tries < PHONE_RETRY_MAX) {
            k_work_reschedule(&send_work, K_MSEC(PHONE_RETRY_MS));
            break;
        }
        if (err) {
            LOG_WRN("Phone notify 0x%02x failed (err %d)", head->data[0], err);
        }
        tries = 0;
        k_mem_slab_free(&msg_slab, head);
        head = NULL;
    }
    if (conn) {
        bt_conn_unref(conn);
    }
}

void ble_phone_init(ble_phone_rx_cb_t rx_cb, ble_phone_subscribed_cb_t subscribed_cb)
{
    app_rx_cb = rx_cb;
    app_subscribed_cb = subscribed_cb;
    k_work_init_delayable(&send_work, send_handler);
}

void ble_phone_set_conn(struct bt_conn *conn)
{
    struct bt_conn *old;
    struct bt_conn *new_ref = conn ? bt_conn_ref(conn) : NULL;
    k_spinlock_key_t key = k_spin_lock(&conn_lock);

    old = phone_conn;
    phone_conn = new_ref;
    k_spin_unlock(&conn_lock, key);
    if (old) {
        bt_conn_unref(old);
    }
}

void ble_phone_notify(const uint8_t *data, uint16_t len)
{
    struct phone_msg *msg;

    if (!phone_conn || len == 0) {
        return;
    }
    if (len > PHONE_MSG_MAX) {
        LOG_ERR("Phone message 0x%02x too long (%u)", data[0], len);
        return;
    }
    if (k_mem_slab_alloc(&msg_slab, (void **)&msg, K_NO_WAIT)) {
        LOG_WRN("Phone queue full, dropped 0x%02x", data[0]);
        return;
    }
    msg->len = len;
    memcpy(msg->data, data, len);
    enqueue(msg);
}

void ble_phone_log(uint8_t severity, const char *fmt, ...)
{
    struct phone_msg *msg;

    if (!phone_conn || k_mem_slab_num_free_get(&msg_slab) <= PHONE_LOG_RESERVE ||
        k_mem_slab_alloc(&msg_slab, (void **)&msg, K_NO_WAIT)) {
        return;
    }

    /* [opcode][severity][text...]. The text is NOT NUL-terminated; the phone
     * goes by the notification's length. Cut to fit the MTU when sent. */
    const size_t text_max = 150;
    va_list ap;

    msg->data[0] = RSP_LOG;
    msg->data[1] = severity;
    va_start(ap, fmt);
    int n = vsnprintf((char *)&msg->data[2], text_max, fmt, ap);
    va_end(ap);

    if (n < 0) {
        k_mem_slab_free(&msg_slab, msg);
        return;
    }
    /* vsnprintf returns the length it wanted, not what fitted. */
    msg->len = 2 + MIN((size_t)n, text_max - 1);
    enqueue(msg);
}
