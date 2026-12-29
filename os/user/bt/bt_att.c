/* bt_att.c -- dvbt's GATT client on ATT (Bluetooth Core 5.x Vol 3 Parts F and G), over L2CAP's
 * fixed channel 4.
 *
 * After a connection comes up: Exchange MTU (247 asked for), then the whole database is found --
 * primary services (Read By Group Type 2800), each service's characteristics (Read By Type 2803), and
 * for each characteristic that can notify or indicate its descriptors (Find Information), for the
 * Client Characteristic Configuration (2902).  Only then is the connect request answered, with the
 * list, as bleak's connect() does.  Requests go one at a time (ATT allows no more); a request that
 * gets no answer in 10 s makes the link useless (Vol 3 F 3.3.3): the link is dropped.
 *
 * Reads follow with Read Blob while the value fills a whole PDU (up to 512 bytes); writes with a
 * response are Write Request, without one Write Command (sent at once, beside a request in flight);
 * notifications and indications go to the client that made the connection (indications are
 * confirmed).  DeviOS's own GATT server is empty: a peer's discovery finds nothing, its reads and
 * writes are refused, its MTU exchange is answered. */
#include "bt.h"
#include "klib.h"
#include "debug.h"

enum { OP_MTU, OP_DISC, OP_READ, OP_WRITE, OP_CCCD };

struct att_op {
    struct att_op *next;
    int type;
    struct client *cl;
    char tag[24];
    uint16_t handle, off;
    int len;
    uint8_t data[512];
};

static const uint8_t base_uuid[16] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0, 0, 0, 0 };

static void uuid16(uint8_t *u, uint16_t v) { memcpy(u, base_uuid, 16); put_le16(u + 12, v); }
static int is_uuid16(const uint8_t *u, uint16_t v) { uint8_t t[16]; uuid16(t, v); return !memcmp(t, u, 16); }

static void send_err(struct bt_conn *k, uint8_t req, uint16_t h, uint8_t code)
{
    uint8_t e[5] = { 0x01, req, (uint8_t)h, (uint8_t)(h >> 8), code };
    l2cap_send(k, 4, e, 5);
}

/* ------------------------------------------------------------------- the queue */
static void op_send(struct bt_conn *k);

static void op_done(struct bt_conn *k)
{
    struct att_op *o = k->ops;
    if (!o) return;
    k->ops = o->next;
    k->op_sent = 0;
    kmfree(o);
    op_send(k);
}

static struct att_op *op_new(struct bt_conn *k, int type, struct client *c, const char *tag)
{
    struct att_op *o = kzalloc(sizeof *o);
    if (!o) return 0;
    o->type = type;
    o->cl = c;
    if (tag) strlcpy(o->tag, tag, sizeof o->tag);
    struct att_op **pp = &k->ops;
    while (*pp) pp = &(*pp)->next;
    *pp = o;
    return o;
}

static void op_fail(struct bt_conn *k, const char *code, const char *msg)
{
    struct att_op *o = k->ops;
    if (o && o->cl && o->tag[0]) cl_reply(o->cl, o->tag, "err %s %s", code, msg);
    op_done(k);
}

static void disc_send(struct bt_conn *k)
{
    uint8_t q[7];
    if (k->disc_phase == 0) {
        q[0] = 0x10; put_le16(q + 1, k->disc_next); put_le16(q + 3, 0xFFFF); put_le16(q + 5, 0x2800);
        l2cap_send(k, 4, q, 7);
    } else if (k->disc_phase == 1) {
        q[0] = 0x08; put_le16(q + 1, k->disc_next); put_le16(q + 3, k->svc[k->disc_i].end); put_le16(q + 5, 0x2803);
        l2cap_send(k, 4, q, 7);
    } else {
        q[0] = 0x04; put_le16(q + 1, k->disc_next); put_le16(q + 3, k->chr[k->disc_i].end);
        l2cap_send(k, 4, q, 5);
    }
}

