#include "sidebar.h"

#include <gio/gunixfdlist.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    volatile gint refcount;
    gboolean removed;
    char *service_id;
    char *bus_name;
    char *obj_path;
    char *menu_path;
    guint prop_sig_id;
    GCancellable *cancel;
    GtkWidget *btn;
    GtkWidget *img;
    struct TrayWidgetsState *owner;
} SniItem;

typedef enum {
    PWR_NONE = 0,
    PWR_OFF,
    PWR_REBOOT,
    PWR_LOGOUT
} PendingPowerAction;

struct TrayWidgetsState {
    volatile gint refcount;
    AppState *app;
    GCancellable *cancel;
    gboolean initialized_lazy;

    /* SNI Watcher */
    GDBusConnection *session_bus;
    GDBusConnection *sys_bus;
    GDBusNodeInfo *watcher_node;
    guint watcher_owner_id;
    guint watcher_reg_id;
    guint name_watch_id;
    GPtrArray *items;
    GtkWidget *tray_flow;
    GtkWidget *tray_empty_lbl;
    GtkPopover *active_popover;
    GSimpleActionGroup *menu_actions;

    /* Leftover widgets */
    GtkWidget *weather_lbl;
    GtkWidget *updates_lbl;
    GtkWidget *idle_btn;
    int idle_fd;
    gboolean idle_busy;
    gboolean weather_busy;
    gboolean updates_busy;
    gboolean upgrade_busy;

    /* Power */
    GtkWidget *confirm_box;
    GtkWidget *confirm_lbl;
    PendingPowerAction pending_power;
};

static const char WATCHER_XML[] =
    "<node>"
    "  <interface name='org.kde.StatusNotifierWatcher'>"
    "    <method name='RegisterStatusNotifierItem'>"
    "      <arg type='s' name='service' direction='in'/>"
    "    </method>"
    "    <method name='RegisterStatusNotifierHost'>"
    "      <arg type='s' name='service' direction='in'/>"
    "    </method>"
    "    <property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "    <property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "    <property name='ProtocolVersion' type='i' access='read'/>"
    "    <signal name='StatusNotifierItemRegistered'>"
    "      <arg type='s' name='service'/>"
    "    </signal>"
    "    <signal name='StatusNotifierItemUnregistered'>"
    "      <arg type='s' name='service'/>"
    "    </signal>"
    "    <signal name='StatusNotifierHostRegistered'/>"
    "    <signal name='StatusNotifierHostUnregistered'/>"
    "  </interface>"
    "</node>";

static SniItem *sni_item_ref(SniItem *it)
{
    g_atomic_int_inc(&it->refcount);
    return it;
}

static void sni_item_unref(gpointer ptr)
{
    SniItem *it = (SniItem *)ptr;
    if (!it) {
        return;
    }
    if (g_atomic_int_dec_and_test(&it->refcount)) {
        g_clear_object(&it->cancel);
        g_free(it->service_id);
        g_free(it->bus_name);
        g_free(it->obj_path);
        g_free(it->menu_path);
        g_free(it);
    }
}

static TrayWidgetsState *tray_ref(TrayWidgetsState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void tray_unref(TrayWidgetsState *st)
{
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        g_clear_object(&st->cancel);
        if (st->items) {
            g_ptr_array_free(st->items, TRUE);
        }
        if (st->watcher_node) {
            g_dbus_node_info_unref(st->watcher_node);
        }
        g_clear_object(&st->session_bus);
        g_clear_object(&st->sys_bus);
        g_free(st);
    }
}

static SniItem *find_sni_by_service(TrayWidgetsState *st, const char *service_id)
{
    for (guint i = 0; i < st->items->len; i++) {
        SniItem *it = (SniItem *)g_ptr_array_index(st->items, i);
        if (strcmp(it->service_id, service_id) == 0) {
            return it;
        }
    }
    return NULL;
}

static void update_tray_empty_hint(TrayWidgetsState *st)
{
    gtk_widget_set_visible(st->tray_empty_lbl, st->items->len == 0);
}

static GdkTexture *texture_from_sni_pixmap(GVariant *pixmap_arr)
{
    if (!pixmap_arr || !g_variant_is_of_type(pixmap_arr, G_VARIANT_TYPE("a(iiay)"))) {
        return NULL;
    }

    GVariantIter iter;
    gint32 best_w = 0;
    gint32 best_h = 0;
    GVariant *best_ay = NULL;

    gint32 w = 0;
    gint32 h = 0;
    GVariant *ay = NULL;
    g_variant_iter_init(&iter, pixmap_arr);
    while (g_variant_iter_next(&iter, "(ii@ay)", &w, &h, &ay)) {
        if (w > 0 && w <= 1024 && h > 0 && h <= 1024) {
            if (!best_ay || (w >= 18 && (best_w < 18 || w < best_w))) {
                if (best_ay) {
                    g_variant_unref(best_ay);
                }
                best_w = w;
                best_h = h;
                best_ay = ay;
                continue;
            }
        }
        g_variant_unref(ay);
    }

    if (!best_ay) {
        return NULL;
    }

    gsize nbytes = 0;
    const guchar *raw = g_variant_get_fixed_array(best_ay, &nbytes, 1);
    gsize expected = (gsize)best_w * (gsize)best_h * 4u;
    GdkTexture *tex = NULL;
    if (raw && nbytes == expected) {
        GBytes *bytes = g_bytes_new(raw, nbytes);
        tex = gdk_memory_texture_new(best_w, best_h, GDK_MEMORY_A8R8G8B8, bytes, (gsize)best_w * 4u);
        g_bytes_unref(bytes);
    }
    g_variant_unref(best_ay);
    return tex;
}

