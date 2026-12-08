#include "sidebar.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char obj_path[256];
    char mac[18];
    char name[128];
    int battery;
    gboolean connected;
    gboolean paired;
} BtDev;

struct BtState {
    volatile gint refcount;
    AppState *app;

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
    BtDev last_devs[24];
    int last_dev_count;
    gboolean has_dev_snapshot;
};

static BtState *bt_ref(BtState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void bt_unref(gpointer ptr)
{
    BtState *st = (BtState *)ptr;
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        g_clear_object(&st->bt_cancel);
        g_clear_object(&st->sys_bus);
        g_free(st);
    }
}

static void set_bt_text_safe(GtkWidget *lbl, const char *text)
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

static void bt_refresh_all(BtState *st);

static void on_bt_dbus_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    BtState *st = (BtState *)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));

    if (!cancelled && g_atomic_int_get(&st->app->alive)) {
        if (reply) {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "OK");
            ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
        } else {
            if (err && err->message) {
                set_bt_text_safe(st->bt_status_lbl, err->message);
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
    bt_unref(st);
}

static gboolean on_bt_scan_timeout(gpointer user_data)
{
    BtState *st = (BtState *)user_data;
    st->bt_scan_timer_id = 0;
    if (g_atomic_int_get(&st->app->alive) && st->sys_bus && st->bt_adapter_path[0] != '\0') {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path,
            "org.bluez.Adapter1", "StopDiscovery",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bt_dbus_done, bt_ref(st));
    }
    return G_SOURCE_REMOVE;
}

static void on_bt_pair_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    BtState *st = (BtState *)user_data;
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
                set_bt_text_safe(st->bt_status_lbl, err_buf);
            } else {
                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Pair failed");
            }
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        bt_refresh_all(st);
    }
    g_free(err_buf);
    bt_unref(st);
}

static void on_bt_power_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    BtState *st = (BtState *)d;
    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "No BT adapter");
        ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }
    gboolean next_pow = !st->bt_powered;
    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
    g_dbus_connection_call(
        st->sys_bus, "org.bluez", st->bt_adapter_path,
        "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(next_pow)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
        on_bt_dbus_done, bt_ref(st));
}

static void on_bt_scan_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    BtState *st = (BtState *)d;
    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') {
        gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "No BT adapter");
        ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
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
            on_bt_dbus_done, bt_ref(st));
    } else {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path,
            "org.bluez.Adapter1", "StartDiscovery",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bt_dbus_done, bt_ref(st));
        if (st->bt_scan_timer_id != 0) {
            g_source_remove(st->bt_scan_timer_id);
        }
        st->bt_scan_timer_id = g_timeout_add_seconds_full(
            G_PRIORITY_DEFAULT, 8, on_bt_scan_timeout, bt_ref(st), bt_unref);
    }
}

static void on_bt_dev_action(GtkButton *btn, gpointer d)
{
    BtState *st = (BtState *)d;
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
            g_subprocess_communicate_utf8_async(proc, NULL, st->bt_cancel, on_bt_pair_done, bt_ref(st));
        } else {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "bluetoothctl launch failed");
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        return;
    }
    if (!st->sys_bus) {
        gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "System bus unavailable");
        ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        return;
    }
    if (strcmp(act, "connect") == 0) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Connect",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 12000, st->bt_cancel,
            on_bt_dbus_done, bt_ref(st));
    } else if (strcmp(act, "disconnect") == 0) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Disconnect",
            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, st->bt_cancel,
            on_bt_dbus_done, bt_ref(st));
    } else if (strcmp(act, "remove") == 0 && st->bt_adapter_path[0] != '\0') {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", st->bt_adapter_path, "org.bluez.Adapter1", "RemoveDevice",
            g_variant_new("(o)", path), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
            on_bt_dbus_done, bt_ref(st));
    }
}

static void call_bluez_player_method(BtState *st, const char *method)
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
    call_bluez_player_method((BtState *)d, "Previous");
}