static void op_send(struct bt_conn *k)
{
    struct att_op *o = k->ops;
    if (!o || k->op_sent || k->state != C_UP) return;
    uint8_t q[4 + 512];
    int n = 0;
    switch (o->type) {
    case OP_MTU: q[0] = 0x02; put_le16(q + 1, BT_MTU_WANT); n = 3; break;
    case OP_DISC: disc_send(k); break;
    case OP_READ:
        if (!o->off) { q[0] = 0x0A; put_le16(q + 1, o->handle); n = 3; }
        else { q[0] = 0x0C; put_le16(q + 1, o->handle); put_le16(q + 3, o->off); n = 5; }
        break;
    case OP_WRITE:
    case OP_CCCD:
        q[0] = 0x12; put_le16(q + 1, o->handle); memcpy(q + 3, o->data, (size_t)o->len); n = 3 + o->len;
        break;
    }
    if (n) l2cap_send(k, 4, q, n);
    k->op_sent = 1;
    k->op_deadline = bt_now() + BT_ATT_MS;
}

/* ------------------------------------------------------------------- discovery */
static void disc_finish(struct bt_conn *k)
{
    k->ready = 1;
    if (k->owner && k->tag[0]) {
        att_list(k, k->owner, k->tag);
        cl_reply(k->owner, k->tag, "ok %d %u", k->id, k->mtu);
        k->tag[0] = 0;
    }
    klog(KLOG_INFO, "dvbt: connection %d ready: MTU %u, %d services, %d characteristics", k->id, k->mtu, k->nsvc, k->nchr);
    op_done(k);
}

/* the next characteristic whose descriptors are wanted (it notifies or indicates and has room for them) */
static void disc_next_chr(struct bt_conn *k, int from)
{
    for (int i = from; i < k->nchr; i++)
        if ((k->chr[i].props & 0x30) && k->chr[i].value < k->chr[i].end) {
            k->disc_i = i;
            k->disc_next = (uint16_t)(k->chr[i].value + 1);
            k->op_sent = 0;
            op_send(k);
            return;
        }
    disc_finish(k);
}

static void disc_chr_phase(struct bt_conn *k, int from)
{
    for (int i = from; i < k->nsvc; i++) {
        if (k->svc[i].start > k->svc[i].end) continue;
        k->disc_phase = 1;
        k->disc_i = i;
        k->disc_next = k->svc[i].start;
        k->op_sent = 0;
        op_send(k);
        return;
    }
    /* every characteristic's end: the next declaration in its service, else the service's end */
    for (int i = 0; i < k->nchr; i++) {
        struct gchr *c = &k->chr[i];
        c->end = 0xFFFF;
        for (int s = 0; s < k->nsvc; s++) if (c->decl >= k->svc[s].start && c->decl <= k->svc[s].end) c->end = k->svc[s].end;
        if (i + 1 < k->nchr && k->chr[i + 1].decl > c->decl && k->chr[i + 1].decl - 1 < c->end) c->end = (uint16_t)(k->chr[i + 1].decl - 1);
    }
    k->disc_phase = 2;
    disc_next_chr(k, 0);
}

