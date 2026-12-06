#include "sidebar.h"

#include <math.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *bus_name;
    char *owner;
    char *short_name;
    char *status;
    char *title;
    char *artist;
    char *art_url;
    gint64 length_us;
    gint64 pos_us;
    gint64 pos_mono_us;
    double rate;
    int rank;
} MprisPlayer;

struct AudioState {
    volatile gint refcount;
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
    GCancellable *mpris_cancel;
    GCancellable *art_cancel;
    GDBusConnection *session_bus;
    guint noc_sig_id;
    guint props_sig_id;
    guint seeked_sig_id;
    guint pos_timer_id;
    GPtrArray *players;
    char *active_bus;
    long last_pos_sec;
    long last_len_sec;
    char last_status[32];

    guint tick_cb_id;
    guint pa_retry_id;
    guint art_gen;
    char *last_art_url;

    pa_threaded_mainloop *pa_ml;
    pa_context *pa_ctx;
    pa_stream *pa_stm;
    pthread_mutex_t pcm_lock;
    volatile gint pa_active;
    volatile gint has_pcm_signal;
    volatile gint wave_sleeping;
    int silent_frames;
    float pcm_ring[PCM_RING_SIZE];
    gsize pcm_write_idx;
    double env_smooth[WAVE_POINTS];
    double core_smooth[WAVE_POINTS];
    double peak_env;
    double xs[WAVE_POINTS];
    int last_wave_w;
    cairo_pattern_t *wave_grad;
    cairo_pattern_t *wave_fill_grad;
};

typedef struct {
    AudioState *st;
    guint gen;
    char *url;
    char *data;
    gsize len;
} ArtFetchReq;

static AudioState *audio_ref(AudioState *st)
{
    g_atomic_int_inc(&st->refcount);
    return st;
}

static void audio_unref(AudioState *st)
{
    if (!st) {
        return;
    }
    if (g_atomic_int_dec_and_test(&st->refcount)) {
        if (st->wave_grad) {
            cairo_pattern_destroy(st->wave_grad);
        }
        if (st->wave_fill_grad) {
            cairo_pattern_destroy(st->wave_fill_grad);
        }
        g_clear_object(&st->mpris_cancel);
        g_clear_object(&st->art_cancel);
        g_clear_object(&st->session_bus);
        if (st->players) {
            g_ptr_array_free(st->players, TRUE);
        }
        g_free(st->active_bus);
        g_free(st->last_art_url);
        pthread_mutex_destroy(&st->pcm_lock);
        g_free(st);
    }
}

static void free_mpris_player(gpointer ptr)
{
    MprisPlayer *p = (MprisPlayer *)ptr;
    if (!p) {
        return;
    }
    g_free(p->bus_name);
    g_free(p->owner);
    g_free(p->short_name);
    g_free(p->status);
    g_free(p->title);
    g_free(p->artist);
    g_free(p->art_url);
    g_free(p);
}

static char *extract_short_player_name(const char *bus_name)
{
    const char *p = bus_name + 23; /* strlen("org.mpris.MediaPlayer2.") */
    const char *dot = strchr(p, '.');
    size_t len = 0;
    if (dot) {
        len = (size_t)(dot - p);
    } else {
        len = strlen(p);
    }
    if (len == 0) {
        return g_strdup("MPRIS");
    }
    return g_strndup(p, len);
}

static int status_to_rank(const char *status)
{
    if (!status) {
        return 0;
    }
    if (strcmp(status, "Playing") == 0) {
        return 2;
    }
    if (strcmp(status, "Paused") == 0) {
        return 1;
    }
    return 0;
}

static MprisPlayer *find_player_by_bus(AudioState *st, const char *bus_name)
{
    for (guint i = 0; i < st->players->len; i++) {
        MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, i);
        if (strcmp(p->bus_name, bus_name) == 0) {
            return p;
        }
    }
    return NULL;
}

static MprisPlayer *find_player_by_owner(AudioState *st, const char *owner)
{
    for (guint i = 0; i < st->players->len; i++) {
        MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, i);
        if (p->owner && strcmp(p->owner, owner) == 0) {
            return p;
        }
    }
    return NULL;
}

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

static void on_art_task_done(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    ArtFetchReq *req = (ArtFetchReq *)user_data;
    AudioState *st = req->st;
    (void)g_task_propagate_boolean(G_TASK(res), NULL);

    if (g_atomic_int_get(&st->app->alive) && st->active &&
        req->gen == st->art_gen && req->data && req->len > 0) {
        GBytes *bytes = g_bytes_new_take(req->data, req->len);
        req->data = NULL;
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

    g_free(req->data);
    g_free(req->url);
    audio_unref(st);
    g_free(req);
}

static void art_task_thread(GTask *task, gpointer src_obj, gpointer task_data, GCancellable *cancel)
{
    (void)src_obj;
    ArtFetchReq *req = (ArtFetchReq *)task_data;
    gsize len = 0;
    req->data = http_fetch_bytes(req->st->app, req->url, 4u * 1024u * 1024u, 5L, cancel, &len, NULL);
    req->len = len;
    g_task_return_boolean(task, req->data != NULL);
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

    if (st->art_cancel) {
        g_cancellable_cancel(st->art_cancel);
        g_clear_object(&st->art_cancel);
    }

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
        st->art_cancel = g_cancellable_new();
        ArtFetchReq *req = g_new0(ArtFetchReq, 1);
        req->st = audio_ref(st);
        req->gen = st->art_gen;
        req->url = g_strdup(norm);
        GTask *task = g_task_new(NULL, st->art_cancel, on_art_task_done, req);
        g_task_set_task_data(task, req, NULL);
        g_task_run_in_thread(task, art_task_thread);
        g_object_unref(task);
        return;
    }

    reset_cover_empty(st);
}

static gint64 extract_variant_i64(GVariant *v)
{
    if (!v) {
        return 0;
    }
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) {
        return g_variant_get_int64(v);
    }
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64)) {
        guint64 u = g_variant_get_uint64(v);
        if (u > (guint64)G_MAXINT64) {
            return G_MAXINT64;
        }
        return (gint64)u;
    }
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) {
        return (gint64)g_variant_get_int32(v);
    }
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
        return (gint64)g_variant_get_uint32(v);
    }
    return 0;
}

