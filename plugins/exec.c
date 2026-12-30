/*
 * Shows a running program, by way of a deliberately tiny Wayland compositor: one
 * output, no input, no window management beyond "newest window wins". Client buffers are imported as
 * dmabufs, so frames never leave the GPU. X11 programs are served by a private
 * rootful Xwayland, with a few lines of window manager to make windows fill it.
 */
#include "../livebg.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <EGL/eglext.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <drm_fourcc.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

#include "linux-dmabuf-v1-protocol.h"
#include "viewporter-protocol.h"
#include "xdg-decoration-unstable-v1-protocol.h"
#include "xdg-shell-protocol.h"

#define MAX_SLOTS 20 /* one per renderer, plus latest, plus one to draw into */
#define MAX_READS 16
#define MAX_PLANES 4

#define log_(...) do { fprintf(stderr, "livebg: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define vlog(...) do { if (H.cfg.verbose) log_(__VA_ARGS__); } while (0)

/* An imported dmabuf. Outlives its wl_buffer while a surface shows it. */
struct dbuf {
    int refs;
    struct wl_resource *res;
    EGLImage image;
    GLuint tex;
    int w, h;
    bool opaque;
};

struct surface {
    struct wl_resource *res;
    struct wl_list link;            /* H.surfaces */

    /* pending */
    struct wl_resource *p_buffer;
    struct wl_listener p_buffer_gone;
    bool p_attached;
    struct wl_list p_callbacks;
    int p_scale;

    /* current */
    struct dbuf *buf;
    GLuint shm_tex;
    bool has_content, opaque;
    int buf_w, buf_h, scale;
    struct wl_list callbacks;
    struct wl_resource *viewport;
    double src[4];                  /* x y w h in surface units, w < 0: unset */
    int dst[2];                     /* w < 0: unset */

    /* tree: subsurfaces and popups */
    struct surface *parent;
    struct wl_list children, sibling;
    int x, y;

    /* xdg-shell */
    struct wl_resource *xdg, *toplevel, *popup;
    int popup_box[4];
    bool configured, mapped;
    int geo[4];                     /* window geometry, w == 0: unset */
    struct wl_list top_link;        /* H.toplevels, newest first */
};

struct slot {
    GLuint tex, fbo;
    int width, height;
    GLsync ready;                   /* glWaitSync on this before sampling */
    int refs;
    GLsync reads[MAX_READS];
    int n_reads;
};

struct format { uint32_t fourcc, pad; uint64_t modifier; };

static struct {
    struct livebg cfg;
    struct wl_display *dpy;
    struct wl_event_loop *loop;
    pthread_t thread, wm_thread;
    bool wm_started;
    atomic_bool stop;
    int stop_fd[2];
    int tick_fd;

    struct wl_list surfaces, toplevels, keyboards;
    struct surface *focus;
    bool dirty;

    EGLContext ctx;
    GLuint prog;
    GLint u_dst, u_src, u_opaque;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_to_texture;

    struct format *formats;
    int n_formats, table_fd;
    dev_t device;
    bool have_device;

    int keymap_fd, keymap_size;

    struct wl_client *x_client;
    pid_t x_pid, pid;
    char xauth_path[256];
    unsigned char cookie[16];
    int x_display;
    const char *socket;

    atomic_int n_wl_windows, n_x_windows;
    bool reaped;
    int status;
    double reaped_at;

    pthread_mutex_t lock;
    pthread_cond_t new_frame;
    struct slot slots[MAX_SLOTS];
    struct slot *latest;
    uint64_t serial;
} H = {
    .lock = PTHREAD_MUTEX_INITIALIZER, .new_frame = PTHREAD_COND_INITIALIZER,
    .x_display = -1, .table_fd = -1, .keymap_fd = -1,
};

static uint32_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static void res_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}

static struct wl_resource *make(struct wl_client *c, const struct wl_interface *i,
                                int version, uint32_t id, const void *impl,
                                void *data, wl_resource_destroy_func_t gone)
{
    struct wl_resource *r = wl_resource_create(c, i, version, id);
    if (!r) { wl_client_post_no_memory(c); return NULL; }
    wl_resource_set_implementation(r, impl, data, gone);
    return r;
}

/* ---------------------------------------------------------------- focus */

static void unlink_resource(struct wl_resource *r) { wl_list_remove(wl_resource_get_link(r)); }

static void send_focus(struct surface *s, bool enter)
{
    struct wl_resource *k;
    wl_resource_for_each(k, &H.keyboards) {
        if (wl_resource_get_client(k) != wl_resource_get_client(s->res)) continue;
        uint32_t serial = wl_display_next_serial(H.dpy);
        if (enter) {
            struct wl_array none;
            wl_array_init(&none);
            wl_keyboard_send_enter(k, serial, s->res, &none);
            wl_keyboard_send_modifiers(k, serial, 0, 0, 0, 0);
        } else {
            wl_keyboard_send_leave(k, serial, s->res);
        }
    }
}

/* Many games pause without focus, so whatever is on show always has it. */
static void update_focus(void)
{
    struct surface *s, *want = NULL;
    wl_list_for_each(s, &H.toplevels, top_link) {
        if (!s->mapped) continue;
        bool is_x = wl_resource_get_client(s->res) == H.x_client;
        if (!want || !is_x) want = s;
        if (!is_x) break;
    }
    if (want == H.focus) return;
    if (H.focus) send_focus(H.focus, false);
    H.focus = want;
    if (want) send_focus(want, true);
    H.dirty = true;
}

static void set_mapped(struct surface *s, bool mapped)
{
    if (s->mapped == mapped) return;
    s->mapped = mapped;
    if (s->toplevel && wl_resource_get_client(s->res) != H.x_client)
        atomic_fetch_add(&H.n_wl_windows, mapped ? 1 : -1);
    update_focus();
}

/* ---------------------------------------------------------------- buffers */

static void dbuf_unref(struct dbuf *b)
{
    if (!b || --b->refs) return;
    glDeleteTextures(1, &b->tex);
    eglDestroyImage(H.cfg.egl, b->image);
    free(b);
}

static void dbuf_res_gone(struct wl_resource *r)
{
    struct dbuf *b = wl_resource_get_user_data(r);
    b->res = NULL;
    dbuf_unref(b);
}

static const struct wl_buffer_interface buffer_impl = { .destroy = res_destroy };

struct params {
    int fd[MAX_PLANES];
    uint32_t offset[MAX_PLANES], stride[MAX_PLANES];
    uint64_t modifier;
    bool used;
};

static void params_gone(struct wl_resource *r)
{
    struct params *p = wl_resource_get_user_data(r);
    for (int i = 0; i < MAX_PLANES; i++) if (p->fd[i] >= 0) close(p->fd[i]);
    free(p);
}

static void params_add(struct wl_client *c, struct wl_resource *r, int32_t fd, uint32_t plane,
                       uint32_t offset, uint32_t stride, uint32_t hi, uint32_t lo)
{
    (void)c;
    struct params *p = wl_resource_get_user_data(r);
    if (plane >= MAX_PLANES || p->fd[plane] >= 0) {
        close(fd);
        wl_resource_post_error(r, plane >= MAX_PLANES
                ? ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX
                : ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "bad plane");
        return;
    }
    p->fd[plane] = fd;
    p->offset[plane] = offset;
    p->stride[plane] = stride;
    p->modifier = (uint64_t)hi << 32 | lo;
}

