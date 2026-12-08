#include "notes.h"

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define CALENDAR_WIDTH 440
#define CALENDAR_HEIGHT 560

typedef enum {
    EDIT_NONE = 0,
    EDIT_ADD_DATE,
    EDIT_NOTE_ID,
    EDIT_ADD_HOLIDAY,
    EDIT_HOLIDAY_ID
} EditorMode;

typedef enum {
    CONFIRM_NONE = 0,
    CONFIRM_DEL_NOTE,
    CONFIRM_DEL_HOLIDAY
} ConfirmMode;

typedef struct {
    GtkWidget *btn;
    GtkWidget *lbl;
    int year;
    int month;
    int day;
    bool in_month;
} DayCell;

typedef struct {
    volatile gint alive;
    GtkApplication *gtk_app;
    GtkWindow *window;
    GtkWindow *backdrop;
    gboolean opened;

    CalNoteStore *store;
    int view_year;
    int view_month;
    int sel_year;
    int sel_month;
    int sel_day;

    DayCell cells[42];
    GtkWidget *week_lbls[6];
    GtkWidget *month_lbl;
    GtkWidget *notes_hdr_lbl;
    GtkWidget *panel_stack;
    GtkWidget *notes_list;
    GtkWidget *status_lbl;
    double scroll_accum;

    EditorMode editor_mode;
    uint64_t edit_note_id;
    GtkWidget *editor_title_lbl;
    GtkWidget *editor_hint_lbl;
    GtkWidget *editor_tv;

    ConfirmMode confirm_mode;
    uint64_t confirm_note_id;
    GtkWidget *confirm_lbl;
    GtkWidget *jump_year_spin;
} CalendarApp;

static void ui_set_class(GtkWidget *w, const char *cls, gboolean on)
{
    if (on) {
        gtk_widget_add_css_class(w, cls);
    } else {
        gtk_widget_remove_css_class(w, cls);
    }
}

static void set_status(CalendarApp *st, const char *msg, bool is_err)
{
    gtk_label_set_text(GTK_LABEL(st->status_lbl), msg);
    if (is_err) {
        ui_set_class(st->status_lbl, "tui-err", TRUE);
        ui_set_class(st->status_lbl, "tui-ok", FALSE);
        ui_set_class(st->status_lbl, "tui-dim", FALSE);
    } else {
        ui_set_class(st->status_lbl, "tui-err", FALSE);
        ui_set_class(st->status_lbl, "tui-ok", TRUE);
        ui_set_class(st->status_lbl, "tui-dim", FALSE);
    }
}

static void get_local_today(int *out_y, int *out_m, int *out_d)
{
    time_t now = time(NULL);
    struct tm lt;
    if (localtime_r(&now, &lt)) {
        *out_y = lt.tm_year + 1900;
        *out_m = lt.tm_mon + 1;
        *out_d = lt.tm_mday;
    } else {
        *out_y = 2026;
        *out_m = 1;
        *out_d = 1;
    }
}

static void shift_month(int year, int month, int delta, int *out_y, int *out_m)
{
    int m = month + delta;
    int y = year;
    while (m < 1) {
        m += 12;
        y -= 1;
    }
    while (m > 12) {
        m -= 12;
        y += 1;
    }
    if (y < CAL_MIN_YEAR) {
        y = CAL_MIN_YEAR;
        m = 1;
    } else if (y > CAL_MAX_YEAR) {
        y = CAL_MAX_YEAR;
        m = 12;
    }
    *out_y = y;
    *out_m = m;
}

static void close_editor(CalendarApp *st) {
    st->editor_mode = EDIT_NONE;
    st->edit_note_id = 0;
    GtkTextBuffer *tbuf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->editor_tv));
    gtk_text_buffer_set_text(tbuf, "", 0);
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "list");
}

static void close_confirm(CalendarApp *st) {
    st->confirm_mode = CONFIRM_NONE;
    st->confirm_note_id = 0;
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "list");
}

static void close_subpanels(CalendarApp *st) {
    st->editor_mode = EDIT_NONE;
    st->edit_note_id = 0;
    st->confirm_mode = CONFIRM_NONE;
    st->confirm_note_id = 0;
    GtkTextBuffer *tbuf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->editor_tv));
    gtk_text_buffer_set_text(tbuf, "", 0);
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "list");
}

static void refresh_all(CalendarApp *st);

static void open_editor(CalendarApp *st, EditorMode mode, uint64_t note_id,
                        const char *title, const char *initial_text)
{
    if (!st || !st->store) { return; }
    close_confirm(st);
    st->editor_mode = mode;
    st->edit_note_id = note_id;
    gtk_label_set_text(GTK_LABEL(st->editor_title_lbl), title);
    if (mode == EDIT_ADD_HOLIDAY || mode == EDIT_HOLIDAY_ID) {
        gtk_label_set_text(GTK_LABEL(st->editor_hint_lbl), "Enter save | Esc cancel");
    } else {
        gtk_label_set_text(GTK_LABEL(st->editor_hint_lbl), "Ctrl+Enter save | Esc cancel");
    }
    GtkTextBuffer *tbuf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->editor_tv));
    if (initial_text) {
        gtk_text_buffer_set_text(tbuf, initial_text, -1);
    } else {
        gtk_text_buffer_set_text(tbuf, "", 0);
    }
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "editor");
    gtk_widget_grab_focus(st->editor_tv);
}

static void on_add_note_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    CalendarApp *st = (CalendarApp *)user_data;
    char title[64];
    snprintf(title, sizeof(title), "ADD NOTE [%04d-%02d-%02d]",
             st->sel_year, st->sel_month, st->sel_day);
    open_editor(st, EDIT_ADD_DATE, 0, title, "");
}

static void on_note_edit_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    uint64_t *id_ptr = (uint64_t *)g_object_get_data(G_OBJECT(btn), "note-id");
    const char *text = (const char *)g_object_get_data(G_OBJECT(btn), "note-text");
    if (!id_ptr || *id_ptr == 0) {
        return;
    }
    char title[64];
    snprintf(title, sizeof(title), "EDIT NOTE [%04d-%02d-%02d]",
             st->sel_year, st->sel_month, st->sel_day);
    open_editor(st, EDIT_NOTE_ID, *id_ptr, title, text);
}

static void on_add_holiday_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    CalendarApp *st = (CalendarApp *)user_data;
    char title[64];
    snprintf(title, sizeof(title), "ADD HOLIDAY [%02d-%02d · YEARLY]",
             st->sel_month, st->sel_day);
    open_editor(st, EDIT_ADD_HOLIDAY, 0, title, "");
}