static void on_bt_player_play(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((BtState *)d, "Play");
}

static void on_bt_player_pause(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((BtState *)d, "Pause");
}

static void on_bt_player_next(GtkButton *b, gpointer d)
{
    (void)b;
    call_bluez_player_method((BtState *)d, "Next");
}

static void populate_bt_rows(BtState *st, BtDev *devs, int count)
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

        GtkWidget *lbl = gtk_label_new(NULL);
        set_bt_text_safe(lbl, label);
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
    BtState *st = (BtState *)user_data;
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
            st->has_dev_snapshot = FALSE;
            st->last_dev_count = 0;
            populate_bt_rows(st, NULL, 0);
        }
        bt_unref(st);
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
                utf8_copy_valid(st->bt_adapter_path, sizeof(st->bt_adapter_path), obj_path);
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
                    utf8_copy_valid(d->obj_path, sizeof(d->obj_path), obj_path);
                    utf8_copy_valid(d->mac, sizeof(d->mac), addr);
                    if (alias && alias[0] != '\0') {
                        utf8_copy_valid(d->name, sizeof(d->name), alias);
                    } else if (name && name[0] != '\0') {
                        utf8_copy_valid(d->name, sizeof(d->name), name);
                    } else {
                        utf8_copy_valid(d->name, sizeof(d->name), addr);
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
                utf8_copy_valid(st->bt_player_path, sizeof(st->bt_player_path), obj_path);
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
                set_bt_text_safe(st->bt_player_lbl, info);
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
    gboolean changed = (!st->has_dev_snapshot || count != st->last_dev_count ||
                        (count > 0 && memcmp(devs, st->last_devs, (size_t)count * sizeof(BtDev)) != 0));
    if (changed) {
        if (count > 0) {
            memcpy(st->last_devs, devs, (size_t)count * sizeof(BtDev));
        }
        st->last_dev_count = count;
        st->has_dev_snapshot = TRUE;
        populate_bt_rows(st, devs, count);
    }
    bt_unref(st);
}

static gboolean on_bt_debounce_fire(gpointer user_data)
{
    BtState *st = (BtState *)user_data;
    st->bt_debounce_id = 0;
    if (g_atomic_int_get(&st->app->alive)) {
        bt_refresh_all(st);
    }
    return G_SOURCE_REMOVE;
}

static gboolean is_relevant_bt_prop(const char *p_iface, const char *key)
{
    if (!p_iface || !key) {
        return FALSE;
    }
    if (strcmp(p_iface, "org.bluez.Device1") == 0) {
        return (strcmp(key, "Connected") == 0 || strcmp(key, "Paired") == 0 ||
                strcmp(key, "Name") == 0 || strcmp(key, "Alias") == 0);
    }
    if (strcmp(p_iface, "org.bluez.Adapter1") == 0) {
        return (strcmp(key, "Powered") == 0 || strcmp(key, "Discovering") == 0);
    }
    if (strcmp(p_iface, "org.bluez.Battery1") == 0) {
        return (strcmp(key, "Percentage") == 0);
    }
    if (strcmp(p_iface, "org.bluez.MediaPlayer1") == 0) {
        return (strcmp(key, "Status") == 0 || strcmp(key, "Track") == 0);
    }
    return FALSE;
}

