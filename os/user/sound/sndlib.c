/* sndlib.c -- voices, mixing ahead into a
 * /dev/snd/dvsnd stream, WAV decoding and sound.conf (snd.h).  Moved here
 * from kernel/addons/sound/sound.c and kernel/wav.c in stage 7. */
#include "snd.h"
#include "sound.h"
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

#define CHUNK 256
#define NO_END (~0ull)

long snd_ioctl(int fd, uint32_t req, long arg) { return dv_syscall(16, fd, (long)req, arg, 0, 0, 0); }

static long out_io(struct snd_out *o, uint32_t req, long arg)
{
    return o->io ? o->io(o, req, arg) : snd_ioctl(o->fd, req, arg);
}

int snd_open(void) { return dv_open(SND_DEV, 2 | DV_O_CLOEXEC, 0); }

int snd_info(int fd, struct snd_info *in)
{
    memset(in, 0, sizeof *in);
    return (int)snd_ioctl(fd, SNDIO_INFO, (long)in);
}

uint32_t snd_cubic_q16(int pct)
{
    pct = KCLAMP(pct, 0, 100);
    return (uint32_t)(((uint64_t)pct * pct * pct * 65536 + 500000) / 1000000);
}

void snd_printf(int fd, const char *fmt, ...)
{
    char b[512];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) dv_write(fd, b, (size_t)n);
}

/* ------------------------------------------------------------ the stream */
int snd_out_init(struct snd_out *o, int fd, int drain)
{
    memset(o, 0, sizeof *o);
    o->fd = fd;
    o->dirty = NO_END;
    long r = snd_ioctl(fd, SNDIO_STREAM, SND_RING);
    if (r < 0) return (int)r;
    void *p = dv_mmap(0, (size_t)SND_RING * 4, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fd, 0);
    if (p == DV_MAP_FAILED || (long)p < 0 && (long)p > -4096) return -ENOMEM;
    o->ring = p;
    o->n = SND_RING;
    if (drain) snd_ioctl(fd, SNDIO_FLAGS, SNDF_DRAIN);
    return 0;
}

int snd_out_init_mem(struct snd_out *o, int16_t *ring, uint32_t frames,
                     long (*io)(struct snd_out *o, uint32_t req, long arg), void *ctx)
{
    memset(o, 0, sizeof *o);
    o->fd = -1;
    o->dirty = NO_END;
    o->ring = ring;
    o->n = frames;
    o->io = io;
    o->io_ctx = ctx;
    return 0;
}

static void refresh(struct snd_out *o)
{
    struct snd_write w;
    memset(&w, 0, sizeof w);
    if (out_io(o, SNDIO_POS, (long)&w) == 0) {
        o->running = w.running;
        o->pos = w.running ? w.pos : o->wr;    /* stopped: what was written has played */
    }
}

static void voice_free(struct snd_voice *v)
{
    kmfree(v->owned);
    v->owned = 0;
    v->pcm = 0;
}

int snd_out_add(struct snd_out *o, const int16_t *pcm, void *owned, uint32_t n, uint32_t rate, int ch,
                int vol, int loop)
{
    if (!pcm || !n || (ch != 1 && ch != 2) || rate < 1000 || rate > 192000) {
        kmfree(owned);
        return -EINVAL;
    }
    int k = 0;
    while (k < SND_NV && o->v[k].pcm)
        k++;
    if (k == SND_NV) {
        kmfree(owned);
        return -EBUSY;
    }
    refresh(o);
    struct snd_voice *v = &o->v[k];
    v->owned = owned;
    v->n = n;
    v->step = (uint32_t)(((uint64_t)rate << 16) / SOUND_RATE);
    v->ch = (uint8_t)ch;
    v->loop = loop != 0;
    v->vol = (uint16_t)KCLAMP(vol, 0, 256);
    v->start = o->running ? o->pos + SND_LAT : o->wr;
    if (v->start < o->wr && v->start < o->dirty) o->dirty = v->start;
    v->end = v->loop ? NO_END : v->start + (((uint64_t)n << 16) + v->step - 1) / v->step;
    v->pcm = pcm;
    return k;
}