static void apply_sni_properties(SniItem *it, GVariant *props_dict)
{
    const char *icon_name = NULL;
    const char *icon_theme_path = NULL;
    const char *menu_path = NULL;
    const char *title = NULL;

    g_variant_lookup(props_dict, "IconName", "&s", &icon_name);
    g_variant_lookup(props_dict, "IconThemePath", "&s", &icon_theme_path);
    g_variant_lookup(props_dict, "Menu", "&o", &menu_path);
    g_variant_lookup(props_dict, "Title", "&s", &title);

    g_free(it->menu_path);
    if (menu_path && menu_path[0] != '\0') {
        it->menu_path = g_strdup(menu_path);
    } else {
        it->menu_path = NULL;
    }

    const char *tip_text = title;
    GVariant *tt_v = g_variant_lookup_value(props_dict, "ToolTip", NULL);
    if (tt_v) {
        if (g_variant_is_of_type(tt_v, G_VARIANT_TYPE("(sa(iiay)ss)"))) {
            const char *t_title = NULL;
            const char *t_desc = NULL;
            g_variant_get(tt_v, "(&s@a(iiay)&s&s)", NULL, NULL, &t_title, &t_desc);
            if (t_title && t_title[0] != '\0') {
                tip_text = t_title;
            }
        }
        g_variant_unref(tt_v);
    }
    if (tip_text && tip_text[0] != '\0') {
        gtk_widget_set_tooltip_text(it->btn, tip_text);
    }

    gboolean icon_set = FALSE;
    if (icon_name && icon_name[0] != '\0') {
        if (icon_name[0] == '/' && g_file_test(icon_name, G_FILE_TEST_IS_REGULAR)) {
            GFile *gf = g_file_new_for_path(icon_name);
            GdkTexture *tex = gdk_texture_new_from_file(gf, NULL);
            g_object_unref(gf);
            if (tex) {
                gtk_image_set_from_paintable(GTK_IMAGE(it->img), GDK_PAINTABLE(tex));
                g_object_unref(tex);
                icon_set = TRUE;
            }
        } else {
            if (icon_theme_path && icon_theme_path[0] != '\0') {
                GtkIconTheme *custom = gtk_icon_theme_new();
                gtk_icon_theme_add_search_path(custom, icon_theme_path);
                if (gtk_icon_theme_has_icon(custom, icon_name)) {
                    GtkIconPaintable *p = gtk_icon_theme_lookup_icon(custom, icon_name, NULL, 16, 1, GTK_TEXT_DIR_NONE, 0);
                    if (p) {
                        gtk_image_set_from_paintable(GTK_IMAGE(it->img), GDK_PAINTABLE(p));
                        g_object_unref(p);
                        icon_set = TRUE;
                    }
                }
                g_object_unref(custom);
            }
            if (!icon_set) {
                GdkDisplay *disp = gdk_display_get_default();
                if (disp) {
                    GtkIconTheme *def = gtk_icon_theme_get_for_display(disp);
                    if (gtk_icon_theme_has_icon(def, icon_name)) {
                        gtk_image_set_from_icon_name(GTK_IMAGE(it->img), icon_name);
                        icon_set = TRUE;
                    }
                }
            }
        }
    }

    if (!icon_set) {
        GVariant *pix = g_variant_lookup_value(props_dict, "IconPixmap", NULL);
        if (pix) {
            GdkTexture *tex = texture_from_sni_pixmap(pix);
            if (tex) {
                gtk_image_set_from_paintable(GTK_IMAGE(it->img), GDK_PAINTABLE(tex));
                g_object_unref(tex);
                icon_set = TRUE;
            }
            g_variant_unref(pix);
        }
    }

    if (!icon_set) {
        gtk_image_set_from_icon_name(GTK_IMAGE(it->img), "application-x-executable");
    }
}

static void on_sni_props_fetched(GObject *src, GAsyncResult *res, gpointer user_data)
{
    SniItem *it = (SniItem *)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!reply) {
        if (err) {
            g_error_free(err);
        }
        sni_item_unref(it);
        return;
    }

    if (!it->removed && it->owner && g_atomic_int_get(&it->owner->app->alive)) {
        GVariant *dict = NULL;
        g_variant_get(reply, "(@a{sv})", &dict);
        if (dict) {
            apply_sni_properties(it, dict);
            g_variant_unref(dict);
        }
    }
    g_variant_unref(reply);
    sni_item_unref(it);
}

static void fetch_sni_props(SniItem *it)
{
    if (it->removed || !it->owner || !it->owner->session_bus) {
        return;
    }
    g_dbus_connection_call(
        it->owner->session_bus,
        it->bus_name,
        it->obj_path,
        "org.freedesktop.DBus.Properties",
        "GetAll",
        g_variant_new("(s)", "org.kde.StatusNotifierItem"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        it->cancel,
        on_sni_props_fetched,
        sni_item_ref(it));
}

typedef struct {
    SniItem *it;
    char *menu_path;
} SniMenuReq;

static void free_sni_menu_req(SniMenuReq *req)
{
    g_free(req->menu_path);
    sni_item_unref(req->it);
    g_free(req);
}

static void on_sni_signal(GDBusConnection *conn,
                          const char *sender, const char *path,
                          const char *iface, const char *sig,
                          GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)sig;
    (void)params;
    SniItem *it = (SniItem *)user_data;
    if (it->owner && g_atomic_int_get(&it->owner->app->alive)) {
        fetch_sni_props(it);
    }
}

