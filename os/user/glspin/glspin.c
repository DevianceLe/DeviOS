/* glspin.c -- an ordinary Wayland OpenGL program, the way a game asks for its window:
 * eglGetPlatformDisplay(Wayland), a desktop GL core context, a wl_egl_window, eglSwapBuffers.
 * It opens every library with dlopen (so a missing one is named), makes a 3.3 core and then a 4.x
 * core context, draws a textured spinning cube over a field of textured blocks (the load), checks
 * known pixels with glReadPixels, resizes, switches vsync off and on, and prints the renderer, the
 * version and the frame rate of every part.
 *
 *   glspin                    the whole check, about 25 s; the last line is "glspin: PASS" or "FAIL n"
 *   glspin --bench [S]        1280x720 and 1920x1080, vsync off, S seconds each (default 8)
 *   glspin --stay             the window stays until it is closed
 *   glspin --hang             (Radeon) a fragment shader that never ends: what the driver does about it
 *   glspin --clear A [--opaque]   10 s of plain orange with alpha A, the opaque region set as GLFW does for a game
 *   --size WxH  --blocks N (half width of the field, default 64)  --gl 3.3|4.5|...  --secs S
 *
 * Built on the PC with gcc against musl's names only (build.sh: no headers and no libraries but
 * the ones here), so it runs with Alpine's /lib/ld-musl-x86_64.so.1. */
typedef unsigned char u8;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long u64;
typedef unsigned long size_t;
typedef long ssize_t;
#define NULL ((void *)0)
#define va_list __builtin_va_list
#define va_start __builtin_va_start
#define va_end __builtin_va_end

