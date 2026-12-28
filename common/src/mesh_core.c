/* Mesh v2 core. Plain C, no Zephyr: see mesh_core.h for the protocol. */

#include "mesh_core.h"

#include <string.h>

/* Header offsets */
#define H_COMPANY   0
#define H_KIND      2
#define H_VERSION   3
#define H_TYPE      4
#define H_TTL       5
#define H_GAME      6
#define H_ORIGIN    10
#define H_BOOT      16
#define H_SEQ       17

/* PLAYER_STATE payload offsets */
#define S_PID       0
#define S_TEAM      1
#define S_FLAGS     2
#define S_HEALTH    3
#define S_AMMO      4
#define S_HITS      5
#define S_SHOOTER   7
#define S_DAMAGE    8
#define S_WEAPON    9
#define S_LAT       10
#define S_LON       14
#define S_NKILLERS  18
#define S_FIXED     19
#define S_FLAG_ALIVE 0x01

#define ROSTER_ENTRY_MIN (3 + MESH_ADDR_LEN)    /* pid, team, addr, name_len */

/* ===== Small helpers ===== */

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le16(uint16_t v, uint8_t *p)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint32_t v, uint8_t *p)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* True once the wrapping clock has reached `at`. */
static bool reached(uint32_t now, uint32_t at)
{
    return (int32_t)(now - at) >= 0;
}

static uint32_t rnd(struct mesh_core *m, uint32_t n)
{
    return n ? m->plat->rand32(m->ctx) % n : 0;
}

static void timer_set(struct mesh_core *m, int t, uint32_t at)
{
    m->timers[t].on = true;
    m->timers[t].at = at;
}

static void timer_off(struct mesh_core *m, int t)
{
    m->timers[t].on = false;
}

static bool timer_due(const struct mesh_core *m, int t, uint32_t now)
{
    return m->timers[t].on && reached(now, m->timers[t].at);
}

static void set_name(struct mesh_core *m, const char *name)
{
    size_t n = name ? strlen(name) : 0;

    if (n > MESH_NAME_MAX) {
        n = MESH_NAME_MAX;
    }
    m->name_len = (uint8_t)n;
    memcpy(m->name, name, n);
}

/* ===== Transmit queue =====
 * Own frames go before relays, oldest first. A relay never pushes out an own
 * frame, and relays can fill only part of the queue. */

static bool txq_put(struct mesh_core *m, uint32_t due, bool relay,
                    const uint8_t *frame, uint16_t len)
{
    int free_slot = -1;
    int last_relay = -1;
    int relays = 0;

    for (int i = 0; i < MESH_TXQ_SIZE; i++) {
        struct mesh_tx *t = &m->txq[i];

        if (!t->used) {
            if (free_slot < 0) {
                free_slot = i;
            }
        } else if (t->relay) {
            relays++;
            if (last_relay < 0 || (int32_t)(t->due - m->txq[last_relay].due) > 0) {
                last_relay = i;
            }
        }
    }

    if (relay && (relays >= MESH_TXQ_RELAY_MAX || free_slot < 0)) {
        m->stats.relay_dropped++;
        return false;
    }
    if (free_slot < 0) {
        if (last_relay < 0) {
            m->stats.tx_dropped++;
            return false;
        }
        free_slot = last_relay;
        m->stats.relay_dropped++;
    }

    struct mesh_tx *t = &m->txq[free_slot];

    t->used = true;
    t->relay = relay;
    t->due = due;
    t->order = m->tx_order++;
    t->len = (uint8_t)len;
    memcpy(t->buf, frame, len);
    return true;
}

static bool txq_pop(struct mesh_core *m, uint32_t now, uint8_t *out, uint16_t *len)
{
    int best = -1;

    for (int i = 0; i < MESH_TXQ_SIZE; i++) {
        const struct mesh_tx *t = &m->txq[i];

        if (!t->used || !reached(now, t->due)) {
            continue;
        }
        if (best < 0) {
            best = i;
            continue;
        }
        const struct mesh_tx *b = &m->txq[best];

        if (t->relay != b->relay) {
            if (!t->relay) {
                best = i;
            }
        } else if ((int16_t)(t->order - b->order) < 0) {
            best = i;
        }
    }
    if (best < 0) {
        return false;
    }

    struct mesh_tx *t = &m->txq[best];

    memcpy(out, t->buf, t->len);
    *len = t->len;
    t->used = false;
    if (t->relay) {
        m->stats.tx_relay++;
    } else {
        m->stats.tx_orig++;
    }
    return true;
}

/* Another gun already relayed this frame, so ours would only add airtime. */
static void txq_cancel_relay(struct mesh_core *m, const uint8_t *origin,
                             uint8_t boot_id, uint16_t seq)
{
    for (int i = 0; i < MESH_TXQ_SIZE; i++) {
        struct mesh_tx *t = &m->txq[i];

        if (t->used && t->relay && t->buf[H_BOOT] == boot_id &&
            get_le16(&t->buf[H_SEQ]) == seq &&
            memcmp(&t->buf[H_ORIGIN], origin, MESH_ADDR_LEN) == 0) {
            t->used = false;
            m->stats.relay_cancelled++;
        }
    }
}

/* ===== Building frames ===== */

static uint16_t frame_begin(struct mesh_core *m, uint8_t *f, uint8_t type, uint8_t ttl)
{
    put_le16(MESH_COMPANY_ID, &f[H_COMPANY]);
    f[H_KIND] = MESH_KIND;
    f[H_VERSION] = MESH_VERSION;
    f[H_TYPE] = type;
    f[H_TTL] = ttl;
    put_le32(m->game_id, &f[H_GAME]);
    memcpy(&f[H_ORIGIN], m->addr, MESH_ADDR_LEN);
    f[H_BOOT] = m->boot_id;
    put_le16(m->seq++, &f[H_SEQ]);
    return MESH_HDR_SIZE;
}

