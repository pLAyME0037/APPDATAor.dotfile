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

typedef struct {
    char obj_path[256];
    char mac[18];
    char name[128];
    int battery;
    gboolean connected;
    gboolean paired;
} BtDev;

struct NetBtState {
    volatile gint refcount;
    AppState *app;
    gboolean active;

    /* Wi-Fi & Hotspot */
    WifiBackend backend;
    char wlan_iface[64];
    char active_hs_con[128];
    guint wifi_gen;
    gboolean wifi_busy;
    gboolean wifi_want_rescan;
    gboolean hotspot_active;
    char pending_ssid[128];
    char pending_bssid[18];
    GCancellable *wifi_cancel;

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

    /* Bluetooth */
    GDBusConnection *sys_bus;
    GCancellable *bt_cancel;
    guint bt_add_sig_id;
    guint bt_rem_sig_id;
    guint bt_prop_sig_id;
    guint bt_debounce_id;
    guint bt_scan_timer_id;
    char bt_adapter_path[256];
    gboolean bt_busy;
    gboolean bt_powered;
    gboolean bt_scanning;
    GtkWidget *bt_pwr_btn;
    GtkWidget *bt_scan_btn;
    GtkWidget *bt_player_row;
    GtkWidget *bt_player_lbl;
    GtkWidget *bt_status_lbl;
    GtkWidget *bt_list;
    char bt_player_path[256];
};

static NetBtState *net_bt_ref(NetBtState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void net_bt_unref(NetBtState *st)
{
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        g_clear_object(&st->wifi_cancel);
        g_clear_object(&st->bt_cancel);
        g_clear_object(&st->sys_bus);
        g_free(st);
    }
}

static gboolean is_valid_bt_mac(const char *s)
{
    if (!s || strlen(s) != 17) {
        return FALSE;
    }
    for (int i = 0; i < 17; i++) {
        if ((i % 3) == 2) {
            if (s[i] != ':') {
                return FALSE;
            }
        } else {
            if (!isxdigit((unsigned char)s[i])) {
                return FALSE;
            }
        }
    }
    return TRUE;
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

static void strip_ansi(char *s)
{
    if (!s) {
        return;
    }
    char *rd = s;
    char *wr = s;
    while (*rd) {
        if ((unsigned char)*rd == 0x1B && rd[1] == '[') {
            rd += 2;
            while (*rd && !(*rd >= '@' && *rd <= '~')) {
                rd++;
            }
            if (*rd) {
                rd++;
            }
        } else {
            *wr++ = *rd++;
        }
    }
    *wr = '\0';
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

static void wifi_refresh_list(NetBtState *st, gboolean rescan);
static void bt_refresh_all(NetBtState *st);

typedef struct {
    NetBtState *st;
    guint gen;
    char ssid[128];
    char bssid[18];
} WifiActionCtx;

static void on_wifi_action_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiActionCtx *ctx = (WifiActionCtx *)user_data;
    NetBtState *st = ctx->st;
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
            net_bt_unref(st);
            g_free(ctx);
            return;
        }
    }

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(err_buf);
        net_bt_unref(st);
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
            snprintf(st->pending_ssid, sizeof(st->pending_ssid), "%s", ctx->ssid);
            snprintf(st->pending_bssid, sizeof(st->pending_bssid), "%s", ctx->bssid);
            char msg[180];
            snprintf(msg, sizeof(msg), "Auth/Key for [%s]:", ctx->ssid);
            gtk_label_set_text(GTK_LABEL(st->pw_prompt_lbl), msg);
            gtk_widget_set_visible(st->pw_bar, TRUE);
            gtk_widget_grab_focus(st->pw_entry);
        }
        if (err_buf && err_buf[0] != '\0') {
            strip_ansi(err_buf);
            g_strchomp(err_buf);
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), err_buf);
        } else {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Action failed");
        }
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
    }

    g_free(err_buf);
    g_free(ctx);
    wifi_refresh_list(st, FALSE);
    net_bt_unref(st);
}

static void run_wifi_async(NetBtState *st, const char *const *argv,
                           const char *prompt_ssid_on_fail, const char *prompt_bssid)
{
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL);
    if (!proc) {
        return;
    }

    WifiActionCtx *ctx = g_new0(WifiActionCtx, 1);
    ctx->st = net_bt_ref(st);
    ctx->gen = st->wifi_gen;
    if (prompt_ssid_on_fail) {
        snprintf(ctx->ssid, sizeof(ctx->ssid), "%s", prompt_ssid_on_fail);
    }
    if (prompt_bssid) {
        snprintf(ctx->bssid, sizeof(ctx->bssid), "%s", prompt_bssid);
    }

    gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Working...");
    ui_set_label_class(st->wifi_status_lbl, "tui-warn", "tui-err", TRUE);
    g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_wifi_action_done, ctx);
}