static void update_time_widgets(AudioState *st, MprisPlayer *p, gboolean force)
{
    if (!p) {
        st->last_pos_sec = -1;
        st->last_len_sec = -1;
        st->last_status[0] = '\0';
        gtk_label_set_text(GTK_LABEL(st->time_lbl), "00:00 / 00:00  [STOPPED]");
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), 0.0);
        return;
    }

    gint64 cur_us = p->pos_us;
    if (p->rank == 2 && p->pos_mono_us > 0) {
        gint64 dt = g_get_monotonic_time() - p->pos_mono_us;
        if (dt > 0) {
            cur_us += (gint64)((double)dt * p->rate);
        }
    }
    if (cur_us < 0) {
        cur_us = 0;
    }
    if (p->length_us > 0 && cur_us > p->length_us) {
        cur_us = p->length_us;
    }

    long cur_sec = (long)(cur_us / 1000000LL);
    long len_sec = (long)(p->length_us / 1000000LL);
    const char *st_txt = "Stopped";
    if (p->status && p->status[0] != '\0') {
        st_txt = p->status;
    }

    if (force || cur_sec != st->last_pos_sec || len_sec != st->last_len_sec ||
        strcmp(st_txt, st->last_status) != 0) {
        st->last_pos_sec = cur_sec;
        st->last_len_sec = len_sec;
        snprintf(st->last_status, sizeof(st->last_status), "%s", st_txt);

        char pos_str[16];
        char len_str[16];
        format_sec(cur_sec, pos_str, sizeof(pos_str));
        format_sec(len_sec, len_str, sizeof(len_str));

        char time_line[64];
        snprintf(time_line, sizeof(time_line), "%s / %s  [%s]", pos_str, len_str, st_txt);
        gtk_label_set_text(GTK_LABEL(st->time_lbl), time_line);
    }

    double frac = 0.0;
    if (p->length_us > 0 && cur_us >= 0) {
        frac = (double)cur_us / (double)p->length_us;
        if (frac > 1.0) {
            frac = 1.0;
        }
    }
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(st->progress_bar), frac);
}

static gboolean on_mpris_pos_tick(gpointer user_data)
{
    AudioState *st = (AudioState *)user_data;
    if (!g_atomic_int_get(&st->app->alive) || !st->active || !st->active_bus) {
        st->pos_timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    MprisPlayer *p = find_player_by_bus(st, st->active_bus);
    if (!p || p->rank != 2) {
        st->pos_timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    update_time_widgets(st, p, FALSE);
    return G_SOURCE_CONTINUE;
}

static void sync_pos_timer(AudioState *st, MprisPlayer *p)
{
    gboolean need = (st->active && p && p->rank == 2);
    if (need && st->pos_timer_id == 0) {
        st->pos_timer_id = g_timeout_add(1000, on_mpris_pos_tick, st);
    } else if (!need && st->pos_timer_id != 0) {
        g_source_remove(st->pos_timer_id);
        st->pos_timer_id = 0;
    }
}

static void render_mpris_ui(AudioState *st)
{
    MprisPlayer *best = NULL;
    if (st->active_bus) {
        best = find_player_by_bus(st, st->active_bus);
    }
    for (guint i = 0; i < st->players->len; i++) {
        MprisPlayer *cand = (MprisPlayer *)g_ptr_array_index(st->players, i);
        if (!best || cand->rank > best->rank) {
            best = cand;
        }
    }

    if (!best) {
        g_free(st->active_bus);
        st->active_bus = NULL;
        sync_pos_timer(st, NULL);
        gtk_label_set_text(GTK_LABEL(st->player_lbl), "[NONE]");
        gtk_label_set_text(GTK_LABEL(st->title_lbl), "No active media");
        gtk_label_set_text(GTK_LABEL(st->artist_lbl), "Start audio or MPRIS player");
        update_time_widgets(st, NULL, TRUE);
        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰐊");
        update_album_art(st, "");
        return;
    }

    if (!st->active_bus || strcmp(st->active_bus, best->bus_name) != 0) {
        g_free(st->active_bus);
        st->active_bus = g_strdup(best->bus_name);
    }

    char player_tag[64];
    if (best->short_name && best->short_name[0] != '\0') {
        snprintf(player_tag, sizeof(player_tag), "[%s]", best->short_name);
    } else {
        snprintf(player_tag, sizeof(player_tag), "[MPRIS]");
    }
    gtk_label_set_text(GTK_LABEL(st->player_lbl), player_tag);

    if (best->title && best->title[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->title_lbl), best->title);
    } else {
        gtk_label_set_text(GTK_LABEL(st->title_lbl), "Unknown Title");
    }

    if (best->artist && best->artist[0] != '\0') {
        gtk_label_set_text(GTK_LABEL(st->artist_lbl), best->artist);
    } else {
        gtk_label_set_text(GTK_LABEL(st->artist_lbl), "Unknown Artist");
    }

    if (best->rank == 2) {
        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰏤");
    } else {
        gtk_button_set_label(GTK_BUTTON(st->play_btn), "󰐊");
    }

    update_time_widgets(st, best, TRUE);
    update_album_art(st, best->art_url);
    sync_pos_timer(st, best);
}

static void mpris_apply_props_dict(MprisPlayer *p, GVariant *props, gboolean *need_pos_refresh)
{
    const char *status = NULL;
    if (g_variant_lookup(props, "PlaybackStatus", "&s", &status)) {
        g_free(p->status);
        p->status = g_strdup(status);
        p->rank = status_to_rank(status);
        *need_pos_refresh = TRUE;
    }

    double rate = 0.0;
    if (g_variant_lookup(props, "Rate", "d", &rate) && rate > 0.0 && rate <= 16.0) {
        p->rate = rate;
    }

    GVariant *pos_v = g_variant_lookup_value(props, "Position", NULL);
    if (pos_v) {
        p->pos_us = extract_variant_i64(pos_v);
        p->pos_mono_us = g_get_monotonic_time();
        g_variant_unref(pos_v);
    }

    GVariant *meta = g_variant_lookup_value(props, "Metadata", G_VARIANT_TYPE("a{sv}"));
    if (meta) {
        const char *title = NULL;
        g_variant_lookup(meta, "xesam:title", "&s", &title);
        g_free(p->title);
        if (title) {
            p->title = g_strdup(title);
        } else {
            p->title = NULL;
        }

        g_free(p->artist);
        p->artist = NULL;
        GVariant *art_v = g_variant_lookup_value(meta, "xesam:artist", NULL);
        if (art_v) {
            if (g_variant_is_of_type(art_v, G_VARIANT_TYPE_STRING_ARRAY)) {
                GString *joined = g_string_new("");
                GVariantIter it;
                const char *elem = NULL;
                g_variant_iter_init(&it, art_v);
                while (g_variant_iter_loop(&it, "&s", &elem)) {
                    if (elem[0] == '\0') {
                        continue;
                    }
                    if (joined->len > 0) {
                        g_string_append(joined, ", ");
                    }
                    g_string_append(joined, elem);
                }
                p->artist = g_string_free(joined, FALSE);
            } else if (g_variant_is_of_type(art_v, G_VARIANT_TYPE_STRING)) {
                p->artist = g_variant_dup_string(art_v, NULL);
            }
            g_variant_unref(art_v);
        }

        GVariant *len_v = g_variant_lookup_value(meta, "mpris:length", NULL);
        if (len_v) {
            p->length_us = extract_variant_i64(len_v);
            g_variant_unref(len_v);
        } else {
            p->length_us = 0;
        }

        const char *art_url = NULL;
        g_variant_lookup(meta, "mpris:artUrl", "&s", &art_url);
        g_free(p->art_url);
        if (art_url) {
            p->art_url = g_strdup(art_url);
        } else {
            p->art_url = NULL;
        }

        *need_pos_refresh = TRUE;
        g_variant_unref(meta);
    }
}

typedef struct {
    AudioState *st;
    char *bus_name;
} MprisCallCtx;

static void free_mpris_call_ctx(MprisCallCtx *ctx)
{
    g_free(ctx->bus_name);
    audio_unref(ctx->st);
    g_free(ctx);
}

static void on_mpris_pos_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
    AudioState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (reply) {
        if (g_atomic_int_get(&st->app->alive) && st->active) {
            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
            if (p) {
                GVariant *val = NULL;
                g_variant_get(reply, "(v)", &val);
                p->pos_us = extract_variant_i64(val);
                p->pos_mono_us = g_get_monotonic_time();
                g_variant_unref(val);
                if (st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
                    update_time_widgets(st, p, TRUE);
                }
            }
        }
        g_variant_unref(reply);
    } else if (err) {
        g_error_free(err);
    }
    free_mpris_call_ctx(ctx);
}

