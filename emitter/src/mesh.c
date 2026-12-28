/* Mesh v2 on the gun: radio, timers and locking. The protocol itself is in
 * common/src/mesh_core.c and is tested on a laptop (tests/mesh).
 *
 * The gun listens all the time. A frame goes out as one advertising event,
 * and the next one starts from the controller's `sent` callback, so there is
 * no fixed hold during which the gun is deaf. */

#include "mesh.h"
#include "ble_phone.h"
#include "ble_vest.h"
#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <string.h>

LOG_MODULE_REGISTER(mesh, LOG_LEVEL_INF);

/* Pause between two of our own frames, so we hear replies and relays. */
#define MESH_TX_GAP_MS      10
/* If the controller never reports a frame as sent, give up on it. */
#define MESH_TX_WATCHDOG_MS 150
/* Scanning and advertising at once is normal for both the Nordic and the
 * Zephyr controller. If a bench test shows frames not going out while the
 * scanner runs, set this to 1: the scanner then stops for each frame and
 * resumes from the `sent` callback. */
#define MESH_PAUSE_SCAN_FOR_TX 0

/* The frame must fit one advertising PDU: 2 bytes of AD header + the frame.
 * The controller's default limit is 31 bytes. */
#ifdef CONFIG_BT_CTLR_ADV_DATA_LEN_MAX
BUILD_ASSERT(MESH_FRAME_MAX + 2 <= CONFIG_BT_CTLR_ADV_DATA_LEN_MAX,
             "raise CONFIG_BT_CTLR_ADV_DATA_LEN_MAX");
#endif
#ifdef CONFIG_BT_CTLR_SCAN_DATA_LEN_MAX
BUILD_ASSERT(MESH_FRAME_MAX + 2 <= CONFIG_BT_CTLR_SCAN_DATA_LEN_MAX,
             "raise CONFIG_BT_CTLR_SCAN_DATA_LEN_MAX");
#endif

static struct mesh_core core;
static const struct mesh_app_callbacks *app;

/* Guards `core`. Zephyr mutexes can be taken again by their owner, so a
 * callback may call back into this file. Never wait for Bluetooth while
 * holding it: the thread that would end the wait may want this lock. */
K_MUTEX_DEFINE(core_lock);

static struct bt_le_ext_adv *adv_set;
static struct k_work_delayable pump_work;
static struct k_work_delayable tx_watchdog_work;

/* Received frames wait here for the system workqueue. The Bluetooth receive
 * thread has a small stack and must never wait, so it only copies them. */
struct rx_frame {
    uint8_t len;
    uint8_t data[MESH_FRAME_MAX];
};

#define MESH_RX_QUEUE_LEN 12
K_MSGQ_DEFINE(rx_queue, sizeof(struct rx_frame), MESH_RX_QUEUE_LEN, 1);
static struct k_work rx_work;
static atomic_t radio_busy = ATOMIC_INIT(0);
static atomic_t scan_wanted = ATOMIC_INIT(0);

/* One radio listens for both the mesh (Coded PHY) and a vest that wants to
 * connect (1M PHY). Units of 0.625 ms. With a vest linked, the mesh gets all of
 * the time. Without one, it gets 80 of every 100 ms: a vest adverts every
 * 100-150 ms, so 20 ms still finds it in about a second. Asking for the full
 * window on both would leave the split to the controller. */
#define SCAN_INTERVAL       160     /* 100 ms */
#define SCAN_WINDOW_VEST    32      /* 20 ms */

/* ===== Core callbacks ===== */

static uint32_t plat_rand(void *ctx)
{
    ARG_UNUSED(ctx);
    return sys_rand32_get();
}

static void plat_get_local_state(void *ctx, struct mesh_local_state *out)
{
    ARG_UNUSED(ctx);
    app->get_local_state(out);
}

