/* bt.h -- dvbt, DeviOS's Bluetooth host (user/bt): what its files share.  docs/bluetooth.md.
 *
 *   dvbt.c      the program: the daemon's loop, its socket (/run/dv-bt.sock) and the command line tool
 *   bt_hci.c    the controller: H4 packets on /dev/hciN, HCI commands and events, LE scanning and
 *               connections, ACL data and L2CAP's LE fixed channels (ATT, signalling, SMP)
 *   bt_att.c    the GATT client on ATT: discovery, read, write, notifications; the empty GATT server
 *   bt_intel.c  Intel's controllers (AX200, AX210, AX211...): the firmware download (Linux's btintel.c)
 *
 * One thread, one poll() loop; nothing waits except the controller's set-up at the start. */
#ifndef BT_H
#define BT_H
#include <stdint.h>
#include <stddef.h>

#define BT_SOCK      "/run/dv-bt.sock"
#define BT_LOCK      "/run/dv-bt.lock"
#define BT_MAXCONN   8
#define BT_MAXDEV    64          /* advertisers remembered */
#define BT_MAXSVC    48
#define BT_MAXCHR    160
#define BT_MTU_WANT  247         /* the ATT MTU asked for (the controller's LE data length 251 - 4) */
#define BT_ATT_MS    10000       /* an ATT request that gets no answer: the link is useless (Core Vol 3 F 3.3.3) */

/* ------------------------------------------------------------ controller state (bt_hci.c) */
enum { HCI_DOWN, HCI_SETUP, HCI_UP, HCI_FAILED };

struct bt_adapter {
    int fd;                      /* /dev/hciN, or a test socket; -1 when there is none */
    int state;                   /* HCI_* */
    char dev[64];                /* its path */
    char why[96];                /* when not up: why, in plain words */
    uint16_t vendor, product;
    uint8_t addr[6];
    uint8_t hci_ver, lmp_ver;
    uint16_t manufacturer, lmp_sub;
    uint8_t features[8];
    uint16_t acl_mtu;            /* LE ACL data packet length */
    int acl_pkts, acl_free;      /* LE ACL buffers in the controller, free of them */
    char fw[64];                 /* what was loaded ("intel/ibt-0041-0041.sfi"), or "" */
    uint64_t next_try;           /* when to look for the device again */
};
extern struct bt_adapter bta;

struct bt_seen {                 /* an advertiser */
    int used;
    uint8_t addr[6], type;       /* type: 0 public, 1 random */
    int8_t rssi;
    uint8_t evtype;              /* the last advertising PDU's type (0 ADV_IND ... 4 SCAN_RSP) */
    uint64_t seen;               /* dv_mono ms */
    char name[32];
    uint8_t data[31], dlen;      /* the last advertising data */
};
extern struct bt_seen bt_seen[BT_MAXDEV];

struct client;

struct gsvc { uint16_t start, end; uint8_t uuid[16]; };
struct gchr { uint16_t decl, value, end, cccd; uint8_t props, uuid[16]; };

struct att_op;
enum { C_FREE, C_FINDING, C_QUEUED, C_CREATING, C_UP, C_CLOSING };

struct bt_conn {
    int state;                   /* C_* */
    int id;                      /* the number clients use */
    struct client *owner;
    char tag[24];                /* the connect request's tag, until it is answered */
    uint8_t addr[6], atype;
    uint16_t handle;
    uint64_t deadline;           /* finding/creating: give up then */
    uint16_t mtu;
    int ready;                   /* discovery done, answered */
    /* L2CAP: a frame being put together from ACL fragments */
    uint8_t *rx;
    uint32_t rxlen, rxwant;
    /* ATT client: one request at a time */
    struct att_op *ops;          /* the queue; the head is the one sent */
    int op_sent;
    uint64_t op_deadline;
    /* the remote GATT database */
    struct gsvc svc[BT_MAXSVC];
    int nsvc;
    struct gchr chr[BT_MAXCHR];
    int nchr;
    int disc_phase, disc_i;
    uint16_t disc_next;
    uint8_t sig_id;              /* L2CAP signalling identifier */
    struct client *downer;       /* a client's disconnect request, answered when the link is down */
    char dtag[24];
};
extern struct bt_conn bt_conns[BT_MAXCONN];

/* ------------------------------------------------------------ dvbt.c: the clients */
void cl_reply(struct client *c, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void cl_event(struct client *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void cl_adv_all(const struct bt_seen *s);
int  cl_scan_wanted(void);
uint64_t bt_now(void);
void bt_hex(char *out, const uint8_t *p, int n);           /* out: 2n + 1 */
void bt_addr_str(char *out, const uint8_t *a);             /* "AA:BB:CC:DD:EE:FF", out 18 */
int  bt_addr_parse(const char *s, uint8_t *a);
void bt_uuid_str(char *out, const uint8_t *u);             /* out 37 */
int  bt_uuid_parse(const char *s, uint8_t *u);             /* 0, -1 */

/* ------------------------------------------------------------ bt_hci.c */
int  hci_open(const char *dev);              /* open and set the controller up: 0, or -errno (bta.why says) */
void hci_close(const char *why);
int  hci_pump(int ms);                       /* read and handle what the controller sent, waiting up to ms: -errno if it went */
int  hci_sync(uint16_t op, const void *p, int plen, uint8_t *rsp, int cap, int ms);   /* the return parameters' length, or -errno */
int  hci_send(uint16_t op, const void *p, int plen);   /* a command, nobody waits for its answer */
int  hci_set_mode(int mode);                 /* BTCTL_MODE */
void hci_tick(void);                         /* timers, scanning, connections */
int  hci_cmd(uint16_t op, const void *p, int plen, void (*done)(void *ctx, int st, const uint8_t *r, int n), void *ctx);
void hci_scan_update(void);
int  bt_connect(struct client *c, const char *tag, const uint8_t *addr, int atype, int ms);
int  bt_disconnect(struct bt_conn *k);
void bt_client_gone(struct client *c);
struct bt_conn *bt_conn_by_id(int id);
void bt_conn_failed(struct bt_conn *k, const char *code, const char *msg);
int  l2cap_send(struct bt_conn *k, uint16_t cid, const uint8_t *p, int n);
uint64_t hci_next_deadline(void);
extern void (*hci_vendor_event)(const uint8_t *p, int n);   /* event FF while setting up */

/* ------------------------------------------------------------ bt_att.c */
void att_input(struct bt_conn *k, const uint8_t *p, int n);
void att_start(struct bt_conn *k);           /* connected: MTU, then discovery */
void att_tick(struct bt_conn *k);
void att_drop(struct bt_conn *k, const char *why);   /* every queued request fails */
int  att_read(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle);
int  att_write(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle, const uint8_t *v, int n, int resp);
int  att_notify(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle, int how);
void att_list(struct bt_conn *k, struct client *c, const char *tag);
void att_client_gone(struct bt_conn *k, struct client *c);

/* ------------------------------------------------------------ bt_intel.c */
int  intel_setup(void);                      /* 0 ready, -errno (bta.why says) */

#endif /* BT_H */
