/* pw.h -- screen-share: DeviOS's libpipewire-0.3.so.0 for Discord (docs/screen-sharing.md).
 *
 * Discord's library for calls (discord_voice) shows a screen the way it does on any Linux desktop: it asks the desktop's portal
 * over D-Bus (dv-discord answers, user/discord/dc_portal.c), gets a PipeWire connection and a node's number, and reads pictures
 * with libpipewire.  DeviOS has no PipeWire: this library is the part of libpipewire that Discord uses, and behind it the
 * "connection" is one to dv-compositor, whose dv_cast_v1 (user/comp/wl_cast.h) gives the pictures of the screen the owner picked.
 *
 * A SHARED OBJECT FROM DEVIOS'S OWN TOOLS.  DeviOS's ld makes static programs only, so pw_elf.asm lays out the ELF header, the
 * symbols and .dynamic by hand and pw.ld puts everything at address 0, one flat file (--oformat binary).  That works because the
 * compiler addresses code and data relative to the instruction (no relocations at all), with one rule for these files:
 *     NO POINTER IN DATA THAT IS SET BEFORE THE PROGRAM RUNS (a static table of functions or strings).
 * Such a pointer would hold its address at 0, not where glibc put the library.  The tables of methods are filled by pw_tables()
 * at run time;
 * No libc either (glibc's would be an import, and the library has none): system calls, memory from mmap, our own strings.
 *
 * WHO CALLS: Discord's capturer in Rust (pipewire-rs), on its own thread, through pw_main_loop_run; nothing here starts a thread.
 * pw_thread_loop_new says no (webrtc's older capturer, which needs one, then reports that it cannot capture). */
#ifndef PW_H
#define PW_H
#include <stdint.h>
#include <stddef.h>

#define PW_VERSION_STR "1.2.7"
#define PW_LOG "/home/user/.cache/discord/pwcast.log"   /* written only when it is there (touch it): calls and numbers, no names */

/* ------------------------------------------------------------ libspa's and libpipewire's structures, as they lie in memory */
struct spa_list { struct spa_list *next, *prev; };
struct spa_callbacks { const void *funcs; void *data; };
struct spa_interface { const char *type; uint32_t version; struct spa_callbacks cb; };
struct spa_hook { struct spa_list link; struct spa_callbacks cb; void (*removed)(struct spa_hook *hook); void *priv; };
struct spa_dict_item { const char *key, *value; };
struct spa_dict { uint32_t flags, n_items; const struct spa_dict_item *items; };
struct pw_properties { struct spa_dict dict; uint32_t flags; };
struct spa_pod { uint32_t size, type; };
struct spa_source { void *loop; void (*func)(struct spa_source *s); void *data; int fd; uint32_t mask, rmask; void *priv; };
struct spa_chunk { uint32_t offset, size; int32_t stride, flags; };
struct spa_data { uint32_t type, flags; int64_t fd; uint32_t mapoffset, maxsize; void *data; struct spa_chunk *chunk; };
struct spa_meta { uint32_t type, size; void *data; };
struct spa_buffer { uint32_t n_metas, n_datas; struct spa_meta *metas; struct spa_data *datas; };
struct pw_buffer { struct spa_buffer *buffer; void *user_data; uint64_t size, requested, time; };
struct spa_meta_header { uint32_t flags, offset; int64_t pts, dts_offset; uint64_t seq; };
struct spa_meta_region { int32_t x, y; uint32_t w, h; };
struct pw_loop { void *system, *loop, *control, *utils; const char *name; };
struct pw_core_info { uint32_t id, cookie; const char *user_name, *host_name, *version, *name; uint64_t change_mask; struct spa_dict *props; };
struct spa_param_info { uint32_t id, flags, user; int32_t seq; uint32_t padding[4]; };
struct pw_node_info {
    uint32_t id, max_input_ports, max_output_ports; uint64_t change_mask; uint32_t n_input_ports, n_output_ports;
    int state; const char *error; struct spa_dict *props; struct spa_param_info *params; uint32_t n_params;
};

