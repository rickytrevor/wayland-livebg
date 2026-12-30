/*
 * livebg - live wallpapers for GNOME 50+ (Wayland). Plugins draw the picture,
 * see livebg.h; this only puts it behind all windows.
 *
 * Mutter has no layer-shell, so a native Wayland client cannot sit behind
 * other windows. It does still honour _NET_WM_WINDOW_TYPE_DESKTOP for X11
 * clients, so we go through XWayland: one desktop-type window per monitor,
 * with an empty input region so clicks reach the real GNOME background.
 *
 * There is one thread per monitor, because eglSwapBuffers() blocks on each
 * monitor's own refresh rate.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>

#include "livebg.h"
#include <EGL/eglext.h>

#define MAX_OUTPUTS 16
/* A swap slower than this means the compositor stopped sending us frame
 * callbacks, i.e. the wallpaper is completely covered. */
#define HIDDEN_SWAP_S 0.25
#define FAST_SWAPS_TO_SHOW 4

enum fit { FIT_COVER, FIT_CONTAIN, FIT_STRETCH };

struct output {
    struct livebg_output pub; /* must be first */
    char name[64];
    int x, y, w, h;
    Window win;
    EGLSurface surface;
    EGLContext ctx;
    pthread_t thread;
    GLuint prog;
    atomic_bool hidden;
};

static struct {
    Display *x;
    EGLDisplay egl;
    EGLConfig config;
    EGLContext root_ctx;
    XVisualInfo *visual;
    Colormap colormap;

    struct output out[MAX_OUTPUTS];
    int n_out;

    enum fit fit;
    const char *only_monitor;
    bool verbose, always_play;
    double fps;
    atomic_bool all_hidden, shown, broken;
    const struct livebg_plugin *plugin;
} g;

static atomic_bool running = true;
static volatile sig_atomic_t got_signal;

static void on_signal(int s) { (void)s; got_signal = 1; }

/* _exit: other threads may be inside GL, so skip atexit handlers. */
#define die(...) do { fprintf(stderr, "livebg: " __VA_ARGS__); \
                      fputc('\n', stderr); _exit(1); } while (0)
#define vlog(...) do { if (g.verbose) { fprintf(stderr, "livebg: " __VA_ARGS__); \
                       fputc('\n', stderr); } } while (0)

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---------------------------------------------------------------- X11 */

static Atom atom(const char *name) { return XInternAtom(g.x, name, False); }

static void set_atoms(Window w, const char *prop, Atom *v, int n)
{
    XChangeProperty(g.x, w, atom(prop), XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)v, n);
}

static void set_card(Window w, const char *prop, unsigned long v)
{
    XChangeProperty(g.x, w, atom(prop), XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)&v, 1);
}

static void create_window(struct output *o)
{
    XSetWindowAttributes a = {
        .colormap = g.colormap, .background_pixel = 0, .border_pixel = 0,
    };
    o->win = XCreateWindow(g.x, DefaultRootWindow(g.x), o->x, o->y, o->w, o->h, 0,
                           g.visual->depth, InputOutput, g.visual->visual,
                           CWColormap | CWBackPixel | CWBorderPixel, &a);

    XStoreName(g.x, o->win, "livebg");
    XClassHint cls = { "livebg", "livebg" };
    XSetClassHint(g.x, o->win, &cls);

    Atom type = atom("_NET_WM_WINDOW_TYPE_DESKTOP");
    set_atoms(o->win, "_NET_WM_WINDOW_TYPE", &type, 1);
    Atom state[] = { atom("_NET_WM_STATE_BELOW"), atom("_NET_WM_STATE_STICKY"),
                     atom("_NET_WM_STATE_SKIP_TASKBAR"), atom("_NET_WM_STATE_SKIP_PAGER") };
    set_atoms(o->win, "_NET_WM_STATE", state, 4);
    set_card(o->win, "_NET_WM_DESKTOP", 0xFFFFFFFF); /* all workspaces */
    set_card(o->win, "_NET_WM_PID", getpid());

    XSizeHints size = { .flags = USPosition | USSize | PMinSize | PMaxSize,
                        .x = o->x, .y = o->y, .width = o->w, .height = o->h,
                        .min_width = o->w, .max_width = o->w,
                        .min_height = o->h, .max_height = o->h };
    XSetWMNormalHints(g.x, o->win, &size);
    XWMHints hints = { .flags = InputHint, .input = False }; /* never focus */
    XSetWMHints(g.x, o->win, &hints);

    XserverRegion empty = XFixesCreateRegion(g.x, NULL, 0);
    XFixesSetWindowShapeRegion(g.x, o->win, ShapeInput, 0, 0, empty);
    XFixesDestroyRegion(g.x, empty);

    XMapWindow(g.x, o->win);
}

