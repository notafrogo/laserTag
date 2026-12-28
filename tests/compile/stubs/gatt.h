/* only for type checks */
struct bt_uuid { uint8_t type; }; struct bt_uuid_128 { struct bt_uuid uuid; uint8_t val[16]; };
#define BT_UUID_128_ENCODE(a,b,c,d,e) (uint8_t)(a),(uint8_t)(b),(uint8_t)(c),(uint8_t)(d),(uint8_t)(e)
#define BT_UUID_INIT_128(...) { { 2 }, { __VA_ARGS__ } }
#define BT_UUID_DECLARE_128(...) ((const struct bt_uuid *)&(const struct bt_uuid_128){ { 2 }, { __VA_ARGS__ } })
int bt_uuid_cmp(const struct bt_uuid *a, const struct bt_uuid *b);
struct bt_gatt_attr { const void *uuid; void *user_data; uint16_t handle; };
struct bt_gatt_service_val { const struct bt_uuid *uuid; uint16_t end_handle; };
struct bt_gatt_chrc { const struct bt_uuid *uuid; uint16_t value_handle; uint8_t properties; };
struct bt_gatt_static_svc { const struct bt_gatt_attr attrs[8]; };
#define BT_GATT_PRIMARY_SERVICE(u) { 0 }
#define BT_GATT_CHARACTERISTIC(u,p,pe,r,w,d) { (const void *)(sizeof(w)?0:0) }
#define BT_GATT_CCC(f,p) { 0 }
#define BT_GATT_SERVICE_DEFINE(n, ...) static const struct bt_gatt_static_svc n = { { __VA_ARGS__ } }
#define BT_GATT_CCC_NOTIFY 1
#define BT_GATT_ITER_STOP 0
#define BT_GATT_ITER_CONTINUE 1
#define BT_GATT_DISCOVER_PRIMARY 0
#define BT_GATT_DISCOVER_CHARACTERISTIC 3
#define BT_ATT_FIRST_ATTRIBUTE_HANDLE 1
#define BT_ATT_LAST_ATTRIBUTE_HANDLE 0xffff
struct bt_gatt_discover_params; typedef uint8_t (*bt_gatt_discover_func_t)(struct bt_conn *, const struct bt_gatt_attr *, struct bt_gatt_discover_params *);
struct bt_gatt_discover_params { const struct bt_uuid *uuid; bt_gatt_discover_func_t func; uint16_t start_handle, end_handle; uint8_t type; };
struct bt_gatt_subscribe_params; typedef uint8_t (*bt_gatt_notify_func_t)(struct bt_conn *, struct bt_gatt_subscribe_params *, const void *, uint16_t);
struct bt_gatt_subscribe_params { bt_gatt_notify_func_t notify; uint16_t value_handle, ccc_handle, end_handle, value; struct bt_gatt_discover_params *disc_params; };
int bt_gatt_discover(struct bt_conn *c, struct bt_gatt_discover_params *p); int bt_gatt_subscribe(struct bt_conn *c, struct bt_gatt_subscribe_params *p);
int bt_gatt_write_without_response(struct bt_conn *c, uint16_t h, const void *d, uint16_t l, bool s);
int bt_gatt_notify(struct bt_conn *c, const struct bt_gatt_attr *a, const void *d, uint16_t l); uint16_t bt_gatt_get_mtu(struct bt_conn *c);
struct bt_le_conn_param { int a,b,c,d; };
#define BT_LE_CONN_PARAM_INIT(a,b,c,d) { a,b,c,d }
#define BT_GAP_INIT_CONN_INT_MIN 24
#define BT_GAP_INIT_CONN_INT_MAX 40
struct bt_conn_le_create_param { int x; };
#define BT_CONN_LE_CREATE_CONN ((const struct bt_conn_le_create_param *)0)
int bt_conn_le_create(const bt_addr_le_t *a, const struct bt_conn_le_create_param *p, const struct bt_le_conn_param *q, struct bt_conn **c);
int bt_conn_disconnect(struct bt_conn *c, uint8_t r);
#define BT_HCI_ERR_REMOTE_USER_TERM_CONN 0x13
#define BT_GATT_CHRC_NOTIFY 1
#define BT_GATT_CHRC_WRITE 2
#define BT_GATT_CHRC_WRITE_WITHOUT_RESP 4
#define BT_GATT_PERM_NONE 0
#define BT_GATT_PERM_READ 1
#define BT_GATT_PERM_WRITE 2