struct spa_loop_utils_methods {
    uint32_t version;
    struct spa_source *(*add_io)(void *o, int fd, uint32_t mask, int close, void (*f)(void *d, int fd, uint32_t mask), void *d);
    int (*update_io)(void *o, struct spa_source *s, uint32_t mask);
    struct spa_source *(*add_idle)(void *o, int enabled, void (*f)(void *d), void *d);
    int (*enable_idle)(void *o, struct spa_source *s, int enabled);
    struct spa_source *(*add_event)(void *o, void (*f)(void *d, uint64_t count), void *d);
    int (*signal_event)(void *o, struct spa_source *s);
    struct spa_source *(*add_timer)(void *o, void (*f)(void *d, uint64_t n), void *d);
    int (*update_timer)(void *o, struct spa_source *s, const void *value, const void *interval, int absolute);
    struct spa_source *(*add_signal)(void *o, int sig, void (*f)(void *d, int sig), void *d);
    void (*destroy_source)(void *o, struct spa_source *s);
};
struct spa_loop_control_methods {
    uint32_t version;
    int (*get_fd)(void *o);
    void (*add_hook)(void *o, struct spa_hook *h, const void *hooks, void *d);
    void (*enter)(void *o);
    void (*leave)(void *o);
    int (*iterate)(void *o, int timeout);
    int (*check)(void *o);
};
struct spa_loop_methods {
    uint32_t version;
    int (*add_source)(void *o, struct spa_source *s);
    int (*update_source)(void *o, struct spa_source *s);
    int (*remove_source)(void *o, struct spa_source *s);
    int (*invoke)(void *o, int (*f)(void *loop, int async, uint32_t seq, const void *data, size_t size, void *ud), uint32_t seq,
                  const void *data, size_t size, int block, void *ud);
};
struct pw_core_events {
    uint32_t version;
    void (*info)(void *d, const struct pw_core_info *info);
    void (*done)(void *d, uint32_t id, int seq);
    void (*ping)(void *d, uint32_t id, int seq);
    void (*error)(void *d, uint32_t id, int seq, int res, const char *message);
    void (*remove_id)(void *d, uint32_t id);
    void (*bound_id)(void *d, uint32_t id, uint32_t global_id);
    void (*add_mem)(void *d, uint32_t id, uint32_t type, int fd, uint32_t flags);
    void (*remove_mem)(void *d, uint32_t id);
};
struct pw_core_methods {
    uint32_t version;
    int (*add_listener)(void *o, struct spa_hook *l, const struct pw_core_events *e, void *d);
    int (*hello)(void *o, uint32_t version);
    int (*sync)(void *o, uint32_t id, int seq);
    int (*pong)(void *o, uint32_t id, int seq);
    int (*error)(void *o, uint32_t id, int seq, int res, const char *message);
    void *(*get_registry)(void *o, uint32_t version, size_t user_size);
    void *(*create_object)(void *o, const char *factory, const char *type, uint32_t version, const struct spa_dict *props, size_t user_size);
    int (*destroy)(void *o, void *proxy);
};
struct pw_registry_events {
    uint32_t version;
    void (*global)(void *d, uint32_t id, uint32_t permissions, const char *type, uint32_t version, const struct spa_dict *props);
    void (*global_remove)(void *d, uint32_t id);
};
struct pw_registry_methods {
    uint32_t version;
    int (*add_listener)(void *o, struct spa_hook *l, const struct pw_registry_events *e, void *d);
    void *(*bind)(void *o, uint32_t id, const char *type, uint32_t version, size_t user_size);
    int (*destroy)(void *o, uint32_t id);
};
struct pw_node_events {
    uint32_t version;
    void (*info)(void *d, const struct pw_node_info *info);
    void (*param)(void *d, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param);
};
struct pw_node_methods {
    uint32_t version;
    int (*add_listener)(void *o, struct spa_hook *l, const struct pw_node_events *e, void *d);
    int (*subscribe_params)(void *o, const uint32_t *ids, uint32_t n);
    int (*enum_params)(void *o, int seq, uint32_t id, uint32_t start, uint32_t num, const struct spa_pod *filter);
    int (*set_param)(void *o, uint32_t id, uint32_t flags, const struct spa_pod *param);
    int (*send_command)(void *o, const void *command);
};
struct pw_proxy_events {
    uint32_t version;
    void (*destroy)(void *d);
    void (*bound)(void *d, uint32_t global_id);
    void (*removed)(void *d);
    void (*done)(void *d, int seq);
    void (*error)(void *d, int seq, int res, const char *message);
};
struct pw_stream_events {
    uint32_t version;
    void (*destroy)(void *d);
    void (*state_changed)(void *d, int old, int state, const char *error);
    void (*control_info)(void *d, uint32_t id, const void *control);
    void (*io_changed)(void *d, uint32_t id, void *area, uint32_t size);
    void (*param_changed)(void *d, uint32_t id, const struct spa_pod *param);
    void (*add_buffer)(void *d, struct pw_buffer *b);
    void (*remove_buffer)(void *d, struct pw_buffer *b);
    void (*process)(void *d);
    void (*drained)(void *d);
};

