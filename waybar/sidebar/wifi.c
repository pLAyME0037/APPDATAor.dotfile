#include "sidebar.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    WIFI_BACKEND_NMCLI = 0,
    WIFI_BACKEND_IWD = 1
} WifiBackend;

typedef struct {
    char ssid[128];
    char bssid[18];
    char security[32];
    int signal;
    gboolean connected;
} WifiNet;

#define WAYBAR_HS_CON_NAME "WaybarHotspot"
#define WAYBAR_HS_UUID     "8b3f4e21-9c74-41d5-a602-776179626172"

struct WifiState {
    volatile gint refcount;
    AppState *app;

    GDBusConnection *sys_bus;
    WifiBackend backend;
    char wlan_iface[64];
    char active_hs_con[128];
    guint wifi_gen;
    gboolean wifi_busy;
    gboolean wifi_want_rescan;
    gboolean wifi_pending_refresh;
    gboolean hotspot_active;
    char pending_ssid[128];
    char pending_bssid[18];
    GCancellable *wifi_cancel;
    GCancellable *bus_cancel;

    GtkWidget *nm_btn;
    GtkWidget *iwd_btn;
    GtkWidget *wifi_iface_lbl;
    GtkWidget *wifi_status_lbl;
    GtkWidget *wifi_list;
    GtkWidget *pw_bar;
    GtkWidget *pw_prompt_lbl;
    GtkWidget *pw_entry;

    GtkWidget *hs_status_lbl;
    GtkWidget *hs_toggle_btn;
    GtkWidget *hs_ssid_entry;
    GtkWidget *hs_pass_entry;
};

static WifiState *wifi_ref(WifiState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void wifi_unref(gpointer ptr)
{
    WifiState *st = (WifiState *)ptr;
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        g_clear_object(&st->wifi_cancel);
        g_clear_object(&st->bus_cancel);
        g_clear_object(&st->sys_bus);
        g_free(st);
    }
}

static void wipe_and_free(char *s)
{
    if (!s) {
        return;
    }
    volatile char *p = (volatile char *)s;
    while (*p) {
        *p++ = '\0';
    }
    g_free(s);
}

static void set_status_text_safe(GtkWidget *lbl, const char *text)
{
    if (!text || text[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(lbl), "");
        return;
    }
    if (g_utf8_validate(text, -1, NULL)) {
        gtk_label_set_text(GTK_LABEL(lbl), text);
        return;
    }
    char *safe = g_utf8_make_valid(text, -1);
    gtk_label_set_text(GTK_LABEL(lbl), safe);
    g_free(safe);
}

static gboolean is_valid_bssid(const char *s)
{
    if (!s) {
        return FALSE;
    }
    for (int i = 0; i < 17; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\0') {
            return FALSE;
        }
        if ((i % 3) == 2) {
            if (c != ':') {
                return FALSE;
            }
        } else {
            if (!isxdigit(c)) {
                return FALSE;
            }
        }
    }
    return s[17] == '\0';
}

static gboolean is_valid_wifi_str(const char *s, size_t min_len, size_t max_len, gboolean allow_leading_dash)
{
    if (!s) {
        return FALSE;
    }
    size_t len = strlen(s);
    if (len < min_len || len > max_len) {
        return FALSE;
    }
    if (!allow_leading_dash && s[0] == '-') {
        return FALSE;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) {
            return FALSE;
        }
    }
    return TRUE;
}

/* Split nmcli -t line honoring '\:' and '\\' escapes */
static int split_nmcli_line(const char *line, char fields[][128], int max_fields)
{
    int f = 0;
    int pos = 0;
    memset(fields[0], 0, 128);

    for (const char *p = line; *p && f < max_fields; p++) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
            if (pos < 127) {
                fields[f][pos++] = *p;
            }
        } else if (*p == ':') {
            fields[f][pos] = '\0';
            f++;
            pos = 0;
            if (f < max_fields) {
                memset(fields[f], 0, 128);
            }
        } else {
            if (pos < 127) {
                fields[f][pos++] = *p;
            }
        }
    }
    if (f < max_fields) {
        fields[f][pos] = '\0';
        f++;
    }
    for (int i = 0; i < f; i++) {
        const char *end = NULL;
        if (!g_utf8_validate(fields[i], -1, &end) && end) {
            fields[i][end - fields[i]] = '\0';
        }
    }
    return f;
}

static void signal_glyph(int sig, char *buf, size_t cap)
{
    if (sig < 0) {
        sig = 0;
    } else if (sig > 100) {
        sig = 100;
    }
    if (sig >= 75) {
        snprintf(buf, cap, "████ %3d%%", sig);
    } else if (sig >= 50) {
        snprintf(buf, cap, "███░ %3d%%", sig);
    } else if (sig >= 25) {
        snprintf(buf, cap, "██░░ %3d%%", sig);
    } else {
        snprintf(buf, cap, "█░░░ %3d%%", sig);
    }
}

static void wifi_refresh_list(WifiState *st, gboolean rescan);

typedef struct {
    WifiState *st;
    guint gen;
    char ssid[128];
    char bssid[18];
} WifiActionCtx;

static void on_wifi_action_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiActionCtx *ctx = (WifiActionCtx *)user_data;
    WifiState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *err_buf = NULL;
    GError *gerr = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, &gerr);
    gboolean success = ok && g_subprocess_get_successful(proc);
    g_object_unref(proc);

    if (gerr) {
        gboolean cancelled = g_error_matches(gerr, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_error_free(gerr);
        if (cancelled) {
            g_free(err_buf);
            wifi_unref(st);
            g_free(ctx);
            return;
        }
    }

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(err_buf);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    if (success) {
        gtk_widget_set_visible(st->pw_bar, FALSE);
        gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
        st->pending_ssid[0] = '\0';
        st->pending_bssid[0] = '\0';
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "OK");
        ui_set_label_class(st->wifi_status_lbl, "tui-ok", "tui-err", TRUE);
    } else {
        if (ctx->ssid[0] != '\0') {
            utf8_copy_valid(st->pending_ssid, sizeof(st->pending_ssid), ctx->ssid);
            utf8_copy_valid(st->pending_bssid, sizeof(st->pending_bssid), ctx->bssid);
            char msg[180];
            snprintf(msg, sizeof(msg), "Auth/Key for [%s]:", st->pending_ssid);
            set_status_text_safe(st->pw_prompt_lbl, msg);
            gtk_widget_set_visible(st->pw_bar, TRUE);
            gtk_widget_grab_focus(st->pw_entry);
        }
        if (err_buf && err_buf[0] != '\0') {
            strip_ansi(err_buf);
            g_strchomp(err_buf);
            set_status_text_safe(st->wifi_status_lbl, err_buf);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Action failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
    }

    g_free(err_buf);
    g_free(ctx);
    wifi_refresh_list(st, FALSE);
    wifi_unref(st);
}