static void send_blob(struct mesh_core *m, uint32_t now, uint8_t type,
                      const struct mesh_blob *b)
{
    if (b->len == 0) {
        return;
    }
    uint8_t count = (uint8_t)((b->len + MESH_FRAG_DATA - 1) / MESH_FRAG_DATA);

    for (uint8_t i = 0; i < count; i++) {
        uint8_t f[MESH_FRAME_MAX];
        uint16_t n = frame_begin(m, f, type, MESH_DEFAULT_TTL);
        uint16_t off = (uint16_t)(i * MESH_FRAG_DATA);
        uint16_t chunk = (uint16_t)(b->len - off);

        if (chunk > MESH_FRAG_DATA) {
            chunk = MESH_FRAG_DATA;
        }
        f[n++] = b->rev;
        f[n++] = i;
        f[n++] = count;
        memcpy(&f[n], &b->data[off], chunk);
        txq_put(m, now, false, f, (uint16_t)(n + chunk));
    }
}

static void send_announce(struct mesh_core *m, uint32_t now)
{
    uint8_t f[MESH_FRAME_MAX];
    /* One relay, so a player just out of the host's reach still sees the lobby. */
    uint16_t n = frame_begin(m, f, MESH_LOBBY_ANNOUNCE, 1);

    f[n++] = m->game_mode;
    f[n++] = m->roster_count ? m->roster_count : 1;
    f[n++] = m->name_len;
    memcpy(&f[n], m->name, m->name_len);
    txq_put(m, now, false, f, (uint16_t)(n + m->name_len));
}

static void send_join(struct mesh_core *m, uint32_t now)
{
    uint8_t f[MESH_FRAME_MAX];
    uint16_t n = frame_begin(m, f, MESH_LOBBY_JOIN, MESH_DEFAULT_TTL);

    f[n++] = m->name_len;
    memcpy(&f[n], m->name, m->name_len);
    txq_put(m, now, false, f, (uint16_t)(n + m->name_len));
}

static void send_end(struct mesh_core *m, uint32_t now)
{
    uint8_t f[MESH_FRAME_MAX];
    uint16_t n = frame_begin(m, f, MESH_GAME_END, MESH_DEFAULT_TTL);

    f[n++] = m->end_reason;
    f[n++] = m->end_team;
    txq_put(m, now, false, f, n);
}

static void send_state(struct mesh_core *m, uint32_t now)
{
    struct mesh_local_state me;
    uint8_t f[MESH_FRAME_MAX];
    uint16_t n = frame_begin(m, f, MESH_PLAYER_STATE, MESH_DEFAULT_TTL);
    uint8_t *p = &f[n];
    uint8_t killers = 0;

    m->plat->get_local_state(m->ctx, &me);
    p[S_PID] = me.player_id;
    p[S_TEAM] = me.team_id;
    p[S_FLAGS] = me.alive ? S_FLAG_ALIVE : 0;
    p[S_HEALTH] = me.health;
    p[S_AMMO] = me.ammo_pct;
    put_le16(m->hits, &p[S_HITS]);
    p[S_SHOOTER] = m->last_shooter;
    p[S_DAMAGE] = m->last_damage;
    p[S_WEAPON] = me.weapon;
    put_le32((uint32_t)me.lat, &p[S_LAT]);
    put_le32((uint32_t)me.lon, &p[S_LON]);
    for (int k = 0; k <= MESH_MAX_PID; k++) {
        if (m->deaths_by[k]) {
            p[S_FIXED + 2 * killers] = (uint8_t)k;
            p[S_FIXED + 2 * killers + 1] = m->deaths_by[k];
            killers++;
        }
    }
    p[S_NKILLERS] = killers;
    txq_put(m, now, false, f, (uint16_t)(n + S_FIXED + 2 * killers));
    m->last_state_tx = now;
    m->state_sent = true;
}

/* ===== Messages for the phone (older 6-byte header) ===== */

static void phone_emit(struct mesh_core *m, uint8_t type, uint8_t origin_pid,
                       const uint8_t *payload, uint16_t len)
{
    uint8_t msg[MESH_PHONE_HDR_SIZE + MESH_PHONE_PAYLOAD_MAX];

    if (len > MESH_PHONE_PAYLOAD_MAX) {
        m->stats.phone_oversize++;
        return;
    }
    msg[0] = type;
    msg[1] = origin_pid;
    put_le16(m->phone_seq++, &msg[2]);
    msg[4] = 0;
    msg[5] = (uint8_t)len;
    memcpy(&msg[MESH_PHONE_HDR_SIZE], payload, len);
    m->plat->to_phone(m->ctx, msg, (uint16_t)(MESH_PHONE_HDR_SIZE + len));
}

/* ===== Peers and the duplicate filter ===== */

static struct mesh_peer *peer_get(struct mesh_core *m, const uint8_t *addr, uint32_t now)
{
    struct mesh_peer *pick = NULL;

    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        struct mesh_peer *p = &m->peers[i];

        if (p->used && memcmp(p->addr, addr, MESH_ADDR_LEN) == 0) {
            return p;
        }
        /* Otherwise take a free entry, or the one silent for longest. */
        if (!pick || (pick->used && (!p->used ||
                      (int32_t)(pick->last_heard - p->last_heard) > 0))) {
            pick = p;
        }
    }
    memset(pick, 0, sizeof(*pick));
    pick->used = true;
    memcpy(pick->addr, addr, MESH_ADDR_LEN);
    pick->last_heard = now;
    return pick;
}

