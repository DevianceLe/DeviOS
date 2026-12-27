/* camera.c -- the Camera app: a live preview of the webcam (uvc.h), scaled
 * to fit and mirrored like a mirror (the Mirror box, on by default), a
 * resolution choice among the camera's frame sizes, an fps readout, and
 * "Take photo", which saves to /home/user/Pictures (the camera's own JPEG,
 * with the standard Huffman tables put in when it left them out; a BMP for
 * uncompressed frames) with the click sound, a flash and a thumbnail.
 *
 * Who does what: the window's handler only sets flags.  A task per window
 * finds the camera, starts and stops the stream (uvc_start/uvc_stop block),
 * takes each new frame and has it decoded and scaled to the preview size on
 * another CPU (task_offload: image_decode for MJPEG, uvc_yuy2_scale for
 * YUY2) into a back buffer, then swaps it in and repaints.  The stream stops
 * while the window is minimised and when it closes (alternate setting 0:
 * the camera's light goes off).
 *
 * Tests: the self-test "camera" (selftest=camera) runs the scripted check
 * at the end of this file (open, close, minimise, restore, every frame size,
 * a photo read back and logged in base64 at debug level, a long run) and
 * logs "camera: test done PASS|FAIL ..."; with no camera it checks the "No
 * camera found" message.  camera.test.long=S (default 70) is the long run,
 * camera.test.hold=S (default 90) how long the picture stays up after the
 * result (for a screenshot).  camera.mode=WxH[:mjpeg|yuy2] picks the
 * starting frame size.
 *
 * Markers: "camera: open", "camera: no camera", "camera: streaming ...",
 * "camera: stats ...", "camera: photo saved <path> ...", "camera: stream
 * stopped (minimised|closed)", "camera: test ...".
 *
 * Ring 3 (-DUI_BACKEND_WAYLAND): the program dv-camera.  The same
 * code on libdvui; the camera calls go to the kernel's /dev/video0 through
 * user/libdvui/uvc_ring3.c (V4L2 read I/O), the camera task is a thread that
 * decodes the frame itself (no task_offload), and it holds the UI lock
 * (ui_lock) around its toolkit calls and the buffer swap.  The self-test stays
 * in the kernel's Camera; a minimised window keeps streaming until the
 * compositor tells programs about it. */
#include "ui_priv.h"
#include "uvc.h"
#include "usb.h"
#include "task.h"
#include "sound.h"

#ifdef UI_BACKEND_WAYLAND
#define UI_ENTER() ui_lock()
#define UI_LEAVE() ui_unlock()
#else
#define UI_ENTER() ((void)0)
#define UI_LEAVE() ((void)0)
#endif

#define TB_H     64              /* the toolbar under the preview */
#define TH_W     72              /* thumbnail box */
#define TH_H     48
#define C_PHOTO  1
#define C_MIRROR 2
#define C_RES    3
#define C_THUMB  4
#define TM_FLASH 1
#define PICS     "/home/user/Pictures"

enum { ST_SEARCH, ST_NOCAM, ST_STARTING, ST_LIVE, ST_GONE, ST_ERROR };

struct camapp {
    ui_window *win;
    ui_widget *btn, *mirror_cb, *res, *thumbw;
    int quit, tid;
    int state, err;
    struct uvc_cam *cam;
    int want_frame, cur_frame;
    int res_frame[UVC_MAX_FRAMES], nres;     /* the dropdown's rows: frame indexes (no repeated sizes) */
    int mirror;
    int photo_req, photo_busy;
    /* the picture on screen (front) and the one being made (back) */
    uint32_t *front, *back;
    int fw, fh, bw, bh;
    size_t back_cap, front_cap;
    /* MJPEG scratch: the frame with the Huffman tables */
    uint8_t *fix;
    size_t fix_cap;
    /* the last photo */
    uint32_t thumb[TH_W * TH_H], thumb_new[TH_W * TH_H];
    int thw, thh, have_thumb;
    char photo_path[96];
    uint64_t flash_t0;
    char toast[96];
    uint64_t toast_t0;
    /* fps */
    uint64_t sec_t0, shown_total;
    uint32_t sec_n, shown_x10;
    uint64_t dec_us_sum, dec_n, dec_us_max;
    uint32_t dec_err;
    uint64_t log_t0;
    char mode_txt[48];
};

static struct camapp *g_app;
static int g_test;

/* ------------------------------------------------------------ main-loop smoothness */
static uint64_t perf_last_us, perf_t0_ms;
static uint32_t perf_n, perf_rate, perf_gap_ms, perf_gap_win;

#ifndef UI_BACKEND_WAYLAND
static int perf_poll(void *arg)
{
    (void)arg;
    if (!g_app) { perf_last_us = 0; return 0; }
    uint64_t now = clock_us();
    if (perf_last_us) {
        uint32_t gap = (uint32_t)((now - perf_last_us) / 1000);
        if (gap > perf_gap_win) perf_gap_win = gap;
    }
    perf_last_us = now;
    perf_n++;
    uint64_t ms = now / 1000;
    if (!perf_t0_ms) perf_t0_ms = ms;
    if (ms - perf_t0_ms >= 1000) {
        perf_rate = (uint32_t)(perf_n * 1000ull / (ms - perf_t0_ms));
        perf_gap_ms = perf_gap_win;
        perf_n = 0;
        perf_gap_win = 0;
        perf_t0_ms = ms;
    }
    return 0;
}
#endif

/* ---------------------------------------------------------------- helpers */
static void preview_rect(struct camapp *a, int *pw, int *ph)
{
    int cw = 0, ch = 0;
    if (a->win) ui_window_size(a->win, &cw, &ch);
    *pw = cw;
    *ph = ch - TB_H;
    if (*ph < 1) *ph = 1;
}

/* the largest size with the frame's aspect that fits the preview */
static void fit(int sw, int sh, int pw, int ph, int *dw, int *dh)
{
    int w = pw, h = (int)((int64_t)pw * sh / sw);
    if (h > ph) { h = ph; w = (int)((int64_t)ph * sw / sh); }
    *dw = w > 2 ? w & ~1 : 2;
    *dh = h > 2 ? h & ~1 : 2;
}