static void run_wifi_async(WifiState *st, const char *const *argv,
                           const char *stdin_secret,
                           const char *prompt_ssid_on_fail, const char *prompt_bssid)
{
    GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;
    if (stdin_secret) {
        flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
    }
    GSubprocess *proc = g_subprocess_newv(argv, flags, NULL);
    if (!proc) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Command launch failed");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    WifiActionCtx *ctx = g_new0(WifiActionCtx, 1);
    ctx->st = wifi_ref(st);
    ctx->gen = st->wifi_gen;
    if (prompt_ssid_on_fail) {
        utf8_copy_valid(ctx->ssid, sizeof(ctx->ssid), prompt_ssid_on_fail);
    }
    if (prompt_bssid) {
        utf8_copy_valid(ctx->bssid, sizeof(ctx->bssid), prompt_bssid);
    }

    gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Working...");
    ui_set_label_class(st->wifi_status_lbl, "tui-warn", "tui-err", TRUE);
    g_subprocess_communicate_utf8_async(proc, stdin_secret, st->wifi_cancel, on_wifi_action_done, ctx);
}

static void on_wifi_row_btn_clicked(GtkButton *btn, gpointer user_data)
{
    WifiState *st = (WifiState *)user_data;
    const char *ssid = (const char *)g_object_get_data(G_OBJECT(btn), "ssid");
    const char *bssid = (const char *)g_object_get_data(G_OBJECT(btn), "bssid");
    const char *sec = (const char *)g_object_get_data(G_OBJECT(btn), "sec");
    gboolean connected = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "conn"));
    if (!ssid || ssid[0] == '\0') {
        return;
    }

    if (connected) {
        if (st->wlan_iface[0] == '\0') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "No wireless interface");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        if (st->backend == WIFI_BACKEND_NMCLI) {
            const char *argv[] = {"nmcli", "device", "disconnect", st->wlan_iface, NULL};
            run_wifi_async(st, argv, NULL, NULL, NULL);
        } else {
            const char *argv[] = {"iwctl", "station", st->wlan_iface, "disconnect", NULL};
            run_wifi_async(st, argv, NULL, NULL, NULL);
        }
        return;
    }

    if (!is_valid_wifi_str(ssid, 1, 32, TRUE)) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Invalid SSID");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    gboolean is_open = (!sec || strcmp(sec, "--") == 0 || strcmp(sec, "open") == 0 || sec[0] == '\0');
    const char *prompt_ssid = NULL;
    const char *prompt_bssid = NULL;
    if (!is_open) {
        prompt_ssid = ssid;
        prompt_bssid = bssid;
    }

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *target = ssid;
        if (ssid[0] == '-') {
            if (bssid && is_valid_bssid(bssid)) {
                target = bssid;
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
                return;
            }
        }
        const char *argv[] = {"nmcli", "device", "wifi", "connect", target, NULL};
        run_wifi_async(st, argv, NULL, prompt_ssid, prompt_bssid);
    } else {
        if (st->wlan_iface[0] == '\0') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "No wireless interface");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        if (ssid[0] == '-') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        const char *argv[] = {"iwctl", "--dont-ask", "station", st->wlan_iface, "connect", ssid, NULL};
        run_wifi_async(st, argv, NULL, prompt_ssid, NULL);
    }
}

static void submit_wifi_passphrase(WifiState *st)
{
    const char *pw = gtk_editable_get_text(GTK_EDITABLE(st->pw_entry));
    if (st->pending_ssid[0] == '\0' || !is_valid_wifi_str(pw, 8, 63, FALSE)) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Key 8-63 chars, cannot start with '-'");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *target = st->pending_ssid;
        if (target[0] == '-') {
            if (is_valid_bssid(st->pending_bssid)) {
                target = st->pending_bssid;
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
                return;
            }
        }
        char *secret_line = g_strdup_printf("%s\n", pw);
        gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
        const char *argv[] = {"nmcli", "--ask", "device", "wifi", "connect", target, NULL};
        run_wifi_async(st, argv, secret_line, NULL, NULL);
        wipe_and_free(secret_line);
    } else {
        if (st->wlan_iface[0] == '\0') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "No wireless interface");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        if (st->pending_ssid[0] == '-') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        char *secret_line = g_strdup_printf("%s\n", pw);
        gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
        const char *argv[] = {"iwctl", "station", st->wlan_iface, "connect", st->pending_ssid, NULL};
        run_wifi_async(st, argv, secret_line, NULL, NULL);
        wipe_and_free(secret_line);
    }
}

static void on_pw_connect_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    submit_wifi_passphrase((WifiState *)user_data);
}

static void on_pw_entry_activate(GtkPasswordEntry *entry, gpointer user_data)
{
    (void)entry;
    submit_wifi_passphrase((WifiState *)user_data);
}

static void on_pw_cancel_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    WifiState *st = (WifiState *)user_data;
    gtk_widget_set_visible(st->pw_bar, FALSE);
    gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
    st->pending_ssid[0] = '\0';
    st->pending_bssid[0] = '\0';
}

typedef struct {
    WifiState *st;
    guint gen;
} WifiPollCtx;

