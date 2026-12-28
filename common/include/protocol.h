#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <stdbool.h>

/* ===== Phone -> Emitter Opcodes (write to RX) ===== */
#define CMD_CONFIG              0x01
#define CMD_START               0x02
#define CMD_AMMO_INCREASE       0x03
#define CMD_GAME_OVER           0x04
#define CMD_BROADCAST_CODED_PHY 0x05
#define CMD_SET_PLAYER_INFO     0x10
#define CMD_START_LOBBY_HOST    0x11
#define CMD_START_LOBBY_SCAN    0x12
#define CMD_STOP_LOBBY          0x13
#define CMD_BROADCAST_GAME_CFG  0x14
#define CMD_UPDATE_LOCATION     0x15
#define CMD_REQUEST_MESH_STATS  0x16
#define CMD_ENTER_PAIRING       0x17
#define CMD_UNPAIR_VEST         0x18
#define CMD_RESPAWN             0x19  /* training only; in a match the gun respawns itself */
#define CMD_RELOAD              0x1A
#define CMD_DEBUG_FIRE          0x1B  /* no payload — synth trigger pull */
#define CMD_DEBUG_HIT           0x1C  /* payload: shooter_id[1] (optional, default 0xFF) */
#define CMD_BROADCAST_LOBBY_JOIN  0x1D  /* payload: lobby_code[4] + player_id[1] + username[] */
#define CMD_BROADCAST_LOBBY_STATE 0x1E  /* payload: lobby_code[4] + N×[pid,tid,nameLen,name] */
#define CMD_EXIT_PAIRING          0x1F  /* no payload, no ack: stop pairing, trigger shoots again */
#define CMD_SET_WEAPON            0x20  /* payload: weapon_id[1] (weapons.h), no ack. Until shroud detection exists */

/* ===== Emitter -> Phone Opcodes (notify on TX) ===== */
#define RSP_CONFIG_ACK          0x81
#define RSP_START_ACK           0x82
#define RSP_AMMO_ACK            0x83
#define RSP_GAME_OVER_ACK       0x84
#define RSP_BROADCAST_ACK       0x85
#define RSP_PLAYER_INFO_ACK     0x90
#define RSP_LOBBY_HOST_ACK      0x91
#define RSP_LOBBY_SCAN_ACK      0x92
#define RSP_GAME_CFG_ACK        0x94
#define RSP_LOCATION_ACK        0x95
#define RSP_MESH_STATS_ACK      0x96
#define RSP_PAIRING_ACK         0x97
#define RSP_VEST_PAIRED         0x98  /* payload: vest MAC[6] */
#define RSP_RESPAWN_ACK         0x99
#define RSP_VEST_DISCONNECTED   0x9A  /* payload: BT HCI reason (1 byte) */
#define RSP_LOG                 0x9B  /* payload: severity (1 byte) + UTF-8 text */
#define RSP_PLAYER_ID           0x9C  /* payload: player_id[1] team_id[1], assigned by the lobby host */
#define RSP_STATE_UPDATE        0xA0
#define RSP_DEATH_NOTIFY        0xA1
#define RSP_NEAR_MISS           0xA2  /* payload: shooter_id[1]. A shot just missed: play a whizz */

/* ===== Emitter -> Vest Opcodes (write to vest Command RX) ===== */
#define VEST_CMD_HIT_ACK        0x01
#define VEST_CMD_FRIENDLY_LIST  0x02
#define VEST_CMD_DEATH          0x03
#define VEST_CMD_RESPAWN        0x04
#define VEST_CMD_FRIENDLY_FIRE  0x05
#define VEST_CMD_UNPAIR         0x07  /* no payload — clears NVS, returns to UNPAIRED */
/* 0x06 reserved (was VEST_CMD_PAIR_CONFIRM in the nonce-based design,
 * removed when pairing identity moved entirely into the IR payload). */

/* ===== Mesh v2: gun-to-gun frames on Coded PHY =====
 * A frame is the manufacturer data of one extended advertisement: a 19-byte
 * header, then the payload. The wire format is described in mesh_core.h. */