static void invalidate_preview(struct camapp *a)
{
    if (a->quit || !ui_window_alive(a->win)) return;
    int pw, ph;
    preview_rect(a, &pw, &ph);
    ui_window_invalidate(a->win, 0, 0, pw, ph);
}

static const struct uvc_frame *cur_frame(struct camapp *a)
{
    if (!a->cam || a->cur_frame < 0) return 0;
    const struct uvc_desc *d = uvc_desc(a->cam);
    return a->cur_frame < d->nframes ? &d->frames[a->cur_frame] : 0;
}

/* the frame size to start with: camera.mode, else MJPEG 640x480, else the
 * smallest MJPEG of at least 640 wide, else the first */
static int default_frame(const struct uvc_desc *d)
{
    const char *m = kcmdline_get("camera.mode");
    if (m && *m) {
        char *e;
        long w = kstrtol(m, &e, 10), h = *e == 'x' ? kstrtol(e + 1, &e, 10) : 0;
        int kind = strstr(m, "yuy") ? UVC_KIND_YUY2 : strstr(m, "mjpeg") ? UVC_KIND_MJPEG : 0;
        for (int i = 0; i < d->nframes; i++)
            if (d->frames[i].w == w && d->frames[i].h == h && (!kind || d->frames[i].kind == kind)) return i;
    }
    int best = -1;
    for (int i = 0; i < d->nframes; i++) {
        const struct uvc_frame *f = &d->frames[i];
        if (f->kind != UVC_KIND_MJPEG) continue;
        if (f->w == 640 && f->h == 480) return i;
        if (f->w >= 640 && (best < 0 || f->w < d->frames[best].w)) best = i;
    }
    return best >= 0 ? best : 0;
}

/* ---------------------------------------------------------------- the job (on an AP) */
struct job {
    const uint8_t *data;
    uint32_t len;
    int kind, sw, sh;
    uint8_t *fix;                /* MJPEG: the fixed frame goes here (cap fix_cap) */
    size_t fix_cap, fix_len;
    uint32_t *dst;
    int dw, dh, mirror;
    int photo;                   /* also: full-size pixels (YUY2) and the thumbnail */
    uint32_t *full;              /* YUY2 photo: sw x sh */
    uint32_t *thumb;
    int tw, th;
    int ok, err, iw, ih;
    uint64_t us;
};

static void job_run(void *arg)
{
    struct job *j = arg;
    uint64_t t0 = clock_us();
    j->ok = 0;
    if (j->kind == UVC_KIND_YUY2) {
        if (j->len < (uint32_t)j->sw * (uint32_t)j->sh * 2) { j->err = -EINVAL; goto out; }
        uvc_yuy2_scale(j->data, j->sw, j->sh, j->dst, j->dw, j->dh, j->dw, j->mirror);
        if (j->photo) {
            if (j->full) uvc_yuy2_scale(j->data, j->sw, j->sh, j->full, j->sw, j->sh, j->sw, 0);
            uvc_yuy2_scale(j->data, j->sw, j->sh, j->thumb, j->tw, j->th, TH_W, 0);
        }
        j->iw = j->sw;
        j->ih = j->sh;
        j->ok = 1;
        goto out;
    }
    j->fix_len = uvc_mjpeg_fix(j->data, j->len, j->fix, j->fix_cap);
    if (!j->fix_len) { j->err = -EINVAL; goto out; }
    struct image img;
    j->err = image_decode(j->fix, j->fix_len, &img);
    if (j->err) goto out;
    uvc_rgb_scale(img.px, img.w, img.h, img.stride, j->dst, j->dw, j->dh, j->dw, j->mirror);
    if (j->photo) uvc_rgb_scale(img.px, img.w, img.h, img.stride, j->thumb, j->tw, j->th, TH_W, 0);
    j->iw = img.w;
    j->ih = img.h;
    image_free(&img);
    j->ok = 1;
out:
    j->us = clock_us() - t0;
}

/* ---------------------------------------------------------------- photos */
static int write_bmp(const char *path, const uint32_t *px, int w, int h)
{
    size_t row = ((size_t)w * 3 + 3) & ~(size_t)3, size = 54 + row * (size_t)h;
    uint8_t *b = kzalloc(size);
    if (!b) return -ENOMEM;
    b[0] = 'B'; b[1] = 'M';
    put_le32(b + 2, (uint32_t)size);
    put_le32(b + 10, 54);
    put_le32(b + 14, 40);
    put_le32(b + 18, (uint32_t)w);
    put_le32(b + 22, (uint32_t)h);
    put_le16(b + 26, 1);
    put_le16(b + 28, 24);
    put_le32(b + 34, (uint32_t)(row * (size_t)h));
    for (int y = 0; y < h; y++) {
        uint8_t *o = b + 54 + row * (size_t)(h - 1 - y);
        const uint32_t *s = px + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) { o[3 * x] = (uint8_t)s[x]; o[3 * x + 1] = (uint8_t)(s[x] >> 8); o[3 * x + 2] = (uint8_t)(s[x] >> 16); }
    }
    int e = vfs_write_all(path, b, size);
    kmfree(b);
    return e;
}

static void photo_name(char *out, size_t cap, const char *ext)
{
    struct clock_tm tm;
    struct vfs_stat st;
    clock_localtime(clock_time(), &tm);
    char stamp[32];
    clock_strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    ksnprintf(out, cap, PICS "/photo-%s.%s", stamp, ext);
    for (int k = 2; k < 100 && !vfs_stat(out, &st); k++) ksnprintf(out, cap, PICS "/photo-%s-%d.%s", stamp, k, ext);
}