static bool is_opaque(uint32_t f)
{
    return f == DRM_FORMAT_XRGB8888 || f == DRM_FORMAT_XBGR8888 ||
           f == DRM_FORMAT_XRGB2101010 || f == DRM_FORMAT_XBGR2101010 ||
           f == DRM_FORMAT_XBGR16161616F || f == DRM_FORMAT_RGB565;
}

static struct dbuf *import(struct params *p, int w, int h, uint32_t format)
{
    static const EGLAttrib fd[] = { EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                    EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT };
    static const EGLAttrib off[] = { EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                     EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT };
    static const EGLAttrib pitch[] = { EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                       EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT };
    static const EGLAttrib lo[] = { EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                    EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT };
    static const EGLAttrib hi[] = { EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                    EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT };
    if (p->fd[0] < 0 || w <= 0 || h <= 0) return NULL;

    EGLAttrib a[64];
    int n = 0;
#define ADD(k, v) (a[n++] = (k), a[n++] = (EGLAttrib)(v))
    ADD(EGL_WIDTH, w);
    ADD(EGL_HEIGHT, h);
    ADD(EGL_LINUX_DRM_FOURCC_EXT, format);
    for (int i = 0; i < MAX_PLANES && p->fd[i] >= 0; i++) {
        ADD(fd[i], p->fd[i]);
        ADD(off[i], p->offset[i]);
        ADD(pitch[i], p->stride[i]);
        if (p->modifier != DRM_FORMAT_MOD_INVALID) {
            ADD(lo[i], p->modifier & 0xffffffff);
            ADD(hi[i], p->modifier >> 32);
        }
    }
#undef ADD
    a[n] = EGL_NONE;
    EGLImage img = eglCreateImage(H.cfg.egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (img == EGL_NO_IMAGE) {
        vlog("dmabuf import failed: %.4s modifier %#llx", (char *)&format,
             (unsigned long long)p->modifier);
        return NULL;
    }
    struct dbuf *b = calloc(1, sizeof *b);
    b->refs = 1;
    b->image = img;
    b->w = w;
    b->h = h;
    b->opaque = is_opaque(format);
    glGenTextures(1, &b->tex);
    glBindTexture(GL_TEXTURE_2D, b->tex);
    H.image_to_texture(GL_TEXTURE_2D, img);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return b;
}

static void params_finish(struct wl_client *c, struct wl_resource *r, uint32_t id,
                          int w, int h, uint32_t format)
{
    struct params *p = wl_resource_get_user_data(r);
    if (p->used) {
        wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "already used");
        return;
    }
    p->used = true;
    struct dbuf *b = import(p, w, h, format);
    if (!b) {
        if (id) wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                       "import failed");
        else zwp_linux_buffer_params_v1_send_failed(r);
        return;
    }
    b->res = make(c, &wl_buffer_interface, 1, id, &buffer_impl, b, dbuf_res_gone);
    if (!b->res) dbuf_unref(b);
    else if (!id) zwp_linux_buffer_params_v1_send_created(r, b->res);
}

static void params_create(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h,
                          uint32_t format, uint32_t flags)
{
    (void)flags;
    params_finish(c, r, 0, w, h, format);
}

static void params_create_immed(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                int32_t w, int32_t h, uint32_t format, uint32_t flags)
{
    (void)flags;
    params_finish(c, r, id, w, h, format);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = res_destroy, .add = params_add,
    .create = params_create, .create_immed = params_create_immed,
};