static void on_holiday_edit_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    uint64_t *id_ptr = (uint64_t *)g_object_get_data(G_OBJECT(btn), "holiday-id");
    const char *name = (const char *)g_object_get_data(G_OBJECT(btn), "holiday-name");
    if (!id_ptr || *id_ptr == 0) {
        return;
    }
    char title[64];
    snprintf(title, sizeof(title), "EDIT HOLIDAY [%02d-%02d · YEARLY]",
             st->sel_month, st->sel_day);
    open_editor(st, EDIT_HOLIDAY_ID, *id_ptr, title, name);
}

static void on_note_del_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    uint64_t *id_ptr = (uint64_t *)g_object_get_data(G_OBJECT(btn), "note-id");
    if (!id_ptr || *id_ptr == 0) {
        return;
    }
    close_editor(st);
    st->confirm_mode = CONFIRM_DEL_NOTE;
    st->confirm_note_id = *id_ptr;
    gtk_label_set_text(GTK_LABEL(st->confirm_lbl), "Delete this note?");
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "confirm");
}

static void on_holiday_del_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    uint64_t *id_ptr = (uint64_t *)g_object_get_data(G_OBJECT(btn), "holiday-id");
    if (!id_ptr || *id_ptr == 0) {
        return;
    }
    close_editor(st);
    st->confirm_mode = CONFIRM_DEL_HOLIDAY;
    st->confirm_note_id = *id_ptr;
    gtk_label_set_text(GTK_LABEL(st->confirm_lbl), "Delete this yearly holiday?");
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "confirm");
}

static void submit_editor(CalendarApp *st) {
    if (!st || !st->store) { return; }
    GtkTextBuffer *tbuf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(st->editor_tv));
    GtkTextIter start;
    GtkTextIter end;
    gtk_text_buffer_get_bounds(tbuf, &start, &end);
    char *raw = gtk_text_buffer_get_text(tbuf, &start, &end, FALSE);

    char *err = NULL;
    bool ok = false;
    if (st->editor_mode == EDIT_ADD_DATE) {
        uint64_t id = cal_store_add_note(st->store, st->sel_year, st->sel_month, st->sel_day, raw, &err);
        ok = (id != 0);
    } else if (st->editor_mode == EDIT_NOTE_ID) {
        ok = cal_store_edit_note(st->store, st->edit_note_id, raw, &err);
    } else if (st->editor_mode == EDIT_ADD_HOLIDAY) {
        uint64_t id = cal_store_add_holiday(st->store, st->sel_month, st->sel_day, raw, &err);
        ok = (id != 0);
    } else if (st->editor_mode == EDIT_HOLIDAY_ID) {
        ok = cal_store_edit_holiday(st->store, st->edit_note_id, raw, &err);
    }
    g_free(raw);

    if (ok) {
        close_editor(st);
        set_status(st, "Saved", false);
        refresh_all(st);
    } else {
        if (err) {
            set_status(st, err, true);
            g_free(err);
        } else {
            set_status(st, "Save failed", true);
        }
    }
}

static void on_editor_save_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    submit_editor((CalendarApp *)user_data);
}

static void on_editor_cancel_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    close_editor((CalendarApp *)user_data);
}

static void on_confirm_yes_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    CalendarApp *st = (CalendarApp *)user_data;
    if (!st || !st->store) { return; }
    ConfirmMode mode = st->confirm_mode;
    uint64_t target_id = st->confirm_note_id;
    close_confirm(st);

    char *err = NULL;
    bool ok = false;
    if (mode == CONFIRM_DEL_NOTE) {
        ok = cal_store_delete_note(st->store, target_id, &err);
    } else if (mode == CONFIRM_DEL_HOLIDAY) {
        ok = cal_store_delete_holiday(st->store, target_id, &err);
    }

    if (ok) {
        set_status(st, "Deleted", false);
        refresh_all(st);
    } else {
        if (err) {
            set_status(st, err, true);
            g_free(err);
        } else {
            set_status(st, "Delete failed", true);
        }
    }
}

static void on_confirm_no_clicked(GtkButton *btn, gpointer user_data)
{
    (void)btn;
    close_confirm((CalendarApp *)user_data);
}

