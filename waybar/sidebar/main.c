#include "sidebar.h"

#include <curl/curl.h>
#include <glib/gstdio.h>
#include <glib-unix.h>

#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    gsize size;
    gsize cap;
    gsize max_bytes;
    GCancellable *cancel;
    volatile gint *alive;
} CurlMemBuf;

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    CurlMemBuf *buf = (CurlMemBuf *)userdata;
    if (size != 0 && nmemb > SIZE_MAX / size) { return 0; }

    gsize chunk = size * nmemb;
    if (chunk == 0) { return 0; }
    if (chunk > buf->max_bytes - buf->size) { return 0; }

    if (buf->size + chunk + 1 > buf->cap) {
        gsize new_cap = buf->cap;
        if (new_cap == 0) {
            new_cap = 4096;
        }
        while (new_cap < buf->size + chunk + 1) {
            if (new_cap > buf->max_bytes / 2) {
                new_cap = buf->max_bytes + 1;
                break;
            }
            new_cap *= 2;
        }
        char *grown = g_try_realloc(buf->data, new_cap);
        if (!grown) {
            return 0;
        }
        buf->data = grown;
        buf->cap = new_cap;
    }

    memcpy(buf->data + buf->size, ptr, chunk);
    buf->size += chunk;
    buf->data[buf->size] = '\0';
    return chunk;
}

static int curl_xfer_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                        curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    CurlMemBuf *buf = (CurlMemBuf *)clientp;
    if (buf->alive && g_atomic_int_get(buf->alive) == 0) {
        return 1;
    }
    if (buf->cancel && g_cancellable_is_cancelled(buf->cancel)) {
        return 1;
    }
    return 0;
}

char *http_fetch_bytes(AppState *app, const char *url, gsize max_bytes, long timeout_sec,
                       GCancellable *cancel, gsize *out_len, char **out_err)
{
    if (!app || !url || max_bytes == 0 || max_bytes >= SIZE_MAX - 1 ||
        (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
        if (out_err) {
            *out_err = g_strdup("unsupported URL or size");
        }
        return NULL;
    }

   if (g_atomic_int_get(&app->alive) == 0 || (cancel && g_cancellable_is_cancelled(cancel))) {
        return NULL;
    }

    g_mutex_lock(&app->curl_lock);
    if (g_atomic_int_get(&app->alive) == 0) {
        g_mutex_unlock(&app->curl_lock);
        return NULL;
    }
    app->curl_active++;
    g_mutex_unlock(&app->curl_lock);

    CURL *curl = curl_easy_init();
    if (!curl) {
        g_mutex_lock(&app->curl_lock);
        app->curl_active--;
        if (app->curl_active == 0) {
            g_cond_broadcast(&app->curl_cond);
        }
        g_mutex_unlock(&app->curl_lock);

         if (out_err) {
             *out_err = g_strdup("curl_easy_init failed");
         }
         return NULL;
    }

    CurlMemBuf buf = {0};
    buf.max_bytes = max_bytes;
    buf.cancel = cancel;
    buf.alive = &app->alive;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)max_bytes);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "waybar-sidebar/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &buf);

    CURLcode res = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);

    g_mutex_lock(&app->curl_lock);
    app->curl_active--;
    if (app->curl_active == 0) {
        g_cond_broadcast(&app->curl_cond);
    }
    g_mutex_unlock(&app->curl_lock);

    if (res != CURLE_OK || code < 200 || code >= 400 || !buf.data) {
        if (out_err) {
            if (res != CURLE_OK) {
                *out_err = g_strdup(curl_easy_strerror(res));
            } else {
                *out_err = g_strdup_printf("HTTP %ld", code);
            }
        }
        g_free(buf.data);
        return NULL;
    }

    if (out_len) {
        *out_len = buf.size;
    }
    return buf.data;
}

void ui_box_clear(GtkBox *box)
{
    GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(box));
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(box, child);
        child = next;
    }
}

void ui_set_label_class(GtkWidget *w, const char *active_cls, const char *inactive_cls, gboolean on)
{
    if (on) {
        if (inactive_cls) {
            gtk_widget_remove_css_class(w, inactive_cls);
        }
        if (active_cls) {
            gtk_widget_add_css_class(w, active_cls);
        }
    } else {
        if (active_cls) {
            gtk_widget_remove_css_class(w, active_cls);
        }
        if (inactive_cls) {
            gtk_widget_add_css_class(w, inactive_cls);
        }
    }
}

