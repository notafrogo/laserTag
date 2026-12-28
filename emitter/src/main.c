#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>

#include <string.h>
#include <stdio.h>

#include "protocol.h"
#include "gesture.h"
#include "ir_code.h"
#include "ir_hw.h"
#include "shot_judge.h"
#include "weapons.h"
#include "ble_phone.h"
#include "ble_vest.h"
#include "game_state.h"
#include "mesh.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* ===== Hardware ===== */
#define TRIGGER_NODE   DT_ALIAS(trigger_button)
#define STATUS_LED_NODE DT_ALIAS(led0)
#define ACCEL_NODE     DT_ALIAS(accel0)

static const struct gpio_dt_spec trigger = GPIO_DT_SPEC_GET(TRIGGER_NODE, gpios);
static const struct gpio_dt_spec status_led = GPIO_DT_SPEC_GET(STATUS_LED_NODE, gpios);
static struct gpio_callback trigger_cb_data;

/* ===== State ===== */
static enum emitter_state current_state = EMITTER_IDLE;
static bool pairing;            /* trigger sends pairing frames instead of shots */
static uint16_t respawn_time_s; /* 0 = no automatic respawn */
static bool id_from_host;       /* player ID came from a lobby host, not the phone */
static bool training;           /* started by CMD_START: the player shoots their own vest */
static uint8_t weapon_id = WEAPON_BASE; /* set by CMD_SET_WEAPON until shrouds are detected */
static uint8_t shot_no;         /* 3 bits on the wire; the target tells shots apart by it */
static uint16_t time_limit_s;   /* from the match config; the host's gun enforces them */
static uint16_t score_limit;
static bool outdoor;            /* match flag: every weapon one IR level up */
/* Bolt weapons (weapons.h): open after a shot until a twist closes it. Only
 * on guns whose accelerometer works, or they could never fire again. */
static bool bolt_open;
static bool have_gesture;
static struct shot_judge judge;
static struct bt_conn *phone_conn;
static struct player_identity local_player;
static char adv_name[11] = "LT-E-0000";

/* Location */
static int32_t  current_lat;
static int32_t  current_lon;
static uint16_t current_heading;

/* Game config storage */
static uint8_t  game_config_raw[256];
static uint16_t game_config_raw_len;

/* Friendly list */
static uint8_t friendly_ids[MAX_PLAYERS];
static uint8_t friendly_count;

/* Hit dedup ring buffer */
static struct hit_dedup_entry hit_dedup[HIT_DEDUP_SIZE];
static uint8_t hit_dedup_idx;

/* Trigger state */
static bool trigger_ready = true;

/* Pairing — the lowest 2 bytes of our own BLE address. Sent in every
 * IR pairing frame so the vest can match the connecting emitter's BLE
 * address against the IR-supplied value at connected() time. No BLE
 * round-trip / PAIR_CONFIRM write required.
 *
 * Cached once in bt_ready after bt_id_get.
 */
static uint16_t emitter_addr_lsbs;

/* ===== Timers / Work Items ===== */
static struct k_work_delayable pairing_tx_work;
static struct k_work_delayable judge_work;
static struct k_work ir_rx_work;
static struct k_work gesture_work;
static struct k_work_delayable trigger_work;
static struct k_work_delayable reload_work;
static struct k_work_delayable respawn_work;
static struct k_work_delayable vest_sync_work;
static struct k_work_delayable phone_sync_work;
static struct k_work_delayable adv_work;
static struct k_timer led_timer;
static int led_tick;

/* IR messages wait here for the system workqueue, which owns the game state:
 * from the vest (Bluetooth receive thread) and from the gun's own sensors
 * (interrupt). Sensor bits 0-3 are the gun's own, 4-7 the vest's. */
struct ir_rx_item {
    uint16_t word;
    uint8_t  sensors;
    bool     from_vest;
    uint16_t packet_id;
};
K_MSGQ_DEFINE(ir_rx_q, sizeof(struct ir_rx_item), 16, 2);

/* Tap and twist found by the accelerometer thread, for the system workqueue. */
static atomic_t gesture_pending;

/* Config persistence */
static struct emitter_config saved_config;
static atomic_t config_loaded = ATOMIC_INIT(0);

/* ===== Forward Declarations ===== */
static void send_state_update(void);
static void start_advertising(void);

/* ===== LED Timer ===== */
static void led_timer_handler(struct k_timer *timer_id)
{
    led_tick++;
    if (!phone_conn) {
        gpio_pin_set_dt(&status_led, (led_tick % 10 == 0) ? 1 : 0);
    }
}

/* ===== Notifications to Phone ===== */

static void phone_notify(const uint8_t *data, uint16_t len)
{
    ble_phone_notify(data, len);
}

static void phone_ack(uint8_t opcode)
{
    phone_notify(&opcode, 1);
}

static void send_state_update(void)
{
    uint8_t buf[6];
    buf[0] = RSP_STATE_UPDATE;
    buf[1] = game_state_get_health();
    sys_put_le16(game_state_get_mag_ammo(), &buf[2]);
    sys_put_le16(game_state_get_reserve_ammo(), &buf[4]);
    phone_notify(buf, 6);
}

static void send_death_notify(uint8_t killer_id)
{
    uint8_t buf[2] = { RSP_DEATH_NOTIFY, killer_id };
    phone_notify(buf, 2);
}

/* ===== Config Parsing ===== */

static void parse_emitter_config_from_bytes(const uint8_t *data, struct emitter_config *cfg)
{
    cfg->user_id           = data[0];
    cfg->damage            = data[1];
    cfg->mag_size          = sys_get_le16(&data[2]);
    cfg->fire_rate_ms      = sys_get_le16(&data[4]);
    cfg->reload_speed_ms   = sys_get_le16(&data[6]);
    cfg->full_auto         = data[8];
    cfg->ammo_type         = data[9];
    cfg->initial_total_ammo = sys_get_le16(&data[10]);
    cfg->max_health        = data[12];
    cfg->friendly_fire     = data[13];
}