static void on_wifi_row_btn_clicked(GtkButton *btn, gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    const char *ssid = (const char *)g_object_get_data(G_OBJECT(btn), "ssid");
    const char *bssid = (const char *)g_object_get_data(G_OBJECT(btn), "bssid");
    const char *sec = (const char *)g_object_get_data(G_OBJECT(btn), "sec");
    gboolean connected = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "conn"));
    if (!ssid || ssid[0] == '\0') {
        return;
    }

    if (connected) {
        if (st->backend == WIFI_BACKEND_NMCLI) {
            if (st->wlan_iface[0] != '\0') {
                const char *argv[] = {"nmcli", "device", "disconnect", st->wlan_iface, NULL};
                run_wifi_async(st, argv, NULL, NULL);
            }
        } else {
            if (st->wlan_iface[0] != '\0') {
                const char *argv[] = {"iwctl", "station", st->wlan_iface, "disconnect", NULL};
                run_wifi_async(st, argv, NULL, NULL);
            }
        }
        return;
    }
    if (!is_valid_wifi_str(ssid, 1, 32, TRUE)) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Invalid SSID");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }
    gboolean is_open = (strcmp(sec, "--") == 0 || strcmp(sec, "open") == 0 || sec[0] == '\0');
    const char *prompt_ssid = NULL;
    const char *prompt_bssid = NULL;
    if (!is_open) {
        prompt_ssid = ssid;
        prompt_bssid = bssid;
    }

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *target = ssid;
        if (ssid[0] == '-') {
            if (bssid && is_valid_bt_mac(bssid)) {
                target = bssid;
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
                return;
            }
        }
        const char *argv[] = {"nmcli", "device", "wifi", "connect", target, NULL};
        run_wifi_async(st, argv, prompt_ssid, prompt_bssid);
    } else {
        if (st->wlan_iface[0] == '\0') {
            return;
        }
        if (ssid[0] == '-') {
            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
            return;
        }
        const char *argv[] = {"iwctl", "--dont-ask", "station", st->wlan_iface, "connect", ssid, NULL};
        run_wifi_async(st, argv, prompt_ssid, NULL);
    }
}

static void submit_wifi_passphrase(NetBtState *st)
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
            if (is_valid_bt_mac(st->pending_bssid)) {
                target = st->pending_bssid;
            } else {
                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
                return;
            }
        }
        const char *argv[] = {"nmcli", "device", "wifi", "connect", target, "password", pw, NULL};
        run_wifi_async(st, argv, NULL, NULL);
    } else {
        if (st->wlan_iface[0] == '\0' || st->pending_ssid[0] == '-') {
            return;
        }
        const char *argv[] = {"iwctl", "--passphrase", pw, "station", st->wlan_iface, "connect", st->pending_ssid, NULL};
        run_wifi_async(st, argv, NULL, NULL);
    }
}

static void on_pw_connect_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    submit_wifi_passphrase((NetBtState *)user_data);
}

static void on_pw_entry_activate(GtkPasswordEntry *entry, gpointer user_data)
{
    (void)entry;
    submit_wifi_passphrase((NetBtState *)user_data);
}

static void on_pw_cancel_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    NetBtState *st = (NetBtState *)user_data;
    gtk_widget_set_visible(st->pw_bar, FALSE);
    gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
    st->pending_ssid[0] = '\0';
    st->pending_bssid[0] = '\0';
}

typedef struct {
    NetBtState *st;
    guint gen;
} WifiPollCtx;

static void populate_wifi_rows(NetBtState *st, WifiNet *nets, int count)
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
        GtkWidget *name_lbl = gtk_label_new(title);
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
        if (nets[i].connected) { conn_flag = 1; }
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
    NetBtState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    st->wifi_busy = FALSE;
    if (!ok || !out) {
        g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    WifiNet nets[48];
    int count = 0;

    char **lines = g_strsplit(out, "\n", -1);
    g_free(out);

    for (int i = 0; lines[i] && count < 48; i++) {
        if (lines[i][0] == '\0') {
            continue;
        }
        char fields[5][128];
        int nf = split_nmcli_line(lines[i], fields, 5);
        if (nf < 5 || fields[1][0] == '\0') {
            continue;
        }

        gboolean conn = (strcmp(fields[0], "*") == 0);
        int sig = atoi(fields[3]);
        gboolean dup = FALSE;
        for (int k = 0; k < count; k++) {
            if (strcmp(nets[k].ssid, fields[1]) == 0) {
                if ((conn && !nets[k].connected) || (conn == nets[k].connected && sig > nets[k].signal)) {
                    nets[k].connected = conn;
                    nets[k].signal = sig;
                    snprintf(nets[k].bssid, sizeof(nets[k].bssid), "%.17s", fields[2]);
                    if (fields[4][0] != '\0') {
                        snprintf(nets[k].security, sizeof(nets[k].security), "%.31s", fields[4]);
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
        snprintf(w->ssid, sizeof(w->ssid), "%s", fields[1]);
        snprintf(w->bssid, sizeof(w->bssid), "%.17s", fields[2]);
        w->signal = sig;
        if (fields[4][0] != '\0') {
            snprintf(w->security, sizeof(w->security), "%.31s", fields[4]);
        } else {
            snprintf(w->security, sizeof(w->security), "open");
        }
    }
    g_strfreev(lines);

    populate_wifi_rows(st, nets, count);
    net_bt_unref(st);
    g_free(ctx);
}

static void on_nmcli_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    NetBtState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    st->hotspot_active = FALSE;
    st->active_hs_con[0] = '\0';
    if (ok && out) {
        char **lines = g_strsplit(out, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char fields[4][128];
            if (split_nmcli_line(lines[i], fields, 4) >= 4) {
                if (strcmp(fields[1], "wifi") == 0 && st->wlan_iface[0] == '\0') {
                    snprintf(st->wlan_iface, sizeof(st->wlan_iface), "%.63s", fields[0]);
                }
                if (strcmp(fields[3], "WaybarHotspot") == 0 || strcmp(fields[3], "Hotspot") == 0) {
                    st->hotspot_active = TRUE;
                    snprintf(st->active_hs_con, sizeof(st->active_hs_con), "%s", fields[3]);
                }
            }
        }
        g_strfreev(lines);
    }
    g_free(out);

    if (st->wlan_iface[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), st->wlan_iface);
    } else {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), "no-wlan");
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
        net_bt_unref(st);
        g_free(ctx);
    }
}