static bool seen_before(struct mesh_peer *p, uint8_t boot_id, uint16_t seq)
{
    if (!p->heard || p->boot_id != boot_id) {
        p->heard = true;
        p->boot_id = boot_id;
        p->seq_hi = seq;
        p->window = 1;
        return false;
    }

    int16_t ahead = (int16_t)(seq - p->seq_hi);

    if (ahead > 0) {
        p->window = (ahead >= 32) ? 0 : (p->window << ahead);
        p->window |= 1;
        p->seq_hi = seq;
        return false;
    }

    uint16_t back = (uint16_t)(-ahead);

    if (back >= 32 || (p->window & (1u << back))) {
        return true;
    }
    p->window |= 1u << back;
    return false;
}

/* Returns false for a frame sent before the peer's last restart. When the peer
 * has just restarted, its counters begin at 0 again, so what it reported until
 * now becomes the base that the new counts are added to. */
static bool check_restart(struct mesh_peer *p, uint8_t boot_id, uint32_t now)
{
    if (!p->heard || p->boot_id == boot_id) {
        return true;
    }
    if (p->restarted && boot_id == p->old_boot_id &&
        !reached(now, p->restarted_at + MESH_OLD_BOOT_MS)) {
        return false;
    }
    p->restarted = true;
    p->old_boot_id = p->boot_id;
    p->restarted_at = now;
    p->hits = 0;
    memcpy(p->deaths_base, p->deaths_by, sizeof(p->deaths_base));
    return true;
}

/* How long to spread a relay over. With many guns in earshot the wait must be
 * longer, or their relays start together, collide, and none is heard in time
 * to cancel the rest. */
static uint32_t relay_spread(const struct mesh_core *m, uint32_t now)
{
    uint32_t near = 0;

    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        const struct mesh_peer *p = &m->peers[i];

        if (p->used && !reached(now, p->last_heard + MESH_PEER_FRESH_MS)) {
            near++;
        }
    }

    /* Guns waiting in a lobby are silent, so count the roster as well. */
    if (m->roster_count > near + 1) {
        near = m->roster_count - 1u;
    }

    uint32_t spread = near * MESH_RELAY_SPREAD_PER_PEER_MS;

    if (spread < MESH_RELAY_SPREAD_MIN_MS) {
        spread = MESH_RELAY_SPREAD_MIN_MS;
    }
    if (spread > MESH_RELAY_SPREAD_MAX_MS) {
        spread = MESH_RELAY_SPREAD_MAX_MS;
    }
    return spread;
}

/* ===== Session ===== */

static void session_reset(struct mesh_core *m)
{
    m->phase = MESH_IDLE;
    m->is_host = false;
    m->game_id = 0;
    m->my_pid = 0;
    m->my_team = 0;
    memset(m->slots, 0, sizeof(m->slots));
    m->roster_mask = 0;
    m->roster_count = 0;
    m->roster.len = 0;
    m->cfg.len = 0;
    m->cfg_sends = 0;
    m->rx_roster.active = false;
    m->rx_cfg.active = false;
    m->end_left = 0;
    m->time_limit_s = 0;
    m->score_limit = 0;
    for (int t = 0; t < MESH_T_COUNT; t++) {
        timer_off(m, t);
    }
}

static void match_reset(struct mesh_core *m)
{
    m->hits = 0;
    m->last_shooter = 0;
    m->last_damage = 0;
    memset(m->deaths_by, 0, sizeof(m->deaths_by));
    m->state_sent = false;
    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        struct mesh_peer *p = &m->peers[i];

        p->player_id = 0;
        p->team_id = 0;
        p->weapon = MESH_WEAPON_UNKNOWN;
        p->phone_dead = false;
        p->state_heard = false;
        p->hits = 0;
        memset(p->deaths_by, 0, sizeof(p->deaths_by));
        memset(p->deaths_base, 0, sizeof(p->deaths_base));
    }
}

void mesh_core_init(struct mesh_core *m, const struct mesh_platform *plat, void *ctx,
                    const uint8_t addr[MESH_ADDR_LEN], uint8_t boot_id)
{
    memset(m, 0, sizeof(*m));
    m->plat = plat;
    m->ctx = ctx;
    memcpy(m->addr, addr, MESH_ADDR_LEN);
    m->boot_id = boot_id;
    /* Random starts, so a restart doesn't reuse numbers a phone or a joiner
     * still remembers from before it. */
    m->phone_seq = (uint16_t)plat->rand32(ctx);
    m->roster.rev = (uint8_t)plat->rand32(ctx);
    m->cfg.rev = (uint8_t)plat->rand32(ctx);
}

/* ===== Lobby ===== */

void mesh_core_lobby_host(struct mesh_core *m, uint32_t now, uint32_t code,
                          uint8_t game_mode, uint8_t host_pid, const char *name)
{
    session_reset(m);
    m->result_valid = false;
    m->phase = MESH_HOST;
    m->is_host = true;
    m->game_id = code;
    m->game_mode = game_mode;
    m->my_pid = host_pid;
    set_name(m, name);
    timer_set(m, MESH_T_ANNOUNCE, now);
}

void mesh_core_lobby_roster(struct mesh_core *m, uint32_t now,
                            const uint8_t *roster, uint16_t len)
{
    if (m->phase != MESH_HOST) {
        return;
    }

    uint16_t pos = 4;   /* skip the lobby code */
    uint16_t out = 0;
    uint8_t count = 0;
    uint32_t mask = 0;

    while (pos + 3 <= len && count < MESH_ROSTER_MAX) {
        uint8_t pid = roster[pos];
        uint8_t team = roster[pos + 1];
        uint8_t name_len = roster[pos + 2];

        pos += 3;
        if (name_len > MESH_NAME_MAX || pos + name_len > len ||
            pid == 0 || pid > MESH_MAX_PID) {
            break;
        }

        uint8_t *e = &m->roster.data[out];

        e[0] = pid;
        e[1] = team;
        if (pid == m->my_pid) {
            memcpy(&e[2], m->addr, MESH_ADDR_LEN);
        } else if (m->slots[pid].used) {
            memcpy(&e[2], m->slots[pid].addr, MESH_ADDR_LEN);
        } else {
            memset(&e[2], 0, MESH_ADDR_LEN);
        }
        e[2 + MESH_ADDR_LEN] = name_len;
        memcpy(&e[ROSTER_ENTRY_MIN], &roster[pos], name_len);
        pos += name_len;
        out += ROSTER_ENTRY_MIN + name_len;
        count++;
        mask |= 1u << pid;
    }

    m->roster.len = out;
    m->roster.rev++;
    m->roster_count = count;
    m->roster_mask = mask;
    timer_set(m, MESH_T_ROSTER, now);
}

