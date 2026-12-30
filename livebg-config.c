/* Settings window for livebg. It only builds a command line and runs it:
 * livebg itself saves the command once it works, see livebg.conf in the README. */
#include <getopt.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#include <adwaita.h>

enum { FILE_MODE, PROGRAM_MODE, PLUGIN_MODE };
static const char *fits[] = { "cover", "contain", "stretch", NULL };

static struct {
    GtkWindow *win;
    AdwToastOverlay *toasts;
    AdwComboRow *mode, *monitor, *fit;
    AdwEntryRow *what, *size;
    AdwSpinRow *fps;
    AdwSwitchRow *sound, *always, *login;
    GtkWidget *browse;
    char *dir, *livebg, *log, *autostart;
    GSubprocess *proc;
} ui;

static void say(const char *text)
{
    AdwToast *t = adw_toast_new(text);
    adw_toast_set_use_markup(t, FALSE);
    adw_toast_set_timeout(t, 6);
    adw_toast_overlay_add_toast(ui.toasts, t);
}

static void say_error(GError *e)
{
    say(e->message);
    g_error_free(e);
}

static const char *text_of(AdwEntryRow *row) { return gtk_editable_get_text(GTK_EDITABLE(row)); }

static void stop_livebg(void)
{
    char *cmd = g_strdup_printf("pkill -x -U %d livebg", getuid());
    g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL);
    g_free(cmd);
}

static void on_exit_of_livebg(GObject *proc, GAsyncResult *res, gpointer data)
{
    (void)data;
    char *log = NULL;
    g_subprocess_wait_finish(G_SUBPROCESS(proc), res, NULL);
    if (G_SUBPROCESS(proc) == ui.proc) {
        if (!g_subprocess_get_successful(ui.proc)) {
            g_file_get_contents(ui.log, &log, NULL, NULL);
            say(log && *g_strstrip(log) ? log : "livebg stopped unexpectedly");
            g_free(log);
        }
        g_clear_object(&ui.proc);
    }
    g_object_unref(proc);
}

static void new_session(gpointer data) { (void)data; setsid(); }

static void apply(void)
{
    GError *e = NULL;
    char **words = NULL;
    int mode = adw_combo_row_get_selected(ui.mode);
    const char *what = text_of(ui.what), *size = text_of(ui.size);

    if (!*what) { say("Nothing to show yet"); return; }
    if (mode != FILE_MODE && !g_shell_parse_argv(what, NULL, &words, &e)) { say_error(e); return; }

    GStrvBuilder *b = g_strv_builder_new();
    g_strv_builder_add(b, ui.livebg);
    if (adw_combo_row_get_selected(ui.monitor)) {
        GtkStringObject *o = adw_combo_row_get_selected_item(ui.monitor);
        g_strv_builder_add_many(b, "-m", gtk_string_object_get_string(o), NULL);
    }
    if (adw_combo_row_get_selected(ui.fit))
        g_strv_builder_add_many(b, "-f", fits[adw_combo_row_get_selected(ui.fit)], NULL);
    if (adw_spin_row_get_value(ui.fps) > 0) {
        char fps[G_ASCII_DTOSTR_BUF_SIZE];
        g_strv_builder_add_many(b, "-r", g_ascii_dtostr(fps, sizeof fps, adw_spin_row_get_value(ui.fps)), NULL);
    }
    if (*size) g_strv_builder_add_many(b, "-s", size, NULL);
    if (adw_switch_row_get_active(ui.sound)) g_strv_builder_add(b, "-S");
    if (adw_switch_row_get_active(ui.always)) g_strv_builder_add(b, "-a");
    if (mode == FILE_MODE) g_strv_builder_add_many(b, "--", what, NULL);
    else {
        g_strv_builder_add(b, mode == PROGRAM_MODE ? "-x" : "-p");
        if (mode == PROGRAM_MODE) g_strv_builder_add(b, "--");
        g_strv_builder_addv(b, (const char **)words);
    }
    char **argv = g_strv_builder_end(b);
    g_strv_builder_unref(b);
    g_strfreev(words);

    g_clear_object(&ui.proc);
    stop_livebg();
    /* To a file, not a pipe: livebg outlives this window. */
    GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
    g_subprocess_launcher_set_cwd(l, ui.dir);
    unlink(ui.log);
    g_subprocess_launcher_set_stderr_file_path(l, ui.log);
    g_subprocess_launcher_set_child_setup(l, new_session, NULL, NULL);
    ui.proc = g_subprocess_launcher_spawnv(l, (const char *const *)argv, &e);
    if (ui.proc) g_subprocess_wait_async(g_object_ref(ui.proc), NULL, on_exit_of_livebg, NULL);
    else say_error(e);
    g_object_unref(l);
    g_strfreev(argv);
}

static void stop(void)
{
    g_clear_object(&ui.proc);
    stop_livebg();
}