/* ---- musl */
int printf(const char *, ...);
int snprintf(char *, size_t, const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
ssize_t write(int, const void *, size_t);
int open(const char *, int, ...);
ssize_t read(int, void *, size_t);
int close(int);
int access(const char *, int);
ssize_t readlink(const char *, char *, size_t);
char *realpath(const char *, char *);
void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strstr(const char *, const char *);
size_t strlen(const char *);
long atol(const char *);
char *getenv(const char *);
int setenv(const char *, const char *, int);
void exit(int) __attribute__((noreturn));
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
char *dlerror(void);
struct timespec { long s, ns; };
int clock_gettime(int, struct timespec *);
struct pollfd { int fd; short events, revents; };
int poll(struct pollfd *, unsigned long, int);
int *__errno_location(void);
double sin(double), cos(double), tan(double);

static double now(void) { struct timespec t; clock_gettime(1, &t); return (double)t.s + (double)t.ns * 1e-9; }
static double t_start;
static int fails, checks;

static void say(const char *f, ...)
{
    char b[600];
    va_list ap;
    int n = snprintf(b, sizeof b, "glspin: %7.3f ", now() - t_start);
    va_start(ap, f);
    n += vsnprintf(b + n, sizeof b - (size_t)n - 2, f, ap);
    va_end(ap);
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    b[n++] = '\n';
    write(1, b, (size_t)n);
    static int log = -2;                        /* the kernel's log too: the log has it then */
    if (log == -2) log = open("/dev/kmsg", 1);
    if (log >= 0) write(log, b, (size_t)n);
}
static void check(int ok, const char *what, const char *more)
{
    checks++;
    if (!ok) fails++;
    say("%s %s%s%s", ok ? "ok  " : "FAIL", what, more && *more ? ": " : "", more ? more : "");
}
static void die(const char *what, const char *more)
{
    say("FAIL %s: %s", what, more ? more : "?");
    write(1, "glspin: FAIL\n", 13);
    exit(1);
}
static void *lib(const char *a)
{
    double t = now();
    void *h = dlopen(a, 2 | 0x100);     /* NOW, GLOBAL */
    if (!h) die("dlopen", dlerror());
    say("dlopen %s (%.0f ms)", a, (now() - t) * 1000);
    return h;
}
static void *sym(void *h, const char *n) { void *p = dlsym(h, n); if (!p) die("dlsym", n); return p; }

/* ---- libwayland-client */
struct wl_message { const char *name, *sig; const struct wl_interface **types; };
struct wl_interface { const char *name; int version, nreq; const struct wl_message *req; int nev; const struct wl_message *ev; };
typedef void wl;                                /* any proxy */
static wl *(*w_connect)(const char *);
static int (*w_roundtrip)(wl *), (*w_flush)(wl *), (*w_dispatch_pending)(wl *), (*w_prepare)(wl *), (*w_read)(wl *),
           (*w_fd)(wl *), (*w_error)(wl *);
static void (*w_cancel)(wl *), (*w_disconnect)(wl *);
static wl *(*w_marshal)(wl *, u32 op, const struct wl_interface *, u32 ver, u32 flags, ...);
static int (*w_listen)(wl *, void (**)(void), void *);
static u32 (*w_ver)(wl *);
static const struct wl_interface *wi_registry, *wi_compositor, *wi_surface, *wi_region;
static wl *(*we_create)(wl *surface, int w, int h);
static void (*we_resize)(wl *, int w, int h, int dx, int dy), (*we_destroy)(wl *);

/* ---- xdg-shell (the messages used here; the tables need all of them in order) */
static const struct wl_interface xi_surface, xi_toplevel, xi_deco;
static const struct wl_interface *t0[8];
static const struct wl_interface *t_getxs[2] = { &xi_surface, 0 };
static const struct wl_interface *t_gettop[1] = { &xi_toplevel };
static const struct wl_interface *t_deco[2] = { &xi_deco, &xi_toplevel };
static const struct wl_message xm_base_r[] = { { "destroy", "", t0 }, { "create_positioner", "n", t0 },
    { "get_xdg_surface", "no", t_getxs }, { "pong", "u", t0 } };
static const struct wl_message xm_base_e[] = { { "ping", "u", t0 } };
static const struct wl_interface xi_base = { "xdg_wm_base", 1, 4, xm_base_r, 1, xm_base_e };
static const struct wl_message xm_surf_r[] = { { "destroy", "", t0 }, { "get_toplevel", "n", t_gettop },
    { "get_popup", "n?oo", t0 }, { "set_window_geometry", "iiii", t0 }, { "ack_configure", "u", t0 } };
static const struct wl_message xm_surf_e[] = { { "configure", "u", t0 } };
static const struct wl_interface xi_surface = { "xdg_surface", 1, 5, xm_surf_r, 1, xm_surf_e };
static const struct wl_message xm_top_r[] = { { "destroy", "", t0 }, { "set_parent", "?o", t0 }, { "set_title", "s", t0 },
    { "set_app_id", "s", t0 }, { "show_window_menu", "ouii", t0 }, { "move", "ou", t0 }, { "resize", "ouu", t0 },
    { "set_max_size", "ii", t0 }, { "set_min_size", "ii", t0 }, { "set_maximized", "", t0 }, { "unset_maximized", "", t0 },
    { "set_fullscreen", "?o", t0 }, { "unset_fullscreen", "", t0 }, { "set_minimized", "", t0 } };
static const struct wl_message xm_top_e[] = { { "configure", "iia", t0 }, { "close", "", t0 } };
static const struct wl_interface xi_toplevel = { "xdg_toplevel", 1, 14, xm_top_r, 2, xm_top_e };
static const struct wl_message xm_dm_r[] = { { "destroy", "", t0 }, { "get_toplevel_decoration", "no", t_deco } };
static const struct wl_interface xi_decomgr = { "zxdg_decoration_manager_v1", 1, 2, xm_dm_r, 0, 0 };
static const struct wl_message xm_d_r[] = { { "destroy", "", t0 }, { "set_mode", "u", t0 }, { "unset_mode", "", t0 } };
static const struct wl_message xm_d_e[] = { { "configure", "u", t0 } };
static const struct wl_interface xi_deco = { "zxdg_toplevel_decoration_v1", 1, 3, xm_d_r, 1, xm_d_e };

static wl *dpy, *reg, *comp, *base, *decomgr, *surf, *xs, *top;
static int configured, closed, saw_dmabuf, dmabuf_ver;

static void on_global(void *d, wl *r, u32 name, const char *ifc, u32 ver)
{
    (void)d;
    if (!strcmp(ifc, "wl_compositor")) comp = w_marshal(r, 0, wi_compositor, 4, 0, name, ifc, 4u, NULL);
    else if (!strcmp(ifc, "xdg_wm_base")) base = w_marshal(r, 0, &xi_base, 1, 0, name, ifc, 1u, NULL);
    else if (!strcmp(ifc, "zxdg_decoration_manager_v1")) decomgr = w_marshal(r, 0, &xi_decomgr, 1, 0, name, ifc, 1u, NULL);
    else if (!strcmp(ifc, "zwp_linux_dmabuf_v1")) { saw_dmabuf = 1; dmabuf_ver = (int)ver; }
}
static void on_gone(void *d, wl *r, u32 name) { (void)d; (void)r; (void)name; }
static void on_ping(void *d, wl *b, u32 s) { (void)d; w_marshal(b, 3, NULL, 1, 0, s); }
static void on_xs(void *d, wl *x, u32 s) { (void)d; w_marshal(x, 4, NULL, 1, 0, s); configured++; }
static void on_top(void *d, wl *t, i32 w, i32 h, void *a) { (void)d; (void)t; (void)w; (void)h; (void)a; }
static void on_close(void *d, wl *t) { (void)d; (void)t; closed = 1; }
static void on_deco(void *d, wl *t, u32 m) { (void)d; (void)t; (void)m; }
static void (*l_reg[2])(void) = { (void (*)(void))on_global, (void (*)(void))on_gone };
static void (*l_base[1])(void) = { (void (*)(void))on_ping };
static void (*l_xs[1])(void) = { (void (*)(void))on_xs };
static void (*l_top[2])(void) = { (void (*)(void))on_top, (void (*)(void))on_close };
static void (*l_deco[1])(void) = { (void (*)(void))on_deco };

/* events that are there now (eglSwapBuffers reads the socket too) */
static void pump(void)
{
    while (w_prepare(dpy)) w_dispatch_pending(dpy);
    w_flush(dpy);
    struct pollfd p = { w_fd(dpy), 1, 0 };
    if (poll(&p, 1, 0) > 0) w_read(dpy);
    else w_cancel(dpy);
    if (w_dispatch_pending(dpy) < 0) closed = 1;
    if (w_error(dpy)) { say("the Wayland connection failed: error %d", w_error(dpy)); closed = 2; }
}

/* ---- EGL */
typedef void *E;
static E (*e_getproc)(const char *), (*e_getdpy)(u32, void *, const long *), (*e_ctx)(E, E, E, const i32 *),
         (*e_surf)(E, E, void *, const long *);
static u32 (*e_init)(E, i32 *, i32 *), (*e_bindapi)(u32), (*e_choose)(E, const i32 *, E *, i32, i32 *),
           (*e_current)(E, E, E, E), (*e_swap)(E, E), (*e_interval)(E, i32), (*e_dctx)(E, E), (*e_dsurf)(E, E), (*e_term)(E);
static i32 (*e_err)(void);
static const char *(*e_str)(E, i32);

/* ---- GL */
#define GLF(X) \
 X(const u8 *, GetString, (u32)) X(const u8 *, GetStringi, (u32, u32)) X(void, GetIntegerv, (u32, i32 *)) X(u32, GetError, (void)) \
 X(void, Viewport, (i32, i32, i32, i32)) X(void, ClearColor, (float, float, float, float)) X(void, Clear, (u32)) \
 X(void, Enable, (u32)) X(void, Disable, (u32)) X(void, Scissor, (i32, i32, i32, i32)) X(void, Finish, (void)) \
 X(u32, CreateShader, (u32)) X(void, ShaderSource, (u32, i32, const char *const *, const i32 *)) X(void, CompileShader, (u32)) \
 X(void, GetShaderiv, (u32, u32, i32 *)) X(void, GetShaderInfoLog, (u32, i32, i32 *, char *)) X(u32, CreateProgram, (void)) \
 X(void, AttachShader, (u32, u32)) X(void, LinkProgram, (u32)) X(void, GetProgramiv, (u32, u32, i32 *)) \
 X(void, GetProgramInfoLog, (u32, i32, i32 *, char *)) X(void, UseProgram, (u32)) X(i32, GetUniformLocation, (u32, const char *)) \
 X(void, UniformMatrix4fv, (i32, i32, u8, const float *)) X(void, Uniform1i, (i32, i32)) X(void, Uniform4f, (i32, float, float, float, float)) \
 X(void, GenVertexArrays, (i32, u32 *)) X(void, BindVertexArray, (u32)) X(void, GenBuffers, (i32, u32 *)) \
 X(void, BindBuffer, (u32, u32)) X(void, BufferData, (u32, long, const void *, u32)) X(void, EnableVertexAttribArray, (u32)) \
 X(void, VertexAttribPointer, (u32, i32, u32, u8, i32, const void *)) X(void, DrawElements, (u32, i32, u32, const void *)) \
 X(void, DrawArrays, (u32, i32, i32)) X(void, GenTextures, (i32, u32 *)) X(void, BindTexture, (u32, u32)) \
 X(void, TexImage2D, (u32, i32, i32, i32, i32, i32, u32, u32, const void *)) X(void, TexParameteri, (u32, u32, i32)) \
 X(void, GenerateMipmap, (u32)) X(void, ReadPixels, (i32, i32, i32, i32, u32, u32, void *)) X(void, PixelStorei, (u32, i32)) \
 X(void, GenFramebuffers, (i32, u32 *)) X(void, BindFramebuffer, (u32, u32)) X(u32, CheckFramebufferStatus, (u32)) \
 X(void, FramebufferTexture2D, (u32, u32, u32, u32, i32)) X(void, DeleteTextures, (i32, const u32 *)) \
 X(void, DeleteFramebuffers, (i32, const u32 *)) X(void, ActiveTexture, (u32)) X(void, CullFace, (u32))
#define DECL(r, n, a) static r (*gl##n) a;
GLF(DECL)
static void (*glDispatchCompute)(u32, u32, u32), (*glBindBufferBase)(u32, u32, u32), (*glMemoryBarrier)(u32),
            (*glGetBufferSubData)(u32, long, long, void *);

static u32 shader(u32 kind, const char *head, const char *src)
{
    u32 s = glCreateShader(kind);
    const char *p[2] = { head, src };
    glShaderSource(s, 2, p, NULL);
    glCompileShader(s);
    i32 ok = 0;
    glGetShaderiv(s, 0x8B81, &ok);
    if (!ok) { char l[400]; l[0] = 0; glGetShaderInfoLog(s, 400, NULL, l); check(0, "shader compile", l); }
    return s;
}
static u32 program(const char *head, const char *vs, const char *fs)
{
    u32 p = glCreateProgram();
    glAttachShader(p, shader(0x8B31, head, vs));
    glAttachShader(p, shader(0x8B30, head, fs));
    glLinkProgram(p);
    i32 ok = 0;
    glGetProgramiv(p, 0x8B82, &ok);
    if (!ok) { char l[400]; l[0] = 0; glGetProgramInfoLog(p, 400, NULL, l); check(0, "program link", l); }
    return p;
}
static const char VS[] =
"layout(location=0) in vec3 p; layout(location=1) in vec2 t; layout(location=2) in float l;\n"
"uniform mat4 m; out vec2 uv; out float li; out float fogd;\n"
"void main() { gl_Position = m * vec4(p, 1.0); uv = t; li = l; fogd = gl_Position.w; }\n";
static const char FS[] =
"in vec2 uv; in float li; in float fogd; out vec4 c; uniform sampler2D tex; uniform vec4 fog;\n"
"void main() { vec4 t = texture(tex, uv); if (t.a < 0.5) discard;\n"
" c = vec4(mix(t.rgb * li, fog.rgb, clamp((fogd - fog.a * 0.6) / (fog.a * 0.4), 0.0, 1.0)), 1.0); }\n";
static const char VS2[] = "out vec2 uv; void main() { vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
static const char FS2[] = "in vec2 uv; out vec4 c; uniform sampler2D tex; void main() { c = vec4(texture(tex, uv).rgb, 1.0); }\n";
static const char FSH[] = "in vec2 uv; out vec4 c; uniform sampler2D tex; void main() { float a = uv.x; while (a > -1.0) a = fract(a * 1.37 + texture(tex, vec2(a)).r) ; c = vec4(a); }\n";

/* ---- matrices (column major) */
static void mul(float *r, const float *a, const float *b)
{
    float o[16];
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < 4; i++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[k * 4 + i] * b[c * 4 + k];
            o[c * 4 + i] = s;
        }
    memcpy(r, o, sizeof o);
}
static void persp(float *m, double fov, double asp, double n, double f)
{
    memset(m, 0, 64);
    double t = 1.0 / tan(fov / 2);
    m[0] = (float)(t / asp); m[5] = (float)t; m[10] = (float)((f + n) / (n - f)); m[11] = -1; m[14] = (float)(2 * f * n / (n - f));
}
static void trans(float *m, double x, double y, double z)
{
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1; m[12] = (float)x; m[13] = (float)y; m[14] = (float)z;
}
static void rot(float *m, int ax, double a)
{
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1;
    float c = (float)cos(a), s = (float)sin(a);
    int i = (ax + 1) % 3, j = (ax + 2) % 3;
    m[i * 4 + i] = c; m[i * 4 + j] = s; m[j * 4 + i] = -s; m[j * 4 + j] = c;
}