static void dmabuf_create_params(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct params *p = calloc(1, sizeof *p);
    for (int i = 0; i < MAX_PLANES; i++) p->fd[i] = -1;
    p->modifier = DRM_FORMAT_MOD_INVALID;
    if (!make(c, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(r), id,
              &params_impl, p, params_gone))
        free(p);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = { .destroy = res_destroy };

static void dmabuf_feedback(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct wl_resource *f = make(c, &zwp_linux_dmabuf_feedback_v1_interface,
                                 wl_resource_get_version(r), id, &feedback_impl, NULL, NULL);
    if (!f) return;
    struct wl_array dev, idx;
    wl_array_init(&dev);
    wl_array_init(&idx);
    memcpy(wl_array_add(&dev, sizeof H.device), &H.device, sizeof H.device);
    for (int i = 0; i < H.n_formats; i++) *(uint16_t *)wl_array_add(&idx, 2) = (uint16_t)i;
    zwp_linux_dmabuf_feedback_v1_send_format_table(f, H.table_fd, H.n_formats * sizeof *H.formats);
    zwp_linux_dmabuf_feedback_v1_send_main_device(f, &dev);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(f, &dev);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(f, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(f, &idx);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(f);
    zwp_linux_dmabuf_feedback_v1_send_done(f);
    wl_array_release(&dev);
    wl_array_release(&idx);
}

static void dmabuf_surface_feedback(struct wl_client *c, struct wl_resource *r, uint32_t id,
                                    struct wl_resource *surface)
{
    (void)surface;
    dmabuf_feedback(c, r, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = res_destroy, .create_params = dmabuf_create_params,
    .get_default_feedback = dmabuf_feedback, .get_surface_feedback = dmabuf_surface_feedback,
};

static void bind_dmabuf(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = make(c, &zwp_linux_dmabuf_v1_interface, version, id,
                                 &dmabuf_impl, NULL, NULL);
    if (!r || version >= 4) return;
    for (int i = 0; i < H.n_formats; i++) {
        uint64_t m = H.formats[i].modifier;
        if (version >= 3)
            zwp_linux_dmabuf_v1_send_modifier(r, H.formats[i].fourcc, m >> 32, m & 0xffffffff);
        else if (m == DRM_FORMAT_MOD_INVALID)
            zwp_linux_dmabuf_v1_send_format(r, H.formats[i].fourcc);
    }
}

static int make_shared_fd(const char *name, const void *data, size_t size)
{
    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (write(fd, data, size) != (ssize_t)size) { close(fd); return -1; }
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    return fd;
}

static bool query_formats(void)
{
    static const uint32_t wanted[] = {
        DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888,
        DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010,
        DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR16161616F, DRM_FORMAT_ABGR16161616F,
        DRM_FORMAT_RGB565,
    };
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query =
        (void *)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    PFNEGLQUERYDISPLAYATTRIBEXTPROC attrib = (void *)eglGetProcAddress("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC devstr = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    const char *ext = eglQueryString(H.cfg.egl, EGL_EXTENSIONS);
    if (!query || !ext || !strstr(ext, "EGL_EXT_image_dma_buf_import_modifiers")) return false;

    H.formats = calloc(sizeof wanted / sizeof *wanted * 129, sizeof *H.formats);
    for (size_t i = 0; i < sizeof wanted / sizeof *wanted; i++) {
        EGLuint64KHR mods[128];
        EGLBoolean external[128];
        EGLint n = 0;
        if (!query(H.cfg.egl, (EGLint)wanted[i], 128, mods, external, &n)) continue;
        for (int j = 0; j < n; j++)
            if (!external[j])
                H.formats[H.n_formats++] = (struct format){ wanted[i], 0, mods[j] };
        H.formats[H.n_formats++] = (struct format){ wanted[i], 0, DRM_FORMAT_MOD_INVALID };
    }
    H.table_fd = make_shared_fd("livebg-formats", H.formats, H.n_formats * sizeof *H.formats);

    EGLAttrib dev = 0;
    struct stat st;
    if (attrib && devstr && attrib(H.cfg.egl, EGL_DEVICE_EXT, &dev) && dev) {
        const char *node = devstr((EGLDeviceEXT)dev, EGL_DRM_RENDER_NODE_FILE_EXT);
        if (node && !stat(node, &st)) { H.device = st.st_rdev; H.have_device = true; }
    }
    return H.n_formats > 0;
}

/* ---------------------------------------------------------------- surfaces */

static void callback_gone(struct wl_resource *r) { unlink_resource(r); }

static void p_buffer_gone(struct wl_listener *l, void *data)
{
    (void)data;
    struct surface *s = wl_container_of(l, s, p_buffer_gone);
    s->p_buffer = NULL;
    wl_list_remove(&l->link);
    wl_list_init(&l->link);
}

static void set_pending_buffer(struct surface *s, struct wl_resource *b)
{
    wl_list_remove(&s->p_buffer_gone.link);
    wl_list_init(&s->p_buffer_gone.link);
    s->p_buffer = b;
    if (b) wl_resource_add_destroy_listener(b, &s->p_buffer_gone);
}

static void drop_buffer(struct surface *s)
{
    if (!s->buf) return;
    if (s->buf->res) wl_buffer_send_release(s->buf->res);
    dbuf_unref(s->buf);
    s->buf = NULL;
}

static void surface_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *b,
                           int32_t x, int32_t y)
{
    (void)c; (void)x; (void)y;
    struct surface *s = wl_resource_get_user_data(r);
    set_pending_buffer(s, b);
    s->p_attached = true;
}

static void surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *cb = make(c, &wl_callback_interface, 1, id, NULL, NULL, callback_gone);
    if (cb) wl_list_insert(s->p_callbacks.prev, wl_resource_get_link(cb));
}

static void upload_shm(struct surface *s, struct wl_shm_buffer *shm)
{
    int w = wl_shm_buffer_get_width(shm), h = wl_shm_buffer_get_height(shm);
    if (!s->shm_tex) glGenTextures(1, &s->shm_tex);
    glBindTexture(GL_TEXTURE_2D, s->shm_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, wl_shm_buffer_get_stride(shm) / 4);
    wl_shm_buffer_begin_access(shm);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE,
                 wl_shm_buffer_get_data(shm));
    wl_shm_buffer_end_access(shm);
    s->buf_w = w;
    s->buf_h = h;
    s->opaque = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XRGB8888;
}

static void send_configure(struct surface *s)
{
    if (s->toplevel) {
        struct wl_array st;
        wl_array_init(&st);
        *(uint32_t *)wl_array_add(&st, 4) = XDG_TOPLEVEL_STATE_FULLSCREEN;
        *(uint32_t *)wl_array_add(&st, 4) = XDG_TOPLEVEL_STATE_ACTIVATED;
        xdg_toplevel_send_configure(s->toplevel, H.cfg.width, H.cfg.height, &st);
        wl_array_release(&st);
    } else if (s->popup) {
        xdg_popup_send_configure(s->popup, s->popup_box[0], s->popup_box[1],
                                 s->popup_box[2], s->popup_box[3]);
    } else {
        return;
    }
    xdg_surface_send_configure(s->xdg, wl_display_next_serial(H.dpy));
    s->configured = true;
}

static void surface_commit(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    s->scale = s->p_scale;

    if (s->p_attached) {
        struct wl_resource *b = s->p_buffer;
        struct wl_shm_buffer *shm = b ? wl_shm_buffer_get(b) : NULL;
        s->p_attached = false;
        set_pending_buffer(s, NULL);
        if (shm) {
            drop_buffer(s);
            upload_shm(s, shm);
            wl_buffer_send_release(b);
        } else if (b) {
            struct dbuf *d = wl_resource_get_user_data(b);
            if (d != s->buf) {
                /* Safe while the GPU still reads the old one: the kernel
                 * orders the client's next write after it. */
                drop_buffer(s);
                d->refs++;
                s->buf = d;
            }
            s->buf_w = d->w;
            s->buf_h = d->h;
            s->opaque = d->opaque;
        } else {
            drop_buffer(s);
        }
        s->has_content = b != NULL;
        H.dirty = true;
    }
    wl_list_insert_list(s->callbacks.prev, &s->p_callbacks);
    wl_list_init(&s->p_callbacks);

    if (s->xdg && !s->configured) send_configure(s);
    if (s->toplevel) set_mapped(s, s->has_content);
}

static void surface_scale(struct wl_client *c, struct wl_resource *r, int32_t scale)
{
    (void)c;
    if (scale > 0) ((struct surface *)wl_resource_get_user_data(r))->p_scale = scale;
}

static void nop_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *x)
{ (void)c; (void)r; (void)x; }
static void nop_i4(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b, int32_t d, int32_t e)
{ (void)c; (void)r; (void)a; (void)b; (void)d; (void)e; }
static void nop_i2(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b)
{ (void)c; (void)r; (void)a; (void)b; }
static void nop_i1(struct wl_client *c, struct wl_resource *r, int32_t a)
{ (void)c; (void)r; (void)a; }
static void nop_u1(struct wl_client *c, struct wl_resource *r, uint32_t a)
{ (void)c; (void)r; (void)a; }
static void nop(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void nop_str(struct wl_client *c, struct wl_resource *r, const char *s)
{ (void)c; (void)r; (void)s; }

static const struct wl_surface_interface surface_impl = {
    .destroy = res_destroy, .attach = surface_attach, .damage = nop_i4,
    .frame = surface_frame, .set_opaque_region = nop_region, .set_input_region = nop_region,
    .commit = surface_commit, .set_buffer_transform = nop_i1,
    .set_buffer_scale = surface_scale, .damage_buffer = nop_i4, .offset = nop_i2,
};

static void unparent(struct surface *s)
{
    if (!s->parent) return;
    wl_list_remove(&s->sibling);
    s->parent = NULL;
    H.dirty = true;
}

static void set_parent(struct surface *s, struct surface *parent)
{
    unparent(s);
    s->parent = parent;
    if (parent) wl_list_insert(parent->children.prev, &s->sibling);
}

static void surface_gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct surface *child, *tmp;
    struct wl_resource *cb, *cbt;
    set_mapped(s, false);
    if (s->toplevel) { wl_list_remove(&s->top_link); wl_resource_set_user_data(s->toplevel, NULL); }
    if (s->popup) wl_resource_set_user_data(s->popup, NULL);
    if (s->xdg) wl_resource_set_user_data(s->xdg, NULL);
    if (s->viewport) wl_resource_set_user_data(s->viewport, NULL);
    wl_list_for_each_safe(child, tmp, &s->children, sibling) unparent(child);
    unparent(s);
    wl_resource_for_each_safe(cb, cbt, &s->callbacks) wl_resource_destroy(cb);
    wl_resource_for_each_safe(cb, cbt, &s->p_callbacks) wl_resource_destroy(cb);
    set_pending_buffer(s, NULL);
    drop_buffer(s);
    if (s->shm_tex) glDeleteTextures(1, &s->shm_tex);
    wl_list_remove(&s->link);
    H.dirty = true;
    free(s);
}