static void populate_wifi_rows(WifiState *st, WifiNet *nets, int count)
{
    GtkWidget *child = gtk_widget_get_first_child(st->wifi_list);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_list_box_remove(GTK_LIST_BOX(st->wifi_list), child);
        child = next;
    }

    if (count == 0) {
        GtkWidget *empty = gtk_label_new("No networks found");
        gtk_widget_add_css_class(empty, "tui-dim");
        gtk_list_box_append(GTK_LIST_BOX(st->wifi_list), empty);
        return;
    }

    for (int i = 0; i < count; i++) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

        char sig_buf[32];
        signal_glyph(nets[i].signal, sig_buf, sizeof(sig_buf));
        GtkWidget *sig_lbl = gtk_label_new(sig_buf);
        if (nets[i].signal >= 65) {
            gtk_widget_add_css_class(sig_lbl, "tui-ok");
        } else if (nets[i].signal >= 35) {
            gtk_widget_add_css_class(sig_lbl, "tui-warn");
        } else {
            gtk_widget_add_css_class(sig_lbl, "tui-err");
        }

        char title[192];
        if (nets[i].connected) {
            snprintf(title, sizeof(title), "* %s [%s]", nets[i].ssid, nets[i].security);
        } else {
            snprintf(title, sizeof(title), "  %s [%s]", nets[i].ssid, nets[i].security);
        }
        GtkWidget *name_lbl = gtk_label_new(NULL);
        set_status_text_safe(name_lbl, title);
        gtk_label_set_xalign(GTK_LABEL(name_lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name_lbl), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(name_lbl, TRUE);
        if (nets[i].connected) {
            gtk_widget_add_css_class(name_lbl, "tui-cyan");
        }

        GtkWidget *act_btn;
        if (nets[i].connected) {
            act_btn = gtk_button_new_with_label("[DISC]");
            gtk_widget_add_css_class(act_btn, "tui-btn-warn");
        } else {
            act_btn = gtk_button_new_with_label("[CONN]");
        }
        gtk_widget_add_css_class(act_btn, "tui-btn");

        g_object_set_data_full(G_OBJECT(act_btn), "ssid", g_strdup(nets[i].ssid), g_free);
        g_object_set_data_full(G_OBJECT(act_btn), "bssid", g_strdup(nets[i].bssid), g_free);
        g_object_set_data_full(G_OBJECT(act_btn), "sec", g_strdup(nets[i].security), g_free);
        int conn_flag = 0;
        if (nets[i].connected) {
            conn_flag = 1;
        }
        g_object_set_data(G_OBJECT(act_btn), "conn", GINT_TO_POINTER(conn_flag));
        g_signal_connect(act_btn, "clicked", G_CALLBACK(on_wifi_row_btn_clicked), st);

        gtk_box_append(GTK_BOX(row), sig_lbl);
        gtk_box_append(GTK_BOX(row), name_lbl);
        gtk_box_append(GTK_BOX(row), act_btn);
        gtk_list_box_append(GTK_LIST_BOX(st->wifi_list), row);
    }
}

static void on_nmcli_wifi_list_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    WifiState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    st->wifi_busy = FALSE;
    if (!ok || !out) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    WifiNet nets[48];
    int count = 0;

    char *cur = out;
    while (cur && *cur && count < 48) {
        char *nl = strchr(cur, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *line = cur;
        if (nl) {
            cur = nl + 1;
        } else {
            cur = NULL;
        }
        if (line[0] == '\0') {
            continue;
        }
        char fields[5][128];
        int nf = split_nmcli_line(line, fields, 5);
        if (nf < 5 || fields[1][0] == '\0') {
            continue;
        }

        gboolean conn = (strcmp(fields[0], "*") == 0);
        long sig_l = strtol(fields[3], NULL, 10);
        if (sig_l < 0) { sig_l = 0; }
        else if (sig_l > 100) { sig_l = 100; }
        int sig = (int)sig_l;
        gboolean dup = FALSE;
        for (int k = 0; k < count; k++) {
            if (strcmp(nets[k].ssid, fields[1]) == 0) {
                if ((conn && !nets[k].connected) || (conn == nets[k].connected && sig > nets[k].signal)) {
                    nets[k].connected = conn;
                    nets[k].signal = sig;
                    utf8_copy_valid(nets[k].bssid, sizeof(nets[k].bssid), fields[2]);
                    if (fields[4][0] != '\0') {
                        utf8_copy_valid(nets[k].security, sizeof(nets[k].security), fields[4]);
                    } else {
                        snprintf(nets[k].security, sizeof(nets[k].security), "open");
                    }
                }
                dup = TRUE;
                break;
            }
        }
        if (dup) {
            continue;
        }

        WifiNet *w = &nets[count++];
        memset(w, 0, sizeof(*w));
        w->connected = conn;
        utf8_copy_valid(w->ssid, sizeof(w->ssid), fields[1]);
        utf8_copy_valid(w->bssid, sizeof(w->bssid), fields[2]);
        w->signal = sig;
        if (fields[4][0] != '\0') {
            utf8_copy_valid(w->security, sizeof(w->security), fields[4]);
        } else {
            snprintf(w->security, sizeof(w->security), "open");
        }
    }
    g_free(out);

    populate_wifi_rows(st, nets, count);
    if (st->wifi_pending_refresh || st->wifi_want_rescan) {
        st->wifi_pending_refresh = FALSE;
        wifi_refresh_list(st, FALSE);
    }
    wifi_unref(st);
    g_free(ctx);
}

static void on_nmcli_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    WifiState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    st->hotspot_active = FALSE;
    st->active_hs_con[0] = '\0';
    char found_iface[64] = {0};
    if (ok && out) {
        char *cur = out;
        while (cur && *cur) {
            char *nl = strchr(cur, '\n');
            if (nl) {
                *nl = '\0';
            }
            char *line = cur;
            if (nl) {
                cur = nl + 1;
            } else {
                cur = NULL;
            }
            char fields[4][128];
            if (split_nmcli_line(line, fields, 4) >= 4) {
                if (strcmp(fields[1], "wifi") == 0 && found_iface[0] == '\0') {
                    utf8_copy_valid(found_iface, sizeof(found_iface), fields[0]);
                }
                if (strcmp(fields[3], WAYBAR_HS_CON_NAME) == 0 || strcmp(fields[3], "Hotspot") == 0) {
                    st->hotspot_active = TRUE;
                    utf8_copy_valid(st->active_hs_con, sizeof(st->active_hs_con), fields[3]);
                }
            }
        }
    }
    g_free(out);
    utf8_copy_valid(st->wlan_iface, sizeof(st->wlan_iface), found_iface);

    if (st->wlan_iface[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), st->wlan_iface);
    } else {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), "no-wlan");
        st->wifi_busy = FALSE;
        st->wifi_want_rescan = FALSE;
        st->wifi_pending_refresh = FALSE;
        populate_wifi_rows(st, NULL, 0);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    if (st->hotspot_active) {
        gtk_label_set_text(GTK_LABEL(st->hs_status_lbl), "AP: [ON]");
        ui_set_label_class(st->hs_status_lbl, "tui-ok", "tui-dim", TRUE);
        gtk_button_set_label(GTK_BUTTON(st->hs_toggle_btn), "[STOP AP]");
    } else {
        gtk_label_set_text(GTK_LABEL(st->hs_status_lbl), "AP: [OFF]");
        ui_set_label_class(st->hs_status_lbl, "tui-dim", "tui-ok", TRUE);
        gtk_button_set_label(GTK_BUTTON(st->hs_toggle_btn), "[START AP]");
    }

    const char *rescan_arg = "no";
    if (st->wifi_want_rescan) {
        rescan_arg = "yes";
        st->wifi_want_rescan = FALSE;
    }
    const char *argv[] = {
        "nmcli", "-t", "-e", "yes", "-f", "IN-USE,SSID,BSSID,SIGNAL,SECURITY",
        "device", "wifi", "list", "--rescan", rescan_arg, NULL
    };
    GSubprocess *lproc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (lproc) {
        g_subprocess_communicate_utf8_async(lproc, NULL, st->wifi_cancel, on_nmcli_wifi_list_done, ctx);
    } else {
        st->wifi_busy = FALSE;
        wifi_unref(st);
        g_free(ctx);
    }
}

