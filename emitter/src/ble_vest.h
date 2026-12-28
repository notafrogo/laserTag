#ifndef BLE_VEST_H
#define BLE_VEST_H

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/net_buf.h>
#include <stdint.h>
#include <stdbool.h>

/* One IR message the vest heard (VEST_IR_PAYLOAD_SIZE in protocol.h). Runs
 * on the Bluetooth receive thread: copy it and return. */
typedef void (*ble_vest_hit_cb_t)(uint16_t packet_id, uint16_t word, uint8_t sensors);
typedef void (*ble_vest_connected_cb_t)(const uint8_t *vest_mac);
typedef void (*ble_vest_disconnected_cb_t)(uint8_t reason);
/* Fired once GATT discovery + subscription have completed and the link
 * is fully usable. Used by the emitter to notify the phone via
 * RSP_VEST_PAIRED at the right moment — after the connection is
 * actually ready to carry commands, not the instant BLE links up.
 */
typedef void (*ble_vest_ready_cb_t)(void);

void ble_vest_init(ble_vest_hit_cb_t hit_cb,
                   ble_vest_connected_cb_t connected_cb,
                   ble_vest_disconnected_cb_t disconnected_cb,
                   ble_vest_ready_cb_t ready_cb);

/* The low 2 bytes of our own BLE address; a vest advertises the pair it wants. */
void ble_vest_set_local_addr_lsbs(uint16_t lsbs);

/* Called from main scan callback when a 1M advertisement is received */
void ble_vest_on_scan_result(const bt_addr_le_t *addr, int8_t rssi,
                             struct net_buf_simple *buf);

void ble_vest_stop_scan(void);

int ble_vest_send_hit_ack(uint16_t packet_id);
int ble_vest_send_friendly_list(const uint8_t *player_ids, uint8_t count);
int ble_vest_send_death(void);
int ble_vest_send_respawn(void);
int ble_vest_send_friendly_fire(uint8_t enabled);
int ble_vest_send_unpair(void);

bool ble_vest_is_connected(void);
/* True as soon as the BLE link to the vest is established, even before
 * GATT discovery completes. Used by the pairing-IR transmitter to stop
 * firing once we have a connection — continuing to fire from the
 * cooperative IR workqueue starves the system workqueue / BT host
 * thread and prevents PAIR_CONFIRM from going out.
 */
bool ble_vest_link_up(void);
void ble_vest_disconnect(void);

/* If a vest is currently connected at BLE level, copy its 6-byte MAC into
 * mac_out and return true.
 */
bool ble_vest_get_active_mac(uint8_t mac_out[6]);

#endif