static void apply_game_config(const uint8_t *data, uint16_t len)
{
    if (len < 11) {
        return;
    }

    uint16_t pos = 0;
    /* uint8_t game_mode = data[pos]; */ pos += 1;
    time_limit_s = sys_get_le16(&data[pos]); pos += 2;
    score_limit = sys_get_le16(&data[pos]); pos += 2;
    /* uint16_t loc_interval = sys_get_le16(&data[pos]); */ pos += 2;
    respawn_time_s = sys_get_le16(&data[pos]); pos += 2;
    uint8_t n_teams   = data[pos++];
    uint8_t n_players = data[pos++];

    for (int i = 0; i < n_teams; i++) {
        if (pos + 2 > len) {
            return;
        }
        pos++;      /* team ID */
        uint8_t name_len = data[pos++];
        if (pos + name_len > len) {
            return;
        }
        pos += name_len;
    }

    /* Pass 1: adopt our team from the roster. The lobby can change teams up
     * to the last moment, so the config is the final word. Do this before
     * building the friendly list so the comparison below uses the right team. */
    uint16_t scan = pos;
    for (int i = 0; i < n_players; i++) {
        if (scan + 3 > len) {
            return;
        }
        uint8_t pid = data[scan++];
        uint8_t tid = data[scan++];
        uint8_t ulen = data[scan++];
        if (scan + ulen > len) {
            return;
        }
        scan += ulen;
        if (pid == local_player.player_id) {
            local_player.team_id = tid;
        }
    }

    /* Pass 2: build friendly list (players on our team). */
    friendly_count = 0;
    uint16_t player_section = pos;
    for (int i = 0; i < n_players; i++) {
        if (player_section + 3 > len) {
            return;
        }
        uint8_t pid = data[player_section++];
        uint8_t tid = data[player_section++];
        uint8_t ulen = data[player_section++];
        if (player_section + ulen > len) {
            return;
        }
        player_section += ulen;

        if (tid == local_player.team_id && pid != local_player.player_id) {
            if (friendly_count < MAX_PLAYERS) {
                friendly_ids[friendly_count++] = pid;
            }
        }
    }
    pos = player_section;

    /* Emitter config (14 bytes) */
    outdoor = false;
    if (pos + EMITTER_CONFIG_SIZE > len) {
        return;
    }
    struct emitter_config cfg;
    parse_emitter_config_from_bytes(&data[pos], &cfg);
    cfg.user_id = local_player.player_id;
    game_state_set_config(&cfg);
    pos += EMITTER_CONFIG_SIZE;

    /* Boundary: count[1] + count x 8 bytes. The gun doesn't use it. Then
     * flags[1], bit 0 = outdoor; an older app leaves it out. */
    if (pos < len) {
        pos += 1 + data[pos] * 8;
    }
    if (pos < len) {
        outdoor = (data[pos] & BIT(0)) != 0;
    }
}

/* Shared game-start path: apply a raw game-config blob, start the local game
 * state and push friendly-list/fire to the vest. Used by both the host's
 * CMD_BROADCAST_GAME_CFG handler and the joiner's mesh-driven start. The mesh
 * reports this gun's state by itself once the match is on. */
static void start_game_local(const uint8_t *cfg, uint16_t len)
{
    if (len > sizeof(game_config_raw)) {
        len = sizeof(game_config_raw);
    }
    game_config_raw_len = len;
    memcpy(game_config_raw, cfg, len);

    apply_game_config(game_config_raw, game_config_raw_len);
    game_state_start_game();
    current_state = EMITTER_GAME_ACTIVE;
    training = false;
    bolt_open = false;
    judge_reset(&judge, local_player.player_id, false,
                game_state_get_config()->friendly_fire != 0);

    pairing = false;
    k_work_cancel_delayable(&reload_work);
    k_work_cancel_delayable(&respawn_work);
    k_work_reschedule(&vest_sync_work, K_NO_WAIT);

    send_state_update();
}

static void stop_game_local(void)
{
    k_work_cancel_delayable(&reload_work);
    k_work_cancel_delayable(&respawn_work);
    k_work_cancel_delayable(&trigger_work);
    current_state = EMITTER_IDLE;
}

/* ===== Mesh callbacks =====
 * These run on the system workqueue with the mesh lock held, so they must not
 * wait for anything. Messages to the phone only go into a queue. */

static void mesh_get_local_state(struct mesh_local_state *out)
{
    const struct emitter_config *cfg = game_state_get_config();
    uint32_t ammo = (uint32_t)game_state_get_mag_ammo() + game_state_get_reserve_ammo();
    uint16_t ammo_max = cfg->initial_total_ammo;
    uint32_t pct = ammo_max > 0 ? (ammo * 100) / ammo_max : 0;

    out->player_id = local_player.player_id;
    out->team_id = local_player.team_id;
    out->alive = (current_state == EMITTER_GAME_ACTIVE && game_state_is_alive()) ? 1 : 0;
    out->health = game_state_get_health();
    out->ammo_pct = pct > 100 ? 100 : (uint8_t)pct;
    out->weapon = weapon_id;
    out->lat = current_lat;
    out->lon = current_lon;
}

/* Joiner: the lobby host put this gun in its roster. Every gun used to call
 * itself player 1; the host now hands out the IDs. */
static void on_mesh_player_assigned(uint8_t player_id, uint8_t team_id)
{
    uint8_t buf[3] = { RSP_PLAYER_ID, player_id, team_id };

    local_player.player_id = player_id;
    local_player.team_id = team_id;
    id_from_host = true;
    PLOG_INF("Host assigned player %u, team %u", player_id, team_id);
    phone_notify(buf, sizeof(buf));
}

/* Joiner: the host's match config arrived. The mesh only passes on a config
 * for the lobby this gun joined. The phone learns of the start from the 0x05
 * frame the mesh forwards right after this. */