static void populate_calendar_grid(CalendarApp *st) {
    if (!st || !st->store) { return; }
    static const char *month_names[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };

    int today_y = 0;
    int today_m = 0;
    int today_d = 0;
    get_local_today(&today_y, &today_m, &today_d);

    char hdr[48];
    snprintf(hdr, sizeof(hdr), "%s %d", month_names[st->view_month - 1], st->view_year);
    gtk_label_set_text(GTK_LABEL(st->month_lbl), hdr);

    int prev_y = 0;
    int prev_m = 0;
    int next_y = 0;
    int next_m = 0;
    shift_month(st->view_year, st->view_month, -1, &prev_y, &prev_m);
    shift_month(st->view_year, st->view_month, 1, &next_y, &next_m);

    int first_col = cal_iso_weekday(st->view_year, st->view_month, 1);
    int cur_days  = cal_days_in_month(st->view_year, st->view_month);
    int prev_days = cal_days_in_month(prev_y, prev_m);

    uint32_t mask_cur   = cal_store_month_mask(st->store, st->view_year, st->view_month);
    uint32_t mask_prev  = cal_store_month_mask(st->store, prev_y, prev_m);
    uint32_t mask_next  = cal_store_month_mask(st->store, next_y, next_m);
    uint32_t hmask_cur  = cal_store_month_holiday_mask(st->store, st->view_year, st->view_month);
    uint32_t hmask_prev = cal_store_month_holiday_mask(st->store, prev_y, prev_m);
    uint32_t hmask_next = cal_store_month_holiday_mask(st->store, next_y, next_m);

    GPtrArray *tmp = g_ptr_array_new();

    for (int i = 0; i < 42; i++) {
        DayCell *c = &st->cells[i];
        int cy = 0;
        int cm = 0;
        int cd = 0;
        bool in_month = false;
        uint32_t nmask = 0u;
        uint32_t hmask = 0u;

        if (i < first_col) {
            cy = prev_y;
            cm = prev_m;
            cd = prev_days - first_col + 1 + i;
            if (st->view_year == CAL_MIN_YEAR && st->view_month == 1) {
                cy = CAL_MIN_YEAR - 1;
            }
            nmask = mask_prev;
            hmask = hmask_prev;
        } else if (i < first_col + cur_days) {
            cy = st->view_year;
            cm = st->view_month;
            cd = i - first_col + 1;
            in_month = true;
            nmask = mask_cur;
            hmask = hmask_cur;
        } else {
            cy = next_y;
            cm = next_m;
            cd = i - (first_col + cur_days) + 1;
            if (st->view_year == CAL_MAX_YEAR && st->view_month == 12) {
                cy = CAL_MAX_YEAR + 1;
            }
            nmask = mask_next;
            hmask = hmask_next;
        }

        c->year     = cy;
        c->month    = cm;
        c->day      = cd;
        c->in_month = in_month;

        gboolean is_valid = cal_is_valid_date(cy, cm, cd);
        gtk_widget_set_sensitive(c->btn, is_valid);

        int col = i % 7;
        gboolean is_weekend = (col >= 5);
        gboolean is_holiday = FALSE;
        gboolean has_note   = false;
        if (is_valid && cd >= 1 && cd <= 31) {
            uint32_t bit = (1u << (uint32_t)cd);
            is_holiday   = ((hmask & bit) != 0u);
            has_note     = ((nmask & bit) != 0u);
        }
        gboolean is_today = (cy == today_y && cm == today_m && cd == today_d);
        gboolean is_selected = (cy == st->sel_year && cm == st->sel_month && cd == st->sel_day);

        char num_buf[64];
        if (is_today) {
            snprintf(num_buf, sizeof(num_buf), "<u><b>%2d</b></u>", cd);
            gtk_label_set_markup(GTK_LABEL(c->lbl), num_buf);
        } else {
            snprintf(num_buf, sizeof(num_buf), "%2d", cd);
            gtk_label_set_text(GTK_LABEL(c->lbl), num_buf);
        }

        if (is_valid && (is_holiday || has_note)) {
            GString *tip = g_string_new("");
            if (is_holiday) {
                cal_store_get_day_holidays(st->store, cm, cd, tmp);
                for (guint k = 0; k < tmp->len; k++) {
                    const CalHoliday *h = (const CalHoliday *)g_ptr_array_index(tmp, k);
                    if (tip->len > 0) {
                        g_string_append_c(tip, '\n');
                    }
                    g_string_append_printf(tip, "★ %s", h->name);
                }
            }
            if (has_note) {
                cal_store_get_day_notes(st->store, cy, cm, cd, tmp);
                for (guint k = 0; k < tmp->len; k++) {
                    const CalNote *n = (const CalNote *)g_ptr_array_index(tmp, k);
                    if (tip->len > 0) {
                        g_string_append_c(tip, '\n');
                    }
                    g_string_append_printf(tip, "• %s", n->text);
                }
            }
            gtk_widget_set_tooltip_text(c->btn, tip->str);
            g_string_free(tip, TRUE);
        } else {
            gtk_widget_set_tooltip_text(c->btn, NULL);
        }

        ui_set_class(c->btn, "cal-day-muted", !in_month);
        ui_set_class(c->btn, "cal-day-weekend", in_month && is_weekend);
        ui_set_class(c->btn, "cal-day-holiday", is_holiday);
        ui_set_class(c->btn, "cal-day-note", has_note);
        ui_set_class(c->btn, "cal-day-today", is_today);
        ui_set_class(c->btn, "cal-day-selected", is_selected);
    }

    for (int w = 0; w < 6; w++) {
        const DayCell *thu = &st->cells[w * 7 + 3];
        int wk = cal_iso_week_number(thu->year, thu->month, thu->day);
        char wbuf[16];
        if (wk > 0) {
            snprintf(wbuf, sizeof(wbuf), "W%02d", wk);
        } else {
            snprintf(wbuf, sizeof(wbuf), "W--");
        }
        gtk_label_set_text(GTK_LABEL(st->week_lbls[w]), wbuf);
    }

    g_ptr_array_free(tmp, TRUE);
}

static void populate_notes_list(CalendarApp *st) {
    if (!st || !st->store) { return; }
    GtkWidget *child = gtk_widget_get_first_child(st->notes_list);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_list_box_remove(GTK_LIST_BOX(st->notes_list), child);
        child = next;
    }

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "NOTES [%04d-%02d-%02d]",
             st->sel_year, st->sel_month, st->sel_day);
    gtk_label_set_text(GTK_LABEL(st->notes_hdr_lbl), hdr);

    GPtrArray *day_holidays = g_ptr_array_new();
    GPtrArray *day_notes = g_ptr_array_new();
    cal_store_get_day_holidays(st->store, st->sel_month, st->sel_day, day_holidays);
    cal_store_get_day_notes(st->store, st->sel_year, st->sel_month, st->sel_day, day_notes);

    for (guint i = 0; i < day_holidays->len; i++) {
        const CalHoliday *h = (const CalHoliday *)g_ptr_array_index(day_holidays, i);

        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_add_css_class(row, "cal-row-holiday");
        GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

        GtkWidget *tag = gtk_label_new("[HOLIDAY · YEARLY]");
        gtk_widget_add_css_class(tag, "tui-err");
        gtk_widget_set_hexpand(tag, TRUE);
        gtk_label_set_xalign(GTK_LABEL(tag), 0.0f);

        uint64_t *edit_id = g_new(uint64_t, 1);
        *edit_id = h->id;
        GtkWidget *edit_btn = gtk_button_new_with_label("[EDIT]");
        gtk_widget_add_css_class(edit_btn, "tui-btn");
        gtk_widget_add_css_class(edit_btn, "tui-btn-accent");
        g_object_set_data_full(G_OBJECT(edit_btn), "holiday-id", edit_id, g_free);
        g_object_set_data_full(G_OBJECT(edit_btn), "holiday-name", g_strdup(h->name), g_free);
        g_signal_connect(edit_btn, "clicked", G_CALLBACK(on_holiday_edit_clicked), st);

        uint64_t *del_id = g_new(uint64_t, 1);
        *del_id = h->id;
        GtkWidget *del_btn = gtk_button_new_with_label("[DEL]");
        gtk_widget_add_css_class(del_btn, "tui-btn");
        gtk_widget_add_css_class(del_btn, "tui-btn-danger");
        g_object_set_data_full(G_OBJECT(del_btn), "holiday-id", del_id, g_free);
        g_signal_connect(del_btn, "clicked", G_CALLBACK(on_holiday_del_clicked), st);

        gtk_box_append(GTK_BOX(top), tag);
        gtk_box_append(GTK_BOX(top), edit_btn);
        gtk_box_append(GTK_BOX(top), del_btn);

        GtkWidget *body = gtk_label_new(h->name);
        gtk_label_set_wrap(GTK_LABEL(body), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_xalign(GTK_LABEL(body), 0.0f);
        gtk_widget_add_css_class(body, "cal-note-body");

        gtk_box_append(GTK_BOX(row), top);
        gtk_box_append(GTK_BOX(row), body);
        gtk_list_box_append(GTK_LIST_BOX(st->notes_list), row);
    }

    if (day_notes->len > 0) {
        for (guint i = 0; i < day_notes->len; i++) {
            const CalNote *n = (const CalNote *)g_ptr_array_index(day_notes, i);

            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
            gtk_widget_add_css_class(row, "cal-row-note");
            GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

            char idx_buf[24];
            snprintf(idx_buf, sizeof(idx_buf), "NOTE #%u", i + 1u);
            GtkWidget *tag = gtk_label_new(idx_buf);
            gtk_widget_add_css_class(tag, "tui-blue");
            gtk_widget_set_hexpand(tag, TRUE);
            gtk_label_set_xalign(GTK_LABEL(tag), 0.0f);

            uint64_t *edit_id = g_new(uint64_t, 1);
            *edit_id = n->id;
            GtkWidget *edit_btn = gtk_button_new_with_label("[EDIT]");
            gtk_widget_add_css_class(edit_btn, "tui-btn");
            gtk_widget_add_css_class(edit_btn, "tui-btn-accent");
            g_object_set_data_full(G_OBJECT(edit_btn), "note-id", edit_id, g_free);
            g_object_set_data_full(G_OBJECT(edit_btn), "note-text", g_strdup(n->text), g_free);
            g_signal_connect(edit_btn, "clicked", G_CALLBACK(on_note_edit_clicked), st);

            uint64_t *del_id = g_new(uint64_t, 1);
            *del_id = n->id;
            GtkWidget *del_btn = gtk_button_new_with_label("[DEL]");
            gtk_widget_add_css_class(del_btn, "tui-btn");
            gtk_widget_add_css_class(del_btn, "tui-btn-danger");
            g_object_set_data_full(G_OBJECT(del_btn), "note-id", del_id, g_free);
            g_signal_connect(del_btn, "clicked", G_CALLBACK(on_note_del_clicked), st);

            gtk_box_append(GTK_BOX(top), tag);
            gtk_box_append(GTK_BOX(top), edit_btn);
            gtk_box_append(GTK_BOX(top), del_btn);

            GtkWidget *body = gtk_label_new(n->text);
            gtk_label_set_wrap(GTK_LABEL(body), TRUE);
            gtk_label_set_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
            gtk_label_set_xalign(GTK_LABEL(body), 0.0f);
            gtk_widget_add_css_class(body, "cal-note-body");

            gtk_box_append(GTK_BOX(row), top);
            gtk_box_append(GTK_BOX(row), body);
            gtk_list_box_append(GTK_LIST_BOX(st->notes_list), row);
        }
    }

    if (day_holidays->len == 0 && day_notes->len == 0) {
        GtkWidget *empty = gtk_label_new("No notes or holidays for this date.");
        gtk_widget_add_css_class(empty, "tui-dim");
        gtk_label_set_xalign(GTK_LABEL(empty), 0.0f);
        gtk_list_box_append(GTK_LIST_BOX(st->notes_list), empty);
    }

    g_ptr_array_free(day_holidays, TRUE);
    g_ptr_array_free(day_notes, TRUE);
}