static void plat_to_phone(void *ctx, const uint8_t *msg, uint16_t len)
{
    uint8_t buf[1 + MESH_PHONE_HDR_SIZE + MESH_PHONE_PAYLOAD_MAX];

    ARG_UNUSED(ctx);
    if (len == 0 || len > sizeof(buf) - 1) {
        return;
    }
    buf[0] = CMD_BROADCAST_CODED_PHY;   /* 0x05: mesh data for the phone */
    memcpy(&buf[1], msg, len);
    ble_phone_notify(buf, len + 1);
}

static void plat_player_assigned(void *ctx, uint8_t player_id, uint8_t team_id)
{
    ARG_UNUSED(ctx);
    app->player_assigned(player_id, team_id);
}

static void plat_game_start(void *ctx, const uint8_t *cfg, uint16_t len)
{
    ARG_UNUSED(ctx);
    app->game_start(cfg, len);
}

static void plat_game_end(void *ctx, uint8_t reason, uint8_t winning_team)
{
    ARG_UNUSED(ctx);
    app->game_end(reason, winning_team);
}

static void plat_kill_confirmed(void *ctx, uint8_t victim_id)
{
    ARG_UNUSED(ctx);
    app->kill_confirmed(victim_id);
}

static const struct mesh_platform platform = {
    .rand32 = plat_rand,
    .get_local_state = plat_get_local_state,
    .to_phone = plat_to_phone,
    .player_assigned = plat_player_assigned,
    .game_start = plat_game_start,
    .game_end = plat_game_end,
    .kill_confirmed = plat_kill_confirmed,
};

/* ===== Transmit ===== */

static void pump_now(void)
{
    k_work_reschedule(&pump_work, K_NO_WAIT);
}

static void tx_done(void)
{
    atomic_set(&radio_busy, 0);
    if (MESH_PAUSE_SCAN_FOR_TX && atomic_get(&scan_wanted)) {
        mesh_start_scanner();
    }
    k_work_reschedule(&pump_work, K_MSEC(MESH_TX_GAP_MS));
}

static void adv_sent(struct bt_le_ext_adv *adv, struct bt_le_ext_adv_sent_info *info)
{
    ARG_UNUSED(adv);
    ARG_UNUSED(info);
    k_work_cancel_delayable(&tx_watchdog_work);
    tx_done();
}

static const struct bt_le_ext_adv_cb adv_callbacks = {
    .sent = adv_sent,
};

static void tx_watchdog_handler(struct k_work *work)
{
    ARG_UNUSED(work);
    if (atomic_get(&radio_busy)) {
        LOG_WRN("Mesh frame never reported as sent; stopping it");
        bt_le_ext_adv_stop(adv_set);
        tx_done();
    }
}

static void pump_handler(struct k_work *work)
{
    uint8_t frame[MESH_FRAME_MAX];
    uint16_t len = 0;

    ARG_UNUSED(work);
    if (!adv_set || atomic_get(&radio_busy)) {
        return;     /* tx_done() runs the pump again */
    }

    uint32_t now = k_uptime_get_32();

    k_mutex_lock(&core_lock, K_FOREVER);
    bool have = mesh_core_poll(&core, now, frame, &len);
    uint32_t wait = mesh_core_next_wakeup(&core, now);
    k_mutex_unlock(&core_lock);

    if (!have) {
        if (wait != UINT32_MAX) {
            k_work_reschedule(&pump_work, K_MSEC(wait));
        }
        return;
    }

    struct bt_data ad[] = {
        BT_DATA(BT_DATA_MANUFACTURER_DATA, frame, len),
    };
    struct bt_le_ext_adv_start_param start = {
        .timeout = 0,
        .num_events = 1,
    };

    if (MESH_PAUSE_SCAN_FOR_TX) {
        bt_le_scan_stop();
    }
    /* Set before starting: `sent` can fire before bt_le_ext_adv_start returns. */
    atomic_set(&radio_busy, 1);

    int err = bt_le_ext_adv_set_data(adv_set, ad, ARRAY_SIZE(ad), NULL, 0);

    if (!err) {
        err = bt_le_ext_adv_start(adv_set, &start);
    }
    if (err) {
        /* The frame is lost; the next periodic copy replaces it. */
        LOG_WRN("Mesh send failed (err %d)", err);
        tx_done();
        return;
    }
    k_work_reschedule(&tx_watchdog_work, K_MSEC(MESH_TX_WATCHDOG_MS));
}