enum { PW_STREAM_STATE_ERROR = -1, PW_STREAM_STATE_UNCONNECTED, PW_STREAM_STATE_CONNECTING, PW_STREAM_STATE_PAUSED, PW_STREAM_STATE_STREAMING };
enum { SPA_PARAM_EnumFormat = 3, SPA_PARAM_Format = 4 };
enum { SPA_DATA_MemFd = 2, SPA_META_Header = 1, SPA_META_VideoCrop = 2, SPA_DATA_FLAG_READABLE = 1 };
enum { SPA_VIDEO_FORMAT_RGBx = 7, SPA_VIDEO_FORMAT_BGRx = 8, SPA_VIDEO_FORMAT_BGRA = 12 };
#define PW_ID_ANY 0xFFFFFFFFu
#define PW_TYPE_NODE "PipeWire:Interface:Node"
#define PW_TYPE_CORE "PipeWire:Interface:Core"
#define PW_TYPE_REGISTRY "PipeWire:Interface:Registry"

/* ------------------------------------------------------------ libpipewire's own functions that these files call too */
struct pw_properties *pw_properties_new(const char *key, ...);
void pw_properties_free(struct pw_properties *p);
int  pw_properties_set(struct pw_properties *p, const char *key, const char *value);
const char *pw_properties_get(const struct pw_properties *p, const char *key);
const char *pw_stream_state_as_string(int state);

/* THE SECOND RULE: static data indexed by a variable (zomb[n], a table in a loop) is addressed absolutely by the compiler
 * ([table + reg*8]); through a pointer it got from here it is relative.  relcheck.py finds what was missed. */
static inline void *pwi_here(void *p) { __asm__("" : "+r"(p)); return p; }

/* ------------------------------------------------------------ pw_base.c: the system, memory, text, the log */
long  pwi_sys(long n, long a, long b, long c, long d, long e, long f);
void *pwi_alloc(size_t n);                              /* zeroed; 0 when there is no memory */
void  pwi_free(void *p);
void  pwi_cpy(void *d, const void *s, size_t n);
void  pwi_set(void *d, int c, size_t n);
size_t pwi_len(const char *s);
int   pwi_cmp(const char *a, const char *b);
char *pwi_dup(const char *s);
uint64_t pwi_now_ns(void);
void  pwi_log(const char *fmt, ...);                    /* %s %d %u %x %p: names of calls and numbers, nothing of the owner's */
int   pwi_close(int fd);
void  pwi_lock(volatile int *l);
void  pwi_unlock(volatile int *l);
void  pw_tables(void);                                  /* the methods' tables, filled at run time (no pointers in data) */
void  pwi_hooks_clean(struct spa_list *head);           /* every listener off, each one's link pointing at itself */
void  pwi_hook_add(struct spa_list *head, struct spa_hook *h, const void *funcs, void *data);
const char *pwi_dict_get(const struct spa_dict *d, const char *key);
/* calls into Discord: each listener's function, if it gave one.  alive: the object still stands (a listener may destroy it,
 * and then every listener's link points at itself: pwi_hooks_clean); the next one is taken before the call, as it may go */
#define PWI_EMIT(head, alive, type, field, ...) do { \
        struct spa_list *pwi_l_ = (head)->next, *pwi_n_; \
        pwi_busy++; \
        for (; pwi_l_ && pwi_l_ != (head) && (alive); pwi_l_ = pwi_n_) { \
            pwi_n_ = pwi_l_->next; \
            struct spa_hook *pwi_h_ = (struct spa_hook *)pwi_l_; \
            const type *pwi_e_ = pwi_h_->cb.funcs; \
            if (pwi_e_ && pwi_e_->field) pwi_e_->field(pwi_h_->cb.data, ##__VA_ARGS__); \
            if (pwi_n_ == pwi_l_) break; \
        } \
        pwi_busy--; } while (0)