typedef struct {
    GDBusConnection *bus;
    GCancellable *cancel;
    char *bus_name;
    char *menu_path;
    gint32 item_id;
} MenuActionPayload;

static void free_menu_payload(gpointer p, GClosure *closure)
{
    (void)closure;
    MenuActionPayload *mp = (MenuActionPayload *)p;
    g_clear_object(&mp->bus);
    g_clear_object(&mp->cancel);
    g_free(mp->bus_name);
    g_free(mp->menu_path);
    g_free(mp);
}

static void on_dbusmenu_action_activated(GSimpleAction *action, GVariant *param, gpointer user_data)
{
    (void)action;
    (void)param;
    MenuActionPayload *mp = (MenuActionPayload *)user_data;
    if (!mp->bus || (mp->cancel && g_cancellable_is_cancelled(mp->cancel))) {
        return;
    }

    g_dbus_connection_call(
        mp->bus,
        mp->bus_name,
        mp->menu_path,
        "com.canonical.dbusmenu",
        "Event",
        g_variant_new("(isvu)", mp->item_id, "clicked", g_variant_new_int32(0), (guint32)time(NULL)),
        NULL,
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        mp->cancel,
        NULL,
        NULL);
}

static void strip_dbusmenu_mnemonic(const char *src, char *dst, size_t cap)
{
    size_t w = 0;
    for (size_t i = 0; src[i] != '\0' && w + 1 < cap; i++) {
        if (src[i] == '_') {
            if (src[i + 1] == '_') {
                dst[w++] = '_';
                i++;
            }
            continue;
        }
        dst[w++] = src[i];
    }
    dst[w] = '\0';
}

static void build_gmenu_from_layout(TrayWidgetsState *st, SniItem *it, GVariant *node, GMenu *target_menu)
{
    gint32 id = 0;
    GVariant *props = NULL;
    GVariant *children = NULL;
    g_variant_get(node, "(i@a{sv}@av)", &id, &props, &children);

    GMenu *current_sec = g_menu_new();
    GVariantIter iter;
    GVariant *child_wrap = NULL;
    g_variant_iter_init(&iter, children);

    while (g_variant_iter_next(&iter, "v", &child_wrap)) {
        if (!g_variant_is_of_type(child_wrap, G_VARIANT_TYPE("(ia{sv}av)"))) {
            g_variant_unref(child_wrap);
            continue;
        }

        gint32 cid = 0;
        GVariant *cprops = NULL;
        GVariant *cchildren = NULL;
        g_variant_get(child_wrap, "(i@a{sv}@av)", &cid, &cprops, &cchildren);

        gboolean visible = TRUE;
        gboolean enabled = TRUE;
        const char *type = NULL;
        const char *label = NULL;
        const char *disp = NULL;

        g_variant_lookup(cprops, "visible", "b", &visible);
        g_variant_lookup(cprops, "enabled", "b", &enabled);
        g_variant_lookup(cprops, "type", "&s", &type);
        g_variant_lookup(cprops, "label", "&s", &label);
        g_variant_lookup(cprops, "children-display", "&s", &disp);

        if (visible) {
            if (type && strcmp(type, "separator") == 0) {
                if (g_menu_model_get_n_items(G_MENU_MODEL(current_sec)) > 0) {
                    g_menu_append_section(target_menu, NULL, G_MENU_MODEL(current_sec));
                    g_object_unref(current_sec);
                    current_sec = g_menu_new();
                }
            } else if (label && label[0] != '\0') {
                char clean_lbl[128];
                strip_dbusmenu_mnemonic(label, clean_lbl, sizeof(clean_lbl));

                if (disp && strcmp(disp, "submenu") == 0 && g_variant_n_children(cchildren) > 0) {
                    GMenu *sub = g_menu_new();
                    build_gmenu_from_layout(st, it, child_wrap, sub);
                    g_menu_append_submenu(current_sec, clean_lbl, G_MENU_MODEL(sub));
                    g_object_unref(sub);
                } else {
                    char act_name[48];
                    snprintf(act_name, sizeof(act_name), "item_%d", cid);

                    GSimpleAction *act = g_simple_action_new(act_name, NULL);
                    g_simple_action_set_enabled(act, enabled);

                    MenuActionPayload *mp = g_new0(MenuActionPayload, 1);
                    mp->bus = g_object_ref(st->session_bus);
                    mp->cancel = g_object_ref(st->cancel);
                    mp->bus_name = g_strdup(it->bus_name);
                    mp->menu_path = g_strdup(it->menu_path);
                    mp->item_id = cid;
                    g_signal_connect_data(act, "activate", G_CALLBACK(on_dbusmenu_action_activated),
                                          mp, free_menu_payload, 0);
                    g_action_map_add_action(G_ACTION_MAP(st->menu_actions), G_ACTION(act));
                    g_object_unref(act);

                    char full_act[64];
                    snprintf(full_act, sizeof(full_act), "sni.%s", act_name);
                    g_menu_append(current_sec, clean_lbl, full_act);
                }
            }
        }

        g_variant_unref(cprops);
        g_variant_unref(cchildren);
        g_variant_unref(child_wrap);
    }

    if (g_menu_model_get_n_items(G_MENU_MODEL(current_sec)) > 0) {
        g_menu_append_section(target_menu, NULL, G_MENU_MODEL(current_sec));
    }
    g_object_unref(current_sec);
    g_variant_unref(props);
    g_variant_unref(children);
}