static void save_photo(struct camapp *a, struct job *j)
{
    char path[96];
    int e;
    vfs_mkdir_p(PICS, 0755);
    size_t bytes;
    if (j->kind == UVC_KIND_MJPEG) {
        photo_name(path, sizeof path, "jpg");
        bytes = j->fix_len;
        e = vfs_write_all(path, j->fix, j->fix_len);
    } else {
        photo_name(path, sizeof path, "bmp");
        bytes = 54 + (((size_t)j->sw * 3 + 3) & ~(size_t)3) * (size_t)j->sh;
        e = j->full ? write_bmp(path, j->full, j->sw, j->sh) : -ENOMEM;
    }
    if (e) {
        klog(KLOG_WARN, "camera: photo not saved: %s: %s", path, kstrerror(e));
        UI_ENTER();
        ksnprintf(a->toast, sizeof a->toast, "The photo could not be saved: %s", kstrerror(e));
        a->toast_t0 = clock_ms();
        UI_LEAVE();
        return;
    }
    UI_ENTER();
    memcpy(a->thumb, j->thumb, sizeof a->thumb);
    a->thw = j->tw;
    a->thh = j->th;
    a->have_thumb = 1;
    strlcpy(a->photo_path, path, sizeof a->photo_path);
    a->flash_t0 = clock_ms();
    ksnprintf(a->toast, sizeof a->toast, "Saved %s", ui_basename(path));
    a->toast_t0 = a->flash_t0;
    sound_play_event(SOUND_EV_CLICK);
    klog(KLOG_INFO, "camera: photo saved %s %dx%d %s, %u bytes", path, j->iw, j->ih, uvc_kind_name(j->kind),
         (unsigned)bytes);
    if (!a->quit && ui_window_alive(a->win)) {
        ui_timer_start(a->win, TM_FLASH, 30, 1);
        if (a->thumbw) ui_canvas_invalidate(a->thumbw, 0, 0, -1, -1);
        ui_window_invalidate(a->win, 0, 0, -1, -1);
    }
    UI_LEAVE();
}

/* ---------------------------------------------------------------- the task */
static void set_state(struct camapp *a, int st)
{
    if (a->state == st) return;
    a->state = st;
    static const char *const names[] = { "searching", "no camera", "starting", "live", "unplugged", "error" };
    ui_mk("camera: state %s", names[st]);
#ifdef UI_BACKEND_WAYLAND
    if (st == ST_NOCAM) klog(KLOG_INFO, "camera: no camera (no /dev/video0)");
#else
    if (st == ST_NOCAM) klog(KLOG_INFO, "camera: no camera (%d USB devices, none is a UVC camera)", usb_dev_count());
#endif
    UI_ENTER();
    invalidate_preview(a);
    UI_LEAVE();
}

static void make_res_list(struct camapp *a)
{
    const struct uvc_desc *d = uvc_desc(a->cam);
    static char names[UVC_MAX_FRAMES][32];
    const char *items[UVC_MAX_FRAMES];
    int n = 0, sel = 0;
    for (int i = 0; i < d->nframes; i++) {
        const struct uvc_frame *f = &d->frames[i];
        int dup = 0;
        for (int k = 0; k < n; k++) {
            const struct uvc_frame *g = &d->frames[a->res_frame[k]];
            if (g->w == f->w && g->h == f->h && g->kind == f->kind) dup = 1;
        }
        if (dup) continue;              /* some cameras list a size twice (this laptop's: 1280x720 MJPEG) */
        if (i == a->want_frame) sel = n;
        ksnprintf(names[n], sizeof names[n], "%u x %u %s", f->w, f->h, uvc_kind_name(f->kind));
        items[n] = names[n];
        a->res_frame[n++] = i;
    }
    a->nres = n;
    if (a->res) ui_widget_destroy(a->res);
    int cw, ch;
    ui_window_size(a->win, &cw, &ch);
    a->res = ui_dropdown(a->win, cw - 16 - 190, ch - TB_H + 14, 190, 36, items, n, sel, C_RES);
}

static void stop_stream(struct camapp *a, const char *why)
{
    if (!a->cam || !uvc_streaming(a->cam)) return;
    uvc_stop(a->cam);
    klog(KLOG_INFO, "camera: stream stopped (%s)", why);
}

static void log_stats(struct camapp *a, const char *tag)
{
    struct uvc_stats st;
    if (!a->cam) return;
    uvc_get_stats(a->cam, &st);
    uint64_t avg = a->dec_n ? a->dec_us_sum / a->dec_n : 0;
    klog(g_test ? KLOG_INFO : KLOG_DEBUG,
         "camera: stats%s %s: shown %u.%u fps, camera %u.%u fps, decode %u.%u ms avg %u.%u max, frames ok %u bad %u "
         "decode errors %u, usb packets %u lost %u missed %u errors %u overruns %u, %u KiB/s payload, main loop %u/s "
         "longest gap %u ms", tag, a->mode_txt, a->shown_x10 / 10, a->shown_x10 % 10, st.fps_x10 / 10, st.fps_x10 % 10,
         (unsigned)(avg / 1000), (unsigned)(avg / 100 % 10), (unsigned)(a->dec_us_max / 1000),
         (unsigned)(a->dec_us_max / 100 % 10), st.frames_ok, st.frames_bad, a->dec_err, st.packets, st.lost,
         st.iso_missed, st.iso_errors, st.iso_overrun, (unsigned)(st.fps_x10 && st.frames_ok ?
         (uint64_t)st.bytes / (st.frames_ok ? st.frames_ok : 1) * st.fps_x10 / 10240 : 0), perf_rate, perf_gap_ms);
}

static int start_stream(struct camapp *a)
{
    set_state(a, ST_STARTING);
    int r = uvc_start(a->cam, a->want_frame, 0);
    if (r) {
        a->err = r;
        set_state(a, ST_ERROR);
        return r;
    }
    a->cur_frame = a->want_frame;
    const struct uvc_frame *f = cur_frame(a);
    ksnprintf(a->mode_txt, sizeof a->mode_txt, "%ux%u %s", f->w, f->h, uvc_kind_name(f->kind));
    a->sec_t0 = clock_ms();
    a->sec_n = 0;
    a->shown_x10 = 0;
    a->dec_us_sum = a->dec_n = a->dec_us_max = 0;
    a->dec_err = 0;
    a->log_t0 = clock_ms();
    klog(KLOG_INFO, "camera: streaming %s from \"%s\" (%s)", a->mode_txt, uvc_name(a->cam), uvc_devname(a->cam));
    return 0;
}

