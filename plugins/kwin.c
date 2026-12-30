/* Keeps livebg above Plasma's own desktop. livebg loads this itself on Plasma. */
#include <stdio.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib/gstdio.h>

#include "../livebg.h"

/* Plasma's own desktop is a desktop-type window too, and KWin raises it over
 * ours when it is clicked. X11 cannot see Wayland windows being restacked, so
 * have KWin itself put us back on top. */
static const char kwin_js[] =
    "function fix() {\n"
    "    let covered = [];\n"
    "    let ours = [];\n"
    "    for (const w of workspace.stackingOrder) {\n"
    "        if (!w.desktopWindow) continue;\n"
    "        if (w.resourceClass == 'livebg') ours.push(w);\n"
    "        else covered = ours.slice();\n"
    "    }\n"
    "    covered.forEach(w => workspace.raiseWindow(w));\n"
    "}\n"
    "function watch(w) {\n"
    "    if (w.desktopWindow) w.stackingOrderChanged.connect(fix);\n"
    "}\n"
    "workspace.stackingOrder.forEach(watch);\n"
    "workspace.windowAdded.connect(w => { watch(w); fix(); });\n"
    "fix();\n";

static struct { GDBusConnection *bus; char *name, *path; } kwin;

static GVariant *kwin_call(const char *method, GVariant *args, GError **e)
{
    return g_dbus_connection_call_sync(kwin.bus, "org.kde.KWin", "/Scripting",
                                       "org.kde.kwin.Scripting", method, args, NULL,
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, e);
}

static void kwin_stop(void)
{
    if (!kwin.name) return;
    GVariant *v = kwin_call("unloadScript", g_variant_new("(s)", kwin.name), NULL);
    if (v) g_variant_unref(v);
    g_unlink(kwin.path);
    g_clear_pointer(&kwin.name, g_free);
    g_clear_pointer(&kwin.path, g_free);
}

static bool kwin_start(const struct livebg *lb)
{
    (void)lb;
    GError *e = NULL;
    GVariant *v = NULL;
    kwin.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
    if (!kwin.bus) goto fail;
    /* One script per process: several livebg may run, one per monitor. */
    kwin.name = g_strdup_printf("livebg-%d", getpid());
    kwin.path = g_strdup_printf("%s/%s.js", g_get_user_runtime_dir(), kwin.name);
    if (!g_file_set_contents(kwin.path, kwin_js, -1, &e)) goto fail;
    v = kwin_call("loadScript", g_variant_new("(ss)", kwin.path, kwin.name), &e);
    if (!v) goto fail;
    g_variant_unref(v);
    v = kwin_call("start", NULL, &e);
    if (!v) goto fail;
    g_variant_unref(v);
    return true;
fail:
    fprintf(stderr, "livebg: clicking the desktop may hide the wallpaper: %s\n", e->message);
    g_error_free(e);
    kwin_stop();
    return false;
}

const struct livebg_plugin livebg_plugin = {
    .api = LIVEBG_API, .start = kwin_start, .stop = kwin_stop,
};