static void on_dbusmenu_layout_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    SniMenuReq *req = (SniMenuReq *)user_data;
    SniItem *it = req->it;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (!reply) {
        if (err) {
            g_error_free(err);
        }
        free_sni_menu_req(req);
        return;
    }

    if (it->removed || !it->owner || !g_atomic_int_get(&it->owner->app->alive)) {
        g_variant_unref(reply);
        free_sni_menu_req(req);
        return;
    }

    TrayWidgetsState *st = it->owner;
    if (st->active_popover) {
        gtk_widget_unparent(GTK_WIDGET(st->active_popover));
        st->active_popover = NULL;
    }
    if (st->menu_actions) {
        g_object_unref(st->menu_actions);
    }
    st->menu_actions = g_simple_action_group_new();
    gtk_widget_insert_action_group(it->btn, "sni", G_ACTION_GROUP(st->menu_actions));

    guint32 rev = 0;
    GVariant *root_node = NULL;
    g_variant_get(reply, "(u@(ia{sv}av))", &rev, &root_node);

    GMenu *menu = g_menu_new();
    if (root_node) {
        build_gmenu_from_layout(st, it, root_node, menu);
        g_variant_unref(root_node);
    }
    g_variant_unref(reply);

    if (g_menu_model_get_n_items(G_MENU_MODEL(menu)) > 0) {
        GtkWidget *pop = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
        gtk_widget_add_css_class(pop, "tui-popover");
        gtk_widget_set_parent(pop, it->btn);
        st->active_popover = GTK_POPOVER(pop);
        gtk_popover_popup(st->active_popover);
    }
    g_object_unref(menu);
    free_sni_menu_req(req);
}

static void on_about_to_show_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    SniMenuReq *req = (SniMenuReq *)user_data;
    SniItem *it = req->it;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));
    if (reply) {
        g_variant_unref(reply);
    }
    if (err) {
        g_error_free(err);
    }

    if (cancelled || it->removed || !it->owner || !it->owner->session_bus ||
        !g_atomic_int_get(&it->owner->app->alive)) {
        free_sni_menu_req(req);
        return;
    }

    const char *props[] = {NULL};
    g_dbus_connection_call(
        it->owner->session_bus, it->bus_name, req->menu_path,
        "com.canonical.dbusmenu", "GetLayout",
        g_variant_new("(ii^as)", 0, -1, props),
        G_VARIANT_TYPE("(u(ia{sv}av))"),
        G_DBUS_CALL_FLAGS_NONE, 2000, it->cancel,
        on_dbusmenu_layout_ready, req);
}

static void on_sni_left_click(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    SniItem *it = (SniItem *)user_data;
    if (it->removed || !it->owner || !it->owner->session_bus) {
        return;
    }
    g_dbus_connection_call(
        it->owner->session_bus, it->bus_name, it->obj_path,
        "org.kde.StatusNotifierItem", "Activate",
        g_variant_new("(ii)", 0, 0), NULL,
        G_DBUS_CALL_FLAGS_NONE, 1500, it->cancel, NULL, NULL);
}

static void on_sni_right_click(GtkGestureClick *g, int n_press, double x, double y, gpointer user_data)
{
    (void)g;
    (void)n_press;
    (void)x;
    (void)y;
    SniItem *it = (SniItem *)user_data;
    if (!it->owner || !it->owner->session_bus) {
        return;
    }

    if (it->menu_path && it->menu_path[0] != '\0') {
        SniMenuReq *req = g_new0(SniMenuReq, 1);
        req->it = sni_item_ref(it);
        req->menu_path = g_strdup(it->menu_path);

        g_dbus_connection_call(
            it->owner->session_bus, it->bus_name, req->menu_path,
            "com.canonical.dbusmenu", "AboutToShow",
            g_variant_new("(i)", 0), G_VARIANT_TYPE("(b)"),
            G_DBUS_CALL_FLAGS_NONE, 500, it->cancel,
            on_about_to_show_done, req);
    } else {
        g_dbus_connection_call(
            it->owner->session_bus, it->bus_name, it->obj_path,
            "org.kde.StatusNotifierItem", "ContextMenu",
            g_variant_new("(ii)", 0, 0), NULL,
            G_DBUS_CALL_FLAGS_NONE, 1500, it->cancel, NULL, NULL);
    }
}