static void disc_input(struct bt_conn *k, const uint8_t *p, int n)
{
    if (p[0] == 0x01) {                                 /* Error Response */
        if (n >= 5 && p[4] == 0x0A) {                   /* Attribute Not Found: this step is complete */
            if (k->disc_phase == 0) disc_chr_phase(k, 0);
            else if (k->disc_phase == 1) disc_chr_phase(k, k->disc_i + 1);
            else disc_next_chr(k, k->disc_i + 1);
            return;
        }
        char m[80];
        ksnprintf(m, sizeof m, "failed to discover services (ATT error 0x%02x)", n >= 5 ? p[4] : 0);
        struct bt_conn *kk = k;
        bt_conn_failed(kk, "att", m);
        return;
    }
    if (k->disc_phase == 0 && p[0] == 0x11 && n >= 2) {
        int l = p[1];
        uint16_t last = 0xFFFF;
        if (l != 6 && l != 20) { disc_chr_phase(k, 0); return; }
        for (int o = 2; o + l <= n; o += l) {
            uint16_t s = get_le16(p + o), e = get_le16(p + o + 2);
            last = e;
            if (k->nsvc >= BT_MAXSVC) continue;
            struct gsvc *g = &k->svc[k->nsvc++];
            g->start = s; g->end = e;
            if (l == 6) uuid16(g->uuid, get_le16(p + o + 4)); else memcpy(g->uuid, p + o + 4, 16);
        }
        if (last == 0xFFFF || last < k->disc_next) disc_chr_phase(k, 0);
        else { k->disc_next = (uint16_t)(last + 1); k->op_sent = 0; op_send(k); }
        return;
    }
    if (k->disc_phase == 1 && p[0] == 0x09 && n >= 2) {
        int l = p[1];
        uint16_t last = 0;
        if (l != 7 && l != 21) { disc_chr_phase(k, k->disc_i + 1); return; }
        for (int o = 2; o + l <= n; o += l) {
            uint16_t d = get_le16(p + o);
            last = d;
            if (k->nchr >= BT_MAXCHR) continue;
            struct gchr *c = &k->chr[k->nchr++];
            memset(c, 0, sizeof *c);
            c->decl = d;
            c->props = p[o + 2];
            c->value = get_le16(p + o + 3);
            if (l == 7) uuid16(c->uuid, get_le16(p + o + 5)); else memcpy(c->uuid, p + o + 5, 16);
        }
        if (last < k->disc_next || last >= k->svc[k->disc_i].end) disc_chr_phase(k, k->disc_i + 1);
        else { k->disc_next = (uint16_t)(last + 1); k->op_sent = 0; op_send(k); }
        return;
    }
    if (k->disc_phase == 2 && p[0] == 0x05 && n >= 2) {
        int l = p[1] == 1 ? 4 : p[1] == 2 ? 18 : 0;
        uint16_t last = 0;
        struct gchr *c = &k->chr[k->disc_i];
        if (!l) { disc_next_chr(k, k->disc_i + 1); return; }
        for (int o = 2; o + l <= n; o += l) {
            uint16_t h = get_le16(p + o);
            last = h;
            if (l == 4 && get_le16(p + o + 2) == 0x2902) c->cccd = h;
            if (l == 18 && is_uuid16(p + o + 2, 0x2902)) c->cccd = h;
        }
        if (last < k->disc_next || last >= c->end) disc_next_chr(k, k->disc_i + 1);
        else { k->disc_next = (uint16_t)(last + 1); k->op_sent = 0; op_send(k); }
        return;
    }
    bt_conn_failed(k, "att", "failed to discover services (an answer that makes no sense)");
}

/* ------------------------------------------------------------------- input */
static void server_request(struct bt_conn *k, const uint8_t *p, int n)
{
    uint8_t op = p[0];
    uint16_t h = n >= 3 ? get_le16(p + 1) : 0;
    switch (op) {
    case 0x02:                                          /* Exchange MTU Request from the peer */
        if (n >= 3) {
            uint16_t m = get_le16(p + 1);
            uint8_t r[3] = { 0x03, (uint8_t)BT_MTU_WANT, (uint8_t)(BT_MTU_WANT >> 8) };
            l2cap_send(k, 4, r, 3);
            m = m < BT_MTU_WANT ? m : BT_MTU_WANT;
            if (m > 23) k->mtu = m;
        }
        return;
    case 0x04: case 0x06: case 0x08: case 0x10:         /* discovery of our database: there is nothing */
        send_err(k, op, h, 0x0A);
        return;
    case 0x0A: case 0x0C: case 0x0E: case 0x12: case 0x20:
        send_err(k, op, h, 0x01);                       /* invalid handle */
        return;
    case 0x52: case 0xD2: case 0x1E: return;            /* write command, signed write, confirmation: nothing to say */
    default:
        if (!(op & 0x40)) send_err(k, op, h, 0x06);     /* request not supported */
        return;
    }
}