/* ---- the scene: a cube, and a field of blocks as a voxel game draws it (every visible face of a
 * height map, one texture atlas with mipmaps, alpha test, fog; drawn off screen and copied to the window) */
struct vtx { float x, y, z, u, v, l; };
static u32 prog, prog2, vao_c, vao_f, vao_0, tex, fbo, fbtex, dtex;
static i32 u_m, u_fog, nidx, W = 1280, H = 720, blocks = 64;
static int fbw, fbh;

static int height(int x, int z)
{
    double a = sin(x * 0.11) * 3 + cos(z * 0.09) * 3 + sin((x + z) * 0.05) * 4;
    u32 h = (u32)(x * 73856093) ^ (u32)(z * 19349663);
    return (int)a + (int)((h >> 7) % 5 == 0);
}
static void face(struct vtx *v, float x, float y, float z, int f, int t)
{
    static const float q[5][4][3] = {
        { { 0, 1, 1 }, { 1, 1, 1 }, { 1, 1, 0 }, { 0, 1, 0 } }, { { 0, 0, 1 }, { 1, 0, 1 }, { 1, 1, 1 }, { 0, 1, 1 } },
        { { 1, 0, 0 }, { 0, 0, 0 }, { 0, 1, 0 }, { 1, 1, 0 } }, { { 1, 0, 1 }, { 1, 0, 0 }, { 1, 1, 0 }, { 1, 1, 1 } },
        { { 0, 0, 0 }, { 0, 0, 1 }, { 0, 1, 1 }, { 0, 1, 0 } } };
    static const float li[5] = { 1.0f, 0.8f, 0.8f, 0.6f, 0.6f }, uv[4][2] = { { 0, 1 }, { 1, 1 }, { 1, 0 }, { 0, 0 } };
    for (int i = 0; i < 4; i++) {
        v[i].x = x + q[f][i][0]; v[i].y = y + q[f][i][1]; v[i].z = z + q[f][i][2];
        v[i].u = ((float)(t & 3) + uv[i][0]) / 4; v[i].v = ((float)(t >> 2) + uv[i][1]) / 4;
        v[i].l = li[f];
    }
}
static u32 upload(struct vtx *v, int nq, u32 *idx)
{
    u32 vao, b[2];
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(2, b);
    glBindBuffer(0x8892, b[0]);
    glBufferData(0x8892, (long)nq * 4 * (long)sizeof *v, v, 0x88E4);
    for (int i = 0; i < nq; i++) {
        u32 *o = idx + i * 6, k = (u32)i * 4;
        o[0] = k; o[1] = k + 1; o[2] = k + 2; o[3] = k; o[4] = k + 2; o[5] = k + 3;
    }
    glBindBuffer(0x8893, b[1]);
    glBufferData(0x8893, (long)nq * 24, idx, 0x88E4);
    glVertexAttribPointer(0, 3, 0x1406, 0, sizeof *v, (void *)0);
    glVertexAttribPointer(1, 2, 0x1406, 0, sizeof *v, (void *)12);
    glVertexAttribPointer(2, 1, 0x1406, 0, sizeof *v, (void *)20);
    for (u32 i = 0; i < 3; i++) glEnableVertexAttribArray(i);
    return vao;
}
static void scene(const char *head)
{
    prog = program(head, VS, FS);
    prog2 = program(head, VS2, FS2);
    u_m = glGetUniformLocation(prog, "m");
    u_fog = glGetUniformLocation(prog, "fog");
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "tex"), 0);
    glUseProgram(prog2);
    glUniform1i(glGetUniformLocation(prog2, "tex"), 0);
    /* the atlas: 4 x 4 tiles of 16 x 16 */
    static u8 px[64 * 64 * 4];
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            int t = (y / 16) * 4 + x / 16, n = ((x * 7 + y * 13 + x * y) % 11) * 5, e = (x % 16 == 0 || y % 16 == 0) ? 40 : 0;
            u8 *p = px + (y * 64 + x) * 4;
            int r = t == 1 ? 60 : t == 2 ? 120 : t == 3 ? 110 : 150, g = t == 1 ? 150 : t == 2 ? 85 : t == 3 ? 110 : 90,
                b = t == 1 ? 60 : t == 2 ? 55 : t == 3 ? 115 : 200;
            p[0] = (u8)(r + n - e < 0 ? 0 : r + n - e); p[1] = (u8)(g + n - e < 0 ? 0 : g + n - e);
            p[2] = (u8)(b + n - e < 0 ? 0 : b + n - e); p[3] = 255;
        }
    glGenTextures(1, &tex);
    glBindTexture(0x0DE1, tex);
    glTexImage2D(0x0DE1, 0, 0x8058, 64, 64, 0, 0x1908, 0x1401, px);
    glTexParameteri(0x0DE1, 0x2801, 0x2702);            /* NEAREST_MIPMAP_LINEAR, as the game */
    glTexParameteri(0x0DE1, 0x2800, 0x2600);
    glTexParameteri(0x0DE1, 0x813D, 4);
    glGenerateMipmap(0x0DE1);
    int cap = (2 * blocks) * (2 * blocks) * 8 + 16, n = 0;
    struct vtx *v = malloc((size_t)cap * 4 * sizeof *v);
    u32 *idx = malloc((size_t)cap * 24);
    if (!v || !idx) die("malloc", "the field");
    for (int f = 0; f < 5; f++) face(v + 4 * n++, -0.5f, -0.5f, -0.5f, f, 0);
    vao_c = upload(v, n, idx);
    n = 0;
    for (int z = -blocks; z < blocks; z++)
        for (int x = -blocks; x < blocks; x++) {
            int h = height(x, z);
            face(v + 4 * n++, (float)x, (float)h, (float)z, 0, 1);
            static const int dx[5] = { 0, 0, 0, 1, -1 }, dz[5] = { 0, 1, -1, 0, 0 };
            for (int f = 1; f < 5; f++)
                for (int y = h; y > height(x + dx[f], z + dz[f]) && n < cap - 1; y--)
                    face(v + 4 * n++, (float)x, (float)y, (float)z, f, y == h ? 2 : 3);
        }
    nidx = n * 6;
    vao_f = upload(v, n, idx);
    glGenVertexArrays(1, &vao_0);
    free(v); free(idx);
}
static void target(void)
{
    if (fbw == W && fbh == H) return;
    if (fbtex) { glDeleteTextures(1, &fbtex); glDeleteTextures(1, &dtex); glDeleteFramebuffers(1, &fbo); }
    glGenTextures(1, &fbtex);
    glBindTexture(0x0DE1, fbtex);
    glTexImage2D(0x0DE1, 0, 0x8058, W, H, 0, 0x1908, 0x1401, NULL);
    glTexParameteri(0x0DE1, 0x2801, 0x2600);
    glTexParameteri(0x0DE1, 0x2800, 0x2600);
    glGenTextures(1, &dtex);
    glBindTexture(0x0DE1, dtex);
    glTexImage2D(0x0DE1, 0, 0x81A6, W, H, 0, 0x1902, 0x1405, NULL);
    glTexParameteri(0x0DE1, 0x2801, 0x2600);
    glTexParameteri(0x0DE1, 0x2800, 0x2600);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(0x8D40, fbo);
    glFramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, fbtex, 0);
    glFramebufferTexture2D(0x8D40, 0x8D00, 0x0DE1, dtex, 0);
    u32 st = glCheckFramebufferStatus(0x8D40);
    if (st != 0x8CD5) check(0, "framebuffer object", "incomplete");
    fbw = W; fbh = H;
}
static void draw(double t)
{
    float p[16], m[16], r[16];
    target();
    glBindFramebuffer(0x8D40, fbo);
    glViewport(0, 0, W, H);
    glEnable(0x0B71);                                   /* DEPTH_TEST */
    glEnable(0x0B44);                                   /* CULL_FACE */
    glClearColor(0.45f, 0.35f, 0.7f, 1);
    glClear(0x4100);
    glUseProgram(prog);
    glUniform4f(u_fog, 0.45f, 0.35f, 0.7f, (float)blocks);
    glBindTexture(0x0DE1, tex);
    persp(p, 1.2, (double)W / H, 0.1, blocks * 2.0);
    /* the field, seen from above its middle, turning */
    rot(r, 0, 0.25); mul(m, p, r);
    rot(r, 1, t * 0.4); mul(m, m, r);
    trans(r, 0, -14, 0); mul(m, m, r);
    glUniformMatrix4fv(u_m, 1, 0, m);
    glBindVertexArray(vao_f);
    glDrawElements(4, nidx, 0x1405, NULL);
    /* the cube in front */
    glDisable(0x0B44);
    trans(r, 0, 0.3, -3); mul(m, p, r);
    rot(r, 1, t); mul(m, m, r);
    rot(r, 0, t * 0.7); mul(m, m, r);
    glUniformMatrix4fv(u_m, 1, 0, m);
    glBindVertexArray(vao_c);
    glDrawElements(4, 30, 0x1405, NULL);
    /* to the window */
    glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, W, H);
    glDisable(0x0B71);
    glUseProgram(prog2);
    glBindTexture(0x0DE1, fbtex);
    glBindVertexArray(vao_0);
    glDrawArrays(4, 0, 3);
}
/* known pixels: a cleared square through the window's own framebuffer, and the off-screen picture's sky corner */
static void pixels(const char *what)
{
    u8 a[4] = { 0 }, b[4] = { 0 }, c[4] = { 0 };
    char m[120];
    glEnable(0x0C11);
    glScissor(10, 10, 20, 20);
    glClearColor(1, 0.5f, 0, 1);
    glClear(0x4000);
    glDisable(0x0C11);
    glReadPixels(15, 15, 1, 1, 0x1908, 0x1401, a);
    glReadPixels(W - 3, H - 3, 1, 1, 0x1908, 0x1401, b);
    glReadPixels(W / 2, H / 2, 1, 1, 0x1908, 0x1401, c);
    snprintf(m, sizeof m, "%s: clear %d,%d,%d (255,128,0) sky %d,%d,%d (115,89,179) middle %d,%d,%d", what, a[0], a[1], a[2], b[0], b[1], b[2],
             c[0], c[1], c[2]);
    int ok = a[0] > 250 && a[1] > 120 && a[1] < 135 && a[2] < 5 && b[0] > 108 && b[0] < 122 && b[1] > 82 && b[1] < 96 && b[2] > 172 && b[2] < 186;
    int mid = c[0] != b[0] || c[1] != b[1] || c[2] != b[2];
    check(ok && mid, "pixels read back", m);
}
static E ed, es, ec, cfg;
static wl *ew;

