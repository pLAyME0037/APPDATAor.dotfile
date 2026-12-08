#ifndef SIDEBAR_H
#define SIDEBAR_H

#include <gio/gio.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <stddef.h>

#define SIDEBAR_WIDTH 440
#define WAVE_POINTS 96
#define PCM_RING_SIZE 1024

typedef struct PowerState PowerState;
typedef struct AudioState AudioState;
typedef struct WifiState WifiState;
typedef struct BtState BtState;
typedef struct TrayState TrayState;
typedef struct ExtraState ExtraState;

typedef struct {
    volatile        gint alive;
    GtkApplication *gtk_app;
    GtkWindow      *window;
    gboolean        opened;
    guint           slow_timer_id;
    GMutex          curl_lock;
    GCond           curl_cond;
    gint            curl_active;
    PowerState     *power;
    AudioState     *audio;
    WifiState      *wifi;
    BtState        *bt;
    TrayState      *tray;
    ExtraState     *extra;
} AppState;

PowerState *power_module_create(AppState *app, GtkBox *container);
void power_module_destroy(PowerState *st);

AudioState *audio_module_create(AppState *app, GtkBox *container);
void audio_module_destroy(AudioState *st);

WifiState *wifi_module_create(AppState *app, GtkBox *container);
void wifi_module_refresh(WifiState *st);
void wifi_module_destroy(WifiState *st);

BtState *bt_module_create(AppState *app, GtkBox *container);
void bt_module_refresh(BtState *st);
void bt_module_destroy(BtState *st);

TrayState *tray_module_create(AppState *app, GtkBox *container);
void tray_module_destroy(TrayState *st);

ExtraState *extra_module_create(AppState *app, GtkBox *container);
void extra_module_refresh(ExtraState *st);
void extra_module_destroy(ExtraState *st);

void ui_set_label_class(GtkWidget *w, const char *active_cls, const char *inactive_cls, gboolean on);
void utf8_copy_valid(char *dst, size_t cap, const char *src);
void strip_ansi(char *s);
char *http_fetch_bytes(AppState *app, const char *url, gsize max_bytes, long timeout_sec,
                       GCancellable *cancel, gsize *out_len, char **out_err);

#endif
