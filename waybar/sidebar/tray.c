#include "sidebar.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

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
    struct TrayState *owner;
} SniItem;

struct TrayState {
    volatile gint refcount;
    AppState *app;
    GCancellable *cancel;

    GDBusConnection *session_bus;
    GDBusNodeInfo *watcher_node;
    guint watcher_owner_id;
    guint watcher_reg_id;
    guint name_watch_id;
    GPtrArray *items;
    GtkWidget *tray_flow;
    GtkWidget *tray_empty_lbl;
    GtkPopover *active_popover;
    GSimpleActionGroup *menu_actions;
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

static void on_sni_item_closure_notify(gpointer data, GClosure *closure)
{
    (void)closure;
    sni_item_unref(data);
}

static TrayState *tray_ref(TrayState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void tray_unref(gpointer ptr)
{
    TrayState *st = (TrayState *)ptr;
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
        g_free(st);
    }
}

static SniItem *find_sni_by_service(TrayState *st, const char *service_id)
{
    for (guint i = 0; i < st->items->len; i++) {
        SniItem *it = (SniItem *)g_ptr_array_index(st->items, i);
        if (strcmp(it->service_id, service_id) == 0) {
            return it;
        }
    }
    return NULL;
}

static void update_tray_empty_hint(TrayState *st)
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
    if (!it->removed && it->owner && g_atomic_int_get(&it->owner->app->alive)) {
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

static void build_gmenu_from_layout(TrayState *st, SniItem *it, GVariant *node, GMenu *target_menu)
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

    TrayState *st = it->owner;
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
    if (it->removed || !it->owner || !it->owner->session_bus) {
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

static void register_sni_item(TrayState *st, const char *arg, const char *sender)
{
    if (!arg || arg[0] == '\0' || !st->session_bus) {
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
    g_signal_connect_data(it->btn, "clicked", G_CALLBACK(on_sni_left_click),
                          sni_item_ref(it), on_sni_item_closure_notify, 0);

    GtkGesture *rclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), 3);
    g_signal_connect_data(rclick, "pressed", G_CALLBACK(on_sni_right_click),
                          sni_item_ref(it), on_sni_item_closure_notify, 0);
    gtk_widget_add_controller(it->btn, GTK_EVENT_CONTROLLER(rclick));

    gtk_flow_box_append(GTK_FLOW_BOX(st->tray_flow), it->btn);

    it->prop_sig_id = g_dbus_connection_signal_subscribe(
        st->session_bus, it->bus_name, "org.kde.StatusNotifierItem",
        NULL, it->obj_path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
        on_sni_signal, sni_item_ref(it), sni_item_unref);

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
    TrayState *st = (TrayState *)user_data;
    if (!g_atomic_int_get(&st->app->alive)) {
        g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_DISCONNECTED, "Closing");
        return;
    }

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
    TrayState *st = (TrayState *)user_data;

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
    TrayState *st = (TrayState *)user_data;
    if (!g_atomic_int_get(&st->app->alive)) {
        return;
    }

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
    TrayState *st = (TrayState *)user_data;
    if (!g_atomic_int_get(&st->app->alive)) {
        return;
    }
    gtk_label_set_text(GTK_LABEL(st->tray_empty_lbl), "SNI watcher owned by another tray");
    gtk_widget_set_visible(st->tray_empty_lbl, TRUE);
}

static void on_watcher_bus_acquired(GDBusConnection *conn, const char *name, gpointer user_data)
{
    (void)name;
    TrayState *st = (TrayState *)user_data;
    if (!g_atomic_int_get(&st->app->alive)) {
        return;
    }
    st->session_bus = g_object_ref(conn);

    st->watcher_reg_id = g_dbus_connection_register_object(
        conn, "/StatusNotifierWatcher", st->watcher_node->interfaces[0],
        &WATCHER_VTABLE, tray_ref(st), tray_unref, NULL);

    st->name_watch_id = g_dbus_connection_signal_subscribe(
        conn, "org.freedesktop.DBus", "org.freedesktop.DBus",
        "NameOwnerChanged", "/org/freedesktop/DBus", NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_name_owner_changed, tray_ref(st), tray_unref);
}

TrayState *tray_module_create(AppState *app, GtkBox *container)
{
    TrayState *st = g_new0(TrayState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->cancel = g_cancellable_new();
    st->items = g_ptr_array_new_with_free_func(sni_item_unref);
    st->watcher_node = g_dbus_node_info_new_for_xml(WATCHER_XML, NULL);

    GtkWidget *tray_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(tray_card, "tui-card");
    gtk_widget_add_css_class(tray_card, "tui-sec-tray");

    GtkWidget *tray_title = gtk_label_new("[ TRAY / STATUS NOTIFIER ]");
    gtk_widget_add_css_class(tray_title, "tui-card-title");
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
    gtk_box_append(container, tray_card);

    st->watcher_owner_id = g_bus_own_name(
        G_BUS_TYPE_SESSION, "org.kde.StatusNotifierWatcher",
        G_BUS_NAME_OWNER_FLAGS_NONE,
        on_watcher_bus_acquired, NULL, on_watcher_name_lost, tray_ref(st), tray_unref);

    return st;
}

void tray_module_destroy(TrayState *st)
{
    if (!st) {
        return;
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