static void on_iwd_networks_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    WifiState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    st->wifi_busy = FALSE;
    if (!ok || !out) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    strip_ansi(out);
    WifiNet nets[48];
    int count = 0;

    char *cur = out;
    while (cur && *cur && count < 48) {
        char *nl = strchr(cur, '\n');
        if (nl) {
            *nl = '\0';
        }
        char *line = cur;
        if (nl) {
            cur = nl + 1;
        } else {
            cur = NULL;
        }
        g_strchomp(line);
        if (line[0] == '\0' || strstr(line, "Available networks") || strstr(line, "Network name") || strstr(line, "----")) {
            continue;
        }

        gboolean conn = FALSE;
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '>') {
            conn = TRUE;
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
        }
        if (*p == '\0') {
            continue;
        }

        size_t len = strlen(p);
        while (len > 0 && isspace((unsigned char)p[len - 1])) {
            len--;
        }
        p[len] = '\0';

        size_t sig_end = len;
        size_t sig_start = sig_end;
        while (sig_start > 0 && !isspace((unsigned char)p[sig_start - 1])) {
            sig_start--;
        }
        if (sig_start == 0) {
            continue;
        }

        int stars = 0;
        for (size_t k = sig_start; k < sig_end; k++) {
            if (p[k] == '*') {
                stars++;
            }
        }

        size_t sec_end = sig_start;
        while (sec_end > 0 && isspace((unsigned char)p[sec_end - 1])) {
            sec_end--;
        }
        size_t sec_start = sec_end;
        while (sec_start > 0 && !isspace((unsigned char)p[sec_start - 1])) {
            sec_start--;
        }
        if (sec_start == 0) {
            continue;
        }

        char sec[32];
        size_t sec_len = sec_end - sec_start;
        if (sec_len >= sizeof(sec)) {
            sec_len = sizeof(sec) - 1;
        }
        memcpy(sec, p + sec_start, sec_len);
        sec[sec_len] = '\0';

        size_t ssid_end = sec_start;
        while (ssid_end > 0 && isspace((unsigned char)p[ssid_end - 1])) {
            ssid_end--;
        }
        p[ssid_end] = '\0';
        if (p[0] == '\0') {
            continue;
        }

        WifiNet *w = &nets[count++];
        memset(w, 0, sizeof(*w));
        w->connected = conn;
        utf8_copy_valid(w->ssid, sizeof(w->ssid), p);
        utf8_copy_valid(w->security, sizeof(w->security), sec);
        w->signal = stars * 25;
        if (w->signal == 0) {
            w->signal = 20;
        }
    }
    g_free(out);

    populate_wifi_rows(st, nets, count);
    if (st->wifi_pending_refresh) {
        st->wifi_pending_refresh = FALSE;
        wifi_refresh_list(st, FALSE);
    }
    wifi_unref(st);
    g_free(ctx);
}

static void on_iwd_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    WifiState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    st->hotspot_active = FALSE;
    char found_iface[64] = {0};
    if (ok && out) {
        strip_ansi(out);
        char *cur = out;
        while (cur && *cur) {
            char *nl = strchr(cur, '\n');
            if (nl) {
                *nl = '\0';
            }
            char *l = g_strstrip(cur);
            if (nl) {
                cur = nl + 1;
            } else {
                cur = NULL;
            }
            if (l[0] == '\0' || strstr(l, "Devices") || strstr(l, "Name") || strstr(l, "----")) {
                continue;
            }
            char dev[64] = {0};
            char mac[64] = {0};
            char pow[32] = {0};
            char adapter[32] = {0};
            char mode[32] = {0};
            if (sscanf(l, "%63s %63s %31s %31s %31s", dev, mac, pow, adapter, mode) >= 5) {
                if (found_iface[0] == '\0') {
                    utf8_copy_valid(found_iface, sizeof(found_iface), dev);
                }
                if (strcmp(mode, "ap") == 0) {
                    st->hotspot_active = TRUE;
                }
            }
        }
    }
    g_free(out);
    utf8_copy_valid(st->wlan_iface, sizeof(st->wlan_iface), found_iface);

    if (st->wlan_iface[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), st->wlan_iface);
    } else {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), "no-wlan");
        st->wifi_busy = FALSE;
        st->wifi_want_rescan = FALSE;
        st->wifi_pending_refresh = FALSE;
        populate_wifi_rows(st, NULL, 0);
        wifi_unref(st);
        g_free(ctx);
        return;
    }

    if (st->hotspot_active) {
        gtk_label_set_text(GTK_LABEL(st->hs_status_lbl), "AP: [ON]");
        ui_set_label_class(st->hs_status_lbl, "tui-ok", "tui-dim", TRUE);
        gtk_button_set_label(GTK_BUTTON(st->hs_toggle_btn), "[STOP AP]");
    } else {
        gtk_label_set_text(GTK_LABEL(st->hs_status_lbl), "AP: [OFF]");
        ui_set_label_class(st->hs_status_lbl, "tui-dim", "tui-ok", TRUE);
        gtk_button_set_label(GTK_BUTTON(st->hs_toggle_btn), "[START AP]");
    }

    const char *argv[] = {"iwctl", "station", st->wlan_iface, "get-networks", NULL};
    GSubprocess *nproc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (nproc) {
        g_subprocess_communicate_utf8_async(nproc, NULL, st->wifi_cancel, on_iwd_networks_done, ctx);
    } else {
        st->wifi_busy = FALSE;
        wifi_unref(st);
        g_free(ctx);
    }
}