static double run(const char *what, double secs, int stay)
{
    double t = now(), last = t, worst = 0;
    long n = 0;
    while (!closed && (stay || now() - t < secs)) {
        draw(now() - t_start);
        if (!e_swap(ed, es)) { char m[40]; snprintf(m, sizeof m, "0x%x", e_err()); check(0, "eglSwapBuffers", m); break; }
        pump();
        double x = now();
        if (n > 2 && x - last > worst) worst = x - last;
        last = x;
        n++;
        if (stay && n % 600 == 0) say("running: %ld frames, %.1f fps", n, (double)n / (x - t));
    }
    double fps = (double)n / (now() - t);
    say("%s: %dx%d %.1f fps (%ld frames, slowest %.1f ms)", what, W, H, fps, n, worst * 1000);
    return fps;
}
static void size(int w, int h) { W = w; H = h; we_resize(ew, w, h, 0, 0); }

static void memory(const char *when)
{
    char b[4096];
    int f = open("/proc/self/status", 0), n = f >= 0 ? (int)read(f, b, sizeof b - 1) : 0;
    if (f >= 0) close(f);
    b[n > 0 ? n : 0] = 0;
    char *p = strstr(b, "VmRSS:");
    i32 vb[4] = { 0 }, tot = 0, av = 0;
    glGetError();
    glGetIntegerv(0x87FC, vb);                          /* TEXTURE_FREE_MEMORY_ATI */
    glGetIntegerv(0x9048, &tot);                        /* NVX: total, available KiB */
    glGetIntegerv(0x9049, &av);
    glGetError();
    say("memory %s: program %ld MiB resident; GL says %d MiB VRAM in all, %d free, system %d free", when, p ? atol(p + 6) / 1024 : 0,
        tot / 1024, vb[0] / 1024, vb[2] / 1024);
}
static int context(int maj, int min)
{
    const i32 at[] = { 0x3098, maj, 0x30FB, min, 0x30FD, 1, 0x3038 };       /* core profile */
    ec = e_ctx(ed, cfg, NULL, at);
    if (!ec) return 0;
    if (!e_current(ed, es, es, ec)) return 0;
#define LOAD(r, n, a) if (!(gl##n = (r (*) a)e_getproc("gl" #n))) die("eglGetProcAddress", "gl" #n);
    GLF(LOAD)
    fbw = fbh = 0; fbtex = 0;
    return 1;
}
static void drop(void) { e_current(ed, NULL, NULL, NULL); e_dctx(ed, ec); ec = NULL; }

