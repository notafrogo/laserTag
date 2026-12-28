#ifndef MESH_CORE_H
#define MESH_CORE_H

/* Mesh v2: the gun-to-gun protocol, with no Zephyr calls.
 *
 * This file and mesh_core.c are plain C so the same code runs on the gun
 * (emitter/src/mesh.c feeds it the radio) and on a laptop, where
 * tests/mesh simulates many guns at once.
 *
 * ---- Frame ----
 * One frame is the manufacturer data of one Coded PHY extended advertisement.
 * Multi-byte fields are little-endian.
 *
 *   0  company_id[2]  MESH_COMPANY_ID
 *   2  kind[1]        MESH_KIND
 *   3  version[1]     MESH_VERSION
 *   4  type[1]
 *   5  ttl[1]         relays left
 *   6  game_id[4]     the lobby code; a gun drops frames from other games
 *  10  origin[6]      Bluetooth address of the gun that wrote the frame
 *  16  boot_id[1]     random per boot, so a restarted gun isn't a duplicate
 *  17  seq[2]         per-origin counter
 *  19  payload
 *
 * ---- Payloads ----
 *   LOBBY_ANNOUNCE  mode[1] player_count[1] name_len[1] name[]      (host, ~1/s)
 *   LOBBY_JOIN      name_len[1] name[]              (joiner, until it is in the roster)
 *   LOBBY_STATE     fragment of the roster          (host, ~every 2 s and on change)
 *                   roster = N x { player_id[1] team[1] addr[6] name_len[1] name[] }
 *   GAME_START      fragment of the match config    (host, 1/s for 10 s, then every 5 s)
 *   PLAYER_STATE    player_id[1] team[1] flags[1] health[1] ammo_pct[1]
 *                   hits[2] last_shooter[1] last_damage[1] weapon[1] lat[4] lon[4]
 *                   n[1] n x { killer_id[1] deaths[1] }
 *                   (every gun in a match, ~every 3 s and at once on a change)
 *   GAME_END        reason[1] winning_team[1]       (host; 0xFF = draw)
 *   RAW             opaque test bytes
 *
 *   fragment = rev[1] index[1] count[1] data[]. Every fragment but the last
 *   carries exactly MESH_FRAG_DATA bytes. rev changes when the content does.
 *
 * ---- Rules ----
 * - Nothing is a one-off event. Each message repeats the sender's current
 *   state, so a lost frame only delays the news. Receivers compare counters
 *   (hits, deaths per killer) with what they last saw and keep the highest.
 *   A gun that restarts counts from 0 again; receivers see its new boot ID and
 *   add the new counts to what it had reported before.
 * - The host gives each joiner a player ID, tied to the joiner's address and
 *   published in the roster. Until then a gun is known by its address.
 * - The host's gun runs the match: it ends it when the time limit passes or
 *   a team reaches the score limit, works out the winner from the counters,
 *   and tells every gun and its own phone. Phones show that result.
 * - A gun relays frames of its own game, once, after a random wait, and
 *   cancels the relay if it hears another gun relay the frame first. The wait
 *   grows with the number of guns in earshot.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "protocol.h"

#define MESH_ADDR_LEN       6
#define MESH_NAME_MAX       MAX_USERNAME_LEN
#define MESH_MAX_PID        16      /* player IDs are 1..16; 0 means none */
#define MESH_ROSTER_MAX     12      /* players in one lobby */
#define MESH_MAX_PEERS      24

#define MESH_FRAG_HDR       3
#define MESH_FRAG_DATA      (MESH_PAYLOAD_MAX - MESH_FRAG_HDR)
#define MESH_FRAG_MAX       4
#define MESH_BLOB_MAX       (MESH_FRAG_MAX * MESH_FRAG_DATA)

#define MESH_TXQ_SIZE       10
#define MESH_TXQ_RELAY_MAX  6

/* Timing, in ms. Random spread is added so guns don't stay in step. */
#define MESH_ANNOUNCE_MS        1000
#define MESH_JOIN_MS            700
#define MESH_ROSTER_MS          2000
#define MESH_CFG_FAST_MS        1000
#define MESH_CFG_FAST_COUNT     10
#define MESH_CFG_SLOW_MS        5000
#define MESH_STATE_MS           2500    /* + up to 1000: about every 3 s */
#define MESH_STATE_MIN_GAP_MS   150
#define MESH_STATE_FOLLOW_MS    60      /* after the relay window of the first copy */
#define MESH_END_REPEAT_MS      400
#define MESH_END_REPEATS        5
#define MESH_END_LINGER_MS      60000
#define MESH_RELAY_MIN_MS       20
#define MESH_RELAY_SPREAD_PER_PEER_MS 40    /* per gun heard recently */
#define MESH_RELAY_SPREAD_MIN_MS      100
#define MESH_RELAY_SPREAD_MAX_MS      600
#define MESH_PEER_FRESH_MS      10000
#define MESH_OLD_BOOT_MS        5000    /* longer than any relay can take */
#define MESH_FRAG_SLOT_MS       25      /* air time of one full fragment, plus the gap */
#define MESH_CLOCK_MS           1000    /* host: how often it checks the limits */