static void on_iwd_networks_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    NetBtState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    st->wifi_busy = FALSE;
    if (!ok || !out) {
        g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    strip_ansi(out);
    WifiNet nets[48];
    int count = 0;

    char **lines = g_strsplit(out, "\n", -1);
    g_free(out);

    for (int i = 0; lines[i] && count < 48; i++) {
        char *line = lines[i];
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

        /* Parse backwards: ... SSID  <sec>  <stars> */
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
        snprintf(w->ssid, sizeof(w->ssid), "%s", p);
        snprintf(w->security, sizeof(w->security), "%s", sec);
        w->signal = stars * 25;
        if (w->signal == 0) {
            w->signal = 20;
        }
    }
    g_strfreev(lines);

    populate_wifi_rows(st, nets, count);
    net_bt_unref(st);
    g_free(ctx);
}

static void on_iwd_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
    NetBtState *st = ctx->st;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *out = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
    g_object_unref(proc);

    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
        g_free(out);
        net_bt_unref(st);
        g_free(ctx);
        return;
    }

    st->hotspot_active = FALSE;
    if (ok && out) {
        strip_ansi(out);
        char **lines = g_strsplit(out, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *l = g_strstrip(lines[i]);
            if (l[0] == '\0' || strstr(l, "Devices") || strstr(l, "Name") || strstr(l, "----")) {
                continue;
            }
            char dev[64] = {0};
            char mac[64] = {0};
            char pow[32] = {0};
            char adapter[32] = {0};
            char mode[32] = {0};
            if (sscanf(l, "%63s %63s %31s %31s %31s", dev, mac, pow, adapter, mode) >= 5) {
                if (st->wlan_iface[0] == '\0') {
                    snprintf(st->wlan_iface, sizeof(st->wlan_iface), "%s", dev);
                }
                if (strcmp(mode, "ap") == 0) {
                    st->hotspot_active = TRUE;
                }
            }
        }
        g_strfreev(lines);
    }
    g_free(out);

    if (st->wlan_iface[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), st->wlan_iface);
    } else {
        gtk_label_set_text(GTK_LABEL(st->wifi_iface_lbl), "no-wlan");
        st->wifi_busy = FALSE;
        net_bt_unref(st);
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
        net_bt_unref(st);
        g_free(ctx);
    }
}

static void wifi_refresh_list(NetBtState *st, gboolean rescan)
{
    if (!st || !st->active) {
        return;
    }
    if (rescan) {
        st->wifi_want_rescan = TRUE;
    }
    if (st->wifi_busy) {
        return;
    }
    st->wifi_busy = TRUE;
    st->wlan_iface[0] = '\0';
    WifiPollCtx *ctx = g_new0(WifiPollCtx, 1);
    ctx->st = net_bt_ref(st);
    ctx->gen = st->wifi_gen;

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *argv[] = {"nmcli", "-t", "-e", "yes", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device", "status", NULL};
        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (proc) {
            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_nmcli_dev_done, ctx);
        } else {
            st->wifi_busy = FALSE;
            net_bt_unref(st);
            g_free(ctx);
        }
    } else {
        const char *argv[] = {"iwctl", "device", "list", NULL};
        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (proc) {
            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_iwd_dev_done, ctx);
        } else {
            st->wifi_busy = FALSE;
            net_bt_unref(st);
            g_free(ctx);
        }
    }
}

static void switch_wifi_backend(NetBtState *st, WifiBackend backend)
{
    st->backend = backend;
    st->wifi_gen++;
    st->wifi_busy = FALSE;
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

static void on_backend_nm_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    switch_wifi_backend((NetBtState *)d, WIFI_BACKEND_NMCLI);
}

static void on_backend_iwd_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    switch_wifi_backend((NetBtState *)d, WIFI_BACKEND_IWD);
}

static void on_wifi_scan_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    NetBtState *st = (NetBtState *)d;
    if (st->backend == WIFI_BACKEND_IWD && st->wlan_iface[0] != '\0') {
        const char *argv[] = {"iwctl", "station", st->wlan_iface, "scan", NULL};
        run_wifi_async(st, argv, NULL, NULL);
        return;
    }
    wifi_refresh_list(st, TRUE);
}