static void refresh_all(CalendarApp *st) {
    if (!st || !st->store) { return; }
    populate_calendar_grid(st);
    populate_notes_list(st);
}

static void sync_sel_to_view(CalendarApp *st) {
    int max_d = cal_days_in_month(st->view_year, st->view_month);
    if (st->sel_day > max_d) {
        st->sel_day = max_d;
    }
    if (st->sel_day < 1) {
        st->sel_day = 1;
    }
    st->sel_year = st->view_year;
    st->sel_month = st->view_month;
}

static void on_day_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "cell-idx"));
    if (idx < 0 || idx >= 42) { return; }
    const DayCell *c = &st->cells[idx];
    if (!cal_is_valid_date(c->year, c->month, c->day)) { return; }
    close_subpanels(st);
    st->sel_year = c->year;
    st->sel_month = c->month;
    st->sel_day = c->day;
    if (!c->in_month) {
        st->view_year = c->year;
        st->view_month = c->month;
    }
    refresh_all(st);
}

static void navigate_month(CalendarApp *st, int delta_months) {
    close_subpanels(st);
    shift_month(st->view_year, st->view_month, delta_months, &st->view_year, &st->view_month);
    sync_sel_to_view(st);
    refresh_all(st);
}

static void move_selected_days(CalendarApp *st, int delta_days) {
    close_subpanels(st);
    cal_shift_days(st->sel_year, st->sel_month, st->sel_day, delta_days,
                   &st->sel_year, &st->sel_month, &st->sel_day);
    st->view_year = st->sel_year;
    st->view_month = st->sel_month;
    refresh_all(st);
}

static void on_prev_year_clicked(GtkButton *b, gpointer d) {
    (void)b;
    navigate_month((CalendarApp *)d, -12);
}

static void on_prev_month_clicked(GtkButton *b, gpointer d) {
    (void)b;
    navigate_month((CalendarApp *)d, -1);
}

static void on_next_month_clicked(GtkButton *b, gpointer d) {
    (void)b;
    navigate_month((CalendarApp *)d, 1);
}

static void on_next_year_clicked(GtkButton *b, gpointer d) {
    (void)b;
    navigate_month((CalendarApp *)d, 12);
}

static void on_today_clicked(GtkButton *b, gpointer d) {
    (void)b;
    CalendarApp *st = (CalendarApp *)d;
    close_subpanels(st);
    get_local_today(&st->sel_year, &st->sel_month, &st->sel_day);
    st->view_year = st->sel_year;
    st->view_month = st->sel_month;
    refresh_all(st);
}

static void on_month_jump_open(GtkButton *b, gpointer d) {
    (void)b;
    CalendarApp *st = (CalendarApp *)d;
    if (!st || !st->store) {
        return;
    }
    const char *cur = gtk_stack_get_visible_child_name(GTK_STACK(st->panel_stack));
    if (cur && strcmp(cur, "jump") == 0) {
        close_subpanels(st);
        return;
    }
    close_subpanels(st);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(st->jump_year_spin), (double)st->view_year);
    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "jump");
}

static void on_jump_month_clicked(GtkButton *btn, gpointer user_data) {
    CalendarApp *st = (CalendarApp *)user_data;
    int month = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "jump-month"));
    if (month < 1 || month > 12) { return; }
    int year = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(st->jump_year_spin));
    if (year < CAL_MIN_YEAR) {
        year = CAL_MIN_YEAR;
    } else if (year > CAL_MAX_YEAR) {
        year = CAL_MAX_YEAR;
    }
    st->view_year = year;
    st->view_month = month;
    sync_sel_to_view(st);
    close_subpanels(st);
    refresh_all(st);
}

