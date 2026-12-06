Patches fix all UAFs, thread races, CLI injection risks, CSS bugs, and polling/render overhead.

### Summary of Fixes
- **`Makefile` / `sidebar.h`**: Replace unused `libpulse-simple` with `gio-unix-2.0`, add `GCancellable` + curl active barrier (`curl_lock`/`curl_cond`/`curl_active`), remove dead `fast_timer_id` / `audio_module_tick_slow` / `tray_widgets_refresh_fast`, add `*_set_active` APIs.
- **`main.c`**: Add `CURLOPT_NOSIGNAL`, curl cancel callback (`CURLOPT_XFERINFOFUNCTION`), overflow-safe `curl_write_cb`, `SIGTERM`/`SIGINT` clean exit via `g_unix_signal_add`, and run `slow_timer_id` only while visible.
- **`audio_player.c`**: Replace 900 ms `playerctl` spawning with session-bus MPRIS2 (`ListNames`, `NameOwnerChanged`, `PropertiesChanged`, `Seeked`, 1s local elapsed timer only while `Playing`), refcounted state + `GCancellable`, atomic `pa_active`, `PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND`, 22050 Hz capture with dual-`memcpy` ring write, PA restart recovery, RMS+peak envelope, aligned Bezier fill, cached Cairo patterns, and silence-gated frame tick (0 Hz redraws on silence).
- **`net_bt.c`**: Replace `bluetoothctl` polling and sync D-Bus calls with async BlueZ `ObjectManager.GetManagedObjects` + debounced BlueZ signals + direct D-Bus `Connect`/`Disconnect`/`RemoveDevice`/`Powered`/`StartDiscovery`/`StopDiscovery` (8s auto-stop), keeping `bluetoothctl` only for pairing; async NM/IWD detection; `--rescan no` default (`yes` only on `[SCAN]`); fixed 5-column `iwd` AP parsing, active NM hotspot name tracking, `wifi_gen` race guard, SSID/passphrase validation, and `pw_entry::activate`.
- **`tray_widgets.c`**: Refcounted `TrayWidgetsState` and `SniItem`, unparent `active_popover` before `gtk_flow_box_remove`, sequenced `AboutToShow` -> `GetLayout`, `name_lost_handler`, D-Bus arg validation, lazy first-open weather/updates load, `$TERMINAL` lookup with `kitty` fallback + refresh on exit, sanitized `wttr.in` output, and async `login1` inhibit.
- **`sidebar.css` & scripts**: Fix `border-bottom-color` and `.tui-dim` font-size specificity; align `sidebar-toggle.sh` libs + build lock; remove `sed` and handle `rofi` errors in `power-drawer.sh`; replace parallel kill wait, silent `make`, and `sleep 0.15` race in `launch.sh`.

```diff
--- a/Makefile
+++ b/Makefile
@@ -2,7 +2,7 @@ CC      := gcc
 TARGET  := ../bin/waybar-sidebar
 SRCS    := main.c audio_player.c net_bt.c tray_widgets.c
 OBJS    := $(SRCS:.c=.o)
-PKGS    := gtk4 gtk4-layer-shell-0 libpulse-simple libpulse libcurl gio-2.0
+PKGS    := gtk4 gtk4-layer-shell-0 libpulse libcurl gio-2.0 gio-unix-2.0
 
 CFLAGS  := -std=c11 -O2 -Wall -Wextra -Werror=implicit-function-declaration \
            -Werror=return-type -D_POSIX_C_SOURCE=200809L \
```

```diff
--- a/sidebar.h
+++ b/sidebar.h
@@ -16,28 +16,32 @@ typedef struct {
     volatile gint alive;
     GtkApplication *gtk_app;
     GtkWindow *window;
     gboolean visible;
-    guint fast_timer_id;
     guint slow_timer_id;
+    GMutex curl_lock;
+    GCond curl_cond;
+    gint curl_active;
     AudioState *audio;
     NetBtState *net_bt;
     TrayWidgetsState *tray_widgets;
 } AppState;
 
 AudioState *audio_module_create(AppState *app, GtkBox *container);
 void audio_module_set_active(AudioState *st, gboolean active);
-void audio_module_tick_slow(AudioState *st);
 void audio_module_destroy(AudioState *st);
 
 NetBtState *net_bt_module_create(AppState *app, GtkBox *container);
+void net_bt_module_set_active(NetBtState *st, gboolean active);
 void net_bt_module_refresh(NetBtState *st);
 void net_bt_module_destroy(NetBtState *st);
 
 TrayWidgetsState *tray_widgets_create(AppState *app, GtkBox *top_container, GtkBox *bottom_container);
-void tray_widgets_refresh_fast(TrayWidgetsState *st);
+void tray_widgets_set_active(TrayWidgetsState *st, gboolean active);
 void tray_widgets_refresh_slow(TrayWidgetsState *st);
 void tray_widgets_destroy(TrayWidgetsState *st);
 
 void ui_box_clear(GtkBox *box);
 void ui_set_label_class(GtkWidget *w, const char *active_cls, const char *inactive_cls, gboolean on);
-char *http_fetch_bytes(const char *url, gsize max_bytes, long timeout_sec, gsize *out_len, char **out_err);
+char *http_fetch_bytes(AppState *app, const char *url, gsize max_bytes, long timeout_sec,
+                       GCancellable *cancel, gsize *out_len, char **out_err);
 
 #endif
```

```diff
--- a/main.c
+++ b/main.c
@@ -2,8 +2,10 @@
 
 #include <curl/curl.h>
 #include <glib/gstdio.h>
+#include <glib-unix.h>
 #include <limits.h>
+#include <signal.h>
 #include <stdint.h>
 #include <stdlib.h>
 #include <string.h>
 
 typedef struct {
     char *data;
     gsize size;
     gsize cap;
     gsize max_bytes;
+    GCancellable *cancel;
+    volatile gint *alive;
 } CurlMemBuf;
 
 static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
 {
     CurlMemBuf *buf = (CurlMemBuf *)userdata;
     if (size != 0 && nmemb > SIZE_MAX / size) {
         return 0;
     }
 
     gsize chunk = size * nmemb;
-    if (buf->size + chunk > buf->max_bytes) {
+    if (chunk == 0) {
+        return 0;
+    }
+    if (chunk > buf->max_bytes - buf->size) {
         return 0;
     }
 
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
 
-char *http_fetch_bytes(const char *url, gsize max_bytes, long timeout_sec, gsize *out_len, char **out_err)
+static int curl_xfer_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
+                        curl_off_t ultotal, curl_off_t ulnow)
 {
-    if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
+    (void)dltotal;
+    (void)dlnow;
+    (void)ultotal;
+    (void)ulnow;
+    CurlMemBuf *buf = (CurlMemBuf *)clientp;
+    if (buf->alive && g_atomic_int_get(buf->alive) == 0) {
+        return 1;
+    }
+    if (buf->cancel && g_cancellable_is_cancelled(buf->cancel)) {
+        return 1;
+    }
+    return 0;
+}
+
+char *http_fetch_bytes(AppState *app, const char *url, gsize max_bytes, long timeout_sec,
+                       GCancellable *cancel, gsize *out_len, char **out_err)
+{
+    if (!app || !url || max_bytes == 0 || max_bytes >= SIZE_MAX - 1 ||
+        (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) {
         if (out_err) {
-            *out_err = g_strdup("unsupported URL scheme");
+            *out_err = g_strdup("unsupported URL or size");
         }
         return NULL;
     }
 
+    if (g_atomic_int_get(&app->alive) == 0 || (cancel && g_cancellable_is_cancelled(cancel))) {
+        return NULL;
+    }
+
+    g_mutex_lock(&app->curl_lock);
+    if (g_atomic_int_get(&app->alive) == 0) {
+        g_mutex_unlock(&app->curl_lock);
+        return NULL;
+    }
+    app->curl_active++;
+    g_mutex_unlock(&app->curl_lock);
+
     CURL *curl = curl_easy_init();
     if (!curl) {
+        g_mutex_lock(&app->curl_lock);
+        app->curl_active--;
+        if (app->curl_active == 0) {
+            g_cond_broadcast(&app->curl_cond);
+        }
+        g_mutex_unlock(&app->curl_lock);
         if (out_err) {
             *out_err = g_strdup("curl_easy_init failed");
         }
         return NULL;
     }
 
     CurlMemBuf buf = {0};
     buf.max_bytes = max_bytes;
+    buf.cancel = cancel;
+    buf.alive = &app->alive;
 
     curl_easy_setopt(curl, CURLOPT_URL, url);
     curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
     curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
     curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
     curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
     curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
+    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
     curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)max_bytes);
     curl_easy_setopt(curl, CURLOPT_USERAGENT, "waybar-sidebar/1.0");
     curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
     curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
+    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
+    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_xfer_cb);
+    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &buf);
 
     CURLcode res = curl_easy_perform(curl);
     long code = 0;
     curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
     curl_easy_cleanup(curl);
 
+    g_mutex_lock(&app->curl_lock);
+    app->curl_active--;
+    if (app->curl_active == 0) {
+        g_cond_broadcast(&app->curl_cond);
+    }
+    g_mutex_unlock(&app->curl_lock);
+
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
 ...
-static gboolean on_fast_tick(gpointer user_data)
-{
-    AppState *app = (AppState *)user_data;
-    if (!g_atomic_int_get(&app->alive) || !app->visible) {
-        app->fast_timer_id = 0;
-        return G_SOURCE_REMOVE;
-    }
-
-    audio_module_tick_slow(app->audio);
-    tray_widgets_refresh_fast(app->tray_widgets);
-    return G_SOURCE_CONTINUE;
-}
-
 static gboolean on_slow_tick(gpointer user_data)
 {
     AppState *app = (AppState *)user_data;
-    if (!g_atomic_int_get(&app->alive)) {
+    if (!g_atomic_int_get(&app->alive) || !app->visible) {
         app->slow_timer_id = 0;
         return G_SOURCE_REMOVE;
     }
 
     tray_widgets_refresh_slow(app->tray_widgets);
-    if (app->visible) {
-        net_bt_module_refresh(app->net_bt);
-    }
+    net_bt_module_refresh(app->net_bt);
     return G_SOURCE_CONTINUE;
 }
 
 static void set_sidebar_visible(AppState *app, gboolean show)
 {
     if (!app->window) {
         return;
     }
+    if (!show && !app->visible) {
+        gtk_widget_set_visible(GTK_WIDGET(app->window), FALSE);
+        return;
+    }
 
     app->visible = show;
     gtk_widget_set_visible(GTK_WIDGET(app->window), show);
     audio_module_set_active(app->audio, show);
+    net_bt_module_set_active(app->net_bt, show);
+    tray_widgets_set_active(app->tray_widgets, show);
 
     if (show) {
         gtk_window_present(app->window);
-        audio_module_tick_slow(app->audio);
-        net_bt_module_refresh(app->net_bt);
-        tray_widgets_refresh_fast(app->tray_widgets);
-        if (app->fast_timer_id == 0) {
-            app->fast_timer_id = g_timeout_add(900, on_fast_tick, app);
+        if (app->slow_timer_id == 0) {
+            app->slow_timer_id = g_timeout_add_seconds(1800, on_slow_tick, app);
         }
     } else {
-        if (app->fast_timer_id != 0) {
-            g_source_remove(app->fast_timer_id);
-            app->fast_timer_id = 0;
+        if (app->slow_timer_id != 0) {
+            g_source_remove(app->slow_timer_id);
+            app->slow_timer_id = 0;
         }
     }
 }
 ...
     gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), main_box);
     gtk_window_set_child(app->window, scroll);
-
-    app->slow_timer_id = g_timeout_add_seconds(1800, on_slow_tick, app);
+}
+
+static gboolean on_unix_signal(gpointer user_data)
+{
+    AppState *app = (AppState *)user_data;
+    g_atomic_int_set(&app->alive, 0);
+    g_application_quit(G_APPLICATION(app->gtk_app));
+    return G_SOURCE_REMOVE;
 }
 
 static void on_app_startup(GApplication *gapp, gpointer user_data)
 {
     (void)gapp;
     AppState *app = (AppState *)user_data;
     g_application_hold(G_APPLICATION(app->gtk_app));
+    g_unix_signal_add(SIGTERM, on_unix_signal, app);
+    g_unix_signal_add(SIGINT, on_unix_signal, app);
     build_sidebar_window(app);
 }
 ...
 static void on_app_shutdown(GApplication *gapp, gpointer user_data)
 {
     (void)gapp;
     AppState *app = (AppState *)user_data;
     g_atomic_int_set(&app->alive, 0);
 
-    if (app->fast_timer_id != 0) {
-        g_source_remove(app->fast_timer_id);
-        app->fast_timer_id = 0;
-    }
     if (app->slow_timer_id != 0) {
         g_source_remove(app->slow_timer_id);
         app->slow_timer_id = 0;
     }
 
     audio_module_destroy(app->audio);
+    app->audio = NULL;
     net_bt_module_destroy(app->net_bt);
+    app->net_bt = NULL;
     tray_widgets_destroy(app->tray_widgets);
+    app->tray_widgets = NULL;
 }
 
 int main(int argc, char **argv)
 {
     curl_global_init(CURL_GLOBAL_DEFAULT);
 
     AppState app;
     memset(&app, 0, sizeof(app));
     g_atomic_int_set(&app.alive, 1);
+    g_mutex_init(&app.curl_lock);
+    g_cond_init(&app.curl_cond);
 
     app.gtk_app = gtk_application_new("com.dotfiles.waybar.sidebar", G_APPLICATION_HANDLES_COMMAND_LINE);
     g_signal_connect(app.gtk_app, "startup", G_CALLBACK(on_app_startup), &app);
     g_signal_connect(app.gtk_app, "command-line", G_CALLBACK(on_command_line), &app);
     g_signal_connect(app.gtk_app, "shutdown", G_CALLBACK(on_app_shutdown), &app);
 
     int status = g_application_run(G_APPLICATION(app.gtk_app), argc, argv);
     g_object_unref(app.gtk_app);
+
+    gint64 deadline = g_get_monotonic_time() + 3000000LL;
+    g_mutex_lock(&app.curl_lock);
+    while (app.curl_active > 0) {
+        if (!g_cond_wait_until(&app.curl_cond, &app.curl_lock, deadline)) {
+            break;
+        }
+    }
+    g_mutex_unlock(&app.curl_lock);
+    g_cond_clear(&app.curl_cond);
+    g_mutex_clear(&app.curl_lock);
+
     curl_global_cleanup();
     return status;
 }
```