static void register_sni_item(TrayWidgetsState *st, const char *arg, const char *sender)
{
    if (!arg || arg[0] == '\0') {
        return;
    }

    char *bus_name = NULL;
    char *obj_path = NULL;
    if (arg[0] == '/') {
        if (!sender || !g_dbus_is_name(sender)) {
            return;
        }
        bus_name = g_strdup(sender);
        obj_path = g_strdup(arg);
    } else {
        if (!g_dbus_is_name(arg)) {
            return;
        }
        bus_name = g_strdup(arg);
        obj_path = g_strdup("/StatusNotifierItem");
    }
    if (!g_variant_is_object_path(obj_path)) {
        g_free(bus_name);
        g_free(obj_path);
        return;
    }

    char *service_id = g_strdup_printf("%s%s", bus_name, obj_path);
    if (find_sni_by_service(st, service_id)) {
        g_free(service_id);
        g_free(bus_name);
        g_free(obj_path);
        return;
    }

    SniItem *it = g_new0(SniItem, 1);
    g_atomic_int_set(&it->refcount, 1);
    it->owner = st;
    it->cancel = g_cancellable_new();
    it->service_id = service_id;
    it->bus_name = bus_name;
    it->obj_path = obj_path;

    it->img = gtk_image_new_from_icon_name("application-x-executable");
    gtk_image_set_pixel_size(GTK_IMAGE(it->img), 16);

    it->btn = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(it->btn), it->img);
    gtk_widget_add_css_class(it->btn, "tui-tray-btn");
    g_signal_connect(it->btn, "clicked", G_CALLBACK(on_sni_left_click), it);

    GtkGesture *rclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), 3);
    g_signal_connect(rclick, "pressed", G_CALLBACK(on_sni_right_click), it);
    gtk_widget_add_controller(it->btn, GTK_EVENT_CONTROLLER(rclick));

    gtk_flow_box_append(GTK_FLOW_BOX(st->tray_flow), it->btn);

    it->prop_sig_id = g_dbus_connection_signal_subscribe(
        st->session_bus, it->bus_name, "org.kde.StatusNotifierItem",
        NULL, it->obj_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        on_sni_signal, it, NULL);

    g_ptr_array_add(st->items, it);
    update_tray_empty_hint(st);
    fetch_sni_props(it);

    g_dbus_connection_emit_signal(
        st->session_bus, NULL, "/StatusNotifierWatcher",
        "org.kde.StatusNotifierWatcher", "StatusNotifierItemRegistered",
        g_variant_new("(s)", it->service_id), NULL);
}

static void on_watcher_method(GDBusConnection *conn, const char *sender, const char *path,
                              const char *iface, const char *method, GVariant *params,
                              GDBusMethodInvocation *inv, gpointer user_data)
{
    (void)conn;
    (void)path;
    (void)iface;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;

    if (strcmp(method, "RegisterStatusNotifierItem") == 0) {
        const char *service = NULL;
        g_variant_get(params, "(&s)", &service);
        register_sni_item(st, service, sender);
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }

    if (strcmp(method, "RegisterStatusNotifierHost") == 0) {
        g_dbus_connection_emit_signal(
            st->session_bus, NULL, "/StatusNotifierWatcher",
            "org.kde.StatusNotifierWatcher", "StatusNotifierHostRegistered",
            NULL, NULL);
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }

    g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method");
}

static GVariant *on_watcher_get_prop(GDBusConnection *conn, const char *sender, const char *path,
                                     const char *iface, const char *prop, GError **err, gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)err;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;

    if (strcmp(prop, "RegisteredStatusNotifierItems") == 0) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (guint i = 0; i < st->items->len; i++) {
            SniItem *it = (SniItem *)g_ptr_array_index(st->items, i);
            g_variant_builder_add(&b, "s", it->service_id);
        }
        return g_variant_builder_end(&b);
    }
    if (strcmp(prop, "IsStatusNotifierHostRegistered") == 0) {
        return g_variant_new_boolean(TRUE);
    }
    if (strcmp(prop, "ProtocolVersion") == 0) {
        return g_variant_new_int32(0);
    }
    return NULL;
}

static const GDBusInterfaceVTable WATCHER_VTABLE = {
    .method_call = on_watcher_method,
    .get_property = on_watcher_get_prop,
    .set_property = NULL
};

static void on_name_owner_changed(GDBusConnection *conn, const char *sender,
                                  const char *path, const char *iface,
                                  const char *sig, GVariant *params,
                                  gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)sig;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;

    const char *name = NULL;
    const char *old_owner = NULL;
    const char *new_owner = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);

    if (new_owner && new_owner[0] != '\0') {
        return;
    }

    for (gint i = (gint)st->items->len - 1; i >= 0; i--) {
        SniItem *it = (SniItem *)g_ptr_array_index(st->items, (guint)i);
        if (strcmp(it->bus_name, name) == 0) {
            char *removed_id = g_strdup(it->service_id);
            it->removed = TRUE;
            g_cancellable_cancel(it->cancel);
            if (st->session_bus && it->prop_sig_id != 0) {
                g_dbus_connection_signal_unsubscribe(st->session_bus, it->prop_sig_id);
                it->prop_sig_id = 0;
            }
            if (st->active_popover && gtk_widget_get_parent(GTK_WIDGET(st->active_popover)) == it->btn) {
                gtk_widget_unparent(GTK_WIDGET(st->active_popover));
                st->active_popover = NULL;
            }
            gtk_widget_insert_action_group(it->btn, "sni", NULL);
            GtkWidget *flow_child = gtk_widget_get_parent(it->btn);
            if (flow_child) {
                gtk_flow_box_remove(GTK_FLOW_BOX(st->tray_flow), flow_child);
            }
            it->owner = NULL;
            g_ptr_array_remove_index(st->items, (guint)i);
            g_dbus_connection_emit_signal(
                st->session_bus, NULL, "/StatusNotifierWatcher",
                "org.kde.StatusNotifierWatcher", "StatusNotifierItemUnregistered",
                g_variant_new("(s)", removed_id), NULL);
            g_free(removed_id);
        }
    }
    update_tray_empty_hint(st);
}

static void on_watcher_name_lost(GDBusConnection *conn, const char *name, gpointer user_data)
{
    (void)conn;
    (void)name;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
    gtk_label_set_text(GTK_LABEL(st->tray_empty_lbl), "SNI watcher owned by another tray");
    gtk_widget_set_visible(st->tray_empty_lbl, TRUE);
}

