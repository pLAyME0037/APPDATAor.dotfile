#include "sidebar.h"

#include <gio/gunixfdlist.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct ExtraState {
    volatile gint refcount;
    AppState *app;
    GCancellable *cancel;
    GDBusConnection *sys_bus;

    GtkWidget *weather_lbl;
    GtkWidget *updates_lbl;
    GtkWidget *idle_btn;
    int idle_fd;
    gboolean idle_busy;
    gboolean weather_busy;
    gboolean updates_busy;
    gboolean upgrade_busy;
};

typedef struct {
    ExtraState *st;
    char *text;
} WeatherRes;

static ExtraState *extra_ref(ExtraState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void extra_unref(gpointer ptr)
{
    ExtraState *st = (ExtraState *)ptr;
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        g_clear_object(&st->cancel);
        g_clear_object(&st->sys_bus);
        g_free(st);
    }
}

static void sanitize_weather_text(char *s)
{
    if (!s || !g_utf8_validate(s, -1, NULL)) {
        if (s) {
            s[0] = '\0';
        }
        return;
    }
    if (strchr(s, '<') != NULL || strstr(s, "Unknown location") != NULL) {
        s[0] = '\0';
        return;
    }

    char *rd = s;
    char *wr = s;
    gboolean prev_space = TRUE;
    while (*rd) {
        unsigned char c = (unsigned char)*rd;
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_space) {
                *wr++ = ' ';
                prev_space = TRUE;
            }
        } else if (c >= 0x20 && c != 0x7F) {
            *wr++ = *rd;
            prev_space = FALSE;
        }
        rd++;
    }
    if (wr > s && wr[-1] == ' ') {
        wr--;
    }
    *wr = '\0';
    if ((size_t)(wr - s) > 72) {
        s[0] = '\0';
    }
}

static void on_weather_task_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    WeatherRes *wr = (WeatherRes *)user_data;
    ExtraState *st = wr->st;
    (void)g_task_propagate_boolean(G_TASK(res), NULL);

    if (g_atomic_int_get(&st->app->alive)) {
        st->weather_busy = FALSE;
        if (wr->text) {
            sanitize_weather_text(wr->text);
        }
        if (wr->text && wr->text[0] != '\0') {
            gtk_label_set_text(GTK_LABEL(st->weather_lbl), wr->text);
        } else {
            gtk_label_set_text(GTK_LABEL(st->weather_lbl), "Weather: N/A");
        }
    }
    g_free(wr->text);
    extra_unref(st);
    g_free(wr);
}

static void weather_task_thread(GTask *task, gpointer src_obj, gpointer task_data, GCancellable *cancel)
{
    (void)src_obj;
    WeatherRes *wr = (WeatherRes *)task_data;
    gsize len = 0;
    wr->text = http_fetch_bytes(wr->st->app, "https://wttr.in/?format=1", 4096u, 8L, cancel, &len, NULL);
    g_task_return_boolean(task, wr->text != NULL);
}

static void trigger_weather_refresh(ExtraState *st)
{
    if (!st || !g_atomic_int_get(&st->app->alive) || st->weather_busy) {
        return;
    }
    st->weather_busy = TRUE;
    WeatherRes *wr = g_new0(WeatherRes, 1);
    wr->st = extra_ref(st);
    GTask *task = g_task_new(NULL, st->cancel, on_weather_task_done, wr);
    g_task_set_task_data(task, wr, NULL);
    g_task_run_in_thread(task, weather_task_thread);
    g_object_unref(task);
}

static void on_weather_refresh_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    trigger_weather_refresh((ExtraState *)d);
}

static int count_nonempty_lines(const char *s)
{
    int lines = 0;
    gboolean in_line = FALSE;
    for (const char *p = s; *p; p++) {
        if (*p == '\n') {
            if (in_line) {
                lines++;
                in_line = FALSE;
            }
        } else if (*p != '\r' && *p != ' ' && *p != '\t') {
            in_line = TRUE;
        }
    }
    if (in_line) {
        lines++;
    }
    return lines;
}

static void on_updates_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    ExtraState *st = (ExtraState *)user_data;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    GError *err = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, &err);
    int rc = -1;
    if (g_subprocess_get_if_exited(proc)) {
        rc = g_subprocess_get_exit_status(proc);
    }
    g_object_unref(proc);

    if (err) {
        gboolean cancelled = g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_error_free(err);
        if (cancelled) {
            g_free(out);
            extra_unref(st);
            return;
        }
    }

    if (!g_atomic_int_get(&st->app->alive)) {
        g_free(out);
        extra_unref(st);
        return;
    }

    st->updates_busy = FALSE;
    char msg[64];
    if (ok && rc == 0 && out) {
        int lines = count_nonempty_lines(out);
        snprintf(msg, sizeof(msg), "󰚰 Updates: %d", lines);
        ui_set_label_class(st->updates_lbl, "tui-warn", "tui-ok", TRUE);
    } else if (ok && rc == 2) {
        snprintf(msg, sizeof(msg), "󰚰 Updates: 0");
        ui_set_label_class(st->updates_lbl, "tui-ok", "tui-warn", TRUE);
    } else {
        snprintf(msg, sizeof(msg), "󰚰 Updates: ?");
        ui_set_label_class(st->updates_lbl, "tui-warn", "tui-ok", TRUE);
    }
    gtk_label_set_text(GTK_LABEL(st->updates_lbl), msg);
    g_free(out);
    extra_unref(st);
}

