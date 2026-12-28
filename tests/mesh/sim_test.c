/* Laptop tests for the mesh core: many simulated guns on one simulated radio
 * channel. Run with `make -C tests/mesh`.
 *
 * The radio model is deliberately harsh and simple: one channel, a gun can't
 * hear while it transmits, two overlapping transmissions both fail at any gun
 * that hears both, plus a random loss rate. Real Coded PHY advertising spreads
 * over several channels, so read the numbers as a comparison, not a forecast.
 *
 * A gun can also be made to listen only part of the time, because its scanner
 * shares the radio with the search for a vest.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mesh_core.h"

#define MAX_NODES   16
#define TX_GAP_MS   10      /* same pause the gun leaves between frames */

struct roster_entry {
    uint8_t pid;
    uint8_t team;
    char    name[MESH_NAME_MAX + 1];
};

struct node {
    struct mesh_core core;
    int     index;
    uint8_t addr[MESH_ADDR_LEN];
    struct mesh_local_state st;
    uint32_t respawn_at;

    /* Radio */
    bool     txing;
    uint32_t tx_start;
    uint32_t tx_end;
    uint32_t next_tx_ok;
    uint8_t  tx_frame[MESH_FRAME_MAX];
    uint16_t tx_len;
    bool     tx_corrupt_at[MAX_NODES];

    /* The phone behind a host gun owns the roster, like GameManager does. */
    struct roster_entry roster[MESH_ROSTER_MAX];
    int     roster_count;

    /* What the gun was told. */
    int     assigned;
    int     started;
    uint8_t cfg[MESH_BLOB_MAX];
    uint16_t cfg_len;
    int     ended;
    uint8_t end_reason;
    uint8_t end_team;
    int     kills_confirmed;

    /* What the phone was told, scored the way GameManager scores it. */
    int     ph_announces;
    uint32_t ph_last_lobby;
    int     ph_rosters;
    int     ph_roster_players;
    int     ph_starts;
    int     ph_hits;
    int     ph_ends;
    uint8_t ph_end_reason;
    uint8_t ph_end_team;
    int     ph_raw;
    uint8_t ph_last_hit[5];
    uint8_t ph_team[MESH_MAX_PID + 1];
    bool    ph_dead[MESH_MAX_PID + 1];
    int     ph_kills[MESH_MAX_PID + 1];
    int     ph_deaths[MESH_MAX_PID + 1];
};

static struct node nodes[MAX_NODES];
static int n_nodes;
static bool link_up[MAX_NODES][MAX_NODES];
static uint32_t now_ms;
static double loss_rate;
#define LISTEN_CYCLE_MS 100     /* same as the scan interval in emitter/src/mesh.c */
static uint32_t listen_pct = 100;
static uint32_t listen_phase[MAX_NODES];
static uint32_t rng_state;
static int failures;