static void compositor_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct surface *s = calloc(1, sizeof *s);
    s->scale = s->p_scale = 1;
    s->src[2] = -1;
    s->dst[0] = -1;
    wl_list_init(&s->p_callbacks);
    wl_list_init(&s->callbacks);
    wl_list_init(&s->children);
    wl_list_init(&s->p_buffer_gone.link);
    s->p_buffer_gone.notify = p_buffer_gone;
    s->res = make(c, &wl_surface_interface, wl_resource_get_version(r), id,
                  &surface_impl, s, surface_gone);
    if (!s->res) { free(s); return; }
    wl_list_insert(&H.surfaces, &s->link);
}

static const struct wl_region_interface region_impl = {
    .destroy = res_destroy, .add = nop_i4, .subtract = nop_i4,
};
static void compositor_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    make(c, &wl_region_interface, wl_resource_get_version(r), id, &region_impl, NULL, NULL);
}
static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface, .create_region = compositor_create_region,
};

/* subsurfaces (always treated as desynchronised) */

static void subsurface_position(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->x = x; s->y = y; H.dirty = true; }
}
static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = res_destroy, .set_position = subsurface_position,
    .place_above = nop_region, .place_below = nop_region, .set_sync = nop, .set_desync = nop,
};
static void subcompositor_get(struct wl_client *c, struct wl_resource *r, uint32_t id,
                              struct wl_resource *surf, struct wl_resource *parent)
{
    struct surface *s = wl_resource_get_user_data(surf), *p = wl_resource_get_user_data(parent), *a;
    for (a = p; a; a = a->parent)
        if (a == s) {
            wl_resource_post_error(r, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE, "parent loop");
            return;
        }
    if (make(c, &wl_subsurface_interface, wl_resource_get_version(r), id,
             &subsurface_impl, s, NULL))
        set_parent(s, p);
}
static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = res_destroy, .get_subsurface = subcompositor_get,
};

/* viewporter */

static void viewport_source(struct wl_client *c, struct wl_resource *r, wl_fixed_t x, wl_fixed_t y,
                            wl_fixed_t w, wl_fixed_t h)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->src[0] = wl_fixed_to_double(x);
    s->src[1] = wl_fixed_to_double(y);
    s->src[2] = wl_fixed_to_double(w);
    s->src[3] = wl_fixed_to_double(h);
}
static void viewport_destination(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->dst[0] = w; s->dst[1] = h; }
}
static const struct wp_viewport_interface viewport_impl = {
    .destroy = res_destroy, .set_source = viewport_source, .set_destination = viewport_destination,
};
static void viewport_gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->viewport = NULL; s->src[2] = -1; s->dst[0] = -1; }
}
static void viewporter_get(struct wl_client *c, struct wl_resource *r, uint32_t id,
                           struct wl_resource *surf)
{
    struct surface *s = wl_resource_get_user_data(surf);
    if (s->viewport) {
        wl_resource_post_error(r, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS, "viewport exists");
        return;
    }
    s->viewport = make(c, &wp_viewport_interface, 1, id, &viewport_impl, s, viewport_gone);
}
static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = res_destroy, .get_viewport = viewporter_get,
};

/* ---------------------------------------------------------------- xdg-shell */

static void toplevel_gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    set_mapped(s, false);
    wl_list_remove(&s->top_link);
    s->toplevel = NULL;
    s->configured = false;
    update_focus();
}
static void reconfigure(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (s && s->configured) send_configure(s);
}
static void toplevel_reconf(struct wl_client *c, struct wl_resource *r) { (void)c; reconfigure(r); }
static void toplevel_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o)
{ (void)c; (void)o; reconfigure(r); }
static void nop_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                     uint32_t serial, int32_t x, int32_t y)
{ (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y; }
static void nop_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t s)
{ (void)c; (void)r; (void)seat; (void)s; }
static void nop_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                       uint32_t s, uint32_t e)
{ (void)c; (void)r; (void)seat; (void)s; (void)e; }

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = res_destroy, .set_parent = nop_region, .set_title = nop_str, .set_app_id = nop_str,
    .show_window_menu = nop_menu, .move = nop_move, .resize = nop_resize,
    .set_max_size = nop_i2, .set_min_size = nop_i2,
    .set_maximized = toplevel_reconf, .unset_maximized = toplevel_reconf,
    .set_fullscreen = toplevel_fullscreen, .unset_fullscreen = toplevel_reconf,
    .set_minimized = nop,
};

struct positioner { int w, h, ax, ay, aw, ah, ox, oy; uint32_t anchor, gravity; };

static void pos_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{ (void)c; struct positioner *p = wl_resource_get_user_data(r); p->w = w; p->h = h; }
static void pos_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; struct positioner *p = wl_resource_get_user_data(r); p->ax = x; p->ay = y; p->aw = w; p->ah = h; }
static void pos_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a)
{ (void)c; ((struct positioner *)wl_resource_get_user_data(r))->anchor = a; }
static void pos_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g)
{ (void)c; ((struct positioner *)wl_resource_get_user_data(r))->gravity = g; }
static void pos_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{ (void)c; struct positioner *p = wl_resource_get_user_data(r); p->ox = x; p->oy = y; }
static const struct xdg_positioner_interface positioner_impl = {
    .destroy = res_destroy, .set_size = pos_size, .set_anchor_rect = pos_rect,
    .set_anchor = pos_anchor, .set_gravity = pos_gravity, .set_constraint_adjustment = nop_u1,
    .set_offset = pos_offset, .set_reactive = nop, .set_parent_size = nop_i2,
    .set_parent_configure = nop_u1,
};
static void positioner_gone(struct wl_resource *r) { free(wl_resource_get_user_data(r)); }

/* Edges share numbering between anchor and gravity:
 * 1 top, 2 bottom, 3 left, 4 right, 5 TL, 6 BL, 7 TR, 8 BR. Returns -1, 0, 1. */
static int edge_x(uint32_t e) { return (e == 3 || e == 5 || e == 6) ? -1 : (e == 4 || e == 7 || e == 8); }
static int edge_y(uint32_t e) { return (e == 1 || e == 5 || e == 7) ? -1 : (e == 2 || e == 6 || e == 8); }

static void popup_gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    unparent(s);
    s->popup = NULL;
    s->configured = false;
}
static void popup_reposition(struct wl_client *c, struct wl_resource *r, struct wl_resource *p, uint32_t token)
{
    (void)c; (void)p;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    xdg_popup_send_repositioned(r, token);
    send_configure(s);
}
static const struct xdg_popup_interface popup_impl = {
    .destroy = res_destroy, .grab = nop_move, .reposition = popup_reposition,
};