/* ===== Receive ===== */

static void rx_handler(struct k_work *work)
{
    struct rx_frame f;

    ARG_UNUSED(work);
    while (k_msgq_get(&rx_queue, &f, K_NO_WAIT) == 0) {
        k_mutex_lock(&core_lock, K_FOREVER);
        mesh_core_rx(&core, k_uptime_get_32(), f.data, f.len);
        k_mutex_unlock(&core_lock);
    }
    pump_now();     /* a frame may have queued a relay or a reply */
}

void mesh_on_scan(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
    /* Mesh frames go out on Coded PHY only. The 1M band is full of unrelated
     * adverts, so don't even parse those. */
    if (info->primary_phy != BT_GAP_LE_PHY_CODED) {
        return;
    }

    const uint8_t *d = buf->data;
    uint16_t pos = 0;

    while (pos + 1 < buf->len) {
        uint8_t ad_len = d[pos];

        if (ad_len == 0 || pos + 1 + ad_len > buf->len) {
            return;
        }
        if (d[pos + 1] == BT_DATA_MANUFACTURER_DATA) {
            struct rx_frame f;

            if (ad_len - 1 > MESH_FRAME_MAX) {
                return;     /* not one of ours */
            }
            f.len = ad_len - 1;
            memcpy(f.data, &d[pos + 2], f.len);
            if (k_msgq_put(&rx_queue, &f, K_NO_WAIT)) {
                LOG_WRN("Mesh receive queue full, frame dropped");
            }
            k_work_submit(&rx_work);
            return;
        }
        pos += ad_len + 1;
    }
}

void mesh_start_scanner(void)
{
    bool find_vest = !ble_vest_link_up();
    uint16_t mesh_window = find_vest ? SCAN_INTERVAL - SCAN_WINDOW_VEST : SCAN_INTERVAL;
    struct bt_le_scan_param param = {
        .type           = BT_LE_SCAN_TYPE_PASSIVE,
        .options        = BT_LE_SCAN_OPT_CODED |
                          (find_vest ? 0 : BT_LE_SCAN_OPT_NO_1M),
        .interval       = SCAN_INTERVAL,
        .window         = SCAN_WINDOW_VEST,
        .interval_coded = SCAN_INTERVAL,
        .window_coded   = mesh_window,
    };

    atomic_set(&scan_wanted, 1);

    /* A running scanner keeps its old settings, so stop it first. */
    bt_le_scan_stop();
    int err = bt_le_scan_start(&param, NULL);

    if (err && err != -EALREADY) {
        LOG_ERR("Coded PHY scanner start failed (err %d)", err);
    }
}

void mesh_stop_scanner(void)
{
    atomic_set(&scan_wanted, 0);
    bt_le_scan_stop();
}

/* ===== Setup ===== */

void mesh_init(const struct mesh_app_callbacks *callbacks)
{
    static const uint8_t no_addr[MESH_ADDR_LEN];

    app = callbacks;
    k_work_init_delayable(&pump_work, pump_handler);
    k_work_init_delayable(&tx_watchdog_work, tx_watchdog_handler);
    k_work_init(&rx_work, rx_handler);
    /* The real address and boot ID are set in mesh_radio_start. */
    mesh_core_init(&core, &platform, NULL, no_addr, 0);
}