void att_input(struct bt_conn *k, const uint8_t *p, int n)
{
    if (n < 1) return;
    uint8_t op = p[0];
    if (op == 0x1B || op == 0x1D) {                     /* notification, indication */
        if (n < 3) return;
        if (op == 0x1D) { uint8_t c = 0x1E; l2cap_send(k, 4, &c, 1); }
        if (k->owner && k->ready) {
            char hx[2 * 512 + 1];
            int m = n - 3 > 512 ? 512 : n - 3;
            bt_hex(hx, p + 3, m);
            cl_event(k->owner, "ntf %d 0x%04x %s", k->id, get_le16(p + 1), m ? hx : "-");
        }
        return;
    }
    int rsp = op == 0x01 || op == 0x03 || op == 0x05 || op == 0x07 || op == 0x09 || op == 0x0B || op == 0x0D ||
              op == 0x11 || op == 0x13 || op == 0x17 || op == 0x19;
    if (!rsp) { server_request(k, p, n); return; }
    struct att_op *o = k->ops;
    if (!o || !k->op_sent) return;                      /* an answer nobody asked for */
    if (op == 0x01 && n >= 5 && o->type != OP_DISC) {
        if (o->type == OP_MTU) { op_done(k); return; }  /* no MTU exchange: 23 */
        if (o->type == OP_READ && o->off && (p[4] == 0x0B || p[4] == 0x07)) goto read_done;   /* not long after all */
        char m[64];
        ksnprintf(m, sizeof m, "0x%02x the device refused (ATT error 0x%02x)", p[4], p[4]);
        op_fail(k, "att", m);
        return;
    }
    switch (o->type) {
    case OP_MTU:
        if (op == 0x03 && n >= 3) {
            uint16_t m = get_le16(p + 1);
            m = m < BT_MTU_WANT ? m : BT_MTU_WANT;
            k->mtu = m > 23 ? m : 23;
        }
        op_done(k);
        return;
    case OP_DISC:
        disc_input(k, p, n);
        return;
    case OP_READ:
        if (op != 0x0B && op != 0x0D) { op_fail(k, "att", "an answer that makes no sense"); return; }
        {
            int m = n - 1;
            if (o->len + m > 512) m = 512 - o->len;
            memcpy(o->data + o->len, p + 1, (size_t)m);
            o->len += m;
            if (n - 1 == k->mtu - 1 && o->len < 512) {  /* a full PDU: there may be more */
                o->off = (uint16_t)o->len;
                k->op_sent = 0;
                op_send(k);
                return;
            }
        }
    read_done:
        if (o->cl && o->tag[0]) {
            char hx[2 * 512 + 1];
            bt_hex(hx, o->data, o->len);
            cl_reply(o->cl, o->tag, "ok %s", o->len ? hx : "-");
        }
        op_done(k);
        return;
    case OP_WRITE:
    case OP_CCCD:
        if (op != 0x13) { op_fail(k, "att", "an answer that makes no sense"); return; }
        if (o->cl && o->tag[0]) cl_reply(o->cl, o->tag, "ok");
        op_done(k);
        return;
    }
}

/* ------------------------------------------------------------------- the daemon's side */
void att_start(struct bt_conn *k)
{
    k->mtu = 23;
    k->nsvc = k->nchr = 0;
    k->disc_phase = 0;
    k->disc_next = 1;
    op_new(k, OP_MTU, 0, 0);
    op_new(k, OP_DISC, 0, 0);
    op_send(k);
}

void att_tick(struct bt_conn *k)
{
    if (!k->op_sent || bt_now() < k->op_deadline) return;
    klog(KLOG_WARN, "dvbt: connection %d: no ATT answer in %d s: dropping the link", k->id, BT_ATT_MS / 1000);
    if (!k->ready) { bt_conn_failed(k, "timeout", "failed to discover services: the device did not answer in time"); return; }
    att_drop(k, "the device did not answer in time");
    bt_disconnect(k);
}

