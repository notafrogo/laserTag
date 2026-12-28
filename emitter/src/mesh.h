#ifndef MESH_H
#define MESH_H

/* The gun's side of mesh v2: Coded PHY radio, timers and locking around the
 * protocol in common/src/mesh_core.c. Every function here is safe to call
 * from any thread. */

#include "mesh_core.h"
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <stdint.h>

/* Called on the system workqueue with the mesh lock held. Keep them short and
 * never wait in one; calling back into mesh_* is allowed. get_local_state can
 * also be called from the thread that called into mesh_*. */
struct mesh_app_callbacks {
    void (*get_local_state)(struct mesh_local_state *out);
    /* Joiner: the host gave this gun a player ID and team. */
    void (*player_assigned)(uint8_t player_id, uint8_t team_id);
    /* Joiner: the host started the match. cfg has the CMD_BROADCAST_GAME_CFG layout. */
    void (*game_start)(const uint8_t *cfg, uint16_t len);
    /* The host ended the match. */
    void (*game_end)(uint8_t reason, uint8_t winning_team);
    /* An enemy reported that this gun's player killed them. */
    void (*kill_confirmed)(uint8_t victim_id);
};

void mesh_init(const struct mesh_app_callbacks *callbacks);
/* Call once after bt_enable: creates the advertising set and starts listening. */
int mesh_radio_start(void);

/* The scanner is shared with vest discovery, which pauses it while connecting.
 * Starting it again also picks how much time goes to the vest search, so call
 * this whenever the vest link comes up or goes down. */
void mesh_start_scanner(void);
void mesh_stop_scanner(void);
/* Feed every scan result here; anything that isn't a mesh frame is ignored. */
void mesh_on_scan(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf);

/* Lobby */
void mesh_lobby_host(uint32_t lobby_code, uint8_t game_mode, uint8_t host_player_id,
                     const char *host_name);
/* Host: roster from the phone, lobby_code[4] + N x [pid, team, name_len, name]. */
void mesh_lobby_set_roster(const uint8_t *roster, uint16_t len);
void mesh_lobby_scan(void);
void mesh_lobby_join(uint32_t lobby_code, const char *username);
void mesh_leave(void);

/* Match */
void mesh_match_start(const uint8_t *cfg, uint16_t len);    /* host */
/* The host tells every gun; any other gun just leaves the match. */
void mesh_match_end(uint8_t reason, uint8_t winning_team);
/* Host: end the match by itself at these limits (0 = none). */
void mesh_set_limits(uint16_t time_limit_s, uint16_t score_limit);
/* Another player's weapon, or MESH_WEAPON_UNKNOWN. */
uint8_t mesh_peer_weapon(uint8_t player_id);
/* The lobby code of this gun's game, 0 if none. */
uint32_t mesh_game_id(void);
/* Tell the phone the last match result again (after it reconnects). */
void mesh_resend_result(void);
void mesh_local_hit(uint8_t shooter_id, uint8_t damage);
void mesh_local_death(uint8_t killer_id);
/* Health or alive changed (for example a respawn): report it now. */
void mesh_state_changed(void);

/* CMD_BROADCAST_CODED_PHY test payload, up to MESH_PAYLOAD_MAX bytes. */
void mesh_broadcast_raw(const uint8_t *data, uint16_t len);

void mesh_get_stats(struct mesh_stats *out);

#endif