static void fetch_mpris_position(AudioState *st, const char *bus_name)
{
    if (!st->session_bus || !st->active) {
        return;
    }
    MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
    ctx->st = audio_ref(st);
    ctx->bus_name = g_strdup(bus_name);
    g_dbus_connection_call(
            st->session_bus, bus_name, "/org/mpris/MediaPlayer2",
            "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", "org.mpris.MediaPlayer2.Player", "Position"),
            G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
            on_mpris_pos_ready, ctx);
    return;
}

static void on_mpris_get_all_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
    AudioState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (reply) {
        if (g_atomic_int_get(&st->app->alive) && st->active) {
            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
            if (p) {
                GVariant *dict = NULL;
                g_variant_get(reply, "(@a{sv})", &dict);
                gboolean dummy = FALSE;
                mpris_apply_props_dict(p, dict, &dummy);
                g_variant_unref(dict);
                render_mpris_ui(st);
            }
        }
        g_variant_unref(reply);
    } else if (err) {
        g_error_free(err);
    }
    free_mpris_call_ctx(ctx);
}

static void fetch_mpris_all_props(AudioState *st, const char *bus_name)
{
    if (!st->session_bus || !st->active) {
        return;
    }
    MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
    ctx->st = audio_ref(st);
    ctx->bus_name = g_strdup(bus_name);
    g_dbus_connection_call(
        st->session_bus, bus_name, "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", "org.mpris.MediaPlayer2.Player"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
        on_mpris_get_all_ready, ctx);
}

static void on_mpris_name_owner_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    MprisCallCtx *ctx = (MprisCallCtx *)user_data;
    AudioState *st = ctx->st;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (reply) {
        if (g_atomic_int_get(&st->app->alive) && st->active) {
            const char *owner = NULL;
            g_variant_get(reply, "(&s)", &owner);
            MprisPlayer *p = find_player_by_bus(st, ctx->bus_name);
            if (p && owner && owner[0] != '\0') {
                g_free(p->owner);
                p->owner = g_strdup(owner);
                fetch_mpris_all_props(st, p->bus_name);
            }
        }
        g_variant_unref(reply);
    } else if (err) {
        g_error_free(err);
    }
    free_mpris_call_ctx(ctx);
}

static void add_or_update_mpris_player(AudioState *st, const char *bus_name, const char *owner)
{
    MprisPlayer *p = find_player_by_bus(st, bus_name);
    if (!p) {
        p = g_new0(MprisPlayer, 1);
        p->bus_name = g_strdup(bus_name);
        p->short_name = extract_short_player_name(bus_name);
        p->rate = 1.0;
        g_ptr_array_add(st->players, p);
    }
    if (owner && owner[0] != '\0') {
        g_free(p->owner);
        p->owner = g_strdup(owner);
        fetch_mpris_all_props(st, bus_name);
        return;
    }
    if (st->session_bus) {
        MprisCallCtx *ctx = g_new0(MprisCallCtx, 1);
        ctx->st = audio_ref(st);
        ctx->bus_name = g_strdup(bus_name);
        g_dbus_connection_call(
            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner",
            g_variant_new("(s)", bus_name), G_VARIANT_TYPE("(s)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
            on_mpris_name_owner_ready, ctx);
    }
}

static void on_mpris_noc_signal(GDBusConnection *conn, const char *sender, const char *path,
                                const char *iface, const char *sig, GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)sender;
    (void)path;
    (void)iface;
    (void)sig;
    AudioState *st = (AudioState *)user_data;
    if (!g_atomic_int_get(&st->app->alive) || !st->active) {
        return;
    }
    const char *name = NULL;
    const char *old_owner = NULL;
    const char *new_owner = NULL;
    g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (strncmp(name, "org.mpris.MediaPlayer2.", 23) != 0) {
        return;
    }
    if (new_owner && new_owner[0] != '\0') {
        add_or_update_mpris_player(st, name, new_owner);
    } else {
        for (gint i = (gint)st->players->len - 1; i >= 0; i--) {
            MprisPlayer *p = (MprisPlayer *)g_ptr_array_index(st->players, (guint)i);
            if (strcmp(p->bus_name, name) == 0) {
                g_ptr_array_remove_index(st->players, (guint)i);
                break;
            }
        }
        render_mpris_ui(st);
    }
}

static void on_mpris_props_signal(GDBusConnection *conn, const char *sender, const char *path,
                                  const char *iface, const char *sig, GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)path;
    (void)iface;
    (void)sig;
    AudioState *st = (AudioState *)user_data;
    if (!g_atomic_int_get(&st->app->alive) || !st->active || !sender) {
        return;
    }
    MprisPlayer *p = find_player_by_owner(st, sender);
    if (!p) {
        return;
    }
    const char *iface_name = NULL;
    GVariant *changed = NULL;
    GVariant *inv = NULL;
    g_variant_get(params, "(&s@a{sv}@as)", &iface_name, &changed, &inv);
    gboolean need_pos = FALSE;
    if (iface_name && strcmp(iface_name, "org.mpris.MediaPlayer2.Player") == 0) {
        int prev_rank = p->rank;
        mpris_apply_props_dict(p, changed, &need_pos);
        if (p->rank == 2 && prev_rank != 2) {
            g_free(st->active_bus);
            st->active_bus = g_strdup(p->bus_name);
        }
        render_mpris_ui(st);
        if (need_pos && st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
            fetch_mpris_position(st, p->bus_name);
        }
    }
    g_variant_unref(changed);
    g_variant_unref(inv);
}