static void on_hotspot_toggle_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    NetBtState *st = (NetBtState *)d;
    if (st->wlan_iface[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "No wireless interface");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    if (st->hotspot_active) {
        if (st->backend == WIFI_BACKEND_NMCLI) {
            const char *con_name = "WaybarHotspot";
            if (st->active_hs_con[0] != '\0') {
                con_name = st->active_hs_con;
            }
            const char *argv[] = {"nmcli", "connection", "down", con_name, NULL};
            run_wifi_async(st, argv, NULL, NULL);
        } else {
            const char *argv[] = {"iwctl", "ap", st->wlan_iface, "stop", NULL};
            run_wifi_async(st, argv, NULL, NULL);
        }
        return;
    }

    const char *ssid = gtk_editable_get_text(GTK_EDITABLE(st->hs_ssid_entry));
    const char *pass = gtk_editable_get_text(GTK_EDITABLE(st->hs_pass_entry));
    if (!is_valid_wifi_str(ssid, 1, 32, FALSE) || !is_valid_wifi_str(pass, 8, 63, FALSE)) {
        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot SSID 1-32, key 8-63 (no leading '-')");
        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }

    if (st->backend == WIFI_BACKEND_NMCLI) {
        const char *argv[] = {
            "nmcli", "device", "wifi", "hotspot",
            "ifname", st->wlan_iface,
            "con-name", "WaybarHotspot",
            "ssid", ssid,
            "password", pass,
            NULL
        };
        run_wifi_async(st, argv, NULL, NULL);
    } else {
        const char *argv[] = {"iwctl", "ap", st->wlan_iface, "start", ssid, pass, NULL};
        run_wifi_async(st, argv, NULL, NULL);
    }
}

/* ---------------- Bluetooth & BlueZ D-BUS ---------------- */

static void on_bt_dbus_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (!cancelled && g_atomic_int_get(&st->app->alive)) {
        if (reply) {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "OK");
            ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
        } else {
            if (err && err->message) {
                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), err->message);
            } else {
                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "BT call failed");
            }
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        bt_refresh_all(st);
    }
    if (reply) {
        g_variant_unref(reply);
    }
    if (err) {
        g_error_free(err);
    }
    net_bt_unref(st);
}

static gboolean on_bt_scan_timeout(gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    st->bt_scan_timer_id = 0;
    if (g_atomic_int_get(&st->app->alive) && st->sys_bus && st->bt_adapter_path[0] != '\0') {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path,
            "org.bluez.Adapter1", "StopDiscovery",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
    }
    return G_SOURCE_REMOVE;
}

static void on_bt_pair_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    GSubprocess *proc = G_SUBPROCESS(src);
    char *err_buf = NULL;
    GError *gerr = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, &gerr);
    gboolean success = ok && g_subprocess_get_successful(proc);
    g_object_unref(proc);
    gboolean cancelled = (gerr && g_error_matches(gerr, G_IO_ERROR, G_IO_ERROR_CANCELLED));
    if (gerr) {
        g_error_free(gerr);
    }

    if (!cancelled && g_atomic_int_get(&st->app->alive)) {
        if (success) {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Paired");
            ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
        } else {
            if (err_buf && err_buf[0] != '\0') {
                strip_ansi(err_buf);
                g_strchomp(err_buf);
                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), err_buf);
            } else {
                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Pair failed");
            }
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        bt_refresh_all(st);
    }
    g_free(err_buf);
    net_bt_unref(st);
}

static void on_bt_power_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    NetBtState *st = (NetBtState *)d;
    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') return;
    gboolean next_pow = !st->bt_powered;
    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
    g_dbus_connection_call(
        st->sys_bus, "org.bluez", st->bt_adapter_path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(next_pow)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
        on_bt_dbus_done, net_bt_ref(st));
}

static void on_bt_scan_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    NetBtState *st = (NetBtState *)d;
    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') {
        return;
    }
    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
    if (st->bt_scanning) {
        if (st->bt_scan_timer_id != 0) {
            g_source_remove(st->bt_scan_timer_id);
            st->bt_scan_timer_id = 0;
        }
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path,
            "org.bluez.Adapter1", "StopDiscovery",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
    } else {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path,
            "org.bluez.Adapter1", "StartDiscovery",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
        if (st->bt_scan_timer_id != 0) {
            g_source_remove(st->bt_scan_timer_id);
        }
        st->bt_scan_timer_id = g_timeout_add_seconds(8, on_bt_scan_timeout, st);
    }
}

static void on_bt_dev_action(GtkButton *btn, gpointer d)
{
    NetBtState *st = (NetBtState *)d;
    const char *mac = (const char *)g_object_get_data(G_OBJECT(btn), "mac");
    const char *path = (const char *)g_object_get_data(G_OBJECT(btn), "path");
    const char *act = (const char *)g_object_get_data(G_OBJECT(btn), "act");
    if (!is_valid_bt_mac(mac) || !path || path[0] != '/' || !act) {
        return;
    }
    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);

    if (strcmp(act, "pair") == 0) {
        const char *argv[] = {"bluetoothctl", "--timeout", "12", "pair", mac, NULL};
        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL);
        if (proc) {
            g_subprocess_communicate_utf8_async(proc, NULL, st->bt_cancel, on_bt_pair_done, net_bt_ref(st));
        }
        return;
    }
    if (!st->sys_bus) {
        return;
    }
    if (strcmp(act, "connect") == 0) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Connect",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 12000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
    } else if (strcmp(act, "disconnect") == 0) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Disconnect",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
    } else if (strcmp(act, "remove") == 0 && st->bt_adapter_path[0] != '\0') {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path, "org.bluez.Adapter1", "RemoveDevice",
            g_variant_new("(o)", path), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
            on_bt_dbus_done, net_bt_ref(st));
    }
}