/* ------------------------------------------------------------ pw_loop.c */
struct pwi_loop;
struct pwi_src {
    struct spa_source s;                                /* what Discord holds a pointer to */
    int kind, dead, on, close_fd;
    void *f, *d;
    uint64_t count, due, every;                         /* an event's signals; a timer's next time and interval, in ns */
    struct pwi_src *next;
    struct pwi_loop *l;
};
enum { SRC_IO = 1, SRC_IDLE, SRC_EVENT, SRC_TIMER, SRC_SIGNAL, SRC_OURS };
struct pwi_loop {
    struct pw_loop pub;                                 /* first: struct pw_loop * is this */
    struct spa_interface system, loop, control, utils;
    struct pwi_src *srcs;
    int wake[2];                                        /* a pipe: another thread signals an event or quits */
    volatile int lk;
    int running;                                        /* pw_main_loop_run */
    void (*ours)(struct pwi_loop *l, void *d, int fd, uint32_t revents);   /* SRC_OURS: our connections to dv-compositor */
};
struct pwi_loop *pwi_loop_new(void);
void pwi_loop_free(struct pwi_loop *l);
struct pwi_src *pwi_ours_add(struct pwi_loop *l, int fd, void *d);     /* polled for us: pwi_core_ready() */
void pwi_ours_mask(struct pwi_src *s, uint32_t mask);
void pwi_ours_off(struct pwi_src *s);                  /* its fd is not polled any more; its work still runs */
void pwi_src_drop(struct pwi_src *s);
int  pwi_iterate(struct pwi_loop *l, int timeout_ms);
void pwi_wake(struct pwi_loop *l);
extern int pwi_busy;                                    /* > 0 in a pass of the loop or a call into Discord: what is destroyed then */
void pwi_later(void *p, void (*fr)(void *p));          /* is freed at the end of the pass (pwi_reap), never under a caller's feet */
void pwi_reap(void);

/* ------------------------------------------------------------ pw_stream.c's stream (pw_core.c keeps the list) */
#define PWI_BUFS 3                                      /* dv-compositor's CAST_BUFS: at most so many pictures in a pool */
struct pwi_pool { int fd; uint8_t *map; size_t size; uint32_t w, h, stride, count, one; };
struct pwi_stream {
    struct pwi_stream *next;                            /* the core's streams */
    struct pwi_core *core;
    char *name;
    struct pw_properties *props;
    struct spa_list hooks;
    int state, dead, connected, active, opened;
    const char *error;
    char errbuf[96];
    int err_pending;                                    /* the state goes to ERROR with errbuf, from the loop */
    uint32_t target, flags, node_id, wl_id;
    uint64_t reopened_ns;
    struct pwi_pool cur, old;                           /* old: the pool before the screen's size changed, until Discord let it go */
    int fresh, nbuf;                                    /* fresh: cur came and Discord has not heard of it; nbuf: buffers it was given */
    int st[PWI_BUFS];                                   /* 0 dv-compositor's, 1 ours (waits for dequeue), 2 Discord's */
    int ready[PWI_BUFS], nready, news;
    uint64_t seq;
    struct pw_buffer pb[PWI_BUFS];
    struct spa_buffer sb[PWI_BUFS];
    struct spa_data sd[PWI_BUFS];
    struct spa_chunk ch[PWI_BUFS];
    struct spa_meta meta[PWI_BUFS][2];
    struct spa_meta_header mh[PWI_BUFS];
    struct spa_meta_region crop[PWI_BUFS];
};

/* ------------------------------------------------------------ pw_core.c */
struct pwi_core;
void pwi_core_ready(struct pwi_loop *l, void *d, int fd, uint32_t revents);
int  pwi_core_work(struct pwi_core *c);                 /* 1: it has something to do without waiting */
int  pwi_core_send(struct pwi_core *c, uint32_t id, uint32_t op, const char *sig, ...);
uint32_t pwi_core_newid(struct pwi_core *c);
int  pwi_core_cast(struct pwi_core *c);                 /* the bound dv_cast_v1's id, 0 not yet, -1 never */
struct pwi_loop *pwi_core_loop(struct pwi_core *c);
void pwi_core_attach(struct pwi_core *c, struct pwi_stream *s);
void pwi_core_detach(struct pwi_core *c, struct pwi_stream *s);
void pwi_core_flush(struct pwi_core *c);
void pwi_core_node_gone(struct pwi_core *c, uint32_t id);   /* the registry's listeners hear global_remove */
int  pwi_core_node_size(struct pwi_core *c, uint32_t id, uint32_t *w, uint32_t *h);   /* -1: no such share */
uint32_t pwi_core_first_node(struct pwi_core *c);

/* ------------------------------------------------------------ pw_stream.c */
void pwi_stream_core_up(struct pwi_stream *s);          /* the core has dv_cast_v1 now: open what waited */
void pwi_stream_core_gone(struct pwi_stream *s, const char *why);
int  pwi_stream_event(struct pwi_stream *s, uint32_t id, uint32_t op, const uint8_t *p, uint32_t n, int fd);   /* 1: it was its object's */
int  pwi_stream_work(struct pwi_stream *s);
void pwi_stream_run(struct pwi_stream *s);              /* what waits: process */
int  pwi_pod_format(uint8_t *b, size_t cap, uint32_t id, uint32_t fmt, uint32_t w, uint32_t h);    /* a video format pod: its size */
#endif