/* Fills out[], returns how many. */
static int find_outputs(struct output *out)
{
    int n = 0, n_out = 0;
    XRRMonitorInfo *m = XRRGetMonitors(g.x, DefaultRootWindow(g.x), True, &n);
    for (int i = 0; i < n && n_out < MAX_OUTPUTS; i++) {
        char *name = XGetAtomName(g.x, m[i].name);
        if (!g.only_monitor || !strcmp(name, g.only_monitor)) {
            struct output *o = &out[n_out++];
            snprintf(o->name, sizeof o->name, "%s", name);
            o->x = m[i].x; o->y = m[i].y; o->w = m[i].width; o->h = m[i].height;
            vlog("monitor %s: %dx%d+%d+%d", o->name, o->w, o->h, o->x, o->y);
        }
        XFree(name);
    }
    if (m) XRRFreeMonitors(m);
    return n_out;
}

static bool layout_changed(void)
{
    static struct output fresh[MAX_OUTPUTS];
    int n = find_outputs(fresh), same = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < g.n_out; j++)
            same += !strcmp(fresh[i].name, g.out[j].name) &&
                    fresh[i].x == g.out[j].x && fresh[i].y == g.out[j].y &&
                    fresh[i].w == g.out[j].w && fresh[i].h == g.out[j].h;
    return n != g.n_out || same != n;
}

/* ---------------------------------------------------------------- plugins */

/* Directory of this program, with a slash. */
static const char *here(void)
{
    static char dir[4096];
    ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
    if (n < 0) die("cannot find my own directory");
    dir[n] = 0;
    strrchr(dir, '/')[1] = 0;
    return dir;
}

/* Finds NAME.so in the build tree or where --install put it. */
static bool find_plugin(char *path, size_t size, const char *name)
{
    static const char *dirs[] = { "plugins", "../lib/livebg" };
    for (int i = 0; i < 2; i++) {
        snprintf(path, size, "%s%s/%s.so", here(), dirs[i], name);
        if (!access(path, R_OK)) return true;
    }
    return false;
}

static const struct livebg_plugin *load_plugin(const char *name)
{
    char path[8192];
    if (strchr(name, '/')) snprintf(path, sizeof path, "%s", name);
    else if (!find_plugin(path, sizeof path, name)) die("no plugin called '%s'", name);
    void *so = dlopen(path, RTLD_NOW);
    if (!so) die("%s", dlerror());
    const struct livebg_plugin *p = dlsym(so, "livebg_plugin");
    if (!p) die("%s is not a livebg plugin", path);
    if (p->api != LIVEBG_API) die("%s was built for another version of livebg", path);
    return p;
}

/* x.EXT goes to EXT.so if there is one, anything else is up to FFmpeg. */
static const char *plugin_for(const char *file)
{
    char path[8192];
    const char *ext = strrchr(file, '.');
    return ext && !strchr(ext, '/') && find_plugin(path, sizeof path, ext + 1) ? ext + 1 : "video";
}

/* ---------------------------------------------------------------- config */

/* The last command that worked: the directory it ran in, then its arguments,
 * one per line. */
static FILE *open_config(const char *name, const char *mode)
{
    char path[4096];
    const char *dir = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (dir && *dir) snprintf(path, sizeof path, "%s/%s", dir, name);
    else snprintf(path, sizeof path, "%s/.config/%s", home ? home : "", name);
    return fopen(path, mode);
}

static void remember(char **argv)
{
    char dir[4096];
    FILE *f = getcwd(dir, sizeof dir) ? open_config("livebg.conf", "w") : NULL;
    if (!f) { fprintf(stderr, "livebg: cannot save livebg.conf: %s\n", strerror(errno)); return; }
    fprintf(f, "%s\n", dir);
    for (int i = 1; argv[i]; i++) fprintf(f, "%s\n", argv[i]);
    fclose(f);
}