static void compute(void)
{
    glDispatchCompute = (void (*)(u32, u32, u32))e_getproc("glDispatchCompute");
    glBindBufferBase = (void (*)(u32, u32, u32))e_getproc("glBindBufferBase");
    glMemoryBarrier = (void (*)(u32))e_getproc("glMemoryBarrier");
    glGetBufferSubData = (void (*)(u32, long, long, void *))e_getproc("glGetBufferSubData");
    static const char cs[] = "layout(local_size_x=64) in; layout(std430, binding=0) buffer B { uint v[]; };\n"
                             "void main() { v[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x * 3u + 7u; }\n";
    u32 p = glCreateProgram(), b;
    glAttachShader(p, shader(0x91B9, "#version 430 core\n", cs));
    glLinkProgram(p);
    glUseProgram(p);
    glGenBuffers(1, &b);
    glBindBuffer(0x90D2, b);
    glBufferData(0x90D2, 16384, NULL, 0x88E4);
    glBindBufferBase(0x90D2, 0, b);
    glDispatchCompute(64, 1, 1);
    glMemoryBarrier(0xFFFFFFFFu);
    static u32 o[4096];
    glGetBufferSubData(0x90D2, 0, 16384, o);
    int bad = 0;
    for (u32 i = 0; i < 4096; i++) bad += o[i] != i * 3 + 7;
    char m[60];
    snprintf(m, sizeof m, "%d of 4096 values wrong", bad);
    check(!bad, "compute shader", m);
}
static void strings(const char *asked)
{
    i32 a = 0, b = 0, p = 0;
    glGetIntegerv(0x821B, &a); glGetIntegerv(0x821C, &b); glGetIntegerv(0x9126, &p);
    say("GL asked %s: version \"%s\"", asked, glGetString(0x1F02));
    say("GL renderer \"%s\", vendor \"%s\", GLSL \"%s\", core profile %s", glGetString(0x1F01), glGetString(0x1F00), glGetString(0x8B8C),
        (p & 1) ? "yes" : "no");
}