static void xdg_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (!s || s->toplevel || s->popup) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already has a role");
        return;
    }
    s->toplevel = make(c, &xdg_toplevel_interface, wl_resource_get_version(r), id,
                       &toplevel_impl, s, toplevel_gone);
    if (s->toplevel) wl_list_insert(&H.toplevels, &s->top_link);
}
static void xdg_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                          struct wl_resource *parent, struct wl_resource *pos)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct surface *ps = parent ? wl_resource_get_user_data(parent) : NULL;
    struct positioner *p = wl_resource_get_user_data(pos);
    if (!s || s->toplevel || s->popup || s == ps) {
        wl_resource_post_error(r, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED, "already has a role");
        return;
    }
    s->popup = make(c, &xdg_popup_interface, wl_resource_get_version(r), id, &popup_impl, s, popup_gone);
    if (!s->popup) return;
    s->x = p->ax + p->ox + p->aw * (edge_x(p->anchor) + 1) / 2 + p->w * (edge_x(p->gravity) - 1) / 2;
    s->y = p->ay + p->oy + p->ah * (edge_y(p->anchor) + 1) / 2 + p->h * (edge_y(p->gravity) - 1) / 2;
    s->popup_box[0] = s->x; s->popup_box[1] = s->y;
    s->popup_box[2] = p->w; s->popup_box[3] = p->h;
    set_parent(s, ps);
}
static void xdg_geometry(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->geo[0] = x; s->geo[1] = y; s->geo[2] = w; s->geo[3] = h; }
}
static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = res_destroy, .get_toplevel = xdg_get_toplevel, .get_popup = xdg_get_popup,
    .set_window_geometry = xdg_geometry, .ack_configure = nop_u1,
};
static void xdg_surface_gone(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->xdg = NULL; s->configured = false; }
}
static void wm_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    struct positioner *p = calloc(1, sizeof *p);
    if (!make(c, &xdg_positioner_interface, wl_resource_get_version(r), id,
              &positioner_impl, p, positioner_gone))
        free(p);
}
static void wm_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf)
{
    struct surface *s = wl_resource_get_user_data(surf);
    if (s->xdg) { wl_resource_post_error(r, XDG_WM_BASE_ERROR_ROLE, "already an xdg_surface"); return; }
    s->xdg = make(c, &xdg_surface_interface, wl_resource_get_version(r), id,
                  &xdg_surface_impl, s, xdg_surface_gone);
}
static const struct xdg_wm_base_interface wm_impl = {
    .destroy = res_destroy, .create_positioner = wm_positioner,
    .get_xdg_surface = wm_xdg_surface, .pong = nop_u1,
};

/* Claim to draw the window borders, then don't. */
static void deco_set(struct wl_client *c, struct wl_resource *r, uint32_t mode)
{
    (void)c; (void)mode;
    zxdg_toplevel_decoration_v1_send_configure(r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    reconfigure(r);
}
static void deco_unset(struct wl_client *c, struct wl_resource *r) { deco_set(c, r, 0); }
static const struct zxdg_toplevel_decoration_v1_interface deco_impl = {
    .destroy = res_destroy, .set_mode = deco_set, .unset_mode = deco_unset,
};
static void deco_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *top)
{
    (void)top;
    struct wl_resource *d = make(c, &zxdg_toplevel_decoration_v1_interface,
                                 wl_resource_get_version(r), id, &deco_impl, NULL, NULL);
    if (d) zxdg_toplevel_decoration_v1_send_configure(d, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static const struct zxdg_decoration_manager_v1_interface deco_manager_impl = {
    .destroy = res_destroy, .get_toplevel_decoration = deco_get,
};

/* ---------------------------------------------------------------- seat, output, clipboard */

static const struct wl_keyboard_interface keyboard_impl = { .release = res_destroy };

static void seat_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    int version = wl_resource_get_version(r);
    struct wl_resource *k = make(c, &wl_keyboard_interface, version, id,
                                 &keyboard_impl, NULL, unlink_resource);
    if (!k) return;
    wl_list_insert(&H.keyboards, wl_resource_get_link(k));
    wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, H.keymap_fd, H.keymap_size);
    if (version >= 4) wl_keyboard_send_repeat_info(k, 0, 0);
    if (H.focus && wl_resource_get_client(H.focus->res) == c) {
        struct wl_array none;
        wl_array_init(&none);
        uint32_t serial = wl_display_next_serial(H.dpy);
        wl_keyboard_send_enter(k, serial, H.focus->res, &none);
        wl_keyboard_send_modifiers(k, serial, 0, 0, 0, 0);
    }
}
static void seat_no_capability(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)c; (void)id;
    wl_resource_post_error(r, WL_SEAT_ERROR_MISSING_CAPABILITY, "keyboard only");
}
static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_no_capability, .get_keyboard = seat_keyboard,
    .get_touch = seat_no_capability, .release = res_destroy,
};
static void bind_seat(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = make(c, &wl_seat_interface, version, id, &seat_impl, NULL, NULL);
    if (!r) return;
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= 2) wl_seat_send_name(r, "livebg");
}

static const struct wl_output_interface output_impl = { .release = res_destroy };
static void bind_output(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = make(c, &wl_output_interface, version, id, &output_impl, NULL, NULL);
    if (!r) return;
    wl_output_send_geometry(r, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "livebg", "wallpaper",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        H.cfg.width, H.cfg.height, (int)(H.cfg.fps * 1000));
    if (version >= 2) wl_output_send_scale(r, 1);
    if (version >= 4) wl_output_send_name(r, "LIVEBG-1");
    if (version >= 2) wl_output_send_done(r);
}

/* Toolkits insist on a clipboard; give them one that does nothing. */
static const struct wl_data_source_interface source_impl = {
    .offer = nop_str, .destroy = res_destroy, .set_actions = nop_u1,
};
static void dd_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *a,
                    struct wl_resource *b, struct wl_resource *d, uint32_t s)
{ (void)c; (void)r; (void)a; (void)b; (void)d; (void)s; }
static const struct wl_data_device_interface device_impl = {
    .start_drag = dd_drag, .set_selection = nop_move, .release = res_destroy,
};
static void ddm_source(struct wl_client *c, struct wl_resource *r, uint32_t id)
{ make(c, &wl_data_source_interface, wl_resource_get_version(r), id, &source_impl, NULL, NULL); }
static void ddm_device(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *seat)
{ (void)seat; make(c, &wl_data_device_interface, wl_resource_get_version(r), id, &device_impl, NULL, NULL); }
static const struct wl_data_device_manager_interface ddm_impl = {
    .create_data_source = ddm_source, .get_data_device = ddm_device,
};

struct simple_global { const struct wl_interface *iface; const void *impl; int version; };
static const struct simple_global simple_globals[] = {
    { &wl_compositor_interface, &compositor_impl, 5 },
    { &wl_subcompositor_interface, &subcompositor_impl, 1 },
    { &wl_data_device_manager_interface, &ddm_impl, 3 },
    { &xdg_wm_base_interface, &wm_impl, 3 },
    { &wp_viewporter_interface, &viewporter_impl, 1 },
    { &zxdg_decoration_manager_v1_interface, &deco_manager_impl, 1 },
};
static void bind_simple(struct wl_client *c, void *data, uint32_t version, uint32_t id)
{
    const struct simple_global *g = data;
    make(c, g->iface, version, id, g->impl, NULL, NULL);
}