static void on_bluez_signal(GDBusConnection *conn, const char *sender, const char *path,
                            const char *iface, const char *sig, GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    BtState *st = (BtState *)user_data;
    if (!g_atomic_int_get(&st->app->alive)) {
        return;
    }
    if (sig && strcmp(sig, "PropertiesChanged") == 0 && params &&
        g_variant_is_of_type(params, G_VARIANT_TYPE("(sa{sv}as)"))) {
        const char *p_iface = NULL;
        GVariant *changed = NULL;
        GVariant *inv = NULL;
        g_variant_get(params, "(&s@a{sv}@as)", &p_iface, &changed, &inv);
        gboolean relevant = FALSE;
        if (p_iface && changed) {
            GVariantIter it;
            const char *key = NULL;
            GVariant *val = NULL;
            g_variant_iter_init(&it, changed);
            while (g_variant_iter_next(&it, "{&sv}", &key, &val)) {
                g_variant_unref(val);
                if (is_relevant_bt_prop(p_iface, key)) {
                    relevant = TRUE;
                    break;
                }
            }
        }
        if (!relevant && p_iface && inv) {
            GVariantIter it;
            const char *key = NULL;
            g_variant_iter_init(&it, inv);
            while (g_variant_iter_loop(&it, "&s", &key)) {
                if (is_relevant_bt_prop(p_iface, key)) {
                    relevant = TRUE;
                    break;
                }
            }
        }
        if (changed) {
            g_variant_unref(changed);
        }
        if (inv) {
            g_variant_unref(inv);
        }
        if (!relevant) {
            return;
        }
    }
    if (st->bt_debounce_id == 0) {
        st->bt_debounce_id = g_timeout_add_full(G_PRIORITY_DEFAULT,
                                                200, on_bt_debounce_fire,
                                                bt_ref(st), bt_unref);
    }
}

static void on_bt_sys_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    BtState *st = (BtState *)user_data;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_finish(res, &err);
    if (!bus) {
        st->bt_busy = FALSE;
        if (g_atomic_int_get(&st->app->alive)) {
            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "System bus failed");
            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
        }
        if (err) {
            g_error_free(err);
        }
        bt_unref(st);
        return;
    }
    if (g_atomic_int_get(&st->app->alive)) {
        if (!st->sys_bus) {
            st->sys_bus = bus;
        } else {
            g_object_unref(bus);
        }
        if (st->bt_add_sig_id == 0) {
            st->bt_add_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
                "InterfacesAdded", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, bt_ref(st), bt_unref);
        }
        if (st->bt_rem_sig_id == 0) {
            st->bt_rem_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
                "InterfacesRemoved", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, bt_ref(st), bt_unref);
        }
        if (st->bt_prop_sig_id == 0) {
            st->bt_prop_sig_id = g_dbus_connection_signal_subscribe(
                st->sys_bus, "org.bluez", "org.freedesktop.DBus.Properties",
                "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                on_bluez_signal, bt_ref(st), bt_unref);
        }
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bluez_objects_ready, bt_ref(st));
    } else {
        st->bt_busy = FALSE;
        g_object_unref(bus);
    }
    bt_unref(st);
}

static void bt_refresh_all(BtState *st)
{
    if (!st || !g_atomic_int_get(&st->app->alive) || st->bt_busy) {
        return;
    }
    st->bt_busy = TRUE;
    if (st->sys_bus) {
        g_dbus_connection_call(
            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
            on_bluez_objects_ready, bt_ref(st));
    } else {
        g_bus_get(G_BUS_TYPE_SYSTEM, st->bt_cancel, on_bt_sys_bus_ready, bt_ref(st));
    }
}

BtState *bt_module_create(AppState *app, GtkBox *container)
{
    BtState *st = g_new0(BtState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->bt_cancel = g_cancellable_new();

    GtkWidget *bt_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(bt_card, "tui-card");
    gtk_widget_add_css_class(bt_card, "tui-sec-bt");

    GtkWidget *bt_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *bt_title = gtk_label_new("[ BLUETOOTH ]");
    gtk_widget_add_css_class(bt_title, "tui-card-title");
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
    bt_refresh_all(st);
    return st;
}

void bt_module_refresh(BtState *st)
{
    bt_refresh_all(st);
}

void bt_module_destroy(BtState *st)
{
    if (!st) {
        return;
    }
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
    if (st->bt_cancel) {
        g_cancellable_cancel(st->bt_cancel);
    }
    bt_unref(st);
}