static int win_hidden(struct camapp *a)
{
    struct ui_window *w = wm_win(a->win);
    return !w || w->minimized;
}

static void cam_task(void *arg)
{
    struct camapp *a = arg;
    uint64_t seq = 0;
    struct job j;
    while (!a->quit) {
        if (!a->cam) {
            if (!uvc_count()) {
                set_state(a, usb_init_done() ? ST_NOCAM : ST_SEARCH);
                task_sleep_ms(300);
                continue;
            }
            a->cam = uvc_get(0);
            uvc_hold(a->cam);
            a->want_frame = default_frame(uvc_desc(a->cam));
            a->cur_frame = -1;
            UI_ENTER();
            if (!a->quit && ui_window_alive(a->win)) make_res_list(a);
            UI_LEAVE();
            klog(KLOG_INFO, "camera: found \"%s\" on %s", uvc_name(a->cam), uvc_devname(a->cam));
        }
        if (uvc_gone(a->cam)) {
            uvc_stop(a->cam);
            uvc_unhold(a->cam);
            a->cam = 0;
            UI_ENTER();
            if (a->res) { ui_widget_destroy(a->res); a->res = 0; }
            UI_LEAVE();
            set_state(a, ST_GONE);
            task_sleep_ms(1500);
            continue;
        }
        UI_ENTER();
        int hidden = win_hidden(a);
        UI_LEAVE();
        if (hidden) {
            stop_stream(a, "minimised");
            task_sleep_ms(100);
            continue;
        }
        if (a->state == ST_ERROR && a->want_frame == a->cur_frame) { task_sleep_ms(200); continue; }
        if (!uvc_streaming(a->cam) || a->want_frame != a->cur_frame) {
            if (uvc_streaming(a->cam)) stop_stream(a, "new frame size");
            if (start_stream(a)) { a->cur_frame = a->want_frame; task_sleep_ms(500); continue; }
            seq = 0;
        }
        const uint8_t *data;
        uint32_t len;
        if (!uvc_get_frame(a->cam, &data, &len, &seq)) {
            uvc_wait_frame(a->cam, seq, 250);
            continue;
        }
        const struct uvc_frame *f = cur_frame(a);
        int pw, ph;
        UI_ENTER();
        preview_rect(a, &pw, &ph);
        UI_LEAVE();
        memset(&j, 0, sizeof j);
        j.data = data;
        j.len = len;
        j.kind = f->kind;
        j.sw = f->w;
        j.sh = f->h;
        fit(f->w, f->h, pw, ph, &j.dw, &j.dh);
        j.mirror = a->mirror;
        size_t need = (size_t)j.dw * (size_t)j.dh * 4;
        if (a->back_cap < need) {
            kmfree(a->back);
            a->back = kmalloc(need);
            a->back_cap = a->back ? need : 0;
        }
        if (f->kind == UVC_KIND_MJPEG && a->fix_cap < (size_t)len + UVC_DHT_BYTES) {
            kmfree(a->fix);
            a->fix_cap = (size_t)len + UVC_DHT_BYTES + 65536;
            a->fix = kmalloc(a->fix_cap);
            if (!a->fix) a->fix_cap = 0;
        }
        if (!a->back || (f->kind == UVC_KIND_MJPEG && !a->fix)) { uvc_put_frame(a->cam); task_sleep_ms(100); continue; }
        j.dst = a->back;
        j.fix = a->fix;
        j.fix_cap = a->fix_cap;
        if (a->photo_req) {
            j.photo = 1;
            j.thumb = a->thumb_new;
            fit(f->w, f->h, TH_W, TH_H, &j.tw, &j.th);
            if (f->kind == UVC_KIND_YUY2) j.full = kmalloc((size_t)f->w * f->h * 4);
        }
        uint64_t t0 = clock_us();
#ifdef UI_BACKEND_WAYLAND
        job_run(&j);                /* this thread is the camera's own: it decodes on whichever CPU it runs */
#else
        task_offload(job_run, &j);
#endif
        uint64_t us = clock_us() - t0;
        uvc_put_frame(a->cam);
        if (a->quit) { kmfree(j.full); break; }
        if (!j.ok) {
            if (!a->dec_err++) klog(KLOG_WARN, "camera: a %s frame of %u bytes did not decode: %s", uvc_kind_name(f->kind),
                                    len, kstrerror(j.err));
            kmfree(j.full);
            continue;
        }
        if (j.photo) {
            a->photo_req = 0;
            save_photo(a, &j);
            kmfree(j.full);
        }
        a->dec_us_sum += us;
        a->dec_n++;
        if (us > a->dec_us_max) a->dec_us_max = us;
        UI_ENTER();
        uint32_t *t = a->front;
        size_t tc = a->front_cap;
        a->front = a->back;
        a->front_cap = a->back_cap;
        a->back = t;
        a->back_cap = tc;
        a->fw = j.dw;
        a->fh = j.dh;
        UI_LEAVE();
        a->shown_total++;
        a->sec_n++;
        uint64_t now = clock_ms();
        if (now - a->sec_t0 >= 1000) {
            a->shown_x10 = (uint32_t)(a->sec_n * 10000ull / (now - a->sec_t0));
            a->sec_n = 0;
            a->sec_t0 = now;
            struct uvc_stats st;
            uvc_get_stats(a->cam, &st);
        }
        if (now - a->log_t0 >= (g_test ? 10000u : 30000u)) { a->log_t0 = now; log_stats(a, ""); }
        set_state(a, ST_LIVE);
        UI_ENTER();
        invalidate_preview(a);
        UI_LEAVE();
    }
    /* the window is gone */
    if (a->cam) {
        stop_stream(a, "closed");
        uvc_unhold(a->cam);
    }
    kmfree(a->front);
    kmfree(a->back);
    kmfree(a->fix);
    if (g_app == a) g_app = 0;
    kmfree(a);
}