void mesh_core_lobby_scan(struct mesh_core *m)
{
    session_reset(m);
    m->result_valid = false;
    m->phase = MESH_SCAN;
}

void mesh_core_lobby_join(struct mesh_core *m, uint32_t now, uint32_t code,
                          const char *name)
{
    session_reset(m);
    m->result_valid = false;
    m->phase = MESH_JOINING;
    m->game_id = code;
    set_name(m, name);
    timer_set(m, MESH_T_JOIN, now);
}

void mesh_core_leave(struct mesh_core *m)
{
    session_reset(m);
}

static uint8_t slot_for(struct mesh_core *m, const uint8_t *addr, bool allocate)
{
    uint8_t free_pid = 0;

    for (uint8_t pid = 1; pid <= MESH_ROSTER_MAX; pid++) {
        if (m->slots[pid].used) {
            if (memcmp(m->slots[pid].addr, addr, MESH_ADDR_LEN) == 0) {
                return pid;
            }
        } else if (!free_pid && pid != m->my_pid) {
            free_pid = pid;
        }
    }
    if (!allocate || !free_pid) {
        return 0;
    }
    m->slots[free_pid].used = true;
    memcpy(m->slots[free_pid].addr, addr, MESH_ADDR_LEN);
    return free_pid;
}

/* Host: someone asks to join. */
static void on_join(struct mesh_core *m, uint32_t now, const uint8_t *origin,
                    const uint8_t *p)
{
    if (!m->is_host || (m->phase != MESH_HOST && m->phase != MESH_MATCH)) {
        return;
    }

    uint8_t pid = slot_for(m, origin, m->phase == MESH_HOST);

    if (!pid) {
        return;     /* lobby full, or a stranger after the match started */
    }
    if (m->roster_mask & (1u << pid)) {
        /* Already in the roster, so they missed it. Send it again soon. */
        if (!m->timers[MESH_T_ROSTER].on ||
            !reached(now + 100, m->timers[MESH_T_ROSTER].at)) {
            timer_set(m, MESH_T_ROSTER, now + 100);
        }
        return;
    }

    /* Tell the phone, which owns the roster: lobby_code[4] pid name_len name. */
    uint8_t msg[6 + MESH_NAME_MAX];

    put_le32(m->game_id, &msg[0]);
    msg[4] = pid;
    msg[5] = p[0];
    memcpy(&msg[6], &p[1], p[0]);
    phone_emit(m, MESH_LOBBY_JOIN, pid, msg, (uint16_t)(6 + p[0]));
}

/* Joiner: a complete roster arrived. */
static void on_roster(struct mesh_core *m, const uint8_t *r, uint16_t len)
{
    uint8_t msg[4 + MESH_ROSTER_MAX * (3 + MESH_NAME_MAX)];
    uint16_t out = 4;
    uint16_t pos = 0;
    uint8_t count = 0;
    uint8_t pid = 0;
    uint8_t team = 0;

    put_le32(m->game_id, &msg[0]);
    while (pos < len) {
        if (pos + ROSTER_ENTRY_MIN > len || count >= MESH_ROSTER_MAX) {
            return;
        }
        uint8_t name_len = r[pos + 2 + MESH_ADDR_LEN];

        if (name_len > MESH_NAME_MAX || pos + ROSTER_ENTRY_MIN + name_len > len) {
            return;
        }
        if (memcmp(&r[pos + 2], m->addr, MESH_ADDR_LEN) == 0) {
            pid = r[pos];
            team = r[pos + 1];
        }
        msg[out++] = r[pos];
        msg[out++] = r[pos + 1];
        msg[out++] = name_len;
        memcpy(&msg[out], &r[pos + ROSTER_ENTRY_MIN], name_len);
        out += name_len;
        pos += ROSTER_ENTRY_MIN + name_len;
        count++;
    }
    if (pid == 0 || pid > MESH_MAX_PID) {
        return;     /* not in it yet: keep asking */
    }

    m->roster_count = count;
    if (m->phase == MESH_JOINING || pid != m->my_pid || team != m->my_team) {
        m->phase = MESH_JOINED;
        m->my_pid = pid;
        m->my_team = team;
        timer_off(m, MESH_T_JOIN);
        m->plat->player_assigned(m->ctx, pid, team);
    }
    phone_emit(m, MESH_LOBBY_STATE, 0, msg, out);
}

/* ===== Fragments ===== */

/* Returns the length of the finished blob, or 0 if it isn't complete yet. */
static uint16_t reasm_add(struct mesh_reasm *r, const uint8_t *origin,
                          const uint8_t *p, uint16_t len)
{
    uint8_t rev = p[0];
    uint8_t index = p[1];
    uint8_t count = p[2];
    uint16_t data_len = (uint16_t)(len - MESH_FRAG_HDR);

    if (count == 0 || count > MESH_FRAG_MAX || index >= count ||
        data_len == 0 || data_len > MESH_FRAG_DATA ||
        (index < count - 1 && data_len != MESH_FRAG_DATA)) {
        return 0;
    }
    if (!r->active || r->rev != rev || r->count != count ||
        memcmp(r->origin, origin, MESH_ADDR_LEN) != 0) {
        r->active = true;
        r->done = false;
        r->rev = rev;
        r->count = count;
        r->mask = 0;
        r->last_len = 0;
        memcpy(r->origin, origin, MESH_ADDR_LEN);
    }
    if (r->done || (r->mask & (1u << index))) {
        return 0;
    }
    memcpy(&r->data[index * MESH_FRAG_DATA], &p[MESH_FRAG_HDR], data_len);
    r->mask |= (uint8_t)(1u << index);
    if (index == count - 1) {
        r->last_len = (uint8_t)data_len;
    }
    if (r->mask != (uint8_t)((1u << count) - 1)) {
        return 0;
    }
    r->done = true;
    return (uint16_t)((count - 1) * MESH_FRAG_DATA + r->last_len);
}