static void call_bluez_player_method(NetBtState *st, const char *method)
{
    if (st->bt_player_path[0] == '\0' || !st->sys_bus) {
        return;
    }
    g_dbus_connection_call(st->sys_bus, "org.bluez", st->bt_player_path,
                           "org.bluez.MediaPlayer1", method,
                           NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel, NULL, NULL);
}

static void on_bt_player_prev(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((NetBtState *)d, "Previous");
}

static void on_bt_player_play(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((NetBtState *)d, "Play");
}

static void on_bt_player_pause(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((NetBtState *)d, "Pause");
}

static void on_bt_player_next(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((NetBtState *)d, "Next");
}

static void populate_bt_rows(NetBtState *st, BtDev *devs, int count)
{
    GtkWidget *child = gtk_widget_get_first_child(st->bt_list);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_list_box_remove(GTK_LIST_BOX(st->bt_list), child);
        child = next;
    }

    if (count == 0) {
        GtkWidget *empty = gtk_label_new("No Bluetooth devices");
        gtk_widget_add_css_class(empty, "tui-dim");
        gtk_list_box_append(GTK_LIST_BOX(st->bt_list), empty);
        return;
    }

    for (int i = 0; i < count; i++) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

        char label[192];
        const char *marker = "·";
        if (devs[i].connected) {
            marker = "●";
        } else if (devs[i].paired) {
            marker = "○";
        }

        if (devs[i].battery >= 0) {
            snprintf(label, sizeof(label), "%s %s (%d%%)", marker, devs[i].name, devs[i].battery);
        } else {
            snprintf(label, sizeof(label), "%s %s", marker, devs[i].name);
        }

        GtkWidget *lbl = gtk_label_new(label);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(lbl, TRUE);
        if (devs[i].connected) {
            gtk_widget_add_css_class(lbl, "tui-ok");
        } else if (devs[i].paired) {
            gtk_widget_add_css_class(lbl, "tui-blue");
        }
        gtk_box_append(GTK_BOX(row), lbl);

        if (devs[i].connected) {
            GtkWidget *d_btn = gtk_button_new_with_label("[DISC]");
            gtk_widget_add_css_class(d_btn, "tui-btn");
            gtk_widget_add_css_class(d_btn, "tui-btn-warn");
            g_object_set_data_full(G_OBJECT(d_btn), "mac", g_strdup(devs[i].mac), g_free);
            g_object_set_data_full(G_OBJECT(d_btn), "path", g_strdup(devs[i].obj_path), g_free);
            g_object_set_data(G_OBJECT(d_btn), "act", "disconnect");
            g_signal_connect(d_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
            gtk_box_append(GTK_BOX(row), d_btn);
        } else if (devs[i].paired) {
            GtkWidget *c_btn = gtk_button_new_with_label("[CONN]");
            gtk_widget_add_css_class(c_btn, "tui-btn");
            g_object_set_data_full(G_OBJECT(c_btn), "mac", g_strdup(devs[i].mac), g_free);
            g_object_set_data_full(G_OBJECT(c_btn), "path", g_strdup(devs[i].obj_path), g_free);
            g_object_set_data(G_OBJECT(c_btn), "act", "connect");
            g_signal_connect(c_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);

            GtkWidget *r_btn = gtk_button_new_with_label("[DEL]");
            gtk_widget_add_css_class(r_btn, "tui-btn");
            gtk_widget_add_css_class(r_btn, "tui-btn-danger");
            g_object_set_data_full(G_OBJECT(r_btn), "mac", g_strdup(devs[i].mac), g_free);
            g_object_set_data_full(G_OBJECT(r_btn), "path", g_strdup(devs[i].obj_path), g_free);
            g_object_set_data(G_OBJECT(r_btn), "act", "remove");
            g_signal_connect(r_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);

            gtk_box_append(GTK_BOX(row), c_btn);
            gtk_box_append(GTK_BOX(row), r_btn);
        } else {
            GtkWidget *p_btn = gtk_button_new_with_label("[PAIR]");
            gtk_widget_add_css_class(p_btn, "tui-btn");
            gtk_widget_add_css_class(p_btn, "tui-btn-accent");
            g_object_set_data_full(G_OBJECT(p_btn), "mac", g_strdup(devs[i].mac), g_free);
            g_object_set_data_full(G_OBJECT(p_btn), "path", g_strdup(devs[i].obj_path), g_free);
            g_object_set_data(G_OBJECT(p_btn), "act", "pair");
            g_signal_connect(p_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
            gtk_box_append(GTK_BOX(row), p_btn);
        }

        gtk_list_box_append(GTK_LIST_BOX(st->bt_list), row);
    }
}