/* ---------------------------------------------------------------- painting */
static void blit(ui_gc *g, const uint32_t *px, int w, int h, int x, int y)
{
    int stride, x0, y0;
    struct ui_rect clip;
    uint32_t *d = ui_gc_pixels(g, &stride, &x0, &y0, &clip);
    if (!d) return;
    int bx = x0 + x, by = y0 + y;
    int cx0 = KMAX(clip.x, bx), cy0 = KMAX(clip.y, by);
    int cx1 = KMIN(clip.x + clip.w, bx + w), cy1 = KMIN(clip.y + clip.h, by + h);
    if (cx0 >= cx1 || cy0 >= cy1) return;
    for (int yy = cy0; yy < cy1; yy++)
        memcpy(d + (size_t)yy * (size_t)stride + cx0, px + (size_t)(yy - by) * (size_t)w + (cx0 - bx),
               (size_t)(cx1 - cx0) * 4);
}

static void paint_message(ui_gc *g, int pw, int ph, const char *big, const char *small, int icon)
{
    const struct font *fb = ui_font(UI_FONT_HEADING), *fs = ui_font(UI_FONT_BODY);
    int y = ph / 2 - 60;
    ui_icon(g, icon, 48, pw / 2 - 24, y);
    struct ui_rect r1 = { 20, y + 62, pw - 40, fb->line_h + 4 };
    ui_text_box(g, fb, r1, big, UI_HEX(0xE6FAF9), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    struct ui_rect r2 = { 40, y + 66 + fb->line_h, pw - 80, fs->line_h * 3 };
    ui_text_box(g, fs, r2, small, UI_HEX(0xA9D6D3), UI_ALIGN_CENTER | UI_TEXT_WRAP);
}

static void paint(struct camapp *a, const struct ui_event *ev)
{
    ui_gc *g = ev->paint.gc;
    int cw, ch, pw, ph;
    ui_window_size(ev->win, &cw, &ch);
    preview_rect(a, &pw, &ph);
    int live = a->state == ST_LIVE && a->front && a->cam && uvc_streaming(a->cam);
    int ix = 0, iy = 0;
    if (live) {
        int dw = a->fw > pw ? pw : a->fw, dh = a->fh > ph ? ph : a->fh;
        ix = (pw - dw) / 2;
        iy = (ph - dh) / 2;
        /* bars around the picture */
        ui_fill(g, 0, 0, pw, iy, UI_HEX(0x050F0E));
        ui_fill(g, 0, iy + dh, pw, ph - iy - dh, UI_HEX(0x050F0E));
        ui_fill(g, 0, iy, ix, dh, UI_HEX(0x050F0E));
        ui_fill(g, ix + dw, iy, pw - ix - dw, dh, UI_HEX(0x050F0E));
        if (a->fw <= pw && a->fh <= ph) blit(g, a->front, a->fw, a->fh, ix, iy);
        /* the fps readout */
        char t[64];
        ksnprintf(t, sizeof t, "%u.%u fps  \xC2\xB7  %s", a->shown_x10 / 10, a->shown_x10 % 10, a->mode_txt);
        const struct font *fs = ui_font(UI_FONT_SMALL);
        int tw = ui_text_width(fs, t, -1);
        ui_fill_round(g, ix + 12, iy + 12, tw + 20, fs->line_h + 10, (fs->line_h + 10) / 2, UI_ARGB(150, 20, 10, 34));
        ui_fill_round(g, ix + 22, iy + 12 + (fs->line_h + 10) / 2 - 3, 6, 6, 3, UI_HEX(0xFF5A6E));
        ui_text(g, fs, ix + 32, iy + 17, t, -1, UI_HEX(0xE6FAF9));
    } else {
        ui_gradient(g, 0, 0, pw, ph, UI_HEX(0x0C2624), UI_HEX(0x050F0E));
        char e[96];
        switch (a->state) {
        case ST_SEARCH:
            paint_message(g, pw, ph, "Looking for a camera\xE2\x80\xA6", "USB devices are still being set up.", UI_ICON_USB);
            break;
        case ST_NOCAM:
            paint_message(g, pw, ph, "No camera found",
                          "Plug in a USB webcam (USB Video Class). This computer has none that DeviOS can use.",
                          UI_ICON_WARNING);
            break;
        case ST_GONE:
            paint_message(g, pw, ph, "The camera was unplugged", "Plug it in again to carry on.", UI_ICON_WARNING);
            break;
        case ST_ERROR:
            ksnprintf(e, sizeof e, "%s. Try another resolution.", kstrerror(a->err));
            paint_message(g, pw, ph, "The camera could not start", e, UI_ICON_ERROR);
            break;
        default:
            paint_message(g, pw, ph, "Starting the camera\xE2\x80\xA6", a->cam ? uvc_name(a->cam) : "", UI_ICON_IMAGE);
            break;
        }
    }
    /* the shutter flash and the "Saved" toast */
    uint64_t now = clock_ms();
    if (a->flash_t0 && now - a->flash_t0 < 260) {
        int al = (int)(200 - (now - a->flash_t0) * 200 / 260);
        ui_fill(g, 0, 0, pw, ph, UI_ARGB(al, 255, 255, 255));
    }
    if (a->toast_t0 && now - a->toast_t0 < 3000) {
        const struct font *fs = ui_font(UI_FONT_SMALL);
        int tw = ui_text_width(fs, a->toast, -1);
        int bx = (pw - tw) / 2 - 14, by = ph - fs->line_h - 28;
        ui_fill_round(g, bx, by, tw + 28, fs->line_h + 12, 8, UI_ARGB(190, 20, 10, 34));
        ui_text(g, fs, bx + 14, by + 6, a->toast, -1, UI_HEX(0xE6FAF9));
    }
    /* the toolbar */
    ui_fill(g, 0, ph, cw, ch - ph, ui_color_of(UI_C_WINDOW));
    ui_fill(g, 0, ph, cw, 1, ui_color_of(UI_C_BORDER));
}

static int thumb_event(const struct ui_event *ev)
{
    struct camapp *a = ui_widget_user(ev->widget);
    if (!a) return 0;
    if (ev->type == UI_EV_PAINT) {
        ui_gc *g = ev->paint.gc;
        ui_fill_round(g, 0, 0, TH_W, TH_H, 6, ui_color_of(UI_C_SURFACE));
        if (a->have_thumb) {
            int x = (TH_W - a->thw) / 2, y = (TH_H - a->thh) / 2;
            struct image im = { a->thw, a->thh, TH_W, a->thumb, 0 };
            ui_image(g, x, y, &im);
        } else {
            ui_icon(g, UI_ICON_IMAGE, 24, (TH_W - 24) / 2, (TH_H - 24) / 2);
        }
        ui_frame_round(g, 0, 0, TH_W, TH_H, 6, 1, ui_color_of(UI_C_BORDER));
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_UP && a->have_thumb) {
        ui_open_path(a->photo_path);
        return 1;
    }
    return 0;
}

static void layout(struct camapp *a)
{
    int cw, ch;
    ui_window_size(a->win, &cw, &ch);
    int y = ch - TB_H;
    if (a->thumbw) ui_widget_move(a->thumbw, 14, y + 8, TH_W, TH_H);
    if (a->btn) ui_widget_move(a->btn, cw / 2 - 75, y + 12, 150, 40);
    if (a->mirror_cb) ui_widget_move(a->mirror_cb, cw / 2 + 95, y + 18, 110, 28);
    if (a->res) ui_widget_move(a->res, cw - 16 - 190, y + 14, 190, 36);
}

static int cam_event(const struct ui_event *ev)
{
    struct camapp *a = ui_window_user(ev->win);
    if (!a) return 0;
    switch (ev->type) {
    case UI_EV_PAINT:
        paint(a, ev);
        return 1;
    case UI_EV_RESIZE:
        layout(a);
        ui_window_invalidate(a->win, 0, 0, -1, -1);
        return 0;
    case UI_EV_TIMER:
        if (ev->timer.id == TM_FLASH) {
            uint64_t now = clock_ms();
            invalidate_preview(a);
            if (now - a->toast_t0 > 3100 && now - a->flash_t0 > 300) ui_timer_stop(a->win, TM_FLASH);
        }
        return 1;
    case UI_EV_COMMAND:
    case UI_EV_CHANGED:
        if (ev->widget == a->btn && ev->type == UI_EV_COMMAND) {
            if (a->state == ST_LIVE) a->photo_req = 1;
            else { ksnprintf(a->toast, sizeof a->toast, "There is no picture to take yet"); a->toast_t0 = clock_ms(); ui_timer_start(a->win, TM_FLASH, 100, 1); }
            return 1;
        }
        if (ev->widget == a->mirror_cb) { a->mirror = ui_widget_value(a->mirror_cb); return 1; }
        if (ev->widget && ev->widget == a->res && ev->type == UI_EV_CHANGED) {
            if (ev->command.value < 0 || ev->command.value >= a->nres) return 1;
            a->want_frame = a->res_frame[ev->command.value];
            if (a->state == ST_ERROR) a->cur_frame = -1;
            return 1;
        }
        return 0;
    case UI_EV_KEY:
        if (ev->key.down && (ev->key.code == KEY_SPACE || ev->key.code == KEY_ENTER) && a->state == ST_LIVE) {
            a->photo_req = 1;
            return 1;
        }
        if (ev->key.down && ev->key.code == KEY_ESC) { ui_window_close(ev->win); return 1; }
        return 0;
    case UI_EV_DESTROY:
        a->quit = 1;
        a->win = 0;
        a->btn = a->mirror_cb = a->res = a->thumbw = 0;
        klog(KLOG_INFO, "camera: window closed");
        return 1;
    }
    return 0;
}

static void camera_launch(const char *arg)
{
    (void)arg;
    if (g_app && !g_app->quit && ui_window_alive(g_app->win)) { ui_window_focus(g_app->win); return; }
    struct camapp *a = kzalloc(sizeof *a);
    if (!a) return;
    a->mirror = 1;
    a->cur_frame = -1;
    a->state = ST_SEARCH;
    int sw, sh;
    ui_screen_size(&sw, &sh);
    int w = 800, h = 600 + TB_H - 60;
    if (w > sw - 80) w = sw - 80;
    if (h > sh - UI_TB_H - UI_TITLE_H - 40) h = sh - UI_TB_H - UI_TITLE_H - 40;
    struct ui_window_desc d = { "Camera", UI_POS_CENTER, 0, w, h, 520, 360, UI_WIN_RESIZABLE, UI_ICON_IMAGE, 0, cam_event, a };
    a->win = ui_window_open(&d);
    if (!a->win) { kmfree(a); return; }
    a->thumbw = ui_canvas(a->win, 14, h - TB_H + 8, TH_W, TH_H, 0, thumb_event, a);
    a->btn = ui_button(a->win, w / 2 - 75, h - TB_H + 12, 150, 40, "Take photo", C_PHOTO);
    ui_button_set_style(a->btn, UI_BUTTON_DEFAULT);
    a->mirror_cb = ui_checkbox(a->win, w / 2 + 95, h - TB_H + 18, 110, 28, "Mirror", 1, C_MIRROR);
    ui_widget_focus(a->btn);
#ifdef UI_BACKEND_WAYLAND
    a->tid = task_spawn("camera", cam_task, a, 1024 * 1024);  /* a thread that decodes on its own stack */
#else
    a->tid = task_spawn("camera", cam_task, a, 128 * 1024);   /* decodes inline when no AP is free */
#endif
    if (a->tid < 0) { a->quit = 1; ui_window_close(a->win); kmfree(a); return; }
    g_app = a;
    perf_t0_ms = 0;
    perf_n = 0;
    klog(KLOG_INFO, "camera: open (%d camera%s)", uvc_count(), uvc_count() == 1 ? "" : "s");
}

#ifndef UI_BACKEND_WAYLAND
/* ---------------------------------------------------------------- the self-test "camera" */
static void b64_dump(const uint8_t *p, size_t n)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[100];
    uint32_t lines = 0;
    for (size_t i = 0; i < n; i += 72) {
        size_t m = n - i < 72 ? n - i : 72, k = 0;
        for (size_t j = 0; j < m; j += 3) {
            uint32_t v = (uint32_t)p[i + j] << 16 | (j + 1 < m ? (uint32_t)p[i + j + 1] << 8 : 0) | (j + 2 < m ? p[i + j + 2] : 0);
            line[k++] = tab[v >> 18 & 63];
            line[k++] = tab[v >> 12 & 63];
            line[k++] = j + 1 < m ? tab[v >> 6 & 63] : '=';
            line[k++] = j + 2 < m ? tab[v & 63] : '=';
        }
        line[k] = 0;
        klog(KLOG_DEBUG, "camera: b64 %05u %s", lines++, line);
        if (lines % 8 == 0) task_sleep_ms(20);      /* the log's readers keep up */
    }
    klog(KLOG_INFO, "camera: b64 end %u lines, %u bytes", lines, (unsigned)n);
}