#define MESH_END_TIME           0
#define MESH_END_SCORE          1
#define MESH_END_MANUAL         2
#define MESH_NO_TEAM            0xFF    /* a draw */
#define MESH_TEAM_AUTO          0xFE    /* mesh_core_match_end: work it out */
#define MESH_WEAPON_UNKNOWN     0xFF

enum mesh_phase {
    MESH_IDLE,
    MESH_SCAN,      /* listing nearby lobbies for the phone */
    MESH_HOST,      /* hosting a lobby */
    MESH_JOINING,   /* asked to join, not in the roster yet */
    MESH_JOINED,    /* in the roster, waiting for the match */
    MESH_MATCH,
    MESH_ENDED,     /* host only: keeps answering stragglers with GAME_END */
};

/* What this gun reports about its own player. */
struct mesh_local_state {
    uint8_t player_id;
    uint8_t team_id;
    uint8_t alive;
    uint8_t health;
    uint8_t ammo_pct;
    uint8_t weapon;     /* weapons.h */
    int32_t lat;
    int32_t lon;
};

/* Supplied by whoever runs the core. Every callback may be called from inside
 * any mesh_core_* function. */
struct mesh_platform {
    uint32_t (*rand32)(void *ctx);
    void (*get_local_state)(void *ctx, struct mesh_local_state *out);
    /* A mesh message for the phone: MESH_PHONE_HDR_SIZE header + payload,
     * without the 0x05 opcode. RAW frames arrive as their bare payload. */
    void (*to_phone)(void *ctx, const uint8_t *msg, uint16_t len);
    /* Joiner: the host put this gun in the roster. */
    void (*player_assigned)(void *ctx, uint8_t player_id, uint8_t team_id);
    /* Joiner: the match config arrived; start playing. */
    void (*game_start)(void *ctx, const uint8_t *cfg, uint16_t len);
    /* The match is over: the host ended it, or this gun is the host and a
     * limit was reached. Not called when this gun's own phone ended it. */
    void (*game_end)(void *ctx, uint8_t reason, uint8_t winning_team);
    /* An enemy reported that this gun's player killed them. */
    void (*kill_confirmed)(void *ctx, uint8_t victim_id);
};

struct mesh_stats {
    uint32_t rx_ok;             /* new frames of our game */
    uint32_t rx_dup;
    uint32_t rx_bad;            /* ours by header, but malformed */
    uint32_t rx_foreign;        /* not a mesh v2 frame */
    uint32_t rx_other_game;
    uint32_t tx_orig;
    uint32_t tx_relay;
    uint32_t relay_cancelled;   /* another gun relayed it first */
    uint32_t relay_dropped;     /* relay queue full */
    uint32_t tx_dropped;        /* own frame lost to a full queue */
    uint32_t phone_oversize;    /* message too long to hand to the phone */
};

struct mesh_timer {
    bool     on;
    uint32_t at;
};

enum {
    MESH_T_ANNOUNCE,
    MESH_T_ROSTER,
    MESH_T_JOIN,
    MESH_T_CFG,
    MESH_T_STATE,
    MESH_T_FOLLOW,
    MESH_T_END,
    MESH_T_CLOCK,
    MESH_T_COUNT,
};

struct mesh_tx {
    bool     used;
    bool     relay;
    uint8_t  len;
    uint16_t order;
    uint32_t due;
    uint8_t  buf[MESH_FRAME_MAX];
};

struct mesh_peer {
    bool     used;
    uint8_t  addr[MESH_ADDR_LEN];
    uint32_t last_heard;
    /* Duplicate filter: the highest sequence seen and the 31 before it. */
    bool     heard;
    uint8_t  boot_id;
    uint16_t seq_hi;
    uint32_t window;
    /* A gun that restarts gets a new boot ID. Relays of its last frames from
     * before can still arrive for a moment, and must not undo the change. */
    bool     restarted;
    uint8_t  old_boot_id;
    uint32_t restarted_at;
    /* This match. */
    uint8_t  player_id;
    uint8_t  team_id;
    uint8_t  weapon;
    bool     phone_dead;        /* the phone was last told this player is dead */
    bool     state_heard;
    uint16_t hits;
    uint8_t  deaths_by[MESH_MAX_PID + 1];
    uint8_t  deaths_base[MESH_MAX_PID + 1];  /* deaths before its last restart */
};

struct mesh_blob {
    uint8_t  rev;
    uint16_t len;
    uint8_t  data[MESH_BLOB_MAX];
};

struct mesh_reasm {
    bool     active;
    bool     done;
    uint8_t  origin[MESH_ADDR_LEN];
    uint8_t  rev;
    uint8_t  count;
    uint8_t  mask;
    uint8_t  last_len;
    uint8_t  data[MESH_BLOB_MAX];
};

struct mesh_core {
    const struct mesh_platform *plat;
    void    *ctx;
    uint8_t  addr[MESH_ADDR_LEN];
    uint8_t  boot_id;
    uint16_t seq;
    uint16_t phone_seq;