static void wifi_refresh_list(WifiState *st, gboolean rescan)
{
    if (!st || !g_atomic_int_get(&st->app->alive)) {
        return;
    }
    if (rescan) {
        st->wifi_want_rescan = TRUE;
    }
    if (st->wifi_busy) {
        st->wifi_pending_refresh = TRUE;
        return;
    }
    st->wifi_busy = TRUE;
    WifiPollCtx *ctx = g_new0(WifiPollCtx, 1);
    ctx->st = wifi_ref(st);
    ctx->gen = st->wifi_gen;

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *argv[] = {"nmcli", "-t", "-e", "yes", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device", "status", NULL};
        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (proc) {
            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_nmcli_dev_done, ctx);
        } else {
            st->wifi_busy = FALSE;
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "nmcli launch failed");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            wifi_unref(st);
            g_free(ctx);
        }
    } else {
        st->wifi_want_rescan = FALSE;
        const char *argv[] = {"iwctl", "device", "list", NULL};
        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (proc) {
            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_iwd_dev_done, ctx);
        } else {
            st->wifi_busy = FALSE;
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "iwctl launch failed");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            wifi_unref(st);
            g_free(ctx);
        }
    }
}

static void switch_wifi_backend(WifiState *st, WifiBackend backend)
{
    st->backend = backend;
    st->wifi_gen++;
    st->wifi_busy = FALSE;
    st->wifi_want_rescan = FALSE;
    st->wifi_pending_refresh = FALSE;
    st->wlan_iface[0] = '\0';
    st->active_hs_con[0] = '\0';
    if (st->wifi_cancel) {
        g_cancellable_cancel(st->wifi_cancel);
        g_clear_object(&st->wifi_cancel);
    }
    st->wifi_cancel = g_cancellable_new();
    gtk_widget_set_visible(st->pw_bar, FALSE);
    st->pending_ssid[0] = '\0';
    st->pending_bssid[0] = '\0';
    ui_set_label_class(st->nm_btn, "tui-btn-active", NULL, backend == WIFI_BACKEND_NMCLI);
    ui_set_label_class(st->iwd_btn, "tui-btn-active", NULL, backend == WIFI_BACKEND_IWD);
    wifi_refresh_list(st, FALSE);
}

typedef struct {
    WifiState *st;
    guint gen;
    gboolean start;
    char iface[64];
    char ssid[36];
    char *pass;
    char dev_path[256];
    char con_path[256];
} HsDbusCtx;

static void hs_dbus_ctx_free(HsDbusCtx *ctx)
{
    if (!ctx) {
        return;
    }
    wipe_and_free(ctx->pass);
    wifi_unref(ctx->st);
    g_free(ctx);
}

static GVariant *build_nm_hotspot_variant(const char *iface, const char *ssid, const char *pass)
{
    GVariantBuilder root;
    g_variant_builder_init(&root, G_VARIANT_TYPE("a{sa{sv}}"));

    GVariantBuilder con;
    g_variant_builder_init(&con, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&con, "{sv}", "id", g_variant_new_string(WAYBAR_HS_CON_NAME));
    g_variant_builder_add(&con, "{sv}", "uuid", g_variant_new_string(WAYBAR_HS_UUID));
    g_variant_builder_add(&con, "{sv}", "type", g_variant_new_string("802-11-wireless"));
    g_variant_builder_add(&con, "{sv}", "interface-name", g_variant_new_string(iface));
    g_variant_builder_add(&con, "{sv}", "autoconnect", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&root, "{sa{sv}}", "connection", &con);

    GVariantBuilder wifi;
    g_variant_builder_init(&wifi, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&wifi, "{sv}", "ssid",
                          g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, ssid, strlen(ssid), 1));
    g_variant_builder_add(&wifi, "{sv}", "mode", g_variant_new_string("ap"));
    g_variant_builder_add(&root, "{sa{sv}}", "802-11-wireless", &wifi);

    GVariantBuilder sec;
    g_variant_builder_init(&sec, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&sec, "{sv}", "key-mgmt", g_variant_new_string("wpa-psk"));
    const char *proto[] = {"rsn", NULL};
    const char *cipher[] = {"ccmp", NULL};
    g_variant_builder_add(&sec, "{sv}", "proto", g_variant_new_strv(proto, 1));
    g_variant_builder_add(&sec, "{sv}", "pairwise", g_variant_new_strv(cipher, 1));
    g_variant_builder_add(&sec, "{sv}", "group", g_variant_new_strv(cipher, 1));
    g_variant_builder_add(&sec, "{sv}", "psk", g_variant_new_string(pass));
    g_variant_builder_add(&root, "{sa{sv}}", "802-11-wireless-security", &sec);

    GVariantBuilder ipv4;
    g_variant_builder_init(&ipv4, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&ipv4, "{sv}", "method", g_variant_new_string("shared"));
    g_variant_builder_add(&root, "{sa{sv}}", "ipv4", &ipv4);

    GVariantBuilder ipv6;
    g_variant_builder_init(&ipv6, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&ipv6, "{sv}", "method", g_variant_new_string("ignore"));
    g_variant_builder_add(&root, "{sa{sv}}", "ipv6", &ipv6);

    return g_variant_builder_end(&root);
}

static void on_hs_dbus_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (!cancelled && g_atomic_int_get(&st->app->alive) && ctx->gen == st->wifi_gen) {
        if (reply) {
            if (ctx->start) {
                gtk_editable_set_text(GTK_EDITABLE(st->hs_pass_entry), "");
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "AP Started");
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "OK");
            }
            ui_set_label_class(st->wifi_status_lbl, "tui-ok", "tui-err", TRUE);
        } else {
            if (err && err->message) {
                set_status_text_safe(st->wifi_status_lbl, err->message);
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot action failed");
            }
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        wifi_refresh_list(st, FALSE);
    }
    if (reply) {
        g_variant_unref(reply);
    }
    if (err) {
        g_error_free(err);
    }
    hs_dbus_ctx_free(ctx);
}