int snd_out_active(struct snd_out *o, int i) { return i >= 0 && i < SND_NV && o->v[i].pcm; }

uint32_t snd_out_left_ms(struct snd_out *o, int i)
{
    if (!snd_out_active(o, i)) return 0;
    struct snd_voice *v = &o->v[i];
    if (v->end == NO_END) return ~0u;
    uint64_t p = o->running ? o->pos : o->wr;
    if (v->end <= p) return 0;
    uint64_t f = v->end - p + (o->running ? 0 : 144);   /* a stopped stream starts 3 ms after the write */
    return (uint32_t)((f + 47) / 48);
}

/* one voice into acc over stream frames [a, a + n) (linear resampling,
 * mono to both sides, the voice's volume; acc in Q8) */
static void mix_voice(const struct snd_voice *v, uint64_t a, uint32_t n, int32_t *acc)
{
    uint64_t s = a > v->start ? a : v->start, e = a + n < v->end ? a + n : v->end;
    if (s >= e) return;
    int32_t *p = acc + (s - a) * 2;
    uint64_t lim = (uint64_t)v->n << 16, pos = (s - v->start) * v->step;
    if (v->loop) pos %= lim;
    int32_t vol = v->vol;
    for (uint64_t t = s; t < e; t++, p += 2) {
        uint32_t i = (uint32_t)(pos >> 16), j = i + 1;
        int32_t f = (int32_t)((pos & 0xFFFF) >> 1);
        if (j >= v->n) j = v->loop ? 0 : i;
        const int16_t *x0 = v->pcm + i * v->ch, *x1 = v->pcm + j * v->ch;
        int32_t l = x0[0] + (((x1[0] - x0[0]) * f) >> 15), r = l;
        if (v->ch == 2) r = x0[1] + (((x1[1] - x0[1]) * f) >> 15);
        p[0] += l * vol;
        p[1] += r * vol;
        pos += v->step;
        if (pos >= lim) {
            if (!v->loop) break;
            pos -= lim;
        }
    }
}

static void render(struct snd_out *o, uint64_t a, uint64_t b)
{
    int32_t acc[CHUNK * 2];
    while (a < b) {
        uint32_t n = b - a > CHUNK ? CHUNK : (uint32_t)(b - a);
        for (uint32_t i = 0; i < n * 2; i++) acc[i] = 0;
        for (int k = 0; k < SND_NV; k++)
            if (o->v[k].pcm) mix_voice(&o->v[k], a, n, acc);
        for (uint32_t i = 0; i < n; i++) {
            int16_t *d = o->ring + ((a + i) % o->n) * 2;
            for (int c = 0; c < 2; c++) {
                int32_t s = (acc[i * 2 + c] + 128) >> 8;
                d[c] = (int16_t)KCLAMP(s, -32768, 32767);
            }
        }
        a += n;
    }
}

int snd_out_pump(struct snd_out *o)
{
    refresh(o);
    uint64_t p = o->pos, maxend = 0;
    int any = 0;
    for (int k = 0; k < SND_NV; k++) {
        struct snd_voice *v = &o->v[k];
        if (!v->pcm) continue;
        if (v->end <= p) { voice_free(v); continue; }
        any = 1;
        if (v->end > maxend) maxend = v->end;
    }
    if (!any) {
        o->dirty = NO_END;
        return -1;
    }
    uint64_t lim = p + o->n - SND_GUARD;
    uint64_t tgt = maxend < lim ? maxend : lim;
    uint64_t from = o->dirty < o->wr ? o->dirty : o->wr;
    if (o->running && from < p) from = p;
    if (!o->running) from = o->wr;
    if (from < o->wr && tgt < o->wr) tgt = o->wr;   /* a remix keeps what was written after it */
    if (tgt > from) {
        render(o, from, tgt);
        struct snd_write w;
        memset(&w, 0, sizeof w);
        w.from = from;
        w.end = tgt;
        if (out_io(o, SNDIO_WRITE, (long)&w) == 0) {
            o->running = w.running;
            o->pos = w.pos;
        }
        if (tgt > o->wr) o->wr = tgt;
    }
    o->dirty = NO_END;
    if (o->wr < maxend) return 40;
    uint64_t left = maxend > o->pos ? (maxend - o->pos) / 48 + 5 : 5;
    return left > 250 ? 250 : (int)left;
}