static void trigger_updates_refresh(ExtraState *st)
{
    if (!st || !g_atomic_int_get(&st->app->alive) || st->updates_busy) {
        return;
    }
    const char *argv[] = {"checkupdates", NULL};
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (!proc) {
        gtk_label_set_text(GTK_LABEL(st->updates_lbl), "󰚰 Updates: N/A");
        ui_set_label_class(st->updates_lbl, "tui-warn", "tui-ok", TRUE);
        return;
    }
    st->updates_busy = TRUE;
    g_subprocess_communicate_utf8_async(proc, NULL, st->cancel, on_updates_done, extra_ref(st));
}

static void on_upgrade_exited(GObject *src, GAsyncResult *res, gpointer user_data)
{
    ExtraState *st = (ExtraState *)user_data;
    GSubprocess *proc = G_SUBPROCESS(src);
    g_subprocess_wait_finish(proc, res, NULL);
    g_object_unref(proc);
    if (g_atomic_int_get(&st->app->alive)) {
        st->upgrade_busy = FALSE;
        trigger_updates_refresh(st);
    }
    extra_unref(st);
}

static void on_upgrade_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    ExtraState *st = (ExtraState *)d;
    if (st->upgrade_busy) {
        return;
    }
    const char *env_term = g_getenv("TERMINAL");
    char *resolved = NULL;
    if (env_term && env_term[0] != '\0') {
        resolved = g_find_program_in_path(env_term);
    }
    if (!resolved) {
        resolved = g_find_program_in_path("kitty");
    }
    if (!resolved) {
        gtk_label_set_text(GTK_LABEL(st->updates_lbl), "󰚰 No terminal found");
        ui_set_label_class(st->updates_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    char *base = g_path_get_basename(resolved);
    GSubprocess *proc = NULL;
    if (strcmp(base, "wezterm") == 0) {
        const char *argv[] = {resolved, "start", "--", "sudo", "pacman", "-Syu", NULL};
        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    } else if (strcmp(base, "gnome-terminal") == 0 || strcmp(base, "kgx") == 0) {
        const char *argv[] = {resolved, "--", "sudo", "pacman", "-Syu", NULL};
        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    } else {
        const char *argv[] = {resolved, "-e", "sudo", "pacman", "-Syu", NULL};
        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    }
    g_free(base);
    g_free(resolved);

    if (proc) {
        st->upgrade_busy = TRUE;
        g_subprocess_wait_async(proc, st->cancel, on_upgrade_exited, extra_ref(st));
    } else {
        gtk_label_set_text(GTK_LABEL(st->updates_lbl), "󰚰 Upgrade launch failed");
        ui_set_label_class(st->updates_lbl, "tui-err", "tui-ok", TRUE);
    }
}

static void on_idle_inhibit_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    ExtraState *st = (ExtraState *)user_data;
    GError *err = NULL;
    GUnixFDList *out_fds = NULL;
    GVariant *reply = g_dbus_connection_call_with_unix_fd_list_finish(
        G_DBUS_CONNECTION(src), &out_fds, res, &err);

    if (g_atomic_int_get(&st->app->alive)) {
        st->idle_busy = FALSE;
        if (reply && out_fds) {
            gint32 idx = 0;
            g_variant_get(reply, "(h)", &idx);
            int fd = g_unix_fd_list_get(out_fds, idx, &err);
            if (fd >= 0) {
                if (st->idle_fd >= 0) {
                    close(st->idle_fd);
                }
                st->idle_fd = fd;
                gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈈 IDLE: ON");
                ui_set_label_class(st->idle_btn, "tui-btn-danger", NULL, TRUE);
            } else {
                gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈉 IDLE: ERR");
                ui_set_label_class(st->idle_btn, "tui-btn-danger", NULL, FALSE);
            }
        } else {
            gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈉 IDLE: ERR");
            ui_set_label_class(st->idle_btn, "tui-btn-danger", NULL, FALSE);
        }
    }
    if (reply) {
        g_variant_unref(reply);
    }
    if (out_fds) {
        g_object_unref(out_fds);
    }
    if (err) {
        g_error_free(err);
    }
    extra_unref(st);
}