static void on_mpris_seeked_signal(GDBusConnection *conn, const char *sender, const char *path,
                                   const char *iface, const char *sig, GVariant *params, gpointer user_data)
{
    (void)conn;
    (void)path;
    (void)iface;
    (void)sig;
    AudioState *st = (AudioState *)user_data;
    if (!g_atomic_int_get(&st->app->alive) || !st->active || !sender) {
        return;
    }
    MprisPlayer *p = find_player_by_owner(st, sender);
    if (!p) {
        return;
    }
    gint64 pos = 0;
    g_variant_get(params, "(x)", &pos);
    p->pos_us = pos;
    p->pos_mono_us = g_get_monotonic_time();
    if (st->active_bus && strcmp(st->active_bus, p->bus_name) == 0) {
        update_time_widgets(st, p, TRUE);
    }
}

static void on_mpris_list_names_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    AudioState *st = (AudioState *)user_data;
    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
    if (reply) {
        if (g_atomic_int_get(&st->app->alive) && st->active) {
            g_ptr_array_set_size(st->players, 0);
            GVariantIter *iter = NULL;
            const char *name = NULL;
            g_variant_get(reply, "(as)", &iter);
            gboolean found = FALSE;
            while (g_variant_iter_loop(iter, "&s", &name)) {
                if (strncmp(name, "org.mpris.MediaPlayer2.", 23) == 0) {
                    add_or_update_mpris_player(st, name, NULL);
                    found = TRUE;
                }
            }
            g_variant_iter_free(iter);
            if (!found) {
                render_mpris_ui(st);
            }
        }
        g_variant_unref(reply);
    } else if (err) {
        g_error_free(err);
    }

    audio_unref(st);
}
static void on_mpris_bus_ready(GObject *src, GAsyncResult *res, gpointer user_data)
{
    (void)src;
    AudioState *st = (AudioState *)user_data;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_finish(res, &err);
    if (!bus) {
        if (err) { g_error_free(err); }
        audio_unref(st);
        return;
    }

    if (g_atomic_int_get(&st->app->alive) && st->active) {
        if (!st->session_bus) {
            st->session_bus = bus;
        } else {
            g_object_unref(bus);
        }
        if (st->noc_sig_id == 0) {
            st->noc_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
                "NameOwnerChanged", "/org/freedesktop/DBus", "org.mpris.MediaPlayer2",
                G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, on_mpris_noc_signal, st, NULL);
        }
        if (st->props_sig_id == 0) {
            st->props_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, NULL, "org.freedesktop.DBus.Properties",
                "PropertiesChanged", "/org/mpris/MediaPlayer2",
                "org.mpris.MediaPlayer2.Player",
                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_props_signal, st, NULL);
        }
        if (st->seeked_sig_id == 0) {
            st->seeked_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, NULL, "org.mpris.MediaPlayer2.Player",
                "Seeked", "/org/mpris/MediaPlayer2", NULL,
                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_seeked_signal, st, NULL);
        }
        g_dbus_connection_call(
            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE("(as)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
            on_mpris_list_names_ready, audio_ref(st));
    } else {
        g_object_unref(bus);
    }
    audio_unref(st);
}

static void start_mpris_sync(AudioState *st)
{
    if (st->mpris_cancel) {
        g_cancellable_cancel(st->mpris_cancel);
        g_clear_object(&st->mpris_cancel);
    }
    st->mpris_cancel = g_cancellable_new();
    if (st->session_bus) {
        if (st->noc_sig_id == 0) {
            st->noc_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
                "NameOwnerChanged", "/org/freedesktop/DBus", "org.mpris.MediaPlayer2",
                G_DBUS_SIGNAL_FLAGS_MATCH_ARG0_NAMESPACE, on_mpris_noc_signal, st, NULL);
        }
        if (st->props_sig_id == 0) {
            st->props_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, NULL, "org.freedesktop.DBus.Properties",
                "PropertiesChanged", "/org/mpris/MediaPlayer2",
                "org.mpris.MediaPlayer2.Player",
                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_props_signal, st, NULL);
        }
        if (st->seeked_sig_id == 0) {
            st->seeked_sig_id = g_dbus_connection_signal_subscribe(
                st->session_bus, NULL, "org.mpris.MediaPlayer2.Player",
                "Seeked", "/org/mpris/MediaPlayer2", NULL,
                G_DBUS_SIGNAL_FLAGS_NONE, on_mpris_seeked_signal, st, NULL);
        }
        g_dbus_connection_call(
            st->session_bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE("(as)"),
            G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel,
            on_mpris_list_names_ready, audio_ref(st));
    } else {
        g_bus_get(G_BUS_TYPE_SESSION, st->mpris_cancel, on_mpris_bus_ready, audio_ref(st));
    }
}

static void stop_mpris_sync(AudioState *st)
{
    if (st->pos_timer_id != 0) {
        g_source_remove(st->pos_timer_id);
        st->pos_timer_id = 0;
    }
    if (st->mpris_cancel) {
        g_cancellable_cancel(st->mpris_cancel);
        g_clear_object(&st->mpris_cancel);
    }
    if (st->art_cancel) {
        g_cancellable_cancel(st->art_cancel);
        g_clear_object(&st->art_cancel);
    }
    if (st->session_bus) {
        if (st->noc_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->session_bus, st->noc_sig_id);
            st->noc_sig_id = 0;
        }
        if (st->props_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->session_bus, st->props_sig_id);
            st->props_sig_id = 0;
        }
        if (st->seeked_sig_id != 0) {
            g_dbus_connection_signal_unsubscribe(st->session_bus, st->seeked_sig_id);
            st->seeked_sig_id = 0;
        }
    }
}

static void run_mpris_method(AudioState *st, const char *method)
{
    if (!st->session_bus || !st->active_bus) {
        return;
    }
    g_dbus_connection_call(
        st->session_bus, st->active_bus, "/org/mpris/MediaPlayer2",
        "org.mpris.MediaPlayer2.Player", method,
        NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 1500, st->mpris_cancel, NULL, NULL);
}