static void on_watcher_bus_acquired(GDBusConnection *conn, const char *name, gpointer user_data)
{
    (void)name;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
    st->session_bus = g_object_ref(conn);

    st->watcher_reg_id = g_dbus_connection_register_object(
        conn, "/StatusNotifierWatcher", st->watcher_node->interfaces[0],
        &WATCHER_VTABLE, st, NULL, NULL);

    st->name_watch_id = g_dbus_connection_signal_subscribe(
        conn, "org.freedesktop.DBus", "org.freedesktop.DBus",
        "NameOwnerChanged", "/org/freedesktop/DBus", NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_name_owner_changed, st, NULL);
}

/* ---------------- Leftover Modules: Weather, Updates, Idle Inhibitor ---------------- */

typedef struct {
    TrayWidgetsState *st;
    char *text;
} WeatherRes;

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
    if (strlen(s) > 72) {
        s[0] = '\0';
    }
}

static void on_weather_task_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    WeatherRes *wr = (WeatherRes *)user_data;
    TrayWidgetsState *st = wr->st;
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
    tray_unref(st);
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

static void trigger_weather_refresh(TrayWidgetsState *st)
{
    if (st->weather_busy) {
        return;
    }
    st->weather_busy = TRUE;
    WeatherRes *wr = g_new0(WeatherRes, 1);
    wr->st = tray_ref(st);
    GTask *task = g_task_new(NULL, st->cancel, on_weather_task_done, wr);
    g_task_set_task_data(task, wr, NULL);
    g_task_run_in_thread(task, weather_task_thread);
    g_object_unref(task);
}

static void on_weather_refresh_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    trigger_weather_refresh((TrayWidgetsState *)d);
}

static void on_updates_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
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
            tray_unref(st);
            return;
        }
    }

    if (!g_atomic_int_get(&st->app->alive)) {
        g_free(out);
        tray_unref(st);
        return;
    }

    st->updates_busy = FALSE;
    char msg[64];
    if (ok && rc == 0 && out) {
        int lines = 0;
        for (const char *p = out; *p; p++) {
            if (*p == '\n') {
                lines++;
            }
        }
        snprintf(msg, sizeof(msg), "󰚰 Updates: %d", lines);
        gtk_widget_remove_css_class(st->updates_lbl, "tui-ok");
        gtk_widget_add_css_class(st->updates_lbl, "tui-warn");
    } else if (ok && rc == 2) {
        snprintf(msg, sizeof(msg), "󰚰 Updates: 0");
        gtk_widget_remove_css_class(st->updates_lbl, "tui-warn");
        gtk_widget_add_css_class(st->updates_lbl, "tui-ok");
    } else {
        snprintf(msg, sizeof(msg), "󰚰 Updates: ?");
        gtk_widget_remove_css_class(st->updates_lbl, "tui-ok");
        gtk_widget_add_css_class(st->updates_lbl, "tui-warn");
    }
    gtk_label_set_text(GTK_LABEL(st->updates_lbl), msg);
    g_free(out);
    tray_unref(st);
}

static void trigger_updates_refresh(TrayWidgetsState *st)
{
    if (st->updates_busy) {
        return;
    }
    const char *argv[] = {"checkupdates", NULL};
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    if (!proc) {
        gtk_label_set_text(GTK_LABEL(st->updates_lbl), "󰚰 Updates: N/A");
        return;
    }
    st->updates_busy = TRUE;
    g_subprocess_communicate_utf8_async(proc, NULL, st->cancel, on_updates_done, tray_ref(st));
}

static void on_upgrade_exited(GObject *src, GAsyncResult *res, gpointer user_data)
{
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
    GSubprocess *proc = G_SUBPROCESS(src);
    g_subprocess_wait_finish(proc, res, NULL);
    g_object_unref(proc);
    if (g_atomic_int_get(&st->app->alive)) {
        st->upgrade_busy = FALSE;
        trigger_updates_refresh(st);
    }
    tray_unref(st);
}

static void on_upgrade_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    TrayWidgetsState *st = (TrayWidgetsState *)d;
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
        g_subprocess_wait_async(proc, st->cancel, on_upgrade_exited, tray_ref(st));
    }
}

static void on_idle_inhibit_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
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
                st->idle_fd = fd;
                gtk_button_set_label(GTK_BUTTON(st->idle_btn), "󰈈 IDLE: ON");
                ui_set_label_class(st->idle_btn, "tui-btn-danger", NULL, TRUE);
            }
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
    tray_unref(st);
}

static void on_idle_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
    GError *err = NULL;
    GDBusConnection *sys = g_bus_get_finish(res, &err);
    if (!sys) {
        if (g_atomic_int_get(&st->app->alive)) {
            st->idle_busy = FALSE;
        }
        if (err) {
            g_error_free(err);
        }
        tray_unref(st);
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
            on_idle_inhibit_done, tray_ref(st));
    } else {
        g_object_unref(sys);
    }
    tray_unref(st);
}

static void on_idle_toggle_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    TrayWidgetsState *st = (TrayWidgetsState *)d;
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
            on_idle_inhibit_done, tray_ref(st));
    } else {
        g_bus_get(G_BUS_TYPE_SYSTEM, st->cancel, on_idle_bus_ready, tray_ref(st));
    }
}