static void on_nm_hs_con_updated(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    if (!reply) {
        if (err && err->message) {
            set_status_text_safe(st->wifi_status_lbl, err->message);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot update failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    g_variant_unref(reply);
    g_dbus_connection_call(
        st->sys_bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
        "org.freedesktop.NetworkManager", "ActivateConnection",
        g_variant_new("(ooo)", ctx->con_path, ctx->dev_path, "/"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 10000, st->wifi_cancel,
        on_hs_dbus_done, ctx);
}

static void on_nm_hs_con_lookup(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }

    GVariant *settings = build_nm_hotspot_variant(ctx->iface, ctx->ssid, ctx->pass);
    wipe_and_free(ctx->pass);
    ctx->pass = NULL;

    if (reply) {
        const char *con_path = NULL;
        g_variant_get(reply, "(&o)", &con_path);
        utf8_copy_valid(ctx->con_path, sizeof(ctx->con_path), con_path);
        g_variant_unref(reply);
        g_dbus_connection_call(
            st->sys_bus, "org.freedesktop.NetworkManager", ctx->con_path,
            "org.freedesktop.NetworkManager.Settings.Connection", "Update",
            g_variant_new("(@a{sa{sv}})", settings),
            NULL, G_DBUS_CALL_FLAGS_NONE, 5000, st->wifi_cancel,
            on_nm_hs_con_updated, ctx);
    } else {
        if (err) {
            g_error_free(err);
        }
        g_dbus_connection_call(
            st->sys_bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
            "org.freedesktop.NetworkManager", "AddAndActivateConnection",
            g_variant_new("(@a{sa{sv}}oo)", settings, ctx->dev_path, "/"),
            NULL, G_DBUS_CALL_FLAGS_NONE, 10000, st->wifi_cancel,
            on_hs_dbus_done, ctx);
    }
}

static void on_nm_hs_dev_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    if (!reply) {
        if (err && err->message) {
            set_status_text_safe(st->wifi_status_lbl, err->message);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "NM device lookup failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }

    const char *dev_path = NULL;
    g_variant_get(reply, "(&o)", &dev_path);
    utf8_copy_valid(ctx->dev_path, sizeof(ctx->dev_path), dev_path);
    g_variant_unref(reply);

    g_dbus_connection_call(
        st->sys_bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager/Settings",
        "org.freedesktop.NetworkManager.Settings", "GetConnectionByUuid",
        g_variant_new("(s)", WAYBAR_HS_UUID), G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
        on_nm_hs_con_lookup, ctx);
}

static void on_iwd_ap_mode_set(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    if (!reply) {
        if (err && err->message) {
            set_status_text_safe(st->wifi_status_lbl, err->message);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "IWD AP mode failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    g_variant_unref(reply);

    GVariant *args = g_variant_new("(ss)", ctx->ssid, ctx->pass);
    wipe_and_free(ctx->pass);
    ctx->pass = NULL;
    g_dbus_connection_call(
        st->sys_bus, "net.connman.iwd", ctx->dev_path,
        "net.connman.iwd.AccessPoint", "Start",
        args, NULL, G_DBUS_CALL_FLAGS_NONE, 10000, st->wifi_cancel,
        on_hs_dbus_done, ctx);
}

static void on_iwd_ap_stopped(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    if (!reply) {
        if (err && err->message) {
            set_status_text_safe(st->wifi_status_lbl, err->message);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "IWD AP stop failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    g_variant_unref(reply);

    g_dbus_connection_call(
        st->sys_bus, "net.connman.iwd", ctx->dev_path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "net.connman.iwd.Device", "Mode", g_variant_new_string("station")),
        NULL, G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
        on_hs_dbus_done, ctx);
}

static void on_iwd_ap_objects_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    HsDbusCtx *ctx = (HsDbusCtx *)user_data;
    WifiState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (cancelled || !g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }
    if (!reply) {
        if (err && err->message) {
            set_status_text_safe(st->wifi_status_lbl, err->message);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "IWD query failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        if (err) {
            g_error_free(err);
        }
        hs_dbus_ctx_free(ctx);
        return;
    }

    char cur_mode[32] = {0};
    GVariant *objs = NULL;
    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objs);
    GVariantIter iter;
    const char *obj_path = NULL;
    GVariant *ifaces = NULL;
    g_variant_iter_init(&iter, objs);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *dev = g_variant_lookup_value(ifaces, "net.connman.iwd.Device", G_VARIANT_TYPE("a{sv}"));
        if (dev) {
            const char *name = NULL;
            const char *mode = NULL;
            g_variant_lookup(dev, "Name", "&s", &name);
            g_variant_lookup(dev, "Mode", "&s", &mode);
            if (name && strcmp(name, ctx->iface) == 0) {
                utf8_copy_valid(ctx->dev_path, sizeof(ctx->dev_path), obj_path);
                if (mode) {
                    utf8_copy_valid(cur_mode, sizeof(cur_mode), mode);
                }
            }
            g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
        if (ctx->dev_path[0] != '\0') {
            break;
        }
    }
    g_variant_unref(objs);
    g_variant_unref(reply);

    if (ctx->dev_path[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "IWD device not found");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        hs_dbus_ctx_free(ctx);
        return;
    }

    if (ctx->start) {
        if (strcmp(cur_mode, "ap") != 0) {
            g_dbus_connection_call(
                st->sys_bus, "net.connman.iwd", ctx->dev_path,
                "org.freedesktop.DBus.Properties", "Set",
                g_variant_new("(ssv)", "net.connman.iwd.Device", "Mode", g_variant_new_string("ap")),
                NULL, G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
                on_iwd_ap_mode_set, ctx);
        } else {
            GVariant *args = g_variant_new("(ss)", ctx->ssid, ctx->pass);
            wipe_and_free(ctx->pass);
            ctx->pass = NULL;
            g_dbus_connection_call(
                st->sys_bus, "net.connman.iwd", ctx->dev_path,
                "net.connman.iwd.AccessPoint", "Start",
                args, NULL, G_DBUS_CALL_FLAGS_NONE, 10000, st->wifi_cancel,
                on_hs_dbus_done, ctx);
        }
    } else {
        if (strcmp(cur_mode, "ap") == 0) {
            g_dbus_connection_call(
                st->sys_bus, "net.connman.iwd", ctx->dev_path,
                "net.connman.iwd.AccessPoint", "Stop",
                NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, st->wifi_cancel,
                on_iwd_ap_stopped, ctx);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "OK");
            ui_set_label_class(st->wifi_status_lbl, "tui-ok", "tui-err", TRUE);
            wifi_refresh_list(st, FALSE);
            hs_dbus_ctx_free(ctx);
        }
    }
}

static void on_wifi_sys_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    WifiState *st = (WifiState *)user_data;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_finish(res, &err);
    if (!bus) {
        if (err) {
            g_error_free(err);
        }
        wifi_unref(st);
        return;
    }
    if (g_atomic_int_get(&st->app->alive) && !st->sys_bus) {
        st->sys_bus = bus;
    } else {
        g_object_unref(bus);
    }
    wifi_unref(st);
}

static void on_hotspot_toggle_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    WifiState *st = (WifiState *)d;
    if (st->wlan_iface[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "No wireless interface");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    if (st->hotspot_active && st->backend == WIFI_BACKEND_NMCLI) {
        const char *con_name = WAYBAR_HS_CON_NAME;
        if (st->active_hs_con[0] != '\0') {
            con_name = st->active_hs_con;
        }
        const char *argv[] = {"nmcli", "connection", "down", "id", con_name, NULL};
        run_wifi_async(st, argv, NULL, NULL, NULL);
        return;
    }

    if (!st->sys_bus) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "System D-Bus connecting, retry");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        g_bus_get(G_BUS_TYPE_SYSTEM, st->wifi_cancel, on_wifi_sys_bus_ready, wifi_ref(st));
        g_bus_get(G_BUS_TYPE_SYSTEM, st->bus_cancel, on_wifi_sys_bus_ready, wifi_ref(st));
        return;
    }

    HsDbusCtx *ctx = g_new0(HsDbusCtx, 1);
    ctx->st = wifi_ref(st);
    ctx->gen = st->wifi_gen;
    utf8_copy_valid(ctx->iface, sizeof(ctx->iface), st->wlan_iface);

    if (st->hotspot_active) {
        ctx->start = FALSE;
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Working...");
        ui_set_label_class(st->wifi_status_lbl, "tui-warn", "tui-err", TRUE);
        g_dbus_connection_call(
            st->sys_bus, "net.connman.iwd", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
            on_iwd_ap_objects_ready, ctx);
        return;
    }

    const char *ssid = gtk_editable_get_text(GTK_EDITABLE(st->hs_ssid_entry));
    const char *pass = gtk_editable_get_text(GTK_EDITABLE(st->hs_pass_entry));
    if (!is_valid_wifi_str(ssid, 1, 32, FALSE) || !is_valid_wifi_str(pass, 8, 63, FALSE)) {
        hs_dbus_ctx_free(ctx);
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot SSID 1-32, key 8-63 (no leading '-')");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    ctx->start = TRUE;
    utf8_copy_valid(ctx->ssid, sizeof(ctx->ssid), ssid);
    ctx->pass = g_strdup(pass);
    gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Working...");
    ui_set_label_class(st->wifi_status_lbl, "tui-warn", "tui-err", TRUE);

    if (st->backend == WIFI_BACKEND_NMCLI) {
        g_dbus_connection_call(
            st->sys_bus, "org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
            "org.freedesktop.NetworkManager", "GetDeviceByIpIface",
            g_variant_new("(s)", ctx->iface), G_VARIANT_TYPE("(o)"),
            G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
            on_nm_hs_dev_ready, ctx);
    } else {
        g_dbus_connection_call(
            st->sys_bus, "net.connman.iwd", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 4000, st->wifi_cancel,
            on_iwd_ap_objects_ready, ctx);
    }
}
static void on_backend_nm_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    switch_wifi_backend((WifiState *)d, WIFI_BACKEND_NMCLI);
}