void att_drop(struct bt_conn *k, const char *why)
{
    while (k->ops) {
        struct att_op *o = k->ops;
        k->ops = o->next;
        if (o->cl && o->tag[0]) cl_reply(o->cl, o->tag, "err disconnected %s", why);
        kmfree(o);
    }
    k->op_sent = 0;
}

void att_client_gone(struct bt_conn *k, struct client *c)
{
    for (struct att_op *o = k->ops; o; o = o->next) if (o->cl == c) o->cl = 0;
}

static int need_ready(struct bt_conn *k, struct client *c, const char *tag)
{
    if (k->state != C_UP || !k->ready) { cl_reply(c, tag, "err disconnected not connected"); return 0; }
    return 1;
}

int att_read(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle)
{
    if (!need_ready(k, c, tag)) return -ENOTCONN;
    struct att_op *o = op_new(k, OP_READ, c, tag);
    if (!o) { cl_reply(c, tag, "err nomem out of memory"); return -ENOMEM; }
    o->handle = handle;
    op_send(k);
    return 0;
}

int att_write(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle, const uint8_t *v, int n, int resp)
{
    if (!need_ready(k, c, tag)) return -ENOTCONN;
    if (n > k->mtu - 3) { cl_reply(c, tag, "err invalid value longer than %d bytes (MTU %u)", k->mtu - 3, k->mtu); return -EMSGSIZE; }
    if (!resp) {                                        /* Write Command: no answer, no queue */
        uint8_t q[3 + 512];
        q[0] = 0x52;
        put_le16(q + 1, handle);
        memcpy(q + 3, v, (size_t)n);
        int r = l2cap_send(k, 4, q, 3 + n);
        if (r) cl_reply(c, tag, "err disconnected %s", kstrerror(r));
        else cl_reply(c, tag, "ok");
        return r;
    }
    struct att_op *o = op_new(k, OP_WRITE, c, tag);
    if (!o) { cl_reply(c, tag, "err nomem out of memory"); return -ENOMEM; }
    o->handle = handle;
    memcpy(o->data, v, (size_t)n);
    o->len = n;
    op_send(k);
    return 0;
}

int att_notify(struct bt_conn *k, struct client *c, const char *tag, uint16_t handle, int how)
{
    if (!need_ready(k, c, tag)) return -ENOTCONN;
    struct gchr *ch = 0;
    for (int i = 0; i < k->nchr && !ch; i++) if (k->chr[i].value == handle || k->chr[i].decl == handle) ch = &k->chr[i];
    if (!ch) { cl_reply(c, tag, "err invalid no characteristic at handle 0x%04x", handle); return -ENOENT; }
    if (!ch->cccd) { cl_reply(c, tag, "err invalid that characteristic cannot notify (no 2902 descriptor)"); return -ENOENT; }
    struct att_op *o = op_new(k, OP_CCCD, c, tag);
    if (!o) { cl_reply(c, tag, "err nomem out of memory"); return -ENOMEM; }
    o->handle = ch->cccd;
    put_le16(o->data, (uint16_t)how);
    o->len = 2;
    op_send(k);
    return 0;
}

void att_list(struct bt_conn *k, struct client *c, const char *tag)
{
    char u[37];
    for (int s = 0; s < k->nsvc; s++) {
        bt_uuid_str(u, k->svc[s].uuid);
        cl_reply(c, tag, "svc 0x%04x 0x%04x %s", k->svc[s].start, k->svc[s].end, u);
        for (int i = 0; i < k->nchr; i++) {
            struct gchr *ch = &k->chr[i];
            if (ch->decl < k->svc[s].start || ch->decl > k->svc[s].end) continue;
            bt_uuid_str(u, ch->uuid);
            cl_reply(c, tag, "chr 0x%04x 0x%04x 0x%02x 0x%04x %s", ch->decl, ch->value, ch->props, ch->cccd, u);
        }
    }
}