/* --drm: what libdrm finds, step by step (why Mesa did or did not take the Radeon) */
static int drm_look(void)
{
    char b[300];
    static const char *const f[] = { "/dev/dri/renderD128", "/sys/dev/char/226:128/device/drm", "/sys/dev/char/226:128/device/uevent",
                                     "/sys/dev/char/226:128/device/vendor", "/usr/lib/dri/radeonsi_dri.so" };
    for (int i = 0; i < 5; i++) { b[0] = 0; say("access %s: %s", f[i], access(f[i], 0) ? "no" : "yes"); }
    long l = readlink("/sys/dev/char/226:128/device/subsystem", b, sizeof b - 1);
    b[l > 0 ? l : 0] = 0;
    say("subsystem link: %ld \"%s\"", l, b);
    say("realpath of the device: %s", realpath("/sys/dev/char/226:128/device", NULL));
    void *ld = lib("libdrm.so.2");
    int (*devs)(u32, void **, int) = sym(ld, "drmGetDevices2");
    int (*byid)(u64, u32, void **) = sym(ld, "drmGetDeviceFromDevId");
    int (*byfd)(int, u32, void **) = sym(ld, "drmGetDevice2");
    char *(*rname)(int) = sym(ld, "drmGetRenderDeviceNameFromFd");
    struct { int maj, min, pl, nl; char *n; } *(*ver)(int) = sym(ld, "drmGetVersion");
    void *d[16] = { 0 }, *one = NULL;
    int n = devs(0, d, 16);
    say("drmGetDevices2: %d", n);
    int r = byid((226 << 8) | 128, 0, &one);
    say("drmGetDeviceFromDevId(226:128): %d", r);
    if (!r) { struct { char **nodes; int avail, bus; } *x = one; say("  nodes %x, bus type %d, render node %s", (unsigned)x->avail, x->bus, x->avail & 4 ? x->nodes[2] : "-"); }
    int fd = open("/dev/dri/renderD128", 2 | 02000000);
    if (fd < 0) { say("open renderD128: errno %d", *__errno_location()); return 1; }
    void *v = ver(fd);
    say("drmGetVersion: %s", v ? ver(fd)->n : "failed");
    say("drmGetDevice2(fd): %d", byfd(fd, 0, &one));
    char *rn = rname(fd);
    say("drmGetRenderDeviceNameFromFd: %s", rn ? rn : "nothing");
    void *lr = dlopen("libdrm_amdgpu.so.1", 2);
    int (*init)(int, u32 *, u32 *, void **) = lr ? (void *)dlsym(lr, "amdgpu_device_initialize") : NULL;
    u32 a = 0, c = 0;
    void *h = NULL;
    if (init) say("amdgpu_device_initialize: %d (%u.%u)", init(fd, &a, &c, &h), a, c);
    else say("libdrm_amdgpu: %s", dlerror());
    return 0;
}