/* ---------------- Power Actions with Inline Confirmation ---------------- */

static void show_power_confirm(TrayWidgetsState *st, PendingPowerAction act, const char *msg)
{
    st->pending_power = act;
    gtk_label_set_text(GTK_LABEL(st->confirm_lbl), msg);
    gtk_widget_set_visible(st->confirm_box, TRUE);
}

static void on_pwr_off_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    show_power_confirm((TrayWidgetsState *)d, PWR_OFF, "Confirm power off?");
}

static void on_pwr_reboot_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    show_power_confirm((TrayWidgetsState *)d, PWR_REBOOT, "Confirm reboot?");
}

static void on_pwr_suspend_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    (void)d;
    const char *argv[] = {"systemctl", "suspend", NULL};
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    if (proc) {
        g_object_unref(proc);
    }
}

static void on_pwr_logout_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    show_power_confirm((TrayWidgetsState *)d, PWR_LOGOUT, "Confirm Hyprland exit?");
}

static void on_pwr_confirm_yes(GtkButton *b, gpointer d)
{
    (void)b;
    TrayWidgetsState *st = (TrayWidgetsState *)d;
    PendingPowerAction act = st->pending_power;
    st->pending_power = PWR_NONE;
    gtk_widget_set_visible(st->confirm_box, FALSE);

    const char *argv_off[] = {"systemctl", "poweroff", NULL};
    const char *argv_reb[] = {"systemctl", "reboot", NULL};
    const char *argv_out[] = {"hyprctl", "dispatch", "exit", NULL};

    const char *const *target = NULL;
    if (act == PWR_OFF) {
        target = argv_off;
    } else if (act == PWR_REBOOT) {
        target = argv_reb;
    } else if (act == PWR_LOGOUT) {
        target = argv_out;
    }

    if (target) {
        GSubprocess *proc = g_subprocess_newv(target, G_SUBPROCESS_FLAGS_NONE, NULL);
        if (proc) {
            g_object_unref(proc);
        }
    }
}

static void on_pwr_confirm_no(GtkButton *b, gpointer d)
{
    (void)b;
    TrayWidgetsState *st = (TrayWidgetsState *)d;
    st->pending_power = PWR_NONE;
    gtk_widget_set_visible(st->confirm_box, FALSE);
}

TrayWidgetsState *tray_widgets_create(AppState *app, GtkBox *top_container, GtkBox *bottom_container)
{
    TrayWidgetsState *st = g_new0(TrayWidgetsState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->idle_fd = -1;
    st->cancel = g_cancellable_new();
    st->items = g_ptr_array_new_with_free_func(sni_item_unref);
    st->watcher_node = g_dbus_node_info_new_for_xml(WATCHER_XML, NULL);

    /* ---- Top Card: System Tray ---- */
    GtkWidget *tray_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(tray_card, "tui-card");

    GtkWidget *tray_title = gtk_label_new("[ TRAY / STATUS NOTIFIER ]");
    gtk_widget_add_css_class(tray_title, "tui-card-title");
    gtk_widget_add_css_class(tray_title, "tui-sec-tray");
    gtk_label_set_xalign(GTK_LABEL(tray_title), 0.0f);
    gtk_box_append(GTK_BOX(tray_card), tray_title);

    st->tray_empty_lbl = gtk_label_new("No active tray icons");
    gtk_widget_add_css_class(st->tray_empty_lbl, "tui-dim");
    gtk_label_set_xalign(GTK_LABEL(st->tray_empty_lbl), 0.0f);
    gtk_box_append(GTK_BOX(tray_card), st->tray_empty_lbl);

    st->tray_flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(st->tray_flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(st->tray_flow), 6);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(st->tray_flow), 10);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(st->tray_flow), 6);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(st->tray_flow), 6);
    gtk_box_append(GTK_BOX(tray_card), st->tray_flow);
    gtk_box_append(top_container, tray_card);

    st->watcher_owner_id = g_bus_own_name(
        G_BUS_TYPE_SESSION, "org.kde.StatusNotifierWatcher",
        G_BUS_NAME_OWNER_FLAGS_NONE,
        on_watcher_bus_acquired, NULL, on_watcher_name_lost, st, NULL);

    /* ---- Bottom Card 1: Leftover Modules ---- */
    GtkWidget *extra_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(extra_card, "tui-card");

    GtkWidget *extra_title = gtk_label_new("[ EXTRA ]");
    gtk_widget_add_css_class(extra_title, "tui-card-title");
    gtk_widget_add_css_class(extra_title, "tui-sec-extra");
    gtk_label_set_xalign(GTK_LABEL(extra_title), 0.0f);
    gtk_box_append(GTK_BOX(extra_card), extra_title);

    /* Weather row */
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

    /* Updates row */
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

    /* Idle inhibitor */
    st->idle_btn = gtk_button_new_with_label("󰈉 IDLE: OFF");
    gtk_widget_add_css_class(st->idle_btn, "tui-btn");
    g_signal_connect(st->idle_btn, "clicked", G_CALLBACK(on_idle_toggle_clicked), st);
    gtk_box_append(GTK_BOX(extra_card), st->idle_btn);

    gtk_box_append(bottom_container, extra_card);

    /* ---- Bottom Card 2: Power Session ---- */
    GtkWidget *pwr_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(pwr_card, "tui-card");

    GtkWidget *pwr_title = gtk_label_new("[ POWER ]");
    gtk_widget_add_css_class(pwr_title, "tui-card-title");
    gtk_widget_add_css_class(pwr_title, "tui-sec-pwr");
    gtk_label_set_xalign(GTK_LABEL(pwr_title), 0.0f);
    gtk_box_append(GTK_BOX(pwr_card), pwr_title);

    GtkWidget *pwr_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *btn_off = gtk_button_new_with_label("󰐥 OFF");
    GtkWidget *btn_reb = gtk_button_new_with_label("󰜉 REBOOT");
    GtkWidget *btn_sus = gtk_button_new_with_label(" SUSPEND");
    GtkWidget *btn_out = gtk_button_new_with_label("󰍃 LOGOUT");

    GtkWidget *pbtns[] = {btn_off, btn_reb, btn_sus, btn_out};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(pbtns[i], "tui-btn");
        gtk_widget_set_hexpand(pbtns[i], TRUE);
        gtk_box_append(GTK_BOX(pwr_row), pbtns[i]);
    }
    gtk_widget_add_css_class(btn_off, "tui-btn-danger");
    gtk_widget_add_css_class(btn_reb, "tui-btn-warn");
    gtk_widget_add_css_class(btn_sus, "tui-btn-accent");
    gtk_widget_add_css_class(btn_out, "tui-btn-warn");

    g_signal_connect(btn_off, "clicked", G_CALLBACK(on_pwr_off_clicked), st);
    g_signal_connect(btn_reb, "clicked", G_CALLBACK(on_pwr_reboot_clicked), st);
    g_signal_connect(btn_sus, "clicked", G_CALLBACK(on_pwr_suspend_clicked), st);
    g_signal_connect(btn_out, "clicked", G_CALLBACK(on_pwr_logout_clicked), st);

    gtk_box_append(GTK_BOX(pwr_card), pwr_row);

    st->confirm_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(st->confirm_box, "tui-subbox");
    st->confirm_lbl = gtk_label_new("Confirm?");
    gtk_widget_add_css_class(st->confirm_lbl, "tui-err");
    gtk_widget_set_hexpand(st->confirm_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->confirm_lbl), 0.0f);
    GtkWidget *yes_btn = gtk_button_new_with_label("[YES]");
    GtkWidget *no_btn = gtk_button_new_with_label("[NO]");
    gtk_widget_add_css_class(yes_btn, "tui-btn");
    gtk_widget_add_css_class(yes_btn, "tui-btn-danger");
    gtk_widget_add_css_class(no_btn, "tui-btn");
    g_signal_connect(yes_btn, "clicked", G_CALLBACK(on_pwr_confirm_yes), st);
    g_signal_connect(no_btn, "clicked", G_CALLBACK(on_pwr_confirm_no), st);

    gtk_box_append(GTK_BOX(st->confirm_box), st->confirm_lbl);
    gtk_box_append(GTK_BOX(st->confirm_box), yes_btn);
    gtk_box_append(GTK_BOX(st->confirm_box), no_btn);
    gtk_widget_set_visible(st->confirm_box, FALSE);
    gtk_box_append(GTK_BOX(pwr_card), st->confirm_box);

    gtk_box_append(bottom_container, pwr_card);

    return st;
}