static void recall(int *argc, char ***argv)
{
    static char *args[256] = { "livebg" };
    char *line = NULL;
    size_t size = 0;
    int n = 0;
    FILE *f = open_config("livebg.conf", "r");
    if (!f) return;
    while (n < 255 && getline(&line, &size, f) > 0) {
        line[strcspn(line, "\n")] = 0;
        if (n++) args[n - 1] = strdup(line);
        else if (chdir(line)) die("%s: %s", line, strerror(errno));
    }
    free(line);
    fclose(f);
    if (n > 1) { *argc = n; *argv = args; }
}

/* ---------------------------------------------------------------- EGL */

static const EGLint ctx_attribs[] = {
    EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
    EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE
};

static void init_egl(void)
{
    g.egl = eglGetPlatformDisplay(EGL_PLATFORM_X11_KHR, g.x, NULL);
    if (!eglInitialize(g.egl, NULL, NULL)) die("eglInitialize failed");
    eglBindAPI(EGL_OPENGL_API);

    const EGLint want[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
    EGLConfig cfg[128];
    EGLint n = 0;
    eglChooseConfig(g.egl, want, cfg, 128, &n);
    /* Want an opaque 24-bit visual: a 32-bit one would get alpha-blended. */
    for (int i = 0; i < n && !g.visual; i++) {
        EGLint id = 0;
        eglGetConfigAttrib(g.egl, cfg[i], EGL_NATIVE_VISUAL_ID, &id);
        XVisualInfo t = { .visualid = (VisualID)id };
        int c = 0;
        XVisualInfo *vi = XGetVisualInfo(g.x, VisualIDMask, &t, &c);
        if (vi && vi->depth == 24) { g.visual = vi; g.config = cfg[i]; }
        else if (vi) XFree(vi);
    }
    if (!g.visual) die("no usable EGL config");
    g.colormap = XCreateColormap(g.x, DefaultRootWindow(g.x), g.visual->visual, AllocNone);
    g.root_ctx = eglCreateContext(g.egl, g.config, EGL_NO_CONTEXT, ctx_attribs);
    if (!g.root_ctx) die("cannot create an OpenGL 3.3 context");
}

/* ---------------------------------------------------------------- GL */

static const char *VERT =
    "#version 330 core\n"
    "out vec2 uv;\n"
    "void main(){ vec2 p=vec2((gl_VertexID<<1)&2, gl_VertexID&2);\n"
    "  uv=p; gl_Position=vec4(p*2.0-1.0,0,1); }\n";

static const char *FRAG =
    "#version 330 core\n"
    "in vec2 uv; out vec4 c; uniform sampler2D tex; uniform vec2 scale;\n"
    "void main(){ vec2 p=(vec2(uv.x,1.0-uv.y)-0.5)*scale+0.5;\n"
    "  bool inside=all(greaterThanEqual(p,vec2(0)))&&all(lessThanEqual(p,vec2(1)));\n"
    "  c=inside?vec4(texture(tex,p).rgb,1):vec4(0,0,0,1); }\n";

static GLuint build_program(void)
{
    GLuint p = glCreateProgram();
    const char *src[] = { VERT, FRAG };
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(s, 1, &src[i], NULL);
        glCompileShader(s);
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) die("internal shader does not link");
    return p;
}