int main(int argc, char **argv)
{
    int bench = 0, stay = 0, hang = 0, gmaj = 0, gmin = 0;
    double secs = 0;
    int clear = -1, opaque = 0;
    t_start = now();
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--bench")) { bench = 1; if (*v >= '0' && *v <= '9') { secs = (double)atol(v); i++; } }
        else if (!strcmp(a, "--stay")) stay = 1;
        else if (!strcmp(a, "--hang")) hang = 1;
        else if (!strcmp(a, "--clear")) { clear = (int)atol(v); i++; }
        else if (!strcmp(a, "--opaque")) opaque = 1;
        else if (!strcmp(a, "--drm")) return drm_look();
        else if (!strcmp(a, "--secs")) { secs = (double)atol(v); i++; }
        else if (!strcmp(a, "--blocks")) { blocks = (int)atol(v); i++; }
        else if (!strcmp(a, "--gl")) { gmaj = v[0] - '0'; gmin = v[0] && v[1] ? v[2] - '0' : 0; i++; }
        else if (!strcmp(a, "--size")) { W = (int)atol(v); const char *x = strstr(v, "x"); H = x ? (int)atol(x + 1) : W; i++; }
        else { say("unknown argument %s", a); return 2; }
    }
    if (blocks < 4 || blocks > 400 || W < 64 || H < 64 || W > 8192 || H > 8192) { say("bad size"); return 2; }
    void *lw = lib("libwayland-client.so.0"), *le = lib("libwayland-egl.so.1"), *lg = lib("libEGL.so.1");
    w_connect = sym(lw, "wl_display_connect"); w_roundtrip = sym(lw, "wl_display_roundtrip"); w_flush = sym(lw, "wl_display_flush");
    w_dispatch_pending = sym(lw, "wl_display_dispatch_pending"); w_prepare = sym(lw, "wl_display_prepare_read");
    w_read = sym(lw, "wl_display_read_events"); w_cancel = sym(lw, "wl_display_cancel_read"); w_fd = sym(lw, "wl_display_get_fd");
    w_error = sym(lw, "wl_display_get_error"); w_disconnect = sym(lw, "wl_display_disconnect");
    w_marshal = sym(lw, "wl_proxy_marshal_flags"); w_listen = sym(lw, "wl_proxy_add_listener"); w_ver = sym(lw, "wl_proxy_get_version");
    wi_registry = sym(lw, "wl_registry_interface"); wi_compositor = sym(lw, "wl_compositor_interface"); wi_surface = sym(lw, "wl_surface_interface");
    wi_region = sym(lw, "wl_region_interface");
    we_create = sym(le, "wl_egl_window_create"); we_resize = sym(le, "wl_egl_window_resize"); we_destroy = sym(le, "wl_egl_window_destroy");
    e_getproc = sym(lg, "eglGetProcAddress"); e_getdpy = sym(lg, "eglGetPlatformDisplay"); e_ctx = sym(lg, "eglCreateContext");
    e_surf = sym(lg, "eglCreatePlatformWindowSurface"); e_init = sym(lg, "eglInitialize"); e_bindapi = sym(lg, "eglBindAPI");
    e_choose = sym(lg, "eglChooseConfig"); e_current = sym(lg, "eglMakeCurrent"); e_swap = sym(lg, "eglSwapBuffers");
    e_interval = sym(lg, "eglSwapInterval"); e_dctx = sym(lg, "eglDestroyContext"); e_dsurf = sym(lg, "eglDestroySurface");
    e_term = sym(lg, "eglTerminate"); e_err = sym(lg, "eglGetError"); e_str = sym(lg, "eglQueryString");

    dpy = w_connect(NULL);
    if (!dpy) die("wl_display_connect", "no compositor (XDG_RUNTIME_DIR, WAYLAND_DISPLAY)");
    reg = w_marshal(dpy, 1, wi_registry, w_ver(dpy), 0, NULL);
    w_listen(reg, l_reg, NULL);
    w_roundtrip(dpy);
    if (!comp || !base) die("registry", "no wl_compositor or xdg_wm_base");
    say("compositor: linux-dmabuf %s%d", saw_dmabuf ? "version " : "not offered ", dmabuf_ver);
    w_listen(base, l_base, NULL);
    ed = e_getdpy(0x31D8, dpy, NULL);                    /* EGL_PLATFORM_WAYLAND */
    i32 maj = 0, min = 0;
    char m[200];
    if (!ed || !e_init(ed, &maj, &min)) { snprintf(m, sizeof m, "0x%x", e_err()); die("eglInitialize", m); }
    const char *ext = e_str(ed, 0x3055);
    say("EGL %d.%d, vendor \"%s\", driver %s", maj, min, e_str(ed, 0x3053),
        ext && strstr(ext, "EGL_EXT_image_dma_buf_import") ? "with dma-buf import" : "without dma-buf import");
    if (!e_bindapi(0x30A2)) die("eglBindAPI", "no desktop OpenGL");
    const i32 ca[] = { 0x3033, 4, 0x3040, 8, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, clear >= 0 ? 8 : 0, 0x3038 };   /* (GLFW asks for alpha) */
    i32 nc = 0;
    if (!e_choose(ed, ca, &cfg, 1, &nc) || nc < 1) die("eglChooseConfig", "no config");
    surf = w_marshal(comp, 0, wi_surface, w_ver(comp), 0, NULL);
    xs = w_marshal(base, 2, &xi_surface, 1, 0, NULL, surf);
    w_listen(xs, l_xs, NULL);
    top = w_marshal(xs, 1, &xi_toplevel, 1, 0, NULL);
    w_listen(top, l_top, NULL);
    w_marshal(top, 2, NULL, 1, 0, "OpenGL (glspin)");
    w_marshal(top, 3, NULL, 1, 0, "glspin");
    if (decomgr) { wl *d = w_marshal(decomgr, 1, &xi_deco, 1, 0, NULL, top); w_listen(d, l_deco, NULL); w_marshal(d, 1, NULL, 1, 0, 2u); }
    w_marshal(surf, 6, NULL, w_ver(surf), 0);
    for (int i = 0; i < 50 && !configured; i++) w_roundtrip(dpy);
    if (!configured) die("xdg_surface", "no configure");
    ew = we_create(surf, W, H);
    es = e_surf(ed, cfg, ew, NULL);
    if (!es) { snprintf(m, sizeof m, "0x%x", e_err()); die("eglCreatePlatformWindowSurface", m); }

    if (clear >= 0) {
        if (!context(3, 3)) die("context", "3.3 core");
        strings("3.3 core");
        if (opaque) {
            wl *r = w_marshal(comp, 1, wi_region, w_ver(comp), 0, NULL);
            w_marshal(r, 1, NULL, w_ver(r), 0, 0, 0, W, H);
            w_marshal(surf, 4, NULL, w_ver(surf), 0, r);
            w_marshal(r, 0, NULL, w_ver(r), 1);           /* WL_MARSHAL_FLAG_DESTROY */
        }
        say("clear: alpha %d, %s", clear, opaque ? "opaque region" : "no region");
        for (double t = now(); now() - t < 10 && !closed; pump()) {
            glClearColor(1, 0.5f, 0, (float)clear);
            glClear(0x4000);
            if (!e_swap(ed, es)) die("eglSwapBuffers", "");
        }
        drop();
        return closed == 2;
    }
    if (bench || stay || hang) {
        if (!gmaj) { gmaj = 3; gmin = 3; }
        snprintf(m, sizeof m, "%d.%d core", gmaj, gmin);
        if (!context(gmaj, gmin)) die("context", m);
        strings(m);
        char head[40];
        snprintf(head, sizeof head, "#version 330 core\n");
        scene(head);
        say("the field: %d blocks across, %d triangles", blocks * 2, nidx / 3);
        if (hang) {
            draw(0); e_swap(ed, es);
            u32 hp = program(head, VS2, FSH);
            glUseProgram(hp); glBindVertexArray(vao_0); glBindTexture(0x0DE1, tex);
            double t = now();
            glDrawArrays(4, 0, 3);
            say("a draw that never ends: submitted, waiting");
            glFinish();
            say("glFinish came back after %.1f s, GL error 0x%x", now() - t, glGetError());
            run("after the hang", 3, 0);
        } else if (stay) { e_interval(ed, 1); run("stay", 0, 1); }
        else {
            if (secs <= 0) secs = 8;
            e_interval(ed, 0);
            int sz[2][2] = { { 1280, 720 }, { 1920, 1080 } };
            for (int i = 0; i < 2 && !closed; i++) { size(sz[i][0], sz[i][1]); run("warm-up", 2, 0); run("bench, vsync off", secs, 0); memory("now"); }
        }
        drop();
        say("done");
        return closed == 2;
    }

    /* the whole check */
    double s = secs > 0 ? secs : 3;
    static const int asks[][2] = { { 3, 2 }, { 3, 3 }, { 4, 6 }, { 4, 5 }, { 4, 3 } };
    int done4 = 0;
    for (int k = 0; k < 5 && !closed; k++) {
        if (asks[k][0] == 4 && done4) break;
        snprintf(m, sizeof m, "%d.%d core", asks[k][0], asks[k][1]);
        if (!context(asks[k][0], asks[k][1])) {
            if (k < 2) { char q[80]; snprintf(q, sizeof q, "%s (0x%x)", m, e_err()); check(0, "context", q); }
            else say("no %s context", m);
            continue;
        }
        check(1, "context", m);
        strings(m);
        if (k == 0) { drop(); continue; }                /* the game's own ask: that it exists */
        char head[40];
        snprintf(head, sizeof head, "#version %d%d0 core\n", asks[k][0], asks[k][1]);
        scene(head);
        e_interval(ed, 1);
        draw(0);
        pixels(m);
        double v = run("vsync on", s, 0);
        check(v < 75, "vsync on holds the display's rate", "");
        e_interval(ed, 0);
        run("vsync off", s, 0);
        size(800, 500); run("resized", s / 2, 0); draw(1); pixels("800x500");
        size(1920, 1080); run("resized", s / 2, 0); draw(1); pixels("1920x1080");
        size(1280, 720); run("resized back", 0.5, 0);
        if (asks[k][0] == 4) { done4 = 1; compute(); }
        u32 e = glGetError();
        snprintf(m, sizeof m, "0x%x", e);
        check(!e, "no GL error", e ? m : "");
        memory("now");
        drop();
    }
    check(done4, "a 4.x core context", "");
    check(!closed, "the window stayed open", closed == 2 ? "protocol error" : closed ? "closed by the user" : "");
    e_dsurf(ed, es); we_destroy(ew); e_term(ed); w_disconnect(dpy);
    char o[80];
    int n = fails ? snprintf(o, sizeof o, "glspin: FAIL %d of %d checks\n", fails, checks) : snprintf(o, sizeof o, "glspin: PASS %d checks\n", checks);
    write(1, o, (size_t)n);
    return fails != 0;
}

/* musl's crt1, in C: the kernel's stack to __libc_start_main */
int __libc_start_main(int (*)(int, char **), int, char **, void (*)(void), void (*)(void), void (*)(void));
__attribute__((used)) static void start_c(long *sp) { __libc_start_main((int (*)(int, char **))main, (int)sp[0], (char **)(sp + 1), 0, 0, 0); }
__asm__ (".globl _start\n_start: xor %ebp,%ebp\n mov %rsp,%rdi\n and $-16,%rsp\n call start_c\n");