static int wait_shown(uint64_t n, uint32_t ms)
{
    uint64_t t0 = clock_ms();
    while (clock_ms() - t0 < ms) {
        if (g_app && g_app->shown_total >= n) return 0;
        task_sleep_ms(50);
    }
    return -ETIMEDOUT;
}

static int wait_stream(int on, uint32_t ms)
{
    uint64_t t0 = clock_ms();
    while (clock_ms() - t0 < ms) {
        struct uvc_cam *c = uvc_get(0);
        if (c && uvc_streaming(c) == on) return 0;
        task_sleep_ms(20);
    }
    return -ETIMEDOUT;
}

static int camera_selftest(void)
{
    int fails = 0;
    g_test = 1;
    long longrun = kcmdline_int("camera.test.long", 70), hold = kcmdline_int("camera.test.hold", 90);
    uint64_t t0 = clock_ms();
    while (!usb_init_done() && clock_ms() - t0 < 30000) task_sleep_ms(100);
    uint64_t tc = clock_ms();                       /* cameras are found while the ports are set up */
    while (!uvc_count() && clock_ms() - tc < 3000) task_sleep_ms(100);
    if (uvc_count()) uvc_log_config(uvc_get(0));
    ui_app_launch("camera", 0);
    if (!uvc_count()) {
        task_sleep_ms(2000);
        int says = g_app && g_app->state == ST_NOCAM;
        klog(KLOG_INFO, "camera: test done %s: no camera; the app %s \"No camera found\"", says ? "PASS" : "FAIL",
             says ? "shows" : "does NOT show");
        return says ? 0 : -EIO;
    }
    /* 1. streaming starts; closing the window stops it */
    if (wait_shown(30, 15000)) { fails++; klog(KLOG_WARN, "camera: test: no picture within 15 s"); }
    log_stats(g_app, " (first open)");
    if (g_app) ui_window_close(g_app->win);
    int r = wait_stream(0, 3000);
    klog(KLOG_INFO, "camera: test close: %s", r ? "the stream is STILL running" : "stream stopped, the camera is on alternate setting 0");
    fails += r != 0;
    task_sleep_ms(1500);
    /* 2. minimise stops it, restore starts it again */
    ui_app_launch("camera", 0);
    if (wait_shown(30, 15000)) { fails++; klog(KLOG_WARN, "camera: test: no picture after reopening"); }
    struct ui_window *w = g_app ? wm_win(g_app->win) : 0;
    if (w) wm_minimize(w);
    r = wait_stream(0, 3000);
    klog(KLOG_INFO, "camera: test minimise: %s", r ? "the stream is STILL running" : "stream stopped");
    fails += r != 0;
    task_sleep_ms(1000);
    w = g_app ? wm_win(g_app->win) : 0;
    if (w) wm_restore(w);
    uint64_t base = g_app ? g_app->shown_total : 0;
    r = wait_shown(base + 30, 15000);
    klog(KLOG_INFO, "camera: test restore: %s", r ? "NO picture" : "streaming again");
    fails += r != 0;
    /* 3. every frame size for a few seconds */
    if (g_app && g_app->cam) {
        const struct uvc_desc *d = uvc_desc(g_app->cam);
        int def = g_app->want_frame;
        for (int i = 0; i < d->nframes && g_app; i++) {
            g_app->want_frame = i;
            uint64_t t1 = clock_ms();
            while (g_app && (g_app->cur_frame != i || !uvc_streaming(g_app->cam)) && clock_ms() - t1 < 5000) task_sleep_ms(20);
            task_sleep_ms(3500);
            if (g_app) log_stats(g_app, " (mode test)");
        }
        if (g_app) g_app->want_frame = def;
        task_sleep_ms(2500);
    }
    /* 4. a photo, read back and decoded */
    if (g_app) {
        g_app->photo_path[0] = 0;
        g_app->photo_req = 1;
        uint64_t t1 = clock_ms();
        while (g_app && !g_app->photo_path[0] && clock_ms() - t1 < 5000) task_sleep_ms(20);
        if (g_app && g_app->photo_path[0]) {
            struct image img;
            void *data;
            size_t len;
            int e = image_load(g_app->photo_path, &img);
            klog(KLOG_INFO, "camera: test photo %s: %s %dx%d", g_app->photo_path, e ? kstrerror(e) : "decodes", e ? 0 : img.w,
                 e ? 0 : img.h);
            if (!e) image_free(&img);
            fails += e != 0;
            if (!vfs_read_all(g_app->photo_path, &data, &len, 8u << 20)) {
                if (len <= (1u << 20)) b64_dump(data, len);
                kmfree(data);
            }
        } else {
            fails++;
            klog(KLOG_WARN, "camera: test photo: none saved");
        }
    }
    /* 5. the long run */
    uint32_t ok0 = 0, bad0 = 0, lost0 = 0, miss0 = 0, err0 = 0;
    uint64_t shown0 = 0, t2 = clock_ms();
    if (g_app && g_app->cam) {
        struct uvc_stats st;
        uvc_get_stats(g_app->cam, &st);
        ok0 = st.frames_ok; bad0 = st.frames_bad; lost0 = st.lost; miss0 = st.iso_missed; err0 = st.iso_errors;
        shown0 = g_app->shown_total;
    }
    uint32_t gapmax = 0;
    int pass = 0;
    while (g_app && clock_ms() - t2 < (uint64_t)longrun * 1000) {
        task_sleep_ms(500);
        if (perf_gap_ms > gapmax) gapmax = perf_gap_ms;
    }
    if (g_app && g_app->cam) {
        struct uvc_stats st;
        uvc_get_stats(g_app->cam, &st);
        uint64_t ms = clock_ms() - t2, shown = g_app->shown_total - shown0;
        uint32_t ok = st.frames_ok - ok0, bad = st.frames_bad - bad0, usberr = (st.iso_errors - err0);
        uint32_t fps = (uint32_t)(shown * 10000 / (ms ? ms : 1)), cfps = (uint32_t)(ok * 10000ull / (ms ? ms : 1));
        pass = !fails && shown > 0 && usberr == 0 && fps >= 150;
        log_stats(g_app, " (long run)");
        klog(KLOG_INFO, "camera: test done %s: %s for %u s: %u frames shown (%u.%u fps), %u from the camera (%u.%u fps), "
             "%u bad, usb lost %u missed %u errors %u, decode %u ms avg, main loop longest gap %u ms, %d earlier failures",
             pass ? "PASS" : "FAIL", g_app->mode_txt, (unsigned)(ms / 1000), (unsigned)shown, fps / 10, fps % 10, ok,
             cfps / 10, cfps % 10, bad, st.lost - lost0, st.iso_missed - miss0, usberr,
             (unsigned)(g_app->dec_n ? g_app->dec_us_sum / g_app->dec_n / 1000 : 0), gapmax, fails);
    } else {
        klog(KLOG_INFO, "camera: test done FAIL: the app or the camera went away");
    }
    /* keep the picture up for the screenshot, then close */
    uint64_t t3 = clock_ms();
    while (g_app && clock_ms() - t3 < (uint64_t)hold * 1000) task_sleep_ms(200);
    if (g_app) ui_window_close(g_app->win);
    r = wait_stream(0, 3000);
    klog(KLOG_INFO, "camera: test closed: %s", r ? "the stream is STILL running" : "stream stopped");
    g_test = 0;
    return pass && !r ? 0 : -EIO;
}