#define MESH_COMPANY_ID         0xFFFF  /* same testing-only ID as the vest */
#define MESH_KIND               'M'
#define MESH_VERSION            3       /* 3: weapon in PLAYER_STATE */
#define MESH_HDR_SIZE           19
#define MESH_FRAME_MAX          120
#define MESH_PAYLOAD_MAX        (MESH_FRAME_MAX - MESH_HDR_SIZE)
#define MESH_DEFAULT_TTL        2       /* relayed twice at most: 3 hops */

/* Sent between guns. */
#define MESH_LOBBY_ANNOUNCE     0x01
#define MESH_LOBBY_JOIN         0x02
#define MESH_LOBBY_STATE        0x04    /* roster, in fragments */
#define MESH_GAME_START         0x05    /* match config, in fragments */
#define MESH_PLAYER_STATE       0x10
#define MESH_GAME_END           0x13
#define MESH_RAW                0x7F    /* CMD_BROADCAST_CODED_PHY test payload */

/* Gun -> phone only. The gun works these out from PLAYER_STATE and hands them
 * to the phone in the older 6-byte-header format (see MESH_PHONE_HDR_SIZE). */
#define MESH_HIT_EVENT          0x11
#define MESH_PLAYER_DEATH       0x12
#define MESH_PLAYER_RESPAWN     0x15

/* Header of a mesh message forwarded to the phone after the 0x05 opcode:
 * type[1] origin_player_id[1] seq[2] ttl[1] payload_len[1]. */
#define MESH_PHONE_HDR_SIZE     6
/* Largest payload that still fits one notification at ATT MTU 247. */
#define MESH_PHONE_PAYLOAD_MAX  237

/* ===== Emitter Configuration (14 bytes, packed) ===== */
struct emitter_config {
    uint8_t  user_id;
    uint8_t  damage;
    uint16_t mag_size;
    uint16_t fire_rate_ms;
    uint16_t reload_speed_ms;
    uint8_t  full_auto;
    uint8_t  ammo_type;
    uint16_t initial_total_ammo;
    uint8_t  max_health;
    uint8_t  friendly_fire;
} __attribute__((packed));

#define EMITTER_CONFIG_SIZE 14

/* ===== Vest advertisement =====
 * Manufacturer data: company_id[2] + 'V' + the low 2 address bytes of the gun
 * this vest is paired to (or being paired to). A gun only connects to a vest
 * that names it. 0xFFFF is the Bluetooth SIG's testing-only company ID. */
#define VEST_AD_COMPANY_ID      0xFFFF
#define VEST_AD_KIND            'V'
#define VEST_AD_SIZE            5

/* A shot takes ~17 ms to send (gun-spec §4), so IR alone would allow ~40 ms.
 * The app's floor is 100 ms; the solenoid and game balance set the limit. */
#define MIN_FIRE_RATE_MS        100

/* ===== Emitter State Machine =====
 * Vest pairing is a separate flag, so re-pairing mid-game doesn't end it. */
enum emitter_state {
    EMITTER_IDLE,
    EMITTER_LOBBY_HOST,
    EMITTER_LOBBY_SCAN,
    EMITTER_GAME_ACTIVE,
    EMITTER_DEAD,
    EMITTER_GAME_OVER,
};

/* ===== Vest State Machine ===== */
enum vest_state {
    VEST_UNPAIRED,
    VEST_PAIRED_IDLE,
    VEST_GAME_ACTIVE,
    VEST_DEAD,
};

/* ===== Player Identity ===== */
#define MAX_USERNAME_LEN 16
#define MAX_PLAYERS      16
#define MAX_TEAMS        6

struct player_identity {
    uint8_t player_id;
    uint8_t team_id;
    char    username[MAX_USERNAME_LEN + 1];
};

/* ===== Vest -> emitter: one IR message =====
 * The vest passes on every complete 16-bit message it hears, with no checks:
 * packet_id[2] word[2] sensors[1] (bit per vest sensor). The gun checks the
 * CRC, decides hit or near miss, and acks each packet_id. */
#define VEST_IR_PAYLOAD_SIZE    5

/* ===== Hit Dedup Ring Buffer Entry ===== */
struct hit_dedup_entry {
    uint16_t packet_id;
    bool     used;
};

#define HIT_DEDUP_SIZE 16

#endif /* PROTOCOL_H */