static void on_prev_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    run_mpris_method((AudioState *)d, "Previous");
}

static void on_play_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    run_mpris_method((AudioState *)d, "PlayPause");
}

static void on_next_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    run_mpris_method((AudioState *)d, "Next");
}

static void on_stop_clicked(GtkButton *b, gpointer d)
{
    (void)b;
    run_mpris_method((AudioState *)d, "Stop");
}

static gboolean on_wave_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data);

static gboolean on_wave_wake_main(gpointer user_data)
{
    AudioState *st = (AudioState *)user_data;
    if (g_atomic_int_get(&st->app->alive) && st->active && st->wave_area && st->tick_cb_id == 0) {
        st->silent_frames = 0;
        st->tick_cb_id = gtk_widget_add_tick_callback(st->wave_area, on_wave_tick, st, NULL);
        gtk_widget_queue_draw(st->wave_area);
    }
    audio_unref(st);
    return G_SOURCE_REMOVE;
}

static void pa_stream_read_cb(pa_stream *s, size_t nbytes, void *userdata)
{
    (void)nbytes;
    AudioState *st = (AudioState *)userdata;
    const void *data = NULL;
    size_t len = 0;
    gboolean active = (g_atomic_int_get(&st->pa_active) != 0);

    while (pa_stream_readable_size(s) > 0) {
        if (pa_stream_peek(s, &data, &len) < 0) {
            break;
        }
        if (len == 0) {
            break;
        }
        if (!active) {
            pa_stream_drop(s);
            continue;
        }

        size_t nsamples = len / sizeof(float);
        if (data && nsamples > 0) {
            const float *samples = (const float *)data;
            gboolean has_sig = FALSE;
            for (size_t i = 0; i < nsamples; i++) {
                float v = samples[i];
                if (v > 0.0008f || v < -0.0008f) {
                    has_sig = TRUE;
                    break;
                }
            }

            size_t ring_cap = (size_t)PCM_RING_SIZE;
            pthread_mutex_lock(&st->pcm_lock);
            if (nsamples >= ring_cap) {
                memcpy(st->pcm_ring, samples + (nsamples - ring_cap), ring_cap * sizeof(float));
                st->pcm_write_idx = 0;
            } else {
                size_t first = ring_cap - st->pcm_write_idx;
                if (nsamples <= first) {
                    memcpy(st->pcm_ring + st->pcm_write_idx, samples, nsamples * sizeof(float));
                    st->pcm_write_idx += nsamples;
                    if (st->pcm_write_idx == ring_cap) {
                        st->pcm_write_idx = 0;
                    }
                } else {
                    size_t second = nsamples - first;
                    memcpy(st->pcm_ring + st->pcm_write_idx, samples, first * sizeof(float));
                    memcpy(st->pcm_ring, samples + first, second * sizeof(float));
                    st->pcm_write_idx = second;
                }
            }
            pthread_mutex_unlock(&st->pcm_lock);

            if (has_sig) {
                g_atomic_int_set(&st->has_pcm_signal, 1);
                if (g_atomic_int_compare_and_exchange(&st->wave_sleeping, 1, 0)) {
                    g_idle_add(on_wave_wake_main, audio_ref(st));
                }
            }
        } else if (nsamples > 0) {
            size_t ring_cap = (size_t)PCM_RING_SIZE;
            pthread_mutex_lock(&st->pcm_lock);
            for (size_t i = 0; i < nsamples; i++) {
                st->pcm_ring[st->pcm_write_idx] = 0.0f;
                st->pcm_write_idx++;
                if (st->pcm_write_idx == ring_cap) {
                    st->pcm_write_idx = 0;
                }
            }
            pthread_mutex_unlock(&st->pcm_lock);
        }
        pa_stream_drop(s);
    }
}

static void connect_monitor_stream(AudioState *st, const char *sink_name)
{
    if (!st->pa_ctx || g_atomic_int_get(&st->pa_active) == 0) {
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
    ss.rate = 22050;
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

    char *owned_dev = NULL;
    const char *dev = "@DEFAULT_MONITOR@";
    if (sink_name && sink_name[0] != '\0') {
        owned_dev = g_strconcat(sink_name, ".monitor", NULL);
        dev = owned_dev;
    }

    int rc = pa_stream_connect_record(
        stm, dev, &attr, PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND);
    g_free(owned_dev);

    if (rc < 0) {
        pa_stream_unref(stm);
        return;
    }

    st->pa_stm = stm;
}

static void pa_server_info_cb(pa_context *c, const pa_server_info *info, void *userdata)
{
    (void)c;
    AudioState *st = (AudioState *)userdata;
    if (g_atomic_int_get(&st->pa_active) == 0) {
        return;
    }
    if (info) {
        connect_monitor_stream(st, info->default_sink_name);
    } else {
        connect_monitor_stream(st, NULL);
    }
}

static void pa_subscribe_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *userdata)
{
    (void)idx;
    AudioState *st = (AudioState *)userdata;
    if ((t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER &&
        g_atomic_int_get(&st->pa_active) != 0) {
        pa_operation *op = pa_context_get_server_info(c, pa_server_info_cb, st);
        if (op) {
            pa_operation_unref(op);
        }
    }
}

static void start_pulse_capture(AudioState *st);

static gboolean on_pa_retry_timeout(gpointer user_data)
{
    AudioState *st = (AudioState *)user_data;
    st->pa_retry_id = 0;
    if (g_atomic_int_get(&st->app->alive) && st->active) {
        start_pulse_capture(st);
    }
    audio_unref(st);
    return G_SOURCE_REMOVE;
}

static void teardown_pulse_mainloop(AudioState *st)
{
    if (!st->pa_ml) {
        return;
    }
    pa_threaded_mainloop_lock(st->pa_ml);
    if (st->pa_stm) {
        pa_stream_set_read_callback(st->pa_stm, NULL, NULL);
        pa_stream_disconnect(st->pa_stm);
        pa_stream_unref(st->pa_stm);
        st->pa_stm = NULL;
    }
    if (st->pa_ctx) {
        pa_context_set_state_callback(st->pa_ctx, NULL, NULL);
        pa_context_set_subscribe_callback(st->pa_ctx, NULL, NULL);
        pa_context_disconnect(st->pa_ctx);
        pa_context_unref(st->pa_ctx);
        st->pa_ctx = NULL;
    }
    pa_threaded_mainloop_unlock(st->pa_ml);
    pa_threaded_mainloop_stop(st->pa_ml);
    pa_threaded_mainloop_free(st->pa_ml);
    st->pa_ml = NULL;
}

static gboolean on_pa_dead_main(gpointer user_data)
{
    AudioState *st = (AudioState *)user_data;
    if (g_atomic_int_get(&st->app->alive)) {
        teardown_pulse_mainloop(st);
        if (st->active && st->pa_retry_id == 0) {
            st->pa_retry_id = g_timeout_add_seconds(2, on_pa_retry_timeout, audio_ref(st));
        }
    }
    audio_unref(st);
    return G_SOURCE_REMOVE;
}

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
        if (g_atomic_int_get(&st->pa_active) != 0) {
            pa_operation *info_op = pa_context_get_server_info(c, pa_server_info_cb, st);
            if (info_op) {
                pa_operation_unref(info_op);
            }
        }
    } else if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
        if (g_atomic_int_get(&st->app->alive)) {
            g_idle_add(on_pa_dead_main, audio_ref(st));
        }
    }
}