int mesh_radio_start(void)
{
    bt_addr_le_t addrs[1];
    size_t count = 1;

    bt_id_get(addrs, &count);
    if (count == 0) {
        LOG_ERR("No Bluetooth address; mesh disabled");
        return -ENODEV;
    }

    k_mutex_lock(&core_lock, K_FOREVER);
    mesh_core_init(&core, &platform, NULL, addrs[0].a.val, (uint8_t)sys_rand32_get());
    k_mutex_unlock(&core_lock);

    struct bt_le_adv_param adv_param = {
        .id = BT_ID_DEFAULT,
        .sid = 1,
        .secondary_max_skip = 0,
        /* Use the identity address, so it matches `origin` in the frame. */
        .options = BT_LE_ADV_OPT_EXT_ADV | BT_LE_ADV_OPT_CODED |
                   BT_LE_ADV_OPT_USE_IDENTITY,
        .interval_min = BT_GAP_ADV_FAST_INT_MIN_2,
        .interval_max = BT_GAP_ADV_FAST_INT_MAX_2,
        .peer = NULL,
    };
    int err = bt_le_ext_adv_create(&adv_param, &adv_callbacks, &adv_set);

    if (err) {
        LOG_ERR("Coded PHY adv set create failed (err %d)", err);
        return err;
    }
    mesh_start_scanner();
    return 0;
}

/* ===== API: lock, call the core, run the pump ===== */

#define WITH_CORE(call) do { \
    k_mutex_lock(&core_lock, K_FOREVER); \
    call; \
    k_mutex_unlock(&core_lock); \
    pump_now(); \
} while (0)

void mesh_lobby_host(uint32_t lobby_code, uint8_t game_mode, uint8_t host_player_id,
                     const char *host_name)
{
    WITH_CORE(mesh_core_lobby_host(&core, k_uptime_get_32(), lobby_code, game_mode,
                                   host_player_id, host_name));
}

void mesh_lobby_set_roster(const uint8_t *roster, uint16_t len)
{
    WITH_CORE(mesh_core_lobby_roster(&core, k_uptime_get_32(), roster, len));
}

void mesh_lobby_scan(void)
{
    WITH_CORE(mesh_core_lobby_scan(&core));
}

void mesh_lobby_join(uint32_t lobby_code, const char *username)
{
    WITH_CORE(mesh_core_lobby_join(&core, k_uptime_get_32(), lobby_code, username));
}

void mesh_leave(void)
{
    WITH_CORE(mesh_core_leave(&core));
}

void mesh_match_start(const uint8_t *cfg, uint16_t len)
{
    WITH_CORE(mesh_core_match_start(&core, k_uptime_get_32(), cfg, len));
}

void mesh_match_end(uint8_t reason, uint8_t winning_team)
{
    WITH_CORE(mesh_core_match_end(&core, k_uptime_get_32(), reason, winning_team));
}

void mesh_set_limits(uint16_t time_limit_s, uint16_t score_limit)
{
    WITH_CORE(mesh_core_set_limits(&core, k_uptime_get_32(), time_limit_s, score_limit));
}

uint8_t mesh_peer_weapon(uint8_t player_id)
{
    k_mutex_lock(&core_lock, K_FOREVER);
    uint8_t w = mesh_core_peer_weapon(&core, player_id);
    k_mutex_unlock(&core_lock);
    return w;
}

uint32_t mesh_game_id(void)
{
    k_mutex_lock(&core_lock, K_FOREVER);
    uint32_t id = core.game_id;
    k_mutex_unlock(&core_lock);
    return id;
}

void mesh_resend_result(void)
{
    WITH_CORE(mesh_core_resend_result(&core));
}

void mesh_local_hit(uint8_t shooter_id, uint8_t damage)
{
    WITH_CORE(mesh_core_local_hit(&core, k_uptime_get_32(), shooter_id, damage));
}

void mesh_local_death(uint8_t killer_id)
{
    WITH_CORE(mesh_core_local_death(&core, k_uptime_get_32(), killer_id));
}

void mesh_state_changed(void)
{
    WITH_CORE(mesh_core_state_changed(&core, k_uptime_get_32()));
}

void mesh_broadcast_raw(const uint8_t *data, uint16_t len)
{
    WITH_CORE(mesh_core_send_raw(&core, k_uptime_get_32(), data, len));
}

void mesh_get_stats(struct mesh_stats *out)
{
    k_mutex_lock(&core_lock, K_FOREVER);
    *out = core.stats;
    k_mutex_unlock(&core_lock);
}