static void on_mesh_game_start(const uint8_t *cfg, uint16_t len)
{
    if (current_state == EMITTER_GAME_ACTIVE || current_state == EMITTER_DEAD) {
        return;
    }
    PLOG_INF("Mesh game start: joining game");
    start_game_local(cfg, len);
    phone_ack(RSP_START_ACK);
}

/* The host ended the match. The phone hears it from the forwarded 0x05 frame. */
static void on_mesh_game_end(uint8_t reason, uint8_t winning_team)
{
    if (current_state != EMITTER_GAME_ACTIVE && current_state != EMITTER_DEAD) {
        return;
    }
    PLOG_INF("Host ended the match (reason %u, team %u)", reason, winning_team);
    stop_game_local();
}

static void on_mesh_kill_confirmed(uint8_t victim_id)
{
    ARG_UNUSED(victim_id);
    game_state_add_kill();
}

static const struct mesh_app_callbacks mesh_callbacks = {
    .get_local_state = mesh_get_local_state,
    .player_assigned = on_mesh_player_assigned,
    .game_start = on_mesh_game_start,
    .game_end = on_mesh_game_end,
    .kill_confirmed = on_mesh_kill_confirmed,
};

/* ===== Vest Sync =====
 * Repeats the full game state to the vest once a second, so one that dropped
 * out and reconnected goes back to reporting hits. */
static void vest_sync_handler(struct k_work *work)
{
    if (current_state != EMITTER_GAME_ACTIVE && current_state != EMITTER_DEAD) {
        return;
    }
    if (ble_vest_is_connected()) {
        ble_vest_send_friendly_fire(game_state_get_config()->friendly_fire);
        ble_vest_send_friendly_list(friendly_ids, friendly_count);
        if (current_state == EMITTER_DEAD) {
            ble_vest_send_death();
        } else {
            ble_vest_send_respawn();
        }
    }
    k_work_reschedule(&vest_sync_work, K_SECONDS(1));
}

/* ===== Respawn ===== */

static void respawn(void)
{
    bolt_open = false;
    k_work_cancel_delayable(&reload_work);
    game_state_respawn();
    current_state = EMITTER_GAME_ACTIVE;
    k_work_reschedule(&vest_sync_work, K_NO_WAIT);

    mesh_state_changed();
    phone_ack(RSP_RESPAWN_ACK);
    send_state_update();
}

/* Runs on the gun, so it still happens with the phone locked or gone. */
static void respawn_work_handler(struct k_work *work)
{
    if (current_state == EMITTER_DEAD) {
        respawn();
    }
}

/* ===== Phone Sync ===== */

static bool send_vest_paired(void)
{
    uint8_t buf[7] = { RSP_VEST_PAIRED };
    if (!ble_vest_is_connected() || !ble_vest_get_active_mac(&buf[1])) {
        return false;
    }
    phone_notify(buf, sizeof(buf));
    return true;
}

/* A phone that just connected (or came back) learns the current state here.
 * Sent once it has subscribed; anything earlier is silently lost. */
static void phone_sync_handler(struct k_work *work)
{
    if (!send_vest_paired()) {
        uint8_t buf[2] = { RSP_VEST_DISCONNECTED, 0 };
        phone_notify(buf, sizeof(buf));
    }
    if (current_state == EMITTER_GAME_ACTIVE || current_state == EMITTER_DEAD) {
        phone_ack(RSP_START_ACK);
        send_state_update();
    } else {
        /* A phone that was locked or away when the match ended. */
        mesh_resend_result();
    }
}

static void on_phone_subscribed(void)
{
    k_work_reschedule(&phone_sync_work, K_MSEC(50));
}

/* ===== Hits =====
 * IR messages from the vest and the gun's own sensors go through the judge
 * (shot_judge.h), which decides hit or near miss. Damage depends on the
 * shooter's weapon, which their gun reports over the mesh. */

static bool hit_dedup_check(uint16_t packet_id)
{
    for (int i = 0; i < HIT_DEDUP_SIZE; i++) {
        if (hit_dedup[i].used && hit_dedup[i].packet_id == packet_id) {
            return true;
        }
    }
    hit_dedup[hit_dedup_idx].packet_id = packet_id;
    hit_dedup[hit_dedup_idx].used = true;
    hit_dedup_idx = (hit_dedup_idx + 1) % HIT_DEDUP_SIZE;
    return false;
}

static bool judge_is_teammate(void *ctx, uint8_t pid)
{
    ARG_UNUSED(ctx);
    for (int i = 0; i < friendly_count; i++) {
        if (friendly_ids[i] == pid) {
            return true;
        }
    }
    return false;
}

/* Damage to this player. Also used by CMD_DEBUG_HIT. */
static void take_hit(uint8_t shooter_id, uint8_t damage)
{
    if (current_state != EMITTER_GAME_ACTIVE || damage == 0) {
        return;
    }

    bool died = game_state_apply_hit(damage);
    send_state_update();

    if (died) {
        current_state = EMITTER_DEAD;
        k_work_cancel_delayable(&reload_work);
        k_work_reschedule(&vest_sync_work, K_NO_WAIT);
        if (respawn_time_s > 0) {
            k_work_reschedule(&respawn_work, K_SECONDS(respawn_time_s));
        }
        send_death_notify(shooter_id);
    }

    /* The mesh keeps the running totals (hits, deaths per killer) and repeats
     * them in every state report, so a lost frame only delays the news. */
    mesh_local_hit(shooter_id, damage);
    if (died) {
        mesh_local_death(shooter_id);
    }
}

static uint8_t shooter_damage(uint8_t shooter_id, bool graze)
{
    uint8_t w = training ? weapon_id : mesh_peer_weapon(shooter_id);

    return weapon_damage(w, game_state_get_config()->damage, graze);
}

static void judge_result(const struct judge_result *r)
{
    switch (r->event) {
    case JUDGE_HIT:
        take_hit(r->shooter, shooter_damage(r->shooter, false));
        break;
    case JUDGE_LATE_HIT:
        /* It already counted as a near miss: add the rest of the damage. */
        take_hit(r->shooter, shooter_damage(r->shooter, false) -
                             shooter_damage(r->shooter, true));
        break;
    case JUDGE_NEAR_MISS: {
        uint8_t buf[2] = { RSP_NEAR_MISS, r->shooter };

        phone_notify(buf, sizeof(buf));
        take_hit(r->shooter, shooter_damage(r->shooter, true));
        break;
    }
    default:
        break;
    }
}