/* ---------------------------------------------------------------- drawing */

static const char *VERT =
    "#version 330 core\n"
    "uniform vec4 dst, src; out vec2 uv;\n"
    "void main(){ vec2 p=vec2(gl_VertexID&1, gl_VertexID>>1);\n"
    "  uv=src.xy+p*src.zw; gl_Position=vec4((dst.xy+p*dst.zw)*2.0-1.0,0,1); }\n";
static const char *FRAG =
    "#version 330 core\n"
    "in vec2 uv; out vec4 c; uniform sampler2D tex; uniform float opaque;\n"
    "void main(){ c=texture(tex,uv); c.a=max(c.a,opaque); }\n";

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}

static bool init_gl(void)
{
    static const EGLint attribs[] = {
        EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
    };
    eglBindAPI(EGL_OPENGL_API);
    H.ctx = eglCreateContext(H.cfg.egl, H.cfg.config, H.cfg.ctx, attribs);
    if (!H.ctx || !eglMakeCurrent(H.cfg.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, H.ctx)) return false;
    H.image_to_texture = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    GLuint vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    H.prog = glCreateProgram();
    glAttachShader(H.prog, shader(GL_VERTEX_SHADER, VERT));
    glAttachShader(H.prog, shader(GL_FRAGMENT_SHADER, FRAG));
    glLinkProgram(H.prog);
    GLint ok;
    glGetProgramiv(H.prog, GL_LINK_STATUS, &ok);
    glUseProgram(H.prog);
    H.u_dst = glGetUniformLocation(H.prog, "dst");
    H.u_src = glGetUniformLocation(H.prog, "src");
    H.u_opaque = glGetUniformLocation(H.prog, "opaque");
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); /* Wayland alpha is premultiplied */
    return ok && H.image_to_texture;
}

static void surface_size(struct surface *s, double *w, double *h)
{
    if (s->dst[0] > 0) { *w = s->dst[0]; *h = s->dst[1]; }
    else if (s->src[2] > 0) { *w = s->src[2]; *h = s->src[3]; }
    else { *w = (double)s->buf_w / s->scale; *h = (double)s->buf_h / s->scale; }
}