static gboolean on_slow_tick(gpointer user_data)
{
    AppState *app = (AppState *)user_data;
    if (!g_atomic_int_get(&app->alive) || !app->visible) {
        app->slow_timer_id = 0;
        return G_SOURCE_REMOVE;
    }

    tray_widgets_refresh_slow(app->tray_widgets);

    net_bt_module_refresh(app->net_bt);
    return G_SOURCE_CONTINUE;
}

static void set_sidebar_visible(AppState *app, gboolean show)
{
    if (!app->window) {
        return;
    }

    if (!show && !app->visible) {
        gtk_widget_set_visible(GTK_WIDGET(app->window), FALSE);
        return;
    }

    app->visible = show;
    gtk_widget_set_visible(GTK_WIDGET(app->window), show);
    audio_module_set_active(app->audio, show);
    net_bt_module_set_active(app->net_bt, show);
    tray_widgets_set_active(app->tray_widgets, show);

    if (show) {
        gtk_window_present(app->window);
        if (app->slow_timer_id == 0) {
            app->slow_timer_id = g_timeout_add_seconds(1800, on_slow_tick, app);
        }
    } else {
        if (app->slow_timer_id != 0) {
            g_source_remove(app->slow_timer_id);
            app->slow_timer_id = 0;
        }
    }
}

static gboolean on_close_request(GtkWindow *win, gpointer user_data)
{
    (void)win;
    AppState *app = (AppState *)user_data;
    set_sidebar_visible(app, FALSE);
    return TRUE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
    (void)ctrl;
    (void)keycode;
    (void)state;
    AppState *app = (AppState *)user_data;

    if (keyval == GDK_KEY_Escape) {
        set_sidebar_visible(app, FALSE);
        return TRUE;
    }
    return FALSE;
}

static void on_close_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    set_sidebar_visible((AppState *)user_data, FALSE);
}

static void load_sidebar_css(void)
{
    const char *home = g_get_home_dir();
    char *css_path = g_build_filename(home, ".config", "waybar", "sidebar", "sidebar.css", NULL);
    if (!g_file_test(css_path, G_FILE_TEST_EXISTS)) {
        g_free(css_path);
        css_path = g_strdup("sidebar.css");
    }

    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_path(prov, css_path);

    GdkDisplay *disp = gdk_display_get_default();
    if (disp) {
        gtk_style_context_add_provider_for_display(disp, GTK_STYLE_PROVIDER(prov), GTK_STYLE_PROVIDER_PRIORITY_USER);
    }

    g_object_unref(prov);
    g_free(css_path);
}