static void judge_work_handler(struct k_work *work)
{
    struct judge_result r;
    uint32_t now = k_uptime_get_32();

    ARG_UNUSED(work);
    while (judge_poll(&judge, now, &r) != JUDGE_NONE) {
        judge_result(&r);
    }
    uint32_t due = judge_next_due(&judge, now);

    if (due - now < 1000) {
        k_work_reschedule(&judge_work, K_MSEC(due - now));
    }
}

static void handle_ir_word(uint16_t word, uint8_t sensors)
{
    struct ir_msg msg;
    struct judge_result r;
    uint16_t game_id = training ? 0 : ir_game_id(mesh_game_id());

    if (current_state != EMITTER_GAME_ACTIVE) {
        return;     /* not playing, or dead */
    }
    if (!ir_msg_unpack(word, game_id, &msg)) {
        return;     /* another game, or corrupted */
    }
    judge_set_tag(&judge, ble_vest_is_connected());
    if (judge_msg(&judge, k_uptime_get_32(), &msg, sensors, &r) != JUDGE_NONE) {
        judge_result(&r);
    }
    judge_work_handler(NULL);
}

static void ir_rx_work_handler(struct k_work *work)
{
    struct ir_rx_item it;

    ARG_UNUSED(work);
    while (k_msgq_get(&ir_rx_q, &it, K_NO_WAIT) == 0) {
        if (it.from_vest) {
            /* The vest resends until acked; the ack may also be lost. */
            ble_vest_send_hit_ack(it.packet_id);
            if (hit_dedup_check(it.packet_id)) {
                continue;
            }
        }
        handle_ir_word(it.word, it.sensors);
    }
}

/* Bluetooth receive thread. */
static void on_vest_ir(uint16_t packet_id, uint16_t word, uint8_t sensors)
{
    struct ir_rx_item it = {
        .word = word, .sensors = (uint8_t)(sensors << 4),
        .from_vest = true, .packet_id = packet_id,
    };

    if (k_msgq_put(&ir_rx_q, &it, K_NO_WAIT) == 0) {
        k_work_submit(&ir_rx_work);
    }
}

/* Interrupt: one of the gun's own sensors heard a message. */
static void on_own_ir(const struct ir_frame *f, uint8_t sensor)
{
    if (f->nbits != IR_MSG_BITS) {
        return;     /* pairing frames are for vests */
    }
    struct ir_rx_item it = { .word = (uint16_t)f->word, .sensors = (uint8_t)(1u << sensor) };

    if (k_msgq_put(&ir_rx_q, &it, K_NO_WAIT) == 0) {
        k_work_submit(&ir_rx_work);
    }
}

static void on_vest_connected(const uint8_t *mac)
{
    /* BLE link is up but GATT discovery isn't done yet — defer the
     * RSP_VEST_PAIRED notification to on_vest_gatt_ready so the phone
     * doesn't see "paired" before commands actually flow. The mac is
     * kept in ble_vest's state and pulled later via ble_vest_get_active_mac.
     */
    (void)mac;
    LOG_INF("Vest BLE connected, awaiting GATT");
}

static void on_vest_disconnected(uint8_t reason)
{
    PLOG_WRN("Vest disconnected (reason %u)", reason);
    if (phone_conn) {
        uint8_t buf[2] = { RSP_VEST_DISCONNECTED, reason };
        phone_notify(buf, 2);
    }
}

/* ===== Tap and twist =====
 * A thread reads the accelerometer 400 times a second and runs the detector
 * (gesture.h); what it finds is handled on the system workqueue. Boards with
 * no accel0 alias (the Pro Micro prototype) skip all of this. */

#define GESTURE_TAP_BIT     BIT(0)
#define GESTURE_TWIST_BIT   BIT(1)

static void start_reload(void);

static void gesture_work_handler(struct k_work *work)
{
    atomic_val_t got = atomic_clear(&gesture_pending);

    ARG_UNUSED(work);
    if (got & GESTURE_TAP_BIT) {
        /* Full magazine, already reloading or dead: start_reload says no. */
        start_reload();
    }
    if (got & GESTURE_TWIST_BIT) {
        /* The second action. Sniper: work the bolt. Other weapons have none
         * in a match yet; pickup mode will use it to change team colour. */
        if (bolt_open && current_state == EMITTER_GAME_ACTIVE) {
            bolt_open = false;
            LOG_INF("Bolt worked");
        }
    }
}

#if DT_NODE_HAS_STATUS(ACCEL_NODE, okay)
#define GESTURE_STACK_SIZE 1024
#define GESTURE_PRIORITY   7

static const struct device *const accel = DEVICE_DT_GET(ACCEL_NODE);
static struct gesture gesture;
static atomic_t kick_at;

static void gesture_note_kick_now(void)
{
    atomic_set(&kick_at, (atomic_val_t)k_uptime_get_32() | 1);
}

static int16_t ms2_to_mg(const struct sensor_value *v)
{
    int64_t micro = (int64_t)v->val1 * 1000000 + v->val2;   /* µm/s² */

    return (int16_t)CLAMP(micro / 9807, INT16_MIN, INT16_MAX);
}