static void draw_tree(struct surface *s, double x, double y, double W, double Ht)
{
    if (!s->has_content) return;
    double w, h, bw = (double)s->buf_w / s->scale, bh = (double)s->buf_h / s->scale;
    surface_size(s, &w, &h);
    glBindTexture(GL_TEXTURE_2D, s->buf ? s->buf->tex : s->shm_tex);
    glUniform4f(H.u_dst, x / W, y / Ht, w / W, h / Ht);
    if (s->src[2] > 0) glUniform4f(H.u_src, s->src[0] / bw, s->src[1] / bh, s->src[2] / bw, s->src[3] / bh);
    else glUniform4f(H.u_src, 0, 0, 1, 1);
    glUniform1f(H.u_opaque, s->opaque ? 1 : 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    struct surface *c;
    wl_list_for_each(c, &s->children, sibling)
        draw_tree(c, x + c->x + (c->popup ? s->geo[0] - c->geo[0] : 0),
                  y + c->y + (c->popup ? s->geo[1] - c->geo[1] : 0), W, Ht);
}

static struct slot *free_slot(void)
{
    struct slot *found = NULL;
    pthread_mutex_lock(&H.lock);
    for (int i = 0; i < MAX_SLOTS && !found; i++)
        if (!H.slots[i].refs && &H.slots[i] != H.latest) found = &H.slots[i];
    pthread_mutex_unlock(&H.lock);
    return found;
}

static void composite(void)
{
    struct surface *s = H.focus;
    if (!s || !s->has_content) return;
    double w, h;
    surface_size(s, &w, &h);
    if (s->geo[2] > 0 && s->geo[3] > 0) { w = s->geo[2]; h = s->geo[3]; }
    int iw = (int)(w + 0.5), ih = (int)(h + 0.5);
    struct slot *t = free_slot();
    if (!t || iw < 1 || ih < 1) return;

    /* Renderers may still be reading what this slot held before. */
    for (int i = 0; i < t->n_reads; i++) {
        glWaitSync(t->reads[i], 0, GL_TIMEOUT_IGNORED);
        glDeleteSync(t->reads[i]);
    }
    t->n_reads = 0;
    if (t->ready) glDeleteSync(t->ready);

    if (t->width != iw || t->height != ih) {
        if (!t->fbo) glGenFramebuffers(1, &t->fbo);
        if (t->tex) glDeleteTextures(1, &t->tex);
        glGenTextures(1, &t->tex);
        glBindTexture(GL_TEXTURE_2D, t->tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, iw, ih);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
        t->width = iw;
        t->height = ih;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glViewport(0, 0, iw, ih);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    draw_tree(s, -s->geo[0], -s->geo[1], iw, ih);
    t->ready = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    H.dirty = false;

    pthread_mutex_lock(&H.lock);
    H.latest = t;
    H.serial++;
    pthread_cond_broadcast(&H.new_frame);
    pthread_mutex_unlock(&H.lock);
}

static int on_tick(int fd, uint32_t mask, void *data)
{
    (void)mask; (void)data;
    uint64_t n;
    if (read(fd, &n, sizeof n) < 0) return 0;
    /* No frame callbacks while covered: programs then stop drawing. */
    if (H.cfg.covered()) return 0;
    if (H.dirty) composite();
    struct surface *s;
    wl_list_for_each(s, &H.surfaces, link) {
        struct wl_resource *cb, *tmp;
        wl_resource_for_each_safe(cb, tmp, &s->callbacks) {
            wl_callback_send_done(cb, now_ms());
            wl_resource_destroy(cb);
        }
    }
    return 0;
}

/* What a monitor is showing. */
struct view { struct slot *cur; uint64_t serial; };

static bool exec_attach(struct livebg_output *o)
{
    return (o->data = calloc(1, sizeof(struct view)));
}

static void release(struct slot *t)
{
    if (!t) return;
    GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    pthread_mutex_lock(&H.lock);
    if (t->n_reads < MAX_READS) { t->reads[t->n_reads++] = done; done = NULL; }
    t->refs--;
    pthread_mutex_unlock(&H.lock);
    if (done) glDeleteSync(done);
}

static bool exec_wait(struct livebg_output *o, double timeout)
{
    struct view *v = o->data;
    struct slot *t = NULL;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long ns = ts.tv_nsec + (long)(timeout * 1e9);
    ts.tv_sec += ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;

    pthread_mutex_lock(&H.lock);
    while (H.serial == v->serial)
        if (pthread_cond_timedwait(&H.new_frame, &H.lock, &ts) == ETIMEDOUT) break;
    if (H.serial != v->serial) {
        t = H.latest;
        t->refs++;
        v->serial = H.serial;
    }
    pthread_mutex_unlock(&H.lock);
    if (!t) return false;
    release(v->cur);
    v->cur = t;
    glWaitSync(t->ready, 0, GL_TIMEOUT_IGNORED);
    return true;
}

static void exec_draw(struct livebg_output *o)
{
    struct slot *t = ((struct view *)o->data)->cur;
    if (t) H.cfg.draw_texture(o, t->tex, (double)t->width / t->height);
}

static void exec_detach(struct livebg_output *o)
{
    release(((struct view *)o->data)->cur);
    free(o->data);
}

/* ---------------------------------------------------------------- processes */

/* Copy of our environment with overrides; "NAME" alone removes NAME. */
static char **make_env(char **set, int n_set)
{
    extern char **environ;
    int n = 0, k = 0;
    while (environ[n]) n++;
    char **env = calloc(n + n_set + 1, sizeof *env);
    for (int i = 0; i < n; i++) {
        bool replaced = false;
        for (int j = 0; j < n_set && !replaced; j++) {
            size_t len = strcspn(set[j], "=");
            replaced = !strncmp(environ[i], set[j], len) && environ[i][len] == '=';
        }
        if (!replaced) env[k++] = environ[i];
    }
    for (int j = 0; j < n_set; j++) if (strchr(set[j], '=')) env[k++] = set[j];
    return env;
}

/* keep: fds the child needs, -1 for none */
static pid_t spawn(char **argv, char **env, const int keep[2], bool quiet)
{
    pid_t parent = getpid(), pid = fork();
    if (pid) return pid;
    setsid();
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != parent) _exit(1);
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    for (int i = 0; i < 2; i++) if (keep[i] >= 0) fcntl(keep[i], F_SETFD, 0);
    int null = quiet ? open("/dev/null", O_WRONLY) : -1;
    if (null >= 0) dup2(null, 2);
    execvpe(argv[0], argv, env);
    static const char msg[] = "livebg: cannot run the program\n";
    if (write(2, msg, sizeof msg - 1) < 0) { }
    _exit(127);
}

static void run_program(void)
{
    char wl[128], x[64], xa[300];
    char *set[16];
    int n = 0;
    snprintf(wl, sizeof wl, "WAYLAND_DISPLAY=%s", H.socket);
    set[n++] = wl;
    if (H.x_display >= 0) {
        snprintf(x, sizeof x, "DISPLAY=:%d", H.x_display);
        snprintf(xa, sizeof xa, "XAUTHORITY=%s", H.xauth_path);
        set[n++] = x;
        set[n++] = xa;
    } else {
        set[n++] = "DISPLAY";
    }
    set[n++] = "WAYLAND_SOCKET";
    set[n++] = "XDG_ACTIVATION_TOKEN";
    set[n++] = "DESKTOP_STARTUP_ID";
    if (!H.cfg.sound) {
        set[n++] = "SDL_AUDIODRIVER=dummy";
        set[n++] = "SDL_AUDIO_DRIVER=dummy";
        set[n++] = "PULSE_SERVER=unix:/nonexistent/livebg-muted";
        set[n++] = "PIPEWIRE_REMOTE=livebg-muted";
        set[n++] = "ALSOFT_DRIVERS=null";
    }
    char **env = make_env(set, n);
    pid_t pid = spawn(H.cfg.argv, env, (int[]){ -1, -1 }, false);
    free(env);
    pthread_mutex_lock(&H.lock);
    H.pid = pid;
    pthread_mutex_unlock(&H.lock);
    vlog("started %s (pid %d) on %s, X display %d", H.cfg.argv[0], pid, H.socket, H.x_display);
}

/* ---------------------------------------------------------------- X11 window manager */

/* Xlib crashes if a call returns after its server went away, so don't return.
 * Nothing else uses this connection. */
static void x_io_error(Display *d, void *data)
{
    (void)d; (void)data;
    pthread_exit(NULL);
}

static void x_fill(Display *d, Window w)
{
    XSizeHints h;
    long supplied;
    int width = H.cfg.width, height = H.cfg.height, x = 0, y = 0;
    /* Fixed-size windows are centred, everything else fills the screen. */
    if (XGetWMNormalHints(d, w, &h, &supplied) && (h.flags & PMinSize) && (h.flags & PMaxSize) &&
        h.min_width == h.max_width && h.min_height == h.max_height && h.min_width > 0) {
        x = (width - h.min_width) / 2;
        y = (height - h.min_height) / 2;
        width = h.min_width;
        height = h.min_height;
    }
    XMoveResizeWindow(d, w, x, y, width, height);
}

static void *wm_main(void *arg)
{
    (void)arg;
    char name[32];
    snprintf(name, sizeof name, ":%d", H.x_display);
    XSetAuthorization("MIT-MAGIC-COOKIE-1", 18, (char *)H.cookie, sizeof H.cookie);
    Display *d = XOpenDisplay(name);
    if (!d) { log_("cannot connect to the private X server"); return NULL; }
    XSetIOErrorExitHandler(d, x_io_error, NULL);
    Window root = DefaultRootWindow(d);
    XSelectInput(d, root, SubstructureRedirectMask | SubstructureNotifyMask);
    XSync(d, False);
    while (!H.stop) {
        XEvent e;
        XNextEvent(d, &e);
        switch (e.type) {
        case MapRequest:
            x_fill(d, e.xmaprequest.window);
            XMapRaised(d, e.xmaprequest.window);
            break;
        case MapNotify:
            if (e.xmap.override_redirect) break;
            atomic_fetch_add(&H.n_x_windows, 1);
            XSetInputFocus(d, e.xmap.window, RevertToPointerRoot, CurrentTime);
            break;
        case UnmapNotify: {
            /* Recount: the event does not say if the window was managed. */
            Window r, p, *kids = NULL;
            unsigned n = 0;
            int mapped = 0;
            if (XQueryTree(d, root, &r, &p, &kids, &n))
                for (unsigned i = 0; i < n; i++) {
                    XWindowAttributes a;
                    if (!XGetWindowAttributes(d, kids[i], &a) || a.override_redirect ||
                        a.map_state != IsViewable) continue;
                    mapped++;
                    XSetInputFocus(d, kids[i], RevertToPointerRoot, CurrentTime);
                }
            if (kids) XFree(kids);
            H.n_x_windows = mapped;
            break;
        }
        case ConfigureRequest:
            x_fill(d, e.xconfigurerequest.window);
            break;
        }
    }
    return NULL; /* the connection dies with its server */
}

static bool write_xauth(void)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (getrandom(H.cookie, sizeof H.cookie, 0) != sizeof H.cookie) return false;
    snprintf(H.xauth_path, sizeof H.xauth_path, "%s/livebg-xauth-XXXXXX", dir ? dir : "/tmp");
    int fd = mkostemp(H.xauth_path, O_CLOEXEC);
    if (fd < 0) { H.xauth_path[0] = 0; return false; }
    /* family "wild", empty address and display number, cookie name, cookie */
    unsigned char rec[64] = { 0xff, 0xff, 0, 0, 0, 0, 0, 18 };
    memcpy(rec + 8, "MIT-MAGIC-COOKIE-1", 18);
    rec[27] = sizeof H.cookie;
    memcpy(rec + 28, H.cookie, sizeof H.cookie);
    bool ok = write(fd, rec, 44) == 44;
    close(fd);
    return ok;
}