static void on_idle_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    ExtraState *st = (ExtraState *)user_data;
    GError *err = NULL;
    GDBusConnection *sys = g_bus_get_finish(res, &err);
    if (!sys) {
        if (g_atomic_int_get(&st->app->alive)) {
            st->idle_busy = FALSE;
            gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈉 IDLE: ERR");
        }
        if (err) {
            g_error_free(err);
        }
        extra_unref(st);
        return;
    }
    if (g_atomic_int_get(&st->app->alive)) {
        if (!st->sys_bus) {
            st->sys_bus = sys;
        } else {
            g_object_unref(sys);
        }
        g_dbus_connection_call_with_unix_fd_list(
            st->sys_bus, "org.freedesktop.login1", "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager", "Inhibit",
            g_variant_new("(ssss)", "idle", "waybar-sidebar", "User toggled idle inhibitor", "block"),
            G_VARIANT_TYPE("(h)"),
            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, st->cancel,
            on_idle_inhibit_done, extra_ref(st));
    } else {
        g_object_unref(sys);
    }
    extra_unref(st);
}

static void on_idle_toggle_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    ExtraState *st = (ExtraState *)d;
    if (st->idle_busy) {
        return;
    }

    if (st->idle_fd >= 0) {
        close(st->idle_fd);
        st->idle_fd = -1;
        gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈉 IDLE: OFF");
        ui_set_label_class(st->idle_btn, "tui-btn-danger", NULL, FALSE);
        return;
    }

    st->idle_busy = TRUE;
    if (st->sys_bus) {
        g_dbus_connection_call_with_unix_fd_list(
            st->sys_bus, "org.freedesktop.login1", "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager", "Inhibit",
            g_variant_new("(ssss)", "idle", "waybar-sidebar", "User toggled idle inhibitor", "block"),
            G_VARIANT_TYPE("(h)"),
            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, st->cancel,
            on_idle_inhibit_done, extra_ref(st));
    } else {
        g_bus_get(G_BUS_TYPE_SYSTEM, st->cancel, on_idle_bus_ready, extra_ref(st));
    }
}

ExtraState *extra_module_create(AppState *app, GtkBox *container)
{
    ExtraState *st = g_new0(ExtraState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->idle_fd = -1;
    st->cancel = g_cancellable_new();

    GtkWidget *extra_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(extra_card, "tui-card");
    gtk_widget_add_css_class(extra_card, "tui-sec-extra");

    GtkWidget *extra_title = gtk_label_new("[ EXTRA ]");
    gtk_widget_add_css_class(extra_title, "tui-card-title");
    gtk_label_set_xalign(GTK_LABEL(extra_title), 0.0f);
    gtk_box_append(GTK_BOX(extra_card), extra_title);

    GtkWidget *w_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->weather_lbl = gtk_label_new("Weather: loading...");
    gtk_widget_add_css_class(st->weather_lbl, "tui-cyan");
    gtk_widget_set_hexpand(st->weather_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->weather_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->weather_lbl), PANGO_ELLIPSIZE_END);
    GtkWidget *w_btn = gtk_button_new_with_label("[↻]");
    gtk_widget_add_css_class(w_btn, "tui-btn");
    g_signal_connect(w_btn, "clicked", G_CALLBACK(on_weather_refresh_clicked), st);
    gtk_box_append(GTK_BOX(w_row), st->weather_lbl);
    gtk_box_append(GTK_BOX(w_row), w_btn);
    gtk_box_append(GTK_BOX(extra_card), w_row);

    GtkWidget *u_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->updates_lbl = gtk_label_new("󰚰 Updates: checking...");
    gtk_widget_add_css_class(st->updates_lbl, "tui-warn");
    gtk_widget_set_hexpand(st->updates_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->updates_lbl), 0.0f);
    GtkWidget *u_btn = gtk_button_new_with_label("[UPGRADE]");
    gtk_widget_add_css_class(u_btn, "tui-btn");
    gtk_widget_add_css_class(u_btn, "tui-btn-warn");
    g_signal_connect(u_btn, "clicked", G_CALLBACK(on_upgrade_clicked), st);
    gtk_box_append(GTK_BOX(u_row), st->updates_lbl);
    gtk_box_append(GTK_BOX(u_row), u_btn);
    gtk_box_append(GTK_BOX(extra_card), u_row);

    st->idle_btn = gtk_button_new_with_label("󰈉 IDLE: OFF");
    gtk_widget_add_css_class(st->idle_btn, "tui-btn");
    g_signal_connect(st->idle_btn, "clicked", G_CALLBACK(on_idle_toggle_clicked), st);
    gtk_box_append(GTK_BOX(extra_card), st->idle_btn);

    gtk_box_append(container, extra_card);

    trigger_weather_refresh(st);
    trigger_updates_refresh(st);
    return st;
}

void extra_module_refresh(ExtraState *st)
{
    trigger_weather_refresh(st);
    trigger_updates_refresh(st);
}

void extra_module_destroy(ExtraState *st)
{
    if (!st) {
        return;
    }
    if (st->idle_fd >= 0) {
        close(st->idle_fd);
        st->idle_fd = -1;
    }
    if (st->cancel) {
        g_cancellable_cancel(st->cancel);
    }
    extra_unref(st);
}