static void on_jump_apply_year_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    CalendarApp *st = (CalendarApp *)user_data;
    int year = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(st->jump_year_spin));
    if (year < CAL_MIN_YEAR) {
        year = CAL_MIN_YEAR;
    } else if (year > CAL_MAX_YEAR) {
        year = CAL_MAX_YEAR;
    }
    st->view_year = year;
    sync_sel_to_view(st);
    close_subpanels(st);
    refresh_all(st);
}

static void on_jump_cancel_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    close_subpanels((CalendarApp *)user_data);
}

static void quit_calendar(CalendarApp *st) {
    if (!st) { return; }
    g_atomic_int_set(&st->alive, 0);
    if (st->window) {
        gtk_widget_set_visible(GTK_WIDGET(st->window), FALSE);
    }
    if (st->backdrop) {
        gtk_widget_set_visible(GTK_WIDGET(st->backdrop), FALSE);
    }
    if (st->gtk_app) {
        g_application_quit(G_APPLICATION(st->gtk_app));
    }
}

static void on_backdrop_pressed(GtkGestureClick *g, int n_press, double x, double y, gpointer user_data)
{
    (void)g;
    (void)n_press;
    (void)x;
    (void)y;
    quit_calendar((CalendarApp *)user_data);
}

static gboolean on_grid_scroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer user_data)
{
    (void)ctrl;
    (void)dx;
    CalendarApp *st = (CalendarApp *)user_data;
    st->scroll_accum += dy;
    if (st->scroll_accum >= 1.0) {
        st->scroll_accum = 0.0;
        navigate_month(st, 1);
        return TRUE;
    }
    if (st->scroll_accum <= -1.0) {
        st->scroll_accum = 0.0;
        navigate_month(st, -1);
        return TRUE;
    }
    return FALSE;
}

static void on_close_btn_clicked(GtkButton *b, gpointer d) {
    (void)b;
    quit_calendar((CalendarApp *)d);
}

static gboolean on_close_request(GtkWindow *win, gpointer user_data) {
    (void)win;
    quit_calendar((CalendarApp *)user_data);
    return TRUE;
}

static bool is_text_input_focused(CalendarApp *st) {
    if (!st || !st->window) {
        return false;
    }
    GtkWidget *focus = gtk_window_get_focus(st->window);
    if (!focus) {
        return false;
    }
    if (focus == st->editor_tv || gtk_widget_is_ancestor(focus, st->editor_tv)) {
        return true;
    }
    if (st->jump_year_spin &&
        (focus == st->jump_year_spin || gtk_widget_is_ancestor(focus, st->jump_year_spin))) {
        return true;
    }
    return false;
}

static gboolean on_window_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
                                      guint keycode, GdkModifierType state,
                                      gpointer user_data)
{
    (void)ctrl;
    (void)keycode;
    CalendarApp *st = (CalendarApp *)user_data;
    if (keyval == GDK_KEY_Escape) {
        const char *cur = gtk_stack_get_visible_child_name(GTK_STACK(st->panel_stack));
        if (cur && strcmp(cur, "list") != 0) {
            close_subpanels(st);
            return TRUE;
        }
        quit_calendar(st);
        return TRUE;
    }
    if (is_text_input_focused(st)) {
        return FALSE;
    }
    if (keyval == GDK_KEY_Left) {
        move_selected_days(st, -1);
        return TRUE;
    }
    if (keyval == GDK_KEY_Right) {
        move_selected_days(st, 1);
        return TRUE;
    }
    if (keyval == GDK_KEY_Up) {
        move_selected_days(st, -7);
        return TRUE;
    }
    if (keyval == GDK_KEY_Down) {
        move_selected_days(st, 7);
        return TRUE;
    }
    if (keyval == GDK_KEY_Page_Up) {
        if ((state & GDK_SHIFT_MASK) != 0) {
            navigate_month(st, -12);
        } else {
            navigate_month(st, -1);
        }
        return TRUE;
    }
    if (keyval == GDK_KEY_Page_Down) {
        if ((state & GDK_SHIFT_MASK) != 0) {
            navigate_month(st, 12);
        } else {
            navigate_month(st, 1);
        }
        return TRUE;
    }
    if (keyval == GDK_KEY_Home || keyval == GDK_KEY_t || keyval == GDK_KEY_T) {
        on_today_clicked(NULL, st);
        return TRUE;
    }
    if (keyval == GDK_KEY_n || keyval == GDK_KEY_N) {
        on_add_note_clicked(NULL, st);
        return TRUE;
    }
    if (keyval == GDK_KEY_h || keyval == GDK_KEY_H) {
        on_add_holiday_clicked(NULL, st);
        return TRUE;
    }
    return FALSE;
}

static gboolean on_editor_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
                                      guint keycode, GdkModifierType state,
                                      gpointer user_data)
{
    (void)ctrl;
    (void)keycode;
    CalendarApp *st = (CalendarApp *)user_data;
    bool is_holiday = (st->editor_mode == EDIT_ADD_HOLIDAY || st->editor_mode == EDIT_HOLIDAY_ID);
    if (is_holiday && (state & GDK_SHIFT_MASK) == 0 &&
        (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)) {
        submit_editor(st);
        return TRUE;
    }
    if ((state & GDK_CONTROL_MASK) != 0 &&
        (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter)) {
        submit_editor(st);
        return TRUE;
    }
    return FALSE;
}

static void load_calendar_css(void) {
    const char *home = g_get_home_dir();
    char *css_path = g_build_filename(home, ".config", "waybar", "calendar", "calendar.css", NULL);
    if (!g_file_test(css_path, G_FILE_TEST_EXISTS)) {
        g_free(css_path);
        css_path = g_strdup("calendar/calendar.css");
    }
    if (!g_file_test(css_path, G_FILE_TEST_EXISTS)) {
        g_free(css_path);
        css_path = g_strdup("calendar.css");
    }

    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_path(prov, css_path);

    GdkDisplay *disp = gdk_display_get_default();
    if (disp) {
        gtk_style_context_add_provider_for_display(
            disp, GTK_STYLE_PROVIDER(prov), GTK_STYLE_PROVIDER_PRIORITY_USER);
    }

    g_object_unref(prov);
    g_free(css_path);
}

