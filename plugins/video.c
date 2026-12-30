/* Loops a video, using FFmpeg's libraries. It is decoded once for all monitors.
 *
 * Best case the GPU decodes (VAAPI) and we import its surfaces as they are, so
 * frames never touch the CPU. Otherwise CUDA, or else the CPU, decodes and we
 * upload. Either way the decoder thread turns each frame into an RGB texture. */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../livebg.h"
#include <EGL/eglext.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

#include <drm_fourcc.h>

/* A texture being shown can't be written to: one per monitor, plus a few. */
#define MAX_SLOTS 20
#define MIN_SLOTS 4
/* Decoder surfaces we may hold on to; at 4K each takes 12 MB of video memory. */
#define MAX_HELD 8

struct slot {
    GLuint tex, fbo;
    GLsync fence;
    int w, h, refs;
    bool deep;
    double aspect;
    AVFrame *source;    /* keeps the decoder off a surface the GPU may be reading */
};

static struct livebg lb;
static atomic_bool quit, failed;
static pthread_t thread;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t new_frame = PTHREAD_COND_INITIALIZER;
static struct slot slots[MAX_SLOTS], *latest;
static uint64_t serial;

/* Decoder thread only, once it runs. */
static AVFormatContext *file;
static AVCodecContext *codec;
static AVStream *stream;
static AVBufferRef *device;
static enum AVPixelFormat hw_format;
static bool no_import, reported;
static struct SwsContext *sws;
static GLuint prog, planes[2];
static void (*image_to_texture)(GLenum, void *);

static bool fail(const char *why)
{
    fprintf(stderr, "livebg: video: %s\n", why);
    return false;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---------------------------------------------------------------- decoder */

static int interrupted(void *data) { (void)data; return quit; }

static enum AVPixelFormat pick_format(AVCodecContext *c, const enum AVPixelFormat *f)
{
    (void)c;
    for (int i = 0; f[i] != AV_PIX_FMT_NONE; i++)
        if (f[i] == hw_format) return f[i];
    /* FFmpeg asks again without the GPU's format when the GPU can't do it. */
    for (int i = 0; f[i] != AV_PIX_FMT_NONE; i++)
        if (!(av_pix_fmt_desc_get(f[i])->flags & AV_PIX_FMT_FLAG_HWACCEL)) return f[i];
    return AV_PIX_FMT_NONE;
}

/* The render node OpenGL runs on, so that decoder and renderer can share. */
static const char *render_node(void)
{
    PFNEGLQUERYDISPLAYATTRIBEXTPROC attrib = (void *)eglGetProcAddress("eglQueryDisplayAttribEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC str = (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    EGLAttrib dev = 0;
    if (!attrib || !str || !attrib(lb.egl, EGL_DEVICE_EXT, &dev) || !dev) return NULL;
    return str((EGLDeviceEXT)dev, EGL_DRM_RENDER_NODE_FILE_EXT);
}

/* The decoder for this file that can use the given kind of GPU access. */
static const AVCodec *gpu_decoder(enum AVHWDeviceType type)
{
    const AVCodec *c;
    void *it = NULL;
    while ((c = av_codec_iterate(&it))) {
        if (!av_codec_is_decoder(c) || c->id != stream->codecpar->codec_id) continue;
        const AVCodecHWConfig *h;
        for (int i = 0; (h = avcodec_get_hw_config(c, i)); i++)
            if (h->device_type == type &&
                h->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) {
                hw_format = h->pix_fmt;
                return c;
            }
    }
    return NULL;
}

static bool open_decoder(bool gpu)
{
    static const enum AVHWDeviceType types[] = { AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA };
    const AVCodec *c = NULL;
    avcodec_free_context(&codec);
    av_buffer_unref(&device);
    hw_format = AV_PIX_FMT_NONE;

    for (int i = 0; gpu && !c && i < 2; i++) {
        c = gpu_decoder(types[i]);
        const char *node = types[i] == AV_HWDEVICE_TYPE_VAAPI ? render_node() : NULL;
        if (c && av_hwdevice_ctx_create(&device, types[i], node, NULL, 0) < 0) c = NULL;
    }
    if (!c) {
        hw_format = AV_PIX_FMT_NONE;
        c = avcodec_find_decoder(stream->codecpar->codec_id);
    }
    if (!c) return fail("FFmpeg has no decoder for this video");

    codec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(codec, stream->codecpar);
    codec->pkt_timebase = stream->time_base;
    codec->get_format = pick_format;
    codec->extra_hw_frames = MAX_HELD;
    codec->thread_count = 0;
    if (device) codec->hw_device_ctx = av_buffer_ref(device);
    int e = avcodec_open2(codec, c, NULL);
    return e >= 0 || fail(av_err2str(e));
}

/* ---------------------------------------------------------------- OpenGL */

static const char *VERT =
    "#version 330 core\n"
    "out vec2 uv;\n"
    "void main(){ uv=vec2((gl_VertexID<<1)&2, gl_VertexID&2);\n"
    "  gl_Position=vec4(uv*2.0-1.0,0,1); }\n";

static const char *FRAG =
    "#version 330 core\n"
    "in vec2 uv; out vec4 c; uniform sampler2D luma, chroma;\n"
    "uniform vec4 range; uniform vec2 k;\n" /* y offset, y scale, c offset, c scale; Kr, Kb */
    "void main(){\n"
    "  float y=(texture(luma,uv).r-range.x)*range.y;\n"
    "  vec2 p=(texture(chroma,uv).rg-range.z)*range.w;\n"
    "  float r=y+p.y*2.0*(1.0-k.x), b=y+p.x*2.0*(1.0-k.y);\n"
    "  c=vec4(r,(y-k.x*r-k.y*b)/(1.0-k.x-k.y),b,1); }\n";

static bool init_gl(void)
{
    eglBindAPI(EGL_OPENGL_API);
    if (!eglMakeCurrent(lb.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, lb.ctx))
        return fail("cannot use OpenGL in the decoder thread");
    image_to_texture = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");

    prog = glCreateProgram();
    const char *src[] = { VERT, FRAG };
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, &src[i], NULL);
        glCompileShader(s);
        glAttachShader(prog, s);
        glDeleteShader(s);
    }
    glLinkProgram(prog);
    GLint ok;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) return fail("internal shader does not link");
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "chroma"), 1);

    GLuint vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    return true;
}