static void draw_texture(struct livebg_output *pub, GLuint tex, double aspect)
{
    GLuint prog = ((struct output *)pub)->prog;
    double r = ((double)pub->width / pub->height) / aspect; /* >1: monitor is wider */
    float sx = 1, sy = 1;
    if (g.fit == FIT_COVER)   { if (r > 1) sy = 1 / r; else sx = r; }
    if (g.fit == FIT_CONTAIN) { if (r > 1) sx = r; else sy = 1 / r; }

    glUseProgram(prog);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform2f(glGetUniformLocation(prog, "scale"), sx, sy);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void *render_thread(void *arg)
{
    struct output *o = arg;
    const struct livebg_plugin *p = g.plugin;
    eglBindAPI(EGL_OPENGL_API);
    if (!eglMakeCurrent(g.egl, o->surface, o->surface, o->ctx))
        die("eglMakeCurrent failed on %s", o->name);
    eglSwapInterval(g.egl, 1);

    GLuint vao;
    o->prog = build_program();
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, o->w, o->h);
    if (p->attach && !p->attach(&o->pub)) {
        g.broken = true;
        return NULL;
    }

    int fast = 0, frames = 0;
    double last = now(), log_from = last;

    while (running) {
        bool hidden = o->hidden;
        double start = now();
        if (!hidden || g.always_play) o->pub.time += start - last;
        last = start;
        /* While hidden keep swapping the old frame: that is how we notice
         * we have become visible again. */
        if (p->wait && !p->wait(&o->pub, hidden ? 0.05 : 0.5) && !hidden) continue;
        glClear(GL_COLOR_BUFFER_BIT);
        if (p->draw) p->draw(&o->pub);

        double before = now();
        eglSwapBuffers(g.egl, o->surface);
        double after = now();
        frames++;
        g.shown = true;

        if (after - before > HIDDEN_SWAP_S) {
            fast = 0;
            if (!hidden) vlog("%s: covered", o->name);
            o->hidden = true;
        } else if (hidden && ++fast >= FAST_SWAPS_TO_SHOW) {
            vlog("%s: visible", o->name);
            o->hidden = false;
        }
        if (p->fps) { /* the plugin leaves the pace to us */
            double left = (hidden ? 0.05 : 1 / g.fps) - (after - start);
            if (left > 0) usleep(left * 1e6);
        }
        if (g.verbose && after > log_from + 5) {
            vlog("%s: %.1f fps", o->name, frames / (after - log_from));
            frames = 0;
            log_from = after;
        }
    }

    if (p->detach) p->detach(&o->pub);
    eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return NULL;
}

/* ---------------------------------------------------------------- main */

static bool is_hidden(void) { return g.all_hidden; }

/* Losing the desktop is fatal; losing a plugin's own X server is not. */
static int x_io_error(Display *d)
{
    if (d == g.x) _exit(1);
    return 0;
}

static int x_error(Display *d, XErrorEvent *e)
{
    if (d == g.x || g.verbose)
        fprintf(stderr, "livebg: X error %d, request %d\n", e->error_code, e->request_code);
    return 0;
}

/* All in the user's home, so root is not needed. */
#define SH_VARS "bin=$HOME/.local/bin lib=$HOME/.local/lib/livebg " \
                "apps=$HOME/.local/share/applications " \
                "autostart=${XDG_CONFIG_HOME:-$HOME/.config}/autostart\n"

static void install(void)
{
    if (!geteuid()) die("--install is per user now, run it without sudo");
    if (!access("/etc/xdg/autostart/livebg.desktop", F_OK) || !access("/usr/local/bin/livebg", F_OK))
        die("there is an older livebg in /usr/local, first run: sudo /usr/local/bin/livebg --uninstall");
    if (chdir(here())) die("%s: %s", here(), strerror(errno));
    if (system(SH_VARS
               "install -Dt \"$bin\" livebg livebg-config &&"
               " install -Dm644 -t \"$lib\" plugins/*.so && mkdir -p \"$apps\" &&"
               " printf '[Desktop Entry]\\nType=Application\\nName=livebg settings\\n"
               "Comment=Choose the live wallpaper\\nIcon=preferences-desktop-wallpaper\\n"
               "Categories=Settings;\\nExec=\"%s\"\\n' \"$bin/livebg-config\""
               " > \"$apps/io.github.rickytrevor.livebg.desktop\""))
        die("install failed");

    printf("Automatically start livebg at login? [y/N] ");
    fflush(stdout);
    int c = getchar();
    if (system(c == 'y' || c == 'Y' ? SH_VARS
               "mkdir -p \"$autostart\" &&"
               " printf '[Desktop Entry]\\nType=Application\\nName=livebg\\nExec=\"%s\"\\n'"
               " \"$bin/livebg\" > \"$autostart/livebg.desktop\""
               : SH_VARS "rm -f \"$autostart/livebg.desktop\""))
        die("cannot change the autostart entry");

    puts("\nInstalled. To change the wallpaper open \"livebg settings\" from your\n"
         "applications, or run ~/.local/bin/livebg-config");
    FILE *f = open_config("livebg.conf", "r");
    if (!f) {
        puts("Opening it now, as no wallpaper has been chosen yet.");
        if (system(SH_VARS "setsid -f \"$bin/livebg-config\" </dev/null >/dev/null 2>&1"))
            die("cannot start livebg-config");
        return;
    }
    fclose(f);
    fflush(stdout);
    /* $PPID is this process, which is called livebg as well. */
    if (system(SH_VARS
               "for p in $(pgrep -x -U $(id -u) livebg); do [ $p = $PPID ] || kill $p; done\n"
               "setsid -f \"$bin/livebg\" </dev/null >/dev/null 2>&1\n"
               "sleep 2; pgrep -x -U $(id -u) livebg | grep -qvx $PPID"))
        die("livebg did not start, run ~/.local/bin/livebg to see why");
    puts("livebg is now running with your last wallpaper.");
}