static int cmp_bt_dev(const void *a, const void *b)
{
    const BtDev *da = (const BtDev *)a;
    const BtDev *db = (const BtDev *)b;
    int ra = 0;
    int rb = 0;
    if (da->connected) {
        ra = 2;
    } else if (da->paired) {
        ra = 1;
    }
    if (db->connected) {
        rb = 2;
    } else if (db->paired) {
        rb = 1;
    }
    if (ra != rb) {
        return rb - ra;
    }
    return g_ascii_strcasecmp(da->name, db->name);
}

static void on_bluez_objects_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    st->bt_busy = FALSE;
    if (err) {
        g_error_free(err);
    }
    if (!reply || !g_atomic_int_get(&st->app->alive)) {
        if (reply) {
            g_variant_unref(reply);
        }
        if (g_atomic_int_get(&st->app->alive)) {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "BlueZ off");
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
            populate_bt_rows(st, NULL, 0);
        }
        net_bt_unref(st);
        return;
    }

    BtDev devs[24];
    int count = 0;
    gboolean powered = FALSE;
    gboolean discovering = FALSE;
    st->bt_adapter_path[0] = '\0';
    st->bt_player_path[0] = '\0';
    gtk_widget_set_visible(st->bt_player_row, FALSE);

    GVariant *objs = NULL;
    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objs);
    GVariantIter iter;
    const char *obj_path = NULL;
    GVariant *ifaces = NULL;
    g_variant_iter_init(&iter, objs);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *adp = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
        if (adp) {
            if (st->bt_adapter_path[0] == '\0') {
                snprintf(st->bt_adapter_path, sizeof(st->bt_adapter_path), "%s", obj_path);
                g_variant_lookup(adp, "Powered", "b", &powered);
                g_variant_lookup(adp, "Discovering", "b", &discovering);
            }
            g_variant_unref(adp);
        }

        GVariant *dev = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
        if (dev) {
            if (count < 24) {
                const char *addr = NULL;
                const char *name = NULL;
                const char *alias = NULL;
                gboolean conn = FALSE;
                gboolean paired = FALSE;
                g_variant_lookup(dev, "Address", "&s", &addr);
                g_variant_lookup(dev, "Name", "&s", &name);
                g_variant_lookup(dev, "Alias", "&s", &alias);
                g_variant_lookup(dev, "Connected", "b", &conn);
                g_variant_lookup(dev, "Paired", "b", &paired);

                if (addr && is_valid_bt_mac(addr)) {
                    BtDev *d = &devs[count++];
                    memset(d, 0, sizeof(*d));
                    d->battery = -1;
                    d->connected = conn;
                    d->paired = paired;
                    snprintf(d->obj_path, sizeof(d->obj_path), "%s", obj_path);
                    snprintf(d->mac, sizeof(d->mac), "%s", addr);
                    if (alias && alias[0] != '\0') {
                        snprintf(d->name, sizeof(d->name), "%s", alias);
                    } else if (name && name[0] != '\0') {
                        snprintf(d->name, sizeof(d->name), "%s", name);
                    } else {
                        snprintf(d->name, sizeof(d->name), "%s", addr);
                    }
                    GVariant *bat = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE("a{sv}"));
                    if (bat) {
                        guchar pct = 0;
                        if (g_variant_lookup(bat, "Percentage", "y", &pct)) {
                            d->battery = (int)pct;
                        }
                        g_variant_unref(bat);
                    }
                }
            }
            g_variant_unref(dev);
        }

        GVariant *mp = g_variant_lookup_value(ifaces, "org.bluez.MediaPlayer1", G_VARIANT_TYPE("a{sv}"));
        if (mp) {
            if (st->bt_player_path[0] == '\0') {
                snprintf(st->bt_player_path, sizeof(st->bt_player_path), "%s", obj_path);
                const char *status = NULL;
                const char *title = NULL;
                const char *artist = NULL;
                g_variant_lookup(mp, "Status", "&s", &status);
                GVariant *track = g_variant_lookup_value(mp, "Track", G_VARIANT_TYPE("a{sv}"));
                if (track) {
                    g_variant_lookup(track, "Title", "&s", &title);
                    g_variant_lookup(track, "Artist", "&s", &artist);
                    g_variant_unref(track);
                }
                char info[192];
                const char *st_txt = "active";
                if (status && status[0] != '\0') {
                    st_txt = status;
                }
                if (title && title[0] != '\0') {
                    if (artist && artist[0] != '\0') {
                        snprintf(info, sizeof(info), "BT: %s - %s [%s]", artist, title, st_txt);
                    } else {
                        snprintf(info, sizeof(info), "BT: %s [%s]", title, st_txt);
                    }
                } else {
                    const char *idle_txt = "ready";
                    if (status && status[0] != '\0') {
                        idle_txt = status;
                    }
                    snprintf(info, sizeof(info), "BT Audio [%s]", idle_txt);
                }
                gtk_label_set_text(GTK_LABEL(st->bt_player_lbl), info);
                gtk_widget_set_visible(st->bt_player_row, TRUE);
            }
            g_variant_unref(mp);
        }
        g_variant_unref(ifaces);
    }

    g_variant_unref(objs);
    g_variant_unref(reply);

    st->bt_powered = powered;
    st->bt_scanning = discovering;
    if (st->bt_powered) {
        gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: ON]");
        ui_set_label_class(st->bt_pwr_btn, "tui-btn-ok", "tui-btn-danger", TRUE);
    } else {
        gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: OFF]");
        ui_set_label_class(st->bt_pwr_btn, "tui-btn-danger", "tui-btn-ok", TRUE);
    }
    if (st->bt_scanning) {
        gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN...]");
    } else {
        gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN]");
    }

    if (count > 1) {
        qsort(devs, (size_t)count, sizeof(BtDev), cmp_bt_dev);
    }
    populate_bt_rows(st, devs, count);
    net_bt_unref(st);
}