static void bind_plane(int i)
{
    if (!planes[i]) glGenTextures(1, &planes[i]);
    glActiveTexture(GL_TEXTURE0 + i);
    glBindTexture(GL_TEXTURE_2D, planes[i]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/* Textures that are the decoder's own memory. */
static bool import_planes(const AVFrame *f, bool deep)
{
    EGLImage image[2] = { EGL_NO_IMAGE, EGL_NO_IMAGE };
    AVFrame *drm = av_frame_alloc();
    drm->format = AV_PIX_FMT_DRM_PRIME;
    bool ok = image_to_texture && av_hwframe_map(drm, f, AV_HWFRAME_MAP_READ) >= 0;
    const AVDRMFrameDescriptor *d = ok ? (void *)drm->data[0] : NULL;
    ok = ok && d->nb_layers == 2;

    for (int i = 0; ok && i < 2; i++) {
        const AVDRMLayerDescriptor *l = &d->layers[i];
        EGLAttrib a[64];
        int n = 0;
#define ADD(k, v) (a[n++] = (k), a[n++] = (EGLAttrib)(v))
        ADD(EGL_WIDTH, i ? (f->width + 1) / 2 : f->width);
        ADD(EGL_HEIGHT, i ? (f->height + 1) / 2 : f->height);
        ADD(EGL_LINUX_DRM_FOURCC_EXT, i ? (deep ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88)
                                        : (deep ? DRM_FORMAT_R16 : DRM_FORMAT_R8));
        for (int p = 0; p < l->nb_planes && p < 3; p++) {
            const AVDRMPlaneDescriptor *pl = &l->planes[p];
            const AVDRMObjectDescriptor *o = &d->objects[pl->object_index];
            /* The attributes of planes 0 to 2 are numbered in a row. */
            ADD(EGL_DMA_BUF_PLANE0_FD_EXT + 3 * p, o->fd);
            ADD(EGL_DMA_BUF_PLANE0_OFFSET_EXT + 3 * p, pl->offset);
            ADD(EGL_DMA_BUF_PLANE0_PITCH_EXT + 3 * p, pl->pitch);
            if (o->format_modifier != DRM_FORMAT_MOD_INVALID) {
                ADD(EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2 * p, o->format_modifier & 0xffffffff);
                ADD(EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2 * p, o->format_modifier >> 32);
            }
        }
#undef ADD
        a[n] = EGL_NONE;
        image[i] = eglCreateImage(lb.egl, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
        ok = image[i] != EGL_NO_IMAGE;
    }
    if (ok) {
        while (glGetError()) {}
        for (int i = 0; i < 2; i++) {
            bind_plane(i);
            image_to_texture(GL_TEXTURE_2D, image[i]);
        }
        ok = !glGetError();
    }
    for (int i = 0; i < 2; i++)
        if (image[i] != EGL_NO_IMAGE) eglDestroyImage(lb.egl, image[i]); /* the texture stays */
    av_frame_free(&drm);
    return ok;
}

static bool is_rgb(const AVFrame *f)
{
    return av_pix_fmt_desc_get(f->format)->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL);
}

static bool upload_planes(const AVFrame *f, bool deep)
{
    enum AVPixelFormat want = deep ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    AVFrame *tmp = NULL;
    if (f->format != want) {
        tmp = av_frame_alloc();
        tmp->format = want;
        tmp->width = f->width;
        tmp->height = f->height;
        /* Only repacks; the shader does colours, so in and out must agree on them.
         * RGB becomes full-range BT.709, see set_colours(). */
        int full = is_rgb(f) || f->color_range == AVCOL_RANGE_JPEG;
        sws = sws_getCachedContext(sws, f->width, f->height, f->format, f->width, f->height,
                                   want, SWS_BILINEAR, NULL, NULL, NULL);
        const int *m = sws_getCoefficients(is_rgb(f) ? SWS_CS_ITU709 : f->colorspace);
        if (!sws || av_frame_get_buffer(tmp, 0) < 0) {
            av_frame_free(&tmp);
            return fail("cannot convert this pixel format");
        }
        sws_setColorspaceDetails(sws, m, full, m, full, 0, 1 << 16, 1 << 16);
        sws_scale(sws, (const uint8_t *const *)f->data, f->linesize, 0, f->height,
                  tmp->data, tmp->linesize);
        f = tmp;
    }
    for (int i = 0; i < 2; i++) {
        bind_plane(i);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[i] / ((i ? 2 : 1) * (deep ? 2 : 1)));
        glTexImage2D(GL_TEXTURE_2D, 0, i ? (deep ? GL_RG16 : GL_RG8) : (deep ? GL_R16 : GL_R8),
                     i ? (f->width + 1) / 2 : f->width, i ? (f->height + 1) / 2 : f->height, 0,
                     i ? GL_RG : GL_RED, deep ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE, f->data[i]);
    }
    av_frame_free(&tmp);
    return true;
}

static void set_colours(const AVFrame *f, bool deep)
{
    double kr = 0.2126, kb = 0.0722;
    bool rgb = is_rgb(f);
    if (rgb) {
        /* upload_planes() chose BT.709 */
    } else if (f->colorspace == AVCOL_SPC_BT2020_NCL || f->colorspace == AVCOL_SPC_BT2020_CL) {
        kr = 0.2627; kb = 0.0593;
    } else if (f->colorspace == AVCOL_SPC_BT470BG || f->colorspace == AVCOL_SPC_SMPTE170M ||
               (f->colorspace != AVCOL_SPC_BT709 && f->height < 720)) {
        kr = 0.299; kb = 0.114;
    }
    /* P010 keeps its 10 bits at the top of 16. */
    double unit = deep ? 256 / 65535.0 : 1 / 255.0, max = deep ? 1023 * 64 / 65535.0 : 1;
    if (rgb || f->color_range == AVCOL_RANGE_JPEG)
        glUniform4f(glGetUniformLocation(prog, "range"), 0, 1 / max, 128 * unit, 1 / max);
    else
        glUniform4f(glGetUniformLocation(prog, "range"),
                    16 * unit, 1 / (219 * unit), 128 * unit, 1 / (224 * unit));
    glUniform2f(glGetUniformLocation(prog, "k"), kr, kb);
}

/* The slot that has been unused for longest: they are taken in turn. */
static struct slot *free_slot(void)
{
    static int count = MIN_SLOTS, last;
    struct slot *s = NULL;
    pthread_mutex_lock(&lock);
    for (int i = 1; i <= count && !s; i++) {
        struct slot *t = &slots[(last + i) % count];
        if (!t->refs && t != latest) s = t;
    }
    if (!s && count < MAX_SLOTS) s = &slots[count++];
    if (s) last = s - slots;
    pthread_mutex_unlock(&lock);
    return s;
}

/* Turns a frame into a texture and hands it to the monitors. */
static bool show(AVFrame *f)
{
    struct slot *s = free_slot();
    if (!s) return true; /* cannot happen; skip the frame */

    enum AVPixelFormat format = f->format;
    if (f->hw_frames_ctx) format = ((AVHWFramesContext *)f->hw_frames_ctx->data)->sw_format;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(format);
    bool deep = desc->comp[0].depth > 8;

    bool imported = f->format == AV_PIX_FMT_VAAPI && !no_import &&
                    (format == AV_PIX_FMT_NV12 || format == AV_PIX_FMT_P010) &&
                    import_planes(f, deep);
    AVFrame *cpu = NULL;
    if (!imported) {
        const AVFrame *src = f;
        if (f->hw_frames_ctx) {
            no_import = true;
            cpu = av_frame_alloc();
            if (av_hwframe_transfer_data(cpu, f, 0) < 0 || av_frame_copy_props(cpu, f) < 0) {
                av_frame_free(&cpu);
                return fail("cannot read frames back from the GPU");
            }
            src = cpu;
        }
        if (!upload_planes(src, deep)) { av_frame_free(&cpu); return false; }
    }
    if (!reported) {
        reported = true;
        const char *name = avcodec_get_name(codec->codec_id);
        if (!f->hw_frames_ctx && device)
            fprintf(stderr, "livebg: video: the GPU driver cannot decode %s (%s), using the CPU\n",
                    name, desc->name);
        else if (lb.verbose)
            fprintf(stderr, "livebg: video: %s %dx%d %s, decoded by the %s\n", name,
                    f->width, f->height, desc->name, !f->hw_frames_ctx ? "CPU" :
                    imported ? "GPU, zero-copy" : "GPU, copied through the CPU");
    }

    if (!s->tex || s->w != f->width || s->h != f->height || s->deep != deep) {
        if (!s->tex) { glGenTextures(1, &s->tex); glGenFramebuffers(1, &s->fbo); }
        s->w = f->width; s->h = f->height; s->deep = deep;
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, deep ? GL_RGB10_A2 : GL_RGBA8, s->w, s->h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s->fbo);
    glViewport(0, 0, s->w, s->h);
    set_colours(f, deep);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (s->fence) glDeleteSync(s->fence);
    s->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();

    av_frame_free(&cpu);
    av_frame_free(&s->source);
    if (imported && s - slots < MAX_HELD) s->source = av_frame_clone(f);
    else if (imported) glFinish();
    AVRational sar = av_guess_sample_aspect_ratio(file, stream, f);
    s->aspect = (double)s->w / s->h * (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1);

    pthread_mutex_lock(&lock);
    latest = s;
    serial++;
    pthread_cond_broadcast(&new_frame);
    pthread_mutex_unlock(&lock);
    return true;
}

/* ---------------------------------------------------------------- playback */

/* Sleeps until the frame is due. The clock runs on across loops, and starts
 * over after a pause or when decoding is too slow to keep up. */
static void pace(const AVFrame *f, bool first)
{
    static double base, due, length;    /* due and length: of the previous frame */
    double pts = f->best_effort_timestamp == AV_NOPTS_VALUE ? NAN
               : f->best_effort_timestamp * av_q2d(stream->time_base);
    double next = base + pts;
    if (first || !(next > due - 1 && next < due + 10)) next = due + length;
    if (next < now() - 0.5) next = now();
    if (pts == pts) base = next - pts;
    due = next;
    AVRational fps = av_guess_frame_rate(file, stream, NULL);
    length = f->duration > 0 ? f->duration * av_q2d(stream->time_base)
           : fps.num > 0 ? 1 / av_q2d(fps) : 0.04;

    double left;
    while (!quit && (left = due - now()) > 0) usleep((left < 0.1 ? left : 0.1) * 1e6);
}

/* Plays the file once. Returns the number of frames shown or an FFmpeg error. */
static int play(void)
{
    AVPacket *pkt = av_packet_alloc();
    AVFrame *f = av_frame_alloc();
    int shown = 0, e = 0;
    bool draining = false;
    while (!quit && e >= 0) {
        e = avcodec_receive_frame(codec, f);
        if (e >= 0) {
            while (lb.covered() && !quit) usleep(50000);
            pace(f, !shown);
            if (!quit && !show(f)) e = AVERROR_EXTERNAL;
            else shown++;
            av_frame_unref(f);
        } else if (e == AVERROR(EAGAIN) && !draining) {
            e = av_read_frame(file, pkt);
            if (e < 0) {            /* the end, or as good as */
                draining = true;
                e = avcodec_send_packet(codec, NULL);
            } else {
                if (pkt->stream_index == stream->index) e = avcodec_send_packet(codec, pkt);
                av_packet_unref(pkt);
                if (e == AVERROR_INVALIDDATA) e = 0; /* skip damage */
            }
        } else if (e == AVERROR_INVALIDDATA) {
            e = 0;
        }
    }
    av_frame_free(&f);
    av_packet_free(&pkt);
    return e < 0 && e != AVERROR_EOF ? e : shown;
}

static bool rewind_file(void)
{
    avcodec_flush_buffers(codec);
    int64_t start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
    return av_seek_frame(file, stream->index, start, AVSEEK_FLAG_BACKWARD) >= 0 ||
           av_seek_frame(file, stream->index, 0, AVSEEK_FLAG_BYTE) >= 0 ||
           fail("cannot go back to the start");
}

static void *decode_thread(void *arg)
{
    (void)arg;
    bool ok = init_gl();
    while (ok && !quit) {
        int n = play();
        if (quit) break;
        if (n <= 0 && !latest && device) {
            /* Some decoders only work with a GPU, and only notice now. */
            ok = open_decoder(false) && rewind_file();
        } else if (n <= 0) {
            ok = fail(n ? av_err2str(n) : "no pictures in this file");
        } else if (n == 1) {
            while (!quit) usleep(50000); /* a still image */
        } else {
            ok = rewind_file();
        }
    }
    if (!ok) failed = true;
    glFinish();
    eglMakeCurrent(lb.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return NULL;
}

static bool video_start(const struct livebg *l)
{
    lb = *l;
    if (!lb.argv[0]) return fail("no video given");
    av_log_set_level(lb.verbose ? AV_LOG_ERROR : AV_LOG_FATAL);
    avformat_network_init();

    file = avformat_alloc_context();
    file->interrupt_callback.callback = interrupted;
    int e = avformat_open_input(&file, lb.argv[0], NULL, NULL);
    if (e >= 0) e = avformat_find_stream_info(file, NULL);
    if (e >= 0) e = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (e == AVERROR_STREAM_NOT_FOUND) return fail("there is no video in this file");
    if (e < 0) return fail(av_err2str(e));
    stream = file->streams[e];
    for (unsigned i = 0; i < file->nb_streams; i++)
        if (file->streams[i] != stream) file->streams[i]->discard = AVDISCARD_ALL;

    if (!open_decoder(true)) return false;
    return !pthread_create(&thread, NULL, decode_thread, NULL) || fail("cannot start a thread");
}

static int video_poll(void) { return failed ? 1 : -1; }

static void video_stop(void)
{
    quit = true;
    pthread_join(thread, NULL);
}

/* ---------------------------------------------------------------- monitors */

/* What a monitor is showing. */
struct view { struct slot *cur; uint64_t serial; };

static bool video_attach(struct livebg_output *o)
{
    return (o->data = calloc(1, sizeof(struct view)));
}

static bool video_wait(struct livebg_output *o, double timeout)
{
    struct view *v = o->data;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long ns = ts.tv_nsec + (long)(timeout * 1e9);
    ts.tv_sec += ns / 1000000000L;
    ts.tv_nsec = ns % 1000000000L;

    pthread_mutex_lock(&lock);
    while (serial == v->serial)
        if (pthread_cond_timedwait(&new_frame, &lock, &ts) == ETIMEDOUT) break;
    bool fresh = serial != v->serial;
    if (fresh) {
        if (v->cur) v->cur->refs--;
        v->cur = latest;
        v->cur->refs++;
        v->serial = serial;
    }
    pthread_mutex_unlock(&lock);
    return fresh;
}

static void video_draw(struct livebg_output *o)
{
    struct slot *s = ((struct view *)o->data)->cur;
    if (!s) return;
    glWaitSync(s->fence, 0, GL_TIMEOUT_IGNORED);
    lb.draw_texture(o, s->tex, s->aspect);
}

static void video_detach(struct livebg_output *o)
{
    struct view *v = o->data;
    pthread_mutex_lock(&lock);
    if (v->cur) v->cur->refs--;
    pthread_mutex_unlock(&lock);
    free(v);
}

const struct livebg_plugin livebg_plugin = {
    .api = LIVEBG_API,
    .start = video_start, .poll = video_poll, .stop = video_stop,
    .attach = video_attach, .wait = video_wait, .draw = video_draw, .detach = video_detach,
};