void tray_widgets_set_active(TrayWidgetsState *st, gboolean active)
{
    if (!st) {
        return;
    }
    if (active) {
        if (!st->initialized_lazy) {
            st->initialized_lazy = TRUE;
            trigger_weather_refresh(st);
            trigger_updates_refresh(st);
        }
    } else if (st->active_popover) {
        gtk_popover_popdown(st->active_popover);
    }
}

void tray_widgets_refresh_slow(TrayWidgetsState *st)
{
    if (!st) {
        return;
    }
    trigger_weather_refresh(st);
    trigger_updates_refresh(st);
}

void tray_widgets_destroy(TrayWidgetsState *st)
{
    if (!st) {
        return;
    }

    if (st->idle_fd >= 0) {
        close(st->idle_fd);
        st->idle_fd = -1;
    }
    if (st->active_popover) {
        gtk_widget_unparent(GTK_WIDGET(st->active_popover));
        st->active_popover = NULL;
    }
    if (st->menu_actions) {
        g_object_unref(st->menu_actions);
        st->menu_actions = NULL;
    }
    if (st->session_bus && st->name_watch_id != 0) {
        g_dbus_connection_signal_unsubscribe(st->session_bus, st->name_watch_id);
        st->name_watch_id = 0;
    }
    if (st->session_bus && st->watcher_reg_id != 0) {
        g_dbus_connection_unregister_object(st->session_bus, st->watcher_reg_id);
        st->watcher_reg_id = 0;
    }
    if (st->watcher_owner_id != 0) {
        g_bus_unown_name(st->watcher_owner_id);
        st->watcher_owner_id = 0;
    }
    if (st->items) {
        for (guint i = 0; i < st->items->len; i++) {
            SniItem *it = (SniItem *)g_ptr_array_index(st->items, i);
            it->removed = TRUE;
            g_cancellable_cancel(it->cancel);
            if (st->session_bus && it->prop_sig_id != 0) {
                g_dbus_connection_signal_unsubscribe(st->session_bus, it->prop_sig_id);
                it->prop_sig_id = 0;
            }
            if (it->btn) {
                gtk_widget_insert_action_group(it->btn, "sni", NULL);
            }
            it->owner = NULL;
        }
    }
    if (st->cancel) {
        g_cancellable_cancel(st->cancel);
    }
    tray_unref(st);
}