static gboolean on_bt_debounce_fire(gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
    st->bt_debounce_id = 0;
    if (st->active) {
        bt_refresh_all(st);
    }
    return G_SOURCE_REMOVE;
}

static void on_bluez_signal(GDBusConnection *conn, const char *sender, const char *path,
                            const char *iface, const char *sig, GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)sig;
    (void)params;
    NetBtState *st = (NetBtState *)user_data;
    if (!g_atomic_int_get(&st->app->alive) || !st->active) {
        return;
    }
    if (st->bt_debounce_id == 0) {
        st->bt_debounce_id = g_timeout_add(120, on_bt_debounce_fire, st);
    }
}

static void on_bt_sys_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    NetBtState *st = (NetBtState *)user_data;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_finish(res, &err);
    if (!bus) {
        st->bt_busy = FALSE;
        if (err) {
            g_error_free(err);
        }
        net_bt_unref(st);
        return;
    }
    if (g_atomic_int_get(&st->app->alive) && st->active) {
        if (!st->sys_bus) {
            st->sys_bus = bus;
        } else {
            g_object_unref(bus);
        }
        if (st->bt_add_sig_id == 0) {
            st->bt_add_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
                "InterfacesAdded", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, st, NULL);
        }
        if (st->bt_rem_sig_id == 0) {
            st->bt_rem_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
                "InterfacesRemoved", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, st, NULL);
        }
        if (st->bt_prop_sig_id == 0) {
            st->bt_prop_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.Properties",
                "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, st, NULL);
        }
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bluez_objects_ready, net_bt_ref(st));
    } else {
        st->bt_busy = FALSE;
        g_object_unref(bus);
    }
    net_bt_unref(st);
}

static void bt_refresh_all(NetBtState *st)
{
    if (!st || !st->active || st->bt_busy) {
        return;
    }
    st->bt_busy = TRUE;
    if (st->sys_bus) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bluez_objects_ready, net_bt_ref(st));
    } else {
        g_bus_get(G_BUS_TYPE_SYSTEM, st->bt_cancel, on_bt_sys_bus_ready, net_bt_ref(st));
    }
}

static void on_detect_nm_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    NetBtState *st = (NetBtState *)user_data;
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
    net_bt_unref(st);
}