/* ------------------------------------------------------------ WAV */
int snd_wav_parse(const void *buf, size_t len, struct snd_wav *w)
{
    const uint8_t *b = buf, *fmt = 0;
    uint32_t fsz = 0;
    if (!b || len < 12 || memcmp(b, "RIFF", 4) || memcmp(b + 8, "WAVE", 4))
        return -EINVAL;
    memset(w, 0, sizeof *w);
    for (size_t o = 12; o + 8 <= len;) {
        uint32_t sz = get_le32(b + o + 4);
        const uint8_t *c = b + o + 8;
        size_t avail = len - o - 8;
        if (!memcmp(b + o, "fmt ", 4) && sz >= 16 && sz <= avail) {
            fmt = c;
            fsz = sz;
        } else if (!memcmp(b + o, "data", 4) && fmt) {
            w->data = c;
            w->bytes = (uint32_t)(sz < avail ? sz : avail);   /* a truncated file plays what is there */
            break;
        }
        if (sz > avail) break;
        o += 8 + sz + (sz & 1);
    }
    if (!fmt || !w->data) return -EINVAL;
    uint16_t tag = get_le16(fmt);
    w->channels = get_le16(fmt + 2);
    w->rate = get_le32(fmt + 4);
    w->bits = get_le16(fmt + 14);
    if (tag == 0xFFFE && fsz >= 40)     /* WAVE_FORMAT_EXTENSIBLE: the subformat GUID's first 2 bytes */
        tag = get_le16(fmt + 24);
    if (tag != 1 || (w->channels != 1 && w->channels != 2) || (w->bits != 8 && w->bits != 16) ||
        w->rate < 1000 || w->rate > 192000)
        return -EINVAL;
    w->frames = w->bytes / (w->channels * (w->bits / 8u));
    return w->frames ? 0 : -EINVAL;
}

int16_t *snd_wav_pcm16(const struct snd_wav *w)
{
    uint32_t n = w->frames * w->channels;
    int16_t *o = kmalloc((size_t)n * 2 + 2);
    if (!o) return 0;
    for (uint32_t i = 0; i < n; i++)
        o[i] = w->bits == 8 ? (int16_t)((w->data[i] - 128) << 8) : (int16_t)get_le16(w->data + i * 2);
    return o;
}

/* ------------------------------------------------------------ sound.conf
 * version= (startup-sound): SND_CONF_VERSION 2 came with the new startup sound, which the owner wants
 * on.  A file from before it (no version=) gets startup=1 once, whatever it said: snd_conf_load returns 1 and the
 * caller saves it, with the version, so a later "off" in Settings stays off. */
int snd_conf_load(int *vol, int *mute, int *events, int *startup)
{
    char *b;
    size_t len;
    int ver = 1;
    int r = vfs_read_all(SND_CONF, (void **)&b, &len, 4096);
    if (r < 0) return r;
    for (char *l = b; l && *l;) {
        char *nl = strchr(l, '\n');
        if (nl) *nl++ = 0;
        char *eq = strchr(l, '=');
        if (eq) {
            int v = (int)kstrtol(eq + 1, 0, 10);
            *eq = 0;
            if (!strcmp(l, "volume")) *vol = KCLAMP(v, 0, 100);
            else if (!strcmp(l, "mute")) *mute = v != 0;
            else if (!strcmp(l, "events")) *events = v != 0;
            else if (!strcmp(l, "startup")) *startup = v != 0;
            else if (!strcmp(l, "version")) ver = v;
        }
        l = nl;
    }
    kmfree(b);
    if (ver >= SND_CONF_VERSION) return 0;
    *startup = 1;
    return 1;
}

int snd_conf_save(int vol, int mute, int events, int startup)
{
    char b[96];
    int n = ksnprintf(b, sizeof b, "volume=%d\nmute=%d\nevents=%d\nstartup=%d\nversion=%d\n", vol, mute, events, startup,
                      SND_CONF_VERSION);
    return vfs_write_all(SND_CONF, b, (size_t)n);
}