/* Channel accounting */
static uint32_t busy_ms;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("    FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static double rng_unit(void)
{
    return (rng() & 0xFFFFFF) / (double)0x1000000;
}

/* ===== Platform callbacks ===== */

static uint32_t plat_rand(void *ctx)
{
    (void)ctx;
    return rng();
}

static void plat_local(void *ctx, struct mesh_local_state *out)
{
    *out = ((struct node *)ctx)->st;
}

static void host_phone_send_roster(struct node *n)
{
    uint8_t buf[4 + MESH_ROSTER_MAX * (3 + MESH_NAME_MAX)];
    uint16_t len = 4;

    memset(buf, 0, 4);
    for (int i = 0; i < n->roster_count; i++) {
        size_t name_len = strlen(n->roster[i].name);

        buf[len++] = n->roster[i].pid;
        buf[len++] = n->roster[i].team;
        buf[len++] = (uint8_t)name_len;
        memcpy(&buf[len], n->roster[i].name, name_len);
        len += (uint16_t)name_len;
        n->ph_team[n->roster[i].pid] = n->roster[i].team;
    }
    mesh_core_lobby_roster(&n->core, now_ms, buf, len);
}

static void phone_credit_kill(struct node *n, uint8_t killer, uint8_t victim)
{
    if (killer >= 1 && killer <= MESH_MAX_PID && n->ph_team[killer] != n->ph_team[victim]) {
        n->ph_kills[killer]++;
    }
}

static void plat_to_phone(void *ctx, const uint8_t *msg, uint16_t len)
{
    struct node *n = ctx;

    if (len < MESH_PHONE_HDR_SIZE || msg[5] != len - MESH_PHONE_HDR_SIZE) {
        n->ph_raw++;    /* RAW test frames have no phone header */
        return;
    }
    const uint8_t *p = &msg[MESH_PHONE_HDR_SIZE];
    uint16_t plen = msg[5];

    switch (msg[0]) {
    case MESH_LOBBY_ANNOUNCE:
        n->ph_announces++;
        n->ph_last_lobby = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        break;
    case MESH_LOBBY_JOIN: {
        uint8_t pid = p[4];
        bool known = false;

        for (int i = 0; i < n->roster_count; i++) {
            known |= n->roster[i].pid == pid;
        }
        if (!known && n->roster_count < MESH_ROSTER_MAX) {
            struct roster_entry *e = &n->roster[n->roster_count];

            e->pid = pid;
            e->team = (uint8_t)(n->roster_count % 2);
            memcpy(e->name, &p[6], p[5]);
            e->name[p[5]] = '\0';
            n->roster_count++;
            host_phone_send_roster(n);
        }
        break;
    }
    case MESH_LOBBY_STATE: {
        uint16_t pos = 4;

        n->ph_rosters++;
        n->ph_roster_players = 0;
        while (pos + 3 <= plen) {
            n->ph_team[p[pos]] = p[pos + 1];
            pos += 3 + p[pos + 2];
            n->ph_roster_players++;
        }
        break;
    }
    case MESH_GAME_START:
        n->ph_starts++;
        break;
    case MESH_HIT_EVENT:
        n->ph_hits++;
        memcpy(n->ph_last_hit, p, 5);
        break;
    case MESH_PLAYER_DEATH:
        if (!n->ph_dead[p[0]]) {
            n->ph_dead[p[0]] = true;
            n->ph_deaths[p[0]]++;
            phone_credit_kill(n, p[1], p[0]);
        }
        break;
    case MESH_PLAYER_RESPAWN:
        n->ph_dead[p[0]] = false;
        break;
    case MESH_PLAYER_STATE: {
        int kills = p[13] | (p[14] << 8);
        int deaths = p[15] | (p[16] << 8);

        if (kills > n->ph_kills[p[0]]) {
            n->ph_kills[p[0]] = kills;
        }
        if (deaths > n->ph_deaths[p[0]]) {
            n->ph_deaths[p[0]] = deaths;
        }
        break;
    }
    case MESH_GAME_END:
        n->ph_ends++;
        n->ph_end_reason = p[0];
        n->ph_end_team = p[1];
        break;
    }
}

static void plat_assigned(void *ctx, uint8_t pid, uint8_t team)
{
    struct node *n = ctx;

    n->assigned++;
    n->st.player_id = pid;
    n->st.team_id = team;
}

static void plat_start(void *ctx, const uint8_t *cfg, uint16_t len)
{
    struct node *n = ctx;

    n->started++;
    memcpy(n->cfg, cfg, len);
    n->cfg_len = len;
    n->st.alive = 1;
    n->st.health = 100;
}

static void plat_end(void *ctx, uint8_t reason, uint8_t team)
{
    struct node *n = ctx;

    n->ended++;
    n->end_reason = reason;
    n->end_team = team;
    n->st.alive = 0;
}

static void plat_kill(void *ctx, uint8_t victim)
{
    (void)victim;
    ((struct node *)ctx)->kills_confirmed++;
}

static const struct mesh_platform platform = {
    .rand32 = plat_rand,
    .get_local_state = plat_local,
    .to_phone = plat_to_phone,
    .player_assigned = plat_assigned,
    .game_start = plat_start,
    .game_end = plat_end,
    .kill_confirmed = plat_kill,
};

/* ===== Simulated radio ===== */

/* A frame counts as heard if the gun was listening when it began. */
static bool listening(int node, uint32_t at)
{
    return (at + listen_phase[node]) % LISTEN_CYCLE_MS < listen_pct;
}

static void node_boot(struct node *n, uint8_t boot_id)
{
    int index = n->index;

    memset(n, 0, sizeof(*n));
    n->index = index;
    n->addr[0] = (uint8_t)(0x10 + index);
    n->addr[1] = 0xA5;
    n->addr[5] = 0xC0;
    mesh_core_init(&n->core, &platform, n, n->addr, boot_id);
}

/* The gun loses everything; the phone app next to it keeps running. */
static void gun_restart(struct node *n)
{
    static struct node before;
    uint8_t boot_id = (uint8_t)(n->core.boot_id + 1);

    before = *n;
    node_boot(n, boot_id);
    memcpy(n->ph_team, before.ph_team, sizeof(n->ph_team));
    memcpy(n->ph_dead, before.ph_dead, sizeof(n->ph_dead));
    memcpy(n->ph_kills, before.ph_kills, sizeof(n->ph_kills));
    memcpy(n->ph_deaths, before.ph_deaths, sizeof(n->ph_deaths));
}

static void sim_reset(int count, uint32_t seed, double loss)
{
    n_nodes = count;
    now_ms = 1000;
    loss_rate = loss;
    rng_state = seed ? seed : 1;
    busy_ms = 0;
    for (int i = 0; i < count; i++) {
        nodes[i].index = i;
        node_boot(&nodes[i], (uint8_t)rng());
        listen_phase[i] = (uint32_t)i * 37 % LISTEN_CYCLE_MS;
        for (int j = 0; j < count; j++) {
            link_up[i][j] = (i != j);
        }
    }
}

static uint32_t airtime_ms(uint16_t len)
{
    /* Three primary-channel packets plus the data packet at 125 kbit/s. */
    return 5 + (len * 64u + 999) / 1000;
}

static void sim_step(void)
{
    bool any_tx = false;

    /* Deliver transmissions that finish now. */
    for (int i = 0; i < n_nodes; i++) {
        struct node *s = &nodes[i];

        if (!s->txing || s->tx_end != now_ms) {
            continue;
        }
        s->txing = false;
        s->next_tx_ok = now_ms + TX_GAP_MS;

        for (int j = 0; j < n_nodes; j++) {
            if (j == i || !link_up[i][j] || s->tx_corrupt_at[j] ||
                !listening(j, s->tx_start) || rng_unit() < loss_rate) {
                continue;
            }
            mesh_core_rx(&nodes[j].core, now_ms, s->tx_frame, s->tx_len);
        }
    }

    /* Let idle guns start their next frame. */
    for (int i = 0; i < n_nodes; i++) {
        struct node *s = &nodes[i];

        if (s->txing || (int32_t)(now_ms - s->next_tx_ok) < 0) {
            continue;
        }
        if (!mesh_core_poll(&s->core, now_ms, s->tx_frame, &s->tx_len)) {
            continue;
        }
        s->txing = true;
        s->tx_start = now_ms;
        s->tx_end = now_ms + airtime_ms(s->tx_len);
        memset(s->tx_corrupt_at, 0, sizeof(s->tx_corrupt_at));

        for (int k = 0; k < n_nodes; k++) {
            struct node *o = &nodes[k];

            if (k == i || !o->txing) {
                continue;
            }
            /* Neither transmitter hears the other. */
            s->tx_corrupt_at[k] = true;
            o->tx_corrupt_at[i] = true;
            /* Anyone who hears both loses both. */
            for (int j = 0; j < n_nodes; j++) {
                if (link_up[i][j] && link_up[k][j]) {
                    s->tx_corrupt_at[j] = true;
                    o->tx_corrupt_at[j] = true;
                }
            }
        }
    }

    for (int i = 0; i < n_nodes; i++) {
        any_tx |= nodes[i].txing;
    }
    if (any_tx) {
        busy_ms++;
    }
    now_ms++;
}

static void sim_run(uint32_t ms)
{
    while (ms--) {
        sim_step();
    }
}

/* ===== Scenario helpers ===== */

#define LOBBY_CODE 4321

static void host_lobby(struct node *h, const char *name)
{
    h->st.player_id = 1;
    h->st.team_id = 0;
    h->roster_count = 1;
    h->roster[0].pid = 1;
    h->roster[0].team = 0;
    strcpy(h->roster[0].name, name);
    h->ph_team[1] = 0;
    mesh_core_lobby_host(&h->core, now_ms, LOBBY_CODE, 0, 1, name);
}

static uint16_t make_cfg(uint8_t *cfg, uint16_t len)
{
    for (uint16_t i = 0; i < len; i++) {
        cfg[i] = (uint8_t)(i * 7 + 3);
    }
    return len;
}

static void host_start(struct node *h, uint16_t cfg_len)
{
    uint8_t cfg[MESH_BLOB_MAX];

    make_cfg(cfg, cfg_len);
    h->st.alive = 1;
    h->st.health = 100;
    mesh_core_match_start(&h->core, now_ms, cfg, cfg_len);
}

/* Host on node 0, everyone else joins, then the match starts. */
static void form_match(uint16_t cfg_len, uint32_t lobby_ms, uint32_t start_ms)
{
    char name[MESH_NAME_MAX + 1];

    host_lobby(&nodes[0], "HostPlayer");
    for (int i = 1; i < n_nodes; i++) {
        snprintf(name, sizeof(name), "Player%02d", i);
        mesh_core_lobby_join(&nodes[i].core, now_ms, LOBBY_CODE, name);
    }
    sim_run(lobby_ms);
    host_start(&nodes[0], cfg_len);
    sim_run(start_ms);
}

static void hit(struct node *victim, uint8_t shooter, uint8_t damage)
{
    if (!victim->st.alive) {
        return;
    }
    if (damage >= victim->st.health) {
        victim->st.health = 0;
        victim->st.alive = 0;
        mesh_core_local_hit(&victim->core, now_ms, shooter, damage);
        mesh_core_local_death(&victim->core, now_ms, shooter);
        /* The player's own phone hears it from the gun directly. */
        victim->ph_deaths[victim->st.player_id]++;
        phone_credit_kill(victim, shooter, victim->st.player_id);
    } else {
        victim->st.health -= damage;
        mesh_core_local_hit(&victim->core, now_ms, shooter, damage);
    }
}

static void respawn(struct node *n)
{
    n->st.alive = 1;
    n->st.health = 100;
    mesh_core_state_changed(&n->core, now_ms);
}

/* ===== Tests ===== */

static void test_two_guns(void)
{
    printf("two guns: join, start, hit, kill, respawn, end\n");
    sim_reset(2, 11, 0.0);
    struct node *host = &nodes[0];
    struct node *join = &nodes[1];

    host_lobby(host, "Ada");
    mesh_core_lobby_scan(&join->core);
    sim_run(2500);
    CHECK(join->ph_announces >= 2);
    CHECK(join->ph_last_lobby == LOBBY_CODE);

    mesh_core_lobby_join(&join->core, now_ms, LOBBY_CODE, "Grace");
    sim_run(1500);
    CHECK(host->roster_count == 2);
    CHECK(join->assigned == 1);
    CHECK(join->st.player_id == 2);         /* not the host's ID 1 */
    CHECK(join->core.phase == MESH_JOINED);
    CHECK(join->ph_rosters >= 1);
    CHECK(join->ph_roster_players == 2);

    host_start(host, 60);
    sim_run(1500);
    CHECK(join->started == 1);
    CHECK(join->ph_starts == 1);
    uint8_t want[60];

    make_cfg(want, 60);
    CHECK(join->cfg_len == 60 && memcmp(join->cfg, want, 60) == 0);

    /* A lasting match must not start a second time on the repeated config. */
    sim_run(25000);
    CHECK(join->started == 1);

    hit(join, 1, 25);
    sim_run(600);
    CHECK(host->ph_hits == 1);
    CHECK(host->ph_last_hit[0] == 1 && host->ph_last_hit[1] == 2 &&
          host->ph_last_hit[2] == 25 && host->ph_last_hit[3] == 75);

    hit(join, 1, 100);
    sim_run(600);
    CHECK(host->ph_deaths[2] == 1);
    CHECK(host->ph_kills[1] == 1);
    CHECK(host->kills_confirmed == 1);
    CHECK(host->ph_dead[2]);

    respawn(join);
    sim_run(600);
    CHECK(!host->ph_dead[2]);

    mesh_core_match_end(&host->core, now_ms, 2, 0xFF);
    sim_run(1000);
    CHECK(join->ended == 1);
    CHECK(join->ph_ends == 1);
    CHECK(join->core.phase == MESH_IDLE);
}

static void test_strangers(void)
{
    printf("another game nearby can't start or disturb ours\n");
    sim_reset(4, 22, 0.0);
    struct node *host = &nodes[0], *join = &nodes[1];
    struct node *other = &nodes[2], *idle = &nodes[3];

    host_lobby(host, "Ada");
    mesh_core_lobby_join(&join->core, now_ms, LOBBY_CODE, "Grace");
    sim_run(1500);
    CHECK(join->core.phase == MESH_JOINED);

    other->st.player_id = 1;
    mesh_core_lobby_host(&other->core, now_ms, 9999, 0, 1, "Mallory");
    sim_run(1200);
    host_start(other, 50);
    sim_run(5000);
    CHECK(join->started == 0);
    CHECK(idle->started == 0);
    CHECK(join->core.phase == MESH_JOINED);
    CHECK(join->core.stats.rx_other_game > 0);
    CHECK(other->roster_count <= 1);        /* nobody leaked into its roster */
}

static void test_fragments(void)
{
    printf("12 players, 240-byte config, 25%% loss: everyone still starts\n");
    sim_reset(12, 33, 0.25);
    form_match(240, 15000, 15000);

    uint8_t want[240];
    int started = 0;

    make_cfg(want, 240);
    for (int i = 1; i < n_nodes; i++) {
        started += nodes[i].started;
        CHECK(nodes[i].started == 1);
        CHECK(nodes[i].cfg_len == 240 && memcmp(nodes[i].cfg, want, 240) == 0);
        CHECK(nodes[i].ph_roster_players >= 2);
    }
    CHECK(nodes[0].roster_count == 12);
    /* Every joiner got its own ID. */
    uint32_t seen = 0;

    for (int i = 0; i < n_nodes; i++) {
        seen |= 1u << nodes[i].st.player_id;
    }
    CHECK(seen == 0x1FFE);
    printf("    %d of 11 joiners started\n", started);
}

static void test_line_relay(void)
{
    printf("three guns in a line: the far one plays through the middle one\n");
    sim_reset(3, 44, 0.0);
    link_up[0][2] = link_up[2][0] = false;
    struct node *host = &nodes[0], *mid = &nodes[1], *far = &nodes[2];

    host_lobby(host, "Ada");
    mesh_core_lobby_join(&mid->core, now_ms, LOBBY_CODE, "Mid");
    sim_run(2000);
    CHECK(mid->core.phase == MESH_JOINED);

    mesh_core_lobby_scan(&far->core);
    sim_run(3000);
    CHECK(far->ph_announces >= 1);          /* relayed by the middle gun */

    mesh_core_lobby_join(&far->core, now_ms, LOBBY_CODE, "Far");
    sim_run(4000);
    CHECK(far->core.phase == MESH_JOINED);
    CHECK(host->roster_count == 3);

    host_start(host, 80);
    sim_run(4000);
    CHECK(far->started == 1);

    /* Roster order puts the middle gun on the other team, as player 2. */
    hit(far, 2, 100);
    sim_run(1500);
    CHECK(mid->kills_confirmed == 1);
    CHECK(host->ph_deaths[3] == 1);         /* heard only through the relay */
    CHECK(host->ph_kills[2] == 1);
    CHECK(mid->core.stats.tx_relay > 0);
}

static void test_reboot(void)
{
    printf("a gun that restarts is heard again at once\n");
    sim_reset(2, 55, 0.0);
    struct node *host = &nodes[0], *join = &nodes[1];

    host_lobby(host, "Ada");
    mesh_core_lobby_join(&join->core, now_ms, LOBBY_CODE, "Grace");
    sim_run(1500);
    CHECK(join->st.player_id == 2);

    /* Sequence numbers restart at 0; only the boot ID differs. */
    node_boot(join, (uint8_t)(join->core.boot_id + 1));
    mesh_core_lobby_join(&join->core, now_ms, LOBBY_CODE, "Grace");
    sim_run(1500);
    CHECK(join->core.phase == MESH_JOINED);
    CHECK(join->st.player_id == 2);         /* same address, same slot */
    CHECK(host->roster_count == 2);
}

/* Kills must keep counting, once each, when either gun restarts mid-match. */
static void test_restart_in_match(void)
{
    printf("kills keep counting when a gun restarts during a match\n");
    sim_reset(3, 77, 0.0);
    struct node *host = &nodes[0], *victim, *watcher;
    uint8_t old_frame[MESH_FRAME_MAX];
    uint16_t old_len = 0;

    form_match(60, 4000, 2000);
    /* Teams alternate in the order the guns joined, so one is an enemy. */
    victim = nodes[1].st.team_id != host->st.team_id ? &nodes[1] : &nodes[2];
    watcher = victim == &nodes[1] ? &nodes[2] : &nodes[1];
    uint8_t shooter = host->st.player_id;
    uint8_t vid = victim->st.player_id;

    CHECK(victim->st.team_id != host->st.team_id);
    for (int i = 0; i < 3; i++) {
        hit(victim, shooter, 100);
        sim_run(3000);
        respawn(victim);
        sim_run(3000);
    }
    CHECK(host->kills_confirmed == 3);

    /* Keep one frame from before the restart, as a slow relay would. */
    mesh_core_state_changed(&victim->core, now_ms);
    CHECK(mesh_core_poll(&victim->core, now_ms, old_frame, &old_len));

    /* The victim's gun restarts and rejoins: its own counters are 0 again. */
    gun_restart(victim);
    mesh_core_lobby_join(&victim->core, now_ms, LOBBY_CODE, "Player01");
    sim_run(1500);
    mesh_core_rx(&host->core, now_ms, old_frame, old_len);
    sim_run(12000);
    CHECK(victim->core.phase == MESH_MATCH);
    CHECK(victim->st.player_id == vid);
    CHECK(host->kills_confirmed == 3);
    for (int i = 0; i < 2; i++) {
        hit(victim, shooter, 100);
        sim_run(3000);
        respawn(victim);
        sim_run(3000);
    }
    CHECK(host->kills_confirmed == 5);
    CHECK(host->ph_kills[shooter] == 5);
    CHECK(host->ph_deaths[vid] == 5);
    CHECK(watcher->ph_kills[shooter] == 5);

    /* A gun that only watched restarts: its phone must not count twice. */
    gun_restart(watcher);
    mesh_core_lobby_join(&watcher->core, now_ms, LOBBY_CODE, "Player02");
    sim_run(15000);
    CHECK(watcher->core.phase == MESH_MATCH);
    CHECK(watcher->ph_kills[shooter] == 5);
    CHECK(watcher->ph_deaths[vid] == 5);
    hit(victim, shooter, 100);
    sim_run(3000);
    CHECK(watcher->ph_kills[shooter] == 6);
    CHECK(watcher->ph_deaths[vid] == 6);
    CHECK(host->ph_kills[shooter] == 6);
}

/* The same for the shooter: its gun must learn its old kills again. */
static void test_shooter_restart(void)
{
    printf("a shooter's gun that restarts gets its kills back\n");
    sim_reset(3, 78, 0.0);
    struct node *shooter = &nodes[1], *victim = &nodes[2];

    form_match(60, 4000, 2000);
    CHECK(shooter->st.team_id != victim->st.team_id);
    uint8_t sid = shooter->st.player_id;

    for (int i = 0; i < 3; i++) {
        hit(victim, sid, 100);
        sim_run(3000);
        respawn(victim);
        sim_run(3000);
    }
    CHECK(shooter->kills_confirmed == 3);
    gun_restart(shooter);
    mesh_core_lobby_join(&shooter->core, now_ms, LOBBY_CODE, "Player01");
    sim_run(15000);
    CHECK(shooter->kills_confirmed == 3);
    CHECK(shooter->ph_kills[sid] == 3);
    hit(victim, sid, 100);
    sim_run(3000);
    CHECK(shooter->kills_confirmed == 4);
    CHECK(shooter->ph_kills[sid] == 4);
}

static void test_duplicates(void)
{
    printf("a frame heard twice is handled once\n");
    sim_reset(2, 66, 0.0);
    struct node *host = &nodes[0], *join = &nodes[1];
    uint8_t frame[MESH_FRAME_MAX];
    uint16_t len;

    host_lobby(host, "Ada");
    mesh_core_lobby_scan(&join->core);
    CHECK(mesh_core_poll(&host->core, now_ms, frame, &len));
    mesh_core_rx(&join->core, now_ms, frame, len);
    mesh_core_rx(&join->core, now_ms, frame, len);
    mesh_core_rx(&join->core, now_ms, frame, len);
    CHECK(join->ph_announces == 1);
    CHECK(join->core.stats.rx_dup == 2);

    /* Its own frame coming back is ignored too. */
    mesh_core_rx(&host->core, now_ms, frame, len);
    CHECK(host->core.stats.rx_ok == 0);
}

static void test_late_end(void)
{
    printf("a gun that missed the end is told when it next reports\n");
    sim_reset(2, 77, 0.0);
    struct node *host = &nodes[0], *join = &nodes[1];

    form_match(60, 2000, 2000);
    CHECK(join->started == 1);

    link_up[0][1] = link_up[1][0] = false;
    mesh_core_match_end(&host->core, now_ms, 0, 1);
    sim_run(5000);
    CHECK(join->ended == 0);

    link_up[0][1] = link_up[1][0] = true;
    sim_run(6000);
    CHECK(join->ended == 1);
}

static void test_weapon(void)
{
    printf("guns learn each other's weapon from the player state\n");
    sim_reset(3, 31, 0.0);
    form_match(60, 2000, 500);
    struct node *host = &nodes[0];

    CHECK(mesh_core_peer_weapon(&host->core, 2) == MESH_WEAPON_UNKNOWN ||
          mesh_core_peer_weapon(&host->core, 2) == 0);
    nodes[1].st.weapon = 2;
    mesh_core_state_changed(&nodes[1].core, now_ms);
    sim_run(1000);
    CHECK(mesh_core_peer_weapon(&host->core, nodes[1].st.player_id) == 2);
    CHECK(mesh_core_peer_weapon(&host->core, nodes[2].st.player_id) == 0);
    CHECK(mesh_core_peer_weapon(&host->core, 9) == MESH_WEAPON_UNKNOWN);
}

/* Node 0 hosts. Teams alternate by join order: pids 1 and 3 are team 0. */
static struct node *by_pid(uint8_t pid)
{
    for (int i = 0; i < n_nodes; i++) {
        if (nodes[i].st.player_id == pid) {
            return &nodes[i];
        }
    }
    return NULL;
}

static int count_ends(uint8_t reason, uint8_t team)
{
    int ok = 0;

    for (int i = 0; i < n_nodes; i++) {
        ok += nodes[i].ended == 1 && nodes[i].end_reason == reason &&
              nodes[i].end_team == team && nodes[i].ph_ends >= 1 &&
              nodes[i].ph_end_reason == reason && nodes[i].ph_end_team == team;
    }
    return ok;
}

static void test_host_ends_match(void)
{
    printf("the host's gun ends the match at the score or time limit\n");

    /* Score limit 3, at 10% loss. */
    sim_reset(4, 41, 0.10);
    form_match(60, 4000, 2000);
    struct node *host = &nodes[0];
    uint8_t team_of_host = host->st.team_id;
    uint8_t victims[2], shooters[2];
    int nv = 0, ns = 0;

    for (int i = 0; i < n_nodes; i++) {
        if (nodes[i].st.team_id == team_of_host && ns < 2) shooters[ns++] = nodes[i].st.player_id;
        if (nodes[i].st.team_id != team_of_host && nv < 2) victims[nv++] = nodes[i].st.player_id;
    }
    CHECK(ns == 2 && nv == 2);
    mesh_core_set_limits(&host->core, now_ms, 0, 3);
    for (int k = 0; k < 3; k++) {
        struct node *v = by_pid(victims[k % 2]);

        CHECK(host->ended == 0);
        hit(v, shooters[k % 2], 100);
        sim_run(4000);
        respawn(v);
        sim_run(1000);
    }
    sim_run(4000);
    printf("    score limit: %d of 4 guns and phones got the result\n",
           count_ends(MESH_END_SCORE, team_of_host));
    CHECK(count_ends(MESH_END_SCORE, team_of_host) == 4);
    CHECK(host->core.phase == MESH_ENDED);

    /* A phone that was away gets the result again. */
    int before = nodes[2].ph_ends;
    mesh_core_resend_result(&nodes[2].core);
    CHECK(nodes[2].ph_ends == before + 1 && nodes[2].ph_end_team == team_of_host);

    /* Time limit, one kill for the other team. */
    sim_reset(4, 42, 0.0);
    form_match(60, 4000, 2000);
    host = &nodes[0];
    team_of_host = host->st.team_id;
    mesh_core_set_limits(&host->core, now_ms, 30, 0);
    hit(host, by_pid(2)->st.team_id != team_of_host ? 2 : 3, 100);
    sim_run(20000);
    CHECK(host->ended == 0);
    sim_run(15000);
    uint8_t other = (uint8_t)(team_of_host ^ 1);
    printf("    time limit: %d of 4 guns and phones got the result\n",
           count_ends(MESH_END_TIME, other));
    CHECK(count_ends(MESH_END_TIME, other) == 4);

    /* Time limit with no kills: a draw. */
    sim_reset(3, 43, 0.0);
    form_match(60, 4000, 2000);
    mesh_core_set_limits(&nodes[0].core, now_ms, 10, 5);
    sim_run(12000);
    CHECK(count_ends(MESH_END_TIME, MESH_NO_TEAM) == 3);

    /* The host's phone ends it: the gun works out the winner for everyone. */
    sim_reset(3, 44, 0.0);
    form_match(60, 4000, 2000);
    host = &nodes[0];
    struct node *enemy = NULL;
    for (int i = 1; i < n_nodes; i++) {
        if (nodes[i].st.team_id != host->st.team_id) enemy = &nodes[i];
    }
    CHECK(enemy != NULL);
    if (enemy) {
        hit(enemy, host->st.player_id, 100);
        sim_run(4000);
    }
    mesh_core_match_end(&host->core, now_ms, MESH_END_MANUAL, MESH_TEAM_AUTO);
    sim_run(4000);
    CHECK(host->ended == 0);    /* its own phone ended it */
    for (int i = 1; i < n_nodes; i++) {
        CHECK(nodes[i].ended == 1 && nodes[i].end_team == host->st.team_id &&
              nodes[i].ph_end_team == host->st.team_id);
    }
    CHECK(host->ph_ends == 1 && host->ph_end_team == host->st.team_id);
}

static void test_malformed(void)
{
    printf("garbage and cut-off frames are dropped\n");
    sim_reset(2, 88, 0.0);
    struct node *host = &nodes[0], *join = &nodes[1];
    uint8_t frame[MESH_FRAME_MAX];
    uint16_t len = 0;

    form_match(60, 2000, 2000);
    hit(join, 1, 100);
    /* Collect real frames from the joiner, then feed the host damaged copies. */
    for (int round = 0; round < 4000; round++) {
        if (mesh_core_poll(&join->core, now_ms, frame, &len)) {
            for (uint16_t cut = 0; cut < len; cut++) {
                mesh_core_rx(&host->core, now_ms, frame, cut);
            }
            for (int flips = 0; flips < 200; flips++) {
                uint8_t bad[MESH_FRAME_MAX + 8];
                uint16_t bad_len = (uint16_t)(rng() % sizeof(bad));

                memcpy(bad, frame, len);
                for (uint16_t i = len; i < sizeof(bad); i++) {
                    bad[i] = (uint8_t)rng();
                }
                bad[rng() % sizeof(bad)] = (uint8_t)rng();
                bad[rng() % sizeof(bad)] = (uint8_t)rng();
                mesh_core_rx(&host->core, now_ms, bad, bad_len);
            }
        }
        now_ms++;
    }
    CHECK(host->core.stats.rx_bad + host->core.stats.rx_foreign > 0);
    CHECK(host->core.phase == MESH_MATCH);
}

/* A full match with random hits. Afterwards every gun and phone must agree on
 * every player's kills. */
static void test_match(int players, double loss, uint32_t seed, bool print_row)
{
    int truth_kills[MESH_MAX_PID + 1] = { 0 };
    uint32_t latency_sum = 0, latency_max = 0, kills = 0;
    uint32_t death_time[MAX_NODES] = { 0 };
    int confirmed_before[MAX_NODES];
    bool waiting[MAX_NODES] = { false };
    int waiting_killer[MAX_NODES];
    const uint32_t match_ms = 180000;

    sim_reset(players, seed, loss);
    form_match(120, 20000, 15000);
    for (int i = 0; i < players; i++) {
        CHECK(nodes[i].core.phase == MESH_MATCH);
    }

    uint32_t start_busy = busy_ms, start_ms = now_ms;
    uint32_t relays_before = 0, cancelled_before = 0, own_before = 0;

    for (int i = 0; i < players; i++) {
        relays_before += nodes[i].core.stats.tx_relay;
        cancelled_before += nodes[i].core.stats.relay_cancelled;
        own_before += nodes[i].core.stats.tx_orig;
    }

    for (uint32_t t = 0; t < match_ms; t++) {
        for (int i = 0; i < players; i++) {
            struct node *v = &nodes[i];

            if (!v->st.alive) {
                if ((int32_t)(now_ms - v->respawn_at) >= 0) {
                    respawn(v);
                }
                continue;
            }
            /* Each player is hit about once every 4 s, by a random enemy. */
            if (rng() % 4000 != 0) {
                continue;
            }
            int s = (int)(rng() % (uint32_t)players);

            if (nodes[s].st.team_id == v->st.team_id) {
                continue;
            }
            hit(v, nodes[s].st.player_id, 34);
            if (!v->st.alive) {
                truth_kills[nodes[s].st.player_id]++;
                v->respawn_at = now_ms + 5000;
                if (!waiting[i]) {
                    waiting[i] = true;
                    waiting_killer[i] = s;
                    death_time[i] = now_ms;
                    confirmed_before[i] = nodes[s].kills_confirmed;
                }
            }
        }
        /* How long until the shooter's gun learns of the kill. */
        for (int i = 0; i < players; i++) {
            if (waiting[i] &&
                nodes[waiting_killer[i]].kills_confirmed > confirmed_before[i]) {
                uint32_t took = now_ms - death_time[i];

                waiting[i] = false;
                latency_sum += took;
                latency_max = took > latency_max ? took : latency_max;
                kills++;
            }
        }
        sim_step();
    }

    uint32_t busy = busy_ms - start_busy, elapsed = now_ms - start_ms;
    uint32_t relays = 0, cancelled = 0, dropped = 0, sent = 0;

    for (int i = 0; i < players; i++) {
        relays += nodes[i].core.stats.tx_relay;
        cancelled += nodes[i].core.stats.relay_cancelled;
        sent += nodes[i].core.stats.tx_orig;
    }
    relays -= relays_before;
    cancelled -= cancelled_before;
    sent -= own_before;

    sim_run(20000);     /* quiet time for the last reports to arrive */

    int wrong = 0;

    for (int i = 0; i < players; i++) {
        struct node *n = &nodes[i];
        uint8_t pid = n->st.player_id;

        dropped += n->core.stats.tx_dropped;
        if (n->kills_confirmed != truth_kills[pid]) {
            wrong++;
        }
        for (int j = 0; j < players; j++) {
            uint8_t other = nodes[j].st.player_id;

            if (n->ph_kills[other] != truth_kills[other]) {
                wrong++;
            }
        }
    }
    CHECK(wrong == 0);
    CHECK(dropped == 0);

    if (print_row) {
        printf("    %7d %5.0f%% %8.1f%% %10.2f %10u %9.0f ms %7u ms   %s\n",
               players, loss * 100, 100.0 * busy / elapsed,
               sent ? (double)relays / sent : 0.0,
               cancelled, kills ? (double)latency_sum / kills : 0.0,
               latency_max, wrong ? "WRONG" : "all agree");
    }
}

/* emitter/src/mesh.c gives 80 of every 100 ms to the mesh while no vest is
 * linked. 50% is what an even split with vest search would give. */
static void test_part_time_listening(void)
{
    static const int sizes[] = { 2, 4, 8, 12 };
    static const uint32_t shares[] = { 80, 50 };

    printf("the same matches at 10%% loss, with guns that listen part of the time\n");
    for (size_t l = 0; l < sizeof(shares) / sizeof(shares[0]); l++) {
        listen_pct = shares[l];
        printf("  listening %u%%\n", listen_pct);
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            test_match(sizes[s], 0.10, (uint32_t)(300 + s * 10), true);
        }
    }
    listen_pct = 100;
}

static void test_matches(void)
{
    static const int sizes[] = { 2, 4, 8, 12 };
    static const double losses[] = { 0.0, 0.10, 0.30 };

    printf("3-minute matches, everyone in range, random hits\n");
    printf("    players  loss  channel  relays/msg  cancelled  kill news    slowest   scores\n");
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (size_t l = 0; l < sizeof(losses) / sizeof(losses[0]); l++) {
            test_match(sizes[s], losses[l], (uint32_t)(100 + s * 10 + l), true);
        }
    }
}

int main(void)
{
    test_two_guns();
    test_strangers();
    test_fragments();
    test_line_relay();
    test_reboot();
    test_restart_in_match();
    test_shooter_restart();
    test_duplicates();
    test_late_end();
    test_weapon();
    test_host_ends_match();
    test_malformed();
    test_matches();
    test_part_time_listening();

    if (failures) {
        printf("\n%d check(s) FAILED\n", failures);
        return 1;
    }
    printf("\nall checks passed\n");
    return 0;
}