static void start_pulse_capture(AudioState *st)
{
    if (st->pa_ml) {
        pa_threaded_mainloop_lock(st->pa_ml);
        if (st->pa_ctx && pa_context_get_state(st->pa_ctx) == PA_CONTEXT_READY && !st->pa_stm) {
            pa_operation *op = pa_context_get_server_info(st->pa_ctx, pa_server_info_cb, st);
            if (op) {
                pa_operation_unref(op);
            }
        }
        pa_threaded_mainloop_unlock(st->pa_ml);
        return;
    }

    st->pa_ml = pa_threaded_mainloop_new();
    if (!st->pa_ml) {
        return;
    }

    pa_mainloop_api *api = pa_threaded_mainloop_get_api(st->pa_ml);
    st->pa_ctx = pa_context_new(api, "waybar-sidebar");
    if (!st->pa_ctx) {
        pa_threaded_mainloop_free(st->pa_ml);
        st->pa_ml = NULL;
        return;
    }

    pa_context_set_state_callback(st->pa_ctx, pa_context_state_cb, st);
    if (pa_context_connect(st->pa_ctx, NULL, PA_CONTEXT_NOFAIL, NULL) < 0) {
        pa_context_unref(st->pa_ctx);
        st->pa_ctx = NULL;
        pa_threaded_mainloop_free(st->pa_ml);
        st->pa_ml = NULL;
        return;
    }

    pa_threaded_mainloop_start(st->pa_ml);
}

static void stop_pulse_stream_only(AudioState *st)
{
    if (!st->pa_ml) {
        return;
    }

    pa_threaded_mainloop_lock(st->pa_ml);
    if (st->pa_stm) {
        pa_stream_set_read_callback(st->pa_stm, NULL, NULL);
        pa_stream_disconnect(st->pa_stm);
        pa_stream_unref(st->pa_stm);
        st->pa_stm = NULL;
    }
    pa_threaded_mainloop_unlock(st->pa_ml);

    pthread_mutex_lock(&st->pcm_lock);
    memset(st->pcm_ring, 0, sizeof(st->pcm_ring));
    pthread_mutex_unlock(&st->pcm_lock);
}

static gboolean on_wave_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer user_data)
{
    (void)clock;
    AudioState *st = (AudioState *)user_data;
    if (!st->active) {
        st->tick_cb_id = 0;
        return G_SOURCE_REMOVE;
    }
    if (g_atomic_int_get(&st->has_pcm_signal) != 0) {
        g_atomic_int_set(&st->has_pcm_signal, 0);
        st->silent_frames = 0;
    } else if (st->silent_frames >= 3) {
        g_atomic_int_set(&st->wave_sleeping, 1);
        if (g_atomic_int_get(&st->has_pcm_signal) == 0) {
            st->tick_cb_id = 0;
            return G_SOURCE_REMOVE;
        }
        g_atomic_int_set(&st->wave_sleeping, 0);
        st->silent_frames = 0;
    }
    gtk_widget_queue_draw(widget);
    return G_SOURCE_CONTINUE;
}

static void trace_smooth_curve(cairo_t *cr, const double *xs, const double *ys, int n)
{
    cairo_move_to(cr, xs[0], ys[0]);
    for (int i = 0; i < n - 1; i++) {
        double mx = 0.5 * (xs[i] + xs[i + 1]);
        double my = 0.5 * (ys[i] + ys[i + 1]);
        cairo_curve_to(cr, xs[i], ys[i], xs[i], ys[i], mx, my);
    }
    cairo_line_to(cr, xs[n - 1], ys[n - 1]);
}

static void trace_smooth_curve_rev(cairo_t *cr, const double *xs, const double *ys, int n)
{
    cairo_line_to(cr, xs[n - 1], ys[n - 1]);
    for (int i = n - 1; i > 0; i--) {
        double mx = 0.5 * (xs[i] + xs[i - 1]);
        double my = 0.5 * (ys[i] + ys[i - 1]);
        cairo_curve_to(cr, xs[i], ys[i], xs[i], ys[i], mx, my);
    }
    cairo_line_to(cr, xs[0], ys[0]);
}