static void uninstall(void)
{
    if (!geteuid()) die("--uninstall is per user now, run it without sudo");
    if (system(SH_VARS
               "rm -f \"$bin/livebg\" \"$bin/livebg-config\" \"$autostart/livebg.desktop\""
               " \"$apps/io.github.rickytrevor.livebg.desktop\"; [ ! -d \"$lib\" ] || { cd \"$lib\" &&"
               " rm -f shader.so frag.so glsl.so video.so exec.so kwin.so &&"
               " rmdir --ignore-fail-on-non-empty \"$lib\"; }"))
        die("uninstall failed");
}

static void usage(FILE *f)
{
    fputs("usage: livebg                  the same as last time\n"
          "       livebg [options] VIDEO | SHADER.frag\n"
          "       livebg [options] --exec PROGRAM [ARGS...]\n"
          "       livebg [options] --plugin NAME [ARGS...]\n"
          "  -m, --monitor NAME   only this monitor, e.g. DP-1 (default: all)\n"
          "  -f, --fit MODE       cover (default), contain or stretch\n"
          "  -r, --fps N          frame rate cap: shaders (default 30), programs (60)\n"
          "  -x, --exec           show a running program; must be the last option\n"
          "  -p, --plugin NAME    use this plugin, or ./FILE.so; must be the last option\n"
          "  -s, --size WxH       resolution for the program (default: biggest monitor)\n"
          "  -S, --sound          let the program play sound\n"
          "  -a, --always-play    keep playing while fully covered\n"
          "  -l, --list           list monitors and exit\n"
          "  -i, --install        install to ~/.local and start it\n"
          "  -u, --uninstall      undo --install\n"
          "  -v, --verbose        log what is going on\n"
          "  -h, --help           this text\n", f);
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        { "monitor", 1, 0, 'm' }, { "fit", 1, 0, 'f' }, { "fps", 1, 0, 'r' },
        { "always-play", 0, 0, 'a' }, { "list", 0, 0, 'l' }, { "install", 0, 0, 'i' },
        { "uninstall", 0, 0, 'u' },
        { "exec", 0, 0, 'x' }, { "plugin", 1, 0, 'p' }, { "size", 1, 0, 's' }, { "sound", 0, 0, 'S' },
        { "verbose", 0, 0, 'v' }, { "help", 0, 0, 'h' }, { 0 }
    };
    bool list = false, sound = false;
    const char *plugin = NULL;
    int c, width = 0, height = 0;
    if (argc == 1) recall(&argc, &argv);
    while (!plugin && (c = getopt_long(argc, argv, "m:f:r:s:p:Sxaliuvh", opts, NULL)) != -1) {
        switch (c) {
        case 'm': g.only_monitor = optarg; break;
        case 'f':
            if (!strcmp(optarg, "cover")) g.fit = FIT_COVER;
            else if (!strcmp(optarg, "contain")) g.fit = FIT_CONTAIN;
            else if (!strcmp(optarg, "stretch")) g.fit = FIT_STRETCH;
            else die("unknown fit mode '%s'", optarg);
            break;
        case 'r':
            g.fps = atof(optarg);
            if (!(g.fps > 0)) die("--fps must be greater than 0");
            break;
        case 'a': g.always_play = true; break;
        case 'x': plugin = "exec"; break;
        case 'p': plugin = optarg; break;
        case 'S': sound = true; break;
        case 's':
            if (sscanf(optarg, "%dx%d", &width, &height) != 2 || width < 1 || height < 1 ||
                width > 16384 || height > 16384)
                die("--size wants something like 1920x1080");
            break;
        case 'l': list = true; break;
        case 'i': install(); return 0;
        case 'u': uninstall(); return 0;
        case 'v': g.verbose = true; break;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (plugin && optind < argc && !strcmp(argv[optind], "--")) optind++;
    if (!list && !plugin) {
        if (optind != argc - 1) { usage(stderr); return 2; }
        plugin = plugin_for(argv[optind]);
    }

    XInitThreads();
    g.x = XOpenDisplay(NULL);
    if (!g.x) die("cannot open X display (is XWayland available?)");
    g.n_out = find_outputs(g.out);
    if (list) {
        for (int i = 0; i < g.n_out; i++)
            printf("%s\t%dx%d+%d+%d\n", g.out[i].name, g.out[i].w, g.out[i].h,
                   g.out[i].x, g.out[i].y);
        return 0;
    }
    if (!g.n_out && g.only_monitor) die("no monitor called '%s' (try --list)", g.only_monitor);
    if (!g.n_out) die("no monitors found");

    XSetErrorHandler(x_error);
    XSetIOErrorHandler(x_io_error);

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    init_egl();
    if (!width)
        for (int i = 0; i < g.n_out; i++)
            if (g.out[i].w * g.out[i].h > width * height) {
                width = g.out[i].w;
                height = g.out[i].h;
            }
    g.plugin = load_plugin(plugin);
    if (!g.fps) g.fps = g.plugin->fps;
    struct livebg lb = {
        .argv = argv + optind, .width = width, .height = height, .fps = g.fps,
        .sound = sound, .verbose = g.verbose,
        .egl = g.egl, .config = g.config, .ctx = g.root_ctx,
        .covered = is_hidden, .draw_texture = draw_texture,
    };
    if (g.plugin->start && !g.plugin->start(&lb)) return 1;

    int rr_event, rr_error;
    XRRQueryExtension(g.x, &rr_event, &rr_error);
    XRRSelectInput(g.x, DefaultRootWindow(g.x), RRScreenChangeNotifyMask);

    for (int i = 0; i < g.n_out; i++) {
        struct output *o = &g.out[i];
        o->pub.width = o->w;
        o->pub.height = o->h;
        create_window(o);
        o->surface = eglCreatePlatformWindowSurface(g.egl, g.config, &o->win, NULL);
        o->ctx = eglCreateContext(g.egl, g.config, g.root_ctx, ctx_attribs);
        if (!o->surface || !o->ctx) die("EGL setup failed on %s", o->name);
    }
    XFlush(g.x);

    /* Plasma's own desktop would cover us when clicked. */
    const struct livebg_plugin *kwin = NULL;
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (desktop && strstr(desktop, "KDE")) {
        kwin = load_plugin("kwin");
        if (!kwin->start(&lb)) kwin = NULL;
    }

    for (int i = 0; i < g.n_out; i++)
        pthread_create(&g.out[i].thread, NULL, render_thread, &g.out[i]);

    bool paused = false, saved = false;
    int status = -1;
    double restart_at = 0;
    while (!got_signal && status < 0) {
        struct pollfd p = { ConnectionNumber(g.x), POLLIN, 0 };
        poll(&p, 1, 50);
        while (XPending(g.x)) {
            XEvent e;
            XNextEvent(g.x, &e);
            if (e.type == rr_event + RRScreenChangeNotify) {
                XRRUpdateConfiguration(&e);
                restart_at = now() + 1; /* debounce hotplug storms */
            }
        }
        if (restart_at && now() > restart_at) {
            restart_at = 0;
            if (!layout_changed()) continue;
            /* Rebuilding everything in place is a lot of code for a rare
             * event; starting over is one line. */
            vlog("monitor layout changed, restarting");
            if (g.plugin->stop) g.plugin->stop();
            if (kwin) kwin->stop();
            execv("/proc/self/exe", argv);
            die("re-exec failed: %s", strerror(errno));
        }
        bool all_hidden = !g.always_play;
        for (int i = 0; i < g.n_out; i++) all_hidden &= g.out[i].hidden;
        g.all_hidden = all_hidden;
        if (all_hidden != paused) {
            paused = all_hidden;
            vlog("%s", paused ? "paused" : "playing");
        }
        if (g.shown && !saved) {
            saved = true;
            remember(argv);
        }
        if (g.plugin->poll) status = g.plugin->poll();
        if (g.broken) status = 1;
    }

    if (kwin) kwin->stop();
    running = false;
    for (int i = 0; i < g.n_out; i++) pthread_join(g.out[i].thread, NULL);
    if (g.plugin->stop) g.plugin->stop();
    return got_signal ? 0 : status; /* the X server and kernel clean up the rest */
}
