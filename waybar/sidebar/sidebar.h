#ifndef SIDEBAR_H
#define SIDEBAR_H

#include <gio/gio.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>

#define SIDEBAR_WIDTH 440
#define WAVE_POINTS 96
#define PCM_RING_SIZE 1024

typedef struct AudioState AudioState;
typedef struct NetBtState NetBtState;
typedef struct TrayWidgetsState TrayWidgetsState;

typedef struct {
    volatile gint alive;
    GtkApplication *gtk_app;
    GtkWindow *window;
    gboolean visible;
    guint slow_timer_id;
    GMutex curl_lock;
    GCond curl_cond;
    gint curl_active;
    AudioState *audio;
    NetBtState *net_bt;
    TrayWidgetsState *tray_widgets;
} AppState;

AudioState *audio_module_create(AppState *app, GtkBox *container);
void audio_module_set_active(AudioState *st, gboolean active);
void audio_module_destroy(AudioState *st);

NetBtState *net_bt_module_create(AppState *app, GtkBox *container);

void net_bt_module_set_active(NetBtState *st, gboolean active);
void net_bt_module_refresh(NetBtState *st);
void net_bt_module_destroy(NetBtState *st);

TrayWidgetsState *tray_widgets_create(AppState *app, GtkBox *top_container, GtkBox *bottom_container);
void tray_widgets_set_active(TrayWidgetsState *st, gboolean active);
void tray_widgets_refresh_slow(TrayWidgetsState *st);
void tray_widgets_destroy(TrayWidgetsState *st);

void ui_box_clear(GtkBox *box);
void ui_set_label_class(GtkWidget *w, const char *active_cls, const char *inactive_cls, gboolean on);
char *http_fetch_bytes(AppState *app, const char *url, gsize max_bytes, long timeout_sec,
                       GCancellable *cancel, gsize *out_len, char **out_err);

#endif