static void on_file(GObject *dialog, GAsyncResult *res, gpointer data)
{
    (void)data;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(dialog), res, NULL);
    if (!f) return;
    char *path = g_file_get_path(f);
    if (path) gtk_editable_set_text(GTK_EDITABLE(ui.what), path);
    g_free(path);
    g_object_unref(f);
}

static void browse(void)
{
    GtkFileDialog *d = gtk_file_dialog_new();
    if (g_path_is_absolute(text_of(ui.what))) {
        GFile *f = g_file_new_for_path(text_of(ui.what));
        gtk_file_dialog_set_initial_file(d, f);
        g_object_unref(f);
    }
    gtk_file_dialog_open(d, ui.win, NULL, on_file, NULL);
    g_object_unref(d);
}

static void on_mode(void)
{
    static const char *titles[] = { "Video or shader file", "Command", "Plugin and its arguments" };
    int mode = adw_combo_row_get_selected(ui.mode);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(ui.what), titles[mode]);
    gtk_widget_set_visible(ui.browse, mode == FILE_MODE);
    gtk_widget_set_visible(GTK_WIDGET(ui.size), mode != FILE_MODE);
    gtk_widget_set_visible(GTK_WIDGET(ui.sound), mode != FILE_MODE);
}

static void on_login(void)
{
    GError *e = NULL;
    if (!adw_switch_row_get_active(ui.login)) { unlink(ui.autostart); return; }
    char *dir = g_path_get_dirname(ui.autostart);
    char *text = g_strdup_printf("[Desktop Entry]\nType=Application\nName=livebg\nExec=\"%s\"\n", ui.livebg);
    g_mkdir_with_parents(dir, 0755);
    if (!g_file_set_contents(ui.autostart, text, -1, &e)) say_error(e);
    g_free(text);
    g_free(dir);
}

static void select_monitor(const char *name)
{
    GtkStringList *list = GTK_STRING_LIST(adw_combo_row_get_model(ui.monitor));
    guint n = g_list_model_get_n_items(G_LIST_MODEL(list)), i = 1;
    while (i < n && strcmp(gtk_string_list_get_string(list, i), name)) i++;
    if (i == n) gtk_string_list_append(list, name); /* not plugged in now */
    adw_combo_row_set_selected(ui.monitor, i);
}

/* The other way around: from livebg.conf to the window. Same options as livebg.c. */
static void load(void)
{
    static const struct option opts[] = {
        { "monitor", 1, 0, 'm' }, { "fit", 1, 0, 'f' }, { "fps", 1, 0, 'r' },
        { "always-play", 0, 0, 'a' }, { "exec", 0, 0, 'x' }, { "plugin", 1, 0, 'p' },
        { "size", 1, 0, 's' }, { "sound", 0, 0, 'S' }, { "verbose", 0, 0, 'v' }, { 0 }
    };
    char *path = g_build_filename(g_get_user_config_dir(), "livebg.conf", NULL), *text = NULL;
    int c, mode = FILE_MODE;
    char *plugin = NULL;
    g_file_get_contents(path, &text, NULL, NULL);
    g_free(path);
    if (!text) return;
    if (g_str_has_suffix(text, "\n")) text[strlen(text) - 1] = 0;
    /* The first line is the directory, which takes the place of argv[0]. */
    char **argv = g_strsplit(text, "\n", -1);
    int argc = g_strv_length(argv);
    g_free(text);
    if (argc < 2) { g_strfreev(argv); return; }
    g_free(ui.dir);
    ui.dir = g_strdup(argv[0]);

    opterr = 0;
    while (mode == FILE_MODE && (c = getopt_long(argc, argv, "m:f:r:s:p:Sxav", opts, NULL)) != -1) {
        switch (c) {
        case 'm': select_monitor(optarg); break;
        case 'f':
            for (int i = 0; fits[i]; i++)
                if (!strcmp(optarg, fits[i])) adw_combo_row_set_selected(ui.fit, i);
            break;
        case 'r': adw_spin_row_set_value(ui.fps, g_ascii_strtod(optarg, NULL)); break;
        case 's': gtk_editable_set_text(GTK_EDITABLE(ui.size), optarg); break;
        case 'S': adw_switch_row_set_active(ui.sound, TRUE); break;
        case 'a': adw_switch_row_set_active(ui.always, TRUE); break;
        case 'x': mode = PROGRAM_MODE; break;
        case 'p': mode = PLUGIN_MODE; plugin = optarg; break;
        }
    }
    if (mode != FILE_MODE && optind < argc && !strcmp(argv[optind], "--")) optind++;
    adw_combo_row_set_selected(ui.mode, mode);

    GString *what = g_string_new(NULL);
    if (mode == FILE_MODE) {
        if (optind < argc) {
            char *full = g_canonicalize_filename(argv[optind], ui.dir);
            g_string_assign(what, full);
            g_free(full);
        }
    } else {
        for (int i = plugin ? optind - 1 : optind; i < argc; i++) {
            const char *word = plugin ? plugin : argv[i];
            plugin = NULL;
            char *q = strpbrk(word, " \t'\"\\$`#") || !*word ? g_shell_quote(word) : g_strdup(word);
            g_string_append_printf(what, "%s%s", what->len ? " " : "", q);
            g_free(q);
        }
    }
    gtk_editable_set_text(GTK_EDITABLE(ui.what), what->str);
    g_string_free(what, TRUE);
    g_strfreev(argv);
}