static void draw_waveform(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data)
{
    (void)area;
    AudioState *st = (AudioState *)user_data;
    if (width <= 0 || height <= 0) {
        return;
    }

    if (width != st->last_wave_w) {
        st->last_wave_w = width;
        double step = (double)width / (double)(WAVE_POINTS - 1);
        for (int i = 0; i < WAVE_POINTS; i++) {
            st->xs[i] = (double)i * step;
        }
        if (st->wave_grad) {
            cairo_pattern_destroy(st->wave_grad);
        }
        if (st->wave_fill_grad) {
            cairo_pattern_destroy(st->wave_fill_grad);
        }
        st->wave_grad = cairo_pattern_create_linear(0.0, 0.0, (double)width, 0.0);
        cairo_pattern_add_color_stop_rgba(st->wave_grad, 0.00, 0.796, 0.651, 0.969, 0.95);
        cairo_pattern_add_color_stop_rgba(st->wave_grad, 0.50, 0.537, 0.706, 0.980, 0.95);
        cairo_pattern_add_color_stop_rgba(st->wave_grad, 1.00, 0.455, 0.780, 0.925, 0.95);

        st->wave_fill_grad = cairo_pattern_create_linear(0.0, 0.0, (double)width, 0.0);
        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 0.00, 0.796, 0.651, 0.969, 0.24);
        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 0.50, 0.537, 0.706, 0.980, 0.24);
        cairo_pattern_add_color_stop_rgba(st->wave_fill_grad, 1.00, 0.455, 0.780, 0.925, 0.24);
    }

    float linear[PCM_RING_SIZE];
    pthread_mutex_lock(&st->pcm_lock);
    size_t idx = st->pcm_write_idx;
    size_t tail = (size_t)PCM_RING_SIZE - idx;
    memcpy(linear, st->pcm_ring + idx, tail * sizeof(float));
    if (idx > 0) {
        memcpy(linear + tail, st->pcm_ring, idx * sizeof(float));
    }
    pthread_mutex_unlock(&st->pcm_lock);

    size_t start = 0;
    size_t q_lim = (size_t)PCM_RING_SIZE / 4u;
    for (size_t i = 1; i < q_lim; i++) {
        if (linear[i - 1] < 0.0f && linear[i] >= 0.0f) {
            start = i;
            break;
        }
    }

    double frame_peak = 0.0;
    double env_targets[WAVE_POINTS];
    double core_targets[WAVE_POINTS];
    size_t span = (size_t)PCM_RING_SIZE - start;
    for (int i = 0; i < WAVE_POINTS; i++) {
        size_t s0 = start + ((size_t)i * span) / (size_t)WAVE_POINTS;
        size_t s1 = start + ((size_t)(i + 1) * span) / (size_t)WAVE_POINTS;
        if (s1 <= s0) {
            s1 = s0 + 1;
        }
        if (s1 > (size_t)PCM_RING_SIZE) {
            s1 = (size_t)PCM_RING_SIZE;
        }

        double sum_sq = 0.0;
        double bin_peak = 0.0;
        double signed_peak = 0.0;
        for (size_t k = s0; k < s1; k++) {
            double v = (double)linear[k];
            sum_sq += v * v;
            double av = fabs(v);
            if (av > bin_peak) {
                bin_peak = av;
                signed_peak = v;
            }
            if (av > frame_peak) {
                frame_peak = av;
            }
        }
        double rms = sqrt(sum_sq / (double)(s1 - s0));
        env_targets[i] = 0.65 * rms + 0.35 * bin_peak;
        core_targets[i] = signed_peak;
    }

    if (frame_peak > st->peak_env) {
        st->peak_env = st->peak_env * 0.65 + frame_peak * 0.35;
    } else {
        st->peak_env = st->peak_env * 0.90 + frame_peak * 0.10;
    }

    if (st->peak_env < 0.0015) {
        st->peak_env = 0.0;
        for (int i = 0; i < WAVE_POINTS; i++) {
            st->env_smooth[i] = 0.0;
            st->core_smooth[i] = 0.0;
        }
        st->silent_frames++;
    } else {
        st->silent_frames = 0;
        double norm_gain = 2.6;
        if (st->peak_env > 0.12) {
            norm_gain = 0.85 / st->peak_env;
            if (norm_gain > 4.5) {
                norm_gain = 4.5;
            }
        }
        for (int i = 0; i < WAVE_POINTS; i++) {
            double e = env_targets[i] * norm_gain;
            if (e > 1.0) {
                e = 1.0;
            }
            double ediff = e - st->env_smooth[i];
            if (e > st->env_smooth[i]) {
                st->env_smooth[i] += ediff * 0.34;
            } else {
                st->env_smooth[i] += ediff * 0.18;
            }

            double c = core_targets[i] * norm_gain;
            if (c > 1.0) {
                c = 1.0;
            } else if (c < -1.0) {
                c = -1.0;
            }
            double cdiff = c - st->core_smooth[i];
            if (fabs(c) > fabs(st->core_smooth[i])) {
                st->core_smooth[i] += cdiff * 0.34;
            } else {
                st->core_smooth[i] += cdiff * 0.18;
            }
        }
    }

    cairo_set_source_rgb(cr, 0.067, 0.067, 0.106);
    cairo_paint(cr);

    double mid_y = 0.5 * (double)height;
    double amp_h = 0.43 * (double)height;

    cairo_set_line_width(cr, 1.0);
    cairo_set_source_rgba(cr, 0.271, 0.278, 0.353, 0.45);
    cairo_move_to(cr, 0.0, mid_y);
    cairo_line_to(cr, (double)width, mid_y);
    cairo_move_to(cr, 0.0, mid_y - amp_h * 0.5);
    cairo_line_to(cr, (double)width, mid_y - amp_h * 0.5);
    cairo_move_to(cr, 0.0, mid_y + amp_h * 0.5);
    cairo_line_to(cr, (double)width, mid_y + amp_h * 0.5);
    cairo_stroke(cr);

    if (st->peak_env == 0.0) {
        cairo_set_line_width(cr, 1.2);
        cairo_set_source_rgba(cr, 0.580, 0.886, 0.835, 0.45);
        cairo_move_to(cr, 0.0, mid_y);
        cairo_line_to(cr, (double)width, mid_y);
        cairo_stroke(cr);
        return;
    }

    double env_filt[WAVE_POINTS];
    double core_filt[WAVE_POINTS];
    env_filt[0] = st->env_smooth[0];
    env_filt[WAVE_POINTS - 1] = st->env_smooth[WAVE_POINTS - 1];
    core_filt[0] = st->core_smooth[0];
    core_filt[WAVE_POINTS - 1] = st->core_smooth[WAVE_POINTS - 1];
    for (int i = 1; i < WAVE_POINTS - 1; i++) {
        env_filt[i] = 0.25 * st->env_smooth[i - 1] + 0.50 * st->env_smooth[i] + 0.25 * st->env_smooth[i + 1];
        core_filt[i] = 0.25 * st->core_smooth[i - 1] + 0.50 * st->core_smooth[i] + 0.25 * st->core_smooth[i + 1];
    }

    double y_top[WAVE_POINTS];
    double y_bot[WAVE_POINTS];
    double y_core[WAVE_POINTS];
    for (int i = 0; i < WAVE_POINTS; i++) {
        double env_px = env_filt[i] * amp_h;
        y_top[i] = mid_y - env_px;
        y_bot[i] = mid_y + env_px;
        y_core[i] = mid_y + core_filt[i] * amp_h * 0.85;
    }

    trace_smooth_curve(cr, st->xs, y_top, WAVE_POINTS);
    trace_smooth_curve_rev(cr, st->xs, y_bot, WAVE_POINTS);
    cairo_close_path(cr);
    cairo_set_source(cr, st->wave_fill_grad);
    cairo_fill(cr);

    cairo_set_line_width(cr, 1.8);
    cairo_set_source(cr, st->wave_grad);
    trace_smooth_curve(cr, st->xs, y_top, WAVE_POINTS);
    cairo_stroke(cr);
    trace_smooth_curve(cr, st->xs, y_bot, WAVE_POINTS);
    cairo_stroke(cr);

    cairo_set_line_width(cr, 1.2);
    cairo_set_source_rgba(cr, 0.580, 0.886, 0.835, 0.78);
    trace_smooth_curve(cr, st->xs, y_core, WAVE_POINTS);
    cairo_stroke(cr);
}