static void build_calendar_window(CalendarApp *st) {
    load_calendar_css();

    st->backdrop = GTK_WINDOW(gtk_application_window_new(st->gtk_app));
    gtk_window_set_title(st->backdrop, "waybar-calendar-backdrop");
    gtk_widget_add_css_class(GTK_WIDGET(st->backdrop), "calendar-backdrop");
    gtk_layer_init_for_window(st->backdrop);
    gtk_layer_set_layer(st->backdrop, GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_exclusive_zone(st->backdrop, -1);
    gtk_layer_set_keyboard_mode(st->backdrop, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_layer_set_namespace(st->backdrop, "waybar-calendar-backdrop");
    gtk_layer_set_anchor(st->backdrop, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(st->backdrop, GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
    gtk_layer_set_anchor(st->backdrop, GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(st->backdrop, GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    GtkGesture *bg_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(bg_click), 0);
    g_signal_connect(bg_click, "pressed", G_CALLBACK(on_backdrop_pressed), st);
    gtk_widget_add_controller(GTK_WIDGET(st->backdrop), GTK_EVENT_CONTROLLER(bg_click));
    g_signal_connect(st->backdrop, "close-request", G_CALLBACK(on_close_request), st);
    gtk_window_set_child(st->backdrop, gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));

    st->window = GTK_WINDOW(gtk_application_window_new(st->gtk_app));
    gtk_window_set_title(st->window, "waybar-calendar");
    gtk_window_set_default_size(st->window, CALENDAR_WIDTH, CALENDAR_HEIGHT);
    gtk_window_set_resizable(st->window, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(st->window), "calendar-root");

    gtk_layer_init_for_window(st->window);
    gtk_layer_set_layer(st->window, GTK_LAYER_SHELL_LAYER_OVERLAY);
    gtk_layer_set_exclusive_zone(st->window, 0);
    gtk_layer_set_keyboard_mode(st->window, GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
    gtk_layer_set_namespace(st->window, "waybar-calendar");
    gtk_layer_set_anchor(st->window, GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(st->window, GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
    gtk_layer_set_anchor(st->window, GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
    gtk_layer_set_anchor(st->window, GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
    gtk_layer_set_margin(st->window, GTK_LAYER_SHELL_EDGE_TOP, 0);

    GtkEventController *win_key = gtk_event_controller_key_new();
    g_signal_connect(win_key, "key-pressed", G_CALLBACK(on_window_key_pressed), st);
    gtk_widget_add_controller(GTK_WIDGET(st->window), win_key);
    g_signal_connect(st->window, "close-request", G_CALLBACK(on_close_request), st);

    GtkWidget *root_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(root_box, "tui-main-box");
    gtk_widget_set_size_request(root_box, CALENDAR_WIDTH, CALENDAR_HEIGHT);

    GtkWidget *top_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *title_lbl = gtk_label_new("[ CALENDAR ]");
    gtk_widget_add_css_class(title_lbl, "tui-card-title");
    gtk_widget_set_hexpand(title_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(title_lbl), 0.0f);

    GtkWidget *today_btn = gtk_button_new_with_label("[TODAY]");
    GtkWidget *close_btn = gtk_button_new_with_label("[X]");
    gtk_widget_add_css_class(today_btn, "tui-btn");
    gtk_widget_add_css_class(today_btn, "tui-btn-today");
    gtk_widget_add_css_class(close_btn, "tui-btn");
    gtk_widget_add_css_class(close_btn, "tui-btn-danger");
    gtk_widget_set_can_focus(today_btn, FALSE);
    gtk_widget_set_can_focus(close_btn, FALSE);
    g_signal_connect(today_btn, "clicked", G_CALLBACK(on_today_clicked), st);
    g_signal_connect(close_btn, "clicked", G_CALLBACK(on_close_btn_clicked), st);
    gtk_box_append(GTK_BOX(top_hdr), title_lbl);
    gtk_box_append(GTK_BOX(top_hdr), today_btn);
    gtk_box_append(GTK_BOX(top_hdr), close_btn);
    gtk_box_append(GTK_BOX(root_box), top_hdr);

    GtkWidget *cal_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(cal_card, "tui-card");
    gtk_widget_add_css_class(cal_card, "tui-sec-cal");

    GtkWidget *nav_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *py_btn = gtk_button_new_with_label("[<<]");
    GtkWidget *pm_btn = gtk_button_new_with_label("[<]");
    GtkWidget *month_btn = gtk_button_new();
    st->month_lbl = gtk_label_new("Month Year");
    gtk_button_set_child(GTK_BUTTON(month_btn), st->month_lbl);
    gtk_widget_add_css_class(month_btn, "tui-btn");
    gtk_widget_add_css_class(month_btn, "cal-month-btn");
    gtk_widget_set_hexpand(month_btn, TRUE);
    gtk_widget_set_can_focus(month_btn, FALSE);
    g_signal_connect(month_btn, "clicked", G_CALLBACK(on_month_jump_open), st);
    GtkWidget *nm_btn = gtk_button_new_with_label("[>]");
    GtkWidget *ny_btn = gtk_button_new_with_label("[>>]");

    GtkWidget *nav_btns[] = {py_btn, pm_btn, nm_btn, ny_btn};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(nav_btns[i], "tui-btn");
        gtk_widget_set_can_focus(nav_btns[i], FALSE);
    }
    g_signal_connect(py_btn, "clicked", G_CALLBACK(on_prev_year_clicked), st);
    g_signal_connect(pm_btn, "clicked", G_CALLBACK(on_prev_month_clicked), st);
    g_signal_connect(nm_btn, "clicked", G_CALLBACK(on_next_month_clicked), st);
    g_signal_connect(ny_btn, "clicked", G_CALLBACK(on_next_year_clicked), st);

    gtk_box_append(GTK_BOX(nav_bar), py_btn);
    gtk_box_append(GTK_BOX(nav_bar), pm_btn);
    gtk_box_append(GTK_BOX(nav_bar), month_btn);
    gtk_box_append(GTK_BOX(nav_bar), nm_btn);
    gtk_box_append(GTK_BOX(nav_bar), ny_btn);
    gtk_box_append(GTK_BOX(cal_card), nav_bar);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_column_homogeneous(GTK_GRID(grid), TRUE);
    gtk_grid_set_row_homogeneous(GTK_GRID(grid), TRUE);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 3);
    gtk_grid_set_row_spacing(GTK_GRID(grid), 3);
    GtkEventController *grid_scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(grid_scroll, "scroll", G_CALLBACK(on_grid_scroll), st);
    gtk_widget_add_controller(grid, grid_scroll);

    static const char *dow_names[7] = {"Mo", "Tu", "We", "Th", "Fr", "Sa", "Su"};
    for (int col = 0; col < 7; col++) {
        GtkWidget *dl = gtk_label_new(dow_names[col]);
        gtk_widget_add_css_class(dl, "cal-dow");
        gtk_grid_attach(GTK_GRID(grid), dl, col, 0, 1, 1);
    }
    GtkWidget *wk_hdr = gtk_label_new("Wk");
    gtk_widget_add_css_class(wk_hdr, "cal-week-hdr");
    gtk_grid_attach(GTK_GRID(grid), wk_hdr, 7, 0, 1, 1);

    for (int i = 0; i < 42; i++) {
        GtkWidget *db = gtk_button_new();
        GtkWidget *dl = gtk_label_new(" 1");
        gtk_button_set_child(GTK_BUTTON(db), dl);
        gtk_widget_add_css_class(db, "cal-day");
        gtk_widget_set_can_focus(db, FALSE);
        g_object_set_data(G_OBJECT(db), "cell-idx", GINT_TO_POINTER(i));
        g_signal_connect(db, "clicked", G_CALLBACK(on_day_clicked), st);
        st->cells[i].btn = db;
        st->cells[i].lbl = dl;
        gtk_grid_attach(GTK_GRID(grid), db, i % 7, 1 + (i / 7), 1, 1);
    }

    for (int w = 0; w < 6; w++) {
        GtkWidget *wl = gtk_label_new("W00");
        gtk_widget_add_css_class(wl, "cal-week");
        st->week_lbls[w] = wl;
        gtk_grid_attach(GTK_GRID(grid), wl, 7, 1 + w, 1, 1);
    }

    gtk_box_append(GTK_BOX(cal_card), grid);
    gtk_box_append(GTK_BOX(root_box), cal_card);

    GtkWidget *notes_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(notes_card, "tui-card");
    gtk_widget_add_css_class(notes_card, "tui-sec-notes");
    gtk_widget_set_vexpand(notes_card, TRUE);

    GtkWidget *notes_hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->notes_hdr_lbl = gtk_label_new("NOTES");
    gtk_widget_add_css_class(st->notes_hdr_lbl, "tui-card-title");
    gtk_widget_set_hexpand(st->notes_hdr_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->notes_hdr_lbl), 0.0f);

    GtkWidget *add_note_btn = gtk_button_new_with_label("[+ NOTE]");
    gtk_widget_add_css_class(add_note_btn, "tui-btn");
    gtk_widget_add_css_class(add_note_btn, "tui-btn-note");
    gtk_widget_set_can_focus(add_note_btn, FALSE);
    g_signal_connect(add_note_btn, "clicked", G_CALLBACK(on_add_note_clicked), st);

    GtkWidget *add_hol_btn = gtk_button_new_with_label("[+ HOL]");
    gtk_widget_add_css_class(add_hol_btn, "tui-btn");
    gtk_widget_add_css_class(add_hol_btn, "tui-btn-holiday");
    gtk_widget_set_can_focus(add_hol_btn, FALSE);
    g_signal_connect(add_hol_btn, "clicked", G_CALLBACK(on_add_holiday_clicked), st);

    gtk_box_append(GTK_BOX(notes_hdr), st->notes_hdr_lbl);
    gtk_box_append(GTK_BOX(notes_hdr), add_note_btn);
    gtk_box_append(GTK_BOX(notes_hdr), add_hol_btn);
    gtk_box_append(GTK_BOX(notes_card), notes_hdr);

    st->panel_stack = gtk_stack_new();
    gtk_stack_set_vhomogeneous(GTK_STACK(st->panel_stack), TRUE);
    gtk_widget_set_size_request(st->panel_stack, -1, 185);
    gtk_widget_set_vexpand(st->panel_stack, TRUE);

    GtkWidget *notes_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(notes_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(notes_scroll, TRUE);
    st->notes_list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(st->notes_list), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(st->notes_list, "tui-list");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(notes_scroll), st->notes_list);
    gtk_stack_add_named(GTK_STACK(st->panel_stack), notes_scroll, "list");

    GtkWidget *editor_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(editor_box, "tui-subbox");
    st->editor_title_lbl = gtk_label_new("ADD NOTE");
    gtk_widget_add_css_class(st->editor_title_lbl, "tui-warn");
    gtk_label_set_xalign(GTK_LABEL(st->editor_title_lbl), 0.0f);

    GtkWidget *tv_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tv_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(tv_scroll, TRUE);
    st->editor_tv = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(st->editor_tv), GTK_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(st->editor_tv, "tui-textview");
    GtkEventController *ed_key = gtk_event_controller_key_new();
    g_signal_connect(ed_key, "key-pressed", G_CALLBACK(on_editor_key_pressed), st);
    gtk_widget_add_controller(st->editor_tv, ed_key);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(tv_scroll), st->editor_tv);

    GtkWidget *ed_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    st->editor_hint_lbl = gtk_label_new("Ctrl+Enter save | Esc cancel");
    gtk_widget_add_css_class(st->editor_hint_lbl, "tui-dim");
    gtk_widget_set_hexpand(st->editor_hint_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->editor_hint_lbl), 0.0f);
 

    GtkWidget *save_btn = gtk_button_new_with_label("[SAVE]");
    GtkWidget *cancel_btn = gtk_button_new_with_label("[CANCEL]");
    gtk_widget_add_css_class(save_btn, "tui-btn");
    gtk_widget_add_css_class(save_btn, "tui-btn-ok");
    gtk_widget_add_css_class(cancel_btn, "tui-btn");
    gtk_widget_add_css_class(cancel_btn, "tui-btn-danger");
    g_signal_connect(save_btn, "clicked", G_CALLBACK(on_editor_save_clicked), st);
    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(on_editor_cancel_clicked), st);
    gtk_box_append(GTK_BOX(ed_btns), st->editor_hint_lbl);
    gtk_box_append(GTK_BOX(ed_btns), save_btn);
    gtk_box_append(GTK_BOX(ed_btns), cancel_btn);

    gtk_box_append(GTK_BOX(editor_box), st->editor_title_lbl);
    gtk_box_append(GTK_BOX(editor_box), tv_scroll);
    gtk_box_append(GTK_BOX(editor_box), ed_btns);
    gtk_stack_add_named(GTK_STACK(st->panel_stack), editor_box, "editor");

    GtkWidget *confirm_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(confirm_box, "tui-subbox");
    gtk_widget_set_valign(confirm_box, GTK_ALIGN_START);
    st->confirm_lbl = gtk_label_new("Delete?");
    gtk_widget_add_css_class(st->confirm_lbl, "tui-err");
    gtk_widget_set_hexpand(st->confirm_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->confirm_lbl), 0.0f);

    GtkWidget *yes_btn = gtk_button_new_with_label("[YES]");
    GtkWidget *no_btn = gtk_button_new_with_label("[NO]");
    gtk_widget_add_css_class(yes_btn, "tui-btn");
    gtk_widget_add_css_class(yes_btn, "tui-btn-danger");
    gtk_widget_add_css_class(no_btn, "tui-btn");
    g_signal_connect(yes_btn, "clicked", G_CALLBACK(on_confirm_yes_clicked), st);
    g_signal_connect(no_btn, "clicked", G_CALLBACK(on_confirm_no_clicked), st);
    gtk_box_append(GTK_BOX(confirm_box), st->confirm_lbl);
    gtk_box_append(GTK_BOX(confirm_box), yes_btn);
    gtk_box_append(GTK_BOX(confirm_box), no_btn);
    gtk_stack_add_named(GTK_STACK(st->panel_stack), confirm_box, "confirm");

    GtkWidget *jump_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(jump_box, "tui-subbox");
    GtkWidget *jump_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *jy_lbl = gtk_label_new("YEAR:");
    gtk_widget_add_css_class(jy_lbl, "tui-warn");
    st->jump_year_spin = gtk_spin_button_new_with_range(CAL_MIN_YEAR, CAL_MAX_YEAR, 1.0);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(st->jump_year_spin), 0);
    gtk_widget_add_css_class(st->jump_year_spin, "tui-spin");
    gtk_widget_set_hexpand(st->jump_year_spin, TRUE);
    GtkWidget *jgo_btn = gtk_button_new_with_label("[GO]");
    GtkWidget *jcancel_btn = gtk_button_new_with_label("[CANCEL]");
    gtk_widget_add_css_class(jgo_btn, "tui-btn");
    gtk_widget_add_css_class(jgo_btn, "tui-btn-ok");
    gtk_widget_add_css_class(jcancel_btn, "tui-btn");
    gtk_widget_add_css_class(jcancel_btn, "tui-btn-danger");
    g_signal_connect(jgo_btn, "clicked", G_CALLBACK(on_jump_apply_year_clicked), st);
    g_signal_connect(jcancel_btn, "clicked", G_CALLBACK(on_jump_cancel_clicked), st);
    gtk_box_append(GTK_BOX(jump_top), jy_lbl);
    gtk_box_append(GTK_BOX(jump_top), st->jump_year_spin);
    gtk_box_append(GTK_BOX(jump_top), jgo_btn);
    gtk_box_append(GTK_BOX(jump_top), jcancel_btn);
    gtk_box_append(GTK_BOX(jump_box), jump_top);

    static const char *short_months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    GtkWidget *jump_grid = gtk_grid_new();
    gtk_grid_set_column_homogeneous(GTK_GRID(jump_grid), TRUE);
    gtk_grid_set_row_homogeneous(GTK_GRID(jump_grid), TRUE);
    gtk_grid_set_column_spacing(GTK_GRID(jump_grid), 4);
    gtk_grid_set_row_spacing(GTK_GRID(jump_grid), 4);
    gtk_widget_set_vexpand(jump_grid, TRUE);
    for (int m = 0; m < 12; m++) {
        GtkWidget *mb = gtk_button_new_with_label(short_months[m]);
        gtk_widget_add_css_class(mb, "tui-btn");
        gtk_widget_add_css_class(mb, "cal-jump-month");
        g_object_set_data(G_OBJECT(mb), "jump-month", GINT_TO_POINTER(m + 1));
        g_signal_connect(mb, "clicked", G_CALLBACK(on_jump_month_clicked), st);
        gtk_grid_attach(GTK_GRID(jump_grid), mb, m % 4, m / 4, 1, 1);
    }
    gtk_box_append(GTK_BOX(jump_box), jump_grid);
    gtk_stack_add_named(GTK_STACK(st->panel_stack), jump_box, "jump");

    gtk_stack_set_visible_child_name(GTK_STACK(st->panel_stack), "list");
    gtk_box_append(GTK_BOX(notes_card), st->panel_stack);

    st->status_lbl = gtk_label_new("READY");
    gtk_widget_add_css_class(st->status_lbl, "tui-dim");
    gtk_label_set_xalign(GTK_LABEL(st->status_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(st->status_lbl), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(notes_card), st->status_lbl);

    gtk_box_append(GTK_BOX(root_box), notes_card);
    gtk_window_set_child(st->window, root_box);
}

static gboolean on_unix_signal(gpointer user_data) {
    quit_calendar((CalendarApp *)user_data);
    return G_SOURCE_REMOVE;
}

static void on_app_startup(GApplication *gapp, gpointer user_data) {
    (void)gapp;
    CalendarApp *st = (CalendarApp *)user_data;
    g_unix_signal_add(SIGTERM, on_unix_signal, st);
    g_unix_signal_add(SIGINT, on_unix_signal, st);

    get_local_today(&st->sel_year, &st->sel_month, &st->sel_day);
    st->view_year = st->sel_year;
    st->view_month = st->sel_month;

    char *err = NULL;
    st->store = cal_store_open(NULL, &err);
    build_calendar_window(st);

    if (!st->store) {
        if (err) {
            set_status(st, err, true);
            g_free(err);
        } else {
            set_status(st, "Failed to open notes store", true);
        }
        return;
    }
    refresh_all(st);
}

static int on_command_line(GApplication *gapp,
                           GApplicationCommandLine *cmdline,
                           gpointer user_data)
{
    (void)gapp;
    CalendarApp *st = (CalendarApp *)user_data;
    int argc = 0;
    char **argv = g_application_command_line_get_arguments(cmdline, &argc);

    gboolean do_toggle = FALSE;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--toggle") == 0) {
            do_toggle = TRUE;
        }
    }
    g_strfreev(argv);

    if (do_toggle && st->opened) {
        quit_calendar(st);
        return 0;
    }

    st->opened = TRUE;
    if (st->backdrop) {
        gtk_widget_set_visible(GTK_WIDGET(st->backdrop), TRUE);
    }
    if (st->window) {
        gtk_widget_set_visible(GTK_WIDGET(st->window), TRUE);
        gtk_window_present(st->window);
    }
    return 0;
}

static void on_app_shutdown(GApplication *gapp, gpointer user_data) {
    (void)gapp;
    CalendarApp *st = (CalendarApp *)user_data;
    g_atomic_int_set(&st->alive, 0);
    cal_store_close(st->store);
    st->store = NULL;
}

int main(int argc, char **argv)
{
    CalendarApp st;
    memset(&st, 0, sizeof(st));
    g_atomic_int_set(&st.alive, 1);

    st.gtk_app = gtk_application_new("com.dotfiles.waybar.calendar",
                                     G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(st.gtk_app, "startup", G_CALLBACK(on_app_startup), &st);
    g_signal_connect(st.gtk_app, "command-line", G_CALLBACK(on_command_line), &st);
    g_signal_connect(st.gtk_app, "shutdown", G_CALLBACK(on_app_shutdown), &st);

    int status = g_application_run(G_APPLICATION(st.gtk_app), argc, argv);
    g_object_unref(st.gtk_app);
    return status;
}