/* ===== Match ===== */

void mesh_core_match_start(struct mesh_core *m, uint32_t now,
                           const uint8_t *cfg, uint16_t len)
{
    if (m->phase != MESH_HOST || len == 0 || len > MESH_BLOB_MAX) {
        return;
    }
    memcpy(m->cfg.data, cfg, len);
    m->cfg.len = len;
    m->cfg.rev++;
    m->cfg_sends = 0;
    m->phase = MESH_MATCH;
    m->match_started = now;
    m->result_valid = false;
    match_reset(m);
    timer_set(m, MESH_T_CLOCK, now + MESH_CLOCK_MS);
    timer_off(m, MESH_T_ANNOUNCE);
    timer_off(m, MESH_T_ROSTER);
    timer_set(m, MESH_T_CFG, now);
    timer_set(m, MESH_T_STATE, now + 500 + rnd(m, 1000));
}

static uint8_t leader(const struct mesh_core *m);
static void check_limits(struct mesh_core *m, uint32_t now);

static void keep_result(struct mesh_core *m, uint8_t reason, uint8_t team)
{
    m->result_valid = true;
    m->result[0] = reason;
    m->result[1] = team;
}

/* Host only. */
static void end_match(struct mesh_core *m, uint32_t now, uint8_t reason,
                      uint8_t winning_team, bool tell_self)
{
    if (winning_team == MESH_TEAM_AUTO) {
        winning_team = leader(m);
    }
    for (int t = 0; t < MESH_T_COUNT; t++) {
        timer_off(m, t);
    }
    m->phase = MESH_ENDED;
    m->end_reason = reason;
    m->end_team = winning_team;
    m->end_left = MESH_END_REPEATS;
    m->ended_at = now;
    m->last_end_reply = now;
    timer_set(m, MESH_T_END, now);
    keep_result(m, reason, winning_team);
    /* The host's phone hears the result from its own gun, like the others. */
    phone_emit(m, MESH_GAME_END, m->my_pid, m->result, 2);
    if (tell_self) {
        m->plat->game_end(m->ctx, reason, winning_team);
    }
}

void mesh_core_match_end(struct mesh_core *m, uint32_t now,
                         uint8_t reason, uint8_t winning_team)
{
    if (m->phase != MESH_MATCH) {
        return;
    }
    if (!m->is_host) {
        session_reset(m);
        return;
    }
    end_match(m, now, reason, winning_team, false);
}

void mesh_core_set_limits(struct mesh_core *m, uint32_t now,
                          uint16_t time_limit_s, uint16_t score_limit)
{
    (void)now;
    m->time_limit_s = time_limit_s;
    m->score_limit = score_limit;
}

void mesh_core_state_changed(struct mesh_core *m, uint32_t now)
{
    if (m->phase != MESH_MATCH) {
        return;
    }
    /* Report it now, but no more often than every MESH_STATE_MIN_GAP_MS, and
     * once more a little later in case the first is lost. */
    uint32_t at = now;

    if (m->state_sent && !reached(now, m->last_state_tx + MESH_STATE_MIN_GAP_MS)) {
        at = m->last_state_tx + MESH_STATE_MIN_GAP_MS;
    }
    timer_set(m, MESH_T_STATE, at);
    /* The second copy waits until relays of the first are over. */
    timer_set(m, MESH_T_FOLLOW, at + MESH_RELAY_MIN_MS + relay_spread(m, now) +
                                MESH_STATE_FOLLOW_MS);
}

void mesh_core_local_hit(struct mesh_core *m, uint32_t now,
                         uint8_t shooter_id, uint8_t damage)
{
    if (m->phase != MESH_MATCH) {
        return;
    }
    m->hits++;
    m->last_shooter = shooter_id;
    m->last_damage = damage;
    mesh_core_state_changed(m, now);
}

void mesh_core_local_death(struct mesh_core *m, uint32_t now, uint8_t killer_id)
{
    if (m->phase != MESH_MATCH) {
        return;
    }
    /* Unknown killers share entry 0. */
    uint8_t k = (killer_id <= MESH_MAX_PID) ? killer_id : 0;

    if (m->deaths_by[k] < UINT8_MAX) {
        m->deaths_by[k]++;
    }
    mesh_core_state_changed(m, now);
    check_limits(m, now);
}

void mesh_core_send_raw(struct mesh_core *m, uint32_t now,
                        const uint8_t *data, uint16_t len)
{
    uint8_t f[MESH_FRAME_MAX];

    if (len == 0 || len > MESH_PAYLOAD_MAX) {
        return;
    }
    uint16_t n = frame_begin(m, f, MESH_RAW, 0);

    memcpy(&f[n], data, len);
    txq_put(m, now, false, f, (uint16_t)(n + len));
}

/* Kills by `pid`, as reported by the players they killed. Kills of teammates
 * don't score. */