static void gesture_thread(void *a, void *b, void *c)
{
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    struct sensor_value xyz[3];
    int16_t mg[3];

    gesture_init(&gesture, &gesture_default_cfg);
    while (1) {
        /* 400 Hz. The read itself takes well under 1 ms. */
        k_sleep(K_USEC(1000000 / 400));
        if (sensor_sample_fetch(accel) || sensor_channel_get(accel, SENSOR_CHAN_ACCEL_XYZ, xyz)) {
            continue;
        }
        for (int i = 0; i < 3; i++) {
            mg[i] = ms2_to_mg(&xyz[i]);
        }

        uint32_t now = k_uptime_get_32();
        atomic_val_t kick = atomic_clear(&kick_at);

        if (kick) {
            gesture_note_kick(&gesture, (uint32_t)kick);
        }
        enum gesture_event ev = gesture_sample(&gesture, now, mg,
                                               gpio_pin_get_dt(&trigger) == 1);

        if (ev == GESTURE_TAP) {
            atomic_or(&gesture_pending, GESTURE_TAP_BIT);
            k_work_submit(&gesture_work);
        } else if (ev == GESTURE_TWIST_LEFT || ev == GESTURE_TWIST_RIGHT) {
            atomic_or(&gesture_pending, GESTURE_TWIST_BIT);
            k_work_submit(&gesture_work);
        }
    }
}

K_THREAD_STACK_DEFINE(gesture_stack, GESTURE_STACK_SIZE);
static struct k_thread gesture_tid;

static void gesture_start(void)
{
    if (!device_is_ready(accel)) {
        LOG_WRN("Accelerometer not ready: no tap or twist");
        return;
    }
    k_thread_create(&gesture_tid, gesture_stack, K_THREAD_STACK_SIZEOF(gesture_stack),
                    gesture_thread, NULL, NULL, NULL, GESTURE_PRIORITY, 0, K_NO_WAIT);
    k_thread_name_set(&gesture_tid, "gesture");
    have_gesture = true;
}
#else
static void gesture_note_kick_now(void) {}
static void gesture_start(void) {}
#endif

/* ===== IR send ===== */

static struct ir_pulse tx_pulses[IR_PULSES_PER_SHOT];

static void fire_shot(void)
{
    uint8_t pid = local_player.player_id ? local_player.player_id : 1;
    uint16_t game_id = training ? 0 : ir_game_id(mesh_game_id());
    size_t n;

    if (ir_hw_tx_busy()) {
        return;     /* the last shot is still going out (~17 ms) */
    }
    shot_no = (shot_no + 1) & 7;
    bolt_open = have_gesture && weapon_get(weapon_id)->bolt;
    n = ir_encode_shot(ir_hw_profile(), pid > IR_MAX_SHOOTER ? IR_MAX_SHOOTER : pid,
                       shot_no, game_id, weapon_hit_level(weapon_id, outdoor && !training),
                       tx_pulses, ARRAY_SIZE(tx_pulses));
    if (n == 0 || ir_hw_tx_play(tx_pulses, n) != 0) {
        LOG_WRN("Shot not sent");
    }
    /* The recoil would look like a tap. */
    gesture_note_kick_now();
}

/* Sends one pairing message, then again every 40 ms while the trigger is held
 * in pairing mode. */
static void pairing_tx_work_handler(struct k_work *work)
{
    if (!pairing) {
        return;
    }
    if (gpio_pin_get_dt(&trigger) != 1) {
        return;
    }
    /* Once the BLE link to the vest is up, stop: the vest already has our
     * address from the IR message it heard before connecting. */
    if (ble_vest_link_up()) {
        return;
    }

    size_t n = ir_encode(ir_hw_profile(), ir_pair_pack(emitter_addr_lsbs), IR_PAIR_BITS, 1,
                         tx_pulses, ARRAY_SIZE(tx_pulses));

    if (n > 0) {
        ir_hw_tx_play(tx_pulses, n);
    }
    k_work_reschedule(&pairing_tx_work, K_MSEC(40));
}

/* Called by ble_vest once GATT discovery + subscription complete and
 * commands can flow. Pairing identity is verified by the vest at
 * connected() time using the BLE address we embed in the IR pairing
 * frame, so there's no PAIR_CONFIRM write here. We just notify the
 * phone that the vest is paired and ready — doing it after GATT-ready
 * (not on raw BLE-connect) means the phone sees "paired" only once
 * commands can actually flow.
 */
static void on_vest_gatt_ready(void)
{
    pairing = false;
    if (send_vest_paired()) {
        PLOG_INF("Vest paired, notified phone");
    } else {
        PLOG_WRN("GATT ready but no active vest MAC — not sending RSP_VEST_PAIRED");
    }

    /* GATT discovery is done — safe to restart the mesh scanner now that
     * the most radio-intense part of pairing has settled. The scanner
     * was paused in vest_conn_connected to avoid time-slicing the radio
     * against two active connections during the GATT-discovery window.
     */
    mesh_start_scanner();

    k_work_reschedule(&vest_sync_work, K_NO_WAIT);
}

/* ===== Trigger Handling ===== */

static void trigger_work_handler(struct k_work *work)
{
    bool pressed = (gpio_pin_get_dt(&trigger) == 1);

    if (!pressed) {
        trigger_ready = true;
        return;
    }

    if (pairing) {
        /* Fire IR pairing frames while the trigger is held. The handler
         * reschedules itself until the trigger releases or we leave
         * pairing mode. Submitting again while already pending is a
         * no-op, so repeated trigger-press IRQs are harmless.
         */
        k_work_reschedule(&pairing_tx_work, K_NO_WAIT);
        return;
    }

    if (current_state != EMITTER_GAME_ACTIVE) {
        return;
    }

    if (game_state_is_reloading()) {
        return;
    }

    if (game_state_get_mag_ammo() == 0) {
        return;
    }

    if (bolt_open) {
        return;     /* twist to work the bolt first */
    }

    const struct emitter_config *cfg = game_state_get_config();
    if (!cfg->full_auto && !trigger_ready) {
        return;
    }

    int64_t now = k_uptime_get();
    if (!game_state_try_fire(now)) {
        k_work_reschedule(&trigger_work, K_MSEC(cfg->fire_rate_ms));
        return;
    }

    trigger_ready = false;
    send_state_update();
    fire_shot();

    if (cfg->full_auto && game_state_get_mag_ammo() > 0) {
        k_work_reschedule(&trigger_work, K_MSEC(cfg->fire_rate_ms));
    }
}