```diff
--- a/audio_player.c
+++ b/audio_player.c
@@ -7,8 +7,25 @@
 #include <stdlib.h>
 #include <string.h>
 
+typedef struct {
+    char *bus_name;
+    char *owner;
+    char *short_name;
+    char *status;
+    char *title;
+    char *artist;
+    char *art_url;
+    gint64 length_us;
+    gint64 pos_us;
+    gint64 pos_mono_us;
+    double rate;
+    int rank;
+} MprisPlayer;
+
 struct AudioState {
+    volatile gint refcount;
     AppState *app;
 
     GtkWidget *player_lbl;
     GtkWidget *cover_stack;
     GtkWidget *cover_pic;
     GtkWidget *title_lbl;
     GtkWidget *artist_lbl;
     GtkWidget *time_lbl;
     GtkWidget *progress_bar;
     GtkWidget *play_btn;
     GtkWidget *wave_area;
 
     gboolean active;
-    gboolean meta_busy;
+    GCancellable *mpris_cancel;
+    GCancellable *art_cancel;
+    GDBusConnection *session_bus;
+    guint noc_sig_id;
+    guint props_sig_id;
+    guint seeked_sig_id;
+    guint pos_timer_id;
+    GPtrArray *players;
+    char *active_bus;
+    long last_pos_sec;
+    long last_len_sec;
+    char last_status[32];
+
     guint tick_cb_id;
+    guint pa_retry_id;
     guint art_gen;
     char *last_art_url;
 
     pa_threaded_mainloop *pa_ml;
     pa_context *pa_ctx;
     pa_stream *pa_stm;
     pthread_mutex_t pcm_lock;
+    volatile gint pa_active;
+    volatile gint has_pcm_signal;
+    volatile gint wave_sleeping;
+    int silent_frames;
     float pcm_ring[PCM_RING_SIZE];
     gsize pcm_write_idx;
-    double wave_smooth[WAVE_POINTS];
+    double env_smooth[WAVE_POINTS];
+    double core_smooth[WAVE_POINTS];
     double peak_env;
+    double xs[WAVE_POINTS];
+    int last_wave_w;
+    cairo_pattern_t *wave_grad;
+    cairo_pattern_t *wave_fill_grad;
 };
 
-typedef struct {
-    AudioState *st;
-    guint gen;
-    char *data;
-    gsize len;
-} ArtFetchResult;
-
 typedef struct {
     AudioState *st;
     guint gen;
     char *url;
+    char *data;
+    gsize len;
 } ArtFetchReq;
 
+static AudioState *audio_ref(AudioState *st)
+{
+    g_atomic_int_inc(&st->refcount);
+    return st;
+}
+
+static void audio_unref(AudioState *st)
+{
+    if (!st) {
+        return;
+    }
+    if (g_atomic_int_dec_and_test(&st->refcount)) {
+        if (st->wave_grad) {
+            cairo_pattern_destroy(st->wave_grad);
+        }
+        if (st->wave_fill_grad) {
+            cairo_pattern_destroy(st->wave_fill_grad);
+        }
+        g_clear_object(&st->mpris_cancel);
+        g_clear_object(&st->art_cancel);
+        g_clear_object(&st->session_bus);
+        if (st->players) {
+            g_ptr_array_free(st->players, TRUE);
+        }
+        g_free(st->active_bus);
+        g_free(st->last_art_url);
+        pthread_mutex_destroy(&st->pcm_lock);
+        g_free(st);
+    }
+}
+
+static void free_mpris_player(gpointer ptr)
+{
+    MprisPlayer *p = (MprisPlayer *)ptr;
+    if (!p) {
+        return;
+    }
+    g_free(p->bus_name);
+    g_free(p->owner);
+    g_free(p->short_name);
+    g_free(p->status);
+    g_free(p->title);
+    g_free(p->artist);
+    g_free(p->art_url);
+    g_free(p);
+}
+
+static char *extract_short_player_name(const char *bus_name)
+{
+    const char *p = bus_name + 23; /* strlen("org.mpris.MediaPlayer2.") */
+    const char *dot = strchr(p, '.');
+    size_t len = 0;
+    if (dot) {
+        len = (size_t)(dot - p);
+    } else {
+        len = strlen(p);
+    }
+    if (len == 0) {
+        return g_strdup("MPRIS");
+    }
+    return g_strndup(p, len);
+}
+
+static int status_to_rank(const char *status)
+{
+    if (!status) {
+        return 0;
+    }
+    if (strcmp(status, "Playing") == 0) {
+        return 2;
+    }
+    if (strcmp(status, "Paused") == 0) {
+        return 1;
+    }
+    return 0;
+}
+
+static MprisPlayer *find_player_by_bus(AudioState *st, const char *bus_name)
+{
+    for (guint i = 0; i < st->players->len; i++) {
+        MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, i);
+        if (strcmp(p->bus_name, bus_name) == 0) {
+            return p;
+        }
+    }
+    return NULL;
+}
+
+static MprisPlayer *find_player_by_owner(AudioState *st, const char *owner)
+{
+    for (guint i = 0; i < st->players->len; i++) {
+        MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, i);
+        if (p->owner && strcmp(p->owner, owner) == 0) {
+            return p;
+        }
+    }
+    return NULL;
+}
+
 static void format_sec(long sec, char *out, size_t cap)
 {
     if (sec < 0) {
         sec = 0;
     }
     long m = sec / 60;
     long s = sec % 60;
     snprintf(out, cap, "%02ld:%02ld", m, s);
 }
 
 static void reset_cover_empty(AudioState *st)
 {
     gtk_picture_set_paintable(GTK_PICTURE(st->cover_pic), NULL);
     gtk_stack_set_visible_child_name(GTK_STACK(st->cover_stack), "empty");
 }
 
-static gboolean on_art_loaded_main(gpointer user_data)
+static void on_art_task_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    ArtFetchResult *res = (ArtFetchResult *)user_data;
-    AudioState *st = res->st;
+    (void)src;
+    ArtFetchReq *req = (ArtFetchReq *)user_data;
+    AudioState *st = req->st;
+    (void)g_task_propagate_boolean(G_TASK(res), NULL);
 
-    if (g_atomic_int_get(&st->app->alive) && res->gen == st->art_gen && res->data && res->len > 0) {
-        GBytes *bytes = g_bytes_new_take(res->data, res->len);
-        res->data = NULL;
+    if (g_atomic_int_get(&st->app->alive) && st->active &&
+        req->gen == st->art_gen && req->data && req->len > 0) {
+        GBytes *bytes = g_bytes_new_take(req->data, req->len);
+        req->data = NULL;
         GError *err = NULL;
         GdkTexture *tex = gdk_texture_new_from_bytes(bytes, &err);
         g_bytes_unref(bytes);
 
         if (tex) {
             gtk_picture_set_paintable(GTK_PICTURE(st->cover_pic), GDK_PAINTABLE(tex));
             gtk_stack_set_visible_child_name(GTK_STACK(st->cover_stack), "art");
             g_object_unref(tex);
         } else {
             if (err) {
                 g_error_free(err);
             }
             reset_cover_empty(st);
         }
     }
 
-    g_free(res->data);
-    g_free(res);
-    return G_SOURCE_REMOVE;
+    g_free(req->data);
+    g_free(req->url);
+    audio_unref(st);
+    g_free(req);
 }
 
-static gpointer art_fetch_worker(gpointer user_data)
+static void art_task_thread(GTask *task, gpointer src_obj, gpointer task_data, GCancellable *cancel)
 {
-    ArtFetchReq *req = (ArtFetchReq *)user_data;
-
+    (void)src_obj;
+    ArtFetchReq *req = (ArtFetchReq *)task_data;
     gsize len = 0;
-    char *bytes = http_fetch_bytes(req->url, 4u * 1024u * 1024u, 5L, &len, NULL);
-
-    ArtFetchResult *res = g_new0(ArtFetchResult, 1);
-    res->st = req->st;
-    res->gen = req->gen;
-    res->data = bytes;
-    res->len = len;
-
-    g_free(req->url);
-    g_free(req);
-
-    g_idle_add(on_art_loaded_main, res);
-    return NULL;
+    req->data = http_fetch_bytes(req->st->app, req->url, 4u * 1024u * 1024u, 5L, cancel, &len, NULL);
+    req->len = len;
+    g_task_return_boolean(task, req->data != NULL);
 }
 
 static void update_album_art(AudioState *st, const char *art_url)
 {
     const char *norm = art_url;
     if (!norm) {
         norm = "";
     }
 
     if (st->last_art_url && strcmp(st->last_art_url, norm) == 0) {
         return;
     }
 
     g_free(st->last_art_url);
     st->last_art_url = g_strdup(norm);
     st->art_gen++;
 
+    if (st->art_cancel) {
+        g_cancellable_cancel(st->art_cancel);
+        g_clear_object(&st->art_cancel);
+    }
+
     if (norm[0] == '\0') {
         reset_cover_empty(st);
         return;
     }
 
     if (strncmp(norm, "file://", 7) == 0) {
         char *path = g_filename_from_uri(norm, NULL, NULL);
         if (path && g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
             GFile *gf = g_file_new_for_path(path);
             GError *err = NULL;
             GdkTexture *tex = gdk_texture_new_from_file(gf, &err);
             g_object_unref(gf);
             if (tex) {
                 gtk_picture_set_paintable(GTK_PICTURE(st->cover_pic), GDK_PAINTABLE(tex));
                 gtk_stack_set_visible_child_name(GTK_STACK(st->cover_stack), "art");
                 g_object_unref(tex);
                 g_free(path);
                 return;
             }
             if (err) {
                 g_error_free(err);
             }
         }
         g_free(path);
         reset_cover_empty(st);
         return;
     }
 
     if (strncmp(norm, "http://", 7) == 0 || strncmp(norm, "https://", 8) == 0) {
+        st->art_cancel = g_cancellable_new();
         ArtFetchReq *req = g_new0(ArtFetchReq, 1);
-        req->st = st;
+        req->st = audio_ref(st);
         req->gen = st->art_gen;
         req->url = g_strdup(norm);
-        GThread *t = g_thread_new("art-fetch", art_fetch_worker, req);
-        g_thread_unref(t);
+        GTask *task = g_task_new(NULL, st->art_cancel, on_art_task_done, req);
+        g_task_set_task_data(task, req, NULL);
+        g_task_run_in_thread(task, art_task_thread);
+        g_object_unref(task);
         return;
     }
 
     reset_cover_empty(st);
 }
 
-static void on_playerctl_meta_done(GObject *src, GAsyncResult *res, gpointer user_data)
+static gint64 extract_variant_i64(GVariant *v)
 {
-    AudioState *st = (AudioState *)user_data;
-    GSubprocess *proc = G_SUBPROCESS(src);
-    char *stdout_buf = NULL;
-    GError *err = NULL;
-
-    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &stdout_buf, NULL, &err);
-    g_object_unref(proc);
+    if (!v) {
+        return 0;
+    }
+    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) {
+        return g_variant_get_int64(v);
+    }
+    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64)) {
+        guint64 u = g_variant_get_uint64(v);
+        if (u > (guint64)G_MAXINT64) {
+            return G_MAXINT64;
+        }
+        return (gint64)u;
+    }
+    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) {
+        return (gint64)g_variant_get_int32(v);
+    }
+    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
+        return (gint64)g_variant_get_uint32(v);
+    }
+    return 0;
+}
 
-    if (!g_atomic_int_get(&st->app->alive)) {
-        g_free(stdout_buf);
-        if (err) {
-            g_error_free(err);
-        }
+static void update_time_widgets(AudioState *st, MprisPlayer *p, gboolean force)
+{
+    if (!p) {
+        st->last_pos_sec = -1;
+        st->last_len_sec = -1;
+        st->last_status[0] = '\0';
+        gtk_label_set_text(GTK_LABEL(st->time_lbl), "00:00 / 00:00  [STOPPED]");
+        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), 0.0);
         return;
     }
 
-    st->meta_busy = FALSE;
+    gint64 cur_us = p->pos_us;
+    if (p->rank == 2 && p->pos_mono_us > 0) {
+        gint64 dt = g_get_monotonic_time() - p->pos_mono_us;
+        if (dt > 0) {
+            cur_us += (gint64)((double)dt * p->rate);
+        }
+    }
+    if (cur_us < 0) {
+        cur_us = 0;
+    }
+    if (p->length_us > 0 && cur_us > p->length_us) {
+        cur_us = p->length_us;
+    }
 
-    if (!ok || !stdout_buf || stdout_buf[0] == '\0') {
-        if (err) {
-            g_error_free(err);
-        }
-        g_free(stdout_buf);
+    long cur_sec = (long)(cur_us / 1000000LL);
+    long len_sec = (long)(p->length_us / 1000000LL);
+    const char *st_txt = "Stopped";
+    if (p->status && p->status[0] != '\0') {
+        st_txt = p->status;
+    }
+
+    if (force || cur_sec != st->last_pos_sec || len_sec != st->last_len_sec ||
+        strcmp(st_txt, st->last_status) != 0) {
+        st->last_pos_sec = cur_sec;
+        st->last_len_sec = len_sec;
+        snprintf(st->last_status, sizeof(st->last_status), "%s", st_txt);
+
+        char pos_str[16];
+        char len_str[16];
+        format_sec(cur_sec, pos_str, sizeof(pos_str));
+        format_sec(len_sec, len_str, sizeof(len_str));
+
+        char time_line[64];
+        snprintf(time_line, sizeof(time_line), "%s / %s  [%s]", pos_str, len_str, st_txt);
+        gtk_label_set_text(GTK_LABEL(st->time_lbl), time_line);
+    }
+
+    double frac = 0.0;
+    if (p->length_us > 0 && cur_us >= 0) {
+        frac = (double)cur_us / (double)p->length_us;
+        if (frac > 1.0) {
+            frac = 1.0;
+        }
+    }
+    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), frac);
+}
+
+static gboolean on_mpris_pos_tick(gpointer user_data)
+{
+    AudioState *st = (AudioState *)user_data;
+    if (!g_atomic_int_get(&st->app->alive) || !st->active || !st->active_bus) {
+        st->pos_timer_id = 0;
+        return G_SOURCE_REMOVE;
+    }
+    MprisPlayer *p = find_player_by_bus(st, st->active_bus);
+    if (!p || p->rank != 2) {
+        st->pos_timer_id = 0;
+        return G_SOURCE_REMOVE;
+    }
+    update_time_widgets(st, p, FALSE);
+    return G_SOURCE_CONTINUE;
+}
+
+static void sync_pos_timer(AudioState *st, MprisPlayer *p)
+{
+    gboolean need = (st->active && p && p->rank == 2);
+    if (need && st->pos_timer_id == 0) {
+        st->pos_timer_id = g_timeout_add(1000, on_mpris_pos_tick, st);
+    } else if (!need && st->pos_timer_id != 0) {
+        g_source_remove(st->pos_timer_id);
+        st->pos_timer_id = 0;
+    }
+}
+
+static void render_mpris_ui(AudioState *st)
+{
+    MprisPlayer *best = NULL;
+    if (st->active_bus) {
+        best = find_player_by_bus(st, st->active_bus);
+    }
+    for (guint i = 0; i < st->players->len; i++) {
+        MprisPlayer *cand = (MprisPlayer *)g_ptr_array_index(st->players, i);
+        if (!best || cand->rank > best->rank) {
+            best = cand;
+        }
+    }
+
+    if (!best) {
+        g_free(st->active_bus);
+        st->active_bus = NULL;
+        sync_pos_timer(st, NULL);
         gtk_label_set_text(GTK_LABEL(st->player_lbl), "[NONE]");
         gtk_label_set_text(GTK_LABEL(st->title_lbl), "No active media");
         gtk_label_set_text(GTK_LABEL(st->artist_lbl), "Start audio or MPRIS player");
-        gtk_label_set_text(GTK_LABEL(st->time_lbl), "00:00 / 00:00  [STOPPED]");
-        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), 0.0);
+        update_time_widgets(st, NULL, TRUE);
         gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰐊");
         update_album_art(st, "");
         return;
     }
 
-    g_strchomp(stdout_buf);
-    char **fields = g_strsplit(stdout_buf, "\t", 7);
-    g_free(stdout_buf);
+    if (!st->active_bus || strcmp(st->active_bus, best->bus_name) != 0) {
+        g_free(st->active_bus);
+        st->active_bus = g_strdup(best->bus_name);
+    }
 
-    int count = 0;
-    while (fields[count]) {
-        count++;
+    char player_tag[64];
+    if (best->short_name && best->short_name[0] != '\0') {
+        snprintf(player_tag, sizeof(player_tag), "[%s]", best->short_name);
+    } else {
+        snprintf(player_tag, sizeof(player_tag), "[MPRIS]");
     }
-    if (count < 7) {
-        g_strfreev(fields);
+    gtk_label_set_text(GTK_LABEL(st->player_lbl), player_tag);
+
+    if (best->title && best->title[0] != '\0') {
+        gtk_label_set_text(GTK_LABEL(st->title_lbl), best->title);
+    } else {
+        gtk_label_set_text(GTK_LABEL(st->title_lbl), "Unknown Title");
+    }
+
+    if (best->artist && best->artist[0] != '\0') {
+        gtk_label_set_text(GTK_LABEL(st->artist_lbl), best->artist);
+    } else {
+        gtk_label_set_text(GTK_LABEL(st->artist_lbl), "Unknown Artist");
+    }
+
+    if (best->rank == 2) {
+        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰏤");
+    } else {
+        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰐊");
+    }
+
+    update_time_widgets(st, best, TRUE);
+    update_album_art(st, best->art_url);
+    sync_pos_timer(st, best);
+}
+
+static void mpris_apply_props_dict(MprisPlayer *p, GVariant *props, gboolean *need_pos_refresh)
+{
+    const char *status = NULL;
+    if (g_variant_lookup(props, "PlaybackStatus", "&s", &status)) {
+        g_free(p->status);
+        p->status = g_strdup(status);
+        p->rank = status_to_rank(status);
+        *need_pos_refresh = TRUE;
+    }
+
+    double rate = 0.0;
+    if (g_variant_lookup(props, "Rate", "d", &rate) && rate > 0.0 && rate <= 16.0) {
+        p->rate = rate;
+    }
+
+    GVariant *pos_v = g_variant_lookup_value(props, "Position", NULL);
+    if (pos_v) {
+        p->pos_us = extract_variant_i64(pos_v);
+        p->pos_mono_us = g_get_monotonic_time();
+        g_variant_unref(pos_v);
+    }
+
+    GVariant *meta = g_variant_lookup_value(props, "Metadata", G_VARIANT_TYPE("a{sv}"));
+    if (meta) {
+        const char *title = NULL;
+        g_variant_lookup(meta, "xesam:title", "&s", &title);
+        g_free(p->title);
+        if (title) {
+            p->title = g_strdup(title);
+        } else {
+            p->title = NULL;
+        }
+
+        g_free(p->artist);
+        p->artist = NULL;
+        GVariant *art_v = g_variant_lookup_value(meta, "xesam:artist", NULL);
+        if (art_v) {
+            if (g_variant_is_of_type(art_v, G_VARIANT_TYPE_STRING_ARRAY)) {
+                GString *joined = g_string_new("");
+                GVariantIter it;
+                const char *elem = NULL;
+                g_variant_iter_init(&it, art_v);
+                while (g_variant_iter_loop(&it, "&s", &elem)) {
+                    if (elem[0] == '\0') {
+                        continue;
+                    }
+                    if (joined->len > 0) {
+                        g_string_append(joined, ", ");
+                    }
+                    g_string_append(joined, elem);
+                }
+                p->artist = g_string_free(joined, FALSE);
+            } else if (g_variant_is_of_type(art_v, G_VARIANT_TYPE_STRING)) {
+                p->artist = g_variant_dup_string(art_v, NULL);
+            }
+            g_variant_unref(art_v);
+        }
+
+        GVariant *len_v = g_variant_lookup_value(meta, "mpris:length", NULL);
+        if (len_v) {
+            p->length_us = extract_variant_i64(len_v);
+            g_variant_unref(len_v);
+        } else {
+            p->length_us = 0;
+        }
+
+        const char *art_url = NULL;
+        g_variant_lookup(meta, "mpris:artUrl", "&s", &art_url);
+        g_free(p->art_url);
+        if (art_url) {
+            p->art_url = g_strdup(art_url);
+        } else {
+            p->art_url = NULL;
+        }
+
+        *need_pos_refresh = TRUE;
+        g_variant_unref(meta);
+    }
+}
+
+typedef struct {
+    AudioState *st;
+    char *bus_name;
+} MprisCallCtx;
+
+static void free_mpris_call_ctx(MprisCallCtx *ctx)
+{
+    g_free(ctx->bus_name);
+    audio_unref(ctx->st);
+    g_free(ctx);
+}
+
+static void on_mpris_pos_ready(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
+    AudioState *st = ctx->st;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    if (reply) {
+        if (g_atomic_int_get(&st->app->alive) && st->active) {
+            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
+            if (p) {
+                GVariant *val = NULL;
+                g_variant_get(reply, "(v)", &val);
+                p->pos_us = extract_variant_i64(val);
+                p->pos_mono_us = g_get_monotonic_time();
+                g_variant_unref(val);
+                if (st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
+                    update_time_widgets(st, p, TRUE);
+                }
+            }
+        }
+        g_variant_unref(reply);
+    } else if (err) {
+        g_error_free(err);
+    }
+    free_mpris_call_ctx(ctx);
+}
+
+static void fetch_mpris_position(AudioState *st, const char *bus_name)
+{
+    if (!st->session_bus || !st->active) {
         return;
     }
+    MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
+    ctx->st = audio_ref(st);
+    ctx->bus_name = g_strdup(bus_name);
+    g_dbus_connection_call(
+        st->session_bus, bus_name, "/org/mpris/MediaPlayer2",
+        "org.freedesktop.DBus.Properties", "Get",
+        g_variant_new("(ss)", "org.mpris.MediaPlayer2.Player", "Position"),
+        G_VARIANT_TYPE("(v)"),
+        G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
+        on_mpris_pos_ready, ctx);
+}
 
-    const char *player = fields[0];
-    const char *status = fields[1];
-    long long pos_us = g_ascii_strtoll(fields[2], NULL, 10);
-    long long len_us = g_ascii_strtoll(fields[3], NULL, 10);
-    const char *artist = fields[4];
-    const char *title = fields[5];
-    const char *art_url = fields[6];
-
-    char player_tag[64];
-    if (player[0] != '\0') {
-        snprintf(player_tag, sizeof(player_tag), "[%s]", player);
-    } else {
-        snprintf(player_tag, sizeof(player_tag), "[MPRIS]");
+static void on_mpris_get_all_ready(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
+    AudioState *st = ctx->st;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    if (reply) {
+        if (g_atomic_int_get(&st->app->alive) && st->active) {
+            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
+            if (p) {
+                GVariant *dict = NULL;
+                g_variant_get(reply, "(@a{sv})", &dict);
+                gboolean dummy = FALSE;
+                mpris_apply_props_dict(p, dict, &dummy);
+                g_variant_unref(dict);
+                render_mpris_ui(st);
+            }
+        }
+        g_variant_unref(reply);
+    } else if (err) {
+        g_error_free(err);
     }
-    gtk_label_set_text(GTK_LABEL(st->player_lbl), player_tag);
+    free_mpris_call_ctx(ctx);
+}
 
-    if (title[0] != '\0') {
-        gtk_label_set_text(GTK_LABEL(st->title_lbl), title);
-    } else {
-        gtk_label_set_text(GTK_LABEL(st->title_lbl), "Unknown Title");
+static void fetch_mpris_all_props(AudioState *st, const char *bus_name)
+{
+    if (!st->session_bus || !st->active) {
+        return;
     }
+    MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
+    ctx->st = audio_ref(st);
+    ctx->bus_name = g_strdup(bus_name);
+    g_dbus_connection_call(
+        st->session_bus, bus_name, "/org/mpris/MediaPlayer2",
+        "org.freedesktop.DBus.Properties", "GetAll",
+        g_variant_new("(s)", "org.mpris.MediaPlayer2.Player"),
+        G_VARIANT_TYPE("(a{sv})"),
+        G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
+        on_mpris_get_all_ready, ctx);
+}
 
-    if (artist[0] != '\0') {
-        gtk_label_set_text(GTK_LABEL(st->artist_lbl), artist);
-    } else {
-        gtk_label_set_text(GTK_LABEL(st->artist_lbl), "Unknown Artist");
+static void on_mpris_name_owner_ready(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
+    AudioState *st = ctx->st;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    if (reply) {
+        if (g_atomic_int_get(&st->app->alive) && st->active) {
+            const char *owner = NULL;
+            g_variant_get(reply, "(&s)", &owner);
+            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
+            if (p && owner && owner[0] != '\0') {
+                g_free(p->owner);
+                p->owner = g_strdup(owner);
+                fetch_mpris_all_props(st, p->bus_name);
+            }
+        }
+        g_variant_unref(reply);
+    } else if (err) {
+        g_error_free(err);
     }
+    free_mpris_call_ctx(ctx);
+}
 
-    char pos_str[16];
-    char len_str[16];
-    format_sec((long)(pos_us / 1000000LL), pos_str, sizeof(pos_str));
-    format_sec((long)(len_us / 1000000LL), len_str, sizeof(len_str));
+static void add_or_update_mpris_player(AudioState *st, const char *bus_name, const char *owner)
+{
+    MprisPlayer *p = find_player_by_bus(st, bus_name);
+    if (!p) {
+        p = g_new0(MprisPlayer, 1);
+        p->bus_name = g_strdup(bus_name);
+        p->short_name = extract_short_player_name(bus_name);
+        p->rate = 1.0;
+        g_ptr_array_add(st->players, p);
+    }
+    if (owner && owner[0] != '\0') {
+        g_free(p->owner);
+        p->owner = g_strdup(owner);
+        fetch_mpris_all_props(st, bus_name);
+        return;
+    }
+    if (st->session_bus) {
+        MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
+        ctx->st = audio_ref(st);
+        ctx->bus_name = g_strdup(bus_name);
+        g_dbus_connection_call(
+            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
+            "org.freedesktop.DBus", "GetNameOwner",
+            g_variant_new("(s)", bus_name), G_VARIANT_TYPE("(s)"),
+            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
+            on_mpris_name_owner_ready, ctx);
+    }
+}
 
-    char time_line[64];
-    snprintf(time_line, sizeof(time_line), "%s / %s  [%s]", pos_str, len_str, status);
-    gtk_label_set_text(GTK_LABEL(st->time_lbl), time_line);
+static void on_mpris_noc_signal(GDBusConnection *conn, const char *sender, const char *path,
+                                const char *iface, const char *sig, GVariant *params, gpointer user_data)
+{
+    (void)conn;
+    (void)sender;
+    (void)path;
+    (void)iface;
+    (void)sig;
+    AudioState *st = (AudioState *)user_data;
+    if (!g_atomic_int_get(&st->app->alive) || !st->active) {
+        return;
+    }
+    const char *name = NULL;
+    const char *old_owner = NULL;
+    const char *new_owner = NULL;
+    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
+    if (strncmp(name, "org.mpris.MediaPlayer2.", 23) != 0) {
+        return;
+    }
+    if (new_owner && new_owner[0] != '\0') {
+        add_or_update_mpris_player(st, name, new_owner);
+    } else {
+        for (gint i = (gint)st->players->len - 1; i >= 0; i--) {
+            MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, (guint)i);
+            if (strcmp(p->bus_name, name) == 0) {
+                g_ptr_array_remove_index(st->players, (guint)i);
+                break;
+            }
+        }
+        render_mpris_ui(st);
+    }
+}
 
-    double frac = 0.0;
-    if (len_us > 0 && pos_us >= 0) {
-        frac = (double)pos_us / (double)len_us;
-        if (frac > 1.0) {
-            frac = 1.0;
+static void on_mpris_props_signal(GDBusConnection *conn, const char *sender, const char *path,
+                                  const char *iface, const char *sig, GVariant *params, gpointer user_data)
+{
+    (void)conn;
+    (void)path;
+    (void)iface;
+    (void)sig;
+    AudioState *st = (AudioState *)user_data;
+    if (!g_atomic_int_get(&st->app->alive) || !st->active || !sender) {
+        return;
+    }
+    MprisPlayer *p = find_player_by_owner(st, sender);
+    if (!p) {
+        return;
+    }
+    const char *iface_name = NULL;
+    GVariant *changed = NULL;
+    GVariant *inv = NULL;
+    g_variant_get(params, "(&s@a{sv}@as)", &iface_name, &changed, &inv);
+    gboolean need_pos = FALSE;
+    if (iface_name && strcmp(iface_name, "org.mpris.MediaPlayer2.Player") == 0) {
+        int prev_rank = p->rank;
+        mpris_apply_props_dict(p, changed, &need_pos);
+        if (p->rank == 2 && prev_rank != 2) {
+            g_free(st->active_bus);
+            st->active_bus = g_strdup(p->bus_name);
         }
+        render_mpris_ui(st);
+        if (need_pos && st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
+            fetch_mpris_position(st, p->bus_name);
+        }
     }
-    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), frac);
+    g_variant_unref(changed);
+    g_variant_unref(inv);
+}
 
-    if (strcmp(status, "Playing") == 0) {
-        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰏤");
-    } else {
-        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰐊");
+static void on_mpris_seeked_signal(GDBusConnection *conn, const char *sender, const char *path,
+                                   const char *iface, const char *sig, GVariant *params, gpointer user_data)
+{
+    (void)conn;
+    (void)path;
+    (void)iface;
+    (void)sig;
+    AudioState *st = (AudioState *)user_data;
+    if (!g_atomic_int_get(&st->app->alive) || !st->active || !sender) {
+        return;
+    }
+    MprisPlayer *p = find_player_by_owner(st, sender);
+    if (!p) {
+        return;
+    }
+    gint64 pos = 0;
+    g_variant_get(params, "(x)", &pos);
+    p->pos_us = pos;
+    p->pos_mono_us = g_get_monotonic_time();
+    if (st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
+        update_time_widgets(st, p, TRUE);
     }
-
-    update_album_art(st, art_url);
-    g_strfreev(fields);
 }
 
-void audio_module_tick_slow(AudioState *st)
+static void on_mpris_list_names_ready(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    if (!st || !st->active || st->meta_busy) {
-        return;
+    AudioState *st = (AudioState *)user_data;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    if (reply) {
+        if (g_atomic_int_get(&st->app->alive) && st->active) {
+            g_ptr_array_set_size(st->players, 0);
+            GVariantIter *iter = NULL;
+            const char *name = NULL;
+            g_variant_get(reply, "(as)", &iter);
+            gboolean found = FALSE;
+            while (g_variant_iter_loop(iter, "&s", &name)) {
+                if (strncmp(name, "org.mpris.MediaPlayer2.", 23) == 0) {
+                    add_or_update_mpris_player(st, name, NULL);
+                    found = TRUE;
+                }
+            }
+            g_variant_iter_free(iter);
+            if (!found) {
+                render_mpris_ui(st);
+            }
+        }
+        g_variant_unref(reply);
+    } else if (err) {
+        g_error_free(err);
     }
+    audio_unref(st);
+}
 
-    const char *argv[] = {
-        "playerctl",
-        "metadata",
-        "--format",
-        "{{playerName}}\t{{status}}\t{{position}}\t{{mpris:length}}\t{{artist}}\t{{title}}\t{{mpris:artUrl}}",
-        NULL
-    };
-
+static void on_mpris_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    (void)src;
+    AudioState *st = (AudioState *)user_data;
     GError *err = NULL;
-    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
-    if (!proc) {
+    GDBusConnection *bus = g_bus_get_finish(res, &err);
+    if (!bus) {
         if (err) {
             g_error_free(err);
         }
+        audio_unref(st);
         return;
     }
 
-    st->meta_busy = TRUE;
-    g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_playerctl_meta_done, st);
+    if (g_atomic_int_get(&st->app->alive) && st->active) {
+        if (!st->session_bus) {
+            st->session_bus = bus;
+        } else {
+            g_object_unref(bus);
+        }
+        if (st->noc_sig_id == 0) {
+            st->noc_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
+                "NameOwnerChanged", "/org/freedesktop/DBus", "org.mpris.MediaPlayer2",
+                G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, on_mpris_noc_signal, st, NULL);
+        }
+        if (st->props_sig_id == 0) {
+            st->props_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, NULL, "org.freedesktop.DBus.Properties",
+                "PropertiesChanged", "/org/mpris/MediaPlayer2",
+                "org.mpris.MediaPlayer2.Player",
+                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_props_signal, st, NULL);
+        }
+        if (st->seeked_sig_id == 0) {
+            st->seeked_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, NULL, "org.mpris.MediaPlayer2.Player",
+                "Seeked", "/org/mpris/MediaPlayer2", NULL,
+                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_seeked_signal, st, NULL);
+        }
+        g_dbus_connection_call(
+            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
+            "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE("(as)"),
+            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
+            on_mpris_list_names_ready, audio_ref(st));
+    } else {
+        g_object_unref(bus);
+    }
+    audio_unref(st);
 }
 
-static void on_playerctl_action_done(GObject *src, GAsyncResult *res, gpointer user_data)
+static void start_mpris_sync(AudioState *st)
 {
-    AudioState *st = (AudioState *)user_data;
-    GSubprocess *proc = G_SUBPROCESS(src);
-    g_subprocess_wait_finish(proc, res, NULL);
-    g_object_unref(proc);
-    if (g_atomic_int_get(&st->app->alive)) {
-        audio_module_tick_slow(st);
+    if (st->mpris_cancel) {
+        g_cancellable_cancel(st->mpris_cancel);
+        g_clear_object(&st->mpris_cancel);
+    }
+    st->mpris_cancel = g_cancellable_new();
+    if (st->session_bus) {
+        if (st->noc_sig_id == 0) {
+            st->noc_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
+                "NameOwnerChanged", "/org/freedesktop/DBus", "org.mpris.MediaPlayer2",
+                G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, on_mpris_noc_signal, st, NULL);
+        }
+        if (st->props_sig_id == 0) {
+            st->props_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, NULL, "org.freedesktop.DBus.Properties",
+                "PropertiesChanged", "/org/mpris/MediaPlayer2",
+                "org.mpris.MediaPlayer2.Player",
+                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_props_signal, st, NULL);
+        }
+        if (st->seeked_sig_id == 0) {
+            st->seeked_sig_id = g_dbus_connection_signal_subscribe(
+                st->session_bus, NULL, "org.mpris.MediaPlayer2.Player",
+                "Seeked", "/org/mpris/MediaPlayer2", NULL,
+                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_seeked_signal, st, NULL);
+        }
+        g_dbus_connection_call(
+            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
+            "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE("(as)"),
+            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
+            on_mpris_list_names_ready, audio_ref(st));
+    } else {
+        g_bus_get(G_BUS_TYPE_SESSION, st->mpris_cancel, on_mpris_bus_ready, audio_ref(st));
     }
 }
 
-static void run_playerctl_cmd(AudioState *st, const char *cmd)
+static void stop_mpris_sync(AudioState *st)
 {
-    const char *argv[] = {"playerctl", cmd, NULL};
-    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
-    if (proc) {
-        g_subprocess_wait_async(proc, NULL, on_playerctl_action_done, st);
+    if (st->pos_timer_id != 0) {
+        g_source_remove(st->pos_timer_id);
+        st->pos_timer_id = 0;
     }
+    if (st->mpris_cancel) {
+        g_cancellable_cancel(st->mpris_cancel);
+        g_clear_object(&st->mpris_cancel);
+    }
+    if (st->art_cancel) {
+        g_cancellable_cancel(st->art_cancel);
+        g_clear_object(&st->art_cancel);
+    }
+    if (st->session_bus) {
+        if (st->noc_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->session_bus, st->noc_sig_id);
+            st->noc_sig_id = 0;
+        }
+        if (st->props_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->session_bus, st->props_sig_id);
+            st->props_sig_id = 0;
+        }
+        if (st->seeked_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->session_bus, st->seeked_sig_id);
+            st->seeked_sig_id = 0;
+        }
+    }
+}
+
+static void run_mpris_method(AudioState *st, const char *method)
+{
+    if (!st->session_bus || !st->active_bus) {
+        return;
+    }
+    g_dbus_connection_call(
+        st->session_bus, st->active_bus, "/org/mpris/MediaPlayer2",
+        "org.mpris.MediaPlayer2.Player", method,
+        NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel, NULL, NULL);
 }
 
 static void on_prev_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    run_playerctl_cmd((AudioState *)d, "previous");
+    run_mpris_method((AudioState *)d, "Previous");
 }
 
 static void on_play_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    run_playerctl_cmd((AudioState *)d, "play-pause");
+    run_mpris_method((AudioState *)d, "PlayPause");
 }
 
 static void on_next_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    run_playerctl_cmd((AudioState *)d, "next");
+    run_mpris_method((AudioState *)d, "Next");
 }
 
 static void on_stop_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    run_playerctl_cmd((AudioState *)d, "stop");
+    run_mpris_method((AudioState *)d, "Stop");
+}
+
+static gboolean on_wave_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data);
+
+static gboolean on_wave_wake_main(gpointer user_data)
+{
+    AudioState *st = (AudioState *)user_data;
+    if (g_atomic_int_get(&st->app->alive) && st->active && st->wave_area && st->tick_cb_id == 0) {
+        st->silent_frames = 0;
+        st->tick_cb_id = gtk_widget_add_tick_callback(st->wave_area, on_wave_tick, st, NULL);
+        gtk_widget_queue_draw(st->wave_area);
+    }
+    audio_unref(st);
+    return G_SOURCE_REMOVE;
 }
 
 static void pa_stream_read_cb(pa_stream *s, size_t nbytes, void *userdata)
 {
     (void)nbytes;
     AudioState *st = (AudioState *)userdata;
     const void *data = NULL;
     size_t len = 0;
+    gboolean active = (g_atomic_int_get(&st->pa_active) != 0);
 
     while (pa_stream_readable_size(s) > 0) {
         if (pa_stream_peek(s, &data, &len) < 0) {
             break;
         }
         if (len == 0) {
             break;
         }
+        if (!active) {
+            pa_stream_drop(s);
+            continue;
+        }
 
         size_t nsamples = len / sizeof(float);
-        pthread_mutex_lock(&st->pcm_lock);
-        if (data) {
-            const float *samples = (const float *)data;
+        if (data && nsamples > 0) {
+            const float *samples = (const float *)data;
+            gboolean has_sig = FALSE;
             for (size_t i = 0; i < nsamples; i++) {
-                st->pcm_ring[st->pcm_write_idx] = samples[i];
-                st->pcm_write_idx = (st->pcm_write_idx + 1u) % PCM_RING_SIZE;
+                float v = samples[i];
+                if (v > 0.0008f || v < -0.0008f) {
+                    has_sig = TRUE;
+                    break;
+                }
+            }
+
+            size_t ring_cap = (size_t)PCM_RING_SIZE;
+            pthread_mutex_lock(&st->pcm_lock);
+            if (nsamples >= ring_cap) {
+                memcpy(st->pcm_ring, samples + (nsamples - ring_cap), ring_cap * sizeof(float));
+                st->pcm_write_idx = 0;
+            } else {
+                size_t first = ring_cap - st->pcm_write_idx;
+                if (nsamples <= first) {
+                    memcpy(st->pcm_ring + st->pcm_write_idx, samples, nsamples * sizeof(float));
+                    st->pcm_write_idx += nsamples;
+                    if (st->pcm_write_idx == ring_cap) {
+                        st->pcm_write_idx = 0;
+                    }
+                } else {
+                    size_t second = nsamples - first;
+                    memcpy(st->pcm_ring + st->pcm_write_idx, samples, first * sizeof(float));
+                    memcpy(st->pcm_ring, samples + first, second * sizeof(float));
+                    st->pcm_write_idx = second;
+                }
+            }
+            pthread_mutex_unlock(&st->pcm_lock);
+
+            if (has_sig) {
+                g_atomic_int_set(&st->has_pcm_signal, 1);
+                if (g_atomic_int_compare_and_exchange(&st->wave_sleeping, 1, 0)) {
+                    g_idle_add(on_wave_wake_main, audio_ref(st));
+                }
             }
-        } else {
+        } else if (nsamples > 0) {
+            size_t ring_cap = (size_t)PCM_RING_SIZE;
+            pthread_mutex_lock(&st->pcm_lock);
             for (size_t i = 0; i < nsamples; i++) {
                 st->pcm_ring[st->pcm_write_idx] = 0.0f;
-                st->pcm_write_idx = (st->pcm_write_idx + 1u) % PCM_RING_SIZE;
+                st->pcm_write_idx++;
+                if (st->pcm_write_idx == ring_cap) {
+                    st->pcm_write_idx = 0;
+                }
             }
+            pthread_mutex_unlock(&st->pcm_lock);
         }
-        pthread_mutex_unlock(&st->pcm_lock);
         pa_stream_drop(s);
     }
 }
 
 static void connect_monitor_stream(AudioState *st, const char *sink_name)
 {
-    if (!st->pa_ctx || !st->active) {
+    if (!st->pa_ctx || g_atomic_int_get(&st->pa_active) == 0) {
         return;
     }
 
     if (st->pa_stm) {
         pa_stream_set_read_callback(st->pa_stm, NULL, NULL);
         pa_stream_disconnect(st->pa_stm);
         pa_stream_unref(st->pa_stm);
         st->pa_stm = NULL;
     }
 
     pa_sample_spec ss;
     ss.format = PA_SAMPLE_FLOAT32NE;
-    ss.rate = 44100;
+    ss.rate = 22050;
     ss.channels = 1;
 
     pa_stream *stm = pa_stream_new(st->pa_ctx, "waybar-sidebar-wave", &ss, NULL);
     if (!stm) {
         return;
     }
 
     pa_stream_set_read_callback(stm, pa_stream_read_cb, st);
 
     pa_buffer_attr attr;
     memset(&attr, 0, sizeof(attr));
     attr.maxlength = (uint32_t)-1;
     attr.fragsize = 512u * (uint32_t)sizeof(float);
 
-    char mon_buf[256];
-    const char *dev = "@DEFAULT_MONITOR@";
+    char *owned_dev = NULL;
+    const char *dev = "@DEFAULT_MONITOR@";
     if (sink_name && sink_name[0] != '\0') {
-        snprintf(mon_buf, sizeof(mon_buf), "%s.monitor", sink_name);
-        dev = mon_buf;
+        owned_dev = g_strconcat(sink_name, ".monitor", NULL);
+        dev = owned_dev;
     }
 
-    if (pa_stream_connect_record(stm, dev, &attr, PA_STREAM_ADJUST_LATENCY) < 0) {
+    int rc = pa_stream_connect_record(
+        stm, dev, &attr, PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND);
+    g_free(owned_dev);
+
+    if (rc < 0) {
         pa_stream_unref(stm);
         return;
     }
 
     st->pa_stm = stm;
 }
 
 static void pa_server_info_cb(pa_context *c, const pa_server_info *info, void *userdata)
 {
     (void)c;
     AudioState *st = (AudioState *)userdata;
-    if (info && st->active) {
+    if (g_atomic_int_get(&st->pa_active) == 0) {
+        return;
+    }
+    if (info) {
         connect_monitor_stream(st, info->default_sink_name);
-    } else if (st->active) {
+    } else {
         connect_monitor_stream(st, NULL);
     }
 }
 
 static void pa_subscribe_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *userdata)
 {
     (void)idx;
     AudioState *st = (AudioState *)userdata;
-    if ((t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER && st->active) {
+    if ((t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER &&
+        g_atomic_int_get(&st->pa_active) != 0) {
         pa_operation *op = pa_context_get_server_info(c, pa_server_info_cb, st);
         if (op) {
             pa_operation_unref(op);
         }
     }
 }
 
+static void start_pulse_capture(AudioState *st);
+
+static gboolean on_pa_retry_timeout(gpointer user_data)
+{
+    AudioState *st = (AudioState *)user_data;
+    st->pa_retry_id = 0;
+    if (g_atomic_int_get(&st->app->alive) && st->active) {
+        start_pulse_capture(st);
+    }
+    audio_unref(st);
+    return G_SOURCE_REMOVE;
+}
+
+static void teardown_pulse_mainloop(AudioState *st)
+{
+    if (!st->pa_ml) {
+        return;
+    }
+    pa_threaded_mainloop_lock(st->pa_ml);
+    if (st->pa_stm) {
+        pa_stream_set_read_callback(st->pa_stm, NULL, NULL);
+        pa_stream_disconnect(st->pa_stm);
+        pa_stream_unref(st->pa_stm);
+        st->pa_stm = NULL;
+    }
+    if (st->pa_ctx) {
+        pa_context_set_state_callback(st->pa_ctx, NULL, NULL);
+        pa_context_set_subscribe_callback(st->pa_ctx, NULL, NULL);
+        pa_context_disconnect(st->pa_ctx);
+        pa_context_unref(st->pa_ctx);
+        st->pa_ctx = NULL;
+    }
+    pa_threaded_mainloop_unlock(st->pa_ml);
+    pa_threaded_mainloop_stop(st->pa_ml);
+    pa_threaded_mainloop_free(st->pa_ml);
+    st->pa_ml = NULL;
+}
+
+static gboolean on_pa_dead_main(gpointer user_data)
+{
+    AudioState *st = (AudioState *)user_data;
+    if (g_atomic_int_get(&st->app->alive)) {
+        teardown_pulse_mainloop(st);
+        if (st->active && st->pa_retry_id == 0) {
+            st->pa_retry_id = g_timeout_add_seconds(2, on_pa_retry_timeout, audio_ref(st));
+        }
+    }
+    audio_unref(st);
+    return G_SOURCE_REMOVE;
+}
+
 static void pa_context_state_cb(pa_context *c, void *userdata)
 {
     AudioState *st = (AudioState *)userdata;
     pa_context_state_t state = pa_context_get_state(c);
     if (state == PA_CONTEXT_READY) {
         pa_context_set_subscribe_callback(c, pa_subscribe_cb, st);
         pa_operation *sub_op = pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL);
         if (sub_op) {
             pa_operation_unref(sub_op);
         }
-        if (st->active) {
+        if (g_atomic_int_get(&st->pa_active) != 0) {
             pa_operation *info_op = pa_context_get_server_info(c, pa_server_info_cb, st);
             if (info_op) {
                 pa_operation_unref(info_op);
             }
         }
+    } else if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
+        if (g_atomic_int_get(&st->app->alive)) {
+            g_idle_add(on_pa_dead_main, audio_ref(st));
+        }
     }
 }
 ...
 static gboolean on_wave_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
 {
     (void)clock;
     AudioState *st = (AudioState *)user_data;
     if (!st->active) {
+        st->tick_cb_id = 0;
+        return G_SOURCE_REMOVE;
+    }
+    if (g_atomic_int_get(&st->has_pcm_signal) != 0) {
+        g_atomic_int_set(&st->has_pcm_signal, 0);
+        st->silent_frames = 0;
+    } else if (st->silent_frames >= 3) {
+        g_atomic_int_set(&st->wave_sleeping, 1);
+        if (g_atomic_int_get(&st->has_pcm_signal) == 0) {
+            st->tick_cb_id = 0;
+            return G_SOURCE_REMOVE;
+        }
+        g_atomic_int_set(&st->wave_sleeping, 0);
+        st->silent_frames = 0;
+    }
+    gtk_widget_queue_draw(widget);
+    return G_SOURCE_CONTINUE;
+}
+
+static void trace_smooth_curve(cairo_t *cr, const double *xs, const double *ys, int n)
+{
+    cairo_move_to(cr, xs[0], ys[0]);
+    for (int i = 0; i < n - 1; i++) {
+        double mx = 0.5 * (xs[i] + xs[i + 1]);
+        double my = 0.5 * (ys[i] + ys[i + 1]);
+        cairo_curve_to(cr, xs[i], ys[i], xs[i], ys[i], mx, my);
+    }
+    cairo_line_to(cr, xs[n - 1], ys[n - 1]);
+}
+
+static void trace_smooth_curve_rev(cairo_t *cr, const double *xs, const double *ys, int n)
+{
+    cairo_line_to(cr, xs[n - 1], ys[n - 1]);
+    for (int i = n - 1; i > 0; i--) {
+        double mx = 0.5 * (xs[i] + xs[i - 1]);
+        double my = 0.5 * (ys[i] + ys[i - 1]);
+        cairo_curve_to(cr, xs[i], ys[i], xs[i], ys[i], mx, my);
+    }
+    cairo_line_to(cr, xs[0], ys[0]);
+}
+
+static void draw_waveform(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data)
+{
+    (void)area;
+    AudioState *st = (AudioState *)user_data;
+    if (width <= 0 || height <= 0) {
+        return;
+    }
+
+    if (width != st->last_wave_w) {
+        st->last_wave_w = width;
+        double step = (double)width / (double)(WAVE_POINTS - 1);
+        for (int i = 0; i < WAVE_POINTS; i++) {
+            st->xs[i] = (double)i * step;
+        }
+        if (st->wave_grad) {
+            cairo_pattern_destroy(st->wave_grad);
+        }
+        if (st->wave_fill_grad) {
+            cairo_pattern_destroy(st->wave_fill_grad);
+        }
+        st->wave_grad = cairo_pattern_create_linear(0.0, 0.0, (double)width, 0.0);
+        cairo_pattern_add_color_stop_rgba(st->wave_grad, 0.00, 0.796, 0.651, 0.969, 0.95);
+        cairo_pattern_add_color_stop_rgba(st->wave_grad, 0.50, 0.537, 0.706, 0.980, 0.95);
+        cairo_pattern_add_color_stop_rgba(st->wave_grad, 1.00, 0.455, 0.780, 0.925, 0.95);
+
+        st->wave_fill_grad = cairo_pattern_create_linear(0.0, 0.0, (double)width, 0.0);
+        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 0.00, 0.796, 0.651, 0.969, 0.24);
+        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 0.50, 0.537, 0.706, 0.980, 0.24);
+        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 1.00, 0.455, 0.780, 0.925, 0.24);
+    }
+
+    float linear[PCM_RING_SIZE];
+    pthread_mutex_lock(&st->pcm_lock);
+    size_t idx = st->pcm_write_idx;
+    size_t tail = (size_t)PCM_RING_SIZE - idx;
+    memcpy(linear, st->pcm_ring + idx, tail * sizeof(float));
+    if (idx > 0) {
+        memcpy(linear + tail, st->pcm_ring, idx * sizeof(float));
+    }
+    pthread_mutex_unlock(&st->pcm_lock);
+
+    size_t start = 0;
+    size_t q_lim = (size_t)PCM_RING_SIZE / 4u;
+    for (size_t i = 1; i < q_lim; i++) {
+        if (linear[i - 1] < 0.0f && linear[i] >= 0.0f) {
+            start = i;
+            break;
+        }
+    }
+
+    double frame_peak = 0.0;
+    double env_targets[WAVE_POINTS];
+    double core_targets[WAVE_POINTS];
+    size_t span = (size_t)PCM_RING_SIZE - start;
+    for (int i = 0; i < WAVE_POINTS; i++) {
+        size_t s0 = start + ((size_t)i * span) / (size_t)WAVE_POINTS;
+        size_t s1 = start + ((size_t)(i + 1) * span) / (size_t)WAVE_POINTS;
+        if (s1 <= s0) {
+            s1 = s0 + 1;
+        }
+        if (s1 > (size_t)PCM_RING_SIZE) {
+            s1 = (size_t)PCM_RING_SIZE;
+        }
+
+        double sum_sq = 0.0;
+        double bin_peak = 0.0;
+        double signed_peak = 0.0;
+        for (size_t k = s0; k < s1; k++) {
+            double v = (double)linear[k];
+            sum_sq += v * v;
+            double av = fabs(v);
+            if (av > bin_peak) {
+                bin_peak = av;
+                signed_peak = v;
+            }
+            if (av > frame_peak) {
+                frame_peak = av;
+            }
+        }
+        double rms = sqrt(sum_sq / (double)(s1 - s0));
+        env_targets[i] = 0.65 * rms + 0.35 * bin_peak;
+        core_targets[i] = signed_peak;
+    }
+
+    if (frame_peak > st->peak_env) {
+        st->peak_env = st->peak_env * 0.65 + frame_peak * 0.35;
+    } else {
+        st->peak_env = st->peak_env * 0.90 + frame_peak * 0.10;
+    }
+
+    if (st->peak_env < 0.0015) {
+        st->peak_env = 0.0;
+        for (int i = 0; i < WAVE_POINTS; i++) {
+            st->env_smooth[i] = 0.0;
+            st->core_smooth[i] = 0.0;
+        }
+        st->silent_frames++;
+    } else {
+        st->silent_frames = 0;
+        double norm_gain = 2.6;
+        if (st->peak_env > 0.12) {
+            norm_gain = 0.85 / st->peak_env;
+            if (norm_gain > 4.5) {
+                norm_gain = 4.5;
+            }
+        }
+        for (int i = 0; i < WAVE_POINTS; i++) {
+            double e = env_targets[i] * norm_gain;
+            if (e > 1.0) {
+                e = 1.0;
+            }
+            double ediff = e - st->env_smooth[i];
+            if (e > st->env_smooth[i]) {
+                st->env_smooth[i] += ediff * 0.34;
+            } else {
+                st->env_smooth[i] += ediff * 0.18;
+            }
+
+            double c = core_targets[i] * norm_gain;
+            if (c > 1.0) {
+                c = 1.0;
+            } else if (c < -1.0) {
+                c = -1.0;
+            }
+            double cdiff = c - st->core_smooth[i];
+            if (fabs(c) > fabs(st->core_smooth[i])) {
+                st->core_smooth[i] += cdiff * 0.34;
+            } else {
+                st->core_smooth[i] += cdiff * 0.18;
+            }
+        }
+    }
+
+    cairo_set_source_rgb(cr, 0.067, 0.067, 0.106);
+    cairo_paint(cr);
+
+    double mid_y = 0.5 * (double)height;
+    double amp_h = 0.43 * (double)height;
+
+    cairo_set_line_width(cr, 1.0);
+    cairo_set_source_rgba(cr, 0.271, 0.278, 0.353, 0.45);
+    cairo_move_to(cr, 0.0, mid_y);
+    cairo_line_to(cr, (double)width, mid_y);
+    cairo_move_to(cr, 0.0, mid_y - amp_h * 0.5);
+    cairo_line_to(cr, (double)width, mid_y - amp_h * 0.5);
+    cairo_move_to(cr, 0.0, mid_y + amp_h * 0.5);
+    cairo_line_to(cr, (double)width, mid_y + amp_h * 0.5);
+    cairo_stroke(cr);
+
+    if (st->peak_env == 0.0) {
+        cairo_set_line_width(cr, 1.2);
+        cairo_set_source_rgba(cr, 0.580, 0.886, 0.835, 0.45);
+        cairo_move_to(cr, 0.0, mid_y);
+        cairo_line_to(cr, (double)width, mid_y);
+        cairo_stroke(cr);
+        return;
+    }
+
+    double env_filt[WAVE_POINTS];
+    double core_filt[WAVE_POINTS];
+    env_filt[0] = st->env_smooth[0];
+    env_filt[WAVE_POINTS - 1] = st->env_smooth[WAVE_POINTS - 1];
+    core_filt[0] = st->core_smooth[0];
+    core_filt[WAVE_POINTS - 1] = st->core_smooth[WAVE_POINTS - 1];
+    for (int i = 1; i < WAVE_POINTS - 1; i++) {
+        env_filt[i] = 0.25 * st->env_smooth[i - 1] + 0.50 * st->env_smooth[i] + 0.25 * st->env_smooth[i + 1];
+        core_filt[i] = 0.25 * st->core_smooth[i - 1] + 0.50 * st->core_smooth[i] + 0.25 * st->core_smooth[i + 1];
+    }
+
+    double y_top[WAVE_POINTS];
+    double y_bot[WAVE_POINTS];
+    double y_core[WAVE_POINTS];
+    for (int i = 0; i < WAVE_POINTS; i++) {
+        double env_px = env_filt[i] * amp_h;
+        y_top[i] = mid_y - env_px;
+        y_bot[i] = mid_y + env_px;
+        y_core[i] = mid_y + core_filt[i] * amp_h * 0.85;
+    }
+
+    trace_smooth_curve(cr, st->xs, y_top, WAVE_POINTS);
+    trace_smooth_curve_rev(cr, st->xs, y_bot, WAVE_POINTS);
+    cairo_close_path(cr);
+    cairo_set_source(cr, st->wave_fill_grad);
+    cairo_fill(cr);
+
+    cairo_set_line_width(cr, 1.8);
+    cairo_set_source(cr, st->wave_grad);
+    trace_smooth_curve(cr, st->xs, y_top, WAVE_POINTS);
+    cairo_stroke(cr);
+    trace_smooth_curve(cr, st->xs, y_bot, WAVE_POINTS);
+    cairo_stroke(cr);
+
+    cairo_set_line_width(cr, 1.2);
+    cairo_set_source_rgba(cr, 0.580, 0.886, 0.835, 0.78);
+    trace_smooth_curve(cr, st->xs, y_core, WAVE_POINTS);
+    cairo_stroke(cr);
+}
+
+AudioState *audio_module_create(AppState *app, GtkBox *container)
+{
+    AudioState *st = g_new0(AudioState, 1);
+    g_atomic_int_set(&st->refcount, 1);
+    st->app = app;
+    st->players = g_ptr_array_new_with_free_func(free_mpris_player);
+    st->last_pos_sec = -1;
+    st->last_len_sec = -1;
+    pthread_mutex_init(&st->pcm_lock, NULL);
...
 void audio_module_set_active(AudioState *st, gboolean active)
 {
     if (!st || st->active == active) {
         return;
     }
 
     st->active = active;
+    g_atomic_int_set(&st->pa_active, active);
     if (active) {
+        g_atomic_int_set(&st->wave_sleeping, 0);
+        st->silent_frames = 0;
         start_pulse_capture(st);
         if (st->tick_cb_id == 0) {
             st->tick_cb_id = gtk_widget_add_tick_callback(st->wave_area, on_wave_tick, st, NULL);
         }
-        audio_module_tick_slow(st);
+        start_mpris_sync(st);
     } else {
+        if (st->pa_retry_id != 0) {
+            g_source_remove(st->pa_retry_id);
+            st->pa_retry_id = 0;
+        }
         if (st->tick_cb_id != 0) {
             gtk_widget_remove_tick_callback(st->wave_area, st->tick_cb_id);
             st->tick_cb_id = 0;
         }
         stop_pulse_stream_only(st);
+        stop_mpris_sync(st);
     }
 }
 
 void audio_module_destroy(AudioState *st)
 {
     if (!st) {
         return;
     }
 
     st->active = FALSE;
+    g_atomic_int_set(&st->pa_active, 0);
+    if (st->pa_retry_id != 0) {
+        g_source_remove(st->pa_retry_id);
+        st->pa_retry_id = 0;
+    }
     if (st->tick_cb_id != 0 && st->wave_area) {
         gtk_widget_remove_tick_callback(st->wave_area, st->tick_cb_id);
         st->tick_cb_id = 0;
     }
+    stop_mpris_sync(st);
 
-    if (st->pa_ml) {
-        pa_threaded_mainloop_lock(st->pa_ml);
-        if (st->pa_stm) {
-            pa_stream_set_read_callback(st->pa_stm, NULL, NULL);
-            pa_stream_disconnect(st->pa_stm);
-            pa_stream_unref(st->pa_stm);
-            st->pa_stm = NULL;
-        }
-        if (st->pa_ctx) {
-            pa_context_set_state_callback(st->pa_ctx, NULL, NULL);
-            pa_context_set_subscribe_callback(st->pa_ctx, NULL, NULL);
-            pa_context_disconnect(st->pa_ctx);
-            pa_context_unref(st->pa_ctx);
-            st->pa_ctx = NULL;
-        }
-        pa_threaded_mainloop_unlock(st->pa_ml);
-        pa_threaded_mainloop_stop(st->pa_ml);
-        pa_threaded_mainloop_free(st->pa_ml);
-        st->pa_ml = NULL;
-    }
+    teardown_pulse_mainloop(st);
+    audio_unref(st);
+}
```