static uint16_t kills_of(const struct mesh_core *m, uint8_t pid, uint8_t team,
                         const struct mesh_local_state *me)
{
    uint16_t kills = 0;

    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        const struct mesh_peer *p = &m->peers[i];

        if (p->used && p->player_id && p->player_id != pid && p->team_id != team) {
            kills += p->deaths_by[pid];
        }
    }
    if (me->player_id != pid && me->team_id != team) {
        kills += m->deaths_by[pid];
    }
    return kills;
}

/* ===== Score and result ===== */

uint16_t mesh_core_team_score(const struct mesh_core *m, uint8_t team)
{
    struct mesh_local_state me;
    uint32_t score = 0;

    m->plat->get_local_state(m->ctx, &me);
    if (me.player_id && me.team_id == team) {
        score += kills_of(m, me.player_id, team, &me);
    }
    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        const struct mesh_peer *p = &m->peers[i];

        if (p->used && p->player_id && p->player_id != me.player_id &&
            p->team_id == team && p->state_heard) {
            score += kills_of(m, p->player_id, team, &me);
        }
    }
    return score > UINT16_MAX ? UINT16_MAX : (uint16_t)score;
}

/* Teams in this match: from the roster on the host, plus whoever reported. */
static uint32_t teams_present(const struct mesh_core *m)
{
    struct mesh_local_state me;
    uint32_t mask = 0;

    m->plat->get_local_state(m->ctx, &me);
    if (me.team_id < 32) {
        mask |= 1u << me.team_id;
    }
    for (uint16_t pos = 0; pos + ROSTER_ENTRY_MIN <= m->roster.len;
         pos += ROSTER_ENTRY_MIN + m->roster.data[pos + 2 + MESH_ADDR_LEN]) {
        uint8_t team = m->roster.data[pos + 1];

        if (team < 32) {
            mask |= 1u << team;
        }
    }
    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        const struct mesh_peer *p = &m->peers[i];

        if (p->used && p->player_id && p->state_heard && p->team_id < 32) {
            mask |= 1u << p->team_id;
        }
    }
    return mask;
}

static uint8_t leader(const struct mesh_core *m)
{
    uint32_t mask = teams_present(m);
    int32_t best = -1;
    uint8_t team = MESH_NO_TEAM;

    for (uint8_t t = 0; t < 32; t++) {
        if (!(mask & (1u << t))) {
            continue;
        }
        int32_t s = mesh_core_team_score(m, t);

        if (s > best) {
            best = s;
            team = t;
        } else if (s == best) {
            team = MESH_NO_TEAM;    /* a tie for first is a draw */
        }
    }
    return team;
}

uint8_t mesh_core_leading_team(const struct mesh_core *m)
{
    return leader(m);
}

/* Host: end the match if a limit is reached. */
static void check_limits(struct mesh_core *m, uint32_t now)
{
    if (!m->is_host || m->phase != MESH_MATCH) {
        return;
    }
    if (m->score_limit > 0) {
        uint32_t mask = teams_present(m);

        for (uint8_t t = 0; t < 32; t++) {
            if ((mask & (1u << t)) && mesh_core_team_score(m, t) >= m->score_limit) {
                end_match(m, now, MESH_END_SCORE, MESH_TEAM_AUTO, true);
                return;
            }
        }
    }
    if (m->time_limit_s > 0 &&
        (uint32_t)(now - m->match_started) >= (uint32_t)m->time_limit_s * 1000u) {
        end_match(m, now, MESH_END_TIME, MESH_TEAM_AUTO, true);
    }
}

uint8_t mesh_core_peer_weapon(const struct mesh_core *m, uint8_t player_id)
{
    for (int i = 0; i < MESH_MAX_PEERS; i++) {
        const struct mesh_peer *p = &m->peers[i];

        if (p->used && p->state_heard && p->player_id == player_id) {
            return p->weapon;
        }
    }
    return MESH_WEAPON_UNKNOWN;
}

void mesh_core_resend_result(struct mesh_core *m)
{
    if (m->result_valid) {
        phone_emit(m, MESH_GAME_END, m->is_host ? m->my_pid : 0, m->result, 2);
    }
}

/* Another player's state. Compare it with what we knew, tell the phone what
 * changed, and keep the highest counters. */