static void trigger_pressed_cb(const struct device *dev, struct gpio_callback *cb,
                                uint32_t pins)
{
    /* Debounce: schedule the work with a small delay rather than running
     * immediately. Subsequent edges within the window just re-schedule
     * (k_work_reschedule cancels the pending one and replaces it),
     * so the handler runs exactly once per stable transition after the
     * bouncing has settled. The 20 ms window is well above typical
     * tactile-switch bounce duration but well below the fire_rate_ms
     * (100 ms) gate, so it doesn't visibly slow the trigger response.
     */
    k_work_reschedule(&trigger_work, K_MSEC(20));
}

/* ===== Reload ===== */

static void start_reload(void)
{
    if (current_state == EMITTER_GAME_ACTIVE && game_state_start_reload()) {
        k_work_reschedule(&reload_work, K_MSEC(game_state_get_config()->reload_speed_ms));
        send_state_update();
    }
}

static void reload_work_handler(struct k_work *work)
{
    bolt_open = false;      /* reloading chambers a round */
    game_state_complete_reload();
    send_state_update();
}

/* ===== Phone Command Handler ===== */

static void on_phone_rx(const uint8_t *data, uint16_t len)
{
    if (len == 0) {
        return;
    }

    switch (data[0]) {

    case CMD_CONFIG:
        if (len >= 1 + EMITTER_CONFIG_SIZE) {
            struct emitter_config cfg;
            parse_emitter_config_from_bytes(&data[1], &cfg);
            game_state_set_config(&cfg);
            settings_save_one("emitter/config", &cfg, sizeof(cfg));
            phone_ack(RSP_CONFIG_ACK);
        }
        break;

    case CMD_START:
        /* Training: no teams, no mesh, and the phone decides when to respawn. */
        mesh_leave();
        training = true;
        friendly_count = 0;
        respawn_time_s = 0;
        pairing = false;
        k_work_cancel_delayable(&reload_work);
        k_work_cancel_delayable(&respawn_work);
        game_state_start_game();
        current_state = EMITTER_GAME_ACTIVE;
        bolt_open = false;
        judge_reset(&judge, local_player.player_id, true, false);
        k_work_reschedule(&vest_sync_work, K_NO_WAIT);

        phone_ack(RSP_START_ACK);
        send_state_update();
        break;

    case CMD_AMMO_INCREASE:
        if (current_state == EMITTER_GAME_ACTIVE && len >= 3) {
            uint16_t amount = sys_get_le16(&data[1]);
            game_state_add_ammo(amount);
            phone_ack(RSP_AMMO_ACK);
            send_state_update();
        }
        break;

    case CMD_GAME_OVER:
        /* The host's gun tells every other gun, with the winner it works out
         * from the scores; anyone else just leaves. */
        mesh_match_end(MESH_END_MANUAL, MESH_TEAM_AUTO);
        stop_game_local();
        phone_ack(RSP_GAME_OVER_ACK);
        break;

    case CMD_BROADCAST_CODED_PHY:
        if (len > 1) {
            mesh_broadcast_raw(&data[1], len - 1);
            phone_ack(RSP_BROADCAST_ACK);
        }
        break;

    case CMD_SET_PLAYER_INFO:
        if (len >= 3) {
            /* Once a lobby host has assigned this gun an ID, that one stands. */
            if (!id_from_host) {
                local_player.player_id = data[1];
                local_player.team_id = data[2];
            }
            uint8_t name_len = len - 3;
            if (name_len > MAX_USERNAME_LEN) name_len = MAX_USERNAME_LEN;
            memcpy(local_player.username, &data[3], name_len);
            local_player.username[name_len] = '\0';
            LOG_INF("Player: id=%d team=%d name=%s",
                    local_player.player_id, local_player.team_id, local_player.username);
            phone_ack(RSP_PLAYER_INFO_ACK);
        }
        break;

    case CMD_START_LOBBY_HOST:
        if (len >= 7) {
            /* The host keeps the ID its phone gave it; joiners get theirs
             * from this gun. The mesh announces the lobby until it ends. */
            local_player.player_id = data[6];
            id_from_host = false;
            current_state = EMITTER_LOBBY_HOST;
            mesh_lobby_host(sys_get_le32(&data[1]), data[5], data[6],
                            local_player.username);
            phone_ack(RSP_LOBBY_HOST_ACK);
        }
        break;

    case CMD_START_LOBBY_SCAN:
        current_state = EMITTER_LOBBY_SCAN;
        id_from_host = false;
        mesh_lobby_scan();
        phone_ack(RSP_LOBBY_SCAN_ACK);
        break;

    case CMD_STOP_LOBBY:
        current_state = EMITTER_IDLE;
        id_from_host = false;
        mesh_leave();
        break;

    case CMD_BROADCAST_GAME_CFG:
        if (len - 1 > MESH_PHONE_PAYLOAD_MAX) {
            /* A joiner's gun couldn't pass this on to its phone, so the guns
             * would start and the phones wouldn't. Refuse it. The app leaves
             * player names out of the config, which keeps the largest match
             * it can set up well below this. */
            PLOG_ERR("Match config too long (%u bytes, max %u)",
                     len - 1, MESH_PHONE_PAYLOAD_MAX);
            break;
        }
        if (len > 1) {
            start_game_local(&data[1], len - 1);
            mesh_match_start(game_config_raw, game_config_raw_len);
            /* This gun now ends the match at the limits, for everyone. */
            mesh_set_limits(time_limit_s, score_limit);
            phone_ack(RSP_GAME_CFG_ACK);
        }
        break;

    case CMD_BROADCAST_LOBBY_JOIN:
        /* Joiner: ask the lobby's host for a place. The mesh repeats the
         * request until the host's roster lists this gun, then reports the
         * player ID through on_mesh_player_assigned. Layout: lobby_code[4] +
         * pid[1] + username[]; the pid is ignored, since the host chooses it. */
        if (len >= 6) {
            uint32_t code = sys_get_le32(&data[1]);
            char name[MAX_USERNAME_LEN + 1];
            uint8_t name_len = len - 6;
            if (name_len > MAX_USERNAME_LEN) name_len = MAX_USERNAME_LEN;
            memcpy(name, &data[6], name_len);
            name[name_len] = '\0';
            id_from_host = false;
            mesh_lobby_join(code, name);
        }
        break;

    case CMD_BROADCAST_LOBBY_STATE:
        /* Host: the phone's roster. The mesh adds each player's gun address
         * and repeats it to the lobby. */
        if (len > 1) {
            mesh_lobby_set_roster(&data[1], len - 1);
        }
        break;

    case CMD_UPDATE_LOCATION:
        if (len >= 11) {
            current_lat = (int32_t)sys_get_le32(&data[1]);
            current_lon = (int32_t)sys_get_le32(&data[5]);
            current_heading = sys_get_le16(&data[9]);
            phone_ack(RSP_LOCATION_ACK);
        }
        break;

    case CMD_REQUEST_MESH_STATS: {
        struct mesh_stats st;

        mesh_get_stats(&st);
        PLOG_INF("Mesh rx: %u new, %u dup, %u bad, %u other game",
                 st.rx_ok, st.rx_dup, st.rx_bad, st.rx_other_game);
        PLOG_INF("Mesh tx: %u own, %u relayed, %u relays cancelled, %u dropped",
                 st.tx_orig, st.tx_relay, st.relay_cancelled,
                 st.tx_dropped + st.relay_dropped);
        phone_ack(RSP_MESH_STATS_ACK);
        break;
    }

    case CMD_ENTER_PAIRING:
        phone_ack(RSP_PAIRING_ACK);
        if (send_vest_paired()) {
            break;
        }
        pairing = true;
        PLOG_INF("Pairing mode: shoot the vest (addr_lsbs=0x%04x)", emitter_addr_lsbs);
        break;

    case CMD_EXIT_PAIRING:
        pairing = false;
        break;

    case CMD_UNPAIR_VEST:
        /* Tell the vest to clear its NVS first so it doesn't auto-reconnect
         * after we drop the link.
         */
        if (ble_vest_is_connected()) {
            ble_vest_send_unpair();
        }
        ble_vest_disconnect();
        break;

    case CMD_RESPAWN:
        /* Also works while alive, for a training reset. Ignored when the gun's
         * own respawn timer is in charge. */
        if (respawn_time_s == 0 &&
            (current_state == EMITTER_DEAD || current_state == EMITTER_GAME_ACTIVE)) {
            respawn();
        }
        break;

    case CMD_RELOAD:
        start_reload();
        break;

    case CMD_SET_WEAPON:
        if (len >= 2 && data[1] < WEAPON_COUNT) {
            weapon_id = data[1];
            bolt_open = false;
            mesh_state_changed();   /* targets need it before the next shot lands */
        }
        break;

    /* ===== Debug commands =====
     *
     * Let a bare second Pro Micro (no trigger, no IR LED, no vest)
     * participate in IR + mesh testing by simulating the events that
     * normally come from physical hardware. The bare board still runs
     * the full BLE + mesh stack — these just synthesise the local
     * inputs we can't generate without peripherals.
     *
     * Strip both cases when the test rig is no longer needed; nothing
     * else in the firmware depends on them.
     */

    case CMD_DEBUG_FIRE:
        /* Mirror the single-shot path of trigger_work_handler. Same
         * ammo / reload / fire-rate gating, just bypasses the GPIO
         * read. Mesh isn't broadcast from the fire path — to exercise
         * MESH_HIT_EVENT / MESH_PLAYER_DEATH, use CMD_DEBUG_HIT.
         */
        PLOG_INF("Debug fire");
        if (current_state != EMITTER_GAME_ACTIVE) {
            break;
        }
        if (game_state_is_reloading()) {
            break;
        }
        if (game_state_get_mag_ammo() == 0 || bolt_open) {
            break;
        }
        if (!game_state_try_fire(k_uptime_get())) {
            break;
        }
        send_state_update();
        fire_shot();
        break;

    case CMD_DEBUG_HIT:
        /* Synthesise a vest-hit reception so the bare board broadcasts
         * MESH_HIT_EVENT (and MESH_PLAYER_DEATH if the synthetic hit
         * kills it). Optional 1-byte shooter ID payload; defaults to
         * 0xFF if omitted. packet_id is derived from uptime so the
         * hit-dedup ring won't drop repeated calls.
         */
        {
            uint8_t shooter_id = (len > 1) ? data[1] : 0xFF;
            uint16_t fake_packet_id = (uint16_t)k_uptime_get();
            PLOG_INF("Debug hit from shooter=%u", shooter_id);
            ARG_UNUSED(fake_packet_id);
            take_hit(shooter_id, game_state_get_config()->damage);
        }
        break;
    }
}