/* ---------------------------------------------------------------- register */

void camera_app_register(void)
{
    static const struct ui_app app = { "camera", "Camera", "Accessories", UI_ICON_IMAGE, 0, 0, camera_launch };
    ui_app_register_builtin(&app, 0, 0);
    kloop_add("camperf", perf_poll, 0);
    debug_selftest_register("camera", camera_selftest);
}
#else
/* ---------------------------------------------------------------- ring 3: dv-camera */
/* dv-camera --test S: S seconds of preview with a photo half-way, then
 * "camera: ring-3 test done PASS|FAIL ..." and the window closes (no camera:
 * PASS when the app shows "No camera found"). */
static int r3_test_s;
static void r3_test(void *arg)
{
    (void)arg;
    uint64_t t0 = clock_ms(), half = (uint64_t)r3_test_s * 500, n0 = 0, t1 = 0;
    while (g_app && clock_ms() - t0 < half) task_sleep_ms(100);
    if (g_app && g_app->state == ST_LIVE) {
        g_app->photo_path[0] = 0;
        g_app->photo_req = 1;
    }
    if (g_app) { n0 = g_app->shown_total; t1 = clock_ms(); }
    while (g_app && clock_ms() - t0 < 2 * half) task_sleep_ms(100);
    struct camapp *a = g_app;
    if (!a) { klog(KLOG_INFO, "camera: ring-3 test done FAIL: the window went away"); return; }
    if (a->state == ST_NOCAM || a->state == ST_SEARCH) {
        klog(KLOG_INFO, "camera: ring-3 test done %s: no camera; the app %s \"No camera found\"",
             a->state == ST_NOCAM ? "PASS" : "FAIL", a->state == ST_NOCAM ? "shows" : "does NOT show");
    } else {
        uint64_t ms = clock_ms() - t1, shown = a->shown_total - n0;
        uint32_t fps = (uint32_t)(shown * 10000 / (ms ? ms : 1));
        struct image img;
        int e = a->photo_path[0] ? image_load(a->photo_path, &img) : -ENOENT;
        int iw = e ? 0 : img.w, ih = e ? 0 : img.h;
        if (!e) image_free(&img);
        int pass = a->state == ST_LIVE && fps >= 150 && !e;
        log_stats(a, " (ring 3)");
        klog(KLOG_INFO, "camera: ring-3 test done %s: %s, %u frames shown in %u ms (%u.%u fps), decode %u ms avg, "
             "photo %s: %s %dx%d", pass ? "PASS" : "FAIL", a->mode_txt, (unsigned)shown, (unsigned)ms, fps / 10, fps % 10,
             (unsigned)(a->dec_n ? a->dec_us_sum / a->dec_n / 1000 : 0), a->photo_path[0] ? a->photo_path : "(none)",
             e ? kstrerror(e) : "decodes", iw, ih);
    }
    UI_ENTER();
    if (g_app && ui_window_alive(g_app->win)) ui_window_close(g_app->win);
    UI_LEAVE();
}

int main(int argc, char **argv)
{
    ui_scale_draws = 0;                       /* the picture is painted pixel by pixel: the compositor enlarges it */
    if (ui_init(argc, argv, "camera")) return 1;
    int ai = 1;
    if (argc > 2 && !strcmp(argv[1], "--test")) { r3_test_s = (int)kstrtol(argv[2], 0, 10); ai = 3; }
    camera_launch(argc > ai ? argv[ai] : 0);
    if (!g_app) return 1;
    if (r3_test_s > 0) {
        g_test = 1;
        task_spawn("camtest", r3_test, 0, 64 * 1024);
    }
    int r = ui_run();
    ui_unlock();                    /* the camera thread may still take the UI lock on its way out */
    uint64_t t0 = clock_ms();       /* it stops the stream and lets go of /dev/video0 */
    while (g_app && clock_ms() - t0 < 3000) task_sleep_ms(20);
    return r;
}
#endif