NetBtState *net_bt_module_create(AppState *app, GtkBox *container)
{
    NetBtState *st = g_new0(NetBtState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->backend = WIFI_BACKEND_NMCLI;
    st->wifi_cancel = g_cancellable_new();
    st->bt_cancel = g_cancellable_new();

    const char *nm_chk[] = {"nmcli", "-t", "-f", "RUNNING", "general", NULL};
    GSubprocess *proc = g_subprocess_newv(nm_chk, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (proc) {
        g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_detect_nm_done, net_bt_ref(st));
    }

    /* ---- Card 1: Wi-Fi & Hotspot ---- */
    GtkWidget *net_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(net_card, "tui-card");

    GtkWidget *net_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *net_title = gtk_label_new("[ NETWORK | WI-FI ]");
    gtk_widget_add_css_class(net_title, "tui-card-title");
    gtk_widget_add_css_class(net_title, "tui-sec-net");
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
    if (st->backend == WIFI_BACKEND_NMCLI) {
        gtk_widget_add_css_class(st->nm_btn, "tui-btn-active");
    } else {
        gtk_widget_add_css_class(st->iwd_btn, "tui-btn-active");
    }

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

    /* Inline auth prompt */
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

    /* Hotspot Box */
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

    /* ---- Card 2: Bluetooth & BlueZ MediaPlayer ---- */
    GtkWidget *bt_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(bt_card, "tui-card");

    GtkWidget *bt_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *bt_title = gtk_label_new("[ BLUETOOTH ]");
    gtk_widget_add_css_class(bt_title, "tui-card-title");
    gtk_widget_add_css_class(bt_title, "tui-sec-bt");
    gtk_widget_set_hexpand(bt_title, TRUE);
    gtk_label_set_xalign(GTK_LABEL(bt_title), 0.0f);
    gtk_box_append(GTK_BOX(bt_hdr), bt_title);
    gtk_box_append(GTK_BOX(bt_card), bt_hdr);

    GtkWidget *bt_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    st->bt_pwr_btn = gtk_button_new_with_label("[PWR: --]");
    st->bt_scan_btn = gtk_button_new_with_label("[SCAN]");
    st->bt_status_lbl = gtk_label_new("READY");
    gtk_widget_set_hexpand(st->bt_status_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->bt_status_lbl), 1.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->bt_status_lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(st->bt_status_lbl, "tui-dim");

    gtk_widget_add_css_class(st->bt_pwr_btn, "tui-btn");
    gtk_widget_add_css_class(st->bt_scan_btn, "tui-btn");
    g_signal_connect(st->bt_pwr_btn, "clicked", G_CALLBACK(on_bt_power_clicked), st);
    g_signal_connect(st->bt_scan_btn, "clicked", G_CALLBACK(on_bt_scan_clicked), st);

    gtk_box_append(GTK_BOX(bt_bar), st->bt_pwr_btn);
    gtk_box_append(GTK_BOX(bt_bar), st->bt_scan_btn);
    gtk_box_append(GTK_BOX(bt_bar), st->bt_status_lbl);
    gtk_box_append(GTK_BOX(bt_card), bt_bar);

    /* BlueZ MediaPlayer1 inline row (bluetooth-player backend) */
    st->bt_player_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(st->bt_player_row, "tui-subbox");
    st->bt_player_lbl = gtk_label_new("BT Audio");
    gtk_widget_add_css_class(st->bt_player_lbl, "tui-cyan");
    gtk_widget_set_hexpand(st->bt_player_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->bt_player_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->bt_player_lbl), PANGO_ELLIPSIZE_END);

    GtkWidget *bp_prev = gtk_button_new_with_label("󰒮");
    GtkWidget *bp_play = gtk_button_new_with_label("󰐊");
    GtkWidget *bp_pause = gtk_button_new_with_label("󰏤");
    GtkWidget *bp_next = gtk_button_new_with_label("󰒭");
    GtkWidget *bp_btns[] = {bp_prev, bp_play, bp_pause, bp_next};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(bp_btns[i], "tui-btn");
    }
    g_signal_connect(bp_prev, "clicked", G_CALLBACK(on_bt_player_prev), st);
    g_signal_connect(bp_play, "clicked", G_CALLBACK(on_bt_player_play), st);
    g_signal_connect(bp_pause, "clicked", G_CALLBACK(on_bt_player_pause), st);
    g_signal_connect(bp_next, "clicked", G_CALLBACK(on_bt_player_next), st);

    gtk_box_append(GTK_BOX(st->bt_player_row), st->bt_player_lbl);
    gtk_box_append(GTK_BOX(st->bt_player_row), bp_prev);
    gtk_box_append(GTK_BOX(st->bt_player_row), bp_play);
    gtk_box_append(GTK_BOX(st->bt_player_row), bp_pause);
    gtk_box_append(GTK_BOX(st->bt_player_row), bp_next);
    gtk_widget_set_visible(st->bt_player_row, FALSE);
    gtk_box_append(GTK_BOX(bt_card), st->bt_player_row);

    GtkWidget *bt_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(bt_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(bt_scroll, -1, 130);
    st->bt_list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(st->bt_list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(st->bt_list, "tui-list");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(bt_scroll), st->bt_list);
    gtk_box_append(GTK_BOX(bt_card), bt_scroll);

    gtk_box_append(container, bt_card);
    return st;
}

void net_bt_module_set_active(NetBtState *st, gboolean active)
{
    if (!st || st->active == active) {
        return;
    }
    st->active = active;
    if (active) {
        if (!st->wifi_cancel) {
            st->wifi_cancel = g_cancellable_new();
        }
        if (!st->bt_cancel) {
            st->bt_cancel = g_cancellable_new();
        }
        wifi_refresh_list(st, FALSE);
        bt_refresh_all(st);
    } else {
        if (st->bt_debounce_id != 0) {
            g_source_remove(st->bt_debounce_id);
            st->bt_debounce_id = 0;
        }
        if (st->bt_scan_timer_id != 0) {
            g_source_remove(st->bt_scan_timer_id);
            st->bt_scan_timer_id = 0;
        }
        st->wifi_busy = FALSE;
        st->bt_busy = FALSE;
        if (st->wifi_cancel) {
            g_cancellable_cancel(st->wifi_cancel);
            g_clear_object(&st->wifi_cancel);
        }
        if (st->bt_cancel) {
            g_cancellable_cancel(st->bt_cancel);
            g_clear_object(&st->bt_cancel);
        }
    }
}

void net_bt_module_refresh(NetBtState *st)
{
    if (!st || !st->active) {
        return;
    }
    wifi_refresh_list(st, FALSE);
    bt_refresh_all(st);
}

void net_bt_module_destroy(NetBtState *st)
{
    if (!st) {
        return;
    }
    st->active = FALSE;
    if (st->bt_debounce_id != 0) {
        g_source_remove(st->bt_debounce_id);
        st->bt_debounce_id = 0;
    }
    if (st->bt_scan_timer_id != 0) {
        g_source_remove(st->bt_scan_timer_id);
        st->bt_scan_timer_id = 0;
    }
    if (st->sys_bus) {
        if (st->bt_add_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_add_sig_id);
            st->bt_add_sig_id = 0;
        }
        if (st->bt_rem_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_rem_sig_id);
            st->bt_rem_sig_id = 0;
        }
        if (st->bt_prop_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_prop_sig_id);
            st->bt_prop_sig_id = 0;
        }
    }
    if (st->wifi_cancel) {
        g_cancellable_cancel(st->wifi_cancel);
    }
    if (st->bt_cancel) {
        g_cancellable_cancel(st->bt_cancel);
    }
    net_bt_unref(st);
}