static int on_displayfd(int fd, uint32_t mask, void *data)
{
    struct wl_event_source **src = data;
    static char buf[16];
    static size_t len;
    ssize_t n = (mask & WL_EVENT_READABLE) ? read(fd, buf + len, sizeof buf - 1 - len) : 0;
    if (n > 0) {
        len += n;
        if (!strchr(buf, '\n') && len < sizeof buf - 1) return 0;
        H.x_display = atoi(buf);
        H.wm_started = !pthread_create(&H.wm_thread, NULL, wm_main, NULL);
    } else {
        log_("Xwayland did not start, X11 programs will not work");
    }
    wl_event_source_remove(*src);
    close(fd);
    run_program();
    return 0;
}

static bool start_xwayland(void)
{
    static struct wl_event_source *src;
    int sock[2], ready[2];
    if (!write_xauth()) return false;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sock)) return false;
    if (pipe2(ready, O_CLOEXEC)) { close(sock[0]); close(sock[1]); return false; }
    char geo[32], fd[16], wl[32];
    snprintf(geo, sizeof geo, "%dx%d", H.cfg.width, H.cfg.height);
    snprintf(fd, sizeof fd, "%d", ready[1]);
    snprintf(wl, sizeof wl, "WAYLAND_SOCKET=%d", sock[1]);
    char *argv[] = { "Xwayland", "-geometry", geo, "-displayfd", fd, "-auth", H.xauth_path,
                     "-noreset", "-nolisten", "tcp", NULL };
    char *set[] = { wl, "WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY" };
    char **env = make_env(set, 4);
    H.x_client = wl_client_create(H.dpy, sock[0]);
    H.x_pid = spawn(argv, env, (int[]){ sock[1], ready[1] }, true); /* very chatty */
    free(env);
    close(sock[1]);
    close(ready[1]);
    src = wl_event_loop_add_fd(H.loop, ready[0], WL_EVENT_READABLE, on_displayfd, &src);
    return H.x_pid > 0;
}

/* ---------------------------------------------------------------- lifecycle */

static int on_stop(int fd, uint32_t mask, void *data)
{
    (void)fd; (void)mask; (void)data;
    wl_display_terminate(H.dpy);
    return 0;
}

static void *host_main(void *arg)
{
    (void)arg;
    if (!init_gl()) { log_("cannot set up OpenGL for the hosted program"); _exit(1); }
    if (!start_xwayland()) { log_("cannot start Xwayland"); run_program(); }
    wl_display_run(H.dpy);
    wl_display_destroy_clients(H.dpy); /* frees GL objects, so do it here */
    return NULL;
}

static bool exec_start(const struct livebg *lb)
{
    H.cfg = *lb;
    if (!lb->argv[0]) { log_("no program to run"); return false; }
    if (!H.cfg.fps) H.cfg.fps = 60;
    wl_list_init(&H.surfaces);
    wl_list_init(&H.toplevels);
    wl_list_init(&H.keyboards);
    H.dpy = wl_display_create();
    H.loop = wl_display_get_event_loop(H.dpy);
    H.socket = wl_display_add_socket_auto(H.dpy);
    if (!H.socket) { log_("cannot create a Wayland socket"); return false; }

    for (size_t i = 0; i < sizeof simple_globals / sizeof *simple_globals; i++)
        wl_global_create(H.dpy, simple_globals[i].iface, simple_globals[i].version,
                         (void *)&simple_globals[i], bind_simple);
    wl_display_init_shm(H.dpy);
    wl_global_create(H.dpy, &wl_seat_interface, 5, NULL, bind_seat);
    wl_global_create(H.dpy, &wl_output_interface, 4, NULL, bind_output);
    if (query_formats())
        wl_global_create(H.dpy, &zwp_linux_dmabuf_v1_interface, H.have_device ? 4 : 3, NULL, bind_dmabuf);
    else
        log_("no dmabuf support, hosted programs will be slow");

    struct xkb_context *xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *map = xkb ? xkb_keymap_new_from_names(xkb, NULL, 0) : NULL;
    char *text = map ? xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    if (!text) { log_("cannot build a keymap"); return false; }
    H.keymap_size = strlen(text) + 1;
    H.keymap_fd = make_shared_fd("livebg-keymap", text, H.keymap_size);
    free(text);
    xkb_keymap_unref(map);
    xkb_context_unref(xkb);

    long ns = (long)(1e9 / H.cfg.fps);
    struct itimerspec it = { .it_interval = { ns / 1000000000L, ns % 1000000000L } };
    it.it_value = it.it_interval;
    H.tick_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    timerfd_settime(H.tick_fd, 0, &it, NULL);
    wl_event_loop_add_fd(H.loop, H.tick_fd, WL_EVENT_READABLE, on_tick, NULL);
    if (pipe2(H.stop_fd, O_CLOEXEC)) return false;
    wl_event_loop_add_fd(H.loop, H.stop_fd[0], WL_EVENT_READABLE, on_stop, NULL);
    return !pthread_create(&H.thread, NULL, host_main, NULL);
}

static double now_s(void) { return now_ms() / 1000.0; }

static int exec_poll(void)
{
    pthread_mutex_lock(&H.lock);
    pid_t pid = H.pid;
    pthread_mutex_unlock(&H.lock);
    if (!pid) return -1;
    if (pid < 0) return 1;
    if (!H.reaped && waitpid(pid, &H.status, WNOHANG) == pid) {
        H.reaped = true;
        H.reaped_at = now_s();
    }
    /* Launchers exit right after starting the real thing: give it a moment,
     * and carry on for as long as there are windows. */
    if (!H.reaped) return -1;
    if (H.n_wl_windows > 0 || H.n_x_windows > 0) { H.reaped_at = now_s(); return -1; }
    int code = WIFEXITED(H.status) ? WEXITSTATUS(H.status) : 128 + WTERMSIG(H.status);
    return code || now_s() - H.reaped_at > 3 ? code : -1;
}

static void end_process(pid_t pid, bool reaped)
{
    if (pid <= 0) return;
    kill(-pid, SIGTERM); /* the whole session it leads */
    for (int i = 0; i < 100 && !reaped; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid) reaped = true;
        else usleep(20000);
    }
    kill(-pid, SIGKILL);
    if (!reaped) waitpid(pid, NULL, 0);
}

static void exec_stop(void)
{
    /* Programs first, while the compositor can still answer them. */
    end_process(H.pid, H.reaped);
    end_process(H.x_pid, false);
    H.stop = true;
    if (write(H.stop_fd[1], "x", 1) == 1) pthread_join(H.thread, NULL);
    if (H.wm_started) pthread_join(H.wm_thread, NULL);
    if (H.xauth_path[0]) unlink(H.xauth_path);
    wl_display_destroy(H.dpy); /* removes the socket */
}

const struct livebg_plugin livebg_plugin = {
    .api = LIVEBG_API,
    .start = exec_start, .poll = exec_poll, .stop = exec_stop,
    .attach = exec_attach, .wait = exec_wait, .draw = exec_draw, .detach = exec_detach,
};