static void build_sidebar_window(AppState *app)
{
    load_sidebar_css();

    app->window = GTK_WINDOW(gtk_application_window_new(app->gtk_app));
    gtk_window_set_title(app->window, "waybar-sidebar");
    gtk_window_set_default_size(app->window, SIDEBAR_WIDTH, 900);
    gtk_widget_add_css_class(GTK_WIDGET(app->window), "sidebar-root");

    gtk_layer_init_for_window(app->window);
    gtk_layer_set_layer(app->window, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_exclusive_zone(app->window, 0);
    gtk_layer_set_keyboard_mode(app->window, GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
    gtk_layer_set_namespace(app->window, "waybar-sidebar");
    gtk_layer_set_anchor(app->window, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(app->window, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(app->window, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(app->window, GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
    gtk_layer_set_margin(app->window, GTK_LAYER_SHELL_EDGE_TOP, 0);

    GtkEventController *key_ctrl = gtk_event_controller_key_new();
    g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed), app);
    gtk_widget_add_controller(GTK_WIDGET(app->window), key_ctrl);
    g_signal_connect(app->window, "close-request", G_CALLBACK(on_close_request), app);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_add_css_class(scroll, "tui-scroll");
    gtk_widget_set_size_request(scroll, SIDEBAR_WIDTH, -1);

    GtkWidget *main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(main_box, "tui-main-box");

    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(hdr, "tui-header-bar");
    GtkWidget *brand = gtk_label_new("  [ CONTROL | PANEL ]");
    gtk_widget_add_css_class(brand, "tui-brand");
    gtk_widget_set_hexpand(brand, TRUE);
    gtk_label_set_xalign(GTK_LABEL(brand), 0.0f);
    GtkWidget *close_btn = gtk_button_new_with_label("[X]");
    gtk_widget_add_css_class(close_btn, "tui-btn");
    gtk_widget_add_css_class(close_btn, "tui-btn-danger");
    g_signal_connect(close_btn, "clicked", G_CALLBACK(on_close_clicked), app);
    gtk_box_append(GTK_BOX(hdr), brand);
    gtk_box_append(GTK_BOX(hdr), close_btn);
    gtk_box_append(GTK_BOX(main_box), hdr);

    GtkWidget *tray_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *audio_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *net_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *bottom_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

    gtk_box_append(GTK_BOX(main_box), tray_box);
    gtk_box_append(GTK_BOX(main_box), audio_box);
    gtk_box_append(GTK_BOX(main_box), net_box);
    gtk_box_append(GTK_BOX(main_box), bottom_box);

    app->tray_widgets = tray_widgets_create(app, GTK_BOX(tray_box), GTK_BOX(bottom_box));
    app->audio = audio_module_create(app, GTK_BOX(audio_box));
    app->net_bt = net_bt_module_create(app, GTK_BOX(net_box));

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), main_box);
    gtk_window_set_child(app->window, scroll);
}

static gboolean on_unix_signal(gpointer user_data)
{
    AppState *app = (AppState *)user_data;
    g_atomic_int_set(&app->alive, 0);
    g_application_quit(G_APPLICATION(app->gtk_app));
    return G_SOURCE_REMOVE;
}

static void on_app_startup(GApplication *gapp, gpointer user_data)
{
    (void)gapp;
    AppState *app = (AppState *)user_data;
    g_application_hold(G_APPLICATION(app->gtk_app));
    g_unix_signal_add(SIGTERM, on_unix_signal, app);
    g_unix_signal_add(SIGINT, on_unix_signal, app);
    build_sidebar_window(app);
}

static int on_command_line(GApplication *gapp, GApplicationCommandLine *cmdline, gpointer user_data)
{
    (void)gapp;
    AppState *app = (AppState *)user_data;
    int argc = 0;
    char **argv = g_application_command_line_get_arguments(cmdline, &argc);

    gboolean daemon_only = FALSE;
    gboolean do_toggle = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0) {
            daemon_only = TRUE;
        } else if (strcmp(argv[i], "--toggle") == 0) {
            do_toggle = TRUE;
        }
    }
    g_strfreev(argv);

    if (daemon_only && !app->visible) {
        set_sidebar_visible(app, FALSE);
        return 0;
    }

    if (do_toggle) {
        set_sidebar_visible(app, !app->visible);
        return 0;
    }

    set_sidebar_visible(app, TRUE);
    return 0;
}

static void on_app_shutdown(GApplication *gapp, gpointer user_data)
{
    (void)gapp;
    AppState *app = (AppState *)user_data;
    g_atomic_int_set(&app->alive, 0);

    if (app->slow_timer_id != 0) {
        g_source_remove(app->slow_timer_id);
        app->slow_timer_id = 0;
    }

    audio_module_destroy(app->audio);
    app->audio = NULL;
    net_bt_module_destroy(app->net_bt);
    app->net_bt = NULL;
    tray_widgets_destroy(app->tray_widgets);
    app->tray_widgets = NULL;
}

int main(int argc, char **argv)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);

    AppState app;
    memset(&app, 0, sizeof(app));
    g_atomic_int_set(&app.alive, 1);
    g_mutex_init(&app.curl_lock);
    g_cond_init(&app.curl_cond);

    app.gtk_app = gtk_application_new("com.dotfiles.waybar.sidebar", G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app.gtk_app, "startup", G_CALLBACK(on_app_startup), &app);
    g_signal_connect(app.gtk_app, "command-line", G_CALLBACK(on_command_line), &app);
    g_signal_connect(app.gtk_app, "shutdown", G_CALLBACK(on_app_shutdown), &app);

    int status = g_application_run(G_APPLICATION(app.gtk_app), argc, argv);
    g_object_unref(app.gtk_app);


    gint64 deadline = g_get_monotonic_time() + 3000000LL;
    g_mutex_lock(&app.curl_lock);
    while (app.curl_active > 0) {
        if (!g_cond_wait_until(&app.curl_cond, &app.curl_lock, deadline)) {
            break;
        }
    }
    g_mutex_unlock(&app.curl_lock);
    g_cond_clear(&app.curl_cond);
    g_mutex_clear(&app.curl_lock);

    curl_global_cleanup();
    return status;
}