static void on_backend_iwd_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    switch_wifi_backend((WifiState *)d, WIFI_BACKEND_IWD);
}

static void on_wifi_scan_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    WifiState *st = (WifiState *)d;
    if (st->backend == WIFI_BACKEND_IWD && st->wlan_iface[0] != '\0') {
        const char *argv[] = {"iwctl", "station", st->wlan_iface, "scan", NULL};
        run_wifi_async(st, argv, NULL, NULL, NULL);
        return;
    }
    wifi_refresh_list(st, TRUE);
}

static void on_detect_nm_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiState *st = (WifiState *)user_data;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);
    if (g_atomic_int_get(&st->app->alive)) {
        gboolean nm_running = (ok && out && strstr(out, "running") != NULL);
        if (!nm_running && st->backend == WIFI_BACKEND_NMCLI) {
            switch_wifi_backend(st, WIFI_BACKEND_IWD);
        }
    }
    g_free(out);
    wifi_unref(st);
}

WifiState *wifi_module_create(AppState *app, GtkBox *container)
{
    WifiState *st = g_new0(WifiState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->backend = WIFI_BACKEND_NMCLI;
    st->wifi_cancel = g_cancellable_new();
    st->bus_cancel = g_cancellable_new();

    GtkWidget *net_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(net_card, "tui-card");
    gtk_widget_add_css_class(net_card, "tui-sec-wifi");

    GtkWidget *net_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *net_title = gtk_label_new("[ NETWORK | WI-FI ]");
    gtk_widget_add_css_class(net_title, "tui-card-title");
    gtk_widget_set_hexpand(net_title, TRUE);
    gtk_label_set_xalign(GTK_LABEL(net_title), 0.0f);

    st->wifi_iface_lbl = gtk_label_new("wlan");
    gtk_widget_add_css_class(st->wifi_iface_lbl, "tui-teal");
    gtk_box_append(GTK_BOX(net_hdr), net_title);
    gtk_box_append(GTK_BOX(net_hdr), st->wifi_iface_lbl);
    gtk_box_append(GTK_BOX(net_card), net_hdr);

    GtkWidget *ctrl_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    st->nm_btn = gtk_button_new_with_label("[NM]");
    st->iwd_btn = gtk_button_new_with_label("[IWD]");
    GtkWidget *scan_btn = gtk_button_new_with_label("[SCAN]");
    st->wifi_status_lbl = gtk_label_new("READY");
    gtk_widget_set_hexpand(st->wifi_status_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->wifi_status_lbl), 1.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->wifi_status_lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(st->wifi_status_lbl, "tui-dim");

    gtk_widget_add_css_class(st->nm_btn, "tui-btn");
    gtk_widget_add_css_class(st->iwd_btn, "tui-btn");
    gtk_widget_add_css_class(scan_btn, "tui-btn");
    gtk_widget_add_css_class(st->nm_btn, "tui-btn-active");

    g_signal_connect(st->nm_btn, "clicked", G_CALLBACK(on_backend_nm_clicked), st);
    g_signal_connect(st->iwd_btn, "clicked", G_CALLBACK(on_backend_iwd_clicked), st);
    g_signal_connect(scan_btn, "clicked", G_CALLBACK(on_wifi_scan_clicked), st);

    gtk_box_append(GTK_BOX(ctrl_bar), st->nm_btn);
    gtk_box_append(GTK_BOX(ctrl_bar), st->iwd_btn);
    gtk_box_append(GTK_BOX(ctrl_bar), scan_btn);
    gtk_box_append(GTK_BOX(ctrl_bar), st->wifi_status_lbl);
    gtk_box_append(GTK_BOX(net_card), ctrl_bar);

    GtkWidget *wifi_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(wifi_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(wifi_scroll, -1, 145);
    st->wifi_list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(st->wifi_list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(st->wifi_list, "tui-list");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(wifi_scroll), st->wifi_list);
    gtk_box_append(GTK_BOX(net_card), wifi_scroll);

    st->pw_bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(st->pw_bar, "tui-subbox");
    st->pw_prompt_lbl = gtk_label_new("Passphrase:");
    gtk_label_set_xalign(GTK_LABEL(st->pw_prompt_lbl), 0.0f);
    gtk_widget_add_css_class(st->pw_prompt_lbl, "tui-warn");

    GtkWidget *pw_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    st->pw_entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(st->pw_entry), TRUE);
    gtk_widget_add_css_class(st->pw_entry, "tui-entry");
    gtk_widget_set_hexpand(st->pw_entry, TRUE);
    g_signal_connect(st->pw_entry, "activate", G_CALLBACK(on_pw_entry_activate), st);
    GtkWidget *pw_go = gtk_button_new_with_label("[GO]");
    GtkWidget *pw_x = gtk_button_new_with_label("[X]");
    gtk_widget_add_css_class(pw_go, "tui-btn");
    gtk_widget_add_css_class(pw_go, "tui-btn-ok");
    gtk_widget_add_css_class(pw_x, "tui-btn");
    gtk_widget_add_css_class(pw_x, "tui-btn-danger");
    g_signal_connect(pw_go, "clicked", G_CALLBACK(on_pw_connect_clicked), st);
    g_signal_connect(pw_x, "clicked", G_CALLBACK(on_pw_cancel_clicked), st);
    gtk_box_append(GTK_BOX(pw_row), st->pw_entry);
    gtk_box_append(GTK_BOX(pw_row), pw_go);
    gtk_box_append(GTK_BOX(pw_row), pw_x);
    gtk_box_append(GTK_BOX(st->pw_bar), st->pw_prompt_lbl);
    gtk_box_append(GTK_BOX(st->pw_bar), pw_row);
    gtk_widget_set_visible(st->pw_bar, FALSE);
    gtk_box_append(GTK_BOX(net_card), st->pw_bar);

    GtkWidget *hs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(hs_box, "tui-subbox");

    GtkWidget *hs_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->hs_status_lbl = gtk_label_new("AP: [OFF]");
    gtk_widget_add_css_class(st->hs_status_lbl, "tui-dim");
    gtk_widget_set_hexpand(st->hs_status_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->hs_status_lbl), 0.0f);
    st->hs_toggle_btn = gtk_button_new_with_label("[START AP]");
    gtk_widget_add_css_class(st->hs_toggle_btn, "tui-btn");
    gtk_widget_add_css_class(st->hs_toggle_btn, "tui-btn-accent");
    g_signal_connect(st->hs_toggle_btn, "clicked", G_CALLBACK(on_hotspot_toggle_clicked), st);
    gtk_box_append(GTK_BOX(hs_top), st->hs_status_lbl);
    gtk_box_append(GTK_BOX(hs_top), st->hs_toggle_btn);

    GtkWidget *hs_inputs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    st->hs_ssid_entry = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(st->hs_ssid_entry), "HyprHotspot");
    gtk_entry_set_placeholder_text(GTK_ENTRY(st->hs_ssid_entry), "SSID");
    gtk_widget_add_css_class(st->hs_ssid_entry, "tui-entry");
    gtk_widget_set_hexpand(st->hs_ssid_entry, TRUE);

    st->hs_pass_entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(st->hs_pass_entry), TRUE);
    g_object_set(st->hs_pass_entry, "placeholder-text", "Key (8+ chars)", NULL);
    gtk_widget_add_css_class(st->hs_pass_entry, "tui-entry");
    gtk_widget_set_hexpand(st->hs_pass_entry, TRUE);

    gtk_box_append(GTK_BOX(hs_inputs), st->hs_ssid_entry);
    gtk_box_append(GTK_BOX(hs_inputs), st->hs_pass_entry);
    gtk_box_append(GTK_BOX(hs_box), hs_top);
    gtk_box_append(GTK_BOX(hs_box), hs_inputs);
    gtk_box_append(GTK_BOX(net_card), hs_box);
    gtk_box_append(container, net_card);

    g_bus_get(G_BUS_TYPE_SYSTEM, st->bus_cancel, on_wifi_sys_bus_ready, wifi_ref(st));

    const char *nm_chk[] = {"nmcli", "-t", "-f", "RUNNING", "general", NULL};
    GSubprocess *proc = g_subprocess_newv(nm_chk, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (proc) {
        g_subprocess_communicate_utf8_async(proc, NULL, st->bus_cancel, on_detect_nm_done, wifi_ref(st));
        wifi_refresh_list(st, FALSE);
    } else {
        switch_wifi_backend(st, WIFI_BACKEND_IWD);
    }
    return st;
}

void wifi_module_refresh(WifiState *st)
{
    wifi_refresh_list(st, FALSE);
}

void wifi_module_destroy(WifiState *st)
{
    if (!st) { return; }
    if (st->wifi_cancel) { g_cancellable_cancel(st->wifi_cancel); }
    if (st->bus_cancel) { g_cancellable_cancel(st->bus_cancel); }
    wifi_unref(st);
}