/* ===== Coded PHY Scan Callback ===== */

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
    if (buf->len == 0) {
        return;
    }

    /* Diagnostic: log every 32nd adv (rate-limited). primary_phy is 0x01
     * for 1M, 0x03 for Coded — useful for bring-up.
     */
    static uint32_t adv_log_count;
    if ((adv_log_count++ & 0x1F) == 0) {
        char addr_str[BT_ADDR_LE_STR_LEN];
        bt_addr_le_to_str(info->addr, addr_str, sizeof(addr_str));
        LOG_INF("scan_recv: addr=%s rssi=%d phy=%u len=%u",
                addr_str, info->rssi, info->primary_phy, buf->len);
    }

    /* Vest discovery on 1M PHY (during pairing or reconnection) */
    if (!ble_vest_link_up()) {
        ble_vest_on_scan_result(info->addr, info->rssi, buf);
    }

    /* The mesh takes Coded PHY adverts only, and works with or without a
     * phone connected: a gun relays for the others either way. */
    mesh_on_scan(info, buf);
}

static struct bt_le_scan_cb scan_callbacks = {
    .recv = scan_recv,
};

/* ===== BLE Connection Callbacks ===== */

static void adv_work_handler(struct k_work *work)
{
    start_advertising();
}

static void start_advertising(void)
{
    struct bt_data ad[] = {
        BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
        BT_DATA(BT_DATA_NAME_COMPLETE, adv_name, strlen(adv_name)),
    };
    struct bt_le_adv_param param = BT_LE_ADV_PARAM_INIT(
        BT_LE_ADV_OPT_CONN | BT_LE_ADV_OPT_SCANNABLE,
        BT_GAP_ADV_FAST_INT_MIN_2, BT_GAP_ADV_FAST_INT_MAX_2, NULL);

    int err = bt_le_adv_start(&param, ad, ARRAY_SIZE(ad), NULL, 0);
    if (err && err != -EALREADY) {
        LOG_ERR("Adv start failed (err %d)", err);
    }
}