    enum mesh_phase phase;
    bool     is_host;
    uint32_t game_id;
    uint8_t  game_mode;
    uint8_t  my_pid;            /* host: its own ID; joiner: the assigned one */
    uint8_t  my_team;
    uint8_t  name_len;
    uint8_t  name[MESH_NAME_MAX];

    /* Host: which address owns which player ID, and the roster to publish. */
    struct {
        bool    used;
        uint8_t addr[MESH_ADDR_LEN];
    } slots[MESH_MAX_PID + 1];
    uint32_t roster_mask;       /* player IDs in the roster */
    uint8_t  roster_count;      /* joiners track this too */
    struct mesh_blob roster;
    struct mesh_blob cfg;
    uint8_t  cfg_sends;

    /* Joiner */
    struct mesh_reasm rx_roster;
    struct mesh_reasm rx_cfg;

    /* This player's own counters for the match. */
    uint16_t hits;
    uint8_t  last_shooter;
    uint8_t  last_damage;
    uint8_t  deaths_by[MESH_MAX_PID + 1];
    uint32_t last_state_tx;
    bool     state_sent;

    /* Host: the limits from the match config. 0 = none. */
    uint16_t time_limit_s;
    uint16_t score_limit;
    uint32_t match_started;

    /* The last result, so a phone that was away can be told. */
    bool     result_valid;
    uint8_t  result[2];

    uint8_t  end_reason;
    uint8_t  end_team;
    uint8_t  end_left;
    uint32_t ended_at;
    uint32_t last_end_reply;

    struct mesh_timer timers[MESH_T_COUNT];
    struct mesh_tx    txq[MESH_TXQ_SIZE];
    uint16_t tx_order;
    struct mesh_peer  peers[MESH_MAX_PEERS];
    struct mesh_stats stats;
};

/* `now` is a millisecond clock that may wrap. */

void mesh_core_init(struct mesh_core *m, const struct mesh_platform *plat, void *ctx,
                    const uint8_t addr[MESH_ADDR_LEN], uint8_t boot_id);

/* Lobby */
void mesh_core_lobby_host(struct mesh_core *m, uint32_t now, uint32_t code,
                          uint8_t game_mode, uint8_t host_pid, const char *name);
/* Host: the phone's roster, lobby_code[4] + N x [pid, team, name_len, name]. */
void mesh_core_lobby_roster(struct mesh_core *m, uint32_t now,
                            const uint8_t *roster, uint16_t len);
void mesh_core_lobby_scan(struct mesh_core *m);
void mesh_core_lobby_join(struct mesh_core *m, uint32_t now, uint32_t code,
                          const char *name);
void mesh_core_leave(struct mesh_core *m);

/* Match */
void mesh_core_match_start(struct mesh_core *m, uint32_t now,
                           const uint8_t *cfg, uint16_t len);     /* host */
/* The host tells everyone; any other gun just leaves. */
/* Host: tells every gun. `winning_team` may be MESH_TEAM_AUTO. A joiner just
 * leaves the match. Called when this gun's phone ends the match. */
void mesh_core_match_end(struct mesh_core *m, uint32_t now,
                         uint8_t reason, uint8_t winning_team);
/* Host: the time limit in seconds and the score limit, 0 for none. */
void mesh_core_set_limits(struct mesh_core *m, uint32_t now,
                          uint16_t time_limit_s, uint16_t score_limit);
uint16_t mesh_core_team_score(const struct mesh_core *m, uint8_t team);
/* The team with the most points, or MESH_NO_TEAM on a tie. */
uint8_t mesh_core_leading_team(const struct mesh_core *m);
/* The weapon another player reported last, or MESH_WEAPON_UNKNOWN. */
uint8_t mesh_core_peer_weapon(const struct mesh_core *m, uint8_t player_id);
/* Hands the last match result to the phone again, if there is one. */
void mesh_core_resend_result(struct mesh_core *m);
void mesh_core_local_hit(struct mesh_core *m, uint32_t now,
                         uint8_t shooter_id, uint8_t damage);
void mesh_core_local_death(struct mesh_core *m, uint32_t now, uint8_t killer_id);
/* Health, alive or team changed: report it now instead of at the next tick. */
void mesh_core_state_changed(struct mesh_core *m, uint32_t now);

void mesh_core_send_raw(struct mesh_core *m, uint32_t now,
                        const uint8_t *data, uint16_t len);

/* Radio side. */
void mesh_core_rx(struct mesh_core *m, uint32_t now,
                  const uint8_t *frame, uint16_t len);
/* Runs the timers. Returns true and fills `out` (MESH_FRAME_MAX bytes) when a
 * frame is ready to transmit. */
bool mesh_core_poll(struct mesh_core *m, uint32_t now, uint8_t *out, uint16_t *len);
/* Milliseconds until mesh_core_poll has work again; UINT32_MAX if never. */
uint32_t mesh_core_next_wakeup(const struct mesh_core *m, uint32_t now);

#endif /* MESH_CORE_H */