static GtkStringList *find_monitors(void)
{
    GtkStringList *list = gtk_string_list_new((const char *[]){ "All", NULL });
    char *argv[] = { ui.livebg, "--list", NULL }, *out = NULL;
    if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, &out, NULL, NULL, NULL)) {
        char **lines = g_strsplit(out, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *tab = strchr(lines[i], '\t');
            if (!tab) continue;
            *tab = 0;
            gtk_string_list_append(list, lines[i]);
        }
        g_strfreev(lines);
    }
    g_free(out);
    return list;
}

static AdwPreferencesGroup *add_group(AdwPreferencesPage *page)
{
    GtkWidget *group = adw_preferences_group_new();
    adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(group));
    return ADW_PREFERENCES_GROUP(group);
}

static void *add(AdwPreferencesGroup *group, GtkWidget *row, const char *title, const char *subtitle)
{
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    if (subtitle) adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    adw_preferences_group_add(group, row);
    return row;
}

static AdwComboRow *add_combo(AdwPreferencesGroup *group, const char *title, GtkStringList *items)
{
    AdwComboRow *row = add(group, adw_combo_row_new(), title, NULL);
    adw_combo_row_set_model(row, G_LIST_MODEL(items));
    g_object_unref(items);
    return row;
}

static void activate(GtkApplication *app)
{
    if (ui.win) { gtk_window_present(ui.win); return; }

    AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
    AdwPreferencesGroup *group = add_group(page);
    ui.mode = add_combo(group, "Show", gtk_string_list_new(
        (const char *[]){ "Video or shader", "Program", "Plugin", NULL }));
    ui.what = add(group, adw_entry_row_new(), "", NULL);
    ui.browse = gtk_button_new_from_icon_name("document-open-symbolic");
    gtk_widget_set_tooltip_text(ui.browse, "Choose a file");
    gtk_widget_set_valign(ui.browse, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(ui.browse, "flat");
    adw_entry_row_add_suffix(ui.what, ui.browse);

    group = add_group(page);
    ui.monitor = add_combo(group, "Monitor", find_monitors());
    ui.fit = add_combo(group, "Fit", gtk_string_list_new(
        (const char *[]){ "Cover", "Contain", "Stretch", NULL }));
    ui.fps = add(group, adw_spin_row_new_with_range(0, 1000, 1), "Frame rate limit",
                 "0 for the default. Videos keep their own pace");
    ui.size = add(group, adw_entry_row_new(), "Resolution, e.g. 1920x1080", NULL);
    ui.sound = add(group, adw_switch_row_new(), "Sound", NULL);
    ui.always = add(group, adw_switch_row_new(), "Keep playing while covered", NULL);

    group = add_group(page);
    ui.login = add(group, adw_switch_row_new(), "Start at login", NULL);
    adw_switch_row_set_active(ui.login, g_file_test(ui.autostart, G_FILE_TEST_EXISTS));

    GtkWidget *header = adw_header_bar_new();
    GtkWidget *ok = gtk_button_new_with_label("Apply"), *off = gtk_button_new_with_label("Stop");
    gtk_widget_add_css_class(ok, "suggested-action");
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), off);
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), ok);

    ui.toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
    adw_toast_overlay_set_child(ui.toasts, GTK_WIDGET(page));
    GtkWidget *view = adw_toolbar_view_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), GTK_WIDGET(ui.toasts));

    ui.win = GTK_WINDOW(adw_application_window_new(app));
    gtk_window_set_title(ui.win, "livebg settings");
    gtk_window_set_default_size(ui.win, 520, 640);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(ui.win), view);

    load();
    on_mode();
    g_signal_connect(ui.mode, "notify::selected", G_CALLBACK(on_mode), NULL);
    g_signal_connect(ui.login, "notify::active", G_CALLBACK(on_login), NULL);
    g_signal_connect(ui.browse, "clicked", G_CALLBACK(browse), NULL);
    g_signal_connect(ok, "clicked", G_CALLBACK(apply), NULL);
    g_signal_connect(off, "clicked", G_CALLBACK(stop), NULL);
    gtk_window_present(ui.win);
}

int main(int argc, char **argv)
{
    char *self = g_file_read_link("/proc/self/exe", NULL), *dir = g_path_get_dirname(self);
    ui.livebg = g_build_filename(dir, "livebg", NULL);
    ui.dir = g_strdup(g_get_home_dir());
    ui.log = g_build_filename(g_get_user_runtime_dir(), "livebg.log", NULL);
    ui.autostart = g_build_filename(g_get_user_config_dir(), "autostart", "livebg.desktop", NULL);

    AdwApplication *app = adw_application_new("io.github.rickytrevor.livebg", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    return g_application_run(G_APPLICATION(app), argc, argv);
}