```diff
--- a/net_bt.c
+++ b/net_bt.c
@@ -11,8 +11,10 @@ typedef enum {
 } WifiBackend;
 
 typedef struct {
     char ssid[128];
+    char bssid[18];
     char security[32];
     int signal;
     gboolean connected;
 } WifiNet;
 
 typedef struct {
+    char obj_path[256];
     char mac[18];
     char name[128];
     int battery;
     gboolean connected;
     gboolean paired;
 } BtDev;
 
 struct NetBtState {
+    volatile gint refcount;
     AppState *app;
+    gboolean active;
 
     /* Wi-Fi & Hotspot */
     WifiBackend backend;
     char wlan_iface[64];
+    char active_hs_con[128];
+    guint wifi_gen;
     gboolean wifi_busy;
+    gboolean wifi_want_rescan;
     gboolean hotspot_active;
     char pending_ssid[128];
+    char pending_bssid[18];
+    GCancellable *wifi_cancel;
 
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
+    GDBusConnection *sys_bus;
+    GCancellable *bt_cancel;
+    guint bt_add_sig_id;
+    guint bt_rem_sig_id;
+    guint bt_prop_sig_id;
+    guint bt_debounce_id;
+    guint bt_scan_timer_id;
+    char bt_adapter_path[256];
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
 
+static NetBtState *net_bt_ref(NetBtState *st)
+{
+    g_atomic_int_inc(&st->refcount);
+    return st;
+}
+
+static void net_bt_unref(NetBtState *st)
+{
+    if (!st) {
+        return;
+    }
+    if (g_atomic_int_dec_and_test(&st->refcount)) {
+        g_clear_object(&st->wifi_cancel);
+        g_clear_object(&st->bt_cancel);
+        g_clear_object(&st->sys_bus);
+        g_free(st);
+    }
+}
+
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
 
+static gboolean is_valid_wifi_str(const char *s, size_t min_len, size_t max_len, gboolean allow_leading_dash)
+{
+    if (!s) {
+        return FALSE;
+    }
+    size_t len = strlen(s);
+    if (len < min_len || len > max_len) {
+        return FALSE;
+    }
+    if (!allow_leading_dash && s[0] == '-') {
+        return FALSE;
+    }
+    for (size_t i = 0; i < len; i++) {
+        unsigned char c = (unsigned char)s[i];
+        if (c < 0x20 || c == 0x7F) {
+            return FALSE;
+        }
+    }
+    return TRUE;
+}
 ...
-static void wifi_refresh_list(NetBtState *st);
+static void wifi_refresh_list(NetBtState *st, gboolean rescan);
 static void bt_refresh_all(NetBtState *st);
 
 typedef struct {
     NetBtState *st;
+    guint gen;
     char ssid[128];
+    char bssid[18];
 } WifiActionCtx;
 
 static void on_wifi_action_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
     WifiActionCtx *ctx = (WifiActionCtx *)user_data;
     NetBtState *st = ctx->st;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *err_buf = NULL;
-    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, NULL);
+    GError *gerr = NULL;
+    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, &gerr);
     gboolean success = ok && g_subprocess_get_successful(proc);
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (gerr) {
+        gboolean cancelled = g_error_matches(gerr, G_IO_ERROR, G_IO_ERROR_CANCELLED);
+        g_error_free(gerr);
+        if (cancelled) {
+            g_free(err_buf);
+            net_bt_unref(st);
+            g_free(ctx);
+            return;
+        }
+    }
+
+    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(err_buf);
+        net_bt_unref(st);
         g_free(ctx);
         return;
     }
 
     if (success) {
         gtk_widget_set_visible(st->pw_bar, FALSE);
         gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
+        st->pending_ssid[0] = '\0';
+        st->pending_bssid[0] = '\0';
         gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "OK");
         ui_set_label_class(st->wifi_status_lbl, "tui-ok", "tui-err", TRUE);
     } else {
         if (ctx->ssid[0] != '\0') {
             snprintf(st->pending_ssid, sizeof(st->pending_ssid), "%s", ctx->ssid);
+            snprintf(st->pending_bssid, sizeof(st->pending_bssid), "%s", ctx->bssid);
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
-    wifi_refresh_list(st);
+    wifi_refresh_list(st, FALSE);
+    net_bt_unref(st);
 }
 
-static void run_wifi_async(NetBtState *st, const char *const *argv, const char *prompt_ssid_on_fail)
+static void run_wifi_async(NetBtState *st, const char *const *argv,
+                           const char *prompt_ssid_on_fail, const char *prompt_bssid)
 {
     GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL);
     if (!proc) {
         return;
     }
 
     WifiActionCtx *ctx = g_new0(WifiActionCtx, 1);
-    ctx->st = st;
+    ctx->st = net_bt_ref(st);
+    ctx->gen = st->wifi_gen;
     if (prompt_ssid_on_fail) {
         snprintf(ctx->ssid, sizeof(ctx->ssid), "%s", prompt_ssid_on_fail);
     }
+    if (prompt_bssid) {
+        snprintf(ctx->bssid, sizeof(ctx->bssid), "%s", prompt_bssid);
+    }
 
     gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Working...");
     ui_set_label_class(st->wifi_status_lbl, "tui-warn", "tui-err", TRUE);
-    g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_wifi_action_done, ctx);
+    g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_wifi_action_done, ctx);
 }
 
 static void on_wifi_row_btn_clicked(GtkButton *btn, gpointer user_data)
 {
     NetBtState *st = (NetBtState *)user_data;
     const char *ssid = (const char *)g_object_get_data(G_OBJECT(btn), "ssid");
+    const char *bssid = (const char *)g_object_get_data(G_OBJECT(btn), "bssid");
     const char *sec = (const char *)g_object_get_data(G_OBJECT(btn), "sec");
     gboolean connected = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "conn"));
     if (!ssid || ssid[0] == '\0') {
         return;
     }
 
     if (connected) {
         if (st->backend == WIFI_BACKEND_NMCLI) {
             if (st->wlan_iface[0] != '\0') {
                 const char *argv[] = {"nmcli", "device", "disconnect", st->wlan_iface, NULL};
-                run_wifi_async(st, argv, NULL);
+                run_wifi_async(st, argv, NULL, NULL);
             }
         } else {
             if (st->wlan_iface[0] != '\0') {
                 const char *argv[] = {"iwctl", "station", st->wlan_iface, "disconnect", NULL};
-                run_wifi_async(st, argv, NULL);
+                run_wifi_async(st, argv, NULL, NULL);
             }
         }
         return;
     }
 
+    if (!is_valid_wifi_str(ssid, 1, 32, TRUE)) {
+        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Invalid SSID");
+        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
+        return;
+    }
+
     gboolean is_open = (strcmp(sec, "--") == 0 || strcmp(sec, "open") == 0 || sec[0] == '\0');
+    const char *prompt_ssid = NULL;
+    const char *prompt_bssid = NULL;
+    if (!is_open) {
+        prompt_ssid = ssid;
+        prompt_bssid = bssid;
+    }
+
     if (st->backend == WIFI_BACKEND_NMCLI) {
-        const char *argv[] = {"nmcli", "device", "wifi", "connect", ssid, NULL};
-        if (is_open) {
-            run_wifi_async(st, argv, NULL);
+        const char *target = ssid;
+        if (ssid[0] == '-') {
+            if (bssid && is_valid_bt_mac(bssid)) {
+                target = bssid;
+            } else {
+                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
+                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
+                return;
+            }
+        }
+        const char *argv[] = {"nmcli", "device", "wifi", "connect", target, NULL};
+        run_wifi_async(st, argv, prompt_ssid, prompt_bssid);
+    } else {
+        if (st->wlan_iface[0] == '\0') {
+            return;
+        }
+        if (ssid[0] == '-') {
+            gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
+            ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
+            return;
+        }
+        const char *argv[] = {"iwctl", "--dont-ask", "station", st->wlan_iface, "connect", ssid, NULL};
+        run_wifi_async(st, argv, prompt_ssid, NULL);
+    }
+}
+
+static void submit_wifi_passphrase(NetBtState *st)
+{
+    const char *pw = gtk_editable_get_text(GTK_EDITABLE(st->pw_entry));
+    if (st->pending_ssid[0] == '\0' || !is_valid_wifi_str(pw, 8, 63, FALSE)) {
+        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Key 8-63 chars, cannot start with '-'");
+        ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
+        return;
+    }
+
+    if (st->backend == WIFI_BACKEND_NMCLI) {
+        const char *target = st->pending_ssid;
+        if (target[0] == '-') {
+            if (is_valid_bt_mac(st->pending_bssid)) {
+                target = st->pending_bssid;
+            } else {
+                gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "SSID starting with '-' unsupported");
+                ui_set_label_class(st->wifi_status_lbl, "tui-err", "tui-ok", TRUE);
+                return;
+            }
+        }
+        const char *argv[] = {"nmcli", "device", "wifi", "connect", target, "password", pw, NULL};
+        run_wifi_async(st, argv, NULL, NULL);
+    } else {
+        if (st->wlan_iface[0] == '\0' || st->pending_ssid[0] == '-') {
+            return;
+        }
+        const char *argv[] = {"iwctl", "--passphrase", pw, "station", st->wlan_iface, "connect", st->pending_ssid, NULL};
+        run_wifi_async(st, argv, NULL, NULL);
+    }
+}
+
+static void on_pw_connect_clicked(GtkButton *btn, gpointer user_data)
+{
+    (void)btn;
+    submit_wifi_passphrase((NetBtState *)user_data);
+}
+
+static void on_pw_entry_activate(GtkEntry *entry, gpointer user_data)
+{
+    (void)entry;
+    submit_wifi_passphrase((NetBtState *)user_data);
+}
+
+static void on_pw_cancel_clicked(GtkButton *btn, gpointer user_data)
+{
+    (void)btn;
+    NetBtState *st = (NetBtState *)user_data;
+    gtk_widget_set_visible(st->pw_bar, FALSE);
+    gtk_editable_set_text(GTK_EDITABLE(st->pw_entry), "");
+    st->pending_ssid[0] = '\0';
+    st->pending_bssid[0] = '\0';
+}
+
+typedef struct {
+    NetBtState *st;
+    guint gen;
+} WifiPollCtx;
 ...
 static void populate_wifi_rows(NetBtState *st, WifiNet *nets, int count)
 {
     GtkWidget *child = gtk_widget_get_first_child(st->wifi_list);
     while (child) {
         GtkWidget *next = gtk_widget_get_next_sibling(child);
         gtk_list_box_remove(GTK_LIST_BOX(st->wifi_list), child);
         child = next;
     }
 ...
         g_object_set_data_full(G_OBJECT(act_btn), "ssid", g_strdup(nets[i].ssid), g_free);
+        g_object_set_data_full(G_OBJECT(act_btn), "bssid", g_strdup(nets[i].bssid), g_free);
         g_object_set_data_full(G_OBJECT(act_btn), "sec", g_strdup(nets[i].security), g_free);
         int conn_flag = 0;
         if (nets[i].connected) { conn_flag = 1; }
         g_object_set_data(G_OBJECT(act_btn), "conn", GINT_TO_POINTER(conn_flag));
         g_signal_connect(act_btn, "clicked", G_CALLBACK(on_wifi_row_btn_clicked), st);
 ...
 }
 
 static void on_nmcli_wifi_list_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    NetBtState *st = (NetBtState *)user_data;
+    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
+    NetBtState *st = ctx->st;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *out = NULL;
     gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
         return;
     }
 
     st->wifi_busy = FALSE;
     if (!ok || !out) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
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
-        char fields[4][128];
-        int nf = split_nmcli_line(lines[i], fields, 4);
-        if (nf < 4 || fields[1][0] == '\0') {
+        char fields[5][128];
+        int nf = split_nmcli_line(lines[i], fields, 5);
+        if (nf < 5 || fields[1][0] == '\0') {
             continue;
         }
 
+        gboolean conn = (strcmp(fields[0], "*") == 0);
+        int sig = atoi(fields[3]);
         gboolean dup = FALSE;
         for (int k = 0; k < count; k++) {
             if (strcmp(nets[k].ssid, fields[1]) == 0) {
-                if (strcmp(fields[0], "*") == 0) {
-                    nets[k].connected = TRUE;
+                if ((conn && !nets[k].connected) || (conn == nets[k].connected && sig > nets[k].signal)) {
+                    nets[k].connected = conn;
+                    nets[k].signal = sig;
+                    snprintf(nets[k].bssid, sizeof(nets[k].bssid), "%.17s", fields[2]);
+                    if (fields[4][0] != '\0') {
+                        snprintf(nets[k].security, sizeof(nets[k].security), "%.31s", fields[4]);
+                    } else {
+                        snprintf(nets[k].security, sizeof(nets[k].security), "open");
+                    }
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
-        w->connected = (strcmp(fields[0], "*") == 0);
+        w->connected = conn;
         snprintf(w->ssid, sizeof(w->ssid), "%s", fields[1]);
-        w->signal = atoi(fields[2]);
-        if (fields[3][0] != '\0') {
-            snprintf(w->security, sizeof(w->security), "%.31s", fields[3]);
+        snprintf(w->bssid, sizeof(w->bssid), "%.17s", fields[2]);
+        w->signal = sig;
+        if (fields[4][0] != '\0') {
+            snprintf(w->security, sizeof(w->security), "%.31s", fields[4]);
         } else {
             snprintf(w->security, sizeof(w->security), "open");
         }
     }
     g_strfreev(lines);
 
     populate_wifi_rows(st, nets, count);
+    net_bt_unref(st);
+    g_free(ctx);
 }
 
 static void on_nmcli_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    NetBtState *st = (NetBtState *)user_data;
+    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
+    NetBtState *st = ctx->st;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *out = NULL;
     gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
         return;
     }
 
     st->hotspot_active = FALSE;
+    st->active_hs_con[0] = '\0';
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
+                    snprintf(st->active_hs_con, sizeof(st->active_hs_con), "%s", fields[3]);
                 }
             }
         }
         g_strfreev(lines);
     }
     g_free(out);
 ...
+    const char *rescan_arg = "no";
+    if (st->wifi_want_rescan) {
+        rescan_arg = "yes";
+        st->wifi_want_rescan = FALSE;
+    }
     const char *argv[] = {
-        "nmcli", "-t", "-e", "yes", "-f", "IN-USE,SSID,SIGNAL,SECURITY",
-        "device", "wifi", "list", "--rescan", "auto", NULL
+        "nmcli", "-t", "-e", "yes", "-f", "IN-USE,SSID,BSSID,SIGNAL,SECURITY",
+        "device", "wifi", "list", "--rescan", rescan_arg, NULL
     };
     GSubprocess *lproc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
     if (lproc) {
-        g_subprocess_communicate_utf8_async(lproc, NULL, NULL, on_nmcli_wifi_list_done, st);
+        g_subprocess_communicate_utf8_async(lproc, NULL, st->wifi_cancel, on_nmcli_wifi_list_done, ctx);
     } else {
         st->wifi_busy = FALSE;
+        net_bt_unref(st);
+        g_free(ctx);
     }
 }
 
 static void on_iwd_networks_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    NetBtState *st = (NetBtState *)user_data;
+    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
+    NetBtState *st = ctx->st;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *out = NULL;
     gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
         return;
     }
 
     st->wifi_busy = FALSE;
     if (!ok || !out) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
         return;
     }
 ...
     populate_wifi_rows(st, nets, count);
+    net_bt_unref(st);
+    g_free(ctx);
 }
 
 static void on_iwd_dev_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    NetBtState *st = (NetBtState *)user_data;
+    WifiPollCtx *ctx = (WifiPollCtx *)user_data;
+    NetBtState *st = ctx->st;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *out = NULL;
     gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (!g_atomic_int_get(&st->app->alive) || ctx->gen != st->wifi_gen) {
         g_free(out);
+        net_bt_unref(st);
+        g_free(ctx);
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
+            char adapter[32] = {0};
             char mode[32] = {0};
-            if (sscanf(l, "%63s %63s %31s %31s", dev, mac, pow, mode) >= 4) {
+            if (sscanf(l, "%63s %63s %31s %31s %31s", dev, mac, pow, adapter, mode) >= 5) {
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
+        net_bt_unref(st);
+        g_free(ctx);
         return;
     }
 ...
     const char *argv[] = {"iwctl", "station", st->wlan_iface, "get-networks", NULL};
     GSubprocess *nproc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
     if (nproc) {
-        g_subprocess_communicate_utf8_async(nproc, NULL, NULL, on_iwd_networks_done, st);
+        g_subprocess_communicate_utf8_async(nproc, NULL, st->wifi_cancel, on_iwd_networks_done, ctx);
     } else {
         st->wifi_busy = FALSE;
+        net_bt_unref(st);
+        g_free(ctx);
     }
 }
 
-static void wifi_refresh_list(NetBtState *st)
+static void wifi_refresh_list(NetBtState *st, gboolean rescan)
 {
-    if (!st || st->wifi_busy) {
+    if (!st || !st->active) {
         return;
     }
+    if (rescan) {
+        st->wifi_want_rescan = TRUE;
+    }
+    if (st->wifi_busy) {
+        return;
+    }
     st->wifi_busy = TRUE;
     st->wlan_iface[0] = '\0';
+    WifiPollCtx *ctx = g_new0(WifiPollCtx, 1);
+    ctx->st = net_bt_ref(st);
+    ctx->gen = st->wifi_gen;
 
     if (st->backend == WIFI_BACKEND_NMCLI) {
         const char *argv[] = {"nmcli", "-t", "-e", "yes", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device", "status", NULL};
         GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
         if (proc) {
-            g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_nmcli_dev_done, st);
+            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_nmcli_dev_done, ctx);
         } else {
             st->wifi_busy = FALSE;
+            net_bt_unref(st);
+            g_free(ctx);
         }
     } else {
         const char *argv[] = {"iwctl", "device", "list", NULL};
         GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
         if (proc) {
-            g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_iwd_dev_done, st);
+            g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_iwd_dev_done, ctx);
         } else {
             st->wifi_busy = FALSE;
+            net_bt_unref(st);
+            g_free(ctx);
         }
     }
 }
 
+static void switch_wifi_backend(NetBtState *st, WifiBackend backend)
+{
+    st->backend = backend;
+    st->wifi_gen++;
+    st->wifi_busy = FALSE;
+    if (st->wifi_cancel) {
+        g_cancellable_cancel(st->wifi_cancel);
+        g_clear_object(&st->wifi_cancel);
+    }
+    st->wifi_cancel = g_cancellable_new();
+    ui_set_label_class(st->nm_btn, "tui-btn-active", NULL, backend == WIFI_BACKEND_NMCLI);
+    ui_set_label_class(st->iwd_btn, "tui-btn-active", NULL, backend == WIFI_BACKEND_IWD);
+    wifi_refresh_list(st, FALSE);
+}
+
 static void on_backend_nm_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    NetBtState *st = (NetBtState *)d;
-    st->backend = WIFI_BACKEND_NMCLI;
-    ui_set_label_class(st->nm_btn, "tui-btn-active", NULL, TRUE);
-    ui_set_label_class(st->iwd_btn, "tui-btn-active", NULL, FALSE);
-    wifi_refresh_list(st);
+    switch_wifi_backend((NetBtState *)d, WIFI_BACKEND_NMCLI);
 }
 
 static void on_backend_iwd_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    NetBtState *st = (NetBtState *)d;
-    st->backend = WIFI_BACKEND_IWD;
-    ui_set_label_class(st->nm_btn, "tui-btn-active", NULL, FALSE);
-    ui_set_label_class(st->iwd_btn, "tui-btn-active", NULL, TRUE);
-    wifi_refresh_list(st);
+    switch_wifi_backend((NetBtState *)d, WIFI_BACKEND_IWD);
 }
 
 static void on_wifi_scan_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
     NetBtState *st = (NetBtState *)d;
     if (st->backend == WIFI_BACKEND_IWD && st->wlan_iface[0] != '\0') {
         const char *argv[] = {"iwctl", "station", st->wlan_iface, "scan", NULL};
-        run_wifi_async(st, argv, NULL);
+        run_wifi_async(st, argv, NULL, NULL);
         return;
     }
-    wifi_refresh_list(st);
+    wifi_refresh_list(st, TRUE);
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
-            const char *argv[] = {"nmcli", "connection", "down", "WaybarHotspot", NULL};
-            run_wifi_async(st, argv, NULL);
+            const char *con_name = "WaybarHotspot";
+            if (st->active_hs_con[0] != '\0') {
+                con_name = st->active_hs_con;
+            }
+            const char *argv[] = {"nmcli", "connection", "down", con_name, NULL};
+            run_wifi_async(st, argv, NULL, NULL);
         } else {
             const char *argv[] = {"iwctl", "ap", st->wlan_iface, "stop", NULL};
-            run_wifi_async(st, argv, NULL);
+            run_wifi_async(st, argv, NULL, NULL);
         }
         return;
     }
 
     const char *ssid = gtk_editable_get_text(GTK_EDITABLE(st->hs_ssid_entry));
     const char *pass = gtk_editable_get_text(GTK_EDITABLE(st->hs_pass_entry));
-    size_t slen = 0;
-    size_t plen = 0;
-    if (ssid) {
-        slen = strlen(ssid);
-    }
-    if (pass) {
-        plen = strlen(pass);
-    }
-
-    if (slen < 1 || slen > 32 || plen < 8 || plen > 63) {
-        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot SSID 1-32, key 8-63 chars");
+    if (!is_valid_wifi_str(ssid, 1, 32, FALSE) || !is_valid_wifi_str(pass, 8, 63, FALSE)) {
+        gtk_label_set_text(GTK_LABEL(st->wifi_status_lbl), "Hotspot SSID 1-32, key 8-63 (no leading '-')");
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
-        run_wifi_async(st, argv, NULL);
+        run_wifi_async(st, argv, NULL, NULL);
     } else {
         const char *argv[] = {"iwctl", "ap", st->wlan_iface, "start", ssid, pass, NULL};
-        run_wifi_async(st, argv, NULL);
+        run_wifi_async(st, argv, NULL, NULL);
     }
 }
 
-/* ---------------- Bluetooth & BlueZ MediaPlayer1 ---------------- */
+/* ---------------- Bluetooth & BlueZ D-Bus ---------------- */
 
-static void on_bt_cmd_done(GObject *src, GAsyncResult *res, gpointer user_data)
+static void on_bt_dbus_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
     NetBtState *st = (NetBtState *)user_data;
-    GSubprocess *proc = G_SUBPROCESS(src);
-    char *err_buf = NULL;
-    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, NULL);
-    gboolean success = ok && g_subprocess_get_successful(proc);
-    g_object_unref(proc);
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));
 
-    if (!g_atomic_int_get(&st->app->alive)) {
-        g_free(err_buf);
+    if (!cancelled && g_atomic_int_get(&st->app->alive)) {
+        if (reply) {
+            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "OK");
+            ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
+        } else {
+            if (err && err->message) {
+                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), err->message);
+            } else {
+                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "BT call failed");
+            }
+            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
+        }
+        bt_refresh_all(st);
+    }
+    if (reply) {
+        g_variant_unref(reply);
+    }
+    if (err) {
+        g_error_free(err);
+    }
+    net_bt_unref(st);
+}
+
+static gboolean on_bt_scan_timeout(gpointer user_data)
+{
+    NetBtState *st = (NetBtState *)user_data;
+    st->bt_scan_timer_id = 0;
+    if (g_atomic_int_get(&st->app->alive) && st->sys_bus && st->bt_adapter_path[0] != '\0') {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", st->bt_adapter_path,
+            "org.bluez.Adapter1", "StopDiscovery",
+            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
+    }
+    return G_SOURCE_REMOVE;
+}
+
+static void on_bt_pair_done(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    NetBtState *st = (NetBtState *)user_data;
+    GSubprocess *proc = G_SUBPROCESS(src);
+    char *err_buf = NULL;
+    GError *gerr = NULL;
+    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, NULL, &err_buf, &gerr);
+    gboolean success = ok && g_subprocess_get_successful(proc);
+    g_object_unref(proc);
+    gboolean cancelled = (gerr && g_error_matches(gerr, G_IO_ERROR, G_IO_ERROR_CANCELLED));
+    if (gerr) {
+        g_error_free(gerr);
+    }
+
+    if (!cancelled && g_atomic_int_get(&st->app->alive)) {
+        if (success) {
+            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Paired");
+            ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
+        } else {
+            if (err_buf && err_buf[0] != '\0') {
+                strip_ansi(err_buf);
+                g_strchomp(err_buf);
+                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), err_buf);
+            } else {
+                gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Pair failed");
+            }
+            ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
+        }
+        bt_refresh_all(st);
+    }
+    g_free(err_buf);
+    net_bt_unref(st);
+}
+
+static void on_bt_power_clicked(GtkButton *b, gpointer d)
+{
+    (void)b;
+    NetBtState *st = (NetBtState *)d;
+    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') {
         return;
     }
+    gboolean next_pow = !st->bt_powered;
+    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
+    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
+    g_dbus_connection_call(
+        st->sys_bus, "org.bluez", st->bt_adapter_path,
+        "org.freedesktop.DBus.Properties", "Set",
+        g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(next_pow)),
+        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
+        on_bt_dbus_done, net_bt_ref(st));
+}
 
-    if (success) {
-        gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "OK");
-        ui_set_label_class(st->bt_status_lbl, "tui-ok", "tui-err", TRUE);
-    } else {
-        if (err_buf && err_buf[0] != '\0') {
-            strip_ansi(err_buf);
-            g_strchomp(err_buf);
-            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), err_buf);
-        } else {
-            gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "BT command failed");
+static void on_bt_scan_clicked(GtkButton *b, gpointer d)
+{
+    (void)b;
+    NetBtState *st = (NetBtState *)d;
+    if (!st->sys_bus || st->bt_adapter_path[0] == '\0') {
+        return;
+    }
+    gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
+    ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
+    if (st->bt_scanning) {
+        if (st->bt_scan_timer_id != 0) {
+            g_source_remove(st->bt_scan_timer_id);
+            st->bt_scan_timer_id = 0;
         }
-        ui_set_label_class(st->bt_status_lbl, "tui-err", "tui-ok", TRUE);
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", st->bt_adapter_path,
+            "org.bluez.Adapter1", "StopDiscovery",
+            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
+    } else {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", st->bt_adapter_path,
+            "org.bluez.Adapter1", "StartDiscovery",
+            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
+        if (st->bt_scan_timer_id != 0) {
+            g_source_remove(st->bt_scan_timer_id);
+        }
+        st->bt_scan_timer_id = g_timeout_add_seconds(8, on_bt_scan_timeout, st);
     }
-
-    g_free(err_buf);
-    bt_refresh_all(st);
 }
 
-static void run_bt_async(NetBtState *st, const char *const *argv)
+static void on_bt_dev_action(GtkButton *btn, gpointer d)
 {
-    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL);
-    if (!proc) {
+    NetBtState *st = (NetBtState *)d;
+    const char *mac = (const char *)g_object_get_data(G_OBJECT(btn), "mac");
+    const char *path = (const char *)g_object_get_data(G_OBJECT(btn), "path");
+    const char *act = (const char *)g_object_get_data(G_OBJECT(btn), "act");
+    if (!is_valid_bt_mac(mac) || !path || path[0] != '/' || !act) {
         return;
     }
     gtk_label_set_text(GTK_LABEL(st->bt_status_lbl), "Working...");
     ui_set_label_class(st->bt_status_lbl, "tui-warn", "tui-err", TRUE);
-    g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_bt_cmd_done, st);
-}
 
-static void on_bt_power_clicked(GtkButton *b, gpointer d)
-{
-    (void)b;
-    NetBtState *st = (NetBtState *)d;
-    const char *mode = "on";
-    if (st->bt_powered) {
-        mode = "off";
+    if (strcmp(act, "pair") == 0) {
+        const char *argv[] = {"bluetoothctl", "--timeout", "12", "pair", mac, NULL};
+        GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, NULL);
+        if (proc) {
+            g_subprocess_communicate_utf8_async(proc, NULL, st->bt_cancel, on_bt_pair_done, net_bt_ref(st));
+        }
+        return;
     }
-    const char *argv[] = {"bluetoothctl", "power", mode, NULL};
-    run_bt_async(st, argv);
-}
 
-static void on_bt_scan_clicked(GtkButton *b, gpointer d)
-{
-    (void)b;
-    NetBtState *st = (NetBtState *)d;
-    const char *argv[] = {"bluetoothctl", "--timeout", "6", "scan", "on", NULL};
-    run_bt_async(st, argv);
-}
+    if (!st->sys_bus) {
+        return;
+    }
 
-static void on_bt_dev_action(GtkButton *btn, gpointer d)
-{
-    NetBtState *st = (NetBtState *)d;
-    const char *mac = (const char *)g_object_get_data(G_OBJECT(btn), "mac");
-    const char *act = (const char *)g_object_get_data(G_OBJECT(btn), "act");
-    if (!is_valid_bt_mac(mac) || !act) {
-        return;
+    if (strcmp(act, "connect") == 0) {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Connect",
+            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 12000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
+    } else if (strcmp(act, "disconnect") == 0) {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", path, "org.bluez.Device1", "Disconnect",
+            NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 5000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
+    } else if (strcmp(act, "remove") == 0 && st->bt_adapter_path[0] != '\0') {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", st->bt_adapter_path, "org.bluez.Adapter1", "RemoveDevice",
+            g_variant_new("(o)", path), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, st->bt_cancel,
+            on_bt_dbus_done, net_bt_ref(st));
     }
+}
 
-    if (strcmp(act, "pair") == 0) {
-        /* Run pair; user can click [CONN] after or trust on pair */
-        const char *argv[] = {"bluetoothctl", "--timeout", "10", "pair", mac, NULL};
-        run_bt_async(st, argv);
-    } else if (strcmp(act, "trust") == 0) {
-        const char *argv[] = {"bluetoothctl", "trust", mac, NULL};
-        run_bt_async(st, argv);
-    } else if (strcmp(act, "connect") == 0) {
-        const char *argv[] = {"bluetoothctl", "--timeout", "10", "connect", mac, NULL};
-        run_bt_async(st, argv);
-    } else if (strcmp(act, "disconnect") == 0) {
-        const char *argv[] = {"bluetoothctl", "disconnect", mac, NULL};
-        run_bt_async(st, argv);
-    } else if (strcmp(act, "remove") == 0) {
-        const char *argv[] = {"bluetoothctl", "remove", mac, NULL};
-        run_bt_async(st, argv);
-    }
-}
-
 static void call_bluez_player_method(NetBtState *st, const char *method)
 {
-    if (st->bt_player_path[0] == '\0') {
-        return;
-    }
-    GError *err = NULL;
-    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
-    if (!sys) {
-        if (err) {
-            g_error_free(err);
-        }
+    if (st->bt_player_path[0] == '\0' || !st->sys_bus) {
         return;
     }
-    g_dbus_connection_call(sys, "org.bluez", st->bt_player_path,
+    g_dbus_connection_call(st->sys_bus, "org.bluez", st->bt_player_path,
                            "org.bluez.MediaPlayer1", method,
-                           NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
-    g_object_unref(sys);
+                           NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel, NULL, NULL);
 }
 ...
-static void refresh_bluez_media_player(NetBtState *st)
-{
-    st->bt_player_path[0] = '\0';
-    gtk_widget_set_visible(st->bt_player_row, FALSE);
-
-    GError *err = NULL;
-    GDBusConnection *sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
-    if (!sys) {
-        if (err) {
-            g_error_free(err);
-        }
-        return;
-    }
-
-    GVariant *res = g_dbus_connection_call_sync(
-        sys, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
-        "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
-        G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
-
-    if (res) {
-        GVariant *objs = NULL;
-        g_variant_get(res, "(@a{oa{sa{sv}}})", &objs);
-        GVariantIter iter;
-        const char *obj_path = NULL;
-        GVariant *ifaces = NULL;
-        g_variant_iter_init(&iter, objs);
-        while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
-            GVariant *mp = g_variant_lookup_value(ifaces, "org.bluez.MediaPlayer1", G_VARIANT_TYPE("a{sv}"));
-            if (mp) {
-                snprintf(st->bt_player_path, sizeof(st->bt_player_path), "%s", obj_path);
-                const char *status = NULL;
-                g_variant_lookup(mp, "Status", "&s", &status);
-                const char *title = NULL;
-                const char *artist = NULL;
-                GVariant *track = g_variant_lookup_value(mp, "Track", G_VARIANT_TYPE("a{sv}"));
-                if (track) {
-                    g_variant_lookup(track, "Title", "&s", &title);
-                    g_variant_lookup(track, "Artist", "&s", &artist);
-                    g_variant_unref(track);
-                }
-
-                char info[192];
-                const char *st_txt = "active";
-                if (status && status[0] != '\0') {
-                    st_txt = status;
-                }
-                if (title && title[0] != '\0') {
-                    if (artist && artist[0] != '\0') {
-                        snprintf(info, sizeof(info), "BT: %s - %s [%s]", artist, title, st_txt);
-                    } else {
-                        snprintf(info, sizeof(info), "BT: %s [%s]", title, st_txt);
-                    }
-                } else {
-                    const char *idle_txt = "ready";
-                    if (status && status[0] != '\0') {
-                        idle_txt = status;
-                    }
-                    snprintf(info, sizeof(info), "BT Audio [%s]", idle_txt);
-                }
-                gtk_label_set_text(GTK_LABEL(st->bt_player_lbl), info);
-                gtk_widget_set_visible(st->bt_player_row, TRUE);
-                g_variant_unref(mp);
-                g_variant_unref(ifaces);
-                break;
-            }
-            g_variant_unref(ifaces);
-        }
-        g_variant_unref(objs);
-        g_variant_unref(res);
-    }
-
-    g_object_unref(sys);
-}
-
-static void parse_bt_mac_list(const char *output, BtDev *devs, int *count, int max_devs, gboolean set_conn, gboolean set_paired)
-{
-...
-}
-
 static void populate_bt_rows(NetBtState *st, BtDev *devs, int count)
 {
     GtkWidget *child = gtk_widget_get_first_child(st->bt_list);
     while (child) {
         GtkWidget *next = gtk_widget_get_next_sibling(child);
         gtk_list_box_remove(GTK_LIST_BOX(st->bt_list), child);
         child = next;
     }
 ...
         if (devs[i].connected) {
             GtkWidget *d_btn = gtk_button_new_with_label("[DISC]");
             gtk_widget_add_css_class(d_btn, "tui-btn");
             gtk_widget_add_css_class(d_btn, "tui-btn-warn");
             g_object_set_data_full(G_OBJECT(d_btn), "mac", g_strdup(devs[i].mac), g_free);
+            g_object_set_data_full(G_OBJECT(d_btn), "path", g_strdup(devs[i].obj_path), g_free);
             g_object_set_data(G_OBJECT(d_btn), "act", "disconnect");
             g_signal_connect(d_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
             gtk_box_append(GTK_BOX(row), d_btn);
         } else if (devs[i].paired) {
             GtkWidget *c_btn = gtk_button_new_with_label("[CONN]");
             gtk_widget_add_css_class(c_btn, "tui-btn");
             g_object_set_data_full(G_OBJECT(c_btn), "mac", g_strdup(devs[i].mac), g_free);
+            g_object_set_data_full(G_OBJECT(c_btn), "path", g_strdup(devs[i].obj_path), g_free);
             g_object_set_data(G_OBJECT(c_btn), "act", "connect");
             g_signal_connect(c_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
 
             GtkWidget *r_btn = gtk_button_new_with_label("[DEL]");
             gtk_widget_add_css_class(r_btn, "tui-btn");
             gtk_widget_add_css_class(r_btn, "tui-btn-danger");
             g_object_set_data_full(G_OBJECT(r_btn), "mac", g_strdup(devs[i].mac), g_free);
+            g_object_set_data_full(G_OBJECT(r_btn), "path", g_strdup(devs[i].obj_path), g_free);
             g_object_set_data(G_OBJECT(r_btn), "act", "remove");
             g_signal_connect(r_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
 
             gtk_box_append(GTK_BOX(row), c_btn);
             gtk_box_append(GTK_BOX(row), r_btn);
         } else {
             GtkWidget *p_btn = gtk_button_new_with_label("[PAIR]");
             gtk_widget_add_css_class(p_btn, "tui-btn");
             gtk_widget_add_css_class(p_btn, "tui-btn-accent");
             g_object_set_data_full(G_OBJECT(p_btn), "mac", g_strdup(devs[i].mac), g_free);
+            g_object_set_data_full(G_OBJECT(p_btn), "path", g_strdup(devs[i].obj_path), g_free);
             g_object_set_data(G_OBJECT(p_btn), "act", "pair");
             g_signal_connect(p_btn, "clicked", G_CALLBACK(on_bt_dev_action), st);
             gtk_box_append(GTK_BOX(row), p_btn);
         }
 
         gtk_list_box_append(GTK_LIST_BOX(st->bt_list), row);
     }
 }
 
-static gboolean on_bt_poll_finished_main(gpointer user_data)
+static int cmp_bt_dev(const void *a, const void *b)
 {
-    BtPollResult *res = (BtPollResult *)user_data;
-
-    NetBtState *st = res->st;
-    if (g_atomic_int_get(&st->app->alive)) {
-        st->bt_busy = FALSE;
-        st->bt_powered = res->powered;
-        st->bt_scanning = res->discovering;
-
-        if (st->bt_powered) {
-            gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: ON]");
-            ui_set_label_class(st->bt_pwr_btn, "tui-btn-ok", "tui-btn-danger", TRUE);
-        } else {
-            gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: OFF]");
-            ui_set_label_class(st->bt_pwr_btn, "tui-btn-danger", "tui-btn-ok", TRUE);
-        }
-
-        if (st->bt_scanning) {
-            gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN...]");
-        } else {
-            gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN]");
-        }
-
-        populate_bt_rows(st, res->devs, res->count);
-        refresh_bluez_media_player(st);
+    const BtDev *da = (const BtDev *)a;
+    const BtDev *db = (const BtDev *)b;
+    int ra = 0;
+    int rb = 0;
+    if (da->connected) {
+        ra = 2;
+    } else if (da->paired) {
+        ra = 1;
     }
-
-    g_free(res);
-    return G_SOURCE_REMOVE;
+    if (db->connected) {
+        rb = 2;
+    } else if (db->paired) {
+        rb = 1;
+    }
+    if (ra != rb) {
+        return rb - ra;
+    }
+    return g_ascii_strcasecmp(da->name, db->name);
 }
 
-static char *run_sync_capture(const char *const *argv)
+static void on_bluez_objects_ready(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
-    if (!p) {
-        return NULL;
+    NetBtState *st = (NetBtState *)user_data;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    st->bt_busy = FALSE;
+    if (err) {
+        g_error_free(err);
+    }
+    if (!reply || !g_atomic_int_get(&st->app->alive)) {
+        if (reply) {
+            g_variant_unref(reply);
+        }
+        net_bt_unref(st);
+        return;
     }
-    char *out = NULL;
-    g_subprocess_communicate_utf8(p, NULL, NULL, &out, NULL, NULL);
-    g_object_unref(p);
-    return out;
-}
 
-static gpointer bt_poll_worker(gpointer user_data)
-{
-    NetBtState *st = (NetBtState *)user_data;
+    BtDev devs[24];
+    int count = 0;
+    gboolean powered = FALSE;
+    gboolean discovering = FALSE;
+    st->bt_adapter_path[0] = '\0';
+    st->bt_player_path[0] = '\0';
+    gtk_widget_set_visible(st->bt_player_row, FALSE);
 
-    BtPollResult *res = g_new0(BtPollResult, 1);
-    res->st = st;
+    GVariant *objs = NULL;
+    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objs);
+    GVariantIter iter;
+    const char *obj_path = NULL;
+    GVariant *ifaces = NULL;
+    g_variant_iter_init(&iter, objs);
+    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
+        GVariant *adp = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
+        if (adp) {
+            if (st->bt_adapter_path[0] == '\0') {
+                snprintf(st->bt_adapter_path, sizeof(st->bt_adapter_path), "%s", obj_path);
+                g_variant_lookup(adp, "Powered", "b", &powered);
+                g_variant_lookup(adp, "Discovering", "b", &discovering);
+            }
+            g_variant_unref(adp);
+        }
 
-    const char *show_argv[] = {"bluetoothctl", "show", NULL};
-    char *show_out = run_sync_capture(show_argv);
-    if (show_out) {
-        strip_ansi(show_out);
-        if (strstr(show_out, "Powered: yes")) {
-            res->powered = TRUE;
+        GVariant *dev = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"));
+        if (dev) {
+            if (count < 24) {
+                const char *addr = NULL;
+                const char *name = NULL;
+                const char *alias = NULL;
+                gboolean conn = FALSE;
+                gboolean paired = FALSE;
+                g_variant_lookup(dev, "Address", "&s", &addr);
+                g_variant_lookup(dev, "Name", "&s", &name);
+                g_variant_lookup(dev, "Alias", "&s", &alias);
+                g_variant_lookup(dev, "Connected", "b", &conn);
+                g_variant_lookup(dev, "Paired", "b", &paired);
+
+                if (addr && is_valid_bt_mac(addr)) {
+                    BtDev *d = &devs[count++];
+                    memset(d, 0, sizeof(*d));
+                    d->battery = -1;
+                    d->connected = conn;
+                    d->paired = paired;
+                    snprintf(d->obj_path, sizeof(d->obj_path), "%s", obj_path);
+                    snprintf(d->mac, sizeof(d->mac), "%s", addr);
+                    if (alias && alias[0] != '\0') {
+                        snprintf(d->name, sizeof(d->name), "%s", alias);
+                    } else if (name && name[0] != '\0') {
+                        snprintf(d->name, sizeof(d->name), "%s", name);
+                    } else {
+                        snprintf(d->name, sizeof(d->name), "%s", addr);
+                    }
+                    GVariant *bat = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE("a{sv}"));
+                    if (bat) {
+                        guchar pct = 0;
+                        if (g_variant_lookup(bat, "Percentage", "y", &pct)) {
+                            d->battery = (int)pct;
+                        }
+                        g_variant_unref(bat);
+                    }
+                }
+            }
+            g_variant_unref(dev);
         }
-        if (strstr(show_out, "Discovering: yes")) {
-            res->discovering = TRUE;
+
+        GVariant *mp = g_variant_lookup_value(ifaces, "org.bluez.MediaPlayer1", G_VARIANT_TYPE("a{sv}"));
+        if (mp) {
+            if (st->bt_player_path[0] == '\0') {
+                snprintf(st->bt_player_path, sizeof(st->bt_player_path), "%s", obj_path);
+                const char *status = NULL;
+                const char *title = NULL;
+                const char *artist = NULL;
+                g_variant_lookup(mp, "Status", "&s", &status);
+                GVariant *track = g_variant_lookup_value(mp, "Track", G_VARIANT_TYPE("a{sv}"));
+                if (track) {
+                    g_variant_lookup(track, "Title", "&s", &title);
+                    g_variant_lookup(track, "Artist", "&s", &artist);
+                    g_variant_unref(track);
+                }
+                char info[192];
+                const char *st_txt = "active";
+                if (status && status[0] != '\0') {
+                    st_txt = status;
+                }
+                if (title && title[0] != '\0') {
+                    if (artist && artist[0] != '\0') {
+                        snprintf(info, sizeof(info), "BT: %s - %s [%s]", artist, title, st_txt);
+                    } else {
+                        snprintf(info, sizeof(info), "BT: %s [%s]", title, st_txt);
+                    }
+                } else {
+                    const char *idle_txt = "ready";
+                    if (status && status[0] != '\0') {
+                        idle_txt = status;
+                    }
+                    snprintf(info, sizeof(info), "BT Audio [%s]", idle_txt);
+                }
+                gtk_label_set_text(GTK_LABEL(st->bt_player_lbl), info);
+                gtk_widget_set_visible(st->bt_player_row, TRUE);
+            }
+            g_variant_unref(mp);
         }
-        g_free(show_out);
+        g_variant_unref(ifaces);
     }
+    g_variant_unref(objs);
+    g_variant_unref(reply);
 
-    const char *conn_argv[] = {"bluetoothctl", "devices", "Connected", NULL};
-    char *conn_out = run_sync_capture(conn_argv);
-    parse_bt_mac_list(conn_out, res->devs, &res->count, 24, TRUE, TRUE);
-    g_free(conn_out);
+    st->bt_powered = powered;
+    st->bt_scanning = discovering;
+    if (st->bt_powered) {
+        gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: ON]");
+        ui_set_label_class(st->bt_pwr_btn, "tui-btn-ok", "tui-btn-danger", TRUE);
+    } else {
+        gtk_button_set_label(GTK_BUTTON(st->bt_pwr_btn), "[PWR: OFF]");
+        ui_set_label_class(st->bt_pwr_btn, "tui-btn-danger", "tui-btn-ok", TRUE);
+    }
+    if (st->bt_scanning) {
+        gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN...]");
+    } else {
+        gtk_button_set_label(GTK_BUTTON(st->bt_scan_btn), "[SCAN]");
+    }
 
-    const char *pair_argv[] = {"bluetoothctl", "devices", "Paired", NULL};
-    char *pair_out = run_sync_capture(pair_argv);
-    parse_bt_mac_list(pair_out, res->devs, &res->count, 24, FALSE, TRUE);
-    g_free(pair_out);
+    if (count > 1) {
+        qsort(devs, (size_t)count, sizeof(BtDev), cmp_bt_dev);
+    }
+    populate_bt_rows(st, devs, count);
+    net_bt_unref(st);
+}
 
-    const char *all_argv[] = {"bluetoothctl", "devices", NULL};
-    char *all_out = run_sync_capture(all_argv);
-    parse_bt_mac_list(all_out, res->devs, &res->count, 24, FALSE, FALSE);
-    g_free(all_out);
+static gboolean on_bt_debounce_fire(gpointer user_data)
+{
+    NetBtState *st = (NetBtState *)user_data;
+    st->bt_debounce_id = 0;
+    if (st->active) {
+        bt_refresh_all(st);
+    }
+    return G_SOURCE_REMOVE;
+}
 
-    for (int i = 0; i < res->count; i++) {
-        if (!res->devs[i].connected) {
-            continue;
-        }
-        const char *info_argv[] = {"bluetoothctl", "info", res->devs[i].mac, NULL};
-        char *info_out = run_sync_capture(info_argv);
-        if (info_out) {
-            strip_ansi(info_out);
-            const char *bat = strstr(info_out, "Battery Percentage:");
-            if (bat) {
-                const char *paren = strchr(bat, '(');
-                if (paren) {
-                    res->devs[i].battery = atoi(paren + 1);
-                }
-            }
-            g_free(info_out);
-        }
+static void on_bluez_signal(GDBusConnection *conn, const char *sender, const char *path,
+                            const char *iface, const char *sig, GVariant *params, gpointer user_data)
+{
+    (void)conn;
+    (void)sender;
+    (void)path;
+    (void)iface;
+    (void)sig;
+    (void)params;
+    NetBtState *st = (NetBtState *)user_data;
+    if (!g_atomic_int_get(&st->app->alive) || !st->active) {
+        return;
     }
+    if (st->bt_debounce_id == 0) {
+        st->bt_debounce_id = g_timeout_add(120, on_bt_debounce_fire, st);
+    }
+}
 
-    g_idle_add(on_bt_poll_finished_main, res);
-    return NULL;
+static void on_bt_sys_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    (void)src;
+    NetBtState *st = (NetBtState *)user_data;
+    GError *err = NULL;
+    GDBusConnection *bus = g_bus_get_finish(res, &err);
+    if (!bus) {
+        st->bt_busy = FALSE;
+        if (err) {
+            g_error_free(err);
+        }
+        net_bt_unref(st);
+        return;
+    }
+    if (g_atomic_int_get(&st->app->alive) && st->active) {
+        if (!st->sys_bus) {
+            st->sys_bus = bus;
+        } else {
+            g_object_unref(bus);
+        }
+        if (st->bt_add_sig_id == 0) {
+            st->bt_add_sig_id = g_dbus_connection_signal_subscribe(
+                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
+                "InterfacesAdded", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
+                on_bluez_signal, st, NULL);
+        }
+        if (st->bt_rem_sig_id == 0) {
+            st->bt_rem_sig_id = g_dbus_connection_signal_subscribe(
+                st->sys_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
+                "InterfacesRemoved", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
+                on_bluez_signal, st, NULL);
+        }
+        if (st->bt_prop_sig_id == 0) {
+            st->bt_prop_sig_id = g_dbus_connection_signal_subscribe(
+                st->sys_bus, "org.bluez", "org.freedesktop.DBus.Properties",
+                "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
+                on_bluez_signal, st, NULL);
+        }
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
+            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
+            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
+            on_bluez_objects_ready, net_bt_ref(st));
+    } else {
+        st->bt_busy = FALSE;
+        g_object_unref(bus);
+    }
+    net_bt_unref(st);
 }
 
 static void bt_refresh_all(NetBtState *st)
 {
-    if (!st || st->bt_busy) {
+    if (!st || !st->active || st->bt_busy) {
         return;
     }
     st->bt_busy = TRUE;
-    GThread *t = g_thread_new("bt-poll", bt_poll_worker, st);
-    g_thread_unref(t);
+    if (st->sys_bus) {
+        g_dbus_connection_call(
+            st->sys_bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager",
+            "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
+            G_DBUS_CALL_FLAGS_NONE, 2000, st->bt_cancel,
+            on_bluez_objects_ready, net_bt_ref(st));
+    } else {
+        g_bus_get(G_BUS_TYPE_SYSTEM, st->bt_cancel, on_bt_sys_bus_ready, net_bt_ref(st));
+    }
 }
 
-static WifiBackend detect_initial_backend(void)
+static void on_detect_nm_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    const char *nm_chk[] = {"nmcli", "-t", "-f", "RUNNING", "general", NULL};
-    char *out = run_sync_capture(nm_chk);
-    if (out) {
-        gboolean running = (strstr(out, "running") != NULL);
-        g_free(out);
-        if (running) {
-            return WIFI_BACKEND_NMCLI;
-        }
+    NetBtState *st = (NetBtState *)user_data;
+    GSubprocess *proc = G_SUBPROCESS(src);
+    char *out = NULL;
+    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
+    g_object_unref(proc);
+    if (g_atomic_int_get(&st->app->alive)) {
+        gboolean nm_running = (ok && out && strstr(out, "running") != NULL);
+        if (!nm_running && st->backend == WIFI_BACKEND_NMCLI) {
+            switch_wifi_backend(st, WIFI_BACKEND_IWD);
+        }
     }
-
-    const char *iwd_chk[] = {"iwctl", "device", "list", NULL};
-    char *iout = run_sync_capture(iwd_chk);
-    if (iout) {
-        g_free(iout);
-        return WIFI_BACKEND_IWD;
-    }
-    return WIFI_BACKEND_NMCLI;
+    g_free(out);
+    net_bt_unref(st);
 }
 
 NetBtState *net_bt_module_create(AppState *app, GtkBox *container)
 {
     NetBtState *st = g_new0(NetBtState, 1);
+    g_atomic_int_set(&st->refcount, 1);
     st->app = app;
-    st->backend = detect_initial_backend();
+    st->backend = WIFI_BACKEND_NMCLI;
+    st->wifi_cancel = g_cancellable_new();
+    st->bt_cancel = g_cancellable_new();
+
+    const char *nm_chk[] = {"nmcli", "-t", "-f", "RUNNING", "general", NULL};
+    GSubprocess *proc = g_subprocess_newv(nm_chk, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
+    if (proc) {
+        g_subprocess_communicate_utf8_async(proc, NULL, st->wifi_cancel, on_detect_nm_done, net_bt_ref(st));
+    }
 ...
     st->pw_entry = gtk_password_entry_new();
     gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(st->pw_entry), TRUE);
     gtk_widget_add_css_class(st->pw_entry, "tui-entry");
     gtk_widget_set_hexpand(st->pw_entry, TRUE);
+    g_signal_connect(st->pw_entry, "activate", G_CALLBACK(on_pw_entry_activate), st);
 ...
+void net_bt_module_set_active(NetBtState *st, gboolean active)
+{
+    if (!st || st->active == active) {
+        return;
+    }
+    st->active = active;
+    if (active) {
+        if (!st->wifi_cancel) {
+            st->wifi_cancel = g_cancellable_new();
+        }
+        if (!st->bt_cancel) {
+            st->bt_cancel = g_cancellable_new();
+        }
+        wifi_refresh_list(st, FALSE);
+        bt_refresh_all(st);
+    } else {
+        if (st->bt_debounce_id != 0) {
+            g_source_remove(st->bt_debounce_id);
+            st->bt_debounce_id = 0;
+        }
+        if (st->bt_scan_timer_id != 0) {
+            g_source_remove(st->bt_scan_timer_id);
+            st->bt_scan_timer_id = 0;
+        }
+        st->wifi_busy = FALSE;
+        st->bt_busy = FALSE;
+        if (st->wifi_cancel) {
+            g_cancellable_cancel(st->wifi_cancel);
+            g_clear_object(&st->wifi_cancel);
+        }
+        if (st->bt_cancel) {
+            g_cancellable_cancel(st->bt_cancel);
+            g_clear_object(&st->bt_cancel);
+        }
+    }
+}
+
 void net_bt_module_refresh(NetBtState *st)
 {
-    wifi_refresh_list(st);
+    if (!st || !st->active) {
+        return;
+    }
+    wifi_refresh_list(st, FALSE);
     bt_refresh_all(st);
 }
 
 void net_bt_module_destroy(NetBtState *st)
 {
-    g_free(st);
+    if (!st) {
+        return;
+    }
+    st->active = FALSE;
+    if (st->bt_debounce_id != 0) {
+        g_source_remove(st->bt_debounce_id);
+        st->bt_debounce_id = 0;
+    }
+    if (st->bt_scan_timer_id != 0) {
+        g_source_remove(st->bt_scan_timer_id);
+        st->bt_scan_timer_id = 0;
+    }
+    if (st->sys_bus) {
+        if (st->bt_add_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_add_sig_id);
+            st->bt_add_sig_id = 0;
+        }
+        if (st->bt_rem_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_rem_sig_id);
+            st->bt_rem_sig_id = 0;
+        }
+        if (st->bt_prop_sig_id != 0) {
+            g_dbus_connection_signal_unsubscribe(st->sys_bus, st->bt_prop_sig_id);
+            st->bt_prop_sig_id = 0;
+        }
+    }
+    if (st->wifi_cancel) {
+        g_cancellable_cancel(st->wifi_cancel);
+    }
+    if (st->bt_cancel) {
+        g_cancellable_cancel(st->bt_cancel);
+    }
+    net_bt_unref(st);
 }
```