AudioState *audio_module_create(AppState *app, GtkBox *container)
{
    AudioState *st = g_new0(AudioState, 1);
    g_atomic_int_set(&st->refcount, 1);
    st->app = app;
    st->players = g_ptr_array_new_with_free_func(free_mpris_player);
    st->last_pos_sec = -1;
    st->last_len_sec = -1;
    pthread_mutex_init(&st->pcm_lock, NULL);

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(card, "tui-card");

    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *hdr_title = gtk_label_new("[ MUSIC ]");
    gtk_widget_add_css_class(hdr_title, "tui-card-title");
    gtk_widget_add_css_class(hdr_title, "tui-sec-audio");
    gtk_widget_set_hexpand(hdr_title, TRUE);
    gtk_label_set_xalign(GTK_LABEL(hdr_title), 0.0f);

    st->player_lbl = gtk_label_new("[NONE]");
    gtk_widget_add_css_class(st->player_lbl, "tui-cyan");
    gtk_box_append(GTK_BOX(hdr), hdr_title);
    gtk_box_append(GTK_BOX(hdr), st->player_lbl);
    gtk_box_append(GTK_BOX(card), hdr);

    GtkWidget *top_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);

    st->cover_stack = gtk_stack_new();
    gtk_widget_add_css_class(st->cover_stack, "tui-cover-frame");
    gtk_widget_set_size_request(st->cover_stack, 84, 84);
    gtk_widget_set_valign(st->cover_stack, GTK_ALIGN_CENTER);

    GtkWidget *empty_lbl = gtk_label_new("󰎈\nNO ART");
    gtk_label_set_justify(GTK_LABEL(empty_lbl), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class(empty_lbl, "tui-dim");
    gtk_stack_add_named(GTK_STACK(st->cover_stack), empty_lbl, "empty");

    st->cover_pic = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(st->cover_pic), GTK_CONTENT_FIT_COVER);
    gtk_widget_set_size_request(st->cover_pic, 84, 84);
    gtk_stack_add_named(GTK_STACK(st->cover_stack), st->cover_pic, "art");
    gtk_stack_set_visible_child_name(GTK_STACK(st->cover_stack), "empty");

    GtkWidget *info_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(info_box, TRUE);

    st->title_lbl = gtk_label_new("No active media");
    gtk_label_set_xalign(GTK_LABEL(st->title_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->title_lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(st->title_lbl, "tui-ok");

    st->artist_lbl = gtk_label_new("Start audio or MPRIS player");
    gtk_label_set_xalign(GTK_LABEL(st->artist_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->artist_lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(st->artist_lbl, "tui-dim");

    st->time_lbl = gtk_label_new("00:00 / 00:00  [STOPPED]");
    gtk_label_set_xalign(GTK_LABEL(st->time_lbl), 0.0f);
    gtk_widget_add_css_class(st->time_lbl, "tui-cyan");

    st->progress_bar = gtk_progress_bar_new();
    gtk_widget_add_css_class(st->progress_bar, "tui-progress");

    GtkWidget *ctrl_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *prev_btn = gtk_button_new_with_label("󰒮");
    st->play_btn = gtk_button_new_with_label("󰐊");
    GtkWidget *next_btn = gtk_button_new_with_label("󰒭");
    GtkWidget *stop_btn = gtk_button_new_with_label("󰓛");

    GtkWidget *ctrls[] = {prev_btn, st->play_btn, next_btn, stop_btn};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(ctrls[i], "tui-btn");
        gtk_widget_set_hexpand(ctrls[i], TRUE);
        gtk_box_append(GTK_BOX(ctrl_row), ctrls[i]);
    }
    gtk_widget_add_css_class(st->play_btn, "tui-btn-accent");

    g_signal_connect(prev_btn, "clicked", G_CALLBACK(on_prev_clicked), st);
    g_signal_connect(st->play_btn, "clicked", G_CALLBACK(on_play_clicked), st);
    g_signal_connect(next_btn, "clicked", G_CALLBACK(on_next_clicked), st);
    g_signal_connect(stop_btn, "clicked", G_CALLBACK(on_stop_clicked), st);

    gtk_box_append(GTK_BOX(info_box), st->title_lbl);
    gtk_box_append(GTK_BOX(info_box), st->artist_lbl);
    gtk_box_append(GTK_BOX(info_box), st->time_lbl);
    gtk_box_append(GTK_BOX(info_box), st->progress_bar);
    gtk_box_append(GTK_BOX(info_box), ctrl_row);

    gtk_box_append(GTK_BOX(top_row), st->cover_stack);
    gtk_box_append(GTK_BOX(top_row), info_box);
    gtk_box_append(GTK_BOX(card), top_row);

    GtkWidget *wave_wrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(wave_wrap, "tui-wave-box");
    st->wave_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(st->wave_area, -1, 62);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(st->wave_area), draw_waveform, st, NULL);
    gtk_box_append(GTK_BOX(wave_wrap), st->wave_area);
    gtk_box_append(GTK_BOX(card), wave_wrap);

    gtk_box_append(container, card);
    return st;
}

void audio_module_set_active(AudioState *st, gboolean active)
{
    if (!st || st->active == active) {
        return;
    }

    st->active = active;
    g_atomic_int_set(&st->pa_active, active);
    if (active) {
        g_atomic_int_set(&st->wave_sleeping, 0);
        st->silent_frames = 0;
        start_pulse_capture(st);
        if (st->tick_cb_id == 0) {
            st->tick_cb_id = gtk_widget_add_tick_callback(st->wave_area, on_wave_tick, st, NULL);
        }
        start_mpris_sync(st);
    } else {
        if (st->pa_retry_id != 0) {
            g_source_remove(st->pa_retry_id);
            st->pa_retry_id = 0;
        }
        if (st->tick_cb_id != 0) {
            gtk_widget_remove_tick_callback(st->wave_area, st->tick_cb_id);
            st->tick_cb_id = 0;
        }
        stop_pulse_stream_only(st);
        stop_mpris_sync(st);
    }
}

void audio_module_destroy(AudioState *st)
{
    if (!st) {
        return;
    }

    st->active = FALSE;
    g_atomic_int_set(&st->pa_active, 0);
    if (st->pa_retry_id != 0) {
        g_source_remove(st->pa_retry_id);
        st->pa_retry_id = 0;
    }
    if (st->tick_cb_id != 0 && st->wave_area) {
        gtk_widget_remove_tick_callback(st->wave_area, st->tick_cb_id);
        st->tick_cb_id = 0;
    }
    stop_mpris_sync(st);

    teardown_pulse_mainloop(st);
    audio_unref(st);
}