static void on_state(struct mesh_core *m, struct mesh_peer *peer,
                     const uint8_t *p)
{
    uint8_t pid = p[S_PID];
    uint8_t team = p[S_TEAM];
    bool alive = (p[S_FLAGS] & S_FLAG_ALIVE) != 0;
    uint16_t hits = get_le16(&p[S_HITS]);
    uint8_t reported[MESH_MAX_PID + 1] = { 0 };
    struct mesh_local_state me;
    uint16_t deaths = 0;

    if (pid == 0 || pid > MESH_MAX_PID) {
        return;
    }
    m->plat->get_local_state(m->ctx, &me);
    if (pid == me.player_id) {
        return;     /* two guns with one ID: don't let it corrupt our score */
    }
    peer->player_id = pid;
    peer->team_id = team;
    peer->weapon = p[S_WEAPON];

    if ((int16_t)(hits - peer->hits) > 0) {
        uint8_t msg[5] = { p[S_SHOOTER], pid, p[S_DAMAGE], p[S_HEALTH], 0 };

        peer->hits = hits;
        phone_emit(m, MESH_HIT_EVENT, pid, msg, sizeof(msg));
    }

    for (uint8_t i = 0; i < p[S_NKILLERS]; i++) {
        uint8_t k = p[S_FIXED + 2 * i];
        uint8_t n = p[S_FIXED + 2 * i + 1];

        if (k > MESH_MAX_PID) {
            k = 0;
        }
        if (n > reported[k]) {
            reported[k] = n;
        }
    }
    for (uint8_t k = 0; k <= MESH_MAX_PID; k++) {
        uint16_t total = (uint16_t)(peer->deaths_base[k] + reported[k]);

        reported[k] = total > UINT8_MAX ? UINT8_MAX : (uint8_t)total;
        if (peer->deaths_by[k] > reported[k]) {
            reported[k] = peer->deaths_by[k];
        }
        deaths += reported[k];
    }

    /* The first report we hear can hold deaths from long ago, for example if
     * this gun restarted during the match. The phone may have counted those
     * already, so it gets them as totals in the state message below and not as
     * new deaths. A single death it is still lying dead from is safe to send:
     * the phone ignores a second death of a dead player. */
    bool catching_up = !peer->state_heard && deaths > 0 && !(deaths == 1 && !alive);

    peer->state_heard = true;
    for (uint8_t k = 0; k <= MESH_MAX_PID; k++) {
        while (peer->deaths_by[k] < reported[k]) {
            uint8_t msg[6] = { pid, k, 0, 0, 0, 0 };

            peer->deaths_by[k]++;
            if (k == me.player_id && team != me.team_id) {
                m->plat->kill_confirmed(m->ctx, pid);
            }
            if (catching_up) {
                peer->phone_dead = true;    /* clears a death the phone may still show */
                continue;
            }
            put_le16(deaths, &msg[4]);
            if (peer->phone_dead) {
                /* The respawn between two deaths was never heard. */
                phone_emit(m, MESH_PLAYER_RESPAWN, pid, &pid, 1);
            }
            phone_emit(m, MESH_PLAYER_DEATH, pid, msg, sizeof(msg));
            peer->phone_dead = true;
        }
    }
    if (alive && peer->phone_dead) {
        peer->phone_dead = false;
        phone_emit(m, MESH_PLAYER_RESPAWN, pid, &pid, 1);
    }

    /* pid team lat[4] lon[4] health ammo alive kills[2] deaths[2]. The phone
     * never gets an enemy's position. */
    uint8_t msg[17];

    msg[0] = pid;
    msg[1] = team;
    if (team == me.team_id) {
        memcpy(&msg[2], &p[S_LAT], 8);
    } else {
        memset(&msg[2], 0, 8);
    }
    msg[10] = p[S_HEALTH];
    msg[11] = p[S_AMMO];
    msg[12] = alive ? 1 : 0;
    put_le16(kills_of(m, pid, team, &me), &msg[13]);
    put_le16(deaths, &msg[15]);
    phone_emit(m, MESH_PLAYER_STATE, pid, msg, sizeof(msg));
}

/* ===== Receive ===== */

static bool payload_ok(uint8_t type, const uint8_t *p, uint16_t len)
{
    switch (type) {
    case MESH_LOBBY_ANNOUNCE:
        return len >= 3 && p[2] <= MESH_NAME_MAX && len == 3 + p[2];
    case MESH_LOBBY_JOIN:
        return len >= 1 && p[0] <= MESH_NAME_MAX && len == 1 + p[0];
    case MESH_LOBBY_STATE:
    case MESH_GAME_START:
        return len > MESH_FRAG_HDR;
    case MESH_PLAYER_STATE:
        return len >= S_FIXED && p[S_NKILLERS] <= MESH_MAX_PID + 1 &&
               len == S_FIXED + 2 * p[S_NKILLERS];
    case MESH_GAME_END:
        return len == 2;
    case MESH_RAW:
        return len >= 1;
    default:
        return false;
    }
}

void mesh_core_rx(struct mesh_core *m, uint32_t now,
                  const uint8_t *frame, uint16_t len)
{
    if (len < MESH_HDR_SIZE || len > MESH_FRAME_MAX ||
        get_le16(&frame[H_COMPANY]) != MESH_COMPANY_ID ||
        frame[H_KIND] != MESH_KIND || frame[H_VERSION] != MESH_VERSION) {
        m->stats.rx_foreign++;
        return;
    }

    uint8_t type = frame[H_TYPE];
    uint8_t ttl = frame[H_TTL];
    uint32_t game_id = get_le32(&frame[H_GAME]);
    const uint8_t *origin = &frame[H_ORIGIN];
    uint8_t boot_id = frame[H_BOOT];
    uint16_t seq = get_le16(&frame[H_SEQ]);
    const uint8_t *p = &frame[MESH_HDR_SIZE];
    uint16_t plen = (uint16_t)(len - MESH_HDR_SIZE);

    if (memcmp(origin, m->addr, MESH_ADDR_LEN) == 0) {
        return;     /* our own frame, relayed back */
    }
    if (ttl > MESH_DEFAULT_TTL || !payload_ok(type, p, plen)) {
        m->stats.rx_bad++;
        return;
    }

    /* Only our own game, plus lobby adverts while browsing and test frames. */
    bool mine = m->game_id != 0 && game_id == m->game_id;

    if (!mine && !(type == MESH_LOBBY_ANNOUNCE && m->phase == MESH_SCAN) &&
        type != MESH_RAW) {
        m->stats.rx_other_game++;
        return;
    }

    struct mesh_peer *peer = peer_get(m, origin, now);

    if (!check_restart(peer, boot_id, now)) {
        m->stats.rx_dup++;
        return;
    }
    peer->last_heard = now;
    if (seen_before(peer, boot_id, seq)) {
        m->stats.rx_dup++;
        txq_cancel_relay(m, origin, boot_id, seq);
        return;
    }
    m->stats.rx_ok++;

    if (mine && ttl > 0) {
        uint8_t copy[MESH_FRAME_MAX];

        uint32_t wait = MESH_RELAY_MIN_MS + rnd(m, relay_spread(m, now));

        /* Fragments arrive back to back: let the rest of the set through
         * before relaying this one over the top of it. */
        if ((type == MESH_LOBBY_STATE || type == MESH_GAME_START) && p[1] < p[2]) {
            uint32_t left = p[2] - 1u - p[1];

            wait += (left > MESH_FRAG_MAX ? MESH_FRAG_MAX : left) * MESH_FRAG_SLOT_MS;
        }
        memcpy(copy, frame, len);
        copy[H_TTL] = (uint8_t)(ttl - 1);
        txq_put(m, now + wait, true, copy, len);
    }

    switch (type) {
    case MESH_LOBBY_ANNOUNCE:
        if (m->phase == MESH_SCAN) {
            /* lobby_code[4] mode name_len name[] player_count */
            uint8_t msg[7 + MESH_NAME_MAX];

            put_le32(game_id, &msg[0]);
            msg[4] = p[0];
            msg[5] = p[2];
            memcpy(&msg[6], &p[3], p[2]);
            msg[6 + p[2]] = p[1];
            phone_emit(m, MESH_LOBBY_ANNOUNCE, 0, msg, (uint16_t)(7 + p[2]));
        }
        break;

    case MESH_LOBBY_JOIN:
        on_join(m, now, origin, p);
        break;

    case MESH_LOBBY_STATE:
        if (m->phase == MESH_JOINING || m->phase == MESH_JOINED) {
            uint16_t n = reasm_add(&m->rx_roster, origin, p, plen);

            if (n) {
                on_roster(m, m->rx_roster.data, n);
            }
        }
        break;

    case MESH_GAME_START:
        /* Needs a player ID first; the host repeats the config, so a gun
         * still waiting for the roster starts on a later copy. */
        if (m->phase == MESH_JOINED) {
            uint16_t n = reasm_add(&m->rx_cfg, origin, p, plen);

            if (n) {
                m->phase = MESH_MATCH;
                match_reset(m);
                timer_set(m, MESH_T_STATE, now + rnd(m, 1000));
                m->plat->game_start(m->ctx, m->rx_cfg.data, n);
                phone_emit(m, MESH_GAME_START, 0, m->rx_cfg.data, n);
            }
        }
        break;

    case MESH_PLAYER_STATE:
        if (m->phase == MESH_MATCH) {
            on_state(m, peer, p);
            check_limits(m, now);
        } else if (m->phase == MESH_ENDED &&
                   reached(now, m->last_end_reply + 2000)) {
            /* Someone missed the end of the match. */
            m->last_end_reply = now;
            send_end(m, now);
        }
        break;

    case MESH_GAME_END:
        if (m->phase == MESH_MATCH && !m->is_host) {
            m->plat->game_end(m->ctx, p[0], p[1]);
            phone_emit(m, MESH_GAME_END, 0, p, 2);
            session_reset(m);
            keep_result(m, p[0], p[1]);
        }
        break;

    case MESH_RAW:
        m->plat->to_phone(m->ctx, p, plen);
        break;
    }
}