```diff
--- a/tray_widgets.c
+++ b/tray_widgets.c
@@ -8,14 +8,17 @@
 #include <unistd.h>
 
 typedef struct {
+    volatile gint refcount;
+    gboolean removed;
     char *service_id;
     char *bus_name;
     char *obj_path;
     char *menu_path;
     guint prop_sig_id;
+    GCancellable *cancel;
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
+    volatile gint refcount;
     AppState *app;
+    GCancellable *cancel;
+    gboolean initialized_lazy;
 
     /* SNI Watcher */
     GDBusConnection *session_bus;
+    GDBusConnection *sys_bus;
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
+    gboolean idle_busy;
     gboolean weather_busy;
     gboolean updates_busy;
+    gboolean upgrade_busy;
 
     /* Power */
     GtkWidget *confirm_box;
     GtkWidget *confirm_lbl;
     PendingPowerAction pending_power;
 };
 ...
-static void free_sni_item(gpointer ptr)
+static SniItem *sni_item_ref(SniItem *it)
+{
+    g_atomic_int_inc(&it->refcount);
+    return it;
+}
+
+static void sni_item_unref(gpointer ptr)
 {
     SniItem *it = (SniItem *)ptr;
     if (!it) {
         return;
     }
-    if (it->owner && it->owner->session_bus && it->prop_sig_id != 0) {
-        g_dbus_connection_signal_unsubscribe(it->owner->session_bus, it->prop_sig_id);
-        it->prop_sig_id = 0;
+    if (g_atomic_int_dec_and_test(&it->refcount)) {
+        g_clear_object(&it->cancel);
+        g_free(it->service_id);
+        g_free(it->bus_name);
+        g_free(it->obj_path);
+        g_free(it->menu_path);
+        g_free(it);
     }
-    g_free(it->service_id);
-    g_free(it->bus_name);
-    g_free(it->obj_path);
-    g_free(it->menu_path);
-    g_free(it);
 }
 
+static TrayWidgetsState *tray_ref(TrayWidgetsState *st)
+{
+    g_atomic_int_inc(&st->refcount);
+    return st;
+}
+
+static void tray_unref(TrayWidgetsState *st)
+{
+    if (!st) {
+        return;
+    }
+    if (g_atomic_int_dec_and_test(&st->refcount)) {
+        g_clear_object(&st->cancel);
+        if (st->items) {
+            g_ptr_array_free(st->items, TRUE);
+        }
+        if (st->watcher_node) {
+            g_dbus_node_info_unref(st->watcher_node);
+        }
+        g_clear_object(&st->session_bus);
+        g_clear_object(&st->sys_bus);
+        g_free(st);
+    }
+}
 ...
 static void on_sni_props_fetched(GObject *src, GAsyncResult *res, gpointer user_data)
 {
     SniItem *it = (SniItem *)user_data;
     GError *err = NULL;
     GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
     if (!reply) {
         if (err) {
             g_error_free(err);
         }
+        sni_item_unref(it);
         return;
     }
 
-    if (it->owner && g_atomic_int_get(&it->owner->app->alive)) {
+    if (!it->removed && it->owner && g_atomic_int_get(&it->owner->app->alive)) {
         GVariant *dict = NULL;
         g_variant_get(reply, "(@a{sv})", &dict);
         if (dict) {
             apply_sni_properties(it, dict);
             g_variant_unref(dict);
         }
     }
     g_variant_unref(reply);
+    sni_item_unref(it);
 }
 
 static void fetch_sni_props(SniItem *it)
 {
-    if (!it->owner || !it->owner->session_bus) {
+    if (it->removed || !it->owner || !it->owner->session_bus) {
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
-        NULL,
+        it->cancel,
         on_sni_props_fetched,
-        it);
+        sni_item_ref(it));
 }
 ...
+typedef struct {
+    SniItem *it;
+    char *menu_path;
+} SniMenuReq;
+
+static void free_sni_menu_req(SniMenuReq *req)
+{
+    g_free(req->menu_path);
+    sni_item_unref(req->it);
+    g_free(req);
+}
+
 static void on_dbusmenu_layout_ready(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    SniItem *it = (SniItem *)user_data;
+    SniMenuReq *req = (SniMenuReq *)user_data;
+    SniItem *it = req->it;
     GError *err = NULL;
     GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
     if (!reply) {
         if (err) {
             g_error_free(err);
         }
+        free_sni_menu_req(req);
         return;
     }
 
-    if (!it->owner || !g_atomic_int_get(&it->owner->app->alive)) {
+    if (it->removed || !it->owner || !g_atomic_int_get(&it->owner->app->alive)) {
         g_variant_unref(reply);
+        free_sni_menu_req(req);
         return;
     }
 ...
     g_object_unref(menu);
+    free_sni_menu_req(req);
+}
+
+static void on_about_to_show_done(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    SniMenuReq *req = (SniMenuReq *)user_data;
+    SniItem *it = req->it;
+    GError *err = NULL;
+    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
+    gboolean cancelled = (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED));
+    if (reply) {
+        g_variant_unref(reply);
+    }
+    if (err) {
+        g_error_free(err);
+    }
+
+    if (cancelled || it->removed || !it->owner || !it->owner->session_bus ||
+        !g_atomic_int_get(&it->owner->app->alive)) {
+        free_sni_menu_req(req);
+        return;
+    }
+
+    const char *props[] = {NULL};
+    g_dbus_connection_call(
+        it->owner->session_bus, it->bus_name, req->menu_path,
+        "com.canonical.dbusmenu", "GetLayout",
+        g_variant_new("(ii^as)", 0, -1, props),
+        G_VARIANT_TYPE("(u(ia{sv}av))"),
+        G_DBUS_CALL_FLAGS_NONE, 2000, it->cancel,
+        on_dbusmenu_layout_ready, req);
 }
 ...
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
+        SniMenuReq *req = g_new0(SniMenuReq, 1);
+        req->it = sni_item_ref(it);
+        req->menu_path = g_strdup(it->menu_path);
+
         g_dbus_connection_call(
-            it->owner->session_bus, it->bus_name, it->menu_path,
+            it->owner->session_bus, it->bus_name, req->menu_path,
             "com.canonical.dbusmenu", "AboutToShow",
-            g_variant_new("(i)", 0), NULL,
-            G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL, NULL);
-
-        const char *props[] = {NULL};
-        g_dbus_connection_call(
-            it->owner->session_bus, it->bus_name, it->menu_path,
-            "com.canonical.dbusmenu", "GetLayout",
-            g_variant_new("(ii^as)", 0, -1, props),
-            G_VARIANT_TYPE("(u(ia{sv}av))"),
-            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, on_dbusmenu_layout_ready, it);
+            g_variant_new("(i)", 0), G_VARIANT_TYPE("(b)"),
+            G_DBUS_CALL_FLAGS_NONE, 500, it->cancel,
+            on_about_to_show_done, req);
     } else {
         g_dbus_connection_call(
             it->owner->session_bus, it->bus_name, it->obj_path,
             "org.kde.StatusNotifierItem", "ContextMenu",
             g_variant_new("(ii)", 0, 0), NULL,
-            G_DBUS_CALL_FLAGS_NONE, 1500, NULL, NULL, NULL);
+            G_DBUS_CALL_FLAGS_NONE, 1500, it->cancel, NULL, NULL);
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
+        if (!sender || !g_dbus_is_name(sender)) {
+            return;
+        }
         bus_name = g_strdup(sender);
         obj_path = g_strdup(arg);
     } else {
+        if (!g_dbus_is_name(arg)) {
+            return;
+        }
         bus_name = g_strdup(arg);
         obj_path = g_strdup("/StatusNotifierItem");
     }
+    if (!g_variant_is_object_path(obj_path)) {
+        g_free(bus_name);
+        g_free(obj_path);
+        return;
+    }
 
     char *service_id = g_strdup_printf("%s%s", bus_name, obj_path);
     if (find_sni_by_service(st, service_id)) {
         g_free(service_id);
         g_free(bus_name);
         g_free(obj_path);
         return;
     }
 
     SniItem *it = g_new0(SniItem, 1);
+    g_atomic_int_set(&it->refcount, 1);
     it->owner = st;
+    it->cancel = g_cancellable_new();
     it->service_id = service_id;
     it->bus_name = bus_name;
     it->obj_path = obj_path;
 ...
 }
 ...
 static void on_name_owner_changed(GDBusConnection *conn, const char *sender, const char *path,
                                   const char *iface, const char *sig, GVariant *params, gpointer user_data)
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
+            it->removed = TRUE;
+            g_cancellable_cancel(it->cancel);
+            if (st->session_bus && it->prop_sig_id != 0) {
+                g_dbus_connection_signal_unsubscribe(st->session_bus, it->prop_sig_id);
+                it->prop_sig_id = 0;
+            }
+            if (st->active_popover && gtk_widget_get_parent(GTK_WIDGET(st->active_popover)) == it->btn) {
+                gtk_widget_unparent(GTK_WIDGET(st->active_popover));
+                st->active_popover = NULL;
+            }
             GtkWidget *flow_child = gtk_widget_get_parent(it->btn);
             if (flow_child) {
                 gtk_flow_box_remove(GTK_FLOW_BOX(st->tray_flow), flow_child);
             }
-            if (st->active_popover && gtk_widget_get_parent(GTK_WIDGET(st->active_popover)) == it->btn) {
-                gtk_widget_unparent(GTK_WIDGET(st->active_popover));
-                st->active_popover = NULL;
-            }
+            it->owner = NULL;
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
 
+static void on_watcher_name_lost(GDBusConnection *conn, const char *name, gpointer user_data)
+{
+    (void)conn;
+    (void)name;
+    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
+    gtk_label_set_text(GTK_LABEL(st->tray_empty_lbl), "SNI watcher owned by another tray");
+    gtk_widget_set_visible(st->tray_empty_lbl, TRUE);
+}
+
 static void on_watcher_bus_acquired(GDBusConnection *conn, const char *name, gpointer user_data)
 {
     (void)name;
     TrayWidgetsState *st = (TrayWidgetsState *)user_data;
-    st->session_bus = conn;
+    st->session_bus = g_object_ref(conn);
 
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
 
-static gboolean on_weather_main(gpointer user_data)
+static void sanitize_weather_text(char *s)
 {
-    WeatherRes *wr = (WeatherRes *)user_data;
-    if (g_atomic_int_get(&wr->st->app->alive)) {
-        wr->st->weather_busy = FALSE;
-        if (wr->text && wr->text[0] != '\0') {
-            g_strstrip(wr->text);
-            gtk_label_set_text(GTK_LABEL(wr->st->weather_lbl), wr->text);
-        } else {
-            gtk_label_set_text(GTK_LABEL(wr->st->weather_lbl), "Weather: N/A");
+    if (!s || !g_utf8_validate(s, -1, NULL)) {
+        if (s) {
+            s[0] = '\0';
         }
+        return;
     }
-    g_free(wr->text);
-    g_free(wr);
-    return G_SOURCE_REMOVE;
+    if (strchr(s, '<') != NULL || strstr(s, "Unknown location") != NULL) {
+        s[0] = '\0';
+        return;
+    }
+    char *rd = s;
+    char *wr = s;
+    gboolean prev_space = TRUE;
+    while (*rd) {
+        unsigned char c = (unsigned char)*rd;
+        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
+            if (!prev_space) {
+                *wr++ = ' ';
+                prev_space = TRUE;
+            }
+        } else if (c >= 0x20 && c != 0x7F) {
+            *wr++ = *rd;
+            prev_space = FALSE;
+        }
+        rd++;
+    }
+    if (wr > s && wr[-1] == ' ') {
+        wr--;
+    }
+    *wr = '\0';
+    if (strlen(s) > 72) {
+        s[0] = '\0';
+    }
 }
 
-static gpointer weather_worker(gpointer user_data)
+static void on_weather_task_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
-    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
+    (void)src;
+    WeatherRes *wr = (WeatherRes *)user_data;
+    TrayWidgetsState *st = wr->st;
+    (void)g_task_propagate_boolean(G_TASK(res), NULL);
+
+    if (g_atomic_int_get(&st->app->alive)) {
+        st->weather_busy = FALSE;
+        if (wr->text) {
+            sanitize_weather_text(wr->text);
+        }
+        if (wr->text && wr->text[0] != '\0') {
+            gtk_label_set_text(GTK_LABEL(st->weather_lbl), wr->text);
+        } else {
+            gtk_label_set_text(GTK_LABEL(st->weather_lbl), "Weather: N/A");
+        }
+    }
+    g_free(wr->text);
+    tray_unref(st);
+    g_free(wr);
+}
+
+static void weather_task_thread(GTask *task, gpointer src_obj, gpointer task_data, GCancellable *cancel)
+{
+    (void)src_obj;
+    WeatherRes *wr = (WeatherRes *)task_data;
     gsize len = 0;
-    char *data = http_fetch_bytes("https://wttr.in/?format=1", 4096u, 8L, &len, NULL);
-    WeatherRes *wr = g_new0(WeatherRes, 1);
-    wr->st = st;
-    wr->text = data;
-    g_idle_add(on_weather_main, wr);
-    return NULL;
+    wr->text = http_fetch_bytes(wr->st->app, "https://wttr.in/?format=1", 4096u, 8L, cancel, &len, NULL);
+    g_task_return_boolean(task, wr->text != NULL);
 }
 
 static void trigger_weather_refresh(TrayWidgetsState *st)
 {
     if (st->weather_busy) {
         return;
     }
     st->weather_busy = TRUE;
-    GThread *t = g_thread_new("weather-fetch", weather_worker, st);
-    g_thread_unref(t);
+    WeatherRes *wr = g_new0(WeatherRes, 1);
+    wr->st = tray_ref(st);
+    GTask *task = g_task_new(NULL, st->cancel, on_weather_task_done, wr);
+    g_task_set_task_data(task, wr, NULL);
+    g_task_run_in_thread(task, weather_task_thread);
+    g_object_unref(task);
 }
 ...
 static void on_updates_done(GObject *src, GAsyncResult *res, gpointer user_data)
 {
     TrayWidgetsState *st = (TrayWidgetsState *)user_data;
     GSubprocess *proc = G_SUBPROCESS(src);
     char *out = NULL;
-    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, NULL);
+    GError *err = NULL;
+    gboolean ok = g_subprocess_communicate_utf8_finish(proc, res, &out, NULL, &err);
     int rc = -1;
     if (g_subprocess_get_if_exited(proc)) {
         rc = g_subprocess_get_exit_status(proc);
     }
     g_object_unref(proc);
 
-    if (!g_atomic_int_get(&st->app->alive)) {
+    if (err) {
+        gboolean cancelled = g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
+        g_error_free(err);
+        if (cancelled) {
+            g_free(out);
+            tray_unref(st);
+            return;
+        }
+    }
+
+    if (!g_atomic_int_get(&st->app->alive)) {
         g_free(out);
+        tray_unref(st);
         return;
     }
 ...
     gtk_label_set_text(GTK_LABEL(st->updates_lbl), msg);
     g_free(out);
+    tray_unref(st);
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
-    g_subprocess_communicate_utf8_async(proc, NULL, NULL, on_updates_done, st);
+    g_subprocess_communicate_utf8_async(proc, NULL, st->cancel, on_updates_done, tray_ref(st));
 }
 
+static void on_upgrade_exited(GObject *src, GAsyncResult *res, gpointer user_data)
+{
+    TrayWidgetsState *st = (TrayWidgetsState *)user_data;
+    GSubprocess *proc = G_SUBPROCESS(src);
+    g_subprocess_wait_finish(proc, res, NULL);
+    g_object_unref(proc);
+    if (g_atomic_int_get(&st->app->alive)) {
+        st->upgrade_busy = FALSE;
+        trigger_updates_refresh(st);
+    }
+    tray_unref(st);
+}
+
 static void on_upgrade_clicked(GtkButton *b, gpointer d)
 {
     (void)b;
-    (void)d;
-    const char *argv[] = {"kitty", "-e", "sudo", "pacman", "-Syu", NULL};
+    TrayWidgetsState *st = (TrayWidgetsState *)d;
+    if (st->upgrade_busy) {
+        return;
+    }
+    const char *env_term = g_getenv("TERMINAL");
+    char *resolved = NULL;
+    if (env_term && env_term[0] != '\0') {
+        resolved = g_find_program_in_path(env_term);
+    }
+    if (!resolved) {
+        resolved = g_find_program_in_path("kitty");
+    }
+    if (!resolved) {
+        gtk_label_set_text(GTK_LABEL(st->updates_lbl), "󰚰 No terminal found");
+        return;
+    }
+
+    char *base = g_path_get_basename(resolved);
+    GSubprocess *proc = NULL;
+    if (strcmp(base, "wezterm") == 0) {
+        const char *argv[] = {resolved, "start", "--", "sudo", "pacman", "-Syu", NULL};
+        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
+    } else if (strcmp(base, "gnome-terminal") == 0 || strcmp(base, "kgx") == 0) {
+        const char *argv[] = {resolved, "--", "sudo", "pacman", "-Syu", NULL};
+        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
+    } else {
+        const char *argv[] = {resolved, "-e", "sudo", "pacman", "-Syu", NULL};
+        proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
+    }
+    g_free(base);
+    g_free(resolved);
+
+    if (proc) {
+        st->upgrade_busy = TRUE;
+        g_subprocess_wait_async(proc, st->cancel, on_upgrade_exited, tray_ref(st));
+    }
+}
+
+static void on_idle_inhibit_done(GObject *src, GAsyncResult *res, gpointer user_