static void connected(struct bt_conn *conn, uint8_t err)
{
    if (err) {
        LOG_ERR("Connection failed (err 0x%02x)", err);
        return;
    }

    struct bt_conn_info info;
    bt_conn_get_info(conn, &info);

    /* Only handle incoming connections (phone → emitter peripheral) */
    if (info.role != BT_CONN_ROLE_PERIPHERAL) {
        return;
    }

    const bt_addr_le_t *addr = bt_conn_get_dst(conn);
    char addr_str[BT_ADDR_LE_STR_LEN];
    bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
    LOG_INF("Phone connected: %s", addr_str);

    phone_conn = bt_conn_ref(conn);
    ble_phone_set_conn(phone_conn);
    gpio_pin_set_dt(&status_led, 1);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
    if (conn == phone_conn) {
        LOG_INF("Phone disconnected (reason %d)", reason);
        bt_conn_unref(phone_conn);
        phone_conn = NULL;
        pairing = false;
        ble_phone_set_conn(NULL);
        gpio_pin_set_dt(&status_led, 0);
        k_work_reschedule(&adv_work, K_MSEC(100));
    }
}

BT_CONN_CB_DEFINE(phone_conn_cbs) = {
    .connected = connected,
    .disconnected = disconnected,
};

/* ===== BT Ready ===== */

static void bt_ready(int err)
{
    if (err) {
        LOG_ERR("BT init failed (err %d)", err);
        return;
    }

    /* Set device name: LT-E-XXXX and cache the lowest 2 address bytes
     * for inclusion in IR pairing frames. */
    bt_addr_le_t addrs[1];
    size_t count = 1;
    bt_id_get(addrs, &count);
    if (count > 0) {
        snprintf(adv_name, sizeof(adv_name), "LT-E-%02X%02X",
                 addrs[0].a.val[1], addrs[0].a.val[0]);
        emitter_addr_lsbs = (uint16_t)addrs[0].a.val[0] |
                            ((uint16_t)addrs[0].a.val[1] << 8);
    }
    ble_vest_set_local_addr_lsbs(emitter_addr_lsbs);
    bt_set_name(adv_name);
    LOG_INF("Device name: %s (addr_lsbs=0x%04x)", adv_name, emitter_addr_lsbs);

    start_advertising();

    /* Coded PHY mesh setup: creates its advertising set and starts the scanner. */
    bt_le_scan_cb_register(&scan_callbacks);
    mesh_radio_start();
}

/* ===== Settings (NVS persistence) ===== */

static int settings_set(const char *name, size_t len,
                        settings_read_cb read_cb, void *cb_arg)
{
    if (strcmp(name, "config") == 0 && len == sizeof(saved_config)) {
        read_cb(cb_arg, &saved_config, sizeof(saved_config));
        game_state_set_config(&saved_config);
        atomic_set(&config_loaded, 1);
        return 0;
    }
    return -ENOENT;
}

static struct settings_handler settings_h = {
    .name = "emitter",
    .h_set = settings_set,
};

/* ===== Main ===== */

int main(void)
{
    /* GPIO setup */
    gpio_pin_configure_dt(&trigger, GPIO_INPUT);
    gpio_pin_interrupt_configure_dt(&trigger, GPIO_INT_EDGE_BOTH);
    gpio_init_callback(&trigger_cb_data, trigger_pressed_cb, BIT(trigger.pin));
    gpio_add_callback(trigger.port, &trigger_cb_data);
    gpio_pin_configure_dt(&status_led, GPIO_OUTPUT_INACTIVE);

    /* Work items */
    k_work_init_delayable(&judge_work, judge_work_handler);
    k_work_init(&ir_rx_work, ir_rx_work_handler);
    k_work_init(&gesture_work, gesture_work_handler);
    k_work_init_delayable(&pairing_tx_work, pairing_tx_work_handler);
    k_work_init_delayable(&trigger_work, trigger_work_handler);
    k_work_init_delayable(&reload_work, reload_work_handler);
    k_work_init_delayable(&respawn_work, respawn_work_handler);
    k_work_init_delayable(&vest_sync_work, vest_sync_handler);
    k_work_init_delayable(&phone_sync_work, phone_sync_handler);
    k_work_init_delayable(&adv_work, adv_work_handler);

    /* LED timer */
    k_timer_init(&led_timer, led_timer_handler, NULL);
    k_timer_start(&led_timer, K_MSEC(100), K_MSEC(100));

    /* IR: the LED, and the gun's own sensors if the board has them */
    judge_init(&judge, judge_is_teammate, NULL);
    ir_hw_tx_init();
    if (ir_hw_sensor_count() > 0) {
        ir_hw_rx_init(on_own_ir);
    }
    gesture_start();

    /* Game state */
    game_state_init();

    /* Mesh */
    mesh_init(&mesh_callbacks);

    /* Vest BLE central */
    ble_vest_init(on_vest_ir, on_vest_connected, on_vest_disconnected,
                  on_vest_gatt_ready);

    /* Settings */
    settings_subsys_init();
    settings_register(&settings_h);
    settings_load();

    /* Phone BLE peripheral */
    ble_phone_init(on_phone_rx, on_phone_subscribed);
    bt_enable(bt_ready);

    return 0;
}