/* ===== Timers and transmit ===== */

static void run_timers(struct mesh_core *m, uint32_t now)
{
    if (timer_due(m, MESH_T_ANNOUNCE, now)) {
        send_announce(m, now);
        timer_set(m, MESH_T_ANNOUNCE, now + MESH_ANNOUNCE_MS + rnd(m, 200));
    }
    if (timer_due(m, MESH_T_ROSTER, now)) {
        send_blob(m, now, MESH_LOBBY_STATE, &m->roster);
        if (m->phase == MESH_HOST) {
            timer_set(m, MESH_T_ROSTER, now + MESH_ROSTER_MS + rnd(m, 300));
        } else {
            timer_off(m, MESH_T_ROSTER);    /* in a match: only when asked */
        }
    }
    if (timer_due(m, MESH_T_JOIN, now)) {
        send_join(m, now);
        timer_set(m, MESH_T_JOIN, now + MESH_JOIN_MS + rnd(m, 300));
    }
    if (timer_due(m, MESH_T_CFG, now)) {
        send_blob(m, now, MESH_GAME_START, &m->cfg);
        if (m->cfg_sends < MESH_CFG_FAST_COUNT) {
            m->cfg_sends++;
            timer_set(m, MESH_T_CFG, now + MESH_CFG_FAST_MS + rnd(m, 200));
        } else {
            timer_set(m, MESH_T_CFG, now + MESH_CFG_SLOW_MS + rnd(m, 1000));
        }
    }
    if (timer_due(m, MESH_T_STATE, now)) {
        send_state(m, now);
        timer_set(m, MESH_T_STATE, now + MESH_STATE_MS + rnd(m, 1000));
    }
    if (timer_due(m, MESH_T_FOLLOW, now)) {
        send_state(m, now);
        timer_off(m, MESH_T_FOLLOW);
    }
    if (timer_due(m, MESH_T_CLOCK, now)) {
        timer_set(m, MESH_T_CLOCK, now + MESH_CLOCK_MS);
        check_limits(m, now);
    }
    if (timer_due(m, MESH_T_END, now)) {
        if (m->end_left > 0) {
            m->end_left--;
            send_end(m, now);
            timer_set(m, MESH_T_END, m->end_left ? now + MESH_END_REPEAT_MS
                                                 : m->ended_at + MESH_END_LINGER_MS);
        } else {
            session_reset(m);
        }
    }
}

bool mesh_core_poll(struct mesh_core *m, uint32_t now, uint8_t *out, uint16_t *len)
{
    run_timers(m, now);
    return txq_pop(m, now, out, len);
}

uint32_t mesh_core_next_wakeup(const struct mesh_core *m, uint32_t now)
{
    uint32_t best = UINT32_MAX;

    for (int t = 0; t < MESH_T_COUNT; t++) {
        if (m->timers[t].on) {
            uint32_t wait = reached(now, m->timers[t].at) ? 0 : m->timers[t].at - now;

            if (wait < best) {
                best = wait;
            }
        }
    }
    for (int i = 0; i < MESH_TXQ_SIZE; i++) {
        if (m->txq[i].used) {
            uint32_t wait = reached(now, m->txq[i].due) ? 0 : m->txq[i].due - now;

            if (wait < best) {
                best = wait;
            }
        }
    }
    return best;
}
